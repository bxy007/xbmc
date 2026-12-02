/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "GUILargeTextureManager.h"

#include "ServiceBroker.h"
#include "TextureCache.h"
#include "guilib/GUIComponent.h"
#include "guilib/Texture.h"
#include "settings/AdvancedSettings.h"
#include "settings/SettingsComponent.h"
#include "utils/JobManager.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <cassert>
#include <chrono>
#include <cstddef>
#include <iterator>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
using Clock = std::chrono::steady_clock;
constexpr unsigned int TIME_TO_DELETE = 5000;
// Estimated base-level RGBA pixel budget for unreferenced textures.
constexpr size_t MAX_UNUSED_BYTES = 224 * 1024 * 1024;
constexpr size_t MAX_UNUSED_COUNT = 120;

class CImageLoader final : public CJob
{
public:
  CImageLoader(const std::string& path, bool useCache, std::shared_ptr<IJobCallback> callback)
    : m_path(path), m_useCache(useCache), m_callbackOwner(std::move(callback))
  {
  }

  bool DoWork() override;
  IJobCallback* GetCallback() const { return m_callbackOwner.get(); }

  const std::string m_path;
  std::unique_ptr<CTextureArray> m_texture;
  size_t m_memoryBytes{0};

private:
  std::unique_ptr<CTexture> LoadTexture();

  const bool m_useCache;
  // JobManager invokes the callback before destroying this job, even if cancellation raced it.
  const std::shared_ptr<IJobCallback> m_callbackOwner;
};

bool CImageLoader::DoWork()
{
  auto texture = LoadTexture();
  if (!texture)
    return false;

  const auto width = texture->GetWidth();
  const auto height = texture->GetHeight();
  m_memoryBytes = static_cast<size_t>(texture->GetPitch()) * texture->GetRows();
  auto array = std::make_unique<CTextureArray>();
  array->Set(std::move(texture), width, height);
  m_texture = std::move(array);
  return true;
}

std::unique_ptr<CTexture> CImageLoader::LoadTexture()
{
  bool needsChecking = false;
  std::string loadPath;
  std::unique_ptr<CTexture> texture;

  const bool asyncTextureUpload =
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_guiAsyncTextureUpload;

  std::string texturePath = CServiceBroker::GetGUI()->GetTextureManager().GetTexturePath(m_path);
  if (texturePath.empty())
    return nullptr;

  if (m_useCache)
    loadPath = CServiceBroker::GetTextureCache()->CheckCachedImage(texturePath, needsChecking);
  else
    loadPath = texturePath;

  if (!loadPath.empty())
  {
    // direct route - load the image
    const auto start = Clock::now();
    texture =
        CTexture::LoadFromFile(loadPath, CServiceBroker::GetWinSystem()->GetGfxContext().GetWidth(),
                               CServiceBroker::GetWinSystem()->GetGfxContext().GetHeight());

    const auto duration =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);

    if (duration.count() > 100)
      CLog::Log(LOGDEBUG, "{} - took {} ms to load {}", __FUNCTION__, duration.count(), loadPath);

    if (texture)
    {
      if (needsChecking)
        CServiceBroker::GetTextureCache()->BackgroundCacheImage(texturePath);

      if (asyncTextureUpload)
        texture->LoadToGPUAsync();

      return texture;
    }

    // Fallthrough on failure:
    CLog::Log(LOGERROR, "{} - Direct texture file loading failed for {}", __FUNCTION__, loadPath);
  }

  if (!m_useCache)
    return nullptr; // We're done

  // not in our texture cache or it failed to load from it, so try and load directly and then cache the result
  CServiceBroker::GetTextureCache()->CacheImage(texturePath, &texture);

  if (!texture)
    return nullptr;

  if (asyncTextureUpload)
    texture->LoadToGPUAsync();

  return texture;
}

struct CLargeTexture
{
  explicit CLargeTexture(const std::string& path) : m_path(path) {}

  ~CLargeTexture()
  {
    if (m_texture && CServiceBroker::GetWinSystem())
      m_texture->Free();
  }

  bool DecrRef()
  {
    assert(m_refCount > 0);
    return m_refCount > 0 && --m_refCount == 0;
  }

  bool IsExpired(Clock::time_point now) const
  {
    return now - m_unusedSince > std::chrono::milliseconds(TIME_TO_DELETE);
  }

  const std::string m_path;
  std::unique_ptr<CTextureArray> m_texture;
  size_t m_memoryBytes{0};
  unsigned int m_refCount{1};
  unsigned int m_jobID{0};
  Clock::time_point m_unusedSince{};
};

using TextureList = std::list<std::unique_ptr<CLargeTexture>>;
using TextureLookup = std::unordered_map<std::string, TextureList::iterator>;
} // namespace

struct CGUILargeTextureManager::JobState final : IJobCallback
{
  void OnJobComplete(unsigned int jobID, bool success, CJob* job) override;
  bool QueueImage(const std::string& path,
                  bool useCache,
                  const std::shared_ptr<JobState>& callback);
  void AddAllocatedReferences(TextureList::iterator position, unsigned int references);
  void EvictUnused(bool immediately,
                   bool checkExpiry,
                   Clock::time_point now,
                   TextureList& toDelete);

  // Lookup entries refer to the same owning list node throughout the texture's lifetime.
  TextureList m_queued;
  TextureList m_allocated;
  TextureList m_unusedLru;
  TextureLookup m_allocatedLookup;
  TextureLookup m_queuedLookup;
  size_t m_unusedBytes{0};
  bool m_shuttingDown{false};
  CCriticalSection m_listSection;
};

CGUILargeTextureManager::CGUILargeTextureManager() : m_state(std::make_shared<JobState>())
{
}

CGUILargeTextureManager::~CGUILargeTextureManager()
{
  CleanupAll();
}

void CGUILargeTextureManager::JobState::EvictUnused(bool immediately,
                                                   bool checkExpiry,
                                                   Clock::time_point now,
                                                   TextureList& toDelete)
{
  while (!m_unusedLru.empty())
  {
    const auto& oldest = m_unusedLru.front();
    const bool overBudget =
        m_unusedBytes > MAX_UNUSED_BYTES || m_unusedLru.size() > MAX_UNUSED_COUNT;
    const bool expired = checkExpiry && oldest->IsExpired(now);
    if (!immediately && !expired && !overBudget)
      break;

    m_unusedBytes -= oldest->m_memoryBytes;
    m_allocatedLookup.erase(oldest->m_path);
    toDelete.splice(toDelete.end(), m_unusedLru, m_unusedLru.begin());
  }
}

void CGUILargeTextureManager::CleanupUnusedImages(bool immediately)
{
  // Releasing a texture can acquire GfxContext.
  TextureList toDelete;
  {
    std::lock_guard lock(m_state->m_listSection);
    m_state->EvictUnused(immediately, true, Clock::now(), toDelete);
  }
}

void CGUILargeTextureManager::CleanupAll()
{
  TextureList toDelete;
  TextureList queued;
  {
    std::lock_guard lock(m_state->m_listSection);
    m_state->m_shuttingDown = true;
    m_state->m_queuedLookup.clear();
    m_state->m_allocatedLookup.clear();
    queued.swap(m_state->m_queued);
    toDelete.swap(m_state->m_allocated);
    toDelete.splice(toDelete.end(), m_state->m_unusedLru);
    m_state->m_unusedBytes = 0;
  }

  if (!queued.empty())
  {
    if (const auto jobs = CServiceBroker::GetJobManager())
    {
      for (const auto& image : queued)
      {
        if (image->m_jobID != 0)
          jobs->CancelJob(image->m_jobID);
      }
    }
  }
}

void CGUILargeTextureManager::JobState::AddAllocatedReferences(TextureList::iterator position,
                                                             unsigned int references)
{
  auto& image = **position;
  if (image.m_refCount == 0)
  {
    m_unusedBytes -= image.m_memoryBytes;
    m_allocated.splice(m_allocated.end(), m_unusedLru, position);
  }
  image.m_refCount += references;
}

bool CGUILargeTextureManager::GetImage(const std::string& path,
                                      CTextureArray& texture,
                                      bool firstRequest,
                                      bool useCache)
{
  // The caller may already hold a texture whose release acquires GfxContext.
  std::vector<std::shared_ptr<CTexture>> previousTextures;
  std::lock_guard lock(m_state->m_listSection);
  if (m_state->m_shuttingDown)
    return false;

  auto it = m_state->m_allocatedLookup.find(path);
  if (it != m_state->m_allocatedLookup.end())
  {
    auto& image = **it->second;
    previousTextures.swap(texture.m_textures);
    if (image.m_texture)
      texture = *image.m_texture;
    else
      texture.Reset();

    if (firstRequest)
      m_state->AddAllocatedReferences(it->second, 1);
    return texture.size() > 0;
  }

  const auto queued = m_state->m_queuedLookup.find(path);
  if (queued != m_state->m_queuedLookup.end())
  {
    auto& image = **queued->second;
    if (firstRequest)
      ++image.m_refCount;
    return image.m_jobID != 0;
  }

  return firstRequest && m_state->QueueImage(path, useCache, m_state);
}

void CGUILargeTextureManager::ReleaseImage(const std::string& path, bool immediately)
{
  TextureList toDelete;
  unsigned int jobID = 0;
  {
    std::lock_guard lock(m_state->m_listSection);
    auto allocIt = m_state->m_allocatedLookup.find(path);
    if (allocIt != m_state->m_allocatedLookup.end())
    {
      const auto position = allocIt->second;
      auto& image = **position;
      if (image.DecrRef())
      {
        if (immediately)
        {
          m_state->m_allocatedLookup.erase(allocIt);
          toDelete.splice(toDelete.end(), m_state->m_allocated, position);
        }
        else
        {
          image.m_unusedSince = Clock::now();
          m_state->m_unusedLru.splice(m_state->m_unusedLru.end(), m_state->m_allocated, position);
          m_state->m_unusedBytes += image.m_memoryBytes;
          m_state->EvictUnused(false, false, {}, toDelete);
        }
      }
      return;
    }

    auto queueIt = m_state->m_queuedLookup.find(path);
    if (queueIt != m_state->m_queuedLookup.end() && (**queueIt->second).DecrRef())
    {
      jobID = (*queueIt->second)->m_jobID;
      toDelete.splice(toDelete.end(), m_state->m_queued, queueIt->second);
      m_state->m_queuedLookup.erase(queueIt);
    }
  }

  if (jobID != 0)
  {
    if (const auto jobs = CServiceBroker::GetJobManager())
      jobs->CancelJob(jobID);
  }
}

// Called with m_listSection held, so completion cannot observe a partially queued entry.
bool CGUILargeTextureManager::JobState::QueueImage(const std::string& path,
                                                 bool useCache,
                                                 const std::shared_ptr<JobState>& callback)
{
  if (path.empty())
    return true;

  const auto jobs = CServiceBroker::GetJobManager();
  if (!jobs)
    return false;

  auto loader = std::make_unique<CImageLoader>(path, useCache, callback);
  m_queued.emplace_back(std::make_unique<CLargeTexture>(path));
  const auto position = std::prev(m_queued.end());
  auto it = m_queuedLookup.end();
  try
  {
    it = m_queuedLookup.try_emplace(path, position).first;
    auto* jobCallback = loader->GetCallback();
    (*position)->m_jobID = jobs->AddJob(loader.release(), jobCallback, CJob::PRIORITY_NORMAL);
    if ((*position)->m_jobID != 0)
      return true;
  }
  catch (...)
  {
    if (it != m_queuedLookup.end())
      m_queuedLookup.erase(it);
    m_queued.erase(position);
    throw;
  }

  m_queuedLookup.erase(it);
  m_queued.erase(position);
  return false;
}

void CGUILargeTextureManager::JobState::OnJobComplete(unsigned int jobID, bool success, CJob* job)
{
  auto* loader = static_cast<CImageLoader*>(job);
  TextureList toDelete;
  {
    std::lock_guard lock(m_listSection);
    auto queueIt = m_queuedLookup.find(loader->m_path);
    if (queueIt == m_queuedLookup.end() || (*queueIt->second)->m_jobID != jobID)
      return;

    const auto position = queueIt->second;
    TextureLookup::iterator allocIt;
    bool inserted;
    try
    {
      const auto result = m_allocatedLookup.try_emplace(loader->m_path, position);
      allocIt = result.first;
      inserted = result.second;
    }
    catch (...)
    {
      // Preserve outstanding requests and expose a failed load if the lookup cannot grow.
      (*position)->m_jobID = 0;
      throw;
    }

    m_queuedLookup.erase(queueIt);
    if (inserted)
    {
      if (success)
      {
        (*position)->m_texture = std::move(loader->m_texture);
        (*position)->m_memoryBytes = loader->m_memoryBytes;
      }
      m_allocated.splice(m_allocated.end(), m_queued, position);
      return;
    }

    AddAllocatedReferences(allocIt->second, (*position)->m_refCount);
    toDelete.splice(toDelete.end(), m_queued, position);
  }

  CLog::Log(LOGERROR, "Duplicate large texture completion for {}", loader->m_path);
}

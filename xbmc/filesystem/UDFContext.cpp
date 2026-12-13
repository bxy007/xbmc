/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "UDFContext.h"

#include "URL.h"
#include "threads/CriticalSection.h"
#include "utils/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <udfread/udfread.h>

using namespace XFILE;
using namespace std::chrono_literals;

namespace
{
/*!
 \brief How long a volume stays mounted between probes before playback.

 Examining a disc opens, reads and closes the volume several times in a row - the simple menu
 probes for index.bdmv, the directory lists the playlists, the player opens the disc - and each
 of those would otherwise re-mount. On a disc image reached over the network a mount costs a
 round trip to each of the volume's descriptors, and the cache underneath it is thrown away and
 has to be refilled, so the repeat is worth avoiding.

 The volume is held on to no longer than this after the last reader, because holding it keeps an
 open handle on the image and the whole of the file cache it reads through allocated to it.
 */
constexpr auto MOUNT_GRACE{20s};

//! How often the cleanup thread looks for volumes that have been let go
constexpr auto CLEANUP_INTERVAL{1s};

struct MountEntry
{
  std::weak_ptr<CUDFContext> context;
  // Only for the gaps between probes. Keeping this during playback would leave the
  // metadata and media transfers open on the server after the player closes the disc.
  std::shared_ptr<CUDFContext> keepAlive;

  //! Refreshed for as long as the volume has a reader, so a mount in use is never let go
  std::chrono::steady_clock::time_point lastUsed;
};

/*!
 \brief The volumes currently mounted, so that readers of one image share a single mount.

 Held on the heap and never freed: the cleanup thread refers to it for the life of the process,
 and it must outlive every static that could otherwise be destroyed before it.
 */
struct MountRegistry
{
  CCriticalSection lock;
  std::map<std::string, MountEntry, std::less<>> mounts;
  std::condition_variable_any cv;

  std::thread cleanup;
  std::atomic<bool> running{false};
};

MountRegistry& GetMountRegistry()
{
  static MountRegistry* registry{new MountRegistry()};
  return *registry;
}

void CleanupThreadFunc()
{
  MountRegistry& registry{GetMountRegistry()};

  std::unique_lock lock(registry.lock);
  while (registry.running)
  {
    registry.cv.wait_for(lock, CLEANUP_INTERVAL);
    if (!registry.running)
      break;

    const auto now{std::chrono::steady_clock::now()};

    // Volumes to unmount, destroyed outside the lock: letting a volume go closes the image
    std::vector<std::shared_ptr<CUDFContext>> expired;

    for (auto it = registry.mounts.begin(); it != registry.mounts.end();)
    {
      if (!it->second.keepAlive)
      {
        // Playback owns the lifetime. Only the weak lookup can be left behind.
        if (it->second.context.expired())
          it = registry.mounts.erase(it);
        else
          ++it;
      }
      else if (it->second.keepAlive.use_count() > 1)
      {
        // Something is reading from this volume, so its idle time starts again
        it->second.lastUsed = now;
        ++it;
      }
      else if (now - it->second.lastUsed >= MOUNT_GRACE)
      {
        CLog::LogF(LOGDEBUG, "Unmounting UDF volume of {}", CURL::GetRedacted(it->first));
        expired.emplace_back(std::move(it->second.keepAlive));
        it = registry.mounts.erase(it);
      }
      else
      {
        ++it;
      }
    }

    lock.unlock();
    expired.clear();
    lock.lock();
  }
}

void EnsureCleanupThread()
{
  MountRegistry& registry{GetMountRegistry()};
  if (!registry.running.exchange(true))
    registry.cleanup = std::thread(CleanupThreadFunc);
}

} // namespace

CUDFContext::~CUDFContext()
{
  if (m_udf)
    udfread_close(m_udf); // Closes the block input too
}

bool CUDFContext::Mount(const std::string& image)
{
  m_udf = udfread_init();
  if (!m_udf)
    return false;

  udfread_block_input* blockInput{m_blockInput.GetBlockInput(image)};
  if (!blockInput)
  {
    udfread_close(m_udf);
    m_udf = nullptr;
    return false;
  }

  if (udfread_open_input(m_udf, blockInput) < 0)
  {
    blockInput->close(blockInput);
    udfread_close(m_udf);
    m_udf = nullptr;
    return false;
  }

  return true;
}

std::shared_ptr<CUDFContext> CUDFContext::Get(const std::string& image, UDFMountMode mode)
{
  MountRegistry& registry{GetMountRegistry()};

  EnsureCleanupThread();

  std::unique_lock lock(registry.lock);

  if (const auto it{registry.mounts.find(image)}; it != registry.mounts.end())
  {
    if (auto context = it->second.context.lock())
    {
      // Take the player's reference first. Later file/dir opens share the same
      // volume without reinstating the grace period, even during bd_close.
      if (mode == UDFMountMode::PLAYBACK)
        it->second.keepAlive.reset();
      it->second.lastUsed = std::chrono::steady_clock::now();
      return context;
    }
    registry.mounts.erase(it);
  }

  // Cannot use make_shared as the constructor is private
  std::shared_ptr<CUDFContext> context{new CUDFContext()};
  if (!context->Mount(image))
    return nullptr;

  // One line per mount, so a run of reads that is sharing one mount is distinguishable from one
  // that is re-mounting for every file
  CLog::LogF(LOGDEBUG, "Mounted UDF volume of {}", CURL::GetRedacted(image));

  registry.mounts[image] = MountEntry{context, mode == UDFMountMode::PLAYBACK ? nullptr : context,
                                      std::chrono::steady_clock::now()};

  return context;
}


CUDFMount::CUDFMount(const std::string& path, UDFMountMode mode)
{
  if (const CURL url{path}; url.IsProtocol("udf"))
    m_context = CUDFContext::Get(url.GetHostName(), mode);
}

uint64_t CUDFMount::StartMvc(const std::string& base,
                            const std::string& dependent,
                            uint64_t duration90k,
                            const std::shared_ptr<const std::atomic_bool>& abort)
{
  if (!m_context || !m_context->m_blockInput.CanCacheMvc() || !duration90k ||
      base.size() != 5 || dependent.size() != 5 || base == dependent ||
      base.find_first_not_of("0123456789") != std::string::npos ||
      dependent.find_first_not_of("0123456789") != std::string::npos)
    return 0;

  // Only inspect file descriptors. libudfread keeps the allocation descriptors
  // in the open handle, so subsequent file_lba calls require no media reads.
  auto open = [this](const std::string& name)
  {
    const auto path = "BDMV/STREAM/" + name;
    return std::shared_ptr<UDFFILE>(udfread_file_open(m_context->GetHandle(), path.c_str()),
                                    udfread_file_close);
  };
  const auto ssif = open("SSIF/" + base + ".ssif");
  if (!ssif)
    return 0;
  const auto main = open(base + ".m2ts");
  const auto sub = open(dependent + ".m2ts");
  if (!main || !sub)
    return 0;

  const int64_t bytes = udfread_file_size(ssif.get());
  const int64_t mainBytes = udfread_file_size(main.get());
  const int64_t subBytes = udfread_file_size(sub.get());
  constexpr auto MIN_STREAM = CUDFBlockInput::STREAM_CHANNEL_MIN_SIZE;
  const bool small = mainBytes <= MIN_STREAM && subBytes <= MIN_STREAM;
  if (mainBytes <= 0 || subBytes <= 0 || bytes <= mainBytes ||
      bytes - mainBytes != subBytes || bytes % UDF_BLOCK_SIZE != 0 ||
      bytes / UDF_BLOCK_SIZE > UINT32_MAX)
    return 0;
  if ((mainBytes <= MIN_STREAM || subBytes <= MIN_STREAM) &&
      !(small && m_context->m_blockInput.CanReuseMvcSource()))
    return 0;

  const uint32_t mainLba = udfread_file_lba(main.get(), 0);
  const uint32_t subLba = udfread_file_lba(sub.get(), 0);
  const uint32_t first = std::min(mainLba, subLba);
  const uint32_t second = std::max(mainLba, subLba);
  if (!first || first == second || udfread_file_lba(ssif.get(), 0) != first ||
      bytes / UDF_BLOCK_SIZE > UINT32_MAX - first)
    return 0;

  // A short intro can consist of just one extent per view. Verify both
  // complete mappings before borrowing any blocks from the metadata path.
  UDFFILE* leading = first == subLba ? sub.get() : main.get();
  const uint32_t gap = second - first;
  if (small)
  {
    UDFFILE* trailing = first == subLba ? main.get() : sub.get();
    if (udfread_file_size(leading) != static_cast<int64_t>(gap) * UDF_BLOCK_SIZE)
      return 0;
    for (uint32_t i = 0; i < bytes / UDF_BLOCK_SIZE; ++i)
    {
      const auto view = i < gap ? udfread_file_lba(leading, i)
                                : udfread_file_lba(trailing, i - gap);
      if (view != first + i || udfread_file_lba(ssif.get(), i) != view)
        return 0;
    }
  }
  // A large pair must switch to the other view and back.
  else if (gap >= udfread_file_size(leading) / UDF_BLOCK_SIZE ||
           udfread_file_lba(leading, gap - 1) != second - 1 ||
           udfread_file_lba(leading, gap) <= second || udfread_file_lba(ssif.get(), gap) != second)
    return 0;

  const int64_t start = static_cast<int64_t>(first) * UDF_BLOCK_SIZE;
  // Validate exactly the part about to be fetched. Stop at any discontinuity.
  // The byte addresses handed to libudfread always come from the original
  // m2ts mappings, including after a jump or on a fragmented image.
  auto contiguous = [ssif, first](int64_t offset, size_t count)
  {
    const int64_t last = (offset + count - 1) / UDF_BLOCK_SIZE;
    for (int64_t block = offset / UDF_BLOCK_SIZE; block <= last; ++block)
    {
      if (udfread_file_lba(ssif.get(), static_cast<uint32_t>(block - first)) != block)
        return false;
    }
    return true;
  };

  // Use the two views together. A play item can use a small excerpt of a
  // much larger clip, so cap the estimated baseline before Kodi's read factor.
  const auto rate = static_cast<uint32_t>(
      std::clamp<uint64_t>(bytes * 99000ULL / duration90k, 1024 * 1024, 16 * 1024 * 1024));
  CLog::Log(LOGDEBUG, "MVC cache pair={}/{} start={} bytes={} rate={}", base, dependent,
            start, bytes, rate);
  return m_context->m_blockInput.StartMvc(start, start + bytes, rate, std::move(contiguous), abort);
}

void CUDFMount::OnMvcSeek(uint64_t token)
{
  if (m_context)
    m_context->m_blockInput.OnMvcSeek(token);
}

void CUDFMount::StopMvc(uint64_t token)
{
  if (m_context)
    m_context->m_blockInput.StopMvc(token);
}


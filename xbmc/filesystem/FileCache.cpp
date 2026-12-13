/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "FileCache.h"

#include "CircularCache.h"
#include "ServiceBroker.h"
#include "URL.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/Thread.h"
#include "utils/log.h"

#include <mutex>

#if !defined(TARGET_WINDOWS)
#include "platform/posix/ConvUtils.h"
#endif

#include <algorithm>
#include <cassert>
#include <inttypes.h>
#include <memory>
#include <new>
#include <utility>

#ifdef TARGET_POSIX
#include "platform/posix/ConvUtils.h"
#endif

using namespace XFILE;

namespace
{
std::chrono::milliseconds GetThrottleWait(uint32_t bytesPerSecond)
{
  const double megabits = bytesPerSecond / 1024.0 / 1024.0 * 8.0;
  return std::chrono::milliseconds(std::clamp(static_cast<int>(110.0 - megabits), 30, 100));
}

// Two logical streams can request interleaved regions of the same physical
// file. Keep the ring's cursor at the furthest delivered byte, even when the
// next request consumes an earlier region. All offsets are absolute.
class CWindowCache final : public CCircularCache
{
public:
  using CCircularCache::CCircularCache;

  using WindowResult = CFileCache::WindowResult;

  // Only for sources where stopping the producer must wait for read() anyway.
  void SetReadPending(bool pending) { m_readPending = pending; }
  bool SourceFailed() const { return m_sourceError; } // After joining the producer.

  void MarkSourceError()
  {
    std::lock_guard lock(m_sync);
    m_sourceError = true;
  }

  WindowResult ReadAt(int64_t offset,
                      char* buffer,
                      size_t size,
                      std::atomic<int64_t>& highWater,
                      const std::atomic_bool* abort)
  {
    std::unique_lock lock(m_sync);
    if (offset < m_beg || offset - m_end > static_cast<int64_t>(m_size_back) ||
        size > m_size_back)
      return WindowResult::MISS;

    const int64_t end = offset + static_cast<int64_t>(size);
    if (end > m_end)
    {
      // Free space before waiting. A forward gap and the request each fit
      // in one quarter of the ring, leaving room for a full producer chunk.
      m_cur = std::max(m_cur, std::min(offset, m_end));
      highWater = m_cur;
      m_space.Set();
      auto deadline = std::chrono::steady_clock::now() + 10s;
      while (end > m_end)
      {
        if (abort && abort->load())
          return WindowResult::MISS;
        if (IsEndOfInput())
          return m_sourceError ? WindowResult::IO_ERROR : WindowResult::MISS;
        if (std::chrono::steady_clock::now() >= deadline)
        {
          // Restarting an uninterruptible read would first wait for it to
          // finish and then discard its result. Keep checking abort and EOF.
          if (!m_readPending)
            return WindowResult::IO_ERROR;
          CLog::Log(LOGDEBUG, "MVC cache waiting for source at offset={}", m_end);
          deadline = std::chrono::steady_clock::now() + 10s;
        }
        lock.unlock();
        m_written.Wait(50ms);
        lock.lock();
      }
    }

    // Keep the lock across both halves of a wrapped read and restore the
    // high water mark before allowing the producer to reclaim any space.
    const int64_t previous = m_cur;
    m_cur = offset;
    while (size > 0)
    {
      const int n = ReadFromCache(buffer, size);
      if (n <= 0)
      {
        m_cur = previous;
        return WindowResult::MISS;
      }
      buffer += n;
      size -= n;
    }
    m_cur = std::max(previous, m_cur);
    highWater = m_cur;
    return WindowResult::HIT;
  }

  void EndOfInput() override
  {
    std::lock_guard lock(m_sync);
    CCircularCache::EndOfInput();
    m_written.Set();
  }

private:
  bool m_sourceError{false};
  std::atomic_bool m_readPending{false};
};
} // namespace

class CWriteRate
{
public:
  CWriteRate() : m_stamp(std::chrono::steady_clock::now()), m_time(std::chrono::milliseconds(0))
  {
    m_pos   = 0;
    m_size = 0;
  }

  void Reset(int64_t pos, bool bResetAll = true)
  {
    m_stamp = std::chrono::steady_clock::now();
    m_pos   = pos;

    if (bResetAll)
    {
      m_size  = 0;
      m_time = std::chrono::milliseconds(0);
    }
  }

  uint32_t Rate(int64_t pos, uint32_t time_bias = 0)
  {
    auto ts = std::chrono::steady_clock::now();

    m_size += (pos - m_pos);
    m_time += std::chrono::duration_cast<std::chrono::milliseconds>(ts - m_stamp);
    m_pos = pos;
    m_stamp = ts;

    if (m_time == std::chrono::milliseconds(0))
      return 0;

    return static_cast<uint32_t>(1000 * (m_size / (m_time.count() + time_bias)));
  }

private:
  std::chrono::time_point<std::chrono::steady_clock> m_stamp;
  int64_t  m_pos;
  std::chrono::milliseconds m_time;
  int64_t  m_size;
};

CFileCache::CFileCache(const unsigned int flags)
  : CThread("FileCache"), m_fileSize(0), m_flags(flags)
{
}

CFileCache::~CFileCache()
{
  Close();
}

IFile *CFileCache::GetFileImp() const {
  return m_source.GetImplementation();
}

bool CFileCache::Open(const CURL& url)
{
  return Open(url, {});
}

bool CFileCache::Open(const CURL& url, const std::function<void(CFile&, unsigned int)>& attach)
{
  Close();

  std::lock_guard lock(m_sync);

  m_sourcePath = url.GetRedacted();

  CLog::Log(LOGDEBUG, "CFileCache::{} - <{}> opening", __FUNCTION__, m_sourcePath);

  // A cache source must not create another cache or stream buffer.
  constexpr unsigned int sourceFlags = READ_NO_CACHE | READ_TRUNCATED | READ_NO_BUFFER;
  if (attach)
    attach(m_source, sourceFlags);
  else if (!m_source.Open(url.Get(), sourceFlags))
  {
    CLog::Log(LOGERROR, "CFileCache::{} - <{}> failed to open", __FUNCTION__, m_sourcePath);
    Close();
    return false;
  }

  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  if (!settings)
    return false;

  const unsigned int cacheMemSize =
      settings->GetInt(CSettings::SETTING_FILECACHE_MEMORYSIZE) * 1024 * 1024;

  m_source.IoControl(IOCTRL_SET_CACHE, this);

  bool retry = false;
  m_source.IoControl(IOCTRL_SET_RETRY, &retry); // We already handle retrying ourselves

  // check if source can seek
  m_seekPossible = m_source.IoControl(IOCTRL_SEEK_POSSIBLE, nullptr);

  // Determine the best chunk size we can use
  m_chunkSize = CFile::DetermineChunkSize(m_source.GetChunkSize(),
                                          settings->GetInt(CSettings::SETTING_FILECACHE_CHUNKSIZE));
  CLog::Log(LOGDEBUG,
            "CFileCache::{} - <{}> source chunk size is {}, setting cache chunk size to {}",
            __FUNCTION__, m_sourcePath, m_source.GetChunkSize(), m_chunkSize);

  m_fileSize = m_source.GetLength();

  if (!m_pCache)
  {
    if (cacheMemSize == 0)
    {
      // Use cache on disk
      m_pCache = std::make_unique<CSimpleFileCache>();
      m_forwardCacheSize = 0;
      m_maxForward = m_fileSize;
    }
    else
    {
      size_t cacheSize;
      if (m_fileSize > 0 && m_fileSize < cacheMemSize && !(m_flags & READ_AUDIO_VIDEO))
      {
        // Cap cache size by filesize, but not for audio/video files as those may grow.
        // We don't need to take into account READ_MULTI_STREAM here as that's only used for audio/video
        cacheSize = m_fileSize;

        // Cap chunk size by cache size
        if (m_chunkSize > cacheSize)
          m_chunkSize = cacheSize;
      }
      else
      {
        cacheSize = cacheMemSize;

        // NOTE: READ_MULTI_STREAM is only used with READ_AUDIO_VIDEO
        if (m_flags & READ_MULTI_STREAM)
        {
          // READ_MULTI_STREAM requires double buffering, so use half the amount of memory for each buffer
          cacheSize /= 2;
        }

        // Make sure cache can at least hold 2 chunks
        if (cacheSize < m_chunkSize * 2)
          cacheSize = m_chunkSize * 2;
      }

      if (m_flags & READ_MULTI_STREAM)
        CLog::Log(LOGDEBUG, "CFileCache::{} - <{}> using double memory cache each sized {} bytes",
                  __FUNCTION__, m_sourcePath, cacheSize);
      else
        CLog::Log(LOGDEBUG, "CFileCache::{} - <{}> using single memory cache sized {} bytes",
                  __FUNCTION__, m_sourcePath, cacheSize);

      const size_t back = cacheSize / 4;
      const size_t front = cacheSize - back;

      m_pCache = std::make_unique<CCircularCache>(front, back);
      m_forwardCacheSize = front;
      m_maxForward = m_forwardCacheSize;
    }

    if (m_flags & READ_MULTI_STREAM)
    {
      // If READ_MULTI_STREAM flag is set: Double buffering is required
      m_pCache = std::make_unique<CDoubleCache>(m_pCache.release());
    }
  }

  // open cache strategy
  if (!m_pCache || m_pCache->Open() != CACHE_RC_OK)
  {
    CLog::Log(LOGERROR, "CFileCache::{} - <{}> failed to open cache", __FUNCTION__, m_sourcePath);
    Close();
    return false;
  }

  StartCache(0, 1024 * 1024);
  return true;
}

size_t CFileCache::WindowHistory()
{
  const auto component = CServiceBroker::GetSettingsComponent();
  const auto settings = component ? component->GetSettings() : nullptr;
  const int memory = settings ? settings->GetInt(CSettings::SETTING_FILECACHE_MEMORYSIZE) : 0;
  constexpr size_t MIB = 1024 * 1024;
  if (memory <= 0 || static_cast<size_t>(memory) > UINT32_MAX / MIB)
    return 0;
  return static_cast<size_t>(memory) * MIB / 4;
}

bool CFileCache::OpenWindow(const std::shared_ptr<CFile>& source,
                            int64_t start,
                            int64_t end,
                            uint32_t rate,
                            std::function<bool(int64_t, size_t)> validate,
                            WindowMode mode)
{
  Close();
  std::lock_guard lock(m_sync);
  if (!source || start < 0 || end <= start || !rate || source->GetPosition() != start)
    return false;
  if (mode == WindowMode::REUSABLE)
  {
    // UDF has already sought to start. Check the actual media handle too,
    // as another VFS may have handled the second open.
    if (source->IoControl(IOCTRL_IS_NETWORK_SHARE, nullptr) != 1 &&
        source->IoControl(IOCTRL_IS_NETWORK_MOUNT, nullptr) != 1)
      return false;
  }
  else if (source->IoControl(IOCTRL_CANCEL_POSSIBLE, nullptr) != 1)
    return false;

  const auto component = CServiceBroker::GetSettingsComponent();
  const auto settings = component ? component->GetSettings() : nullptr;
  if (!settings)
    return false;

  const int chunk = CFile::DetermineChunkSize(
      source->GetChunkSize(), settings->GetInt(CSettings::SETTING_FILECACHE_CHUNKSIZE));
  // Disk caching or insufficient capacity for a bounded lookahead.
  size_t back = WindowHistory();
  if (chunk <= 0 || static_cast<size_t>(chunk) > back)
    return false;
  // A short mounted intro can fit in less than the configured history alone.
  // Retain room for a full producer chunk even on very small clips.
  if (mode == WindowMode::REUSABLE && static_cast<uint64_t>(end - start) < back)
    back = std::max<size_t>(chunk, end - start);

  auto cache = std::make_unique<CWindowCache>(3 * back, back);
  if (cache->Open() != CACHE_RC_OK)
    return false;
  cache->Reset(start);
  m_pCache = std::move(cache);
  m_fileSize = end;
  m_windowSource = source;
  m_windowMode = mode;
  m_windowValidate = std::move(validate);
  m_windowStart = start;
  m_sourcePath = "sequential window";
  m_seekPossible = 0;
  m_chunkSize = chunk;
  m_maxForward = m_forwardCacheSize = 3 * back;
  CLog::Log(LOGDEBUG,
            "MVC cache open start={} end={} memoryMiB={} chunk={} rate={} reusable={}", start,
            end, back * 4 / (1024 * 1024), chunk, rate, mode == WindowMode::REUSABLE);
  StartCache(start, rate);
  return true;
}

CFileCache::WindowResult CFileCache::ReadWindow(int64_t offset,
                                                void* buffer,
                                                size_t size,
                                                const std::atomic_bool* abort)
{
  std::lock_guard lock(m_sync);
  const int64_t end = m_fileSize;
  if (!m_windowSource || !buffer || offset < 0 || offset > end ||
      size > static_cast<uint64_t>(end - offset))
    return WindowResult::MISS;
  return static_cast<CWindowCache&>(*m_pCache)
      .ReadAt(offset, static_cast<char*>(buffer), size, m_readPos, abort);
}

void CFileCache::StartCache(int64_t start, uint32_t rate)
{
  m_readPos = start;
  m_writePos = start;
  m_deferredEofPos.store(-1, std::memory_order_relaxed);
  m_writeRate = rate;
  m_writeRateActual = 0;
  m_writeRateLowSpeed = 0;
  m_bFilling = true;
  m_seekEvent.Reset();
  m_seekEnded.Reset();

  CThread::Create(false);
}

void CFileCache::Process()
{
  if (!m_pCache)
  {
    CLog::Log(LOGERROR, "CFileCache::{} - <{}> sanity failed. no cache strategy", __FUNCTION__,
              m_sourcePath);
    return;
  }

  // create our read buffer
  std::unique_ptr<char[]> buffer(new (std::nothrow) char[m_chunkSize]);
  if (buffer == nullptr)
  {
    CLog::Log(LOGERROR, "CFileCache::{} - <{}> failed to allocate read buffer", __FUNCTION__,
              m_sourcePath);
    return;
  }

  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  if (!settings)
    return;

  float readFactor = settings->GetInt(CSettings::SETTING_FILECACHE_READFACTOR) / 100.0f;

  const bool useAdaptativeReadFactor = (readFactor < 1.0f);

  CWriteRate limiter;
  CWriteRate average;
  limiter.Reset(m_writePos);
  average.Reset(m_writePos);
  CFile& source = m_windowSource ? *m_windowSource : m_source;
  auto* reusable = m_windowSource && m_windowMode == WindowMode::REUSABLE
                       ? static_cast<CWindowCache*>(m_pCache.get())
                       : nullptr;

  while (!m_bStop)
  {
    // Update filesize
    if (!m_windowSource)
      m_fileSize = m_source.GetLength();
    if (m_bStop)
      break;

    // check for seek events
    if (m_seekEvent.Wait(0ms))
    {
      if (m_windowSource) // Only StopThread may signal a sequential window.
        break;
      m_seekEvent.Reset();
      const int64_t cacheMaxPos = m_pCache->CachedDataEndPosIfSeekTo(m_seekPos);
      const bool cacheReachEOF = (cacheMaxPos == m_fileSize);

      bool sourceSeekFailed = false;
      if (!cacheReachEOF)
      {
        m_nSeekResult = m_source.Seek(cacheMaxPos, SEEK_SET);
        if (m_nSeekResult != cacheMaxPos)
        {
          CLog::Log(LOGERROR, "CFileCache::{} - <{}> error {} seeking. Seek returned {}",
                    __FUNCTION__, m_sourcePath, GetLastError(), m_nSeekResult);
          m_seekPossible = m_source.IoControl(IOCTRL_SEEK_POSSIBLE, nullptr);
          m_nSeekResult = -1;
          sourceSeekFailed = true;
        }
      }

      if (!sourceSeekFailed)
      {
        const bool bCompleteReset = m_pCache->Reset(m_seekPos);
        m_readPos = m_seekPos;
        m_writePos = m_pCache->CachedDataEndPos();
        assert(m_writePos == cacheMaxPos);
        average.Reset(m_writePos, bCompleteReset); // Can only recalculate new average from scratch after a full reset (empty cache)
        limiter.Reset(m_writePos);
        m_nSeekResult = m_seekPos;
        if (bCompleteReset)
        {
          CLog::Log(LOGDEBUG,
                    "CFileCache::{} - <{}> cache completely reset for seek to position {}",
                    __FUNCTION__, m_sourcePath, m_seekPos);
          m_bFilling = true;
          m_writeRateLowSpeed = 0;
        }
      }

      m_seekEnded.Set();
    }

    // variable read factor based on cache level
    if (useAdaptativeReadFactor)
    {
      // cache level [0.0 - 1.0]
      const double level =
          static_cast<double>(m_writePos - m_readPos.load(std::memory_order_relaxed)) / m_maxForward;
      readFactor = static_cast<float>(level * -2.5 + 4.0); // read factor [4.0x - 1.5x]
    }

    while (const uint32_t writeRate = m_writeRate.load(std::memory_order_relaxed))
    {
      const double targetRate = writeRate * static_cast<double>(readFactor);
      if (m_writePos - m_readPos.load(std::memory_order_relaxed) < targetRate)
      {
        limiter.Reset(m_writePos);
        break;
      }

      if (limiter.Rate(m_writePos) < targetRate)
        break;

      if (m_seekEvent.Wait(GetThrottleWait(writeRate)))
      {
        if (!m_bStop)
          m_seekEvent.Set();
        break;
      }
    }

    if (m_bStop)
      break;
    const int64_t maxWrite = m_pCache->GetMaxWriteSize(m_chunkSize);
    int64_t maxSourceRead = m_chunkSize;
    // Cap source read size by space available between current write position and EOF
    if (m_fileSize != 0)
      maxSourceRead = std::min(maxSourceRead, m_fileSize - m_writePos);

    /* Only read from source if there's enough write space in the cache
     * else we may keep disposing data and seeking back on (slow) source
     */
    if (maxWrite < maxSourceRead)
    {
      // Wait until sufficient cache write space is available
      m_pCache->m_space.Wait(5ms);
      continue;
    }

    ssize_t iRead = 0;
    if (maxSourceRead > 0)
    {
      if (m_windowValidate && !m_windowValidate(m_writePos, maxSourceRead))
      {
        CLog::Log(LOGDEBUG, "MVC cache boundary offset={} size={}", m_writePos, maxSourceRead);
        break;
      }
      if (m_bStop)
        break;
      if (reusable)
        reusable->SetReadPending(true);
      iRead = source.Read(buffer.get(), maxSourceRead);
    }
    if (iRead <= 0)
    {
      if (m_windowSource)
      {
        // OnExit signals EOF for every exit, including a rejected mapping.
        // Report only a failed source read before the known end as retryable.
        if (maxSourceRead > 0 && (reusable || !m_bStop))
          static_cast<CWindowCache&>(*m_pCache).MarkSourceError();
        break;
      }

      // Check for actual EOF and retry as long as we still have data in our cache
      if (m_writePos < m_fileSize && m_pCache->WaitForData(0, 0ms) > 0)
      {
        CLog::Log(LOGWARNING, "CFileCache::{} - <{}> source read returned {}! Will retry",
                  __FUNCTION__, m_sourcePath, iRead);

        // Wait a bit:
        if (m_seekEvent.Wait(2000ms))
        {
          if (!m_bStop)
            m_seekEvent.Set(); // hack so that later we realize seek is needed
        }

        // and retry:
        continue; // while (!m_bStop)
      }
      else
      {
        if (iRead < 0)
          CLog::Log(LOGERROR,
                    "{} - <{}> source read failed with {}!", __FUNCTION__, m_sourcePath, iRead);
        else if (m_fileSize == 0)
          CLog::Log(LOGDEBUG,
                    "CFileCache::{} - <{}> source read didn't return any data! Hit eof(?)",
                    __FUNCTION__, m_sourcePath);
        else if (m_writePos < m_fileSize)
          CLog::Log(LOGERROR,
                    "CFileCache::{} - <{}> source read didn't return any data before eof!",
                    __FUNCTION__, m_sourcePath);
        else
          CLog::Log(LOGDEBUG, "CFileCache::{} - <{}> source read hit eof", __FUNCTION__,
                    m_sourcePath);

        m_pCache->EndOfInput();

        // The thread event will now also cause the wait of an event to return a false.
        if (AbortableWait(m_seekEvent) == WAIT_SIGNALED)
        {
          m_pCache->ClearEndOfInput();
          if (!m_bStop)
            m_seekEvent.Set(); // hack so that later we realize seek is needed
        }
        else
          break; // while (!m_bStop)
      }
    }

    int iTotalWrite = 0;
    while (!m_bStop && (iTotalWrite < iRead))
    {
      int iWrite = 0;
      iWrite = m_pCache->WriteToCache(buffer.get() + iTotalWrite, iRead - iTotalWrite);

      // write should always work. all handling of buffering and errors should be
      // done inside the cache strategy. only if unrecoverable error happened, WriteToCache would return error and we break.
      if (iWrite < 0)
      {
        CLog::Log(LOGERROR, "CFileCache::{} - <{}> error writing to cache", __FUNCTION__,
                  m_sourcePath);
        m_bStop = true;
        break;
      }
      else if (iWrite == 0)
      {
        m_pCache->m_space.Wait(5ms);
      }

      iTotalWrite += iWrite;

      // check if seek was asked. otherwise if cache is full we'll freeze.
      if (m_seekEvent.Wait(0ms))
      {
        if (!m_bStop)
          m_seekEvent.Set(); // make sure we get the seek event later.
        break;
      }
    }

    m_writePos += iTotalWrite;
    if (reusable)
      reusable->SetReadPending(false);

    // under estimate write rate by a second, to
    // avoid uncertainty at start of caching
    const uint32_t actualRate = average.Rate(m_writePos, 1000);
    m_writeRateActual.store(actualRate, std::memory_order_relaxed);

   /* NOTE: We can only reliably test for low speed condition, when the cache is *really*
    * filling. This is because as soon as it's full the average-
    * rate will become approximately the current-rate which can flag false
    * low read-rate conditions.
    */
    if (m_bFilling && m_forwardCacheSize != 0)
    {
      const int64_t forward = m_pCache->WaitForData(0, 0ms);
      if (forward + m_chunkSize >= m_forwardCacheSize)
      {
        if (actualRate < m_writeRate.load(std::memory_order_relaxed))
          m_writeRateLowSpeed.store(actualRate, std::memory_order_relaxed);

        m_bFilling = false;
      }
    }
  }
}

void CFileCache::OnExit()
{
  m_bStop = true;

  // make sure cache is set to mark end of file (read may be waiting).
  if (m_pCache)
    m_pCache->EndOfInput();

  // just in case someone's waiting...
  m_seekEnded.Set();
}

bool CFileCache::Exists(const CURL& url)
{
  return CFile::Exists(url.Get());
}

int CFileCache::Stat(const CURL& url, struct __stat64* buffer)
{
  return CFile::Stat(url.Get(), buffer);
}

ssize_t CFileCache::Read(void* lpBuf, size_t uiBufSize)
{
  std::lock_guard lock(m_sync);
  if (!m_pCache)
  {
    CLog::Log(LOGERROR, "CFileCache::{} - <{}> sanity failed. no cache strategy!", __FUNCTION__,
              m_sourcePath);
    return -1;
  }
  int64_t iRc;

  if (uiBufSize > SSIZE_MAX)
    uiBufSize = SSIZE_MAX;

  const int64_t deferredEof = m_deferredEofPos.load(std::memory_order_acquire);
  if (deferredEof >= 0)
  {
    const int64_t curFileSize = m_fileSize.load(std::memory_order_relaxed);
    if (curFileSize <= deferredEof)
      return 0;

    // File grew past the deferred EOF position (e.g. active recording): materialize seek now
    if (SeekInternal(deferredEof) != deferredEof)
      return -1;
    m_deferredEofPos.store(-1, std::memory_order_release);
  }

retry:
  // attempt to read
  iRc = m_pCache->ReadFromCache((char *)lpBuf, uiBufSize);
  if (iRc > 0)
  {
    m_readPos.fetch_add(iRc, std::memory_order_relaxed);
    return (int)iRc;
  }

  if (iRc == CACHE_RC_WOULD_BLOCK)
  {
    // just wait for some data to show up
    iRc = m_pCache->WaitForData(1, 10s);
    if (iRc > 0)
      goto retry;
  }

  if (iRc == CACHE_RC_TIMEOUT)
  {
    CLog::Log(LOGWARNING, "CFileCache::{} - <{}> timeout waiting for data", __FUNCTION__,
              m_sourcePath);
    return -1;
  }

  if (iRc == 0)
    return 0;

  // unknown error code
  CLog::Log(LOGERROR, "CFileCache::{} - <{}> cache strategy returned unknown error code {}",
            __FUNCTION__, m_sourcePath, (int)iRc);
  return -1;
}

int64_t CFileCache::SeekInternal(int64_t iTarget)
{
  if (iTarget == m_readPos.load(std::memory_order_relaxed))
    return iTarget;

  if ((m_nSeekResult = m_pCache->Seek(iTarget)) != iTarget)
  {
    if (m_seekPossible == 0)
      return m_nSeekResult;

    // Never request closer to end than one chunk. Speeds up tag reading
    m_seekPos = std::min(iTarget, std::max((int64_t)0, m_fileSize - m_chunkSize));

    m_seekEvent.Set();
    while (!m_seekEnded.Wait(100ms))
    {
      // SeekEnded will never be set if FileCache thread is not running
      if (!CThread::IsRunning())
      {
        m_seekEvent.Reset();
        return -1;
      }
    }

    if (m_nSeekResult != m_seekPos)
    {
      m_seekEvent.Reset();
      return -1;
    }

    /* wait for any remaining data */
    if(m_seekPos < iTarget)
    {
      CLog::Log(LOGDEBUG, "CFileCache::{} - <{}> waiting for position {}", __FUNCTION__,
                m_sourcePath, iTarget);
      if (m_pCache->WaitForData(static_cast<uint32_t>(iTarget - m_seekPos), 10s) <
          iTarget - m_seekPos)
      {
        CLog::Log(LOGWARNING, "CFileCache::{} - <{}> failed to get remaining data", __FUNCTION__,
                  m_sourcePath);
        m_seekEvent.Reset();
        return -1;
      }
      m_pCache->Seek(iTarget);
    }
    m_readPos = iTarget;
    m_seekEvent.Reset();
  }
  else
    m_readPos = iTarget;

  return iTarget;
}

int64_t CFileCache::Seek(int64_t iFilePosition, int iWhence)
{
  std::lock_guard lock(m_sync);

  if (!m_pCache)
  {
    CLog::Log(LOGERROR, "CFileCache::{} - <{}> sanity failed. no cache strategy!", __FUNCTION__,
              m_sourcePath);
    return -1;
  }

  const int64_t deferredEof = m_deferredEofPos.load(std::memory_order_acquire);
  const int64_t iCurPos =
      (deferredEof >= 0) ? deferredEof : m_readPos.load(std::memory_order_relaxed);
  const int64_t fileSize = m_fileSize.load(std::memory_order_relaxed);
  int64_t iTarget = iFilePosition;
  if (iWhence == SEEK_END)
    iTarget = fileSize + iTarget;
  else if (iWhence == SEEK_CUR)
    iTarget = iCurPos + iTarget;
  else if (iWhence != SEEK_SET)
    return -1;

  if (iTarget < 0)
    return -1;

  // Defer exact-EOF seeks (commonly issued by libbluray file_size() / FFmpeg avio_size() as
  // Seek(0, SEEK_END) immediately followed by Seek(pos, SEEK_SET)) so we do not reset the
  // cache and force redundant source seeks/reconnects when no bytes exist to read at EOF.
  if (fileSize > 0 && iTarget == fileSize && m_seekPossible != 0)
  {
    m_deferredEofPos.store(iTarget, std::memory_order_release);
    return iTarget;
  }

  const int64_t ret = SeekInternal(iTarget);
  if (ret == iTarget)
    m_deferredEofPos.store(-1, std::memory_order_release);
  return ret;
}

void CFileCache::Close()
{
  CloseWindow();
}

std::shared_ptr<CFile> CFileCache::CloseWindow()
{
  StopThread();

  std::lock_guard lock(m_sync);
  std::shared_ptr<CFile> reusable;
  m_deferredEofPos.store(-1, std::memory_order_release);
  if (m_pCache)
    m_pCache->Close();

  if (m_windowSource)
  {
    CLog::Log(LOGDEBUG, "MVC cache close start={} filled={} forward={}", m_windowStart,
              m_writePos - m_windowStart, m_writePos - m_readPos.load());
    if (m_windowMode == WindowMode::REUSABLE &&
        !static_cast<CWindowCache&>(*m_pCache).SourceFailed())
      reusable = std::move(m_windowSource);
    m_windowValidate = {};
    m_pCache.reset();
    m_windowSource.reset();
  }
  m_source.Close();
  return reusable;
}

int64_t CFileCache::GetPosition()
{
  const int64_t deferredEof = m_deferredEofPos.load(std::memory_order_acquire);
  return (deferredEof >= 0) ? deferredEof : m_readPos.load(std::memory_order_relaxed);
}

int64_t CFileCache::GetLength()
{
  return m_fileSize;
}

void CFileCache::StopThread(bool bWait /*= true*/)
{
  m_bStop = true;
  if (m_windowSource && m_windowMode == WindowMode::CANCELLABLE)
    m_windowSource->IoControl(IOCTRL_CANCEL, nullptr);
  //Process could be waiting for seekEvent
  m_seekEvent.Set();
  CThread::StopThread(bWait);
}

const std::string CFileCache::GetProperty(XFILE::FileProperty type, const std::string &name) const
{
  if (!m_source.GetImplementation())
    return IFile::GetProperty(type, name);

  return m_source.GetImplementation()->GetProperty(type, name);
}

int CFileCache::IoControl(EIoControl request, void* param)
{
  if (request == IOCTRL_CACHE_STATUS)
  {
    auto status = (SCacheStatus*)param;
    status->maxforward = m_maxForward;
    status->forward = m_pCache->WaitForData(0, 0ms);
    status->maxrate = m_writeRate.load(std::memory_order_relaxed);
    status->currate = m_writeRateActual.load(std::memory_order_relaxed);
    status->lowrate = m_writeRateLowSpeed.exchange(0, std::memory_order_relaxed);
    return 0;
  }

  if (request == IOCTRL_CACHE_SETRATE)
  {
    const uint32_t writeRate = *static_cast<uint32_t*>(param);
    m_writeRate.store(writeRate, std::memory_order_relaxed);

    CLog::Log(LOGDEBUG,
              "CFileCache::IoControl - setting maxRate to {:.2f} Mbit/s with processWait of {} ms",
              writeRate / 1024.0 / 1024.0 * 8.0, GetThrottleWait(writeRate).count());
    return 0;
  }

  if (request == IOCTRL_SEEK_POSSIBLE)
    return m_seekPossible;

  return -1;
}

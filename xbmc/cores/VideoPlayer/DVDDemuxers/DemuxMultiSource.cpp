/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DemuxMultiSource.h"

#include "DVDDemuxUtils.h"
#include "DVDFactoryDemuxer.h"
#include "DVDInputStreams/DVDInputStream.h"
#include "Util.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "utils/log.h"

#include <algorithm>

CDemuxMultiSource::CDemuxMultiSource() = default;

CDemuxMultiSource::~CDemuxMultiSource()
{
  Dispose();
}

void CDemuxMultiSource::Abort()
{
  m_aborted.store(true, std::memory_order_relaxed);

  std::vector<DemuxPtr> demuxers;
  {
    std::lock_guard lock(m_demuxerMutex);
    demuxers.reserve(m_demuxerMap.size());
    for (const auto& entry : m_demuxerMap)
      demuxers.push_back(entry.second);
  }
  for (const auto& demuxer : demuxers)
    demuxer->Abort();
}

void CDemuxMultiSource::Dispose()
{
  std::shared_ptr<InputStreamMultiStreams> input;
  decltype(m_DemuxerToInputStreamMap) demuxerInputs;
  decltype(m_demuxerMap) demuxers;
  DemuxQueue queue;
  {
    std::lock_guard lock(m_demuxerMutex);
    input = std::move(m_pInput);
    demuxerInputs.swap(m_DemuxerToInputStreamMap);
    demuxers.swap(m_demuxerMap);
    queue.swap(m_demuxerQueue);
  }
}

void CDemuxMultiSource::EnableStream(int64_t demuxerId, int id, bool enable)
{
  auto iter = m_demuxerMap.find(demuxerId);
  if (iter != m_demuxerMap.end())
  {
    DemuxPtr demuxer = iter->second;
    demuxer->EnableStream(demuxerId, id, enable);
  }
}

void CDemuxMultiSource::Flush()
{
  for (auto& iter : m_demuxerMap)
    iter.second->Flush();
}

int CDemuxMultiSource::GetNrOfStreams() const
{
  int streamsCount = 0;
  for (auto& iter : m_demuxerMap)
    streamsCount += iter.second->GetNrOfStreams();

  return streamsCount;
}

CDemuxStream* CDemuxMultiSource::GetStream(int64_t demuxerId, int iStreamId) const
{
  auto iter = m_demuxerMap.find(demuxerId);
  if (iter != m_demuxerMap.end())
  {
    return iter->second->GetStream(demuxerId, iStreamId);
  }
  else
    return nullptr;
}

std::vector<CDemuxStream*> CDemuxMultiSource::GetStreams() const
{
  std::vector<CDemuxStream*> streams;

  for (auto& iter : m_demuxerMap)
  {
    for (auto& stream : iter.second->GetStreams())
    {
      streams.push_back(stream);
    }
  }
  return streams;
}

std::string CDemuxMultiSource::GetStreamCodecName(int64_t demuxerId, int iStreamId)
{
  auto iter = m_demuxerMap.find(demuxerId);
  if (iter != m_demuxerMap.end())
  {
    return iter->second->GetStreamCodecName(demuxerId, iStreamId);
  }
  else
    return "";
};

int CDemuxMultiSource::GetStreamLength()
{
  int length = 0;
  for (auto& iter : m_demuxerMap)
  {
    length = std::max(length, iter.second->GetStreamLength());
  }

  return length;
}

bool CDemuxMultiSource::Open(const std::shared_ptr<CDVDInputStream>& pInput)
{
  m_pInput = std::dynamic_pointer_cast<InputStreamMultiStreams>(pInput);
  if (!m_pInput)
    return false;

  std::vector<InputStreamPtr> inputStreams;
  {
    std::lock_guard lock(m_pInput->m_streamsMutex);
    inputStreams = m_pInput->m_InputStreams;
  }

  const auto cancelled = [this] {
    return m_aborted.load(std::memory_order_relaxed) || m_pInput->Aborted();
  };

  for (size_t i = 0; i < inputStreams.size() && !cancelled(); ++i)
  {
    const auto& input = inputStreams[i];
    auto demuxer = DemuxPtr(CDVDFactoryDemuxer::CreateDemuxer(input));
    if (cancelled())
      break;

    if (!demuxer)
    {
      // The player can retry opening the primary input after a disc navigation event.
      if (i == 0)
        break;

      std::lock_guard lock(m_pInput->m_streamsMutex);
      if (cancelled())
        break;
      auto& streams = m_pInput->m_InputStreams;
      const auto failed = std::find(streams.begin(), streams.end(), input);
      if (failed != streams.end())
        streams.erase(failed);
    }
    else
    {
      SetMissingStreamDetails(demuxer);

      std::lock_guard lock(m_demuxerMutex);
      if (cancelled())
        break;
      m_demuxerMap[demuxer->GetDemuxerId()] = demuxer;
      m_DemuxerToInputStreamMap[demuxer] = input;
      m_demuxerQueue.emplace(-1.0, demuxer);
    }
  }

  if (!cancelled() && !m_demuxerMap.empty())
    return true;

  Dispose();
  return false;
}

bool CDemuxMultiSource::Reset()
{
  bool ret = true;
  for (auto& iter : m_demuxerMap)
  {
    if (!iter.second->Reset())
      ret = false;
  }
  return ret;
}

DemuxPacket* CDemuxMultiSource::Read()
{
  DemuxPtr currentDemuxer;
  {
    std::lock_guard lock(m_demuxerMutex);
    if (m_demuxerQueue.empty())
      return nullptr;

    currentDemuxer = m_demuxerQueue.top().second;
    m_demuxerQueue.pop();
  }

  if (!currentDemuxer)
    return nullptr;

  DemuxPacket* packet = currentDemuxer->Read();
  if (packet)
  {
    double readTime = 0;
    if (packet->dts != DVD_NOPTS_VALUE)
      readTime = packet->dts;
    else
      readTime = packet->pts;
    std::lock_guard lock(m_demuxerMutex);
    m_demuxerQueue.emplace(readTime, currentDemuxer);
  }
  else
  {
    auto input = m_DemuxerToInputStreamMap.find(currentDemuxer);
    if (input != m_DemuxerToInputStreamMap.end())
    {
      if (input->second->IsEOF())
      {
        CLog::Log(LOGDEBUG, "{} - Demuxer for file {} is at eof, removed it from the queue",
                  __FUNCTION__, CURL::GetRedacted(currentDemuxer->GetFileName()));
      }
      else
      {
        std::lock_guard lock(m_demuxerMutex);
        m_demuxerQueue.emplace(-1.0, currentDemuxer);
      }
    }
  }

  return packet;
}

bool CDemuxMultiSource::SeekTime(double time, bool backwards, double* startpts)
{
  auto demuxerQueue = DemuxQueue();
  bool ret = false;
  InputStreamPtr primaryInput;
  if (m_pInput)
  {
    std::lock_guard lock(m_pInput->m_streamsMutex);
    if (!m_pInput->m_InputStreams.empty())
      primaryInput = m_pInput->m_InputStreams.front();
  }

  DemuxPtr primaryDemuxer;
  if (primaryInput)
  {
    for (auto& iter : m_demuxerMap)
    {
      const auto inIt = m_DemuxerToInputStreamMap.find(iter.second);
      if (inIt != m_DemuxerToInputStreamMap.end() && inIt->second == primaryInput)
      {
        primaryDemuxer = iter.second;
        break;
      }
    }
  }

  if (primaryDemuxer)
  {
    double localStartPts = DVD_NOPTS_VALUE;
    double* ptsOut = startpts ? startpts : &localStartPts;
    if (!primaryDemuxer->SeekTime(time, false, ptsOut))
    {
      CLog::Log(LOGDEBUG, "{} - failed to start primary demuxer from: {:f}", __FUNCTION__, time);
      return false;
    }
    const double queuePts = (*ptsOut != DVD_NOPTS_VALUE) ? *ptsOut : -1.0;
    demuxerQueue.emplace(queuePts, primaryDemuxer);
    CLog::Log(LOGDEBUG, "{} - starting demuxer from: {:f}", __FUNCTION__, time);
    ret = true;
  }

  for (auto& iter : m_demuxerMap)
  {
    if (iter.second == primaryDemuxer)
      continue;
    double localStartPts = DVD_NOPTS_VALUE;
    double* ptsOut = (!primaryDemuxer && startpts) ? startpts : &localStartPts;
    if (iter.second->SeekTime(time, false, ptsOut))
    {
      const double queuePts = (*ptsOut != DVD_NOPTS_VALUE) ? *ptsOut : -1.0;
      demuxerQueue.emplace(queuePts, iter.second);
      CLog::Log(LOGDEBUG, "{} - starting demuxer from: {:f}", __FUNCTION__, time);
      ret = true;
    }
    else
    {
      CLog::Log(LOGDEBUG, "{} - failed to start demuxing from: {:f}", __FUNCTION__, time);
    }
  }
  {
    std::lock_guard lock(m_demuxerMutex);
    m_demuxerQueue.swap(demuxerQueue);
  }
  return ret;
}

void CDemuxMultiSource::SetMissingStreamDetails(const DemuxPtr& demuxer) const {
  std::string baseFileName = m_pInput->GetFileName();
  std::string fileName = demuxer->GetFileName();
  for (auto& stream : demuxer->GetStreams())
  {
    ExternalStreamInfo info = CUtil::GetExternalStreamDetailsFromFilename(baseFileName, fileName);

    if (stream->flags == StreamFlags::FLAG_NONE)
    {
      stream->flags = static_cast<StreamFlags>(info.flag);
    }
    if (stream->language.empty())
    {
      stream->language = info.language;
    }
  }
}

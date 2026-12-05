/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "VideoPlayerStreamLifecycle.h"

#include "DVDDemuxers/DVDDemux.h"
#include "utils/ScopeGuard.h"
#include "utils/log.h"

#include <array>
#include <stdexcept>

namespace
{
constexpr auto INPUT_REFERENCES_ERROR = "m_pInputStream reference count is greater than 1";
}

CVideoPlayerStreamLifecycle::CVideoPlayerStreamLifecycle() = default;
CVideoPlayerStreamLifecycle::~CVideoPlayerStreamLifecycle() = default;

bool CVideoPlayerStreamLifecycle::RecordOpenFailure()
{
  if (IsOpenCancelled())
    return false;

  m_error = true;
  return true;
}

bool CVideoPlayerStreamLifecycle::RetiredStreamBundle::Release()
{
  demuxer.reset();
  subtitleDemuxer.reset();
  subtitleDemuxerMap.clear();
  probeDemuxer.reset();
  subtitleCatchupDemuxer.reset();
  menus.reset();
  probeInput.reset();
  subtitleCatchupInput.reset();
  const bool valid = !checkInputReferences || input.use_count() <= 1;
  input.reset();
  return valid;
}

CVideoPlayerStreamLifecycle::RetiredStreamBundle& CVideoPlayerStreamLifecycle::RetirementSlot(
    RetiredStreamBundle& immediate)
{
  // Earlier retirements may still hold references to the input of this bundle.
  if (m_activeAbortCalls != 0 || m_releasingRetiredStreams)
    return m_deferredRetirements.emplace_back();
  return immediate;
}

void CVideoPlayerStreamLifecycle::AbortActiveStreams()
{
  std::array<CDVDInputStream*, 3> inputs;
  std::array<CDVDDemux*, 4> demuxers;
  bool valid = true;
  {
    KODI::UTILS::CScopeGuard<int, 0, void(int)> borrow(
        [this, &valid](int) { valid = FinishAbortCall(); });
    {
      std::lock_guard lock(m_streamLifecycleMutex);
      ++m_activeAbortCalls;
      borrow.attach(1);
      inputs = {m_pInputStream.get(), m_pProbeInputStream.get(), m_pSubtitleCatchupInput.get()};
      demuxers = {m_pDemuxer.get(), m_pSubtitleDemuxer.get(), m_pProbeDemuxer.get(),
                  m_pSubtitleCatchupDemuxer.get()};
    }

    for (auto* input : inputs)
    {
      if (input)
        input->Abort();
    }
    for (auto* demuxer : demuxers)
    {
      if (demuxer)
        demuxer->Abort();
    }
  }

  if (!valid)
    CLog::Log(LOGERROR, "{}", INPUT_REFERENCES_ERROR);
}

bool CVideoPlayerStreamLifecycle::FinishAbortCall()
{
  std::vector<RetiredStreamBundle> retirements;
  {
    std::lock_guard lock(m_streamLifecycleMutex);
    if (--m_activeAbortCalls != 0 || m_releasingRetiredStreams || m_deferredRetirements.empty())
      return true;

    m_releasingRetiredStreams = true;
    retirements.swap(m_deferredRetirements);
  }

  bool valid = true;
  for (;;)
  {
    for (auto& streams : retirements)
    {
      if (!streams.Release())
        valid = false;
    }
    retirements.clear();

    std::lock_guard lock(m_streamLifecycleMutex);
    if (m_activeAbortCalls != 0 || m_deferredRetirements.empty())
    {
      m_releasingRetiredStreams = false;
      return valid;
    }
    retirements.swap(m_deferredRetirements);
  }
}

bool CVideoPlayerStreamLifecycle::PublishInputStream(std::shared_ptr<CDVDInputStream> input)
{
  std::lock_guard lock(m_streamLifecycleMutex);
  if (IsOpenCancelled() || m_pInputStream)
    return false;

  m_menus = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(input);
  m_pInputStream = std::move(input);
  return true;
}

bool CVideoPlayerStreamLifecycle::PublishDemuxer(std::unique_ptr<CDVDDemux> demuxer)
{
  return PublishStream(m_pDemuxer, std::move(demuxer));
}

bool CVideoPlayerStreamLifecycle::PublishSubtitleDemuxer(int64_t demuxerId)
{
  RetireSubtitleDemuxer();
  std::lock_guard lock(m_streamLifecycleMutex);
  if (IsOpenCancelled())
    return false;

  const auto demux = m_subtitleDemuxerMap.find(demuxerId);
  if (demux == m_subtitleDemuxerMap.end())
    return false;

  m_pSubtitleDemuxer = demux->second;
  return true;
}

bool CVideoPlayerStreamLifecycle::PublishProbeInputStream(std::shared_ptr<CDVDInputStream> input)
{
  return PublishStream(m_pProbeInputStream, std::move(input));
}

bool CVideoPlayerStreamLifecycle::PublishProbeDemuxer(std::shared_ptr<CDVDDemux> demuxer)
{
  return PublishStream(m_pProbeDemuxer, std::move(demuxer));
}

bool CVideoPlayerStreamLifecycle::PublishSubtitleCatchupInput(std::shared_ptr<CDVDInputStream> input)
{
  return PublishStream(m_pSubtitleCatchupInput, std::move(input));
}

bool CVideoPlayerStreamLifecycle::PublishSubtitleCatchupDemuxer(std::shared_ptr<CDVDDemux> demuxer)
{
  return PublishStream(m_pSubtitleCatchupDemuxer, std::move(demuxer));
}

void CVideoPlayerStreamLifecycle::RetireAllStreams(bool checkInputReferences)
{
  RetiredStreamBundle immediate;
  {
    std::lock_guard lock(m_streamLifecycleMutex);
    if (!m_pInputStream && !m_pProbeInputStream && !m_pSubtitleCatchupInput && !m_pDemuxer &&
        !m_pSubtitleDemuxer && m_subtitleDemuxerMap.empty() && !m_pProbeDemuxer &&
        !m_pSubtitleCatchupDemuxer)
      return;

    auto& streams = RetirementSlot(immediate);
    streams.demuxer = std::move(m_pDemuxer);
    streams.subtitleDemuxer = std::move(m_pSubtitleDemuxer);
    streams.subtitleDemuxerMap.swap(m_subtitleDemuxerMap);
    streams.probeDemuxer = std::move(m_pProbeDemuxer);
    streams.subtitleCatchupDemuxer = std::move(m_pSubtitleCatchupDemuxer);
    streams.menus = std::move(m_menus);
    streams.probeInput = std::move(m_pProbeInputStream);
    streams.subtitleCatchupInput = std::move(m_pSubtitleCatchupInput);
    streams.input = std::move(m_pInputStream);
    streams.checkInputReferences = checkInputReferences;
  }
  if (!immediate.Release())
    throw std::runtime_error(INPUT_REFERENCES_ERROR);
}

void CVideoPlayerStreamLifecycle::RetireDemuxer()
{
  RetiredStreamBundle immediate;
  {
    std::lock_guard lock(m_streamLifecycleMutex);
    if (m_pDemuxer)
      RetirementSlot(immediate).demuxer = std::move(m_pDemuxer);
  }
  immediate.Release();
}

void CVideoPlayerStreamLifecycle::RetireSubtitleDemuxer()
{
  RetiredStreamBundle immediate;
  {
    std::lock_guard lock(m_streamLifecycleMutex);
    if (m_pSubtitleDemuxer)
      RetirementSlot(immediate).subtitleDemuxer = std::move(m_pSubtitleDemuxer);
  }
  immediate.Release();
}

bool CVideoPlayerStreamLifecycle::RetireProbeStreams(bool publishDemuxer)
{
  RetiredStreamBundle immediate;
  bool published = false;
  {
    std::lock_guard lock(m_streamLifecycleMutex);
    if (!m_pProbeDemuxer && !m_pProbeInputStream)
      return false;

    if (publishDemuxer && m_pProbeDemuxer && !IsOpenCancelled())
    {
      published = m_subtitleDemuxerMap.try_emplace(m_pProbeDemuxer->GetDemuxerId(), m_pProbeDemuxer)
                      .second;
    }
    auto& streams = RetirementSlot(immediate);
    streams.probeDemuxer = std::move(m_pProbeDemuxer);
    streams.probeInput = std::move(m_pProbeInputStream);
  }
  immediate.Release();
  return published;
}

void CVideoPlayerStreamLifecycle::RetireSubtitleCatchupStreams()
{
  RetiredStreamBundle immediate;
  {
    std::lock_guard lock(m_streamLifecycleMutex);
    if (!m_pSubtitleCatchupDemuxer && !m_pSubtitleCatchupInput)
      return;

    auto& streams = RetirementSlot(immediate);
    streams.subtitleCatchupDemuxer = std::move(m_pSubtitleCatchupDemuxer);
    streams.subtitleCatchupInput = std::move(m_pSubtitleCatchupInput);
  }
  immediate.Release();
}

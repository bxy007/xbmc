/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDInputStreams/DVDInputStream.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

class CDVDDemux;

class CVideoPlayerStreamLifecycle
{
protected:
  CVideoPlayerStreamLifecycle();
  ~CVideoPlayerStreamLifecycle();

  bool IsOpenCancelled() const
  {
    return m_bAbortRequest.load(std::memory_order_relaxed) ||
           m_bCloseRequest.load(std::memory_order_relaxed);
  }
  bool RecordOpenFailure();

  void AbortActiveStreams();
  bool PublishInputStream(std::shared_ptr<CDVDInputStream> input);
  bool PublishDemuxer(std::unique_ptr<CDVDDemux> demuxer);
  bool PublishSubtitleDemuxer(int64_t demuxerId);
  bool PublishProbeInputStream(std::shared_ptr<CDVDInputStream> input);
  bool PublishProbeDemuxer(std::shared_ptr<CDVDDemux> demuxer);
  bool PublishSubtitleCatchupInput(std::shared_ptr<CDVDInputStream> input);
  bool PublishSubtitleCatchupDemuxer(std::shared_ptr<CDVDDemux> demuxer);

  void RetireAllStreams(bool checkInputReferences);
  void RetireDemuxer();
  void RetireSubtitleDemuxer();
  bool RetireProbeStreams(bool publishDemuxer = false);
  void RetireSubtitleCatchupStreams();

  std::atomic<bool> m_bAbortRequest{false};
  std::atomic<bool> m_bCloseRequest{false};
  bool m_error{false};

  // The player thread owns these slots. The close caller borrows them under the lifecycle lock.
  std::shared_ptr<CDVDInputStream> m_pInputStream;
  std::shared_ptr<CDVDInputStream::IMenus> m_menus;
  std::unique_ptr<CDVDDemux> m_pDemuxer;
  std::shared_ptr<CDVDDemux> m_pSubtitleDemuxer;
  std::shared_ptr<CDVDInputStream> m_pProbeInputStream;
  std::shared_ptr<CDVDDemux> m_pProbeDemuxer;
  std::shared_ptr<CDVDInputStream> m_pSubtitleCatchupInput;
  std::shared_ptr<CDVDDemux> m_pSubtitleCatchupDemuxer;

private:
  using SubtitleDemuxers = std::unordered_map<int64_t, std::shared_ptr<CDVDDemux>>;

  struct RetiredStreamBundle
  {
    bool Release();

    std::shared_ptr<CDVDInputStream> input;
    std::shared_ptr<CDVDInputStream> probeInput;
    std::shared_ptr<CDVDInputStream> subtitleCatchupInput;
    std::shared_ptr<CDVDInputStream::IMenus> menus;
    std::unique_ptr<CDVDDemux> demuxer;
    std::shared_ptr<CDVDDemux> subtitleDemuxer;
    SubtitleDemuxers subtitleDemuxerMap;
    std::shared_ptr<CDVDDemux> probeDemuxer;
    std::shared_ptr<CDVDDemux> subtitleCatchupDemuxer;
    bool checkInputReferences{false};
  };

  template<typename T>
  bool PublishStream(T& active, T stream)
  {
    std::lock_guard lock(m_streamLifecycleMutex);
    if (IsOpenCancelled() || active)
      return false;

    active = std::move(stream);
    return true;
  }

  // Called with m_streamLifecycleMutex held, before detaching any of the borrowed pointers.
  RetiredStreamBundle& RetirementSlot(RetiredStreamBundle& immediate);
  bool FinishAbortCall();

  mutable std::mutex m_streamLifecycleMutex;
  size_t m_activeAbortCalls{0};
  bool m_releasingRetiredStreams{false};
  std::vector<RetiredStreamBundle> m_deferredRetirements;
  SubtitleDemuxers m_subtitleDemuxerMap;
};

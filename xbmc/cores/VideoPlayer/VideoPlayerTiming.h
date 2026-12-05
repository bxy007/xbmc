/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/VideoPlayer/Interface/TimingConstants.h"

namespace VideoPlayerTiming
{
constexpr bool ShouldExitRealtimeCachingFull(int audioId,
                                             int audioLevel,
                                             int videoId,
                                             int videoLevel,
                                             bool cachingTimerExpired)
{
  const bool audioReady = audioId < 0 || audioLevel > 10;
  const bool videoReady = videoId < 0 || videoLevel > 10;
  return audioReady && (videoReady || cachingTimerExpired);
}

enum class SpeedAdjustAction
{
  None,
  Adjust,
  Ramp,
  ClearPassthrough,
};

struct SpeedAdjustDecision
{
  SpeedAdjustAction action;
  double adjust;
};

constexpr SpeedAdjustDecision EvaluateRealtimeSpeedAdjust(bool hasAudio,
                                                          double clockPts,
                                                          bool passthrough,
                                                          int audioLevel,
                                                          double currentAdjust)
{
  if (hasAudio && clockPts > DVD_MSEC_TO_TIME(1000) && !passthrough)
  {
    if (audioLevel < 1 && currentAdjust >= 0.0)
      return {SpeedAdjustAction::Adjust, -0.05};

    if (audioLevel >= 1 && audioLevel <= 4 && currentAdjust <= 0.0)
    {
      double adjust = -0.05 * (1.0 - static_cast<double>(audioLevel) / 4.0);
      if (adjust > -0.001)
        adjust = 0.0;
      return {SpeedAdjustAction::Ramp, adjust};
    }

    if (audioLevel > 4 && currentAdjust < 0.0)
      return {SpeedAdjustAction::Adjust, 0.0};
  }
  else if (passthrough && currentAdjust < 0.0)
  {
    return {SpeedAdjustAction::ClearPassthrough, 0.0};
  }

  return {SpeedAdjustAction::None, currentAdjust};
}

constexpr bool ShouldSyncVideo(bool realtime,
                               bool videoWaitingSync,
                               int videoId,
                               unsigned int videoPackets,
                               unsigned int audioPackets,
                               unsigned int threshold,
                               bool audioAcceptsData,
                               int videoLevel)
{
  return (realtime && videoId < 0) || videoWaitingSync ||
         (videoPackets == 0 && audioPackets > threshold) || (!audioAcceptsData && videoLevel < 10);
}

struct FullResyncClock
{
  double clock;
  const char* subBranch;
};

constexpr FullResyncClock ResolveFullResyncClock(bool realtime,
                                                bool paused,
                                                double audioStart,
                                                unsigned int audioPackets,
                                                double audioCacheTime,
                                                double videoStart,
                                                unsigned int videoPackets,
                                                double videoCacheTotal,
                                                bool willFlushAudio,
                                                int audioLevel,
                                                double messageQueueTimeSize,
                                                double fallbackDts)
{
  const bool videoReady = videoStart != DVD_NOPTS_VALUE && videoPackets > 0;
  if (videoReady && paused)
    return {videoStart, "Pause"};

  if (audioStart != DVD_NOPTS_VALUE && audioPackets > 0)
  {
    const double audioClock = audioStart - audioCacheTime;
    const double clock = realtime ? audioClock - DVD_MSEC_TO_TIME(400) : audioClock;

    if (videoReady)
    {
      const double videoCacheStart = videoStart - videoCacheTotal;
      if (!realtime && videoStart > clock && videoStart <= audioStart)
      {
        if (willFlushAudio || (videoStart - clock) <= audioCacheTime * 0.7)
          return {videoStart, "Override2a"};
      }
      else if (videoCacheStart < clock)
      {
        if (realtime)
          return {videoCacheStart, "Override2bRealtime"};
        return {videoStart, "Override2b"};
      }
      else if (!realtime && videoStart > audioStart)
      {
        const double audioTimeMs = messageQueueTimeSize * 1000.0 * audioLevel / 100.0;
        const double maxAudioTime = clock + DVD_MSEC_TO_TIME(audioTimeMs);
        if (videoCacheStart > maxAudioTime)
          return {maxAudioTime, "Override2cMaxAudio"};
        return {videoCacheStart, "Override2cCacheTotal"};
      }
    }

    return {clock, realtime ? "DefaultRealtime" : "DefaultAudio"};
  }

  if (videoStart != DVD_NOPTS_VALUE)
    return {videoStart, "VideoOnly"};

  if (fallbackDts != DVD_NOPTS_VALUE)
    return {fallbackDts, "FallbackDts"};

  return {DVD_NOPTS_VALUE, "None"};
}
} // namespace VideoPlayerTiming

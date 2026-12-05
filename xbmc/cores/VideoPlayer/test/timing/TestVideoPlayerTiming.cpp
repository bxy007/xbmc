/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/VideoPlayerTiming.h"

#include <gtest/gtest.h>

namespace
{
using VideoPlayerTiming::EvaluateRealtimeSpeedAdjust;
using VideoPlayerTiming::ShouldExitRealtimeCachingFull;
using VideoPlayerTiming::ShouldSyncVideo;
using VideoPlayerTiming::SpeedAdjustAction;

constexpr double CLOCK_PTS = DVD_MSEC_TO_TIME(1001);

class TestVideoPlayerFullResyncClock : public ::testing::Test
{
protected:
  void ExpectClock(double clock, const char* subBranch) const
  {
    const auto result = VideoPlayerTiming::ResolveFullResyncClock(
        m_realtime, m_paused, m_audioStart, m_audioPackets, m_audioCacheTime, m_videoStart,
        m_videoPackets, m_videoCacheTotal, m_willFlushAudio, m_audioLevel, m_messageQueueTimeSize,
        m_fallbackDts);
    EXPECT_DOUBLE_EQ(clock, result.clock);
    EXPECT_STREQ(subBranch, result.subBranch);
  }

  bool m_realtime{true};
  bool m_paused{false};
  double m_audioStart{DVD_MSEC_TO_TIME(5000)};
  unsigned int m_audioPackets{1};
  double m_audioCacheTime{DVD_MSEC_TO_TIME(1000)};
  double m_videoStart{DVD_MSEC_TO_TIME(5000)};
  unsigned int m_videoPackets{1};
  double m_videoCacheTotal{DVD_MSEC_TO_TIME(100)};
  bool m_willFlushAudio{false};
  int m_audioLevel{25};
  double m_messageQueueTimeSize{8.0};
  double m_fallbackDts{DVD_NOPTS_VALUE};
};
} // namespace

TEST_F(TestVideoPlayerFullResyncClock, RealtimeUsesAudioCacheTimeAnd400MsMargin)
{
  m_audioCacheTime = DVD_MSEC_TO_TIME(300);
  m_videoStart = DVD_MSEC_TO_TIME(4500);
  m_willFlushAudio = true;
  ExpectClock(DVD_MSEC_TO_TIME(4300), "DefaultRealtime");
}

TEST_F(TestVideoPlayerFullResyncClock, RealtimeUsesAudioClockWithoutVideo)
{
  m_videoStart = DVD_NOPTS_VALUE;
  m_videoPackets = 0;
  ExpectClock(DVD_MSEC_TO_TIME(3600), "DefaultRealtime");
}

TEST_F(TestVideoPlayerFullResyncClock, RealtimeIgnoresVideoStartWithNoPackets)
{
  m_videoStart = DVD_MSEC_TO_TIME(3500);
  m_videoPackets = 0;
  m_paused = true;
  ExpectClock(DVD_MSEC_TO_TIME(3600), "DefaultRealtime");
}

TEST_F(TestVideoPlayerFullResyncClock, RealtimeOverridesWithStartOfVideoCache)
{
  m_videoStart = DVD_MSEC_TO_TIME(3650);
  ExpectClock(DVD_MSEC_TO_TIME(3550), "Override2bRealtime");
}

TEST_F(TestVideoPlayerFullResyncClock, RealtimeKeepsDefaultWhenVideoCacheStartEqualsClock)
{
  m_videoStart = DVD_MSEC_TO_TIME(3700);
  ExpectClock(DVD_MSEC_TO_TIME(3600), "DefaultRealtime");
}

TEST_F(TestVideoPlayerFullResyncClock, RealtimeKeepsDefaultAcrossVideoCacheTotals)
{
  m_audioCacheTime = DVD_MSEC_TO_TIME(300);
  m_videoStart = DVD_MSEC_TO_TIME(5200);
  for (const int videoCacheMs : {50, 100, 800})
  {
    SCOPED_TRACE(videoCacheMs);
    m_videoCacheTotal = DVD_MSEC_TO_TIME(videoCacheMs);
    ExpectClock(DVD_MSEC_TO_TIME(4300), "DefaultRealtime");
  }
}

TEST_F(TestVideoPlayerFullResyncClock, NonRealtimeDefaultsToAudioStartMinusCacheTime)
{
  m_realtime = false;
  m_videoStart = DVD_NOPTS_VALUE;
  ExpectClock(DVD_MSEC_TO_TIME(4000), "DefaultAudio");
}

TEST_F(TestVideoPlayerFullResyncClock, NonRealtimeOverride2aUsesFlushOrAudioCacheWindow)
{
  m_realtime = false;
  m_videoCacheTotal = DVD_MSEC_TO_TIME(800);
  m_videoStart = DVD_MSEC_TO_TIME(4700);
  ExpectClock(m_videoStart, "Override2a");

  m_videoStart = DVD_MSEC_TO_TIME(4701);
  // The Override2a window takes precedence even when the video cache starts before the clock.
  ExpectClock(DVD_MSEC_TO_TIME(4000), "DefaultAudio");

  m_willFlushAudio = true;
  ExpectClock(m_videoStart, "Override2a");
}

TEST_F(TestVideoPlayerFullResyncClock, NonRealtimeOverride2bUsesVideoStart)
{
  m_realtime = false;
  m_videoStart = DVD_MSEC_TO_TIME(3900);
  ExpectClock(m_videoStart, "Override2b");
}

TEST_F(TestVideoPlayerFullResyncClock, NonRealtimeOverride2cLimitsClockToQueuedAudio)
{
  m_realtime = false;
  m_videoStart = DVD_MSEC_TO_TIME(6200);
  ExpectClock(DVD_MSEC_TO_TIME(6000), "Override2cMaxAudio");

  m_videoStart = DVD_MSEC_TO_TIME(6100);
  ExpectClock(DVD_MSEC_TO_TIME(6000), "Override2cCacheTotal");

  m_videoStart = DVD_MSEC_TO_TIME(5900);
  ExpectClock(DVD_MSEC_TO_TIME(5800), "Override2cCacheTotal");
}

TEST_F(TestVideoPlayerFullResyncClock, PauseUsesVideoStartBeforeAudio)
{
  m_paused = true;
  ExpectClock(m_videoStart, "Pause");
  m_realtime = false;
  ExpectClock(m_videoStart, "Pause");
}

TEST_F(TestVideoPlayerFullResyncClock, VideoOnlyUsesVideoPtsEvenWithoutPackets)
{
  m_audioPackets = 0;
  m_videoPackets = 0;
  m_fallbackDts = DVD_MSEC_TO_TIME(3000);
  ExpectClock(m_videoStart, "VideoOnly");
}

TEST_F(TestVideoPlayerFullResyncClock, FallsBackToDtsWithoutUsableStreamTimestamps)
{
  m_audioPackets = 0;
  m_videoStart = DVD_NOPTS_VALUE;
  m_fallbackDts = DVD_MSEC_TO_TIME(3000);
  ExpectClock(m_fallbackDts, "FallbackDts");
}

TEST_F(TestVideoPlayerFullResyncClock, NoClockWithoutPtsOrDts)
{
  m_audioStart = DVD_NOPTS_VALUE;
  m_videoStart = DVD_NOPTS_VALUE;
  ExpectClock(DVD_NOPTS_VALUE, "None");
}

TEST(TestVideoPlayerTiming, RealtimeAudioOnlyCanSyncWithoutVideo)
{
  EXPECT_TRUE(ShouldSyncVideo(true, false, -1, 0, 1, 40, true, 0));
  EXPECT_FALSE(ShouldSyncVideo(false, false, -1, 0, 1, 20, true, 0));
}

TEST(TestVideoPlayerTiming, VideoWaitingForSyncCanSync)
{
  EXPECT_TRUE(ShouldSyncVideo(false, true, 2, 1, 1, 20, true, 10));
}

TEST(TestVideoPlayerTiming, MissingVideoNeedsAudioPacketsAboveThreshold)
{
  EXPECT_FALSE(ShouldSyncVideo(true, false, 2, 0, 39, 40, true, 0));
  EXPECT_FALSE(ShouldSyncVideo(true, false, 2, 0, 40, 40, true, 0));
  EXPECT_TRUE(ShouldSyncVideo(true, false, 2, 0, 41, 40, true, 0));
  EXPECT_FALSE(ShouldSyncVideo(true, false, 2, 1, 41, 40, true, 0));
}

TEST(TestVideoPlayerTiming, VideoCanSyncWithAudioBackpressureAndLowVideoLevel)
{
  EXPECT_TRUE(ShouldSyncVideo(false, false, 2, 1, 1, 20, false, 9));
  EXPECT_FALSE(ShouldSyncVideo(false, false, 2, 1, 1, 20, false, 10));
  EXPECT_FALSE(ShouldSyncVideo(false, false, 2, 1, 1, 20, true, 9));
}

TEST(TestVideoPlayerTiming, RealtimeCachingRequiresBothQueuesAboveTenBeforeTimeout)
{
  EXPECT_FALSE(ShouldExitRealtimeCachingFull(1, 10, 2, 11, false));
  EXPECT_FALSE(ShouldExitRealtimeCachingFull(1, 11, 2, 10, false));
  EXPECT_TRUE(ShouldExitRealtimeCachingFull(1, 11, 2, 11, false));
}

TEST(TestVideoPlayerTiming, RealtimeCachingTimeoutOnlyBypassesTheVideoQueue)
{
  EXPECT_FALSE(ShouldExitRealtimeCachingFull(1, 10, 2, 11, true));
  EXPECT_FALSE(ShouldExitRealtimeCachingFull(1, 10, 2, 10, true));
  EXPECT_TRUE(ShouldExitRealtimeCachingFull(1, 11, 2, 10, true));
}

TEST(TestVideoPlayerTiming, RealtimeCachingUsesOnlyPresentStreams)
{
  EXPECT_FALSE(ShouldExitRealtimeCachingFull(1, 10, -1, 0, true));
  EXPECT_TRUE(ShouldExitRealtimeCachingFull(1, 11, -1, 0, false));
  EXPECT_FALSE(ShouldExitRealtimeCachingFull(-1, 0, 2, 10, false));
  EXPECT_TRUE(ShouldExitRealtimeCachingFull(-1, 0, 2, 11, false));
  EXPECT_TRUE(ShouldExitRealtimeCachingFull(-1, 0, 2, 10, true));
  EXPECT_TRUE(ShouldExitRealtimeCachingFull(-1, 0, -1, 0, false));
}

TEST(TestVideoPlayerTiming, RealtimePcmSpeedAdjustmentFollowsAudioQueueLevel)
{
  const auto emptyQueue = EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, false, 0, 0.0);
  ASSERT_EQ(SpeedAdjustAction::Adjust, emptyQueue.action);
  EXPECT_DOUBLE_EQ(-0.05, emptyQueue.adjust);

  constexpr double rampAdjustments[] = {-0.0375, -0.025, -0.0125, 0.0};
  for (int level = 1; level <= 4; ++level)
  {
    SCOPED_TRACE(level);
    const auto ramp = EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, false, level, emptyQueue.adjust);
    EXPECT_EQ(SpeedAdjustAction::Ramp, ramp.action);
    EXPECT_DOUBLE_EQ(rampAdjustments[level - 1], ramp.adjust);
  }

  const auto recovered = EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, false, 5, emptyQueue.adjust);
  EXPECT_EQ(SpeedAdjustAction::Adjust, recovered.action);
  EXPECT_DOUBLE_EQ(0.0, recovered.adjust);
}

TEST(TestVideoPlayerTiming, RealtimePcmSpeedAdjustmentRetainsCurrentAdjustGuards)
{
  EXPECT_EQ(SpeedAdjustAction::None,
            EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, false, 0, -0.025).action);
  EXPECT_EQ(SpeedAdjustAction::None,
            EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, false, 2, 0.025).action);
  EXPECT_EQ(SpeedAdjustAction::Ramp,
            EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, false, 4, 0.0).action);
  EXPECT_EQ(SpeedAdjustAction::None,
            EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, false, 5, 0.0).action);
}

TEST(TestVideoPlayerTiming, RealtimePcmSpeedAdjustmentRequiresAudioAndClockAboveOneSecond)
{
  EXPECT_EQ(SpeedAdjustAction::None,
            EvaluateRealtimeSpeedAdjust(true, DVD_MSEC_TO_TIME(1000), false, 0, 0.0).action);
  EXPECT_EQ(SpeedAdjustAction::None,
            EvaluateRealtimeSpeedAdjust(false, CLOCK_PTS, false, 0, 0.0).action);
}

TEST(TestVideoPlayerTiming, PassthroughClearsSlowdownAtOrBelowOneSecond)
{
  for (const double pts : {0.0, DVD_MSEC_TO_TIME(1000)})
  {
    SCOPED_TRACE(pts);
    const auto decision = EvaluateRealtimeSpeedAdjust(true, pts, true, 0, -0.05);
    EXPECT_EQ(SpeedAdjustAction::ClearPassthrough, decision.action);
    EXPECT_DOUBLE_EQ(0.0, decision.adjust);
  }
}

TEST(TestVideoPlayerTiming, PassthroughClearsSlowdownWithoutAudio)
{
  const auto decision = EvaluateRealtimeSpeedAdjust(false, CLOCK_PTS, true, 0, -0.05);
  EXPECT_EQ(SpeedAdjustAction::ClearPassthrough, decision.action);
  EXPECT_DOUBLE_EQ(0.0, decision.adjust);
}

TEST(TestVideoPlayerTiming, PassthroughPreservesNonNegativeAdjust)
{
  EXPECT_EQ(SpeedAdjustAction::None,
            EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, true, 0, 0.0).action);
  EXPECT_EQ(SpeedAdjustAction::None,
            EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, true, 0, 0.025).action);
}

TEST(TestVideoPlayerTiming, SwitchingToPassthroughClearsPcmSlowdownImmediately)
{
  const auto pcm = EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, false, 0, 0.0);
  ASSERT_EQ(SpeedAdjustAction::Adjust, pcm.action);
  ASSERT_LT(pcm.adjust, 0.0);

  const auto passthrough = EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, true, 0, pcm.adjust);
  ASSERT_EQ(SpeedAdjustAction::ClearPassthrough, passthrough.action);
  EXPECT_DOUBLE_EQ(0.0, passthrough.adjust);
  EXPECT_EQ(SpeedAdjustAction::None,
            EvaluateRealtimeSpeedAdjust(true, CLOCK_PTS, true, 0, passthrough.adjust).action);
}

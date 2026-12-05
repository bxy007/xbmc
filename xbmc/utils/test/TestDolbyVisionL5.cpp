/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/VideoRenderers/DolbyVisionL5.h"

#include <gtest/gtest.h>

namespace DVL5 = KODI::VIDEO::DVL5;

namespace
{
const CRect VIEW{0, 0, 1920, 1080};
const CRect DST{0, 60, 1920, 1020};
const CRect SRC{100, 50, 1820, 1030};

DVL5::Sample Synth(DVL5::Origin origin = DVL5::Origin::SynthHdr10)
{
  DVL5::Sample sample;
  sample.origin = origin;
  sample.outputGeneration = 11;
  sample.sampleSeq = 45;
  sample.sessionCookie = 17;
  sample.sessionEpoch = 5;
  sample.committed = true;
  sample.hasSourceL5 = true;
  sample.tunnelL5 = true;
  sample.source = {3840, 2160, {60, 260, 400, 100}};
  sample.output = {3840, 2160, {80, 120, 240, 160}};
  return sample;
}

DVL5::Sample Transient(DVL5::Sample sample)
{
  sample.committed = false;
  sample.hasSourceL5 = false;
  sample.transient = true;
  sample.sampleSeq = 0;
  sample.source = {};
  sample.output = {};
  return sample;
}
} // namespace

TEST(TestDolbyVisionL5, OnlyConfirmedNativeCompatOnEnotty)
{
  auto sample = Synth(DVL5::Origin::NativeDv);
  EXPECT_TRUE(DVL5::SelectSample(DVL5::ReadResult::Unsupported, sample, true).Native());
  EXPECT_FALSE(DVL5::SelectSample(DVL5::ReadResult::Unsupported, sample, false).Eligible());
  EXPECT_FALSE(DVL5::SelectSample(DVL5::ReadResult::Unsupported, Synth(), true).Eligible());
  EXPECT_FALSE(DVL5::SelectSample(DVL5::ReadResult::Unavailable, sample, true).Eligible());
  sample.tunnelL5 = false;
  EXPECT_FALSE(DVL5::SelectSample(DVL5::ReadResult::Unsupported, sample, true).Eligible());
  EXPECT_TRUE(DVL5::SelectSample(DVL5::ReadResult::Ready, Synth(), true).Synthesized());
}

TEST(TestDolbyVisionL5, CommittedSynthesisOrigins)
{
  for (const auto origin : {DVL5::Origin::SynthHdr10, DVL5::Origin::SynthHdr10Plus,
                            DVL5::Origin::SynthVividPq, DVL5::Origin::SynthVividHlg})
  {
    DVL5::State state;
    EXPECT_EQ(state.Update(Synth(origin)), DVL5::SignalClear::None);
    EXPECT_EQ(state.Current().origin, origin);
    EXPECT_TRUE(state.Current().Synthesized());
    EXPECT_EQ(state.Update(Synth(origin)), DVL5::SignalClear::None);
  }
}

TEST(TestDolbyVisionL5, SignalClearsOnRouteChanges)
{
  DVL5::State state;
  auto sample = Synth();
  EXPECT_EQ(state.Update(sample), DVL5::SignalClear::None);
  sample.sessionEpoch++;
  EXPECT_EQ(state.Update(sample), DVL5::SignalClear::Subtitles);
  sample.tunnelL5 = false;
  EXPECT_EQ(state.Update(sample), DVL5::SignalClear::Subtitles);
  sample.sessionCookie++;
  EXPECT_EQ(state.Update(sample), DVL5::SignalClear::None);
  sample.tunnelL5 = true;
  EXPECT_EQ(state.Update(sample), DVL5::SignalClear::None);
  EXPECT_EQ(state.Update(Synth(DVL5::Origin::Fallback)), DVL5::SignalClear::All);
  EXPECT_EQ(state.Update({}), DVL5::SignalClear::None);
}

TEST(TestDolbyVisionL5, OneTransientTickPerCommit)
{
  const auto sample = Synth();
  DVL5::State state;
  EXPECT_EQ(state.Update(sample), DVL5::SignalClear::None);
  EXPECT_EQ(state.Update(Transient(sample)), DVL5::SignalClear::None);
  EXPECT_EQ(state.Current().sampleSeq, sample.sampleSeq);
  EXPECT_EQ(state.Current().output.offsets.top, sample.output.offsets.top);
  EXPECT_EQ(state.Update(Transient(sample)), DVL5::SignalClear::All);
  EXPECT_FALSE(state.Current().Eligible());
  EXPECT_EQ(state.Update(Transient(sample)), DVL5::SignalClear::None);

  EXPECT_EQ(state.Update(sample), DVL5::SignalClear::None);
  EXPECT_EQ(state.Update(Transient(sample)), DVL5::SignalClear::None);
  EXPECT_EQ(state.Update(sample), DVL5::SignalClear::None);
  EXPECT_EQ(state.Update(Transient(sample)), DVL5::SignalClear::None);
  EXPECT_TRUE(state.Current().Eligible());
}

TEST(TestDolbyVisionL5, TransientRequiresSameRouteGenerationAndDecoder)
{
  const auto sample = Synth();
  auto check = [&](auto change) {
    DVL5::State state;
    state.Update(sample);
    auto next = Transient(sample);
    change(next);
    EXPECT_EQ(state.Update(next), DVL5::SignalClear::All);
    EXPECT_FALSE(state.Current().Eligible());
  };
  check([](auto& next) { next.outputGeneration++; });
  check([](auto& next) { next.sessionCookie++; });
  check([](auto& next) { next.sessionEpoch++; });
  check([](auto& next) { next.origin = DVL5::Origin::SynthHdr10Plus; });
  check([](auto& next) { next.tunnelL5 = false; });
  check([](auto& next) { next.transient = false; });
  check([](auto& next) { next.committed = true; });
}

TEST(TestDolbyVisionL5, ResetAndIneligibleRoutesClearGeometry)
{
  const auto sample = Synth();
  DVL5::State state;
  for (const auto origin : {DVL5::Origin::None, DVL5::Origin::LegacyVs10, DVL5::Origin::Fallback,
                            DVL5::Origin::Passthrough})
  {
    state.Update(sample);
    EXPECT_EQ(state.Update(Synth(origin)), DVL5::SignalClear::All);
    EXPECT_FALSE(state.Current().Eligible());
    EXPECT_EQ(state.Update(Transient(sample)), DVL5::SignalClear::None);
  }

  state.Update(sample);
  state.Update(Transient(sample));
  EXPECT_TRUE(state.Reset()); // Stop or flush while the grace tick is live.
  EXPECT_EQ(state.Update(Transient(sample)), DVL5::SignalClear::None);
  auto next = sample;
  next.sessionEpoch++;
  EXPECT_EQ(state.Update(next), DVL5::SignalClear::None);
  EXPECT_EQ(state.Current().sessionEpoch, next.sessionEpoch);
}

TEST(TestDolbyVisionL5, DecodedRasterProjectionClipsAgainstCroppedSource)
{
  const auto sample = Synth();
  const auto area = DVL5::SynthSourceArea(sample, 1920, 1080, SRC);
  ASSERT_TRUE(area);
  EXPECT_EQ(*area, (CRect{100, 200, 1790, 1030}));

  const auto placement = DVL5::Placement(sample, std::nullopt, 1920, 1080, SRC, DST, 0);
  EXPECT_EQ(placement.top, 147);
  EXPECT_EQ(placement.bottom, 0);
  EXPECT_EQ(DST.y1 + placement.top, 207.0f);

  const auto report = DVL5::Report(sample, std::nullopt, 1920, 1080, SRC, DST, VIEW);
  EXPECT_EQ(report.lines.top, 211);
  EXPECT_EQ(report.lines.bottom, 61);
  EXPECT_EQ(report.percent.top, 19);
  EXPECT_EQ(report.percent.bottom, 6);
}

TEST(TestDolbyVisionL5, LldvSynthRetainsPlacementOnly)
{
  auto sample = Synth(DVL5::Origin::SynthVividHlg);
  sample.tunnelL5 = false;
  DVL5::State state;
  state.Update(sample);
  EXPECT_GT(DVL5::Placement(state.Current(), std::nullopt, 1920, 1080, SRC, DST, 0).top, 0);
  EXPECT_FALSE(DVL5::OsdSignal(state.Current(), true, true, true, true, true));
  EXPECT_FALSE(DVL5::SubtitleSignal(state.Current(), std::nullopt, SRC, DST, VIEW,
                                    {0, 50, true, true}, 2, 4, true));
}

TEST(TestDolbyVisionL5, MissingOrInvalidGeometry)
{
  auto sample = Synth();
  sample.hasSourceL5 = false;
  EXPECT_FALSE(DVL5::SynthSourceArea(sample, 1920, 1080, SRC));
  sample.hasSourceL5 = true;
  sample.source.offsets.top = 2160;
  EXPECT_FALSE(DVL5::SynthSourceArea(sample, 1920, 1080, SRC));
  sample.output.width = 0;
  EXPECT_FALSE(DVL5::OutputArea(sample, std::nullopt, SRC, DST, VIEW));
  EXPECT_EQ(DVL5::Report(sample, std::nullopt, 1920, 1080, {}, DST, VIEW).lines.top, 0);
}

TEST(TestDolbyVisionL5, NativeBottomOnlyAndPgsPlacement)
{
  auto sample = Synth(DVL5::Origin::NativeDv);
  sample.source = {};
  const DVL5::Offsets native{0, 0, 0, 100};
  EXPECT_EQ(DVL5::Placement(sample, native, 1920, 1080, VIEW, DST, 0).bottom, 89);
  EXPECT_EQ(DVL5::Placement(sample, native, 1920, 1080, VIEW, DST, 1).bottom, 89);
  EXPECT_EQ(DVL5::Placement(sample, native, 1920, 1080, VIEW, DST, 2).bottom, 0);
  EXPECT_EQ(DVL5::Report(sample, native, 1920, 1080, VIEW, DST, VIEW).lines.bottom, 168);
  const CRect narrow{0, 0, 1920, 800};
  EXPECT_EQ(DVL5::Report(sample, native, 1920, 800, narrow, VIEW, VIEW).lines.bottom, 0);
}

TEST(TestDolbyVisionL5, OsdUsesUnmaskedOutputEdgesAndOverrides)
{
  const auto sample = Synth();
  std::vector<CRect> bars;
  DVL5::OsdRegions(sample, DVL5::Offsets{200, 200, 200, 200}, SRC, DST, VIEW, bars);
  ASSERT_EQ(bars.size(), 4u);
  EXPECT_EQ(bars[0], (CRect{0, 0, 1920, 120}));
  EXPECT_EQ(bars[1], (CRect{0, 1000, 1920, 1080}));
  EXPECT_EQ(bars[2], (CRect{0, 0, 40, 1080}));
  EXPECT_EQ(bars[3], (CRect{1860, 0, 1920, 1080}));
  EXPECT_TRUE(DVL5::OsdSignal(sample, true, false, true, false, false));
  EXPECT_TRUE(DVL5::OsdSignal(sample, true, false, false, true, false));
  EXPECT_TRUE(DVL5::OsdSignal(sample, true, false, false, false, true));
  EXPECT_TRUE(DVL5::OsdSignal(sample, true, true, false, false, false));
  EXPECT_FALSE(DVL5::OsdSignal(sample, false, true, true, true, true));
  EXPECT_FALSE(DVL5::OsdSignal(sample, true, false, false, false, false));

  auto legacy = Synth(DVL5::Origin::NativeDv);
  legacy.output = {};
  DVL5::OsdRegions(legacy, std::nullopt, SRC, DST, VIEW, bars);
  ASSERT_EQ(bars.size(), 1u);
  EXPECT_EQ(bars.front(), VIEW);
}

TEST(TestDolbyVisionL5, SynthSubtitleAutoUsesRenderedSpan)
{
  auto sample = Synth();
  const DVL5::SubtitleSpan inPicture{900, 1000, true, false};
  const DVL5::SubtitleSpan inBar{980, 1001, true, true};
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, std::nullopt, SRC, DST, VIEW, inPicture, 2, 0, true));
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, std::nullopt, SRC, DST, VIEW, inBar, 2, 0, true));
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, std::nullopt, SRC, DST, VIEW, inBar, 2, 0, false));
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, std::nullopt, SRC, DST, VIEW, inBar, 0, 0, true));
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, std::nullopt, SRC, DST, VIEW, inPicture, 1, 0, true));
  sample.output.offsets.top = sample.output.offsets.bottom = 0;
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, std::nullopt, SRC, DST, VIEW, inBar, 2, 0, true));
}

TEST(TestDolbyVisionL5, NativeSubtitleAutoMissingZeroVerticalAndPgsOverrides)
{
  auto sample = Synth(DVL5::Origin::NativeDv);
  sample.output = {};
  const DVL5::SubtitleSpan text{800, 900, true, false};
  const DVL5::SubtitleSpan image{800, 900, true, true};
  const DVL5::Offsets bars{0, 0, 100, 100};
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, std::nullopt, VIEW, DST, VIEW, text, 2, 0, true));
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, DVL5::Offsets{}, VIEW, DST, VIEW, text, 2, 0, true));
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, DVL5::Offsets{100, 100, 0, 0}, VIEW, DST, VIEW, text,
                                   2, 0, true));
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, std::nullopt, VIEW, DST, VIEW, {}, 2, 0, true));
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, bars, VIEW, DST, VIEW, image, 2, 0, true));
  for (int pgsMode : {3, 4, 5})
  {
    EXPECT_TRUE(DVL5::SubtitleSignal(sample, bars, VIEW, DST, VIEW, image, 2, pgsMode, true));
    EXPECT_FALSE(DVL5::SubtitleSignal(sample, bars, VIEW, DST, VIEW, text, 2, pgsMode, true));
  }
}

TEST(TestDolbyVisionL5, NativeZeroBitstreamL5Uses1080pTo2160pWirePadding)
{
  auto sample = Synth(DVL5::Origin::NativeDv);
  sample.source = {1920, 1080, {}};
  sample.output = {3840, 2160, {960, 960, 540, 540}};
  const DVL5::Offsets native{};
  std::vector<CRect> bars;
  DVL5::OsdRegions(sample, native, VIEW, VIEW, VIEW, bars);
  EXPECT_EQ(bars, (std::vector<CRect>{{0, 0, 1920, 270}, {0, 810, 1920, 1080},
                                     {0, 0, 480, 1080}, {1440, 0, 1920, 1080}}));
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, native, VIEW, VIEW, VIEW, {250, 269, true}, 2, 0, true));
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, native, VIEW, VIEW, VIEW, {811, 840, true}, 2, 0, true));
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, native, VIEW, VIEW, VIEW, {400, 460, true}, 2, 0, true));
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, native, VIEW, VIEW, VIEW, {270, 810, true}, 2, 0, true));
}

TEST(TestDolbyVisionL5, NativeWireAndBitstreamGeometryBothContribute)
{
  auto sample = Synth(DVL5::Origin::NativeDv);
  sample.output = {3840, 2160, {1220, 1220, 740, 740}};
  const DVL5::Offsets native{0, 0, 200, 200};
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, native, VIEW, VIEW, VIEW, {270, 290, true}, 2, 0, true));
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, native, VIEW, VIEW, VIEW, {420, 460, true}, 2, 0, true));

  const DVL5::Offsets asymmetric{700, 0, 200, 420};
  const auto area = DVL5::OutputArea(sample, asymmetric, VIEW, VIEW, VIEW);
  ASSERT_TRUE(area);
  EXPECT_EQ(*area, (CRect{700, 370, 1310, 660}));
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, asymmetric, VIEW, VIEW, VIEW, {680, 690, true}, 2, 0, true));
}

TEST(TestDolbyVisionL5, NativeZeroL5At4KRetainsAutoWithoutOsdBars)
{
  auto sample = Synth(DVL5::Origin::NativeDv);
  sample.output = {3840, 2160, {}};
  const CRect src{0, 0, 3840, 2160};
  const DVL5::Offsets native{};
  std::vector<CRect> bars;
  DVL5::OsdRegions(sample, native, src, VIEW, VIEW, bars);
  EXPECT_TRUE(bars.empty());
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, native, src, VIEW, VIEW, {400, 460, true}, 2, 0, true));
}

TEST(TestDolbyVisionL5, NativeMissingBitstreamL5TrustsValidWireGeometry)
{
  auto sample = Synth(DVL5::Origin::NativeDv);
  sample.hasSourceL5 = false;
  sample.output = {3840, 2160, {960, 960, 540, 540}};
  std::vector<CRect> bars;
  DVL5::OsdRegions(sample, std::nullopt, VIEW, VIEW, VIEW, bars);
  ASSERT_EQ(bars.size(), 4u);
  EXPECT_EQ(bars.front(), (CRect{0, 0, 1920, 270}));
  EXPECT_TRUE(
      DVL5::SubtitleSignal(sample, std::nullopt, VIEW, VIEW, VIEW, {250, 269, true}, 2, 0, true));
  EXPECT_FALSE(
      DVL5::SubtitleSignal(sample, std::nullopt, VIEW, VIEW, VIEW, {400, 460, true}, 2, 0, true));

  sample.output.offsets = {};
  DVL5::OsdRegions(sample, std::nullopt, VIEW, VIEW, VIEW, bars);
  EXPECT_TRUE(bars.empty());
  EXPECT_TRUE(
      DVL5::SubtitleSignal(sample, std::nullopt, VIEW, VIEW, VIEW, {400, 460, true}, 2, 0, true));
}

TEST(TestDolbyVisionL5, NativeInvalidWireGeometryUsesBitstreamEdges)
{
  auto sample = Synth(DVL5::Origin::NativeDv);
  sample.output = {3840, 2160, {2000, 2000, 540, 540}};
  const DVL5::Offsets topOnly{0, 0, 108, 0};
  const auto area = DVL5::OutputArea(sample, topOnly, VIEW, DST, VIEW);
  ASSERT_TRUE(area);
  EXPECT_EQ(*area, (CRect{0, 156, 1920, 1020}));
  EXPECT_TRUE(DVL5::SubtitleSignal(sample, topOnly, VIEW, DST, VIEW, {100, 120, true}, 2, 0, true));
  // A destination inset by itself does not declare a bottom L5 bar.
  EXPECT_FALSE(DVL5::SubtitleSignal(sample, topOnly, VIEW, DST, VIEW, {1030, 1040, true}, 2, 0, true));
}

TEST(TestDolbyVisionL5, HeldPictureUsesRawForcedAndDelayedOrdinaryCuePts)
{
  EXPECT_EQ(DVL5::SubtitlePts(1100, 250, 1000, 1200, true, false), 1100.0);
  EXPECT_EQ(DVL5::SubtitlePts(1100, 250, 800, 900, false, true), 850.0);
  EXPECT_FALSE(DVL5::SubtitlePts(1100, 250, 800, 900, false, false));
  EXPECT_FALSE(DVL5::SubtitlePts(1100, 250, 1000, 1200, false, true));
  EXPECT_FALSE(DVL5::SubtitlePts(1100, 250, 1000, 1100, true, true));
  EXPECT_EQ(DVL5::SubtitlePts(1100, 250, 1100, 0, true, false), 1100.0);
}

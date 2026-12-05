/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "utils/Geometry.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace KODI::VIDEO::DVL5
{
enum class Origin : uint8_t
{
  None = 0,
  NativeDv = 1,
  SynthHdr10 = 2,
  SynthHdr10Plus = 3,
  SynthVividPq = 4,
  SynthVividHlg = 5,
  LegacyVs10 = 6,
  Fallback = 7,
  Passthrough = 8,
};

enum class ReadResult
{
  Ready,
  Unsupported,
  Unavailable,
};

struct Offsets
{
  uint16_t left{0};
  uint16_t right{0};
  uint16_t top{0};
  uint16_t bottom{0};
};

struct Raster
{
  uint16_t width{0};
  uint16_t height{0};
  Offsets offsets{};
};

struct Sample
{
  Origin origin{Origin::None};
  uint32_t outputGeneration{0};
  uint32_t sampleSeq{0};
  uint32_t sessionCookie{0};
  uint32_t sessionEpoch{0};
  bool committed{false};
  bool hasSourceL5{false};
  bool tunnelL5{false};
  bool transient{false};
  Raster source{};
  Raster output{};

  bool Native() const { return origin == Origin::NativeDv; }
  bool Synthesized() const
  {
    return origin >= Origin::SynthHdr10 && origin <= Origin::SynthVividHlg;
  }
  bool Eligible() const { return Native() || Synthesized(); }
};

inline Sample SelectSample(ReadResult result, const Sample& sample, bool nativeStream)
{
  if (result == ReadResult::Ready ||
      (result == ReadResult::Unsupported && nativeStream && sample.Native() && sample.committed &&
       sample.tunnelL5))
    return sample;
  return {};
}

enum class SignalClear
{
  None,
  Subtitles,
  All,
};

class State
{
public:
  const Sample& Current() const { return m_sample; }

  SignalClear Update(const Sample& next)
  {
    const bool sameRoute = m_sample.Eligible() && next.origin == m_sample.origin &&
                           next.tunnelL5 == m_sample.tunnelL5 &&
                           next.outputGeneration == m_sample.outputGeneration &&
                           next.sessionCookie == m_sample.sessionCookie &&
                           next.sessionEpoch == m_sample.sessionEpoch;
    if (next.Eligible() && next.committed && !next.transient)
    {
      const bool clearSubtitles = m_sample.tunnelL5 && !sameRoute;
      m_sample = next;
      m_usedGrace = false;
      return clearSubtitles ? SignalClear::Subtitles : SignalClear::None;
    }
    if (next.transient && !next.committed && sameRoute && !m_usedGrace)
    {
      m_usedGrace = true;
      return SignalClear::None;
    }
    return Reset() ? SignalClear::All : SignalClear::None;
  }

  bool Reset()
  {
    const bool hadSample = m_sample.Eligible();
    m_sample = {};
    m_usedGrace = false;
    return hadSample;
  }

private:
  Sample m_sample{};
  bool m_usedGrace{false};
};

inline std::optional<CRect> Project(const Offsets& offsets,
                                   float rasterWidth,
                                   float rasterHeight,
                                   const CRect& target)
{
  if (target.IsEmpty() || rasterWidth <= offsets.left + offsets.right ||
      rasterHeight <= offsets.top + offsets.bottom)
    return std::nullopt;

  const float x = target.Width() / rasterWidth;
  const float y = target.Height() / rasterHeight;
  return CRect{target.x1 + offsets.left * x, target.y1 + offsets.top * y,
               target.x2 - offsets.right * x, target.y2 - offsets.bottom * y};
}

inline std::optional<CRect> SynthSourceArea(const Sample& sample,
                                           int pictureWidth,
                                           int pictureHeight,
                                           const CRect& src)
{
  if (!sample.Synthesized() || !sample.hasSourceL5 || src.IsEmpty())
    return std::nullopt;
  auto area = Project(sample.source.offsets, sample.source.width, sample.source.height,
                      CRect{0, 0, static_cast<float>(pictureWidth), static_cast<float>(pictureHeight)});
  if (!area || area->Intersect(src).IsEmpty())
    return std::nullopt;
  return area;
}

struct VerticalOffsets
{
  int top{0};
  int bottom{0};
};

inline VerticalOffsets Placement(const Sample& sample,
                                 const std::optional<Offsets>& native,
                                 int pictureWidth,
                                 int pictureHeight,
                                 const CRect& src,
                                 const CRect& dst,
                                 int pgsMode)
{
  if (src.IsEmpty() || dst.IsEmpty())
    return {};

  float top = 0;
  float bottom = 0;
  if (sample.Native() && native)
  {
    top = native->top;
    bottom = native->bottom;
  }
  else if (const auto area = SynthSourceArea(sample, pictureWidth, pictureHeight, src))
  {
    top = area->y1 - src.y1;
    bottom = src.y2 - area->y2;
  }
  const bool usable = pgsMode == 0 ? (top > 0 || bottom > 0)
                                  : (pgsMode == 1 ? bottom > 0 : top > 0);
  if (!usable)
    return {};
  const float scale = dst.Height() / src.Height();
  // Overlay placement already starts at dst.y1, so these offsets are relative to dst.
  return {static_cast<int>(std::lround(top * scale)), static_cast<int>(std::lround(bottom * scale))};
}

struct ActiveAreaInfo
{
  VerticalOffsets lines;
  VerticalOffsets percent;
};

inline ActiveAreaInfo Report(const Sample& sample,
                             const std::optional<Offsets>& native,
                             int pictureWidth,
                             int pictureHeight,
                             const CRect& src,
                             const CRect& dst,
                             const CRect& view)
{
  if (src.IsEmpty())
    return {};

  int frameWidth = static_cast<int>(src.Width());
  int frameHeight = static_cast<int>(src.Height());
  VerticalOffsets lines;
  if (sample.Synthesized())
  {
    if (const auto area = SynthSourceArea(sample, pictureWidth, pictureHeight, src))
      lines = {static_cast<int>(std::lround(area->y1 - src.y1)),
               static_cast<int>(std::lround(src.y2 - area->y2))};
  }
  else
  {
    // Keep R10's decoded-dimension tolerance and narrow-container rule for native L5.
    const int decodedWidth = sample.source.width ? sample.source.width : pictureWidth;
    const int decodedHeight = sample.source.height ? sample.source.height : pictureHeight;
    if (decodedWidth * 100 >= frameWidth * 85 && decodedWidth * 100 <= frameWidth * 115 &&
        decodedHeight * 100 >= frameHeight * 85 && decodedHeight * 100 <= frameHeight * 115)
    {
      frameWidth = decodedWidth;
      frameHeight = decodedHeight;
    }
    if (sample.Native() && native && frameWidth * 10 <= frameHeight * 19)
      lines = {native->top, native->bottom};
  }

  int total = frameHeight;
  if (!dst.IsEmpty())
  {
    const float scale = frameHeight / dst.Height();
    const int top = std::lround(std::max(0.0f, dst.y1 - view.y1) * scale);
    const int bottom = std::lround(std::max(0.0f, view.y2 - dst.y2) * scale);
    total += top + bottom;
    lines.top += top;
    lines.bottom += bottom;
  }
  if (total <= 0)
    return {};
  return {lines, {(lines.top * 100 + total / 2) / total, (lines.bottom * 100 + total / 2) / total}};
}

inline std::optional<CRect> NativeOutputArea(const Sample& sample,
                                            const std::optional<Offsets>& native,
                                            const CRect& src,
                                            const CRect& dst)
{
  if (sample.Native() && native)
    return Project(*native, src.Width(), src.Height(), dst);
  return std::nullopt;
}

inline std::optional<CRect> WireOutputArea(const Sample& sample, const CRect& view)
{
  if (sample.Eligible() && sample.tunnelL5)
    return Project(sample.output.offsets, sample.output.width, sample.output.height, view);
  return std::nullopt;
}

inline std::optional<CRect> OutputArea(const Sample& sample,
                                      const std::optional<Offsets>& native,
                                      const CRect& src,
                                      const CRect& dst,
                                      const CRect& view)
{
  const auto wire = WireOutputArea(sample, view);
  auto area = NativeOutputArea(sample, native, src, dst);
  if (!area)
    return wire;
  if (wire)
    area->Intersect(*wire);
  return area;
}

inline void OsdRegions(const Sample& sample,
                       const std::optional<Offsets>& native,
                       const CRect& src,
                       const CRect& dst,
                       const CRect& view,
                       std::vector<CRect>& regions)
{
  regions.clear();
  if (!sample.tunnelL5 || view.IsEmpty())
    return;
  if (auto area = OutputArea(sample, native, src, dst, view))
  {
    area->Intersect(view);
    if (area->y1 > view.y1)
      regions.emplace_back(view.x1, view.y1, view.x2, area->y1);
    if (area->y2 < view.y2)
      regions.emplace_back(view.x1, area->y2, view.x2, view.y2);
    if (area->x1 > view.x1)
      regions.emplace_back(view.x1, view.y1, area->x1, view.y2);
    if (area->x2 < view.x2)
      regions.emplace_back(area->x2, view.y1, view.x2, view.y2);
  }
  else if (sample.Native() && !native)
    regions.push_back(view);
}

inline bool OsdSignal(const Sample& sample,
                      bool enabled,
                      bool background,
                      bool inBars,
                      bool videoMenu,
                      bool avChangeExtended)
{
  return sample.Eligible() && sample.tunnelL5 && enabled &&
         (background || inBars || videoMenu || avChangeExtended);
}

struct SubtitleSpan
{
  int top{0};
  int bottom{0};
  bool visible{false};
  bool image{false};
};

inline bool SubtitleSignal(const Sample& sample,
                           const std::optional<Offsets>& native,
                           const CRect& src,
                           const CRect& dst,
                           const CRect& view,
                           const SubtitleSpan& span,
                           int mode,
                           int pgsMode,
                           bool fullscreen)
{
  if (!sample.Eligible() || !sample.tunnelL5 || !fullscreen)
    return false;
  if (mode == 1)
    return true;
  if (mode != 2 || !span.visible)
    return false;

  if (sample.Native() && span.image && pgsMode >= 3 && pgsMode <= 5)
    return true;

  const auto wire = WireOutputArea(sample, view);
  const auto bitstream = NativeOutputArea(sample, native, src, dst);
  const auto& out = sample.output.offsets;
  const bool wireVertical = wire && (out.top || out.bottom);
  const bool nativeVertical = bitstream && (native->top || native->bottom);
  if (!wireVertical && !nativeVertical)
    return sample.Native();

  // Only an edge with a declared L5 offset contributes to subtitle Auto.
  const auto overlaps = [&](const CRect& area, const Offsets& offsets)
  {
    return (offsets.top > 0 && span.top < area.y1) ||
           (offsets.bottom > 0 && span.bottom > area.y2);
  };
  return (wireVertical && overlaps(*wire, out)) ||
         (nativeVertical && overlaps(*bitstream, *native));
}

inline std::optional<double> SubtitlePts(double picturePts,
                                         double delay,
                                         double start,
                                         double stop,
                                         bool forced,
                                         bool visible)
{
  const double pts = forced ? picturePts : picturePts - delay;
  if ((!forced && !visible) || start > pts || (stop != 0 && stop <= pts))
    return std::nullopt;
  return pts;
}
} // namespace KODI::VIDEO::DVL5

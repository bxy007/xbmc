/*
 *  Copyright (C) 2026 Team CoreELEC / avdvplus
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "utils/AMLUtils.h"

#include <vector>

namespace AMLVS10
{
enum class Source
{
  SDR8,
  SDR10,
  HDR10,
  HLG,
  DV,
  HDR10Plus,
  VividPQ,
  VividHLG,
};

struct SinkCapabilities
{
  bool dvStd{false};
  bool dvLl{false};
  bool hdrPq{false};
  bool hlg{false};
  bool hdr10Plus{false};
  bool vivid{false};

  constexpr bool SupportsDv() const { return dvStd || dvLl; }
};

SinkCapabilities ReadSinkCapabilities();

constexpr bool HasDynamicMetadata(Source source)
{
  return source == Source::HDR10Plus || source == Source::VividPQ || source == Source::VividHLG;
}

constexpr int MenuTarget(Source source, int target)
{
  switch (target)
  {
    case DOLBY_VISION_OUTPUT_MODE_IPT:
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      return source == Source::DV ? DOLBY_VISION_OUTPUT_MODE_BYPASS : DOLBY_VISION_OUTPUT_MODE_IPT;
    case DOLBY_VISION_OUTPUT_MODE_SDR8:
      return DOLBY_VISION_OUTPUT_MODE_SDR10;
    default:
      return target;
  }
}

constexpr bool SupportsOriginal(Source source, const SinkCapabilities& caps)
{
  switch (source)
  {
    case Source::SDR8:
    case Source::SDR10:
      return true;
    case Source::HDR10:
      return caps.hdrPq;
    case Source::HLG:
      return caps.hlg;
    case Source::DV:
      return caps.SupportsDv();
    case Source::HDR10Plus:
      return caps.hdr10Plus && caps.hdrPq;
    case Source::VividPQ:
      return caps.vivid && caps.hdrPq;
    case Source::VividHLG:
      return caps.vivid && caps.hlg;
  }
  return false;
}

constexpr bool IsTargetAvailable(Source source,
                                int target,
                                const SinkCapabilities& caps,
                                bool canDiscard)
{
  switch (MenuTarget(source, target))
  {
    case DOLBY_VISION_OUTPUT_MODE_BYPASS:
      return SupportsOriginal(source, caps);
    case AML_DYN_HDR_DISCARD_METADATA:
      return canDiscard && HasDynamicMetadata(source);
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
      return true;
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
      return caps.hdrPq;
    case DOLBY_VISION_OUTPUT_MODE_IPT:
      return caps.SupportsDv();
    default:
      return false;
  }
}

inline std::vector<int> OutputTargets(Source source,
                                      int current,
                                      const SinkCapabilities& caps,
                                      bool canDiscard)
{
  constexpr int targets[]{DOLBY_VISION_OUTPUT_MODE_BYPASS, AML_DYN_HDR_DISCARD_METADATA,
                          DOLBY_VISION_OUTPUT_MODE_SDR10, DOLBY_VISION_OUTPUT_MODE_HDR10,
                          DOLBY_VISION_OUTPUT_MODE_IPT};
  const int currentTarget = MenuTarget(source, current);
  std::vector<int> options;
  for (const int target : targets)
  {
    // The Original option covers both DV transports on a DV source.
    if ((source == Source::DV && target == DOLBY_VISION_OUTPUT_MODE_IPT) ||
        !IsTargetAvailable(source, target, caps, canDiscard))
      continue;

    if (target == currentTarget)
      options.push_back(current);
    else if (source == Source::DV && target == DOLBY_VISION_OUTPUT_MODE_BYPASS)
      options.push_back(DOLBY_VISION_OUTPUT_MODE_IPT);
    else
      options.push_back(target);
  }
  return options;
}

constexpr int OutputTargetLabel(Source source, int target, bool available)
{
  switch (MenuTarget(source, target))
  {
    case DOLBY_VISION_OUTPUT_MODE_BYPASS:
      return available ? 69542 : 69533;
    case AML_DYN_HDR_DISCARD_METADATA:
      return available ? (source == Source::VividHLG ? 69547 : 69546) : 69560;
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
      return 69543;
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
      return available ? 69544 : 69558;
    case DOLBY_VISION_OUTPUT_MODE_IPT:
      return available ? 69545 : 69559;
    default:
      return 69533;
  }
}

constexpr bool UsesHdr10PlusPeakSource(int target, const SinkCapabilities& caps)
{
  const int choice = MenuTarget(Source::HDR10Plus, target);
  return (choice == DOLBY_VISION_OUTPUT_MODE_SDR10 || choice == DOLBY_VISION_OUTPUT_MODE_HDR10 ||
          choice == DOLBY_VISION_OUTPUT_MODE_IPT) &&
         IsTargetAvailable(Source::HDR10Plus, target, caps, false);
}

constexpr int ResetTarget(Source source, const SinkCapabilities& caps)
{
  switch (source)
  {
    case Source::HDR10:
    case Source::HDR10Plus:
      // HDR10+ in Original can fall back to static HDR10 on a PQ sink.
      return caps.hdrPq ? DOLBY_VISION_OUTPUT_MODE_BYPASS : DOLBY_VISION_OUTPUT_MODE_SDR10;
    case Source::HLG:
      if (caps.hlg)
        return DOLBY_VISION_OUTPUT_MODE_BYPASS;
      if (caps.hdrPq)
        return DOLBY_VISION_OUTPUT_MODE_HDR10;
      return caps.SupportsDv() ? DOLBY_VISION_OUTPUT_MODE_IPT : DOLBY_VISION_OUTPUT_MODE_SDR10;
    case Source::DV:
      if (caps.SupportsDv())
        return DOLBY_VISION_OUTPUT_MODE_IPT;
      return caps.hdrPq ? DOLBY_VISION_OUTPUT_MODE_HDR10 : DOLBY_VISION_OUTPUT_MODE_SDR10;
    default:
      // SDR and the migrated Vivid preferences default to Original.
      return DOLBY_VISION_OUTPUT_MODE_BYPASS;
  }
}
} // namespace AMLVS10

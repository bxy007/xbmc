/*
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "HevcSei.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <iterator>
#include <memory>
#include <utility>

extern "C"
{
#include <libavutil/mastering_display_metadata.h>
}

namespace HDRMetadataUtils
{
inline bool ValidPrimaries(const AVMasteringDisplayMetadata& meta)
{
  const auto hasPoint = [](const AVRational (&xy)[2])
  {
    if (xy[0].den <= 0 || xy[1].den <= 0 || xy[0].num < 0 || xy[1].num < 0 ||
        xy[0].num > xy[0].den || xy[1].num > xy[1].den || !(xy[0].num || xy[1].num))
      return false;
    // z = 1 - x - y must also be nonnegative. Keep FFmpeg rationals exact.
    return static_cast<int64_t>(xy[0].num) * xy[1].den +
               static_cast<int64_t>(xy[1].num) * xy[0].den <=
           static_cast<int64_t>(xy[0].den) * xy[1].den;
  };
  return hasPoint(meta.white_point) &&
         std::all_of(std::begin(meta.display_primaries), std::end(meta.display_primaries), hasPoint);
}

inline bool ValidLuminance(const AVMasteringDisplayMetadata& meta)
{
  const auto& max = meta.max_luminance;
  const auto& min = meta.min_luminance;
  return max.num > 0 && max.den > 0 && min.num >= 0 && min.den > 0 &&
         static_cast<int64_t>(min.num) * max.den <= static_cast<int64_t>(max.num) * min.den;
}

inline std::shared_ptr<AVMasteringDisplayMetadata> MakeAvMasteringMetadata(
    const MasteringDisplayColourVolume& mdcv)
{
  auto meta = std::make_shared<AVMasteringDisplayMetadata>();
  // Rec. ITU-T H.265 D.3.27 orders primaries as [0]=Green, [1]=Blue, [2]=Red.
  // FFmpeg AVMasteringDisplayMetadata orders display_primaries as [0]=Red, [1]=Green, [2]=Blue.
  static constexpr int kSeiToAvPrimary[3] = {2, 0, 1};
  for (int i = 0; i < 3; ++i)
  {
    const DisplayPrimary& src = mdcv.displayPrimaries[kSeiToAvPrimary[i]];
    meta->display_primaries[i][0] = AVRational{static_cast<int>(src.x), 50000};
    meta->display_primaries[i][1] = AVRational{static_cast<int>(src.y), 50000};
  }
  meta->white_point[0] = AVRational{static_cast<int>(mdcv.whitePoint.x), 50000};
  meta->white_point[1] = AVRational{static_cast<int>(mdcv.whitePoint.y), 50000};
  meta->has_primaries = ValidPrimaries(*meta);

  if (mdcv.maxLuminance > 0)
  {
    const int maxLum = static_cast<int>(
        std::min<uint32_t>(mdcv.maxLuminance, static_cast<uint32_t>(INT_MAX)));
    const int minLum = static_cast<int>(
        std::min<uint32_t>(mdcv.minLuminance, static_cast<uint32_t>(INT_MAX)));
    meta->max_luminance = AVRational{maxLum, 1};
    meta->min_luminance = AVRational{minLum, 10000};
    meta->has_luminance = ValidLuminance(*meta);
  }

  if (!meta->has_primaries && !meta->has_luminance)
    return nullptr;

  return meta;
}

inline bool MergeAvMasteringMetadata(std::shared_ptr<AVMasteringDisplayMetadata>& dst,
                                     const MasteringDisplayColourVolume& mdcv,
                                     bool preferBitstream = false)
{
  auto probed = MakeAvMasteringMetadata(mdcv);
  if (!probed)
    return false;

  if (!dst || (preferBitstream && probed->has_primaries && probed->has_luminance))
  {
    dst = std::move(probed);
    return true;
  }

  const bool needPrimaries =
      probed->has_primaries && (preferBitstream || !dst->has_primaries || !ValidPrimaries(*dst));
  const bool needLuminance =
      probed->has_luminance && (preferBitstream || !dst->has_luminance || !ValidLuminance(*dst));
  if (!needPrimaries && !needLuminance)
    return false;

  auto merged = std::make_shared<AVMasteringDisplayMetadata>(*dst);
  if (needPrimaries)
  {
    for (int i = 0; i < 3; ++i)
    {
      merged->display_primaries[i][0] = probed->display_primaries[i][0];
      merged->display_primaries[i][1] = probed->display_primaries[i][1];
    }
    merged->white_point[0] = probed->white_point[0];
    merged->white_point[1] = probed->white_point[1];
    merged->has_primaries = 1;
  }
  if (needLuminance)
  {
    merged->max_luminance = probed->max_luminance;
    merged->min_luminance = probed->min_luminance;
    merged->has_luminance = 1;
  }
  dst = std::move(merged);
  return true;
}

inline bool MergeAvContentLightMetadata(std::shared_ptr<AVContentLightMetadata>& dst,
                                        const ContentLightLevel& cll,
                                        bool preferBitstream = false)
{
  if (cll.maxContentLightLevel == 0 && cll.maxFrameAverageLightLevel == 0)
    return false;

  if (!dst)
  {
    auto meta = std::make_shared<AVContentLightMetadata>();
    meta->MaxCLL = cll.maxContentLightLevel;
    meta->MaxFALL = cll.maxFrameAverageLightLevel;
    dst = std::move(meta);
    return true;
  }

  const bool needCll = cll.maxContentLightLevel > 0 && dst->MaxCLL != cll.maxContentLightLevel &&
                       (preferBitstream || dst->MaxCLL == 0);
  const bool needFall = cll.maxFrameAverageLightLevel > 0 &&
                        dst->MaxFALL != cll.maxFrameAverageLightLevel &&
                        (preferBitstream || dst->MaxFALL == 0);
  if (!needCll && !needFall)
    return false;

  auto merged = std::make_shared<AVContentLightMetadata>(*dst);
  if (needCll)
    merged->MaxCLL = cll.maxContentLightLevel;
  if (needFall)
    merged->MaxFALL = cll.maxFrameAverageLightLevel;
  dst = std::move(merged);
  return true;
}
} // namespace HDRMetadataUtils

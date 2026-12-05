/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/log.h"

#include <assert.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

#ifndef UINT16_MAX
#define UINT16_MAX (65535U)
#endif

#include "BitstreamConverter.h"
#include "HevcSei.h"
#include "HDR10.h"
#include "HDR10Plus.h"
#include "HDR10PlusConvert.h"
#include "HDRVividConvert.h"

#include "utils/StringUtils.h"
#include "cores/VideoPlayer/Process/ProcessInfo.h"
#include "cores/VideoPlayer/DVDStreamInfo.h"

#include <algorithm>
#include <cmath>
#include <new>
#include <fmt/format.h>

extern "C"
{
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/intreadwrite.h>
#ifdef HAVE_LIBDOVI
#include <libdovi/rpu_parser.h>
#endif
}

namespace
{
constexpr uint32_t DV_FEL_TINY_IDR_THRESHOLD = 4096;
constexpr uint32_t DV_FEL_IDR_FILLER_PAYLOAD = 32 * 1024;
constexpr uint32_t DV_FEL_TINY_SLICE_THRESHOLD = 1024;
constexpr uint32_t DV_FEL_SLICE_FILLER_PAYLOAD = 2 * 1024;
}

enum
{
  AVC_NAL_SLICE = 1,
  AVC_NAL_DPA,
  AVC_NAL_DPB,
  AVC_NAL_DPC,
  AVC_NAL_IDR_SLICE,
  AVC_NAL_SEI,
  AVC_NAL_SPS,
  AVC_NAL_PPS,
  AVC_NAL_AUD,
  AVC_NAL_END_SEQUENCE,
  AVC_NAL_END_STREAM,
  AVC_NAL_FILLER_DATA,
  AVC_NAL_SPS_EXT,
  AVC_NAL_AUXILIARY_SLICE = 19
};

enum
{
  HEVC_NAL_TRAIL_N = 0,
  HEVC_NAL_TRAIL_R = 1,
  HEVC_NAL_TSA_N = 2,
  HEVC_NAL_TSA_R = 3,
  HEVC_NAL_STSA_N = 4,
  HEVC_NAL_STSA_R = 5,
  HEVC_NAL_RADL_N = 6,
  HEVC_NAL_RADL_R = 7,
  HEVC_NAL_RASL_N = 8,
  HEVC_NAL_RASL_R = 9,
  HEVC_NAL_BLA_W_LP = 16,
  HEVC_NAL_BLA_W_RADL = 17,
  HEVC_NAL_BLA_N_LP = 18,
  HEVC_NAL_IDR_W_RADL = 19,
  HEVC_NAL_IDR_N_LP = 20,
  HEVC_NAL_CRA_NUT = 21,
  HEVC_NAL_VPS = 32,
  HEVC_NAL_SPS = 33,
  HEVC_NAL_PPS = 34,
  HEVC_NAL_AUD = 35,
  HEVC_NAL_EOS_NUT = 36,
  HEVC_NAL_EOB_NUT = 37,
  HEVC_NAL_FD_NUT = 38,
  HEVC_NAL_SEI_PREFIX = 39,
  HEVC_NAL_SEI_SUFFIX = 40,
  HEVC_NAL_UNSPEC62 = 62, // Dolby Vision RPU
  HEVC_NAL_UNSPEC63 = 63 // Dolby Vision EL
};

enum
{
  SEI_BUFFERING_PERIOD = 0,
  SEI_PIC_TIMING,
  SEI_PAN_SCAN_RECT,
  SEI_FILLER_PAYLOAD,
  SEI_USER_DATA_REGISTERED_ITU_T_T35,
  SEI_USER_DATA_UNREGISTERED,
  SEI_RECOVERY_POINT,
  SEI_DEC_REF_PIC_MARKING_REPETITION,
  SEI_SPARE_PIC,
  SEI_SCENE_INFO,
  SEI_SUB_SEQ_INFO,
  SEI_SUB_SEQ_LAYER_CHARACTERISTICS,
  SEI_SUB_SEQ_CHARACTERISTICS,
  SEI_FULL_FRAME_FREEZE,
  SEI_FULL_FRAME_FREEZE_RELEASE,
  SEI_FULL_FRAME_SNAPSHOT,
  SEI_PROGRESSIVE_REFINEMENT_SEGMENT_START,
  SEI_PROGRESSIVE_REFINEMENT_SEGMENT_END,
  SEI_MOTION_CONSTRAINED_SLICE_GROUP_SET,
  SEI_FILM_GRAIN_CHARACTERISTICS,
  SEI_DEBLOCKING_FILTER_DISPLAY_PREFERENCE,
  SEI_STEREO_VIDEO_INFO,
  SEI_POST_FILTER_HINTS,
  SEI_TONE_MAPPING
};

/*
 *  GStreamer h264 parser
 *  Copyright (C) 2005 Michal Benes <michal.benes@itonis.tv>
 *            (C) 2008 Wim Taymans <wim.taymans@gmail.com>
 *  gsth264parse.c
 *
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *  See LICENSES/README.md for more information.
 */
static void nal_bs_init(nal_bitstream* bs, const uint8_t* data, size_t size)
{
  bs->data = data;
  bs->end = data + size;
  bs->head = 0;
  bs->cache = 0;
  bs->zeroBytes = 0;
  bs->error = false;
}

static uint32_t nal_bs_read(nal_bitstream* bs, int n)
{
  if (n == 0 || bs->error)
    return 0;

  // fill up the cache if we need to
  while (bs->head < n)
  {
    if (bs->data >= bs->end)
    {
      bs->error = true;
      return 0;
    }
    uint8_t byte = *bs->data++;
    if (bs->zeroBytes == 2 && byte == 3)
    {
      if (bs->data == bs->end || *bs->data > 3)
      {
        bs->error = true;
        return 0;
      }
      byte = *bs->data++;
      bs->zeroBytes = 0;
    }
    bs->zeroBytes = byte == 0 ? std::min(bs->zeroBytes + 1, 2) : 0;
    bs->cache = (bs->cache << 8) | byte;
    bs->head += 8;
  }

  bs->head -= n;
  auto res = static_cast<uint32_t>(bs->cache >> bs->head);
  if (n < 32)
    res &= (uint32_t{1} << n) - 1;

  return res;
}

static bool nal_bs_trailing_bits(nal_bitstream& bs)
{
  return nal_bs_read(&bs, 1) == 1 && nal_bs_read(&bs, bs.head) == 0 && !bs.error &&
         std::all_of(bs.data, bs.end, [](uint8_t byte) { return byte == 0; });
}

// read unsigned Exp-Golomb code
static int nal_bs_read_ue(nal_bitstream* bs)
{
  int zeros = 0;
  while (nal_bs_read(bs, 1) == 0)
  {
    if (bs->error || ++zeros == 31)
    {
      bs->error = true;
      return 0;
    }
  }
  return (1 << zeros) - 1 + nal_bs_read(bs, zeros);
}

// read signed Exp-Golomb code
static int nal_bs_read_se(nal_bitstream *bs)
{
  int i = 0;

  i = nal_bs_read_ue (bs);
  /* (-1)^(i+1) Ceil (i / 2) */
  i = (i + 1) / 2 * (i & 1 ? 1 : -1);

  return i;
}

static const uint8_t* hevc_find_sps_nal(const uint8_t* extradata, size_t size,
                                        size_t& sps_nal_size)
{
  if (!extradata || size < 8) return nullptr;

  if (extradata[0] == 0x01)
  {
    if (size < 23) return nullptr;
    size_t pos = 22;
    uint8_t num_arrays = extradata[pos++];

    for (uint8_t i = 0; i < num_arrays; i++)
    {
      if (pos + 3 > size) return nullptr;
      uint8_t nal_type = extradata[pos++] & 0x3F;
      uint16_t num_nalus = (extradata[pos] << 8) | extradata[pos + 1];
      pos += 2;

      for (uint16_t j = 0; j < num_nalus; j++)
      {
        if (pos + 2 > size) return nullptr;
        uint16_t nal_size = (extradata[pos] << 8) | extradata[pos + 1];
        pos += 2;
        if (pos + nal_size > size) return nullptr;

        if (nal_type == HEVC_NAL_SPS)
        {
          sps_nal_size = nal_size;
          return extradata + pos;
        }
        pos += nal_size;
      }
    }
    return nullptr;
  }

  for (size_t pos = 0; pos + 4 < size; pos++)
  {
    size_t header_len = 0;
    if (extradata[pos] == 0 && extradata[pos + 1] == 0 &&
        extradata[pos + 2] == 0 && extradata[pos + 3] == 1)
      header_len = 4;
    else if (extradata[pos] == 0 && extradata[pos + 1] == 0 && extradata[pos + 2] == 1)
      header_len = 3;

    if (header_len == 0) continue;

    size_t nal_start = pos + header_len;
    if (nal_start + 2 > size) return nullptr;

    uint8_t nal_type = (extradata[nal_start] >> 1) & 0x3F;
    if (nal_type != HEVC_NAL_SPS) continue;

    size_t end = size;
    for (size_t s = nal_start + 2; s + 2 < size; s++)
    {
      if (extradata[s] == 0 && extradata[s + 1] == 0 && extradata[s + 2] == 1)
      {
        end = s;
        break;
      }
      if (s + 3 < size && extradata[s] == 0 && extradata[s + 1] == 0 &&
          extradata[s + 2] == 0 && extradata[s + 3] == 1)
      {
        end = s;
        break;
      }
    }

    sps_nal_size = end - nal_start;
    return extradata + nal_start;
  }

  return nullptr;
}

static bool hevc_skip_profile_tier_level(nal_bitstream& bs,
                                        int max_sub_layers_minus1,
                                        H26xVideoSignal* signal)
{
  nal_bs_read(&bs, 2);
  nal_bs_read(&bs, 1);
  nal_bs_read(&bs, 5);
  nal_bs_read(&bs, 32);
  const auto sourceFlags = nal_bs_read(&bs, 16);
  if (signal)
    signal->interlaced = (sourceFlags & 0xc000) == 0x4000;
  nal_bs_read(&bs, 16);
  nal_bs_read(&bs, 16);
  nal_bs_read(&bs, 8);

  std::vector<bool> sub_layer_profile_present(max_sub_layers_minus1, false);
  std::vector<bool> sub_layer_level_present(max_sub_layers_minus1, false);
  for (int i = 0; i < max_sub_layers_minus1; i++)
  {
    sub_layer_profile_present[i] = (nal_bs_read(&bs, 1) != 0);
    sub_layer_level_present[i] = (nal_bs_read(&bs, 1) != 0);
  }

  if (max_sub_layers_minus1 > 0)
  {
    for (int i = max_sub_layers_minus1; i < 8; i++)
      nal_bs_read(&bs, 2);
  }

  for (int i = 0; i < max_sub_layers_minus1; i++)
  {
    if (sub_layer_profile_present[i])
    {
      nal_bs_read(&bs, 2);
      nal_bs_read(&bs, 1);
      nal_bs_read(&bs, 5);
      nal_bs_read(&bs, 32);
      nal_bs_read(&bs, 16);
      nal_bs_read(&bs, 16);
      nal_bs_read(&bs, 16);
    }
    if (sub_layer_level_present[i])
      nal_bs_read(&bs, 8);
  }

  return !bs.error;
}

static void hevc_skip_scaling_list_data(nal_bitstream& bs)
{
  for (int sizeId = 0; sizeId < 4; sizeId++)
  {
    int step = (sizeId == 3) ? 3 : 1;
    for (int matrixId = 0; matrixId < 6; matrixId += step)
    {
      int scaling_list_pred_mode_flag = nal_bs_read(&bs, 1);
      if (!scaling_list_pred_mode_flag)
      {
        nal_bs_read_ue(&bs);
      }
      else
      {
        int coefNum = std::min(64, 1 << (4 + (sizeId << 1)));
        if (sizeId > 1)
          nal_bs_read_se(&bs);
        for (int i = 0; i < coefNum; i++)
          nal_bs_read_se(&bs);
      }
    }
  }
}

static bool hevc_parse_st_ref_pic_set(nal_bitstream& bs, int stRpsIdx,
                                      int num_short_term_ref_pic_sets,
                                      std::vector<int>& numDeltaPocs)
{
  bool inter_pred_flag = false;
  if (stRpsIdx != 0)
    inter_pred_flag = (nal_bs_read(&bs, 1) != 0);

  if (inter_pred_flag)
  {
    int delta_idx_minus1 = 0;
    if (stRpsIdx == num_short_term_ref_pic_sets)
      delta_idx_minus1 = nal_bs_read_ue(&bs);
    nal_bs_read(&bs, 1);
    nal_bs_read_ue(&bs);

    int refRpsIdx = stRpsIdx - (delta_idx_minus1 + 1);
    if (refRpsIdx < 0 || refRpsIdx >= static_cast<int>(numDeltaPocs.size()))
      return false;
    int refNumDeltaPocs = numDeltaPocs[refRpsIdx];

    int numDelta = 0;
    for (int j = 0; j <= refNumDeltaPocs; j++)
    {
      int used_by_curr_pic_flag = nal_bs_read(&bs, 1);
      int use_delta_flag = 1;
      if (!used_by_curr_pic_flag)
        use_delta_flag = nal_bs_read(&bs, 1);
      if (used_by_curr_pic_flag || use_delta_flag)
        numDelta++;
    }
    numDeltaPocs[stRpsIdx] = numDelta;
  }
  else
  {
    int num_negative_pics = nal_bs_read_ue(&bs);
    int num_positive_pics = nal_bs_read_ue(&bs);

    if (num_negative_pics < 0 || num_negative_pics > 64 ||
        num_positive_pics < 0 || num_positive_pics > 64)
      return false;

    for (int i = 0; i < num_negative_pics; i++)
    {
      nal_bs_read_ue(&bs);
      nal_bs_read(&bs, 1);
    }
    for (int i = 0; i < num_positive_pics; i++)
    {
      nal_bs_read_ue(&bs);
      nal_bs_read(&bs, 1);
    }
    numDeltaPocs[stRpsIdx] = num_negative_pics + num_positive_pics;
  }

  return !bs.error;
}

static void SkipCpbEntries(nal_bitstream& bs, int count, bool subPicture)
{
  for (int i = 0; i < count; ++i)
  {
    nal_bs_read_ue(&bs); // bit_rate_value_minus1
    nal_bs_read_ue(&bs); // cpb_size_value_minus1
    if (subPicture)
    {
      nal_bs_read_ue(&bs); // cpb_size_du_value_minus1
      nal_bs_read_ue(&bs); // bit_rate_du_value_minus1
    }
    nal_bs_read(&bs, 1); // cbr_flag
  }
}

static bool SkipHevcHrd(nal_bitstream& bs, int maxSubLayersMinus1)
{
  const bool nalHrd = nal_bs_read(&bs, 1);
  const bool vclHrd = nal_bs_read(&bs, 1);
  bool subPicture = false;
  if (nalHrd || vclHrd)
  {
    subPicture = nal_bs_read(&bs, 1);
    if (subPicture)
      nal_bs_read(&bs, 19); // tick divisor and sub-picture delay lengths
    nal_bs_read(&bs, subPicture ? 12 : 8); // bit rate and CPB size scales
    nal_bs_read(&bs, 15); // CPB removal and DPB output delay lengths
  }

  for (int subLayer = 0; subLayer <= maxSubLayersMinus1; ++subLayer)
  {
    const bool fixedRate = nal_bs_read(&bs, 1) || nal_bs_read(&bs, 1);
    bool lowDelay = false;
    if (fixedRate)
      nal_bs_read_ue(&bs); // elemental_duration_in_tc_minus1
    else
      lowDelay = nal_bs_read(&bs, 1);
    const int count = lowDelay ? 1 : nal_bs_read_ue(&bs) + 1;
    if (count > 32)
      return false;
    if (nalHrd)
      SkipCpbEntries(bs, count, subPicture);
    if (vclHrd)
      SkipCpbEntries(bs, count, subPicture);
  }
  return !bs.error;
}

static bool ReadHevcVuiTail(nal_bitstream& bs, int maxSubLayersMinus1, bool& interlaced)
{
  if (nal_bs_read(&bs, 1)) // chroma_loc_info_present_flag
  {
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
  }
  nal_bs_read(&bs, 1); // neutral_chroma_indication_flag
  interlaced |= nal_bs_read(&bs, 1) != 0; // field_seq_flag
  nal_bs_read(&bs, 1); // frame_field_info_present_flag
  if (nal_bs_read(&bs, 1)) // default_display_window_flag
  {
    for (int i = 0; i < 4; ++i)
      nal_bs_read_ue(&bs);
  }
  if (nal_bs_read(&bs, 1)) // vui_timing_info_present_flag
  {
    nal_bs_read(&bs, 32); // vui_num_units_in_tick
    nal_bs_read(&bs, 32); // vui_time_scale
    if (nal_bs_read(&bs, 1)) // vui_poc_proportional_to_timing_flag
      nal_bs_read_ue(&bs);
    if (nal_bs_read(&bs, 1) && !SkipHevcHrd(bs, maxSubLayersMinus1))
      return false;
  }
  if (nal_bs_read(&bs, 1)) // bitstream_restriction_flag
  {
    nal_bs_read(&bs, 3);
    for (int i = 0; i < 5; ++i)
      nal_bs_read_ue(&bs);
  }
  return !bs.error;
}

static std::optional<uint8_t> HevcSpsVuiTransfer(const uint8_t* spsNal,
                                                 size_t size,
                                                 H26xVideoSignal* signal)
{
  if (!spsNal || size < 3 || (spsNal[0] & 0x80) ||
      ((spsNal[0] >> 1) & 0x3f) != HEVC_NAL_SPS || !(spsNal[1] & 7))
    return std::nullopt;

  nal_bitstream bs;
  nal_bs_init(&bs, spsNal + 2, size - 2);

  nal_bs_read(&bs, 4);
  int max_sub_layers_minus1 = nal_bs_read(&bs, 3);
  nal_bs_read(&bs, 1);

  H26xVideoSignal parsed;
  if (max_sub_layers_minus1 > 6 || !hevc_skip_profile_tier_level(bs, max_sub_layers_minus1, &parsed))
    return std::nullopt;

  if (nal_bs_read_ue(&bs) > 15) // sps_seq_parameter_set_id
    return std::nullopt;

  int chroma_format_idc = nal_bs_read_ue(&bs);
  if (chroma_format_idc > 3)
    return std::nullopt;
  if (chroma_format_idc == 3)
    nal_bs_read(&bs, 1);

  const int width = nal_bs_read_ue(&bs);
  const int height = nal_bs_read_ue(&bs);
  if (!width || !height)
    return std::nullopt;

  if (nal_bs_read(&bs, 1))
  {
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
  }

  const int lumaDepth = nal_bs_read_ue(&bs);
  const int chromaDepth = nal_bs_read_ue(&bs);
  if (lumaDepth > 8 || chromaDepth > 8)
    return std::nullopt;
  parsed.chromaFormat = chroma_format_idc;
  parsed.bitDepth = 8 + std::max(lumaDepth, chromaDepth);
  int log2_max_pic_order_cnt_lsb_minus4 = nal_bs_read_ue(&bs);
  if (log2_max_pic_order_cnt_lsb_minus4 > 12)
    return std::nullopt;

  int sps_sub_layer_ordering_info_present_flag = nal_bs_read(&bs, 1);
  int start_layer = sps_sub_layer_ordering_info_present_flag ? 0 : max_sub_layers_minus1;
  for (int i = start_layer; i <= max_sub_layers_minus1; i++)
  {
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
  }

  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);
  nal_bs_read_ue(&bs);

  int scaling_list_enabled_flag = nal_bs_read(&bs, 1);
  if (scaling_list_enabled_flag)
  {
    int sps_scaling_list_data_present_flag = nal_bs_read(&bs, 1);
    if (sps_scaling_list_data_present_flag)
      hevc_skip_scaling_list_data(bs);
  }

  nal_bs_read(&bs, 1);
  nal_bs_read(&bs, 1);
  int pcm_enabled_flag = nal_bs_read(&bs, 1);
  if (pcm_enabled_flag)
  {
    nal_bs_read(&bs, 4);
    nal_bs_read(&bs, 4);
    nal_bs_read_ue(&bs);
    nal_bs_read_ue(&bs);
    nal_bs_read(&bs, 1);
  }

  int num_short_term_ref_pic_sets = nal_bs_read_ue(&bs);
  if (num_short_term_ref_pic_sets < 0 || num_short_term_ref_pic_sets > 64)
    return std::nullopt;

  std::vector<int> numDeltaPocs(num_short_term_ref_pic_sets, 0);
  for (int i = 0; i < num_short_term_ref_pic_sets; i++)
  {
    if (!hevc_parse_st_ref_pic_set(bs, i, num_short_term_ref_pic_sets, numDeltaPocs))
      return std::nullopt;
  }

  if (nal_bs_read(&bs, 1))
  {
    int num_long_term_ref_pics_sps = nal_bs_read_ue(&bs);
    if (num_long_term_ref_pics_sps < 0 || num_long_term_ref_pics_sps > 32)
      return std::nullopt;
    int poc_bits = log2_max_pic_order_cnt_lsb_minus4 + 4;
    if (poc_bits < 4 || poc_bits > 16) return std::nullopt;
    for (int i = 0; i < num_long_term_ref_pics_sps; i++)
    {
      nal_bs_read(&bs, poc_bits);
      nal_bs_read(&bs, 1);
    }
  }

  nal_bs_read(&bs, 1);
  nal_bs_read(&bs, 1);

  const bool vuiPresent = nal_bs_read(&bs, 1);
  std::optional<uint8_t> vuiTransfer;
  if (vuiPresent)
  {
    if (nal_bs_read(&bs, 1))
    {
      int aspect_ratio_idc = nal_bs_read(&bs, 8);
      if (aspect_ratio_idc == 255)
      {
        nal_bs_read(&bs, 16);
        nal_bs_read(&bs, 16);
      }
    }

    if (nal_bs_read(&bs, 1))
      nal_bs_read(&bs, 1);

    if (nal_bs_read(&bs, 1))
    {
      nal_bs_read(&bs, 4); // video_format and video_full_range_flag
      if (nal_bs_read(&bs, 1))
      {
        parsed.primaries = static_cast<AVColorPrimaries>(nal_bs_read(&bs, 8));
        parsed.bt2020 = parsed.primaries == AVCOL_PRI_BT2020;
        vuiTransfer = static_cast<uint8_t>(nal_bs_read(&bs, 8));
        parsed.transfer = static_cast<AVColorTransferCharacteristic>(*vuiTransfer);
        nal_bs_read(&bs, 8); // matrix_coefficients
      }
    }
  }

  if (bs.error)
    return std::nullopt;
  if (!signal)
    return vuiTransfer;

  if (vuiPresent && !ReadHevcVuiTail(bs, max_sub_layers_minus1, parsed.interlaced))
    return vuiTransfer;
  if (nal_bs_read(&bs, 1)) // sps_extension_present_flag
  {
    const bool rangeExtension = nal_bs_read(&bs, 1);
    if (nal_bs_read(&bs, 7)) // multilayer, 3D, SCC and reserved extensions
      return vuiTransfer;
    if (rangeExtension)
      nal_bs_read(&bs, 9);
  }
  if (nal_bs_trailing_bits(bs))
  {
    parsed.spsParsed = true;
    *signal = parsed;
  }
  return vuiTransfer;
}

std::optional<uint8_t> CBitstreamConverter::hevc_extract_sps_vui_transfer(
    const uint8_t* extradata, size_t size, H26xVideoSignal* signal)
{
  if (signal)
    *signal = {};
  size_t spsSize = 0;
  const uint8_t* sps = hevc_find_sps_nal(extradata, size, spsSize);
  return HevcSpsVuiTransfer(sps, spsSize, signal);
}

static const uint8_t* avc_find_startcode_internal(const uint8_t* p, const uint8_t* end)
{
  while (end - p >= 3)
  {
    p = static_cast<const uint8_t*>(memchr(p, 0, end - p - 2));
    if (!p)
      break;
    if (p[1] == 0 && p[2] == 1)
      return p;
    ++p;
  }
  return end;
}

static const uint8_t* avc_find_startcode(const uint8_t* p, const uint8_t* end)
{
  const uint8_t* out = avc_find_startcode_internal(p, end);
  if (p < out && out < end && !out[-1])
    out--;
  return out;
}

static bool ParseH264Sequence(const uint8_t* data,
                              size_t size,
                              h264_sequence* sequence,
                              H26xVideoSignal* signal,
                              bool annexB);

H26xVideoSignal CBitstreamConverter::H26xAnnexBVideoSignal(AVCodecID codec,
                                                         const uint8_t* data,
                                                         size_t size)
{
  return H26xPacketVideoSignal(codec, data, size, 0, true);
}

H26xVideoSignal CBitstreamConverter::H26xPacketVideoSignal(AVCodecID codec,
                                                          const uint8_t* data,
                                                          size_t size,
                                                          unsigned int nalLengthSize,
                                                          bool inspectHdr)
{
  H26xVideoSignal sps;
  if (!data || !size || nalLengthSize > 4 || (codec != AV_CODEC_ID_H264 && codec != AV_CODEC_ID_HEVC))
    return sps;

  H26xVideoSignal signal;
  std::optional<AVColorTransferCharacteristic> seiTransfer;
  const auto observeTransfer = [&signal](AVColorTransferCharacteristic transfer) {
    if (transfer == AVCOL_TRC_ARIB_STD_B67 &&
        (signal.hdr == StreamHdrType::HDR_TYPE_NONE || signal.hdr == StreamHdrType::HDR_TYPE_HDR10))
      signal.hdr = StreamHdrType::HDR_TYPE_HLG;
    else if (transfer == AVCOL_TRC_SMPTE2084 && signal.hdr == StreamHdrType::HDR_TYPE_NONE)
      signal.hdr = StreamHdrType::HDR_TYPE_HDR10;
    if (transfer == AVCOL_TRC_ARIB_STD_B67 ||
        (transfer == AVCOL_TRC_SMPTE2084 && signal.transfer == AVCOL_TRC_UNSPECIFIED))
      signal.transfer = transfer;
  };

  const bool hevc = codec == AV_CODEC_ID_HEVC;
  const auto nalType = [hevc](uint8_t header) {
    return hevc ? (header >> 1) & 0x3f : header & 0x1f;
  };
  const auto stopAtVcl = [&](uint8_t header) {
    const int type = nalType(header);
    return !inspectHdr &&
           (hevc ? type < HEVC_NAL_VPS : (type >= AVC_NAL_SLICE && type <= AVC_NAL_IDR_SLICE));
  };
  const auto readNal = [&](const uint8_t* start, size_t length) {
    if (length < (hevc ? 2u : 1u))
      return;
    const int type = nalType(*start);
    if (type == (hevc ? int{HEVC_NAL_SPS} : int{AVC_NAL_SPS}))
    {
      H26xVideoSignal parsed;
      if (hevc)
      {
        if (const auto transfer = HevcSpsVuiTransfer(start, length, &parsed))
          observeTransfer(static_cast<AVColorTransferCharacteristic>(*transfer));
      }
      else
      {
        ParseH264Sequence(start, length, nullptr, &parsed, false);
        observeTransfer(parsed.transfer);
      }
      if (parsed.spsParsed)
        sps = parsed;
    }
    else if (!inspectHdr)
      return;
    else if (hevc && type == HEVC_NAL_UNSPEC62)
      signal.hdr = StreamHdrType::HDR_TYPE_DOLBYVISION;
    else if (hevc ? (type == HEVC_NAL_SEI_PREFIX || type == HEVC_NAL_SEI_SUFFIX)
                  : type == AVC_NAL_SEI)
    {
      const auto sei = CHevcSei::ExtractMetadata(start, length, hevc ? 2 : 1);
      if (sei.alternativeTransferCharacteristics)
      {
        seiTransfer = static_cast<AVColorTransferCharacteristic>(
            *sei.alternativeTransferCharacteristics);
        observeTransfer(*seiTransfer);
      }
      if (signal.hdr == StreamHdrType::HDR_TYPE_DOLBYVISION)
        return;
      if (sei.hdr10Plus)
        signal.hdr = StreamHdrType::HDR_TYPE_HDR10PLUS;
      else if (sei.hdrVivid)
        signal.hdr = StreamHdrType::HDR_TYPE_HDR_VIVID;
      else if ((sei.masteringDisplayColourVolume || sei.contentLightLevel) &&
               signal.hdr == StreamHdrType::HDR_TYPE_NONE)
        signal.hdr = StreamHdrType::HDR_TYPE_HDR10;
    }
  };

  const uint8_t* const end = data + size;
  if (nalLengthSize)
  {
    while (end - data >= static_cast<std::ptrdiff_t>(nalLengthSize))
    {
      size_t length = 0;
      for (unsigned int i = 0; i < nalLengthSize; ++i)
        length = (length << 8) | *data++;
      if (!length || length > static_cast<size_t>(end - data) || stopAtVcl(*data))
        break;
      readNal(data, length);
      data += length;
    }
  }
  else
  {
    for (const uint8_t* start = avc_find_startcode(data, end); start < end;)
    {
      while (start < end && *start == 0)
        ++start;
      // In an SPS-only scan, stop before looking through the slice payload.
      if (start == end || ++start == end || stopAtVcl(*start))
        break;
      const uint8_t* next = avc_find_startcode(start, end);
      readNal(start, next - start);
      start = next;
    }
  }
  sps.hdr = signal.hdr;
  if (signal.transfer != AVCOL_TRC_UNSPECIFIED)
    sps.transfer = signal.transfer;
  else if (seiTransfer)
    sps.transfer = *seiTransfer;
  return sps;
}

static bool has_sei_recovery_point(const uint8_t* p, const uint8_t* end)
{
  int pt(0), ps(0), offset(1);

  do
  {
    pt = 0;
    do
    {
      pt += p[offset];
    } while (p[offset++] == 0xFF);

    ps = 0;
    do
    {
      ps += p[offset];
    } while (p[offset++] == 0xFF);

    if (pt == SEI_RECOVERY_POINT)
    {
      nal_bitstream bs;
      nal_bs_init(&bs, p + offset, ps);
      return nal_bs_read_ue(&bs) >= 0;
    }
    offset += ps;
  } while (p + offset < end && p[offset] != 0x80);

  return false;
}

////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////
CBitstreamParser::CBitstreamParser() = default;

void CBitstreamParser::Close()
{
}

bool CBitstreamParser::CanStartDecode(const uint8_t* buf, int buf_size)
{
  if (!buf)
    return false;

  bool rtn = false;
  uint32_t state = -1;
  const uint8_t *buf_begin, *buf_end = buf + buf_size;

  for (; rtn == false;)
  {
    buf = find_start_code(buf, buf_end, &state);
    if (buf >= buf_end)
    {
      break;
    }

    switch (state & 0x1f)
    {
      case AVC_NAL_SLICE:
        break;
      case AVC_NAL_IDR_SLICE:
        rtn = true;
        break;
      case AVC_NAL_SEI:
        buf_begin = buf - 1;
        buf = find_start_code(buf, buf_end, &state) - 4;
        if (has_sei_recovery_point(buf_begin, buf))
          rtn = true;
        break;
      case AVC_NAL_SPS:
        rtn = true;
        break;
      case AVC_NAL_PPS:
        break;
      default:
        break;
    }
  }

  return rtn;
}

////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////
namespace
{
class ElRbspReader
{
public:
  ElRbspReader(const uint8_t* data, size_t size) : m_next(data), m_end(data + size) {}

  bool Read(unsigned count, unsigned& value)
  {
    value = 0;
    for (unsigned i = 0; i < count; ++i)
    {
      if (m_bits == 0)
      {
        if (m_next == m_end)
          return false;
        m_byte = *m_next++;
        if (m_zeroes == 2)
        {
          if (m_byte == 3)
          {
            if (m_next == m_end || *m_next > 3)
              return false;
            m_zeroes = 0;
            m_byte = *m_next++;
          }
          else if (m_byte < 3)
          {
            return false;
          }
        }
        m_zeroes = m_byte == 0 ? m_zeroes + 1 : 0;
        m_bits = 8;
      }
      value = (value << 1) | ((m_byte >> --m_bits) & 1);
    }
    return true;
  }

  bool Skip(unsigned count)
  {
    unsigned unused;
    return Read(count, unused);
  }

  bool Ue(unsigned maxValue, unsigned& value)
  {
    unsigned bit, zeroes = 0;
    do
    {
      if (!Read(1, bit))
        return false;
      if (!bit && ++zeroes > 6)
        return false;
    } while (!bit);

    unsigned suffix;
    if (!Read(zeroes, suffix))
      return false;
    value = (1U << zeroes) - 1 + suffix;
    return value <= maxValue;
  }

private:
  const uint8_t* m_next;
  const uint8_t* m_end;
  unsigned m_byte{0};
  unsigned m_bits{0};
  unsigned m_zeroes{0};
};

bool IsClosedIdr(unsigned type)
{
  return type == HEVC_NAL_IDR_W_RADL || type == HEVC_NAL_IDR_N_LP;
}

bool IsHevcBla(unsigned type)
{
  return type >= HEVC_NAL_BLA_W_LP && type <= HEVC_NAL_BLA_N_LP;
}

bool IsHevcRasl(unsigned type)
{
  return type == HEVC_NAL_RASL_N || type == HEVC_NAL_RASL_R;
}

bool IsElIrap(unsigned type)
{
  return type >= HEVC_NAL_BLA_W_LP && type <= HEVC_NAL_CRA_NUT;
}

struct TinyBlPicture
{
  void AddNal(unsigned type, uint32_t size, uint32_t end)
  {
    if (type < HEVC_NAL_VPS)
    {
      if (bytes == 0)
        firstType = type;
      bytes += size;
      lastVclEnd = end;
      vclAfterBoundary |= boundarySeen;
    }
    else if (type == HEVC_NAL_UNSPEC62 || type == HEVC_NAL_UNSPEC63 ||
             type == HEVC_NAL_EOS_NUT || type == HEVC_NAL_EOB_NUT)
      boundarySeen = true;
  }

  uint32_t FillerSize() const
  {
    // Preserve the original NAL order for input with an interleaved boundary.
    if (bytes == 0 || vclAfterBoundary)
      return 0;
    if (IsClosedIdr(firstType) || firstType == HEVC_NAL_CRA_NUT)
      return bytes < DV_FEL_TINY_IDR_THRESHOLD ? DV_FEL_IDR_FILLER_PAYLOAD : 0;
    if (firstType <= HEVC_NAL_RASL_R || IsHevcBla(firstType))
      return bytes < DV_FEL_TINY_SLICE_THRESHOLD ? DV_FEL_SLICE_FILLER_PAYLOAD : 0;
    return 0;
  }

  uint64_t bytes{0};
  uint32_t lastVclEnd{0};
  unsigned firstType{0};
  bool boundarySeen{false};
  bool vclAfterBoundary{false};
};

bool ValidHevcNalHeader(const uint8_t* data, size_t size)
{
  return size >= 2 && (data[0] & 0x80) == 0 && (data[1] & 7) != 0;
}

const uint8_t* GetWrappedEl(const uint8_t* nal, size_t size)
{
  if (size < 4 || !ValidHevcNalHeader(nal, size) ||
      ((nal[0] >> 1) & 0x3f) != HEVC_NAL_UNSPEC63 ||
      !ValidHevcNalHeader(nal + 2, size - 2))
    return nullptr;
  return nal + 2;
}

bool IsShortHevcSei(unsigned type, const uint8_t* nal, size_t size)
{
  if (type == HEVC_NAL_UNSPEC63)
  {
    if (const uint8_t* el = GetWrappedEl(nal, size))
    {
      type = (el[0] >> 1) & 0x3f;
      size -= 2;
    }
  }

  // The decoder needs the two-byte NAL header and at least one byte each for
  // payload_type and payload_size. A shorter SEI can consume the next start code.
  return (type == HEVC_NAL_SEI_PREFIX || type == HEVC_NAL_SEI_SUFFIX) && size < 4;
}

bool IsAnnexbExtraData(const uint8_t* data, int size)
{
  if (size == 0)
    return true;
  if (!data || size < 3)
    return false;
  const uint8_t* const end = data + size;
  const uint8_t* const sc = avc_find_startcode(data, end);
  return sc != end && std::all_of(data, sc, [](uint8_t byte) { return byte == 0; });
}

bool ReadElSpsIds(ElRbspReader& bits, unsigned& id, unsigned& parent)
{
  unsigned subLayers;
  if (!bits.Read(4, parent) || !bits.Read(3, subLayers) || subLayers > 6 ||
      !bits.Skip(1 + 96))
    return false;

  std::array<unsigned, 6> profile{}, level{};
  for (unsigned i = 0; i < subLayers; ++i)
    if (!bits.Read(1, profile[i]) || !bits.Read(1, level[i]))
      return false;
  if (subLayers && !bits.Skip(2 * (8 - subLayers)))
    return false;
  for (unsigned i = 0; i < subLayers; ++i)
    if (!bits.Skip(profile[i] * 88 + level[i] * 8))
      return false;
  return bits.Ue(15, id);
}

bool ReadElIrapPps(const uint8_t* nal, size_t size, unsigned& ppsId)
{
  if (size <= 2 || !IsElIrap((nal[0] >> 1) & 63))
    return false;
  ElRbspReader bits(nal + 2, size - 2);
  unsigned first;
  return bits.Read(1, first) && first && bits.Skip(1) && bits.Ue(63, ppsId);
}

void AppendWrappedEl(std::vector<uint8_t>& output, const std::vector<uint8_t>& nal)
{
  constexpr uint8_t prefix[] = {0, 0, 1, 0x7e, 1};
  output.insert(output.end(), std::begin(prefix), std::end(prefix));
  output.insert(output.end(), nal.begin(), nal.end());
}

class DecodeStartTransaction
{
public:
  DecodeStartTransaction(bool& started, DOVIMode& mode)
    : m_started(started), m_mode(mode), m_previousStarted(started), m_previousMode(mode)
  {
  }

  ~DecodeStartTransaction()
  {
    if (!m_committed)
    {
      m_started = m_previousStarted;
      m_mode = m_previousMode;
    }
  }

  void Commit() { m_committed = true; }

private:
  bool& m_started;
  DOVIMode& m_mode;
  bool m_previousStarted;
  DOVIMode m_previousMode;
  bool m_committed{false};
};

bool ReadLengthPrefixedNal(const uint8_t*& buf,
                           const uint8_t* end,
                           unsigned lengthSize,
                           unsigned headerSize,
                           uint32_t& size)
{
  if (lengthSize == 0 || lengthSize > 4 || end - buf < static_cast<ptrdiff_t>(lengthSize))
    return false;

  size = 0;
  for (unsigned i = 0; i < lengthSize; ++i)
    size = (size << 8) | buf[i];
  buf += lengthSize;
  return size >= headerSize && size <= static_cast<size_t>(end - buf);
}
} // namespace

void CBitstreamConverter::ElParameterSets::Store(const uint8_t* nal, size_t size, bool pending)
{
  constexpr size_t MAX_PARAMETER_SET_BYTES = 256 * 1024;
  if (size <= 2)
    return;

  ElRbspReader bits(nal + 2, size - 2);
  unsigned id, parent = 0;
  ElParameterSet* set;
  switch ((nal[0] >> 1) & 63)
  {
    case HEVC_NAL_VPS:
      if (!bits.Read(4, id))
        return;
      set = &vps[id];
      break;
    case HEVC_NAL_SPS:
      if (!ReadElSpsIds(bits, id, parent))
        return;
      set = &sps[id];
      break;
    case HEVC_NAL_PPS:
      if (!bits.Ue(63, id) || !bits.Ue(15, parent))
        return;
      set = &pps[id];
      break;
    default:
      return;
  }

  const size_t retainedBytes = bytes - set->nal.size();
  if (size > MAX_PARAMETER_SET_BYTES - retainedBytes)
  {
    // This definition supersedes the old bytes even if it does not fit.
    bytes -= set->nal.size();
    *set = {};
    return;
  }

  if (set->nal.size() == size && std::equal(set->nal.begin(), set->nal.end(), nal))
  {
    if (!pending)
      set->pending = false;
    return;
  }

  set->nal.assign(nal, nal + size);
  set->parent = parent;
  set->pending = pending;
  bytes = retainedBytes + size;
}

bool CBitstreamConverter::ElParameterSets::Matches(unsigned ppsId) const
{
  const auto& p = pps[ppsId];
  if (p.nal.empty())
    return false;
  const auto& s = sps[p.parent];
  return !s.nal.empty() && !vps[s.parent].nal.empty();
}

bool CBitstreamConverter::ElParameterSets::HasPending() const
{
  return std::any_of(pps.begin(), pps.end(), [](const auto& set) { return set.pending; }) ||
         std::any_of(sps.begin(), sps.end(), [](const auto& set) { return set.pending; }) ||
         std::any_of(vps.begin(), vps.end(), [](const auto& set) { return set.pending; });
}

void CBitstreamConverter::ElParameterSets::EmitPending(std::vector<uint8_t>& output)
{
  std::array<bool, 16> neededVps{}, neededSps{};
  std::array<bool, 64> neededPps{};

  for (unsigned id = 0; id < pps.size(); ++id)
  {
    if (!Matches(id))
      continue;
    const unsigned spsId = pps[id].parent;
    const unsigned vpsId = sps[spsId].parent;
    if (pps[id].pending || sps[spsId].pending || vps[vpsId].pending)
    {
      neededPps[id] = true;
      neededSps[spsId] = true;
      neededVps[vpsId] = true;
    }
  }

  const auto emit = [&output](auto& sets, const auto& needed) {
    for (unsigned id = 0; id < sets.size(); ++id)
    {
      if (!needed[id])
        continue;
      AppendWrappedEl(output, sets[id].nal);
      sets[id].pending = false;
    }
  };
  emit(vps, neededVps);
  emit(sps, neededSps);
  emit(pps, neededPps);
}

bool CBitstreamConverter::UseElStartupGate() const
{
  return m_amlElStartupGate && m_codec == AV_CODEC_ID_HEVC &&
         (m_hints.dovi.dv_profile == 4 || m_hints.dovi.dv_profile == 7) &&
         m_hints.dovi_el_type != DOVIELType::TYPE_MEL && !m_hints.stills;
}

void CBitstreamConverter::ResetElStartup()
{
  m_elSpsReady = m_elPpsReady = false;
  m_elReady = m_useElOutput = false;
  m_elDropLeadingRasl = m_elSequenceStart = false;
  m_blSeenPic = m_blDropLeadingRasl = m_blSequenceStart = false;
  m_elParameterSets = {};
  m_elOutput.clear();
}

// All input forms reach this check as complete Annex-B AUs. Keep their BL/RPU
// bytes in place and publish the new EL state only after the output is built.
bool CBitstreamConverter::FilterElStartup(const uint8_t* data, int size, bool allowEl)
{
  const uint8_t* const end = size > 0 ? data + size : data;
  const uint8_t* const first = size > 0 ? avc_find_startcode(data, end) : end;
  if (first == end)
  {
    if (!allowEl)
      ResetElStartup();
    return true;
  }

  try
  {
    const uint8_t* firstVcl = nullptr;
    const uint8_t* firstPrefixSei = nullptr;
    const uint8_t* lastAud = nullptr;
    bool hasEl = false;
    bool hasBlVcl = false;
    bool blFirstSegment = false;
    bool blBeginsSequence = m_blSequenceStart;
    bool blEndsSequence = false;
    unsigned blVclType = 0;
    bool hasParameterSets = false;
    bool beginsSequence = m_elSequenceStart;
    bool endsSequence = false;
    bool firstSegment = false;
    unsigned vclType = 0;
    unsigned irapPpsId = 0;
    bool hasIrapPps = false;

    for (const uint8_t* start = first; start < end;)
    {
      const uint8_t* nal = start + (start[2] == 1 ? 3 : 4);
      const uint8_t* next = avc_find_startcode(nal, end);
      const size_t nalSize = next - nal;
      if (!ValidHevcNalHeader(nal, nalSize))
        return false;
      const unsigned type = (nal[0] >> 1) & 63;
      if (type == HEVC_NAL_UNSPEC63)
      {
        hasEl = true;
        const uint8_t* el = GetWrappedEl(nal, nalSize);
        if (!el)
          return false;
        const unsigned elType = (el[0] >> 1) & 63;
        if (elType == HEVC_NAL_EOS_NUT || elType == HEVC_NAL_EOB_NUT)
        {
          if (firstVcl)
            endsSequence = true;
          else
            beginsSequence = true;
        }
        else if (elType >= HEVC_NAL_VPS && elType <= HEVC_NAL_PPS)
          hasParameterSets = true;
        else if (!firstVcl)
        {
          if (elType == HEVC_NAL_AUD)
            lastAud = start;
          else if (elType == HEVC_NAL_SEI_PREFIX && !firstPrefixSei)
            firstPrefixSei = start;
          else if (elType < HEVC_NAL_VPS)
          {
            firstVcl = start;
            vclType = elType;
            firstSegment = nalSize > 4 && (el[2] & 0x80);
            hasIrapPps = ReadElIrapPps(el, nalSize - 2, irapPpsId);
          }
        }
      }
      else if (type < HEVC_NAL_VPS && !hasBlVcl)
      {
        hasBlVcl = true;
        blVclType = type;
        blFirstSegment = nalSize > 2 && (nal[2] & 0x80);
      }
      else if (type == HEVC_NAL_EOS_NUT || type == HEVC_NAL_EOB_NUT)
      {
        if (hasBlVcl)
          blEndsSequence = true;
        else
          blBeginsSequence = true;
      }
      start = next;
    }

    const bool blDropRasl = m_start_decode && hasBlVcl && IsHevcRasl(blVclType) &&
                            (m_blDropLeadingRasl || !m_blSeenPic || blBeginsSequence);
    const auto commitBl = [&]() {
      if (!m_start_decode)
        return;
      if (blFirstSegment && !blDropRasl)
      {
        if (IsHevcBla(blVclType))
          m_blDropLeadingRasl = true;
        else if (blVclType == HEVC_NAL_CRA_NUT)
          m_blDropLeadingRasl = !m_blSeenPic || blBeginsSequence;
        else if (blVclType <= HEVC_NAL_STSA_R || IsClosedIdr(blVclType))
          m_blDropLeadingRasl = false;
        m_blSeenPic = true;
        m_blSequenceStart = blEndsSequence;
      }
      else
        m_blSequenceStart = blBeginsSequence || blEndsSequence;
    };

    if (!hasEl)
    {
      if (allowEl)
        commitBl();
      else
        ResetElStartup();
      return true;
    }

    const bool dropRasl = m_elDropLeadingRasl && IsHevcRasl(vclType);
    const bool keepReadyEl = allowEl && !blDropRasl && m_elReady && !m_elNeedsReset &&
                             (firstVcl ? firstSegment && !dropRasl : !m_elDropLeadingRasl);
    const bool replayPending = keepReadyEl && firstVcl && m_elParameterSets.HasPending();
    const bool canStartEl = allowEl && !m_elReady && !m_elNeedsReset && m_start_decode &&
                            blFirstSegment && !blDropRasl && hasIrapPps;
    std::optional<ElParameterSets> sets;
    if (allowEl && (hasParameterSets || canStartEl || replayPending))
      sets.emplace(m_elParameterSets);

    // Parameter sets after the first slice can only configure a future picture.
    const auto storeSets = [&](const uint8_t* start, const uint8_t* stop, bool pending) {
      if (!sets || !hasParameterSets)
        return;
      for (; start < stop;)
      {
        const uint8_t* nal = start + (start[2] == 1 ? 3 : 4);
        const uint8_t* next = avc_find_startcode(nal, end);
        const uint8_t* el = GetWrappedEl(nal, next - nal);
        if (el && (el[0] >> 1) >= HEVC_NAL_VPS && (el[0] >> 1) <= HEVC_NAL_PPS)
          sets->Store(el, next - el, pending);
        start = next;
      }
    };
    storeSets(first, firstVcl ? firstVcl : end, replayPending || !keepReadyEl);

    const bool startEl = canStartEl && sets->Matches(irapPpsId);
    const bool keepEl = keepReadyEl || startEl;
    std::vector<uint8_t> configuration;
    if (startEl || replayPending)
      sets->EmitPending(configuration);
    if (firstVcl)
      storeSets(firstVcl, end, !keepEl);

    const uint8_t* configurationAt = firstVcl;
    if (firstPrefixSei && (!lastAud || lastAud < firstPrefixSei))
      configurationAt = firstPrefixSei;

    if (configuration.size() > static_cast<size_t>(INT_MAX - size))
      return false;

    if (!keepReadyEl || replayPending)
    {
      m_elOutput.assign(data, first);
      for (const uint8_t* start = first; start < end;)
      {
        const uint8_t* nal = start + (start[2] == 1 ? 3 : 4);
        const uint8_t* next = avc_find_startcode(nal, end);
        const unsigned type = (nal[0] >> 1) & 63;
        if (type != HEVC_NAL_UNSPEC63)
          m_elOutput.insert(m_elOutput.end(), start, next);
        else if (keepEl)
        {
          const unsigned elType = (nal[2] >> 1) & 63;
          if (start == configurationAt)
            m_elOutput.insert(m_elOutput.end(), configuration.begin(), configuration.end());
          const bool replaceSet = start < firstVcl && elType >= HEVC_NAL_VPS &&
                                  elType <= HEVC_NAL_PPS;
          if (!replaceSet &&
              (keepReadyEl || start >= firstVcl || elType == HEVC_NAL_AUD ||
               elType == HEVC_NAL_SEI_PREFIX))
            m_elOutput.insert(m_elOutput.end(), start, next);
        }
        start = next;
      }
      if (m_elOutput.size() > INT_MAX)
        return false;
    }

    if (!allowEl)
    {
      // Preserve this AU's filtered bytes until the caller consumes them.
      m_elSpsReady = m_elPpsReady = false;
      m_elParameterSets = {};
      m_elReady = m_elDropLeadingRasl = m_elSequenceStart = false;
      m_blSeenPic = m_blDropLeadingRasl = m_blSequenceStart = false;
    }
    else
    {
      commitBl();
      // The active EL DPB can depend on a picture blocked by BL. Only a paired
      // decoder reset can establish a new startup epoch for both layers.
      m_elNeedsReset |= m_elReady && blDropRasl && firstVcl && !dropRasl;
      if (sets)
        m_elParameterSets = std::move(*sets);
      if (keepEl && firstVcl)
      {
        if (IsHevcBla(vclType))
          m_elDropLeadingRasl = true;
        else if (vclType == HEVC_NAL_CRA_NUT)
          m_elDropLeadingRasl = startEl || beginsSequence;
        else if (vclType <= HEVC_NAL_STSA_R || IsClosedIdr(vclType))
          m_elDropLeadingRasl = false;
        m_elSequenceStart = endsSequence;
      }
      else
        m_elSequenceStart = beginsSequence || endsSequence;
      m_elReady = m_elReady || startEl;
    }
    m_useElOutput = !keepReadyEl || replayPending;
    return true;
  }
  catch (const std::bad_alloc&)
  {
    return false;
  }
}

CBitstreamConverter::CBitstreamConverter(CDVDStreamInfo& hints)
                        : m_hints(hints)
                        , m_dataCacheCore(CServiceBroker::GetDataCacheCore())
{
  m_convert_bitstream = false;
  m_convertBuffer = NULL;
  m_convertSize = 0;
  m_convertBufferCapacity = 0;
  m_inputBuffer = NULL;
  m_inputSize = 0;
  m_to_annexb = false;
  m_convert_3byteTo4byteNALSize = false;
  m_convert_bytestream = false;
  m_sps_pps_context.sps_pps_data = NULL;
  m_start_decode = false;
  m_annexbStartScanCount = 0;
  m_convert_dovi = DOVIMode::MODE_NONE;
  m_append_cmv40 = DOVICMv40Mode::CMV40_NONE;
  m_convert_Hdr10Plus = false;
  m_convert_HdrVivid = false;
  m_prefer_Hdr10Plus_conversion = false;
  m_dual_priority_Hdr10Plus = false;
  m_removeDovi = false;
  m_removeHdr10Plus = false;
  m_combine = false;
  m_first_frame = true;
  m_hdrStaticMetadataInfo = {};
  m_dataCacheCore.SetVideoSourceHdrType(m_hints.hdrType);
}

CBitstreamConverter::~CBitstreamConverter()
{
  Close();
}

void CBitstreamConverter::UpdateCMv40Auto2ThresholdPq()
{
  int64_t scaled =
      static_cast<int64_t>(m_cmv40_max_lum_nits) * (100LL + m_cmv40_auto2_threshold_pct) / 100;
  if (scaled < 0)
    scaled = 0;
  else if (scaled > std::numeric_limits<int>::max())
    scaled = std::numeric_limits<int>::max();
  m_cmv40_auto2_threshold_pq = nits_to_max_pq(static_cast<int>(scaled));
}

bool CBitstreamConverter::Open(bool to_annexb)
{
  m_to_annexb = to_annexb;
  m_codec = m_hints.codec;
  m_initial_hdrType = m_hints.hdrType;
  InitHdrStaticMetadataFromHints();
  uint8_t *in_extradata = m_hints.extradata.GetData();
  int in_extrasize = m_hints.extradata.GetSize();

  if (m_codec == AV_CODEC_ID_HEVC && in_extradata && in_extrasize > 0 &&
      (m_hints.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED ||
       m_hints.transferInferred))
  {
    if (const auto vuiTransfer = hevc_extract_sps_vui_transfer(
            in_extradata, static_cast<size_t>(in_extrasize)))
    {
      if (*vuiTransfer == AVCOL_TRC_SMPTE2084 &&
          m_initial_hdrType != StreamHdrType::HDR_TYPE_HLG)
      {
        m_hints.colorTransferCharacteristic = AVCOL_TRC_SMPTE2084;
        m_hints.transferInferred = false;
        m_dataCacheCore.SetVideoColorTransferCharacteristic(AVCOL_TRC_SMPTE2084);
      }
      else if (*vuiTransfer == AVCOL_TRC_ARIB_STD_B67 &&
               m_initial_hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION &&
               m_initial_hdrType != StreamHdrType::HDR_TYPE_HDR10PLUS)
      {
        m_hints.colorTransferCharacteristic = AVCOL_TRC_ARIB_STD_B67;
        m_hints.transferInferred = false;
        m_dataCacheCore.SetVideoColorTransferCharacteristic(AVCOL_TRC_ARIB_STD_B67);
      }
    }
  }

  switch (m_codec)
  {
    case AV_CODEC_ID_H264:
      if (in_extrasize < 7 || in_extradata == NULL)
      {
        CLog::Log(LOGERROR, "CBitstreamConverter::Open avcC data too small or missing");
        return false;
      }
      // valid avcC data (bitstream) always starts with the value 1 (version)
      if (m_to_annexb)
      {
        if (in_extradata[0] == 1)
        {
          CLog::Log(LOGINFO, "CBitstreamConverter::Open bitstream to annexb init");
          m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
          m_convert_bitstream =
              BitstreamConvertInitAVC(m_extraData.GetData(), m_extraData.GetSize());
          return true;
        }
        else
          CLog::Log(LOGINFO, "CBitstreamConverter::Open Invalid avcC");
      }
      else
      {
        // valid avcC atom data always starts with the value 1 (version)
        if (in_extradata[0] != 1)
        {
          if ((in_extradata[0] == 0 && in_extradata[1] == 0 && in_extradata[2] == 0 &&
               in_extradata[3] == 1) ||
              (in_extradata[0] == 0 && in_extradata[1] == 0 && in_extradata[2] == 1))
          {
            CLog::Log(LOGINFO, "CBitstreamConverter::Open annexb to bitstream init");
            // video content is from x264 or from bytestream h264 (AnnexB format)
            // NAL reformatting to bitstream format needed
            AVIOContext* pb;
            if (avio_open_dyn_buf(&pb) < 0)
              return false;
            m_convert_bytestream = true;
            // create a valid avcC atom data from ffmpeg's extradata
            isom_write_avcc(pb, in_extradata, in_extrasize);
            // unhook from ffmpeg's extradata
            in_extradata = NULL;
            // extract the avcC atom data into extradata then write it into avcCData for VDADecoder
            in_extrasize = avio_close_dyn_buf(pb, &in_extradata);
            // make a copy of extradata contents
            m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
            // done with the converted extradata, we MUST free using av_free
            av_free(in_extradata);
            return true;
          }
          else
          {
            CLog::Log(LOGINFO, "CBitstreamConverter::Open invalid avcC atom data");
            return false;
          }
        }
        else
        {
          if (in_extradata[4] == 0xFE)
          {
            CLog::Log(LOGINFO,
                      "CBitstreamConverter::Open annexb to bitstream init 3 byte to 4 byte nal");
            // video content is from so silly encoder that think 3 byte NAL sizes
            // are valid, setup to convert 3 byte NAL sizes to 4 byte.
            in_extradata[4] = 0xFF;
            m_convert_3byteTo4byteNALSize = true;

            m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
            return true;
          }
        }
        // valid avcC atom
        m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
        return true;
      }
      return false;
      break;
    case AV_CODEC_ID_HEVC:
      if (m_to_annexb && (m_dropShortHevcSei || UseElStartupGate()) &&
          IsAnnexbExtraData(in_extradata, in_extrasize))
      {
        if (m_dropShortHevcSei && RewriteAnnexbHevcSei(in_extradata, in_extrasize, false))
        {
          in_extradata = m_annexbSeiBuffer.data();
          in_extrasize = static_cast<int>(m_annexbSeiBuffer.size());
        }
        m_extraData = in_extrasize > 0 ? FFmpegExtraData(in_extradata, in_extrasize)
                                     : FFmpegExtraData{};
        return true;
      }
      if (in_extrasize < 23 || in_extradata == NULL)
      {
        m_invalidHevcConfig = UseElStartupGate();
        CLog::Log(LOGERROR, "CBitstreamConverter::Open hvcC data too small or missing");
        return false;
      }
      // valid hvcC data (bitstream) always starts with the value 1 (version)
      if (m_to_annexb)
      {
        /** @todo from Amlogic
        * It seems the extradata is encoded as hvcC format.
        * Temporarily, we support configurationVersion==0 until 14496-15 3rd
        * is finalized. When finalized, configurationVersion will be 1 and we
        * can recognize hvcC by checking if extradata[0]==1 or not.
        */

        if (in_extradata[0] || in_extradata[1] || in_extradata[2] > 1)
        {
          CLog::Log(LOGINFO, "CBitstreamConverter::Open bitstream to annexb init");
          m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
          m_convert_bitstream =
              BitstreamConvertInitHEVC(m_extraData.GetData(), m_extraData.GetSize());
          m_invalidHevcConfig = UseElStartupGate() && !m_convert_bitstream;
          if (m_invalidHevcConfig)
            return false;
          return true;
        }
        else
        {
          m_invalidHevcConfig = UseElStartupGate();
          logM(LOGDEBUG, "Invalid hvcC");
        }
      }
      else
      {
        // valid hvcC atom data always starts with the value 1 (version)
        if (in_extradata[0] != 1)
        {
          if ((in_extradata[0] == 0 && in_extradata[1] == 0 && in_extradata[2] == 0 &&
               in_extradata[3] == 1) ||
              (in_extradata[0] == 0 && in_extradata[1] == 0 && in_extradata[2] == 1))
          {
            CLog::Log(LOGINFO, "CBitstreamConverter::Open annexb to bitstream init");
            //! @todo convert annexb to bitstream format
            return false;
          }
          else
          {
            CLog::Log(LOGINFO, "CBitstreamConverter::Open invalid hvcC atom data");
            return false;
          }
        }
        else
        {
          if ((in_extradata[4] & 0x3) == 2)
          {
            CLog::Log(LOGINFO,
                      "CBitstreamConverter::Open annexb to bitstream init 3 byte to 4 byte nal");
            // video content is from so silly encoder that think 3 byte NAL sizes
            // are valid, setup to convert 3 byte NAL sizes to 4 byte.
            in_extradata[4] |= 0x03;
            m_convert_3byteTo4byteNALSize = true;
          }
        }
        // valid hvcC atom
        m_extraData = FFmpegExtraData(in_extradata, in_extrasize);
        return true;
      }
      return false;
      break;
    default:
      return false;
      break;
  }
  return false;
}

void CBitstreamConverter::Close()
{
  if (m_sps_pps_context.sps_pps_data)
    av_free(m_sps_pps_context.sps_pps_data), m_sps_pps_context.sps_pps_data = NULL;

  if (m_convertBuffer)
    av_free(m_convertBuffer), m_convertBuffer = NULL;
  m_convertSize = 0;
  m_convertBufferCapacity = 0;

  m_extraData = {};
  InvalidateDoViCache();

  m_inputSize = 0;
  m_inputBuffer = NULL;

  m_convert_bitstream = false;
  m_convert_bytestream = false;
  m_convert_3byteTo4byteNALSize = false;
  m_combine = false;
  m_lastHdr10PlusMetaValid = false;
  m_lastVividStatsValid = false;
  m_seenHdrVivid = false;
  m_seenHlgAtc = false;
  m_nativeHdr10PlusActive = false;
  m_doviSourceMaxPq = 0;
  m_doviSourceProfile = 0;
  m_first_frame = true;
  m_hdrStaticMetadataInfo = {};
  m_annexbHdrStaticDone = false;
  m_annexbSeenMdcvSei = false;
  m_annexbSeenCllSei = false;
  m_annexbHdrStaticScanCount = 0;
  m_outputFailed = m_invalidHevcConfig = false;
  ResetStartDecode();
  std::vector<uint8_t>().swap(m_elOutput);
}

bool CBitstreamConverter::Convert(uint8_t* pData, int iSize, double pts)
{
  m_inputSize = 0;
  m_convertSize = 0;
  m_inputBuffer = NULL;
  m_combine = false;
  m_useElOutput = m_outputFailed = false;

  if (!pData || iSize <= 0 || m_invalidHevcConfig)
    return false;

  DecodeStartTransaction startup(m_start_decode, m_convert_dovi);

  if (pData)
  {
    if (m_codec == AV_CODEC_ID_H264 || m_codec == AV_CODEC_ID_HEVC)
    {
      if (m_to_annexb)
      {
        int demuxer_bytes = iSize;
        uint8_t* demuxer_content = pData;

        if (m_convert_bitstream)
        {
          // convert demuxer packet from bitstream to bytestream (AnnexB)
          if (!BitstreamConvert(demuxer_content, demuxer_bytes, &m_convertBuffer,
                                &m_convertSize, pts))
          {
            m_convertSize = 0;
            return false;
          }
          startup.Commit();
          return GetConvertSize() > 0;
        }
        else
        {
          if (UseElStartupGate() && avc_find_startcode(pData, pData + iSize) == pData + iSize)
            return false;
          m_inputSize = iSize;
          m_inputBuffer = pData;
          const bool stripHdr10Plus = m_removeHdr10Plus &&
                                      (m_initial_hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
                                       m_initial_hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS);
          if (m_codec == AV_CODEC_ID_HEVC && (m_dropShortHevcSei || stripHdr10Plus) &&
              RewriteAnnexbHevcSei(pData, iSize, stripHdr10Plus))
          {
            m_inputSize = static_cast<int>(m_annexbSeiBuffer.size());
            m_inputBuffer = m_inputSize > 0 ? m_annexbSeiBuffer.data() : nullptr;
            if (m_inputSize == 0)
              return false;
          }
          ScanAnnexbHdrStaticMetadata(m_inputBuffer, m_inputSize);
#ifdef HAVE_LIBDOVI
          ScanAnnexbDoviSourceMetadata(m_inputBuffer, m_inputSize);
#endif
          if (!m_start_decode)
          {
            constexpr unsigned int START_DECODE_SCAN_FRAME_LIMIT = 120;
            const uint8_t* buf = m_inputBuffer;
            const uint8_t* buf_end = m_inputBuffer + m_inputSize;
            uint32_t state = -1;
            while (!m_start_decode)
            {
              buf = find_start_code(buf, buf_end, &state);
              if (buf >= buf_end)
                break;
              const uint8_t unit_type =
                  (m_codec == AV_CODEC_ID_HEVC) ? ((state >> 1) & 0x3f) : (state & 0x1f);
              const uint8_t* nal = buf - 1;
              const uint8_t* next = find_start_code(buf, buf_end, &state);
              const uint8_t* nal_end = (next < buf_end) ? next - 4 : buf_end;
              if (IsDecodeStartPoint(unit_type, nal, nal_end))
                m_start_decode = true;
              buf = nal_end;
            }
            if (!m_start_decode && ++m_annexbStartScanCount >= START_DECODE_SCAN_FRAME_LIMIT)
              m_start_decode = true;
          }
          if (UseElStartupGate() &&
              !FilterElStartup(m_inputBuffer, m_inputSize,
                               !ShouldRemoveDovi() && m_convert_dovi == DOVIMode::MODE_NONE))
          {
            m_inputSize = 0;
            return false;
          }
          startup.Commit();
          return GetConvertSize() > 0;
        }
      }
      else
      {
        m_inputSize = iSize;
        m_inputBuffer = pData;

        if (m_convert_bytestream)
        {
          if (m_convertBuffer)
          {
            av_free(m_convertBuffer);
            m_convertBuffer = NULL;
          }
          m_convertSize = 0;
          m_convertBufferCapacity = 0;

          // convert demuxer packet from bytestream (AnnexB) to bitstream
          AVIOContext* pb;

          if (avio_open_dyn_buf(&pb) < 0)
          {
            return false;
          }
          m_convertSize = avc_parse_nal_units(pb, pData, iSize);
          m_convertSize = avio_close_dyn_buf(pb, &m_convertBuffer);
          m_convertBufferCapacity = m_convertBuffer ? static_cast<uint32_t>(m_convertSize) : 0;
        }
        else if (m_convert_3byteTo4byteNALSize)
        {
          if (m_convertBuffer)
          {
            av_free(m_convertBuffer);
            m_convertBuffer = NULL;
          }
          m_convertSize = 0;
          m_convertBufferCapacity = 0;

          // convert demuxer packet from 3 byte NAL sizes to 4 byte
          AVIOContext* pb;
          if (avio_open_dyn_buf(&pb) < 0)
            return false;

          uint32_t nal_size;
          uint8_t* end = pData + iSize;
          uint8_t* nal_start = pData;
          while (end - nal_start >= 3)
          {
            nal_size = AV_RB24(nal_start);
            nal_start += 3;
            nal_size = std::min<uint32_t>(nal_size, end - nal_start);
            avio_wb32(pb, nal_size);
            avio_write(pb, nal_start, nal_size);
            nal_start += nal_size;
          }

          m_convertSize = avio_close_dyn_buf(pb, &m_convertBuffer);
          m_convertBufferCapacity = m_convertBuffer ? static_cast<uint32_t>(m_convertSize) : 0;
        }
        return true;
      }
    }
  }

  return false;
}

static bool AnnexbToLenPrefixed(const uint8_t* data,
                               int size,
                               std::vector<uint8_t>& out,
                               uint32_t& written)
{
  written = 0;
  const uint8_t* const end = data + size;
  for (const uint8_t* start = avc_find_startcode(data, end); start < end;)
  {
    const uint8_t* nal = start + (start[2] == 1 ? 3 : 4);
    const uint8_t* next = avc_find_startcode(nal, end);
    const uint32_t nalSize = next - nal;
    if (!ValidHevcNalHeader(nal, nalSize) || nalSize + 4 > INT_MAX - written)
      return false;
    const uint8_t length[] = {static_cast<uint8_t>(nalSize >> 24),
                              static_cast<uint8_t>(nalSize >> 16),
                              static_cast<uint8_t>(nalSize >> 8),
                              static_cast<uint8_t>(nalSize)};
    out.insert(out.end(), std::begin(length), std::end(length));
    out.insert(out.end(), nal, next);
    written += 4 + nalSize;
    start = next;
  }
  return written != 0;
}

bool CBitstreamConverter::Convert(uint8_t *pData_bl, int iSize_bl, uint8_t *pData_el, int iSize_el, double pts)
{
  m_inputSize = 0;
  m_convertSize = 0;
  m_inputBuffer = NULL;
  m_useElOutput = m_outputFailed = false;
  if (!pData_bl || iSize_bl <= 0 || !pData_el || iSize_el <= 0 || m_invalidHevcConfig)
    return false;
  DecodeStartTransaction startup(m_start_decode, m_convert_dovi);
  const bool useElGate = UseElStartupGate();

  try
  {
    uint32_t offset = 0;
    uint8_t *buf=NULL, *end, *start;

    uint32_t bl_frame_nal_buf_size = iSize_bl;
    uint32_t el_frame_nal_buf_size = iSize_el;
    uint32_t lenSize = 4;
    if (!m_convert_bitstream)
    {
      m_dtdlBuffer.clear();
      if (!AnnexbToLenPrefixed(pData_bl, iSize_bl, m_dtdlBuffer, bl_frame_nal_buf_size) ||
          !AnnexbToLenPrefixed(pData_el, iSize_el, m_dtdlBuffer, el_frame_nal_buf_size))
        return false;
      buf = m_dtdlBuffer.data();
    }
    else
    {
      buf = pData_bl;
      lenSize = m_sps_pps_context.length_size;
      if (lenSize == 0 || lenSize > 4)
        lenSize = 4;
    }

    Hdr10PlusMetadata hdr10plus_meta;
    bool convert_hdr10plus_meta = false;
    bool convert_vivid_meta = false;
    HdrVividStats vivid_stats{};
    bool au_has_rpu = false;
    const bool dropShortHevcSei = m_codec == AV_CODEC_ID_HEVC && m_dropShortHevcSei;

    TinyBlPicture blPicture;
    const bool padTinyBl = m_hints.dovi.dv_profile == 7 &&
                           m_hints.dovi_el_type == DOVIELType::TYPE_FEL;
    // process bl frame data
    start = buf;
    end = buf + bl_frame_nal_buf_size;
    bool au_has_inband_sps = false;
    bool hasBlNal = false;
    while (buf < end)
    {
      uint32_t size;
      const uint8_t* nal = buf;
      if (!ReadLengthPrefixedNal(nal, end, lenSize, 2, size) || !ValidHevcNalHeader(nal, size))
        return false;
      buf += lenSize;
      const uint8_t nal_type = (buf[0] >> 1) & 0x3f;
      if (dropShortHevcSei && IsShortHevcSei(nal_type, buf, size))
      {
        buf += size;
        continue;
      }
      hasBlNal = true;

      switch (nal_type) {

        case HEVC_NAL_SEI_PREFIX:
          ProcessSeiPrefixWrap(buf, size, &m_convertBuffer, offset, hdr10plus_meta, convert_hdr10plus_meta, vivid_stats, convert_vivid_meta);
          break;

        default:
          if (nal_type == HEVC_NAL_SPS)
            au_has_inband_sps = true;

          if (!m_start_decode && (IsIDR(nal_type) || IsHevcIrap(nal_type)))
          {
            m_start_decode = true;
            logComponentM(LOGDEBUG, LOGVIDEO, "BSC dual-layer decode-start on HEVC nal_type={}", nal_type);
          }
          else if (!m_start_decode && m_first_frame && IsSlice(nal_type))
          {
            if (au_has_inband_sps || m_hints.stills)
            {
              m_start_decode = true;
              logComponentM(LOGDEBUG, LOGVIDEO,
                            "BSC dual-layer decode-start on HEVC first-frame AU (nal_type={} inband_sps={} "
                            "stills={})",
                            nal_type, au_has_inband_sps, m_hints.stills);
            }
            else
            {
              m_gateFirstReject = std::chrono::steady_clock::now();
              logComponentM(LOGDEBUG, LOGVIDEO,
                            "BSC dual-layer first BL slice nal_type={} not a decode-start (inband_sps=0 stills=0)",
                            nal_type);
            }
          }
          else if (!m_start_decode && IsSlice(nal_type))
          {
            const auto now = std::chrono::steady_clock::now();
            if (m_gateFirstReject.time_since_epoch().count() == 0)
              m_gateFirstReject = now;
            else if (now - m_gateFirstReject >= std::chrono::milliseconds(3000))
            {
              m_start_decode = true;
              logComponentM(LOGDEBUG, LOGVIDEO,
                            "BSC dual-layer decode-start recovery on HEVC nal_type={} after {}ms without an IRAP",
                            nal_type,
                            std::chrono::duration_cast<std::chrono::milliseconds>(now - m_gateFirstReject)
                                .count());
            }
          }
          BitstreamAllocAndCopy(&m_convertBuffer, &offset, buf, size, nal_type);

          break;
      }

      if (padTinyBl)
        blPicture.AddNal(nal_type, size, offset);

      // Make sure bl_present_flag is set.
      m_hints.dovi.bl_present_flag = true;

      buf += size;
    }

    InsertHEVCFillerNAL(&m_convertBuffer, offset, blPicture.lastVclEnd, blPicture.FillerSize());

    if (m_convert_bitstream)
      buf = pData_el;
    else
      buf = start + bl_frame_nal_buf_size;

    // process el frame data
    end = buf + el_frame_nal_buf_size;
    bool hasElNal = false;
    while (buf < end)
    {
      uint32_t size;
      const uint8_t* nal = buf;
      if (!ReadLengthPrefixedNal(nal, end, lenSize, 2, size) || !ValidHevcNalHeader(nal, size))
        return false;
      buf += lenSize;
      const uint8_t nal_type = (buf[0] >> 1) & 0x3f;
      if (dropShortHevcSei && IsShortHevcSei(nal_type, buf, size))
      {
        buf += size;
        continue;
      }
      hasElNal = true;

      const bool elAllowed = !ShouldRemoveDovi() && !convert_hdr10plus_meta &&
                             m_convert_dovi == DOVIMode::MODE_NONE;
      if (useElGate && elAllowed && m_convert_bitstream &&
          avc_find_startcode(buf, buf + size) != buf + size)
        return false;
      // Annex-B DT-DL seeks can start with EL AUD/SEI/predictive slices before
      // its parameter sets.  Let configuration reach the slave first; starting
      // it on those prefix NALs can make its recovery search skip shared BL data.
      const bool elWasReady = m_elSpsReady && m_elPpsReady;
      if (!useElGate && nal_type == HEVC_NAL_SPS) m_elSpsReady = true;
      if (!useElGate && nal_type == HEVC_NAL_PPS) m_elPpsReady = true;
      const bool elReady = m_elSpsReady && m_elPpsReady;
      if (!elWasReady && elReady)
        logComponentM(LOGDEBUG, LOGVIDEO, "BSC EL parameter sets ready: enabling native EL NALs");

      switch (nal_type) {

        case HEVC_NAL_UNSPEC62: // DoVi RPU
          if (!ShouldRemoveDovi() && !convert_hdr10plus_meta)
          {
            ProcessDoViRpuWrap(buf, size, &m_convertBuffer, offset, pts);
            au_has_rpu = true;
            convert_vivid_meta = false;
          }
          break;

        default: // Package other data into HEVC_NAL_UNSPEC63 DoVi EL
          if (elAllowed &&
              (useElGate || elReady || m_hints.stills ||
               (nal_type >= HEVC_NAL_VPS && nal_type <= HEVC_NAL_PPS)))
            BitstreamAllocAndCopy(&m_convertBuffer, &offset, buf, size, HEVC_NAL_UNSPEC63);
          break;
      }

      // Make sure el_present_flag is set.
      m_hints.dovi.el_present_flag = true;

      buf += size;
    }

    if (!hasBlNal && !hasElNal)
      return false;

    constexpr unsigned int START_DECODE_SCAN_FRAME_LIMIT = 120;
    if (hasBlNal && !m_start_decode && ++m_annexbStartScanCount >= START_DECODE_SCAN_FRAME_LIMIT)
      m_start_decode = true;

    const bool preserveNativeHdr10Plus =
        m_nativeHdr10PlusActive || m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS;

    // If converting hdr10plus - add the DoVi RPU as the last NALU in the access unit.
    if (convert_hdr10plus_meta)
    {
      AddDoViRpuNaluWrap(hdr10plus_meta, &m_convertBuffer, offset, pts);
      m_lastHdr10PlusMeta = hdr10plus_meta;
      m_lastHdr10PlusMetaValid = true;
    }
    else if (m_lastHdr10PlusMetaValid && !au_has_rpu)
      AddDoViRpuNaluWrap(m_lastHdr10PlusMeta, &m_convertBuffer, offset, pts);
    else if (convert_vivid_meta && IsPqHdrBaseLayer() && !preserveNativeHdr10Plus)
    {
      AddDoViRpuNaluFromVividWrap(vivid_stats, &m_convertBuffer, offset, pts);
      m_lastVividStats = vivid_stats;
      m_lastVividStatsValid = true;
      m_seenHdrVivid = true;
    }
    else if (m_convert_HdrVivid && !au_has_rpu && IsPqHdrBaseLayer() &&
             !preserveNativeHdr10Plus &&
             (m_lastVividStatsValid || m_seenHdrVivid ||
              m_initial_hdrType == StreamHdrType::HDR_TYPE_HDR_VIVID))
    {
      const HdrVividStats stats = m_lastVividStatsValid
                                      ? m_lastVividStats
                                      : create_neutral_vivid_stats(m_hdrStaticMetadataInfo);
      AddDoViRpuNaluFromVividWrap(stats, &m_convertBuffer, offset, pts);
    }

    if (m_outputFailed)
      return false;
    if (useElGate)
    {
      const bool allowEl = !ShouldRemoveDovi() && !convert_hdr10plus_meta &&
                           m_convert_dovi == DOVIMode::MODE_NONE;
      if (!allowEl)
        ResetElStartup();
      else if (!FilterElStartup(m_convertBuffer, static_cast<int>(offset), true))
        return false;
    }

    m_convertSize = offset;
    m_combine = true;
  }
  catch (const std::bad_alloc&)
  {
    return false;
  }

  m_first_frame = false;
  startup.Commit();
  return GetConvertSize() > 0;
}

uint8_t *CBitstreamConverter::GetConvertBuffer() const
{
  if (m_useElOutput)
    return const_cast<uint8_t*>(m_elOutput.data());
  if ((m_convert_bitstream || m_convert_bytestream || m_convert_3byteTo4byteNALSize || m_combine) &&
      m_convertBuffer != NULL)
    return m_convertBuffer;
  else
    return m_inputBuffer;
}

int CBitstreamConverter::GetConvertSize() const
{
  if (m_useElOutput)
    return static_cast<int>(m_elOutput.size());
  if ((m_convert_bitstream || m_convert_bytestream || m_convert_3byteTo4byteNALSize || m_combine) &&
      m_convertBuffer != NULL)
    return m_convertSize;
  else
    return m_inputSize;
}

uint8_t* CBitstreamConverter::GetExtraData()
{
  if (m_convert_bitstream)
    return m_sps_pps_context.sps_pps_data;
  else
    return m_extraData.GetData();
}
const uint8_t* CBitstreamConverter::GetExtraData() const
{
  if (m_convert_bitstream)
    return m_sps_pps_context.sps_pps_data;
  else
    return m_extraData.GetData();
}
int CBitstreamConverter::GetExtraSize() const
{
  if (m_convert_bitstream)
    return m_sps_pps_context.size;
  else
    return m_extraData.GetSize();
}

void CBitstreamConverter::ResetStartDecode()
{
  m_start_decode = false;
  m_elNeedsReset = false;
  ResetElStartup();
  m_annexbStartScanCount = 0;
  m_gateFirstReject = {};
  m_lastVividStatsValid = false;
}

bool CBitstreamConverter::CanStartDecode() const
{
  return m_start_decode;
}

bool CBitstreamConverter::ShouldRemoveDovi() const
{
  return m_removeDovi && m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS;
}

bool CBitstreamConverter::BitstreamConvertInitAVC(void* in_extradata, int in_extrasize)
{
  // based on h264_mp4toannexb_bsf.c (ffmpeg)
  // which is Copyright (c) 2007 Benoit Fouet <benoit.fouet@free.fr>
  // and Licensed GPL 2.1 or greater

  m_sps_pps_size = 0;
  m_sps_pps_context.sps_pps_data = NULL;

  // nothing to filter
  if (!in_extradata || in_extrasize < 6)
    return false;

  uint16_t unit_size;
  uint32_t total_size = 0;
  uint8_t *out = NULL, unit_nb, sps_done = 0, sps_seen = 0, pps_seen = 0;
  uint8_t mvc_done = 0;
  const uint8_t* extradata = (uint8_t*)in_extradata + 4;
  const uint8_t* ext_end = (uint8_t*)in_extradata + in_extrasize;
  static const uint8_t nalu_header[4] = {0, 0, 0, 1};

  // retrieve length coded size
  m_sps_pps_context.length_size = (*extradata++ & 0x3) + 1;

  // retrieve sps and pps unit(s)
  unit_nb = *extradata++ & 0x1f; // number of sps unit(s)
  if (!unit_nb)
  {
    goto pps;
  }
  else
  {
    sps_seen = 1;
  }

  while (unit_nb--)
  {
    void* tmp;

    if (ext_end - extradata < 2)
    {
      av_free(out);
      return false;
    }
    unit_size = extradata[0] << 8 | extradata[1];
    total_size += unit_size + 4;

    if (total_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
        unit_size > ext_end - extradata - 2)
    {
      av_free(out);
      return false;
    }
    tmp = av_realloc(out, total_size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!tmp)
    {
      av_free(out);
      return false;
    }
    out = (uint8_t*)tmp;
    memcpy(out + total_size - unit_size - 4, nalu_header, 4);
    memcpy(out + total_size - unit_size, extradata + 2, unit_size);
    extradata += 2 + unit_size;

  pps:
    if (!unit_nb && !sps_done++)
    {
      if (extradata >= ext_end)
      {
        av_free(out);
        return false;
      }
      unit_nb = *extradata++; // number of pps unit(s)
      if (unit_nb)
        pps_seen = 1;
    }

    if (!unit_nb && !mvc_done++)
    {
      if (ext_end - extradata >= 18 && memcmp(extradata + 8, "mvcC", 4) == 0)
      {
        // start over; take SPS and PPS from the mvcC atom
        extradata += 12 + 5; // skip over mvcC atom header
        unit_nb = *extradata++ & 0x1f;  // number of sps unit(s)
        sps_done = 0;
        pps_seen = 0;
      }
    }
  }

  if (out)
    memset(out + total_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

  if (!sps_seen)
    CLog::Log(LOGDEBUG, "SPS NALU missing or invalid. The resulting stream may not play");
  if (!pps_seen)
    CLog::Log(LOGDEBUG, "PPS NALU missing or invalid. The resulting stream may not play");

  m_sps_pps_context.sps_pps_data = out;
  m_sps_pps_context.size = total_size;
  m_sps_pps_context.first_idr = 1;
  m_sps_pps_context.idr_sps_pps_seen = 0;

  return true;
}

bool CBitstreamConverter::BitstreamConvertInitHEVC(void* in_extradata, int in_extrasize)
{
  m_sps_pps_size = 0;
  m_sps_pps_context.sps_pps_data = NULL;

  // nothing to filter
  if (!in_extradata || in_extrasize < 23)
    return false;

  uint16_t unit_nb, unit_size;
  uint32_t total_size = 0;
  uint8_t *out = NULL, array_nb, nal_type, sps_seen = 0, pps_seen = 0;
  const uint8_t* extradata = (uint8_t*)in_extradata + 21;
  const uint8_t* ext_end = (uint8_t*)in_extradata + in_extrasize;
  static const uint8_t nalu_header[4] = {0, 0, 0, 1};

  // retrieve length coded size
  m_sps_pps_context.length_size = (*extradata++ & 0x3) + 1;

  array_nb = *extradata++;
  while (array_nb--)
  {
    if (ext_end - extradata < 3)
    {
      av_free(out);
      return false;
    }
    nal_type = *extradata++ & 0x3f;
    unit_nb = extradata[0] << 8 | extradata[1];
    extradata += 2;

    if (nal_type == HEVC_NAL_SPS && unit_nb)
    {
      sps_seen = 1;
    }
    else if (nal_type == HEVC_NAL_PPS && unit_nb)
    {
      pps_seen = 1;
    }
    while (unit_nb--)
    {
      void* tmp;

      if (ext_end - extradata < 2)
      {
        av_free(out);
        return false;
      }
      unit_size = extradata[0] << 8 | extradata[1];
      extradata += 2;
      if (unit_size > ext_end - extradata)
      {
        av_free(out);
        return false;
      }
      if (nal_type != HEVC_NAL_SPS && nal_type != HEVC_NAL_PPS && nal_type != HEVC_NAL_VPS)
      {
        extradata += unit_size;
        continue;
      }
      total_size += unit_size + 4;

      if (total_size > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
      {
        av_free(out);
        return false;
      }
      tmp = av_realloc(out, total_size + AV_INPUT_BUFFER_PADDING_SIZE);
      if (!tmp)
      {
        av_free(out);
        return false;
      }
      out = (uint8_t*)tmp;
      memcpy(out + total_size - unit_size - 4, nalu_header, 4);
      memcpy(out + total_size - unit_size, extradata, unit_size);
      extradata += unit_size;
    }
  }

  if (out)
    memset(out + total_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

  if (!sps_seen)
    CLog::Log(LOGDEBUG, "SPS NALU missing or invalid. The resulting stream may not play");
  if (!pps_seen)
    CLog::Log(LOGDEBUG, "PPS NALU missing or invalid. The resulting stream may not play");

  m_sps_pps_context.sps_pps_data = out;
  m_sps_pps_context.size = total_size;
  m_sps_pps_context.first_idr = 1;
  m_sps_pps_context.idr_sps_pps_seen = 0;

  return true;
}

bool CBitstreamConverter::IsDecodeStartPoint(uint8_t unit_type, const uint8_t* nal,
                                             const uint8_t* nal_end)
{
  if (IsIDR(unit_type) || IsHevcIrap(unit_type))
    return true;

  const uint8_t nal_sps = (m_codec == AV_CODEC_ID_HEVC)
                              ? static_cast<uint8_t>(HEVC_NAL_SPS)
                              : static_cast<uint8_t>(AVC_NAL_SPS);

  if (m_hints.dovi.dv_profile != 0)
    return unit_type == nal_sps && m_first_frame;

  if (unit_type == nal_sps)
    return true;

  if (m_codec == AV_CODEC_ID_H264 && unit_type == AVC_NAL_SEI &&
      has_sei_recovery_point(nal, nal_end))
    return true;

  return false;
}

bool CBitstreamConverter::IsIDR(uint8_t unit_type)
{
  switch (m_codec)
  {
    case AV_CODEC_ID_H264:
      return unit_type == AVC_NAL_IDR_SLICE;
    case AV_CODEC_ID_HEVC:
      return unit_type == HEVC_NAL_IDR_W_RADL || unit_type == HEVC_NAL_IDR_N_LP ||
             unit_type == HEVC_NAL_CRA_NUT;
    default:
      return false;
  }
}

bool CBitstreamConverter::IsHevcIrap(uint8_t unit_type)
{
  return m_codec == AV_CODEC_ID_HEVC && unit_type >= HEVC_NAL_BLA_W_LP &&
         unit_type <= HEVC_NAL_CRA_NUT;
}

bool CBitstreamConverter::IsSlice(uint8_t unit_type)
{
  switch (m_codec)
  {
    case AV_CODEC_ID_H264:
      return unit_type == AVC_NAL_SLICE;
    case AV_CODEC_ID_HEVC:
      return unit_type == HEVC_NAL_TRAIL_R || unit_type == HEVC_NAL_TRAIL_N ||
             unit_type == HEVC_NAL_TSA_N || unit_type == HEVC_NAL_TSA_R ||
             unit_type == HEVC_NAL_STSA_N || unit_type == HEVC_NAL_STSA_R ||
             unit_type == HEVC_NAL_BLA_W_LP || unit_type == HEVC_NAL_BLA_W_RADL ||
             unit_type == HEVC_NAL_BLA_N_LP || unit_type == HEVC_NAL_CRA_NUT ||
             unit_type == HEVC_NAL_RADL_N || unit_type == HEVC_NAL_RADL_R ||
             unit_type == HEVC_NAL_RASL_N || unit_type == HEVC_NAL_RASL_R;
    default:
      return false;
  }
}

void CBitstreamConverter::ApplyMasteringDisplayColourVolume(const MasteringDisplayColourVolume& metadata, bool& update) {

  const std::string primaries = MasteringDisplayColourVolumeText(metadata);

  if ((m_hdrStaticMetadataInfo.max_lum != metadata.maxLuminance) ||
      (m_hdrStaticMetadataInfo.min_lum != metadata.minLuminance) ||
      (m_hdrStaticMetadataInfo.colour_primaries != primaries) ||
      !m_hdrStaticMetadataInfo.has_mdcv_metadata)
  {
    m_hdrStaticMetadataInfo.has_mdcv_metadata = true;
    m_hdrStaticMetadataInfo.max_lum = metadata.maxLuminance;
    m_hdrStaticMetadataInfo.min_lum = metadata.minLuminance;
    m_hdrStaticMetadataInfo.colour_primaries = primaries;
    update = true;

    logM(LOGDEBUG, "[{}] [{}] [{}]", m_hdrStaticMetadataInfo.max_lum,
         m_hdrStaticMetadataInfo.min_lum, m_hdrStaticMetadataInfo.colour_primaries);
  }
}

void CBitstreamConverter::ApplyContentLightLevel(const ContentLightLevel& metadata, bool& update) {

  const uint16_t maxCll =
      (metadata.maxContentLightLevel > 0) ? metadata.maxContentLightLevel
                                          : m_hdrStaticMetadataInfo.max_cll;
  const uint16_t maxFall =
      (metadata.maxFrameAverageLightLevel > 0) ? metadata.maxFrameAverageLightLevel
                                               : m_hdrStaticMetadataInfo.max_fall;

  if ((m_hdrStaticMetadataInfo.max_cll != maxCll) ||
      (m_hdrStaticMetadataInfo.max_fall != maxFall) ||
      (!m_hdrStaticMetadataInfo.has_cll_metadata && (maxCll > 0 || maxFall > 0)))
  {
    m_hdrStaticMetadataInfo.has_cll_metadata = true;
    m_hdrStaticMetadataInfo.max_cll = maxCll;
    m_hdrStaticMetadataInfo.max_fall = maxFall;
    update = true;

    logM(LOGDEBUG, "[{}] [{}]", m_hdrStaticMetadataInfo.max_cll, m_hdrStaticMetadataInfo.max_fall);
  }
}

void CBitstreamConverter::ApplyAlternativeTransferCharacteristics(uint8_t transfer)
{
  if (transfer != AVCOL_TRC_ARIB_STD_B67)
    return;

  if (m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION ||
      m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS)
    return;

  m_seenHlgAtc = true;
  m_hints.colorTransferCharacteristic = AVCOL_TRC_ARIB_STD_B67;
  m_hints.transferInferred = false;
  m_dataCacheCore.SetVideoColorTransferCharacteristic(AVCOL_TRC_ARIB_STD_B67);

  if (m_hints.hdrType != StreamHdrType::HDR_TYPE_HLG &&
      (m_hints.hdrType != StreamHdrType::HDR_TYPE_HDR_VIVID || m_convert_HdrVivid))
  {
    m_hints.hdrType = StreamHdrType::HDR_TYPE_HLG;
    m_dataCacheCore.SetVideoSourceHdrType(StreamHdrType::HDR_TYPE_HLG);
  }
}

void CBitstreamConverter::ScanAnnexbHdrStaticMetadata(const uint8_t* pData, int iSize)
{
  constexpr uint32_t HDR_STATIC_SCAN_FRAME_LIMIT = 120;

  if (m_annexbHdrStaticDone || m_codec != AV_CODEC_ID_HEVC || !pData || iSize <= 0)
    return;

  const uint8_t* buf = pData;
  const uint8_t* buf_end = pData + iSize;
  uint32_t state = -1;
  bool updateMetadata = false;

  while (true)
  {
    buf = find_start_code(buf, buf_end, &state);
    if (buf >= buf_end)
      break;

    const uint8_t unit_type = (state >> 1) & 0x3f;
    const uint8_t* next = find_start_code(buf, buf_end, &state);
    const uint8_t* nal_end = (next < buf_end) ? next - 4 : buf_end;

    const uint8_t* nal = buf - 1;

    if (unit_type == HEVC_NAL_SEI_PREFIX && (nal_end - nal) > 2)
    {
      const auto metadata = CHevcSei::ExtractMetadata(nal, static_cast<size_t>(nal_end - nal),
                                                      m_seiBuf, m_seiMessages);

      if (metadata.masteringDisplayColourVolume)
      {
        m_annexbSeenMdcvSei = true;
        ApplyMasteringDisplayColourVolume(*metadata.masteringDisplayColourVolume, updateMetadata);
      }

      if (metadata.contentLightLevel)
      {
        m_annexbSeenCllSei = true;
        ApplyContentLightLevel(*metadata.contentLightLevel, updateMetadata);
      }
    }

    if (nal_end <= buf)
      break;

    buf = nal_end;
  }

  if (updateMetadata)
    UpdateHdrStaticMetadata();

  if (m_annexbSeenMdcvSei && m_annexbSeenCllSei)
    m_annexbHdrStaticDone = true;
  else if (++m_annexbHdrStaticScanCount >= HDR_STATIC_SCAN_FRAME_LIMIT)
    m_annexbHdrStaticDone = true;
}

#ifdef HAVE_LIBDOVI
void CBitstreamConverter::ScanAnnexbDoviSourceMetadata(const uint8_t* data, int size)
{
  const bool needProfile = !m_hints.dovi.dv_profile && !m_doviSourceProfile;
  if (m_codec != AV_CODEC_ID_HEVC || size < 6 || (m_doviSourceMaxPq && !needProfile) ||
      (m_initial_hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION &&
       !(m_hints.dynamicHdrFormats & STREAM_DYN_HDR_DOVI)))
    return;

  const uint8_t* const end = data + size;
  for (const uint8_t* start = avc_find_startcode(data, end); start < end;)
  {
    const uint8_t* const nal = start + (start[2] == 1 ? 3 : 4);
    start = avc_find_startcode(nal, end);
    const uint8_t* nalEnd = start;
    while (nalEnd > nal && !nalEnd[-1])
      --nalEnd;
    if (nalEnd - nal <= 2 || ((nal[0] >> 1) & 0x3f) != HEVC_NAL_UNSPEC62)
      continue;

    DoviRpuOpaque* rpu = dovi_parse_unspec62_nalu(nal, nalEnd - nal);
    if (!rpu)
      continue;

    if (!m_doviSourceMaxPq)
    {
      if (const auto* metadata = dovi_rpu_get_vdr_dm_data(rpu))
      {
        LatchDoviSourceMaxPq(metadata->source_max_pq);
        dovi_rpu_free_vdr_dm_data(metadata);
      }
    }
    if (needProfile)
    {
      if (const auto* header = dovi_rpu_get_header(rpu))
      {
        m_doviSourceProfile = header->guessed_profile;
        dovi_rpu_free_header(header);
      }
    }
    dovi_rpu_free(rpu);
    return;
  }
}
#endif

bool CBitstreamConverter::RewriteAnnexbHevcSei(const uint8_t* data, int size, bool stripHdr10Plus)
{
  if (size < 4)
    return false;

  const uint8_t* const end = data + size;
  const uint8_t* unchanged = data;
  bool keptNal = false;
  m_annexbSeiBuffer.clear();
  const uint8_t* start = avc_find_startcode(data, end);
  while (start < end)
  {
    const uint8_t* nal = start + (start[2] == 1 ? 3 : 4);
    const uint8_t* next = avc_find_startcode(nal, end);
    const size_t nalSize = next - nal;
    if (nalSize == 0)
    {
      start = next;
      continue;
    }

    const unsigned type = (nal[0] >> 1) & 0x3f;
    bool rewrite = m_dropShortHevcSei && IsShortHevcSei(type, nal, nalSize);
    std::vector<uint8_t> rewritten;
    if (!rewrite && stripHdr10Plus && type == HEVC_NAL_SEI_PREFIX && nalSize > 2)
    {
      const auto meta = CHevcSei::ExtractMetadata(nal, nalSize, m_seiBuf, m_seiMessages);
      if (meta.hdr10Plus)
      {
        if (m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10)
        {
          m_hints.hdrType = StreamHdrType::HDR_TYPE_HDR10PLUS;
          m_dataCacheCore.SetVideoSourceHdrType(StreamHdrType::HDR_TYPE_HDR10PLUS);
        }

        rewritten = CHevcSei::RemoveHdr10PlusFromSeiNalu(nal, nalSize);
        rewrite = true;
      }
    }
    if (rewrite)
    {
      // Keep the original start code if other SEI messages remain in this NAL.
      m_annexbSeiBuffer.insert(m_annexbSeiBuffer.end(), unchanged, rewritten.empty() ? start : nal);
      m_annexbSeiBuffer.insert(m_annexbSeiBuffer.end(), rewritten.begin(), rewritten.end());
      unchanged = next;
    }
    keptNal |= !rewrite || !rewritten.empty();
    start = next;
  }

  if (unchanged == data)
    return false;
  if (keptNal)
    m_annexbSeiBuffer.insert(m_annexbSeiBuffer.end(), unchanged, end);
  else
    m_annexbSeiBuffer.clear();
  return true;
}

bool CBitstreamConverter::IsPqHdrBaseLayer() const
{
  return !m_seenHlgAtc &&
         !m_hints.transferInferred &&
         m_hints.colorTransferCharacteristic == AVCOL_TRC_SMPTE2084 &&
         m_initial_hdrType != StreamHdrType::HDR_TYPE_HLG &&
         m_hints.hdrType != StreamHdrType::HDR_TYPE_HLG;
}

void CBitstreamConverter::InitHdrStaticMetadataFromHints()
{
  m_hdrStaticMetadataInfo = {};
  bool updateMetadata = false;

  if (m_hints.masteringMetadata)
  {
    const auto& md = *m_hints.masteringMetadata;
    auto toPrimaryCoord = [](const AVRational& r) -> uint16_t
    {
      if (r.den <= 0 || r.num <= 0)
        return 0;
      const double v = av_q2d(r) * 50000.0;
      return static_cast<uint16_t>(std::llround(std::clamp(v, 0.0, 65535.0)));
    };

    MasteringDisplayColourVolume mdcv{};
    bool hasAny = false;

    if (md.has_primaries)
    {
      // FFmpeg AVMasteringDisplayMetadata orders display_primaries as [0]=R, [1]=G, [2]=B.
      // MasteringDisplayColourVolume follows Rec. ITU-T H.265 D.3.27: [0]=G, [1]=B, [2]=R.
      mdcv.displayPrimaries[0] = {toPrimaryCoord(md.display_primaries[1][0]),
                                  toPrimaryCoord(md.display_primaries[1][1])};
      mdcv.displayPrimaries[1] = {toPrimaryCoord(md.display_primaries[2][0]),
                                  toPrimaryCoord(md.display_primaries[2][1])};
      mdcv.displayPrimaries[2] = {toPrimaryCoord(md.display_primaries[0][0]),
                                  toPrimaryCoord(md.display_primaries[0][1])};
      mdcv.whitePoint = {toPrimaryCoord(md.white_point[0]),
                         toPrimaryCoord(md.white_point[1])};
      hasAny = true;
    }

    if (md.has_luminance && md.max_luminance.den > 0 && md.max_luminance.num > 0)
    {
      const double maxNits = av_q2d(md.max_luminance);
      mdcv.maxLuminance = static_cast<uint32_t>(
          std::llround(std::clamp(maxNits, 0.0, 100000.0)));
      if (md.min_luminance.den > 0 && md.min_luminance.num > 0)
      {
        const double minScaled = av_q2d(md.min_luminance) * 10000.0;
        mdcv.minLuminance = static_cast<uint32_t>(std::llround(
            std::clamp(minScaled, 0.0, static_cast<double>(std::numeric_limits<uint32_t>::max()))));
      }
      hasAny = true;
    }

    if (hasAny)
    {
      m_hdrStaticMetadataInfo.has_mdcv_metadata = true;
      m_hdrStaticMetadataInfo.max_lum = mdcv.maxLuminance;
      m_hdrStaticMetadataInfo.min_lum = mdcv.minLuminance;
      if (md.has_primaries)
        m_hdrStaticMetadataInfo.colour_primaries = MasteringDisplayColourVolumeText(mdcv);
      updateMetadata = true;
    }
  }

  if (m_hints.contentLightMetadata)
  {
    const auto& cll = *m_hints.contentLightMetadata;
    if (cll.MaxCLL > 0 || cll.MaxFALL > 0)
    {
      m_hdrStaticMetadataInfo.has_cll_metadata = true;
      m_hdrStaticMetadataInfo.max_cll = static_cast<uint16_t>(
          std::min<unsigned>(cll.MaxCLL, std::numeric_limits<uint16_t>::max()));
      m_hdrStaticMetadataInfo.max_fall = static_cast<uint16_t>(
          std::min<unsigned>(cll.MaxFALL, std::numeric_limits<uint16_t>::max()));
      updateMetadata = true;
    }
  }

  if (updateMetadata)
  {
    UpdateHdrStaticMetadata();
    aml_dv_send_hdr10_data();
  }
}

void CBitstreamConverter::UpdateHdrStaticMetadata() const {

  HDRStaticMetadataInfo hdrStaticMetadataInfo;

  hdrStaticMetadataInfo.has_mdcv_metadata = m_hdrStaticMetadataInfo.has_mdcv_metadata;
  hdrStaticMetadataInfo.max_lum = m_hdrStaticMetadataInfo.max_lum;
  hdrStaticMetadataInfo.min_lum = m_hdrStaticMetadataInfo.min_lum;
  hdrStaticMetadataInfo.colour_primaries = m_hdrStaticMetadataInfo.colour_primaries;

  hdrStaticMetadataInfo.has_cll_metadata = m_hdrStaticMetadataInfo.has_cll_metadata;
  hdrStaticMetadataInfo.max_cll = m_hdrStaticMetadataInfo.max_cll;
  hdrStaticMetadataInfo.max_fall = m_hdrStaticMetadataInfo.max_fall;

  m_dataCacheCore.SetVideoHDRStaticMetadataInfo(hdrStaticMetadataInfo);
}

void CBitstreamConverter::ProcessSeiPrefixWrap(uint8_t *buf, int32_t nal_size, uint8_t **poutbuf, uint32_t& poutbuf_size, Hdr10PlusMetadata& meta, bool& convert_hdr10plus_meta, HdrVividStats& vivid, bool& convert_vivid) {

  int int_poutbuf_size = poutbuf_size;
  ProcessSeiPrefix(buf, nal_size, poutbuf, &int_poutbuf_size, meta, convert_hdr10plus_meta, vivid, convert_vivid);
  poutbuf_size = static_cast<uint32_t>(int_poutbuf_size);
}

void CBitstreamConverter::ProcessSeiPrefix(uint8_t *buf, int32_t nal_size, uint8_t **poutbuf, int *poutbuf_size, Hdr10PlusMetadata& meta, bool& convert_hdr10plus_meta, HdrVividStats& vivid, bool& convert_vivid) {

  bool copy = true;
  bool haveRewrite = false;
  std::vector<uint8_t> rewritten;

  const auto metadata = CHevcSei::ExtractMetadata(buf, nal_size, m_seiBuf, m_seiMessages);

  bool updateMetadata = false;

  if (metadata.masteringDisplayColourVolume)
    ApplyMasteringDisplayColourVolume(*metadata.masteringDisplayColourVolume, updateMetadata);

  if (metadata.contentLightLevel)
    ApplyContentLightLevel(*metadata.contentLightLevel, updateMetadata);

  if (updateMetadata)
  {
    UpdateHdrStaticMetadata();
    aml_dv_send_hdr10_data();
  } 

  if (metadata.alternativeTransferCharacteristics)
    ApplyAlternativeTransferCharacteristics(*metadata.alternativeTransferCharacteristics);

  if (metadata.hdrVivid && m_first_frame && !m_convert_HdrVivid &&
      m_hints.hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION &&
      m_hints.hdrType != StreamHdrType::HDR_TYPE_HDR10PLUS &&
      m_hints.hdrType != StreamHdrType::HDR_TYPE_HDR_VIVID)
  {
    m_hints.hdrType = StreamHdrType::HDR_TYPE_HDR_VIVID;
    m_dataCacheCore.SetVideoSourceHdrType(StreamHdrType::HDR_TYPE_HDR_VIVID);
    logM(LOGINFO,
         "HDR Vivid detected (CUVA 005.1:2021 T.35 SEI, country=0x26 provider=0x0004 "
         "oriented=0x0005); reclassifying stream as HDR_TYPE_HDR_VIVID");
  }

  if (metadata.hdr10Plus) {

    bool isDual = (m_initial_hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION); // Original is DV and now also found HDR10+ so is dual.
    bool considerAsHdr10Plus = (!isDual || m_dual_priority_Hdr10Plus || m_prefer_Hdr10Plus_conversion);

    if (m_first_frame) {
      if (considerAsHdr10Plus) {
        m_hints.hdrType = StreamHdrType::HDR_TYPE_HDR10PLUS;
        m_dataCacheCore.SetVideoSourceHdrType(StreamHdrType::HDR_TYPE_HDR10PLUS);
        if (isDual) m_dataCacheCore.SetVideoSourceAdditionalHdrType(StreamHdrType::HDR_TYPE_DOLBYVISION);
      } else {
        if (isDual) m_dataCacheCore.SetVideoSourceAdditionalHdrType(StreamHdrType::HDR_TYPE_HDR10PLUS);
      }
    }

    bool convert = (considerAsHdr10Plus && m_convert_Hdr10Plus && !m_dual_priority_Hdr10Plus);

    if (convert) {
      meta = *metadata.hdr10Plus;
      convert_hdr10plus_meta = true;
    }
    else if (considerAsHdr10Plus)
    {
      m_nativeHdr10PlusActive = true;
    }

    if (convert || m_removeHdr10Plus)
    {
      rewritten = CHevcSei::RemoveHdr10PlusFromSeiNalu(buf, nal_size);
      haveRewrite = true;
    }
    else if (considerAsHdr10Plus)
      aml_kodi_set_cd_cs(2);
  }

  if (metadata.hdrVivid && m_convert_HdrVivid && !convert_hdr10plus_meta &&
      !m_nativeHdr10PlusActive && m_hints.hdrType != StreamHdrType::HDR_TYPE_HDR10PLUS &&
      IsPqHdrBaseLayer())
  {
    vivid = *metadata.hdrVivid;
    convert_vivid = true;
  }

  if (metadata.hdrVivid && (convert_vivid || convert_hdr10plus_meta))
  {
    const uint8_t* src = haveRewrite ? rewritten.data() : buf;
    const size_t len = haveRewrite ? rewritten.size() : static_cast<size_t>(nal_size);
    rewritten = len ? CHevcSei::RemoveHdrVividFromSeiNalu(src, len) : std::vector<uint8_t>{};
    haveRewrite = true;
  }

  if (haveRewrite)
  {
    if (!rewritten.empty())
      BitstreamAllocAndCopy(poutbuf, poutbuf_size, nullptr, 0, rewritten.data(), rewritten.size(), HEVC_NAL_SEI_PREFIX);
    copy = false;
  }

  if (copy) BitstreamAllocAndCopy(poutbuf, poutbuf_size, nullptr, 0, buf, nal_size, HEVC_NAL_SEI_PREFIX);
}

bool CBitstreamConverter::EnsureOutputBufferCapacity(uint8_t** poutbuf, uint32_t requiredSize)
{
  if (m_outputFailed || !poutbuf || requiredSize > INT_MAX)
  {
    m_outputFailed = true;
    return false;
  }

  uint32_t* capacity = (poutbuf == &m_convertBuffer) ? &m_convertBufferCapacity : nullptr;
  if (capacity && *capacity >= requiredSize)
    return true;

  uint32_t newCapacity = requiredSize;
  if (capacity)
  {
    const uint32_t grown = *capacity > INT_MAX / 2 ? INT_MAX : *capacity * 2;
    newCapacity = std::max({requiredSize, grown, 65536U});
  }

  void* tmp = av_realloc(*poutbuf, newCapacity);
  if (!tmp)
  {
    m_outputFailed = true;
    return false;
  }

  *poutbuf = static_cast<uint8_t*>(tmp);
  if (capacity)
    *capacity = newCapacity;
  return true;
}

#ifdef HAVE_LIBDOVI
// Evaluate the ST-DL MEL fallback when the first EL slice is an IRAP.
// The two IDR variants share the same random-access class.
bool CBitstreamConverter::DetectUnstableStdlFel(const uint8_t* pData,
                                               int iSize,
                                               int& blFirstSlice,
                                               int& elFirstSlice,
                                               bool& elHasInbandSps)
{
  const unsigned lenSize = m_sps_pps_context.length_size;
  if (lenSize == 0 || lenSize > 4 || !pData || iSize <= 0)
    return false;

  auto get_nal_type = [](const uint8_t* p) -> uint8_t {
    return (*p >> 1) & 0x3F;
  };
  auto is_slice_nal = [](uint8_t type) -> bool {
    // Standard HEVC VCL slice types: 0-9 (TRAIL, TSA, STSA, RADL, RASL) and 16-21 (BLA, IDR, CRA)
    return type <= 9 || (type >= 16 && type <= 21);
  };

  const auto sliceMismatch = [&]() {
    return blFirstSlice != -1 && elFirstSlice != -1 && blFirstSlice != elFirstSlice &&
           !(IsClosedIdr(blFirstSlice) && IsClosedIdr(elFirstSlice));
  };
  bool is_fel = false;
  bool rpu_parsed = false;
  const uint8_t* scan = pData;
  const uint8_t* scan_end = pData + iSize;

  while (scan < scan_end)
  {
    uint32_t nal_len;
    if (!ReadLengthPrefixedNal(scan, scan_end, lenSize, 2, nal_len))
      return false;

    const uint8_t ntype = get_nal_type(scan);

    if (blFirstSlice == -1 && is_slice_nal(ntype))
      blFirstSlice = ntype;
    else if (ntype == HEVC_NAL_UNSPEC63)
    {
      const uint8_t* inner = GetWrappedEl(scan, nal_len);
      if (!inner)
        return false;
      const uint8_t inner_ntype = get_nal_type(inner);
      if (inner_ntype == HEVC_NAL_SPS)
        elHasInbandSps = true;
      else if (elFirstSlice == -1 && is_slice_nal(inner_ntype))
        elFirstSlice = inner_ntype;
    }
    else if (ntype == HEVC_NAL_UNSPEC62 && !rpu_parsed)
    {
      rpu_parsed = true;
      DoviRpuOpaque* op = dovi_parse_unspec62_nalu(scan, nal_len);
      if (op)
      {
        const DoviRpuDataHeader* h = dovi_rpu_get_header(op);
        if (h)
        {
          if (h->el_type && strcmp(h->el_type, "FEL") == 0)
            is_fel = true;
          dovi_rpu_free_header(h);
        }
        dovi_rpu_free(op);
      }
    }

    // Short-circuit evaluations once key metadata has been gathered
    if (rpu_parsed)
    {
      if (!is_fel)
        break; // Non-FEL stream (e.g. MEL): conversion never needed, stop scanning immediately

      if (blFirstSlice != -1 && IsElIrap(elFirstSlice) && (sliceMismatch() || elHasInbandSps))
        break;
    }

    scan += nal_len;
  }

  return is_fel && IsElIrap(elFirstSlice) && (!elHasInbandSps || sliceMismatch());
}
#endif

bool CBitstreamConverter::BitstreamConvert(uint8_t* pData, int iSize, uint8_t **poutbuf, int *poutbuf_size, double pts)
{
  // based on h264_mp4toannexb_bsf.c (ffmpeg)
  // which is Copyright (c) 2007 Benoit Fouet <benoit.fouet@free.fr>
  // and Licensed GPL 2.1 or greater

  uint8_t* buf = pData;
  const uint32_t buf_size = iSize;
  uint8_t unit_type, nal_sps, nal_pps;
  uint32_t nal_size;
  const uint8_t* buf_end = buf + buf_size;

  Hdr10PlusMetadata hdr10plus_meta;
  bool convert_hdr10plus_meta = false;
  bool convert_vivid_meta = false;
  HdrVividStats vivid_stats{};
  bool au_has_rpu = false;
  bool hasNal = false;

  TinyBlPicture blPicture;
  const bool padTinyBl = m_codec == AV_CODEC_ID_HEVC && m_hints.dovi.dv_profile == 7 &&
                         m_hints.dovi_el_type == DOVIELType::TYPE_FEL;
  const bool useElGate = UseElStartupGate();

  switch (m_codec)
  {
    case AV_CODEC_ID_H264:
      nal_sps = AVC_NAL_SPS;
      nal_pps = AVC_NAL_PPS;
      break;
    case AV_CODEC_ID_HEVC:
      nal_sps = HEVC_NAL_SPS;
      nal_pps = HEVC_NAL_PPS;
      break;
    default:
      return false;
  }

#ifdef HAVE_LIBDOVI
  if (m_first_frame && m_codec == AV_CODEC_ID_HEVC &&
      m_convert_dovi == DOVIMode::MODE_NONE &&
      m_hints.dovi.dv_profile == 7 && m_hints.dovi.el_present_flag &&
      !m_hints.is_dual_track)
  {
    int bl_first_slice = -1;
    int el_first_slice = -1;
    bool el_has_inband_sps = false;

    if (DetectUnstableStdlFel(pData, iSize, bl_first_slice, el_first_slice, el_has_inband_sps))
    {
      m_convert_dovi = DOVIMode::MODE_TOMEL;
      try
      {
        logComponentM(LOGINFO, LOGVIDEO,
                      "BSC: detected unstable heterogeneous ST-DL FEL (BL_slice={} EL_slice={} inband_sps={}) - "
                      "auto-converting to MEL for smooth 24fps hardware playback",
                      bl_first_slice, el_first_slice, el_has_inband_sps);
      }
      catch (const std::bad_alloc&)
      {
        return false;
      }
    }
  }
#endif

  while (buf < buf_end)
  {
    const uint8_t* nal = buf;
    if (!ReadLengthPrefixedNal(nal, buf_end, m_sps_pps_context.length_size,
                               m_codec == AV_CODEC_ID_HEVC ? 2 : 1, nal_size))
      return false;
    buf += m_sps_pps_context.length_size;

    if (m_codec == AV_CODEC_ID_H264)
    {
      unit_type = *buf & 0x1f;
    }
    else
    {
      unit_type = (*buf >> 1) & 0x3f;
      if (m_dropShortHevcSei && IsShortHevcSei(unit_type, buf, nal_size))
      {
        buf += nal_size;
        continue;
      }
    }
    hasNal = true;

    // Don't add sps/pps if the unit already contain them
    if (m_sps_pps_context.first_idr && (unit_type == nal_sps || unit_type == nal_pps))
      m_sps_pps_context.idr_sps_pps_seen = 1;

    if (!m_start_decode && IsDecodeStartPoint(unit_type, buf, buf + nal_size))
      m_start_decode = true;

    // prepend only to the first access unit of an IDR picture, if no sps/pps already present
    if (m_sps_pps_context.first_idr && IsIDR(unit_type) && !m_sps_pps_context.idr_sps_pps_seen)
    {
      BitstreamAllocAndCopy(poutbuf, poutbuf_size, m_sps_pps_context.sps_pps_data,
                            m_sps_pps_context.size, buf, nal_size, unit_type);
      m_sps_pps_context.first_idr = 0;
    }
    else
    {

      if (!m_sps_pps_context.first_idr && IsSlice(unit_type))
      {
          m_sps_pps_context.first_idr = 1;
          m_sps_pps_context.idr_sps_pps_seen = 0;
      }

      switch (unit_type) {

        case HEVC_NAL_SEI_PREFIX:
          ProcessSeiPrefix(buf, nal_size, poutbuf, poutbuf_size, hdr10plus_meta, convert_hdr10plus_meta, vivid_stats, convert_vivid_meta);
          break;

        case HEVC_NAL_UNSPEC62: // DoVi RPU
          if (!ShouldRemoveDovi() && !convert_hdr10plus_meta)
          {
            ProcessDoViRpu(buf, nal_size, poutbuf, poutbuf_size, pts);
            au_has_rpu = true;
            convert_vivid_meta = false;
          }
          break;

        case HEVC_NAL_UNSPEC63: // DoVi EL
        {
          const bool elStaticAllowed = !ShouldRemoveDovi() && m_convert_dovi == DOVIMode::MODE_NONE;
          if (useElGate && elStaticAllowed &&
              (!GetWrappedEl(buf, nal_size) ||
               avc_find_startcode(buf + 2, buf + nal_size) != buf + nal_size))
            return false;
          if ((useElGate && elStaticAllowed) || (elStaticAllowed && !convert_hdr10plus_meta))
            BitstreamAllocAndCopy(poutbuf, poutbuf_size, nullptr, 0, buf, nal_size, unit_type);
          break;
        }

        default: // Other
          BitstreamAllocAndCopy(poutbuf, poutbuf_size, nullptr, 0, buf, nal_size, unit_type);
          break;
      }
    }

    if (padTinyBl)
      blPicture.AddNal(unit_type, nal_size, *poutbuf_size);

    buf += nal_size;
  }

  if (!hasNal)
    return false;

  uint32_t sizeWithFiller = *poutbuf_size;
  InsertHEVCFillerNAL(poutbuf, sizeWithFiller, blPicture.lastVclEnd, blPicture.FillerSize());
  *poutbuf_size = static_cast<int>(sizeWithFiller);

  {
    const bool preserveNativeHdr10Plus =
        m_nativeHdr10PlusActive || m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS;

    // If converting hdr10plus - add the DoVi RPU as the last NALU in the access unit.
    if (convert_hdr10plus_meta)
    {
      AddDoViRpuNalu(hdr10plus_meta, poutbuf, poutbuf_size, pts);
      m_lastHdr10PlusMeta = hdr10plus_meta;
      m_lastHdr10PlusMetaValid = true;
    }
    else if (m_lastHdr10PlusMetaValid && !au_has_rpu)
      AddDoViRpuNalu(m_lastHdr10PlusMeta, poutbuf, poutbuf_size, pts);
    else if (convert_vivid_meta && IsPqHdrBaseLayer() && !preserveNativeHdr10Plus)
    {
      AddDoViRpuNaluFromVivid(vivid_stats, poutbuf, poutbuf_size, pts);
      m_lastVividStats = vivid_stats;
      m_lastVividStatsValid = true;
      m_seenHdrVivid = true;
    }
    else if (m_convert_HdrVivid && !au_has_rpu && IsPqHdrBaseLayer() &&
             !preserveNativeHdr10Plus &&
             (m_lastVividStatsValid || m_seenHdrVivid ||
              m_initial_hdrType == StreamHdrType::HDR_TYPE_HDR_VIVID))
    {
      const HdrVividStats stats = m_lastVividStatsValid
                                      ? m_lastVividStats
                                      : create_neutral_vivid_stats(m_hdrStaticMetadataInfo);
      AddDoViRpuNaluFromVivid(stats, poutbuf, poutbuf_size, pts);
    }
  }

  if (m_outputFailed)
    return false;
  if (useElGate)
  {
    const bool elStaticAllowed = !ShouldRemoveDovi() && m_convert_dovi == DOVIMode::MODE_NONE;
    if (!elStaticAllowed)
      ResetElStartup();
    else if (!FilterElStartup(*poutbuf, *poutbuf_size, !convert_hdr10plus_meta))
      return false;
  }

  m_first_frame = false;
  return true;
}

void CBitstreamConverter::BitstreamAllocAndCopy(uint8_t** poutbuf,
                                                int* poutbuf_size,
                                                const uint8_t* sps_pps,
                                                uint32_t sps_pps_size,
                                                const uint8_t* in,
                                                uint32_t in_size,
                                                uint8_t nal_type)
{
  // based on h264_mp4toannexb_bsf.c (ffmpeg)
  // which is Copyright (c) 2007 Benoit Fouet <benoit.fouet@free.fr>
  // and Licensed GPL 2.1 or greater

  uint32_t offset = *poutbuf_size;
  uint8_t nal_header_size = offset ? 3 : 4;

  // According to x265, this type is always encoded with four-sized header
  // https://bitbucket.org/multicoreware/x265_git/src/4bf31dc15fb6d1f93d12ecf21fad5e695f0db5c0/source/encoder/nal.cpp#lines-100
  if (nal_type == HEVC_NAL_UNSPEC62)
    nal_header_size = 4;

  const uint64_t size = uint64_t{offset} + sps_pps_size + in_size + nal_header_size;
  if (size > INT_MAX)
  {
    m_outputFailed = true;
    return;
  }
  if (!EnsureOutputBufferCapacity(poutbuf, static_cast<uint32_t>(size)))
    return;
  *poutbuf_size = static_cast<int>(size);
  if (sps_pps)
    memcpy(*poutbuf + offset, sps_pps, sps_pps_size);

  memcpy(*poutbuf + sps_pps_size + nal_header_size + offset, in, in_size);
  if (!offset)
  {
    AV_WB32(*poutbuf + sps_pps_size, 1);
  }
  else if (nal_header_size == 4)
  {
    (*poutbuf + offset + sps_pps_size)[0] = 0;
    (*poutbuf + offset + sps_pps_size)[1] = 0;
    (*poutbuf + offset + sps_pps_size)[2] = 0;
    (*poutbuf + offset + sps_pps_size)[3] = 1;
  }
  else
  {
    (*poutbuf + offset + sps_pps_size)[0] = 0;
    (*poutbuf + offset + sps_pps_size)[1] = 0;
    (*poutbuf + offset + sps_pps_size)[2] = 1;
  }
}

void CBitstreamConverter::BitstreamAllocAndCopy(uint8_t** poutbuf,
                                                uint32_t* poutbuf_size,
                                                const uint8_t* in,
                                                uint32_t in_size,
                                                uint8_t nal_type)
{
  uint32_t offset = *poutbuf_size;
  uint8_t nal_header_size = offset ? 3 : 4;

  if (nal_type == HEVC_NAL_UNSPEC62)
    nal_header_size = 4;
  else if (nal_type == HEVC_NAL_UNSPEC63)
    nal_header_size = 5;

  const uint64_t size = uint64_t{offset} + in_size + nal_header_size;
  if (size > INT_MAX)
  {
    m_outputFailed = true;
    return;
  }
  if (!EnsureOutputBufferCapacity(poutbuf, static_cast<uint32_t>(size)))
    return;
  *poutbuf_size = static_cast<uint32_t>(size);

  memcpy(*poutbuf + nal_header_size + offset, in, in_size);

  if (nal_header_size == 5)
  {
    (*poutbuf + offset)[0] = 0;
    (*poutbuf + offset)[1] = 0;
    (*poutbuf + offset)[2] = 1;
    (*poutbuf + offset)[3] = HEVC_NAL_UNSPEC63 << 1;
    (*poutbuf + offset)[4] = 1;
  }
  else if (nal_header_size == 4)
  {
    (*poutbuf + offset)[0] = 0;
    (*poutbuf + offset)[1] = 0;
    (*poutbuf + offset)[2] = 0;
    (*poutbuf + offset)[3] = 1;
  }
  else
  {
    (*poutbuf + offset)[0] = 0;
    (*poutbuf + offset)[1] = 0;
    (*poutbuf + offset)[2] = 1;
  }
}

void CBitstreamConverter::InsertHEVCFillerNAL(uint8_t** poutbuf,
                                             uint32_t& size,
                                             uint32_t offset,
                                             uint32_t payloadSize)
{
  if (payloadSize == 0 || m_outputFailed)
    return;

  constexpr uint32_t startCodeSize = 3;
  const uint32_t fillerSize = startCodeSize + 2 + payloadSize;
  const uint64_t newSize = uint64_t{size} + fillerSize;
  if (newSize > INT_MAX)
  {
    m_outputFailed = true;
    return;
  }
  if (!EnsureOutputBufferCapacity(poutbuf, static_cast<uint32_t>(newSize)))
    return;

  // The insertion point follows the last BL slice. Any EL, RPU or end marker
  // already written to this AU keeps its order.
  uint8_t* p = *poutbuf + offset;
  std::memmove(p + fillerSize, p, size - offset);
  size = static_cast<uint32_t>(newSize);
  p[0] = 0;
  p[1] = 0;
  p[2] = 1;
  p[startCodeSize] = static_cast<uint8_t>(HEVC_NAL_FD_NUT << 1);
  p[startCodeSize + 1] = 0x01;

  uint8_t* payload = p + startCodeSize + 2;
  if (payloadSize > 1)
    memset(payload, 0xFF, payloadSize - 1);
  payload[payloadSize - 1] = 0x80;
}

int CBitstreamConverter::avc_parse_nal_units(AVIOContext* pb, const uint8_t* buf_in, int size)
{
  const uint8_t* p = buf_in;
  const uint8_t* end = p + size;
  const uint8_t *nal_start, *nal_end;

  size = 0;
  nal_start = avc_find_startcode(p, end);

  for (;;)
  {
    while (nal_start < end && !*(nal_start++))
      ;
    if (nal_start == end)
      break;

    nal_end = avc_find_startcode(nal_start, end);
    avio_wb32(pb, nal_end - nal_start);
    avio_write(pb, nal_start, nal_end - nal_start);
    size += 4 + nal_end - nal_start;
    nal_start = nal_end;
  }
  return size;
}

int CBitstreamConverter::avc_parse_nal_units_buf(const uint8_t* buf_in, uint8_t** buf, int* size)
{
  AVIOContext* pb;
  int ret = avio_open_dyn_buf(&pb);
  if (ret < 0)
    return ret;

  avc_parse_nal_units(pb, buf_in, *size);

  av_freep(buf);
  *size = avio_close_dyn_buf(pb, buf);
  return 0;
}

int CBitstreamConverter::isom_write_avcc(AVIOContext* pb, const uint8_t* data, int len)
{
  // extradata from bytestream h264, convert to avcC atom data for bitstream
  if (len > 6)
  {
    /* check for h264 start code */
    if (AV_RB32(data) == 0x00000001 || AV_RB24(data) == 0x000001)
    {
      uint8_t *buf = NULL, *end, *start;
      uint32_t sps_size = 0, pps_size = 0;
      uint8_t *sps = 0, *pps = 0;

      int ret = avc_parse_nal_units_buf(data, &buf, &len);
      if (ret < 0)
        return ret;
      start = buf;
      end = buf + len;

      /* look for sps and pps */
      while (end - buf > 4)
      {
        uint32_t size;
        uint8_t nal_type;
        size = std::min<uint32_t>(AV_RB32(buf), end - buf - 4);
        buf += 4;
        nal_type = buf[0] & 0x1f;
        if (nal_type == 7) /* SPS */
        {
          sps = buf;
          sps_size = size;
        }
        else if (nal_type == 8) /* PPS */
        {
          pps = buf;
          pps_size = size;
        }
        buf += size;
      }
      if (!sps || !pps || sps_size < 4 || sps_size > UINT16_MAX || pps_size > UINT16_MAX)
        assert(0);

      avio_w8(pb, 1); /* version */
      avio_w8(pb, sps[1]); /* profile */
      avio_w8(pb, sps[2]); /* profile compat */
      avio_w8(pb, sps[3]); /* level */
      avio_w8(pb, 0xff); /* 6 bits reserved (111111) + 2 bits nal size length - 1 (11) */
      avio_w8(pb, 0xe1); /* 3 bits reserved (111) + 5 bits number of sps (00001) */

      avio_wb16(pb, sps_size);
      avio_write(pb, sps, sps_size);
      if (pps)
      {
        avio_w8(pb, 1); /* number of pps */
        avio_wb16(pb, pps_size);
        avio_write(pb, pps, pps_size);
      }
      av_free(start);
    }
    else
    {
      avio_write(pb, data, len);
    }
  }
  return 0;
}

////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////////
bool CBitstreamConverter::mpeg2_sequence_header(const uint8_t* data,
                                                const uint32_t size,
                                                mpeg2_sequence* sequence)
{
  // parse nal's until a sequence_header_code is found
  // and return the width, height, aspect ratio and frame rate if changed.
  bool changed = false;

  if (!data)
    return changed;

  const uint8_t* p = data;
  const uint8_t* end = p + size;
  const uint8_t *nal_start, *nal_end;

  nal_start = avc_find_startcode(p, end);
  while (nal_start < end)
  {
    while (!*(nal_start++))
      ;
    nal_end = avc_find_startcode(nal_start, end);
    if (*nal_start == 0xB3)
    {
      nal_bitstream bs;
      nal_bs_init(&bs, nal_start, end - nal_start);

      // sequence_header_code
      nal_bs_read(&bs, 8);

      // width
      // nal_start + 12 bits == horizontal_size_value
      uint32_t width = nal_bs_read(&bs, 12);
      if (width != sequence->width)
      {
        changed = true;
        sequence->width = width;
      }
      // height
      // nal_start + 24 bits == vertical_size_value
      uint32_t height = nal_bs_read(&bs, 12);
      if (height != sequence->height)
      {
        changed = true;
        sequence->height = height;
      }

      // aspect ratio
      // nal_start + 28 bits == aspect_ratio_information
      float ratio = sequence->ratio;
      uint32_t ratio_info = nal_bs_read(&bs, 4);
      switch (ratio_info)
      {
        case 0x01:
          ratio = 1.0f;
          break;
        default:
        case 0x02:
          ratio = 4.0f / 3;
          break;
        case 0x03:
          ratio = 16.0f / 9;
          break;
        case 0x04:
          ratio = 2.21f;
          break;
      }
      if (ratio_info != sequence->ratio_info)
      {
        changed = true;
        sequence->ratio = ratio;
        sequence->ratio_info = ratio_info;
      }

      // frame rate
      // nal_start + 32 bits == frame_rate_code
      uint32_t fpsrate = sequence->fps_rate;
      uint32_t fpsscale = sequence->fps_scale;
      uint32_t rate_info = nal_bs_read(&bs, 4);

      switch (rate_info)
      {
        default:
        case 0x01:
          fpsrate = 24000;
          fpsscale = 1001;
          break;
        case 0x02:
          fpsrate = 24000;
          fpsscale = 1000;
          break;
        case 0x03:
          fpsrate = 25000;
          fpsscale = 1000;
          break;
        case 0x04:
          fpsrate = 30000;
          fpsscale = 1001;
          break;
        case 0x05:
          fpsrate = 30000;
          fpsscale = 1000;
          break;
        case 0x06:
          fpsrate = 50000;
          fpsscale = 1000;
          break;
        case 0x07:
          fpsrate = 60000;
          fpsscale = 1001;
          break;
        case 0x08:
          fpsrate = 60000;
          fpsscale = 1000;
          break;
      }

      if (fpsscale != sequence->fps_scale || fpsrate != sequence->fps_rate)
      {
        changed = true;
        sequence->fps_rate = fpsrate;
        sequence->fps_scale = fpsscale;
      }
    }
    nal_start = nal_end;
  }

  return changed;
}

static bool SkipH264Hrd(nal_bitstream& bs)
{
  const int count = nal_bs_read_ue(&bs) + 1;
  if (count > 32)
    return false;
  nal_bs_read(&bs, 8); // bit rate and CPB size scales
  SkipCpbEntries(bs, count, false);
  nal_bs_read(&bs, 20); // CPB removal, DPB output and time offset lengths
  return !bs.error;
}

static bool SkipH264VuiTail(nal_bitstream& bs)
{
  const bool nalHrd = nal_bs_read(&bs, 1);
  if (nalHrd && !SkipH264Hrd(bs))
    return false;
  const bool vclHrd = nal_bs_read(&bs, 1);
  if (vclHrd && !SkipH264Hrd(bs))
    return false;
  if (nalHrd || vclHrd)
    nal_bs_read(&bs, 1); // low_delay_hrd_flag
  nal_bs_read(&bs, 1); // pic_struct_present_flag
  if (nal_bs_read(&bs, 1)) // bitstream_restriction_flag
  {
    nal_bs_read(&bs, 1); // motion_vectors_over_pic_boundaries_flag
    for (int i = 0; i < 6; ++i)
      nal_bs_read_ue(&bs);
  }
  return !bs.error;
}

static bool ParseH264Sequence(const uint8_t* data,
                              size_t size,
                              h264_sequence* sequence,
                              H26xVideoSignal* signal,
                              bool annexB)
{
    // parse nal units until SPS is found
    // and return the width, height and aspect ratio if changed.
    bool changed = false;

    if (!data)
        return changed;

    const uint8_t *p = data;
    const uint8_t *end = p + size;
    const uint8_t *nal_start, *nal_end;

    int profile_idc;
    int chroma_format_idc = 1;
    int pic_order_cnt_type;
    uint8_t aspect_ratio_idc = 0;
    uint8_t separate_colour_plane_flag = 0;
    int8_t frame_mbs_only_flag = -1;
    unsigned int pic_width, pic_width_cropped;
    unsigned int pic_height, pic_height_cropped;
    unsigned int frame_crop_left_offset = 0;
    unsigned int frame_crop_right_offset = 0;
    unsigned int frame_crop_top_offset = 0;
    unsigned int frame_crop_bottom_offset = 0;
    unsigned int sar_width = 0;
    unsigned int sar_height = 0;

    int lastScale;
    int nextScale;
    int deltaScale;

    nal_start = annexB ? avc_find_startcode(p, end) : p;

    while (nal_start < end)
    {
        if (annexB)
        {
            while (nal_start < end && *nal_start == 0)
                ++nal_start;
            if (nal_start == end || ++nal_start == end)
                break;
        }

        nal_end = annexB ? avc_find_startcode(nal_start, end) : end;

        if ((*nal_start & 0x1f) == 7) // SPS
        {
            nal_bitstream bs;
            nal_bs_init(&bs, nal_start, nal_end - nal_start);

            const auto header = nal_bs_read(&bs, 8);
            if ((header & 0x80) || !(header & 0x60))
                break;

            profile_idc = nal_bs_read(&bs, 8);  // profile_idc

            nal_bs_read(&bs, 6);  // constraint_set flags
            if (nal_bs_read(&bs, 2)) // reserved_zero_2bits
                break;
            nal_bs_read(&bs, 8);  // level_idc
            if (nal_bs_read_ue(&bs) > 31) // sps_id
                break;

            H26xVideoSignal parsed;
            parsed.bitDepth = 8;
            if (profile_idc == 183)
                chroma_format_idc = 0;

            if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
                profile_idc == 244 || profile_idc == 44  || profile_idc == 83  ||
                profile_idc == 86  || profile_idc == 118 || profile_idc == 128 ||
                profile_idc == 138 || profile_idc == 139 || profile_idc == 134 ||
                profile_idc == 135 || profile_idc == 144)
            {

                chroma_format_idc = nal_bs_read_ue(&bs); // chroma_format_idc
                if (chroma_format_idc > 3)
                    break;
                // high_profile
                if (chroma_format_idc == 3)
                {
                    separate_colour_plane_flag = nal_bs_read(&bs, 1); // separate_colour_plane_flag
                }

                const int lumaDepth = nal_bs_read_ue(&bs);
                const int chromaDepth = nal_bs_read_ue(&bs);
                if (lumaDepth > 6 || chromaDepth > 6)
                    break;
                parsed.bitDepth = 8 + std::max(lumaDepth, chromaDepth);
                nal_bs_read(&bs, 1); // qpprime_y_zero_transform_bypass_flag

                if (nal_bs_read (&bs, 1)) // seq_scaling_matrix_present_flag
                {

                    for (int idx = 0; idx < ((chroma_format_idc != 3) ? 8 : 12); ++idx)
                    {
                        if (nal_bs_read(&bs, 1)) // scaling list present
                        {
                            lastScale = nextScale = 8;
                            int sl_n = ((idx < 6) ? 16 : 64);

                            for(int sl_i = 0; sl_i < sl_n; ++sl_i)
                            {
                                if (nextScale != 0)
                                {
                                    deltaScale = nal_bs_read_se(&bs);
                                    nextScale = (lastScale + deltaScale + 256) % 256;

                                }
                                lastScale = (nextScale == 0) ? lastScale : nextScale;
                            }
                        }
                    }
                }
            }

            if (nal_bs_read_ue(&bs) > 12) // log2_max_frame_num_minus4
                break;

            pic_order_cnt_type = nal_bs_read_ue(&bs); // pic_order_cnt_type
            if (pic_order_cnt_type > 2)
                break;

            if (pic_order_cnt_type == 0)
            {
                if (nal_bs_read_ue(&bs) > 12) // log2_max_pic_order_cnt_lsb_minus4
                    break;
            }
            else if (pic_order_cnt_type == 1)
            {
                nal_bs_read(&bs, 1); // delta_pic_order_always_zero_flag
                nal_bs_read_se(&bs); // offset_for_non_ref_pic
                nal_bs_read_se(&bs); // offset_for_top_to_bottom_field

                const int refFrames = nal_bs_read_ue(&bs);
                if (refFrames > 255)
                    break;
                for (int idx = 0; idx < refFrames; ++idx)
                    nal_bs_read_se(&bs); // offset_for_ref_frame[i]
            }

            nal_bs_read_ue(&bs); // num_ref_frames
            nal_bs_read(&bs, 1); // gaps_in_frame_num_allowed_flag

            const int widthInMbs = nal_bs_read_ue(&bs) + 1;
            const int heightInMapUnits = nal_bs_read_ue(&bs) + 1;
            if (widthInMbs > 65536 || heightInMapUnits > 65536)
                break;
            pic_width = widthInMbs * 16;
            pic_height = heightInMapUnits * 16;

            frame_mbs_only_flag = nal_bs_read(&bs, 1); // frame_mbs_only_flag
            parsed.chromaFormat = chroma_format_idc;
            parsed.interlaced = !frame_mbs_only_flag;
            if (!frame_mbs_only_flag)
            {
                pic_height *= 2;
                nal_bs_read(&bs, 1); // mb_adaptive_frame_field_flag
            }

            nal_bs_read(&bs, 1); // direct_8x8_inference_flag

            if (nal_bs_read(&bs, 1)) // frame_cropping_flag
            {
                frame_crop_left_offset = nal_bs_read_ue(&bs); // frame_crop_left_offset
                frame_crop_right_offset = nal_bs_read_ue(&bs); // frame_crop_right_offset
                frame_crop_top_offset = nal_bs_read_ue(&bs); // frame_crop_top_offset
                frame_crop_bottom_offset = nal_bs_read_ue(&bs); // frame_crop_bottom_offset
            }

            const bool vuiPresent = nal_bs_read(&bs, 1);
            if (vuiPresent)
            {
                if (nal_bs_read(&bs, 1)) //aspect_ratio_info_present_flag
                {
                    aspect_ratio_idc = nal_bs_read(&bs, 8); // aspect_ratio_idc

                    if (aspect_ratio_idc == 255) // EXTENDED_SAR
                    {
                        sar_width  = nal_bs_read(&bs, 16);
                        sar_height = nal_bs_read(&bs, 16);

                    }
                }

                if (nal_bs_read(&bs, 1)) //overscan_info_present_flag
                    nal_bs_read(&bs, 1); //overscan_appropriate_flag

                if (nal_bs_read(&bs, 1))  //video_signal_type_present_flag
                {
                    nal_bs_read(&bs, 3); //video_format
                    nal_bs_read(&bs, 1); //video_full_range_flag
                    if (nal_bs_read(&bs, 1)) // colour_description_present_flag
                    {
                        parsed.primaries = static_cast<AVColorPrimaries>(nal_bs_read(&bs, 8));
                        parsed.bt2020 = parsed.primaries == AVCOL_PRI_BT2020;
                        parsed.transfer = static_cast<AVColorTransferCharacteristic>(nal_bs_read(&bs, 8));
                        nal_bs_read(&bs, 8); // matrix_coefficients
                    }
                }

                if (nal_bs_read(&bs, 1)) //chroma_loc_info_present_flag
                {
                    nal_bs_read_ue(&bs); //chroma_sample_loc_type_top_field ue(v)
                    nal_bs_read_ue(&bs); //chroma_sample_loc_type_bottom_field ue(v)
                }

                if (nal_bs_read(&bs, 1)) //timing_info_present_flag
                {
                    nal_bs_read(&bs, 32); //num_units_in_tick
                    nal_bs_read(&bs, 32); //time_scale
                    nal_bs_read(&bs, 1); // fixed rate
                }
            }

            if (bs.error)
                break;

            unsigned int ChromaArrayType;
            ChromaArrayType = separate_colour_plane_flag ? 0 : chroma_format_idc;

            // cropped width
            unsigned int CropUnitX, SubWidthC;
            CropUnitX = 1;
            SubWidthC = chroma_format_idc == 3 ? 1 : 2;
            if (ChromaArrayType != 0)
                CropUnitX = SubWidthC;
            const auto cropX = CropUnitX * (uint64_t{frame_crop_left_offset} + frame_crop_right_offset);

            // cropped height
            unsigned int CropUnitY, SubHeightC;
            CropUnitY = 2 - frame_mbs_only_flag;
            SubHeightC = chroma_format_idc <= 1 ? 2 : 1;
            if (ChromaArrayType != 0)
                CropUnitY *= SubHeightC;
            const auto cropY = CropUnitY * (uint64_t{frame_crop_top_offset} + frame_crop_bottom_offset);
            if (cropX >= pic_width || cropY >= pic_height)
                break;
            if (signal && (!vuiPresent || SkipH264VuiTail(bs)) && nal_bs_trailing_bits(bs))
            {
                parsed.spsParsed = true;
                *signal = parsed;
            }
            if (!sequence)
                break;

            pic_width_cropped = pic_width - CropUnitX * frame_crop_right_offset;
            pic_height_cropped = pic_height - CropUnitY * frame_crop_bottom_offset;

            if (pic_width_cropped != sequence->width)
            {
                changed = true;
                sequence->width = pic_width_cropped;
            }

            if (pic_height_cropped != sequence->height)
            {
                changed = true;
                sequence->height = pic_height_cropped;
            }

            // aspect ratio
            float ratio = sequence->ratio;
            if (pic_height_cropped)
                ratio = pic_width_cropped / (double) pic_height_cropped;
            switch (aspect_ratio_idc)
            {
                case 0:
                    // Unspecified
                    break;
                case 1:
                    // 1:1
                    break;
                case 2:
                    // 12:11
                    ratio *= 1.0909090909090908f;
                    break;
                case 3:
                    // 10:11
                    ratio *= 0.90909090909090906f;
                    break;
                case 4:
                    // 16:11
                    ratio *= 1.4222222222222222f;
                    break;
                case 5:
                    // 40:33
                    ratio *= 1.2121212121212122f;
                    break;
                case 6:
                    // 24:11
                    ratio *= 2.1818181818181817f;
                    break;
                case 7:
                    // 20:11
                    ratio *= 1.8181818181818181f;
                    break;
                case 8:
                    // 32:11
                    ratio *= 2.9090909090909092f;
                    break;
                case 9:
                    // 80:33
                    ratio *= 2.4242424242424243f;
                    break;
                case 10:
                    // 18:11
                    ratio *= 1.6363636363636365f;
                    break;
                case 11:
                    // 15:11
                    ratio *= 1.3636363636363635f;
                    break;
                case 12:
                    // 64:33
                    ratio *= 1.9393939393939394f;
                    break;
                case 13:
                    // 160:99
                    ratio *= 1.6161616161616161f;
                    break;
                case 14:
                    // 4:3
                    ratio *= 1.3333333333333333f;
                    break;
                case 15:
                    // 3:2
                    ratio *= 1.5f;
                    break;
                case 16:
                    // 2:1
                    ratio *= 2.0f;
                    break;
                case 255:
                    // EXTENDED_SAR
                    if (sar_height)
                        ratio *= sar_width / (float)sar_height;
                    else
                        ratio = 0.0f;
                    break;
            } // switch
            if (aspect_ratio_idc != sequence->ratio_info)
            {
                changed = true;
                sequence->ratio = ratio;
                sequence->ratio_info = aspect_ratio_idc;
            }
            if (changed)
            {
              CLog::Log(LOGDEBUG, "CBitstreamConverter::h264_sequence_header: "
                "width({:d}), height({:d}), ratio({:f}), {:d}x{:d}", pic_width_cropped, pic_height_cropped, ratio, sar_width, sar_height);
            }

            break;
        } // SPS
        nal_start = nal_end;
    }

    return changed;
}

bool CBitstreamConverter::h264_sequence_header(const uint8_t* data,
                                              uint32_t size,
                                              h264_sequence* sequence,
                                              H26xVideoSignal* signal)
{
  if (signal)
    *signal = {};
  return ParseH264Sequence(data, size, sequence, signal, true);
}

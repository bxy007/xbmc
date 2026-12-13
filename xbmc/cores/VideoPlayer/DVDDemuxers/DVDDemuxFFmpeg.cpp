/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDDemuxFFmpeg.h"
#include "DVDDemuxUtils.h"
#include "DVDInputStreams/DVDInputStream.h"
#ifdef HAVE_LIBBLURAY
#include "BlurayPip.h"
#include "DVDInputStreams/DVDInputStreamBluray.h"
#endif
#include "DVDInputStreams/DVDInputStreamFFmpeg.h"
#include "ServiceBroker.h"
#include "URL.h"
#include "Util.h"
#include "commons/Exception.h"
#include "cores/FFmpeg.h"
#include "cores/MenuType.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h" // for DVD_TIME_BASE
#include "DVDCodecs/DVDCodecUtils.h"
#include "DemuxMVC.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "filesystem/CurlFile.h"
#include "filesystem/Directory.h"
#include "filesystem/File.h"
#include "guilib/LocalizeStrings.h"
#include "libavutil/intreadwrite.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SystemClock.h"
#include "utils/AMLUtils.h"
#include "utils/AVS2Utils.h"
#include "utils/BitstreamConverter.h"
#include "utils/CavsUtils.h"
#include "utils/FontUtils.h"
#include "utils/HDRMetadataUtils.h"
#include "utils/HevcSei.h"
#include "utils/LangCodeExpander.h"
#include "utils/StereoAspect.h"
#include "utils/StreamDetails.h"
#include "utils/StreamUtils.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"
#include "cores/DataCacheCore.h"
#include "aom_integer.h"
#include "obu_util.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <tuple>
#include <utility>

#ifndef __STDC_CONSTANT_MACROS
#define __STDC_CONSTANT_MACROS
#endif
#ifndef __STDC_LIMIT_MACROS
#define __STDC_LIMIT_MACROS
#endif
#ifdef TARGET_POSIX
#include <dlfcn.h>
#include <stdint.h>
#endif

extern "C"
{
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/display.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

using namespace std::chrono_literals;

struct StereoModeConversionMap
{
  const char*          name;
  const char*          mode;
};

// we internally use the matroska string representation of stereoscopic modes.
// This struct is a conversion map to convert stereoscopic mode values
// from asf/wmv to the internally used matroska ones
static const struct StereoModeConversionMap WmvToInternalStereoModeMap[] =
{
  { "SideBySideRF",             "right_left" },
  { "SideBySideLF",             "left_right" },
  { "OverUnderRT",              "bottom_top" },
  { "OverUnderLT",              "top_bottom" },
  {}
};

namespace
{
constexpr auto READ_FRAME_TIMEOUT = 20s;

int GetNetworkBandwidthKbps()
{
  const auto component = CServiceBroker::GetSettingsComponent();
  const auto settings = component ? component->GetSettings() : nullptr;
  return settings ? settings->GetInt(CSettings::SETTING_NETWORK_BANDWIDTH) : 0;
}

const std::vector<std::string> font_mimetypes = {"application/x-truetype-font",
                                                 "application/vnd.ms-opentype",
                                                 "application/x-font-ttf",
                                                 "application/x-font", // probably incorrect
                                                 "application/font-sfnt",
                                                 "font/collection",
                                                 "font/otf",
                                                 "font/sfnt",
                                                 "font/ttf"};

bool AttachmentIsFont(const AVDictionaryEntry* dict)
{
  if (dict)
  {
    const std::string mimeType = dict->value;
    return std::find_if(font_mimetypes.begin(), font_mimetypes.end(),
                        [&mimeType](const std::string& str) { return str == mimeType; }) !=
           font_mimetypes.end();
  }
  return false;
}

constexpr uint8_t HEVC_NAL_SEI_PREFIX_TYPE = 39;
constexpr uint8_t HEVC_NAL_UNSPEC62_TYPE = 62;
constexpr unsigned int HDR_PROBE_MAX_PACKETS = 64;
constexpr unsigned int HDR_PROBE_MAX_VIDEO_PACKETS = 32;

const AVDOVIDecoderConfigurationRecord* DolbyVisionConfiguration(const AVStream& stream)
{
  const auto* sideData = av_packet_side_data_get(stream.codecpar->coded_side_data,
                                                stream.codecpar->nb_coded_side_data,
                                                AV_PKT_DATA_DOVI_CONF);
  if (!sideData || sideData->size < sizeof(AVDOVIDecoderConfigurationRecord))
    return nullptr;
  return reinterpret_cast<const AVDOVIDecoderConfigurationRecord*>(sideData->data);
}

StreamHdrType DynamicStreamHdrType(uint8_t formats,
                                  AVColorTransferCharacteristic transfer,
                                  StreamHdrType base)
{
  if (formats & STREAM_DYN_HDR_DOVI)
    return StreamHdrType::HDR_TYPE_DOLBYVISION;
  if ((formats & STREAM_DYN_HDR_HDR10PLUS) && transfer == AVCOL_TRC_SMPTE2084)
    return StreamHdrType::HDR_TYPE_HDR10PLUS;
  if ((formats & STREAM_DYN_HDR_VIVID) &&
      (transfer == AVCOL_TRC_SMPTE2084 || transfer == AVCOL_TRC_ARIB_STD_B67))
    return StreamHdrType::HDR_TYPE_HDR_VIVID;
  return base;
}

void SetVideoColors(CDemuxStreamVideo& stream,
                    const AVCodecParameters& par,
                    StreamHdrType hdrType,
                    const AVS2::StreamMeta* avs2 = nullptr)
{
  stream.colorPrimaries = par.color_primaries;
  stream.colorSpace = par.color_space;
  stream.colorTransferCharacteristic = par.color_trc;
  stream.colorRange = par.color_range;
  if (avs2 && avs2->hasSde)
  {
    if (stream.colorPrimaries == AVCOL_PRI_UNSPECIFIED)
      stream.colorPrimaries = avs2->colorPrimaries;
    if (stream.colorSpace == AVCOL_SPC_UNSPECIFIED)
      stream.colorSpace = avs2->colorSpace;
    if (stream.colorRange == AVCOL_RANGE_UNSPECIFIED)
      stream.colorRange = avs2->colorRange;
    if (stream.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED &&
        avs2->colorTransfer != AVCOL_TRC_UNSPECIFIED)
    {
      stream.colorTransferCharacteristic = avs2->colorTransfer;
      if (hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION)
      {
        if (avs2->colorTransfer == AVCOL_TRC_ARIB_STD_B67)
          hdrType = StreamHdrType::HDR_TYPE_HLG;
        else if (avs2->colorTransfer == AVCOL_TRC_SMPTE2084)
          hdrType = StreamHdrType::HDR_TYPE_HDR10;
        else
          hdrType = StreamHdrType::HDR_TYPE_NONE;
      }
    }
  }
  stream.transferInferred = false;
  stream.hdr_type =
      DynamicStreamHdrType(stream.dynamicHdrFormats, stream.colorTransferCharacteristic, hdrType);

  if (stream.hdr_type == StreamHdrType::HDR_TYPE_NONE)
  {
    const bool sdrHd = par.width > 1024 || par.height >= 600;
    if (stream.colorPrimaries == AVCOL_PRI_UNSPECIFIED)
      stream.colorPrimaries = sdrHd ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
    if (stream.colorSpace == AVCOL_SPC_UNSPECIFIED)
      stream.colorSpace = sdrHd ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    if (stream.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED)
      stream.colorTransferCharacteristic = sdrHd ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M;
    if (stream.colorRange == AVCOL_RANGE_UNSPECIFIED)
      stream.colorRange = AVCOL_RANGE_MPEG;
  }
  else if (stream.hdr_type == StreamHdrType::HDR_TYPE_HDR10PLUS ||
           stream.hdr_type == StreamHdrType::HDR_TYPE_HDR10 ||
           stream.hdr_type == StreamHdrType::HDR_TYPE_HLG)
  {
    if (stream.colorPrimaries == AVCOL_PRI_UNSPECIFIED)
      stream.colorPrimaries = AVCOL_PRI_BT2020;
    if (stream.colorSpace == AVCOL_SPC_UNSPECIFIED)
      stream.colorSpace = AVCOL_SPC_BT2020_NCL;
    if (stream.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED ||
        (stream.hdr_type == StreamHdrType::HDR_TYPE_HLG &&
         stream.colorTransferCharacteristic == AVCOL_TRC_BT2020_10))
    {
      if (stream.hdr_type == StreamHdrType::HDR_TYPE_HDR10 &&
          stream.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED)
      {
        bool confirmedPq = false;
        if (par.codec_id == AV_CODEC_ID_HEVC && par.extradata && par.extradata_size > 0)
        {
          const auto vui = CBitstreamConverter::hevc_extract_sps_vui_transfer(
              par.extradata, par.extradata_size);
          confirmedPq = vui && *vui == AVCOL_TRC_SMPTE2084;
        }
        stream.transferInferred = !confirmedPq;
      }
      stream.colorTransferCharacteristic =
          stream.hdr_type == StreamHdrType::HDR_TYPE_HLG ? AVCOL_TRC_ARIB_STD_B67
                                                        : AVCOL_TRC_SMPTE2084;
    }
    if (stream.colorRange == AVCOL_RANGE_UNSPECIFIED)
      stream.colorRange = AVCOL_RANGE_MPEG;
  }
  else if (stream.hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    if (stream.colorPrimaries == AVCOL_PRI_UNSPECIFIED)
      stream.colorPrimaries = AVCOL_PRI_BT2020;
    if (stream.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED)
      stream.colorTransferCharacteristic = AVCOL_TRC_SMPTE2084;
    if (stream.colorSpace == AVCOL_SPC_UNSPECIFIED)
      stream.colorSpace = AVCOL_SPC_BT2020_NCL;
  }
}

bool IsHvccExtradata(const uint8_t* data, size_t size, uint8_t& nalLengthSize)
{
  if (!data || size < 23 || !(data[0] || data[1] || data[2] > 1))
    return false;
  nalLengthSize = (data[21] & 0x3) + 1;
  return nalLengthSize >= 1 && nalLengthSize <= 4;
}

// Keep FFmpeg's stream parameters and the Kodi stream in agreement. ReadInternal
// compares their dimensions to detect genuine stream changes.
void CompleteAvs2Parameters(AVCodecParameters& par, const AVS2::StreamMeta& meta)
{
  if (meta.hasSeq)
  {
    if (par.width <= 0)
      par.width = meta.width;
    if (par.height <= 0)
      par.height = meta.height;
    if (par.profile == AV_PROFILE_UNKNOWN)
      par.profile = meta.profile;
    if (par.level == AV_LEVEL_UNKNOWN)
      par.level = meta.level;
  }
}

struct InitialAvs2Probe
{
  AVS2::StreamMeta meta;
  // Only extradata is owned by the stream for the whole probe. Packet pointers
  // are valid only inside the peek callback.
  AVS2::Unit extraSequence{};
  bool started{false};
  bool finished{false};

  void Inspect(const uint8_t* data, size_t size, bool extradata = false)
  {
    if (finished || (meta.hasSeq && meta.hasSde && meta.hasHdrStatic))
      return;
    AVS2::ForEachUnit(data, size, [&](const AVS2::Unit& unit)
    {
      if (finished)
        return;
      if (unit.code == 0xb0)
      {
        const bool differsFromExtradata =
            extraSequence.data && (unit.size != extraSequence.size ||
                                   std::memcmp(unit.data, extraSequence.data, unit.size) != 0);
        if (started || differsFromExtradata)
        {
          finished = true;
          return;
        }
        if (!AVS2::ParseUnit(unit, meta))
          return;
        if (extradata)
          extraSequence = unit;
        started = true;
      }
      else if (unit.code == 0xb5 && unit.size > 4 && (extradata || meta.hasSeq))
      {
        const unsigned id = unit.data[4] >> 4;
        if ((id == 2 && !meta.hasSde) || (id == 10 && !meta.hasHdrStatic))
          started |= AVS2::ParseUnit(unit, meta);
      }
      else if (AVS2::IsSequenceBoundary(unit.code))
        finished = meta.hasSeq || meta.hasSde || meta.hasHdrStatic;
      else if (unit.code <= 0xaf || unit.code == 0xb3 || unit.code == 0xb6)
        started |= meta.hasSeq;
    });
    // Containers may duplicate their configuration in the first access unit.
    if (extradata)
      started = false;
  }
};

// FFmpeg's AVS2 extract_extradata filter only terminates at a picture start.
// Live TS can deliver the sequence header separately, before the first picture.
void ExtractAvs2Sequence(AVCodecParameters& par, const AVPacket& pkt, bool& prefixClosed)
{
  if (!pkt.data || pkt.size <= 0)
    return;

  std::array<AVS2::Unit, 3> headers{}; // sequence, sequence display, mastering display
  AVS2::StreamMeta meta;
  const auto collect = [&](const uint8_t* data, size_t size, bool& closed)
  {
    bool found = false;
    bool done = false;
    AVS2::ForEachUnit(data, size, [&](const AVS2::Unit& unit)
    {
      if (done)
        return;
      if (unit.code == 0xb0)
      {
        AVS2::StreamMeta seq;
        if (found || !AVS2::ParseUnit(unit, seq))
        {
          closed = true;
          done = found;
          return;
        }
        found = true;
        closed = false;
        meta = seq;
        headers = {};
        headers[0] = unit;
      }
      else if (unit.code == 0xb5)
      {
        if (!closed && headers[0].data && AVS2::ParseUnit(unit, meta))
        {
          headers[(unit.data[4] >> 4) == 2 ? 1 : 2] = unit;
          found = true;
        }
      }
      else if (unit.code != 0xb2) // User data may separate sequence extensions.
      {
        closed = true;
        // A packet may start with a boundary from a sequence we never collected.
        done = found || !AVS2::IsSequenceBoundary(unit.code);
      }
    });
    return found;
  };
  if (par.extradata && par.extradata_size > 0)
  {
    bool extraClosed = false;
    collect(par.extradata, static_cast<size_t>(par.extradata_size), extraClosed);
    prefixClosed |= extraClosed;
  }
  if (!collect(pkt.data, static_cast<size_t>(pkt.size), prefixClosed) || !headers[0].data)
    return;

  const size_t size = headers[0].size + headers[1].size + headers[2].size;
  if (par.extradata && static_cast<size_t>(par.extradata_size) == size)
  {
    size_t offset = 0;
    bool same = true;
    for (const auto& header : headers)
    {
      if (header.size && std::memcmp(par.extradata + offset, header.data, header.size) != 0)
        same = false;
      offset += header.size;
    }
    if (same)
      return;
  }

  // AVCodecParameters owns this padded buffer until reset or avformat_close_input.
  uint8_t* copy = static_cast<uint8_t*>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
  if (!copy)
    return;
  size_t offset = 0;
  for (const auto& header : headers)
  {
    if (header.size)
    {
      std::memcpy(copy + offset, header.data, header.size);
      offset += header.size;
    }
  }
  av_freep(&par.extradata);
  par.extradata = copy;
  par.extradata_size = static_cast<int>(size);
  CompleteAvs2Parameters(par, meta);
}

void CompleteCavsParameters(AVCodecParameters& par, const CAVS::StreamMeta& meta)
{
  if (!meta.hasSeq)
    return;
  if (par.width <= 0)
    par.width = meta.width;
  if (par.height <= 0)
    par.height = meta.height;
  if (par.profile == AV_PROFILE_UNKNOWN)
    par.profile = meta.profile;
  if (par.level == AV_LEVEL_UNKNOWN)
    par.level = meta.level;
  if (par.framerate.num <= 0 || par.framerate.den <= 0)
  {
    const auto [num, den] = CAVS::FrameRate(meta.frameRateCode);
    if (num > 0 && den > 0)
      par.framerate = {num, den};
  }
  if (meta.progressiveSequence)
    par.field_order = AV_FIELD_PROGRESSIVE;
  else if (meta.hasPic &&
           (par.field_order == AV_FIELD_UNKNOWN || par.field_order == AV_FIELD_PROGRESSIVE))
    par.field_order = meta.fieldOrder;
}

void ApplyCavsFrameRate(CDemuxStreamVideo& stream,
                       const AVCodecParameters& par,
                       const CAVS::StreamMeta& meta,
                       bool preferSeqRate)
{
  const auto [seqNum, seqDen] = CAVS::FrameRate(meta.frameRateCode);
  stream.interlaced = par.field_order == AV_FIELD_TT || par.field_order == AV_FIELD_BB ||
                      par.field_order == AV_FIELD_TB || par.field_order == AV_FIELD_BT;
  stream.bInterlaced = stream.interlaced && par.width <= 1920 && par.height <= 1088;
  stream.bFpsRateDoubled = false;

  if (seqNum > 0 && (preferSeqRate || stream.iFpsRate <= 0 || stream.iFpsScale <= 0))
  {
    stream.iFpsRate = seqNum;
    stream.iFpsScale = seqDen;
  }
  if (!stream.bInterlaced)
    return;

  // The sequence rate counts coded pictures. The AML driver emits each field
  // separately, independently of the container's time base or reported rate.
  if (seqNum > 0)
  {
    stream.iFpsRate = seqNum * 2;
    stream.iFpsScale = seqDen;
    stream.bFpsRateDoubled = true;
  }
  else if (stream.iFpsRate > 0 && stream.iFpsScale > 0)
  {
    const double fps = static_cast<double>(stream.iFpsRate) / stream.iFpsScale;
    if (fps >= 23.0 && fps <= 32.0 && stream.iFpsRate <= INT_MAX / 2)
    {
      stream.iFpsRate *= 2;
      stream.bFpsRateDoubled = true;
    }
    else if (fps > 46.0 && fps <= 61.0)
      stream.bFpsRateDoubled = true;
  }
}

void ApplyCavsColors(CDemuxStreamVideo& stream,
                    const AVCodecParameters& par,
                    const CAVS::StreamMeta& meta)
{
  if (!meta.hasSde)
    return;
  if (par.color_primaries == AVCOL_PRI_UNSPECIFIED &&
      meta.colorPrimaries != AVCOL_PRI_UNSPECIFIED)
    stream.colorPrimaries = meta.colorPrimaries;
  if (par.color_space == AVCOL_SPC_UNSPECIFIED && meta.colorSpace != AVCOL_SPC_UNSPECIFIED)
    stream.colorSpace = meta.colorSpace;
  if (par.color_trc == AVCOL_TRC_UNSPECIFIED && meta.colorTransfer != AVCOL_TRC_UNSPECIFIED)
    stream.colorTransferCharacteristic = meta.colorTransfer;
  if (par.color_range == AVCOL_RANGE_UNSPECIFIED && meta.colorRange != AVCOL_RANGE_UNSPECIFIED)
    stream.colorRange = meta.colorRange;
}

struct InitialCavsProbe
{
  CAVS::StreamMeta meta;
  bool started{false};
  bool finished{false};

  void Inspect(const uint8_t* data, size_t size, bool extradata = false)
  {
    if (finished)
      return;
    CAVS::ForEachUnit(data, size, [&](const CAVS::Unit& unit)
    {
      if (finished)
        return;
      if (unit.code == 0xb0)
      {
        CAVS::StreamMeta seq;
        if (unit.size > CAVS::MAX_HEADER_BYTES || !CAVS::ParseUnit(unit, seq))
        {
          if (meta.hasSeq)
            finished = true;
          return;
        }
        if (extradata)
        {
          if (!meta.hasSeq)
            meta = seq;
          return;
        }
        if (started)
        {
          if (!CAVS::SameSequenceConfig(seq, meta))
            finished = true;
          return;
        }
        if (!CAVS::SameSequenceConfig(seq, meta))
          meta = seq;
        started = true;
      }
      else if (unit.code == 0xb5 && meta.hasSeq && (!extradata || !meta.hasSde) && unit.size > 4 &&
               unit.size <= CAVS::MAX_HEADER_BYTES && (unit.data[4] >> 4) == 2)
      {
        CAVS::ParseUnit(unit, meta);
      }
      else if (CAVS::IsPicture(unit) && meta.hasSeq)
      {
        if (const auto pic = CAVS::ParsePicture(unit, meta))
        {
          CAVS::ObservePicture(meta, *pic);
          if (!extradata && (meta.progressiveSequence || meta.fieldOrder != AV_FIELD_PROGRESSIVE))
            finished = true;
        }
      }
      else if (unit.code == 0xb1 && meta.hasSeq)
        finished = true;
    });
  }
};

CAVS::StreamMeta ExtractCavsSequence(AVCodecParameters& par,
                                    const AVPacket& pkt,
                                    bool updateExtradata = true)
{
  CAVS::StreamMeta meta;
  if (!pkt.data || pkt.size <= 0)
    return meta;

  std::array<CAVS::Unit, 2> headers{}; // sequence, sequence display extension
  const auto collect = [&](const uint8_t* data, size_t size)
  {
    bool found = false;
    bool seenSequence = false;
    bool headerDone = false;
    CAVS::ForEachUnit(data, size, [&](const CAVS::Unit& unit)
    {
      if (headerDone)
        return;
      if (unit.code == 0xb0)
      {
        CAVS::StreamMeta seq;
        if (seenSequence || unit.size > CAVS::MAX_HEADER_BYTES || !CAVS::ParseUnit(unit, seq))
        {
          headerDone = headers[0].data != nullptr;
          return;
        }
        found = true;
        seenSequence = true;
        if (!CAVS::SameSequenceConfig(seq, meta))
        {
          meta = seq;
          headers[1] = {};
        }
        headers[0] = unit;
      }
      else if (headers[0].data && unit.code == 0xb5 && unit.size > 4 &&
               (unit.data[4] >> 4) == 2 && CAVS::ParseUnit(unit, meta))
      {
        headers[1] = unit;
        found = true;
      }
      if (CAVS::IsPicture(unit))
      {
        if (const auto pic = CAVS::ParsePicture(unit, meta))
          CAVS::ObservePicture(meta, *pic);
        headerDone = true;
      }
      else if (unit.code == 0xb1)
        headerDone = true;
    });
    return found;
  };
  if (par.extradata && par.extradata_size > 0)
    collect(par.extradata, static_cast<size_t>(par.extradata_size));
  if (!updateExtradata && par.field_order == AV_FIELD_PROGRESSIVE && meta.progressiveSequence)
    return meta;
  const bool foundHeader = collect(pkt.data, static_cast<size_t>(pkt.size));
  CompleteCavsParameters(par, meta);
  if (!updateExtradata || !foundHeader || !headers[0].data)
    return meta;

  const size_t size = headers[0].size + headers[1].size;
  if (par.extradata && static_cast<size_t>(par.extradata_size) == size)
  {
    size_t offset = 0;
    bool same = true;
    for (const auto& header : headers)
    {
      if (header.size && std::memcmp(par.extradata + offset, header.data, header.size) != 0)
        same = false;
      offset += header.size;
    }
    if (same)
      return meta;
  }

  uint8_t* copy = static_cast<uint8_t*>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
  if (!copy)
    return meta;
  size_t offset = 0;
  for (const auto& header : headers)
  {
    if (header.size)
    {
      std::memcpy(copy + offset, header.data, header.size);
      offset += header.size;
    }
  }
  av_freep(&par.extradata);
  par.extradata = copy;
  par.extradata_size = static_cast<int>(size);
  return meta;
}

uint8_t InspectT35HdrFormats(const uint8_t* data, size_t size)
{
  if (size >= 8 && data[0] == 0xb5 && AV_RB16(data + 1) == 0x003c &&
      AV_RB16(data + 3) == 0x0001 && data[5] == 4 && data[6] <= 1)
    return STREAM_DYN_HDR_HDR10PLUS;
  if (size >= 12 && data[0] == 0x26 && AV_RB16(data + 1) == 0x0004 &&
      (AV_RB16(data + 3) == 0x0005 || AV_RB16(data + 3) == 0x0006) &&
      data[5] >= 1 && data[5] <= 7)
    return STREAM_DYN_HDR_VIVID;
  return 0;
}

uint8_t InspectAv1PacketHdrFormats(const uint8_t* data, size_t size)
{
  uint8_t formats = 0;
  while (size > 0)
  {
    ObuHeader header{};
    size_t payloadSize;
    size_t headerSize;
    if (aom_read_obu_header_and_size(data, size, 0, &header, &payloadSize, &headerSize) !=
            AOM_CODEC_OK ||
        headerSize == 0 || headerSize > size || payloadSize > size - headerSize)
      break;

    if (header.type == OBU_METADATA)
    {
      const uint8_t* payload = data + headerSize;
      uint64_t type;
      size_t typeSize;
      if (aom_uleb_decode(payload, payloadSize, &type, &typeSize) == 0 &&
          type == OBU_METADATA_TYPE_ITUT_T35 && typeSize <= payloadSize)
      {
        payload += typeSize;
        const size_t sizeT35 = payloadSize - typeSize;
        formats |= InspectT35HdrFormats(payload, sizeT35);
        if (sizeT35 >= 34 && payload[0] == 0xb5 &&
            AV_RB16(payload + 1) == 0x003b && AV_RB16(payload + 3) == 0 &&
            AV_RB16(payload + 5) == 0x0800)
          formats |= STREAM_DYN_HDR_DOVI;
      }
    }

    const size_t obuSize = headerSize + payloadSize;
    data += obuSize;
    size -= obuSize;
  }
  return formats;
}

struct HevcPacketHdrProbeResult
{
  uint8_t formats{0};
  bool hasHlgAtc{false};
  std::optional<MasteringDisplayColourVolume> mdcv;
  std::optional<ContentLightLevel> cll;
};

HevcPacketHdrProbeResult InspectHevcPacketHdrMetadata(const uint8_t* data,
                                                     size_t size,
                                                     uint8_t nalLengthSize)
{
  HevcPacketHdrProbeResult result;
  std::vector<uint8_t> seiBuf;
  std::vector<CHevcSei> seiMessages;
  const auto inspectNal = [&](const uint8_t* nal, size_t len)
  {
    if (len < 3 || (nal[0] & 0x80) || (nal[1] & 7) == 0)
      return;

    const uint8_t nalType = (nal[0] >> 1) & 0x3f;
    if (nalType == HEVC_NAL_UNSPEC62_TYPE)
      result.formats |= STREAM_DYN_HDR_DOVI;
    else if (nalType == HEVC_NAL_SEI_PREFIX_TYPE)
    {
      const auto meta = CHevcSei::ExtractMetadata(nal, len, seiBuf, seiMessages);
      for (const auto& sei : seiMessages)
      {
        if (sei.m_payloadType == 4 && sei.m_payloadOffset <= seiBuf.size() &&
            sei.m_payloadSize <= seiBuf.size() - sei.m_payloadOffset)
          result.formats |=
              InspectT35HdrFormats(seiBuf.data() + sei.m_payloadOffset, sei.m_payloadSize);
      }
      result.hasHlgAtc |= meta.alternativeTransferCharacteristics == AVCOL_TRC_ARIB_STD_B67;
      if (!result.mdcv && meta.masteringDisplayColourVolume)
        result.mdcv = meta.masteringDisplayColourVolume;
      if (!result.cll && meta.contentLightLevel)
        result.cll = meta.contentLightLevel;
    }
  };

  const uint8_t* const end = data + size;
  if (nalLengthSize)
  {
    while (static_cast<size_t>(end - data) > nalLengthSize)
    {
      uint32_t nalSize = 0;
      for (uint8_t i = 0; i < nalLengthSize; ++i)
        nalSize = (nalSize << 8) | data[i];
      data += nalLengthSize;
      if (nalSize == 0 || nalSize > static_cast<size_t>(end - data))
        break;
      inspectNal(data, nalSize);
      data += nalSize;
    }
  }
  else
  {
    constexpr std::array<uint8_t, 3> startCode{0, 0, 1};
    const auto findStart = [end, &startCode](const uint8_t* begin) {
      return std::search(begin, end, startCode.begin(), startCode.end());
    };
    for (const uint8_t* start = findStart(data); start != end;)
    {
      const uint8_t* nal = start + startCode.size();
      start = findStart(nal);
      const uint8_t* nalEnd = start;
      while (nalEnd > nal && nalEnd[-1] == 0)
        --nalEnd;
      inspectNal(nal, nalEnd - nal);
    }
  }

  return result;
}

using AvformatPeekBufferedPacketsFn = int (*)(const AVFormatContext*,
                                              int (*)(void*, const AVPacket*),
                                              void*);

AvformatPeekBufferedPacketsFn ResolveAvformatPeekBufferedPackets()
{
#if defined(TARGET_POSIX)
  static const AvformatPeekBufferedPacketsFn fn = []() -> AvformatPeekBufferedPacketsFn
  {
    void* sym = dlsym(RTLD_DEFAULT, "avformat_peek_buffered_packets");
    return reinterpret_cast<AvformatPeekBufferedPacketsFn>(sym);
  }();
  return fn;
#elif defined(AVFORMAT_HAS_PEEK_BUFFERED_PACKETS)
  return &avformat_peek_buffered_packets;
#else
  return nullptr;
#endif
}
} // namespace

std::string CDemuxStreamAudioFFmpeg::GetStreamName()
{
  if (!m_stream)
    return "";
  if (!m_description.empty())
    return m_description;
  else
    return CDemuxStream::GetStreamName();
}

std::string CDemuxStreamSubtitleFFmpeg::GetStreamName()
{
  if (!m_stream)
    return "";
  if (!m_description.empty())
    return m_description;
  else
    return CDemuxStream::GetStreamName();
}

std::string CDemuxStreamVideoFFmpeg::GetStreamName()
{
  if (!m_stream)
    return "";
  if (!m_description.empty())
    return m_description;
  else
    return CDemuxStream::GetStreamName();
}

CDemuxParserFFmpeg::~CDemuxParserFFmpeg()
{
  if (m_codecCtx)
    avcodec_free_context(&m_codecCtx);
  if (m_parserCtx)
  {
    av_parser_close(m_parserCtx);
    m_parserCtx = nullptr;
  }
}

static int interrupt_cb(void* ctx)
{
  auto demuxer = static_cast<CDVDDemuxFFmpeg*>(ctx);
  if (demuxer && demuxer->Aborted())
    return 1;
  return 0;
}


////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////
/*
static int dvd_file_open(URLContext* h, const char* filename, int flags)
{
  return -1;
}
*/

static int dvd_file_read(void* h, uint8_t* buf, int size)
{
  if (interrupt_cb(h))
    return AVERROR_EXIT;

  CDVDDemuxFFmpeg* demuxer = static_cast<CDVDDemuxFFmpeg*>(h);
  if (demuxer->m_brokenFileDetected)
    return AVERROR_EOF;

  const int len = demuxer->ReadInput(buf, size);
  return len == 0 ? AVERROR_EOF : len;
}

int CDVDDemuxFFmpeg::ReadInput(uint8_t* buffer, int size)
{
  const int len = m_pInput->Read(buffer, size);
  if (len <= 0)
    return Aborted() ? AVERROR_EXIT : len;

#ifdef HAVE_LIBBLURAY
  if (m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
  {
    auto& bluray = static_cast<CDVDInputStreamBluray&>(*m_pInput);
    uint32_t clipEpoch;
    auto clip = bluray.GetPipClip(clipEpoch);
    double offset = 0;
    if (clip)
    {
      int generation;
      double previous;
      bluray.GetSeamTimeOffsets(generation, offset, previous);
    }
    if (m_pipInputSpans.empty() ? !!clip
                               : m_pipInputSpans.back().clip != clip ||
                                     (clip && m_pipInputSpans.back().seamOffset != offset))
    {
      // libbluray splits reads at PlayItem boundaries. Its byte input is unseekable,
      // so this is the start of this span in FFmpeg's AVIO byte coordinate system.
      m_pipInputSpans.push_back({m_sourceReadBytes, std::move(clip), offset});
    }
    if (clipEpoch != (m_blurayClipSpans.empty() ? 0 : m_blurayClipSpans.back().clipEpoch))
      m_blurayClipSpans.push_back({m_sourceReadBytes, clipEpoch});
  }
#endif

  m_sourceReadBytes += len;
  if (m_frameReadStartBytes < 0)
    return Aborted() ? AVERROR_EXIT : len;

  // The input has advanced. Dropping these bytes or interrupting the next read
  // can truncate a partial PES. Allow time to finish the packet, but don't keep
  // extending the deadline if FFmpeg scans a broken stream without returning.
  if (m_sourceReadBytes - m_frameReadStartBytes <= BROKEN_SOURCE_MIN_SCAN_BYTES)
    m_timeout.Set(READ_FRAME_TIMEOUT);

  return IsAbortRequested() ? AVERROR_EXIT : len;
}

void CDVDDemuxFFmpeg::MarkBroken()
{
  m_brokenFileDetected = true;
}
/*
static int dvd_file_write(URLContext* h, uint8_t* buf, int size)
{
  return -1;
}
*/
static int64_t dvd_file_seek(void* h, int64_t pos, int whence)
{
  if (interrupt_cb(h))
    return AVERROR_EXIT;

  std::shared_ptr<CDVDInputStream> pInputStream = static_cast<CDVDDemuxFFmpeg*>(h)->m_pInput;
  if (whence == AVSEEK_SIZE)
    return pInputStream->GetLength();
  else
    return pInputStream->Seek(pos, whence & ~AVSEEK_FORCE);
}

////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////

CDVDDemuxFFmpeg::CDVDDemuxFFmpeg() : CDVDDemux()
{
  m_pFormatContext = nullptr;
  m_ioContext = nullptr;
  m_currentPts = DVD_NOPTS_VALUE;
  m_bMatroska = false;
  m_bAVI = false;
  m_bSup = false;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_program = UINT_MAX;
  m_pkt.result = -1;
  memset(&m_pkt.pkt, 0, sizeof(AVPacket));
  m_streaminfo = true; /* set to true if we want to look for streams before playback */
  m_checkTransportStream = false;
  m_dtsAtDisplayTime = DVD_NOPTS_VALUE;
}

CDVDDemuxFFmpeg::~CDVDDemuxFFmpeg()
{
  Dispose();
  ff_flush_avutil_log_buffers();
}

bool CDVDDemuxFFmpeg::IsAbortRequested() const
{
  return m_aborted.load(std::memory_order_relaxed) || (m_pInput && m_pInput->Aborted());
}

bool CDVDDemuxFFmpeg::Aborted() const
{
  return IsAbortRequested() || m_timeout.IsTimePast();
}

bool CDVDDemuxFFmpeg::Open(const std::shared_ptr<CDVDInputStream>& pInput, bool streaminfo, bool fileinfo)
{
  const AVInputFormat* iformat = nullptr;
  std::string strFile;
  m_streaminfo = streaminfo;
  m_currentPts = DVD_NOPTS_VALUE;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_program = UINT_MAX;
  m_seekToKeyFrame = false;
  m_brokenFileDetected = false;
  m_sourceReadBytes = 0;

  const AVIOInterruptCB int_cb = { interrupt_cb, this };

  if (!pInput)
    return false;

  m_pInput = pInput;
  if (IsAbortRequested())
  {
    Dispose();
    return false;
  }
  m_menuInterface = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInput);
  strFile = m_pInput->GetFileName();

  m_editionIndex = -1;
  const CVariant editionProp(m_pInput->GetProperty("mkv_edition"));
  if (!editionProp.isNull())
  {
    m_editionIndex = static_cast<int>(editionProp.asInteger());
    logComponentM(LOGDEBUG, LOGVIDEO, "MKV edition {} requested via input stream property",
                  m_editionIndex);
  }

  if (m_pInput->GetContent().length() > 0)
  {
    std::string content = m_pInput->GetContent();
    StringUtils::ToLower(content);

    /* check if we can get a hint from content */
    if (content.compare("video/x-vobsub") == 0)
      iformat = av_find_input_format("mpeg");
    else if (content.compare("video/x-dvd-mpeg") == 0)
      iformat = av_find_input_format("mpeg");
    else if (content.compare("video/mp2t") == 0)
      iformat = av_find_input_format("mpegts");
    else if (content.compare("multipart/x-mixed-replace") == 0)
      iformat = av_find_input_format("mjpeg");
  }

  m_pFormatContext = avformat_alloc_context();
  if (!m_pFormatContext)
  {
    Dispose();
    return false;
  }
  m_pFormatContext->interrupt_callback = int_cb;

  // try to abort after 30 seconds
  m_timeout.Set(30s);

  AVDictionary* options = nullptr;
  const auto failOpen = [&] {
    av_dict_free(&options);
    Dispose();
    return false;
  };
  const auto openInput = [&](const std::string& path) {
    if (Aborted())
      return AVERROR_EXIT;

    // FFmpeg frees the format context after a failed open, including a failed mmsh attempt.
    if (!m_pFormatContext)
    {
      m_pFormatContext = avformat_alloc_context();
      if (!m_pFormatContext)
        return AVERROR(ENOMEM);
      m_pFormatContext->interrupt_callback = int_cb;
    }

    const int result = avformat_open_input(&m_pFormatContext, path.c_str(), iformat, &options);
    return Aborted() ? AVERROR_EXIT : result;
  };

  if (m_pInput->IsStreamType(DVDSTREAM_TYPE_FFMPEG))
  {
    // special stream type that makes avformat handle file opening
    // allows internal ffmpeg protocols to be used
    options = GetFFMpegOptionsFromInput();
    if (m_editionIndex >= 0)
      av_dict_set_int(&options, "edition", m_editionIndex, 0);

    CURL url = m_pInput->GetURL();
    const bool isMms = url.IsProtocol("mms");

    int result = -1;
    if (isMms)
    {
      // try mmsh, then mmst
      url.SetProtocol("mmsh");
      url.SetProtocolOptions("");
      result = openInput(url.Get());
      if (result == AVERROR_EXIT)
        return failOpen();
      if (result < 0)
      {
        url.SetProtocol("mmst");
        strFile = url.Get();
      }
    }
    else if (url.IsProtocol("tcp"))
    {
      result = openInput(url.Get());
      if (result == AVERROR_EXIT)
        return failOpen();
      if (result < 0)
      {
        CLog::Log(LOGDEBUG, "Error, could not open file {}", CURL::GetRedacted(url.Get()));
        return failOpen();
      }
      strFile = url.Get();
    }
    else if (url.IsProtocol("udp") || url.IsProtocol("rtp"))
    {
      std::string strURL = url.Get();
      CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Open() UDP/RTP Original URL '{}'", strURL);
      size_t found = strURL.find("://");
      if (found != std::string::npos)
      {
        size_t start = found + 3;
        found = strURL.find('@');

        if (found != std::string::npos && found > start)
        {
          // sourceip found
          std::string strSourceIp = strURL.substr(start, found - start);

          strFile = strURL.substr(0, start);
          strFile += strURL.substr(found);
          if (strFile.back() == '/')
            strFile.pop_back();
          strFile += "?sources=";
          strFile += strSourceIp;
          CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Open() UDP/RTP URL '{}'", strFile);
        }
      }
    }
    if (result < 0)
    {
      const bool loadAllVariants = isMms || !m_pInput->GetProperty("program").isNull();
      av_dict_set_int(&options, "load_all_variants", loadAllVariants, 0);
      if (!loadAllVariants)
      {
        const int64_t maxBandwidth = std::max(0, GetNetworkBandwidthKbps()) * 1000LL;
        av_dict_set_int(&options, "max_bandwidth", maxBandwidth, 0);
      }

      result = openInput(strFile);
      if (!loadAllVariants && result < 0 && result != AVERROR_EXIT && !Aborted())
      {
        av_dict_free(&options);
        options = GetFFMpegOptionsFromInput();
        if (m_editionIndex >= 0)
          av_dict_set_int(&options, "edition", m_editionIndex, 0);
        av_dict_set_int(&options, "load_all_variants", 1, 0);
        result = openInput(strFile);
      }
      if (result < 0)
      {
        CLog::Log(LOGDEBUG, "Error, could not open file {}", CURL::GetRedacted(strFile));
        return failOpen();
      }
    }
  }
  else
  {
    bool seekable = true;
    if (m_pInput->Seek(0, SEEK_POSSIBLE) == 0)
    {
      seekable = false;
    }
    int bufferSize = 4096;
    int blockSize = m_pInput->GetBlockSize();

    if (blockSize > 1 && seekable) // non seakable input streams are not supposed to set block size
      bufferSize = blockSize;

    auto buffer = (unsigned char*)av_malloc(bufferSize);
    if (!buffer)
      return failOpen();

    m_ioContext = avio_alloc_context(buffer, bufferSize, 0, this, dvd_file_read, nullptr, dvd_file_seek);
    if (!m_ioContext)
    {
      av_free(buffer);
      return failOpen();
    }

    if (blockSize > 1 && seekable)
      m_ioContext->max_packet_size = bufferSize;

    if (!seekable)
      m_ioContext->seekable = 0;

    std::string content = m_pInput->GetContent();
    StringUtils::ToLower(content);
    if (StringUtils::StartsWith(content, "audio/l16"))
      iformat = av_find_input_format("s16be");

    if (iformat == nullptr)
    {
      // let ffmpeg decide which demuxer we have to open
      if (IsAbortRequested())
        return failOpen();

      av_probe_input_buffer(m_ioContext, &iformat, strFile.c_str(), NULL, 0, 0);
      if (IsAbortRequested())
        return failOpen();

      if (!iformat)
      {
        std::string content = m_pInput->GetContent();

        /* check if we can get a hint from content */
        if (content.compare("audio/aacp") == 0)
          iformat = av_find_input_format("aac");
        else if (content.compare("audio/aac") == 0)
          iformat = av_find_input_format("aac");
        else if (content.compare("video/flv") == 0)
          iformat = av_find_input_format("flv");
        else if (content.compare("video/x-flv") == 0)
          iformat = av_find_input_format("flv");
      }

      if (!iformat)
      {
        CLog::Log(LOGERROR, "{} - error probing input format, {}", __FUNCTION__,
                  CURL::GetRedacted(strFile));
        return failOpen();
      }
      else
      {
        if (iformat->name)
          CLog::Log(LOGDEBUG, "{} - probing detected format [{}]", __FUNCTION__, iformat->name);
        else
          CLog::Log(LOGDEBUG, "{} - probing detected unnamed format", __FUNCTION__);
      }
    }


    if (IsAbortRequested())
      return failOpen();

    m_pFormatContext->pb = m_ioContext;
    m_pFormatContext->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (iformat->name && (strcmp(iformat->name, "mp3") == 0 || strcmp(iformat->name, "mp2") == 0))
    {
      CLog::Log(LOGDEBUG, "{} - setting usetoc to 0 for accurate VBR MP3 seek", __FUNCTION__);
      av_dict_set(&options, "usetoc", "0", 0);
    }

    if (StringUtils::StartsWith(content, "audio/l16"))
    {
      int channels = 2;
      int samplerate = 44100;
      GetL16Parameters(channels, samplerate);
      av_dict_set_int(&options, "channels", channels, 0);
      av_dict_set_int(&options, "sample_rate", samplerate, 0);
    }

    if (m_editionIndex >= 0)
      av_dict_set_int(&options, "edition", m_editionIndex, 0);

    const int result = openInput(strFile);
    if (result == AVERROR_EXIT)
      return failOpen();
    if (result < 0)
    {
      CLog::Log(LOGERROR, "{} - Error, could not open file {}", __FUNCTION__,
                CURL::GetRedacted(strFile));
      return failOpen();
    }
  }
  av_dict_free(&options);

  // Avoid detecting framerate if advancedsettings.xml says so
  if (CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoFpsDetect == 0)
      m_pFormatContext->fps_probe_size = 0;

  // analyse very short to speed up mjpeg playback start
  if (iformat && (strcmp(iformat->name, "mjpeg") == 0) && m_ioContext->seekable == 0)
    av_opt_set_int(m_pFormatContext, "analyzeduration", 500000, 0);

  bool skipCreateStreams = false;
  bool isBluray = pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY);

  // increase probesize for mpegts streams only
  if (iformat && strcmp(iformat->name, "mpegts") == 0)
    av_opt_set_int(m_pFormatContext, "probesize", 10000000, 0); // double ffmpeg default

  // this should never happen. Log it to inform about the error.
  if (m_pFormatContext->nb_streams > 0 && m_pFormatContext->streams == nullptr)
  {
    CLog::LogF(LOGERROR, "Detected number of streams is greater than zero but AVStream array is "
                         "empty. Please report this bug.");
  }

  // don't re-open mpegts streams with hevc encoding as the params are not correctly detected again
  if (iformat && (strcmp(iformat->name, "mpegts") == 0) && !fileinfo && !isBluray &&
      m_pFormatContext->nb_streams > 0)
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      if (m_pFormatContext->streams[i])
      {
        if (m_pFormatContext->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
            m_pFormatContext->streams[i]->codecpar->codec_id != AV_CODEC_ID_HEVC)
        {
          av_opt_set_int(m_pFormatContext, "analyzeduration", 2000000, 0);
          m_checkTransportStream = true;
          skipCreateStreams = true;
          break;
        }
      }
    }
  }
  else if (!iformat || (strcmp(iformat->name, "mpegts") != 0))
  {
    m_streaminfo = true;
  }
  else if ((strcmp(iformat->name, "mpegts") == 0) && m_pFormatContext->nb_streams > 0)
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      if (m_pFormatContext->streams[i])
      {
        if (m_pFormatContext->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
            m_pFormatContext->streams[i]->codecpar->codec_id == AV_CODEC_ID_HEVC)
        {
          m_streaminfo = true;
          break;
        }
      }
    }
  }

  // we need to know if this is matroska, avi or sup later
  m_bMatroska = strncmp(m_pFormatContext->iformat->name, "matroska", 8) == 0;	// for "matroska.webm"
  m_bAVI = strcmp(m_pFormatContext->iformat->name, "avi") == 0;
  m_bSup = strcmp(m_pFormatContext->iformat->name, "sup") == 0;

  if (m_streaminfo)
  {
    /* to speed up dvd switches, only analyse very short */
    if (m_pInput->IsStreamType(DVDSTREAM_TYPE_DVD))
      av_opt_set_int(m_pFormatContext, "analyzeduration", 500000, 0);

#ifdef HAVE_LIBBLURAY
    // ffmpeg takes a PG size only from a display set and reads on to the probesize for one, and
    // estimates a video frame rate over 20 frames; the play item states both
    if (isBluray)
    {
      const auto bluray{std::static_pointer_cast<CDVDInputStreamBluray>(m_pInput)};
      for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
      {
        AVStream* st = m_pFormatContext->streams[i];
        int rate = 0;
        int scale = 0;
        if (st->codecpar->codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE && st->codecpar->width == 0)
          bluray->GetDemuxerGraphicsPlane(st->id, st->codecpar->width, st->codecpar->height);
        else if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && st->r_frame_rate.num == 0 &&
                 st->avg_frame_rate.num == 0 && bluray->GetDemuxerFrameRate(st->id, rate, scale))
          st->r_frame_rate = st->avg_frame_rate = AVRational{rate, scale};
      }
    }
#endif

    CLog::Log(LOGDEBUG, "{} - avformat_find_stream_info starting", __FUNCTION__);
    if (IsAbortRequested())
      return failOpen();

    const int iErr = avformat_find_stream_info(m_pFormatContext, nullptr);
    if (IsAbortRequested())
      return failOpen();

    if (iErr < 0)
    {
      CLog::Log(LOGWARNING, "could not find codec parameters for {}", CURL::GetRedacted(strFile));
      if (m_pInput->IsStreamType(DVDSTREAM_TYPE_DVD) ||
          m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY) ||
          (m_pFormatContext->nb_streams == 1 &&
           m_pFormatContext->streams[0]->codecpar->codec_id == AV_CODEC_ID_AC3) ||
          m_checkTransportStream)
      {
        // special case, our codecs can still handle it.
      }
      else
      {
        Dispose();
        return false;
      }
    }
    CLog::Log(LOGDEBUG, "{} - avformat_find_stream_info finished", __FUNCTION__);

    // print some extra information
    av_dump_format(m_pFormatContext, 0, CURL::GetRedacted(strFile).c_str(), 0);

    if (m_checkTransportStream)
    {
      // make sure we start video with an i-frame
      ResetVideoStreams();
    }
  }
  else
  {
    m_program = 0;
    m_checkTransportStream = true;
    skipCreateStreams = true;
  }

  // reset any timeout
  m_timeout.SetInfinite();

  // if format can be nonblocking, let's use that
  m_pFormatContext->flags |= AVFMT_FLAG_NONBLOCK;

  // select the correct program if requested
  m_initialProgramNumber = UINT_MAX;
  CVariant programProp(pInput->GetProperty("program"));
  if (!programProp.isNull())
    m_initialProgramNumber = static_cast<int>(programProp.asInteger());

  // in case of mpegts and we have not seen pat/pmt, defer creation of streams
  if (!skipCreateStreams || m_pFormatContext->nb_programs > 0)
  {
    unsigned int nProgram = UINT_MAX;
    if (m_pFormatContext->nb_programs > 0)
    {
      // select the correct program if requested
      if (m_initialProgramNumber != UINT_MAX)
      {
        for (unsigned int i = 0; i < m_pFormatContext->nb_programs; ++i)
        {
          if (m_pFormatContext->programs[i]->program_num == static_cast<int>(m_initialProgramNumber))
          {
            nProgram = i;
            m_initialProgramNumber = UINT_MAX;
            break;
          }
        }
      }
      else if (m_pFormatContext->iformat && strcmp(m_pFormatContext->iformat->name, "hls") == 0)
      {
        nProgram = HLSSelectProgram();
      }
      else
      {
        // skip programs without or empty audio/video streams
        for (unsigned int i = 0; nProgram == UINT_MAX && i < m_pFormatContext->nb_programs; i++)
        {
          for (unsigned int j = 0; j < m_pFormatContext->programs[i]->nb_stream_indexes; j++)
          {
            int idx = m_pFormatContext->programs[i]->stream_index[j];
            AVStream* st = m_pFormatContext->streams[idx];
            // Related to https://patchwork.ffmpeg.org/project/ffmpeg/patch/20210429143825.53040-1-jamrial@gmail.com/
            // has been replaced with AVSTREAM_EVENT_FLAG_NEW_PACKETS.
            if ((st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                 (st->event_flags & AVSTREAM_EVENT_FLAG_NEW_PACKETS)) ||
                (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && st->codecpar->sample_rate > 0))
            {
              nProgram = i;
              break;
            }
          }
        }
      }
    }
    CreateStreams(nProgram, !fileinfo && m_streaminfo && !m_pInput->IsRealtime());
  }
  if (IsAbortRequested())
    return failOpen();

  m_newProgram = m_program;

  // allow IsProgramChange to return true
  if (skipCreateStreams && GetNrOfStreams() == 0)
    m_program = 0;

  m_displayTime = 0;
  m_dtsAtDisplayTime = DVD_NOPTS_VALUE;
  m_startTime = 0;
  m_seekStream = -1;

  return true;
}

void CDVDDemuxFFmpeg::Dispose()
{
  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  if (m_pSSIF)
    m_pSSIF->Flush();
  m_pSSIF.reset();

  if (m_pFormatContext)
  {
    if (m_ioContext && m_pFormatContext->pb && m_pFormatContext->pb != m_ioContext)
    {
      CLog::Log(LOGWARNING, "CDVDDemuxFFmpeg::Dispose - demuxer changed our byte context behind our back, possible memleak");
      m_ioContext = m_pFormatContext->pb;
    }
    avformat_close_input(&m_pFormatContext);
  }

  if (m_ioContext)
  {
    av_free(m_ioContext->buffer);
    av_free(m_ioContext);
  }

  m_ioContext = nullptr;
  m_pFormatContext = nullptr;
  m_speed = DVD_PLAYSPEED_NORMAL;

  DisposeStreams();
  m_pipInputSpans.clear();
  m_blurayClipSpans.clear();

  m_menuInterface.reset();
  m_pInput = nullptr;
}

bool CDVDDemuxFFmpeg::Reset()
{
  if (IsAbortRequested())
    return false;

  std::shared_ptr<CDVDInputStream> pInputStream = m_pInput;
  Dispose();
  return Open(pInputStream, m_streaminfo);
}

void CDVDDemuxFFmpeg::Flush()
{
  if (m_pFormatContext)
  {
    if (m_pFormatContext->pb)
      avio_flush(m_pFormatContext->pb);
    avformat_flush(m_pFormatContext);
  }

  m_currentPts = DVD_NOPTS_VALUE;

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  m_displayTime = 0;
  m_dtsAtDisplayTime = DVD_NOPTS_VALUE;
  m_seekToKeyFrame = false;
  m_seamStreamState.clear();
  m_avs2PrefixClosed.clear();
  m_pipInputSpans.clear();
  m_blurayClipSpans.clear();

  if (m_pSSIF)
    m_pSSIF->Flush();
}

void CDVDDemuxFFmpeg::Abort()
{
  m_aborted.store(true, std::memory_order_relaxed);
}

void CDVDDemuxFFmpeg::SetSpeed(int iSpeed)
{
  if (!m_pFormatContext)
    return;

  if (m_speed == iSpeed)
    return;

  if (m_speed != DVD_PLAYSPEED_PAUSE && iSpeed == DVD_PLAYSPEED_PAUSE)
    av_read_pause(m_pFormatContext);
  else if (m_speed == DVD_PLAYSPEED_PAUSE && iSpeed != DVD_PLAYSPEED_PAUSE)
    av_read_play(m_pFormatContext);
  m_speed = iSpeed;

  int maxSmoothFF = 2;
  if (auto comp = CServiceBroker::GetSettingsComponent(); comp != nullptr)
    if (auto settings = comp->GetSettings(); settings != nullptr)
      maxSmoothFF = settings->GetInt(CSettings::SETTING_VIDEOPLAYER_MAX_SMOOTH_FF_SPEED);

  AVDiscard discard = AVDISCARD_NONE;
  if (m_speed > maxSmoothFF * DVD_PLAYSPEED_NORMAL)
    discard = AVDISCARD_NONKEY;
  else if (m_speed > 2 * DVD_PLAYSPEED_NORMAL)
    discard = AVDISCARD_BIDIR;
  else if (m_speed < DVD_PLAYSPEED_PAUSE)
    discard = AVDISCARD_NONKEY;


  for(unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    if (m_pFormatContext->streams[i])
    {
      if (m_pFormatContext->streams[i]->discard != AVDISCARD_ALL)
        m_pFormatContext->streams[i]->discard = discard;
    }
  }
}

AVDictionary* CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() const {
  const std::shared_ptr<CDVDInputStreamFFmpeg> input =
    std::dynamic_pointer_cast<CDVDInputStreamFFmpeg>(m_pInput);

  CURL url = m_pInput->GetURL();
  AVDictionary* options = nullptr;

  // For a local file we need the following protocol whitelist
  if (url.GetProtocol().empty() || url.IsProtocol("file"))
    av_dict_set(&options, "protocol_whitelist", "file,http,https,tcp,tls,crypto", 0);

  if (url.IsProtocol("http") || url.IsProtocol("https"))
  {
    std::map<std::string, std::string> protocolOptions;
    url.GetProtocolOptions(protocolOptions);
    std::string headers;
    bool hasUserAgent = false;
    bool hasCookies = false;
    for(std::map<std::string, std::string>::const_iterator it = protocolOptions.begin(); it != protocolOptions.end(); ++it)
    {
      std::string name = it->first;
      StringUtils::ToLower(name);
      const std::string &value = it->second;

      // set any of these ffmpeg options
      if (name == "seekable" || name == "reconnect" || name == "reconnect_at_eof" ||
          name == "reconnect_streamed" || name == "reconnect_delay_max" ||
          name == "icy" || name == "icy_metadata_headers" || name == "icy_metadata_packet")
      {
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding ffmpeg option '{}: {}'",
                  it->first, value);
        av_dict_set(&options, name.c_str(), value.c_str(), 0);
      }
      // map some standard http headers to the ffmpeg related options
      else if (name == "user-agent")
      {
        av_dict_set(&options, "user_agent", value.c_str(), 0);
        CLog::Log(
            LOGDEBUG,
            "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding ffmpeg option 'user_agent: {}'",
            value);
        hasUserAgent = true;
      }
      else if (name == "cookies")
      {
        // in the plural option expect multiple Set-Cookie values. They are passed \n delimited to FFMPEG
        av_dict_set(&options, "cookies", value.c_str(), 0);
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding ffmpeg option 'cookies: {}'",
                  value);
        hasCookies = true;
      }
      else if (name == "cookie")
      {
        CLog::Log(
            LOGDEBUG,
            "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding ffmpeg header value 'cookie: {}'",
            value);
        headers.append(it->first).append(": ").append(value).append("\r\n");
        hasCookies = true;
      }
      // other standard headers (see https://en.wikipedia.org/wiki/List_of_HTTP_header_fields) are appended as actual headers
      else if (name == "accept" || name == "accept-language" || name == "accept-datetime" ||
               name == "authorization" || name == "cache-control" || name == "connection" || name == "content-md5" ||
               name == "date" || name == "expect" || name == "forwarded" || name == "from" || name == "if-match" ||
               name == "if-modified-since" || name == "if-none-match" || name == "if-range" || name == "if-unmodified-since" ||
               name == "max-forwards" || name == "origin" || name == "pragma" || name == "range" || name == "referer" ||
               name == "te" || name == "upgrade" || name == "via" || name == "warning" || name == "x-requested-with" ||
               name == "dnt" || name == "x-forwarded-for" || name == "x-forwarded-host" || name == "x-forwarded-proto" ||
               name == "front-end-https" || name == "x-http-method-override" || name == "x-att-deviceid" ||
               name == "x-wap-profile" || name == "x-uidh" || name == "x-csrf-token" || name == "x-request-id" ||
               name == "x-correlation-id")
      {
        if (name == "authorization")
        {
          CLog::Log(LOGDEBUG,
                    "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding custom header option '{}: "
                    "***********'",
                    it->first);
        }
        else
        {
          CLog::Log(
              LOGDEBUG,
              "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding custom header option '{}: {}'",
              it->first, value);
        }
        headers.append(it->first).append(": ").append(value).append("\r\n");
      }
      // Any other headers that need to be sent would be user defined and should be prefixed
      // by a `!`. We mask these values so we don't log anything we shouldn't
      else if (name.length() > 0 && name[0] == '!')
      {
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() adding user custom header option "
                  "'{}: ***********'",
                  it->first);
        headers.append(it->first.substr(1)).append(": ").append(value).append("\r\n");
      }
      // for everything else we ignore the headers options if not specified above
      else
      {
        CLog::Log(LOGDEBUG,
                  "CDVDDemuxFFmpeg::GetFFMpegOptionsFromInput() ignoring header option '{}'",
                  it->first);
      }
    }
    if (!hasUserAgent)
    {
      // set default xbmc user-agent.
      av_dict_set(&options, "user_agent", CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_userAgent.c_str(), 0);
    }

    if (!headers.empty())
      av_dict_set(&options, "headers", headers.c_str(), 0);

    if (!hasCookies)
    {
      std::string cookies;
      if (XFILE::CCurlFile::GetCookies(url, cookies))
        av_dict_set(&options, "cookies", cookies.c_str(), 0);
    }
  }

  if (input)
  {
    const std::string host = input->GetProxyHost();
    if (!host.empty() && input->GetProxyType() == "http")
    {
      std::ostringstream urlStream;

      const uint16_t port = input->GetProxyPort();
      const std::string user = input->GetProxyUser();
      const std::string password = input->GetProxyPassword();

      urlStream << "http://";

      if (!user.empty()) {
        urlStream << user;
        if (!password.empty())
          urlStream << ":" << password;
        urlStream << "@";
      }

      urlStream << host << ':' << port;

      av_dict_set(&options, "http_proxy", urlStream.str().c_str(), 0);
    }

    // rtsp options
    if (url.IsProtocol("rtsp"))
    {
      CVariant transportProp{m_pInput->GetProperty("rtsp_transport")};
      if (!transportProp.isNull() &&
          (transportProp == "tcp" || transportProp == "udp" || transportProp == "udp_multicast"))
      {
        CLog::LogF(LOGDEBUG, "GetFFMpegOptionsFromInput() Forcing rtsp transport protocol to '{}'",
                   transportProp.asString());
        av_dict_set(&options, "rtsp_transport", transportProp.asString().c_str(), 0);
      }
    }

    // rtmp options
    if (url.IsProtocol("rtmp")  || url.IsProtocol("rtmpt")  ||
        url.IsProtocol("rtmpe") || url.IsProtocol("rtmpte") ||
        url.IsProtocol("rtmps"))
    {
      static const std::map<std::string,std::string> optionmap =
      {{{"SWFPlayer", "rtmp_swfurl"},
        {"swfplayer", "rtmp_swfurl"},
        {"PageURL", "rtmp_pageurl"},
        {"pageurl", "rtmp_pageurl"},
        {"PlayPath", "rtmp_playpath"},
        {"playpath", "rtmp_playpath"},
        {"TcUrl",    "rtmp_tcurl"},
        {"tcurl",    "rtmp_tcurl"},
        {"IsLive",   "rtmp_live"},
        {"islive",   "rtmp_live"},
        {"swfurl",   "rtmp_swfurl"},
        {"swfvfy",   "rtmp_swfverify"},
      }};

      for (const auto& it : optionmap)
      {
        if (input->GetItem().HasProperty(it.first))
        {
          av_dict_set(&options, it.second.c_str(),
                      input->GetItem().GetProperty(it.first).asString().c_str(),0);
        }
      }

      CURL tmpUrl = url;
      std::vector<std::string> opts = StringUtils::Split(tmpUrl.Get(), " ");
      if (opts.size() > 1) // inline rtmp options
      {
        std::string swfurl;
        bool swfvfy=false;
        for (size_t i = 1; i < opts.size(); ++i)
        {
          std::vector<std::string> value = StringUtils::Split(opts[i], "=", 2);
          StringUtils::ToLower(value[0]);
          auto it = optionmap.find(value[0]);
          if (it != optionmap.end())
          {
            if (value[0] == "swfurl" || value[0] == "SWFPlayer")
              swfurl = value[1];
            if (value[0] == "swfvfy" && (value[1] == "true" || value[1] == "1"))
              swfvfy = true;
            else
              av_dict_set(&options, it->second.c_str(), value[1].c_str(), 0);
          }
          if (swfvfy)
            av_dict_set(&options, "rtmp_swfverify", swfurl.c_str(), 0);
        }
        tmpUrl = CURL(opts.front());
      }
    }
  }

  return options;
}

void CDVDDemuxFFmpeg::ApplySeamTimeOffset(DemuxPacket* pPacket, const AVPacket& source)
{
  if (m_pSSIF)
    return;

  int generation = 0;
  double current = 0.0;
  double previous = 0.0;
  if (!m_menuInterface || !m_menuInterface->GetSeamTimeOffsets(generation, current, previous))
    return;

  const int streamIndex = source.stream_index;
  SeamStreamState& state = m_seamStreamState[streamIndex];
  const double raw = pPacket->dts != DVD_NOPTS_VALUE ? pPacket->dts : pPacket->pts;
  double use = current;

#ifdef HAVE_LIBBLURAY
  const AVStream* stream = m_pFormatContext->streams[streamIndex];
  if (!m_pipInputSpans.empty() && stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
  {
    // MPEG-TS records the position after reading the first TS packet of the PES.
    // A packet ending exactly at the next span's start still belongs to the old clip.
    if (source.pos >= 0)
      state.position = std::max<int64_t>(0, source.pos - 1);

    const auto next = std::upper_bound(
        m_pipInputSpans.begin(), m_pipInputSpans.end(), state.position,
        [](int64_t pos, const PipInputSpan& span) { return pos < span.position; });
    // The parser can emit several access units from one PES. Later units can have no position.
    const auto& span = next == m_pipInputSpans.begin() ? m_pipInputSpans.front()
                                                     : *std::prev(next);
    if ((state.position < 0 || state.position >= span.position) && span.clip &&
        span.clip->HasSecondaryVideo(stream->id))
    {
      pPacket->m_blurayPipClip = span.clip;
      use = span.seamOffset;
    }
  }

  // Resolve the PES origin by byte position even when probing has read into the next clip.
  if (!m_blurayClipSpans.empty() && source.pos > 0 && source.pos <= m_sourceReadBytes &&
      source.dts != AV_NOPTS_VALUE && !(source.flags & (AV_PKT_FLAG_CORRUPT | AV_PKT_FLAG_DISCARD)) &&
      stream->codecpar->codec_id == AV_CODEC_ID_HEVC &&
      (stream->id == HDMV_PID_VIDEO || stream->id == HDMV_PID_VIDEO_EL))
  {
    const auto next = std::upper_bound(
        m_blurayClipSpans.begin(), m_blurayClipSpans.end(), source.pos - 1,
        [](int64_t pos, const BlurayClipSpan& span) { return pos < span.position; });
    if (next != m_blurayClipSpans.begin())
      pPacket->m_blurayClipEpoch = std::prev(next)->clipEpoch;
  }
#endif

  if (!pPacket->m_blurayPipClip && state.generation != generation)
  {
    if (raw == DVD_NOPTS_VALUE)
      use = previous;
    else if (state.lastCorrected == DVD_NOPTS_VALUE || generation - state.generation > 1)
      state.generation = generation;
    else
    {
      const double distNew = std::fabs(raw + current * DVD_TIME_BASE - state.lastCorrected);
      const double distOld = std::fabs(raw + previous * DVD_TIME_BASE - state.lastCorrected);
      if (distNew <= distOld)
      {
        state.generation = generation;
        logComponentM(LOGDEBUG, LOGBLURAY,
                      "CDVDDemuxFFmpeg::ApplySeamTimeOffset - stream {} crossed seam gen {}, "
                      "offset {:.3f}s",
                      streamIndex, generation, current);
      }
      else
        use = previous;
    }
  }

  const double offset = use * DVD_TIME_BASE;
  pPacket->m_seamTimeOffset = offset;
  if (pPacket->dts != DVD_NOPTS_VALUE)
    pPacket->dts += offset;
  if (pPacket->pts != DVD_NOPTS_VALUE)
    pPacket->pts += offset;

  if (pPacket->dts != DVD_NOPTS_VALUE)
    state.lastCorrected = pPacket->dts;
  else if (pPacket->pts != DVD_NOPTS_VALUE)
    state.lastCorrected = pPacket->pts;
}

double CDVDDemuxFFmpeg::ConvertTimestamp(int64_t pts, int den, int num) const {
  if (pts == AV_NOPTS_VALUE)
    return DVD_NOPTS_VALUE;

  // do calculations in floats as they can easily overflow otherwise
  // we don't care for having a completely exact timestamp anyway
  double timestamp = static_cast<double>(pts) * num / den;
  double starttime = 0.0;

  if ((!m_menuInterface || m_menuInterface->GetSupportedMenuType() != MenuType::NATIVE) &&
      m_pFormatContext->start_time != static_cast<int64_t>(AV_NOPTS_VALUE))
  {
    starttime = static_cast<double>(m_pFormatContext->start_time) / AV_TIME_BASE;
  }

  if (m_checkTransportStream)
    starttime = m_startTime;

  if (!m_bSup)
  {
    if (timestamp > starttime || m_checkTransportStream)
      timestamp -= starttime;
    // allow for largest possible difference in pts and dts for a single packet
    else if (timestamp + 0.5 > starttime)
      timestamp = 0;
  }

  if (den <= 1000000)
    return static_cast<double>((static_cast<int64_t>(round(timestamp * den / num)) * num * DVD_TIME_BASE) / den);
  else
    return timestamp * DVD_TIME_BASE;
}

DemuxPacket* CDVDDemuxFFmpeg::ReadInternal(bool keep)
{
  DemuxPacket* pPacket = nullptr;
  // on some cases where the received packet is invalid we will need to return an empty packet (0 length) otherwise the main loop (in CVideoPlayer)
  // would consider this the end of stream and stop.
  bool bReturnEmpty = false;
  if (m_brokenFileDetected)
    return nullptr;
  {
    std::lock_guard lock(m_critSection); // open lock scope

    if (m_pFormatContext)
    {
      // assume we are not eof
      if (m_pFormatContext->pb)
        m_pFormatContext->pb->eof_reached = 0;

      // check for saved packet after a program change
      if (m_pkt.result < 0)
      {
        // keep track if ffmpeg doesn't always set these
        m_pkt.pkt.size = 0;
        m_pkt.pkt.data = nullptr;

        m_frameReadStartBytes = m_sourceReadBytes;
        m_timeout.Set(READ_FRAME_TIMEOUT);
        m_pkt.result = av_read_frame(m_pFormatContext, &m_pkt.pkt);
        m_timeout.SetInfinite();
        m_frameReadStartBytes = -1;
      }

      if (m_pkt.result == AVERROR(EINTR) || m_pkt.result == AVERROR(EAGAIN))
      {
        // timeout, probably no real error, return empty packet
        bReturnEmpty = true;
      }
      else if (m_pkt.result == AVERROR_EOF)
      {
      }
      else if (m_pkt.result < 0)
      {
        Flush();
      }
      // check size and stream index for being in a valid range
      else if (m_pkt.pkt.size < 0 || m_pkt.pkt.stream_index < 0 ||
               m_pkt.pkt.stream_index >= (int)m_pFormatContext->nb_streams)
      {
        // XXX, in some cases ffmpeg returns a negative packet size
        if (m_pFormatContext->pb && !m_pFormatContext->pb->eof_reached)
        {
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::Read() no valid packet");
          bReturnEmpty = true;
          Flush();
        }
        else
          CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::Read() returned invalid packet and eof reached");

        m_pkt.result = -1;
        av_packet_unref(&m_pkt.pkt);
      }
      else
      {
        ParsePacket(&m_pkt.pkt);

        if (IsProgramChange())
        {
          CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::Read() stream change");
          av_dump_format(m_pFormatContext, 0, CURL::GetRedacted(m_pInput->GetFileName()).c_str(),
                         0);

          // update streams
          CreateStreams(m_program, m_streaminfo && !m_pInput->IsRealtime());

          pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);
          pPacket->iStreamId = DMX_SPECIALID_STREAMCHANGE;
          pPacket->demuxerId = m_demuxerId;

          return pPacket;
        }

        AVStream* stream = m_pFormatContext->streams[m_pkt.pkt.stream_index];

        const bool cavsPreroll = stream->codecpar->codec_id == AV_CODEC_ID_CAVS &&
                                 stream->codecpar->extradata &&
                                 m_pkt.pkt.pts == AV_NOPTS_VALUE &&
                                 m_pkt.pkt.dts == AV_NOPTS_VALUE;
        if (IsTransportStreamReady() || cavsPreroll)
        {
          // libavformat is confused by the interleaved SSIF.
          if ((!m_pSSIF || m_pSSIF->IsBluRay()) && m_program != UINT_MAX)
          {
            /* check so packet belongs to selected program */
            for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes;
                 i++)
            {
              if (m_pkt.pkt.stream_index ==
                  (int)m_pFormatContext->programs[m_program]->stream_index[i])
              {
                pPacket = CDVDDemuxUtils::AllocateDemuxPacket(m_pkt.pkt.size);
                break;
              }
            }

            if (!pPacket)
              bReturnEmpty = true;
          }
          else
            pPacket = CDVDDemuxUtils::AllocateDemuxPacket(m_pkt.pkt.size);
        }
        else
        {
          // ParsePacket may have collected an untimestamped sequence extension.
          if (stream->codecpar->codec_id == AV_CODEC_ID_AVS2 &&
              m_pkt.pkt.dts == AV_NOPTS_VALUE &&
              stream->codecpar->extradata && stream->codecpar->extradata_size > 0)
          {
            const auto* current = GetStream(stream->index);
            const size_t size = static_cast<size_t>(stream->codecpar->extradata_size);
            if (current && (current->extraData.GetSize() != size ||
                            std::memcmp(current->extraData.GetData(), stream->codecpar->extradata,
                                        size) != 0) &&
                AddStream(stream->index))
            {
              if (!keep)
              {
                m_pkt.result = -1;
                av_packet_unref(&m_pkt.pkt);
              }
              pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);
              pPacket->iStreamId = DMX_SPECIALID_STREAMCHANGE;
              pPacket->demuxerId = m_demuxerId;
              return pPacket;
            }
          }
          bReturnEmpty = true;
        }

        if (pPacket)
        {
          if (m_bAVI && stream->codecpar && stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
          {
            // AVI's always have borked pts, specially if m_pFormatContext->flags includes
            // AVFMT_FLAG_GENPTS so always use dts
            m_pkt.pkt.pts = AV_NOPTS_VALUE;
          }

          // copy contents into our own packet
          pPacket->iSize = m_pkt.pkt.size;

          // maybe we can avoid a memcpy here by detecting where pkt.destruct is pointing too?
          if (m_pkt.pkt.data)
            memcpy(pPacket->pData, m_pkt.pkt.data, pPacket->iSize);

          pPacket->pts =
              ConvertTimestamp(m_pkt.pkt.pts, stream->time_base.den, stream->time_base.num);
          pPacket->dts =
              ConvertTimestamp(m_pkt.pkt.dts, stream->time_base.den, stream->time_base.num);
          pPacket->duration = DVD_SEC_TO_TIME((double)m_pkt.pkt.duration * stream->time_base.num /
                                              stream->time_base.den);
          pPacket->m_keyFrame = (m_pkt.pkt.flags & AV_PKT_FLAG_KEY) != 0;

          ApplySeamTimeOffset(pPacket, m_pkt.pkt);

          CDVDDemuxUtils::StoreSideData(pPacket, &m_pkt.pkt);

          CDVDInputStream::IDisplayTime* inputStream = m_pInput->GetIDisplayTime();
          if (inputStream)
          {
            int dispTime = inputStream->GetTime();
            if (m_displayTime != dispTime)
            {
              m_displayTime = dispTime;
              if (pPacket->dts != DVD_NOPTS_VALUE)
              {
                m_dtsAtDisplayTime = pPacket->dts;
              }
            }
            if (m_dtsAtDisplayTime != DVD_NOPTS_VALUE && pPacket->dts != DVD_NOPTS_VALUE)
            {
              pPacket->dispTime = m_displayTime;
              pPacket->dispTime += DVD_TIME_TO_MSEC(pPacket->dts - m_dtsAtDisplayTime);
            }
          }

          // used to guess streamlength
          if (pPacket->dts != DVD_NOPTS_VALUE &&
              (pPacket->dts > m_currentPts || m_currentPts == DVD_NOPTS_VALUE))
            m_currentPts = pPacket->dts;
          else if (pPacket->pts != DVD_NOPTS_VALUE &&
              (pPacket->pts > m_currentPts || m_currentPts == DVD_NOPTS_VALUE))
            m_currentPts = pPacket->pts;

          // store internal id until we know the continuous id presented to player
          // the stream might not have been created yet
          pPacket->iStreamId = m_pkt.pkt.stream_index;
        }
        if (!keep)
        {
          m_pkt.result = -1;
          av_packet_unref(&m_pkt.pkt);
        }
      }
    }
  } // end of lock scope
  if (bReturnEmpty && !pPacket)
    pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);

  if (!pPacket)
    return nullptr;

  // check streams, can we make this a bit more simple?
  if (pPacket->iStreamId >= 0)
  {
    CDemuxStream* stream = GetStream(pPacket->iStreamId);
    if (!stream ||
        stream->pPrivate != m_pFormatContext->streams[pPacket->iStreamId] ||
        stream->codec != m_pFormatContext->streams[pPacket->iStreamId]->codecpar->codec_id)
    {
      // content has changed, or stream did not yet exist
      stream = AddStream(pPacket->iStreamId);
    }
    // we already check for a valid m_streams[pPacket->iStreamId] above
    else if (stream->type == STREAM_AUDIO)
    {
      auto audiostream = dynamic_cast<CDemuxStreamAudioFFmpeg*>(stream);
      int codecparChannels =
          m_pFormatContext->streams[pPacket->iStreamId]->codecpar->ch_layout.nb_channels;
      if (audiostream && (audiostream->iChannels != codecparChannels ||
                          audiostream->iSampleRate !=
                              m_pFormatContext->streams[pPacket->iStreamId]->codecpar->sample_rate))
      {
        // content has changed
        stream = AddStream(pPacket->iStreamId);
      }
    }
    else if (stream->type == STREAM_VIDEO)
    {
      if (static_cast<CDemuxStreamVideo*>(stream)->iWidth != m_pFormatContext->streams[pPacket->iStreamId]->codecpar->width ||
          static_cast<CDemuxStreamVideo*>(stream)->iHeight != m_pFormatContext->streams[pPacket->iStreamId]->codecpar->height ||
      (stream->disabled && stream->extraData.GetSize() != static_cast<unsigned int>(m_pFormatContext->streams[pPacket->iStreamId]->codecpar->extradata_size)))
      {
        // content has changed
        stream = AddStream(pPacket->iStreamId);
      }
      if (stream && stream->codec == AV_CODEC_ID_H264)
        pPacket->recoveryPoint = m_seekToKeyFrame;
      m_seekToKeyFrame = false;

      if (stream && m_dv_feed_enhancement && !pPacket->m_blurayPipClip)
      {
        const auto base = m_dv_base_for_enhancement.find(stream->uniqueId);
        if (base != m_dv_base_for_enhancement.end())
        {
          pPacket->isDualStream = true;
          pPacket->isELPackage = true;
          pPacket->m_doviBaseStreamId = base->second;
        }
        else
          pPacket->isDualStream = FindDolbyVisionEnhancementLayer(stream->uniqueId) >= 0;
      }
    }
    if (stream && m_pSSIF)
    {
      pPacket = m_pSSIF->AddPacket(pPacket);
      if (stream->type == STREAM_DATA && stream->codec == AV_CODEC_ID_H264_MVC && pPacket->iSize)
        stream = GetStream(pPacket->iStreamId);
    }
    if (!stream)
    {
      CDVDDemuxUtils::FreeDemuxPacket(pPacket);
      pPacket = CDVDDemuxUtils::AllocateDemuxPacket(0);
      return pPacket;
    }

    pPacket->iStreamId = stream->uniqueId;
    pPacket->demuxerId = m_demuxerId;
  }
  return pPacket;
}

DemuxPacket* CDVDDemuxFFmpeg::Read()
{
  return ReadInternal(false);
}

bool CDVDDemuxFFmpeg::SeekTime(double time, bool backwards, double* startpts)
{
  bool hitEnd = false;

  if (!m_pInput)
    return false;

  if (time < 0)
  {
    time = 0;
    hitEnd = true;
  }

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  CDVDInputStream::IPosTime* ist = m_pInput->GetIPosTime();
  if (ist)
  {
    if (!ist->PosTime(static_cast<int>(time)))
      return false;

    if (startpts)
      *startpts = DVD_NOPTS_VALUE;

    Flush();

    return true;
  }
  else if (m_pSSIF)
    m_pSSIF->Flush();

  if (!m_pInput->Seek(0, SEEK_POSSIBLE) &&
      !m_pInput->IsStreamType(DVDSTREAM_TYPE_FFMPEG))
  {
    CLog::Log(LOGDEBUG, "{} - input stream reports it is not seekable", __FUNCTION__);
    return false;
  }

  int64_t seek_pts = (int64_t)time * (AV_TIME_BASE / 1000);
  bool ismp3 = m_pFormatContext->iformat && (strcmp(m_pFormatContext->iformat->name, "mp3") == 0);

  if (m_checkTransportStream)
  {
    XbmcThreads::EndTime<> timer(1000ms);

    while (!IsTransportStreamReady())
    {
      DemuxPacket* pkt = Read();
      if (pkt)
        CDVDDemuxUtils::FreeDemuxPacket(pkt);
      else
        KODI::TIME::Sleep(10ms);
      m_pkt.result = -1;
      av_packet_unref(&m_pkt.pkt);

      if (m_pSSIF)
        m_pSSIF->Flush();

      if (timer.IsTimePast())
      {
        CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::{} - Timed out waiting for video to be ready",
                  __FUNCTION__);
        return false;
      }
    }

    AVStream* st = m_pFormatContext->streams[m_seekStream];
    seek_pts = av_rescale(static_cast<int64_t>(m_startTime + time / 1000), st->time_base.den,
                          st->time_base.num);
  }
  else if (m_pFormatContext->start_time != (int64_t)AV_NOPTS_VALUE && !ismp3 && !m_bSup)
    seek_pts += m_pFormatContext->start_time;

  int ret;
  {
    std::lock_guard lock(m_critSection);

    const bool detectBroken =
        CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
            CSettings::SETTING_COREELEC_AMLOGIC_DETECT_BROKEN_FILES);
    const int64_t seekReadBytesStart = m_sourceReadBytes;
    if (detectBroken)
      m_timeout.Set(15s);

    ret = av_seek_frame(m_pFormatContext, m_seekStream, seek_pts, backwards ? AVSEEK_FLAG_BACKWARD : 0);

    if (detectBroken)
      m_timeout.SetInfinite();

    if (ret == AVERROR_EXIT && detectBroken)
    {
      if (m_sourceReadBytes - seekReadBytesStart >= BROKEN_SOURCE_MIN_SCAN_BYTES)
      {
        logM(LOGERROR, "av_seek_frame did not complete within 15s while scanning the source; treating it as broken");
        m_brokenFileDetected = true;
        CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning,
                                              g_localizeStrings.Get(60628), g_localizeStrings.Get(60629),
                                              TOAST_DISPLAY_TIME * 2);
      }
      else
      {
        logM(LOGWARNING, "av_seek_frame did not complete within 15s but made no read progress; treating as stalled I/O, not a broken file");
      }
    }

    if (ret < 0)
    {
      int64_t starttime = m_pFormatContext->start_time;
      if (m_checkTransportStream)
      {
        AVStream* st = m_pFormatContext->streams[m_seekStream];
        starttime =
            av_rescale(static_cast<int64_t>(m_startTime), st->time_base.num, st->time_base.den);
      }

      // demuxer can return failure, if seeking behind eof
      if (m_pFormatContext->duration &&
          seek_pts >= (m_pFormatContext->duration + starttime))
      {
        logM(LOGDEBUG, "seek target is behind EOF");

        if (m_pInput->IsRealtime())
          ret = 0;
      }
      else if (m_pInput->IsEOF())
        ret = 0;
    }

    if (ret >= 0)
    {
      if (!(m_pFormatContext->iformat->flags & AVFMT_NOTIMESTAMPS))
        m_seekToKeyFrame = true;
      m_currentPts = DVD_NOPTS_VALUE;
    }
  }

  if (ret >= 0)
  {
    XbmcThreads::EndTime<> timer(1000ms);
    while (m_currentPts == DVD_NOPTS_VALUE && !timer.IsTimePast())
    {
      m_pkt.result = -1;
      av_packet_unref(&m_pkt.pkt);

      DemuxPacket* pkt = ReadInternal(true);
      if (!pkt)
      {
        KODI::TIME::Sleep(10ms);
        continue;
      }
      CDVDDemuxUtils::FreeDemuxPacket(pkt);
    }
  }

  if (m_currentPts == DVD_NOPTS_VALUE)
    CLog::Log(LOGDEBUG, "{} - unknown position after seek", __FUNCTION__);
  else
    logComponentM(LOGDEBUG, LOGVIDEO, "seek ended up on time {}",
              (int)(m_currentPts / DVD_TIME_BASE * 1000));

  // in this case the start time is requested time
  if (startpts)
    *startpts = DVD_MSEC_TO_TIME(time);

  if (ret >= 0)
  {
    if (!hitEnd)
      return true;
    else
      return false;
  }
  else
    return false;

}

bool CDVDDemuxFFmpeg::SeekByte(int64_t pos)
{
  std::lock_guard lock(m_critSection);

  int ret = av_seek_frame(m_pFormatContext, -1, pos, AVSEEK_FLAG_BYTE);

  if (ret >= 0)
    m_currentPts = DVD_NOPTS_VALUE;

  m_pkt.result = -1;
  av_packet_unref(&m_pkt.pkt);

  return (ret >= 0);
}

int CDVDDemuxFFmpeg::GetStreamLength()
{
  if (!m_pFormatContext)
    return 0;

  if (m_pFormatContext->duration < 0 ||
      m_pFormatContext->duration == AV_NOPTS_VALUE)
    return 0;

  return (int)(m_pFormatContext->duration / (AV_TIME_BASE / 1000));
}

/**
 * @brief Finds stream based on unique id
 */
CDemuxStream* CDVDDemuxFFmpeg::GetStream(int iStreamId) const
{
  auto it = m_streams.find(iStreamId);
  if (it != m_streams.end())
    return it->second;

  return nullptr;
}

std::vector<CDemuxStream*> CDVDDemuxFFmpeg::GetStreams() const
{
  std::vector<CDemuxStream*> streams;

  streams.reserve(m_streams.size());
  for (const auto& [id, stream] : m_streams)
  {
    if (m_dv_base_for_enhancement.find(id) == m_dv_base_for_enhancement.end())
      streams.push_back(stream);
  }

  return streams;
}

int CDVDDemuxFFmpeg::GetNrOfStreams() const
{
  return static_cast<int>(std::count_if(
      m_streams.begin(), m_streams.end(), [this](const auto& item) {
        return m_dv_base_for_enhancement.find(item.first) == m_dv_base_for_enhancement.end();
      }));
}

int CDVDDemuxFFmpeg::GetPrograms(std::vector<ProgramInfo>& programs)
{
  programs.clear();
  if (!m_pFormatContext || m_pFormatContext->nb_programs <= 1)
    return 0;

  for (unsigned int i = 0; i < m_pFormatContext->nb_programs; i++)
  {
    std::ostringstream os;
    ProgramInfo prog;
    prog.id = i;
    os << i;
    prog.name = os.str();
    if (i == m_program)
      prog.playing = true;

    if (!m_pFormatContext->programs[i]->metadata)
      continue;

    AVDictionaryEntry* tag = av_dict_get(m_pFormatContext->programs[i]->metadata, "", nullptr, AV_DICT_IGNORE_SUFFIX);
    while (tag)
    {
      os << " - " << tag->key << ": " << tag->value;
      tag = av_dict_get(m_pFormatContext->programs[i]->metadata, "", tag, AV_DICT_IGNORE_SUFFIX);
    }
    prog.name = os.str();
    programs.push_back(prog);
  }
  return static_cast<int>(programs.size());
}

void CDVDDemuxFFmpeg::SetProgram(int progId)
{
  m_newProgram = progId;
}

double CDVDDemuxFFmpeg::SelectAspect(AVStream* st, bool& forced) const {
  // trust matroska container
  if (m_bMatroska && st->sample_aspect_ratio.num != 0)
  {
    forced = true;
    const double dar = av_q2d(st->sample_aspect_ratio);
    AVDictionaryEntry* entry = av_dict_get(st->metadata, "stereo_mode", nullptr, 0);
    if (entry && st->codecpar->width > 0 && st->codecpar->height > 0)
    {
      const std::string_view stereoMode(entry->value);
      const double frameAspect =
          static_cast<double>(st->codecpar->width) / st->codecpar->height;
      const double displayAspect =
          dar / StereoAspect::MatroskaSampleAspectFactor(stereoMode) * frameAspect;
      return StereoAspect::PerEyeAspect(stereoMode, st->codecpar->width, st->codecpar->height,
                                        displayAspect) /
             frameAspect;
    }
    return dar;
  }

  /* if stream aspect is 1:1 or 0:0 use codec aspect */
  if ((st->sample_aspect_ratio.den == 1 || st->sample_aspect_ratio.den == 0) &&
     (st->sample_aspect_ratio.num == 1 || st->sample_aspect_ratio.num == 0) &&
      st->codecpar->sample_aspect_ratio.num != 0)
  {
    forced = false;
    return av_q2d(st->codecpar->sample_aspect_ratio);
  }

  if (st->sample_aspect_ratio.num != 0)
  {
    forced = true;
    return av_q2d(st->sample_aspect_ratio);
  }

  forced = false;
  return 0.0;
}

void CDVDDemuxFFmpeg::CreateStreams(unsigned int program, bool probeDynamicHdr)
{
  DisposeStreams();

  // add the ffmpeg streams to our own stream map
  if (m_pFormatContext->nb_programs)
  {
    // check if desired program is available
    if (program < m_pFormatContext->nb_programs)
    {
      m_program = program;
      m_streamsInProgram = m_pFormatContext->programs[program]->nb_stream_indexes;
      m_pFormatContext->programs[program]->discard = AVDISCARD_NONE;
    }
    else
      m_program = UINT_MAX;

    // look for first non empty stream and discard nonselected programs
    for (unsigned int i = 0; i < m_pFormatContext->nb_programs; i++)
    {
      if (m_program == UINT_MAX && m_pFormatContext->programs[i]->nb_stream_indexes > 0)
      {
        m_program = i;
      }

      if (i != m_program)
        m_pFormatContext->programs[i]->discard = AVDISCARD_ALL;
    }
    if (m_program != UINT_MAX)
    {
      auto* selected = m_pFormatContext->programs[m_program];
      selected->discard = AVDISCARD_NONE;
      for (unsigned int i = 0; i < selected->nb_stream_indexes; ++i)
        m_pFormatContext->streams[selected->stream_index[i]]->discard = AVDISCARD_NONE;
      FindDolbyVisionLayers();

      // add streams from selected program
      for (unsigned int i = 0; i < selected->nb_stream_indexes; ++i)
        AddStream(selected->stream_index[i]);

      // discard all unneeded streams
      for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
      {
        m_pFormatContext->streams[i]->discard = AVDISCARD_NONE;
        if (GetStream(i) == nullptr)
          m_pFormatContext->streams[i]->discard = AVDISCARD_ALL;
      }
    }
  }
  else
    m_program = UINT_MAX;

  // if there were no programs or they were all empty, add all streams
  if (m_program == UINT_MAX)
  {
    FindDolbyVisionLayers();
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
      AddStream(i);
  }

  if (probeDynamicHdr && !m_pSSIF)
    ProbeInitialHdrMetadata();
  ComputePreferredVideoStream();
}

void CDVDDemuxFFmpeg::ComputePreferredVideoStream()
{
  m_dv_preferred_video_stream = -1;

  if (!aml_dolby_vision_enabled())
    return;

  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  if (!settings)
    return;

  const int first = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_1);
  const int second = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_2);
  if (first < 1 || first > 3 || second < 1 || second > 3 || first == second)
    return;
  const std::array<int, 3> priorities{first, second, 6 - first - second};
  const auto rank = [&priorities](uint8_t formats) {
    for (size_t i = 0; i < priorities.size(); ++i)
    {
      if (formats & (1U << (priorities[i] - 1)))
        return i;
    }
    return priorities.size();
  };

#ifdef HAVE_LIBBLURAY
  const auto bluray = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInput);
#endif
  int videoStreams = 0;
  int preferred = -1;
  size_t bestRank = priorities.size();
  bool bestDefault = false;
  for (const auto& [index, stream] : m_streams)
  {
    if (stream->type != STREAM_VIDEO || stream->disabled ||
        m_dv_base_for_enhancement.find(index) != m_dv_base_for_enhancement.end())
      continue;

    const AVStream* avStream = m_pFormatContext->streams[index];
    if (avStream->disposition & AV_DISPOSITION_ATTACHED_PIC)
      continue;
#ifdef HAVE_LIBBLURAY
    if (bluray && bluray->IsSecondaryVideo(avStream->id))
      continue;
#endif

    ++videoStreams;
    const size_t trackRank = rank(static_cast<const CDemuxStreamVideo*>(stream)->dynamicHdrFormats);
    const bool isDefault = (avStream->disposition & AV_DISPOSITION_DEFAULT) != 0;
    if (trackRank < bestRank || (trackRank == bestRank && !bestDefault && isDefault))
    {
      preferred = index;
      bestRank = trackRank;
      bestDefault = isDefault;
    }
  }

  if (videoStreams >= 2 && bestRank < priorities.size())
  {
    m_dv_preferred_video_stream = preferred;
    logM(LOGDEBUG, "preferring video stream {} for the configured HDR format",
         m_dv_preferred_video_stream);
  }
}

void CDVDDemuxFFmpeg::DisposeStreams()
{
  std::map<int, CDemuxStream*>::iterator it;
  for(it = m_streams.begin(); it != m_streams.end(); ++it)
    delete it->second;
  m_streams.clear();
  m_dv_base_for_enhancement.clear();
  m_dv_preferred_video_stream = -1;
  m_parsers.clear();
  m_avs2PrefixClosed.clear();
  m_seamStreamState.clear();
}

CDemuxStream* CDVDDemuxFFmpeg::AddStream(int streamIdx)
{
  AVStream* pStream = m_pFormatContext->streams[streamIdx];
  const auto base = m_dv_base_for_enhancement.find(streamIdx);
  if (base != m_dv_base_for_enhancement.end() &&
      (!m_dv_feed_enhancement || base->second < 0))
    return nullptr;
  if (pStream && pStream->discard != AVDISCARD_ALL)
  {
    // Video (mp4) from GoPro cameras can have a 'meta' track used for a file repair containing
    // 'fdsc' data, this is also called the SOS track.
    if (pStream->codecpar->codec_tag == MKTAG('f','d','s','c'))
    {
      CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding fdsc stream");
      pStream->discard = AVDISCARD_ALL;
      return nullptr;
    }

    // FFmpeg adds the image attachments as video streams
    if ((pStream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0)
    {
      CLog::LogF(LOGDEBUG, "discarding image attachment");
      pStream->discard = AVDISCARD_ALL;
      return nullptr;
    }

#ifdef HAVE_LIBBLURAY
    // UHD BD have a secondary video stream called by Dolby as enhancement layer. A player
    // decodes it only where the stream table of the play item lists it.
    if (pStream->id == HDMV_PID_VIDEO_EL && m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
    {
      const bool dvEnabled = aml_dolby_vision_enabled();
      if (!dvEnabled ||
          !static_cast<CDVDInputStreamBluray*>(m_pInput.get())->ListsEnhancementLayer(pStream->id))
      {
        CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding Dolby Vision stream ({})",
                  dvEnabled ? "not in the play item" : "disabled");
        pStream->discard = AVDISCARD_ALL;
        return nullptr;
      }
    }
#endif

    CDemuxStream* stream = nullptr;

    switch (pStream->codecpar->codec_type)
    {
      case AVMEDIA_TYPE_AUDIO:
      {
        auto st = new CDemuxStreamAudioFFmpeg(pStream);
        stream = st;
        int codecparChannels = pStream->codecpar->ch_layout.nb_channels;
        int codecparChannelLayout = pStream->codecpar->ch_layout.u.mask;
        st->iChannels = codecparChannels;
        st->iChannelLayout = codecparChannelLayout;
        st->iSampleRate = pStream->codecpar->sample_rate;
        st->iBlockAlign = pStream->codecpar->block_align;
        st->iBitRate = static_cast<int>(pStream->codecpar->bit_rate);
        st->iBitsPerSample = pStream->codecpar->bits_per_raw_sample;
        char buf[32] = {};
        // https://github.com/FFmpeg/FFmpeg/blob/6ccc3989d15/doc/APIchanges#L50-L53
        AVChannelLayout layout = {};
        av_channel_layout_from_mask(&layout, st->iChannelLayout);
        av_channel_layout_describe(&layout, buf, sizeof(buf));
        av_channel_layout_uninit(&layout);
        st->m_channelLayoutName = buf;
        if (st->iBitsPerSample == 0)
          st->iBitsPerSample = pStream->codecpar->bits_per_coded_sample;

        if (st->iBitRate == 0)
          if (auto tag = av_dict_get(pStream->metadata, "BPS", nullptr, 0))
            st->iBitRate = std::stoi(tag->value);

        if (av_dict_get(pStream->metadata, "title", nullptr, 0))
          st->m_description = av_dict_get(pStream->metadata, "title", nullptr, 0)->value;

        break;
      }
      case AVMEDIA_TYPE_VIDEO:
      {
        if (pStream->codecpar->codec_id == AV_CODEC_ID_H264_MVC)
        {
          stream = new CDemuxStream();
          stream->type = STREAM_DATA;
          stream->disabled = true;
          pStream->codecpar->codec_type = AVMEDIA_TYPE_DATA;
          break;
        }
        InitialAvs2Probe avs2;
        const auto& avs2Meta = avs2.meta;
        if (pStream->codecpar->codec_id == AV_CODEC_ID_AVS2 && pStream->codecpar->extradata_size > 0)
        {
          avs2.Inspect(pStream->codecpar->extradata, pStream->codecpar->extradata_size);
          CompleteAvs2Parameters(*pStream->codecpar, avs2Meta);
        }
        InitialCavsProbe cavs;
        const auto& cavsMeta = cavs.meta;
        if (pStream->codecpar->codec_id == AV_CODEC_ID_CAVS && pStream->codecpar->extradata_size > 0)
        {
          cavs.Inspect(pStream->codecpar->extradata, pStream->codecpar->extradata_size, true);
          CompleteCavsParameters(*pStream->codecpar, cavsMeta);
        }
        auto st = new CDemuxStreamVideoFFmpeg(pStream);
        float fps = 0;
        stream = st;
        if (strcmp(m_pFormatContext->iformat->name, "flv") == 0)
          st->bVFR = true;
        else
          st->bVFR = false;

        const bool rawNoTimestamps =
            pStream->codecpar->codec_id == AV_CODEC_ID_CAVS &&
            (m_pFormatContext->iformat->flags & AVFMT_NOTIMESTAMPS) != 0;

        // never trust pts in avi files with h264, or raw ES without container timestamps.
        if ((m_bAVI &&
             (pStream->codecpar->codec_id == AV_CODEC_ID_H264 ||
              pStream->codecpar->codec_id == AV_CODEC_ID_H264_MVC)) ||
            rawNoTimestamps)
          st->bPTSInvalid = true;

        AVRational r_frame_rate = pStream->r_frame_rate;
        CLog::Log(LOGDEBUG, "DVDDemuxFFmpeg::{} - fps:{:d}/{:d} tbr:{:d}/{:d} tbn:{:d}/{:d}", __FUNCTION__,
            pStream->avg_frame_rate.num, pStream->avg_frame_rate.den, r_frame_rate.num, r_frame_rate.den,
            pStream->time_base.den, pStream->time_base.num);

        st->bUnknownIP = false;
        st->bInterlaced = false;
        st->iFpsRate  = 0;
        st->iFpsScale = 0;

        if (rawNoTimestamps && r_frame_rate.num > 0 && r_frame_rate.den > 0)
        {
          st->iFpsRate = r_frame_rate.num;
          st->iFpsScale = r_frame_rate.den;
        }
        else if (pStream->avg_frame_rate.den && pStream->avg_frame_rate.num)
        {
          double fps = (double) pStream->avg_frame_rate.num / (double) pStream->avg_frame_rate.den;
          if (fps > 500. && r_frame_rate.num > 0 && r_frame_rate.den > 0) {
            // fps seems to be nonsense so we're use real base framerate instead
            st->iFpsRate = r_frame_rate.num;
            st->iFpsScale = r_frame_rate.den;
          } else if (r_frame_rate.num > 0 && r_frame_rate.den > 0 &&
                     r_frame_rate.den <= 1001 && pStream->avg_frame_rate.den > 1001 &&
                     fabs(static_cast<double>(r_frame_rate.num) / r_frame_rate.den - fps) / fps < 0.03) {
            st->iFpsRate = r_frame_rate.num;
            st->iFpsScale = r_frame_rate.den;
          } else {
            st->iFpsRate = pStream->avg_frame_rate.num;
            st->iFpsScale = pStream->avg_frame_rate.den;
          }
        }
        else if (r_frame_rate.den && r_frame_rate.num)
        {
          st->iFpsRate  = r_frame_rate.num;
          st->iFpsScale = r_frame_rate.den;
        }
        else if (cavsMeta.hasSeq)
        {
          const auto [num, den] = CAVS::FrameRate(cavsMeta.frameRateCode);
          if (num > 0 && den > 0)
          {
            st->iFpsRate = num;
            st->iFpsScale = den;
          }
        }
        if (st->iFpsScale)
          fps = static_cast<float>(st->iFpsRate) / static_cast<float>(st->iFpsScale);

        if (pStream->codecpar->codec_id == AV_CODEC_ID_CAVS)
        {
          ApplyCavsFrameRate(*st, *pStream->codecpar, cavsMeta, rawNoTimestamps);
        }
        else if (fps > 24.5f && pStream->time_base.num && pStream->time_base.den &&
            pStream->codecpar->field_order != AV_FIELD_PROGRESSIVE && pStream->codecpar->field_order != AV_FIELD_UNKNOWN &&
            !(pStream->codecpar->width > 1920 || pStream->codecpar->height > 1080))
        {
          if (static_cast<float>(pStream->time_base.den) / static_cast<float>(pStream->time_base.num) < 61.0f)
          {
            st->iFpsRate  = pStream->time_base.den;
            st->iFpsScale = pStream->time_base.num;
          }
          else if (fps <= 32.0f)
          {
            st->iFpsRate  *= 2;
            st->bFpsRateDoubled = true;
          }

          st->bInterlaced = true;
        }
        else if (r_frame_rate.den && r_frame_rate.num &&
                 std::abs(static_cast<float>(r_frame_rate.num) / static_cast<float>(r_frame_rate.den) - 2.0f * fps) < 0.01f)
        {
          // Only double frame rate for standard broadcast interlaced content (PAL 25fps / NTSC 29.97-30fps, <= 1080p).
          // Film rates (<= 24.5 fps, e.g. 23.976p / 24.0p) and UHD/4K content are strictly progressive.
          // MPEG-TS / Blu-ray HEVC streams frequently report 47.95 tbr due to pulldown flags or 2-tick timebases,
          // which must not be falsely treated as 48i interlaced.
          if (fps > 24.5f && fps <= 32.0f &&
              pStream->codecpar->field_order != AV_FIELD_PROGRESSIVE &&
              !(pStream->codecpar->width > 1920 || pStream->codecpar->height > 1080))
          {
            st->iFpsRate  = r_frame_rate.num;
            st->iFpsScale = r_frame_rate.den;
            st->bInterlaced = true;
            st->bFpsRateDoubled = true;
          }
          else
          {
            CLog::Log(LOGDEBUG,
                      "DVDDemuxFFmpeg::{} - stream {}: field-rate tbr {:d}/{:d} is 2x fps {:.3f}, "
                      "ignoring interlaced doubling (fps={:.3f}, res={:d}x{:d}, field_order={:d})",
                      __FUNCTION__, pStream->index, r_frame_rate.num, r_frame_rate.den, fps, fps,
                      pStream->codecpar->width, pStream->codecpar->height, pStream->codecpar->field_order);
          }
        }
        else if (r_frame_rate.den > 0 && r_frame_rate.num > 0 &&
                 (pStream->codecpar->codec_id == AV_CODEC_ID_MPEG1VIDEO ||
                  pStream->codecpar->codec_id == AV_CODEC_ID_MPEG2VIDEO) &&
                 pStream->codecpar->framerate.den > 0 && pStream->codecpar->framerate.num > 0 &&
                 static_cast<float>(pStream->codecpar->framerate.num) / static_cast<float>(pStream->codecpar->framerate.den) > 24.5f &&
                 static_cast<int64_t>(r_frame_rate.num) * pStream->codecpar->framerate.den ==
                     2 * static_cast<int64_t>(pStream->codecpar->framerate.num) * r_frame_rate.den)
        {
          logM(LOGINFO,
               "AddStream - stream {}: mpeg probe fps {:.3f} but sequence rate {}/{} is half the field rate {}/{}, using the field rate as interlaced",
               pStream->index, fps, pStream->codecpar->framerate.num, pStream->codecpar->framerate.den,
               r_frame_rate.num, r_frame_rate.den);
          st->iFpsRate  = r_frame_rate.num;
          st->iFpsScale = r_frame_rate.den;
          st->bInterlaced = true;
          st->bFpsRateDoubled = true;
        }

        if (m_bMatroska && !st->bInterlaced && !st->bVFR)
        {
          double statsFps = 0.0;
          const AVDictionaryEntry* statFrames =
              av_dict_get(pStream->metadata, "NUMBER_OF_FRAMES", nullptr, AV_DICT_IGNORE_SUFFIX);
          const AVDictionaryEntry* statDuration =
              av_dict_get(pStream->metadata, "DURATION", nullptr, AV_DICT_IGNORE_SUFFIX);
          if (statFrames && statDuration)
          {
            int hours = 0;
            int minutes = 0;
            double seconds = 0.0;
            const int64_t frameCount = std::atoll(statFrames->value);
            if (sscanf(statDuration->value, "%d:%d:%lf", &hours, &minutes, &seconds) == 3)
            {
              const double totalSeconds = hours * 3600.0 + minutes * 60.0 + seconds;
              if (frameCount > 0 && totalSeconds > 0.0)
                statsFps = static_cast<double>(frameCount) / totalSeconds;
            }
          }

          const int declaredRate = st->iFpsRate;
          const int declaredScale = st->iFpsScale;
          if (CDVDDemuxUtils::SnapMsQuantisedFrameRate(st->iFpsRate, st->iFpsScale, statsFps))
          {
            logM(LOGINFO,
                 "AddStream - stream {}: snapping ms-quantised container fps {:.3f} ({}/{}) to "
                 "{}/{} (statistics fps: {:.3f})",
                 pStream->index, static_cast<double>(declaredRate) / declaredScale, declaredRate,
                 declaredScale, st->iFpsRate, st->iFpsScale, statsFps);
            fps = static_cast<float>(st->iFpsRate) / static_cast<float>(st->iFpsScale);
          }
        }

        CLog::Log(LOGDEBUG, "DVDDemuxFFmpeg::{} - fps:{:d}/{:d}{}", __FUNCTION__, st->iFpsRate, st->iFpsScale,
          st->bInterlaced ? "i" : "p");

        st->interlaced = pStream->codecpar->field_order == AV_FIELD_TT ||
                         pStream->codecpar->field_order == AV_FIELD_BB ||
                         pStream->codecpar->field_order == AV_FIELD_TB ||
                         pStream->codecpar->field_order == AV_FIELD_BT;

        st->iWidth = pStream->codecpar->width;
        st->iHeight = pStream->codecpar->height;
        st->fAspect = SelectAspect(pStream, st->bForcedAspect);
        if (pStream->codecpar->height)
          st->fAspect *= (double)pStream->codecpar->width / pStream->codecpar->height;
        if (st->fAspect == 0.0 && avs2Meta.hasSeq)
          st->fAspect = AVS2::DisplayAspect(avs2Meta, st->iWidth, st->iHeight);
        else if (st->fAspect == 0.0 && cavsMeta.hasSeq)
          st->fAspect = CAVS::DisplayAspect(cavsMeta, st->iWidth, st->iHeight);
        st->iOrientation = 0;
        st->iBitsPerPixel = pStream->codecpar->bits_per_coded_sample;
        st->iBitRate = static_cast<int>(pStream->codecpar->bit_rate);
        st->bitDepth = 8;
        st->pixelFormat = pStream->codecpar->format;
        const AVPixFmtDescriptor* desc =
            av_pix_fmt_desc_get(static_cast<AVPixelFormat>(pStream->codecpar->format));
        if (desc != nullptr)
          st->bitDepth = desc->comp[0].depth;
        else if (avs2Meta.bitDepth > 0)
          st->bitDepth = avs2Meta.bitDepth;
        else if (cavsMeta.bitDepth > 0)
          st->bitDepth = cavsMeta.bitDepth;

        if (st->iBitRate == 0)
          if (auto tag = av_dict_get(pStream->metadata, "BPS", nullptr, 0))
            st->iBitRate = std::stoi(tag->value);
    
        st->hdr_type = DetermineHdrType(pStream);
        if (st->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION)
          st->dynamicHdrFormats |= STREAM_DYN_HDR_DOVI;
        if (av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                    pStream->codecpar->nb_coded_side_data,
                                    AV_PKT_DATA_DYNAMIC_HDR10_PLUS))
          st->dynamicHdrFormats |= STREAM_DYN_HDR_HDR10PLUS;
#ifdef HAVE_LIBBLURAY
        if (const auto bluray = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInput))
        {
          bool hasDolbyVision;
          bool hasHdr10Plus;
          bluray->GetDiscStreamHdrMetadata(pStream->id, hasDolbyVision, hasHdr10Plus);
          if (hasDolbyVision)
            st->dynamicHdrFormats |= STREAM_DYN_HDR_DOVI;
          if (hasHdr10Plus)
            st->dynamicHdrFormats |= STREAM_DYN_HDR_HDR10PLUS;
        }
#endif
        SetVideoColors(*st, *pStream->codecpar, st->hdr_type);
        if (pStream->codecpar->codec_id == AV_CODEC_ID_CAVS)
        {
          st->avs2ContainerMetadata = std::make_shared<Avs2ContainerMetadata>(Avs2ContainerMetadata{
              pStream->codecpar->color_range, pStream->codecpar->color_space,
              pStream->codecpar->color_primaries, pStream->codecpar->color_trc,
              StreamHdrType::HDR_TYPE_NONE, false, nullptr, nullptr});
          if (cavsMeta.hasSde)
            ApplyCavsColors(*st, *pStream->codecpar, cavsMeta);
        }

        // https://github.com/FFmpeg/FFmpeg/blob/release/7.0/doc/APIchanges
        const AVPacketSideData* sideData = nullptr;

        if (st->hdr_type == StreamHdrType::HDR_TYPE_DOLBYVISION)
        {
          if (const auto* config = DolbyVisionConfiguration(*pStream))
            st->dovi = *config;
          const int enhancementStream = FindDolbyVisionEnhancementLayer(streamIdx);
          if (enhancementStream >= 0)
          {
            st->is_dual_track = m_dv_feed_enhancement;
            if (const auto* config = DolbyVisionConfiguration(
                    *m_pFormatContext->streams[enhancementStream]))
              st->dovi = *config;
            else if (st->dovi.dv_profile == 0)
            {
              st->dovi.dv_version_major = 1;
              st->dovi.dv_profile = 7;
              st->dovi.dv_level = 6;
              st->dovi.rpu_present_flag = 1;
              st->dovi.dv_bl_signal_compatibility_id = 6;
            }
            st->dovi.el_present_flag = 1;
            st->dovi.bl_present_flag = 1;
          }
        }

        sideData = av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                           pStream->codecpar->nb_coded_side_data,
                                           AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
        if (sideData && sideData->data && sideData->size >= sizeof(AVMasteringDisplayMetadata))
        {
          st->masteringMetaData = std::make_shared<AVMasteringDisplayMetadata>(
              *reinterpret_cast<const AVMasteringDisplayMetadata*>(sideData->data));
        }

        sideData = av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                           pStream->codecpar->nb_coded_side_data,
                                           AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
        if (sideData && sideData->data && sideData->size >= sizeof(AVContentLightMetadata))
        {
          st->contentLightMetaData = std::make_shared<AVContentLightMetadata>(
              *reinterpret_cast<const AVContentLightMetadata*>(sideData->data));
        }

        if (pStream->codecpar->codec_id == AV_CODEC_ID_AVS2)
        {
          if (auto& mastering = st->masteringMetaData)
          {
            mastering->has_primaries =
                mastering->has_primaries && HDRMetadataUtils::ValidPrimaries(*mastering);
            mastering->has_luminance =
                mastering->has_luminance && HDRMetadataUtils::ValidLuminance(*mastering);
            if (!mastering->has_primaries && !mastering->has_luminance)
              mastering.reset();
          }
          // Save raw container color hints before SetVideoColors/sequence defaults.
          const StreamHdrType containerHdr =
              DynamicStreamHdrType(st->dynamicHdrFormats, pStream->codecpar->color_trc,
                                   DetermineHdrType(pStream));
          st->avs2ContainerMetadata = std::make_shared<Avs2ContainerMetadata>(Avs2ContainerMetadata{
              pStream->codecpar->color_range, pStream->codecpar->color_space,
              pStream->codecpar->color_primaries, pStream->codecpar->color_trc,
              containerHdr, false, st->masteringMetaData, st->contentLightMetaData});
          if (avs2Meta.hasSde)
            SetVideoColors(*st, *pStream->codecpar, containerHdr, &avs2Meta);
        }
        if (avs2Meta.hasHdrStatic)
        {
          HDRMetadataUtils::MergeAvMasteringMetadata(st->masteringMetaData, avs2Meta.mdcv);
          HDRMetadataUtils::MergeAvContentLightMetadata(st->contentLightMetaData, avs2Meta.cll);
        }

        sideData = av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                           pStream->codecpar->nb_coded_side_data,
                                           AV_PKT_DATA_DISPLAYMATRIX);
        if (sideData)
        {
          const double theta =
              av_display_rotation_get(reinterpret_cast<const int32_t*>(sideData->data));
          if (!std::isnan(theta))
          {
            st->iOrientation = ((static_cast<int>(-theta) % 360) + 360) % 360;
          }
        }

        // detect stereoscopic mode
        std::string stereoMode = GetStereoModeFromMetadata(pStream->metadata);
          // check for metadata in file if detection in stream failed
        if (stereoMode.empty())
          stereoMode = GetStereoModeFromMetadata(m_pFormatContext->metadata);
        if (!stereoMode.empty())
          st->stereo_mode = stereoMode;


        if (m_pInput->IsStreamType(DVDSTREAM_TYPE_DVD))
        {
          if (pStream->codecpar->codec_id == AV_CODEC_ID_PROBE)
          {
            // fix MPEG-1/MPEG-2 video stream probe returning AV_CODEC_ID_PROBE for still frames.
            // ffmpeg issue 1871, regression from ffmpeg r22831.
            if ((pStream->id & 0xF0) == 0xE0)
            {
              pStream->codecpar->codec_id = AV_CODEC_ID_MPEG2VIDEO;
              pStream->codecpar->codec_tag = MKTAG('M','P','2','V');
              CLog::Log(LOGERROR, "{} - AV_CODEC_ID_PROBE detected, forcing AV_CODEC_ID_MPEG2VIDEO",
                        __FUNCTION__);
            }
          }
        }
        if (auto tag = av_dict_get(pStream->metadata, "title", nullptr, 0))
          st->m_description = tag->value;

        if (pStream->codecpar->codec_id == AV_CODEC_ID_H264 && aml_display_support_3d())
        {
          if (CDVDCodecUtils::IsH264AnnexB(m_pFormatContext->iformat->name, pStream))
          {
            int mvcIndex;
            AVStream *mvcStream = nullptr;
            const std::shared_ptr<CDVDInputStream::IExtentionStream> pExt = std::dynamic_pointer_cast<CDVDInputStream::IExtentionStream>(m_pInput);

            if (pExt && pExt->HasExtention())
            {
#ifdef HAVE_LIBBLURAY
              const auto pBluray = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInput);
              m_pSSIF = std::make_unique<CDemuxStreamSSIF>(
                  pBluray ? pBluray->GetMVCSubtitleOffsets() : nullptr);
#else
              m_pSSIF = std::make_unique<CDemuxStreamSSIF>();
#endif
              m_pSSIF->SetH264StreamId(streamIdx);
              m_pSSIF->SetBluRay(pExt);

              st->stereo_mode = pExt && pExt->AreEyesFlipped() ? "block_rl" : "block_lr";

              auto extDemux = static_cast<CDemuxMVC*>(pExt->GetExtentionDemux());
              extDemux->SetStartTime(m_pFormatContext->start_time,
                                     m_menuInterface->GetSupportedMenuType());
              mvcStream = extDemux->GetAVStream();
            }
            else if (CDVDCodecUtils::GetH264MvcStreamIndex(m_pFormatContext, &mvcIndex))
            {
              if (!m_pSSIF)
                m_pSSIF = std::make_unique<CDemuxStreamSSIF>();
              m_pSSIF->SetH264StreamId(streamIdx);
              m_pSSIF->SetMVCStreamId(mvcIndex);

              // use lr if we don't know what the stereo mode is
              st->stereo_mode = stereoMode.empty() ? "block_lr" : stereoMode;
              mvcStream = m_pFormatContext->streams[m_pSSIF->GetMVCStreamId()];
            }

            if (mvcStream)
            {
              pStream->codecpar->codec_tag = MKTAG('A', 'M', 'V', 'C');

              if (pStream->codecpar->extradata_size > 0 && mvcStream->codecpar->extradata_size > 0)
              {
                uint8_t* extr = pStream->codecpar->extradata;

                pStream->codecpar->extradata = (uint8_t*)av_mallocz(pStream->codecpar->extradata_size + mvcStream->codecpar->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
                memcpy(pStream->codecpar->extradata, extr, pStream->codecpar->extradata_size);
                memcpy(pStream->codecpar->extradata + pStream->codecpar->extradata_size, mvcStream->codecpar->extradata, mvcStream->codecpar->extradata_size);
                pStream->codecpar->extradata_size += mvcStream->codecpar->extradata_size;
                av_free(extr);
              }
            }
          }
          else if (CDVDCodecUtils::ProcessH264MVCExtradata(pStream->codecpar->extradata, pStream->codecpar->extradata_size))
          {
            pStream->codecpar->codec_tag = MKTAG('M', 'V', 'C', '1');

            // use lr if we don't know what the stereo mode is
            st->stereo_mode = stereoMode.empty() ? "block_lr" : stereoMode;
          }
        }
        break;
      }
      case AVMEDIA_TYPE_DATA:
      {
        if (pStream->codecpar->codec_tag == MKTAG('w', 'v', 't', 't'))
        {
          // WebVTT ISOBMFF format
          CDemuxStreamSubtitleFFmpeg* st = new CDemuxStreamSubtitleFFmpeg(pStream);
          if (av_dict_get(pStream->metadata, "title", nullptr, 0))
            st->m_description = av_dict_get(pStream->metadata, "title", nullptr, 0)->value;

          stream = st;

          // To use COverlayCodecWebVTT decoder set codec id and extradata
          pStream->codecpar->codec_id = AV_CODEC_ID_WEBVTT;
          stream->extraData = FFmpegExtraData(reinterpret_cast<const uint8_t*>("fmp4"), 4);
        }
        else
        {
          stream = new CDemuxStream();
          stream->type = STREAM_DATA;
        }
        break;
      }
      case AVMEDIA_TYPE_SUBTITLE:
      {
        if (pStream->codecpar->codec_id == AV_CODEC_ID_DVB_TELETEXT && CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_TELETEXTENABLED))
        {
          auto st = new CDemuxStreamTeletext();
          stream = st;
          stream->type = STREAM_TELETEXT;
          break;
        }
        else
        {
          auto st = new CDemuxStreamSubtitleFFmpeg(pStream);
          stream = st;
          st->colorTransferCharacteristic = pStream->codecpar->color_trc;

          if (pStream->codecpar->codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE)
          {
            for (const char* key : {"description", "comment", "summary"})
            {
              if (const auto* existing = av_dict_get(pStream->metadata, key, nullptr, 0))
              {
                st->identificationMetadata += " ";
                st->identificationMetadata += existing->value;
              }
            }
          }

          if (auto tag = av_dict_get(pStream->metadata, "title", nullptr, 0))
            st->m_description = tag->value;

          AVDictionaryEntry *tag = av_dict_get(pStream->metadata, "3d-plane", nullptr, AV_DICT_IGNORE_SUFFIX);
          if (tag && tag->value && *tag->value) {
            st->m_3dSubtitlePlane = std::atoi(tag->value);
          }

#ifdef HAVE_LIBBLURAY
          if (m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
            st->m_3dSubtitlePlane =
                std::static_pointer_cast<CDVDInputStreamBluray>(m_pInput)->Get3dSubtitlePlane(
                    pStream->id);
#endif

          CLog::Log(LOGDEBUG, "{} - 3d subtitle plane = #{}", __FUNCTION__, st->m_3dSubtitlePlane);
          break;
        }
      }
      case AVMEDIA_TYPE_ATTACHMENT:
      {
        // MKV attachments. Only bothering with fonts for now.
        AVDictionaryEntry* attachmentMimetype =
            av_dict_get(pStream->metadata, "mimetype", nullptr, 0);

        if (pStream->codecpar->codec_id == AV_CODEC_ID_TTF ||
            pStream->codecpar->codec_id == AV_CODEC_ID_OTF || AttachmentIsFont(attachmentMimetype))
        {
          // Temporary fonts are extracted to the temporary fonts path
          //! @todo: temporary font file management should be completely
          //! removed, by sending font data to the subtitle renderer and
          //! using libass ass_add_font to add the fonts directly in memory.
          std::string filePath{UTILS::FONT::FONTPATH::TEMP};
          XFILE::CDirectory::Create(filePath);

          AVDictionaryEntry* nameTag = av_dict_get(pStream->metadata, "filename", nullptr, 0);
          if (nameTag)
          {
            filePath += CUtil::MakeLegalFileName(nameTag->value, LEGAL_WIN32_COMPAT);
            XFILE::CFile file;
            if (pStream->codecpar->extradata && file.OpenForWrite(filePath))
            {
              if (file.Write(pStream->codecpar->extradata, pStream->codecpar->extradata_size) !=
                  pStream->codecpar->extradata_size)
              {
                file.Close();
                XFILE::CFile::Delete(filePath);
                CLog::LogF(LOGDEBUG, "Error saving font file \"{}\"", filePath);
              }
            }
          }
          else
          {
            CLog::LogF(LOGERROR, "Attached font has no name");
          }
        }
        stream = new CDemuxStream();
        stream->type = STREAM_NONE;
        break;
      }
      default:
      {
        // if analyzing streams is skipped, unknown streams may become valid later
        if (m_streaminfo && IsTransportStreamReady())
        {
          CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding unknown stream with id: {}",
                    pStream->index);
          pStream->discard = AVDISCARD_ALL;
          return nullptr;
        }
        stream = new CDemuxStream();
        stream->type = STREAM_NONE;
      }
    }

    // generic stuff
    if (pStream->duration != (int64_t)AV_NOPTS_VALUE)
      stream->iDuration = (int)((pStream->duration / AV_TIME_BASE) & 0xFFFFFFFF);

    stream->codec = pStream->codecpar->codec_id;
    stream->codec_fourcc = pStream->codecpar->codec_tag;
    stream->profile = pStream->codecpar->profile;
    stream->level = pStream->codecpar->level;

    stream->source = STREAM_SOURCE_DEMUX;
    stream->pPrivate = pStream;
    stream->flags = (StreamFlags)pStream->disposition;

    AVDictionaryEntry* langTag = av_dict_get(pStream->metadata, "language", nullptr, 0);
    if (!langTag)
    {
      // only for avi audio streams
      if ((strcmp(m_pFormatContext->iformat->name, "avi") == 0) && (pStream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO))
      {
        // only defined for streams 1 to 9
        if ((streamIdx > 0) && (streamIdx < 10))
        {
          // search for language information in RIFF-Header ("IAS1": first language - "IAS9": ninth language)
          char riff_tag_string[5] = {'I', 'A', 'S', (char)(streamIdx + '0'), '\0'};
          langTag = av_dict_get(m_pFormatContext->metadata, riff_tag_string, nullptr, 0);
          if (!langTag && (streamIdx == 1))
          {
            // search for language information in RIFF-Header ("ILNG": language)
            langTag = av_dict_get(m_pFormatContext->metadata, "language", nullptr, 0);
          }
        }
      }
    }
    if (langTag)
    {
      stream->language = std::string(langTag->value, 3);
      //! @FIXME: Matroska v4 support BCP-47 language code with LanguageIETF element
      //! that have the priority over the Language element, but this is not currently
      //! implemented in to ffmpeg library. Since ffmpeg read only the Language element
      //! all tracks will be identified with same language (of Language element).
      //! As workaround to allow set the right language code we provide the possibility
      //! to set the language code in the title field, this allow to kodi to recognize
      //! the right language and select the right track to be played at playback starts.
      AVDictionaryEntry* title = av_dict_get(pStream->metadata, "title", nullptr, 0);
      if (title && title->value)
      {
        const std::string langCode = g_LangCodeExpander.FindLanguageCodeWithSubtag(title->value);
        if (!langCode.empty())
          stream->language = langCode;
      }
    }

    if (stream->type != STREAM_NONE && pStream->codecpar->extradata && pStream->codecpar->extradata_size > 0)
    {
      stream->extraData =
          FFmpegExtraData(pStream->codecpar->extradata, pStream->codecpar->extradata_size);
    }

#ifdef HAVE_LIBBLURAY
    if (m_pInput->IsStreamType(DVDSTREAM_TYPE_BLURAY))
    {
      stream->dvdNavId = pStream->id;

      // AddStream also refreshes an existing stream when late codec parameters
      // arrive. Only a different FFmpeg stream can be a duplicate of this PID.
      auto it = std::find_if(m_streams.begin(), m_streams.end(),
                             [&stream, streamIdx](const auto& v)
                             {
                               return v.first != streamIdx &&
                                      v.second->dvdNavId == stream->dvdNavId &&
                                      v.second->type == stream->type;
                             });

      if (it != m_streams.end())
      {
        if (stream->codec == AV_CODEC_ID_AC3 && it->second->codec == AV_CODEC_ID_TRUEHD)
          CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding duplicated bluray stream (truehd ac3 core)");
        else
          CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream - discarding duplicate bluray stream {}",
                    stream->codecName);

        pStream->discard = AVDISCARD_ALL;
        delete stream;
        return nullptr;
      }
      std::static_pointer_cast<CDVDInputStreamBluray>(m_pInput)->GetStreamInfo(pStream->id, stream->language);
    }
#endif
    if (m_pInput->IsStreamType(DVDSTREAM_TYPE_DVD))
    {
      // this stuff is really only valid for dvd's.
      // this is so that the physicalid matches the
      // id's reported from libdvdnav
      switch (stream->codec)
      {
        case AV_CODEC_ID_AC3:
          stream->dvdNavId = pStream->id - 128;
          break;
        case AV_CODEC_ID_DTS:
          stream->dvdNavId = pStream->id - 136;
          break;
        case AV_CODEC_ID_MP2:
          stream->dvdNavId = pStream->id - 448;
          break;
        case AV_CODEC_ID_PCM_S16BE:
          stream->dvdNavId = pStream->id - 160;
          break;
        case AV_CODEC_ID_DVD_SUBTITLE:
          stream->dvdNavId = pStream->id - 0x20;
          break;
        default:
          stream->dvdNavId = pStream->id & 0x1f;
          break;
      }
    }

    stream->uniqueId = pStream->index;
    stream->demuxerId = m_demuxerId;

    AddStream(stream->uniqueId, stream);
    return stream;
  }
  else
    return nullptr;
}

/**
 * @brief Adds or updates a demux stream based in ffmpeg id
 */
void CDVDDemuxFFmpeg::AddStream(int streamIdx, CDemuxStream* stream)
{
  std::pair<std::map<int, CDemuxStream*>::iterator, bool> res;

  res = m_streams.insert(std::make_pair(streamIdx, stream));
  if (res.second)
  {
    /* was new stream */
    stream->uniqueId = streamIdx;
  }
  else
  {
    delete res.first->second;
    res.first->second = stream;
  }
  CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::AddStream ID: {}", streamIdx);
}


std::string CDVDDemuxFFmpeg::GetFileName()
{
  if (m_pInput)
    return m_pInput->GetFileName();
  else
    return "";
}

int CDVDDemuxFFmpeg::GetChapterCount()
{
  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
    return ich->GetChapterCount();

  if (m_pFormatContext == nullptr)
    return 0;

  return m_pFormatContext->nb_chapters;
}

int CDVDDemuxFFmpeg::GetChapter()
{
  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
    return ich->GetChapter();

  if (m_pFormatContext == nullptr
      || m_currentPts == DVD_NOPTS_VALUE)
    return 0;

  for(unsigned i = 0; i < m_pFormatContext->nb_chapters; i++)
  {
    AVChapter* chapter = m_pFormatContext->chapters[i];
    if (m_currentPts >= ConvertTimestamp(chapter->start, chapter->time_base.den, chapter->time_base.num)
    && m_currentPts <  ConvertTimestamp(chapter->end,   chapter->time_base.den, chapter->time_base.num))
      return i + 1;
  }

  return 0;
}

void CDVDDemuxFFmpeg::GetChapterName(std::string& strChapterName, int chapterIdx)
{
  if (chapterIdx <= 0 || chapterIdx > GetChapterCount())
    chapterIdx = GetChapter();
  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
    ich->GetChapterName(strChapterName, chapterIdx);
  else
  {
    if (chapterIdx <= 0)
      return;

    AVDictionaryEntry* titleTag = av_dict_get(m_pFormatContext->chapters[chapterIdx - 1]->metadata,
                                                          "title", nullptr, 0);
    if (titleTag)
      strChapterName = titleTag->value;
  }
}

int64_t CDVDDemuxFFmpeg::GetChapterPos(int chapterIdx)
{
  if (chapterIdx <= 0 || chapterIdx > GetChapterCount())
    chapterIdx = GetChapter();
  if (chapterIdx <= 0)
    return 0;

  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
    return ich->GetChapterPos(chapterIdx);

  return static_cast<int64_t>(m_pFormatContext->chapters[chapterIdx - 1]->start * av_q2d(m_pFormatContext->chapters[chapterIdx - 1]->time_base));
}

bool CDVDDemuxFFmpeg::SeekChapter(int chapter, double* startpts)
{
  if (chapter < 1)
    chapter = 1;

  std::shared_ptr<CDVDInputStream::IChapter> ich = std::dynamic_pointer_cast<CDVDInputStream::IChapter>(m_pInput);
  if (ich)
  {
    CLog::Log(LOGDEBUG, "{} - chapter seeking using input stream", __FUNCTION__);
    if (!ich->SeekChapter(chapter))
      return false;

    if (startpts)
    {
      *startpts = DVD_NOPTS_VALUE;
    }

    Flush();
    return true;
  }

  if (m_pFormatContext == nullptr)
    return false;

  if (chapter < 1 || chapter > (int)m_pFormatContext->nb_chapters)
    return false;

  AVChapter* ch = m_pFormatContext->chapters[chapter - 1];
  double dts = ConvertTimestamp(ch->start, ch->time_base.den, ch->time_base.num);
  const bool rtn = SeekTime(DVD_TIME_TO_MSEC(dts), true, startpts);
  logComponentM(LOGDEBUG, LOGVIDEO, "SeekChapter chapter:{} start:{:.3f} key-frame:{:.3f}",
                chapter, DVD_TIME_TO_MSEC(dts) / 1000.0, m_currentPts / DVD_TIME_BASE);
  return rtn;
}

std::string CDVDDemuxFFmpeg::GetStreamCodecName(int iStreamId)
{
  CDemuxStream* stream = GetStream(iStreamId);
  if (stream)
  {
    return StreamUtils::GetCodecName(stream->codec, stream->profile);
  }
  return {};
}

bool CDVDDemuxFFmpeg::IsProgramChange()
{
  // libavformat is confused by the interleaved SSIF.
  // disable program management for those
  if (m_pSSIF && !m_pSSIF->IsBluRay())
    return false;

  if (m_program == UINT_MAX)
    return false;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return false;

  if (m_initialProgramNumber != UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_programs; ++i)
    {
      if (m_pFormatContext->programs[i]->program_num == static_cast<int>(m_initialProgramNumber))
      {
        m_newProgram = i;
        m_initialProgramNumber = UINT_MAX;
        break;
      }
    }
    if (m_initialProgramNumber != UINT_MAX)
      return false;
  }

  if (m_program != m_newProgram)
  {
    m_program = m_newProgram;
    return true;
  }

  if (m_pFormatContext->programs[m_program]->nb_stream_indexes != m_streamsInProgram)
    return true;

  if (m_program >= m_pFormatContext->nb_programs)
    return true;

  for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
  {
    int idx = m_pFormatContext->programs[m_program]->stream_index[i];
    if (m_pFormatContext->streams[idx]->discard >= AVDISCARD_ALL)
      continue;
    CDemuxStream* stream = GetStream(idx);
    if (!stream)
      return true;
    if (m_pFormatContext->streams[idx]->codecpar->codec_id != stream->codec)
      return true;
    if (m_pFormatContext->streams[idx]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
    {
      auto audiostream = dynamic_cast<CDemuxStreamAudioFFmpeg*>(stream);
      int codecparChannels = m_pFormatContext->streams[idx]->codecpar->ch_layout.nb_channels;
      if (audiostream && codecparChannels != audiostream->iChannels)
      {
        return true;
      }
    }
    if (m_pFormatContext->streams[idx]->codecpar->extradata_size !=
        static_cast<int>(stream->extraData.GetSize()))
      return true;
  }
  return false;
}

unsigned int CDVDDemuxFFmpeg::HLSSelectProgram() const {
  unsigned int prog = UINT_MAX;

  const int64_t maxBandwidth = std::max(0, GetNetworkBandwidthKbps()) * 1000LL;
  const int64_t bandwidth = maxBandwidth > 0 ? maxBandwidth : INT_MAX;

  int selectedBitrate = 0;
  int selectedRes = 0;
  for (unsigned int i = 0; i < m_pFormatContext->nb_programs; ++i)
  {
    int strBitrate = 0;
    AVDictionaryEntry* tag = av_dict_get(m_pFormatContext->programs[i]->metadata, "variant_bitrate", nullptr, 0);
    if (tag)
      strBitrate = atoi(tag->value);
    else
      continue;

    int strRes = 0;
    for (unsigned int j = 0; j < m_pFormatContext->programs[i]->nb_stream_indexes; j++)
    {
      int idx = m_pFormatContext->programs[i]->stream_index[j];
      AVStream* pStream = m_pFormatContext->streams[idx];
      if (pStream && pStream->codecpar &&
          pStream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
      {
        strRes = pStream->codecpar->width * pStream->codecpar->height;
      }
    }

    if ((strRes && strRes < selectedRes) && selectedBitrate < bandwidth)
      continue;

    bool want = false;

    if (strBitrate <= bandwidth)
    {
      if (strBitrate > selectedBitrate || strRes > selectedRes)
        want = true;
    }
    else
    {
      if (strBitrate < selectedBitrate)
        want = true;
    }

    if (want)
    {
      selectedRes = strRes;
      selectedBitrate = strBitrate;
      prog = i;
    }
  }
  return prog;
}

std::string CDVDDemuxFFmpeg::GetStereoModeFromMetadata(AVDictionary* pMetadata)
{
  std::string stereoMode;
  AVDictionaryEntry* tag = nullptr;

  // matroska
  tag = av_dict_get(pMetadata, "stereo_mode", nullptr, 0);
  if (tag && tag->value)
    stereoMode = tag->value;

  // asf / wmv
  if (stereoMode.empty())
  {
    tag = av_dict_get(pMetadata, "Stereoscopic", nullptr, 0);
    if (tag && tag->value)
    {
      tag = av_dict_get(pMetadata, "StereoscopicLayout", nullptr, 0);
      if (tag && tag->value)
        stereoMode = ConvertCodecToInternalStereoMode(tag->value, WmvToInternalStereoModeMap);
    }
  }

  return stereoMode;
}

std::string CDVDDemuxFFmpeg::ConvertCodecToInternalStereoMode(const std::string &mode, const StereoModeConversionMap* conversionMap)
{
  size_t i = 0;
  while (conversionMap[i].name)
  {
    if (mode == conversionMap[i].name)
      return conversionMap[i].mode;
    i++;
  }
  return "";
}

void CDVDDemuxFFmpeg::ParsePacket(AVPacket* pkt)
{
  AVStream* st = m_pFormatContext->streams[pkt->stream_index];
  if (!st || st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
    return;
  if (st->codecpar->codec_id == AV_CODEC_ID_AVS2)
  {
    auto& par = *st->codecpar;
    if (!par.extradata || (m_checkTransportStream && !m_startTime))
      ExtractAvs2Sequence(par, *pkt, m_avs2PrefixClosed[st->index]);
    return;
  }
  if (st->codecpar->codec_id == AV_CODEC_ID_CAVS)
  {
    AVCodecParameters& par = *st->codecpar;
    const bool updateExtradata = !par.extradata || (m_checkTransportStream && !m_startTime);
    if (updateExtradata || par.field_order == AV_FIELD_UNKNOWN ||
        par.field_order == AV_FIELD_PROGRESSIVE)
    {
      const AVFieldOrder previousOrder = par.field_order;
      const auto meta = ExtractCavsSequence(par, *pkt, updateExtradata);
      if (auto* video = dynamic_cast<CDemuxStreamVideo*>(GetStream(st->index)))
      {
        if (previousOrder != par.field_order)
        {
          const bool rawNoTimestamps =
              (m_pFormatContext->iformat->flags & AVFMT_NOTIMESTAMPS) != 0;
          ApplyCavsFrameRate(*video, par, meta, rawNoTimestamps);
          ++video->changes;
        }
      }
    }
    if (par.extradata)
      return;
  }
  else if (st->codecpar->extradata)
    return;
  if (!GetStream(st->index))
    return;

  auto& parser = m_parsers[st->index];
  if (!parser || parser->m_codecId != st->codecpar->codec_id)
  {
    auto next = std::make_unique<CDemuxParserFFmpeg>();
    next->m_codecId = st->codecpar->codec_id;
    next->m_parserCtx = av_parser_init(next->m_codecId);
    if (next->m_parserCtx)
    {
      const AVCodec* codec = avcodec_find_decoder(next->m_codecId);
      next->m_codecCtx = avcodec_alloc_context3(codec);
      if (!next->m_codecCtx)
        return; // The temporary parser is released. Retry allocation on the next packet.
      if (!codec)
      {
        next->m_codecCtx->codec_type = st->codecpar->codec_type;
        next->m_codecCtx->codec_id = next->m_codecId;
      }
      next->m_parserCtx->flags |= PARSER_FLAG_COMPLETE_FRAMES;
    }
    parser = std::move(next); // Remember unsupported codecs until the stream changes.
  }
  if (!parser->m_parserCtx)
    return;

  FFmpegExtraData extra = GetPacketExtradata(pkt, st->codecpar);
  if (!extra)
    return;
  st->codecpar->extradata_size = static_cast<int>(extra.GetSize());
  st->codecpar->extradata = extra.TakeData();

  // The stream owns extradata. Borrow it only for the synchronous FFmpeg call.
  parser->m_codecCtx->extradata = st->codecpar->extradata;
  parser->m_codecCtx->extradata_size = st->codecpar->extradata_size;
  uint8_t* outbuf;
  int outSize;
  const int ret = av_parser_parse2(parser->m_parserCtx, parser->m_codecCtx, &outbuf, &outSize,
                                   pkt->data, pkt->size, pkt->pts, pkt->dts, pkt->pos);
  parser->m_codecCtx->extradata = nullptr;
  parser->m_codecCtx->extradata_size = 0;
  if (ret < 0)
  {
    CLog::LogF(LOGERROR, "error parsing packet: {}", ret);
    return;
  }
  if (parser->m_parserCtx->width > 0 && parser->m_parserCtx->height > 0)
  {
    st->codecpar->width = parser->m_parserCtx->width;
    st->codecpar->height = parser->m_parserCtx->height;
  }
  else
    CLog::Log(LOGERROR, "CDVDDemuxFFmpeg::ParsePacket() invalid width/height");
}

TRANSPORT_STREAM_STATE CDVDDemuxFFmpeg::TransportStreamAudioState()
{
  AVStream* st = nullptr;
  bool hasAudio = false;

  if (m_program != UINT_MAX)
  {
    for (unsigned int i = 0; i < m_pFormatContext->programs[m_program]->nb_stream_indexes; i++)
    {
      int idx = m_pFormatContext->programs[m_program]->stream_index[i];
      st = m_pFormatContext->streams[idx];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
      {
        if (idx == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE)
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = idx;
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasAudio = true;
      }
    }
  }
  else
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
    {
      st = m_pFormatContext->streams[i];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
      {
        if (static_cast<int>(i) == m_pkt.pkt.stream_index && m_pkt.pkt.dts != AV_NOPTS_VALUE)
        {
          if (!m_startTime)
          {
            m_startTime =
                av_rescale(m_pkt.pkt.dts, st->time_base.num, st->time_base.den) - 0.000001;
            m_seekStream = i;
          }
          return TRANSPORT_STREAM_STATE::READY;
        }
        hasAudio = true;
      }
    }
  }
  if (hasAudio && m_startTime)
    return TRANSPORT_STREAM_STATE::READY;

  return (hasAudio) ? TRANSPORT_STREAM_STATE::NOTREADY : TRANSPORT_STREAM_STATE::NONE;
}

TRANSPORT_STREAM_STATE CDVDDemuxFFmpeg::TransportStreamVideoState()
{
  bool hasVideo = false;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return TRANSPORT_STREAM_STATE::NONE;

  const auto checkStream = [&](unsigned int index)
  {
    const AVStream* st = m_pFormatContext->streams[index];
    if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
      return false;
    hasVideo = true;
    if (static_cast<int>(index) != m_pkt.pkt.stream_index || !st->codecpar->extradata)
      return false;

    const int64_t timestamp =
        m_pkt.pkt.dts == AV_NOPTS_VALUE && st->codecpar->codec_id == AV_CODEC_ID_CAVS
            ? m_pkt.pkt.pts
            : m_pkt.pkt.dts;
    if (timestamp == AV_NOPTS_VALUE)
      return false;
    if (!m_startTime)
    {
      m_startTime = st->codecpar->codec_id == AV_CODEC_ID_CAVS
                        ? timestamp * av_q2d(st->time_base) - 0.000001
                        : av_rescale(timestamp, st->time_base.num, st->time_base.den) - 0.000001;
      m_seekStream = index;
    }
    return true;
  };

  if (m_program != UINT_MAX)
  {
    const AVProgram* program = m_pFormatContext->programs[m_program];
    for (unsigned int i = 0; i < program->nb_stream_indexes; ++i)
    {
      if (checkStream(program->stream_index[i]))
        return TRANSPORT_STREAM_STATE::READY;
    }
  }
  else
  {
    for (unsigned int i = 0; i < m_pFormatContext->nb_streams; ++i)
    {
      if (checkStream(i))
        return TRANSPORT_STREAM_STATE::READY;
    }
  }

  return hasVideo ? (m_startTime ? TRANSPORT_STREAM_STATE::READY
                               : TRANSPORT_STREAM_STATE::NOTREADY)
                  : TRANSPORT_STREAM_STATE::NONE;
}

bool CDVDDemuxFFmpeg::IsTransportStreamReady()
{
  if (!m_checkTransportStream)
    return true;

  if (m_program == 0 && !m_pFormatContext->nb_programs)
    return false;

  TRANSPORT_STREAM_STATE state = TransportStreamVideoState();
  if (state == TRANSPORT_STREAM_STATE::NONE)
    state = TransportStreamAudioState();

  return state == TRANSPORT_STREAM_STATE::READY;
}

void CDVDDemuxFFmpeg::ResetVideoStreams() const {
  AVStream* st;
  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; i++)
  {
    st = m_pFormatContext->streams[i];
    if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
    {
      av_freep(&st->codecpar->extradata);
      st->codecpar->extradata_size = 0;
    }
  }
}

void CDVDDemuxFFmpeg::GetL16Parameters(int &channels, int &samplerate) const {
  std::string content;
  if (XFILE::CCurlFile::GetContentType(m_pInput->GetURL(), content))
  {
    StringUtils::ToLower(content);
    const size_t len = content.length();
    size_t pos = content.find(';');
    while (pos < len)
    {
      // move to the next non-whitespace character
      pos = content.find_first_not_of(" \t", pos + 1);

      if (pos != std::string::npos)
      {
        if (content.compare(pos, 9, "channels=", 9) == 0)
        {
          pos += 9; // move position to char after 'channels='
          size_t len = content.find(';', pos);
          if (len != std::string::npos)
            len -= pos;
          std::string no_channels(content, pos, len);
          // as we don't support any charset with ';' in name
          StringUtils::Trim(no_channels, " \t");
          if (!no_channels.empty())
          {
            int val = strtol(no_channels.c_str(), nullptr, 0);
            if (val > 0)
              channels = val;
            else
              CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::{} - no parameter for channels", __FUNCTION__);
          }
        }
        else if (content.compare(pos, 5, "rate=", 5) == 0)
        {
          pos += 5; // move position to char after 'rate='
          size_t len = content.find(';', pos);
          if (len != std::string::npos)
            len -= pos;
          std::string rate(content, pos, len);
          // as we don't support any charset with ';' in name
          StringUtils::Trim(rate, " \t");
          if (!rate.empty())
          {
            int val = strtol(rate.c_str(), nullptr, 0);
            if (val > 0)
              samplerate = val;
            else
              CLog::Log(LOGDEBUG, "CDVDDemuxFFmpeg::{} - no parameter for samplerate",
                        __FUNCTION__);
          }
        }
        pos = content.find(';', pos); // find next parameter
      }
    }
  }
}

void CDVDDemuxFFmpeg::FindDolbyVisionLayers()
{
  m_dv_feed_enhancement = aml_dolby_vision_enabled();
  const bool transport = m_pFormatContext->iformat &&
                         strcmp(m_pFormatContext->iformat->name, "mpegts") == 0;
  const AVProgram* program =
      m_program < m_pFormatContext->nb_programs ? m_pFormatContext->programs[m_program] : nullptr;
#ifdef HAVE_LIBBLURAY
  const auto bluray = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInput);
#endif

  std::vector<const AVStream*> bases;
  std::vector<const AVStream*> enhancements;
  for (unsigned int i = 0; i < m_pFormatContext->nb_streams; ++i)
  {
    const AVStream* stream = m_pFormatContext->streams[i];
    if (stream->discard == AVDISCARD_ALL || stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO ||
        stream->codecpar->codec_id != AV_CODEC_ID_HEVC ||
        (stream->disposition & AV_DISPOSITION_ATTACHED_PIC))
      continue;

    if (program && (program->nb_stream_indexes == 0 ||
                    std::find(program->stream_index,
                              program->stream_index + program->nb_stream_indexes, i) ==
                        program->stream_index + program->nb_stream_indexes))
      continue;

#ifdef HAVE_LIBBLURAY
    if (bluray && bluray->IsSecondaryVideo(stream->id))
      continue;
#endif
    const auto* config = DolbyVisionConfiguration(*stream);
    bool authoredEnhancement = transport && stream->id == 0x1015 && !config;
#ifdef HAVE_LIBBLURAY
    if (authoredEnhancement && bluray)
      authoredEnhancement = bluray->ListsEnhancementLayer(stream->id);
#endif
    if (authoredEnhancement || (config && config->el_present_flag && !config->bl_present_flag))
      enhancements.push_back(stream);
    else
      bases.push_back(stream);
  }

  for (const AVStream* enhancement : enhancements)
  {
#ifdef HAVE_LIBBLURAY
    // Match AddStream's PlayItem filter before marking the base as dual-layer.
    if (bluray && enhancement->id == HDMV_PID_VIDEO_EL &&
        !bluray->ListsEnhancementLayer(enhancement->id))
    {
      CLog::Log(LOGWARNING,
                "Blu-ray PlayItem does not list Dolby Vision enhancement stream {} (PID 0x{:04x}). "
                "Skipping dual-layer pairing",
                enhancement->index, enhancement->id);
      continue;
    }
#endif
    const auto* dependency = av_dict_get(enhancement->metadata, "dovi_dependency_pid", nullptr, 0);
    int basePid = -1;
    if (dependency)
    {
      const char* end = dependency->value + strlen(dependency->value);
      const auto parsed = std::from_chars(dependency->value, end, basePid);
      if (parsed.ec != std::errc{} || parsed.ptr != end || basePid < 0 || basePid > 0x1fff)
        basePid = -1;
    }
    else if (transport && enhancement->id == 0x1015)
      basePid = 0x1011;

    const AVStream* base = nullptr;
    if (basePid >= 0)
    {
      const auto it = std::find_if(bases.begin(), bases.end(),
                                   [basePid](const AVStream* st) { return st->id == basePid; });
      if (it != bases.end())
        base = *it;
    }
    else if (!dependency && bases.size() == 1)
    {
      // Other formats expose the separate EL configuration, but may omit its track reference.
      // Only an unambiguous HEVC base can be paired without that reference.
      const auto* config = DolbyVisionConfiguration(*bases.front());
      if (!config || !config->rpu_present_flag)
        base = bases.front();
    }

    const int baseIndex =
        base && FindDolbyVisionEnhancementLayer(base->index) < 0 ? base->index : -1;
    m_dv_base_for_enhancement.emplace(enhancement->index, baseIndex);
    if (baseIndex >= 0)
      logM(LOGDEBUG, "Dolby Vision base stream {} paired with enhancement stream {}", baseIndex,
           enhancement->index);
  }
}

int CDVDDemuxFFmpeg::FindDolbyVisionEnhancementLayer(int baseStream) const
{
  const auto it =
      std::find_if(m_dv_base_for_enhancement.begin(), m_dv_base_for_enhancement.end(),
                   [baseStream](const auto& entry) { return entry.second == baseStream; });
  return it == m_dv_base_for_enhancement.end() ? -1 : it->first;
}

StreamHdrType CDVDDemuxFFmpeg::DetermineHdrType(AVStream* pStream)
{
  auto hdrType = StreamHdrType::HDR_TYPE_NONE;

  if (DolbyVisionConfiguration(*pStream) ||
      FindDolbyVisionEnhancementLayer(pStream->index) >= 0 ||
      m_dv_base_for_enhancement.find(pStream->index) != m_dv_base_for_enhancement.end())
    hdrType = StreamHdrType::HDR_TYPE_DOLBYVISION;
  else if (pStream->codecpar->color_trc == AVCOL_TRC_SMPTE2084) // HDR10
    hdrType = StreamHdrType::HDR_TYPE_HDR10;
  else if (pStream->codecpar->color_trc == AVCOL_TRC_ARIB_STD_B67) // HLG
    hdrType = StreamHdrType::HDR_TYPE_HLG;
  else if (pStream->codecpar->codec_id == AV_CODEC_ID_HEVC &&
           (pStream->codecpar->color_trc == AVCOL_TRC_UNSPECIFIED ||
            (pStream->codecpar->color_trc == AVCOL_TRC_BT2020_10 &&
             pStream->codecpar->color_primaries == AVCOL_PRI_BT2020)) &&
           pStream->codecpar->extradata && pStream->codecpar->extradata_size > 0)
  {
    // Some containers omit the transfer characteristic present in the HEVC SPS.
    const auto vui_transfer = CBitstreamConverter::hevc_extract_sps_vui_transfer(
        pStream->codecpar->extradata, pStream->codecpar->extradata_size);
    if (vui_transfer && *vui_transfer == AVCOL_TRC_ARIB_STD_B67)
      hdrType = StreamHdrType::HDR_TYPE_HLG;
    else if (pStream->codecpar->color_trc == AVCOL_TRC_UNSPECIFIED && vui_transfer &&
             *vui_transfer == AVCOL_TRC_SMPTE2084)
      hdrType = StreamHdrType::HDR_TYPE_HDR10;

    if (hdrType != StreamHdrType::HDR_TYPE_NONE)
      logM(LOGINFO,
           "HEVC SPS VUI identifies {} (container transfer {})",
           CStreamDetails::HdrTypeToString(hdrType),
           static_cast<int>(pStream->codecpar->color_trc));
  }
  if (hdrType == StreamHdrType::HDR_TYPE_NONE)
  {
    const auto* side = av_packet_side_data_get(pStream->codecpar->coded_side_data,
                                               pStream->codecpar->nb_coded_side_data,
                                               AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
    if (side && side->data && side->size >= sizeof(AVMasteringDisplayMetadata))
    {
      const auto& mastering = *reinterpret_cast<const AVMasteringDisplayMetadata*>(side->data);
      // AVS2 may carry static mastering information with HLG or SDR.
      if (pStream->codecpar->codec_id != AV_CODEC_ID_AVS2 ||
          (pStream->codecpar->color_trc == AVCOL_TRC_UNSPECIFIED &&
           mastering.has_primaries && mastering.has_luminance &&
           HDRMetadataUtils::ValidPrimaries(mastering) &&
           HDRMetadataUtils::ValidLuminance(mastering)))
        hdrType = StreamHdrType::HDR_TYPE_HDR10;
    }
  }

  return hdrType;
}

void CDVDDemuxFFmpeg::ProbeInitialHdrMetadata()
{
  std::lock_guard lock(m_critSection);

  if (IsAbortRequested())
    return;

  struct ProbeCandidate
  {
    CDemuxStreamVideo* stream;
    uint8_t nalLengthSize{0};
    bool hasHlgAtc{false};
    InitialAvs2Probe avs2{};
    InitialCavsProbe cavs{};
    unsigned int videoPacketsSeen{0};
  };

#ifdef HAVE_LIBBLURAY
  const auto bluray = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInput);
#endif
  std::map<int, ProbeCandidate> candidates;
  for (const auto& [index, stream] : m_streams)
  {
    if (stream->type != STREAM_VIDEO || stream->disabled ||
        m_dv_base_for_enhancement.find(index) != m_dv_base_for_enhancement.end())
      continue;

    const AVStream* avStream = m_pFormatContext->streams[index];
    if (avStream->discard == AVDISCARD_ALL ||
        (avStream->disposition & AV_DISPOSITION_ATTACHED_PIC))
      continue;
#ifdef HAVE_LIBBLURAY
    if (bluray && bluray->IsSecondaryVideo(avStream->id))
      continue;
#endif

    if (stream->codec != AV_CODEC_ID_HEVC && stream->codec != AV_CODEC_ID_AV1 &&
        stream->codec != AV_CODEC_ID_VP9 && stream->codec != AV_CODEC_ID_AVS2 &&
        stream->codec != AV_CODEC_ID_CAVS)
      continue;

    ProbeCandidate candidate{static_cast<CDemuxStreamVideo*>(stream)};
    if (stream->codec == AV_CODEC_ID_HEVC)
      IsHvccExtradata(stream->extraData.GetData(), stream->extraData.GetSize(),
                      candidate.nalLengthSize);
    else if (stream->codec == AV_CODEC_ID_AVS2)
      candidate.avs2.Inspect(stream->extraData.GetData(), stream->extraData.GetSize(), true);
    else if (stream->codec == AV_CODEC_ID_CAVS)
      candidate.cavs.Inspect(stream->extraData.GetData(), stream->extraData.GetSize(), true);
    candidates.emplace(index, candidate);
  }

  if (candidates.empty())
    return;

  struct PeekContext
  {
    std::map<int, ProbeCandidate>& candidates;
    size_t remainingTracks;
    unsigned int visitedTotal{0};
  };

  PeekContext ctx{candidates, candidates.size()};
  const auto inspectPacket = [](void* opaque, const AVPacket* packet) -> int
  {
    auto& ctx = *static_cast<PeekContext*>(opaque);
    if (ctx.remainingTracks == 0 || ctx.visitedTotal >= HDR_PROBE_MAX_PACKETS)
      return 1;
    ++ctx.visitedTotal;
    if (!packet)
      return 0;

    const auto it = ctx.candidates.find(packet->stream_index);
    if (it == ctx.candidates.end() ||
        it->second.videoPacketsSeen >= HDR_PROBE_MAX_VIDEO_PACKETS)
      return 0;

    ProbeCandidate& candidate = it->second;
    if (++candidate.videoPacketsSeen == HDR_PROBE_MAX_VIDEO_PACKETS)
      --ctx.remainingTracks;

    auto& stream = *candidate.stream;
    if (av_packet_get_side_data(packet, AV_PKT_DATA_DYNAMIC_HDR10_PLUS, nullptr) ||
        av_packet_get_side_data(packet, AV_PKT_DATA_DYNAMIC_HDR10_PLUS_RAW, nullptr))
      stream.dynamicHdrFormats |= STREAM_DYN_HDR_HDR10PLUS;

    size_t blockSize;
    const uint8_t* block =
        av_packet_get_side_data(packet, AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL, &blockSize);
    // libavformat places the eight-byte Matroska BlockAddID before the T.35 payload.
    if (block && blockSize > 8 && AV_RB64(block) == 4)
      stream.dynamicHdrFormats |= InspectT35HdrFormats(block + 8, blockSize - 8);

    if (packet->data && packet->size > 0)
    {
      if (stream.codec == AV_CODEC_ID_AV1)
      {
        stream.dynamicHdrFormats |= InspectAv1PacketHdrFormats(packet->data, packet->size);
      }
      else if (stream.codec == AV_CODEC_ID_AVS2)
      {
        candidate.avs2.Inspect(packet->data, static_cast<size_t>(packet->size));
      }
      else if (stream.codec == AV_CODEC_ID_CAVS)
      {
        candidate.cavs.Inspect(packet->data, static_cast<size_t>(packet->size));
      }
      else if (stream.codec == AV_CODEC_ID_HEVC)
      {
        const auto probed =
            InspectHevcPacketHdrMetadata(packet->data, packet->size, candidate.nalLengthSize);
        stream.dynamicHdrFormats |= probed.formats;
        candidate.hasHlgAtc |= probed.hasHlgAtc;
        if (probed.mdcv)
          HDRMetadataUtils::MergeAvMasteringMetadata(stream.masteringMetaData, *probed.mdcv);
        if (probed.cll)
          HDRMetadataUtils::MergeAvContentLightMetadata(stream.contentLightMetaData, *probed.cll);
      }
    }

    return ctx.remainingTracks == 0 || ctx.visitedTotal >= HDR_PROBE_MAX_PACKETS;
  };

  // A stream change can already have one packet waiting to be delivered.
  if (m_pkt.result >= 0)
    inspectPacket(&ctx, &m_pkt.pkt);
  if (const auto peek = ResolveAvformatPeekBufferedPackets())
    peek(m_pFormatContext, inspectPacket, &ctx);

  for (const auto& [index, candidate] : candidates)
  {
    auto& stream = *candidate.stream;
    if (stream.codec == AV_CODEC_ID_AVS2)
    {
      const auto& meta = candidate.avs2.meta;
      AVStream* avStream = m_pFormatContext->streams[index];
      AVCodecParameters& par = *avStream->codecpar;
      CompleteAvs2Parameters(par, meta);
      if (meta.hasSeq)
      {
        stream.iWidth = par.width;
        stream.iHeight = par.height;
        stream.profile = par.profile;
        stream.level = par.level;
        const double sar = SelectAspect(avStream, stream.bForcedAspect);
        stream.fAspect = sar > 0.0 ? sar * par.width / par.height
                                   : AVS2::DisplayAspect(meta, par.width, par.height);
        if (meta.bitDepth > 0 && !av_pix_fmt_desc_get(static_cast<AVPixelFormat>(par.format)))
          stream.bitDepth = meta.bitDepth;
      }
      if (meta.hasHdrStatic)
      {
        HDRMetadataUtils::MergeAvMasteringMetadata(stream.masteringMetaData, meta.mdcv);
        HDRMetadataUtils::MergeAvContentLightMetadata(stream.contentLightMetaData, meta.cll);
      }
      if (meta.hasSeq || meta.hasSde)
        SetVideoColors(stream, par, DetermineHdrType(avStream), &meta);
      if (meta.hasSeq || meta.hasSde || meta.hasHdrStatic)
        logM(LOGDEBUG,
             "Initial AVS2 probe: stream {} hasSeq={} profile={} level={} width={} height={} "
             "aspect={:.3f} bitDepth={} hdr={} cp={} trc={} spc={} range={} (videoPkts={})",
             index, meta.hasSeq, stream.profile, stream.level, stream.iWidth, stream.iHeight,
             stream.fAspect, stream.bitDepth,
             CStreamDetails::HdrTypeToString(stream.hdr_type),
             static_cast<int>(stream.colorPrimaries),
             static_cast<int>(stream.colorTransferCharacteristic),
             static_cast<int>(stream.colorSpace),
             static_cast<int>(stream.colorRange), candidate.videoPacketsSeen);
    }
    if (stream.codec == AV_CODEC_ID_CAVS)
    {
      const auto& meta = candidate.cavs.meta;
      AVStream* avStream = m_pFormatContext->streams[index];
      AVCodecParameters& par = *avStream->codecpar;
      CompleteCavsParameters(par, meta);
      if (meta.hasSeq)
      {
        stream.iWidth = par.width;
        stream.iHeight = par.height;
        stream.profile = par.profile;
        stream.level = par.level;
        const double sar = SelectAspect(avStream, stream.bForcedAspect);
        stream.fAspect = sar > 0.0 ? sar * par.width / par.height
                                   : CAVS::DisplayAspect(meta, par.width, par.height);
        if (meta.bitDepth > 0 && !av_pix_fmt_desc_get(static_cast<AVPixelFormat>(par.format)))
          stream.bitDepth = meta.bitDepth;
        const bool rawNoTimestamps =
            m_pFormatContext->iformat &&
            (m_pFormatContext->iformat->flags & AVFMT_NOTIMESTAMPS) != 0;
        ApplyCavsFrameRate(stream, par, meta, rawNoTimestamps);
      }
      if (meta.hasSeq || meta.hasSde)
      {
        SetVideoColors(stream, par, DetermineHdrType(avStream));
        if (meta.hasSde)
          ApplyCavsColors(stream, par, meta);
      }
      if (meta.hasSeq || meta.hasSde || meta.hasPic)
        logM(LOGDEBUG,
             "Initial CAVS probe: stream {} hasSeq={} hasPic={} profile={:#x} level={:#x} "
             "width={} height={} fps={}/{}{} fieldOrder={} aspect={:.3f} bitDepth={} (videoPkts={})",
             index, meta.hasSeq, meta.hasPic, stream.profile, stream.level, stream.iWidth,
             stream.iHeight, stream.iFpsRate, stream.iFpsScale, stream.bInterlaced ? "i" : "p",
             static_cast<int>(par.field_order), stream.fAspect, stream.bitDepth,
             candidate.videoPacketsSeen);
    }
    if (candidate.hasHlgAtc)
    {
      stream.colorTransferCharacteristic = AVCOL_TRC_ARIB_STD_B67;
      stream.transferInferred = false;
      if (stream.hdr_type == StreamHdrType::HDR_TYPE_HDR10 ||
          stream.hdr_type == StreamHdrType::HDR_TYPE_HDR10PLUS ||
          stream.hdr_type == StreamHdrType::HDR_TYPE_NONE)
        stream.hdr_type = StreamHdrType::HDR_TYPE_HLG;
    }

    const auto transfer = stream.transferInferred ? AVCOL_TRC_UNSPECIFIED
                                                  : stream.colorTransferCharacteristic;
    stream.hdr_type = DynamicStreamHdrType(stream.dynamicHdrFormats, transfer, stream.hdr_type);
    if (stream.dynamicHdrFormats && candidate.videoPacketsSeen)
      logM(LOGDEBUG,
           "Initial HDR probe: stream {} formats={:#x} transfer={} "
           "(bufferedVisited={} videoPkts={} extraReadBytes=0)",
           index, stream.dynamicHdrFormats, static_cast<int>(transfer), ctx.visitedTotal,
           candidate.videoPacketsSeen);
  }
}

int CDVDDemuxFFmpeg::GetEditionCount()
{
  if (!m_pFormatContext)
    return 0;

  const AVDictionaryEntry* entry =
      av_dict_get(m_pFormatContext->metadata, "mkv_num_editions", nullptr, 0);
  if (entry && entry->value)
    return atoi(entry->value);

  return 0;
}

std::string CDVDDemuxFFmpeg::GetEditionName(int index)
{
  if (!m_pFormatContext)
    return "";

  const std::string key = "mkv_edition_" + std::to_string(index) + "_name";
  const AVDictionaryEntry* entry =
      av_dict_get(m_pFormatContext->metadata, key.c_str(), nullptr, 0);
  if (entry && entry->value && entry->value[0] != '\0')
    return entry->value;

  return "Edition " + std::to_string(index + 1);
}

/*
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>

extern "C"
{
#include <libavcodec/defs.h>
#include <libavutil/pixfmt.h>
}

namespace CAVS
{
inline constexpr size_t MAX_HEADER_BYTES = 64 * 1024;
inline constexpr int PROFILE_JIZHUN = 0x20;
inline constexpr int PROFILE_BROADCASTING = 0x48;

struct StreamMeta
{
  bool hasSeq{false};
  bool hasSde{false};
  bool hasPic{false};
  bool hasColorDescription{false};
  bool progressiveSequence{false};
  bool lowDelay{false};
  bool legacyDraft{false};
  int width{0};
  int height{0};
  int displayWidth{0};
  int displayHeight{0};
  int chromaFormat{0};
  uint8_t aspectRatioCode{0};
  uint8_t frameRateCode{0};
  int profile{AV_PROFILE_UNKNOWN};
  int level{AV_LEVEL_UNKNOWN};
  uint32_t bitDepth{0};
  AVFieldOrder fieldOrder{AV_FIELD_UNKNOWN};
  AVColorPrimaries colorPrimaries{AVCOL_PRI_UNSPECIFIED};
  AVColorTransferCharacteristic colorTransfer{AVCOL_TRC_UNSPECIFIED};
  AVColorSpace colorSpace{AVCOL_SPC_UNSPECIFIED};
  AVColorRange colorRange{AVCOL_RANGE_UNSPECIFIED};
};

struct PictureInfo
{
  uint8_t codingType{0}; // 0 = I, 1 = P, 2 = B
  uint8_t pictureDistance{0};
  bool progressiveFrame{true};
  bool pictureStructure{true}; // 1 = frame, 0 = field
  bool topFieldFirst{false};
  bool repeatFirstField{false};
  bool legacyDraft{false};
};

struct Unit
{
  const uint8_t* data;
  size_t size; // Includes the four-byte start code.
  uint8_t code;
};

namespace detail
{
inline size_t FindPrefix(const uint8_t* data, size_t size, size_t from)
{
  if (from > size || size - from < 3)
    return size;

  size_t pos = from + 2;
  while (pos < size)
  {
    const auto* one = static_cast<const uint8_t*>(std::memchr(data + pos, 1, size - pos));
    if (!one)
      break;
    pos = static_cast<size_t>(one - data);
    if (data[pos - 1] == 0 && data[pos - 2] == 0)
      return pos - 2;
    ++pos;
  }
  return size;
}

class Bits
{
public:
  Bits(const Unit& unit, bool unescape = false)
    : m_data(unit.data + 4), m_size(unit.size - 4), m_unescape(unescape)
  {
  }

  unsigned Read(unsigned count)
  {
    unsigned value = 0;
    while (count-- > 0)
    {
      if (m_byte == m_size)
      {
        m_valid = false;
        return 0;
      }
      value = (value << 1) | ((m_data[m_byte] >> (7 - m_offset)) & 1U);
      ++m_offset;
      // AVS1/AVS+ Annex A removes the low two bits of the physical byte 00 00 02.
      if (m_offset == 8 || (m_unescape && m_offset == 6 && m_data[m_byte] == 2 &&
                            m_byte >= 2 && m_data[m_byte - 1] == 0 && m_data[m_byte - 2] == 0))
      {
        ++m_byte;
        m_offset = 0;
      }
    }
    return value;
  }

  unsigned ExpGolomb(unsigned maxLeadingZeros)
  {
    unsigned zeros = 0;
    while (Read(1) == 0)
    {
      if (!m_valid || ++zeros > maxLeadingZeros)
      {
        m_valid = false;
        return 0;
      }
    }
    return ((1U << zeros) - 1) + Read(zeros);
  }

  bool Valid() const { return m_valid; }

  bool AtEnd() const { return m_valid && m_byte == m_size && m_offset == 0; }

  bool HasTrailingBits()
  {
    if (Read(1) == 0)
      return false;
    while (m_offset != 0)
    {
      if (Read(1) != 0)
        return false;
    }
    while (m_byte < m_size)
    {
      if (Read(8) != 0)
        return false;
    }
    return Valid();
  }

private:
  const uint8_t* m_data;
  size_t m_size;
  bool m_unescape;
  size_t m_byte{0};
  unsigned m_offset{0};
  bool m_valid{true};
};

inline bool ParseSequence(Bits& bits, StreamMeta& meta)
{
  const int profile = static_cast<int>(bits.Read(8));
  const int level = static_cast<int>(bits.Read(8));
  const bool progressiveSeq = bits.Read(1) != 0;
  const int width = static_cast<int>(bits.Read(14));
  const int height = static_cast<int>(bits.Read(14));
  const int chroma = static_cast<int>(bits.Read(2));
  const unsigned sample = bits.Read(3);
  const uint8_t aspect = static_cast<uint8_t>(bits.Read(4));
  const uint8_t frameRate = static_cast<uint8_t>(bits.Read(4));
  bits.Read(18); // bit_rate_lower
  if (bits.Read(1) != 1)
    return false;
  bits.Read(12); // bit_rate_upper
  const bool lowDelay = bits.Read(1) != 0;
  if (bits.Read(1) != 1)
    return false;
  bits.Read(18); // bbv_buffer_size
  bits.Read(3); // reserved_bits

  const bool legacyJizhun = profile == PROFILE_JIZHUN;
  const bool validChroma = chroma == 1 || chroma == 2 || (legacyJizhun && chroma == 0);
  const bool validSample = sample == 1 || sample == 2 || (legacyJizhun && sample == 0);
  if (!bits.Valid() || width <= 0 || height <= 0 || !validChroma || !validSample ||
      frameRate == 0 || frameRate > 8)
    return false;

  // Compliant GB/T 20090.2 / GY/T 257.1 streams terminate with next_start_code() 0x80.
  // Accept streams that stop right at the byte-aligned 112-bit sequence header too.
  if (!bits.AtEnd() && !bits.HasTrailingBits())
    return false;

  meta = {};
  meta.hasSeq = true;
  meta.profile = profile;
  meta.level = level;
  meta.progressiveSequence = progressiveSeq;
  meta.lowDelay = lowDelay;
  meta.legacyDraft = legacyJizhun && (chroma == 0 || sample == 0);
  meta.width = width;
  meta.height = height;
  meta.chromaFormat = chroma == 0 ? 1 : chroma;
  meta.bitDepth = sample == 2 ? 10 : 8;
  meta.aspectRatioCode = aspect;
  meta.frameRateCode = frameRate;
  if (progressiveSeq)
    meta.fieldOrder = AV_FIELD_PROGRESSIVE;
  return true;
}

inline bool ParseDisplay(Bits& bits, StreamMeta& meta)
{
  bits.Read(3); // video_format
  const bool fullRange = bits.Read(1) != 0;
  const bool hasDescription = bits.Read(1) != 0;
  unsigned primaries = 2;
  unsigned transfer = 2;
  unsigned matrix = 2;
  if (hasDescription)
  {
    primaries = bits.Read(8);
    transfer = bits.Read(8);
    matrix = bits.Read(8);
  }
  const int displayWidth = static_cast<int>(bits.Read(14));
  if (bits.Read(1) != 1)
    return false;
  const int displayHeight = static_cast<int>(bits.Read(14));
  bits.Read(2); // reserved_bits / stereo_packing_mode
  if (!bits.Valid() || displayWidth == 0 || displayHeight == 0)
    return false;
  if (!bits.AtEnd() && !bits.HasTrailingBits())
    return false;

  meta.hasSde = true;
  meta.displayWidth = displayWidth;
  meta.displayHeight = displayHeight;
  meta.hasColorDescription = hasDescription;
  meta.colorRange = fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  meta.colorPrimaries = primaries == 1 || (primaries >= 4 && primaries <= 8)
                            ? static_cast<AVColorPrimaries>(primaries)
                            : AVCOL_PRI_UNSPECIFIED;
  meta.colorTransfer = transfer == 1 || (transfer >= 4 && transfer <= 10)
                           ? static_cast<AVColorTransferCharacteristic>(transfer)
                           : AVCOL_TRC_UNSPECIFIED;
  meta.colorSpace = matrix == 1 || (matrix >= 4 && matrix <= 7)
                        ? static_cast<AVColorSpace>(matrix)
                        : AVCOL_SPC_UNSPECIFIED;
  return true;
}
} // namespace detail

template<typename Callback>
void ForEachUnit(const uint8_t* data, size_t size, Callback&& visit)
{
  if (!data)
    return;
  size_t start = detail::FindPrefix(data, size, 0);
  while (size - start >= 4)
  {
    const size_t next = detail::FindPrefix(data, size, start + 4);
    visit(Unit{data + start, next - start, data[start + 3]});
    start = next;
  }
}

inline bool ParseUnit(const Unit& unit, StreamMeta& meta)
{
  if (!unit.data || unit.size <= 4 || unit.size > MAX_HEADER_BYTES)
    return false;
  if (unit.code == 0xB0)
  {
    detail::Bits bits(unit);
    return detail::ParseSequence(bits, meta);
  }
  if (unit.code == 0xB5)
  {
    const unsigned id = unit.data[4] >> 4;
    if (id == 2)
    {
      detail::Bits bits(unit);
      bits.Read(4);
      return detail::ParseDisplay(bits, meta);
    }
  }
  return false;
}

inline bool IsPicture(const Unit& unit)
{
  return unit.code == 0xB3 || unit.code == 0xB6;
}

inline size_t FindPicture(const uint8_t* data, size_t size)
{
  if (!data)
    return size;
  size_t start = detail::FindPrefix(data, size, 0);
  while (size - start >= 4)
  {
    if (IsPicture({data + start, size - start, data[start + 3]}))
      return start;
    start = detail::FindPrefix(data, size, start + 4);
  }
  return size;
}

inline std::optional<PictureInfo> ParsePicture(const Unit& unit, const StreamMeta& seq)
{
  if (!unit.data || unit.size < 8 || !seq.hasSeq || !IsPicture(unit))
    return std::nullopt;

  detail::Bits bits(unit, true);
  bits.Read(16); // bbv_delay
  if (seq.profile == PROFILE_BROADCASTING)
  {
    if (bits.Read(1) != 1) // marker_bit
      return std::nullopt;
    bits.Read(7); // bbv_delay_extension
  }

  PictureInfo info{};
  if (unit.code == 0xB3)
  {
    if (bits.Read(1)) // time_code_flag
      bits.Read(24);

    // The marker is followed by picture_distance[8] and progressive_frame.
    // A progressive sequence requires progressive_frame == 1. The early
    // JiZhun draft omitted the marker and put progressive_frame one bit earlier.
    auto standard = bits;
    const bool marker = standard.Read(1) == 1;
    const bool canBeDraft = seq.profile == PROFILE_JIZHUN && seq.progressiveSequence &&
                            !seq.lowDelay;
    if (canBeDraft)
    {
      auto check = standard;
      check.Read(8);
      const bool progressive = check.Read(1) == 1;
      info.legacyDraft = seq.legacyDraft || (check.Valid() && (!marker || !progressive));
    }
    if (!info.legacyDraft)
    {
      if (!marker)
        return std::nullopt;
      bits = standard;
    }
  }
  else
  {
    const unsigned type = bits.Read(2);
    if (type != 1 && type != 2)
      return std::nullopt;
    info.codingType = static_cast<uint8_t>(type);
  }

  info.pictureDistance = static_cast<uint8_t>(bits.Read(8));
  if (seq.lowDelay)
    bits.ExpGolomb(15); // bbv_check_times < 65535
  info.progressiveFrame = bits.Read(1) != 0;
  info.pictureStructure = info.progressiveFrame ? true : (bits.Read(1) != 0);
  if (unit.code == 0xB6 && !info.pictureStructure)
    bits.Read(1); // advanced_pred_mode_disable
  info.topFieldFirst = bits.Read(1) != 0;
  info.repeatFirstField = bits.Read(1) != 0;

  if (!bits.Valid() || (seq.progressiveSequence && !info.progressiveFrame))
    return std::nullopt;
  return info;
}

inline AVFieldOrder FieldOrderFromPicture(const StreamMeta& seq, const PictureInfo& pic)
{
  if (seq.progressiveSequence || pic.progressiveFrame)
    return AV_FIELD_PROGRESSIVE;
  return pic.topFieldFirst ? AV_FIELD_TT : AV_FIELD_BB;
}

inline bool ObservePicture(StreamMeta& meta, const PictureInfo& pic)
{
  const AVFieldOrder order = FieldOrderFromPicture(meta, pic);
  const bool updateOrder = !meta.hasPic ||
                           (meta.fieldOrder == AV_FIELD_PROGRESSIVE &&
                            order != AV_FIELD_PROGRESSIVE);
  const bool changed = updateOrder || (!meta.legacyDraft && pic.legacyDraft);
  meta.hasPic = true;
  if (updateOrder)
    meta.fieldOrder = order;
  meta.legacyDraft |= pic.legacyDraft;
  return changed;
}

inline std::pair<int, int> FrameRate(uint8_t frameRateCode)
{
  switch (frameRateCode)
  {
    case 1:
      return {24000, 1001};
    case 2:
      return {24, 1};
    case 3:
      return {25, 1};
    case 4:
      return {30000, 1001};
    case 5:
      return {30, 1};
    case 6:
      return {50, 1};
    case 7:
      return {60000, 1001};
    case 8:
      return {60, 1};
    default:
      return {0, 0};
  }
}

inline bool SameSequenceConfig(const StreamMeta& a, const StreamMeta& b)
{
  return a.hasSeq && b.hasSeq && a.profile == b.profile && a.level == b.level &&
         a.progressiveSequence == b.progressiveSequence && a.lowDelay == b.lowDelay &&
         a.legacyDraft == b.legacyDraft && a.width == b.width && a.height == b.height &&
         a.chromaFormat == b.chromaFormat && a.bitDepth == b.bitDepth &&
         a.aspectRatioCode == b.aspectRatioCode && a.frameRateCode == b.frameRateCode;
}

inline double DisplayAspect(const StreamMeta& meta, int width, int height)
{
  if (width <= 0 || height <= 0)
    return 0.0;
  const double codedAspect = static_cast<double>(width) / height;
  double displayAspect;
  switch (meta.aspectRatioCode)
  {
    case 1: // square samples
      return codedAspect;
    case 2:
      displayAspect = 4.0 / 3.0;
      break;
    case 3:
      displayAspect = 16.0 / 9.0;
      break;
    case 4:
      displayAspect = 2.21;
      break;
    default:
      return 0.0;
  }
  if (meta.displayWidth > 0 && meta.displayHeight > 0)
    return codedAspect * (displayAspect * meta.displayHeight / meta.displayWidth);
  return displayAspect;
}
} // namespace CAVS

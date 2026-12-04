/*
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

#include "HevcSei.h"

extern "C"
{
#include <libavcodec/defs.h>
#include <libavutil/pixfmt.h>
}

namespace AVS2
{
inline constexpr size_t MAX_HEADER_BYTES = 64 * 1024;

struct StreamMeta
{
  bool hasSeq{false};
  bool hasSde{false};
  bool hasHdrStatic{false};
  bool hasColorDescription{false};
  int width{0};
  int height{0};
  int displayWidth{0};
  int displayHeight{0};
  int chromaFormat{0};
  uint8_t aspectRatioCode{0};
  int profile{AV_PROFILE_UNKNOWN};
  int level{AV_LEVEL_UNKNOWN};
  uint32_t bitDepth{0};
  bool lowDelay{false};
  bool temporalId{false};
  bool backgroundPictures{false};
  AVColorPrimaries colorPrimaries{AVCOL_PRI_UNSPECIFIED};
  AVColorTransferCharacteristic colorTransfer{AVCOL_TRC_UNSPECIFIED};
  AVColorSpace colorSpace{AVCOL_SPC_UNSPECIFIED};
  AVColorRange colorRange{AVCOL_RANGE_UNSPECIFIED};
  MasteringDisplayColourVolume mdcv{};
  ContentLightLevel cll{};
};

struct Unit
{
  const uint8_t* data;
  size_t size; // Includes the four-byte start code.
  uint8_t code;
};

inline bool IsSequenceBoundary(uint8_t code)
{
  return code == 0xb1 || code == 0xb7;
}

namespace detail
{
inline size_t FindPrefix(const uint8_t* data, size_t size, size_t from)
{
  if (from > size || size - from < 4)
    return size;

  size_t pos = from + 2;
  while (pos < size - 1)
  {
    const auto* one = static_cast<const uint8_t*>(std::memchr(data + pos, 1, size - 1 - pos));
    if (!one)
      break;
    pos = static_cast<size_t>(one - data);
    if (data[pos - 1] == 0 && data[pos - 2] == 0)
      return pos - 2;
    ++pos;
  }
  return size;
}

inline bool HasStartCode(const Unit& unit)
{
  return unit.data && unit.size >= 4 && unit.data[0] == 0 && unit.data[1] == 0 &&
         unit.data[2] == 1 && unit.data[3] == unit.code;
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
      // AVS2 Annex A removes the low two bits of the physical byte 00 00 02.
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

  bool HasTrailingBits(bool allowAlignedWithoutStop = false)
  {
    if (!Valid())
      return false;
    if (!allowAlignedWithoutStop || m_offset != 0 ||
        (m_byte < m_size && m_data[m_byte] != 0))
    {
      if (Read(1) != 1)
        return false;
      while (m_offset != 0)
      {
        if (Read(1) != 0)
          return false;
      }
    }
    // The start-code scanner leaves any intervening zero bytes in this unit.
    return std::all_of(m_data + m_byte, m_data + m_size, [](uint8_t byte) { return byte == 0; });
  }

private:
  const uint8_t* m_data;
  size_t m_size;
  bool m_unescape;
  size_t m_byte{0};
  unsigned m_offset{0};
  bool m_valid{true};
};

inline bool HasSequenceTail(const Bits& bits)
{
  // Broadcast, standard and xavs2 headers use one, two and three reserved bits,
  // respectively. xavs2 omits the stop bit when its reserved bits end on a byte boundary.
  for (unsigned reserved = 1; reserved <= 3; ++reserved)
  {
    Bits tail = bits;
    const unsigned value = tail.Read(reserved);
    if (tail.HasTrailingBits(reserved == 3 && value == 0))
      return true;
  }
  return false;
}

inline bool ParseSequence(Bits& bits, StreamMeta& meta)
{
  const int profile = bits.Read(8);
  const int level = bits.Read(8);
  bits.Read(2); // progressive_sequence, field_coded_sequence
  const int width = bits.Read(14);
  const int height = bits.Read(14);
  const int chroma = bits.Read(2);
  const unsigned sample = bits.Read(3);
  const unsigned encoding = (profile == 0x22 || profile == 0x32) ? bits.Read(3) : 1;
  const uint8_t aspect = bits.Read(4);
  bits.Read(4); // frame_rate_code
  if ((profile != 0x12 && profile != 0x20 && profile != 0x22 && profile != 0x30 &&
       profile != 0x32) ||
      width == 0 || height == 0 || chroma != 1 || (sample != 1 && sample != 2) ||
      (encoding != 1 && encoding != 2))
    return false;

  // A cached header is replayed to the decoder. Walk the variable-length tail as well,
  // so that a truncated reference configuration cannot replace a usable sequence.
  bits.Read(18); // bit_rate_lower
  if (bits.Read(1) != 1)
    return false;
  bits.Read(12); // bit_rate_upper
  const bool lowDelay = bits.Read(1) != 0;
  if (bits.Read(1) != 1)
    return false;
  const bool temporalId = bits.Read(1) != 0;
  bits.Read(18); // bbv_buffer_size
  const unsigned lcuSize = bits.Read(3);
  if (lcuSize < 4 || lcuSize > 6)
    return false;
  if (bits.Read(1) && bits.Read(1)) // weight_quant_enable_flag, load_seq_weight_quant_data_flag
  {
    for (unsigned i = 0; i < 4 * 4 + 8 * 8; ++i)
    {
      const unsigned weight = bits.ExpGolomb(8);
      if (weight == 0 || weight > 255)
        return false;
    }
  }
  const bool backgroundPictures = bits.Read(1) == 0;
  bits.Read(10); // remaining coding tool enable flags
  if (bits.Read(1) != 1)
    return false;
  const unsigned configurations = bits.Read(6);
  if (configurations > 32)
    return false;
  for (unsigned i = 0; i < configurations; ++i)
  {
    bits.Read(1); // refered_by_others_flag
    const unsigned references = bits.Read(3);
    bits.Read(6 * references);
    const unsigned removals = bits.Read(3);
    bits.Read(6 * removals);
    if (bits.Read(1) != 1)
      return false;
  }
  if (!lowDelay)
    bits.Read(5); // output_reorder_delay
  bits.Read(1); // cross_slice_loopfilter_enable_flag
  if ((profile == 0x30 || profile == 0x32) && backgroundPictures)
    bits.Read(1); // bcbr_enable_flag
  if (!HasSequenceTail(bits))
    return false;

  meta.hasSeq = true;
  meta.profile = profile;
  meta.level = level;
  meta.width = width;
  meta.height = height;
  meta.aspectRatioCode = aspect;
  meta.chromaFormat = chroma;
  meta.bitDepth = 6 + 2 * encoding;
  meta.lowDelay = lowDelay;
  meta.temporalId = temporalId;
  meta.backgroundPictures = backgroundPictures;
  return true;
}

inline bool ParseDisplay(Bits& bits, StreamMeta& meta)
{
  bits.Read(3); // video_format
  const bool fullRange = bits.Read(1) != 0;
  const bool hasDescription = bits.Read(1) != 0;
  unsigned primaries = 2, transfer = 2, matrix = 2;
  if (hasDescription)
  {
    primaries = bits.Read(8);
    transfer = bits.Read(8);
    matrix = bits.Read(8);
  }
  const int displayWidth = bits.Read(14);
  if (bits.Read(1) != 1)
    return false;
  const int displayHeight = bits.Read(14);
  if (bits.Read(1)) // td_mode_flag
    bits.Read(9); // td_packing_mode, view_reverse_flag
  if (!bits.HasTrailingBits())
    return false;

  meta.hasSde = true;
  meta.displayWidth = displayWidth;
  meta.displayHeight = displayHeight;
  meta.hasColorDescription = hasDescription;
  meta.colorRange = fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  // These AVS2 codes match FFmpeg directly. AVS2 transfer 13 has no FFmpeg equivalent.
  meta.colorPrimaries = primaries == 1 || (primaries >= 4 && primaries <= 9)
                            ? static_cast<AVColorPrimaries>(primaries)
                            : AVCOL_PRI_UNSPECIFIED;
  if (transfer == 11)
    meta.colorTransfer = AVCOL_TRC_BT2020_12;
  else if (transfer == 12)
    meta.colorTransfer = AVCOL_TRC_SMPTE2084;
  else if (transfer == 14)
    meta.colorTransfer = AVCOL_TRC_ARIB_STD_B67;
  else if (transfer == 1 || (transfer >= 4 && transfer <= 10))
    meta.colorTransfer = static_cast<AVColorTransferCharacteristic>(transfer);
  else
    meta.colorTransfer = AVCOL_TRC_UNSPECIFIED;
  if (matrix == 8)
    meta.colorSpace = AVCOL_SPC_BT2020_NCL;
  else if (matrix == 9)
    meta.colorSpace = AVCOL_SPC_BT2020_CL;
  else if (matrix == 1 || (matrix >= 4 && matrix <= 7))
    meta.colorSpace = static_cast<AVColorSpace>(matrix);
  else
    meta.colorSpace = AVCOL_SPC_UNSPECIFIED;
  return true;
}

inline bool ParseMastering(Bits& bits, StreamMeta& meta)
{
  uint16_t fields[12];
  for (auto& field : fields)
  {
    field = static_cast<uint16_t>(bits.Read(16));
    if (bits.Read(1) != 1)
      return false;
  }
  bits.Read(16); // reserved_bits
  if (!bits.HasTrailingBits())
    return false;
  for (unsigned i = 0; i < 8; ++i)
    if (fields[i] > 50000)
      return false;

  // AVS2 and Kodi both use G, B, R and 1/50000 chromaticity coordinates.
  for (unsigned i = 0; i < 3; ++i)
    meta.mdcv.displayPrimaries[i] = {fields[2 * i], fields[2 * i + 1]};
  meta.mdcv.whitePoint = {fields[6], fields[7]};
  meta.mdcv.maxLuminance = fields[8]; // cd/m²
  meta.mdcv.minLuminance = fields[9]; // 1/10000 cd/m²
  meta.cll = {fields[10], fields[11]};
  meta.hasHdrStatic = true;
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
  if (unit.size <= 4 || unit.size > MAX_HEADER_BYTES || !detail::HasStartCode(unit))
    return false;
  if (unit.code == 0xB0)
  {
    detail::Bits bits(unit);
    return detail::ParseSequence(bits, meta);
  }
  if (unit.code == 0xB5)
  {
    const unsigned id = unit.data[4] >> 4;
    // AVS2 Annex A exempts sequence headers and sequence display extensions.
    detail::Bits bits(unit, id == 10);
    bits.Read(4);
    if (id == 2)
      return detail::ParseDisplay(bits, meta);
    if (id == 10)
      return detail::ParseMastering(bits, meta);
  }
  return false;
}

inline bool IsPicture(const Unit& unit)
{
  // Both picture types contain at least bbv_delay (32), picture flags and DOI (8).
  return (unit.code == 0xB3 || unit.code == 0xB6) && unit.size >= 10 && detail::HasStartCode(unit);
}

struct PictureTiming
{
  int doi;
  int delay;
  bool output;
};

inline std::optional<PictureTiming> PictureOrder(const Unit& unit, const StreamMeta& seq)
{
  if (!seq.hasSeq || !IsPicture(unit))
    return std::nullopt;

  detail::Bits bits(unit, true);
  bits.Read(32); // bbv_delay
  bool output = true;
  if (unit.code == 0xB3)
  {
    if (bits.Read(1)) // time_code_flag
      bits.Read(24);
    if (seq.backgroundPictures && bits.Read(1)) // scene_picture_flag
      output = bits.Read(1) != 0; // scene_picture_output_flag
  }
  else
  {
    const unsigned type = bits.Read(2);
    if (type == 0)
      return std::nullopt;
    if (seq.backgroundPictures && (type == 3 || (type == 1 && !bits.Read(1))))
      bits.Read(1); // scene_reference_enable_flag
  }
  const unsigned doi = bits.Read(8);
  if (seq.temporalId)
    bits.Read(3);
  const unsigned delay = seq.lowDelay || !output ? 0 : bits.ExpGolomb(6);
  if (!bits.Valid() || delay >= 64)
    return std::nullopt;
  // The constant output_reorder_delay cancels when comparing pictures in one sequence.
  return PictureTiming{static_cast<int>(doi), static_cast<int>(delay), output};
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
  // The signalled DAR applies to the sequence display rectangle. Derive its SAR
  // and apply it to the complete coded picture passed to Kodi.
  if (meta.displayWidth > 0 && meta.displayHeight > 0)
    return codedAspect * (displayAspect * meta.displayHeight / meta.displayWidth);
  return displayAspect;
}
} // namespace AVS2

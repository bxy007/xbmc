/*
 *  Copyright (C) 2024 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "HevcSei.h"
#include "HDR10Plus.h"

#include <algorithm>
#include <limits>

namespace
{
constexpr uint8_t SEI_TYPE_USER_DATA_REGISTERED_ITU_T_T35 = 4;
constexpr uint8_t SEI_TYPE_MASTERING_DISPLAY_COLOUR_VOLUME = 137;
constexpr uint8_t SEI_TYPE_CONTENT_LIGHT_LEVEL_INFO = 144;
// ITU-T H.265 Annex D alternative_transfer_characteristics payload type.
constexpr uint8_t SEI_TYPE_ALTERNATIVE_TRANSFER_CHARACTERISTICS = 147;

bool IsRbspTrailingBits(const uint8_t* next, const uint8_t* end)
{
  return next < end && *next == 0x80 &&
         std::all_of(next + 1, end, [](uint8_t byte) { return byte == 0x00; });
}

template<typename T>
bool ReadSeiValue(const uint8_t*& next, const uint8_t* end, T& value)
{
  while (next < end)
  {
    const uint8_t byte = *next++;
    if (value > std::numeric_limits<T>::max() - byte)
      return false;
    value += byte;
    if (byte != 0xff)
      return true;
  }
  return false;
}

bool HasContainedPayload(
  const CHevcSei& sei,
  const std::vector<uint8_t>& buf,
  size_t minSize = 0)
{
  return sei.m_payloadSize >= minSize && sei.m_payloadOffset <= buf.size() &&
         sei.m_payloadSize <= buf.size() - sei.m_payloadOffset;
}

bool HasHdr10PlusPayload(
  const CHevcSei& sei,
  const std::vector<uint8_t>& buf)
{
  return (sei.m_payloadType == SEI_TYPE_USER_DATA_REGISTERED_ITU_T_T35) &&
         HasContainedPayload(sei, buf, 7);
}

bool IsHdr10PlusSeiMessage(
  const CHevcSei& sei,
  const std::vector<uint8_t>& buf)
{
  if (!HasHdr10PlusPayload(sei, buf)) return false;

  CBitstreamReader br(buf.data() + sei.m_payloadOffset, sei.m_payloadSize);
  const auto itu_t_t35_country_code = br.ReadBits(8);
  const auto itu_t_t35_terminal_provider_code = br.ReadBits(16);
  const auto itu_t_t35_terminal_provider_oriented_code = br.ReadBits(16);

  // United States, Samsung Electronics America, ST 2094-40
  if ((itu_t_t35_country_code == 0xB5) &&
      (itu_t_t35_terminal_provider_code == 0x003C) &&
      (itu_t_t35_terminal_provider_oriented_code == 0x0001))
  {
    const auto application_identifier = br.ReadBits(8);
    const auto application_version = br.ReadBits(8);

    return (application_identifier == 4) &&
           (application_version <= 1);
  }

  return false;
}

bool IsHdrVividSeiMessage(
  const CHevcSei& sei,
  const std::vector<uint8_t>& buf)
{
  if (sei.m_payloadType != SEI_TYPE_USER_DATA_REGISTERED_ITU_T_T35 ||
      !HasContainedPayload(sei, buf, 5))
    return false;

  CBitstreamReader br(buf.data() + sei.m_payloadOffset, sei.m_payloadSize);
  if (br.ReadBits(8) != 0x26)
    return false;

  const auto itu_t_t35_terminal_provider_code = br.ReadBits(16);
  const auto itu_t_t35_terminal_provider_oriented_code = br.ReadBits(16);

  return (itu_t_t35_terminal_provider_code == 0x0004) &&
         (itu_t_t35_terminal_provider_oriented_code == 0x0005);
}

std::optional<HdrVividStats> ExtractHdrVivid(const CHevcSei& message,
                                             const std::vector<uint8_t>& buf)
{
  if (!IsHdrVividSeiMessage(message, buf))
    return std::nullopt;

  CBitstreamReader br(buf.data() + message.m_payloadOffset, message.m_payloadSize);
  br.SkipBits(8 + 16 + 16);
  if (br.AvailableBits() < 8 + 12 * 4)
    return std::nullopt;

  const auto systemStartCode = br.ReadBits(8);
  if (systemStartCode < 1 || systemStartCode > 7)
    return std::nullopt;

  HdrVividStats stats;
  stats.minimum_maxrgb = static_cast<uint16_t>(br.ReadBits(12));
  stats.average_maxrgb = static_cast<uint16_t>(br.ReadBits(12));
  br.SkipBits(12);
  stats.maximum_maxrgb = static_cast<uint16_t>(br.ReadBits(12));
  if (stats.minimum_maxrgb > stats.average_maxrgb ||
      stats.average_maxrgb > stats.maximum_maxrgb)
    return std::nullopt;
  return stats;
}

std::optional<Hdr10PlusMetadata> ExtractHdr10Plus(const CHevcSei& message,
                                                  const std::vector<uint8_t>& buf)
{
  if (!IsHdr10PlusSeiMessage(message, buf)) return std::nullopt;

  CBitstreamReader br(buf.data() + message.m_payloadOffset, message.m_payloadSize);
  return hdr10plus_sei_to_metadata(br);
}

std::optional<MasteringDisplayColourVolume> ExtractMasteringDisplayColourVolume(
  const CHevcSei& message,
  const std::vector<uint8_t>& buf)
{
  if (!HasContainedPayload(message, buf, 24)) return std::nullopt;

  CBitstreamReader br(buf.data() + message.m_payloadOffset, message.m_payloadSize);

  MasteringDisplayColourVolume metadata;

  for (int i = 0; i < 3; ++i)
  {
    metadata.displayPrimaries[i].x = br.ReadBits(16);
    metadata.displayPrimaries[i].y = br.ReadBits(16);
  }

  metadata.whitePoint.x = br.ReadBits(16);
  metadata.whitePoint.y = br.ReadBits(16);

  const uint32_t maxLuminanceRaw = br.ReadBits(32);
  const uint32_t minLuminanceRaw = br.ReadBits(32);
  metadata.maxLuminance = static_cast<uint32_t>(maxLuminanceRaw) / 10000.0f;
  metadata.minLuminance = static_cast<uint32_t>(minLuminanceRaw);

  return metadata;
}

std::optional<ContentLightLevel> ExtractContentLightLevel(const CHevcSei& message,
                                                          const std::vector<uint8_t>& buf)
{
  if (!HasContainedPayload(message, buf, 4)) return std::nullopt;

  CBitstreamReader br(buf.data() + message.m_payloadOffset, message.m_payloadSize);
  uint16_t maxCLL = br.ReadBits(16);
  uint16_t maxFALL = br.ReadBits(16);

  return ContentLightLevel{maxCLL, maxFALL};
}

std::optional<uint8_t> ExtractAlternativeTransferCharacteristics(const CHevcSei& message,
                                                                 const std::vector<uint8_t>& buf)
{
  if (!HasContainedPayload(message, buf, 1)) return std::nullopt;

  CBitstreamReader br(buf.data() + message.m_payloadOffset, message.m_payloadSize);
  return static_cast<uint8_t>(br.ReadBits(8));
}

CHevcSei::Metadata ExtractMetadata(const std::vector<CHevcSei>& messages,
                                   const std::vector<uint8_t>& buf)
{
  CHevcSei::Metadata metadata;

  for (const CHevcSei& sei : messages)
  {
    switch (sei.m_payloadType)
    {
      case SEI_TYPE_USER_DATA_REGISTERED_ITU_T_T35:
        if (!metadata.hdr10Plus)
          metadata.hdr10Plus = ExtractHdr10Plus(sei, buf);
        if (!metadata.hdrVivid)
          metadata.hdrVivid = ExtractHdrVivid(sei, buf);
        break;
      case SEI_TYPE_MASTERING_DISPLAY_COLOUR_VOLUME:
        if (!metadata.masteringDisplayColourVolume)
          metadata.masteringDisplayColourVolume = ExtractMasteringDisplayColourVolume(sei, buf);
        break;
      case SEI_TYPE_CONTENT_LIGHT_LEVEL_INFO:
        if (!metadata.contentLightLevel)
          metadata.contentLightLevel = ExtractContentLightLevel(sei, buf);
        break;
      case SEI_TYPE_ALTERNATIVE_TRANSFER_CHARACTERISTICS:
        if (!metadata.alternativeTransferCharacteristics)
          metadata.alternativeTransferCharacteristics =
            ExtractAlternativeTransferCharacteristics(sei, buf);
        break;
      default:
        break;
    }

    if (metadata.hdr10Plus && metadata.hdrVivid && metadata.masteringDisplayColourVolume &&
        metadata.contentLightLevel && metadata.alternativeTransferCharacteristics)
      break;
  }

  return metadata;
}
} // namespace

void HevcAddStartCodeEmulationPrevention3Byte(
  std::vector<uint8_t>& buf)
{
  size_t i = 0;

  while (i < buf.size())
  {
    if (i > 2 && buf[i - 2] == 0 && buf[i - 1] == 0 && buf[i] <= 3)
      buf.insert(buf.begin() + i, 3);

    i += 1;
  }
}

void HevcClearStartCodeEmulationPrevention3Byte(
  const uint8_t* buf,
  const size_t len,
  std::vector<uint8_t>& out)
{
  out.clear();
  if (len == 0)
    return;

  out.reserve(len);

  size_t chunk_start = 0;
  for (size_t i = 2; i < len; i++)
  {
    if (buf[i] == 0x03 && buf[i - 1] == 0x00 && buf[i - 2] == 0x00)
    {
      if (i > chunk_start)
        out.insert(out.end(), buf + chunk_start, buf + i);
      chunk_start = i + 1;
    }
  }
  if (chunk_start < len)
    out.insert(out.end(), buf + chunk_start, buf + len);
}

bool CHevcSei::ParseSeiMessage(const uint8_t* buf,
                               const uint8_t* end,
                               const uint8_t*& next,
                               std::vector<CHevcSei>& messages)
{
  CHevcSei sei;
  sei.m_msgOffset = next - buf;
  if (!ReadSeiValue(next, end, sei.m_payloadType) ||
      !ReadSeiValue(next, end, sei.m_payloadSize) ||
      sei.m_payloadSize > static_cast<size_t>(end - next))
    return false;

  sei.m_payloadOffset = next - buf;
  next += sei.m_payloadSize;
  messages.emplace_back(sei);
  return true;
}

std::vector<CHevcSei> CHevcSei::ParseSeiRbspInternal(
  const uint8_t* buf,
  const size_t len)
{
  std::vector<CHevcSei> messages;
  ParseSeiRbspInternalInto(buf, len, messages);
  return messages;
}

void CHevcSei::ParseSeiRbspInternalInto(
  const uint8_t* buf,
  const size_t len,
  std::vector<CHevcSei>& messages,
  size_t nalHeaderSize)
{
  messages.clear();

  if (len < nalHeaderSize + 2)
    return;

  const uint8_t* next = buf + nalHeaderSize;
  const uint8_t* const end = buf + len;
  while (next < end && !IsRbspTrailingBits(next, end))
  {
    if (!ParseSeiMessage(buf, end, next, messages))
      break;
  }
}

std::vector<CHevcSei> CHevcSei::ParseSeiRbsp(
  const uint8_t* buf,
  const size_t len)
{
  return ParseSeiRbspInternal(buf, len);
}

std::vector<CHevcSei> CHevcSei::ParseSeiRbspUnclearedEmulation(
  const uint8_t* inData,
  const size_t inDataLen,
  std::vector<uint8_t>& buf)
{
  HevcClearStartCodeEmulationPrevention3Byte(inData, inDataLen, buf);
  return ParseSeiRbsp(buf.data(), buf.size());
}

CHevcSei::Metadata CHevcSei::ExtractMetadata(const uint8_t* inData,
                                             const size_t inDataLen,
                                             size_t nalHeaderSize)
{
  std::vector<uint8_t> buf;
  std::vector<CHevcSei> messages;
  HevcClearStartCodeEmulationPrevention3Byte(inData, inDataLen, buf);
  ParseSeiRbspInternalInto(buf.data(), buf.size(), messages, nalHeaderSize);
  return ::ExtractMetadata(messages, buf);
}

CHevcSei::Metadata CHevcSei::ExtractMetadata(const uint8_t* inData,
                                             const size_t inDataLen,
                                             std::vector<uint8_t>& buf,
                                             std::vector<CHevcSei>& messages)
{
  HevcClearStartCodeEmulationPrevention3Byte(inData, inDataLen, buf);
  ParseSeiRbspInternalInto(buf.data(), buf.size(), messages);
  return ::ExtractMetadata(messages, buf);
}

const std::vector<uint8_t> CHevcSei::RemoveHdr10PlusFromSeiNalu(
  const uint8_t* inData,
  const size_t inDataLen)
{
  std::vector<uint8_t> buf;
  auto messages = CHevcSei::ParseSeiRbspUnclearedEmulation(inData, inDataLen, buf);
  const auto hdr10Plus = std::find_if(messages.cbegin(), messages.cend(),
                         [&buf](const CHevcSei& sei) { return IsHdr10PlusSeiMessage(sei, buf); });

  if (hdr10Plus != messages.cend())
  {
    if (messages.size() > 1)
    {
      // Multiple SEI messages in NALU, remove only the HDR10+ one
      buf.erase(std::next(buf.begin(), hdr10Plus->m_msgOffset),
                std::next(buf.begin(), hdr10Plus->m_payloadOffset + hdr10Plus->m_payloadSize));
      HevcAddStartCodeEmulationPrevention3Byte(buf);
    }
    else
    {
      // Single SEI message in NALU
      buf.clear();
    }
  }
  else
  {
    // No HDR10+
    buf.clear();
  }

  return buf;
}

const std::vector<uint8_t> CHevcSei::RemoveHdrVividFromSeiNalu(
  const uint8_t* inData,
  const size_t inDataLen)
{
  std::vector<uint8_t> buf;
  auto messages = CHevcSei::ParseSeiRbspUnclearedEmulation(inData, inDataLen, buf);
  const auto vivid = std::find_if(messages.cbegin(), messages.cend(),
                      [&buf](const CHevcSei& sei) { return IsHdrVividSeiMessage(sei, buf); });

  if (vivid != messages.cend())
  {
    if (messages.size() > 1)
    {
      buf.erase(std::next(buf.begin(), vivid->m_msgOffset),
                std::next(buf.begin(), vivid->m_payloadOffset + vivid->m_payloadSize));
      HevcAddStartCodeEmulationPrevention3Byte(buf);
    }
    else
    {
      buf.clear();
    }
  }
  else
  {
    buf.clear();
  }

  return buf;
}

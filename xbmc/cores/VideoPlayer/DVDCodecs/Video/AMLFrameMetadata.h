/*
 *  Copyright (C) 2026 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/VideoPlayer/DVDStreamInfo.h"
#include "utils/Base64.h"
#include "utils/HDR10.h"
#include "utils/TimeUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

extern "C"
{
#include <libavutil/dovi_meta.h>
#include <libavutil/mastering_display_metadata.h>
}

#include "aom_codec.h"

struct AMLFrameMetadata
{
  std::string doviConfig;
  std::vector<std::string> flags;
  std::string structure;
  std::string doviRpu;
  std::string hdr10pSei;
  std::string hdrMdcv;
  std::string hdrCll;

  bool operator==(const AMLFrameMetadata& other) const
  {
    return doviConfig == other.doviConfig && flags == other.flags &&
           structure == other.structure && doviRpu == other.doviRpu &&
           hdr10pSei == other.hdr10pSei && hdrMdcv == other.hdrMdcv && hdrCll == other.hdrCll;
  }

  bool operator!=(const AMLFrameMetadata& other) const { return !(*this == other); }

  void Inherit(const AMLFrameMetadata& prev)
  {
    if (doviRpu.empty())
      doviRpu = prev.doviRpu;
    if (hdr10pSei.empty())
      hdr10pSei = prev.hdr10pSei;
    if (hdrMdcv.empty())
      hdrMdcv = prev.hdrMdcv;
    if (hdrCll.empty())
      hdrCll = prev.hdrCll;
  }

  std::string ComposeSideData() const
  {
    std::string flagsJson;
    for (const auto& flag : flags)
    {
      flagsJson += flagsJson.empty() ? '[' : ',';
      flagsJson += '"';
      flagsJson += flag;
      flagsJson += '"';
    }
    if (!flagsJson.empty())
      flagsJson += ']';

    const std::pair<const char*, const std::string*> entries[] = {
        {"dovi.config", &doviConfig}, {"structure", &structure},
        {"dovi.rpu", &doviRpu},       {"hdr10plus", &hdr10pSei},
        {"mdcv", &hdrMdcv},           {"cll", &hdrCll}};
    std::string json;
    if (!flagsJson.empty())
    {
      json += "{\"flags\":";
      json += flagsJson;
    }
    for (const auto& [key, value] : entries)
    {
      if (value->empty())
        continue;
      json += json.empty() ? "{\"" : ",\"";
      json += key;
      json += "\":\"";
      json += *value;
      json += '"';
    }
    if (!json.empty())
      json += '}';
    return json;
  }
};

class CAMLFrameMetadataStore
{
public:
  static CAMLFrameMetadataStore& GetInstance()
  {
    static CAMLFrameMetadataStore store;
    return store;
  }

  uint32_t Register()
  {
    std::lock_guard lock(m_lock);
    m_owner = ++m_nextToken;
    m_meta = {};
    return m_owner;
  }

  void Unregister(uint32_t token)
  {
    std::lock_guard lock(m_lock);
    if (m_owner == token)
    {
      m_owner = 0;
      m_meta = {};
    }
  }

  void Publish(uint32_t token, const AMLFrameMetadata& meta)
  {
    std::lock_guard lock(m_lock);
    if (token != 0 && m_owner == token && !(m_meta == meta))
      m_meta = meta;
  }

  AMLFrameMetadata Get() const
  {
    std::lock_guard lock(m_lock);
    return m_meta;
  }

private:
  CAMLFrameMetadataStore() = default;

  mutable std::mutex m_lock;
  AMLFrameMetadata m_meta;
  uint32_t m_owner{0};
  uint32_t m_nextToken{0};
};

class CAMLFrameMetadataSequencer
{
public:
  void Commit(double pts, const AMLFrameMetadata& meta)
  {
    if (!m_queue.empty() && pts + BACKWARD_JUMP < m_queue.rbegin()->first)
      m_queue.clear();
    m_queue[pts] = meta;
    if (m_queue.size() > MAX_DEPTH)
      Compact();
    while (m_queue.size() > MAX_DEPTH)
      m_queue.erase(std::prev(m_queue.end()));
  }

  bool Consume(double pts, AMLFrameMetadata& meta)
  {
    auto it = m_queue.upper_bound(pts + PTS_TOLERANCE);
    if (it == m_queue.begin())
      return false;
    --it;
    meta = it->second;
    m_queue.erase(m_queue.begin(), std::next(it));
    return true;
  }

  bool Empty() const { return m_queue.empty(); }

  void Reset() { m_queue.clear(); }

private:
  void Compact()
  {
    if (m_queue.size() <= REORDER_MARGIN)
      return;
    const auto stop = std::prev(m_queue.end(), REORDER_MARGIN);
    for (auto it = std::next(m_queue.begin()); it != stop;)
    {
      if (it->second == std::prev(it)->second)
        it = m_queue.erase(it);
      else
        ++it;
    }
  }

  static constexpr double PTS_TOLERANCE = 1000.0;
  static constexpr double BACKWARD_JUMP = 5000000.0;
  static constexpr size_t MAX_DEPTH = 512;
  static constexpr size_t REORDER_MARGIN = 64;

  std::map<double, AMLFrameMetadata> m_queue;
};

inline const std::string& AMLGetCachedSideData()
{
  thread_local std::string cached;
  thread_local unsigned int cachedFrameTime = 0;
  thread_local bool cachedOnce = false;

  const unsigned int frameTime = CTimeUtils::GetFrameTime();
  if (!cachedOnce || frameTime != cachedFrameTime)
  {
    cached = CAMLFrameMetadataStore::GetInstance().Get().ComposeSideData();
    cachedFrameTime = frameTime;
    cachedOnce = true;
  }
  return cached;
}

enum
{
  HEVC_NAL_SEI_PREFIX = 39,
  HEVC_NAL_UNSPEC62 = 62
};

enum
{
  SEI_PAYLOAD_REGISTERED_ITU_T_T35 = 4,
  SEI_PAYLOAD_MASTERING_DISPLAY_COLOUR_VOLUME = 137,
  SEI_PAYLOAD_CONTENT_LIGHT_LEVEL_INFO = 144
};

inline bool AMLIsHdr10PlusT35(const uint8_t* data, size_t size)
{
  return size >= 8 && data[0] == 0xb5 && data[1] == 0x00 && data[2] == 0x3c &&
         data[3] == 0x00 && data[4] == 0x01 && data[5] == 0x04;
}

inline void AMLLatchHdr10PlusT35(const uint8_t* data, size_t size, AMLFrameMetadata& meta)
{
  if (data && AMLIsHdr10PlusT35(data, size))
    meta.hdr10pSei =
        Base64::Encode(reinterpret_cast<const char*>(data), static_cast<unsigned int>(size));
}

inline void AMLLatchHevcDoviRpu(const uint8_t* data,
                                size_t size,
                                int nalLengthSize,
                                AMLFrameMetadata& meta)
{
  if (!data || size < 4)
    return;

  if (nalLengthSize >= 1 && nalLengthSize <= 4)
  {
    size_t pos = 0;
    while (pos + nalLengthSize <= size)
    {
      uint32_t len = 0;
      for (int i = 0; i < nalLengthSize; ++i)
        len = (len << 8) | data[pos + i];
      pos += nalLengthSize;
      if (len == 0 || len > size - pos)
        return;
      if (((data[pos] >> 1) & 0x3f) == HEVC_NAL_UNSPEC62)
      {
        meta.doviRpu = Base64::Encode(reinterpret_cast<const char*>(data + pos), len);
        return;
      }
      pos += len;
    }
    return;
  }

  size_t nal = SIZE_MAX;
  for (size_t i = 0; i + 2 < size; ++i)
  {
    if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1)
      continue;
    if (nal != SIZE_MAX && ((data[nal] >> 1) & 0x3f) == HEVC_NAL_UNSPEC62)
    {
      size_t end = i;
      while (end > nal && data[end - 1] == 0)
        end--;
      meta.doviRpu = Base64::Encode(reinterpret_cast<const char*>(data + nal),
                                    static_cast<unsigned int>(end - nal));
      return;
    }
    nal = i + 3;
    i += 2;
  }
  if (nal != SIZE_MAX && nal < size && ((data[nal] >> 1) & 0x3f) == HEVC_NAL_UNSPEC62)
  {
    size_t end = size;
    while (end > nal && data[end - 1] == 0)
      end--;
    meta.doviRpu = Base64::Encode(reinterpret_cast<const char*>(data + nal),
                                  static_cast<unsigned int>(end - nal));
  }
}

inline void AMLLatchHevcSei(const uint8_t* data,
                            size_t size,
                            int nalLengthSize,
                            AMLFrameMetadata& meta)
{
  if (!data || size < 4)
    return;

  const auto parseSeiNal = [&meta](const uint8_t* nal, size_t len)
  {
    if (len < 3 || ((nal[0] >> 1) & 0x3f) != HEVC_NAL_SEI_PREFIX)
      return;

    std::vector<uint8_t> rbsp;
    rbsp.reserve(len);
    for (size_t i = 2; i < len; ++i)
    {
      if (i + 2 < len && nal[i] == 0 && nal[i + 1] == 0 && nal[i + 2] == 3)
      {
        rbsp.push_back(0);
        rbsp.push_back(0);
        i += 2;
      }
      else
        rbsp.push_back(nal[i]);
    }

    size_t p = 0;
    const size_t end = rbsp.size();
    while (p + 2 < end)
    {
      uint32_t type = 0;
      while (p < end && rbsp[p] == 0xFF)
      {
        type += 255;
        ++p;
      }
      if (p >= end)
        break;
      type += rbsp[p++];

      uint32_t payload = 0;
      while (p < end && rbsp[p] == 0xFF)
      {
        payload += 255;
        ++p;
      }
      if (p >= end)
        break;
      payload += rbsp[p++];
      if (payload > end - p)
        break;

      if (type == SEI_PAYLOAD_REGISTERED_ITU_T_T35)
        AMLLatchHdr10PlusT35(rbsp.data() + p, payload, meta);
      else if (type == SEI_PAYLOAD_MASTERING_DISPLAY_COLOUR_VOLUME && payload >= 24)
        meta.hdrMdcv = Base64::Encode(reinterpret_cast<const char*>(rbsp.data() + p), payload);
      else if (type == SEI_PAYLOAD_CONTENT_LIGHT_LEVEL_INFO && payload >= 4)
        meta.hdrCll = Base64::Encode(reinterpret_cast<const char*>(rbsp.data() + p), payload);
      p += payload;
    }
  };

  if (nalLengthSize >= 1 && nalLengthSize <= 4)
  {
    size_t pos = 0;
    while (pos + nalLengthSize <= size)
    {
      uint32_t len = 0;
      for (int i = 0; i < nalLengthSize; ++i)
        len = (len << 8) | data[pos + i];
      pos += nalLengthSize;
      if (len == 0 || len > size - pos)
        break;
      parseSeiNal(data + pos, len);
      pos += len;
    }
  }
  else
  {
    size_t nal = SIZE_MAX;
    for (size_t i = 0; i + 2 < size; ++i)
    {
      if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1)
        continue;
      if (nal != SIZE_MAX)
      {
        size_t end = i;
        while (end > nal && data[end - 1] == 0)
          end--;
        parseSeiNal(data + nal, end - nal);
      }
      nal = i + 3;
      i += 2;
    }
    if (nal != SIZE_MAX && nal < size)
      parseSeiNal(data + nal, size - nal);
  }
}

inline bool AMLReadLeb128(const uint8_t* data, size_t end, size_t& pos, uint64_t& value)
{
  value = 0;
  for (int i = 0; i < 8; ++i)
  {
    if (pos >= end)
      return false;
    const uint8_t b = data[pos++];
    value |= static_cast<uint64_t>(b & 0x7f) << (7 * i);
    if (!(b & 0x80))
      return true;
  }
  return false;
}

inline size_t AMLAv1T35PayloadLength(const uint8_t* data, size_t size)
{
  size_t len = 0;
  for (size_t i = 0; i < size; ++i)
    if (data[i])
      len = i;
  return len;
}

inline void AMLLatchAv1Metadata(const uint8_t* data, size_t size, AMLFrameMetadata& meta)
{
  if (!data)
    return;

  size_t pos = 0;
  while (pos < size)
  {
    const uint8_t hdr = data[pos];
    if (hdr & 0x80)
      return;
    const int type = (hdr >> 3) & 0x0f;
    const bool extension = hdr & 0x04;
    const bool hasSize = hdr & 0x02;
    pos++;
    if (extension)
      pos++;
    if (pos >= size)
      return;
    uint64_t obuSize = 0;
    if (hasSize)
    {
      if (!AMLReadLeb128(data, size, pos, obuSize))
        return;
    }
    else
      obuSize = size - pos;
    if (obuSize > size - pos)
      return;

    if (type == OBU_METADATA)
    {
      const size_t obuEnd = pos + obuSize;
      size_t p = pos;
      uint64_t metadataType = 0;
      if (AMLReadLeb128(data, obuEnd, p, metadataType))
      {
        const size_t len = obuEnd - p;
        if (metadataType == OBU_METADATA_TYPE_ITUT_T35)
        {
          if (len >= 34 && data[p] == 0xb5 && data[p + 1] == 0x00 && data[p + 2] == 0x3b &&
              data[p + 3] == 0x00 && data[p + 4] == 0x00 && data[p + 5] == 0x08 &&
              data[p + 6] == 0x00)
          {
            meta.doviRpu = Base64::Encode(reinterpret_cast<const char*>(data + p),
                                          static_cast<unsigned int>(len));
          }
          else
            AMLLatchHdr10PlusT35(data + p, AMLAv1T35PayloadLength(data + p, len), meta);
        }
        else if (metadataType == OBU_METADATA_TYPE_HDR_CLL && len >= 4)
        {
          const uint16_t maxCll = (static_cast<uint16_t>(data[p]) << 8) | data[p + 1];
          const uint16_t maxFall = (static_cast<uint16_t>(data[p + 2]) << 8) | data[p + 3];
          if (maxCll > 0 || maxFall > 0)
            meta.hdrCll = Base64::Encode(reinterpret_cast<const char*>(data + p), 4);
        }
        else if (metadataType == OBU_METADATA_TYPE_HDR_MDCV && len >= 24)
        {
          const auto read16 = [data](size_t off) -> uint16_t
          {
            return (static_cast<uint16_t>(data[off]) << 8) | data[off + 1];
          };
          const auto read32 = [data](size_t off) -> uint32_t
          {
            return (static_cast<uint32_t>(data[off]) << 24) |
                   (static_cast<uint32_t>(data[off + 1]) << 16) |
                   (static_cast<uint32_t>(data[off + 2]) << 8) |
                   static_cast<uint32_t>(data[off + 3]);
          };
          const auto toSeiCoord = [](uint16_t v) -> uint16_t
          {
            return static_cast<uint16_t>((static_cast<uint32_t>(v) * 50000U + 32768U) >> 16);
          };

          // AV1 OBU_METADATA_TYPE_HDR_MDCV stores primaries as R, G, B in u0.16.
          // Rec. ITU-T H.265 D.3.27 SEI orders primaries as G, B, R in 0.00002 (1/50000) units.
          uint16_t av1Prim[3][2]{};
          bool hasAny = false;
          for (int c = 0; c < 3; ++c)
          {
            av1Prim[c][0] = toSeiCoord(read16(p + c * 4));
            av1Prim[c][1] = toSeiCoord(read16(p + c * 4 + 2));
            if (av1Prim[c][0] != 0 || av1Prim[c][1] != 0)
              hasAny = true;
          }
          const uint16_t wpX = toSeiCoord(read16(p + 12));
          const uint16_t wpY = toSeiCoord(read16(p + 14));
          if (wpX != 0 || wpY != 0)
            hasAny = true;

          // AV1 max luminance is u24.8 cd/m^2; min luminance is u18.14 cd/m^2.
          // H.265 SEI stores both in 0.0001 cd/m^2 units.
          const uint32_t rawMaxLum = read32(p + 16);
          const uint32_t rawMinLum = read32(p + 20);
          const uint64_t maxLum10000 = (static_cast<uint64_t>(rawMaxLum) * 10000ULL + 128ULL) >> 8;
          const uint64_t minLum10000 = (static_cast<uint64_t>(rawMinLum) * 10000ULL + 8192ULL) >> 14;
          const uint32_t seiMaxLum = static_cast<uint32_t>(
              std::min<uint64_t>(maxLum10000, std::numeric_limits<uint32_t>::max()));
          const uint32_t seiMinLum = static_cast<uint32_t>(
              std::min<uint64_t>(minLum10000, std::numeric_limits<uint32_t>::max()));
          if (seiMaxLum != 0 || seiMinLum != 0)
            hasAny = true;

          if (hasAny)
          {
            uint8_t out[24]{};
            size_t outPos = 0;
            const auto put16 = [&out, &outPos](uint16_t v)
            {
              out[outPos++] = static_cast<uint8_t>((v >> 8) & 0xff);
              out[outPos++] = static_cast<uint8_t>(v & 0xff);
            };
            const auto put32 = [&out, &outPos](uint32_t v)
            {
              out[outPos++] = static_cast<uint8_t>((v >> 24) & 0xff);
              out[outPos++] = static_cast<uint8_t>((v >> 16) & 0xff);
              out[outPos++] = static_cast<uint8_t>((v >> 8) & 0xff);
              out[outPos++] = static_cast<uint8_t>(v & 0xff);
            };
            static constexpr int seiOrder[3] = {1, 2, 0};
            for (const int c : seiOrder)
            {
              put16(av1Prim[c][0]);
              put16(av1Prim[c][1]);
            }
            put16(wpX);
            put16(wpY);
            put32(seiMaxLum);
            put32(seiMinLum);
            meta.hdrMdcv = Base64::Encode(reinterpret_cast<const char*>(out), sizeof(out));
          }
        }
      }
    }
    pos += obuSize;
  }
}

inline std::string AMLSerializeDoviConfig(const AVDOVIDecoderConfigurationRecord& dovi)
{
  uint8_t out[24]{};
  out[0] = dovi.dv_version_major;
  out[1] = dovi.dv_version_minor;
  out[2] = ((dovi.dv_profile & 0x7f) << 1) | ((dovi.dv_level >> 5) & 0x01);
  out[3] = ((dovi.dv_level & 0x1f) << 3) | (!!dovi.rpu_present_flag << 2) |
           (!!dovi.el_present_flag << 1) | !!dovi.bl_present_flag;
  out[4] = ((dovi.dv_bl_signal_compatibility_id & 0x0f) << 4) |
           ((dovi.dv_md_compression & 0x03) << 2);
  return Base64::Encode(reinterpret_cast<const char*>(out), sizeof(out));
}

inline std::string AMLSerializeMastering(const AVMasteringDisplayMetadata& mastering)
{
  uint8_t out[24]{};
  size_t p = 0;
  const auto put16 = [&out, &p](long v)
  {
    out[p++] = (v >> 8) & 0xff;
    out[p++] = v & 0xff;
  };
  if (mastering.has_primaries)
  {
    static constexpr int seiOrder[3] = {1, 2, 0};
    for (const int c : seiOrder)
    {
      put16(std::lround(av_q2d(mastering.display_primaries[c][0]) * 50000.0));
      put16(std::lround(av_q2d(mastering.display_primaries[c][1]) * 50000.0));
    }
    put16(std::lround(av_q2d(mastering.white_point[0]) * 50000.0));
    put16(std::lround(av_q2d(mastering.white_point[1]) * 50000.0));
  }
  else
    p = 16;
  if (mastering.has_luminance)
  {
    const auto put32 = [&out, &p](long v)
    {
      out[p++] = (v >> 24) & 0xff;
      out[p++] = (v >> 16) & 0xff;
      out[p++] = (v >> 8) & 0xff;
      out[p++] = v & 0xff;
    };
    put32(std::lround(av_q2d(mastering.max_luminance) * 10000.0));
    put32(std::lround(av_q2d(mastering.min_luminance) * 10000.0));
  }
  return Base64::Encode(reinterpret_cast<const char*>(out), sizeof(out));
}

inline std::string AMLSerializeContentLight(const AVContentLightMetadata& light)
{
  const uint8_t out[4] = {
      static_cast<uint8_t>(light.MaxCLL >> 8), static_cast<uint8_t>(light.MaxCLL & 0xff),
      static_cast<uint8_t>(light.MaxFALL >> 8), static_cast<uint8_t>(light.MaxFALL & 0xff)};
  return Base64::Encode(reinterpret_cast<const char*>(out), sizeof(out));
}

inline bool AMLDecodeHdrStaticMetadata(const std::string& hdrMdcvB64,
                                       const std::string& hdrCllB64,
                                       HDRStaticMetadataInfo& out)
{
  out = {};
  if (!hdrMdcvB64.empty())
  {
    const std::string raw = Base64::Decode(hdrMdcvB64);
    if (raw.size() >= 24)
    {
      const auto* b = reinterpret_cast<const uint8_t*>(raw.data());
      const auto read16 = [b](size_t off) -> uint16_t
      {
        return (static_cast<uint16_t>(b[off]) << 8) | b[off + 1];
      };
      const auto read32 = [b](size_t off) -> uint32_t
      {
        return (static_cast<uint32_t>(b[off]) << 24) |
               (static_cast<uint32_t>(b[off + 1]) << 16) |
               (static_cast<uint32_t>(b[off + 2]) << 8) |
               static_cast<uint32_t>(b[off + 3]);
      };

      MasteringDisplayColourVolume mdcv{};
      bool hasPrimaries = false;
      for (int c = 0; c < 3; ++c)
      {
        mdcv.displayPrimaries[c].x = read16(c * 4);
        mdcv.displayPrimaries[c].y = read16(c * 4 + 2);
        if (mdcv.displayPrimaries[c].x != 0 || mdcv.displayPrimaries[c].y != 0)
          hasPrimaries = true;
      }
      mdcv.whitePoint.x = read16(12);
      mdcv.whitePoint.y = read16(14);
      if (mdcv.whitePoint.x != 0 || mdcv.whitePoint.y != 0)
        hasPrimaries = true;

      const uint32_t seiMaxLum = read32(16);
      const uint32_t seiMinLum = read32(20);
      const bool hasLum = (seiMaxLum != 0 || seiMinLum != 0);
      mdcv.maxLuminance = (seiMaxLum + 5000U) / 10000U;
      mdcv.minLuminance = seiMinLum;

      if (hasPrimaries || hasLum)
      {
        out.has_mdcv_metadata = true;
        out.max_lum = mdcv.maxLuminance;
        out.min_lum = mdcv.minLuminance;
        if (hasPrimaries)
          out.colour_primaries = MasteringDisplayColourVolumeText(mdcv);
      }
    }
  }

  if (!hdrCllB64.empty())
  {
    const std::string raw = Base64::Decode(hdrCllB64);
    if (raw.size() >= 4)
    {
      const auto* b = reinterpret_cast<const uint8_t*>(raw.data());
      const uint16_t maxCll = (static_cast<uint16_t>(b[0]) << 8) | b[1];
      const uint16_t maxFall = (static_cast<uint16_t>(b[2]) << 8) | b[3];
      if (maxCll > 0 || maxFall > 0)
      {
        out.has_cll_metadata = true;
        out.max_cll = maxCll;
        out.max_fall = maxFall;
      }
    }
  }

  return out.has_mdcv_metadata || out.has_cll_metadata;
}

inline std::string AMLEncodeSynthesizedUnSpec62Base64(const uint8_t* rbsp, size_t rbspLen)
{
  if (!rbsp || rbspLen == 0)
    return {};

  std::vector<uint8_t> nal;
  nal.reserve(rbspLen + 16);
  // 2-byte HEVC UNSPEC62 (nal_unit_type = 62) header: (62 << 1) = 0x7C, nuh_temporal_id_plus1 = 1
  nal.push_back(0x7C);
  nal.push_back(0x01);

  int zeroCount = 0;
  for (size_t i = 0; i < rbspLen; ++i)
  {
    const uint8_t b = rbsp[i];
    if (zeroCount == 2 && b <= 0x03)
    {
      nal.push_back(0x03);
      zeroCount = 0;
    }
    nal.push_back(b);
    if (b == 0x00)
      ++zeroCount;
    else
      zeroCount = 0;
  }

  return Base64::Encode(reinterpret_cast<const char*>(nal.data()),
                        static_cast<unsigned int>(nal.size()));
}

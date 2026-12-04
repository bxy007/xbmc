/*
 *  This file is part of Kodi - https://kodi.tv
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AVS2Packet.h"

#include "cores/VideoPlayer/Interface/TimingConstants.h"

#include <cmath>
#include <iterator>

namespace AVS2
{
namespace
{
constexpr size_t MAX_PREFIX_BYTES = 16 * MAX_HEADER_BYTES;
constexpr int MAX_LEADING_PICTURES = 32;
} // namespace

void PacketPreparer::Configure(const uint8_t* extra,
                               size_t size,
                               int maxWidth,
                               int maxHeight,
                               int maxBitDepth)
{
  *this = {};
  m_maxWidth = maxWidth;
  m_maxHeight = maxHeight;
  m_maxBitDepth = maxBitDepth;
  m_sequence = std::make_shared<Sequence>();
  bool finished = false;
  ForEachUnit(extra, size, [&](const Unit& unit)
  {
    finished |= IsSequenceBoundary(unit.code) || unit.code == 0xb3 || unit.code == 0xb6;
    if (!finished && !RememberHeader(unit) && unit.code == 0xb0)
      RequireSequence();
  });
  if (!m_waitForSequence && m_sequence->meta.hasSeq)
    m_replaySequence = m_sequence;
}

void PacketPreparer::ClearPictureGuard()
{
  m_keyOrder.reset();
  m_keyPts = DVD_NOPTS_VALUE;
  m_leadGuardPictures = 0;
  m_dropSlices = false;
}

void PacketPreparer::RequireSequence()
{
  m_hasKeyframe = false;
  m_discontinuous = false;
  m_waitForSequence = true;
  m_waitForIntra = false;
  m_sequencePrefix = false;
  m_pendingPrefix.clear();
  ClearPictureGuard();
}

bool PacketPreparer::Reset()
{
  const bool changed = m_sequence && m_replaySequence != m_sequence &&
                       (m_replaySequence || (!m_waitForSequence && m_sequence->meta.hasSeq));
  if (m_replaySequence)
  {
    m_sequence = m_replaySequence;
    m_waitForSequence = false;
  }
  else if (changed)
    m_replaySequence = m_sequence;

  m_hasKeyframe = false;
  m_hasDecoderSequence = false;
  m_hasPayload = false;
  m_discontinuous = false;
  m_waitForIntra = false;
  m_sequencePrefix = false;
  m_pendingPrefix.clear();
  ClearPictureGuard();
  m_packetSequence.reset();
  m_submittedSequence.reset();
  m_combined.clear();
  m_packetOffset = 0;
  m_packetSize = 0;
  return changed;
}

bool PacketPreparer::RememberHeader(const Unit& unit)
{
  if (unit.code == 0xb0)
  {
    if (!m_replaySequence && !m_waitForSequence && m_sequence->meta.hasSeq)
      m_replaySequence = m_sequence;
    StreamMeta meta;
    if (!ParseUnit(unit, meta) || meta.width > m_maxWidth || meta.height > m_maxHeight ||
        static_cast<int>(meta.bitDepth) > m_maxBitDepth)
      return false;

    m_sequence = std::make_shared<Sequence>();
    m_sequence->meta = meta;
    m_sequence->headers.emplace_back(unit.data, unit.data + unit.size);
    m_sequencePrefix = true;
    m_waitForSequence = false;
    return true;
  }

  if (unit.code != 0xb5 || unit.size < 5 || unit.size > MAX_HEADER_BYTES || m_waitForSequence)
  {
    // User data may occur between a sequence header and its extensions.
    if (unit.code != 0xb2 && unit.code != 0xb5)
      m_sequencePrefix = false;
    return false;
  }

  const int id = unit.data[4] >> 4;
  auto meta = m_sequence->meta;
  if (id == 2 || id == 10)
  {
    if (!ParseUnit(unit, meta))
      return false;
  }
  else if (!m_sequencePrefix || id == 0)
    return false;

  // An extension may arrive in the next packet. Preserve any submitted snapshot.
  if (m_sequence.use_count() > 1)
    m_sequence = std::make_shared<Sequence>(*m_sequence);
  m_sequence->meta = meta;
  if (!m_sequence->headers.empty())
  {
    const auto previous =
        std::find_if(std::next(m_sequence->headers.begin()), m_sequence->headers.end(),
                     [id](const auto& part) { return (part[4] >> 4) == id; });
    if (previous != m_sequence->headers.end())
      m_sequence->headers.erase(previous);
    m_sequence->headers.emplace_back(unit.data, unit.data + unit.size);
  }
  return true;
}

bool PacketPreparer::IsLeadingPicture(const Unit& unit, double pts, double frameTime)
{
  if (unit.code == 0xb3)
  {
    // A non-output background I can supply references before the first visible I.
    if (m_keyOrder && !m_keyOrder->output)
    {
      m_keyOrder = PictureOrder(unit, m_sequence->meta);
      m_keyPts = pts;
      m_leadGuardPictures = m_keyOrder ? m_keyOrder->delay : 0;
    }
    else
      m_leadGuardPictures = 0;
    return false;
  }

  if (!m_leadGuardPictures)
    return false;
  --m_leadGuardPictures;
  const auto order = PictureOrder(unit, m_sequence->meta);
  if (order && m_keyOrder)
  {
    const int distance = (order->doi - m_keyOrder->doi + 256) % 256;
    if (distance >= m_keyOrder->delay)
      m_leadGuardPictures = 0;
    return distance + order->delay < m_keyOrder->delay;
  }

  // DTS is decode order. Without a comparable PTS, let the hardware decode.
  if (pts == DVD_NOPTS_VALUE || m_keyPts == DVD_NOPTS_VALUE)
    return false;
  const double delta = pts - m_keyPts;
  if (std::abs(delta) > MAX_LEADING_PICTURES * frameTime)
  {
    m_leadGuardPictures = 0;
    return false;
  }
  return delta < 0.0;
}

bool PacketPreparer::Prepare(const uint8_t* data, size_t size, double pts, double frameTime)
{
  if (!data || !size)
    return false;
  if (size > MAX_PACKET_BYTES)
  {
    Reset();
    return false;
  }

  m_combined.clear();
  m_packetSequence.reset();
  m_hasPayload = false;
  m_packetOffset = 0;
  m_packetSize = 0;
  const uint8_t* seqInPacket = nullptr;
  const uint8_t* scanned = data;
  const uint8_t* keptBegin = nullptr;
  const uint8_t* keptEnd = nullptr;
  bool hasHeader = false;
  bool hasPayload = false;
  bool hasBoundary = false;
  bool oversized = false;

  const auto append = [&](const uint8_t* begin, size_t count)
  {
    if (count > MAX_PACKET_BYTES - m_combined.size())
      oversized = true;
    else
      m_combined.insert(m_combined.end(), begin, begin + count);
  };
  const auto keep = [&](const uint8_t* begin, const uint8_t* end)
  {
    if (begin != keptEnd)
    {
      if (keptBegin)
        append(keptBegin, keptEnd - keptBegin);
      keptBegin = begin;
    }
    keptEnd = end;
  };
  const auto keepPayload = [&](const uint8_t* begin, const uint8_t* end)
  {
    if (!m_pendingPrefix.empty())
    {
      append(m_pendingPrefix.data(), m_pendingPrefix.size());
      m_pendingPrefix.clear();
    }
    keep(begin, end);
    hasPayload = true;
    m_hasPayload = true;
    m_hasDecoderSequence = true;
    m_packetSequence = m_sequence;
  };

  ForEachUnit(data, size, [&](const Unit& unit)
  {
    if (oversized)
      return;
    if (scanned < unit.data && m_hasKeyframe && !m_waitForIntra && !m_dropSlices)
      keep(scanned, unit.data);
    scanned = unit.data + unit.size;

    if (IsSequenceBoundary(unit.code))
    {
      // The boundary still belongs to the decoder when the preceding picture was skipped.
      // Keep m_replaySequence intact so a subsequent seek (Reset) can still bootstrap
      // from the last committed sequence when the container stores B0 in extradata.
      if (m_hasDecoderSequence)
        keep(unit.data, scanned);
      m_hasDecoderSequence = false;
      hasBoundary = true;
      seqInPacket = nullptr;
      RequireSequence();
      return;
    }

    if (unit.code == 0xb0)
    {
      ClearPictureGuard();
      m_pendingPrefix.clear();
      seqInPacket = nullptr;
      if (!RememberHeader(unit))
      {
        RequireSequence();
        return;
      }
      seqInPacket = unit.data;
      m_waitForIntra = true;
      hasHeader = true;
      if (m_hasKeyframe)
        keep(unit.data, scanned);
      return;
    }

    if (unit.code == 0xb3 || unit.code == 0xb6)
    {
      m_sequencePrefix = false;
      const uint8_t* prefix = seqInPacket;
      seqInPacket = nullptr;
      // A sequence header precedes an intra picture. The boundary or I packet may be lost.
      if (!IsPicture(unit) || (m_waitForIntra && unit.code != 0xb3))
      {
        if (m_waitForIntra)
          m_discontinuous = true;
        m_dropSlices = true;
        return;
      }
      m_dropSlices = false;
      if (!m_hasKeyframe)
      {
        if (unit.code != 0xb3 || m_waitForSequence || m_sequence->headers.empty())
          return;
        m_keyOrder = PictureOrder(unit, m_sequence->meta);
        if (!m_keyOrder)
          return;
        m_hasKeyframe = true;
        m_discontinuous = false;
        m_keyPts = pts;
        m_leadGuardPictures = m_keyOrder->delay;
        if (!prefix)
        {
          // Finish any preceding sequence in this packet before replaying this prefix.
          if (keptBegin)
            append(keptBegin, keptEnd - keptBegin);
          keptBegin = keptEnd = nullptr;
          for (const auto& part : m_sequence->headers)
            append(part.data(), part.size());
        }
        m_waitForIntra = false;
        keepPayload(prefix ? prefix : unit.data, scanned);
      }
      else
      {
        m_waitForIntra = false;
        if (m_discontinuous)
        {
          m_discontinuous = false;
          m_keyOrder = PictureOrder(unit, m_sequence->meta);
          if (!m_keyOrder)
          {
            m_dropSlices = true;
            return;
          }
          m_keyPts = pts;
          m_leadGuardPictures = m_keyOrder->delay;
          m_dropSlices = false;
        }
        else
        {
          m_dropSlices = IsLeadingPicture(unit, pts, frameTime);
        }
        if (!m_dropSlices)
          keepPayload(unit.data, scanned);
      }
      return;
    }

    const bool header = RememberHeader(unit);
    if (m_waitForIntra && !header && unit.code != 0xb2)
    {
      seqInPacket = nullptr;
      return;
    }
    if (m_hasKeyframe && !m_dropSlices)
    {
      hasHeader |= header || (unit.code == 0xb2 && !m_pendingPrefix.empty());
      if (header || unit.code == 0xb2)
        keep(unit.data, scanned);
      else
        keepPayload(unit.data, scanned);
    }
  });

  if (scanned == data && m_hasKeyframe && !m_waitForIntra && !m_dropSlices)
    keepPayload(data, data + size);

  if (keptBegin && !hasPayload && !hasBoundary && hasHeader && m_hasKeyframe && !oversized)
  {
    const size_t count = keptEnd - keptBegin;
    if (m_combined.empty() && count <= MAX_PREFIX_BYTES - m_pendingPrefix.size())
    {
      m_pendingPrefix.insert(m_pendingPrefix.end(), keptBegin, keptEnd);
      return false;
    }
    oversized = true;
  }

  if (keptBegin)
  {
    if (m_combined.empty())
    {
      m_packetOffset = keptBegin - data;
      m_packetSize = keptEnd - keptBegin;
    }
    else
      append(keptBegin, keptEnd - keptBegin);
  }
  if (oversized)
  {
    Reset();
    return false;
  }
  return m_packetSize || !m_combined.empty();
}

PacketPreparer::Packet PacketPreparer::Output(uint8_t* input)
{
  if (!m_combined.empty())
    return {m_combined.data(), m_combined.size()};
  return {input + m_packetOffset, m_packetSize};
}

void PacketPreparer::Commit()
{
  if (m_packetSequence)
  {
    m_submittedSequence = m_packetSequence;
    m_replaySequence = m_packetSequence;
  }
  m_packetSequence.reset();
  m_hasPayload = false;
  m_combined.clear();
}

bool PacketPreparer::HasPayload() const
{
  return m_hasPayload;
}

bool PacketPreparer::HintsDirty() const
{
  return m_packetSequence && m_packetSequence != m_submittedSequence;
}

const StreamMeta& PacketPreparer::Metadata() const
{
  return m_packetSequence ? m_packetSequence->meta : m_sequence->meta;
}
} // namespace AVS2

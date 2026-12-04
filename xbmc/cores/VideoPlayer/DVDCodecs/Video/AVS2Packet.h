/*
 *  This file is part of Kodi - https://kodi.tv
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "utils/AVS2Utils.h"

#include <memory>
#include <vector>

namespace AVS2
{
// vdec_input's 32 MiB frame-block budget includes 16 KiB extra padding and
// up to 127 bytes of cache-line padding before block allocation.
inline constexpr size_t MAX_PACKET_BYTES = 32 * 1024 * 1024 - 16 * 1024 - 128;

class PacketPreparer
{
public:
  void Configure(const uint8_t* extra, size_t size, int maxWidth, int maxHeight, int maxBitDepth);
  bool Reset();
  bool Prepare(const uint8_t* data, size_t size, double pts, double frameTime);

  struct Packet
  {
    uint8_t* data;
    size_t size;
  };

  // The caller reuses the prepared bytes on backpressure and commits once written.
  Packet Output(uint8_t* input);
  void Commit();
  bool HasPayload() const;
  bool HintsDirty() const;
  const StreamMeta& Metadata() const;

private:
  struct Sequence
  {
    std::vector<std::vector<uint8_t>> headers;
    StreamMeta meta;
  };

  void ClearPictureGuard();
  void RequireSequence();
  bool RememberHeader(const Unit& unit);
  bool IsLeadingPicture(const Unit& unit, double pts, double frameTime);

  std::shared_ptr<Sequence> m_sequence;
  std::shared_ptr<Sequence> m_replaySequence;
  std::shared_ptr<Sequence> m_packetSequence;
  std::shared_ptr<const Sequence> m_submittedSequence;
  int m_maxWidth{0};
  int m_maxHeight{0};
  int m_maxBitDepth{0};
  bool m_hasKeyframe{false};
  bool m_hasDecoderSequence{false};
  bool m_hasPayload{false};
  bool m_discontinuous{false};
  bool m_waitForSequence{false};
  bool m_waitForIntra{false};
  bool m_sequencePrefix{false};
  bool m_dropSlices{false};
  std::optional<PictureTiming> m_keyOrder;
  double m_keyPts{0.0};
  int m_leadGuardPictures{0};
  std::vector<uint8_t> m_pendingPrefix;
  std::vector<uint8_t> m_combined;
  size_t m_packetOffset{0};
  size_t m_packetSize{0};
};
} // namespace AVS2

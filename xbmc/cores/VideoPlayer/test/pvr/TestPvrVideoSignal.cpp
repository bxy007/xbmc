/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/BitstreamConverter.h"

#include <iterator>
#include <vector>

#include <gtest/gtest.h>

namespace
{
// SPS NAL units for 1920x1080. The VUI examples include timing and HRD parameters.
constexpr uint8_t AVC_1080I[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28, 0xac, 0xec, 0x07, 0x80,
    0x44, 0xfd, 0xcd, 0x40, 0x40, 0x40, 0x50, 0x00, 0x00, 0x03, 0x00, 0x10,
    0x00, 0x00, 0x03, 0x03, 0xce, 0x01, 0xff, 0xff, 0xfc, 0x20};
constexpr uint8_t AVC_1080P[] = {0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28,
                                0xac, 0xec, 0x07, 0x80, 0x22, 0x7e, 0x54};
constexpr uint8_t AVC_422[] = {0x00, 0x00, 0x00, 0x01, 0x67, 0x7a, 0x00, 0x28,
                              0xbc, 0xec, 0x07, 0x80, 0x22, 0x7e, 0x25};
constexpr uint8_t AVC_PQ[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28, 0xac, 0xec, 0x07, 0x80,
    0x22, 0x7e, 0x59, 0xa8, 0x48, 0x80, 0x4a, 0x00, 0x00, 0x03, 0x00, 0x02,
    0x00, 0x00, 0x03, 0x00, 0x79, 0xc0, 0x3f, 0xff, 0xff, 0x84};
constexpr uint8_t HEVC_1080P[] = {
    0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0x03,
    0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x03,
    0xc0, 0x80, 0x10, 0xe5, 0x96, 0x5e, 0x49, 0x30, 0x82};
constexpr uint8_t HEVC_MAIN10_HLG[] = {
    0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x02, 0x20, 0x00, 0x00, 0x03,
    0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x03,
    0xc0, 0x80, 0x10, 0xe4, 0xd9, 0x65, 0xe4, 0x93, 0x08, 0x9a, 0x84, 0x89,
    0x04, 0x82, 0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x78,
    0xc0, 0x0f, 0xff, 0xff, 0x90};
constexpr uint8_t HEVC_1080I_VUI[] = {
    0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0x03,
    0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x03,
    0xc0, 0x80, 0x10, 0xe5, 0x96, 0x5e, 0x49, 0x30, 0x89, 0xa8, 0x08, 0x08,
    0x09, 0xa0, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x07, 0x8c, 0x00,
    0xff, 0xff, 0xf9};
constexpr uint8_t HEVC_1080I_PTL[] = {
    0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x40, 0x00, 0x00, 0x03,
    0x00, 0x40, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x03,
    0xc0, 0x80, 0x10, 0xe5, 0x96, 0x5e, 0x49, 0x30, 0x82};
constexpr uint8_t HEVC_422[] = {
    0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03,
    0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xb0, 0x03,
    0xc0, 0x80, 0x10, 0xe4, 0xd9, 0x65, 0xe4, 0x93, 0x08, 0x60, 0x00, 0x10};

template<size_t Size>
H26xVideoSignal Parse(AVCodecID codec, const uint8_t (&data)[Size])
{
  return CBitstreamConverter::H26xAnnexBVideoSignal(codec, data, Size);
}
} // namespace

TEST(TestPvrVideoSignal, ParsesH264InterlacedEvenWithUnchangedDimensions)
{
  h264_sequence sequence{1920, 1080, 1920.0f / 1080, 0};
  H26xVideoSignal signal;
  EXPECT_FALSE(CBitstreamConverter::h264_sequence_header(AVC_1080I, std::size(AVC_1080I),
                                                          &sequence, &signal));
  EXPECT_TRUE(signal.spsParsed);
  EXPECT_TRUE(signal.interlaced);
  EXPECT_EQ(signal.bitDepth, 8);
  EXPECT_EQ(signal.chromaFormat, 1);
  EXPECT_EQ(signal.primaries, AVCOL_PRI_BT709);
  EXPECT_EQ(signal.transfer, AVCOL_TRC_BT709);
}

TEST(TestPvrVideoSignal, ParsesProgressiveSpsWithoutVui)
{
  for (const auto& signal : {Parse(AV_CODEC_ID_H264, AVC_1080P), Parse(AV_CODEC_ID_HEVC, HEVC_1080P)})
  {
    EXPECT_TRUE(signal.spsParsed);
    EXPECT_FALSE(signal.interlaced);
    EXPECT_EQ(signal.bitDepth, 8);
    EXPECT_EQ(signal.chromaFormat, 1);
    EXPECT_EQ(signal.transfer, AVCOL_TRC_UNSPECIFIED);
    EXPECT_EQ(signal.primaries, AVCOL_PRI_UNSPECIFIED);
  }
}

TEST(TestPvrVideoSignal, ReportsNon420Chroma)
{
  const auto avc = Parse(AV_CODEC_ID_H264, AVC_422);
  EXPECT_TRUE(avc.spsParsed);
  EXPECT_EQ(avc.chromaFormat, 2);
  EXPECT_EQ(avc.bitDepth, 8);
  const auto hevc = Parse(AV_CODEC_ID_HEVC, HEVC_422);
  EXPECT_TRUE(hevc.spsParsed);
  EXPECT_EQ(hevc.chromaFormat, 2);
  EXPECT_EQ(hevc.bitDepth, 10);
}

TEST(TestPvrVideoSignal, ReportsPqAndHlgFromVui)
{
  const auto pq = Parse(AV_CODEC_ID_H264, AVC_PQ);
  EXPECT_TRUE(pq.spsParsed);
  EXPECT_EQ(pq.primaries, AVCOL_PRI_BT2020);
  EXPECT_TRUE(pq.bt2020);
  EXPECT_EQ(pq.transfer, AVCOL_TRC_SMPTE2084);
  EXPECT_EQ(pq.hdr, StreamHdrType::HDR_TYPE_HDR10);

  const auto hlg = Parse(AV_CODEC_ID_HEVC, HEVC_MAIN10_HLG);
  EXPECT_TRUE(hlg.spsParsed);
  EXPECT_EQ(hlg.bitDepth, 10);
  EXPECT_EQ(hlg.primaries, AVCOL_PRI_BT2020);
  EXPECT_TRUE(hlg.bt2020);
  EXPECT_EQ(hlg.transfer, AVCOL_TRC_ARIB_STD_B67);
  EXPECT_EQ(hlg.hdr, StreamHdrType::HDR_TYPE_HLG);
}

TEST(TestPvrVideoSignal, ReportsHevcInterlaceFromProfileOrVui)
{
  for (const auto& signal : {Parse(AV_CODEC_ID_HEVC, HEVC_1080I_PTL),
                             Parse(AV_CODEC_ID_HEVC, HEVC_1080I_VUI)})
  {
    EXPECT_TRUE(signal.spsParsed);
    EXPECT_TRUE(signal.interlaced);
  }
}

TEST(TestPvrVideoSignal, RejectsTruncatedAndMalformedSps)
{
  for (size_t size = 0; size < std::size(AVC_1080I); ++size)
  {
    SCOPED_TRACE(size);
    EXPECT_FALSE(
        CBitstreamConverter::H26xAnnexBVideoSignal(AV_CODEC_ID_H264, AVC_1080I, size).spsParsed);
  }
  for (size_t size = 0; size < std::size(HEVC_MAIN10_HLG); ++size)
  {
    SCOPED_TRACE(size);
    EXPECT_FALSE(
        CBitstreamConverter::H26xAnnexBVideoSignal(AV_CODEC_ID_HEVC, HEVC_MAIN10_HLG, size).spsParsed);
  }

  std::vector<uint8_t> malformed(std::begin(AVC_1080P), std::end(AVC_1080P));
  malformed.back() = 0; // Missing rbsp_stop_one_bit.
  EXPECT_FALSE(CBitstreamConverter::H26xAnnexBVideoSignal(AV_CODEC_ID_H264, malformed.data(),
                                                         malformed.size()).spsParsed);
  malformed.assign(std::begin(HEVC_1080P), std::end(HEVC_1080P));
  malformed[5] = 0; // Invalid nuh_temporal_id_plus1.
  EXPECT_FALSE(CBitstreamConverter::H26xAnnexBVideoSignal(AV_CODEC_ID_HEVC, malformed.data(),
                                                         malformed.size()).spsParsed);
}

TEST(TestPvrVideoSignal, AbsentAndTruncatedSpsDoNotReplaceAValidSpsInTheAccessUnit)
{
  constexpr uint8_t slice[] = {0, 0, 1, 0x65, 0x80};
  EXPECT_FALSE(Parse(AV_CODEC_ID_H264, slice).spsParsed);
  EXPECT_FALSE(CBitstreamConverter::H26xAnnexBVideoSignal(AV_CODEC_ID_HEVC, nullptr, 0).spsParsed);

  std::vector<uint8_t> accessUnit(std::begin(AVC_1080I), std::end(AVC_1080I));
  accessUnit.insert(accessUnit.end(), std::begin(AVC_1080P), std::end(AVC_1080P) - 1);
  accessUnit.insert(accessUnit.end(), std::begin(slice), std::end(slice));
  const auto signal = CBitstreamConverter::H26xAnnexBVideoSignal(
      AV_CODEC_ID_H264, accessUnit.data(), accessUnit.size());
  EXPECT_TRUE(signal.spsParsed);
  EXPECT_TRUE(signal.interlaced);
  EXPECT_EQ(signal.bitDepth, 8);
}

TEST(TestPvrVideoSignal, ReadsSpsFromLengthPrefixedPacketAndHevcConfig)
{
  const auto avcSize = static_cast<uint8_t>(std::size(AVC_1080I) - 4);
  std::vector<uint8_t> accessUnit{0, 0, 0, avcSize};
  accessUnit.insert(accessUnit.end(), std::begin(AVC_1080I) + 4, std::end(AVC_1080I));
  EXPECT_TRUE(CBitstreamConverter::H26xPacketVideoSignal(AV_CODEC_ID_H264, accessUnit.data(),
                                                        accessUnit.size(), 4, true).spsParsed);
  EXPECT_FALSE(CBitstreamConverter::H26xPacketVideoSignal(AV_CODEC_ID_H264, accessUnit.data(),
                                                         accessUnit.size() - 1, 4, true).spsParsed);

  std::vector<uint8_t> config(23);
  config[0] = 1;
  config[22] = 1; // One array containing one SPS.
  config.insert(config.end(), {0xa1, 0, 1, 0, static_cast<uint8_t>(std::size(HEVC_1080P) - 4)});
  config.insert(config.end(), std::begin(HEVC_1080P) + 4, std::end(HEVC_1080P));
  H26xVideoSignal signal;
  EXPECT_FALSE(CBitstreamConverter::hevc_extract_sps_vui_transfer(config.data(), config.size(),
                                                                 &signal));
  EXPECT_TRUE(signal.spsParsed);
  EXPECT_EQ(signal.bitDepth, 8);
  EXPECT_FALSE(CBitstreamConverter::hevc_extract_sps_vui_transfer(config.data(), config.size() - 1,
                                                                 &signal));
  EXPECT_FALSE(signal.spsParsed);
}

TEST(TestPvrVideoSignal, SpsOnlyScanStopsAtFirstSliceAndFullScanFindsSuffixHdr)
{
  std::vector<uint8_t> accessUnit(std::begin(HEVC_1080P), std::end(HEVC_1080P));
  accessUnit.insert(accessUnit.end(), {0, 0, 1, 0x02, 1, 0x80}); // TRAIL_R slice
  accessUnit.insert(accessUnit.end(),
                    {0, 0, 1, 0x50, 1, 147, 1, AVCOL_TRC_ARIB_STD_B67, 0x80}); // Suffix SEI
  // A second SPS of a different scan type makes scanning past the slice observable.
  accessUnit.insert(accessUnit.end(), std::begin(HEVC_1080I_PTL), std::end(HEVC_1080I_PTL));
  const auto scan = [&](bool inspectHdr) {
    return CBitstreamConverter::H26xPacketVideoSignal(AV_CODEC_ID_HEVC, accessUnit.data(),
                                                     accessUnit.size(), 0, inspectHdr);
  };

  const auto spsOnly = scan(false);
  EXPECT_TRUE(spsOnly.spsParsed);
  EXPECT_FALSE(spsOnly.interlaced);
  EXPECT_EQ(spsOnly.hdr, StreamHdrType::HDR_TYPE_NONE);

  const auto full = scan(true);
  EXPECT_TRUE(full.spsParsed);
  EXPECT_TRUE(full.interlaced);
  EXPECT_EQ(full.hdr, StreamHdrType::HDR_TYPE_HLG);

  accessUnit.insert(accessUnit.end(), {0, 0, 1, 0x7c, 1, 0x80}); // Dolby Vision RPU
  EXPECT_EQ(scan(true).hdr, StreamHdrType::HDR_TYPE_DOLBYVISION);
}

TEST(TestPvrVideoSignal, ReportsHdrEvidenceWithoutAnSps)
{
  constexpr uint8_t hlg[] = {0, 0, 1, 0x06, 147, 1, AVCOL_TRC_ARIB_STD_B67, 0x80};
  constexpr uint8_t lightLevel[] = {0, 0, 1, 0x4e, 1, 144, 4, 0x03, 0xe8, 0x01, 0x90, 0x80};
  constexpr uint8_t rpu[] = {0, 0, 1, 0x7c, 1, 0x80};
  constexpr uint8_t hdr10Plus[] = {
      0x00, 0x00, 0x01, 0x4e, 0x01, 0x04, 0x16, 0xb5, 0x00, 0x3c, 0x00, 0x01,
      0x04, 0x01, 0x44, 0xc4, 0xb4, 0x00, 0x4e, 0x20, 0x27, 0x10, 0x13, 0x88,
      0x09, 0xc4, 0x00, 0x00, 0x03, 0x00, 0x80};
  constexpr uint8_t vivid[] = {0, 0, 1, 0x4e, 1, 4, 12, 0x26, 0, 4, 0, 5,
                              1, 0, 0, 3, 0, 0, 3, 0, 0, 0x80};

  const auto avcSignal = Parse(AV_CODEC_ID_H264, hlg);
  EXPECT_FALSE(avcSignal.spsParsed);
  EXPECT_EQ(avcSignal.hdr, StreamHdrType::HDR_TYPE_HLG);
  EXPECT_EQ(avcSignal.transfer, AVCOL_TRC_ARIB_STD_B67);

  const auto hdr10 = Parse(AV_CODEC_ID_HEVC, lightLevel);
  EXPECT_FALSE(hdr10.spsParsed);
  EXPECT_EQ(hdr10.hdr, StreamHdrType::HDR_TYPE_HDR10);
  const auto dv = Parse(AV_CODEC_ID_HEVC, rpu);
  EXPECT_FALSE(dv.spsParsed);
  EXPECT_EQ(dv.hdr, StreamHdrType::HDR_TYPE_DOLBYVISION);
  const auto dynamic = Parse(AV_CODEC_ID_HEVC, hdr10Plus);
  EXPECT_FALSE(dynamic.spsParsed);
  EXPECT_EQ(dynamic.hdr, StreamHdrType::HDR_TYPE_HDR10PLUS);
  const auto hdrVivid = Parse(AV_CODEC_ID_HEVC, vivid);
  EXPECT_FALSE(hdrVivid.spsParsed);
  EXPECT_EQ(hdrVivid.hdr, StreamHdrType::HDR_TYPE_HDR_VIVID);
}

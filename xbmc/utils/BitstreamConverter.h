/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/FFmpeg.h"

#include <array>
#include <chrono>
#include <optional>
#include <stdint.h>
#include <string>
#include <vector>

#include "ServiceBroker.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/DVDStreamInfo.h"
#include "cores/VideoPlayer/Process/ProcessInfo.h"

#include "HevcSei.h"
#include "HDR10Plus.h"
#include "HDR10PlusConvert.h"

extern "C" {
#include <libavutil/avutil.h>
#include <libavformat/avformat.h>
#include <libavfilter/avfilter.h>
#include <libavcodec/avcodec.h>
}

typedef struct
{
  const uint8_t* data;
  const uint8_t* end;
  int head;
  uint64_t cache;
  int zeroBytes;
  bool error;
} nal_bitstream;

typedef struct mpeg2_sequence
{
  uint32_t width;
  uint32_t height;
  uint32_t fps_rate;
  uint32_t fps_scale;
  float ratio;
  uint32_t ratio_info;
} mpeg2_sequence;

typedef struct h264_sequence
{
  uint32_t  width;
  uint32_t  height;
  float     ratio;
  uint32_t  ratio_info;
} h264_sequence;

struct H26xVideoSignal
{
  bool spsParsed{false};
  int bitDepth{0};
  int chromaFormat{1}; // 4:2:0
  bool interlaced{false};
  bool bt2020{false};
  AVColorPrimaries primaries{AVCOL_PRI_UNSPECIFIED};
  AVColorTransferCharacteristic transfer{AVCOL_TRC_UNSPECIFIED};
  StreamHdrType hdr{StreamHdrType::HDR_TYPE_NONE};
};

typedef struct
{
  int profile_idc;
  int level_idc;
  int sps_id;

  int chroma_format_idc;
  int separate_colour_plane_flag;
  int bit_depth_luma_minus8;
  int bit_depth_chroma_minus8;
  int qpprime_y_zero_transform_bypass_flag;
  int seq_scaling_matrix_present_flag;

  int log2_max_frame_num_minus4;
  int pic_order_cnt_type;
  int log2_max_pic_order_cnt_lsb_minus4;

  int max_num_ref_frames;
  int gaps_in_frame_num_value_allowed_flag;
  int pic_width_in_mbs_minus1;
  int pic_height_in_map_units_minus1;

  int frame_mbs_only_flag;
  int mb_adaptive_frame_field_flag;

  int direct_8x8_inference_flag;

  int frame_cropping_flag;
  int frame_crop_left_offset;
  int frame_crop_right_offset;
  int frame_crop_top_offset;
  int frame_crop_bottom_offset;
} sps_info_struct;

enum DOVIMode : int
{
  MODE_NONE = 0,
  MODE_TOMEL
};

enum DOVICMv40Mode : int
{
  CMV40_NONE = 0,
  CMV40_NO_L2,
  CMV40_ALWAYS,
  CMV40_AUTO,
  CMV40_AUTO2
};

enum DOVICMv40AutoThreshold : int
{
  CMV40_AUTO_SOURCE = 0,
  CMV40_AUTO_1000_NITS,
  CMV40_AUTO_2000_NITS,
  CMV40_AUTO_4000_NITS,
  CMV40_AUTO_10000_NITS
};

struct DoViCMv40LogStateSnapshot
{
  int scenario{0};
  bool headerPresent{false};
  bool vdrDmDataPresent{false};
  int dvType{0};
  bool vs10Converting{false};
  int cmv40Mode{0};
  int maxLumNits{0};
  std::optional<bool> hasL254;
  std::optional<int> l2Count;
  std::optional<bool> level2IsEmpty;
  std::optional<int> srcMaxPq;
  std::optional<int> srcMaxNits;
  std::optional<bool> isDisplayBrighter;
  std::optional<int> autoThreshold;
  std::optional<bool> autoTrigger;
  std::optional<bool> shouldAppend;
  std::optional<int> l1MaxNits;
  std::optional<int> auto2ThresholdPct;
  std::optional<int> auto2ThresholdNits;
  std::optional<int> appendResult;

  bool operator==(const DoViCMv40LogStateSnapshot& o) const
  {
    return scenario == o.scenario && headerPresent == o.headerPresent &&
           vdrDmDataPresent == o.vdrDmDataPresent && dvType == o.dvType &&
           vs10Converting == o.vs10Converting &&
           cmv40Mode == o.cmv40Mode && maxLumNits == o.maxLumNits &&
           hasL254 == o.hasL254 && l2Count == o.l2Count &&
           level2IsEmpty == o.level2IsEmpty && srcMaxPq == o.srcMaxPq &&
           srcMaxNits == o.srcMaxNits && isDisplayBrighter == o.isDisplayBrighter &&
           autoThreshold == o.autoThreshold && autoTrigger == o.autoTrigger &&
           shouldAppend == o.shouldAppend && l1MaxNits == o.l1MaxNits &&
           auto2ThresholdPct == o.auto2ThresholdPct &&
           auto2ThresholdNits == o.auto2ThresholdNits && appendResult == o.appendResult;
  }
};

struct DoViCMv40LogState
{
  std::optional<DoViCMv40LogStateSnapshot> last;
  int last_published_scenario{-1};
};

class CBitstreamParser
{
public:
  CBitstreamParser();
  ~CBitstreamParser() = default;

  static bool Open() { return true; }
  static void Close();
  static bool CanStartDecode(const uint8_t* buf, int buf_size);
};

struct DoviMetaVersionMemo
{
  bool valid{false};
  uint8_t kind{0};
  uint64_t a{0};
  uint64_t b{0};
  uint64_t c{0};
  std::string str;
};

class CBitstreamConverter
{
public:
  CBitstreamConverter(CDVDStreamInfo& hints);
  ~CBitstreamConverter();

  bool Open(bool to_annexb);
  void Close();
  bool NeedConvert() const { return m_convert_bitstream; }
  bool Convert(uint8_t* pData, int iSize, double pts);
  bool Convert(uint8_t *pData_bl, int iSize_bl, uint8_t *pData_el, int iSize_el, double pts);
  uint8_t* GetConvertBuffer() const;
  int GetConvertSize() const;
  uint8_t* GetExtraData();
  const uint8_t* GetExtraData() const;
  int GetExtraSize() const;
  void ResetStartDecode();
  uint16_t GetDoviSourceMaxPq() const { return m_doviSourceMaxPq; }
  uint8_t GetDoviSourceProfile() const { return m_doviSourceProfile; }
  void SetAmlogicElStartupGate(bool enabled) { m_amlElStartupGate = enabled; }
  void SetDropShortHevcSei(bool enabled) { m_dropShortHevcSei = enabled; }
  bool CanStartDecode() const;
  void SetAppendCMv40(enum DOVICMv40Mode value) {
    if (m_append_cmv40 != value) InvalidateDoViCache();
    m_append_cmv40 = value;
  }
  void SetCMv40AutoThreshold(enum DOVICMv40AutoThreshold value) {
    if (m_cmv40_auto_threshold != value) InvalidateDoViCache();
    m_cmv40_auto_threshold = value;
  }
  void SetCMv40Vs10Converting(bool converting) {
    if (m_cmv40_vs10_converting != converting) InvalidateDoViCache();
    m_cmv40_vs10_converting = converting;
  }
  void SetCMv40DisplayParams(int dvType, int maxLumNits) {
    if (m_cmv40_max_lum_nits != maxLumNits) InvalidateDoViCache();
    m_cmv40_dv_type = dvType;
    m_cmv40_max_lum_nits = maxLumNits;
    UpdateCMv40Auto2ThresholdPq();
  }
  void SetCMv40Auto2ThresholdPct(int pct) {
    if (m_cmv40_auto2_threshold_pct != pct) InvalidateDoViCache();
    m_cmv40_auto2_threshold_pct = pct;
    UpdateCMv40Auto2ThresholdPq();
  }
  void SetConvertHdr10Plus(bool value) { m_convert_Hdr10Plus = value; }
  void SetConvertHdrVivid(bool value) { m_convert_HdrVivid = value; }
  void SetPreferCovertHdr10Plus(bool value) { m_prefer_Hdr10Plus_conversion = value; }
  void SetConvertHdr10PlusPeakBrightnessSource(enum PeakBrightnessSource value) { m_convert_Hdr10Plus_peak_brightness_source = value; };
  void SetDualPriorityHdr10Plus(bool value) { m_dual_priority_Hdr10Plus = value; }
  void SetRemoveDovi(bool value) { m_removeDovi = value; }
  void SetRemoveHdr10Plus(bool value) { m_removeHdr10Plus = value; }
  bool ShouldRemoveDovi() const;

  static bool mpeg2_sequence_header(const uint8_t* data,
                                    const uint32_t size,
                                    mpeg2_sequence* sequence);
  static bool h264_sequence_header(const uint8_t *data,
                                   const uint32_t size,
                                   h264_sequence *sequence,
                                   H26xVideoSignal* signal = nullptr);
  static std::optional<uint8_t> hevc_extract_sps_vui_transfer(const uint8_t* extradata,
                                                              size_t size,
                                                              H26xVideoSignal* signal = nullptr);
  static H26xVideoSignal H26xAnnexBVideoSignal(AVCodecID codec, const uint8_t* data, size_t size);
  static H26xVideoSignal H26xPacketVideoSignal(AVCodecID codec,
                                              const uint8_t* data,
                                              size_t size,
                                              unsigned int nalLengthSize,
                                              bool inspectHdr);

protected:
  void InvalidateDoViCache() {
    m_cached_dovi_rpu_in_nal.clear();
    m_cached_dovi_rpu_out_nal.clear();
  }
  void UpdateCMv40Auto2ThresholdPq();

  static int avc_parse_nal_units(AVIOContext* pb, const uint8_t* buf_in, int size);
  static int avc_parse_nal_units_buf(const uint8_t* buf_in, uint8_t** buf, int* size);
  int isom_write_avcc(AVIOContext* pb, const uint8_t* data, int len);
  // bitstream to bytestream (Annex B) conversion support.
  bool IsIDR(uint8_t unit_type);
  bool IsHevcIrap(uint8_t unit_type);
  bool IsDecodeStartPoint(uint8_t unit_type, const uint8_t* nal, const uint8_t* nal_end);
  bool IsSlice(uint8_t unit_type);
  bool BitstreamConvertInitAVC(void* in_extradata, int in_extrasize);
  bool BitstreamConvertInitHEVC(void* in_extradata, int in_extrasize);
  bool BitstreamConvert(uint8_t* pData, int iSize, uint8_t** poutbuf, int* poutbuf_size, double pts);
  struct ElParameterSet
  {
    std::vector<uint8_t> nal;
    unsigned parent{0};
    bool pending{false};
  };

  struct ElParameterSets
  {
    std::array<ElParameterSet, 16> vps;
    std::array<ElParameterSet, 16> sps;
    std::array<ElParameterSet, 64> pps;
    size_t bytes{0};

    void Store(const uint8_t* nal, size_t size, bool pending);
    bool Matches(unsigned ppsId) const;
    bool HasPending() const;
    void EmitPending(std::vector<uint8_t>& output);
  };

  bool UseElStartupGate() const;
  bool FilterElStartup(const uint8_t* data, int size, bool allowEl);
  void ResetElStartup();
  bool DetectUnstableStdlFel(const uint8_t* data,
                            int size,
                            int& blFirstSlice,
                            int& elFirstSlice,
                            bool& elHasInbandSps);
  bool EnsureOutputBufferCapacity(uint8_t** poutbuf, uint32_t requiredSize);
  void BitstreamAllocAndCopy(uint8_t** poutbuf,
                             int* poutbuf_size,
                             const uint8_t* sps_pps,
                             uint32_t sps_pps_size,
                             const uint8_t* in,
                             uint32_t in_size,
                             uint8_t nal_type);
  void BitstreamAllocAndCopy(uint8_t** poutbuf,
                             uint32_t* poutbuf_size,
                             const uint8_t* in,
                             uint32_t in_size,
                             uint8_t nal_type);
  void InsertHEVCFillerNAL(uint8_t** poutbuf,
                          uint32_t& size,
                          uint32_t offset,
                          uint32_t payloadSize);
  void ApplyMasteringDisplayColourVolume(const MasteringDisplayColourVolume& metadata, bool& update);
  void ApplyContentLightLevel(const ContentLightLevel& metadata, bool& update);
  void ApplyAlternativeTransferCharacteristics(uint8_t transfer);
  bool IsPqHdrBaseLayer() const;
  void InitHdrStaticMetadataFromHints();
  void UpdateHdrStaticMetadata() const;

  void AddDoViRpuNaluWrap(const Hdr10PlusMetadata& meta, uint8_t **poutbuf, uint32_t& poutbuf_size, double pts);
  void AddDoViRpuNalu(const Hdr10PlusMetadata& meta, uint8_t **poutbuf, int *poutbuf_size, double pts);
  void AddDoViRpuNaluFromVividWrap(const HdrVividStats& stats, uint8_t **poutbuf, uint32_t& poutbuf_size, double pts);
  void AddDoViRpuNaluFromVivid(const HdrVividStats& stats, uint8_t **poutbuf, int *poutbuf_size, double pts);

  void ProcessSeiPrefixWrap(uint8_t *buf, int32_t nal_size, uint8_t **poutbuf, uint32_t& poutbuf_size, Hdr10PlusMetadata& meta, bool& convert_hdr10plus_meta, HdrVividStats& vivid, bool& convert_vivid);
  void ProcessSeiPrefix(uint8_t *buf, int32_t nal_size, uint8_t **poutbuf, int *poutbuf_size, Hdr10PlusMetadata& meta, bool& convert_hdr10plus_meta, HdrVividStats& vivid, bool& convert_vivid);
  void ScanAnnexbHdrStaticMetadata(const uint8_t* pData, int iSize);
  void ScanAnnexbDoviSourceMetadata(const uint8_t* data, int size);
  void LatchDoviSourceMaxPq(uint16_t sourceMaxPq);
  bool RewriteAnnexbHevcSei(const uint8_t* data, int size, bool stripHdr10Plus);

  void ProcessDoViRpuWrap(uint8_t* buf, int32_t nal_size, uint8_t** poutbuf, uint32_t& poutbuf_size, double pts);
  void ProcessDoViRpu(uint8_t* buf, int32_t nal_size, uint8_t** poutbuf, int* poutbuf_size, double pts);

  typedef struct omx_bitstream_ctx {
      uint8_t  length_size;
      uint8_t  first_idr;
      uint8_t  idr_sps_pps_seen;
      uint8_t *sps_pps_data;
      uint32_t size;
  } omx_bitstream_ctx;

  uint8_t* m_convertBuffer;
  int m_convertSize;
  uint32_t m_convertBufferCapacity{0};
  bool m_outputFailed{false};
  bool m_invalidHevcConfig{false};
  std::vector<uint8_t> m_dtdlBuffer;
  std::vector<uint8_t> m_annexbSeiBuffer;
  DoviMetaVersionMemo m_doviMetaVerMemo;
  DoviMetaVersionMemo m_doviSrcMetaVerMemo;
  std::vector<uint8_t> m_seiBuf;
  std::vector<CHevcSei> m_seiMessages;
  uint8_t* m_inputBuffer;
  int m_inputSize;

  uint32_t m_sps_pps_size;
  omx_bitstream_ctx m_sps_pps_context;
  bool m_convert_bitstream;
  bool m_to_annexb;
  bool m_combine;

  FFmpegExtraData m_extraData;
  bool m_convert_3byteTo4byteNALSize;
  bool m_convert_bytestream;
  AVCodecID m_codec;
  CDVDStreamInfo& m_hints;
  CDataCacheCore& m_dataCacheCore;
  StreamHdrType m_initial_hdrType;
  bool m_start_decode;
  bool m_amlElStartupGate{false};
  bool m_dropShortHevcSei{false};
  bool m_elReady{false};
  bool m_elNeedsReset{false};
  bool m_elDropLeadingRasl{false};
  bool m_elSequenceStart{false};
  bool m_blSeenPic{false};
  bool m_blDropLeadingRasl{false};
  bool m_blSequenceStart{false};
  bool m_useElOutput{false};
  ElParameterSets m_elParameterSets;
  std::vector<uint8_t> m_elOutput;
  bool m_elSpsReady{false};
  bool m_elPpsReady{false};
  unsigned int m_annexbStartScanCount = 0;
  uint16_t m_doviSourceMaxPq{0};
  uint8_t m_doviSourceProfile{0};
  enum DOVIMode m_convert_dovi;
  enum DOVICMv40Mode m_append_cmv40;
  enum DOVICMv40AutoThreshold m_cmv40_auto_threshold{CMV40_AUTO_SOURCE};
  int m_cmv40_dv_type{0};
  bool m_cmv40_vs10_converting{false};
  int m_cmv40_max_lum_nits{0};
  int m_cmv40_auto2_threshold_pct{20};
  int m_cmv40_auto2_threshold_pq{0};
  int m_cmv40_src_pq_memo{-1};
  int m_cmv40_src_nits_memo{0};
  DoViCMv40LogState m_cmv40LogState;
  bool m_removeDovi;
  bool m_removeHdr10Plus;
  bool m_convert_Hdr10Plus;
  bool m_convert_HdrVivid;
  bool m_prefer_Hdr10Plus_conversion;
  bool m_dual_priority_Hdr10Plus;
  Hdr10PlusMetadata m_lastHdr10PlusMeta{};
  bool m_lastHdr10PlusMetaValid{false};
  HdrVividStats m_lastVividStats{};
  bool m_lastVividStatsValid{false};
  bool m_seenHdrVivid{false};
  bool m_seenHlgAtc{false};
  bool m_nativeHdr10PlusActive{false};
  enum PeakBrightnessSource m_convert_Hdr10Plus_peak_brightness_source;
  bool m_first_frame;
  std::chrono::steady_clock::time_point m_gateFirstReject{};
  HDRStaticMetadataInfo m_hdrStaticMetadataInfo;
  bool m_annexbHdrStaticDone{false};
  bool m_annexbSeenMdcvSei{false};
  bool m_annexbSeenCllSei{false};
  uint32_t m_annexbHdrStaticScanCount{0};

  std::vector<uint8_t> m_cached_dovi_rpu_in_nal;
  std::vector<uint8_t> m_cached_dovi_rpu_out_nal;
  std::vector<uint8_t> m_doviEmitNalu;
  DOVIFrameMetadata m_cached_dovi_frame_metadata{};
};

void aml_dv_send_md_levels();
void aml_dv_send_hdr10_data();
void aml_dv_send_el_type();
void aml_dv_send_profile(int dvprofile);
bool aml_kodi_set_cd_cs(int cd_cs_type);

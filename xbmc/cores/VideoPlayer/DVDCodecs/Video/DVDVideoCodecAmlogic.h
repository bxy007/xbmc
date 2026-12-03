/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDVideoCodec.h"
#include "DVDStreamInfo.h"
#include "settings/lib/ISettingCallback.h"
#include "threads/CriticalSection.h"
#include "cores/VideoPlayer/Buffers/VideoBuffer.h"
#include "utils/AMLUtils.h"
#include "utils/AVS2Utils.h"
#include "utils/CavsUtils.h"
#include "utils/BitstreamConverter.h"
#include "utils/VC1BitstreamParser.h"
#include "AMLFrameMetadata.h"

#include <cstddef>
#include <deque>
#include <optional>
#include <atomic>
#include <chrono>
#include <list>
#include <memory>
#include <set>
#include <vector>

class CAMLCodec;
struct mpeg2_sequence;
struct h264_sequence;
class CBitstreamParser;
class CBitstreamConverter;
class CDataCacheCore;
class CSetting;

class CDVDVideoCodecAmlogic;

struct DLDemuxPacket
{
  struct Timeline
  {
    int64_t demuxerId{-1};
    uint32_t blurayClipEpoch{0};
    uint32_t continuityEpoch{0};
    double ptsOffsetCorrection{0.0};
    double seamTimeOffset{0.0};

    bool operator==(const Timeline& other) const
    {
      return demuxerId == other.demuxerId && blurayClipEpoch == other.blurayClipEpoch &&
             continuityEpoch == other.continuityEpoch &&
             ptsOffsetCorrection == other.ptsOffsetCorrection &&
             seamTimeOffset == other.seamTimeOffset;
    }
  };

  FFmpegExtraData buffer;
  uint32_t size{0};
  bool isELPackage{false};
  double dts{0.0};
  double pts{0.0};
  Timeline timeline;
};

class CAMLVideoBuffer : public CVideoBuffer
{
public:
  CAMLVideoBuffer(int id) : CVideoBuffer(id) {};
  void Set(CDVDVideoCodecAmlogic* codec,
           std::shared_ptr<CAMLCodec> amlcodec,
           int amlDuration,
           uint32_t bufferIndex)
  {
    m_codec = codec;
    m_amlCodec = amlcodec;
    m_amlDuration = amlDuration;
    m_bufferIndex = bufferIndex;
  }

  CDVDVideoCodecAmlogic* m_codec;
  std::shared_ptr<CAMLCodec> m_amlCodec;
  int m_amlDuration;
  uint32_t m_bufferIndex;
};

class CAMLVideoBufferPool : public IVideoBufferPool
{
public:
  virtual ~CAMLVideoBufferPool();

  virtual CVideoBuffer* Get() override;
  virtual void Return(int id) override;
  void ReleaseAllBuffers();

private:
  CCriticalSection m_criticalSection;;
  std::vector<CAMLVideoBuffer*> m_videoBuffers;
  std::vector<int> m_freeBuffers;
};

class CDVDVideoCodecAmlogic : public CDVDVideoCodec, public ISettingCallback
{
public:
  CDVDVideoCodecAmlogic(CProcessInfo &processInfo);
  virtual ~CDVDVideoCodecAmlogic();

  static std::unique_ptr<CDVDVideoCodec> Create(CProcessInfo& processInfo);
  static bool Register();

  // Required overrides
  virtual bool Open(CDVDStreamInfo &hints, CDVDCodecOptions &options) override;
  virtual bool AddData(const DemuxPacket &packet) override;
  virtual void Reset() override;
  virtual VCReturn GetPicture(VideoPicture* pVideoPicture) override;
  virtual void SetSpeed(int iSpeed) override;
  virtual void SetCodecControl(int flags) override;
  void SetEof() override;
  SoftwareFallback TakeSoftwareFallback(CDVDStreamInfo& hints) override;
  virtual void Abort() override;
  virtual const char* GetName(void) override { return (const char*)m_pFormatName; }
  virtual bool SupportsExtention() { return true; }
  // FEL needs room for both decoder DPBs as well as queued presentation frames.
  unsigned GetAllowedReferences() override
  {
    return m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
                   m_hints.dovi_el_type == DOVIELType::TYPE_FEL
               ? 8
               : 0;
  }
  bool HonorsAccurateSeek() const override { return false; }

  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;

protected:
  void Close(void);
  void FrameRateTracking(uint8_t *pData, int iSize, double dts, double pts);

  std::shared_ptr<CAMLCodec> m_Codec;

  const char     *m_pFormatName;
  VideoPicture    m_videobuffer;
  bool            m_opened;
  int             m_codecControlFlags;
  CDVDStreamInfo  m_hints;
  double          m_framerate;
  int             m_video_rate;
  float           m_aspect_ratio;
  double          m_mpeg2_sequence_pts;
  double          m_h264_sequence_pts;
  bool            m_has_keyframe;
  bool m_hdr10PlusUpgraded{false};

  std::unique_ptr<mpeg2_sequence> m_mpeg2_sequence;
  std::unique_ptr<h264_sequence>  m_h264_sequence;

  std::unique_ptr<CBitstreamParser>    m_bitparser;
  std::unique_ptr<CBitstreamConverter> m_bitstream;
  std::unique_ptr<CVC1BitstreamParser> m_vc1Parser;
  bool m_vc1ScanDetected{false};
  bool m_vc1ForceFrameIntEnabled{false};
  bool m_vc1DropFrameEnabled{false};
  int  m_vc1ForceFrameIntLast{-1};
  bool m_vc1ForceFrameIntLocked{false};
private:
  static constexpr std::size_t MAX_CACHED_DUAL_LAYER_PACKETS = 2;

  struct DualLayerStats
  {
    uint32_t bl = 0;
    uint32_t el = 0;
    uint32_t paired = 0;
    uint32_t evicted = 0;
    uint32_t prunedBL = 0;
    uint32_t prunedEL = 0;
    uint32_t ordered = 0;
    uint32_t untimedBL = 0;
    uint32_t untimedEL = 0;
    uint32_t depthMax = 0;
    double missDtsDelta = -1.0;
    double missPtsDelta = -1.0;
  };

  bool DualLayerConvert(uint8_t *pData, uint32_t iSize, const DemuxPacket &packet);
  bool SingleLayerConvert(uint8_t *pData, uint32_t iSize, const DemuxPacket &packet) const;
  DLDemuxPacket AcquireDualLayerPacket(std::size_t requiredCapacity);
  void RecycleDualLayerPacket(DLDemuxPacket&& packet);
  void ResetDualLayerState();
  void TrackDualLayerStartup(const DLDemuxPacket& packet);
  bool CanPruneStartupBl(std::list<DLDemuxPacket>::const_iterator head, double tolerance) const;
  void PruneStartupEl(std::list<DLDemuxPacket>::iterator match,
                      const DLDemuxPacket& bl,
                      double tolerance);
  void ApplyDynamicDoViSettings(bool initialize = false);
  DOVICMv40Mode EffectiveCMv40Mode(DOVICMv40Mode mode);

  std::shared_ptr<CAMLVideoBufferPool> m_videoBufferPool;
  static std::atomic<bool> m_InstanceGuard;

  std::list<DLDemuxPacket> m_packages;
  std::vector<DLDemuxPacket> m_freePackages;

  DualLayerStats m_dlStats;
  uint32_t m_dlNoptsRun = 0;
  double m_dlLastPts{DVD_NOPTS_VALUE};
  double m_dlLastDts{DVD_NOPTS_VALUE};
  bool m_dlDtsHistoryTrusted{false};
  bool m_dlStartupMonotonic{true};
  DLDemuxPacket::Timeline m_dlStartupTimeline;
  double m_dlStartupLastBlDts{DVD_NOPTS_VALUE};
  double m_dlStartupLastElDts{DVD_NOPTS_VALUE};
  int64_t m_dlStatLastLog = 0;

  bool      m_last_added = true;
  uint8_t  *m_last_pData = nullptr;
  uint32_t  m_last_iSize = 0;

  DOVICMv40Mode m_appendCMv40ModeApplied{DOVICMv40Mode::CMV40_NONE};
  DOVICMv40AutoThreshold m_appendCMv40AutoThresholdApplied{DOVICMv40AutoThreshold::CMV40_AUTO_SOURCE};
  int m_appendCMv40Auto2ThresholdApplied{20};
  int m_cmv40DisplayMaxLumApplied{-1};
  int m_cmv40DvTypeApplied{-1};
  int m_cmv40VideoProcessorApplied{-1};
  unsigned int m_cmv40ActiveVpApplied{0};
  unsigned int m_cmv40DisplayCapsGenApplied{0};
  std::chrono::steady_clock::time_point m_cmv40NextDisplayCheck{};
  bool m_cmv40Vs10ConvertingApplied{false};
  std::atomic<unsigned int> m_dvSettingsGeneration{1};
  unsigned int m_dvSettingsGenApplied{0};
  bool m_cmv40Auto2PinnedLogged{false};
  bool m_cmv40VideoProcessorLogged{false};
  bool m_settingsCallbackRegistered{false};

  void DrainMetadataToClock();
  double RenderDisplayLatency();
  void SyncStreamHdrStaticMetadata(bool sendToDvDriver);

  uint32_t m_metadataToken{0};
  bool m_metaLeadLogged{false};
  bool m_dualLayer{false};
  bool m_stripHdr10Plus{false};
  struct Avs2Sequence
  {
    // B0 followed by its extensions in bitstream order.
    std::vector<std::vector<uint8_t>> headers;
    AVS2::StreamMeta meta;
  };
  std::shared_ptr<Avs2Sequence> m_avs2Sequence;
  std::shared_ptr<Avs2Sequence> m_avs2ReplaySequence;
  AmlAvs2Capabilities m_avs2Caps{};
  double m_avs2ContainerAspect{0.0};
  bool m_avs2SequencePrefix{false};
  bool m_avs2HintsDirty{false};
  bool m_avs2DropSlices{false};
  std::vector<uint8_t> m_avs2PendingPrefix;
  std::vector<uint8_t> m_avs2Combined;
  size_t m_avs2PacketOffset{0};
  std::optional<AVS2::PictureTiming> m_avs2KeyOrder;
  double m_avs2KeyPts{DVD_NOPTS_VALUE};
  int m_avs2LeadGuardPictures{0};
  bool RememberAvs2Header(const AVS2::Unit& unit);
  bool IsAvs2LeadingPicture(const AVS2::Unit& unit, double pts);
  bool PrepareAvs2Packet(const DemuxPacket& packet, double pts);
  bool SupportsAvs2Hints() const;
  void ApplyAvs2Hints();
  void PublishAvs2Hints();
  void ResetAvs2Access();
  void RestoreAvs2Sequence();
  struct CavsSequence
  {
    // B0 followed by its sequence-level extensions in bitstream order.
    std::vector<std::vector<uint8_t>> headers;
    CAVS::StreamMeta meta;
  };
  struct CavsAccessUnit
  {
    FallbackPacket packet;
    bool prepared{false};
    bool reopenDecoder{false};
    bool sequenceEnd{false};
    uint8_t codingType{0};
  };
  struct CavsParser
  {
    struct Timestamp
    {
      int64_t start;
      int64_t end;
      double pts;
      double dts;
      bool drop;
    };
    CavsParser();
    ~CavsParser();
    AVCodecParserContext* parser;
    AVCodecContext* codec;
    int64_t offset{0};
    std::deque<Timestamp> timestamps;
  };
  std::unique_ptr<CavsParser> m_cavsParser;
  size_t m_cavsBufferedBytes{0};
  std::shared_ptr<CavsSequence> m_cavsSequence;
  std::shared_ptr<CavsSequence> m_cavsReplaySequence;
  AmlAvsCapabilities m_cavsCaps{};
  bool m_cavsMultiActive{false};
  bool m_cavsFallback{false};
  bool m_cavsAtEof{false};
  bool m_cavsEosSent{false};
  double m_cavsContainerAspect{0.0};
  int m_cavsContainerFpsRate{0};
  int m_cavsContainerFpsScale{0};
  bool m_cavsContainerInterlaced{false};
  bool m_cavsContainerFieldRate{false};
  bool m_cavsSequencePrefix{false};
  bool m_cavsNeedSecondRef{false};
  std::deque<CavsAccessUnit> m_cavsPendingUnits;
  bool RememberCavsHeader(const CAVS::Unit& unit);
  void QueueCavsAccessUnits(const uint8_t* data, int size, double pts, double dts);
  bool PrepareCavsAccessUnit(CavsAccessUnit& unit);
  bool SubmitCavsAccessUnits();
  bool SupportsCavsHints() const;
  void ApplyCavsHints();
  void PublishCavsHints();
  void ResetCavsAccess();
  void RestoreCavsSequence();
  int m_nalLengthSize{0};
  double m_lastCommitPts{0.0};
  std::string m_av1HintMdcv;
  std::string m_av1HintCll;
  HDRStaticMetadataInfo m_av1HdrStaticMetadataInfo;
  AMLFrameMetadata m_streamMeta;
  AMLFrameMetadata m_pendingMeta;
  AMLFrameMetadata m_lastMeta;
  CAMLFrameMetadataSequencer m_metadataSequencer;

};

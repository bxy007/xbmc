/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <math.h>

#include <iterator>
#include <limits>
#include <utility>

#include "DVDCodecs/DVDFactoryCodec.h"
#include "DVDVideoCodecAmlogic.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include <algorithm>
#include "windowing/GraphicContext.h"
#include "DVDClock.h"
#include "windowing/WinSystem.h"
#include "DVDStreamInfo.h"
#include "AMLCodec.h"
#include "ServiceBroker.h"
#include "cores/DataCacheCore.h"

extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/hdr_dynamic_metadata.h>
#include <libavutil/pixdesc.h>
}

#include "platform/linux/SysfsPath.h"
#include "utils/AMLUtils.h"
#include "utils/HDRMetadataUtils.h"
#include "utils/TimeUtils.h"
#include "utils/log.h"
#include "utils/LogThrottle.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "threads/Thread.h"

#define __MODULE_NAME__ "DVDVideoCodecAmlogic"

namespace
{
constexpr const char* VC1_FORCE_FRAMEINT_PATH = "/sys/module/amvdec_vc1/parameters/force_frameint";
constexpr const char* VC1_DROP_FRAME_PATH = "/sys/module/amlvideodri/parameters/drop_frame_enable";

constexpr double MAX_VALID_TIMESTAMP = 100000000000.0;
constexpr double DL_STARTUP_WINDOW = 5.0 * DVD_TIME_BASE;

inline bool IsValidTimestamp(double ts)
{
  return ts != DVD_NOPTS_VALUE && ts >= 0.0 && std::isfinite(ts) && ts < MAX_VALID_TIMESTAMP;
}

bool IsNativeDualLayerMatch(const DLDemuxPacket& bl, const DLDemuxPacket& el, double tolerance)
{
  return bl.timeline == el.timeline && IsValidTimestamp(bl.dts) && IsValidTimestamp(el.dts) &&
         std::abs(bl.dts - el.dts) <= tolerance &&
         (!IsValidTimestamp(bl.pts) || !IsValidTimestamp(el.pts) ||
          std::abs(bl.pts - el.pts) <= tolerance);
}

// vdec_input's 32 MiB frame-block budget includes 16 KiB extra padding and
// up to 127 bytes of cache-line padding before block allocation.
constexpr size_t MAX_AVS2_PACKET = 32 * 1024 * 1024 - 16 * 1024 - 128;
constexpr int MAX_AVS2_LEADING_PICTURES = 32;

double Avs2Timestamp(double timestamp)
{
  // vdec_set_pts64 multiplies the microsecond timestamp by 9 before dividing by 100.
  return timestamp >= 0.0 && timestamp < static_cast<double>(std::numeric_limits<uint64_t>::max() / 9)
             ? timestamp
             : DVD_NOPTS_VALUE;
}
} // namespace

CAMLVideoBufferPool::~CAMLVideoBufferPool()
{
  CLog::Log(LOGDEBUG, "CAMLVideoBufferPool::~CAMLVideoBufferPool: Deleting {:d} buffers", static_cast<unsigned int>(m_videoBuffers.size()) );
  for (auto buffer : m_videoBuffers)
    delete buffer;
}

CVideoBuffer* CAMLVideoBufferPool::Get()
{
  std::unique_lock<CCriticalSection> lock(m_criticalSection);

  if (m_freeBuffers.empty())
  {
    m_freeBuffers.push_back(m_videoBuffers.size());
    m_videoBuffers.push_back(new CAMLVideoBuffer(static_cast<int>(m_videoBuffers.size())));
  }
  int bufferIdx(m_freeBuffers.back());
  m_freeBuffers.pop_back();

  m_videoBuffers[bufferIdx]->Acquire(shared_from_this());

  return m_videoBuffers[bufferIdx];
}

void CAMLVideoBufferPool::Return(int id)
{
  std::unique_lock<CCriticalSection> lock(m_criticalSection);
  if (m_videoBuffers[id]->m_amlCodec)
  {
    m_videoBuffers[id]->m_amlCodec->ReleaseFrame(m_videoBuffers[id]->m_bufferIndex, true);
    m_videoBuffers[id]->m_amlCodec = nullptr;
  }
  m_freeBuffers.push_back(id);
}

void CAMLVideoBufferPool::ReleaseAllBuffers()
{
  std::unique_lock<CCriticalSection> lock(m_criticalSection);
  for (auto& buf : m_videoBuffers)
  {
    if (buf && buf->m_amlCodec)
    {
      buf->m_amlCodec->ReleaseFrame(buf->m_bufferIndex, true);
      buf->m_amlCodec = nullptr;
    }
  }
}

/***************************************************************************/

CDVDVideoCodecAmlogic::CDVDVideoCodecAmlogic(CProcessInfo &processInfo)
  : CDVDVideoCodec(processInfo)
  , m_pFormatName("amcodec")
  , m_opened(false)
  , m_codecControlFlags(0)
  , m_framerate(0.0)
  , m_video_rate(0)
  , m_has_keyframe(false)
{
  if (const auto settingsComponent = CServiceBroker::GetSettingsComponent())
  {
    if (const auto settings = settingsComponent->GetSettings())
    {
      settings->RegisterCallback(this, {
          CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO2_THRESHOLD,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_OVERRIDE,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MAX_LUM,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OVERRIDE,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MAX_LUM,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST,
          CSettings::SETTING_SUBTITLES_DOLBYVISION_L5_SIGNAL_MODE,
      });
      m_settingsCallbackRegistered = true;
    }
  }
}

CDVDVideoCodecAmlogic::~CDVDVideoCodecAmlogic()
{
  if (m_vc1ForceFrameIntEnabled)
    CSysfsPath(VC1_FORCE_FRAMEINT_PATH, 0);
  if (m_vc1DropFrameEnabled)
    CSysfsPath(VC1_DROP_FRAME_PATH, 0);

  if (m_settingsCallbackRegistered)
  {
    if (const auto settingsComponent = CServiceBroker::GetSettingsComponent())
    {
      if (const auto settings = settingsComponent->GetSettings())
        settings->UnregisterCallback(this);
    }
  }

  Close();
}

void CDVDVideoCodecAmlogic::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting) return;

  const std::string& id = setting->GetId();
  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO2_THRESHOLD ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_OVERRIDE ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MAX_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OVERRIDE ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MAX_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR)
    m_dvSettingsGeneration.fetch_add(1, std::memory_order_release);
  else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5 ||
           id == CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST ||
           id == CSettings::SETTING_SUBTITLES_DOLBYVISION_L5_SIGNAL_MODE)
    aml_dv_push_l5_flags();
}

DOVICMv40Mode CDVDVideoCodecAmlogic::EffectiveCMv40Mode(DOVICMv40Mode mode)
{
  if (mode == DOVICMv40Mode::CMV40_NONE)
    return mode;

  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  const auto settings = settingsComponent ? settingsComponent->GetSettings() : nullptr;
  const bool vpEngaged =
      (settings && settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) != 0) ||
      (aml_dv_active_video_processor_mode() != 0);
  if (vpEngaged)
  {
    if (!m_cmv40VideoProcessorLogged)
    {
      logM(LOGINFO, "DV HEVC bitstream - CMv4.0 append suppressed: the video processor is "
                    "engaged, so the trims never reach the Dolby Vision engine");
      m_cmv40VideoProcessorLogged = true;
    }
    return DOVICMv40Mode::CMV40_NONE;
  }
  m_cmv40VideoProcessorLogged = false;

  if (mode != DOVICMv40Mode::CMV40_AUTO2 ||
      !aml_dv_player_led_output_active(m_hints.hdrType, m_hints.bitdepth))
    return mode;

  if (!m_cmv40Auto2PinnedLogged)
  {
    logM(LOGINFO, "DV HEVC bitstream - CMv4.0 Auto2 pinned to Always on player-led output: "
                  "a per-frame CMv2.9/CMv4.0 change re-latches Dolby Vision at the sink");
    m_cmv40Auto2PinnedLogged = true;
  }
  return DOVICMv40Mode::CMV40_ALWAYS;
}

void CDVDVideoCodecAmlogic::ApplyDynamicDoViSettings(bool initialize)
{
  if (!m_bitstream) return;

  const bool vs10Converting = aml_dv_vs10_converting();
  const unsigned int activeVpMode = aml_dv_active_video_processor_mode();
  const bool outputChanged = vs10Converting != m_cmv40Vs10ConvertingApplied ||
                             activeVpMode != m_cmv40ActiveVpApplied;
  if (initialize || outputChanged)
  {
    m_bitstream->SetCMv40Vs10Converting(vs10Converting);
    m_cmv40Vs10ConvertingApplied = vs10Converting;
    m_cmv40ActiveVpApplied = activeVpMode;
  }

  const unsigned int gen = m_dvSettingsGeneration.load(std::memory_order_acquire);
  const unsigned int capsGen = aml_dv_display_caps_generation();
  const bool usesDisplayPeak = m_appendCMv40ModeApplied == DOVICMv40Mode::CMV40_AUTO2 ||
      (m_appendCMv40ModeApplied == DOVICMv40Mode::CMV40_AUTO &&
       m_appendCMv40AutoThresholdApplied == DOVICMv40AutoThreshold::CMV40_AUTO_SOURCE);
  // HDMI can renegotiate without a Kodi mode change. Read EDID at most once a second
  // during playback that uses the display peak.
  const bool checkDisplay = usesDisplayPeak &&
      m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
      m_cmv40DvTypeApplied == DV_TYPE_DISPLAY_LED &&
      std::chrono::steady_clock::now() >= m_cmv40NextDisplayCheck;
  if (!initialize && !outputChanged && !checkDisplay && gen == m_dvSettingsGenApplied &&
      capsGen == m_cmv40DisplayCapsGenApplied)
    return;

  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const auto mode = static_cast<DOVICMv40Mode>(
      settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND));
  const auto threshold = static_cast<DOVICMv40AutoThreshold>(
      settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER));
  const int auto2Threshold = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO2_THRESHOLD);
  const auto dvType = aml_dv_type();
  int displayMaxLum = 0;
  if (mode != DOVICMv40Mode::CMV40_NONE)
  {
    const auto target = aml_display_profile_mode(aml_vs10_by_hdrtype(m_hints.hdrType, m_hints.bitdepth), dvType);
    displayMaxLum = aml_current_display_profile(target, dvType).maxLumNits;
  }
  const int videoProcessor = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  m_dvSettingsGenApplied = gen;
  m_cmv40DisplayCapsGenApplied = capsGen;
  m_cmv40NextDisplayCheck = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  if (!initialize && !outputChanged && mode == m_appendCMv40ModeApplied &&
      threshold == m_appendCMv40AutoThresholdApplied &&
      auto2Threshold == m_appendCMv40Auto2ThresholdApplied &&
      displayMaxLum == m_cmv40DisplayMaxLumApplied && dvType == m_cmv40DvTypeApplied &&
      videoProcessor == m_cmv40VideoProcessorApplied)
    return;

  m_bitstream->SetCMv40DisplayParams(dvType, displayMaxLum);
  m_bitstream->SetAppendCMv40(EffectiveCMv40Mode(mode));
  m_bitstream->SetCMv40AutoThreshold(threshold);
  m_bitstream->SetCMv40Auto2ThresholdPct(auto2Threshold);
  m_appendCMv40ModeApplied = mode;
  m_appendCMv40AutoThresholdApplied = threshold;
  m_appendCMv40Auto2ThresholdApplied = auto2Threshold;
  m_cmv40DisplayMaxLumApplied = displayMaxLum;
  m_cmv40DvTypeApplied = dvType;
  m_cmv40VideoProcessorApplied = videoProcessor;

  logM(LOGINFO, "DV HEVC bitstream - CMv4.0 append mode [{:d}] auto trigger [{:d}] auto2 headroom [{:d}%] display [{:d}nits] dvType [{:d}]",
       static_cast<int>(mode), static_cast<int>(threshold), auto2Threshold, displayMaxLum, static_cast<int>(dvType));
}

std::unique_ptr<CDVDVideoCodec> CDVDVideoCodecAmlogic::Create(CProcessInfo& processInfo)
{
  return std::make_unique<CDVDVideoCodecAmlogic>(processInfo);
}

bool CDVDVideoCodecAmlogic::Register()
{
  CDVDFactoryCodec::RegisterHWVideoCodec("amlogic_dec", CDVDVideoCodecAmlogic::Create);
  return true;
}

bool CDVDVideoCodecAmlogic::Open(CDVDStreamInfo &hints, CDVDCodecOptions &options)
{
  const bool isVc1 = (hints.codec == AV_CODEC_ID_VC1 || hints.codec == AV_CODEC_ID_WMV3);
  if (!isVc1 &&
      !CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_USEAMCODEC))
    return false;
  if ((hints.stills && hints.fpsrate == 0) ||
      (hints.width == 0 && hints.codec != AV_CODEC_ID_AVS2 && hints.codec != AV_CODEC_ID_CAVS))
    return false;

  // close open decoder if necessary
  if (m_Codec)
    Close();

  m_bitstream.reset();
  m_bitparser.reset();
  m_vc1Parser.reset();
  m_mpeg2_sequence.reset();
  m_h264_sequence.reset();
  m_hints = hints;
  m_hints.pClock = hints.pClock;

  const bool manageHdr = !m_hints.cryptoSession && !m_hints.interlaced &&
                         (m_hints.codec == AV_CODEC_ID_HEVC ||
                          m_hints.codec == AV_CODEC_ID_AV1 ||
                          m_hints.codec == AV_CODEC_ID_VP9 ||
                          m_hints.codec == AV_CODEC_ID_AVS2) &&
                         aml_dv_mode() != DV_MODE_OFF &&
                         CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
                             CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) == 0 &&
                         aml_dv_hdr_policy_supported();
  m_nalLengthSize = 0;
  m_stripHdr10Plus = false;
  m_avs2Sequence.reset();
  m_avs2ReplaySequence.reset();
  ResetAvs2Access();
  m_cavsSequence.reset();
  m_cavsReplaySequence.reset();
  m_cavsMultiActive = false;
  ResetCavsAccess();
  m_hdr10PlusUpgraded = false;
  m_streamMeta = {};
  m_metadataSequencer.Reset();
  ResetDualLayerState();

  CLog::Log(LOGDEBUG, "{}::{} - codec {:d} profile:{:d} extra_size:{:d} fps:{:d}/{:d}",
    __MODULE_NAME__, __FUNCTION__, m_hints.codec, m_hints.profile, m_hints.extradata.GetSize(), m_hints.fpsrate, m_hints.fpsscale);

  switch(m_hints.codec)
  {
    case AV_CODEC_ID_MJPEG:
      m_pFormatName = "am-mjpeg";
      break;
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_MPEG2VIDEO:
      aml_set_mpeg2_keep_progressive(
          m_hints.width > CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG2) &&
          CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_AMLMPEG2KEEPPROG));

      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG2))
        goto FAIL;

      switch(m_hints.profile)
      {
        case AV_PROFILE_MPEG2_422:
          CLog::Log(LOGDEBUG, "{}: MPEG2 unsupported hints.profile({:d})", __MODULE_NAME__, m_hints.profile);
          goto FAIL;
      }

      // if we have SD PAL content assume it is widescreen
      // correct aspect ratio will be detected later anyway
      if ((m_hints.width == 720 || m_hints.width == 544 || m_hints.width == 480) && m_hints.height == 576 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;

      m_mpeg2_sequence_pts = 0;
      m_mpeg2_sequence = std::make_unique<mpeg2_sequence>();
      m_mpeg2_sequence->width  = m_hints.width;
      m_mpeg2_sequence->height = m_hints.height;
      m_mpeg2_sequence->ratio  = m_hints.aspect;
      m_mpeg2_sequence->fps_rate  = m_hints.fpsrate;
      m_mpeg2_sequence->fps_scale  = m_hints.fpsscale;
      m_pFormatName = "am-mpeg2";
      break;
    case AV_CODEC_ID_H264:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264))
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::h264 size check failed {:d}",CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264));
        goto FAIL;
      }
      switch(hints.profile)
      {
        case AV_PROFILE_H264_HIGH_10:
        case AV_PROFILE_H264_HIGH_10_INTRA:
        case AV_PROFILE_H264_HIGH_422:
        case AV_PROFILE_H264_HIGH_422_INTRA:
        case AV_PROFILE_H264_HIGH_444_PREDICTIVE:
        case AV_PROFILE_H264_HIGH_444_INTRA:
        case AV_PROFILE_H264_CAVLC_444:
          CLog::Log(LOGDEBUG, "{}: H264 unsupported hints.profile({:d})", __MODULE_NAME__, m_hints.profile);
          goto FAIL;
      }
      if ((aml_support_h264_4k2k() == AML_NO_H264_4K2K) && ((m_hints.width > 1920) || (m_hints.height > 1088)))
      {
        CLog::Log(LOGDEBUG, "{}::{} - 4K H264 is supported only on Amlogic S802 and S812 chips or newer", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }

      if (m_hints.aspect == 0.0)
      {
        m_h264_sequence_pts = 0;
        m_h264_sequence = std::make_unique<h264_sequence>();
        m_h264_sequence->width  = m_hints.width;
        m_h264_sequence->height = m_hints.height;
        m_h264_sequence->ratio  = m_hints.aspect;
      }

      if (m_hints.codec_tag == MKTAG('M', 'V', 'C', '1'))
        m_pFormatName = "am-h264mvc";
      else
        m_pFormatName = "am-h264";
      // convert h264-avcC to h264-annex-b as h264-avcC
      // under streamers can have issues when seeking.
      if (m_hints.extradata && m_hints.extradata.GetData()[0] == 1)
      {
        m_bitstream = std::make_unique<CBitstreamConverter>(m_hints);
        m_bitstream->Open(true);
        m_bitstream->ResetStartDecode();
        // make sure we do not leak the existing m_hints.extradata
        m_hints.extradata = {};
        m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraSize());
        memcpy(m_hints.extradata.GetData(), m_bitstream->GetExtraData(), m_hints.extradata.GetSize());
      }
      else
      {
        m_bitparser = std::make_unique<CBitstreamParser>();
        m_bitparser->Open();
      }

      // if we have SD PAL content assume it is widescreen
      // correct aspect ratio will be detected later anyway
      if (m_hints.width == 720 && m_hints.height == 576 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;

      // assume widescreen for "HD Lite" channels
      // correct aspect ratio will be detected later anyway
      if ((m_hints.width == 1440 || m_hints.width ==1280) && m_hints.height == 1080 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;;

      break;
    case AV_CODEC_ID_MPEG4:
    case AV_CODEC_ID_MSMPEG4V2:
    case AV_CODEC_ID_MSMPEG4V3:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG4))
        goto FAIL;
      m_pFormatName = "am-mpeg4";
      break;
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
      // amcodec can't handle h263
      CLog::Log(LOGDEBUG, "{}::{} - amcodec does not support H263", __MODULE_NAME__, __FUNCTION__);
      goto FAIL;
//    case AV_CODEC_ID_FLV1:
//      m_pFormatName = "am-flv1";
//      break;
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
    case AV_CODEC_ID_RV30:
    case AV_CODEC_ID_RV40:
      // m_pFormatName = "am-rv";
      // rmvb is not handled well by amcodec
      CLog::Log(LOGDEBUG, "{}::{} - amcodec does not support RMVB", __MODULE_NAME__, __FUNCTION__);
      goto FAIL;
    case AV_CODEC_ID_VC1:
    case AV_CODEC_ID_WMV3:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
        CSettings::SETTING_VIDEOPLAYER_USEAMCODECVC1))
      {
        if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
          CSettings::SETTING_VIDEOPLAYER_USEAMCODECVC1) != 9998)
        {
          CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::vc1 {:d} disabled by user",
            CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
            CSettings::SETTING_VIDEOPLAYER_USEAMCODECVC1));
          goto FAIL;
        }
        else if (m_hints.fpsrate <= 24000)
        {
          CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::vc1 {:d} disabled by user",
            CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
            CSettings::SETTING_VIDEOPLAYER_USEAMCODECVC1));
          goto FAIL;
        }
      }

      switch(m_hints.codec)
      {
        case AV_CODEC_ID_VC1:
          m_pFormatName = "am-vc1";
          break;
        case AV_CODEC_ID_WMV3:
          m_pFormatName = "am-wmv3";
          break;
        default:
          goto FAIL;
      }
      m_vc1Parser = std::make_unique<CVC1BitstreamParser>();
      {
        const auto settingsComponent = CServiceBroker::GetSettingsComponent();
        const auto advancedSettings =
            settingsComponent ? settingsComponent->GetAdvancedSettings() : nullptr;
        m_vc1ForceFrameIntEnabled = advancedSettings && advancedSettings->m_vc1ForceFrameInt;
        m_vc1DropFrameEnabled = advancedSettings && advancedSettings->m_vc1DropFrame;
      }
      m_vc1ForceFrameIntLast = -1;
      m_vc1ForceFrameIntLocked = false;
      if (m_vc1ForceFrameIntEnabled)
        CSysfsPath(VC1_FORCE_FRAMEINT_PATH, 0);
      if (m_vc1DropFrameEnabled)
        CSysfsPath(VC1_DROP_FRAME_PATH, 1);
      break;
    case AV_CODEC_ID_CAVS:
    {
      m_cavsSequence = std::make_shared<CavsSequence>();
      m_cavsCaps = aml_get_avs_capabilities();
      m_cavsMultiActive = false;
      m_cavsParser = std::make_unique<CavsParser>();
      if (!m_cavsParser->parser || !m_cavsParser->codec)
        goto FAIL;
      m_cavsContainerAspect = hints.aspect;
      m_cavsContainerFpsRate = hints.fpsrate;
      m_cavsContainerFpsScale = hints.fpsscale;
      m_cavsContainerInterlaced = hints.interlaced;
      m_cavsContainerFieldRate = hints.fpsrate_doubled;
      if (!m_hints.avs2ContainerMetadata)
      {
        m_hints.avs2ContainerMetadata = std::make_shared<const Avs2ContainerMetadata>(
            Avs2ContainerMetadata{hints.colorRange, hints.colorSpace, hints.colorPrimaries,
                                  hints.colorTransferCharacteristic, StreamHdrType::HDR_TYPE_NONE,
                                  false, nullptr, nullptr});
      }
      bool sawPicture = false;
      CAVS::ForEachUnit(hints.extradata.GetData(), hints.extradata.GetSize(),
                        [&](const CAVS::Unit& unit)
                        {
                          if (sawPicture)
                            return;
                          if (CAVS::IsPicture(unit))
                          {
                            if (const auto pic = CAVS::ParsePicture(unit, m_cavsSequence->meta))
                              CAVS::ObservePicture(m_cavsSequence->meta, *pic);
                            sawPicture = true;
                          }
                          else
                            RememberCavsHeader(unit);
                        });
      ApplyCavsHints();
      if (!SupportsCavsHints())
      {
        logM(LOGDEBUG, "AVS1/AVS+ hardware does not support {}x{} profile {:#x} at {} bits{}",
             m_hints.width, m_hints.height, m_hints.profile, m_hints.bitdepth,
             (m_cavsSequence && m_cavsSequence->meta.legacyDraft) ? " (pre-2006 draft)" : "");
        goto FAIL;
      }
      if (!m_cavsSequence->headers.empty())
        m_cavsReplaySequence = m_cavsSequence;
      m_pFormatName = "am-avs";
      break;
    }
    case AV_CODEC_ID_AVS2:
      m_avs2Sequence = std::make_shared<Avs2Sequence>();
      m_avs2Caps = aml_get_avs2_capabilities();
      m_avs2ContainerAspect = hints.aspect;
      if (!m_hints.avs2ContainerMetadata)
      {
        // Non-FFmpeg demuxers provide their container defaults directly in hints.
        m_hints.avs2ContainerMetadata = std::make_shared<const Avs2ContainerMetadata>(
            Avs2ContainerMetadata{hints.colorRange, hints.colorSpace, hints.colorPrimaries,
                                 hints.colorTransferCharacteristic, hints.hdrType, hints.transferInferred,
                                 hints.masteringMetadata, hints.contentLightMetadata});
      }
      AVS2::ForEachUnit(hints.extradata.GetData(), hints.extradata.GetSize(),
                        [this](const AVS2::Unit& unit) { RememberAvs2Header(unit); });
      if (m_avs2Sequence->meta.hasSeq || m_avs2Sequence->meta.hasSde || m_avs2Sequence->meta.hasHdrStatic)
        ApplyAvs2Hints();
      if (!SupportsAvs2Hints())
      {
        logM(LOGDEBUG, "AVS2 hardware does not support {}x{} profile {} at {} bits",
             m_hints.width, m_hints.height, m_hints.profile, m_hints.bitdepth);
        goto FAIL;
      }
      if (!m_avs2Sequence->headers.empty())
        m_avs2ReplaySequence = m_avs2Sequence;
      m_pFormatName = "am-avs2";
      break;
    case AV_CODEC_ID_VP9:
      if (!aml_support_vp9())
      {
        CLog::Log(LOGDEBUG, "{}::{} - VP9 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-vp9";
      break;
    case AV_CODEC_ID_AV1:
      if (!aml_support_av1())
      {
        CLog::Log(LOGDEBUG, "{}::{} - AV1 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-av1";
      break;
    case AV_CODEC_ID_HEVC:
      if (aml_support_hevc()) {
        if (!aml_support_hevc_8k4k() && ((m_hints.width > 4096) || (m_hints.height > 2176)))
        {
          CLog::Log(LOGDEBUG, "{}::{} - 8K HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
          goto FAIL;
        } else if (!aml_support_hevc_4k2k() && ((m_hints.width > 1920) || (m_hints.height > 1088)))
        {
          CLog::Log(LOGDEBUG, "{}::{} - 4K HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
          goto FAIL;
        }
      } else {
        CLog::Log(LOGDEBUG, "{}::{} - HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      if ((hints.profile == AV_PROFILE_HEVC_MAIN_10) && !aml_support_hevc_10bit())
      {
        CLog::Log(LOGDEBUG, "{}::{} - HEVC 10-bit hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      if (m_hints.bitdepth > 10)
      {
        logM(LOGDEBUG,
             "CDVDVideoCodecAmlogic::Open - HEVC {}-bit exceeds Amlogic AVE-10 HW Main 10 limit "
             "(vh265.c returns DECODER_FATAL_ERROR_SIZE_OVERFLOW on bit_depth_luma/chroma > 10); "
             "falling back to software",
             m_hints.bitdepth);
        goto FAIL;
      }
      {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(
            static_cast<AVPixelFormat>(m_hints.pixelFormat));
        if (desc && desc->log2_chroma_w == 0 && desc->log2_chroma_h == 0)
        {
          logM(LOGDEBUG,
               "CDVDVideoCodecAmlogic::Open - HEVC 4:4:4 chroma ({}) not supported by Amlogic HW "
               "HEVC decoder (Main Profile spec is 4:2:0 only); falling back to software",
               desc->name);
          goto FAIL;
        }
        if (desc && desc->log2_chroma_w == 1 && desc->log2_chroma_h == 0)
        {
          logM(LOGDEBUG,
               "CDVDVideoCodecAmlogic::Open - HEVC 4:2:2 chroma ({}) not supported by Amlogic HW "
               "HEVC decoder (Main Profile spec is 4:2:0 only); falling back to software",
               desc->name);
          goto FAIL;
        }
      }
      m_pFormatName = "am-h265";
      if (m_hints.extradata.GetSize() > 21 && m_hints.extradata.GetData()[0] == 1)
        m_nalLengthSize = (m_hints.extradata.GetData()[21] & 0x3) + 1;

      m_bitstream = std::make_unique<CBitstreamConverter>(m_hints);
      m_bitstream->SetAmlogicElStartupGate(!m_hints.cryptoSession &&
                                          aml_dv_mode() != DV_MODE_OFF);
      m_bitstream->Open(true);

      if (!m_hints.cryptoSession && aml_dv_mode() != DV_MODE_OFF && m_hints.extradata &&
          m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
      {
        aml_dv_refresh_vs10_converting(m_hints.hdrType, m_hints.bitdepth);
        ApplyDynamicDoViSettings(true);
      }

      // The managed decoder receives the original dynamic HDR SEI messages.
      if (!manageHdr && !m_hints.cryptoSession && aml_dv_mode() != DV_MODE_OFF)
      {
        auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();

        const int dualPriority = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY);
        const bool convertHdr10Plus =
            settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT);

        if (m_hints.extradata)
        {
          if (dualPriority == 1)
            m_bitstream->SetDualPriorityHdr10Plus(true);

          // Apply HDR10+ priority for every HEVC stream that also carries dynamic metadata.
          if (dualPriority == 1)
          {
            CLog::Log(LOGINFO, "{}::{} - HEVC bitstream - if stream also contains HDR10+, native HDR10+ has priority.",
                      __MODULE_NAME__, __FUNCTION__);
          }
          else if (convertHdr10Plus)
          {
            bool preferConvertHdr10Plus = settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT);
            m_bitstream->SetPreferCovertHdr10Plus(preferConvertHdr10Plus);

            if (preferConvertHdr10Plus)
              CLog::Log(LOGINFO, "{}::{} - HEVC bitstream - if stream also contains HDR10+, conversion will be preferred over original Dolby Vision.",
                        __MODULE_NAME__, __FUNCTION__);
          }

          // Potential HDR10+ (Cannot tell at this point)
          if (convertHdr10Plus && dualPriority != 1)
          {
            PeakBrightnessSource peakBrightnessSource = static_cast<PeakBrightnessSource>(settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE));
            CLog::Log(LOGDEBUG, "{}::{} - HDR10 HEVC bitstream - if HDR10+ then will be converted to Dolby Vision P8.1 with brightness source [{:d}]",
              __MODULE_NAME__, __FUNCTION__, peakBrightnessSource);
            m_bitstream->SetConvertHdr10Plus(true);
            m_bitstream->SetConvertHdr10PlusPeakBrightnessSource(peakBrightnessSource);
          }

          if (settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT))
          {
            CLog::Log(LOGDEBUG, "{}::{} - HEVC bitstream - if HDR Vivid then statistics will be converted to Dolby Vision P8.1",
              __MODULE_NAME__, __FUNCTION__);
            m_bitstream->SetConvertHdrVivid(true);
          }
          else if (aml_display_support_hdrvivid())
          {
            CLog::Log(LOGINFO, "{}::{} - HDR Vivid conversion disabled; keep native metadata for receiver output",
                      __MODULE_NAME__, __FUNCTION__);
          }
        }

        // HDR10+ can be signaled by disc metadata or detected later in an HDR10 stream
        // (including Annex-B streams with empty extradata).
        const bool hdr10BaseLayer = m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
                                    m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS;
        if ((dualPriority == 1 || (!convertHdr10Plus && hdr10BaseLayer)) &&
            aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS) <
                DOLBY_VISION_OUTPUT_MODE_BYPASS)
        {
          logM(LOGINFO, "HEVC bitstream - remove HDR10+ metadata for VS10 processing");
          m_bitstream->SetRemoveHdr10Plus(true);
          m_stripHdr10Plus = true;
          if (dualPriority == 1)
            m_bitstream->SetRemoveDovi(true);
        }
      }

      // make sure we do not leak the existing m_hints.extradata
      m_hints.extradata = {};
      m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraSize());
      memcpy(m_hints.extradata.GetData(), m_bitstream->GetExtraData(), m_hints.extradata.GetSize());
      break;
    default:
      CLog::Log(LOGDEBUG, "{}: Unknown hints.codec({:d})", __MODULE_NAME__, m_hints.codec);
      goto FAIL;
  }

  m_aspect_ratio = m_hints.aspect;

  m_Codec = std::make_shared<CAMLCodec>(m_processInfo, m_hints, manageHdr);
  if (!m_Codec)
  {
    CLog::Log(LOGERROR, "{}: Failed to create Amlogic Codec", __MODULE_NAME__);
    goto FAIL;
  }

  // allocate a dummy VideoPicture buffer.
  m_videobuffer.Reset();

  m_videobuffer.iWidth  = m_hints.width;
  m_videobuffer.iHeight = m_hints.height;

  m_videobuffer.iDisplayWidth  = m_videobuffer.iWidth;
  m_videobuffer.iDisplayHeight = m_videobuffer.iHeight;
  if (m_hints.aspect > 0.0 && !m_hints.forced_aspect)
  {
    m_videobuffer.iDisplayWidth  = ((int)lrint(m_videobuffer.iHeight * m_hints.aspect)) & ~3;
    if (m_videobuffer.iDisplayWidth > m_videobuffer.iWidth)
    {
      m_videobuffer.iDisplayWidth  = m_videobuffer.iWidth;
      m_videobuffer.iDisplayHeight = ((int)lrint(m_videobuffer.iWidth / m_hints.aspect)) & ~3;
    }
  }

  m_videobuffer.hdrType = m_hints.hdrType;
  m_videobuffer.color_space = m_hints.colorSpace;
  m_videobuffer.color_primaries = m_hints.colorPrimaries;
  m_videobuffer.color_transfer = m_hints.colorTransferCharacteristic;

  m_processInfo.SetVideoDecoderName(m_pFormatName, true);
  m_processInfo.SetVideoDimensions(m_hints.width, m_hints.height);
  m_processInfo.SetVideoDeintMethod("hardware");
  m_processInfo.SetVideoDAR(m_hints.aspect);

  m_has_keyframe = false;

  if (m_hints.contentLightMetadata)
    m_streamMeta.hdrCll = AMLSerializeContentLight(*m_hints.contentLightMetadata);
  if (m_hints.masteringMetadata &&
      (m_hints.masteringMetadata->has_primaries || m_hints.masteringMetadata->has_luminance))
    m_streamMeta.hdrMdcv = AMLSerializeMastering(*m_hints.masteringMetadata);
  if (hints.dovi.dv_profile > 0)
    m_streamMeta.doviConfig = AMLSerializeDoviConfig(hints.dovi);
  m_dualLayer = hints.dovi.el_present_flag;

  m_av1HintMdcv = m_streamMeta.hdrMdcv;
  m_av1HintCll = m_streamMeta.hdrCll;
  m_av1HdrStaticMetadataInfo = m_hints.codec == AV_CODEC_ID_AVS2
                                   ? CServiceBroker::GetDataCacheCore().GetVideoHDRStaticMetadataInfo()
                                   : HDRStaticMetadataInfo{};
  SyncStreamHdrStaticMetadata(true);

  m_pendingMeta = m_streamMeta;
  m_lastMeta = m_streamMeta;
  m_metadataToken = CAMLFrameMetadataStore::GetInstance().Register();
  CAMLFrameMetadataStore::GetInstance().Publish(m_metadataToken, m_streamMeta);

  logM(LOGDEBUG, "Opened Amlogic Codec");
  return true;
FAIL:
  Close();
  return false;
}

void CDVDVideoCodecAmlogic::Close(void)
{
  if (m_metadataToken)
  {
    CAMLFrameMetadataStore::GetInstance().Unregister(m_metadataToken);
    m_metadataToken = 0;
  }

  CLog::Log(LOGDEBUG, "{}::{}", __MODULE_NAME__, __FUNCTION__);

  if (m_videoBufferPool)
  {
    auto pool = m_videoBufferPool->GetPtr();
    if (pool)
      static_cast<CAMLVideoBufferPool*>(pool.get())->ReleaseAllBuffers();
  }
  m_videoBufferPool = nullptr;

  if (m_Codec)
    m_Codec->CloseDecoder(false), m_Codec = nullptr;

  m_videobuffer.iFlags = 0;

  m_opened = false;

  m_freePackages.clear();
  m_last_added = true;
  m_last_pData = nullptr;
  m_last_iSize = 0;
  m_mpeg2_sequence_pts = 0;
  m_has_keyframe = false;
  m_avs2Sequence.reset();
  m_avs2ReplaySequence.reset();
  ResetAvs2Access();
  m_cavsSequence.reset();
  m_cavsReplaySequence.reset();
  m_cavsMultiActive = false;
  ResetCavsAccess();
  ResetDualLayerState();

  if (m_bitstream && (m_hints.codec == AV_CODEC_ID_H264 || m_hints.codec == AV_CODEC_ID_HEVC))
    m_bitstream->ResetStartDecode();
}

void CDVDVideoCodecAmlogic::ResetDualLayerState()
{
  while (!m_packages.empty())
  {
    RecycleDualLayerPacket(std::move(m_packages.front()));
    m_packages.pop_front();
  }
  m_dlStats = {};
  m_dlNoptsRun = 0;
  m_dlLastPts = DVD_NOPTS_VALUE;
  m_dlLastDts = DVD_NOPTS_VALUE;
  m_dlDtsHistoryTrusted = false;
  m_dlStartupMonotonic = true;
  m_dlStartupTimeline = {};
  m_dlStartupLastBlDts = DVD_NOPTS_VALUE;
  m_dlStartupLastElDts = DVD_NOPTS_VALUE;
}

DLDemuxPacket CDVDVideoCodecAmlogic::AcquireDualLayerPacket(std::size_t requiredCapacity)
{
  DLDemuxPacket packet;
  if (!m_freePackages.empty())
  {
    packet = std::move(m_freePackages.back());
    m_freePackages.pop_back();
  }

  if (packet.buffer.GetSize() < requiredCapacity)
    packet.buffer = FFmpegExtraData(requiredCapacity);

  return packet;
}

void CDVDVideoCodecAmlogic::RecycleDualLayerPacket(DLDemuxPacket&& packet)
{
  packet.size = 0;
  packet.isELPackage = false;
  packet.dts = 0.0;
  packet.pts = 0.0;
  packet.timeline = {};

  if (m_freePackages.size() < MAX_CACHED_DUAL_LAYER_PACKETS)
    m_freePackages.emplace_back(std::move(packet));
}

void CDVDVideoCodecAmlogic::TrackDualLayerStartup(const DLDemuxPacket& packet)
{
  const auto& timeline = packet.timeline;
  double& lastDts = packet.isELPackage ? m_dlStartupLastElDts : m_dlStartupLastBlDts;
  if (timeline.demuxerId < 0 || timeline.blurayClipEpoch == 0 || timeline.continuityEpoch == 0 ||
      !std::isfinite(timeline.ptsOffsetCorrection) || !std::isfinite(timeline.seamTimeOffset) ||
      (m_dlStartupTimeline.blurayClipEpoch != 0 && !(m_dlStartupTimeline == timeline)) ||
      !IsValidTimestamp(packet.dts) ||
      (IsValidTimestamp(lastDts) && packet.dts <= lastDts) ||
      (packet.pts != DVD_NOPTS_VALUE &&
       (!IsValidTimestamp(packet.pts) || packet.pts < packet.dts)))
  {
    m_dlStartupMonotonic = false;
    return;
  }

  m_dlStartupTimeline = timeline;
  lastDts = packet.dts;
}

bool CDVDVideoCodecAmlogic::CanPruneStartupBl(std::list<DLDemuxPacket>::const_iterator head,
                                            double tolerance) const
{
  const double deadline = IsValidTimestamp(head->pts) ? std::max(head->dts, head->pts) : head->dts;
  const double limit = head->dts + DL_STARTUP_WINDOW;
  if (!IsValidTimestamp(m_dlStartupLastElDts) || m_dlStartupLastElDts <= deadline + tolerance)
    return false;

  const DLDemuxPacket* previousEl = nullptr;

  for (auto bl = std::next(head); bl != m_packages.cend(); ++bl)
  {
    if (bl->isELPackage || bl->dts <= head->dts + tolerance)
      continue;
    if (bl->dts > limit)
      break;

    const DLDemuxPacket* partner = nullptr;
    for (const auto& el : m_packages)
    {
      if (!el.isELPackage)
        continue;
      if (el.dts > limit || el.dts > bl->dts + tolerance)
        break;
      if (!IsNativeDualLayerMatch(*bl, el, tolerance))
        continue;
      if (partner)
      {
        partner = nullptr;
        break;
      }
      partner = &el;
    }

    if (!partner)
      continue;
    // With native DTS increasing and PTS >= DTS, the second pair must pass
    // both of the head BL's possible match times.
    if (previousEl && previousEl->dts < partner->dts && partner->dts > deadline + tolerance)
      return true;
    previousEl = partner;
  }
  return false;
}

void CDVDVideoCodecAmlogic::PruneStartupEl(std::list<DLDemuxPacket>::iterator match,
                                          const DLDemuxPacket& bl,
                                          double tolerance)
{
  for (auto el = m_packages.begin(); el != match;)
  {
    if (!el->isELPackage)
    {
      ++el;
      continue;
    }
    if (!(el->timeline == bl.timeline) || !IsValidTimestamp(el->dts) ||
        el->dts + tolerance >= bl.dts || bl.dts - el->dts > DL_STARTUP_WINDOW)
      break;

    RecycleDualLayerPacket(std::move(*el));
    el = m_packages.erase(el);
    ++m_dlStats.prunedEL;
  }
}

bool CDVDVideoCodecAmlogic::DualLayerConvert(uint8_t *pData, uint32_t iSize, const DemuxPacket &packet)
{
  bool dual_layer_converted = false;

  ++(packet.isELPackage ? m_dlStats.el : m_dlStats.bl);

  const double frame_period = (m_hints.fpsrate > 0 && m_hints.fpsscale > 0)
    ? (static_cast<double>(DVD_TIME_BASE) * m_hints.fpsscale / m_hints.fpsrate)
    : (DVD_TIME_BASE / 24.0);
  // Match tolerance must scale with frame period and never exceed a full frame duration,
  // preventing adjacent frame cross-matching on high-framerate (e.g. 60fps) dual-layer streams.
  const double match_tolerance = frame_period * 0.8;
  constexpr size_t max_queue_depth = 128;
  // Upper bound on the number of consecutive access units whose Base Layer timestamp may be
  // reconstructed by extrapolation before the reconstruction is treated as untrustworthy.
  constexpr uint32_t max_timestamp_extrapolation = 120;

  const bool pkt_pts_valid = IsValidTimestamp(packet.pts);
  if (!pkt_pts_valid)
    ++(packet.isELPackage ? m_dlStats.untimedEL : m_dlStats.untimedBL);

  // Enqueue the incoming packet in arrival order. Both layers arrive in stream (decode) order.
  // Base Layer packets carry inter-frame dependencies and MUST strictly be emitted in arrival
  // order to the hardware decoder. Enqueuing first guarantees that we only ever pair and emit
  // the oldest un-emitted Base Layer packet, never allowing later BL frames to bypass earlier ones.
  DLDemuxPacket queuedPacket =
      AcquireDualLayerPacket(static_cast<std::size_t>(iSize) + AV_INPUT_BUFFER_PADDING_SIZE);
  memcpy(queuedPacket.buffer.GetData(), pData, iSize);
  memset(queuedPacket.buffer.GetData() + iSize, 0, AV_INPUT_BUFFER_PADDING_SIZE);
  queuedPacket.size = iSize;
  queuedPacket.isELPackage = packet.isELPackage;
  queuedPacket.dts = packet.dts;
  queuedPacket.pts = packet.pts;
  queuedPacket.timeline = {packet.demuxerId, packet.m_blurayClipEpoch, packet.m_continuityEpoch,
                           packet.m_ptsOffsetCorrection, packet.m_seamTimeOffset};
  // Convert can open the start gate on the pair whose older ELs we need to retire.
  const bool preStart = !m_bitstream->CanStartDecode();
  if (preStart && m_dlStartupMonotonic)
    TrackDualLayerStartup(queuedPacket);
  m_packages.emplace_back(std::move(queuedPacket));

  // Retry after an orphan is pruned, while converting at most one pair per call.
  for (auto oldestBlIt = m_packages.begin(); oldestBlIt != m_packages.end();)
  {
    if (oldestBlIt->isELPackage)
    {
      ++oldestBlIt;
      continue;
    }

    const bool bl_pts_valid = IsValidTimestamp(oldestBlIt->pts);
    const bool bl_dts_valid = IsValidTimestamp(oldestBlIt->dts);
    // CheckContinuity can blank a BL timestamp while the EL remains timed.
    // Decode order still advances by one AU; use it to find the matching EL
    // rather than pairing this BL with a stale, oldest queued EL.
    const double bl_match_dts =
        bl_dts_valid ? oldestBlIt->dts
                     : (!bl_pts_valid && m_dlDtsHistoryTrusted &&
                                IsValidTimestamp(m_dlLastDts) &&
                                m_dlNoptsRun < max_timestamp_extrapolation
                            ? m_dlLastDts + frame_period
                            : DVD_NOPTS_VALUE);
    const auto oldestElIt = std::find_if(
        m_packages.begin(), m_packages.end(),
        [](const auto& p) { return p.isELPackage; });

    auto matchElIt = m_packages.end();
    bool ordinal_match = false;
    bool native_dts_match = false;

    if (oldestElIt == m_packages.end())
    {
      // No Enhancement Layer candidate in queue yet; wait for partner packet.
    }
    else if ((!bl_pts_valid && !IsValidTimestamp(bl_match_dts)) ||
             (!IsValidTimestamp(oldestElIt->pts) && !IsValidTimestamp(oldestElIt->dts)))
    {
      // When either side lacks valid timestamps, fallback to ordinal (FIFO) pairing.
      matchElIt = oldestElIt;
      ordinal_match = true;
    }
    else
    {
      auto findBestMatch = [&](double bl_ts, auto get_el_ts, double& miss_delta) {
        double best_delta = std::numeric_limits<double>::infinity();
        auto best_it = m_packages.end();
        const double bl_corr_ts = bl_ts + oldestBlIt->timeline.ptsOffsetCorrection;

        for (auto it = m_packages.begin(); it != m_packages.end(); ++it)
        {
          if (!it->isELPackage || !IsValidTimestamp(get_el_ts(*it)))
            continue;

          const double el_ts = get_el_ts(*it);
          double delta = std::abs(bl_ts - el_ts);

          if (delta > match_tolerance)
          {
            const double rawDelta = std::abs(bl_corr_ts - (el_ts + it->timeline.ptsOffsetCorrection));
            if (rawDelta < delta)
              delta = rawDelta;
          }

          if (delta < best_delta)
          {
            best_delta = delta;
            best_it = it;
            if (delta == 0.0)
              break;
          }
        }

        if (best_delta > match_tolerance)
        {
          if (best_it != m_packages.end())
            miss_delta = best_delta;
          return m_packages.end();
        }
        return best_it;
      };

      // Tier 1: DTS-based nearest-neighbor (native decode causality dependency order).
      if (IsValidTimestamp(bl_match_dts))
      {
        matchElIt = findBestMatch(bl_match_dts, [](const auto& p) { return p.dts; },
                                  m_dlStats.missDtsDelta);
        native_dts_match = bl_dts_valid && matchElIt != m_packages.end();
      }

      // Tier 2: PTS-based nearest-neighbor fallback (when DTS is missing or did not match).
      if (matchElIt == m_packages.end() && bl_pts_valid)
        matchElIt = findBestMatch(oldestBlIt->pts, [](const auto& p) { return p.pts; },
                                  m_dlStats.missPtsDelta);
    }

    if (matchElIt == m_packages.end() && preStart && m_dlStartupMonotonic && bl_dts_valid &&
        CanPruneStartupBl(oldestBlIt, match_tolerance))
    {
      RecycleDualLayerPacket(std::move(*oldestBlIt));
      oldestBlIt = m_packages.erase(oldestBlIt);
      ++m_dlStats.prunedBL;
      continue;
    }

    if (matchElIt != m_packages.end())
    {
      if (ordinal_match)
        LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
                              "dlpair: ordinal pairing (isEL={})", packet.isELPackage);

      DLDemuxPacket& blPacket = *oldestBlIt;
      DLDemuxPacket& elPacket = *matchElIt;

      // Base Layer timestamps are authoritative.
      double bl_pts = blPacket.pts;
      double bl_dts = blPacket.dts;
      const bool bl_pts_native = IsValidTimestamp(bl_pts);
      const bool bl_dts_native = IsValidTimestamp(bl_dts);

      bool bl_pts_valid_cur = bl_pts_native;
      bool bl_dts_valid_cur = bl_dts_native;
      bool dts_history_trusted = bl_dts_native;

      // Extrapolate if Base Layer timestamp was blanked by CheckContinuity
      const double matched_el_pts =
          elPacket.pts + elPacket.timeline.ptsOffsetCorrection - blPacket.timeline.ptsOffsetCorrection;
      if (!bl_pts_native && IsValidTimestamp(elPacket.pts) &&
          IsValidTimestamp(matched_el_pts))
      {
        // PTS is in display order.  The matched EL preserves B-frame reorder;
        // adding one frame to the previous BL PTS does not.
        bl_pts = matched_el_pts;
        bl_pts_valid_cur = true;
        logComponentM(LOGDEBUG, LOGVIDEO,
                      "dlpair: recovered BL timing from matched EL pts={:.3f} dts={:.3f} "
                      "elDts={:.3f}",
                      bl_pts / DVD_TIME_BASE, bl_match_dts / DVD_TIME_BASE,
                      elPacket.dts / DVD_TIME_BASE);
      }
      else if (!bl_pts_native && IsValidTimestamp(m_dlLastPts) &&
               m_dlNoptsRun < max_timestamp_extrapolation)
      {
        bl_pts = m_dlLastPts + frame_period;
        bl_pts_valid_cur = true;
      }
      if (!bl_dts_native && m_dlDtsHistoryTrusted && IsValidTimestamp(m_dlLastDts) &&
          m_dlNoptsRun < max_timestamp_extrapolation)
      {
        bl_dts = m_dlLastDts + frame_period;
        bl_dts_valid_cur = true;
        dts_history_trusted = true;
      }
      if (!bl_dts_valid_cur)
      {
        bl_dts = bl_pts;
        bl_dts_valid_cur = bl_pts_valid_cur;
      }

      if (bl_pts_native)
        m_dlNoptsRun = 0;
      else if (bl_pts_valid_cur)
        ++m_dlNoptsRun;

      if (bl_pts_valid_cur)
        m_dlLastPts = bl_pts;
      if (bl_dts_valid_cur)
        m_dlLastDts = bl_dts;
      m_dlDtsHistoryTrusted = bl_dts_valid_cur && dts_history_trusted;

      const double convertPts = bl_pts_valid_cur ? bl_pts : DVD_NOPTS_VALUE;
      uint8_t* blData = blPacket.buffer.GetData();
      const uint32_t blSize = blPacket.size;
      uint8_t* elData = elPacket.buffer.GetData();
      const uint32_t elSize = elPacket.size;

      dual_layer_converted = m_bitstream->Convert(blData, blSize, elData, elSize, convertPts);

      if (dual_layer_converted)
      {
        if (m_hints.hdrType != StreamHdrType::HDR_TYPE_NONE && m_hints.codec == AV_CODEC_ID_HEVC)
        {
          m_pendingMeta = m_streamMeta;
          AMLLatchHevcDoviRpu(elData, elSize, m_nalLengthSize, m_pendingMeta);
          AMLLatchHevcSei(blData, blSize, m_nalLengthSize, m_pendingMeta);
          if (!m_pendingMeta.hdrMdcv.empty())
            m_streamMeta.hdrMdcv = m_pendingMeta.hdrMdcv;
          if (!m_pendingMeta.hdrCll.empty())
            m_streamMeta.hdrCll = m_pendingMeta.hdrCll;
        }

        ++m_dlStats.paired;
        if (ordinal_match)
          ++m_dlStats.ordered;
        if (preStart && m_dlStartupMonotonic && native_dts_match &&
            IsNativeDualLayerMatch(blPacket, elPacket, match_tolerance))
          PruneStartupEl(matchElIt, blPacket, match_tolerance);
        RecycleDualLayerPacket(std::move(*oldestBlIt));
        RecycleDualLayerPacket(std::move(*matchElIt));
        m_packages.erase(oldestBlIt);
        m_packages.erase(matchElIt);
      }
    }
    break;
  }

  while (m_packages.size() > max_queue_depth)
  {
    ++m_dlStats.evicted;
    RecycleDualLayerPacket(std::move(m_packages.front()));
    m_packages.pop_front();
  }

  if (m_packages.size() > m_dlStats.depthMax)
    m_dlStats.depthMax = static_cast<uint32_t>(m_packages.size());

  const int64_t now = CurrentHostCounter();
  if (now - m_dlStatLastLog >= CurrentHostFrequency())
  {
    m_dlStatLastLog = now;
    if (m_dlStats.bl > 0 || m_dlStats.el > 0 || m_dlStats.paired > 0)
    {
      const double miss = m_dlStats.missDtsDelta >= 0.0 ? m_dlStats.missDtsDelta
                                                       : m_dlStats.missPtsDelta;
      CLog::Log(LOGDEBUG,
                "dlpair: bl={} el={} paired={} ordinal={} untimedBL={} untimedEL={} evicted={} "
                "prunedBL={} prunedEL={} depth={} maxDepth={} missMs={:.1f} missPtsMs={:.1f} "
                "tolMs={:.1f}",
                m_dlStats.bl, m_dlStats.el, m_dlStats.paired, m_dlStats.ordered,
                m_dlStats.untimedBL, m_dlStats.untimedEL, m_dlStats.evicted,
                m_dlStats.prunedBL, m_dlStats.prunedEL,
                m_packages.size(), m_dlStats.depthMax,
                miss < 0.0 ? -1.0 : miss / 1000.0,
                m_dlStats.missPtsDelta < 0.0 ? -1.0 : m_dlStats.missPtsDelta / 1000.0,
                match_tolerance / 1000.0);
    }
    m_dlStats = {};
  }

  if (!dual_layer_converted)
    return false;

  if (!m_bitstream->CanStartDecode())
  {
    LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000, "waiting for keyframe (bitstream)");
    return false;
  }

  return true;
}

bool CDVDVideoCodecAmlogic::SingleLayerConvert(uint8_t *pData, uint32_t iSize, const DemuxPacket &packet) const {
  if (!m_bitstream->Convert(pData, iSize, packet.pts))
    return false;

  if (!m_bitstream->CanStartDecode())
  {
    LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000, "waiting for keyframe (bitstream)");
    return false;
  }

  return true;
}

namespace
{
bool PacketHasHdr10PlusSideData(const DemuxPacket& packet)
{
  if (!packet.pSideData || packet.iSideDataElems <= 0)
    return false;

  const AVPacketSideData* raw =
      av_packet_side_data_get(static_cast<AVPacketSideData*>(packet.pSideData),
                              packet.iSideDataElems, AV_PKT_DATA_DYNAMIC_HDR10_PLUS_RAW);
  if (raw && raw->size >= 6)
    return true;

  const AVPacketSideData* sd =
      av_packet_side_data_get(static_cast<AVPacketSideData*>(packet.pSideData),
                              packet.iSideDataElems, AV_PKT_DATA_DYNAMIC_HDR10_PLUS);
  return sd && sd->size >= sizeof(AVDynamicHDRPlus);
}

bool ReadLeb128(const uint8_t* p, uint32_t avail, uint64_t& value, uint32_t& len)
{
  value = 0;
  len = 0;
  for (uint32_t i = 0; i < 8 && i < avail; i++)
  {
    const uint8_t b = p[i];
    value |= static_cast<uint64_t>(b & 0x7F) << (7 * i);
    if (!(b & 0x80))
    {
      len = i + 1;
      return true;
    }
  }
  return false;
}

bool Av1PacketHasHdr10PlusT35(const uint8_t* data, uint32_t size)
{
  static constexpr uint8_t OBU_METADATA = 5;
  static constexpr uint64_t METADATA_TYPE_ITUT_T35 = 4;
  static constexpr uint8_t HDR10P_T35_HEAD[6] = {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04};

  uint32_t pos = 0;
  while (pos < size)
  {
    const uint8_t header = data[pos];
    if (header & 0x80)
      return false;
    const uint8_t obuType = (header >> 3) & 0x0F;
    const bool hasExtension = (header >> 2) & 0x01;
    const bool hasSize = (header >> 1) & 0x01;
    pos += 1 + (hasExtension ? 1 : 0);
    if (pos > size)
      return false;

    uint64_t payloadSize = size - pos;
    if (hasSize)
    {
      uint32_t lebLen = 0;
      if (!ReadLeb128(data + pos, size - pos, payloadSize, lebLen))
        return false;
      pos += lebLen;
      if (payloadSize > size - pos)
        return false;
    }

    if (obuType == OBU_METADATA && payloadSize > 0)
    {
      uint64_t metadataType = 0;
      uint32_t lebLen = 0;
      if (ReadLeb128(data + pos, static_cast<uint32_t>(payloadSize), metadataType, lebLen) &&
          metadataType == METADATA_TYPE_ITUT_T35 &&
          payloadSize >= lebLen + sizeof(HDR10P_T35_HEAD) &&
          memcmp(data + pos + lebLen, HDR10P_T35_HEAD, sizeof(HDR10P_T35_HEAD)) == 0)
        return true;
    }

    if (!hasSize)
      return false;
    pos += static_cast<uint32_t>(payloadSize);
  }
  return false;
}
}

void CDVDVideoCodecAmlogic::ResetAvs2Access()
{
  m_has_keyframe = false;
  m_avs2KeyOrder.reset();
  m_avs2KeyPts = DVD_NOPTS_VALUE;
  m_avs2LeadGuardPictures = 0;
  m_avs2PacketOffset = 0;
  m_avs2SequencePrefix = false;
  m_avs2DropSlices = false;
  m_avs2PendingPrefix.clear();
  m_avs2Combined.clear();
  m_avs2HintsDirty = true;
}

void CDVDVideoCodecAmlogic::RestoreAvs2Sequence()
{
  if (m_avs2ReplaySequence != m_avs2Sequence)
  {
    if (m_avs2ReplaySequence)
      m_avs2Sequence = m_avs2ReplaySequence;
    else if (!m_avs2Sequence->headers.empty())
      m_avs2ReplaySequence = m_avs2Sequence;
    if (!m_avs2Sequence->headers.empty())
      ApplyAvs2Hints();
  }
  ResetAvs2Access();
}

bool CDVDVideoCodecAmlogic::RememberAvs2Header(const AVS2::Unit& unit)
{
  if (unit.code == 0xb0)
  {
    // Before any frame is accepted, a complete in-band prefix can be the only
    // available bootstrap for a stream without container extradata.
    if (!m_avs2ReplaySequence && !m_avs2Sequence->headers.empty())
      m_avs2ReplaySequence = m_avs2Sequence;
    m_avs2Sequence = std::make_shared<Avs2Sequence>();
    AVS2::StreamMeta seq{};
    if (unit.size > AVS2::MAX_HEADER_BYTES || !AVS2::ParseUnit(unit, seq) ||
        seq.chromaFormat != 1 || seq.width > m_avs2Caps.maxWidth ||
        seq.height > m_avs2Caps.maxHeight || static_cast<int>(seq.bitDepth) > m_avs2Caps.maxBitDepth)
    {
      // A damaged or unsupported replacement sequence must not inherit an older B0.
      m_avs2Sequence->meta = seq;
      ResetAvs2Access();
      return false;
    }
    m_avs2Sequence->headers.emplace_back(unit.data, unit.data + unit.size);
    m_avs2Sequence->meta = seq;
    m_avs2SequencePrefix = true;
    m_avs2HintsDirty = true;
    return true;
  }

  if (unit.code != 0xb5 || unit.size < 5 || unit.size > AVS2::MAX_HEADER_BYTES)
  {
    // User data may occur between a sequence header and its extensions.
    if (unit.code != 0xb2 && unit.code != 0xb5)
      m_avs2SequencePrefix = false;
    return false;
  }

  const int id = unit.data[4] >> 4;
  auto meta = m_avs2Sequence->meta;
  if (id == 2 || id == 10)
  {
    if (!AVS2::ParseUnit(unit, meta))
      return false;
    m_avs2HintsDirty = true;
  }
  else if (!m_avs2SequencePrefix || id == 0)
    return false;

  // Never mutate the configuration used to recover after a rejected write.
  // Most packets contain no headers. Extension updates copy a shared snapshot once.
  if (m_avs2Sequence == m_avs2ReplaySequence)
    m_avs2Sequence = std::make_shared<Avs2Sequence>(*m_avs2Sequence);
  m_avs2Sequence->meta = meta;
  if (!m_avs2Sequence->headers.empty())
  {
    const auto previous =
        std::find_if(std::next(m_avs2Sequence->headers.begin()), m_avs2Sequence->headers.end(),
                     [id](const auto& part)
                     { return part.size() > 4 && part[3] == 0xb5 && (part[4] >> 4) == id; });
    if (previous != m_avs2Sequence->headers.end())
      m_avs2Sequence->headers.erase(previous);
    m_avs2Sequence->headers.emplace_back(unit.data, unit.data + unit.size);
  }
  return true;
}

bool CDVDVideoCodecAmlogic::SupportsAvs2Hints() const
{
  const int depth = m_hints.bitdepth > 0 ? m_hints.bitdepth : (m_hints.profile == 0x22 ? 10 : 8);
  return (!m_avs2Sequence->meta.hasSeq || m_avs2Sequence->meta.chromaFormat == 1) &&
         m_avs2Caps.maxBitDepth >= depth && m_hints.width <= m_avs2Caps.maxWidth &&
         m_hints.height <= m_avs2Caps.maxHeight;
}

void CDVDVideoCodecAmlogic::ApplyAvs2Hints()
{
  const auto& meta = m_avs2Sequence->meta;
  const auto& container = *m_hints.avs2ContainerMetadata;
  if (meta.hasSeq)
  {
    m_hints.width = meta.width;
    m_hints.height = meta.height;
    m_hints.profile = meta.profile;
    m_hints.level = meta.level;
    m_hints.bitdepth = meta.bitDepth;
    const double dar = AVS2::DisplayAspect(meta, meta.width, meta.height);
    m_hints.aspect = dar > 0.0 && !m_hints.forced_aspect ? dar : m_avs2ContainerAspect;
  }

  m_hints.colorRange = (meta.hasSde && meta.colorRange != AVCOL_RANGE_UNSPECIFIED)
                           ? meta.colorRange
                           : container.colorRange;
  m_hints.colorPrimaries = meta.colorPrimaries != AVCOL_PRI_UNSPECIFIED
                               ? meta.colorPrimaries
                               : container.colorPrimaries;
  m_hints.colorSpace =
      meta.colorSpace != AVCOL_SPC_UNSPECIFIED ? meta.colorSpace : container.colorSpace;
  m_hints.colorTransferCharacteristic = meta.colorTransfer != AVCOL_TRC_UNSPECIFIED
                                            ? meta.colorTransfer
                                            : container.colorTransferCharacteristic;
  m_hints.hdrType = container.hdrType;
  m_hints.transferInferred = container.transferInferred;
  if (meta.colorTransfer != AVCOL_TRC_UNSPECIFIED)
  {
    m_hints.transferInferred = false;
    if (meta.colorTransfer == AVCOL_TRC_ARIB_STD_B67)
      m_hints.hdrType = StreamHdrType::HDR_TYPE_HLG;
    else if (meta.colorTransfer == AVCOL_TRC_SMPTE2084)
      m_hints.hdrType = StreamHdrType::HDR_TYPE_HDR10;
    else
      m_hints.hdrType = StreamHdrType::HDR_TYPE_NONE;

    if (m_hints.hdrType != container.hdrType)
    {
      if (meta.colorPrimaries == AVCOL_PRI_UNSPECIFIED)
        m_hints.colorPrimaries = AVCOL_PRI_UNSPECIFIED;
      if (meta.colorSpace == AVCOL_SPC_UNSPECIFIED)
        m_hints.colorSpace = AVCOL_SPC_UNSPECIFIED;
    }
  }

  if (m_hints.hdrType == StreamHdrType::HDR_TYPE_NONE)
  {
    const bool sdrHd = m_hints.width > 1024 || m_hints.height >= 600;
    if (m_hints.colorPrimaries == AVCOL_PRI_UNSPECIFIED)
      m_hints.colorPrimaries = sdrHd ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
    if (m_hints.colorSpace == AVCOL_SPC_UNSPECIFIED)
      m_hints.colorSpace = sdrHd ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    if (m_hints.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED)
      m_hints.colorTransferCharacteristic = sdrHd ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M;
    if (m_hints.colorRange == AVCOL_RANGE_UNSPECIFIED)
      m_hints.colorRange = AVCOL_RANGE_MPEG;
  }
  else if (m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS ||
           m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
           m_hints.hdrType == StreamHdrType::HDR_TYPE_HLG)
  {
    if (m_hints.colorPrimaries == AVCOL_PRI_UNSPECIFIED)
      m_hints.colorPrimaries = AVCOL_PRI_BT2020;
    if (m_hints.colorSpace == AVCOL_SPC_UNSPECIFIED)
      m_hints.colorSpace = AVCOL_SPC_BT2020_NCL;
    if (m_hints.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED ||
        (m_hints.hdrType == StreamHdrType::HDR_TYPE_HLG &&
         m_hints.colorTransferCharacteristic == AVCOL_TRC_BT2020_10))
    {
      if (m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 &&
          m_hints.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED)
        m_hints.transferInferred = true;
      m_hints.colorTransferCharacteristic =
          m_hints.hdrType == StreamHdrType::HDR_TYPE_HLG ? AVCOL_TRC_ARIB_STD_B67
                                                         : AVCOL_TRC_SMPTE2084;
    }
    if (m_hints.colorRange == AVCOL_RANGE_UNSPECIFIED)
      m_hints.colorRange = AVCOL_RANGE_MPEG;
  }

  m_hints.masteringMetadata = container.masteringMetadata;
  m_hints.contentLightMetadata = container.contentLightMetadata;
  if (meta.hasHdrStatic)
  {
    HDRMetadataUtils::MergeAvMasteringMetadata(m_hints.masteringMetadata, meta.mdcv, true);
    HDRMetadataUtils::MergeAvContentLightMetadata(m_hints.contentLightMetadata, meta.cll, true);
  }
}

void CDVDVideoCodecAmlogic::PublishAvs2Hints()
{
  auto& cache = CServiceBroker::GetDataCacheCore();
  cache.SetVideoBitDepth(m_hints.bitdepth);
  cache.SetVideoHdrType(m_hints.hdrType);
  cache.SetVideoSourceHdrType(m_hints.hdrType);
  cache.SetVideoColorPrimaries(m_hints.colorPrimaries);
  cache.SetVideoColorSpace(m_hints.colorSpace);
  cache.SetVideoColorRange(m_hints.colorRange);
  cache.SetVideoColorTransferCharacteristic(m_hints.colorTransferCharacteristic);
  m_aspect_ratio = static_cast<float>(m_hints.aspect);
  m_processInfo.SetVideoDAR(m_aspect_ratio);
  m_processInfo.SetVideoDimensions(m_hints.width, m_hints.height);
  m_videobuffer.iWidth = m_hints.width;
  m_videobuffer.iHeight = m_hints.height;
  m_videobuffer.color_range = m_hints.colorRange == AVCOL_RANGE_JPEG;
  m_videobuffer.colorBits = m_hints.bitdepth;
  m_videobuffer.hdrType = m_hints.hdrType;
  m_videobuffer.color_space = m_hints.colorSpace;
  m_videobuffer.color_primaries = m_hints.colorPrimaries;
  m_videobuffer.m_originalColorPrimaries = m_hints.colorPrimaries;
  m_videobuffer.color_transfer = m_hints.colorTransferCharacteristic;
  m_videobuffer.hasDisplayMetadata = static_cast<bool>(m_hints.masteringMetadata);
  if (m_videobuffer.hasDisplayMetadata)
    m_videobuffer.displayMetadata = *m_hints.masteringMetadata;
  m_videobuffer.hasLightMetadata = static_cast<bool>(m_hints.contentLightMetadata);
  if (m_videobuffer.hasLightMetadata)
    m_videobuffer.lightMetadata = *m_hints.contentLightMetadata;
}

bool CDVDVideoCodecAmlogic::IsAvs2LeadingPicture(const AVS2::Unit& unit, double pts)
{
  if (unit.code == 0xb3)
  {
    // A non-output background I can supply references before the first visible I.
    if (m_avs2KeyOrder && !m_avs2KeyOrder->output)
    {
      m_avs2KeyOrder = AVS2::PictureOrder(unit, m_avs2Sequence->meta);
      m_avs2KeyPts = pts;
      m_avs2LeadGuardPictures = m_avs2KeyOrder ? m_avs2KeyOrder->delay : 0;
    }
    else
      m_avs2LeadGuardPictures = 0;
    return false;
  }

  if (!m_avs2LeadGuardPictures)
    return false;
  --m_avs2LeadGuardPictures;
  const auto order = AVS2::PictureOrder(unit, m_avs2Sequence->meta);
  if (order && m_avs2KeyOrder)
  {
    const int distance = (order->doi - m_avs2KeyOrder->doi + 256) % 256;
    if (distance >= m_avs2KeyOrder->delay)
      m_avs2LeadGuardPictures = 0;
    return distance + order->delay < m_avs2KeyOrder->delay;
  }

  // DTS is decode order. Without a comparable PTS, let the hardware decode.
  if (pts == DVD_NOPTS_VALUE || m_avs2KeyPts == DVD_NOPTS_VALUE)
    return false;
  const double frameTime = m_hints.fpsrate > 0 && m_hints.fpsscale > 0
                               ? DVD_SEC_TO_TIME(m_hints.fpsscale) / m_hints.fpsrate
                               : DVD_TIME_BASE / 25.0;
  const double delta = pts - m_avs2KeyPts;
  if (std::abs(delta) > MAX_AVS2_LEADING_PICTURES * frameTime)
  {
    m_avs2LeadGuardPictures = 0;
    return false;
  }
  return delta < 0.0;
}

bool CDVDVideoCodecAmlogic::PrepareAvs2Packet(const DemuxPacket& packet, double pts)
{
  m_avs2Combined.clear();
  m_avs2PacketOffset = 0;
  const uint8_t* seqInPacket = nullptr;
  const uint8_t* copyFrom = packet.pData;
  const uint8_t* end = packet.pData + packet.iSize;
  bool dropContinuation = m_avs2DropSlices;
  bool headersOnly = true;
  bool hasHeader = false;
  bool foundKey = false;
  bool edited = false;
  bool oversized = false;
  AVS2::ForEachUnit(packet.pData, packet.iSize, [&](const AVS2::Unit& unit) {
    if (oversized)
      return;
    if (dropContinuation)
    {
      // Bytes before the first start code still belong to the discarded picture.
      copyFrom = unit.data;
      m_avs2PacketOffset = static_cast<size_t>(copyFrom - packet.pData);
      dropContinuation = false;
    }
    const bool header = RememberAvs2Header(unit);
    hasHeader |= header;
    headersOnly &= header || unit.code == 0xb2;
    if (unit.code == 0xb0)
    {
      seqInPacket = header ? unit.data : nullptr;
      m_avs2LeadGuardPictures = 0;
      m_avs2DropSlices = false;
      if (!header)
      {
        foundKey = false;
        edited = false;
      }
      return;
    }

    if ((unit.code == 0xb3 || unit.code == 0xb6) && !AVS2::IsPicture(unit))
      seqInPacket = nullptr;
    if (AVS2::IsPicture(unit))
    {
      m_avs2DropSlices = false;
      if (!m_has_keyframe && !foundKey)
      {
        if (unit.code == 0xb3 && !m_avs2Sequence->headers.empty())
        {
          const auto order = AVS2::PictureOrder(unit, m_avs2Sequence->meta);
          if (order)
          {
            foundKey = true;
            copyFrom = seqInPacket ? seqInPacket : unit.data;
            m_avs2PacketOffset = static_cast<size_t>(copyFrom - packet.pData);
            if (!seqInPacket)
            {
              // Snapshot this sequence before looking at any later unit in the packet.
              for (const auto& part : m_avs2Sequence->headers)
                m_avs2Combined.insert(m_avs2Combined.end(), part.begin(), part.end());
              edited = true;
            }
            m_avs2KeyOrder = order;
            m_avs2KeyPts = pts;
            m_avs2LeadGuardPictures = order->output ? order->delay : 0;
          }
        }
      }
      else
        m_avs2DropSlices = IsAvs2LeadingPicture(unit, pts);
      seqInPacket = nullptr;
    }

    if (m_avs2DropSlices && !header)
    {
      // Exclude exactly this picture and its slices, even in a multi-picture packet.
      if (static_cast<size_t>(unit.data - copyFrom) > MAX_AVS2_PACKET - m_avs2Combined.size())
      {
        oversized = true;
        return;
      }
      m_avs2Combined.insert(m_avs2Combined.end(), copyFrom, unit.data);
      copyFrom = unit.data + unit.size;
      edited = true;
    }
  });

  if (oversized)
  {
    ResetAvs2Access();
    return false;
  }
  if (!m_has_keyframe && !foundKey)
    return false;
  // An access-unit continuation following a skipped PB picture may have no start code.
  if (m_avs2DropSlices && !edited && !hasHeader)
    return false;

  if (m_has_keyframe && hasHeader && headersOnly)
  {
    if (seqInPacket)
      m_avs2PendingPrefix.clear();
    const uint8_t* begin = seqInPacket ? seqInPacket : packet.pData;
    const size_t count = end - begin;
    if (count <= 16 * AVS2::MAX_HEADER_BYTES - m_avs2PendingPrefix.size())
      m_avs2PendingPrefix.insert(m_avs2PendingPrefix.end(), begin, end);
    else
    {
      ResetAvs2Access();
    }
    return false;
  }

  if (edited || !m_avs2PendingPrefix.empty())
  {
    const size_t tail = end - copyFrom;
    if (tail > MAX_AVS2_PACKET - m_avs2Combined.size() ||
        tail + m_avs2Combined.size() > MAX_AVS2_PACKET - m_avs2PendingPrefix.size())
    {
      ResetAvs2Access();
      return false;
    }
    m_avs2Combined.insert(m_avs2Combined.end(), copyFrom, end);
    if (m_avs2Combined.empty())
      return false;
    m_avs2Combined.insert(m_avs2Combined.begin(), m_avs2PendingPrefix.begin(),
                          m_avs2PendingPrefix.end());
    m_avs2PendingPrefix.clear();
  }

  return true;
}

CDVDVideoCodecAmlogic::CavsParser::CavsParser()
  : parser(av_parser_init(AV_CODEC_ID_CAVS)), codec(avcodec_alloc_context3(nullptr))
{
  if (codec)
  {
    codec->codec_type = AVMEDIA_TYPE_VIDEO;
    codec->codec_id = AV_CODEC_ID_CAVS;
  }
}

CDVDVideoCodecAmlogic::CavsParser::~CavsParser()
{
  if (parser)
    av_parser_close(parser);
  avcodec_free_context(&codec);
}

void CDVDVideoCodecAmlogic::ResetCavsAccess()
{
  m_has_keyframe = false;
  m_cavsNeedSecondRef = false;
  m_cavsSequencePrefix = false;
  m_cavsFallback = false;
  m_cavsAtEof = false;
  m_cavsEosSent = false;
  m_cavsBufferedBytes = 0;
  m_cavsParser.reset();
  m_cavsPendingUnits.clear();
}

void CDVDVideoCodecAmlogic::RestoreCavsSequence()
{
  m_cavsSequence = m_cavsReplaySequence ? m_cavsReplaySequence : std::make_shared<CavsSequence>();
  ApplyCavsHints();
  ResetCavsAccess();
}

bool CDVDVideoCodecAmlogic::RememberCavsHeader(const CAVS::Unit& unit)
{
  if (unit.code == 0xb0)
  {
    m_cavsSequence = std::make_shared<CavsSequence>();
    m_cavsSequencePrefix = true;
    if (unit.size > CAVS::MAX_HEADER_BYTES)
      return false;
    m_cavsSequence->headers.emplace_back(unit.data, unit.data + unit.size);
    return CAVS::ParseUnit(unit, m_cavsSequence->meta);
  }

  if (unit.code == 0xb2)
    return false;
  if (unit.code != 0xb5 || !m_cavsSequencePrefix)
  {
    m_cavsSequencePrefix = false;
    return false;
  }
  if (unit.size < 5 || unit.size > CAVS::MAX_HEADER_BYTES)
    return false;

  const int id = unit.data[4] >> 4;
  if (id == 0 || id == 7)
    return false;
  auto meta = m_cavsSequence->meta;
  if (id == 2 && !CAVS::ParseUnit(unit, meta))
    return false;
  if (m_cavsSequence == m_cavsReplaySequence)
    m_cavsSequence = std::make_shared<CavsSequence>(*m_cavsSequence);
  m_cavsSequence->meta = meta;
  auto& headers = m_cavsSequence->headers;
  if (!headers.empty())
  {
    const auto previous = std::find_if(
        std::next(headers.begin()), headers.end(),
        [id](const auto& part) { return part.size() > 4 && (part[4] >> 4) == id; });
    if (previous != headers.end())
      headers.erase(previous);
    headers.emplace_back(unit.data, unit.data + unit.size);
  }
  return true;
}

bool CDVDVideoCodecAmlogic::SupportsCavsHints() const
{
  const auto& seq = m_cavsSequence->meta;
  if (seq.hasSeq)
    return !seq.legacyDraft && m_cavsCaps.SupportsAny(seq.profile) && seq.chromaFormat == 1 &&
           seq.bitDepth == 8 && seq.width <= 1920 && seq.height <= 1088;
  if (!m_cavsSequence->headers.empty())
    return false;

  // Without a sequence header, defer admission until the first I-picture.
  return m_cavsCaps.SupportsAny(m_hints.profile) && m_hints.bitdepth <= 8 &&
         m_hints.width <= 1920 && m_hints.height <= 1088;
}

void CDVDVideoCodecAmlogic::ApplyCavsHints()
{
  if (!m_cavsSequence)
    return;
  const auto& meta = m_cavsSequence->meta;
  if (meta.hasSeq)
  {
    m_hints.width = meta.width;
    m_hints.height = meta.height;
    m_hints.profile = meta.profile;
    m_hints.level = meta.level;
    m_hints.bitdepth = meta.bitDepth;
    const double dar = CAVS::DisplayAspect(meta, meta.width, meta.height);
    m_hints.aspect = dar > 0.0 && !m_hints.forced_aspect ? dar : m_cavsContainerAspect;
    const auto [seqNum, seqDen] = CAVS::FrameRate(meta.frameRateCode);
    const bool interlacedPicture = meta.fieldOrder != AV_FIELD_PROGRESSIVE &&
                                   meta.fieldOrder != AV_FIELD_UNKNOWN;
    const bool sameSequence = !m_cavsReplaySequence ||
                              CAVS::SameSequenceConfig(meta, m_cavsReplaySequence->meta);
    m_hints.interlaced = !meta.progressiveSequence &&
                         (interlacedPicture || (sameSequence && m_cavsContainerInterlaced));
    m_hints.fpsrate = m_cavsContainerFpsRate;
    m_hints.fpsscale = m_cavsContainerFpsScale;
    m_hints.fpsrate_doubled = m_cavsContainerFieldRate;
    if (seqNum > 0)
    {
      m_hints.fpsrate = m_hints.interlaced ? seqNum * 2 : seqNum;
      m_hints.fpsscale = seqDen;
      m_hints.fpsrate_doubled = m_hints.interlaced;
    }
  }

  const Avs2ContainerMetadata emptyContainer{};
  const auto& container =
      m_hints.avs2ContainerMetadata ? *m_hints.avs2ContainerMetadata : emptyContainer;
  const bool sdrHd = m_hints.width > 1024 || m_hints.height >= 600;
  m_hints.colorRange =
      container.colorRange != AVCOL_RANGE_UNSPECIFIED
          ? container.colorRange
          : (meta.hasSde && meta.colorRange != AVCOL_RANGE_UNSPECIFIED ? meta.colorRange
                                                                       : AVCOL_RANGE_MPEG);
  m_hints.colorPrimaries =
      container.colorPrimaries != AVCOL_PRI_UNSPECIFIED
          ? container.colorPrimaries
          : (meta.hasSde && meta.hasColorDescription &&
                     meta.colorPrimaries != AVCOL_PRI_UNSPECIFIED
                 ? meta.colorPrimaries
                 : (sdrHd ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M));
  m_hints.colorSpace =
      container.colorSpace != AVCOL_SPC_UNSPECIFIED
          ? container.colorSpace
          : (meta.hasSde && meta.hasColorDescription && meta.colorSpace != AVCOL_SPC_UNSPECIFIED
                 ? meta.colorSpace
                 : (sdrHd ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M));
  m_hints.colorTransferCharacteristic =
      container.colorTransferCharacteristic != AVCOL_TRC_UNSPECIFIED
          ? container.colorTransferCharacteristic
          : (meta.hasSde && meta.hasColorDescription &&
                     meta.colorTransfer != AVCOL_TRC_UNSPECIFIED
                 ? meta.colorTransfer
                 : (sdrHd ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M));
}

void CDVDVideoCodecAmlogic::PublishCavsHints()
{
  auto& cache = CServiceBroker::GetDataCacheCore();
  cache.SetVideoBitDepth(m_hints.bitdepth);
  cache.SetVideoColorPrimaries(m_hints.colorPrimaries);
  cache.SetVideoColorSpace(m_hints.colorSpace);
  cache.SetVideoColorRange(m_hints.colorRange);
  cache.SetVideoColorTransferCharacteristic(m_hints.colorTransferCharacteristic);
  m_aspect_ratio = static_cast<float>(m_hints.aspect);
  m_processInfo.SetVideoDAR(m_aspect_ratio);
  m_processInfo.SetVideoDimensions(m_hints.width, m_hints.height);
  m_processInfo.SetVideoInterlaced(m_hints.interlaced);
  if (m_hints.fpsrate > 0 && m_hints.fpsscale > 0)
  {
    const double fps = static_cast<double>(m_hints.fpsrate) / m_hints.fpsscale;
    m_processInfo.SetVideoFps(static_cast<float>(fps));
    m_Codec->SetVideoRate(std::lround(96000.0 / fps));
  }
  m_videobuffer.iWidth = m_hints.width;
  m_videobuffer.iHeight = m_hints.height;
  m_videobuffer.color_range = m_hints.colorRange == AVCOL_RANGE_JPEG;
  m_videobuffer.colorBits = m_hints.bitdepth;
  m_videobuffer.color_space = m_hints.colorSpace;
  m_videobuffer.color_primaries = m_hints.colorPrimaries;
  m_videobuffer.m_originalColorPrimaries = m_hints.colorPrimaries;
  m_videobuffer.color_transfer = m_hints.colorTransferCharacteristic;
}

void CDVDVideoCodecAmlogic::QueueCavsAccessUnits(const uint8_t* data,
                                                int size,
                                                double pts,
                                                double dts)
{
  if (!m_cavsParser)
    m_cavsParser = std::make_unique<CavsParser>();

  auto& state = *m_cavsParser;
  auto* parser = state.parser;
  const bool flush = size == 0;
  if (!parser || !state.codec)
  {
    m_cavsFallback = true;
    if (!flush)
      m_cavsPendingUnits.push_back({{{data, data + size}, pts, dts}});
    return;
  }

  if (!flush && state.timestamps.size() < 256)
    state.timestamps.push_back(
        {state.offset, state.offset + size, pts, dts, (m_codecControlFlags & DVD_CODEC_CTRL_DROP) != 0});

  do
  {
    uint8_t* frame = nullptr;
    int frameSize = 0;
    const int consumed = av_parser_parse2(parser, state.codec, &frame, &frameSize, data,
                                         size, AV_NOPTS_VALUE, AV_NOPTS_VALUE, state.offset);
    state.offset += consumed;
    if (frameSize > 0 && static_cast<size_t>(frameSize) <= MAX_AVS2_PACKET)
    {
      const auto picture = CAVS::FindPicture(frame, frameSize);
      bool keyFrame = false;
      bool drop = false;
      double framePts = DVD_NOPTS_VALUE;
      double frameDts = DVD_NOPTS_VALUE;
      if (picture < static_cast<size_t>(frameSize))
      {
        const int64_t pictureEnd = parser->frame_offset + static_cast<int64_t>(picture) + 4;
        keyFrame = frame[picture + 3] == 0xb3;
        // A timestamp can arrive with the picture start after an untimed prefix.
        // Consume it once even if the input packet holds several pictures.
        while (!state.timestamps.empty() && state.timestamps.front().start < pictureEnd)
        {
          const auto& timestamp = state.timestamps.front();
          if (timestamp.end > parser->frame_offset)
          {
            drop = timestamp.drop;
            if (framePts == DVD_NOPTS_VALUE && std::abs(timestamp.pts) < MAX_VALID_TIMESTAMP)
              framePts = timestamp.pts;
            if (frameDts == DVD_NOPTS_VALUE && std::abs(timestamp.dts) < MAX_VALID_TIMESTAMP)
              frameDts = timestamp.dts;
          }
          state.timestamps.pop_front();
        }
      }
      m_cavsPendingUnits.push_back({{{frame, frame + frameSize}, framePts, frameDts, keyFrame, drop}});
    }
    m_cavsBufferedBytes = frameSize > 0 ? 0 : m_cavsBufferedBytes + consumed;
    if (m_cavsBufferedBytes > MAX_AVS2_PACKET ||
        static_cast<size_t>(frameSize) > MAX_AVS2_PACKET)
    {
      RestoreCavsSequence();
      return;
    }
    if ((!consumed && !frameSize) || flush)
      return;
    data += consumed;
    size -= consumed;
  } while (size > 0);
}

bool CDVDVideoCodecAmlogic::PrepareCavsAccessUnit(CavsAccessUnit& unit)
{
  auto& data = unit.packet.data;
  std::optional<CAVS::Unit> picture;
  bool inBandSequence = false;
  bool videoEdit = false;
  CAVS::ForEachUnit(data.data(), data.size(),
                    [&](const CAVS::Unit& part)
                    {
                      if (part.code == 0xb1)
                        unit.sequenceEnd = true;
                      if (picture)
                        return;
                      if (CAVS::IsPicture(part))
                      {
                        picture = part;
                        m_cavsSequencePrefix = false;
                        return;
                      }
                      inBandSequence |= part.code == 0xb0;
                      videoEdit |= part.code == 0xb7;
                      RememberCavsHeader(part);
                    });

  if (videoEdit || (unit.sequenceEnd && !picture))
    m_has_keyframe = false;
  if (!picture)
    return false;

  const auto pic = CAVS::ParsePicture(*picture, m_cavsSequence->meta);
  if (pic)
  {
    if (m_cavsSequence == m_cavsReplaySequence)
    {
      auto updated = m_cavsSequence->meta;
      if (CAVS::ObservePicture(updated, *pic))
      {
        m_cavsSequence = std::make_shared<CavsSequence>(*m_cavsSequence);
        m_cavsSequence->meta = updated;
      }
    }
    else
      CAVS::ObservePicture(m_cavsSequence->meta, *pic);
  }
  if (!SupportsCavsHints() || (inBandSequence && !m_cavsSequence->meta.hasSeq))
  {
    m_has_keyframe = false;
    if (picture->code == 0xb3)
      m_cavsFallback = true;
    return false;
  }
  if (!pic)
    return false;

  const auto& seq = m_cavsSequence->meta;
  if (m_opened && m_cavsReplaySequence != m_cavsSequence)
  {
    const bool activeSupports = m_cavsMultiActive ? m_cavsCaps.SupportsMulti(seq.profile)
                                                 : m_cavsCaps.SupportsSingle(seq.profile);
    unit.reopenDecoder = !activeSupports || seq.profile != m_hints.profile ||
                         seq.width != m_hints.width || seq.height != m_hints.height ||
                         (m_cavsReplaySequence &&
                          seq.lowDelay != m_cavsReplaySequence->meta.lowDelay);
  }

  if (!m_has_keyframe || unit.reopenDecoder)
  {
    if (pic->codingType != 0)
      return false;
    if (!inBandSequence)
    {
      size_t prefixSize = 0;
      for (const auto& header : m_cavsSequence->headers)
        prefixSize += header.size();
      if (prefixSize > MAX_AVS2_PACKET - data.size())
        return false;

      std::vector<uint8_t> withHeaders;
      withHeaders.reserve(prefixSize + data.size());
      for (const auto& header : m_cavsSequence->headers)
        withHeaders.insert(withHeaders.end(), header.begin(), header.end());
      withHeaders.insert(withHeaders.end(), data.begin(), data.end());
      data = std::move(withHeaders);
    }
    m_cavsNeedSecondRef = !seq.lowDelay;
  }

  // B pictures need two references after opening, a seek or a sequence change.
  if (pic->codingType == 2 && (seq.lowDelay || m_cavsNeedSecondRef))
    return false;
  unit.codingType = pic->codingType;
  unit.prepared = true;
  return true;
}

bool CDVDVideoCodecAmlogic::SubmitCavsAccessUnits()
{
  while (!m_cavsPendingUnits.empty() && !m_cavsFallback)
  {
    auto& unit = m_cavsPendingUnits.front();
    if (!unit.prepared && !PrepareCavsAccessUnit(unit))
    {
      if (!m_cavsFallback)
        m_cavsPendingUnits.pop_front();
      continue;
    }

    if (unit.reopenDecoder && m_opened)
    {
      if (m_videoBufferPool)
        m_videoBufferPool->ReleaseAllBuffers();
      m_videoBufferPool.reset();
      m_Codec->CloseDecoder(true);
      m_opened = false;
      unit.reopenDecoder = false;
      m_has_keyframe = false;
    }

    const bool updateHints = m_cavsSequence != m_cavsReplaySequence || !m_opened;
    if (updateHints)
      ApplyCavsHints();
    if (!m_opened)
    {
      m_cavsMultiActive = m_cavsCaps.SupportsMulti(m_hints.profile);
      if (!m_Codec->OpenDecoder(false, m_cavsMultiActive))
      {
        logM(LOGERROR, "Failed to open Amlogic AVS decoder");
        m_cavsFallback = true;
        continue;
      }
      m_videoBufferPool = std::make_shared<CAMLVideoBufferPool>();
      m_opened = true;
      if (aml_dv_mode() == DV_MODE_ON)
        aml_dv_set_osd_max(aml_dv_osd_max_nits());
    }

    auto& packet = unit.packet;
    bool needsReset = false;
    if (!m_Codec->AddData(packet.data.data(), packet.data.size(), Avs2Timestamp(packet.dts),
                          Avs2Timestamp(packet.pts), nullptr, 0, &needsReset))
    {
      if (!needsReset)
        return false;
      // A stream write can have consumed a prefix before returning EAGAIN.
      // Reset the port before the next random-access picture.
      if (!m_Codec->Reset())
      {
        m_cavsFallback = true;
        break;
      }
      m_has_keyframe = false;
      m_cavsPendingUnits.pop_front();
      continue;
    }

    if (m_has_keyframe && unit.codingType != 2)
      m_cavsNeedSecondRef = false;
    m_has_keyframe = !unit.sequenceEnd;
    m_cavsReplaySequence = m_cavsSequence;
    if (updateHints)
      PublishCavsHints();
    m_cavsPendingUnits.pop_front();
  }
  return true;
}

CDVDVideoCodec::SoftwareFallback CDVDVideoCodecAmlogic::TakeSoftwareFallback(CDVDStreamInfo& hints)
{
  if (!m_cavsAtEof && m_cavsParser)
    QueueCavsAccessUnits(nullptr, 0, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE);

  ApplyCavsHints();
  hints = m_hints;
  if (m_cavsSequence && !m_cavsSequence->headers.empty())
  {
    std::vector<uint8_t> headers;
    for (const auto& header : m_cavsSequence->headers)
      headers.insert(headers.end(), header.begin(), header.end());
    hints.extradata = FFmpegExtraData(headers.data(), headers.size());
  }

  SoftwareFallback fallback;
  fallback.eof = m_cavsAtEof;
  for (auto& unit : m_cavsPendingUnits)
    fallback.packets.emplace_back(std::move(unit.packet));
  return fallback;
}

bool CDVDVideoCodecAmlogic::AddData(const DemuxPacket &packet)
{
  uint8_t *pData(packet.pData);
  uint32_t iSize(packet.iSize);
  bool set_osd_max = false;

  DrainMetadataToClock();

  double effectiveDts = packet.dts;
  double effectivePts = packet.pts;
  const bool avs2 = m_hints.codec == AV_CODEC_ID_AVS2;
  const bool cavs = m_hints.codec == AV_CODEC_ID_CAVS;
  if (avs2)
  {
    if (!pData || packet.iSize <= 0)
      return true;
    if (iSize > MAX_AVS2_PACKET)
    {
      ResetAvs2Access();
      return true;
    }
    effectivePts = Avs2Timestamp(effectivePts);
    effectiveDts = Avs2Timestamp(effectiveDts);
    if (m_last_added && !PrepareAvs2Packet(packet, effectivePts))
      return true;
    if (!m_avs2Combined.empty())
    {
      pData = m_avs2Combined.data();
      iSize = static_cast<uint32_t>(m_avs2Combined.size());
    }
    else
    {
      pData += m_avs2PacketOffset;
      iSize -= static_cast<uint32_t>(m_avs2PacketOffset);
    }
  }
  else if (cavs)
  {
    // Apply backpressure before taking ownership of another demux packet.
    // Once queued, an access unit stays available for retries and fallback.
    if (!SubmitCavsAccessUnits() || m_cavsFallback)
      return false;
    if (!pData || packet.iSize <= 0)
      return true;
    if (iSize > MAX_AVS2_PACKET)
    {
      Reset();
      return true;
    }
    QueueCavsAccessUnits(pData, packet.iSize, packet.pts, packet.dts);
    ApplyDynamicDoViSettings();
    SubmitCavsAccessUnits();
    return true;
  }

  if (pData)
  {
    if (m_dualLayer && m_streamMeta.structure != "dt-dl")
    {
      m_streamMeta.structure = packet.isDualStream ? "dt-dl" : "st-dl";
      m_pendingMeta.structure = m_streamMeta.structure;
    }

    if (!packet.isDualStream)
    {
      if (m_hints.codec == AV_CODEC_ID_HEVC && m_hints.hdrType != StreamHdrType::HDR_TYPE_NONE)
      {
        AMLLatchHevcDoviRpu(pData, iSize, m_nalLengthSize, m_pendingMeta);
        AMLLatchHevcSei(pData, iSize, m_nalLengthSize, m_pendingMeta);
      }
      else if (m_hints.codec == AV_CODEC_ID_AV1)
      {
        AMLLatchAv1Metadata(pData, iSize, m_pendingMeta);
      }
    }

    ApplyDynamicDoViSettings();

    if (m_bitstream)
    {
      if (!m_last_added) // Try again
      {
        pData = m_last_pData;
        iSize = m_last_iSize;
      }
      else
      {
        if (packet.isDualStream)
        {
          if (!DualLayerConvert(pData, iSize, packet))
          {
            m_pendingMeta = m_streamMeta;
            return true;
          }
        }
        else
        {
          if (!SingleLayerConvert(pData, iSize, packet))
          {
            m_pendingMeta = m_streamMeta;
            return true;
          }
        }
        m_last_pData = pData = m_bitstream->GetConvertBuffer();
        m_last_iSize = iSize = m_bitstream->GetConvertSize();
      }

      if (packet.isDualStream)
      {
        if (m_dlLastPts != DVD_NOPTS_VALUE)
          effectivePts = m_dlLastPts;
        if (m_dlLastDts != DVD_NOPTS_VALUE)
          effectiveDts = m_dlLastDts;
      }
    }
    else if (!m_has_keyframe && m_bitparser)
    {
      if (!m_bitparser->CanStartDecode(pData, iSize))
      {
        LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000, "CDVDVideoCodecAmlogic::{}: waiting for keyframe (bitparser)", __FUNCTION__);
        m_pendingMeta = m_streamMeta;
        return true;
      }
      else
        m_has_keyframe = true;
    }
    FrameRateTracking( pData, iSize, effectiveDts, effectivePts);

    if (!m_hdr10PlusUpgraded &&
        (m_hints.codec == AV_CODEC_ID_VP9 || m_hints.codec == AV_CODEC_ID_AV1) &&
        (m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
         m_hints.hdrType == StreamHdrType::HDR_TYPE_NONE))
    {
      if (PacketHasHdr10PlusSideData(packet) ||
          (m_hints.codec == AV_CODEC_ID_AV1 && Av1PacketHasHdr10PlusT35(pData, iSize)))
      {
        m_hdr10PlusUpgraded = true;
        m_hints.hdrType = StreamHdrType::HDR_TYPE_HDR10PLUS;
        CServiceBroker::GetDataCacheCore().SetVideoSourceHdrType(StreamHdrType::HDR_TYPE_HDR10PLUS);
        logM(LOGINFO,
             "CDVDVideoCodecAmlogic::AddData - {} HDR10+ dynamic metadata detected {} decoder "
             "open; stream reclassified to HDR10+",
             m_hints.codec == AV_CODEC_ID_VP9 ? "VP9" : "AV1", m_opened ? "after" : "before");
      }
    }

    if (m_Codec)
      m_Codec->SetDoviSourceMetadata(m_bitstream ? m_bitstream->GetDoviSourceMaxPq() : 0,
                                    m_bitstream ? m_bitstream->GetDoviSourceProfile() : 0);

    if (!m_opened)
    {
      // vavs2 consumes the static HDR configuration when the decoder is opened.
      if (avs2 && m_avs2HintsDirty)
        ApplyAvs2Hints();
      if (!avs2 && effectivePts == DVD_NOPTS_VALUE)
        m_hints.ptsinvalid = true;

      logComponentM(LOGDEBUG, LOGVIDEO, "Open decoder: fps:{:d}/{:d}", m_hints.fpsrate, m_hints.fpsscale);
      if (!m_Codec || !m_Codec->OpenDecoder(false))
      {
        logM(LOGERROR, "Failed to open Amlogic Codec");
        if (avs2)
        {
          // Consume this failed access unit and try again at the next I picture.
          RestoreAvs2Sequence();
          m_pendingMeta = m_streamMeta;
          return true;
        }
      }

      m_videoBufferPool = std::make_shared<CAMLVideoBufferPool>();

      m_opened = true;
      set_osd_max = true;
    }
  }

  AMLFrameMetadata sideDataMeta;
  uint8_t t35[6 + AV_HDR_PLUS_MAX_PAYLOAD_SIZE] = {0xb5, 0x00, 0x3c, 0x00, 0x01, 0x04};
  const uint8_t* hdr10plus = nullptr;
  size_t hdr10plusSize = 0;

  if (packet.pSideData && packet.iSideDataElems > 0)
  {
    const AVPacketSideData* rawSideData = av_packet_side_data_get(static_cast<AVPacketSideData*>(packet.pSideData),
                                                                  packet.iSideDataElems,
                                                                  AV_PKT_DATA_DYNAMIC_HDR10_PLUS_RAW);
    if (rawSideData && AMLIsHdr10PlusT35(rawSideData->data, rawSideData->size))
    {
      hdr10plus = rawSideData->data;
      hdr10plusSize = rawSideData->size;
    }
    else
    {
      const AVPacketSideData* sideData = av_packet_side_data_get(static_cast<AVPacketSideData*>(packet.pSideData),
                                                                 packet.iSideDataElems,
                                                                 AV_PKT_DATA_DYNAMIC_HDR10_PLUS);
      if (sideData && sideData->size >= sizeof(AVDynamicHDRPlus))
      {
        uint8_t* payload = t35 + 6;
        size_t payloadSize = sizeof(t35) - 6;
        if (av_dynamic_hdr_plus_to_t35(reinterpret_cast<const AVDynamicHDRPlus*>(sideData->data), &payload, &payloadSize) >= 0)
        {
          hdr10plus = t35;
          hdr10plusSize = payloadSize + 6;
        }
      }
    }
  }

  if (hdr10plus)
    AMLLatchHdr10PlusT35(hdr10plus, hdr10plusSize, sideDataMeta);
  bool needsReset = false;
  m_last_added = m_Codec->AddData(pData, iSize, effectiveDts,
                                m_hints.ptsinvalid ? DVD_NOPTS_VALUE : effectivePts,
                                m_stripHdr10Plus ? nullptr : hdr10plus,
                                m_stripHdr10Plus ? 0 : hdr10plusSize,
                                avs2 ? &needsReset : nullptr);
  if (needsReset)
  {
    Reset();
    return true;
  }
  if (avs2 && m_last_added)
  {
    m_avs2ReplaySequence = m_avs2Sequence;
    m_has_keyframe = true;
    if (m_avs2HintsDirty)
    {
      ApplyAvs2Hints();
      PublishAvs2Hints();
      m_pendingMeta.hdrMdcv = m_hints.masteringMetadata
                                  ? AMLSerializeMastering(*m_hints.masteringMetadata) : std::string{};
      m_pendingMeta.hdrCll = m_hints.contentLightMetadata
                                 ? AMLSerializeContentLight(*m_hints.contentLightMetadata) : std::string{};
    }
    m_avs2HintsDirty = false;
    m_avs2Combined.clear();
  }

  if (m_bitstream && m_stripHdr10Plus &&
      (!m_pendingMeta.hdr10pSei.empty() || !sideDataMeta.hdr10pSei.empty()) &&
      std::find(m_streamMeta.flags.begin(), m_streamMeta.flags.end(), "hdr10plus-removed") ==
          m_streamMeta.flags.end())
  {
    m_streamMeta.flags.push_back("hdr10plus-removed");
    if (m_bitstream->ShouldRemoveDovi() && m_hints.dovi.dv_profile > 0)
      m_streamMeta.flags.push_back("rpu-removed");
    m_pendingMeta.flags = m_streamMeta.flags;
  }

  if (m_last_added && packet.pData)
  {
    if (avs2 || !m_pendingMeta.hdrMdcv.empty())
      m_streamMeta.hdrMdcv = m_pendingMeta.hdrMdcv;
    if (avs2 || !m_pendingMeta.hdrCll.empty())
      m_streamMeta.hdrCll = m_pendingMeta.hdrCll;
    SyncStreamHdrStaticMetadata(avs2);
    if (!sideDataMeta.hdr10pSei.empty())
      m_pendingMeta.hdr10pSei = sideDataMeta.hdr10pSei;
    if (!avs2)
      m_pendingMeta.Inherit(m_lastMeta);
    m_lastMeta = m_pendingMeta;
    if (m_hints.ptsinvalid || effectivePts == DVD_NOPTS_VALUE)
      CAMLFrameMetadataStore::GetInstance().Publish(m_metadataToken, m_pendingMeta);
    else
    {
      m_metadataSequencer.Commit(effectivePts, m_pendingMeta);
      m_lastCommitPts = effectivePts;
    }
    m_pendingMeta = m_streamMeta;
  }

  // Make change in luminance as late a possible to try and avoid starting change in luminance in menu.
  if (set_osd_max)
  {
    if (aml_dv_mode() == DV_MODE_ON) aml_dv_set_osd_max(aml_dv_osd_max_nits());
  }

  return m_last_added;
}

double CDVDVideoCodecAmlogic::RenderDisplayLatency()
{
  const auto winSystem = CServiceBroker::GetWinSystem();
  if (!winSystem)
    return 0.0;

  CGraphicContext& gfx = winSystem->GetGfxContext();
  float refresh = gfx.GetFPS();
  if (gfx.GetVideoResolution() == RES_WINDOW)
    refresh = 0;

  const double latencyTweak = static_cast<double>(
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->GetVideoLatencyTweak(
          refresh, static_cast<unsigned int>(gfx.GetResInfo().iScreenHeight)));
  const double videoDelay =
      static_cast<double>(m_processInfo.GetVideoSettings().m_AudioDelay) * 1000.0;
  const float displayLatency = gfx.GetDisplayLatency();

  return DVD_MSEC_TO_TIME(latencyTweak + static_cast<double>(displayLatency) - videoDelay -
                          static_cast<double>(winSystem->GetFrameLatencyAdjustment()));
}

void CDVDVideoCodecAmlogic::SyncStreamHdrStaticMetadata(bool sendToDvDriver)
{
  if (m_bitstream)
    return;

  HDRStaticMetadataInfo info{};
  AMLDecodeHdrStaticMetadata(m_streamMeta.hdrMdcv, m_streamMeta.hdrCll, info);
  const bool changed =
      info.has_mdcv_metadata != m_av1HdrStaticMetadataInfo.has_mdcv_metadata ||
      info.max_lum != m_av1HdrStaticMetadataInfo.max_lum ||
      info.min_lum != m_av1HdrStaticMetadataInfo.min_lum ||
      info.colour_primaries != m_av1HdrStaticMetadataInfo.colour_primaries ||
      info.has_cll_metadata != m_av1HdrStaticMetadataInfo.has_cll_metadata ||
      info.max_cll != m_av1HdrStaticMetadataInfo.max_cll ||
      info.max_fall != m_av1HdrStaticMetadataInfo.max_fall;
  if (changed)
  {
    m_av1HdrStaticMetadataInfo = info;
    CServiceBroker::GetDataCacheCore().SetVideoHDRStaticMetadataInfo(m_av1HdrStaticMetadataInfo);
    if (sendToDvDriver && (m_hints.codec == AV_CODEC_ID_AVS2 || info.has_mdcv_metadata || info.has_cll_metadata))
      aml_dv_send_hdr10_data();
  }
}

void CDVDVideoCodecAmlogic::DrainMetadataToClock()
{
  if (!m_hints.pClock || m_metadataSequencer.Empty())
    return;

  double target = m_hints.pClock->GetClock();
  if (!m_hints.pClock->IsPaused())
    target += RenderDisplayLatency();

  AMLFrameMetadata meta;
  if (m_metadataSequencer.Consume(target, meta))
  {
    CAMLFrameMetadataStore::GetInstance().Publish(m_metadataToken, meta);
    if (!m_metaLeadLogged)
    {
      m_metaLeadLogged = true;
      logM(LOGDEBUG, "frame metadata pts lead {:.3f}", (m_lastCommitPts - target) / DVD_TIME_BASE);
    }
  }
}

void CDVDVideoCodecAmlogic::Reset(void)
{
  // codec_reset reopens vavs2 with the shared hints. Restore the same accepted
  // configuration that will be replayed in front of the first post-seek I picture.
  if (m_hints.codec == AV_CODEC_ID_AVS2)
    RestoreAvs2Sequence();
  else if (m_hints.codec == AV_CODEC_ID_CAVS)
    RestoreCavsSequence();
  if (!m_Codec->Reset() && m_hints.codec == AV_CODEC_ID_CAVS)
    m_cavsFallback = true;

  m_last_added = true;
  m_last_pData = nullptr;
  m_last_iSize = 0;

  m_mpeg2_sequence_pts = 0;
  m_has_keyframe = false;
  if (!m_bitstream && m_hints.codec != AV_CODEC_ID_AVS2)
  {
    m_streamMeta.hdrMdcv = m_av1HintMdcv;
    m_streamMeta.hdrCll = m_av1HintCll;
    SyncStreamHdrStaticMetadata(false);
  }
  m_metadataSequencer.Reset();
  m_pendingMeta = m_streamMeta;
  m_lastMeta = m_streamMeta;
  if (m_metadataToken)
    CAMLFrameMetadataStore::GetInstance().Publish(m_metadataToken, m_streamMeta);
  ResetDualLayerState();
  if (m_bitstream && (m_hints.codec == AV_CODEC_ID_H264 || m_hints.codec == AV_CODEC_ID_HEVC))
    m_bitstream->ResetStartDecode();
}

void CDVDVideoCodecAmlogic::Abort()
{
  if (m_Codec)
    m_Codec->Abort();
}

CDVDVideoCodec::VCReturn CDVDVideoCodecAmlogic::GetPicture(VideoPicture* pVideoPicture)
{
  DrainMetadataToClock();

  if (!m_Codec)
    return VC_ERROR;

  const bool cavs = m_hints.codec == AV_CODEC_ID_CAVS;
  if (cavs && (!m_cavsPendingUnits.empty() || (m_cavsAtEof && !m_cavsEosSent)))
  {
    if (SubmitCavsAccessUnits() && m_cavsAtEof && !m_cavsFallback && !m_cavsEosSent)
    {
      m_Codec->SetEof();
      m_cavsEosSent = true;
    }
  }
  if (m_cavsFallback)
    return VC_SOFTWARE_FALLBACK;
  if (!m_opened)
    return (m_codecControlFlags & DVD_CODEC_CTRL_DRAIN) ? VC_EOF : VC_BUFFER;

  VCReturn retVal = m_Codec->GetPicture(m_videobuffer);
  if (retVal == VC_FATAL && cavs)
    return VC_SOFTWARE_FALLBACK;
  if (!m_cavsPendingUnits.empty() && (retVal == VC_BUFFER || retVal == VC_EOF))
    return VC_NONE;

  if (retVal == VC_PICTURE)
  {
    if (m_hints.codec != AV_CODEC_ID_AVS2)
    {
      m_videobuffer.hdrType = m_hints.hdrType;
      m_videobuffer.color_space = m_hints.colorSpace;
      m_videobuffer.color_primaries = m_hints.colorPrimaries;
      m_videobuffer.color_transfer = m_hints.colorTransferCharacteristic;
    }
    if (m_hints.codec == AV_CODEC_ID_CAVS && !m_hints.forced_aspect &&
        m_aspect_ratio <= 0.0f && m_hints.aspect > 0.0)
      m_aspect_ratio = static_cast<float>(m_hints.aspect);

    pVideoPicture->SetParams(m_videobuffer);

    pVideoPicture->videoBuffer = m_videoBufferPool->Get();
    static_cast<CAMLVideoBuffer*>(pVideoPicture->videoBuffer)
        ->Set(this, m_Codec, m_Codec->GetAmlDuration(), m_Codec->GetBufferIndex());
  }

  // check for mpeg2 aspect ratio changes
  if (m_mpeg2_sequence && pVideoPicture->pts >= m_mpeg2_sequence_pts)
    m_aspect_ratio = m_mpeg2_sequence->ratio;

  // check for h264 aspect ratio changes
  if (m_h264_sequence && pVideoPicture->pts >= m_h264_sequence_pts)
    m_aspect_ratio = m_h264_sequence->ratio;

  pVideoPicture->iDisplayWidth  = pVideoPicture->iWidth;
  pVideoPicture->iDisplayHeight = pVideoPicture->iHeight;
  if (m_aspect_ratio > ((m_hints.codec == AV_CODEC_ID_AVS2 || m_hints.codec == AV_CODEC_ID_CAVS)
                            ? 0.0f
                            : 1.0f) &&
      !m_hints.forced_aspect)
  {
    pVideoPicture->iDisplayWidth  = ((int)lrint(pVideoPicture->iHeight * m_aspect_ratio)) & ~3;
    if (pVideoPicture->iDisplayWidth > pVideoPicture->iWidth)
    {
      pVideoPicture->iDisplayWidth  = pVideoPicture->iWidth;
      pVideoPicture->iDisplayHeight = ((int)lrint(pVideoPicture->iWidth / m_aspect_ratio)) & ~3;
    }
  }

  return retVal;
}

void CDVDVideoCodecAmlogic::SetEof()
{
  if (m_hints.codec == AV_CODEC_ID_CAVS)
  {
    if (!m_cavsAtEof && m_cavsParser)
      QueueCavsAccessUnits(nullptr, 0, DVD_NOPTS_VALUE, DVD_NOPTS_VALUE);
    m_cavsAtEof = true;
  }
  else if (m_Codec)
    m_Codec->SetEof();
}

void CDVDVideoCodecAmlogic::SetCodecControl(int flags)
{
  if (m_codecControlFlags != flags)
  {
    CLog::Log(LOGDEBUG, LOGVIDEO, "{} {:x}->{:x}",  __func__, m_codecControlFlags, flags);
    m_codecControlFlags = flags;

    if (flags & DVD_CODEC_CTRL_DROP)
      m_videobuffer.iFlags |= DVP_FLAG_DROPPED;
    else
      m_videobuffer.iFlags &= ~DVP_FLAG_DROPPED;

    if (m_Codec)
      m_Codec->SetDrain((flags & DVD_CODEC_CTRL_DRAIN) != 0);
  }
}

void CDVDVideoCodecAmlogic::SetSpeed(int iSpeed)
{
  if (m_Codec)
    m_Codec->SetSpeed(iSpeed);
}

void CDVDVideoCodecAmlogic::FrameRateTracking(uint8_t *pData, int iSize, double dts, double pts)
{
  // mpeg2 handling
  if (m_mpeg2_sequence)
  {
    // probe demux for sequence_header_code NAL and
    // decode aspect ratio and frame rate.
    if (CBitstreamConverter::mpeg2_sequence_header(pData, iSize, m_mpeg2_sequence.get()) &&
       (m_mpeg2_sequence->fps_rate > 0) && (m_mpeg2_sequence->fps_scale > 0))
    {
      if (!m_mpeg2_sequence->fps_scale || !m_mpeg2_sequence->fps_scale)
        return;

      m_mpeg2_sequence_pts = pts;
      if (m_mpeg2_sequence_pts == DVD_NOPTS_VALUE)
        m_mpeg2_sequence_pts = dts;

      CLog::Log(LOGDEBUG, "{}::{} fps:{:d}/{:d} mpeg2_fps:{:d}/{:d} options:0x{:2x}", __MODULE_NAME__, __FUNCTION__,
              m_hints.fpsrate, m_hints.fpsscale, m_mpeg2_sequence->fps_rate, m_mpeg2_sequence->fps_scale, m_hints.codecOptions);
      if  (!(m_hints.codecOptions & CODEC_INTERLACED))
      {
        m_hints.fpsrate = m_mpeg2_sequence->fps_rate;
        m_hints.fpsscale = m_mpeg2_sequence->fps_scale;
      }
      if (m_hints.fpsrate && m_hints.fpsscale)
      {
        m_framerate = static_cast<float>(m_hints.fpsrate) / m_hints.fpsscale;
        if (m_hints.codecOptions & CODEC_UNKNOWN_I_P)
          if (std::abs(m_framerate - 25.0) < 0.02 || std::abs(m_framerate - 29.97) < 0.02)
          {
            m_framerate += m_framerate;
            m_hints.fpsrate += m_hints.fpsrate;
          }
        m_video_rate = (int)(0.5 + (96000.0 / m_framerate));
      }
      m_hints.width    = m_mpeg2_sequence->width;
      m_hints.height   = m_mpeg2_sequence->height;
      m_hints.aspect   = m_mpeg2_sequence->ratio;

      m_processInfo.SetVideoFps(m_framerate);
//      m_processInfo.SetVideoDAR(m_hints.aspect);
    }
    return;
  }

  // h264 aspect ratio handling
  if (m_h264_sequence)
  {
    // probe demux for SPS NAL and decode aspect ratio
    if (CBitstreamConverter::h264_sequence_header(pData, iSize, m_h264_sequence.get()))
    {
      m_h264_sequence_pts = pts;
      if (m_h264_sequence_pts == DVD_NOPTS_VALUE)
          m_h264_sequence_pts = dts;

      CLog::Log(LOGDEBUG, "{}: detected h264 aspect ratio({:f})",
        __MODULE_NAME__, m_h264_sequence->ratio);
      m_hints.width    = m_h264_sequence->width;
      m_hints.height   = m_h264_sequence->height;
      m_hints.aspect   = m_h264_sequence->ratio;
    }
  }

  if (m_vc1ForceFrameIntEnabled && !m_vc1ForceFrameIntLocked && m_vc1Parser)
  {
    const auto scan = m_vc1Parser->GetScanType(pData, iSize);
    if (scan != CVC1BitstreamParser::ScanType::Unknown)
    {
      const bool progressive = (scan == CVC1BitstreamParser::ScanType::Progressive);

      CSysfsPath(VC1_FORCE_FRAMEINT_PATH, progressive ? 1 : 0);
      m_vc1ForceFrameIntLast = progressive ? 1 : 0;
      m_vc1ForceFrameIntLocked = true;
      logComponentM(LOGDEBUG, LOGVIDEO,
                    "{}::FrameRateTracking VC1 force_frameint -> {:d} (scan={}) latched",
                    __MODULE_NAME__, m_vc1ForceFrameIntLast,
                    progressive ? "progressive" : "interlaced");
    }
  }

  if (!m_vc1ScanDetected && m_vc1Parser)
  {
    const auto scan = m_vc1Parser->GetScanType(pData, iSize);
    if (scan != CVC1BitstreamParser::ScanType::Unknown)
    {
      m_vc1ScanDetected = true;
      const bool interlaced = (scan == CVC1BitstreamParser::ScanType::Interlaced);

      if (interlaced)
        m_hints.codecOptions = (m_hints.codecOptions & ~CODEC_PROGRESSIVE) | CODEC_INTERLACED;
      else
        m_hints.codecOptions = (m_hints.codecOptions & ~CODEC_INTERLACED) | CODEC_PROGRESSIVE;

      m_processInfo.SetVideoInterlaced(interlaced);

      const double oldFps = m_framerate;
      if (!interlaced && m_hints.fpsrate && m_hints.fpsscale)
      {
        const double fps = static_cast<double>(m_hints.fpsrate) / m_hints.fpsscale;
        static constexpr double kBaseRates[] = {23.976, 24.0, 25.0, 29.97, 30.0};
        for (double base : kBaseRates)
        {
          if (std::abs(fps / 2.0 - base) < 0.02)
          {
            m_hints.fpsrate /= 2;
            m_framerate = static_cast<float>(fps / 2.0);
            m_processInfo.SetVideoFps(static_cast<float>(m_framerate));
            break;
          }
        }
      }

      logComponentM(LOGDEBUG, LOGVIDEO,
        "{}::FrameRateTracking VC1 scan={} codecOptions=0x{:02x} fps={}/{} framerate {:.3f}->{:.3f}",
        __MODULE_NAME__, interlaced ? "interlaced" : "progressive",
        m_hints.codecOptions, m_hints.fpsrate, m_hints.fpsscale, oldFps, m_framerate);
    }
    else
    {
      LOG_THROTTLE_PERIODIC(LOGDEBUG, LOGVIDEO, 1000,
        "{}::FrameRateTracking VC1 scan=unknown (no FRAME in packet size={})",
        __MODULE_NAME__, iSize);
    }
  }
}

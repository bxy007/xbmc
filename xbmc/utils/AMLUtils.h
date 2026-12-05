/*
 *  Copyright (C) 2011-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "windowing/Resolution.h"
#include "utils/StreamDetails.h"

extern "C" {
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace KODI::VIDEO::DVL5
{
enum class ReadResult;
struct Sample;
}

enum AML_DEVICE_TYPE
{
  AML_DEVICE_TYPE_UNINIT   = -2,
  AML_DEVICE_TYPE_UNKNOWN  = -1,
  AML_DEVICE_TYPE_M1,
  AML_DEVICE_TYPE_M3,
  AML_DEVICE_TYPE_M6,
  AML_DEVICE_TYPE_M8,   // S802
  AML_DEVICE_TYPE_M8B,  // S805
  AML_DEVICE_TYPE_M8M2  // S812
};

enum AML_DISPLAY_AXIS_PARAM
{
  AML_DISPLAY_AXIS_PARAM_X = 0,
  AML_DISPLAY_AXIS_PARAM_Y,
  AML_DISPLAY_AXIS_PARAM_WIDTH,
  AML_DISPLAY_AXIS_PARAM_HEIGHT
};

enum AML_SUPPORT_H264_4K2K
{
  AML_SUPPORT_H264_4K2K_UNINIT = -1,
  AML_NO_H264_4K2K,
  AML_HAS_H264_4K2K,
  AML_HAS_H264_4K2K_SAME_PROFILE
};

enum DV_MODE : int
{
  DV_MODE_ON = 0,
  DV_MODE_ON_DEMAND,
  DV_MODE_OFF
};

enum DV_GUI_MODE : int
{
  DV_GUI_SDR = 0,
  DV_GUI_HDR10 = 1,
  DV_GUI_DV = 2
};

enum AmlHdmiFormat : int
{
  AML_HDMI_FMT_AUTO = 0,
  AML_HDMI_FMT_444_12BIT = 1,
  AML_HDMI_FMT_422_12BIT = 2,
  AML_HDMI_FMT_444_10BIT = 3,
  AML_HDMI_FMT_422_10BIT = 4,
  AML_HDMI_FMT_444_8BIT = 5
};

enum DV_TYPE : int
{
  DV_TYPE_DISPLAY_LED = 0,
  DV_TYPE_PLAYER_LED_LLDV,
  DV_TYPE_PLAYER_LED_HDR,
  DV_TYPE_VS10_ONLY,
  DV_TYPE_PLAYER_LED_HDR2
};

enum DV_COLORIMETRY : int
{
  DV_COLORIMETRY_AMLOGIC = 0,
  DV_COLORIMETRY_BT2020NC,
  DV_COLORIMETRY_REMOVE
};

#define AML_GXBB    0x1F
#define AML_GXL     0x21
#define AML_GXM     0x22
#define AML_G12A    0x28
#define AML_G12B    0x29
#define AML_SM1     0x2B
#define AML_SC2     0x32

#define FLAG_FORCE_DOVI_LL      (unsigned int)(0x4000)
#define FLAG_FORCE_RGB_OUTPUT   (unsigned int)(0x8000)
#define FLAG_FORCE_HDMI_PKT     (unsigned int)(0x8000000)
#define FLAG_TOGGLE_FRAME       (unsigned int)(0x80000000)

#define DOLBY_VISION_LL_DISABLE (unsigned int)(0)
#define DOLBY_VISION_LL_YUV422  (unsigned int)(1)
#define DOLBY_VISION_LL_RGB444  (unsigned int)(2)

#define DOLBY_VISION_FOLLOW_SOURCE     (unsigned int)(1)
#define DOLBY_VISION_FORCE_OUTPUT_MODE (unsigned int)(2)

#define DOLBY_VISION_OUTPUT_MODE_IPT        (unsigned int)(0)
#define DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL (unsigned int)(1)
#define DOLBY_VISION_OUTPUT_MODE_HDR10      (unsigned int)(2)
#define DOLBY_VISION_OUTPUT_MODE_SDR10      (unsigned int)(3)
#define DOLBY_VISION_OUTPUT_MODE_SDR8       (unsigned int)(4)
#define DOLBY_VISION_OUTPUT_MODE_BYPASS     (unsigned int)(5)

int  aml_get_cpufamily_id();
bool aml_display_support_4k();
bool aml_display_support_hdr_pq();
bool aml_display_support_hdr_hlg();
bool aml_display_support_hdr10plus();
bool aml_display_support_hdrvivid();
bool aml_display_support_dv();
struct AMLHdmiAudioCaps
{
  bool valid{false};
  int pcm_ch{0};
  bool pcm_192k{false};
  int truehd_ch{0};
  int ddp_ch{0};
  bool ddp_atmos{false};
  int ac3_ch{0};
  int dtshd_ch{0};
  int dts_ch{0};
};
AMLHdmiAudioCaps aml_get_hdmi_audio_caps();
bool aml_display_support_dv_ll();
bool aml_display_support_dv_ll_rgb444();
bool aml_display_support_dv_std();
bool aml_display_support_3d();
bool aml_display_is_widescreen();
bool aml_display_support_12bit(int force_cs = 0);
bool aml_support_hevc();
bool aml_support_hevc_4k2k();
bool aml_support_hevc_8k4k();
bool aml_support_hevc_10bit();
AML_SUPPORT_H264_4K2K aml_support_h264_4k2k();
bool aml_support_vp9();
bool aml_support_av1();
struct AmlAvs2Capabilities
{
  int maxWidth{};
  int maxHeight{};
  int maxBitDepth{};
};
AmlAvs2Capabilities aml_get_avs2_capabilities();
struct AmlAvsCapabilities
{
  bool single{false};
  bool singlePlus{false};
  bool multi{false};
  bool multiPlus{false};

  bool SupportsSingle(int profile) const
  {
    if (profile == 0x48)
      return singlePlus;
    if (profile == 0x20 || profile == -99)
      return single;
    return false;
  }

  bool SupportsMulti(int profile) const
  {
    if (profile == 0x48)
      return multiPlus;
    if (profile == 0x20 || profile == -99)
      return multi;
    return false;
  }

  bool SupportsAny(int profile) const
  {
    return SupportsSingle(profile) || SupportsMulti(profile);
  }
};
AmlAvsCapabilities aml_get_avs_capabilities();
bool aml_support_dolby_vision();
bool aml_dolby_vision_enabled();
bool aml_dv_enabled();
enum DV_GUI_MODE aml_dv_gui_mode();
unsigned int aml_dv_gui_output_mode();
std::string aml_dv_output_mode_to_string(unsigned int mode);
std::string aml_dv_mode_to_string(enum DV_MODE mode);
std::string aml_dv_gui_mode_to_string(enum DV_GUI_MODE mode);
std::string aml_dv_type_to_string(enum DV_TYPE type);

enum class AmlVs10Action
{
  Original,
  SDR,
  HDR10,
  DV,
};

struct AmlVs10Actions
{
  std::array<bool, 4> available{};
  std::optional<AmlVs10Action> selected;
  std::optional<DV_TYPE> nativeDvType;
  unsigned int originalVp{0};
  bool dvSource{false};

  bool IsAvailable(AmlVs10Action action) const { return available[static_cast<size_t>(action)]; }
};

AmlVs10Actions aml_dv_get_vs10_actions(unsigned int outputMode);
void aml_dv_set_vs10_mode(AmlVs10Action action);
bool aml_dv_hdr_policy_supported();
constexpr int AML_DYN_HDR_DISCARD_METADATA = 7;
bool aml_dv_hdr_discard_metadata_supported();
bool aml_dv_hdr_session_start(uint32_t cookie,
                             uint8_t sourceFormats,
                             uint32_t previousCookie,
                             uint16_t sourceMaxPq,
                             uint8_t sourceDvProfile);
void aml_dv_hdr_session_end(uint32_t cookie);
void aml_dv_refresh_hdr_policy();
void aml_dv_service_hdr_route();

struct AmlHdrPolicyState
{
  uint32_t sessionCookie{0};
  uint32_t sessionEpoch{0};
  uint32_t outputGeneration{0};
  uint32_t outputMetaSeq{0};
  uint8_t detectedFormats{0};
  uint8_t transfer{0};
  uint8_t selectedFormat{0};
  uint8_t pendingMode{255};
  uint8_t committedMode{255};
  uint8_t availableActions{0};
  uint8_t selectedAction{0};
  uint8_t fallback{0};
  bool nativePassthrough{false};
};

bool aml_dv_read_hdr_state(AmlHdrPolicyState& out);
std::string aml_dv_hdr_formats_label(const AmlHdrPolicyState& state, bool selected);
std::string aml_dv_hdr_fallback_label(const AmlHdrPolicyState& state);
unsigned int aml_dv_effective_output_mode();
unsigned int aml_dv_output_generation();
void aml_dv_wait_video_off(int timeout);
int aml_blackout_policy(int new_blackout);
void aml_set_mpeg2_keep_progressive(bool enable);
unsigned int aml_dv_on(unsigned int mode, bool force = false);
void aml_dv_off(bool restoreFollows = false);
void aml_set_perf_governors_for_playback();
void aml_restore_governors_after_playback();

unsigned int aml_dv_dolby_vision_mode();
uint64_t aml_dv_open(StreamHdrType hdrType,
                 unsigned int bitDepth,
                 AVColorPrimaries colorPrimaries = AVCOL_PRI_UNSPECIFIED,
                 bool swDecoded = false,
                 uint32_t wireCookie = 0);
void aml_dv_close(uint64_t generation = 0);
void aml_dv_defer_close(uint64_t generation);
bool aml_dv_can_keep_native_sdr(uint64_t generation,
                                unsigned int bitDepth,
                                bool bt2020,
                                uint32_t hdrCookie);
bool aml_dv_decoder_enabled();
bool aml_dv_apply_pending_output();
bool aml_dv_playback_active();
void aml_dv_restore_gui_osd_max();
void aml_dv_set_osd_max(int max);
int aml_dv_osd_max_nits(std::optional<unsigned int> targetMode = std::nullopt);
void aml_dv_push_osd_srgb();
bool aml_dv_bdj_overlay_visible();
int  aml_dv_sdr_boost_param();
void aml_dv_set_sdr_source_max_nits(int value);
void aml_apply_hdr10_overrides();
bool aml_is_dv_enable();
bool aml_is_force_422_override_active();
std::optional<AmlHdmiFormat> aml_dv_active_hdmi_format();
bool aml_dv_player_led_output_active(StreamHdrType hdrType, unsigned int bitDepth);
bool aml_dv_eotf_override_active();
void aml_set_bdj_overlay_active(bool active);
std::string aml_get_plane_state_diag();
void aml_dv_display_trigger();
void aml_dv_display_trigger_tick();
void aml_dv_display_auto_now();

class CDVCoreGuard
{
public:
  enum class Acquire
  {
    Wait,
    Abortable,
    TryOnce,
  };

  explicit CDVCoreGuard(const char* tag, Acquire mode = Acquire::Wait);
  ~CDVCoreGuard();
  bool Owns() const { return m_owns; }
  CDVCoreGuard(const CDVCoreGuard&) = delete;
  CDVCoreGuard& operator=(const CDVCoreGuard&) = delete;

private:
  static thread_local int s_lockDepth;
  const char* m_tag;
  const char* m_prevHolder{nullptr};
  bool m_owns{false};
  bool m_diag{false};
  bool m_outermost{false};
  std::chrono::steady_clock::time_point m_acquired{};
};

class CAmlHdmiWireGuard
{
public:
  enum class Acquire
  {
    Wait,
    TryOnce,
  };

  explicit CAmlHdmiWireGuard(const char* tag, Acquire mode = Acquire::Wait);
  ~CAmlHdmiWireGuard();
  bool Serialised() const { return m_owns; }
  CAmlHdmiWireGuard(const CAmlHdmiWireGuard&) = delete;
  CAmlHdmiWireGuard& operator=(const CAmlHdmiWireGuard&) = delete;

private:
  const char* m_prevHolder{nullptr};
  int m_prevHolderTid{0};
  bool m_owns{false};
};

class CAmlDvWireStep
{
public:
  explicit CAmlDvWireStep(const char* tag);
  ~CAmlDvWireStep();
  CAmlDvWireStep(const CAmlDvWireStep&) = delete;
  CAmlDvWireStep& operator=(const CAmlDvWireStep&) = delete;

private:
  const char* m_prevTag;
  int64_t m_prevSinceMs;
};
void aml_dv_start(bool force = false);
bool aml_dv_apply_desktop_start(bool force, bool flushHdrSdr);
void aml_dv_mark_deferred_desktop_reconcile(bool forceReapply);
uint64_t aml_dv_playback_session_generation();
void aml_dv_process_deferred_close();
void aml_dv_set_subtitles(bool visible);
KODI::VIDEO::DVL5::ReadResult aml_dv_read_l5_state(KODI::VIDEO::DVL5::Sample& sample);
void aml_dv_read_native_l5_compat(KODI::VIDEO::DVL5::Sample& sample);
void aml_dv_reset_l5_signals();
int aml_dv_l5_subs_signal_mode();
void aml_dv_push_l5_flags();
void aml_dv_set_xbmc_osd(bool osd_active);
unsigned int aml_vs10_by_hdrtype(StreamHdrType hdrType, unsigned int bitDepth);
unsigned int aml_vs10_by_setting(const std::string setting);
enum DV_MODE aml_dv_mode();
enum DV_TYPE aml_dv_type();
bool aml_display_connected();
void aml_dv_enable_fel();
void aml_hevc_nal_skip_policy(const int value);
void aml_set_transfer_pq(StreamHdrType hdrType, unsigned int bitDepth,
                         std::optional<unsigned int> override_mode = std::nullopt);
bool aml_gui_pq_is_final_stage();
bool aml_gui_uses_hardware_sdr();
bool aml_gui_uses_core2_sdr();
void aml_set_linux_osd_sdr8(StreamHdrType hdrType, unsigned int bitDepth = 0,
                            std::optional<unsigned int> override_mode = std::nullopt);
StreamHdrType aml_get_output_hdr_type(StreamHdrType sourceType);
bool aml_has_frac_rate_policy();
void aml_video_mute(bool mute);
void aml_set_audio_passthrough(bool passthrough);
void aml_set_3d_video_mode(unsigned int mode, bool framepacking_support, int view_mode);
bool aml_mode_to_resolution(const char *mode, RESOLUTION_INFO &res);
bool aml_get_native_resolution(RESOLUTION_INFO &res);
bool aml_set_native_resolution(const RESOLUTION_INFO& res,
                               std::string framebuffer_name,
                               int stereo_mode,
                               bool force_mode_switch,
                               bool apply_pending_output = true);
bool aml_probe_resolutions(std::vector<RESOLUTION_INFO> &resolutions);
bool aml_set_display_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name, bool force_mode_switch);
void aml_handle_scale(const RESOLUTION_INFO &res);
void aml_handle_display_stereo_mode(const int stereo_mode);
void aml_enable_freeScale(const RESOLUTION_INFO &res);
void aml_disable_freeScale();
void aml_set_framebuffer_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name);
void aml_set_framebuffer_resolution(unsigned int width, unsigned int height, std::string framebuffer_name);
bool aml_read_reg(const std::string &reg, uint32_t &reg_val);
bool aml_has_capability_ignore_alpha();
bool aml_set_reg_ignore_alpha();
bool aml_unset_reg_ignore_alpha();
std::string aml_video_fps_info();
std::string aml_video_fps_drop();
std::optional<double> aml_video_output_fps();
bool aml_get_vsync_edge(int64_t& lastVsyncTs);
bool aml_get_time_until_vsync_phase_us(int afterVsyncUs, int& timeUntilPhaseUs);
unsigned int aml_dv_video_processor_mode();
unsigned int aml_dv_active_video_processor_mode();
unsigned int aml_dv_display_caps_generation();
void aml_dv_notify_display_caps_changed();
unsigned int aml_dv_edid_generation();
bool aml_dv_refresh_edid_generation();
int aml_display_dv_ll_rgb_max_bits();
void aml_dv_set_disc_session(bool active);

bool aml_dv_vs10_converting();
bool aml_dv_refresh_vs10_converting(StreamHdrType hdrType, unsigned int bitDepth);
bool aml_dv_vsvdb_v1_enabled();
void aml_dv_write_vsvdb_policy();
void aml_set_audio_ddr_urgent(bool enable);
void aml_reset_audio_from_vs10_change();
void aml_reset_audio_from_player_open();
void aml_reset_audio_from_player_pause();
void aml_reset_audio_from_window_home();
void aml_reset_audio_from_play_from_beginning();
void aml_reset_audio_from_play_from_resume();
void aml_reset_from_subtitle_change();

struct AmlDvCapSnapshot
{
  int dv_ver{0};
  int dv_len{0};
  int dv_max_v1{0};
  int dv_max_v2{0};
  bool has_max_v1{false};
  bool has_max_v2{false};
  int dv_rx{0};
  int dv_ry{0};
  int dv_gx{0};
  int dv_gy{0};
  int dv_bx{0};
  int dv_by{0};
  std::string dv_vsvdb;
};

bool aml_read_dv_cap(AmlDvCapSnapshot& out);
/*!
 * \brief Read base-EDID chromaticity (bytes 0x19-0x22) from amhdmitx rawedid
 *        and quantize into out Rx/Ry/Gx/Gy/Bx/By VSVDB codes.
 * \return true when primaries were filled and are within VSVDB bit ranges.
 */
bool aml_fill_vsvdb_primaries_from_edid(AmlDvCapSnapshot& out);
/*!
 * \brief Prefer DV VSVDB primaries from dv_cap; if unavailable, use base EDID.
 */
bool aml_ensure_display_vsvdb_primaries(AmlDvCapSnapshot& out);

enum class AmlDisplayProfileMode : int
{
  DV = 0,
  HDR = 1,
  SDR = 2
};

constexpr int AML_DISPLAY_PEAK_MIN_NITS = 96;
constexpr int AML_SDR_DISPLAY_PEAK_MAX_NITS = 4000;
constexpr int AML_SDR_OSD_PEAK_MAX_NITS = 500;

constexpr int aml_sdr_osd_limit_nits(int displayPeakNits)
{
  return std::clamp(displayPeakNits, AML_DISPLAY_PEAK_MIN_NITS, AML_SDR_OSD_PEAK_MAX_NITS);
}

enum AmlDisplayGamut : int
{
  AML_GAMUT_P3 = 0,
  AML_GAMUT_BT2020 = 1,
  AML_GAMUT_BT709 = 2,
  AML_GAMUT_DISPLAY = 3,
  AML_GAMUT_EPSON_LS12000 = 4,
  AML_GAMUT_ADOBERGB = 5,
  AML_GAMUT_CUSTOM = 6
};

enum AmlWhitePointPreset : int
{
  AML_WP_D65 = 0,
  AML_WP_WOLED_AWP = 1,
  AML_WP_QDOLED_AWP = 2,
  AML_WP_JUDD_VOSS = 3,
  AML_WP_CUSTOM = 4
};

struct AmlDisplayEdidInfo
{
  bool hasDv{false};
  bool hasDvPrimaries{false};
  bool hasDvMin{false};
  bool hasDvWhitePoint{false};
  double dvWpX{0.3127};
  double dvWpY{0.3290};
  int dvVer{0};
  int dvMaxNits{0};
  double dvMinNits{0.0};
  int dvMatchedGamut{AML_GAMUT_DISPLAY};
  std::array<double, 6> dvPrimaries{0.680, 0.320, 0.265, 0.690, 0.150, 0.060};

  bool hasHdr10{false};
  bool hasHdrStaticLum{false};
  bool hasHdrMin{false};
  int hdrMaxNits{0};
  int hdrAvgNits{0};
  double hdrMinNits{0.0};

  bool hasBaseEdid{false};
  bool hasBaseWhitePoint{false};
  std::array<double, 6> basePrimaries{0.640, 0.330, 0.300, 0.600, 0.150, 0.060};
  double baseWpX{0.3127};
  double baseWpY{0.3290};
};

struct AmlDisplayProfileConfig
{
  bool overrideEnabled{false};
  int hdmiFormat{AML_HDMI_FMT_AUTO};
  int gamut{AML_GAMUT_BT2020};
  std::array<double, 6> customPrimaries{0.680, 0.320, 0.265, 0.690, 0.150, 0.060};
  int maxLumNits{1000};
  double minLumNits{0.0};
  int wpPreset{AML_WP_D65};
  double wpX{0.3127};
  double wpY{0.3290};
  int sdrOsdNits{100};
};

bool aml_read_display_edid_info(AmlDisplayEdidInfo& out);
AmlDisplayProfileConfig aml_default_display_profile(AmlDisplayProfileMode mode);
AmlDisplayProfileConfig aml_load_display_profile(AmlDisplayProfileMode mode);
AmlDisplayProfileConfig aml_load_desktop_effective_display_profile(AmlDisplayProfileMode mode);
AmlDisplayProfileMode aml_display_profile_mode(unsigned int outputMode, DV_TYPE type);
AmlDisplayProfileConfig aml_effective_display_profile(AmlDisplayProfileMode mode,
                                                       const AmlDisplayProfileConfig& saved,
                                                       const AmlDisplayEdidInfo& edid);
AmlDisplayProfileConfig aml_current_display_profile(AmlDisplayProfileMode mode, DV_TYPE type,
                                                    std::array<double, 6>* prim = nullptr);
AmlDisplayProfileConfig aml_current_desktop_display_profile(AmlDisplayProfileMode mode, DV_TYPE type,
                                                            std::array<double, 6>* prim = nullptr);
struct AmlPendingDesktopHdmiFormatPreview
{
  int candidateFormat{AML_HDMI_FMT_AUTO};
  int previousFormat{AML_HDMI_FMT_AUTO};
  uint64_t configVersion{0};
};

bool aml_save_display_profile(AmlDisplayProfileMode mode, const AmlDisplayProfileConfig& cfg);
bool aml_commit_display_profile_dialog(AmlDisplayProfileMode mode,
                                       const AmlDisplayProfileConfig& initialProfile,
                                       const AmlDisplayProfileConfig& draft,
                                       bool wasReset,
                                       std::optional<AmlPendingDesktopHdmiFormatPreview>* outPendingHdmiFormat,
                                       int* errStringId = nullptr);
std::recursive_mutex& aml_settings_commit_mutex();
std::atomic<uint64_t>& aml_projector_settings_version();
uint64_t aml_setting_field_version(const std::string& id);
uint64_t aml_bump_setting_field_version(const std::string& id);
bool aml_is_projector_setting(const std::string& id);
bool aml_is_vs10_setting(const std::string& id);
bool aml_is_dynamic_hdr_priority_setting(const std::string& id);
bool aml_set_dynamic_hdr_priority(const std::string& id, int value);
bool aml_is_serialized_setting(const std::string& settingId);
bool aml_can_set_display_resolution(const RESOLUTION_INFO& res, bool force_mode_switch);
void aml_resolve_whitepoint_xy(int preset, double customX, double customY, double& outX, double& outY);
bool aml_resolve_gamut_primaries(int gamut,
                                 const std::array<double, 6>& customPrim,
                                 const AmlDisplayEdidInfo& edid,
                                 AmlDisplayProfileMode mode,
                                 std::array<double, 6>& outPrim);
bool aml_validate_cie_primaries_and_wp(const std::array<double, 6>& prim, double wx, double wy);
bool aml_validate_vsvdb_primaries(const std::array<double, 6>& prim);
void aml_dv_push_hdr10_dynamic_l1();
bool aml_parse_custom_primaries(const std::string& str, std::array<double, 6>& outPrim);
std::string aml_format_custom_primaries(const std::array<double, 6>& prim);
// Core 3's nominal SDR floor in the effective profile's decoded VSVDB luminance range.
double aml_get_sdr_vsvdb_mapping_floor(const AmlDisplayProfileConfig& prof);
std::string aml_build_vsvdb_payload_for_profile(const AmlDisplayProfileConfig& prof,
                                                const std::array<double, 6>& prim,
                                                AmlDisplayProfileMode mode, DV_TYPE type,
                                                int sourceMaxPq);
void aml_dv_push_color_profile(AmlDisplayProfileMode mode,
                               const AmlDisplayProfileConfig& prof,
                               const std::array<double, 6>& prim,
                               bool enableHdrDovi5);
void aml_dv_clear_color_profile();
void aml_dv_queue_profile_refresh(AmlDisplayProfileMode mode);
void aml_dv_process_profile_refresh();
class TiXmlElement;
class CSettings;

struct AmlRawGuiSettingEntry
{
  bool present{false};
  bool isDefault{false};
  std::string value;
};

void aml_capture_raw_guisettings_xml(const TiXmlElement* root);
bool aml_get_raw_guisetting(const std::string& id, AmlRawGuiSettingEntry& out);
bool aml_migrate_gui_luminance_nits_on_load(CSettings* s);
void aml_refresh_committed_display_profiles_from_settings(const CSettings* s = nullptr);

struct AmlDesktopPreviewOverride
{
  bool active{false};
  bool enabled{true};
  int guiMode{DV_GUI_SDR};
  int type{DV_TYPE_PLAYER_LED_LLDV};
  int vp{0};
  std::optional<int> hdrHdmiFormat;
  std::optional<int> dvHdmiFormat;
};

void aml_dv_set_desktop_preview(const AmlDesktopPreviewOverride& preview);
void aml_dv_clear_desktop_preview();
bool aml_dv_is_desktop_preview_active();
std::optional<AmlDesktopPreviewOverride> aml_dv_get_desktop_preview();
void aml_dv_on_playback_started_during_preview();

struct AmlHdmiWirePlan
{
  std::string fmtAttr;
  bool useLldvRgb444{false};
  bool force422{false};
  bool coreDeepColor12{false};
  int activeHdmiFormat{AML_HDMI_FMT_AUTO};
  bool verified{false};

  bool operator==(const AmlHdmiWirePlan& o) const
  {
    return fmtAttr == o.fmtAttr && useLldvRgb444 == o.useLldvRgb444 &&
           force422 == o.force422 && coreDeepColor12 == o.coreDeepColor12 &&
           activeHdmiFormat == o.activeHdmiFormat && verified == o.verified;
  }
  bool operator!=(const AmlHdmiWirePlan& o) const { return !(*this == o); }
};

AmlHdmiWirePlan aml_resolve_hdmi_wire_plan(const RESOLUTION_INFO& res,
                                           const std::string& targetMode,
                                           unsigned int outputMode,
                                           DV_TYPE dvType,
                                           unsigned int dvVp,
                                           int profileHdmiFormat,
                                           bool hdr10PlusOverride = false);

struct AmlHdmiTxWireState
{
  bool valid{false};
  bool dvEnabled{false};
  unsigned int dvMode{DOLBY_VISION_OUTPUT_MODE_BYPASS};
  int curVic{0};
  int fracRatePolicy{-1};
  int hdrSdrPendingMs{-1}; // -1 on kernels without this TX status field
  int dvTransport{-1}; // 0 for non-DV, otherwise the active tunnel mode plus one
  int appliedDvTransport{-1};
  std::string modeName;
  std::string vicMode;
  std::string colourDepth;
  std::string colourSpace;
  std::string physicalColourDepth;
  std::string physicalColourSpace;
  std::string colourimetry;
  std::string eotf;
  unsigned int capsGen{0};
  unsigned int edidGen{0};
};

AmlHdmiTxWireState aml_read_hdmi_tx_wire_state(bool refreshEdid = true);
bool aml_tx_matches_timing(const AmlHdmiTxWireState& tx,
                           const std::string& expectedMode,
                           int expectedFracRate = -1);
bool aml_tx_matches_wire_plan(const AmlHdmiTxWireState& tx,
                              unsigned int expectedDvMode,
                              const AmlHdmiWirePlan& plan,
                              unsigned int expectedEdidGen,
                              const std::string& expectedMode = {},
                              int expectedFracRate = -1,
                              std::optional<unsigned int> signalDvMode = std::nullopt);

class CVariant;

bool aml_validate_display_profile(AmlDisplayProfileMode mode,
                                  const AmlDisplayProfileConfig& cfg,
                                  int* errStringId = nullptr);
bool aml_is_display_profile_setting(const std::string& settingId);
bool aml_rpc_apply_display_profile_setting(const std::string& settingId,
                                           const CVariant* newValue);

enum AmlDvOutMetaState : uint8_t
{
  AML_DV_OUT_META_INACTIVE = 0,
  AML_DV_OUT_META_LEGACY_VS10 = 1,
  AML_DV_OUT_META_SYNTH_ACTIVE = 2,
  AML_DV_OUT_META_SYNTH_FALLBACK = 3,
};

enum AmlDvOutMetaFlags : uint32_t
{
  AML_DV_OUT_FLAG_L1_VALID = (1U << 0),
  AML_DV_OUT_FLAG_L5_VALID = (1U << 1),
  AML_DV_OUT_FLAG_L6_VALID = (1U << 2),
  AML_DV_OUT_FLAG_RPU_VALID = (1U << 3),
  AML_DV_OUT_FLAG_CMV40 = (1U << 4),
  AML_DV_OUT_FLAG_LLDV = (1U << 5),
  AML_DV_OUT_FLAG_TUNNEL = (1U << 6),
};

struct AmlDvOutputMetaSnapshot
{
  bool active{false};
  uint8_t state{AML_DV_OUT_META_INACTIVE};
  uint8_t source_kind{0};
  uint8_t output_mode{0};
  uint8_t l1_mode{0};
  uint8_t profile{8};
  uint8_t bl_compat_id{1};
  uint8_t cm_version{0};
  uint8_t l9_primaries{0};
  uint8_t full_range{0};
  uint32_t flags{0};
  uint32_t output_generation{0};
  uint32_t meta_seq{0};
  uint32_t session_id{0};
  uint64_t frame_id{0};
  uint16_t video_width{0};
  uint16_t video_height{0};
  uint16_t l1_min_pq{0};
  uint16_t l1_max_pq{0};
  uint16_t l1_avg_pq{0};
  uint16_t source_min_pq{0};
  uint16_t source_max_pq{0};
  uint16_t l5_left{0};
  uint16_t l5_right{0};
  uint16_t l5_top{0};
  uint16_t l5_bottom{0};
  uint16_t l6_max_lum{0};
  uint16_t l6_min_lum{0};
  uint16_t l6_max_cll{0};
  uint16_t l6_max_fall{0};
  std::vector<uint8_t> rpu_rbsp;
};

bool aml_dv_read_output_meta(AmlDvOutputMetaSnapshot& out);
std::string aml_dv_output_state_to_string(uint8_t state);
std::string aml_dv_output_sidedata_json(const AmlDvOutputMetaSnapshot& snap);

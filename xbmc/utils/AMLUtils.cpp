/*
 *  Copyright (C) 2011-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <dirent.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <charconv>
#include <string>
#include <regex>
#include <chrono>
#include <fstream>
#include <optional>
#include <vector>
#include <numeric>
#include <cmath>
#include <algorithm>
#include <sstream>
#include <mutex>
#include <atomic>
#include <unordered_map>
#include <limits>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cctype>
#include <pthread.h>
#include <sys/syscall.h>

#include "AMLUtils.h"

#include "utils/XBMCTinyXML.h"

#include "application/Application.h"
#include "messaging/ApplicationMessenger.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/DataCacheCore.h"
#include "utils/FrameRateEstimator.h"
#include "utils/HDRCapabilities.h"
#include "utils/LogThrottle.h"
#include "utils/log.h"
#include "utils/StringUtils.h"
#include "utils/AudioSyncReset.h"
#include "windowing/GraphicContext.h"
#include "windowing/amlogic/WinSystemAmlogic.h"
#include "windowing/amlogic/DolbyVisionAML.h"
#include "utils/RegExp.h"
#include "filesystem/SpecialProtocol.h"
#include "rendering/RenderSystem.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "ServiceBroker.h"

#include "settings/DisplaySettings.h"
#include "settings/AdvancedSettings.h"
#include "HDR10PlusConvert.h"
#include "cores/VideoPlayer/DVDCodecs/Video/AMLFrameMetadata.h"
#include "cores/VideoPlayer/VideoRenderers/DolbyVisionL5.h"

#include "platform/linux/SysfsPath.h"

#include "linux/fb.h"
#include <linux/ioctl.h>
#include <linux/types.h>
#include <sys/ioctl.h>
#include <amcodec/codec.h>

#if __has_include(<linux/amlogic/amdolby_vision_uapi.h>)
#include <linux/amlogic/amdolby_vision_uapi.h>
#else
#define AMDV_IOC_MAGIC 'D'

#define AMDV_OUTPUT_META_VERSION 1U
#define AMDV_SYNTH_RPU_MAX_BYTES 192U

#define AMDV_OUT_META_F_DV_ACTIVE (1U << 0)
#define AMDV_OUT_META_F_SYNTH_ACTIVE (1U << 1)
#define AMDV_OUT_META_F_LEGACY_VS10 (1U << 2)
#define AMDV_OUT_META_F_SYNTH_FALLBACK (1U << 3)
#define AMDV_OUT_META_F_HAS_L1 (1U << 4)
#define AMDV_OUT_META_F_HAS_L5 (1U << 5)
#define AMDV_OUT_META_F_HAS_L6 (1U << 6)
#define AMDV_OUT_META_F_HAS_SOURCE_PQ (1U << 7)
#define AMDV_OUT_META_F_HAS_L9 (1U << 8)
#define AMDV_OUT_META_F_LLDV (1U << 9)
#define AMDV_OUT_META_F_TUNNEL (1U << 10)
#define AMDV_OUT_META_F_SCENE_REFRESH (1U << 11)
#define AMDV_OUT_META_F_HAS_RPU_RBSP (1U << 12)

enum amdv_meta_source_kind
{
  AMDV_META_SRC_NONE = 0,
  AMDV_META_SRC_NATIVE_DV = 1,
  AMDV_META_SRC_HDR10_SYNTH = 2,
  AMDV_META_SRC_HDR10_LEGACY_VS10 = 3,
  AMDV_META_SRC_HDR10PLUS_VS10 = 4,
  AMDV_META_SRC_VIVID_VS10 = 5,
  AMDV_META_SRC_SDR_VS10 = 6,
  AMDV_META_SRC_HLG_VS10 = 7,
};

enum amdv_cm_version_kind
{
  AMDV_CM_VERSION_NONE = 0,
  AMDV_CM_VERSION_29 = 1,
  AMDV_CM_VERSION_40 = 2,
};

struct amdv_output_meta_snapshot
{
  __u32 version;
  __u32 struct_size;
  __u32 flags;
  __u32 output_generation;
  __u32 meta_seq;
  __u32 session_id;
  __aligned_u64 frame_id;
  __u8 source_kind;
  __u8 output_mode;
  __u8 dv_profile;
  __u8 dv_bl_compat_id;
  __u8 cm_version;
  __u8 l1_mode;
  __u8 l9_primaries;
  __u8 full_range;
  __u16 l1_min_pq;
  __u16 l1_max_pq;
  __u16 l1_avg_pq;
  __u16 source_min_pq;
  __u16 source_max_pq;
  __u16 l5_left_offset;
  __u16 l5_right_offset;
  __u16 l5_top_offset;
  __u16 l5_bottom_offset;
  __u16 l6_max_lum;
  __u16 l6_min_lum;
  __u16 l6_max_cll;
  __u16 l6_max_fall;
  __u16 video_width;
  __u16 video_height;
  __u16 rpu_rbsp_len;
  __u8 rpu_rbsp[AMDV_SYNTH_RPU_MAX_BYTES];
};

#define AMDV_IOC_GET_OUTPUT_META \
  _IOR(AMDV_IOC_MAGIC, 0x01, struct amdv_output_meta_snapshot)
#endif

#ifndef AMDV_HDR_POLICY_VERSION
// Runtime-optional ABI for building Kodi against older kernel headers.
#define AMDV_HDR_POLICY_VERSION 1U

enum amdv_dyn_hdr_format {
  AMDV_DYN_FMT_NONE      = 0,
  AMDV_DYN_FMT_DOVI      = 1,
  AMDV_DYN_FMT_HDR10PLUS = 2,
  AMDV_DYN_FMT_VIVID     = 3,
};

#define AMDV_DYN_MASK_DOVI      (1U << 0)
#define AMDV_DYN_MASK_HDR10PLUS (1U << 1)
#define AMDV_DYN_MASK_VIVID     (1U << 2)

enum amdv_vs10_action_override {
  AMDV_VS10_OVERRIDE_NONE     = 0,
  AMDV_VS10_OVERRIDE_ORIGINAL = 1,
  AMDV_VS10_OVERRIDE_SDR      = 2,
  AMDV_VS10_OVERRIDE_HDR10    = 3,
  AMDV_VS10_OVERRIDE_DV       = 4,
};

/* Saved targets and *_vs10_mode in amdv_hdr_state_snapshot. */
enum amdv_hdr_target {
  AMDV_TARGET_IPT       = 0,
  AMDV_TARGET_DV        = 1,
  AMDV_TARGET_HDR10     = 2,
  AMDV_TARGET_SDR10     = 3,
  AMDV_TARGET_SDR8      = 4,
  AMDV_TARGET_ORIGINAL  = 5,
  AMDV_TARGET_UNRESOLVED = 254,
  AMDV_TARGET_PENDING   = 255,
};

/* struct amdv_hdr_policy_config.flags */
#define AMDV_POLICY_F_UPDATE_TARGETS  (1U << 0)
#define AMDV_POLICY_F_UPDATE_PRIORITY (1U << 1)
#define AMDV_POLICY_F_UPDATE_PEAK_SRC (1U << 2)
#define AMDV_POLICY_F_UPDATE_OVERRIDE (1U << 3)
#define AMDV_POLICY_F_UPDATE_RX_CAPS  (1U << 4)
#define AMDV_POLICY_F_UPDATE_L1_MODE  (1U << 5)
#define AMDV_POLICY_F_RELEASE         (1U << 6)
/* Require acknowledgement of the transport plan before changing routes. */
#define AMDV_POLICY_F_PREPARE_WIRE    (1U << 7)
#define AMDV_POLICY_F_UPDATE_SOURCE  (1U << 8)
#define AMDV_POLICY_F_UPDATE_VP_AUTO (1U << 9)
#define AMDV_VP_AUTO_LLDV           (1U << 0)
#define AMDV_VP_AUTO_HDR10_VP1      (1U << 1)
#define AMDV_VP_AUTO_HDR10_VP2      (1U << 2)

/* struct amdv_hdr_policy_config.rx_caps */
#define AMDV_RX_CAP_DV_STD    (1U << 0)
#define AMDV_RX_CAP_DV_LL     (1U << 1)
#define AMDV_RX_CAP_HDR_PQ    (1U << 2)
#define AMDV_RX_CAP_HLG       (1U << 3)
#define AMDV_RX_CAP_HDR10PLUS (1U << 4)
#define AMDV_RX_CAP_VIVID     (1U << 5)

struct amdv_hdr_policy_config {
  __u32 version;
  __u32 flags;
  __u32 session_cookie;
  /* Zero follows the decoder across seeks. Otherwise match this epoch. */
  __u32 session_epoch;
  __u8  target_sdr8;
  __u8  target_sdr10;
  __u8  target_hdr10;
  __u8  target_hdr10plus;
  __u8  target_hlg;
  __u8  target_dv;
  __u8  target_vivid_pq;
  __u8  target_vivid_hlg;
  __u8  priority1;
  __u8  priority2;
  __u8  hdr10plus_peak_source;
  __u8  action_override;
  __u8  rx_caps;
  __u8  hdr10_dynamic_l1;
  __u8  source_formats;
  __u8  vp_auto;
};

enum amdv_fallback_reason {
  AMDV_FB_NONE                   = 0,
  AMDV_FB_STATIC_HDR10_NO_RX     = 1,
  AMDV_FB_STATIC_HLG_NO_RX       = 2,
  AMDV_FB_P84_UNSUPPORTED_BLOB   = 3,
  AMDV_FB_METADATA_PARSE_ERR     = 4,
  AMDV_FB_ORIGINAL_UNAVAILABLE   = 5,
  AMDV_FB_OUTPUT_UNAVAILABLE     = 6,
  AMDV_FB_VP_AUTO_UNAVAILABLE    = 7,
};

/* struct amdv_hdr_state_snapshot.available_actions_mask */
#define AMDV_ACTION_MASK_ORIGINAL (1U << 0)
#define AMDV_ACTION_MASK_SDR      (1U << 1)
#define AMDV_ACTION_MASK_HDR10    (1U << 2)
#define AMDV_ACTION_MASK_DV       (1U << 3)
#define AMDV_HDR_POLICY_CAP_DISCARD_METADATA (1U << 0)
#define AMDV_HDR_POLICY_CAP_VP_AUTO          (1U << 1)

struct amdv_hdr_state_snapshot {
  __u32 version;
  __u32 struct_size;
  __u32 policy_generation;
  __u32 state_generation;
  __u32 session_cookie;
  __u32 session_epoch;
  __aligned_u64 frame_id;
  __u32 output_generation;
  __u32 output_meta_seq;
  __u8  raw_dyn_mask;
  __u8  transfer_characteristic;
  __u8  selected_dyn_format;
  __u8  effective_vs10_mode;
  __u8  pending_vs10_mode;
  __u8  committed_vs10_mode;
  __u8  available_actions_mask;
  __u8  selected_action;
  __u8  action_override;
  __u8  fallback_reason;
  __u8  native_passthrough_active;
  __u8  priority1;
  __u8  priority2;
  __u8  hdr10plus_peak_source;
  __u16 policy_caps;
};

#define AMDV_IOC_SET_HDR_POLICY \
  _IOW(AMDV_IOC_MAGIC, 0x02, struct amdv_hdr_policy_config)
#define AMDV_IOC_GET_HDR_STATE \
  _IOR(AMDV_IOC_MAGIC, 0x03, struct amdv_hdr_state_snapshot)
#endif

#ifndef AMDV_HDR_WIRE_VERSION
#ifndef AMDV_POLICY_F_PREPARE_WIRE
#define AMDV_POLICY_F_PREPARE_WIRE (1U << 7)
#endif

#define AMDV_HDR_WIRE_VERSION 1U
#define AMDV_HDR_WIRE_F_HDR10PLUS (1U << 0)
#define AMDV_HDR_WIRE_F_APPROVED  (1U << 1)
#define AMDV_HDR_WIRE_F_COMMITTED (1U << 2)
#define AMDV_HDR_WIRE_F_REJECT    (1U << 3)
#define AMDV_HDR_WIRE_F_REPLAY    (1U << 4)

struct amdv_hdr_wire_request {
  __u32 version;
  __u32 session_cookie;
  __u32 session_epoch;
  __u32 policy_generation;
  __u32 token;
  __u8 mode;
  __u8 family;
  __u8 transfer;
  __u8 flags;
};

#define AMDV_IOC_GET_HDR_WIRE \
  _IOR(AMDV_IOC_MAGIC, 0x04, struct amdv_hdr_wire_request)
#define AMDV_IOC_ACK_HDR_WIRE \
  _IOW(AMDV_IOC_MAGIC, 0x05, struct amdv_hdr_wire_request)

#endif

#ifndef AMDV_HDR_WIRE_VP_SHIFT
#define AMDV_HDR_WIRE_VP_SHIFT 5U
#define AMDV_HDR_WIRE_VP_MASK (3U << AMDV_HDR_WIRE_VP_SHIFT)
#endif

#ifndef AMDV_HDR_POLICY_CAP_WIRE_STAGE
#define AMDV_HDR_POLICY_CAP_WIRE_STAGE (1U << 2)
#endif

#ifndef AMDV_HDR_WIRE_F_ATTEMPTED
#define AMDV_HDR_WIRE_F_ATTEMPTED (1U << 7)
#endif

#ifndef AMDV_IOC_GET_L5_STATE
#define AMDV_L5_STATE_VERSION 1U
#define AMDV_L5_F_COMMITTED (1U << 0)
#define AMDV_L5_F_HAS_SRC_L5 (1U << 1)
#define AMDV_L5_F_TUNNEL_L5 (1U << 2)
#define AMDV_L5_F_TRANSIENT (1U << 3)

struct amdv_l5_state_snapshot
{
  __u32 version;
  __u32 struct_size;
  __u32 flags;
  __u32 output_generation;
  __u32 sample_seq;
  __u32 session_cookie;
  __u32 session_epoch;
  __u16 src_width;
  __u16 src_height;
  __u16 src_l5[4];
  __u16 out_width;
  __u16 out_height;
  __u16 out_l5[4];
  __u8 origin;
  __u8 reserved[3];
};
#define AMDV_IOC_GET_L5_STATE _IOR(AMDV_IOC_MAGIC, 0x06, struct amdv_l5_state_snapshot)
#else
using KODI::VIDEO::DVL5::Origin;
static_assert(AMDV_L5_ORIGIN_NONE == static_cast<int>(Origin::None));
static_assert(AMDV_L5_ORIGIN_NATIVE_DV == static_cast<int>(Origin::NativeDv));
static_assert(AMDV_L5_ORIGIN_SYNTH_HDR10 == static_cast<int>(Origin::SynthHdr10));
static_assert(AMDV_L5_ORIGIN_SYNTH_HDR10PLUS == static_cast<int>(Origin::SynthHdr10Plus));
static_assert(AMDV_L5_ORIGIN_SYNTH_VIVID_PQ == static_cast<int>(Origin::SynthVividPq));
static_assert(AMDV_L5_ORIGIN_SYNTH_VIVID_HLG == static_cast<int>(Origin::SynthVividHlg));
static_assert(AMDV_L5_ORIGIN_LEGACY_VS10 == static_cast<int>(Origin::LegacyVs10));
static_assert(AMDV_L5_ORIGIN_FALLBACK == static_cast<int>(Origin::Fallback));
static_assert(AMDV_L5_ORIGIN_PASSTHROUGH == static_cast<int>(Origin::Passthrough));
#endif

static_assert(sizeof(struct amdv_output_meta_snapshot) == 264,
              "amdv_output_meta_snapshot size mismatch");
static_assert(sizeof(amdv_hdr_policy_config) == 32);
static_assert(sizeof(amdv_hdr_state_snapshot) == 56);
static_assert(sizeof(amdv_hdr_wire_request) == 24);
static_assert(sizeof(amdv_l5_state_snapshot) == 56);
static_assert(offsetof(amdv_l5_state_snapshot, flags) == 8);
static_assert(offsetof(amdv_l5_state_snapshot, output_generation) == 12);
static_assert(offsetof(amdv_l5_state_snapshot, sample_seq) == 16);
static_assert(offsetof(amdv_l5_state_snapshot, session_cookie) == 20);
static_assert(offsetof(amdv_l5_state_snapshot, session_epoch) == 24);
static_assert(offsetof(amdv_l5_state_snapshot, src_width) == 28);
static_assert(offsetof(amdv_l5_state_snapshot, src_l5) == 32);
static_assert(offsetof(amdv_l5_state_snapshot, out_width) == 40);
static_assert(offsetof(amdv_l5_state_snapshot, out_l5) == 44);
static_assert(offsetof(amdv_l5_state_snapshot, origin) == 52);
static_assert(offsetof(amdv_l5_state_snapshot, reserved) == 53);
static_assert(AMDV_IOC_GET_L5_STATE == 0x80384406);

static int aml_dv_ioctl_device()
{
  static std::mutex mutex;
  static int fd = -1;
  std::lock_guard<std::mutex> lock(mutex);
  if (fd < 0)
    fd = open("/dev/amdolby_vision", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  return fd;
}

KODI::VIDEO::DVL5::ReadResult aml_dv_read_l5_state(KODI::VIDEO::DVL5::Sample& sample)
{
  using namespace KODI::VIDEO::DVL5;
  static std::atomic_bool unsupported{false};
  sample = {};
  if (unsupported.load(std::memory_order_relaxed))
    return ReadResult::Unsupported;

  amdv_l5_state_snapshot state{};
  const int fd = aml_dv_ioctl_device();
  if (fd < 0)
    return ReadResult::Unavailable;
  if (ioctl(fd, AMDV_IOC_GET_L5_STATE, &state) != 0)
  {
    if (errno == ENOTTY)
    {
      unsupported.store(true, std::memory_order_relaxed);
      return ReadResult::Unsupported;
    }
    return ReadResult::Unavailable;
  }
  if (state.version != AMDV_L5_STATE_VERSION || state.struct_size != sizeof(state))
    return ReadResult::Unavailable;

  sample.origin = static_cast<Origin>(state.origin);
  sample.outputGeneration = state.output_generation;
  sample.sampleSeq = state.sample_seq;
  sample.sessionCookie = state.session_cookie;
  sample.sessionEpoch = state.session_epoch;
  sample.committed = (state.flags & AMDV_L5_F_COMMITTED) != 0;
  sample.hasSourceL5 = (state.flags & AMDV_L5_F_HAS_SRC_L5) != 0;
  sample.tunnelL5 = (state.flags & AMDV_L5_F_TUNNEL_L5) != 0;
  sample.transient = (state.flags & AMDV_L5_F_TRANSIENT) != 0;
  sample.source = {state.src_width, state.src_height,
                   {state.src_l5[0], state.src_l5[1], state.src_l5[2], state.src_l5[3]}};
  sample.output = {state.out_width, state.out_height,
                   {state.out_l5[0], state.out_l5[1], state.out_l5[2], state.out_l5[3]}};
  return ReadResult::Ready;
}

static bool aml_dv_get_raw_hdr_state(amdv_hdr_state_snapshot& state)
{
  const int fd = aml_dv_ioctl_device();
  return fd >= 0 && ioctl(fd, AMDV_IOC_GET_HDR_STATE, &state) == 0 &&
         state.version == AMDV_HDR_POLICY_VERSION && state.struct_size == sizeof(state);
}

bool aml_dv_hdr_policy_supported()
{
  static std::atomic<bool> supported{false};
  if (!supported.load(std::memory_order_acquire))
  {
    const int fd = aml_dv_ioctl_device();
    amdv_hdr_wire_request req{};
    if (fd >= 0 && ioctl(fd, AMDV_IOC_GET_HDR_WIRE, &req) == 0 &&
        req.version == AMDV_HDR_WIRE_VERSION)
      supported.store(true, std::memory_order_release);
  }
  return supported.load(std::memory_order_acquire);
}

static std::optional<uint16_t> aml_dv_hdr_policy_capabilities(uint32_t* generation = nullptr)
{
  amdv_hdr_state_snapshot state{};
  if (!aml_dv_get_raw_hdr_state(state))
    return std::nullopt;
  if (generation)
    *generation = state.policy_generation;
#ifdef AMDV_HDR_POLICY_CAP_DISCARD_METADATA
  return state.policy_caps;
#else
  // Older build headers still call the capability field reserved.
  return state.reserved;
#endif
}

bool aml_dv_hdr_discard_metadata_supported()
{
  return (aml_dv_hdr_policy_capabilities().value_or(0) & 1U) != 0;
}

static std::mutex s_hdrPolicyMutex;
static std::atomic<uint32_t> s_hdrPolicyCookie{0};

void aml_dv_read_native_l5_compat(KODI::VIDEO::DVL5::Sample& sample)
{
  sample = {};
  const uint32_t cookie = s_hdrPolicyCookie.load(std::memory_order_acquire);
  if (aml_dv_type() != DV_TYPE_DISPLAY_LED)
    return;

  if (cookie)
  {
    amdv_hdr_state_snapshot state{};
    if (!aml_dv_get_raw_hdr_state(state) || state.session_cookie != cookie || !state.frame_id ||
        !state.output_generation || state.committed_vs10_mode != AMDV_TARGET_DV ||
        state.pending_vs10_mode != AMDV_TARGET_PENDING ||
        state.selected_dyn_format != AMDV_DYN_FMT_DOVI || state.fallback_reason != AMDV_FB_NONE)
      return;

    sample.outputGeneration = state.output_generation;
    sample.sessionCookie = cookie;
    sample.sessionEpoch = state.session_epoch;
  }
  else
  {
    if (!aml_dv_playback_active() || !aml_is_dv_enable() ||
        aml_dv_effective_output_mode() != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
      return;

    sample.outputGeneration = aml_dv_output_generation();
  }

  sample.origin = KODI::VIDEO::DVL5::Origin::NativeDv;
  sample.committed = true;
  sample.tunnelL5 = true;
}

static uint8_t s_hdrPolicyOverride{AMDV_VS10_OVERRIDE_NONE};
static std::atomic<unsigned int> s_hdrPolicyInputs{0};
static std::atomic<unsigned int> s_hdrPolicyAppliedInputs{~0u};
static thread_local bool s_hdrPolicyValidationQueued{false};
static uint8_t s_hdrPolicyDetectedFormats{0};
static uint16_t s_hdrPolicySourceMaxPq{0};
static uint8_t s_hdrPolicyDoviProfile{0};
static amdv_hdr_state_snapshot s_hdrPolicyState{};

bool aml_dv_read_hdr_state(AmlHdrPolicyState& out)
{
  out = {};
  if (!s_hdrPolicyCookie.load(std::memory_order_acquire))
    return false;

  std::lock_guard<std::mutex> lock(s_hdrPolicyMutex);
  amdv_hdr_state_snapshot state{};
  if (!aml_dv_get_raw_hdr_state(state) || !state.frame_id ||
      state.session_cookie != s_hdrPolicyCookie.load(std::memory_order_relaxed))
    return false;

  s_hdrPolicyDetectedFormats |= state.raw_dyn_mask;
  // Older kernels can omit the route during a frame boundary. Only reuse
  // those fields when the snapshot has no transition and the source still matches.
  if (state.effective_vs10_mode != AMDV_TARGET_PENDING)
    s_hdrPolicyState = state;
  else if (state.pending_vs10_mode == AMDV_TARGET_PENDING &&
           s_hdrPolicyState.session_epoch == state.session_epoch &&
           s_hdrPolicyState.transfer_characteristic == state.transfer_characteristic &&
           s_hdrPolicyState.policy_generation == state.policy_generation)
  {
    state.selected_dyn_format = s_hdrPolicyState.selected_dyn_format;
    state.available_actions_mask = s_hdrPolicyState.available_actions_mask;
    state.selected_action = s_hdrPolicyState.selected_action;
    state.fallback_reason = s_hdrPolicyState.fallback_reason;
  }

  out.sessionCookie = state.session_cookie;
  out.sessionEpoch = state.session_epoch;
  out.outputGeneration = state.output_generation;
  out.outputMetaSeq = state.output_meta_seq;
  out.detectedFormats = s_hdrPolicyDetectedFormats;
  out.transfer = state.transfer_characteristic;
  out.selectedFormat = state.selected_dyn_format;
  out.pendingMode = state.pending_vs10_mode;
  out.committedMode = state.committed_vs10_mode;
  out.availableActions = state.available_actions_mask;
  out.selectedAction = state.selected_action;
  out.fallback = state.fallback_reason;
  out.nativePassthrough = state.native_passthrough_active;
  return true;
}

std::string aml_dv_hdr_formats_label(const AmlHdrPolicyState& state, bool selected)
{
  const bool validSelection = state.selectedFormat >= AMDV_DYN_FMT_DOVI &&
                              state.selectedFormat <= AMDV_DYN_FMT_VIVID;
  const unsigned int mask = selected ? (validSelection ? 1u << (state.selectedFormat - 1) : 0)
                                     : state.detectedFormats;
  std::vector<std::string> formats;
  if (mask & AMDV_DYN_MASK_DOVI)
    formats.emplace_back("Dolby Vision");
  if (mask & AMDV_DYN_MASK_HDR10PLUS)
    formats.emplace_back("HDR10+");
  if (mask & AMDV_DYN_MASK_VIVID)
    formats.emplace_back(state.transfer == 18 ? "HDR Vivid HLG" : "HDR Vivid PQ");
  return StringUtils::Join(formats, " | ");
}

std::string aml_dv_hdr_fallback_label(const AmlHdrPolicyState& state)
{
  switch (state.fallback)
  {
    case AMDV_FB_STATIC_HDR10_NO_RX:
      return g_localizeStrings.Get(69522);
    case AMDV_FB_STATIC_HLG_NO_RX:
      return g_localizeStrings.Get(69523);
    case AMDV_FB_P84_UNSUPPORTED_BLOB:
      return g_localizeStrings.Get(69524);
    case AMDV_FB_METADATA_PARSE_ERR:
      return g_localizeStrings.Get(69525);
    case AMDV_FB_ORIGINAL_UNAVAILABLE:
      return g_localizeStrings.Get(69526);
    case AMDV_FB_OUTPUT_UNAVAILABLE:
      return g_localizeStrings.Get(69527);
#ifdef AMDV_POLICY_F_UPDATE_VP_AUTO
    case AMDV_FB_VP_AUTO_UNAVAILABLE:
      return g_localizeStrings.Get(69555);
#endif
    default:
      return {};
  }
}

static std::atomic<bool> vs10_conversion{false};
static std::atomic<unsigned int> s_activeDvVpMode{0};
static std::atomic<bool> s_explicitVpHdr10{false};
static std::atomic<unsigned int> s_dvOutputGeneration{0};
static std::atomic<unsigned int> s_dvDisplayCapsGen{0};

static void aml_dv_notify_runtime_caps_changed()
{
  s_dvDisplayCapsGen.fetch_add(1, std::memory_order_release);
}

static std::atomic<unsigned int> s_displayEdidGen{0};
static std::mutex s_edidSigMutex;
static bool s_edidSigInitialized{false};
static std::string s_lastEdidSignature;
static std::atomic<unsigned int> s_dirtyDisplayProfiles{0};
static std::atomic<bool> aml_linux_force_422{false};
static std::atomic<bool> aml_hdr10plus_attr_override{false};
static std::atomic<int> s_activeDvHdmiFormat{AML_HDMI_FMT_AUTO};
static constexpr auto DV_ENABLE_PATH = "/sys/module/amdolby_vision/parameters/dolby_vision_enable";
static constexpr auto DV_OSD_SDR8_PATH = "/sys/module/amdolby_vision/parameters/aml_linux_osd_sdr8";
static std::atomic<bool> s_guiCore2Sdr{false};
static std::atomic<bool> s_guiPqIsFinalStage{false};
static std::atomic<bool> s_pendingPqOutputState{false};
static std::atomic<bool> aml_bdj_overlay_active{false};
static std::atomic<bool> s_dvDiscSession{false};
static std::atomic<bool> s_dvPlaybackActive{false};
static std::atomic<uint64_t> s_dvPlaybackSessionGen{0};
static std::atomic<uint64_t> s_pendingDeferredCloseGen{0};
static std::atomic<uint64_t> s_desktopPreviewGeneration{0};
struct PendingDvOutput
{
  StreamHdrType hdrType;
  unsigned int bitDepth;
  AVColorPrimaries colorPrimaries;
  uint64_t playbackGeneration;
  uint32_t wireCookie;
};
// Accessed under s_dvCoreMutex. Decoder setup can precede HDMI activation.
static std::optional<PendingDvOutput> s_pendingDvOutput;
static thread_local bool s_dvTargetModeFollows{false};
static std::atomic<AVColorPrimaries> s_currentColorPrimaries{AVCOL_PRI_UNSPECIFIED};
static std::mutex s_lastDisplayModeMutex;
static std::string s_lastDisplayMode;
static std::recursive_timed_mutex s_dvCoreMutex;
static std::atomic<const char*> s_dvCoreHolder{nullptr};
static std::atomic<int> s_dvCoreHolderTid{0};
static std::atomic<int64_t> s_dvCoreHeldSinceMs{0};
static std::atomic<const char*> s_dvWireStep{nullptr};
static std::atomic<int64_t> s_dvWireStepSinceMs{0};
static std::atomic<bool> s_dvTriggerPending{false};

static std::recursive_timed_mutex s_hdmiWireMutex;
static std::mutex s_cdCsStateMutex;
static std::string s_lastAppliedWireAttr;
static std::atomic<const char*> s_hdmiWireHolder{nullptr};
static std::atomic<int> s_hdmiWireHolderTid{0};

static constexpr int64_t kHdmiWireWaitMs = 2000;
static constexpr int64_t kDvWireStepStallMs = 5000;
static constexpr int64_t kDvCoreHoldStallMs = 12000;
static constexpr int64_t kDvTriggerRetryMs = 200;
static constexpr int kDvTriggerRetryGiveUp = 25;

static int64_t aml_steady_ms()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

static int aml_current_tid()
{
  thread_local const int tid = static_cast<int>(syscall(SYS_gettid));
  return tid;
}

static bool aml_dv_core_holder_stalled(int64_t& stepMs, int64_t& heldMs)
{
  const int64_t now = aml_steady_ms();
  const int64_t stepSince = s_dvWireStepSinceMs.load(std::memory_order_relaxed);
  const int64_t heldSince = s_dvCoreHeldSinceMs.load(std::memory_order_relaxed);
  stepMs = stepSince != 0 ? now - stepSince : 0;
  heldMs = heldSince != 0 ? now - heldSince : 0;
  return (stepSince != 0 && stepMs >= kDvWireStepStallMs) ||
         (heldSince != 0 && heldMs >= kDvCoreHoldStallMs);
}

namespace
{
struct fb_vsync_timing_request
{
  int64_t now_ts;
  int64_t last_vsync_ts;
  int64_t next_vsync_ts;
  int64_t period_ns;
  int32_t reserved0;
  int32_t reserved1;
};

#ifndef FBIO_GET_VSYNC_TIMING_64
#define FBIO_GET_VSYNC_TIMING_64 _IOR('F', 0x25, struct fb_vsync_timing_request)
#endif

std::string GetFramebufferDevicePath()
{
  const char* env = getenv("FRAMEBUFFER");
  if (env && env[0] != '\0')
  {
    std::string fb(env);
    auto pos = fb.find("fb");
    if (pos != std::string::npos)
      fb = fb.substr(pos);

    if (fb.rfind("/dev/", 0) == 0)
      return fb;
    return "/dev/" + fb;
  }

  return "/dev/fb0";
}

bool GetFramebufferDevice(int& fbFd, std::string* fbPath)
{
  static std::atomic<int> cachedFd{-1};

  int fd = cachedFd.load(std::memory_order_acquire);
  if (fd >= 0)
  {
    fbFd = fd;
    if (fbPath)
      *fbPath = GetFramebufferDevicePath();
    return true;
  }

  std::string path = GetFramebufferDevicePath();
  fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0)
  {
    LOG_THROTTLE_PERIODIC_GENERAL(LOGWARNING, 1000, "failed to open {}: {}", path, strerror(errno));
    return false;
  }

  int expected = -1;
  if (!cachedFd.compare_exchange_strong(expected, fd, std::memory_order_acq_rel))
  {
    close(fd);
    fd = expected;
  }
  else
    logM(LOGINFO, "opened {} fd:{}", path, fd);

  fbFd = fd;
  if (fbPath)
    *fbPath = path;
  return true;
}
}

bool aml_get_vsync_edge(int64_t& lastVsyncTs)
{
  lastVsyncTs = 0;

  static std::atomic<bool> hasEdgeQuery{true};
  if (!hasEdgeQuery.load(std::memory_order_relaxed))
    return false;

  int fbFd{-1};
  if (!GetFramebufferDevice(fbFd, nullptr))
    return false;

  fb_vsync_timing_request req{};
  if (ioctl(fbFd, FBIO_GET_VSYNC_TIMING_64, &req) < 0)
  {
    if (errno == ENOTTY || errno == EINVAL)
    {
      hasEdgeQuery.store(false, std::memory_order_relaxed);
      logM(LOGINFO, "vsync edge query unavailable");
    }
    return false;
  }

  if (req.last_vsync_ts <= 0)
    return false;

  lastVsyncTs = req.last_vsync_ts;
  return true;
}

bool aml_get_time_until_vsync_phase_us(int afterVsyncUs, int& timeUntilPhaseUs)
{
  constexpr int64_t NS_PER_US{1000};

  timeUntilPhaseUs = 0;

  static std::atomic<bool> hasVsyncTiming{true};
  if (!hasVsyncTiming.load(std::memory_order_relaxed))
    return false;

  int fbFd{-1};
  std::string fbPath;
  if (!GetFramebufferDevice(fbFd, &fbPath))
    return false;

  fb_vsync_timing_request req{};
  if (ioctl(fbFd, FBIO_GET_VSYNC_TIMING_64, &req) < 0)
  {
    if (errno == ENOTTY || errno == EINVAL)
    {
      hasVsyncTiming.store(false, std::memory_order_relaxed);
      logM(LOGINFO, "vsync timing ioctl unavailable on {}", fbPath);
    }
    else if (errno != EAGAIN)
      logM(LOGERROR, "ioctl failed on {}: {}", fbPath, strerror(errno));
    return false;
  }

  if (req.now_ts <= 0 || req.last_vsync_ts <= 0 || req.next_vsync_ts <= 0)
    return false;

  int64_t periodNs = req.period_ns;
  if (periodNs <= 0)
  {
    if (req.next_vsync_ts <= req.last_vsync_ts)
      return false;

    periodNs = req.next_vsync_ts - req.last_vsync_ts;
  }

  int64_t phaseNs = std::max<int64_t>(0, static_cast<int64_t>(afterVsyncUs) * NS_PER_US);
  if (phaseNs >= periodNs) phaseNs %= periodNs;

  int64_t targetNs = req.last_vsync_ts + phaseNs;
  if (targetNs <= req.now_ts)
  {
    const int64_t elapsedNs = req.now_ts - targetNs;
    targetNs += (elapsedNs / periodNs + 1) * periodNs;
  }

  const int64_t deltaNs = targetNs - req.now_ts;
  timeUntilPhaseUs = static_cast<int>(std::max<int64_t>(
      0, std::min<int64_t>(deltaNs / NS_PER_US, std::numeric_limits<int>::max())));

  return true;
}

thread_local int CDVCoreGuard::s_lockDepth = 0;

CDVCoreGuard::CDVCoreGuard(const char* tag, Acquire mode) : m_tag(tag)
{
  if (mode == Acquire::Wait && CServiceBroker::GetAppMessenger()->IsProcessThread())
    mode = Acquire::Abortable;

  const auto t0 = std::chrono::steady_clock::now();
  int64_t nextLogMs = 5000;
  for (;;)
  {
    const auto budget = (mode == Acquire::Wait) ? std::chrono::milliseconds(5000)
                                                : std::chrono::milliseconds(500);
    if (mode == Acquire::TryOnce)
    {
      if (s_dvCoreMutex.try_lock())
        break;
      return;
    }
    if (s_dvCoreMutex.try_lock_for(budget))
      break;

    const int64_t waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
    const char* holder = s_dvCoreHolder.load(std::memory_order_relaxed);
    const char* step = s_dvWireStep.load(std::memory_order_relaxed);
    const int holderTid = s_dvCoreHolderTid.load(std::memory_order_relaxed);
    int64_t stepMs = 0;
    int64_t heldMs = 0;
    const bool stalled = aml_dv_core_holder_stalled(stepMs, heldMs);

    if (mode == Acquire::Abortable && stalled)
    {
      logM(LOGERROR,
           "DV-core lock: {} ABANDONED after {}ms - holder {} tid={} stalled in wire step {} for "
           "{}ms (held {}ms); continuing without the lock to keep the UI alive",
           m_tag, waitedMs, holder ? holder : "<unknown>", holderTid, step ? step : "<none>",
           stepMs, heldMs);
      return;
    }

    if (waitedMs >= nextLogMs)
    {
      logM(LOGERROR,
           "DV-core lock: {} blocked {}ms (held by {} tid={} for {}ms, wire step {} for {}ms)",
           m_tag, waitedMs, holder ? holder : "<unknown>", holderTid, heldMs,
           step ? step : "<none>", stepMs);
      nextLogMs = waitedMs + (waitedMs >= 30000 ? 60000 : 5000);
    }
  }
  m_owns = true;
  m_diag = CServiceBroker::GetLogging().CanLogComponent(LOGVIDEO);
  if (m_diag)
  {
    const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (waitMs > 50)
      logComponentM(LOGDEBUG, LOGVIDEO, "DV-core lock convoy: {} waited {}ms", m_tag, waitMs);
  }
  m_prevHolder = s_dvCoreHolder.exchange(m_tag, std::memory_order_relaxed);
  m_outermost = (s_lockDepth++ == 0);
  if (m_outermost)
  {
    s_dvCoreHeldSinceMs.store(aml_steady_ms(), std::memory_order_relaxed);
    s_dvCoreHolderTid.store(aml_current_tid(), std::memory_order_relaxed);
  }
  if (m_diag && m_outermost)
    m_acquired = std::chrono::steady_clock::now();
}

CDVCoreGuard::~CDVCoreGuard()
{
  if (!m_owns)
    return;
  --s_lockDepth;
  if (m_diag && m_outermost)
  {
    const auto heldMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - m_acquired).count();
    if (heldMs > 100)
      logComponentM(LOGDEBUG, LOGVIDEO, "DV-core lock: {} held {}ms", m_tag, heldMs);
  }
  if (m_outermost)
  {
    s_dvCoreHeldSinceMs.store(0, std::memory_order_relaxed);
    s_dvCoreHolderTid.store(0, std::memory_order_relaxed);
  }
  s_dvCoreHolder.store(m_prevHolder, std::memory_order_relaxed);
  s_dvCoreMutex.unlock();
}

CAmlHdmiWireGuard::CAmlHdmiWireGuard(const char* tag, Acquire mode)
{
  const bool diag = CServiceBroker::GetLogging().CanLogComponent(LOGVIDEO);
  const int64_t t_wait = diag ? aml_steady_ms() : 0;
  const char* blocker = diag ? s_hdmiWireHolder.load(std::memory_order_relaxed) : nullptr;
  const int blockerTid = diag ? s_hdmiWireHolderTid.load(std::memory_order_relaxed) : 0;
  const bool locked = mode == Acquire::TryOnce
                          ? s_hdmiWireMutex.try_lock()
                          : s_hdmiWireMutex.try_lock_for(std::chrono::milliseconds(kHdmiWireWaitMs));
  if (locked)
  {
    m_owns = true;
    m_prevHolder = s_hdmiWireHolder.exchange(tag, std::memory_order_relaxed);
    m_prevHolderTid = s_hdmiWireHolderTid.exchange(aml_current_tid(), std::memory_order_relaxed);
    if (diag && blocker && blockerTid && blockerTid != aml_current_tid())
    {
      const int64_t waited = aml_steady_ms() - t_wait;
      if (waited > 0)
        logComponentM(LOGDEBUG, LOGVIDEO, "HDMI wire: {} acquired after {}ms behind {}", tag,
                      waited, blocker);
    }
    return;
  }

  if (mode == Acquire::TryOnce)
    return;

  static std::atomic<int64_t> s_nextLogMs{0};
  const int64_t now = aml_steady_ms();
  int64_t nextLogMs = s_nextLogMs.load(std::memory_order_relaxed);
  if (now >= nextLogMs &&
      s_nextLogMs.compare_exchange_strong(nextLogMs, now + 5000, std::memory_order_relaxed))
  {
    const char* holder = s_hdmiWireHolder.load(std::memory_order_relaxed);
    logM(LOGERROR,
         "HDMI wire: {} proceeding unserialised after {}ms - still held by {}",
         tag, kHdmiWireWaitMs, holder ? holder : "<unknown>");
  }
}

CAmlHdmiWireGuard::~CAmlHdmiWireGuard()
{
  if (!m_owns)
    return;
  s_hdmiWireHolder.store(m_prevHolder, std::memory_order_relaxed);
  s_hdmiWireHolderTid.store(m_prevHolderTid, std::memory_order_relaxed);
  s_hdmiWireMutex.unlock();
}

CAmlDvWireStep::CAmlDvWireStep(const char* tag)
  : m_prevTag(s_dvWireStep.exchange(tag, std::memory_order_relaxed)),
    m_prevSinceMs(s_dvWireStepSinceMs.exchange(aml_steady_ms(), std::memory_order_relaxed))
{
}

CAmlDvWireStep::~CAmlDvWireStep()
{
  s_dvWireStep.store(m_prevTag, std::memory_order_relaxed);
  s_dvWireStepSinceMs.store(m_prevSinceMs, std::memory_order_relaxed);
}

static void aml_display_mode_round_trip(const char* fn);

template<typename T>
static bool aml_write_hdmi_setting(const char* path, const T& value)
{
  std::ofstream output(path);
  output << value;
  output.close();
  if (!output)
    CLog::Log(LOGERROR, "Failed to write HDMI setting {}", path);
  return static_cast<bool>(output);
}

// Read back the Core2 input selection at DV/OSD transitions for the renderers.
static bool aml_sync_gui_core2_sdr()
{
  const bool dvEnabled = aml_is_dv_enable();
  const auto sdr8 = dvEnabled && aml_dv_dolby_vision_mode() != DOLBY_VISION_OUTPUT_MODE_BYPASS
                        ? CSysfsPath(DV_OSD_SDR8_PATH).GetOrDefault<std::string>()
                        : std::string{};
  s_guiCore2Sdr.store(sdr8 == "Y" || sdr8 == "1", std::memory_order_relaxed);
  return dvEnabled;
}

static bool aml_enable_dv_engine()
{
  const bool written = aml_write_hdmi_setting(DV_ENABLE_PATH, 'Y');
  aml_sync_gui_core2_sdr();
  return written;
}

static bool aml_is_ipt_output(unsigned int mode)
{
  return mode == DOLBY_VISION_OUTPUT_MODE_IPT || mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
}

static bool aml_tx_has_dv_transport(const AmlHdmiTxWireState& tx)
{
  return tx.dvTransport > 0 || tx.appliedDvTransport > 0 || tx.eotf == "DV-Std" || tx.eotf == "DV-LL";
}

static constexpr auto DV_COMMITTED_MODE_PATH =
    "/sys/module/amdolby_vision/parameters/dv_committed_output_mode";

static std::shared_ptr<CSettings> settings()
{
  return CServiceBroker::GetSettingsComponent()->GetSettings();
}

namespace
{
std::mutex s_rawGuiSettingsMutex;
std::unordered_map<std::string, AmlRawGuiSettingEntry> s_rawGuiSettings;

std::mutex s_desktopPreviewMutex;
AmlDesktopPreviewOverride s_desktopPreview;

bool aml_mode_is_4k_50_60(const RESOLUTION_INFO& res, const std::string& mode)
{
  const bool resIs4k5060 = (res.iScreenWidth >= 3840 && res.iScreenHeight >= 2160 &&
                            res.fRefreshRate >= 49.9f);
  if (!mode.empty())
  {
    const bool modeIs4k = (mode.find("2160p") != std::string::npos ||
                           mode.find("smpte") != std::string::npos);
    const bool modeIs5060 = (mode.find("60hz") != std::string::npos ||
                             mode.find("50hz") != std::string::npos);
    return resIs4k5060 || (modeIs4k && modeIs5060);
  }
  return resIs4k5060 || kernel_display_is_4k_50_60();
}

void aml_apply_lldv_policy_regs(DV_TYPE dvType, unsigned int dvVp, bool useLldvRgb444)
{
  CSysfsPath dolby_vision_flags{"/sys/module/amdolby_vision/parameters/dolby_vision_flags"};
  CSysfsPath dolby_vision_ll_policy{"/sys/module/amdolby_vision/parameters/dolby_vision_ll_policy"};
  if (!dolby_vision_flags.Exists() || !dolby_vision_ll_policy.Exists())
    return;

  unsigned int flags = dolby_vision_flags.Get<unsigned int>().value_or(0);
  if (dvType == DV_TYPE_DISPLAY_LED)
  {
    flags &= ~(FLAG_FORCE_RGB_OUTPUT | FLAG_FORCE_DOVI_LL);
    dolby_vision_flags.Set(flags);
    dolby_vision_ll_policy.Set(DOLBY_VISION_LL_DISABLE);
  }
  else if ((dvVp == 5) || (dvVp == 7) || useLldvRgb444)
  {
    flags |= (FLAG_FORCE_DOVI_LL | FLAG_FORCE_RGB_OUTPUT);
    dolby_vision_flags.Set(flags);
    dolby_vision_ll_policy.Set(DOLBY_VISION_LL_RGB444);
  }
  else
  {
    flags &= ~FLAG_FORCE_RGB_OUTPUT;
    flags |= FLAG_FORCE_DOVI_LL;
    dolby_vision_flags.Set(flags);
    dolby_vision_ll_policy.Set(DOLBY_VISION_LL_YUV422);
  }
}
} // namespace

void aml_capture_raw_guisettings_xml(const TiXmlElement* root)
{
  std::lock_guard<std::mutex> lk(s_rawGuiSettingsMutex);
  s_rawGuiSettings.clear();
  if (!root)
    return;
  for (const TiXmlElement* el = root->FirstChildElement("setting"); el != nullptr;
       el = el->NextSiblingElement("setting"))
  {
    const char* id = el->Attribute("id");
    if (!id || !*id)
      continue;
    AmlRawGuiSettingEntry entry;
    entry.present = true;
    const char* defAttr = el->Attribute("default");
    entry.isDefault = (defAttr && StringUtils::EqualsNoCase(defAttr, "true"));
    if (const char* txt = el->GetText())
      entry.value = txt;
    s_rawGuiSettings[id] = std::move(entry);
  }
}

bool aml_get_raw_guisetting(const std::string& id, AmlRawGuiSettingEntry& out)
{
  std::lock_guard<std::mutex> lk(s_rawGuiSettingsMutex);
  const auto it = s_rawGuiSettings.find(id);
  if (it == s_rawGuiSettings.end())
    return false;
  out = it->second;
  return true;
}

void aml_dv_set_desktop_preview(const AmlDesktopPreviewOverride& preview)
{
  std::lock_guard<std::mutex> lk(s_desktopPreviewMutex);
  s_desktopPreview = preview;
  s_desktopPreview.active = true;
  s_desktopPreviewGeneration.fetch_add(1, std::memory_order_release);
}

void aml_dv_clear_desktop_preview()
{
  std::lock_guard<std::mutex> lk(s_desktopPreviewMutex);
  s_desktopPreview = {};
  s_desktopPreviewGeneration.fetch_add(1, std::memory_order_release);
}

bool aml_dv_is_desktop_preview_active()
{
  std::lock_guard<std::mutex> lk(s_desktopPreviewMutex);
  return s_desktopPreview.active;
}

std::optional<AmlDesktopPreviewOverride> aml_dv_get_desktop_preview()
{
  if (aml_dv_playback_active())
    return std::nullopt;
  std::lock_guard<std::mutex> lk(s_desktopPreviewMutex);
  if (!s_desktopPreview.active)
    return std::nullopt;
  return s_desktopPreview;
}

AmlHdmiWirePlan aml_resolve_hdmi_wire_plan(const RESOLUTION_INFO& res,
                                           const std::string& targetMode,
                                           unsigned int outputMode,
                                           DV_TYPE dvType,
                                           unsigned int dvVp,
                                           int profileHdmiFormat,
                                           bool hdr10PlusOverride)
{
  AmlHdmiWirePlan plan;
  const std::string wireMode = targetMode.empty()
      ? CSysfsPath("/sys/class/display/mode").GetOrDefault<std::string>()
      : targetMode;
  const bool is4k5060 = aml_mode_is_4k_50_60(res, wireMode);
  const bool dvModeIsIpt = (outputMode == DOLBY_VISION_OUTPUT_MODE_IPT ||
                            outputMode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL);

  const int dvLlRgbBits = aml_display_dv_ll_rgb_max_bits();
  const bool rgb12Supported = !wireMode.empty() && kernel_supports_hdmi_fmt(wireMode, "rgb", "12bit");
  const bool rgb10Supported = !wireMode.empty() && kernel_supports_hdmi_fmt(wireMode, "rgb", "10bit");
  const bool allowLldvRgb12 = (dvLlRgbBits == 12) && (wireMode.empty() || rgb12Supported);
  const bool allowLldvRgb10 = (dvLlRgbBits == 10) && (wireMode.empty() || rgb10Supported);
  plan.useLldvRgb444 = dvModeIsIpt && (dvVp == 0) &&
                       (dvType == DV_TYPE_PLAYER_LED_LLDV) &&
                       (profileHdmiFormat == AML_HDMI_FMT_444_12BIT) &&
                       !is4k5060 && (allowLldvRgb12 || allowLldvRgb10);

  const bool modeForces422 = (!dvModeIsIpt && dvVp == 0 &&
                              profileHdmiFormat == AML_HDMI_FMT_422_12BIT);
  plan.force422 = hdr10PlusOverride || modeForces422 ||
                  (dvModeIsIpt &&
                   ((dvVp == 2) || (dvVp == 3) ||
                    ((dvVp == 0) && (dvType == DV_TYPE_PLAYER_LED_HDR2)) ||
                    ((dvVp == 0) && (dvType == DV_TYPE_PLAYER_LED_LLDV) && !plan.useLldvRgb444)));

  plan.activeHdmiFormat = (!dvModeIsIpt && dvVp == 0)
                              ? std::clamp(profileHdmiFormat, 0, static_cast<int>(AML_HDMI_FMT_444_8BIT))
                              : static_cast<int>(AML_HDMI_FMT_AUTO);

  if (dvModeIsIpt && dvVp == 0 && dvType == DV_TYPE_DISPLAY_LED)
  {
    plan.fmtAttr = ",rgb,8bit";
    plan.coreDeepColor12 = true;
    plan.verified = wireMode.empty() || kernel_supports_hdmi_fmt(wireMode, "rgb", "8bit");
    return plan;
  }

  if (plan.useLldvRgb444)
  {
    if (allowLldvRgb12)
    {
      plan.fmtAttr = ",rgb,12bit";
      plan.coreDeepColor12 = true;
      plan.verified = true;
    }
    else if (allowLldvRgb10)
    {
      plan.fmtAttr = ",rgb,10bit";
      plan.coreDeepColor12 = false;
      plan.verified = true;
    }
    return plan;
  }

  auto tryPick = [&](std::initializer_list<std::pair<const char*, const char*>> cands,
                     const char* unverifiedFallback) -> std::string
  {
    if (wireMode.empty() && cands.size() > 0)
    {
      const auto first = *cands.begin();
      plan.verified = true;
      return std::string(",") + first.first + "," + first.second;
    }
    for (const auto& c : cands)
    {
      if (kernel_supports_hdmi_fmt(wireMode, c.first, c.second))
      {
        plan.verified = true;
        return std::string(",") + c.first + "," + c.second;
      }
    }
    constexpr std::pair<const char*, const char*> kUniversalFallback[] = {
        {"422", "12bit"}, {"422", "10bit"}, {"420", "10bit"},
        {"444", "8bit"},  {"rgb", "8bit"},  {"420", "8bit"},
    };
    for (const auto& fb : kUniversalFallback)
    {
      if (kernel_supports_hdmi_fmt(wireMode, fb.first, fb.second))
      {
        plan.verified = true;
        return std::string(",") + fb.first + "," + fb.second;
      }
    }
    plan.verified = false;
    return unverifiedFallback;
  };

  if (plan.force422)
  {
    // Kernel hdmitx forces YUV422 + 12-bit whenever force_422 is active (hdmi_tx_main.c:720,752).
    // Never mark 422/10 or 420/10 as verified while force422 remains true.
    const bool sup422_12 =
        wireMode.empty() || kernel_supports_hdmi_fmt(wireMode, "422", "12bit");
    if (sup422_12)
    {
      plan.fmtAttr = ",422,12bit";
      plan.verified = true;
    }
    else if (modeForces422 && !hdr10PlusOverride && !dvModeIsIpt)
    {
      // Non-DV HDR10/SDR requested 422 12-bit on a timing that does not support it:
      // disable kernel force_422 and replan an actually supported non-forced transport.
      plan.force422 = false;
    }
    else
    {
      // Hardware-required force_422 (LLDV / HDR10+ / VP2 / VP3) cannot be satisfied on this timing.
      plan.fmtAttr = ",422,12bit";
      plan.verified = false;
    }
  }
  if (dvModeIsIpt && (dvVp >= 4 && dvVp <= 7))
  {
    // Kernel send_hdmi_pkt() + hdmi_tx_main.c force 4:4:4 tunneling under VP4-7:
    //   VP4: YUV444_10_12BIT + forced 12-bit (36b)
    //   VP5: RGB_10_12BIT    + forced 12-bit (36b)
    //   VP6: YUV444_10_12BIT (4:4:4 depth from fmt_attr; never 4:2:0/4:2:2)
    //   VP7: RGB_10_12BIT    (RGB/4:4:4 depth from fmt_attr; never 4:2:0/4:2:2)
    auto tryPickTunnel = [&](std::initializer_list<std::pair<const char*, const char*>> cands,
                             const char* unverifiedFallback) -> std::string
    {
      if (wireMode.empty() && cands.size() > 0)
      {
        const auto first = *cands.begin();
        plan.verified = true;
        return std::string(",") + first.first + "," + first.second;
      }
      for (const auto& c : cands)
      {
        if (kernel_supports_hdmi_fmt(wireMode, c.first, c.second))
        {
          plan.verified = true;
          return std::string(",") + c.first + "," + c.second;
        }
      }
      plan.verified = false;
      return unverifiedFallback;
    };

    if (dvVp == 4)
      plan.fmtAttr = tryPickTunnel({{"444", "12bit"}}, ",444,12bit");
    else if (dvVp == 5)
      plan.fmtAttr = tryPickTunnel({{"rgb", "12bit"}, {"444", "12bit"}}, ",rgb,12bit");
    else if (dvVp == 6)
      plan.fmtAttr = tryPickTunnel({{"444", "12bit"}, {"444", "10bit"}, {"444", "8bit"}},
                                   ",444,10bit");
    else // dvVp == 7
      plan.fmtAttr = tryPickTunnel(
          {{"rgb", "12bit"}, {"rgb", "10bit"}, {"rgb", "8bit"},
           {"444", "12bit"}, {"444", "10bit"}, {"444", "8bit"}},
          ",rgb,10bit");

    plan.coreDeepColor12 = (plan.fmtAttr.find("12bit") != std::string::npos);
    return plan;
  }

  if (!plan.force422 && !dvModeIsIpt && dvVp == 0 && plan.activeHdmiFormat != AML_HDMI_FMT_AUTO)
  {
    switch (plan.activeHdmiFormat)
    {
      case AML_HDMI_FMT_422_12BIT:
        plan.fmtAttr = tryPick({{"422", "12bit"}, {"422", "10bit"}, {"420", "10bit"}}, ",422,12bit");
        break;
      case AML_HDMI_FMT_422_10BIT:
        plan.fmtAttr = tryPick({{"422", "10bit"}, {"422", "12bit"}, {"420", "10bit"}}, ",422,10bit");
        break;
      case AML_HDMI_FMT_444_12BIT:
        if (is4k5060)
          plan.fmtAttr = tryPick({{"422", "12bit"}, {"422", "10bit"}, {"420", "10bit"}}, ",422,12bit");
        else
          plan.fmtAttr = tryPick({{"444", "12bit"}, {"444", "10bit"}, {"422", "12bit"}, {"422", "10bit"}},
                                 ",422,12bit");
        break;
      case AML_HDMI_FMT_444_10BIT:
        if (is4k5060)
          plan.fmtAttr = tryPick({{"422", "10bit"}, {"422", "12bit"}, {"420", "10bit"}}, ",422,10bit");
        else
          plan.fmtAttr = tryPick({{"444", "10bit"}, {"422", "10bit"}, {"422", "12bit"}}, ",422,10bit");
        break;
      case AML_HDMI_FMT_444_8BIT:
        plan.fmtAttr = tryPick({{"444", "8bit"}, {"rgb", "8bit"}, {"420", "8bit"}}, ",444,8bit");
        break;
      default:
        break;
    }
  }
  else if (!plan.force422)
  {
    // Compute the target automatic format without inheriting the old DV profile or force422.
    const std::string preferred = compute_sdr_target_fmt_attr(res, wireMode);
    if (wireMode.empty() || (res.dwFlags & D3DPRESENTFLAG_MODE3DFP) ||
        wireMode == "panel" || StringUtils::EndsWith(wireMode, "cvbs") ||
        StringUtils::StartsWith(wireMode, "pal_"))
    {
      plan.fmtAttr = preferred;
      plan.verified = !preferred.empty();
    }
    else
    {
      // The HDMI driver defaults to 4:4:4 if the attribute only specifies bit depth.
      const auto parts = StringUtils::Split(preferred, ',');
      const bool only420 = StringUtils::EndsWith(wireMode, "420");
      const std::string cs =
          only420 ? "420" : (parts.size() == 3 && !parts[1].empty() ? parts[1] : "444");
      const std::string depth = parts.size() > 1 && !parts.back().empty() ? parts.back() : "8bit";
      plan.fmtAttr = tryPick({{cs.c_str(), depth.c_str()}}, preferred.c_str());
    }
  }

  const bool fmtHas12Bit = (plan.fmtAttr.find("12bit") != std::string::npos);
  const bool fmtHas10Or8 = (plan.fmtAttr.find("10bit") != std::string::npos ||
                            plan.fmtAttr.find("8bit") != std::string::npos);
  if (!dvModeIsIpt && dvVp == 0 && plan.activeHdmiFormat != AML_HDMI_FMT_AUTO)
  {
    plan.coreDeepColor12 = fmtHas12Bit;
  }
  else if (dvModeIsIpt)
  {
    plan.coreDeepColor12 = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_PREFER_12BIT) &&
                           !fmtHas10Or8;
  }
  else
  {
    plan.coreDeepColor12 = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_PREFER_12BIT) &&
                           fmtHas12Bit;
  }
  return plan;
}

AmlHdmiTxWireState aml_read_hdmi_tx_wire_state(bool refreshEdid)
{
  if (refreshEdid)
    aml_dv_refresh_edid_generation();
  AmlHdmiTxWireState st;
  st.capsGen = aml_dv_display_caps_generation();
  st.edidGen = aml_dv_edid_generation();
  CSysfsPath cfg{"/sys/class/amhdmitx/amhdmitx0/config"};
  if (!cfg.Exists())
    return st;
  const auto text = cfg.Get<std::string>();
  if (!text || text->empty())
    return st;

  st.valid = true;
  st.dvEnabled = aml_is_dv_enable();
  st.dvMode = st.dvEnabled ? aml_dv_dolby_vision_mode() : DOLBY_VISION_OUTPUT_MODE_BYPASS;

  std::istringstream iss(*text);
  std::string line;
  while (std::getline(iss, line))
  {
    StringUtils::Trim(line);
    if (StringUtils::StartsWith(line, "cur_VIC:"))
    {
      std::string v = line.substr(8);
      StringUtils::Trim(v);
      st.curVic = std::atoi(v.c_str());
    }
    else if (StringUtils::StartsWith(line, "VIC:"))
    {
      st.vicMode = line;
      std::istringstream vss(line);
      std::string tag, vicNum, modeTok;
      if (vss >> tag >> vicNum >> modeTok)
        st.modeName = modeTok;
    }
    else if (StringUtils::StartsWith(line, "Frac rate policy:"))
    {
      std::string v = line.substr(17);
      StringUtils::Trim(v);
      if (!v.empty())
        st.fracRatePolicy = std::atoi(v.c_str());
    }
    else if (StringUtils::StartsWith(line, "HDR SDR pending ms:"))
    {
      constexpr size_t prefixLen = sizeof("HDR SDR pending ms:") - 1;
      std::string v = line.substr(prefixLen);
      StringUtils::Trim(v);
      int ms = -1;
      const auto parsed = std::from_chars(v.data(), v.data() + v.size(), ms);
      if (parsed.ec == std::errc{} && parsed.ptr == v.data() + v.size() && ms >= 0)
        st.hdrSdrPendingMs = ms;
    }
    else if (StringUtils::StartsWith(line, "DV transport:") ||
             StringUtils::StartsWith(line, "Applied DV transport:"))
    {
      const bool applied = StringUtils::StartsWith(line, "Applied DV transport:");
      std::string v = line.substr(line.find(':') + 1);
      StringUtils::Trim(v);
      int transport = -1;
      const auto parsed = std::from_chars(v.data(), v.data() + v.size(), transport);
      if (parsed.ec == std::errc{} && parsed.ptr == v.data() + v.size() && transport >= 0)
        (applied ? st.appliedDvTransport : st.dvTransport) = transport;
    }
    else if (StringUtils::StartsWith(line, "Physical colour depth:"))
    {
      st.physicalColourDepth = line.substr(sizeof("Physical colour depth:") - 1);
      StringUtils::Trim(st.physicalColourDepth);
    }
    else if (StringUtils::StartsWith(line, "Physical colourspace:"))
    {
      st.physicalColourSpace = line.substr(sizeof("Physical colourspace:") - 1);
      StringUtils::Trim(st.physicalColourSpace);
    }
    else if (StringUtils::StartsWith(line, "Colourimetry:"))
    {
      st.colourimetry = line.substr(sizeof("Colourimetry:") - 1);
      StringUtils::Trim(st.colourimetry);
    }
    else if (StringUtils::StartsWith(line, "Colour depth:"))
    {
      st.colourDepth = line.substr(13);
      StringUtils::Trim(st.colourDepth);
    }
    else if (StringUtils::StartsWith(line, "Colourspace:"))
    {
      st.colourSpace = line.substr(12);
      StringUtils::Trim(st.colourSpace);
    }
    else if (StringUtils::StartsWith(line, "EOTF:"))
    {
      st.eotf = line.substr(5);
      StringUtils::Trim(st.eotf);
    }
  }
  if (st.fracRatePolicy < 0 && aml_has_frac_rate_policy())
  {
    CSysfsPath fracPath{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    if (fracPath.Exists())
      st.fracRatePolicy = fracPath.Get<int>().value_or(-1);
  }
  return st;
}

static std::string normalize_hdmi_mode_name(std::string mode)
{
  StringUtils::Trim(mode);
  if (StringUtils::EndsWith(mode, "*"))
    mode.erase(mode.size() - 1);
  if (StringUtils::EqualsNoCase(mode, "custombuilt"))
  {
    CSysfsPath customMode{"/sys/class/amhdmitx/amhdmitx0/custom_mode"};
    if (customMode.Exists())
    {
      mode = customMode.Get<std::string>().value_or("");
      StringUtils::Trim(mode);
    }
  }
  if (mode.size() > 3 && mode.compare(mode.size() - 3, 3, "420") == 0)
    mode.erase(mode.size() - 3);
  return mode;
}

static bool parse_canonical_hdmi_timing(const std::string& rawMode,
                                        int& outW,
                                        int& outH,
                                        bool& outInterlaced,
                                        int& outHz)
{
  std::string m = normalize_hdmi_mode_name(rawMode);
  StringUtils::ToLower(m);
  if (m.empty() || m == "null" || m == "custombuilt")
    return false;

  int w = 0, h = 0, hz = 0;
  char scan = 'p';
  if (m == "4k2ksmpte")
  {
    w = 4096; h = 2160; scan = 'p'; hz = 24;
  }
  else if (std::sscanf(m.c_str(), "smpte%dhz", &hz) == 1)
  {
    w = 4096; h = 2160; scan = 'p';
  }
  else if (std::sscanf(m.c_str(), "%dx%d%c%dhz", &w, &h, &scan, &hz) == 4 &&
           (scan == 'p' || scan == 'i'))
  {
    // Long name (e.g. "3840x2160p24hz", "4096x2160p24hz", "1920x1080i60hz")
  }
  else if (std::sscanf(m.c_str(), "%d%c%dhz", &h, &scan, &hz) == 3 &&
           (scan == 'p' || scan == 'i'))
  {
    // Short name (e.g. "2160p24hz", "1080p60hz", "720p60hz", "480p60hz")
    switch (h)
    {
      case 480:
      case 576: w = 720; break;
      case 720: w = 1280; break;
      case 1080: w = 1920; break;
      case 2160: w = 3840; break;
      default: return false;
    }
  }
  else if (std::sscanf(m.c_str(), "4k2k%d", &hz) == 1)
  {
    w = 3840; h = 2160; scan = 'p';
  }
  else
  {
    return false;
  }

  if (hz == 23) hz = 24;
  else if (hz == 29) hz = 30;
  else if (hz == 59) hz = 60;

  if (w <= 0 || h <= 0 || hz <= 0)
    return false;
  outW = w;
  outH = h;
  outInterlaced = (scan == 'i');
  outHz = hz;
  return true;
}

bool aml_tx_matches_timing(const AmlHdmiTxWireState& tx,
                           const std::string& expectedMode,
                           int expectedFracRate)
{
  if (!tx.valid || tx.curVic <= 0)
    return false;

  if (!expectedMode.empty())
  {
    const std::string wantNorm = normalize_hdmi_mode_name(expectedMode);
    const std::string actualNorm = normalize_hdmi_mode_name(tx.modeName);
    if (!wantNorm.empty() && !StringUtils::EqualsNoCase(wantNorm, "null") &&
        !StringUtils::EqualsNoCase(wantNorm, "custombuilt"))
    {
      if (actualNorm.empty())
        return false;
      int wantW = 0, wantH = 0, wantHz = 0;
      int actW = 0, actH = 0, actHz = 0;
      bool wantI = false, actI = false;
      if (parse_canonical_hdmi_timing(wantNorm, wantW, wantH, wantI, wantHz) &&
          parse_canonical_hdmi_timing(actualNorm, actW, actH, actI, actHz))
      {
        if (wantW != actW || wantH != actH || wantI != actI || wantHz != actHz)
          return false;
      }
      else if (!StringUtils::EqualsNoCase(actualNorm, wantNorm))
      {
        return false;
      }
    }
  }

  if (expectedFracRate >= 0 && aml_has_frac_rate_policy())
  {
    if (tx.fracRatePolicy < 0 || tx.fracRatePolicy != expectedFracRate)
      return false;
  }
  return true;
}

bool aml_tx_matches_wire_plan(const AmlHdmiTxWireState& tx,
                              unsigned int expectedDvMode,
                              const AmlHdmiWirePlan& plan,
                              unsigned int expectedEdidGen,
                              const std::string& expectedMode,
                              int expectedFracRate,
                              std::optional<unsigned int> signalDvMode)
{
  if (!tx.valid || tx.curVic <= 0 || tx.edidGen != expectedEdidGen)
    return false;

  if (!aml_tx_matches_timing(tx, expectedMode, expectedFracRate))
    return false;

  const bool wantEngine = (expectedDvMode != DOLBY_VISION_OUTPUT_MODE_BYPASS);
  if (tx.dvEnabled != wantEngine)
    return false;
  if (wantEngine && tx.dvMode != expectedDvMode)
    return false;

  const unsigned int signalMode = signalDvMode.value_or(expectedDvMode);
  std::string wantEotf;
  if (signalMode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
    wantEotf = "DV-Std";
  else if (signalMode == DOLBY_VISION_OUTPUT_MODE_IPT)
    wantEotf = "DV-LL";
  else if (signalMode == DOLBY_VISION_OUTPUT_MODE_HDR10)
    wantEotf = "HDR10";
  else
    wantEotf = "SDR";
  if (tx.eotf != wantEotf)
    return false;

  if (!plan.fmtAttr.empty())
  {
    std::string wantCs;
    if (plan.fmtAttr.find(",422,") != std::string::npos)
      wantCs = "YUV422";
    else if (plan.fmtAttr.find(",444,") != std::string::npos)
      wantCs = "YUV444";
    else if (plan.fmtAttr.find(",420,") != std::string::npos)
      wantCs = "YUV420";
    else if (plan.fmtAttr.find(",rgb,") != std::string::npos)
      wantCs = "RGB";

    std::string wantCd;
    if (plan.fmtAttr.find("12bit") != std::string::npos)
      wantCd = "12-bit";
    else if (plan.fmtAttr.find("10bit") != std::string::npos)
      wantCd = "10-bit";
    else if (plan.fmtAttr.find("8bit") != std::string::npos)
      wantCd = "8-bit";

    if (!wantCs.empty())
    {
      const bool dvRgbTunnel =
          (wantCs == "RGB" &&
           (signalMode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
            (signalMode == DOLBY_VISION_OUTPUT_MODE_IPT && plan.useLldvRgb444)));
      if (dvRgbTunnel)
      {
        if (tx.colourSpace != "RGB" && tx.colourSpace != "YUV444")
          return false;
      }
      else if (tx.colourSpace != wantCs)
      {
        return false;
      }
    }

    if (!wantCd.empty() && tx.colourDepth != wantCd)
      return false;
  }

  return true;
}

static bool aml_sdr_uses_bt2020(int gamut, const std::array<double, 6>& primaries)
{
  constexpr std::array<double, 6> bt2020{0.708, 0.292, 0.170, 0.797, 0.131, 0.046};
  return gamut == AML_GAMUT_BT2020 ||
         (gamut == AML_GAMUT_DISPLAY &&
          std::equal(primaries.begin(), primaries.end(), bt2020.begin(), [](double a, double b) {
            return std::abs(a - b) <= 1.0 / 1024;
          }));
}

static bool aml_request_dv_wire_packet()
{
  constexpr auto flagsPath = "/sys/module/amdolby_vision/parameters/dolby_vision_flags";
  const auto flags = CSysfsPath(flagsPath).Get<unsigned int>();
  return flags && aml_write_hdmi_setting(flagsPath, *flags | FLAG_TOGGLE_FRAME | FLAG_FORCE_HDMI_PKT);
}

static int aml_read_committed_dv_output_mode()
{
  const auto text = CSysfsPath(DV_COMMITTED_MODE_PATH).GetOrDefault<std::string>();
  int mode = -1;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), mode);
  return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() ? mode : -1;
}

static bool aml_wait_ipt_exit_ack(unsigned int mode, unsigned int edidGen)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
  do
  {
    const auto tx = aml_read_hdmi_tx_wire_state();
    if (tx.edidGen != edidGen)
      return false;
    if (tx.valid && tx.curVic > 0 && tx.dvTransport == 0 && !tx.eotf.empty() &&
        tx.eotf != "DV-Std" && tx.eotf != "DV-LL" &&
        aml_read_committed_dv_output_mode() == static_cast<int>(mode))
      return true;
    usleep(10000);
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

static bool aml_wait_ipt_exit_wire(unsigned int mode,
                                  const AmlHdmiWirePlan& plan,
                                  unsigned int edidGen,
                                  const std::string& targetMode,
                                  int fracRate,
                                  bool explicitSwitch)
{
  bool flushed = false;
  bool waitingForDebounce = false;
  const auto start = std::chrono::steady_clock::now();
  auto deadline = start + std::chrono::milliseconds(300);
  AmlHdmiTxWireState tx;
  do
  {
    tx = aml_read_hdmi_tx_wire_state();
    if (tx.edidGen != edidGen)
      return false;
    const bool hdr = mode == DOLBY_VISION_OUTPUT_MODE_HDR10;
    const std::string cpStatus = hdr ? std::string{} :
        CSysfsPath("/sys/module/amdolby_vision/parameters/dv_color_profile_status")
            .GetOrDefault<std::string>();
    const bool bt2020 = hdr || (cpStatus.find(" sdr_dovi5=1 ") != std::string::npos &&
                               cpStatus.find(" post=bt2020 ") != std::string::npos);
    int width = 0, height = 0, hz = 0;
    bool interlaced = false;
    const bool hdTiming = parse_canonical_hdmi_timing(tx.modeName, width, height, interlaced, hz) &&
                          height > 576;
    const bool colourMatches = bt2020
                                    ? (tx.colourimetry == "BT.2020c" || tx.colourimetry == "BT.2020nc")
                                    : (tx.colourimetry == "BT.709" ||
                                       (!hdTiming && tx.colourimetry == "BT.601"));
    if (!bt2020 && tx.dvTransport == 0 && tx.appliedDvTransport == 0 && tx.dvEnabled &&
        tx.dvMode == mode && tx.hdrSdrPendingMs > 0)
    {
      if (explicitSwitch && !flushed)
      {
        if (!aml_write_hdmi_setting("/sys/class/amhdmitx/amhdmitx0/config", "flush_hdr_sdr"))
          return false;
        flushed = true;
        continue;
      }
      if (!explicitSwitch && !waitingForDebounce)
      {
        // Native HDR carriers can have a real HDR-to-SDR transition. Let the kernel
        // finish ordinary debounce without repeatedly extending the verification deadline.
        waitingForDebounce = true;
        deadline = std::max(deadline, std::min(start + std::chrono::milliseconds(1500),
            std::chrono::steady_clock::now() + std::chrono::milliseconds(tx.hdrSdrPendingMs) +
                std::chrono::milliseconds(50)));
      }
    }
    if (tx.dvTransport == 0 && tx.appliedDvTransport == 0 &&
        !tx.physicalColourSpace.empty() && tx.physicalColourSpace == tx.colourSpace &&
        !tx.physicalColourDepth.empty() && tx.physicalColourDepth == tx.colourDepth &&
        colourMatches && aml_tx_matches_wire_plan(tx, mode, plan, edidGen, targetMode, fracRate))
      return true;
    usleep(10000);
  } while (std::chrono::steady_clock::now() < deadline);

  CLog::Log(LOGWARNING,
            "IPT exit TX mismatch (VIC={} EOTF={} transport={}/{} AVI={}/{} physical={}/{} "
            "colourimetry={} target={} attr={})",
            tx.curVic, tx.eotf, tx.dvTransport, tx.appliedDvTransport, tx.colourSpace, tx.colourDepth,
            tx.physicalColourSpace, tx.physicalColourDepth, tx.colourimetry, targetMode, plan.fmtAttr);
  return false;
}

bool aml_validate_display_profile(AmlDisplayProfileMode mode,
                                  const AmlDisplayProfileConfig& cfg,
                                  int* errStringId)
{
  const int maxFmt = (mode == AmlDisplayProfileMode::DV)
                         ? static_cast<int>(AML_HDMI_FMT_444_12BIT)
                         : (mode == AmlDisplayProfileMode::HDR
                                ? static_cast<int>(AML_HDMI_FMT_422_10BIT)
                                : static_cast<int>(AML_HDMI_FMT_444_8BIT));
  if (cfg.hdmiFormat < 0 || cfg.hdmiFormat > maxFmt)
  {
    if (errStringId) *errStringId = 69454;
    return false;
  }
  if (!cfg.overrideEnabled)
    return true;

  const int maxLumUpper = (mode == AmlDisplayProfileMode::SDR) ? AML_SDR_DISPLAY_PEAK_MAX_NITS : 10000;
  const double minLumUpper = (mode == AmlDisplayProfileMode::SDR) ? 0.50 : 1.00;
  if (cfg.gamut < 0 || cfg.gamut > AML_GAMUT_CUSTOM ||
      cfg.wpPreset < 0 || cfg.wpPreset > AML_WP_CUSTOM ||
      cfg.maxLumNits < AML_DISPLAY_PEAK_MIN_NITS || cfg.maxLumNits > maxLumUpper ||
      !std::isfinite(cfg.minLumNits) || cfg.minLumNits < 0.0 || cfg.minLumNits > minLumUpper)
  {
    if (errStringId) *errStringId = 69454;
    return false;
  }
  if (mode == AmlDisplayProfileMode::SDR &&
      (cfg.sdrOsdNits < 20 || cfg.sdrOsdNits > aml_sdr_osd_limit_nits(cfg.maxLumNits)))
  {
    if (errStringId) *errStringId = 69454;
    return false;
  }

  AmlDisplayEdidInfo edid;
  if (cfg.gamut == AML_GAMUT_DISPLAY)
    aml_read_display_edid_info(edid);

  std::array<double, 6> prim;
  aml_resolve_gamut_primaries(cfg.gamut, cfg.customPrimaries, edid, mode, prim);
  double wx = 0.3127, wy = 0.3290;
  aml_resolve_whitepoint_xy(cfg.wpPreset, cfg.wpX, cfg.wpY, wx, wy);
  if (!aml_validate_cie_primaries_and_wp(prim, wx, wy))
  {
    if (errStringId) *errStringId = 69454;
    return false;
  }
  if (mode != AmlDisplayProfileMode::SDR && cfg.gamut == AML_GAMUT_CUSTOM &&
      !aml_validate_vsvdb_primaries(prim))
  {
    if (errStringId) *errStringId = 69478;
    return false;
  }
  return true;
}

int aml_dv_osd_max_nits(std::optional<unsigned int> targetMode)
{
  const unsigned int effectiveMode =
      targetMode.has_value()
          ? *targetMode
          : (aml_is_dv_enable() ? aml_dv_dolby_vision_mode() : aml_dv_gui_output_mode());

  if (aml_bdj_overlay_active &&
      (effectiveMode == DOLBY_VISION_OUTPUT_MODE_IPT ||
       effectiveMode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL))
    return 2000;

  if (effectiveMode == DOLBY_VISION_OUTPUT_MODE_SDR10)
  {
    AmlDisplayProfileConfig sdrProf = aml_load_display_profile(AmlDisplayProfileMode::SDR);
    if (!sdrProf.overrideEnabled)
      sdrProf = aml_default_display_profile(AmlDisplayProfileMode::SDR);
    return std::clamp(sdrProf.sdrOsdNits, 20, aml_sdr_osd_limit_nits(sdrProf.maxLumNits));
  }

  const char* settingId =
      (effectiveMode == DOLBY_VISION_OUTPUT_MODE_HDR10)
          ? CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HDR10_NITS
          : CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_DOLBYVISION_NITS;
  return std::clamp(settings()->GetInt(settingId), 30, 1000);
}

bool aml_dv_bdj_overlay_visible()
{
  return aml_bdj_overlay_active;
}

static void aml_dv_reset_osd_max()
{
  aml_dv_set_osd_max(aml_dv_osd_max_nits());
}

void aml_set_bdj_overlay_active(bool active)
{
  aml_bdj_overlay_active = active;
  aml_dv_reset_osd_max();
}

std::string aml_get_plane_state_diag()
{
  auto readTrim = [](const char* p) -> std::string {
    CSysfsPath s{p};
    if (!s.Exists())
      return "N/A";
    std::string v = s.Get<std::string>().value_or("");
    while (!v.empty() && (v.back() == '\n' || v.back() == ' ' || v.back() == '\r' || v.back() == '\t'))
      v.pop_back();
    return v.empty() ? "empty" : v;
  };
  std::ostringstream os;
  os << "disable_video="   << readTrim("/sys/class/video/disable_video")
     << " fb0_blank="      << readTrim("/sys/class/graphics/fb0/blank")
     << " fb1_blank="      << readTrim("/sys/class/graphics/fb1/blank")
     << " graphic_max="    << readTrim("/sys/module/amdolby_vision/parameters/dolby_vision_graphic_max")
     << " hdmi_hdr="       << readTrim("/sys/class/amhdmitx/amhdmitx0/hdmi_hdr_status")
     << " disp_mode="      << readTrim("/sys/class/amhdmitx/amhdmitx0/disp_mode")
     << " dv_mode="        << static_cast<int>(aml_dv_mode())
     << " bdj_active="     << (aml_bdj_overlay_active ? 1 : 0);
  return os.str();
}

static void aml_dv_toggle_frame(unsigned int mode, bool forceHdmiPkt = false)
{
  CAmlDvWireStep step("toggle_frame");
  CSysfsPath dolby_vision_flags{"/sys/module/amdolby_vision/parameters/dolby_vision_flags"};
  if (dolby_vision_flags.Exists())
  {
    const unsigned int mask = FLAG_TOGGLE_FRAME | (forceHdmiPkt ? FLAG_FORCE_HDMI_PKT : 0u);
    dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() | mask);
    CLog::Log(LOGDEBUG, "AMLUtils::{} - Toggle Frame - start - for mode [{}] force_pkt=[{}]",
              __FUNCTION__, aml_dv_output_mode_to_string(mode), forceHdmiPkt);
    std::chrono::time_point<std::chrono::system_clock> now(std::chrono::system_clock::now());
    while(true) {
      if ((dolby_vision_flags.Get<unsigned int>().value() & FLAG_TOGGLE_FRAME) == 0) {
        CLog::Log(LOGDEBUG, "AMLUtils::{} - Toggle Frame - done - for mode [{}]", __FUNCTION__, aml_dv_output_mode_to_string(mode));
        break;
      }
      if ((std::chrono::system_clock::now() - now) >= std::chrono::milliseconds(3000)) {
        CLog::Log(LOGDEBUG, "AMLUtils::{} - Toggle Frame - wait time elapsed - for mode [{}]", __FUNCTION__, aml_dv_output_mode_to_string(mode));
        dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_TOGGLE_FRAME));
        logM(LOGWARNING, "Toggle Frame - force-cleared stuck FLAG_TOGGLE_FRAME after timeout");
        break;
      }
      usleep(10000); // wait 10ms
    }
  }
}

static void aml_dv_wait_dv_std_vsif_packet()
{
  // Wait for DV Std vsif packet being sent on HDMI.
  CSysfsPath hdmi_pkt{"/sys/kernel/debug/amhdmitx/hdmi_pkt"};
  if (hdmi_pkt.Exists())
  {
    const auto t_start = std::chrono::steady_clock::now();
    logM(LOGDEBUG, "aml_dv_wait_dv_std_vsif_packet - start");
    while(true) {
      std::string valstr = hdmi_pkt.Get<std::string>().value();
      if (valstr.find("DV STD hdmitx_parsing_vsifpkt") != std::string::npos) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t_start).count();
        logM(LOGDEBUG, "aml_dv_wait_dv_std_vsif_packet TIMING: done elapsed={}ms", ms);
        break;
      }
      if ((std::chrono::steady_clock::now() - t_start) >= std::chrono::milliseconds(3000)) {
        logM(LOGDEBUG, "aml_dv_wait_dv_std_vsif_packet TIMING: timeout elapsed=3000ms");
        break;
      }
      usleep(10000); // wait 10ms
    }
  }
}

void aml_reset_audio_from_vs10_change()
{
  auto* advancedSettings = &CAudioSyncReset::GetInstance();
  advancedSettings->SetResetSync(true);
  advancedSettings->SetResetSeek(true);
  advancedSettings->SetLastResetTime(0.0);
  advancedSettings->SetAlgoForReset(2);
}

void aml_set_audio_ddr_urgent(bool enable)
{
  CSysfsPath urgent{"/sys/class/aml_ddr/urgent"};
  if (!urgent.Exists())
    return;
  urgent.Set(std::string(enable ? "80 4" : "80 0"));
}

static bool aml_apply_wire_attr_and_roundtrip(const std::string& fmtAttr, const char* caller)
{
  if (fmtAttr.empty())
    return false;
  CAmlHdmiWireGuard wire(caller);
  if (!wire.Serialised())
    return false;
  {
    CAmlDvWireStep step("wire_plan_attr");
    if (!aml_write_hdmi_setting("/sys/class/amhdmitx/amhdmitx0/attr", fmtAttr))
      return false;
  }

  CSysfsPath display_mode{"/sys/class/display/mode"};
  bool ok = true;
  if (display_mode.Exists())
  {
    const std::string curMode = display_mode.Get<std::string>().value_or("");
    CAmlDvWireStep step("wire_plan_mode");
    ok = !curMode.empty() && aml_write_hdmi_setting("/sys/class/display/mode", curMode);
  }
  logM(LOGINFO, "{} - applied wire fmt_attr=[{}] ok={}", caller, fmtAttr, ok);
  return ok;
}

static bool aml_kodi_restore_cd_cs()
{
  bool was_active;
  bool clear_linux_flag;
  int prev_hdmi_fmt;
  {
    std::lock_guard<std::mutex> cdcs(s_cdCsStateMutex);
    prev_hdmi_fmt = s_activeDvHdmiFormat.load(std::memory_order_relaxed);
    was_active = aml_linux_force_422 || aml_hdr10plus_attr_override ||
                 (prev_hdmi_fmt != AML_HDMI_FMT_AUTO) || !s_lastAppliedWireAttr.empty();
    clear_linux_flag = aml_linux_force_422;
    aml_linux_force_422 = false;
    aml_hdr10plus_attr_override = false;
    s_activeDvHdmiFormat.store(AML_HDMI_FMT_AUTO, std::memory_order_release);
    s_lastAppliedWireAttr.clear();
  }

  if (clear_linux_flag)
  {
    CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422", false);
    logM(LOGINFO, "CSysfsPath(xbmc_aml_linux_force_422, 0)");
  }

  if (was_active)
    logM(LOGINFO, "clear_linux_flag={:d} prev_hdmi_fmt={}", clear_linux_flag, prev_hdmi_fmt);

  return was_active;
}

static bool aml_kodi_set_cd_cs_impl(int cd_cs_type,
                                    std::optional<DV_TYPE> effective_dv_type = std::nullopt,
                                    std::optional<unsigned int> effective_dv_vp = std::nullopt,
                                    unsigned int output_mode = DOLBY_VISION_OUTPUT_MODE_IPT,
                                    int profile_hdmi_format = AML_HDMI_FMT_AUTO,
                                    const AmlHdmiWirePlan* explicit_plan = nullptr)
{
  if (cd_cs_type == 2 && aml_hdr10plus_attr_override.load(std::memory_order_relaxed))
    return false;

  bool prev_override;
  bool new_override;
  bool linux_flag_changed;
  bool linux_flag_value;
  bool hdr10plus_value;
  bool hdr10plus_changed;
  int prev_hdmi_fmt;
  int new_hdmi_fmt;
  int dv_type_value = -1;
  int dv_vp_value = -1;
  std::string prev_wire_attr;
  std::string target_wire_attr;
  {
    std::unique_lock<std::mutex> cdcs(s_cdCsStateMutex, std::defer_lock);
    if (cd_cs_type == 2)
    {
      if (!cdcs.try_lock())
        return false;
    }
    else
      cdcs.lock();
    prev_override = aml_linux_force_422 || aml_hdr10plus_attr_override;
    const bool prev_linux_flag = aml_linux_force_422;
    const bool prev_hdr10plus = aml_hdr10plus_attr_override;
    prev_hdmi_fmt = s_activeDvHdmiFormat.load(std::memory_order_relaxed);
    new_hdmi_fmt = prev_hdmi_fmt;
    prev_wire_attr = s_lastAppliedWireAttr;

    switch (cd_cs_type)
    {
      case 1:
      {
        enum DV_TYPE dv_type = effective_dv_type.value_or(aml_dv_type());
        unsigned int dv_vp = effective_dv_vp.value_or(
            static_cast<unsigned int>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR)));
        AmlHdmiWirePlan resolvedPlan;
        const AmlHdmiWirePlan* planPtr = explicit_plan;
        if (!planPtr)
        {
          const RESOLUTION_INFO curRes = CDisplaySettings::GetInstance().GetResolutionInfo(
              CDisplaySettings::GetInstance().GetCurrentResolution());
          resolvedPlan = aml_resolve_hdmi_wire_plan(
              curRes, {}, output_mode, dv_type, dv_vp, profile_hdmi_format, false);
          planPtr = &resolvedPlan;
        }
        dv_type_value = static_cast<int>(dv_type);
        dv_vp_value = static_cast<int>(dv_vp);
        aml_linux_force_422 = planPtr->force422;
        new_hdmi_fmt = planPtr->activeHdmiFormat;
        target_wire_attr = planPtr->fmtAttr;
        s_activeDvHdmiFormat.store(new_hdmi_fmt, std::memory_order_release);
        break;
      }
      case 2:
      {
        if (CServiceBroker::GetDataCacheCore().GetVideoHdrType() == StreamHdrType::HDR_TYPE_HDR10PLUS)
        {
          aml_hdr10plus_attr_override = true;
          target_wire_attr = ",422,12bit";
        }
        break;
      }
      default:
        return false;
    }

    linux_flag_value = aml_linux_force_422;
    hdr10plus_value = aml_hdr10plus_attr_override;
    linux_flag_changed = (linux_flag_value != prev_linux_flag);
    hdr10plus_changed = (hdr10plus_value != prev_hdr10plus);
    new_override = aml_linux_force_422 || aml_hdr10plus_attr_override;
  }

  if (linux_flag_changed)
  {
    CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422", linux_flag_value);
    logM(LOGINFO, "CSysfsPath(xbmc_aml_linux_force_422, {:d})", linux_flag_value);
  }

  if (hdr10plus_changed)
    logM(LOGINFO, "aml_hdr10plus_attr_override={:d}", hdr10plus_value);

  const bool attr_changed = !target_wire_attr.empty() && (target_wire_attr != prev_wire_attr);
  if (cd_cs_type == 1 && (linux_flag_changed || new_override != prev_override || new_hdmi_fmt != prev_hdmi_fmt || attr_changed))
    logM(LOGINFO, "dv_type={} dv_vp={} linux_flag_value={} hdmi_fmt={}->{} wire_attr=[{}]->[{}]",
         dv_type_value, dv_vp_value, linux_flag_value, prev_hdmi_fmt, new_hdmi_fmt,
         prev_wire_attr, target_wire_attr);

  if (new_override != prev_override || new_hdmi_fmt != prev_hdmi_fmt || attr_changed)
  {
    const auto t_wire = std::chrono::steady_clock::now();
    bool did_wire_work = false;
    logM(LOGINFO,
         "cd_cs_type={} prev_override={} new_override={} linux_flag_value={} "
         "hdr10plus_value={} hdmi_fmt={}->{} target_attr=[{}]",
         cd_cs_type, prev_override, new_override, linux_flag_value, hdr10plus_value,
         prev_hdmi_fmt, new_hdmi_fmt, target_wire_attr);
    if (!target_wire_attr.empty())
    {
      did_wire_work = aml_apply_wire_attr_and_roundtrip(target_wire_attr, __FUNCTION__);
      if (did_wire_work)
      {
        std::lock_guard<std::mutex> cdcs(s_cdCsStateMutex);
        s_lastAppliedWireAttr = target_wire_attr;
      }
    }
    const auto wire_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t_wire).count();
    logM(LOGDEBUG, "aml_kodi_set_cd_cs TIMING: type={} new_override={} prev_override={} did_wire_work={} wire_work={}ms",
         cd_cs_type, new_override, prev_override, did_wire_work, wire_ms);
    return did_wire_work;
  }

  return false;
}

bool aml_kodi_set_cd_cs(int cd_cs_type)
{
  if (cd_cs_type == 2 && aml_dv_hdr_policy_supported() && aml_dv_enabled() &&
      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) == 0)
    return false;
  return aml_kodi_set_cd_cs_impl(cd_cs_type);
}

bool aml_is_force_422_override_active()
{
  return aml_linux_force_422 || aml_hdr10plus_attr_override;
}

std::optional<AmlHdmiFormat> aml_dv_active_hdmi_format()
{
  const int fmt = s_activeDvHdmiFormat.load(std::memory_order_acquire);
  if (fmt == AML_HDMI_FMT_AUTO)
    return std::nullopt;
  return static_cast<AmlHdmiFormat>(fmt);
}


bool aml_dv_player_led_output_active(StreamHdrType hdrType, unsigned int bitDepth)
{
  if (!aml_dv_enabled())
    return false;
  const enum DV_TYPE type = aml_dv_type();
  const unsigned int mode = aml_vs10_by_hdrtype(hdrType, bitDepth);
  if (mode == DOLBY_VISION_OUTPUT_MODE_HDR10)
    return true;
  if ((mode == DOLBY_VISION_OUTPUT_MODE_IPT || mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL) &&
      type == DV_TYPE_PLAYER_LED_LLDV)
    return true;
  if (!aml_is_dv_enable())
    return false;
  const unsigned int live = aml_dv_dolby_vision_mode();
  if (live == DOLBY_VISION_OUTPUT_MODE_HDR10)
    return true;
  return (type == DV_TYPE_PLAYER_LED_LLDV) &&
         (live == DOLBY_VISION_OUTPUT_MODE_IPT || live == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL);
}

bool aml_dv_eotf_override_active()
{
  if (!aml_is_dv_enable())
    return false;
  const unsigned int current_dv_mode = aml_dv_dolby_vision_mode();
  if (current_dv_mode != DOLBY_VISION_OUTPUT_MODE_IPT &&
      current_dv_mode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
    return false;
  // The video processor and VS10 can select a different transport from the saved preference.
  CSysfsPath type{"/sys/module/amdolby_vision/parameters/xbmc_dv_type"};
  const int wireType = type.Exists() ? type.Get<int>().value_or(aml_dv_type()) : aml_dv_type();
  return wireType == DV_TYPE_DISPLAY_LED || wireType == DV_TYPE_PLAYER_LED_LLDV;
}

unsigned int aml_dv_dolby_vision_mode()
{
  CSysfsPath dolby_vision_mode{"/sys/module/amdolby_vision/parameters/dolby_vision_mode"};
  if (dolby_vision_mode.Exists())
    return dolby_vision_mode.Get<unsigned int>().value();
  else
    return DOLBY_VISION_OUTPUT_MODE_BYPASS;
}

static bool aml_has_hdr10_graphics(StreamHdrType hdrType);

static constexpr auto OSD_PQ_BYPASS_PATH = "/sys/module/am_vecm/parameters/osd_pq_bypass";

static bool aml_set_osd_pq_bypass(bool enable)
{
  CSysfsPath bypass{OSD_PQ_BYPASS_PATH};
  if (!bypass.Exists())
  {
    if (enable)
      CLog::Log(LOGERROR, "Missing native PQ OSD control {}", OSD_PQ_BYPASS_PATH);
    return !enable;
  }

  const char value = enable ? 'Y' : 'N';
  const std::string expected(1, value);
  if (bypass.Get<std::string>() == expected)
    return true;
  if (aml_write_hdmi_setting(OSD_PQ_BYPASS_PATH, value) && bypass.Get<std::string>() == expected)
    return true;

  CLog::Log(LOGERROR, "Could not verify {} = {}", OSD_PQ_BYPASS_PATH, value);
  return false;
}

static void aml_apply_pq_output_state(StreamHdrType hdrType, unsigned int bitDepth = 0,
                                      std::optional<unsigned int> overrideMode = std::nullopt)
{
  const bool dvEnabled = aml_is_dv_enable();
  if (!dvEnabled)
    overrideMode = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  if (dvEnabled && CSysfsPath(DV_COMMITTED_MODE_PATH).Exists())
  {
    const int committed = aml_read_committed_dv_output_mode();
    if (committed < 0 || committed >= static_cast<int>(DOLBY_VISION_OUTPUT_MODE_BYPASS))
    {
      // Enable can precede the first Dolby VSYNC, especially at playback startup.
      s_pendingPqOutputState.store(true, std::memory_order_relaxed);
      if (aml_gui_pq_is_final_stage())
        return;
      aml_set_transfer_pq(hdrType, bitDepth, overrideMode);
      return;
    }
  }

  // A DV stream may be playing its HDR10-compatible base layer in Bypass.
  const bool nativePq = !dvEnabled && aml_has_hdr10_graphics(hdrType);
  const bool bypassVerified = aml_set_osd_pq_bypass(nativePq);
  s_pendingPqOutputState.store(!bypassVerified && CSysfsPath(OSD_PQ_BYPASS_PATH).Exists(),
                               std::memory_order_relaxed);
  s_guiPqIsFinalStage.store(nativePq && bypassVerified, std::memory_order_relaxed);
  aml_set_transfer_pq(hdrType, bitDepth, overrideMode);
}

void aml_dv_wait_video_off(int timeout)
{
  // Wait for dv_video_on to unset.
  CSysfsPath dv_video_on{"/sys/class/amdolby_vision/dv_video_on"};
  CSysfsPath dolby_vision_enable{"/sys/module/amdolby_vision/parameters/dolby_vision_enable"};
  if (dv_video_on.Exists())
  {
    CLog::Log(LOGDEBUG, "AMLUtils::{} - DV Video Off - start", __FUNCTION__);
    std::chrono::time_point<std::chrono::system_clock> now(std::chrono::system_clock::now());
    while(true) {
      if (dv_video_on.Get<int>().value() == 0) {
        CLog::Log(LOGDEBUG, "AMLUtils::{} - DV Video Off - done", __FUNCTION__);
        break;
      }
      if (dolby_vision_enable.Exists() &&
          StringUtils::EqualsNoCase(dolby_vision_enable.Get<std::string>().value(), "N")) {
        CLog::Log(LOGDEBUG, "AMLUtils::{} - DV Video Off - skip (engine disabled)", __FUNCTION__);
        break;
      }
      if ((std::chrono::system_clock::now() - now) >= std::chrono::seconds(timeout)) {
        CLog::Log(LOGDEBUG, "AMLUtils::{} - DV Video Off - wait time elapsed", __FUNCTION__);
        break;
      }
      usleep(10000); // wait 10ms
    }
  }
}

static constexpr unsigned int kAmlMpeg2DecControlKeepProgFrame = 0x0040;

static std::optional<unsigned int> aml_read_dec_control(CSysfsPath& path)
{
  const auto raw = path.Get<std::string>();
  if (!raw.has_value())
    return std::nullopt;

  unsigned int value = 0;
  const char* const last = raw->data() + raw->size();
  const auto parsed = std::from_chars(raw->data(), last, value);
  if (parsed.ec != std::errc() || parsed.ptr != last)
    return std::nullopt;

  return value;
}

void aml_set_mpeg2_keep_progressive(bool enable)
{
  CSysfsPath dec_control{"/sys/module/amvdec_mmpeg12/parameters/dec_control"};
  if (!dec_control.Exists())
  {
    logM(LOGWARNING, "mpeg2 keep-progressive {} - dec_control node absent", enable);
    return;
  }

  const auto current = aml_read_dec_control(dec_control);
  if (!current.has_value())
  {
    logM(LOGERROR, "mpeg2 keep-progressive {} - dec_control unreadable, leaving it alone", enable);
    return;
  }

  const unsigned int flags = current.value();
  const unsigned int updated = enable ? (flags | kAmlMpeg2DecControlKeepProgFrame)
                                      : (flags & ~kAmlMpeg2DecControlKeepProgFrame);
  dec_control.Set(updated);

  const auto readback = aml_read_dec_control(dec_control);
  if (!readback.has_value())
  {
    logM(LOGERROR, "mpeg2 keep-progressive {} - dec_control {} -> {} written, readback failed",
         enable, flags, updated);
    return;
  }
  if (readback.value() != updated)
  {
    logM(LOGERROR, "mpeg2 keep-progressive {} - dec_control {} -> {} MISMATCH, readback {}",
         enable, flags, updated, readback.value());
    return;
  }

  logComponentM(LOGDEBUG, LOGVIDEO, "mpeg2 keep-progressive {} - dec_control {} -> {} {}",
                enable, flags, updated, (flags == updated) ? "nochange" : "applied");
}

int aml_blackout_policy(int new_blackout)
{
  CSysfsPath blackout_policy{"/sys/class/video/blackout_policy"};
  if (blackout_policy.Exists())
  {
    int existing_blackout = blackout_policy.Get<int>().value();
    blackout_policy.Set(new_blackout);
    logComponentM(LOGDEBUG, LOGVIDEO, "blackout_policy {} -> {}", existing_blackout, new_blackout);
    return existing_blackout;
  }
  return 0;
}

bool aml_display_support_hdrvivid()
{
  // This capability includes both receiver-mode EDID support and a usable
  // native EMP transmitter. An older kernel must retain conversion fallback.
  const auto caps = CSysfsPath("/sys/class/amhdmitx/amhdmitx0/hdr_cap").Get<std::string>();
  return caps && caps->find("CUVA native RX: 1\n") != std::string::npos;
}

static bool aml_hdrvivid_is_pq(StreamHdrType hdrType)
{
  return hdrType == StreamHdrType::HDR_TYPE_HDR_VIVID &&
         CServiceBroker::GetDataCacheCore().GetVideoColorTransferCharacteristic() == AVCOL_TRC_SMPTE2084;
}

unsigned int aml_vs10_by_hdrtype(StreamHdrType hdrType, unsigned int bitDepth)
{
  unsigned int vs10_mode = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  switch (hdrType)
  {
    case StreamHdrType::HDR_TYPE_NONE:
      if (bitDepth == 10)
        vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);
      else
        vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
      break;
    case StreamHdrType::HDR_TYPE_HDR10:
      vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
      break;
    case StreamHdrType::HDR_TYPE_HDR10PLUS:
      vs10_mode =
          settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS) ==
                  AML_DYN_HDR_DISCARD_METADATA
              ? aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10)
              : aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
      break;
    case StreamHdrType::HDR_TYPE_HDR_VIVID:
      if (aml_dv_hdr_policy_supported())
      {
        const bool pq = aml_hdrvivid_is_pq(hdrType);
        const char* key = pq ? CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ
                             : CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG;
        if (settings()->GetInt(key) == AML_DYN_HDR_DISCARD_METADATA)
          vs10_mode = aml_vs10_by_setting(pq ? CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10
                                            : CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
        else
          vs10_mode = aml_vs10_by_setting(key);
        break;
      }
      if (!settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT) &&
          aml_display_support_hdrvivid())
        break;
      vs10_mode = aml_vs10_by_setting(
          aml_hdrvivid_is_pq(hdrType) ? CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10
                                      : CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
      break;
    case StreamHdrType::HDR_TYPE_HLG:
      vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
      break;
    case StreamHdrType::HDR_TYPE_DOLBYVISION:
      vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
      break;
  }

  return vs10_mode;
}

static void aml_dv_trigger_update_resolution(StreamHdrType hdrType)
{
  auto& components = CServiceBroker::GetAppComponents();
  const auto appPlayer = components.GetComponent<CApplicationPlayer>();
  appPlayer->TriggerUpdateResolutionHdr(hdrType);
}

int aml_get_cpufamily_id()
{
  static int aml_cpufamily_id = -1;
  if (aml_cpufamily_id == -1)
  {
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::regex re(".*: (.*)$");

    for (std::string line; std::getline(cpuinfo, line);)
    {
      if (line.find("Serial") != std::string::npos)
      {
        std::smatch match;

        if (std::regex_match(line, match, re) && match.size() == 2)
        {
          std::ssub_match value = match[1];
          std::string cpu_family = value.str().substr(0, 2);
          aml_cpufamily_id = std::stoi(cpu_family, nullptr, 16);
          break;
        }
      }
    }
  }
  return aml_cpufamily_id;
}

bool aml_display_connected()
{
  CSysfsPath hpd_state{"/sys/class/amhdmitx/amhdmitx0/hpd_state"};
  if (hpd_state.Exists())
    return (hpd_state.Get<int>().value_or(0) == 1);
  return false;
}

bool aml_display_support_4k()
{
  if (!aml_display_connected())
    return false;

  CSysfsPath dispCap{"/sys/class/amhdmitx/amhdmitx0/disp_cap"};
  for (const std::string& mode : StringUtils::Split(dispCap.GetOrDefault<std::string>(), "\n"))
  {
    RESOLUTION_INFO res;
    if (aml_mode_to_resolution(mode.c_str(), res) && res.iScreenWidth >= 3840 &&
        res.iScreenHeight >= 2160 && (res.dwFlags & D3DPRESENTFLAG_PROGRESSIVE))
      return true;
  }

  return false;
}

bool aml_display_support_hdr_pq()
{
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  return hdr_cap.GetOrDefault<std::string>().find("SMPTE ST 2084: 1") != std::string::npos;
}

bool aml_display_support_hdr_hlg()
{
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  return hdr_cap.GetOrDefault<std::string>().find("Hybrid Log-Gamma: 1") != std::string::npos;
}

bool aml_display_support_hdr10plus()
{
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  return hdr_cap.GetOrDefault<std::string>().find("HDR10Plus Supported: 1") != std::string::npos;
}

AMLHdmiAudioCaps aml_get_hdmi_audio_caps()
{
  AMLHdmiAudioCaps caps;

  CSysfsPath aud_cap{"/sys/class/amhdmitx/amhdmitx0/aud_cap"};
  if (!aud_cap.Exists())
    return caps;
  const std::string cap = aud_cap.Get<std::string>().value();
  caps.valid = true;

  auto findLine = [&cap](const char* token) -> std::string {
    const std::size_t tlen = std::char_traits<char>::length(token);
    std::size_t pos = 0;
    while (pos < cap.size())
    {
      const std::size_t eol = cap.find('\n', pos);
      std::string line = cap.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
      const std::size_t nb = line.find_first_not_of(" \t");
      if (nb != std::string::npos && line.compare(nb, tlen, token) == 0)
        return line;
      if (eol == std::string::npos)
        break;
      pos = eol + 1;
    }
    return {};
  };
  auto chanOf = [](const std::string& line) -> int {
    if (line.empty())
      return 0;
    const std::size_t chp = line.find(" ch");
    if (chp == std::string::npos || chp == 0)
      return -1;
    const char d = line[chp - 1];
    return (d >= '0' && d <= '9') ? (d - '0') : -1;
  };

  const std::string pcmLine = findLine("PCM");
  caps.pcm_ch = chanOf(pcmLine);
  caps.pcm_192k = caps.pcm_ch != 0 && pcmLine.find("192") != std::string::npos;
  caps.truehd_ch = chanOf(findLine("MAT,"));
  std::string ddpLine = findLine("Dolby_Digital+");
  if (ddpLine.empty())
    ddpLine = findLine("Dobly_Digital+");
  caps.ddp_ch = chanOf(ddpLine);
  caps.ddp_atmos = caps.ddp_ch != 0 && ddpLine.find("ATMOS") != std::string::npos;
  caps.ac3_ch = chanOf(findLine("AC-3"));
  caps.dtshd_ch = chanOf(findLine("DTS-HD"));
  caps.dts_ch = chanOf(findLine("DTS,"));
  return caps;
}

bool aml_display_support_dv_ll()
{
  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  return dv_cap.GetOrDefault<std::string>().find("LL_YCbCr_422_12BIT") != std::string::npos;
}

int aml_display_dv_ll_rgb_max_bits()
{
  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  if (!dv_cap.Exists())
    return 0;
  const std::string valstr = dv_cap.Get<std::string>().value_or("");
  if (valstr.find("LL_RGB_444_12BIT") != std::string::npos)
    return 12;
  if (valstr.find("LL_RGB_444_10BIT") != std::string::npos)
    return 10;
  return 0;
}

bool aml_display_support_dv_ll_rgb444()
{
  return aml_display_dv_ll_rgb_max_bits() > 0;
}

bool aml_display_support_dv_std()
{
  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  return dv_cap.GetOrDefault<std::string>().find("DV_RGB_444_8BIT") != std::string::npos;
}

bool aml_display_support_dv()
{
  int support_dv = 0;
  CRegExp regexp;
  regexp.RegComp("The Rx don't support DolbyVision");
  std::string valstr;
  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  if (dv_cap.Exists())
  {
    valstr = dv_cap.Get<std::string>().value();
    support_dv = (regexp.RegFind(valstr) >= 0) ? 0 : 1;
  }
  return support_dv;
}

bool aml_display_support_3d()
{
  static int support_3d = -1;

  if (support_3d == -1)
  {
    CSysfsPath amhdmitx0_support_3d{"/sys/class/amhdmitx/amhdmitx0/support_3d"};
    if (amhdmitx0_support_3d.Exists())
      support_3d = amhdmitx0_support_3d.Get<int>().value();
    else
      support_3d = 0;

    CLog::Log(LOGDEBUG, "AMLUtils: display support 3D: {}", bool(!!support_3d));
  }

  return (support_3d == 1);
}

bool aml_display_support_12bit(int force_cs)
{
  CSysfsPath dc_cap{"/sys/class/amhdmitx/amhdmitx0/dc_cap"};
  if (!dc_cap.Exists())
    return false;
  std::string valstr = dc_cap.Get<std::string>().value();
  switch (force_cs)
  {
    case 1: return valstr.find("rgb,12bit") != std::string::npos;
    case 2: return valstr.find("420,12bit") != std::string::npos;
    case 3: return valstr.find("422,12bit") != std::string::npos;
    case 4: return valstr.find("444,12bit") != std::string::npos;
    default: return (valstr.find("444,12bit") != std::string::npos) &&
                    (valstr.find("422,12bit") != std::string::npos);
  }
}

static bool aml_support_vcodec_profile(const char *regex)
{
  int profile = 0;
  CRegExp regexp;
  regexp.RegComp(regex);
  std::string valstr;
  CSysfsPath vcodec_profile{"/sys/class/amstream/vcodec_profile"};
  if (vcodec_profile.Exists())
  {
    valstr = vcodec_profile.Get<std::string>().value();
    profile = (regexp.RegFind(valstr) >= 0) ? 1 : 0;
  }

  return profile;
}

bool aml_support_hevc()
{
  static int has_hevc = -1;

  if (has_hevc == -1)
      has_hevc = aml_support_vcodec_profile("\\bhevc\\b:");

  return (has_hevc == 1);
}

bool aml_support_hevc_4k2k()
{
  static int has_hevc_4k2k = -1;

  if (has_hevc_4k2k == -1)
    has_hevc_4k2k = aml_support_vcodec_profile("\\bhevc\\b:(?!\\;).*(4k|8k)");

  return (has_hevc_4k2k == 1);
}

bool aml_support_hevc_8k4k()
{
  static int has_hevc_8k4k = -1;

  if (has_hevc_8k4k == -1)
    has_hevc_8k4k = aml_support_vcodec_profile("\\bhevc\\b:(?!\\;).*8k");

  return (has_hevc_8k4k == 1);
}

bool aml_support_hevc_10bit()
{
  static int has_hevc_10bit = -1;

  if (has_hevc_10bit == -1)
    has_hevc_10bit = aml_support_vcodec_profile("\\bhevc\\b:(?!\\;).*10bit");

  return (has_hevc_10bit == 1);
}

AML_SUPPORT_H264_4K2K aml_support_h264_4k2k()
{
  static AML_SUPPORT_H264_4K2K has_h264_4k2k = AML_SUPPORT_H264_4K2K_UNINIT;

  if (has_h264_4k2k == AML_SUPPORT_H264_4K2K_UNINIT)
  {
    has_h264_4k2k = AML_NO_H264_4K2K;

    if (aml_support_vcodec_profile("\\bh264\\b:4k"))
      has_h264_4k2k = AML_HAS_H264_4K2K_SAME_PROFILE;
    else if (aml_support_vcodec_profile("\\bh264_4k2k\\b:"))
      has_h264_4k2k = AML_HAS_H264_4K2K;
  }
  return has_h264_4k2k;
}

bool aml_support_vp9()
{
  static int has_vp9 = -1;

  if (has_vp9 == -1)
    has_vp9 = aml_support_vcodec_profile("\\bvp9\\b:(?!\\;).*compressed");

  return (has_vp9 == 1);
}

bool aml_support_av1()
{
  static int has_av1 = -1;

  if (has_av1 == -1)
    has_av1 = aml_support_vcodec_profile("\\bav1\\b:(?!\\;).*compressed");

  return (has_av1 == 1);
}

AmlAvs2Capabilities aml_get_avs2_capabilities()
{
  // amstream_profile emits one "name:flag, flag;" record per line.
  std::ifstream profiles("/sys/class/amstream/vcodec_profile");
  std::string line;
  while (std::getline(profiles, line))
  {
    const auto end = line.find(';');
    if (!StringUtils::StartsWith(line, "avs2:") || end == std::string::npos)
      continue;

    AmlAvs2Capabilities caps{1920, 1088, 8};
    for (auto flag : StringUtils::Split(line.substr(5, end - 5), ','))
    {
      StringUtils::Trim(flag);
      if (flag == "8k")
      {
        caps.maxWidth = 8192;
        caps.maxHeight = 4608;
      }
      else if (flag == "4k" && caps.maxWidth < 4096)
      {
        caps.maxWidth = 4096;
        caps.maxHeight = 2304;
      }
      else if (flag == "10bit")
        caps.maxBitDepth = 10;
    }
    return caps;
  }
  return {};
}

AmlAvsCapabilities aml_get_avs_capabilities()
{
  AmlAvsCapabilities caps{};
  std::ifstream profiles("/sys/class/amstream/vcodec_profile");
  std::string line;
  while (std::getline(profiles, line))
  {
    const auto end = line.find(';');
    if (end == std::string::npos)
      continue;
    if (StringUtils::StartsWith(line, "avs:"))
    {
      caps.single = true;
      for (auto flag : StringUtils::Split(line.substr(4, end - 4), ','))
      {
        StringUtils::Trim(flag);
        if (flag == "avs+")
          caps.singlePlus = true;
      }
    }
    else if (StringUtils::StartsWith(line, "mavs:"))
    {
      caps.multi = true;
      for (auto flag : StringUtils::Split(line.substr(5, end - 5), ','))
      {
        StringUtils::Trim(flag);
        if (flag == "mavs+" || flag == "avs+")
          caps.multiPlus = true;
      }
    }
  }
  return caps;
}

bool aml_support_dolby_vision()
{
  static int support_dv = -1;

  if (support_dv == -1)
  {
    CSysfsPath support_info{"/sys/class/amdolby_vision/support_info"};
    support_dv = 0;
    if (support_info.Exists())
    {
      support_dv = (int)((support_info.Get<int>().value() & 7) == 7);
      if (support_dv == 1) {
        CSysfsPath ko_info{"/sys/class/amdolby_vision/ko_info"};
        if (ko_info.Exists())
          CLog::Log(LOGDEBUG, "Amlogic Dolby Vision info: {}", ko_info.Get<std::string>().value().c_str());
      }
    }
  }

  return (support_dv == 1);
}

bool aml_dolby_vision_enabled()
{
  static int dv_enabled = -1;
  bool dv_user_enabled(aml_dv_mode() != DV_MODE_OFF);

  if (dv_enabled == -1)
    dv_enabled = (!!aml_support_dolby_vision());

  return ((dv_enabled && !!dv_user_enabled) == 1);
}

std::string aml_dv_output_mode_to_string(unsigned int mode)
{
  std::string mode_string = "Unknown";
  switch (mode) {
    case DOLBY_VISION_OUTPUT_MODE_IPT:
      mode_string = "0-IPT";
      break;
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      mode_string = "1-IPT Tunnel";
      break;
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
      mode_string = "2-HDR10";
      break;
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
      mode_string = "3-SDR10";
      break;
    case DOLBY_VISION_OUTPUT_MODE_BYPASS:
      mode_string = "5-Bypass";
      break;
  }
  return mode_string;
}

std::string aml_dv_mode_to_string(enum DV_MODE mode)
{
  std::string mode_string = "Unknown";
  switch (mode) {
    case DV_MODE::DV_MODE_ON:
      mode_string = "0-On";
      break;
    case DV_MODE::DV_MODE_ON_DEMAND:
      mode_string = "1-On Demand";
      break;
    case DV_MODE::DV_MODE_OFF:
      mode_string = "2-Off";
      break;
  }
  return mode_string;
}

std::string aml_dv_gui_mode_to_string(enum DV_GUI_MODE mode)
{
  switch (mode)
  {
    case DV_GUI_SDR:
      return "0-SDR";
    case DV_GUI_HDR10:
      return "1-HDR10";
    case DV_GUI_DV:
      return "2-DV";
    default:
      return "Unknown";
  }
}

std::string aml_dv_type_to_string(enum DV_TYPE type)
{
  std::string type_string = "Unknown";
  switch (type) {
    case DV_TYPE::DV_TYPE_DISPLAY_LED:
      type_string = "0-Display Led (DV-Std)";
      break;
    case DV_TYPE::DV_TYPE_PLAYER_LED_LLDV:
      type_string = "1-Player Led (DV-LL)";
      break;
    case DV_TYPE::DV_TYPE_PLAYER_LED_HDR:
      type_string = "2-Player Led (HDR)";
      break;
    case DV_TYPE::DV_TYPE_VS10_ONLY:
      type_string = "3-VS10 Only";
      break;
    case DV_TYPE::DV_TYPE_PLAYER_LED_HDR2:
      type_string = "4-Player Led (HDR2)";
      break;
  }
  return type_string;
}

void aml_apply_hdr10_overrides()
{
  const bool limiter = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_LIMITER);
  const int max_lum = limiter ? settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_LUMINANCE) : 0;
  const int max_cll = limiter ? settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_CLL) : 0;
  CSysfsPath("/sys/module/hdmitx20/parameters/xbmc_hdr10_max_lum_override", static_cast<unsigned int>(max_lum));
  CSysfsPath("/sys/module/hdmitx20/parameters/xbmc_hdr10_max_cll_override", static_cast<unsigned int>(max_cll));
  CServiceBroker::GetDataCacheCore().SetHdr10Overrides(static_cast<uint32_t>(max_lum),
                                                       static_cast<uint32_t>(max_cll));
  logComponentM(LOGDEBUG, LOGVIDEO, "aml_apply_hdr10_overrides: max_lum={} max_cll={}",
                max_lum, max_cll);
}

bool aml_dv_vs10_converting()
{
  return vs10_conversion.load(std::memory_order_relaxed);
}

static bool aml_vs10_output_converts_stream(StreamHdrType hdrType, unsigned int outputMode)
{
  return (outputMode != DOLBY_VISION_OUTPUT_MODE_BYPASS) &&
         ((hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION) ||
          (outputMode == DOLBY_VISION_OUTPUT_MODE_SDR10) ||
          (outputMode == DOLBY_VISION_OUTPUT_MODE_HDR10));
}

bool aml_dv_refresh_vs10_converting(StreamHdrType hdrType, unsigned int bitDepth)
{
  const bool converting = aml_vs10_output_converts_stream(hdrType, aml_vs10_by_hdrtype(hdrType, bitDepth));
  vs10_conversion = converting;
  return converting;
}

bool aml_dv_vsvdb_v1_enabled()
{
  return CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_dvVsvdbV1Enabled;
}

void aml_dv_write_vsvdb_policy()
{
  CSysfsPath xbmc_dv_vsvdb_v1{"/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_v1"};
  if (xbmc_dv_vsvdb_v1.Exists())
    xbmc_dv_vsvdb_v1.Set(aml_dv_vsvdb_v1_enabled());
  else
    logM(LOGERROR, "aml_dv_write_vsvdb_policy: xbmc_dv_vsvdb_v1 is missing, the kernel VSVDB policy is unmanaged");
}

static void aml_dv_write_vsvdb(const std::string& payload, bool inject)
{
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_payload", payload);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject", inject);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject_num", 0);
}

static void aml_apply_vp_display_profile()
{
  aml_dv_write_vsvdb("27FE012E5699AA",
                     settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT));
  aml_dv_clear_color_profile();
}

static void aml_apply_display_profile(const AmlDisplayProfileConfig& profile,
                                      const std::array<double, 6>& prim,
                                      unsigned int outputMode, DV_TYPE type, int sourceMaxPq)
{
  const auto mode = aml_display_profile_mode(outputMode, type);
  const bool inject = mode != AmlDisplayProfileMode::DV || profile.overrideEnabled;
  aml_dv_write_vsvdb(aml_build_vsvdb_payload_for_profile(profile, prim, mode, type, sourceMaxPq), inject);
  if (mode != AmlDisplayProfileMode::DV || (type == DV_TYPE_PLAYER_LED_LLDV && profile.overrideEnabled))
    aml_dv_push_color_profile(mode, profile, prim, outputMode == DOLBY_VISION_OUTPUT_MODE_HDR10);
  else
    aml_dv_clear_color_profile();

  if (mode == AmlDisplayProfileMode::SDR && !aml_dv_bdj_overlay_visible())
    aml_dv_set_osd_max(std::clamp(profile.sdrOsdNits, 20, aml_sdr_osd_limit_nits(profile.maxLumNits)));
}

void aml_dv_queue_profile_refresh(AmlDisplayProfileMode mode)
{
  s_dirtyDisplayProfiles.fetch_or(1u << static_cast<unsigned int>(mode));
}

void aml_dv_process_profile_refresh()
{
  if (!s_dirtyDisplayProfiles.load())
    return;
  // A setting callback may still hold its settings lock, or a stream may be
  // switching. Apply on the GUI tick once the active output is stable.
  CDVCoreGuard lock(__FUNCTION__, CDVCoreGuard::Acquire::TryOnce);
  if (!lock.Owns())
    return;
  const unsigned int dirty = s_dirtyDisplayProfiles.exchange(0);
  if (!aml_is_dv_enable() || aml_dv_active_video_processor_mode() != 0)
    return;
  const auto output = aml_dv_dolby_vision_mode();
  const auto liveType = CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_type").Get<int>();
  if (output == DOLBY_VISION_OUTPUT_MODE_BYPASS || !liveType)
    return;
  const auto type = static_cast<DV_TYPE>(*liveType);
  const auto mode = aml_display_profile_mode(output, type);
  if (!(dirty & (1u << static_cast<unsigned int>(mode))) ||
      (mode == AmlDisplayProfileMode::DV && type == DV_TYPE_DISPLAY_LED))
    return;

  std::array<double, 6> prim;
  const auto profile = aml_dv_playback_active()
                           ? aml_current_display_profile(mode, type, &prim)
                           : aml_current_desktop_display_profile(mode, type, &prim);
  const int sourceMaxPq = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata().source_max_pq;
  aml_apply_display_profile(profile, prim, output, type, sourceMaxPq);

  // Apply WirePlan in strict order: LLDV policy/VSIF tunnel first, then HDMI attr+modeset, then re-emit InfoFrame.
  const RESOLUTION_INFO curRes = CDisplaySettings::GetInstance().GetResolutionInfo(
      CDisplaySettings::GetInstance().GetCurrentResolution());
  const AmlHdmiWirePlan plan = aml_resolve_hdmi_wire_plan(
      curRes, {}, output, type, 0, profile.hdmiFormat, false);
  aml_apply_lldv_policy_regs(type, 0, plan.useLldvRgb444);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_deep_color", plan.coreDeepColor12);
  if (output == DOLBY_VISION_OUTPUT_MODE_IPT || output == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
    aml_dv_toggle_frame(output, true);
  if (aml_kodi_set_cd_cs_impl(1, type, 0, output, profile.hdmiFormat, &plan))
    aml_dv_toggle_frame(output, true);
}

struct AmlDvRuntimePlan
{
  unsigned int sourceOutputMode{DOLBY_VISION_OUTPUT_MODE_BYPASS};
  unsigned int dvVp{0};
  DV_TYPE dvType{DV_TYPE_DISPLAY_LED};
  unsigned int requestedMode{DOLBY_VISION_OUTPUT_MODE_BYPASS};
  unsigned int effectiveMode{DOLBY_VISION_OUTPUT_MODE_BYPASS};
  bool vpAutoEngaged{false};
  AmlDisplayProfileMode profileMode{AmlDisplayProfileMode::DV};
  AmlDisplayProfileConfig profile;
  std::array<double, 6> primaries{};
  AmlHdmiWirePlan wirePlan;
};

struct AmlVs10LiveRequest
{
  AmlVs10Action action;
  StreamHdrType hdrType;
  std::optional<DV_TYPE> nativeDvType;
  unsigned int originalVp;
};

static DV_TYPE aml_dv_type_for_vp(unsigned int vp)
{
  if (vp == 1)
    return DV_TYPE_PLAYER_LED_HDR;
  if (vp == 2)
    return DV_TYPE_PLAYER_LED_HDR2;
  return DV_TYPE_PLAYER_LED_LLDV;
}

static unsigned int aml_dv_vp_for_timing(unsigned int vp, bool is4k5060)
{
  if (is4k5060 && (vp == 4 || vp == 5))
    return vp + 2;
  return vp;
}

static bool aml_dv_vp_auto_meets_peak(int sourceMaxPq, int displayPeakNits)
{
  return sourceMaxPq > 0 && displayPeakNits >= max_pq_to_nits(sourceMaxPq);
}

static unsigned int aml_dv_vp_tone_mapping(unsigned int vp, unsigned int sourceProfile)
{
  if (vp == 5 || vp == 7)
    return 2;
  if (vp != 0 && sourceProfile == 5)
    return 3;
  return 4;
}

static AmlDvRuntimePlan aml_resolve_dv_runtime_plan(unsigned int mode,
                                                    bool isDvSource,
                                                    bool isVs10Conversion,
                                                    int sourceMaxPq,
                                                    const RESOLUTION_INFO& targetRes,
                                                    const std::string& targetMode,
                                                    bool forPlayback,
                                                    const AmlVs10LiveRequest* liveRequest = nullptr,
                                                    bool suppressVpAutoHdr10 = false)
{
  AmlDvRuntimePlan out;
  out.sourceOutputMode = mode;
  out.dvType = aml_dv_type();
  if (liveRequest && mode == DOLBY_VISION_OUTPUT_MODE_IPT && liveRequest->nativeDvType)
    out.dvType = *liveRequest->nativeDvType;
  out.profileMode = aml_display_profile_mode(mode, out.dvType);
  out.profile = forPlayback
                    ? aml_current_display_profile(out.profileMode, out.dvType, &out.primaries)
                    : aml_current_desktop_display_profile(out.profileMode, out.dvType, &out.primaries);

  bool dvTypeVpAuto = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO);
  const auto desktopPreview = aml_dv_get_desktop_preview();
  out.dvVp = desktopPreview
                 ? static_cast<unsigned int>(desktopPreview->vp)
                 : static_cast<unsigned int>(
                       settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR));
  if (liveRequest && mode == DOLBY_VISION_OUTPUT_MODE_IPT)
    out.dvVp = liveRequest->action == AmlVs10Action::Original ? liveRequest->originalVp : 0;

  const bool canVpAutoLldv =
      (mode == DOLBY_VISION_OUTPUT_MODE_IPT) && !isVs10Conversion &&
      (out.dvType == DV_TYPE_PLAYER_LED_LLDV);
  const bool canVpAutoDvHdr10 =
      (mode == DOLBY_VISION_OUTPUT_MODE_HDR10) && isDvSource && !suppressVpAutoHdr10;

  if ((out.dvVp != 0) || (!canVpAutoLldv && !canVpAutoDvHdr10) ||
      !aml_dv_vp_auto_meets_peak(sourceMaxPq, out.profile.maxLumNits))
    dvTypeVpAuto = false;

  if (dvTypeVpAuto)
  {
    out.vpAutoEngaged = true;
    if (canVpAutoDvHdr10)
    {
      out.dvVp = (out.profile.hdmiFormat == AML_HDMI_FMT_422_12BIT) ? 2 : 1;
      mode = DOLBY_VISION_OUTPUT_MODE_IPT;
    }
    else
    {
      out.dvVp = 3;
    }
  }

  const bool isTarget4k5060 =
      !targetMode.empty() ? aml_mode_is_4k_50_60(targetRes, targetMode) : kernel_display_is_4k_50_60();
  out.dvVp = aml_dv_vp_for_timing(out.dvVp, isTarget4k5060);

  if (isVs10Conversion && (out.dvVp != 0) && !out.vpAutoEngaged)
  {
    switch (out.dvVp)
    {
      case 1: out.dvType = DV_TYPE_PLAYER_LED_HDR; break;
      case 2: out.dvType = DV_TYPE_PLAYER_LED_HDR2; break;
      case 3:
      case 4:
      case 6: out.dvType = DV_TYPE_PLAYER_LED_LLDV; break;
      default: break;
    }
    out.dvVp = 0;
  }

  if (out.dvVp != 0)
    out.dvType = aml_dv_type_for_vp(out.dvVp);

  const auto finalProfileMode = aml_display_profile_mode(mode, out.dvType);
  if (finalProfileMode != out.profileMode)
  {
    out.profileMode = finalProfileMode;
    out.profile = forPlayback
                      ? aml_current_display_profile(out.profileMode, out.dvType, &out.primaries)
                      : aml_current_desktop_display_profile(out.profileMode, out.dvType, &out.primaries);
  }

  out.requestedMode = mode;
  out.effectiveMode =
      (mode == DOLBY_VISION_OUTPUT_MODE_IPT && out.dvType == DV_TYPE_DISPLAY_LED)
          ? DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL
          : mode;
  out.wirePlan = aml_resolve_hdmi_wire_plan(
      targetRes, targetMode, out.effectiveMode, out.dvType, out.dvVp, out.profile.hdmiFormat, false);
  return out;
}

static bool aml_dv_send_hdr_policy(const amdv_hdr_policy_config& config)
{
  const int fd = aml_dv_ioctl_device();
  return fd >= 0 && ioctl(fd, AMDV_IOC_SET_HDR_POLICY, &config) == 0;
}

static bool aml_dv_set_session_policy(uint32_t cookie,
                                      uint8_t action,
                                      uint8_t sourceFormats,
                                      uint16_t sourceMaxPq)
{
  const auto s = settings();
  if (!s || !aml_dv_enabled())
    return false;

  const auto target = [&s](const char* setting, int max = AMDV_TARGET_ORIGINAL)
  {
    return static_cast<uint8_t>(std::clamp(s->GetInt(setting), 0, max));
  };
  const uint16_t policyCaps = aml_dv_hdr_policy_capabilities().value_or(0);
  const bool discardSupported = (policyCaps & 1U) != 0;
  const auto dynamicTarget = [&s, &target, discardSupported](const char* setting)
  {
    if (s->GetInt(setting) == AML_DYN_HDR_DISCARD_METADATA)
      return static_cast<uint8_t>(discardSupported ? AML_DYN_HDR_DISCARD_METADATA
                                                   : AMDV_TARGET_ORIGINAL);
    return target(setting);
  };
  amdv_hdr_policy_config policy{};
  policy.version = AMDV_HDR_POLICY_VERSION;
  policy.flags = AMDV_POLICY_F_UPDATE_TARGETS | AMDV_POLICY_F_UPDATE_PRIORITY |
                 AMDV_POLICY_F_UPDATE_PEAK_SRC | AMDV_POLICY_F_UPDATE_OVERRIDE |
                 AMDV_POLICY_F_UPDATE_L1_MODE | AMDV_POLICY_F_UPDATE_RX_CAPS |
                 AMDV_POLICY_F_PREPARE_WIRE;
#ifdef AMDV_POLICY_F_UPDATE_SOURCE
  policy.flags |= AMDV_POLICY_F_UPDATE_SOURCE;
  policy.source_formats = sourceFormats & 7u;
#else
  (void)sourceFormats;
#endif
  policy.session_cookie = cookie;
  policy.target_sdr8 = target(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
  policy.target_sdr10 = target(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);
  policy.target_hdr10 = target(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
  policy.target_hdr10plus = dynamicTarget(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
  policy.target_hlg = target(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
  policy.target_dv = target(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
  policy.target_vivid_pq = dynamicTarget(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ);
  policy.target_vivid_hlg = dynamicTarget(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG);
  policy.priority1 = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_1),
                               1, 3);
  policy.priority2 = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_2),
                               1, 3);
  if (policy.priority1 == policy.priority2)
    policy.priority2 = policy.priority1 == AMDV_DYN_FMT_DOVI ? AMDV_DYN_FMT_HDR10PLUS
                                                             : AMDV_DYN_FMT_DOVI;
  policy.hdr10plus_peak_source =
      target(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE, 4);
  policy.action_override = action;
  policy.hdr10_dynamic_l1 =
      s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1) &&
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) == 0;

#ifdef AMDV_POLICY_F_UPDATE_VP_AUTO
  if (policyCaps & AMDV_HDR_POLICY_CAP_VP_AUTO)
  {
    policy.flags |= AMDV_POLICY_F_UPDATE_VP_AUTO;
    if (sourceMaxPq && s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO) &&
        s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) == 0)
    {
      const auto lldv =
          aml_current_display_profile(AmlDisplayProfileMode::DV, DV_TYPE_PLAYER_LED_LLDV);
      const auto hdr10 = aml_current_display_profile(AmlDisplayProfileMode::HDR, aml_dv_type());
      if (aml_dv_vp_auto_meets_peak(sourceMaxPq, lldv.maxLumNits))
        policy.vp_auto |= AMDV_VP_AUTO_LLDV;
      if (aml_dv_vp_auto_meets_peak(sourceMaxPq, hdr10.maxLumNits))
        policy.vp_auto |= hdr10.hdmiFormat == AML_HDMI_FMT_422_12BIT ? AMDV_VP_AUTO_HDR10_VP2
                                                                  : AMDV_VP_AUTO_HDR10_VP1;
    }
  }
#else
  (void)sourceMaxPq;
#endif

  if (aml_display_support_dv_std())
    policy.rx_caps |= AMDV_RX_CAP_DV_STD;
  if (aml_display_support_dv_ll())
    policy.rx_caps |= AMDV_RX_CAP_DV_LL;
  // The output preference picks a real Dolby transport; native input and an
  // explicit OSD DV conversion then agree on Standard DV versus LLDV.
  if ((policy.rx_caps & (AMDV_RX_CAP_DV_STD | AMDV_RX_CAP_DV_LL)) ==
      (AMDV_RX_CAP_DV_STD | AMDV_RX_CAP_DV_LL))
    policy.rx_caps &= ~(aml_dv_type() == DV_TYPE_DISPLAY_LED ? AMDV_RX_CAP_DV_LL
                                                          : AMDV_RX_CAP_DV_STD);
  if (aml_display_support_hdr_pq())
    policy.rx_caps |= AMDV_RX_CAP_HDR_PQ;
  if (CServiceBroker::GetWinSystem()->GetDisplayHDRCapabilities().SupportsHLG())
    policy.rx_caps |= AMDV_RX_CAP_HLG;
  if (aml_display_support_hdr10plus())
    policy.rx_caps |= AMDV_RX_CAP_HDR10PLUS;
  if (aml_display_support_hdrvivid())
    policy.rx_caps |= AMDV_RX_CAP_VIVID;
  return aml_dv_send_hdr_policy(policy);
}

bool aml_dv_hdr_session_start(uint32_t cookie,
                             uint8_t sourceFormats,
                             uint32_t previousCookie,
                             uint16_t sourceMaxPq,
                             uint8_t sourceDvProfile)
{
  if (!cookie || !aml_dv_hdr_policy_supported())
    return false;

  std::lock_guard<std::recursive_mutex> settingsLock(aml_settings_commit_mutex());
  std::lock_guard<std::mutex> lock(s_hdrPolicyMutex);
  const bool samePlayback = previousCookie &&
                            previousCookie == s_hdrPolicyCookie.load(std::memory_order_relaxed);
  const uint8_t action = samePlayback ? s_hdrPolicyOverride
                                      : static_cast<uint8_t>(AMDV_VS10_OVERRIDE_NONE);
  const unsigned int inputs = s_hdrPolicyInputs.load(std::memory_order_acquire);
  if (samePlayback)
    sourceFormats |= s_hdrPolicyDetectedFormats;
  if (!aml_dv_set_session_policy(cookie, action, sourceFormats, sourceMaxPq))
    return false;
  s_hdrPolicyOverride = action;
  s_hdrPolicyDetectedFormats = sourceFormats;
  s_hdrPolicySourceMaxPq = sourceMaxPq;
  s_hdrPolicyDoviProfile = sourceDvProfile;
  s_hdrPolicyState = {};
  s_hdrPolicyAppliedInputs.store(inputs, std::memory_order_release);
  s_hdrPolicyCookie.store(cookie, std::memory_order_release);
  return true;
}

void aml_dv_hdr_session_end(uint32_t cookie)
{
  if (!cookie)
    return;

  std::lock_guard<std::mutex> lock(s_hdrPolicyMutex);
  amdv_hdr_policy_config policy{};
  policy.version = AMDV_HDR_POLICY_VERSION;
  policy.flags = AMDV_POLICY_F_RELEASE;
  policy.session_cookie = cookie;
  aml_dv_send_hdr_policy(policy);
  if (cookie == s_hdrPolicyCookie.load(std::memory_order_relaxed))
  {
    s_hdrPolicyCookie.store(0, std::memory_order_release);
    s_hdrPolicyOverride = AMDV_VS10_OVERRIDE_NONE;
    s_hdrPolicyState = {};
    s_hdrPolicyDetectedFormats = 0;
    s_hdrPolicySourceMaxPq = 0;
    s_hdrPolicyDoviProfile = 0;
  }
}

static bool aml_dv_hdr_policy_needs_refresh()
{
  return s_hdrPolicyAppliedInputs.load(std::memory_order_acquire) !=
         s_hdrPolicyInputs.load(std::memory_order_acquire);
}

static bool aml_dv_refresh_hdr_policy_locked()
{
  const uint32_t cookie = s_hdrPolicyCookie.load(std::memory_order_relaxed);
  const unsigned int inputs = s_hdrPolicyInputs.load(std::memory_order_acquire);
  if (!cookie || !aml_dv_set_session_policy(cookie, s_hdrPolicyOverride, s_hdrPolicyDetectedFormats,
                                            s_hdrPolicySourceMaxPq))
    return false;
  s_hdrPolicyAppliedInputs.store(inputs, std::memory_order_release);
  return true;
}

void aml_dv_refresh_hdr_policy()
{
  std::lock_guard<std::recursive_mutex> settingsLock(aml_settings_commit_mutex());
  std::lock_guard<std::mutex> lock(s_hdrPolicyMutex);
  aml_dv_refresh_hdr_policy_locked();
}

static bool aml_dv_update_disc_vsif_hold(unsigned int mode)
{
  return !s_dvDiscSession.load(std::memory_order_acquire) ||
         aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/dolby_vision_vsif_hold",
                                aml_is_ipt_output(mode) ? 'Y' : 'N');
}

static constexpr auto DV_HDR10_OVER_IPT_PATH =
    "/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll";
static void aml_dv_publish_vs10_output(bool explicitVpHdr10);

#ifndef AMDV_HDR_WIRE_F_REPLAY
#define AMDV_HDR_WIRE_F_REPLAY (1U << 4)
#endif

static int aml_dv_ack_hdr_wire(amdv_hdr_wire_request req, uint8_t decision)
{
  req.flags = decision;
  const int fd = aml_dv_ioctl_device();
  if (fd < 0)
    return -ENODEV;
  return ioctl(fd, AMDV_IOC_ACK_HDR_WIRE, &req) == 0 ? 0 : -errno;
}

static std::optional<amdv_hdr_wire_request> aml_dv_native_hdr_wire_request()
{
  const uint32_t cookie = s_hdrPolicyCookie.load(std::memory_order_acquire);
  if (!cookie)
    return std::nullopt;
  const int fd = aml_dv_ioctl_device();
  amdv_hdr_wire_request req{};
  if (fd < 0 || ioctl(fd, AMDV_IOC_GET_HDR_WIRE, &req) != 0 ||
      req.version != AMDV_HDR_WIRE_VERSION || req.session_cookie != cookie ||
      req.mode != AMDV_TARGET_ORIGINAL || !(req.flags & AMDV_HDR_WIRE_F_APPROVED))
    return std::nullopt;
  return req;
}

static AmlHdmiWirePlan aml_resolve_native_hdr10plus_wire_plan(const std::string& mode)
{
  AmlHdmiWirePlan plan;
  for (const char* cs : {"444", "420", "rgb"})
  {
    if (kernel_supports_hdmi_fmt(mode, cs, "10bit"))
    {
      plan.fmtAttr = std::string(",") + cs + ",10bit";
      plan.verified = true;
      break;
    }
  }
  return plan;
}

static StreamHdrType aml_dv_wire_source(const amdv_hdr_wire_request& req)
{
  if (req.family == AMDV_DYN_FMT_DOVI)
    return StreamHdrType::HDR_TYPE_DOLBYVISION;
  if (req.family == AMDV_DYN_FMT_HDR10PLUS)
    return StreamHdrType::HDR_TYPE_HDR10PLUS;
  if (req.family == AMDV_DYN_FMT_VIVID)
    return StreamHdrType::HDR_TYPE_HDR_VIVID;
  if (req.transfer == 16)
    return StreamHdrType::HDR_TYPE_HDR10;
  if (req.transfer == 18)
    return StreamHdrType::HDR_TYPE_HLG;
  return StreamHdrType::HDR_TYPE_NONE;
}

static bool aml_hdr_wire_attr_matches(const AmlHdmiTxWireState& tx,
                                      const AmlHdmiWirePlan& plan,
                                      unsigned int mode)
{
  const auto fields = StringUtils::Split(plan.fmtAttr, ',');
  if (fields.size() != 3)
    return false;
  const auto& space = fields[1];
  const auto& depth = fields[2];
  // The Dolby RGB tunnel is packed as YUV444 in the TX video sampler.
  const bool rgbTunnel = mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
                         (mode == DOLBY_VISION_OUTPUT_MODE_IPT && plan.useLldvRgb444);
  const bool tunnelPacking = rgbTunnel && tx.dvTransport > 0 &&
                             tx.dvTransport == tx.appliedDvTransport &&
                             (tx.colourSpace == "RGB" || tx.colourSpace == "YUV444") &&
                             tx.physicalColourSpace == "YUV444";
  const bool spaceMatches = space.empty() ||
      (space == "rgb" ? tx.physicalColourSpace == "RGB" || tunnelPacking
                       : tx.physicalColourSpace == "YUV" + space);
  return spaceMatches &&
         (depth == "8bit" ? tx.physicalColourDepth == "8-bit"
                          : depth == "10bit" ? tx.physicalColourDepth == "10-bit"
                                             : depth == "12bit" && tx.physicalColourDepth == "12-bit");
}

struct PreparedWire
{
  amdv_hdr_wire_request request{};
  AmlHdmiTxWireState tx;
  AmlHdmiWirePlan plan;
  int64_t approvedAt{0};
  std::optional<int64_t> attemptedAt;
  std::optional<int64_t> nativeReloadAt;
  std::optional<int64_t> verificationAt;
  int64_t nextVerification{0};
  bool reloaded{false};
  bool committed{false};
  bool core2Synced{false};
  bool published{false};
  bool candidateWaitLogged{false};
  bool commitWaitLogged{false};
  bool nativeWarningLogged{false};
};

static bool aml_hdr_wire_same_request(const amdv_hdr_wire_request& a,
                                      const amdv_hdr_wire_request& b)
{
  constexpr unsigned int identityFlags = AMDV_HDR_WIRE_F_HDR10PLUS | AMDV_HDR_WIRE_VP_MASK;
  return a.token && a.token == b.token && a.session_cookie == b.session_cookie &&
         a.session_epoch == b.session_epoch && a.policy_generation == b.policy_generation &&
         a.mode == b.mode && a.family == b.family && a.transfer == b.transfer &&
         (a.flags & identityFlags) == (b.flags & identityFlags);
}

static bool aml_dv_get_hdr_wire(int fd, uint32_t cookie, amdv_hdr_wire_request& req)
{
  return fd >= 0 && ioctl(fd, AMDV_IOC_GET_HDR_WIRE, &req) == 0 &&
         req.version == AMDV_HDR_WIRE_VERSION && req.session_cookie == cookie && req.token &&
         req.mode <= AMDV_TARGET_ORIGINAL;
}

static const char* aml_hdr_wire_signal_failure(const AmlHdmiTxWireState& tx,
                                               const AmlHdmiWirePlan& plan,
                                               unsigned int mode,
                                               unsigned int engineMode)
{
  const bool dvSignal = tx.eotf == "DV-Std" || tx.eotf == "DV-LL";
  const bool native = mode == DOLBY_VISION_OUTPUT_MODE_BYPASS;
  const bool ipt = aml_is_ipt_output(mode);
  if (ipt ? tx.dvTransport <= 0 ||
                tx.eotf != (mode == DOLBY_VISION_OUTPUT_MODE_IPT ? "DV-LL" : "DV-Std")
          : tx.dvTransport != 0 || dvSignal)
    return "eotf";
  if (!native && !ipt && tx.eotf != (mode == DOLBY_VISION_OUTPUT_MODE_HDR10 ? "HDR10" : "SDR"))
    return "eotf";

  if (!aml_hdr_wire_attr_matches(tx, plan, mode) || tx.appliedDvTransport != tx.dvTransport ||
      (native ? tx.dvEnabled : !aml_tx_matches_wire_plan(tx, engineMode, plan, tx.edidGen,
                                                        {}, -1, mode)))
    return "signal";

  return nullptr;
}

void aml_dv_service_hdr_route()
{
  constexpr int64_t waitMs = 1600;
  const uint32_t cookie = s_hdrPolicyCookie.load(std::memory_order_acquire);
  if (!cookie)
    return;

  if (aml_dv_hdr_policy_needs_refresh())
  {
    std::unique_lock<std::recursive_mutex> settingsLock(aml_settings_commit_mutex(), std::try_to_lock);
    if (!settingsLock.owns_lock())
      return;
    std::unique_lock<std::mutex> policyLock(s_hdrPolicyMutex, std::try_to_lock);
    if (!policyLock.owns_lock() ||
        (aml_dv_hdr_policy_needs_refresh() && !aml_dv_refresh_hdr_policy_locked()))
      return;
  }

  CDVCoreGuard core(__FUNCTION__, CDVCoreGuard::Acquire::TryOnce);
  if (!core.Owns() || cookie != s_hdrPolicyCookie.load(std::memory_order_acquire))
    return;

  struct WirePoll
  {
    uint32_t pollCookie{0};
    int64_t nextCheck{0};

    bool PollDue(uint32_t cookie, int64_t now) const
    {
      return cookie != pollCookie || now >= nextCheck;
    }
    void PollComplete(uint32_t cookie, int64_t now)
    {
      pollCookie = cookie;
      nextCheck = now + 25;
    }
  };
  static WirePoll poll;
  const int64_t now = aml_steady_ms();
  if (!poll.PollDue(cookie, now))
    return;

  const int fd = aml_dv_ioctl_device();
  amdv_hdr_wire_request req{};
  if (!aml_dv_get_hdr_wire(fd, cookie, req))
  {
    if (req.version == AMDV_HDR_WIRE_VERSION)
      poll.PollComplete(cookie, now);
    return;
  }

  static PreparedWire prepared;
  static PreparedWire lastCommitted;
  static amdv_hdr_wire_request lastStaleAck{};
  static amdv_hdr_wire_request lastRestored{};
  const bool current = aml_hdr_wire_same_request(req, prepared.request);
  const bool approved = (req.flags & AMDV_HDR_WIRE_F_APPROVED) != 0;
  const bool committed = (req.flags & AMDV_HDR_WIRE_F_COMMITTED) != 0;
  const bool attempted = (req.flags & AMDV_HDR_WIRE_F_ATTEMPTED) != 0;
  if (current && committed && now < prepared.nextVerification)
  {
    poll.PollComplete(cookie, now);
    return;
  }

  CAmlHdmiWireGuard guard(__FUNCTION__, CAmlHdmiWireGuard::Acquire::TryOnce);
  if (!guard.Serialised())
    return;
  const auto tx = aml_read_hdmi_tx_wire_state();
  if (!tx.valid || tx.curVic <= 0 || tx.modeName.empty() ||
      (aml_has_frac_rate_policy() && tx.fracRatePolicy < 0) || aml_dv_hdr_policy_needs_refresh())
    return;

  const int64_t sampleTime = aml_steady_ms();
  const auto src = aml_dv_wire_source(req);
  const unsigned int mode = req.mode;
  const bool native = mode == DOLBY_VISION_OUTPUT_MODE_BYPASS;
  const bool ipt = aml_is_ipt_output(mode);
  const bool hdr10plus = (req.flags & AMDV_HDR_WIRE_F_HDR10PLUS) != 0;
  const unsigned int vp = (req.flags & AMDV_HDR_WIRE_VP_MASK) >> AMDV_HDR_WIRE_VP_SHIFT;
  const bool hdr10OverIpt = mode == DOLBY_VISION_OUTPUT_MODE_HDR10 && (vp == 1 || vp == 2);
  const unsigned int engineMode = hdr10OverIpt ? DOLBY_VISION_OUTPUT_MODE_IPT : mode;

  // Keep deferred output until the request is selected or explicitly rejected.
  const auto consumePendingOutput = [cookie]()
  {
    if (s_pendingDvOutput && s_pendingDvOutput->wireCookie == cookie)
      s_pendingDvOutput.reset();
  };
  auto ack = [&](uint8_t decision)
  {
    const int result = aml_dv_ack_hdr_wire(req, decision);
    if (result == -ESTALE)
    {
      if (!aml_hdr_wire_same_request(req, lastStaleAck))
      {
        lastStaleAck = req;
        logM(LOGDEBUG, "VS10 wire ACK stale token={} cookie={} epoch={} gen={} decision={}",
             req.token, req.session_cookie, req.session_epoch, req.policy_generation, decision);
      }
      if (aml_hdr_wire_same_request(req, prepared.request))
        prepared = {};
    }
    return result;
  };
  auto reject = [&](const char* reason, const AmlHdmiWirePlan& plan, int64_t elapsed, bool reloaded)
  {
    if (ack(AMDV_HDR_WIRE_F_REJECT) != 0)
      return;
    consumePendingOutput();
    logM(LOGWARNING,
         "VS10 wire rejected reason={} flags=0x{:02x}(committed={},attempted={}) token={} "
         "cookie={} epoch={} gen={} elapsed={}ms reloaded={} dv={}/{} timing={}/{} "
         "AVI={}/{} physical={}/{} transport={}/{} eotf={} wanted={}",
         reason, req.flags, committed, attempted, req.token, req.session_cookie, req.session_epoch,
         req.policy_generation, elapsed, reloaded, tx.dvEnabled, tx.dvMode, tx.modeName,
         tx.fracRatePolicy, tx.colourSpace, tx.colourDepth, tx.physicalColourSpace,
         tx.physicalColourDepth, tx.dvTransport, tx.appliedDvTransport, tx.eotf, plan.fmtAttr);
    if (aml_hdr_wire_same_request(req, prepared.request))
      prepared = {};
  };

  const auto timingMatches = [&](const AmlHdmiTxWireState& prior)
  {
    return tx.edidGen == prior.edidGen &&
           aml_tx_matches_timing(tx, prior.modeName, prior.fracRatePolicy);
  };

  std::unique_lock<std::mutex> policyLock(s_hdrPolicyMutex, std::try_to_lock);
  if (!policyLock.owns_lock() || cookie != s_hdrPolicyCookie.load(std::memory_order_relaxed) ||
      aml_dv_hdr_policy_needs_refresh())
    return;

  // Staged kernels validate GET_HDR_WIRE against the request cookie's policy.
  // Older kernels may retain a stale approved request after SET_HDR_POLICY.
  uint32_t policyGeneration = 0;
  const auto capabilities = approved ? aml_dv_hdr_policy_capabilities(&policyGeneration)
                                     : std::nullopt;
  const bool wireStage = (capabilities.value_or(0) & AMDV_HDR_POLICY_CAP_WIRE_STAGE) != 0;
  if (approved && (!capabilities || (!wireStage && policyGeneration != req.policy_generation)))
    return;

  struct PollCompletion
  {
    WirePoll& poll;
    uint32_t cookie;
    bool complete{true};
    ~PollCompletion()
    {
      if (complete)
        poll.PollComplete(cookie, aml_steady_ms());
    }
  } completion{poll, cookie};

  if (current && !timingMatches(prepared.tx))
  {
    // A real timing change invalidates this plan and asks for a fresh token.
    aml_dv_notify_display_caps_changed();
    prepared = {};
    return;
  }

  const DV_TYPE type = vp ? aml_dv_type_for_vp(vp)
                          : mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ? DV_TYPE_DISPLAY_LED
                          : mode == DOLBY_VISION_OUTPUT_MODE_IPT ? DV_TYPE_PLAYER_LED_LLDV
                                                                : aml_dv_type();
  const auto profileMode = aml_display_profile_mode(mode, type);
  const auto buildPlan = [&](const auto& profile)
  {
    // The TX disables native HDR10+ on YUV422. Check a 10-bit non-422 format.
    if (hdr10plus)
      return aml_resolve_native_hdr10plus_wire_plan(tx.modeName);
    const auto& res = CDisplaySettings::GetInstance().GetCurrentResolutionInfo();
    return aml_resolve_hdmi_wire_plan(res, tx.modeName, engineMode, type, vp,
                                     native ? AML_HDMI_FMT_AUTO : profile.hdmiFormat);
  };
  const auto selectWire = [&](AmlHdmiWirePlan plan, int64_t approvedAt)
  {
    if (prepared.committed)
      lastCommitted = std::move(prepared);
    prepared = {};
    prepared.request = req;
    prepared.tx = tx;
    prepared.plan = std::move(plan);
    prepared.approvedAt = approvedAt;
    consumePendingOutput();
  };

  const auto applyWireConfig = [&](const AmlHdmiWirePlan& plan,
                                   const AmlDisplayProfileConfig& profile,
                                   const std::array<double, 6>& primaries) -> const char*
  {
    if (!plan.verified)
      return "plan";
    if (native && !aml_set_osd_pq_bypass(req.transfer == 16))
      return "osd_pq";
    if (!aml_dv_update_disc_vsif_hold(mode))
      return "sysfs:dolby_vision_vsif_hold";
    if (!aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422",
                                plan.force422))
      return "sysfs:xbmc_aml_linux_force_422";

    const unsigned int previousVp = aml_dv_active_video_processor_mode();
    if (!native || previousVp)
    {
      if (!aml_write_hdmi_setting(DV_HDR10_OVER_IPT_PATH, hdr10OverIpt ? 'Y' : 'N'))
        return "sysfs:xbmc_dv_hdr10_for_dv_ll";
      if (!aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/xbmc_dv_vp", vp) ||
          ((vp || previousVp) &&
           !aml_write_hdmi_setting(
               "/sys/module/amdolby_vision/parameters/xbmc_dv_vp_tm",
               vp ? aml_dv_vp_tone_mapping(vp, s_hdrPolicyDoviProfile) : 0u)))
        return "vp";
      s_activeDvVpMode.store(vp, std::memory_order_release);
    }
    if (!native)
    {
      if (!aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/xbmc_dv_type",
                                  static_cast<unsigned int>(type)) ||
          !aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/xbmc_dv_deep_color",
                                  plan.coreDeepColor12 ? 'Y' : 'N'))
        return "dv_params";

      if (aml_is_ipt_output(engineMode) && (vp || previousVp != vp || !aml_tx_has_dv_transport(tx)))
        aml_apply_lldv_policy_regs(type, vp, plan.useLldvRgb444);

      if (vp)
      {
        aml_apply_vp_display_profile();
        CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll_inject_num", 0);
      }
      else
      {
        aml_apply_display_profile(
            profile, primaries, mode, type,
            static_cast<int>(CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata().source_max_pq));
      }
      aml_dv_set_sdr_source_max_nits(aml_dv_sdr_boost_param());
    }
    if (mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL &&
        !aml_write_hdmi_setting("/sys/class/amhdmitx/amhdmitx0/attr", plan.fmtAttr))
      return "attr_pre";

    return nullptr;
  };
  const auto publishWireConfig = [](const AmlHdmiWirePlan& plan)
  {
    std::lock_guard<std::mutex> lock(s_cdCsStateMutex);
    aml_linux_force_422 = plan.force422;
    aml_hdr10plus_attr_override = false;
    s_activeDvHdmiFormat.store(plan.activeHdmiFormat, std::memory_order_release);
  };

  if (!approved)
  {
    std::array<double, 6> primaries{};
    const auto profile = aml_current_display_profile(profileMode, type, &primaries);
    auto plan = buildPlan(profile);
    if (const char* reason = applyWireConfig(plan, profile, primaries))
      return reject(reason, plan, aml_steady_ms() - sampleTime, false);
    if (aml_dv_edid_generation() != tx.edidGen || aml_dv_hdr_policy_needs_refresh() ||
        ack(AMDV_HDR_WIRE_F_APPROVED) != 0)
      return;
    const int64_t approvedAt = aml_steady_ms();
    publishWireConfig(plan);
    selectWire(std::move(plan), approvedAt);
    return;
  }

  if (!current)
  {
    amdv_hdr_wire_request latest{};
    if (!aml_dv_get_hdr_wire(fd, cookie, latest) || !aml_hdr_wire_same_request(req, latest) ||
        !(latest.flags & AMDV_HDR_WIRE_F_APPROVED))
      return;
    const bool cached = aml_hdr_wire_same_request(req, lastCommitted.request) &&
                        timingMatches(lastCommitted.tx);
    std::array<double, 6> primaries{};
    const auto profile = aml_current_display_profile(profileMode, type, &primaries);
    auto plan = cached ? lastCommitted.plan : buildPlan(profile);

    // A newer approval may have left its VP and DV settings installed.
    // Select the recovered token only after its settings have been restored.
    if (const char* reason = applyWireConfig(plan, profile, primaries))
    {
      if (committed || !plan.verified)
        reject(reason, plan, aml_steady_ms() - sampleTime, false);
      return;
    }

    publishWireConfig(plan);
    selectWire(std::move(plan), sampleTime);
    prepared.committed = committed;
    if (committed && !aml_hdr_wire_same_request(req, lastRestored))
    {
      lastRestored = req;
      logM(LOGDEBUG, "VS10 wire restored token={} cookie={} epoch={} gen={} cached={}",
           req.token, req.session_cookie, req.session_epoch, req.policy_generation, cached);
    }

    return;
  }
  prepared.committed |= committed;

  const auto reload = [&]()
  {
    prepared.reloaded = true;
    if (!aml_apply_wire_attr_and_roundtrip(prepared.plan.fmtAttr, __FUNCTION__))
      return false;
    std::lock_guard<std::mutex> lock(s_cdCsStateMutex);
    s_lastAppliedWireAttr = prepared.plan.fmtAttr;
    return true;
  };

  if (!committed)
  {
    if (!wireStage)
    {
      const auto elapsed = sampleTime - prepared.approvedAt;
      if (elapsed >= waitMs)
        reject("uncommitted", prepared.plan, elapsed, prepared.reloaded);
      return;
    }

    if (!attempted)
    {
      const auto elapsed = sampleTime - prepared.approvedAt;
      if (elapsed >= waitMs && !prepared.candidateWaitLogged)
      {
        prepared.candidateWaitLogged = true;
        logM(LOGDEBUG, "VS10 wire waiting for display candidate token={} cookie={} epoch={} gen={} elapsed={}ms",
             req.token, req.session_cookie, req.session_epoch, req.policy_generation, elapsed);
      }
      return;
    }

    if (!prepared.attemptedAt)
      prepared.attemptedAt = sampleTime;
    const auto elapsed = sampleTime - *prepared.attemptedAt;
    if (elapsed < waitMs)
      return;
    if (!native)
    {
      if (!prepared.commitWaitLogged)
      {
        prepared.commitWaitLogged = true;
        logM(LOGDEBUG, "VS10 wire waiting for kernel commit token={} cookie={} epoch={} gen={} elapsed={}ms",
             req.token, req.session_cookie, req.session_epoch, req.policy_generation, elapsed);
      }
      return;
    }
    if (tx.dvTransport <= 0)
      return;

    const auto warnNative = [&]()
    {
      prepared.nativeWarningLogged = true;
      logM(LOGWARNING, "VS10 Original DV transport still active after one round-trip token={} "
           "cookie={} epoch={} gen={} timing={}/{} transport={}/{} wanted={}",
           req.token, req.session_cookie, req.session_epoch, req.policy_generation, tx.modeName,
           tx.fracRatePolicy, tx.dvTransport, tx.appliedDvTransport, prepared.plan.fmtAttr);
    };
    if (!prepared.nativeReloadAt)
    {
      const bool ok = reload();
      prepared.nativeReloadAt = aml_steady_ms();
      if (!ok)
        warnNative();
    }
    else if (!prepared.nativeWarningLogged &&
             sampleTime - *prepared.nativeReloadAt >= waitMs)
    {
      warnNative();
    }
    return;
  }

  if (tx.eotf.empty() || tx.dvTransport < 0 || tx.appliedDvTransport < 0 ||
      tx.colourSpace.empty() || tx.colourDepth.empty() ||
      tx.physicalColourSpace.empty() || tx.physicalColourDepth.empty())
  {
    completion.complete = false;
    return;
  }

  if (!prepared.plan.verified)
    return reject("plan", prepared.plan, 0, prepared.reloaded);
  const char* failure = aml_hdr_wire_signal_failure(tx, prepared.plan, mode, engineMode);
  if (!prepared.core2Synced)
  {
    // The kernel may enable or disable Core2 when taking the route.
    aml_sync_gui_core2_sdr();
    prepared.core2Synced = true;
    prepared.verificationAt = sampleTime;
    prepared.reloaded = false;
  }
  if (failure)
  {
    if (!prepared.verificationAt)
    {
      prepared.verificationAt = sampleTime;
      prepared.reloaded = false;
    }
    const auto elapsed = sampleTime - *prepared.verificationAt;
    if (elapsed >= waitMs)
      return reject(failure, prepared.plan, elapsed, prepared.reloaded);

    const bool reloadNeeded = tx.appliedDvTransport != tx.dvTransport ||
                              !aml_hdr_wire_attr_matches(tx, prepared.plan, mode);
    if (!prepared.reloaded && reloadNeeded && strcmp(failure, "signal") == 0)
    {
      if (!reload())
        return reject("attr_reload", prepared.plan, aml_steady_ms() - *prepared.verificationAt, true);
      if (!native)
        aml_request_dv_wire_packet();
    }
    return;
  }

  if (!prepared.published)
  {
    // Recheck the token after TX readback. A seek may retire it independently
    // of Kodi's policy mutex.
    amdv_hdr_wire_request latest{};
    if (aml_dv_hdr_policy_needs_refresh() || !aml_dv_get_hdr_wire(fd, cookie, latest) ||
        !aml_hdr_wire_same_request(req, latest) ||
        !(latest.flags & AMDV_HDR_WIRE_F_COMMITTED))
      return;
  }
  prepared.verificationAt.reset();
  prepared.nextVerification = sampleTime + 500;
  if (prepared.published)
    return;

  if (native && req.family != AMDV_DYN_FMT_NONE && ack(AMDV_HDR_WIRE_F_REPLAY) == -ESTALE)
    return;
  const auto sourceForGui = native && req.transfer == 16 ? StreamHdrType::HDR_TYPE_HDR10
                            : native && req.transfer == 18 ? StreamHdrType::HDR_TYPE_HLG
                                                          : src;
  aml_set_linux_osd_sdr8(sourceForGui, 0, mode);
  aml_apply_pq_output_state(sourceForGui, 0, mode);
  aml_dv_publish_vs10_output(false);
  prepared.published = true;
  policyLock.unlock();
  aml_dv_trigger_update_resolution(
      ipt ? StreamHdrType::HDR_TYPE_DOLBYVISION
          : mode == DOLBY_VISION_OUTPUT_MODE_HDR10 ? StreamHdrType::HDR_TYPE_HDR10
                                                  : native ? sourceForGui : StreamHdrType::HDR_TYPE_NONE);
  logM(LOGDEBUG, "VS10 wire verified token={} mode={} engine={} family={} autoVP={} attr={}",
       req.token, mode, engineMode, req.family, vp, prepared.plan.fmtAttr);
}

static unsigned int aml_configured_dv_output_mode()
{
  return aml_is_dv_enable() ? aml_dv_dolby_vision_mode() : DOLBY_VISION_OUTPUT_MODE_BYPASS;
}

static unsigned int aml_dv_resolve_effective_output_mode(unsigned int engineMode,
                                                         const AmlHdmiTxWireState& tx)
{
  if (tx.valid && tx.curVic > 0 && tx.eotf == "HDR10" && tx.dvTransport == 0 &&
      tx.appliedDvTransport == 0)
    return DOLBY_VISION_OUTPUT_MODE_HDR10;
  return engineMode;
}

unsigned int aml_dv_effective_output_mode()
{
  const unsigned int engineMode = aml_configured_dv_output_mode();
  if (aml_is_ipt_output(engineMode) &&
      CSysfsPath(DV_HDR10_OVER_IPT_PATH).GetOrDefault<std::string>() == "Y")
    return aml_dv_resolve_effective_output_mode(engineMode, aml_read_hdmi_tx_wire_state(false));
  return engineMode;
}

unsigned int aml_dv_output_generation()
{
  return s_dvOutputGeneration.load(std::memory_order_acquire);
}

static void aml_dv_publish_vs10_output(bool explicitVpHdr10)
{
  s_explicitVpHdr10.store(explicitVpHdr10, std::memory_order_relaxed);
  s_dvOutputGeneration.fetch_add(1, std::memory_order_release);
}

static unsigned int aml_live_dv_output_mode()
{
  if (!aml_is_dv_enable())
    return DOLBY_VISION_OUTPUT_MODE_BYPASS;
  const auto tx = aml_read_hdmi_tx_wire_state();
  if (tx.eotf == "DV-Std")
    return DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
  if (tx.eotf == "DV-LL")
    return DOLBY_VISION_OUTPUT_MODE_IPT;
  const int mode = aml_read_committed_dv_output_mode();
  if (mode >= 0 && mode <= static_cast<int>(DOLBY_VISION_OUTPUT_MODE_BYPASS))
    return static_cast<unsigned int>(mode);
  return aml_configured_dv_output_mode();
}

static std::optional<unsigned int> aml_dv_on_impl(
    unsigned int mode,
    bool force,
    const RESOLUTION_INFO* targetRes,
    const std::string* targetMode,
    const AmlDvRuntimePlan* precomputedPlan,
    std::optional<unsigned int>* pendingIptExit = nullptr,
    const AmlVs10LiveRequest* liveRequest = nullptr,
    bool managedWire = false)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns())
  {
    logM(LOGERROR, "aml_dv_on: skipped, the DV-core lock holder is stalled");
    return std::nullopt;
  }
  const auto t_on_start = std::chrono::steady_clock::now();

  const auto dovi_stream_metadata = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata();
  const int source_max_pq = static_cast<int>(dovi_stream_metadata.source_max_pq);
  const bool was_converting = vs10_conversion.load(std::memory_order_relaxed);
  const StreamHdrType hdrType = liveRequest ? liveRequest->hdrType
                                          : CServiceBroker::GetDataCacheCore().GetVideoHdrType();
  const bool is_vs10_conversion =
      liveRequest ? force || aml_vs10_output_converts_stream(hdrType, mode) : was_converting;
  const bool is_dv_source = hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION;
  const RESOLUTION_INFO effectiveRes =
      targetRes ? *targetRes
                : CDisplaySettings::GetInstance().GetResolutionInfo(
                      CDisplaySettings::GetInstance().GetCurrentResolution());
  const std::string effectiveMode = targetMode ? *targetMode : std::string();
  const unsigned int existing_mode = aml_configured_dv_output_mode();
  const bool was_ipt = aml_is_ipt_output(existing_mode);
  const bool wasHdr10OverIpt =
      was_ipt && CSysfsPath(DV_HDR10_OVER_IPT_PATH).GetOrDefault<std::string>() == "Y";
  const unsigned int previousDvVp = aml_dv_active_video_processor_mode();
  const bool liveHdr10 = liveRequest && liveRequest->action == AmlVs10Action::HDR10;
  AmlHdmiTxWireState previousTx;
  if (liveHdr10)
    previousTx = aml_read_hdmi_tx_wire_state();
  // HDR10 over IPT would skip the verified transport exit below.
  const bool suppressVpAutoHdr10 = liveHdr10 && (was_ipt || aml_tx_has_dv_transport(previousTx));
  const AmlDvRuntimePlan runtimePlan =
      precomputedPlan ? *precomputedPlan
                      : aml_resolve_dv_runtime_plan(mode, is_dv_source, is_vs10_conversion,
                                                    source_max_pq, effectiveRes, effectiveMode,
                                                    aml_dv_playback_active(), liveRequest,
                                                    suppressVpAutoHdr10);
  if (!runtimePlan.wirePlan.verified)
  {
    CLog::Log(LOGWARNING, "aml_dv_on: unsupported HDMI format {} for mode {}",
              runtimePlan.wirePlan.fmtAttr, effectiveMode.empty() ? effectiveRes.strId : effectiveMode);
    return std::nullopt;
  }

  const bool will_be_ipt = aml_is_ipt_output(runtimePlan.effectiveMode);
  if (!will_be_ipt && !liveHdr10)
    previousTx = aml_read_hdmi_tx_wire_state();
  const bool leavingIpt = !will_be_ipt && (was_ipt || aml_tx_has_dv_transport(previousTx));
  std::optional<CAmlHdmiWireGuard> wire;
  std::optional<AmlDvRuntimePlan> previousIptPlan;
  if (leavingIpt)
  {
    wire.emplace(__FUNCTION__);
    if (!wire->Serialised())
      return std::nullopt;
    previousTx = aml_read_hdmi_tx_wire_state();
    if (!previousTx.valid || previousTx.curVic <= 0 || previousTx.dvTransport < 0 ||
        previousTx.appliedDvTransport < 0 || !CSysfsPath(DV_COMMITTED_MODE_PATH).Exists())
    {
      CLog::Log(LOGWARNING, "IPT exit requires live TX transport and committed Core3 mode");
      return std::nullopt;
    }
    if (was_ipt)
    {
      auto& old = previousIptPlan.emplace();
      old.requestedMode = old.effectiveMode = existing_mode;
      old.dvType = static_cast<DV_TYPE>(
          CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_type")
              .Get<int>().value_or(static_cast<int>(aml_dv_type())));
      old.dvVp = aml_dv_active_video_processor_mode();
      old.vpAutoEngaged = (old.dvVp == 1 || old.dvVp == 2) &&
                          !s_explicitVpHdr10.load(std::memory_order_relaxed);
      old.profileMode = aml_display_profile_mode(existing_mode, old.dvType);
      old.profile = aml_dv_playback_active()
                        ? aml_current_display_profile(old.profileMode, old.dvType, &old.primaries)
                        : aml_current_desktop_display_profile(old.profileMode, old.dvType, &old.primaries);
      const auto& display = CDisplaySettings::GetInstance();
      old.wirePlan = aml_resolve_hdmi_wire_plan(display.GetResolutionInfo(display.GetCurrentResolution()),
                                                previousTx.modeName, existing_mode, old.dvType, old.dvVp,
                                                old.profile.hdmiFormat, false);
    }
  }

  const bool willBeHdr10OverIpt =
      will_be_ipt && (runtimePlan.dvType == DV_TYPE_PLAYER_LED_HDR ||
                      runtimePlan.dvType == DV_TYPE_PLAYER_LED_HDR2);
  if (liveRequest && !force && !leavingIpt && existing_mode == runtimePlan.effectiveMode &&
      runtimePlan.dvVp == previousDvVp && willBeHdr10OverIpt == wasHdr10OverIpt)
  {
    const auto tx = will_be_ipt ? aml_read_hdmi_tx_wire_state() : previousTx;
    const bool physicalMatches = will_be_ipt || tx.dvTransport < 0 ||
        (tx.physicalColourSpace == tx.colourSpace && tx.physicalColourDepth == tx.colourDepth);
    if (physicalMatches && aml_tx_matches_wire_plan(tx, existing_mode, runtimePlan.wirePlan, tx.edidGen))
      return existing_mode;
  }

  if (liveRequest)
    aml_set_linux_osd_sdr8(hdrType, 0, runtimePlan.effectiveMode);

  vs10_conversion.store(is_vs10_conversion, std::memory_order_relaxed);

  aml_dv_push_l5_flags();

  unsigned int xbmc_dv_vsvdb_source_lum_limit_num = 0;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_source_lum_limit_num", xbmc_dv_vsvdb_source_lum_limit_num);

  AmlDvCapSnapshot dv_cap_snap;
  enum DV_COLORIMETRY colorimetry = DV_COLORIMETRY_AMLOGIC;
  if (aml_read_dv_cap(dv_cap_snap) && dv_cap_snap.dv_ver == 2)
    colorimetry = DV_COLORIMETRY_REMOVE;
  CSysfsPath("/sys/module/hdmitx20/parameters/dovi_tv_led_bt2020", (colorimetry == DV_COLORIMETRY_BT2020NC) ? 'Y' : 'N');
  CSysfsPath("/sys/module/hdmitx20/parameters/dovi_tv_led_no_colorimetry", (colorimetry == DV_COLORIMETRY_REMOVE) ? 'Y' : 'N');

  // Engine activation invalidates the UI capability cache, while the
  // registered decoder policy still describes the same playback inputs.
  aml_dv_notify_runtime_caps_changed();

  unsigned int dv_vp = runtimePlan.dvVp;
  enum DV_TYPE dv_type = runtimePlan.dvType;
  mode = runtimePlan.requestedMode;
  const auto& profile = runtimePlan.profile;
  const auto& prim = runtimePlan.primaries;
  const AmlHdmiWirePlan& wirePlan = runtimePlan.wirePlan;

  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp", dv_vp);
  s_activeDvVpMode.store(dv_vp, std::memory_order_release);

  const unsigned int dvProfile =
      CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_profile").GetOrDefault<unsigned int>();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp_tm",
            aml_dv_vp_tone_mapping(dv_vp, dvProfile));
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_type", static_cast<unsigned int>(dv_type));

  const bool dv_mode_is_ipt = (mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
                                mode == DOLBY_VISION_OUTPUT_MODE_IPT);
  const bool dv_deep_color = wirePlan.coreDeepColor12;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_deep_color", dv_deep_color);
  logComponentM(LOGDEBUG, LOGVIDEO, "prefer.12bit={} hdmi_fmt={} fmt_attr={} verified={} dv_mode_is_ipt={} dv_vp={} -> xbmc_dv_deep_color={}",
                settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_PREFER_12BIT),
                profile.hdmiFormat, wirePlan.fmtAttr, wirePlan.verified, dv_mode_is_ipt, dv_vp, dv_deep_color);

  aml_dv_set_sdr_source_max_nits(aml_dv_sdr_boost_param());

  const bool playerLedHdr10 = dv_type == DV_TYPE_PLAYER_LED_HDR || dv_type == DV_TYPE_PLAYER_LED_HDR2;
  const bool hdr10OverIpt = dv_mode_is_ipt && playerLedHdr10;
  CSysfsPath(DV_HDR10_OVER_IPT_PATH, playerLedHdr10 ? 'Y' : 'N');
  unsigned int xbmc_dv_hdr10_for_dv_ll_inject_num = 0;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll_inject_num", xbmc_dv_hdr10_for_dv_ll_inject_num);

  if (dv_vp != 0)
  {
    aml_apply_vp_display_profile();
  }
  else
  {
    aml_apply_display_profile(profile, prim, mode, dv_type, source_max_pq);
  }
  if (mode != DOLBY_VISION_OUTPUT_MODE_SDR10 && !aml_dv_bdj_overlay_visible())
    aml_dv_set_osd_max(aml_dv_osd_max_nits(mode));

  // Apply LLDV/TV-Led tunnel policy BEFORE any HDMI wire write or modeset.
  aml_apply_lldv_policy_regs(dv_type, dv_vp, wirePlan.useLldvRgb444);

  mode = runtimePlan.effectiveMode;

  // change mode and enable.
  // Switching between HDR10-over-IPT (VP1/2) and LLDV keeps engine mode IPT (0)
  // while changing wire InfoFrames/VSIF, so treat sub-mode changes as a modeChange.
  bool modeChange(force || (existing_mode != mode) || (wasHdr10OverIpt != hdr10OverIpt) ||
                  (will_be_ipt && previousDvVp != dv_vp));
  CLog::Log(LOGDEBUG, "AMLUtils::{} - mode change [{}], existing mode [{}], this mode [{}]", __FUNCTION__, modeChange, aml_dv_output_mode_to_string(existing_mode), aml_dv_output_mode_to_string(mode));

  bool wire_reloaded_by_set_cd_cs = false;
  if (!will_be_ipt && !leavingIpt && !s_dvTargetModeFollows)
  {
    wire_reloaded_by_set_cd_cs =
        aml_kodi_set_cd_cs_impl(1, dv_type, dv_vp, mode, profile.hdmiFormat, &wirePlan);
    if (modeChange && !wire_reloaded_by_set_cd_cs && !wirePlan.fmtAttr.empty())
    {
      {
        CAmlHdmiWireGuard wire(__FUNCTION__);
        CSysfsPath("/sys/class/amhdmitx/amhdmitx0/attr", wirePlan.fmtAttr);
      }
      logM(LOGDEBUG, "aml_dv_on - WirePlan fmt_attr pre-write before non-IPT entry: [{}]",
           wirePlan.fmtAttr);
    }
  }
  else
  {
    // Publish the hardware policy without reloading HDMI under the old tunnel.
    {
      std::lock_guard<std::mutex> cdcs(s_cdCsStateMutex);
      aml_linux_force_422 = wirePlan.force422;
      s_activeDvHdmiFormat.store(wirePlan.activeHdmiFormat, std::memory_order_release);
    }
    CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422", wirePlan.force422);
  }

  if (leavingIpt)
  {
    if (aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/dolby_vision_policy",
                               DOLBY_VISION_FORCE_OUTPUT_MODE) &&
        aml_dv_update_disc_vsif_hold(mode) &&
        aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/dolby_vision_mode", mode) &&
        aml_enable_dv_engine() &&
        aml_request_dv_wire_packet() && aml_wait_ipt_exit_ack(mode, previousTx.edidGen))
    {
      if (s_dvTargetModeFollows)
      {
        if (pendingIptExit)
          *pendingIptExit = previousTx.edidGen;
        aml_dv_publish_vs10_output(false);
        return mode;
      }

      if (aml_apply_wire_attr_and_roundtrip(wirePlan.fmtAttr, __FUNCTION__) &&
          aml_request_dv_wire_packet() &&
          aml_wait_ipt_exit_wire(mode, wirePlan, previousTx.edidGen, previousTx.modeName,
                                previousTx.fracRatePolicy, liveRequest != nullptr))
      {
        std::lock_guard<std::mutex> cdcs(s_cdCsStateMutex);
        s_lastAppliedWireAttr = wirePlan.fmtAttr;
        aml_dv_publish_vs10_output(false);
        return mode;
      }
    }

    CLog::Log(LOGWARNING, "IPT exit to {} did not verify", aml_dv_output_mode_to_string(mode));
    vs10_conversion.store(was_converting, std::memory_order_relaxed);
    if (previousIptPlan && aml_read_hdmi_tx_wire_state().edidGen == previousTx.edidGen)
    {
      // The previous target is IPT, so this restoration cannot re-enter the IPT exit path.
      if (liveRequest)
        aml_set_linux_osd_sdr8(hdrType, 0, existing_mode);
      if (!aml_dv_on_impl(existing_mode, true, nullptr, nullptr, &*previousIptPlan))
        CLog::Log(LOGWARNING, "Could not restore previous IPT output after failed handoff");
    }
    return std::nullopt;
  }

  if (!aml_dv_update_disc_vsif_hold(hdr10OverIpt ? DOLBY_VISION_OUTPUT_MODE_HDR10 : mode) ||
      (modeChange &&
       !aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/dolby_vision_mode", mode)) ||
      !aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/dolby_vision_policy",
                             DOLBY_VISION_FORCE_OUTPUT_MODE) ||
      !aml_enable_dv_engine())
  {
    vs10_conversion.store(was_converting, std::memory_order_relaxed);
    return std::nullopt;
  }

  bool deferDisplayRefresh = s_dvTargetModeFollows;
  const bool stdDv = mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL && dv_type == DV_TYPE_DISPLAY_LED;
  if (managedWire && stdDv)
  {
    // The render tick approves the first frame's token before the TX can emit its VSIF.
    if (!s_dvTargetModeFollows)
    {
      aml_dv_trigger_update_resolution(StreamHdrType::HDR_TYPE_DOLBYVISION);
      if (auto* window = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem()))
        window->CancelVideoModeSwitch();
    }
  }
  else if (modeChange)
  {
    aml_dv_toggle_frame(mode);

    // Re-trigger update resolution when mode IPT Tunnel and in Display Led (DV-Std).
    // Work around CD 12 bit issue for DV-Std shoule be CD 8 bit.
    // Wait for Dolby VSIF being output before trigging the update resolution so logic has correct input to work from.
    // The update resolution will cause the hdmi mode switch logic in the kernel to set the colour bit depth correctly in DV-Std.
    if (stdDv)
      aml_dv_wait_dv_std_vsif_packet();

    if ((mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL) || (mode == DOLBY_VISION_OUTPUT_MODE_IPT))
    {
      // Publish the HDR override before allowing the GUI thread to apply the
      // pending startup mode, so it cannot briefly choose an SDR target.
      if (!s_dvTargetModeFollows)
        aml_dv_trigger_update_resolution(hdr10OverIpt ? StreamHdrType::HDR_TYPE_HDR10
                                                     : StreamHdrType::HDR_TYPE_DOLBYVISION);
      auto* window = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
      if (!deferDisplayRefresh && window &&
          settings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) !=
                        ADJUST_REFRESHRATE_OFF)
        deferDisplayRefresh = window->DeferVideoModeSwitch();
      // The renderer will apply DV wire attributes with its chosen video mode.
      // Reloading the desktop here needlessly changes its HDR signaling first.
      if (!deferDisplayRefresh)
      {
        if (!wirePlan.fmtAttr.empty())
        {
          CAmlHdmiWireGuard wire(__FUNCTION__);
          CSysfsPath("/sys/class/amhdmitx/amhdmitx0/attr", wirePlan.fmtAttr);
        }
        aml_dv_display_auto_now();
        {
          std::lock_guard<std::mutex> cdcs(s_cdCsStateMutex);
          s_lastAppliedWireAttr = wirePlan.fmtAttr;
        }
        wire_reloaded_by_set_cd_cs = true;
        // set_disp_mode_auto() resets HDMI TX InfoFrames; wait for amdolby_vision
        // to re-emit the DV/LLDV VSIF packet onto the freshly reset wire.
        aml_dv_toggle_frame(mode, true);
        // With automatic refresh switching disabled there is no target mode
        // to wait for. The current wire is ready, so reveal the GUI now.
        if (window)
          window->CancelVideoModeSwitch();
      }
      else
        logM(LOGDEBUG, "DV startup HDMI refresh deferred to target video mode");
    }
  }
  else if (will_be_ipt)
  {
    // Same IPT mode without modeChange: still reconcile WirePlan attr if changed (e.g. LLDV 422 <-> RGB).
    aml_dv_toggle_frame(mode, true);
    if (aml_kodi_set_cd_cs_impl(1, dv_type, dv_vp, mode, profile.hdmiFormat, &wirePlan))
    {
      wire_reloaded_by_set_cd_cs = true;
      aml_dv_toggle_frame(mode, true);
    }
  }

  if (!wire_reloaded_by_set_cd_cs && !will_be_ipt && !s_dvTargetModeFollows &&
      !wirePlan.fmtAttr.empty())
  {
    if (aml_apply_wire_attr_and_roundtrip(wirePlan.fmtAttr, __FUNCTION__))
    {
      {
        std::lock_guard<std::mutex> cdcs(s_cdCsStateMutex);
        s_lastAppliedWireAttr = wirePlan.fmtAttr;
      }
      aml_dv_toggle_frame(mode, true);
    }
  }

  const auto on_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t_on_start).count();
  logM(LOGDEBUG, "aml_dv_on TIMING: total={}ms mode={} dv_type={} wire_reloaded_by_set_cd_cs={} modeChange={}",
       on_ms, aml_dv_output_mode_to_string(mode), static_cast<int>(dv_type),
       wire_reloaded_by_set_cd_cs, modeChange);
  aml_dv_publish_vs10_output(hdr10OverIpt && dv_vp != 0 && !runtimePlan.vpAutoEngaged);
  return mode;
}

unsigned int aml_dv_on(unsigned int mode, bool force)
{
  const auto applied = aml_dv_on_impl(mode, force, nullptr, nullptr, nullptr);
  return applied ? *applied : aml_live_dv_output_mode();
}

static void aml_dv_clear_stream_metadata()
{
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_profile", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_el_type", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_cll", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_fall", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_lum", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_min_lum", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_source_max_pq", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_source_min_pq", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_cll", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_fall", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_lum", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_min_lum", 0);
  CServiceBroker::GetDataCacheCore().SetDvLevel6Limits(0, 0);
}

static bool aml_dv_off_impl(bool restoreFollows,
                           bool desktopWireWriteFollows,
                           std::optional<StreamHdrType> playbackExit = std::nullopt)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns())
  {
    logM(LOGERROR, "aml_dv_off: skipped, the DV-core lock holder is stalled");
    return false;
  }
  const auto t_off_start = std::chrono::steady_clock::now();

  // change mode and disable.
  unsigned int existing_mode = aml_dv_dolby_vision_mode();
  bool modeChange(existing_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS);
  std::optional<CAmlHdmiWireGuard> wire;
  AmlHdmiTxWireState previousTx;
  bool leavingIpt = false;
  if (playbackExit)
  {
    wire.emplace(__FUNCTION__);
    if (!wire->Serialised())
      return false;
    previousTx = aml_read_hdmi_tx_wire_state();
    leavingIpt = (aml_is_dv_enable() && aml_is_ipt_output(existing_mode)) ||
                 aml_tx_has_dv_transport(previousTx);
    if (leavingIpt && (!previousTx.valid || previousTx.curVic <= 0 || previousTx.dvTransport < 0 ||
                       previousTx.appliedDvTransport < 0 || !CSysfsPath(DV_COMMITTED_MODE_PATH).Exists()))
      return false;

    // Native HDR2 can run as soon as follow-source policy releases Dolby.
    if (!aml_set_osd_pq_bypass(aml_has_hdr10_graphics(*playbackExit)) ||
        !aml_dv_update_disc_vsif_hold(DOLBY_VISION_OUTPUT_MODE_BYPASS))
      return false;
  }

  CLog::Log(LOGDEBUG, "AMLUtils::{} - mode change [{}], existing mode [{}], this mode [{}]", 
    __FUNCTION__, modeChange,
    aml_dv_output_mode_to_string(existing_mode), 
    aml_dv_output_mode_to_string(DOLBY_VISION_OUTPUT_MODE_BYPASS));

  CSysfsPath dolby_vision_flags{"/sys/module/amdolby_vision/parameters/dolby_vision_flags"};
  CSysfsPath dolby_vision_ll_policy{"/sys/module/amdolby_vision/parameters/dolby_vision_ll_policy"};
  if (dolby_vision_flags.Exists() && dolby_vision_ll_policy.Exists())
  {
    dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_FORCE_RGB_OUTPUT));
    dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_FORCE_DOVI_LL));
    dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_TOGGLE_FRAME));
    dolby_vision_ll_policy.Set(DOLBY_VISION_LL_DISABLE);
  }

  CSysfsPath amdolby_vision_debug{"/sys/class/amdolby_vision/debug"};
  if (amdolby_vision_debug.Exists()) CSysfsPath("/sys/class/amdolby_vision/debug", "enable_fel 0");
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp", 0);
  s_activeDvVpMode.store(0, std::memory_order_release);
  vs10_conversion.store(false, std::memory_order_relaxed);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp_tm", 0);
  CSysfsPath(DV_HDR10_OVER_IPT_PATH, 'N');
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll_inject_num", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject", false);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject_num", 0);
  // A zero-byte write never reaches the sysfs setter. A newline clears the payload.
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_payload", '\n');
  aml_dv_clear_color_profile();
  aml_dv_write_vsvdb_policy();
  aml_dv_clear_stream_metadata();

  // First allow system to reset to follow source, then turn off DV.
  {
    CAmlDvWireStep step("dv_policy_follow");
    CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_policy", DOLBY_VISION_FOLLOW_SOURCE);
  }
  if (modeChange) aml_dv_toggle_frame(DOLBY_VISION_OUTPUT_MODE_BYPASS);
  {
    CAmlDvWireStep step("dv_enable_N");
    bool written = true;
    if (playbackExit || desktopWireWriteFollows)
      written = aml_write_hdmi_setting(DV_ENABLE_PATH, "N");
    else
      CSysfsPath(DV_ENABLE_PATH, "N");
    const bool dvEnabled = aml_sync_gui_core2_sdr();
    if (playbackExit && (!written || dvEnabled))
      return false;
  }
  if (playbackExit)
    aml_apply_pq_output_state(*playbackExit);
  aml_dv_publish_vs10_output(false);

  // Finally reset back to bypass for consistency.
  {
    CAmlDvWireStep step("dv_policy_force");
    CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_policy", DOLBY_VISION_FORCE_OUTPUT_MODE);
  }
  if (modeChange)
  {
    CAmlDvWireStep step("dv_mode_bypass");
    constexpr auto modePath = "/sys/module/amdolby_vision/parameters/dolby_vision_mode";
    if (playbackExit)
    {
      if (!aml_write_hdmi_setting(modePath, DOLBY_VISION_OUTPUT_MODE_BYPASS))
        return false;
    }
    else
      CSysfsPath(modePath, DOLBY_VISION_OUTPUT_MODE_BYPASS);
  }

  const StreamHdrType source_hdr = CServiceBroker::GetDataCacheCore().GetVideoHdrType();
  CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(source_hdr);

  if (leavingIpt)
  {
    // A native bypass can be HDR/HLG. Wait for the IPT hardware to release the wire
    // without forcing SDR metadata over the source's own output.
    if (!aml_wait_ipt_exit_ack(DOLBY_VISION_OUTPUT_MODE_BYPASS, previousTx.edidGen))
    {
      CLog::Log(LOGWARNING, "Native bypass did not release the IPT transport");
      return false;
    }
    aml_kodi_restore_cd_cs();
    if (!write_current_resolution_ini())
      return false;
    const auto tx = aml_read_hdmi_tx_wire_state();
    return tx.edidGen == previousTx.edidGen && !tx.dvEnabled && tx.dvTransport == 0 &&
           tx.appliedDvTransport == 0 && tx.physicalColourSpace == tx.colourSpace &&
           tx.physicalColourDepth == tx.colourDepth &&
           aml_tx_matches_timing(tx, previousTx.modeName, previousTx.fracRatePolicy);
  }

  enum DV_TYPE dv_type(static_cast<DV_TYPE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)));
  const bool was_ipt = (existing_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
                        existing_mode == DOLBY_VISION_OUTPUT_MODE_IPT);
  const bool had_hdmi_fmt_override =
      (s_activeDvHdmiFormat.load(std::memory_order_relaxed) != AML_HDMI_FMT_AUTO);
  const bool restoreWillWrite = desktopWireWriteFollows ||
      (restoreFollows && (aml_linux_force_422 || aml_hdr10plus_attr_override || had_hdmi_fmt_override));
  if (!desktopWireWriteFollows && !restoreFollows && aml_kodi_restore_cd_cs())
  {
    if (!write_current_resolution_ini() && playbackExit)
      return false;
  }
  else if (existing_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
           (was_ipt && dv_type == DV_TYPE_DISPLAY_LED))
  {
    if (!restoreWillWrite)
      write_current_resolution_ini();
  }
  else if (!desktopWireWriteFollows && aml_linux_force_422 && was_ipt)
  {
    aml_dv_display_auto_now();
    if (!restoreWillWrite)
      write_current_resolution_ini();
  }

  const auto off_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t_off_start).count();
  logM(LOGDEBUG, "aml_dv_off TIMING: total={}ms modeChange={} existing_mode={} restoreFollows={} wireWriteSkipped={}",
       off_ms, modeChange, aml_dv_output_mode_to_string(existing_mode), restoreFollows,
       restoreWillWrite);
  return true;
}

void aml_dv_off(bool restoreFollows)
{
  aml_dv_off_impl(restoreFollows, false);
}

struct AmlVs10ActionInputs
{
  StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};
  StreamHdrType sourceHdrType{StreamHdrType::HDR_TYPE_NONE};
  unsigned int outputMode{DOLBY_VISION_OUTPUT_MODE_BYPASS};
  unsigned int configuredVp{0};
  DV_TYPE configuredDvType{DV_TYPE_DISPLAY_LED};
  bool playbackAvailable{false};
  bool hdrPq{false};
  bool hlg{false};
  bool vivid{false};
  bool dvStd{false};
  bool dvLl{false};
  bool vpWireUsable{false};
  bool wideGamutSdr{false};
  bool explicitVpHdr10{false};
};

static bool aml_vs10_vp_supported(unsigned int vp, bool hdrPq, bool dvLl)
{
  return ((vp == 1 || vp == 2) && hdrPq) || (vp >= 3 && vp <= 7 && dvLl);
}

static AmlVs10Actions aml_resolve_vs10_actions(const AmlVs10ActionInputs& inputs)
{
  AmlVs10Actions actions;
  const bool bypass = inputs.outputMode == DOLBY_VISION_OUTPUT_MODE_BYPASS;
  if (!inputs.playbackAvailable || inputs.hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS ||
      (inputs.sourceHdrType == StreamHdrType::HDR_TYPE_HDR10PLUS && bypass))
    return actions;

  if (inputs.dvStd && (inputs.configuredDvType == DV_TYPE_DISPLAY_LED || !inputs.dvLl))
    actions.nativeDvType = DV_TYPE_DISPLAY_LED;
  else if (inputs.dvLl)
    actions.nativeDvType = DV_TYPE_PLAYER_LED_LLDV;

  const bool dvSource = inputs.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION;
  actions.dvSource = dvSource;
  if (dvSource && inputs.vpWireUsable &&
      aml_vs10_vp_supported(inputs.configuredVp, inputs.hdrPq, inputs.dvLl))
    actions.originalVp = inputs.configuredVp;

  bool original = false;
  switch (inputs.hdrType)
  {
    case StreamHdrType::HDR_TYPE_NONE:
      original = true;
      break;
    case StreamHdrType::HDR_TYPE_HDR10:
      original = inputs.hdrPq;
      break;
    case StreamHdrType::HDR_TYPE_HLG:
      original = inputs.hlg;
      break;
    case StreamHdrType::HDR_TYPE_HDR_VIVID:
      original = inputs.vivid;
      break;
    case StreamHdrType::HDR_TYPE_DOLBYVISION:
      original = actions.nativeDvType.has_value() || actions.originalVp != 0;
      break;
    case StreamHdrType::HDR_TYPE_HDR10PLUS:
      break;
  }

  actions.available = {original, !inputs.wideGamutSdr, inputs.hdrPq,
                       !dvSource && actions.nativeDvType.has_value()};

  std::optional<AmlVs10Action> active;
  switch (inputs.outputMode)
  {
    case DOLBY_VISION_OUTPUT_MODE_BYPASS:
      if (!dvSource)
        active = AmlVs10Action::Original;
      break;
    case DOLBY_VISION_OUTPUT_MODE_IPT:
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      active = dvSource ? AmlVs10Action::Original : AmlVs10Action::DV;
      break;
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
      active = dvSource && inputs.explicitVpHdr10 ? AmlVs10Action::Original : AmlVs10Action::HDR10;
      break;
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
      active = AmlVs10Action::SDR;
      break;
  }
  if (active && actions.IsAvailable(*active))
    actions.selected = active;
  return actions;
}

static AmlVs10Actions aml_resolve_managed_vs10_actions(const AmlHdrPolicyState& state)
{
  AmlVs10Actions actions;
  actions.dvSource = state.selectedFormat == AMDV_DYN_FMT_DOVI;
  for (size_t i = 0; i < actions.available.size(); ++i)
    actions.available[i] = state.availableActions & (1u << i);
  if (actions.dvSource)
    actions.available[static_cast<size_t>(AmlVs10Action::DV)] = false;

  if (state.committedMode == AMDV_TARGET_PENDING || state.pendingMode != AMDV_TARGET_PENDING ||
      state.selectedAction < AMDV_VS10_OVERRIDE_ORIGINAL ||
      state.selectedAction > AMDV_VS10_OVERRIDE_DV)
    return actions;

  auto selected = static_cast<AmlVs10Action>(state.selectedAction - AMDV_VS10_OVERRIDE_ORIGINAL);
  if (selected == AmlVs10Action::DV && actions.dvSource && aml_is_ipt_output(state.committedMode))
    selected = AmlVs10Action::Original;
  if (actions.IsAvailable(selected))
    actions.selected = selected;
  return actions;
}

static bool aml_display_edid_ready();

static AmlVs10Actions aml_dv_get_vs10_actions(StreamHdrType hdrType, unsigned int outputMode)
{
  auto& cache = CServiceBroker::GetDataCacheCore();
  AmlVs10ActionInputs inputs;
  inputs.playbackAvailable = aml_dv_playback_active() && aml_dv_enabled() &&
                             cache.IsVideoHwDecoder() && aml_support_dolby_vision();
  if (!inputs.playbackAvailable)
    return {};

  if (s_hdrPolicyCookie.load(std::memory_order_acquire))
  {
    AmlHdrPolicyState state;
    return aml_dv_read_hdr_state(state) ? aml_resolve_managed_vs10_actions(state) : AmlVs10Actions{};
  }

  inputs.hdrType = hdrType;
  inputs.sourceHdrType = cache.GetVideoSourceHdrType();
  inputs.outputMode = outputMode;
  inputs.wideGamutSdr = hdrType == StreamHdrType::HDR_TYPE_NONE &&
                        s_currentColorPrimaries.load(std::memory_order_relaxed) == AVCOL_PRI_BT2020;
  inputs.explicitVpHdr10 = s_explicitVpHdr10.load(std::memory_order_relaxed);
  if (aml_display_edid_ready())
  {
    const auto caps = CServiceBroker::GetWinSystem()->GetDisplayHDRCapabilities();
    inputs.hdrPq = aml_display_support_hdr_pq();
    inputs.hlg = caps.SupportsHLG();
    inputs.vivid = caps.SupportsHDRVivid() &&
                   (aml_hdrvivid_is_pq(hdrType) ? inputs.hdrPq : inputs.hlg);
    inputs.dvStd = aml_display_support_dv_std();
    inputs.dvLl = aml_display_support_dv_ll();
  }
  inputs.configuredDvType = aml_dv_type();
  const auto preview = aml_dv_get_desktop_preview();
  inputs.configuredVp = preview ? preview->vp
                                : settings()->GetInt(
                                      CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  if (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
      aml_vs10_vp_supported(inputs.configuredVp, inputs.hdrPq, inputs.dvLl))
  {
    const auto& display = CDisplaySettings::GetInstance();
    const auto& res = display.GetResolutionInfo(display.GetCurrentResolution());
    const auto vp = aml_dv_vp_for_timing(inputs.configuredVp, kernel_display_is_4k_50_60());
    inputs.vpWireUsable =
        aml_resolve_hdmi_wire_plan(res, {}, DOLBY_VISION_OUTPUT_MODE_IPT, aml_dv_type_for_vp(vp),
                                  vp, AML_HDMI_FMT_AUTO).verified;
  }
  return aml_resolve_vs10_actions(inputs);
}

AmlVs10Actions aml_dv_get_vs10_actions(unsigned int outputMode)
{
  return aml_dv_get_vs10_actions(CServiceBroker::GetDataCacheCore().GetVideoHdrType(), outputMode);
}

void aml_dv_set_vs10_mode(AmlVs10Action action)
{
  CDVCoreGuard lock(__FUNCTION__);
  if (!lock.Owns())
    return;

  auto& cache = CServiceBroker::GetDataCacheCore();
  const auto hdrType = cache.GetVideoHdrType();
  const auto actions = aml_dv_get_vs10_actions(hdrType, aml_dv_effective_output_mode());
  // Keep the legacy DV command usable as a request for native output on DV sources.
  if (action == AmlVs10Action::DV && actions.dvSource)
    action = AmlVs10Action::Original;
  if (!actions.IsAvailable(action))
  {
    if (action != AmlVs10Action::Original && aml_dv_playback_active() && aml_dv_enabled() &&
        !cache.IsVideoHwDecoder())
    {
      CLog::Log(LOGINFO, "Declining VS10 conversion for software-decoded video");
      CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Info, g_localizeStrings.Get(60344),
                                            g_localizeStrings.Get(60345));
    }
    return;
  }

  if (s_hdrPolicyCookie.load(std::memory_order_acquire))
  {
    std::lock_guard<std::mutex> policyLock(s_hdrPolicyMutex);
    amdv_hdr_policy_config config{};
    config.version = AMDV_HDR_POLICY_VERSION;
    config.flags = AMDV_POLICY_F_UPDATE_OVERRIDE;
    config.session_cookie = s_hdrPolicyCookie.load(std::memory_order_relaxed);
    config.action_override = static_cast<uint8_t>(action) + AMDV_VS10_OVERRIDE_ORIGINAL;
    if (config.session_cookie && aml_dv_send_hdr_policy(config))
    {
      s_hdrPolicyOverride = config.action_override;
      s_dvOutputGeneration.fetch_add(1, std::memory_order_release);
    }
    return;
  }

  unsigned int mode = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  switch (action)
  {
    case AmlVs10Action::Original:
      if (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
        mode = DOLBY_VISION_OUTPUT_MODE_IPT;
      break;
    case AmlVs10Action::SDR:
      mode = DOLBY_VISION_OUTPUT_MODE_SDR10;
      break;
    case AmlVs10Action::HDR10:
      mode = DOLBY_VISION_OUTPUT_MODE_HDR10;
      break;
    case AmlVs10Action::DV:
      mode = DOLBY_VISION_OUTPUT_MODE_IPT;
      break;
  }

  std::optional<unsigned int> applied;
  if (mode != DOLBY_VISION_OUTPUT_MODE_BYPASS)
  {
    const bool force = action == AmlVs10Action::SDR || action == AmlVs10Action::HDR10;
    const AmlVs10LiveRequest request{action, hdrType, actions.nativeDvType, actions.originalVp};
    applied = aml_dv_on_impl(mode, force, nullptr, nullptr, nullptr, nullptr, &request);
  }
  else if (aml_is_dv_enable() || aml_tx_has_dv_transport(aml_read_hdmi_tx_wire_state()))
  {
    if (aml_dv_off_impl(false, false, hdrType))
      applied = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  }
  else if (aml_dv_update_disc_vsif_hold(DOLBY_VISION_OUTPUT_MODE_BYPASS))
  {
    applied = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  }

  const unsigned int actual = applied ? *applied : aml_live_dv_output_mode();
  aml_set_linux_osd_sdr8(hdrType, 0, actual);
  aml_apply_pq_output_state(hdrType, 0, actual);
  s_dvOutputGeneration.fetch_add(1, std::memory_order_release);
  if (!applied)
    CLog::Log(LOGWARNING, "VS10 output request for {} did not verify (engine mode {})",
              aml_dv_output_mode_to_string(mode), aml_dv_output_mode_to_string(actual));
}

static bool aml_dv_open_impl(StreamHdrType hdrType,
                             unsigned int bitDepth,
                             AVColorPrimaries colorPrimaries,
                             bool swDecoded,
                             bool allowDeferred,
                             uint32_t wireCookie,
                             const RESOLUTION_INFO* targetRes = nullptr,
                             const std::string* targetMode = nullptr,
                             const AmlDvRuntimePlan* precomputedPlan = nullptr,
                             std::optional<unsigned int>* pendingIptExit = nullptr,
                             uint64_t* openedGeneration = nullptr)
{
  if (allowDeferred)
  {
    // Queueing validation reports caps before the app thread checks the EDID
    // or settings. Only changes found by the validation can change policy.
    struct ValidationScope
    {
      explicit ValidationScope(bool queueOnly)
        : previous(s_hdrPolicyValidationQueued)
      {
        s_hdrPolicyValidationQueued = queueOnly;
      }
      ~ValidationScope() { s_hdrPolicyValidationQueued = previous; }
      const bool previous;
    } validation(wireCookie && !CServiceBroker::GetAppMessenger()->IsProcessThread());
    CDolbyVisionAML::ValidateOutputSettings();
  }

  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns())
  {
    logM(LOGERROR, "aml_dv_open: skipped, the DV-core lock holder is stalled");
    return false;
  }
  if (wireCookie && wireCookie != s_hdrPolicyCookie.load(std::memory_order_acquire))
    return false;

  if (allowDeferred)
  {
    s_pendingDeferredCloseGen.store(0, std::memory_order_release);
    s_pendingDvOutput.reset();
    const uint64_t generation = s_dvPlaybackSessionGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (openedGeneration)
      *openedGeneration = generation;
    s_dvPlaybackActive.store(true, std::memory_order_release);
    if (aml_dv_is_desktop_preview_active())
    {
      aml_dv_clear_desktop_preview();
      aml_dv_on_playback_started_during_preview();
    }
  }
  const auto t_open_start = std::chrono::steady_clock::now();

  s_currentColorPrimaries = colorPrimaries;
  s_dvOutputGeneration.fetch_add(1, std::memory_order_release);

  const unsigned int stream_vs10_mode = precomputedPlan ? precomputedPlan->sourceOutputMode
                                                       : aml_vs10_by_hdrtype(hdrType, bitDepth);
  if (stream_vs10_mode != DOLBY_VISION_OUTPUT_MODE_IPT &&
      stream_vs10_mode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
    aml_dv_clear_stream_metadata();

  vs10_conversion.store(aml_vs10_output_converts_stream(hdrType, stream_vs10_mode),
                        std::memory_order_relaxed);

  enum DV_MODE dv_mode(aml_dv_mode());
  const unsigned int live_mode = aml_dv_dolby_vision_mode();
  const bool entering_ipt = !swDecoded && dv_mode != DV_MODE_OFF &&
      (stream_vs10_mode == DOLBY_VISION_OUTPUT_MODE_IPT ||
       stream_vs10_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL) &&
      (!aml_is_dv_enable() ||
       (live_mode != DOLBY_VISION_OUTPUT_MODE_IPT &&
        live_mode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL));
  if (entering_ipt && allowDeferred)
  {
    if (auto* window = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem()))
    {
      window->PrepareVideoModeSwitch();
      auto& cache = CServiceBroker::GetDataCacheCore();
      if (settings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) !=
              ADJUST_REFRESHRATE_OFF &&
          cache.GetVideoFps() > 0 && cache.GetVideoWidth() > 0 && cache.GetVideoHeight() > 0)
      {
        s_pendingDvOutput = PendingDvOutput{hdrType, bitDepth, colorPrimaries,
                                            s_dvPlaybackSessionGen.load(std::memory_order_relaxed),
                                            wireCookie};
        aml_dv_trigger_update_resolution(StreamHdrType::HDR_TYPE_DOLBYVISION);
        if (window->DeferVideoModeSwitch())
        {
          logM(LOGDEBUG, "DV startup output queued for adjacent target mode activation");
          return true;
        }
        s_pendingDvOutput.reset();
      }
    }
  }
  const bool bypassWcg = stream_vs10_mode == DOLBY_VISION_OUTPUT_MODE_SDR10 &&
                         hdrType == StreamHdrType::HDR_TYPE_NONE && colorPrimaries == AVCOL_PRI_BT2020;
  const bool nativeOutput = dv_mode == DV_MODE_OFF || swDecoded || bypassWcg ||
                            stream_vs10_mode == DOLBY_VISION_OUTPUT_MODE_BYPASS;
  if (nativeOutput && !aml_dv_update_disc_vsif_hold(DOLBY_VISION_OUTPUT_MODE_BYPASS))
    return false;
  CLog::Log(LOGDEBUG, "AMLUtils::{} - Checking DV for DV mode: [{}], DV type: [{}]", __FUNCTION__, aml_dv_mode_to_string(dv_mode), aml_dv_type_to_string(aml_dv_type()));
  if (dv_mode == DV_MODE_ON || dv_mode == DV_MODE_ON_DEMAND)
  {
    if (nativeOutput && aml_is_dv_enable() && !aml_set_osd_pq_bypass(aml_has_hdr10_graphics(hdrType)))
    {
      aml_apply_pq_output_state(hdrType, bitDepth);
      return false;
    }

    if (swDecoded)
    {
      logM(LOGINFO, "aml_dv_open: software-decoded video, forcing VS10 Bypass (no hardware video layer)");
      if (aml_is_dv_enable())
        aml_dv_off();
      else
        write_current_resolution_ini();
      aml_set_linux_osd_sdr8(hdrType, bitDepth);
      aml_apply_pq_output_state(hdrType, bitDepth);
      return true;
    }

    if (bypassWcg)
    {
      logM(LOGDEBUG, "SDR BT.2020 detected, bypassing VS10 SDR10 to preserve gamut");
      if (aml_is_dv_enable())
        aml_dv_off();
      else
        write_current_resolution_ini();
      aml_set_linux_osd_sdr8(hdrType, bitDepth);
      aml_apply_pq_output_state(hdrType, bitDepth);
      const auto open_ms_early = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_open_start).count();
      logM(LOGDEBUG, "aml_dv_open TIMING: total={}ms hdrType={} bitDepth={} exit=SDR_BT2020_BYPASS",
           open_ms_early, static_cast<int>(hdrType), bitDepth);
      return true;
    }

    unsigned int vs10_mode = stream_vs10_mode;
    if (vs10_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS)
    {
      aml_set_linux_osd_sdr8(hdrType, bitDepth, vs10_mode);
      if (dv_mode == DV_MODE_ON_DEMAND)
        aml_dv_reset_osd_max();
      const auto applied =
          aml_dv_on_impl(vs10_mode, false, targetRes, targetMode, precomputedPlan, pendingIptExit,
                         nullptr, wireCookie != 0);
      vs10_mode = applied ? *applied : aml_live_dv_output_mode();
      aml_set_linux_osd_sdr8(hdrType, bitDepth, vs10_mode);
      if (!applied)
      {
        aml_apply_pq_output_state(hdrType, bitDepth, vs10_mode);
        return false;
      }
    }
    else
    {
      if (aml_is_dv_enable())
        aml_dv_off();
      else
        write_current_resolution_ini();
      aml_set_linux_osd_sdr8(hdrType, bitDepth);
    }

    bool content_is_dv(hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION);
    CLog::Log(LOGDEBUG, "AMLUtils::{} - DV is [{}], requested with vs10 mode: [{}], set for: [{}]",  __FUNCTION__, aml_is_dv_enable(), aml_dv_output_mode_to_string(vs10_mode), content_is_dv ? "content" : "mapping");
  }
  else
  {
    aml_set_linux_osd_sdr8(hdrType, bitDepth);
    write_current_resolution_ini();
  }

  aml_apply_pq_output_state(hdrType, bitDepth);

  const auto open_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t_open_start).count();
  logM(LOGDEBUG, "aml_dv_open TIMING: total={}ms hdrType={} bitDepth={} dv_mode={} dv_engaged={}",
       open_ms, static_cast<int>(hdrType), bitDepth,
       static_cast<int>(dv_mode), aml_is_dv_enable());
  return true;
}

uint64_t aml_dv_open(StreamHdrType hdrType,
                 unsigned int bitDepth,
                 AVColorPrimaries colorPrimaries,
                 bool swDecoded,
                 uint32_t wireCookie)
{
  uint64_t generation = 0;
  aml_dv_open_impl(hdrType, bitDepth, colorPrimaries, swDecoded, true, wireCookie,
                   nullptr, nullptr, nullptr, nullptr, &generation);
  return generation;
}

bool aml_dv_can_keep_native_sdr(uint64_t generation,
                                unsigned int bitDepth,
                                bool bt2020,
                                uint32_t hdrCookie)
{
  CDVCoreGuard lock(__FUNCTION__, CDVCoreGuard::Acquire::TryOnce);
  if (!lock.Owns() || !generation || !aml_dv_playback_active() ||
      aml_dv_playback_session_generation() != generation || s_pendingDvOutput ||
      s_pendingDeferredCloseGen.load(std::memory_order_acquire) == generation ||
      hdrCookie != s_hdrPolicyCookie.load(std::memory_order_acquire) || aml_is_dv_enable() ||
      bt2020 != (s_currentColorPrimaries.load(std::memory_order_relaxed) == AVCOL_PRI_BT2020))
    return false;

  const auto vs10Mode = aml_vs10_by_hdrtype(StreamHdrType::HDR_TYPE_NONE, bitDepth);
  return aml_dv_mode() == DV_MODE_OFF || vs10Mode == DOLBY_VISION_OUTPUT_MODE_BYPASS ||
         (vs10Mode == DOLBY_VISION_OUTPUT_MODE_SDR10 && bt2020); // Native WCG bypass.
}

static bool aml_dv_pending_output_current(const PendingDvOutput& pending)
{
  return s_dvPlaybackActive.load(std::memory_order_relaxed) &&
         pending.playbackGeneration == s_dvPlaybackSessionGen.load(std::memory_order_relaxed) &&
         (!pending.wireCookie ||
          pending.wireCookie == s_hdrPolicyCookie.load(std::memory_order_acquire));
}

bool aml_dv_decoder_enabled()
{
  CDVCoreGuard dvlock(__FUNCTION__);
  return dvlock.Owns() &&
         (aml_is_dv_enable() ||
          (s_pendingDvOutput && aml_dv_pending_output_current(*s_pendingDvOutput)));
}

static bool aml_dv_precheck_pending_output(const RESOLUTION_INFO& res,
                                           const std::string& logicalTargetMode,
                                           AmlDvRuntimePlan* outPlan = nullptr,
                                           bool* outHasPending = nullptr)
{
  if (outHasPending)
    *outHasPending = false;
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns())
    return false;
  if (!s_pendingDvOutput || !aml_dv_pending_output_current(*s_pendingDvOutput))
    return true;

  const auto pending = s_pendingDvOutput.value();
  if (aml_dv_mode() == DV_MODE_OFF)
    return true;

  const unsigned int targetMode = aml_vs10_by_hdrtype(pending.hdrType, pending.bitDepth);
  if (targetMode == DOLBY_VISION_OUTPUT_MODE_BYPASS)
    return true;
  if (targetMode == DOLBY_VISION_OUTPUT_MODE_SDR10 &&
      pending.hdrType == StreamHdrType::HDR_TYPE_NONE &&
      pending.colorPrimaries == AVCOL_PRI_BT2020)
    return true;

  const int sourceMaxPq =
      static_cast<int>(CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata().source_max_pq);
  const bool isDvSource = (pending.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION);
  const bool isVs10Conversion = aml_vs10_output_converts_stream(pending.hdrType, targetMode);
  const AmlDvRuntimePlan plan = aml_resolve_dv_runtime_plan(
      targetMode, isDvSource, isVs10Conversion, sourceMaxPq, res, logicalTargetMode, true);
  if (!plan.wirePlan.verified)
  {
    CLog::Log(LOGWARNING,
              "aml_dv_precheck_pending_output: rejecting unverified pending DV wire plan before activation "
              "(target={} dvMode={} dvType={} dvVp={} attr={} force422={})",
              logicalTargetMode, plan.effectiveMode, static_cast<int>(plan.dvType), plan.dvVp,
              plan.wirePlan.fmtAttr, plan.wirePlan.force422);
    return false;
  }
  if (outPlan)
    *outPlan = plan;
  if (outHasPending)
    *outHasPending = true;
  return true;
}

static bool aml_dv_apply_pending_output_for_target(const RESOLUTION_INFO* targetRes,
                                                   const std::string* targetMode,
                                                   const AmlDvRuntimePlan* precomputedPlan,
                                                   std::optional<unsigned int>* pendingIptExit = nullptr)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns() || !s_pendingDvOutput)
    return false;
  const auto pending = s_pendingDvOutput.value();
  s_pendingDvOutput.reset();
  if (!aml_dv_pending_output_current(pending))
    return false;

  struct TargetModeScope
  {
    const bool previous{s_dvTargetModeFollows};
    explicit TargetModeScope(bool follows) { s_dvTargetModeFollows = follows; }
    ~TargetModeScope() { s_dvTargetModeFollows = previous; }
  } targetModeScope(targetRes && targetMode);
  logM(LOGDEBUG, "DV startup output activation adjacent to target mode write");
  return aml_dv_open_impl(pending.hdrType, pending.bitDepth, pending.colorPrimaries, false, false,
                          pending.wireCookie, targetRes, targetMode, precomputedPlan, pendingIptExit) &&
         aml_is_dv_enable() &&
         (!precomputedPlan || aml_dv_dolby_vision_mode() == precomputedPlan->effectiveMode);
}

bool aml_dv_apply_pending_output()
{
  return aml_dv_apply_pending_output_for_target(nullptr, nullptr, nullptr);
}

static void aml_dv_close_impl(uint64_t closeGen)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns())
  {
    // Do NOT clear s_dvPlaybackActive or cancel mode switch while DV-core lock is held by an
    // active/stalled call; defer teardown keyed to this exact playback session generation.
    aml_dv_defer_close(closeGen);
    logM(LOGERROR, "aml_dv_close: deferred for session gen={}, the DV-core lock holder is stalled",
         closeGen);
    return;
  }

  // Re-verify inside DV-core lock so a delayed/raced close can never tear down a newer session.
  if (!s_dvPlaybackActive.load(std::memory_order_acquire) ||
      s_dvPlaybackSessionGen.load(std::memory_order_acquire) != closeGen)
  {
    if (s_pendingDeferredCloseGen.load(std::memory_order_acquire) == closeGen)
      s_pendingDeferredCloseGen.store(0, std::memory_order_release);
    logM(LOGDEBUG, "aml_dv_close: skipping stale close for session gen={} (active={} curGen={})",
         closeGen, s_dvPlaybackActive.load(std::memory_order_acquire),
         s_dvPlaybackSessionGen.load(std::memory_order_acquire));
    return;
  }

  // Keep cancellation inside DV-core lock and only for the validated session being closed.
  struct CancelPendingModeSwitch
  {
    ~CancelPendingModeSwitch()
    {
      if (auto* window = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem()))
        window->CancelVideoModeSwitch();
    }
  } cancelPendingModeSwitch;

  s_pendingDeferredCloseGen.store(0, std::memory_order_release);
  s_dvPlaybackActive.store(false, std::memory_order_release);
  s_dvPlaybackSessionGen.fetch_add(1, std::memory_order_acq_rel);
  const auto t_close_start = std::chrono::steady_clock::now();
  s_pendingDvOutput.reset();

  s_currentColorPrimaries = AVCOL_PRI_UNSPECIFIED;
  s_dvOutputGeneration.fetch_add(1, std::memory_order_release);

  unsigned int existing_mode = aml_dv_dolby_vision_mode();
  const unsigned int gui_output_mode = aml_dv_gui_output_mode();
  const bool gui_wants_dv = (gui_output_mode == DOLBY_VISION_OUTPUT_MODE_IPT);
  const bool gui_wants_engine = (gui_output_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS);
  const DV_TYPE target_gui_type = aml_dv_type();
  const unsigned int expected_gui_mode =
      (gui_wants_dv && target_gui_type == DV_TYPE_DISPLAY_LED)
          ? DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL
          : gui_output_mode;

  bool gui_keep_ok = false;
  if (aml_is_dv_enable() && aml_dv_active_video_processor_mode() == 0 && gui_wants_engine &&
      existing_mode == expected_gui_mode)
  {
    const auto desktopProfMode = aml_display_profile_mode(gui_output_mode, target_gui_type);
    const auto desktopProf = aml_load_desktop_effective_display_profile(desktopProfMode);
    const RESOLUTION_INFO curRes = CDisplaySettings::GetInstance().GetResolutionInfo(
        CDisplaySettings::GetInstance().GetCurrentResolution());
    const std::string curModeStr =
        CSysfsPath("/sys/class/display/mode").GetOrDefault<std::string>();
    const int curFrac = aml_has_frac_rate_policy()
                            ? CSysfsPath("/sys/class/amhdmitx/amhdmitx0/frac_rate_policy")
                                  .Get<int>()
                                  .value_or(-1)
                            : -1;
    const auto plan = aml_resolve_hdmi_wire_plan(
        curRes, curModeStr, gui_output_mode, target_gui_type, 0, desktopProf.hdmiFormat, false);
    const AmlHdmiTxWireState liveTx = aml_read_hdmi_tx_wire_state();
    gui_keep_ok = aml_tx_matches_wire_plan(liveTx, expected_gui_mode, plan, liveTx.edidGen,
                                           curModeStr, curFrac);
  }

  if (gui_keep_ok)
  {
    aml_set_linux_osd_sdr8(StreamHdrType::HDR_TYPE_NONE, 0, gui_output_mode);
    aml_apply_pq_output_state(StreamHdrType::HDR_TYPE_NONE, 0, gui_output_mode);
    aml_dv_set_osd_max(aml_dv_osd_max_nits(gui_output_mode));
    const auto close_ms_early = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t_close_start).count();
    logM(LOGDEBUG, "aml_dv_close TIMING: total={}ms existing_mode={} gui_mode={} exit=GUI_keep",
         close_ms_early, aml_dv_output_mode_to_string(existing_mode),
         aml_dv_gui_mode_to_string(aml_dv_gui_mode()));
    return;
  }

  const bool sink_supports_dv = aml_display_support_dv_std() || aml_display_support_dv_ll();
  if (s_dvDiscSession && aml_is_dv_enable() && aml_dv_enabled() && !gui_wants_engine &&
      sink_supports_dv &&
      ((existing_mode == DOLBY_VISION_OUTPUT_MODE_IPT) || (existing_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)))
  {
    aml_set_linux_osd_sdr8(StreamHdrType::HDR_TYPE_NONE, 0, DOLBY_VISION_OUTPUT_MODE_IPT);
    aml_apply_pq_output_state(StreamHdrType::HDR_TYPE_NONE, 0, DOLBY_VISION_OUTPUT_MODE_IPT);
    aml_dv_reset_osd_max();
    const auto close_ms_keep = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t_close_start).count();
    logM(LOGDEBUG, "aml_dv_close TIMING: total={}ms existing_mode={} gui_mode={} exit=disc_session_keep",
         close_ms_keep, aml_dv_output_mode_to_string(existing_mode),
         aml_dv_gui_mode_to_string(aml_dv_gui_mode()));
    return;
  }

  if (!gui_wants_engine)
    aml_set_linux_osd_sdr8(StreamHdrType::HDR_TYPE_NONE, 0);

  // Decoder close can disable the engine before Kodi clears the active VP.
  const bool needsDvCleanup = aml_is_dv_enable() || aml_dv_active_video_processor_mode() != 0;
  bool forceGuiRestart = false;
  if (needsDvCleanup)
  {
    // A desktop engine starts from a clean state when the live wire cannot be kept.
    aml_dv_off(!gui_wants_engine);
    forceGuiRestart = gui_wants_engine;
  }
  else if (CServiceBroker::GetDataCacheCore().GetVideoHdrType() != StreamHdrType::HDR_TYPE_NONE &&
           !gui_wants_engine)
  {
    CSysfsPath(DV_ENABLE_PATH, "N");
    aml_sync_gui_core2_sdr();
  }

  if (aml_kodi_restore_cd_cs() && !aml_is_dv_enable() && !gui_wants_engine)
  {
    write_current_resolution_ini();
    logM(LOGINFO, "write_current_resolution_ini()");
  }

  if (!gui_wants_engine)
    aml_apply_pq_output_state(StreamHdrType::HDR_TYPE_NONE, 0);

  aml_dv_start(forceGuiRestart);

  const auto close_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t_close_start).count();
  logM(LOGDEBUG, "aml_dv_close TIMING: total={}ms existing_mode={} gui_mode={} dv_engaged_after={}",
       close_ms, aml_dv_output_mode_to_string(existing_mode),
       aml_dv_gui_mode_to_string(aml_dv_gui_mode()), aml_is_dv_enable());
}

void aml_dv_close(uint64_t generation)
{
  aml_dv_close_impl(generation ? generation : aml_dv_playback_session_generation());
}

void aml_dv_defer_close(uint64_t generation)
{
  if (generation == aml_dv_playback_session_generation())
  {
    uint64_t pending = s_pendingDeferredCloseGen.load(std::memory_order_acquire);
    while (pending < generation &&
           !s_pendingDeferredCloseGen.compare_exchange_weak(pending, generation))
    {
    }
  }
}

bool aml_dv_playback_active()
{
  return s_dvPlaybackActive.load(std::memory_order_acquire);
}

uint64_t aml_dv_playback_session_generation()
{
  return s_dvPlaybackSessionGen.load(std::memory_order_acquire);
}

void aml_dv_process_deferred_close()
{
  const uint64_t pendingGen = s_pendingDeferredCloseGen.load(std::memory_order_acquire);
  if (pendingGen == 0)
    return;

  CDVCoreGuard dvlock(__FUNCTION__, CDVCoreGuard::Acquire::TryOnce);
  if (!dvlock.Owns())
    return;

  if (s_pendingDeferredCloseGen.load(std::memory_order_acquire) != pendingGen)
    return;
  if (s_dvPlaybackSessionGen.load(std::memory_order_acquire) == pendingGen &&
      s_dvPlaybackActive.load(std::memory_order_acquire))
  {
    logM(LOGINFO, "aml_dv_process_deferred_close: completing deferred close for session gen={}",
         pendingGen);
    aml_dv_close_impl(pendingGen);
  }
  else
  {
    s_pendingDeferredCloseGen.store(0, std::memory_order_release);
  }
}

void aml_dv_restore_gui_osd_max()
{
  if (aml_dv_mode() != DV_MODE_ON)
    return;

  CDVCoreGuard dvlock(__FUNCTION__, CDVCoreGuard::Acquire::Abortable);
  if (!dvlock.Owns())
  {
    logM(LOGERROR, "aml_dv_restore_gui_osd_max: skipped, the DV-core lock holder is stalled");
    return;
  }

  if (!aml_is_dv_enable() || aml_dv_playback_active())
  {
    logM(LOGDEBUG, "aml_dv_restore_gui_osd_max: skipped, dv_engaged={} playback_active={}",
         aml_is_dv_enable(), aml_dv_playback_active());
    return;
  }

  aml_dv_reset_osd_max();
  logM(LOGDEBUG, "aml_dv_restore_gui_osd_max: GUI OSD luminance restored");
}

void aml_dv_set_osd_max(int max)
{
  static std::mutex osdMaxLock;
  static int lastMax = -1;
  std::lock_guard<std::mutex> lock(osdMaxLock);
  if (max == lastMax)
    return;
  lastMax = max;
  // Set the OSD DV graphic max.
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_graphic_max", max);
}

int aml_dv_sdr_boost_param()
{
  int mode = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST);
  if (mode == 2)
    return settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS);
  return mode;
}

void aml_dv_set_sdr_source_max_nits(int value)
{
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_sdr_src_max_nits", value);
}

void aml_dv_push_hdr10_dynamic_l1()
{
  CSysfsPath l1Mode{"/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_l1_mode"};
  if (!l1Mode.Exists())
    return;

  const auto s = settings();
  if (!s)
    return;

  const bool enabled = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1);
  const bool dvEnabled = aml_dv_enabled();
  const int dvVp = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  const bool active = enabled && dvEnabled && dvVp == 0;

  l1Mode.Set(active ? 1 : 0);
}

void aml_dv_push_osd_srgb()
{
  CSysfsPath osdSrgb{"/sys/module/amdolby_vision/parameters/xbmc_osd_g2l_srgb"};
  if (!osdSrgb.Exists())
    return;

  const auto s = settings();
  if (!s)
    return;

  osdSrgb.Set(s->GetBool(CSettings::SETTING_VIDEOSCREEN_GUISRGBTRANSFER) ? 1 : 0);
}

bool aml_is_dv_enable()
{
  CSysfsPath dolby_vision_enable{DV_ENABLE_PATH};
  return (dolby_vision_enable.Exists() && StringUtils::EqualsNoCase(dolby_vision_enable.Get<std::string>().value(), "Y"));
}

static void aml_display_mode_round_trip(const char* fn)
{
  CAmlDvWireStep step("mode_round_trip");
  CSysfsPath display_mode{"/sys/class/display/mode"};
  if (!display_mode.Exists()) return;
  CAmlHdmiWireGuard wire(__FUNCTION__);
  const std::string cur = display_mode.Get<std::string>().value_or("");
  if (cur != "null" && !cur.empty())
  {
    display_mode.Set(cur);
    return;
  }
  std::lock_guard<std::mutex> lk(s_lastDisplayModeMutex);
  if (!s_lastDisplayMode.empty() && s_lastDisplayMode != "null")
  {
    logM(LOGWARNING,
         "display/mode read as '{}' during round-trip from {} — recovering to last-known [{}]",
         cur.empty() ? "(empty)" : cur, fn, s_lastDisplayMode);
    display_mode.Set(s_lastDisplayMode);
  }
  else
  {
    logM(LOGWARNING,
         "display/mode read as '{}' during round-trip from {} — no last-known mode to recover to; skipping write",
         cur.empty() ? "(empty)" : cur, fn);
  }
}

void aml_dv_display_trigger()
{
  CDVCoreGuard dvlock(__FUNCTION__, CDVCoreGuard::Acquire::Abortable);
  if (!dvlock.Owns())
  {
    s_dvTriggerPending.store(true, std::memory_order_relaxed);
    return;
  }
  if (aml_is_dv_enable())
    aml_display_mode_round_trip(__FUNCTION__);
}

void aml_dv_display_trigger_tick()
{
  aml_dv_process_deferred_close();
  aml_dv_service_hdr_route();
  if (s_pendingPqOutputState.load(std::memory_order_relaxed))
  {
    static int64_t nextOsdCheck = 0;
    const int64_t now = aml_steady_ms();
    if (now >= nextOsdCheck)
    {
      nextOsdCheck = now + kDvTriggerRetryMs;
      CDVCoreGuard dvlock(__FUNCTION__, CDVCoreGuard::Acquire::TryOnce);
      if (dvlock.Owns() && s_pendingPqOutputState.load(std::memory_order_relaxed))
      {
        const auto hdrType = aml_dv_playback_active()
                                 ? CServiceBroker::GetDataCacheCore().GetVideoHdrType()
                                 : StreamHdrType::HDR_TYPE_NONE;
        aml_apply_pq_output_state(hdrType);
      }
    }
  }

  if (!s_dvTriggerPending.load(std::memory_order_relaxed))
    return;

  static int64_t s_nextAttemptMs = 0;
  static int s_deferredAttempts = 0;
  const int64_t now = aml_steady_ms();
  if (now < s_nextAttemptMs)
    return;
  s_nextAttemptMs = now + kDvTriggerRetryMs;

  {
    CDVCoreGuard dvlock(__FUNCTION__, CDVCoreGuard::Acquire::TryOnce);
    if (dvlock.Owns())
    {
      s_dvTriggerPending.store(false, std::memory_order_relaxed);
      s_deferredAttempts = 0;
      if (aml_is_dv_enable())
        aml_display_mode_round_trip(__FUNCTION__);
      return;
    }
  }

  if (++s_deferredAttempts < kDvTriggerRetryGiveUp)
    return;

  s_deferredAttempts = 0;
  s_dvTriggerPending.store(false, std::memory_order_relaxed);
  const char* holder = s_dvCoreHolder.load(std::memory_order_relaxed);
  logM(LOGWARNING,
       "DV display trigger: DV-core lock still held by {} after {}ms deferred, re-asserting the "
       "display mode without it",
       holder ? holder : "<unknown>", kDvTriggerRetryMs * kDvTriggerRetryGiveUp);
  if (aml_is_dv_enable())
    aml_display_mode_round_trip(__FUNCTION__);
}

void aml_dv_display_auto_now()
{
  // hdmi tx store attr "now" - will trigger set_disp_mode_auto.
  CAmlDvWireStep step("attr_now");
  CAmlHdmiWireGuard wire(__FUNCTION__);
  CSysfsPath attr{"/sys/class/amhdmitx/amhdmitx0/attr"};
  if (attr.Exists()) attr.Set("now");
}

void aml_dv_start(bool force)
{
  const unsigned int mode = aml_dv_gui_output_mode();
  if (mode == DOLBY_VISION_OUTPUT_MODE_BYPASS)
    return;

  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns())
  {
    logM(LOGERROR, "aml_dv_start: skipped, the DV-core lock holder is stalled");
    return;
  }
  aml_dv_set_osd_max(aml_dv_osd_max_nits(mode));
  aml_set_linux_osd_sdr8(StreamHdrType::HDR_TYPE_NONE, 0, mode);
  const unsigned int actual = aml_dv_on(mode, force);
  if (actual != mode)
    aml_set_linux_osd_sdr8(StreamHdrType::HDR_TYPE_NONE, 0, actual);
  aml_apply_pq_output_state(StreamHdrType::HDR_TYPE_NONE, 0, actual);
}

static bool aml_flush_desktop_hdr_sdr(unsigned int edidGen, uint64_t playbackGen, uint64_t previewGen)
{
  const auto stillTarget = [=](const AmlHdmiTxWireState& tx)
  {
    return tx.valid && tx.curVic > 0 && !tx.dvEnabled && tx.edidGen == edidGen &&
           !aml_dv_playback_active() && aml_dv_playback_session_generation() == playbackGen &&
           s_desktopPreviewGeneration.load(std::memory_order_acquire) == previewGen &&
           aml_dv_gui_output_mode() == DOLBY_VISION_OUTPUT_MODE_BYPASS;
  };

  constexpr auto configPath = "/sys/class/amhdmitx/amhdmitx0/config";
  constexpr int lateArmRetries = 2;
  auto tx = aml_read_hdmi_tx_wire_state();
  for (int attempt = 0; attempt <= lateArmRetries; ++attempt)
  {
    if (!stillTarget(tx))
      return false;
    if (tx.hdrSdrPendingMs <= 0 && StringUtils::EqualsNoCase(tx.eotf, "SDR"))
      return true;

    if (attempt == 0 || tx.hdrSdrPendingMs != 0)
    {
      if (!aml_write_hdmi_setting(configPath, "flush_hdr_sdr"))
        return false;
      tx = aml_read_hdmi_tx_wire_state();
      if (!stillTarget(tx))
        return false;
    }
    if (StringUtils::EqualsNoCase(tx.eotf, "SDR"))
      return true;
    if (attempt == lateArmRetries)
      break;

    // A late VSYNC can arm the handoff after the first flush. Wait about one 24 Hz frame per retry.
    usleep(45000);
    tx = aml_read_hdmi_tx_wire_state();
  }
  return false;
}

// The caller owns the DV-core lock and has checked that playback is inactive.
static bool aml_dv_apply_desktop_bypass(bool flushHdrSdr)
{
  std::optional<CAmlHdmiWireGuard> wire;
  if (flushHdrSdr)
  {
    wire.emplace(__FUNCTION__);
    if (!wire->Serialised())
      return false;
    aml_dv_refresh_edid_generation();
  }
  const unsigned int edidGen = aml_dv_edid_generation();
  const uint64_t playbackGen = aml_dv_playback_session_generation();
  const uint64_t previewGen = s_desktopPreviewGeneration.load(std::memory_order_acquire);

  aml_set_linux_osd_sdr8(StreamHdrType::HDR_TYPE_NONE, 0);
  const bool wasDvEnabled = aml_is_dv_enable();
  if (wasDvEnabled)
    aml_dv_off_impl(true, flushHdrSdr);
  const bool restoredFormat = aml_kodi_restore_cd_cs();
  if (flushHdrSdr && !aml_flush_desktop_hdr_sdr(edidGen, playbackGen, previewGen))
    logM(LOGDEBUG, "{}: SDR DRM handoff has not been verified before timing readback", __FUNCTION__);
  if ((restoredFormat || wasDvEnabled) && !aml_is_dv_enable())
    write_current_resolution_ini();
  aml_apply_pq_output_state(StreamHdrType::HDR_TYPE_NONE, 0);
  return true;
}

bool aml_dv_apply_desktop_start(bool force, bool flushHdrSdr)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns())
  {
    logM(LOGERROR, "aml_dv_apply_desktop_start: skipped, the DV-core lock holder is stalled");
    return false;
  }
  if (s_dvPlaybackActive.load(std::memory_order_acquire))
  {
    aml_dv_mark_deferred_desktop_reconcile(flushHdrSdr);
    return false;
  }

  const unsigned int target = aml_dv_gui_output_mode();
  if (target == DOLBY_VISION_OUTPUT_MODE_BYPASS)
    return aml_dv_apply_desktop_bypass(flushHdrSdr);

  const unsigned int current =
      aml_is_dv_enable() ? aml_dv_dolby_vision_mode() : DOLBY_VISION_OUTPUT_MODE_BYPASS;
  const auto type = aml_dv_type();
  const unsigned int expected =
      (target == DOLBY_VISION_OUTPUT_MODE_IPT && type == DV_TYPE_DISPLAY_LED)
          ? DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL
          : target;
  if (aml_is_dv_enable() && (force || current != expected))
    aml_dv_off(false);
  aml_dv_start(force);
  return true;
}

namespace
{
constexpr auto DV_L5_SUBS_PATH = "/sys/module/amdolby_vision/parameters/dolby_vision_subtitles";
constexpr auto DV_L5_OSD_PATH = "/sys/module/amdolby_vision/parameters/dolby_vision_xbmc_osd";
std::mutex s_dvL5SignalMutex;
std::optional<bool> s_dvL5Subtitles;
std::optional<bool> s_dvL5Osd;

void WriteL5Signal(const char* path, std::optional<bool>& last, bool active)
{
  if (last == active)
    return;
  CSysfsPath(path, active);
  last = active;
}
} // namespace

void aml_dv_set_subtitles(bool visible)
{
  std::lock_guard lock(s_dvL5SignalMutex);
  WriteL5Signal(DV_L5_SUBS_PATH, s_dvL5Subtitles, visible);
}

void aml_dv_reset_l5_signals()
{
  std::lock_guard lock(s_dvL5SignalMutex);
  s_dvL5Subtitles.reset();
  s_dvL5Osd.reset();
  WriteL5Signal(DV_L5_SUBS_PATH, s_dvL5Subtitles, false);
  WriteL5Signal(DV_L5_OSD_PATH, s_dvL5Osd, false);
}

int aml_dv_l5_subs_signal_mode()
{
  const auto s = settings();
  if (!s)
    return 1;
  return s->GetInt(CSettings::SETTING_SUBTITLES_DOLBYVISION_L5_SIGNAL_MODE);
}

void aml_dv_push_l5_flags()
{
  const auto s = settings();
  if (!s)
    return;

  const bool dv_source_level_5 = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5);
  const bool dv_source_level_5_osdst = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST);
  const int dv_l5_subs_signal_mode_val = dv_source_level_5 ? aml_dv_l5_subs_signal_mode() : 0;

  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5", dv_source_level_5);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5_osd_st", dv_source_level_5_osdst);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5_subs_st", dv_l5_subs_signal_mode_val > 0);
}

void aml_dv_set_xbmc_osd(bool osd_active)
{
  std::lock_guard lock(s_dvL5SignalMutex);
  WriteL5Signal(DV_L5_OSD_PATH, s_dvL5Osd, osd_active);
}

bool aml_dv_enabled()
{
  if (const auto preview = aml_dv_get_desktop_preview())
    return preview->enabled;
  return settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED);
}

enum DV_GUI_MODE aml_dv_gui_mode()
{
  if (!aml_dv_enabled())
    return DV_GUI_SDR;
  const auto preview = aml_dv_get_desktop_preview();
  const int cfgVp = preview ? preview->vp
                            : settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  if (cfgVp != 0)
    return DV_GUI_SDR;
  const int raw = preview ? preview->guiMode
                          : settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE);
  return static_cast<DV_GUI_MODE>(std::clamp(raw, 0, static_cast<int>(DV_GUI_DV)));
}

unsigned int aml_dv_gui_output_mode()
{
  switch (aml_dv_gui_mode())
  {
    case DV_GUI_HDR10:
      return aml_display_support_hdr_pq() ? DOLBY_VISION_OUTPUT_MODE_HDR10
                                          : DOLBY_VISION_OUTPUT_MODE_BYPASS;
    case DV_GUI_DV:
      return (aml_display_support_dv_std() || aml_display_support_dv_ll())
                 ? DOLBY_VISION_OUTPUT_MODE_IPT
                 : DOLBY_VISION_OUTPUT_MODE_BYPASS;
    case DV_GUI_SDR:
    default:
      return DOLBY_VISION_OUTPUT_MODE_BYPASS;
  }
}

enum DV_MODE aml_dv_mode()
{
  if (!aml_dv_enabled())
    return DV_MODE_OFF;
  if (aml_dv_gui_output_mode() != DOLBY_VISION_OUTPUT_MODE_BYPASS)
    return DV_MODE_ON;
  return DV_MODE_ON_DEMAND;
}

enum DV_TYPE aml_dv_type()
{
  if (const auto preview = aml_dv_get_desktop_preview())
    return static_cast<DV_TYPE>(preview->type);
  return static_cast<DV_TYPE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE));
}

static bool aml_display_edid_ready()
{
  return aml_display_connected() &&
         CSysfsPath("/sys/class/amhdmitx/amhdmitx0/edid_parsing")
                 .Get<std::string>()
                 .value_or("") == "ok";
}

unsigned int aml_vs10_by_setting(const std::string setting)
{
  const auto s = settings();
  const bool isSdrSetting =
      (setting == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8 ||
       setting == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);

  const unsigned int mode = static_cast<unsigned int>(s->GetInt(setting));
  if (mode == DOLBY_VISION_OUTPUT_MODE_IPT || mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
  {
    if (aml_display_edid_ready())
    {
      const bool dvSupported = aml_display_support_dv_std() || aml_display_support_dv_ll();
      if (!dvSupported)
      {
        if (isSdrSetting)
          return DOLBY_VISION_OUTPUT_MODE_BYPASS;
        const bool hdrPq = aml_display_support_hdr_pq();
        if (hdrPq && setting == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV)
        {
          const int vp = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
          if (vp == 1 || vp == 2)
            return mode; // The VP uses IPT internally for HDR10 output.
        }
        return hdrPq ? DOLBY_VISION_OUTPUT_MODE_HDR10 : DOLBY_VISION_OUTPUT_MODE_SDR10;
      }
    }
  }
  else if (mode == DOLBY_VISION_OUTPUT_MODE_HDR10 && aml_display_edid_ready() &&
           !aml_display_support_hdr_pq())
  {
    return isSdrSetting ? DOLBY_VISION_OUTPUT_MODE_BYPASS : DOLBY_VISION_OUTPUT_MODE_SDR10;
  }

  return mode;
}

void aml_dv_enable_fel() 
{
  CSysfsPath("/sys/class/amdolby_vision/debug", "enable_fel 1");  
}

void aml_hevc_nal_skip_policy(const int value) 
{
  CSysfsPath("/sys/module/amvdec_h265/parameters/nal_skip_policy", value);  
}

static bool aml_dv_has_hdr10_graphics(const DOVIStreamInfo& doviStreamInfo)
{
  if (!doviStreamInfo.has_config)
    return false;

  switch (doviStreamInfo.dovi.dv_profile)
  {
    case 7:
      return true;
    case 8:
    case 10:
      return doviStreamInfo.dovi.dv_bl_signal_compatibility_id == 1 ||
             doviStreamInfo.dovi.dv_bl_signal_compatibility_id == 6;
    default:
      return false;
  }
}

static bool aml_has_hdr10_graphics(StreamHdrType hdrType)
{
  if (aml_hdrvivid_is_pq(hdrType))
    return true;
  switch (hdrType)
  {
    case StreamHdrType::HDR_TYPE_HDR10:
    case StreamHdrType::HDR_TYPE_HDR10PLUS:
      return true;
    case StreamHdrType::HDR_TYPE_DOLBYVISION:
    {
      auto& cache = CServiceBroker::GetDataCacheCore();
      const auto info = cache.GetVideoDoViStreamInfo();
      if (info.has_config)
        return aml_dv_has_hdr10_graphics(info);

      // Blu-ray/Annex B can identify DV without a container configuration
      // record. Use explicit HDR10 base-layer VUI, not a guessed DV profile.
      // Missing tags, HLG, full-range IPT and known non-HDR10 profiles must
      // not enter this fallback.
      return cache.GetVideoColorPrimaries() == AVCOL_PRI_BT2020 &&
             cache.GetVideoColorTransferCharacteristic() == AVCOL_TRC_SMPTE2084 &&
             cache.GetVideoColorSpace() == AVCOL_SPC_BT2020_NCL &&
             cache.GetVideoColorRange() == AVCOL_RANGE_MPEG;
    }
    default:
      return false;
  }
}

bool aml_gui_pq_is_final_stage()
{
  return s_guiPqIsFinalStage.load(std::memory_order_relaxed);
}

static bool aml_dv_hdr_or_dv_content(StreamHdrType hdrType)
{
  switch (hdrType)
  {
    case StreamHdrType::HDR_TYPE_DOLBYVISION:
    case StreamHdrType::HDR_TYPE_HDR10:
    case StreamHdrType::HDR_TYPE_HDR10PLUS:
    case StreamHdrType::HDR_TYPE_HLG:
    case StreamHdrType::HDR_TYPE_HDR_VIVID:
      return true;
    default:
      return false;
  }
}

static bool aml_dv_hdr_output_mode(unsigned int mode)
{
  return mode == DOLBY_VISION_OUTPUT_MODE_IPT ||
         mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
         mode == DOLBY_VISION_OUTPUT_MODE_HDR10;
}

static unsigned int aml_gui_vs10_mode(std::optional<unsigned int> override_mode)
{
  // Only explicit handoffs may describe an engine that has not started yet.
  // Stored per-source conversion preferences are not the current output mode.
  if (aml_dv_mode() == DV_MODE_OFF)
    return DOLBY_VISION_OUTPUT_MODE_BYPASS;
  if (override_mode)
    return *override_mode;
  return aml_is_dv_enable() ? aml_dv_dolby_vision_mode()
                            : DOLBY_VISION_OUTPUT_MODE_BYPASS;
}

static bool aml_dv_use_sdr_gui(StreamHdrType hdrType, unsigned int mode)
{
  // A graphics plane has one transfer function. Mixed HDR playback needs PQ
  // graphics; idle and SDR playback can leave transfer/gamut mapping to Core2.
  return aml_dv_hdr_output_mode(mode) &&
         (!aml_dv_playback_active() || !aml_dv_hdr_or_dv_content(hdrType)) &&
         CSysfsPath(DV_OSD_SDR8_PATH).Exists();
}

static std::atomic<bool> s_guiHardwareSdr{false};

bool aml_gui_uses_hardware_sdr()
{
  return s_guiHardwareSdr.load(std::memory_order_relaxed);
}

bool aml_gui_uses_core2_sdr()
{
  return s_guiCore2Sdr.load(std::memory_order_relaxed);
}

void aml_set_linux_osd_sdr8(StreamHdrType hdrType, unsigned int /* bitDepth */,
                            std::optional<unsigned int> override_mode)
{
  const unsigned int vs10_mode = aml_gui_vs10_mode(override_mode);

  bool sdr8;
  if (aml_dv_use_sdr_gui(hdrType, vs10_mode))
    sdr8 = true;
  else if (vs10_mode == DOLBY_VISION_OUTPUT_MODE_BYPASS)
    sdr8 = (hdrType == StreamHdrType::HDR_TYPE_NONE) ||
           (hdrType == StreamHdrType::HDR_TYPE_HLG) ||
           (hdrType == StreamHdrType::HDR_TYPE_HDR_VIVID && !aml_hdrvivid_is_pq(hdrType));
  else if (vs10_mode == DOLBY_VISION_OUTPUT_MODE_SDR10)
    sdr8 = true;
  else
    sdr8 = false;

  CSysfsPath osdSdr8{DV_OSD_SDR8_PATH};
  if (osdSdr8.Exists())
  {
    const auto previous = osdSdr8.Get<std::string>();
    const bool wasSdr8 = previous && (*previous == "Y" || *previous == "1");
    osdSdr8.Set(sdr8);
    const bool dvEnabled = aml_sync_gui_core2_sdr();
    if (sdr8 && dvEnabled)
      aml_dv_reset_osd_max();
    if (previous && wasSdr8 != sdr8 && dvEnabled)
    {
      // The parameter has no setter callback. Re-evaluate Core2's g_format
      // without reloading HDMI or waiting for the next video frame.
      aml_dv_toggle_frame(aml_dv_dolby_vision_mode());
    }
  }
  else
    s_guiCore2Sdr.store(false, std::memory_order_relaxed);
  logComponentM(LOGDEBUG, LOGVIDEO, "amdolby_vision aml_linux_osd_sdr8 [{}]", sdr8 ? "true" : "false");
}

void aml_set_transfer_pq(StreamHdrType hdrType, unsigned int /* bitDepth */,
                         std::optional<unsigned int> override_mode)
{
  const unsigned int vs10_mode = aml_gui_vs10_mode(override_mode);
  const bool hardwareSdr = aml_dv_use_sdr_gui(hdrType, vs10_mode);
  s_guiHardwareSdr.store(hardwareSdr, std::memory_order_relaxed);
  // Match Core2's input format; the HDMI output remains Dolby Vision.
  if (hardwareSdr)
  {
    CServiceBroker::GetWinSystem()->GetGfxContext().SetTransferPQ(false);
    logM(LOGDEBUG, "DV GUI: SDR RGB rendered directly, Core2 performs output transfer");
    return;
  }

  // Configure GUI/OSD for HDR PQ when display is in HDR PQ mode
  bool hdr_display(CServiceBroker::GetWinSystem()->IsHDRDisplay() || aml_display_support_dv());
  const bool dv_on = vs10_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS;
  bool hdr(false);

  if (dv_on)
    hdr = aml_dv_hdr_output_mode(vs10_mode);
  else if (hdr_display) // Native passthrough, without a Core2 conversion.
  {
    // TODO: any need to test display supports each hdr content (inc fallback) specifically?
    hdr = ((hdrType != StreamHdrType::HDR_TYPE_NONE) &&
           (hdrType != StreamHdrType::HDR_TYPE_HLG) &&
           (hdrType != StreamHdrType::HDR_TYPE_HDR_VIVID || aml_hdrvivid_is_pq(hdrType)));
  }

  CLog::Log(LOGDEBUG, "AMLUtils::{} - {}DV support, {}, HDR type is {}, transfer PQ is {}",
          __FUNCTION__,
          aml_support_dolby_vision() ? "" : "no ",
          dv_on ? "enabled" : "disabled",
          CStreamDetails::HdrTypeToString(hdrType),
          hdr ? "set" : "not set");

  CServiceBroker::GetWinSystem()->GetGfxContext().SetTransferPQ(hdr);

  const bool hlg_output = hdr_display &&
                          (hdrType == StreamHdrType::HDR_TYPE_HLG ||
                           (hdrType == StreamHdrType::HDR_TYPE_HDR_VIVID && !aml_hdrvivid_is_pq(hdrType))) &&
                          !dv_on;
  if (hlg_output)
    CServiceBroker::GetWinSystem()->GetGfxContext().SetGuiHdr(GuiHdr::HDR);
}

static StreamHdrType aml_get_final_hdr_type(StreamHdrType hdrType, unsigned int bitDepth)
{
  if ((hdrType == StreamHdrType::HDR_TYPE_NONE) || !aml_is_dv_enable())
    return hdrType;

  switch (aml_vs10_by_hdrtype(hdrType, bitDepth))
  {
    case DOLBY_VISION_OUTPUT_MODE_IPT:
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      return StreamHdrType::HDR_TYPE_DOLBYVISION;
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
      return StreamHdrType::HDR_TYPE_HDR10;
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
      return StreamHdrType::HDR_TYPE_NONE;
    case DOLBY_VISION_OUTPUT_MODE_BYPASS:
    default:
      return hdrType;
  }
}

StreamHdrType aml_get_output_hdr_type(StreamHdrType sourceType)
{
  switch (aml_dv_effective_output_mode())
  {
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
      return StreamHdrType::HDR_TYPE_HDR10;
    case DOLBY_VISION_OUTPUT_MODE_IPT:
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      return StreamHdrType::HDR_TYPE_DOLBYVISION;
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
      return StreamHdrType::HDR_TYPE_NONE;
    default:
      break;
  }

  // Without DV processing, HDR10-compatible DV uses the base-layer output.
  // Select the HDR10 GUI controls rather than the source's DV controls.
  // Do not infer HDR10 for Profile 5 or HLG/SDR-compatible base layers.
  if (sourceType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
      aml_has_hdr10_graphics(sourceType))
    return StreamHdrType::HDR_TYPE_HDR10;

  return sourceType;
}

static GuiHdr aml_gui_hdr(StreamHdrType hdrType, unsigned int bitDepth)
{
  if (aml_has_hdr10_graphics(hdrType))
    return GuiHdr::HDR_PQ;

  if ((hdrType != StreamHdrType::HDR_TYPE_NONE) ||
      (aml_get_final_hdr_type(hdrType, bitDepth) != StreamHdrType::HDR_TYPE_NONE))
    return GuiHdr::HDR;

  return GuiHdr::SDR;
}

[[maybe_unused]] static void aml_set_gui_hdr(StreamHdrType hdrType, unsigned int bitDepth)
{
  const GuiHdr guiHdr = aml_gui_hdr(hdrType, bitDepth);
  CServiceBroker::GetWinSystem()->GetGfxContext().SetGuiHdr(guiHdr);
}

bool aml_has_frac_rate_policy()
{
  static const bool hasFracRatePolicy =
      CSysfsPath("/sys/class/amhdmitx/amhdmitx0/frac_rate_policy").Exists();
  return hasFracRatePolicy;
}

void aml_video_mute(bool mute)
{
  static int _mute = -1;

  if (_mute == -1 || (_mute != !!mute))
  {
    _mute = !!mute;
    CSysfsPath("/sys/class/amhdmitx/amhdmitx0/vid_mute", _mute);
    CLog::Log(LOGDEBUG, "AMLUtils::{} - {} video", __FUNCTION__, mute ? "mute" : "unmute");
  }
}

void aml_set_audio_passthrough(bool passthrough)
{
  CSysfsPath("/sys/class/audiodsp/digital_raw", (passthrough ? 2 : 0));
}

void aml_set_3d_video_mode(unsigned int mode, bool framepacking_support, int view_mode)
{
  int fd;
  if ((fd = open("/dev/amvideo", O_RDWR)) >= 0)
  {
    if (ioctl(fd, AMSTREAM_IOC_SET_3D_TYPE, mode) != 0)
      CLog::Log(LOGERROR, "AMLUtils::{} - unable to set 3D video mode 0x%x", __FUNCTION__, mode);
    close(fd);

    CSysfsPath("/sys/module/amvideo/parameters/framepacking_support", framepacking_support ? 1 : 0);
    CSysfsPath("/sys/module/amvdec_h264mvc/parameters/view_mode", view_mode);
  }
}

void aml_probe_hdmi_audio()
{
  // Audio {format, channel, freq, cce}
  // {1, 7, 7f, 7}
  // {7, 5, 1e, 0}
  // {2, 5, 7, 0}
  // {11, 7, 7e, 1}
  // {10, 7, 6, 0}
  // {12, 7, 7e, 0}

  int fd = open("/sys/class/amhdmitx/amhdmitx0/edid", O_RDONLY);
  if (fd >= 0)
  {
    char valstr[1024] = {0};

    read(fd, valstr, sizeof(valstr) - 1);
    valstr[strlen(valstr)] = '\0';
    close(fd);

    std::vector<std::string> probe_str = StringUtils::Split(valstr, "\n");

    for (std::vector<std::string>::const_iterator i = probe_str.begin(); i != probe_str.end(); ++i)
    {
      if (i->find("Audio") == std::string::npos)
      {
        for (auto j = i + 1; j != probe_str.end(); ++j)
        {
          if      (j->find("{1,")  != std::string::npos)
            printf(" PCM found {1,\n");
          else if (j->find("{2,")  != std::string::npos)
            printf(" AC3 found {2,\n");
          else if (j->find("{3,")  != std::string::npos)
            printf(" MPEG1 found {3,\n");
          else if (j->find("{4,")  != std::string::npos)
            printf(" MP3 found {4,\n");
          else if (j->find("{5,")  != std::string::npos)
            printf(" MPEG2 found {5,\n");
          else if (j->find("{6,")  != std::string::npos)
            printf(" AAC found {6,\n");
          else if (j->find("{7,")  != std::string::npos)
            printf(" DTS found {7,\n");
          else if (j->find("{8,")  != std::string::npos)
            printf(" ATRAC found {8,\n");
          else if (j->find("{9,")  != std::string::npos)
            printf(" One_Bit_Audio found {9,\n");
          else if (j->find("{10,") != std::string::npos)
            printf(" Dolby found {10,\n");
          else if (j->find("{11,") != std::string::npos)
            printf(" DTS_HD found {11,\n");
          else if (j->find("{12,") != std::string::npos)
            printf(" MAT found {12,\n");
          else if (j->find("{13,") != std::string::npos)
            printf(" ATRAC found {13,\n");
          else if (j->find("{14,") != std::string::npos)
            printf(" WMA found {14,\n");
          else
            break;
        }
        break;
      }
    }
  }
}

int aml_axis_value(AML_DISPLAY_AXIS_PARAM param)
{
  std::string axis;
  int value[8];

  CSysfsPath display_axis{"/sys/class/display/axis"};
  if (display_axis.Exists())
    axis = display_axis.Get<std::string>().value();

  sscanf(axis.c_str(), "%d %d %d %d %d %d %d %d", &value[0], &value[1], &value[2], &value[3], &value[4], &value[5], &value[6], &value[7]);

  return value[param];
}

bool aml_display_is_widescreen()
{
  bool is_widescreen = true;
  CSysfsPath edid{"/sys/class/amhdmitx/amhdmitx0/edid"};

  if (edid.Exists())
  {
    auto valstr = edid.Get<std::string>();
    size_t pos = valstr ? valstr->find("size(mm):") : std::string::npos;
    if (pos != std::string::npos)
    {
      int width_mm = 0, height_mm = 0;
      if (sscanf(valstr->c_str() + pos, "size(mm): %d x %d", &width_mm, &height_mm) == 2 &&
          width_mm > 0 && height_mm > 0)
      {
        float ratio = static_cast<float>(width_mm) / height_mm;
        is_widescreen = ratio > 1.65f;
        logM(LOGDEBUG, "display {} widescreen ({}x{}mm)", is_widescreen ? "is" : "is not",
             width_mm, height_mm);
      }
    }
  }

  return is_widescreen;
}

bool aml_mode_to_resolution(const char *mode, RESOLUTION_INFO &res)
{
  res.iWidth = 0;
  res.iHeight= 0;

  if(!mode)
    return false;

  const bool nativeGui = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);
  std::string fromMode = mode;
  StringUtils::Trim(fromMode);
  // strips, for example, 720p* to 720p
  // the * indicate the 'native' mode of the display
  if (StringUtils::EndsWith(fromMode, "*"))
    fromMode.erase(fromMode.size() - 1);

  if (StringUtils::EqualsNoCase(fromMode, "panel"))
  {
    res.iWidth = aml_axis_value(AML_DISPLAY_AXIS_PARAM_WIDTH);
    res.iHeight= aml_axis_value(AML_DISPLAY_AXIS_PARAM_HEIGHT);
    res.iScreenWidth = aml_axis_value(AML_DISPLAY_AXIS_PARAM_WIDTH);
    res.iScreenHeight= aml_axis_value(AML_DISPLAY_AXIS_PARAM_HEIGHT);
    res.fRefreshRate = 60;
    res.dwFlags = D3DPRESENTFLAG_PROGRESSIVE;
  }
  else if (StringUtils::EqualsNoCase(fromMode, "4k2ksmpte") || StringUtils::EqualsNoCase(fromMode, "smpte24hz"))
  {
    res.iWidth = nativeGui ? 4096 : 1920;
    res.iHeight= nativeGui ? 2160 : 1080;
    res.iScreenWidth = 4096;
    res.iScreenHeight= 2160;
    res.fRefreshRate = 24;
    res.dwFlags = D3DPRESENTFLAG_PROGRESSIVE;
  }
  else
  {
    int width = 0, height = 0, rrate = 60;
    char smode[2] = { 0 };

    if (sscanf(fromMode.c_str(), "%dx%dp%dhz", &width, &height, &rrate) == 3)
    {
      *smode = 'p';
    }
    else if (sscanf(fromMode.c_str(), "%d%1[ip]%dhz", &height, smode, &rrate) >= 2)
    {
      switch (height)
      {
        case 480:
        case 576:
          width = 720;
          break;
        case 720:
          width = 1280;
          break;
        case 1080:
          width = 1920;
          break;
        case 2160:
          width = 3840;
          break;
      }
    }
    else if (sscanf(fromMode.c_str(), "%dcvbs", &height) == 1)
    {
      width = 720;
      *smode = 'i';
      rrate = (height == 576) ? 50 : 60;
    }
    else if (sscanf(fromMode.c_str(), "4k2k%d", &rrate) == 1)
    {
      width = 3840;
      height = 2160;
      *smode = 'p';
    }
    else
    {
      return false;
    }

    res.iWidth = nativeGui ? width : std::min(width, 1920);
    res.iHeight= nativeGui ? height : std::min(height, 1080);
    res.iScreenWidth = width;
    res.iScreenHeight = height;
    res.dwFlags = (*smode == 'p') ? D3DPRESENTFLAG_PROGRESSIVE : D3DPRESENTFLAG_INTERLACED;

    switch (rrate)
    {
      case 23:
      case 29:
      case 59:
        res.fRefreshRate = (float)((rrate + 1)/1.001f);
        break;
      default:
        res.fRefreshRate = (float)rrate;
        break;
    }
  }

  res.bFullScreen   = true;
  res.iSubtitles    = (int)(0.965 * res.iHeight);
  res.fPixelRatio   = 1.0f;
  if (res.iScreenWidth == 720 && (res.iScreenHeight == 480 || res.iScreenHeight == 576))
  {
    const bool is4x3 = fromMode.find("cvbs") != std::string::npos ||
                       fromMode.find("_4x3") != std::string::npos ||
                       !aml_display_is_widescreen();
    res.fPixelRatio = (is4x3 ? (4.0f / 3.0f) : (16.0f / 9.0f)) *
                      res.iScreenHeight / res.iScreenWidth;
  }
  res.strId         = fromMode;
  res.strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen",
                                          res.iScreenWidth, res.iScreenHeight, res.fRefreshRate,
                                          res.dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");

  if (fromMode.find("FramePacking") != std::string::npos)
  {
    res.iBlanking = res.iScreenHeight == 1080 ? 45 : 30;
    res.dwFlags |= D3DPRESENTFLAG_MODE3DFP;
  }

  if (fromMode.find("TopBottom") != std::string::npos)
    res.dwFlags |= D3DPRESENTFLAG_MODE3DTB;

  if (fromMode.find("SidebySide") != std::string::npos)
    res.dwFlags |= D3DPRESENTFLAG_MODE3DSBS;

  return ((res.iWidth > 0) && (res.iHeight > 0));
}

bool aml_get_native_resolution(RESOLUTION_INFO &res)
{
  std::string mode;
  CSysfsPath display_mode{"/sys/class/display/mode"};
  if (display_mode.Exists())
    mode = display_mode.Get<std::string>().value();
  bool result = aml_mode_to_resolution(mode.c_str(), res);

  if (aml_has_frac_rate_policy())
  {
    int fractional_rate = 0;
    CSysfsPath frac_rate_policy{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    if (frac_rate_policy.Exists())
      fractional_rate = frac_rate_policy.Get<int>().value();
    if (fractional_rate == 1)
      res.fRefreshRate /= 1.001f;
  }

  return result;
}

static bool aml_set_display_resolution_impl(const RESOLUTION_INFO& res,
                                            const std::string& framebufferName,
                                            bool forceModeSwitch,
                                            std::optional<int> stereoMode,
                                            bool applyPendingOutput);

bool aml_set_native_resolution(const RESOLUTION_INFO& res,
                               std::string framebuffer_name,
                               int stereo_mode,
                               bool force_mode_switch,
                               bool apply_pending_output)
{
  if (!aml_set_display_resolution_impl(res, framebuffer_name, force_mode_switch, stereo_mode,
                                       apply_pending_output))
    return false;
  if (stereo_mode != RENDER_STEREO_MODE_OFF)
    CSysfsPath("/sys/class/amhdmitx/amhdmitx0/phy", 1);

  aml_handle_scale(res);
  return true;
}

bool aml_probe_resolutions(std::vector<RESOLUTION_INFO> &resolutions)
{
  std::string valstr, addstr;

  CSysfsPath user_dcapfile{CSpecialProtocol::TranslatePath("special://home/userdata/disp_cap")};

  if (!user_dcapfile.Exists())
  {
    CSysfsPath dcapfile{"/sys/class/amhdmitx/amhdmitx0/disp_cap"};
    if (dcapfile.Exists())
      valstr = dcapfile.Get<std::string>().value();
    else
      return false;

    CSysfsPath vesa{"/flash/vesa.enable"};
    if (vesa.Exists())
    {
      CSysfsPath vesa_cap{"/sys/class/amhdmitx/amhdmitx0/vesa_cap"};
      if (vesa_cap.Exists())
      {
        addstr = vesa_cap.Get<std::string>().value();
        valstr += "\n" + addstr;
      }
    }

    CSysfsPath custom_mode{"/sys/class/amhdmitx/amhdmitx0/custom_mode"};
    if (custom_mode.Exists())
    {
      addstr = custom_mode.Get<std::string>().value();
      valstr += "\n" + addstr;
    }

    CSysfsPath user_daddfile{CSpecialProtocol::TranslatePath("special://home/userdata/disp_add")};
    if (user_daddfile.Exists())
    {
      addstr = user_daddfile.Get<std::string>().value();
      valstr += "\n" + addstr;
    }
  }
  else
    valstr = user_dcapfile.Get<std::string>().value();

  if (aml_display_support_3d())
  {
    CSysfsPath user_dcapfile_3d{CSpecialProtocol::TranslatePath("special://home/userdata/disp_cap_3d")};
    if (!user_dcapfile_3d.Exists())
    {
      CSysfsPath dcapfile3d{"/sys/class/amhdmitx/amhdmitx0/disp_cap_3d"};
      if (dcapfile3d.Exists())
      {
        addstr = dcapfile3d.Get<std::string>().value();
        valstr += "\n" + addstr;
      }
    }
    else
      valstr = user_dcapfile_3d.Get<std::string>().value();
  }

  std::vector<std::string> probe_str = StringUtils::Split(valstr, "\n");

  resolutions.clear();
  RESOLUTION_INFO res;
  for (std::vector<std::string>::const_iterator i = probe_str.begin(); i != probe_str.end(); ++i)
  {
    if (((StringUtils::StartsWith(i->c_str(), "4k2k")) && (aml_support_h264_4k2k() > AML_NO_H264_4K2K)) || !(StringUtils::StartsWith(i->c_str(), "4k2k")))
    {
      if (aml_mode_to_resolution(i->c_str(), res))
        resolutions.push_back(res);

      if (aml_has_frac_rate_policy())
      {
        // Add fractional frame rates: 23.976, 29.97 and 59.94 Hz
        switch ((int)res.fRefreshRate)
        {
          case 24:
          case 30:
          case 60:
            res.fRefreshRate /= 1.001f;
            res.strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res.iScreenWidth, res.iScreenHeight, res.fRefreshRate,
              res.dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");
            resolutions.push_back(res);
            break;
        }
      }
    }
  }
  return resolutions.size() > 0;
}

static unsigned int aml_active_vp_for_timing(const RESOLUTION_INFO& res, const std::string& mode)
{
  const unsigned int vp = aml_dv_active_video_processor_mode();
  if (vp < 4 || vp > 7)
    return vp;

  // VP6/7 are the bandwidth-limited variants of VP4/5 at 4K50/60.
  return (aml_mode_is_4k_50_60(res, mode) ? 6u : 4u) + (vp & 1u);
}

bool aml_can_set_display_resolution(const RESOLUTION_INFO& res, bool force_mode_switch)
{
  std::string mode = res.strId;
  const std::vector<std::string> parts = StringUtils::Split(mode, ' ');
  if (parts.size() > 1)
    mode = parts[0];
  const std::string logical_target_mode = mode;

  bool hasPendingPlan = false;
  if (!aml_dv_precheck_pending_output(res, logical_target_mode, nullptr, &hasPendingPlan))
    return false;
  if (hasPendingPlan)
    return true;

  if (!aml_is_dv_enable())
    return true;

  CSysfsPath display_mode{"/sys/class/display/mode"};
  if (!display_mode.Exists())
    return true;
  const std::string cur_mode = display_mode.Get<std::string>().value_or("");
  CSysfsPath amhdmitx0_custom_mode{"/sys/class/amhdmitx/amhdmitx0/custom_mode"};
  const std::string custom_mode =
      amhdmitx0_custom_mode.Exists() ? amhdmitx0_custom_mode.Get<std::string>().value_or("") : "";
  if (custom_mode == mode)
    mode = "custombuilt";

  bool frac_rate_will_switch = false;
  const int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  if (aml_has_frac_rate_policy())
  {
    int cur_fractional_rate = fractional_rate;
    CSysfsPath amhdmitx0_frac_rate_policy{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    if (amhdmitx0_frac_rate_policy.Exists())
      cur_fractional_rate = amhdmitx0_frac_rate_policy.Get<int>().value_or(fractional_rate);
    frac_rate_will_switch = ((cur_fractional_rate != fractional_rate) || force_mode_switch);
  }

  const bool will_set_mode = (cur_mode != mode || frac_rate_will_switch);
  if (!will_set_mode)
    return true;

  const unsigned int dv_wire_vp = aml_active_vp_for_timing(res, logical_target_mode);
  const unsigned int dv_wire_mode = aml_dv_dolby_vision_mode();
  DV_TYPE dv_wire_type = aml_dv_type();
  if (dv_wire_vp > 2)
    dv_wire_type = DV_TYPE_PLAYER_LED_LLDV;
  else if (dv_wire_vp == 1)
    dv_wire_type = DV_TYPE_PLAYER_LED_HDR;
  else if (dv_wire_vp == 2)
    dv_wire_type = DV_TYPE_PLAYER_LED_HDR2;
  const auto profMode = aml_display_profile_mode(dv_wire_mode, dv_wire_type);
  const auto prof = aml_dv_playback_active()
                        ? aml_load_display_profile(profMode)
                        : aml_load_desktop_effective_display_profile(profMode);
  const AmlHdmiWirePlan plan = aml_resolve_hdmi_wire_plan(
      res, logical_target_mode, dv_wire_mode, dv_wire_type, dv_wire_vp, prof.hdmiFormat, false);
  if (!plan.verified)
  {
    CLog::Log(LOGWARNING,
              "aml_can_set_display_resolution: rejecting unverified DV wire plan before EGL/HW teardown "
              "(target={} dvMode={} dvType={} dvVp={} attr={} force422={})",
              logical_target_mode, dv_wire_mode, static_cast<int>(dv_wire_type), dv_wire_vp,
              plan.fmtAttr, plan.force422);
    return false;
  }
  return true;
}

bool aml_set_display_resolution(const RESOLUTION_INFO& res, std::string framebuffer_name,
                                bool force_mode_switch)
{
  return aml_set_display_resolution_impl(res, framebuffer_name, force_mode_switch, std::nullopt,
                                         true);
}

static bool aml_set_display_resolution_impl(const RESOLUTION_INFO& res,
                                            const std::string& framebufferName,
                                            bool force_mode_switch,
                                            std::optional<int> stereoMode,
                                            bool applyPendingOutput)
{
  const auto t_setdr_start = std::chrono::steady_clock::now();

  std::string mode = res.strId.c_str();
  std::string cur_mode;
  std::string pre_mode;
  std::string custom_mode;
  std::vector<std::string> _mode = StringUtils::Split(mode, ' ');
  std::string mode_options;

  if (_mode.size() > 1)
  {
    mode = _mode[0];
    unsigned int i = 1;
    while(i < (_mode.size() - 1))
    {
      if (i > 1)
        mode_options.append(" ");
      mode_options.append(_mode[i]);
      i++;
    }
    CLog::Log(LOGDEBUG, "{}: try to set mode: {} ({})", __FUNCTION__, mode.c_str(), mode_options.c_str());
  }
  else
    CLog::Log(LOGDEBUG, "{}: try to set mode: {}", __FUNCTION__, mode.c_str());

  const std::string logical_target_mode = mode;

  // Pre-validate pending DV output against the target timing BEFORE activating DV hardware,
  // and carry that exact target-timing plan into both activation and modeset.
  // Keep pending playback identity and activation stable across HDMI modeset.
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!dvlock.Owns())
    return false;
  CAmlHdmiWireGuard wire(__FUNCTION__);
  if (!wire.Serialised())
    return false;

  CSysfsPath display_mode{"/sys/class/display/mode"};
  AmlDvRuntimePlan pendingPlan;
  bool hasPendingPlan = false;
  std::optional<unsigned int> pendingIptExit;
  if (applyPendingOutput)
  {
    if (!aml_dv_precheck_pending_output(res, logical_target_mode, &pendingPlan, &hasPendingPlan))
      return false;
    if (hasPendingPlan && !display_mode.Exists())
      return false;
    if (!aml_dv_apply_pending_output_for_target(&res, &logical_target_mode,
                                               hasPendingPlan ? &pendingPlan : nullptr,
                                               &pendingIptExit) &&
        hasPendingPlan)
      return false;
  }

  if (display_mode.Exists())
    cur_mode = display_mode.Get<std::string>().value_or("");
  pre_mode = cur_mode;

  CSysfsPath amhdmitx0_custom_mode{"/sys/class/amhdmitx/amhdmitx0/custom_mode"};
  if (amhdmitx0_custom_mode.Exists())
    custom_mode = amhdmitx0_custom_mode.Get<std::string>().value_or("");

  if (custom_mode == mode)
  {
    mode = "custombuilt";
  }

  bool timingChanged = pre_mode != mode;
  bool frac_rate_will_switch = false;
  int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  if (aml_has_frac_rate_policy())
  {
    int cur_fractional_rate = fractional_rate;
    CSysfsPath amhdmitx0_frac_rate_policy{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    if (amhdmitx0_frac_rate_policy.Exists())
    {
      const auto cur = amhdmitx0_frac_rate_policy.Get<int>();
      if (cur.has_value())
        cur_fractional_rate = cur.value();
    }
    const bool fracRateChanged = cur_fractional_rate != fractional_rate;
    timingChanged |= fracRateChanged;
    frac_rate_will_switch = fracRateChanged || force_mode_switch;
  }

  const bool will_set_mode = display_mode.Exists() &&
                             (cur_mode != mode || frac_rate_will_switch || hasPendingPlan);
  bool prepared_dv_wire_plan = false;
  AmlHdmiWirePlan dv_wire_plan;
  unsigned int dv_wire_mode = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  DV_TYPE dv_wire_type = DV_TYPE_DISPLAY_LED;
  const unsigned int dv_wire_vp =
      hasPendingPlan ? pendingPlan.dvVp : aml_active_vp_for_timing(res, logical_target_mode);
  if (will_set_mode && aml_is_dv_enable())
  {
    if (hasPendingPlan)
    {
      dv_wire_mode = pendingPlan.effectiveMode;
      dv_wire_type = pendingPlan.dvType;
      dv_wire_plan = pendingPlan.wirePlan;
    }
    else
    {
      dv_wire_mode = aml_dv_dolby_vision_mode();
      dv_wire_type = aml_dv_type();
      if (dv_wire_vp > 2)
        dv_wire_type = DV_TYPE_PLAYER_LED_LLDV;
      else if (dv_wire_vp == 1)
        dv_wire_type = DV_TYPE_PLAYER_LED_HDR;
      else if (dv_wire_vp == 2)
        dv_wire_type = DV_TYPE_PLAYER_LED_HDR2;
      const auto profMode = aml_display_profile_mode(dv_wire_mode, dv_wire_type);
      const auto prof = aml_dv_playback_active()
                            ? aml_load_display_profile(profMode)
                            : aml_load_desktop_effective_display_profile(profMode);
      dv_wire_plan = aml_resolve_hdmi_wire_plan(
          res, logical_target_mode, dv_wire_mode, dv_wire_type, dv_wire_vp, prof.hdmiFormat, false);
    }
    if (!dv_wire_plan.verified)
    {
      CLog::Log(LOGWARNING,
                "aml_set_display_resolution: rejecting unverified DV wire plan before hardware write "
                "(target={} dvMode={} dvType={} dvVp={} attr={} force422={})",
                logical_target_mode, dv_wire_mode, static_cast<int>(dv_wire_type), dv_wire_vp,
                dv_wire_plan.fmtAttr, dv_wire_plan.force422);
      return false;
    }
    prepared_dv_wire_plan = true;
  }
  const bool managedStd = prepared_dv_wire_plan &&
                          dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL &&
                          dv_wire_type == DV_TYPE_DISPLAY_LED && aml_dv_playback_active() &&
                          s_hdrPolicyCookie.load(std::memory_order_acquire) != 0;

  if (stereoMode)
    aml_handle_display_stereo_mode(*stereoMode);

  if (prepared_dv_wire_plan)
  {
    if (dv_wire_vp != aml_dv_active_video_processor_mode())
    {
      if (!aml_write_hdmi_setting("/sys/module/amdolby_vision/parameters/xbmc_dv_vp", dv_wire_vp))
        return false;
      s_activeDvVpMode.store(dv_wire_vp, std::memory_order_release);
    }
    aml_apply_lldv_policy_regs(dv_wire_type, dv_wire_vp, dv_wire_plan.useLldvRgb444);
    {
      std::lock_guard<std::mutex> cdcs(s_cdCsStateMutex);
      aml_linux_force_422 = dv_wire_plan.force422;
      s_activeDvHdmiFormat.store(dv_wire_plan.activeHdmiFormat, std::memory_order_release);
      if (!pendingIptExit)
        s_lastAppliedWireAttr = dv_wire_plan.fmtAttr;
    }
    CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422", dv_wire_plan.force422);
    CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_deep_color", dv_wire_plan.coreDeepColor12);
    // Sync DV/LLDV VSIF tunnel mode BEFORE display_mode.Set("null"/mode) while VOUT vsync is active,
    // so hdmitx selects colourspace/colourdepth for the new VIC using the updated tunnel policy.
    if (!managedStd &&
        (dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_IPT ||
         dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL) &&
        cur_mode != "null" && !cur_mode.empty())
      aml_dv_toggle_frame(dv_wire_mode, true);
  }

  if (aml_has_frac_rate_policy() && frac_rate_will_switch)
  {
    CSysfsPath amhdmitx0_frac_rate_policy{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    cur_mode = "null";
    if (display_mode.Exists())
    {
      CAmlDvWireStep step("mode_null");
      if (!aml_write_hdmi_setting("/sys/class/display/mode", cur_mode))
        return false;
    }
    if (amhdmitx0_frac_rate_policy.Exists())
    {
      CAmlDvWireStep step("frac_rate");
      if (!aml_write_hdmi_setting("/sys/class/amhdmitx/amhdmitx0/frac_rate_policy", fractional_rate))
        return false;
    }
  }

  if (cur_mode != mode || hasPendingPlan)
  {
    if (display_mode.Exists())
    {
      const auto nativeWire = prepared_dv_wire_plan ? std::nullopt : aml_dv_native_hdr_wire_request();
      if (prepared_dv_wire_plan)
      {
        if (managedStd || pendingIptExit || !aml_dv_eotf_override_active() ||
            dv_wire_plan.useLldvRgb444 ||
            (dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_IPT && dv_wire_type == DV_TYPE_PLAYER_LED_LLDV))
        {
          CAmlDvWireStep step("attr_pre");
          if (!aml_write_hdmi_setting("/sys/class/amhdmitx/amhdmitx0/attr", dv_wire_plan.fmtAttr))
            return false;
        }
      }
      else if (!aml_dv_eotf_override_active())
      {
        const auto nativeHdr10Plus =
            nativeWire && (nativeWire->flags & AMDV_HDR_WIRE_F_HDR10PLUS)
                ? aml_resolve_native_hdr10plus_wire_plan(logical_target_mode)
                : AmlHdmiWirePlan{};
        const std::string fmt_attr = nativeHdr10Plus.verified
                                         ? nativeHdr10Plus.fmtAttr
                                         : compute_bandwidth_safe_fmt_attr(res, logical_target_mode);
        CAmlDvWireStep step("attr_pre");
        if (CSysfsPath("/sys/class/amhdmitx/amhdmitx0/attr").Exists() &&
            !aml_write_hdmi_setting("/sys/class/amhdmitx/amhdmitx0/attr", fmt_attr))
          return false;
      }
      const auto t_dm_start = std::chrono::steady_clock::now();
      {
        CAmlDvWireStep step("mode_target");
        if (!aml_write_hdmi_setting("/sys/class/display/mode", mode) ||
            display_mode.Get<std::string>().value_or("") != mode)
        {
          CLog::Log(LOGERROR, "Display did not apply mode {}", mode);
          return false;
        }
      }
      const auto dm_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t_dm_start).count();
      if (timingChanged)
        aml_dv_notify_display_caps_changed();
      if (nativeWire && (nativeWire->flags & AMDV_HDR_WIRE_F_COMMITTED) &&
          (nativeWire->family == AMDV_DYN_FMT_HDR10PLUS || nativeWire->family == AMDV_DYN_FMT_VIVID))
        aml_dv_ack_hdr_wire(*nativeWire, AMDV_HDR_WIRE_F_REPLAY);
      if (pendingIptExit)
      {
        if (!aml_request_dv_wire_packet() ||
            !aml_wait_ipt_exit_wire(dv_wire_mode, dv_wire_plan, *pendingIptExit, mode,
                                   aml_has_frac_rate_policy() ? fractional_rate : -1, false))
          return false;
        std::lock_guard<std::mutex> cdcs(s_cdCsStateMutex);
        s_lastAppliedWireAttr = dv_wire_plan.fmtAttr;
      }
      else if (managedStd)
      {
        aml_request_dv_wire_packet();
      }
      else if (prepared_dv_wire_plan && mode != "null" && !mode.empty() &&
          (dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_IPT ||
           dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
           dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_HDR10 ||
           dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_SDR10 ||
           dv_wire_mode == DOLBY_VISION_OUTPUT_MODE_SDR8))
      {
        // Re-emit the DV, HDR or SDR colour signalling onto the newly switched VIC.
        aml_dv_toggle_frame(dv_wire_mode, true);
      }
      logM(LOGDEBUG, "aml_set_display_resolution - display_mode.Set({}) took {}ms (cur_mode_was={})",
           mode, dm_ms, pre_mode);
    }
  }

  if (mode != "null" && !mode.empty())
  {
    std::lock_guard<std::mutex> lk(s_lastDisplayModeMutex);
    s_lastDisplayMode = mode;
  }

  aml_set_framebuffer_resolution(res, framebufferName);

  const auto setdr_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t_setdr_start).count();
  logComponentM(LOGDEBUG, LOGVIDEO, "aml_set_display_resolution TIMING: total={}ms mode={} cur_mode_was={} dv_on={} 4k_50_60={}",
       setdr_ms, mode, pre_mode, aml_is_dv_enable(),
       (res.iScreenWidth >= 3840 && res.iScreenHeight >= 2160 && res.fRefreshRate >= 49.9f));
  return true;
}

void aml_handle_scale(const RESOLUTION_INFO &res)
{
  if (res.iScreenWidth > res.iWidth && res.iScreenHeight > res.iHeight)
    aml_enable_freeScale(res);
  else
    aml_disable_freeScale();
}

void aml_handle_display_stereo_mode(const int stereo_mode)
{
  static int kernel_stereo_mode = -1;

  if (kernel_stereo_mode == -1)
  {
    CSysfsPath _kernel_stereo_mode{"/sys/class/amhdmitx/amhdmitx0/stereo_mode"};
    if (_kernel_stereo_mode.Exists())
      kernel_stereo_mode = _kernel_stereo_mode.Get<int>().value();
  }

  if (kernel_stereo_mode != stereo_mode)
  {
    std::string command = "3doff";
    switch (stereo_mode)
    {
      case RENDER_STEREO_MODE_SPLIT_VERTICAL:
        command = "3dlr";
        break;
      case RENDER_STEREO_MODE_SPLIT_HORIZONTAL:
        command = "3dtb";
        break;
      case RENDER_STEREO_MODE_HARDWAREBASED:
        command = "3dfp";
        break;
      default:
        // nothing - command is already initialised to "3doff"
        break;
    }

    CLog::Log(LOGDEBUG, "AMLUtils::{} setting new mode: {}", __FUNCTION__, command);
    {
      CAmlHdmiWireGuard wire(__FUNCTION__);
      CSysfsPath("/sys/class/amhdmitx/amhdmitx0/config", command);
    }
    kernel_stereo_mode = stereo_mode;
  }
}

void aml_enable_freeScale(const RESOLUTION_INFO &res)
{
  char fsaxis_str[256] = {0};
  sprintf(fsaxis_str, "0 0 %d %d", res.iWidth-1, res.iHeight-1);
  char waxis_str[256] = {0};
  sprintf(waxis_str, "0 0 %d %d", res.iScreenWidth-1, res.iScreenHeight-1);

  CSysfsPath("/sys/class/graphics/fb0/free_scale", 0);
  CSysfsPath("/sys/class/graphics/fb0/free_scale_axis", fsaxis_str);
  CSysfsPath("/sys/class/graphics/fb0/window_axis", waxis_str);
  CSysfsPath("/sys/class/graphics/fb0/free_scale", 0x10001);
}

void aml_disable_freeScale()
{
  // turn off frame buffer freescale
  CSysfsPath("/sys/class/graphics/fb0/free_scale", 0);
  CSysfsPath("/sys/class/graphics/fb1/free_scale", 0);
}

void aml_set_framebuffer_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name)
{
  aml_set_framebuffer_resolution(res.iWidth, res.iHeight, framebuffer_name);
}

void aml_set_framebuffer_resolution(unsigned int width, unsigned int height, std::string framebuffer_name)
{
  int fd0;
  std::string framebuffer = "/dev/" + framebuffer_name;

  if ((fd0 = open(framebuffer.c_str(), O_RDWR)) >= 0)
  {
    struct fb_var_screeninfo vinfo;
    if (ioctl(fd0, FBIOGET_VSCREENINFO, &vinfo) == 0)
    {
      if (width != vinfo.xres || height != vinfo.yres)
      {
        vinfo.xres = width;
        vinfo.yres = height;
        vinfo.xres_virtual = width;
        vinfo.yres_virtual = height * 2;
        vinfo.bits_per_pixel = 32;
        vinfo.activate = FB_ACTIVATE_ALL;
        ioctl(fd0, FBIOPUT_VSCREENINFO, &vinfo);
      }
    }
    close(fd0);
  }
}

bool aml_read_reg(const std::string &reg, uint32_t &reg_val)
{
  CSysfsPath paddr{"/sys/kernel/debug/aml_reg/paddr"};
  if (paddr.Exists())
  {
    paddr.Set(reg);
    std::string val = paddr.Get<std::string>().value();

    CRegExp regexp;
    regexp.RegComp("\\[0x(?<reg>.+)\\][\\s]+=[\\s]+(?<val>.+)");
    if (regexp.RegFind(val) == 0)
    {
      std::string match;
      if (regexp.GetNamedSubPattern("reg", match))
      {
        if (match == reg)
        {
          if (regexp.GetNamedSubPattern("val", match))
          {
            try
            {
              reg_val = std::stoul(match, nullptr, 16);
              return true;
            }
            catch (...) {}
          }
        }
      }
    }
  }
  return false;
}

bool aml_has_capability_ignore_alpha()
{
  // 4.9 seg faults on access to /sys/kernel/debug/aml_reg/paddr and since we are CE it's always AML
  return true;
}

bool aml_set_reg_ignore_alpha()
{
  if (aml_has_capability_ignore_alpha())
  {
    CSysfsPath fb0_debug{"/sys/class/graphics/fb0/debug"};
    if (fb0_debug.Exists())
    {
      fb0_debug.Set("write 0x1a2d 0x7fc0");
      return true;
    }
  }
  return false;
}

bool aml_unset_reg_ignore_alpha()
{
  if (aml_has_capability_ignore_alpha())
  {
    CSysfsPath fb0_debug{"/sys/class/graphics/fb0/debug"};
    if (fb0_debug.Exists())
    {
      fb0_debug.Set("write 0x1a2d 0x3fc0");
      return true;
    }
  }
  return false;
}

struct FormattedFpsInfo {
  std::string basic_info;
  std::string drop_info;
};

static std::optional<uint32_t> ReadVideoFrameCounter(const char* path)
{
  CSysfsPath counter{path};
  const auto text = counter.Get<std::string>();
  if (!text)
    return std::nullopt;

  uint32_t value = 0;
  const char* const end = text->data() + text->size();
  const auto parsed = std::from_chars(text->data(), end, value);
  if (parsed.ec != std::errc() || parsed.ptr != end)
    return std::nullopt;
  return value;
}

static std::optional<CFrameRateEstimator::Rates> gather_fps_data()
{
  static std::mutex mutex;
  static CFrameRateEstimator estimator;
  static std::optional<CFrameRateEstimator::Rates> cached;
  static CFrameRateEstimator::Clock::time_point lastSample;
  std::lock_guard lock(mutex);

  const auto player = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
  if (!player || !player->IsPlayingVideo() ||
      !CServiceBroker::GetDataCacheCore().IsVideoHwDecoder() ||
      !StringUtils::StartsWith(CServiceBroker::GetDataCacheCore().GetVideoDecoderName(), "am-"))
  {
    estimator.Reset();
    cached.reset();
    lastSample = {};
    return cached;
  }

  const auto now = CFrameRateEstimator::Clock::now();
  if (lastSample.time_since_epoch().count() != 0 &&
      now - lastSample < std::chrono::milliseconds(100))
    return cached;
  lastSample = now;

  const auto input = ReadVideoFrameCounter("/sys/module/amvideo/parameters/receive_frame_count");
  const auto output = ReadVideoFrameCounter("/sys/module/amvideo/parameters/display_frame_count");
  if (!input || !output)
  {
    estimator.Reset();
    cached.reset();
    return cached;
  }
  cached = estimator.Sample(now, *input, *output);
  return cached;
}

FormattedFpsInfo format_fps_info() {

  const auto info = gather_fps_data();
  static unsigned int lowest_avg_output_fps = 0;
  static std::chrono::steady_clock::time_point last_drop_time;
  static std::string drop_info;
  if (!info)
  {
    lowest_avg_output_fps = 0;
    last_drop_time = {};
    drop_info.clear();
    return {"--- - --- - ---", ""};
  }

  // Format basic info
  static int rotation_index = 0;
  const char rotation_chars[] = {'|', '/', '-', '\\'};

  static std::chrono::steady_clock::time_point last_update = std::chrono::steady_clock::now();
  const std::chrono::milliseconds UPDATE_INTERVAL(100);

  std::ostringstream basic_info;
  basic_info << std::fixed << std::setprecision(0) << std::setfill('0')
              << std::setw(3) << std::lround(info->input) << " - "
              << std::setw(3) << std::lround(info->output) << " - "
              << std::setw(3) << std::lround(info->difference);

  auto now = std::chrono::steady_clock::now();
  if ((now - last_update) >= UPDATE_INTERVAL) {
    rotation_index = (rotation_index + 1) % 4;
    last_update = now;
  }

  basic_info << " " << rotation_chars[rotation_index];

  // Format drop info
  const std::chrono::seconds HOLD_PERIOD(3);

  const unsigned int outputFps = static_cast<unsigned int>(std::lround(info->output));
  if (std::lround(info->difference) > 0) {
      if (lowest_avg_output_fps == 0 || outputFps < lowest_avg_output_fps) {
          lowest_avg_output_fps = outputFps;
          last_drop_time = now;
      } else if (now - last_drop_time >= HOLD_PERIOD) {
          lowest_avg_output_fps = outputFps;
          last_drop_time = now;
      }
      drop_info = std::to_string(lowest_avg_output_fps);
  } else {
      if (lowest_avg_output_fps != 0 && now - last_drop_time >= HOLD_PERIOD) {
          lowest_avg_output_fps = 0;
          drop_info = "";
      }
  }

  return {basic_info.str(), drop_info};
}

std::string aml_video_fps_info() {
  return format_fps_info().basic_info;
}

std::string aml_video_fps_drop() {
  return format_fps_info().drop_info;
}

std::optional<double> aml_video_output_fps()
{
  const auto rates = gather_fps_data();
  if (!rates)
    return std::nullopt;
  return rates->output;
}

void aml_dv_set_disc_session(bool active)
{
  s_dvDiscSession = active;
  if (!active)
  {
    const unsigned int existing_mode = aml_dv_dolby_vision_mode();
    if (aml_is_dv_enable() && (aml_dv_mode() == DV_MODE_ON_DEMAND) &&
        ((existing_mode == DOLBY_VISION_OUTPUT_MODE_IPT) || (existing_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)))
    {
      logM(LOGDEBUG, "aml_dv_set_disc_session - disc session ended with DV engine kept alive, tearing down");
      aml_dv_off();
      aml_set_linux_osd_sdr8(StreamHdrType::HDR_TYPE_NONE, 0);
      aml_apply_pq_output_state(StreamHdrType::HDR_TYPE_NONE, 0);
    }
    CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_vsif_hold", 0);
    logM(LOGDEBUG, "aml_dv_set_disc_session - disc session ended, VSIF hold released");
  }
  else
    logM(LOGDEBUG, "aml_dv_set_disc_session - disc session active");
}

unsigned int aml_dv_video_processor_mode()
{
  CSysfsPath dv_vp{"/sys/module/amdolby_vision/parameters/xbmc_dv_vp"};
  if (dv_vp.Exists())
    return dv_vp.Get<unsigned int>().value_or(0);
  return 0;
}

unsigned int aml_dv_active_video_processor_mode()
{
  return s_activeDvVpMode.load(std::memory_order_acquire);
}

unsigned int aml_dv_display_caps_generation()
{
  return s_dvDisplayCapsGen.load(std::memory_order_acquire);
}

void aml_dv_notify_display_caps_changed()
{
  if (!s_hdrPolicyValidationQueued)
    s_hdrPolicyInputs.fetch_add(1, std::memory_order_release);
  aml_dv_notify_runtime_caps_changed();
}

unsigned int aml_dv_edid_generation()
{
  return s_displayEdidGen.load(std::memory_order_acquire);
}

bool aml_dv_refresh_edid_generation()
{
  auto readSysfs = [](const char* path) -> std::string
  {
    CSysfsPath p{path};
    if (!p.Exists())
      return {};
    std::string v = p.Get<std::string>().value_or("");
    StringUtils::Trim(v);
    return v;
  };
  std::string sig;
  sig.reserve(512);
  sig += readSysfs("/sys/class/amhdmitx/amhdmitx0/hpd_state");
  sig += '\n';
  sig += readSysfs("/sys/class/amhdmitx/amhdmitx0/edid_parsing");
  sig += '\n';
  sig += readSysfs("/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap");
  sig += '\n';
  sig += readSysfs("/sys/class/amhdmitx/amhdmitx0/hdr_cap");
  sig += '\n';
  sig += readSysfs("/sys/class/amhdmitx/amhdmitx0/disp_cap");
  sig += '\n';
  sig += readSysfs("/sys/class/amhdmitx/amhdmitx0/dc_cap");
  sig += '\n';
  sig += readSysfs("/sys/class/amhdmitx/amhdmitx0/rawedid");

  std::lock_guard<std::mutex> lk(s_edidSigMutex);
  if (!s_edidSigInitialized)
  {
    s_lastEdidSignature = std::move(sig);
    s_edidSigInitialized = true;
    return false;
  }
  if (sig != s_lastEdidSignature)
  {
    s_lastEdidSignature = std::move(sig);
    s_displayEdidGen.fetch_add(1, std::memory_order_acq_rel);
    aml_dv_notify_display_caps_changed();
    return true;
  }
  return false;
}

void aml_dv_send_md_levels() {
  DOVIStreamMetadata dovi_stream_metadata;
  dovi_stream_metadata = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_source_max_pq", dovi_stream_metadata.source_max_pq);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_source_min_pq", dovi_stream_metadata.source_min_pq);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_lum", dovi_stream_metadata.level6_max_lum);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_min_lum", dovi_stream_metadata.level6_min_lum);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_cll", dovi_stream_metadata.level6_max_cll);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_fall", dovi_stream_metadata.level6_max_fall);
  CServiceBroker::GetDataCacheCore().SetDvLevel6Limits(dovi_stream_metadata.level6_max_cll,
                                                       dovi_stream_metadata.level6_max_lum);
}

void aml_dv_send_hdr10_data() {
  HDRStaticMetadataInfo hdrStaticMetadataInfo;
  hdrStaticMetadataInfo = CServiceBroker::GetDataCacheCore().GetVideoHDRStaticMetadataInfo();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_lum", hdrStaticMetadataInfo.max_lum);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_min_lum", hdrStaticMetadataInfo.min_lum);
  // CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_colour_primaries", hdrStaticMetadataInfo.colour_primaries);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_cll", hdrStaticMetadataInfo.max_cll);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_fall", hdrStaticMetadataInfo.max_fall);
}

void aml_dv_send_el_type() {
  DOVIStreamInfo dovi_stream_info;
  dovi_stream_info = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamInfo();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_el_type", dovi_stream_info.dovi_el_type);
}

void aml_dv_send_profile(int dvprofile) {
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_profile", static_cast<unsigned int>(dvprofile));
}

void aml_reset_audio_from_player_open()
{
  auto* advancedSettings = &CAudioSyncReset::GetInstance();
  advancedSettings->SetResetSync(true);
  advancedSettings->SetResetSeek(true);
  advancedSettings->SetLastResetTime(0.0);
  if (aml_get_cpufamily_id() == AML_G12B)
    advancedSettings->SetAlgoForReset(2);
  else
    advancedSettings->SetAlgoForReset(3);
}

void aml_reset_audio_from_player_pause()
{
  auto* advancedSettings = &CAudioSyncReset::GetInstance();
  advancedSettings->SetResetSync(true);
  advancedSettings->SetResetSeek(true);
  advancedSettings->SetLastResetTime(0.0);
  advancedSettings->SetAlgoForReset(2);
}

void aml_reset_audio_from_window_home()
{
  auto* advancedSettings = &CAudioSyncReset::GetInstance();
  advancedSettings->SetResetSync(true);
  advancedSettings->SetResetSeek(true);
  advancedSettings->SetLastResetTime(0.0);
  advancedSettings->SetAlgoForReset(2);
}

void aml_reset_audio_from_play_from_beginning()
{
  auto* advancedSettings = &CAudioSyncReset::GetInstance();
  advancedSettings->SetResetSync(true);
  advancedSettings->SetResetSeek(true);
  advancedSettings->SetLastResetTime(0.0);
  if (aml_get_cpufamily_id() == AML_G12B)
    advancedSettings->SetAlgoForReset(2);
  else
    advancedSettings->SetAlgoForReset(3);
}

void aml_reset_audio_from_play_from_resume()
{
  auto* advancedSettings = &CAudioSyncReset::GetInstance();
  advancedSettings->SetResetSync(true);
  advancedSettings->SetResetSeek(true);
  advancedSettings->SetLastResetTime(0.0);
  advancedSettings->SetAlgoForReset(1);
}

void aml_reset_from_subtitle_change()
{
  auto* advancedSettings = &CAudioSyncReset::GetInstance();
  advancedSettings->SetResetSyncSub(true);
  advancedSettings->SetResetSeekSub(true);
  advancedSettings->SetLastResetTimeSub(0.0);
  advancedSettings->SetAlgoForResetSub(99);
}

bool aml_read_dv_cap(AmlDvCapSnapshot& out)
{
  out = {};

  if (!aml_display_support_dv())
    return false;

  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  if (!dv_cap.Exists())
    return false;

  const auto valOpt = dv_cap.Get<std::string>();
  if (!valOpt.has_value())
    return false;
  const std::string& valstr = *valOpt;
  if (valstr.find("Rx: ") == std::string::npos)
    return false;

  auto parseInt = [](const std::string& token, int& outVal) -> bool {
    try
    {
      outVal = std::stoi(token);
      return true;
    }
    catch (...)
    {
      return false;
    }
  };

  auto field = [&valstr, &parseInt](const std::string& key, const std::string& suffix, int& outVal) -> bool {
    const size_t start = valstr.find(key);
    if (start == std::string::npos)
      return false;
    const size_t from = start + key.length();
    const size_t end = valstr.find(suffix, from);
    if ((end == std::string::npos) || (end <= from))
      return false;
    return parseInt(valstr.substr(from, end - from), outVal);
  };

  AmlDvCapSnapshot snap;
  const std::string ver_key = "VSVDB Version: V";
  const size_t ver_pos = valstr.find(ver_key);
  if (ver_pos == std::string::npos || ver_pos + ver_key.length() >= valstr.size() ||
      !parseInt(valstr.substr(ver_pos + ver_key.length(), 1), snap.dv_ver) ||
      snap.dv_ver < 0 || snap.dv_ver > 2)
    return false;

  int vsvdb_length = 0;
  field("Length: ", "\n", vsvdb_length);
  snap.dv_len = vsvdb_length > 0 ? (vsvdb_length + 1) : 0;

  const std::string vsvdb_key = "VSVDB: ";
  const size_t vsvdb_pos = valstr.find(vsvdb_key);
  if (vsvdb_pos != std::string::npos && snap.dv_len > 0)
    snap.dv_vsvdb = valstr.substr(vsvdb_pos + vsvdb_key.length(), static_cast<size_t>(snap.dv_len) * 2);

  snap.has_max_v1 = field("tmaxLUM: ", "nti", snap.dv_max_v1);
  snap.has_max_v2 = field("tmaxPQ: ", "pqi", snap.dv_max_v2);
  const bool primariesOk =
      field("Rx: ", "rxi", snap.dv_rx) &&
      field("Ry: ", "ryi", snap.dv_ry) &&
      field("Gx: ", "gxi", snap.dv_gx) &&
      field("Gy: ", "gyi", snap.dv_gy) &&
      field("Bx: ", "bxi", snap.dv_bx) &&
      field("By: ", "byi", snap.dv_by);
  if (!primariesOk)
    return false;

  if (snap.dv_ver == 0)
  {
    snap.dv_rx >>= 4;
    snap.dv_ry >>= 4;
    snap.dv_gx >>= 4;
    snap.dv_gy >>= 4;
    snap.dv_bx >>= 4;
    snap.dv_by >>= 4;
  }

  out = std::move(snap);
  return true;
}

namespace
{
bool aml_read_rawedid_bytes(std::vector<uint8_t>& out)
{
  static const char* paths[] = {"/sys/devices/virtual/amhdmitx/amhdmitx0/rawedid",
                                "/sys/class/amhdmitx/amhdmitx0/rawedid"};
  for (const char* path : paths)
  {
    CSysfsPath raw{path};
    if (!raw.Exists())
      continue;
    const auto val = raw.Get<std::string>();
    if (!val.has_value() || val->empty())
      continue;

    std::string hex;
    hex.reserve(val->size());
    for (unsigned char ch : *val)
    {
      if (std::isxdigit(ch))
        hex.push_back(static_cast<char>(ch));
    }
    if (hex.size() < 256) // at least one 128-byte block as hex
      continue;

    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
    {
      unsigned int byte = 0;
      if (std::sscanf(hex.c_str() + i, "%02x", &byte) != 1)
      {
        out.clear();
        break;
      }
      out.push_back(static_cast<uint8_t>(byte));
    }
    if (out.size() >= 128 && out[0] == 0x00 && out[1] == 0xff && out[2] == 0xff &&
        out[3] == 0xff && out[4] == 0xff && out[5] == 0xff && out[6] == 0xff && out[7] == 0x00)
      return true;
    out.clear();
  }
  return false;
}

bool aml_quantize_vsvdb_primary(double value, double offset, int bits, int& code)
{
  if (!std::isfinite(value) || value < 0.0 || value > 1.0)
    return false;
  // Match dolby_vsvdb.py / Excel DEC2BIN: truncate toward zero after *256.
  const int q = static_cast<int>((value - offset) * 256.0);
  if (q < 0 || q >= (1 << bits))
    return false;
  code = q;
  return true;
}
} // namespace

bool aml_fill_vsvdb_primaries_from_edid(AmlDvCapSnapshot& out)
{
  std::vector<uint8_t> edid;
  if (!aml_read_rawedid_bytes(edid))
  {
    CLog::Log(LOGDEBUG, "aml_fill_vsvdb_primaries_from_edid: rawedid unavailable");
    return false;
  }

  // EDID 1.3 colour characteristics at 0x19..0x22 (10-bit, /1024).
  const double rx =
      ((edid[0x1B] << 2) | ((edid[0x19] >> 6) & 0x3)) / 1024.0;
  const double ry =
      ((edid[0x1C] << 2) | ((edid[0x19] >> 4) & 0x3)) / 1024.0;
  const double gx =
      ((edid[0x1D] << 2) | ((edid[0x19] >> 2) & 0x3)) / 1024.0;
  const double gy = ((edid[0x1E] << 2) | (edid[0x19] & 0x3)) / 1024.0;
  const double bx =
      ((edid[0x1F] << 2) | ((edid[0x1A] >> 6) & 0x3)) / 1024.0;
  const double by =
      ((edid[0x20] << 2) | ((edid[0x1A] >> 4) & 0x3)) / 1024.0;

  int rx_i = 0, ry_i = 0, gx_i = 0, gy_i = 0, bx_i = 0, by_i = 0;
  if (!aml_quantize_vsvdb_primary(rx, 0.625, 5, rx_i) ||
      !aml_quantize_vsvdb_primary(ry, 0.250, 5, ry_i) ||
      !aml_quantize_vsvdb_primary(gx, 0.000, 7, gx_i) ||
      !aml_quantize_vsvdb_primary(gy, 0.500, 7, gy_i) ||
      !aml_quantize_vsvdb_primary(bx, 0.125, 3, bx_i) ||
      !aml_quantize_vsvdb_primary(by, 0.03125, 3, by_i))
  {
    CLog::Log(LOGWARNING,
              "aml_fill_vsvdb_primaries_from_edid: EDID primaries out of VSVDB range "
              "R({:.4f},{:.4f}) G({:.4f},{:.4f}) B({:.4f},{:.4f})",
              rx, ry, gx, gy, bx, by);
    return false;
  }

  out.dv_rx = rx_i;
  out.dv_ry = ry_i;
  out.dv_gx = gx_i;
  out.dv_gy = gy_i;
  out.dv_bx = bx_i;
  out.dv_by = by_i;

  CLog::Log(LOGDEBUG,
            "aml_fill_vsvdb_primaries_from_edid: R({:.4f},{:.4f}) G({:.4f},{:.4f}) "
            "B({:.4f},{:.4f}) -> codes rx={} ry={} gx={} gy={} bx={} by={}",
            rx, ry, gx, gy, bx, by, rx_i, ry_i, gx_i, gy_i, bx_i, by_i);
  return true;
}

bool aml_ensure_display_vsvdb_primaries(AmlDvCapSnapshot& out)
{
  if (aml_display_support_dv() && aml_read_dv_cap(out))
  {
    if (out.dv_rx != 0 || out.dv_ry != 0 || out.dv_gx != 0 ||
        out.dv_gy != 0 || out.dv_bx != 0 || out.dv_by != 0)
      return true;
  }
  return aml_fill_vsvdb_primaries_from_edid(out);
}

namespace
{
double aml_pq12_to_nits(double pq12)
{
  if (pq12 <= 0.0)
    return 0.0;
  constexpr double m1 = 2610.0 / 16384.0;
  constexpr double m2 = 2523.0 / 4096.0 * 128.0;
  constexpr double c1 = 3424.0 / 4096.0;
  constexpr double c2 = 2413.0 / 4096.0 * 32.0;
  constexpr double c3 = 2392.0 / 4096.0 * 32.0;
  const double v = std::clamp(pq12 / 4095.0, 0.0, 1.0);
  const double p = std::pow(v, 1.0 / m2);
  const double num = std::max(p - c1, 0.0);
  const double den = c2 - c3 * p;
  if (den <= 0.0)
    return 10000.0;
  return 10000.0 * std::pow(num / den, 1.0 / m1);
}
} // namespace

bool aml_read_display_edid_info(AmlDisplayEdidInfo& out)
{
  out = {};
  bool any = false;

  AmlDvCapSnapshot dv;
  if (aml_read_dv_cap(dv))
  {
    any = true;
    out.hasDv = true;
    out.dvVer = dv.dv_ver;
    out.dvPrimaries = {
        dv.dv_rx / 256.0, dv.dv_ry / 256.0,
        dv.dv_gx / 256.0, dv.dv_gy / 256.0,
        dv.dv_bx / 256.0, dv.dv_by / 256.0,
    };

    // Match standard presets against 8-bit VSVDB codes.
    auto matchesCodes = [&](int gx, int gy, int bx, int by, int rx, int ry) {
      return dv.dv_gx == gx && dv.dv_gy == gy && dv.dv_bx == bx &&
             dv.dv_by == by && dv.dv_rx == rx && dv.dv_ry == ry;
    };
    if (matchesCodes(43, 204, 33, 11, 181, 74))
      out.dvMatchedGamut = AML_GAMUT_BT2020;
    else if (matchesCodes(67, 176, 38, 15, 174, 81))
      out.dvMatchedGamut = AML_GAMUT_P3;
    else if (matchesCodes(76, 153, 38, 15, 163, 84))
      out.dvMatchedGamut = AML_GAMUT_BT709;
    else
      out.dvMatchedGamut = AML_GAMUT_DISPLAY;

    if (dv.dv_ver == 1 && dv.has_max_v1)
      out.dvMaxNits = 100 + 50 * std::clamp(dv.dv_max_v1, 0, 127);
    else if (dv.dv_ver == 2 && dv.has_max_v2)
      out.dvMaxNits = static_cast<int>(std::lround(aml_pq12_to_nits(2055.0 + 65.0 * std::clamp(dv.dv_max_v2, 0, 31))));
    else if (dv.dv_ver == 0 && dv.has_max_v2)
      out.dvMaxNits = static_cast<int>(std::lround(aml_pq12_to_nits(static_cast<double>(dv.dv_max_v2))));

    // Decode minimum luminance directly from raw hex VSVDB payload when present.
    std::vector<uint8_t> vbytes;
    const char* hex = dv.dv_vsvdb.data();
    for (size_t i = 0; i + 1 < dv.dv_vsvdb.size(); i += 2)
    {
      uint8_t byte{};
      const auto parsed = std::from_chars(hex + i, hex + i + 2, byte, 16);
      if (parsed.ec != std::errc{} || parsed.ptr != hex + i + 2)
        break;
      vbytes.push_back(byte);
    }
    if (vbytes.size() >= 12 && vbytes.size() == static_cast<size_t>(dv.dv_len) &&
        vbytes.size() == 1u + (vbytes[0] & 31) && (vbytes[5] >> 5) == dv.dv_ver)
    {
      const uint8_t* x = vbytes.data() + 5;
      if (dv.dv_ver == 0 && vbytes.size() == 26)
      {
        // The compatibility fields in AmlDvCapSnapshot are truncated to eight bits.
        for (size_t i = 0; i < 3; ++i)
        {
          const uint8_t* p = x + 1 + 3 * i;
          out.dvPrimaries[2 * i] = ((p[1] << 4) | (p[0] >> 4)) / 4096.0;
          out.dvPrimaries[2 * i + 1] = ((p[2] << 4) | (p[0] & 15)) / 4096.0;
        }
        out.dvWpX = ((x[11] << 4) | (x[10] >> 4)) / 4096.0;
        out.dvWpY = ((x[12] << 4) | (x[10] & 15)) / 4096.0;
        out.hasDvWhitePoint = out.dvWpX >= 0.20 && out.dvWpX <= 0.45 &&
                              out.dvWpY >= 0.20 && out.dvWpY <= 0.45;
        const int tminPq = (x[14] << 4) | (x[13] >> 4);
        out.dvMinNits = aml_pq12_to_nits(static_cast<double>(tminPq));
        out.hasDvMin = true;
      }
      else if (dv.dv_ver == 1)
      {
        const int tminIdx = (x[2] >> 1) & 0x7F;
        const double ratio = tminIdx / 127.0;
        out.dvMinNits = ratio * ratio;
        out.hasDvMin = true;
      }
      else if (dv.dv_ver == 2)
      {
        const int tminIdx = (x[1] >> 3) & 0x1F;
        out.dvMinNits = aml_pq12_to_nits(20.0 * tminIdx);
        out.hasDvMin = true;
      }
    }
    out.hasDvPrimaries = aml_validate_cie_primaries_and_wp(out.dvPrimaries, 0.3127, 0.3290);
    if (!out.hasDvPrimaries)
      out.dvMatchedGamut = AML_GAMUT_DISPLAY;
  }

  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  if (hdr_cap.Exists())
  {
    const auto valOpt = hdr_cap.Get<std::string>();
    if (valOpt.has_value())
    {
      const std::string& cap = *valOpt;
      out.hasHdr10 = (cap.find("SMPTE ST 2084: 1") != std::string::npos);
      if (out.hasHdr10)
        any = true;

      auto findIntAfter = [&cap](const std::string& key, int& val) -> bool {
        const size_t pos = cap.find(key);
        if (pos == std::string::npos)
          return false;
        const char* p = cap.c_str() + pos + key.size();
        char* end = nullptr;
        long v = std::strtol(p, &end, 10);
        if (end == p)
          return false;
        val = static_cast<int>(v);
        return true;
      };

      int maxCode = 0, avgCode = 0, minCode = 0;
      const bool gotMax = findIntAfter("Max: ", maxCode);
      const bool gotAvg = findIntAfter("Avg: ", avgCode);
      const bool gotMin = findIntAfter("Min: ", minCode);
      if (out.hasHdr10 && gotMax && maxCode > 0 && maxCode <= 255)
      {
        out.hasHdrStaticLum = true;
        const double peak = 50.0 * std::pow(2.0, maxCode / 32.0);
        out.hdrMaxNits = static_cast<int>(std::lround(peak));
        if (gotAvg && avgCode > 0 && avgCode <= 255)
          out.hdrAvgNits = static_cast<int>(std::lround(50.0 * std::pow(2.0, avgCode / 32.0)));
        if (gotMin && minCode > 0 && minCode <= 255)
        {
          const double r = minCode / 255.0;
          out.hdrMinNits = peak * r * r / 100.0;
          out.hasHdrMin = true;
        }
        any = true;
      }
    }
  }

  std::vector<uint8_t> edid;
  if (aml_read_rawedid_bytes(edid))
  {
    const double rx = ((edid[0x1B] << 2) | ((edid[0x19] >> 6) & 0x3)) / 1024.0;
    const double ry = ((edid[0x1C] << 2) | ((edid[0x19] >> 4) & 0x3)) / 1024.0;
    const double gx = ((edid[0x1D] << 2) | ((edid[0x19] >> 2) & 0x3)) / 1024.0;
    const double gy = ((edid[0x1E] << 2) | (edid[0x19] & 0x3)) / 1024.0;
    const double bx = ((edid[0x1F] << 2) | ((edid[0x1A] >> 6) & 0x3)) / 1024.0;
    const double by = ((edid[0x20] << 2) | ((edid[0x1A] >> 4) & 0x3)) / 1024.0;
    const double wx = ((edid[0x21] << 2) | ((edid[0x1A] >> 2) & 0x3)) / 1024.0;
    const double wy = ((edid[0x22] << 2) | (edid[0x1A] & 0x3)) / 1024.0;
    if (aml_validate_cie_primaries_and_wp({rx, ry, gx, gy, bx, by}, 0.3127, 0.3290))
    {
      out.hasBaseEdid = true;
      out.basePrimaries = {rx, ry, gx, gy, bx, by};
      any = true;
    }
    if (wx >= 0.20 && wx <= 0.45 && wy >= 0.20 && wy <= 0.45)
    {
      out.hasBaseWhitePoint = true;
      out.baseWpX = wx;
      out.baseWpY = wy;
      any = true;
    }
  }

  return any;
}

void aml_dv_clear_color_profile()
{
  CSysfsPath cp{"/sys/module/amdolby_vision/parameters/xbmc_dv_color_profile"};
  if (cp.Exists())
    cp.Set(std::string("off"));
}

void aml_dv_push_color_profile(AmlDisplayProfileMode mode,
                               const AmlDisplayProfileConfig& prof,
                               const std::array<double, 6>& prim,
                               bool enableHdrDovi5)
{
  CSysfsPath cp{"/sys/module/amdolby_vision/parameters/xbmc_dv_color_profile"};
  if (!cp.Exists())
    return;

  double wx = 0.3127, wy = 0.3290;
  aml_resolve_whitepoint_xy(prof.wpPreset, prof.wpX, prof.wpY, wx, wy);

  const unsigned int wpx = static_cast<unsigned int>(std::clamp<long>(std::lround(wx * 10000.0), 2000, 4500));
  const unsigned int wpy = static_cast<unsigned int>(std::clamp<long>(std::lround(wy * 10000.0), 2000, 4500));

  unsigned int kMode = 0;
  unsigned int kEnable = 0;
  unsigned int kGamut = 1; // DV_GAMUT_BT709
  unsigned int kHdr5 = 0;
  unsigned int kMaxN = static_cast<unsigned int>(std::clamp(prof.maxLumNits, 96, 10000));

  if (mode == AmlDisplayProfileMode::DV)
  {
    kMode = 1;
    kEnable = (wpx != 3127 || wpy != 3290) ? 1U : 0U;
    kGamut = 0; // DV_GAMUT_DISPLAY
  }
  else if (mode == AmlDisplayProfileMode::HDR)
  {
    kMode = 2;
    kHdr5 = enableHdrDovi5 ? 1U : 0U;
    kEnable = (prof.overrideEnabled || enableHdrDovi5 || wpx != 3127 || wpy != 3290) ? 1U : 0U;
    kGamut = 3; // DV_GAMUT_BT2020
  }
  else
  {
    kMode = 3;
    kEnable = 1U;
    kMaxN = static_cast<unsigned int>(
        std::clamp(prof.maxLumNits, AML_DISPLAY_PEAK_MIN_NITS, AML_SDR_DISPLAY_PEAK_MAX_NITS));
    switch (prof.gamut)
    {
      case AML_GAMUT_BT709:
        kGamut = 1;
        break;
      case AML_GAMUT_P3:
        kGamut = 2;
        break;
      case AML_GAMUT_BT2020:
        kGamut = 3;
        break;
      case AML_GAMUT_ADOBERGB:
        kGamut = 4;
        break;
      case AML_GAMUT_DISPLAY:
      {
        // Recognize Rec.2020 within the base EDID's ten-bit precision so the
        // post-matrix and the HDMI colourimetry also select WCG SDR.
        kGamut = aml_sdr_uses_bt2020(prof.gamut, prim) ? 3 : 5;
        break;
      }
      case AML_GAMUT_EPSON_LS12000:
      case AML_GAMUT_CUSTOM:
      default:
        kGamut = 5;
        break;
    }
  }

  const auto q1e4 = [](double v) -> unsigned int {
    return static_cast<unsigned int>(std::clamp<long>(std::lround(v * 10000.0), 0, 10000));
  };

  std::string cmd = StringUtils::Format(
      "mode={} enable={} gamut={} hdr5={} wpx={} wpy={} maxn={} prim={},{},{},{},{},{}",
      kMode, kEnable, kGamut, kHdr5, wpx, wpy, kMaxN,
      q1e4(prim[0]), q1e4(prim[1]), q1e4(prim[2]),
      q1e4(prim[3]), q1e4(prim[4]), q1e4(prim[5]));
  cp.Set(cmd);
  logComponentM(LOGDEBUG, LOGVIDEO, "aml_dv_push_color_profile: [{}]", cmd);
}

namespace
{
std::mutex s_governorMutex;
unsigned int s_governorUsers = 0;
std::vector<std::pair<std::string, std::string>> s_savedGovernors;
std::optional<std::string> s_savedMaliMinFreq;
}

void aml_set_perf_governors_for_playback()
{
  std::lock_guard<std::mutex> lock(s_governorMutex);
  if (s_governorUsers++ != 0)
    return;

  {
    CSysfsPath minFreq{"/sys/class/mpgpu/min_freq"};
    CSysfsPath maxFreq{"/sys/class/mpgpu/max_freq"};
    if (minFreq.Exists() && maxFreq.Exists())
    {
      auto curMin = minFreq.Get<std::string>();
      auto curMax = maxFreq.Get<std::string>();
      if (curMin.has_value() && curMax.has_value() && *curMin != *curMax)
      {
        try
        {
          minFreq.Set(*curMax);
          s_savedMaliMinFreq = *curMin;
          logM(LOGINFO,
               "Set /sys/class/mpgpu/min_freq = {} (was {}) to lock Mali GPU at max performance bin",
               *curMax, *curMin);
        }
        catch (...)
        {
        }
      }
    }
  }

  DIR* dirp = opendir("/sys/class/devfreq");
  if (!dirp)
    return;

  struct dirent* entry;
  while ((entry = readdir(dirp)) != nullptr)
  {
    std::string name = entry->d_name;
    if (name == "." || name == "..")
      continue;

    bool relevant = false;
    for (const auto& key : {"gpu", "bifrost", "mali", "dmc", "ddr"})
    {
      if (name.find(key) != std::string::npos)
      {
        relevant = true;
        break;
      }
    }
    if (!relevant)
      continue;

    const std::string governorPath = "/sys/class/devfreq/" + name + "/governor";
    CSysfsPath gov{governorPath};
    if (!gov.Exists())
      continue;

    auto current = gov.Get<std::string>();
    if (!current.has_value() || *current == "performance")
      continue;

    try
    {
      gov.Set(std::string{"performance"});
      s_savedGovernors.emplace_back(governorPath, *current);
      logM(LOGINFO, "Set {} governor performance (was {})", governorPath, *current);
    }
    catch (...)
    {
    }
  }
  closedir(dirp);
}

void aml_restore_governors_after_playback()
{
  std::lock_guard<std::mutex> lock(s_governorMutex);
  if (s_governorUsers == 0 || --s_governorUsers != 0)
    return;

  if (s_savedMaliMinFreq.has_value())
  {
    try
    {
      CSysfsPath{"/sys/class/mpgpu/min_freq"}.Set(*s_savedMaliMinFreq);
      logM(LOGINFO, "Restored /sys/class/mpgpu/min_freq to {}", *s_savedMaliMinFreq);
    }
    catch (...)
    {
    }
    s_savedMaliMinFreq.reset();
  }

  for (const auto& [path, original] : s_savedGovernors)
  {
    try
    {
      CSysfsPath{path}.Set(original);
      logM(LOGINFO, "Restored {} governor to {}", path, original);
    }
    catch (...)
    {
    }
  }
  s_savedGovernors.clear();
}

std::string aml_dv_output_state_to_string(uint8_t state)
{
  switch (state)
  {
    case AML_DV_OUT_META_LEGACY_VS10:
      return "legacy";
    case AML_DV_OUT_META_SYNTH_ACTIVE:
      return "synth";
    case AML_DV_OUT_META_SYNTH_FALLBACK:
      return "fallback";
    default:
      return "inactive";
  }
}

bool aml_dv_read_output_meta(AmlDvOutputMetaSnapshot& out)
{
  out = {};
  if (!aml_dv_playback_active() || !aml_is_dv_enable())
    return false;

  const unsigned int effMode = aml_dv_effective_output_mode();
  if (effMode != DOLBY_VISION_OUTPUT_MODE_IPT && effMode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
    return false;

  const int fd = aml_dv_ioctl_device();
  if (fd < 0)
    return false;

  struct amdv_output_meta_snapshot raw{};
  const auto readSnapshot = [&raw, fd]()
  {
    raw = {};
    raw.version = AMDV_OUTPUT_META_VERSION;
    raw.struct_size = sizeof(raw);
    return ioctl(fd, AMDV_IOC_GET_OUTPUT_META, &raw) == 0 &&
           raw.struct_size >= sizeof(raw) && raw.version == AMDV_OUTPUT_META_VERSION &&
           (raw.flags & AMDV_OUT_META_F_DV_ACTIVE) != 0;
  };
  if (!readSnapshot())
    return false;

  if (s_hdrPolicyCookie.load(std::memory_order_acquire))
  {
    AmlHdrPolicyState state;
    if (!aml_dv_read_hdr_state(state) || state.outputGeneration != raw.output_generation)
      return false;

    // A frame can commit between the two ioctls. Read the matching snapshot once more.
    if (state.outputMetaSeq != raw.meta_seq &&
        (!state.outputMetaSeq || !readSnapshot() ||
         raw.output_generation != state.outputGeneration || raw.meta_seq != state.outputMetaSeq))
      return false;
  }

  uint8_t state = AML_DV_OUT_META_INACTIVE;
  if (raw.flags & AMDV_OUT_META_F_SYNTH_ACTIVE)
    state = AML_DV_OUT_META_SYNTH_ACTIVE;
  else if (raw.flags & AMDV_OUT_META_F_LEGACY_VS10)
    state = AML_DV_OUT_META_LEGACY_VS10;
  else if (raw.flags & AMDV_OUT_META_F_SYNTH_FALLBACK)
    state = AML_DV_OUT_META_SYNTH_FALLBACK;
  else
    return false;

  uint32_t outFlags = 0;
  if (raw.flags & AMDV_OUT_META_F_HAS_L1)
    outFlags |= AML_DV_OUT_FLAG_L1_VALID;
  if (raw.flags & AMDV_OUT_META_F_HAS_L5)
    outFlags |= AML_DV_OUT_FLAG_L5_VALID;
  if (raw.flags & AMDV_OUT_META_F_HAS_L6)
    outFlags |= AML_DV_OUT_FLAG_L6_VALID;
  if (raw.flags & AMDV_OUT_META_F_HAS_RPU_RBSP)
    outFlags |= AML_DV_OUT_FLAG_RPU_VALID;
  if (raw.cm_version == AMDV_CM_VERSION_40)
    outFlags |= AML_DV_OUT_FLAG_CMV40;
  if (raw.flags & AMDV_OUT_META_F_LLDV)
    outFlags |= AML_DV_OUT_FLAG_LLDV;
  if (raw.flags & AMDV_OUT_META_F_TUNNEL)
    outFlags |= AML_DV_OUT_FLAG_TUNNEL;

  out.active = true;
  out.state = state;
  out.source_kind = raw.source_kind;
  out.output_mode = raw.output_mode;
  out.l1_mode = raw.l1_mode;
  out.profile = raw.dv_profile;
  out.bl_compat_id = raw.dv_bl_compat_id;
  out.cm_version = (raw.cm_version == AMDV_CM_VERSION_40)
                       ? 40
                       : ((raw.cm_version == AMDV_CM_VERSION_29) ? 29 : 0);
  out.l9_primaries = raw.l9_primaries;
  out.full_range = raw.full_range;
  out.flags = outFlags;
  out.output_generation = raw.output_generation;
  out.meta_seq = raw.meta_seq;
  out.session_id = raw.session_id;
  out.frame_id = raw.frame_id;
  out.video_width = raw.video_width;
  out.video_height = raw.video_height;
  out.l1_min_pq = raw.l1_min_pq;
  out.l1_max_pq = raw.l1_max_pq;
  out.l1_avg_pq = raw.l1_avg_pq;
  out.source_min_pq = raw.source_min_pq;
  out.source_max_pq = raw.source_max_pq;
  out.l5_left = raw.l5_left_offset;
  out.l5_right = raw.l5_right_offset;
  out.l5_top = raw.l5_top_offset;
  out.l5_bottom = raw.l5_bottom_offset;
  out.l6_max_lum = raw.l6_max_lum;
  out.l6_min_lum = raw.l6_min_lum;
  out.l6_max_cll = raw.l6_max_cll;
  out.l6_max_fall = raw.l6_max_fall;

  if ((outFlags & AML_DV_OUT_FLAG_RPU_VALID) && raw.rpu_rbsp_len > 0)
  {
    const size_t n = std::min<size_t>(raw.rpu_rbsp_len, AMDV_SYNTH_RPU_MAX_BYTES);
    out.rpu_rbsp.assign(raw.rpu_rbsp, raw.rpu_rbsp + n);
  }
  return true;
}

std::string aml_dv_output_sidedata_json(const AmlDvOutputMetaSnapshot& snap)
{
  if (!snap.active || snap.state == AML_DV_OUT_META_INACTIVE)
    return {};

  const bool hasL1 = (snap.flags & AML_DV_OUT_FLAG_L1_VALID) != 0;
  const bool hasL5 = (snap.flags & AML_DV_OUT_FLAG_L5_VALID) != 0;
  const bool hasL6 = (snap.flags & AML_DV_OUT_FLAG_L6_VALID) != 0;
  const bool hasRpu = (snap.flags & AML_DV_OUT_FLAG_RPU_VALID) != 0 && !snap.rpu_rbsp.empty();
  const bool isCmv40 = (snap.flags & AML_DV_OUT_FLAG_CMV40) != 0 || snap.cm_version == 40;
  const bool isLldv = (snap.flags & AML_DV_OUT_FLAG_LLDV) != 0;
  const bool isTunnel = (snap.flags & AML_DV_OUT_FLAG_TUNNEL) != 0;

  const std::string stateStr = aml_dv_output_state_to_string(snap.state);
  const std::string cmVerStr =
      snap.state == AML_DV_OUT_META_SYNTH_ACTIVE ? (isCmv40 ? "CM v4.0" : "CM v2.9") : "";
  const std::string rpuB64 =
      hasRpu ? AMLEncodeSynthesizedUnSpec62Base64(snap.rpu_rbsp.data(), snap.rpu_rbsp.size())
             : std::string();

  return fmt::format(
      "{{\"active\":true,\"state\":\"{}\",\"meta_seq\":{},\"output_generation\":{},"
      "\"session_id\":{},\"frame_id\":{},\"source_kind\":{},\"output_mode\":{},"
      "\"l1_mode\":{},\"lldv\":{},\"tunnel\":{},\"profile\":{},\"bl_compat_id\":{},"
      "\"cm_version\":\"{}\",\"video_width\":{},\"video_height\":{},\"has_l1\":{},"
      "\"l1_min_pq\":{},\"l1_max_pq\":{},\"l1_avg_pq\":{},\"source_min_pq\":{},\"source_max_pq\":{},"
      "\"has_l5\":{},\"l5_left\":{},\"l5_right\":{},\"l5_top\":{},\"l5_bottom\":{},"
      "\"has_l6\":{},\"l6_max_lum\":{},\"l6_min_lum\":{},\"l6_max_cll\":{},\"l6_max_fall\":{},"
      "\"rpu\":\"{}\"}}",
      stateStr, snap.meta_seq, snap.output_generation, snap.session_id, snap.frame_id,
      snap.source_kind, snap.output_mode, snap.l1_mode, isLldv ? "true" : "false",
      isTunnel ? "true" : "false", snap.profile, snap.bl_compat_id, cmVerStr, snap.video_width,
      snap.video_height, hasL1 ? "true" : "false", hasL1 ? snap.l1_min_pq : 0,
      hasL1 ? snap.l1_max_pq : 0, hasL1 ? snap.l1_avg_pq : 0, hasL1 ? snap.source_min_pq : 0,
      hasL1 ? snap.source_max_pq : 0, hasL5 ? "true" : "false", hasL5 ? snap.l5_left : 0,
      hasL5 ? snap.l5_right : 0, hasL5 ? snap.l5_top : 0, hasL5 ? snap.l5_bottom : 0,
      hasL6 ? "true" : "false", hasL6 ? snap.l6_max_lum : 0, hasL6 ? snap.l6_min_lum : 0,
      hasL6 ? snap.l6_max_cll : 0, hasL6 ? snap.l6_max_fall : 0, rpuB64);
}

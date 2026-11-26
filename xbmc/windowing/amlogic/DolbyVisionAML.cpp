/*
 *  Copyright (C) 2024 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DolbyVisionAML.h"

#include <iostream>
#include <iomanip>
#include <sstream>
#include <string>
#include <algorithm>

#include "ServiceBroker.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/SettingsManager.h"
#include "settings/lib/Setting.h"
#include "guilib/LocalizeStrings.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "messaging/ApplicationMessenger.h"
#include "utils/AMLUtils.h"
#include "utils/log.h"
#include "platform/linux/SysfsPath.h"
#include "interfaces/AnnouncementManager.h"

#include "cores/DataCacheCore.h"

#include "settings/DisplaySettings.h"

using namespace KODI;

static std::shared_ptr<CSettings> settings()
{
  return CServiceBroker::GetSettingsComponent()->GetSettings();
}

static void set_visible(const std::string& id, bool visible) {
  if (auto setting = settings()->GetSetting(id)) setting->SetVisible(visible);
}

// Dolby VSVDB Color space data (offset form for 1/256 quantize, same as dolby_vsvdb.py)
static double colour_space_data[5][6] = {
    // Rx--[5/8]-------  Ry--[1/4]------  Gx--[1]-  Gy--[1/2]-----  Bx--[1/8]-------  By--[1/32]--------
      {(0.6800 - 0.625), (0.3200 - 0.25), (0.2650), (0.6900 - 0.5), (0.1500 - 0.125), (0.0600 - 0.03125)}, // DCI-P3
      {(0.7080 - 0.625), (0.2920 - 0.25), (0.1700), (0.7970 - 0.5), (0.1310 - 0.125), (0.0460 - 0.03125)}, // BT.2020
      {(0.6400 - 0.625), (0.3300 - 0.25), (0.3000), (0.6000 - 0.5), (0.1500 - 0.125), (0.0600 - 0.03125)}, // BT.709
      {(0.6670 - 0.625), (0.3310 - 0.25), (0.3140), (0.6720 - 0.5), (0.1480 - 0.125), (0.0420 - 0.03125)}, // EPSON LS12000
      {(0.6400 - 0.625), (0.3300 - 0.25), (0.2100), (0.7100 - 0.5), (0.1500 - 0.125), (0.0600 - 0.03125)}  // Adobe RGB
};

static const double* colour_space_row(int cs)
{
  switch (cs)
  {
    case 0: return colour_space_data[0];
    case 1: return colour_space_data[1];
    case 2: return colour_space_data[2];
    case 4: return colour_space_data[3];
    case 5: return colour_space_data[4];
    default: return colour_space_data[1];
  }
}

// Keep setting value DISPLAY(3) stable for the spinner. Only prepare primaries for payload.
// Prefer DV VSVDB from dv_cap; if the display has no VSVDB, use base-EDID chromaticity.
static bool prepare_display_primaries_for_payload(int& cs, AmlDvCapSnapshot& cap, bool haveCap)
{
  if (cs != 3)
    return true;
  if (haveCap &&
      (cap.dv_rx != 0 || cap.dv_ry != 0 || cap.dv_gx != 0 ||
       cap.dv_gy != 0 || cap.dv_bx != 0 || cap.dv_by != 0))
    return true;
  if (aml_ensure_display_vsvdb_primaries(cap))
    return true;
  CLog::Log(LOGWARNING,
            "VSVDB DISPLAY: no DV VSVDB or usable EDID primaries; encoding BT.2020 for payload only");
  cs = 1;
  return false;
}

static inline int find_closest_lut_index(int value, const int *lut, int lut_size)
{
  int low = 0, high = (lut_size - 1);
  if (value <= lut[low]) return low;
  if (value >= lut[high]) return high;
  while ((high - low) > 1) {
    int mid = (low + high) / 2;
    if (lut[mid] == value) return mid;
    (lut[mid] < value) ? (low = mid) : (high = mid);
  }
  return ((value - lut[low]) < (lut[high] - value)) ? low : high;
}

static const int max_direct_to_pq_lut[128] = {
  2081, 2249, 2372, 2467, 2547, 2614, 2672, 2724, 2771, 2813, 2851, 2887, 2920, 2950, 2979, 3006,
  3032, 3056, 3079, 3101, 3121, 3141, 3160, 3178, 3196, 3213, 3229, 3245, 3260, 3275, 3289, 3302,
  3316, 3329, 3341, 3354, 3365, 3377, 3388, 3399, 3410, 3421, 3431, 3441, 3451, 3460, 3470, 3479,
  3488, 3497, 3505, 3514, 3522, 3530, 3538, 3546, 3554, 3561, 3569, 3576, 3583, 3590, 3597, 3604,
  3611, 3618, 3624, 3631, 3637, 3643, 3649, 3656, 3662, 3668, 3673, 3679, 3685, 3690, 3696, 3702,
  3707, 3712, 3718, 3723, 3728, 3733, 3738, 3743, 3748, 3753, 3758, 3762, 3767, 3772, 3776, 3781,
  3785, 3790, 3794, 3799, 3803, 3807, 3811, 3816, 3820, 3824, 3828, 3832, 3836, 3840, 3844, 3848,
  3852, 3855, 3859, 3863, 3867, 3870, 3874, 3878, 3881, 3885, 3888, 3892, 3895, 3899, 3902, 3906
};

static const int max_direct_to_nits_lut[128] = {
   100,  150,  200,  250,  300,  350,  400,  450,  500,  550,  600,  650,  700,  750,  800,  850,
   900,  950, 1000, 1050, 1100, 1150, 1200, 1250, 1300, 1350, 1400, 1450, 1500, 1550, 1600, 1650,
  1700, 1750, 1800, 1850, 1900, 1950, 2000, 2050, 2100, 2150, 2200, 2250, 2300, 2350, 2400, 2450,
  2500, 2550, 2600, 2650, 2700, 2750, 2800, 2850, 2900, 2950, 3000, 3050, 3100, 3150, 3200, 3250,
  3300, 3350, 3400, 3450, 3500, 3550, 3600, 3650, 3700, 3750, 3800, 3850, 3900, 3950, 4000, 4050,
  4100, 4150, 4200, 4250, 4300, 4350, 4400, 4450, 4500, 4550, 4600, 4650, 4700, 4750, 4800, 4850,
  4900, 4950, 5000, 5050, 5100, 5150, 5200, 5250, 5300, 5350, 5400, 5450, 5500, 5550, 5600, 5650,
  5700, 5750, 5800, 5850, 5900, 5950, 6000, 6050, 6100, 6150, 6200, 6250, 6300, 6350, 6400, 6450
};

// spreadsheet pq
static const int max_direct_to_pq_lut_2[32] = {
  2055, 2120, 2185, 2250, 2315, 2380, 2445, 2510, 2575, 2640, 2705, 2770, 2835, 2900, 2965, 3030,
  3095, 3160, 3225, 3290, 3355, 3420, 3485, 3550, 3615, 3680, 3745, 3810, 3875, 3940, 4005, 4070
};

// adjusted nits based on pq of spreadsheet
static const int max_direct_to_nits_lut_2_adj[32] = {
    94,  110,  129,  150,  175,  204,  237,  276,  320,  372,  431,  499,  578,  670,  775,  897,
  1037, 1200, 1387, 1605, 1856, 2147, 2485, 2876, 3330, 3857, 4470, 5183, 6014, 6982, 8113, 9434
};

// adjusted pq based on nits of spreadsheet
// static const int max_direct_to_pq_lut_2_adj[32] = {
//  2068, 2133, 2198, 2264, 2329, 2395, 2460, 2525, 2591, 2656, 2722, 2787, 2852, 2918, 2983, 3049,
//  3114, 3179, 3245, 3310, 3376, 3441, 3506, 3572, 3637, 3703, 3768, 3833, 3899, 3964, 4029, 4095
//};

// adjusted pq based on nits of spreadsheet and fine tuned for certain values 
// static const int max_direct_to_pq_lut_2_adj_ft[32] = {
//  2068, 2133, 2198, 2264, 2329, 2395, 2460, 2525, 2580, 2656, 2722, 2787, 2852, 2918, 2983, 3049,
//  3101, 3179, 3245, 3310, 3376, 3399, 3506, 3572, 3637, 3702, 3768, 3833, 3899, 3964, 4029, 4095
//};

// spreadsheet nits
static const int max_direct_to_nits_lut_2[32] = {
    96,  113,  132,  155,  181,  211,  245,  285,  332,  385,  447,  518,  601,  696,  807,  934,
  1082, 1252, 1450, 1678, 1943, 2250, 2607, 3020, 3501, 4060, 4710, 5467, 6351, 7382, 8588, 10000
};

static const int bt2020_vsvdb_cs[6] = {  43, 204,  33,  11, 181,  74 };
static const int p3_vsvdb_cs[6]     = {  67, 176,  38,  15, 174,  81 };
static const int bt709_vsvdb_cs[6]  = {  76, 153,  38,  15, 163,  84 };

static bool vsvdb_cs_matches(const int* c, const int* std_cs)
{
  for (int i = 0; i < 6; i++)
    if (c[i] != std_cs[i]) return false;

  return true;
}

static int vsvdb_cs_from_cap(const AmlDvCapSnapshot& cap)
{
  const int c[6] = { cap.dv_gx, cap.dv_gy,
                     cap.dv_bx, cap.dv_by,
                     cap.dv_rx, cap.dv_ry };

  if (vsvdb_cs_matches(c, bt2020_vsvdb_cs)) return 1;
  if (vsvdb_cs_matches(c, p3_vsvdb_cs)) return 0;
  if (vsvdb_cs_matches(c, bt709_vsvdb_cs)) return 2;

  return 3;
}

static bool dv_cap_edid_max_lum(const AmlDvCapSnapshot& cap, int& nitsOut)
{
  switch (cap.dv_ver)
  {
    case 0:
      if (!cap.has_max_v2)
        return false;
      nitsOut = max_direct_to_nits_lut_2[find_closest_lut_index(cap.dv_max_v2, max_direct_to_pq_lut_2, 32)];
      return true;
    case 1:
      if (!cap.has_max_v1)
        return false;
      nitsOut = max_direct_to_nits_lut[std::clamp(cap.dv_max_v1, 0, 127)];
      return true;
    case 2:
      if (!cap.has_max_v2)
        return false;
      nitsOut = max_direct_to_nits_lut_2[std::clamp(cap.dv_max_v2, 0, 31)];
      return true;
    default:
      return false;
  }
}

int aml_dv_effective_max_lum_nits(int dvType)
{
  const bool useEdid = aml_display_support_dv() &&
      (dvType == DV_TYPE_DISPLAY_LED ||
       !settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT));
  if (useEdid)
  {
    AmlDvCapSnapshot cap;
    int edidNits = 0;
    if (aml_read_dv_cap(cap) && dv_cap_edid_max_lum(cap, edidNits))
      return edidNits;
  }

  return std::clamp(
      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM), 96, 10000);
}

static thread_local bool s_inVsvdbSettingsSync = false;

namespace
{
struct ScopedVsvdbSyncGuard
{
  bool prev;
  bool active;
  explicit ScopedVsvdbSyncGuard(bool enable) : prev(s_inVsvdbSettingsSync), active(enable)
  {
    if (active)
      s_inVsvdbSettingsSync = true;
  }
  ~ScopedVsvdbSyncGuard()
  {
    if (active)
      s_inVsvdbSettingsSync = prev;
  }
};
} // namespace

std::string aml_build_vsvdb_payload_v1(bool syncSettings)
{
  int max_lum_nits_value = std::clamp(
      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM), 96, 10000);
  int max_lum_idx = find_closest_lut_index(max_lum_nits_value, max_direct_to_nits_lut, 128);
  int cs(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS));

  int max_lum_pq_value = 0;
  AmlDvCapSnapshot cap;
  bool haveCap = false;

  bool dv_dolby_vsvdb_inject(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT));
  // Inject On + DISPLAY: do not rewrite the setting (keeps spinner contiguous).
  // Inject Off + display has DV VSVDB: use live EDID (and peek into settings only when syncSettings is true).
  if (!dv_dolby_vsvdb_inject && aml_display_support_dv() && aml_read_dv_cap(cap))
  {
    haveCap = true;
    cs = vsvdb_cs_from_cap(cap);
    ScopedVsvdbSyncGuard syncGuard(syncSettings);
    if (syncSettings)
      settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS, cs);
    switch (cap.dv_ver)
    {
      case 0:
      {
        if (cap.has_max_v2)
        {
          max_lum_idx = find_closest_lut_index(cap.dv_max_v2, max_direct_to_pq_lut, 128);
          max_lum_nits_value = max_direct_to_nits_lut[max_lum_idx];
          if (syncSettings)
            settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, max_lum_nits_value);
        }
        break;
      }
      case 1:
      {
        if (cap.has_max_v1)
        {
          max_lum_idx = std::clamp(cap.dv_max_v1, 0, 127);
          max_lum_nits_value = max_direct_to_nits_lut[max_lum_idx];
          if (syncSettings)
            settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, max_lum_nits_value);
        }
        break;
      }
      case 2:
      {
        if (cap.has_max_v2)
        {
          const int v2_idx = std::clamp(cap.dv_max_v2, 0, 31);
          max_lum_nits_value = max_direct_to_nits_lut_2[v2_idx];
          if (syncSettings)
            settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, max_lum_nits_value);
          max_lum_pq_value = max_direct_to_pq_lut_2[v2_idx];
          max_lum_idx = find_closest_lut_index(max_lum_pq_value, max_direct_to_pq_lut, 128);
          if ((max_lum_idx > 17) && (max_lum_idx < 127)) max_lum_idx = max_lum_idx + 1;
        }
        break;
      }
      default:
        break;
    }
  }

  prepare_display_primaries_for_payload(cs, cap, haveCap);

  unsigned char byte[7];
  
  byte[0] = (1 << 5) |
            (1 << 2) |
            (1 << 1) |
            (1 << 0);

  byte[1] = (max_lum_idx << 1) |
            (0 << 0);

  byte[2] = (0 << 1) |
            (1 << 0);

  const double one_256 = 0.00390625;

  if (cs == 3)
  {
      byte[3] = (cap.dv_bx << 5) |
                ((cap.dv_by << 2) & 0x1C) |
                (1 << 0);

      byte[4] = (cap.dv_gx << 1) |
                (cap.dv_ry & 0x01);

      byte[5] = (cap.dv_gy << 1) |
                ((cap.dv_ry >> 1) & 0x01);

      byte[6] = (cap.dv_rx << 3) |
                ((cap.dv_ry >> 2 ) & 0x07);
  }
  else
  {
      const double* c = colour_space_row(cs);
      byte[3] = (static_cast<int>(c[4] / one_256) << 5) |
                ((static_cast<int>(c[5] / one_256) << 2) & 0x1C) |
                (1 << 0);

      byte[4] = (static_cast<int>(c[2] / one_256) << 1) |
                (static_cast<int>(c[1] / one_256) & 0x01);

      byte[5] = (static_cast<int>(c[3] / one_256) << 1) |
                ((static_cast<int>(c[1] / one_256) >> 1) & 0x01);

      byte[6] = (static_cast<int>(c[0] / one_256) << 3) |
                ((static_cast<int>(c[1] / one_256) >> 2 ) & 0x07);
  }
  std::stringstream ss;
  for (size_t i = 0; i < 7; i++) {
    ss << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << static_cast<int>(byte[i]);
  }
  const std::string payload = ss.str();
  if (syncSettings)
    settings()->SetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_PAYLOAD, payload);
  return payload;
}

void CalculateVSVDBPayload()
{
  aml_build_vsvdb_payload_v1(true);
}

std::string aml_build_vsvdb_payload_v2(enum DV_TYPE dv_type, bool syncSettings)
{
  int max_lum_nits_value = std::clamp(
      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM), 96, 10000);
  int max_lum_idx = find_closest_lut_index(max_lum_nits_value, max_direct_to_nits_lut_2_adj, 32);
  int cs(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS));
  AmlDvCapSnapshot cap;
  bool haveCap = false;

  bool dv_dolby_vsvdb_inject(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT));
  // TV-Led always uses the TV's own EDID VSVDB without overwriting saved Player-Led settings.
  const bool useEdid =
      aml_display_support_dv() && (dv_type == DV_TYPE_DISPLAY_LED || !dv_dolby_vsvdb_inject);
  const bool writeEdidToSettings =
      syncSettings && (dv_type != DV_TYPE_DISPLAY_LED) && !dv_dolby_vsvdb_inject;
  if (useEdid && aml_read_dv_cap(cap))
  {
    haveCap = true;
    cs = vsvdb_cs_from_cap(cap);
    ScopedVsvdbSyncGuard syncGuard(writeEdidToSettings);
    if (writeEdidToSettings)
      settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS, cs);
    switch (cap.dv_ver)
    {
      case 0:
      {
        if (cap.has_max_v2)
        {
          max_lum_idx = find_closest_lut_index(cap.dv_max_v2, max_direct_to_pq_lut_2, 32);
          max_lum_nits_value = max_direct_to_nits_lut_2[max_lum_idx];
          if (writeEdidToSettings)
            settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, max_lum_nits_value);
        }
        break;
      }
      case 1:
      {
        if (cap.has_max_v1)
        {
          const int v1_idx = std::clamp(cap.dv_max_v1, 0, 127);
          max_lum_nits_value = max_direct_to_nits_lut[v1_idx];
          if (writeEdidToSettings)
            settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, max_lum_nits_value);
          max_lum_idx = find_closest_lut_index(max_lum_nits_value, max_direct_to_nits_lut_2_adj, 32);
        }
        break;
      }
      case 2:
      {
        if (cap.has_max_v2)
        {
          max_lum_idx = std::clamp(cap.dv_max_v2, 0, 31);
          max_lum_nits_value = max_direct_to_nits_lut_2[max_lum_idx];
          if (writeEdidToSettings)
            settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, max_lum_nits_value);
        }
        break;
      }
      default:
        break;
    }
  }

  prepare_display_primaries_for_payload(cs, cap, haveCap);

  unsigned char byte[7];
  
  byte[0] = (2 << 5) |       // Version (2 [010]) in 7-5
            (2 << 2) |       // DM Version (2 [010]) in 4-2
            (0 << 1) |       // Backlight Control (Not Supported [0]) in 1
            (1 << 0);        // YUV 12 Bit (Supported [1]) in 0

  byte[1] = (0 << 3) |       // Minimum Luminance (PQ) in 7-3
            (0 << 2) |       // Global Dimming (Unsupported [0]) in 2
            (3 << 0);        // Backlight Min Lum (Disabled 3 [11]) in 1-0

  int dv_type_bits = (dv_type == DV_TYPE_DISPLAY_LED) ? 2 : 1;

  byte[2] = (max_lum_idx << 3) | // Maximum Luminance (PQ) in 7-3
            (0 << 2) |           // Reserved ([0]]) in 2
            (dv_type_bits << 0); // DV type in 1-0

  const double one_256 = 0.00390625;
  int dv_12b_444_bits = (dv_type == DV_TYPE_DISPLAY_LED) ? 0 : 1;

  if (cs == 3)
  {
      byte[3] = ((cap.dv_gx & 0x7F) << 1) |
                (dv_12b_444_bits << 0);

      byte[4] = ((cap.dv_gy & 0x7F) << 1) |
                (0 << 0);

      byte[5] = ((cap.dv_rx & 0x1F) << 3) |
                (cap.dv_bx & 0x07);

      byte[6] = ((cap.dv_ry & 0x1F) << 3) |
                (cap.dv_by & 0x07);
  }
  else
  {
    const double* c = colour_space_row(cs);
    byte[3] = (static_cast<int>(c[2] / one_256) << 1) | // Gx in 7-1
              (dv_12b_444_bits << 0);                   // 12b 444 (Unsupported [0]) in 0

    byte[4] = (static_cast<int>(c[3] / one_256) << 1) | // Gy in 7-1
              (0 << 0);                                 // 10b 444 (Unsupported [0]) in 0

    byte[5] = (static_cast<int>(c[0] / one_256) << 3) | // Rx in 7-3
              (static_cast<int>(c[4] / one_256) << 0);  // Bx in 2-0

    byte[6] = (static_cast<int>(c[1] / one_256) << 3) | // Ry in 7-3
              (static_cast<int>(c[5] / one_256) << 0);  // By in 2-0
  }
  std::stringstream ss;
  for (size_t i = 0; i < 7; i++) {
    ss << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << static_cast<int>(byte[i]);
  }
  const std::string payload = ss.str();
  if (syncSettings)
    settings()->SetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_PAYLOAD, payload);
  return payload;
}

void CalculateVSVDBPayload_2(enum DV_TYPE dv_type)
{
  aml_build_vsvdb_payload_v2(dv_type, true);
}

static void SyncVsvdbSettings(void*)
{
  const auto s = settings();
  const auto type = static_cast<DV_TYPE>(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE));
  const int maxLum = aml_dv_effective_max_lum_nits(type);
  const int sourceMaxPq = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata().source_max_pq;
  set_vsvdb_payload_ver(type, maxLum, sourceMaxPq);
}

static void QueueVsvdbSettingsSync()
{
  // A setting callback can run on a playback or JSON-RPC thread with its setting locked.
  static MESSAGING::ThreadMessageCallback callback{SyncVsvdbSettings, nullptr};
  CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &callback);
}

#if 0
void vsvdb_min_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data) {
  list.clear();
  list.emplace_back("PQ 0 (0.00000000 cd/m^2)", 0);
  list.emplace_back("PQ 20 (0.00064354 cd/m^2)", 1);
  list.emplace_back("PQ 40 (0.00223738 cd/m^2)", 2);
  list.emplace_back("PQ 60 (0.00478965 cd/m^2)", 3);
  list.emplace_back("PQ 80 (0.00837904 cd/m^2)", 4);
  list.emplace_back("PQ 100 (0.01310152 cd/m^2)", 5);
  list.emplace_back("PQ 120 (0.01906315 cd/m^2)", 6);
  list.emplace_back("PQ 140 (0.02637791 cd/m^2)", 7);
  list.emplace_back("PQ 160 (0.03516709 cd/m^2)", 8);
  list.emplace_back("PQ 180 (0.04555910 cd/m^2)", 9);
  list.emplace_back("PQ 200 (0.05768953 cd/m^2)", 10);
  list.emplace_back("PQ 220 (0.07170139 cd/m^2)", 11);
  list.emplace_back("PQ 240 (0.08774531 cd/m^2)", 12);
  list.emplace_back("PQ 260 (0.10597988 cd/m^2)", 13);
  list.emplace_back("PQ 280 (0.12657199 cd/m^2)", 14);
  list.emplace_back("PQ 300 (0.14969718 cd/m^2)", 15);
  list.emplace_back("PQ 320 (0.17554001 cd/m^2)", 16);
  list.emplace_back("PQ 340 (0.20429448 cd/m^2)", 17);
  list.emplace_back("PQ 360 (0.23616447 cd/m^2)", 18);
  list.emplace_back("PQ 380 (0.27136414 cd/m^2)", 19);
  list.emplace_back("PQ 400 (0.31011844 cd/m^2)", 20);
  list.emplace_back("PQ 420 (0.35266356 cd/m^2)", 21);
  list.emplace_back("PQ 440 (0.39924746 cd/m^2)", 22);
  list.emplace_back("PQ 460 (0.45013035 cd/m^2)", 23);
  list.emplace_back("PQ 480 (0.50558532 cd/m^2)", 24);
  list.emplace_back("PQ 500 (0.56589883 cd/m^2)", 25);
  list.emplace_back("PQ 520 (0.63137136 cd/m^2)", 26);
  list.emplace_back("PQ 540 (0.70231800 cd/m^2)", 27);
  list.emplace_back("PQ 560 (0.77906912 cd/m^2)", 28);
  list.emplace_back("PQ 580 (0.86197104 cd/m^2)", 29);
  list.emplace_back("PQ 600 (0.95138673 cd/m^2)", 30);
  list.emplace_back("PQ 620 (1.04769654 cd/m^2)", 31);
}

void vsvdb_max_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data) {
  list.clear();
  list.emplace_back("PQ 2055 (96 cd/m^2)", 0);      // 2068
  list.emplace_back("PQ 2120 (113 cd/m^2)", 1);     // 2133
  list.emplace_back("PQ 2185 (132 cd/m^2)", 2);     // 2198
  list.emplace_back("PQ 2250 (155 cd/m^2)", 3);     // 2264
  list.emplace_back("PQ 2315 (181 cd/m^2)", 4);     // 2329
  list.emplace_back("PQ 2380 (211 cd/m^2)", 5);     // 2395
  list.emplace_back("PQ 2445 (245 cd/m^2)", 6);     // 2460
  list.emplace_back("PQ 2510 (285 cd/m^2)", 7);     // 2525
  list.emplace_back("PQ 2575 (332 cd/m^2)", 8);     // 2591
  list.emplace_back("PQ 2640 (385 cd/m^2)", 9);     // 2656
  list.emplace_back("PQ 2705 (447 cd/m^2)", 10);    // 2722
  list.emplace_back("PQ 2770 (518 cd/m^2)", 11);    // 2787
  list.emplace_back("PQ 2835 (601 cd/m^2)", 12);    // 2852
  list.emplace_back("PQ 2900 (696 cd/m^2)", 13);    // 2918
  list.emplace_back("PQ 2965 (807 cd/m^2)", 14);    // 2983
  list.emplace_back("PQ 3030 (934 cd/m^2)", 15);    // 3049
  list.emplace_back("PQ 3095 (1082 cd/m^2)", 16);   // 3114
  list.emplace_back("PQ 3160 (1252 cd/m^2)", 17);   // 3179
  list.emplace_back("PQ 3225 (1450 cd/m^2)", 18);   // 3245
  list.emplace_back("PQ 3290 (1678 cd/m^2)", 19);   // 3310
  list.emplace_back("PQ 3355 (1943 cd/m^2)", 20);   // 3376
  list.emplace_back("PQ 3420 (2250 cd/m^2)", 21);   // 3441
  list.emplace_back("PQ 3485 (2607 cd/m^2)", 22);   // 3506
  list.emplace_back("PQ 3550 (3020 cd/m^2)", 23);   // 3572
  list.emplace_back("PQ 3615 (3501 cd/m^2)", 24);   // 3637
  list.emplace_back("PQ 3680 (4060 cd/m^2)", 25);   // 3703
  list.emplace_back("PQ 3745 (4710 cd/m^2)", 26);   // 3768
  list.emplace_back("PQ 3810 (5467 cd/m^2)", 27);   // 3833
  list.emplace_back("PQ 3875 (6351 cd/m^2)", 38);   // 3899
  list.emplace_back("PQ 3940 (7382 cd/m^2)", 29);   // 3964
  list.emplace_back("PQ 4005 (8588 cd/m^2)", 30);   // 4029
  list.emplace_back("PQ 4070 (10000 cd/m^2)", 31);  // 4095
}
#endif

static bool dv_type_supports_ipt_output(int type)
{
  switch (type)
  {
    case DV_TYPE_DISPLAY_LED:
      return aml_display_support_dv_std();
    case DV_TYPE_PLAYER_LED_LLDV:
      return aml_display_support_dv_ll();
    case DV_TYPE_PLAYER_LED_HDR:
    case DV_TYPE_PLAYER_LED_HDR2:
      return aml_display_support_hdr_pq();
    case DV_TYPE_VS10_ONLY:
    default:
      return false;
  }
}

static bool aml_display_no_dv_condition(const std::string& /*condition*/,
                                        const std::string& /*value*/,
                                        const std::shared_ptr<const CSetting>& /*setting*/,
                                        void* /*data*/)
{
  return !aml_display_support_dv();
}

static bool dv_display_capabilities_ready()
{
  // HPD alone can be high while a new EDID is still being read. Do not
  // overwrite a user's choice with an SDR fallback during that interval.
  return aml_display_connected() &&
         CSysfsPath("/sys/class/amhdmitx/amhdmitx0/edid_parsing")
                 .Get<std::string>().value_or("") == "ok";
}

static int dv_supported_output_type(int current)
{
  const bool dvStd = aml_display_support_dv_std();
  const bool dvLl = aml_display_support_dv_ll();
  const bool hdrPq = aml_display_support_hdr_pq();
  if ((current == DV_TYPE_DISPLAY_LED && dvStd) ||
      (current == DV_TYPE_PLAYER_LED_LLDV && dvLl) ||
      ((current == DV_TYPE_PLAYER_LED_HDR || current == DV_TYPE_PLAYER_LED_HDR2) && hdrPq) ||
      current == DV_TYPE_VS10_ONLY)
    return current;

  if (dvStd)
    return DV_TYPE_DISPLAY_LED;
  if (dvLl)
    return DV_TYPE_PLAYER_LED_LLDV;
  if (hdrPq)
    return DV_TYPE_PLAYER_LED_HDR2;
  return DV_TYPE_VS10_ONLY;
}

static bool dv_processor_supported(int processor)
{
  return processor == 0 ||
         ((processor == 1 || processor == 2) && aml_display_support_hdr_pq()) ||
         ((processor == 3 || processor == 4) && aml_display_support_dv_ll());
}

void dv_type_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data) {
  list.clear();
  if (aml_display_support_dv_std()) list.emplace_back(g_localizeStrings.Get(60023), DV_TYPE_DISPLAY_LED);
  if (aml_display_support_dv_ll()) list.emplace_back(g_localizeStrings.Get(60024), DV_TYPE_PLAYER_LED_LLDV);
  if (aml_display_support_hdr_pq()) list.emplace_back(g_localizeStrings.Get(60025), DV_TYPE_PLAYER_LED_HDR);
  if (aml_display_support_hdr_pq()) list.emplace_back(g_localizeStrings.Get(60579), DV_TYPE_PLAYER_LED_HDR2);
  list.emplace_back(g_localizeStrings.Get(60026), DV_TYPE_VS10_ONLY);

  if (dv_display_capabilities_ready())
    current = dv_supported_output_type(current);
  else if (std::none_of(list.begin(), list.end(),
                       [current](const auto& option) { return option.value == current; }))
  {
    // Keep the existing label honest until receiver capabilities are valid.
    const int label = current == DV_TYPE_DISPLAY_LED ? 60023 :
                      current == DV_TYPE_PLAYER_LED_LLDV ? 60024 :
                      current == DV_TYPE_PLAYER_LED_HDR ? 60025 : 60579;
    list.emplace_back(g_localizeStrings.Get(label), current);
  }
}

void dv_processor_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data) {
  list.clear();
  list.emplace_back(g_localizeStrings.Get(60503), 0);
  if (aml_display_support_hdr_pq()) list.emplace_back(g_localizeStrings.Get(60580), 2);
  if (aml_display_support_hdr_pq()) list.emplace_back(g_localizeStrings.Get(60504), 1);
  if (aml_display_support_dv_ll()) list.emplace_back(g_localizeStrings.Get(60506), 4);
  if (aml_display_support_dv_ll()) list.emplace_back(g_localizeStrings.Get(60505), 3);
  if (dv_display_capabilities_ready())
  {
    if (!dv_processor_supported(current))
      current = 0;
  }
  else if (std::none_of(list.begin(), list.end(),
                       [current](const auto& option) { return option.value == current; }))
  {
    const int label = current == 1 ? 60504 : current == 2 ? 60580 :
                      current == 3 ? 60505 : 60506;
    list.emplace_back(g_localizeStrings.Get(label), current);
  }
}

// 0 Off
// 1 DV as HDR10 444 12 Bit
// 2 DV as HDR10 422 12 Bit
// 3 DV as LLDV 422 12 Bit
// 4 DV as LLDV 444 12 Bit
// 5 DV as LLDV RGB Full 12 Bit

void add_vs10_bypass(std::vector<IntegerSettingOption>& list) {list.emplace_back(g_localizeStrings.Get(60063), DOLBY_VISION_OUTPUT_MODE_BYPASS);}
void add_vs10_dv_bypass(std::vector<IntegerSettingOption>& list) {list.emplace_back(g_localizeStrings.Get(60063), DOLBY_VISION_OUTPUT_MODE_IPT);}
void add_vs10_sdr(std::vector<IntegerSettingOption>& list) {list.emplace_back(g_localizeStrings.Get(60064), DOLBY_VISION_OUTPUT_MODE_SDR10);}
void add_vs10_hdr10(std::vector<IntegerSettingOption>& list) {list.emplace_back(g_localizeStrings.Get(60065), DOLBY_VISION_OUTPUT_MODE_HDR10);}
void add_vs10_dv(std::vector<IntegerSettingOption>& list) {list.emplace_back(g_localizeStrings.Get(60066), DOLBY_VISION_OUTPUT_MODE_IPT);}

static bool vs10_dv_requires_ipt_for_native_output(int type)
{
  return type == DV_TYPE_DISPLAY_LED || type == DV_TYPE_PLAYER_LED_LLDV;
}

static int vs10_hlg_default(int type, bool hdrPq, bool hlg)
{
  if (hlg || type == DV_TYPE_VS10_ONLY)
    return DOLBY_VISION_OUTPUT_MODE_BYPASS;

  return hdrPq ? DOLBY_VISION_OUTPUT_MODE_HDR10 : DOLBY_VISION_OUTPUT_MODE_IPT;
}

void vs10_sdr_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data)
{
  list.clear();
  add_vs10_bypass(list);
  add_vs10_sdr(list);
  const int dvType = aml_dv_type();
  const bool hdrPq = aml_display_support_hdr_pq();
  const bool iptSupported = dv_type_supports_ipt_output(dvType);
  if (hdrPq) add_vs10_hdr10(list);
  if (iptSupported) add_vs10_dv(list);

  // Preserve saved user preference across VS10 Only or temporary non-PQ displays;
  // playback falls back to BYPASS in aml_vs10_by_setting().
  const bool hasCurrent = std::any_of(
      list.begin(), list.end(), [current](const auto& option) { return option.value == current; });
  if (!hasCurrent)
  {
    const bool capsReady = dv_display_capabilities_ready();
    if (current == DOLBY_VISION_OUTPUT_MODE_HDR10)
    {
      if (capsReady && !hdrPq)
        list.emplace(list.begin(),
                     g_localizeStrings.Get(60063) + " (" + g_localizeStrings.Get(60065) + ")",
                     current);
      else
        add_vs10_hdr10(list);
    }
    else if (current == DOLBY_VISION_OUTPUT_MODE_IPT)
    {
      if ((capsReady || dvType == DV_TYPE_VS10_ONLY) && !iptSupported)
        list.emplace(list.begin(),
                     g_localizeStrings.Get(60063) + " (" + g_localizeStrings.Get(60066) + ")",
                     current);
      else
        add_vs10_dv(list);
    }
  }
}

void vs10_hdr10_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data)
{
  list.clear();
  if (aml_display_support_hdr_pq()) add_vs10_bypass(list);
  add_vs10_sdr(list);
  if (aml_display_support_hdr_pq()) add_vs10_hdr10(list);
  if (dv_type_supports_ipt_output(aml_dv_type())) add_vs10_dv(list);
}

void vs10_hdr_hlg_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data)
{
  list.clear();
  if (aml_display_support_hdr_hlg()) add_vs10_bypass(list);
  add_vs10_sdr(list);
  if (aml_display_support_hdr_pq()) add_vs10_hdr10(list);
  if (dv_type_supports_ipt_output(aml_dv_type())) add_vs10_dv(list);
}

void vs10_dv_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data)
{
  list.clear();
  const auto type = aml_dv_type();
  if ((type == DV_TYPE_PLAYER_LED_HDR || type == DV_TYPE_PLAYER_LED_HDR2) &&
      aml_display_support_hdr_pq())
  {
    add_vs10_bypass(list);
    add_vs10_sdr(list);
    // IPT uses the player-led Dolby processing path and signals HDR10 here.
    list.emplace_back(g_localizeStrings.Get(60065), DOLBY_VISION_OUTPUT_MODE_IPT);
    return;
  }

  const bool supportsDv = dv_type_supports_ipt_output(type);
  const bool bypass = current == DOLBY_VISION_OUTPUT_MODE_BYPASS;
  if (supportsDv && bypass && vs10_dv_requires_ipt_for_native_output(type) &&
      dv_display_capabilities_ready())
    current = DOLBY_VISION_OUTPUT_MODE_IPT;

  if (!supportsDv || current == DOLBY_VISION_OUTPUT_MODE_BYPASS)
    add_vs10_bypass(list);
  add_vs10_sdr(list);
  if (supportsDv || current == DOLBY_VISION_OUTPUT_MODE_IPT)
    add_vs10_dv_bypass(list);
}

static bool repair_vs10_bypass_settings(int type, int hlgMode, const std::shared_ptr<CSettings>& s)
{
  bool changed = false;
  if (vs10_dv_requires_ipt_for_native_output(type) &&
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV) == DOLBY_VISION_OUTPUT_MODE_BYPASS &&
      dv_type_supports_ipt_output(type))
  {
    changed = s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV,
                        DOLBY_VISION_OUTPUT_MODE_IPT);
    if (changed)
      logM(LOGINFO, "Use native Dolby Vision processing for the selected DV output type");
  }

  if (hlgMode != DOLBY_VISION_OUTPUT_MODE_BYPASS &&
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG) == DOLBY_VISION_OUTPUT_MODE_BYPASS &&
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, hlgMode))
  {
    logM(LOGINFO, "Receiver does not support HLG bypass, using {}",
         aml_dv_output_mode_to_string(hlgMode));
    changed = true;
  }

  return changed;
}

static void migrate_vs10_preferences()
{
  const auto s = settings();
  if (s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_PREFERENCES_MIGRATED))
    return;

  // This setting was unreachable in the old UI. VS10 Only could leave it at
  // SDR10 even after returning to an HDR output type.
  if (s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS) ==
      DOLBY_VISION_OUTPUT_MODE_SDR10)
  {
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS,
              DOLBY_VISION_OUTPUT_MODE_BYPASS);

    // Restore the previous exit defaults for profiles upgraded in VS10 Only.
    if (aml_dv_type() == DV_TYPE_VS10_ONLY &&
        s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10) ==
            DOLBY_VISION_OUTPUT_MODE_SDR10 &&
        s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG) ==
            DOLBY_VISION_OUTPUT_MODE_SDR10 &&
        s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV) ==
            DOLBY_VISION_OUTPUT_MODE_SDR10)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10,
                DOLBY_VISION_OUTPUT_MODE_BYPASS);
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG,
                DOLBY_VISION_OUTPUT_MODE_BYPASS);
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV,
                DOLBY_VISION_OUTPUT_MODE_IPT);
    }

    logM(LOGINFO, "Reset legacy HDR10+ VS10 SDR mapping to bypass");
  }

  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_PREFERENCES_MIGRATED, true);
  s->Save();
}

CDolbyVisionAML::CDolbyVisionAML()
{
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_vsif_hold", 0);
}

CDolbyVisionAML::~CDolbyVisionAML()
{
  if (auto announcer = CServiceBroker::GetAnnouncementManager())
    announcer->RemoveAnnouncer(this);
  if (auto component = CServiceBroker::GetSettingsComponent())
    if (auto current = component->GetSettings())
      current->GetSettingsManager()->UnregisterCallback(this);
}

void CDolbyVisionAML::ValidateOutputSettings()
{
  if (!aml_support_dolby_vision() || !dv_display_capabilities_ready())
    return;

  const auto s = settings();
  const bool assigned = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED);
  const int previous = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
  const int processor = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  // An invalid sentinel requests the preferred type only for first setup.
  const int type = dv_supported_output_type(assigned ? previous : -1);
  const bool hdrPq = aml_display_support_hdr_pq();
  const bool hlg = aml_display_support_hdr_hlg();
  const int hlgMode = vs10_hlg_default(type, hdrPq, hlg);

  aml_dv_notify_display_caps_changed();

  if (assigned)
  {
    const bool processorValid = dv_processor_supported(processor);
    const bool repaired = repair_vs10_bypass_settings(type, hlgMode, s);
    if (type == previous && processorValid && !repaired)
      return;

    if (!processorValid)
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, 0);
    if (type != previous)
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, type);

    s->Save();
    if (type != previous || !processorValid)
      logM(LOGWARNING,
           "DV receiver capabilities changed: output type {} -> {}, processor {} -> {} "
           "(dv_std={} dv_ll={} hdr_pq={})",
           previous, type, processor, processorValid ? processor : 0,
           aml_display_support_dv_std(), aml_display_support_dv_ll(), hdrPq);
    return;
  }

  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, 0);
  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO, false);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, type);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, DOLBY_VISION_OUTPUT_MODE_BYPASS);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS, DOLBY_VISION_OUTPUT_MODE_BYPASS);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, hlgMode);

  const bool playerLedHdr = type == DV_TYPE_PLAYER_LED_HDR || type == DV_TYPE_PLAYER_LED_HDR2;
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV,
            playerLedHdr ? DOLBY_VISION_OUTPUT_MODE_BYPASS : DOLBY_VISION_OUTPUT_MODE_IPT);
  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED, true);
  s->Save();

  logM(LOGINFO,
       "CDolbyVisionAML: auto-assigned DV output type {} from display capabilities "
       "(dv_std={} dv_ll={} hdr_pq={} hlg={})",
       aml_dv_type_to_string(static_cast<DV_TYPE>(type)), aml_display_support_dv_std(),
         aml_display_support_dv_ll(), hdrPq, hlg);
}

static int GetEffectiveStdOutputMode()
{
  const auto s = settings();
  if (!s)
    return 0;
  if (s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE) != DV_TYPE_DISPLAY_LED ||
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE) == DV_MODE_OFF ||
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) != 0)
    return 0;
  const int mode = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_OUTPUT);
  return (mode == 1 || mode == 2) ? mode : 0;
}

static void SetStdSysfs(const char* sysfsPath, bool enable)
{
  CSysfsPath path(sysfsPath);
  if (!path.Exists())
    return;

  const std::string requested = enable ? "Y" : "N";
  if (path.Get<std::string>() == requested)
    return;

  try
  {
    path.Set(requested);
    if (path.Get<std::string>() != requested)
      CLog::Log(LOGERROR, "Dolby Vision: {} did not read back as {}", sysfsPath, requested);
    else
      CLog::Log(LOGDEBUG, "Dolby Vision: {} request {}", sysfsPath, requested);
  }
  catch (const std::exception& e)
  {
    CLog::Log(LOGERROR, "Dolby Vision: failed to write {}: {}", sysfsPath, e.what());
  }
}

static std::string ParseStatusToken(const std::string& status, const std::string& key)
{
  const std::string needle = key + "=";
  size_t pos = status.find(needle);
  while (pos != std::string::npos)
  {
    if (pos == 0 || status[pos - 1] == ' ')
    {
      const size_t valStart = pos + needle.size();
      const size_t valEnd = status.find_first_of(" \t\r\n", valStart);
      return status.substr(valStart,
                           valEnd == std::string::npos ? std::string::npos : valEnd - valStart);
    }
    pos = status.find(needle, pos + 1);
  }
  return "";
}

static bool ParseSettledStdStatus(const std::string& status,
                                  const std::string& prefix,
                                  bool retrySourceUnavailable,
                                  std::string& active,
                                  std::string& reason)
{
  active = ParseStatusToken(status, prefix + "active");
  reason = ParseStatusToken(status, prefix + "reason");
  const std::string enabled = ParseStatusToken(status, prefix + "enabled");
  const std::string request = ParseStatusToken(status, prefix + "request");
  if (request.empty() || request != ParseStatusToken(status, prefix + "handled"))
    return false;
  if (reason == "disabled")
    return enabled == "0" && active == "0";
  if (enabled != "1" || reason.empty() || reason == "idle" || reason == "settings_blocked" ||
      reason == "source_changed" || reason == "no_output" || reason == "ycc_requested")
    return false;
  if (active == "1")
    return ParseStatusToken(status, "verify_pending") != "1";
  return active == "0" && !(reason == "source_unavailable" && retrySourceUnavailable);
}

void CDolbyVisionAML::ApplyStdOutputSetting()
{
  const int mode = GetEffectiveStdOutputMode();
  const bool wantIpt = (mode == 1 || mode == 2);
  const bool wantYcc = (mode == 2);

  // Mode 2 prefers YCbCr direct subtitles and enables direct IPT as an atomic
  // kernel fallback for IPT-encoded sources (e.g. Profile 5). Disable IPT
  // before YCC and enable YCC before IPT to avoid transient intermediate routes.
  if (!wantIpt)
    SetStdSysfs("/sys/module/amdolby_vision/parameters/dv_std_ipt", false);
  if (!wantYcc)
    SetStdSysfs("/sys/module/amdolby_vision/parameters/dv_std_ycc", false);
  if (wantYcc)
    SetStdSysfs("/sys/module/amdolby_vision/parameters/dv_std_ycc", true);
  if (wantIpt)
    SetStdSysfs("/sys/module/amdolby_vision/parameters/dv_std_ipt", true);
}

void CDolbyVisionAML::ProcessStdOutputCheck()
{
  constexpr auto delay = std::chrono::milliseconds(1500);
  if (m_stdOutputDirty.load() || m_requestedCheck.load() != PlaybackCheck::None)
  {
    const bool changed = m_stdOutputDirty.exchange(false);
    const auto request = m_requestedCheck.exchange(PlaybackCheck::None);
    if (changed)
      ApplyStdOutputSetting();
    m_checkMode = (request == PlaybackCheck::Start ||
                   (changed && request != PlaybackCheck::Stop && aml_dv_playback_active()))
                      ? GetEffectiveStdOutputMode() : 0;
    // delayrefreshchange uses 100 ms units. Allow the configured HDMI pause
    // in addition to the three samples normally sufficient for startup.
    const int hdmiPause = m_checkMode ? settings()->GetInt("videoscreen.delayrefreshchange") : 0;
    m_checksLeft = m_checkMode ? 3 + (std::max(0, hdmiPause) + 14) / 15 : 0;
    m_nextCheck = std::chrono::steady_clock::now() + delay;
  }
  if (!m_checksLeft || std::chrono::steady_clock::now() < m_nextCheck)
    return;

  --m_checksLeft;
  if (GetEffectiveStdOutputMode() != m_checkMode || CheckStdOutputStatus(m_checkMode))
    m_checksLeft = 0;
  else
    m_nextCheck = std::chrono::steady_clock::now() + delay;
}

// HDMI mode switching and the first kernel submission can lag OnAVStart.
// Retry an unsettled state, and notify only on a completed native fallback.
bool CDolbyVisionAML::CheckStdOutputStatus(int mode)
{
  if (!aml_dv_playback_active() ||
      CServiceBroker::GetDataCacheCore().GetVideoHdrType() != StreamHdrType::HDR_TYPE_DOLBYVISION ||
      !aml_is_dv_enable() || aml_dv_dolby_vision_mode() != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
    return false;

  constexpr const char* iptStatusPath = "/sys/module/amdolby_vision/parameters/dv_std_ipt_status";
  CSysfsPath routeStatus(mode == 1 ? iptStatusPath
                                  : "/sys/module/amdolby_vision/parameters/dv_std_ycc_status");
  std::string status = routeStatus.Get<std::string>().value_or("");
  std::string active;
  std::string reason;
  if (!ParseSettledStdStatus(status, "", m_checksLeft != 0, active, reason) ||
      reason == "disabled")
    return false;

  const bool iptFallback = mode == 2 && active == "0" && reason == "source_ipt";
  if (iptFallback)
  {
    // Current kernels publish both route decisions in one YCC status snapshot.
    // Older kernels expose the IPT decision only in its separate status file.
    std::string prefix = "ipt_";
    if (ParseStatusToken(status, "ipt_enabled").empty())
    {
      CSysfsPath iptStatus(iptStatusPath);
      status = iptStatus.Get<std::string>().value_or("");
      prefix.clear();
      if (status.empty())
      {
        CSysfsPath iptControl("/sys/module/amdolby_vision/parameters/dv_std_ipt");
        if (m_checksLeft || (iptControl.Exists() && iptControl.Get<std::string>() != "N"))
          return false;
        reason = "disabled";
      }
    }
    if (reason != "disabled" &&
        !ParseSettledStdStatus(status, prefix, m_checksLeft != 0, active, reason))
      return false;
  }

  if (active == "1")
  {
    if (iptFallback)
      CLog::Log(LOGINFO, "Dolby Vision: STDV direct mode 2 active via direct IPT fallback ({})", status);
    else
      CLog::Log(LOGINFO, "Dolby Vision: STDV direct mode {} active ({})", mode, status);
    return true;
  }

  if (m_requestedCheck.load() != PlaybackCheck::None || m_stdOutputDirty.load())
    return true;

  int reasonId = 69269;
  if (reason == "hw_verify_failed")
  {
    reasonId = 69270;
  }
  else if (reason == "disabled")
  {
    reasonId = 69271;
  }
  else if (reason == "mode")
  {
    CSysfsPath multiPath("/sys/module/amdolby_vision/parameters/amdv_multi_dv_mode");
    const bool hasDovi5 = multiPath.Exists() && multiPath.Get<int>().value_or(0) != 0;
    reasonId = hasDovi5 ? 69268 : 69267;
  }

  const std::string modeLabel = g_localizeStrings.Get(mode == 1 ? 69263 : 69264);
  const std::string reasonLabel = g_localizeStrings.Get(reasonId);
  const std::string body =
      modeLabel + " - " + g_localizeStrings.Get(69266) + " (" + reasonLabel + ")";

  CLog::Log(LOGWARNING, "Dolby Vision: STDV direct mode {} fell back to native ({})", mode, status);
  CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning,
                                        g_localizeStrings.Get(69265),
                                        body,
                                        6000);
  return true;
}

bool CDolbyVisionAML::Setup()
{
  CLog::Log(LOGDEBUG, "CDolbyVisionAML::Setup - Begin");

  if (!aml_support_dolby_vision())
  {
    set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, false);
    settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, DV_MODE_OFF);
    ApplyStdOutputSetting();
    CLog::Log(LOGDEBUG, "CDolbyVisionAML::Setup - Device does not support Dolby Vision - exiting setup");
    return false;
  }

  const auto settingsManager = settings()->GetSettingsManager();

  settingsManager->AddDynamicCondition("amldisplaynodv", aml_display_no_dv_condition);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionType", dv_type_filler);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionProcessor", dv_processor_filler);
// settingsManager->RegisterSettingOptionsFiller("DolbyVisionVSVDBMinLum", vsvdb_min_filler);
// settingsManager->RegisterSettingOptionsFiller("DolbyVisionVSVDBMaxLum", vsvdb_max_filler);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionVS10SDR8", vs10_sdr_filler);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionVS10SDR10", vs10_sdr_filler);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionVS10HDR10", vs10_hdr10_filler);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionVS10HDR10Plus", vs10_hdr10_filler);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionVS10HDRHLG", vs10_hdr_hlg_filler);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionVS10DV", vs10_dv_filler);

  migrate_vs10_preferences();
  ValidateOutputSettings();

  // Sync display EDID into Player-Led read-only fields once on the single-threaded startup path
  // (before registering callbacks or starting background playback threads).
  {
    const auto s = settings();
    const auto effectiveType = static_cast<DV_TYPE>(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE));
    if (dv_display_capabilities_ready() && effectiveType != DV_TYPE_DISPLAY_LED &&
        aml_display_support_dv() && !s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT))
    {
      const int maxLum = std::clamp(
          s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM), 96, 10000);
      set_vsvdb_payload_ver(effectiveType, maxLum, 0);
    }
  }

  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE_ON_LUMINANCE, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_OUTPUT,
              CSysfsPath("/sys/module/amdolby_vision/parameters/dv_std_ipt").Exists() ||
                  CSysfsPath("/sys/module/amdolby_vision/parameters/dv_std_ycc").Exists());
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE, true);
  set_visible(CSettings::SETTING_VIDEOPLAYER_CONVERTDOVI, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO2_THRESHOLD, true);

  // Register for ui dv mode change - to change on the fly.
  std::set<std::string> settingSet;
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE_ON_LUMINANCE);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_DOLBYVISION);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_OUTPUT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT);  
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST);
  settingSet.insert(CSettings::SETTING_SUBTITLES_DOLBYVISION_L5_SIGNAL_MODE);
// settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_LIMITER);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_LUMINANCE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_CLL);
  settingSet.insert(CSettings::SETTING_COREELEC_AUDIO_DDR_PRIORITY);
  settingsManager->RegisterCallback(this, settingSet);

  // register for announcements to capture OnWake and re-apply DV if needed.
  auto announcer = CServiceBroker::GetAnnouncementManager();
  announcer->AddAnnouncer(this);

  aml_dv_write_vsvdb_policy();
  aml_dv_push_l5_flags();
  ApplyStdOutputSetting();

  // The kernel display state survives a Kodi crash. Reconcile both the
  // graphics input and output before drawing the new process's SDR GUI.
  if (aml_dv_mode() == DV_MODE_ON)
    aml_dv_start();
  else
    aml_dv_close();

  aml_apply_hdr10_overrides();

  CLog::Log(LOGDEBUG, "CDolbyVisionAML::Setup - Complete");

  return true;
}

void CDolbyVisionAML::OnSettingChanged(const std::shared_ptr<const CSetting>& setting) 
{
  if (!setting) return;

  const std::string& settingIdEarly = setting->GetId();
  if (s_inVsvdbSettingsSync &&
      (settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS ||
       settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM))
    return;

  if (settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10 ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG ||
      settingIdEarly == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV)
  {
    QueueVsvdbSettingsSync();
    return;
  }

  if (setting->GetId() == CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_OUTPUT)
  {
    // The kernel owns the frame-matched transition; do not restart the
    // display pipeline or rewrite VSVDB solely for this switch.
    m_stdOutputDirty.store(true);
    return;
  }

  if (setting->GetId() == CSettings::SETTING_VIDEOSCREEN_GUISATURATION_DOLBYVISION)
  {
    if (!aml_dv_playback_active())
      aml_dv_start();
    return;
  }

  if (setting->GetId() == CSettings::SETTING_COREELEC_AUDIO_DDR_PRIORITY)
  {
    aml_set_audio_ddr_urgent(settings()->GetBool(CSettings::SETTING_COREELEC_AUDIO_DDR_PRIORITY));
    return;
  }

  if (setting->GetId() == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED)
  {
    if (!settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED))
      ValidateOutputSettings();
    return;
  }

  enum DV_TYPE dv_type(static_cast<DV_TYPE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)));

  enum DV_MODE dv_mode(static_cast<DV_MODE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE)));
  unsigned int dv_vp(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR));

  bool dv_type_vp_auto(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO));

  const std::string& settingId = setting->GetId();

  if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_HDR10_LIMITER ||
      settingId == CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_LUMINANCE ||
      settingId == CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_CLL)
  {
    aml_apply_hdr10_overrides();
    return;
  }

  if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST ||
      settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS)
  {
    if (aml_is_dv_enable() && aml_dv_dolby_vision_mode() == DOLBY_VISION_OUTPUT_MODE_SDR10)
      aml_dv_set_sdr_source_max_nits(aml_dv_sdr_boost_param());
    return;
  }

  if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE)
  {
    // Not working for some cases - needs video playback for mode switch to work correctly everytime.
    // enum DV_MODE dv_mode(static_cast<DV_MODE>(std::dynamic_pointer_cast<const CSettingInt>(setting)->GetValue()));
    // if (dv_mode == DV_MODE_ON) ? aml_dv_on(DOLBY_VISION_OUTPUT_MODE_IPT) : aml_dv_off();
    QueueVsvdbSettingsSync();
    if ((dv_mode == DV_MODE_ON) && (dv_vp != 0)) settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, 0);
    if ((dv_mode == DV_MODE_ON) && dv_type_vp_auto) settings()->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO, false);
  }
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)
  {
    if (dv_display_capabilities_ready())
    {
      const auto s = settings();
      const int hlgMode =
          vs10_hlg_default(dv_type, aml_display_support_hdr_pq(), aml_display_support_hdr_hlg());
      if (repair_vs10_bypass_settings(dv_type, hlgMode, s))
        s->Save();
    }

    // Not working for some cases - needs video playback for mode switch to work correctly everytime.
    // aml_dv_start();
    QueueVsvdbSettingsSync();
  }
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR)
  {
    if ((dv_vp != 0) && (dv_mode == DV_MODE_ON)) settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, DV_MODE_ON_DEMAND);
    switch (dv_vp)
    {
    case 1:
      settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, DV_TYPE_PLAYER_LED_HDR);
      break;
    case 2:
      settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, DV_TYPE_PLAYER_LED_HDR2);
      break;
    case 3:
      settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, DV_TYPE_PLAYER_LED_LLDV);
      break;
    case 4:
      settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, DV_TYPE_PLAYER_LED_LLDV);
      break;
    default:
      break;
    }
    QueueVsvdbSettingsSync();
  }
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE_ON_LUMINANCE)
  {
    aml_dv_set_osd_max(aml_dv_osd_max_nits());
    QueueVsvdbSettingsSync();
  }
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO)
  {
    QueueVsvdbSettingsSync();
    if (dv_type_vp_auto && (dv_mode == DV_MODE_ON)) settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, DV_MODE_ON_DEMAND);
  }
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5 ||
           settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST ||
           settingId == CSettings::SETTING_SUBTITLES_DOLBYVISION_L5_SIGNAL_MODE)
  {
    aml_dv_push_l5_flags();
  }

  if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE ||
      settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE ||
      settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR)
  {
    m_stdOutputDirty.store(true);
  }
}

void CDolbyVisionAML::Announce(ANNOUNCEMENT::AnnouncementFlag flag,
              const std::string& sender,
              const std::string& message,
              const CVariant& data)
{
  // When Wake from Suspend re-trigger DV if in DV_MODE_ON
  if ((flag == ANNOUNCEMENT::System) && (message == "OnWake"))
  {
    ValidateOutputSettings();
    aml_dv_push_l5_flags();
    m_stdOutputDirty.store(true);
    aml_dv_start();
  }

  if ((flag == ANNOUNCEMENT::Player) && (message == "OnAVStart"))
    m_requestedCheck.store(PlaybackCheck::Start);

  if ((flag == ANNOUNCEMENT::Player) && (message == "OnStop"))
  {
    m_requestedCheck.store(PlaybackCheck::Stop);
    aml_dv_restore_gui_osd_max();
  }
}

/*
 *  Copyright (C) 2024 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DolbyVisionAML.h"
#include "GUIDialogAmlDisplayDeviceSettings.h"
#include "GUIDialogAmlVS10Settings.h"

#include <cmath>
#include <cstdio>
#include <iostream>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>

#include "ServiceBroker.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/SettingsManager.h"
#include "settings/lib/Setting.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIDialog.h"
#include "guilib/GUIWindow.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "guilib/WindowIDs.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "messaging/ApplicationMessenger.h"
#include "messaging/helpers/DialogHelper.h"
#include "threads/Timer.h"
#include "utils/AMLUtils.h"
#include "utils/StringUtils.h"
#include "utils/Variant.h"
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

// adjusted nits based on pq of spreadsheet
static const int max_direct_to_nits_lut_2_adj[32] = {
    94,  110,  129,  150,  175,  204,  237,  276,  320,  372,  431,  499,  578,  670,  775,  897,
  1037, 1200, 1387, 1605, 1856, 2147, 2485, 2876, 3330, 3857, 4470, 5183, 6014, 6982, 8113, 9434
};

namespace
{
// dovi5 PQ12ToL in Q18, at 2055 + 65 * maxIdx and 20 * minIdx respectively.
constexpr std::array<uint32_t, 32> SDR_VSVDB_V2_MAX_Q18{
    24599237,   28808322,   33684140,   39327509,   45855198,   53401786,   62123732,
    72199191,   83834954,   97269927,   112782557,  130690816,  151364859,  175233660,
    202798827,  234635287,  271414746,  313918679,  363064529,  419908635,  485690547,
    561859189,  650123687,  752462681,  871210071,  1009109217, 1169414421, 1355917453,
    1573118284, 1826341126, 2121943702, 2467389674};
constexpr std::array<uint32_t, 32> SDR_VSVDB_V2_MIN_Q18{
    0,     167,   580,   1240,  2169,   3390,   4931,   6822,   9092,   11775,  14907,
    18523, 22662, 27365, 32674, 38635,  45295,  52703,  60911,  69975,  79952,  90902,
    102889, 115979, 130241, 145750, 162581, 180815, 200537, 221835, 244800, 269532};

struct SdrVsvdbLuminance
{
  bool useV1;
  int maxIdx;
  int minIdx;
  uint64_t maxQ18;
};

constexpr uint64_t aml_sdr_vsvdb_min_q18(bool useV1, int minIdx)
{
  return useV1 ? (static_cast<uint64_t>(minIdx) * minIdx * (1ULL << 18)) / (127ULL * 127ULL)
               : SDR_VSVDB_V2_MIN_Q18[minIdx];
}

SdrVsvdbLuminance aml_resolve_sdr_vsvdb_luminance(int maxNits)
{
  // Only the internal SDR mapping uses the closest of the two target grids.
  const int idx1 = find_closest_lut_index(maxNits, max_direct_to_nits_lut, 128);
  const int idx2 = find_closest_lut_index(maxNits, max_direct_to_nits_lut_2_adj, 32);
  const bool useV1 = maxNits >= 100 && std::abs(max_direct_to_nits_lut[idx1] - maxNits) <=
                                       std::abs(max_direct_to_nits_lut_2_adj[idx2] - maxNits);
  const int maxIdx = useV1 ? idx1 : idx2;
  const uint64_t maxQ18 = useV1 ? static_cast<uint64_t>(100 + 50 * maxIdx) << 18
                                : SDR_VSVDB_V2_MAX_Q18[maxIdx];

  // Core 3 Mode 3 scales the mapped peak to 100 nit and has a fixed 0.005-nit
  // BT.1886 floor. Allow up to 100 / 19800 nit at its input, which raises
  // theoretical black by less than 0.25 of a 12-bit limited-range code.
  int minIdx = useV1 ? 127 : 31;
  while (19800ULL * aml_sdr_vsvdb_min_q18(useV1, minIdx) > maxQ18)
    --minIdx;

  return {useV1, maxIdx, minIdx, maxQ18};
}

double aml_nits_to_pq12(double nits)
{
  if (nits <= 0.0)
    return 0.0;
  constexpr double m1 = 2610.0 / 16384.0;
  constexpr double m2 = 2523.0 / 4096.0 * 128.0;
  constexpr double c1 = 3424.0 / 4096.0;
  constexpr double c2 = 2413.0 / 4096.0 * 32.0;
  constexpr double c3 = 2392.0 / 4096.0 * 32.0;
  const double y = std::clamp(nits / 10000.0, 0.0, 1.0);
  const double ym1 = std::pow(y, m1);
  const double v = std::pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
  return std::clamp(v * 4095.0, 0.0, 4095.0);
}

// The short V1 and V2 blocks use the same 1/256 chromaticity grid.
std::array<int, 6> aml_quantize_vsvdb_primaries(const std::array<double, 6>& prim)
{
  constexpr std::array<int, 6> lower{160, 64, 0, 128, 32, 8};
  constexpr std::array<int, 6> upper{191, 95, 127, 255, 39, 15};
  std::array<int, 6> codes{};
  for (size_t i = 0; i < codes.size(); i += 2)
  {
    // Preserve the historical preset codes used by the HDMI driver to
    // recognize BT.709, P3 and BT.2020.
    codes[i] = std::clamp(static_cast<int>(prim[i] * 256), lower[i], upper[i]);
    codes[i + 1] = std::clamp(static_cast<int>(prim[i + 1] * 256), lower[i + 1], upper[i + 1]);
    if (codes[i] + codes[i + 1] > 256)
    {
      // Project onto x+y=1 while staying in the compact block's rectangle.
      codes[i] = std::clamp<int>(std::lround((1.0 + prim[i] - prim[i + 1]) * 128),
                                 std::max(lower[i], 256 - upper[i + 1]),
                                 std::min(upper[i], 256 - lower[i + 1]));
      codes[i + 1] = 256 - codes[i];
    }
    codes[i] -= lower[i];
    codes[i + 1] -= lower[i + 1];
  }
  return codes;
}

std::string aml_encode_vsvdb_v1_from_codes(int maxIdx,
                                          int minIdx,
                                          const std::array<double, 6>& prim)
{
  const auto [rx, ry, gx, gy, bx, by] = aml_quantize_vsvdb_primaries(prim);

  unsigned char byte[7];
  byte[0] = (1 << 5) | (1 << 2) | (1 << 1) | (1 << 0);
  byte[1] = static_cast<unsigned char>((maxIdx << 1) | 0);
  byte[2] = static_cast<unsigned char>((minIdx << 1) | 1);
  byte[3] = static_cast<unsigned char>((bx << 5) | ((by << 2) & 0x1C) | 1);
  byte[4] = static_cast<unsigned char>((gx << 1) | (ry & 0x01));
  byte[5] = static_cast<unsigned char>((gy << 1) | ((ry >> 1) & 0x01));
  byte[6] = static_cast<unsigned char>((rx << 3) | ((ry >> 2) & 0x07));

  std::stringstream ss;
  for (size_t i = 0; i < 7; i++)
    ss << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
       << static_cast<int>(byte[i]);
  return ss.str();
}

std::string aml_encode_vsvdb_v1_from_params(int maxLumNits,
                                            double minLumNits,
                                            const std::array<double, 6>& prim)
{
  const int maxIdx = find_closest_lut_index(std::clamp(maxLumNits, 100, 6450),
                                            max_direct_to_nits_lut, 128);
  const int minIdx = std::clamp(
      static_cast<int>(std::lround(127.0 * std::sqrt(std::max(0.0, minLumNits)))), 0, 127);
  return aml_encode_vsvdb_v1_from_codes(maxIdx, minIdx, prim);
}

std::string aml_encode_vsvdb_v2_from_codes(DV_TYPE dv_type,
                                          int maxIdx,
                                          int minIdx,
                                          const std::array<double, 6>& prim)
{
  const auto [rx, ry, gx, gy, bx, by] = aml_quantize_vsvdb_primaries(prim);

  const int dvTypeBits = (dv_type == DV_TYPE_DISPLAY_LED) ? 2 : 1;
  const int dv12b444Bits = (dv_type == DV_TYPE_DISPLAY_LED) ? 0 : 1;

  unsigned char byte[7];
  byte[0] = (2 << 5) | (2 << 2) | (0 << 1) | (1 << 0);
  byte[1] = static_cast<unsigned char>((minIdx << 3) | (0 << 2) | 3);
  byte[2] = static_cast<unsigned char>((maxIdx << 3) | (0 << 2) | dvTypeBits);
  byte[3] = static_cast<unsigned char>(((gx & 0x7F) << 1) | dv12b444Bits);
  byte[4] = static_cast<unsigned char>(((gy & 0x7F) << 1) | 0);
  byte[5] = static_cast<unsigned char>(((rx & 0x1F) << 3) | (bx & 0x07));
  byte[6] = static_cast<unsigned char>(((ry & 0x1F) << 3) | (by & 0x07));

  std::stringstream ss;
  for (size_t i = 0; i < 7; i++)
    ss << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
       << static_cast<int>(byte[i]);
  return ss.str();
}

std::string aml_encode_vsvdb_v2_from_params(DV_TYPE dv_type,
                                            int maxLumNits,
                                            double minLumNits,
                                            const std::array<double, 6>& prim)
{
  const int maxIdx = find_closest_lut_index(std::clamp(maxLumNits, 94, 10000),
                                            max_direct_to_nits_lut_2_adj, 32);
  const int minIdx = std::clamp(
      static_cast<int>(std::lround(aml_nits_to_pq12(std::max(0.0, minLumNits)) / 20.0)), 0, 31);
  return aml_encode_vsvdb_v2_from_codes(dv_type, maxIdx, minIdx, prim);
}
} // namespace

bool aml_parse_custom_primaries(const std::string& str, std::array<double, 6>& outPrim)
{
  double p[6] = {0};
  if (std::sscanf(str.c_str(), "%lf,%lf,%lf,%lf,%lf,%lf",
                  &p[0], &p[1], &p[2], &p[3], &p[4], &p[5]) != 6)
    return false;
  for (int i = 0; i < 6; i++)
  {
    if (!std::isfinite(p[i]) || p[i] <= 0.0 || p[i] >= 1.0)
      return false;
  }
  for (int i = 0; i < 6; i++)
    outPrim[i] = p[i];
  return true;
}

std::string aml_format_custom_primaries(const std::array<double, 6>& prim)
{
  char buf[96];
  std::snprintf(buf, sizeof(buf), "%.4f,%.4f,%.4f,%.4f,%.4f,%.4f",
                prim[0], prim[1], prim[2], prim[3], prim[4], prim[5]);
  return std::string(buf);
}

void aml_resolve_whitepoint_xy(int preset, double customX, double customY, double& outX, double& outY)
{
  switch (preset)
  {
    case AML_WP_WOLED_AWP:
      outX = 0.3070; outY = 0.3220;
      break;
    case AML_WP_QDOLED_AWP:
      outX = 0.3110; outY = 0.3240;
      break;
    case AML_WP_JUDD_VOSS:
      outX = 0.3070; outY = 0.3180;
      break;
    case AML_WP_CUSTOM:
      outX = std::clamp(customX, 0.2000, 0.4500);
      outY = std::clamp(customY, 0.2000, 0.4500);
      break;
    case AML_WP_D65:
    default:
      outX = 0.3127; outY = 0.3290;
      break;
  }
}

bool aml_resolve_gamut_primaries(int gamut,
                                 const std::array<double, 6>& customPrim,
                                 const AmlDisplayEdidInfo& edid,
                                 AmlDisplayProfileMode mode,
                                 std::array<double, 6>& outPrim)
{
  switch (gamut)
  {
    case AML_GAMUT_P3:
      outPrim = {0.6800, 0.3200, 0.2650, 0.6900, 0.1500, 0.0600};
      return true;
    case AML_GAMUT_BT2020:
      outPrim = {0.7080, 0.2920, 0.1700, 0.7970, 0.1310, 0.0460};
      return true;
    case AML_GAMUT_BT709:
      outPrim = {0.6400, 0.3300, 0.3000, 0.6000, 0.1500, 0.0600};
      return true;
    case AML_GAMUT_EPSON_LS12000:
      outPrim = {0.6670, 0.3310, 0.3140, 0.6720, 0.1480, 0.0420};
      return true;
    case AML_GAMUT_ADOBERGB:
      outPrim = {0.6400, 0.3300, 0.2100, 0.7100, 0.1500, 0.0600};
      return true;
    case AML_GAMUT_CUSTOM:
      outPrim = customPrim;
      return true;
    case AML_GAMUT_DISPLAY:
    default:
      if (mode == AmlDisplayProfileMode::DV && edid.hasDvPrimaries)
      {
        outPrim = edid.dvPrimaries;
        return true;
      }
      if (edid.hasBaseEdid)
      {
        outPrim = edid.basePrimaries;
        return true;
      }
      if (mode != AmlDisplayProfileMode::SDR && edid.hasDvPrimaries)
      {
        outPrim = edid.dvPrimaries;
        return true;
      }
      outPrim = (mode == AmlDisplayProfileMode::SDR)
                    ? std::array<double, 6>{0.6400, 0.3300, 0.3000, 0.6000, 0.1500, 0.0600}
                    : std::array<double, 6>{0.7080, 0.2920, 0.1700, 0.7970, 0.1310, 0.0460};
      return false;
  }
}

bool aml_validate_cie_primaries_and_wp(const std::array<double, 6>& prim, double wx, double wy)
{
  std::array<double, 6> p{};
  for (int i = 0; i < 3; i++)
  {
    const double rawX = prim[2 * i];
    const double rawY = prim[2 * i + 1];
    if (!std::isfinite(rawX) || !std::isfinite(rawY))
      return false;
    const long rx4 = std::lround(rawX * 10000.0);
    const long ry4 = std::lround(rawY * 10000.0);
    if (rx4 <= 0 || ry4 <= 0 || rx4 >= 10000 || ry4 >= 10000 || rx4 + ry4 > 10000)
      return false;
    p[2 * i] = static_cast<double>(rx4) / 10000.0;
    p[2 * i + 1] = static_cast<double>(ry4) / 10000.0;
  }
  if (!std::isfinite(wx) || !std::isfinite(wy))
    return false;
  const double wx4 = static_cast<double>(std::lround(wx * 10000.0)) / 10000.0;
  const double wy4 = static_cast<double>(std::lround(wy * 10000.0)) / 10000.0;
  if (wx4 < 0.20 || wx4 > 0.45 || wy4 < 0.20 || wy4 > 0.45)
    return false;
  const auto area = [](double ax, double ay, double bx, double by, double cx, double cy) {
    return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
  };
  const auto [rx, ry, gx, gy, bx, by] = p;
  const double det = area(rx, ry, gx, gy, bx, by);
  const auto contains = [&](double x, double y) {
    return det * area(rx, ry, gx, gy, x, y) > 0 &&
           det * area(gx, gy, bx, by, x, y) > 0 &&
           det * area(bx, by, rx, ry, x, y) > 0;
  };
  // Validate on persisted 1e-4 precision so accepted values always reload cleanly.
  return std::fabs(det) >= 0.02 && contains(0.3127, 0.3290) && contains(wx4, wy4);
}

bool aml_validate_vsvdb_primaries(const std::array<double, 6>& prim)
{
  constexpr std::array<int, 6> lower{160, 64, 0, 128, 32, 8};
  constexpr std::array<int, 6> upper{191, 95, 127, 255, 39, 15};
  std::array<int, 6> codes{};
  for (size_t i = 0; i < 6; i++)
  {
    if (!std::isfinite(prim[i]))
      return false;
    const double p4 = static_cast<double>(std::lround(prim[i] * 10000.0)) / 10000.0;
    const double scaled = p4 * 256.0;
    const int q = static_cast<int>(scaled);
    if (scaled < static_cast<double>(lower[i]) || scaled >= static_cast<double>(upper[i] + 1) ||
        q < lower[i] || q > upper[i])
      return false;
    codes[i] = q;
  }
  for (size_t i = 0; i < 6; i += 2)
  {
    if (codes[i] + codes[i + 1] > 256)
      return false;
  }
  return true;
}

AmlDisplayProfileConfig aml_default_display_profile(AmlDisplayProfileMode mode)
{
  AmlDisplayProfileConfig cfg;
  cfg.overrideEnabled = false;
  cfg.hdmiFormat = AML_HDMI_FMT_AUTO;
  cfg.wpPreset = AML_WP_D65;
  cfg.wpX = 0.3127;
  cfg.wpY = 0.3290;
  cfg.sdrOsdNits = 100;
  switch (mode)
  {
    case AmlDisplayProfileMode::DV:
      cfg.gamut = AML_GAMUT_BT2020;
      cfg.customPrimaries = {0.6800, 0.3200, 0.2650, 0.6900, 0.1500, 0.0600};
      cfg.maxLumNits = 1000;
      cfg.minLumNits = 0.0;
      break;
    case AmlDisplayProfileMode::HDR:
      cfg.gamut = AML_GAMUT_BT2020;
      cfg.customPrimaries = {0.7080, 0.2920, 0.1700, 0.7970, 0.1310, 0.0460};
      cfg.maxLumNits = 1000;
      cfg.minLumNits = 0.0;
      break;
    case AmlDisplayProfileMode::SDR:
      cfg.gamut = AML_GAMUT_BT709;
      cfg.customPrimaries = {0.6400, 0.3300, 0.3000, 0.6000, 0.1500, 0.0600};
      cfg.maxLumNits = 100;
      cfg.minLumNits = 0.0050;
      break;
  }
  return cfg;
}

AmlDisplayProfileConfig aml_effective_display_profile(AmlDisplayProfileMode mode,
                                                       const AmlDisplayProfileConfig& saved,
                                                       const AmlDisplayEdidInfo& edid)
{
  if (saved.overrideEnabled)
    return saved;
  auto profile = aml_default_display_profile(mode);
  // HDMI wire output format (subsampling / bit depth) is independent of EDID color/luminance override.
  profile.hdmiFormat = saved.hdmiFormat;
  // Auto mode always keeps the industry-standard D65 wire white point (base EDID
  // chromaticity bytes are 8/10-bit quantized and often report uncalibrated native
  // backlight white). Auto SDR also stays strictly BT.709 to match HDMI BT.709
  // signaling and avoid double gamut compression on wide-gamut TVs.
  if (mode != AmlDisplayProfileMode::SDR)
  {
    if (edid.hasBaseEdid || edid.hasDvPrimaries)
      profile.gamut = AML_GAMUT_DISPLAY;
    if (edid.hasHdrStaticLum)
      profile.maxLumNits = edid.hdrMaxNits;
    if (edid.hasHdrMin)
      profile.minLumNits = edid.hdrMinNits;
    if (edid.dvMaxNits > 0 && (mode == AmlDisplayProfileMode::DV || !edid.hasHdrStaticLum))
      profile.maxLumNits = edid.dvMaxNits;
    if (edid.hasDvMin && (mode == AmlDisplayProfileMode::DV || !edid.hasHdrMin))
      profile.minLumNits = edid.dvMinNits;
  }
  return profile;
}

AmlDisplayProfileMode aml_display_profile_mode(unsigned int outputMode, DV_TYPE type)
{
  if (outputMode == DOLBY_VISION_OUTPUT_MODE_SDR10)
    return AmlDisplayProfileMode::SDR;
  if (outputMode == DOLBY_VISION_OUTPUT_MODE_HDR10 ||
      type == DV_TYPE_PLAYER_LED_HDR || type == DV_TYPE_PLAYER_LED_HDR2)
    return AmlDisplayProfileMode::HDR;
  return AmlDisplayProfileMode::DV;
}

static std::mutex s_displayProfileCommitMutex;
static std::mutex s_committedProfilesMutex;
static std::array<AmlDisplayProfileConfig, 3> s_committedProfiles;
static std::array<bool, 3> s_committedProfilesReady{false, false, false};
static std::atomic<uint64_t> s_desktopConfigVersion{0};

static size_t display_profile_index(AmlDisplayProfileMode mode)
{
  if (mode == AmlDisplayProfileMode::HDR)
    return 1;
  if (mode == AmlDisplayProfileMode::SDR)
    return 2;
  return 0;
}

static AmlDisplayProfileConfig aml_read_display_profile_from_settings(const CSettings* s,
                                                                      AmlDisplayProfileMode mode)
{
  AmlDisplayProfileConfig cfg = aml_default_display_profile(mode);
  if (!s)
    return cfg;

  if (mode == AmlDisplayProfileMode::DV)
  {
    cfg.overrideEnabled = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT);
    cfg.hdmiFormat = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_HDMI_FORMAT), 0, 1);
    cfg.gamut = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS), 0, 6);
    aml_parse_custom_primaries(s->GetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_CUSTOM_PRIMARIES), cfg.customPrimaries);
    cfg.maxLumNits = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM), 96, 10000);
    cfg.minLumNits = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_MIN_LUM), 0.0, 1.0);
    cfg.wpPreset = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_PRESET), 0, 4);
    cfg.wpX = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_X), 0.20, 0.45);
    cfg.wpY = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_Y), 0.20, 0.45);
  }
  else if (mode == AmlDisplayProfileMode::HDR)
  {
    cfg.overrideEnabled = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_OVERRIDE);
    cfg.hdmiFormat = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_HDMI_FORMAT), 0, 4);
    cfg.gamut = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CS), 0, 6);
    aml_parse_custom_primaries(s->GetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CUSTOM_PRIMARIES), cfg.customPrimaries);
    cfg.maxLumNits = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MAX_LUM), 96, 10000);
    cfg.minLumNits = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MIN_LUM), 0.0, 1.0);
    cfg.wpPreset = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_PRESET), 0, 4);
    cfg.wpX = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_X), 0.20, 0.45);
    cfg.wpY = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_Y), 0.20, 0.45);
  }
  else
  {
    cfg.overrideEnabled = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OVERRIDE);
    cfg.hdmiFormat = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_HDMI_FORMAT), 0, 5);
    cfg.gamut = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CS), 0, 6);
    aml_parse_custom_primaries(s->GetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CUSTOM_PRIMARIES), cfg.customPrimaries);
    cfg.maxLumNits = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MAX_LUM),
                               AML_DISPLAY_PEAK_MIN_NITS, AML_SDR_DISPLAY_PEAK_MAX_NITS);
    cfg.minLumNits = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MIN_LUM), 0.0, 0.5);
    cfg.wpPreset = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_PRESET), 0, 4);
    cfg.wpX = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_X), 0.20, 0.45);
    cfg.wpY = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_Y), 0.20, 0.45);
    cfg.sdrOsdNits = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OSD_NITS),
                               20, aml_sdr_osd_limit_nits(cfg.maxLumNits));
  }
  return cfg;
}

void aml_refresh_committed_display_profiles_from_settings(const CSettings* s)
{
  const std::shared_ptr<CSettings> owned = s ? nullptr : settings();
  const CSettings* src = s ? s : owned.get();
  if (!src)
    return;
  const AmlDisplayProfileConfig dv = aml_read_display_profile_from_settings(src, AmlDisplayProfileMode::DV);
  const AmlDisplayProfileConfig hdr = aml_read_display_profile_from_settings(src, AmlDisplayProfileMode::HDR);
  const AmlDisplayProfileConfig sdr = aml_read_display_profile_from_settings(src, AmlDisplayProfileMode::SDR);
  std::lock_guard<std::mutex> lk(s_committedProfilesMutex);
  s_committedProfiles[0] = dv;
  s_committedProfiles[1] = hdr;
  s_committedProfiles[2] = sdr;
  s_committedProfilesReady = {true, true, true};
}

AmlDisplayProfileConfig aml_load_display_profile(AmlDisplayProfileMode mode)
{
  // Always returns the last committed profile atomically — never mixes desktop preview.
  const size_t idx = display_profile_index(mode);
  {
    std::lock_guard<std::mutex> lk(s_committedProfilesMutex);
    if (s_committedProfilesReady[idx])
      return s_committedProfiles[idx];
  }
  const auto s = settings();
  return aml_read_display_profile_from_settings(s.get(), mode);
}

AmlDisplayProfileConfig aml_load_desktop_effective_display_profile(AmlDisplayProfileMode mode)
{
  AmlDisplayProfileConfig cfg = aml_load_display_profile(mode);
  if (!aml_dv_playback_active())
  {
    if (const auto preview = aml_dv_get_desktop_preview())
    {
      if (mode == AmlDisplayProfileMode::HDR && preview->hdrHdmiFormat.has_value())
        cfg.hdmiFormat = std::clamp(*preview->hdrHdmiFormat, 0, 4);
      else if (mode == AmlDisplayProfileMode::DV && preview->dvHdmiFormat.has_value())
        cfg.hdmiFormat = std::clamp(*preview->dvHdmiFormat, 0, 1);
    }
  }
  return cfg;
}

AmlDisplayProfileConfig aml_current_display_profile(AmlDisplayProfileMode mode, DV_TYPE type,
                                                    std::array<double, 6>* prim)
{
  const auto saved = mode == AmlDisplayProfileMode::DV && type == DV_TYPE_DISPLAY_LED
                         ? aml_default_display_profile(mode)
                         : aml_load_display_profile(mode);
  AmlDisplayEdidInfo edid;
  if (!saved.overrideEnabled || (saved.gamut == AML_GAMUT_DISPLAY && prim))
    aml_read_display_edid_info(edid);
  const auto profile = aml_effective_display_profile(mode, saved, edid);
  if (prim)
    aml_resolve_gamut_primaries(profile.gamut, profile.customPrimaries, edid, mode, *prim);
  return profile;
}

AmlDisplayProfileConfig aml_current_desktop_display_profile(AmlDisplayProfileMode mode, DV_TYPE type,
                                                            std::array<double, 6>* prim)
{
  const auto saved = mode == AmlDisplayProfileMode::DV && type == DV_TYPE_DISPLAY_LED
                         ? aml_default_display_profile(mode)
                         : aml_load_desktop_effective_display_profile(mode);
  AmlDisplayEdidInfo edid;
  if (!saved.overrideEnabled || (saved.gamut == AML_GAMUT_DISPLAY && prim))
    aml_read_display_edid_info(edid);
  const auto profile = aml_effective_display_profile(mode, saved, edid);
  if (prim)
    aml_resolve_gamut_primaries(profile.gamut, profile.customPrimaries, edid, mode, *prim);
  return profile;
}

static void aml_write_display_profile_settings(const std::shared_ptr<CSettings>& s,
                                               AmlDisplayProfileMode mode,
                                               const AmlDisplayProfileConfig& cfg)
{
  struct SettingsTxGuard
  {
    CSettingsManager* mgr;
    explicit SettingsTxGuard(CSettings* st) : mgr(st ? st->GetSettingsManager() : nullptr)
    {
      if (mgr)
        mgr->BeginTransaction();
    }
    ~SettingsTxGuard()
    {
      if (mgr)
        mgr->EndTransaction();
    }
  } txGuard(s.get());

  if (mode == AmlDisplayProfileMode::DV)
  {
    s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT, cfg.overrideEnabled);
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_HDMI_FORMAT, std::clamp(cfg.hdmiFormat, 0, 1));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS, std::clamp(cfg.gamut, 0, 6));
    s->SetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_CUSTOM_PRIMARIES, aml_format_custom_primaries(cfg.customPrimaries));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, std::clamp(cfg.maxLumNits, 96, 10000));
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_MIN_LUM, std::clamp(cfg.minLumNits, 0.0, 1.0));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_PRESET, std::clamp(cfg.wpPreset, 0, 4));
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_X, std::clamp(cfg.wpX, 0.20, 0.45));
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_Y, std::clamp(cfg.wpY, 0.20, 0.45));
  }
  else if (mode == AmlDisplayProfileMode::HDR)
  {
    s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_OVERRIDE, cfg.overrideEnabled);
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_HDMI_FORMAT, std::clamp(cfg.hdmiFormat, 0, 4));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CS, std::clamp(cfg.gamut, 0, 6));
    s->SetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CUSTOM_PRIMARIES, aml_format_custom_primaries(cfg.customPrimaries));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MAX_LUM, std::clamp(cfg.maxLumNits, 96, 10000));
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MIN_LUM, std::clamp(cfg.minLumNits, 0.0, 1.0));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_PRESET, std::clamp(cfg.wpPreset, 0, 4));
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_X, std::clamp(cfg.wpX, 0.20, 0.45));
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_Y, std::clamp(cfg.wpY, 0.20, 0.45));
  }
  else
  {
    s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OVERRIDE, cfg.overrideEnabled);
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_HDMI_FORMAT, std::clamp(cfg.hdmiFormat, 0, 5));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CS, std::clamp(cfg.gamut, 0, 6));
    s->SetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CUSTOM_PRIMARIES, aml_format_custom_primaries(cfg.customPrimaries));
    const int maxNits = std::clamp(cfg.maxLumNits, AML_DISPLAY_PEAK_MIN_NITS, AML_SDR_DISPLAY_PEAK_MAX_NITS);
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MAX_LUM, maxNits);
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MIN_LUM, std::clamp(cfg.minLumNits, 0.0, 0.5));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_PRESET, std::clamp(cfg.wpPreset, 0, 4));
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_X, std::clamp(cfg.wpX, 0.20, 0.45));
    s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_Y, std::clamp(cfg.wpY, 0.20, 0.45));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OSD_NITS,
              std::clamp(cfg.sdrOsdNits, 20, aml_sdr_osd_limit_nits(maxNits)));
  }
}

static std::atomic<bool> s_asyncSaveQueued{false};

static void RunAsyncSettingsSave(void*)
{
  s_asyncSaveQueued.store(false, std::memory_order_release);
  if (const auto s = settings())
    s->Save();
}

static void QueueAsyncSettingsSave()
{
  if (!s_asyncSaveQueued.exchange(true, std::memory_order_acq_rel))
  {
    static MESSAGING::ThreadMessageCallback cb{RunAsyncSettingsSave, nullptr};
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &cb);
  }
}

static bool aml_apply_display_profile_in_memory_locked(AmlDisplayProfileMode mode,
                                                       const AmlDisplayProfileConfig& cfg,
                                                       AmlDisplayProfileConfig* outPrev,
                                                       uint64_t* outCommitVer)
{
  const auto s = settings();
  if (!s)
    return false;

  if (outPrev)
    *outPrev = aml_read_display_profile_from_settings(s.get(), mode);
  aml_write_display_profile_settings(s, mode, cfg);
  const AmlDisplayProfileConfig committed = aml_read_display_profile_from_settings(s.get(), mode);
  {
    std::lock_guard<std::mutex> lk(s_committedProfilesMutex);
    const size_t idx = display_profile_index(mode);
    s_committedProfiles[idx] = committed;
    s_committedProfilesReady[idx] = true;
  }
  const uint64_t ver = s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (outCommitVer)
    *outCommitVer = ver;
  aml_dv_queue_profile_refresh(mode);
  aml_dv_notify_display_caps_changed();
  return true;
}

static void aml_rollback_display_profile_if_version(AmlDisplayProfileMode mode,
                                                    const AmlDisplayProfileConfig& prev,
                                                    uint64_t expectedVer)
{
  std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
  std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
  if (s_desktopConfigVersion.load(std::memory_order_acquire) != expectedVer)
    return;
  const auto s = settings();
  if (!s)
    return;
  aml_write_display_profile_settings(s, mode, prev);
  const AmlDisplayProfileConfig restored = aml_read_display_profile_from_settings(s.get(), mode);
  {
    std::lock_guard<std::mutex> lk(s_committedProfilesMutex);
    const size_t idx = display_profile_index(mode);
    s_committedProfiles[idx] = restored;
    s_committedProfilesReady[idx] = true;
  }
  s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel);
  aml_dv_queue_profile_refresh(mode);
  aml_dv_notify_display_caps_changed();
}

std::recursive_mutex& aml_settings_commit_mutex()
{
  static std::recursive_mutex s_amlCommitMutex;
  return s_amlCommitMutex;
}

std::atomic<uint64_t>& aml_projector_settings_version()
{
  static std::atomic<uint64_t> s_projSettingsVer{0};
  return s_projSettingsVer;
}

static std::map<std::string, uint64_t>& aml_setting_field_versions_map()
{
  static std::map<std::string, uint64_t> s_fieldVersions;
  return s_fieldVersions;
}

uint64_t aml_setting_field_version(const std::string& id)
{
  std::lock_guard<std::recursive_mutex> lk(aml_settings_commit_mutex());
  const auto& m = aml_setting_field_versions_map();
  const auto it = m.find(id);
  return (it != m.end()) ? it->second : 0;
}

uint64_t aml_bump_setting_field_version(const std::string& id)
{
  std::lock_guard<std::recursive_mutex> lk(aml_settings_commit_mutex());
  return ++aml_setting_field_versions_map()[id];
}

bool aml_save_display_profile(AmlDisplayProfileMode mode, const AmlDisplayProfileConfig& cfg)
{
  const auto s = settings();
  if (!s)
    return false;
  AmlDisplayProfileConfig prev;
  uint64_t commitVer = 0;
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
    if (!aml_apply_display_profile_in_memory_locked(mode, cfg, &prev, &commitVer))
      return false;
  }
  // Persist outside Amlogic locks so Save() never creates a lock cycle with WebServer stop / HTTP RPC.
  if (!s->Save())
  {
    aml_rollback_display_profile_if_version(mode, prev, commitVer);
    return false;
  }
  return true;
}

static void QueueVsvdbSettingsSync();
static void QueueDesktopModeReconcile(bool forceReapply = false, bool playbackStopped = false);
static std::atomic<bool> s_desktopConfirmActive{false};

bool aml_commit_display_profile_dialog(
    AmlDisplayProfileMode mode,
    const AmlDisplayProfileConfig& initialProfile,
    const AmlDisplayProfileConfig& draft,
    bool wasReset,
    std::optional<AmlPendingDesktopHdmiFormatPreview>* outPendingHdmiFormat,
    int* errStringId)
{
  if (outPendingHdmiFormat)
    *outPendingHdmiFormat = std::nullopt;

  auto dblChanged = [](double a, double b) { return std::abs(a - b) > 1e-9; };

  const auto s = settings();
  if (!s)
    return false;

  AmlDisplayProfileConfig prev;
  uint64_t commitVer = 0;
  std::optional<AmlPendingDesktopHdmiFormatPreview> pendingPreview;
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);

    const AmlDisplayProfileConfig latest = aml_read_display_profile_from_settings(s.get(), mode);
    AmlDisplayProfileConfig merged = wasReset ? draft : latest;
    if (!wasReset)
    {
      if (draft.overrideEnabled != initialProfile.overrideEnabled)
        merged.overrideEnabled = draft.overrideEnabled;
      if (draft.hdmiFormat != initialProfile.hdmiFormat)
        merged.hdmiFormat = draft.hdmiFormat;
      if (draft.gamut != initialProfile.gamut)
        merged.gamut = draft.gamut;
      for (size_t i = 0; i < 6; ++i)
      {
        if (dblChanged(draft.customPrimaries[i], initialProfile.customPrimaries[i]))
          merged.customPrimaries[i] = draft.customPrimaries[i];
      }
      if (draft.maxLumNits != initialProfile.maxLumNits)
        merged.maxLumNits = draft.maxLumNits;
      if (dblChanged(draft.minLumNits, initialProfile.minLumNits))
        merged.minLumNits = draft.minLumNits;
      if (draft.wpPreset != initialProfile.wpPreset)
        merged.wpPreset = draft.wpPreset;
      if (dblChanged(draft.wpX, initialProfile.wpX))
        merged.wpX = draft.wpX;
      if (dblChanged(draft.wpY, initialProfile.wpY))
        merged.wpY = draft.wpY;
      if (draft.sdrOsdNits != initialProfile.sdrOsdNits)
        merged.sdrOsdNits = draft.sdrOsdNits;
    }
    if (mode == AmlDisplayProfileMode::SDR)
      merged.sdrOsdNits = std::clamp(merged.sdrOsdNits, 20, aml_sdr_osd_limit_nits(merged.maxLumNits));

    if (!aml_validate_display_profile(mode, merged, errStringId))
      return false;

    // Evaluate whether desktop currently drives this profile AT COMMIT TIME (using committed state).
    const bool desktopDrivingMode =
        !aml_dv_playback_active() && !s_desktopConfirmActive.load(std::memory_order_acquire) &&
        ((mode == AmlDisplayProfileMode::HDR &&
          aml_dv_gui_output_mode() == DOLBY_VISION_OUTPUT_MODE_HDR10) ||
         (mode == AmlDisplayProfileMode::DV &&
          aml_dv_gui_output_mode() == DOLBY_VISION_OUTPUT_MODE_IPT &&
          aml_dv_type() == DV_TYPE_PLAYER_LED_LLDV));

    std::optional<int> deferredHdmiFmt;
    if (desktopDrivingMode && merged.hdmiFormat != latest.hdmiFormat)
    {
      deferredHdmiFmt = merged.hdmiFormat;
      merged.hdmiFormat = latest.hdmiFormat;
    }

    if (!aml_apply_display_profile_in_memory_locked(mode, merged, &prev, &commitVer))
      return false;

    if (outPendingHdmiFormat && deferredHdmiFmt.has_value())
    {
      // Freeze candidate, previous baseline, and post-commit configVersion atomically under commitLock.
      AmlPendingDesktopHdmiFormatPreview pending;
      pending.candidateFormat = *deferredHdmiFmt;
      pending.previousFormat = latest.hdmiFormat;
      pending.configVersion = commitVer;
      pendingPreview = pending;
    }
  }

  // Persist outside Amlogic locks so Save() never creates a lock cycle with WebServer stop / HTTP RPC.
  if (!s->Save())
  {
    aml_rollback_display_profile_if_version(mode, prev, commitVer);
    return false;
  }

  if (outPendingHdmiFormat)
    *outPendingHdmiFormat = pendingPreview;
  return true;
}

static std::optional<AmlDisplayProfileMode> display_profile_mode_for_setting(const std::string& id)
{
  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_HDMI_FORMAT ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_CUSTOM_PRIMARIES ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_MIN_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_PRESET ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_X ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_Y)
    return AmlDisplayProfileMode::DV;

  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_OVERRIDE ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_HDMI_FORMAT ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CS ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CUSTOM_PRIMARIES ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MAX_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MIN_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_PRESET ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_X ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_Y)
    return AmlDisplayProfileMode::HDR;

  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OVERRIDE ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_HDMI_FORMAT ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CS ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CUSTOM_PRIMARIES ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MAX_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MIN_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_PRESET ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_X ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_Y ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OSD_NITS)
    return AmlDisplayProfileMode::SDR;

  return std::nullopt;
}

bool aml_is_display_profile_setting(const std::string& settingId)
{
  return display_profile_mode_for_setting(settingId).has_value();
}

bool aml_is_projector_setting(const std::string& id)
{
  return id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS;
}

bool aml_is_vs10_setting(const std::string& id)
{
  return id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8 ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10 ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10 ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1 ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV;
}

bool aml_is_dynamic_hdr_priority_setting(const std::string& id)
{
  return id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_1 ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_2;
}

bool aml_set_dynamic_hdr_priority(const std::string& id, int value)
{
  constexpr auto firstId = CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_1;
  constexpr auto secondId = CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_2;
  if (!aml_is_dynamic_hdr_priority_setting(id) || value < 1 || value > 3)
    return false;

  const char* otherId = id == firstId ? secondId : firstId;
  const auto s = settings();
  std::lock_guard<std::recursive_mutex> lock(aml_settings_commit_mutex());
  const auto priority = std::static_pointer_cast<CSettingInt>(s->GetSetting(id));
  const auto other = std::static_pointer_cast<CSettingInt>(s->GetSetting(otherId));
  if (!priority || !other)
    return false;

  const int previous = priority->GetValue();
  if (previous == value)
    return true;

  auto* manager = s->GetSettingsManager();
  manager->BeginTransaction();
  bool changed = priority->SetValue(value);
  if (changed && value == other->GetValue())
  {
    changed = other->SetValue(previous);
    if (changed)
      aml_bump_setting_field_version(otherId);
    else
      priority->SetValue(previous);
  }
  if (changed)
    aml_bump_setting_field_version(id);
  manager->EndTransaction();
  return changed;
}

bool aml_is_serialized_setting(const std::string& id)
{
  return aml_is_display_profile_setting(id) ||
         aml_is_projector_setting(id) ||
         aml_is_vs10_setting(id) ||
         aml_is_dynamic_hdr_priority_setting(id) ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR ||
         id == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE;
}

bool aml_rpc_apply_display_profile_setting(const std::string& id,
                                           const CVariant* newValue)
{
  // Serialized via aml_settings_commit_mutex + s_displayProfileCommitMutex directly on caller
  // thread: never blocks on the app thread (avoids WebServer/TCPServer synchronous stop deadlock).
  const auto modeOpt = display_profile_mode_for_setting(id);
  if (!modeOpt)
    return false;
  const AmlDisplayProfileMode mode = *modeOpt;

  bool isHdmiFmtSetting = false;
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
    const auto s = settings();
    if (!s)
      return false;

    const AmlDisplayProfileConfig previous = aml_read_display_profile_from_settings(s.get(), mode);
    AmlDisplayProfileConfig cfg = previous;
    const AmlDisplayProfileConfig def = aml_default_display_profile(mode);

    auto readInt = [&](int minV, int maxV, int& dst, int defV) -> bool
    {
      if (!newValue)
      {
        dst = defV;
        return true;
      }
      if (!newValue->isInteger() && !newValue->isUnsignedInteger())
        return false;
      if (newValue->isUnsignedInteger() &&
          newValue->asUnsignedInteger() > static_cast<uint64_t>(maxV))
        return false;
      const int64_t v = newValue->asInteger();
      if (v < minV || v > maxV)
        return false;
      dst = static_cast<int>(v);
      return true;
    };
    auto readNum = [&](double minV, double maxV, double& dst, double defV) -> bool
    {
      if (!newValue)
      {
        dst = defV;
        return true;
      }
      if (!newValue->isDouble() && !newValue->isInteger() && !newValue->isUnsignedInteger())
        return false;
      const double v = newValue->asDouble();
      if (!std::isfinite(v) || v < minV || v > maxV)
        return false;
      dst = v;
      return true;
    };
    auto readBool = [&](bool& dst, bool defV) -> bool
    {
      if (!newValue)
      {
        dst = defV;
        return true;
      }
      if (!newValue->isBoolean())
        return false;
      dst = newValue->asBoolean();
      return true;
    };
    auto readPrim = [&]() -> bool
    {
      if (!newValue)
      {
        cfg.customPrimaries = def.customPrimaries;
        return true;
      }
      if (!newValue->isString())
        return false;
      std::array<double, 6> parsed;
      if (!aml_parse_custom_primaries(newValue->asString(), parsed))
        return false;
      cfg.customPrimaries = parsed;
      return true;
    };

    const int maxFmt = (mode == AmlDisplayProfileMode::DV)
                           ? static_cast<int>(AML_HDMI_FMT_444_12BIT)
                           : (mode == AmlDisplayProfileMode::HDR
                                  ? static_cast<int>(AML_HDMI_FMT_422_10BIT)
                                  : static_cast<int>(AML_HDMI_FMT_444_8BIT));
    const int maxLumUpper = (mode == AmlDisplayProfileMode::SDR) ? AML_SDR_DISPLAY_PEAK_MAX_NITS : 10000;
    const double minLumUpper = (mode == AmlDisplayProfileMode::SDR) ? 0.50 : 1.00;

    bool parsedOk = false;
    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_OVERRIDE ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OVERRIDE)
      parsedOk = readBool(cfg.overrideEnabled, def.overrideEnabled);
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_HDMI_FORMAT ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_HDMI_FORMAT ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_HDMI_FORMAT)
    {
      isHdmiFmtSetting = true;
      parsedOk = readInt(0, maxFmt, cfg.hdmiFormat, def.hdmiFormat);
    }
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CS ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CS)
      parsedOk = readInt(0, AML_GAMUT_CUSTOM, cfg.gamut, def.gamut);
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_CUSTOM_PRIMARIES ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CUSTOM_PRIMARIES ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CUSTOM_PRIMARIES)
      parsedOk = readPrim();
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MAX_LUM ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MAX_LUM)
    {
      parsedOk = readInt(AML_DISPLAY_PEAK_MIN_NITS, maxLumUpper, cfg.maxLumNits, def.maxLumNits);
      if (parsedOk && mode == AmlDisplayProfileMode::SDR)
        cfg.sdrOsdNits = std::clamp(cfg.sdrOsdNits, 20, aml_sdr_osd_limit_nits(cfg.maxLumNits));
    }
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_MIN_LUM ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MIN_LUM ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MIN_LUM)
      parsedOk = readNum(0.0, minLumUpper, cfg.minLumNits, def.minLumNits);
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_PRESET ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_PRESET ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_PRESET)
      parsedOk = readInt(0, AML_WP_CUSTOM, cfg.wpPreset, def.wpPreset);
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_X ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_X ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_X)
      parsedOk = readNum(0.20, 0.45, cfg.wpX, def.wpX);
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_Y ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_Y ||
             id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_Y)
      parsedOk = readNum(0.20, 0.45, cfg.wpY, def.wpY);
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OSD_NITS)
      parsedOk = readInt(20, aml_sdr_osd_limit_nits(cfg.maxLumNits), cfg.sdrOsdNits, def.sdrOsdNits);

    if (!parsedOk || !aml_validate_display_profile(mode, cfg))
      return false;

    if (cfg.overrideEnabled == previous.overrideEnabled && cfg.hdmiFormat == previous.hdmiFormat &&
        cfg.gamut == previous.gamut && cfg.customPrimaries == previous.customPrimaries &&
        cfg.maxLumNits == previous.maxLumNits && cfg.minLumNits == previous.minLumNits &&
        cfg.wpPreset == previous.wpPreset && cfg.wpX == previous.wpX && cfg.wpY == previous.wpY &&
        cfg.sdrOsdNits == previous.sdrOsdNits)
      return true;

    if (!aml_apply_display_profile_in_memory_locked(mode, cfg, nullptr, nullptr))
      return false;
  }

  // Persist asynchronously on the app thread so HTTP JSON-RPC threads never call full XML
  // Save() while another thread holds CSettingString::m_critical during StopWebserver().
  QueueAsyncSettingsSave();
  QueueVsvdbSettingsSync();
  if (isHdmiFmtSetting)
    QueueDesktopModeReconcile(true);
  return true;
}

double aml_get_sdr_vsvdb_mapping_floor(const AmlDisplayProfileConfig& prof)
{
  const auto luminance = aml_resolve_sdr_vsvdb_luminance(prof.maxLumNits);
  return luminance.maxQ18 / ((1ULL << 18) * 20000.0);
}

std::string aml_build_vsvdb_payload_for_profile(const AmlDisplayProfileConfig& prof,
                                                const std::array<double, 6>& prim,
                                                AmlDisplayProfileMode mode, DV_TYPE type,
                                                int sourceMaxPq)
{
  const int maxNits = prof.maxLumNits;
  if (mode == AmlDisplayProfileMode::SDR)
  {
    const auto luminance = aml_resolve_sdr_vsvdb_luminance(maxNits);
    return luminance.useV1
               ? aml_encode_vsvdb_v1_from_codes(luminance.maxIdx, luminance.minIdx, prim)
               : aml_encode_vsvdb_v2_from_codes(DV_TYPE_PLAYER_LED_LLDV, luminance.maxIdx,
                                                luminance.minIdx, prim);
  }

  const bool useV1 = aml_dv_vsvdb_v1_enabled() &&
                     !(mode == AmlDisplayProfileMode::DV && type == DV_TYPE_DISPLAY_LED) &&
                     maxNits >= 400 && !(maxNits > 6450 && sourceMaxPq == 4095);

  // VS10 HDR10 uses the low-latency engine even on a TV-led receiver.
  const auto blockType = mode == AmlDisplayProfileMode::DV ? type : DV_TYPE_PLAYER_LED_LLDV;
  return useV1 ? aml_encode_vsvdb_v1_from_params(maxNits, prof.minLumNits, prim)
               : aml_encode_vsvdb_v2_from_params(blockType, maxNits, prof.minLumNits, prim);
}

static void SyncVsvdbSettings(void*)
{
  const auto type = aml_dv_type();
  const unsigned int fallbackMode =
      (aml_display_support_dv_std() || aml_display_support_dv_ll())
          ? DOLBY_VISION_OUTPUT_MODE_IPT
          : (aml_display_support_hdr_pq() ? DOLBY_VISION_OUTPUT_MODE_HDR10
                                          : DOLBY_VISION_OUTPUT_MODE_SDR10);
  const auto mode = aml_display_profile_mode(
      aml_is_dv_enable() ? aml_dv_dolby_vision_mode() : fallbackMode, type);
  std::array<double, 6> prim;
  const auto profile = aml_current_display_profile(mode, type, &prim);
  const int sourceMaxPq = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata().source_max_pq;
  const auto payload = aml_build_vsvdb_payload_for_profile(profile, prim, mode, type, sourceMaxPq);
  settings()->SetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_PAYLOAD, payload);
}

static void QueueVsvdbSettingsSync()
{
  // A setting callback can run on a playback or JSON-RPC thread with its setting locked.
  static MESSAGING::ThreadMessageCallback callback{SyncVsvdbSettings, nullptr};
  CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &callback);
}

struct DesktopOutputSnapshot
{
  bool enabled{true};
  int guiMode{DV_GUI_SDR};
  int type{DV_TYPE_PLAYER_LED_LLDV};
  int vp{0};

  bool operator==(const DesktopOutputSnapshot& o) const
  {
    return enabled == o.enabled && guiMode == o.guiMode && type == o.type && vp == o.vp;
  }
  bool operator!=(const DesktopOutputSnapshot& o) const { return !(*this == o); }
};

struct InteractiveDesktopMutation
{
  std::string id;
  uint64_t loadGeneration{0};
  bool boolVal{false};
  int intVal{0};
};

struct DesktopWireState
{
  unsigned int outputMode{DOLBY_VISION_OUTPUT_MODE_BYPASS};
  bool operator==(const DesktopWireState& o) const { return outputMode == o.outputMode; }
  bool operator!=(const DesktopWireState& o) const { return !(*this == o); }
};

static DesktopOutputSnapshot s_confirmedDesktopSnapshot;
static unsigned int s_lastAppliedEdidGen = 0;
static unsigned int s_lastValidatedEdidGen = 0;
static std::string s_lastReconcileTargetSig;
static int s_reconcileFailCount = 0;
static constexpr int kMaxReconcileMismatchRetries = 2;
static std::atomic<bool> s_desktopSnapshotReady{false};
static std::atomic<bool> s_revertingDesktopMode{false};
enum DesktopReconcileFlags : unsigned int
{
  RECONCILE_PENDING = 1 << 0,
  RECONCILE_FORCE = 1 << 1,
  RECONCILE_PLAYBACK_STOPPED = 1 << 2,
};
static std::atomic<unsigned int> s_pendingDeferredReconcile{0};
static std::atomic<unsigned int> s_queuedDesktopReconcile{0};

struct PlaybackStopSdrCheck
{
  uint64_t playbackGen;
  uint64_t loadGen;
  std::chrono::steady_clock::time_point due;
  bool waitingForArm;
};
static std::optional<PlaybackStopSdrCheck> s_playbackStopSdrCheck;
static std::atomic<uint64_t> s_confirmModalGen{0};
static std::atomic<bool> s_confirmModalRunning{false};
static std::atomic<uint64_t> s_confirmCloseTargetGen{0};
static std::atomic<uint64_t> s_previewCandidateGen{0};
static std::mutex s_previewRequestMutex;
static std::optional<InteractiveDesktopMutation> s_queuedDesktopMutation;
static uint64_t s_queuedPreviewGen = 0;
static thread_local int s_suppressDesktopConfirm = 0;
static std::mutex s_dvInstanceMutex;
static CDolbyVisionAML* s_dvInstance = nullptr;

struct SuppressDesktopConfirmScope
{
  SuppressDesktopConfirmScope() { ++s_suppressDesktopConfirm; }
  ~SuppressDesktopConfirmScope() { --s_suppressDesktopConfirm; }
};

static void sync_legacy_dv_mode(const std::shared_ptr<CSettings>& s);
static bool dv_display_capabilities_ready();
static bool repair_vs10_bypass_settings(int hlgMode, const std::shared_ptr<CSettings>& s);

static std::string CurrentDisplayModeName()
{
  std::string mode = CSysfsPath("/sys/class/display/mode").GetOrDefault<std::string>();
  StringUtils::Trim(mode);
  return mode;
}

static int CurrentFracRatePolicy()
{
  if (!aml_has_frac_rate_policy())
    return -1;
  CSysfsPath frac{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
  if (!frac.Exists())
    return -1;
  return frac.Get<int>().value_or(-1);
}

static void CloseConfirmModalCallback(void*)
{
  const uint64_t targetGen = s_confirmCloseTargetGen.load(std::memory_order_acquire);
  if (targetGen == 0 ||
      !s_confirmModalRunning.load(std::memory_order_acquire) ||
      s_confirmModalGen.load(std::memory_order_acquire) != targetGen)
    return;

  if (auto* gui = CServiceBroker::GetGUI())
  {
    if (auto* dlg = dynamic_cast<CGUIDialog*>(
            gui->GetWindowManager().GetWindow(WINDOW_DIALOG_YES_NO)))
    {
      if (dlg->IsDialogRunning())
        dlg->Close(true);
    }
  }
}

static void RequestCloseConfirmModalForGen(uint64_t gen)
{
  if (gen == 0)
    return;
  s_confirmCloseTargetGen.store(gen, std::memory_order_release);
  static MESSAGING::ThreadMessageCallback cb{CloseConfirmModalCallback, nullptr};
  CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &cb);
}

static unsigned int DesktopReconcileRequest(bool forceReapply, bool playbackStopped)
{
  unsigned int flags = RECONCILE_PENDING;
  if (forceReapply)
    flags |= RECONCILE_FORCE;
  if (playbackStopped)
    flags |= RECONCILE_PLAYBACK_STOPPED;
  return flags;
}

void aml_dv_mark_deferred_desktop_reconcile(bool forceReapply)
{
  s_pendingDeferredReconcile.fetch_or(DesktopReconcileRequest(forceReapply, false),
                                      std::memory_order_acq_rel);
}

void aml_dv_on_playback_started_during_preview()
{
  aml_dv_mark_deferred_desktop_reconcile(true);
  if (s_confirmModalRunning.load(std::memory_order_acquire))
    RequestCloseConfirmModalForGen(s_confirmModalGen.load(std::memory_order_acquire));
}

static DesktopOutputSnapshot CaptureDesktopSnapshot(const std::shared_ptr<CSettings>& s)
{
  DesktopOutputSnapshot snap;
  if (!s)
    return snap;
  snap.enabled = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED);
  snap.guiMode = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE);
  snap.type = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
  snap.vp = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  return snap;
}

static DesktopWireState ComputeDesktopWireState(const DesktopOutputSnapshot& snap)
{
  DesktopWireState state;
  if (!snap.enabled || snap.vp != 0)
    return state;
  if (snap.guiMode == DV_GUI_HDR10 && aml_display_support_hdr_pq())
    state.outputMode = DOLBY_VISION_OUTPUT_MODE_HDR10;
  else if (snap.guiMode == DV_GUI_DV &&
           (aml_display_support_dv_std() || aml_display_support_dv_ll()))
    state.outputMode = (snap.type == DV_TYPE_DISPLAY_LED)
                           ? DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL
                           : DOLBY_VISION_OUTPUT_MODE_IPT;
  return state;
}

static AmlHdmiWirePlan ComputeDesktopTargetWirePlan(const DesktopOutputSnapshot& snap,
                                                    std::optional<int> overrideHdmiFmt = std::nullopt)
{
  const DesktopWireState wire = ComputeDesktopWireState(snap);
  const RESOLUTION_INFO curRes = CDisplaySettings::GetInstance().GetResolutionInfo(
      CDisplaySettings::GetInstance().GetCurrentResolution());
  const DV_TYPE dvType = static_cast<DV_TYPE>(snap.type);
  const unsigned int dvVp = static_cast<unsigned int>(snap.vp);
  int profHdmiFmt = AML_HDMI_FMT_AUTO;
  if (wire.outputMode != DOLBY_VISION_OUTPUT_MODE_BYPASS)
  {
    if (overrideHdmiFmt.has_value())
    {
      profHdmiFmt = *overrideHdmiFmt;
    }
    else
    {
      const auto profMode = aml_display_profile_mode(wire.outputMode, dvType);
      profHdmiFmt = aml_load_display_profile(profMode).hdmiFormat;
    }
  }
  return aml_resolve_hdmi_wire_plan(curRes, CurrentDisplayModeName(), wire.outputMode, dvType, dvVp,
                                    profHdmiFmt, false);
}

static KODI::MESSAGING::HELPERS::DialogResponse ShowHardDeadlineConfirmDialog(
    int headingId, int lineId, std::chrono::milliseconds timeout)
{
  if (aml_dv_playback_active())
    return KODI::MESSAGING::HELPERS::DialogResponse::CHOICE_CANCELLED;

  const uint64_t modalGen = s_confirmModalGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  std::atomic<bool> timedOut{false};
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  CTimer watchdog([&timedOut, modalGen]()
  {
    timedOut.store(true, std::memory_order_release);
    RequestCloseConfirmModalForGen(modalGen);
  });

  s_desktopConfirmActive.store(true, std::memory_order_release);
  s_confirmModalRunning.store(true, std::memory_order_release);
  if (aml_dv_playback_active())
  {
    s_confirmModalRunning.store(false, std::memory_order_release);
    s_desktopConfirmActive.store(false, std::memory_order_release);
    return KODI::MESSAGING::HELPERS::DialogResponse::CHOICE_CANCELLED;
  }

  watchdog.Start(timeout, false);
  const auto resp = KODI::MESSAGING::HELPERS::ShowYesNoDialogText(
      CVariant{headingId}, CVariant{lineId}, CVariant{""}, CVariant{""},
      static_cast<uint32_t>(timeout.count()));
  s_confirmModalRunning.store(false, std::memory_order_release);
  watchdog.Stop(true);
  s_desktopConfirmActive.store(false, std::memory_order_release);

  if (timedOut.load(std::memory_order_acquire) ||
      std::chrono::steady_clock::now() > deadline ||
      aml_dv_playback_active())
    return KODI::MESSAGING::HELPERS::DialogResponse::CHOICE_CANCELLED;
  return resp;
}

static DesktopOutputSnapshot CommitDesktopPreviewDeltaToSettings(
    const std::shared_ptr<CSettings>& s,
    const DesktopOutputSnapshot& prev,
    const DesktopOutputSnapshot& candidate)
{
  struct SettingsTxGuard
  {
    CSettingsManager* mgr;
    explicit SettingsTxGuard(CSettings* st) : mgr(st ? st->GetSettingsManager() : nullptr)
    {
      if (mgr)
        mgr->BeginTransaction();
    }
    ~SettingsTxGuard()
    {
      if (mgr)
        mgr->EndTransaction();
    }
  } txGuard(s.get());
  SuppressDesktopConfirmScope suppress;
  if (candidate.enabled != prev.enabled)
    s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED, candidate.enabled);
  if (candidate.guiMode != prev.guiMode)
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, candidate.guiMode);
  if (candidate.vp != prev.vp)
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, candidate.vp);
  if (candidate.type != prev.type)
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, candidate.type);
  sync_legacy_dv_mode(s);
  return CaptureDesktopSnapshot(s);
}

static void ApplyDesktopModeNow(bool forceTearDown, bool flushHdrSdr)
{
  // Dedicated desktop-only hardware entry: acquires DV-core lock first, re-checks playback state,
  // and never clears s_dvPlaybackActive.
  aml_dv_apply_desktop_start(forceTearDown, flushHdrSdr);
}

static void VerifyDesktopRevert(const DesktopOutputSnapshot& prev)
{
  if (aml_dv_playback_active())
    return;
  const DesktopWireState prevWire = ComputeDesktopWireState(prev);
  const AmlHdmiWirePlan prevPlan = ComputeDesktopTargetWirePlan(prev);
  const std::string expectedMode = CurrentDisplayModeName();
  const int expectedFrac = CurrentFracRatePolicy();
  const unsigned int edidGen = aml_dv_edid_generation();
  AmlHdmiTxWireState tx = aml_read_hdmi_tx_wire_state();
  if (aml_tx_matches_wire_plan(tx, prevWire.outputMode, prevPlan, edidGen, expectedMode,
                               expectedFrac))
    return;
  CLog::Log(LOGWARNING,
            "CDolbyVisionAML: desktop revert TX mismatch (valid={} vic={} mode={} wantMode={} frac={} wantFrac={} dv={} dvMode={} eotf={} cs={} cd={} wantDvMode={} wantAttr={}), retrying",
            tx.valid, tx.curVic, tx.modeName, expectedMode, tx.fracRatePolicy, expectedFrac,
            tx.dvEnabled, tx.dvMode, tx.eotf, tx.colourSpace, tx.colourDepth, prevWire.outputMode,
            prevPlan.fmtAttr);
  ApplyDesktopModeNow(true, true);
  tx = aml_read_hdmi_tx_wire_state();
  if (!aml_tx_matches_wire_plan(tx, prevWire.outputMode, prevPlan, aml_dv_edid_generation(),
                                CurrentDisplayModeName(), CurrentFracRatePolicy()))
  {
    CLog::Log(LOGERROR,
              "CDolbyVisionAML: desktop revert TX readback still mismatched after retry (vic={} mode={} frac={} eotf={} cs={} cd={})",
              tx.curVic, tx.modeName, tx.fracRatePolicy, tx.eotf, tx.colourSpace, tx.colourDepth);
  }
}

static bool FlushPendingDeferredReconcile()
{
  if (s_pendingDeferredReconcile.load(std::memory_order_relaxed) == 0 || aml_dv_playback_active() ||
      s_desktopConfirmActive.load(std::memory_order_acquire) ||
      aml_dv_is_desktop_preview_active() || s_revertingDesktopMode.load(std::memory_order_acquire))
    return false;
  const unsigned int flags = s_pendingDeferredReconcile.exchange(0, std::memory_order_acq_rel);
  if (flags)
    QueueDesktopModeReconcile(flags & RECONCILE_FORCE, flags & RECONCILE_PLAYBACK_STOPPED);
  return flags != 0;
}

static void MarkInstanceStdOutputDirty()
{
  std::lock_guard<std::mutex> lk(s_dvInstanceMutex);
  if (s_dvInstance)
    s_dvInstance->MarkStdOutputDirty();
}

static DesktopOutputSnapshot ApplyInteractiveDesktopMutation(const DesktopOutputSnapshot& base,
                                                             const InteractiveDesktopMutation& req)
{
  DesktopOutputSnapshot candidate = base;
  if (req.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED)
  {
    candidate.enabled = req.boolVal;
  }
  else if (req.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE)
  {
    candidate.guiMode = req.intVal;
    if (candidate.guiMode != DV_GUI_SDR && candidate.vp != 0)
      candidate.vp = 0;
  }
  else if (req.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)
  {
    candidate.type = req.intVal;
  }
  else if (req.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR)
  {
    candidate.vp = req.intVal;
    if (candidate.vp != 0 && candidate.guiMode != DV_GUI_SDR)
      candidate.guiMode = DV_GUI_SDR;
  }
  return candidate;
}

static void RunInteractiveDesktopMutation(const InteractiveDesktopMutation& req,
                                          uint64_t expectedGen)
{
  const auto s = settings();
  if (!s)
    return;

  DesktopOutputSnapshot prev;
  DesktopOutputSnapshot candidate;
  DesktopWireState prevWire;
  DesktopWireState nextWire;
  uint64_t baseVersion = 0;
  uint64_t startPlaybackGen = 0;
  unsigned int startEdidGen = 0;
  std::string expectedMode;
  int expectedFrac = -1;
  AmlHdmiWirePlan targetPlan;
  bool previewApplied = false;
  bool directCommitted = false;
  uint64_t directCommitVer = 0;

  // Derive baseline, candidate, version, and hardware preview start atomically under the same
  // protected locks after OnSettingChanging() has unwound CSetting::m_critical.
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
    CDVCoreGuard dvlock(__FUNCTION__);
    if (!dvlock.Owns() ||
        s->GetSettingsManager()->GetLoadGeneration() != req.loadGeneration ||
        aml_dv_playback_active() ||
        s_desktopConfirmActive.load(std::memory_order_acquire) ||
        !s_desktopSnapshotReady.load(std::memory_order_acquire) ||
        expectedGen != s_previewCandidateGen.load(std::memory_order_acquire))
      return;

    prev = CaptureDesktopSnapshot(s);
    baseVersion = s_desktopConfigVersion.load(std::memory_order_acquire);
    candidate = ApplyInteractiveDesktopMutation(prev, req);
    if (candidate == prev)
      return;

    prevWire = ComputeDesktopWireState(prev);
    nextWire = ComputeDesktopWireState(candidate);
    if (prevWire == nextWire)
    {
      s_revertingDesktopMode.store(true, std::memory_order_release);
      const DesktopOutputSnapshot committed =
          CommitDesktopPreviewDeltaToSettings(s, prev, candidate);
      if (dv_display_capabilities_ready())
      {
        const int hlgMode = aml_vs10_hlg_default(
            committed.type, aml_display_support_hdr_pq(), aml_display_support_hdr_hlg());
        repair_vs10_bypass_settings(hlgMode, s);
      }
      s_revertingDesktopMode.store(false, std::memory_order_release);
      s_confirmedDesktopSnapshot = committed;
      directCommitVer = s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
      directCommitted = true;
    }
    else
    {
      aml_dv_refresh_edid_generation();
      startPlaybackGen = aml_dv_playback_session_generation();
      startEdidGen = aml_dv_edid_generation();
      expectedMode = CurrentDisplayModeName();
      expectedFrac = CurrentFracRatePolicy();
      targetPlan = ComputeDesktopTargetWirePlan(candidate);
      if (!targetPlan.verified)
      {
        CLog::Log(LOGWARNING,
                  "CDolbyVisionAML: aborting desktop preview before hardware write "
                  "(unverified wire plan: mode={} wantDvMode={} wantAttr={} force422={})",
                  expectedMode, nextWire.outputMode, targetPlan.fmtAttr, targetPlan.force422);
        return;
      }

      AmlDesktopPreviewOverride preview;
      preview.active = true;
      preview.enabled = candidate.enabled;
      preview.guiMode = candidate.guiMode;
      preview.type = candidate.type;
      preview.vp = candidate.vp;
      aml_dv_set_desktop_preview(preview);
      ApplyDesktopModeNow(true, true);

      const AmlHdmiTxWireState previewTx = aml_read_hdmi_tx_wire_state();
      previewApplied =
          targetPlan.verified &&
          !aml_dv_playback_active() &&
          (aml_dv_playback_session_generation() == startPlaybackGen) &&
          aml_tx_matches_wire_plan(previewTx, nextWire.outputMode, targetPlan, startEdidGen,
                                   expectedMode, expectedFrac);
      if (!previewApplied)
      {
        CLog::Log(LOGWARNING,
                  "CDolbyVisionAML: desktop preview TX readback failed (verified={} valid={} vic={} mode={} wantMode={} frac={} wantFrac={} dv={} dvMode={} eotf={} cs={} cd={} wantDvMode={} wantAttr={}), reverting",
                  targetPlan.verified, previewTx.valid, previewTx.curVic, previewTx.modeName,
                  expectedMode, previewTx.fracRatePolicy, expectedFrac, previewTx.dvEnabled,
                  previewTx.dvMode, previewTx.eotf, previewTx.colourSpace, previewTx.colourDepth,
                  nextWire.outputMode, targetPlan.fmtAttr);
      }
    }
  }

  if (directCommitted)
  {
    if (!s->Save())
    {
      std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
      std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
      if (s_desktopConfigVersion.load(std::memory_order_acquire) == directCommitVer)
      {
        s_revertingDesktopMode.store(true, std::memory_order_release);
        CommitDesktopPreviewDeltaToSettings(s, candidate, prev);
        s_revertingDesktopMode.store(false, std::memory_order_release);
        s_confirmedDesktopSnapshot = prev;
        s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel);
      }
    }
    MarkInstanceStdOutputDirty();
    aml_dv_push_hdr10_dynamic_l1();
    QueueVsvdbSettingsSync();
    FlushPendingDeferredReconcile();
    return;
  }

  bool userAccepted = false;
  if (previewApplied)
  {
    const auto resp = ShowHardDeadlineConfirmDialog(69496, 69497, std::chrono::seconds(15));
    userAccepted = (resp == KODI::MESSAGING::HELPERS::DialogResponse::CHOICE_YES);
  }

  bool committedInMem = false;
  bool committedOk = false;
  uint64_t commitVer = 0;
  if (userAccepted)
  {
    // Re-verify baseline, version, final wire plan, EDID, playback, and TX under lock before
    // applying in-memory settings; release locks before s->Save() to prevent lock cycles.
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
    CDVCoreGuard dvlock(__FUNCTION__);
    const AmlHdmiTxWireState confirmTx = aml_read_hdmi_tx_wire_state();
    const DesktopOutputSnapshot liveBase = CaptureDesktopSnapshot(s);
    const AmlHdmiWirePlan finalPlan = ComputeDesktopTargetWirePlan(candidate);
    const bool stillValid =
        dvlock.Owns() &&
        s->GetSettingsManager()->GetLoadGeneration() == req.loadGeneration &&
        aml_dv_is_desktop_preview_active() &&
        (expectedGen == s_previewCandidateGen.load(std::memory_order_acquire)) &&
        (s_desktopConfigVersion.load(std::memory_order_acquire) == baseVersion) &&
        (liveBase == prev) &&
        (finalPlan == targetPlan) &&
        (aml_dv_edid_generation() == startEdidGen) &&
        !aml_dv_playback_active() &&
        (aml_dv_playback_session_generation() == startPlaybackGen) &&
        aml_tx_matches_wire_plan(confirmTx, nextWire.outputMode, targetPlan, startEdidGen,
                                 expectedMode, expectedFrac);
    if (stillValid)
    {
      s_revertingDesktopMode.store(true, std::memory_order_release);
      const DesktopOutputSnapshot committed =
          CommitDesktopPreviewDeltaToSettings(s, prev, candidate);
      if (dv_display_capabilities_ready())
      {
        const int hlgMode = aml_vs10_hlg_default(
            committed.type, aml_display_support_hdr_pq(), aml_display_support_hdr_hlg());
        repair_vs10_bypass_settings(hlgMode, s);
      }
      s_revertingDesktopMode.store(false, std::memory_order_release);
      s_confirmedDesktopSnapshot = committed;
      commitVer = s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
      committedInMem = true;
    }
    else
    {
      CLog::Log(LOGWARNING,
                "CDolbyVisionAML: desktop preview confirmation rejected due to state/TX/playback drift (vic={} mode={} frac={} eotf={} cs={} cd={})",
                confirmTx.curVic, confirmTx.modeName, confirmTx.fracRatePolicy, confirmTx.eotf,
                confirmTx.colourSpace, confirmTx.colourDepth);
    }
  }

  aml_dv_clear_desktop_preview();
  if (committedInMem)
  {
    if (s->Save())
    {
      s_lastAppliedEdidGen = startEdidGen;
      s_reconcileFailCount = 0;
      committedOk = true;
    }
    else
    {
      CLog::Log(LOGERROR, "CDolbyVisionAML: failed to persist confirmed desktop mode, reverting");
      std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
      std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
      if (s_desktopConfigVersion.load(std::memory_order_acquire) == commitVer)
      {
        s_revertingDesktopMode.store(true, std::memory_order_release);
        CommitDesktopPreviewDeltaToSettings(s, candidate, prev);
        s_revertingDesktopMode.store(false, std::memory_order_release);
        s_confirmedDesktopSnapshot = prev;
        s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel);
      }
    }
  }

  if (committedOk)
  {
    persist_current_resolution_ini_boot_hint(AmlVerifiedBootHint{
        expectedMode, expectedFrac, nextWire.outputMode, targetPlan, startEdidGen});
  }
  else
  {
    CLog::Log(LOGINFO,
              "CDolbyVisionAML: desktop output mode change not confirmed, keeping previous "
              "(enabled {}->{}, gui {}->{}, type {}->{}, vp {}->{})",
              candidate.enabled, prev.enabled, candidate.guiMode, prev.guiMode,
              candidate.type, prev.type, candidate.vp, prev.vp);
    ApplyDesktopModeNow(true, true);
    if (s->GetSettingsManager()->GetLoadGeneration() == req.loadGeneration)
      VerifyDesktopRevert(prev);
  }

  MarkInstanceStdOutputDirty();
  aml_dv_push_hdr10_dynamic_l1();
  QueueVsvdbSettingsSync();
  FlushPendingDeferredReconcile();
}

static void RunQueuedInteractiveDesktopMutation(void*)
{
  std::optional<InteractiveDesktopMutation> req;
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lk(s_previewRequestMutex);
    req = s_queuedDesktopMutation;
    gen = s_queuedPreviewGen;
    s_queuedDesktopMutation.reset();
  }
  if (req.has_value())
    RunInteractiveDesktopMutation(*req, gen);
}

static void QueueInteractiveDesktopMutation(const InteractiveDesktopMutation& req)
{
  const uint64_t gen = s_previewCandidateGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  {
    std::lock_guard<std::mutex> lk(s_previewRequestMutex);
    s_queuedDesktopMutation = req;
    s_queuedPreviewGen = gen;
  }
  static MESSAGING::ThreadMessageCallback callback{RunQueuedInteractiveDesktopMutation, nullptr};
  CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &callback);
}

static bool WaitForPlaybackStopSdr(const AmlHdmiTxWireState& tx,
                                  bool playbackStopped,
                                  uint64_t loadGen)
{
  const uint64_t playbackGen = aml_dv_playback_session_generation();
  if (s_playbackStopSdrCheck && (s_playbackStopSdrCheck->playbackGen != playbackGen ||
                                 s_playbackStopSdrCheck->loadGen != loadGen))
    s_playbackStopSdrCheck.reset();

  // A stop notification can arrive just before the kernel arms a transition.
  constexpr auto armGrace = std::chrono::milliseconds(100);
  constexpr auto workerSlack = std::chrono::milliseconds(50);
  const auto now = std::chrono::steady_clock::now();
  const int pendingMs = tx.hdrSdrPendingMs;
  if (!s_playbackStopSdrCheck)
  {
    if (!playbackStopped && pendingMs <= 0)
      return false;

    auto wait = armGrace;
    if (pendingMs > 0)
      wait = std::chrono::milliseconds(pendingMs) + workerSlack;
    else if (pendingMs < 0)
    {
      CSysfsPath debounce{"/sys/module/hdmitx20/parameters/hdr_sdr_debounce_ms"};
      const auto ms = debounce.Exists() ? debounce.Get<unsigned int>().value_or(1200) : 1200;
      wait += std::chrono::milliseconds(ms);
    }

    s_playbackStopSdrCheck = PlaybackStopSdrCheck{playbackGen, loadGen, now + wait, pendingMs == 0};
    return true;
  }

  auto& check = *s_playbackStopSdrCheck;
  if (check.waitingForArm && pendingMs > 0)
  {
    check.waitingForArm = false;
    check.due = now + std::chrono::milliseconds(pendingMs) + workerSlack;
  }
  if (check.due == std::chrono::steady_clock::time_point::max())
    return false;
  if (now < check.due)
    return true;

  // A stalled or rearmed worker may leave the status positive after the original deadline.
  // Allow normal reconciliation then, without starting an unbounded series of passive waits.
  check.due = std::chrono::steady_clock::time_point::max();
  return false;
}

static void ReconcileDesktopModeNow(bool forceReapply, bool playbackStopped = false)
{
  if (aml_dv_playback_active() || s_desktopConfirmActive.load(std::memory_order_acquire) ||
      aml_dv_is_desktop_preview_active())
  {
    s_pendingDeferredReconcile.fetch_or(DesktopReconcileRequest(forceReapply, playbackStopped),
                                       std::memory_order_acq_rel);
    return;
  }

  const auto s = settings();
  if (!s)
    return;

  aml_dv_refresh_edid_generation();
  const unsigned int curEdidGen = aml_dv_edid_generation();
  const std::string expectedMode = CurrentDisplayModeName();
  const int expectedFrac = CurrentFracRatePolicy();
  const DesktopOutputSnapshot prev = s_confirmedDesktopSnapshot;
  const DesktopOutputSnapshot candidate = CaptureDesktopSnapshot(s);
  const DesktopWireState prevWire = ComputeDesktopWireState(prev);
  const DesktopWireState nextWire = ComputeDesktopWireState(candidate);
  const AmlHdmiWirePlan targetPlan = ComputeDesktopTargetWirePlan(candidate);
  const AmlHdmiTxWireState liveTx = aml_read_hdmi_tx_wire_state();
  const bool snapshotReady = s_desktopSnapshotReady.load(std::memory_order_acquire);
  const bool snapshotChanged =
      !snapshotReady || prev.enabled != candidate.enabled || prev.guiMode != candidate.guiMode ||
      prev.type != candidate.type || prev.vp != candidate.vp;
  const bool wireChanged = !snapshotReady || (prevWire != nextWire);
  const bool edidChanged = (curEdidGen != s_lastAppliedEdidGen);
  const bool liveMatches =
      !edidChanged &&
      aml_tx_matches_wire_plan(liveTx, nextWire.outputMode, targetPlan, curEdidGen, expectedMode,
                               expectedFrac);
  const bool flushHdrSdr = wireChanged || forceReapply || edidChanged;
  const uint64_t loadGen = s->GetSettingsManager()->GetLoadGeneration();
  const auto waitingForSdr = [&](const AmlHdmiTxWireState& tx)
  {
    if (!flushHdrSdr && nextWire.outputMode == DOLBY_VISION_OUTPUT_MODE_BYPASS && tx.valid &&
        tx.curVic > 0 && tx.edidGen == curEdidGen && !tx.dvEnabled && !tx.eotf.empty() &&
        !StringUtils::EqualsNoCase(tx.eotf, "SDR"))
      return WaitForPlaybackStopSdr(tx, playbackStopped, loadGen);

    s_playbackStopSdrCheck.reset();
    return false;
  };
  if (waitingForSdr(liveTx))
    return;

  const uint64_t cfgVer = s_desktopConfigVersion.load(std::memory_order_acquire);
  std::ostringstream sigStream;
  sigStream << nextWire.outputMode << '|' << targetPlan.fmtAttr << '|' << expectedMode << '|'
            << expectedFrac << '|' << curEdidGen << '|' << cfgVer;
  const std::string targetSig = sigStream.str();
  if (targetSig != s_lastReconcileTargetSig)
  {
    s_lastReconcileTargetSig = targetSig;
    s_reconcileFailCount = 0;
  }

  const bool needApply = (wireChanged || forceReapply || edidChanged || !liveMatches);
  bool skippedByRetryBudget = false;
  if (needApply)
  {
    if (!wireChanged && !forceReapply && !edidChanged &&
        s_reconcileFailCount >= kMaxReconcileMismatchRetries)
    {
      skippedByRetryBudget = true;
      CLog::Log(LOGERROR,
                "CDolbyVisionAML: desktop TX mismatch retry budget ({}) exhausted for target [{}], skipping reapply "
                "(live vic={} mode={} frac={} eotf={} cs={} cd={})",
                kMaxReconcileMismatchRetries, targetSig, liveTx.curVic, liveTx.modeName,
                liveTx.fracRatePolicy, liveTx.eotf, liveTx.colourSpace, liveTx.colourDepth);
    }
    else
    {
      ApplyDesktopModeNow(forceReapply || !liveMatches || edidChanged, flushHdrSdr);
    }
  }

  s_confirmedDesktopSnapshot = candidate;
  if (snapshotChanged)
    s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel);
  s_lastAppliedEdidGen = curEdidGen;

  if (!aml_dv_playback_active() && !skippedByRetryBudget)
  {
    const AmlHdmiTxWireState postTx = aml_read_hdmi_tx_wire_state();
    if (aml_dv_edid_generation() == curEdidGen &&
        aml_tx_matches_wire_plan(postTx, nextWire.outputMode, targetPlan, curEdidGen, expectedMode,
                                 expectedFrac))
    {
      s_playbackStopSdrCheck.reset();
      s_reconcileFailCount = 0;
      persist_current_resolution_ini_boot_hint(AmlVerifiedBootHint{
          expectedMode, expectedFrac, nextWire.outputMode, targetPlan, curEdidGen});
    }
    else if (!waitingForSdr(postTx))
    {
      ++s_reconcileFailCount;
      CLog::Log(LOGWARNING,
                "CDolbyVisionAML: desktop reconcile TX readback mismatch ({}/{}) "
                "(valid={} vic={} mode={} wantMode={} frac={} wantFrac={} eotf={} cs={} cd={} wantDvMode={} wantAttr={})",
                s_reconcileFailCount, kMaxReconcileMismatchRetries, postTx.valid, postTx.curVic,
                postTx.modeName, expectedMode, postTx.fracRatePolicy, expectedFrac, postTx.eotf,
                postTx.colourSpace, postTx.colourDepth, nextWire.outputMode, targetPlan.fmtAttr);
    }
  }
}

static void ReconcileDesktopMode(void*)
{
  const unsigned int flags = s_queuedDesktopReconcile.exchange(0, std::memory_order_acq_rel);
  ReconcileDesktopModeNow(flags & RECONCILE_FORCE, flags & RECONCILE_PLAYBACK_STOPPED);
}

static void QueueDesktopModeReconcile(bool forceReapply, bool playbackStopped)
{
  if (s_revertingDesktopMode.load(std::memory_order_acquire))
    return;
  if (s_queuedDesktopReconcile.fetch_or(DesktopReconcileRequest(forceReapply, playbackStopped),
                                        std::memory_order_acq_rel))
    return;
  static MESSAGING::ThreadMessageCallback callback{ReconcileDesktopMode, nullptr};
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

static bool display_supports_native_dv()
{
  return aml_display_support_dv_std() || aml_display_support_dv_ll();
}

static bool aml_display_no_dv_condition(const std::string& /*condition*/,
                                        const std::string& /*value*/,
                                        const std::shared_ptr<const CSetting>& /*setting*/,
                                        void* /*data*/)
{
  return !display_supports_native_dv();
}

static bool aml_display_support_dv_condition(const std::string& /*condition*/,
                                             const std::string& /*value*/,
                                             const std::shared_ptr<const CSetting>& /*setting*/,
                                             void* /*data*/)
{
  return display_supports_native_dv();
}

static bool aml_display_support_dv_ll_condition(const std::string& /*condition*/,
                                                const std::string& /*value*/,
                                                const std::shared_ptr<const CSetting>& /*setting*/,
                                                void* /*data*/)
{
  return aml_display_support_dv_ll();
}

static bool aml_display_support_hdr_pq_condition(const std::string& /*condition*/,
                                                 const std::string& /*value*/,
                                                 const std::shared_ptr<const CSetting>& /*setting*/,
                                                 void* /*data*/)
{
  return aml_display_support_hdr_pq();
}

static bool dv_display_capabilities_ready()
{
  // HPD alone can be high while a new EDID is still being read. Do not
  // overwrite a user's choice with an SDR fallback during that interval.
  return aml_display_connected() &&
         CSysfsPath("/sys/class/amhdmitx/amhdmitx0/edid_parsing")
                 .Get<std::string>().value_or("") == "ok";
}

static int dv_supported_gui_mode(int current)
{
  const bool dvCap = display_supports_native_dv();
  const bool hdrPq = aml_display_support_hdr_pq();
  if (current == DV_GUI_SDR)
    return DV_GUI_SDR;
  if (current == DV_GUI_HDR10 && hdrPq)
    return DV_GUI_HDR10;
  if (current == DV_GUI_DV && dvCap)
    return DV_GUI_DV;
  if (current == DV_GUI_DV && hdrPq)
    return DV_GUI_HDR10;
  return DV_GUI_SDR;
}

static int dv_supported_output_type(int current)
{
  const bool dvStd = aml_display_support_dv_std();
  const bool dvLl = aml_display_support_dv_ll();
  if ((current == DV_TYPE_DISPLAY_LED && dvStd) ||
      (current == DV_TYPE_PLAYER_LED_LLDV && dvLl))
    return current;

  if (dvStd)
    return DV_TYPE_DISPLAY_LED;
  if (dvLl)
    return DV_TYPE_PLAYER_LED_LLDV;
  // Non-DV displays hide the DV output mode selector; keep a valid value.
  if (current == DV_TYPE_DISPLAY_LED || current == DV_TYPE_PLAYER_LED_LLDV)
    return current;
  return DV_TYPE_PLAYER_LED_LLDV;
}

static bool dv_processor_supported(int processor)
{
  return processor == 0 ||
         ((processor == 1 || processor == 2) && aml_display_support_hdr_pq()) ||
         ((processor == 3 || processor == 4) && aml_display_support_dv_ll());
}

void dv_gui_mode_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data)
{
  list.clear();
  list.emplace_back(g_localizeStrings.Get(69483), DV_GUI_SDR);
  if (aml_display_support_hdr_pq())
    list.emplace_back(g_localizeStrings.Get(69484), DV_GUI_HDR10);
  if (display_supports_native_dv())
    list.emplace_back(g_localizeStrings.Get(69485), DV_GUI_DV);

  if (dv_display_capabilities_ready())
    current = dv_supported_gui_mode(current);
  else if (std::none_of(list.begin(), list.end(),
                        [current](const auto& option) { return option.value == current; }))
  {
    const int label = current == DV_GUI_HDR10 ? 69484 : (current == DV_GUI_DV ? 69485 : 69483);
    list.emplace_back(g_localizeStrings.Get(label), current);
  }
}

void dv_type_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data) {
  list.clear();
  if (aml_display_support_dv_std()) list.emplace_back(g_localizeStrings.Get(60023), DV_TYPE_DISPLAY_LED);
  if (aml_display_support_dv_ll()) list.emplace_back(g_localizeStrings.Get(60024), DV_TYPE_PLAYER_LED_LLDV);

  if (dv_display_capabilities_ready() && display_supports_native_dv())
    current = dv_supported_output_type(current);

  if (std::none_of(list.begin(), list.end(),
                   [current](const auto& option) { return option.value == current; }))
  {
    const int normalized = (current == DV_TYPE_DISPLAY_LED) ? DV_TYPE_DISPLAY_LED : DV_TYPE_PLAYER_LED_LLDV;
    current = normalized;
    const int label = (normalized == DV_TYPE_DISPLAY_LED) ? 60023 : 60024;
    list.emplace_back(g_localizeStrings.Get(label), normalized);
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

int aml_vs10_hlg_default(int /*type*/, bool hdrPq, bool hlg)
{
  if (hlg)
    return DOLBY_VISION_OUTPUT_MODE_BYPASS;
  if (hdrPq)
    return DOLBY_VISION_OUTPUT_MODE_HDR10;
  if (display_supports_native_dv())
    return DOLBY_VISION_OUTPUT_MODE_IPT;
  return DOLBY_VISION_OUTPUT_MODE_SDR10;
}

void vs10_sdr_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data)
{
  list.clear();
  add_vs10_bypass(list);
  add_vs10_sdr(list);
  const bool hdrPq = aml_display_support_hdr_pq();
  const bool dvCap = display_supports_native_dv();
  if (hdrPq) add_vs10_hdr10(list);
  if (dvCap) add_vs10_dv(list);

  // Preserve saved user preference across temporary receiver swaps;
  // playback falls back safely in aml_vs10_by_setting().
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
      if (capsReady && !dvCap)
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
  const bool hdrPq = aml_display_support_hdr_pq();
  const bool dvCap = display_supports_native_dv();
  if (hdrPq) add_vs10_bypass(list);
  add_vs10_sdr(list);
  if (hdrPq) add_vs10_hdr10(list);
  if (dvCap) add_vs10_dv(list);
  if (std::none_of(list.begin(), list.end(),
                   [current](const auto& option) { return option.value == current; }))
  {
    if (current == DOLBY_VISION_OUTPUT_MODE_BYPASS)
      add_vs10_bypass(list);
    else if (current == DOLBY_VISION_OUTPUT_MODE_HDR10)
      add_vs10_hdr10(list);
    else if (current == DOLBY_VISION_OUTPUT_MODE_IPT)
      add_vs10_dv(list);
  }
}

void vs10_hdr_hlg_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data)
{
  list.clear();
  const bool hlg = aml_display_support_hdr_hlg();
  const bool hdrPq = aml_display_support_hdr_pq();
  const bool dvCap = display_supports_native_dv();
  if (hlg) add_vs10_bypass(list);
  add_vs10_sdr(list);
  if (hdrPq) add_vs10_hdr10(list);
  if (dvCap) add_vs10_dv(list);
  if (std::none_of(list.begin(), list.end(),
                   [current](const auto& option) { return option.value == current; }))
  {
    if (current == DOLBY_VISION_OUTPUT_MODE_BYPASS)
      add_vs10_bypass(list);
    else if (current == DOLBY_VISION_OUTPUT_MODE_HDR10)
      add_vs10_hdr10(list);
    else if (current == DOLBY_VISION_OUTPUT_MODE_IPT)
      add_vs10_dv(list);
  }
}

void vs10_dv_filler(const SettingConstPtr& setting, std::vector<IntegerSettingOption>& list, int& current, void* data)
{
  list.clear();
  const bool supportsDv = display_supports_native_dv();
  const bool hdrPq = aml_display_support_hdr_pq();
  if (supportsDv)
  {
    if (current == DOLBY_VISION_OUTPUT_MODE_BYPASS && dv_display_capabilities_ready())
      current = DOLBY_VISION_OUTPUT_MODE_IPT;
    add_vs10_dv_bypass(list);
    if (hdrPq)
      add_vs10_hdr10(list);
    add_vs10_sdr(list);
    if (current == DOLBY_VISION_OUTPUT_MODE_BYPASS)
      add_vs10_bypass(list);
    return;
  }

  add_vs10_bypass(list);
  if (hdrPq)
    add_vs10_hdr10(list);
  add_vs10_sdr(list);
  if (current == DOLBY_VISION_OUTPUT_MODE_IPT)
    add_vs10_dv_bypass(list);
}

void aml_dv_fill_vs10_options(const std::string& settingId,
                              std::vector<std::pair<std::string, int>>& outOptions,
                              int& current)
{
  std::vector<IntegerSettingOption> list;
  if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8 ||
      settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10)
    vs10_sdr_filler(nullptr, list, current, nullptr);
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10 ||
           settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS)
    vs10_hdr10_filler(nullptr, list, current, nullptr);
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG)
    vs10_hdr_hlg_filler(nullptr, list, current, nullptr);
  else if (settingId == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV)
    vs10_dv_filler(nullptr, list, current, nullptr);

  outOptions.clear();
  outOptions.reserve(list.size());
  for (const auto& opt : list)
    outOptions.emplace_back(opt.label, opt.value);
}

static thread_local bool s_syncingLegacyDvMode = false;

static void sync_legacy_dv_mode(const std::shared_ptr<CSettings>& s)
{
  if (!s || s_syncingLegacyDvMode)
    return;
  const bool enabled = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED);
  const int guiMode = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE);
  const int vp = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  const int legacyMode = !enabled
                             ? DV_MODE_OFF
                             : (guiMode != DV_GUI_SDR && vp == 0 ? DV_MODE_ON : DV_MODE_ON_DEMAND);
  if (s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE) != legacyMode)
  {
    s_syncingLegacyDvMode = true;
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, legacyMode);
    s_syncingLegacyDvMode = false;
  }
}

static bool repair_vs10_bypass_settings(int hlgMode, const std::shared_ptr<CSettings>& s)
{
  if (aml_dv_hdr_policy_supported())
    return false;
  std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
  bool changed = false;
  if (display_supports_native_dv() &&
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV) == DOLBY_VISION_OUTPUT_MODE_BYPASS)
  {
    changed = s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV,
                        DOLBY_VISION_OUTPUT_MODE_IPT);
    if (changed)
    {
      aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
      logM(LOGINFO, "Use native Dolby Vision processing for DV-capable display");
    }
  }

  if (hlgMode != DOLBY_VISION_OUTPUT_MODE_BYPASS &&
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG) == DOLBY_VISION_OUTPUT_MODE_BYPASS &&
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, hlgMode))
  {
    aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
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

static void migrate_display_profiles()
{
  const auto s = settings();
  if (s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_PROFILES_MIGRATED))
    return;

  // Preserve existing Player-Led HDR10 custom VSVDB settings on upgrade from legacy R10.
  const bool legacyInject = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT);
  if (legacyInject)
  {
    s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_OVERRIDE, true);
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CS,
              s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS));
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MAX_LUM,
              s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM));
    logM(LOGINFO, "Migrated legacy custom VSVDB settings to HDR10 display profile");
  }

  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_PROFILES_MIGRATED, true);
  s->Save();
}

bool aml_migrate_gui_luminance_nits_on_load(CSettings* s)
{
  if (!s)
    return false;
  if (s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_V2_MIGRATED))
    return false;

  auto parseRawInt = [](const AmlRawGuiSettingEntry& e, int& out) -> bool
  {
    if (!e.present || e.value.empty())
      return false;
    try
    {
      size_t pos = 0;
      const int v = std::stoi(e.value, &pos);
      if (pos == 0)
        return false;
      out = v;
      return true;
    }
    catch (...)
    {
      return false;
    }
  };
  auto pctToNits = [](int pct) -> int
  {
    constexpr double kMinNits = 30.0;
    constexpr double kMaxNits = 1000.0;
    const double raw =
        kMinNits * std::exp(std::log(kMaxNits / kMinNits) * (static_cast<double>(pct) / 100.0));
    return std::clamp(static_cast<int>(std::lround(raw / 10.0) * 10), 30, 1000);
  };

  AmlRawGuiSettingEntry rawV1Migrated;
  aml_get_raw_guisetting(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_MIGRATED, rawV1Migrated);
  // Preserve source file's v1 marker semantics across in-process retries after a failed save.
  const bool wasV1Nits = rawV1Migrated.present
                             ? StringUtils::EqualsNoCase(rawV1Migrated.value, "true")
                             : s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_MIGRATED);

  AmlRawGuiSettingEntry rawOldMode, rawOldType, rawOldVp, rawOldDeskLum;
  aml_get_raw_guisetting(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, rawOldMode);
  aml_get_raw_guisetting(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, rawOldType);
  aml_get_raw_guisetting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, rawOldVp);
  aml_get_raw_guisetting(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE_ON_LUMINANCE, rawOldDeskLum);

  int oldModeVal = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE);
  int oldTypeVal = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
  int oldVpVal = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  parseRawInt(rawOldMode, oldModeVal);
  parseRawInt(rawOldType, oldTypeVal);
  parseRawInt(rawOldVp, oldVpVal);

  std::optional<int> deskFallbackHdr;
  std::optional<int> deskFallbackDv;
  int rawDeskLumVal = 0;
  if (oldModeVal == DV_MODE_ON && oldVpVal == 0 &&
      rawOldDeskLum.present && !rawOldDeskLum.isDefault &&
      parseRawInt(rawOldDeskLum, rawDeskLumVal) &&
      rawDeskLumVal >= 50 && rawDeskLumVal <= 1000)
  {
    const int nits = std::clamp(rawDeskLumVal, 30, 1000);
    if (oldTypeVal == DV_TYPE_PLAYER_LED_HDR || oldTypeVal == DV_TYPE_PLAYER_LED_HDR2)
      deskFallbackHdr = nits;
    else if (oldTypeVal != DV_TYPE_VS10_ONLY)
      deskFallbackDv = nits;
  }

  auto migrateOne = [&](const char* newKey, const char* oldKey, std::optional<int> deskFallback)
  {
    AmlRawGuiSettingEntry rawNew;
    if (aml_get_raw_guisetting(newKey, rawNew) && rawNew.present && !rawNew.isDefault)
      return;
    const auto newSetting = s->GetSetting(newKey);
    if (newSetting && !newSetting->IsDefault())
      return;

    AmlRawGuiSettingEntry rawOld;
    int oldVal = 0;
    if (aml_get_raw_guisetting(oldKey, rawOld) && rawOld.present && !rawOld.isDefault &&
        parseRawInt(rawOld, oldVal))
    {
      if (oldVal > 100 && oldVal <= 1000)
      {
        const int nits = std::clamp(oldVal, 30, 1000);
        s->SetInt(newKey, nits);
        logM(LOGINFO, "Migrated {} (unambiguous nits={}) -> {} = {} nits", oldKey, oldVal, newKey, nits);
        return;
      }
      if (wasV1Nits)
      {
        if (oldVal >= 30 && oldVal <= 100)
        {
          const int nits = std::clamp(oldVal, 30, 1000);
          s->SetInt(newKey, nits);
          logM(LOGINFO, "Migrated {} (v1 nits={}) -> {} = {} nits", oldKey, oldVal, newKey, nits);
          return;
        }
      }
      else if (oldVal >= 0 && oldVal <= 100)
      {
        const int nits = pctToNits(oldVal);
        s->SetInt(newKey, nits);
        logM(LOGINFO, "Migrated {} ({}%) -> {} = {} nits", oldKey, oldVal, newKey, nits);
        return;
      }
    }

    if (deskFallback.has_value())
    {
      s->SetInt(newKey, *deskFallback);
      logM(LOGINFO, "Migrated legacy desktop luminance -> {} = {} nits", newKey, *deskFallback);
    }
  };

  migrateOne(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HDR10_NITS,
             CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HDR10, deskFallbackHdr);
  migrateOne(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_DOLBYVISION_NITS,
             CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_DOLBYVISION, deskFallbackDv);

  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_MIGRATED, true);
  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_V2_MIGRATED, true);
  return true;
}

static void migrate_gui_luminance_nits()
{
  const auto s = settings();
  if (!s)
    return;
  const bool prevV1Migrated = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_MIGRATED);
  if (!aml_migrate_gui_luminance_nits_on_load(s.get()))
    return;
  if (!s->Save())
  {
    s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_MIGRATED, prevV1Migrated);
    s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_V2_MIGRATED, false);
    logM(LOGWARNING, "Failed to persist GUI nits v2 migration; will retry on next startup");
  }
}

static void migrate_output_layout()
{
  const auto s = settings();
  if (s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_OUTPUT_LAYOUT_MIGRATED))
    return;

  const int oldMode = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE);
  const int oldType = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
  const bool typeAssigned = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED);
  const int oldVp = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);

  const bool enabled = (oldMode != DV_MODE_OFF);
  int guiMode = DV_GUI_SDR;
  if (enabled && oldMode == DV_MODE_ON && oldVp == 0)
  {
    if (oldType == DV_TYPE_PLAYER_LED_HDR || oldType == DV_TYPE_PLAYER_LED_HDR2)
      guiMode = DV_GUI_HDR10;
    else if (oldType == DV_TYPE_VS10_ONLY && typeAssigned)
      guiMode = DV_GUI_SDR;
    else
      guiMode = DV_GUI_DV;
  }

  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED, enabled);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, guiMode);

  if (typeAssigned)
  {
    if (oldType == DV_TYPE_PLAYER_LED_HDR || oldType == DV_TYPE_PLAYER_LED_HDR2)
    {
      const int hdrFmt = (oldType == DV_TYPE_PLAYER_LED_HDR2) ? AML_HDMI_FMT_422_12BIT
                                                              : AML_HDMI_FMT_444_12BIT;
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_HDMI_FORMAT, hdrFmt);
      const bool manualHdrVp = oldVp == 1 || oldVp == 2;

      const char* vs10Keys[] = {
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG,
          CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV,
      };
      for (const char* key : vs10Keys)
      {
        // Manual VP1/VP2 use IPT internally to output HDR10 from Dolby Vision.
        if (manualHdrVp && key == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV)
          continue;
        const int val = s->GetInt(key);
        if (val == static_cast<int>(DOLBY_VISION_OUTPUT_MODE_IPT) ||
            val == static_cast<int>(DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL))
          s->SetInt(key, static_cast<int>(DOLBY_VISION_OUTPUT_MODE_HDR10));
      }
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE,
                aml_display_support_dv_std() ? DV_TYPE_DISPLAY_LED : DV_TYPE_PLAYER_LED_LLDV);
      logM(LOGINFO, "Migrated legacy Player-Led HDR type {} -> HDR10 HDMI format {} and VS10 HDR10 targets",
           oldType, hdrFmt);
    }
    else if (oldType == DV_TYPE_VS10_ONLY)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, DOLBY_VISION_OUTPUT_MODE_SDR10);
      if (!s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_UNIFIED_MIGRATED))
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS,
                  DOLBY_VISION_OUTPUT_MODE_SDR10);
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, DOLBY_VISION_OUTPUT_MODE_SDR10);
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV, DOLBY_VISION_OUTPUT_MODE_SDR10);
      for (const char* sdrKey : {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8,
                                 CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10})
      {
        const int val = s->GetInt(sdrKey);
        if (val == static_cast<int>(DOLBY_VISION_OUTPUT_MODE_IPT) ||
            val == static_cast<int>(DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL))
          s->SetInt(sdrKey, static_cast<int>(DOLBY_VISION_OUTPUT_MODE_BYPASS));
      }
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE,
                aml_display_support_dv_std() ? DV_TYPE_DISPLAY_LED : DV_TYPE_PLAYER_LED_LLDV);
      logM(LOGINFO, "Migrated legacy VS10 Only type -> VS10 SDR10 targets");
    }
  }

  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_OUTPUT_LAYOUT_MIGRATED, true);
  sync_legacy_dv_mode(s);
  s->Save();
  logM(LOGINFO, "Migrated DV output layout: oldMode={} oldType={} assigned={} -> enabled={} guiMode={}",
       oldMode, oldType, typeAssigned, enabled, guiMode);
}

CDolbyVisionAML::CDolbyVisionAML()
{
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_vsif_hold", 0);
  std::lock_guard<std::mutex> lk(s_dvInstanceMutex);
  s_dvInstance = this;
}

CDolbyVisionAML::~CDolbyVisionAML()
{
  {
    std::lock_guard<std::mutex> lk(s_dvInstanceMutex);
    if (s_dvInstance == this)
      s_dvInstance = nullptr;
  }
  if (auto announcer = CServiceBroker::GetAnnouncementManager())
    announcer->RemoveAnnouncer(this);
  if (auto component = CServiceBroker::GetSettingsComponent())
    if (auto current = component->GetSettings())
      current->GetSettingsManager()->UnregisterCallback(this);
}

static std::atomic<bool> s_validateOutputQueued{false};

static void RunValidateOutputOnAppThread(void*)
{
  s_validateOutputQueued.store(false, std::memory_order_release);
  CDolbyVisionAML::ValidateOutputSettings();
}

void CDolbyVisionAML::ValidateOutputSettings()
{
  if (!aml_support_dolby_vision() || !dv_display_capabilities_ready())
    return;

  if (!CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    aml_dv_notify_display_caps_changed();
    if (!s_validateOutputQueued.exchange(true, std::memory_order_acq_rel))
    {
      static MESSAGING::ThreadMessageCallback cb{RunValidateOutputOnAppThread, nullptr};
      CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &cb);
    }
    return;
  }

  SuppressDesktopConfirmScope suppressConfirm;
  const auto s = settings();
  const bool assigned = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED);
  const int previous = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
  const int previousGui = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE);
  const int processor = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  // An invalid sentinel requests the preferred type only for first setup.
  const int type = dv_supported_output_type(assigned ? previous : -1);
  const int guiMode = (processor != 0) ? DV_GUI_SDR : dv_supported_gui_mode(previousGui);
  const bool hdrPq = aml_display_support_hdr_pq();
  const bool hlg = aml_display_support_hdr_hlg();
  const bool dvCap = display_supports_native_dv();
  const int hlgMode = aml_vs10_hlg_default(type, hdrPq, hlg);

  aml_dv_refresh_edid_generation();
  const unsigned int curEdidGen = aml_dv_edid_generation();
  const bool edidChanged = (curEdidGen != s_lastValidatedEdidGen);
  s_lastValidatedEdidGen = curEdidGen;
  if (edidChanged)
  {
    // Re-evaluate active display profiles against the updated receiver EDID on the next GUI tick.
    aml_dv_queue_profile_refresh(AmlDisplayProfileMode::DV);
    aml_dv_queue_profile_refresh(AmlDisplayProfileMode::HDR);
    aml_dv_queue_profile_refresh(AmlDisplayProfileMode::SDR);
  }

  if (assigned)
  {
    const bool processorValid = dv_processor_supported(processor);
    const bool repaired = repair_vs10_bypass_settings(hlgMode, s);
    if (type == previous && guiMode == previousGui && processorValid && !repaired)
    {
      sync_legacy_dv_mode(s);
      if (edidChanged && s_desktopSnapshotReady.load(std::memory_order_acquire) &&
          !aml_dv_playback_active())
        QueueDesktopModeReconcile();
      return;
    }

    if (!processorValid)
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, 0);
    if (type != previous)
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, type);
    if (guiMode != previousGui)
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, guiMode);

    sync_legacy_dv_mode(s);
    s->Save();
    s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel);
    if (s_desktopSnapshotReady.load(std::memory_order_acquire) && !aml_dv_playback_active())
      QueueDesktopModeReconcile();
    if (type != previous || guiMode != previousGui || !processorValid)
      logM(LOGWARNING,
           "DV receiver capabilities changed: output type {} -> {}, gui mode {} -> {}, processor {} -> {} "
           "(dv_std={} dv_ll={} hdr_pq={})",
           previous, type, previousGui, guiMode, processor, processorValid ? processor : 0,
           aml_display_support_dv_std(), aml_display_support_dv_ll(), hdrPq);
    return;
  }

  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, 0);
  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO, false);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, type);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, guiMode);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10,
            hdrPq ? DOLBY_VISION_OUTPUT_MODE_BYPASS : DOLBY_VISION_OUTPUT_MODE_SDR10);
  if (!s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_UNIFIED_MIGRATED))
    s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS,
              hdrPq ? DOLBY_VISION_OUTPUT_MODE_BYPASS : DOLBY_VISION_OUTPUT_MODE_SDR10);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, hlgMode);
  s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV,
            dvCap ? DOLBY_VISION_OUTPUT_MODE_IPT
                  : (hdrPq ? DOLBY_VISION_OUTPUT_MODE_HDR10 : DOLBY_VISION_OUTPUT_MODE_SDR10));
  s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED, true);
  sync_legacy_dv_mode(s);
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
  if (!s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED) ||
      !aml_display_support_dv_std() ||
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE) != DV_TYPE_DISPLAY_LED ||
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

void CDolbyVisionAML::ProcessOutputChecks()
{
  if (s_playbackStopSdrCheck &&
      s_playbackStopSdrCheck->playbackGen != aml_dv_playback_session_generation())
    s_playbackStopSdrCheck.reset();

  if (!FlushPendingDeferredReconcile() && s_playbackStopSdrCheck &&
      std::chrono::steady_clock::now() >= s_playbackStopSdrCheck->due && !aml_dv_playback_active() &&
      !s_desktopConfirmActive.load(std::memory_order_acquire) && !aml_dv_is_desktop_preview_active() &&
      s_queuedDesktopReconcile.load(std::memory_order_acquire) == 0)
  {
    const auto s = settings();
    if (s && s->GetSettingsManager()->GetLoadGeneration() == s_playbackStopSdrCheck->loadGen)
      ReconcileDesktopModeNow(false);
    else
      s_playbackStopSdrCheck.reset();
  }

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
    set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED, false);
    settings()->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED, false);
    set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, false);
    set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, false);
    settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, DV_MODE_OFF);
    ApplyStdOutputSetting();
    CLog::Log(LOGDEBUG, "CDolbyVisionAML::Setup - Device does not support Dolby Vision - exiting setup");
    return false;
  }

  const auto settingsManager = settings()->GetSettingsManager();

  settingsManager->AddDynamicCondition("amldisplaynodv", aml_display_no_dv_condition);
  settingsManager->AddDynamicCondition("amldisplaysupportdv", aml_display_support_dv_condition);
  settingsManager->AddDynamicCondition("amldisplaysupportdvll", aml_display_support_dv_ll_condition);
  settingsManager->AddDynamicCondition("amldisplaysupporthdrpq", aml_display_support_hdr_pq_condition);
  settingsManager->RegisterSettingOptionsFiller("DolbyVisionGuiMode", dv_gui_mode_filler);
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

  migrate_gui_luminance_nits();
  if (!aml_dv_hdr_policy_supported())
    migrate_vs10_preferences();
  migrate_display_profiles();
  migrate_output_layout();
  ValidateOutputSettings();
  sync_legacy_dv_mode(settings());
  aml_refresh_committed_display_profiles_from_settings(settings().get());

  if (dv_display_capabilities_ready())
    SyncVsvdbSettings(nullptr);

  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE_ON_LUMINANCE, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_OUTPUT,
              CSysfsPath("/sys/module/amdolby_vision/parameters/dv_std_ipt").Exists() ||
                  CSysfsPath("/sys/module/amdolby_vision/parameters/dv_std_ycc").Exists());
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_CONFIGURE, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CONFIGURE, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CONFIGURE, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_CONFIGURE, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO, true);
  // Display device and VS10 mapping settings are now configured via their modal dialogs.
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, false);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV, false);
  const bool legacyDynamicHdr = !aml_dv_hdr_policy_supported();
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_1, !legacyDynamicHdr);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_2, !legacyDynamicHdr);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY, legacyDynamicHdr);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT, legacyDynamicHdr);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT, legacyDynamicHdr);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT, legacyDynamicHdr);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE, legacyDynamicHdr);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER, true);
  set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO2_THRESHOLD, true);

  // Register for ui dv mode change - to change on the fly.
  std::set<std::string> settingSet;
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE_ON_LUMINANCE);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HDR10_NITS);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_DOLBYVISION_NITS);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_GUISRGBTRANSFER);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_DOLBYVISION);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_OUTPUT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_CONFIGURE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CONFIGURE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CONFIGURE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_HDMI_FORMAT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_CUSTOM_PRIMARIES);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_MIN_LUM);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_PRESET);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_X);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_WP_Y);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_HDMI_FORMAT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CUSTOM_PRIMARIES);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MAX_LUM);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_MIN_LUM);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_PRESET);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_X);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_WP_Y);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_HDMI_FORMAT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CUSTOM_PRIMARIES);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MAX_LUM);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_MIN_LUM);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_PRESET);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_X);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_WP_Y);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OSD_NITS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_CONFIGURE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_OVERRIDE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_OVERRIDE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST);
  settingSet.insert(CSettings::SETTING_SUBTITLES_DOLBYVISION_L5_SIGNAL_MODE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_1);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_2);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);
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
  aml_dv_push_hdr10_dynamic_l1();
  aml_dv_push_osd_srgb();
  ApplyStdOutputSetting();

  // The kernel display state survives a Kodi crash. Reconcile both the
  // graphics input and output before drawing the new process's SDR GUI.
  aml_dv_apply_desktop_start(false, true);

  aml_dv_refresh_edid_generation();
  s_confirmedDesktopSnapshot = CaptureDesktopSnapshot(settings());
  s_lastAppliedEdidGen = aml_dv_edid_generation();
  s_lastValidatedEdidGen = s_lastAppliedEdidGen;
  s_desktopSnapshotReady.store(true, std::memory_order_release);

  aml_apply_hdr10_overrides();

  CLog::Log(LOGDEBUG, "CDolbyVisionAML::Setup - Complete");

  return true;
}

namespace
{
struct PendingSettingEvent
{
  std::string id;
  uint64_t loadGeneration{0};
  bool fromProcessThread{false};
  bool suppressed{false};
  bool isDerivedLegacySync{false};
  bool isRevert{false};
  bool hasIntVal{false};
  int intVal{0};
  bool hasBoolVal{false};
  bool boolVal{false};
};

std::mutex s_settingEventsMutex;
std::vector<PendingSettingEvent> s_pendingSettingEvents;
bool s_settingEventsScheduled = false;

void ProcessPendingSettingEvents(void*)
{
  std::vector<PendingSettingEvent> events;
  {
    std::lock_guard<std::mutex> lk(s_settingEventsMutex);
    events.swap(s_pendingSettingEvents);
    s_settingEventsScheduled = false;
  }
  if (events.empty())
    return;

  const auto s = settings();
  if (!s)
    return;

  bool needReconcile = false;
  bool forceReapply = false;
  bool needPushL1 = false;
  bool needHdrPolicy = false;
  bool needSyncVsvdb = false;
  bool needStdDirty = false;

  for (const auto& ev : events)
  {
    if (ev.loadGeneration != s->GetSettingsManager()->GetLoadGeneration())
      continue;
    const std::string& id = ev.id;

    if (const auto profMode = display_profile_mode_for_setting(id))
    {
      aml_dv_queue_profile_refresh(*profMode);
      if (*profMode != AmlDisplayProfileMode::SDR &&
          s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO))
        needHdrPolicy = true;
      needSyncVsvdb = true;
      continue;
    }

    if (aml_is_vs10_setting(id) || aml_is_dynamic_hdr_priority_setting(id) ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR)
      needHdrPolicy = true;

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1)
    {
      needPushL1 = true;
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10 ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV)
    {
      if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10)
        needPushL1 = true;
      needSyncVsvdb = true;
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_OUTPUT)
    {
      needStdDirty = true;
      continue;
    }

    if (id == CSettings::SETTING_VIDEOSCREEN_GUISRGBTRANSFER)
    {
      aml_dv_push_osd_srgb();
      continue;
    }

    if (id == CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HDR10_NITS ||
        id == CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_DOLBYVISION_NITS)
    {
      if (aml_is_dv_enable() && aml_gui_uses_hardware_sdr())
        aml_dv_set_osd_max(aml_dv_osd_max_nits());
      continue;
    }

    if (id == CSettings::SETTING_VIDEOSCREEN_GUISATURATION_DOLBYVISION)
    {
      if (!aml_dv_playback_active())
      {
        needReconcile = true;
        forceReapply = true;
      }
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AUDIO_DDR_PRIORITY)
    {
      const bool ddrVal = ev.hasBoolVal
                              ? ev.boolVal
                              : s->GetBool(CSettings::SETTING_COREELEC_AUDIO_DDR_PRIORITY);
      aml_set_audio_ddr_urgent(ddrVal);
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED)
    {
      const bool assignedVal = ev.hasBoolVal
                                   ? ev.boolVal
                                   : s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED);
      if (!assignedVal)
        CDolbyVisionAML::ValidateOutputSettings();
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_HDR10_LIMITER ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_LUMINANCE ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_CLL)
    {
      aml_apply_hdr10_overrides();
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS)
    {
      if (aml_is_dv_enable() && aml_dv_dolby_vision_mode() == DOLBY_VISION_OUTPUT_MODE_SDR10)
        aml_dv_set_sdr_source_max_nits(aml_dv_sdr_boost_param());
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE_ON_LUMINANCE)
    {
      aml_dv_set_osd_max(aml_dv_osd_max_nits());
      needSyncVsvdb = true;
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO)
    {
      needSyncVsvdb = true;
      needHdrPolicy = true;
      continue;
    }

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5 ||
        id == CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST ||
        id == CSettings::SETTING_SUBTITLES_DOLBYVISION_L5_SIGNAL_MODE)
    {
      aml_dv_push_l5_flags();
      continue;
    }

    if (ev.isRevert)
      continue;

    const int dv_type = (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE && ev.hasIntVal)
                            ? ev.intVal
                            : s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
    const int dv_gui_mode = (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE && ev.hasIntVal)
                                ? ev.intVal
                                : s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE);
    const int dv_vp = (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR && ev.hasIntVal)
                          ? ev.intVal
                          : s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);

    if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED)
    {
      sync_legacy_dv_mode(s);
      needSyncVsvdb = true;
      needPushL1 = true;
      needStdDirty = true;
      needReconcile = true;
    }
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE)
    {
      if (dv_gui_mode != DV_GUI_SDR && dv_vp != 0)
      {
        SuppressDesktopConfirmScope suppress;
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, 0);
      }
      sync_legacy_dv_mode(s);
      needSyncVsvdb = true;
      needPushL1 = true;
      needStdDirty = true;
      needReconcile = true;
    }
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE)
    {
      if (ev.isDerivedLegacySync)
        continue;
      const int legacyMode =
          ev.hasIntVal ? ev.intVal : s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE);
      s_syncingLegacyDvMode = true;
      {
        SuppressDesktopConfirmScope suppress;
        if (legacyMode == DV_MODE_OFF)
        {
          s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED, false);
          s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, DV_GUI_SDR);
        }
        else
        {
          s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED, true);
          if (legacyMode == DV_MODE_ON)
          {
            if (dv_vp != 0)
              s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, 0);
            const int targetGui = display_supports_native_dv()
                                      ? DV_GUI_DV
                                      : (aml_display_support_hdr_pq() ? DV_GUI_HDR10 : DV_GUI_SDR);
            s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, targetGui);
          }
          else
          {
            s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, DV_GUI_SDR);
          }
        }
      }
      s_syncingLegacyDvMode = false;
      needSyncVsvdb = true;
      needPushL1 = true;
      needStdDirty = true;
      needReconcile = true;
    }
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)
    {
      if (dv_display_capabilities_ready())
      {
        const int hlgMode =
            aml_vs10_hlg_default(dv_type, aml_display_support_hdr_pq(), aml_display_support_hdr_hlg());
        if (repair_vs10_bypass_settings(hlgMode, s))
          s->Save();
      }
      needSyncVsvdb = true;
      needPushL1 = true;
      needStdDirty = true;
      if (!aml_dv_playback_active())
        needReconcile = true;
    }
    else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR)
    {
      if (dv_vp != 0 && dv_gui_mode != DV_GUI_SDR)
      {
        SuppressDesktopConfirmScope suppress;
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE, DV_GUI_SDR);
      }
      sync_legacy_dv_mode(s);
      needSyncVsvdb = true;
      needPushL1 = true;
      needStdDirty = true;
      needReconcile = true;
    }
  }

  if (needHdrPolicy)
    aml_dv_refresh_hdr_policy();
  if (needStdDirty)
    MarkInstanceStdOutputDirty();
  if (needPushL1)
    aml_dv_push_hdr10_dynamic_l1();
  if (needSyncVsvdb)
    QueueVsvdbSettingsSync();
  if (needReconcile)
    ReconcileDesktopModeNow(forceReapply);
}
} // namespace

bool CDolbyVisionAML::OnSettingChanging(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting || !CServiceBroker::GetAppMessenger()->IsProcessThread())
    return true;

  // CSettingBool/CSettingInt invoke OnSettingChanging() a second time after restoring the old
  // value when the first callback vetoes the write. Ignore that rollback notification so it does
  // not overwrite the queued candidate mutation with the old value.
  static thread_local const CSetting* s_ignoringRollbackSetting = nullptr;
  if (s_ignoringRollbackSetting == setting.get())
  {
    s_ignoringRollbackSetting = nullptr;
    return true;
  }

  if (s_suppressDesktopConfirm > 0 ||
      s_revertingDesktopMode.load(std::memory_order_acquire) ||
      s_syncingLegacyDvMode ||
      !s_desktopSnapshotReady.load(std::memory_order_acquire) ||
      aml_dv_playback_active())
    return true;

  const std::string& id = setting->GetId();
  const bool isDesktopKey =
      (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED ||
       id == CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE ||
       id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE ||
       id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
  if (!isDesktopKey)
    return true;

  // Reject overlapping interactive desktop mutations while confirm modal is open.
  if (s_desktopConfirmActive.load(std::memory_order_acquire))
  {
    s_ignoringRollbackSetting = setting.get();
    return false;
  }

  // Capture only the single requested mutation here (never reads other CSetting instances or
  // mixes an older snapshot with live config version). After CSetting::SetValue unwinds,
  // RunInteractiveDesktopMutation() derives baseline, candidate, and version atomically.
  InteractiveDesktopMutation req;
  req.id = id;
  const auto s = settings();
  if (!s)
    return true;
  req.loadGeneration = s->GetSettingsManager()->GetLoadGeneration();
  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED)
    req.boolVal = std::static_pointer_cast<const CSettingBool>(setting)->GetValue();
  else
    req.intVal = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();

  s_ignoringRollbackSetting = setting.get();
  QueueInteractiveDesktopMutation(req);
  // Reject direct write into CSettings so unconfirmed values can never be persisted to disk.
  return false;
}

void CDolbyVisionAML::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  const auto s = settings();
  if (!setting || !s)
    return;

  // Never read/write other CSetting instances while CSetting::m_critical is held.
  const bool onAppThread = CServiceBroker::GetAppMessenger()->IsProcessThread();
  PendingSettingEvent ev;
  ev.id = setting->GetId();
  ev.loadGeneration = s->GetSettingsManager()->GetLoadGeneration();
  ev.fromProcessThread = onAppThread;
  if (setting->GetType() == SettingType::Integer)
  {
    ev.hasIntVal = true;
    ev.intVal = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  }
  else if (setting->GetType() == SettingType::Boolean)
  {
    ev.hasBoolVal = true;
    ev.boolVal = std::static_pointer_cast<const CSettingBool>(setting)->GetValue();
  }
  if (onAppThread)
  {
    ev.suppressed = (s_suppressDesktopConfirm > 0);
    ev.isDerivedLegacySync = s_syncingLegacyDvMode;
    ev.isRevert = s_revertingDesktopMode.load(std::memory_order_acquire);
  }

  // Advance config version immediately on any non-internal desktop mutation (including JSON-RPC
  // writes during an open preview modal) so stale preview confirmations are rejected cleanly.
  if (!ev.isRevert && !ev.isDerivedLegacySync && !ev.suppressed &&
      (ev.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_ENABLED ||
       ev.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_MODE ||
       ev.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE ||
       ev.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR ||
       ev.id == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE ||
       aml_is_display_profile_setting(ev.id)))
  {
    s_desktopConfigVersion.fetch_add(1, std::memory_order_acq_rel);
    aml_dv_notify_display_caps_changed();
  }

  bool schedule = false;
  {
    std::lock_guard<std::mutex> lk(s_settingEventsMutex);
    s_pendingSettingEvents.push_back(std::move(ev));
    if (!s_settingEventsScheduled)
    {
      s_settingEventsScheduled = true;
      schedule = true;
    }
  }
  if (schedule)
  {
    static MESSAGING::ThreadMessageCallback callback{ProcessPendingSettingEvents, nullptr};
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &callback);
  }
}

void CDolbyVisionAML::OnSettingAction(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting)
    return;

  auto handleDisplayDialog = [](AmlDisplayProfileMode mode)
  {
    const auto s = settings();
    if (!s)
      return;
    const uint64_t loadGeneration = s->GetSettingsManager()->GetLoadGeneration();
    std::optional<AmlPendingDesktopHdmiFormatPreview> pendingDesktopHdmiFmt;
    if (!CGUIDialogAmlDisplayDeviceSettings::Show(mode, &pendingDesktopHdmiFmt))
      return;
    QueueVsvdbSettingsSync();

    if (!pendingDesktopHdmiFmt.has_value() ||
        aml_dv_playback_active() ||
        s_desktopConfirmActive.load(std::memory_order_acquire))
      return;

    const uint64_t startVersion = pendingDesktopHdmiFmt->configVersion;
    const int candidateFmt = pendingDesktopHdmiFmt->candidateFormat;
    const int previousFmt = pendingDesktopHdmiFmt->previousFormat;

    DesktopOutputSnapshot snap;
    DesktopWireState targetWire;
    std::string expectedMode;
    int expectedFrac = -1;
    AmlHdmiWirePlan targetPlan;
    uint64_t startPreviewGen = 0;
    uint64_t startPlaybackGen = 0;
    unsigned int startEdidGen = 0;
    bool previewApplied = false;

    // Serialize precheck, wire-plan verification, and preview hardware switch atomically
    // under Amlogic commit + DV-core locks so concurrent RPC mutations cannot sneak in.
    {
      std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
      std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
      CDVCoreGuard dvlock(__FUNCTION__);
      if (!dvlock.Owns() ||
          s->GetSettingsManager()->GetLoadGeneration() != loadGeneration ||
          aml_dv_playback_active() ||
          s_desktopConfirmActive.load(std::memory_order_acquire) ||
          s_desktopConfigVersion.load(std::memory_order_acquire) != startVersion ||
          aml_read_display_profile_from_settings(s.get(), mode).hdmiFormat != previousFmt)
      {
        CLog::Log(LOGWARNING,
                  "CDolbyVisionAML: skipping stale desktop HDMI format preview (version/baseline drifted before preview)");
        return;
      }

      aml_dv_refresh_edid_generation();
      snap = CaptureDesktopSnapshot(s);
      targetWire = ComputeDesktopWireState(snap);
      expectedMode = CurrentDisplayModeName();
      expectedFrac = CurrentFracRatePolicy();
      targetPlan = ComputeDesktopTargetWirePlan(snap, candidateFmt);
      if (!targetPlan.verified)
      {
        CLog::Log(LOGWARNING,
                  "CDolbyVisionAML: aborting desktop HDMI format preview before hardware write "
                  "(unverified wire plan: mode={} wantDvMode={} wantAttr={} force422={})",
                  expectedMode, targetWire.outputMode, targetPlan.fmtAttr, targetPlan.force422);
        return;
      }

      startPreviewGen = s_previewCandidateGen.fetch_add(1, std::memory_order_acq_rel) + 1;
      startPlaybackGen = aml_dv_playback_session_generation();
      startEdidGen = aml_dv_edid_generation();

      AmlDesktopPreviewOverride preview;
      preview.active = true;
      preview.enabled = snap.enabled;
      preview.guiMode = snap.guiMode;
      preview.type = snap.type;
      preview.vp = snap.vp;
      if (mode == AmlDisplayProfileMode::HDR)
        preview.hdrHdmiFormat = candidateFmt;
      else if (mode == AmlDisplayProfileMode::DV)
        preview.dvHdmiFormat = candidateFmt;

      aml_dv_set_desktop_preview(preview);
      ApplyDesktopModeNow(true, true);

      const AmlHdmiTxWireState previewTx = aml_read_hdmi_tx_wire_state();
      previewApplied =
          targetPlan.verified &&
          !aml_dv_playback_active() &&
          (aml_dv_playback_session_generation() == startPlaybackGen) &&
          aml_tx_matches_wire_plan(previewTx, targetWire.outputMode, targetPlan, startEdidGen,
                                   expectedMode, expectedFrac);
      if (!previewApplied)
      {
        CLog::Log(LOGWARNING,
                  "CDolbyVisionAML: desktop HDMI format preview TX readback failed "
                  "(verified={} valid={} vic={} mode={} wantMode={} frac={} wantFrac={} eotf={} cs={} cd={} wantAttr={}), reverting",
                  targetPlan.verified, previewTx.valid, previewTx.curVic, previewTx.modeName,
                  expectedMode, previewTx.fracRatePolicy, expectedFrac, previewTx.eotf,
                  previewTx.colourSpace, previewTx.colourDepth, targetPlan.fmtAttr);
      }
    }

    bool userAccepted = false;
    if (previewApplied)
    {
      const auto resp = ShowHardDeadlineConfirmDialog(69496, 69497, std::chrono::seconds(15));
      userAccepted = (resp == KODI::MESSAGING::HELPERS::DialogResponse::CHOICE_YES);
    }

    if (userAccepted)
    {
      bool appliedInMem = false;
      bool savedOk = false;
      AmlDisplayProfileConfig prevProfile;
      uint64_t commitVer = 0;
      {
        std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
        std::lock_guard<std::mutex> commitLock(s_displayProfileCommitMutex);
        CDVCoreGuard dvlock(__FUNCTION__);
        const AmlHdmiTxWireState confirmTx = aml_read_hdmi_tx_wire_state();
        const DesktopOutputSnapshot liveSnap = CaptureDesktopSnapshot(s);
        const AmlHdmiWirePlan finalPlan = ComputeDesktopTargetWirePlan(snap, candidateFmt);
        if (dvlock.Owns() &&
            s->GetSettingsManager()->GetLoadGeneration() == loadGeneration &&
            aml_dv_is_desktop_preview_active() &&
            s_previewCandidateGen.load(std::memory_order_acquire) == startPreviewGen &&
            s_desktopConfigVersion.load(std::memory_order_acquire) == startVersion &&
            liveSnap == snap &&
            finalPlan == targetPlan &&
            aml_dv_edid_generation() == startEdidGen &&
            !aml_dv_playback_active() &&
            aml_dv_playback_session_generation() == startPlaybackGen &&
            aml_tx_matches_wire_plan(confirmTx, targetWire.outputMode, targetPlan, startEdidGen,
                                     expectedMode, expectedFrac))
        {
          AmlDisplayProfileConfig updated = aml_read_display_profile_from_settings(s.get(), mode);
          if (updated.hdmiFormat == previousFmt)
          {
            updated.hdmiFormat = candidateFmt;
            if (aml_validate_display_profile(mode, updated))
              appliedInMem = aml_apply_display_profile_in_memory_locked(
                  mode, updated, &prevProfile, &commitVer);
          }
        }
      }
      aml_dv_clear_desktop_preview();
      if (appliedInMem)
      {
        if (s->Save())
          savedOk = true;
        else
          aml_rollback_display_profile_if_version(mode, prevProfile, commitVer);
      }
      if (savedOk)
      {
        AmlHdmiTxWireState postTx = aml_read_hdmi_tx_wire_state();
        if (!aml_tx_matches_wire_plan(postTx, targetWire.outputMode, targetPlan, startEdidGen,
                                      expectedMode, expectedFrac))
        {
          ApplyDesktopModeNow(true, true);
          postTx = aml_read_hdmi_tx_wire_state();
        }
        if (aml_dv_edid_generation() == startEdidGen &&
            !aml_dv_playback_active() &&
            aml_dv_playback_session_generation() == startPlaybackGen &&
            aml_tx_matches_wire_plan(postTx, targetWire.outputMode, targetPlan, startEdidGen,
                                     expectedMode, expectedFrac))
        {
          s_lastAppliedEdidGen = startEdidGen;
          s_reconcileFailCount = 0;
          persist_current_resolution_ini_boot_hint(AmlVerifiedBootHint{
              expectedMode, expectedFrac, targetWire.outputMode, targetPlan, startEdidGen});
        }
        QueueVsvdbSettingsSync();
      }
      else
      {
        CLog::Log(LOGERROR, "CDolbyVisionAML: failed to persist confirmed HDMI format (or state/TX/playback drifted), reverting");
        ApplyDesktopModeNow(true, true);
        if (s->GetSettingsManager()->GetLoadGeneration() == loadGeneration)
          VerifyDesktopRevert(snap);
      }
    }
    else
    {
      aml_dv_clear_desktop_preview();
      CLog::Log(LOGINFO,
                "CDolbyVisionAML: desktop HDMI format change ({}) not confirmed, keeping previous",
                candidateFmt);
      ApplyDesktopModeNow(true, true);
      if (s->GetSettingsManager()->GetLoadGeneration() == loadGeneration)
        VerifyDesktopRevert(snap);
    }

    FlushPendingDeferredReconcile();
  };

  const std::string& id = setting->GetId();
  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_DV_CONFIGURE)
  {
    handleDisplayDialog(AmlDisplayProfileMode::DV);
  }
  else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_HDR_CONFIGURE)
  {
    handleDisplayDialog(AmlDisplayProfileMode::HDR);
  }
  else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_CONFIGURE)
  {
    handleDisplayDialog(AmlDisplayProfileMode::SDR);
  }
  else if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_CONFIGURE)
  {
    if (CGUIDialogAmlVS10Settings::Show())
      QueueVsvdbSettingsSync();
  }
}

void CDolbyVisionAML::Announce(ANNOUNCEMENT::AnnouncementFlag flag,
              const std::string& sender,
              const std::string& message,
              const CVariant& data)
{
  // Route wake/stop desktop reconciliation through the unified app-thread queue.
  if ((flag == ANNOUNCEMENT::System) && (message == "OnWake"))
  {
    m_stdOutputDirty.store(true);
    static MESSAGING::ThreadMessageCallback wakeCb{
        [](void*)
        {
          CDolbyVisionAML::ValidateOutputSettings();
          aml_dv_push_l5_flags();
          aml_dv_push_osd_srgb();
          aml_dv_push_hdr10_dynamic_l1();
          ReconcileDesktopModeNow(true);
        },
        nullptr};
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &wakeCb);
  }

  if ((flag == ANNOUNCEMENT::Player) && (message == "OnAVStart"))
    m_requestedCheck.store(PlaybackCheck::Start);

  if ((flag == ANNOUNCEMENT::Player) && (message == "OnStop"))
  {
    m_requestedCheck.store(PlaybackCheck::Stop);
    static MESSAGING::ThreadMessageCallback stopCb{
        [](void*)
        {
          aml_dv_restore_gui_osd_max();
          ReconcileDesktopModeNow(false, true);
        },
        nullptr};
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_CALLBACK, -1, -1, &stopCb);
  }
}

/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "WinSystemAmlogic.h"

#include <algorithm>
#include <cmath>
#include <string.h>
#include <float.h>

#include "ServiceBroker.h"
#include "cores/RetroPlayer/process/amlogic/RPProcessInfoAmlogic.h"
#include "cores/RetroPlayer/rendering/VideoRenderers/RPRendererOpenGLES.h"
#include "cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecAmlogic.h"
#include "cores/VideoPlayer/Process/amlogic/ProcessInfoAmlogic.h"
#include "cores/VideoPlayer/VideoRenderers/LinuxRendererGLES.h"
#include "cores/VideoPlayer/VideoRenderers/HwDecRender/RendererAML.h"
#include "windowing/GraphicContext.h"
#include "windowing/Resolution.h"
#include "platform/linux/powermanagement/LinuxPowerSyscall.h"
#include "platform/linux/ScreenshotSurfaceAML.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingsManager.h"
#include "guilib/DispResource.h"
#include "utils/AMLUtils.h"
#include "utils/log.h"
#include "threads/SingleLock.h"
#include "DolbyVisionAML.h"

#include "platform/linux/SysfsPath.h"

#include <linux/fb.h>
#include <linux/version.h>

#include "system_egl.h"

using namespace KODI;

CWinSystemAmlogic::CWinSystemAmlogic()
:  m_nativeWindow(nullptr)
,  m_libinput(new CLibInputHandler)
,  m_force_mode_switch(false)
{
  const char *env_framebuffer = getenv("FRAMEBUFFER");

  // default to framebuffer 0
  m_framebuffer_name = "fb0";
  if (env_framebuffer)
  {
    std::string framebuffer(env_framebuffer);
    std::string::size_type start = framebuffer.find("fb");
    m_framebuffer_name = framebuffer.substr(start);
  }

  m_nativeDisplay = EGL_NO_DISPLAY;

  m_stereo_mode = RENDER_STEREO_MODE_OFF;
  m_delayDispReset = false;

  m_libinput->Start();
}

bool CWinSystemAmlogic::InitWindowSystem()
{
  // Setup DV UI Elements etc.
  m_dolbyVisionAML = std::make_unique<CDolbyVisionAML>();
  if (!m_dolbyVisionAML->Setup()) m_dolbyVisionAML.reset();

  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();

  logM(LOGDEBUG, "disabling noise reduction");
  CSysfsPath("/sys/module/di/parameters/nr2_en", 0);

  if (((LINUX_VERSION_CODE >> 16) & 0xFF) < 5)
  {
    auto setting = settings->GetSetting(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);
    if (setting)
    {
      setting->SetVisible(false);
      settings->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING, false);
    }
  }

  m_nativeDisplay = EGL_DEFAULT_DISPLAY;

  CDVDVideoCodecAmlogic::Register();
  CLinuxRendererGLES::Register();
  VIDEOPLAYER::CProcessInfoAmlogic::Register();
  RETRO::CRPProcessInfoAmlogic::Register();
  RETRO::CRPProcessInfoAmlogic::RegisterRendererFactory(new RETRO::CRendererFactoryOpenGLES);
  CRendererAML::Register();
  CScreenshotSurfaceAML::Register();

  if (aml_get_cpufamily_id() <= AML_GXL)
    aml_set_framebuffer_resolution(1920, 1080, m_framebuffer_name);

  auto setting = settings->GetSetting(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK);
  if (setting)
  {
    setting->SetVisible(false);
    settings->SetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK, false);
  }

  // kill a running animation
  CLog::Log(LOGDEBUG,"CWinSystemAmlogic: Sending SIGUSR1 to 'splash-image'");
  std::system("killall -s SIGUSR1 splash-image &> /dev/null");

  // Close the OpenVFD splash and switch the display into time mode.
  CSysfsPath("/tmp/openvfd_service", 0);

  return CWinSystemBase::InitWindowSystem();
}

bool CWinSystemAmlogic::MessagePump()
{
  if (m_dolbyVisionAML)
  {
    aml_dv_process_profile_refresh();
    m_dolbyVisionAML->ProcessOutputChecks();
  }
  return CWinSystemBase::MessagePump();
}

bool CWinSystemAmlogic::DestroyWindowSystem()
{
  return true;
}

RENDER_STEREO_MODE CWinSystemAmlogic::GetHdmiStereoMode() const
{
  const auto mode = GetGfxContext().GetStereoMode();
  switch (mode)
  {
    case RENDER_STEREO_MODE_SPLIT_VERTICAL:
    case RENDER_STEREO_MODE_SPLIT_HORIZONTAL:
    case RENDER_STEREO_MODE_HARDWAREBASED:
      return mode;
    default:
      return RENDER_STEREO_MODE_OFF;
  }
}

bool CWinSystemAmlogic::IsHdmiStereoModeChanged() const
{
  return m_stereo_mode != GetHdmiStereoMode();
}

RESOLUTION CWinSystemAmlogic::GetStereoResolutionAtCurrentTiming() const
{
  auto& gfxContext = GetGfxContext();
  const RESOLUTION currentRes = gfxContext.GetVideoResolution();
  const RESOLUTION_INFO current = gfxContext.GetResInfo(currentRes);
  const bool framePacking = GetHdmiStereoMode() == RENDER_STEREO_MODE_HARDWAREBASED;
  if (framePacking == ((current.dwFlags & D3DPRESENTFLAG_MODE3DFP) != 0))
    return currentRes;

  // Frame packing also changes the framebuffer geometry. Use the matching
  // resolution entry without changing the screen size or refresh rate.
  std::vector<RESOLUTION> resolutions;
  gfxContext.GetAllowedResolutions(resolutions);
  for (const auto resolution : resolutions)
  {
    const RESOLUTION_INFO candidate = gfxContext.GetResInfo(resolution);
    if (resolution >= RES_DESKTOP &&
        framePacking == ((candidate.dwFlags & D3DPRESENTFLAG_MODE3DFP) != 0) &&
        candidate.iScreenWidth == current.iScreenWidth &&
        candidate.iScreenHeight == current.iScreenHeight &&
        (candidate.dwFlags & D3DPRESENTFLAG_INTERLACED) ==
            (current.dwFlags & D3DPRESENTFLAG_INTERLACED) &&
        ResolutionRefreshRateEquals(candidate.fRefreshRate, current.fRefreshRate))
      return resolution;
  }

  return framePacking ? RES_INVALID : currentRes;
}

bool CWinSystemAmlogic::CreateNewWindow(const std::string& name,
                                    bool fullScreen,
                                    RESOLUTION_INFO& res)
{
  m_nWidth        = res.iWidth;
  m_nHeight       = res.iHeight;
  m_fRefreshRate  = res.fRefreshRate;

  if (m_nativeWindow == nullptr)
    m_nativeWindow = new fbdev_window;

  m_nativeWindow->width = res.iWidth;
  m_nativeWindow->height = res.iHeight;

  int delay = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt("videoscreen.delayrefreshchange");
  if (delay > 0)
  {
    m_delayDispReset = true;
    m_dispResetTimer.Set(std::chrono::milliseconds(static_cast<unsigned int>(delay * 100)));
  }

  BeginModeSwitch();

  {
    std::lock_guard lock(m_resourceSection);

    for (auto i = m_resources.begin(); i != m_resources.end(); ++i)
    {
      (*i)->OnLostDisplay();
    }
  }

  const bool nativeOk =
      aml_set_native_resolution(res, m_framebuffer_name, m_stereo_mode, m_force_mode_switch);
  // reset force mode switch
  m_force_mode_switch = false;

  if (!nativeOk)
    return false;

  // Make sure DV Display activates if enabled - TODO: Why needed?
  aml_dv_display_trigger();

  return true;
}

void CWinSystemAmlogic::BeginModeSwitch()
{
  std::lock_guard lock(m_videoModeSwitchMutex);
  if (m_videoModeSwitchPrepared)
    logM(LOGDEBUG, "DV startup handoff to display mode switch");
  m_videoModeSwitchPrepared = false;
  m_videoModeSwitchRefreshDeferred = false;
  m_modeSwitchInProgress = true;
}

void CWinSystemAmlogic::PrepareVideoModeSwitch()
{
  std::lock_guard lock(m_videoModeSwitchMutex);
  if (m_modeSwitchInProgress)
    return;

  m_modeSwitchInProgress = true;
  m_videoModeSwitchPrepared = true;
  m_videoModeSwitchTimer.Set(std::chrono::seconds(5));
  logM(LOGDEBUG, "DV startup prepared");
}

bool CWinSystemAmlogic::DeferVideoModeSwitch()
{
  std::lock_guard lock(m_videoModeSwitchMutex);
  if (!m_videoModeSwitchPrepared)
    return false;

  m_videoModeSwitchRefreshDeferred = true;
  return true;
}

bool CWinSystemAmlogic::IsVideoModeSwitchPending()
{
  std::lock_guard lock(m_videoModeSwitchMutex);
  return m_videoModeSwitchPrepared && m_videoModeSwitchRefreshDeferred;
}

void CWinSystemAmlogic::CancelVideoModeSwitch()
{
  std::lock_guard lock(m_videoModeSwitchMutex);
  // A decoder close may cancel preparation, but the display switch owns its
  // transaction after handoff and completes it through EndModeSwitch().
  if (m_videoModeSwitchPrepared)
  {
    EndModeSwitchLocked();
    logM(LOGDEBUG, "DV startup preparation cancelled");
  }
}

void CWinSystemAmlogic::EndModeSwitch()
{
  std::lock_guard lock(m_videoModeSwitchMutex);
  EndModeSwitchLocked();
}

void CWinSystemAmlogic::EndModeSwitchLocked()
{
  m_modeSwitchInProgress = false;
  m_videoModeSwitchPrepared = false;
  m_videoModeSwitchRefreshDeferred = false;
}

void CWinSystemAmlogic::ProcessPendingVideoModeSwitch()
{
  std::unique_lock lock(m_videoModeSwitchMutex);
  if (m_videoModeSwitchPrepared && m_videoModeSwitchTimer.IsTimePast())
  {
    // DV setup takes the core lock before the window lock. Drop this lock
    // during the fallback, then recheck in case a decoder close cancelled it.
    lock.unlock();
    aml_dv_apply_pending_output();
    lock.lock();
    if (m_videoModeSwitchPrepared && m_videoModeSwitchTimer.IsTimePast())
    {
      const unsigned int mode = aml_dv_dolby_vision_mode();
      if (m_videoModeSwitchRefreshDeferred && aml_is_dv_enable() &&
          (mode == DOLBY_VISION_OUTPUT_MODE_IPT || mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL))
        aml_dv_display_auto_now();
      EndModeSwitchLocked();
      logM(LOGWARNING, "DV startup preparation timed out before display mode switch");
    }
  }
}

bool CWinSystemAmlogic::DestroyWindow()
{
  if (m_nativeWindow != nullptr)
  {
    delete(m_nativeWindow);
    m_nativeWindow = nullptr;
  }

  m_bWindowCreated = false;
  return true;
}

void CWinSystemAmlogic::UpdateResolutions()
{
  CWinSystemBase::UpdateResolutions();

  RESOLUTION_INFO resDesktop, curDisplay;
  std::vector<RESOLUTION_INFO> resolutions;

  if (!aml_probe_resolutions(resolutions) || resolutions.empty())
  {
    CLog::Log(LOGWARNING, "{}: ProbeResolutions failed.",__FUNCTION__);
  }

  /* ProbeResolutions includes already all resolutions.
   * Only get desktop resolution so we can replace xbmc's desktop res
   */
  bool resDesktop_set = false;

  const auto settingsComp = CServiceBroker::GetSettingsComponent();
  if (settingsComp && settingsComp->GetSettings())
  {
    const std::string screenmode =
        settingsComp->GetSettings()->GetString(CSettings::SETTING_VIDEOSCREEN_SCREENMODE);
    if (screenmode.size() >= 20 && screenmode != "DESKTOP" && screenmode != "WINDOW")
    {
      const int width = std::strtol(screenmode.substr(0, 5).c_str(), nullptr, 10);
      const int height = std::strtol(screenmode.substr(5, 5).c_str(), nullptr, 10);
      const float refresh = static_cast<float>(
          std::strtod(screenmode.substr(10, 9).c_str(), nullptr));
      uint32_t modeFlags = 0;
      if (screenmode.substr(19, 1) == "i")
        modeFlags |= D3DPRESENTFLAG_INTERLACED;
      if (screenmode.find("sbs") != std::string::npos)
        modeFlags |= D3DPRESENTFLAG_MODE3DSBS;
      if (screenmode.find("tab") != std::string::npos)
        modeFlags |= D3DPRESENTFLAG_MODE3DTB;
      if (screenmode.find("frp") != std::string::npos)
        modeFlags |= D3DPRESENTFLAG_MODE3DFP;

      if (width > 0 && height > 0 && refresh > 0.0f)
      {
        for (const auto& r : resolutions)
        {
          if (r.iScreenWidth == width && r.iScreenHeight == height &&
              (r.dwFlags & D3DPRESENTFLAG_MODEMASK) == (modeFlags & D3DPRESENTFLAG_MODEMASK) &&
              ResolutionRefreshRateEquals(r.fRefreshRate, refresh))
          {
            resDesktop = r;
            resDesktop_set = true;
            logM(LOGINFO,
                 "RES_DESKTOP from videoscreen.screenmode={}: iScreenWidth={} iScreenHeight={} "
                 "iWidth={} fRefreshRate={:f} dwFlags={} strId={}",
                 screenmode, r.iScreenWidth, r.iScreenHeight, r.iWidth, r.fRefreshRate,
                 r.dwFlags, r.strId);
            break;
          }
        }
        if (!resDesktop_set)
          logM(LOGWARNING,
               "videoscreen.screenmode={} parsed width={} height={} refresh={:f} modeFlags={} "
               "matches no probed mode; falling back to snapshot then kernel mode",
               screenmode, width, height, refresh, modeFlags);
      }
    }
  }

  if (!resDesktop_set)
  {
    RESOLUTION_INFO snapshot;
    if (CGraphicContext::LoadPersistedDesktopResolution(snapshot))
    {
      for (const auto& r : resolutions)
      {
        if (r.iScreenWidth == snapshot.iScreenWidth &&
            r.iScreenHeight == snapshot.iScreenHeight &&
            std::fabs(r.fRefreshRate - snapshot.fRefreshRate) < FLT_EPSILON &&
            (r.dwFlags & D3DPRESENTFLAG_MODEMASK) ==
                (snapshot.dwFlags & D3DPRESENTFLAG_MODEMASK))
        {
          resDesktop = snapshot;
          resDesktop_set = true;
          CLog::Log(LOGINFO,
                    "RES_DESKTOP overridden by persisted snapshot: {}x{}@{:f}Hz",
                    snapshot.iScreenWidth, snapshot.iScreenHeight,
                    snapshot.fRefreshRate);
          break;
        }
      }
      if (!resDesktop_set)
        CLog::Log(LOGWARNING,
                  "persisted desktop snapshot {}x{}@{:f}Hz not in current EDID; "
                  "falling back to kernel mode",
                  snapshot.iScreenWidth, snapshot.iScreenHeight,
                  snapshot.fRefreshRate);
    }
  }

  if (!resDesktop_set && aml_get_native_resolution(curDisplay))
  {
    resDesktop = curDisplay;

    if (resDesktop.iScreenHeight >= 2160 && resDesktop.fRefreshRate > 40.0f)
    {
      const RESOLUTION_INFO* cand = nullptr;
      for (const auto& r : resolutions)
      {
        if (r.iScreenWidth != 1920 || r.iScreenHeight != 1080)
          continue;
        if ((r.dwFlags & D3DPRESENTFLAG_MODEMASK) != (resDesktop.dwFlags & D3DPRESENTFLAG_MODEMASK))
          continue;
        if (!cand || std::fabs(r.fRefreshRate - resDesktop.fRefreshRate) < std::fabs(cand->fRefreshRate - resDesktop.fRefreshRate))
          cand = &r;
      }
      if (cand && std::fabs(cand->fRefreshRate - resDesktop.fRefreshRate) < 1.0f)
      {
        logM(LOGINFO, "defaulting desktop to {}x{}@{:f} instead of native 2160p@{:f} to stay within the HDMI link budget (2160p50/60 stays selectable)",
             cand->iScreenWidth, cand->iScreenHeight, cand->fRefreshRate, resDesktop.fRefreshRate);
        resDesktop = *cand;
      }
    }
  }

  RESOLUTION ResDesktop = RES_INVALID;
  RESOLUTION res_index  = RES_DESKTOP;

  for (size_t i = 0; i < resolutions.size(); i++)
  {
    // if this is a new setting,
    // create a new empty setting to fill in.
    if ((int)CDisplaySettings::GetInstance().ResolutionInfoSize() <= res_index)
    {
      RESOLUTION_INFO res;
      CDisplaySettings::GetInstance().AddResolutionInfo(res);
    }

    CServiceBroker::GetWinSystem()->GetGfxContext().ResetOverscan(resolutions[i]);
    CDisplaySettings::GetInstance().GetResolutionInfo(res_index) = resolutions[i];

    CLog::Log(LOGINFO, "Found resolution {:d} x {:d} with {:d} x {:d}{} @ {:f} Hz",
      resolutions[i].iWidth,
      resolutions[i].iHeight,
      resolutions[i].iScreenWidth,
      resolutions[i].iScreenHeight,
      resolutions[i].dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "",
      resolutions[i].fRefreshRate);

    if(resDesktop.iScreenWidth == resolutions[i].iScreenWidth &&
       resDesktop.iScreenHeight == resolutions[i].iScreenHeight &&
       (resDesktop.dwFlags & D3DPRESENTFLAG_MODEMASK) == (resolutions[i].dwFlags & D3DPRESENTFLAG_MODEMASK) &&
       ResolutionRefreshRateEquals(resDesktop.fRefreshRate, resolutions[i].fRefreshRate))
    {
      ResDesktop = res_index;
    }

    res_index = (RESOLUTION)((int)res_index + 1);
  }

  // set RES_DESKTOP
  if (ResDesktop != RES_INVALID)
  {
    CLog::Log(LOGINFO, "Found ({:d}x{:d}{}@{:f}) at {:d}, setting to RES_DESKTOP at {:d}",
      resDesktop.iWidth, resDesktop.iHeight,
      resDesktop.dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "",
      resDesktop.fRefreshRate,
      (int)ResDesktop, (int)RES_DESKTOP);

    CDisplaySettings::GetInstance().GetResolutionInfo(RES_DESKTOP) = CDisplaySettings::GetInstance().GetResolutionInfo(ResDesktop);
  }
  else if (!resolutions.empty())
  {
    logM(LOGWARNING,
         "RES_DESKTOP unresolved: resDesktop={}x{}@{:f}Hz dwFlags={} resDesktop_set={:d} matched "
         "none of {} probed modes; RES_DESKTOP keeps probed mode 0 {}x{}@{:f}Hz strId={}",
         resDesktop.iScreenWidth, resDesktop.iScreenHeight, resDesktop.fRefreshRate,
         resDesktop.dwFlags, resDesktop_set, resolutions.size(), resolutions[0].iScreenWidth,
         resolutions[0].iScreenHeight, resolutions[0].fRefreshRate, resolutions[0].strId);
  }
}

bool CWinSystemAmlogic::IsHDRDisplay()
{
  const CHDRCapabilities caps = GetDisplayHDRCapabilities();
  return caps.SupportsHDR10() || caps.SupportsHDR10Plus() || caps.SupportsHLG() ||
         caps.SupportsHDRVivid();
}

CHDRCapabilities CWinSystemAmlogic::GetDisplayHDRCapabilities() const
{
  CHDRCapabilities caps;
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  CSysfsPath dv_cap{"/sys/class/amhdmitx/amhdmitx0/dv_cap"};
  const std::string hdr = hdr_cap.GetOrDefault<std::string>();
  if (hdr.find("SMPTE ST 2084: 1") != std::string::npos)
    caps.SetHDR10();
  if (hdr.find("HDR10Plus Supported: 1") != std::string::npos)
    caps.SetHDR10Plus();
  if (hdr.find("Hybrid Log-Gamma: 1") != std::string::npos)
    caps.SetHLG();
  if (hdr.find("CUVA native RX: 1\n") != std::string::npos)
    caps.SetHDRVivid();
  if (dv_cap.GetOrDefault<std::string>().find("DolbyVision RX support list") != std::string::npos)
    caps.SetDolbyVision();

  return caps;
}

float CWinSystemAmlogic::GetDisplayLatency()
{
  return 0.0f;
}

CWinSystemAmlogic::GuiColorSettingsSnapshot CWinSystemAmlogic::ReadGuiColorSettingsSnapshot() const
{
  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  const auto settings = settingsComponent ? settingsComponent->GetSettings() : nullptr;
  if (!settings)
    return {};

  const auto settingsMgr = settings->GetSettingsManager();
  if (settingsMgr)
  {
    const bool loaded = settingsMgr->IsLoaded();
    const int txDepth = settingsMgr->GetTransactionDepth();
    const uint64_t stateVersion = settingsMgr->GetStateVersion();
    const uint64_t loadGeneration = settingsMgr->GetLoadGeneration();
    if (loaded && txDepth == 0)
    {
      std::lock_guard<std::mutex> lock(m_guiColorSettingsMutex);
      if (m_guiColorSettingsCache.valid &&
          m_guiColorSettingsCache.stateVersion == stateVersion &&
          m_guiColorSettingsCache.loadGeneration == loadGeneration)
      {
        return m_guiColorSettingsCache;
      }
    }

    GuiColorSettingsSnapshot snap;
    snap.peakHlg =
        std::clamp(settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HLG), 0, 100);
    snap.peakDvNits = std::clamp(
        settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_DOLBYVISION_NITS), 30,
        1000);
    snap.peakHdr10Nits = std::clamp(
        settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HDR10_NITS), 30, 1000);
    snap.satDv = std::clamp(
        settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_DOLBYVISION), 0, 100);
    snap.satHlg =
        std::clamp(settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_HLG), 0, 100);
    snap.satHdr10 =
        std::clamp(settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_HDR10), 0, 100);
    snap.srgbDecode = settings->GetBool(CSettings::SETTING_VIDEOSCREEN_GUISRGBTRANSFER);
    snap.dither8Bit = settings->GetBool(CSettings::SETTING_VIDEOSCREEN_GUIDITHER8BIT);

    if (loaded && txDepth == 0 && settingsMgr->IsLoaded() &&
        settingsMgr->GetTransactionDepth() == 0 &&
        settingsMgr->GetStateVersion() == stateVersion &&
        settingsMgr->GetLoadGeneration() == loadGeneration)
    {
      snap.valid = true;
      snap.stateVersion = stateVersion;
      snap.loadGeneration = loadGeneration;
      std::lock_guard<std::mutex> lock(m_guiColorSettingsMutex);
      m_guiColorSettingsCache = snap;
    }
    return snap;
  }

  GuiColorSettingsSnapshot snap;
  snap.peakHlg =
      std::clamp(settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HLG), 0, 100);
  snap.peakDvNits = std::clamp(
      settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_DOLBYVISION_NITS), 30, 1000);
  snap.peakHdr10Nits = std::clamp(
      settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HDR10_NITS), 30, 1000);
  snap.satDv = std::clamp(
      settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_DOLBYVISION), 0, 100);
  snap.satHlg =
      std::clamp(settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_HLG), 0, 100);
  snap.satHdr10 =
      std::clamp(settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_HDR10), 0, 100);
  snap.srgbDecode = settings->GetBool(CSettings::SETTING_VIDEOSCREEN_GUISRGBTRANSFER);
  snap.dither8Bit = settings->GetBool(CSettings::SETTING_VIDEOSCREEN_GUIDITHER8BIT);
  return snap;
}

CWinSystemBase::GuiColorValues CWinSystemAmlogic::GetGuiColorValues() const
{
  const GuiColorSettingsSnapshot snap = ReadGuiColorSettingsSnapshot();
  GuiColorValues values;
  values.srgbDecode = snap.srgbDecode ? 1.0f : 0.0f;
  values.dither8Bit = snap.dither8Bit ? 1.0f : 0.0f;
  values.hdrPgsSdrGamma24 = aml_gui_uses_core2_sdr() && !snap.srgbDecode;

  const auto& gfx = GetGfxContext();
  const GuiHdr guiHdr = gfx.GetGuiHdr();
  values.guiHdr = guiHdr;
  const bool hardwareSdr = aml_gui_uses_hardware_sdr();

  // SDR shaders never reference m_sdrPeak, and native SDR keeps neutral saturation.
  if (guiHdr == GuiHdr::SDR && !hardwareSdr)
  {
    values.sdrPeak = 1.0f;
    values.sdrSaturation = 1.0f;
    return values;
  }

  const StreamHdrType hdrType = aml_get_output_hdr_type(gfx.GetHDRType());

  if (guiHdr == GuiHdr::SDR)
  {
    values.sdrPeak = 1.0f;
  }
  else if (hdrType == StreamHdrType::HDR_TYPE_HLG)
  {
    const float t = static_cast<float>(snap.peakHlg) / 100.0f;
    values.sdrPeak = std::clamp(0.02f + t * t * t * 1.18f, 0.02f, 1.20f);
  }
  else if (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION && aml_dv_bdj_overlay_visible())
  {
    values.sdrPeak = 20.0f;
  }
  else
  {
    const float sdrWhiteNits = static_cast<float>(
        (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION) ? snap.peakDvNits : snap.peakHdr10Nits);
    // Shader expects "nits / 100".
    values.sdrPeak = sdrWhiteNits / 100.0f;
  }

  // On an idle HDR10 desktop, Core2 maps SDR BT.709 -> HDR10 BT.2020 in hardware;
  // keep saturation neutral instead of inheriting the playback HDR10 boost.
  if (hardwareSdr && !aml_dv_playback_active() &&
      hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    values.sdrSaturation = 1.0f;
  }
  else
  {
    int satClamped = snap.satHdr10;
    if (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
      satClamped = snap.satDv;
    else if (hdrType == StreamHdrType::HDR_TYPE_HLG)
      satClamped = snap.satHlg;
    // UI is 0..100, where 50 is neutral. Map to shader saturation factor 0..2.
    values.sdrSaturation = std::clamp(static_cast<float>(satClamped) / 50.0f, 0.0f, 2.0f);
  }

  return values;
}

float CWinSystemAmlogic::GetGuiSdrPeakLuminance() const
{
  const GuiColorSettingsSnapshot snap = ReadGuiColorSettingsSnapshot();

  const StreamHdrType hdrType =
      aml_get_output_hdr_type(CServiceBroker::GetWinSystem()->GetGfxContext().GetHDRType());

  if (hdrType == StreamHdrType::HDR_TYPE_HLG)
  {
    const float t = static_cast<float>(snap.peakHlg) / 100.0f;
    return std::clamp(0.02f + t * t * t * 1.18f, 0.02f, 1.20f);
  }

  if (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION && aml_dv_bdj_overlay_visible())
    return 20.0f;

  const float sdrWhiteNits = static_cast<float>(
      (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION) ? snap.peakDvNits : snap.peakHdr10Nits);

  // Shader expects "nits / 100".
  return sdrWhiteNits / 100.0f;
}

float CWinSystemAmlogic::GetGuiSdrSaturation() const
{
  return GetGuiColorValues().sdrSaturation;
}

bool CWinSystemAmlogic::GuiPqIsFinalStage() const
{
  return aml_gui_pq_is_final_stage();
}

float CWinSystemAmlogic::GetGuiSrgbDecode() const
{
  return ReadGuiColorSettingsSnapshot().srgbDecode ? 1.0f : 0.0f;
}

bool CWinSystemAmlogic::UseGamma24ForHdrPgsSdrOutput() const
{
  return aml_gui_uses_core2_sdr() && !ReadGuiColorSettingsSnapshot().srgbDecode;
}

float CWinSystemAmlogic::GetGuiDither8Bit() const
{
  return ReadGuiColorSettingsSnapshot().dither8Bit ? 1.0f : 0.0f;
}

bool CWinSystemAmlogic::Hide()
{
  return false;
}

bool CWinSystemAmlogic::Show(bool show)
{
  CSysfsPath("/sys/class/graphics/" + m_framebuffer_name + "/blank", (show ? 0 : 1));
  return true;
}

void CWinSystemAmlogic::Register(IDispResource *resource)
{
  std::lock_guard lock(m_resourceSection);

  m_resources.push_back(resource);
}

void CWinSystemAmlogic::Unregister(IDispResource *resource)
{
  std::lock_guard lock(m_resourceSection);

  auto i = find(m_resources.begin(), m_resources.end(), resource);
  if (i != m_resources.end())
    m_resources.erase(i);
}

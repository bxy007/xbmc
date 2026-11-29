/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "Settings.h"

#include "Autorun.h"
#include "GUIPassword.h"
#include "LangInfo.h"
#include "addons/AddonSystemSettings.h"
#include "addons/Skin.h"
#include "application/AppParams.h"
#include "cores/VideoPlayer/VideoRenderers/BaseRenderer.h"
#include "filesystem/File.h"
#include "filesystem/SpecialProtocol.h"
#include "messaging/ApplicationMessenger.h"
#include "URL.h"
#include "guilib/GUIFontManager.h"
#include "guilib/StereoscopicsManager.h"
#include "input/keyboard/KeyboardLayoutManager.h"

#include <atomic>
#include <charconv>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <utility>
#if defined(TARGET_WINDOWS)
#include "platform/win32/WIN32Util.h"
#include <windows.h>
#endif
#if defined(TARGET_POSIX)
#include "platform/posix/PosixTimezone.h"
#endif // defined(TARGET_POSIX)
#include "network/upnp/UPnPSettings.h"
#include "network/WakeOnAccess.h"
#if defined(TARGET_DARWIN_OSX) and defined(HAS_XBMCHELPER)
#include "platform/darwin/osx/XBMCHelper.h"
#endif // defined(TARGET_DARWIN_OSX)
#if defined(TARGET_DARWIN_TVOS)
#include "platform/darwin/tvos/TVOSSettingsHandler.h"
#endif // defined(TARGET_DARWIN_TVOS)
#if defined(TARGET_DARWIN_EMBEDDED)
#include "SettingAddon.h"
#endif
#include "DiscSettings.h"
#include "SeekHandler.h"
#include "ServiceBroker.h"
#include "powermanagement/PowerTypes.h"
#include "profiles/ProfileManager.h"
#include "settings/DisplaySettings.h"
#include "settings/MediaSettings.h"
#include "settings/MediaSourceSettings.h"
#if defined(HAS_LIBAMCODEC)
#include "utils/AMLUtils.h"
#endif
#include "settings/ServicesSettings.h"
#include "settings/SettingConditions.h"
#include "settings/SettingsComponent.h"
#include "settings/SkinSettings.h"
#include "settings/SubtitlesSettings.h"
#include "settings/lib/SettingsManager.h"
#include "utils/CharsetConverter.h"
#include "utils/RssManager.h"
#include "utils/StringUtils.h"
#include "utils/SystemInfo.h"
#include "utils/Variant.h"
#include "utils/XBMCTinyXML.h"
#include "utils/log.h"
#include "view/ViewStateSettings.h"

#define SETTINGS_XML_FOLDER "special://xbmc/system/settings/"

using namespace KODI;
using namespace XFILE;

bool CSettings::Initialize()
{
  std::lock_guard lock(m_critical);

  if (m_initialized)
    return false;

  // register custom setting types
  InitializeSettingTypes();
  // register custom setting controls
  InitializeControls();

  // option fillers and conditions need to be
  // initialized before the setting definitions
  InitializeOptionFillers();
  InitializeConditions();

  // load the settings definitions
  if (!InitializeDefinitions())
    return false;

  GetSettingsManager()->SetInitialized();

  InitializeISettingsHandlers();
  InitializeISubSettings();
  InitializeISettingCallbacks();

  m_initialized = true;

  return true;
}

void CSettings::RegisterSubSettings(ISubSettings* subSettings)
{
  if (subSettings == nullptr)
    return;

  std::lock_guard lock(m_critical);

  m_subSettings.insert(subSettings);
}

void CSettings::UnregisterSubSettings(ISubSettings* subSettings)
{
  if (subSettings == nullptr)
    return;

  std::lock_guard lock(m_critical);

  m_subSettings.erase(subSettings);
}

bool CSettings::Load()
{
  const std::shared_ptr<CProfileManager> profileManager = CServiceBroker::GetSettingsComponent()->GetProfileManager();

  return Load(profileManager->GetSettingsFile());
}

namespace
{
thread_local std::optional<uint64_t> tl_expectedSaveLoadGen;

struct ScopedExpectedSaveLoadGen
{
  std::optional<uint64_t> prev;
  explicit ScopedExpectedSaveLoadGen(uint64_t gen) : prev(tl_expectedSaveLoadGen)
  {
    tl_expectedSaveLoadGen = gen;
  }
  ~ScopedExpectedSaveLoadGen() { tl_expectedSaveLoadGen = prev; }
};

#if defined(HAS_LIBAMCODEC)
std::optional<int> RawAmlSettingInt(const char* id, int min, int max)
{
  AmlRawGuiSettingEntry entry;
  if (!aml_get_raw_guisetting(id, entry))
    return std::nullopt;

  StringUtils::Trim(entry.value);
  int value;
  const char* end = entry.value.data() + entry.value.size();
  const auto parsed = std::from_chars(entry.value.data(), end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || value < min || value > max)
    return std::nullopt;

  return value;
}

bool RawAmlSettingEnabled(const char* id)
{
  AmlRawGuiSettingEntry entry;
  return aml_get_raw_guisetting(id, entry) &&
         StringUtils::EqualsNoCase(StringUtils::Trim(entry.value), "true");
}

constexpr int LEGACY_VIVID_AUTO = 6;

bool ResetExperimentalVividTargets(CSettings& settings)
{
  bool reset = false;
  for (const auto* id : {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ,
                         CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG})
  {
    if (RawAmlSettingInt(id, LEGACY_VIVID_AUTO, LEGACY_VIVID_AUTO) &&
        settings.SetInt(id, DOLBY_VISION_OUTPUT_MODE_BYPASS))
      reset = true;
  }
  return reset;
}

bool MigrateUnifiedDynamicHdr(CSettings& settings)
{
  if (settings.GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_UNIFIED_MIGRATED) ||
      !aml_dv_hdr_policy_supported())
    return false;

  constexpr int PRIORITY_DV = 1;
  constexpr int PRIORITY_HDR10PLUS = 2;
  constexpr int PRIORITY_VIVID = 3;
  constexpr auto hdr10plus = CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS;
  constexpr auto vividPq = CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ;
  constexpr auto vividHlg = CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG;
  constexpr auto priority1 = CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_1;
  constexpr auto priority2 = CSettings::SETTING_COREELEC_AMLOGIC_DV_DYNAMIC_PRIORITY_2;

  const bool typeAssigned = RawAmlSettingEnabled(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_ASSIGNED);
  const bool oldLayout = typeAssigned &&
                         !settings.GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_OUTPUT_LAYOUT_MIGRATED);
  const int oldType = RawAmlSettingInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE,
                                     DV_TYPE_DISPLAY_LED, DV_TYPE_PLAYER_LED_HDR2)
                          .value_or(settings.GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE));
  const auto oldTarget = [&](const char* id, bool preserveExplicit = false) -> int
  {
    const auto raw = RawAmlSettingInt(id, DOLBY_VISION_OUTPUT_MODE_IPT,
                                     DOLBY_VISION_OUTPUT_MODE_BYPASS);
    AmlRawGuiSettingEntry entry;
    const bool hasExplicitValue = raw && aml_get_raw_guisetting(id, entry) && !entry.isDefault;
    int value = raw.value_or(settings.GetInt(id));
    if (oldLayout && oldType == DV_TYPE_VS10_ONLY && (!preserveExplicit || !hasExplicitValue))
      value = DOLBY_VISION_OUTPUT_MODE_SDR10;
    if (oldLayout && (oldType == DV_TYPE_PLAYER_LED_HDR || oldType == DV_TYPE_PLAYER_LED_HDR2) &&
        (value == DOLBY_VISION_OUTPUT_MODE_IPT || value == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL))
      value = DOLBY_VISION_OUTPUT_MODE_HDR10;
    return value;
  };

  const bool oldHdr10PlusPriority =
      RawAmlSettingInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY, 0, 1) == 1;
  const bool convertHdr10Plus =
      !oldHdr10PlusPriority && RawAmlSettingEnabled(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT);
  const bool hdr10PlusFirst =
      oldHdr10PlusPriority ||
      (convertHdr10Plus &&
       RawAmlSettingEnabled(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT));
  const auto savedFirst = RawAmlSettingInt(priority1, PRIORITY_DV, PRIORITY_VIVID);
  const auto savedSecond = RawAmlSettingInt(priority2, PRIORITY_DV, PRIORITY_VIVID);
  const int defaultFirst = hdr10PlusFirst ? PRIORITY_HDR10PLUS : PRIORITY_DV;
  const int defaultSecond = hdr10PlusFirst ? PRIORITY_DV : PRIORITY_HDR10PLUS;
  const int first = savedFirst.value_or(savedSecond == defaultFirst ? defaultSecond : defaultFirst);
  const int second = savedSecond && *savedSecond != first
                         ? *savedSecond
                         : (defaultFirst == first ? defaultSecond : defaultFirst);

  const int dvTarget = oldTarget(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
  const bool convertVivid = RawAmlSettingEnabled(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDRVIVID_CONVERT);
  const int pqTarget = convertVivid ? dvTarget : DOLBY_VISION_OUTPUT_MODE_BYPASS;
  const int hlgTarget =
      convertVivid ? oldTarget(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG)
                   : DOLBY_VISION_OUTPUT_MODE_BYPASS;
  const auto vividTarget = [](const char* id, int fallback)
  {
    const auto saved = RawAmlSettingInt(id, 0, AML_DYN_HDR_DISCARD_METADATA);
    return saved == LEGACY_VIVID_AUTO ? DOLBY_VISION_OUTPUT_MODE_BYPASS
                                     : saved.value_or(fallback);
  };

  CSettingsManager* manager = settings.GetSettingsManager();
  manager->BeginTransaction();
  const bool savedHdr10PlusDiscard =
      RawAmlSettingInt(hdr10plus, 0, AML_DYN_HDR_DISCARD_METADATA) == AML_DYN_HDR_DISCARD_METADATA;
  if (savedHdr10PlusDiscard)
    settings.SetInt(hdr10plus, AML_DYN_HDR_DISCARD_METADATA);
  else
    settings.SetInt(hdr10plus, convertHdr10Plus ? dvTarget : oldTarget(hdr10plus, true));
  settings.SetInt(vividPq, vividTarget(vividPq, pqTarget));
  settings.SetInt(vividHlg, vividTarget(vividHlg, hlgTarget));
  settings.SetInt(priority1, first);
  settings.SetInt(priority2, second);
  settings.SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_UNIFIED_MIGRATED, true);
  manager->EndTransaction();
  return true;
}
#endif
} // namespace

bool CSettings::Load(const std::string &file)
{
  CXBMCTinyXML xmlDoc;
  bool updated = false;
  const bool loadedFile = XFILE::CFile::Exists(file) && xmlDoc.LoadFile(file);
#if defined(HAS_LIBAMCODEC)
  aml_capture_raw_guisettings_xml(loadedFile ? xmlDoc.RootElement() : nullptr);
#endif
  if (!loadedFile || !Load(xmlDoc.RootElement(), updated))
  {
    CLog::Log(LOGERROR, "CSettings: unable to load settings from {}, creating new default settings",
              file);
    if (!Reset())
      return false;

    if (!Load(file))
      return false;
  }
  else
  {
    const uint64_t loadGeneration = GetSettingsManager()->GetLoadGeneration();
    const bool coreUpdated = updated;
#if defined(HAS_LIBAMCODEC)
    const bool prevV1Migrated = GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_MIGRATED);
    const bool nitsMigrated = aml_migrate_gui_luminance_nits_on_load(this);
    const bool vividReset = ResetExperimentalVividTargets(*this);
    const bool hdrMigrated = MigrateUnifiedDynamicHdr(*this);
    const bool amlMigrated = nitsMigrated || vividReset || hdrMigrated;
    aml_refresh_committed_display_profiles_from_settings(this);
#else
    const bool amlMigrated = false;
#endif
    // Bind one save of all migration values and markers to the profile just loaded.
    if (coreUpdated || amlMigrated)
    {
      ScopedExpectedSaveLoadGen guard(loadGeneration);
      const bool saved = Save(file);
      if (!saved && amlMigrated && GetSettingsManager()->GetLoadGeneration() == loadGeneration)
      {
#if defined(HAS_LIBAMCODEC)
        if (nitsMigrated)
        {
          SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_MIGRATED, prevV1Migrated);
          SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_NITS_V2_MIGRATED, false);
        }
        if (hdrMigrated)
          SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_UNIFIED_MIGRATED, false);
#endif
        CLog::Log(LOGWARNING,
                  "CSettings: failed to persist Amlogic migration to {}, keeping values for retry",
                  file);
      }
      if (coreUpdated)
        return saved;
    }
  }

  return true;
}

bool CSettings::Load(const TiXmlElement* root)
{
  bool updated = false;
  return Load(root, updated);
}

bool CSettings::Save()
{
  return SaveForProfileGeneration(GetSettingsManager()->GetLoadGeneration());
}

bool CSettings::SaveForProfileGeneration(uint64_t loadGeneration)
{
  const std::shared_ptr<CProfileManager> profileManager = CServiceBroker::GetSettingsComponent()->GetProfileManager();
  if (!profileManager || !IsLoaded() || GetSettingsManager()->GetLoadGeneration() != loadGeneration)
    return false;

  const std::string virtualFile = profileManager->GetSettingsFile();
  const std::string frozenNativeFile = CSpecialProtocol::TranslatePath(virtualFile);
  if (frozenNativeFile.empty() || !IsLoaded() ||
      GetSettingsManager()->GetLoadGeneration() != loadGeneration)
    return false;

  ScopedExpectedSaveLoadGen guard(loadGeneration);
  return Save(frozenNativeFile);
}

bool CSettings::Save(const std::string &file) const {
  // Serialize an immutable XML snapshot before acquiring the leaf file-write mutex so Save()
  // never holds a file/transaction lock while reading CSetting::m_critical (prevents deadlocks
  // with CNetworkServices::OnSettingChanging / WebServer stop and setting callbacks).
  // Bind each snapshot to a monotonic (stateVersion, saveSeq) pair and freeze the resolved
  // native path against initialLoadGen so a concurrent profile switch (remapping
  // special://profile/) can never direct the temp file or atomic replace into another profile.
  static std::atomic<uint64_t> s_saveSeq{0};
  const uint64_t initialLoadGen =
      tl_expectedSaveLoadGen.value_or(GetSettingsManager()->GetLoadGeneration());
  const std::string resolvedNative = CSpecialProtocol::TranslatePath(file);
  const std::string targetPath = resolvedNative.empty() ? file : resolvedNative;
  if (targetPath.empty() || GetSettingsManager()->GetLoadGeneration() != initialLoadGen)
    return false;

  CXBMCTinyXML xmlDoc;
  uint64_t snapVer = 0;
  uint64_t snapSeq = 0;
  uint64_t snapLoadGen = 0;
  bool stable = false;
  constexpr int kMaxSnapshotAttempts = 4;
  for (int attempt = 0; attempt < kMaxSnapshotAttempts; ++attempt)
  {
    xmlDoc.Clear();
    if (GetSettingsManager()->GetLoadGeneration() != initialLoadGen)
      return false;
    if (GetSettingsManager()->GetTransactionDepth() > 0)
      continue;
    const uint64_t verBefore = GetSettingsManager()->GetStateVersion();
    const uint64_t seq = s_saveSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!SaveValuesToXml(xmlDoc))
      return false;

    TiXmlElement* root = xmlDoc.RootElement();
    if (root == nullptr)
      return false;

    if (!Save(root))
      return false;

    snapVer = verBefore;
    snapSeq = seq;
    snapLoadGen = initialLoadGen;
    if (GetSettingsManager()->GetLoadGeneration() != initialLoadGen)
      return false;
    if (GetSettingsManager()->GetTransactionDepth() == 0 &&
        GetSettingsManager()->GetStateVersion() == verBefore)
    {
      stable = true;
      break;
    }
  }
  if (!stable)
  {
    if (GetSettingsManager()->GetLoadGeneration() != initialLoadGen)
      return false;
    CLog::Log(LOGWARNING,
              "CSettings: settings mutated or in multi-field transaction during Save({}), discarding unstable snapshot and deferring retry",
              targetPath);
    // Defer retry onto the app thread bound to the frozen native path and original profile
    // loadGeneration so a profile switch never writes into another profile's directory.
    struct DeferredSaveRetry
    {
      std::mutex mtx;
      bool scheduled{false};
      std::string file;
      uint64_t loadGen{0};
    };
    static DeferredSaveRetry s_retry;
    bool postNow = false;
    {
      std::lock_guard<std::mutex> lk(s_retry.mtx);
      if (GetSettingsManager()->GetLoadGeneration() != initialLoadGen)
        return false;
      s_retry.file = targetPath;
      s_retry.loadGen = initialLoadGen;
      if (!s_retry.scheduled)
      {
        s_retry.scheduled = true;
        postNow = true;
      }
    }
    if (postNow)
    {
      if (const auto messenger = CServiceBroker::GetAppMessenger())
      {
        static MESSAGING::ThreadMessageCallback cb{
            [](void*)
            {
              std::string retryFile;
              uint64_t retryLoadGen = 0;
              {
                std::lock_guard<std::mutex> lk(s_retry.mtx);
                s_retry.scheduled = false;
                retryFile = s_retry.file;
                retryLoadGen = s_retry.loadGen;
              }
              if (const auto sc = CServiceBroker::GetSettingsComponent())
                if (const auto s = sc->GetSettings())
                  if (s->GetSettingsManager()->GetLoadGeneration() == retryLoadGen)
                  {
                    ScopedExpectedSaveLoadGen guard(retryLoadGen);
                    s->Save(retryFile);
                  }
            },
            nullptr};
        messenger->PostMsg(TMSG_CALLBACK, -1, -1, &cb);
      }
      else
      {
        std::lock_guard<std::mutex> lk(s_retry.mtx);
        s_retry.scheduled = false;
      }
    }
    return false;
  }

  // Leaf lock: only serializes version-ordered temp-file write + atomic replacement on disk.
  static std::mutex s_saveFileMutex;
  static std::map<std::string, std::pair<uint64_t, uint64_t>> s_lastPersistedVer;
  std::lock_guard<std::mutex> fileLock(s_saveFileMutex);

  // Abort if profile switched / settings unloaded while waiting for the leaf file lock.
  if (GetSettingsManager()->GetLoadGeneration() != snapLoadGen)
    return false;

  const std::string& fileKey = targetPath;
  const std::pair<uint64_t, uint64_t> myStamp{snapVer, snapSeq};
  const auto itLast = s_lastPersistedVer.find(fileKey);
  if (itLast != s_lastPersistedVer.end() && myStamp <= itLast->second)
    return true;

  const std::string tmpFile = targetPath + ".tmp";
  if (!xmlDoc.SaveFile(tmpFile))
  {
    XFILE::CFile::Delete(tmpFile);
    return false;
  }
  if (GetSettingsManager()->GetLoadGeneration() != snapLoadGen)
  {
    XFILE::CFile::Delete(tmpFile);
    return false;
  }

  const CURL dstUrl(targetPath);
  bool replaced = false;
  if (dstUrl.GetProtocol().empty())
  {
#if defined(TARGET_WINDOWS)
    const std::wstring wTmp = CWIN32Util::ConvertPathToWin32Form(CURL(tmpFile));
    const std::wstring wDst = CWIN32Util::ConvertPathToWin32Form(dstUrl);
    replaced = !wTmp.empty() && !wDst.empty() &&
               (MoveFileExW(wTmp.c_str(), wDst.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0);
#else
    replaced = (::rename(tmpFile.c_str(), targetPath.c_str()) == 0);
#endif
  }
  else
  {
    replaced = XFILE::CFile::Rename(tmpFile, targetPath);
  }
  if (!replaced)
  {
    XFILE::CFile::Delete(tmpFile);
    return false;
  }
  s_lastPersistedVer[fileKey] = myStamp;
  return true;
}

bool CSettings::Save(TiXmlNode* root) const
{
  std::lock_guard lock(m_critical);

  // save any ISubSettings implementations
  for (const auto& subSetting : m_subSettings)
  {
    if (!subSetting->Save(root))
      return false;
  }

  return true;
}

bool CSettings::LoadSetting(const TiXmlNode *node, const std::string &settingId) const {
  return GetSettingsManager()->LoadSetting(node, settingId);
}

bool CSettings::GetBool(const std::string& id) const
{
  // Backward compatibility (skins use this setting)
  if (StringUtils::EqualsNoCase(id, "lookandfeel.enablemouse"))
    return CSettingsBase::GetBool(CSettings::SETTING_INPUT_ENABLEMOUSE);

  return CSettingsBase::GetBool(id);
}

void CSettings::Clear()
{
  std::lock_guard lock(m_critical);

  if (!m_initialized)
    return;

  GetSettingsManager()->Clear();

  for (auto& subSetting : m_subSettings)
    subSetting->Clear();

  m_initialized = false;
}

bool CSettings::Load(const TiXmlElement* root, bool& updated)
{
  if (root == nullptr)
    return false;

  if (!CSettingsBase::LoadValuesFromXml(root, updated))
    return false;

  GetSettingsManager()->BumpLoadGeneration();
  GetSettingsManager()->BumpStateVersion();
  return Load(static_cast<const TiXmlNode*>(root));
}

bool CSettings::Load(const TiXmlNode* settings)
{
  bool ok = true;

  std::lock_guard lock(m_critical);

  for (const auto& subSetting : m_subSettings)
    ok &= subSetting->Load(settings);

  return ok;
}

bool CSettings::Initialize(const std::string &file) const {
  CXBMCTinyXML xmlDoc;
  if (!xmlDoc.LoadFile(file.c_str()))
  {
    CLog::Log(LOGERROR, "CSettings: error loading settings definition from {}, Line {}\n{}", file,
              xmlDoc.ErrorRow(), xmlDoc.ErrorDesc());
    return false;
  }

  CLog::Log(LOGDEBUG, "CSettings: loaded settings definition from {}", file);

  return InitializeDefinitionsFromXml(xmlDoc);
}

bool CSettings::InitializeDefinitions()
{
  if (!Initialize(SETTINGS_XML_FOLDER "settings.xml"))
  {
    CLog::Log(LOGFATAL, "Unable to load settings definitions");
    return false;
  }
#if defined(TARGET_WINDOWS)
  if (CFile::Exists(SETTINGS_XML_FOLDER "windows.xml") && !Initialize(SETTINGS_XML_FOLDER "windows.xml"))
    CLog::Log(LOGFATAL, "Unable to load windows-specific settings definitions");
#if defined(TARGET_WINDOWS_DESKTOP)
  if (CFile::Exists(SETTINGS_XML_FOLDER "win32.xml") && !Initialize(SETTINGS_XML_FOLDER "win32.xml"))
    CLog::Log(LOGFATAL, "Unable to load win32-specific settings definitions");
#elif defined(TARGET_WINDOWS_STORE)
  if (CFile::Exists(SETTINGS_XML_FOLDER "win10.xml") && !Initialize(SETTINGS_XML_FOLDER "win10.xml"))
    CLog::Log(LOGFATAL, "Unable to load win10-specific settings definitions");
#endif
#elif defined(TARGET_ANDROID)
  if (CFile::Exists(SETTINGS_XML_FOLDER "android.xml") && !Initialize(SETTINGS_XML_FOLDER "android.xml"))
    CLog::Log(LOGFATAL, "Unable to load android-specific settings definitions");
#elif defined(TARGET_FREEBSD)
  if (CFile::Exists(SETTINGS_XML_FOLDER "freebsd.xml") && !Initialize(SETTINGS_XML_FOLDER "freebsd.xml"))
    CLog::Log(LOGFATAL, "Unable to load freebsd-specific settings definitions");
#elif defined(TARGET_LINUX)
  if (CFile::Exists(SETTINGS_XML_FOLDER "linux.xml") && !Initialize(SETTINGS_XML_FOLDER "linux.xml"))
    CLog::Log(LOGFATAL, "Unable to load linux-specific settings definitions");
#elif defined(TARGET_DARWIN)
  if (CFile::Exists(SETTINGS_XML_FOLDER "darwin.xml") && !Initialize(SETTINGS_XML_FOLDER "darwin.xml"))
    CLog::Log(LOGFATAL, "Unable to load darwin-specific settings definitions");
#if defined(TARGET_DARWIN_OSX)
  if (CFile::Exists(SETTINGS_XML_FOLDER "darwin_osx.xml") && !Initialize(SETTINGS_XML_FOLDER "darwin_osx.xml"))
    CLog::Log(LOGFATAL, "Unable to load osx-specific settings definitions");
#elif defined(TARGET_DARWIN_IOS)
  if (CFile::Exists(SETTINGS_XML_FOLDER "darwin_ios.xml") && !Initialize(SETTINGS_XML_FOLDER "darwin_ios.xml"))
    CLog::Log(LOGFATAL, "Unable to load ios-specific settings definitions");
#elif defined(TARGET_DARWIN_TVOS)
  if (CFile::Exists(SETTINGS_XML_FOLDER "darwin_tvos.xml") &&
      !Initialize(SETTINGS_XML_FOLDER "darwin_tvos.xml"))
    CLog::Log(LOGFATAL, "Unable to load tvos-specific settings definitions");
#endif
#endif

#if defined(PLATFORM_SETTINGS_FILE)
  if (CFile::Exists(SETTINGS_XML_FOLDER DEF_TO_STR_VALUE(PLATFORM_SETTINGS_FILE)) && !Initialize(SETTINGS_XML_FOLDER DEF_TO_STR_VALUE(PLATFORM_SETTINGS_FILE)))
    CLog::Log(LOGFATAL, "Unable to load platform-specific settings definitions ({})",
              DEF_TO_STR_VALUE(PLATFORM_SETTINGS_FILE));
#endif

  // load any custom visibility and default values before loading the special
  // appliance.xml so that appliances are able to overwrite even those values
  InitializeVisibility();
  InitializeDefaults();

  if (CFile::Exists(SETTINGS_XML_FOLDER "appliance.xml") && !Initialize(SETTINGS_XML_FOLDER "appliance.xml"))
    CLog::Log(LOGFATAL, "Unable to load appliance-specific settings definitions");

  return true;
}

void CSettings::InitializeSettingTypes()
{
  GetSettingsManager()->RegisterSettingType("addon", this);
  GetSettingsManager()->RegisterSettingType("date", this);
  GetSettingsManager()->RegisterSettingType("path", this);
  GetSettingsManager()->RegisterSettingType("time", this);
}

void CSettings::InitializeControls()
{
  GetSettingsManager()->RegisterSettingControl("toggle", this);
  GetSettingsManager()->RegisterSettingControl("spinner", this);
  GetSettingsManager()->RegisterSettingControl("edit", this);
  GetSettingsManager()->RegisterSettingControl("button", this);
  GetSettingsManager()->RegisterSettingControl("list", this);
  GetSettingsManager()->RegisterSettingControl("slider", this);
  GetSettingsManager()->RegisterSettingControl("range", this);
  GetSettingsManager()->RegisterSettingControl("title", this);
  GetSettingsManager()->RegisterSettingControl("colorbutton", this);
}

void CSettings::InitializeVisibility()
{
  // hide some settings if necessary
#if defined(TARGET_DARWIN_EMBEDDED)
  std::shared_ptr<CSettingString> timezonecountry = std::static_pointer_cast<CSettingString>(GetSettingsManager()->GetSetting(CSettings::SETTING_LOCALE_TIMEZONECOUNTRY));
  std::shared_ptr<CSettingString> timezone = std::static_pointer_cast<CSettingString>(GetSettingsManager()->GetSetting(CSettings::SETTING_LOCALE_TIMEZONE));

  timezonecountry->SetRequirementsMet(false);
  timezone->SetRequirementsMet(false);
#endif
}

void CSettings::InitializeDefaults()
{
  // set some default values if necessary
#if defined(TARGET_POSIX)
  std::shared_ptr<CSettingString> timezonecountry = std::static_pointer_cast<CSettingString>(GetSettingsManager()->GetSetting(CSettings::SETTING_LOCALE_TIMEZONECOUNTRY));
  std::shared_ptr<CSettingString> timezone = std::static_pointer_cast<CSettingString>(GetSettingsManager()->GetSetting(CSettings::SETTING_LOCALE_TIMEZONE));

  if (timezonecountry->IsVisible())
    timezonecountry->SetDefault(g_timezone.GetCountryByTimezone(g_timezone.GetOSConfiguredTimezone()));
  if (timezone->IsVisible())
    timezone->SetDefault(g_timezone.GetOSConfiguredTimezone());
#endif // defined(TARGET_POSIX)

#if defined(TARGET_WINDOWS)
  // We prefer a fake fullscreen mode (window covering the screen rather than dedicated fullscreen)
  // as it works nicer with switching to other applications. However on some systems vsync is broken
  // when we do this (eg non-Aero on ATI in particular) and on others (AppleTV) we can't get XBMC to
  // the front
  if (g_sysinfo.IsAeroDisabled())
  {
    auto setting = GetSettingsManager()->GetSetting(CSettings::SETTING_VIDEOSCREEN_FAKEFULLSCREEN);
    if (!setting)
      CLog::Log(LOGERROR, "Failed to load setting for: {}",
                CSettings::SETTING_VIDEOSCREEN_FAKEFULLSCREEN);
    else
      std::static_pointer_cast<CSettingBool>(setting)->SetDefault(false);
  }
#endif

  if (CServiceBroker::GetAppParams()->IsStandAlone())
  {
    auto setting =
        GetSettingsManager()->GetSetting(CSettings::SETTING_POWERMANAGEMENT_SHUTDOWNSTATE);
    if (!setting)
      CLog::Log(LOGERROR, "Failed to load setting for: {}",
                CSettings::SETTING_POWERMANAGEMENT_SHUTDOWNSTATE);
    else
      std::static_pointer_cast<CSettingInt>(setting)->SetDefault(POWERSTATE_SHUTDOWN);
  }

  // Initialize deviceUUID if not already set, used in zeroconf advertisements.
  std::shared_ptr<CSettingString> deviceUUID = std::static_pointer_cast<CSettingString>(GetSettingsManager()->GetSetting(CSettings::SETTING_SERVICES_DEVICEUUID));
  if (deviceUUID->GetValue().empty())
  {
    const std::string& uuid = StringUtils::CreateUUID();
    auto setting = GetSettingsManager()->GetSetting(CSettings::SETTING_SERVICES_DEVICEUUID);
    if (!setting)
      CLog::Log(LOGERROR, "Failed to load setting for: {}", CSettings::SETTING_SERVICES_DEVICEUUID);
    else
      std::static_pointer_cast<CSettingString>(setting)->SetValue(uuid);
  }
}

void CSettings::InitializeOptionFillers()
{
  // register setting option fillers
#ifdef HAS_OPTICAL_DRIVE
  GetSettingsManager()->RegisterSettingOptionsFiller("audiocdactions", MEDIA_DETECT::CAutorun::SettingOptionAudioCdActionsFiller);
#endif
  GetSettingsManager()->RegisterSettingOptionsFiller("charsets", CCharsetConverter::SettingOptionsCharsetsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("fonts", GUIFontManager::SettingOptionsFontsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller(
      "subtitlesfonts", SUBTITLES::CSubtitlesSettings::SettingOptionsSubtitleFontsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("languagenames", CLangInfo::SettingOptionsLanguageNamesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("refreshchangedelays", CDisplaySettings::SettingOptionsRefreshChangeDelaysFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("refreshrates", CDisplaySettings::SettingOptionsRefreshRatesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("regions", CLangInfo::SettingOptionsRegionsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("shortdateformats", CLangInfo::SettingOptionsShortDateFormatsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("longdateformats", CLangInfo::SettingOptionsLongDateFormatsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("timeformats", CLangInfo::SettingOptionsTimeFormatsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("24hourclockformats", CLangInfo::SettingOptions24HourClockFormatsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("speedunits", CLangInfo::SettingOptionsSpeedUnitsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("temperatureunits", CLangInfo::SettingOptionsTemperatureUnitsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("rendermethods", CBaseRenderer::SettingOptionsRenderMethodsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("modes", CDisplaySettings::SettingOptionsModesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("resolutions", CDisplaySettings::SettingOptionsResolutionsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("screens", CDisplaySettings::SettingOptionsDispModeFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("stereoscopicmodes", CDisplaySettings::SettingOptionsStereoscopicModesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("preferedstereoscopicviewmodes", CDisplaySettings::SettingOptionsPreferredStereoscopicViewModesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("monitors", CDisplaySettings::SettingOptionsMonitorsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("cmsmodes", CDisplaySettings::SettingOptionsCmsModesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("cmswhitepoints", CDisplaySettings::SettingOptionsCmsWhitepointsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("cmsprimaries", CDisplaySettings::SettingOptionsCmsPrimariesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("cmsgammamodes", CDisplaySettings::SettingOptionsCmsGammaModesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("videoseeksteps", CSeekHandler::SettingOptionsSeekStepsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("startupwindows", ADDON::CSkinInfo::SettingOptionsStartupWindowsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("audiostreamlanguages", CLangInfo::SettingOptionsAudioStreamLanguagesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("subtitlestreamlanguages", CLangInfo::SettingOptionsSubtitleStreamLanguagesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("subtitledownloadlanguages", CLangInfo::SettingOptionsSubtitleDownloadlanguagesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("iso6391languages", CLangInfo::SettingOptionsISO6391LanguagesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("skincolors", ADDON::CSkinInfo::SettingOptionsSkinColorsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("skinfonts", ADDON::CSkinInfo::SettingOptionsSkinFontsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("skinthemes", ADDON::CSkinInfo::SettingOptionsSkinThemesFiller);
#ifdef TARGET_LINUX
  GetSettingsManager()->RegisterSettingOptionsFiller("timezonecountries", CPosixTimezone::SettingOptionsTimezoneCountriesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller("timezones", CPosixTimezone::SettingOptionsTimezonesFiller);
#endif
  GetSettingsManager()->RegisterSettingOptionsFiller(
      "keyboardlayouts", KEYBOARD::CKeyboardLayoutManager::SettingOptionsKeyboardLayoutsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller(
      "filechunksizes", CServicesSettings::SettingOptionsChunkSizesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller(
      "filecachebuffermodes", CServicesSettings::SettingOptionsBufferModesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller(
      "filecachememorysizes", CServicesSettings::SettingOptionsMemorySizesFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller(
      "filecachereadfactors", CServicesSettings::SettingOptionsReadFactorsFiller);
  GetSettingsManager()->RegisterSettingOptionsFiller(
      "filecachechunksizes", CServicesSettings::SettingOptionsCacheChunkSizesFiller);
}

void CSettings::UninitializeOptionFillers()
{
  GetSettingsManager()->UnregisterSettingOptionsFiller("audiocdactions");
  GetSettingsManager()->UnregisterSettingOptionsFiller("audiocdencoders");
  GetSettingsManager()->UnregisterSettingOptionsFiller("charsets");
  GetSettingsManager()->UnregisterSettingOptionsFiller("fontheights");
  GetSettingsManager()->UnregisterSettingOptionsFiller("fonts");
  GetSettingsManager()->UnregisterSettingOptionsFiller("subtitlesfonts");
  GetSettingsManager()->UnregisterSettingOptionsFiller("languagenames");
  GetSettingsManager()->UnregisterSettingOptionsFiller("refreshchangedelays");
  GetSettingsManager()->UnregisterSettingOptionsFiller("refreshrates");
  GetSettingsManager()->UnregisterSettingOptionsFiller("regions");
  GetSettingsManager()->UnregisterSettingOptionsFiller("shortdateformats");
  GetSettingsManager()->UnregisterSettingOptionsFiller("longdateformats");
  GetSettingsManager()->UnregisterSettingOptionsFiller("timeformats");
  GetSettingsManager()->UnregisterSettingOptionsFiller("24hourclockformats");
  GetSettingsManager()->UnregisterSettingOptionsFiller("speedunits");
  GetSettingsManager()->UnregisterSettingOptionsFiller("temperatureunits");
  GetSettingsManager()->UnregisterSettingOptionsFiller("rendermethods");
  GetSettingsManager()->UnregisterSettingOptionsFiller("resolutions");
  GetSettingsManager()->UnregisterSettingOptionsFiller("screens");
  GetSettingsManager()->UnregisterSettingOptionsFiller("stereoscopicmodes");
  GetSettingsManager()->UnregisterSettingOptionsFiller("preferedstereoscopicviewmodes");
  GetSettingsManager()->UnregisterSettingOptionsFiller("monitors");
  GetSettingsManager()->UnregisterSettingOptionsFiller("cmsmodes");
  GetSettingsManager()->UnregisterSettingOptionsFiller("cmswhitepoints");
  GetSettingsManager()->UnregisterSettingOptionsFiller("cmsprimaries");
  GetSettingsManager()->UnregisterSettingOptionsFiller("cmsgammamodes");
  GetSettingsManager()->UnregisterSettingOptionsFiller("videoseeksteps");
  GetSettingsManager()->UnregisterSettingOptionsFiller("shutdownstates");
  GetSettingsManager()->UnregisterSettingOptionsFiller("startupwindows");
  GetSettingsManager()->UnregisterSettingOptionsFiller("audiostreamlanguages");
  GetSettingsManager()->UnregisterSettingOptionsFiller("subtitlestreamlanguages");
  GetSettingsManager()->UnregisterSettingOptionsFiller("subtitledownloadlanguages");
  GetSettingsManager()->UnregisterSettingOptionsFiller("iso6391languages");
  GetSettingsManager()->UnregisterSettingOptionsFiller("skincolors");
  GetSettingsManager()->UnregisterSettingOptionsFiller("skinfonts");
  GetSettingsManager()->UnregisterSettingOptionsFiller("skinthemes");
#if defined(TARGET_LINUX)
  GetSettingsManager()->UnregisterSettingOptionsFiller("timezonecountries");
  GetSettingsManager()->UnregisterSettingOptionsFiller("timezones");
#endif // defined(TARGET_LINUX)
  GetSettingsManager()->UnregisterSettingOptionsFiller("verticalsyncs");
  GetSettingsManager()->UnregisterSettingOptionsFiller("keyboardlayouts");
  GetSettingsManager()->UnregisterSettingOptionsFiller("filechunksizes");
  GetSettingsManager()->UnregisterSettingOptionsFiller("filecachebuffermodes");
  GetSettingsManager()->UnregisterSettingOptionsFiller("filecachememorysizes");
  GetSettingsManager()->UnregisterSettingOptionsFiller("filecachereadfactors");
  GetSettingsManager()->UnregisterSettingOptionsFiller("filecachechunksizes");
}

void CSettings::InitializeConditions()
{
  CSettingConditions::Initialize();

  // add basic conditions
  const std::set<std::string> &simpleConditions = CSettingConditions::GetSimpleConditions();
  for (auto itCondition = simpleConditions.begin(); itCondition != simpleConditions.end(); ++itCondition)
    GetSettingsManager()->AddCondition(*itCondition);

  // add more complex conditions
  const std::map<std::string, SettingConditionCheck> &complexConditions = CSettingConditions::GetComplexConditions();
  for (auto itCondition = complexConditions.begin(); itCondition != complexConditions.end(); ++itCondition)
    GetSettingsManager()->AddDynamicCondition(itCondition->first, itCondition->second);
}

void CSettings::UninitializeConditions()
{
  CSettingConditions::Deinitialize();
}

void CSettings::InitializeISettingsHandlers()
{
  // register ISettingsHandler implementations
  // The order of these matters! Handlers are processed in the order they were registered.
  GetSettingsManager()->RegisterSettingsHandler(&CMediaSourceSettings::GetInstance());
#ifdef HAS_UPNP
  GetSettingsManager()->RegisterSettingsHandler(&CUPnPSettings::GetInstance());
#endif
  GetSettingsManager()->RegisterSettingsHandler(&CWakeOnAccess::GetInstance());
  GetSettingsManager()->RegisterSettingsHandler(&CRssManager::GetInstance());
  GetSettingsManager()->RegisterSettingsHandler(&g_langInfo);
#if defined(TARGET_LINUX) && !defined(TARGET_ANDROID) && !defined(__UCLIBC__)
  GetSettingsManager()->RegisterSettingsHandler(&g_timezone);
#endif
  GetSettingsManager()->RegisterSettingsHandler(&CMediaSettings::GetInstance());
}

void CSettings::UninitializeISettingsHandlers()
{
  // unregister ISettingsHandler implementations
  GetSettingsManager()->UnregisterSettingsHandler(&CMediaSettings::GetInstance());
#if defined(TARGET_LINUX)
  GetSettingsManager()->UnregisterSettingsHandler(&g_timezone);
#endif // defined(TARGET_LINUX)
  GetSettingsManager()->UnregisterSettingsHandler(&g_langInfo);
  GetSettingsManager()->UnregisterSettingsHandler(&CRssManager::GetInstance());
  GetSettingsManager()->UnregisterSettingsHandler(&CWakeOnAccess::GetInstance());
#ifdef HAS_UPNP
  GetSettingsManager()->UnregisterSettingsHandler(&CUPnPSettings::GetInstance());
#endif
  GetSettingsManager()->UnregisterSettingsHandler(&CMediaSourceSettings::GetInstance());
}

void CSettings::InitializeISubSettings()
{
  // register ISubSettings implementations
  RegisterSubSettings(&CDisplaySettings::GetInstance());
  RegisterSubSettings(&CMediaSettings::GetInstance());
  RegisterSubSettings(&CSkinSettings::GetInstance());
  RegisterSubSettings(&g_sysinfo);
  RegisterSubSettings(&CViewStateSettings::GetInstance());
}

void CSettings::UninitializeISubSettings()
{
  // unregister ISubSettings implementations
  UnregisterSubSettings(&CDisplaySettings::GetInstance());
  UnregisterSubSettings(&CMediaSettings::GetInstance());
  UnregisterSubSettings(&CSkinSettings::GetInstance());
  UnregisterSubSettings(&g_sysinfo);
  UnregisterSubSettings(&CViewStateSettings::GetInstance());
}

void CSettings::InitializeISettingCallbacks()
{
  // register any ISettingCallback implementations
  std::set<std::string> settingSet;
  settingSet.insert(CSettings::SETTING_MUSICLIBRARY_CLEANUP);
  settingSet.insert(CSettings::SETTING_MUSICLIBRARY_EXPORT);
  settingSet.insert(CSettings::SETTING_MUSICLIBRARY_IMPORT);
  settingSet.insert(CSettings::SETTING_MUSICFILES_TRACKFORMAT);
  settingSet.insert(CSettings::SETTING_VIDEOLIBRARY_FLATTENTVSHOWS);
  settingSet.insert(CSettings::SETTING_VIDEOLIBRARY_GROUPMOVIESETS);
  settingSet.insert(CSettings::SETTING_VIDEOLIBRARY_CLEANUP);
  settingSet.insert(CSettings::SETTING_VIDEOLIBRARY_IMPORT);
  settingSet.insert(CSettings::SETTING_VIDEOLIBRARY_EXPORT);
  settingSet.insert(CSettings::SETTING_VIDEOLIBRARY_SHOWUNWATCHEDPLOTS);
  GetSettingsManager()->RegisterCallback(&CMediaSettings::GetInstance(), settingSet);

  settingSet.clear();
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_SCREEN);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_RESOLUTION);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_SCREENMODE);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS);
  settingSet.insert(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_MONITOR);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_PREFEREDSTEREOSCOPICMODE);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_3DLUT);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_DISPLAYPROFILE);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_BLANKDISPLAYS);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_WHITELIST);
  settingSet.insert(CSettings::SETTING_VIDEOSCREEN_10BITSURFACES);
  GetSettingsManager()->RegisterCallback(&CDisplaySettings::GetInstance(), settingSet);

  settingSet.clear();
  settingSet.insert(CSettings::SETTING_SUBTITLES_CHARSET);
  settingSet.insert(CSettings::SETTING_LOCALE_CHARSET);
  GetSettingsManager()->RegisterCallback(&g_charsetConverter, settingSet);

  settingSet.clear();
  settingSet.insert(CSettings::SETTING_LOCALE_AUDIOLANGUAGE);
  settingSet.insert(CSettings::SETTING_LOCALE_SUBTITLELANGUAGE);
  settingSet.insert(CSettings::SETTING_LOCALE_LANGUAGE);
  settingSet.insert(CSettings::SETTING_LOCALE_COUNTRY);
  settingSet.insert(CSettings::SETTING_LOCALE_SHORTDATEFORMAT);
  settingSet.insert(CSettings::SETTING_LOCALE_LONGDATEFORMAT);
  settingSet.insert(CSettings::SETTING_LOCALE_TIMEFORMAT);
  settingSet.insert(CSettings::SETTING_LOCALE_USE24HOURCLOCK);
  settingSet.insert(CSettings::SETTING_LOCALE_TEMPERATUREUNIT);
  settingSet.insert(CSettings::SETTING_LOCALE_SPEEDUNIT);
  GetSettingsManager()->RegisterCallback(&g_langInfo, settingSet);

  settingSet.clear();
  settingSet.insert(CSettings::SETTING_MASTERLOCK_LOCKCODE);
  GetSettingsManager()->RegisterCallback(&g_passwordManager, settingSet);

  settingSet.clear();
  settingSet.insert(CSettings::SETTING_LOOKANDFEEL_RSSEDIT);
  GetSettingsManager()->RegisterCallback(&CRssManager::GetInstance(), settingSet);

#if defined(TARGET_LINUX)
  settingSet.clear();
  settingSet.insert(CSettings::SETTING_LOCALE_TIMEZONE);
  settingSet.insert(CSettings::SETTING_LOCALE_TIMEZONECOUNTRY);
  GetSettingsManager()->RegisterCallback(&g_timezone, settingSet);
#endif

#if defined(TARGET_DARWIN_OSX) and defined(HAS_XBMCHELPER)
  settingSet.clear();
  settingSet.insert(CSettings::SETTING_INPUT_APPLEREMOTEMODE);
  settingSet.insert(CSettings::SETTING_INPUT_APPLEREMOTEALWAYSON);
  GetSettingsManager()->RegisterCallback(&XBMCHelper::GetInstance(), settingSet);
#endif

#if defined(TARGET_DARWIN_TVOS)
  settingSet.clear();
  settingSet.insert(CSettings::SETTING_INPUT_SIRIREMOTEIDLETIMERENABLED);
  settingSet.insert(CSettings::SETTING_INPUT_SIRIREMOTEIDLETIME);
  settingSet.insert(CSettings::SETTING_INPUT_SIRIREMOTEHORIZONTALSENSITIVITY);
  settingSet.insert(CSettings::SETTING_INPUT_SIRIREMOTEVERTICALSENSITIVITY);
  GetSettingsManager()->RegisterCallback(&CTVOSInputSettings::GetInstance(), settingSet);
#endif

  settingSet.clear();
  settingSet.insert(CSettings::SETTING_ADDONS_SHOW_RUNNING);
  settingSet.insert(CSettings::SETTING_ADDONS_MANAGE_DEPENDENCIES);
  settingSet.insert(CSettings::SETTING_ADDONS_REMOVE_ORPHANED_DEPENDENCIES);
  settingSet.insert(CSettings::SETTING_ADDONS_ALLOW_UNKNOWN_SOURCES);
  GetSettingsManager()->RegisterCallback(&ADDON::CAddonSystemSettings::GetInstance(), settingSet);

  settingSet.clear();
  settingSet.insert(CSettings::SETTING_POWERMANAGEMENT_WAKEONACCESS);
  GetSettingsManager()->RegisterCallback(&CWakeOnAccess::GetInstance(), settingSet);

#ifdef HAVE_LIBBLURAY
  settingSet.clear();
  settingSet.insert(CSettings::SETTING_DISC_PLAYBACK);
  GetSettingsManager()->RegisterCallback(&CDiscSettings::GetInstance(), settingSet);
#endif
}

void CSettings::UninitializeISettingCallbacks()
{
  GetSettingsManager()->UnregisterCallback(&CMediaSettings::GetInstance());
  GetSettingsManager()->UnregisterCallback(&CDisplaySettings::GetInstance());
  GetSettingsManager()->UnregisterCallback(&g_charsetConverter);
  GetSettingsManager()->UnregisterCallback(&g_langInfo);
  GetSettingsManager()->UnregisterCallback(&g_passwordManager);
  GetSettingsManager()->UnregisterCallback(&CRssManager::GetInstance());
#if defined(TARGET_LINUX)
  GetSettingsManager()->UnregisterCallback(&g_timezone);
#endif // defined(TARGET_LINUX)
#if defined(TARGET_DARWIN_OSX) and defined(HAS_XBMCHELPER)
  GetSettingsManager()->UnregisterCallback(&XBMCHelper::GetInstance());
#endif
  GetSettingsManager()->UnregisterCallback(&CWakeOnAccess::GetInstance());
#ifdef HAVE_LIBBLURAY
  GetSettingsManager()->UnregisterCallback(&CDiscSettings::GetInstance());
#endif
}

bool CSettings::Reset()
{
  const std::shared_ptr<CProfileManager> profileManager = CServiceBroker::GetSettingsComponent()->GetProfileManager();

  const std::string settingsFile = profileManager->GetSettingsFile();

  // try to delete the settings file
  if (XFILE::CFile::Exists(settingsFile, false) && !XFILE::CFile::Delete(settingsFile))
    CLog::Log(LOGWARNING, "Unable to delete old settings file at {}", settingsFile);

  // unload any loaded settings
  Unload();

  // try to save the default settings
  if (!Save(settingsFile))
  {
    CLog::Log(LOGWARNING, "Failed to save the default settings to {}", settingsFile);
    return false;
  }

  return true;
}

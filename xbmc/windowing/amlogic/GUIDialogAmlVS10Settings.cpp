/*
 *  Copyright (C) 2026 Team CoreELEC / avdvplus
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "GUIDialogAmlVS10Settings.h"

#include "ServiceBroker.h"
#include "addons/Skin.h"
#include "filesystem/File.h"
#include "guilib/GUIButtonControl.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIControlGroupList.h"
#include "guilib/GUIMessage.h"
#include "guilib/GUIRadioButtonControl.h"
#include "guilib/GUISettingsSliderControl.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "guilib/WindowIDs.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingsManager.h"
#include "settings/windows/GUIControlSettings.h"
#include "utils/AMLUtils.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace
{
constexpr int CONTROL_CATEGORY_LIST_ID = 3;
constexpr int CONTROL_SETTINGS_LIST_ID = 5;
constexpr int CONTROL_TEMPLATE_BUTTON = 7;
constexpr int CONTROL_TEMPLATE_RADIO = 8;
constexpr int CONTROL_TEMPLATE_CATEGORY_BUTTON = 10;
constexpr int CONTROL_TEMPLATE_SLIDER = 13;
constexpr int CONTROL_BTN_LEVELS = 20;

constexpr const char* ID_VS10_SDR8 = "aml.vs10.sdr8";
constexpr const char* ID_VS10_SDR10 = "aml.vs10.sdr10";
constexpr const char* ID_VS10_HDR10 = "aml.vs10.hdr10";
constexpr const char* ID_VS10_HDR10_DYNAMIC_L1 = "aml.vs10.hdr10.dynamicl1";
constexpr const char* ID_VS10_HDR10PLUS = "aml.vs10.hdr10plus";
constexpr const char* ID_VS10_HDRHLG = "aml.vs10.hdrhlg";
constexpr const char* ID_VS10_DV = "aml.vs10.dv";
constexpr const char* ID_VS10_SDR_BOOST = "aml.vs10.sdr.boost";
constexpr const char* ID_VS10_SDR_MAX = "aml.vs10.sdr.max";

IntegerSettingOptions ToIntOptions(const std::vector<std::pair<std::string, int>>& pairs)
{
  IntegerSettingOptions opts;
  opts.reserve(pairs.size());
  for (const auto& [label, val] : pairs)
    opts.emplace_back(label, val);
  return opts;
}
} // namespace

CGUIDialogAmlVS10Settings::CGUIDialogAmlVS10Settings()
  : CGUIDialogSettingsManualBase(WINDOW_DIALOG_AML_VS10, "DialogAddonSettings.xml")
{
}

bool CGUIDialogAmlVS10Settings::Show()
{
  auto* dialog = CServiceBroker::GetGUI()->GetWindowManager().GetWindow<CGUIDialogAmlVS10Settings>(
      WINDOW_DIALOG_AML_VS10);
  if (!dialog)
    return false;

  dialog->Open();
  return dialog->IsConfirmed();
}

void CGUIDialogAmlVS10Settings::AllocResources(bool forceLoad /*= false*/)
{
  const std::string curSkinId = g_SkinInfo ? g_SkinInfo->ID() : "";
  const bool skinChanged = (!curSkinId.empty() && curSkinId != m_loadedSkinId);
  const bool willLoad =
      forceLoad || skinChanged || NeedLoad() || (m_loadType == LOAD_EVERY_TIME);
  const int savedWindowId = GetID();

  if (willLoad)
  {
    std::string targetXml = "DialogSettings.xml";
    if (g_SkinInfo)
    {
      RESOLUTION_INFO res;
      const std::string addonPath = g_SkinInfo->GetSkinPath("DialogAddonSettings.xml", &res);
      const std::string addonPathLower = g_SkinInfo->GetSkinPath("dialogaddonsettings.xml", &res);
      if ((!addonPath.empty() && XFILE::CFile::Exists(addonPath)) ||
          (!addonPathLower.empty() && XFILE::CFile::Exists(addonPathLower)))
      {
        targetXml = "DialogAddonSettings.xml";
      }
    }
    SetProperty("xmlfile", targetXml);
    if (skinChanged && m_windowLoaded)
      FreeResources(true);
  }

  CGUIDialogSettingsManualBase::AllocResources(forceLoad || skinChanged);

  if (willLoad && GetProperty("xmlfile").asString() == "DialogAddonSettings.xml")
  {
    const bool invalidCategoryPair =
        dynamic_cast<CGUIButtonControl*>(GetControl(CONTROL_TEMPLATE_CATEGORY_BUTTON)) != nullptr &&
        dynamic_cast<CGUIControlGroupList*>(GetControl(CONTROL_CATEGORY_LIST_ID)) == nullptr;
    const bool missingRequired =
        !m_windowLoaded || invalidCategoryPair ||
        dynamic_cast<CGUIControlGroupList*>(GetControl(CONTROL_SETTINGS_LIST_ID)) == nullptr ||
        GetControl(CONTROL_SETTINGS_DESCRIPTION) == nullptr ||
        dynamic_cast<CGUIButtonControl*>(GetControl(CONTROL_TEMPLATE_BUTTON)) == nullptr ||
        dynamic_cast<CGUIRadioButtonControl*>(GetControl(CONTROL_TEMPLATE_RADIO)) == nullptr ||
        dynamic_cast<CGUISettingsSliderControl*>(GetControl(CONTROL_TEMPLATE_SLIDER)) == nullptr ||
        GetControl(CONTROL_SETTINGS_OKAY_BUTTON) == nullptr ||
        GetControl(CONTROL_SETTINGS_CANCEL_BUTTON) == nullptr;
    if (missingRequired)
    {
      if (GetID() == WINDOW_INVALID)
        SetID(savedWindowId);
      FreeResources(true);
      SetProperty("xmlfile", "DialogSettings.xml");
      CGUIDialogSettingsManualBase::AllocResources(true);
    }
  }

  if (m_windowLoaded && !curSkinId.empty())
    m_loadedSkinId = curSkinId;
}

bool CGUIDialogAmlVS10Settings::OnMessage(CGUIMessage& message)
{
  switch (message.GetMessage())
  {
    case GUI_MSG_CLICKED:
    {
      const int sender = message.GetSenderId();
      if ((sender == CONTROL_SETTINGS_CUSTOM_BUTTON || sender == CONTROL_BTN_LEVELS) &&
          (message.GetControlId() == 0 || HasID(message.GetControlId()) ||
           message.GetControlId() == sender))
      {
        return true;
      }
      break;
    }

    case GUI_MSG_FOCUSED:
    {
      const bool handled = CGUIDialogSettingsManualBase::OnMessage(message);
      const int focused = GetFocusedControlID();
      const bool isCategory =
          focused >= CONTROL_SETTINGS_START_BUTTONS &&
          focused < static_cast<int>(CONTROL_SETTINGS_START_BUTTONS + m_categories.size());
      const bool isSetting =
          focused >= CONTROL_SETTINGS_START_CONTROL &&
          focused < static_cast<int>(CONTROL_SETTINGS_START_CONTROL + m_settingControls.size());
      if (!isCategory && !isSetting)
      {
        SetDescription("");
      }
      else if (isSetting)
      {
        const auto ctrl = GetSettingControl(focused);
        const auto setting = ctrl ? ctrl->GetSetting() : nullptr;
        if (!setting || setting->GetHelp() < 0)
          SetDescription("");
      }
      return handled;
    }

    default:
      break;
  }

  return CGUIDialogSettingsManualBase::OnMessage(message);
}

void CGUIDialogAmlVS10Settings::OnInitWindow()
{
  if (const auto s = CServiceBroker::GetSettingsComponent()->GetSettings())
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    m_loadGeneration = s->GetSettingsManager()->GetLoadGeneration();
    m_sdr8 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
    m_sdr10 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);
    m_hdr10 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
    m_hdr10DynamicL1 = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1);
    m_hdr10plus = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
    m_hdrhlg = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
    m_dv = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
    m_sdrBoost = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST);
    m_sdrSrcMaxNits = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS);
  }
  m_initSdr8 = m_sdr8;
  m_initSdr10 = m_sdr10;
  m_initHdr10 = m_hdr10;
  m_initHdr10DynamicL1 = m_hdr10DynamicL1;
  m_initHdr10plus = m_hdr10plus;
  m_initHdrhlg = m_hdrhlg;
  m_initDv = m_dv;
  m_initSdrBoost = m_sdrBoost;
  m_initSdrSrcMaxNits = m_sdrSrcMaxNits;
  m_wasReset = false;
  CGUIDialogSettingsManualBase::OnInitWindow();

  // Move initial focus past the single category column onto the first active setting
  // so skins like Arctic Fuse 3 don't trap focus on category list 3 and help text appears immediately.
  if (m_categories.size() <= 1)
  {
    for (const auto& ctrl : m_settingControls)
    {
      if (!ctrl || !ctrl->GetControl())
        continue;
      if (ctrl->GetSetting() && ctrl->GetSetting()->GetId() == SETTINGS_RESET_SETTING_ID)
        continue;
      if (ctrl->GetControl()->IsVisible() && !ctrl->GetControl()->IsDisabled() &&
          ctrl->GetControl()->CanFocus())
      {
        SET_CONTROL_FOCUS(ctrl->GetID(), 0);
        break;
      }
    }
  }
}

void CGUIDialogAmlVS10Settings::SetupView()
{
  CGUIDialogSettingsManualBase::SetupView();
  SetHeading(69402);
  SET_CONTROL_HIDDEN(CONTROL_BTN_LEVELS);
  CONTROL_DISABLE(CONTROL_BTN_LEVELS);
  SET_CONTROL_HIDDEN(CONTROL_SETTINGS_CUSTOM_BUTTON);
  CONTROL_DISABLE(CONTROL_SETTINGS_CUSTOM_BUTTON);
  SET_CONTROL_LABEL(CONTROL_SETTINGS_OKAY_BUTTON, 186);
  SET_CONTROL_LABEL(CONTROL_SETTINGS_CANCEL_BUTTON, 222);
}

void CGUIDialogAmlVS10Settings::InitializeSettings()
{
  CGUIDialogSettingsManualBase::InitializeSettings();

  const auto category = AddCategory("amlvs10", 69402, 69412);
  if (!category)
    return;

  const auto groupMap = AddGroup(category, 69455);
  if (!groupMap)
    return;

  const auto s = CServiceBroker::GetSettingsComponent()->GetSettings();
  const bool hdr10PlusLocked =
      s && s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT) &&
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY) == 0;

  auto addMapList = [&](const char* id, int label, int help, const std::string& settingKey,
                        int& val, bool enabled) {
    std::vector<std::pair<std::string, int>> opts;
    aml_dv_fill_vs10_options(settingKey, opts, val);
    if (opts.empty())
      opts.emplace_back(g_localizeStrings.Get(60063), DOLBY_VISION_OUTPUT_MODE_BYPASS);
    if (auto sp = AddList(groupMap, id, label, SettingLevel::Basic, val, ToIntOptions(opts), label))
    {
      sp->SetHelp(help);
      sp->SetEnabled(enabled);
    }
  };

  addMapList(ID_VS10_SDR8, 60051, 60052, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8, m_sdr8, true);
  addMapList(ID_VS10_SDR10, 60053, 60054, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10, m_sdr10, true);
  addMapList(ID_VS10_HDR10, 60055, 60056, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, m_hdr10, true);
  addMapList(ID_VS10_HDR10PLUS, 60057, 60058, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS, m_hdr10plus, !hdr10PlusLocked);
  addMapList(ID_VS10_HDRHLG, 60059, 60060, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, m_hdrhlg, true);
  addMapList(ID_VS10_DV, 60061, 60062, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV, m_dv, true);

  if (auto l1Toggle = AddToggle(groupMap, ID_VS10_HDR10_DYNAMIC_L1, 69476,
                                SettingLevel::Basic, m_hdr10DynamicL1))
  {
    l1Toggle->SetHelp(69477);
  }

  const auto groupBoost = AddGroup(category, 69456);
  if (!groupBoost)
    return;

  TranslatableIntegerSettingOptions boostOpts = {
      {60640, 0},
      {60641, 1},
      {60642, 2},
  };
  if (auto boostList = AddList(groupBoost, ID_VS10_SDR_BOOST, 60638, SettingLevel::Basic,
                               m_sdrBoost, boostOpts, 60638))
  {
    boostList->SetHelp(60639);
  }

  // Keep resident and toggle visibility in-place to avoid destroying active controls during OnClick.
  if (auto maxSlider = AddSlider(groupBoost, ID_VS10_SDR_MAX, 60632, SettingLevel::Basic,
                                 std::clamp(m_sdrSrcMaxNits, 100, 4000),
                                 "{:d} nit", 100, 100, 4000, 60632))
  {
    maxSlider->SetHelp(60633);
    maxSlider->SetVisible(m_sdrBoost == 2);
  }
}

void CGUIDialogAmlVS10Settings::SyncControlsFromState()
{
  m_syncingControls = true;
  auto setInt = [&](const char* id, int val) {
    if (auto sp = std::dynamic_pointer_cast<CSettingInt>(GetSetting(id)))
      sp->SetValue(val);
  };
  setInt(ID_VS10_SDR8, m_sdr8);
  setInt(ID_VS10_SDR10, m_sdr10);
  setInt(ID_VS10_HDR10, m_hdr10);
  if (auto sp = std::dynamic_pointer_cast<CSettingBool>(GetSetting(ID_VS10_HDR10_DYNAMIC_L1)))
    sp->SetValue(m_hdr10DynamicL1);
  setInt(ID_VS10_HDR10PLUS, m_hdr10plus);
  setInt(ID_VS10_HDRHLG, m_hdrhlg);
  setInt(ID_VS10_DV, m_dv);
  setInt(ID_VS10_SDR_BOOST, m_sdrBoost);
  if (auto sp = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_VS10_SDR_MAX)))
  {
    sp->SetValue(std::clamp(m_sdrSrcMaxNits, 100, 4000));
    sp->SetVisible(m_sdrBoost == 2);
  }
  m_syncingControls = false;

  UpdateSettings();
  if (auto* group = dynamic_cast<CGUIControlGroupList*>(GetControl(CONTROL_SETTINGS_LIST_ID)))
    group->SetInvalid();
}

void CGUIDialogAmlVS10Settings::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting || m_syncingControls)
    return;

  CGUIDialogSettingsManualBase::OnSettingChanged(setting);
  const std::string& id = setting->GetId();
  if (id == ID_VS10_SDR8)
    m_sdr8 = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  else if (id == ID_VS10_SDR10)
    m_sdr10 = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  else if (id == ID_VS10_HDR10)
    m_hdr10 = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  else if (id == ID_VS10_HDR10_DYNAMIC_L1)
    m_hdr10DynamicL1 = std::static_pointer_cast<const CSettingBool>(setting)->GetValue();
  else if (id == ID_VS10_HDR10PLUS)
    m_hdr10plus = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  else if (id == ID_VS10_HDRHLG)
    m_hdrhlg = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  else if (id == ID_VS10_DV)
    m_dv = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  else if (id == ID_VS10_SDR_BOOST)
  {
    m_sdrBoost = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 0, 2);
    if (auto sp = GetSetting(ID_VS10_SDR_MAX))
      sp->SetVisible(m_sdrBoost == 2);
    UpdateSettings();
    if (auto* group = dynamic_cast<CGUIControlGroupList*>(GetControl(CONTROL_SETTINGS_LIST_ID)))
      group->SetInvalid();
  }
  else if (id == ID_VS10_SDR_MAX)
  {
    m_sdrSrcMaxNits = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 100, 4000);
  }
}

void CGUIDialogAmlVS10Settings::OnResetSettings()
{
  const bool dvCap = aml_display_support_dv_std() || aml_display_support_dv_ll();
  const bool hdrPq = aml_display_support_hdr_pq();
  const bool hlg = aml_display_support_hdr_hlg();
  m_sdr8 = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  m_sdr10 = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  m_hdr10 = hdrPq ? DOLBY_VISION_OUTPUT_MODE_BYPASS : DOLBY_VISION_OUTPUT_MODE_SDR10;
  m_hdr10DynamicL1 = false;
  m_hdr10plus = hdrPq ? DOLBY_VISION_OUTPUT_MODE_BYPASS : DOLBY_VISION_OUTPUT_MODE_SDR10;
  m_hdrhlg = aml_vs10_hlg_default(aml_dv_type(), hdrPq, hlg);
  m_dv = dvCap ? DOLBY_VISION_OUTPUT_MODE_IPT
               : (hdrPq ? DOLBY_VISION_OUTPUT_MODE_HDR10 : DOLBY_VISION_OUTPUT_MODE_SDR10);
  m_sdrBoost = 0;
  m_sdrSrcMaxNits = 1000;
  m_wasReset = true;
  SyncControlsFromState();

  const int focused = GetFocusedControlID();
  const auto cur = GetSettingControl(focused);
  if (!cur || !cur->GetControl() || !cur->GetControl()->IsVisible() ||
      cur->GetControl()->IsDisabled())
  {
    if (const auto ctrl = GetSettingControl(ID_VS10_SDR_BOOST))
      SET_CONTROL_FOCUS(ctrl->GetID(), 0);
  }
}

bool CGUIDialogAmlVS10Settings::Save()
{
  const auto s = CServiceBroker::GetSettingsComponent()->GetSettings();
  if (!s || s->GetSettingsManager()->GetLoadGeneration() != m_loadGeneration)
    return false;

  int prevSdr8 = 0, prevSdr10 = 0, prevHdr10 = 0, prevHdr10Plus = 0, prevHdrHlg = 0, prevDv = 0;
  bool prevHdr10DynamicL1 = false;
  int prevSdrBoost = 0, prevSdrSrcMaxNits = 0;
  bool wroteSdr8 = false, wroteSdr10 = false, wroteHdr10 = false, wroteHdr10Plus = false;
  bool wroteHdrHlg = false, wroteDv = false, wroteL1 = false, wroteBoost = false, wroteMaxNits = false;
  uint64_t verSdr8 = 0, verSdr10 = 0, verHdr10 = 0, verHdr10Plus = 0;
  uint64_t verHdrHlg = 0, verDv = 0, verL1 = 0, verBoost = 0, verMaxNits = 0;
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    prevSdr8 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
    prevSdr10 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);
    prevHdr10 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
    prevHdr10DynamicL1 = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1);
    prevHdr10Plus = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
    prevHdrHlg = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
    prevDv = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
    prevSdrBoost = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST);
    prevSdrSrcMaxNits = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS);

    wroteSdr8 = (m_wasReset || (m_sdr8 != m_initSdr8)) && (m_sdr8 != prevSdr8);
    wroteSdr10 = (m_wasReset || (m_sdr10 != m_initSdr10)) && (m_sdr10 != prevSdr10);
    wroteHdr10 = (m_wasReset || (m_hdr10 != m_initHdr10)) && (m_hdr10 != prevHdr10);
    wroteHdr10Plus = (m_wasReset || (m_hdr10plus != m_initHdr10plus)) && (m_hdr10plus != prevHdr10Plus);
    wroteHdrHlg = (m_wasReset || (m_hdrhlg != m_initHdrhlg)) && (m_hdrhlg != prevHdrHlg);
    wroteDv = (m_wasReset || (m_dv != m_initDv)) && (m_dv != prevDv);
    wroteL1 = (m_wasReset || (m_hdr10DynamicL1 != m_initHdr10DynamicL1)) &&
              (m_hdr10DynamicL1 != prevHdr10DynamicL1);
    wroteBoost = (m_wasReset || (m_sdrBoost != m_initSdrBoost)) && (m_sdrBoost != prevSdrBoost);
    wroteMaxNits = (m_wasReset || (m_sdrSrcMaxNits != m_initSdrSrcMaxNits)) &&
                   (m_sdrSrcMaxNits != prevSdrSrcMaxNits);

    if (CSettingsManager* mgr = s->GetSettingsManager())
      mgr->BeginTransaction();
    if (wroteSdr8)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8, m_sdr8);
      verSdr8 = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
    }
    if (wroteSdr10)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10, m_sdr10);
      verSdr10 = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);
    }
    if (wroteHdr10)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, m_hdr10);
      verHdr10 = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
    }
    if (wroteHdr10Plus)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS, m_hdr10plus);
      verHdr10Plus = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
    }
    if (wroteHdrHlg)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, m_hdrhlg);
      verHdrHlg = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
    }
    if (wroteDv)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV, m_dv);
      verDv = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
    }
    if (wroteL1)
    {
      s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1, m_hdr10DynamicL1);
      verL1 = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1);
    }
    if (wroteBoost)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST, m_sdrBoost);
      verBoost = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST);
    }
    if (wroteMaxNits)
    {
      s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS, m_sdrSrcMaxNits);
      verMaxNits = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS);
    }
    if (CSettingsManager* mgr = s->GetSettingsManager())
      mgr->EndTransaction();
  }

  // Persist outside aml_settings_commit_mutex(); on failure, roll back ONLY fields still owned
  // by this commit (matching per-field version + written value) so concurrent RPC updates survive.
  if (!s->Save())
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    if (s->GetSettingsManager()->GetLoadGeneration() != m_loadGeneration)
      return false;
    if (CSettingsManager* mgr = s->GetSettingsManager())
      mgr->BeginTransaction();
    auto rollbackInt = [&](bool wrote, const char* id, int writtenVal, int prevVal, uint64_t ver)
    {
      if (wrote && aml_setting_field_version(id) == ver && s->GetInt(id) == writtenVal)
      {
        s->SetInt(id, prevVal);
        aml_bump_setting_field_version(id);
      }
    };
    rollbackInt(wroteSdr8, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8, m_sdr8, prevSdr8, verSdr8);
    rollbackInt(wroteSdr10, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10, m_sdr10, prevSdr10, verSdr10);
    rollbackInt(wroteHdr10, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, m_hdr10, prevHdr10, verHdr10);
    rollbackInt(wroteHdr10Plus, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS, m_hdr10plus, prevHdr10Plus, verHdr10Plus);
    rollbackInt(wroteHdrHlg, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, m_hdrhlg, prevHdrHlg, verHdrHlg);
    rollbackInt(wroteDv, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV, m_dv, prevDv, verDv);
    if (wroteL1 &&
        aml_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1) == verL1 &&
        s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1) == m_hdr10DynamicL1)
    {
      s->SetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1, prevHdr10DynamicL1);
      aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1);
    }
    rollbackInt(wroteBoost, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST, m_sdrBoost, prevSdrBoost, verBoost);
    rollbackInt(wroteMaxNits, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS, m_sdrSrcMaxNits, prevSdrSrcMaxNits, verMaxNits);
    if (CSettingsManager* mgr = s->GetSettingsManager())
      mgr->EndTransaction();
    return false;
  }
  return true;
}

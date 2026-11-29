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
#include <string_view>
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
constexpr const char* ID_HDR10PLUS_PEAK = "aml.vs10.hdr10plus.peak";
constexpr const char* ID_VIVID_PQ = "aml.vs10.hdrvivid.pq";
constexpr const char* ID_VIVID_HLG = "aml.vs10.hdrvivid.hlg";
constexpr const char* ID_VS10_HDRHLG = "aml.vs10.hdrhlg";
constexpr const char* ID_VS10_DV = "aml.vs10.dv";
constexpr const char* ID_VS10_SDR_BOOST = "aml.vs10.sdr.boost";
constexpr const char* ID_VS10_SDR_MAX = "aml.vs10.sdr.max";

int MenuTarget(int target)
{
  switch (target)
  {
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      return DOLBY_VISION_OUTPUT_MODE_IPT;
    case DOLBY_VISION_OUTPUT_MODE_SDR8:
      return DOLBY_VISION_OUTPUT_MODE_SDR10;
    default:
      return target;
  }
}

bool IsDvOriginalTarget(int target)
{
  return target == DOLBY_VISION_OUTPUT_MODE_BYPASS ||
         MenuTarget(target) == DOLBY_VISION_OUTPUT_MODE_IPT;
}

bool SupportsDynamicOriginal(const std::string& id)
{
  if (id == ID_VS10_HDR10PLUS)
    return aml_display_support_hdr10plus() && aml_display_support_hdr_pq();
  return aml_display_support_hdrvivid() &&
         (id == ID_VIVID_HLG ? aml_display_support_hdr_hlg() : aml_display_support_hdr_pq());
}

int MetadataDiscardLabel(const std::string& id)
{
  return id == ID_VIVID_HLG ? 69547 : 69546;
}

void FillManagedTargets(const SettingConstPtr& setting,
                        IntegerSettingOptions& options,
                        int& current,
                        void*)
{
  const auto& id = setting->GetId();
  const bool dvSource = id == ID_VS10_DV;
  const bool dynamicMetadata =
      id == ID_VIVID_PQ || id == ID_VIVID_HLG || id == ID_VS10_HDR10PLUS;
  const bool originalAvailable = dvSource
                                     ? aml_display_support_dv_std() || aml_display_support_dv_ll()
                                     : !dynamicMetadata || SupportsDynamicOriginal(id);

  if (originalAvailable)
  {
    int original = DOLBY_VISION_OUTPUT_MODE_BYPASS;
    if (dvSource)
      original = IsDvOriginalTarget(current) ? current : DOLBY_VISION_OUTPUT_MODE_IPT;
    options.emplace_back(g_localizeStrings.Get(69542), original);
  }
  if (dynamicMetadata && aml_dv_hdr_discard_metadata_supported())
    options.emplace_back(g_localizeStrings.Get(MetadataDiscardLabel(id)),
                         AML_DYN_HDR_DISCARD_METADATA);

  const std::pair<int, int> mappings[] = {{DOLBY_VISION_OUTPUT_MODE_SDR10, 69543},
                                        {DOLBY_VISION_OUTPUT_MODE_HDR10, 69544},
                                        {DOLBY_VISION_OUTPUT_MODE_IPT, 69545}};
  for (const auto& [target, label] : mappings)
  {
    if (!dvSource || target != DOLBY_VISION_OUTPUT_MODE_IPT)
      options.emplace_back(g_localizeStrings.Get(label),
                           MenuTarget(current) == target ? current : target);
  }
}

std::string OutputTargetLabel(const SettingConstPtr& setting)
{
  const auto target = std::static_pointer_cast<const CSettingInt>(setting);
  const auto value = target->GetValue();
  const auto& id = setting->GetId();
  const bool original = value == DOLBY_VISION_OUTPUT_MODE_BYPASS ||
                        (id == ID_VS10_DV && IsDvOriginalTarget(value));
  if (original || value == AML_DYN_HDR_DISCARD_METADATA)
  {
    const auto options = target->GetDynamicOptions();
    if (std::none_of(options.begin(), options.end(),
                     [value](const auto& option) { return option.value == value; }))
    {
      if (original)
        return g_localizeStrings.Get(69533);
      return g_localizeStrings.Get(MetadataDiscardLabel(id));
    }
  }
  return {};
}

bool UsesHdr10PlusPeakSource(int target)
{
  return target != DOLBY_VISION_OUTPUT_MODE_BYPASS && target != AML_DYN_HDR_DISCARD_METADATA;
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
  m_managedHdr = aml_dv_hdr_policy_supported();
  if (const auto s = CServiceBroker::GetSettingsComponent()->GetSettings())
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    m_loadGeneration = s->GetSettingsManager()->GetLoadGeneration();
    m_sdr8 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
    m_sdr10 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);
    m_hdr10 = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
    m_hdr10DynamicL1 = s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1);
    m_hdr10plus = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
    m_hdr10PlusPeak = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE);
    m_vividPq = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ);
    m_vividHlg = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG);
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
  m_initHdr10PlusPeak = m_hdr10PlusPeak;
  m_initVividPq = m_vividPq;
  m_initVividHlg = m_vividHlg;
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
      !m_managedHdr && s && s->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT) &&
      s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY) == 0;

  const auto addOutput = [&](const char* id, int label, int help, const char* key,
                             int& value, bool enabled = true)
  {
    if (m_managedHdr)
    {
      if (auto setting = AddList(groupMap, id, label, SettingLevel::Basic, value,
                                 FillManagedTargets, label, true, help))
      {
        setting->SetControl(GetListControl("integer", false, label, false, OutputTargetLabel));
      }
      return;
    }

    std::vector<std::pair<std::string, int>> supported;
    aml_dv_fill_vs10_options(key, supported, value);
    IntegerSettingOptions options;
    const bool dvSource = id == std::string_view{ID_VS10_DV};
    bool addedDvOriginal = false;
    for (const auto& option : supported)
    {
      int target = option.second;
      int targetLabel = 69542;
      if (dvSource && IsDvOriginalTarget(target))
      {
        if (addedDvOriginal)
          continue;
        addedDvOriginal = true;
        if (IsDvOriginalTarget(value))
          target = value;
      }
      else if (target == DOLBY_VISION_OUTPUT_MODE_SDR10)
        targetLabel = 69543;
      else if (target == DOLBY_VISION_OUTPUT_MODE_HDR10)
        targetLabel = 69544;
      else if (target == DOLBY_VISION_OUTPUT_MODE_IPT)
        targetLabel = 69545;
      options.emplace_back(g_localizeStrings.Get(targetLabel), target);
    }
    if (options.empty())
      options.emplace_back(g_localizeStrings.Get(69542), DOLBY_VISION_OUTPUT_MODE_BYPASS);
    if (auto setting = AddList(groupMap, id, label, SettingLevel::Basic, value, options,
                               label, true, help))
      setting->SetEnabled(enabled);
  };

  addOutput(ID_VS10_SDR8, 69534, 60052, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8, m_sdr8);
  addOutput(ID_VS10_SDR10, 69535, 60054, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10, m_sdr10);
  addOutput(ID_VS10_HDR10, 69536, 60056, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, m_hdr10);
  addOutput(ID_VS10_HDRHLG, 69537, 60060, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, m_hdrhlg);
  addOutput(ID_VS10_DV, 69538, 60062, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV, m_dv);
  addOutput(ID_VS10_HDR10PLUS, 69539, m_managedHdr ? 69549 : 60058,
             CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS, m_hdr10plus, !hdr10PlusLocked);
  if (m_managedHdr)
  {
    addOutput(ID_VIVID_PQ, 69540, 69549, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ,
              m_vividPq);
    addOutput(ID_VIVID_HLG, 69541, 69549, CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG,
              m_vividHlg);
  }

  if (auto l1Toggle = AddToggle(groupMap, ID_VS10_HDR10_DYNAMIC_L1, 69548,
                                SettingLevel::Basic, m_hdr10DynamicL1))
  {
    l1Toggle->SetHelp(69477);
  }

  if (m_managedHdr)
  {
    const TranslatableIntegerSettingOptions peakOptions{
        {60105, 0}, {60106, 1}, {60107, 2}, {60108, 3}, {60109, 4}};
    AddList(groupMap, ID_HDR10PLUS_PEAK, 60103, SettingLevel::Basic, m_hdr10PlusPeak,
            peakOptions, 60103, UsesHdr10PlusPeakSource(m_hdr10plus), 69528);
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
  if (auto peak = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_HDR10PLUS_PEAK)))
  {
    peak->SetValue(m_hdr10PlusPeak);
    peak->SetVisible(UsesHdr10PlusPeakSource(m_hdr10plus));
  }
  setInt(ID_VIVID_PQ, m_vividPq);
  setInt(ID_VIVID_HLG, m_vividHlg);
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
  {
    m_hdr10plus = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
    SyncControlsFromState();
  }
  else if (id == ID_HDR10PLUS_PEAK)
    m_hdr10PlusPeak = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  else if (id == ID_VIVID_PQ)
    m_vividPq = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
  else if (id == ID_VIVID_HLG)
    m_vividHlg = std::static_pointer_cast<const CSettingInt>(setting)->GetValue();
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
  m_hdr10PlusPeak = 4;
  m_vividPq = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  m_vividHlg = DOLBY_VISION_OUTPUT_MODE_BYPASS;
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
  if (!s)
    return false;

  struct IntEdit
  {
    const char* id;
    int value;
    bool edited;
    int previous{0};
    uint64_t version{0};
    bool wrote{false};
  };

  const auto edited = [this](int value, int initial) { return m_wasReset || value != initial; };
  IntEdit fields[] = {
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8, m_sdr8, edited(m_sdr8, m_initSdr8)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10, m_sdr10, edited(m_sdr10, m_initSdr10)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10, m_hdr10, edited(m_hdr10, m_initHdr10)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS, m_hdr10plus,
       edited(m_hdr10plus, m_initHdr10plus)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG, m_hdrhlg, edited(m_hdrhlg, m_initHdrhlg)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV, m_dv, edited(m_dv, m_initDv)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE, m_hdr10PlusPeak,
       m_managedHdr && edited(m_hdr10PlusPeak, m_initHdr10PlusPeak)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_PQ, m_vividPq,
       m_managedHdr && edited(m_vividPq, m_initVividPq)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRVIVID_HLG, m_vividHlg,
       m_managedHdr && edited(m_vividHlg, m_initVividHlg)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST, m_sdrBoost,
       edited(m_sdrBoost, m_initSdrBoost)},
      {CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS, m_sdrSrcMaxNits,
       edited(m_sdrSrcMaxNits, m_initSdrSrcMaxNits)},
  };
  constexpr auto l1 = CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_DYNAMIC_L1;
  bool previousL1;
  bool wroteL1;
  uint64_t l1Version = 0;
  CSettingsManager* manager = s->GetSettingsManager();
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    if (manager->GetLoadGeneration() != m_loadGeneration)
      return false;

    const auto write = [&](IntEdit& field)
    {
      field.previous = s->GetInt(field.id);
      field.wrote = field.edited && field.value != field.previous &&
                    s->SetInt(field.id, field.value);
      field.version = field.wrote ? aml_bump_setting_field_version(field.id)
                                  : aml_setting_field_version(field.id);
    };
    manager->BeginTransaction();
    for (auto& field : fields)
      write(field);

    previousL1 = s->GetBool(l1);
    wroteL1 = edited(m_hdr10DynamicL1, m_initHdr10DynamicL1) &&
              m_hdr10DynamicL1 != previousL1 && s->SetBool(l1, m_hdr10DynamicL1);
    if (wroteL1)
      l1Version = aml_bump_setting_field_version(l1);
    manager->EndTransaction();
  }

  if (s->SaveForProfileGeneration(m_loadGeneration))
    return true;

  // Restore only edits still owned by this save.
  std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
  if (manager->GetLoadGeneration() != m_loadGeneration)
    return false;

  const auto owns = [&](const IntEdit& field)
  {
    return aml_setting_field_version(field.id) == field.version &&
           s->GetInt(field.id) == (field.wrote ? field.value : field.previous);
  };
  const auto restore = [&](const IntEdit& field)
  {
    s->SetInt(field.id, field.previous);
    aml_bump_setting_field_version(field.id);
  };

  manager->BeginTransaction();
  for (const auto& field : fields)
  {
    if (field.wrote && owns(field))
      restore(field);
  }
  if (wroteL1 && aml_setting_field_version(l1) == l1Version &&
      s->GetBool(l1) == m_hdr10DynamicL1)
  {
    s->SetBool(l1, previousL1);
    aml_bump_setting_field_version(l1);
  }
  manager->EndTransaction();
  return false;
}

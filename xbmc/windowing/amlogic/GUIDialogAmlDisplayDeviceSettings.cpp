/*
 *  Copyright (C) 2026 Team CoreELEC / avdvplus
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "GUIDialogAmlDisplayDeviceSettings.h"
#include "GUIDialogAmlProjectorCalc.h"

#include "ServiceBroker.h"
#include "addons/Skin.h"
#include "dialogs/GUIDialogKaiToast.h"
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
#include "utils/StringUtils.h"

#include <algorithm>
#include <cstdio>

namespace
{
constexpr int CONTROL_CATEGORY_LIST_ID = 3;
constexpr int CONTROL_SETTINGS_LIST_ID = 5;
constexpr int CONTROL_TEMPLATE_BUTTON = 7;
constexpr int CONTROL_TEMPLATE_RADIO = 8;
constexpr int CONTROL_TEMPLATE_CATEGORY_BUTTON = 10;
constexpr int CONTROL_TEMPLATE_SLIDER = 13;
constexpr int CONTROL_BTN_LEVELS = 20;

constexpr const char* ID_OVERRIDE = "aml.disp.override";
constexpr const char* ID_HDMI_FORMAT = "aml.disp.hdmiformat";
constexpr const char* ID_EDID = "aml.disp.edid";
constexpr const char* ID_SCOPE = "aml.disp.scope";
constexpr const char* ID_GAMUT = "aml.disp.gamut";
constexpr const char* ID_PRIM_INFO = "aml.disp.prim.info";
constexpr const char* ID_PRIM_RX = "aml.disp.prim.rx";
constexpr const char* ID_PRIM_RY = "aml.disp.prim.ry";
constexpr const char* ID_PRIM_GX = "aml.disp.prim.gx";
constexpr const char* ID_PRIM_GY = "aml.disp.prim.gy";
constexpr const char* ID_PRIM_BX = "aml.disp.prim.bx";
constexpr const char* ID_PRIM_BY = "aml.disp.prim.by";
constexpr const char* ID_MAX_LUM = "aml.disp.maxlum";
constexpr const char* ID_PROJ_CALC = "aml.disp.projcalc";
constexpr const char* ID_MIN_LUM = "aml.disp.minlum";
constexpr const char* ID_SDR_MAPPING_FLOOR = "aml.disp.sdrmappingfloor";
constexpr const char* ID_WP_PRESET = "aml.disp.wp";
constexpr const char* ID_WP_INFO = "aml.disp.wp.info";
constexpr const char* ID_WP_X = "aml.disp.wpx";
constexpr const char* ID_WP_Y = "aml.disp.wpy";
constexpr const char* ID_CURVE = "aml.disp.curve";
constexpr const char* ID_SDR_OSD = "aml.disp.sdrosd";

struct ScopedBoolFlag
{
  bool& flag;
  bool prev;
  explicit ScopedBoolFlag(bool& f) : flag(f), prev(f) { flag = true; }
  ~ScopedBoolFlag() { flag = prev; }
};

std::string FormatSdrMappingFloor(const AmlDisplayProfileConfig& profile)
{
  return StringUtils::Format("{:.5f} nit", aml_get_sdr_vsvdb_mapping_floor(profile));
}

} // namespace

CGUIDialogAmlDisplayDeviceSettings::CGUIDialogAmlDisplayDeviceSettings()
  : CGUIDialogSettingsManualBase(WINDOW_DIALOG_AML_DISPLAY_DEVICE, "DialogAddonSettings.xml")
{
}

bool CGUIDialogAmlDisplayDeviceSettings::Show(
    AmlDisplayProfileMode mode,
    std::optional<AmlPendingDesktopHdmiFormatPreview>* outPendingHdmiFormat /*= nullptr*/)
{
  if (outPendingHdmiFormat)
    *outPendingHdmiFormat = std::nullopt;

  auto* dialog = CServiceBroker::GetGUI()->GetWindowManager().GetWindow<CGUIDialogAmlDisplayDeviceSettings>(
      WINDOW_DIALOG_AML_DISPLAY_DEVICE);
  if (!dialog)
    return false;

  dialog->m_mode = mode;
  dialog->m_outPendingHdmiFormat = outPendingHdmiFormat;
  dialog->Open();
  dialog->m_outPendingHdmiFormat = nullptr;
  dialog->m_mode = AmlDisplayProfileMode::DV;
  return dialog->IsConfirmed();
}

void CGUIDialogAmlDisplayDeviceSettings::AllocResources(bool forceLoad /*= false*/)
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

bool CGUIDialogAmlDisplayDeviceSettings::OnMessage(CGUIMessage& message)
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

void CGUIDialogAmlDisplayDeviceSettings::OnInitWindow()
{
  if (const auto s = CServiceBroker::GetSettingsComponent()->GetSettings())
    m_loadGeneration = s->GetSettingsManager()->GetLoadGeneration();
  aml_read_display_edid_info(m_edid);
  m_draft = aml_load_display_profile(m_mode);
  m_initialProfile = m_draft;
  m_wasReset = false;
  CGUIDialogSettingsManualBase::OnInitWindow();

  // Move initial focus past the single category column onto the first active setting.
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

AmlDisplayProfileConfig CGUIDialogAmlDisplayDeviceSettings::EffectiveDisplayConfig() const
{
  return aml_effective_display_profile(m_mode, m_draft, m_edid);
}

std::string CGUIDialogAmlDisplayDeviceSettings::BuildEdidSummary() const
{
  std::string summary;
  if (m_mode == AmlDisplayProfileMode::DV)
  {
    if (!m_edid.hasDv)
      return g_localizeStrings.Get(69446);
    summary = StringUtils::Format("VSVDB V{}", m_edid.dvVer);
    if (m_edid.dvMaxNits > 0)
      summary += StringUtils::Format(" · {} nit", m_edid.dvMaxNits);
    if (m_edid.hasDvMin)
      summary += StringUtils::Format(" · Lmin {:.4f} nit", m_edid.dvMinNits);
    if (m_edid.hasDvWhitePoint)
      summary += StringUtils::Format(" · W({:.4f},{:.4f})", m_edid.dvWpX, m_edid.dvWpY);
    return summary;
  }

  if (m_mode == AmlDisplayProfileMode::HDR)
  {
    if (m_edid.hasHdrStaticLum)
    {
      summary = StringUtils::Format("CTA-861.3 · {} nit", m_edid.hdrMaxNits);
      if (m_edid.hasHdrMin)
        summary += StringUtils::Format(" · Lmin {:.4f} nit", m_edid.hdrMinNits);
    }
    else
      summary = g_localizeStrings.Get(69447);
  }
  else if (m_edid.hasBaseEdid)
  {
    const auto& p = m_edid.basePrimaries;
    summary = StringUtils::Format("EDID R({:.4f},{:.4f}) G({:.4f},{:.4f}) B({:.4f},{:.4f})",
                                  p[0], p[1], p[2], p[3], p[4], p[5]);
  }
  if (m_edid.hasBaseWhitePoint)
    summary += StringUtils::Format("{}W({:.4f},{:.4f})", summary.empty() ? "EDID " : " · ",
                                   m_edid.baseWpX, m_edid.baseWpY);
  return summary.empty() ? g_localizeStrings.Get(69448) : summary;
}

std::string CGUIDialogAmlDisplayDeviceSettings::FormatPrimariesSummary(const AmlDisplayProfileConfig& eff) const
{
  std::array<double, 6> p{};
  aml_resolve_gamut_primaries(eff.gamut, eff.customPrimaries, m_edid, m_mode, p);
  char buf[128];
  std::snprintf(buf, sizeof(buf), "R(%.3f,%.3f) G(%.3f,%.3f) B(%.3f,%.3f)",
                p[0], p[1], p[2], p[3], p[4], p[5]);
  return std::string(buf);
}

std::string CGUIDialogAmlDisplayDeviceSettings::FormatWhitePointSummary(const AmlDisplayProfileConfig& eff) const
{
  double wx = 0.3127, wy = 0.3290;
  aml_resolve_whitepoint_xy(eff.wpPreset, eff.wpX, eff.wpY, wx, wy);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "(%.4f, %.4f)", wx, wy);
  return std::string(buf);
}

void CGUIDialogAmlDisplayDeviceSettings::SetupView()
{
  CGUIDialogSettingsManualBase::SetupView();
  if (m_mode == AmlDisplayProfileMode::DV)
    SetHeading(69405);
  else if (m_mode == AmlDisplayProfileMode::HDR)
    SetHeading(69407);
  else
    SetHeading(69409);

  SET_CONTROL_HIDDEN(CONTROL_BTN_LEVELS);
  CONTROL_DISABLE(CONTROL_BTN_LEVELS);
  SET_CONTROL_HIDDEN(CONTROL_SETTINGS_CUSTOM_BUTTON);
  CONTROL_DISABLE(CONTROL_SETTINGS_CUSTOM_BUTTON);
  SET_CONTROL_LABEL(CONTROL_SETTINGS_OKAY_BUTTON, 186);
  SET_CONTROL_LABEL(CONTROL_SETTINGS_CANCEL_BUTTON, 222);
}

void CGUIDialogAmlDisplayDeviceSettings::InitializeSettings()
{
  CGUIDialogSettingsManualBase::InitializeSettings();

  const int catLabel = (m_mode == AmlDisplayProfileMode::DV)
                           ? 69485
                           : (m_mode == AmlDisplayProfileMode::HDR ? 69484 : 60064);
  const int modeHelp = (m_mode == AmlDisplayProfileMode::DV)
                           ? 69406
                           : (m_mode == AmlDisplayProfileMode::HDR ? 69408 : 69410);
  const auto category = AddCategory("amldisplaydevice", catLabel, modeHelp);
  if (!category)
    return;

  const auto groupTop = AddGroup(category);
  if (!groupTop)
    return;

  const AmlDisplayProfileConfig eff = EffectiveDisplayConfig();
  const bool editable = m_draft.overrideEnabled;

  if (auto sOverride = AddToggle(groupTop, ID_OVERRIDE, 69415, SettingLevel::Basic, m_draft.overrideEnabled))
    sOverride->SetHelp(modeHelp);

  if (m_mode == AmlDisplayProfileMode::DV)
  {
    if (aml_display_support_dv_ll_rgb444() || m_draft.hdmiFormat == AML_HDMI_FMT_444_12BIT)
    {
      TranslatableIntegerSettingOptions dvFmts = {
          {69489, AML_HDMI_FMT_AUTO},
          {69490, AML_HDMI_FMT_444_12BIT},
      };
      if (auto sFmt = AddList(groupTop, ID_HDMI_FORMAT, 69486, SettingLevel::Basic,
                              m_draft.hdmiFormat, dvFmts, 69486))
        sFmt->SetHelp(69510);
    }
    else
    {
      if (auto fmtInfo = AddInfoLabelButton(groupTop, ID_HDMI_FORMAT, 69486, SettingLevel::Basic,
                                            g_localizeStrings.Get(69489)))
      {
        fmtInfo->SetHelp(69510);
        fmtInfo->SetEnabled(false);
      }
    }
  }
  else
  {
    TranslatableIntegerSettingOptions fmts = {
        {69488, AML_HDMI_FMT_AUTO},
        {69491, AML_HDMI_FMT_444_12BIT},
        {69492, AML_HDMI_FMT_422_12BIT},
        {69493, AML_HDMI_FMT_444_10BIT},
        {69494, AML_HDMI_FMT_422_10BIT},
    };
    if (m_mode == AmlDisplayProfileMode::SDR)
      fmts.emplace_back(69495, AML_HDMI_FMT_444_8BIT);
    if (auto sFmt = AddList(groupTop, ID_HDMI_FORMAT, 69486, SettingLevel::Basic,
                            m_draft.hdmiFormat, fmts, 69486))
      sFmt->SetHelp(m_mode == AmlDisplayProfileMode::SDR ? 69511 : 69487);
  }

  if (auto edidInfo = AddInfoLabelButton(groupTop, ID_EDID, 69416, SettingLevel::Basic, BuildEdidSummary()))
    edidInfo->SetEnabled(false);

  const int scopeLabel = (m_mode == AmlDisplayProfileMode::DV)
                             ? 69443
                             : (m_mode == AmlDisplayProfileMode::HDR ? 69444 : 69445);
  if (auto scopeInfo = AddInfoLabelButton(groupTop, ID_SCOPE, 69417, SettingLevel::Basic,
                                          g_localizeStrings.Get(scopeLabel)))
    scopeInfo->SetEnabled(false);

  const auto groupParams = AddGroup(category);
  if (!groupParams)
    return;

  // Target colour gamut
  TranslatableIntegerSettingOptions gamuts;
  if (m_mode == AmlDisplayProfileMode::SDR)
  {
    gamuts = {
        {60083, AML_GAMUT_BT709},
        {60081, AML_GAMUT_P3},
        {69451, AML_GAMUT_BT2020},
        {60085, AML_GAMUT_ADOBERGB},
        {69450, AML_GAMUT_DISPLAY},
        {60084, AML_GAMUT_EPSON_LS12000},
        {69420, AML_GAMUT_CUSTOM},
    };
  }
  else
  {
    gamuts = {
        {69450, AML_GAMUT_DISPLAY},
        {60082, AML_GAMUT_BT2020},
        {60081, AML_GAMUT_P3},
        {60083, AML_GAMUT_BT709},
        {60085, AML_GAMUT_ADOBERGB},
        {60084, AML_GAMUT_EPSON_LS12000},
        {69420, AML_GAMUT_CUSTOM},
    };
  }
  if (auto sGamut = AddList(groupParams, ID_GAMUT, 69418, SettingLevel::Basic, eff.gamut, gamuts, 69418))
  {
    sGamut->SetHelp(69500);
    sGamut->SetEnabled(editable);
  }

  if (auto primInfo = AddInfoLabelButton(groupParams, ID_PRIM_INFO, 69419, SettingLevel::Basic,
                                         FormatPrimariesSummary(eff)))
    primInfo->SetEnabled(false);

  // Keep custom primaries resident and toggle visibility in-place to avoid SetupView() during OnClick.
  const bool showCustomPrim = editable && (m_draft.gamut == AML_GAMUT_CUSTOM);
  const char* primIds[6] = {ID_PRIM_RX, ID_PRIM_RY, ID_PRIM_GX, ID_PRIM_GY, ID_PRIM_BX, ID_PRIM_BY};
  const int primLabels[6] = {69421, 69422, 69423, 69424, 69425, 69426};
  for (int i = 0; i < 6; ++i)
  {
    if (auto field = AddEdit(groupParams, primIds[i], primLabels[i], SettingLevel::Basic,
                             static_cast<float>(m_draft.customPrimaries[i]),
                             0.01f, 0.001f, 0.99f, false, primLabels[i]))
    {
      field->SetHelp(69501);
      field->SetEnabled(editable);
      field->SetVisible(showCustomPrim);
    }
  }

  // Target peak luminance
  const int maxLumUpper = (m_mode == AmlDisplayProfileMode::SDR) ? AML_SDR_DISPLAY_PEAK_MAX_NITS : 10000;
  if (auto sMax = AddEdit(groupParams, ID_MAX_LUM, 69427, SettingLevel::Basic,
                          eff.maxLumNits,
                          AML_DISPLAY_PEAK_MIN_NITS, 10, maxLumUpper, false, 69427))
  {
    sMax->SetHelp(69502);
    sMax->SetEnabled(editable);
  }

  if (m_mode == AmlDisplayProfileMode::SDR)
  {
    if (auto btn = AddButton(groupParams, ID_PROJ_CALC, 69435, SettingLevel::Basic))
      btn->SetHelp(69503);

    // Keep the read-only row focusable so its help text can be shown.
    AddInfoLabelButton(groupParams, ID_SDR_MAPPING_FLOOR, 69556, SettingLevel::Basic,
                       FormatSdrMappingFloor(eff), true, 69557);
  }
  else if (auto sMin = AddEdit(groupParams, ID_MIN_LUM, 69428, SettingLevel::Basic,
                               static_cast<float>(eff.minLumNits),
                               0.0f, 0.001f, 1.00f, false, 69428))
  {
    sMin->SetHelp(69504);
    sMin->SetEnabled(editable);
  }

  // Device white point
  TranslatableIntegerSettingOptions wps = {
      {69436, AML_WP_D65},
      {69437, AML_WP_WOLED_AWP},
      {69438, AML_WP_QDOLED_AWP},
      {69439, AML_WP_JUDD_VOSS},
      {69440, AML_WP_CUSTOM},
  };
  if (auto sWp = AddList(groupParams, ID_WP_PRESET, 69429, SettingLevel::Basic, eff.wpPreset, wps, 69429))
  {
    sWp->SetHelp(69505);
    sWp->SetEnabled(editable);
  }

  if (auto wpInfo = AddInfoLabelButton(groupParams, ID_WP_INFO, 69430, SettingLevel::Basic,
                                       FormatWhitePointSummary(eff)))
    wpInfo->SetEnabled(false);

  // Keep custom white point fields resident and toggle visibility in-place.
  const bool showCustomWp = editable && (m_draft.wpPreset == AML_WP_CUSTOM);
  auto addWhiteCoordinate = [&](const char* id, int label, double value)
  {
    if (auto field = AddEdit(groupParams, id, label, SettingLevel::Basic,
                             static_cast<float>(value), 0.20f, 0.0005f, 0.45f, false, label))
    {
      // AddEdit takes floats: use exact double bounds for a typed 0.20 or 0.45.
      field->SetMinimum(0.20);
      field->SetMaximum(0.45);
      field->SetHelp(69506);
      field->SetEnabled(editable);
      field->SetVisible(showCustomWp);
    }
  };
  addWhiteCoordinate(ID_WP_X, 69431, m_draft.wpX);
  addWhiteCoordinate(ID_WP_Y, 69432, m_draft.wpY);

  // Honest read-only transfer curve (always visible, never editable)
  const int curveLabel = (m_mode == AmlDisplayProfileMode::SDR) ? 69442 : 69441;
  if (auto curveInfo = AddInfoLabelButton(groupParams, ID_CURVE, 69433, SettingLevel::Basic,
                                          g_localizeStrings.Get(curveLabel)))
    curveInfo->SetEnabled(false);

  // SDR OSD/subtitle brightness in absolute nits.
  if (m_mode == AmlDisplayProfileMode::SDR)
  {
    const int osdMax = aml_sdr_osd_limit_nits(eff.maxLumNits);
    if (auto sOsd = AddSlider(groupParams, ID_SDR_OSD, 69434, SettingLevel::Basic,
                              std::clamp(eff.sdrOsdNits, 20, osdMax),
                              "{:d} nit", 20, 10, osdMax, 69434))
    {
      sOsd->SetHelp(69507);
      sOsd->SetEnabled(editable);
    }
  }
}

void CGUIDialogAmlDisplayDeviceSettings::RefreshReadOnlySummaries()
{
  ScopedBoolFlag guard(m_syncingControls);
  const AmlDisplayProfileConfig eff = EffectiveDisplayConfig();
  if (auto p = std::dynamic_pointer_cast<CSettingString>(GetSetting(ID_PRIM_INFO)))
    p->SetValue(FormatPrimariesSummary(eff));
  if (auto w = std::dynamic_pointer_cast<CSettingString>(GetSetting(ID_WP_INFO)))
    w->SetValue(FormatWhitePointSummary(eff));
  UpdateSettings();
}

void CGUIDialogAmlDisplayDeviceSettings::RefreshSdrMappingFloor(const AmlDisplayProfileConfig& eff)
{
  if (const auto floor = std::dynamic_pointer_cast<CSettingString>(GetSetting(ID_SDR_MAPPING_FLOOR)))
  {
    ScopedBoolFlag guard(m_syncingControls);
    floor->SetValue(FormatSdrMappingFloor(eff));
    if (const auto ctrl = GetSettingControl(ID_SDR_MAPPING_FLOOR))
      ctrl->UpdateFromSetting(true);
  }
}

void CGUIDialogAmlDisplayDeviceSettings::UpdateSdrOsdSliderBoundsInPlace(
    const AmlDisplayProfileConfig& eff)
{
  if (m_mode != AmlDisplayProfileMode::SDR)
    return;

  ScopedBoolFlag guard(m_syncingControls);
  const int newMax = aml_sdr_osd_limit_nits(eff.maxLumNits);
  const int newVal = std::clamp(eff.sdrOsdNits, 20, newMax);
  if (m_draft.overrideEnabled)
    m_draft.sdrOsdNits = std::clamp(m_draft.sdrOsdNits, 20, aml_sdr_osd_limit_nits(m_draft.maxLumNits));

  if (auto sOsd = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_SDR_OSD)))
  {
    const int curMax = sOsd->GetMaximum();
    if (newMax >= curMax)
    {
      sOsd->SetMaximum(newMax);
      sOsd->SetValue(newVal);
    }
    else
    {
      sOsd->SetValue(newVal);
      sOsd->SetMaximum(newMax);
    }
    sOsd->SetEnabled(m_draft.overrideEnabled);
  }

  if (auto ctrl = GetSettingControl(ID_SDR_OSD))
  {
    if (auto* slider = dynamic_cast<CGUISettingsSliderControl*>(ctrl->GetControl()))
    {
      // SetRange resets the underlying slider thumb position; restore interval and value right after.
      slider->SetRange(20, newMax);
      slider->SetIntInterval(10);
      slider->SetIntValue(newVal);
    }
    ctrl->UpdateFromSetting(false);
  }
}

void CGUIDialogAmlDisplayDeviceSettings::SyncControlsFromDraft(bool syncAllValues)
{
  ScopedBoolFlag guard(m_syncingControls);
  const AmlDisplayProfileConfig eff = EffectiveDisplayConfig();
  const bool editable = m_draft.overrideEnabled;
  const bool showCustomPrim = editable && (m_draft.gamut == AML_GAMUT_CUSTOM);
  const bool showCustomWp = editable && (m_draft.wpPreset == AML_WP_CUSTOM);

  if (syncAllValues)
  {
    if (auto s = std::dynamic_pointer_cast<CSettingBool>(GetSetting(ID_OVERRIDE)))
      s->SetValue(m_draft.overrideEnabled);
    if (auto s = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_HDMI_FORMAT)))
      s->SetValue(m_draft.hdmiFormat);
  }

  if (auto s = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_GAMUT)))
  {
    if (syncAllValues)
      s->SetValue(eff.gamut);
    s->SetEnabled(editable);
  }

  const char* primIds[6] = {ID_PRIM_RX, ID_PRIM_RY, ID_PRIM_GX, ID_PRIM_GY, ID_PRIM_BX, ID_PRIM_BY};
  for (int i = 0; i < 6; ++i)
  {
    if (auto s = std::dynamic_pointer_cast<CSettingNumber>(GetSetting(primIds[i])))
    {
      if (syncAllValues)
        s->SetValue(m_draft.customPrimaries[i]);
      s->SetEnabled(editable);
      s->SetVisible(showCustomPrim);
    }
  }

  if (auto s = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_MAX_LUM)))
  {
    if (syncAllValues)
      s->SetValue(eff.maxLumNits);
    s->SetEnabled(editable);
  }

  if (auto s = std::dynamic_pointer_cast<CSettingNumber>(GetSetting(ID_MIN_LUM)))
  {
    if (syncAllValues)
      s->SetValue(eff.minLumNits);
    s->SetEnabled(editable);
  }

  if (auto s = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_WP_PRESET)))
  {
    if (syncAllValues)
      s->SetValue(eff.wpPreset);
    s->SetEnabled(editable);
  }

  if (auto s = std::dynamic_pointer_cast<CSettingNumber>(GetSetting(ID_WP_X)))
  {
    if (syncAllValues)
      s->SetValue(m_draft.wpX);
    s->SetEnabled(editable);
    s->SetVisible(showCustomWp);
  }
  if (auto s = std::dynamic_pointer_cast<CSettingNumber>(GetSetting(ID_WP_Y)))
  {
    if (syncAllValues)
      s->SetValue(m_draft.wpY);
    s->SetEnabled(editable);
    s->SetVisible(showCustomWp);
  }

  if (auto p = std::dynamic_pointer_cast<CSettingString>(GetSetting(ID_PRIM_INFO)))
    p->SetValue(FormatPrimariesSummary(eff));
  if (auto w = std::dynamic_pointer_cast<CSettingString>(GetSetting(ID_WP_INFO)))
    w->SetValue(FormatWhitePointSummary(eff));

  RefreshSdrMappingFloor(eff);
  UpdateSdrOsdSliderBoundsInPlace(eff);
  UpdateSettings();

  if (auto* group = dynamic_cast<CGUIControlGroupList*>(GetControl(CONTROL_SETTINGS_LIST_ID)))
    group->SetInvalid();
}

void CGUIDialogAmlDisplayDeviceSettings::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting || m_syncingControls)
    return;

  CGUIDialogSettingsManualBase::OnSettingChanged(setting);
  const std::string& id = setting->GetId();

  if (id == ID_OVERRIDE)
  {
    m_draft.overrideEnabled = std::static_pointer_cast<const CSettingBool>(setting)->GetValue();
    SyncControlsFromDraft(true);
    return;
  }

  if (id == ID_HDMI_FORMAT)
  {
    const int maxFmt = (m_mode == AmlDisplayProfileMode::DV)
                           ? static_cast<int>(AML_HDMI_FMT_444_12BIT)
                           : (m_mode == AmlDisplayProfileMode::HDR
                                  ? static_cast<int>(AML_HDMI_FMT_422_10BIT)
                                  : static_cast<int>(AML_HDMI_FMT_444_8BIT));
    m_draft.hdmiFormat = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 0, maxFmt);
    return;
  }

  if (!m_draft.overrideEnabled)
    return;

  if (id == ID_GAMUT)
  {
    m_draft.gamut = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 0, 6);
    SyncControlsFromDraft(false);
  }
  else if (id == ID_PRIM_RX) { m_draft.customPrimaries[0] = std::static_pointer_cast<const CSettingNumber>(setting)->GetValue(); RefreshReadOnlySummaries(); }
  else if (id == ID_PRIM_RY) { m_draft.customPrimaries[1] = std::static_pointer_cast<const CSettingNumber>(setting)->GetValue(); RefreshReadOnlySummaries(); }
  else if (id == ID_PRIM_GX) { m_draft.customPrimaries[2] = std::static_pointer_cast<const CSettingNumber>(setting)->GetValue(); RefreshReadOnlySummaries(); }
  else if (id == ID_PRIM_GY) { m_draft.customPrimaries[3] = std::static_pointer_cast<const CSettingNumber>(setting)->GetValue(); RefreshReadOnlySummaries(); }
  else if (id == ID_PRIM_BX) { m_draft.customPrimaries[4] = std::static_pointer_cast<const CSettingNumber>(setting)->GetValue(); RefreshReadOnlySummaries(); }
  else if (id == ID_PRIM_BY) { m_draft.customPrimaries[5] = std::static_pointer_cast<const CSettingNumber>(setting)->GetValue(); RefreshReadOnlySummaries(); }
  else if (id == ID_MAX_LUM)
  {
    const int maxUpper = (m_mode == AmlDisplayProfileMode::SDR) ? AML_SDR_DISPLAY_PEAK_MAX_NITS : 10000;
    m_draft.maxLumNits = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(),
                                   AML_DISPLAY_PEAK_MIN_NITS, maxUpper);
    if (m_mode == AmlDisplayProfileMode::SDR)
    {
      const auto eff = EffectiveDisplayConfig();
      RefreshSdrMappingFloor(eff);
      UpdateSdrOsdSliderBoundsInPlace(eff);
    }
  }
  else if (id == ID_MIN_LUM)
  {
    m_draft.minLumNits =
        std::clamp(std::static_pointer_cast<const CSettingNumber>(setting)->GetValue(), 0.0, 1.00);
  }
  else if (id == ID_WP_PRESET)
  {
    m_draft.wpPreset = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 0, 4);
    SyncControlsFromDraft(false);
  }
  else if (id == ID_WP_X) { m_draft.wpX = std::clamp(static_cast<double>(std::static_pointer_cast<const CSettingNumber>(setting)->GetValue()), 0.20, 0.45); RefreshReadOnlySummaries(); }
  else if (id == ID_WP_Y) { m_draft.wpY = std::clamp(static_cast<double>(std::static_pointer_cast<const CSettingNumber>(setting)->GetValue()), 0.20, 0.45); RefreshReadOnlySummaries(); }
  else if (id == ID_SDR_OSD)
    m_draft.sdrOsdNits = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(),
                                   20, aml_sdr_osd_limit_nits(m_draft.maxLumNits));
}

void CGUIDialogAmlDisplayDeviceSettings::OnSettingAction(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting)
    return;

  CGUIDialogSettingsManualBase::OnSettingAction(setting);
  if (setting->GetId() == ID_PROJ_CALC && m_mode == AmlDisplayProfileMode::SDR)
  {
    int appliedNits = m_draft.maxLumNits;
    if (CGUIDialogAmlProjectorCalc::Show(appliedNits))
    {
      m_draft.overrideEnabled = true;
      m_draft.maxLumNits = std::clamp(appliedNits, AML_DISPLAY_PEAK_MIN_NITS, AML_SDR_DISPLAY_PEAK_MAX_NITS);
      SyncControlsFromDraft(true);
      if (const auto ctrl = GetSettingControl(ID_MAX_LUM))
        SET_CONTROL_FOCUS(ctrl->GetID(), 0);
    }
  }
}

void CGUIDialogAmlDisplayDeviceSettings::OnResetSettings()
{
  m_draft = aml_default_display_profile(m_mode);
  m_wasReset = true;
  SyncControlsFromDraft(true);

  const int focused = GetFocusedControlID();
  const auto cur = GetSettingControl(focused);
  if (!cur || !cur->GetControl() || !cur->GetControl()->IsVisible() ||
      cur->GetControl()->IsDisabled())
  {
    if (const auto ctrl = GetSettingControl(ID_OVERRIDE))
      SET_CONTROL_FOCUS(ctrl->GetID(), 0);
  }
}

bool CGUIDialogAmlDisplayDeviceSettings::Save()
{
  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  if (!settings || settings->GetSettingsManager()->GetLoadGeneration() != m_loadGeneration)
    return false;

  int errId = 0;
  if (aml_commit_display_profile_dialog(
          m_mode, m_initialProfile, m_draft, m_wasReset, m_outPendingHdmiFormat, &errId))
    return true;

  if (errId > 0)
  {
    CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning,
                                         g_localizeStrings.Get(69401),
                                         g_localizeStrings.Get(errId));
  }
  return false;
}

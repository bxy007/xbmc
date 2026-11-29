/*
 *  Copyright (C) 2026 Team CoreELEC / avdvplus
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "GUIDialogAmlProjectorCalc.h"

#include "ServiceBroker.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIControlGroupList.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "guilib/WindowIDs.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingsManager.h"
#include "settings/windows/GUIControlSettings.h"
#include "utils/AMLUtils.h"
#include "utils/StringUtils.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>

namespace
{
constexpr int CONTROL_SETTINGS_LIST_ID = 5;

constexpr const char* ID_PROJ_SIZE = "aml.proj.size";
constexpr const char* ID_PROJ_ASPECT = "aml.proj.aspect";
constexpr const char* ID_PROJ_GAIN_PRESET = "aml.proj.gain.preset";
constexpr const char* ID_PROJ_GAIN_CUSTOM = "aml.proj.gain.custom";
constexpr const char* ID_PROJ_LUMENS = "aml.proj.lumens";
constexpr const char* ID_PROJ_AREA = "aml.proj.area";
constexpr const char* ID_PROJ_RESULT = "aml.proj.result";
constexpr const char* ID_PROJ_HINT = "aml.proj.hint";

constexpr double kPi = 3.14159265358979323846;
constexpr double kNitsPerFl = 3.4262591;

void AspectRatioPair(int aspectIdx, double& w, double& h)
{
  switch (aspectIdx)
  {
    case 1: w = 2.35; h = 1.0; break;
    case 2: w = 2.39; h = 1.0; break;
    case 3: w = 16.0; h = 10.0; break;
    case 4: w = 4.0;  h = 3.0; break;
    case 0:
    default: w = 16.0; h = 9.0; break;
  }
}
} // namespace

CGUIDialogAmlProjectorCalc::CGUIDialogAmlProjectorCalc()
  : CGUIDialogSettingsManualBase(WINDOW_DIALOG_AML_PROJ_CALC, "DialogSettings.xml")
{
}

bool CGUIDialogAmlProjectorCalc::Show(int& outAppliedNits)
{
  auto* dialog = CServiceBroker::GetGUI()->GetWindowManager().GetWindow<CGUIDialogAmlProjectorCalc>(
      WINDOW_DIALOG_AML_PROJ_CALC);
  if (!dialog)
    return false;

  dialog->Open();
  if (!dialog->IsConfirmed())
    return false;

  outAppliedNits = dialog->m_appliedNits;
  return true;
}

void CGUIDialogAmlProjectorCalc::OnInitWindow()
{
  if (const auto s = CServiceBroker::GetSettingsComponent()->GetSettings())
  {
    std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
    m_loadGeneration = s->GetSettingsManager()->GetLoadGeneration();
    m_sizeInches = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE), 40, 300);
    m_aspectIdx = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT), 0, 4);
    m_gainPreset = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET), 0, 6);
    m_customGain = std::clamp(s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM), 0.30, 3.00);
    m_lumens = std::clamp(s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS), 50, 10000);
  }
  m_initSizeInches = m_sizeInches;
  m_initAspectIdx = m_aspectIdx;
  m_initGainPreset = m_gainPreset;
  m_initCustomGain = m_customGain;
  m_initLumens = m_lumens;
  m_wasReset = false;
  CGUIDialogSettingsManualBase::OnInitWindow();
}

double CGUIDialogAmlProjectorCalc::EffectiveGain() const
{
  switch (m_gainPreset)
  {
    case 0: return 0.6;
    case 1: return 0.8;
    case 2: return 1.0;
    case 3: return 1.1;
    case 4: return 1.2;
    case 5: return 1.5;
    case 6:
    default: return std::clamp(m_customGain, 0.30, 3.00);
  }
}

void CGUIDialogAmlProjectorCalc::ComputeResult(double& widthM,
                                               double& heightM,
                                               double& areaM2,
                                               double& rawNits,
                                               double& rawFl,
                                               int& appliedNits) const
{
  double aw = 16.0, ah = 9.0;
  AspectRatioPair(m_aspectIdx, aw, ah);
  const double diagM = std::clamp(m_sizeInches, 40, 300) * 0.0254;
  const double hyp = std::hypot(aw, ah);
  widthM = diagM * (aw / hyp);
  heightM = diagM * (ah / hyp);
  areaM2 = widthM * heightM;
  const double gain = EffectiveGain();
  const double lumens = std::clamp(m_lumens, 50, 10000);
  rawNits = (areaM2 > 1e-6) ? ((lumens * gain) / (kPi * areaM2)) : 100.0;
  rawFl = rawNits / kNitsPerFl;
  appliedNits = std::clamp(static_cast<int>(std::lround(rawNits)), AML_DISPLAY_PEAK_MIN_NITS,
                          AML_SDR_DISPLAY_PEAK_MAX_NITS);
}

std::string CGUIDialogAmlProjectorCalc::FormatAreaText() const
{
  double w = 0, h = 0, a = 0, nits = 0, fl = 0;
  int applied = 100;
  ComputeResult(w, h, a, nits, fl, applied);
  char buf[96];
  std::snprintf(buf, sizeof(buf), "%.2f m^2 (%.2fm x %.2fm)", a, w, h);
  return std::string(buf);
}

std::string CGUIDialogAmlProjectorCalc::FormatResultText() const
{
  double w = 0, h = 0, a = 0, nits = 0, fl = 0;
  int applied = 100;
  ComputeResult(w, h, a, nits, fl, applied);
  if (nits < AML_DISPLAY_PEAK_MIN_NITS)
    return StringUtils::Format("{:.1f} nit ({:.1f} fL) -> {} nit ({})",
                               nits, fl, applied, g_localizeStrings.Get(69508));
  if (nits > AML_SDR_DISPLAY_PEAK_MAX_NITS)
    return StringUtils::Format("{:.1f} nit ({:.1f} fL) -> {} nit ({})",
                               nits, fl, applied, g_localizeStrings.Get(69509));
  return StringUtils::Format("{:.1f} nit ({:.1f} fL) -> {} nit", nits, fl, applied);
}

void CGUIDialogAmlProjectorCalc::SetupView()
{
  CGUIDialogSettingsManualBase::SetupView();
  SetHeading(69460);
  SET_CONTROL_HIDDEN(CONTROL_SETTINGS_CUSTOM_BUTTON);
  SET_CONTROL_LABEL(CONTROL_SETTINGS_OKAY_BUTTON, 186);
  SET_CONTROL_LABEL(CONTROL_SETTINGS_CANCEL_BUTTON, 222);
}

void CGUIDialogAmlProjectorCalc::InitializeSettings()
{
  CGUIDialogSettingsManualBase::InitializeSettings();

  const auto category = AddCategory("amlprojcalc", -1);
  if (!category)
    return;

  const auto groupIn = AddGroup(category);
  if (!groupIn)
    return;

  AddEdit(groupIn, ID_PROJ_SIZE, 69461, SettingLevel::Basic,
          m_sizeInches, 40, 1, 300, false, 69461);

  IntegerSettingOptions aspects = {
      {"16:9", 0},
      {"2.35:1", 1},
      {"2.39:1", 2},
      {"16:10", 3},
      {"4:3", 4},
  };
  AddList(groupIn, ID_PROJ_ASPECT, 69462, SettingLevel::Basic, m_aspectIdx, aspects, 69462);

  TranslatableIntegerSettingOptions gains = {
      {69468, 0},
      {69469, 1},
      {69470, 2},
      {69471, 3},
      {69472, 4},
      {69473, 5},
      {69474, 6},
  };
  AddList(groupIn, ID_PROJ_GAIN_PRESET, 69463, SettingLevel::Basic, m_gainPreset, gains, 69463);

  // Keep custom gain resident and toggle visibility in-place to avoid tearing down active controls.
  if (auto gain = AddEdit(groupIn, ID_PROJ_GAIN_CUSTOM, 69464, SettingLevel::Basic,
                          static_cast<float>(m_customGain), 0.30f, 0.05f, 3.00f, false, 69464))
  {
    gain->SetMinimum(0.30);
    gain->SetVisible(m_gainPreset == 6);
  }

  AddEdit(groupIn, ID_PROJ_LUMENS, 69465, SettingLevel::Basic,
          m_lumens, 50, 50, 10000, false, 69465);

  const auto groupOut = AddGroup(category);
  if (!groupOut)
    return;

  if (auto area = AddInfoLabelButton(groupOut, ID_PROJ_AREA, 69466, SettingLevel::Basic, FormatAreaText()))
    area->SetEnabled(false);
  if (auto res = AddInfoLabelButton(groupOut, ID_PROJ_RESULT, 69467, SettingLevel::Basic, FormatResultText()))
    res->SetEnabled(false);
  if (auto hint = AddInfoLabelButton(groupOut, ID_PROJ_HINT, 69475, SettingLevel::Basic, ""))
    hint->SetEnabled(false);
}

void CGUIDialogAmlProjectorCalc::RefreshComputedInfo()
{
  m_syncingControls = true;
  if (auto s = std::dynamic_pointer_cast<CSettingString>(GetSetting(ID_PROJ_AREA)))
    s->SetValue(FormatAreaText());
  if (auto s = std::dynamic_pointer_cast<CSettingString>(GetSetting(ID_PROJ_RESULT)))
    s->SetValue(FormatResultText());
  m_syncingControls = false;
  UpdateSettings();
  if (auto* group = dynamic_cast<CGUIControlGroupList*>(GetControl(CONTROL_SETTINGS_LIST_ID)))
    group->SetInvalid();
}

void CGUIDialogAmlProjectorCalc::SyncControlsFromState()
{
  m_syncingControls = true;
  if (auto s = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_PROJ_SIZE)))
    s->SetValue(m_sizeInches);
  if (auto s = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_PROJ_ASPECT)))
    s->SetValue(m_aspectIdx);
  if (auto s = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_PROJ_GAIN_PRESET)))
    s->SetValue(m_gainPreset);
  if (auto s = std::dynamic_pointer_cast<CSettingNumber>(GetSetting(ID_PROJ_GAIN_CUSTOM)))
  {
    s->SetValue(m_customGain);
    s->SetVisible(m_gainPreset == 6);
  }
  if (auto s = std::dynamic_pointer_cast<CSettingInt>(GetSetting(ID_PROJ_LUMENS)))
    s->SetValue(m_lumens);
  m_syncingControls = false;
  RefreshComputedInfo();
}

void CGUIDialogAmlProjectorCalc::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting || m_syncingControls)
    return;

  CGUIDialogSettingsManualBase::OnSettingChanged(setting);
  const std::string& id = setting->GetId();
  if (id == ID_PROJ_SIZE)
  {
    m_sizeInches = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 40, 300);
    RefreshComputedInfo();
  }
  else if (id == ID_PROJ_ASPECT)
  {
    m_aspectIdx = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 0, 4);
    RefreshComputedInfo();
  }
  else if (id == ID_PROJ_GAIN_PRESET)
  {
    m_gainPreset = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 0, 6);
    if (auto sp = GetSetting(ID_PROJ_GAIN_CUSTOM))
      sp->SetVisible(m_gainPreset == 6);
    RefreshComputedInfo();
  }
  else if (id == ID_PROJ_GAIN_CUSTOM)
  {
    m_customGain = std::clamp(static_cast<double>(std::static_pointer_cast<const CSettingNumber>(setting)->GetValue()), 0.30, 3.00);
    RefreshComputedInfo();
  }
  else if (id == ID_PROJ_LUMENS)
  {
    m_lumens = std::clamp(std::static_pointer_cast<const CSettingInt>(setting)->GetValue(), 50, 10000);
    RefreshComputedInfo();
  }
}

void CGUIDialogAmlProjectorCalc::OnResetSettings()
{
  m_sizeInches = 120;
  m_aspectIdx = 0;
  m_gainPreset = 2;
  m_customGain = 1.0;
  m_lumens = 1500;
  m_wasReset = true;
  SyncControlsFromState();

  const int focused = GetFocusedControlID();
  const auto cur = GetSettingControl(focused);
  if (!cur || !cur->GetControl() || !cur->GetControl()->IsVisible() ||
      cur->GetControl()->IsDisabled())
  {
    if (const auto ctrl = GetSettingControl(ID_PROJ_GAIN_PRESET))
      SET_CONTROL_FOCUS(ctrl->GetID(), 0);
  }
}

bool CGUIDialogAmlProjectorCalc::Save()
{
  if (const auto s = CServiceBroker::GetSettingsComponent()->GetSettings())
  {
    if (s->GetSettingsManager()->GetLoadGeneration() != m_loadGeneration)
      return false;

    int prevSize = 0;
    int prevAspect = 0;
    int prevGainPreset = 0;
    double prevCustomGain = 1.0;
    int prevLumens = 1500;
    bool chgSize = false;
    bool chgAspect = false;
    bool chgGainPreset = false;
    bool chgCustomGain = false;
    bool chgLumens = false;
    int finalSize = 100;
    int finalAspect = 0;
    int finalGainPreset = 0;
    double finalCustomGain = 1.0;
    int finalLumens = 1500;
    bool wroteSize = false, wroteAspect = false, wroteGainPreset = false;
    bool wroteCustomGain = false, wroteLumens = false;
    uint64_t verSize = 0, verAspect = 0, verGainPreset = 0, verCustomGain = 0, verLumens = 0;
    {
      std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
      prevSize = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE);
      prevAspect = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT);
      prevGainPreset = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET);
      prevCustomGain = s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM);
      prevLumens = s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS);

      chgSize = m_wasReset || (m_sizeInches != m_initSizeInches);
      chgAspect = m_wasReset || (m_aspectIdx != m_initAspectIdx);
      chgGainPreset = m_wasReset || (m_gainPreset != m_initGainPreset);
      chgCustomGain = m_wasReset || (std::abs(m_customGain - m_initCustomGain) > 1e-9);
      chgLumens = m_wasReset || (m_lumens != m_initLumens);

      finalSize = std::clamp(chgSize ? m_sizeInches : prevSize, 40, 300);
      finalAspect = std::clamp(chgAspect ? m_aspectIdx : prevAspect, 0, 4);
      finalGainPreset = std::clamp(chgGainPreset ? m_gainPreset : prevGainPreset, 0, 6);
      finalCustomGain = std::clamp(chgCustomGain ? m_customGain : prevCustomGain, 0.30, 3.00);
      finalLumens = std::clamp(chgLumens ? m_lumens : prevLumens, 50, 10000);

      wroteSize = chgSize && (finalSize != prevSize);
      wroteAspect = chgAspect && (finalAspect != prevAspect);
      wroteGainPreset = chgGainPreset && (finalGainPreset != prevGainPreset);
      wroteCustomGain = chgCustomGain && (std::abs(finalCustomGain - prevCustomGain) > 1e-9);
      wroteLumens = chgLumens && (finalLumens != prevLumens);

      if (CSettingsManager* mgr = s->GetSettingsManager())
        mgr->BeginTransaction();
      if (wroteSize)
      {
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE, finalSize);
        verSize = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE);
      }
      if (wroteAspect)
      {
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT, finalAspect);
        verAspect = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT);
      }
      if (wroteGainPreset)
      {
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET, finalGainPreset);
        verGainPreset = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET);
      }
      if (wroteCustomGain)
      {
        s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM, finalCustomGain);
        verCustomGain = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM);
      }
      if (wroteLumens)
      {
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS, finalLumens);
        verLumens = aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS);
      }
      if (CSettingsManager* mgr = s->GetSettingsManager())
        mgr->EndTransaction();
      if (wroteSize || wroteAspect || wroteGainPreset || wroteCustomGain || wroteLumens)
        aml_projector_settings_version().fetch_add(1, std::memory_order_acq_rel);
    }

    // Persist outside aml_settings_commit_mutex() so Save() never creates a lock cycle with
    // WebServer stop / HTTP JSON-RPC threads. Roll back each field independently only if still
    // owned by this commit (matching per-field version + written value).
    if (!s->Save())
    {
      std::lock_guard<std::recursive_mutex> amlLock(aml_settings_commit_mutex());
      if (s->GetSettingsManager()->GetLoadGeneration() != m_loadGeneration)
        return false;
      bool anyRolledBack = false;
      if (CSettingsManager* mgr = s->GetSettingsManager())
        mgr->BeginTransaction();
      if (wroteSize &&
          aml_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE) == verSize &&
          s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE) == finalSize)
      {
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE, prevSize);
        aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_SIZE);
        anyRolledBack = true;
      }
      if (wroteAspect &&
          aml_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT) == verAspect &&
          s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT) == finalAspect)
      {
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT, prevAspect);
        aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_ASPECT);
        anyRolledBack = true;
      }
      if (wroteGainPreset &&
          aml_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET) == verGainPreset &&
          s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET) == finalGainPreset)
      {
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET, prevGainPreset);
        aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_PRESET);
        anyRolledBack = true;
      }
      if (wroteCustomGain &&
          aml_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM) == verCustomGain &&
          s->GetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM) == finalCustomGain)
      {
        s->SetNumber(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM, prevCustomGain);
        aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_GAIN_CUSTOM);
        anyRolledBack = true;
      }
      if (wroteLumens &&
          aml_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS) == verLumens &&
          s->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS) == finalLumens)
      {
        s->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS, prevLumens);
        aml_bump_setting_field_version(CSettings::SETTING_COREELEC_AMLOGIC_DV_DISPLAY_SDR_PROJ_LUMENS);
        anyRolledBack = true;
      }
      if (CSettingsManager* mgr = s->GetSettingsManager())
        mgr->EndTransaction();
      if (anyRolledBack)
        aml_projector_settings_version().fetch_add(1, std::memory_order_acq_rel);
      return false;
    }

    // Compute applied nits from the exact merged parameters that were saved.
    m_sizeInches = finalSize;
    m_aspectIdx = finalAspect;
    m_gainPreset = finalGainPreset;
    m_customGain = finalCustomGain;
    m_lumens = finalLumens;
    double w = 0, h = 0, a = 0, nits = 0, fl = 0;
    ComputeResult(w, h, a, nits, fl, m_appliedNits);
    return true;
  }
  return false;
}

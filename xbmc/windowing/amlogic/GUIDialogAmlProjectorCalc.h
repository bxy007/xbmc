/*
 *  Copyright (C) 2026 Team CoreELEC / avdvplus
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "settings/dialogs/GUIDialogSettingsManualBase.h"

#include <cstdint>

class CGUIDialogAmlProjectorCalc : public CGUIDialogSettingsManualBase
{
public:
  CGUIDialogAmlProjectorCalc();
  ~CGUIDialogAmlProjectorCalc() override = default;

  static bool Show(int& outAppliedNits);

protected:
  void OnInitWindow() override;

  // specializations of CGUIDialogSettingsBase
  bool AllowResettingSettings() const override { return true; }
  bool Save() override;
  void OnResetSettings() override;
  void SetupView() override;

  // specializations of CGUIDialogSettingsManualBase
  void InitializeSettings() override;
  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;

private:
  double EffectiveGain() const;
  void ComputeResult(double& widthM, double& heightM, double& areaM2, double& rawNits, double& rawFl, int& appliedNits) const;
  std::string FormatAreaText() const;
  std::string FormatResultText() const;
  void RefreshComputedInfo();
  void SyncControlsFromState();

  bool m_syncingControls{false};
  bool m_wasReset{false};
  int m_sizeInches{120};
  int m_aspectIdx{0};     // 0=16:9, 1=2.35:1, 2=2.39:1, 3=16:10, 4=4:3
  int m_gainPreset{2};    // 0=0.6, 1=0.8, 2=1.0, 3=1.1, 4=1.2, 5=1.5, 6=Custom
  double m_customGain{1.0};
  int m_lumens{1500};
  uint64_t m_loadGeneration{0};
  int m_initSizeInches{120};
  int m_initAspectIdx{0};
  int m_initGainPreset{2};
  double m_initCustomGain{1.0};
  int m_initLumens{1500};
  int m_appliedNits{100};
};

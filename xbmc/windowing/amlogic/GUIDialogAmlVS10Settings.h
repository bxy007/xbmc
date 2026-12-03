/*
 *  Copyright (C) 2026 Team CoreELEC / avdvplus
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "settings/dialogs/GUIDialogSettingsManualBase.h"

#include <cstdint>

class CGUIDialogAmlVS10Settings : public CGUIDialogSettingsManualBase
{
public:
  CGUIDialogAmlVS10Settings();
  ~CGUIDialogAmlVS10Settings() override = default;

  static bool Show();

  void AllocResources(bool forceLoad = false) override;
  bool OnMessage(CGUIMessage& message) override;

protected:
  void OnInitWindow() override;

  // specializations of CGUIDialogSettingsBase
  bool AllowResettingSettings() const override { return true; }
  void OnClick(const BaseSettingControlPtr& control) override;
  bool Save() override;
  void OnResetSettings() override;
  void SetupView() override;

  // specializations of CGUIDialogSettingsManualBase
  void InitializeSettings() override;
  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;

private:
  void SyncControlsFromState();

  std::string m_loadedSkinId;
  bool m_syncingControls{false};
  bool m_wasReset{false};
  bool m_managedHdr{false};
  int m_sdr8{5};
  int m_sdr10{5};
  int m_hdr10{5};
  bool m_hdr10DynamicL1{false};
  int m_hdr10plus{5};
  int m_hdr10PlusPeak{4};
  int m_vividPq{5};
  int m_vividHlg{5};
  int m_hdrhlg{5};
  int m_dv{0};
  int m_sdrBoost{0};
  int m_sdrSrcMaxNits{1000};
  uint64_t m_loadGeneration{0};
  int m_initSdr8{5};
  int m_initSdr10{5};
  int m_initHdr10{5};
  bool m_initHdr10DynamicL1{false};
  int m_initHdr10plus{5};
  int m_initHdr10PlusPeak{4};
  int m_initVividPq{5};
  int m_initVividHlg{5};
  int m_initHdrhlg{5};
  int m_initDv{0};
  int m_initSdrBoost{0};
  int m_initSdrSrcMaxNits{1000};
};

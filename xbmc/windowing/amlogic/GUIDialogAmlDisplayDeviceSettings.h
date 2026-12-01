/*
 *  Copyright (C) 2026 Team CoreELEC / avdvplus
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "settings/dialogs/GUIDialogSettingsManualBase.h"
#include "utils/AMLUtils.h"

#include <cstdint>
#include <optional>
#include <string>

class CGUIDialogAmlDisplayDeviceSettings : public CGUIDialogSettingsManualBase
{
public:
  CGUIDialogAmlDisplayDeviceSettings();
  ~CGUIDialogAmlDisplayDeviceSettings() override = default;

  static bool Show(AmlDisplayProfileMode mode,
                   std::optional<AmlPendingDesktopHdmiFormatPreview>* outPendingHdmiFormat = nullptr);

  void AllocResources(bool forceLoad = false) override;
  bool OnMessage(CGUIMessage& message) override;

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
  void OnSettingAction(const std::shared_ptr<const CSetting>& setting) override;

private:
  AmlDisplayProfileConfig EffectiveDisplayConfig() const;
  std::string BuildEdidSummary() const;
  std::string FormatPrimariesSummary(const AmlDisplayProfileConfig& eff) const;
  std::string FormatWhitePointSummary(const AmlDisplayProfileConfig& eff) const;
  void RefreshReadOnlySummaries();
  void RefreshSdrMappingFloor(const AmlDisplayProfileConfig& eff);
  void UpdateSdrOsdSliderBoundsInPlace(const AmlDisplayProfileConfig& eff);
  void SyncControlsFromDraft(bool syncAllValues);
  std::string m_loadedSkinId;
  uint64_t m_loadGeneration{0};
  bool m_syncingControls{false};
  bool m_wasReset{false};
  std::optional<AmlPendingDesktopHdmiFormatPreview>* m_outPendingHdmiFormat{nullptr};

  AmlDisplayProfileMode m_mode{AmlDisplayProfileMode::DV};
  AmlDisplayEdidInfo m_edid;
  AmlDisplayProfileConfig m_initialProfile;
  AmlDisplayProfileConfig m_draft;
};

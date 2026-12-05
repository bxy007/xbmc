/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace AML
{
struct PlaybackResources
{
  uint64_t outputGeneration{0};
  bool perfGovernorsActive{false};

  PlaybackResources Take() { return std::exchange(*this, {}); }
};

struct VideoGeometry
{
  std::array<int, 4> axis{};
  int screenMode{-1};

  bool Matches(const VideoGeometry& other) const
  {
    return axis == other.axis && screenMode == other.screenMode;
  }
};

struct PvrKeepState
{
  enum class FrameClass { None, Normal, DiPw, DiPost, Other };

  FrameClass frameClass;
  bool local;
  bool keepOk;
  bool firstFrame;

  bool EligibleClass() const
  {
    return frameClass == FrameClass::Normal || frameClass == FrameClass::DiPw;
  }

  bool CanHold(bool interlaced) const
  {
    return !local && firstFrame && EligibleClass() &&
           (!interlaced || frameClass == FrameClass::DiPw);
  }

  bool IsKept() const { return local && keepOk && !firstFrame && EligibleClass(); }
  bool HasToggled() const { return !local && firstFrame && EligibleClass(); }
};

inline std::optional<PvrKeepState> ParsePvrKeepState(std::string_view line)
{
  if (!line.empty() && line.back() == '\n')
    line.remove_suffix(1);

  constexpr std::string_view prefix = "class=";
  const auto separator = line.find(' ');
  if (line.substr(0, prefix.size()) != prefix || separator == line.npos)
    return std::nullopt;

  using Class = PvrKeepState::FrameClass;
  constexpr std::pair<std::string_view, Class> classes[] = {
      {"none", Class::None}, {"normal", Class::Normal}, {"di_pw", Class::DiPw},
      {"di_post", Class::DiPost}, {"other", Class::Other}};
  const auto name = line.substr(prefix.size(), separator - prefix.size());
  for (const auto& [label, frameClass] : classes)
  {
    if (name != label)
      continue;

    line.remove_prefix(separator);
    const auto readFlag = [&line](std::string_view key) -> std::optional<bool> {
      if (line.size() <= key.size() || line.substr(0, key.size()) != key)
        return std::nullopt;
      const auto flag = line[key.size()];
      line.remove_prefix(key.size() + 1);
      if (flag != '0' && flag != '1')
        return std::nullopt;
      return flag == '1';
    };
    const auto local = readFlag(" local=");
    const auto keep = readFlag(" keep_ok=");
    const auto first = readFlag(" first_frame=");
    if (local && keep && first && line.empty())
      return PvrKeepState{frameClass, *local, *keep, *first};
    break;
  }
  return std::nullopt;
}

// The caller serializes state changes with provider teardown and VD1 submissions.
class VideoHandoff
{
public:
  using Clock = std::chrono::steady_clock;
  static constexpr auto TIMEOUT = std::chrono::seconds(10);
  static constexpr auto POST_OPEN_TIMEOUT = std::chrono::seconds(3);
  enum class Stage { Idle, Requested, Probing, Held, WaitingForOpen, WaitingForFrame, Submitted };
  enum class Result { Pending, Complete, Expired };
  enum class ResetResult { Continue, Probe, Hold, Discard, Failed };

  uint64_t Begin(Clock::time_point now)
  {
    if (m_stage != Stage::Idle)
      return 0;
    m_stage = Stage::Requested;
    m_deadline = now + TIMEOUT;
    return ++m_generation;
  }

  bool Is(uint64_t generation, Stage stage) const
  {
    return IsActive(generation) && m_stage == stage;
  }

  bool IsActive(uint64_t generation) const
  {
    return generation != 0 && generation == m_generation && m_stage != Stage::Idle;
  }

  uint64_t ActiveGeneration() const { return m_stage == Stage::Idle ? 0 : m_generation; }

  uint64_t RetainedOutput() const { return m_playback.outputGeneration; }

  bool HasKeptFrame(uint64_t generation) const
  {
    return IsActive(generation) && m_stage >= Stage::Probing;
  }

  bool ResetNeedsBlackout(uint64_t generation,
                          bool previousOutgoingHold,
                          bool incomingBeforeFirstToggle) const
  {
    return previousOutgoingHold || incomingBeforeFirstToggle ||
           (generation && !Is(generation, Stage::Requested));
  }

  static ResetResult AfterReset(uint64_t generation,
                                bool discardRequired,
                                bool resetSucceeded,
                                std::optional<bool> keepVerified)
  {
    if (!resetSucceeded)
      return ResetResult::Failed;
    if (discardRequired || keepVerified == false)
      return ResetResult::Discard;
    if (!generation)
      return ResetResult::Continue;
    return keepVerified == true ? ResetResult::Hold : ResetResult::Probe;
  }

  bool Probe(uint64_t generation) { return Advance(generation, Stage::Requested, Stage::Probing); }

  // The ordinary blackout close has already discarded the probed frame.
  bool FinishProbe(uint64_t generation)
  {
    return Advance(generation, Stage::Probing, Stage::Idle);
  }

  bool Hold(uint64_t generation)
  {
    return Advance(generation, Stage::Requested, Stage::Held);
  }

  bool ProviderClosed(uint64_t generation, PlaybackResources& outgoing)
  {
    if (!Advance(generation, Stage::Held, Stage::WaitingForOpen))
      return false;
    m_playback = outgoing.Take();
    return true;
  }

  std::optional<PlaybackResources> ProviderOpened(uint64_t generation,
                                                  PlaybackResources& incoming,
                                                  Clock::time_point now)
  {
    if (!Advance(generation, Stage::WaitingForOpen, Stage::WaitingForFrame))
      return std::nullopt;
    auto redundant = incoming.Take();
    incoming = m_playback.Take();
    m_deadline = std::min(m_deadline, now + POST_OPEN_TIMEOUT);
    return redundant;
  }

  bool FrameSubmitted(uint64_t generation)
  {
    return Advance(generation, Stage::WaitingForFrame, Stage::Submitted);
  }

  void Complete(uint64_t generation) { Advance(generation, Stage::Submitted, Stage::Idle); }

  template<typename FreeFrame>
  std::optional<PlaybackResources> Cancel(uint64_t generation, FreeFrame freeFrame)
  {
    if (!IsActive(generation))
      return std::nullopt;
    if (HasKeptFrame(generation))
      freeFrame();
    m_stage = Stage::Idle;
    return m_playback.Take();
  }

  void BlockPresentation(uint64_t generation)
  {
    m_blockedGeneration = std::max(m_blockedGeneration, generation);
  }

  bool CanPresent(uint64_t generation) const
  {
    return !generation || generation > m_blockedGeneration;
  }

  Result Check(uint64_t generation, Clock::time_point now, bool frameToggled) const
  {
    if (frameToggled && Is(generation, Stage::Submitted))
      return Result::Complete;
    return IsActive(generation) && now >= m_deadline ? Result::Expired : Result::Pending;
  }

private:
  bool Advance(uint64_t generation, Stage from, Stage to)
  {
    if (!Is(generation, from))
      return false;
    m_stage = to;
    return true;
  }

  uint64_t m_generation{0};
  uint64_t m_blockedGeneration{0};
  Stage m_stage{Stage::Idle};
  Clock::time_point m_deadline{};
  PlaybackResources m_playback;
};

class VideoVisibility
{
public:
  void Invalidate() { m_disabled = -1; }
  bool AwaitingLayerEnabled() const { return m_verifyLayerEnabled; }

  template<typename Write, typename LayerEnabled>
  bool Set(bool show, bool force, Write write, LayerEnabled layerEnabled)
  {
    const int disabled = show ? 0 : 1;
    const bool verify = show && m_verifyLayerEnabled;
    if (!force && !verify && m_disabled == disabled)
      return true;
    if (!write(disabled))
    {
      Invalidate();
      return false;
    }
    m_disabled = disabled;
    if (verify && layerEnabled())
      m_verifyLayerEnabled = false;
    return true;
  }

  template<typename Free, typename Write>
  void HideKeptFrame(Free freeFrame, Write writeVisibility)
  {
    freeFrame();
    Invalidate();
    Set(false, true, writeVisibility, [] { return false; });
    m_verifyLayerEnabled = true;
  }

private:
  int m_disabled{-1};
  bool m_verifyLayerEnabled{false};
};
} // namespace AML

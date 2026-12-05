/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/DVDCodecs/Video/AMLVideoHandoff.h"

#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using namespace std::chrono_literals;
using Handoff = AML::VideoHandoff;
using Stage = Handoff::Stage;
using Result = Handoff::Result;
using ResetResult = Handoff::ResetResult;
using FrameClass = AML::PvrKeepState::FrameClass;
constexpr Handoff::Clock::time_point START{};
} // namespace

TEST(TestAMLVideoHandoff, FreshSwitchProbesAndOrdinaryCloseDiscardsTheFrame)
{
  Handoff handoff;
  const auto gen = handoff.Begin(START);
  ASSERT_FALSE(handoff.ResetNeedsBlackout(gen, false, false));
  EXPECT_EQ(Handoff::AfterReset(gen, false, true, std::nullopt), ResetResult::Probe);
  ASSERT_TRUE(handoff.Probe(gen));
  EXPECT_TRUE(handoff.Is(gen, Stage::Probing));
  EXPECT_TRUE(handoff.HasKeptFrame(gen));
  EXPECT_FALSE(handoff.Hold(gen));

  AML::PlaybackResources outgoing{42, true};
  EXPECT_FALSE(handoff.ProviderClosed(gen, outgoing));
  EXPECT_EQ(outgoing.outputGeneration, 42u);
  EXPECT_TRUE(outgoing.perfGovernorsActive);
  EXPECT_EQ(handoff.RetainedOutput(), 0u);

  ASSERT_TRUE(handoff.FinishProbe(gen));
  EXPECT_FALSE(handoff.IsActive(gen));
  EXPECT_FALSE(handoff.HasKeptFrame(gen));
  AML::PlaybackResources incoming{43, false};
  EXPECT_FALSE(handoff.ProviderOpened(gen, incoming, START + 1s));
  EXPECT_EQ(incoming.outputGeneration, 43u);
  EXPECT_FALSE(incoming.perfGovernorsActive);
  EXPECT_FALSE(handoff.Cancel(gen, [] { ADD_FAILURE() << "Frame was discarded by close"; }));
}

TEST(TestAMLVideoHandoff, CancelRequestedHasNoKeeperSideEffects)
{
  Handoff handoff;
  const auto gen = handoff.Begin(START);
  EXPECT_FALSE(handoff.HasKeptFrame(gen));
  EXPECT_TRUE(handoff.Cancel(gen, [] { ADD_FAILURE() << "Reset has not run"; }));
  EXPECT_FALSE(handoff.IsActive(gen));
  EXPECT_TRUE(handoff.ResetNeedsBlackout(gen, false, false));
}

TEST(TestAMLVideoHandoff, CancelProbeFreesAndHidesOnce)
{
  for (const std::string_view reason : {"cancel", "error", "stop", "display loss", "supersession"})
  {
    SCOPED_TRACE(reason);
    Handoff handoff;
    AML::VideoVisibility visibility;
    const auto gen = handoff.Begin(START);
    ASSERT_TRUE(handoff.Probe(gen));
    if (reason == "stop" || reason == "supersession")
      handoff.BlockPresentation(gen);

    std::vector<int> operations;
    const auto cancel = [&] {
      visibility.HideKeptFrame([&] { operations.push_back(2); }, [&](int disabled) {
        operations.push_back(disabled);
        return true;
      });
    };
    const auto released = handoff.Cancel(gen, cancel);
    ASSERT_TRUE(released);
    EXPECT_EQ(released->outputGeneration, 0u);
    EXPECT_FALSE(released->perfGovernorsActive);
    EXPECT_FALSE(handoff.Cancel(gen, cancel));
    EXPECT_FALSE(handoff.FinishProbe(gen));
    EXPECT_EQ(operations, (std::vector{2, 1}));
    if (reason == "stop" || reason == "supersession")
    {
      EXPECT_FALSE(handoff.CanPresent(gen));
    }
    const auto next = handoff.Begin(START + 1s);
    EXPECT_TRUE(handoff.CanPresent(next));
    EXPECT_FALSE(handoff.Cancel(gen, cancel));
    EXPECT_TRUE(handoff.Is(next, Stage::Requested));
  }
}

TEST(TestAMLVideoHandoff, InheritedFramesAndCanceledRequestsRequireBlackout)
{
  Handoff handoff;
  const auto gen = handoff.Begin(START);
  EXPECT_FALSE(handoff.ResetNeedsBlackout(gen, false, false));
  EXPECT_TRUE(handoff.ResetNeedsBlackout(gen, true, false));
  EXPECT_TRUE(handoff.ResetNeedsBlackout(gen, false, true));
  EXPECT_TRUE(handoff.ResetNeedsBlackout(0, true, false));
  EXPECT_TRUE(handoff.ResetNeedsBlackout(0, false, true));
  EXPECT_FALSE(handoff.ResetNeedsBlackout(0, false, false));
  EXPECT_TRUE(handoff.Cancel(gen, [] {}));
  EXPECT_TRUE(handoff.ResetNeedsBlackout(gen, false, false));
  const auto next = handoff.Begin(START + 1s);
  EXPECT_TRUE(handoff.ResetNeedsBlackout(gen, false, false));
  EXPECT_FALSE(handoff.ResetNeedsBlackout(next, false, false));
}

TEST(TestAMLVideoHandoff, ResetResultRequiresKeepVerificationAndPrioritizesFailure)
{
  EXPECT_EQ(Handoff::AfterReset(1, false, true, true), ResetResult::Hold);
  EXPECT_EQ(Handoff::AfterReset(1, false, true, false), ResetResult::Discard);
  EXPECT_EQ(Handoff::AfterReset(1, true, true, std::nullopt), ResetResult::Discard);
  EXPECT_EQ(Handoff::AfterReset(0, false, true, std::nullopt), ResetResult::Continue);
  EXPECT_EQ(Handoff::AfterReset(0, false, false, std::nullopt), ResetResult::Failed);
  EXPECT_EQ(Handoff::AfterReset(1, false, false, std::nullopt), ResetResult::Failed);
  EXPECT_EQ(Handoff::AfterReset(1, true, false, std::nullopt), ResetResult::Failed);
  EXPECT_EQ(Handoff::AfterReset(1, false, false, true), ResetResult::Failed);
}

TEST(TestAMLVideoHandoff, TotalDeadlineExpiresHeldAndProbingAtTenSeconds)
{
  for (const bool held : {true, false})
  {
    SCOPED_TRACE(held ? "Held" : "Probing");
    Handoff handoff;
    const auto gen = handoff.Begin(START);
    ASSERT_TRUE(held ? handoff.Hold(gen) : handoff.Probe(gen));
    EXPECT_EQ(handoff.Check(gen, START + 8740ms, false), Result::Pending);
    EXPECT_EQ(handoff.Check(gen, START + 9999ms, false), Result::Pending);
    ASSERT_EQ(handoff.Check(gen, START + 10s, false), Result::Expired);

    AML::VideoVisibility visibility;
    int freed = 0;
    std::vector<int> writes;
    const auto cancel = [&] {
      visibility.HideKeptFrame([&] { ++freed; }, [&](int disabled) {
        writes.push_back(disabled);
        return true;
      });
    };
    ASSERT_TRUE(handoff.Cancel(gen, cancel));
    EXPECT_FALSE(handoff.IsActive(gen));
    EXPECT_FALSE(handoff.Cancel(gen, cancel));
    EXPECT_EQ(freed, 1);
    EXPECT_EQ(writes, std::vector{1});
  }
}

TEST(TestAMLVideoHandoff, ProviderOpenTightensDeadlineAndTransfersTheLease)
{
  constexpr std::pair<std::chrono::milliseconds, std::chrono::milliseconds> deadlines[] = {
      {2s, 5s}, {6s, 9s}, {8740ms, 10s}};
  for (const auto& [open, expiry] : deadlines)
  {
    SCOPED_TRACE(::testing::Message() << "provider opens at " << open.count() << " ms");
    Handoff handoff;
    AML::PlaybackResources outgoing{41, true};
    AML::PlaybackResources incoming{42, true};
    const auto gen = handoff.Begin(START);
    ASSERT_TRUE(handoff.Hold(gen));
    ASSERT_TRUE(handoff.ProviderClosed(gen, outgoing));
    EXPECT_EQ(outgoing.outputGeneration, 0u);
    EXPECT_FALSE(outgoing.perfGovernorsActive);
    EXPECT_EQ(handoff.RetainedOutput(), 41u);
    EXPECT_FALSE(handoff.ProviderOpened(gen + 1, incoming, START + open));

    const auto redundant = handoff.ProviderOpened(gen, incoming, START + open);
    ASSERT_TRUE(redundant);
    EXPECT_EQ(redundant->outputGeneration, 42u);
    EXPECT_TRUE(redundant->perfGovernorsActive);
    EXPECT_EQ(incoming.outputGeneration, 41u);
    EXPECT_TRUE(incoming.perfGovernorsActive);
    EXPECT_EQ(handoff.RetainedOutput(), 0u);
    EXPECT_EQ(handoff.Check(gen, START + expiry - 1ms, false), Result::Pending);
    EXPECT_EQ(handoff.Check(gen, START + expiry, false), Result::Expired);

    int freed = 0;
    const auto released = handoff.Cancel(gen, [&] { ++freed; });
    ASSERT_TRUE(released);
    EXPECT_EQ(freed, 1);
    EXPECT_EQ(released->outputGeneration, 0u);
    EXPECT_FALSE(released->perfGovernorsActive);
    EXPECT_EQ(incoming.outputGeneration, 41u);
    EXPECT_TRUE(handoff.CanPresent(gen));
  }
}

TEST(TestAMLVideoHandoff, CancelBeforeProviderOpenReleasesTheRetainedLease)
{
  Handoff handoff;
  const auto gen = handoff.Begin(START);
  AML::PlaybackResources outgoing{42, true};
  ASSERT_TRUE(handoff.Hold(gen));
  ASSERT_TRUE(handoff.ProviderClosed(gen, outgoing));
  int freed = 0;
  const auto released = handoff.Cancel(gen, [&] { ++freed; });
  ASSERT_TRUE(released);
  EXPECT_EQ(freed, 1);
  EXPECT_EQ(released->outputGeneration, 42u);
  EXPECT_TRUE(released->perfGovernorsActive);
  EXPECT_FALSE(handoff.Cancel(gen, [&] { ++freed; }));
  EXPECT_EQ(freed, 1);
}

TEST(TestAMLVideoHandoff, MultipleSubmissionsWaitForToggleAndTakeoverWinsDeadline)
{
  Handoff handoff;
  const auto gen = handoff.Begin(START);
  AML::PlaybackResources outgoing{42, true}, incoming;
  ASSERT_TRUE(handoff.Hold(gen));
  EXPECT_FALSE(handoff.FrameSubmitted(gen));
  ASSERT_TRUE(handoff.ProviderClosed(gen, outgoing));
  ASSERT_TRUE(handoff.ProviderOpened(gen, incoming, START + 8740ms));
  EXPECT_TRUE(handoff.Is(gen, Stage::WaitingForFrame));
  const auto toggled = AML::ParsePvrKeepState("class=normal local=0 keep_ok=0 first_frame=1");
  ASSERT_TRUE(toggled);
  EXPECT_EQ(handoff.Check(gen, START + 8740ms, toggled->HasToggled()), Result::Pending);

  EXPECT_TRUE(handoff.FrameSubmitted(gen));
  for (const auto elapsed : {9999ms, 10000ms})
  {
    EXPECT_FALSE(handoff.FrameSubmitted(gen));
    EXPECT_TRUE(handoff.Is(gen, Stage::Submitted));
    EXPECT_EQ(handoff.Check(gen, START + elapsed, false),
              elapsed < 10s ? Result::Pending : Result::Expired);
  }
  EXPECT_EQ(handoff.Check(gen, START + 10s, toggled->HasToggled()), Result::Complete);
  handoff.Complete(gen);
  EXPECT_FALSE(handoff.IsActive(gen));
  EXPECT_FALSE(handoff.Cancel(gen, [] { ADD_FAILURE() << "Replacement has taken over"; }));
  EXPECT_EQ(incoming.outputGeneration, 42u);
}

TEST(TestAMLVideoHandoff, VisibilityRetriesUntilVd1IsEnabled)
{
  AML::VideoVisibility visibility;
  std::vector<int> writes;
  bool enabled = false;
  bool canWrite = true;
  int reads = 0;
  const auto write = [&](int disabled) {
    writes.push_back(disabled);
    return canWrite;
  };
  const auto read = [&] {
    ++reads;
    return enabled;
  };
  ASSERT_TRUE(visibility.Set(true, false, write, read));
  visibility.HideKeptFrame([&] { writes.push_back(2); }, write);
  EXPECT_TRUE(visibility.AwaitingLayerEnabled());
  visibility.Invalidate(); // Decoder or display state changed after cancellation.
  canWrite = false;
  EXPECT_FALSE(visibility.Set(true, false, write, read));
  canWrite = true;
  EXPECT_TRUE(visibility.Set(true, false, write, read));
  EXPECT_TRUE(visibility.Set(true, false, write, read));
  EXPECT_TRUE(visibility.AwaitingLayerEnabled());
  enabled = true;
  EXPECT_TRUE(visibility.Set(true, false, write, read));
  EXPECT_FALSE(visibility.AwaitingLayerEnabled());
  EXPECT_TRUE(visibility.Set(true, false, write, read));
  EXPECT_EQ(writes, (std::vector{0, 2, 1, 0, 0, 0, 0}));
  EXPECT_EQ(reads, 3);
}

TEST(TestAMLVideoHandoff, ExpiredSubmissionKeepsIncomingPlaybackAndIgnoresLateTakeover)
{
  Handoff handoff;
  const auto gen = handoff.Begin(START);
  AML::PlaybackResources outgoing{42, true}, incoming;
  ASSERT_TRUE(handoff.Hold(gen));
  ASSERT_TRUE(handoff.ProviderClosed(gen, outgoing));
  ASSERT_TRUE(handoff.ProviderOpened(gen, incoming, START + 2s));
  ASSERT_TRUE(handoff.FrameSubmitted(gen));

  int freed = 0;
  EXPECT_EQ(handoff.Check(gen, START + 5s, false), Result::Expired);
  ASSERT_TRUE(handoff.Cancel(gen, [&] { ++freed; }));
  handoff.Complete(gen);
  EXPECT_FALSE(handoff.IsActive(gen));
  EXPECT_FALSE(handoff.Cancel(gen, [&] { ++freed; }));
  EXPECT_EQ(freed, 1);
  EXPECT_EQ(incoming.outputGeneration, 42u);
  EXPECT_TRUE(handoff.CanPresent(gen));
}

TEST(TestAMLVideoHandoff, ParsesEveryFrameClass)
{
  constexpr std::pair<std::string_view, FrameClass> states[] = {
      {"class=none local=0 keep_ok=0 first_frame=0\n", FrameClass::None},
      {"class=normal local=0 keep_ok=0 first_frame=1\n", FrameClass::Normal},
      {"class=di_pw local=0 keep_ok=0 first_frame=1\n", FrameClass::DiPw},
      {"class=di_post local=0 keep_ok=0 first_frame=1\n", FrameClass::DiPost},
      {"class=other local=0 keep_ok=0 first_frame=1\n", FrameClass::Other}};
  for (const auto& [line, frameClass] : states)
  {
    const auto state = AML::ParsePvrKeepState(line);
    ASSERT_TRUE(state);
    EXPECT_EQ(state->frameClass, frameClass);
    EXPECT_FALSE(state->local);
    EXPECT_FALSE(state->keepOk);
    const bool eligible = frameClass == FrameClass::Normal || frameClass == FrameClass::DiPw;
    EXPECT_EQ(state->CanHold(false), eligible);
    EXPECT_EQ(state->CanHold(true), frameClass == FrameClass::DiPw);
    EXPECT_EQ(state->HasToggled(), eligible);
    EXPECT_FALSE(state->IsKept());
  }
}

TEST(TestAMLVideoHandoff, KeeperVerificationRequiresLocalFrameAndSuccessfulKeep)
{
  const auto held = AML::ParsePvrKeepState("class=di_pw local=1 keep_ok=1 first_frame=0");
  ASSERT_TRUE(held);
  EXPECT_TRUE(held->IsKept());
  EXPECT_FALSE(held->HasToggled());
  EXPECT_FALSE(held->CanHold(true));

  for (const std::string_view line : {"class=normal local=1 keep_ok=0 first_frame=0",
                                      "class=normal local=0 keep_ok=1 first_frame=0",
                                      "class=normal local=1 keep_ok=1 first_frame=1",
                                      "class=di_post local=1 keep_ok=1 first_frame=0"})
  {
    const auto state = AML::ParsePvrKeepState(line);
    ASSERT_TRUE(state);
    EXPECT_FALSE(state->IsKept());
    EXPECT_FALSE(state->HasToggled());
  }
}

TEST(TestAMLVideoHandoff, RejectsMissingAndMalformedSnapshots)
{
  for (const std::string_view line : {"", "\n", "class=normal local=0",
                                      "class=unknown local=0 keep_ok=0 first_frame=1",
                                      "class=normal local=2 keep_ok=0 first_frame=1",
                                      "class=normal local=00 keep_ok=0 first_frame=1",
                                      "class=normal local=0 kept=0 first_frame=1",
                                      "class=normal local=0 keep_ok=0 first_frame=1 junk",
                                      "class=normal local=0 keep_ok=0 first_frame=1\n\n"})
  {
    SCOPED_TRACE(line);
    EXPECT_FALSE(AML::ParsePvrKeepState(line));
  }
}

/**
 * @file tests/unit/test_sunshinesvc_state.cpp
 * @brief Tests for the GUI agent, Sunshine.exe lifecycle and session binding policies used by sunshinesvc.
 */
#include "src/config_session_binding.h"
#include <tools/sunshinesvc_state.h>

#include <array>
#include <gtest/gtest.h>

TEST(SessionBinding, MissingOrInvalidSettingUsesConsoleCapture) {
  using namespace config_session_binding;
  EXPECT_EQ(default_mode, mode_e::console);
  EXPECT_EQ(parse_or_default(""), mode_e::console);
  EXPECT_EQ(parse_or_default("invalid"), mode_e::console);
  EXPECT_EQ(parse_or_default("0"), mode_e::automatic);
  EXPECT_EQ(parse_or_default("1"), mode_e::console);
  EXPECT_EQ(parse_or_default("\"0\""), mode_e::automatic);
  EXPECT_EQ(parse_or_default("00"), mode_e::automatic);
  EXPECT_EQ(parse_or_default("0x0"), mode_e::automatic);
  EXPECT_EQ(parse_or_default("0x1"), mode_e::console);
  EXPECT_EQ(parse_or_default("2"), mode_e::console);
}

TEST(SessionBinding, RdpGuiDoesNotMoveConsoleCaptureOrItsUserToken) {
  using namespace config_session_binding;
  constexpr std::uint32_t console = 3;
  constexpr std::uint32_t rdp = 1;
  const auto targets = select_sessions(mode_e::console, console, rdp);
  const auto default_targets = select_sessions(default_mode, console, rdp);
  EXPECT_EQ(default_targets.capture, console);
  EXPECT_EQ(default_targets.gui, rdp);
  EXPECT_EQ(targets.capture, console);
  EXPECT_EQ(targets.gui, rdp);
  EXPECT_EQ(user_token_session(user_token_purpose_e::capture, mode_e::console, console, rdp), console);
  EXPECT_EQ(user_token_session(user_token_purpose_e::gui, mode_e::console, console, rdp), rdp);
}

TEST(SessionBinding, GuiLoginAndLogoutDoNotChangeConsoleCapture) {
  using namespace config_session_binding;
  const auto before = select_sessions(mode_e::console, 3, invalid_session_id);
  const auto connected = select_sessions(mode_e::console, 3, 1);
  const auto disconnected = select_sessions(mode_e::console, 3, invalid_session_id);
  EXPECT_EQ(before.capture, connected.capture);
  EXPECT_EQ(connected.capture, disconnected.capture);
  EXPECT_EQ(before.gui, invalid_session_id);
  EXPECT_EQ(connected.gui, 1U);
  EXPECT_EQ(disconnected.gui, invalid_session_id);
  EXPECT_EQ(user_token_session(user_token_purpose_e::gui, mode_e::console, 3, invalid_session_id), invalid_session_id);

  const auto connect = update_sessions(mode_e::console, 3, invalid_session_id, 3, 1, false);
  EXPECT_TRUE(connect.update_gui);
  EXPECT_FALSE(connect.restart_capture);
  EXPECT_FALSE(connect.retry);
  const auto disconnect = update_sessions(mode_e::console, 3, 1, 3, invalid_session_id, false);
  EXPECT_TRUE(disconnect.update_gui);
  EXPECT_FALSE(disconnect.restart_capture);
  EXPECT_FALSE(disconnect.retry);
}

TEST(SessionBinding, TransientQueriesDoNotMoveTheWrongSession) {
  using namespace config_session_binding;
  const auto console = update_sessions(mode_e::console, 3, 1, 3, invalid_session_id, true);
  EXPECT_FALSE(console.update_gui);
  EXPECT_FALSE(console.restart_capture);
  EXPECT_TRUE(console.retry);

  const auto changed_console = update_sessions(mode_e::console, 3, 1, 4, invalid_session_id, true);
  EXPECT_TRUE(changed_console.restart_capture);
  EXPECT_FALSE(changed_console.update_gui);
  EXPECT_TRUE(changed_console.retry);

  const auto automatic = update_sessions(mode_e::automatic, 1, 1, 3, invalid_session_id, true);
  EXPECT_FALSE(automatic.update_gui);
  EXPECT_FALSE(automatic.restart_capture);
  EXPECT_TRUE(automatic.retry);

  const auto no_console = update_sessions(mode_e::console, 3, 1, invalid_session_id, 1, false);
  EXPECT_FALSE(no_console.restart_capture);
  EXPECT_TRUE(no_console.retry);
}

TEST(SessionBinding, ExplicitAutomaticCaptureFollowsTheInteractiveSession) {
  using namespace config_session_binding;
  const auto connected = select_sessions(mode_e::automatic, 3, 1);
  EXPECT_EQ(connected.capture, 1U);
  EXPECT_EQ(connected.gui, 1U);
  EXPECT_EQ(user_token_session(user_token_purpose_e::capture, mode_e::automatic, 3, 1), 1U);
  const auto rdp_connected = update_sessions(mode_e::automatic, 3, invalid_session_id, 3, 1, false);
  EXPECT_TRUE(rdp_connected.update_gui);
  EXPECT_TRUE(rdp_connected.restart_capture);
  EXPECT_FALSE(rdp_connected.retry);

  const auto no_user = select_sessions(mode_e::automatic, 3, invalid_session_id);
  EXPECT_EQ(no_user.capture, 3U);
  EXPECT_EQ(no_user.gui, invalid_session_id);
}

TEST(GuiRestartBackoff, BacksOffRepeatedFailures) {
  sunshinesvc::GuiRestartBackoff backoff;
  constexpr std::array expected { 1000U, 2000U, 4000U, 8000U, 16000U, 30000U, 30000U };

  for (std::size_t index = 0; index < expected.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(backoff.next_delay(), expected[index]);
  }
}

TEST(GuiRestartBackoff, ResetsOnlyAfterStableRuntime) {
  sunshinesvc::GuiRestartBackoff backoff;

  EXPECT_EQ(backoff.next_delay(), 1000U);
  EXPECT_EQ(backoff.next_delay(), 2000U);
  EXPECT_EQ(backoff.next_delay(sunshinesvc::GUI_RESTART_STABLE_RUNTIME_MS - 1), 4000U);
  EXPECT_EQ(backoff.next_delay(sunshinesvc::GUI_RESTART_STABLE_RUNTIME_MS), 1000U);
  EXPECT_EQ(backoff.next_delay(), 2000U);
}

TEST(GuiRestartBackoff, ExplicitResetStartsAtInitialDelay) {
  sunshinesvc::GuiRestartBackoff backoff;

  EXPECT_EQ(backoff.next_delay(), 1000U);
  EXPECT_EQ(backoff.next_delay(), 2000U);
  backoff.reset();
  EXPECT_EQ(backoff.next_delay(), 1000U);
}

TEST(CoreRestartBackoff, BacksOffRepeatedFailures) {
  sunshinesvc::CoreRestartBackoff backoff;
  constexpr std::array expected { 3000U, 6000U, 12000U, 24000U, 48000U, 60000U, 60000U };

  for (std::size_t index = 0; index < expected.size(); ++index) {
    SCOPED_TRACE(index);
    EXPECT_EQ(backoff.next_delay(), expected[index]);
  }
}

TEST(CoreRestartBackoff, StartsAtTheInitialDelay) {
  sunshinesvc::CoreRestartBackoff backoff;

  EXPECT_EQ(backoff.next_delay(), sunshinesvc::CORE_RESTART_INITIAL_DELAY_MS);
}

TEST(CoreRestartBackoff, SaturatesAtTheCeiling) {
  sunshinesvc::CoreRestartBackoff backoff;

  // A long-running failure streak must keep hitting the ceiling instead of
  // wrapping back around to a tiny delay.
  for (std::size_t index = 0; index < 64; ++index) {
    SCOPED_TRACE(index);
    EXPECT_LE(backoff.next_delay(), sunshinesvc::CORE_RESTART_MAX_DELAY_MS);
  }
  EXPECT_EQ(backoff.next_delay(), sunshinesvc::CORE_RESTART_MAX_DELAY_MS);
}

TEST(CoreRestartBackoff, ResetsOnlyAfterStableRuntime) {
  sunshinesvc::CoreRestartBackoff backoff;

  EXPECT_EQ(backoff.next_delay(), 3000U);
  EXPECT_EQ(backoff.next_delay(), 6000U);
  EXPECT_EQ(backoff.next_delay(sunshinesvc::CORE_RESTART_STABLE_RUNTIME_MS - 1), 12000U);
  EXPECT_EQ(backoff.next_delay(sunshinesvc::CORE_RESTART_STABLE_RUNTIME_MS), 3000U);
  EXPECT_EQ(backoff.next_delay(), 6000U);
}

TEST(CoreRestartBackoff, ExplicitResetStartsAtInitialDelay) {
  sunshinesvc::CoreRestartBackoff backoff;

  EXPECT_EQ(backoff.next_delay(), 3000U);
  EXPECT_EQ(backoff.next_delay(), 6000U);
  backoff.reset();
  EXPECT_EQ(backoff.next_delay(), 3000U);
}

TEST(ClassifyCoreExit, TreatsOnlyZeroAsACleanStop) {
  EXPECT_EQ(sunshinesvc::classify_core_exit(0), sunshinesvc::CoreExitKind::clean);
  EXPECT_EQ(sunshinesvc::classify_core_exit(1), sunshinesvc::CoreExitKind::failed);
  EXPECT_EQ(sunshinesvc::classify_core_exit(0xFFFFFFFFU), sunshinesvc::CoreExitKind::failed);

  static_assert(sunshinesvc::classify_core_exit(sunshinesvc::CORE_CLEAN_EXIT_CODE) ==
                sunshinesvc::CoreExitKind::clean);
}

TEST(GuiAgentRestartPolicy, CleanExitSuppressesLaunchUntilSupervisionResumes) {
  sunshinesvc::GuiAgentRestartPolicy policy;

  EXPECT_TRUE(policy.launch_allowed());
  policy.suppress_launch();
  EXPECT_FALSE(policy.launch_allowed());
  policy.resume_supervision();
  EXPECT_TRUE(policy.launch_allowed());
}

TEST(GuiAgentCrashLogLimiter, LogsStateChangesAndPeriodicReminders) {
  sunshinesvc::GuiAgentCrashLogLimiter limiter;

  EXPECT_TRUE(limiter.should_log_acquisition(false));
  EXPECT_FALSE(limiter.should_log_acquisition(false));

  EXPECT_TRUE(limiter.should_log_exit(1, 1000, 0));
  EXPECT_TRUE(limiter.should_log_acquisition(false));
  EXPECT_FALSE(limiter.should_log_exit(1, 1000, sunshinesvc::GUI_CRASH_LOG_REMINDER_MS - 1));
  EXPECT_FALSE(limiter.should_log_acquisition(false));
  EXPECT_TRUE(limiter.should_log_exit(1, 1000, sunshinesvc::GUI_CRASH_LOG_REMINDER_MS));
  EXPECT_TRUE(limiter.should_log_acquisition(false));

  EXPECT_TRUE(limiter.should_log_exit(1, 2000, sunshinesvc::GUI_CRASH_LOG_REMINDER_MS + 1));
  EXPECT_TRUE(limiter.should_log_exit(2, 2000, sunshinesvc::GUI_CRASH_LOG_REMINDER_MS + 2));
  EXPECT_TRUE(limiter.should_log_acquisition(false));
  EXPECT_TRUE(limiter.should_log_acquisition(true));

  limiter.reset();
  EXPECT_TRUE(limiter.should_log_acquisition(false));
}

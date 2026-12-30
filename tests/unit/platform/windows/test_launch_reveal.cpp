#include "src/platform/windows/launch_reveal_policy.h"

#include <gtest/gtest.h>

namespace {
  using namespace platf::launch_reveal::policy;
  using namespace std::chrono_literals;

  picture_t solid(const int width, const int height, const std::uint8_t value) {
    return {width, height, std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 3, value)};
  }

  void paint(picture_t &picture, const int left, const int top, const int right, const int bottom, const std::uint8_t value) {
    for (int y = top; y < bottom; ++y) {
      for (int x = left * 3; x < right * 3; ++x) {
        picture.rgb[static_cast<std::size_t>(y) * picture.width * 3 + x] = value;
      }
    }
  }

  observation_t drawn(const clock::time_point now, const double coverage) {
    return {.now = now, .window_present = true, .coverage = coverage, .changed = 0.9, .detail = 0.4};
  }

  TEST(LaunchReveal, ShrinkAveragesEachCell) {
    auto picture = solid(4, 2, 0);
    paint(picture, 2, 0, 4, 2, 200);
    paint(picture, 0, 0, 1, 2, 100);
    const auto small = shrink(picture, 2);
    ASSERT_EQ(small.width, 2);
    ASSERT_EQ(small.height, 1);
    EXPECT_EQ(small.rgb[0], 50);
    EXPECT_EQ(small.rgb[3], 200);
  }

  TEST(LaunchReveal, ChangeIsMeasuredInsideTheWindowOnly) {
    const auto before = solid(64, 36, 30);
    auto after = before;
    paint(after, 0, 0, 32, 36, 200);
    EXPECT_DOUBLE_EQ(*changed_share(before, after, {0, 0, 0.5, 1}), 1.0);
    EXPECT_DOUBLE_EQ(*changed_share(before, after, {0.5, 0, 1, 1}), 0.0);
    EXPECT_DOUBLE_EQ(*changed_share(before, after, {}), 0.5);
    EXPECT_FALSE(changed_share(solid(32, 18, 0), after, {}));
  }

  TEST(LaunchReveal, CursorSizedChangeIsNegligible) {
    const auto before = solid(64, 36, 30);
    auto after = before;
    paint(after, 10, 10, 12, 12, 255);
    EXPECT_LT(*changed_share(before, after, {}), 0.01);
  }

  TEST(LaunchReveal, BlankWindowsHaveNoDetailButALogoDoes) {
    auto picture = solid(64, 36, 0);
    EXPECT_DOUBLE_EQ(detail_share(picture, {}), 0.0);
    EXPECT_DOUBLE_EQ(detail_share(solid(64, 36, 255), {}), 0.0);
    paint(picture, 26, 14, 38, 22, 220);
    EXPECT_GT(detail_share(picture, {}), minimum_detail);
  }

  TEST(LaunchReveal, StoreIdentityComesFromTheIdentityElement) {
    const std::string manifest = "<Package><mp:PhoneIdentity PhoneProductId=\"x\"/>\n<Identity\n  Publisher='CN=A' Name=\"Studio.Game\" Version='1.0.0.0'/></Package>";
    EXPECT_EQ(manifest_identity_name(manifest), "Studio.Game");
    EXPECT_EQ(manifest_identity_name("<Package/>"), "");
    EXPECT_TRUE(package_has_name("studio.game_1.2.3.0_x64__abc", "Studio.Game"));
    EXPECT_FALSE(package_has_name("Studio.GameTools_1.2.3.0_x64__abc", "Studio.Game"));
    EXPECT_FALSE(package_has_name("Studio.Game_1.2.3.0_x64__abc", ""));
  }

  TEST(LaunchReveal, ClassifiesWhyAWindowCannotRevealYet) {
    auto sample = drawn(clock::now(), 1.0);
    EXPECT_EQ(classify(sample, minimum_window_coverage), state_e::ready);
    sample.detail = 0.0;
    EXPECT_EQ(classify(sample, minimum_window_coverage), state_e::blank);
    sample.changed = 0.0;
    EXPECT_EQ(classify(sample, minimum_window_coverage), state_e::unchanged);
    sample.changed.reset();
    EXPECT_EQ(classify(sample, minimum_window_coverage), state_e::waiting_for_picture);
    sample.covered = 0.9;
    EXPECT_EQ(classify(sample, minimum_window_coverage), state_e::window_covered);
    sample.window_present = false;
    EXPECT_EQ(classify(sample, minimum_window_coverage), state_e::no_window);
  }

  TEST(LaunchReveal, MissingBaselineFallsBackToDetail) {
    auto sample = drawn(clock::now(), 1.0);
    sample.changed.reset();
    sample.baseline_missing = true;
    EXPECT_EQ(classify(sample, minimum_window_coverage), state_e::ready);
  }

  TEST(LaunchReveal, ThePictureHasToLastAndRevealsOnce) {
    const auto start = clock::now();
    reveal_t reveal {start, minimum_window_coverage};
    auto blank = drawn(start + 400ms, 0.2);
    blank.detail = 0.0;
    EXPECT_EQ(reveal.update(drawn(start, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 300ms, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(blank), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 500ms, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 900ms, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 1000ms, 0.2)), reveal_t::result_e::reveal);
    EXPECT_EQ(reveal.update(drawn(start + 1100ms, 0.2)), reveal_t::result_e::done);
  }

  TEST(LaunchReveal, FullscreenRuleIgnoresASmallLoadingWindow) {
    const auto start = clock::now();
    reveal_t reveal {start, fullscreen_coverage};
    EXPECT_EQ(reveal.update(drawn(start, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 5s, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.state(), state_e::window_too_small);
    EXPECT_EQ(reveal.update(drawn(start + 6s, 1.0)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 7s, 1.0)), reveal_t::result_e::reveal);
  }

  TEST(LaunchReveal, TimeoutFiresOnceAndALateSignalIsStillReported) {
    const auto start = clock::now();
    reveal_t reveal {start, minimum_window_coverage};
    observation_t nothing;
    nothing.now = start + reveal_timeout;
    EXPECT_EQ(reveal.update(nothing), reveal_t::result_e::timeout);
    EXPECT_EQ(reveal.update(nothing), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 60s, 1.0)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 61s, 1.0)), reveal_t::result_e::reveal);
  }

  TEST(LaunchReveal, AVisibleGameWindowGetsLongerToLoad) {
    const auto start = clock::now();
    reveal_t reveal {start, fullscreen_coverage};
    EXPECT_EQ(reveal.update(drawn(start + reveal_timeout, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + loading_timeout, 0.2)), reveal_t::result_e::timeout);
  }

  TEST(LaunchReveal, DetailIgnoresEdgesAndCursorsButSeesASmallLogo) {
    auto title_bar = solid(64, 36, 255);
    paint(title_bar, 0, 0, 64, 1, 30);
    paint(title_bar, 54, 33, 64, 36, 30);
    paint(title_bar, 30, 20, 31, 21, 30);
    EXPECT_LT(detail_share(title_bar, {}), minimum_detail);
    auto logo = solid(64, 36, 0);
    paint(logo, 29, 17, 35, 19, 90);
    EXPECT_GT(detail_share(logo, {}), minimum_detail);
  }

  TEST(LaunchReveal, MessagesFollowTheLaunch) {
    const auto start = clock::now();
    message_t message {start};
    activity_t activity;
    const auto at = [&](const clock::duration time) {
      activity.now = start + time;
      return message.update(activity);
    };
    EXPECT_FALSE(at(5s));
    EXPECT_EQ(message.shown(), message_e::starting);
    activity.store_idle_since = start + 7s;
    EXPECT_FALSE(at(7s));
    EXPECT_TRUE(at(9s));
    EXPECT_EQ(message.shown(), message_e::waiting_for_store);
    // The store sits there: it may want a click.
    EXPECT_FALSE(at(17s));
    EXPECT_TRUE(at(19s));
    EXPECT_EQ(message.shown(), message_e::needs_attention);
    activity.game_window = true;
    EXPECT_FALSE(at(20s));
    EXPECT_TRUE(at(22s));
    EXPECT_EQ(message.shown(), message_e::loading);
    // Counted from when the game window appeared.
    EXPECT_FALSE(at(32s));
    EXPECT_FALSE(at(50s));
    EXPECT_TRUE(at(52s));
    EXPECT_EQ(message.shown(), message_e::taking_longer);
  }

  TEST(LaunchReveal, ALateGameWindowCountsAsLoadingAgain) {
    const clock::time_point start {};
    message_t message(start);
    message.update({.now = start + 31s});
    message.update({.now = start + 33s});
    EXPECT_EQ(message.shown(), message_e::taking_longer);
    message.update({.now = start + 40s, .game_window = true});
    message.update({.now = start + 42s, .game_window = true});
    EXPECT_EQ(message.shown(), message_e::loading);
    // Loading itself can be slow too, and a window that comes and goes does not start it over.
    message.update({.now = start + 60s});
    message.update({.now = start + 70s, .game_window = true});
    message.update({.now = start + 72s, .game_window = true});
    EXPECT_EQ(message.shown(), message_e::taking_longer);
  }

  TEST(LaunchReveal, WaitsForTheTaskbarToLeaveAFullScreenGame) {
    const auto start = clock::now();
    reveal_t reveal {start, fullscreen_coverage};
    auto sample = drawn(start, 1.0);
    sample.under_taskbar = true;
    sample.frozen = true;
    // A frozen game keeps the taskbar in front for as long as it is frozen.
    for (auto second = 0s; second < 30s; ++second) {
      sample.now = start + second;
      EXPECT_EQ(reveal.update(sample), reveal_t::result_e::waiting);
    }
    EXPECT_EQ(reveal.state(), state_e::under_taskbar);
    EXPECT_EQ(reveal.update(drawn(start + 30s, 1.0)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 30s + required_ready_time, 1.0)), reveal_t::result_e::reveal);
  }

  TEST(LaunchReveal, AStuckTaskbarDoesNotHoldTheSplash) {
    const auto start = clock::now();
    reveal_t reveal {start, fullscreen_coverage};
    auto sample = drawn(start, 1.0);
    sample.under_taskbar = true;
    EXPECT_EQ(reveal.update(sample), reveal_t::result_e::waiting);
    sample.now = start + maximum_taskbar_wait;
    EXPECT_EQ(reveal.update(sample), reveal_t::result_e::reveal);
    EXPECT_EQ(classify(sample, minimum_window_coverage), state_e::ready);
  }

  TEST(LaunchReveal, AMessageBoxFromTheGameAsksForAttention) {
    const auto start = clock::now();
    message_t message {start};
    activity_t activity {.now = start + 5s, .game_window = true, .dialog_since = start + 5s};
    EXPECT_FALSE(message.update(activity));
    activity.now = start + 7s;
    message.update(activity);
    activity.now = start + 9s;
    EXPECT_TRUE(message.update(activity));
    EXPECT_EQ(message.shown(), message_e::needs_attention);
  }

  TEST(LaunchReveal, AShortStepDoesNotFlicker) {
    const auto start = clock::now();
    message_t message {start};
    EXPECT_FALSE(message.update({.now = start + 1s, .store_idle_since = start + 1s}));
    EXPECT_FALSE(message.update({.now = start + 2s}));
    EXPECT_FALSE(message.update({.now = start + 9s}));
    EXPECT_EQ(message.shown(), message_e::starting);
  }

  TEST(LaunchReveal, OnlyALongUnbrokenFreezeIsReported) {
    const auto start = clock::now();
    message_t message {start};
    activity_t activity;
    activity.game_window = true;
    const auto at = [&](const clock::duration time) {
      activity.now = start + time;
      return message.update(activity);
    };
    at(0s);
    EXPECT_TRUE(at(2s));
    activity.frozen_since = start + 3s;
    EXPECT_FALSE(at(17s));
    // A short recovery starts the count again.
    activity.frozen_since = start + 18s;
    EXPECT_FALSE(at(29s));
    EXPECT_EQ(message.shown(), message_e::loading);
    EXPECT_FALSE(at(33s));
    EXPECT_TRUE(at(35s));
    EXPECT_EQ(message.shown(), message_e::not_responding);
    activity.frozen_since.reset();
    EXPECT_FALSE(at(36s));
    EXPECT_TRUE(at(38s));
    EXPECT_EQ(message.shown(), message_e::taking_longer);
  }

  TEST(LaunchReveal, KnowsStoresByProgramOrPackage) {
    EXPECT_EQ(store_name("Steam.exe", ""), "Steam");
    EXPECT_EQ(store_name("anything.exe", "Microsoft.GamingApp_1.0.0.0_x64__8wekyb3d8bbwe"), "Xbox");
    EXPECT_EQ(store_name("notepad.exe", ""), "");
  }

  TEST(LaunchReveal, HistoryKeepsThePictureFromBeforeAStillDesktop) {
    const auto start = clock::now();
    history_t<int> history {3s};
    EXPECT_TRUE(history.empty());
    EXPECT_FALSE(history.at(start));
    history.push(start + 5700ms, 1);
    history.push(start + 8800ms, 2);
    // The desktop stays still until the game window appears five seconds later.
    history.push(start + 14200ms, 3);
    EXPECT_EQ(history.newest(), 3);
    EXPECT_EQ(history.at(start + 13900ms), 2);
    EXPECT_EQ(history.at(start + 14200ms), 3);
    // Entries that a newer old one replaced are dropped.
    EXPECT_FALSE(history.at(start + 5700ms));
  }

  TEST(LaunchReveal, WaitsWhileANewWindowStillShowsTheDesktop) {
    const auto start = clock::now();
    auto desktop = solid(64, 36, 10);
    paint(desktop, 20, 10, 44, 34, 90);
    const auto game = solid(64, 36, 60);
    reveal_t reveal {start, minimum_window_coverage};
    const auto observe = [&](const clock::duration time, const picture_t &picture) {
      auto observation = drawn(start + time, 1.0);
      observation.changed = changed_share(desktop, picture, {});
      observation.detail = 0.2;
      return reveal.update(observation);
    };
    EXPECT_EQ(observe(0s, desktop), reveal_t::result_e::waiting);
    EXPECT_EQ(observe(2s, desktop), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.state(), state_e::unchanged);
    EXPECT_EQ(observe(3s, game), reveal_t::result_e::waiting);
    EXPECT_EQ(observe(4s, game), reveal_t::result_e::reveal);
  }
}  // namespace

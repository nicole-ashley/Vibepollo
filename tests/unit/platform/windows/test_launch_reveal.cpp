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

  TEST(LaunchReveal, NeedsConsecutiveReadyChecksAndFiresOnce) {
    const auto start = clock::now();
    reveal_t reveal {start, minimum_window_coverage};
    auto blank = drawn(start, 0.2);
    blank.detail = 0.0;
    EXPECT_EQ(reveal.update(drawn(start, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(blank), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start, 0.2)), reveal_t::result_e::reveal);
    EXPECT_EQ(reveal.update(drawn(start, 0.2)), reveal_t::result_e::done);
  }

  TEST(LaunchReveal, FullscreenRuleIgnoresASmallLoadingWindow) {
    const auto start = clock::now();
    reveal_t reveal {start, fullscreen_coverage};
    EXPECT_EQ(reveal.update(drawn(start, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start, 0.2)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.state(), state_e::window_too_small);
    EXPECT_EQ(reveal.update(drawn(start, 1.0)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start, 1.0)), reveal_t::result_e::reveal);
  }

  TEST(LaunchReveal, TimeoutFiresOnceAndALateSignalIsStillReported) {
    const auto start = clock::now();
    reveal_t reveal {start, minimum_window_coverage};
    observation_t nothing;
    nothing.now = start + reveal_timeout;
    EXPECT_EQ(reveal.update(nothing), reveal_t::result_e::timeout);
    EXPECT_EQ(reveal.update(nothing), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 60s, 1.0)), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.update(drawn(start + 60s, 1.0)), reveal_t::result_e::reveal);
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
    const auto observe = [&](const picture_t &picture) {
      auto observation = drawn(start, 1.0);
      observation.changed = changed_share(desktop, picture, {});
      observation.detail = 0.2;
      return reveal.update(observation);
    };
    EXPECT_EQ(observe(desktop), reveal_t::result_e::waiting);
    EXPECT_EQ(observe(desktop), reveal_t::result_e::waiting);
    EXPECT_EQ(reveal.state(), state_e::unchanged);
    EXPECT_EQ(observe(game), reveal_t::result_e::waiting);
    EXPECT_EQ(observe(game), reveal_t::result_e::reveal);
  }
}  // namespace

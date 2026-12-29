/**
 * @file src/platform/windows/launch_reveal_policy.h
 * @brief Value-only decisions for "has the launched game drawn its first picture yet?".
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace platf::launch_reveal::policy {
  using clock = std::chrono::steady_clock;

  // A window smaller than this share of the display cannot reveal the stream.
  constexpr double minimum_window_coverage = 0.05;
  // Share of the display that counts as full screen. Leaves room for DWM rounding.
  constexpr double fullscreen_coverage = 0.98;
  // Share of the window's area that must differ from the pre-window picture.
  constexpr double minimum_changed = 0.50;
  // Share of the window's area that must differ from the window's own median colour.
  constexpr double minimum_detail = 0.02;
  // A game window hidden behind another window by more than this cannot reveal.
  constexpr double maximum_covered = 0.50;
  constexpr int required_consecutive_checks = 2;
  constexpr std::chrono::seconds reveal_timeout {45};
  constexpr std::chrono::seconds watch_limit {180};

  /**
   * @brief Tightly packed 8-bit RGB picture.
   */
  struct picture_t {
    int width {0};
    int height {0};
    std::vector<std::uint8_t> rgb;

    [[nodiscard]] bool valid() const {
      return width > 0 && height > 0 && rgb.size() == static_cast<std::size_t>(width) * height * 3;
    }
  };

  /**
   * @brief Part of a display, in 0..1 display-relative coordinates.
   */
  struct area_t {
    double left {0};
    double top {0};
    double right {1};
    double bottom {1};

    [[nodiscard]] double size() const {
      return right > left && bottom > top ? (right - left) * (bottom - top) : 0.0;
    }
  };

  area_t intersect(const area_t &a, const area_t &b);

  /**
   * @brief Box-average a picture down to at most `maximum_width` columns.
   */
  picture_t shrink(const picture_t &source, int maximum_width);

  /**
   * @brief Share of `area` whose colour differs between the two pictures.
   * @return `std::nullopt` when the pictures cannot be compared.
   */
  std::optional<double> changed_share(const picture_t &before, const picture_t &after, const area_t &area);

  /**
   * @brief Share of `area` that differs from its median colour. Near zero for a blank window.
   */
  double detail_share(const picture_t &picture, const area_t &area);

  /**
   * @brief Read the package name from an AppxManifest.xml or MicrosoftGame.config document.
   */
  std::string manifest_identity_name(std::string_view xml);

  /**
   * @brief Whether a package full name (`Name_Version_Arch_Resource_Publisher`) has this name.
   */
  bool package_has_name(std::string_view package_full_name, std::string_view name);

  /**
   * @brief Recent values by time, always keeping one from before the kept period.
   *
   * A still screen produces no new pictures, so the newest old one can be many
   * seconds old and is still what the display showed until the next arrived.
   */
  template<class T>
  class history_t {
  public:
    explicit history_t(const clock::duration kept):
        kept_(kept) {}

    void push(const clock::time_point time, T value) {
      entries_.emplace_back(time, std::move(value));
      while (entries_.size() > 1 && entries_[1].first <= time - kept_) {
        entries_.pop_front();
      }
    }

    /**
     * @brief The newest value that is not newer than `time`.
     */
    [[nodiscard]] std::optional<T> at(const clock::time_point time) const {
      std::optional<T> result;
      for (const auto &[entry_time, value] : entries_) {
        if (entry_time <= time) {
          result = value;
        }
      }
      return result;
    }

    [[nodiscard]] bool empty() const {
      return entries_.empty();
    }

    [[nodiscard]] const T &newest() const {
      return entries_.back().second;
    }

  private:
    clock::duration kept_;
    std::deque<std::pair<clock::time_point, T>> entries_;
  };

  struct observation_t {
    clock::time_point now;
    bool window_present {false};
    double coverage {0};
    double covered {0};
    // Absent when no captured picture is newer than the window.
    std::optional<double> changed;
    std::optional<double> detail;
    // No picture from before the window exists, so `changed` can never be known.
    bool baseline_missing {false};
  };

  enum class state_e {
    no_window,
    window_too_small,
    window_covered,
    waiting_for_picture,
    unchanged,
    blank,
    ready,
  };

  const char *state_name(state_e state);
  state_e classify(const observation_t &observation, double required_coverage);

  /**
   * @brief One reveal rule. Runs once: after it fires it stays revealed.
   */
  class reveal_t {
  public:
    reveal_t(clock::time_point start, double required_coverage):
        start_(start),
        required_coverage_(required_coverage) {}

    enum class result_e {
      waiting,
      reveal,
      timeout,
      done,
    };

    result_e update(const observation_t &observation);

    [[nodiscard]] state_e state() const {
      return state_;
    }

  private:
    clock::time_point start_;
    double required_coverage_;
    int consecutive_ {0};
    bool timed_out_ {false};
    bool revealed_ {false};
    state_e state_ {state_e::no_window};
  };
}  // namespace platf::launch_reveal::policy

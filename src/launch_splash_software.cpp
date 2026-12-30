/**
 * @file src/launch_splash_software.cpp
 * @brief Draws the launch splash in main memory, for encoders without a graphics card.
 */
#include "launch_splash_software.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace launch_splash::software {
  namespace {
    std::uint8_t mix(const int from, const int to, const int alpha) {
      return static_cast<std::uint8_t>((from * (255 - alpha) + to * alpha + 127) / 255);
    }
  }  // namespace

  void blender_t::set(std::shared_ptr<const art::canvas_t> canvas, const strip_t &message) {
    canvas_ = std::move(canvas);
    base_ = canvas_->picture.bgra;
    const int width = canvas_->picture.width;
    const int text = art::text_value(*canvas_);
    auto *out = &base_[static_cast<std::size_t>(message.top) * width * 4];
    for (const int alpha : message.coverage) {
      for (int c = 0; c < 3; ++c) {
        out[c] = mix(out[c], text, alpha);
      }
      out += 4;
    }
    splash_ = base_;
  }

  void blender_t::draw_spinner(const frame_t &frame) {
    const int width = canvas_->picture.width;
    const int height = canvas_->picture.height;
    const double radius = height * canvas_->spinner_radius;
    const double half_width = std::max(radius * 0.0625, 1.0);
    const double center_x = width / 2.0;
    const double center_y = height * canvas_->spinner_y;
    const double reach = radius + half_width + 1;
    const int left = std::clamp(static_cast<int>(center_x - reach), 0, width);
    const int right = std::clamp(static_cast<int>(center_x + reach) + 1, 0, width);
    const int top = std::clamp(static_cast<int>(center_y - reach), 0, height);
    const int bottom = std::clamp(static_cast<int>(center_y + reach) + 1, 0, height);
    const int text = art::text_value(*canvas_);
    for (int y = top; y < bottom; ++y) {
      const auto row = static_cast<std::size_t>(y) * width * 4;
      for (int x = left; x < right; ++x) {
        const auto pixel = row + static_cast<std::size_t>(x) * 4;
        const double dx = x + 0.5 - center_x;
        const double dy = y + 0.5 - center_y;
        const double ring = std::clamp(half_width + 0.5 - std::abs(std::hypot(dx, dy) - radius), 0.0, 1.0);
        // One bright quarter, with its ends smoothed over a pixel.
        const double turn = std::atan2(dx, -dy) / (2 * std::numbers::pi) - frame.spinner_turn + 0.5;
        const double from_middle = std::abs(turn - std::floor(turn) - 0.5);
        const double bright = std::clamp((0.125 - from_middle) * 2 * std::numbers::pi * radius + 0.5, 0.0, 1.0);
        const double alpha = ring * std::lerp(0.28, 0.9, bright) * frame.spinner_opacity;
        for (int c = 0; c < 3; ++c) {
          splash_[pixel + c] = mix(base_[pixel + c], text, static_cast<int>(std::lround(alpha * 255)));
        }
      }
    }
  }

  std::uint8_t *blender_t::draw(const frame_t &frame, const std::uint8_t *captured, const int row_pitch) {
    draw_spinner(frame);
    if (frame.opacity >= 1 && frame.brightness >= 1) {
      return splash_.data();
    }
    output_.resize(splash_.size());
    const auto splash_share = static_cast<unsigned>(std::lround(std::clamp(frame.opacity * frame.brightness, 0.0f, 1.0f) * 256));
    const auto captured_share = captured ? static_cast<unsigned>(std::lround(std::clamp(1 - frame.opacity, 0.0f, 1.0f) * 256)) : 0u;
    const auto row_size = static_cast<std::size_t>(canvas_->picture.width) * 4;
    for (int y = 0; y < canvas_->picture.height; ++y) {
      const auto *splash = &splash_[y * row_size];
      auto *out = &output_[y * row_size];
      if (captured_share == 0) {
        for (std::size_t i = 0; i < row_size; ++i) {
          out[i] = static_cast<std::uint8_t>(splash[i] * splash_share >> 8);
        }
        continue;
      }
      const auto *behind = captured + static_cast<std::ptrdiff_t>(y) * row_pitch;
      for (std::size_t i = 0; i < row_size; ++i) {
        out[i] = static_cast<std::uint8_t>(std::min((splash[i] * splash_share + behind[i] * captured_share) >> 8, 255u));
      }
    }
    return output_.data();
  }
}  // namespace launch_splash::software

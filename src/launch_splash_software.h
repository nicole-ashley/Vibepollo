/**
 * @file src/launch_splash_software.h
 * @brief Draws the launch splash in main memory, for encoders without a graphics card.
 */
#pragma once

#include "launch_splash.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace launch_splash::software {
  /**
   * @brief A strip of text across the picture, one byte of coverage per pixel.
   */
  struct strip_t {
    int top {0};
    int height {0};
    std::vector<std::uint8_t> coverage;
  };

  /**
   * @brief Combines the finished parts. Matches launch_splash_ps.hlsl.
   */
  class blender_t {
  public:
    /**
     * @param canvas Must not be empty.
     * @param message As wide as the canvas and inside of it.
     */
    void set(std::shared_ptr<const art::canvas_t> canvas, const strip_t &message);

    /**
     * @param captured BGRA rows in the canvas's size, or null for black.
     * @return BGRA rows without padding, valid until the next call.
     */
    std::uint8_t *draw(const frame_t &frame, const std::uint8_t *captured, int row_pitch);

  private:
    void draw_spinner(const frame_t &frame);

    std::shared_ptr<const art::canvas_t> canvas_;
    std::vector<std::uint8_t> base_;  // The picture and the message.
    std::vector<std::uint8_t> splash_;  // With the spinner.
    std::vector<std::uint8_t> output_;
  };
}  // namespace launch_splash::software

/**
 * @file src/platform/windows/launch_reveal.h
 * @brief Watches a launch behind its splash and decides when to reveal the application.
 */
#pragma once

#include "launch_reveal_policy.h"

#include <cstdint>
#include <string>

// winsock2.h must come before anything that includes windows.h
// clang-format off
#include <winsock2.h>
#include <windows.h>
#include <d3d11.h>
#include <winrt/base.h>
// clang-format on

namespace platf::launch_reveal {
  struct target_t {
    // From launch_splash::show().
    std::uint64_t launch {0};
    std::string name;
    std::string playnite_id;
    // Known up front for Steam; Playnite reports it when the game starts.
    std::string install_dir;
    // Reveal a window of any size instead of waiting for full screen.
    bool any_window {false};
  };

  /**
   * @brief Start watching a launch. Replaces any launch still being watched.
   */
  void begin(target_t target);

  /**
   * @brief Stop watching, for example because the application ended.
   */
  void end();

  /**
   * @brief Copies captured frames to the watcher at a low rate while a launch is watched.
   *
   * `copy` must run while the frame's keyed mutex is held and `publish` may run after
   * it is released, both on the thread that owns the device context. Neither
   * touches pipeline state. `publish` must also run regularly while no new frames arrive:
   * the last frame before the screen goes still may have come too soon after another.
   */
  class frame_tap_t {
  public:
    void copy(ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *frame);
    void publish(ID3D11DeviceContext *context, const RECT &display_rect);

  private:
    bool prepare(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &frame);

    winrt::com_ptr<ID3D11Texture2D> mips_;
    winrt::com_ptr<ID3D11ShaderResourceView> mips_view_;
    winrt::com_ptr<ID3D11Texture2D> readback_;
    UINT source_width_ {0};
    UINT source_height_ {0};
    UINT level_ {0};
    DXGI_FORMAT format_ {DXGI_FORMAT_UNKNOWN};
    bool failed_ {false};
    bool copied_ {false};
    policy::clock::time_point copy_time_ {};
    policy::clock::time_point last_publish_ {};
  };
}  // namespace platf::launch_reveal

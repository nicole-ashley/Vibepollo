/**
 * @file src/platform/windows/launch_reveal.cpp
 * @brief Log-only probe: when would a launch splash have revealed the game?
 */
#include "launch_reveal.h"

#include "foreground_app.h"
#include "playnite_integration.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/process.h"
#include "tools/playnite_launcher/focus_utils.h"
#include "utf_utils.h"

#include <algorithm>
#include <appmodel.h>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <dwmapi.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>
#include <wincodec.h>

namespace platf::launch_reveal {
  using namespace std::chrono_literals;

  namespace {
    constexpr auto poll_interval = 100ms;
    constexpr auto frame_interval = 200ms;
    constexpr auto filmstrip_interval = 1s;
    // Windows are polled, so a frame this fresh may already show the new window.
    constexpr auto baseline_margin = 300ms;
    constexpr auto frame_history = 3s;
    // Without an earlier picture, a new window gets this long to draw over the desktop.
    constexpr auto unknown_baseline_delay = 1s;
    constexpr UINT minimum_picture_width = 480;
    constexpr int detection_width = 64;
    constexpr std::size_t retained_launches = 20;
    // PACKAGE_FULL_NAME_MAX_LENGTH plus the terminator; MinGW does not define it.
    constexpr std::size_t package_name_length = 128;

    struct frame_t {
      policy::clock::time_point time;
      policy::picture_t picture;
      policy::picture_t cells;
      RECT display {};
    };

    std::atomic_bool g_watching {false};
    std::mutex g_frame_mutex;
    std::shared_ptr<const frame_t> g_frame;
    policy::clock::duration g_worst_frame_cost {};

    void submit_frame(std::shared_ptr<const frame_t> frame, const policy::clock::duration cost) {
      std::lock_guard lock(g_frame_mutex);
      g_frame = std::move(frame);
      g_worst_frame_cost = std::max(g_worst_frame_cost, cost);
    }

    float half_to_float(const std::uint16_t value) {
      const int exponent = (value >> 10) & 0x1F;
      const int mantissa = value & 0x3FF;
      const float magnitude = exponent == 0  ? std::ldexp(static_cast<float>(mantissa), -24) :
                              exponent == 31 ? 65504.0f :
                                               std::ldexp(static_cast<float>(mantissa | 0x400), exponent - 25);
      return (value & 0x8000) ? -magnitude : magnitude;
    }

    // Preview-quality conversion only: 200-nit SDR white (2.5 in scRGB) maps to white.
    std::uint8_t scrgb_to_byte(const std::uint16_t half) {
      const float value = std::clamp(half_to_float(half) / 2.5f, 0.0f, 1.0f);
      return static_cast<std::uint8_t>(std::lround(std::pow(value, 1.0f / 2.2f) * 255.0f));
    }

    bool read_pixel(const std::uint8_t *row, const UINT x, const DXGI_FORMAT format, std::uint8_t *rgb) {
      switch (format) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
          rgb[0] = row[x * 4 + 2];
          rgb[1] = row[x * 4 + 1];
          rgb[2] = row[x * 4];
          return true;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
          std::copy_n(row + x * 4, 3, rgb);
          return true;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
          {
            std::uint32_t packed;
            std::memcpy(&packed, row + x * 4, sizeof(packed));
            rgb[0] = static_cast<std::uint8_t>((packed & 0x3FF) >> 2);
            rgb[1] = static_cast<std::uint8_t>(((packed >> 10) & 0x3FF) >> 2);
            rgb[2] = static_cast<std::uint8_t>(((packed >> 20) & 0x3FF) >> 2);
            return true;
          }
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
          {
            std::array<std::uint16_t, 3> halves;
            std::memcpy(halves.data(), row + x * 8, sizeof(halves));
            std::transform(halves.begin(), halves.end(), rgb, scrgb_to_byte);
            return true;
          }
        default:
          return false;
      }
    }

    bool write_jpeg(const std::filesystem::path &path, const policy::picture_t &picture) {
      winrt::com_ptr<IWICImagingFactory> factory;
      winrt::com_ptr<IWICStream> stream;
      winrt::com_ptr<IWICBitmapEncoder> encoder;
      winrt::com_ptr<IWICBitmapFrameEncode> frame;
      if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.put()))) ||
          FAILED(factory->CreateStream(stream.put())) ||
          FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
          FAILED(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, encoder.put())) ||
          FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
          FAILED(encoder->CreateNewFrame(frame.put(), nullptr)) ||
          FAILED(frame->Initialize(nullptr)) ||
          FAILED(frame->SetSize(picture.width, picture.height))) {
        return false;
      }
      auto format = GUID_WICPixelFormat24bppBGR;
      if (FAILED(frame->SetPixelFormat(&format)) || format != GUID_WICPixelFormat24bppBGR) {
        return false;
      }
      auto bgr = picture.rgb;
      for (std::size_t i = 0; i < bgr.size(); i += 3) {
        std::swap(bgr[i], bgr[i + 2]);
      }
      return SUCCEEDED(frame->WritePixels(picture.height, picture.width * 3, static_cast<UINT>(bgr.size()), bgr.data())) &&
             SUCCEEDED(frame->Commit()) &&
             SUCCEEDED(encoder->Commit());
    }

    std::string html(const std::string &text) {
      std::string result;
      for (const char c : text) {
        switch (c) {
          case '&':
            result += "&amp;";
            break;
          case '<':
            result += "&lt;";
            break;
          case '>':
            result += "&gt;";
            break;
          default:
            result += c;
        }
      }
      return result;
    }

    std::string percent(const std::optional<double> value) {
      return value ? std::format("{:.0f}%", *value * 100) : "unknown";
    }

    std::wstring normalized(std::wstring path) {
      for (auto &c : path) {
        c = c == L'/' ? L'\\' : static_cast<wchar_t>(std::towlower(c));
      }
      while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
      }
      return path;
    }

    // Follows the links between WindowsApps and the folder a Store game is really in.
    std::wstring resolved_directory(const std::wstring &path) {
      winrt::file_handle handle {CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
      std::array<wchar_t, 1024> buffer {};
      if (!handle || GetFinalPathNameByHandleW(handle.get(), buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED) - 1 >= buffer.size() - 1) {
        return {};
      }
      std::wstring result = buffer.data();
      if (result.starts_with(L"\\\\?\\")) {
        result.erase(0, 4);
      }
      return normalized(std::move(result));
    }

    std::string read_package_name(const std::filesystem::path &install_dir) {
      for (const auto *name : {L"AppxManifest.xml", L"MicrosoftGame.config"}) {
        std::ifstream file(install_dir / name, std::ios::binary);
        std::string text(64 * 1024, '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(std::max<std::streamsize>(file.gcount(), 0)));
        if (auto identity = policy::manifest_identity_name(text); !identity.empty()) {
          return identity;
        }
      }
      return {};
    }

    struct process_t {
      std::string exe;
      std::string package;
      std::string matched_by;  // Empty when the process does not belong to the game.
    };

    struct window_t {
      HWND handle {};
      DWORD pid {0};
      policy::area_t area;  // Clipped to the display.
      std::string window_class;
      bool passive {false};
      process_t process;
    };

    std::string file_name(const std::string &path) {
      const auto slash = path.find_last_of("\\/");
      return slash == std::string::npos ? path : path.substr(slash + 1);
    }

    std::string window_class(HWND window) {
      std::array<wchar_t, 256> name {};
      const int length = GetClassNameW(window, name.data(), static_cast<int>(name.size()));
      return utf_utils::to_utf8(std::wstring(name.data(), static_cast<std::size_t>(std::max(length, 0))));
    }

    // Store apps can live inside a frame window owned by ApplicationFrameHost.exe.
    DWORD content_process(HWND window, const std::string &name) {
      DWORD host = 0;
      GetWindowThreadProcessId(window, &host);
      if (name != "ApplicationFrameWindow") {
        return host;
      }
      std::pair<DWORD, DWORD> search {host, host};
      EnumChildWindows(window, [](HWND child, LPARAM param) -> BOOL {
        auto &[own, found] = *reinterpret_cast<std::pair<DWORD, DWORD> *>(param);
        DWORD pid = 0;
        GetWindowThreadProcessId(child, &pid);
        if (pid != 0 && pid != own) {
          found = pid;
          return FALSE;
        }
        return TRUE;
      },
                       reinterpret_cast<LPARAM>(&search));
      return search.second;
    }

    class watcher_t {
    public:
      explicit watcher_t(target_t target):
          target_(std::move(target)),
          start_(policy::clock::now()),
          any_window_(start_, policy::minimum_window_coverage),
          full_screen_(start_, policy::fullscreen_coverage),
          thread_([this](const std::stop_token stop) {
            try {
              run(stop);
            } catch (const std::exception &e) {
              BOOST_LOG(warning) << "Launch reveal: stopped watching: " << e.what();
            }
            g_watching = false;
          }) {}

    private:
      void run(const std::stop_token stop) {
        const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        const auto uninitialize = util::fail_guard([com] {
          if (com) {
            CoUninitialize();
          }
        });

        open_report();
        refresh_game();
        for (const auto &window : enumerate({})) {
          known_windows_.insert(window.handle);
        }
        event("start", std::format("watching \"{}\" ({})", target_.name, !target_.playnite_id.empty() ? "Playnite" : (!target_.install_dir.empty() ? "Steam" : "command")));
        event("message", "splash message: " + policy::message_text(message_.shown(), target_.name, store_));

        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        while (!stop.stop_requested() && policy::clock::now() - start_ < policy::watch_limit) {
          poll();
          wake.wait_for(lock, stop, poll_interval, [] {
            return false;
          });
        }
        finish(stop.stop_requested());
      }

      void poll() {
        now_ = policy::clock::now();
        take_frame();
        refresh_game();

        const auto frame = frames_.empty() ? nullptr : frames_.newest();
        const auto windows = enumerate(frame ? std::optional(frame->display) : std::nullopt);
        for (const auto &window : windows) {
          if (known_windows_.insert(window.handle).second && !window.passive && window.process.matched_by.empty()) {
            event("other-window", std::format("other window: {}, {} of display", describe(window), percent(window.area.size())));
            last_new_window_ = now_;
          }
        }

        const auto observation = observe(windows, frame);
        track_freeze();
        update_message(windows, observation.window_present);
        const auto changed_state = [&](const policy::reveal_t &reveal, policy::state_e &previous, const char *label) {
          if (reveal.state() != previous) {
            previous = reveal.state();
            event("state", std::format("{}: {} (changed {}, detail {}, covered {})", label, policy::state_name(previous), percent(observation.changed), percent(observation.detail), percent(observation.covered)));
          }
        };
        report(any_window_, observation, "any-window", any_window_at_, any_window_timeout_);
        changed_state(any_window_, any_window_state_, "any-window rule");
        report(full_screen_, observation, "full-screen", full_screen_at_, full_screen_timeout_);
        changed_state(full_screen_, full_screen_state_, "full-screen rule");

        if (frame && now_ - last_filmstrip_ >= filmstrip_interval) {
          last_filmstrip_ = now_;
          add_row("filmstrip", observation.detail ? std::format("changed {}, detail {}", percent(observation.changed), percent(observation.detail)) : "", frame);
        }
      }

      void track_freeze() {
        if (game_window_) {
          freeze_window_ = game_window_;
        }
        // Keep asking about the last game window: Windows can swap a frozen one for a stand-in.
        const bool frozen = freeze_window_ && IsWindow(freeze_window_) && IsHungAppWindow(freeze_window_);
        if (frozen && !frozen_since_) {
          frozen_since_ = now_;
          event("freeze", "the game window stopped responding");
        } else if (!frozen && frozen_since_) {
          event("freeze", std::format("the game window {} after {:.1f}s", IsWindow(freeze_window_) ? "responds again" : "closed", std::chrono::duration<double>(now_ - *frozen_since_).count()));
          frozen_since_.reset();
        }
      }

      void update_message(const std::vector<window_t> &windows, const bool game_window) {
        if (full_screen_at_ || full_screen_timeout_) {
          return;  // The splash would be gone.
        }
        std::string_view store;
        const auto foreground = GetForegroundWindow();
        for (const auto &window : windows) {
          if (window.handle == foreground && window.process.matched_by.empty()) {
            store = policy::store_name(file_name(window.process.exe), window.process.package);
          }
        }
        if (store.empty()) {
          store_since_.reset();
        } else if (!store_since_ || store != store_) {
          store_ = store;
          store_since_ = now_;
        }
        policy::activity_t activity;
        activity.now = now_;
        activity.game_window = game_window || frozen_since_;
        activity.frozen_since = frozen_since_;
        if (store_since_) {
          activity.store_idle_since = std::max(*store_since_, last_new_window_);
        }
        if (message_.update(activity)) {
          event("message", "splash message: " + policy::message_text(message_.shown(), target_.name, store_));
        }
      }

      void report(policy::reveal_t &reveal, const policy::observation_t &observation, const char *rule, std::optional<double> &at, bool &timed_out) {
        switch (reveal.update(observation)) {
          case policy::reveal_t::result_e::reveal:
            at = elapsed();
            event("would-reveal", std::format("WOULD REVEAL by {} rule{} (window {} of display, changed {}, detail {})", rule, timed_out ? ", AFTER the timeout" : "", percent(observation.coverage), percent(observation.changed), percent(observation.detail)));
            break;
          case policy::reveal_t::result_e::timeout:
            timed_out = true;
            event("timeout", std::format("WOULD REVEAL by timeout for {} rule: {}", rule, policy::state_name(reveal.state())));
            break;
          default:
            break;
        }
      }

      policy::observation_t observe(const std::vector<window_t> &windows, const std::shared_ptr<const frame_t> &frame) {
        policy::observation_t result;
        result.now = now_;
        // EnumWindows order is top to bottom, so everything before the game is above it.
        auto game = windows.end();
        for (auto it = windows.begin(); it != windows.end(); ++it) {
          if (!it->process.matched_by.empty() && it->area.size() > 0 && (game == windows.end() || it->area.size() > game->area.size())) {
            game = it;
          }
        }
        if (game == windows.end()) {
          game_window_ = {};
          return result;
        }

        if (!game_first_seen_) {
          game_first_seen_ = now_;
          baseline_ = frames_.at(now_ - baseline_margin).value_or(nullptr);
          if (!baseline_) {
            event("no-baseline", "the game window appeared before the stream's first pictures; only its detail can be judged");
          }
        }
        if (game->handle != game_window_) {
          game_window_ = game->handle;
          game_window_since_ = now_;
          event("game-window", std::format("game window: {}, {} of display, matched by {}", describe(*game), percent(game->area.size()), game->process.matched_by));
        }

        result.window_present = true;
        result.coverage = game->area.size();
        for (auto above = windows.begin(); above != game; ++above) {
          if (!above->passive && above->process.matched_by.empty()) {
            result.covered = std::max(result.covered, policy::intersect(above->area, game->area).size() / game->area.size());
          }
        }
        // Allow for the polling delay: the window can be older than its first sighting.
        if (frame && frame->time >= game_window_since_ - poll_interval && (baseline_ || now_ - *game_first_seen_ >= unknown_baseline_delay)) {
          result.detail = policy::detail_share(frame->cells, game->area);
          if (baseline_) {
            result.changed = policy::changed_share(baseline_->cells, frame->cells, game->area);
          }
        }
        result.baseline_missing = !baseline_ || (frame && (baseline_->cells.width != frame->cells.width || baseline_->cells.height != frame->cells.height));
        return result;
      }

      void take_frame() {
        std::shared_ptr<const frame_t> frame;
        {
          std::lock_guard lock(g_frame_mutex);
          frame = g_frame;
        }
        if (!frame || frame->time < start_ || (!frames_.empty() && frames_.newest() == frame)) {
          return;
        }
        const bool first = frames_.empty();
        frames_.push(frame->time, frame);
        if (first) {
          event("first-picture", std::format("first captured picture ({}x{} preview)", frame->picture.width, frame->picture.height));
        }
      }

      void refresh_game() {
        std::string install_dir = target_.install_dir;
        std::string exe;
        if (!target_.playnite_id.empty()) {
          for (const auto &game : platf::playnite::get_active_game_statuses()) {
            if (game.active && _stricmp(game.id.c_str(), target_.playnite_id.c_str()) == 0) {
              install_dir = game.install_dir;
              exe = game.exe;
              if (!playnite_started_) {
                playnite_started_ = true;
                event("playnite-started", std::format("Playnite says the game started: install folder '{}', program '{}'", install_dir, exe));
              }
            }
          }
          if (install_dir.empty()) {
            platf::playnite::get_cached_install_dir(target_.playnite_id, install_dir);
          }
        }
        if (install_dir == install_dir_ && exe == exe_) {
          return;
        }
        install_dir_ = install_dir;
        exe_ = exe;
        processes_.clear();
        const auto wide = utf_utils::from_utf8(install_dir);
        const std::filesystem::path path(wide);
        // A bare drive would match every program on it.
        usable_dir_ = path.has_relative_path() ? normalized(wide) : std::wstring {};
        resolved_dir_ = usable_dir_.empty() ? std::wstring {} : resolved_directory(wide);
        package_name_ = usable_dir_.empty() ? std::string {} : read_package_name(path);
        if (!package_name_.empty()) {
          event("package", std::format("Store package name: {}", package_name_));
        }
      }

      process_t identify(const DWORD pid) {
        process_t result;
        std::wstring path;
        playnite_launcher::focus::get_process_image_path(pid, path);
        result.exe = utf_utils::to_utf8(path);
        if (winrt::handle process {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)}) {
          std::array<wchar_t, package_name_length> name {};
          auto length = static_cast<UINT32>(name.size());
          if (GetPackageFullName(process.get(), &length, name.data()) == ERROR_SUCCESS) {
            result.package = utf_utils::to_utf8(name.data());
          }
        }

        const auto under = [](const std::wstring &child, const std::wstring &parent) {
          return !parent.empty() && child.size() > parent.size() && child.starts_with(parent) && (parent.back() == L'\\' || child[parent.size()] == L'\\');
        };
        const auto file = normalized(path);
        // Names only: an "exe" can also be a launcher link such as steam:// or shell:.
        const auto expected = file_name(exe_);
        if (under(file, usable_dir_)) {
          result.matched_by = "install folder";
        } else if (!resolved_dir_.empty() && !path.empty() && under(resolved_directory(path), resolved_dir_)) {
          result.matched_by = "resolved install folder";
        } else if (policy::package_has_name(result.package, package_name_)) {
          result.matched_by = "Store package";
        } else if (expected.size() > 4 && _stricmp(expected.c_str() + expected.size() - 4, ".exe") == 0 && _stricmp(expected.c_str(), file_name(result.exe).c_str()) == 0) {
          result.matched_by = "program name";
        } else if (target_.playnite_id.empty() && target_.install_dir.empty() && proc::proc.running_app_contains_pid(pid)) {
          result.matched_by = "launched process";
        }
        return result;
      }

      std::vector<window_t> enumerate(const std::optional<RECT> &display) {
        struct context_t {
          watcher_t *self;
          const std::optional<RECT> &display;
          std::vector<window_t> windows;
        } context {this, display, {}};

        EnumWindows([](HWND handle, LPARAM param) -> BOOL {
          auto &context = *reinterpret_cast<context_t *>(param);
          DWORD cloaked = 0;
          RECT rect {};
          if (!IsWindowVisible(handle) || IsIconic(handle) || handle == GetShellWindow() ||
              (SUCCEEDED(DwmGetWindowAttribute(handle, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) ||
              (FAILED(DwmGetWindowAttribute(handle, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect))) && !GetWindowRect(handle, &rect))) {
            return TRUE;
          }
          RECT display {};
          if (context.display) {
            display = *context.display;
          } else {
            // No picture yet, so the streamed display is unknown.
            MONITORINFO monitor {};
            monitor.cbSize = sizeof(monitor);
            if (!GetMonitorInfoW(MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST), &monitor)) {
              return TRUE;
            }
            display = monitor.rcMonitor;
          }
          const double width = display.right - display.left;
          const double height = display.bottom - display.top;
          if (width <= 0 || height <= 0) {
            return TRUE;
          }
          window_t window;
          window.handle = handle;
          window.area = policy::intersect({(rect.left - display.left) / width, (rect.top - display.top) / height, (rect.right - display.left) / width, (rect.bottom - display.top) / height}, {});
          if (window.area.size() <= 0) {
            return TRUE;
          }
          window.window_class = window_class(handle);
          window.pid = content_process(handle, window.window_class);
          const auto style = GetWindowLongPtrW(handle, GWL_EXSTYLE);
          // "Ghost" is the stand-in that Windows shows over a frozen window.
          window.passive = (style & (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) != 0 || window.window_class == "Progman" || window.window_class == "WorkerW" || window.window_class == "Ghost";
          window.process = context.self->process(window.pid);
          context.windows.push_back(std::move(window));
          return TRUE;
        },
                    reinterpret_cast<LPARAM>(&context));
        return std::move(context.windows);
      }

      // Process details are cached briefly: a process id can be reused, and a launched
      // process can join the tracked group after its window exists.
      const process_t &process(const DWORD pid) {
        auto &[time, value] = processes_[pid];
        if (time == policy::clock::time_point {} || policy::clock::now() - time > 2s) {
          value = identify(pid);
          time = policy::clock::now();
        }
        return value;
      }

      static std::string describe(const window_t &window) {
        return std::format("{} [class {}{}]", window.process.exe.empty() ? std::format("process {}", window.pid) : window.process.exe, window.window_class, window.process.package.empty() ? "" : ", package " + window.process.package);
      }

      [[nodiscard]] double elapsed() const {
        return std::chrono::duration<double>(now_ - start_).count();
      }

      void open_report() {
        const auto root = platf::appdata() / "launch_reveal";
        std::error_code error;
        std::filesystem::create_directories(root, error);
        remove_old_reports(root);
        SYSTEMTIME time {};
        GetLocalTime(&time);
        std::string name;
        for (const char c : target_.name.substr(0, 40)) {
          name += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
        }
        directory_ = root / std::format("{:04}{:02}{:02}-{:02}{:02}{:02}-{}", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, name);
        if (!std::filesystem::create_directory(directory_, error)) {
          BOOST_LOG(warning) << "Launch reveal: could not create the report folder: " << error.message();
          directory_.clear();
          return;
        }
        report_.open(directory_ / "report.html", std::ios::binary);
        report_ << "<!doctype html><meta charset=utf-8><title>Launch reveal: " << html(target_.name)
                << "</title><style>body{font:15px sans-serif;background:#181818;color:#eee;margin:24px}"
                   "div{display:flex;gap:16px;margin:8px 0;align-items:center}img{width:320px}"
                   "b{width:64px}.would-reveal,.timeout{background:#264d26}.timeout{background:#5c3a17}.message{background:#22344f}.filmstrip{opacity:.7}</style><h1>"
                << html(target_.name) << "</h1><p>Each picture is the newest captured one at that moment.</p>\n";
      }

      // Only folders this probe made are removed: dated name plus a report.
      static void remove_old_reports(const std::filesystem::path &root) {
        std::error_code error;
        std::vector<std::filesystem::path> reports;
        for (const auto &entry : std::filesystem::directory_iterator(root, error)) {
          const auto name = entry.path().filename().wstring();
          if (entry.is_directory(error) && name.size() > 16 && name[8] == L'-' && name[15] == L'-' && std::filesystem::exists(entry.path() / "report.html", error)) {
            reports.push_back(entry.path());
          }
        }
        std::sort(reports.begin(), reports.end());
        for (std::size_t i = 0; i + retained_launches <= reports.size(); ++i) {
          std::filesystem::remove_all(reports[i], error);
        }
      }

      void add_row(const std::string &kind, const std::string &text, const std::shared_ptr<const frame_t> &frame) {
        if (!report_.is_open()) {
          return;
        }
        std::string image;
        if (frame) {
          // Several events can share one picture; save it once.
          if (frame != saved_frame_) {
            saved_image_ = std::format("{:05.1f}s-{:04}-{}.jpg", elapsed(), ++image_number_, kind);
            saved_frame_ = write_jpeg(directory_ / saved_image_, frame->picture) ? frame : nullptr;
          }
          if (saved_frame_) {
            image = std::format("<img src=\"{}\" loading=lazy>", saved_image_);
          }
        }
        report_ << "<div class=\"" << kind << "\"><b>+" << std::format("{:.1f}s", elapsed()) << "</b>" << image << "<span>" << html(text) << "</span></div>\n";
        report_.flush();
      }

      void event(const std::string &kind, const std::string &text) {
        now_ = policy::clock::now();
        BOOST_LOG(info) << "Launch reveal: +" << std::format("{:.1f}s ", elapsed()) << text;
        add_row(kind, text, frames_.empty() ? nullptr : frames_.newest());
      }

      void finish(const bool stopped) {
        policy::clock::duration cost;
        {
          std::lock_guard lock(g_frame_mutex);
          cost = g_worst_frame_cost;
        }
        const auto when = [](const std::optional<double> at) {
          return at ? std::format("+{:.1f}s", *at) : std::string("never");
        };
        event("finished", std::format("finished ({}): any-window rule {}, full-screen rule {}, slowest picture copy {:.1f} ms{}", stopped ? "application ended" : "watched long enough", when(any_window_at_), when(full_screen_at_), std::chrono::duration<double, std::milli>(cost).count(), frames_.empty() ? "; NO PICTURES were captured, so this encoder is not supported by the probe" : ""));
        if (!directory_.empty()) {
          BOOST_LOG(info) << "Launch reveal: report saved to " << utf_utils::to_utf8((directory_ / "report.html").wstring());
        }
      }

      target_t target_;
      policy::clock::time_point start_;
      policy::clock::time_point now_ {start_};
      policy::reveal_t any_window_;
      policy::reveal_t full_screen_;
      policy::state_e any_window_state_ {policy::state_e::no_window};
      policy::state_e full_screen_state_ {policy::state_e::no_window};
      HWND freeze_window_ {};
      std::optional<policy::clock::time_point> frozen_since_;
      policy::message_t message_ {start_};
      std::string store_;
      std::optional<policy::clock::time_point> store_since_;
      policy::clock::time_point last_new_window_ {start_};
      std::optional<double> any_window_at_;
      std::optional<double> full_screen_at_;
      bool any_window_timeout_ {false};
      bool full_screen_timeout_ {false};

      std::string install_dir_;
      std::string exe_;
      std::wstring usable_dir_;
      std::wstring resolved_dir_;
      std::string package_name_;
      bool playnite_started_ {false};
      std::map<DWORD, std::pair<policy::clock::time_point, process_t>> processes_;
      std::set<HWND> known_windows_;

      HWND game_window_ {};
      policy::clock::time_point game_window_since_ {};
      std::optional<policy::clock::time_point> game_first_seen_;
      policy::history_t<std::shared_ptr<const frame_t>> frames_ {frame_history};
      std::shared_ptr<const frame_t> baseline_;

      std::filesystem::path directory_;
      std::ofstream report_;
      std::shared_ptr<const frame_t> saved_frame_;
      std::string saved_image_;
      int image_number_ {0};
      policy::clock::time_point last_filmstrip_ {};

      // Last member: it uses all of the above.
      std::jthread thread_;
    };

    std::mutex g_watcher_mutex;
    std::unique_ptr<watcher_t> g_watcher;
  }  // namespace

  void begin(target_t target) {
    std::lock_guard lock(g_watcher_mutex);
    g_watcher.reset();
    {
      std::lock_guard frame_lock(g_frame_mutex);
      g_frame.reset();
      g_worst_frame_cost = {};
    }
    g_watching = true;
    try {
      g_watcher = std::make_unique<watcher_t>(std::move(target));
    } catch (const std::exception &e) {
      g_watching = false;
      BOOST_LOG(warning) << "Launch reveal: could not start watching: " << e.what();
    }
  }

  void end() {
    std::lock_guard lock(g_watcher_mutex);
    g_watcher.reset();
  }

  bool frame_tap_t::prepare(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &frame) {
    if (mips_ && source_width_ == frame.Width && source_height_ == frame.Height && format_ == frame.Format) {
      return true;
    }
    mips_ = nullptr;
    mips_view_ = nullptr;
    readback_ = nullptr;
    source_width_ = frame.Width;
    source_height_ = frame.Height;
    format_ = frame.Format;
    level_ = 0;
    while ((frame.Width >> (level_ + 1)) >= minimum_picture_width && (frame.Height >> (level_ + 1)) > 0) {
      ++level_;
    }

    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = frame.Width;
    desc.Height = frame.Height;
    desc.MipLevels = level_ + 1;
    desc.ArraySize = 1;
    desc.Format = frame.Format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, mips_.put())) ||
        FAILED(device->CreateShaderResourceView(mips_.get(), nullptr, mips_view_.put()))) {
      return false;
    }
    desc.Width = std::max(frame.Width >> level_, 1u);
    desc.Height = std::max(frame.Height >> level_, 1u);
    desc.MipLevels = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, readback_.put()));
  }

  void frame_tap_t::copy(ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *frame) {
    copied_ = false;
    if (failed_ || !g_watching.load(std::memory_order_relaxed) || !device || !context || !frame) {
      return;
    }
    const auto started = policy::clock::now();
    if (started - last_copy_ < frame_interval) {
      return;
    }
    last_copy_ = started;
    D3D11_TEXTURE2D_DESC desc {};
    frame->GetDesc(&desc);
    if (!prepare(device, desc)) {
      failed_ = true;
      BOOST_LOG(warning) << "Launch reveal: cannot copy captured pictures in format " << desc.Format;
      return;
    }
    context->CopySubresourceRegion(mips_.get(), 0, 0, 0, 0, frame, 0, nullptr);
    copied_ = true;
    copy_cost_ = policy::clock::now() - started;
  }

  void frame_tap_t::publish(ID3D11DeviceContext *context, const RECT &display_rect) {
    if (!std::exchange(copied_, false)) {
      return;
    }
    const auto started = policy::clock::now();
    if (level_ > 0) {
      context->GenerateMips(mips_view_.get());
    }
    context->CopySubresourceRegion(readback_.get(), 0, 0, 0, 0, mips_.get(), level_, nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped {};
    if (FAILED(context->Map(readback_.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      failed_ = true;
      BOOST_LOG(warning) << "Launch reveal: cannot read captured pictures";
      return;
    }
    auto frame = std::make_shared<frame_t>();
    frame->time = last_copy_;
    frame->display = display_rect;
    frame->picture.width = static_cast<int>(std::max(source_width_ >> level_, 1u));
    frame->picture.height = static_cast<int>(std::max(source_height_ >> level_, 1u));
    frame->picture.rgb.resize(static_cast<std::size_t>(frame->picture.width) * frame->picture.height * 3);
    bool supported = true;
    auto *rgb = frame->picture.rgb.data();
    for (int y = 0; supported && y < frame->picture.height; ++y) {
      const auto *row = static_cast<const std::uint8_t *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch;
      for (int x = 0; supported && x < frame->picture.width; ++x, rgb += 3) {
        supported = read_pixel(row, static_cast<UINT>(x), format_, rgb);
      }
    }
    context->Unmap(readback_.get(), 0);
    if (!supported) {
      failed_ = true;
      BOOST_LOG(warning) << "Launch reveal: unsupported captured picture format " << format_;
      return;
    }
    frame->cells = policy::shrink(frame->picture, detection_width);
    submit_frame(std::move(frame), copy_cost_ + (policy::clock::now() - started));
  }
}  // namespace platf::launch_reveal

/**
 * @file src/platform/linux/evdi_grab.cpp
 * @brief CPU-side capture backend that consumes frames from an EVDI virtual
 *        display via libevdi. Pairs with virtual_display.cpp, which owns the
 *        EVDI device, EDID, and registered buffer; this file just drives the
 *        capture hot loop and hands buffers to Apollo's encoder pipeline.
 *
 *        Why this exists: cosmic-comp page-flips to the EVDI DRM card, but
 *        the kernel needs a userspace consumer of those flips. Without one,
 *        flips fail with EBUSY and the EVDI head becomes inert. KMS capture
 *        of the EVDI card therefore can't work — the kernel never has fresh
 *        pixels to expose via DMA-BUF. libevdi is the only path that
 *        actually consumes the rendered framebuffer.
 */

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

// local includes
#include "src/config.h"
#include "src/input.h"
#include "src/logging.h"
#include "src/nvhttp.h"
#include "src/process.h"
#include "src/rtsp.h"
#include "src/platform/common.h"
#include "src/stream.h"
#include "src/video.h"
#include "virtual_display.h"

// The GPU capture path needs the Wayland capture client and the CUDA encode device.
#if defined(SUNSHINE_BUILD_WAYLAND) && defined(SUNSHINE_BUILD_CUDA)
  #define APOLLO_EVDI_GPU_CAPTURE
  #include "cuda.h"
  #include "ext_capture.h"
  #include "graphics.h"
#endif

using namespace std::literals;

namespace platf {

  namespace {
    // CPU-side image that owns its own BGRA pixel buffer. memcpy'd from the
    // VDISPLAY-owned capture buffer each frame so that the encoder pipeline
    // can hold onto images independently of the EVDI consumer loop.
    struct evdi_img_t: public img_t {
      ~evdi_img_t() override {
        delete[] data;
        data = nullptr;
      }
    };

#ifdef APOLLO_EVDI_GPU_CAPTURE
    /// Image of the GPU capture path: a dmabuf plus the lease of its GPU buffer.
    struct gpu_img_t: public egl::img_descriptor_t {
      std::shared_ptr<void> lease;
    };

    /// Set when the GPU capture path failed at run time. The CPU path is used
    /// from then on, until Apollo starts again.
    std::atomic<bool> gpu_capture_failed {false};
#endif

    struct CompositorLayout {
      int evdi_offset_x;
      int evdi_offset_y;
      int total_width;   ///< max(x + width) across all enabled outputs
      int total_height;  ///< max(y + height) across all enabled outputs
      std::string evdi_output_name;  ///< cosmic-comp's name for the EVDI head (e.g. "DVI-I-2")
      int evdi_current_width;
      int evdi_current_height;
      std::vector<std::string> other_enabled_outputs;  ///< names of every non-EVDI enabled output
    };

    // Parse a single output block's "position X Y" line.
    bool parse_position_line(const std::string &block, int &x, int &y) {
      size_t p = block.find("position ");
      if (p == std::string::npos) {
        return false;
      }
      p += sizeof("position ") - 1;
      char *end = nullptr;
      long lx = std::strtol(block.c_str() + p, &end, 10);
      if (!end || end == block.c_str() + p) {
        return false;
      }
      long ly = std::strtol(end, &end, 10);
      x = static_cast<int>(lx);
      y = static_cast<int>(ly);
      return true;
    }

    // Parse the first "mode W H ... current=#true" line in the block.
    bool parse_current_mode(const std::string &block, int &w, int &h) {
      size_t p = 0;
      while (p < block.size()) {
        size_t mode_pos = block.find("mode ", p);
        if (mode_pos == std::string::npos) {
          return false;
        }
        size_t eol = block.find('\n', mode_pos);
        std::string line = block.substr(mode_pos, eol - mode_pos);
        if (line.find("current=#true") != std::string::npos) {
          char *end = nullptr;
          long lw = std::strtol(line.c_str() + 5, &end, 10);  // skip "mode "
          if (!end || end == line.c_str() + 5) {
            return false;
          }
          long lh = std::strtol(end, &end, 10);
          w = static_cast<int>(lw);
          h = static_cast<int>(lh);
          return true;
        }
        p = eol == std::string::npos ? block.size() : eol;
      }
      return false;
    }

    // Walks cosmic-randr's KDL output and pulls out:
    // - the EVDI head's position (identified by the "APOLLO VDISP" EDID model)
    // - the total compositor desktop extent (so abs-pointer events scale to
    //   the whole desktop and we can offset into the EVDI region)
    bool find_compositor_layout(CompositorLayout &out) {
      FILE *pipe = ::popen("timeout 3 cosmic-randr list --kdl 2>/dev/null", "r");
      if (!pipe) {
        return false;
      }

      std::string buf;
      std::array<char, 4096> chunk;
      while (auto n = ::fread(chunk.data(), 1, chunk.size(), pipe)) {
        buf.append(chunk.data(), n);
      }
      int rc = ::pclose(pipe);
      if (rc != 0 || buf.empty()) {
        return false;
      }

      bool found_evdi = false;
      int total_w = 0;
      int total_h = 0;

      size_t pos = 0;
      while (pos < buf.size()) {
        size_t output_pos = buf.find("output \"", pos);
        if (output_pos == std::string::npos) {
          break;
        }
        size_t name_start = output_pos + sizeof("output \"") - 1;
        size_t name_end = buf.find('"', name_start);
        std::string output_name = (name_end != std::string::npos) ?
                                    buf.substr(name_start, name_end - name_start) :
                                    std::string {};
        size_t brace_open = buf.find('{', output_pos);
        if (brace_open == std::string::npos) {
          break;
        }
        size_t brace_close = buf.find("}\n", brace_open);
        if (brace_close == std::string::npos) {
          brace_close = buf.find('}', brace_open);
        }
        if (brace_close == std::string::npos) {
          break;
        }
        std::string block = buf.substr(brace_open, brace_close - brace_open);

        int x = 0, y = 0, w = 0, h = 0;
        bool have_pos = parse_position_line(block, x, y);
        bool have_mode = parse_current_mode(block, w, h);

        // Only enabled outputs contribute to the desktop extent. KDL marks
        // disabled outputs explicitly; treat anything we can parse position
        // and mode for as enabled enough.
        if (have_pos && have_mode) {
          total_w = std::max(total_w, x + w);
          total_h = std::max(total_h, y + h);
        }

        bool is_evdi = block.find("APOLLO VDISP") != std::string::npos;

        if (is_evdi) {
          if (!found_evdi && have_pos) {
            out.evdi_offset_x = x;
            out.evdi_offset_y = y;
            out.evdi_output_name = output_name;
            out.evdi_current_width = w;
            out.evdi_current_height = h;
            found_evdi = true;
          }
        } else if (have_pos && have_mode && !output_name.empty()) {
          // Track non-EVDI enabled outputs so the caller can choose to
          // disable them while streaming (so the cursor is forced onto the
          // EVDI). Only tracks outputs that look enabled (have both a
          // position and a current mode in the KDL output).
          out.other_enabled_outputs.push_back(output_name);
        }

        pos = brace_close + 1;
      }

      out.total_width = total_w;
      out.total_height = total_h;
      return found_evdi && total_w > 0 && total_h > 0;
    }

    // Persistent state file: a newline-separated list of output names we
    // disabled during a streaming session. Written when we disable, deleted
    // when we restore on clean exit. Read at init() to recover from a
    // previous session that didn't restore (apollo crash, unclean reboot).
    // Lives in ~/.cache so it survives across apollo restarts but not full
    // disk loss.
    std::string disabled_state_file() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      std::string path = std::string(home) + "/.cache/apollo";
      ::mkdir(path.c_str(), 0700);
      return path + "/disabled-outputs";
    }

    void persist_disabled_outputs(const std::vector<std::string> &outputs) {
      auto path = disabled_state_file();
      if (path.empty()) return;
      FILE *f = std::fopen(path.c_str(), "w");
      if (!f) return;
      for (const auto &name : outputs) {
        std::fprintf(f, "%s\n", name.c_str());
      }
      std::fclose(f);
    }

    void clear_disabled_state() {
      auto path = disabled_state_file();
      if (!path.empty()) std::remove(path.c_str());
    }

    std::vector<std::string> read_disabled_state() {
      std::vector<std::string> result;
      auto path = disabled_state_file();
      if (path.empty()) return result;
      FILE *f = std::fopen(path.c_str(), "r");
      if (!f) return result;
      char buf[256];
      while (std::fgets(buf, sizeof(buf), f)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (!line.empty()) result.push_back(line);
      }
      std::fclose(f);
      return result;
    }

    // Second state file: the most recent snapshot of physical outputs
    // observed enabled at session init. This is the *desired* post-stream
    // state. Two reasons it's separate from disabled_state_file():
    //
    //  1. It refreshes every time a session start sees a healthy layout
    //     with physicals enabled. So a user adding a new monitor doesn't
    //     have to restart apollo — the first stream after the hotplug
    //     observes the new layout and the snapshot picks it up.
    //
    //  2. The destructor's restore unions this snapshot with the
    //     session-local disabled list. If a previous session crashed and
    //     left physicals off, the current session sees an empty layout
    //     (find_compositor_layout's other_enabled_outputs is empty), but
    //     the snapshot survives across crashes and rescues the restore.
    std::string known_physicals_state_file() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      std::string path = std::string(home) + "/.cache/apollo";
      ::mkdir(path.c_str(), 0700);
      return path + "/known-physicals";
    }

    void persist_known_physicals(const std::vector<std::string> &outputs) {
      auto path = known_physicals_state_file();
      if (path.empty() || outputs.empty()) return;
      FILE *f = std::fopen(path.c_str(), "w");
      if (!f) return;
      for (const auto &name : outputs) {
        std::fprintf(f, "%s\n", name.c_str());
      }
      std::fclose(f);
    }

    std::vector<std::string> read_known_physicals() {
      std::vector<std::string> result;
      auto path = known_physicals_state_file();
      if (path.empty()) return result;
      FILE *f = std::fopen(path.c_str(), "r");
      if (!f) return result;
      char buf[256];
      while (std::fgets(buf, sizeof(buf), f)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (!line.empty()) result.push_back(line);
      }
      std::fclose(f);
      return result;
    }

    // Cosmic-comp's auto-tiling rewrites window geometry when windows
    // map, which breaks fullscreen-borderless games launched via
    // gamescope on the EVDI head — the game's window comes up tiled
    // instead of fullscreen, the gamescope viewport is wrong, and
    // streaming clients see a smashed-up frame.
    //
    // Two config knobs together control this:
    //   - autotile (bool): whether tiling is on
    //   - autotile_behavior: "PerWorkspace" tracks per-workspace state,
    //     "Global" makes the bool above apply to every workspace live.
    //
    // Just flipping `autotile` to false isn't enough when behavior is
    // PerWorkspace: any workspaces that already exist (including the
    // freshly-allocated one for the EVDI head, which cosmic-comp
    // creates *before* we hit the 1.5s gate) keep their per-workspace
    // tiling=true. Flipping behavior to Global at the same time forces
    // the bool to apply globally and immediately untiles every
    // workspace including the EVDI one.
    //
    // cosmic-comp watches both files via inotify, so writes propagate
    // to the running compositor immediately — no IPC, no restart
    // needed.
    std::string cosmic_autotile_config_path() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      return std::string(home) + "/.config/cosmic/com.system76.CosmicComp/v1/autotile";
    }

    std::string cosmic_autotile_behavior_config_path() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      return std::string(home) + "/.config/cosmic/com.system76.CosmicComp/v1/autotile_behavior";
    }

    std::string cosmic_tiling_state_file() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      std::string path = std::string(home) + "/.cache/apollo";
      ::mkdir(path.c_str(), 0700);
      return path + "/prev-autotile";
    }

    std::string cosmic_tiling_behavior_state_file() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      std::string path = std::string(home) + "/.cache/apollo";
      ::mkdir(path.c_str(), 0700);
      return path + "/prev-autotile-behavior";
    }

    // Read the file at `path` as a small text payload. Returns empty
    // string if the file is missing or unreadable.
    std::string read_small_file(const std::string &path) {
      FILE *f = std::fopen(path.c_str(), "r");
      if (!f) return {};
      char buf[32];
      size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
      std::fclose(f);
      if (n == 0) return {};
      buf[n] = '\0';
      return std::string(buf, n);
    }

    bool write_small_file(const std::string &path, std::string_view data) {
      FILE *f = std::fopen(path.c_str(), "w");
      if (!f) return false;
      bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
      std::fclose(f);
      return ok;
    }

    // Disable cosmic-comp's autotile for the stream. Backs up both
    // `autotile` and `autotile_behavior` so the destructor can put
    // them back exactly as the user had them. Then writes
    // autotile=false and autotile_behavior=Global; cosmic-comp's
    // inotify picks both up and untiles every workspace immediately,
    // including the freshly-created EVDI workspace.
    enum class tiling_disable_e { failed, unchanged, disabled };

    tiling_disable_e cosmic_tiling_disable() {
      auto autotile_cfg = cosmic_autotile_config_path();
      auto autotile_state = cosmic_tiling_state_file();
      auto behavior_cfg = cosmic_autotile_behavior_config_path();
      auto behavior_state = cosmic_tiling_behavior_state_file();
      if (autotile_cfg.empty() || autotile_state.empty() ||
          behavior_cfg.empty() || behavior_state.empty()) {
        return tiling_disable_e::failed;
      }

      // Snapshot, but only if no prior session left one behind. If a
      // second client joins mid-stream (or any other path re-enters
      // disable before restore has run), the on-disk autotile config
      // is already "false"/"Global" from the first disable. Re-
      // snapshotting would clobber the user's real pre-session value
      // with that "false", and the eventual restore would leave
      // autotile turned off. The first disable's snapshot wins; the
      // matching restore deletes the state files at session end,
      // resetting the cycle for the next session.
      //
      // cosmic-comp's defaults when config files are missing:
      // autotile=true, autotile_behavior=PerWorkspace.

      // Autotile is already off and no earlier disable is pending: the new
      // EVDI workspace starts untiled, so there is nothing to change. The
      // Global flip below would untile every workspace, and the restore
      // cannot bring back workspaces that the user tiled one by one.
      if (::access(autotile_state.c_str(), F_OK) != 0 &&
          ::access(behavior_state.c_str(), F_OK) != 0 &&
          read_small_file(autotile_cfg).rfind("false", 0) == 0) {
        return tiling_disable_e::unchanged;
      }

      if (::access(autotile_state.c_str(), F_OK) != 0) {
        std::string current_autotile = read_small_file(autotile_cfg);
        if (current_autotile.empty()) current_autotile = "true";
        if (!write_small_file(autotile_state, current_autotile)) return tiling_disable_e::failed;
      }

      if (::access(behavior_state.c_str(), F_OK) != 0) {
        std::string current_behavior = read_small_file(behavior_cfg);
        if (current_behavior.empty()) current_behavior = "PerWorkspace";
        if (!write_small_file(behavior_state, current_behavior)) return tiling_disable_e::failed;
      }

      // Order matters slightly: flip behavior FIRST so the live bool
      // change is what cosmic-comp acts on globally, not whatever the
      // per-workspace caches held.
      if (!write_small_file(behavior_cfg, "Global")) return tiling_disable_e::failed;
      if (!write_small_file(autotile_cfg, "false")) return tiling_disable_e::failed;
      return tiling_disable_e::disabled;
    }

    // Restore both `autotile` and `autotile_behavior` from their
    // backup state files. No-op when state files are missing (the
    // common case at apollo startup after a clean shutdown).
    bool cosmic_tiling_restore() {
      auto autotile_cfg = cosmic_autotile_config_path();
      auto autotile_state = cosmic_tiling_state_file();
      auto behavior_cfg = cosmic_autotile_behavior_config_path();
      auto behavior_state = cosmic_tiling_behavior_state_file();
      if (autotile_cfg.empty() || autotile_state.empty() ||
          behavior_cfg.empty() || behavior_state.empty()) {
        return false;
      }

      // Nothing to do if neither state file is present.
      bool have_autotile_state = ::access(autotile_state.c_str(), F_OK) == 0;
      bool have_behavior_state = ::access(behavior_state.c_str(), F_OK) == 0;
      if (!have_autotile_state && !have_behavior_state) return true;

      // Restore autotile FIRST, while behavior is still Global. The
      // disable path's "untile every workspace" effect comes from
      // cosmic-comp's apply_tile_change() iterating every workspace
      // and calling toggle_tiling — but that loop ONLY runs when
      // behavior is currently Global (shell/mod.rs apply_tile_change).
      // So to undo it, we need the autotile write to land while
      // behavior is still Global, triggering the same broadcast in
      // the opposite direction. Then we flip behavior back to the
      // saved value (which, under PerWorkspace, is a no-op for live
      // tile state).
      //
      // Caveat: this restores every workspace to the saved autotile
      // value uniformly. If the user originally had a mix of per-
      // workspace tile states under PerWorkspace, the mix is lost
      // (it was already lost at disable time anyway).
      bool ok = true;
      if (have_autotile_state) {
        std::string backed_up = read_small_file(autotile_state);
        if (backed_up.empty()) backed_up = "true";
        if (write_small_file(autotile_cfg, backed_up)) {
          std::remove(autotile_state.c_str());
        } else {
          ok = false;
        }
      }
      if (have_behavior_state) {
        std::string backed_up = read_small_file(behavior_state);
        if (backed_up.empty()) backed_up = "PerWorkspace";
        if (write_small_file(behavior_cfg, backed_up)) {
          std::remove(behavior_state.c_str());
        } else {
          ok = false;
        }
      }
      return ok;
    }

    // Mode snapshot: at disable time we record the *current* mode of each
    // output we're disabling, so that on restore we can re-set that exact
    // mode rather than falling back to whatever cosmic-comp considers
    // "preferred". The Samsung's EDID-preferred is 3840x1080 while the user
    // runs it at its native 5120x1440 — preferred-mode fallback put them
    // back at 3840x1080 after each stream.
    //
    // Format: one line per output, `NAME WIDTH HEIGHT REFRESH_MILLIHZ`.
    // Refresh is in milliHz to match cosmic-randr's KDL mode-line format
    // (e.g. 119999 for 119.999 Hz).
    struct ModeSnapshot {
      std::string name;
      int w {0};
      int h {0};
      int refresh {0};  ///< milliHz
    };

    std::string disabled_modes_state_file() {
      const char *home = std::getenv("HOME");
      if (!home) return {};
      std::string path = std::string(home) + "/.cache/apollo";
      ::mkdir(path.c_str(), 0700);
      return path + "/disabled-output-modes";
    }

    void persist_disabled_modes(const std::vector<ModeSnapshot> &modes) {
      auto path = disabled_modes_state_file();
      if (path.empty() || modes.empty()) return;
      FILE *f = std::fopen(path.c_str(), "w");
      if (!f) return;
      for (const auto &m : modes) {
        std::fprintf(f, "%s %d %d %d\n", m.name.c_str(), m.w, m.h, m.refresh);
      }
      std::fclose(f);
    }

    std::vector<ModeSnapshot> read_disabled_modes() {
      std::vector<ModeSnapshot> result;
      auto path = disabled_modes_state_file();
      if (path.empty()) return result;
      FILE *f = std::fopen(path.c_str(), "r");
      if (!f) return result;
      char buf[256];
      while (std::fgets(buf, sizeof(buf), f)) {
        char name[128];
        int w = 0, h = 0, r = 0;
        if (std::sscanf(buf, "%127s %d %d %d", name, &w, &h, &r) == 4) {
          result.push_back({name, w, h, r});
        }
      }
      std::fclose(f);
      return result;
    }

    void clear_disabled_modes() {
      auto path = disabled_modes_state_file();
      if (!path.empty()) std::remove(path.c_str());
    }

    // Pull the *current* mode of each named output from cosmic-randr's KDL
    // listing. Used at disable time to record what to restore to. Outputs
    // without a current=#true mode in the listing (already disabled, or
    // freshly hotplugged) are simply omitted from the result.
    std::vector<ModeSnapshot> capture_current_modes(
        const std::vector<std::string> &names) {
      std::vector<ModeSnapshot> result;
      if (names.empty()) return result;
      std::string kdl;
      if (FILE *p = ::popen("timeout 3 cosmic-randr list --kdl 2>/dev/null", "r")) {
        std::array<char, 4096> chunk;
        while (auto n = ::fread(chunk.data(), 1, chunk.size(), p)) {
          kdl.append(chunk.data(), n);
        }
        ::pclose(p);
      }
      if (kdl.empty()) return result;
      for (const auto &name : names) {
        std::string header = "output \"" + name + "\"";
        size_t out_pos = kdl.find(header);
        if (out_pos == std::string::npos) continue;
        size_t modes_pos = kdl.find("modes {", out_pos);
        if (modes_pos == std::string::npos) continue;
        size_t modes_close = kdl.find("}", modes_pos);
        if (modes_close == std::string::npos) continue;
        size_t cur = kdl.find("current=#true", modes_pos);
        if (cur == std::string::npos || cur > modes_close) continue;
        // Walk back to start of the line so sscanf has the right slice.
        size_t line_start = kdl.rfind('\n', cur);
        line_start = (line_start == std::string::npos) ? 0 : line_start + 1;
        int w = 0, h = 0, r = 0;
        // Line shape: "    mode W H R [current=#true] [preferred=#true]"
        if (std::sscanf(kdl.c_str() + line_start, " mode %d %d %d", &w, &h, &r) == 3) {
          result.push_back({name, w, h, r});
        }
      }
      return result;
    }

    // Build a mutated KDL output config from `cosmic-randr list --kdl`,
    // forcing the `enabled=` flag for each named output in the disable
    // and enable sets, and pipe the result to `cosmic-randr kdl`. This
    // sends the entire desired state as ONE wlr-output-management IPC
    // request, so cosmic-comp processes the full transition under a
    // single backend.lock() acquisition. Separate `cosmic-randr enable`
    // / `disable` commands issue separate IPC requests, which leaves a
    // window between them where cosmic-comp's render scheduler can
    // contend for the same lock and deadlock — see the plan notes for
    // the freeze investigation.
    //
    // Returns true on success, false if the safety gate refused (would
    // leave 0 enabled outputs) or if cosmic-randr failed.
    bool apply_output_kdl_sync(const std::vector<std::string> &disable_set,
                                const std::vector<std::string> &enable_set,
                                const std::vector<ModeSnapshot> &mode_override = {}) {
      // Read current state.
      std::string current;
      if (FILE *p = ::popen("timeout 3 cosmic-randr list --kdl 2>/dev/null", "r")) {
        std::array<char, 4096> chunk;
        while (auto n = ::fread(chunk.data(), 1, chunk.size(), p)) {
          current.append(chunk.data(), n);
        }
        ::pclose(p);
      }
      if (current.empty()) {
        BOOST_LOG(warning) << "[evdi_grab] cosmic-randr list --kdl returned empty";
        return false;
      }

      auto in_set = [](const std::vector<std::string> &set, std::string_view name) {
        for (const auto &s : set) {
          if (s == name) return true;
        }
        return false;
      };

      // Walk lines. For every `output "NAME" enabled=...` header line,
      // rewrite the enabled= flag if NAME is in either set, and count
      // resulting enabled outputs for the safety gate.
      std::string out;
      out.reserve(current.size() + 64);
      int enabled_count = 0;
      size_t pos = 0;
      while (pos <= current.size()) {
        size_t eol = current.find('\n', pos);
        bool last = (eol == std::string::npos);
        std::string_view line {current.data() + pos, (last ? current.size() : eol) - pos};

        std::string mutated {line};
        if (line.substr(0, 8) == "output \"") {
          size_t name_end = line.find('"', 8);
          if (name_end != std::string_view::npos) {
            std::string_view name = line.substr(8, name_end - 8);
            bool want_disable = in_set(disable_set, name);
            bool want_enable = in_set(enable_set, name);
            // Replace the enabled=#... token in this line.
            size_t eq = mutated.find("enabled=#");
            if (eq != std::string::npos) {
              size_t end = mutated.find_first_of(" {", eq);
              if (end == std::string::npos) end = mutated.size();
              std::string repl = "enabled=#";
              if (want_disable) {
                repl += "false";
              } else if (want_enable) {
                repl += "true";
              } else {
                // Preserve whatever value is currently in the line.
                repl = std::string(mutated.substr(eq, end - eq));
              }
              mutated.replace(eq, end - eq, repl);
            }
            // Count effective enabled state.
            if (want_enable) {
              enabled_count++;
            } else if (!want_disable && mutated.find("enabled=#true") != std::string::npos) {
              enabled_count++;
            }
          }
        }

        out.append(mutated);
        if (last) break;
        out.push_back('\n');
        pos = eol + 1;
      }

      if (enabled_count <= 0) {
        BOOST_LOG(warning) << "[evdi_grab] kdl apply refused — would leave 0 outputs enabled";
        return false;
      }

      // Post-process: for every output we're flipping to enabled, make
      // sure its modes block has at least one mode marked current=#true.
      // cosmic-randr's `list --kdl` output OMITS current=#true for
      // disabled outputs, so a naive enabled flip leaves the apply path
      // with no mode to set — it then panics with `ModeNotFound` (exit
      // 101). Walk the assembled document, locate each enable-target's
      // modes block, and inject ` current=#true` on its preferred mode
      // (or the first mode if none is preferred) if no current already
      // exists.
      for (const auto &name : enable_set) {
        std::string header = "output \"" + name + "\"";
        size_t out_pos = out.find(header);
        if (out_pos == std::string::npos) continue;
        size_t modes_pos = out.find("modes {", out_pos);
        if (modes_pos == std::string::npos) continue;
        size_t modes_close = out.find("}", modes_pos);
        if (modes_close == std::string::npos) continue;
        std::string_view modes_block {out.data() + modes_pos, modes_close - modes_pos};
        if (modes_block.find("current=#true") != std::string_view::npos) {
          continue;  // already has a current mode, nothing to do
        }
        size_t inject_eol = std::string::npos;
        // Highest priority: caller passed a snapshot of the mode this
        // output had before we disabled it. Find that exact mode line
        // (matched on `mode W H REFRESH`) and re-mark it current.
        const ModeSnapshot *override_mode = nullptr;
        for (const auto &m : mode_override) {
          if (m.name == name) {
            override_mode = &m;
            break;
          }
        }
        if (override_mode) {
          char needle[64];
          std::snprintf(needle, sizeof(needle), "    mode %d %d %d",
                        override_mode->w, override_mode->h, override_mode->refresh);
          size_t mode_line = out.find(needle, modes_pos);
          if (mode_line != std::string::npos && mode_line < modes_close) {
            inject_eol = out.find('\n', mode_line);
            if (inject_eol > modes_close) inject_eol = std::string::npos;
          } else {
            BOOST_LOG(warning) << "[evdi_grab] mode override " << override_mode->w
                               << "x" << override_mode->h << "@"
                               << override_mode->refresh << " not found in modes "
                               << "block for " << name << "; falling back to preferred";
          }
        }
        // Fallback: the mode marked preferred=#true.
        if (inject_eol == std::string::npos) {
          size_t pref_pos = out.find("preferred=#true", modes_pos);
          if (pref_pos != std::string::npos && pref_pos < modes_close) {
            inject_eol = out.find('\n', pref_pos);
            if (inject_eol > modes_close) inject_eol = std::string::npos;
          }
        }
        // Last resort: the first `mode ` line inside the block.
        if (inject_eol == std::string::npos) {
          size_t first_mode = out.find("    mode ", modes_pos);
          if (first_mode == std::string::npos || first_mode > modes_close) continue;
          inject_eol = out.find('\n', first_mode);
          if (inject_eol == std::string::npos || inject_eol > modes_close) continue;
        }
        out.insert(inject_eol, " current=#true");
      }

      // Dump the mutated payload to disk before sending so we can debug
      // the kdl parser rejecting it. Overwritten on each apply — keep only
      // the most recent attempt. cosmic-randr's stderr is also captured so
      // we get the kdl crate's parse-error location when it panics.
      if (FILE *dump = std::fopen("/tmp/apollo-last-kdl-payload.kdl", "w")) {
        std::fwrite(out.data(), 1, out.size(), dump);
        std::fclose(dump);
      }

      // Pipe to cosmic-randr kdl. One IPC request, atomic apply, atomic
      // rollback on failure inside cosmic-comp. Bumped from 5s → 8s → 20s
      // because the first kdl apply after a high-res EVDI hot-plug
      // triggers cosmic-comp's initialize_output for that surface, which
      // does the first scanout-fb allocation (~33MB at 4K, ~57MB at 5K),
      // first render, and an atomic DRM commit that waits for the EVDI
      // kernel driver's page-flip event. The whole chain can legitimately
      // take 10–15s the first time the EVDI is set to a new mode. Killing
      // it with a tight timeout while it's mid-commit leaves cosmic-comp
      // in a partially-applied state that wedges its wlr-output-management
      // dispatcher (cosmic-randr list also stops responding). 20s gives
      // the first commit room to complete; subsequent applies in the same
      // session land in <1s because the scanout fb is already sized.
      FILE *w = ::popen("timeout 20 cosmic-randr kdl 2>/tmp/apollo-last-kdl-stderr.log", "w");
      if (!w) {
        BOOST_LOG(warning) << "[evdi_grab] failed to launch cosmic-randr kdl";
        return false;
      }
      size_t wrote = ::fwrite(out.data(), 1, out.size(), w);
      int rc = ::pclose(w);
      if (rc != 0 || wrote != out.size()) {
        BOOST_LOG(warning) << "[evdi_grab] cosmic-randr kdl exit=" << rc
                            << " wrote=" << wrote << "/" << out.size()
                            << " — payload at /tmp/apollo-last-kdl-payload.kdl"
                            << ", stderr at /tmp/apollo-last-kdl-stderr.log";
        return false;
      }
      return true;
    }

    // Fire the atomic kdl apply in a detached thread so the caller (the
    // capture loop, OutputRestoreGuard destructor) doesn't block on the
    // cosmic-randr round-trip. Apollo's session::join has a 10-second
    // hang-detect that core-dumps the process if a capture thread
    // doesn't return on disconnect; this preserves that liveness while
    // still doing the work synchronously off-thread.
    void apply_output_kdl_async(std::vector<std::string> disable_set,
                                  std::vector<std::string> enable_set) {
      std::thread([dis = std::move(disable_set), en = std::move(enable_set)]() {
        apply_output_kdl_sync(dis, en);
      }).detach();
    }

    // Minimal-request equivalents of apply_output_kdl_sync. Invoke the
    // cosmic-randr `disable <NAME>` and `enable <NAME>` subcommands
    // directly instead of piping the full-world kdl payload. The kdl
    // path was selected originally to bundle everything under one
    // backend.lock() acquisition, on the theory that separate apply
    // calls would race. Live observation contradicts that theory: the
    // full-world kdl apply itself wedges cosmic-comp's render scheduler
    // (DrmOutputManager::lock takes write on every per-device compositor
    // RwLock, blocking all surface threads from reading; main thread
    // then waits on a sync channel from those surface threads → hang).
    // cosmic-settings GUI's display toggle is observed to work cleanly,
    // and it issues the minimal-request shape (disable_head(target),
    // skip everyone else) rather than the full-world re-apply. We
    // replicate that here. 20s timeout matches the prior path.
    //
    // Returns true on cosmic-randr exit code 0, false otherwise.
    bool cosmic_randr_disable(const std::string &output_name) {
      if (output_name.empty()) return false;
      // Output name comes from cosmic-randr list — alphanumeric +
      // dash + digit, no quoting hazards. Defensive double-quote
      // anyway in case future hardware introduces oddities.
      char cmd[256];
      std::snprintf(cmd, sizeof(cmd),
                    "timeout 20 cosmic-randr disable \"%s\" >/dev/null 2>&1",
                    output_name.c_str());
      int rc = std::system(cmd);
      return WIFEXITED(rc) && WEXITSTATUS(rc) == 0;
    }
    bool cosmic_randr_enable(const std::string &output_name) {
      if (output_name.empty()) return false;
      char cmd[256];
      std::snprintf(cmd, sizeof(cmd),
                    "timeout 20 cosmic-randr enable \"%s\" >/dev/null 2>&1",
                    output_name.c_str());
      int rc = std::system(cmd);
      return WIFEXITED(rc) && WEXITSTATUS(rc) == 0;
    }

    // Compatibility shim for single-output flips. Routes through the
    // atomic apply so multi-output transitions issued back-to-back
    // (e.g. disable A then disable B from a loop) still all share the
    // safety gate and atomic semantics. Calls site that wants atomic
    // multi-output behavior should call apply_output_kdl_* directly.
    bool toggle_output(const std::string &output_name, bool enable) {
      if (output_name.empty()) return false;
      if (enable) {
        apply_output_kdl_async({}, {output_name});
      } else {
        apply_output_kdl_async({output_name}, {});
      }
      return true;
    }

    // Parse the current scale of a named output from cosmic-randr's KDL
    // listing. Returns std::nullopt if the output isn't found or the
    // scale node can't be located. cosmic-randr emits scale as a child
    // node inside the output's block, e.g.
    //   output "DP-3" enabled=#true {
    //     scale 1.00
    //     ...
    //   }
    std::optional<double> read_evdi_scale(const std::string &output_name) {
      if (output_name.empty()) return std::nullopt;
      std::string kdl;
      if (FILE *p = ::popen("timeout 3 cosmic-randr list --kdl 2>/dev/null", "r")) {
        std::array<char, 4096> chunk;
        while (auto n = ::fread(chunk.data(), 1, chunk.size(), p)) {
          kdl.append(chunk.data(), n);
        }
        ::pclose(p);
      }
      if (kdl.empty()) return std::nullopt;

      // Find this output's block. Bound the scale search to before the
      // next `output "` header (or EOF) so we don't grab a neighbour's.
      std::string header = "output \"" + output_name + "\"";
      size_t pos = kdl.find(header);
      if (pos == std::string::npos) return std::nullopt;
      size_t next_output = kdl.find("\noutput \"", pos + header.size());
      size_t block_end = (next_output == std::string::npos) ? kdl.size() : next_output;
      std::string_view block {kdl.data() + pos, block_end - pos};

      // Match the `scale ` child node at start of a line (after indent).
      // KDL emits two-space indent: "  scale 1.00".
      size_t s = block.find("\n  scale ");
      if (s == std::string_view::npos) return std::nullopt;
      s += 9;  // strlen("\n  scale ")
      size_t e = block.find_first_of(" \t\r\n", s);
      if (e == std::string_view::npos) e = block.size();
      std::string num {block.substr(s, e - s)};
      try {
        return std::stod(num);
      } catch (...) {
        return std::nullopt;
      }
    }

    // Apply a new scale to a named output by mutating the KDL document
    // and piping the result back through `cosmic-randr kdl` (atomic apply
    // by cosmic-comp; also persists to ~/.local/state/cosmic-comp/outputs.ron).
    // Direct writes to outputs.ron are NOT picked up live — cosmic-comp
    // doesn't watch it — so this round-trip is the only way to live-apply
    // scale changes.
    bool apply_evdi_scale(const std::string &output_name, double scale) {
      if (output_name.empty() || scale <= 0.0) return false;
      std::string kdl;
      if (FILE *p = ::popen("timeout 3 cosmic-randr list --kdl 2>/dev/null", "r")) {
        std::array<char, 4096> chunk;
        while (auto n = ::fread(chunk.data(), 1, chunk.size(), p)) {
          kdl.append(chunk.data(), n);
        }
        ::pclose(p);
      }
      if (kdl.empty()) {
        BOOST_LOG(warning) << "[evdi_grab] apply_evdi_scale: cosmic-randr list --kdl returned empty";
        return false;
      }

      // Locate the `output "NAME"` block and rewrite its `scale` child
      // node value. Bound the search to before the next `output "` so we
      // don't accidentally mutate a neighbour output.
      std::string header = "output \"" + output_name + "\"";
      size_t out_pos = kdl.find(header);
      if (out_pos == std::string::npos) {
        BOOST_LOG(warning) << "[evdi_grab] apply_evdi_scale: output not found in KDL: " << output_name;
        return false;
      }
      size_t next_output = kdl.find("\noutput \"", out_pos + header.size());
      size_t block_end = (next_output == std::string::npos) ? kdl.size() : next_output;
      size_t s = kdl.find("\n  scale ", out_pos);
      if (s == std::string::npos || s >= block_end) {
        BOOST_LOG(warning) << "[evdi_grab] apply_evdi_scale: scale node not found in output block: " << output_name;
        return false;
      }
      s += 9;  // strlen("\n  scale ")
      size_t e = kdl.find_first_of(" \t\r\n", s);
      if (e == std::string::npos || e > block_end) e = block_end;
      char buf[32];
      std::snprintf(buf, sizeof(buf), "%g", scale);
      kdl.replace(s, e - s, buf);

      if (FILE *dump = std::fopen("/tmp/apollo-last-kdl-payload.kdl", "w")) {
        std::fwrite(kdl.data(), 1, kdl.size(), dump);
        std::fclose(dump);
      }
      // 20s timeout matches apply_output_kdl_sync — see rationale there.
      FILE *w = ::popen("timeout 20 cosmic-randr kdl 2>/tmp/apollo-last-kdl-stderr.log", "w");
      if (!w) {
        BOOST_LOG(warning) << "[evdi_grab] apply_evdi_scale: failed to launch cosmic-randr kdl";
        return false;
      }
      size_t wrote = ::fwrite(kdl.data(), 1, kdl.size(), w);
      int rc = ::pclose(w);
      if (rc != 0 || wrote != kdl.size()) {
        BOOST_LOG(warning) << "[evdi_grab] apply_evdi_scale: cosmic-randr kdl exit=" << rc
                            << " wrote=" << wrote << "/" << kdl.size();
        return false;
      }
      return true;
    }

    // Nearest standard mode the EDID's classic DTD can represent. Mirrors
    // VDISPLAY::cap_to_displayable in virtual_display.cpp — keep these
    // two lists in sync until we add DisplayID and the cap becomes
    // unnecessary. Used as the fallback when apply_evdi_mode's requested
    // dims are rejected with ModeNotFound (because the EDID was capped
    // here but apollo's `requested_width_/height_` still carries the
    // original client-requested dims).
    std::pair<int, int> nearest_standard_mode(int w, int h) {
      if (w <= 4095 && h <= 4095) return {w, h};
      static const std::pair<int, int> standards[] = {
        {3840, 2160}, {3440, 1440}, {2560, 1440}, {2560, 1080},
        {1920, 1200}, {1920, 1080}, {1680, 1050}, {1280, 720},
      };
      const double aspect = static_cast<double>(w) / static_cast<double>(h);
      double best_diff = 1e9;
      std::pair<int, int> best = {3840, 2160};
      for (const auto &s : standards) {
        double s_aspect = static_cast<double>(s.first) / static_cast<double>(s.second);
        double diff = std::abs(s_aspect - aspect);
        if (diff < best_diff) { best_diff = diff; best = s; }
      }
      return best;
    }

    // Force cosmic-comp to set a specific mode on a named output. Uses
    // cosmic-randr's CLI `mode` subcommand rather than the kdl mutation
    // path: simpler, no parsing of the live kdl needed, and the CLI
    // resolves the refresh rate from the output's advertised modes
    // automatically. We avoid passing --refresh because apollo's EDID
    // advertises only one mode for the requested resolution, so there's
    // nothing to disambiguate.
    //
    // Why this exists: after `evdi_disconnect → evdi_connect2(new_edid)`,
    // cosmic-comp accepts the new EDID but doesn't reevaluate its current
    // mode against the new EDID's preferred mode — it keeps whatever
    // mode was active when this EVDI plane was first seen this session.
    // Result: a 1080p-first session leaves cosmic-comp's EVDI scanout
    // framebuffer at 1080p forever, and apollo's correctly-sized capture
    // buffer for any subsequent resolution mismatches efb->base.{width,
    // height} inside the kernel — grab_pixels returns -EINVAL on every
    // call (see evdi_painter.c:1144) and the client sees black. Calling
    // `cosmic-randr mode` after each EDID swap forces cosmic-comp to
    // resize the scanout fb to match what apollo asked for.
    //
    // Fallback: when the requested mode isn't in the EDID's advertised
    // list (cosmic-randr returns ModeNotFound; happens for >4K because
    // VDISPLAY caps the EDID — see cap_to_displayable in virtual_display
    // .cpp), retry with the nearest-standard mode that matches what the
    // capped EDID actually advertises. This keeps cosmic-comp's scanout
    // fb in sync with the capture buffer.
    // Pass scale > 0.0 to apply mode AND scale atomically in one
    // cosmic-randr call. Doing them separately races: `cosmic-randr mode`
    // resets the output's scale to 1.0 as part of the mode change, and
    // any follow-up scale-apply lands too late — cosmic-comp finishes
    // the mode change AFTER the scale-apply, snapping scale back to 1.0.
    // Apollo's live-scale monitor then sees the 1.0 and persists that
    // as the client's preference, silently corrupting the saved scale
    // on every reconnect. The combined `mode --scale` invocation
    // sidesteps the race entirely.
    bool apply_evdi_mode(const std::string &output_name, int width, int height,
                          double scale = 0.0) {
      if (output_name.empty() || width <= 0 || height <= 0) return false;
      auto run = [&output_name, scale](int w, int h) {
        char cmd[320];
        if (scale > 0.0) {
          std::snprintf(cmd, sizeof(cmd),
                        "timeout 20 cosmic-randr mode --scale %g \"%s\" %d %d "
                        ">/dev/null 2>/tmp/apollo-last-mode-stderr.log",
                        scale, output_name.c_str(), w, h);
        } else {
          std::snprintf(cmd, sizeof(cmd),
                        "timeout 20 cosmic-randr mode \"%s\" %d %d "
                        ">/dev/null 2>/tmp/apollo-last-mode-stderr.log",
                        output_name.c_str(), w, h);
        }
        int rc = std::system(cmd);
        return WIFEXITED(rc) && WEXITSTATUS(rc) == 0;
      };
      if (run(width, height)) return true;
      auto [fb_w, fb_h] = nearest_standard_mode(width, height);
      if (fb_w == width && fb_h == height) {
        BOOST_LOG(warning) << "[evdi_grab] apply_evdi_mode: cosmic-randr "
                              "mode failed for " << output_name << " "
                           << width << "x" << height << " (no fallback to "
                              "try; check /tmp/apollo-last-mode-stderr.log)";
        return false;
      }
      BOOST_LOG(info) << "[evdi_grab] apply_evdi_mode: " << width << "x"
                      << height << " unavailable on " << output_name
                      << " — falling back to nearest standard "
                      << fb_w << "x" << fb_h
                      << " (likely capped by VDISPLAY's EDID for >4K)";
      if (run(fb_w, fb_h)) return true;
      BOOST_LOG(warning) << "[evdi_grab] apply_evdi_mode: fallback "
                         << fb_w << "x" << fb_h << " also failed for "
                         << output_name
                         << " (stderr at /tmp/apollo-last-mode-stderr.log)";
      return false;
    }

    // Health check for cosmic-comp's wlr-output-management responder.
    // The wedges that bite us are characterised by `cosmic-randr list`
    // hanging — backend.lock() is held, the responder can't service
    // new requests, and any kdl apply we issue piles up behind the
    // contention until something terminal. Returns true if cosmic-randr
    // exits 0 within the timeout (compositor healthy enough to accept
    // an apply). Cheap — we run `list` not `list --kdl`, so we only
    // pay for the protocol handshake + a few hundred bytes of plain
    // text, not the full kdl serialization.
    bool cosmic_comp_responsive(int timeout_ms = 1500) {
      char cmd[64];
      std::snprintf(cmd, sizeof(cmd),
                    "timeout %d.%03d cosmic-randr list >/dev/null 2>&1",
                    timeout_ms / 1000, timeout_ms % 1000);
      int rc = std::system(cmd);
      return WIFEXITED(rc) && WEXITSTATUS(rc) == 0;
    }

    // Probe the wlr-output-management APPLY code path. `cosmic_comp_responsive`
    // above only tests `cosmic-randr list`, which is served by a different
    // dispatcher inside cosmic-comp than `apply`. We've observed wedges where
    // `list` is fast but `apply` deadlocks for >5s — a half-stuck state that
    // the list-only probe can't detect. This helper captures current config
    // (cheap) and pipes it back as a no-op apply (cosmic-comp will reconcile
    // against current state and return immediately on a healthy responder).
    // Splits the timeout budget across the two stages so total latency stays
    // close to the list-only probe's budget.
    bool cosmic_comp_apply_responsive(int timeout_ms = 1500) {
      int read_budget = timeout_ms / 2;
      int write_budget = timeout_ms - read_budget;
      std::string kdl;
      char read_cmd[96];
      std::snprintf(read_cmd, sizeof(read_cmd),
                    "timeout %d.%03d cosmic-randr list --kdl 2>/dev/null",
                    read_budget / 1000, read_budget % 1000);
      if (FILE *p = ::popen(read_cmd, "r")) {
        std::array<char, 4096> chunk;
        while (auto n = ::fread(chunk.data(), 1, chunk.size(), p)) {
          kdl.append(chunk.data(), n);
        }
        int rrc = ::pclose(p);
        if (!WIFEXITED(rrc) || WEXITSTATUS(rrc) != 0 || kdl.empty()) {
          return false;
        }
      } else {
        return false;
      }
      char write_cmd[96];
      std::snprintf(write_cmd, sizeof(write_cmd),
                    "timeout %d.%03d cosmic-randr kdl >/dev/null 2>/dev/null",
                    write_budget / 1000, write_budget % 1000);
      FILE *w = ::popen(write_cmd, "w");
      if (!w) return false;
      size_t wrote = ::fwrite(kdl.data(), 1, kdl.size(), w);
      int wrc = ::pclose(w);
      return WIFEXITED(wrc) && WEXITSTATUS(wrc) == 0 && wrote == kdl.size();
    }

    // Poll cosmic-randr list --kdl until the named output reports
    // enabled=#false (or disappears from the listing), up to max_ms.
    // Returns true on confirmation, false on timeout or list failure.
    //
    // This is the apply-confirmation gate for the split-disable train.
    // The fixed-delay approach (sleep N ms then proceed) was unreliable
    // at high resolutions: wlr-output-management's apply path returns
    // before cosmic-comp's render scheduler has fully released the
    // disabled Surface, and a second apply landing during that cleanup
    // window deadlocks on shared backend state. Polling gives the
    // responder as much time as it actually needs and also serves as
    // the wedge detector — if list hangs or errors, the compositor is
    // already in trouble and we should roll back instead of layering
    // more applies on top.
    bool poll_output_disabled(const std::string &name, int max_ms = 10000) {
      auto deadline = std::chrono::steady_clock::now() +
                      std::chrono::milliseconds(max_ms);
      const std::string needle = "output \"" + name + "\"";
      while (std::chrono::steady_clock::now() < deadline) {
        std::string kdl;
        FILE *p = ::popen("timeout 2 cosmic-randr list --kdl 2>/dev/null", "r");
        if (!p) {
          return false;
        }
        std::array<char, 4096> chunk;
        while (auto n = ::fread(chunk.data(), 1, chunk.size(), p)) {
          kdl.append(chunk.data(), n);
        }
        int rc = ::pclose(p);
        if (!WIFEXITED(rc) || WEXITSTATUS(rc) != 0 || kdl.empty()) {
          // cosmic-randr list itself hung or errored — compositor wedged.
          return false;
        }
        size_t pos = kdl.find(needle);
        if (pos == std::string::npos) {
          // Output gone from listing — fully removed, treat as disabled.
          return true;
        }
        size_t line_end = kdl.find('\n', pos);
        std::string_view header(
            kdl.data() + pos,
            (line_end == std::string::npos ? kdl.size() - pos : line_end - pos));
        if (header.find("enabled=#false") != std::string_view::npos) {
          return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
      return false;
    }

    class evdi_display_t: public display_t {
    public:
      evdi_display_t(const std::string &name, const video::config_t &config, mem_type_e hwdevice_type):
          display_name_(name),
          mem_type_(mem_type_e::system),
          hwdevice_type_(hwdevice_type),
          delay_(std::chrono::nanoseconds(1'000'000'000ll / std::max(config.framerate, 1))),
          requested_width_(config.width),
          requested_height_(config.height),
          client_uuid_(config.client_uuid) {
      }

      bool init() {
        // Seed width/height/stride from the CLIENT-requested dimensions
        // BEFORE the probe runs. The base display_t's `width`/`height`
        // members are not value-initialized, so reading them before the
        // probe writes valid data hands swscaler stack garbage. The probe
        // also returns rc==1 (timeout) on a fresh EVDI device that hasn't
        // received its first mode_changed event yet, and that path leaves
        // the caller's CapturedFrame{} untouched — fallback dims must come
        // from somewhere stable.
        width = requested_width_;
        height = requested_height_;
        env_width = width;
        env_height = height;
        stride_ = width * 4;

        VDISPLAY::CapturedFrame probe {};
        // Register the capture buffer with VDISPLAY. This allocates the BGRA
        // buffer that the EVDI kernel module will write into.
        if (!VDISPLAY::registerCaptureBuffer(display_name_)) {
          BOOST_LOG(error) << "[evdi_grab] Failed to register capture buffer for "
                           << display_name_;
          return false;
        }

        // Force-enable the EVDI output in cosmic-comp BEFORE the first
        // captureFrame. After a previous session's restore disabled the
        // EVDI, cosmic-comp persists per-make/model state ("Arlotto
        // Comnet Inc / APOLLO VDISP") and re-applies enabled=#false to
        // the fresh hotplug. With the EVDI marked disabled, cosmic-comp
        // doesn't page-flip into its buffer — libevdi's evdi_grab_pixels
        // then spins on its GEM MMAP ioctl returning EAGAIN at ~80k
        // calls/sec, burning 70%+ CPU forever in init(). Verified live
        // via strace + gdb backtrace on a hung apollo: stack was
        // ioctl → evdi_grab_pixels → captureFrame → init() →
        // probe_encoders → nvhttp::launch.
        //
        // Poll briefly for cosmic-comp to surface the EVDI head, then
        // if it shows current_width==0 (= no mode set = disabled in the
        // kdl listing), issue an EVDI-only kdl apply to enable it.
        // The apply is single-output and adds no other outputs to the
        // disable_set, so it can't deadlock cosmic-comp the way prior
        // multi-output applies did. Sync because we MUST land the
        // enable before captureFrame; an async apply would race the
        // grab_pixels spin and we'd still hang.
        {
          auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(800);
          std::string evdi_name;
          bool found_and_enabled = false;
          while (std::chrono::steady_clock::now() < deadline) {
            CompositorLayout pre {};
            if (find_compositor_layout(pre) && !pre.evdi_output_name.empty()) {
              evdi_name = pre.evdi_output_name;
              if (pre.evdi_current_width > 0) {
                found_and_enabled = true;
                break;
              }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
          if (!found_and_enabled && !evdi_name.empty()) {
            BOOST_LOG(info) << "[evdi_grab] Pre-init: EVDI '" << evdi_name
                            << "' shows as disabled in cosmic-comp — "
                            "force-enabling before captureFrame to break "
                            "the libevdi grab_pixels EAGAIN spin";
            apply_output_kdl_sync({}, {evdi_name});
            // Give cosmic-comp a tick to start page-flipping into the EVDI
            // before we ask libevdi for a frame.
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
          } else if (!found_and_enabled) {
            BOOST_LOG(warning) << "[evdi_grab] Pre-init: EVDI not found in "
                                  "cosmic-randr listing after 800ms — "
                                  "proceeding anyway, captureFrame may "
                                  "spin if cosmic-comp didn't pick up the "
                                  "hotplug";
          }
        }

        // Drive one capture cycle to pick up the buffer dimensions. EVDI
        // copies the EDID-advertised resolution to the buffer header on the
        // first request_update, so a single call is enough.
        int rc = VDISPLAY::captureFrame(display_name_, &probe, 500);
        if (rc < 0) {
          BOOST_LOG(error) << "[evdi_grab] Initial captureFrame failed for "
                           << display_name_;
          return false;
        }

        // NOTE: do NOT force a cosmic-randr mode switch here. Apollo's
        // encoder-probe phase creates multiple display_t instances back-to-
        // back, each with a different probe config (1920x1080, etc.). If we
        // force-switch the EVDI mode on every init(), the mode flickers
        // during probe, the buffer registration races with mode_changed
        // events, and probe.width/height collapse to 0 → swscaler errors
        // and black frames on the client. cosmic-comp picks the EDID's
        // preferred mode (which is the client's requested resolution since
        // createVirtualDisplay generates the EDID for exactly that res), so
        // the right behavior is to accept whatever it picked.
        // rc==1 (timeout) keeps the requested-resolution seeds above; the
        // capture loop will retry and learn the real dims later.

        if (probe.width > 0) width = probe.width;
        if (probe.height > 0) height = probe.height;
        env_width = width;
        env_height = height;
        if (probe.stride > 0) stride_ = probe.stride;
        else stride_ = width * 4;

        // Find where cosmic-comp placed the EVDI Wayland output and the total
        // compositor desktop extent. The offset lets the input pipeline
        // translate client-side absolute coords into the EVDI region; the
        // total extent is what uinput's ABS axes get scaled against.
        CompositorLayout layout {};
        // Recover from a previous session that didn't restore physical
        // outputs (apollo crash, hard reset). The state file lists outputs
        // that were disabled but never re-enabled — restore them BEFORE we
        // query the compositor layout so they show up in subsequent
        // find_compositor_layout calls and our normal disable/restore cycle
        // can take ownership of them again.
        {
          // Session init runs immediately after the EVDI head is attached
          // and cosmic-comp is still processing the EVDI mode-set. ANY
          // cosmic-randr kdl apply issued in this window deadlocks the
          // compositor (system-wide freeze, hard reset required). So we
          // do not apply anything here — recovery is exclusively driven
          // by evdi_grab_startup_recovery() at apollo startup (which runs
          // before any EVDI exists) and by the destructor's systemd
          // restart kick. If leftover state files are present at session
          // init time, something is unusual (startup recovery didn't fire
          // or failed); log it but don't try to be heroic.
          auto leftover = read_disabled_state();
          if (!leftover.empty()) {
            BOOST_LOG(warning) << "[evdi_grab] Unexpected leftover state at "
                               << "session init: " << leftover.size()
                               << " outputs. Skipping in-process restore "
                               << "(unsafe in this window); recovery will "
                               << "run at next apollo restart.";
          }
        }

        if (find_compositor_layout(layout)) {
          offset_x = layout.evdi_offset_x;
          offset_y = layout.evdi_offset_y;
          env_width = layout.total_width;
          env_height = layout.total_height;
          BOOST_LOG(info) << "[evdi_grab] EVDI head at compositor offset ("
                          << offset_x << ", " << offset_y << "), total desktop "
                          << env_width << "x" << env_height;
          // Save which physical outputs to disable; the actual disable
          // happens in capture() and is paired with a scope guard that
          // restores them on every exit path. This way a "session paused"
          // (without full display_t teardown) immediately gives the user
          // their desk back, and the next "session resumed" re-disables.
          evdi_output_name_ = layout.evdi_output_name;
          disabled_outputs_ = layout.other_enabled_outputs;
          // Refresh the cross-session snapshot of physicals. If a future
          // session starts with physicals already disabled (because a
          // previous one crashed before restoring), its destructor will
          // union this snapshot into its restore set so monitors come back
          // without an apollo restart. Refreshed on every healthy init so
          // newly-hotplugged monitors are picked up automatically.
          if (!layout.other_enabled_outputs.empty()) {
            persist_known_physicals(layout.other_enabled_outputs);
          }
        } else {
          BOOST_LOG(warning) << "[evdi_grab] Could not determine compositor "
                                "layout via cosmic-randr; absolute mouse "
                                "coords may be off";
        }

#ifdef APOLLO_EVDI_GPU_CAPTURE
        // Prefer the GPU path: the compositor renders each frame into a GPU
        // buffer of ours and NVENC reads it there. The CPU path below stays
        // as the fallback for compositors and encoders that cannot do this.
        if (hwdevice_type_ == mem_type_e::cuda && !evdi_output_name_.empty()) {
          if (gpu_capture_failed) {
            BOOST_LOG(info) << "[evdi_grab] GPU capture failed earlier in this run; using the CPU capture path";
          } else if ((gpu_capture_ = wl::ext_capture_t::create(evdi_output_name_))) {
            mem_type_ = mem_type_e::cuda;
            BOOST_LOG(info) << "[evdi_grab] GPU capture path active (zero-copy) for " << evdi_output_name_;
          } else {
            BOOST_LOG(info) << "[evdi_grab] GPU capture is not available; using the CPU capture path";
          }
        }
#endif

        BOOST_LOG(info) << "[evdi_grab] Capture initialized: " << width << "x"
                        << height << " stride=" << stride_;
        return true;
      }

#ifdef APOLLO_EVDI_GPU_CAPTURE
      /**
       * @brief One iteration of the GPU capture path.
       * @return A value when capture() must return it; nothing to continue the loop.
       */
      std::optional<capture_e> capture_gpu_frame(const push_captured_image_cb_t &push_captured_image_cb,
                                                 const pull_free_image_cb_t &pull_free_image_cb,
                                                 bool &evdi_live) {
        using namespace std::chrono_literals;
        const auto now = std::chrono::steady_clock::now();

        auto fall_back = [&](const char *why) {
          gpu_capture_failed = true;
          BOOST_LOG(warning) << "[evdi_grab] GPU capture failed (" << why
                             << "). Falling back to the CPU capture path.";
          return capture_e::reinit;
        };

        auto heartbeat = [&]() -> std::optional<capture_e> {
          std::shared_ptr<img_t> none;
          if (!push_captured_image_cb(std::move(none), false)) {
            return capture_e::ok;
          }
          return std::nullopt;
        };

        // Keep draining the EVDI device. The kernel driver completes a page
        // flip only when a client takes the update. Without this the
        // compositor waits for a vblank that never comes and renders nothing,
        // also not for the capture. In capture-only mode the compositor does
        // not flip, so this is a poll with no copy.
        {
          VDISPLAY::CapturedFrame drained {};
          VDISPLAY::captureFrame(display_name_, &drained, 0);
        }

        // The head is not at the size this display was set up for: a mode
        // change is in progress, or it finished and the encoder must follow.
        if (gpu_capture_->width() != width || gpu_capture_->height() != height) {
          gpu_capture_->dispatch(100ms);
          if (!gpu_size_mismatch_since_) {
            gpu_size_mismatch_since_ = now;
          } else if (now - *gpu_size_mismatch_since_ > 5s) {
            BOOST_LOG(info) << "[evdi_grab] EVDI head is " << gpu_capture_->width() << "x" << gpu_capture_->height()
                            << " but capture was set up for " << width << "x" << height << "; reinitializing";
            return capture_e::reinit;
          }
          return heartbeat();
        }
        gpu_size_mismatch_since_.reset();

        std::shared_ptr<img_t> img_out;
        if (!pull_free_image_cb(img_out)) {
          return capture_e::ok;  // shutdown
        }
        auto *img = static_cast<gpu_img_t *>(img_out.get());
        img->reset();

        // Short waits until the first frame, so that the drain above runs often.
        switch (gpu_capture_->capture(evdi_live ? 1000ms : 100ms, img->sd, img->lease)) {
          case wl::ext_capture_t::status_e::ok:
            break;
          case wl::ext_capture_t::status_e::timeout:
            if (!gpu_last_frame_) {
              gpu_last_frame_ = now;
            } else if (now - *gpu_last_frame_ > 15s) {
              return fall_back("no frame from the compositor for 15 s");
            }
            return heartbeat();
          case wl::ext_capture_t::status_e::error:
            return fall_back("capture session error");
        }

        gpu_last_frame_ = now;
        if (!evdi_live) {
          evdi_live = true;
          BOOST_LOG(info) << "[evdi_grab] EVDI confirmed live — the compositor delivered a GPU frame";
        }

        img->sequence = ++gpu_sequence_;
        img->frame_timestamp = std::chrono::steady_clock::now();
        if (!push_captured_image_cb(std::move(img_out), true)) {
          return capture_e::ok;
        }
        return std::nullopt;
      }
#endif

      capture_e capture(const push_captured_image_cb_t &push_captured_image_cb,
                        const pull_free_image_cb_t &pull_free_image_cb,
                        bool * /*cursor*/) override {
        // Defer the cosmic-randr disable until the EVDI is actively
        // delivering frames. If we disable Samsung while cosmic-comp is
        // still finishing the EVDI mode-set, cosmic-comp tries to migrate
        // the desktop to an output that isn't rendering yet and the whole
        // compositor (and every client) deadlocks. The freeze was system-
        // wide and forced a hard reboot during testing.
        //
        // Wait for kFramesBeforeDisable successful captures first — that
        // confirms cosmic-comp is page-flipping into the EVDI and our
        // consumer is draining the flips. After that the layout swap is
        // safe.
        // Coordination state shared between OutputRestoreGuard (which lives
        // on capture()'s stack) and the detached split-disable thread.
        //
        // Heap-allocated and held by shared_ptr on BOTH sides. capture() can
        // and does return while the split-disable train is still mid-apply:
        // a wedged cosmic-comp makes each cosmic_randr_disable burn its full
        // 8s timeout and each poll_output_disabled its full 10s, so the train
        // easily outlives the session. The thread previously captured
        // inline_rollback_done by reference into capture()'s frame and wrote
        // it after the guard was destroyed, which segfaulted in
        // rollback_partial. Every other cross-thread flag in this function
        // (scale_apply_done, last_known_scale, scale_poll_in_flight) already
        // uses this shared_ptr idiom.
        struct SplitDisableState {
          // Set by the split-disable thread when it re-enabled the outputs it
          // had already disabled — either because an apply failed partway
          // through the train, or because the session ended under it (see
          // abort_requested). Either way the physicals are already back, so
          // the destructor's restore thread skips its own in-process restore
          // rather than pushing more apply churn into a degraded compositor.
          std::atomic<bool> inline_rollback_done {false};
          // True from just before the split-disable thread is spawned until
          // it has finished (set by an RAII guard inside the thread so every
          // exit path clears it). The destructor's restore thread waits on
          // this before applying anything of its own: two cosmic-randr
          // appliers racing on the same wlr-output-management responder is
          // exactly the wedge this whole path exists to avoid.
          std::atomic<bool> in_flight {false};
          // Set by the destructor to tell an in-flight split-disable train to
          // stop issuing further applies and roll back what it has already
          // disabled. Checked between applies, so the train winds down within
          // one in-progress cosmic-randr call instead of running the full
          // remaining sequence against a compositor nobody is streaming from.
          std::atomic<bool> abort_requested {false};
        };

        struct OutputRestoreGuard {
          bool armed {false};
          bool tiling_was_disabled {false};
          // Shared with the detached split-disable thread — see
          // SplitDisableState. Never capture its members by reference into a
          // detached thread; copy the shared_ptr instead.
          std::shared_ptr<SplitDisableState> split {
              std::make_shared<SplitDisableState>() };
          // Populated from the enclosing evdi_display_t at construction
          // so the destructor can snapshot per-client EVDI state when the
          // last session is ending. Both empty == no per-client snapshot.
          std::string client_uuid;
          std::string evdi_output_name;
          // Streaming resolution for this session (the key the saved scale
          // is recorded under). 0/0 means we can't snapshot.
          int width {0};
          int height {0};
          ~OutputRestoreGuard() {
            BOOST_LOG(info) << "[evdi_grab][debug] ~OutputRestoreGuard fired";
            // Multi-client gate: if other streaming sessions are still
            // active, this destructor is firing for ONE of several
            // concurrent clients (e.g. Phone disconnected but Mac is
            // still streaming). All the cleanup below — autotile
            // restore, in-process physicals restore, apollo restart
            // fallback — is GLOBAL state that the still-active client
            // is relying on. Doing it here would kick them off / black-
            // screen them. The LAST session ending will run this code;
            // do nothing here.
            //
            // Counter is incremented at session::start and decremented
            // at the END of session::join (after videoThread.join()
            // returns). This destructor runs from inside videoThread's
            // shutdown — i.e. before our decrement — so we still count
            // ourselves: `> 1` means "another session is also alive".
            //
            // CRITICAL: read the lock-free atomic, NOT
            // rtsp_stream::session_count(). The latter calls
            // server.clear(false) → acquires _session_slots.lock(),
            // and that lock is HELD right now by clear(true) further
            // up the stack (which is what called session::join in the
            // first place). Re-entering it would deadlock for 10s
            // until apollo's hang-detect SIGABRTs the process. Verified
            // live with diagnostic logs: pull_free_image_cb shutdown
            // → ~OutputRestoreGuard fires → 10s gap → Fatal hang detect.
            const auto active = stream::session::active_session_count();
            if (active > 1) {
              BOOST_LOG(info) << "[evdi_grab] Another streaming session is "
                              << "still active (" << (active - 1)
                              << " remaining) — skipping global cleanup "
                              << "so they stay streaming; cleanup will run "
                              << "when the last client disconnects";
              return;
            }

            // Snapshot the EVDI's current scale and save it on the owning
            // client's record before the rest of cleanup runs. This is the
            // teardown half of the per-client scale feature: whatever
            // scale the user ended the session at (whether they manually
            // changed it via COSMIC Settings or accepted the default)
            // becomes that client's saved preference for next time.
            //
            // Runs only on the last-session-ending branch (we already
            // returned above for multi-client overlap), so we attribute
            // the snapshot exclusively to the last client to disconnect.
            if (!client_uuid.empty() && !evdi_output_name.empty() &&
                width > 0 && height > 0) {
              auto cur = read_evdi_scale(evdi_output_name);
              if (cur && *cur > 0.0) {
                if (nvhttp::update_client_evdi_scale(client_uuid, width, height, *cur)) {
                  BOOST_LOG(info) << "[evdi_grab] Saved EVDI scale " << *cur
                                  << " for client " << client_uuid
                                  << " @ " << width << "x" << height;
                } else {
                  BOOST_LOG(warning) << "[evdi_grab] Could not save EVDI scale "
                                        "for client " << client_uuid
                                      << " (client not found in nvhttp state)";
                }
              }
            }

            // Restore cosmic-comp autotile first — it's a fast file
            // write that cosmic-comp picks up via inotify almost
            // instantly. Always do this when we disabled it, even if
            // the physicals-armed flag is false (e.g. empty-physicals
            // branch).
            if (tiling_was_disabled) {
              if (cosmic_tiling_restore()) {
                BOOST_LOG(info) << "[evdi_grab] Restored cosmic-comp autotile";
              } else {
                BOOST_LOG(warning) << "[evdi_grab] Failed to restore cosmic-comp "
                                      "autotile — state file kept for startup "
                                      "recovery";
              }
            }
            if (!armed) return;
            // Ask an in-flight split-disable train to wind down before we
            // start applying anything of our own. The restore thread below
            // waits for it to actually finish; without that handshake the
            // train's disables and the restore's re-enables land on
            // cosmic-comp's wlr-output-management responder concurrently,
            // which is the contended-applier wedge this path exists to
            // avoid. Observed live: a train still polling for HDMI-A-2 at
            // guard-destruction time overlapped the restore poll and left
            // the compositor unresponsive to both list and apply.
            split->abort_requested.store(true, std::memory_order_release);
            // In-process restore with restart fallback.
            //
            // The deadlock that froze prior in-process restore attempts
            // had a specific shape: while apollo's libevdi is consuming
            // EVDI frames AND cosmic-comp's render scheduler is flipping
            // frames to the EVDI plane, a cosmic-randr kdl apply hits the
            // same backend.lock() that the render scheduler is waiting
            // on, and the chain wedges the whole compositor. Restarting
            // apollo broke the cycle because the process death tears
            // down libevdi, which makes cosmic-comp drop the EVDI output
            // and stop trying to flip to it.
            //
            // We can simulate that "EVDI is out of the render path" state
            // without exec'ing a new process: apollo's normal session
            // teardown calls VDISPLAY::removeVirtualDisplay →
            // evdi.disconnect, which signals a monitor hot-unplug.
            // Cosmic-comp processes it asynchronously and the EVDI
            // either disappears from cosmic-randr's listing or appears
            // with enabled=#false. Once we observe that state, the kdl
            // apply has no EVDI plane to fight with and lands cleanly.
            //
            // If after 3s the EVDI is still in cosmic-comp's listing as
            // enabled (e.g. the unplug didn't propagate, or the user's
            // session teardown sequence stalled), we fall back to the
            // proven systemctl-restart path so the user isn't stuck.
            // Either way state files persisted at disable time drive the
            // restore — same data feeds both paths.
            // A new session is detected by this counter, not by
            // active_session_count(): the ending session can still be
            // counted when the thread makes its first check, and that
            // looked like a new session and cancelled the restore.
            std::thread([split = this->split,
                         started_at_teardown = stream::session::started_session_count()]() {
              auto new_session_started = [started_at_teardown]() {
                return stream::session::started_session_count() != started_at_teardown;
              };
              // Serialize against the split-disable train. abort_requested
              // (set just above) makes it wind down at its next check point,
              // so this is normally a no-op or a short wait. The bound is
              // generous because one in-progress cosmic_randr_disable (8s)
              // plus poll_output_disabled (10s) can still be running when we
              // get here, and the rollback re-enables that follow take up to
              // 8s each.
              {
                auto split_deadline = std::chrono::steady_clock::now() +
                                      std::chrono::seconds(45);
                bool waited = false;
                while (split->in_flight.load(std::memory_order_acquire)) {
                  if (std::chrono::steady_clock::now() >= split_deadline) {
                    BOOST_LOG(warning) << "[evdi_grab] split-disable thread "
                                          "still in flight after 45s — "
                                          "proceeding with restore anyway";
                    break;
                  }
                  // Same hand-off rule as the poll loop below: if a new
                  // client connected while we were waiting, it owns the EVDI
                  // now and the restore belongs to its destructor.
                  if (new_session_started()) {
                    BOOST_LOG(info) << "[evdi_grab] New session started while "
                                       "waiting for the split-disable thread "
                                       "— aborting in-process restore";
                    return;
                  }
                  waited = true;
                  std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                if (waited) {
                  BOOST_LOG(info) << "[evdi_grab] split-disable thread wound "
                                     "down — proceeding with restore";
                }
              }
              if (split->inline_rollback_done.load(std::memory_order_acquire)) {
                BOOST_LOG(info) << "[evdi_grab] split-disable thread already "
                                   "rolled back its disables — skipping "
                                   "in-process restore to avoid duplicate "
                                   "apply churn against a degraded compositor";
                return;
              }

              // Do NOT call VDISPLAY::disconnectAllEvdiMonitors() here.
              // Apollo's session-cleanup path will call removeVirtualDisplay
              // shortly after this destructor fires, and that path already
              // does evdi.disconnect + evdi.close on the shared handle when
              // refcount hits 0. Calling disconnect ourselves here races
              // with that — two threads operating on the same evdi_handle,
              // and evdi.close in the cleanup path blocks waiting for the
              // duplicate disconnect to settle in cosmic-comp. That race
              // is what hits apollo's 10-second session::join hang-detect
              // → SIGABRT → forced restart.

              // Poll cosmic-randr for the EVDI being out of the render
              // path. With the explicit disconnect above this should
              // settle in well under a second on a healthy compositor,
              // but we give it up to 8 seconds since cosmic-comp
              // occasionally takes a few render cycles to acknowledge.
              auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(8);
              bool evdi_clear = false;
              bool aborted_for_new_session = false;
              while (std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));

                // Abort if a new client connected after we spawned this
                // thread. A new session is live and owns the EVDI now.
                // Continuing would either:
                //   - keep polling for an EVDI that's intentionally
                //     active for the new session (never sees disabled,
                //     hits the 8s fallback, systemctl restarts apollo,
                //     KICKS THE NEW CLIENT). Verified live: Mac
                //     disconnect → phone connect immediately → 8s
                //     later restore thread fired systemctl restart
                //     mid-stream.
                //   - in the apply path: re-enable physicals while a
                //     stream is in flight, breaking the new client's
                //     streaming experience.
                // Hand off cleanly: state files stay on disk for the
                // NEW session's destructor (or apollo startup recovery
                // if it crashes) to handle.
                if (new_session_started()) {
                  BOOST_LOG(info) << "[evdi_grab] New session started while "
                                  << "restore thread was polling — aborting "
                                  << "in-process restore; new session now "
                                  << "owns the EVDI and the restore will be "
                                  << "the responsibility of its destructor "
                                  << "or apollo's startup recovery";
                  aborted_for_new_session = true;
                  break;
                }

                std::string kdl;
                if (FILE *p = ::popen("timeout 3 cosmic-randr list --kdl 2>/dev/null", "r")) {
                  std::array<char, 4096> chunk;
                  while (auto n = ::fread(chunk.data(), 1, chunk.size(), p)) {
                    kdl.append(chunk.data(), n);
                  }
                  ::pclose(p);
                }
                if (kdl.empty()) continue;
                // EVDI heads are identifiable by EDID model "APOLLO VDISP".
                // "Out of the render path" means either the block is
                // absent from the listing, or its enabled flag is #false
                // (cosmic-comp doesn't render to disabled outputs).
                size_t evdi_pos = kdl.find("APOLLO VDISP");
                if (evdi_pos == std::string::npos) {
                  evdi_clear = true;
                  break;
                }
                size_t header_pos = kdl.rfind("output \"", evdi_pos);
                if (header_pos != std::string::npos) {
                  size_t header_end = kdl.find('{', header_pos);
                  if (header_end != std::string::npos) {
                    std::string_view header {kdl.data() + header_pos,
                                              header_end - header_pos};
                    if (header.find("enabled=#false") != std::string_view::npos) {
                      evdi_clear = true;
                      break;
                    }
                  }
                }
              }

              if (aborted_for_new_session) {
                // Bailed because a new session connected mid-poll. Do
                // NOT apply physicals-restore (would compete with the
                // new stream) and do NOT fall back to systemctl
                // restart (would kick the new client). State files
                // remain on disk; the new session's own destructor or
                // apollo's next startup recovery will pick them up.
                return;
              }

              if (evdi_clear) {
                // EVDI is out of cosmic-comp's render path. Safe to
                // issue the atomic kdl apply for the physicals.
                auto leftover = read_disabled_state();
                auto snapshot = read_known_physicals();
                auto modes = read_disabled_modes();
                std::vector<std::string> restore_targets = leftover;
                for (const auto &name : snapshot) {
                  bool already = false;
                  for (const auto &e : restore_targets) {
                    if (e == name) { already = true; break; }
                  }
                  if (!already) restore_targets.push_back(name);
                }
                if (restore_targets.empty()) {
                  BOOST_LOG(info) << "[evdi_grab] In-process restore: nothing to do";
                  return;
                }
                BOOST_LOG(info) << "[evdi_grab] In-process restore: "
                                << restore_targets.size()
                                << " outputs (leftover=" << leftover.size()
                                << ", snapshot=" << snapshot.size()
                                << ", modes=" << modes.size() << ")";
                if (apply_output_kdl_sync({}, restore_targets, modes)) {
                  clear_disabled_state();
                  clear_disabled_modes();
                  BOOST_LOG(info) << "[evdi_grab] In-process restore complete";
                  return;
                }
                BOOST_LOG(warning) << "[evdi_grab] In-process kdl apply failed";
              } else {
                BOOST_LOG(warning) << "[evdi_grab] EVDI still active in "
                                      "cosmic-comp after 3s — restore would "
                                      "deadlock";
              }

              // Fallback path. State files are still on disk (we only
              // clear them on confirmed success above), so the new
              // apollo's evdi_grab_startup_recovery() will pick up the
              // exact same restore intent without any data loss.
              BOOST_LOG(info) << "[evdi_grab] Falling back to apollo restart "
                                 "for monitor restore";
              std::system("systemctl --user restart --no-block apollo.service");
            }).detach();
          }
        };
        OutputRestoreGuard restore_guard {false};
        restore_guard.client_uuid = client_uuid_;
        restore_guard.evdi_output_name = evdi_output_name_;
        restore_guard.width = requested_width_;
        restore_guard.height = requested_height_;

        // We only disable the physical outputs once we've confirmed this
        // capture loop is an actual streaming session (not a transient
        // encoder-probe display_t). The probe path runs capture for at most
        // a few hundred milliseconds before being destroyed; a real stream
        // runs continuously. A 1.5-second wall-clock gate after capture()
        // entry cleanly discriminates the two.
        //
        // Earlier versions also required N successful frame pushes, but on
        // a mostly-idle desktop captureFrame returns timeout-rather-than-
        // fresh and the counter could take 20+ seconds to reach. With the
        // atomic kdl apply now stable, the time gate alone is sufficient.
        const auto disable_after = std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds(1500);
        // Separate from restore_guard.armed so we can mark the
        // disable-decision as "done" without arming the destructor's
        // restore work. The empty-physicals branch wants the check to
        // not re-fire each frame, but doesn't want the destructor to
        // actually do anything (which would break the resume path).
        bool disable_check_done = false;

        // EVDI liveness gate.
        //
        // The 1.5s timer above answers "is this a real session or an encoder
        // probe". It cannot answer "can cosmic-comp actually render to this
        // EVDI", and getting that second question wrong is catastrophic: we
        // switch off the user's physical outputs, the compositor is left with
        // no renderable output at all, and it wedges with the desk dark and
        // the mouse frozen.
        //
        // That is not hypothetical. Reproduced 2026-08-10: systemd-logind
        // opens the freshly hotplugged EVDI card before cosmic-comp can, so
        // cosmic-comp never becomes DRM master on it ("Unable to become drm
        // master, assuming unprivileged mode"), cannot configure its planes
        // ("NoSupportedPlaneFormat" for AB30/AR30) and cannot submit rendering
        // to it. The head still joins the layout, so every apollo-side signal
        // looks healthy, while every single grab_pixels fails.
        //
        // captureFrame cannot report this. evdi_grab_pixels is void in the
        // libevdi ABI, its failure is only printed to stderr, and captureFrame
        // still returns 0 with the buffer left untouched. So do not trust any
        // status code here - read the pixels. The capture buffer is zero-filled
        // when registered (virtual_display.cpp, state->buffer.assign(.., 0))
        // and nothing but a successful kernel grab ever writes into it, so any
        // non-zero byte is direct proof the compositor painted this head. That
        // holds regardless of libevdi version or its out-param conventions.
        //
        // Failing this check is safe by construction: we simply leave the
        // physicals on and stream in degraded mode, which is an already
        // supported path (same as the pre-flight probe failing).
        bool evdi_live = false;
        bool liveness_gave_up = false;
        auto liveness_deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(10);
        // cosmic-comp keeps a layout per set of connected outputs and
        // re-applies it by itself at hotplug. If the last session with this
        // output set ran at another resolution, the head comes up at THAT
        // mode, every grab fails with EINVAL (buffer size mismatch) and the
        // head never looks live. Checked once, after the settle gate.
        bool mode_mismatch_checked = false;

        // Same remembered layout can also bring the head up with the
        // physicals already off (a previous session disabled them). Then
        // disabled_outputs_ is empty and nothing would turn them back on.
        // Take ownership of the known physicals so the restore guard does.
        auto adopt_disabled_physicals = [&]() {
          if (!disabled_outputs_.empty() || restore_guard.armed) return;
          if (stream::session::active_session_count() > 1) return;
          auto known = read_known_physicals();
          if (known.empty()) return;
          persist_disabled_outputs(known);
          restore_guard.armed = true;
          BOOST_LOG(warning) << "[evdi_grab] " << known.size()
                             << " known physical output(s) were already off "
                                "when this session started (cosmic-comp "
                                "re-applied a remembered layout). Restore "
                                "guard armed: they are re-enabled when the "
                                "session ends.";
        };

        // Periodic EVDI-scale snapshot. The teardown destructor's
        // read_evdi_scale isn't always reliable — Quit Session from
        // inside the stream tears the EVDI off cosmic-comp's layout
        // before the destructor runs, so cosmic-randr no longer reports
        // a scale to capture. Polling during the stream means any scale
        // the user changes in COSMIC Settings is persisted within ~5s,
        // independent of how the session ends.
        //
        // last_known_scale gates writes to actual changes: nvhttp's
        // update_client_evdi_scale skips JSON writes when value matches,
        // but we still avoid the log spam by checking here.
        auto next_scale_save = std::chrono::steady_clock::now() +
                                std::chrono::seconds(5);
        // Shared so the detached scale-poll thread (below) can update it.
        auto last_known_scale = std::make_shared<std::atomic<double>>(0.0);
        // Guards against overlapping cosmic-randr polls: read_evdi_scale
        // popen()s cosmic-randr (up to 3s) and now runs off-thread so it
        // never stalls the capture loop; only one poll is in flight at a time.
        auto scale_poll_in_flight = std::make_shared<std::atomic<bool>>(false);
        // The connect-time atomic mode+scale apply runs in a detached
        // thread (see the 1.5s gate's no-physicals / split-disable
        // branches). That thread can take up to ~8s when cosmic-comp is
        // slow at >4K mode-sets. Until it lands, cosmic-comp's scale is
        // its post-mode-change default of 1.0 — and if this monitor
        // polls during that window it will see 1.0 and persist 1.0,
        // clobbering the user's saved preference before the apply has
        // a chance to set it. Gate the monitor on a flag set by the
        // apply thread so the first poll only happens after the apply
        // has attempted (success or failure — either way, whatever
        // cosmic-comp is at by then is the post-apply state and any
        // further change reflects the user's intent).
        auto scale_apply_done = std::make_shared<std::atomic<bool>>(false);

        auto next_frame = std::chrono::steady_clock::now();
        sleep_overshoot_logger.reset();

        while (true) {
          auto now = std::chrono::steady_clock::now();
          if (next_frame > now) {
            std::this_thread::sleep_for(next_frame - now);
            sleep_overshoot_logger.first_point(next_frame);
            sleep_overshoot_logger.second_point_now_and_log();
          }
          next_frame += delay_;
          if (next_frame < now) {
            next_frame = now + delay_;
          }

          // Periodic snapshot of the EVDI's live scale so the saved
          // value tracks any mid-session changes the user makes in
          // COSMIC Settings, independent of how the session ends.
          // Only runs after the 1.5s gate has applied/seeded so the
          // initial Sunshine encoder-probe display_t's brief lifetime
          // doesn't trigger writes for the wrong reason.
          if (disable_check_done && now >= next_scale_save &&
              scale_apply_done->load(std::memory_order_acquire) &&
              !client_uuid_.empty() && !evdi_output_name_.empty() &&
              !scale_poll_in_flight->exchange(true, std::memory_order_acq_rel)) {
            next_scale_save = now + std::chrono::seconds(5);
            // read_evdi_scale popen()s cosmic-randr (up to 3s). Running it
            // inline stalled the capture loop every 5s, dropping a frame.
            // Do it on a detached thread that copies everything by value; the
            // in-flight flag (cleared at the end) keeps it to one poll at a
            // time. read_evdi_scale + update_client_evdi_scale are both
            // file/namespace-scope and already called from detached threads.
            std::thread([uuid = client_uuid_, evdi = evdi_output_name_,
                         w = requested_width_, h = requested_height_,
                         last = last_known_scale,
                         inflight = scale_poll_in_flight]() {
              auto cur = read_evdi_scale(evdi);
              if (cur && *cur > 0.0 &&
                  *cur != last->load(std::memory_order_acquire)) {
                if (nvhttp::update_client_evdi_scale(uuid, w, h, *cur)) {
                  BOOST_LOG(info) << "[evdi_grab] EVDI scale changed to " << *cur
                                  << " — saved for client " << uuid
                                  << " @ " << w << "x" << h;
                  last->store(*cur, std::memory_order_release);
                }
              }
              inflight->store(false, std::memory_order_release);
            }).detach();
          }

          if (!disable_check_done && !evdi_live && !mode_mismatch_checked &&
              now >= disable_after) {
            mode_mismatch_checked = true;
            CompositorLayout cur {};
            if (stream::session::active_session_count() <= 1 &&
                find_compositor_layout(cur) && !cur.evdi_output_name.empty() &&
                cur.evdi_current_width > 0 &&
                (cur.evdi_current_width != requested_width_ ||
                 cur.evdi_current_height != requested_height_)) {
              BOOST_LOG(warning) << "[evdi_grab] EVDI head is at "
                                 << cur.evdi_current_width << "x"
                                 << cur.evdi_current_height
                                 << " but the client asked for "
                                 << requested_width_ << "x" << requested_height_
                                 << " (remembered cosmic-comp layout). "
                                    "Applying the requested mode.";
              // Give the mode-set time to land before the liveness verdict.
              liveness_deadline = now + std::chrono::seconds(25);
              std::thread([evdi = cur.evdi_output_name, uuid = client_uuid_,
                           w = requested_width_, h = requested_height_]() {
                double saved = uuid.empty() ? 0.0 : nvhttp::get_client_evdi_scale(uuid, w, h);
                if (!apply_evdi_mode(evdi, w, h, saved > 0.0 ? saved : 1.0)) {
                  BOOST_LOG(warning) << "[evdi_grab] Could not apply EVDI mode "
                                     << w << "x" << h << " to " << evdi;
                }
              }).detach();
            }
          }

          // Liveness half of the gate. The time gate has expired but the EVDI
          // has not proven it receives frames yet, so hold off on touching the
          // physicals. Give it a bounded grace period, then give up for the
          // rest of the session rather than re-deciding every frame.
          if (!disable_check_done && !liveness_gave_up && !evdi_live &&
              now >= disable_after && now >= liveness_deadline) {
            liveness_gave_up = true;
            disable_check_done = true;
            adopt_disabled_physicals();
            BOOST_LOG(warning)
                << "[evdi_grab] EVDI produced no painted frame within 10s — "
                   "leaving the physical outputs ON and streaming in degraded "
                   "mode. Disabling them now would leave cosmic-comp with no "
                   "renderable output and wedge it (frozen desktop, dark "
                   "monitors). Most likely cosmic-comp could not become DRM "
                   "master on the EVDI card: check the journal around EVDI "
                   "attach for 'Unable to become drm master' and "
                   "'Failed to submit rendering'.";
          }

          // Streaming-detection gate: elapsed time AND a proven-live EVDI.
          if (!disable_check_done && now >= disable_after && evdi_live) {
            disable_check_done = true;

            // Per-client EVDI scale-apply moved to *after* the physical
            // split-disable train (see the detached thread below for the
            // physicals branch; the no-physicals branch handles it inline
            // after the EVDI force-enable). Doing scale-apply before
            // split-disable wedges cosmic-comp's wlr-output-management:
            // two back-to-back kdl applies (scale + first physical disable)
            // pile onto a single-threaded responder and the second one
            // hangs the full 5s timeout. By the end of split-disable the
            // responder has settled and a single scale-apply lands cleanly.

            // Disable cosmic-comp autotile for the duration of this
            // stream regardless of whether we end up disabling
            // physicals. Auto-tiling breaks fullscreen-borderless
            // games launched via gamescope on the EVDI head — the
            // game window comes up tiled, the gamescope viewport is
            // wrong, and the client sees a broken frame. Doing this
            // at the 1.5s gate (not at session init) skips the
            // encoder-probe display_t instances that only exist for
            // a few hundred ms.
            // Skip the disable when the client is streaming a desktop-
            // style app (the default Moonlight "Desktop" tile, or
            // apps.json entries named "Desktop" / "Low Res Desktop").
            // Those sessions are just remoting into the normal Wayland
            // desktop where auto-tile is helpful; only games and other
            // app streams (e.g. "Steam Big Picture") benefit from
            // disabling auto-tile to get a clean fullscreen surface.
            //
            // "Remote Input" is apollo's internal app name when no
            // apps.json entry matched (set in proc_t::launch_input_only
            // — process.cpp:179). The two literal "Desktop" names come
            // straight from src_assets/linux/assets/apps.json.
            const std::string app = proc::proc.get_last_run_app_name();
            const bool is_desktop_session =
                app == "Remote Input" || app == "Desktop" ||
                app == "Low Res Desktop";
            if (is_desktop_session) {
              BOOST_LOG(info) << "[evdi_grab] Keeping cosmic-comp autotile "
                                 "enabled for desktop-style session (app: "
                              << app << ")";
            } else if (auto tiling = cosmic_tiling_disable(); tiling == tiling_disable_e::disabled) {
              BOOST_LOG(info) << "[evdi_grab] Disabled cosmic-comp autotile "
                                 "for stream session (app: "
                              << app << ")";
              restore_guard.tiling_was_disabled = true;
            } else if (tiling == tiling_disable_e::unchanged) {
              BOOST_LOG(info) << "[evdi_grab] cosmic-comp autotile is already off; "
                                 "tiling settings left unchanged";
            } else {
              BOOST_LOG(warning) << "[evdi_grab] Failed to disable cosmic-comp "
                                    "autotile (config path missing?) — "
                                    "fullscreen-borderless games may tile";
            }

            if (disabled_outputs_.empty()) {
              // No physicals tracked this session — either find_compositor_
              // layout saw only the EVDI (race with cosmic-comp's hotplug
              // settling) or the user genuinely has no physicals. Either
              // way, do NOTHING on disconnect. If we armed the restore,
              // the destructor's force-disconnect of the EVDI would break
              // the resume path (cosmic-comp drops the EVDI output, and
              // the next "resume" RTSP session reuses the same launch_
              // session — no new evdi.connect is issued — so the client
              // gets a black screen).
              //
              // Safety net for the "previous session actually disabled
              // physicals and crashed before restoring" scenario lives in
              // evdi_grab_startup_recovery(), which fires at apollo
              // startup with the disabled-outputs state file + known-
              // physicals snapshot. No need to also try to be heroic
              // here.
              adopt_disabled_physicals();
              if (!restore_guard.armed) {
                BOOST_LOG(info) << "[evdi_grab] No physical outputs to disable "
                                << "this session — skipping disable AND restore "
                                << "(EVDI stays connected so resume works)";
              }
              static thread_local bool logged_empty {false};
              logged_empty = true;

              // BUT: still force the EVDI to enabled=#true via a kdl
              // apply. After many connect/disconnect cycles, cosmic-comp's
              // wlr-output-management keeps a per-make/model state
              // (Arlotto Comnet Inc / "APOLLO VDISP") and persists the
              // last enabled flag across hotplugs. If a previous
              // session ever flipped the EVDI to disabled (e.g. the
              // destructor's restore path did so when bringing physicals
              // back), the new hotplug at a different connector slot
              // STILL comes up disabled. No frames render, encoder
              // probe hangs for 180s with Initial Ping Timeout, client
              // shows a black screen / stuck "Starting…" UI.
              //
              // This apply only touches the EVDI's enabled flag — all
              // other outputs are passed through verbatim — so it can't
              // disable physicals as a side-effect. Async because we
              // don't need to block the capture loop on it.
              if (!evdi_output_name_.empty()) {
                BOOST_LOG(info) << "[evdi_grab] Force-enabling EVDI '"
                                << evdi_output_name_ << "' to override "
                                << "any stale cosmic-comp disabled state "
                                << "(no physicals being touched)";
                apply_output_kdl_async({}, {evdi_output_name_});

                // Apply remembered scale AFTER the force-enable kdl
                // settles. No-physicals branch only has one prior kdl
                // apply pending (the enable above), so a brief delay
                // covers it. Detached so the capture loop keeps going.
                if (!client_uuid_.empty() &&
                    stream::session::active_session_count() <= 1) {
                  std::thread([uuid = client_uuid_,
                               w = requested_width_,
                               h = requested_height_,
                               evdi = evdi_output_name_,
                               apply_done = scale_apply_done]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(800));
                    // Apply mode AND scale atomically — see apply_evdi_mode
                    // docs. cosmic-comp resets scale to 1.0 as part of any
                    // mode change, so a separate apply_evdi_scale after
                    // apply_evdi_mode races the reset and the saved scale
                    // gets silently clobbered.
                    double saved = nvhttp::get_client_evdi_scale(uuid, w, h);
                    double target = (saved > 0.0) ? saved : 1.0;
                    if (apply_evdi_mode(evdi, w, h, target)) {
                      BOOST_LOG(info) << "[evdi_grab] Applied EVDI mode "
                                      << w << "x" << h
                                      << " + scale " << target
                                      << " to " << evdi
                                      << " for client " << uuid
                                      << (saved > 0.0 ? " (saved)" : " (default)");
                      std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    } else {
                      BOOST_LOG(warning) << "[evdi_grab] Failed to apply EVDI "
                                            "mode+scale " << w << "x" << h
                                         << " @ " << target << " for client "
                                         << uuid;
                    }
                    // Release the monitor so it can start polling — see
                    // the scale_apply_done declaration. Set after apply
                    // returns regardless of success; whatever cosmic-comp
                    // is at by now is what subsequent user changes will
                    // diff against.
                    apply_done->store(true, std::memory_order_release);
                  }).detach();
                } else {
                  // No apply thread will run (no client uuid or multi-
                  // client overlap). Release the monitor immediately so
                  // it isn't blocked forever. Multi-client sessions
                  // don't apply scale anyway — see existing semantics.
                  scale_apply_done->store(true, std::memory_order_release);
                }
              }

              // Intentionally NOT setting armed=true here (only
              // adopt_disabled_physicals() above does, when physicals exist
              // but are off). The destructor is a
              // no-op when armed=false, so the EVDI stays attached and
              // resume can continue using the same virtual display.
            } else {
              // Pre-flight health check. The recurring wedges have all
              // had the same fingerprint in journalctl: an apply that
              // sat for >5s and returned WEXITSTATUS=124 (timeout),
              // followed by `cosmic-randr list` itself hanging until
              // the user logs out. Verified live: 3-output atomic apply
              // (disable DP-3 + HDMI-A-2 + enable EVDI) timed out
              // mid-Steam-BP-launch, Steam's GLX/Vulkan main loop
              // stalled, full log-out-log-in needed to recover.
              //
              // If cosmic-comp can't even respond to `cosmic-randr list`
              // within 1.5s, its wlr-output-management responder is
              // already lock-contended. Adding our apply on top is what
              // pushes it from "contended" to "wedged". Skip the apply
              // entirely in that state — let the user stream in
              // degraded mode (physicals still on) instead of breaking
              // their desktop.
              // Two-stage probe: `list` AND `apply`. Cosmic-comp can wedge
              // such that `list` answers quickly but `apply` deadlocks
              // (list and apply go through different dispatchers; the
              // 5K-mode-set wedge bites apply specifically). If either
              // is unresponsive, skip the split-disable train so we don't
              // commit a partial reconfiguration that the compositor can't
              // unwind.
              bool list_ok = cosmic_comp_responsive();
              bool apply_ok = list_ok && cosmic_comp_apply_responsive();
              if (!list_ok || !apply_ok) {
                BOOST_LOG(warning) << "[evdi_grab] cosmic-comp wlr-output-"
                                      "management unresponsive ("
                                   << (list_ok ? "list ok, apply hung"
                                               : "list hung")
                                   << ") — skipping physicals disable for "
                                      "this session. Stream continues with "
                                      "physicals on. Restore guard NOT armed "
                                      "(nothing to restore). Cycle pressure "
                                      "has built up; consider apollo restart "
                                      "between sessions.";
                // Still ensure EVDI is enabled so streaming works
                // (init()'s pre-check should have done this; this is
                // belt-and-suspenders).
                if (!evdi_output_name_.empty()) {
                  apply_output_kdl_async({}, {evdi_output_name_});
                }
              } else {
                // Capture the current mode of each output BEFORE we
                // disable them, so the restore path can put them back at
                // the exact mode the user was running.
                auto modes = capture_current_modes(disabled_outputs_);
                persist_disabled_outputs(disabled_outputs_);
                persist_disabled_modes(modes);

                BOOST_LOG(info) << "[evdi_grab] Disabling "
                                << disabled_outputs_.size()
                                << " physicals (preserved " << modes.size()
                                << " modes) via SPLIT minimal cosmic-randr "
                                << "disable calls (one output per call, "
                                << "minimal-request shape matching what "
                                << "cosmic-settings GUI does on toggle; "
                                << "poll wlr-output for enabled=#false, "
                                << "then 1500ms settle before next)";

                // Spawn a detached thread to do the split applies so the
                // capture loop continues pushing frames during the
                // 2-3 second sequence.
                //
                // Why split? A single atomic apply that flips 2 physicals
                // off (and historically also EVDI on) wedges cosmic-comp
                // under cycle pressure — the backend.lock window is too
                // wide for cosmic-comp to clean up its render scheduler
                // state for both outputs at once. Single-output applies
                // give cosmic-comp time to fully process each transition
                // before the next one lands. The 500ms gap + health
                // check between applies catches the wedge early if it
                // happens — we abort the remaining disables instead of
                // pushing more applies into a stuck responder.
                //
                // restore_guard is armed BEFORE the apply runs so the
                // destructor's restore path still fires on disconnect
                // even if the disables abort partway. Re-enabling an
                // output that was never actually disabled is harmless
                // (idempotent: enabled=#true on an enabled output).
                restore_guard.armed = true;
                // Mark in-flight BEFORE the spawn so the destructor can never
                // observe "no train running" for a train that is about to
                // start. Cleared by the RAII guard at the top of the thread.
                restore_guard.split->in_flight.store(true,
                                                     std::memory_order_release);
                std::thread([split = restore_guard.split,
                             targets = disabled_outputs_,
                             evdi = evdi_output_name_,
                             uuid = client_uuid_,
                             w = requested_width_,
                             h = requested_height_,
                             first_session = (stream::session::active_session_count() <= 1),
                             apply_done = scale_apply_done
                            ]() mutable {
                  // Clear in_flight on every exit path — including the early
                  // returns out of the rollback branches below — so the
                  // destructor's restore thread never waits out its full
                  // bound for a train that has already stopped.
                  struct InFlightGuard {
                    std::shared_ptr<SplitDisableState> s;
                    ~InFlightGuard() {
                      s->in_flight.store(false, std::memory_order_release);
                    }
                  } in_flight_guard {split};
                  // EVDI enable as safety net — should already be
                  // enabled from init()'s pre-check, but the call is
                  // a no-op on an already-enabled output. Use the
                  // minimal cosmic-randr enable instead of full-world
                  // kdl, matching the rest of the split-disable train.
                  if (!evdi.empty()) {
                    cosmic_randr_enable(evdi);
                    std::this_thread::sleep_for(std::chrono::milliseconds(300));
                  }

                  // Rollback helper: re-enable everything we disabled so
                  // far. Called when a disable or health-check fails mid-
                  // way through the split-disable train. Each re-enable
                  // is a minimal cosmic-randr enable (matching what we
                  // used for the disables) so cosmic-comp processes
                  // exactly one head transition per call. Failures are
                  // logged but rollback continues — best effort.
                  std::vector<std::string> already_disabled;
                  auto rollback_partial = [&already_disabled, &split]
                                            (const std::string &reason) {
                    if (already_disabled.empty()) {
                      BOOST_LOG(warning) << "[evdi_grab] " << reason
                                         << " — no rollback needed (nothing "
                                            "disabled yet)";
                      split->inline_rollback_done.store(
                          true, std::memory_order_release);
                      return;
                    }
                    BOOST_LOG(warning) << "[evdi_grab] " << reason
                                       << " — rolling back "
                                       << already_disabled.size()
                                       << " previous disables to keep the "
                                          "user's physicals on";
                    for (const auto &n : already_disabled) {
                      if (!cosmic_randr_enable(n)) {
                        BOOST_LOG(warning) << "[evdi_grab] rollback re-enable "
                                              "of " << n << " also failed — "
                                              "compositor likely fully wedged, "
                                              "continuing rollback attempts";
                      } else {
                        BOOST_LOG(info) << "[evdi_grab] rollback re-enabled "
                                        << n;
                      }
                    }
                    // Tell the destructor we handled physicals restore inline
                    // — skipping its in-process restore avoids pushing more
                    // apply churn into a still-degraded compositor.
                    split->inline_rollback_done.store(
                        true, std::memory_order_release);
                  };

                  for (const auto &name : targets) {
                    // The session can end mid-train (capture() returns and
                    // ~OutputRestoreGuard fires while we are still polling a
                    // disable). Continuing would disable physicals nobody is
                    // streaming to, and would race the restore thread's
                    // applies. Roll back what we have and stop; the restore
                    // thread is waiting on in_flight and will see
                    // inline_rollback_done set.
                    if (split->abort_requested.load(std::memory_order_acquire)) {
                      rollback_partial("Session ended while the split-disable "
                                       "train was still running");
                      return;
                    }
                    BOOST_LOG(info) << "[evdi_grab] Split disable: " << name;
                    auto t0 = std::chrono::steady_clock::now();
                    // Minimal cosmic-randr disable: emits exactly
                    // disable_head(target) + apply, leaving every
                    // other head's state untouched. This is what
                    // cosmic-settings GUI does on a display toggle.
                    // The prior path (apply_output_kdl_sync) sent the
                    // full-world config which caused cosmic-comp to
                    // hold per-device compositor write locks longer
                    // and re-evaluate every head, widening the window
                    // for the surface-thread / Drop deadlock.
                    if (!cosmic_randr_disable(name)) {
                      rollback_partial("Split disable of " + name +
                                       " failed (cosmic-randr exit != 0 "
                                       "or timed out)");
                      return;
                    }
                    already_disabled.push_back(name);
                    // Poll cosmic-randr for the disable to reflect in
                    // wlr-output-management state, up to 10s. This replaces
                    // the prior fixed sleep + responsiveness probe: the
                    // fixed delay was insufficient at 5K (the apply returns
                    // before cosmic-comp's render scheduler has released the
                    // Surface; a second apply during that window deadlocks
                    // on shared backend state). The poll also subsumes the
                    // health check — if list hangs or errors, the
                    // compositor is wedged and we roll back.
                    if (!poll_output_disabled(name, 10000)) {
                      rollback_partial("Output " + name + " did not report "
                                       "enabled=#false within 10s — "
                                       "cosmic-comp wedged or apply lost");
                      return;
                    }
                    auto confirm_ms = std::chrono::duration_cast<
                        std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
                    BOOST_LOG(info) << "[evdi_grab] " << name
                                    << " confirmed disabled after "
                                    << confirm_ms << "ms";
                    // Settle window after the apply is confirmed. The
                    // wlr-output-management 'done' event fires when apply
                    // returns, but the render backend thread for the
                    // dropped Surface can still be cleaning up DRM
                    // resources (see cosmic-comp's surface/mod.rs Drop:
                    // it sends ThreadCommand::End but does NOT join the
                    // thread because joining inside apply_config_for_outputs
                    // deadlocks). A second apply landing during that
                    // thread's wind-down is what we're trying to avoid.
                    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                  }
                  BOOST_LOG(info) << "[evdi_grab] Split disable sequence "
                                     "completed cleanly";

                  // Session ended while the last disable was settling. The
                  // train finished, so rollback_partial re-enabling every
                  // output we turned off IS the restore for this session, and
                  // it sets inline_rollback_done so the destructor's restore
                  // thread stands down instead of issuing a second, competing
                  // apply. Skip the scale apply below: there is no client left
                  // to apply it for.
                  if (split->abort_requested.load(std::memory_order_acquire)) {
                    rollback_partial("Session ended just as the split-disable "
                                     "train completed");
                    return;
                  }

                  // Apply remembered EVDI scale now that wlr-output-management
                  // has finished servicing the disable train. Doing this here
                  // (instead of before the disables) is the wedge fix:
                  // back-to-back kdl applies to a contended responder hang for
                  // 5s and wedge cosmic-comp. By the time we reach this point
                  // the responder has just settled from the last 500ms gap +
                  // health check, so a fresh scale-apply lands cleanly.
                  if (first_session && !uuid.empty() && !evdi.empty()) {
                    // Apply mode AND scale atomically — see apply_evdi_mode
                    // docs. cosmic-comp resets scale to 1.0 as part of any
                    // mode change, so a separate apply_evdi_scale after
                    // apply_evdi_mode races the reset and the saved scale
                    // gets silently clobbered.
                    double saved = nvhttp::get_client_evdi_scale(uuid, w, h);
                    double target = (saved > 0.0) ? saved : 1.0;
                    if (apply_evdi_mode(evdi, w, h, target)) {
                      BOOST_LOG(info) << "[evdi_grab] Applied EVDI mode "
                                      << w << "x" << h
                                      << " + scale " << target
                                      << " to " << evdi
                                      << " for client " << uuid
                                      << (saved > 0.0 ? " (saved)" : " (default)");
                      std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    } else {
                      BOOST_LOG(warning) << "[evdi_grab] Failed to apply EVDI "
                                            "mode+scale " << w << "x" << h
                                         << " @ " << target << " for client "
                                         << uuid;
                    }
                  }
                  // Release the live-scale monitor — see scale_apply_done
                  // declaration. Always set, even on non-first-session
                  // overlap, so the monitor doesn't block forever.
                  apply_done->store(true, std::memory_order_release);
                }).detach();
              }
            }
          }

#ifdef APOLLO_EVDI_GPU_CAPTURE
          if (gpu_capture_) {
            if (auto result = capture_gpu_frame(push_captured_image_cb, pull_free_image_cb, evdi_live)) {
              return *result;
            }
            continue;
          }
#endif

          VDISPLAY::CapturedFrame frame {};
          int rc = VDISPLAY::captureFrame(display_name_, &frame, 1000);

          if (rc < 0) {
            BOOST_LOG(warning) << "[evdi_grab] captureFrame returned error, "
                                  "requesting reinit";
            return capture_e::reinit;
          }

          std::shared_ptr<img_t> img_out;
          if (!pull_free_image_cb(img_out)) {
            BOOST_LOG(info) << "[evdi_grab][debug] pull_free_image_cb returned false (shutdown) — exiting loop";
            return capture_e::ok;  // shutdown
          }
          auto *img = static_cast<evdi_img_t *>(img_out.get());

          if (rc == 1) {
            // Timeout. Apollo expects a heartbeat push so the encoder keeps
            // ticking even if no new frame arrived (avoids stream stalls
            // when the desktop is idle).
            if (!push_captured_image_cb(std::move(img_out), false)) {
              BOOST_LOG(info) << "[evdi_grab][debug] push_captured_image_cb(heartbeat) returned false — exiting loop";
              return capture_e::ok;
            }
            continue;
          }

          // rc == 0 — frame is fresh.

          // EVDI liveness probe — see the evdi_live declaration for why a
          // status code cannot be trusted here and the pixels can. Sample
          // rather than scan: 256 evenly spaced probes across the frame catch
          // any real desktop content (wallpaper, panel, cursor) at a fixed
          // trivial cost, and the probe stops running entirely once liveness
          // is established, so the steady-state capture path is unaffected.
          if (!evdi_live && frame.data) {
            const size_t span = static_cast<size_t>(frame.stride) * frame.height;
            const size_t step = span > 256 ? span / 256 : 1;
            uint8_t acc = 0;
            for (size_t i = 0; i < span; i += step) {
              acc |= frame.data[i];
            }
            if (acc != 0) {
              evdi_live = true;
              BOOST_LOG(info) << "[evdi_grab] EVDI confirmed live — compositor "
                                 "painted this head (dirty_rects="
                              << frame.dirty_rect_count << ")";
            }
          }

          if (img->width != width || img->height != height) {
            // The img_t pool may have allocated for a previous size; resize.
            delete[] img->data;
            img->width = width;
            img->height = height;
            img->row_pitch = stride_;
            img->pixel_pitch = 4;
            img->data = new uint8_t[static_cast<size_t>(stride_) * height];
          }

          // cosmic-comp page-flips XBGR8888 to the EVDI framebuffer (memory
          // order RGBX), but Apollo's avcodec pipeline expects BGRX
          // (AV_PIX_FMT_BGR0). Swap R and B as we copy. The compiler
          // auto-vectorizes this loop with -O3 to roughly memcpy speed.
          {
            const uint8_t *src = frame.data;
            uint8_t *dst = img->data;
            const size_t pixels = static_cast<size_t>(width) * height;
            for (size_t i = 0; i < pixels; ++i) {
              const uint8_t r = src[i * 4 + 0];
              const uint8_t g = src[i * 4 + 1];
              const uint8_t b = src[i * 4 + 2];
              const uint8_t x = src[i * 4 + 3];
              dst[i * 4 + 0] = b;
              dst[i * 4 + 1] = g;
              dst[i * 4 + 2] = r;
              dst[i * 4 + 3] = x;
            }
          }
          // EVDI delivers cursor pixels and position out-of-band; paint them
          // onto the captured frame so the client actually sees a pointer.
          VDISPLAY::blendCursor(display_name_, img->data, width, height, stride_);
          img->frame_timestamp = std::chrono::steady_clock::now();

          if (!push_captured_image_cb(std::move(img_out), true)) {
            BOOST_LOG(info) << "[evdi_grab][debug] push_captured_image_cb(frame) returned false — exiting loop";
            return capture_e::ok;
          }
        }
      }

      std::shared_ptr<img_t> alloc_img() override {
#ifdef APOLLO_EVDI_GPU_CAPTURE
        if (gpu_capture_) {
          auto img = std::make_shared<gpu_img_t>();
          img->width = width;
          img->height = height;
          img->sequence = 0;
          img->serial = std::numeric_limits<decltype(img->serial)>::max();
          img->data = nullptr;
          std::fill_n(img->sd.fds, 4, -1);  // no file descriptors yet
          return img;
        }
#endif
        auto img = std::make_shared<evdi_img_t>();
        img->width = width;
        img->height = height;
        img->pixel_pitch = 4;
        img->row_pitch = stride_;
        img->data = new uint8_t[static_cast<size_t>(stride_) * height];
        return img;
      }

      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e /*pix_fmt*/) override {
#ifdef APOLLO_EVDI_GPU_CAPTURE
        if (gpu_capture_) {
          // Frames arrive as dmabufs; this device imports them on the GPU.
          return cuda::make_avcodec_gl_encode_device(width, height, 0, 0);
        }
#endif
        // EVDI gives us BGRA in system memory. The encoder pipeline will
        // upload to the GPU via avcodec (e.g. via NVENC's GPU->RAM->GPU
        // path) so we just hand back a vanilla CPU encode device.
        return std::make_unique<avcodec_encode_device_t>();
      }

      int dummy_img(img_t *img) override {
        if (!img) {
          return -1;
        }
#ifdef APOLLO_EVDI_GPU_CAPTURE
        if (gpu_capture_) {
          // An image with sequence 0 is a dummy for the GPU encode device.
          return 0;
        }
#endif
        if (img->width != width || img->height != height) {
          delete[] img->data;
          img->width = width;
          img->height = height;
          img->pixel_pitch = 4;
          img->row_pitch = stride_;
          img->data = new uint8_t[static_cast<size_t>(stride_) * height];
        }
        std::memset(img->data, 0, static_cast<size_t>(stride_) * height);
        return 0;
      }

      ~evdi_display_t() override {
        VDISPLAY::unregisterCaptureBuffer(display_name_);
        // Physical-output restore now happens via the RAII scope guard
        // inside capture(), which fires on every capture() exit (including
        // pause). The destructor only fires on full session teardown — by
        // then capture() has already returned and the guard has already
        // run. We do NOT cosmic-randr disable the EVDI here either:
        // combined with the persistent EVDI device that's kept across
        // sessions, it caused a hard freeze on reconnect during testing.
      }

    private:
      std::string display_name_;
      mem_type_e mem_type_;
      mem_type_e hwdevice_type_;  ///< what the encoder wants: decides if the GPU capture path is tried
#ifdef APOLLO_EVDI_GPU_CAPTURE
      std::unique_ptr<wl::ext_capture_t> gpu_capture_;  ///< set when the GPU capture path is active
      std::uint64_t gpu_sequence_ {0};
      std::optional<std::chrono::steady_clock::time_point> gpu_last_frame_;
      std::optional<std::chrono::steady_clock::time_point> gpu_size_mismatch_since_;
#endif
      std::chrono::nanoseconds delay_;
      int stride_ {0};
      int requested_width_ {0};
      int requested_height_ {0};
      std::string evdi_output_name_;          ///< cosmic-comp's name for our EVDI head, for disable on teardown
      std::vector<std::string> disabled_outputs_;  ///< physical outputs we disabled on init, to re-enable on teardown
      std::string client_uuid_;               ///< paired-cert UUID of the client this session belongs to (for per-client preferences)
    };

  }  // namespace

  std::shared_ptr<display_t> evdi_display(mem_type_e hwdevice_type,
                                            const std::string &display_name,
                                            const video::config_t &config) {
    auto disp = std::make_shared<evdi_display_t>(display_name, config, hwdevice_type);
    if (!disp->init()) {
      return nullptr;
    }
    return disp;
  }

  std::vector<std::string> evdi_display_names() {
    // Active virtual displays change over time; return whatever VDISPLAY
    // currently knows about.
    return VDISPLAY::matchDisplay("");
  }

  // Called once at apollo startup from misc.cpp::init(). If a prior session
  // left ~/.cache/apollo/disabled-outputs on disk (because apollo crashed,
  // was killed by its own hang-detect, or the user hard-reset before the
  // restore could fire), re-enable those outputs via a single atomic kdl
  // apply and delete the state file. Runs synchronously — startup isn't on
  // the capture-thread watchdog path, so blocking briefly is fine. Safe to
  // call even if there's no state file: it's a no-op.
  void evdi_grab_startup_recovery() {
    // Restore cosmic-comp autotile FIRST. If a prior session crashed
    // mid-stream, the autotile config is stuck at "false" on disk and
    // every output is currently un-tiled. Do this before any other
    // recovery so the user's desk session has tiling back even if the
    // output-restore path fails for some reason. No-op when there's
    // no state file (clean previous shutdown).
    if (::access(cosmic_tiling_state_file().c_str(), F_OK) == 0 ||
        ::access(cosmic_tiling_behavior_state_file().c_str(), F_OK) == 0) {
      if (cosmic_tiling_restore()) {
        BOOST_LOG(info) << "[evdi_grab] startup recovery: restored cosmic-comp "
                           "autotile + behavior from previous session's backup";
      } else {
        BOOST_LOG(warning) << "[evdi_grab] startup recovery: failed to restore "
                              "cosmic-comp autotile";
      }
    }

    auto leftover = read_disabled_state();
    auto snapshot = read_known_physicals();
    auto modes = read_disabled_modes();
    // Union the disabled-outputs leftover (from a session that crashed
    // before its destructor cleared the file) with the cross-session
    // known-physicals snapshot (refreshed every healthy session init). If
    // the state file was cleared but physicals are still off, the snapshot
    // is the only thing that can rescue the user without a manual
    // cosmic-randr enable.
    std::vector<std::string> restore_targets = leftover;
    for (const auto &name : snapshot) {
      bool already_in = false;
      for (const auto &existing : restore_targets) {
        if (existing == name) {
          already_in = true;
          break;
        }
      }
      if (!already_in) restore_targets.push_back(name);
    }
    if (restore_targets.empty()) {
      return;
    }

    // Probe cosmic-comp's apply path BEFORE issuing the recovery apply.
    // Observed cascade today: the previous session wedged cosmic-comp;
    // state files persisted with a bogus captured mode (e.g. HDMI-A-2 at
    // 800x480 — what cosmic-comp reported during its wedge); next boot
    // apollo's startup recovery applied that bogus mode to a fresh
    // cosmic-comp and re-wedged it; cycle repeats every reboot until
    // state files are manually wiped. apply_output_kdl_sync's return
    // value isn't a reliable signal here — the apply can succeed at
    // the IPC level (cosmic-randr exits 0) while pushing the compositor
    // into a wedged state asynchronously. The probe sends a no-op apply
    // and is the only reliable health check for this path.
    if (!cosmic_comp_apply_responsive()) {
      BOOST_LOG(warning) << "[evdi_grab] startup recovery: cosmic-comp "
                            "apply path unresponsive — skipping recovery "
                            "of " << restore_targets.size() << " outputs "
                            "and clearing stale state files to prevent a "
                            "re-wedge cascade across reboots. If physicals "
                            "are missing after this, re-enable them via "
                            "cosmic-settings (Displays page).";
      clear_disabled_state();
      clear_disabled_modes();
      return;
    }

    BOOST_LOG(info) << "[evdi_grab] startup recovery: re-enabling "
                    << restore_targets.size() << " outputs (leftover="
                    << leftover.size() << ", snapshot=" << snapshot.size()
                    << ", preserved_modes=" << modes.size()
                    << ") via atomic kdl";
    if (apply_output_kdl_sync({}, restore_targets, modes)) {
      clear_disabled_state();
      clear_disabled_modes();
      BOOST_LOG(info) << "[evdi_grab] startup recovery complete";
    } else {
      // Apply failed despite the probe passing. Probably a malformed
      // mode in the state (the probe only validates that cosmic-comp
      // will TAKE an apply, not that the specific apply payload is
      // sane). Clear state regardless — keeping it would re-attempt
      // the same broken payload on every restart, which is exactly
      // the cascade we're trying to prevent. User can manually
      // re-enable any missing physicals via cosmic-settings.
      BOOST_LOG(warning) << "[evdi_grab] startup recovery apply failed "
                            "despite probe passing — clearing state files "
                            "to prevent retry loop; re-enable physicals "
                            "via cosmic-settings if needed";
      clear_disabled_state();
      clear_disabled_modes();
    }
  }

}  // namespace platf

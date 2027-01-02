#include <recomp_diagnostics/owner_mailbox.hpp>
#include <recomp_persistence/atomic_file.h>
// runtime.cpp - shared BIOS+ROM runner for generated game binaries.
//
// This translation unit is itself interpreter-free: it initializes the
// recomp ABI state (g_cpu via runtime_arm.h) and drives execution by
// calling runtime_dispatch(pc). Two distinct gaps are handled very
// differently downstream (per PRINCIPLES.md "Honest self-healing"):
//   * a CODEGEN gap (unlowered IrOp) → runtime_unimplemented_op aborts
//     loudly; that abort is the gate, never papered over.
//   * a DISPATCH gap (undiscovered/excluded function) → runtime_dispatch_miss
//     SELF-HEALS: it bridges the call through the reference interpreter,
//     loudly logs it, and records it for a reviewed TOML proposal. The run
//     is reported as NOT fully static until coverage closes (see the
//     self-heal coverage banner emitted at exit).
//
// Scaffolding kept across the carve from Codex's spike: TOML config
// loader, CLI parser, BIOS+ROM SHA verification, ROM header parse,
// bus + PPU + EEPROM setup, HostWindow, BMP dump, TCP server hook.
// The exec loop itself is a placeholder until Phase C (per-IrOp
// codegen) + Phase B (dispatch wire-up) land — at which point
// step_once() becomes a real `runtime_dispatch` driver.

#include "runtime.h"
#include "player_config.h"
#include "suspend_guard.h"
#include "multiplayer_launch.h"
#include "view_config.h"

#include "asset_picker.h"
#include "bios_hle.h"
#include "gba_bios.h"
#include "gba_bus.h"
#include "gba_ppu.h"
#include "gba_rom_header.h"
#include "host_platform.h"
#include "host_window.h"
#ifdef GBARECOMP_DESKTOP_REVIEW
#include "review_session.h"
#endif
#include "host_capture.h"
#include "color_lut.h"
#include "touch_input.h"
#if defined(GBARECOMP_ENABLE_PIXEL_FILTERS)
#include "pixel_filter.h"
#endif
#include "runtime_arm.h"
#include "mp2k_runtime.h"
#include "execution_coverage.h"
#include "runtime_bus_bridge.h"
#include "mobile_platform.h"
#include "save_config.h"
#include "self_heal.h"
#include "../armv4t/runtime_stats.h"
#include "../armv4t/runtime_native_region.h"
#include "overlay_loader.h"
#include "../gba/mod_audio.h"
#include "codebreaker.h"
#if defined(GBARECOMP_ENABLE_MODS)
#include "mod_runtime.h"
#include "codebreaker_memory.h"
#include <recomp_mod.h>
#endif
#include "../gba/sha1.h"
#include "mod_rom_data.h"
#include "diagnostic_replay.h"
#include "mod_diagnostics.h"
#include "replay_writer.h"
#include "snapshot.h"
#include "file_replace.h"
#include "mod_state.h"
#include "tcp_debug_server.h"
#ifdef GBA_COSIM
#include "cosim.h"           // cosim_init() — first-divergence oracle TCP server
#endif
#include "ws_provenance.h"
#include "ws_sidecar.h"
#if defined(GBARECOMP_RUNTIME_UI)
#include "recomp_runtime_ui.h"
#if __has_include("recomp_camera.h")
#include "recomp_camera.h"
#define GBA_CAMERA_INPUT 1
#endif
#include "touch_controls_ui.h"
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <cstdint>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

// Authoritative IRQ-entry counter, incremented in runtime_irq (runtime_arm.cpp)
// at the actual vectoring site. The TCP `counters` command surfaces it via
// ctx.irq_entries (the run-loop local never increments — IRQs are taken in
// runtime_tick, not here). See MC-HP-002 IRQ-delivery comparison.
extern "C" unsigned long long g_runtime_irq_entries;

// Present-in-place hook setter (defined in runtime_bus_bridge.cpp). Registering
// a hook makes the per-VBlank frame-present yield present + resume in place
// instead of unwinding the guest stack — see the windowed runner below.
void runtime_set_frame_present_hook(std::function<bool()>);
void runtime_set_frame_early_present_hook(std::function<void()>);
void runtime_request_present_unwind();
void runtime_mark_present_stack_base();
void runtime_set_host_service_hook(std::function<void()>);
void runtime_set_frame_start_hook(std::function<void()>);
void runtime_set_vblank_input_hook(std::function<void()>);

#ifndef GBARECOMP_DEFAULT_GAME_CONFIG
#define GBARECOMP_DEFAULT_GAME_CONFIG "game.toml"
#endif

#ifndef GBARECOMP_WINDOW_TITLE
#define GBARECOMP_WINDOW_TITLE "gbarecomp"
#endif

#ifndef GBARECOMP_DEFAULT_DEBUG_PORT
#define GBARECOMP_DEFAULT_DEBUG_PORT 0
#endif

// Defined in runtime_arm.cpp: 0 while the firmware boot intro runs.
extern "C" uint32_t g_bios_cart_started;

namespace {
// Host light level for the solar sensor, read once per ADC conversion.
// 0 = darkest, 255 = full sun; gba_solar.h owns the inversion to the
// comparator threshold so the polarity lives in exactly one place.
//
// Two sources, in precedence order:
//   1. the optional solar hotkeys, while a manual override is set;
//   2. RunOptions::solar_provider, the game's own light source.
// With neither, the sensor reads dark — the behaviour before this seam.
constexpr int kSolarNoOverride = -1;
constexpr unsigned kSolarSteps[9] = {
    0, 8, 16, 24, 31, 63, 95, 127, 159,
};
std::atomic<int> g_solar_override_step{kSolarNoOverride};
std::uint8_t (*g_solar_game_provider)() = nullptr;

uint8_t solar_host_brightness() {
    const int step = g_solar_override_step.load(std::memory_order_relaxed);
    if (step != kSolarNoOverride)
        return static_cast<uint8_t>(kSolarSteps[step]);
    if (g_solar_game_provider) return g_solar_game_provider();
    return 0;
}
}  // namespace

namespace gbarecomp {
namespace {

// Standard carts expose at most 32 MiB. GBA Video movie cartridges use a
// Matrix Memory mapper to page a 64 MiB physical image into that window.
constexpr std::size_t kMaxRomSize = 64u * 1024u * 1024u;

struct Args {
    std::string config = GBARECOMP_DEFAULT_GAME_CONFIG;
    std::string game_short_name;
    std::string bios;
    bool bios_from_cli = false;
    std::string bios_sha1 = gba::GbaBios::kExpectedSha1;
    // SHA-1 is the gate (40 hex chars, way stronger than a 32-bit
    // CRC). CRC32 is left at 0 = "no check" — the asset picker will
    // still compute + display it, but only SHA-1 mismatch raises the
    // warning dialog.
    std::uint32_t bios_crc32 = 0;
    std::string rom;
    std::string rom_sha1;
    std::uint32_t rom_crc32 = 0;  // 0 = no CRC check (per-game TOML fills)
    std::string save_path;
    // Save-state slot directory (<dir>/state<N>). Empty keeps the historical
    // <rom>.state<N> location. When set, the mobile suspend state/marker
    // live there too instead of next to the ROM.
    std::string state_dir;
    std::optional<gba::SaveType> save_type;
    std::size_t save_size = 0;
    int steps = 16;
    int frames = -1;
    int scale = 3;
    int tcp_port = 0;
    bool steps_set = false;
    bool frames_set = false;
    bool window_set = false;
    bool quiet = false;
    bool window = false;
    bool uncapped = false;  // benchmark pacing only; retain normal render/audio work
    std::string dump_bmp;
    std::string dump_png;    // --dump-png: final framebuffer as PNG (preferred)
    std::string load_state;  // --load-state <path>: headless savestate load
    // --replay-diagnostic <segment.replay>: offline playback of a recorded
    // diagnostic replay; exits nonzero at the first divergence.
    std::string replay_diagnostic;
    std::string dump_state;  // Explicit final canonical snapshot for diagnostics.
    // [video] screen = raw|unlit|frontlit|backlit|classic — present-time
    // color simulation (see color_lut). Empty = raw (passthrough). The
    // GBARECOMP_SCREEN env var overrides this at launch; --screen overrides
    // the TOML (launcher-driven).
    std::string screen;
    // Launcher-driven presentation settings (CLI only; the pre-boot launcher
    // persists them in its own config.ini and passes them per run).
    // Tri-state: 0 off, 1 borderless (SDL_WINDOW_FULLSCREEN_DESKTOP),
    // 2 exclusive (SDL_WINDOW_FULLSCREEN). --fullscreen (bare) = 1;
    // --fullscreen=<0|1|2> selects explicitly.
    int fullscreen = 0;
    int  volume = 100;            // --volume 0..100: pushed-sample gain
    int audio_rate = 65536;       // Preferred host rate; source PCM retains its true rate.
    bool linear_filter = false;   // --linear-filter 1: linear texture scaling
    bool integer_scale = false;
    bool scanlines = false;
    int scanline_strength = 35;
    bool sharp_filter = false;    // --sharp-filter 1: integer prescale + linear finish
    int internal_resolution = 1;
    bool internal_resolution_set = false;
    bool affine_filter = false;   // --affine-filter 1: game-authorized smoothing
    float gyro_sensitivity = 0.25f; // --gyro-sensitivity 0.25..4.00
    // [audio] shadow = true|false — arm the MP2K verified-enhancement shadow
    // mixer (default off). GBARECOMP_AUDIO_SHADOW overrides at launch.
    bool audio_shadow = false;
    // BIOS services: the build selection GBARECOMP_BIOS_IMPLEMENTATION (HLE by
    // default, LLE as the named selection). Not a runtime option; see bios_hle.h.
    bool bios_hle = gba::bios_hle_build_default();
    // Legacy intro inputs. [bios] hle / --bios-hle / GBARECOMP_BIOS_HLE no longer
    // select the BIOS implementation; when skip_intro is unset they keep their
    // historical meaning for the boot intro only: hle=true skips it unless
    // hle_keep_intro is set. -1 = not given.
    int legacy_intro_hle = -1;
    bool bios_hle_keep_intro = false;
    // [bios] skip_intro = true|false — skip the BIOS boot logo/chime
    // INDEPENDENTLY of the SWI backend. bios_hle_boot_skip() only synthesizes
    // the documented post-boot handoff state; it never consults the HLE mode,
    // so a game may skip the intro for launch convenience while keeping pure
    // LLE SWI servicing (the correctness oracle). -1 = unset: derive the
    // historical behavior from `hle` + `hle_keep_intro`, so every existing
    // config keeps its exact boot path. --bios-skip-intro /
    // --no-bios-skip-intro and GBARECOMP_BIOS_SKIP_INTRO override at launch.
    int bios_skip_intro = -1;
    // Canonical logical output width. 240 is the faithful GBA view. The new
    // --view-width / [video].view_width interface names the actual result;
    // legacy `widescreen=N` inputs are converted immediately to 240 + 2*N so
    // there is never a second source of truth downstream.
    int view_width = 240;
    // Opt-in policy where the window drawable aspect selects view_width live.
    // Authorization remains game-owned through RunOptions::resize_driven_view.
    bool resize_view = false;
    bool view_mode_set = false;
    // Desktop mouse -> touch emulation (--touch-emulation or
    // GBARECOMP_TOUCH_EMULATION=1) for developing and validating touch input.
    bool touch_emulation = false;
    // Force density-driven view sizing (--view-density / GBARECOMP_VIEW_DENSITY)
    // and an optional player zoom multiplier (GBARECOMP_VIEW_ZOOM, [Touch] zoom).
    bool view_density = false;
    float view_zoom = 1.0f;
    // Windowed sessions may also serve an OBSERVE-mode debug TCP port
    // (--tcp-observe PORT / GBARECOMP_TCP_OBSERVE): memory/ring reads, touch
    // injection, game extensions and savestates queued to the frame boundary,
    // while the window keeps running normally (device/emulator validation).
    int tcp_observe_port = 0;
    bool start_paused = false;
};

#if defined(GBARECOMP_RUNTIME_UI)
// Engine-owned extra item: which slot the menu's Save/Load act on. The
// standard catalog's save_state/load_state are bare actions with no slot
// vocabulary, and the F1..F9 bindings are exactly the hidden knowledge the
// menu exists to replace.
#define GBARECOMP_UI_KEY_STATE_SLOT "system.state_slot"
#define GBARECOMP_UI_KEY_FPS        "display.fps_readout"
#define GBARECOMP_UI_KEY_ASSIST_ENABLED "assist.enabled"
#define GBARECOMP_UI_KEY_FAST_FORWARD   "assist.fast_forward"
#define GBARECOMP_UI_KEY_FAST_FORWARD_SPEED "assist.fast_forward_speed"
#define GBARECOMP_UI_KEY_REWIND          "assist.rewind"
#define GBARECOMP_UI_KEY_QUIT            "system.quit"
#define GBARECOMP_UI_KEY_AUDIO_ENHANCED  "audio.enhanced"
#define GBARECOMP_UI_KEY_SCANLINES "graphics.scanlines"
#define GBARECOMP_UI_KEY_SCANLINE_STRENGTH "graphics.scanline_strength"

struct RuntimeUiContext {
    HostWindow* window = nullptr;
    gba::GbaAudio* audio = nullptr;
    RecompRuntimeUi* ui = nullptr;
    float* gyro_sensitivity = nullptr;
    int* internal_resolution = nullptr;
    int view_mode = RECOMP_RUNTIME_UI_VIEW_NATIVE;
    bool view_mode_dirty = false;
    // Menu-driven state slots, drained by the main loop alongside the
    // equivalent hotkeys so both paths share one implementation.
    int state_slot = 1;
    int state_slot_count = 9;
    int pending_save_slot = 0;
    int pending_load_slot = 0;
    bool pending_rewind = false;
    bool pending_quit = false;
    std::chrono::steady_clock::time_point quit_confirmation_until{};
    bool assist_tools_exposed = false;
    bool assist_tools_enabled = true;
    bool fast_forward_latched = false;
    int fast_forward_multiplier = 4;
    // Game-supplied handlers for keys the engine does not own.
    const RunOptions* opts = nullptr;
};

int runtime_ui_get(void* opaque, const RecompRuntimeUiItem* item, int* out) {
    auto* c = static_cast<RuntimeUiContext*>(opaque);
    if (!c || !c->window || !item || !out) return 0;
    if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_FULLSCREEN) == 0) *out = c->window->fullscreen();
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_WINDOW_SCALE) == 0) *out = c->window->window_scale();
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_VIEW_MODE) == 0) *out = c->view_mode;
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_RESOLUTION_SCALE) == 0 && c->internal_resolution)
        *out = *c->internal_resolution;
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_LINEAR_FILTER) == 0) *out = c->window->linear_filter();
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_INTEGER_SCALE) == 0) *out = c->window->integer_scale();
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_SCANLINES) == 0) *out = c->window->scanlines();
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_SCANLINE_STRENGTH) == 0) *out = c->window->scanline_strength();
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_AUDIO) == 0) *out = c->window->audio_enabled();
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_VOLUME) == 0) *out = c->window->volume();
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_STATE_SLOT) == 0) *out = c->state_slot;
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_FPS) == 0) *out = c->window->fps_readout();
    else if (std::strcmp(item->key, kTouchControlsUiKey) == 0)
        return touch_controls_ui_get(c->window, out);
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_AUDIO_ENHANCED) == 0 && c->audio)
        *out = c->audio->shadow_enabled();
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_ASSIST_ENABLED) == 0)
        *out = c->assist_tools_enabled;
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_FAST_FORWARD) == 0)
        *out = c->fast_forward_latched;
    else if (std::strcmp(item->key,
                         GBARECOMP_UI_KEY_FAST_FORWARD_SPEED) == 0)
        *out = c->fast_forward_multiplier;
#if defined(RECOMP_RUNTIME_UI_KEY_GYRO_SENSITIVITY)
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_GYRO_SENSITIVITY) == 0 &&
             c->gyro_sensitivity)
        *out = static_cast<int>(std::lround(*c->gyro_sensitivity * 100.0f));
#endif
    else if (c->opts && c->opts->ui_get) return c->opts->ui_get(item->key, out);
    else return 0;
    return 1;
}

int runtime_ui_set(void* opaque, const RecompRuntimeUiItem* item, int value) {
    auto* c = static_cast<RuntimeUiContext*>(opaque);
    if (!c || !c->window || !item) return 0;
    if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_FULLSCREEN) == 0) c->window->set_fullscreen(value);
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_WINDOW_SCALE) == 0)
        c->window->adjust_scale(value - c->window->window_scale());
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_VIEW_MODE) == 0) {
        c->view_mode = value;
        c->view_mode_dirty = true;
    } else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_RESOLUTION_SCALE) == 0 && c->internal_resolution)
        *c->internal_resolution = std::clamp(value, 1, int(gba::GbaHighResolutionFrame::kMaxScale));
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_LINEAR_FILTER) == 0)
        c->window->set_linear_filter(value != 0);
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_INTEGER_SCALE) == 0)
        c->window->set_integer_scale(value != 0);
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_SCANLINES) == 0)
        c->window->set_scanlines(value != 0, c->window->scanline_strength());
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_SCANLINE_STRENGTH) == 0)
        c->window->set_scanlines(c->window->scanlines(), value);
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_AUDIO) == 0)
        c->window->set_audio_enabled(value != 0);
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_VOLUME) == 0)
        c->window->set_volume(value);
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_STATE_SLOT) == 0)
        c->state_slot = std::clamp(value, 1, c->state_slot_count);
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_FPS) == 0)
        c->window->set_fps_readout(value != 0);
    else if (std::strcmp(item->key, kTouchControlsUiKey) == 0)
        return touch_controls_ui_set(c->window, value);
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_AUDIO_ENHANCED) == 0 && c->audio) {
        runtime_mmio_catch_up();
        c->audio->set_shadow_enabled(value != 0);
        runtime_resync_horizon();
        c->window->save_audio_enhanced(value != 0);
    }
    else if (std::strcmp(item->key, GBARECOMP_UI_KEY_ASSIST_ENABLED) == 0) {
        c->assist_tools_enabled = value != 0;
        if (!c->assist_tools_enabled) c->fast_forward_latched = false;
    } else if (std::strcmp(item->key, GBARECOMP_UI_KEY_FAST_FORWARD) == 0)
        c->fast_forward_latched = value != 0;
    else if (std::strcmp(item->key,
                         GBARECOMP_UI_KEY_FAST_FORWARD_SPEED) == 0)
        c->fast_forward_multiplier = std::clamp(value, 2, 10);
#if defined(RECOMP_RUNTIME_UI_KEY_GYRO_SENSITIVITY)
    else if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_GYRO_SENSITIVITY) == 0 &&
             c->gyro_sensitivity)
        *c->gyro_sensitivity =
            std::clamp(static_cast<float>(value) / 100.0f, 0.25f, 4.0f);
#endif
    else if (c->opts && c->opts->ui_set) return c->opts->ui_set(item->key, value);
    else return 0;
    return 1;
}

int runtime_ui_action(void* opaque, const RecompRuntimeUiItem* item) {
    auto* c = static_cast<RuntimeUiContext*>(opaque);
    if (!c || !item) return 0;
    if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_RESUME) == 0) {
        recomp_runtime_ui_close(c->ui);
        return 1;
    }
    // Record the request and close: the actual save/load runs on the main loop
    // at the same clean dispatch boundary the hotkeys use, never from inside a
    // menu callback mid-frame.
    if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_SAVE_STATE) == 0) {
        c->pending_save_slot = c->state_slot;
        recomp_runtime_ui_close(c->ui);
        return 1;
    }
    if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_LOAD_STATE) == 0) {
        c->pending_load_slot = c->state_slot;
        recomp_runtime_ui_close(c->ui);
        return 1;
    }
    if (std::strcmp(item->key, GBARECOMP_UI_KEY_REWIND) == 0) {
        c->pending_rewind = true;
        recomp_runtime_ui_close(c->ui);
        return 1;
    }
    if (std::strcmp(item->key, GBARECOMP_UI_KEY_QUIT) == 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now > c->quit_confirmation_until) {
            c->quit_confirmation_until = now + std::chrono::seconds(3);
            return 1;
        }
        c->quit_confirmation_until = {};
        c->pending_quit = true;
        recomp_runtime_ui_close(c->ui);
        return 1;
    }
    if (c->opts && c->opts->ui_action) return c->opts->ui_action(item->key);
    return 0;
}

#if defined(RECOMP_RUNTIME_UI_HAS_TEXT)
int runtime_ui_get_text(void* opaque, const RecompRuntimeUiItem* item,
                        char* buf, std::size_t buf_size) {
    auto* c = static_cast<RuntimeUiContext*>(opaque);
    if (!c || !item || !buf || buf_size == 0) return 0;
    if (c->opts && c->opts->ui_get_text)
        return c->opts->ui_get_text(item->key, buf, buf_size);
    return 0;
}

int runtime_ui_set_text(void* opaque, const RecompRuntimeUiItem* item,
                        const char* value) {
    auto* c = static_cast<RuntimeUiContext*>(opaque);
    if (!c || !item || !value) return 0;
    if (c->opts && c->opts->ui_set_text)
        return c->opts->ui_set_text(item->key, value);
    return 0;
}
#endif

int runtime_ui_enabled(void* opaque, const RecompRuntimeUiItem* item) {
    auto* c = static_cast<RuntimeUiContext*>(opaque);
    if (!c || !item) return 1;
    if (std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_WINDOW_SCALE) == 0)
        return c->window->fullscreen() == 0;
    if (c->assist_tools_exposed &&
        std::strcmp(item->key, GBARECOMP_UI_KEY_ASSIST_ENABLED) != 0 &&
        (std::strncmp(item->key, "assist.", 7) == 0 ||
         std::strcmp(item->key, GBARECOMP_UI_KEY_STATE_SLOT) == 0 ||
         std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_SAVE_STATE) == 0 ||
         std::strcmp(item->key, RECOMP_RUNTIME_UI_KEY_LOAD_STATE) == 0))
        return c->assist_tools_enabled;
    if (c->opts && c->opts->ui_enabled) return c->opts->ui_enabled(item->key);
    return 1;
}
#endif

std::string trim(std::string_view in) {
    std::size_t first = 0;
    while (first < in.size() &&
           std::isspace(static_cast<unsigned char>(in[first]))) {
        ++first;
    }
    std::size_t last = in.size();
    while (last > first &&
           std::isspace(static_cast<unsigned char>(in[last - 1]))) {
        --last;
    }
    return std::string(in.substr(first, last - first));
}

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string strip_comment(std::string_view line) {
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '"') quoted = !quoted;
        if (line[i] == '#' && !quoted) return std::string(line.substr(0, i));
    }
    return std::string(line);
}

std::string unquote(std::string v) {
    v = trim(v);
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        return v.substr(1, v.size() - 2);
    }
    return v;
}

bool parse_int(std::string_view text, int* out) {
    std::string s(text);
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0') return false;
    if (v < std::numeric_limits<int>::min() ||
        v > std::numeric_limits<int>::max()) {
        return false;
    }
    *out = static_cast<int>(v);
    return true;
}

bool parse_float(std::string_view text, float* out) {
    std::string s(text);
    char* end = nullptr;
    const float v = std::strtof(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    *out = v;
    return true;
}

bool parse_u64(std::string_view text, uint64_t* out) {
    std::string s(text);
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0') return false;
    *out = static_cast<uint64_t>(v);
    return true;
}

// Parse a hex CRC32 from TOML/CLI. Accepts "0x21A2AE0A", "21A2AE0A",
// "21a2ae0a". Returns 0 on unparseable input (which means "no CRC
// check" downstream — that's the intended fallback).
std::uint32_t parse_hex_u32(const std::string& s) {
    if (s.empty()) return 0;
    const char* p = s.c_str();
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    char* end = nullptr;
    unsigned long long v = std::strtoull(p, &end, 16);
    if (end == p || *end != '\0') return 0;
    if (v > 0xFFFFFFFFull) return 0;
    return static_cast<std::uint32_t>(v);
}

std::string resolve_config_path(const std::filesystem::path& base,
                                const std::string& value) {
    auto p = std::filesystem::u8path(value);
    if (p.is_relative()) p = base / p;
    const auto utf8 = p.lexically_normal().u8string();
    return std::string(utf8.begin(), utf8.end());
}

bool read_file(const std::string& path, std::vector<uint8_t>* out,
               std::string* err) {
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!f) {
        if (err) *err = "could not open " + path;
        return false;
    }
    std::streamoff size = f.tellg();
    if (size < 0) {
        if (err) *err = "could not stat " + path;
        return false;
    }
    out->assign(static_cast<std::size_t>(size), 0);
    f.seekg(0, std::ios::beg);
    if (!out->empty()) {
        f.read(reinterpret_cast<char*>(out->data()),
               static_cast<std::streamsize>(out->size()));
    }
    if (!f) {
        if (err) *err = "could not read " + path;
        return false;
    }
    return true;
}

bool write_bmp(const std::string& path, const uint8_t* rgb,
               uint32_t w, uint32_t h) {
    uint32_t row_bytes = w * 3;
    uint32_t padded_row = (row_bytes + 3) & ~3u;
    uint32_t pixel_data_size = padded_row * h;
    uint32_t file_size = 14 + 40 + pixel_data_size;

    std::ofstream f(path, std::ios::binary);
    if (!f) return false;

    auto put_u16 = [&](uint16_t v) {
        uint8_t b[2] = {
            static_cast<uint8_t>(v & 0xFF),
            static_cast<uint8_t>((v >> 8) & 0xFF),
        };
        f.write(reinterpret_cast<const char*>(b), 2);
    };
    auto put_u32 = [&](uint32_t v) {
        uint8_t b[4] = {
            static_cast<uint8_t>(v & 0xFF),
            static_cast<uint8_t>((v >> 8) & 0xFF),
            static_cast<uint8_t>((v >> 16) & 0xFF),
            static_cast<uint8_t>((v >> 24) & 0xFF),
        };
        f.write(reinterpret_cast<const char*>(b), 4);
    };

    f.write("BM", 2);
    put_u32(file_size);
    put_u16(0);
    put_u16(0);
    put_u32(14 + 40);
    put_u32(40);
    put_u32(w);
    put_u32(h);
    put_u16(1);
    put_u16(24);
    put_u32(0);
    put_u32(pixel_data_size);
    put_u32(2835);
    put_u32(2835);
    put_u32(0);
    put_u32(0);

    std::vector<uint8_t> row(padded_row, 0);
    for (int y = static_cast<int>(h) - 1; y >= 0; --y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* src = rgb + (static_cast<uint32_t>(y) * w + x) * 3;
            row[x * 3 + 0] = src[2];
            row[x * 3 + 1] = src[1];
            row[x * 3 + 2] = src[0];
        }
        f.write(reinterpret_cast<const char*>(row.data()), padded_row);
    }
    return static_cast<bool>(f);
}

// Minimal, dependency-free PNG writer (8-bit RGB). Uses stored/uncompressed
// DEFLATE blocks so we need no zlib — just a local CRC-32 (PNG/zlib IEEE
// poly) and Adler-32. Mirrors the spirit of write_bmp; preferred output for
// visual inspection since the Read tool renders PNG but not BMP.
bool write_png(const std::string& path, const uint8_t* rgb,
               uint32_t w, uint32_t h) {
    auto crc32 = [](const uint8_t* p, std::size_t n, uint32_t crc) -> uint32_t {
        crc = ~crc;
        for (std::size_t i = 0; i < n; ++i) {
            crc ^= p[i];
            for (int k = 0; k < 8; ++k)
                crc = (crc >> 1) ^ (0xEDB88320u & (~(crc & 1u) + 1u));
        }
        return ~crc;
    };
    std::vector<uint8_t> out;
    auto put_be32 = [&](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v >> 24));
        out.push_back(static_cast<uint8_t>(v >> 16));
        out.push_back(static_cast<uint8_t>(v >> 8));
        out.push_back(static_cast<uint8_t>(v));
    };
    auto chunk = [&](const char tag[4], const std::vector<uint8_t>& data) {
        put_be32(static_cast<uint32_t>(data.size()));
        std::size_t type_at = out.size();
        out.insert(out.end(), tag, tag + 4);
        out.insert(out.end(), data.begin(), data.end());
        out.push_back(0); out.push_back(0); out.push_back(0); out.push_back(0);
        uint32_t c = crc32(out.data() + type_at, 4 + data.size(), 0);
        out[out.size() - 4] = static_cast<uint8_t>(c >> 24);
        out[out.size() - 3] = static_cast<uint8_t>(c >> 16);
        out[out.size() - 2] = static_cast<uint8_t>(c >> 8);
        out[out.size() - 1] = static_cast<uint8_t>(c);
    };

    // PNG signature.
    const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    out.insert(out.end(), sig, sig + 8);

    // IHDR: width, height, bit depth 8, color type 2 (truecolor RGB).
    std::vector<uint8_t> ihdr;
    auto ihdr_be32 = [&](uint32_t v) {
        ihdr.push_back(static_cast<uint8_t>(v >> 24));
        ihdr.push_back(static_cast<uint8_t>(v >> 16));
        ihdr.push_back(static_cast<uint8_t>(v >> 8));
        ihdr.push_back(static_cast<uint8_t>(v));
    };
    ihdr_be32(w); ihdr_be32(h);
    ihdr.push_back(8); ihdr.push_back(2);
    ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    chunk("IHDR", ihdr);

    // Raw filtered scanlines: each row prefixed with filter byte 0 (None).
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(h) * (1 + static_cast<std::size_t>(w) * 3));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb + static_cast<std::size_t>(y) * w * 3,
                   rgb + static_cast<std::size_t>(y + 1) * w * 3);
    }

    // zlib stream: 2-byte header + stored DEFLATE blocks + Adler-32 of raw.
    std::vector<uint8_t> zlib;
    zlib.push_back(0x78); zlib.push_back(0x01);
    std::size_t off = 0;
    while (off < raw.size() || raw.empty()) {
        std::size_t n = std::min<std::size_t>(raw.size() - off, 65535);
        bool final = (off + n >= raw.size());
        zlib.push_back(final ? 1 : 0);
        zlib.push_back(static_cast<uint8_t>(n & 0xFF));
        zlib.push_back(static_cast<uint8_t>((n >> 8) & 0xFF));
        zlib.push_back(static_cast<uint8_t>(~n & 0xFF));
        zlib.push_back(static_cast<uint8_t>((~n >> 8) & 0xFF));
        zlib.insert(zlib.end(), raw.begin() + off, raw.begin() + off + n);
        off += n;
        if (final) break;
    }
    uint32_t a1 = 1, a2 = 0;
    for (uint8_t b : raw) { a1 = (a1 + b) % 65521; a2 = (a2 + a1) % 65521; }
    uint32_t adler = (a2 << 16) | a1;
    zlib.push_back(static_cast<uint8_t>(adler >> 24));
    zlib.push_back(static_cast<uint8_t>(adler >> 16));
    zlib.push_back(static_cast<uint8_t>(adler >> 8));
    zlib.push_back(static_cast<uint8_t>(adler));
    chunk("IDAT", zlib);
    chunk("IEND", {});

    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(out.data()),
            static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(f);
}

bool write_file(const std::string& path, const std::vector<uint8_t>& bytes,
                std::string* err) {
    std::filesystem::path p(path);
    std::error_code ec;
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
        if (ec) {
            if (err) *err = "could not create save directory " +
                            p.parent_path().string() + ": " + ec.message();
            return false;
        }
    }

    if (!recomp_atomic_file_store(path.c_str(), bytes.data(), bytes.size())) {
        if (err) *err = "could not publish save file " + path;
        return false;
    }
    return true;
}

bool apply_toml_file(const std::filesystem::path& path, Args* args,
                     std::string* default_region, std::string* err) {
    std::ifstream f(path);
    if (!f) {
        if (err) *err = "could not open config " + path.string();
        return false;
    }

    const std::filesystem::path base = path.parent_path();
    std::string section;
    std::string raw;
    while (std::getline(f, raw)) {
        std::string line = trim(strip_comment(raw));
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            section = trim(std::string_view(line).substr(1, line.size() - 2));
            continue;
        }

        std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(std::string_view(line).substr(0, eq));
        std::string val = unquote(line.substr(eq + 1));
        if (val == "TBD") val.clear();

        if (section == "game" && key == "short_name") {
            args->game_short_name = val;
        } else if (section == "game" && key == "default_region") {
            if (default_region) *default_region = val;
        } else if (section == "bios" && key == "path" && !val.empty()) {
            args->bios = resolve_config_path(base, val);
        } else if (section == "bios" && key == "sha1") {
            args->bios_sha1 = lower_ascii(val);
        } else if (section == "bios" && key == "crc32") {
            args->bios_crc32 = parse_hex_u32(val);
        } else if (section == "rom" && key == "path" && !val.empty()) {
            args->rom = resolve_config_path(base, val);
        } else if (section == "rom" && key == "sha1") {
            args->rom_sha1 = lower_ascii(val);
        } else if (section == "rom" && key == "crc32") {
            args->rom_crc32 = parse_hex_u32(val);
        } else if (section == "save" && key == "path" && !val.empty()) {
            args->save_path = resolve_config_path(base, val);
        } else if (section == "save" && key == "type" && !val.empty()) {
            gba::SaveType configured = gba::SaveType::Unknown;
            if (!parse_save_type(val, &configured)) {
                if (err) {
                    *err = "invalid [save].type value \"" + val +
                           "\" in " + path.string() +
                           " (expected sram|eeprom|flash512|flash1m)";
                }
                return false;
            }
            args->save_type = configured;
        } else if (section == "save" && key == "size" && !val.empty()) {
            uint64_t n = 0;
            if (!parse_u64(val, &n) ||
                n > static_cast<uint64_t>(std::numeric_limits<std::size_t>::max())) {
                if (err) *err = "invalid [save].size value in " + path.string();
                return false;
            }
            args->save_size = static_cast<std::size_t>(n);
        } else if (section == "video" && key == "screen") {
            args->screen = val;
        } else if (section == "video" && key == "view_width") {
            int n = 0;
            if (parse_int(val.c_str(), &n) && n >= 240) args->view_width = n;
        } else if (section == "video" && key == "resize_view") {
            args->resize_view = (val == "true" || val == "1");
        } else if (section == "video" && key == "sharp_filter") {
            args->sharp_filter = (val == "true" || val == "1");
        } else if (section == "video" && key == "internal_resolution") {
            int scale = 0;
            if (!parse_int(val.c_str(), &scale) || scale < 1 || scale > int(gba::GbaHighResolutionFrame::kMaxScale)) {
                if (err) *err = "video.internal_resolution must be from 1 through 128";
                return false;
            }
            args->internal_resolution = scale;
        } else if (section == "video" && key == "affine_filter") {
            args->affine_filter = (val == "true" || val == "1");
        } else if (section == "video" && key == "widescreen") {
            int n = 0;
            int width = 240;
            if (parse_int(val.c_str(), &n) &&
                legacy_extra_to_view_width(n, &width)) {
                args->view_width = width;
            }
        } else if (section == "audio" && key == "shadow") {
            args->audio_shadow = (val == "true" || val == "1");
        } else if (section == "bios" && key == "hle") {
            args->legacy_intro_hle = (val == "true" || val == "1") ? 1 : 0;
        } else if (section == "bios" && key == "hle_keep_intro") {
            args->bios_hle_keep_intro = (val == "true" || val == "1");
        } else if (section == "bios" && key == "skip_intro") {
            args->bios_skip_intro = (val == "true" || val == "1") ? 1 : 0;
        }
    }
    return true;
}

// Every CLI flag that consumes the following argument. find_config_arg()
// skips these values so they are never mistaken for the positional game
// config, and parse_cli()'s need_value() refuses any flag missing here, so
// adding a value flag without listing it fails loudly on first use instead of
// silently dropping the game config (and with it the BIOS/ROM paths).
constexpr std::string_view kCliValueFlags[] = {
    "--config",      "--bios",          "--rom",           "--bios-sha1",
    "--rom-sha1",    "--rom-crc32",     "--steps",         "--frames",
    "--scale",       "--tcp",           "--tcp-observe",   "--dump-bmp",
    "--dump-png",    "--load-state",    "--dump-state",    "--view-width",    "--widescreen",
    "--save",        "--save-path",     "--gyro-sensitivity",
    "--sharp-filter", "--linear-filter", "--affine-filter", "--internal-resolution", "--screen",
    "--integer-scale", "--scanlines", "--scanline-strength",
    "--volume",      "--audio-rate",    "--replay-diagnostic", "--state-dir",
    "--capture-out", "--capture-size",  "--capture-from",  "--capture-to",
    "--capture-every", "--capture-format", "--capture-wav", "--input-script",
    "--exit-at-frame",
};

bool cli_flag_takes_value(std::string_view flag) {
    for (std::string_view f : kCliValueFlags)
        if (f == flag) return true;
    return false;
}

void find_config_arg(int argc, char** argv, Args* args) {
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        if (s == "--config" && i + 1 < argc) {
            args->config = argv[++i];
            continue;
        }
        if (cli_flag_takes_value(s) && i + 1 < argc) {
            ++i;
            continue;
        }
        if (!s.empty() && s[0] != '-') {
            args->config = s;
        }
    }
}

bool load_config(Args* args, std::string* err) {
    if (args->config.empty()) return true;
    std::filesystem::path config_path(args->config);
    if (!std::filesystem::exists(config_path)) {
        if (args->config == std::string(GBARECOMP_DEFAULT_GAME_CONFIG)) {
            return true;
        }
        if (err) *err = "config file does not exist: " + args->config;
        return false;
    }

    config_path = std::filesystem::absolute(config_path).lexically_normal();
    std::string default_region;
    if (!apply_toml_file(config_path, args, &default_region, err)) return false;

    if (!default_region.empty()) {
        std::vector<std::filesystem::path> overlays;
        overlays.push_back(config_path.parent_path() / "config" /
                           (default_region + ".toml"));
        if (!args->game_short_name.empty()) {
            overlays.push_back(config_path.parent_path() / "config" /
                               (args->game_short_name + "_" +
                                default_region + ".toml"));
            std::string compact = args->game_short_name;
            compact.erase(std::remove(compact.begin(), compact.end(), '_'),
                          compact.end());
            if (compact != args->game_short_name) {
                overlays.push_back(config_path.parent_path() / "config" /
                                   (compact + "_" + default_region + ".toml"));
            }
        }
        for (const auto& overlay : overlays) {
            if (std::filesystem::exists(overlay)) {
                if (!apply_toml_file(overlay, args, nullptr, err)) return false;
            }
        }
    }
    return true;
}

bool parse_cli(int argc, char** argv, Args* args, std::string* err) {
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto need_value = [&](const char* name) -> const char* {
            if (!cli_flag_takes_value(name)) {
                if (err) *err = std::string("internal: value flag ") + name +
                                " is missing from kCliValueFlags";
                return nullptr;
            }
            if (i + 1 >= argc) {
                if (err) *err = std::string("missing value for ") + name;
                return nullptr;
            }
            return argv[++i];
        };

        {   // --capture-*, --input-script, --exit-at-frame (host_capture.h):
            // unattended presented-frame capture in a never-shown window.
            const int before = i;
            if (gbarecomp::capture::parse_arg(argc, argv, &i)) {
                args->window = true;
                args->window_set = true;
                args->uncapped = true;
                args->quiet = true;
                continue;
            }
            if (i != before) return false;
        }
        if (s == "--config") {
            if (!need_value("--config")) return false;
            continue;
        }
        if (s == "--bios") {
            const char* v = need_value("--bios");
            if (!v) return false;
            args->bios = v;
            args->bios_from_cli = true;
            continue;
        }
        if (s == "--rom") {
            const char* v = need_value("--rom");
            if (!v) return false;
            args->rom = v;
            continue;
        }
        if (s == "--bios-sha1") {
            const char* v = need_value("--bios-sha1");
            if (!v) return false;
            args->bios_sha1 = lower_ascii(v);
            continue;
        }
        if (s == "--rom-sha1") {
            const char* v = need_value("--rom-sha1");
            if (!v) return false;
            args->rom_sha1 = lower_ascii(v);
            continue;
        }
        if (s == "--rom-crc32") {
            const char* v = need_value("--rom-crc32");
            if (!v) return false;
            args->rom_crc32 = parse_hex_u32(v);
            continue;
        }
        if (s == "--steps") {
            const char* v = need_value("--steps");
            if (!v) return false;
            if (!parse_int(v, &args->steps)) {
                if (err) *err = "invalid --steps value";
                return false;
            }
            args->steps_set = true;
            continue;
        }
        if (s == "--frames") {
            const char* v = need_value("--frames");
            if (!v) return false;
            if (!parse_int(v, &args->frames)) {
                if (err) *err = "invalid --frames value";
                return false;
            }
            args->frames_set = true;
            continue;
        }
        if (s == "--scale") {
            const char* v = need_value("--scale");
            if (!v) return false;
            if (!parse_int(v, &args->scale)) {
                if (err) *err = "invalid --scale value";
                return false;
            }
            continue;
        }
        if (s == "--tcp") {
            const char* v = need_value("--tcp");
            if (!v) return false;
            if (!parse_int(v, &args->tcp_port)) {
                if (err) *err = "invalid --tcp value";
                return false;
            }
            args->quiet = true;
            continue;
        }
        if (s == "--dump-bmp") {
            const char* v = need_value("--dump-bmp");
            if (!v) return false;
            args->dump_bmp = v;
            continue;
        }
        if (s == "--dump-png") {
            const char* v = need_value("--dump-png");
            if (!v) return false;
            args->dump_png = v;
            continue;
        }
        if (s == "--dump-state") {
            const char* value = need_value("--dump-state");
            if (!value) return false;
            args->dump_state = value;
            continue;
        }
        if (s == "--load-state") {
            const char* v = need_value("--load-state");
            if (!v) return false;
            args->load_state = v;
            continue;
        }
        if (s == "--view-width") {
            const char* v = need_value("--view-width");
            if (!v) return false;
            if (!parse_int(v, &args->view_width) || args->view_width < 240) {
                if (err) *err = "invalid --view-width value (expected >= 240)";
                return false;
            }
            continue;
        }
        if (s == "--resize-view") {
            args->resize_view = true;
            args->view_mode_set = true;
            continue;
        }
        if (s == "--no-resize-view") {
            args->resize_view = false;
            args->view_mode_set = true;
            continue;
        }
        if (s == "--touch-emulation") {
            args->touch_emulation = true;
            continue;
        }
        if (s == "--view-density") {
            args->view_density = true;
            continue;
        }
        if (s == "--start-paused") { args->start_paused = true; continue; }
        if (s == "--tcp-observe") {
            const char* v = need_value("--tcp-observe");
            if (!v) return false;
            if (!parse_int(v, &args->tcp_observe_port) ||
                args->tcp_observe_port <= 0 || args->tcp_observe_port > 65535) {
                if (err) *err = "invalid --tcp-observe port";
                return false;
            }
            continue;
        }
        if (s == "--widescreen") {
            const char* v = need_value("--widescreen");
            if (!v) return false;
            int extra = 0;
            if (!parse_int(v, &extra) ||
                !legacy_extra_to_view_width(extra, &args->view_width)) {
                if (err) *err = "invalid --widescreen value (expected >= 0)";
                return false;
            }
            continue;
        }
        if (s == "--save" || s == "--save-path") {
            const char* v = need_value(s.c_str());
            if (!v) return false;
            args->save_path = v;
            continue;
        }
        if (s == "--replay-diagnostic") {
            const char* v = need_value("--replay-diagnostic");
            if (!v) return false;
            args->replay_diagnostic = v;
            continue;
        }
        if (s == "--state-dir") {
            const char* v = need_value("--state-dir");
            if (!v) return false;
            args->state_dir = v;
            continue;
        }
        if (s == "--screen") {
            const char* v = need_value("--screen");
            if (!v) return false;
            args->screen = v;   // CLI wins over TOML; GBARECOMP_SCREEN env still overrides
            continue;
        }
        if (s == "--fullscreen") {
            args->fullscreen = 1;  // bare flag: borderless (back-compat)
            continue;
        }
        if (s.rfind("--fullscreen=", 0) == 0) {
            int v = 0;
            if (!parse_int(s.c_str() + 13, &v)) {
                if (err) *err = "invalid --fullscreen value (expected 0..2)";
                return false;
            }
            if (v < 0) v = 0;
            if (v > 2) v = 2;
            args->fullscreen = v;
            continue;
        }
        if (s == "--audio-rate") {
            const char* value = need_value("--audio-rate");
            if (!value) return false;
            if (!parse_int(value, &args->audio_rate) || args->audio_rate < 8000 || args->audio_rate > 96000) {
                if (err) *err = "invalid --audio-rate value (expected 8000..96000 Hz)";
                return false;
            }
            continue;
        }
        if (s == "--volume") {
            const char* v = need_value("--volume");
            if (!v) return false;
            if (!parse_int(v, &args->volume) || args->volume < 0 || args->volume > 100) {
                if (err) *err = "invalid --volume value (expected 0..100)";
                return false;
            }
            continue;
        }
        if (s == "--integer-scale" || s == "--scanlines" || s == "--scanline-strength") {
            const char* v = need_value(s.c_str());
            if (!v) return false;
            int value = 0;
            const int maximum = s == "--scanline-strength" ? 100 : 1;
            if (!parse_int(v, &value) || value < 0 || value > maximum) {
                if (err) *err = "invalid " + s + " value (expected 0.." + std::to_string(maximum) + ")";
                return false;
            }
            if (s == "--integer-scale") args->integer_scale = value != 0;
            else if (s == "--scanlines") args->scanlines = value != 0;
            else args->scanline_strength = value;
            continue;
        }
        if (s == "--linear-filter") {
            const char* v = need_value("--linear-filter");
            if (!v) return false;
            int lf = 0;
            if (!parse_int(v, &lf)) {
                if (err) *err = "invalid --linear-filter value (expected 0 or 1)";
                return false;
            }
            args->linear_filter = lf != 0;
            continue;
        }
        if (s == "--sharp-filter") {
            const char* v = need_value("--sharp-filter");
            if (!v) return false;
            int sf = 0;
            if (!parse_int(v, &sf) || (sf != 0 && sf != 1)) {
                if (err) *err = "invalid --sharp-filter value (expected 0 or 1)";
                return false;
            }
            args->sharp_filter = sf != 0;
            continue;
        }
        if (s == "--internal-resolution") {
            const char* value = need_value("--internal-resolution");
            if (!value) return false;
            if (!parse_int(value, &args->internal_resolution) ||
                args->internal_resolution < 1 || args->internal_resolution > int(gba::GbaHighResolutionFrame::kMaxScale)) {
                if (err) *err = "--internal-resolution must be from 1 through 128";
                return false;
            }
            args->internal_resolution_set = true;
            continue;
        }
        if (s == "--affine-filter") {
            const char* v = need_value("--affine-filter");
            if (!v) return false;
            int af = 0;
            if (!parse_int(v, &af) || (af != 0 && af != 1)) {
                if (err) *err = "invalid --affine-filter value (expected 0 or 1)";
                return false;
            }
            args->affine_filter = af != 0;
            continue;
        }
        if (s == "--gyro-sensitivity") {
            const char* v = need_value("--gyro-sensitivity");
            if (!v || !parse_float(v, &args->gyro_sensitivity) ||
                args->gyro_sensitivity < 0.25f ||
                args->gyro_sensitivity > 4.00f) {
                if (err)
                    *err = "invalid --gyro-sensitivity value "
                           "(expected 0.25..4.00)";
                return false;
            }
            continue;
        }
        if (s == "--quiet") {
            args->quiet = true;
            continue;
        }
        if (s == "--bios-hle" || s == "--no-bios-hle") {
            // Legacy intro input only; the BIOS implementation is the build selection.
            args->legacy_intro_hle = s == "--bios-hle" ? 1 : 0;
            std::fprintf(stderr, "[gbarecomp:runtime] %s no longer selects BIOS services "
                "(build selection GBARECOMP_BIOS_IMPLEMENTATION=%s); it only sets the intro default\n",
                s.c_str(), gba::bios_hle_build_default() ? "HLE" : "LLE");
            continue;
        }
        if (s == "--bios-hle-keep-intro") {
            args->bios_hle_keep_intro = true;
            continue;
        }
        if (s == "--bios-skip-intro") {
            args->bios_skip_intro = 1;
            continue;
        }
        if (s == "--no-bios-skip-intro") {
            args->bios_skip_intro = 0;
            continue;
        }
        if (s == "--uncapped") {
            args->uncapped = true;
            continue;
        }
        if (s == "--window") {
            args->window = true;
            args->window_set = true;
            args->quiet = true;
            continue;
        }
        if (s == "--no-window") {
            args->window = false;
            args->window_set = true;
            continue;
        }
        if (s == "--help" || s == "-h") {
            continue;
        }
        if (!s.empty() && s[0] != '-') {
            continue;
        }
        if (err) *err = "unknown argument " + s;
        return false;
    }
    return true;
}

// Initialize the C-ABI CPU state (visible to recompiled code) to
// GBA reset: SVC mode, I/F masked, ARM state, PC=0, SP set to
// the post-BIOS stack base (recompiled BIOS will reprogram banked
// SPs to their canonical values).
void reset_recomp_cpu() {
    runtime_trace_reset();
    for (int i = 0; i < 16; ++i) g_cpu.R[i] = 0;
    for (int i = 0; i < ARM_BANK_COUNT; ++i) {
        g_cpu.banked_sp[i] = 0;
        g_cpu.banked_lr[i] = 0;
        g_cpu.banked_spsr[i] = 0;
    }
    for (int i = 0; i < 5; ++i) { g_cpu.r8_12_user[i] = 0; g_cpu.r8_12_fiq[i] = 0; }
    g_cpu.R[13] = 0x03007FE0;
    g_cpu.cpsr = CPSR_I_BIT | CPSR_F_BIT | 0x13u /* SVC */;
    // Seed the banked stack pointers to the canonical GBA post-reset values
    // (GBATEK "GBA Reset"; what hardware / mGBA / the bios_smoke interpreter
    // oracle leave after BIOS reset). Without this the User/System and IRQ banks
    // were 0, so the BIOS reset path's first `msr cpsr,#0x1f` (System mode, at
    // BIOS 0x90) banked in SP=0 instead of 0x03007F00 — the first recomp-vs-interp
    // divergence (cycle 16), cascading into stack writes to address ~0 and a
    // multi-KB IWRAM divergence. (MC-HP-002 fresh-boot root.)
    g_cpu.banked_sp[ARM_BANK_SUPERVISOR] = 0x03007FE0;
    g_cpu.banked_sp[ARM_BANK_IRQ]        = 0x03007FA0;
    g_cpu.banked_sp[ARM_BANK_USER]       = 0x03007F00;
}

std::size_t count_nonzero(const uint8_t* p, std::size_t n) {
    std::size_t c = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (p[i] != 0) ++c;
    }
    return c;
}

// Session diagnostics: the always-on touch rings (and the game's own rings)
// only live in memory, and a phone is usually played untethered. Persist
// them whenever the app is backgrounded or exits so a session can be read
// back afterwards (adb run-as ... files/diagnostics). Touch/diagnostics games
// only; on by default on Android, GBARECOMP_SESSION_DIAGNOSTICS=1 elsewhere.
bool session_diagnostics_enabled(const RunOptions& opts) {
    if (!opts.input_frame && !opts.diagnostics_snapshot) return false;
    if (const char* e = std::getenv("GBARECOMP_SESSION_DIAGNOSTICS"))
        return e[0] && e[0] != '0';
#if defined(__ANDROID__)
    return true;
#else
    return false;
#endif
}

void write_session_diagnostics(const RunOptions& opts, const char* reason,
                               std::uint64_t frame) {
    if (!session_diagnostics_enabled(opts)) return;
    namespace fs = std::filesystem;
    constexpr std::size_t kKeepSessions = 8;
    std::error_code ec;
    const fs::path dir = "diagnostics";
    fs::create_directories(dir, ec);
    const long long now = static_cast<long long>(std::time(nullptr));
    char name[96];
    std::snprintf(name, sizeof(name), "session-%lld-%llu-%s.json", now,
                  static_cast<unsigned long long>(frame), reason);
    std::string body;
    body.reserve(1u << 20);
    char head[160];
    std::snprintf(head, sizeof(head),
                  "{\"reason\":\"%s\",\"unix_time\":%lld,\"frame\":%llu,\"touch\":",
                  reason, now, static_cast<unsigned long long>(frame));
    body += head;
    body += TouchHub::instance().diagnostics_json();
    body += ",\"game\":";
    std::string game;
    if (opts.diagnostics_snapshot) {
        opts.diagnostics_snapshot(
            [](void* ctx, const char* data, std::size_t len) {
                static_cast<std::string*>(ctx)->append(data, len);
            },
            &game);
    }
    body += game.empty() ? "null" : game;
    body += "}\n";
    const fs::path final_path = dir / name;
    const fs::path tmp_path = dir / (std::string(name) + ".tmp");
    {
        std::ofstream f(tmp_path, std::ios::binary | std::ios::trunc);
        f.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!f) {
            std::fprintf(stderr, "[gbarecomp:runtime] session diagnostics write FAILED: %s\n",
                         tmp_path.string().c_str());
            return;
        }
    }
    fs::rename(tmp_path, final_path, ec);
    // Keep the newest sessions (names sort by time).
    std::vector<fs::path> sessions;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string n = entry.path().filename().string();
        if (n.rfind("session-", 0) == 0 && entry.path().extension() == ".json")
            sessions.push_back(entry.path());
    }
    std::sort(sessions.begin(), sessions.end());
    while (sessions.size() > kKeepSessions) {
        fs::remove(sessions.front(), ec);
        sessions.erase(sessions.begin());
    }
    std::fprintf(stderr, "[gbarecomp:runtime] session diagnostics (%s): %s (%zu bytes)\n",
                 reason, final_path.string().c_str(), body.size());
    std::fflush(stderr);
}

}  // namespace

// Opt-in view-area expansion master switch + parameters (the runner owns
// enhancement policy). Legacy injectors may continue to read g_ws_extra for a
// symmetric view; new code should use the explicit output/side dimensions.
// The inactive state is the faithful 240x160 view.
extern "C" unsigned g_ws_active = 0;
extern "C" unsigned g_ws_extra  = 0;
extern "C" unsigned g_ws_extra_left  = 0;
extern "C" unsigned g_ws_extra_right = 0;
extern "C" unsigned g_ws_view_width  = 240;

bool resolve_native_save_override(int argc, char** argv, const RunOptions& opts,
                                  std::string* path, std::string* error) {
    if (!path) return false;
    Args args;
    if (opts.builtin_game_name && *opts.builtin_game_name)
        args.game_short_name = opts.builtin_game_name;
    find_config_arg(argc, argv, &args);
    if (!load_config(&args, error)) {
        std::error_code ec;
        if (std::filesystem::exists(args.config, ec)) return false;
    }
    if (!parse_cli(argc, argv, &args, error)) return false;
    *path = args.save_path;
    if (path->empty() && opts.launcher_save_path && *opts.launcher_save_path)
        *path = opts.launcher_save_path;
    return true;
}

bool has_recompiled_bios() {
#if defined(GBARECOMP_HAVE_BIOS_RECOMP)
    return true;
#else
    return false;
#endif
}

bool requires_bios_image(const RunOptions* options) {
    return !gba::bios_hle_build_default() || !options || !options->bios_free_supported;
}

int run_game(int argc, char** argv, const RunOptions& opts) {
    std::fprintf(stderr, "[GBA-PATH-AUDIT] phase=startup build=%s execution=%s debug_rings=%d fallback=linked stop_on_miss=%d\n",
        GBARECOMP_BUILD_PROFILE, GBARECOMP_EXECUTION_PROFILE, GBARECOMP_DEBUG_RINGS, GBARECOMP_QA_STOP);
    const auto player_dir = player_config_directory(
        opts, argc > 0 && argv ? argv[0] : nullptr);
    runtime_select_native_program(opts.native_program);
    // Game runners install this before entering run_game(). Clear it on every
    // return path so a later game launched in the same process cannot call a
    // stale game-specific copied-code dispatcher.
    struct RamDispatchHookReset {
        ~RamDispatchHookReset() {
            g_runtime_ram_dispatch_hook = nullptr;
            g_runtime_force_interp_hook = nullptr;
            g_runtime_mp2k_dispatch_hook = nullptr;
            runtime_select_native_program(nullptr);
        }
    } ram_dispatch_hook_reset;
#if defined(GBARECOMP_MP2K_SELECTION_HLE)
    g_runtime_mp2k_dispatch_hook = mp2k_native_dispatch;
#else
    g_runtime_mp2k_dispatch_hook = nullptr;
#endif

    // run_game is normally process-terminal, but tests and launchers may invoke
    // it more than once. Game-owned enhancement hooks never leak into a later
    // faithful run in the same process.
    gba::g_rom_read16_override = nullptr;
    gba::g_rom_read32_override = nullptr;
    gba::g_ws_tilemap_provider = nullptr;
    gba::g_ws_obj_x_provider = nullptr;
    gba::g_ws_obj_attr_x_provider = nullptr;
    gba::g_ws_obj_native_clip = 0;
    gba::g_ws_obj_world_bounds_provider = nullptr;
    gba::g_ws_obj_x_period_provider = nullptr;
    gba::g_ws_obj_window_x_provider = nullptr;
    gba::g_ws_obj_margin_provider = nullptr;
    gba::g_ws_bg_x_provider = nullptr;
    gba::g_ws_bg_x_provider_layers = 0xFu;
    gba::g_ws_bg_xy_provider = nullptr;
    gba::g_ws_bg_xy_provider_layers = 0xFu;
    gba::g_ws_bg_span_provider = nullptr;
    gba::g_ws_affine_filter_enabled = 0;
    gba::g_ws_affine_filter_provider = nullptr;
    gba::g_ws_authored_margin_layers = 0;
    gba::g_ws_pillarbox = 0;
    gba::g_ws_pillarbox_left = 0;
    gba::g_ws_pillarbox_right = 0;
    g_runtime_fn_entry_hook = nullptr;
    g_runtime_thumb_alu_imm_override = nullptr;
    g_runtime_bus_read_override = nullptr;
    Args args;

    // Seed built-in defaults from the caller (the per-game runner).
    // CLI / TOML can still override these.
    if (opts.builtin_game_name && *opts.builtin_game_name) {
        args.game_short_name = opts.builtin_game_name;
    }
    if (opts.builtin_rom_sha1 && *opts.builtin_rom_sha1) {
        args.rom_sha1 = lower_ascii(opts.builtin_rom_sha1);
    }
    if (opts.builtin_rom_crc32 != 0) {
        args.rom_crc32 = opts.builtin_rom_crc32;
    }

    find_config_arg(argc, argv, &args);

    std::string err;
    // load_config is tolerant of a missing TOML — standalone .exe
    // releases ship without one and rely on the built-in defaults
    // above plus the picker. A malformed TOML still fails hard.
    if (!load_config(&args, &err)) {
        std::error_code ec;
        if (std::filesystem::exists(args.config, ec)) {
            std::fprintf(stderr, "[gbarecomp:runtime] %s\n", err.c_str());
            return 1;
        }
    }
    if (!parse_cli(argc, argv, &args, &err)) {
        std::fprintf(stderr, "[gbarecomp:runtime] %s\n", err.c_str());
        return 1;
    }
    if (args.save_path.empty() && opts.launcher_save_path && *opts.launcher_save_path)
        args.save_path = opts.launcher_save_path;
    const float gyro_sensitivity_calibration =
        std::isfinite(opts.gyro_sensitivity_calibration) &&
                opts.gyro_sensitivity_calibration > 0.0f
            ? opts.gyro_sensitivity_calibration
            : 1.0f;
    if (opts.launcher_expose_gyro &&
        gyro_sensitivity_calibration != 1.0f) {
        std::fprintf(stderr,
                     "gyro_sensitivity: user=%.2fx calibration=%.2f "
                     "effective=%.2fx\n",
                     static_cast<double>(args.gyro_sensitivity),
                     static_cast<double>(gyro_sensitivity_calibration),
                     static_cast<double>(args.gyro_sensitivity *
                                         gyro_sensitivity_calibration));
    }
    const bool netplay = opts.netplay && opts.netplay->enabled;
    // A title may expose Display view choices while retaining a legacy view
    // mod. An explicit supported Display choice wins; an unselected/default
    // choice retains the catalog's existing behavior. Hidden controls do not
    // grant a way around another title's catalog ownership.
    const bool mod_controls_view = opts.mod_owns_adaptive_view &&
        !(args.view_mode_set && (args.resize_view
            ? opts.launcher_expose_adaptive_view : opts.launcher_expose_widescreen));
    gba::g_ws_affine_filter_enabled = !netplay && args.affine_filter ? 1 : 0;

#if defined(GBARECOMP_ENABLE_MODS)
    bool mods_ready = false;
    const bool mods_requested =
        opts.mod_game_id && *opts.mod_game_id;
    if (mod_controls_view) {
        // Fail closed to native view if the catalog cannot be loaded. A stale
        // display setting must never bypass the mod feature's validation.
        args.resize_view = false;
    }
    if (mods_requested && !netplay) {
        std::filesystem::path executable =
            argc > 0 && argv && argv[0] ? argv[0] : "";
        const std::filesystem::path executable_dir =
            executable.has_parent_path() ? executable.parent_path()
                                         : std::filesystem::path(".");
        if (!mod_runtime_initialize(executable_dir / "mods",
                                    opts.mod_game_id, args.rom_sha1, &err,
                                    player_dir / "mods")) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] mods unavailable: %s\n",
                         err.c_str());
        } else {
            mods_ready = true;
        }
    }
#endif

    // Keep each validated byte snapshot through machine construction. Reopening
    // the path would repeat I/O and hashing, and could load different bytes.
    gba::GbaBios bios;
    const bool require_bios_image = requires_bios_image(&opts) || netplay;
    std::vector<uint8_t> resolved_rom_bytes;
    std::string resolved_rom_sha1;

    // Netplay, LLE and titles with uncovered native firmware services need an
    // image. Linked code alone does not provide the firmware's runtime data.
    // On a standalone native build, prefer the player's configured image
    // when available. An explicit empty path selects the native mode.
    {
        AssetSpec spec;
        spec.display_name   = "GBA BIOS";
        spec.dialog_filter  = "GBA BIOS (*.bin;*.BIN)\0*.bin;*.BIN\0"
                              "All Files (*.*)\0*.*\0";
        spec.dialog_title   = "Select your GBA BIOS dump (gba_bios.bin)";
        const auto cache_path = player_config_file(
            player_dir, opts.launcher_bios_cache_filename, "bios.cfg").string();
        spec.cache_filename = cache_path.c_str();
        spec.expected_size  = gba::GbaBios::kSize;
        spec.expected_sha1  = args.bios_sha1.empty()
                                ? gba::GbaBios::kExpectedSha1
                                : args.bios_sha1.c_str();
        spec.expected_crc32 = args.bios_crc32;
        spec.allow_dialog   = require_bios_image;
        AssetResult r;
        if (require_bios_image || !args.bios_from_cli) {
            r = resolve_asset(args.bios, spec, argv[0]);
        } else if (!args.bios.empty()) {
            r = validate_asset_path(args.bios, spec);
        }
        if (!r.ok && (require_bios_image || !r.error.empty())) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] BIOS resolution failed: %s\n",
                         r.error.c_str());
            return 1;
        }
        args.bios = r.path;
        // Preserve the picker policy for noncanonical BIOS dumps. A native
        // session with no dump has no image to load or pass to the overlay loader.
        if (r.ok && !bios.load_from_bytes(r.bytes.data(), r.bytes.size(), std::string{}, &err)) {
            std::fprintf(stderr, "[gbarecomp:runtime] %s\n", err.c_str());
            return 1;
        }
    }

    // Resolve ROM the same way. The per-game TOML supplies the
    // expected hash + (optionally) CRC32 — both come pre-filled via
    // load_config.
    if (args.rom_sha1.empty()) {
        std::fprintf(stderr,
                     "[gbarecomp:runtime] missing expected ROM SHA-1; "
                     "refusing to launch (per-game TOML must set "
                     "[rom].sha1)\n");
        return 1;
    }
    {
        AssetSpec spec;
        spec.display_name   = args.game_short_name.empty()
                                ? "game ROM" : args.game_short_name.c_str();
        spec.dialog_filter  = "GBA ROM (*.gba;*.GBA)\0*.gba;*.GBA\0"
                              "All Files (*.*)\0*.*\0";
        spec.dialog_title   = "Select the game ROM (.gba)";
        const auto cache_path = player_config_file(
            player_dir, opts.launcher_rom_cache_filename, "rom.cfg").string();
        spec.cache_filename = cache_path.c_str();
        spec.expected_size  = 0;  // GBA ROMs vary in size; SHA-1 covers it
        spec.expected_sha1  = args.rom_sha1.c_str();
        spec.allow_rom_archives = opts.enable_rom_archives;
        spec.expected_crc32 = args.rom_crc32;
        auto r = resolve_asset(args.rom, spec, argv[0]);
        if (!r.ok) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] ROM resolution failed: %s\n",
                         r.error.c_str());
            return 1;
        }
        args.rom = r.path;
        resolved_rom_bytes = std::move(r.bytes);
        resolved_rom_sha1 = std::move(r.sha1_hex);
    }

    if (!netplay && !args.steps_set && !args.frames_set && args.tcp_port <= 0) {
        // Auto-window when nothing was specified and SDL is built in.
        if (!args.window_set && HostWindow::is_available()) {
            args.window = true;
            args.quiet = true;
        }
        // Headless fallback: one frame is enough to validate the runtime
        // came up. Explicit --window runs stay open-ended (let the user
        // close the window), as does diagnostic playback (it ends with the
        // recording).
        if (!args.window && args.replay_diagnostic.empty()) {
            args.frames = 1;
            args.frames_set = true;
        }
    }
    std::vector<uint8_t> rom = std::move(resolved_rom_bytes);
    if (rom.size() < 0xC0 || rom.size() > kMaxRomSize) {
        std::fprintf(stderr,
                     "[gbarecomp:runtime] invalid ROM size: %zu bytes\n",
                     rom.size());
        return 1;
    }
    std::string rom_sha1 = lower_ascii(resolved_rom_sha1);
    if (rom_sha1 != lower_ascii(args.rom_sha1)) {
        std::fprintf(stderr,
                     "[gbarecomp:runtime] ROM SHA-1 mismatch: got %s expected %s\n",
                     rom_sha1.c_str(), args.rom_sha1.c_str());
        return 1;
    }

    if (opts.mod_native_program_count && opts.builtin_rom_sha1 &&
        rom_sha1 != lower_ascii(opts.builtin_rom_sha1)) {
        std::fprintf(stderr,
            "[gbarecomp:runtime] compiled mod profiles require the original cartridge; "
            "select the exact patch in Mods instead of overriding its ROM identity\n");
        return 1;
    }
    gba::RomHeader header = gba::parse_rom(rom.data(), rom.size());
    if (!header.ok) {
        std::fprintf(stderr, "[gbarecomp:runtime] invalid ROM header: %s\n",
                     header.error.c_str());
        return 1;
    }

    const auto bind_native_guard_source = [](const std::vector<uint8_t>& source) {
        // Hash the actual verified input at cold load, then retain an owned
        // immutable guard spans outside every writable cartridge/RAM view.
        const auto identity = gba::sha1(source.data(), source.size()).hex();
        if (runtime_bind_native_ram_image(source.data(), static_cast<uint32_t>(source.size()),
                                          identity.c_str())) return true;
        std::fprintf(stderr, "[gbarecomp:runtime] some compiled RAM guards are unbound; guarded functions use the counted fallback\n");
        return false;
    };
    // Netplay returns below, so its immutable original baseline is bound here
    // too. Ordinary data/code mods later keep this original comparison source.
    bind_native_guard_source(rom);

    if (netplay) {
        // Netplay leaves before the single-machine bring-up/reset below.
        // Audit totals are host diagnostics, never rollback state.
        self_heal_reset();
        g_runtime_compiled_guest_instructions = 0;
        try {
            if (!opts.netplay->run || !opts.builtin_rom_sha1 ||
                rom_sha1!=lower_ascii(opts.builtin_rom_sha1) ||
                bios.sha1_hex()!=gba::GbaBios::kExpectedSha1)
                throw std::runtime_error("netplay requires this build's original ROM and retail BIOS");
            GbaNetplayBoot boot;
            boot.bios=&bios; boot.rom=&rom; boot.expected_rom_sha1=opts.builtin_rom_sha1;
            boot.rom_path=args.rom; boot.bios_path=args.bios;
            boot.title=opts.builtin_game_name ? opts.builtin_game_name : "GBA";
            boot.screen=args.screen; boot.scale=args.scale; boot.fullscreen=args.fullscreen;
            boot.volume=args.volume; boot.audio_rate=args.audio_rate; boot.linear_filter=args.linear_filter;
            boot.sharp_filter=args.sharp_filter; boot.show_fps=opts.show_fps_by_default;
            boot.affine_filter=args.affine_filter;
            boot.internal_resolution=args.internal_resolution;
            if (args.frames_set) {
                if (args.frames<=0) throw std::invalid_argument("invalid netplay frame limit");
                boot.finish_tick=static_cast<std::uint32_t>(args.frames);
            }
            if (!resolve_save_configuration(header.save_type,args.save_type,args.save_size,
                    std::getenv("GBARECOMP_SAVE_TYPE"),&boot.save,&err))
                throw std::runtime_error(err);
            boot.local_save=args.save_path;
            if (boot.local_save.empty()) { boot.local_save=args.rom; boot.local_save.replace_extension(".sav"); }
            boot.config_directory = player_dir;
            return opts.netplay->run(*opts.netplay,boot);
        } catch (const std::exception& e) {
            std::fprintf(stderr,"[gbarecomp:netplay] %s\n",e.what());
            return 1;
        }
    }

    if (!args.quiet) {
        if (bios.loaded()) {
            std::printf("bios_loaded sha1=%s size=%zu\n",
                        bios.sha1_hex().c_str(), gba::GbaBios::kSize);
        }
        std::printf("rom_loaded sha1=%s size=%zu title=\"%s\" code=%s "
                    "entry=0x%08x save=%s signature=%s\n",
                    rom_sha1.c_str(), rom.size(), header.game_title.c_str(),
                    header.game_code.c_str(), header.entry_target,
                    gba::save_type_name(header.save_type),
                    header.save_signature.c_str());
    }

    const ModNativeProgramProfile* selected_native_program = nullptr;
    std::string cartridge_plan_fingerprint;
#if defined(GBARECOMP_ENABLE_MODS)
    CartridgeModState::Identity original_image_sha256{};
    if (!rmod_sha256_bytes(rom.data(), rom.size(), original_image_sha256.data())) {
        std::fprintf(stderr, "[gbarecomp:mods] cannot identify original image\n");
        return 1;
    }
    if (mods_ready) {
        if (!mod_runtime_commit(args.rom, &err)) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] cannot launch with selected "
                         "mods: %s\n", err.c_str());
            return 1;
        }
        mod_runtime_activate_plugins();
        if (opts.prepare_mod_rom_data) {
            const std::string source_sha1 = rom_sha1;
            if (!mod_rom_data_internal::prepare(opts, rom, &rom_sha1, &err,
                                                &selected_native_program,
                                                &cartridge_plan_fingerprint)) {
                std::fprintf(stderr,
                    "[gbarecomp:mods] ROM data preparation failed: %s\n",
                    err.c_str());
                return 1;
            }
            if (rom_sha1 != source_sha1) {
                std::fprintf(stderr,
                    "[gbarecomp:mods] prepared ROM data sha1=%s\n",
                    rom_sha1.c_str());
            }
            if (!cartridge_plan_fingerprint.empty())
                std::fprintf(stderr, "[gbarecomp:mods] cartridge plan=%s source=%s\n",
                    cartridge_plan_fingerprint.c_str(), source_sha1.c_str());
        }
        if (!args.internal_resolution_set && gba_mod_internal_resolution() > 0)
            args.internal_resolution = gba_mod_internal_resolution();
        // Retain catalog defaults unless the title exposes and the player
        // explicitly selects a Display view mode.
        if (mod_controls_view)
            args.resize_view = gba_mod_adaptive_view_enabled() != 0;
    }
#endif
    if (selected_native_program) {
        runtime_select_native_program(selected_native_program->program);
        // This image passed the exact prepared-native-program catalog check.
        // Freeze it before publishing any subsequent writable mod plans.
        bind_native_guard_source(rom);
        if (args.save_path.empty()) {
            auto path = std::filesystem::u8path(args.rom);
            path.replace_extension(std::string(".") + selected_native_program->save_namespace + ".sav");
            const auto utf8 = path.u8string();
            args.save_path.assign(utf8.begin(), utf8.end());
        }
        std::fprintf(stderr, "[gbarecomp:mods] compiled native program=%s save=%s\n",
            rom_sha1.c_str(), args.save_path.c_str());
    }
    // Declarative mod cheats ([[cheat]] records of enabled features). They
    // run in an offline session whose catalog committed them. Playback loads
    // the recorded catalog state and must execute the same programs at the
    // same frame boundary. Netplay never loads the catalog and returned above.
#if defined(GBARECOMP_ENABLE_MODS)
    const bool mod_cheats_active = mods_ready && !netplay &&
        mod_runtime_committed_cheat_count() > 0;
#else
    const bool mod_cheats_active = false;
#endif

    gba::GbaBus bus;
    gba::GbaPpu ppu;
#if defined(GBARECOMP_DEFERRED_HD_EXPERIMENT) && !defined(GBARECOMP_GPU_HD_EXPERIMENT)
    ppu.set_deferred_hd_rendering(true);
#endif
    if (args.internal_resolution > 1 && !opts.high_resolution_affine_provider) {
        std::fprintf(stderr, "This game has not enabled higher internal resolution.\n");
        return 1;
    }
    ppu.set_internal_resolution(args.internal_resolution, opts.high_resolution_affine_provider);
    if (bios.loaded()) bus.set_bios(&bios);
    else bus.enable_native_bios();
    bus.request_audio_shadow(args.audio_shadow);  // [audio].shadow default; env can override

    // BIOS services follow the build selection GBARECOMP_BIOS_IMPLEMENTATION:
    // HLE (default) installs the native SWI catalog and firmware IRQ/wait
    // services; LLE runs the recompiled real BIOS for every service and says so.
    // The boot-skip decision (below, after reset_recomp_cpu) reads the legacy
    // intro inputs, so resolve their environment overrides here.
    if (const char* e = std::getenv("GBARECOMP_BIOS_HLE")) {
        args.legacy_intro_hle = (e[0] && e[0] != '0') ? 1 : 0;
        std::fprintf(stderr, "[gbarecomp:runtime] GBARECOMP_BIOS_HLE no longer selects BIOS services "
            "(build selection GBARECOMP_BIOS_IMPLEMENTATION=%s); it only sets the intro default\n",
            gba::bios_hle_build_default() ? "HLE" : "LLE");
    }
    if (const char* e = std::getenv("GBARECOMP_BIOS_HLE_KEEP_INTRO"))
        args.bios_hle_keep_intro = (e[0] && e[0] != '0');
    if (const char* e = std::getenv("GBARECOMP_BIOS_SKIP_INTRO"))
        args.bios_skip_intro = (e[0] && e[0] != '0') ? 1 : 0;
#if !defined(GBARECOMP_HAVE_BIOS_RECOMP)
    if (!args.bios_hle) {
        std::fprintf(stderr,
            "[gbarecomp:runtime] the BIOS LLE build selection requires the recompiled BIOS, "
            "which this build does not link\n");
        return 1;
    }
    // Without BIOS code the intro cannot run; the HLE boot handoff is used.
    if (args.legacy_intro_hle < 0) args.legacy_intro_hle = 1;
    if (args.bios_hle_keep_intro) {
        args.bios_hle_keep_intro = false;
        if (!args.quiet) {
            std::fprintf(stderr,
                "[gbarecomp:runtime] recompiled BIOS is not linked; "
                "cannot keep the BIOS intro in HLE mode\n");
        }
    }
#endif
    if (bus.native_bios() && (args.bios_skip_intro == 0 || args.bios_hle_keep_intro)) {
        std::fprintf(stderr, "[gbarecomp:runtime] The GBA BIOS intro requires a firmware image and linked BIOS code.\n");
        return 1;
    }
    const auto bios_mode = bus.native_bios() ? gba::BiosHleMode::Native :
        (args.bios_hle ? gba::BiosHleMode::On : gba::BiosHleMode::Off);
    gba::bios_hle_set_mode(bios_mode);
    // Without a firmware image IRQ entry and the interrupt waits are native in
    // every build selection.
    gba::bios_hle_set_interrupts_enabled(args.bios_hle || bus.native_bios());
    if (!args.quiet)
        std::printf("bios_backend=%s\n",
                    gba::bios_hle_mode_name(gba::bios_hle_mode()));
    if (!args.bios_hle)
        std::fprintf(stderr, "[gbarecomp:runtime] BIOS LLE build selection "
            "(GBARECOMP_BIOS_IMPLEMENTATION=LLE): the recompiled real BIOS services every SWI and IRQ\n");
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
#if defined(__ANDROID__)
    std::printf("picture_backend=native-gpu-experimental\n");
#else
    std::printf("picture_backend=native-gpu-required\n");
#endif
#elif defined(GBARECOMP_ANDROID_LEGACY_RENDERER)
    std::printf("picture_backend=android-legacy-software-scanlines\n");
#else
    std::printf("picture_backend=LLE scanline compositor\n");
#endif
#if defined(GBARECOMP_NATIVE_MEMORY)
    std::printf("memory_backend=HLE (native ordinary RAM)\n");
#else
    std::printf("memory_backend=LLE (bus service)\n");
#endif
    if (!args.quiet) std::printf("dma_ram_backend=%s\n", gba::dma_ram_implementation());
    std::printf("hd_sampler_backend=%s\n", gba::GbaHighResolutionFrame::sampler_implementation());
    std::printf("presentation_backend=%s\n", runtime::ColorLut::upload_implementation());

    // GBARECOMP_WS_WIP is an explicit development override for exercising the
    // generic expanded renderer in games that have not advertised capability.
    // Production authorization comes only from RunOptions::max_view_width.
    // The separate Pokémon-specific Step C sidecar remains WIP-gated below.
    // Co-simulation "interp" backend select. When GBARECOMP_FORCE_INTERP is set,
    // the main loop interprets every main-thread guest instruction instead of
    // dispatching generated code (device/IRQ/BIOS/clock path unchanged). This is
    // the interp side of the recomp-vs-interp first-divergence oracle; the recomp
    // side is the same binary with the flag unset. See COSIM_ORACLE.md §1.
    g_force_interp = std::strcmp(GBARECOMP_EXECUTION_PROFILE, "lle") == 0 ? 1 : 0;
    std::fprintf(stderr, "cpu_backend=%s\n",
                 g_force_interp ? "interpreter (LLE build)"
                                : "static-recompiled");
    const bool strict_requested = GBARECOMP_QA_STOP != 0;
    if (g_force_interp && strict_requested) {
        std::fprintf(stderr,
                     "force_interp=REJECTED strict static mode requires the "
                     "generated native backend\n");
        return 1;
    }
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    std::printf("scanline_backend=native-owned-frame (GPU required)\n");
#elif defined(GBARECOMP_SCANLINE_HLE)
    std::printf("scanline_backend=tile-span compositor (selection HLE; exact pixels)\n");
#else
    std::printf("scanline_backend=LLE (per-pixel composition)\n");
#endif
    if (!args.quiet) {
        std::printf("force_interp=%s\n",
                    g_force_interp ? "ENABLED" : "DISABLED");
        if (g_force_interp)
            std::printf("force-interp: main-thread instructions interpreted "
                        "(recomp backend disabled)\n");
    }

#ifdef GBA_COSIM
    // Start the first-divergence oracle TCP server before the guest runs. The
    // checkpoint hook in runtime_tick parks the guest at cycle-stride boundaries.
    cosim_init();
#endif

    const char* ws_wip_env = std::getenv("GBARECOMP_WS_WIP");
    const bool ws_wip_enabled =
        ws_wip_env && ws_wip_env[0] && ws_wip_env[0] != '0';

#if defined(GBARECOMP_ENABLE_MODS)
    if (!opts.mod_owns_adaptive_view)
#endif
    {
        if (const char* e = std::getenv("GBARECOMP_RESIZE_VIEW"))
            args.resize_view = e[0] && e[0] != '0';
    }
    if (const char* e = std::getenv("GBARECOMP_TOUCH_EMULATION"))
        args.touch_emulation = e[0] && e[0] != '0';
    if (const char* e = std::getenv("GBARECOMP_VIEW_DENSITY"))
        args.view_density = e[0] && e[0] != '0';
    if (const char* e = std::getenv("GBARECOMP_TCP_OBSERVE")) {
        const int port = std::atoi(e);
        if (port > 0 && port <= 65535) args.tcp_observe_port = port;
    }
    if (!GBARECOMP_DEBUG_RINGS && (args.tcp_port > 0 || args.tcp_observe_port > 0)) {
        std::fprintf(stderr, "[gbarecomp:runtime] Debug TCP requires a development build.\n");
        return 1;
    }
    if (const char* e = std::getenv("GBARECOMP_VIEW_ZOOM")) {
        const float z = static_cast<float>(std::atof(e));
        if (z >= 0.25f && z <= 4.0f) args.view_zoom = z;
    }
    const bool density_view =
        args.view_density || opts.resize_view_sizing == RunOptions::ViewSizing::Density;
    bool resize_view_enabled =
        args.resize_view && opts.resize_driven_view &&
        opts.max_resize_view_width > 240 && args.window;
#if defined(GBARECOMP_RUNTIME_UI)
    RuntimeUiContext runtime_ui_context;
    runtime_ui_context.opts = &opts;
    if (opts.high_resolution_affine_provider)
        runtime_ui_context.internal_resolution = &args.internal_resolution;
    runtime_ui_context.view_mode = resize_view_enabled
        ? RECOMP_RUNTIME_UI_VIEW_ADAPTIVE
        : args.view_width > 240 ? RECOMP_RUNTIME_UI_VIEW_FIXED_16_9
                                : RECOMP_RUNTIME_UI_VIEW_NATIVE;
    // Engine extras followed by the game's own. recomp-ui keeps a pointer to
    // this array, so it must outlive the menu — hence function scope here
    // rather than inside the construction block below.
    std::vector<RecompRuntimeUiItem> runtime_ui_extras;
#endif
    if (args.resize_view && !args.quiet) {
        std::fprintf(stderr,
            "[gbarecomp:runtime] resize-driven request: capability=%s "
            "window=%s max=%u enabled=%s\n",
            opts.resize_driven_view ? "yes" : "no",
            args.window ? "yes" : "no",
            static_cast<unsigned>(opts.max_resize_view_width),
            resize_view_enabled ? "yes" : "no");
    }
    if (args.resize_view && !resize_view_enabled && !args.quiet) {
        if (!opts.resize_driven_view || opts.max_resize_view_width <= 240) {
            std::fprintf(stderr,
                "[gbarecomp:runtime] resize-driven view requested, but this "
                "game has not opted in; rendering faithful/fixed view\n");
        } else if (!args.window) {
            std::fprintf(stderr,
                "[gbarecomp:runtime] resize-driven view requires a host "
                "window; rendering the configured fixed view\n");
        }
    }

    bool extended_view_initialized = false;

    // View-area expansion (opt-in enhancement). The canonical setting is a
    // total logical width. GBARECOMP_VIEW_WIDTH overrides --view-width /
    // [video].view_width. The old GBARECOMP_WIDESCREEN=N form remains a
    // compatibility alias for 240 + 2*N. Only opted-in games can expand.
    {
        // Windowed resize-driven sessions may use --view-width to choose their
        // initial shape before live resizing takes over. Fullscreen adaptive
        // sessions start native and let the host display select the first
        // expanded width, so a saved fixed aspect cannot influence them.
        int requested_width =
            (resize_view_enabled && args.fullscreen) ? 240 : args.view_width;
        bool modern_env_valid = false;
        if (const char* e = std::getenv("GBARECOMP_VIEW_WIDTH")) {
            int n = 0;
            if (parse_int(e, &n) && n >= 240) {
                requested_width = n;
                modern_env_valid = true;
            } else if (!args.quiet) {
                std::fprintf(stderr,
                    "[gbarecomp:runtime] ignoring invalid "
                    "GBARECOMP_VIEW_WIDTH='%s' (expected >= 240)\n", e);
            }
        }
        if (!modern_env_valid) {
            if (const char* e = std::getenv("GBARECOMP_WIDESCREEN")) {
                int n = 0;
                int width = 240;
                if (parse_int(e, &n) &&
                    legacy_extra_to_view_width(n, &width)) {
                    requested_width = width;
                }
            }
        }
#if defined(GBARECOMP_ENABLE_MODS)
        if (mod_controls_view) {
            if (gba_mod_view_width() > 0)
                requested_width = gba_mod_view_width();
            else if (!gba_mod_adaptive_view_enabled())
                requested_width = 240;
        }
#endif
        const auto view_ceiling = resize_view_enabled
            ? opts.max_resize_view_width : opts.max_view_width;
        ViewGeometry geometry = resolve_view_geometry(
            requested_width, view_ceiling, ws_wip_enabled,
            gba::GbaPpu::kMaxRenderWidth);
        if (geometry.width == 240 && requested_width != 240 &&
            !ws_wip_enabled && view_ceiling <= 240 && !args.quiet) {
            std::fprintf(stderr,
                "[gbarecomp:runtime] extended view requested at %dx160, "
                "but this game has not opted in; rendering faithful 240x160\n",
                requested_width);
        } else if (geometry.width < static_cast<unsigned>(requested_width) &&
                   !args.quiet) {
            std::fprintf(stderr,
                "[gbarecomp:runtime] requested view %dx160 exceeds this "
                "game's validated maximum; clamping to %ux160\n",
                requested_width, geometry.width);
        }
        if (opts.view_geometry) opts.view_geometry(&geometry, 0, 0);
        ppu.set_view_margins(geometry.extra_left, geometry.extra_right,
                             geometry.extra_top, geometry.extra_bottom);
        args.view_width = static_cast<int>(ppu.render_width());
#if defined(GBARECOMP_RUNTIME_UI)
        runtime_ui_context.view_mode = resize_view_enabled
            ? RECOMP_RUNTIME_UI_VIEW_ADAPTIVE
            : args.view_width > 240 ? RECOMP_RUNTIME_UI_VIEW_FIXED_16_9
                                    : RECOMP_RUNTIME_UI_VIEW_NATIVE;
#endif
        g_ws_extra_left  = static_cast<unsigned>(ppu.view_extra_left());
        g_ws_extra_right = static_cast<unsigned>(ppu.view_extra_right());
        // Legacy single-margin consumers use the larger side for odd widths so
        // 241x160 cannot appear inactive merely because the left split is 0.
        g_ws_extra = std::max(g_ws_extra_left, g_ws_extra_right);
        g_ws_view_width = ppu.render_width();
        g_ws_active = ppu.view_expanded() ? 1u : 0u;
        if (ppu.view_expanded() && opts.extended_view_init) {
            opts.extended_view_init(ppu.view_extra_left(),
                                    ppu.view_extra_right());
            extended_view_initialized = true;
        }
        if (ppu.view_expanded() && !args.quiet) {
            const char* view_hint = "set --view-width 240 for the faithful view";
#if defined(GBARECOMP_ENABLE_MODS)
            if (mod_controls_view)
                view_hint = "disable the game's view mod for the faithful view";
#endif
            std::fprintf(stderr,
                "[gbarecomp:runtime] extended view ON: requested=%dx160 "
                "effective=%ux%u margins=%u/%u; %s\n",
                requested_width,
                ppu.render_width(), ppu.render_height(),
                static_cast<unsigned>(ppu.view_extra_left()),
                static_cast<unsigned>(ppu.view_extra_right()), view_hint);
        }
    }
    // Boktai's solar sensor: opt-in per game (no ROM signature exists for it).
    // Light arrives either from optional, unbound hotkeys or from the game's
    // own RunOptions::solar_provider; the engine itself does no light I/O.
    {
        const char* se = std::getenv("GBARECOMP_SOLAR");
        bus.set_solar_enabled(opts.has_solar_sensor ||
                              (se && se[0] && se[0] != '0'));
    }
    bus.set_rom(rom.data(), rom.size());
    bus.gyro().configure(opts.cartridge_gyro);
    // The MP2K audio shadow re-reads the driver's channels once per tick, at
    // the mixer's entry (SoundMainRAM), which guest code reaches through
    // dispatch. Observing only; nothing is installed when the ROM has no MP2K.
    g_runtime_observed_pc_count = static_cast<unsigned>(
        bus.audio().shadow_hook_pcs(g_runtime_observed_pcs,
                                    RUNTIME_MAX_OBSERVED_PCS));
    g_runtime_dispatch_observer = g_runtime_observed_pc_count
        ? +[](uint32_t pc, int thumb) {
              if (gba::GbaBus* b = gbarecomp::active_bus())
                  b->audio().shadow_driver_tick(pc, thumb != 0);
          }
        : nullptr;
    if (!args.quiet && bus.matrix().active()) {
        std::printf(
            "matrix_mapper=active physical_size=%zu aperture=%zu page_size=%zu\n",
            rom.size(),
            gba::GbaMatrixMemory::kApertureSize,
            gba::GbaMatrixMemory::kPageSize);
    }
    g_solar_override_step.store(kSolarNoOverride, std::memory_order_relaxed);
    g_solar_game_provider = nullptr;
    if (bus.solar().active()) {
        g_solar_game_provider = opts.solar_provider;
        bus.solar().set_provider(&solar_host_brightness);
    }

    // Resolve the save chip once, with explicit and testable precedence:
    // ROM signature -> game config -> process environment. Keep type and
    // capacity paired so an override cannot silently create a malformed save.
    SaveConfiguration save_config;
    if (!resolve_save_configuration(
            header.save_type, args.save_type, args.save_size,
            std::getenv("GBARECOMP_SAVE_TYPE"), &save_config, &err)) {
        std::fprintf(stderr, "[gbarecomp:runtime] %s\n", err.c_str());
        runtime_shutdown();
        return 1;
    }
    if (save_config.source != SaveTypeSource::Detected) {
        std::printf("save_config source=%s type=%s size=%zu "
                    "(detected=%s signature=\"%s\" @ 0x%06X)\n",
                    save_type_source_name(save_config.source),
                    gba::save_type_name(save_config.type),
                    save_config.size,
                    gba::save_type_name(header.save_type),
                    header.save_signature.c_str(),
                    header.save_signature_offset);
    }
    header.save_type = save_config.type;
    args.save_size = save_config.size;

    if (header.save_type == gba::SaveType::SRAM) {
        std::size_t sram_bytes = args.save_size ? args.save_size : (32 * 1024);
        bus.save().configure_sram(sram_bytes);

        if (args.save_path.empty()) {
            std::filesystem::path save_path(args.rom);
            save_path.replace_extension(".sav");
            args.save_path = save_path.string();
        }

        std::error_code ec;
        if (!args.save_path.empty() &&
            std::filesystem::exists(args.save_path, ec)) {
            std::vector<uint8_t> save_bytes;
            if (!read_file(args.save_path, &save_bytes, &err)) {
                std::fprintf(stderr, "[gbarecomp:runtime] %s\n", err.c_str());
                return 1;
            }
            if (save_bytes.size() > bus.save().sram_size()) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] save file too large: %s "
                             "(%zu bytes, SRAM is %zu bytes)\n",
                             args.save_path.c_str(), save_bytes.size(),
                             bus.save().sram_size());
                return 1;
            }
            if (!bus.save().load_sram_bytes(save_bytes.data(),
                                            save_bytes.size())) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] failed to load SRAM save %s\n",
                             args.save_path.c_str());
                return 1;
            }
            if (!args.quiet) {
                std::printf("save_loaded path=\"%s\" size=%zu/%zu\n",
                            args.save_path.c_str(), save_bytes.size(),
                            bus.save().sram_size());
            }
        }
    } else if (header.save_type == gba::SaveType::EEPROM) {
        std::size_t eeprom_bytes = args.save_size ? args.save_size : (8 * 1024);
        bus.save().configure_eeprom(eeprom_bytes);

        if (args.save_path.empty()) {
            std::filesystem::path save_path(args.rom);
            save_path.replace_extension(".sav");
            args.save_path = save_path.string();
        }

        std::error_code ec;
        if (!args.save_path.empty() &&
            std::filesystem::exists(args.save_path, ec)) {
            std::vector<uint8_t> save_bytes;
            if (!read_file(args.save_path, &save_bytes, &err)) {
                std::fprintf(stderr, "[gbarecomp:runtime] %s\n", err.c_str());
                return 1;
            }
            // A 64 Kbit-sized file against a 4 Kbit config is not rejected:
            // start the part at the file's size so no byte is dropped, and let
            // the game's own requests settle the part
            // (GbaSave::eeprom_observe_request_length). Files written while a
            // title was configured with the wrong part are 8 KB.
            if (save_bytes.size() == 8u * 1024u &&
                bus.save().eeprom_size() < save_bytes.size()) {
                bus.save().configure_eeprom(save_bytes.size());
            }
            if (save_bytes.size() > bus.save().eeprom_size()) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] save file too large: %s "
                             "(%zu bytes, EEPROM is %zu bytes)\n",
                             args.save_path.c_str(), save_bytes.size(),
                             bus.save().eeprom_size());
                return 1;
            }
            if (!bus.save().load_eeprom_bytes(save_bytes.data(),
                                              save_bytes.size())) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] failed to load EEPROM save "
                             "%s\n", args.save_path.c_str());
                return 1;
            }
            if (!args.quiet) {
                std::printf("save_loaded path=\"%s\" size=%zu/%zu\n",
                            args.save_path.c_str(), save_bytes.size(),
                            bus.save().eeprom_size());
            }
        }
    } else if (header.save_type == gba::SaveType::Flash1M ||
               header.save_type == gba::SaveType::Flash512) {
        // FLASH (every pret Gen3 game). Without this, IdentifyFlash fails,
        // gFlashMemoryPresent stays FALSE and AgbMain's
        // `SetMainCallback2(NULL)` gate blanks the screen — the game never
        // boots past the copyright screen.
        std::size_t flash_bytes =
            (header.save_type == gba::SaveType::Flash1M) ? 0x20000u : 0x10000u;
        if (args.save_size) flash_bytes = args.save_size;
        bus.save().configure_flash(flash_bytes);

        if (args.save_path.empty()) {
            std::filesystem::path save_path(args.rom);
            save_path.replace_extension(".sav");
            args.save_path = save_path.string();
        }

        std::error_code ec;
        if (!args.save_path.empty() &&
            std::filesystem::exists(args.save_path, ec)) {
            std::vector<uint8_t> save_bytes;
            if (!read_file(args.save_path, &save_bytes, &err)) {
                std::fprintf(stderr, "[gbarecomp:runtime] %s\n", err.c_str());
                return 1;
            }
            if (save_bytes.size() > bus.save().flash_size()) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] save file too large: %s "
                             "(%zu bytes, flash is %zu bytes)\n",
                             args.save_path.c_str(), save_bytes.size(),
                             bus.save().flash_size());
                return 1;
            }
            if (!bus.save().load_flash_bytes(save_bytes.data(),
                                             save_bytes.size())) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] failed to load flash save "
                             "%s\n", args.save_path.c_str());
                return 1;
            }
            if (!args.quiet) {
                std::printf("save_loaded path=\"%s\" size=%zu/%zu\n",
                            args.save_path.c_str(), save_bytes.size(),
                            bus.save().flash_size());
            }
        }
    }
    bus.io().set_ppu(&ppu);
    bus.io().set_bus(&bus);

    // Clean = nothing to write (no save chip / not dirty); callers that only
    // care about success compare against Failed.
    enum class SaveFlush { Clean, Written, Failed };
#if defined(GBARECOMP_ENABLE_MODS)
    bool backup_pending = mods_ready && !netplay;
#endif
    auto flush_save = [&]() -> SaveFlush {
        const bool has_save =
            bus.save().sram_enabled() || bus.save().eeprom_enabled() ||
            bus.save().flash_enabled();
        if (!has_save || args.save_path.empty() || !bus.save().dirty()) {
            return SaveFlush::Clean;
        }
        std::vector<uint8_t> save_bytes = bus.save().sram_enabled()
            ? bus.save().sram_bytes()
            : (bus.save().flash_enabled() ? bus.save().flash_bytes()
                                          : bus.save().eeprom_bytes());
        // Atomic write: write a sibling temp file, then rename it over the
        // target. A crash / kill mid-write can then only ever lose the temp
        // file — the real save file is either the previous complete state or
        // the new complete state, never a torn/half-written mix. This matters
        // because we now flush periodically during play (see the loop), not
        // just once on exit.
        // A save that shrinks (an 8 KB EEPROM file once the game showed a
        // 4 Kbit part) never replaces the only copy of the larger file: the
        // first such flush keeps it beside the save.
        {
            std::error_code size_ec;
            const auto on_disk = std::filesystem::file_size(args.save_path, size_ec);
            const std::string bak = args.save_path + ".prev-size.bak";
            if (!size_ec && on_disk > save_bytes.size() &&
                !std::filesystem::exists(bak, size_ec)) {
                std::filesystem::copy_file(args.save_path, bak, size_ec);
                if (size_ec) {
                    std::fprintf(stderr, "[gbarecomp:runtime] save not written: "
                                 "could not back up %s before shrinking it (%s)\n",
                                 args.save_path.c_str(), size_ec.message().c_str());
                    return SaveFlush::Failed;
                }
            }
        }
#if defined(GBARECOMP_ENABLE_MODS)
        if (backup_pending && mod_runtime_save_backup()) {
            namespace fs = std::filesystem;
            const auto source = fs::u8path(args.save_path);
            auto backup = source;
            backup += ".bak";
            std::error_code ec;
            const bool existing = fs::exists(backup, ec);
            if (!ec && existing && !fs::is_regular_file(backup, ec))
                ec = std::make_error_code(std::errc::invalid_argument);
            if (!ec && !existing && fs::exists(source, ec))
                fs::copy_file(source, backup, fs::copy_options::none, ec);
            if (ec) {
                std::fprintf(stderr, "Cannot protect the original save. Save not written: %s\n",
                             ec.message().c_str());
                return SaveFlush::Failed;
            }
            backup_pending = false;
        }
#endif
        const std::string tmp = args.save_path + ".tmp";
        if (!write_file(tmp, save_bytes, &err)) {
            std::fprintf(stderr, "[gbarecomp:runtime] %s\n", err.c_str());
            return SaveFlush::Failed;
        }
        std::string replace_err;
        if (!gbarecomp::debug::replace_file_preserving(tmp, args.save_path,
                                                       &replace_err)) {
            std::fprintf(stderr, "[gbarecomp:runtime] save %s\n",
                         replace_err.c_str());
            return SaveFlush::Failed;
        }
        bus.save().clear_dirty();
        if (!args.quiet) {
            std::printf("save_flushed path=\"%s\" size=%zu\n",
                        args.save_path.c_str(), save_bytes.size());
            std::fflush(stdout);  // mid-session event; wasm stdout is fully buffered
        }
        return SaveFlush::Written;
    };

    set_active_bus(&bus);
    set_active_ppu(&ppu);
    runtime_init(&bus);
    reset_recomp_cpu();
    self_heal_reset();  // fresh coverage tally for this machine bring-up
    g_runtime_compiled_guest_instructions = 0;
    struct CoverageReport {
        const gba::GbaBus& bus;
        ~CoverageReport() {
            report_execution_coverage(bus.mp2k_native_audit(), std::uncaught_exceptions() == 0);
        }
    } coverage{bus};

    // Skip the BIOS intro. On a fresh boot (never when resuming a savestate),
    // synthesize the post-boot handoff state and jump to the cart entry instead
    // of running the recompiled boot ROM. The recompiled BIOS stays linked for
    // IRQ dispatch (vector 0x18) + SWI fallback either way.
    //
    // The intro skip is independent of the SWI backend: bios_hle_boot_skip()
    // only synthesizes the post-boot handoff state. `skip_intro` names that
    // directly, so a game can drop the boot logo/chime for launch convenience
    // while keeping pure LLE SWI servicing. Unset (-1) reproduces the original
    // coupling exactly, so existing configs are untouched.
    const bool skip_default = args.legacy_intro_hle == 1 && !args.bios_hle_keep_intro;
    const bool skip_requested = args.bios_skip_intro < 0
                                    ? skip_default
                                    : (args.bios_skip_intro != 0);
    const bool boot_skip = (bus.native_bios() || skip_requested) && args.load_state.empty();
    // Native BIOS services wait for the firmware's cartridge handoff when the
    // intro plays (the intro keeps running the firmware's own services).
    g_bios_cart_started = (boot_skip || !args.load_state.empty()) ? 1u : 0u;
    if (boot_skip) gba::bios_hle_boot_skip(0x08000000u);
    if (!args.quiet && args.load_state.empty())
        std::printf("bios_boot=%s (%s)\n",
                    args.bios_hle ? "HLE" : "LLE",
                    boot_skip ? "intro skipped" : "real intro");
    // Stamp the persisted miss/coverage logs with the game's identity so they
    // are never ambiguous about their source (and so per-game default
    // filenames don't clobber each other).
    gbarecomp::self_heal_set_program_identity(
        header.game_title.c_str(), header.game_code.c_str(), rom_sha1.c_str());
    // Where the miss proposal + coverage summary persist. Per-game default
    // filenames (overridable by env) so concurrent / serial runs of different
    // games don't clobber each other's miss logs — the cause of "which game is
    // this frag from?" ambiguity. Tag = sanitized 4-char game code (e.g.
    // BPEE), falling back to "unknown". Named here, at startup, so the files
    // are kept current all session and survive an abort or a killed process,
    // not only a clean exit.
    std::string self_heal_frag_path, self_heal_cov_path;
    {
        std::string tag;
        for (char c : header.game_code)
            if (std::isalnum(static_cast<unsigned char>(c))) tag += c;
        if (tag.empty()) tag = "unknown";
        const char* frag = std::getenv("GBARECOMP_MISS_FRAG");
        const char* cov = std::getenv("GBARECOMP_COVERAGE_JSON");
        self_heal_frag_path =
            frag ? frag : "recomp_master_misses_" + tag + ".toml.frag";
        self_heal_cov_path = cov ? cov : "recomp_coverage_" + tag + ".json";
    }
    gbarecomp::self_heal_set_persist_paths(self_heal_frag_path.c_str(),
                                           self_heal_cov_path.c_str());
    // Stage-2 self-heal: wire the on-the-fly recompiler (gated behind
    // GBARECOMP_SELFHEAL_RECOMPILE; no-op + a clear banner when off). The cache
    // is keyed by the cart SHA-1 so a different ROM gets a fresh DLL set; the
    // BIOS snapshot is the immutable code image for BIOS-region heals.
    gbarecomp::overlay_loader_init("recomp_cache", rom_sha1, bus.bios());

    // Widescreen Step B tilemap-provenance probe (debug-only; no-op unless
    // GBARECOMP_WS_PROBE_DRAWMETATILE is set). Installs the function-entry hook
    // so the owner ring tracks DrawMetatileAt continuously from boot.
    ws_provenance_init_from_env();
    // Step C margin sidecar — gated by the WIP kill-switch (force-disabled unless
    // GBARECOMP_WS_WIP=1) so the shipped build never arms the broken margin path.
    if (ws_wip_enabled) ws_sidecar_init_from_env();

    // ── Recompiler exec gate ──────────────────────────────────────
    //
    // The runtime is recompiler-driven (PRINCIPLES.md "Interpreter
    // is informative, never load-bearing"). step_once() calls
    // runtime_dispatch(PC) for whatever the recompiled CPU's PC
    // currently is. Today this fails immediately because:
    //   - BIOS code is not yet recompiled (no entry in the dispatch
    //     table for PC=0x00000000) → runtime_dispatch_miss aborts.
    //   - Cart code IS in the dispatch table, but every IrOp lowers
    //     to runtime_unimplemented_op pending Phase C codegen.
    // Either way the runtime aborts with a clear message naming the
    // gap. That abort is the gate; do NOT route to the interpreter.
    uint64_t taken = 0;
    uint64_t cycles_elapsed = 0;
    uint32_t last_step_cycles = 0;
    uint64_t vblank_count = 0;
    uint64_t vblank_irqs_raised = 0;
    uint64_t irq_entries = 0;
    uint64_t halt_steps = 0;
    uint64_t swi_entries = 0;
    int frames_presented = 0;
    bool host_quit = false;
    bool mod_cheat_failed = false;
    // Pause hotkey (config.ini [KeyMap] Pause, default Shift+P): while set,
    // the run loop stops stepping the guest but keeps pumping input and
    // re-presenting the last frame.
    bool host_paused = args.start_paused;
    // Windowed debugger control uses the normal host pause loop, keeping SDL
    // events, rendering and queued snapshots responsive while the guest stops.

    auto pump_idle = [&](uint32_t max_cycles) -> uint32_t {
        uint32_t chunk = ppu.cycles_until_next_event();
        uint32_t until_timer = bus.io().cycles_until_next_timer_event();
        uint32_t until_sample = bus.audio().cycles_until_next_shared_event();
        if (until_timer < chunk) chunk = until_timer;
        if (until_sample < chunk) chunk = until_sample;
        if (chunk == 0 || chunk == 0xFFFFFFFFu) chunk = 1;
        if (chunk > max_cycles) chunk = max_cycles;
        runtime_tick(chunk);
        cycles_elapsed += chunk;
        last_step_cycles += chunk;
        return chunk;
    };

    auto sync_frame_counter = [&]() {
        vblank_count = ppu.frame_count();
    };

    // Emitted once at shutdown on every exit path: the self-heal coverage
    // banner (+ reviewed TOML proposal) and, when GBARECOMP_FP_SAVE names a
    // path, a dump of the always-on per-instruction fingerprint ring. The fp
    // ring records from machine reset (no arm-then-run gap), so this is a
    // pure query of recorded history — two builds run identically diff
    // bit-for-bit on these files. (Arm with GBARECOMP_INSN_TRACE=1.)
    // The proposal / coverage paths were named at startup (see
    // self_heal_set_persist_paths); this is their final "exit" rewrite.
    auto emit_exit_diagnostics = [&]() {
        gbarecomp::self_heal_write_report(self_heal_frag_path.c_str());
        // Machine-readable coverage summary for the build loop / CI (written
        // every exit, FULLY_STATIC included). Override path with env.
        gbarecomp::self_heal_write_coverage_json(self_heal_cov_path.c_str());
        if (const char* fp = std::getenv("GBARECOMP_FP_SAVE")) {
            uint32_t n = runtime_fp_save_file(fp);
            std::printf("fp_ring_saved path=\"%s\" records=%u\n", fp, n);
        }
        if (const char* il = std::getenv("GBARECOMP_IRQ_LOG")) {
            uint32_t n = runtime_irq_log_save_file(il);
            std::printf("irq_log_saved path=\"%s\" records=%u\n", il, n);
        }
        if (const char* sl = std::getenv("GBARECOMP_SWI_LOG")) {
            uint32_t n = runtime_swi_log_save_file(sl);
            std::printf("swi_log_saved path=\"%s\" records=%u\n", sl, n);
        }
        if (const char* iw = std::getenv("GBARECOMP_IWRAM_DUMP")) {
            std::ofstream dump(iw, std::ios::binary | std::ios::trunc);
            dump.write(reinterpret_cast<const char*>(bus.iwram_ptr()),
                       32 * 1024);
            if (dump) {
                std::printf("iwram_dump_saved path=\"%s\" bytes=32768\n", iw);
            } else {
                std::fprintf(stderr,
                    "[gbarecomp:runtime] could not write IWRAM dump \"%s\"\n",
                    iw);
            }
        }
    };

    auto step_once = [&]() -> bool {
        if (mod_cheat_failed) return false;
        last_step_cycles = 0;
        // Game-thread-only: fold any worker-finished native overlays into the
        // dispatch table so the next runtime_dispatch can use them. Cheap when
        // idle (a single atomic load); see overlay_loader.cpp.
        gbarecomp::overlay_drain_ready();
        if (bus.io().halted()) {
            ++halt_steps;
            uint32_t idle_budget = gba::GbaPpu::kCyclesPerFrame;
            while (bus.io().halted() && idle_budget != 0) {
                uint32_t chunk = pump_idle(idle_budget);
                idle_budget -= chunk;
            }
            ++taken;
            sync_frame_counter();
            return true;
        }

        // Co-simulation "interp" backend: interpret one guest instruction rather
        // than dispatching generated code. Reuses runtime_tick/runtime_swi so the
        // device/IRQ/BIOS/clock path is identical to the recomp backend; only
        // main-thread instruction execution differs. See COSIM_ORACLE.md §1.
        const uint32_t step_pc = g_cpu.R[15] & ~1u;
        const int step_thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0;
        if (g_force_interp ||
            (g_runtime_force_interp_hook &&
             g_runtime_force_interp_hook(step_pc, step_thumb))) {
            runtime_force_interp_step();
        } else {
            runtime_dispatch(g_cpu.R[15]);
        }
        ++taken;
        sync_frame_counter();
        return !mod_cheat_failed;
    };
    // Advance until the PPU reaches the next VBlank-start (scanline
    // 159->160), NOT the scanline wrap (227->0). The interpreter oracle
    // (tools/bios_smoke step_one_frame) and mGBA (runFrame) both return at
    // VBlank-start; keying off ppu.frame_count() (which increments at the
    // wrap) parked the recomp ~68 scanlines / one frame of game-logic later
    // than the oracles, so memory diffed at the same step index showed a
    // spurious "recomp is a frame ahead". g_runtime_vblank_starts counts
    // VBlank-start events; stopping on its increment puts the recomp at the
    // same PPU phase as both oracles. See runtime_bus_bridge.cpp.
    auto step_frame = [&]() -> bool {
        uint64_t start_vbl = g_runtime_vblank_starts;
        constexpr uint64_t kMaxDispatchesPerFrame = 2'000'000ull;
        for (uint64_t i = 0; i < kMaxDispatchesPerFrame; ++i) {
            if (!step_once()) return false;
            if (g_runtime_vblank_starts != start_vbl) return true;
        }
        return false;
    };

    // ── Save-state hooks ───────────────────────────────────────────
    // Only ever invoked at a clean dispatch boundary: TCP commands run
    // between step calls, and the host-window hotkey is sampled at the
    // top of a loop iteration (never mid-runtime_dispatch). See
    // src/debug/snapshot.h for why that boundary is the only safe one.
    auto make_snapshot_ctx = [&]() {
        debug::SnapshotContext sc;
        sc.bus            = &bus;
        sc.ppu            = &ppu;
        sc.rom_sha1       = rom_sha1.c_str();
        sc.taken          = &taken;
        sc.cycles_elapsed = &cycles_elapsed;
        sc.vblank_count   = &vblank_count;
        sc.mod_state      = &debug::global_mod_state_registry();
        return sc;
    };
    auto do_savestate_save = [&](const std::string& path,
                                 std::string& e) -> bool {
        return debug::save_state(path.c_str(), make_snapshot_ctx(), &e);
    };
    auto do_savestate_load = [&](const std::string& path,
                                 std::string& e) -> bool {
        if (!debug::load_state(path.c_str(), make_snapshot_ctx(), &e)) {
            return false;
        }
        // Overlay cursors and active delivery are host state, not emulated
        // state. Discard them so a pre-load cue cannot continue over the
        // restored world, but retain the stream capability: loading does not
        // rerun plugin activation, and the restored event must be able to
        // explicitly restart its already-registered source. The host bridge
        // observes the state epoch before accepting the next producer block.
        gba_mod_audio_on_savestate_load();
        // KEYINPUT reflects the live controller, never the instant the state
        // was saved: re-latch the host keys over the restored register.
        bus.io().set_keyinput(bus.io().host_keyinput());
        sync_frame_counter();  // realign vblank_count with restored PPU
        // Re-origin the fingerprint cycle clock + ring at the load point so the
        // recomp and interp oracle share a cycle origin for diff_cycle_trace.py.
        // (The snapshot's absolute cycle count is irrelevant; we diff relative to
        // the load. The interp re-origins its own cycles_elapsed identically.)
        g_runtime_cycles = 0;
        runtime_fp_reset();
        ++g_runtime_state_epoch;
        bus.audio().discard_playback();
        return true;
    };
    auto do_savestate_save_bytes = [&](std::vector<uint8_t>& bytes,
                                       std::string& e) -> bool {
        return debug::save_state_bytes(&bytes, make_snapshot_ctx(), &e);
    };
    auto do_savestate_load_bytes = [&](const std::vector<uint8_t>& bytes,
                                       std::string& e) -> bool {
        if (!debug::load_state_bytes(bytes.data(), bytes.size(),
                                     make_snapshot_ctx(), &e)) {
            return false;
        }
        bus.io().set_keyinput(bus.io().host_keyinput());  // see do_savestate_load
        sync_frame_counter();
        g_runtime_cycles = 0;
        runtime_fp_reset();
        ++g_runtime_state_epoch;
        bus.audio().discard_playback();
        return true;
    };

    // ── Differential-oracle WRAM trace (gbaref/snesref/mdref method) ──
    // GBARECOMP_WRAM_TRACE=path emits one JSONL record per changed work-RAM byte
    // per frame — the SAME shape gbaref (the libretro GBA reference) writes — so
    // oracle/ref_diff.py can diff the recompiled run against a known-good core
    // WITHOUT savestate alignment or scripted boot (diff by value/order, not
    // frame). Defined BEFORE the TCP block so it fires in ALL drive modes — TCP
    // (each step), windowed play, and headless — at full region parity. The
    // interpreter (bios_smoke) shares src/gba/* device models with this runtime
    // so it can't arbitrate device/bus bugs — gbaref can. Range-limit with
    // GBARECOMP_WRAM_TRACE_LO/_HI (GBA absolute addresses).
    std::FILE* wram_trace_log = nullptr;
    uint32_t wram_trace_lo = 0x00000000u, wram_trace_hi = 0xFFFFFFFFu;
    bool wram_trace_primed = false;
    uint64_t wram_trace_frame = 0;
    uint64_t wram_last_traced = ppu.frame_count();
    // Full-parity region set: every WRITABLE GBA region mGBA exposes via its
    // libretro memory map, so gbaref and this trace cover the same address space
    // (BIOS/ROM are const — skipped). base, host ptr, length, prev-frame shadow.
    struct TraceRegion { uint32_t base; const uint8_t* ptr; std::size_t len;
                         std::vector<uint8_t> prev; };
    std::vector<TraceRegion> wram_regions;
    if (const char* wp = std::getenv("GBARECOMP_WRAM_TRACE")) {
        wram_trace_log = std::fopen(wp[0] ? wp : "gbarecomp_trace.jsonl", "w");
        if (const char* lo = std::getenv("GBARECOMP_WRAM_TRACE_LO"))
            wram_trace_lo = static_cast<uint32_t>(std::strtoul(lo, nullptr, 0));
        if (const char* hi = std::getenv("GBARECOMP_WRAM_TRACE_HI"))
            wram_trace_hi = static_cast<uint32_t>(std::strtoul(hi, nullptr, 0));
        auto reg = [&](uint32_t base, const uint8_t* ptr, std::size_t len) {
            // Only materialize regions overlapping [lo,hi] to keep traces small.
            if (base > wram_trace_hi || base + len <= wram_trace_lo) return;
            wram_regions.push_back({base, ptr, len, std::vector<uint8_t>(len, 0)});
        };
        reg(0x02000000u, bus.ewram_ptr(),   256 * 1024);
        reg(0x03000000u, bus.iwram_ptr(),    32 * 1024);
        reg(0x04000000u, bus.io().raw(),     gba::GbaIo::kIoSize);
        reg(0x05000000u, bus.pal_ptr(),       1 * 1024);
        reg(0x06000000u, bus.vram_read_view().data(), 96 * 1024);
        reg(0x07000000u, bus.oam_ptr(),       1 * 1024);
    }
    auto wram_trace_tick = [&]() {
        if (!wram_trace_log) return;
        for (auto& rg : wram_regions) {
            for (std::size_t i = 0; i < rg.len; ++i) {
                uint8_t v = rg.ptr[i];
                if (v != rg.prev[i]) {
                    uint32_t a = rg.base + static_cast<uint32_t>(i);
                    if (wram_trace_primed && a >= wram_trace_lo && a <= wram_trace_hi)
                        std::fprintf(wram_trace_log,
                            "{\"f\":%llu,\"adr\":\"0x%08x\",\"old\":\"0x%02x\","
                            "\"val\":\"0x%02x\"}\n",
                            static_cast<unsigned long long>(wram_trace_frame),
                            a, rg.prev[i], v);
                    rg.prev[i] = v;
                }
            }
        }
        wram_trace_primed = true;
        ++wram_trace_frame;
        // Flush every frame: when the bug HANGS, no further frame presents, so
        // the process is killed — the last pre-hang frame must already be on disk.
        std::fflush(wram_trace_log);
    };

    // Install presentation policy before either execution path starts. TCP
    // stepping must exercise the same frame callback as normal/windowed play.
    auto publish_extended_view_frame = [&]() {
        if (!opts.extended_view_frame) return;
        ExtendedViewFrameInfo info{};
        info.frame_count = ppu.frame_count();
        info.state_epoch = g_runtime_state_epoch;
        info.view_width = ppu.render_width();
        info.extra_left = ppu.view_extra_left();
        info.extra_right = ppu.view_extra_right();
        info.view_height = ppu.render_height();
        info.extra_top = ppu.view_extra_top();
        info.extra_bottom = ppu.view_extra_bottom();
        info.io = bus.io().raw();
        info.io_size = gba::GbaIo::kIoSize;
        opts.extended_view_frame(&info);
    };
    // Validation-only constant writes (GameShark-style), applied at every
    // frame start: GBARECOMP_CHEATS="ADDR:BITS:VALUE;..." in hex, e.g.
    // "02001234:8:20;03000A10:16:FFFF". RAM only; never part of normal play,
    // and diagnostic replay capture is disabled while any cheat is active.
    struct Cheat { uint8_t* ptr; unsigned bytes; uint32_t value; };
    std::vector<Cheat> cheats;
    if (const char* spec = std::getenv("GBARECOMP_CHEATS"); spec && *spec) {
        std::string text(spec);
        std::size_t start = 0;
        while (start < text.size()) {
            const std::size_t end = text.find(';', start);
            const std::string item = text.substr(start, end == std::string::npos
                                                            ? std::string::npos : end - start);
            unsigned long addr = 0, bits = 0, value = 0;
            if (std::sscanf(item.c_str(), "%lx:%lu:%lx", &addr, &bits, &value) == 3 &&
                (bits == 8 || bits == 16 || bits == 32)) {
                const unsigned bytes = static_cast<unsigned>(bits / 8);
                uint8_t* ptr = nullptr;
                if (addr >= 0x02000000u && addr + bytes <= 0x02040000u)
                    ptr = bus.ewram_ptr() + (addr - 0x02000000u);
                else if (addr >= 0x03000000u && addr + bytes <= 0x03008000u)
                    ptr = bus.iwram_ptr() + (addr - 0x03000000u);
                if (ptr) cheats.push_back({ptr, bytes, static_cast<uint32_t>(value)});
                else std::fprintf(stderr, "[gbarecomp:runtime] cheat outside RAM ignored: %s\n",
                                  item.c_str());
            } else if (!item.empty()) {
                std::fprintf(stderr, "[gbarecomp:runtime] invalid cheat ignored: %s\n",
                             item.c_str());
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
        std::fprintf(stderr, "[gbarecomp:runtime] cheats=ENABLED count=%zu "
                             "(validation only)\n", cheats.size());
    }
    // Ordinary memory uses the bus. Cartridge programs stage all image/RAM
    // effects together, then publish through the guarded mod transaction.
    codebreaker::Memory mod_cheat_memory;
    mod_cheat_memory.ctx = &bus;
    mod_cheat_memory.read16 = [](void* c, uint32_t a) {
        return static_cast<gba::GbaBus*>(c)->read16(a);
    };
    mod_cheat_memory.write8 = [](void* c, uint32_t a, uint8_t v) {
        static_cast<gba::GbaBus*>(c)->write8(a, v);
    };
    mod_cheat_memory.write16 = [](void* c, uint32_t a, uint16_t v) {
        static_cast<gba::GbaBus*>(c)->write16(a, v);
    };
    std::atomic<uint64_t> mod_cheat_frames{0};
#if defined(GBARECOMP_ENABLE_MODS)
    codebreaker::FrameMemory mod_frame_memory;
    auto mod_programs = mod_runtime_committed_cheat_programs();
    const bool cartridge_cheats = mod_cheats_active && std::any_of(
        mod_programs.begin(), mod_programs.end(), [](const auto& p) {
            return codebreaker::FrameMemory::uses_cartridge(p.program);
        });
    if (cartridge_cheats && !mod_frame_memory.initialize(std::move(mod_programs),
            mod_cheat_memory, rom, runtime_native_image_dependencies(),
            opts.mod_game_id, original_image_sha256, &err)) {
        std::fprintf(stderr, "[gbarecomp:mods] cannot bind cheat memory: %s\n", err.c_str());
        gbarecomp::overlay_loader_shutdown(); runtime_shutdown(); return 1;
    }
    if (!mod_frame_memory.bind_snapshots(&err)) {
        std::fprintf(stderr, "[gbarecomp:mods] cannot bind cheat save/load: %s\n", err.c_str());
        gbarecomp::overlay_loader_shutdown(); runtime_shutdown(); return 1;
    }
    if (cartridge_cheats)
        std::fprintf(stderr, "[gbarecomp:mods] guarded cheat plan=%s\n",
                     mod_frame_memory.plan_fingerprint().c_str());
    if (mod_cheats_active) {
        std::string names;
        for (const std::string& name : mod_runtime_committed_cheat_names())
            names += (names.empty() ? "" : ", ") + name;
        std::fprintf(stderr, "[gbarecomp:runtime] mod cheats ENABLED count=%zu: %s\n",
                     mod_runtime_committed_cheat_count(), names.c_str());
    }
#endif
    if (opts.extended_view_frame || !cheats.empty() || mod_cheats_active) {
        runtime_set_frame_start_hook([&]() {
#if defined(GBARECOMP_ENABLE_MODS)
            if (mod_cheats_active) {
                if (cartridge_cheats) {
                    std::string e;
                    bool ok = false;
                    try { ok = mod_frame_memory.run(&e); }
                    catch (const std::exception& failure) { e = failure.what(); }
                    catch (...) { e = "Unexpected mod memory failure"; }
                    if (!ok) {
                        std::fprintf(stderr, "[gbarecomp:mods] cheat transaction stopped: %s\n", e.c_str());
                        mod_cheat_failed = true; host_quit = true;
                        runtime_request_mod_stop(); return;
                    }
                    if (mod_frame_memory.changed()) runtime_notify_mod_memory_changed();
                } else {
                    mod_runtime_run_cheats(mod_cheat_memory);
                    runtime_notify_mod_memory_changed();
                }
                mod_cheat_frames.fetch_add(1, std::memory_order_relaxed);
            }
#endif
            for (const Cheat& c : cheats)
                for (unsigned i = 0; i < c.bytes; ++i)
                    c.ptr[i] = static_cast<uint8_t>(c.value >> (8 * i));
            if (opts.extended_view_frame) publish_extended_view_frame();
        });
        if (opts.extended_view_frame) publish_extended_view_frame();
    }
    struct ClearFrameStartHook {
        ~ClearFrameStartHook() { runtime_set_frame_start_hook(nullptr); }
    } clear_frame_start_hook;

    // ── Game touch policy (RunOptions::input_frame) ───────────────────────
    // Once per emulated frame at VBlank start the frame's touches are drained
    // from the TouchHub and handed to the game's policy; its answer becomes
    // the synthesized half of KEYINPUT. Every frame's host/synth/composed
    // triple lands in the always-on key-synth ring. Replays carry composed
    // keys already, so the policy is suspended there.
    HostWindow* touch_window = nullptr;  // set once a window opens
    const char* touch_replay_env = std::getenv("GBARECOMP_INPUT_REPLAY");
    const bool touch_policy_suspended = touch_replay_env && touch_replay_env[0];
    auto publish_headless_touch_presentation = [&]() {
        if (touch_window) return;  // the window publishes its real layout
        // Headless (TCP) runs have no drawable; model a 4x phone-density
        // presentation so drawable-space thresholds behave like a device.
        TouchPresentation p;
        p.view_width = static_cast<int>(ppu.render_width());
        p.view_height = static_cast<int>(ppu.render_height());
        p.extra_left = ppu.view_extra_left();
        p.extra_right = ppu.view_extra_right();
        p.extra_top = ppu.view_extra_top();
        p.extra_bottom = ppu.view_extra_bottom();
        p.drawable_width = p.view_width * 4;
        p.drawable_height = p.view_height * 4;
        p.layout = {0, 0, p.drawable_width, p.drawable_height, 4};
        p.drawable_px_per_mm = 16.0f;
        TouchHub::instance().set_presentation(p);
    };
    auto run_touch_policy = [&]() {
        TouchHub& hub = TouchHub::instance();
        TouchHub::FrameBatch batch = hub.drain(ppu.frame_count(), touch_clock_ms());
        const std::uint16_t host = bus.io().host_keyinput();
        std::uint16_t synth = 0x03FFu;
        bool menu_open = false;
#if defined(GBARECOMP_RUNTIME_UI)
        menu_open = runtime_ui_context.ui &&
                    recomp_runtime_ui_is_open(runtime_ui_context.ui);
#endif
        if (!touch_policy_suspended && !menu_open) {
            const TouchPresentation p = hub.presentation();
            TouchFrameInfo info;
            info.frame_count = ppu.frame_count();
            info.host_ms = batch.now_ms;
            info.host_keyinput = host;
            info.view_width = static_cast<std::uint32_t>(p.view_width);
            info.view_height = static_cast<std::uint32_t>(p.view_height);
            info.extra_left = ppu.view_extra_left();
            info.extra_right = ppu.view_extra_right();
            info.extra_top = ppu.view_extra_top();
            info.extra_bottom = ppu.view_extra_bottom();
            info.drawable_width = p.drawable_width;
            info.drawable_height = p.drawable_height;
            info.game_rect = p.layout;
            info.drawable_px_per_mm = p.drawable_px_per_mm;
            info.view_px_per_mm = p.layout.width > 0
                ? p.drawable_px_per_mm * static_cast<float>(p.view_width) /
                      static_cast<float>(p.layout.width)
                : p.drawable_px_per_mm / 4.0f;
            info.safe_insets = p.safe_insets;
            info.pad_visible = touch_window && touch_window->touch_pad_visible();
            info.events = batch.events.data();
            info.event_count = batch.events.size();
            info.gestures = batch.gestures.data();
            info.gesture_count = batch.gestures.size();
            info.points = batch.points.data();
            info.point_count = batch.points.size();
            synth = static_cast<std::uint16_t>(opts.input_frame(&info) & 0x03FFu);
        }
        bus.io().set_synthesized_keyinput(synth);
        KeySynthSample sample;
        sample.frame = ppu.frame_count();
        sample.host = host;
        sample.synth = synth;
        sample.composed = bus.io().composed_keyinput();
        hub.record_key_synth(sample);
    };
    if (opts.input_frame) {
        TouchHub::instance().set_claims(opts.touch_gesture_claims);
        publish_headless_touch_presentation();
        runtime_set_vblank_input_hook(run_touch_policy);
        if (!args.quiet)
            std::printf("touch_policy=ENABLED claims=0x%x%s\n",
                        static_cast<unsigned>(opts.touch_gesture_claims),
                        touch_policy_suspended ? " (suspended: input replay)" : "");
    }
    struct ClearVblankInputHook {
        ~ClearVblankInputHook() { runtime_set_vblank_input_hook(nullptr); }
    } clear_vblank_input_hook;
    // Structured TCP commands shared by every TCP session: engine touch
    // commands first, then the game's own extension.
    auto tcp_extension = [&](const std::string& request, std::string& reply) -> bool {
        if (touch_tcp_command(request, reply)) return true;
        // Read-only: which committed mod cheats this session runs and how many
        // frames they have been applied (always-on counter, no arming).
        if (request.find("\"mod_cheats\"") != std::string::npos) {
            std::string body = "{\"ok\":true,\"active\":";
            body += mod_cheats_active ? "true" : "false";
            body += ",\"frames_applied\":" +
                    std::to_string(mod_cheat_frames.load(std::memory_order_relaxed));
            body += ",\"cheats\":[";
#if defined(GBARECOMP_ENABLE_MODS)
            if (mod_cheats_active) {
                bool first = true;
                for (const std::string& name : mod_runtime_committed_cheat_names()) {
                    body += (first ? "\"" : ",\"") + name + "\"";
                    first = false;
                }
            }
#endif
            body += "]}";
            reply = std::move(body);
            return true;
        }
        if (!opts.tcp_command) return false;
        std::string streamed;
        auto write = [](void* ctx, const char* data, std::size_t len) {
            static_cast<std::string*>(ctx)->append(data, len);
        };
        if (!opts.tcp_command(request.c_str(), write, &streamed)) return false;
        reply = std::move(streamed);
        return true;
    };
    if (args.tcp_port > 0) {
        // ── Free-run threading model ───────────────────────────────────────
        // The game CORE runs on a dedicated thread; the TCP server runs on THIS
        // (main) thread. Synchronous `step` (oracle lockstep) signals the game
        // thread and waits — same observable behavior as before, so existing
        // diff/lockstep scripts are unaffected. `continue` lets the game
        // free-run, which frees the server thread to answer OBSERVATION commands
        // (registers / read_* / symbol / misses) WHILE the game thread is wedged
        // in a busy-spin freeze — a hung core stays fully introspectable (the
        // MC-HP-002 need; before this, a never-returning step took the whole
        // debugger down with it). Observation reads g_cpu/bus racily: aligned
        // 32-bit reads are tear-free on x86, and the GBARECOMP_SAMPLE sampler
        // already relies on exactly this. Mutating ops (savestate/load) require
        // the game PARKED at a frame boundary (the only place the host
        // call-return stack is consistent) — enforced by park_and_wait below.
        enum RunState { RS_PAUSED = 0, RS_RUNNING = 1, RS_STEP = 2, RS_QUIT = 3 };
        std::mutex              ctl_m;
        std::condition_variable ctl_cv;
        int  ctl_state     = RS_PAUSED;
        bool ctl_parked    = true;
        bool ctl_step_done = false;
        bool ctl_step_ok   = true;

        std::thread game_thread([&]() {
            // Finite-stack guard: the split vblank-wait loop nests host frames
            // per spin iteration; a post-event flow that stops unwinding it
            // would exhaust this thread's default 8 MiB stack. Unwind through
            // the standard yield path once within 2 MiB of the bottom.
            gbarecomp::host_stack_guard_arm_current(2u * 1024u * 1024u);
            for (;;) {
                int st;
                {
                    std::unique_lock<std::mutex> lk(ctl_m);
                    ctl_parked = (ctl_state == RS_PAUSED);
                    if (ctl_parked) ctl_cv.notify_all();
                    ctl_cv.wait_for(lk, std::chrono::milliseconds(4),
                                    [&] { return ctl_state != RS_PAUSED; });
                    st = ctl_state;
                }
                if (st == RS_QUIT) break;
                if (st == RS_PAUSED) continue;
                // RS_RUNNING / RS_STEP: run one frame. May wedge inside a freeze
                // (step_frame never returns); the server thread stays live for
                // observation regardless. set_keyinput writes bus.io directly and
                // persists, so input set before `continue` holds across frames.
                bool ok = step_frame();
                if (ok) wram_trace_tick();
                std::lock_guard<std::mutex> lk(ctl_m);
                if (st == RS_STEP) {
                    ctl_step_ok   = ok;
                    ctl_step_done = true;
                    ctl_state     = RS_PAUSED;
                    ctl_cv.notify_all();
                } else if (!ok) {           // RUNNING hit an abnormal stop → park
                    ctl_state = RS_PAUSED;
                    ctl_cv.notify_all();
                }
            }
        });

        // Park the game at a frame boundary (best-effort, timeout). Returns true
        // if parked; false if the core is wedged/running past the timeout (then a
        // mutating op must refuse — you cannot snapshot a mid-dispatch hung core).
        auto park_and_wait = [&](int timeout_ms) -> bool {
            std::unique_lock<std::mutex> lk(ctl_m);
            if (ctl_state == RS_RUNNING) ctl_state = RS_PAUSED;
            ctl_cv.notify_all();
            return ctl_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                   [&] { return ctl_parked; });
        };

        debug::TcpDebugServer server;
        debug::TcpDebugServer::Context ctx;
        // ctx.cpu is the armv4t interpreter CPU type; the recomp
        // runtime exposes g_cpu through recomp_cpu instead.
        ctx.cpu = nullptr;
        ctx.recomp_cpu = &g_cpu;
        ctx.runtime_trace_copy = runtime_trace_copy_recent;
        ctx.bus = &bus;
        ctx.ppu = &ppu;
        // Synchronous step: drive ONE frame on the game thread and wait for it.
        // Same observable semantics as the old in-line step (the WRAM trace fires
        // on the game thread inside step). Oracle lockstep scripts are unaffected.
        ctx.step = [&]() -> bool {
            std::unique_lock<std::mutex> lk(ctl_m);
            ctl_step_done = false;
            ctl_state     = RS_STEP;
            ctl_cv.notify_all();
            ctl_cv.wait(lk, [&] { return ctl_step_done; });
            return ctl_step_ok;
        };
        ctx.step_inst = step_once;
        ctx.savestate_save = [&](const std::string& p, std::string& e) -> bool {
            if (!park_and_wait(2000)) {
                e = "core not parked (running/wedged) — pause first";
                return false;
            }
            return do_savestate_save(p, e);
        };
        ctx.savestate_load = [&](const std::string& p, std::string& e) -> bool {
            if (!park_and_wait(2000)) {
                e = "core not parked (running/wedged) — pause first";
                return false;
            }
            return do_savestate_load(p, e);
        };
        ctx.fp_save = [](const std::string& p) {
            return runtime_fp_save_file(p.c_str());
        };
        ctx.misses_query = []() {
            return gbarecomp::self_heal_misses_json();
        };
        ctx.resume = [&]() {
            std::lock_guard<std::mutex> lk(ctl_m);
            ctl_state = RS_RUNNING;
            ctl_cv.notify_all();
        };
        ctx.pause = [&]() { park_and_wait(2000); };
        ctx.extension = tcp_extension;
        ctx.run_status = [&]() -> std::string {
            int st; bool pk;
            { std::lock_guard<std::mutex> lk(ctl_m); st = ctl_state; pk = ctl_parked; }
            const char* name = st == RS_RUNNING ? "running"
                             : st == RS_STEP    ? "stepping"
                             : st == RS_QUIT    ? "quit" : "paused";
            char buf[192];
            std::snprintf(buf, sizeof(buf),
                "{\"ok\":true,\"run\":\"%s\",\"parked\":%s,\"pc\":\"0x%08X\","
                "\"cpsr\":\"0x%08X\",\"frame\":%llu,\"vblank_starts\":%llu}",
                name, pk ? "true" : "false",
                static_cast<unsigned>(g_cpu.R[15]),
                static_cast<unsigned>(g_cpu.cpsr),
                static_cast<unsigned long long>(ppu.frame_count()),
                static_cast<unsigned long long>(g_runtime_vblank_starts));
            return std::string(buf);
        };
        // The recomp vectors IRQs in runtime_irq (runtime_arm.cpp), called from
        // runtime_tick — NOT in this run loop — so the local irq_entries never
        // increments. Surface the authoritative global counter from the actual
        // delivery site instead (MC-HP-002 IRQ-delivery comparison).
        (void)irq_entries;
        ctx.irq_entries = reinterpret_cast<uint64_t*>(&g_runtime_irq_entries);
        ctx.swi_entries = &swi_entries;
        ctx.halt_steps = &halt_steps;
        ctx.vblank_irqs_raised = &vblank_irqs_raised;
        ctx.steps = &taken;
        // The recomp's authoritative cycle clock is g_runtime_cycles (ticked in
        // runtime_tick, used by the fp ring) — NOT the local `cycles_elapsed`,
        // which only grows in the HALT idle pump (pump_idle) and stays ~0 on the
        // TCP dispatch path. Surface the real clock so cross-engine cycle diffs
        // (oracle/cycle_onset.py) align with the interp's cycles_elapsed.
        // (The local `cycles_elapsed` is still used by the save-state ctx.)
        ctx.cycles_elapsed = reinterpret_cast<uint64_t*>(&g_runtime_cycles);
        ctx.last_step_cycles = &last_step_cycles;
        ctx.sync_frames = &vblank_count;
        bool ok = server.run(args.tcp_port, ctx);
        // Server returned (client sent `quit`). Stop the game thread. If it is
        // wedged in a freeze it will not observe RS_QUIT until the frame returns
        // (it never will) — but a clean quit is always issued while parked, so
        // join() returns; a wedged session is ended with taskkill instead.
        {
            std::lock_guard<std::mutex> lk(ctl_m);
            ctl_state = RS_QUIT;
            ctl_cv.notify_all();
        }
        if (game_thread.joinable()) game_thread.join();
        bool save_ok = flush_save() != SaveFlush::Failed;
        write_session_diagnostics(opts, "exit", ppu.frame_count());
        // Flush diagnostics BEFORE the worker join: the join can block behind
        // in-flight heals, and an unclean kill during it must not lose the frag.
        emit_exit_diagnostics();
        gbarecomp::overlay_loader_shutdown();
        runtime_shutdown();
        return (ok && save_ok && !mod_cheat_failed) ? 0 : 1;
    }

    HostWindow win;
    win.set_direct_audio(opts.direct_audio);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    bool native_gpu_failed = false;
    std::uint64_t native_gpu_presented = 0, native_bootstrap_presented = 0, native_gpu_readbacks = 0;
    auto sync_native_draw = [&]() {
        // Ownership is independent of the host GPU, view dimensions or mode.
        // Default PPU capture also serves TCP, headless and linked instances.
        bus.enable_draw_memory();
    };
#endif
    // Single battery-flush entry point for the windowed/headless session. On the
    // web it also tells the page to sync /saves to IndexedDB (only when
    // something was written or the write failed).
    auto flush_save_notify = [&]() -> bool {
        const SaveFlush r = flush_save();
#if defined(GBARECOMP_WEB_HOST)
        if (r != SaveFlush::Clean)
            web_notify_storage_write(WebStorageWrite::Battery, r == SaveFlush::Written);
#endif
        return r != SaveFlush::Failed;
    };
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    auto native_graphics_error = [&](const char* reason) {
        native_gpu_failed = true;
        host_quit = true; // Pixel-command handlers may report the exception.
        // This fatal path bypasses normal exit. Use the same dirty-only,
        // preserving battery-save writer and host notification before unwind.
        (void)flush_save_notify();
        HostWindow::report_graphics_error(reason);
        std::fprintf(stderr, "[GBA-PATH-AUDIT] picture_backend=native-gpu-required picture_gpu_failure=%s\n", reason);
        return std::runtime_error(std::string("Native GPU graphics are required: ") + reason);
    };
#endif
    std::vector<uint8_t> live_fb;
    // MC-WS-002 capture: per-present dump of the exact composed bytes handed to
    // SDL (`live_fb`). Gated by GBARECOMP_FRAMEDUMP_DIR; START = first guest
    // frame to capture, COUNT = how many; quits after COUNT are written. This
    // is the authoritative delivered-content record (any content-level split
    // shows here; a scanout-only tear would not).
    const char* framedump_dir = std::getenv("GBARECOMP_FRAMEDUMP_DIR");
    uint64_t framedump_start = 0;
    int framedump_max = 200;
    int framedump_written = 0;
    if (const char* e = std::getenv("GBARECOMP_FRAMEDUMP_START"))
        framedump_start = std::strtoull(e, nullptr, 0);
    if (const char* e = std::getenv("GBARECOMP_FRAMEDUMP_COUNT"))
        framedump_max = std::atoi(e);
    // ── Always-on frame stage ring (HLE-HEADROOM A3) ───────────────────
    // Per presented frame: guest execution (generated code plus its
    // per-instruction runtime calls and BIOS code), device materialization
    // (timers, audio synthesis, PPU events, DMA) and scanline composition from
    // the bus bridge's stage clock, diagnostic replay capture, view-sync +
    // render/latched copy, SDL present, audio push, input pump, pacer wait and
    // the game-thread overlay-compile delta, plus unit counters. Always
    // recorded (a few clock reads per frame); the exit report summarizes the
    // ring and GBARECOMP_FRAME_PHASE=<path> writes it as CSV at exit.
    struct FramePhaseSample {
        uint64_t frame = 0;
        uint32_t guest_us = 0;    // guest resumed -> boundary, minus devices/scanlines
        uint32_t devices_us = 0;  // device materialization excluding scanlines
        uint32_t scanline_us = 0; // scanline composition
        uint32_t diag_us = 0;     // diagnostic replay frame_end + frame_begin
        uint32_t render_us = 0;   // view sync + latched copy / fresh render
        uint32_t present_us = 0;  // win.present (+ framedump in loop path)
        uint32_t audio_us = 0;
        uint32_t pump_us = 0;     // input pump, pause service, input replay
        uint32_t pacer_us = 0;
        uint32_t compile_us = 0;  // overlay game-thread compile this frame
        uint32_t ticks = 0, bus = 0, swi_lle = 0, swi_hle = 0, firmware_hle = 0,
                 dma_unit = 0, dma_bulk = 0, interp = 0, scanlines = 0, device_runs = 0;
        uint32_t total_us() const {
            return guest_us + devices_us + scanline_us + diag_us + render_us +
                   present_us + audio_us + pump_us + pacer_us;
        }
    };
    struct FramePhaseRing {
        enum : int { kSize = 16384 };  // local class: no static data members
        std::vector<FramePhaseSample> ring = std::vector<FramePhaseSample>(GBARECOMP_DEBUG_RINGS ? kSize : 0);
        uint64_t total = 0;
        uint64_t prev_exit_ns = 0;
        unsigned long long prev_compile_ns = 0;
        GbaStageCounters prev{};
        uint64_t prev_interp = 0;
        uint64_t diag_begin_ns = 0;  // accumulated by the boundary's frame_begin
        // Spent by an early present since the last boundary, inside the guest's time.
        uint64_t early_present_ns = 0, early_audio_ns = 0, early_pacer_ns = 0;
        std::string dump_path;
        // Totals over every recorded frame (the ring keeps the tail).
        double sum_us[11] = {};
        double sum_units[10] = {};
        FramePhaseRing() {
            if (GBARECOMP_DEBUG_RINGS) {
                if (const char* p = std::getenv("GBARECOMP_FRAME_PHASE"); p && *p) dump_path = p;
            }
        }
        bool active() const { return GBARECOMP_DEBUG_RINGS != 0; }
        static uint64_t now_ns() {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        }
        static uint32_t us(uint64_t a, uint64_t b) {
            return b > a ? static_cast<uint32_t>((b - a) / 1000ull) : 0u;
        }
        static uint32_t d32(uint64_t now, uint64_t before) {
            return static_cast<uint32_t>(now - before);
        }
        // tp: before diag.frame_end(); t0..t5: the established boundary marks.
        void record(uint64_t frame, uint64_t tp, uint64_t t0, uint64_t t1, uint64_t t2,
                    uint64_t t3, uint64_t t4, uint64_t t5) {
            FramePhaseSample s;
            s.frame = frame;
            const GbaStageCounters now = g_gba_stage;
            const double per_ns = gba_stage_clock_per_ns();
            const auto clock_us = [per_ns](uint64_t c) {
                return static_cast<uint32_t>(static_cast<double>(c) / per_ns / 1000.0);
            };
            const uint32_t scan = clock_us(now.scanline_clock - prev.scanline_clock);
            const uint32_t dev = clock_us(now.device_clock - prev.device_clock);
            const uint32_t early = static_cast<uint32_t>(
                (early_present_ns + early_audio_ns + early_pacer_ns) / 1000ull);
            uint32_t between = prev_exit_ns ? us(prev_exit_ns, tp) : 0;
            between = between > early ? between - early : 0;
            s.scanline_us = prev_exit_ns ? scan : 0;
            s.devices_us = prev_exit_ns ? (dev > scan ? dev - scan : 0) : 0;
            const uint32_t device_total = s.scanline_us + s.devices_us;
            s.guest_us = between > device_total ? between - device_total : 0;
            s.diag_us = us(tp, t0) + static_cast<uint32_t>(diag_begin_ns / 1000ull);
            s.render_us = us(t0, t1);
            s.present_us = us(t1, t2);
            s.audio_us = us(t2, t3);
            const uint32_t pump = us(t3, t4);
            const uint32_t begin_us = static_cast<uint32_t>(diag_begin_ns / 1000ull);
            s.pump_us = pump > begin_us ? pump - begin_us : 0;
            s.pacer_us = us(t4, t5);
            diag_begin_ns = 0;
            s.present_us += static_cast<uint32_t>(early_present_ns / 1000ull);
            s.audio_us += static_cast<uint32_t>(early_audio_ns / 1000ull);
            s.pacer_us += static_cast<uint32_t>(early_pacer_ns / 1000ull);
            early_present_ns = early_audio_ns = early_pacer_ns = 0;
            const unsigned long long cc = overlay_game_thread_compile_ns();
            s.compile_us = static_cast<uint32_t>(
                (cc - prev_compile_ns) / 1000ull);
            prev_compile_ns = cc;
            prev_exit_ns = t5;
            const uint64_t interp = self_heal_interpreted_insns();
            s.ticks = d32(now.ticks, prev.ticks);
            s.bus = d32(now.bus_reads + now.bus_writes, prev.bus_reads + prev.bus_writes);
            s.swi_lle = d32(now.swi_lle, prev.swi_lle);
            s.swi_hle = d32(now.swi_hle, prev.swi_hle);
            s.firmware_hle = d32(now.firmware_hle, prev.firmware_hle);
            s.dma_unit = d32(now.dma_unit_words, prev.dma_unit_words);
            s.dma_bulk = d32(now.dma_bulk_words, prev.dma_bulk_words);
            s.interp = d32(interp, prev_interp);
            s.scanlines = d32(now.scanlines, prev.scanlines);
            s.device_runs = d32(now.device_runs, prev.device_runs);
            prev = now;
            prev_interp = interp;
            if (total > 0) {  // the first boundary has no preceding interval
                const uint32_t v[11] = {s.guest_us, s.devices_us, s.scanline_us, s.diag_us,
                    s.render_us, s.present_us, s.audio_us, s.pump_us, s.pacer_us,
                    s.compile_us, s.total_us()};
                for (int i = 0; i < 11; ++i) sum_us[i] += v[i];
                const uint32_t u[10] = {s.ticks, s.bus, s.swi_lle, s.swi_hle, s.firmware_hle,
                    s.dma_unit, s.dma_bulk, s.interp, s.scanlines, s.device_runs};
                for (int i = 0; i < 10; ++i) sum_units[i] += u[i];
            }
            ring[total % kSize] = s;
            ++total;
        }
        void report() const {
            if (total < 2) return;
            const double n = static_cast<double>(total - 1);
            const double frame_ms = sum_us[10] / n / 1000.0;
            const auto pct = [&](int i) { return sum_us[10] > 0 ? 100.0 * sum_us[i] / sum_us[10] : 0.0; };
            std::fprintf(stderr,
                "[GBA-STAGES] frames=%.0f frame_ms=%.4f guest_ms=%.4f devices_ms=%.4f "
                "scanline_ms=%.4f diag_replay_ms=%.4f render_copy_ms=%.4f present_ms=%.4f "
                "audio_push_ms=%.4f input_ms=%.4f pacer_ms=%.4f compile_ms=%.4f "
                "guest_pct=%.1f devices_pct=%.1f scanline_pct=%.1f diag_replay_pct=%.1f "
                "render_copy_pct=%.1f present_pct=%.1f audio_push_pct=%.1f input_pct=%.1f pacer_pct=%.1f\n",
                n, frame_ms, sum_us[0] / n / 1000.0, sum_us[1] / n / 1000.0, sum_us[2] / n / 1000.0,
                sum_us[3] / n / 1000.0, sum_us[4] / n / 1000.0, sum_us[5] / n / 1000.0,
                sum_us[6] / n / 1000.0, sum_us[7] / n / 1000.0, sum_us[8] / n / 1000.0,
                sum_us[9] / n / 1000.0, pct(0), pct(1), pct(2), pct(3), pct(4), pct(5), pct(6),
                pct(7), pct(8));
            // Tails over the ring (the most recent kSize frames, first excluded).
            const uint64_t m = std::min<uint64_t>(total - 1, kSize - 1);
            std::vector<uint32_t> t;
            t.reserve(m);
            for (uint64_t i = 0; i < m; ++i) t.push_back(ring[(total - 1 - i) % kSize].total_us());
            std::sort(t.begin(), t.end());
            const auto q = [&](double p) { return t.empty() ? 0u : t[std::min<size_t>(t.size() - 1, size_t(p * t.size()))]; };
            std::fprintf(stderr, "[GBA-TAILS] ring_frames=%zu p50_ms=%.3f p99_ms=%.3f max_ms=%.3f\n",
                         t.size(), q(0.50) / 1000.0, q(0.99) / 1000.0, t.empty() ? 0.0 : t.back() / 1000.0);
            std::fprintf(stderr,
                "[GBA-UNITS] per_frame runtime_ticks=%.0f bus_calls=%.0f swi_bios_lle=%.2f swi_native_hle=%.2f "
                "firmware_native=%.2f dma_unit_words=%.1f dma_bulk_words=%.1f interpreted_insns=%.1f "
                "scanlines=%.1f device_runs=%.1f\n",
                sum_units[0] / n, sum_units[1] / n, sum_units[2] / n, sum_units[3] / n,
                sum_units[4] / n, sum_units[5] / n, sum_units[6] / n, sum_units[7] / n,
                sum_units[8] / n, sum_units[9] / n);
        }
        void dump() const {
            if (dump_path.empty() || total == 0) return;
            std::FILE* f = std::fopen(dump_path.c_str(), "w");
            if (!f) return;
            std::fprintf(f, "frame,guest_us,devices_us,scanline_us,diag_us,render_us,present_us,"
                            "audio_us,pump_us,pacer_us,compile_us,ticks,bus,swi_lle,swi_hle,"
                            "firmware_hle,dma_unit,dma_bulk,interp,scanlines,device_runs\n");
            const uint64_t n = std::min<uint64_t>(total, kSize);
            for (uint64_t i = 0; i < n; ++i) {
                const FramePhaseSample& s = ring[(total - n + i) % kSize];
                std::fprintf(f, "%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n",
                    static_cast<unsigned long long>(s.frame), s.guest_us, s.devices_us,
                    s.scanline_us, s.diag_us, s.render_us, s.present_us, s.audio_us, s.pump_us,
                    s.pacer_us, s.compile_us, s.ticks, s.bus, s.swi_lle, s.swi_hle,
                    s.firmware_hle, s.dma_unit, s.dma_bulk, s.interp, s.scanlines, s.device_runs);
            }
            std::fclose(f);
            std::fprintf(stderr, "[frame-phase] dumped %llu frames -> %s\n",
                         static_cast<unsigned long long>(n), dump_path.c_str());
            std::fflush(stderr);
        }
    };
    FramePhaseRing frame_phase;
    std::optional<FramePacer> pacer;
    uint64_t high_resolution_presented = 0;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    struct MotionHistory {
        std::shared_ptr<const gba::GbaNativeDrawFrame> picture;
        uint64_t number = 0, timeline = 0;
        uint64_t next_sample = 16777216;
        unsigned hz = 0;
        uint32_t scene = 0;
        int width = 0, height = 0;
    } previous_motion;
    uint64_t motion_presented = 0;
    unsigned motion_mask = 0, fixed_rate = 0, last_motion_rate = 0;
#if defined(GBARECOMP_ENABLE_MODS)
    if (mods_ready && opts.motion_scene) {
        const char* rate = gba_mod_option_value(
            "gbarecomp.feature.motion", "frame-rate", "rate");
        if (rate) {
            for (unsigned hz : {60u,120u,144u,165u,240u,360u})
                if (std::to_string(hz) == rate) fixed_rate = hz;
            motion_mask = opts.motion_backgrounds & 15u;
        }
    }
#endif
#endif
    auto present_live_frame = [&]() {
        ppu.set_internal_resolution(args.internal_resolution, opts.high_resolution_affine_provider);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        sync_native_draw();
        auto frame=ppu.native_draw_frame();
        if (!frame && (host_paused || opts.camera_zoom_feature)) {
            frame=ppu.native_snapshot(bus.io().read16(0x000),bus.io().raw(),
                bus.vram_read_view().data(),bus.oam_ptr(),bus.pal_ptr());
        }
        if (frame) {
            bool sampled = false;
            unsigned scale = 1;
            if (motion_mask) {
                MotionHistory current;
                // Offline capture records each display sample without sleeping.
                const bool capturing = gbarecomp::capture::requested();
                if (pacer && (capturing || !pacer->uncapped()) && !host_paused &&
                    win.drawable_size(&current.width, &current.height))
                    current.scene = opts.motion_scene(bus.ewram_ptr());
                if (current.scene) {
                    current.number = ppu.frame_count();
                    current.timeline = pacer->timeline();
                    current.picture = frame;
                    current.hz = fixed_rate ? fixed_rate : win.display_refresh();
                    if (last_motion_rate != current.hz) {
                        last_motion_rate = current.hz;
                        std::fprintf(stderr,"[presentation] field target=%u Hz (%s)\n",
                            current.hz, fixed_rate ? "fixed" : "display");
                    }
                    scale = std::clamp((current.hz + 59u) / 60u, 2u, 6u);
                    const auto& prev = previous_motion;
                    if (prev.picture && prev.picture != frame &&
                        prev.number + 1 == current.number && prev.scene == current.scene &&
                        prev.timeline == current.timeline && prev.width == current.width &&
                        prev.height == current.height &&
                        prev.picture->width() == frame->width() &&
                        prev.picture->height() == frame->height() && prev.hz == current.hz) {
                        // Work in exact multiples of guest cycles, carrying
                        // fractional phase across frames even at 144/165 Hz.
                        constexpr uint64_t interval = 16777216;
                        const uint64_t span = 280896ull * current.hz;
                        uint64_t t = prev.next_sample;
                        for (; t <= span; t += interval) {
                            if (!capturing && !pacer->wait_for_sample(t, interval, span)) continue;
                            const unsigned weight = unsigned(((span-t)*65536 + span/2)/span);
                            if (!win.present_native(frame, motion_mask, prev.picture.get(), weight, scale))
                                throw native_graphics_error("the GPU could not render the display sample");
                            ++motion_presented;
                        }
                        current.next_sample = t - span;
                        sampled = true;
                    }
                }
                previous_motion = std::move(current);
            }
            if (!sampled && !win.present_native(frame, 0, nullptr, 0, scale))
                throw native_graphics_error("the GPU could not render the frame");
            if (framedump_dir)
                std::memcpy(live_fb.data(),ppu.latched_framebuffer(),ppu.render_bytes());
            ++native_gpu_presented;
            return;
        }
        // A fresh/resize bootstrap has no completed frame. Present an explicit
        // blank until capture completes; never rasterize it on the CPU.
        previous_motion = {};
        std::fill(live_fb.begin(),live_fb.end(),0);
        win.present(live_fb.data());
        ++native_bootstrap_presented;
        return;
#else
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
        const auto* current_hd = ppu.high_resolution();
        if (current_hd && !current_hd->deferred_rendering() && win.hd_jobs_available())
            ppu.set_deferred_hd_rendering(true);
        current_hd = ppu.high_resolution();
        if (current_hd) {
            if (const auto frame = current_hd->draw_frame(); frame && win.present_hd(*frame)) {
                ++high_resolution_presented;
                return;
            }
        }
#endif
        if (const auto* pixels = ppu.high_resolution_framebuffer()) {
            const auto* hd = ppu.high_resolution();
            win.present(pixels, hd->width(), hd->height());
            ++high_resolution_presented;
        } else win.present(live_fb.data());
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
        if (current_hd && current_hd->deferred_rendering() && !win.hd_jobs_available())
            ppu.set_deferred_hd_rendering(false);
#endif
#endif
    };
    auto apply_runtime_view_geometry = [&](ViewGeometry geometry) -> bool {
        if (opts.view_geometry) opts.view_geometry(&geometry, 0, 0);
        if (geometry.width == ppu.render_width() && geometry.height == ppu.render_height()) return false;
        // Headless diagnostic playback applies recorded geometry without a
        // window; the guest-visible policy below is identical either way.
        const bool windowed = win.is_open();
        if (windowed && !win.set_surface_size(static_cast<int>(geometry.width),
                                              static_cast<int>(geometry.height))) return false;
        ppu.set_view_margins(geometry.extra_left, geometry.extra_right,
                             geometry.extra_top, geometry.extra_bottom);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        sync_native_draw();
#endif
        if (windowed)
            win.set_view_margins(ppu.view_extra_left(), ppu.view_extra_right(),
                                 ppu.view_extra_top(), ppu.view_extra_bottom());
        if (opts.input_frame) publish_headless_touch_presentation();
        args.view_width = static_cast<int>(ppu.render_width());
        g_ws_extra_left = static_cast<unsigned>(ppu.view_extra_left());
        g_ws_extra_right = static_cast<unsigned>(ppu.view_extra_right());
        g_ws_extra = std::max(g_ws_extra_left, g_ws_extra_right);
        g_ws_view_width = ppu.render_width();
        g_ws_active = ppu.view_expanded() ? 1u : 0u;
        if (ppu.view_expanded() && opts.extended_view_init &&
            !extended_view_initialized) {
            opts.extended_view_init(ppu.view_extra_left(), ppu.view_extra_right());
            extended_view_initialized = true;
        }
        // A live resize can change the policy from native to authored margins
        // midway through the host loop. Publish immediately so the fresh frame
        // rendered below uses the new game's policy rather than the prior size.
        publish_extended_view_frame();
        live_fb.assign(ppu.render_bytes(), 0);
        return true;
    };
    auto sync_resize_driven_view = [&]() -> bool {
#if defined(GBARECOMP_RUNTIME_UI)
        if (runtime_ui_context.view_mode_dirty && win.is_open()) {
            runtime_ui_context.view_mode_dirty = false;
            resize_view_enabled = runtime_ui_context.view_mode ==
                RECOMP_RUNTIME_UI_VIEW_ADAPTIVE;
            win.set_resize_driven_view(resize_view_enabled);
            if (!resize_view_enabled) {
                const std::uint32_t requested = runtime_ui_context.view_mode ==
                    RECOMP_RUNTIME_UI_VIEW_FIXED_16_9
                        ? static_cast<std::uint32_t>(std::min<int>(
                              opts.max_view_width, (160 * 16 + 4) / 9))
                        : 240u;
                return apply_runtime_view_geometry(resolve_view_geometry(
                    requested, opts.max_view_width, false, gba::GbaPpu::kMaxRenderWidth));
            }
        }
#endif
        if (!win.is_open()) return false;
        // The game's per-scene presentation request (battles and other
        // margin-less scenes may ask for the exact native view, top-anchored
        // in portrait). Evaluated every present so it follows scene changes.
        RunOptions::PresentationRequest request;
        if (opts.presentation_request) opts.presentation_request(&request);
#ifdef GBA_CAMERA_INPUT
        if (opts.camera_zoom_feature && !resize_view_enabled) {
            recomp_camera_update(false,0);
            win.set_camera_view(0,0,0,0);
        }
#endif
        win.set_scene_presentation(request.anchor_top, request.black_bars);
        if (!resize_view_enabled) return false;
        int drawable_w = 0;
        int drawable_h = 0;
        if (!win.drawable_size(&drawable_w, &drawable_h)) return false;
        ViewGeometry geometry;
        if (request.native_view) {
            geometry = ViewGeometry{};  // exact native 240x160, no margins
        } else if (density_view) {
            geometry = density_driven_view_geometry(
                drawable_w, drawable_h, win.px_per_mm(),
                opts.density_mm_per_logical_px, args.view_zoom,
                opts.max_resize_view_width, opts.max_resize_view_height,
                gba::GbaPpu::kMaxRenderWidth, gba::GbaPpu::kMaxRenderHeight);
        } else {
            geometry = resize_driven_view_geometry(
                drawable_w, drawable_h, opts.max_resize_view_width,
                opts.max_resize_view_height, gba::GbaPpu::kMaxRenderWidth,
                gba::GbaPpu::kMaxRenderHeight);
        }
        if (!request.native_view && opts.view_geometry)
            opts.view_geometry(&geometry, drawable_w, drawable_h);
#ifdef GBA_CAMERA_INPUT
        if (opts.camera_zoom_feature && opts.camera_view) {
            RunOptions::CameraView view;
            const bool eligible=request.camera_active && !request.native_view;
            const bool menu=runtime_ui_context.ui && recomp_runtime_ui_is_open(runtime_ui_context.ui);
            auto minimum=[](int extent,int limit) { return limit>0 ? (extent*100+limit-1)/limit : 0; };
            int level=recomp_camera_update_bounded(eligible && !menu,0,
                std::max(minimum(geometry.width,request.camera_width_limit),
                         minimum(geometry.height,request.camera_height_limit)));
            opts.camera_view(&geometry,eligible ? level : 100,&view);
            win.set_camera_view(view.x,view.y,view.width,view.height);
        }
#endif
        if (!apply_runtime_view_geometry(geometry)) return false;
        if (!args.quiet) {
            std::fprintf(stderr,
                "[gbarecomp:runtime] resize-driven view: drawable=%dx%d "
                "logical=%ux%u margins=%u/%u\n",
                drawable_w, drawable_h, ppu.render_width(), ppu.render_height(),
                static_cast<unsigned>(ppu.view_extra_left()),
                static_cast<unsigned>(ppu.view_extra_right()));
        }
        return true;
    };
    uint64_t last_presented_frame = ppu.frame_count();
    // Marshal windowed commands to the frame boundary, including captures
    // and memory mutations. While paused the native event loop keeps serving.
    std::unique_ptr<debug::TcpDebugServer> observer;
    debug::TcpDebugServer::Context observer_context;
    std::thread observer_thread;
    recomp::diagnostics::OwnerMailbox observer_mailbox(
        recomp::diagnostics::OwnerMailboxOptions::gba());
    std::atomic<bool> observer_exited{false};
    auto observer_request = [&](const std::string& command) -> std::string {
        auto result = observer_mailbox.call(command);
        if (result.status == recomp::diagnostics::MailboxStatus::completed)
            return std::move(result.data);
        return result.status == recomp::diagnostics::MailboxStatus::stopped
            ? "{\"ok\":false,\"error\":\"shutting down\"}"
            : "{\"ok\":false,\"error\":\"shutting down or request pending\"}";
    };
    auto stop_observer = [&]() {
        if (!observer) return;
        observer_mailbox.stop();
        observer->stop();
        if (observer_thread.joinable()) observer_thread.join();
        observer.reset();
    };
    // Early returns after the observer starts must still join its thread.
    struct ObserverGuard {
        std::function<void()> stop;
        ~ObserverGuard() { if (stop) stop(); }
    } observer_guard{stop_observer};
    if (args.window) {
        if (!HostWindow::is_available()) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] --window requested but SDL2 "
                         "is not available in this build\n");
            gbarecomp::overlay_loader_shutdown();
            runtime_shutdown();
            return 1;
        }
        const char* runtime_title =
            opts.builtin_game_name && *opts.builtin_game_name
                ? opts.builtin_game_name : GBARECOMP_WINDOW_TITLE;
        win.set_orientation_policy(static_cast<int>(opts.orientation));
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
        win.prefer_gpu_hd(true);
#endif
        if (!win.open(args.scale, ppu.render_width(), ppu.render_height(),
                      runtime_title,
                      args.screen.empty() ? nullptr : args.screen.c_str(),
                      args.linear_filter, args.sharp_filter,
                      resize_view_enabled, opts.freely_resizable_window, args.audio_rate)) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
            HostWindow::report_graphics_error("Native GPU graphics could not start. A compatible GPU renderer is required.");
#elif defined(GBARECOMP_ANDROID_LEGACY_RENDERER)
            HostWindow::report_graphics_error("The game picture could not start on this device.");
#endif
            gbarecomp::overlay_loader_shutdown();
            runtime_shutdown();
            return 1;
        }
        win.set_integer_scale(args.integer_scale);
        win.set_scanlines(args.scanlines, args.scanline_strength);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        if (!win.hd_jobs_available()) {
            HostWindow::report_graphics_error("Native GPU graphics could not start. A compatible GPU renderer is required.");
            win.close();
            gbarecomp::overlay_loader_shutdown();
            runtime_shutdown();
            return 1;
        }
        // Bind once on the SDL/observer thread. Canonical observers read the
        // GPU's unfiltered base view; failure is fatal, never CPU rendering.
        ppu.set_native_draw_enabled(true, [&](const auto& frame, auto& rgb) {
            if (native_gpu_failed || !win.is_open() || !win.readback_native(frame, rgb))
                throw native_graphics_error("the GPU could not read back the frame");
            ++native_gpu_readbacks;
            return true;
        });
#endif
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
        if (args.internal_resolution > 1)
            ppu.set_deferred_hd_rendering(win.hd_jobs_available());
#endif
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        sync_native_draw();
#endif
        // Rebindable input: keybinds.ini (player buttons, recomp-ui generic
        // format) + config.ini [KeyMap] (system hotkeys), both in the config
        // directory. Missing files leave the built-in defaults.
        {
            const std::string exe_dir = player_dir.string();
            win.load_input_config(exe_dir.c_str(),
                                  opts.assist_tools_enabled_by_default,
                                  opts.assist_fast_forward_multiplier_default,
                                  opts.launcher_config_filename,
                                  opts.launcher_keybinds_filename);
            win.configure_touch(opts.input_frame != nullptr,
                                opts.touch_gesture_claims,
                                opts.touch_pad_default, args.touch_emulation);
            win.set_touch_config_dir(exe_dir.c_str());
            // The player's menu choice wins over [audio].shadow;
            // GBARECOMP_AUDIO_SHADOW still overrides both.
            bool enhanced = false;
            if (win.saved_audio_enhanced(enhanced) &&
                  !std::getenv("GBARECOMP_AUDIO_SHADOW")) {
                runtime_mmio_catch_up();
                bus.audio().set_shadow_enabled(enhanced);
                runtime_resync_horizon();
              }
        }
        win.set_host_overlay(opts.host_overlay);
        win.set_view_margins(ppu.view_extra_left(), ppu.view_extra_right(),
                             ppu.view_extra_top(), ppu.view_extra_bottom());
        touch_window = &win;
        if (args.tcp_observe_port > 0) {
            observer = std::make_unique<debug::TcpDebugServer>();
            debug::TcpDebugServer::Context octx;
            octx.cpu = nullptr;
            octx.recomp_cpu = &g_cpu;
            octx.runtime_trace_copy = runtime_trace_copy_recent;
            octx.bus = &bus;
            octx.ppu = &ppu;
            octx.misses_query = []() { return gbarecomp::self_heal_misses_json(); };
            octx.extension = tcp_extension;
            octx.savestate_save = do_savestate_save;
            octx.savestate_load = [&](const std::string& path, std::string& error) {
                const bool ok = do_savestate_load(path, error);
                if (ok) {
                    runtime_request_present_unwind();
                    last_presented_frame = ppu.frame_count() - 1;
                    if (pacer) pacer->reset();
                }
                return ok;
            };
            octx.pause = [&]() {
                host_paused = true;
                bus.audio().discard_playback();
                win.reset_audio();
            };
            octx.resume = [&]() {
                bus.audio().discard_playback();
                win.reset_audio();
                host_paused = false;
                if (pacer) pacer->reset();
            };
            octx.quit = []() {}; // Socket thread acknowledges before signaling exit.
            octx.run_status = [&]() -> std::string {
                char buf[256];
                std::snprintf(buf, sizeof(buf),
                    "{\"ok\":true,\"run\":\"%s\",\"parked\":%s,"
                    "\"pc\":\"0x%08X\",\"frame\":%llu,\"vblank_starts\":%llu}",
                    host_paused ? "paused" : "running", host_paused ? "true" : "false",
                    static_cast<unsigned>(g_cpu.R[15]),
                    static_cast<unsigned long long>(ppu.frame_count()),
                    static_cast<unsigned long long>(g_runtime_vblank_starts));
                return std::string(buf);
            };
            observer_context = octx;
            octx.guest_request = observer_request;
            const int observe_port = args.tcp_observe_port;
            debug::TcpDebugServer* server_ptr = observer.get();
            observer_thread = std::thread([&, server_ptr, octx, observe_port]() {
                server_ptr->run(observe_port, octx);
                observer_exited.store(true);
            });
            std::fprintf(stderr,
                         "[gbarecomp:runtime] windowed observe TCP on 127.0.0.1:%d "
                         "(guest-thread commands, pause/resume, captures and savestates)\n",
                         observe_port);
        }
        if (args.fullscreen) win.set_fullscreen(args.fullscreen);
        win.set_volume(args.volume);
        win.set_fps_readout(opts.show_fps_by_default);
#if defined(GBARECOMP_RUNTIME_UI)
        runtime_ui_context.window = &win;
        runtime_ui_context.audio = &bus.audio();
        runtime_ui_context.gyro_sensitivity = &args.gyro_sensitivity;
        runtime_ui_context.assist_tools_exposed = opts.expose_assist_tools;
        runtime_ui_context.assist_tools_enabled =
            win.assist_tools_enabled();
        runtime_ui_context.fast_forward_multiplier =
            win.fast_forward_multiplier();
        runtime_ui_context.state_slot_count = std::clamp<int>(
            opts.save_state_slot_count ? opts.save_state_slot_count : 9,
            1, 10);
#if defined(RECOMP_RUNTIME_UI_KEY_GYRO_SENSITIVITY)
        static const RecompRuntimeUiItem gyro_item{
            RECOMP_RUNTIME_UI_KEY_GYRO_SENSITIVITY,
            "Motion",
            "Gyro sensitivity",
            "Adjust phone or controller motion steering.",
            RECOMP_RUNTIME_UI_INT,
            25,
            400,
            25,
            nullptr,
            0,
            nullptr,
        };
#endif
        RecompRuntimeUiStandardConfig runtime_ui_config{};
        runtime_ui_config.menu.title = runtime_title;
        runtime_ui_config.menu.subtitle = "Game Boy Advance runtime settings";
        runtime_ui_config.menu.theme = "gba";
#if defined(RECOMP_RUNTIME_UI_HAS_PRESENTATION_FLAGS)
        if (opts.ui_touch_friendly) {
            runtime_ui_config.menu.presentation_flags |=
                RECOMP_RUNTIME_UI_PRESENTATION_TOUCH_FRIENDLY;
        }
#endif
        runtime_ui_config.menu.callbacks.context = &runtime_ui_context;
        runtime_ui_config.menu.callbacks.get_value = runtime_ui_get;
        runtime_ui_config.menu.callbacks.set_value = runtime_ui_set;
        runtime_ui_config.menu.callbacks.run_action = runtime_ui_action;
        runtime_ui_config.menu.callbacks.is_enabled = runtime_ui_enabled;
#if defined(RECOMP_RUNTIME_UI_HAS_TEXT)
        runtime_ui_config.menu.callbacks.get_text = runtime_ui_get_text;
        runtime_ui_config.menu.callbacks.set_text = runtime_ui_set_text;
#endif
        if (opts.high_resolution_affine_provider) {
            static const char* const resolution_choices[] = {
                "1x", "2x", "3x", "4x",
                "5x (experimental)", "6x (experimental)", "7x (experimental)",
                "8x (experimental)", "9x (experimental)", "10x (experimental)",
                "11x (experimental)", "12x (experimental)", "13x (experimental)",
                "14x (experimental)", "15x (experimental)", "16x (experimental)",
                "32x (experimental)", "64x (experimental)", "128x (experimental)"
            };
            static constexpr int resolution_values[] = {
                1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 32, 64, 128
            };
            static_assert(sizeof(resolution_choices) / sizeof(*resolution_choices) ==
                          sizeof(resolution_values) / sizeof(*resolution_values));
            static_assert(resolution_values[18] == gba::GbaHighResolutionFrame::kMaxScale);
            static const RecompRuntimeUiItem resolution_item{
                RECOMP_RUNTIME_UI_KEY_RESOLUTION_SCALE,
                "Display", "Resolution scale",
                "Up to 4x is recommended. Higher scales are experimental and may run very slowly. 128x needs substantial memory; GPU limits may reduce the output.",
                RECOMP_RUNTIME_UI_CHOICE, 1, gba::GbaHighResolutionFrame::kMaxScale, 1,
                resolution_choices, sizeof(resolution_choices) / sizeof(*resolution_choices), resolution_values
            };
            runtime_ui_extras.push_back(resolution_item);
        }
        runtime_ui_config.features |=
            RECOMP_RUNTIME_UI_STANDARD_LINEAR_FILTER |
            RECOMP_RUNTIME_UI_STANDARD_AUDIO |
            RECOMP_RUNTIME_UI_STANDARD_VOLUME |
            RECOMP_RUNTIME_UI_STANDARD_RESUME;
        if (!opts.expose_assist_tools) {
            runtime_ui_config.features |=
                RECOMP_RUNTIME_UI_STANDARD_SAVE_STATE |
                RECOMP_RUNTIME_UI_STANDARD_LOAD_STATE;
        }
        runtime_ui_config.features |= RECOMP_RUNTIME_UI_STANDARD_INTEGER_SCALE;
        RecompRuntimeUiItem scanlines_item{};
        scanlines_item.key = GBARECOMP_UI_KEY_SCANLINES;
        scanlines_item.section = "Graphics";
        scanlines_item.label = "Scanlines";
        scanlines_item.description = "Darken half of each scanline when the image is at least 2x its logical height.";
        scanlines_item.type = RECOMP_RUNTIME_UI_BOOL;
        runtime_ui_extras.push_back(scanlines_item);
        RecompRuntimeUiItem strength_item{};
        strength_item.key = GBARECOMP_UI_KEY_SCANLINE_STRENGTH;
        strength_item.section = "Graphics";
        strength_item.label = "Scanline strength";
        strength_item.type = RECOMP_RUNTIME_UI_INT;
        strength_item.minimum = 0;
        strength_item.maximum = 100;
        strength_item.step = 5;
        runtime_ui_extras.push_back(strength_item);
#if !defined(__ANDROID__)
        runtime_ui_config.features |=
            RECOMP_RUNTIME_UI_STANDARD_FULLSCREEN |
            RECOMP_RUNTIME_UI_STANDARD_WINDOW_SCALE;
#else
        // A mobile game has no window to close and the system Back button is
        // routed to the game, so the menu is the only clean way out: it ends
        // the session (save flushed, no suspend state) and the Activity
        // finishes, returning to whatever started it.
        // Use the stable custom-action interface: maintained recomp-ui pins
        // need not define the newer standard-quit flag or key constants.
#endif
        runtime_ui_config.view_modes = RECOMP_RUNTIME_UI_VIEW_MODE_NATIVE;
        if (opts.launcher_expose_widescreen && opts.max_view_width > 240)
            runtime_ui_config.view_modes |=
                RECOMP_RUNTIME_UI_VIEW_MODE_FIXED_16_9;
        if (opts.launcher_expose_adaptive_view &&
            opts.resize_driven_view && opts.max_resize_view_width > 240)
            runtime_ui_config.view_modes |=
                RECOMP_RUNTIME_UI_VIEW_MODE_ADAPTIVE;
        if (runtime_ui_config.view_modes != RECOMP_RUNTIME_UI_VIEW_MODE_NATIVE)
            runtime_ui_config.features |=
                RECOMP_RUNTIME_UI_STANDARD_VIEW_MODE;

        // Engine extras first, then whatever the game contributed.
#if defined(RECOMP_RUNTIME_UI_KEY_GYRO_SENSITIVITY)
        // Previously this row was installed with extra_items = &gyro_item, a
        // single-owner assignment. There are three contributors now (this row,
        // the engine rows below, RunOptions::ui_extra_items), so whichever
        // wrote last would silently drop the others.
        if (opts.launcher_expose_gyro) runtime_ui_extras.push_back(gyro_item);
#endif
        RecompRuntimeUiItem slot_item{};
        slot_item.key         = GBARECOMP_UI_KEY_STATE_SLOT;
        slot_item.section     = opts.expose_assist_tools
                                    ? "Assist Tools" : "System";
        slot_item.label       = "State slot";
        slot_item.description = "Slot used by Save state and Load state "
                                "(slots 1-9 also have function-key shortcuts).";
        slot_item.type        = RECOMP_RUNTIME_UI_INT;
        slot_item.minimum     = 1;
        slot_item.maximum     = runtime_ui_context.state_slot_count;
        slot_item.step        = 1;
        if (opts.expose_assist_tools) {
            RecompRuntimeUiItem enabled_item{};
            enabled_item.key         = GBARECOMP_UI_KEY_ASSIST_ENABLED;
            enabled_item.section     = "Assist Tools";
            enabled_item.label       = "Assist Tools";
            enabled_item.description =
                "Enable save states, fast-forward, and rewind.";
            enabled_item.type        = RECOMP_RUNTIME_UI_BOOL;
            runtime_ui_extras.push_back(enabled_item);
        }
        runtime_ui_extras.push_back(slot_item);

        if (opts.expose_assist_tools) {
            RecompRuntimeUiItem save_item{};
            save_item.key         = RECOMP_RUNTIME_UI_KEY_SAVE_STATE;
            save_item.section     = "Assist Tools";
            save_item.label       = "Save state";
            save_item.description = "Save the current position to this slot.";
            save_item.type        = RECOMP_RUNTIME_UI_ACTION;
            runtime_ui_extras.push_back(save_item);

            RecompRuntimeUiItem load_item{};
            load_item.key         = RECOMP_RUNTIME_UI_KEY_LOAD_STATE;
            load_item.section     = "Assist Tools";
            load_item.label       = "Load state";
            load_item.description = "Restore the selected state slot.";
            load_item.type        = RECOMP_RUNTIME_UI_ACTION;
            runtime_ui_extras.push_back(load_item);

            RecompRuntimeUiItem fast_forward_item{};
            fast_forward_item.key         = GBARECOMP_UI_KEY_FAST_FORWARD;
            fast_forward_item.section     = "Assist Tools";
            fast_forward_item.label       = "Fast-forward";
            fast_forward_item.description =
                "Run without the normal frame limiter until switched off.";
            fast_forward_item.type        = RECOMP_RUNTIME_UI_BOOL;
            runtime_ui_extras.push_back(fast_forward_item);

            RecompRuntimeUiItem fast_forward_speed_item{};
            fast_forward_speed_item.key =
                GBARECOMP_UI_KEY_FAST_FORWARD_SPEED;
            fast_forward_speed_item.section = "Assist Tools";
            fast_forward_speed_item.label = "Fast-forward speed";
            fast_forward_speed_item.description =
                "Target emulation multiplier while Fast-forward is active.";
            fast_forward_speed_item.type = RECOMP_RUNTIME_UI_INT;
            fast_forward_speed_item.minimum = 2;
            fast_forward_speed_item.maximum = 10;
            fast_forward_speed_item.step = 1;
            runtime_ui_extras.push_back(fast_forward_speed_item);

            if (opts.rewind_history_seconds > 0) {
                RecompRuntimeUiItem rewind_item{};
                rewind_item.key         = GBARECOMP_UI_KEY_REWIND;
                rewind_item.section     = "Assist Tools";
                rewind_item.label       = "Rewind 1 second";
                rewind_item.description =
                    "Return to an earlier point kept in temporary memory.";
                rewind_item.type        = RECOMP_RUNTIME_UI_ACTION;
                runtime_ui_extras.push_back(rewind_item);
            }
        }

#if defined(__ANDROID__)
        RecompRuntimeUiItem quit_item{};
        quit_item.key = GBARECOMP_UI_KEY_QUIT;
        quit_item.section = "System";
        quit_item.label = "Quit game";
        quit_item.description = "Select twice within 3 seconds to quit.";
        quit_item.type = RECOMP_RUNTIME_UI_ACTION;
        runtime_ui_extras.push_back(quit_item);
#endif
        if (bus.audio().shadow_available()) {
            RecompRuntimeUiItem enhanced_item{};
            enhanced_item.key         = GBARECOMP_UI_KEY_AUDIO_ENHANCED;
            enhanced_item.section     = "Audio";
            enhanced_item.label       = "Enhanced audio";
            enhanced_item.description =
                "High-precision mix, without the 8-bit hiss.";
            enhanced_item.type        = RECOMP_RUNTIME_UI_BOOL;
            runtime_ui_extras.push_back(enhanced_item);
        }

        if (win.touch_controls_available())
            runtime_ui_extras.push_back(touch_controls_ui_item());

        RecompRuntimeUiItem fps_item{};
        fps_item.key         = GBARECOMP_UI_KEY_FPS;
        fps_item.section     = "Display";
        fps_item.label       = "Show FPS";
        fps_item.description = "Frames shown per second, in a corner of the screen.";
        fps_item.type        = RECOMP_RUNTIME_UI_BOOL;
        runtime_ui_extras.push_back(fps_item);

        if (opts.ui_extra_items && opts.ui_extra_item_count) {
            const auto* game_items =
                static_cast<const RecompRuntimeUiItem*>(opts.ui_extra_items);
            runtime_ui_extras.insert(runtime_ui_extras.end(), game_items,
                                     game_items + opts.ui_extra_item_count);
        }
        runtime_ui_config.extra_items      = runtime_ui_extras.data();
        runtime_ui_config.extra_item_count = runtime_ui_extras.size();

        runtime_ui_context.ui =
            recomp_runtime_ui_create_standard(&runtime_ui_config);
        win.set_runtime_ui(runtime_ui_context.ui);
#endif
        sync_resize_driven_view();
        if (live_fb.empty()) live_fb.assign(ppu.render_bytes(), 0);
        pacer.emplace();  // paces to the GBA's 59.7275 Hz by default
        pacer->set_uncapped(args.uncapped); // no frame skipping/audio suppression
    }

    // Host-window save-state slots: the ROM path with a .stateN extension.
    // Shift+F1..F9 writes slots 1..9 and F1..F9 restores them; a runtime menu
    // may additionally expose slot 10 without changing the established
    // function-key shortcut scheme. --state-dir <dir> moves them to
    // <dir>/state<N> (the browser keeps them under /saves/<rom sha1>).
    auto slot_path = [&](int slot) -> std::string {
        if (!args.state_dir.empty()) {
            return (std::filesystem::path(args.state_dir) /
                    ("state" + std::to_string(slot))).string();
        }
        std::filesystem::path p(args.rom);
        p.replace_extension(".state" + std::to_string(slot));
        return p.string();
    };
    // Mobile suspend: a state written whenever the OS backgrounds the app,
    // plus a marker that exists only while the app is suspended. If the OS
    // kills the process in the background the marker survives, and the next
    // launch resumes exactly where the player left (RunOptions opt-in).
    auto suspend_state_path = [&]() -> std::string {
        if (!args.state_dir.empty()) {
            return (std::filesystem::path(args.state_dir) /
                    "suspend.state")
                .string();
        }
        std::filesystem::path p(args.rom);
        p.replace_extension(".suspend.state");
        return p.string();
    };
    auto suspend_marker_path = [&]() -> std::string {
        if (!args.state_dir.empty()) {
            return (std::filesystem::path(args.state_dir) /
                    "suspend.pending")
                .string();
        }
        std::filesystem::path p(args.rom);
        p.replace_extension(".suspend.pending");
        return p.string();
    };
    auto clear_suspend_marker = [&]() {
        std::error_code ec;
        std::filesystem::remove(suspend_marker_path(), ec);
    };
    bool suspend_on_exit = false;  // OS termination keeps the marker

    struct RewindPoint {
        uint64_t frame = 0;
        std::vector<uint8_t> state;
    };
    std::deque<RewindPoint> rewind_history;
    const uint64_t rewind_interval = std::max<uint64_t>(
        1, opts.rewind_capture_interval_frames);
    const std::size_t rewind_capacity = opts.rewind_history_seconds == 0
        ? 0
        : static_cast<std::size_t>(
              (static_cast<uint64_t>(opts.rewind_history_seconds) * 60u +
               rewind_interval - 1u) / rewind_interval + 1u);
    uint64_t next_rewind_capture_frame = ppu.frame_count();

    auto assist_tools_enabled = [&]() -> bool {
#if defined(GBARECOMP_RUNTIME_UI)
        return !opts.expose_assist_tools ||
               runtime_ui_context.assist_tools_enabled;
#else
        return !opts.expose_assist_tools || win.assist_tools_enabled();
#endif
    };
    bool fast_forward_active = false;
    int fast_forward_multiplier = std::clamp(
        win.fast_forward_multiplier(), 2, 10);
    auto capture_rewind_point = [&]() {
        if (!rewind_capacity || !assist_tools_enabled()) return;
        const uint64_t frame = ppu.frame_count();
        if (frame < next_rewind_capture_frame) return;
        RewindPoint point;
        point.frame = frame;
        std::string e;
        if (!do_savestate_save_bytes(point.state, e)) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] rewind capture failed: %s\n",
                         e.c_str());
            next_rewind_capture_frame = frame + rewind_interval;
            return;
        }
        rewind_history.push_back(std::move(point));
        while (rewind_history.size() > rewind_capacity)
            rewind_history.pop_front();
        next_rewind_capture_frame = frame + rewind_interval;
    };

    // Always-on diagnostic replay (configured once present-in-place is known;
    // see docs/DIAGNOSTIC_REPLAY.md). Declared here so host input handling can
    // yield to playback.
    DiagnosticReplay diag;
    // True while the windowed outer loop polls host events between frame
    // boundaries. A capture applies guest-visible input only at frame
    // boundaries, the points playback reproduces exactly.
    bool pump_mid_frame = false;

    // Optional frame-indexed KEYINPUT trace. Interactive discovery records
    // every observed key-state change and flushes it immediately; strict
    // acceptance can replay the frame-indexed trace from the same initial
    // SRAM. The trace is input evidence only and never reads or steers guest
    // state.
    struct InputTraceEvent {
        uint64_t frame = 0;
        uint16_t keyinput = 0x03FFu;
    };
    const char* input_record_env = std::getenv("GBARECOMP_INPUT_RECORD");
    const char* input_replay_env = std::getenv("GBARECOMP_INPUT_REPLAY");
    const bool input_record_requested = input_record_env && input_record_env[0];
    std::vector<gbarecomp::capture::InputEvent> capture_script;
    if (!gbarecomp::capture::load_script(&capture_script)) {
        runtime_shutdown();
        return 1;
    }
    gbarecomp::capture::set_png_writer(&write_png);
    const bool capture_script_requested = !capture_script.empty();
    const bool input_replay_requested =
        (input_replay_env && input_replay_env[0]) || capture_script_requested;
    uint64_t input_replay_base = 0;  // capture scripts count from the first run frame
    if (input_record_requested && input_replay_requested) {
        std::fprintf(stderr,
                     "[gbarecomp:runtime] GBARECOMP_INPUT_RECORD and "
                     "GBARECOMP_INPUT_REPLAY are mutually exclusive\n");
        runtime_shutdown();
        return 1;
    }

    std::ofstream input_record_stream;
    bool input_record_have_value = false;
    uint16_t input_record_last_value = 0x03FFu;
    if (input_record_requested) {
        input_record_stream.open(input_record_env,
                                 std::ios::out | std::ios::trunc);
        if (!input_record_stream) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] could not create input trace %s\n",
                         input_record_env);
            runtime_shutdown();
            return 1;
        }
        input_record_stream << "# gbarecomp-keyinput-v1\n";
        input_record_stream << "# frame,keyinput_active_low\n";
        input_record_stream.flush();
        if (!args.quiet)
            std::printf("input_record=ENABLED path=\"%s\"\n", input_record_env);
    }

    std::vector<InputTraceEvent> input_replay_events;
    std::size_t input_replay_index = 0;
    if (capture_script_requested) {
        for (const auto& e : capture_script)
            input_replay_events.push_back({e.frame, e.keyinput});
    } else if (input_replay_requested) {
        std::ifstream replay(input_replay_env);
        if (!replay) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] could not open input trace %s\n",
                         input_replay_env);
            runtime_shutdown();
            return 1;
        }
        std::string line;
        uint64_t previous_frame = 0;
        bool have_previous = false;
        while (std::getline(replay, line)) {
            if (line.empty() || line[0] == '#') continue;
            unsigned long long frame = 0;
            unsigned keyinput = 0;
            if (std::sscanf(line.c_str(), "%llu,0x%x", &frame, &keyinput) != 2 ||
                keyinput > 0x03FFu ||
                (have_previous && frame < previous_frame)) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] invalid input trace line: %s\n",
                             line.c_str());
                runtime_shutdown();
                return 1;
            }
            input_replay_events.push_back(
                {static_cast<uint64_t>(frame), static_cast<uint16_t>(keyinput)});
            previous_frame = static_cast<uint64_t>(frame);
            have_previous = true;
        }
        if (input_replay_events.empty()) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] input trace has no events: %s\n",
                         input_replay_env);
            runtime_shutdown();
            return 1;
        }
        if (!args.quiet)
            std::printf("input_replay=ENABLED path=\"%s\" events=%zu\n",
                        input_replay_env, input_replay_events.size());
    } else if (!args.quiet) {
        std::printf("input_replay=DISABLED\n");
    }

    auto apply_input_replay = [&]() {
        if (!input_replay_requested) return;
        const uint64_t frame = ppu.frame_count() - input_replay_base;
        while (input_replay_index + 1 < input_replay_events.size() &&
               input_replay_events[input_replay_index + 1].frame <= frame) {
            ++input_replay_index;
        }
        if (input_replay_events[input_replay_index].frame <= frame)
            bus.io().set_keyinput(
                input_replay_events[input_replay_index].keyinput);
    };

    // Optional monotonic-pump Assist action script for automated validation.
    // It exercises the same runtime save/load, fast-forward, and rewind paths
    // as HostWindow input without depending on desktop focus or synthetic OS
    // modifier state. Format:
    //   GBARECOMP_ASSIST_SCRIPT="1:fast_on;600:fast_off;620:save1;"
    //                           "700:load1;800:rewind"
    // "filter=<saved option value>" and "filter=off" change the Pixel
    // Smoothing choice between two presented frames.
    // Pump indices never move backward when a state is loaded, so a script
    // cannot accidentally replay earlier actions after a restore.
    enum class AssistScriptAction {
        FastOn,
        FastOff,
        Save,
        Load,
        Rewind,
        Filter,
    };
    struct AssistScriptEvent {
        uint64_t pump = 0;
        AssistScriptAction action = AssistScriptAction::FastOff;
        int slot = 0;
        std::string label;
    };
    std::vector<AssistScriptEvent> assist_script_events;
    std::size_t assist_script_index = 0;
    uint64_t assist_script_pump = 0;
    bool assist_script_fast = false;
    if (const char* env = std::getenv("GBARECOMP_ASSIST_SCRIPT");
        env && env[0]) {
        const std::string script(env);
        std::size_t start = 0;
        uint64_t previous_pump = 0;
        while (start < script.size()) {
            const std::size_t end = script.find(';', start);
            const std::string token = script.substr(
                start, end == std::string::npos ? std::string::npos
                                                : end - start);
            const std::size_t colon = token.find(':');
            char* pump_end = nullptr;
            const unsigned long long pump = colon == std::string::npos
                ? 0 : std::strtoull(token.c_str(), &pump_end, 10);
            const bool pump_valid =
                colon != std::string::npos && pump > 0 &&
                pump_end == token.c_str() + colon && pump >= previous_pump;
            const std::string action = colon == std::string::npos
                ? std::string{} : token.substr(colon + 1);
            AssistScriptEvent event;
            event.pump = static_cast<uint64_t>(pump);
            event.label = action;
            bool action_valid = true;
            if (action == "fast_on") {
                event.action = AssistScriptAction::FastOn;
            } else if (action == "fast_off") {
                event.action = AssistScriptAction::FastOff;
            } else if (action == "rewind") {
                event.action = AssistScriptAction::Rewind;
            } else if (action.rfind("save", 0) == 0 ||
                       action.rfind("load", 0) == 0) {
                const bool save = action.rfind("save", 0) == 0;
                const char* slot_text = action.c_str() + 4;
                char* slot_end = nullptr;
                const long slot = std::strtol(slot_text, &slot_end, 10);
                action_valid = slot_end != slot_text && *slot_end == '\0' &&
                               slot >= 1 && slot <= 10;
                event.action = save ? AssistScriptAction::Save
                                    : AssistScriptAction::Load;
                event.slot = static_cast<int>(slot);
#if defined(GBARECOMP_ENABLE_PIXEL_FILTERS)
            } else if (action.rfind("filter=", 0) == 0) {
                const char* id = action.c_str() + 7;
                const PixelFilterKind kind = pixel_filter_from_option(id, PixelFilterKind::Off);
                action_valid = kind != PixelFilterKind::Off || std::strcmp(id, "off") == 0;
                event.action = AssistScriptAction::Filter;
                event.slot = static_cast<int>(kind);
#endif
            } else {
                action_valid = false;
            }
            if (!pump_valid || !action_valid) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] invalid Assist script "
                             "event: %s\n", token.c_str());
                runtime_shutdown();
                return 1;
            }
            assist_script_events.push_back(std::move(event));
            previous_pump = static_cast<uint64_t>(pump);
            if (end == std::string::npos) break;
            start = end + 1;
        }
        if (!args.quiet)
            std::printf("assist_script=ENABLED events=%zu\n",
                        assist_script_events.size());
    }

#ifdef GBARECOMP_DESKTOP_REVIEW
    ReviewSession review;
    if (args.window && !input_replay_requested && !diag.playing() && !observer) {
        review.frame = [&] { return ppu.frame_count(); };
        review.paused = [&] { return host_paused; };
        review.pause = [&](bool paused) {
            host_paused = paused;
            win.reset_audio();
            bus.audio().discard_playback();
            if (pacer) pacer->reset();
        };
        review.restore = [&](const std::string& path, std::string& detail) {
            if (!do_savestate_load(path, detail)) return false;
            (void)sync_resize_driven_view();
            runtime_request_present_unwind();
            last_presented_frame = ppu.frame_count() - 1;
            if (pacer) pacer->reset();
            return true;
        };
        review.render = [&](HostWindow::ReviewImage& image) {
            win.review_image = &image;
            present_live_frame();
            win.review_image = nullptr;
        };
        review.quit = [&] { host_quit = true; };
        if (!review.start()) return 1;
    }
#endif
    auto pump_host_input = [&]() {
        if (!args.window) return;
#ifdef GBARECOMP_DESKTOP_REVIEW
        review.poll();
#endif
        capture_rewind_point();
        if (observer_exited.load()) host_quit = true;
        auto ev = win.pump();
        if (observer) {
            observer_mailbox.poll([&](const std::string& command,
                                     recomp::diagnostics::MailboxReply& reply) {
                reply.assign(debug::TcpDebugServer::execute(observer_context, command));
            });
        }
        ++assist_script_pump;
        while (assist_script_index < assist_script_events.size() &&
               assist_script_events[assist_script_index].pump <=
                   assist_script_pump) {
            const AssistScriptEvent& event =
                assist_script_events[assist_script_index++];
            switch (event.action) {
                case AssistScriptAction::FastOn:
                    assist_script_fast = true;
                    break;
                case AssistScriptAction::FastOff:
                    assist_script_fast = false;
                    break;
                case AssistScriptAction::Save:
                    ev.save_slot = event.slot;
                    break;
                case AssistScriptAction::Load:
                    ev.load_slot = event.slot;
                    break;
                case AssistScriptAction::Rewind:
                    ev.rewind = true;
                    break;
                case AssistScriptAction::Filter:
#if defined(GBARECOMP_ENABLE_PIXEL_FILTERS)
                    set_pixel_filter(static_cast<PixelFilterKind>(event.slot));
#endif
                    break;
            }
            std::printf("assist_script_event pump=%llu host_ms=%.1f action=%s\n",
                        static_cast<unsigned long long>(event.pump),
                        std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now().time_since_epoch()).count(),
                        event.label.c_str());
            std::fflush(stdout);
        }
        ev.fast_forward = ev.fast_forward || assist_script_fast;
        // Recorded inputs own the guest during diagnostic playback.
        const bool sim_inputs_locked = input_replay_requested || diag.playing() ||
                                       (pump_mid_frame && diag.recording());
        if (!sim_inputs_locked) bus.io().set_keyinput(ev.keyinput);
        if (bus.gyro().active() && !sim_inputs_locked) {
            // Mouse-drag is angular velocity, not absolute angle: moving while
            // held produces rotation and holding still returns to center.
            const float raw_offset = ev.mouse_gyro_active
                ? static_cast<float>(ev.gyro_delta_x * 25)
                : -ev.gyro_rate_z * 128.0f;
            bus.gyro().set_sample_offset(std::clamp(
                static_cast<int>(raw_offset * args.gyro_sensitivity *
                                 gyro_sensitivity_calibration),
                -0x600, 0x600));
        }
        // Record the COMPOSED register (host keys AND any touch-policy
        // synthesis) so a replay reproduces exactly what the guest read,
        // without needing the policy or the touches that drove it.
        const uint16_t recorded_keys = bus.io().composed_keyinput();
        if (input_record_requested &&
            (!input_record_have_value || recorded_keys != input_record_last_value)) {
            char row[64];
            std::snprintf(row, sizeof(row), "%llu,0x%04X\n",
                          static_cast<unsigned long long>(ppu.frame_count()),
                          static_cast<unsigned>(recorded_keys));
            input_record_stream << row;
            input_record_stream.flush();
            input_record_have_value = true;
            input_record_last_value = recorded_keys;
        }
        if (ev.quit) host_quit = true;
        if (ev.enter_background || ev.terminating) {
            // The OS may kill a backgrounded app without further notice:
            // persist the cartridge save, a suspend state and the session's
            // diagnostic rings now.
            const bool saved = flush_save_notify();
            bus.audio().log_shadow_summary(ev.terminating ? "terminating" : "background");
            write_session_diagnostics(opts, ev.terminating ? "terminating" : "background",
                                      ppu.frame_count());
            std::string e;
            const std::string state_path = suspend_state_path();
            // A session stopped before its first frame has nothing to keep;
            // its state would overwrite the previous session's suspend state
            // (and the marker the next launch resumes from).
            const bool ran = ppu.frame_count() > 0;
            const bool suspended = ran && do_savestate_save(state_path, e);
            if (!ran) e = "no frame run, previous state kept";
            if (suspended) {
                write_suspend_marker(suspend_marker_path(), args.save_path, ppu.frame_count());
            }
            if (ev.terminating) suspend_on_exit = suspended || !ran;
            std::fprintf(stderr,
                         "[gbarecomp:runtime] %s: save=%s suspend_state=%s%s%s\n",
                         ev.terminating ? "terminating" : "entering background",
                         saved ? "flushed" : "FAILED",
                         suspended ? state_path.c_str() : "FAILED ",
                         suspended ? "" : e.c_str(), "");
            std::fflush(stderr);
            if (ev.enter_background && !ev.terminating) {
                if (win.wait_for_foreground()) {
                    // Live again: the suspend state is only a crash guard.
                    clear_suspend_marker();
                    if (pacer) pacer->reset();
                } else {
                    // Destroyed while suspended (swiped away, or the Activity
                    // finished): nothing ran since the state was written, so
                    // the next launch resumes it.
                    host_quit = true;
                    suspend_on_exit = suspended || !ran;
                }
            }
        }
        if (diag.playing()) {
            ev.solar_live = false;
            ev.solar_brighter = ev.solar_dimmer = false;
        }
        if (bus.solar().active() && ev.solar_live) {
            // Release the manual override; the game's light source resumes.
            g_solar_override_step.store(kSolarNoOverride,
                                        std::memory_order_relaxed);
            std::printf("solar_override=off (%s)\n",
                        g_solar_game_provider ? "game provider resumes"
                                              : "no provider, sensor dark");
            std::fflush(stdout);
        } else if (bus.solar().active() &&
                   ev.solar_brighter != ev.solar_dimmer) {
            // Step -> brightness, shaped from measured in-game gauge response
            // rather than spread evenly over 0..255. An even spread wastes half
            // the range: Boktai's gauge saturates at brightness ~159. It is also
            // very steep at the bottom — 0 gives an empty gauge but 31 already
            // gives 4 of 8 bars — so the low end gets finer steps.
            //
            // Observed (linear map, 8 gauge bars): 0->0, 31->4, 63->5, 95->6,
            // 127->7, 159->full, and 191/223/255 indistinguishable from 159.
            int step = g_solar_override_step.load(std::memory_order_relaxed);
            if (ev.solar_brighter)
                step = step == kSolarNoOverride ? 0 : std::min(step + 1, 8);
            else
                step = step == kSolarNoOverride ? 8 : std::max(step - 1, 0);
            g_solar_override_step.store(step, std::memory_order_relaxed);
            std::printf("solar_level=%d/9 brightness=%u (override; "
                        "SolarLive releases)\n",
                        step + 1, kSolarSteps[step]);
            std::fflush(stdout);
        }
        bool fast_forward_latched = false;
#if defined(GBARECOMP_RUNTIME_UI)
        fast_forward_latched = runtime_ui_context.fast_forward_latched;
        fast_forward_multiplier = std::clamp(
            runtime_ui_context.fast_forward_multiplier, 2, 10);
#else
        fast_forward_multiplier = std::clamp(
            win.fast_forward_multiplier(), 2, 10);
#endif
        fast_forward_active = assist_tools_enabled() &&
                              (ev.fast_forward || fast_forward_latched);
        // System hotkeys (config.ini [KeyMap], rebindable in the launcher).
        if (ev.toggle_fullscreen) {
            // Toggle between windowed and the configured mode. A session
            // launched windowed (args.fullscreen == 0) defaults its on-mode
            // to borderless (1); a session launched into a specific mode
            // toggles back into that same mode.
            const int on_mode = args.fullscreen ? args.fullscreen : 1;
            win.set_fullscreen(win.fullscreen() ? 0 : on_mode);
        }
        if (ev.window_bigger)  win.adjust_scale(+1);
        if (ev.window_smaller) win.adjust_scale(-1);
        if (ev.volume_up)   win.set_volume(win.volume() + 10);
        if (ev.volume_down) win.set_volume(win.volume() - 10);
        if (ev.toggle_fps)  win.set_fps_readout(!win.fps_readout());
        if (ev.toggle_pause) {
            host_paused = !host_paused;
            // Realign the pacer on unpause so it doesn't burn the
            // accumulated wall-clock lag catching up.
            if (!host_paused && pacer) pacer->reset();
        }
#if defined(GBARECOMP_RUNTIME_UI)
        // Fold a menu request into the hotkey path so save/load has exactly
        // one implementation regardless of how the player asked for it.
        if (runtime_ui_context.pending_save_slot) {
            ev.save_slot = runtime_ui_context.pending_save_slot;
            runtime_ui_context.pending_save_slot = 0;
        }
        if (runtime_ui_context.pending_load_slot) {
            ev.load_slot = runtime_ui_context.pending_load_slot;
            runtime_ui_context.pending_load_slot = 0;
        }
        if (runtime_ui_context.pending_quit) {
            runtime_ui_context.pending_quit = false;
            host_quit = true;
        }
#endif
        if (opts.expose_assist_tools && !assist_tools_enabled()) {
            ev.save_slot = 0;
            ev.load_slot = 0;
        }
        if (diag.playing()) {
            // A state restore would desynchronize the recorded session.
            ev.load_slot = 0;
            ev.rewind = false;
#if defined(GBARECOMP_RUNTIME_UI)
            runtime_ui_context.pending_load_slot = 0;
            runtime_ui_context.pending_rewind = false;
#endif
        }
        if (ev.save_slot) {
            std::string path = slot_path(ev.save_slot);
            std::string e;
            const bool saved = do_savestate_save(path, e);
            if (saved) {
                std::printf("savestate_saved slot=%d path=\"%s\"\n",
                            ev.save_slot, path.c_str());
                std::fflush(stdout);
            } else {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] savestate save (slot %d) "
                             "failed: %s\n", ev.save_slot, e.c_str());
            }
#if defined(GBARECOMP_WEB_HOST)
            web_notify_storage_write(WebStorageWrite::State, saved);
#endif
        }
        if (ev.load_slot) {
            std::string path = slot_path(ev.load_slot);
            std::string e;
            if (do_savestate_load(path, e)) {
                // The snapshot contract is a clean dispatch boundary. Inside
                // the present-in-place hook the guest is mid-dispatch, so the
                // restored machine redispatches from its PC instead of
                // resuming in the pre-restore host call chain.
                runtime_request_present_unwind();
                std::printf("savestate_loaded slot=%d path=\"%s\" pc=0x%08x "
                            "frame=%llu\n", ev.load_slot, path.c_str(),
                            g_cpu.R[15],
                            static_cast<unsigned long long>(ppu.frame_count()));
                std::fflush(stdout);
                // Force the next iteration to re-present the restored
                // frame instead of waiting for frame_count to advance.
                last_presented_frame = ppu.frame_count() - 1;
                // The load jumped guest time; realign the pacer so it
                // doesn't burn the accumulated lag catching up.
                if (pacer) pacer->reset();
                rewind_history.clear();
                next_rewind_capture_frame = ppu.frame_count();
            } else {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] savestate load (slot %d) "
                             "failed: %s\n", ev.load_slot, e.c_str());
            }
        }
        bool rewind_requested = ev.rewind;
#if defined(GBARECOMP_RUNTIME_UI)
        rewind_requested = rewind_requested ||
                           runtime_ui_context.pending_rewind;
        runtime_ui_context.pending_rewind = false;
#endif
        if (rewind_requested && assist_tools_enabled()) {
            const uint64_t current = ppu.frame_count();
            const uint64_t target = current > 60 ? current - 60 : 0;
            std::size_t target_index = rewind_history.size();
            for (std::size_t i = rewind_history.size(); i > 0; --i) {
                if (rewind_history[i - 1].frame <= target) {
                    target_index = i - 1;
                    break;
                }
            }
            if (target_index == rewind_history.size()) {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] rewind history is not "
                             "ready yet\n");
            } else {
                std::string e;
                if (do_savestate_load_bytes(
                        rewind_history[target_index].state, e)) {
                    runtime_request_present_unwind();  // see slot load above
                    while (rewind_history.size() > target_index + 1)
                        rewind_history.pop_back();
                    last_presented_frame = ppu.frame_count() - 1;
                    next_rewind_capture_frame =
                        ppu.frame_count() + rewind_interval;
                    if (pacer) pacer->reset();
                    std::printf("rewind_loaded frame=%llu\n",
                                static_cast<unsigned long long>(
                                    ppu.frame_count()));
                    std::fflush(stdout);
                } else {
                    std::fprintf(stderr,
                                 "[gbarecomp:runtime] rewind failed: %s\n",
                                 e.c_str());
                }
            }
        }
    };

    // Battery-save auto-flush, shared by the outer loop and the windowed
    // present-in-place hook. A crash or forced kill must not lose a session's
    // progress, but one in-game save is a multi-second burst of flash/SRAM
    // writes, so the file is written once the game has left save memory
    // untouched for kSaveSettleFrames (~1 s): one complete write per save,
    // never a snapshot of a half-written sector. A game that never stops
    // writing is still flushed every kSaveMaxDelayFrames (~10 s). Idle play
    // never writes. After an attempt (even a failed one) both clocks restart,
    // so an unwritable save path is retried at the same pace, not every frame.
    // flush_save() writes atomically and clears the dirty flag.
    constexpr uint64_t kSaveSettleFrames = 60;
    constexpr uint64_t kSaveMaxDelayFrames = 600;
    uint64_t save_seen_seq = bus.save().write_seq();
    uint64_t save_last_change_frame = ppu.frame_count();
    uint64_t save_dirty_since_frame = ppu.frame_count();
    bool save_pending = false;
    // Desktop autosave crash guard (RunOptions::autosave_interval_seconds).
    // It feeds the existing suspend state + marker that
    // resume_suspend_state_on_launch already understands: a clean exit clears
    // the marker, an unclean exit leaves it, and the next launch resumes from
    // the last snapshot. Interactive windowed play only: headless, --tcp,
    // --load-state, input-replay and diagnostic-replay sessions never touch the
    // suspend files, and a game without resume never pays for snapshots
    // nobody reads.
    const bool autosave_on =
        opts.autosave_interval_seconds > 0 &&
        opts.resume_suspend_state_on_launch && args.window &&
        args.tcp_port <= 0 && args.load_state.empty() &&
        !input_replay_requested && args.replay_diagnostic.empty();
    const uint64_t autosave_interval_frames = autosave_on
        ? static_cast<uint64_t>(opts.autosave_interval_seconds) * 60u : 0;
    uint64_t next_autosave_frame = ppu.frame_count() + autosave_interval_frames;
    bool autosave_failure_logged = false;
    auto autosave_now = [&](uint64_t frame) {
        std::string e;
        if (do_savestate_save(suspend_state_path(), e)) {
            if (!write_suspend_marker(suspend_marker_path(), args.save_path, frame))
                std::fprintf(stderr, "[gbarecomp:runtime] autosave marker FAILED\n");
            autosave_failure_logged = false;
        } else if (!autosave_failure_logged) {
            std::fprintf(stderr, "[gbarecomp:runtime] autosave FAILED: %s\n",
                         e.c_str());
            autosave_failure_logged = true;
        }
        next_autosave_frame = frame + autosave_interval_frames;
    };
    auto maybe_flush_battery = [&](uint64_t frame) {
        if (autosave_on && frame >= next_autosave_frame) autosave_now(frame);
        if (!bus.save().dirty()) {
            save_pending = false;
            return;
        }
        if (!save_pending) {
            save_pending = true;
            save_dirty_since_frame = frame;
            save_last_change_frame = frame;
        }
        const uint64_t seq = bus.save().write_seq();
        if (seq != save_seen_seq) {
            save_seen_seq = seq;
            save_last_change_frame = frame;
        }
        if (frame - save_last_change_frame >= kSaveSettleFrames ||
            frame - save_dirty_since_frame >= kSaveMaxDelayFrames) {
            flush_save_notify();
            save_last_change_frame = frame;
            save_dirty_since_frame = frame;
            // A resumed snapshot restores its own save RAM, which the next
            // flush writes back to disk. Refresh the snapshot with every
            // battery flush so resuming can never roll back a newer save.
            if (autosave_on) autosave_now(frame);
        }
    };
    uint64_t host_audio_state_epoch = g_runtime_state_epoch;
    auto drain_host_audio = [&]() {
        int16_t audio_buf[2048 * 2];
        if (host_audio_state_epoch != g_runtime_state_epoch) {
            // State restore owns audio invalidation through this epoch. Keep
            // load/rewind command handlers free of direct reset_audio() calls.
            win.reset_audio();
            host_audio_state_epoch = g_runtime_state_epoch;
        }
#if defined(GBARECOMP_WEB_HOST)
        // Bounded work, including 262144 Hz source frames and rate transitions.
        for (int budget = 0; budget < 16; ++budget) {
            uint32_t rate = 0;
            const auto n = bus.audio().drain_stereo_sample_block(audio_buf, 2048, rate);
            if (!n) break;
            if (!fast_forward_active) {
                gba_mod_audio_mix_stereo_at_rate(audio_buf, n, rate);
                win.push_audio_stereo_block(audio_buf, n, rate);
            }
        }
#else
        uint32_t rate = 0;
        const auto n = bus.audio().drain_stereo_sample_block(audio_buf, 2048, rate);
        if (n && !fast_forward_active) {
            gba_mod_audio_mix_stereo_at_rate(audio_buf, n, rate);
            win.push_audio_stereo_block(audio_buf, n, rate);
        }
#endif
    };
    auto service_host_pause = [&]() {
        bool waited = false;
        while (!host_quit && args.window && (host_paused
#if defined(GBARECOMP_WEB_HOST)
                || win.auto_paused()
#endif
                )) {
#if defined(GBARECOMP_WEB_HOST)
            win.report_paused(true);
            if (!waited) {
                win.reset_audio();
                // The hook checks the 60-frame debounce before pausing, so a
                // hidden tab would otherwise hold a dirty save only in RAM for
                // as long as it stays hidden. Web only: native pause is unchanged.
                flush_save_notify();
            }
#endif
            waited = true;
            pump_host_input();
#if defined(GBARECOMP_WEB_HOST)
            // The page re-presents its private staging copy; publishing here
            // would count paused frames as new ones.
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
#else
            // Keep the native window (and any runtime UI drawn over the
            // game renderer) alive while the guest is held still.
            present_live_frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
#endif
        }
        if (waited && pacer) pacer->reset();
#if defined(GBARECOMP_WEB_HOST)
        win.report_paused(false);
#endif
        if (waited) { bus.audio().discard_playback(); win.reset_audio(); }
    };

    if (args.window) {
        runtime_set_host_service_hook([&]() { win.service_events(); });
    }
    // Present-in-place (structural fix for frame-boundary resume dispatch-misses).
    // When windowed, register a hook so the per-VBlank frame-present yield presents
    // the frame from INSIDE runtime_should_yield and resumes the guest in place —
    // the guest never unwinds to the runner, so its interrupted interior PC is
    // never re-dispatched (which previously self-healed through the interpreter
    // every frame). Returns true to request quit. TCP and frame-driven
    // input/replay paths leave the hook unset and keep the original
    // unwind-and-redispatch path.
    // Present-in-place is the default for windowed play (validated on busy-spin
    // games AND HALT-based Minish Cap). Escape hatch: GBARECOMP_PRESENT_IN_PLACE=0.
    // Stepped aside while the WIP widescreen sidecar is armed, since that path
    // relies on the per-frame runner loop (which present-in-place bypasses).
    const char* pip_env = std::getenv("GBARECOMP_PRESENT_IN_PLACE");
    const bool present_in_place =
        (pip_env ? pip_env[0] != '0' : opts.present_in_place) && !ws_sidecar_enabled();

    // ── Diagnostic replay: capture (default for interactive play) or playback.
    // Inputs are sampled at the present-in-place VBlank hook, the one frame
    // boundary that is identical in a live session and in playback; sessions
    // without that hook (GBARECOMP_PRESENT_IN_PLACE=0) are not captured.
    const std::filesystem::path diag_exe_path(argc > 0 && argv[0] ? argv[0] : "");
    const std::filesystem::path diag_exe_dir = player_dir;
    const auto player_config = player_config_file(
        player_dir, opts.launcher_config_filename, "config.ini");
    DiagnosticReplayConfig diag_config;
    diag_config.tag = diag_exe_path.stem().string();
    if (diag_config.tag.empty()) diag_config.tag = "gbarecomp";
    diag_config.rom_sha1 = rom_sha1;
    diag_config.engine_revision = diagnostic_engine_revision();
    diag_config.executable_hash = diagnostic_executable_hash();
    diag_config.title = opts.builtin_game_name && *opts.builtin_game_name
        ? opts.builtin_game_name : GBARECOMP_WINDOW_TITLE;
    if (const char* d = std::getenv("GBARECOMP_DIAGNOSTICS_DIR"); d && *d)
        diag_config.directory = d;
    else
        diag_config.directory = (diag_exe_dir / "diagnostics" / "replays").string();
    if (const char* mib = std::getenv("GBARECOMP_DIAGNOSTICS_HISTORY_MIB"); mib && *mib) {
        int n = 0;
        if (parse_int(mib, &n) && n >= 8 && n <= 4096)
            diag_config.history_bytes = static_cast<std::size_t>(n) * 1024u * 1024u;
    }
    diag_config.sidecars = {
        {player_config.string(), ".config.ini"},
        {args.config, ".game.toml"},
        {(diag_exe_dir / "mods" / "state.toml").string(), ".mods.toml"},
        {args.save_path, ".sav"},
    };
    {
        std::string argv_text;
        for (int i = 0; i < argc; ++i) {
            argv_text += argv[i] ? argv[i] : "";
            argv_text += '\n';
        }
        diag_config.inline_sidecars = {{argv_text, ".args.txt"}};
    }
    DiagnosticReplayHost diag_host;
    diag_host.frame = [&]() -> uint64_t { return ppu.frame_count(); };
    diag_host.state_epoch = []() -> uint64_t {
        return static_cast<uint64_t>(g_runtime_state_epoch);
    };
    diag_host.save_state = [&](std::vector<uint8_t>& bytes, std::string& e) {
        return do_savestate_save_bytes(bytes, e);
    };
    diag_host.load_state = [&](const std::vector<uint8_t>& bytes, std::string& e) {
        if (!do_savestate_load_bytes(bytes, e)) return false;
        if (pacer) pacer->reset();
        rewind_history.clear();
        next_rewind_capture_frame = ppu.frame_count();
        return true;
    };
    diag_host.timing_capture = []() {
        RuntimeTimingContext t;
        runtime_capture_timing_context(t);
        char text[160];
        std::snprintf(text, sizeof(text), "%llu %llu %llu %llu %lld",
                      static_cast<unsigned long long>(t.cycles),
                      static_cast<unsigned long long>(t.vblank_starts),
                      static_cast<unsigned long long>(t.yielded_vblank),
                      static_cast<unsigned long long>(t.pending_cycles),
                      static_cast<long long>(t.event_budget));
        return std::string(text);
    };
    diag_host.timing_restore = [](const std::string& text) {
        unsigned long long c = 0, v = 0, y = 0, pc = 0;
        long long budget = 0;
        if (std::sscanf(text.c_str(), "%llu %llu %llu %llu %lld", &c, &v, &y, &pc,
                        &budget) != 5)
            return false;
        RuntimeTimingContext t;
        t.cycles = c;
        t.vblank_starts = v;
        t.yielded_vblank = y;
        t.pending_cycles = pc;
        t.event_budget = budget;
        runtime_restore_timing_values(t);
        return true;
    };
    diag_host.regions = [&](std::vector<DiagnosticRegion>& out) {
        out.clear();
        out.push_back({"EWRAM", bus.ewram_ptr(), 256u * 1024u});
        out.push_back({"IWRAM", bus.iwram_ptr(), 32u * 1024u});
        out.push_back({"CPU", &g_cpu, sizeof(g_cpu)});
        out.push_back({"IO", bus.io().raw(), gba::GbaIo::kIoSize});
        out.push_back({"call-stack", runtime_call_stack_data(),
                       runtime_call_stack_depth() * sizeof(uint32_t), true});
        out.push_back({"VRAM", bus.vram_read_view().data(), 96u * 1024u});
        out.push_back({"palette", bus.pal_ptr(), 1024u});
        out.push_back({"OAM", bus.oam_ptr(), 1024u});
    };
    diag_host.save_memory = [&](std::vector<uint8_t>& out) {
        const auto& save = bus.save();
        if (save.flash_enabled()) out = save.flash_bytes();
        else if (save.eeprom_enabled()) out = save.eeprom_bytes();
        else if (save.sram_enabled()) out = save.sram_bytes();
        else out.clear();
    };
    diag_host.save_write_seq = [&]() -> uint64_t { return bus.save().write_seq(); };
    diag_host.capture_input = [&](DiagnosticFrameInput& in) {
        // The register the guest reads, not the host latch behind it.
        in.keyinput = static_cast<uint16_t>(
            (bus.io().raw()[0x130] | (bus.io().raw()[0x131] << 8)) & 0x03FFu);
        in.gyro = bus.gyro().active() ? bus.gyro().sample_offset() : 0;
        in.solar = bus.solar().active() ? bus.solar().diagnostic_brightness() : -1;
        if (bus.rtc().active()) in.rtc = bus.rtc().diagnostic_host_seconds();
        in.width = static_cast<uint16_t>(ppu.render_width());
        in.height = static_cast<uint16_t>(ppu.render_height());
        in.extra_left = static_cast<uint16_t>(ppu.view_extra_left());
        in.extra_right = static_cast<uint16_t>(ppu.view_extra_right());
        in.extra_top = static_cast<uint16_t>(ppu.view_extra_top());
        in.extra_bottom = static_cast<uint16_t>(ppu.view_extra_bottom());
    };
    diag_host.apply_input = [&](const DiagnosticFrameInput& in) {
        bus.io().set_keyinput(in.keyinput);
        bus.io().set_synthesized_keyinput(0x03FFu);
        if (bus.gyro().active()) bus.gyro().set_sample_offset(in.gyro);
        if (bus.solar().active()) bus.solar().set_diagnostic_brightness(in.solar);
        if (bus.rtc().active() && in.rtc != std::numeric_limits<int64_t>::min())
            bus.rtc().set_diagnostic_host_seconds(in.rtc);
        ViewGeometry geometry;
        geometry.width = in.width;
        geometry.height = in.height;
        geometry.extra_left = in.extra_left;
        geometry.extra_right = in.extra_right;
        geometry.extra_top = in.extra_top;
        geometry.extra_bottom = in.extra_bottom;
        apply_runtime_view_geometry(geometry);
    };
    diag_host.request_unwind = []() { runtime_request_present_unwind(); };
    auto format_heal_keys = [](const std::vector<uint64_t>& keys) {
        std::string text;
        char item[24];
        for (const uint64_t key : keys) {
            std::snprintf(item, sizeof(item), "%s%llx", text.empty() ? "" : " ",
                          static_cast<unsigned long long>(key));
            text += item;
        }
        return text;
    };
    diag_host.heal_adopt = [format_heal_keys]() {
        return format_heal_keys(gbarecomp::overlay_adopt_parked());
    };
    diag_host.heal_active = [format_heal_keys]() {
        return format_heal_keys(gbarecomp::overlay_active_keys());
    };
    diag_host.heal_release = []() {
        gbarecomp::overlay_set_adoption_mode(gbarecomp::OverlayAdoptionMode::Immediate);
    };
    diag_host.heal_set_active = [](const std::string& text, std::string& e) {
        std::vector<uint64_t> keys;
        const char* cursor = text.c_str();
        while (*cursor) {
            char* end = nullptr;
            const unsigned long long key = std::strtoull(cursor, &end, 16);
            if (end == cursor) {
                if (*cursor == ' ') { ++cursor; continue; }
                e = "invalid native-set record";
                return false;
            }
            keys.push_back(static_cast<uint64_t>(key));
            cursor = end;
        }
        return gbarecomp::overlay_replay_set_active(keys, &e);
    };
    if (!args.replay_diagnostic.empty()) {
        if (!present_in_place || args.tcp_port > 0) {
            std::fprintf(stderr, "[gbarecomp:diagnostics] --replay-diagnostic needs "
                                 "present-in-place and no --tcp\n");
            gbarecomp::overlay_loader_shutdown();
            runtime_shutdown();
            return 2;
        }
        if (!diag.start_playback(args.replay_diagnostic, diag_config, diag_host)) {
            gbarecomp::overlay_loader_shutdown();
            runtime_shutdown();
            return 2;
        }
        gbarecomp::overlay_set_adoption_mode(gbarecomp::OverlayAdoptionMode::Replay);
    } else {
        bool want = diagnostic_replay_setting(
            player_config.string(), opts.diagnostic_replay_default);
#if defined(GBARECOMP_ENABLE_MODS)
        // Read only the host preference even when no gameplay catalog was
        // activated. Catalog loading and activation remain disabled in netplay.
        const int saved_recording = mod_runtime_saved_diagnostic_replay_enabled(
            diag_exe_dir / "mods");
        if (saved_recording >= 0) want = saved_recording != 0;
        if (mods_ready && gba_mod_diagnostic_replay_enabled() >= 0)
            want = gba_mod_diagnostic_replay_enabled() != 0;
#endif
        if (const char* e = std::getenv("GBARECOMP_DIAGNOSTICS"); e && *e)
            want = e[0] != '0';
        if (want && !cheats.empty()) {
            std::fprintf(stderr, "[gbarecomp:diagnostics] replay capture disabled "
                                 "while GBARECOMP_CHEATS is active\n");
            want = false;
        }
        // Committed mod programs run at the same frame boundary during
        // recording and replay; the existing mods-state sidecar retains the
        // selected catalog settings. Honor the player's recording choice.
        if (want && args.window && args.tcp_port <= 0) {
            if (present_in_place) {
                if (diag.start_recording(diag_config, diag_host))
                    gbarecomp::overlay_set_adoption_mode(
                        gbarecomp::OverlayAdoptionMode::Boundary);
            } else {
                std::fprintf(stderr, "[gbarecomp:diagnostics] replay capture needs "
                                     "present-in-place; not recording\n");
            }
        }
    }
    // Two boundaries present a windowed game: the hook below, at the first
    // instruction outside an interrupt handler, and the runner loop, after
    // scanline 0. A game that alternates between them, or has a long handler,
    // gets its pictures unevenly: one interval with almost no work, the next
    // with the work of two frames, and that one is late. So each picture is
    // shown and paced once, as soon as its VBlank completes it, and a boundary
    // that finds it shown does only the rest (input, states, the menu), at the
    // same point of the guest's execution as ever.
    bool early_present = false;
    uint64_t shown_vblank = 0, shown_epoch = ~0ull;
    const auto picture_shown = [&] {
        return early_present && shown_vblank == g_runtime_vblank_starts &&
               shown_epoch == g_runtime_state_epoch;
    };
    const auto mark_shown = [&] {
        shown_vblank = g_runtime_vblank_starts;
        shown_epoch = g_runtime_state_epoch;
    };
    // Show, sound and pace, and nothing else: also runs inside a handler.
    const auto show_frame = [&] {
        // After a load, and with the menu or fast forward on, the regular
        // boundary does all of it.
        if (shown_epoch != g_runtime_state_epoch || !ppu.has_latched_framebuffer() ||
            fast_forward_active || host_paused || host_quit || diag.playing()) return;
#if defined(GBARECOMP_RUNTIME_UI)
        if (runtime_ui_context.ui && recomp_runtime_ui_is_open(runtime_ui_context.ui)) return;
#endif
        const uint64_t t0 = FramePhaseRing::now_ns();
        std::memcpy(live_fb.data(), ppu.latched_framebuffer(), ppu.render_bytes());
        present_live_frame();
        const uint64_t t1 = FramePhaseRing::now_ns();
        drain_host_audio();
        const uint64_t t2 = FramePhaseRing::now_ns();
        if (pacer) pacer->wait_for_next_frame();
        frame_phase.early_present_ns += t1 - t0;
        frame_phase.early_audio_ns += t2 - t1;
        frame_phase.early_pacer_ns += FramePhaseRing::now_ns() - t2;
        mark_shown();
    };
    if (args.window && present_in_place) {
        std::fprintf(stderr, "[gbarecomp:runtime] present-in-place ON "
                     "(frame-boundary resume misses eliminated structurally; "
                     "GBARECOMP_PRESENT_IN_PLACE=0 to disable)\n");
#if !defined(GBARECOMP_WEB_HOST) && !defined(GBARECOMP_NATIVE_DRAW_JOBS)
        // GBARECOMP_EARLY_PRESENT=0 waits for the interrupt handler, as before.
        const char* early_env = std::getenv("GBARECOMP_EARLY_PRESENT");
        early_present = !early_env || early_env[0] != '0';
        if (early_present) runtime_set_frame_early_present_hook(show_frame);
#endif
        runtime_set_frame_present_hook([&]() -> bool {
            uint64_t frame = ppu.frame_count();
            // frame_count() steps at scanline 0, so the boundary before may have
            // taken this number already. Nothing else is due, but the picture is new.
            if (early_present && frame == last_presented_frame && !picture_shown()) show_frame();
            if (frame != last_presented_frame) {
                // The previous frame has executed: fingerprint it before any
                // host work at this boundary.
                const bool repeated_boundary = diag.repeated_boundary();
                const uint64_t fp_tp = FramePhaseRing::now_ns();
                diag.frame_end();
                const bool phase_active = frame_phase.active();
                uint64_t fp_t0 = 0;
                uint64_t fp_t1 = 0;
                uint64_t fp_t2 = 0;
                uint64_t fp_t3 = 0;
                uint64_t fp_t4 = 0;
                if (phase_active) fp_t0 = FramePhaseRing::now_ns();
                const bool present_frame = !fast_forward_active ||
                    (frame % static_cast<uint64_t>(
                         fast_forward_multiplier) == 0);
                const bool paced = picture_shown();
                // A resized window is drawn again in its new shape.
                const bool view_changed = present_frame && sync_resize_driven_view();
                const bool show = present_frame && (view_changed || !paced);
                if (show) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
                    if (!ppu.native_draw_frame())
                        std::fill(live_fb.begin(),live_fb.end(),0);
#else
                    if (ppu.has_latched_framebuffer() && !view_changed) {
                        std::memcpy(live_fb.data(), ppu.latched_framebuffer(),
                                    ppu.render_bytes());
                    } else {
                        ppu.render(live_fb.data(), bus.io().read16(0x000),
                                   bus.io().raw(), bus.vram_read_view().data(), bus.oam_ptr(),
                                   bus.pal_ptr());
                    }
#endif
                }
                if (phase_active) fp_t1 = FramePhaseRing::now_ns();
                if (show) { present_live_frame(); mark_shown(); }
                if (phase_active) fp_t2 = FramePhaseRing::now_ns();
                drain_host_audio();
                // Windowed present-in-place stays inside one step_once() for
                // the whole session, so the outer loop's auto-flush never runs.
                maybe_flush_battery(frame);
                if (phase_active) fp_t3 = FramePhaseRing::now_ns();
                pump_mid_frame = repeated_boundary;
                pump_host_input();
                pump_mid_frame = false;
                service_host_pause();
                // Present-in-place can remain inside a single step_once() for
                // the entire windowed session. Advance deterministic replays
                // here as well as in the outer loop so windowed repros exercise
                // the same frame-indexed input as headless acceptance runs.
                if (input_replay_requested && !(repeated_boundary && diag.recording()))
                    apply_input_replay();
                // Every host input for the next frame is final here.
                {
                    const uint64_t fp_db = FramePhaseRing::now_ns();
                    diag.frame_begin('h');
                    frame_phase.diag_begin_ns += FramePhaseRing::now_ns() - fp_db;
                }
                if (diag.playing() && (diag.finished() || diag.failed()))
                    host_quit = true;
                if (phase_active) fp_t4 = FramePhaseRing::now_ns();
                // Banked frames for the pacer: this present covers every guest
                // frame since the last one (normally 1; 2 after a stale-frame
                // skip). The pacer throttles all of them.
                const uint64_t banked_frames = frame - last_presented_frame;
                last_presented_frame = frame;
                if (present_frame) {
                    ++frames_presented;
                    if ((args.frames >= 0 && frames_presented >= args.frames) ||
                        gbarecomp::capture::should_exit())
                        host_quit = true;
                    if (pacer && !paced) pacer->wait_for_next_frame(banked_frames);
                }
                if (phase_active) {
                    frame_phase.record(frame, fp_tp, fp_t0, fp_t1, fp_t2, fp_t3,
                                       fp_t4, FramePhaseRing::now_ns());
                }
            }
            return host_quit;
        });
    }

    // Interactive, frame-limited, and debugger-driven sessions are bounded by
    // their own exit condition. Do not turn the historical INT_MAX/2 fallback
    // into a roughly three-minute session limit on fast interpreter builds.
    // An explicit --steps value remains a deterministic hard cap.
    const bool step_limited = args.steps_set;
    const uint64_t step_budget = step_limited && args.steps > 0
        ? static_cast<uint64_t>(args.steps)
        : (step_limited ? 0 : std::numeric_limits<uint64_t>::max());

    // Headless savestate load (--load-state <path>): boot fresh from the BIOS
    // reset, then restore a saved gameplay state before stepping. Lets a
    // non-windowed run jump straight to gameplay (e.g. to exercise a mid-run
    // self-heal at a deep-gameplay finder gap) without driving blind input
    // through the intro. do_savestate_load realigns the frame counter and
    // re-origins the fingerprint clock at the load point.
    if (!args.load_state.empty()) {
        std::string e;
        if (do_savestate_load(args.load_state, e)) {
            std::printf("savestate_loaded path=\"%s\" pc=0x%08x frame=%llu\n",
                        args.load_state.c_str(), g_cpu.R[15],
                        static_cast<unsigned long long>(ppu.frame_count()));
            std::fflush(stdout);
        } else {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] --load-state \"%s\" failed: %s\n",
                         args.load_state.c_str(), e.c_str());
            gbarecomp::overlay_loader_shutdown();
            runtime_shutdown();
            return 1;
        }
    } else if (opts.resume_suspend_state_on_launch) {
        // The previous session was suspended by the OS and never came back
        // (killed in the background, or swiped away): resume it.
        std::error_code ec;
        if (suspend_marker_matches_battery(suspend_marker_path(), args.save_path) &&
            std::filesystem::exists(suspend_state_path(), ec)) {
            std::string e;
            if (do_savestate_load(suspend_state_path(), e)) {
                std::printf("suspend_resumed path=\"%s\" frame=%llu\n",
                            suspend_state_path().c_str(),
                            static_cast<unsigned long long>(ppu.frame_count()));
                std::fflush(stdout);
                last_presented_frame = ppu.frame_count() - 1;
            } else {
                std::fprintf(stderr,
                             "[gbarecomp:runtime] suspend resume failed: %s "
                             "(booting normally)\n", e.c_str());
            }
            clear_suspend_marker();
        }
    }

    // Deterministic demo-input driver for headless runs (opt-in via
    // GBARECOMP_DEMO_INPUT). A no-input headless run idles on the
    // title/file-select screen and never reaches the indirect-dispatch-
    // heavy gameplay code (e.g. the genuine finder gaps the self-heal
    // surfaces). This synthesizes a reproducible, frame-indexed button
    // track — each button held 6 frames then released 6 (edge-triggered
    // menus need the release) — cycling Start/A to clear menus + select
    // the loaded save, and directions/B to move + interact in-world.
    // Ported from tools/bios_smoke (Stage 0.2) so the input is identical
    // across the interpreter profiler and this recompiled runtime. Has no
    // effect on --window (host keyboard wins) or verify/oracle runs.
    // GBARECOMP_DEMO_INPUT modes: unset = off; "walk" = sustained-direction
    // walker from reset; "campaign" = menu/cutscene track until gameplay then
    // the walker; "campaign-combat" = the same deterministic opening followed
    // by a rightward action-platformer stress track (move/attack/jump/dash);
    // "campaign-traverse" = a more aggressive dash-jump route intended to
    // clear terrain/escort bottlenecks while continuing hardware-only attacks;
    // "campaign-safe" = the same full-height terrain traversal without dash,
    // preserving health by avoiding sustained contact pressure;
    // "campaign-clear" = campaign-safe through the saber handoff, followed by
    // a selectable input-only boss strategy (GBARECOMP_BOSS_STRATEGY);
    // any other value = the menu/masher track.
    const char* demo_env = std::getenv("GBARECOMP_DEMO_INPUT");
    const bool demo_input = !args.window && demo_env != nullptr;
    const bool demo_walk = demo_env && std::strcmp(demo_env, "walk") == 0;
    const bool demo_campaign =
        demo_env && std::strcmp(demo_env, "campaign") == 0;
    const bool demo_campaign_combat =
        demo_env && std::strcmp(demo_env, "campaign-combat") == 0;
    const bool demo_campaign_traverse =
        demo_env && std::strcmp(demo_env, "campaign-traverse") == 0;
    const bool demo_campaign_safe =
        demo_env && std::strcmp(demo_env, "campaign-safe") == 0;
    const bool demo_campaign_clear =
        demo_env && std::strcmp(demo_env, "campaign-clear") == 0;
    const char* boss_strategy_env = std::getenv("GBARECOMP_BOSS_STRATEGY");
    // golem_attempt is the reviewed deterministic route that triggers the
    // opening Golem and reaches the Z-Saber finish attempt. It currently
    // retries rather than proving the kill; other values remain available for
    // input-only route experiments.
    const std::string boss_strategy = boss_strategy_env ? boss_strategy_env : "golem_attempt";
    auto demo_keyinput_for_frame = [](uint64_t frame) -> uint16_t {
        enum : uint16_t {
            KEY_A = 1u << 0, KEY_B = 1u << 1, KEY_START = 1u << 3,
            KEY_RIGHT = 1u << 4, KEY_LEFT = 1u << 5,
            KEY_UP = 1u << 6, KEY_DOWN = 1u << 7,
        };
        static const uint16_t kButtons[] = {
            KEY_START, KEY_A, KEY_A, KEY_DOWN, KEY_A, KEY_RIGHT,
            KEY_B, KEY_A, KEY_LEFT, KEY_A, KEY_UP, KEY_B,
        };
        if (((frame / 6) & 1u) != 0u) return 0x03FFu;  // release phase
        const uint16_t btn = kButtons[(frame / 12) %
            (sizeof(kButtons) / sizeof(kButtons[0]))];
        return static_cast<uint16_t>(0x03FFu & ~btn);  // KEYINPUT active-low
    };
    // Walk track: HOLD one direction long enough to cross a screen (~180
    // frames at ~1px/frame over a 240px screen), cycling R/D/L/U so the
    // player wanders through screen transitions in every direction. A brief
    // A tap every 60 frames dismisses incidental text / transition prompts.
    auto walk_keyinput_for_frame = [](uint64_t frame) -> uint16_t {
        enum : uint16_t {
            KEY_A = 1u << 0, KEY_RIGHT = 1u << 4, KEY_LEFT = 1u << 5,
            KEY_UP = 1u << 6, KEY_DOWN = 1u << 7,
        };
        static const uint16_t kDirs[] = { KEY_RIGHT, KEY_DOWN, KEY_LEFT, KEY_UP };
        constexpr uint64_t kHold = 180;
        uint16_t btn = kDirs[(frame / kHold) % 4];
        if ((frame % 60) < 2) btn |= KEY_A;
        return static_cast<uint16_t>(0x03FFu & ~btn);  // KEYINPUT active-low
    };
    // Generic side-scrolling combat stress track. It uses hardware KEYINPUT
    // only: hold right, pulse B frequently, jump with A, and periodically hold
    // L so games that map it to dash exercise combined movement. Keeping this
    // separate from "campaign" preserves the established oracle replay.
    auto combat_keyinput_for_frame = [](uint64_t frame) -> uint16_t {
        enum : uint16_t {
            KEY_A = 1u << 0, KEY_B = 1u << 1, KEY_L = 1u << 9,
            KEY_RIGHT = 1u << 4,
        };
        uint16_t btn = KEY_RIGHT;
        if ((frame % 12u) < 3u) btn |= KEY_B;
        const uint64_t motion_phase = frame % 180u;
        if (motion_phase < 50u) btn |= KEY_L;
        if (motion_phase >= 30u && motion_phase < 40u) btn |= KEY_A;
        return static_cast<uint16_t>(0x03FFu & ~btn);
    };
    // Traversal stress track: keep forward pressure, dash for most of each
    // cycle, and hold jump long enough to reach full height.  B remains a
    // short edge-triggered pulse so terrain traversal still fights enemies.
    auto traverse_keyinput_for_frame = [](uint64_t frame) -> uint16_t {
        enum : uint16_t {
            KEY_A = 1u << 0, KEY_B = 1u << 1, KEY_L = 1u << 9,
            KEY_RIGHT = 1u << 4,
        };
        uint16_t btn = KEY_RIGHT;
        if ((frame % 10u) < 3u) btn |= KEY_B;
        const uint64_t motion_phase = frame % 120u;
        if (motion_phase < 75u) btn |= KEY_L;
        if (motion_phase >= 18u && motion_phase < 50u) btn |= KEY_A;
        return static_cast<uint16_t>(0x03FFu & ~btn);
    };
    // Safer traversal track: retain the long jumps needed for opening-stage
    // geometry, frequent buster pulses, and steady forward movement, but omit
    // dash so Zero does not continuously force contact with enemies/bosses.
    auto safe_keyinput_for_frame = [](uint64_t frame) -> uint16_t {
        enum : uint16_t {
            KEY_A = 1u << 0, KEY_B = 1u << 1, KEY_RIGHT = 1u << 4,
        };
        uint16_t btn = KEY_RIGHT;
        if ((frame % 10u) < 3u) btn |= KEY_B;
        const uint64_t motion_phase = frame % 120u;
        if (motion_phase >= 18u && motion_phase < 50u) btn |= KEY_A;
        return static_cast<uint16_t>(0x03FFu & ~btn);
    };
    // Opening Golem strategy matrix. This is deterministic KEYINPUT
    // orchestration only: it neither reads nor writes guest state. The route
    // branches after the observed saber-handoff window so experiments share
    // the same LLE approach to the boss.
    auto boss_keyinput_for_frame = [&boss_strategy](uint64_t frame) -> uint16_t {
        enum : uint16_t {
            KEY_A = 1u << 0, KEY_B = 1u << 1,
            KEY_RIGHT = 1u << 4, KEY_LEFT = 1u << 5, KEY_R = 1u << 8,
        };
        uint16_t btn = 0;
        const uint64_t phase = frame % 120u;
        if (boss_strategy == "golem_attempt") {
            // The safe traversal reaches the stable pre-trigger room at local
            // frame 5500. Approach Ciel and advance the scripted loss/handoff,
            // then close a bounded distance and repeatedly use B: the handoff
            // equips Z-Saber as the main weapon for this encounter.
            constexpr uint64_t kTrigger = 5500u;
            if (frame < kTrigger) {
                if (phase >= 18u && phase < 50u) btn |= KEY_A;
                if (phase >= 30u && phase < 38u) btn |= KEY_R;
            } else {
                const uint64_t encounter = frame - kTrigger;
                if (encounter < 54u) {
                    btn |= KEY_RIGHT;
                } else if (encounter < 700u) {
                    if (((encounter - 54u) % 12u) < 4u) btn |= KEY_A;
                } else if (encounter < 4200u) {
                    const uint64_t scripted_phase = (encounter - 700u) % 120u;
                    if (scripted_phase >= 18u && scripted_phase < 50u) btn |= KEY_A;
                    if (scripted_phase >= 30u && scripted_phase < 38u) btn |= KEY_R;
                } else {
                    const uint64_t finish = encounter - 4200u;
                    if (finish < 120u) {
                        if ((finish % 12u) < 4u) btn |= KEY_A;
                    } else {
                        const uint64_t active = finish - 120u;
                        if (active < 70u) btn |= KEY_RIGHT;
                        if (active >= 50u && (active % 12u) < 4u) btn |= KEY_B;
                        const uint64_t finish_phase = active % 120u;
                        if (finish_phase >= 18u && finish_phase < 50u) btn |= KEY_A;
                    }
                }
            }
        } else if (boss_strategy == "stand_fire") {
            if ((frame % 10u) < 3u) btn |= KEY_B;
        } else if (boss_strategy == "jump_fire") {
            if ((frame % 10u) < 3u) btn |= KEY_B;
            if (phase >= 18u && phase < 50u) btn |= KEY_A;
        } else if (boss_strategy == "retreat_jump_fire") {
            if (frame < 180u) btn |= KEY_LEFT;
            if ((frame % 10u) < 3u) btn |= KEY_B;
            if (phase >= 18u && phase < 50u) btn |= KEY_A;
        } else if (boss_strategy == "jump_slash") {
            if (phase >= 18u && phase < 50u) btn |= KEY_A;
            if (phase >= 30u && phase < 36u) btn |= KEY_B;
        } else if (boss_strategy == "charge_jump") {
            // Hold B to charge, then release near the top of a full jump.
            if (phase < 72u) btn |= KEY_B;
            if (phase >= 30u && phase < 66u) btn |= KEY_A;
        } else if (boss_strategy == "saber_jump") {
            if (phase >= 18u && phase < 50u) btn |= KEY_A;
            if (phase >= 30u && phase < 38u) btn |= KEY_R;
        } else if (boss_strategy == "saber_charge_jump") {
            // X gives the Z-Saber in the sub-weapon slot: charge/release R.
            if (phase < 72u) btn |= KEY_R;
            if (phase >= 30u && phase < 66u) btn |= KEY_A;
        } else {  // baseline: retain the safe route's forward pressure.
            btn |= KEY_RIGHT;
            if ((frame % 10u) < 3u) btn |= KEY_B;
            if (phase >= 18u && phase < 50u) btn |= KEY_A;
        }
        return static_cast<uint16_t>(0x03FFu & ~btn);
    };
    uint64_t demo_last_frame = ~uint64_t{0};
    uint64_t sc_last_frame = ~uint64_t{0};  // widescreen sidecar per-frame sync

    // Headless --frames is a count of frames to run from where we start, not
    // an absolute PPU frame index — so a --load-state run executes args.frames
    // more frames past the restored frame counter instead of breaking on the
    // first step when the loaded index already exceeds the cap.
    const uint64_t headless_base_frame = ppu.frame_count();
    if (capture_script_requested) input_replay_base = headless_base_frame;
    // Passive bounded headless runs need no per-frame host work. Keep their
    // guest call stack intact just like windowed play and unwind only after the
    // requested final VBlank. Emerald's IRQ-driven SoundMainRAM mixer is a
    // particularly useful regression: redispatching an interrupted interior
    // PC every frame eventually corrupts its mixer state, while resuming in
    // place follows the hardware control flow.
    //
    // Demo input, input replay, TCP debugging, and widescreen sidecar runs
    // still require the outer loop at each frame boundary.
    const bool passive_headless_present_in_place =
        !args.window && args.frames >= 0 && args.tcp_port <= 0 &&
        !demo_input && !input_replay_requested && present_in_place &&
        !diag.playing();
    if (passive_headless_present_in_place) {
        std::fprintf(stderr, "[gbarecomp:runtime] headless present-in-place ON "
                     "(unwind at final frame only; "
                     "GBARECOMP_PRESENT_IN_PLACE=0 to disable)\n");
        runtime_set_frame_present_hook([&]() -> bool {
            return ppu.frame_count() - headless_base_frame >=
                   static_cast<uint64_t>(args.frames);
        });
    }

    // Headless diagnostic playback visits the same two frame boundaries a
    // windowed capture does (present-in-place hook and runner loop), without
    // presentation.
    auto headless_playback_boundary = [&](char site) {
        const uint64_t frame = ppu.frame_count();
        if (frame == last_presented_frame) return;
        diag.frame_end();
        diag.frame_begin(site);
        last_presented_frame = frame;
        if (diag.finished() || diag.failed()) host_quit = true;
        if (args.frames >= 0 &&
            frame - headless_base_frame >= static_cast<uint64_t>(args.frames))
            host_quit = true;
    };
    if (!args.window && diag.playing()) {
        runtime_set_frame_present_hook([&]() -> bool {
            headless_playback_boundary('h');
            return host_quit;
        });
    }

    // Present-in-place measures host stack growth from the runner frame.
    runtime_mark_present_stack_base();
    int dispatches_since_pump = 0;
    if (input_replay_requested) apply_input_replay();
    if (args.window) pump_host_input();

    // Two timestamps only: normal render/audio/present work stays inside,
    // startup/state restore and exit saves/dumps stay outside the interval.
    const auto gameplay_begin = std::chrono::steady_clock::now();
    for (uint64_t i = 0; i < step_budget && !host_quit; ++i) {
        // Paused: hold the guest still, keep the window alive (input pump,
        // re-present, ~100 Hz idle). Applies to windowed play only.
        service_host_pause();
        if (host_quit) break;
        if (!step_once()) break;
        if (input_replay_requested) {
            // A windowed capture applies guest input only at frame
            // boundaries (below), where playback reapplies it.
            if (!(args.window && diag.recording())) apply_input_replay();
        } else if (demo_input) {
            const uint64_t fc = ppu.frame_count();
            if (fc != demo_last_frame) {
                demo_last_frame = fc;
                // The opening cutscene reaches controllable gameplay near
                // frame 9000 under the deterministic menu/dialogue track.
                // "campaign" switches there to sustained movement so static
                // discovery covers actual rooms instead of repeatedly opening
                // the status menu. This is input-only test orchestration: no
                // guest state or timing is injected.
                constexpr uint64_t kCampaignWalkStart = 9000;
                constexpr uint64_t kCampaignBossStart = 14500;
                const uint16_t keys = demo_walk
                    ? walk_keyinput_for_frame(fc)
                    : (demo_campaign_clear && fc >= kCampaignBossStart)
                        ? boss_keyinput_for_frame(fc - kCampaignBossStart)
                    : (demo_campaign_clear && fc >= kCampaignWalkStart)
                        ? safe_keyinput_for_frame(fc - kCampaignWalkStart)
                    : (demo_campaign_safe && fc >= kCampaignWalkStart)
                        ? safe_keyinput_for_frame(fc - kCampaignWalkStart)
                    : (demo_campaign_traverse && fc >= kCampaignWalkStart)
                        ? traverse_keyinput_for_frame(fc - kCampaignWalkStart)
                    : (demo_campaign_combat && fc >= kCampaignWalkStart)
                        ? combat_keyinput_for_frame(fc - kCampaignWalkStart)
                        : (demo_campaign && fc >= kCampaignWalkStart)
                            ? walk_keyinput_for_frame(fc - kCampaignWalkStart)
                            : demo_keyinput_for_frame(fc);
                bus.io().set_keyinput(keys);
            }
        }
        // Widescreen sidecar: capture the live tilemap ring once per guest
        // frame (no-op unless armed) so resident tiles are cached before the
        // camera evicts them — the always-on substrate for margin injection.
        if (ws_sidecar_enabled()) {
            const uint64_t scf = ppu.frame_count();
            if (scf != sc_last_frame) {
                sc_last_frame = scf;
                // Active mode: render the extended world (incl. never-seen
                // margins) via the guest's own draw — cycle/IRQ-transparent.
                // Only when widescreen is actually on (no point, and avoids any
                // synthetic-draw side effects, when off). Otherwise capture the
                // live ring (eviction).
                if (ws_sidecar_active_mode() && args.view_width > 240)
                    ws_sidecar_active_fill();
                else if (!ws_sidecar_active_mode())
                    ws_sidecar_sync_frame();
            }
        }
        if (!args.window && diag.playing()) headless_playback_boundary('l');
        if (args.window) {
            ++dispatches_since_pump;
            if (dispatches_since_pump >= 512) {
                pump_mid_frame = true;
                pump_host_input();
                pump_mid_frame = false;
                dispatches_since_pump = 0;
            }
            uint64_t frame = ppu.frame_count();
            if (frame != last_presented_frame) {
                // HALT-driven games advance frames here rather than in the
                // present-in-place hook; both boundaries are captured.
                const bool repeated_boundary = diag.repeated_boundary();
                const uint64_t fp_tp = FramePhaseRing::now_ns();
                diag.frame_end();
                const bool phase_active = frame_phase.active();
                uint64_t fp_t0 = 0;
                uint64_t fp_t1 = 0;
                uint64_t fp_t2 = 0;
                uint64_t fp_t3 = 0;
                uint64_t fp_t4 = 0;
                if (phase_active) fp_t0 = FramePhaseRing::now_ns();
                const bool present_frame = !fast_forward_active ||
                    (frame % static_cast<uint64_t>(
                         fast_forward_multiplier) == 0);
                const bool paced = picture_shown();
                // A resized window is drawn again in its new shape.
                const bool view_changed = present_frame && sync_resize_driven_view();
                const bool show = present_frame && (view_changed || !paced);
                if (show) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
                    if (!ppu.native_draw_frame())
                        std::fill(live_fb.begin(),live_fb.end(),0);
#else
                    if (ppu.has_latched_framebuffer() && !view_changed) {
                        std::memcpy(live_fb.data(), ppu.latched_framebuffer(),
                                    ppu.render_bytes());
                    } else {
                        ppu.render(live_fb.data(), bus.io().read16(0x000),
                                   bus.io().raw(), bus.vram_read_view().data(), bus.oam_ptr(),
                                   bus.pal_ptr());
                    }
#endif
                }
                if (phase_active) fp_t1 = FramePhaseRing::now_ns();
                if (show) { present_live_frame(); mark_shown(); }
                // Framedump (capture runs only) is attributed to present_us.
                if (framedump_dir && frame >= framedump_start &&
                    framedump_written < framedump_max) {
                    char p[512];
                    std::snprintf(p, sizeof(p), "%s/f_%06llu.png", framedump_dir,
                                  static_cast<unsigned long long>(frame));
                    write_png(p, live_fb.data(), ppu.render_width(),
                              ppu.render_height());
                    if (++framedump_written >= framedump_max) host_quit = true;
                }
                if (phase_active) fp_t2 = FramePhaseRing::now_ns();
                drain_host_audio();
                if (phase_active) fp_t3 = FramePhaseRing::now_ns();
                pump_mid_frame = repeated_boundary;
                pump_host_input();
                pump_mid_frame = false;
                if (input_replay_requested && !(repeated_boundary && diag.recording()))
                    apply_input_replay();
                {
                    const uint64_t fp_db = FramePhaseRing::now_ns();
                    diag.frame_begin('l');
                    frame_phase.diag_begin_ns += FramePhaseRing::now_ns() - fp_db;
                }
                if (diag.playing() && (diag.finished() || diag.failed()))
                    host_quit = true;
                if (phase_active) fp_t4 = FramePhaseRing::now_ns();
                dispatches_since_pump = 0;
                const uint64_t banked_frames = frame - last_presented_frame;
                last_presented_frame = frame;
                if (present_frame) {
                    ++frames_presented;
                    if ((args.frames >= 0 && frames_presented >= args.frames) ||
                        gbarecomp::capture::should_exit()) {
                        host_quit = true;
                    }
                    // Normal play presents/paces every frame. Fast-forward
                    // runs N guest frames per one paced host presentation,
                    // making its selected multiplier independent of monitor Hz.
                    if (pacer && !paced) pacer->wait_for_next_frame(banked_frames);
                }
                if (phase_active) {
                    frame_phase.record(frame, fp_tp, fp_t0, fp_t1, fp_t2, fp_t3,
                                       fp_t4, FramePhaseRing::now_ns());
                }
            }
        }
        // Differential-oracle WRAM trace fires on frame advance in BOTH windowed
        // and headless modes (the present block above only runs windowed).
        if (wram_trace_log) {
            uint64_t fc_now = ppu.frame_count();
            if (fc_now != wram_last_traced) {
                wram_last_traced = fc_now;
                wram_trace_tick();
            }
        }
        // Battery-save auto-flush (policy at maybe_flush_battery). The TCP
        // debug path keeps exit-only flush.
        maybe_flush_battery(ppu.frame_count());
        if (!args.window && args.frames >= 0 &&
            ppu.frame_count() - headless_base_frame >=
                static_cast<uint64_t>(args.frames)) {
            break;
        }
    }
    gbarecomp::capture::finish();
    const double gameplay_seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - gameplay_begin).count();
    const uint64_t gameplay_end_frame = ppu.frame_count();
    // Drop the present-in-place hook before the captured runner locals (win,
    // pacer, live_fb, …) go out of scope at function return.
    runtime_set_frame_present_hook(nullptr);
    runtime_set_frame_early_present_hook(nullptr);
    runtime_set_host_service_hook(nullptr);
    frame_phase.dump();  // HP-002: CSV of the always-on ring when requested
    std::fprintf(stderr, "[GBA-PATH-AUDIT] phase=exit build=%s execution=%s debug_rings=%d fallback=linked\n",
        GBARECOMP_BUILD_PROFILE, GBARECOMP_EXECUTION_PROFILE, GBARECOMP_DEBUG_RINGS);
    // Path audit: what this build and session actually ran (HLE-HEADROOM A2).
    std::fprintf(stderr,
        "[GBA-PATH-AUDIT] bios=%s firmware_irq_wait=%s bios_build=%s scanline=%s memory=%s "
        "dma_ram=%s hd_sampler=%s presentation=%s mp2k_selection=%s cpu=%s\n",
        gba::bios_hle_mode_name(gba::bios_hle_mode()), args.bios_hle ? "native" : "bios-lle",
        args.bios_hle ? "HLE" : "LLE",
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        "native-owned-frame-gpu-required",
#elif defined(GBARECOMP_ANDROID_LEGACY_RENDERER)
        "android-legacy-software-tile-spans",
#else
        "LLE-per-pixel",
#endif
#if defined(GBARECOMP_NATIVE_MEMORY)
        "HLE",
#else
        "LLE",
#endif
        gba::dma_ram_implementation(), gba::GbaHighResolutionFrame::sampler_implementation(),
        runtime::ColorLut::upload_implementation(),
#if defined(GBARECOMP_MP2K_SELECTION_HLE)
        "native MP2K PCM mixer (supported mono/stereo SoundMainRAM only; other driver work remains guest)",
#else
        "LLE(guest driver)",
#endif
        g_force_interp ? "interpreter" : "static-recompiled");
    std::fprintf(stderr,
        "[GBA-PATH-AUDIT] native_regions=%d native_ram_code_views=%d native_draw_jobs=%d "
        "gpu_hd=%d deferred_hd=%d "
        "diagnostic_replay=%s rewind_seconds=%u fast_forward_multiplier=%d view_width=%u "
        "internal_resolution=%d\n",
#if defined(GBARECOMP_NATIVE_REGIONS)
        1,
#else
        0,
#endif
#if defined(GBARECOMP_NATIVE_RAM_CODE_VIEWS)
        1,
#else
        0,
#endif
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        1,
#else
        0,
#endif
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
        1,
#else
        0,
#endif
#if defined(GBARECOMP_DEFERRED_HD_EXPERIMENT)
        1,
#else
        0,
#endif
        diag.recording() ? "recording" : (diag.playing() ? "playing" : "off"),
        static_cast<unsigned>(opts.rewind_history_seconds), fast_forward_multiplier,
        ppu.render_width(), args.internal_resolution);
    {
        std::uint64_t healed = 0, native_calls = 0, inflight = 0, failed = 0;
        overlay_counters(&healed, &native_calls, &inflight, &failed);
        std::fprintf(stderr,
            "[GBA-PATH-AUDIT] interpreted_insns=%llu healed_native_functions=%llu "
            "healed_native_calls=%llu native_region_insns=%llu swi_bios_lle=%llu "
            "swi_native_hle=%llu firmware_native=%llu dma_unit_words=%llu "
            "dma_bulk_words=%llu runtime_ticks=%llu block_boundaries=%llu bus_calls=%llu\n",
            static_cast<unsigned long long>(self_heal_interpreted_insns()),
            static_cast<unsigned long long>(healed), static_cast<unsigned long long>(native_calls),
#if defined(GBARECOMP_NATIVE_REGIONS)
            static_cast<unsigned long long>(runtime_native_region_instruction_count()),
#else
            0ull,
#endif
            static_cast<unsigned long long>(g_gba_stage.swi_lle),
            static_cast<unsigned long long>(g_gba_stage.swi_hle),
            static_cast<unsigned long long>(g_gba_stage.firmware_hle),
            static_cast<unsigned long long>(g_gba_stage.dma_unit_words),
            static_cast<unsigned long long>(g_gba_stage.dma_bulk_words),
            static_cast<unsigned long long>(g_gba_stage.ticks),
            static_cast<unsigned long long>(g_gba_stage.block_boundaries),
            static_cast<unsigned long long>(g_gba_stage.bus_reads + g_gba_stage.bus_writes));
    }
    frame_phase.report();
    // HP-002: flush the opt-in MMIO write ring (gba_io.cpp) to CSV.
    // GBARECOMP_MMIO_DUMP=<path> arms capture. Offline analysis derives the scanline of
    // each write as (cycle % 280896) / 1232 — e.g. histogramming BG scroll
    // writes by VCOUNT to find mid-frame updates that shear the display.
    if (const char* mmio_dump = std::getenv("GBARECOMP_MMIO_DUMP")) {
        if (*mmio_dump) {
            std::FILE* f = std::fopen(mmio_dump, "w");
            if (f) {
                std::fprintf(f, "idx,cycle,pc,addr,value,size\n");
                const uint64_t oldest = gba::gba_mmio_cap_oldest();
                const uint64_t total = gba::gba_mmio_cap_total();
                gba::MmioCapEntry buf[1024];
                for (uint64_t at = oldest; at < total;) {
                    uint64_t first = 0;
                    const std::size_t got = gba::gba_mmio_cap_query(
                        at, 1024, buf, first);
                    if (!got) break;
                    for (std::size_t i = 0; i < got; ++i) {
                        std::fprintf(f, "%llu,%llu,0x%08x,0x%08x,0x%x,%u\n",
                            static_cast<unsigned long long>(first + i),
                            static_cast<unsigned long long>(buf[i].cycle),
                            buf[i].pc, buf[i].addr, buf[i].value,
                            buf[i].size);
                    }
                    at = first + got;
                }
                std::fclose(f);
                std::fprintf(stderr,
                    "[mmio-dump] wrote %llu..%llu -> %s\n",
                    static_cast<unsigned long long>(oldest),
                    static_cast<unsigned long long>(total), mmio_dump);
            }
        }
    }
    bool gpu_dump_ok = true;
    if (args.window) {
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
        if (const char* path = std::getenv("GBARECOMP_GPU_FRAME_DUMP"); path && *path) {
            std::vector<uint8_t> pixels; unsigned width = 0, height = 0;
            gpu_dump_ok = win.readback_hd(pixels,width,height) && write_png(path,pixels.data(),width,height);
            std::fprintf(stderr,"hd_gpu_readback: success=%u width=%u height=%u\n",
                         unsigned(gpu_dump_ok),width,height);
        }
#endif
#if defined(GBARECOMP_RUNTIME_UI)
        win.set_runtime_ui(nullptr);
        recomp_runtime_ui_destroy(runtime_ui_context.ui);
        runtime_ui_context.ui = nullptr;
#endif
        stop_observer();
    }

    // Keep the GPU context alive through final state/image capture. The web
    // save notification itself does not depend on HostWindow.
    bool save_ok = flush_save_notify();
    bus.audio().log_shadow_summary("exit");
    if (!suspend_on_exit) clear_suspend_marker();
    if (args.frames >= 0) {
        std::printf("%s start_frame=%llu end_frame=%llu presented=%llu "
                    "view_width=%u uncapped=%u seconds=%.6f guest_fps=%.3f present_fps=%.3f\n",
                    args.window ? "bounded_window" : "bounded_run",
                    static_cast<unsigned long long>(headless_base_frame),
                    static_cast<unsigned long long>(gameplay_end_frame),
                    static_cast<unsigned long long>(frames_presented),
                    ppu.render_width(), args.uncapped ? 1u : 0u, gameplay_seconds,
                    gameplay_seconds > 0 ? (gameplay_end_frame - headless_base_frame) / gameplay_seconds : 0,
                    gameplay_seconds > 0 ? frames_presented / gameplay_seconds : 0);
    }
    write_session_diagnostics(opts, "exit", ppu.frame_count());
    // Drain and join the replay writer before the process tears down.
    diag.shutdown();
    int diag_exit = 0;
    if (diag.playing()) {
        if (diag.failed()) diag_exit = 3;
        else if (!diag.finished()) {
            std::fprintf(stderr,
                         "[gbarecomp:diagnostics] replay stopped early after %llu "
                         "matched frames\n",
                         static_cast<unsigned long long>(diag.matched_frames()));
            diag_exit = 4;
        }
    }

    if (!args.dump_state.empty()) {
        std::string error;
        if (!debug::save_state(args.dump_state.c_str(), make_snapshot_ctx(), &error)) {
            std::fprintf(stderr, "Final diagnostic snapshot failed: %s\n", error.c_str());
            return 1;
        }
    }

    if (!args.dump_bmp.empty() || !args.dump_png.empty()) {
        std::vector<uint8_t> fb(ppu.render_bytes(), 0);
        // Widescreen sidecar: populate the extended tilemap (incl. never-seen
        // margins) via the guest's own draw, then force a FRESH render so the
        // wide path reads the filled cache instead of the run-time latched FB.
        bool fresh = false;
        if (ws_sidecar_enabled() && args.view_width > 240 &&
            ws_sidecar_active_mode()) {
            ws_sidecar_active_fill();
            fresh = true;
        }
        if (ppu.has_latched_framebuffer() && !fresh) {
            std::memcpy(fb.data(), ppu.latched_framebuffer(), fb.size());
        } else {
            ppu.render(fb.data(), bus.io().read16(0x000), bus.io().raw(),
                       bus.vram_read_view().data(), bus.oam_ptr(), bus.pal_ptr());
        }
        const uint8_t* dump_pixels = fb.data();
        unsigned dump_width = ppu.render_width(), dump_height = ppu.render_height();
#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
        if (!fresh && ppu.high_resolution_framebuffer()) {
            dump_pixels = ppu.high_resolution_framebuffer();
            dump_width = ppu.high_resolution()->width(); dump_height = ppu.high_resolution()->height();
        }
#endif
        if (!args.dump_bmp.empty() &&
            !write_bmp(args.dump_bmp, dump_pixels, dump_width, dump_height)) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] failed to write %s\n",
                         args.dump_bmp.c_str());
        }
        if (!args.dump_png.empty() &&
            !write_png(args.dump_png, dump_pixels, dump_width, dump_height)) {
            std::fprintf(stderr,
                         "[gbarecomp:runtime] failed to write %s\n",
                         args.dump_png.c_str());
        }
    }

    if (args.window) win.close();

#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (motion_mask)
        std::fprintf(stderr, "[presentation] interpolated samples=%llu\n",
                     (unsigned long long)motion_presented);
    std::fprintf(stderr, "[GBA-PATH-AUDIT] picture_backend=native-gpu-required picture_gpu_frames=%llu picture_bootstrap_blank_frames=%llu picture_gpu_readbacks=%llu picture_gpu_failure=%d\n",
        (unsigned long long)native_gpu_presented, (unsigned long long)native_bootstrap_presented,
        (unsigned long long)native_gpu_readbacks, native_gpu_failed ? 1 : 0);
    std::printf("native_draw rows=%llu frames=%llu pixel_reads=%llu\n",
        (unsigned long long)ppu.native_draw_rows(),
        (unsigned long long)ppu.native_draw_frames(),
        (unsigned long long)ppu.native_pixel_reads());
#endif
    if (const auto* hd = ppu.high_resolution())
        std::printf("presentation scale=%u effective=%ux%u complete_frames=%llu affine_lines=%llu samples=%llu hd_presented=%llu\n",
            hd->scale(), hd->complete() ? hd->width() : ppu.render_width(),
            hd->complete() ? hd->height() : ppu.render_height(),
            (unsigned long long)hd->frames(), (unsigned long long)hd->affine_lines(), (unsigned long long)hd->samples(),
            (unsigned long long)high_resolution_presented);
    if (const auto* hd = ppu.high_resolution())
        std::printf("presentation_jobs deferred=%u captured_lines=%llu cpu_materializations=%llu canonical_shared_lines=%llu\n",
            unsigned(hd->deferred_rendering()), (unsigned long long)hd->captured_lines(),
            (unsigned long long)hd->cpu_materializations(),
            (unsigned long long)hd->canonical_shared_lines());
    std::printf("\nfinal_pc=0x%08x unmapped=%zu io_unhandled=%zu "
                "steps=%llu cycles=%llu ppu_vcount=%u ppu_frames=%llu "
                "frames_presented=%d\n",
                g_cpu.R[15], bus.unmapped_count(),
                bus.io().unmapped_count(),
                static_cast<unsigned long long>(taken),
                static_cast<unsigned long long>(cycles_elapsed),
                static_cast<unsigned>(ppu.vcount()),
                static_cast<unsigned long long>(ppu.frame_count()),
                frames_presented);
    std::printf("pal_nonzero=%zu/1024 vram_nonzero=%zu/98304 "
                "oam_nonzero=%zu/1024\n",
                count_nonzero(bus.pal_ptr(), 1024),
                count_nonzero(bus.vram_read_view().data(), 96 * 1024),
                count_nonzero(bus.oam_ptr(), 1024));
    if (bus.matrix().active()) {
        std::printf("matrix_maps=%u matrix_highest_physical_end=0x%08x\n",
                    bus.matrix().map_command_count(),
                    bus.matrix().highest_physical_end());
    }

    // Widescreen provenance dump (debug-only): query the always-on owner ring
    // for the final guest state. GBARECOMP_WS_PROBE_DUMP=<path>.
    if (ws_provenance_armed()) {
        if (const char* wsp = std::getenv("GBARECOMP_WS_PROBE_DUMP")) {
            if (wsp[0]) ws_provenance_dump(wsp, g_ws_extra);
        }
    }
    if (ws_sidecar_enabled()) {
        if (const char* scp = std::getenv("GBARECOMP_WS_SC_DUMP")) {
            if (scp[0]) ws_sidecar_dump(scp, g_ws_extra);
        }
    }

    // Flush diagnostics BEFORE the worker join: the join can block behind
    // in-flight heals, and an unclean kill during it must not lose the frag.
    emit_exit_diagnostics();
    gbarecomp::overlay_loader_shutdown();
    runtime_shutdown();
    if (diag_exit) return diag_exit;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (native_gpu_failed) return 1;
#endif
    return save_ok && gpu_dump_ok && !mod_cheat_failed && !gbarecomp::capture::failed() ? 0 : 1;
}

}  // namespace gbarecomp

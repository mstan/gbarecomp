#include <recomp_input.h>
// host_window.cpp — SDL2-backed window. Stubs out when SDL2 isn't found.

#include "host_window.h"
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
#include "gba_native_draw_frame.h"
#endif
#include "host_capture.h"
#if defined(GBARECOMP_ENABLE_PIXEL_FILTERS)
#include "pixel_filter_adapter.h"
#endif
#if defined(GBARECOMP_GBA_PAD_BINDS)
#include "consoles/gba/gba_pad_binds.h"
#endif
#include <stdexcept>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "color_lut.h"
#include "hd_gpu_renderer.h"
#include "host_overlay.h"
#include "presentation_layout.h"
#include "presentation_settings.h"
#include "touch_input.h"
#if defined(GBARECOMP_RUNTIME_UI)
#include "recomp_runtime_ui.h"
#if __has_include("recomp_camera.h")
#include "recomp_camera.h"
#define GBA_CAMERA_INPUT 1
#endif
#endif

#if defined(GBARECOMP_HAVE_SDL2)

#include <SDL.h>
#include <recomp_input_sdl_wheel.h>
#include <retro_presentation/sdl2.h>
#include "audio_dc_blocker.h"
#include "stereo_audio_stream.h"

#if defined(GBARECOMP_RUNTIME_UI)
#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"

#if !SDL_VERSION_ATLEAST(2, 0, 17)
#error "The recomp-ui SDL_Renderer2 runtime adapter requires SDL 2.0.17 or newer"
#endif
#endif

// Shared ecosystem clock-domain bridge (callback-driven DRC). Replaces the
// SDL_QueueAudio push path, which silence-filled on queue underrun (~3.4/s
// measured on Minish Cap) and hard-flushed on overflow — the same output-side
// crackle fixed on NES. IMPL is defined in exactly this one translation unit.
#define RECOMP_AUDIO_DRC_IMPL
#include "recomp_audio_drc.h"

#if defined(__ANDROID__)
#include <atomic>
#include <jni.h>
#include <recomp_platform.h>
// Safe-area insets (display cutout + system bars) pushed from the Activity's
// WindowInsets listener. The shared Android template declares the Java side
// as org.gbarecomp.GbaNative.setSafeInsets(int left, int top, int right,
// int bottom) in physical pixels.
namespace {
std::atomic<int> g_android_insets[4] = {0, 0, 0, 0};
std::atomic<bool> g_android_insets_known{false};
}  // namespace
extern "C" JNIEXPORT void JNICALL
Java_org_gbarecomp_GbaNative_setSafeInsets(JNIEnv*, jclass, jint left, jint top,
                                           jint right, jint bottom) {
    g_android_insets[0].store(left > 0 ? left : 0);
    g_android_insets[1].store(top > 0 ? top : 0);
    g_android_insets[2].store(right > 0 ? right : 0);
    g_android_insets[3].store(bottom > 0 ? bottom : 0);
    g_android_insets_known.store(true);
}
// Physical panel density (DisplayMetrics.xdpi/ydpi from getRealMetrics) for
// millimetre-sized touch targets; SDL reports the user-scalable logical dpi.
namespace {
std::atomic<float> g_android_dpi[2] = {0.0f, 0.0f};
}  // namespace
extern "C" JNIEXPORT void JNICALL
Java_org_gbarecomp_GbaNative_setDisplayDpi(JNIEnv*, jclass, jfloat xdpi, jfloat ydpi) {
    g_android_dpi[0].store(xdpi);
    g_android_dpi[1].store(ydpi);
}
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#endif

namespace gbarecomp {

namespace {

// System hotkey ids (config.ini [KeyMap] rows this host implements). Reset,
// PauseDimmed and ToggleRenderer are intentionally absent — gbarecomp has no
// in-process reset, no attract-dim, and one renderer; the launcher's GBA
// hotkey catalog omits them to match.
enum HostHotkey {
    HK_FULLSCREEN = 0, HK_PAUSE, HK_TURBO,
    HK_WINDOW_BIGGER, HK_WINDOW_SMALLER,
    HK_VOLUME_UP, HK_VOLUME_DOWN, HK_DISPLAY_PERF,
    HK_SOLAR_BRIGHTER, HK_SOLAR_DIMMER, HK_SOLAR_LIVE,
    HK_COUNT
};

struct HotkeyBind {
    SDL_Keycode key = SDLK_UNKNOWN;   // SDLK_UNKNOWN = unbound
    Uint16      mods = 0;             // required KMOD_CTRL/ALT/SHIFT bits
};

// The gate is null for everything but a racing wheel.
int controller_axis(SDL_GameController* controller, int axis, ri_pedal_gate* gate) {
    return ri_sdl_controller_axis(controller, axis, gate);
}

constexpr int assist_pad_axis(int code, bool positive) {
    return 100 + code * 2 + (positive ? 1 : 0);
}

bool assist_pad_down(SDL_GameController* controller, int binding, ri_pedal_gate* gate) {
    if (!controller || !SDL_GameControllerGetAttached(controller)) return false;
    ri_device sample{};
    if (binding > 0 && binding < 100) {
        const int code = binding - 1;
        if (code >= SDL_CONTROLLER_BUTTON_MAX || code >= 32) return false;
        if (SDL_GameControllerGetButton(controller, static_cast<SDL_GameControllerButton>(code)))
            sample.buttons = 1u << code;
    } else if (binding >= 100) {
        const int axis = (binding - 100) / 2;
        if (axis >= SDL_CONTROLLER_AXIS_MAX || axis >= RI_MAX_AXES) return false;
        sample.axes[axis] = static_cast<int16_t>(controller_axis(controller, axis, gate));
    }
    return ri_binding_held(&sample, static_cast<uint32_t>(binding), 15999) != 0;
}

// ── MC-WS-002 present-cadence ring ───────────────────────────────────────
// Opt-in ring recording EVERY SDL_RenderPresent from window open: wall time
// blocked inside the call, entry-to-entry gap, and the DWM composition refresh
// counter (cRefresh) at exit -- the scanout-side ruler delivered-content
// framedumps cannot see. GBARECOMP_PRESENT_CADENCE=1 enables the ring,
// periodic stderr summaries, and a full CSV dump at close
// (GBARECOMP_PRESENT_CADENCE_DUMP=path overrides ./_present_cadence.csv).
// Interpretation (tools/analyze_present_cadence.py automates this):
//   block_us ≈ 0 on every present → vsync is NOT blocking (tear-prone);
//   rdelta 1,1,1… at ~16.74 ms gaps on a high-Hz VRR panel → VRR engaged;
//   rdelta 2/3 alternation on 164 Hz → 59.73→164 pulldown (cadence judder);
//   rdelta 0 rows → two presents inside one refresh (frame replaced).
struct PresentSample {
    uint64_t qpc = 0;          // SDL performance counter at present entry
    uint64_t dwm_refresh = 0;  // DWM cRefresh after present (0 = unavailable)
    uint32_t block_us = 0;     // wall time inside SDL_RenderPresent
    uint32_t gap_us = 0;       // entry-to-entry gap from the previous present
    uint8_t  fullscreen = 0;   // window was fullscreen for this present
};

constexpr int kCadenceRingSize     = 16384;  // ~4.5 min at 60 presents/s
constexpr int kCadenceSummaryEvery = 360;    // ~6 s between stderr summaries

struct PresentCadence {
    std::vector<PresentSample> ring;
    uint64_t total = 0;        // lifetime presents (ring keeps the last N)
    uint64_t qpc_freq = 0;
    uint64_t last_qpc = 0;     // previous present entry (0 = none yet)
    bool verbose = false;
    std::string dump_path;
#if defined(_WIN32)
    HRESULT (WINAPI* dwm_gcti)(HWND, DWM_TIMING_INFO*) = nullptr;
#endif

    void init() {
        const char* e = std::getenv("GBARECOMP_PRESENT_CADENCE");
        verbose = e && *e && *e != '0';
        if (!verbose) return;
        ring.resize(kCadenceRingSize);
        qpc_freq = SDL_GetPerformanceFrequency();
        const char* d = std::getenv("GBARECOMP_PRESENT_CADENCE_DUMP");
        dump_path = (d && *d) ? d : "_present_cadence.csv";
#if defined(_WIN32)
        if (HMODULE m = LoadLibraryA("dwmapi.dll")) {
            dwm_gcti = reinterpret_cast<HRESULT (WINAPI*)(HWND, DWM_TIMING_INFO*)>(
                reinterpret_cast<void*>(
                    GetProcAddress(m, "DwmGetCompositionTimingInfo")));
        }
#endif
    }

    bool active() const { return verbose; }

    // Query the DWM composition clock: refresh counter now, and
    // (optionally) the compositor's nominal refresh rate in Hz.
    uint64_t dwm_refresh_now(double* rate_hz) {
#if defined(_WIN32)
        if (dwm_gcti) {
            DWM_TIMING_INFO ti{};
            ti.cbSize = sizeof(ti);
            if (SUCCEEDED(dwm_gcti(nullptr, &ti))) {
                if (rate_hz)
                    *rate_hz = ti.rateRefresh.uiDenominator
                        ? static_cast<double>(ti.rateRefresh.uiNumerator) /
                              static_cast<double>(ti.rateRefresh.uiDenominator)
                        : 0.0;
                return ti.cRefresh;
            }
        }
#endif
        if (rate_hz) *rate_hz = 0.0;
        return 0;
    }

    uint32_t to_us(uint64_t qpc_delta) const {
        if (!qpc_freq) return 0;
        const uint64_t us = qpc_delta * 1000000ull / qpc_freq;
        return us > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(us);
    }

    void record(uint64_t qpc0, uint64_t qpc1, bool fullscreen) {
        if (!verbose) return;
        PresentSample s;
        s.qpc = qpc0;
        s.block_us = to_us(qpc1 - qpc0);
        s.gap_us = last_qpc ? to_us(qpc0 - last_qpc) : 0;
        last_qpc = qpc0;
        s.dwm_refresh = dwm_refresh_now(nullptr);
        s.fullscreen = fullscreen ? 1 : 0;
        ring[total % kCadenceRingSize] = s;
        ++total;
        if (verbose && (total % kCadenceSummaryEvery) == 0) summarize();
    }

    void summarize() {
        const int n = static_cast<int>(
            std::min<uint64_t>(total, kCadenceSummaryEvery));
        if (n < 2) return;
        std::vector<uint32_t> gaps, blocks;
        gaps.reserve(n);
        blocks.reserve(n);
        int hist[7] = {};  // rdelta 0..4, [5]=5+, [6]=n/a
        uint64_t prev_refresh = 0;
        bool have_prev = false;
        uint64_t gap_sum = 0;
        int fs = 0;
        for (int i = n; i >= 1; --i) {
            const PresentSample& s = ring[(total - i) % kCadenceRingSize];
            blocks.push_back(s.block_us);
            if (s.gap_us) { gaps.push_back(s.gap_us); gap_sum += s.gap_us; }
            fs += s.fullscreen;
            if (s.dwm_refresh == 0) {
                ++hist[6];
                have_prev = false;
            } else {
                if (have_prev) {
                    const uint64_t d = s.dwm_refresh - prev_refresh;
                    ++hist[d >= 5 ? 5 : static_cast<int>(d)];
                }
                prev_refresh = s.dwm_refresh;
                have_prev = true;
            }
        }
        auto pct = [](std::vector<uint32_t>& v, double p) -> uint32_t {
            if (v.empty()) return 0;
            const size_t k = static_cast<size_t>(p * (v.size() - 1));
            std::nth_element(v.begin(), v.begin() + k, v.end());
            return v[k];
        };
        const uint32_t bmax = blocks.empty()
            ? 0 : *std::max_element(blocks.begin(), blocks.end());
        const uint32_t b95 = pct(blocks, 0.95);
        const uint32_t b50 = pct(blocks, 0.50);
        const uint32_t g50 = pct(gaps, 0.50);
        double rate_hz = 0.0;
        dwm_refresh_now(&rate_hz);
        const double fps = gap_sum
            ? static_cast<double>(gaps.size()) * 1e6 / static_cast<double>(gap_sum)
            : 0.0;
        std::fprintf(stderr,
            "[present-cadence] n=%llu fps=%.2f block_us p50=%u p95=%u max=%u "
            "gap_us p50=%u rdel{0:%d 1:%d 2:%d 3:%d 4:%d 5+:%d na:%d} "
            "dwm_hz=%.2f fs=%d/%d\n",
            static_cast<unsigned long long>(total), fps, b50, b95, bmax, g50,
            hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6],
            rate_hz, fs, n);
        std::fflush(stderr);
    }

    // Full-ring CSV dump (verbose only) — the queryable record of the run.
    void dump() {
        if (!verbose || total == 0) return;
        std::FILE* f = std::fopen(dump_path.c_str(), "w");
        if (!f) {
            std::fprintf(stderr, "[present-cadence] cannot write %s\n",
                         dump_path.c_str());
            return;
        }
        std::fprintf(f, "idx,t_ms,gap_us,block_us,dwm_refresh,rdelta,fullscreen\n");
        const uint64_t n = std::min<uint64_t>(total, kCadenceRingSize);
        const uint64_t first_qpc = ring[(total - n) % kCadenceRingSize].qpc;
        uint64_t prev_refresh = 0;
        bool have_prev = false;
        for (uint64_t i = 0; i < n; ++i) {
            const PresentSample& s = ring[(total - n + i) % kCadenceRingSize];
            long long rdelta = -1;
            if (s.dwm_refresh) {
                if (have_prev)
                    rdelta = static_cast<long long>(s.dwm_refresh - prev_refresh);
                prev_refresh = s.dwm_refresh;
                have_prev = true;
            }
            std::fprintf(f, "%llu,%.3f,%u,%u,%llu,%lld,%u\n",
                static_cast<unsigned long long>(total - n + i),
                qpc_freq ? static_cast<double>(s.qpc - first_qpc) * 1000.0 /
                               static_cast<double>(qpc_freq)
                         : 0.0,
                s.gap_us, s.block_us,
                static_cast<unsigned long long>(s.dwm_refresh), rdelta,
                static_cast<unsigned>(s.fullscreen));
        }
        std::fclose(f);
        std::fprintf(stderr, "[present-cadence] dumped %llu presents -> %s\n",
                     static_cast<unsigned long long>(n), dump_path.c_str());
        std::fflush(stderr);
    }
};

// One-line display-mode report (index, geometry, nominal Hz) so cadence data
// can be interpreted against the panel the window actually sits on.
void log_display_mode(SDL_Window* win, const char* tag) {
    if (!win) return;
    const int di = SDL_GetWindowDisplayIndex(win);
    SDL_DisplayMode dm{};
    if (di >= 0 && SDL_GetCurrentDisplayMode(di, &dm) == 0) {
        std::fprintf(stderr, "host_window: %s display=%d mode=%dx%d@%dHz\n",
                     tag, di, dm.w, dm.h, dm.refresh_rate);
        std::fflush(stderr);
    }
}

// The open window that owns the platform vibrator (one per process).
HostWindow* g_haptic_window = nullptr;
// Settings-menu requests from game policies (any thread; consumed by pump).
std::atomic<bool> g_settings_menu_requested{false};

struct Backend {
#if defined(GBARECOMP_ENABLE_PIXEL_FILTERS)
    PixelFilter pixel_filter;
#endif
    SDL_Window*   window   = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture*  texture  = nullptr; // borrowed from presentation
    RpSdl2* presentation = nullptr;
    std::unique_ptr<HdGpuRenderer> hd_gpu;
    bool hd_gpu_checked = false;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    std::shared_ptr<const gba::GbaNativeDrawFrame> native_frame;
    unsigned native_scale = 0;
#endif
    SDL_Texture* resident_frame = nullptr;
    Uint32        texture_format = SDL_PIXELFORMAT_RGB24;
    std::vector<uint32_t> packed_upload;
    std::vector<uint8_t> presentation_upload;
    SDL_AudioDeviceID audio_dev = 0;
    SDL_GameController* controller = nullptr;
    SDL_Rect camera{};
    SDL_JoystickID      controller_id = -1;
    bool                controller_wheel = false;
    ri_pedal_gate       pedal_gate{};
    ri_pedal_gate* wheel_gate() { return controller_wheel ? &pedal_gate : nullptr; }
    bool                controller_gyro = false;
    SDL_Sensor*         device_gyro = nullptr;
    bool                device_gyro_motion_logged = false;
    // One host finger. Exactly one owner: the virtual pad (buttons), the pad
    // visibility toggle, or the TouchHub (routed to gestures / game policy).
    struct TouchPoint {
        SDL_FingerID id = 0;
        float x = 0.0f;          // drawable pixels
        float y = 0.0f;
        uint16_t buttons = 0;
        bool active = false;
        bool pad = false;
        bool toggle = false;
        bool toggle_dragging = false;  // the toggle is being repositioned
        float start_x = 0.0f, start_y = 0.0f;
        float grab_dx = 0.0f, grab_dy = 0.0f;  // toggle centre - finger
        bool routed = false;
    };
    std::array<TouchPoint, 10> touches{};
    // Virtual gamepad capability (Android by default; desktop via
    // GBARECOMP_TOUCH_CONTROLS) and its player-controlled visibility.
    bool touch_controls = false;
    bool pad_visible = false;
    bool pad_choice_saved = false;
    // Player-placed pad toggle: centre as a fraction of the safe area, so it
    // keeps its place across rotation. Unset = bottom-right corner.
    bool toggle_pos_saved = false;
    float toggle_fx = 0.0f, toggle_fy = 0.0f;
    std::string touch_config_dir;
    // A game input policy consumes touches (RunOptions::input_frame).
    bool touch_policy = false;
    std::uint32_t touch_claims = 0;
    // Enhanced (MP2K shadow) audio; saved = the player chose it in the menu.
    bool audio_enhanced = false;
    bool audio_enhanced_saved = false;
    bool touch_emulation = false;   // desktop mouse -> touch
    float px_per_mm = 96.0f / 25.4f;
    float logical_px_per_mm = 96.0f / 25.4f;  // SDL-reported (logical) density
    bool dpi_from_env = false;                 // GBARECOMP_TOUCH_DPI override
    TouchFrameInfo::Insets safe_insets{};
    std::uint32_t margin_left = 0, margin_right = 0;
    std::uint32_t margin_top = 0, margin_bottom = 0;
    // Presentation used by the most recent present(); touch mapping follows it.
    int last_drawable_w = 0;
    int last_drawable_h = 0;
    PresentationLayout last_layout{};
    void (*host_overlay)(HostOverlay*) = nullptr;
    bool anchor_top = false;         // portrait: image at the top edge
    bool black_bars = false;
    bool insets_from_env = false;    // GBARECOMP_SAFE_INSETS overrides platform
    // Mobile lifecycle / haptics.
#if defined(__ANDROID__)
    RpHost platform{};
#else
    bool backgrounded = false;
#endif
    SDL_Haptic* haptic = nullptr;
    bool haptic_tried = false;
    // Callback-driven clock-domain bridge (replaces SDL queue push).
    rab_bridge    bridge{};
    bool          bridge_ready = false;
    SDL_mutex*    audio_mtx = nullptr;
    // Diagnostic queued path: persistent SDL conversion at each true source rate.
    bool          audio_direct = false;
    bool          audio_direct_started = false;
    int           audio_direct_rate = 65536;
    StereoAudioStream audio_direct_stream;
    std::vector<int16_t> audio_direct_pcm;
    std::vector<int16_t> mono_stereo_pcm;
    uint64_t      audio_direct_pushes = 0;
    uint64_t      audio_direct_samples = 0;
    double        audio_direct_seconds = 0;
    uint64_t      audio_direct_underruns = 0;
    // Session health: one clock read per present, summarised in the log when
    // the app goes to the background (it may be killed there) and on close.
    uint64_t      health_frames = 0;
    uint64_t      health_late = 0;      // present gap > 25 ms: a frame missed
    uint64_t      health_hitches = 0;   // present gap > 100 ms: a visible stall
    uint64_t      health_max_gap_us = 0;
    Uint64        health_prev_present = 0;
    Uint64        health_first_present = 0;
    unsigned      health_hitch_lines = 0;  // capped, see note_present_for_health
    // The latest present gap, counted at the next present. Android delays
    // the last present before the app leaves the foreground (about 525 ms
    // on the RG556 when Home is pressed); that gap is the system's
    // transition, so it is dropped when the session is suspended or ends.
    uint64_t      health_pending_gap_us = 0;
    uint64_t      health_pending_frame = 0;
    Uint64        health_pending_at = 0;
    // Audio bridge counters (output frames played dry, source frames dropped
    // on overflow), accumulated only across steady play: the bridge also runs
    // dry at start-up and while a state is written before the background.
    uint64_t      health_seen_underrun = 0;
    uint64_t      health_seen_overflow = 0;
    uint64_t      health_play_underrun = 0;
    uint64_t      health_play_overflow = 0;
    uint64_t      audio_direct_probe_samples = 0;
    uint64_t      audio_direct_probe_nonzero = 0;
    long double   audio_direct_probe_square_sum = 0.0;
    int           audio_direct_probe_peak = 0;
    Uint32        audio_direct_min_bytes = UINT32_MAX;
    Uint32        audio_direct_max_bytes = 0;
    // Present-time screen-color simulation. Built once from
    // GBARECOMP_SCREEN; default Raw = exact passthrough (no copy, no
    // grading), so default behavior is byte-identical to upstream.
    std::unique_ptr<runtime::ColorLut> color_lut;
    std::vector<uint8_t> graded_fb;  // scratch RGB888 (base_w*base_h*3)
#if defined(GBARECOMP_RUNTIME_UI)
    RecompRuntimeUi* runtime_ui = nullptr;
    ImGuiContext* runtime_imgui_context = nullptr;
    bool runtime_imgui_ready = false;
    // A touch gesture (unclaimed long press, three-finger tap, Back) can open
    // the runtime menu. Its eventual FINGERUP must not become a click on
    // whichever menu row appeared under the finger.
    int runtime_ui_suppressed_touch_releases = 0;
    Uint32 runtime_ui_suppress_touch_until = 0;
    // The menu from a controller: the held direction (a RecompRuntimeUiInput,
    // or -1) repeats like a held key; the left stick reads as the D-pad; and
    // the Select+Start chord that opened it stays hidden from the game until
    // both are released.
    int runtime_ui_dir = -1;
    Uint32 runtime_ui_dir_since = 0, runtime_ui_dir_last = 0;
    int runtime_ui_stick_x = 0, runtime_ui_stick_y = 0;
    bool runtime_ui_chord_held = false;
#endif
    int base_w = 240;   // logical surface width  (240 faithful, wider if expanded)
    int base_h = 160;   // logical surface height (160; vertical expansion deferred)
    bool expanded_view = false;  // native games retain the historical SDL path
    bool resize_driven_view = false;
    bool freely_resizable_window = false;
    bool linear_filter = false;
    bool integer_scale = false;
    bool scanlines = false;
    int scanline_strength = 35;
    std::string launcher_config_path;
    bool sharp_filter = false;

    // ---- rebindable input (see HostWindow::load_input_config) --------------
    // GBA KEYINPUT bit (0..9) per bound SDL scancode; seeded from the
    // built-in defaults, overridden by keybinds.ini [player1].
    SDL_Scancode bind_sc[10] = {};      // indexed by GBA KEYINPUT bit
#if defined(GBARECOMP_GBA_PAD_BINDS)
    std::string input_config_dir;
    std::string preferred_pad_guid;
    int pad_buttons[20] = {};
    int pad_axes[20] = {};
    int pad_axis_dirs[20] = {};
    int pad_deadzone = 6553;
#endif
    HotkeyBind   hotkeys[HK_COUNT];     // [KeyMap] bindings
    SDL_Scancode assist_key[2] = {
        SDL_SCANCODE_1, SDL_SCANCODE_2
    };                                  // Rewind, Fast-forward
    int          assist_pad[2] = {
        assist_pad_axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT, true),
        assist_pad_axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, true),
    };
    bool         assist_tools = true;
    int          assist_fast_forward_multiplier = 4;
    bool         assist_rewind_was_down = false;
    Uint32       assist_rewind_repeat_at = 0;
    int          scale = 3;             // current integer window scale
    int          fullscreen = 0;        // 0 windowed, 1 borderless, 2 exclusive
    int          volume = 100;          // 0..100 gain on pushed samples
    std::vector<int16_t> output_buf;    // filtered and scaled host samples
    AudioDcBlocker dc_blocker;
    // FPS readout (DisplayPerf hotkey): presents/sec in the title bar and on screen.
    bool         fps_readout = false;
    double       fps_value = 0.0;   // last readout, also drawn on screen
    std::string  title;                 // base window title (readout restores it)
    Uint32       fps_window_start = 0;
    int          fps_presents = 0;
    // MC-WS-002: opt-in per-present timing/scanout ring (see above).
    PresentCadence cadence;
};

// Rewind and fast-forward default to the triggers, which are a wheel's pedals.
// On a wheel a control that drives the game is not also an Assist shortcut.
bool assist_control_down(Backend* b, int binding) {
#if defined(GBARECOMP_GBA_PAD_BINDS)
    if (b->controller_wheel && binding > 0) {
        for (int i = 0; i < kRuiGbaPadSpec.count && i < 20; ++i) {
            if (b->pad_buttons[i] >= 0 && binding == 1 + b->pad_buttons[i]) return false;
            if (b->pad_axes[i] >= 0 &&
                binding == assist_pad_axis(b->pad_axes[i], b->pad_axis_dirs[i] > 0)) return false;
        }
    }
#endif
    return assist_pad_down(b->controller, binding, b->wheel_gate());
}

void close_game_controller(Backend* b) {
    if (!b || !b->controller) return;
#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (b->controller_gyro)
        SDL_GameControllerSetSensorEnabled(
            b->controller, SDL_SENSOR_GYRO, SDL_FALSE);
#endif
    SDL_GameControllerClose(b->controller);
    b->controller = nullptr;
    b->controller_id = -1;
    b->controller_gyro = false;
    b->controller_wheel = false;
    b->pedal_gate = {};
}

#if defined(GBARECOMP_GBA_PAD_BINDS)
void load_controller_bindings(Backend* b) {
    std::string directory=b->input_config_dir;
    if(directory.empty()) {char* base=SDL_GetBasePath();if(base){directory=base;SDL_free(base);}}
    const std::string path=directory+"/input.ini";
    char guid[40]={};
    if(b->controller) SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(
        SDL_GameControllerGetJoystick(b->controller)),guid,sizeof(guid));
    rui_pad_binds_init(&kRuiGbaPadSpec,path.c_str());
    b->pad_deadzone=std::max(1,rui_pad_binds_deadzone(&kRuiGbaPadSpec,path.c_str(),guid)*32767/100);
    for(int i=0;i<kRuiGbaPadSpec.count && i<20;++i) {
        char source[48];rui_pad_binds_label(&kRuiGbaPadSpec,path.c_str(),guid,i,source,sizeof(source));
        b->pad_buttons[i]=(int)SDL_GameControllerGetButtonFromString(source);
        b->pad_axes[i]=-1;b->pad_axis_dirs[i]=0;
        const size_t size=std::strlen(source);
        if(size && (source[size-1]=='+' || source[size-1]=='-')) {
            b->pad_axis_dirs[i]=source[size-1]=='+'?1:-1;source[size-1]=0;
            b->pad_axes[i]=(int)SDL_GameControllerGetAxisFromString(source);
        }
    }
}
#endif

bool open_game_controller(Backend* b, int device_index) {
    if (!b || b->controller || device_index < 0 ||
        !SDL_IsGameController(device_index))
        return false;

#if defined(__ANDROID__)
    if (!rp_controller_connected(device_index)) return false;
#endif
    SDL_GameController* controller = SDL_GameControllerOpen(device_index);
    if (!controller) return false;
#if defined(GBARECOMP_GBA_PAD_BINDS)
    if(!b->preferred_pad_guid.empty()) {
        char guid[40];SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(
            SDL_GameControllerGetJoystick(controller)),guid,sizeof(guid));
        if(b->preferred_pad_guid!=guid) {SDL_GameControllerClose(controller);return false;}
    }
#endif
    b->controller = controller;
    SDL_Joystick* joystick = SDL_GameControllerGetJoystick(controller);
    b->controller_id = joystick ? SDL_JoystickInstanceID(joystick) : -1;
    b->controller_wheel = ri_sdl_controller_is_wheel(controller) != 0;
    b->pedal_gate = {};
#if defined(GBARECOMP_GBA_PAD_BINDS)
#if defined(RUI_PAD_BINDS_HAS_WHEEL)
    if (b->controller_wheel) {
        char wheel_guid[40];
        SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(joystick), wheel_guid, sizeof(wheel_guid));
        rui_pad_binds_note_wheel(wheel_guid);
    }
#endif
    load_controller_bindings(b);
#endif
#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (SDL_GameControllerHasSensor(controller, SDL_SENSOR_GYRO) &&
        SDL_GameControllerSetSensorEnabled(
            controller, SDL_SENSOR_GYRO, SDL_TRUE) == 0) {
        b->controller_gyro = true;
    }
#endif
    std::fprintf(stderr,
                 "host_window: controller=%s id=%d gyro=%s\n",
                 SDL_GameControllerName(controller)
                     ? SDL_GameControllerName(controller) : "unknown",
                 static_cast<int>(b->controller_id),
                 b->controller_gyro ? "enabled" : "unavailable");
    std::fflush(stderr);
    return true;
}

void open_first_game_controller(Backend* b) {
    if (!b || b->controller) return;
    ri_sdl_map_wheels();
    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (open_game_controller(b, i)) return;
    }
}

void open_device_gyro(Backend* b) {
    if (!b || b->device_gyro) return;
#if SDL_VERSION_ATLEAST(2, 0, 9)
    for (int i = 0; i < SDL_NumSensors(); ++i) {
        if (SDL_SensorGetDeviceType(i) != SDL_SENSOR_GYRO) continue;
        b->device_gyro = SDL_SensorOpen(i);
        if (b->device_gyro) {
            std::fprintf(stderr, "host_window: device gyro=%s\n",
                         SDL_SensorGetName(b->device_gyro)
                             ? SDL_SensorGetName(b->device_gyro) : "available");
            std::fflush(stderr);
        }
        break;
    }
#endif
}

// ── Virtual gamepad ───────────────────────────────────────────────────────
// Physical-size layout (millimetres via display density) derived from the
// live presentation: controls sit in the letter/pillar-box bands when those
// are large enough, and overlay the screen edges otherwise. Landscape and
// portrait therefore both work, including live rotation.
struct PadCircle { float x = 0, y = 0, r = 0; };
struct PadRect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py, float pad = 0.0f) const {
        return px >= x - pad && py >= y - pad &&
               px <= x + w + pad && py <= y + h + pad;
    }
};
struct PadLayout {
    PadCircle dpad;       // r = arm length (centre to tip)
    float dpad_thick = 0;
    PadCircle a, b;
    PadRect l, r, select, start;
    PadRect toggle;
    PadRect menu;
};

PadLayout compute_pad_layout(const Backend* b) {
    PadLayout p;
    const float dw = static_cast<float>(b->last_drawable_w);
    const float dh = static_cast<float>(b->last_drawable_h);
    const float mm = std::max(1.0f, b->px_per_mm);
    const auto& in = b->safe_insets;
    const PresentationLayout& g = b->last_layout;

    const float left = static_cast<float>(in.left);
    const float right = dw - static_cast<float>(in.right);
    const float top = static_cast<float>(in.top);
    const float bottom = dh - static_cast<float>(in.bottom);

    // Design sizes (mm). The D-pad and the A/B cluster must never touch: when
    // the safe width cannot hold both plus a clear gap, every control scales
    // down together (never below 65%) instead of overlapping.
    constexpr float kMargin = 4.0f, kArm = 11.5f, kThick = 9.0f, kButtonR = 6.5f;
    constexpr float kGap = 5.0f;                    // D-pad <-> B clearance
    constexpr float kClusterDx = 2.3f;              // A-B centre distance / r
    const float cluster_w = (kClusterDx + 2.0f) * kButtonR;
    const float need_w = kMargin + 2.0f * kArm + kGap + cluster_w + kMargin;
    const float avail_w = (right - left) / mm;
    // Portrait: when there is a usable band under the game image (native 3:2
    // scenes), shrink to fit it rather than overlaying the image.
    constexpr float kBandNeed = 50.0f;              // mm at full size
    const float band_avail = (bottom - static_cast<float>(g.y + g.height)) / mm;
    float s = 1.0f;
    if (dw < dh) {
        s = std::clamp(avail_w / need_w, 0.65f, 1.0f);
        if (band_avail >= kBandNeed * 0.65f) s = std::min(s, band_avail / kBandNeed);
    }
    const float margin = kMargin * s * mm;
    const float arm = kArm * s * mm;
    const float button_r = kButtonR * s * mm;
    const float shoulder_w = 18.0f * s * mm, shoulder_h = 7.5f * s * mm;
    const float pill_w = 11.0f * s * mm, pill_h = 4.5f * s * mm;
    p.dpad_thick = kThick * s * mm;
    p.dpad.r = arm;
    p.a.r = p.b.r = button_r;

    if (dw >= dh) {
        // Landscape: prefer the pillar-box rails beside the game image.
        const float rail_l = std::max(0.0f, static_cast<float>(g.x) - left);
        const float rail_r = std::max(0.0f, right - static_cast<float>(g.x + g.width));
        const float lx = rail_l >= 2.0f * (arm + margin)
            ? left + rail_l * 0.5f : left + margin + arm;
        const float half_cluster = cluster_w * 0.5f * mm;
        const float rx = rail_r >= 2.0f * (half_cluster + margin)
            ? right - rail_r * 0.5f : right - margin - half_cluster;
        const float cy = bottom - margin - arm - 6.0f * mm;
        p.dpad.x = lx;
        p.dpad.y = cy;
        p.a.x = rx + button_r * kClusterDx * 0.5f;
        p.a.y = cy - button_r * 0.9f;
        p.b.x = rx - button_r * kClusterDx * 0.5f;
        p.b.y = cy + button_r * 0.9f;
        p.l = {left + margin, top + margin, shoulder_w, shoulder_h};
        p.r = {right - margin - shoulder_w, top + margin, shoulder_w, shoulder_h};
        const float mid = (left + right) * 0.5f;
        p.select = {mid - pill_w - 3.0f * mm, bottom - margin - pill_h, pill_w, pill_h};
        p.start = {mid + 3.0f * mm, bottom - margin - pill_h, pill_w, pill_h};
    } else {
        // Portrait: a control band at the bottom (the space under the game
        // image when it is tall enough, else overlaid on the image).
        const float band_need = kBandNeed * s * mm;
        float band_top = static_cast<float>(g.y + g.height);
        if (bottom - band_top < band_need) band_top = bottom - band_need;
        const float pills_y = bottom - margin * 0.75f - pill_h;
        // Shoulders on the band's top edge, D-pad and A/B between them and
        // the Start/Select pills.
        p.l = {left + margin, band_top, shoulder_w, shoulder_h};
        p.r = {right - margin - shoulder_w, band_top, shoulder_w, shoulder_h};
        const float cy = (band_top + shoulder_h + pills_y) * 0.5f;
        p.dpad.x = left + margin + arm;
        p.dpad.y = cy;
        p.a.x = right - margin - button_r;
        p.a.y = cy - button_r * 0.9f;
        p.b.x = p.a.x - button_r * kClusterDx;
        p.b.y = cy + button_r * 0.9f;
        const float mid = (left + right) * 0.5f;
        p.select = {mid - pill_w - 3.0f * mm, pills_y, pill_w, pill_h};
        p.start = {mid + 3.0f * mm, pills_y, pill_w, pill_h};
    }    const float tw = 8.0f * mm, th = tw * 0.72f, edge = 3.0f * mm;
    float cx = right - edge - tw * 0.5f;
    float cy = bottom - edge - th * 0.5f;
    if (b->toggle_pos_saved) {
        cx = left + b->toggle_fx * (right - left);
        cy = top + b->toggle_fy * (bottom - top);
    }
    cx = std::clamp(cx, left + tw * 0.5f, std::max(left + tw * 0.5f, right - tw * 0.5f));
    cy = std::clamp(cy, top + th * 0.5f, std::max(top + th * 0.5f, bottom - th * 0.5f));
    p.toggle = {cx - tw * 0.5f, cy - th * 0.5f, tw, th};
    // Keep Settings reachable when every game button is hidden. Its host
    // control stays between the shoulders, inside the same safe-area bounds.
    p.menu = {(left + right) * 0.5f - 7.5f * mm, top + margin,
              15.0f * mm, shoulder_h};
    return p;
}

uint16_t pad_buttons_at(const PadLayout& p, float x, float y, float mm) {
    uint16_t buttons = 0;
    const float dx = x - p.dpad.x;
    const float dy = y - p.dpad.y;
    const float reach = p.dpad.r * 1.35f;
    if (std::abs(dx) <= reach && std::abs(dy) <= reach) {
        const float dead = p.dpad.r * 0.18f;
        if (std::abs(dx) > std::abs(dy)) {
            if (dx > dead) buttons |= 1u << 4;   // Right
            if (dx < -dead) buttons |= 1u << 5;  // Left
        } else {
            if (dy < -dead) buttons |= 1u << 6;  // Up
            if (dy > dead) buttons |= 1u << 7;   // Down
        }
    }
    auto in_circle = [x, y](const PadCircle& c, float scale) {
        const float ex = x - c.x, ey = y - c.y;
        const float r = c.r * scale;
        return ex * ex + ey * ey <= r * r;
    };
    if (in_circle(p.a, 1.3f)) buttons |= 1u << 0;
    if (in_circle(p.b, 1.3f)) buttons |= 1u << 1;
    const float pad = 2.0f * mm;
    if (p.select.contains(x, y, pad)) buttons |= 1u << 2;
    if (p.start.contains(x, y, pad)) buttons |= 1u << 3;
    if (p.r.contains(x, y, pad)) buttons |= 1u << 8;
    if (p.l.contains(x, y, pad)) buttons |= 1u << 9;
    return buttons;
}

bool touch_input_enabled(const Backend* b) {
    return b && (b->touch_controls || b->touch_policy || b->touch_emulation);
}

bool pad_toggle_available(const Backend* b) {
    // The toggle is offered only when something other than the pad can drive
    // the game; a pad-only title must never be left without controls.
    return b && b->touch_policy && (b->touch_controls || b->touch_emulation);
}

bool menu_button_available(const Backend* b) {
#if defined(GBARECOMP_RUNTIME_UI)
    return b && b->touch_controls && b->runtime_ui;
#else
    (void)b;
    return false;
#endif
}

Backend::TouchPoint* find_touch(Backend* b, SDL_FingerID id) {
    if (!b) return nullptr;
    for (auto& touch : b->touches)
        if (touch.active && touch.id == id) return &touch;
    return nullptr;
}

Backend::TouchPoint* allocate_touch(Backend* b, SDL_FingerID id) {
    if (!b) return nullptr;
    if (auto* existing = find_touch(b, id)) return existing;
    for (auto& touch : b->touches) {
        if (!touch.active) {
            touch = {};
            touch.active = true;
            touch.id = id;
            return &touch;
        }
    }
    return nullptr;
}

uint16_t active_touch_buttons(const Backend* b) {
    uint16_t buttons = 0;
    if (!b) return buttons;
    for (const auto& touch : b->touches)
        if (touch.active && touch.pad) buttons |= touch.buttons;
    return buttons;
}

void clear_touches(Backend* b) {
    if (!b) return;
    for (auto& touch : b->touches) touch = {};
}

// ── Host overlay implementations ─────────────────────────────────────────
class OverlayBase : public HostOverlay {
public:
    OverlayBase(const Backend* b, std::uint32_t now) : b_(b), now_(now) {}
    int drawable_width() const override { return b_->last_drawable_w; }
    int drawable_height() const override { return b_->last_drawable_h; }
    PresentationLayout game_rect() const override { return b_->last_layout; }
    int view_width() const override { return b_->base_w; }
    int view_height() const override { return b_->base_h; }
    float drawable_px_per_mm() const override { return b_->px_per_mm; }
    Insets safe_insets() const override {
        return {b_->safe_insets.left, b_->safe_insets.top,
                b_->safe_insets.right, b_->safe_insets.bottom};
    }
    std::uint32_t host_ms() const override { return now_; }
    void to_drawable(float x, float y, OverlaySpace space, float* dx,
                     float* dy) const override {
        if (space == OverlaySpace::Drawable) {
            *dx = x;
            *dy = y;
            return;
        }
        logical_point_to_presentation(b_->last_layout, b_->base_w, b_->base_h,
                                      x, y, dx, dy);
    }

protected:
    float scale(OverlaySpace space) const {
        if (space == OverlaySpace::Drawable || b_->base_w <= 0) return 1.0f;
        return static_cast<float>(b_->last_layout.width) /
               static_cast<float>(b_->base_w);
    }
    const Backend* b_;
    std::uint32_t now_;
};

constexpr float kTau = 6.28318530718f;

#if SDL_VERSION_ATLEAST(2, 0, 18)
// SDL_Renderer fallback (no runtime UI font stack): geometry via triangles.
class SdlOverlay final : public OverlayBase {
public:
    SdlOverlay(const Backend* b, SDL_Renderer* r, std::uint32_t now)
        : OverlayBase(b, now), r_(r) {}

    void line(float x0, float y0, float x1, float y1, float thickness,
              OverlayColor c, OverlaySpace s) override {
        float ax, ay, bx, by;
        to_drawable(x0, y0, s, &ax, &ay);
        to_drawable(x1, y1, s, &bx, &by);
        quad_line(ax, ay, bx, by, std::max(1.0f, thickness * scale(s)), c);
    }
    void polyline(const OverlayPoint* pts, std::size_t n, float thickness,
                  OverlayColor c, OverlaySpace s) override {
        for (std::size_t i = 1; i < n; ++i)
            line(pts[i - 1].x, pts[i - 1].y, pts[i].x, pts[i].y, thickness, c, s);
        for (std::size_t i = 1; i + 1 < n; ++i)
            fill_circle(pts[i].x, pts[i].y, thickness * 0.5f, c, s);
    }
    void fill_rect(float x, float y, float w, float h, float /*rounding*/,
                   OverlayColor c, OverlaySpace s) override {
        float ax, ay;
        to_drawable(x, y, s, &ax, &ay);
        const float k = scale(s);
        SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(r_, c.r, c.g, c.b, c.a);
        const SDL_FRect rect{ax, ay, w * k, h * k};
        SDL_RenderFillRectF(r_, &rect);
    }
    void stroke_rect(float x, float y, float w, float h, float /*rounding*/,
                     float thickness, OverlayColor c, OverlaySpace s) override {
        line(x, y, x + w, y, thickness, c, s);
        line(x + w, y, x + w, y + h, thickness, c, s);
        line(x + w, y + h, x, y + h, thickness, c, s);
        line(x, y + h, x, y, thickness, c, s);
    }
    void fill_circle(float cx, float cy, float radius, OverlayColor c,
                     OverlaySpace s) override {
        float x, y;
        to_drawable(cx, cy, s, &x, &y);
        const float rr = radius * scale(s);
        const int segments = std::clamp(static_cast<int>(rr * 0.8f), 12, 64);
        std::vector<SDL_Vertex> v;
        v.reserve(static_cast<std::size_t>(segments) * 3);
        const SDL_Color col{c.r, c.g, c.b, c.a};
        for (int i = 0; i < segments; ++i) {
            const float a0 = kTau * i / segments, a1 = kTau * (i + 1) / segments;
            v.push_back({{x, y}, col, {0, 0}});
            v.push_back({{x + rr * std::cos(a0), y + rr * std::sin(a0)}, col, {0, 0}});
            v.push_back({{x + rr * std::cos(a1), y + rr * std::sin(a1)}, col, {0, 0}});
        }
        SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
        SDL_RenderGeometry(r_, nullptr, v.data(), static_cast<int>(v.size()), nullptr, 0);
    }
    void stroke_circle(float cx, float cy, float radius, float thickness,
                       OverlayColor c, OverlaySpace s) override {
        arc(cx, cy, radius, thickness, 0.0f, 1.0f, c, s);
    }
    void arc(float cx, float cy, float radius, float thickness, float t0,
             float t1, OverlayColor c, OverlaySpace s) override {
        float x, y;
        to_drawable(cx, cy, s, &x, &y);
        const float rr = radius * scale(s);
        const float th = std::max(1.0f, thickness * scale(s));
        const int segments = std::clamp(static_cast<int>(rr * (t1 - t0)), 8, 96);
        float px = 0, py = 0;
        for (int i = 0; i <= segments; ++i) {
            const float a = -kTau / 4.0f + kTau * (t0 + (t1 - t0) * i / segments);
            const float qx = x + rr * std::cos(a), qy = y + rr * std::sin(a);
            if (i) quad_line(px, py, qx, qy, th, c);
            px = qx;
            py = qy;
        }
    }
    bool text_supported() const override { return false; }
    void text(float, float, float, OverlayColor, const char*, OverlayAlign,
              OverlaySpace) override {}
    float text_width(const char*, float, OverlaySpace) const override { return 0.0f; }

private:
    void quad_line(float ax, float ay, float bx, float by, float th, OverlayColor c) {
        const float dx = bx - ax, dy = by - ay;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len <= 0.0f) return;
        const float nx = -dy / len * th * 0.5f, ny = dx / len * th * 0.5f;
        const SDL_Color col{c.r, c.g, c.b, c.a};
        const SDL_Vertex v[4] = {
            {{ax + nx, ay + ny}, col, {0, 0}}, {{bx + nx, by + ny}, col, {0, 0}},
            {{bx - nx, by - ny}, col, {0, 0}}, {{ax - nx, ay - ny}, col, {0, 0}}};
        const int idx[6] = {0, 1, 2, 0, 2, 3};
        SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);
        SDL_RenderGeometry(r_, nullptr, v, 4, idx, 6);
    }
    SDL_Renderer* r_;
};
#endif

#if defined(GBARECOMP_RUNTIME_UI)
class ImGuiOverlay final : public OverlayBase {
public:
    ImGuiOverlay(const Backend* b, ImDrawList* dl, std::uint32_t now)
        : OverlayBase(b, now), dl_(dl) {}

    static ImU32 col(OverlayColor c) { return IM_COL32(c.r, c.g, c.b, c.a); }
    ImVec2 pt(float x, float y, OverlaySpace s) const {
        float dx, dy;
        to_drawable(x, y, s, &dx, &dy);
        return ImVec2(dx, dy);
    }

    void line(float x0, float y0, float x1, float y1, float thickness,
              OverlayColor c, OverlaySpace s) override {
        dl_->AddLine(pt(x0, y0, s), pt(x1, y1, s), col(c),
                     std::max(1.0f, thickness * scale(s)));
    }
    void polyline(const OverlayPoint* pts, std::size_t n, float thickness,
                  OverlayColor c, OverlaySpace s) override {
        if (n < 2) return;
        std::vector<ImVec2> v;
        v.reserve(n);
        for (std::size_t i = 0; i < n; ++i) v.push_back(pt(pts[i].x, pts[i].y, s));
        dl_->AddPolyline(v.data(), static_cast<int>(v.size()), col(c), ImDrawFlags_None,
                         std::max(1.0f, thickness * scale(s)));
    }
    void fill_rect(float x, float y, float w, float h, float rounding,
                   OverlayColor c, OverlaySpace s) override {
        const float k = scale(s);
        const ImVec2 a = pt(x, y, s);
        dl_->AddRectFilled(a, ImVec2(a.x + w * k, a.y + h * k), col(c), rounding * k);
    }
    void stroke_rect(float x, float y, float w, float h, float rounding,
                     float thickness, OverlayColor c, OverlaySpace s) override {
        const float k = scale(s);
        const ImVec2 a = pt(x, y, s);
        dl_->AddRect(a, ImVec2(a.x + w * k, a.y + h * k), col(c), rounding * k,
                     ImDrawFlags_None, std::max(1.0f, thickness * k));
    }
    void fill_circle(float cx, float cy, float radius, OverlayColor c,
                     OverlaySpace s) override {
        dl_->AddCircleFilled(pt(cx, cy, s), radius * scale(s), col(c));
    }
    void stroke_circle(float cx, float cy, float radius, float thickness,
                       OverlayColor c, OverlaySpace s) override {
        dl_->AddCircle(pt(cx, cy, s), radius * scale(s), col(c), 0,
                       std::max(1.0f, thickness * scale(s)));
    }
    void arc(float cx, float cy, float radius, float thickness, float t0,
             float t1, OverlayColor c, OverlaySpace s) override {
        const float a0 = -kTau / 4.0f + kTau * t0;
        const float a1 = -kTau / 4.0f + kTau * t1;
        dl_->PathClear();
        dl_->PathArcTo(pt(cx, cy, s), radius * scale(s), a0, a1);
        dl_->PathStroke(col(c), ImDrawFlags_None, std::max(1.0f, thickness * scale(s)));
    }
    bool text_supported() const override { return true; }
    void text(float x, float y, float size, OverlayColor c, const char* utf8,
              OverlayAlign align, OverlaySpace s) override {
        if (!utf8 || !*utf8) return;
        const float px = size * scale(s);
        ImFont* font = ImGui::GetFont();
        const ImVec2 extent = font->CalcTextSizeA(px, FLT_MAX, 0.0f, utf8);
        ImVec2 p = pt(x, y, s);
        if (align == OverlayAlign::Center) p.x -= extent.x * 0.5f;
        else if (align == OverlayAlign::Right) p.x -= extent.x;
        dl_->AddText(font, px, p, col(c), utf8);
    }
    float text_width(const char* utf8, float size, OverlaySpace s) const override {
        if (!utf8 || !*utf8) return 0.0f;
        const float px = size * scale(s);
        return ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, utf8).x /
               std::max(0.0001f, scale(s));
    }

private:
    ImDrawList* dl_;
};
#endif

void draw_touch_pad(Backend* b, HostOverlay& ov) {
    if (!b->pad_visible || !b->touch_controls) return;
    const PadLayout p = compute_pad_layout(b);
    const uint16_t held = active_touch_buttons(b);
    const auto S = OverlaySpace::Drawable;
    const float mm = b->px_per_mm;
    // Every control: a dark translucent backing (legible over any scenery),
    // a bright outline, and a solid gold fill while pressed.
    const OverlayColor backing{12, 16, 28, 150};
    const OverlayColor outline{240, 244, 252, 210};
    const OverlayColor pressed{255, 214, 74, 230};
    const OverlayColor label{255, 255, 255, 235};
    const float line = std::max(2.0f, 0.45f * mm);
    auto on = [held](int bit) { return (held & (1u << bit)) != 0; };

    // D-pad cross: backing + outline per arm, pressed arm highlighted.
    const float arm = p.dpad.r, t = p.dpad_thick, cx = p.dpad.x, cy = p.dpad.y;
    ov.fill_rect(cx - t * 0.5f, cy - arm, t, arm * 2.0f, t * 0.2f, backing, S);
    ov.fill_rect(cx - arm, cy - t * 0.5f, arm * 2.0f, t, t * 0.2f, backing, S);
    const float half = arm - t * 0.5f;
    struct Arm { int bit; float x, y, w, h; };
    const Arm arms[4] = {{6, cx - t * 0.5f, cy - arm, t, half},        // Up
                         {7, cx - t * 0.5f, cy + t * 0.5f, t, half},   // Down
                         {5, cx - arm, cy - t * 0.5f, half, t},        // Left
                         {4, cx + t * 0.5f, cy - t * 0.5f, half, t}};  // Right
    for (const Arm& a : arms)
        if (on(a.bit)) ov.fill_rect(a.x, a.y, a.w, a.h, t * 0.2f, pressed, S);
    ov.stroke_rect(cx - t * 0.5f, cy - arm, t, arm * 2.0f, t * 0.2f, line, outline, S);
    ov.stroke_rect(cx - arm, cy - t * 0.5f, arm * 2.0f, t, t * 0.2f, line, outline, S);

    auto round_button = [&](const PadCircle& c, int bit, OverlayColor tint, const char* text) {
        ov.fill_circle(c.x, c.y, c.r, on(bit) ? pressed : tint, S);
        ov.stroke_circle(c.x, c.y, c.r, line, outline, S);
        if (ov.text_supported())
            ov.text(c.x, c.y - 2.6f * mm, 5.2f * mm, label, text, OverlayAlign::Center, S);
    };
    round_button(p.a, 0, {196, 52, 64, 190}, "A");
    round_button(p.b, 1, {40, 120, 200, 190}, "B");

    auto pill = [&](const PadRect& r, int bit, const char* text, float radius) {
        ov.fill_rect(r.x, r.y, r.w, r.h, radius, on(bit) ? pressed : backing, S);
        ov.stroke_rect(r.x, r.y, r.w, r.h, radius, line, outline, S);
        if (ov.text_supported()) {
            const float size = std::min(r.h * 0.62f, 3.4f * mm);
            ov.text(r.x + r.w * 0.5f, r.y + (r.h - size) * 0.5f, size, label, text,
                    OverlayAlign::Center, S);
        }
    };
    pill(p.l, 9, "L", 2.0f * mm);
    pill(p.r, 8, "R", 2.0f * mm);
    pill(p.select, 2, "SELECT", p.select.h * 0.5f);
    pill(p.start, 3, "START", p.start.h * 0.5f);
}
void draw_pad_toggle(Backend* b, HostOverlay& ov) {
    if (!pad_toggle_available(b)) return;
    const PadLayout p = compute_pad_layout(b);
    const auto S = OverlaySpace::Drawable;
    const PadRect& r = p.toggle;
    bool held = false;
    for (const auto& t : b->touches) held = held || (t.active && t.toggle);
    const OverlayColor bg = held ? OverlayColor{80, 210, 255, 170}
                          : b->pad_visible ? OverlayColor{255, 214, 74, 120}
                                           : OverlayColor{20, 26, 38, 110};
    ov.fill_rect(r.x, r.y, r.w, r.h, r.h * 0.3f, bg, S);
    ov.stroke_rect(r.x, r.y, r.w, r.h, r.h * 0.3f, 1.5f, {230, 238, 248, 150}, S);
    // Minimal gamepad glyph: a cross on the left, two dots on the right.
    const float cx = r.x + r.w * 0.32f, cy = r.y + r.h * 0.5f;
    const float s = r.h * 0.18f;
    ov.fill_rect(cx - s * 0.4f, cy - s * 1.2f, s * 0.8f, s * 2.4f, 0, {230, 238, 248, 190}, S);
    ov.fill_rect(cx - s * 1.2f, cy - s * 0.4f, s * 2.4f, s * 0.8f, 0, {230, 238, 248, 190}, S);
    ov.fill_circle(r.x + r.w * 0.68f, cy - s * 0.5f, s * 0.55f, {230, 238, 248, 190}, S);
    ov.fill_circle(r.x + r.w * 0.80f, cy + s * 0.5f, s * 0.55f, {230, 238, 248, 190}, S);
}

void draw_menu_button(Backend* b, HostOverlay& ov) {
    if (!menu_button_available(b)) return;
    const auto r = compute_pad_layout(b).menu;
    const auto space = OverlaySpace::Drawable;
    ov.fill_rect(r.x, r.y, r.w, r.h, r.h * 0.25f, {20, 26, 38, 170}, space);
    ov.stroke_rect(r.x, r.y, r.w, r.h, r.h * 0.25f, 1.5f, {230, 238, 248, 190}, space);
    if (ov.text_supported()) {
        const float size = 3.4f * b->px_per_mm;
        ov.text(r.x + r.w * 0.5f, r.y + (r.h - size) * 0.5f, size,
                {230, 238, 248, 235}, "Menu", OverlayAlign::Center, space);
    } else {
        for (int i = -1; i <= 1; ++i) {
            const float y = r.y + r.h * (0.5f + 0.2f * i);
            ov.line(r.x + r.w * 0.3f, y, r.x + r.w * 0.7f, y,
                    1.5f, {230, 238, 248, 235}, space);
        }
    }
}

// Progress ring for the engine-owned long press (opens runtime settings)
// when no game policy claims the gesture.
void draw_engine_long_press(Backend* b, HostOverlay& ov) {
    if (b->touch_claims & kTouchClaimLongPress) return;
#if defined(GBARECOMP_RUNTIME_UI)
    if (!b->runtime_ui) return;
#else
    return;
#endif
    const TouchHub& hub = TouchHub::instance();
    const std::uint32_t hold = hub.gesture_config().long_press_ms;
    const std::uint32_t now = touch_clock_ms();
    for (const TouchPointSnapshot& pt : hub.points()) {
        if (pt.moved || pt.long_pressed) continue;
        const std::uint32_t elapsed = now - pt.down_ms;
        if (elapsed < 150 || hold == 0) continue;
        const float progress = std::min(1.0f, static_cast<float>(elapsed) / hold);
        const float r = 7.0f * b->px_per_mm;
        ov.arc(pt.drawable_x, pt.drawable_y, r, 1.2f * b->px_per_mm, 0.0f, progress,
               {80, 210, 255, 200}, OverlaySpace::Drawable);
    }
}

// Persist [Touch] pad_visible in config.ini, preserving every other section.
void save_touch_config(const Backend* b) {
    if (b->touch_config_dir.empty()) return;
    const std::string path = b->touch_config_dir + "/config.ini";
    std::vector<std::string> kept;
    {
        std::ifstream f(path);
        std::string line;
        bool in_section = false;
        while (std::getline(f, line)) {
            while (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t s = line.find_first_not_of(" \t");
            const bool header = s != std::string::npos && line[s] == '[';
            if (header)
                in_section = line.compare(s, 7, "[Touch]") == 0 ||
                             line.compare(s, 7, "[Audio]") == 0;
            if (in_section) continue;
            kept.push_back(line);
        }
    }
    while (!kept.empty() && kept.back().empty()) kept.pop_back();
    std::ofstream f(path, std::ios::trunc);
    if (!f) return;
    for (const auto& l : kept) f << l << "\n";
    if (!kept.empty()) f << "\n";
    f << "[Touch]\n";
    if (b->pad_choice_saved)
        f << "pad_visible = " << (b->pad_visible ? 1 : 0) << "\n";
    if (b->toggle_pos_saved) {
        f << "toggle_x = " << b->toggle_fx << "\n";
        f << "toggle_y = " << b->toggle_fy << "\n";
    }
    if (b->audio_enhanced_saved) {
        f << "\n[Audio]\n";
        f << "enhanced = " << (b->audio_enhanced ? 1 : 0) << "\n";
    }
}

// GBA KEYINPUT bit order: 0=A 1=B 2=Sel 3=Sta 4=Right 5=Left 6=Up 7=Down 8=R 9=L.
// Defaults MATCH recomp-ui's generic keybinds defaults (keybinds.c) so the
// launcher's rebind page and the game agree even before keybinds.ini exists:
// A=X, B=Z, L=C, R=V, Start=Return, Select=RShift, D-pad=arrows.
// (This supersedes the pre-launcher hardcoded Z/X/A/S layout — one defaults
// source across the recomp ecosystem; rebind in the launcher to taste.)
const SDL_Scancode kDefaultBinds[10] = {
    SDL_SCANCODE_X,       // A
    SDL_SCANCODE_Z,       // B
    SDL_SCANCODE_RSHIFT,  // Select
    SDL_SCANCODE_RETURN,  // Start
    SDL_SCANCODE_RIGHT,   // Right
    SDL_SCANCODE_LEFT,    // Left
    SDL_SCANCODE_UP,      // Up
    SDL_SCANCODE_DOWN,    // Down
    SDL_SCANCODE_V,       // R
    SDL_SCANCODE_C,       // L
};

// keybinds.ini [player1] key name -> GBA KEYINPUT bit. x/y/l2/r2/l3/r3 from
// the generic 16-slot format are ignored (no GBA equivalent).
const struct { const char* name; int bit; } kBindKeys[] = {
    { "a", 0 }, { "b", 1 }, { "select", 2 }, { "start", 3 },
    { "right", 4 }, { "left", 5 }, { "up", 6 }, { "down", 7 },
    { "r", 8 }, { "l", 9 },
};

// config.ini [KeyMap] key names, in HostHotkey order, with the same defaults
// recomp-ui's hotkey panel displays for the GBA catalog.
const char* const kHotkeyNames[HK_COUNT] = {
    "Fullscreen", "Pause", "Turbo",
    "WindowBigger", "WindowSmaller",
    "VolumeUp", "VolumeDown", "DisplayPerf",
    "SolarBrighter", "SolarDimmer", "SolarLive",
};
const char* const kHotkeyDefaults[HK_COUNT] = {
    "Alt+Return", "Shift+P", "Tab",
    "", "",
    "", "", "F",
    "", "", "",
};

// SDL_GetScancodeFromName plus the same lowercase aliases recomp-ui's
// keybinds.c accepts, so a file either side writes round-trips identically.
SDL_Scancode scancode_from_name(const char* name) {
    if (!name || !*name) return SDL_SCANCODE_UNKNOWN;
    SDL_Scancode sc = SDL_GetScancodeFromName(name);
    if (sc != SDL_SCANCODE_UNKNOWN) return sc;
    std::string b;
    for (const char* p = name; *p; ++p) b += (char)std::tolower((unsigned char)*p);
    if (b == "enter" || b == "return") return SDL_SCANCODE_RETURN;
    if (b == "tab")       return SDL_SCANCODE_TAB;
    if (b == "space")     return SDL_SCANCODE_SPACE;
    if (b == "lshift")    return SDL_SCANCODE_LSHIFT;
    if (b == "rshift")    return SDL_SCANCODE_RSHIFT;
    if (b == "lctrl")     return SDL_SCANCODE_LCTRL;
    if (b == "rctrl")     return SDL_SCANCODE_RCTRL;
    if (b == "lalt")      return SDL_SCANCODE_LALT;
    if (b == "ralt")      return SDL_SCANCODE_RALT;
    if (b == "backslash") return SDL_SCANCODE_BACKSLASH;
    if (b == "escape" || b == "esc") return SDL_SCANCODE_ESCAPE;
    if (b == "backspace") return SDL_SCANCODE_BACKSPACE;
    return SDL_SCANCODE_UNKNOWN;
}

// Parse a [KeyMap] value ("Ctrl+R", "Alt+Return", "F", "" = unbound) into a
// HotkeyBind. Mirrors the format recomp-ui's hotkey editor writes
// (SDL keycode name with Ctrl+/Alt+/Shift+ prefixes).
HotkeyBind parse_hotkey(const char* value) {
    HotkeyBind hb;
    if (!value || !*value) return hb;
    std::string v = value;
    Uint16 mods = 0;
    for (;;) {
        if (v.rfind("Ctrl+", 0) == 0)       { mods |= KMOD_CTRL;  v.erase(0, 5); }
        else if (v.rfind("Alt+", 0) == 0)   { mods |= KMOD_ALT;   v.erase(0, 4); }
        else if (v.rfind("Shift+", 0) == 0) { mods |= KMOD_SHIFT; v.erase(0, 6); }
        else break;
    }
    SDL_Keycode k = SDL_GetKeyFromName(v.c_str());
    if (k == SDLK_UNKNOWN) return hb;   // unparseable = unbound
    hb.key = k;
    hb.mods = mods;
    return hb;
}

// True when `hb` is bound and its required modifiers are (all) held. Ctrl/
// Alt/Shift not required by the binding must NOT be held — so "P" and
// "Shift+P" stay distinct bindings.
bool hotkey_mods_ok(const HotkeyBind& hb, Uint16 state_mods) {
    auto want = [&](Uint16 m) { return (hb.mods & m) != 0; };
    auto held = [&](Uint16 m) { return (state_mods & m) != 0; };
    return want(KMOD_CTRL) == held(KMOD_CTRL) &&
           want(KMOD_ALT) == held(KMOD_ALT) &&
           want(KMOD_SHIFT) == held(KMOD_SHIFT);
}

// Minimal INI section scan shared by keybinds.ini and config.ini [KeyMap]:
// calls fn(key, value) for each assignment inside `section`.
template <typename Fn>
void ini_scan_section(const char* path, const char* section, Fn fn) {
    std::FILE* f = std::fopen(path, "r");
    if (!f) return;
    char line[512];
    bool in_section = false;
    while (std::fgets(line, sizeof(line), f)) {
        char* s = line;
        while (*s == ' ' || *s == '\t') ++s;
        size_t n = std::strlen(s);
        while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t'))
            s[--n] = '\0';
        if (!*s || *s == '#' || *s == ';') continue;
        if (*s == '[') {
            char* close = std::strchr(s, ']');
            if (close) *close = '\0';
            in_section = SDL_strcasecmp(s + 1, section) == 0;
            continue;
        }
        if (!in_section) continue;
        char* eq = std::strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char* key = s;
        char* val = eq + 1;
        size_t kl = std::strlen(key);
        while (kl && (key[kl-1] == ' ' || key[kl-1] == '\t')) key[--kl] = '\0';
        while (*val == ' ' || *val == '\t') ++val;
        char* hash = std::strchr(val, '#');
        if (hash) *hash = '\0';
        size_t vl = std::strlen(val);
        while (vl && (val[vl-1] == ' ' || val[vl-1] == '\t')) val[--vl] = '\0';
        fn(key, val);
    }
    std::fclose(f);
}

// Resolve the screen model: the per-game [video].screen from game.toml
// (`toml_screen`) is the default; GBARECOMP_SCREEN overrides it at launch.
// Unset/unrecognized → Raw (passthrough). Tokens: raw|unlit|frontlit|
// backlit|classic.
runtime::ColorSettings resolve_color_settings(const char* toml_screen) {
    runtime::ColorSettings s;
    runtime::ScreenKind k;
    if (toml_screen && runtime::screen_kind_from_name(toml_screen, k)) s.screen = k;
    if (const char* env = std::getenv("GBARECOMP_SCREEN")) {
        if (runtime::screen_kind_from_name(env, k)) s.screen = k;
    }
    return s;
}

// SDL audio pull callback: render exactly `len` bytes of device-rate stereo S16
// from the bridge ring. The bridge emits faded silence (not raw zeros) before
// prime / on underrun, so a momentarily-starved producer no longer clicks.
void gba_audio_callback(void* userdata, Uint8* stream, int len) {
    auto* b = static_cast<Backend*>(userdata);
    SDL_memset(stream, 0, len);
    int frames = len / static_cast<int>(2 * sizeof(int16_t));
    if (b && b->audio_mtx) {
        SDL_LockMutex(b->audio_mtx);
        if (b->bridge_ready)
            rab_pull(&b->bridge, reinterpret_cast<int16_t*>(stream), frames);
        SDL_UnlockMutex(b->audio_mtx);
    } else {
        SDL_memset(stream, 0, len);
    }
}

#if defined(GBARECOMP_RUNTIME_UI)
bool runtime_imgui_init(Backend* b) {
    IMGUI_CHECKVERSION();
    b->runtime_imgui_context = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    ImGui::StyleColorsDark();
#if defined(__ANDROID__)
    io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
    io.FontGlobalScale = 1.75f;
    ImGui::GetStyle().ScaleAllSizes(1.75f);
    ImGui::GetStyle().TouchExtraPadding = ImVec2(5.0f, 5.0f);
#endif

    if (!ImGui_ImplSDL2_InitForSDLRenderer(b->window, b->renderer)) {
        std::fprintf(stderr,
                     "host_window: ImGui SDL2 platform initialization failed\n");
        ImGui::DestroyContext();
        b->runtime_imgui_context = nullptr;
        return false;
    }
    if (!ImGui_ImplSDLRenderer2_Init(b->renderer)) {
        std::fprintf(stderr,
                     "host_window: ImGui SDL_Renderer2 initialization failed\n");
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
        b->runtime_imgui_context = nullptr;
        return false;
    }
    b->runtime_imgui_ready = true;
    return true;
}

void runtime_imgui_shutdown(Backend* b) {
    if (!b->runtime_imgui_ready) return;
    ImGui::SetCurrentContext(b->runtime_imgui_context);
    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    b->runtime_imgui_context = nullptr;
    b->runtime_imgui_ready = false;
}

bool runtime_menu_open(const Backend* b) {
    return b->runtime_ui && recomp_runtime_ui_is_open(b->runtime_ui);
}
#endif

// Show FPS: the readout in a corner of the screen, for full-screen and
// handheld play where there is no title bar to carry it.
void draw_fps(Backend* b, HostOverlay& ov) {
    if (!b->fps_readout || b->fps_value <= 0.0 || !ov.text_supported()) return;
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f fps", b->fps_value);
    const float mm = ov.drawable_px_per_mm();
    const float size = 3.0f * mm, pad = 1.0f * mm;
    const float w = ov.text_width(text, size, OverlaySpace::Drawable) + pad * 2.0f;
    const float h = size + pad * 2.0f;
    const HostOverlay::Insets in = ov.safe_insets();
    const float x = static_cast<float>(in.left) + pad * 2.0f;
    const float y = static_cast<float>(in.top) + pad * 2.0f;
    ov.fill_rect(x, y, w, h, pad, {0, 0, 0, 170}, OverlaySpace::Drawable);
    ov.text(x + pad, y + pad, size, {255, 255, 255, 235}, text, OverlayAlign::Left,
            OverlaySpace::Drawable);
}

// Host chrome drawn over the game image, in order: the game's host overlay,
// the virtual pad and its toggle, the engine long-press cue, then (runtime UI
// builds) the settings menu on top. Nothing here reads or writes guest state
// except through the game's own overlay callback.
void draw_host_chrome(Backend* b, HostOverlay& ov, bool menu_open) {
    if (menu_open) return;
    draw_fps(b, ov);
    if (b->host_overlay) b->host_overlay(&ov);
    draw_touch_pad(b, ov);
    draw_pad_toggle(b, ov);
    draw_menu_button(b, ov);
    draw_engine_long_press(b, ov);
}

void render_host_layers(Backend* b) {
#if defined(GBARECOMP_RUNTIME_UI)
    const bool menu_open = runtime_menu_open(b);
#else
    const bool menu_open = false;
#endif
    const bool chrome = !menu_open &&
        (b->host_overlay || b->fps_readout || (b->pad_visible && b->touch_controls) ||
         pad_toggle_available(b) || touch_input_enabled(b));
#ifdef GBA_CAMERA_INPUT
    const char* zoom_label = menu_open ? nullptr : recomp_camera_indicator();
    if (!zoom_label && !chrome && !menu_open) return;
#else
    if (!chrome && !menu_open) return;
#endif

    // Native GBA presentation uses a 240x160 SDL logical size. Host chrome
    // renders into the full drawable, then the exact game state is restored.
    int logical_w = 0;
    int logical_h = 0;
    SDL_Rect viewport{};
    float scale_x = 1.0f, scale_y = 1.0f;
    SDL_RenderGetLogicalSize(b->renderer, &logical_w, &logical_h);
    SDL_RenderGetScale(b->renderer, &scale_x, &scale_y);
    // Query the viewport in drawable pixels. At fractional logical scales,
    // SDL rounds a logical-coordinate viewport down to whole guest pixels.
    // Restoring that rounded rectangle would shrink/shift subsequent frames.
    SDL_RenderSetScale(b->renderer, 1.0f, 1.0f);
    SDL_RenderGetViewport(b->renderer, &viewport);
    SDL_RenderSetLogicalSize(b->renderer, 0, 0);
    SDL_RenderSetViewport(b->renderer, nullptr);
    const std::uint32_t now = touch_clock_ms();

#if defined(GBARECOMP_RUNTIME_UI)
    if (b->runtime_imgui_ready) {
        ImGui::SetCurrentContext(b->runtime_imgui_context);
        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        ImGuiOverlay ov(b, ImGui::GetBackgroundDrawList(), now);
        draw_host_chrome(b, ov, menu_open);
#ifdef GBA_CAMERA_INPUT
        if (zoom_label) {
            auto* list=ImGui::GetForegroundDrawList();
            const auto size=ImGui::CalcTextSize(zoom_label);
            const float y=ImGui::GetIO().DisplaySize.y-size.y-22;
            list->AddRectFilled({10,y-5},{26+size.x,y+size.y+5},IM_COL32(0,0,0,195),4);
            list->AddText({18,y},IM_COL32_WHITE,zoom_label);
        }
#endif
        if (menu_open) recomp_runtime_ui_render_imgui(b->runtime_ui);
        ImGui::Render();
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), b->renderer);
    } else
#endif
    {
#if SDL_VERSION_ATLEAST(2, 0, 18)
        SdlOverlay ov(b, b->renderer, now);
        draw_host_chrome(b, ov, menu_open);
#endif
    }

    SDL_RenderSetLogicalSize(b->renderer, logical_w, logical_h);
    SDL_RenderSetScale(b->renderer, 1.0f, 1.0f);
    SDL_RenderSetViewport(b->renderer, &viewport);
    // SDL2-compat reports the effective logical*user scale, while SetScale
    // accepts the user factor. Native SDL2 uses an absolute scale. Observe
    // each backend's effective unit factor instead of reapplying the logical
    // letterbox multiplier on every overlay frame (3 -> 9 -> 27 -> ...).
    float unit_scale_x = 1.0f, unit_scale_y = 1.0f;
    SDL_RenderGetScale(b->renderer, &unit_scale_x, &unit_scale_y);
    SDL_RenderSetScale(b->renderer,
        scale_x / (unit_scale_x > 0.0f ? unit_scale_x : 1.0f),
        scale_y / (unit_scale_y > 0.0f ? unit_scale_y : 1.0f));
    SDL_SetRenderDrawBlendMode(b->renderer, SDL_BLENDMODE_NONE);
}

// The presentation rectangle every present path uses, so touch mapping and
// host chrome follow exactly what was drawn.
PresentationLayout current_presentation_layout(Backend* b, int* out_w, int* out_h) {
    int drawable_w = 0;
    int drawable_h = 0;
#if defined(__ANDROID__)
    if (SDL_GetRendererOutputSize(b->renderer, &drawable_w, &drawable_h) != 0 ||
        drawable_w <= 0 || drawable_h <= 0) {
        SDL_GetWindowSize(b->window, &drawable_w, &drawable_h);
    }
    // Fit every game to the real Activity surface at its selected aspect.
    // Touch controls already draw over that surface and use this same layout
    // for input mapping; reserving fixed side rails shrinks pad-only games
    // even when the player uses a controller or hides the pad.
    PresentationLayout layout = compute_adaptive_presentation_layout(
        drawable_w, drawable_h, b->base_w, b->base_h);
#else
    PresentationLayout layout{};
    if (!b->expanded_view && !b->resize_driven_view) {
        // Mirror SDL_RenderSetLogicalSize's letterbox so touch maps exactly.
        if (SDL_GetRendererOutputSize(b->renderer, &drawable_w, &drawable_h) != 0)
            SDL_GetWindowSize(b->window, &drawable_w, &drawable_h);
        if (drawable_w > 0 && drawable_h > 0) {
            const float want = static_cast<float>(b->base_w) / b->base_h;
            const float real = static_cast<float>(drawable_w) / drawable_h;
            if (std::fabs(want - real) < 0.0001f) {
                layout = {0, 0, drawable_w, drawable_h, 0};
            } else if (want > real) {
                const float scale = static_cast<float>(drawable_w) / b->base_w;
                const int h = static_cast<int>(std::floor(b->base_h * scale));
                layout = {0, (drawable_h - h) / 2, drawable_w, h, 0};
            } else {
                const float scale = static_cast<float>(drawable_h) / b->base_h;
                const int w = static_cast<int>(std::floor(b->base_w * scale));
                layout = {(drawable_w - w) / 2, 0, w, drawable_h, 0};
            }
        }
    } else {
        // Preserve the established renderer-output path for fixed-width
        // extended views (including MMZ). Resize-driven view uses the same
        // live client dimensions that selected its logical width, so the
        // texture and destination cannot disagree on backends whose renderer
        // output stays pinned to the original streaming target.
        if (b->resize_driven_view) {
            SDL_GetWindowSize(b->window, &drawable_w, &drawable_h);
        } else if (SDL_GetRendererOutputSize(
                       b->renderer, &drawable_w, &drawable_h) != 0) {
            SDL_GetWindowSize(b->window, &drawable_w, &drawable_h);
        }
        layout = b->resize_driven_view
            ? compute_adaptive_presentation_layout(drawable_w, drawable_h, b->base_w, b->base_h)
            : compute_presentation_layout(drawable_w, drawable_h, b->base_w, b->base_h);
    }
#endif
    if (b->integer_scale)
        layout = compute_integer_presentation_layout(drawable_w, drawable_h, b->base_w, b->base_h);
    // Portrait top anchoring (per-present game request): the image hugs the
    // top safe edge so host-drawn controls get all of the space below it.
#if defined(__ANDROID__)
    const bool explicit_destination = true;
#else
    // The fixed native desktop path presents through SDL's logical size,
    // which always centres; only explicit-destination paths can anchor.
    const bool explicit_destination = b->expanded_view || b->resize_driven_view || b->integer_scale;
#endif
    if (explicit_destination && b->anchor_top && drawable_h > drawable_w &&
        layout.height > 0 && layout.height < drawable_h) {
        layout.y = std::min(b->safe_insets.top, drawable_h - layout.height);
    }
    *out_w = drawable_w;
    *out_h = drawable_h;
    return layout;
}

void publish_touch_presentation(Backend* b) {
    TouchPresentation p;
    p.drawable_width = b->last_drawable_w;
    p.drawable_height = b->last_drawable_h;
    p.layout = b->last_layout;
    p.view_width = b->base_w;
    p.view_height = b->base_h;
    p.extra_left = b->margin_left;
    p.extra_right = b->margin_right;
    p.extra_top = b->margin_top;
    p.extra_bottom = b->margin_bottom;
    p.drawable_px_per_mm = b->px_per_mm;
    p.safe_insets = b->safe_insets;
    TouchHub::instance().set_presentation(p);
}

#if defined(GBARECOMP_RUNTIME_UI)
// Open the runtime settings menu from a touch gesture and make sure the
// fingers that triggered it cannot click the freshly opened menu.
void open_runtime_menu_from_touch(Backend* b) {
    if (!b->runtime_ui || recomp_runtime_ui_is_open(b->runtime_ui)) return;
    int active_fingers = 0;
    for (const auto& t : b->touches)
        if (t.active) ++active_fingers;
    recomp_runtime_ui_open(b->runtime_ui);
    b->runtime_ui_suppressed_touch_releases = active_fingers;
    b->runtime_ui_suppress_touch_until =
        active_fingers ? 0 : SDL_GetTicks() + 250;
    if (b->runtime_imgui_ready) {
        ImGui::SetCurrentContext(b->runtime_imgui_context);
        ImGui::GetIO().ClearInputMouse();
    }
    TouchHub::instance().cancel_all(touch_clock_ms());
    clear_touches(b);
}
#endif

#if defined(GBARECOMP_RUNTIME_UI)

// A direction from the D-pad or the left stick: forwarded, and remembered so
// runtime_ui_repeat() repeats it while held.
void runtime_ui_direction(Backend* b, RecompRuntimeUiInput input, bool pressed) {
    recomp_runtime_ui_handle_input(b->runtime_ui, input, pressed ? 1 : 0, 0);
    if (pressed) {
        b->runtime_ui_dir = static_cast<int>(input);
        b->runtime_ui_dir_since = b->runtime_ui_dir_last = SDL_GetTicks();
    } else if (b->runtime_ui_dir == static_cast<int>(input)) {
        b->runtime_ui_dir = -1;
    }
}

// Controller buttons and the stick send no repeats of their own: a direction
// held for 380 ms then steps every 90 ms, as a held arrow key does.
void runtime_ui_repeat(Backend* b) {
    RecompRuntimeUi* ui = b->runtime_ui;
    if (!ui || !recomp_runtime_ui_is_open(ui)) {
        b->runtime_ui_dir = -1;
        b->runtime_ui_stick_x = b->runtime_ui_stick_y = 0;
        return;
    }
#if defined(RECOMP_RUNTIME_UI_HAS_TEXT)
    if (recomp_runtime_ui_wants_text_input(ui)) {
        b->runtime_ui_dir = -1;
        b->runtime_ui_stick_x = b->runtime_ui_stick_y = 0;
        return;
    }
#endif
    if (b->runtime_ui_dir < 0) return;
    const Uint32 now = SDL_GetTicks();
    if (now - b->runtime_ui_dir_since < 380 || now - b->runtime_ui_dir_last < 90) return;
    b->runtime_ui_dir_last = now;
    recomp_runtime_ui_handle_input(ui, static_cast<RecompRuntimeUiInput>(b->runtime_ui_dir), 1, 1);
}

void runtime_ui_toggle(RecompRuntimeUi* ui) {
    if (recomp_runtime_ui_is_open(ui)) recomp_runtime_ui_close(ui);
    else recomp_runtime_ui_open(ui);
}

bool runtime_ui_event(Backend* b, const SDL_Event& e) {
    RecompRuntimeUi* ui = b->runtime_ui;
    if (!ui) return false;
    // From a controller the menu opens and closes with a stick click (L3/R3,
    // which GBA games have no use for) or the Select+Start chord, for
    // handhelds whose Guide/Home button belongs to the system. Start also
    // closes an open menu.
    if (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP) {
        const Uint8 button = e.cbutton.button;
        const bool down = e.type == SDL_CONTROLLERBUTTONDOWN;
        SDL_GameController* pad = SDL_GameControllerFromInstanceID(e.cbutton.which);
        if (button == SDL_CONTROLLER_BUTTON_LEFTSTICK || button == SDL_CONTROLLER_BUTTON_RIGHTSTICK) {
            if (down) runtime_ui_toggle(ui);
            return true;
        }
        if (down && pad &&
            ((button == SDL_CONTROLLER_BUTTON_START &&
              SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK)) ||
             (button == SDL_CONTROLLER_BUTTON_BACK &&
              SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START)))) {
            b->runtime_ui_chord_held = true;
            runtime_ui_toggle(ui);
            return true;
        }
        if (button == SDL_CONTROLLER_BUTTON_START && recomp_runtime_ui_is_open(ui)) {
            if (down && !b->runtime_ui_chord_held) recomp_runtime_ui_close(ui);
            return true;
        }
    }
    if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE &&
        !recomp_runtime_ui_is_open(ui)) {
        recomp_runtime_ui_open(ui);
        return true;
    }
    // A focused text field owns the keyboard. ImGui already saw this event
    // (ImGui_ImplSDL2_ProcessEvent runs first in pump()), so the field is
    // receiving the keystrokes; mapping them to navigation as well would move
    // the selection out from under the caret and letters would double as menu
    // input. Still swallow them so the guest never sees the player typing.
    //
    // Guarded because TEXT items post-date some recomp-ui pins: calling this
    // unconditionally would fail to link against an older submodule, which is
    // the same trap the gyro fields already avoid in launcher_seam.h.
#if defined(RECOMP_RUNTIME_UI_HAS_TEXT)
    if (recomp_runtime_ui_wants_text_input(ui)) return true;
#endif
    // The left stick moves through an open menu like the D-pad.
    if (e.type == SDL_CONTROLLERAXISMOTION) {
        if (!recomp_runtime_ui_is_open(ui)) return false;
        const bool x_axis = e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX;
        if (!x_axis && e.caxis.axis != SDL_CONTROLLER_AXIS_LEFTY) return true;
        const int dir = e.caxis.value > 16000 ? 1 : e.caxis.value < -16000 ? -1 : 0;
        int& held = x_axis ? b->runtime_ui_stick_x : b->runtime_ui_stick_y;
        if (dir == held) return true;
        auto input = [x_axis](int d) {
            return x_axis ? (d < 0 ? RECOMP_RUNTIME_UI_INPUT_LEFT : RECOMP_RUNTIME_UI_INPUT_RIGHT)
                          : (d < 0 ? RECOMP_RUNTIME_UI_INPUT_UP : RECOMP_RUNTIME_UI_INPUT_DOWN);
        };
        if (held) runtime_ui_direction(b, input(held), false);
        held = dir;
        if (dir) runtime_ui_direction(b, input(dir), true);
        return true;
    }
    if (e.type != SDL_KEYDOWN && e.type != SDL_KEYUP &&
        e.type != SDL_CONTROLLERBUTTONDOWN && e.type != SDL_CONTROLLERBUTTONUP)
        return false;
    // Platform Back closes an open menu; while the menu is closed it belongs
    // to the touch layer (a Back gesture for the game, or opening the menu).
    if ((e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) &&
        e.key.keysym.scancode == SDL_SCANCODE_AC_BACK &&
        !recomp_runtime_ui_is_open(ui))
        return false;
    RecompRuntimeUiInput input;
    bool mapped = true;
    const int pressed = e.type == SDL_KEYDOWN || e.type == SDL_CONTROLLERBUTTONDOWN;
    const int repeat = e.type == SDL_KEYDOWN ? e.key.repeat : 0;
    if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
        switch (e.key.keysym.scancode) {
            case SDL_SCANCODE_ESCAPE:
            case SDL_SCANCODE_AC_BACK: input = RECOMP_RUNTIME_UI_INPUT_BACK; break;
            case SDL_SCANCODE_UP: input = RECOMP_RUNTIME_UI_INPUT_UP; break;
            case SDL_SCANCODE_DOWN: input = RECOMP_RUNTIME_UI_INPUT_DOWN; break;
            case SDL_SCANCODE_LEFT: input = RECOMP_RUNTIME_UI_INPUT_LEFT; break;
            case SDL_SCANCODE_RIGHT: input = RECOMP_RUNTIME_UI_INPUT_RIGHT; break;
            case SDL_SCANCODE_RETURN:
            case SDL_SCANCODE_SPACE: input = RECOMP_RUNTIME_UI_INPUT_ACCEPT; break;
            default: mapped = false; break;
        }
    } else {
        switch (e.cbutton.button) {
            case SDL_CONTROLLER_BUTTON_GUIDE:
                if (pressed) {
                    if (recomp_runtime_ui_is_open(ui)) recomp_runtime_ui_close(ui);
                    else recomp_runtime_ui_open(ui);
                }
                return true;
            case SDL_CONTROLLER_BUTTON_DPAD_UP:
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
            case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
            case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                if (recomp_runtime_ui_is_open(ui)) {
                    const Uint8 button = e.cbutton.button;
                    runtime_ui_direction(
                        b,
                        button == SDL_CONTROLLER_BUTTON_DPAD_UP ? RECOMP_RUNTIME_UI_INPUT_UP
                        : button == SDL_CONTROLLER_BUTTON_DPAD_DOWN ? RECOMP_RUNTIME_UI_INPUT_DOWN
                        : button == SDL_CONTROLLER_BUTTON_DPAD_LEFT ? RECOMP_RUNTIME_UI_INPUT_LEFT
                                                                    : RECOMP_RUNTIME_UI_INPUT_RIGHT,
                        pressed != 0);
                    return true;
                }
                return false;
            case SDL_CONTROLLER_BUTTON_A: input = RECOMP_RUNTIME_UI_INPUT_ACCEPT; break;
            case SDL_CONTROLLER_BUTTON_B: input = RECOMP_RUNTIME_UI_INPUT_BACK; break;
            default: mapped = false; break;
        }
    }
    if (mapped && recomp_runtime_ui_is_open(ui))
        recomp_runtime_ui_handle_input(ui, input, pressed, repeat);
    return recomp_runtime_ui_is_open(ui) || mapped;
}
#endif

}  // namespace

HostWindow::HostWindow() = default;

HostWindow::~HostWindow() {
    close();
}

bool HostWindow::is_available() { return true; }

void HostWindow::report_graphics_error(const char* reason) {
    const std::string message = std::string(
#if defined(__ANDROID__) && defined(GBARECOMP_NATIVE_DRAW_JOBS)
        "This experimental graphics build requires OpenGL ES 3.0 and a compatible GPU driver. "
        "Graphics could not start or continue on this device.\n\n"
#elif defined(__ANDROID__)
        "The Android graphics window could not start or continue on this device.\n\n"
#else
        "This game needs a supported GPU and graphics driver. It cannot continue "
        "on this device.\n\n"
#endif
        ) + (reason ? reason : "Graphics are unavailable.");
    std::fprintf(stderr, "[gbarecomp:graphics] %s\n", message.c_str());
    const auto hidden = [](const char* name) {
        const char* value = std::getenv(name);
        return value && *value && *value != '0';
    };
    if (capture::requested() || hidden("GBARECOMP_WINDOW_HIDDEN") || hidden("LNG_TEST_HIDDEN"))
        return;
    if (SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Graphics unavailable",
                                 message.c_str(), nullptr) != 0)
        std::fprintf(stderr, "[gbarecomp:graphics] Could not display the error: %s\n", SDL_GetError());
}

bool HostWindow::open(int scale, int base_w, int base_h, const char* title,
                      const char* screen, bool linear_filter, bool sharp_filter,
                      bool resize_driven_view,
                      bool freely_resizable_window, int audio_rate) {
    if (open_) return true;
    if (scale < 1) scale = 1;
    if (base_w < 1) base_w = 240;
    if (base_h < 1) base_h = 160;

    if (SDL_WasInit(SDL_INIT_VIDEO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
            std::fprintf(stderr, "host_window: SDL_InitSubSystem(VIDEO) failed: %s\n",
                         SDL_GetError());
            return false;
        }
    }
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
        // Non-fatal if audio fails — keep video working.
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            std::fprintf(stderr, "host_window: SDL_InitSubSystem(AUDIO) failed: %s\n",
                         SDL_GetError());
        }
    }
    const Uint32 controller_flags =
        SDL_INIT_GAMECONTROLLER | SDL_INIT_SENSOR;
    if ((SDL_WasInit(controller_flags) & controller_flags) !=
        controller_flags) {
        // HIDAPI is required for DualSense motion data on Windows. This hint
        // is the SDL default, but setting it before subsystem init makes the
        // intended driver explicit when a global SDL config changed it.
        SDL_SetHintWithPriority("SDL_JOYSTICK_HIDAPI_PS5", "1",
                                SDL_HINT_DEFAULT);
        // Bluetooth DualSense controllers start in basic-report mode.
        // Enhanced reports carry gyro/accelerometer data (and rumble), so
        // request them before initializing the controller subsystem.
        SDL_SetHintWithPriority("SDL_JOYSTICK_HIDAPI_PS5_RUMBLE", "1",
                                SDL_HINT_DEFAULT);
        if (SDL_InitSubSystem(controller_flags) != 0) {
            std::fprintf(stderr,
                         "host_window: SDL controller/sensor init failed: %s\n",
                         SDL_GetError());
        }
    }

    auto* b = new Backend{};
    b->base_w = base_w;
    b->base_h = base_h;
    b->expanded_view = base_w != 240 || base_h != 160;
    b->resize_driven_view = resize_driven_view;
    b->freely_resizable_window = freely_resizable_window;
    b->linear_filter = linear_filter && !sharp_filter;
    b->sharp_filter = sharp_filter;
    b->scale = scale;
    b->title = title ? title : "gbarecomp";
#if defined(__ANDROID__)
    rp_init(&b->platform, {});
    b->touch_controls = true;
#else
    if (const char* touch_env = std::getenv("GBARECOMP_TOUCH_CONTROLS"))
        b->touch_controls = *touch_env && *touch_env != '0';
#endif
    b->pad_visible = b->touch_controls;
    // Desktop validation of inset-aware layouts: GBARECOMP_SAFE_INSETS=l,t,r,b
    // (drawable pixels). Android supplies real cutout insets separately.
    if (const char* insets = std::getenv("GBARECOMP_SAFE_INSETS")) {
        int l = 0, t = 0, r = 0, bo = 0;
        if (std::sscanf(insets, "%d,%d,%d,%d", &l, &t, &r, &bo) == 4) {
            b->safe_insets = {std::max(0, l), std::max(0, t), std::max(0, r),
                              std::max(0, bo)};
            b->insets_from_env = true;
        }
    }
#if defined(__ANDROID__)
    // Deliver the system Back button as SDL_SCANCODE_AC_BACK instead of letting
    // the Activity finish; the touch layer maps it to a Back gesture.
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    // Keep pumping while paused: the runtime persists saves on
    // WILLENTERBACKGROUND and then blocks itself in wait_for_foreground().
    // SDL's own blocking would stall inside SDL_PollEvent before those events
    // are ever delivered, so a backgrounded-then-killed app lost progress.
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, "0");
#endif
    std::memcpy(b->bind_sc, kDefaultBinds, sizeof(kDefaultBinds));
    for (int h = 0; h < HK_COUNT; ++h)
        b->hotkeys[h] = parse_hotkey(kHotkeyDefaults[h]);
    // Linear vs nearest scaling is a texture-creation-time hint.
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, linear_filter ? "linear" : "nearest");
    int win_w = base_w * scale;
    int win_h = base_h * scale;
    const char* hidden_env = std::getenv("GBARECOMP_WINDOW_HIDDEN");
    // Unattended capture: a never-shown window of exactly the capture size.
    const bool capturing = gbarecomp::capture::requested();
    if (capturing) {
        int cw = 0, ch = 0;
        gbarecomp::capture::window_size(&cw, &ch);
        if (cw > 0 && ch > 0) { win_w = cw; win_h = ch; }
    }
    const bool hidden_window = capturing || (hidden_env && *hidden_env && *hidden_env != '0');
    Uint32 window_flags = (hidden_window ? SDL_WINDOW_HIDDEN : SDL_WINDOW_SHOWN) |
        ((b->expanded_view || b->resize_driven_view ||
          b->freely_resizable_window)
             ? static_cast<Uint32>(SDL_WINDOW_RESIZABLE) : Uint32{0});
#if defined(__ANDROID__)
    // SDLActivity maps this hint (plus RESIZABLE) onto the Activity's
    // requested orientation; "any" becomes a full-sensor, live-rotating app.
    const char* orientation_hint =
        orientation_policy_ == 2 ? "LandscapeLeft LandscapeRight Portrait PortraitUpsideDown"
        : orientation_policy_ == 1 ? "Portrait PortraitUpsideDown"
                                   : "LandscapeLeft LandscapeRight";
    SDL_SetHint(SDL_HINT_ORIENTATIONS, orientation_hint);
    if (orientation_policy_ == 2) window_flags |= SDL_WINDOW_RESIZABLE;
    window_flags = rp_window_flags(window_flags | SDL_WINDOW_BORDERLESS);
#endif
#if defined(__ANDROID__) && defined(GBARECOMP_GPU_HD_EXPERIMENT)
    // Keep the ES3 context when SDL creates its opengles2 renderer. Without
    // OPENGL on the window SDL replaces it using that driver's ES2 defaults.
    if (SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES) != 0 ||
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3) != 0 ||
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0) != 0) {
        std::fprintf(stderr, "host_window: OpenGL ES 3.0 context request failed: %s\n", SDL_GetError());
        delete b;
        return false;
    }
    window_flags |= SDL_WINDOW_OPENGL;
#endif
    // Explicit unattended native-front-end override; owner handoffs omit it.
    if (const char* hidden = std::getenv("GBARECOMP_QA_HIDDEN"); hidden && hidden[0] == '1')
        window_flags = (window_flags & ~SDL_WINDOW_SHOWN) | SDL_WINDOW_HIDDEN;
    b->window = SDL_CreateWindow(title ? title : "gbarecomp",
                                 SDL_WINDOWPOS_CENTERED,
                                 SDL_WINDOWPOS_CENTERED,
                                 win_w, win_h,
                                 window_flags);
    if (!b->window) {
        std::fprintf(stderr, "host_window: SDL_CreateWindow failed: %s\n",
                     SDL_GetError());
        delete b;
        return false;
    }
#if defined(__ANDROID__)
    b->fullscreen = 1;
#endif
    {
        // Physical density for touch targets and gesture thresholds.
        float ddpi = 0.0f;
        const int display = SDL_GetWindowDisplayIndex(b->window);
        if (display < 0 || SDL_GetDisplayDPI(display, &ddpi, nullptr, nullptr) != 0 ||
            ddpi < 40.0f) {
            ddpi = 96.0f;
        }
        b->logical_px_per_mm = ddpi / 25.4f;
        if (const char* env = std::getenv("GBARECOMP_TOUCH_DPI")) {
            const float forced = static_cast<float>(std::atof(env));
            if (forced >= 40.0f) {
                ddpi = forced;
                b->dpi_from_env = true;
            }
        }
        b->px_per_mm = ddpi / 25.4f;
    }
    // FramePacer is the sole emulation clock at the GBA's native 59.7275 Hz.
    // Do not put a blocking monitor-VSync present in series with it by default:
    // on a 165 Hz display that consumed a measured 4 ms median / 11 ms p95 of
    // the frame budget, reducing a warm GBA workload to 47-49 FPS and forcing
    // the audio bridge to stretch continuously. DWM still composites ordinary
    // windowed presentation; users who prefer synchronized fullscreen output
    // can opt in with GBARECOMP_VSYNC=1. GBARECOMP_NO_VSYNC remains the final
    // override for existing launch scripts and A/B diagnostics.
#if defined(_WIN32)
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
    const bool renderer_default_owned =
        SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER,"direct3d11",SDL_HINT_DEFAULT);
#else
    SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "direct3d11",
                            SDL_HINT_DEFAULT);
#endif
#elif defined(GBARECOMP_GPU_HD_EXPERIMENT) && !defined(__ANDROID__)
    const bool renderer_default_owned = !SDL_GetHint(SDL_HINT_RENDER_DRIVER);
#endif
    const char* vsync_env = std::getenv("GBARECOMP_VSYNC");
    const char* no_vsync_env = std::getenv("GBARECOMP_NO_VSYNC");
    const bool vsync_requested =
        vsync_env && *vsync_env && *vsync_env != '0';
    const bool vsync_disabled =
        no_vsync_env && *no_vsync_env && *no_vsync_env != '0';
    const bool want_vsync =
        vsync_requested && !vsync_disabled;
    const Uint32 renderer_flags = SDL_RENDERER_ACCELERATED |
        (want_vsync ? static_cast<Uint32>(SDL_RENDERER_PRESENTVSYNC)
                    : Uint32{0});
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
    int preferred_driver = -1;
#if defined(__ANDROID__)
    for (int i = 0; i < SDL_GetNumRenderDrivers(); ++i) {
        SDL_RendererInfo info{};
        if (SDL_GetRenderDriverInfo(i, &info) == 0 && info.name &&
            std::strcmp(info.name, "opengles2") == 0) preferred_driver = i;
    }
    if (preferred_driver < 0) {
        SDL_SetError("OpenGL ES 3.0 graphics require the SDL GLES renderer");
        SDL_DestroyWindow(b->window); delete b;
        return false;
    }
#else
    if (prefer_gpu_hd_ && renderer_default_owned && !std::getenv("SDL_RENDER_DRIVER")) {
        for (int i=0;i<SDL_GetNumRenderDrivers();++i) {
            SDL_RendererInfo info{};
            if (SDL_GetRenderDriverInfo(i,&info)==0 && info.name && !std::strcmp(info.name,"opengl"))
                preferred_driver=i;
        }
    }
#endif
    // Select this window's backend directly. Keep existing process hints and
    // compatibility with SDL releases before SDL_ResetHint was introduced.
    b->renderer = SDL_CreateRenderer(b->window, preferred_driver, renderer_flags);
#if !defined(__ANDROID__)
    if (!b->renderer && preferred_driver>=0)
        b->renderer=SDL_CreateRenderer(b->window,-1,renderer_flags);
#endif
#else
    b->renderer = SDL_CreateRenderer(b->window, -1, renderer_flags);
#endif
    if (!b->renderer && want_vsync) {
        std::fprintf(stderr,
                     "host_window: synchronized renderer unavailable; "
                     "falling back to unsynchronized presentation: %s\n",
                     SDL_GetError());
        b->renderer = SDL_CreateRenderer(
#if defined(__ANDROID__) && defined(GBARECOMP_GPU_HD_EXPERIMENT)
            b->window, preferred_driver, SDL_RENDERER_ACCELERATED);
#else
            b->window, -1, SDL_RENDERER_ACCELERATED);
#endif
    }
#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (!b->renderer) {
        std::fprintf(stderr, "host_window: accelerated renderer failed: %s\n", SDL_GetError());
        b->renderer = SDL_CreateRenderer(b->window, -1, SDL_RENDERER_SOFTWARE);
    }
#endif
    if (!b->renderer) {
        std::fprintf(stderr, "host_window: SDL_CreateRenderer failed: %s\n",
                     SDL_GetError());
        SDL_DestroyWindow(b->window);
        delete b;
        return false;
    }
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    {
        SDL_RendererInfo required{};
#if defined(__ANDROID__)
        constexpr const char* required_driver = "opengles2";
#else
        constexpr const char* required_driver = "opengl";
#endif
        if (SDL_GetRendererInfo(b->renderer, &required) != 0 || !required.name ||
            std::strcmp(required.name, required_driver) != 0 ||
            !(required.flags & SDL_RENDERER_ACCELERATED)) {
            std::fprintf(stderr, "host_window: Native GPU graphics require a compatible GPU renderer; selected renderer=%s.\n",
                required.name ? required.name : "unavailable");
            SDL_DestroyRenderer(b->renderer); SDL_DestroyWindow(b->window); delete b;
            return false;
        }
    }
#endif
    {
        SDL_RendererInfo info{};
        if (SDL_GetRendererInfo(b->renderer, &info) == 0) {
            std::fprintf(stderr,
                         "host_window: renderer=%s flags=0x%08x vsync=%s%s "
                         "scaler=%s\n",
                         info.name ? info.name : "unknown",
                         static_cast<unsigned>(info.flags),
                         (info.flags & SDL_RENDERER_PRESENTVSYNC) ? "yes" : "no",
                         b->resize_driven_view ? " (adaptive)" : "",
                         b->sharp_filter ? "sharp"
                         : b->linear_filter ? "linear" : "nearest");
            std::fflush(stderr);
        }
        log_display_mode(b->window, "open");
    }
    b->cadence.init();
#if defined(__ANDROID__)
    // Mobile presentation fits the game to the whole drawable; host controls
    // and their input mapping share the explicit presentation rectangle.
    SDL_RenderSetLogicalSize(b->renderer, 0, 0);
    SDL_SetRenderDrawColor(b->renderer, 0, 0, 0, 255);
#else
    if (b->expanded_view || b->resize_driven_view) {
        // The destination viewport is computed explicitly in present() so
        // resizing maximally fills the drawable at the selected widescreen
        // aspect. Exact multiples retain integer scale; filtering follows the
        // linear_filter choice set above (historical default: nearest).
        SDL_SetRenderDrawColor(b->renderer, 0, 0, 0, 255);
    } else {
        // Non-opting games retain the historical fixed 240x160 SDL logical
        // renderer, including its window flags and copy path.
        SDL_RenderSetLogicalSize(b->renderer, base_w, base_h);
    }
#endif

#if defined(GBARECOMP_NATIVE_PRESENTATION)
    // Prefer an advertised native 32-bit texture. This folds screen grading
    // and SDL's otherwise separate RGB24 conversion into one portable pass.
    SDL_RendererInfo upload_info{};
    if (SDL_GetRendererInfo(b->renderer, &upload_info) == 0) {
        for (const Uint32 wanted : {SDL_PIXELFORMAT_ARGB8888, SDL_PIXELFORMAT_ABGR8888}) {
            for (Uint32 i = 0; i < upload_info.num_texture_formats; ++i) {
                if (upload_info.texture_formats[i] == wanted) { b->texture_format = wanted; break; }
            }
            if (b->texture_format != SDL_PIXELFORMAT_RGB24) break;
        }
    }
#endif
    b->presentation = rp_sdl2_create(b->renderer, b->texture_format, base_w, base_h,
        b->linear_filter && !b->integer_scale);
    if (!b->presentation && b->texture_format != SDL_PIXELFORMAT_RGB24) {
        b->texture_format = SDL_PIXELFORMAT_RGB24;
        b->presentation = rp_sdl2_create(b->renderer, b->texture_format, base_w, base_h,
            b->linear_filter && !b->integer_scale);
    }
    if (!b->presentation) {
        std::fprintf(stderr, "host_window: presentation texture: %s\n", SDL_GetError());
        SDL_DestroyRenderer(b->renderer); SDL_DestroyWindow(b->window); delete b;
        return false;
    }
    b->texture = rp_sdl2_texture(b->presentation);
    std::fprintf(stderr, "host_window: upload_format=%s packing=%u hidden=%u focused=%u\n",
        SDL_GetPixelFormatName(b->texture_format), b->texture_format != SDL_PIXELFORMAT_RGB24 ? 1u : 0u,
        (SDL_GetWindowFlags(b->window) & SDL_WINDOW_HIDDEN) ? 1u : 0u,
        (SDL_GetWindowFlags(b->window) & SDL_WINDOW_INPUT_FOCUS) ? 1u : 0u);
#if SDL_VERSION_ATLEAST(2, 0, 12)
    rp_sdl2_set_linear(b->presentation, b->linear_filter && !b->integer_scale);
#endif

#if defined(GBARECOMP_RUNTIME_UI)
    if (!runtime_imgui_init(b)) {
        rp_sdl2_destroy(b->presentation);
        SDL_DestroyRenderer(b->renderer);
        SDL_DestroyWindow(b->window);
        delete b;
        return false;
    }
#endif

    open_first_game_controller(b);
    open_device_gyro(b);

    // The host device receives stereo S16. Both playback modes convert from
    // the block's SOUNDBIAS rate; the initial device rate is only a preference.
    SDL_AudioSpec want{};
    want.freq     = audio_rate >= 8000 && audio_rate <= 96000 ? audio_rate : 65536;
    want.format   = AUDIO_S16SYS;
    want.channels = 2;
    want.samples  = 1024;  // ~15 ms callback quantum at 65 kHz
    const char* direct_audio_env = std::getenv("GBARECOMP_AUDIO_DIRECT");
    b->audio_direct =
        direct_audio_env ? (*direct_audio_env && *direct_audio_env != '0') : direct_audio_;
    want.callback = b->audio_direct ? nullptr : gba_audio_callback;
    want.userdata = b->audio_direct ? nullptr : b;
    SDL_AudioSpec got{};
    const char* audio_device_env = std::getenv("GBARECOMP_AUDIO_DEVICE");
    const char* audio_device_name =
        audio_device_env && *audio_device_env ? audio_device_env : nullptr;
    // Capture taps the mix in push_audio_stereo_block(); no host device.
    b->audio_dev = capturing ? 0 : SDL_OpenAudioDevice(audio_device_name, /*iscapture=*/0,
                                       &want, &got,
                                       SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (b->audio_dev && (got.channels != 2 || got.format != AUDIO_S16SYS || got.freq <= 0)) {
        SDL_CloseAudioDevice(b->audio_dev);
        b->audio_dev = 0;
    }
    if (b->audio_dev != 0) {
        std::fprintf(stderr, "host_window: audio requested=%dHz output=%dHz stereo S16\n",
                     want.freq, got.freq);
        if (b->audio_direct) {
            b->audio_direct_rate = got.freq;
            std::fprintf(stderr,
                         "host_window: audio=direct-queue driver=%s "
                         "device=%s format=%dHz stereo S16 quantum=%u\n",
                         SDL_GetCurrentAudioDriver()
                             ? SDL_GetCurrentAudioDriver() : "(unknown)",
                         audio_device_name ? audio_device_name : "(default)",
                         got.freq, static_cast<unsigned>(got.samples));
            if (const char* probe = std::getenv("GBARECOMP_AUDIO_PROBE");
                probe && *probe && *probe != '0') {
                const int devices = SDL_GetNumAudioDevices(0);
                for (int i = 0; i < devices; ++i) {
                    std::fprintf(stderr,
                                 "host_window: audio_device[%d]=%s\n", i,
                                 SDL_GetAudioDeviceName(i, 0));
                }
            }
            std::fflush(stderr);
            // SDL devices start paused. push_audio_samples starts playback
            // after roughly four video frames have been queued.
        } else {
            b->audio_mtx = SDL_CreateMutex();
            rab_config cfg;
            rab_config_defaults(&cfg);
            cfg.channels    = 2;
            cfg.source_rate = 65536.0;                 // re-tuned on the first rate-tagged block
            cfg.host_rate   = static_cast<double>(got.freq);
            cfg.target_ms   = 60.0;                     // steady cushion (matches NES)
            cfg.preroll_ms  = 250.0;                    // boot pre-roll: hide the cold-start
                                                        // recomp warm-up hitch (drains to target)
            if (rab_init(&b->bridge, &cfg) == 0) b->bridge_ready = true;
            SDL_PauseAudioDevice(b->audio_dev, 0);      // start the callback
        }
    }

    auto upload_order = runtime::UploadPixelOrder::Rgb24;
    if (b->texture_format == SDL_PIXELFORMAT_ARGB8888) upload_order = runtime::UploadPixelOrder::Argb8888;
    else if (b->texture_format == SDL_PIXELFORMAT_ABGR8888) upload_order = runtime::UploadPixelOrder::Abgr8888;
    b->color_lut = std::make_unique<runtime::ColorLut>(resolve_color_settings(screen), upload_order);
    if (!b->color_lut->is_passthrough())
        b->graded_fb.resize(static_cast<std::size_t>(base_w) * base_h * 3);

    impl_ = b;
    open_ = true;
    g_haptic_window = this;
    return true;
}

// Game-thread codegen time (overlay_loader.cpp) — forward-declared to avoid a
// heavy include. ~0 during async play; >0 means the game thread is compiling.
// (We are already inside namespace gbarecomp, so declare it unqualified.)
uint64_t overlay_game_thread_compile_ns();

void HostWindow::push_audio_stereo_block(const int16_t* samples, std::size_t count,
                                  uint32_t rate) {
    if (!open_ || !impl_ || !samples || count == 0 || count > INT_MAX / 4 ||
        !(rate == 32768 || rate == 65536 || rate == 131072 || rate == 262144)) return;
    auto* b = static_cast<Backend*>(impl_);
    if (gbarecomp::capture::requested()) {
        gbarecomp::capture::on_audio(samples, count, rate);
        return;
    }
    if (b->audio_dev == 0) return;

    // Host output only: captures and guest state keep the exact mix. Also applies
    // the volume (launcher setting + VolumeUp/Down hotkeys) before the bridge.
    b->output_buf.resize(count * 2);
    b->dc_blocker.process(samples, count, rate, b->volume, b->output_buf.data());
    samples = b->output_buf.data();

    if (b->audio_direct) {
        const Uint32 queued_before = SDL_GetQueuedAudioSize(b->audio_dev);
        if (b->audio_direct_started && queued_before == 0) {
            ++b->audio_direct_underruns;
            // A reset, loading hitch, or other long producer stall exhausted
            // the queue. Pause and build a fresh cushion instead of repeatedly
            // restarting the device on one tiny block (audible as crackle).
            b->audio_direct_started = false;
            SDL_PauseAudioDevice(b->audio_dev, 1);
        }
        b->audio_direct_min_bytes =
            std::min(b->audio_direct_min_bytes, queued_before);

        b->audio_direct_pcm.clear();
        if (!b->audio_direct_stream.convert(samples, count, rate,
                                             b->audio_direct_rate, b->audio_direct_pcm)) return;
        const Uint32 bytes = static_cast<Uint32>(b->audio_direct_pcm.size() * sizeof(int16_t));
        if (bytes && SDL_QueueAudio(b->audio_dev, b->audio_direct_pcm.data(), bytes) != 0) {
            static bool s_reported_queue_failure = false;
            if (!s_reported_queue_failure) {
                std::fprintf(stderr,
                             "host_window: SDL_QueueAudio failed: %s\n",
                             SDL_GetError());
                std::fflush(stderr);
                s_reported_queue_failure = true;
            }
            return;
        }
        const Uint32 queued_after = SDL_GetQueuedAudioSize(b->audio_dev);
        b->audio_direct_max_bytes =
            std::max(b->audio_direct_max_bytes, queued_after);
        ++b->audio_direct_pushes;
        b->audio_direct_samples += count;
        b->audio_direct_seconds += static_cast<double>(count) / rate;

        const Uint32 kDirectPrerollBytes = b->audio_direct_rate * 4 / 8; // 125 ms, stereo S16
        if (!b->audio_direct_started &&
            queued_after >= kDirectPrerollBytes) {
            b->audio_direct_started = true;
            SDL_PauseAudioDevice(b->audio_dev, 0);
        }

        static int s_direct_probe = -1;
        if (s_direct_probe < 0) {
            const char* e = std::getenv("GBARECOMP_AUDIO_PROBE");
            s_direct_probe = (e && *e && *e != '0') ? 1 : 0;
        }
        if (s_direct_probe) {
            for (std::size_t i = 0; i < count * 2; ++i) {
                const int sample = samples[i];
                if (sample != 0) ++b->audio_direct_probe_nonzero;
                b->audio_direct_probe_peak =
                    std::max(b->audio_direct_probe_peak, std::abs(sample));
                b->audio_direct_probe_square_sum +=
                    static_cast<long double>(sample) * sample;
            }
            b->audio_direct_probe_samples += count * 2;
        }
        if (s_direct_probe && (b->audio_direct_pushes % 120ULL) == 0ULL) {
            const double bytes_per_ms =
                static_cast<double>(b->audio_direct_rate) *
                (2 * sizeof(int16_t)) / 1000.0;
            const double audio_secs = b->audio_direct_seconds;
            const double rms = b->audio_direct_probe_samples
                ? std::sqrt(static_cast<double>(
                      b->audio_direct_probe_square_sum /
                      b->audio_direct_probe_samples))
                : 0.0;
            std::fprintf(
                stderr,
                "[gba-audio-probe] direct pushes=%llu audio=%.1fs "
                "queue=%.1fms min=%.1fms max=%.1fms underrun=%llu "
                "block_nonzero=%zu/%zu rms=%.1f peak=%d\n",
                static_cast<unsigned long long>(b->audio_direct_pushes),
                audio_secs, queued_after / bytes_per_ms,
                b->audio_direct_min_bytes / bytes_per_ms,
                b->audio_direct_max_bytes / bytes_per_ms,
                static_cast<unsigned long long>(b->audio_direct_underruns),
                static_cast<std::size_t>(b->audio_direct_probe_nonzero),
                static_cast<std::size_t>(b->audio_direct_probe_samples),
                rms, b->audio_direct_probe_peak);
            std::fflush(stderr);
            b->audio_direct_probe_samples = 0;
            b->audio_direct_probe_nonzero = 0;
            b->audio_direct_probe_square_sum = 0.0;
            b->audio_direct_probe_peak = 0;
            b->audio_direct_min_bytes = queued_after;
            b->audio_direct_max_bytes = queued_after;
        }
        return;
    }
    if (!b->bridge_ready) return;

    // Re-tune the bridge to the block's true source rate. The mixer rate
    // follows SOUNDBIAS (GbaAudio::sample_rate()), so a stream assumed to be
    // 65.536 kHz while the guest mixes at 32.768 kHz drains the ring twice as
    // fast as it fills and the stall concealment loops recent audio — heard as
    // a sustained crackle. Rebuild the filter bank only when the source:host
    // ratio class changes (downsampling needs a different cutoff); a pure
    // upsampling change only moves cur_step, so it reuses the coefficients.
    if (rate != 0 && rate != static_cast<uint32_t>(b->bridge.cfg.source_rate)) {
        const bool was_down = b->bridge.cfg.source_rate > b->bridge.cfg.host_rate;
        const bool now_down = static_cast<double>(rate) > b->bridge.cfg.host_rate;
        SDL_LockMutex(b->audio_mtx);
        if (was_down || now_down) {
            rab_config cfg = b->bridge.cfg;
            cfg.source_rate = static_cast<double>(rate);
            rab_free(&b->bridge);
            if (rab_init(&b->bridge, &cfg) != 0) {
                b->bridge_ready = false;
                SDL_UnlockMutex(b->audio_mtx);
                return;
            }
        } else {
            b->bridge.cfg.source_rate = static_cast<double>(rate);
        }
        SDL_UnlockMutex(b->audio_mtx);
    }

    // Producer: append interleaved stereo frames into the bridge ring. The SDL callback
    // (gba_audio_callback) drains it at the device rate with band-limited
    // resampling + a P-only fill servo — no queue underrun, no hard flush.
    SDL_LockMutex(b->audio_mtx);
    rab_push(&b->bridge, samples, static_cast<int>(count));
    SDL_UnlockMutex(b->audio_mtx);

    // ── NES-mode crackle probe (measure step) ──────────────────────────
    // GBARECOMP_AUDIO_PROBE=1 reports the BRIDGE's underrun/overflow counters
    // (the post-fix equivalent of SDL queue underruns) so a before/after is
    // directly comparable. Expect ~0 underruns once primed.
    static int s_probe = -1;
    if (s_probe < 0) { const char* e = std::getenv("GBARECOMP_AUDIO_PROBE"); s_probe = (e && *e && *e != '0') ? 1 : 0; }
    if (s_probe) {
        static unsigned long long s_pushes = 0, s_samples = 0;
        static double s_seconds = 0;
        s_pushes++; s_samples += count;
        s_seconds += static_cast<double>(count) / rate;
        if ((s_pushes % 120ULL) == 0ULL) {
            rab_stats st; rab_get_stats(&b->bridge, &st);
            double secs = s_seconds;
            double stretch_ms = st.stretch_frames * 1000.0
                              / static_cast<double>(b->bridge.cfg.host_rate);
            // Game-thread codegen time: cumulative + this-window delta. The delta
            // is the smoking gun — async play holds it at 0; sync play grows it.
            static unsigned long long s_prev_cc_ns = 0;
            unsigned long long cc_ns = overlay_game_thread_compile_ns();
            double gt_ms      = cc_ns / 1e6;
            double gt_dms     = (cc_ns - s_prev_cc_ns) / 1e6;
            s_prev_cc_ns = cc_ns;
            std::fprintf(stderr,
                "[gba-audio-probe] pushes=%llu audio=%.1fs bridge_underrun=%llu(%.2f/s) "
                "stretch=%.0fms(ev=%llu) overflow_drops=%llu fill_ms=%.1f corr=%+.3f%% "
                "gt_compile=%.1fms(+%.1fms)\n",
                s_pushes, secs, (unsigned long long)st.underrun_events,
                secs > 0 ? st.underrun_events / secs : 0.0,
                stretch_ms, (unsigned long long)st.stretch_events,
                (unsigned long long)st.overflow_drops, rab_fill_ms(&b->bridge),
                st.last_correction * 100.0, gt_ms, gt_dms);
            std::fflush(stderr);
        }
    }
}

void HostWindow::push_audio_samples(const int16_t* samples, std::size_t count) {
    // Legacy callers that do not tag a rate: assume the engine default.
    push_audio_block(samples, count, 65536u);
}

void HostWindow::push_audio_block(const int16_t* samples, std::size_t count, uint32_t rate) {
    if (!impl_ || !samples || count == 0 || count > INT_MAX / 4) return;
    auto* b = static_cast<Backend*>(impl_);
    b->mono_stereo_pcm.resize(count * 2);
    for (std::size_t i = 0; i < count; ++i)
        b->mono_stereo_pcm[i*2] = b->mono_stereo_pcm[i*2+1] = samples[i];
    push_audio_stereo_block(b->mono_stereo_pcm.data(), count, rate);
}

void HostWindow::reset_audio() {
    if (!impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->dc_blocker.reset();
    if (b->audio_direct) {
        if (b->audio_dev) { SDL_PauseAudioDevice(b->audio_dev, 1); SDL_ClearQueuedAudio(b->audio_dev); }
        b->audio_direct_stream.reset();
        b->audio_direct_started = false;
    } else if (b->bridge_ready) {
        SDL_LockMutex(b->audio_mtx);
        const rab_config cfg = b->bridge.cfg;
        rab_free(&b->bridge);
        b->bridge_ready = rab_init(&b->bridge, &cfg) == 0;
        SDL_UnlockMutex(b->audio_mtx);
    }
}

void HostWindow::set_title(const char* title) {
    if (!open_ || !impl_ || !title) return;
    auto* b=static_cast<Backend*>(impl_);
    b->title=title;
    SDL_SetWindowTitle(b->window,title);
}

static void commit_pending_gap(Backend* b) {
    const uint64_t gap_us = b->health_pending_gap_us;
    if (!gap_us) return;
    b->health_pending_gap_us = 0;
    if (gap_us > 25000ull) ++b->health_late;
    if (gap_us > 100000ull) {
        ++b->health_hitches;
        // Where it happened, so it can be matched with what the player was
        // doing; rare by definition, capped regardless.
        if (b->health_hitch_lines < 20) {
            ++b->health_hitch_lines;
            std::fprintf(stderr,
                         "host_window: hitch %.1f ms at frame %llu, "
                         "%.1f s into the session\n",
                         gap_us / 1000.0,
                         static_cast<unsigned long long>(b->health_pending_frame),
                         static_cast<double>(b->health_pending_at - b->health_first_present) /
                             SDL_GetPerformanceFrequency());
        }
    }
    b->health_max_gap_us = std::max(b->health_max_gap_us, gap_us);
}

static void note_present_for_health(Backend* b) {
    const Uint64 now = SDL_GetPerformanceCounter();
    // Another present came, so the previous gap did not lead out of the
    // foreground: count it.
    commit_pending_gap(b);
    uint64_t gap_us = UINT64_MAX;
    if (b->health_prev_present) {
        gap_us = (now - b->health_prev_present) * 1000000ull /
                 SDL_GetPerformanceFrequency();
        // Longer gaps are pauses (menus, state loads), not stutter.
        if (gap_us < 2000000ull) {
            b->health_pending_gap_us = gap_us;
            b->health_pending_frame = b->health_frames;
            b->health_pending_at = now;
        }
    }
    if (!b->health_first_present) b->health_first_present = now;
    if (b->bridge_ready) {
        rab_stats st;
        // The SDL audio callback writes these counters under this mutex.
        SDL_LockMutex(b->audio_mtx);
        rab_get_stats(&b->bridge, &st);
        SDL_UnlockMutex(b->audio_mtx);
        if (gap_us <= 100000ull) {
            // A bridge restart (resume or source-rate change) resets counters.
            // Never subtract a previous epoch's larger unsigned value.
            if (st.underrun_events >= b->health_seen_underrun)
                b->health_play_underrun += st.underrun_events - b->health_seen_underrun;
            if (st.overflow_drops >= b->health_seen_overflow)
                b->health_play_overflow += st.overflow_drops - b->health_seen_overflow;
        }
        b->health_seen_underrun = st.underrun_events;
        b->health_seen_overflow = st.overflow_drops;
    }
    b->health_prev_present = now;
    ++b->health_frames;
}

static void log_session_health(Backend* b, const char* when) {
    // The gap before the last present led out of the foreground (or to the
    // end): the system's transition, not the game's.
    if (b->health_pending_gap_us > 100000ull) {
        std::fprintf(stderr,
                     "host_window: %.1f ms before the last frame (%s), "
                     "not counted\n",
                     b->health_pending_gap_us / 1000.0, when);
    }
    b->health_pending_gap_us = 0;
    // Milliseconds of output played from an empty bridge, and of guest audio
    // dropped because the bridge was full, during steady play.
    double dry_ms = 0.0, dropped_ms = 0.0;
    if (b->bridge_ready) {
        dry_ms = b->health_play_underrun * 1000.0 / b->bridge.cfg.host_rate;
        dropped_ms = b->health_play_overflow * 1000.0 / b->bridge.cfg.source_rate;
    }
    std::fprintf(stderr,
                 "host_window: session_health (%s) frames=%llu late_frames=%llu "
                 "hitches=%llu max_gap_ms=%.1f audio_dry_ms=%.1f "
                 "audio_dropped_ms=%.1f\n",
                 when, static_cast<unsigned long long>(b->health_frames),
                 static_cast<unsigned long long>(b->health_late),
                 static_cast<unsigned long long>(b->health_hitches),
                 b->health_max_gap_us / 1000.0, dry_ms, dropped_ms);
    std::fflush(stderr);
}

void HostWindow::close() {
    if (!impl_) { open_ = false; return; }
    auto* b = static_cast<Backend*>(impl_);
    b->cadence.dump();  // MC-WS-002: flush the cadence ring (verbose only)
    if (b->audio_dev) SDL_CloseAudioDevice(b->audio_dev);  // stops the callback first
    log_session_health(b, "exit");
    if (b->bridge_ready) rab_free(&b->bridge);
    if (b->audio_mtx) SDL_DestroyMutex(b->audio_mtx);
    close_game_controller(b);
    if (b->device_gyro) SDL_SensorClose(b->device_gyro);
#if defined(__ANDROID__)
    rp_gameplay(&b->platform, false);
    // The process outlives a game session (a launcher Activity can keep it),
    // but SDL's Android sensor driver binds every event queue to the ALooper
    // of the thread that initialised the subsystem: this session's game
    // thread, which ends with it. Quit the subsystem so the next session's
    // open() initialises it again on its own thread. Otherwise the next
    // session's SDL_SensorOpen/SDL_SensorClose went through the dead thread's
    // looper and crashed in Looper::addFd / Looper::removeFd.
    SDL_QuitSubSystem(SDL_INIT_SENSOR);
#endif
    if (b->haptic) SDL_HapticClose(b->haptic);
    if (g_haptic_window == this) g_haptic_window = nullptr;
#if defined(GBARECOMP_RUNTIME_UI)
    runtime_imgui_shutdown(b);
#endif
    rp_sdl2_reset_sharp(b->presentation);
    b->hd_gpu.reset();
    if (b->texture)   rp_sdl2_destroy(b->presentation);
    if (b->renderer)  SDL_DestroyRenderer(b->renderer);
    if (b->window)    SDL_DestroyWindow(b->window);
    delete b;
    impl_ = nullptr;
    open_ = false;
#if defined(__ANDROID__)
    // The process outlives the session and SDL's event queue with it. When
    // the Activity is destroyed in the background, SDL queues SDL_QUIT then
    // SDL_APP_TERMINATING; wait_for_foreground() returns on the first, and the
    // second used to terminate the next session before its first frame.
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
#endif
}

bool HostWindow::set_surface_size(int base_w, int base_h) {
    if (!open_ || !impl_ || base_w < 1 || base_h < 1) return false;
    auto* b = static_cast<Backend*>(impl_);
    if (base_w == b->base_w && base_h == b->base_h) return true;

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY,
                b->linear_filter ? "linear" : "nearest");
    if (!rp_sdl2_resize(b->presentation, base_w, base_h)) {
        std::fprintf(stderr, "host_window: dynamic presentation texture: %s\n", SDL_GetError());
        return false;
    }
    rp_sdl2_reset_sharp(b->presentation);
    b->texture = rp_sdl2_texture(b->presentation);
    b->base_w = base_w;
    b->base_h = base_h;
    b->expanded_view = base_w != 240 || base_h != 160;
#if !defined(__ANDROID__)
    // A live Display choice can cross between SDL's native logical viewport
    // and the explicit wide destination. Reset both coordinate systems, or
    // Native -> 16:9 draws drawable coordinates through the old 240x160 scale.
    const bool explicit_view = b->expanded_view || b->resize_driven_view || b->integer_scale;
    SDL_RenderSetLogicalSize(b->renderer, explicit_view ? 0 : base_w, explicit_view ? 0 : base_h);
    if (explicit_view) SDL_RenderSetViewport(b->renderer, nullptr);
    SDL_SetWindowResizable(b->window,
        explicit_view || b->freely_resizable_window ? SDL_TRUE : SDL_FALSE);
#endif
    if (b->color_lut && !b->color_lut->is_passthrough())
        b->graded_fb.resize(static_cast<std::size_t>(base_w) * base_h * 3u);
    return true;
}

bool HostWindow::drawable_size(int* width, int* height) const {
    if (!open_ || !impl_ || !width || !height) return false;
    const auto* b = static_cast<const Backend*>(impl_);
    // Capture/debug override: GBARECOMP_FORCE_DRAWABLE="WxH" makes the
    // resize-driven view resolve as if the client window were WxH, so the
    // adaptive wide path can be exercised faithfully under the SDL dummy
    // video driver (headless, session-independent) for the MC-WS-002
    // frame-capture investigation. No effect unless set.
    static int s_fd_w = -1, s_fd_h = -1;
    if (s_fd_w == -1) {
        s_fd_w = 0;
        if (const char* e = std::getenv("GBARECOMP_FORCE_DRAWABLE")) {
            int w = 0, h = 0;
            if (std::sscanf(e, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
                s_fd_w = w; s_fd_h = h;
            }
        }
    }
    if (s_fd_w > 0) { *width = s_fd_w; *height = s_fd_h; return true; }
    // The feature follows window aspect, not texture/renderer target size.
    // Some SDL backends keep RendererOutputSize pinned to the streaming
    // target while the client window is resized, so use the authoritative
    // live client extent first. HiDPI scaling is uniform and does not alter
    // the aspect ratio used by the policy.
    SDL_GetWindowSize(b->window, width, height);
    if (*width > 0 && *height > 0) return true;
    return SDL_GetRendererOutputSize(b->renderer, width, height) == 0 &&
           *width > 0 && *height > 0;
}

bool HostWindow::hd_jobs_available() {
#if defined(GBARECOMP_ENABLE_PIXEL_FILTERS) && !defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (pixel_filter() != PixelFilterKind::Off) return false; // The optional filter needs the CPU picture.
#endif
#if defined(GBARECOMP_GPU_HD_EXPERIMENT)
    if (!open_ || !impl_) return false;
    auto* b = static_cast<Backend*>(impl_);
    if (!b->hd_gpu_checked) {
        b->hd_gpu_checked = true;
        b->hd_gpu = std::make_unique<HdGpuRenderer>();
        if (!b->hd_gpu->initialize(b->renderer,b->texture)) b->hd_gpu.reset();
    }
    return b->hd_gpu && b->hd_gpu->available();
#else
    return false;
#endif
}
bool HostWindow::present_hd(const gba::GbaHighResolutionFrame::DrawFrame& frame) {
    if (!hd_jobs_available()) return false;
    auto* b = static_cast<Backend*>(impl_);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    b->native_frame.reset();
#endif
    SDL_Texture* texture = b->hd_gpu->render(frame,b->color_lut.get());
    if (!texture) return false;
#if SDL_VERSION_ATLEAST(2,0,12)
    SDL_SetTextureScaleMode(texture,b->linear_filter && !b->integer_scale ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
#endif
    b->resident_frame = texture;
    present(nullptr,frame.width*frame.scale,frame.height*frame.scale);
    return true;
}
bool HostWindow::readback_hd(std::vector<uint8_t>& rgb,unsigned& width,unsigned& height) {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<Backend*>(impl_);
    return b->hd_gpu && b->hd_gpu->readback(rgb,width,height);
}
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
bool HostWindow::readback_native(const std::shared_ptr<const gba::GbaNativeDrawFrame>& frame,
                                std::vector<uint8_t>& rgb) {
    if(!frame || !hd_jobs_available())return false;
    auto* b=static_cast<Backend*>(impl_);
    // Observers see exact unfiltered native sample positions, even when the
    // visible surface uses an elective internal-resolution filter.
    b->native_frame.reset();
    if(!b->hd_gpu->render_native(*frame,nullptr,1))return false;
    return b->hd_gpu->readback_native(rgb);
}
unsigned HostWindow::display_refresh() const {
    const auto* b = static_cast<const Backend*>(impl_);
    const int index = b && b->window ? SDL_GetWindowDisplayIndex(b->window) : -1;
    SDL_DisplayMode mode{};
    if (index >= 0 && SDL_GetCurrentDisplayMode(index, &mode) == 0 &&
        mode.refresh_rate > 0 && mode.refresh_rate <= 1000) return unsigned(mode.refresh_rate);
    return 60;
}
bool HostWindow::present_native(const std::shared_ptr<const gba::GbaNativeDrawFrame>& frame,
                                unsigned camera_mask, const gba::GbaNativeDrawFrame* previous,
                                unsigned previous_weight, unsigned motion_scale) {
    if(!frame || !hd_jobs_available())return false;
    auto* b=static_cast<Backend*>(impl_);
    // Keep a stable subpixel grid across all samples of a scrolling scene.
    const unsigned scale = std::max(motion_scale, frame->scale());
    if(previous || b->native_frame!=frame || b->native_scale!=scale) {
        if(!b->hd_gpu->render_native(*frame,nullptr,scale,0,4,0,camera_mask,previous,nullptr,previous_weight))return false;
        b->native_frame=previous ? nullptr : frame;
        b->native_scale=scale;
    }
#if defined(GBARECOMP_ENABLE_PIXEL_FILTERS)
    if(pixel_filter() != PixelFilterKind::Off) {
        std::vector<uint8_t> pixels;
        if(!b->hd_gpu->readback_native(pixels))return false;
        // Pixel smoothing is a host post-filter over GPU-rendered hardware primitives.
        // The normal presentation service retains color grading/filter order.
        present(pixels.data(),frame->width()*scale,frame->height()*scale);
        return true;
    }
#endif
    auto* texture=b->hd_gpu->native_display(b->color_lut.get());
    if(!texture)return false;
#if SDL_VERSION_ATLEAST(2,0,12)
    SDL_SetTextureScaleMode(texture,b->linear_filter && !b->integer_scale ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
#endif
    b->resident_frame=texture;
    present(nullptr,frame->width()*scale,frame->height()*scale);
    return true;
}
#endif

void HostWindow::present(const uint8_t* rgb888) { present(rgb888, 0, 0); }

void HostWindow::present(const uint8_t* rgb888, unsigned sampled_w, unsigned sampled_h) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    SDL_Texture* frame_texture = b->resident_frame;
    b->resident_frame = nullptr;
    if (!rgb888 && !frame_texture) return;
    if (!sampled_w) sampled_w = unsigned(b->base_w);
    if (!sampled_h) sampled_h = unsigned(b->base_h);
#if defined(GBARECOMP_ENABLE_PIXEL_FILTERS)
    const PixelFilterKind filter = pixel_filter();
    if (rgb888 && filter != PixelFilterKind::Off) {
        if (const auto* filtered=b->pixel_filter.apply(rgb888,sampled_w,sampled_h,filter)) {
            rgb888=filtered;
            sampled_w*=pixel_filter_scale(filter); sampled_h*=pixel_filter_scale(filter);
        }
    }
#endif
    if (!frame_texture) {
        int texture_w = 0, texture_h = 0;
        if (!rp_sdl2_prepare_source(b->presentation, sampled_w, sampled_h, 1,
                                    &texture_w, &texture_h))
            throw std::runtime_error("cannot allocate presentation texture");
        b->texture = rp_sdl2_texture(b->presentation);
        // Large elective scales can exceed an older GPU's texture limit. Keep the
        // complete CPU raster and reduce only the upload, preserving logical view
        // and guest state. Remember the successful size instead of retrying a
        // failed allocation every frame.
        if (unsigned(texture_w) != sampled_w || unsigned(texture_h) != sampled_h) {
            b->presentation_upload.resize(size_t(texture_w) * texture_h * 3);
            for (int y = 0; y < texture_h; ++y) {
                const size_t row = size_t(uint64_t(y) * sampled_h / texture_h) * sampled_w;
                for (int x = 0; x < texture_w; ++x)
                    std::memcpy(b->presentation_upload.data() + (size_t(y) * texture_w + x) * 3,
                        rgb888 + (row + uint64_t(x) * sampled_w / texture_w) * 3, 3);
            }
            rgb888 = b->presentation_upload.data();
        }
        note_present_for_health(b);
        // Present-time color grading (opt-in). Raw is passthrough: the raw
        // PPU frame is uploaded untouched, so verify/frame-hash are unaffected.
        if (b->texture_format != SDL_PIXELFORMAT_RGB24) {
            b->packed_upload.resize(size_t(texture_w) * texture_h);
            static const runtime::ColorLut raw_lut(runtime::ColorSettings{});
            const auto& lut = b->color_lut ? *b->color_lut : raw_lut;
            lut.map_packed8888(rgb888, b->packed_upload.data(), texture_w, texture_h,
                b->texture_format == SDL_PIXELFORMAT_ABGR8888);
            rp_sdl2_upload(b->presentation, b->packed_upload.data(), texture_w * 4);
        } else {
            if (b->color_lut && !b->color_lut->is_passthrough()) {
                b->graded_fb.resize(size_t(texture_w) * texture_h * 3);
                b->color_lut->map_rgb888(rgb888, b->graded_fb.data(), texture_w, texture_h);
                rgb888 = b->graded_fb.data();
            }
            rp_sdl2_upload(b->presentation, rgb888, texture_w * 3);
        }
        frame_texture = b->texture;
    } else note_present_for_health(b);
#if defined(__ANDROID__)
    // Pure black around the game: on OLED panels (common on Android phones
    // and handhelds such as the RG556) those pixels are then off, not a dim
    // navy lit for hours in the same place.
    SDL_SetRenderDrawColor(b->renderer, 0, 0, 0, 255);
#else
    SDL_SetRenderDrawColor(b->renderer, b->black_bars ? 0 : 7,
                           b->black_bars ? 0 : 11, b->black_bars ? 0 : 20, 255);
#endif
    SDL_RenderClear(b->renderer);
#if defined(__ANDROID__)
    if (!b->insets_from_env && g_android_insets_known.load()) {
        b->safe_insets = {g_android_insets[0].load(), g_android_insets[1].load(),
                          g_android_insets[2].load(), g_android_insets[3].load()};
    }
    if (!b->dpi_from_env) {
        const float xdpi = g_android_dpi[0].load(), ydpi = g_android_dpi[1].load();
        const float physical = (xdpi + ydpi) * 0.5f / 25.4f;
        // Accept a sane panel density that agrees with the logical one to
        // within 2x (a broken report must not shrink or balloon the UI).
        if (xdpi > 0.0f && ydpi > 0.0f && physical >= 4.0f && physical <= 60.0f &&
            physical >= b->logical_px_per_mm * 0.5f && physical <= b->logical_px_per_mm * 2.0f &&
            std::fabs(physical - b->px_per_mm) > 0.05f) {
            b->px_per_mm = physical;
            std::fprintf(stderr,
                         "host_window: physical density xdpi=%.1f ydpi=%.1f px_per_mm=%.2f "
                         "(logical %.2f)\n", static_cast<double>(xdpi),
                         static_cast<double>(ydpi), static_cast<double>(physical),
                         static_cast<double>(b->logical_px_per_mm));
            std::fflush(stderr);
            b->last_drawable_w = -1;  // re-log presentation + pad geometry
        }
    }
#endif
    int drawable_w = 0;
    int drawable_h = 0;
    PresentationLayout layout =
        current_presentation_layout(b, &drawable_w, &drawable_h);
    const auto& crop=b->camera;
    const bool cropped=crop.w>0 && crop.h>0 && crop.x>=0 && crop.y>=0 &&
        crop.x+crop.w<=b->base_w && crop.y+crop.h<=b->base_h;
    if (cropped) layout=compute_adaptive_presentation_layout(drawable_w,drawable_h,crop.w,crop.h);
    const bool presentation_changed =
        drawable_w != b->last_drawable_w || drawable_h != b->last_drawable_h ||
        layout.x != b->last_layout.x || layout.y != b->last_layout.y ||
        layout.width != b->last_layout.width || layout.height != b->last_layout.height;
    if (presentation_changed) {
        int out_w = 0, out_h = 0, win_w = 0, win_h = 0;
        SDL_GetRendererOutputSize(b->renderer, &out_w, &out_h);
        SDL_GetWindowSize(b->window, &win_w, &win_h);
        SDL_Rect vp{};
        SDL_RenderGetViewport(b->renderer, &vp);
        std::fprintf(stderr,
                     "host_window: presentation drawable=%dx%d output=%dx%d window=%dx%d "
                     "viewport=%d,%d %dx%d logical=%dx%d layout=%d,%d %dx%d\n",
                     drawable_w, drawable_h, out_w, out_h, win_w, win_h, vp.x, vp.y,
                     vp.w, vp.h, b->base_w, b->base_h, layout.x, layout.y,
                     layout.width, layout.height);
        std::fflush(stderr);
    }
    b->last_drawable_w = drawable_w;
    b->last_drawable_h = drawable_h;
    b->last_layout = layout;
    if (presentation_changed && b->touch_controls) {
        // Drawable-pixel pad geometry, so device validation can press pad
        // buttons without hard-coding a layout (tools/validate-*.ps1).
        const PadLayout p = compute_pad_layout(b);
        std::fprintf(stderr,
                     "host_window: pad insets=%d,%d,%d,%d dpad=%.0f,%.0f r=%.0f "
                     "a=%.0f,%.0f b=%.0f,%.0f r=%.0f select=%.0f,%.0f start=%.0f,%.0f\n",
                     b->safe_insets.left, b->safe_insets.top, b->safe_insets.right,
                     b->safe_insets.bottom, p.dpad.x, p.dpad.y, p.dpad.r, p.a.x, p.a.y,
                     p.b.x, p.b.y, p.a.r, p.select.x + p.select.w * 0.5f,
                     p.select.y + p.select.h * 0.5f, p.start.x + p.start.w * 0.5f,
                     p.start.y + p.start.h * 0.5f);
        std::fflush(stderr);
    }
    if (touch_input_enabled(b)) publish_touch_presentation(b);
#if defined(__ANDROID__)
    const SDL_Rect destination{layout.x, layout.y, layout.width, layout.height};
    SDL_RenderCopy(b->renderer, frame_texture, nullptr, &destination);
#else
    if (!b->expanded_view && !b->resize_driven_view && !b->integer_scale) {
        SDL_RenderCopy(b->renderer, frame_texture, nullptr, nullptr);
    } else {
        if (layout.width > 0 && layout.height > 0) {
            const SDL_Rect destination = {
                layout.x, layout.y, layout.width, layout.height};
            const int sharp_factor = b->sharp_filter && sampled_w == unsigned(b->base_w) && sampled_h == unsigned(b->base_h)
                ? compute_sharp_prescale_factor(layout, b->base_w, b->base_h) : 0;
            if (cropped) {
                int tw=0,th=0;
                SDL_QueryTexture(frame_texture,nullptr,nullptr,&tw,&th);
                SDL_Rect src{crop.x*tw/b->base_w,crop.y*th/b->base_h,
                             crop.w*tw/b->base_w,crop.h*th/b->base_h};
                // A camera view rarely fits the window a whole number of times.
                // Nearest copying then doubles some rows only, and a sprite
                // moving over still ground changes shape at every step.
                if (b->linear_filter && !b->integer_scale)
                    rp_sdl2_copy(b->presentation,frame_texture,&src,&destination,crop.w,crop.h,0);
                else
                    rp_sdl2_copy_even(b->presentation,frame_texture,&src,&destination);
            } else rp_sdl2_copy(b->presentation, frame_texture, nullptr, &destination,
                                b->base_w, b->base_h, sharp_factor);
        }
    }
#endif
    // Present-time CRT-style bands never alter the guest framebuffer or HD
    // readback. At less than 2x there is no room for a dark half-scanline.
    if (b->scanlines && b->scanline_strength > 0 && layout.height >= b->base_h * 2) {
        int logical_w = 0, logical_h = 0;
        SDL_RenderGetLogicalSize(b->renderer, &logical_w, &logical_h);
        SDL_RenderSetLogicalSize(b->renderer, 0, 0);
        SDL_RenderSetViewport(b->renderer, nullptr);
        SDL_SetRenderDrawBlendMode(b->renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(b->renderer, 0, 0, 0,
            static_cast<Uint8>(b->scanline_strength * 255 / 100));
        for (int y = 0; y < b->base_h; ++y) {
            const int top = layout.y + (2 * y + 1) * layout.height / (2 * b->base_h);
            const int bottom = layout.y + (y + 1) * layout.height / b->base_h;
            const SDL_Rect band{layout.x, top, layout.width, bottom - top};
            SDL_RenderFillRect(b->renderer, &band);
        }
        SDL_SetRenderDrawBlendMode(b->renderer, SDL_BLENDMODE_NONE);
        SDL_RenderSetLogicalSize(b->renderer, logical_w, logical_h);
    }
    if (!gbarecomp::capture::requested()) render_host_layers(b);
    // Unattended capture: read back exactly what a window of this size shows.
#ifdef GBARECOMP_DESKTOP_REVIEW
    if (auto* shot = review_image) {
        int w = 0, h = 0;
        if (SDL_GetRendererOutputSize(b->renderer, &w, &h) == 0 &&
            w > 0 && h > 0 && w <= 8192 && h <= 8192) {
            shot->rgba.resize(size_t(w) * h * 4);
            if (SDL_RenderReadPixels(b->renderer, nullptr, SDL_PIXELFORMAT_RGBA32,
                                     shot->rgba.data(), w * 4) == 0) {
                shot->width = w;
                shot->height = h;
            }
        }
    }
#endif
    const bool cap_frame = gbarecomp::capture::requested();
    if (cap_frame) {
        std::vector<uint8_t> rgb;
        int ow = 0, oh = 0;
        if (gbarecomp::capture::want_readback() &&
            SDL_GetRendererOutputSize(b->renderer, &ow, &oh) == 0 && ow > 0 && oh > 0) {
            rgb.resize(std::size_t(ow) * std::size_t(oh) * 3u);
            if (SDL_RenderReadPixels(b->renderer, nullptr, SDL_PIXELFORMAT_RGB24, rgb.data(),
                                     ow * 3) != 0)
                rgb.clear();
        }
        gbarecomp::capture::on_frame(rgb.empty() ? nullptr : rgb.data(), ow, oh);
    }
    // MC-WS-002: time the present itself (vsync blocks here — or doesn't)
    // and stamp the DWM refresh counter into the cadence ring.
    if (b->cadence.active()) {
        const uint64_t cad_qpc0 = SDL_GetPerformanceCounter();
        SDL_RenderPresent(b->renderer);
        b->cadence.record(cad_qpc0, SDL_GetPerformanceCounter(), b->fullscreen);
    } else {
        SDL_RenderPresent(b->renderer);
    }

    // FPS readout (DisplayPerf hotkey): presents/sec, refreshed twice a
    // second in the title bar; the base title is restored when toggled off.
    if (b->fps_readout) {
        ++b->fps_presents;
        const Uint32 now = SDL_GetTicks();
        if (b->fps_window_start == 0) b->fps_window_start = now;
        const Uint32 span = now - b->fps_window_start;
        if (span >= 500) {
            b->fps_value = b->fps_presents * 1000.0 / span;
            char buf[192];
            std::snprintf(buf, sizeof(buf), "%s — %.1f fps", b->title.c_str(), b->fps_value);
            SDL_SetWindowTitle(b->window, buf);
            b->fps_window_start = now;
            b->fps_presents = 0;
        }
    }
}

void HostWindow::load_input_config(const char* dir,
                                   bool assist_tools_default,
                                   int fast_forward_multiplier_default,
                                   const char* config_filename,
                                   const char* keybinds_filename) {
    if (!open_ || !impl_ || !dir) return;
    auto* b = static_cast<Backend*>(impl_);
    b->assist_tools = assist_tools_default;
    b->assist_fast_forward_multiplier = std::clamp(
        fast_forward_multiplier_default, 2, 10);
    const std::string config_path=(std::filesystem::path(dir)/(config_filename&&config_filename[0]?config_filename:"config.ini")).string();
    b->launcher_config_path = config_path;
    const std::string keybinds_path=(std::filesystem::path(dir)/(keybinds_filename&&keybinds_filename[0]?keybinds_filename:"keybinds.ini")).string();
#if defined(GBARECOMP_GBA_PAD_BINDS)
    b->input_config_dir=dir;load_controller_bindings(b);
#endif

    // keybinds.ini [player1] (recomp-ui generic format, scancode names).
    ini_scan_section(keybinds_path.c_str(), "player1",
                     [b](const char* key, const char* val) {
        for (const auto& bk : kBindKeys) {
            if (SDL_strcasecmp(key, bk.name) != 0) continue;
            SDL_Scancode sc = scancode_from_name(val);
            b->bind_sc[bk.bit] = sc;   // "None"/unknown => unbound (UNKNOWN)
            return;
        }
    });

    // config.ini [KeyMap] (keycode names with Ctrl+/Alt+/Shift+ prefixes).
    ini_scan_section(config_path.c_str(), "KeyMap",
                     [b](const char* key, const char* val) {
        for (int h = 0; h < HK_COUNT; ++h) {
            if (SDL_strcasecmp(key, kHotkeyNames[h]) != 0) continue;
            b->hotkeys[h] = parse_hotkey(val);
            return;
        }
    });

    // Launcher-owned global Assist bindings. Numeric keyboard values are SDL
    // scancodes; controller values use recomp-ui's portable button/axis
    // encoding. Keeping these in [Launcher] lets the pre-boot menu and the
    // runtime share one configuration file.
    ini_scan_section(config_path.c_str(), "Launcher",
                     [b](const char* key, const char* val) {
        if (SDL_strcasecmp(key, "assist_tools") == 0)
            b->assist_tools = std::atoi(val) != 0;
        else if (SDL_strcasecmp(key, "assist_fast_forward_multiplier") == 0)
            b->assist_fast_forward_multiplier = std::clamp(
                std::atoi(val), 2, 10);
        else if (SDL_strcasecmp(key, "assist_rewind_key") == 0)
            b->assist_key[0] = static_cast<SDL_Scancode>(std::atoi(val));
        else if (SDL_strcasecmp(key, "assist_fast_key") == 0)
            b->assist_key[1] = static_cast<SDL_Scancode>(std::atoi(val));
        else if (SDL_strcasecmp(key, "assist_rewind_pad") == 0)
            b->assist_pad[0] = std::atoi(val);
        else if (SDL_strcasecmp(key, "assist_fast_pad") == 0)
            b->assist_pad[1] = std::atoi(val);
#if defined(GBARECOMP_GBA_PAD_BINDS)
        else if(SDL_strcasecmp(key,"player_guid")==0) b->preferred_pad_guid=val;
#endif
    });
#if defined(GBARECOMP_GBA_PAD_BINDS)
    if(!b->preferred_pad_guid.empty() && b->controller) {
        char guid[40];SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(
            SDL_GameControllerGetJoystick(b->controller)),guid,sizeof(guid));
        if(b->preferred_pad_guid!=guid) close_game_controller(b);
    }
    if(!b->controller) for(int i=0;i<SDL_NumJoysticks();++i)
        if(open_game_controller(b,i))break;
#endif
}

bool HostWindow::assist_tools_enabled() const {
    if (!open_ || !impl_) return true;
    return static_cast<const Backend*>(impl_)->assist_tools;
}

int HostWindow::fast_forward_multiplier() const {
    if (!open_ || !impl_) return 4;
    return static_cast<const Backend*>(impl_)
        ->assist_fast_forward_multiplier;
}

void HostWindow::set_fullscreen(int mode) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
#if defined(__ANDROID__)
    (void)mode;
    b->fullscreen = 1;
    SDL_SetWindowFullscreen(b->window, SDL_WINDOW_FULLSCREEN_DESKTOP);
    return;
#endif
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    if (b->fullscreen == mode) return;
    // 0 windowed, 1 borderless desktop, 2 exclusive fullscreen.
    Uint32 flag = mode == 2 ? SDL_WINDOW_FULLSCREEN
                : mode == 1 ? SDL_WINDOW_FULLSCREEN_DESKTOP
                            : 0;
    if (SDL_SetWindowFullscreen(b->window, flag) == 0) {
        b->fullscreen = mode;
        // Record which panel/mode the cadence data now runs on.
        log_display_mode(b->window,
                         mode == 2 ? "fullscreen-exclusive"
                         : mode == 1 ? "fullscreen-borderless"
                                     : "windowed");
    }
}

int HostWindow::fullscreen() const {
    if (!open_ || !impl_) return 0;
    return static_cast<const Backend*>(impl_)->fullscreen;
}

void HostWindow::adjust_scale(int delta) {
    if (!open_ || !impl_) return;
#if defined(__ANDROID__)
    (void)delta;
    return;
#endif
    auto* b = static_cast<Backend*>(impl_);
    if (b->fullscreen) return;   // meaningless while fullscreen
    int s = b->scale + delta;
    if (s < 1) s = 1;
    if (s > 8) s = 8;
    if (s == b->scale) return;
    b->scale = s;
    SDL_SetWindowSize(b->window, b->base_w * s, b->base_h * s);
    SDL_SetWindowPosition(b->window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

void HostWindow::set_volume(int pct) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    b->volume = pct;
}

int HostWindow::volume() const {
    if (!open_ || !impl_) return 100;
    return static_cast<const Backend*>(impl_)->volume;
}

int HostWindow::window_scale() const {
    if (!open_ || !impl_) return 1;
    return static_cast<const Backend*>(impl_)->scale;
}

void HostWindow::set_linear_filter(bool enabled) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (enabled && b->sharp_filter) {
        b->sharp_filter = false;
        rp_sdl2_reset_sharp(b->presentation);
    }
    b->linear_filter = enabled;
#if SDL_VERSION_ATLEAST(2, 0, 12)
    rp_sdl2_set_linear(b->presentation, enabled && !b->integer_scale);
#endif
}

bool HostWindow::linear_filter() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->linear_filter;
}

void HostWindow::set_integer_scale(bool enabled) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->integer_scale = enabled;
#if SDL_VERSION_ATLEAST(2, 0, 12)
    rp_sdl2_set_linear(b->presentation, b->linear_filter && !enabled);
#endif
    save_presentation_settings(b->launcher_config_path, b->integer_scale, b->scanlines, b->scanline_strength);
#if !defined(__ANDROID__)
    const bool explicit_view = b->expanded_view || b->resize_driven_view || enabled;
    SDL_RenderSetLogicalSize(b->renderer, explicit_view ? 0 : b->base_w, explicit_view ? 0 : b->base_h);
    SDL_RenderSetViewport(b->renderer, nullptr);
#endif
}

bool HostWindow::integer_scale() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->integer_scale;
}

void HostWindow::set_scanlines(bool enabled, int strength_pct) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->scanlines = enabled;
    b->scanline_strength = std::clamp(strength_pct, 0, 100);
    save_presentation_settings(b->launcher_config_path, b->integer_scale, b->scanlines, b->scanline_strength);
}

bool HostWindow::scanlines() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->scanlines;
}

int HostWindow::scanline_strength() const {
    return open_ && impl_ ? static_cast<const Backend*>(impl_)->scanline_strength : 35;
}

void HostWindow::set_audio_enabled(bool enabled) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (b->audio_dev) SDL_PauseAudioDevice(b->audio_dev, enabled ? 0 : 1);
}

bool HostWindow::audio_enabled() const {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<const Backend*>(impl_);
    return b->audio_dev && SDL_GetAudioDeviceStatus(b->audio_dev) == SDL_AUDIO_PLAYING;
}

void HostWindow::set_resize_driven_view(bool enabled) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->resize_driven_view = enabled;
#if !defined(__ANDROID__)
    const bool explicit_view = b->expanded_view || enabled || b->integer_scale;
    SDL_RenderSetLogicalSize(b->renderer, explicit_view ? 0 : b->base_w, explicit_view ? 0 : b->base_h);
    if (explicit_view) SDL_RenderSetViewport(b->renderer, nullptr);
#endif
    SDL_SetWindowResizable(
        b->window,
        enabled || b->expanded_view || b->freely_resizable_window
            ? SDL_TRUE : SDL_FALSE);
}

#if defined(GBARECOMP_RUNTIME_UI)
void HostWindow::set_runtime_ui(RecompRuntimeUi* ui) {
    if (!open_ || !impl_) return;
    static_cast<Backend*>(impl_)->runtime_ui = ui;
}
#endif

void HostWindow::configure_touch(bool policy, std::uint32_t claims,
                                 int pad_default, bool emulate_touch) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->touch_policy = policy;
    b->touch_claims = claims;
    b->touch_emulation = emulate_touch;
    if (emulate_touch) {
        // SDL then reports the left mouse button as a touch finger
        // (touchId SDL_MOUSE_TOUCHID), exercising the real finger path.
        SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "1");
#if !defined(__ANDROID__)
        // A desktop session that asks for touch emulation also gets the pad
        // capability so its toggle and layouts can be validated.
        b->touch_controls = true;
#endif
    }
    if (!b->pad_choice_saved) {
        const bool platform_default =
#if defined(__ANDROID__)
            true;
#else
            false;
#endif
        b->pad_visible = b->touch_controls &&
            (pad_default < 0 ? platform_default : pad_default != 0);
    }
    TouchHub& hub = TouchHub::instance();
    hub.set_claims(policy ? claims : 0);
    // A game that owns long-press gets a snappier threshold; the engine's own
    // settings long-press keeps its historical, deliberately slow 650 ms.
    const bool game_long_press = policy && (claims & kTouchClaimLongPress);
    hub.set_timing(350, game_long_press ? 450 : 650);
    std::fprintf(stderr,
                 "host_window: touch policy=%s claims=0x%x pad=%s(%s) "
                 "emulation=%s px_per_mm=%.2f insets=%d,%d,%d,%d\n",
                 policy ? "game" : "none", static_cast<unsigned>(claims),
                 b->pad_visible ? "visible" : "hidden",
                 b->pad_choice_saved ? "saved" : "default",
                 emulate_touch ? "on" : "off", static_cast<double>(b->px_per_mm),
                 b->safe_insets.left, b->safe_insets.top, b->safe_insets.right,
                 b->safe_insets.bottom);
    std::fflush(stderr);
}

void HostWindow::set_touch_config_dir(const char* dir) {
    if (!open_ || !impl_ || !dir) return;
    auto* b = static_cast<Backend*>(impl_);
    b->touch_config_dir = dir;
    ini_scan_section((b->touch_config_dir + "/config.ini").c_str(), "Touch",
                     [b](const char* key, const char* val) {
        if (SDL_strcasecmp(key, "pad_visible") == 0) {
            b->pad_visible = b->touch_controls && std::atoi(val) != 0;
            b->pad_choice_saved = true;
        } else if (SDL_strcasecmp(key, "toggle_x") == 0) {
            b->toggle_fx = std::clamp(static_cast<float>(std::atof(val)), 0.0f, 1.0f);
            b->toggle_pos_saved = true;
        } else if (SDL_strcasecmp(key, "toggle_y") == 0) {
            b->toggle_fy = std::clamp(static_cast<float>(std::atof(val)), 0.0f, 1.0f);
            b->toggle_pos_saved = true;
        }
    });
    ini_scan_section((b->touch_config_dir + "/config.ini").c_str(), "Audio",
                     [b](const char* key, const char* val) {
        if (SDL_strcasecmp(key, "enhanced") == 0) {
            b->audio_enhanced = std::atoi(val) != 0;
            b->audio_enhanced_saved = true;
        }
    });
}

bool HostWindow::saved_audio_enhanced(bool& enabled) const {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<const Backend*>(impl_);
    if (!b->audio_enhanced_saved) return false;
    enabled = b->audio_enhanced;
    return true;
}

void HostWindow::save_audio_enhanced(bool enabled) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->audio_enhanced = enabled;
    b->audio_enhanced_saved = true;
    save_touch_config(b);
}

bool HostWindow::touch_controls_available() const {
    return open_ && impl_ && static_cast<const Backend*>(impl_)->touch_controls;
}

bool HostWindow::touch_pad_visible() const {
    if (!open_ || !impl_) return false;
    return static_cast<const Backend*>(impl_)->pad_visible;
}

void HostWindow::set_touch_pad_visible(bool visible) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    visible = visible && b->touch_controls;
    if (b->pad_visible == visible && b->pad_choice_saved) return;
    b->pad_visible = visible;
    b->pad_choice_saved = true;
    // Any finger currently on a pad button is released with the pad.
    for (auto& t : b->touches)
        if (t.active && t.pad) t.buttons = 0;
    save_touch_config(b);
    std::fprintf(stderr, "host_window: touch pad %s\n", visible ? "shown" : "hidden");
    std::fflush(stderr);
}

void HostWindow::set_view_margins(std::uint32_t left, std::uint32_t right,
                                  std::uint32_t top, std::uint32_t bottom) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    b->margin_left = left;
    b->margin_right = right;
    b->margin_top = top;
    b->margin_bottom = bottom;
}

void HostWindow::set_host_overlay(void (*overlay)(HostOverlay*)) {
    if (!open_ || !impl_) return;
    static_cast<Backend*>(impl_)->host_overlay = overlay;
}

float HostWindow::px_per_mm() const {
    if (!open_ || !impl_) return 96.0f / 25.4f;
    return static_cast<const Backend*>(impl_)->px_per_mm;
}

void HostWindow::set_presentation_anchor_top(bool anchor_top) {
    if (!open_ || !impl_) return;
    static_cast<Backend*>(impl_)->anchor_top = anchor_top;
}

void HostWindow::set_camera_view(int x,int y,int w,int h) {
    if (open_ && impl_) static_cast<Backend*>(impl_)->camera = {x,y,w,h};
}
void HostWindow::set_scene_presentation(bool anchor_top, bool black_bars) {
    set_presentation_anchor_top(anchor_top);
    if (open_ && impl_) static_cast<Backend*>(impl_)->black_bars = black_bars;
}

bool HostWindow::wait_for_foreground() {
    if (!open_ || !impl_) return false;
    auto* b = static_cast<Backend*>(impl_);
#if defined(__ANDROID__)
    // A rapid background/foreground pair may already have been drained
    // together. The caller has flushed its save. Never wait for a second
    // foreground notification that may never arrive.
    if (b->platform.stopping) return false;
    bool resumed = !b->platform.suspended;
#else
    bool resumed = false;
#endif
    std::fprintf(stderr, "host_window: background — emulation suspended\n");
    log_session_health(b, "background");
    if (b->audio_dev) SDL_PauseAudioDevice(b->audio_dev, 1);
    TouchHub::instance().cancel_all(touch_clock_ms());
    clear_touches(b);
    SDL_Event e;
    while (!resumed && SDL_WaitEvent(&e)) {
#if defined(__ANDROID__)
        rp_event(&b->platform, &e);
        if (!rp_poll(&b->platform)) break;
        resumed = !b->platform.suspended;
#else
        if (e.type == SDL_QUIT || e.type == SDL_APP_TERMINATING) break;
        resumed = e.type == SDL_APP_DIDENTERFOREGROUND;
#endif
    }
#if !defined(__ANDROID__)
    b->backgrounded = false;
#endif
    b->health_prev_present = 0;  // the time away is not a stall
    if (resumed && b->audio_dev) {
        reset_audio();
        if (b->audio_direct) {
            // Rebuild the cushion rather than replaying a stale queue.
            SDL_ClearQueuedAudio(b->audio_dev);
            b->audio_direct_started = false;
        } else {
            SDL_PauseAudioDevice(b->audio_dev, 0);
        }
    }
    std::fprintf(stderr, "host_window: %s\n",
                 resumed ? "foreground — emulation resumed" : "terminated while suspended");
    std::fflush(stderr);
    return resumed;
}

void HostWindow::haptic_pulse(int duration_ms, float strength) {
    if (!open_ || !impl_ || duration_ms <= 0) return;
    auto* b = static_cast<Backend*>(impl_);
    if (!b->haptic_tried) {
        b->haptic_tried = true;
        if (SDL_WasInit(SDL_INIT_HAPTIC) == 0) SDL_InitSubSystem(SDL_INIT_HAPTIC);
        if (SDL_NumHaptics() > 0) {
            b->haptic = SDL_HapticOpen(0);
            if (b->haptic && SDL_HapticRumbleInit(b->haptic) != 0) {
                SDL_HapticClose(b->haptic);
                b->haptic = nullptr;
            }
        }
        std::fprintf(stderr, "host_window: haptics %s\n",
                     b->haptic ? "available" : "unavailable");
        std::fflush(stderr);
    }
    if (b->haptic)
        SDL_HapticRumblePlay(b->haptic, std::clamp(strength, 0.0f, 1.0f),
                             static_cast<Uint32>(duration_ms));
}

void host_haptic_pulse(int duration_ms, float strength) {
    if (g_haptic_window) g_haptic_window->haptic_pulse(duration_ms, strength);
}

void host_request_settings_menu() {
    g_settings_menu_requested.store(true);
}

void HostWindow::set_fps_readout(bool on) {
    if (!open_ || !impl_) return;
    auto* b = static_cast<Backend*>(impl_);
    if (b->fps_readout == on) return;
    b->fps_readout = on;
    b->fps_window_start = 0;
    b->fps_presents = 0;
    b->fps_value = 0.0;
    if (!on) SDL_SetWindowTitle(b->window, b->title.c_str());
}

bool HostWindow::fps_readout() const {
    if (!open_ || !impl_) return false;
    return static_cast<const Backend*>(impl_)->fps_readout;
}

void HostWindow::service_events() {
    if (!open_ || !impl_) return;
    SDL_PumpEvents();
}

HostWindow::Events HostWindow::pump() {
    Events ev{};
    if (!open_) { ev.quit = true; return ev; }
    auto* b = static_cast<Backend*>(impl_);

    SDL_Event e;
    while (SDL_PollEvent(&e)) {
#if defined(__ANDROID__)
        const bool suspended = b->platform.suspended;
        rp_event(&b->platform, &e);
        if (!suspended && b->platform.suspended) ev.enter_background = true;
        if (e.type == SDL_APP_TERMINATING) ev.terminating = true;
#endif
#if SDL_VERSION_ATLEAST(2,0,4)
        if (e.type == SDL_RENDER_DEVICE_RESET || e.type == SDL_RENDER_TARGETS_RESET) {
            if (b->hd_gpu) b->hd_gpu->reset(e.type == SDL_RENDER_DEVICE_RESET);
            b->hd_gpu.reset(); b->hd_gpu_checked = false; b->resident_frame = nullptr;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
            b->native_frame.reset();
#endif
        }
#endif
#if defined(GBARECOMP_RUNTIME_UI)
        const bool finger_event =
            e.type == SDL_FINGERDOWN || e.type == SDL_FINGERMOTION ||
            e.type == SDL_FINGERUP;
        const bool mouse_event =
            e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN ||
            e.type == SDL_MOUSEBUTTONUP;
        const Uint32 event_now = SDL_GetTicks();
        const bool suppress_opening_touch =
            b->runtime_ui_suppressed_touch_releases > 0 ||
            (b->runtime_ui_suppress_touch_until != 0 &&
             !SDL_TICKS_PASSED(event_now,
                               b->runtime_ui_suppress_touch_until));
        if (finger_event && suppress_opening_touch) {
            if (e.type == SDL_FINGERDOWN) {
                ++b->runtime_ui_suppressed_touch_releases;
            } else if (e.type == SDL_FINGERUP) {
                --b->runtime_ui_suppressed_touch_releases;
                if (b->runtime_ui_suppressed_touch_releases <= 0) {
                    b->runtime_ui_suppressed_touch_releases = 0;
                    // SDL may follow FINGERUP with a synthetic mouse release.
                    b->runtime_ui_suppress_touch_until = event_now + 250;
                }
            }
            continue;
        }
        if (mouse_event && suppress_opening_touch) continue;
        if (b->runtime_imgui_ready) {
            ImGui::SetCurrentContext(b->runtime_imgui_context);
            ImGui_ImplSDL2_ProcessEvent(&e);
        }
        if (runtime_ui_event(b, e)) continue;
#ifdef GBA_CAMERA_INPUT
        if (!runtime_menu_open(b)) recomp_camera_event(&e,b->controller_id);
#endif
#endif
#if !defined(__ANDROID__)
        if (e.type == SDL_QUIT) {
            ev.quit = true;
        } else if (e.type == SDL_APP_WILLENTERBACKGROUND ||
                   e.type == SDL_APP_DIDENTERBACKGROUND) {
            if (!b->backgrounded) {
                b->backgrounded = true;
                ev.enter_background = true;
            }
        } else if (e.type == SDL_APP_TERMINATING) {
            ev.terminating = true;
            ev.quit = true;
        }
#endif
        if (e.type == SDL_JOYDEVICEADDED) {
            // SDL announces an unmapped wheel only as a joystick.
            if (!b->controller && !SDL_IsGameController(e.jdevice.which))
                open_first_game_controller(b);
        } else if (e.type == SDL_CONTROLLERDEVICEADDED) {
            if (!b->controller) open_game_controller(b, e.cdevice.which);
        } else if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
            if (b->controller &&
                e.cdevice.which == b->controller_id) {
                close_game_controller(b);
                open_first_game_controller(b);
            }
        } else if (e.type == SDL_WINDOWEVENT &&
                   e.window.event == SDL_WINDOWEVENT_CLOSE) {
            ev.quit = true;
        } else if (e.type == SDL_FINGERDOWN ||
                   e.type == SDL_FINGERMOTION ||
                   e.type == SDL_FINGERUP) {
            if (!touch_input_enabled(b)) continue;
#if defined(GBARECOMP_RUNTIME_UI)
            if (b->runtime_ui && recomp_runtime_ui_is_open(b->runtime_ui)) {
                if (e.type == SDL_FINGERUP) {
                    if (auto* touch = find_touch(b, e.tfinger.fingerId))
                        *touch = {};
                }
                continue;
            }
#endif
            // SDL reports window-normalized coordinates; convert into the
            // drawable space the last present laid the game out in.
            const float px = e.tfinger.x * static_cast<float>(b->last_drawable_w);
            const float py = e.tfinger.y * static_cast<float>(b->last_drawable_h);
            const TouchSource source = e.tfinger.touchId == SDL_MOUSE_TOUCHID
                ? TouchSource::Mouse : TouchSource::Finger;
            auto route = [&](TouchPhase phase) {
                TouchEvent te;
                te.t_ms = touch_clock_ms();
                te.pointer = static_cast<std::int32_t>(e.tfinger.fingerId & 0x7FFFFFFF);
                te.phase = phase;
                te.source = source;
                te.drawable_x = px;
                te.drawable_y = py;
                te.in_view = presentation_point_to_logical(
                    b->last_layout, b->base_w, b->base_h, px, py,
                    &te.view_x, &te.view_y);
                TouchHub::instance().submit(te);
            };
            const PadLayout pad = compute_pad_layout(b);
            if (e.type == SDL_FINGERDOWN) {
                if (auto* touch = allocate_touch(b, e.tfinger.fingerId)) {
                    touch->x = touch->start_x = px;
                    touch->y = touch->start_y = py;
                    const uint16_t buttons =
                        (b->pad_visible && b->touch_controls)
                            ? pad_buttons_at(pad, px, py, b->px_per_mm) : 0;
#if defined(GBARECOMP_RUNTIME_UI)
                    if (menu_button_available(b) && pad.menu.contains(px, py)) {
                        // This finger belongs to Settings, never to the guest.
                        // The established menu handoff also consumes its Up.
                        open_runtime_menu_from_touch(b);
                        continue;
                    }
#endif
                    // The toggle wins over the pad so it can never be buried
                    // under a button (it is small and player-movable).
                    if (pad_toggle_available(b) &&
                        pad.toggle.contains(px, py, 2.0f * b->px_per_mm)) {
                        touch->toggle = true;
                        touch->grab_dx = pad.toggle.x + pad.toggle.w * 0.5f - px;
                        touch->grab_dy = pad.toggle.y + pad.toggle.h * 0.5f - py;
                    } else if (buttons) {
                        touch->pad = true;
                        touch->buttons = buttons;
                    } else {
                        touch->routed = true;
                        route(TouchPhase::Down);
                    }
                }
            } else if (auto* touch = find_touch(b, e.tfinger.fingerId)) {
                touch->x = px;
                touch->y = py;
                if (touch->pad) {
                    // Sliding between pad buttons follows the finger.
                    touch->buttons = b->pad_visible && b->touch_controls
                        ? pad_buttons_at(pad, px, py, b->px_per_mm) : 0;
                } else if (touch->routed) {
                    route(e.type == SDL_FINGERUP ? TouchPhase::Up : TouchPhase::Move);
                } else if (touch->toggle) {
                    // Drag beyond the tap slop repositions the toggle; a tap
                    // shows/hides the pad.
                    const float slop = 2.5f * b->px_per_mm;
                    const float mx = px - touch->start_x, my = py - touch->start_y;
                    if (!touch->toggle_dragging && mx * mx + my * my > slop * slop)
                        touch->toggle_dragging = true;
                    if (touch->toggle_dragging) {
                        const auto& in = b->safe_insets;
                        const float l = static_cast<float>(in.left);
                        const float t = static_cast<float>(in.top);
                        const float w = std::max(1.0f, b->last_drawable_w - l - in.right);
                        const float h = std::max(1.0f, b->last_drawable_h - t - in.bottom);
                        b->toggle_fx = std::clamp((px + touch->grab_dx - l) / w, 0.0f, 1.0f);
                        b->toggle_fy = std::clamp((py + touch->grab_dy - t) / h, 0.0f, 1.0f);
                        b->toggle_pos_saved = true;
                        if (e.type == SDL_FINGERUP) save_touch_config(b);
                    } else if (e.type == SDL_FINGERUP &&
                               pad.toggle.contains(px, py, 2.0f * b->px_per_mm)) {
                        set_touch_pad_visible(!b->pad_visible);
                    }
                }
                if (e.type == SDL_FINGERUP) *touch = {};
            }
        } else if (e.type == SDL_MOUSEBUTTONDOWN && b->touch_emulation &&
                   e.button.which != SDL_TOUCH_MOUSEID &&
                   (e.button.button == SDL_BUTTON_RIGHT ||
                    e.button.button == SDL_BUTTON_MIDDLE)) {
            // Desktop stand-ins for multi-finger taps.
            Gesture g;
            g.kind = e.button.button == SDL_BUTTON_RIGHT
                ? GestureKind::TwoFingerTap : GestureKind::ThreeFingerTap;
            g.fingers = e.button.button == SDL_BUTTON_RIGHT ? 2 : 3;
            g.t_ms = touch_clock_ms();
            g.source = TouchSource::Mouse;
            int wx = 0, wy = 0;
            SDL_GetWindowSize(b->window, &wx, &wy);
            g.drawable_x = g.start_drawable_x = wx > 0
                ? e.button.x * static_cast<float>(b->last_drawable_w) / wx : 0.0f;
            g.drawable_y = g.start_drawable_y = wy > 0
                ? e.button.y * static_cast<float>(b->last_drawable_h) / wy : 0.0f;
            g.start_in_view = presentation_point_to_logical(
                b->last_layout, b->base_w, b->base_h, g.drawable_x, g.drawable_y,
                &g.view_x, &g.view_y);
            g.start_view_x = g.view_x;
            g.start_view_y = g.view_y;
            TouchHub::instance().submit_gesture(g);
        } else if (e.type == SDL_KEYDOWN && e.key.repeat == 0 &&
                   (e.key.keysym.sym == SDLK_AC_BACK ||
                    (b->touch_emulation && e.key.keysym.sym == SDLK_BACKSPACE))) {
            // Platform Back. Games that claim it receive a Back gesture;
            // otherwise the engine opens the runtime settings menu.
            Gesture g;
            g.kind = GestureKind::Back;
            g.t_ms = touch_clock_ms();
            TouchHub::instance().submit_gesture(g);
        } else if (e.type == SDL_KEYDOWN && e.key.repeat == 0) {
            // Edge-triggered hotkeys (ignore key-repeat). F1..F9 are
            // save-state slots: plain = load, Shift = save. SDL's F1..F12
            // keycodes are contiguous, so slot = sym - F1 + 1.
            SDL_Keycode sym = e.key.keysym.sym;
            Uint16 mods = e.key.keysym.mod;
            if (sym == SDLK_ESCAPE) {
                ev.quit = true;
            } else if (sym >= SDLK_F1 && sym <= SDLK_F9) {
                int slot = static_cast<int>(sym - SDLK_F1) + 1;
                if (mods & KMOD_SHIFT) ev.save_slot = slot;
                else                   ev.load_slot = slot;
            } else {
                // Rebindable system hotkeys (config.ini [KeyMap]).
                for (int h = 0; h < HK_COUNT; ++h) {
                    const HotkeyBind& hb = b->hotkeys[h];
                    if (hb.key == SDLK_UNKNOWN || hb.key != sym ||
                        !hotkey_mods_ok(hb, mods))
                        continue;
                    switch (h) {
                        case HK_FULLSCREEN:     ev.toggle_fullscreen = true; break;
                        case HK_PAUSE:          ev.toggle_pause = true;      break;
                        case HK_TURBO:          /* level-triggered below */  break;
                        case HK_WINDOW_BIGGER:  ev.window_bigger = true;     break;
                        case HK_WINDOW_SMALLER: ev.window_smaller = true;    break;
                        case HK_VOLUME_UP:      ev.volume_up = true;         break;
                        case HK_VOLUME_DOWN:    ev.volume_down = true;       break;
                        case HK_DISPLAY_PERF:   ev.toggle_fps = true;        break;
                        case HK_SOLAR_BRIGHTER: ev.solar_brighter = true;    break;
                        case HK_SOLAR_DIMMER:   ev.solar_dimmer = true;      break;
                        case HK_SOLAR_LIVE:     ev.solar_live = true;        break;
                    }
                }
            }
        }
    }

#if defined(__ANDROID__)
    if (!rp_poll(&b->platform)) ev.quit = true;
#endif

    // Gesture timers (long press) run on the host clock between drains so the
    // engine-owned actions below fire while the finger is still held.
    if (touch_input_enabled(b)) {
        TouchHub& hub = TouchHub::instance();
        hub.advance(touch_clock_ms());
        const std::vector<Gesture> actions = hub.take_host_actions();
#if defined(GBARECOMP_RUNTIME_UI)
        // Unclaimed long press, three-finger tap and unclaimed Back all open
        // the runtime settings menu.
        if (!actions.empty()) open_runtime_menu_from_touch(b);
#else
        (void)actions;
#endif
    }
    if (g_settings_menu_requested.exchange(false)) {
#if defined(GBARECOMP_RUNTIME_UI)
        open_runtime_menu_from_touch(b);
#endif
    }
#if defined(GBARECOMP_RUNTIME_UI)
    runtime_ui_repeat(b);
#endif
#if defined(__ANDROID__)
    bool gameplay = !ev.quit;
#if defined(GBARECOMP_RUNTIME_UI)
    gameplay = gameplay && !runtime_menu_open(b);
#endif
    rp_gameplay(&b->platform, gameplay);
#endif

    // Build the GBA KEYINPUT value from current keyboard state via the
    // rebindable table (keybinds.ini; defaults in kDefaultBinds).
    const Uint8* ks = SDL_GetKeyboardState(nullptr);
    uint16_t keys = 0x03FFu;  // all released
    for (int bit = 0; bit < 10; ++bit) {
        SDL_Scancode sc = b->bind_sc[bit];
        if (sc != SDL_SCANCODE_UNKNOWN && ks[sc])
            keys &= static_cast<uint16_t>(~(1u << bit));
    }

    // SDL's standard controller vocabulary maps naturally to the ten GBA
    // inputs. Keyboard and controller are additive so either can be used at
    // any time, including while testing motion.
    if (b->controller && SDL_GameControllerGetAttached(b->controller)) {
#if defined(GBARECOMP_GBA_PAD_BINDS)
        /* Older UI pins supply ten sources; newer pins append ten alternate
         * sources. Rebuild KEYINPUT from all held sources on every poll. */
        for(int i=0;i<kRuiGbaPadSpec.count && i<20;++i) {
            bool pressed=b->pad_buttons[i]>=0 && SDL_GameControllerGetButton(
                b->controller,(SDL_GameControllerButton)b->pad_buttons[i]);
            if(b->pad_axes[i]>=0) {
                const int value=controller_axis(b->controller,b->pad_axes[i],b->wheel_gate());
                pressed|=b->pad_axis_dirs[i]>0?value>=b->pad_deadzone:value<=-b->pad_deadzone;
            }
            if(pressed)keys&=static_cast<uint16_t>(~(1u<<kRuiGbaKeyBits[i%10]));
        }
#else
        const struct {
            int bit;
            SDL_GameControllerButton button;
        } pad_map[] = {
            {0, SDL_CONTROLLER_BUTTON_A},
            {1, SDL_CONTROLLER_BUTTON_B},
            {2, SDL_CONTROLLER_BUTTON_BACK},
            {3, SDL_CONTROLLER_BUTTON_START},
            {4, SDL_CONTROLLER_BUTTON_DPAD_RIGHT},
            {5, SDL_CONTROLLER_BUTTON_DPAD_LEFT},
            {6, SDL_CONTROLLER_BUTTON_DPAD_UP},
            {7, SDL_CONTROLLER_BUTTON_DPAD_DOWN},
            {8, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER},
            {9, SDL_CONTROLLER_BUTTON_LEFTSHOULDER},
        };
        for (const auto& binding : pad_map) {
            if (assist_pad_down(b->controller, 1 + binding.button, nullptr))
                keys &= static_cast<uint16_t>(~(1u << binding.bit));
        }
#endif
    }
    if (b->touch_controls) {
        const uint16_t touch_buttons = active_touch_buttons(b);
        keys &= static_cast<uint16_t>(~touch_buttons);
    }
    ev.keyinput = keys;
#if defined(GBARECOMP_RUNTIME_UI)
    if (b->runtime_ui && recomp_runtime_ui_is_open(b->runtime_ui))
        ev.keyinput = 0x03FFu;
    // The Select+Start chord was for the menu: keep both from the game until
    // they are released, so closing the menu doesn't hand it a held Start.
    if (b->runtime_ui_chord_held) {
        const bool held = b->controller &&
            (SDL_GameControllerGetButton(b->controller, SDL_CONTROLLER_BUTTON_START) ||
             SDL_GameControllerGetButton(b->controller, SDL_CONTROLLER_BUTTON_BACK));
        if (held) ev.keyinput |= (1u << 2) | (1u << 3);
        else b->runtime_ui_chord_held = false;
    }
#endif

    int mouse_x = 0;
    int mouse_y = 0;
    const Uint32 mouse_buttons = SDL_GetRelativeMouseState(&mouse_x, &mouse_y);
    ev.mouse_gyro_active =
        !touch_input_enabled(b) && (mouse_buttons & SDL_BUTTON_LMASK) != 0;
    ev.gyro_delta_x = ev.mouse_gyro_active ? mouse_x : 0;
#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (b->device_gyro) {
#if defined(__ANDROID__)
        // SDL normally updates sensors from SDL_PumpEvents(), but Android's
        // native sensor queue can remain unread after an Activity transition
        // even though SDL_SensorOpen() succeeded and SensorService registered
        // the client. Poll the sensor backend at the point of use so the value
        // below cannot depend on unrelated window/touch event traffic.
        SDL_SensorUpdate();
#endif
        float rate[3] = {};
        if (SDL_SensorGetData(b->device_gyro, rate, 3) == 0) {
            constexpr float kDeviceDriftDeadzone = 0.025f;
            ev.gyro_rate_z =
                std::abs(rate[2]) >= kDeviceDriftDeadzone ? rate[2] : 0.0f;
            if (ev.gyro_rate_z != 0.0f &&
                !b->device_gyro_motion_logged) {
                std::fprintf(stderr,
                             "host_window: device gyro input active "
                             "z=%.3f rad/s\n",
                             static_cast<double>(ev.gyro_rate_z));
                std::fflush(stderr);
                b->device_gyro_motion_logged = true;
            }
        }
    }
    if (b->controller && b->controller_gyro) {
        float rate[3] = {};
        if (SDL_GameControllerGetSensorData(
                b->controller, SDL_SENSOR_GYRO, rate, 3) == 0) {
            // SDL reports radians/second. Z is rotation around the controller
            // face normal: the steering-wheel-like twist WarioWare expects.
            constexpr float kDriftDeadzone = 0.035f;
            ev.gyro_rate_z =
                std::abs(rate[2]) >= kDriftDeadzone ? rate[2] : 0.0f;
        }
    }
#endif

    // Turbo is level-triggered: held = uncap the frame limiter. The historical
    // [KeyMap] Turbo binding (default Tab) remains as a compatibility shortcut;
    // the launcher-editable Assist binding is additive.
    ev.fast_forward = false;
    {
        const HotkeyBind& hb = b->hotkeys[HK_TURBO];
        if (hb.key != SDLK_UNKNOWN) {
            SDL_Scancode sc = SDL_GetScancodeFromKey(hb.key);
            if (sc != SDL_SCANCODE_UNKNOWN && ks[sc] &&
                hotkey_mods_ok(hb, SDL_GetModState()))
                ev.fast_forward = true;
        }
    }
    // Always report the configured physical controls. The runtime owns the
    // Assist gate, which lets its in-game menu enable or disable these actions
    // immediately without HostWindow carrying a stale copy of that live state.
    const SDL_Scancode fast_sc = b->assist_key[1];
    if ((fast_sc > SDL_SCANCODE_UNKNOWN && fast_sc < SDL_NUM_SCANCODES &&
         ks[fast_sc]) || assist_control_down(b, b->assist_pad[1]))
        ev.fast_forward = true;

    const SDL_Scancode rewind_sc = b->assist_key[0];
    const bool rewind_down =
        (rewind_sc > SDL_SCANCODE_UNKNOWN && rewind_sc < SDL_NUM_SCANCODES &&
         ks[rewind_sc]) || assist_control_down(b, b->assist_pad[0]);
    const Uint32 rewind_now = SDL_GetTicks();
    ev.rewind = rewind_down &&
        (!b->assist_rewind_was_down ||
         SDL_TICKS_PASSED(rewind_now, b->assist_rewind_repeat_at));
    if (ev.rewind) b->assist_rewind_repeat_at = rewind_now + 500;
    if (!rewind_down) b->assist_rewind_repeat_at = 0;
    b->assist_rewind_was_down = rewind_down;
    return ev;
}

}  // namespace gbarecomp

#else  // !GBARECOMP_HAVE_SDL2 — stub backend

namespace gbarecomp {

HostWindow::HostWindow()  = default;
HostWindow::~HostWindow() = default;

bool HostWindow::is_available() { return false; }

void HostWindow::report_graphics_error(const char* reason) {
    std::fprintf(stderr, "[gbarecomp:graphics] %s\n", reason ? reason : "Graphics are unavailable.");
}

bool HostWindow::open(int /*scale*/, int /*base_w*/, int /*base_h*/,
                      const char* /*title*/, const char* /*screen*/,
                      bool /*linear_filter*/, bool /*sharp_filter*/,
                      bool /*resize_driven_view*/,
                      bool /*freely_resizable_window*/, int /*audio_rate*/) {
    std::fprintf(stderr,
                 "host_window: built without SDL2; --window unavailable\n");
    return false;
}

void HostWindow::close() { open_ = false; }
void HostWindow::set_title(const char*) {}

bool HostWindow::set_surface_size(int /*base_w*/, int /*base_h*/) {
    return false;
}

bool HostWindow::drawable_size(int* /*width*/, int* /*height*/) const {
    return false;
}

bool HostWindow::hd_jobs_available() { return false; }
bool HostWindow::present_hd(const gba::GbaHighResolutionFrame::DrawFrame&) { return false; }
bool HostWindow::readback_hd(std::vector<uint8_t>&,unsigned&,unsigned&) { return false; }
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
unsigned HostWindow::display_refresh() const { return 60; }
bool HostWindow::present_native(const std::shared_ptr<const gba::GbaNativeDrawFrame>&,
                                unsigned, const gba::GbaNativeDrawFrame*, unsigned, unsigned) { return false; }
bool HostWindow::readback_native(const std::shared_ptr<const gba::GbaNativeDrawFrame>&,std::vector<uint8_t>&) { return false; }
#endif
void HostWindow::present(const uint8_t* /*rgb888*/) {}
void HostWindow::present(const uint8_t*, unsigned, unsigned) {}

void HostWindow::load_input_config(const char* /*dir*/,
                                   bool /*assist_tools_default*/,
                                   int /*fast_forward_multiplier_default*/,
                                   const char* /*config_filename*/,
                                   const char* /*keybinds_filename*/) {}
void HostWindow::set_fullscreen(int /*mode*/) {}
int  HostWindow::fullscreen() const { return 0; }
void HostWindow::adjust_scale(int /*delta*/) {}
void HostWindow::set_volume(int /*pct*/) {}
int  HostWindow::volume() const { return 100; }
int  HostWindow::window_scale() const { return 1; }
void HostWindow::set_linear_filter(bool /*enabled*/) {}
bool HostWindow::linear_filter() const { return false; }
void HostWindow::set_integer_scale(bool) {}
bool HostWindow::integer_scale() const { return false; }
void HostWindow::set_scanlines(bool, int) {}
bool HostWindow::scanlines() const { return false; }
int HostWindow::scanline_strength() const { return 35; }
bool HostWindow::saved_audio_enhanced(bool& /*enabled*/) const { return false; }
void HostWindow::save_audio_enhanced(bool /*enabled*/) {}
void HostWindow::set_audio_enabled(bool /*enabled*/) {}
bool HostWindow::audio_enabled() const { return false; }
void HostWindow::set_resize_driven_view(bool /*enabled*/) {}
#if defined(GBARECOMP_RUNTIME_UI)
void HostWindow::set_runtime_ui(RecompRuntimeUi* /*ui*/) {}
#endif
void HostWindow::configure_touch(bool /*policy*/, std::uint32_t /*claims*/,
                                 int /*pad_default*/, bool /*emulate_touch*/) {}
void HostWindow::set_touch_config_dir(const char* /*dir*/) {}
bool HostWindow::touch_controls_available() const { return false; }
bool HostWindow::touch_pad_visible() const { return false; }
void HostWindow::set_touch_pad_visible(bool /*visible*/) {}
void HostWindow::set_view_margins(std::uint32_t, std::uint32_t, std::uint32_t,
                                  std::uint32_t) {}
void HostWindow::set_host_overlay(void (*)(HostOverlay*)) {}
float HostWindow::px_per_mm() const { return 96.0f / 25.4f; }
void HostWindow::set_presentation_anchor_top(bool) {}
void HostWindow::set_camera_view(int,int,int,int) {}
void HostWindow::set_scene_presentation(bool, bool) {}
bool HostWindow::wait_for_foreground() { return false; }
void HostWindow::haptic_pulse(int, float) {}
void host_haptic_pulse(int, float) {}
void host_request_settings_menu() {}
void HostWindow::set_fps_readout(bool /*on*/) {}
bool HostWindow::fps_readout() const { return false; }
bool HostWindow::assist_tools_enabled() const { return true; }
int HostWindow::fast_forward_multiplier() const { return 4; }

void HostWindow::push_audio_samples(const int16_t* /*samples*/,
                                    std::size_t /*count*/) {}
void HostWindow::push_audio_block(const int16_t* /*samples*/,
                                  std::size_t /*count*/, uint32_t /*rate*/) {}
void HostWindow::push_audio_stereo_block(const int16_t*, std::size_t, uint32_t) {}
void HostWindow::reset_audio() {}

void HostWindow::service_events() {}

HostWindow::Events HostWindow::pump() {
    Events ev{};
    ev.quit = true;
    return ev;
}

}  // namespace gbarecomp

#endif  // GBARECOMP_HAVE_SDL2

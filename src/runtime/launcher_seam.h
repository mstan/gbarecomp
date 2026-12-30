// launcher_seam.h — the recomp-ui pre-boot launcher seam for GBA games.
//
// Header-only and ONLY meaningful under RECOMP_LAUNCHER: a game target that
// calls recomp_target_launcher_ui() (recomp-ui/recomp_ui.cmake) gets that
// define plus the recomp-ui include dirs; its main() then runs
// gbarecomp_launcher_preboot() BEFORE gbarecomp::run_game():
//
//     gbarecomp::RunOptions opts;  ...fill identity...
//   #if defined(RECOMP_LAUNCHER)
//     std::vector<std::string> args(argv, argv + argc);
//     if (gbarecomp_launcher_preboot(args, opts)) return 0;   // user quit
//     std::vector<char*> av;
//     for (auto& s : args) av.push_back(s.data());
//     return gbarecomp::run_game((int)av.size(), av.data(), opts);
//   #else
//     return gbarecomp::run_game(argc, argv, opts);
//   #endif
//
// The seam translates launcher output into ordinary CLI args (--rom, --bios,
// --scale, --screen, --volume, --linear-filter, --fullscreen, --view-width),
// so run_game() needs no launcher knowledge: the same runtime path handles
// launcher-driven and hand-typed invocations identically. Settings persist in
// <exe>/config.ini [Launcher] (player-owned; the identity-gated game.toml is
// never written). Player keybinds + [KeyMap] hotkeys are persisted by the
// launcher itself (keybinds.ini / config.ini next to the exe — the same files
// host_window.cpp reads).
//
// The launcher is skipped (returns 0 with args untouched) for every headless
// or explicit-path invocation: --tcp, --steps, --frames, --no-window,
// --dump-bmp/--dump-png, --load-state, --help, an explicit --rom, or
// GBARECOMP_NO_LAUNCHER=1 — unless `--launcher` is given, which forces the
// UI past both headless flags and a persisted skip_launcher=1 (netplay
// still skips); `--no-launcher` skips for one run. Both are seam-only
// flags, stripped before run_game() parses the args.

#pragma once

#if defined(RECOMP_LAUNCHER)

#include "runtime.h"
#include "player_config.h"
#include "launcher_input_cache.h"
#include "rom_input.h"
#include "multiplayer_launch.h"
#include "../gba/gba_bios.h"
#if defined(GBARECOMP_ENABLE_MODS)
#include "mod_runtime.h"
#if defined(GBARECOMP_ENABLE_VISUAL_REMIX)
#include "gba_remix.h"
#endif
#endif

#include "recomp_launcher.h"    // recomp-ui C ABI (include dir via recomp_ui.cmake)
#include "launcher_profile.h"   // launcher_profile_apply("gba", ...)
#if defined(RECOMP_UI_HAS_NETPLAY_HOST)
#include "launcher_netplay_seam.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace gbarecomp_seam {
#if defined(RECOMP_LAUNCHER_HAS_ROM_READER)
inline int read_launcher_rom(void* ctx, const char* path, uint8_t** out,
                             size_t* size, char* error, size_t error_size) {
    *out = nullptr; *size = 0;
    std::vector<std::uint8_t> bytes;
    std::string why;
    if (!gbarecomp::read_rom_input(path ? path : "", static_cast<const char*>(ctx), &bytes, &why)) {
        if (error && error_size) std::snprintf(error, error_size, "%s", why.c_str());
        return 0;
    }
    auto* copy = static_cast<uint8_t*>(std::malloc(bytes.size()));
    if (!copy) {
        if (error && error_size) std::snprintf(error, error_size, "There is not enough memory to read this ROM.");
        return 0;
    }
    std::memcpy(copy, bytes.data(), bytes.size());
    *out = copy; *size = bytes.size();
    return 1;
}
inline void free_launcher_rom(void*, uint8_t* bytes) { std::free(bytes); }
#endif


// The C verification callback has no context parameter. Set once from the
// current title's immutable options before opening this process's launcher.
inline bool title_requires_bios = true;
inline int verify_retail_gba_bios(const char* path,
                                  RecompLauncherCBiosVerify* out) {
    if (!out) return 0;
    std::memset(out, 0, sizeof(*out));
    if (!path || !*path) {
        out->ok = !title_requires_bios;
        std::snprintf(out->detail, sizeof(out->detail), "%s",
                      out->ok ? "Using native Game Boy Advance BIOS services."
                              : "This game needs a Game Boy Advance BIOS for firmware services (16 KB).");
        return 1;
    }

    gba::GbaBios bios;
    std::string error;
    if (!bios.load_from_file(path, gba::GbaBios::kExpectedSha1, &error)) {
        std::snprintf(out->detail, sizeof(out->detail), "%s",
                      error.empty() ? "Invalid Game Boy Advance BIOS."
                                    : error.c_str());
        return 1;
    }

    out->ok = 1;
    std::snprintf(out->detail, sizeof(out->detail),
                  "Retail Game Boy Advance BIOS verified (16 KB).");
    return 1;
}

template <typename T, typename = void>
struct has_gyro_sensitivity : std::false_type {};

template <typename T>
struct has_gyro_sensitivity<
    T,
    std::void_t<decltype(std::declval<T&>().gyro_sensitivity)>>
    : std::true_type {};

template <typename T, typename = void>
struct has_gyro_controls : std::false_type {};

template <typename T>
struct has_gyro_controls<
    T,
    std::void_t<decltype(std::declval<T&>().has_gyro_controls)>>
    : std::true_type {};

template <typename T>
inline void set_gyro_sensitivity(T& settings, float value) {
    if constexpr (has_gyro_sensitivity<T>::value) {
        settings.gyro_sensitivity = value;
    }
}

template <typename T>
inline float get_gyro_sensitivity(const T& settings, float fallback) {
    if constexpr (has_gyro_sensitivity<T>::value) {
        return settings.gyro_sensitivity;
    }
    return fallback;
}

template <typename T>
inline void set_has_gyro_controls(T& game_info, bool enabled) {
    if constexpr (has_gyro_controls<T>::value) {
        game_info.has_gyro_controls = enabled ? 1 : 0;
    }
}

template <typename T, typename = void>
struct has_presentation_filters : std::false_type {};

template <typename T>
struct has_presentation_filters<
    T,
    std::void_t<decltype(std::declval<T&>().sharp_filter),
                decltype(std::declval<T&>().affine_filter)>>
    : std::true_type {};

template <typename T, typename = void>
struct has_presentation_filter_caps : std::false_type {};

template <typename T>
struct has_presentation_filter_caps<
    T,
    std::void_t<decltype(std::declval<T&>().has_sharp_filter),
                decltype(std::declval<T&>().has_affine_filter)>>
    : std::true_type {};

template <typename T>
inline void set_presentation_filters(T& settings, bool sharp, bool affine) {
    if constexpr (has_presentation_filters<T>::value) {
        settings.sharp_filter = sharp ? 1 : 0;
        settings.affine_filter = affine ? 1 : 0;
    }
}

template <typename T>
inline bool get_sharp_filter(const T& settings, bool fallback) {
    if constexpr (has_presentation_filters<T>::value)
        return settings.sharp_filter != 0;
    return fallback;
}

template <typename T>
inline bool get_affine_filter(const T& settings, bool fallback) {
    if constexpr (has_presentation_filters<T>::value)
        return settings.affine_filter != 0;
    return fallback;
}

template <typename T>
inline void set_presentation_filter_caps(T& game_info,
                                         bool sharp, bool affine) {
    if constexpr (has_presentation_filter_caps<T>::value) {
        game_info.has_sharp_filter = sharp ? 1 : 0;
        game_info.has_affine_filter = affine ? 1 : 0;
    }
}

// Same treatment for the solar-sensor fields, so this header still compiles
// against a recomp-ui pin that predates them. Without the guard a game only has
// to update gbarecomp to get a hard error in a third-party header it did not
// change.
template <typename T, typename = void>
struct has_solar_sensor_field : std::false_type {};

template <typename T>
struct has_solar_sensor_field<
    T, std::void_t<decltype(std::declval<T&>().has_solar_sensor)>>
    : std::true_type {};

template <typename T, typename = void>
struct has_solar_settings : std::false_type {};

template <typename T>
struct has_solar_settings<
    T, std::void_t<decltype(std::declval<T&>().solar_zip)>> : std::true_type {};

template <typename T>
inline void set_has_solar_sensor(T& game_info, bool enabled) {
    if constexpr (has_solar_sensor_field<T>::value) {
        game_info.has_solar_sensor = enabled ? 1 : 0;
    }
}

// Returns false when this recomp-ui pin has no solar fields, so the caller can
// leave config.ini [Solar] exactly as the game wrote it rather than round-trip
// it through settings that do not exist.
template <typename T, typename S>
inline bool push_solar_settings(T& settings, const S& src) {
    if constexpr (has_solar_settings<T>::value) {
        std::snprintf(settings.solar_zip, sizeof(settings.solar_zip), "%s",
                      src.zip.c_str());
        std::snprintf(settings.solar_country, sizeof(settings.solar_country),
                      "%s", src.country.c_str());
        settings.solar_source      = src.source;
        settings.solar_manual_step = src.manual_step;
        settings.solar_full_sun    = src.full_sun;
        return true;
    }
    return false;
}

template <typename T, typename S>
inline bool pull_solar_settings(const T& settings, S* dst) {
    if constexpr (has_solar_settings<T>::value) {
        dst->zip         = settings.solar_zip;
        dst->country     = settings.solar_country[0] ? settings.solar_country
                                                     : "us";
        dst->source      = settings.solar_source ? 1 : 0;
        dst->manual_step = settings.solar_manual_step;
        dst->full_sun    = settings.solar_full_sun > 0 ? settings.solar_full_sun
                                                       : 900;
        return true;
    }
    return false;
}

// gbarecomp's screen-model tokens, in the launcher's kGbaScreenKindNames
// index order (Raw/Unlit/Frontlit/Backlit/Classic).
inline const char* const kScreenTokens[5] = {
    "raw", "unlit", "frontlit", "backlit", "classic"
};

inline int screen_token_to_index(const std::string& tok) {
    for (int i = 0; i < 5; ++i)
        if (tok == kScreenTokens[i]) return i;
    return 0;
}

inline std::string exe_dir(const std::vector<std::string>& args) {
    if (!args.empty() && !args[0].empty()) {
        std::filesystem::path p(args[0]);
        if (p.has_parent_path()) return p.parent_path().string();
    }
    return ".";
}

// Minimal reader for a single `key = "value"` under [section] in game.toml —
// enough to prefill the launcher from [rom].path / [bios].path without
// pulling in the full TOML parser. Returns the value resolved relative to the
// toml's own directory (matching the runtime's resolve_config_path), or "".
inline std::string toml_path_value(const std::string& toml_path,
                                   const char* section, const char* key) {
    std::ifstream f(toml_path);
    if (!f) return {};
    std::string line, cur;
    std::string found;
    while (std::getline(f, line)) {
        size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        if (line[b] == '#' || line[b] == ';') continue;
        if (line[b] == '[') {
            size_t e = line.find(']', b);
            if (e != std::string::npos) cur = line.substr(b + 1, e - b - 1);
            continue;
        }
        if (cur != section) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(b, eq - b);
        size_t ke = k.find_last_not_of(" \t");
        if (ke != std::string::npos) k = k.substr(0, ke + 1);
        if (k != key) continue;
        std::string v = line.substr(eq + 1);
        size_t vb = v.find('"');
        size_t ve = v.rfind('"');
        if (vb == std::string::npos || ve == vb) continue;
        found = v.substr(vb + 1, ve - vb - 1);
        break;
    }
    if (found.empty()) return {};
    // Resolve relative to the toml's directory.
    std::filesystem::path p(found);
    if (p.is_absolute()) return p.string();
    std::filesystem::path base = std::filesystem::path(toml_path).parent_path();
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::weakly_canonical(base / p, ec);
    return (ec ? (base / p) : abs).string();
}

// Launcher-owned persisted settings (config.ini [Launcher]).
struct SeamConfig {
    int  scale = 3;
    int  fullscreen = 0;
    int  linear_filter = 0;
    int  integer_scale = 0;
    int  scanlines = 0;
    int  scanline_strength = 35;
    int  sharp_filter = -1;
    int  affine_filter = -1;
    int  screen_kind = 0;      // kScreenTokens index
    int  volume = 100;
    int  audio_rate = 48000; // Host output preference; never the guest mixer clock.
    int player_source = 1;
    std::string player_guid;
    int  skip_launcher = 0;
    int  widescreen = 0;       // legacy fixed-width toggle
    int  aspect_index = 0;     // games with a launcher_aspect vocabulary only
    int  adaptive_view = 0;    // live drawable aspect; fixed aspect is retained
    int  netplay_view = 0;     // local display, independent of single-player mods
    float gyro_sensitivity = 1.00f;
    int  assist_tools = -1;      // unset -> game's requested default
    int  assist_fast_forward_multiplier = 0; // unset -> game default
    int  assist_rewind_key = 30; // SDL_SCANCODE_1
    int  assist_fast_key = 31;   // SDL_SCANCODE_2
    int  assist_rewind_pad = RECOMP_LAUNCHER_PAD_AXIS(4, 1); // left trigger
    int  assist_fast_pad = RECOMP_LAUNCHER_PAD_AXIS(5, 1);   // right trigger
    int  rom_patch_enabled = 0;
    std::string rom_patch_path;
};

inline void seam_assist_metadata(const gbarecomp::RunOptions& opts,
                                 RecompLauncherCGameInfo& gi) {
    static const char* const kAssistBindings[] = {
        "Rewind", "Fast-forward"
    };
    static const int kAssistDefaultKeys[RECOMP_LAUNCHER_MAX_ASSIST_BINDINGS] = {
        30, 31 /* SDL_SCANCODE_1, SDL_SCANCODE_2 */
    };
    static const int kAssistDefaultPads[RECOMP_LAUNCHER_MAX_ASSIST_BINDINGS] = {
        RECOMP_LAUNCHER_PAD_AXIS(4, 1),
        RECOMP_LAUNCHER_PAD_AXIS(5, 1),
    };
    gi.has_assist_tools = opts.expose_assist_tools ? 1 : 0;
    gi.assist_tools_note =
        "Rewind returns to a recent point kept in memory. Fast-forward runs "
        "without the normal frame limiter. Keyboard and controller controls "
        "can be changed below.";
    gi.assist_binding_labels = kAssistBindings;
    // Rewind and fast-forward are also host controls when Assist is absent.
    gi.assist_binding_count = 2;
    gi.assist_default_key_bind = kAssistDefaultKeys;
    gi.assist_default_pad_bind = kAssistDefaultPads;
    gi.assist_fast_forward_min = 2;
    gi.assist_fast_forward_max = 10;
}

// The GBA config supplies concrete defaults. Shared UI zero means "unset",
// so translate the config's explicit clear into its existing unbound sentinel.
inline void seam_assist_to_launcher(const SeamConfig& cfg,
                                    RecompLauncherCSettings& settings) {
    settings.assist_key_bind[0] = cfg.assist_rewind_key == 0 ? -1 : cfg.assist_rewind_key;
    settings.assist_key_bind[1] = cfg.assist_fast_key == 0 ? -1 : cfg.assist_fast_key;
    settings.assist_pad_bind[0] = cfg.assist_rewind_pad == 0 ? -1 : cfg.assist_rewind_pad;
    settings.assist_pad_bind[1] = cfg.assist_fast_pad == 0 ? -1 : cfg.assist_fast_pad;
}

inline void seam_assist_from_launcher(const RecompLauncherCSettings& settings,
                                      SeamConfig& cfg) {
    cfg.assist_rewind_key = std::max(0, settings.assist_key_bind[0]);
    cfg.assist_fast_key = std::max(0, settings.assist_key_bind[1]);
    cfg.assist_rewind_pad = std::max(0, settings.assist_pad_bind[0]);
    cfg.assist_fast_pad = std::max(0, settings.assist_pad_bind[1]);
}

inline void seam_config_load(const std::string& path, SeamConfig* c) {
    std::ifstream f(path);
    std::fprintf(stderr,"[gbarecomp:launcher-profile] load path=\"%s\" readable=%d\n",path.c_str(),f.good()?1:0);
    if (!f) return;
    std::string line;
    bool in_section = false, in_sound = false;
    while (std::getline(f, line)) {
        size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        size_t e = line.find_last_not_of(" \t\r\n");
        std::string s = line.substr(b, e - b + 1);
        if (s.empty() || s[0] == '#' || s[0] == ';') continue;
        if (s[0] == '[') {
            in_section = s.rfind("[Launcher]", 0) == 0;
            in_sound = s.rfind("[Sound]", 0) == 0;
            continue;
        }
        if (!in_section && !in_sound) continue;
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        auto trim = [](std::string v) {
            size_t vb = v.find_first_not_of(" \t");
            if (vb == std::string::npos) return std::string();
            size_t ve = v.find_last_not_of(" \t");
            return v.substr(vb, ve - vb + 1);
        };
        std::string key = trim(s.substr(0, eq));
        std::string val = trim(s.substr(eq + 1));
        if (in_sound) {
            const int rate = std::atoi(val.c_str());
            if (key == "AudioFreq" && rate >= 8000 && rate <= 96000)
                c->audio_rate = rate;
            continue;
        }
        if (key == "scale")         c->scale = std::atoi(val.c_str());
        else if (key == "fullscreen")    c->fullscreen = std::atoi(val.c_str());
        else if (key == "linear_filter") c->linear_filter = std::atoi(val.c_str());
        else if (key == "integer_scale") c->integer_scale = std::atoi(val.c_str()) != 0;
        else if (key == "scanlines") c->scanlines = std::atoi(val.c_str()) != 0;
        else if (key == "scanline_strength") c->scanline_strength = std::clamp(std::atoi(val.c_str()), 0, 100);
        else if (key == "sharp_filter") c->sharp_filter = std::atoi(val.c_str());
        else if (key == "affine_filter") c->affine_filter = std::atoi(val.c_str());
        else if (key == "screen")        c->screen_kind = screen_token_to_index(val);
        else if (key == "volume")        c->volume = std::atoi(val.c_str());
        else if (key == "player_source") c->player_source=std::clamp(std::atoi(val.c_str()),0,2);
        else if (key == "player_guid") c->player_guid=val;
        else if (key == "skip_launcher") c->skip_launcher = std::atoi(val.c_str());
        else if (key == "widescreen")    c->widescreen = std::atoi(val.c_str());
        else if (key == "aspect_index")  c->aspect_index = std::atoi(val.c_str());
        else if (key == "adaptive_view") c->adaptive_view = std::atoi(val.c_str());
        else if (key == "netplay_view") c->netplay_view = std::atoi(val.c_str());
        else if (key == "gyro_sensitivity")
            c->gyro_sensitivity = std::strtof(val.c_str(), nullptr);
        else if (key == "assist_tools") c->assist_tools = std::atoi(val.c_str());
        else if (key == "assist_fast_forward_multiplier")
            c->assist_fast_forward_multiplier = std::atoi(val.c_str());
        else if (key == "assist_rewind_key") c->assist_rewind_key = std::atoi(val.c_str());
        else if (key == "assist_fast_key") c->assist_fast_key = std::atoi(val.c_str());
        else if (key == "assist_rewind_pad") c->assist_rewind_pad = std::atoi(val.c_str());
        else if (key == "assist_fast_pad") c->assist_fast_pad = std::atoi(val.c_str());
        else if (key == "rom_patch_enabled") c->rom_patch_enabled = std::atoi(val.c_str());
        else if (key == "rom_patch_path") c->rom_patch_path = val;
    }
    if (c->scale < 1) c->scale = 1;
    if (c->scale > 8) c->scale = 8;
    if (c->volume < 0) c->volume = 0;
    if (c->volume > 100) c->volume = 100;
    if (c->screen_kind < 0 || c->screen_kind > 4) c->screen_kind = 0;
    // Tri-state: 0 off, 1 borderless, 2 exclusive. Guard against a hand-
    // edited/garbage config.ini value; do NOT collapse to a bool here.
    if (c->fullscreen < 0 || c->fullscreen > 2) c->fullscreen = 0;
    if (c->gyro_sensitivity < 0.25f) c->gyro_sensitivity = 0.25f;
    if (c->gyro_sensitivity > 4.00f) c->gyro_sensitivity = 4.00f;
    if (c->assist_tools > 1) c->assist_tools = 1;
    if (c->assist_tools < -1) c->assist_tools = -1;
    c->rom_patch_enabled = c->rom_patch_enabled && !c->rom_patch_path.empty();
}

// Rewrite ONLY the [Launcher] section of config.ini, preserving every other
// line (notably [KeyMap], which the launcher's hotkey editor edits in place).
inline void seam_config_save(const std::string& path, const SeamConfig& c) {
    std::vector<std::string> lines;
    {
        std::ifstream f(path);
        std::string line;
        while (std::getline(f, line)) {
            while (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    // Strip the existing [Launcher] section body.
    std::vector<std::string> kept;
    bool in_section = false;
    for (const auto& l : lines) {
        size_t b = l.find_first_not_of(" \t");
        bool is_header = b != std::string::npos && l[b] == '[';
        if (is_header) in_section = l.compare(b, 10, "[Launcher]") == 0;
        if (is_header && in_section) continue;
        if (in_section && !is_header) continue;
        kept.push_back(l);
    }
    while (!kept.empty() && kept.back().empty()) kept.pop_back();

    std::ofstream f(path, std::ios::trunc);
    if (!f) {
        std::fprintf(stderr,"[gbarecomp:launcher-profile] save path=\"%s\" written=0\n",path.c_str());return;
    }
    for (const auto& l : kept) f << l << "\n";
    if (!kept.empty()) f << "\n";
    f << "[Launcher]\n";
    f << "scale = " << c.scale << "\n";
    f << "fullscreen = " << c.fullscreen << "\n";
    f << "linear_filter = " << c.linear_filter << "\n";
    f << "integer_scale = " << c.integer_scale << "\n";
    f << "scanlines = " << c.scanlines << "\n";
    f << "scanline_strength = " << c.scanline_strength << "\n";
    f << "sharp_filter = " << c.sharp_filter << "\n";
    f << "affine_filter = " << c.affine_filter << "\n";
    f << "screen = " << kScreenTokens[c.screen_kind] << "\n";
    f << "volume = " << c.volume << "\n";
    f << "player_source = " << c.player_source << "\n";
    f << "player_guid = " << c.player_guid << "\n";
    f << "skip_launcher = " << c.skip_launcher << "\n";
    f << "widescreen = " << c.widescreen << "\n";
    f << "aspect_index = " << c.aspect_index << "\n";
    f << "adaptive_view = " << c.adaptive_view << "\n";
    f << "netplay_view = " << c.netplay_view << "\n";
    f << "gyro_sensitivity = " << c.gyro_sensitivity << "\n";
    f << "assist_tools = " << c.assist_tools << "\n";
    f << "assist_fast_forward_multiplier = "
      << c.assist_fast_forward_multiplier << "\n";
    f << "assist_rewind_key = " << c.assist_rewind_key << "\n";
    f << "assist_fast_key = " << c.assist_fast_key << "\n";
    f << "assist_rewind_pad = " << c.assist_rewind_pad << "\n";
    f << "assist_fast_pad = " << c.assist_fast_pad << "\n";
    f << "rom_patch_enabled = " << c.rom_patch_enabled << "\n";
    f << "rom_patch_path = " << c.rom_patch_path << "\n";
    f.flush();
    std::fprintf(stderr,"[gbarecomp:launcher-profile] save path=\"%s\" written=%d volume=%d fullscreen=%d\n",path.c_str(),f.good()?1:0,c.volume,c.fullscreen);
}

// ---- config.ini [Solar] ------------------------------------------------------
// Cartridge light-sensor location, for games with RunOptions::has_solar_sensor.
// The GAME also reads and writes this section (it owns the sensor's light
// source), so the key names and the live/manual spelling here must match its
// writer exactly, and unknown keys inside the section are preserved rather than
// dropped -- the game keeps settings of its own here that the launcher has no
// opinion about.
struct SeamSolar {
    std::string zip;
    std::string country = "us";
    int source = 0;        // 0 live, 1 manual
    int manual_step = 0;   // 0..8
    int full_sun = 900;    // W/m^2
};

inline void seam_solar_load(const std::string& path, SeamSolar* s) {
    std::ifstream f(path);
    if (!f) return;
    std::string line;
    bool in_section = false;
    while (std::getline(f, line)) {
        size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        size_t e = line.find_last_not_of(" \t\r\n");
        std::string t = line.substr(b, e - b + 1);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        if (t[0] == '[') { in_section = t.rfind("[Solar]", 0) == 0; continue; }
        if (!in_section) continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        auto trim = [](std::string v) {
            size_t vb = v.find_first_not_of(" \t");
            if (vb == std::string::npos) return std::string();
            size_t ve = v.find_last_not_of(" \t");
            return v.substr(vb, ve - vb + 1);
        };
        const std::string k = trim(t.substr(0, eq));
        const std::string v = trim(t.substr(eq + 1));
        if (k == "zip")              s->zip = v;
        else if (k == "country")     s->country = v;
        else if (k == "source")      s->source = (v == "manual") ? 1 : 0;
        else if (k == "manual_step") s->manual_step = std::atoi(v.c_str());
        else if (k == "full_sun")    s->full_sun = std::atoi(v.c_str());
    }
}

inline void seam_solar_save(const std::string& path, const SeamSolar& s) {
    std::vector<std::string> lines;
    {
        std::ifstream f(path);
        std::string line;
        while (std::getline(f, line)) {
            while (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    // Keep every other section, and inside [Solar] keep the keys we do not own.
    static const char* kOwned[] = {"zip", "country", "source", "manual_step",
                                   "full_sun"};
    std::vector<std::string> kept, foreign;
    bool in_section = false;
    for (const auto& l : lines) {
        size_t b = l.find_first_not_of(" \t");
        const bool is_header = b != std::string::npos && l[b] == '[';
        if (is_header) in_section = l.compare(b, 7, "[Solar]") == 0;
        if (is_header && in_section) continue;
        if (in_section) {
            if (b == std::string::npos) continue;
            size_t eq = l.find('=');
            if (eq != std::string::npos) {
                std::string k = l.substr(b, eq - b);
                while (!k.empty() && (k.back() == ' ' || k.back() == '\t'))
                    k.pop_back();
                bool owned = false;
                for (const char* o : kOwned)
                    if (k == o) { owned = true; break; }
                if (!owned) foreign.push_back(l);
            }
            continue;   // drop comments and owned keys; they are rewritten
        }
        kept.push_back(l);
    }
    while (!kept.empty() && kept.back().empty()) kept.pop_back();

    std::ofstream f(path, std::ios::trunc);
    if (!f) return;
    for (const auto& l : kept) f << l << "\n";
    if (!kept.empty()) f << "\n";
    f << "[Solar]\n";
    f << "zip = " << s.zip << "\n";
    f << "country = " << s.country << "\n";
    f << "source = " << (s.source ? "manual" : "live") << "\n";
    f << "manual_step = " << s.manual_step << "\n";
    f << "full_sun = " << s.full_sun << "\n";
    for (const auto& l : foreign) f << l << "\n";
}

// Append the persisted/committed settings as ordinary run_game() CLI args.
inline void seam_append_setting_args(std::vector<std::string>& args,
                                     const SeamConfig& c,
                                     const gbarecomp::RunOptions& opts) {
    args.push_back("--scale");
    args.push_back(std::to_string(c.scale));
    args.push_back("--volume");
    args.push_back(std::to_string(c.volume));
    args.push_back("--audio-rate");
    args.push_back(std::to_string(c.audio_rate));
    args.push_back("--linear-filter");
    args.push_back(c.linear_filter ? "1" : "0");
    args.insert(args.end(), {"--integer-scale", c.integer_scale ? "1" : "0",
                            "--scanlines", c.scanlines ? "1" : "0",
                            "--scanline-strength", std::to_string(c.scanline_strength)});
    if (opts.launcher_expose_sharp_filter) {
        args.push_back("--sharp-filter");
        args.push_back(c.sharp_filter ? "1" : "0");
    }
    if (opts.launcher_expose_affine_filter) {
        args.push_back("--affine-filter");
        args.push_back(c.affine_filter ? "1" : "0");
    }
    args.push_back("--screen");
    args.push_back(kScreenTokens[c.screen_kind]);
    // Tri-state: 0 off, 1 borderless, 2 exclusive. Pass the value explicitly
    // so run_game() gets the exact mode; bare `--fullscreen` (no `=N`) still
    // parses as mode 1 for back-compat with older seam/CLI invocations.
    if (c.fullscreen) {
        args.push_back("--fullscreen=" + std::to_string(c.fullscreen));
    }
    if (opts.launcher_expose_gyro) {
        args.push_back("--gyro-sensitivity");
        args.push_back(std::to_string(c.gyro_sensitivity));
    }
    const bool adaptive_view =
        c.adaptive_view && opts.launcher_expose_adaptive_view &&
        opts.resize_driven_view && opts.max_resize_view_width > 240;
    if (adaptive_view) {
        args.push_back("--resize-view");
    }

    // Windowed adaptive sessions use the selected fixed aspect as their
    // initial window size, then follow live resizes. In fullscreen, the host
    // display supplies the aspect, so adaptive mode deliberately ignores the
    // stored fixed selection.
    const bool fixed_view_honored = !adaptive_view || !c.fullscreen;
    if (fixed_view_honored && opts.launcher_num_aspects > 0 &&
        opts.launcher_aspect_view_widths) {
        // Aspect vocabulary (multi-width games): committed index -> width.
        int idx = c.aspect_index;
        if (idx < 0 || idx >= opts.launcher_num_aspects) idx = 0;
        const std::uint16_t w = opts.launcher_aspect_view_widths[idx];
        if (w >= 240) {
            args.push_back("--view-width");
            args.push_back(std::to_string(w));
            if (!adaptive_view) args.push_back("--no-resize-view");
        }
    } else if (fixed_view_honored && c.widescreen && !adaptive_view &&
               opts.resize_driven_view &&
               opts.max_resize_view_width > 240) {
        // Resize-driven games start faithful and reveal more world as the
        // drawable becomes wider. This is deliberately distinct from the
        // fixed --view-width contract used by Mega Man Zero and others.
        args.push_back("--resize-view");
    } else if (fixed_view_honored && c.widescreen &&
               opts.widescreen_view_width > 240) {
        args.push_back("--view-width");
        args.push_back(std::to_string(opts.widescreen_view_width));
    }
}

#if defined(RECOMP_LAUNCHER_HAS_NATIVE_SAVE_PATH_PROVIDER) && defined(GBARECOMP_ENABLE_MODS)
struct NativeSaveContext {
    const gbarecomp::RunOptions* options;
    const RecompLauncherCModProvider* mods;
    std::string explicit_path;
    std::string path;
};
inline const char* native_save_path(void* opaque, const char* rom_path) {
    auto& context = *static_cast<NativeSaveContext*>(opaque);
    const auto& options = *context.options;
    if (!context.explicit_path.empty()) return context.explicit_path.c_str();
    if (!rom_path || !*rom_path) return nullptr;
    const char* selected_namespace = nullptr;
    if (context.mods) for (std::size_t p = 0; p < options.mod_native_program_count; ++p) {
        const auto& profile = options.mod_native_programs[p];
        if (!profile.package_id || !profile.feature_id) continue;
        for (std::size_t f = 0; f < context.mods->feature_count(context.mods->ctx); ++f) {
            RecompLauncherCModFeature feature{};
            if (!context.mods->feature_get(context.mods->ctx, f, &feature)) return nullptr;
            if (feature.enabled && feature.package_id && feature.id &&
                std::strcmp(feature.package_id, profile.package_id) == 0 &&
                std::strcmp(feature.id, profile.feature_id) == 0) {
                if (!profile.save_namespace || !*profile.save_namespace) return nullptr;
                if (selected_namespace && std::strcmp(selected_namespace, profile.save_namespace))
                    return nullptr;
                selected_namespace = profile.save_namespace;
            }
        }
    }
    auto path = std::filesystem::u8path(rom_path);
    path.replace_extension(selected_namespace
        ? std::string(".") + selected_namespace + ".sav" : ".sav");
    const auto utf8 = path.u8string();
    context.path.assign(utf8.begin(), utf8.end());
    return context.path.c_str();
}
#endif

}  // namespace gbarecomp_seam

// A start without the launcher window still gets the camera zoom controls the
// window sets up: saved bindings, the remembered zoom.
inline void gbarecomp_launcher_skipped(const gbarecomp::RunOptions& opts,
                                       const std::string& config_path,
                                       const gbarecomp_seam::SeamConfig& cfg) {
#if defined(RECOMP_LAUNCHER_HAS_SKIP_WINDOW)
    if (!opts.camera_zoom_feature) return;
    RecompLauncherCSettings ls;
    std::memset(&ls, 0, sizeof(ls));
    gbarecomp_seam::seam_assist_to_launcher(cfg, ls);
    RecompLauncherCGameInfo gi;
    std::memset(&gi, 0, sizeof(gi));
    gi.config_path = config_path.c_str();
    gi.camera_zoom_feature = opts.camera_zoom_feature;
    recomp_launcher_skip_window(&ls, &gi);
#else
    (void)opts; (void)config_path; (void)cfg;
#endif
}

// Run the pre-boot launcher. Returns 1 if the user quit (caller returns 0
// from main without booting), 0 to continue into run_game() — with `args`
// extended by the launcher-committed settings when the launcher ran.
inline int gbarecomp_launcher_preboot(std::vector<std::string>& args,
                                      const gbarecomp::RunOptions& opts) {
#if defined(RECOMP_LAUNCHER_HAS_CONTROLLER_DB)
    recomp_launcher_use_controller_db();   // skipped launches too
#endif
    using namespace gbarecomp_seam;
    title_requires_bios = gbarecomp::requires_bios_image(&opts);

    // ---- skip decisions -----------------------------------------------------
    int launcher_mode = 0; // default/show/skip, matching recomp-ui's ABI
    bool force_launcher = false;
    bool skip_once = false;
    bool headless = false;
#if defined(RECOMP_LAUNCHER_HAS_LAUNCH_OPTIONS)
    {
        std::vector<char*> argv;
        for (auto& arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        int argc = static_cast<int>(args.size());
        launcher_mode = recomp_launcher_parse_cli_args(&argc, argv.data());
        std::vector<std::string> filtered;
        for (int i = 0; i < argc; ++i) filtered.emplace_back(argv[i]);
        args.swap(filtered);
    }
#if defined(GBARECOMP_ENABLE_VISUAL_REMIX)
    {
        // Appends the remix core tag only when a core is linked in.
        static char remix_version[160];
        recomp_launcher_set_game_version(gbarecomp::remix::format_build_version(
            opts.launcher_game_version, remix_version, sizeof(remix_version)));
    }
#else
    recomp_launcher_set_game_version(opts.launcher_game_version);
#endif
#endif
    {
        std::vector<std::string> filtered;
        filtered.reserve(args.size());
        for (size_t i = 0; i < args.size(); ++i) {
            const std::string& s = args[i];
            if (i > 0 && s == "--") {
                filtered.insert(filtered.end(), args.begin() + i, args.end());
                break;
            }
            if (i > 0 && s == "--launcher")    { launcher_mode = 1; continue; }
            if (i > 0 && s == "--no-launcher") { launcher_mode = 2; continue; }
            if (i > 0 && (s == "--tcp" || s == "--steps" || s == "--frames" ||
                          s == "--no-window" || s == "--dump-bmp" ||
                          s == "--dump-png" || s == "--load-state" ||
                          s == "--replay-diagnostic" ||
                          s == "--rom" || s == "--help" || s == "-h"))
                headless = true;
            filtered.push_back(s);
        }
        args.swap(filtered);
    }
    force_launcher = launcher_mode == 1;
    skip_once = launcher_mode == 2;
    if (const char* env = std::getenv("GBARECOMP_NO_LAUNCHER"))
        if (env[0] && env[0] != '0') skip_once = true;
    // An explicit --launcher forces the UI even for scripted-looking runs
    // (wrappers that always pass --rom read as headless below); without
    // it, any headless flag skips the launcher silently.
    const std::string dir = exe_dir(args);
    const auto player_dir = gbarecomp::player_config_directory(
        opts, args.empty() ? nullptr : args[0].c_str());
    const auto state_path = [&](const char* filename,
                                const char* fallback) -> std::string {
        return gbarecomp::player_config_file(player_dir, filename, fallback).string();
    };
    const std::string config_path =
        state_path(opts.launcher_config_filename, "config.ini");
    const std::string keybinds_path =
        state_path(opts.launcher_keybinds_filename, "keybinds.ini");
    if ((headless && !force_launcher) || (opts.netplay && opts.netplay->enabled)) {
        SeamConfig cfg;
        seam_config_load(config_path, &cfg);
        gbarecomp_launcher_skipped(opts, config_path, cfg);
        return 0;
    }

#if defined(GBARECOMP_ENABLE_MODS)
    const RecompLauncherCModProvider* mod_provider = nullptr;
    if (opts.mod_game_id && *opts.mod_game_id &&
        opts.builtin_rom_sha1 && *opts.builtin_rom_sha1) {
        std::string mod_error;
        if (gbarecomp::mod_runtime_initialize(
                std::filesystem::path(dir) / "mods",
                opts.mod_game_id, opts.builtin_rom_sha1, &mod_error,
                player_dir / "mods")) {
            mod_provider = gbarecomp::mod_runtime_launcher_provider();
        } else {
            std::fprintf(stderr, "[gbarecomp:launcher] mods unavailable: %s\n",
                         mod_error.c_str());
        }
    }
#endif

    SeamConfig cfg;
    if (opts.launcher_num_aspects > 0 &&
        opts.launcher_default_aspect_index >= 0 &&
        opts.launcher_default_aspect_index < opts.launcher_num_aspects)
        cfg.aspect_index = opts.launcher_default_aspect_index;
    seam_config_load(config_path, &cfg);
    if (cfg.sharp_filter < 0)
        cfg.sharp_filter = opts.launcher_default_sharp_filter ? 1 : 0;
    if (cfg.affine_filter < 0)
        cfg.affine_filter = opts.launcher_default_affine_filter ? 1 : 0;
    if (cfg.assist_tools < 0)
        cfg.assist_tools = opts.assist_tools_enabled_by_default ? 1 : 0;
    if (cfg.assist_fast_forward_multiplier < 2 ||
        cfg.assist_fast_forward_multiplier > 10)
        cfg.assist_fast_forward_multiplier = std::clamp<int>(
            opts.assist_fast_forward_multiplier_default, 2, 10);
    SeamSolar solar;
    if (opts.has_solar_sensor) seam_solar_load(config_path, &solar);
    const bool saved_or_cli_skip =
#if defined(RECOMP_LAUNCHER_HAS_LAUNCH_OPTIONS)
        recomp_launcher_cli_should_skip(launcher_mode, cfg.skip_launcher) ||
        (skip_once && !force_launcher);
#else
        (skip_once || cfg.skip_launcher) && !force_launcher;
#endif
    std::vector<char*> save_argv;
    for (auto& arg : args) save_argv.push_back(arg.data());
    std::string save_override, save_error;
    if (!gbarecomp::resolve_native_save_override(static_cast<int>(save_argv.size()),
            save_argv.data(), opts, &save_override, &save_error)) {
        std::fprintf(stderr, "[gbarecomp:launcher] invalid save configuration: %s\n",
                     save_error.c_str());
        return 1;
    }
    // A compatibility decision needs a visible Play button even if the
    // player normally skips it. Keep their preference for later boots.
    const bool check_save = saved_or_cli_skip && opts.native_save_warning &&
        !opts.launcher_native_save_managed_externally &&
        (save_override.empty() || opts.mod_native_program_count ||
         opts.native_save_warning(save_override.c_str(), 0));
    if (saved_or_cli_skip && !check_save &&
        !(opts.launcher_enable_rom_patches && cfg.rom_patch_enabled)) {
        // Boot straight in, but still honor the persisted settings.
        seam_append_setting_args(args, cfg, opts);
        gbarecomp_launcher_skipped(opts, config_path, cfg);
        return 0;
    }

    // ---- seed the launcher: last pick (rom.cfg/bios.cfg) -> game.toml -------
    // so a first run (no sidecar yet) still prefills from the paths the game
    // already declares, instead of opening blank and forcing a re-browse.
    const std::string rom_cfg =
        state_path(opts.launcher_rom_cache_filename, "rom.cfg");
    const std::string bios_cfg =
        state_path(opts.launcher_bios_cache_filename, "bios.cfg");
    std::string seed_rom  = read_single_line(rom_cfg);
    std::string seed_bios = read_single_line(bios_cfg);
    auto normalize_cached_path =
        [](const std::string& value, const std::string& cache_path) {
            if (value.empty()) return std::string{};
            std::filesystem::path path(value);
            const bool network = gbarecomp_seam::is_network_input(value);
            if (!network && path.is_relative())
                path = std::filesystem::path(cache_path).parent_path() / path;
            std::error_code ec;
            if (!std::filesystem::exists(path, ec) || ec) return std::string{};
            if (network) return value;
            const std::filesystem::path absolute =
                std::filesystem::weakly_canonical(path, ec);
            return (ec ? path.lexically_normal() : absolute).string();
        };
    seed_rom = normalize_cached_path(seed_rom, rom_cfg);
    seed_bios = normalize_cached_path(seed_bios, bios_cfg);
    if ((seed_rom.empty() || seed_bios.empty()) &&
        opts.launcher_game_config && opts.launcher_game_config[0]) {
        // Packaged builds put game.toml beside the executable. Development
        // builds commonly keep it one directory above build/.
        std::string toml = opts.launcher_game_config;
        if (!std::filesystem::exists(toml)) {
            std::string alt = dir + "/" + toml;
            if (std::filesystem::exists(alt)) {
                toml = alt;
            } else {
                alt = (std::filesystem::path(dir).parent_path() / toml).string();
                if (std::filesystem::exists(alt)) toml = alt;
            }
        }
        if (std::filesystem::exists(toml)) {
            auto config_relative_path =
                [&toml](const std::string& value) -> std::string {
                    if (value.empty()) return {};
                    std::filesystem::path path(value);
                    if (path.is_relative())
                        path = std::filesystem::path(toml).parent_path() / path;
                    return path.lexically_normal().string();
                };
            if (seed_rom.empty())
                seed_rom = config_relative_path(
                    toml_path_value(toml, "rom", "path"));
            if (seed_bios.empty() && title_requires_bios)
                seed_bios = config_relative_path(
                    toml_path_value(toml, "bios", "path"));
        }
    }

    RecompLauncherCSettings ls;
    std::memset(&ls, 0, sizeof(ls));
    ls.output_method = 2;                 // launcher UI renders via OpenGL
    ls.window_scale  = cfg.scale;
    ls.fullscreen    = cfg.fullscreen;
    ls.linear_filter = cfg.linear_filter;
    ls.integer_scale = cfg.integer_scale;
#if defined(RECOMP_LAUNCHER_HAS_SCANLINES)
    ls.scanlines = cfg.scanlines;
    ls.scanline_strength_pct = cfg.scanline_strength;
#endif
    ls.widescreen    = cfg.widescreen;
    ls.adaptive_view = cfg.adaptive_view;
#if defined(RECOMP_LAUNCHER_HAS_NETPLAY_VIEW) && defined(RECOMP_UI_HAS_NETPLAY_HOST)
    if (opts.netplay) ls.netplay_view_index=gbarecomp_seam::netplay_view_index(
        opts.netplay->view_explicit ? opts.netplay->view : static_cast<gbarecomp::GbaNetplayView>(cfg.netplay_view),
        opts.netplay->view_policy);
#endif
    ls.enable_audio  = 1;
    ls.audio_freq    = cfg.audio_rate;    // Host output rate; SOUNDBIAS stays guest-owned.
    ls.volume        = cfg.volume;
    ls.player_src[0] = cfg.player_source;
#if defined(RECOMP_LAUNCHER_HAS_PLAYER_GAMEPAD_GUID)
    std::snprintf(ls.player_gamepad_guid[0],sizeof(ls.player_gamepad_guid[0]),"%s",cfg.player_guid.c_str());
#endif
    ls.skip_launcher = cfg.skip_launcher;
    bool solar_in_launcher = false;
    if (opts.has_solar_sensor) solar_in_launcher = push_solar_settings(ls, solar);
    ls.screen_kind   = cfg.screen_kind;
    ls.aspect_index  = cfg.aspect_index;
    ls.assist_tools = cfg.assist_tools;
    ls.assist_fast_forward_multiplier =
        cfg.assist_fast_forward_multiplier;
    gbarecomp_seam::seam_assist_to_launcher(cfg, ls);
    ls.rom_patch_enabled = cfg.rom_patch_enabled;
    std::snprintf(ls.rom_patch_path, sizeof(ls.rom_patch_path), "%s",
                  cfg.rom_patch_path.c_str());
    gbarecomp_seam::set_gyro_sensitivity(ls, cfg.gyro_sensitivity);
    gbarecomp_seam::set_presentation_filters(
        ls, cfg.sharp_filter != 0, cfg.affine_filter != 0);
    std::snprintf(ls.bios_path, sizeof(ls.bios_path), "%s", seed_bios.c_str());

    std::string rom_patch_cache_dir;
    if (opts.launcher_enable_rom_patches) {
        const std::filesystem::path cache =
            player_dir / "mods" / "rom-patches";
        std::error_code cache_error;
        std::filesystem::create_directories(cache, cache_error);
        if (!cache_error) rom_patch_cache_dir = cache.string();
        else std::fprintf(stderr,
                          "[gbarecomp:launcher] patch cache unavailable: %s\n",
                          cache_error.message().c_str());
    }

    RecompLauncherCGameInfo gi;
    std::memset(&gi, 0, sizeof(gi));
    launcher_profile_apply("gba", &gi);   // GBA identity + capability defaults
    gi.name = opts.builtin_game_name ? opts.builtin_game_name : "GBA cartridge";
    gi.region = opts.launcher_region;
    // SHA-1 is gbarecomp's real ROM identity gate — hand the launcher the
    // SAME fingerprint so its "verified" check agrees with the runtime (a
    // CRC32 is dump-specific and would reject other valid dumps). CRC32, when
    // present, stays informational only.
    const char* sha1_one[1];
    const char* launcher_source_sha1 = opts.launcher_source_rom_sha1
        ? opts.launcher_source_rom_sha1 : opts.builtin_rom_sha1;
    if (launcher_source_sha1 && launcher_source_sha1[0]) {
        sha1_one[0] = launcher_source_sha1;
        gi.known_sha1_hex = sha1_one;
        gi.num_known_sha1 = 1;
    }
#if defined(RECOMP_LAUNCHER_HAS_ROM_READER)
    if (opts.enable_rom_archives && gbarecomp::rom_archives_available()) {
        static const char* patterns[] = {"*.gba", "*.zip", "*.rar", "*.7z"};
        gi.rom_patterns = patterns;
        gi.num_rom_patterns = 4;
        gi.rom_filter_desc = "GBA ROM or ZIP, RAR, 7z archive";
        gi.rom_read = &gbarecomp_seam::read_launcher_rom;
        gi.rom_read_free = &gbarecomp_seam::free_launcher_rom;
        gi.rom_read_ctx = const_cast<char*>(launcher_source_sha1);
    }
#endif
    gi.widescreen_supported = opts.launcher_expose_widescreen &&
        opts.widescreen_view_width > 240 ? 1 : 0;
    set_has_solar_sensor(gi, opts.has_solar_sensor);
    gi.adaptive_view_supported = opts.launcher_expose_adaptive_view &&
        opts.resize_driven_view && opts.max_resize_view_width > 240 ? 1 : 0;
    gi.config_path = config_path.c_str();
#ifdef RECOMP_LAUNCHER_HAS_CAMERA_ZOOM
    gi.camera_zoom_feature = opts.camera_zoom_feature;
#endif
    gi.keybinds_path = keybinds_path.c_str();
    gbarecomp_seam::seam_assist_metadata(opts, gi);
    gi.boxart_path = opts.launcher_boxart;   // NULL => default assets/img/boxart.tga
    gi.bios_verify = &gbarecomp_seam::verify_retail_gba_bios;
    gi.rom_patch_supported =
        opts.launcher_enable_rom_patches && !rom_patch_cache_dir.empty();
    gi.rom_patch_note = opts.launcher_rom_patch_note;
    gi.rom_patch_cache_dir = rom_patch_cache_dir.c_str();
    gi.rom_patch_required_sha1 = opts.launcher_required_patch_sha1;
    gbarecomp_seam::set_has_gyro_controls(gi, opts.launcher_expose_gyro);
    gbarecomp_seam::set_presentation_filter_caps(
        gi, opts.launcher_expose_sharp_filter,
        opts.launcher_expose_affine_filter);
#if defined(GBARECOMP_ENABLE_MODS)
    gi.mods = mod_provider;
#endif
    if (opts.launcher_expose_widescreen && opts.launcher_num_aspects > 0 &&
        opts.launcher_aspect_labels) {
        // Multi-width extended view: game-supplied aspect cycle, tagged
        // EXPERIMENTAL (the snesrecomp/psxrecomp widescreen convention).
        gi.aspect_labels       = opts.launcher_aspect_labels;
        gi.num_aspect_labels   = opts.launcher_num_aspects;
        gi.aspect_experimental = 1;
        gi.widescreen_supported = 0;   // the cycle supersedes the bool toggle
    }
    // Save row: the explicit per-game save path when the game declares one,
    // else the runtime's <rom>.sav convention derived from the seeded ROM.
    std::string save_display;
    if (!save_override.empty()) {
        save_display = save_override;
    } else if (!seed_rom.empty()) {
        std::filesystem::path p(seed_rom);
        p.replace_extension(".sav");
        save_display = p.string();
    }
    if (!opts.launcher_native_save_managed_externally && !save_display.empty())
        gi.sram_path = save_display.c_str();
#if defined(RECOMP_LAUNCHER_HAS_NATIVE_SAVE_PATH_PROVIDER) && defined(GBARECOMP_ENABLE_MODS)
    NativeSaveContext native_save_context{&opts, mod_provider, save_override, {}};
    if (!opts.launcher_native_save_managed_externally &&
        opts.mod_native_program_count && mod_provider) {
        gi.native_save_path_ctx = &native_save_context;
        gi.native_save_path = &gbarecomp_seam::native_save_path;
    }
#endif
#if defined(RECOMP_LAUNCHER_HAS_NATIVE_SAVE_BYTES)
    gi.native_save_bytes = opts.launcher_native_save_managed_externally
        ? 0 : opts.launcher_native_save_bytes;
#if defined(RECOMP_LAUNCHER_HAS_NATIVE_SAVE_WARNING)
    gi.native_save_warning = opts.native_save_warning;
#endif
#endif

    std::string title = std::string(gi.name) + " \xE2\x80\x94 Launcher";
#if defined(RECOMP_UI_HAS_NETPLAY_HOST)
    try { gbarecomp_seam::configure_netplay(gi,opts,player_dir.string()); }
    catch (const std::exception& e) { std::fprintf(stderr,"netplay: %s\n",e.what()); return 1; }
#endif

    char picked_rom[1024] = {0};
    int rc = recomp_launcher_run_window(title.c_str(), &ls, &gi, dir.c_str(),
                                        seed_rom.c_str(),
                                        picked_rom, sizeof(picked_rom));
    if (rc != 0 && rc != 1) return 0; // unavailable: fall back to the asset picker
#if defined(RECOMP_UI_HAS_NETPLAY_HOST)
    if (rc == 0) {
#if defined(RECOMP_LAUNCHER_HAS_NETPLAY_VIEW)
    if (opts.netplay) {
        opts.netplay->view=gbarecomp_seam::netplay_view_at(ls.netplay_view_index,opts.netplay->view_policy);
        cfg.netplay_view=static_cast<int>(opts.netplay->view);
    }
#endif
    try { gbarecomp_seam::accept_netplay(ls.netplay_launch,opts); }
    catch (const std::exception& e) { std::fprintf(stderr,"netplay: %s\n",e.what()); return 1; }
    }
#endif

    // ---- persist + translate the committed settings -------------------------
    cfg.scale         = ls.window_scale > 0 ? ls.window_scale : cfg.scale;
    // ls.fullscreen is already tri-state (0 off / 1 borderless / 2 exclusive)
    // per recomp_launcher.h. Persist it as-is — collapsing to a bool here
    // would silently downgrade an exclusive-fullscreen commit to borderless
    // on every subsequent launch.
    cfg.fullscreen    = (ls.fullscreen >= 0 && ls.fullscreen <= 2) ? ls.fullscreen : 0;
    cfg.linear_filter = ls.linear_filter ? 1 : 0;
    cfg.integer_scale = ls.integer_scale ? 1 : 0;
#if defined(RECOMP_LAUNCHER_HAS_SCANLINES)
    cfg.scanlines = ls.scanlines ? 1 : 0;
    cfg.scanline_strength = std::clamp(ls.scanline_strength_pct, 0, 100);
#endif
    cfg.sharp_filter =
        gbarecomp_seam::get_sharp_filter(ls, cfg.sharp_filter != 0) ? 1 : 0;
    cfg.affine_filter =
        gbarecomp_seam::get_affine_filter(ls, cfg.affine_filter != 0) ? 1 : 0;
    cfg.screen_kind   = (ls.screen_kind >= 0 && ls.screen_kind <= 4)
                          ? ls.screen_kind : 0;
    cfg.volume        = ls.volume;
    if (ls.audio_freq >= 8000 && ls.audio_freq <= 96000)
        cfg.audio_rate = ls.audio_freq;
    cfg.player_source=std::clamp(ls.player_src[0],0,2);
#if defined(RECOMP_LAUNCHER_HAS_PLAYER_GAMEPAD_GUID)
    cfg.player_guid=ls.player_gamepad_guid[0];
#endif
    cfg.skip_launcher = ls.skip_launcher ? 1 : 0;
    cfg.widescreen    = ls.widescreen ? 1 : 0;
    cfg.adaptive_view = ls.adaptive_view ? 1 : 0;
    cfg.aspect_index  = (opts.launcher_num_aspects > 0 &&
                         ls.aspect_index >= 0 &&
                         ls.aspect_index < opts.launcher_num_aspects)
                          ? ls.aspect_index : 0;
    cfg.gyro_sensitivity =
        std::clamp(gbarecomp_seam::get_gyro_sensitivity(
                       ls, cfg.gyro_sensitivity),
                   0.25f, 4.00f);
    cfg.assist_tools = ls.assist_tools ? 1 : 0;
    cfg.assist_fast_forward_multiplier = std::clamp(
        ls.assist_fast_forward_multiplier, 2, 10);
    gbarecomp_seam::seam_assist_from_launcher(ls, cfg);
    cfg.rom_patch_enabled = ls.rom_patch_enabled ? 1 : 0;
    cfg.rom_patch_path = ls.rom_patch_path;
    seam_config_save(config_path, cfg);
    // Only rewrite [Solar] when this recomp-ui pin actually surfaced the panel;
    // otherwise the values never round-tripped through it and writing them back
    // would just churn the file the game owns.
    if (solar_in_launcher && pull_solar_settings(ls, &solar))
        seam_solar_save(config_path, solar);

    // Closing the launcher still commits its settings. Save before returning
    // so a player need not start a game just to retain an audio/display edit.
    if (!title_requires_bios && !ls.bios_path[0] && !seed_bios.empty()) {
        // Clearing an optional BIOS keeps the next launch on native services.
        std::ofstream clear_bios(bios_cfg, std::ios::trunc);
    }
    if (rc == 1) return 1;

    if (picked_rom[0]) {
        args.push_back("--rom");
        args.push_back(picked_rom);
        if (ls.rom_patch_enabled && ls.rom_patch_sha1[0]) {
            args.push_back("--rom-sha1");
            args.push_back(ls.rom_patch_sha1);
            if (ls.rom_patch_crc32[0]) {
                args.push_back("--rom-crc32");
                args.push_back(ls.rom_patch_crc32);
            }
        }
        // Persist the pick NOW (not only after a successful boot) so the next
        // launch prefills instead of re-prompting — the whole point of the
        // launcher remembering. Mirrors the runtime asset picker's cache.
        write_single_line(rom_cfg,
            ls.rom_patch_source_path[0]
                ? ls.rom_patch_source_path : picked_rom);
    }
    if (ls.bios_path[0]) {
        args.push_back("--bios");
        args.push_back(ls.bios_path);
        write_single_line(bios_cfg, ls.bios_path);
    } else if (!title_requires_bios) {
        args.push_back("--bios");
        args.emplace_back();
    }
    seam_append_setting_args(args, cfg, opts);
    return 0;
}

#endif  // RECOMP_LAUNCHER

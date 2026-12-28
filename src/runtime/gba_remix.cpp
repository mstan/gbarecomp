/* SPDX-License-Identifier: MIT
 * gbarecomp desktop host adapter for the versioned 2D remix plugin ABI (recomp_remix_abi.h).
 *
 * Loads an optional dynamic plugin via dlopen / LoadLibraryA when configured via
 * RECOMP_REMIX_LIB=/path/to/plugin (or a colocated default plugin when enabled).
 * Zero compile-time dependency on any remix implementation: when inactive,
 * every hook reduces to a single null-pointer check.
 */
#include "gba_remix.h"

#include "gba_ppu.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

constexpr uint8_t kMaxSpriteDim = 64u;
constexpr uint8_t kSpriteWH[3][4][2] = {
    {{8, 8}, {16, 16}, {32, 32}, {64, 64}},   // Square
    {{16, 8}, {32, 8}, {32, 16}, {64, 32}},   // Horizontal
    {{8, 16}, {8, 32}, {16, 32}, {32, 64}},   // Vertical
};

void* g_remix_dl = nullptr;
RrmxPluginV1 g_remix_plugin{};
uint32_t g_remix_plugin_size = 0;
bool g_remix_plugin_loaded = false;
RrmxAbiContext* g_remix_ctx = nullptr;
bool g_remix_netplay_active = false;
char g_remix_game_id[128] = {};
char g_remix_display_name[128] = {};

gba::GbaPpu::LayerTapTarget g_tap_target{};
std::vector<uint32_t> g_work_layer_buf[5];
std::vector<uint32_t> g_latched_layer_buf[5];
std::vector<uint32_t> g_far_bg_composite;
std::vector<uint32_t> g_frame_argb;
std::vector<uint8_t> g_hd_rgb;
std::vector<uint32_t> g_sprite_pix_pool;

inline uint16_t load_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t gba_bgr555_to_argb(uint16_t bgr) {
    uint32_t r = static_cast<uint32_t>(bgr & 0x1Fu);
    uint32_t g = static_cast<uint32_t>((bgr >> 5) & 0x1Fu);
    uint32_t b = static_cast<uint32_t>((bgr >> 10) & 0x1Fu);
    r = (r << 3) | (r >> 2);
    g = (g << 3) | (g >> 2);
    b = (b << 3) | (b >> 2);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

bool file_exists(const char* path) {
    if (!path || !path[0]) return false;
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

bool resolve_plugin_lib(char* out_path, size_t cap) {
    const char* env_lib = std::getenv("RECOMP_REMIX_LIB");
    if (env_lib && env_lib[0]) {
        std::snprintf(out_path, cap, "%s", env_lib);
        return true;
    }
#if defined(_WIN32)
    static const char* kDefaultNames[] = {"recomp_remix_plugin.dll", "plugins\\recomp_remix_plugin.dll"};
#elif defined(__APPLE__)
    static const char* kDefaultNames[] = {"librecomp_remix_plugin.dylib", "plugins/librecomp_remix_plugin.dylib"};
#else
    static const char* kDefaultNames[] = {"librecomp_remix_plugin.so", "plugins/librecomp_remix_plugin.so"};
#endif
    for (const char* name : kDefaultNames) {
        if (file_exists(name)) {
            std::snprintf(out_path, cap, "%s", name);
            return true;
        }
    }
    return false;
}

bool resolve_config_path(char* out_path, size_t cap) {
    const char* env_cfg = std::getenv("RECOMP_REMIX_CONFIG");
    if (env_cfg && env_cfg[0]) {
        std::snprintf(out_path, cap, "%s", env_cfg);
        return true;
    }
    if (!g_remix_game_id[0]) return false;
    static const char* kExts[] = {".remix.json"};
    static const char* kPrefixes[] = {"plugins/", "mods/visual-remix/", ""};
    char candidate[512];
    for (const char* prefix : kPrefixes) {
        for (const char* ext : kExts) {
            std::snprintf(candidate, sizeof(candidate), "%s%s%s", prefix, g_remix_game_id, ext);
            if (file_exists(candidate)) {
                std::snprintf(out_path, cap, "%s", candidate);
                return true;
            }
        }
    }
    return false;
}

bool should_enable(bool explicit_enable) {
    const char* en = std::getenv("RECOMP_REMIX_ENABLED");
    if (en && en[0]) return en[0] != '0';
    const char* env_lib = std::getenv("RECOMP_REMIX_LIB");
    if (env_lib && env_lib[0]) return true;
    return explicit_enable;
}

bool load_plugin(void) {
    if (g_remix_plugin_loaded) return true;
    char lib_path[1024];
    if (!resolve_plugin_lib(lib_path, sizeof(lib_path))) return false;

    std::memset(&g_remix_plugin, 0, sizeof(g_remix_plugin));
    g_remix_plugin.struct_size = static_cast<uint32_t>(sizeof(g_remix_plugin));
    RrmxAbiGetV1Fn get_fn = nullptr;
#if defined(_WIN32)
    HMODULE mod = LoadLibraryA(lib_path);
    if (!mod) {
        std::fprintf(stderr, "[gba_remix] LoadLibraryA failed for '%s'\n", lib_path);
        return false;
    }
    get_fn = reinterpret_cast<RrmxAbiGetV1Fn>(reinterpret_cast<void*>(GetProcAddress(mod, RRMX_ABI_ENTRYPOINT_NAME)));
    g_remix_dl = reinterpret_cast<void*>(mod);
#else
    void* mod = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
    if (!mod) {
        std::fprintf(stderr, "[gba_remix] dlopen failed for '%s': %s\n", lib_path, dlerror());
        return false;
    }
    *reinterpret_cast<void**>(&get_fn) = dlsym(mod, RRMX_ABI_ENTRYPOINT_NAME);
    g_remix_dl = mod;
#endif
    if (!get_fn || !get_fn(&g_remix_plugin) ||
        g_remix_plugin.struct_size < RRMX_PLUGIN_V1_MIN_SIZE ||
        g_remix_plugin.abi_version != RRMX_ABI_VERSION ||
        (g_remix_plugin.supported_modes & RRMX_ABI_MODE_2D) == 0) {
        std::fprintf(stderr, "[gba_remix] invalid or incompatible remix plugin '%s'\n", lib_path);
#if defined(_WIN32)
        FreeLibrary(reinterpret_cast<HMODULE>(g_remix_dl));
#else
        dlclose(g_remix_dl);
#endif
        g_remix_dl = nullptr;
        std::memset(&g_remix_plugin, 0, sizeof(g_remix_plugin));
        g_remix_plugin_size = 0;
        return false;
    }
    g_remix_plugin_size = g_remix_plugin.struct_size;
    g_remix_plugin_loaded = true;
    return true;
}

void ensure_tap_buffers(gba::GbaPpu* ppu) {
    if (!ppu) return;
    const uint32_t w = ppu->render_width();
    const uint32_t h = ppu->render_height();
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (w == 0 || h == 0) return;

    if (g_tap_target.width != w || g_tap_target.height != h || !g_tap_target.work_layers[0]) {
        g_tap_target.width = w;
        g_tap_target.height = h;
        g_tap_target.has_latched = false;
        for (int i = 0; i < 5; ++i) {
            g_work_layer_buf[i].assign(n, 0u);
            g_latched_layer_buf[i].assign(n, 0u);
            g_tap_target.work_layers[i] = g_work_layer_buf[i].data();
            g_tap_target.latched_layers[i] = g_latched_layer_buf[i].data();
        }
    }
    ppu->set_layer_tap_target(&g_tap_target);
}

void submit_oam_sprites(int fb_w, int fb_h) {
    if (!g_remix_ctx || !g_remix_plugin.submit_sprites_2d || !g_tap_target.has_latched) return;

    const uint16_t dispcnt = g_tap_target.latched_dispcnt;
    if ((dispcnt & 0x1000u) == 0) {
        g_remix_plugin.submit_sprites_2d(g_remix_ctx, nullptr, 0);
        return;
    }

    const uint32_t bg_mode = dispcnt & 0x07u;
    const bool obj_1d = (dispcnt & 0x0040u) != 0;
    const uint8_t* oam = g_tap_target.latched_oam;
    const uint8_t* obj_pal = g_tap_target.latched_pal + 0x200u;
    const uint8_t* obj_vram = g_tap_target.latched_obj_vram;
    const int ox = static_cast<int>(g_tap_target.latched_extra_left);
    const int oy = static_cast<int>(g_tap_target.latched_extra_top);

    const size_t sprite_stride = static_cast<size_t>(kMaxSpriteDim) * kMaxSpriteDim;
    if (g_sprite_pix_pool.size() < static_cast<size_t>(RRMX_ABI_MAX_SPRITES) * sprite_stride) {
        g_sprite_pix_pool.assign(static_cast<size_t>(RRMX_ABI_MAX_SPRITES) * sprite_stride, 0u);
    }

    RrmxAbiSprite2D out_sprites[RRMX_ABI_MAX_SPRITES];
    size_t out_count = 0;

    for (int idx = 0; idx < 128 && out_count < RRMX_ABI_MAX_SPRITES; ++idx) {
        const uint8_t* entry = oam + idx * 8;
        const uint16_t attr0 = load_u16_le(entry + 0);
        const uint16_t attr1 = load_u16_le(entry + 2);
        const uint16_t attr2 = load_u16_le(entry + 4);

        const bool affine = (attr0 & 0x0100u) != 0;
        const bool disable_or_double = (attr0 & 0x0200u) != 0;
        if (!affine && disable_or_double) continue;

        const uint32_t obj_mode = (attr0 >> 10) & 0x3u;
        if (obj_mode >= 2u) continue;  // 2 = OBJ window stencil, 3 = prohibited

        const uint32_t shape = (attr0 >> 14) & 0x3u;
        if (shape >= 3u) continue;
        const uint32_t size = (attr1 >> 14) & 0x3u;
        const uint8_t sw = kSpriteWH[shape][size][0];
        const uint8_t sh = kSpriteWH[shape][size][1];

        const uint16_t tile_num = static_cast<uint16_t>(attr2 & 0x3FFu);
        if (bg_mode >= 3u && tile_num < 512u) continue;

        int sy = static_cast<int>(attr0 & 0xFFu);
        if (sy >= 160) sy -= 256;
        int sx = static_cast<int>(attr1 & 0x1FFu);
        if (sx & 0x100) sx -= 0x200;

        bool is_hud = false;
        if (ox > 0 || oy > 0) {
            int custom_x = sx;
            if (gba::g_ws_obj_attr_x_provider) {
                int kind = gba::g_ws_obj_attr_x_provider(idx, attr0, attr1, attr2, &custom_x);
                if (kind != 0) {
                    sx = custom_x;
                    if (kind == gba::kWsObjScreenSpace) is_hud = true;
                }
            } else if (gba::g_ws_obj_x_provider && gba::g_ws_obj_x_provider(sx, &custom_x) != 0) {
                sx = custom_x;
            }
            int custom_y = sy;
            if (gba::g_ws_obj_attr_y_provider &&
                gba::g_ws_obj_attr_y_provider(idx, attr0, attr1, attr2, &custom_y) != 0) {
                sy = custom_y;
            }
        }

        const int draw_x = sx + ox;
        const int draw_y = sy + oy;
        const int eff_w = (affine && disable_or_double) ? sw * 2 : sw;
        const int eff_h = (affine && disable_or_double) ? sh * 2 : sh;
        if (draw_x + eff_w <= 0 || draw_x >= fb_w || draw_y + eff_h <= 0 || draw_y >= fb_h) {
            continue;
        }

        const bool color256 = (attr0 & 0x2000u) != 0;
        const uint8_t pal_bank = color256 ? 0u : static_cast<uint8_t>((attr2 >> 12) & 0xFu);
        const uint8_t prio = static_cast<uint8_t>((attr2 >> 10) & 0x3u);
        const bool hflip = !affine && ((attr1 & 0x1000u) != 0);
        const bool vflip = !affine && ((attr1 & 0x2000u) != 0);

        const uint8_t cap_w = sw > kMaxSpriteDim ? kMaxSpriteDim : sw;
        const uint8_t cap_h = sh > kMaxSpriteDim ? kMaxSpriteDim : sh;
        const int tiles_w = sw / 8;
        uint32_t* dst_px = g_sprite_pix_pool.data() + out_count * sprite_stride;

        // Canonical unflipped FNV-1a hash so mirrored sprite instances share an identical hash64.
        uint64_t hash = 14695981039346656037ULL;
        hash ^= static_cast<uint64_t>(tile_num);
        hash *= 1099511628211ULL;
        hash ^= static_cast<uint64_t>(pal_bank);
        hash *= 1099511628211ULL;
        hash ^= static_cast<uint64_t>(cap_w);
        hash *= 1099511628211ULL;
        hash ^= static_cast<uint64_t>(cap_h);
        hash *= 1099511628211ULL;

        int opaque_count = 0;
        for (int src_y = 0; src_y < static_cast<int>(cap_h); ++src_y) {
            const int dst_y = vflip ? (static_cast<int>(cap_h) - 1 - src_y) : src_y;
            const int ty = src_y >> 3;
            const int py = src_y & 7;
            for (int src_x = 0; src_x < static_cast<int>(cap_w); ++src_x) {
                const int dst_x = hflip ? (static_cast<int>(cap_w) - 1 - src_x) : src_x;
                const int tx = src_x >> 3;
                const int px = src_x & 7;

                uint32_t this_tile;
                if (obj_1d) {
                    this_tile = tile_num + static_cast<uint32_t>(ty * tiles_w + tx) * (color256 ? 2u : 1u);
                } else {
                    const uint32_t base_tile = color256 ? (tile_num & ~1u) : tile_num;
                    this_tile = base_tile + static_cast<uint32_t>(ty) * 32u +
                                static_cast<uint32_t>(tx) * (color256 ? 2u : 1u);
                }
                const uint32_t tile_off = (this_tile & 0x3FFu) * 32u;

                uint8_t pal_index = 0;
                if (color256) {
                    const uint32_t off = tile_off + static_cast<uint32_t>(py) * 8u + static_cast<uint32_t>(px);
                    if (off < 32768u) pal_index = obj_vram[off];
                } else {
                    const uint32_t off = tile_off + static_cast<uint32_t>(py) * 4u + static_cast<uint32_t>(px >> 1);
                    if (off < 32768u) {
                        const uint8_t b = obj_vram[off];
                        const uint8_t nib = (px & 1) ? (b >> 4) : (b & 0x0Fu);
                        if (nib != 0) pal_index = static_cast<uint8_t>(nib | (pal_bank << 4));
                    }
                }

                uint32_t argb = 0;
                if (pal_index != 0) {
                    argb = gba_bgr555_to_argb(load_u16_le(obj_pal + static_cast<size_t>(pal_index) * 2u));
                    ++opaque_count;
                }
                dst_px[static_cast<size_t>(dst_y) * cap_w + static_cast<size_t>(dst_x)] = argb;
                hash ^= static_cast<uint64_t>(pal_index + 1u);
                hash *= 1099511628211ULL;
            }
        }
        if (opaque_count == 0) continue;

        RrmxAbiSprite2D* sp = &out_sprites[out_count++];
        std::memset(sp, 0, sizeof(*sp));
        sp->struct_size = static_cast<uint32_t>(sizeof(*sp));
        sp->tile_id = tile_num;
        sp->palette_id = pal_bank;
        sp->priority = prio;
        sp->x = static_cast<int16_t>(draw_x + (eff_w - sw) / 2);
        sp->y = static_cast<int16_t>(draw_y + (eff_h - sh) / 2);
        sp->w = cap_w;
        sp->h = cap_h;
        sp->hflip = hflip;
        sp->vflip = vflip;
        sp->is_hud = is_hud;
        sp->hash64 = hash;
        sp->pixels_argb = dst_px;
    }

    g_remix_plugin.submit_sprites_2d(g_remix_ctx, out_sprites, out_count);
}

void submit_ppu_layers(int fb_w, int fb_h) {
    if (!g_remix_ctx || !g_remix_plugin.submit_layers_2d || !g_tap_target.has_latched) return;
    if (static_cast<int>(g_tap_target.latched_width) != fb_w ||
        static_cast<int>(g_tap_target.latched_height) != fb_h) {
        g_remix_plugin.submit_layers_2d(g_remix_ctx, nullptr, 0);
        return;
    }

    const size_t n = static_cast<size_t>(fb_w) * static_cast<size_t>(fb_h);
    const uint16_t dispcnt = g_tap_target.latched_dispcnt;
    const uint32_t bg_mode = dispcnt & 0x07u;

    struct ActiveBg {
        int bg;
        int key;
        size_t opaque;
    };
    ActiveBg active[4];
    int active_count = 0;

    for (int bg = 0; bg < 4; ++bg) {
        const bool mode_ok = bg_mode == 0 ||
            (bg_mode == 1 && bg <= 2) ||
            (bg_mode == 2 && bg >= 2) ||
            (bg_mode >= 3 && bg_mode <= 5 && bg == 2);
        if (!mode_ok || (dispcnt & (0x0100u << bg)) == 0) continue;
        const uint32_t* px = g_tap_target.latched_layers[bg];
        if (!px) continue;
        size_t opq = 0;
        for (size_t i = 0; i < n; ++i) {
            if ((px[i] >> 24) != 0) ++opq;
        }
        if (opq == 0) continue;
        const int prio = static_cast<int>(g_tap_target.latched_bgcnt[bg] & 3u);
        active[active_count++] = {bg, prio * 4 + bg, opq};
    }

    std::sort(active, active + active_count, [](const ActiveBg& a, const ActiveBg& b) {
        return a.key < b.key;
    });

    // Classify hardware-ordered BGs into ABI semantic depth planes:
    //   layer_id 2 (z_plane 4) = sparse frontmost HUD overlay (priority 0, <30% coverage)
    //   layer_id 0 (z_plane 2) = near/main playfield BG (normal-mapped, AO caster)
    //   layer_id 1 (z_plane 0) = far/lower BG stack (receives AO, mist, far darkness)
    //   layer_id 4 (z_plane 3) = OBJ sprite layer
    int hud_bg = -1;
    int start_idx = 0;
    if (active_count >= 2 && (g_tap_target.latched_bgcnt[active[0].bg] & 3u) == 0 &&
        active[0].opaque * 100u < n * 30u) {
        hud_bg = active[0].bg;
        start_idx = 1;
    }

    int near_bg = (start_idx < active_count) ? active[start_idx].bg : -1;
    int far_count = active_count - (start_idx + 1);
    const uint32_t* far_ptr = nullptr;
    int far_bg_meta = -1;
    if (far_count == 1) {
        far_bg_meta = active[start_idx + 1].bg;
        far_ptr = g_tap_target.latched_layers[far_bg_meta];
    } else if (far_count >= 2) {
        far_bg_meta = active[start_idx + 1].bg;
        g_far_bg_composite.assign(n, 0u);
        // Composite deeper BGs back-to-front into a single far-plane buffer.
        for (int k = active_count - 1; k >= start_idx + 1; --k) {
            const uint32_t* src = g_tap_target.latched_layers[active[k].bg];
            for (size_t i = 0; i < n; ++i) {
                if ((src[i] >> 24) != 0) g_far_bg_composite[i] = src[i];
            }
        }
        far_ptr = g_far_bg_composite.data();
    }

    RrmxAbiLayer2D layers[RRMX_ABI_MAX_LAYERS];
    size_t count = 0;
    auto push_layer = [&](uint8_t layer_id, uint8_t z_plane, int scroll_bg, const uint32_t* px) {
        if (!px || count >= RRMX_ABI_MAX_LAYERS) return;
        RrmxAbiLayer2D* li = &layers[count++];
        std::memset(li, 0, sizeof(*li));
        li->struct_size = static_cast<uint32_t>(sizeof(*li));
        li->layer_id = layer_id;
        li->z_plane = z_plane;
        if (scroll_bg >= 0 && scroll_bg < 4) {
            li->scroll_x = g_tap_target.latched_hofs[scroll_bg];
            li->scroll_y = g_tap_target.latched_vofs[scroll_bg];
        }
        li->width = fb_w;
        li->height = fb_h;
        li->stride_pixels = static_cast<size_t>(fb_w);
        li->pixels_argb = px;
    };

    if (near_bg >= 0) push_layer(0, 2, near_bg, g_tap_target.latched_layers[near_bg]);
    if (far_ptr) push_layer(1, 0, far_bg_meta, far_ptr);
    if (hud_bg >= 0) push_layer(2, 4, hud_bg, g_tap_target.latched_layers[hud_bg]);
    push_layer(4, 3, -1, g_tap_target.latched_layers[4]);

    g_remix_plugin.submit_layers_2d(g_remix_ctx, layers, count);
}

}  // namespace

extern "C" {

void gba_remix_init(const char* game_id, const char* display_name, bool enabled) {
    std::snprintf(g_remix_game_id, sizeof(g_remix_game_id), "%s", game_id ? game_id : "");
    std::snprintf(g_remix_display_name, sizeof(g_remix_display_name), "%s",
                  display_name ? display_name : "");
    if (g_remix_ctx || !should_enable(enabled)) return;
    if (!load_plugin() || !g_remix_plugin.create_from_env) return;

    RrmxAbiConfig cfg{};
    cfg.struct_size = static_cast<uint32_t>(sizeof(cfg));
    cfg.abi_version = RRMX_ABI_VERSION;
    cfg.mode = RRMX_ABI_MODE_2D;
    cfg.engine = "gbarecomp";
    cfg.platform = "gba";
    cfg.game_id = g_remix_game_id[0] ? g_remix_game_id : nullptr;
    cfg.display_name = g_remix_display_name[0] ? g_remix_display_name : nullptr;
    char resolved_cfg[1024];
    cfg.config_path = resolve_config_path(resolved_cfg, sizeof(resolved_cfg)) ? resolved_cfg : nullptr;
    cfg.allow_dev_control = false;
    cfg.port = 0;
    cfg.endpoint_file = nullptr;

    g_remix_ctx = g_remix_plugin.create_from_env(&cfg);
    if (g_remix_ctx && g_remix_netplay_active &&
        g_remix_plugin_size >=
            offsetof(RrmxPluginV1, set_netplay_active) + sizeof(g_remix_plugin.set_netplay_active) &&
        g_remix_plugin.set_netplay_active) {
        g_remix_plugin.set_netplay_active(g_remix_ctx, true);
    }
}

bool gba_remix_is_active(void) { return g_remix_ctx != nullptr; }

void gba_remix_poll(bool* paused_io) {
    if (!g_remix_ctx || !g_remix_plugin.poll) return;
    if (g_remix_netplay_active) {
        bool ignored = false;
        g_remix_plugin.poll(g_remix_ctx, &ignored);
        return;
    }
    g_remix_plugin.poll(g_remix_ctx, paused_io);
}

void gba_remix_set_netplay(bool active) {
    const bool changed = (g_remix_netplay_active != active);
    g_remix_netplay_active = active;
    if (changed && g_remix_ctx &&
        g_remix_plugin_size >=
            offsetof(RrmxPluginV1, set_netplay_active) + sizeof(g_remix_plugin.set_netplay_active) &&
        g_remix_plugin.set_netplay_active) {
        g_remix_plugin.set_netplay_active(g_remix_ctx, active);
    }
}

void gba_remix_shutdown_plugin(void) {
    if (g_remix_ctx && g_remix_plugin.destroy) {
        g_remix_plugin.destroy(g_remix_ctx);
    }
    g_remix_ctx = nullptr;
    if (g_remix_dl) {
#if defined(_WIN32)
        FreeLibrary(reinterpret_cast<HMODULE>(g_remix_dl));
#else
        dlclose(g_remix_dl);
#endif
        g_remix_dl = nullptr;
    }
    g_remix_plugin_loaded = false;
    g_remix_plugin_size = 0;
    std::memset(&g_remix_plugin, 0, sizeof(g_remix_plugin));
    for (int i = 0; i < 5; ++i) {
        g_work_layer_buf[i].clear();
        g_latched_layer_buf[i].clear();
        g_tap_target.work_layers[i] = nullptr;
        g_tap_target.latched_layers[i] = nullptr;
    }
    g_tap_target.width = 0;
    g_tap_target.height = 0;
    g_tap_target.has_latched = false;
    g_far_bg_composite.clear();
    g_frame_argb.clear();
    g_hd_rgb.clear();
    g_sprite_pix_pool.clear();
}

}  // extern "C"

namespace gbarecomp {

void gba_remix_prepare_frame(gba::GbaPpu* ppu) {
    if (!g_remix_ctx || !ppu) return;
    ensure_tap_buffers(ppu);
}

void gba_remix_on_frame(const gba::GbaPpu& /*ppu*/, const uint8_t* rgb888, int width, int height) {
    if (!g_remix_ctx || !rgb888 || width <= 0 || height <= 0 || !g_remix_plugin.on_frame_argb) return;
    const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (g_frame_argb.size() < n) g_frame_argb.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const size_t s = i * 3u;
        g_frame_argb[i] = 0xFF000000u |
                          (static_cast<uint32_t>(rgb888[s + 0]) << 16) |
                          (static_cast<uint32_t>(rgb888[s + 1]) << 8) |
                          static_cast<uint32_t>(rgb888[s + 2]);
    }
    submit_oam_sprites(width, height);
    submit_ppu_layers(width, height);
    g_remix_plugin.on_frame_argb(g_remix_ctx, g_frame_argb.data(), static_cast<size_t>(width),
                                 width, height);
}

bool gba_remix_get_hd_frame_rgb888(const uint8_t** out_rgb, int* out_width, int* out_height) {
    if (!g_remix_ctx || !g_remix_plugin.get_hd_frame_argb || !out_rgb || !out_width || !out_height) {
        return false;
    }
    const uint32_t* argb = nullptr;
    int w = 0, h = 0;
    if (!g_remix_plugin.get_hd_frame_argb(g_remix_ctx, &argb, &w, &h, nullptr) ||
        !argb || w <= 0 || h <= 0) {
        return false;
    }
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (g_hd_rgb.size() < n * 3u) g_hd_rgb.resize(n * 3u);
    uint8_t* dst = g_hd_rgb.data();
    for (size_t i = 0; i < n; ++i) {
        const uint32_t c = argb[i];
        dst[i * 3u + 0] = static_cast<uint8_t>((c >> 16) & 0xFFu);
        dst[i * 3u + 1] = static_cast<uint8_t>((c >> 8) & 0xFFu);
        dst[i * 3u + 2] = static_cast<uint8_t>(c & 0xFFu);
    }
    *out_rgb = g_hd_rgb.data();
    *out_width = w;
    *out_height = h;
    return true;
}

void gba_remix_shutdown(gba::GbaPpu* ppu) {
    if (ppu) ppu->set_layer_tap_target(nullptr);
    gba_remix_shutdown_plugin();
}

}  // namespace gbarecomp

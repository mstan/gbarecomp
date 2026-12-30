// gba_remix.cpp -- optional Visual Remix presentation adapter.
//
// Hard rules enforced here:
//   - No dlopen / LoadLibrary, no plugin search path, no environment variable.
//   - Activated strictly by an enabled data-only .gbamod package through the
//     mod runtime (gba_mod_committed_plugin_package).
//   - Presentation only, read-only inputs. The PPU is observed through its own
//     PresentationObserver seam; nothing here writes guest memory, advances a
//     device, or is serialized.
//   - With no remix package enabled: no probe, no log line, no observer, and
//     process() returns on one null check.
#include "gba_remix.h"

#include "gba_color.h"
#include "gba_ppu.h"
#include "recomp_remix_api.h"

#if defined(GBARECOMP_ENABLE_MODS)
#include "mod_runtime.h"
#endif

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

static_assert(RECOMP_REMIX_API_VERSION_MAJOR == 1u && RECOMP_REMIX_API_VERSION_MINOR == 0u,
              "gba_remix.cpp requires recomp-remix-api v1.0.x");

namespace gbarecomp::remix {
namespace {

constexpr unsigned kWidth = gba::GbaPpu::kScreenWidth;    // 240
constexpr unsigned kHeight = gba::GbaPpu::kScreenHeight;  // 160
constexpr unsigned kLayers = 5;      // BG0..BG3, OBJ
constexpr std::size_t kVramBytes = 96u * 1024u;
constexpr char kLossNotice[] = "Visual Remix disabled after GPU device loss.";

std::uint16_t load16(const std::uint8_t* p) {
    return std::uint16_t(p[0] | (p[1] << 8));
}
std::uint32_t argb_of(std::uint16_t bgr555) {
    std::uint8_t rgb[3];
    gba::color::to_rgb888(bgr555, rgb);
    return 0xff000000u | std::uint32_t(rgb[0]) << 16 | std::uint32_t(rgb[1]) << 8 | rgb[2];
}

struct Sprite {
    std::uint16_t tile = 0;
    std::uint8_t palette = 0, priority = 0, w = 0, h = 0;
    std::int16_t x = 0, y = 0;
    bool hflip = false, vflip = false;
    std::uint64_t hash = 0;
    std::size_t pixels = 0;  // index into Capture::sprite_pixels, in sprites
};

// What the picture latched at one VBlank was made of. Always the native
// 240x160 picture; anything else is presented as a plain frame.
struct Capture {
    bool sprites_valid = false;
    bool layers_valid = false;
    std::vector<Sprite> sprites;
    std::vector<std::uint32_t> sprite_pixels;
    std::array<std::vector<std::uint32_t>, kLayers> layers;
    std::array<std::int16_t, 4> scroll_x{}, scroll_y{};
    std::array<std::uint8_t, kLayers> z_plane{};
};

// OBJ size table: [shape][size] -> width, height.
constexpr std::uint8_t kObjWH[3][4][2] = {
    {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
    {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
    {{8, 16}, {8, 32}, {16, 32}, {32, 64}},
};

// List the regular (non-affine) sprites the PPU draws from this OAM, with the
// same decode rules as the renderer's OBJ pass in gba_ppu.cpp.
void capture_sprites(Capture& out, std::uint16_t dispcnt, const std::uint8_t* vram,
                     const std::uint8_t* oam, const std::uint8_t* pal) {
    out.sprites.clear();
    out.sprite_pixels.clear();
    out.sprites_valid = true;
    if ((dispcnt & 0x1000u) == 0 || (dispcnt & 0x0080u) != 0) return;  // OBJ off or forced blank
    const unsigned bg_mode = dispcnt & 7u;
    const bool one_dimensional = (dispcnt & 0x0040u) != 0;
    const std::uint8_t* obj_pal = pal + 0x200;
    for (unsigned index = 0; index < 128 && out.sprites.size() < RECOMP_REMIX_MAX_SPRITES; ++index) {
        const std::uint8_t* entry = oam + index * 8;
        const std::uint16_t attr0 = load16(entry), attr1 = load16(entry + 2), attr2 = load16(entry + 4);
        // Affine sprites have no flip or fixed texel grid; they stay part of
        // the frame and of the OBJ layer.
        if (attr0 & 0x0300u) continue;
        const unsigned mode = (attr0 >> 10) & 3u;
        if (mode >= 2) continue;  // OBJ window or prohibited
        const unsigned shape = (attr0 >> 14) & 3u;
        if (shape >= 3) continue;
        const unsigned size = (attr1 >> 14) & 3u;
        const int w = kObjWH[shape][size][0], h = kObjWH[shape][size][1];
        int y = attr0 & 0xff, x = attr1 & 0x1ff;
        if (y >= int(kHeight)) y -= 256;
        if (x & 0x100) x -= 0x200;
        if (x + w <= 0 || x >= int(kWidth) || y + h <= 0 || y >= int(kHeight)) continue;
        const bool color256 = (attr0 & 0x2000u) != 0;
        const std::uint32_t tile = attr2 & 0x3ffu;
        if (bg_mode >= 3 && tile < 512u) continue;
        const unsigned bank = (attr2 >> 12) & 15u;
        const bool hflip = (attr1 & 0x1000u) != 0, vflip = (attr1 & 0x2000u) != 0;

        const std::size_t first = out.sprite_pixels.size();
        out.sprite_pixels.resize(first + std::size_t(w) * h);
        std::uint32_t* dst = out.sprite_pixels.data() + first;
        // Pixel-only FNV-1a over the unflipped picture, per recomp_remix_api.h.
        std::uint64_t hash = 14695981039346656037ull;
        hash = (hash ^ std::uint64_t(w)) * 1099511628211ull;
        hash = (hash ^ std::uint64_t(h)) * 1099511628211ull;
        bool any = false;
        for (int ty = 0; ty < h; ++ty) {
            for (int tx = 0; tx < w; ++tx) {
                const std::uint32_t cell = one_dimensional
                    ? std::uint32_t((ty >> 3) * (w / 8) + (tx >> 3)) * (color256 ? 2u : 1u)
                    : std::uint32_t(ty >> 3) * 32u + std::uint32_t(tx >> 3) * (color256 ? 2u : 1u);
                const std::uint32_t base = 0x10000u + (tile + cell) * 32u;
                unsigned color = 0;
                if (color256) {
                    const std::uint32_t at = base + std::uint32_t(ty & 7) * 8u + std::uint32_t(tx & 7);
                    if (at < kVramBytes) color = vram[at];
                } else {
                    const std::uint32_t at = base + std::uint32_t(ty & 7) * 4u + std::uint32_t((tx & 7) / 2);
                    if (at < kVramBytes) color = (tx & 1) ? (vram[at] >> 4) : (vram[at] & 15u);
                }
                hash = (hash ^ std::uint64_t(color + 1u)) * 1099511628211ull;
                std::uint32_t argb = 0;
                if (color) {
                    const unsigned entry_index = color256 ? color : (color | (bank << 4));
                    argb = argb_of(load16(obj_pal + entry_index * 2));
                    any = true;
                }
                const int dx = hflip ? w - 1 - tx : tx, dy = vflip ? h - 1 - ty : ty;
                dst[std::size_t(dy) * w + dx] = argb;
            }
        }
        if (!any) {
            out.sprite_pixels.resize(first);
            continue;
        }
        Sprite sprite;
        sprite.tile = std::uint16_t(tile);
        sprite.palette = std::uint8_t(color256 ? 0 : bank);
        sprite.priority = std::uint8_t((attr2 >> 10) & 3u);
        sprite.w = std::uint8_t(w);
        sprite.h = std::uint8_t(h);
        sprite.x = std::int16_t(x);
        sprite.y = std::int16_t(y);
        sprite.hflip = hflip;
        sprite.vflip = vflip;
        sprite.hash = hash;
        sprite.pixels = first;
        out.sprites.push_back(sprite);
    }
}

#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
// A 15-bit color no palette entry holds. Each mirror draws one layer over this
// backdrop, so a backdrop dot is told apart from a layer dot exactly in every
// palette mode. (Direct-color bitmap layers can still hit it by chance.)
std::uint16_t unused_color(const std::uint8_t* pal) {
    static std::array<std::uint8_t, 32768 / 8> used;
    for (unsigned i = 0; i < 512; ++i) {
        const unsigned c = load16(pal + i * 2) & 0x7fffu;
        used[c >> 3] |= std::uint8_t(1u << (c & 7));
    }
    std::uint16_t found = 0x7c1f;
    for (unsigned n = 0; n < 32768; ++n) {
        const unsigned c = (0x7c1fu + 32768u - n) & 0x7fffu;
        if (!(used[c >> 3] & (1u << (c & 7)))) {
            found = std::uint16_t(c);
            break;
        }
    }
    for (unsigned i = 0; i < 512; ++i) {
        const unsigned c = load16(pal + i * 2) & 0x7fffu;
        used[c >> 3] &= std::uint8_t(~(1u << (c & 7)));
    }
    return found;
}
#endif

class Observer final : public gba::GbaPpu::PresentationObserver {
public:
    void scanline(const gba::GbaPpu& source, std::uint32_t y, std::uint16_t dispcnt,
                  const std::uint8_t* io, const std::uint8_t* vram,
                  const std::uint8_t* oam, const std::uint8_t* pal) override {
        if (!live_.load(std::memory_order_relaxed)) return;
        // A restored snapshot may start mid-frame. Wait for a complete raster.
        if (y != 0 && y != next_line_) return;
        if (y == 0) {
            next_line_ = 0;
            // Widened views call title providers per sample; only the native
            // picture is described. Anything else is presented as a plain frame.
            native_ = !source.view_expanded();
            pending_.sprites_valid = false;
            pending_.layers_valid = false;
            if (native_) {
                capture_sprites(pending_, dispcnt, vram, oam, pal);
                for (unsigned bg = 0; bg < 4; ++bg) {
                    pending_.scroll_x[bg] = std::int16_t(load16(io + 0x10 + bg * 4) & 0x1ffu);
                    pending_.scroll_y[bg] = std::int16_t(load16(io + 0x12 + bg * 4) & 0x1ffu);
                    // Generic depth from the hardware priority; never a HUD guess.
                    const unsigned priority = load16(io + 0x08 + bg * 2) & 3u;
                    pending_.z_plane[bg] = std::uint8_t(priority == 0 ? 2 : priority == 1 ? 1 : 0);
                }
                pending_.z_plane[4] = 3;
            }
        }
        if (!native_ || y >= kHeight) return;
#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
        render_layers(source, y, dispcnt, io, vram, oam, pal);
#else
        (void)source; (void)io;
#endif
        next_line_ = y + 1;
    }

    void frame_ready() override {
        if (!live_.load(std::memory_order_relaxed)) return;
        if (next_line_ != kHeight || !native_) {
            next_line_ = 0;
            std::lock_guard<std::mutex> lock(mutex_);
            ready_.sprites_valid = ready_.layers_valid = false;
            return;
        }
        next_line_ = 0;
#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
        for (unsigned layer = 0; layer < kLayers; ++layer) {
            mirrors_[layer]->mark_framebuffer_latched();
            const std::uint8_t* rgb = mirrors_[layer]->latched_framebuffer();
            auto& out = pending_.layers[layer];
            out.resize(std::size_t(kWidth) * kHeight);
            for (unsigned y = 0; y < kHeight; ++y) {
                const std::uint32_t backdrop = backdrop_[y];
                for (unsigned x = 0; x < kWidth; ++x) {
                    const std::uint8_t* p = rgb + (std::size_t(y) * kWidth + x) * 3;
                    const std::uint32_t argb =
                        0xff000000u | std::uint32_t(p[0]) << 16 | std::uint32_t(p[1]) << 8 | p[2];
                    out[std::size_t(y) * kWidth + x] = argb == backdrop ? 0u : argb;
                }
            }
        }
        pending_.layers_valid = true;
#endif
        std::lock_guard<std::mutex> lock(mutex_);
        std::swap(ready_, pending_);
    }

    void restored() noexcept override { next_line_ = 0; native_ = false; }

    // Submit what the last latched native picture was made of, or nothing.
    void submit(RrmxContext* ctx, bool native_picture) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!native_picture || !ready_.sprites_valid) {
            rrmx_api_submit_sprites_2d(ctx, nullptr, 0);
            rrmx_api_submit_layers_2d(ctx, nullptr, 0);
            return;
        }
        std::array<RrmxSprite2D, RECOMP_REMIX_MAX_SPRITES> sprites{};
        std::size_t count = 0;
        for (const Sprite& s : ready_.sprites) {
            if (count == sprites.size()) break;
            RrmxSprite2D& out = sprites[count++];
            out.tile_id = s.tile;
            out.palette_id = s.palette;
            out.priority = s.priority;
            out.x = s.x;
            out.y = s.y;
            out.w = s.w;
            out.h = s.h;
            out.hflip = s.hflip;
            out.vflip = s.vflip;
            out.is_hud = false;
            out.hash64 = s.hash;
            out.pixels_argb = ready_.sprite_pixels.data() + s.pixels;
        }
        rrmx_api_submit_sprites_2d(ctx, sprites.data(), count);
        if (!ready_.layers_valid) {
            rrmx_api_submit_layers_2d(ctx, nullptr, 0);
            return;
        }
        std::array<RrmxLayer2D, kLayers> layers{};
        for (unsigned layer = 0; layer < kLayers; ++layer) {
            RrmxLayer2D& out = layers[layer];
            out.layer_id = std::uint8_t(layer);
            out.z_plane = ready_.z_plane[layer];
            if (layer < 4) {
                out.scroll_x = ready_.scroll_x[layer];
                out.scroll_y = ready_.scroll_y[layer];
            }
            out.width = int(kWidth);
            out.height = int(kHeight);
            out.stride_pixels = kWidth;
            out.pixels_argb = ready_.layers[layer].data();
        }
        rrmx_api_submit_layers_2d(ctx, layers.data(), layers.size());
    }

    // The picture thread may stop the capture; only the thread that owns the
    // PPU installs, removes or releases the observer.
    void set_live(bool live) { live_.store(live, std::memory_order_relaxed); }

    void release() {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_ = Capture{};
        pending_ = Capture{};
        next_line_ = 0;
        native_ = false;
#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
        for (auto& mirror : mirrors_) mirror.reset();
#endif
    }

private:
#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
    // One private PPU per layer draws that layer alone, from the same
    // read-only device memory and the source's pre-line affine state.
    void render_layers(const gba::GbaPpu& source, std::uint32_t y, std::uint16_t dispcnt,
                       const std::uint8_t* io, const std::uint8_t* vram,
                       const std::uint8_t* oam, const std::uint8_t* pal) {
        std::array<std::uint8_t, 0x400> local_io, local_pal;
        std::memcpy(local_io.data(), io, local_io.size());
        std::memcpy(local_pal.data(), pal, local_pal.size());
        const std::uint16_t backdrop = unused_color(pal);
        local_pal[0] = std::uint8_t(backdrop);
        local_pal[1] = std::uint8_t(backdrop >> 8);
        backdrop_[y] = argb_of(backdrop);
        // Layers are listed before color effects, as separate planes.
        local_io[0x02] = local_io[0x03] = 0;  // green swap
        local_io[0x50] = local_io[0x51] = 0;  // BLDCNT
        for (unsigned layer = 0; layer < kLayers; ++layer) {
            if (!mirrors_[layer]) mirrors_[layer] = std::make_unique<gba::GbaPpu>();
            const std::uint16_t only =
                std::uint16_t((dispcnt & ~0x1f00u) | (dispcnt & (0x0100u << layer)));
            local_io[0] = std::uint8_t(only);
            local_io[1] = std::uint8_t(only >> 8);
            mirrors_[layer]->render_presentation_scanline(source, y, only, local_io.data(),
                                                          vram, oam, local_pal.data());
        }
    }
    std::array<std::unique_ptr<gba::GbaPpu>, kLayers> mirrors_;
    std::array<std::uint32_t, kHeight> backdrop_{};
#endif
    std::mutex mutex_;
    std::atomic<bool> live_{false};
    Capture pending_, ready_;
    std::uint32_t next_line_ = 0;
    bool native_ = false;
};

struct State {
    std::atomic<RrmxContext*> ctx{nullptr};
    std::string game_id, display_name;
    bool identity_set = false;
    std::string pending_package, pending_root;
    bool pending = false;
    gba::GbaPpu* ppu = nullptr;
    bool observing = false;
    Observer observer;
    std::vector<std::uint32_t> frame;
    std::vector<std::uint8_t> output;
};

State& state() {
    static State value;
    return value;
}

void install_observer(State& s) {
    if (s.observing || !s.ppu || !s.ctx.load(std::memory_order_relaxed)) return;
    // Never displace an observer the runtime installed for itself.
    if (s.ppu->presentation_observer()) return;
    s.observer.set_live(true);
    s.ppu->set_presentation_observer(&s.observer);
    s.observing = true;
}

void remove_observer(State& s) {
    s.observer.set_live(false);
    if (s.observing && s.ppu && s.ppu->presentation_observer() == &s.observer)
        s.ppu->set_presentation_observer(nullptr);
    s.observing = false;
}

#if defined(GBARECOMP_ENABLE_MODS)
void mod_reset() {
    State& s = state();
    s.pending = false;
    s.pending_package.clear();
    s.pending_root.clear();
    shutdown();
}

// Invoked by the mod runtime only when an enabled feature of the committed
// plan names kPluginId.
void mod_activate() {
    State& s = state();
    char package[128] = {0};
    char root[2048] = {0};
    if (!gba_mod_committed_plugin_package(kPluginId, package, sizeof(package), root, sizeof(root)))
        return;
    s.pending_package = package;
    s.pending_root = root;
    s.pending = true;
    if (s.identity_set)
        (void)activate_package(s.game_id.c_str(), s.display_name.c_str(), root, nullptr, 0);
}
#endif

// Runs on the picture thread. The context goes away and the capture stops
// here; the observer itself is removed later by the thread that owns the PPU.
void handle_device_loss() {
    State& s = state();
    s.observer.set_live(false);
    if (RrmxContext* ctx = s.ctx.exchange(nullptr, std::memory_order_acq_rel))
        rrmx_api_destroy(ctx);
    std::fprintf(stderr, "[gba_remix] %s Running normally.\n", kLossNotice);
}

}  // namespace

void register_mod_plugin() {
#if defined(GBARECOMP_ENABLE_MODS)
    static bool registered = false;
    if (registered) return;
    registered = true;
    (void)gba_mod_register_reset_callback(mod_reset);
    (void)gba_mod_register_activation_plugin(kPluginId, mod_activate);
#endif
}

void set_identity(const char* game_id, const char* display_name) {
    State& s = state();
    s.game_id = game_id ? game_id : "";
    s.display_name = display_name ? display_name : "";
    s.identity_set = true;
    if (s.pending && !s.pending_root.empty() && !s.ctx.load(std::memory_order_relaxed))
        (void)activate_package(s.game_id.c_str(), s.display_name.c_str(),
                               s.pending_root.c_str(), nullptr, 0);
}

int activate_package(const char* game_id, const char* display_name,
                     const char* package_root, char* error, std::size_t error_cap) {
    State& s = state();
    shutdown();
    if (error && error_cap) error[0] = '\0';
    if (!package_root || !*package_root) {
        if (error && error_cap) std::snprintf(error, error_cap, "missing remix package root");
        return RRMX_STATUS_INVALID_ARGUMENT;
    }
    RrmxCreateDesc desc{};
    desc.api_version = RECOMP_REMIX_API_VERSION;
    desc.mode = RECOMP_REMIX_MODE_2D;
    desc.preferred_backend = RRMX_BACKEND_AUTO;
    desc.engine = "gbarecomp";
    desc.platform = "gba";
    desc.game_id = (game_id && *game_id) ? game_id : s.game_id.c_str();
    desc.display_name = (display_name && *display_name) ? display_name : s.display_name.c_str();
    desc.package_root = package_root;
    desc.entry_file = "remix.json";

    char local[256] = {0};
    RrmxContext* ctx = nullptr;
    const RrmxStatus status = rrmx_api_create(&desc, &ctx, local, sizeof(local));
    if (status != RRMX_STATUS_OK || !ctx) {
        const char* message = local[0] ? local : rrmx_api_status_message(status);
        if (error && error_cap) std::snprintf(error, error_cap, "%s", message);
        // Reached only with a remix package enabled.
        if (status == RRMX_STATUS_PLATFORM_UNSUPPORTED || status == RRMX_STATUS_CORE_ABSENT)
            std::fprintf(stderr, "[gba_remix] %s Running normally.\n", message);
        else
            std::fprintf(stderr, "[gba_remix] package disabled: %s\n", message);
        return status == RRMX_STATUS_OK ? int(RRMX_STATUS_INVALID_ARGUMENT) : int(status);
    }
    s.ctx.store(ctx, std::memory_order_release);
    install_observer(s);
    return RRMX_STATUS_OK;
}

bool active() noexcept {
    return state().ctx.load(std::memory_order_relaxed) != nullptr;
}

PpuBinding::PpuBinding(gba::GbaPpu& ppu) {
    State& s = state();
    s.ppu = &ppu;
    install_observer(s);
}

PpuBinding::~PpuBinding() {
    State& s = state();
    shutdown();
    s.ppu = nullptr;
}

const std::uint8_t* process(const std::uint8_t* rgb888, unsigned width, unsigned height,
                            unsigned* out_width, unsigned* out_height) {
    State& s = state();
    RrmxContext* ctx = s.ctx.load(std::memory_order_relaxed);
    if (!ctx) return nullptr;
    if (!rgb888 || !width || !height || !out_width || !out_height ||
        width > unsigned(RECOMP_REMIX_MAX_OUTPUT_DIM) || height > unsigned(RECOMP_REMIX_MAX_OUTPUT_DIM))
        return nullptr;
    const std::size_t count = std::size_t(width) * height;
    s.frame.resize(count);
    for (std::size_t i = 0; i < count; ++i)
        s.frame[i] = 0xff000000u | std::uint32_t(rgb888[i * 3]) << 16 |
                     std::uint32_t(rgb888[i * 3 + 1]) << 8 | rgb888[i * 3 + 2];
    s.observer.submit(ctx, s.observing && width == kWidth && height == kHeight);
    if (!rrmx_api_on_frame_argb(ctx, s.frame.data(), width, int(width), int(height))) {
        if (std::strcmp(rrmx_api_active_backend_name(ctx), "none") == 0) handle_device_loss();
        return nullptr;
    }
    const std::uint32_t* pixels = nullptr;
    int w = 0, h = 0;
    if (!rrmx_api_get_output_frame_argb(ctx, &pixels, &w, &h, nullptr) || !pixels ||
        w <= 0 || h <= 0 || w > RECOMP_REMIX_MAX_OUTPUT_DIM || h > RECOMP_REMIX_MAX_OUTPUT_DIM) {
        // The core changed the base frame in place.
        pixels = s.frame.data();
        w = int(width);
        h = int(height);
    }
    const std::size_t out_count = std::size_t(w) * std::size_t(h);
    if (out_count > std::numeric_limits<std::size_t>::max() / 3) return nullptr;
    s.output.resize(out_count * 3);
    for (std::size_t i = 0; i < out_count; ++i) {
        s.output[i * 3] = std::uint8_t(pixels[i] >> 16);
        s.output[i * 3 + 1] = std::uint8_t(pixels[i] >> 8);
        s.output[i * 3 + 2] = std::uint8_t(pixels[i]);
    }
    *out_width = unsigned(w);
    *out_height = unsigned(h);
    return s.output.data();
}

const char* format_build_version(const char* base, char* out, std::size_t cap) {
    RrmxBuildInfo info{};
    rrmx_api_get_build_info(&info);
    if (!info.core_present || !info.version_tag || !info.version_tag[0] || !out || cap == 0)
        return base;
    std::snprintf(out, cap, "%s+%s", (base && *base) ? base : "dev", info.version_tag);
    return out;
}

void shutdown() {
    State& s = state();
    // Stop observing, then destroy the context BEFORE any host buffer it may
    // still borrow is released.
    remove_observer(s);
    if (RrmxContext* ctx = s.ctx.exchange(nullptr, std::memory_order_acq_rel))
        rrmx_api_destroy(ctx);
    s.observer.release();
    std::vector<std::uint32_t>().swap(s.frame);
    std::vector<std::uint8_t>().swap(s.output);
}

}  // namespace gbarecomp::remix

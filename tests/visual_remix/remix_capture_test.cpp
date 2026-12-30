// What the Visual Remix adapter hands a core, checked with a recording core
// defined in this file and a real GbaPpu:
//   - nothing is observed, submitted or logged with no package active;
//   - the sprite list follows the renderer's own OBJ decode rules;
//   - (CPU picture backend) the layer planes add up to the real picture;
//   - a picture that is not the native 240x160 one carries no layers/sprites;
//   - GPU device loss logs one line, stops the remix and leaves play running.
#include "gba_remix.h"

#include "gba_ppu.h"
#include "recomp_remix_api.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {

// ---- recording core -------------------------------------------------------
struct SpySprite {
    RrmxSprite2D meta{};
    std::vector<std::uint32_t> pixels;
};
struct SpyLayer {
    RrmxLayer2D meta{};
    std::vector<std::uint32_t> pixels;
};
struct Spy {
    int created = 0, destroyed = 0, frames = 0;
    bool device_lost = false;
    int sprite_calls = 0, layer_calls = 0;
    std::vector<SpySprite> sprites;
    std::vector<SpyLayer> layers;
    std::string package_root, game_id, engine, platform;
} g_spy;

}  // namespace

struct RrmxContext {
    int unused;
};
static RrmxContext g_context;

extern "C" {
uint32_t rrmx_api_version(void) { return RECOMP_REMIX_API_VERSION; }
void rrmx_api_get_build_info(RrmxBuildInfo* out) {
    if (!out) return;
    *out = RrmxBuildInfo{};
    out->api_version = RECOMP_REMIX_API_VERSION;
    out->core_present = true;
    out->platform_supported = true;
    out->core_version = "spy";
    out->version_tag = "remix-spy-1";
    out->default_backend = "spy";
}
bool rrmx_api_core_present(void) { return true; }
bool rrmx_api_platform_supported(char*, size_t) { return true; }
RrmxStatus rrmx_api_create(const RrmxCreateDesc* desc, RrmxContext** out_ctx, char*, size_t) {
    ++g_spy.created;
    g_spy.package_root = desc->package_root ? desc->package_root : "";
    g_spy.game_id = desc->game_id ? desc->game_id : "";
    g_spy.engine = desc->engine ? desc->engine : "";
    g_spy.platform = desc->platform ? desc->platform : "";
    *out_ctx = &g_context;
    return RRMX_STATUS_OK;
}
void rrmx_api_destroy(RrmxContext*) { ++g_spy.destroyed; }
void rrmx_api_submit_layers_2d(RrmxContext*, const RrmxLayer2D* layers, size_t count) {
    ++g_spy.layer_calls;
    g_spy.layers.clear();
    for (size_t i = 0; layers && i < count; ++i) {
        SpyLayer layer;
        layer.meta = layers[i];
        layer.pixels.assign(layers[i].pixels_argb,
                            layers[i].pixels_argb + size_t(layers[i].width) * layers[i].height);
        g_spy.layers.push_back(std::move(layer));
    }
}
void rrmx_api_submit_sprites_2d(RrmxContext*, const RrmxSprite2D* sprites, size_t count) {
    ++g_spy.sprite_calls;
    g_spy.sprites.clear();
    for (size_t i = 0; sprites && i < count; ++i) {
        SpySprite sprite;
        sprite.meta = sprites[i];
        sprite.pixels.assign(sprites[i].pixels_argb,
                             sprites[i].pixels_argb + size_t(sprites[i].w) * sprites[i].h);
        g_spy.sprites.push_back(std::move(sprite));
    }
}
void rrmx_api_submit_frame_3d(RrmxContext*, const RrmxFrame3D*) {}
bool rrmx_api_on_frame_argb(RrmxContext*, uint32_t* pixels, size_t, int, int) {
    ++g_spy.frames;
    if (g_spy.device_lost) return false;
    pixels[0] ^= 0x00010000u;  // visible proof the core's frame is presented
    return true;
}
bool rrmx_api_get_output_frame_argb(const RrmxContext*, const uint32_t**, int*, int*, int*) {
    return false;  // in-place core
}
bool rrmx_api_has_active_overrides(const RrmxContext*) { return true; }
const char* rrmx_api_active_backend_name(const RrmxContext*) {
    return g_spy.device_lost ? "none" : "spy";
}
const char* rrmx_api_status_message(RrmxStatus) { return "spy"; }
}  // extern "C"

namespace {

int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::cout << "FAIL " << __LINE__ << ": " #cond << std::endl;         \
        }                                                                        \
    } while (0)

const char* kStderrFile = "visual_remix_capture_stderr.txt";
std::string stderr_text() {
    std::fflush(stderr);
    std::ifstream in(kStderrFile, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
size_t count_of(const std::string& text, const std::string& what) {
    size_t n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}

void store16(std::uint8_t* p, std::uint16_t v) {
    p[0] = std::uint8_t(v);
    p[1] = std::uint8_t(v >> 8);
}
std::uint32_t argb(std::uint16_t c) {
    const auto e = [](unsigned v) { return (v << 3) | (v >> 2); };
    return 0xff000000u | e(c & 31u) << 16 | e((c >> 5) & 31u) << 8 | e((c >> 10) & 31u);
}

struct Scene {
    std::array<std::uint8_t, 0x400> io{};
    std::array<std::uint8_t, 0x18000> vram{};
    std::array<std::uint8_t, 0x400> oam{};
    std::array<std::uint8_t, 0x400> pal{};
    std::uint16_t dispcnt = 0;
};

// 4bpp OBJ tile `tile`: texel (x, y) = color index.
void put4(Scene& s, unsigned tile, unsigned x, unsigned y, unsigned color) {
    std::uint8_t& b = s.vram[0x10000 + tile * 32 + y * 4 + x / 2];
    b = (x & 1) ? std::uint8_t((b & 0x0f) | (color << 4)) : std::uint8_t((b & 0xf0) | color);
}
void put_obj(Scene& s, unsigned index, std::uint16_t a0, std::uint16_t a1, std::uint16_t a2) {
    store16(&s.oam[index * 8], a0);
    store16(&s.oam[index * 8 + 2], a1);
    store16(&s.oam[index * 8 + 4], a2);
}

constexpr std::uint16_t kRed = 0x001f, kGreen = 0x03e0, kBlue = 0x7c00, kWhite = 0x7fff,
                        kBackdrop = 0x1084, kBg = 0x4210;

Scene make_scene() {
    Scene s;
    // Every OAM slot starts hidden (disable bit), as games leave unused slots.
    for (unsigned i = 0; i < 128; ++i) put_obj(s, i, 0x0200, 0, 0);
    store16(&s.pal[0], kBackdrop);
    store16(&s.pal[2], kBg);                       // BG palette 0, color 1
    store16(&s.pal[0x200 + 2 * 1], kRed);          // OBJ bank 0
    store16(&s.pal[0x200 + 2 * 2], kGreen);
    store16(&s.pal[0x200 + 2 * (16 * 3 + 1)], kBlue);   // OBJ bank 3
    store16(&s.pal[0x200 + 2 * (16 * 3 + 2)], kWhite);
    store16(&s.pal[0x200 + 2 * 200], kWhite);      // 8bpp entry

    // Tile 4 (4bpp): an asymmetric mark so flips are observable.
    put4(s, 4, 0, 0, 1);
    put4(s, 4, 1, 0, 2);
    put4(s, 4, 0, 1, 2);
    put4(s, 4, 7, 7, 1);
    // 16x16 sprite at tile 8, 1D mapping: tiles 8, 9, 10, 11.
    put4(s, 8, 0, 0, 1);
    put4(s, 9, 7, 0, 2);    // x = 15, y = 0
    put4(s, 10, 0, 7, 2);   // x = 0,  y = 15
    put4(s, 11, 3, 3, 1);   // x = 11, y = 11
    // 8bpp 8x8 sprite at tile 16 (occupies tiles 16..17).
    s.vram[0x10000 + 16 * 32 + 2 * 8 + 5] = 200;  // x = 5, y = 2

    // OBJ 0: 8x8 4bpp, tile 4, bank 0, at (20, 30), priority 1.
    put_obj(s, 0, 30, 20, 4 | (1 << 10));
    // OBJ 1: same art, hflip + vflip, bank 3, at (60, 30).
    put_obj(s, 1, 30, 60 | 0x1000 | 0x2000, 4 | (3 << 12));
    // OBJ 2: 16x16 at tile 8, hflip, at (100, 50).
    put_obj(s, 2, 50, 100 | 0x1000 | (1 << 14), 8);
    // OBJ 3: 8bpp 8x8 tile 16 at (140, 60).
    put_obj(s, 3, 60 | 0x2000, 140, 16);
    // OBJ 4: partly off the left edge, x = -4 (9-bit), y = 100.
    put_obj(s, 4, 100, 0x1fc, 4);
    // OBJ 5: wraps above the top edge, y = 252 means -4.
    put_obj(s, 5, 252, 180, 4);
    // OBJ 6: affine (rot/scale) is not a fixed texel grid: not listed.
    put_obj(s, 6, 80 | 0x0100, 200, 4);
    // OBJ 7: entirely off screen: not listed.
    put_obj(s, 7, 170, 20, 4);
    // OBJ 8: OBJ-window mode: not listed.
    put_obj(s, 8, 120 | 0x0800, 20, 4);
    // OBJ 9: fully transparent art (tile 40 is empty): not listed.
    put_obj(s, 9, 120, 60, 40);

    // BG0, text mode 0: char base 0, screen base 8 (0x4000), priority 2.
    store16(&s.io[0x08], std::uint16_t(2 | (8 << 8)));
    store16(&s.io[0x10], 0);
    store16(&s.io[0x12], 0);
    // BG tile 1: solid color 1. Map entry (3, 2) uses it.
    for (unsigned i = 0; i < 32; ++i) s.vram[1 * 32 + i] = 0x11;
    store16(&s.vram[0x4000 + (2 * 32 + 3) * 2], 1);

    s.dispcnt = 0x0040 | 0x0100 | 0x1000;  // 1D OBJ mapping, BG0 + OBJ
    store16(&s.io[0], s.dispcnt);
    return s;
}

void run_frame(gba::GbaPpu& ppu, const Scene& s) {
    for (unsigned y = 0; y < gba::GbaPpu::kScreenHeight; ++y)
        ppu.render_scanline(y, s.dispcnt, s.io.data(), s.vram.data(), s.oam.data(), s.pal.data());
    ppu.mark_framebuffer_latched();
}

const SpySprite* sprite_at(int x, int y) {
    for (const SpySprite& s : g_spy.sprites)
        if (s.meta.x == x && s.meta.y == y) return &s;
    return nullptr;
}

std::uint64_t reference_hash(unsigned w, unsigned h, const std::vector<unsigned>& unflipped) {
    std::uint64_t hash = 14695981039346656037ull;
    hash = (hash ^ w) * 1099511628211ull;
    hash = (hash ^ h) * 1099511628211ull;
    for (unsigned index : unflipped) hash = (hash ^ std::uint64_t(index + 1)) * 1099511628211ull;
    return hash;
}

}  // namespace

int main() {
    if (!std::freopen(kStderrFile, "w", stderr)) return 2;
    namespace remix = gbarecomp::remix;
    const Scene scene = make_scene();
    std::vector<std::uint8_t> plain(240 * 160 * 3, 0x40);

    // ---- no package: nothing observed, submitted, created or logged --------
    {
        gba::GbaPpu ppu;
        remix::PpuBinding binding(ppu);
        CHECK(!remix::active());
        CHECK(ppu.presentation_observer() == nullptr);
        run_frame(ppu, scene);
        unsigned w = 7, h = 7;
        CHECK(remix::process(plain.data(), 240, 160, &w, &h) == nullptr);
        CHECK(w == 7 && h == 7);
        CHECK(g_spy.created == 0 && g_spy.frames == 0 && g_spy.sprite_calls == 0);
    }
    CHECK(stderr_text().empty());

    // ---- an observer the runtime installed for itself is never displaced ---
    {
        struct Foreign final : gba::GbaPpu::PresentationObserver {
            int lines = 0;
            void scanline(const gba::GbaPpu&, std::uint32_t, std::uint16_t, const std::uint8_t*,
                          const std::uint8_t*, const std::uint8_t*, const std::uint8_t*) override {
                ++lines;
            }
            void frame_ready() override {}
            void restored() noexcept override {}
        } foreign;
        gba::GbaPpu ppu;
        ppu.set_presentation_observer(&foreign);
        {
            remix::PpuBinding binding(ppu);
            CHECK(remix::activate_package("test-game", "Test", "/remix/pkg", nullptr, 0) == 0);
            CHECK(remix::active());
            CHECK(ppu.presentation_observer() == &foreign);
            run_frame(ppu, scene);
            CHECK(foreign.lines == 160);
            unsigned w = 0, h = 0;
            // Still remixes the finished picture, with no layer or sprite list.
            CHECK(remix::process(plain.data(), 240, 160, &w, &h) != nullptr);
            CHECK(g_spy.sprites.empty() && g_spy.layers.empty());
        }
        CHECK(ppu.presentation_observer() == &foreign);
        CHECK(!remix::active());
    }
    CHECK(g_spy.created == 1 && g_spy.destroyed == 1);
    CHECK(g_spy.package_root == "/remix/pkg" && g_spy.game_id == "test-game");
    CHECK(g_spy.engine == "gbarecomp" && g_spy.platform == "gba");

    // ---- active: sprite list, layers, plain pictures, device loss ----------
    {
        gba::GbaPpu ppu;
        remix::PpuBinding binding(ppu);
        CHECK(ppu.presentation_observer() == nullptr);
        CHECK(remix::activate_package("test-game", "Test", "/remix/pkg", nullptr, 0) == 0);
        CHECK(ppu.presentation_observer() != nullptr);

        // Before a complete frame was observed there is nothing to list.
        unsigned w = 0, h = 0;
        CHECK(remix::process(plain.data(), 240, 160, &w, &h) != nullptr);
        CHECK(g_spy.sprites.empty() && g_spy.layers.empty());

        run_frame(ppu, scene);
#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
        std::vector<std::uint8_t> picture(ppu.latched_framebuffer(),
                                          ppu.latched_framebuffer() + 240 * 160 * 3);
#else
        std::vector<std::uint8_t> picture = plain;
#endif
        const std::vector<std::uint8_t> picture_before = picture;
        const std::uint8_t* out = remix::process(picture.data(), 240, 160, &w, &h);
        CHECK(out != nullptr && w == 240 && h == 160);
        CHECK(picture == picture_before);  // input is read-only
        if (out) {
            CHECK(out[0] == std::uint8_t(picture[0] ^ 1) && out[1] == picture[1]);
            CHECK(std::memcmp(out + 3, picture.data() + 3, picture.size() - 3) == 0);
        }

        // Listed: OBJ 0..5. Not listed: affine, off screen, OBJ window, empty.
        CHECK(g_spy.sprites.size() == 6);
        const SpySprite* a = sprite_at(20, 30);
        const SpySprite* b = sprite_at(60, 30);
        const SpySprite* c = sprite_at(100, 50);
        const SpySprite* d = sprite_at(140, 60);
        CHECK(a && b && c && d && sprite_at(-4, 100) && sprite_at(180, -4));
        if (a && b && c && d) {
            CHECK(a->meta.w == 8 && a->meta.h == 8 && a->meta.tile_id == 4);
            CHECK(a->meta.palette_id == 0 && a->meta.priority == 1);
            CHECK(!a->meta.hflip && !a->meta.vflip && !a->meta.is_hud);
            CHECK(a->pixels[0] == argb(kRed) && a->pixels[1] == argb(kGreen));
            CHECK(a->pixels[8] == argb(kGreen) && a->pixels[63] == argb(kRed));
            CHECK(a->pixels[2] == 0);

            // Same art, flipped both ways, other palette: oriented pixels move,
            // the pixel-only hash does not.
            CHECK(b->meta.hflip && b->meta.vflip && b->meta.palette_id == 3);
            CHECK(b->pixels[63] == argb(kBlue) && b->pixels[62] == argb(kWhite));
            CHECK(b->pixels[55] == argb(kWhite) && b->pixels[0] == argb(kBlue));
            CHECK(a->meta.hash64 == b->meta.hash64);
            std::vector<unsigned> art(64, 0);
            art[0] = 1; art[1] = 2; art[8] = 2; art[63] = 1;
            CHECK(a->meta.hash64 == reference_hash(8, 8, art));

            // 16x16, 1D mapping across four tiles, hflip.
            CHECK(c->meta.w == 16 && c->meta.h == 16 && c->meta.hflip && !c->meta.vflip);
            CHECK(c->pixels[15] == argb(kRed));            // (0,0) mirrored
            CHECK(c->pixels[0] == argb(kGreen));           // (15,0) mirrored
            CHECK(c->pixels[15 * 16 + 15] == argb(kGreen));  // (0,15) mirrored
            CHECK(c->pixels[11 * 16 + 4] == argb(kRed));   // (11,11) mirrored
            CHECK(c->meta.hash64 != a->meta.hash64);

            // 8bpp uses the whole OBJ palette.
            CHECK(d->meta.w == 8 && d->meta.palette_id == 0);
            CHECK(d->pixels[2 * 8 + 5] == argb(kWhite));
        }

#if !defined(GBARECOMP_NATIVE_DRAW_JOBS)
        // The sprite list agrees with what the renderer really drew.
        const auto shown = [&](int x, int y) {
            const std::uint8_t* p = picture.data() + (size_t(y) * 240 + x) * 3;
            return 0xff000000u | std::uint32_t(p[0]) << 16 | std::uint32_t(p[1]) << 8 | p[2];
        };
        int compared = 0, mismatched = 0;
        for (const SpySprite& s : g_spy.sprites)
            for (int y = 0; y < s.meta.h; ++y)
                for (int x = 0; x < s.meta.w; ++x) {
                    const std::uint32_t texel = s.pixels[size_t(y) * s.meta.w + x];
                    const int px = s.meta.x + x, py = s.meta.y + y;
                    if (!texel || px < 0 || py < 0 || px >= 240 || py >= 160) continue;
                    ++compared;
                    if (shown(px, py) != texel) {
                        if (!mismatched)
                            std::cout << "sprite at " << s.meta.x << "," << s.meta.y << " texel "
                                      << x << "," << y << std::hex << " listed " << texel
                                      << " shown " << shown(px, py) << std::dec << std::endl;
                        ++mismatched;
                    }
                }
        CHECK(compared == 15 && mismatched == 0);  // every visible opaque texel

        // Five planes: BG0..BG3 and OBJ, native size, generic depth only.
        CHECK(g_spy.layers.size() == 5);
        if (g_spy.layers.size() == 5) {
            for (unsigned i = 0; i < 5; ++i) {
                CHECK(g_spy.layers[i].meta.layer_id == i);
                CHECK(g_spy.layers[i].meta.width == 240 && g_spy.layers[i].meta.height == 160);
                CHECK(g_spy.layers[i].meta.tile_grid == nullptr);
            }
            CHECK(g_spy.layers[0].meta.z_plane == 0);  // BG0 priority 2: far
            CHECK(g_spy.layers[1].meta.z_plane == 2);  // priority 0: near
            CHECK(g_spy.layers[4].meta.z_plane == 3);
            const auto& bg0 = g_spy.layers[0].pixels;
            const auto& obj = g_spy.layers[4].pixels;
            CHECK(bg0[size_t(16) * 240 + 24] == argb(kBg));   // map cell (3, 2)
            CHECK(bg0[size_t(16) * 240 + 23] == 0);
            CHECK(obj[size_t(30) * 240 + 20] == argb(kRed));
            CHECK(obj[size_t(30) * 240 + 22] == 0);
            // Disabled layers are empty planes.
            size_t stray = 0;
            for (unsigned layer = 1; layer <= 3; ++layer)
                for (std::uint32_t p : g_spy.layers[layer].pixels) stray += p != 0;
            CHECK(stray == 0);
            // Topmost plane (OBJ over BG0 here) reproduces the real picture.
            size_t wrong = 0;
            for (int y = 0; y < 160; ++y)
                for (int x = 0; x < 240; ++x) {
                    const size_t at = size_t(y) * 240 + x;
                    const std::uint32_t expect =
                        obj[at] ? obj[at] : bg0[at] ? bg0[at] : argb(kBackdrop);
                    wrong += shown(x, y) != expect;
                }
            CHECK(wrong == 0);
        }
#else
        // The GPU picture backend has no CPU planes; sprites and frame only.
        CHECK(g_spy.layers.empty());
#endif

        // Any other picture size is a plain frame: no stale layer/sprite list.
        std::vector<std::uint8_t> wide(480 * 320 * 3, 0x20);
        CHECK(remix::process(wide.data(), 480, 320, &w, &h) != nullptr);
        CHECK(w == 480 && h == 320);
        CHECK(g_spy.sprites.empty() && g_spy.layers.empty());

        // A widened view is not described either.
        ppu.set_view_margins(8, 8, 0, 0);
        if (ppu.view_expanded()) {
            run_frame(ppu, scene);
            CHECK(remix::process(plain.data(), 240, 160, &w, &h) != nullptr);
            CHECK(g_spy.sprites.empty() && g_spy.layers.empty());
            ppu.set_view_margins(0, 0, 0, 0);
        }
        run_frame(ppu, scene);
        CHECK(remix::process(plain.data(), 240, 160, &w, &h) != nullptr);
        CHECK(g_spy.sprites.size() == 6);

        // Nothing was logged while the remix ran normally.
        CHECK(stderr_text().empty());

        // GPU device loss: one line, context destroyed, play continues.
        const int destroyed_before = g_spy.destroyed;
        g_spy.device_lost = true;
        CHECK(remix::process(plain.data(), 240, 160, &w, &h) == nullptr);
        CHECK(!remix::active());
        CHECK(g_spy.destroyed == destroyed_before + 1);
        const int frames_after_loss = g_spy.frames;
        run_frame(ppu, scene);
        run_frame(ppu, scene);
        CHECK(remix::process(plain.data(), 240, 160, &w, &h) == nullptr);
        CHECK(g_spy.frames == frames_after_loss);
        const std::string log = stderr_text();
        CHECK(count_of(log, "[gba_remix] Visual Remix disabled after GPU device loss. "
                            "Running normally.\n") == 1);
        CHECK(count_of(log, "\n") == 1);
        g_spy.device_lost = false;
    }
    CHECK(g_spy.created == g_spy.destroyed);

    // With a core linked the build version names it.
    char version[64] = "untouched";
    CHECK(std::string(remix::format_build_version("1.2.3", version, sizeof(version))) ==
          "1.2.3+remix-spy-1");
    CHECK(std::string(remix::format_build_version(nullptr, version, sizeof(version))) ==
          "dev+remix-spy-1");

    std::fflush(stderr);
    if (g_failures) {
        std::cout << g_failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "visual_remix_capture: OK" << std::endl;
    return 0;
}

#include "gba_ppu.h"
#include "gpu_fixture.h"
#include "foreign_presentation_internal.h"
#include "snapshot.h"
#include "view_config.h"
#include "presentation_layout.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <vector>

namespace {

void store16(uint8_t* dst, uint16_t value) {
    dst[0] = static_cast<uint8_t>(value);
    dst[1] = static_cast<uint8_t>(value >> 8);
}

void store32(uint8_t* dst, uint32_t value) {
    dst[0] = static_cast<uint8_t>(value);
    dst[1] = static_cast<uint8_t>(value >> 8);
    dst[2] = static_cast<uint8_t>(value >> 16);
    dst[3] = static_cast<uint8_t>(value >> 24);
}

void expect_pixel(const uint8_t* actual,
                  uint8_t r,
                  uint8_t g,
                  uint8_t b,
                  const char* label) {
    if (actual[0] == r && actual[1] == g && actual[2] == b) return;
    std::fprintf(stderr,
                 "%s: expected RGB(%u,%u,%u), got RGB(%u,%u,%u)\n",
                 label, r, g, b, actual[0], actual[1], actual[2]);
    std::exit(1);
}

// Manual visual QA only: leave normal tests hermetic, but let CI/developers
// request the deterministic focus fixture as a portable screenshot artifact.
void dump_focus_screenshot_if_requested(const uint8_t* rgb) {
    const char* path = std::getenv("GBARECOMP_PPU_FOCUS_SCREENSHOT");
    if (!path || !*path) return;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return;
    file << "P6\n240 160\n255\n";
    file.write(reinterpret_cast<const char*>(rgb),
               gba::GbaPpu::kFramebufferBytes);
}

struct Fixture {
    std::array<uint8_t, 0x400> io{};
    std::array<uint8_t, 0x18000> vram{};
    std::array<uint8_t, 0x400> oam{};
    std::array<uint8_t, 0x400> pal{};
    std::array<uint8_t, gba::GbaPpu::kFramebufferBytes> rgb{};
    test_gpu::Ppu ppu;
};

void set_bg2_identity(Fixture& f) {
    store16(&f.io[0x20], 0x0100);  // PA = 1.0
    store16(&f.io[0x22], 0x0000);  // PB = 0.0
    store16(&f.io[0x24], 0x0000);  // PC = 0.0
    store16(&f.io[0x26], 0x0100);  // PD = 1.0
    store32(&f.io[0x28], 0);       // BG2X = 0.0
    store32(&f.io[0x2C], 0);       // BG2Y = 0.0
}

void disable_all_objects(Fixture& f) {
    for (std::size_t i = 0; i < 128; ++i) {
        store16(&f.oam[i * 8], 0x0200);
    }
}

int test_positive_obj_x(int raw_x, int* out_x) {
    if (raw_x >= 0x100 && raw_x < 288 && out_x) {
        *out_x = raw_x;
        return 1;
    }
    return 0;
}

int g_obj_attr_provider_calls = 0;
int test_obj_attr_x(int index, uint16_t attr0, uint16_t attr1,
                    uint16_t attr2, int* out_x) {
    ++g_obj_attr_provider_calls;
    if (index != 0 || attr0 != 0 || attr1 != 10 || attr2 != 0 || !out_x)
        return 0;
    *out_x = 260;
    return 1;
}

int g_margin_provider_action = gba::kWsTilemapReplace;

int test_margin_tilemap(int bg, int, int, uint16_t* out_entry) {
    if (bg != 0 || !out_entry) return 0;
    *out_entry = 0;
    return g_margin_provider_action;
}

int test_affine_filter(int bg, int) {
    return bg == 2;
}

int g_bg_x_provider_calls = 0;

int test_bg_x_provider(int bg, int output_x, int, int* out_hw_x) {
    ++g_bg_x_provider_calls;
    if (bg != 0) return 0;
    if (output_x == 0 && out_hw_x) {
        *out_hw_x = 0;
        return 1;
    }
    if (output_x == 24) return -1;
    return 0;
}

void test_alpha_native_domain_and_green_precision() {
    Fixture f;
    // Mode 0 BG0, 256-color tile 0 at character base 0, map at 0x800.
    const uint16_t dispcnt = 0x0100;
    store16(&f.io[0x08], 0x0180); // 256 colors, screen base block 1.
    f.vram[0] = 1;                // First pixel uses palette entry 1.
    store16(&f.vram[0x800], 0);   // Tile-map entry 0.

    // Top: RGB5(10,20,5), hidden green low bit set. Bottom: RGB5(20,5,25).
    store16(&f.pal[2], static_cast<uint16_t>(
        0x8000 | (5 << 10) | (20 << 5) | 10));
    store16(&f.pal[0], static_cast<uint16_t>(
        (25 << 10) | (5 << 5) | 20));
    store16(&f.io[0x50], 0x2041); // BG0 first, alpha, backdrop second.
    store16(&f.io[0x52], 0x100B); // EVA=11, EVB=16.

    f.ppu.render(f.rgb.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    // Native-domain result is RGB5(27,19,28), expanded after blending.
    expect_pixel(f.rgb.data(), 222, 156, 231, "alpha native-domain rounding");
}

void test_brightness_native_domain_and_green_precision() {
    Fixture f;
    const uint16_t source = static_cast<uint16_t>(
        0x8000 | (3 << 10) | (10 << 5) | 5);
    store16(&f.pal[0], source);
    store16(&f.io[0x54], 7);

    // Backdrop first target, brighten effect. Native result RGB5(16,19,15).
    store16(&f.io[0x50], 0x00A0);
    f.ppu.render(f.rgb.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 132, 156, 123, "brighten native-domain rounding");

    // Same source and coefficient, darken effect. Native result RGB5(3,6,2).
    store16(&f.io[0x50], 0x00E0);
    f.ppu.render(f.rgb.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 24, 49, 16, "darken native-domain rounding");
}

void test_semitransparent_obj_ignores_window_effect_mask() {
    Fixture f;
    disable_all_objects(f);
    store16(&f.io[0x08], 0x0181); // Opaque blue BG0 behind red OBJ0.
    std::fill_n(f.vram.begin(), 64, 1);
    std::fill_n(f.vram.begin()+0x10000, 32, 0x11);
    store16(&f.pal[0], 0x03e0);
    store16(&f.pal[2], 0x7c00);
    store16(&f.pal[0x202], 0x001f);
    store16(&f.oam[0], 0x0400); // Semi-transparent 8x8 OBJ.
    store16(&f.io[0x40], 0x00ff);
    store16(&f.io[0x44], 0x00ff);
    store16(&f.io[0x4a], 0x001f);
    store16(&f.io[0x50], 0x0100); // BG0 second target; effect mode is OFF.
    store16(&f.io[0x52], 0x0808);
    std::vector<uint8_t> image(gba::GbaPpu::kMaxFramebufferBytes);
    for (unsigned width : {240u,288u}) {
        const unsigned margin=(width-240)/2;
        f.ppu.set_view_margins(margin,margin,0,0);
        store16(&f.oam[0],0x0400);
        store16(&f.io[0x48],0x001f); // OBJ visible, normal window effects OFF.
        store16(&f.io[0x50],0x0100);
        f.ppu.render(image.data(),0x3140,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
        expect_pixel(image.data()+(4*width+margin+4)*3,132,0,132,
                     "window color-effect mask must not make semi-transparent OBJ opaque");
        store16(&f.io[0x48],0x000f); // OBJ visibility still follows the window.
        f.ppu.render(image.data(),0x3140,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
        expect_pixel(image.data()+(4*width+margin+4)*3,0,0,255,
                     "semi-transparent OBJ ignored window layer visibility");
        store16(&f.io[0x48],0x001f);
        store16(&f.oam[0],0); // Ordinary OBJ must not inherit forced alpha.
        f.ppu.render(image.data(),0x3140,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
        expect_pixel(image.data()+(4*width+margin+4)*3,255,0,0,
                     "ordinary OBJ accidentally forced to alpha");
        store16(&f.io[0x50],0x2041); // Normal BG effect remains window-masked.
        f.ppu.render(image.data(),0x2140,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
        expect_pixel(image.data()+(4*width+margin+4)*3,0,0,255,
                     "normal BG effect ignored window color-effect mask");
    }
}

// BLDCNT effects on OBJ (GBATEK "Color Special Effects"). An ordinary OBJ
// named as a 1st target follows the BLDCNT effect like any BG: brightness
// never reads the layer beneath it, so a brightness fade with BLDALPHA=0 must
// not alpha-blend the OBJ to black. Only effect 1 or a semi-transparent OBJ
// alpha-blends, and an OBJ hidden behind the front OBJ is never its 2nd target.
void test_obj_color_effects_follow_bldcnt() {
    Fixture f;
    disable_all_objects(f);
    store16(&f.io[0x08], 0x0181);                    // Opaque blue BG0, priority 1.
    std::fill_n(f.vram.begin(), 64, 1);
    std::fill_n(f.vram.begin() + 0x10000, 32, 0x11);  // OBJ tile 0: red.
    std::fill_n(f.vram.begin() + 0x10020, 32, 0x22);  // OBJ tile 1: yellow.
    store16(&f.pal[0], 0x03e0);
    store16(&f.pal[2], 0x7c00);
    store16(&f.pal[0x202], 0x001f);
    store16(&f.pal[0x204], 0x03ff);
    std::vector<uint8_t> image(gba::GbaPpu::kMaxFramebufferBytes);
    for (unsigned width : {240u, 288u}) {
        const unsigned margin = (width - 240) / 2;
        f.ppu.set_view_margins(margin, margin, 0, 0);
        const auto expect = [&](uint16_t dispcnt, uint16_t bldcnt, uint16_t alpha, uint16_t bldy,
                                uint8_t r, uint8_t g, uint8_t b, const char* label) {
            store16(&f.io[0x50], bldcnt);
            store16(&f.io[0x52], alpha);
            store16(&f.io[0x54], bldy);
            f.ppu.render(image.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
            expect_pixel(image.data() + (4 * width + margin + 4) * 3, r, g, b, label);
        };
        store16(&f.oam[0], 0x0000);  // Ordinary red 8x8 OBJ0 over BG0.
        store16(&f.oam[8], 0x0200);
        // A whole-screen fade: all layers 1st and 2nd targets, darken, BLDALPHA 0.
        expect(0x1140, 0x3fff, 0x0000, 8, 132, 0, 0, "darken fade must darken OBJ, not alpha-blend it to black");
        expect(0x1140, 0x3fff, 0x0000, 0, 255, 0, 0, "BLDY=0 darken must leave OBJ unchanged, not black");
        expect(0x1140, 0x3fbf, 0x0000, 8, 255, 132, 132, "brighten must brighten an OBJ 1st target");
        expect(0x1140, 0x3fef, 0x0000, 8, 255, 0, 0, "OBJ that is not a 1st target must not be darkened");
        expect(0x1140, 0x0150, 0x0808, 0, 132, 0, 132, "effect 1 must alpha-blend an ordinary OBJ 1st target");
        // A window without the color-effect flag disables BLDCNT effects.
        store16(&f.io[0x40], 0x00ff);
        store16(&f.io[0x44], 0x00ff);
        store16(&f.io[0x48], 0x001f);
        expect(0x3140, 0x3fff, 0x0000, 8, 255, 0, 0, "window effect flag must gate OBJ brightness");
        store16(&f.io[0x48], 0x0000);
        store16(&f.io[0x40], 0); store16(&f.io[0x44], 0);
        // Semi-transparent OBJ0 in front of ordinary OBJ1: OBJ1 is hidden, so
        // the 2nd target is BG0 beneath the OBJ layer.
        store16(&f.oam[0], 0x0400);
        store16(&f.oam[8], 0x0000);
        store16(&f.oam[12], 0x0001);
        expect(0x1140, 0x0100, 0x0808, 0, 132, 0, 132, "semi-transparent OBJ must blend with the BG beneath the OBJ layer");
        expect(0x1140, 0x00d0, 0x0808, 8, 132, 0, 0, "semi-transparent OBJ without a 2nd target takes the BLDCNT brightness");
        expect(0x1140, 0x01d0, 0x0808, 8, 132, 0, 132, "semi-transparent OBJ over a 2nd target alpha-blends, not brightness");
        store16(&f.oam[0], 0x0200);
        store16(&f.oam[8], 0x0200);
        store16(&f.oam[12], 0x0000);
    }
    f.ppu.set_view_margins(0, 0, 0, 0);
}

// The OBJ layer is one pixel per dot, built in OAM order. A later OBJ with a
// better priority lowers the stored priority across its whole area, transparent
// texels included, while the color stays with the last opaque OBJ. Minish Cap
// lifts Link over the stairs' BG with fully transparent OBJs this way.
void test_transparent_obj_lowers_stored_priority() {
    Fixture f;
    std::fill_n(f.vram.begin(), 64, 1);               // Opaque blue BG0.
    std::fill_n(f.vram.begin() + 0x10000, 32, 0x11);  // OBJ tile 0: red.
    std::fill_n(f.vram.begin() + 0x10020, 32, 0x22);  // OBJ tile 1: yellow.
    std::fill_n(f.vram.begin() + 0x10040, 32, 0x00);  // OBJ tile 2: transparent.
    store16(&f.pal[2], 0x7c00);
    store16(&f.pal[0x202], 0x001f);
    store16(&f.pal[0x204], 0x03ff);
    store16(&f.io[0x08], 0x0182);  // BG0 priority 2.
    std::vector<uint8_t> image(gba::GbaPpu::kMaxFramebufferBytes);
    const auto obj = [&](int index, int x, int tile, int priority, uint16_t attr0 = 0) {
        store16(&f.oam[index * 8], attr0);
        store16(&f.oam[index * 8 + 2], static_cast<uint16_t>(x));
        store16(&f.oam[index * 8 + 4], static_cast<uint16_t>(tile | (priority << 10)));
    };
    for (unsigned width : {240u, 288u}) {
        const unsigned margin = (width - 240) / 2;
        f.ppu.set_view_margins(margin, margin, 0, 0);
        const auto expect = [&](int x, uint8_t r, uint8_t g, uint8_t b, const char* label) {
            f.ppu.render(image.data(), 0x1140, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
            expect_pixel(image.data() + (4 * width + margin + x) * 3, r, g, b, label);
        };
        disable_all_objects(f);
        obj(0, 0, 0, 3);
        obj(1, 4, 2, 2);
        expect(2, 0, 0, 255, "OBJ outside the transparent OBJ must stay behind the BG");
        expect(6, 255, 0, 0, "transparent OBJ must lift the earlier OBJ in front of the BG");
        expect(10, 0, 0, 255, "transparent OBJ alone must not draw");
        obj(1, 4, 2, 3);
        expect(6, 0, 0, 255, "equal priority must not change the stored OBJ");
        obj(0, 4, 2, 2);
        obj(1, 0, 0, 3);
        expect(6, 0, 0, 255, "a transparent OBJ before the first opaque one must not lift it");
        obj(0, 0, 0, 3);
        obj(1, 4, 2, 1);
        obj(2, 0, 1, 2);
        expect(2, 255, 255, 0, "a better-priority opaque OBJ must replace the earlier color");
        expect(6, 255, 0, 0, "the lowered priority must reject a later, worse-priority OBJ");
        disable_all_objects(f);
        obj(0, 0, 0, 3);
        obj(1, 4, 2, 2, 0x0800);
        expect(6, 255, 0, 0, "a transparent OBJ-window dot must lift like any OBJ");
        obj(1, 4, 1, 2, 0x0800);
        expect(6, 0, 0, 255, "an opaque OBJ-window dot must leave the OBJ pixel alone");
        disable_all_objects(f);
        store16(&f.io[0x50], 0x0100);  // BG0 is a 2nd target.
        store16(&f.io[0x52], 0x0808);
        obj(0, 0, 0, 3, 0x0400);
        obj(1, 4, 2, 2);
        expect(6, 132, 0, 132, "a lifted semi-transparent OBJ must blend with the BG it now covers");
        store16(&f.io[0x50], 0);
    }
    f.ppu.set_view_margins(0, 0, 0, 0);
}

int portrait_tiles(int bg, int, int y, uint16_t* tile) {
    if (bg != 1) return 0;
    *tile = y < 0 ? 1 : 2;
    return gba::kWsTilemapReplace;
}

void test_authored_portrait_geometry_and_composition() {
    const auto fit = gbarecomp::compute_adaptive_presentation_layout(540, 960, 240, 427);
    const auto tiny = gbarecomp::compute_adaptive_presentation_layout(180, 320, 240, 427);
    const auto cap = gbarecomp::compute_adaptive_presentation_layout(1000, 300, 240, 427);
    if (fit.x || fit.y || fit.width != 540 || fit.height != 960 || fit.integer_scale ||
        tiny.width != 180 || tiny.height != 320 || cap.width != 169 || cap.height != 300) {
        std::fprintf(stderr, "adaptive presenter left a reduced-ratio border or failed downscale\n"); std::exit(1);
    }
    using gbarecomp::resize_driven_view_geometry;
    constexpr uint32_t kEngineW = gba::GbaPpu::kMaxRenderWidth;
    constexpr uint32_t kEngineH = gba::GbaPpu::kMaxRenderHeight;
    auto geometry = resize_driven_view_geometry(540, 960, 569, 854, kEngineW, kEngineH);
    if (geometry.width != 240 || geometry.height != 427 ||
        geometry.extra_top != 133 || geometry.extra_bottom != 134 ||
        resize_driven_view_geometry(540, 960, 569, 160, kEngineW, kEngineH).height != 160 ||
        resize_driven_view_geometry(1, 100000, 569, 854, kEngineW, kEngineH).height != 854 ||
        resize_driven_view_geometry(0, 960, 569, 854, kEngineW, kEngineH).height != 160) {
        std::fprintf(stderr, "portrait aspect/capability policy failed\n"); std::exit(1);
    }
    Fixture f;
    constexpr uint16_t dispcnt = 0x6200; // BG1, native rectangular window.
    store16(&f.io[0x0a], 0x0180); // 256-color BG1, screen block 1.
    store16(&f.io[0x40], 240); store16(&f.io[0x44], 160);
    store16(&f.io[0x48], 0x1f); store16(&f.io[0x4a], 1); // Emerald WINOUT.
    std::fill_n(f.vram.data(), 64, 3);
    std::fill_n(f.vram.data() + 64, 64, 1);
    std::fill_n(f.vram.data() + 128, 64, 2);
    store16(&f.pal[2], 31); store16(&f.pal[4], 31 << 5); store16(&f.pal[6], 31 << 10);
    f.ppu.render(f.rgb.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    f.ppu.set_view_margins(0, 0, 133, 134);
    std::vector<uint8_t> image(f.ppu.render_bytes());
    f.ppu.render(image.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    expect_pixel(image.data(), 0, 0, 0, "unauthorized portrait rows must be black");
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_tilemap_provider = portrait_tiles;
    f.ppu.render(image.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    expect_pixel(image.data(), 255, 0, 0, "top authored row");
    expect_pixel(image.data() + 426 * 240 * 3, 0, 255, 0, "bottom authored row");
    if (std::memcmp(image.data() + 133 * 240 * 3, f.rgb.data(), f.rgb.size())) {
        std::fprintf(stderr, "portrait changed native center\n"); std::exit(1);
    }
    for (unsigned y = 0; y < 160; ++y)
        f.ppu.render_scanline(y, dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    f.ppu.mark_framebuffer_latched();
    if (std::memcmp(f.ppu.latched_framebuffer(), image.data(), image.size()) || f.ppu.frame_count() != 0) {
        std::fprintf(stderr, "portrait live scanout differs or changed guest timing\n"); std::exit(1);
    }
    gbarecomp::debug::SnapshotWriter writer;
    f.ppu.serialize(writer);
    test_gpu::Ppu loaded;
    gbarecomp::debug::SnapshotReader reader(writer.buffer().data(), writer.size());
    loaded.deserialize(reader);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (!reader.ok() || reader.remaining() || loaded.has_latched_framebuffer() || loaded.native_draw_frame()) {
        std::fprintf(stderr, "portrait snapshot retained GPU presentation\n"); std::exit(1);
    }
    std::array<uint8_t,gba::GbaPpu::kFramebufferBytes> rebuilt{};
    loaded.render(rebuilt.data(),dispcnt,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    if (std::memcmp(rebuilt.data(),f.rgb.data(),f.rgb.size())) {
        std::fprintf(stderr, "portrait snapshot reconstruction changed native pixels\n"); std::exit(1);
    }
#else
    if (!reader.ok() || reader.remaining() || std::memcmp(loaded.latched_framebuffer(), f.rgb.data(), f.rgb.size())) {
        std::fprintf(stderr, "portrait savestate did not preserve native payload\n"); std::exit(1);
    }
#endif
    gba::g_ws_pillarbox = 1;
    f.ppu.render(image.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    expect_pixel(image.data(), 0, 0, 0, "portrait native-scene fallback top");
    expect_pixel(image.data() + 426 * 240 * 3, 0, 0, 0, "portrait native-scene fallback bottom");
    gba::g_ws_pillarbox = 0;
    gba::g_ws_authored_margin_layers = 0;
    gba::g_ws_tilemap_provider = nullptr;
}

int ui_xy_fixture(int bg, int x, int y, int* sx, int* sy) {
    if (bg != 0) return 0;
    if (x < 8 && y >= -8 && y < 0) { *sx = x; *sy = y + 8; return 1; }
    return -1;
}

void test_authored_ui_xy_uses_source_window_and_effects() {
    Fixture f;
    // Red BG0 in a native window, with 50% darkening. WINOUT disables it.
    store16(&f.io[8], 0x0180);
    store16(&f.io[0x40], 240); store16(&f.io[0x44], 160);
    store16(&f.io[0x48], 0x21); store16(&f.io[0x4a], 0);
    store16(&f.io[0x50], 0xC1); store16(&f.io[0x54], 8);
    store16(&f.pal[2], 31);
    std::fill_n(f.vram.data(), 64, 1);
    constexpr uint16_t dispcnt = 0x2100;
    gba::g_ws_bg_xy_provider = ui_xy_fixture;
    gba::g_ws_bg_xy_provider_layers = 1;
    f.ppu.render(f.rgb.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 132, 0, 0, "native render ignored XY enhancement");
    gba::g_ws_tilemap_provider = portrait_tiles;
    gba::g_ws_authored_margin_layers = 1;
    f.ppu.set_view_margins(0, 0, 8, 0);
    std::vector<uint8_t> image(f.ppu.render_bytes());
    f.ppu.render(image.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    expect_pixel(image.data(), 132, 0, 0, "relocated UI uses native window and brightness");
    expect_pixel(image.data() + 8 * 240 * 3, 0, 0, 0, "relocated UI leaves no native duplicate");
    gba::g_ws_bg_xy_provider = nullptr;
    gba::g_ws_bg_xy_provider_layers = 0xf;
    gba::g_ws_tilemap_provider = nullptr;
    gba::g_ws_authored_margin_layers = 0;
}

void test_extended_view_geometry_and_clamp() {
    test_gpu::Ppu ppu;
    ppu.set_view_margins(24, 24, 0, 0);
    if (ppu.render_width() != 288 || ppu.render_height() != 160 ||
        ppu.view_extra_left() != 24 || ppu.view_extra_right() != 24) {
        std::fprintf(stderr, "extended-view 288x160 geometry mismatch\n");
        std::exit(1);
    }

    ppu.set_view_margins(72, 72, 0, 0);
    if (ppu.render_width() != 384 || ppu.view_extra_left() != 72 ||
        ppu.view_extra_right() != 72) {
        std::fprintf(stderr, "extended-view 384x160 geometry mismatch\n");
        std::exit(1);
    }

    ppu.set_view_margins(120, 120, 0, 0);
    if (ppu.render_width() != 480) {
        std::fprintf(stderr, "extended-view 480x160 capacity mismatch\n");
        std::exit(1);
    }

    ppu.set_view_margins(164, 165, 0, 0);
    if (ppu.render_width() != 569 || ppu.view_extra_left() != 164 ||
        ppu.view_extra_right() != 165) {
        std::fprintf(stderr, "32:9 odd-width geometry mismatch\n");
        std::exit(1);
    }
    ppu.set_view_margins(324, 325, 0, 0);
    if (ppu.render_width() != 889 || ppu.view_extra_left() != 324 ||
        ppu.view_extra_right() != 325 || ppu.render_bytes() != 889u * 160u * 3u) {
        std::fprintf(stderr, "50:9 odd-width geometry mismatch\n");
        std::exit(1);
    }
    static_assert(gba::GbaPpu::kMaxExtraX == 520 &&
                  gba::GbaPpu::kMaxRenderWidth == 1280,
                   "engine horizontal capacity must cover 50:9 at 208 lines");
    ppu.set_view_margins(1000, 1000, 7, 9);
    if (ppu.render_width() != gba::GbaPpu::kMaxRenderWidth ||
        ppu.view_extra_left() != gba::GbaPpu::kMaxExtraX ||
        ppu.view_extra_right() != gba::GbaPpu::kMaxExtraX ||
        ppu.render_height() != 176 ||
        ppu.view_extra_top() != 7 || ppu.view_extra_bottom() != 9) {
        std::fprintf(stderr, "extended-view clamp mismatch\n");
        std::exit(1);
    }
}

void test_extended_view_capability_policy() {
    using gbarecomp::resolve_view_geometry;
    constexpr uint32_t kEngineMax = gba::GbaPpu::kMaxRenderWidth;

    auto g = resolve_view_geometry(288, 240, false, kEngineMax);
    if (g.width != 240 || g.extra_left != 0 || g.extra_right != 0) {
        std::fprintf(stderr, "unsupported extended view was not inert\n");
        std::exit(1);
    }
    g = resolve_view_geometry(288, 320, false, kEngineMax);
    if (g.width != 288 || g.extra_left != 24 || g.extra_right != 24) {
        std::fprintf(stderr, "opted-in 288x160 geometry mismatch\n");
        std::exit(1);
    }
    g = resolve_view_geometry(368, 320, false, kEngineMax);
    if (g.width != 320 || g.extra_left != 40 || g.extra_right != 40) {
        std::fprintf(stderr, "per-game maximum was not enforced\n");
        std::exit(1);
    }
    g = resolve_view_geometry(384, 480, false, kEngineMax);
    if (g.width != 384 || g.extra_left != 72 || g.extra_right != 72) {
        std::fprintf(stderr, "opted-in 384x160 geometry mismatch\n");
        std::exit(1);
    }
    g = resolve_view_geometry(480, 480, false, kEngineMax);
    if (g.width != 480 || g.extra_left != 120 || g.extra_right != 120) {
        std::fprintf(stderr, "opted-in 480x160 geometry mismatch\n");
        std::exit(1);
    }
    g = resolve_view_geometry(600, 600, false, kEngineMax);
    if (g.width != 600 || g.extra_left != 180 || g.extra_right != 180) {
        std::fprintf(stderr, "opted-in 600x160 geometry mismatch\n");
        std::exit(1);
    }
    g = resolve_view_geometry(889, 896, false, kEngineMax);
    if (g.width != 889 || g.extra_left != 324 || g.extra_right != 325) {
        std::fprintf(stderr, "opted-in 50:9 889x160 geometry mismatch\n");
        std::exit(1);
    }
    g = resolve_view_geometry(2000, 2000, false, kEngineMax);
    if (g.width != 1280 || g.extra_left != 520 || g.extra_right != 520) {
        std::fprintf(stderr, "1280x160 engine capacity was not enforced\n");
        std::exit(1);
    }
    g = resolve_view_geometry(2000, 896, false, kEngineMax);
    if (g.width != 896) {
        std::fprintf(stderr, "existing 896px game ceiling was not preserved\n");
        std::exit(1);
    }
    g = resolve_view_geometry(2000, 569, false, kEngineMax);
    if (g.width != 569) {
        std::fprintf(stderr, "per-game 32:9 maximum was not enforced\n");
        std::exit(1);
    }
    g = resolve_view_geometry(288, 240, true, kEngineMax);
    if (g.width != 288) {
        std::fprintf(stderr, "development override did not bypass capability\n");
        std::exit(1);
    }
    g = resolve_view_geometry(285, 320, false, kEngineMax);
    if (g.width != 285 || g.extra_left != 22 || g.extra_right != 23) {
        std::fprintf(stderr, "odd extended-view split mismatch\n");
        std::exit(1);
    }

    const int legacy_extra[] = {0, 20, 22, 24, 40, 72, 120};
    const int expected_width[] = {240, 280, 284, 288, 320, 384, 480};
    for (std::size_t i = 0; i < std::size(legacy_extra); ++i) {
        int width = 0;
        if (!gbarecomp::legacy_extra_to_view_width(legacy_extra[i], &width) ||
            width != expected_width[i]) {
            std::fprintf(stderr, "legacy widescreen conversion mismatch\n");
            std::exit(1);
        }
    }
    int ignored = 0;
    if (gbarecomp::legacy_extra_to_view_width(-1, &ignored) ||
        gbarecomp::legacy_extra_to_view_width(
            std::numeric_limits<int>::max(), &ignored)) {
        std::fprintf(stderr, "legacy widescreen overflow was accepted\n");
        std::exit(1);
    }
}

void test_resize_driven_view_policy() {
    using gbarecomp::resize_driven_view_width;
    struct Case { int w; int h; uint32_t max; uint32_t expected; };
    const Case cases[] = {
        {720, 480, 480, 240}, {3440, 1440, 480, 382},
        {2560, 1080, 480, 379}, {1920, 1080, 320, 284},
        {800, 1200, 480, 240}, {10000, 1000, 480, 480},
        {0, 0, 480, 240},
    };
    for (const Case& c : cases) {
        if (resize_driven_view_width(c.w, c.h, c.max, 480) != c.expected) {
            std::fprintf(stderr, "resize-driven view policy mismatch\n");
            std::exit(1);
        }
    }
    // Engine capacity: a 50:9 drawable reaches 889 only when the game allows
    // it; games validated at narrower ceilings keep their clamp.
    constexpr uint32_t kEngineMax = gba::GbaPpu::kMaxRenderWidth;
    const Case wide_cases[] = {
        {5000, 900, 896, 889}, {5000, 900, 576, 576}, {5000, 900, 569, 569},
        {5000, 900, 480, 480}, {20000, 900, 2000, 1280}, {3840, 1080, 896, 569},
    };
    for (const Case& c : wide_cases) {
        if (resize_driven_view_width(c.w, c.h, c.max, kEngineMax) != c.expected) {
            std::fprintf(stderr, "resize-driven wide view policy mismatch %dx%d max %u\n",
                         c.w, c.h, c.max);
            std::exit(1);
        }
    }
    const auto wide_geometry =
        gbarecomp::resize_driven_view_geometry(5000, 900, 896, 160, kEngineMax,
                                               gba::GbaPpu::kMaxRenderHeight);
    if (wide_geometry.width != 889 || wide_geometry.extra_left != 324 ||
        wide_geometry.extra_right != 325 || wide_geometry.height != 160) {
        std::fprintf(stderr, "resize-driven 50:9 geometry mismatch\n");
        std::exit(1);
    }
}

void test_extended_view_preserves_authentic_center() {
    Fixture f;
    const uint16_t dispcnt = 0x0100;  // Mode 0, BG0.
    store16(&f.io[0x08], 0x0180);     // 256 colors, screen block 1.
    store16(&f.io[0x10], 13);         // Non-tile-aligned horizontal scroll.
    store16(&f.io[0x12], 5);          // Non-tile-aligned vertical scroll.

    // Give every texel and palette entry a deterministic nontrivial value so
    // the comparison covers tile selection, scrolling, and RGB conversion.
    for (std::size_t i = 0; i < 64; ++i) f.vram[i] = static_cast<uint8_t>(i + 1);
    for (std::size_t i = 0; i < 32u * 32u; ++i)
        store16(&f.vram[0x800 + i * 2], static_cast<uint16_t>(i & 1u));
    for (unsigned i = 1; i < 256; ++i)
        store16(&f.pal[i * 2], static_cast<uint16_t>(
            (i & 31u) | (((i * 3u) & 31u) << 5) | (((i * 7u) & 31u) << 10)));

    std::vector<uint8_t> authentic(gba::GbaPpu::kFramebufferBytes, 0);
    f.ppu.render(authentic.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());

    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    const std::size_t authentic_stride = gba::GbaPpu::kScreenWidth * 3u;
    for (const uint32_t extra : {24u, 72u, 120u, 168u, 324u, gba::GbaPpu::kMaxExtraX}) {
        f.ppu.set_view_margins(extra, extra, 0, 0);
        std::fill(wide.begin(), wide.end(), 0);
        f.ppu.render(wide.data(), dispcnt, f.io.data(), f.vram.data(),
                     f.oam.data(), f.pal.data());
        const std::size_t wide_stride = f.ppu.render_width() * 3u;
        for (uint32_t y = 0; y < gba::GbaPpu::kScreenHeight; ++y) {
            const uint8_t* got = wide.data() +
                y * wide_stride + extra * 3u;
            const uint8_t* expected = authentic.data() + y * authentic_stride;
            if (std::memcmp(got, expected, authentic_stride) != 0) {
                std::fprintf(stderr,
                             "extended-view %ux160 center differs from "
                             "authentic row %u\n",
                             f.ppu.render_width(), y);
                std::exit(1);
            }
            // Margins continue the 256-pixel-wrapping BG0 map out to the full
            // render width: every margin column whose wrapped map X is also
            // visible natively must match that native column. This covers the
            // outermost columns of the widest (engine-capacity) render.
            for (uint32_t x = 0; x < f.ppu.render_width(); ++x) {
                const int hx = static_cast<int>(x) - static_cast<int>(extra);
                const int map_x = ((hx + 13) % 256 + 256) % 256;
                const int native_x = map_x - 13;
                if (native_x < 0 || native_x >= static_cast<int>(gba::GbaPpu::kScreenWidth))
                    continue;
                if (std::memcmp(wide.data() + y * wide_stride + x * 3u,
                                expected + static_cast<std::size_t>(native_x) * 3u, 3) != 0) {
                    std::fprintf(stderr,
                                 "extended-view %ux160 margin column %u row %u "
                                 "does not continue the BG map\n",
                                 f.ppu.render_width(), x, y);
                    std::exit(1);
                }
            }
        }
    }
}

void test_extended_bg_sample_remap_is_opt_in_and_native_inert() {
    Fixture f;
    const uint16_t dispcnt = 0x0100;  // Mode 0, BG0.
    store16(&f.io[0x08], 0x0180);     // 256 colors, screen block 1.
    std::fill_n(&f.vram[0], 64, 1);   // Tile 0: red.
    std::fill_n(&f.vram[64], 64, 2);  // Tile 1: blue.
    store16(&f.vram[0x800], 0);       // Authentic hardware X=0.
    store16(&f.vram[0x800 + 29 * 2], 1);  // Wrapped wide X=-24.
    store16(&f.pal[0], 0x03E0);       // Green backdrop.
    store16(&f.pal[2], 0x001F);       // Red tile 0.
    store16(&f.pal[4], 0x7C00);       // Blue tile 1.

    gba::g_ws_bg_x_provider = test_bg_x_provider;
    gba::g_ws_bg_x_provider_layers = 0xFu;
    g_bg_x_provider_calls = 0;
    f.ppu.render(f.rgb.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    if (g_bg_x_provider_calls != 0) {
        std::fprintf(stderr, "native renderer called wide BG remap provider\n");
        std::exit(1);
    }
    expect_pixel(f.rgb.data(), 255, 0, 0,
                 "native BG changed by wide remap provider");

    f.ppu.set_view_margins(24, 24, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    f.ppu.render(wide.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    if (g_bg_x_provider_calls == 0) {
        std::fprintf(stderr, "wide renderer did not call BG remap provider\n");
        std::exit(1);
    }
    expect_pixel(wide.data(), 255, 0, 0,
                 "wide BG remap did not sample authentic X");
    expect_pixel(wide.data() + 24u * 3u, 0, 255, 0,
                 "wide BG suppress did not expose backdrop");

    g_bg_x_provider_calls = 0;
    gba::g_ws_bg_x_provider_layers = 0;
    f.ppu.render(wide.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    if (g_bg_x_provider_calls != 0) {
        std::fprintf(stderr, "wide renderer ignored BG provider layer mask\n");
        std::exit(1);
    }
    gba::g_ws_bg_x_provider_layers = 0xFu;
    gba::g_ws_bg_x_provider = nullptr;
}

void test_extended_view_snapshot_latch_policy() {
    constexpr std::size_t kPpuHeaderBytes = 3u * 4u + 2u + 8u + 1u;
    constexpr std::size_t kSnapshotBytes =
        kPpuHeaderBytes + gba::GbaPpu::kFramebufferBytes;

#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    const auto check=[](bool pass,const char* why) {
        if (!pass) { std::fprintf(stderr,"%s\n",why); std::exit(1); }
    };
    for (unsigned width : {240u,480u}) {
        Fixture f;
        const unsigned left=(width-240u)/2u;
        f.ppu.set_view_margins(left,left,0,0);
        set_bg2_identity(f); disable_all_objects(f);
        for (unsigned pixel=0;pixel<240u*160u;++pixel)
            store16(f.vram.data()+pixel*2u,0x001Fu);
        f.ppu.latch_framebuffer(0x0403,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
        check(f.ppu.has_latched_framebuffer(),"GPU snapshot fixture has no complete frame");
        const auto reads=f.ppu.native_pixel_reads();
        gbarecomp::debug::SnapshotWriter before;
        f.ppu.serialize(before);
        check(f.ppu.native_pixel_reads()==reads,"serialization requested GPU pixels");
        expect_pixel(f.ppu.latched_framebuffer()+left*3u,255,0,0,"snapshot fixture native center");
        const auto observed_reads=f.ppu.native_pixel_reads();
        gbarecomp::debug::SnapshotWriter observed;
        f.ppu.serialize(observed);
        check(before.buffer()==observed.buffer() && f.ppu.native_pixel_reads()==observed_reads,
              "GPU observation changed serialized guest state");
        check(before.size()==kSnapshotBytes && before.buffer()[kPpuHeaderBytes-1u]==0,
              "native snapshot presentation header changed");
        check(std::all_of(before.buffer().begin()+kPpuHeaderBytes,before.buffer().end(),
                          [](uint8_t byte){return byte==0;}),
              "native snapshot retained RGB presentation bytes");

        test_gpu::Ppu loaded;
        loaded.set_view_margins(left,left,0,0);
        gbarecomp::debug::SnapshotReader reader(before.buffer().data(),before.size());
        loaded.deserialize(reader);
        check(reader.ok() && reader.remaining()==0 && !loaded.has_latched_framebuffer() &&
              !loaded.native_draw_frame() && loaded.native_pixel_reads()==0 && loaded.render_width()==width,
              "native snapshot load retained presentation or changed view policy");
        loaded.latch_framebuffer(0x0403,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
        check(loaded.has_latched_framebuffer(),"native snapshot image did not regenerate");
        expect_pixel(loaded.latched_framebuffer()+left*3u,255,0,0,"snapshot reconstructed native center");
    }
#else
    // Native serialization remains the historical fixed header followed by the
    // contiguous 240x160 latch, byte for byte.
    test_gpu::Ppu native;
    uint8_t* native_latch = const_cast<uint8_t*>(native.latched_framebuffer());
    for (std::size_t i = 0; i < gba::GbaPpu::kFramebufferBytes; ++i)
        native_latch[i] = static_cast<uint8_t>((i * 17u + 11u) & 0xFFu);
    native.mark_framebuffer_latched();
    gbarecomp::debug::SnapshotWriter native_writer;
    native.serialize(native_writer);
    std::vector<uint8_t> historical(kSnapshotBytes, 0);
    historical[kPpuHeaderBytes - 1u] = 1u;
    std::memcpy(historical.data() + kPpuHeaderBytes, native_latch,
                gba::GbaPpu::kFramebufferBytes);
    if (native_writer.buffer() != historical) {
        std::fprintf(stderr, "native PPU snapshot bytes changed\n");
        std::exit(1);
    }

    // A 480-wide latch must serialize the authentic center row-by-row, not the
    // first 240x160 bytes of its wider row-major allocation.
    test_gpu::Ppu wide;
    wide.set_view_margins(120, 120, 0, 0);
    uint8_t* wide_latch = const_cast<uint8_t*>(wide.latched_framebuffer());
    for (uint32_t y = 0; y < wide.render_height(); ++y) {
        for (uint32_t x = 0; x < wide.render_width(); ++x) {
            for (uint32_t channel = 0; channel < 3; ++channel) {
                wide_latch[(static_cast<std::size_t>(y) * wide.render_width() + x) *
                               3u + channel] =
                    static_cast<uint8_t>((y * 7u + x * 3u + channel) & 0xFFu);
            }
        }
    }
    wide.mark_framebuffer_latched();
    gbarecomp::debug::SnapshotWriter wide_writer;
    wide.serialize(wide_writer);
    if (wide_writer.size() != kSnapshotBytes) {
        std::fprintf(stderr, "wide PPU snapshot layout size changed\n");
        std::exit(1);
    }
    const uint8_t* payload = wide_writer.buffer().data() + kPpuHeaderBytes;
    constexpr std::size_t kNativeStride = gba::GbaPpu::kScreenWidth * 3u;
    for (uint32_t y = 0; y < gba::GbaPpu::kScreenHeight; ++y) {
        const uint8_t* expected = wide_latch +
            (static_cast<std::size_t>(y) * wide.render_width() + 120u) * 3u;
        if (std::memcmp(payload + y * kNativeStride, expected,
                        kNativeStride) != 0) {
            std::fprintf(stderr, "wide snapshot center crop failed at row %u\n", y);
            std::exit(1);
        }
    }

    // Native loads retain the stored center latch. Wide loads consume the same
    // fixed payload but invalidate it because no serialized margin pixels exist.
    test_gpu::Ppu native_loaded;
    gba::g_ws_pillarbox = 0;
    gba::g_ws_pillarbox_left = 7;
    gba::g_ws_pillarbox_right = 9;
    gbarecomp::debug::SnapshotReader native_reader(
        wide_writer.buffer().data(), wide_writer.size());
    native_loaded.deserialize(native_reader);
    if (!native_reader.ok() || native_reader.remaining() != 0 ||
        !native_loaded.has_latched_framebuffer() ||
        std::memcmp(native_loaded.latched_framebuffer(), payload,
                    gba::GbaPpu::kFramebufferBytes) != 0) {
        std::fprintf(stderr, "wide-to-native snapshot latch restore failed\n");
        std::exit(1);
    }
    if (gba::g_ws_pillarbox != 0 || gba::g_ws_pillarbox_left != 7 ||
        gba::g_ws_pillarbox_right != 9) {
        std::fprintf(stderr, "native snapshot load changed margin policy\n");
        std::exit(1);
    }

    test_gpu::Ppu wide_loaded;
    wide_loaded.set_view_margins(120, 120, 0, 0);
    gba::g_ws_authored_margin_layers = 0;
    gba::g_ws_pillarbox = 0;
    gba::g_ws_pillarbox_left = 1;
    gba::g_ws_pillarbox_right = 1;
    gbarecomp::debug::SnapshotReader wide_reader(
        wide_writer.buffer().data(), wide_writer.size());
    wide_loaded.deserialize(wide_reader);
    if (!wide_reader.ok() || wide_reader.remaining() != 0 ||
        wide_loaded.has_latched_framebuffer() || gba::g_ws_pillarbox != 1 ||
        gba::g_ws_pillarbox_left != 0 || gba::g_ws_pillarbox_right != 0) {
        std::fprintf(stderr, "wide snapshot presentation latch was not invalidated\n");
        std::exit(1);
    }
    gba::g_ws_pillarbox = 0;

    // A self-sufficient game provider can explicitly authorize immediate
    // margin reconstruction from restored guest state. This must not weaken
    // the established default used by MMZ and the generic sidecar above.
    test_gpu::Ppu authored_loaded;
    authored_loaded.set_view_margins(120, 120, 0, 0);
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_pillarbox = 0;
    gbarecomp::debug::SnapshotReader authored_reader(
        wide_writer.buffer().data(), wide_writer.size());
    authored_loaded.deserialize(authored_reader);
    if (!authored_reader.ok() || authored_reader.remaining() != 0 ||
        authored_loaded.has_latched_framebuffer() || gba::g_ws_pillarbox != 0) {
        std::fprintf(stderr,
                     "authored margin provider was pillarboxed after restore\n");
        std::exit(1);
    }
    gba::g_ws_authored_margin_layers = 0;
#endif
}

void test_extended_view_obj_x_is_explicitly_opt_in() {
    Fixture f;
    for (std::size_t i = 0; i < 128; ++i)
        store16(&f.oam[i * 8], 0x0200);  // Disable every OBJ.
    store16(&f.oam[0], 0x0000);          // Enable OBJ 0 at Y=0.
    store16(&f.oam[2], 0x0100);          // Raw 9-bit X=256.
    store16(&f.oam[4], 0x0000);          // 4bpp tile 0, OBJ palette 0.
    f.vram[0x10000] = 0x11;              // First two texels use color 1.
    store16(&f.pal[0x202], 0x001F);      // OBJ color 1 = red.

    gba::g_ws_obj_x_provider = test_positive_obj_x;
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    // The faithful renderer must ignore the extended-view provider.
    expect_pixel(f.rgb.data(), 0, 0, 0, "faithful OBJ X remained signed");

    f.ppu.set_view_margins(24, 24, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    f.ppu.render(wide.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    const std::size_t extended_x = (256u + 24u) * 3u;
    expect_pixel(wide.data() + extended_x, 255, 0, 0,
                 "opted-in extended OBJ X");
    gba::g_ws_obj_x_provider = nullptr;
}

void test_obj_only_palette_backdrop_is_not_policy_black() {
    Fixture f;
    for (std::size_t i = 0; i < 128; ++i)
        store16(&f.oam[i * 8], 0x0200);  // Disable every OBJ.
    store16(&f.pal[0], 0x03E0);          // Backdrop = green.
    f.ppu.set_view_margins(24, 24, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);

    gba::g_ws_pillarbox = 1;
    gba::g_ws_pillarbox_left = 1;
    gba::g_ws_pillarbox_right = 1;
    f.ppu.render(wide.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 0, 255, 0,
                 "OBJ-only left palette backdrop");
    expect_pixel(wide.data() + (287u * 3u), 0, 255, 0,
                 "OBJ-only right palette backdrop");

    // The exception is deliberately narrow: once a regular BG is enabled,
    // the normal fail-closed policy still protects unauthored margin samples.
    std::fill(wide.begin(), wide.end(), 0);
    f.ppu.render(wide.data(), 0x1100, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 0, 0, 0,
                 "regular-BG margin remained policy black");
    gba::g_ws_pillarbox = 0;
    gba::g_ws_pillarbox_left = 0;
    gba::g_ws_pillarbox_right = 0;
}

void test_extended_view_obj_attr_x_is_explicitly_opt_in() {
    Fixture f;
    for (std::size_t i = 0; i < 128; ++i)
        store16(&f.oam[i * 8], 0x0200);
    store16(&f.oam[0], 0x0000);
    store16(&f.oam[2], 10);
    store16(&f.oam[4], 0);
    f.vram[0x10000] = 0x11;
    store16(&f.pal[0x202], 0x001F);

    g_obj_attr_provider_calls = 0;
    gba::g_ws_obj_attr_x_provider = test_obj_attr_x;
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    if (g_obj_attr_provider_calls != 0) {
        std::fprintf(stderr, "native renderer called OBJ attribute provider\n");
        std::exit(1);
    }
    expect_pixel(f.rgb.data() + 10u * 3u, 255, 0, 0,
                 "native OBJ moved by attribute provider");

    f.ppu.set_view_margins(24, 24, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    f.ppu.render(wide.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    if (g_obj_attr_provider_calls == 0) {
        std::fprintf(stderr, "wide renderer skipped OBJ attribute provider\n");
        std::exit(1);
    }
    expect_pixel(wide.data() + (24u + 260u) * 3u, 255, 0, 0,
                 "attribute-aware HUD OBJ placement");
    gba::g_ws_obj_attr_x_provider = nullptr;
}

void test_extended_view_obj_native_clip_is_opt_in() {
    Fixture f;
    disable_all_objects(f);
    // OBJ 0: parked just off the native left edge (signed 9-bit X = -4), the
    // idiom games use to hide sprites. Vanilla wide draws its colored texels
    // in the left margin; the opt-in clip must not.
    store16(&f.oam[0], 0x0000);
    store16(&f.oam[2], 0x01FC);
    store16(&f.oam[4], 0x0000);
    // OBJ 1: fully inside the native viewport at X=8; must be unaffected.
    store16(&f.oam[8], 0x0000);
    store16(&f.oam[10], 8);
    store16(&f.oam[12], 0x0000);
    f.vram[0x10000] = 0x11;          // Tile 0: first two texels use color 1.
    store16(&f.pal[0x202], 0x001F);  // OBJ color 1 = red.

    f.ppu.set_view_margins(24, 24, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    f.ppu.render(wide.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data() + (24u - 4u) * 3u, 255, 0, 0,
                 "vanilla wide margin OBJ");
    expect_pixel(wide.data() + (24u + 8u) * 3u, 255, 0, 0,
                 "vanilla wide center OBJ");

    gba::g_ws_obj_native_clip = 1;
    std::fill(wide.begin(), wide.end(), 0);
    f.ppu.render(wide.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data() + (24u - 4u) * 3u, 0, 0, 0,
                 "clipped margin OBJ leaked into margin");
    expect_pixel(wide.data() + (24u + 8u) * 3u, 255, 0, 0,
                 "clip altered native-viewport OBJ");
    gba::g_ws_obj_native_clip = 0;

    // The faithful native renderer must be inert to the flag.
    gba::g_ws_obj_native_clip = 1;
    f.ppu.set_view_margins(0, 0, 0, 0);
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data() + 8u * 3u, 255, 0, 0,
                 "native render changed by OBJ clip flag");
    gba::g_ws_obj_native_clip = 0;
}

int world_bounds_row(int y, int* left, int* right) {
    *left = y < 8 ? -2 : 0;
    *right = y < 8 ? 244 : 0;
    return 1;
}
int screen_space_object_one(int index, uint16_t, uint16_t, uint16_t, int* x) {
    if (index != 1) return 0;
    *x = -20;
    return gba::kWsObjScreenSpace;
}

// A world OBJ parked past the room edge must not show in the margin, dot by
// dot; the native screen and screen-space OBJs are untouched.
void test_world_bounds_clip_only_margin_world_objects() {
    Fixture f;
    disable_all_objects(f);
    std::fill_n(f.vram.begin() + 0x10000, 32, 0x11);
    store16(&f.pal[0x202], 0x001f);
    const auto obj = [&](int index, int x, int y) {
        store16(&f.oam[index * 8], static_cast<uint16_t>(y));
        store16(&f.oam[index * 8 + 2], static_cast<uint16_t>(x & 511));
        store16(&f.oam[index * 8 + 4], 0);
    };
    obj(0, -4, 0);     // Left edge: two margin dots inside the world.
    obj(1, 100, 0);    // Placed at -20 as a screen-space OBJ.
    obj(2, 238, 0);    // Right edge: native dots plus margin dots to 243.
    obj(3, -4, 16);    // A row outside the world.
    gba::g_ws_obj_attr_x_provider = &screen_space_object_one;
    gba::g_ws_obj_world_bounds_provider = &world_bounds_row;
    f.ppu.set_view_margins(24, 24, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    f.ppu.render(wide.data(), 0x1040, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    const auto expect = [&](int x, int y, bool drawn, const char* label) {
        expect_pixel(wide.data() + (y * 288 + 24 + x) * 3, drawn ? 255 : 0, 0, 0, label);
    };
    expect(-3, 0, false, "world OBJ leaked past the left world edge");
    expect(-2, 0, true, "world bounds removed an OBJ dot inside the world");
    expect(0, 0, true, "world bounds changed the native screen");
    expect(-20, 0, true, "world bounds clipped a screen-space OBJ");
    expect(243, 0, true, "world bounds removed a right-margin dot inside the world");
    expect(244, 0, false, "world OBJ leaked past the right world edge");
    expect(-2, 16, false, "world OBJ leaked on a row outside the world");
    expect(0, 16, true, "an empty world row must not clip the native screen");
    gba::g_ws_obj_world_bounds_provider = nullptr;
    gba::g_ws_obj_attr_x_provider = nullptr;
    f.ppu.set_view_margins(0, 0, 0, 0);
}

bool margin_object_semitransparent = false;
const gba::WsMarginObjPixel* margin_object_row(int, int* left, int* width) {
    static std::array<gba::WsMarginObjPixel, 288> row;
    row.fill({0x001f, 2, 0, margin_object_semitransparent});
    *left = -24; *width = 288;
    return row.data();
}

void test_authored_margin_objects_preserve_center_and_depth() {
    Fixture f;
    disable_all_objects(f);
    store16(&f.io[0x08], 0x0181); // 8bpp BG0, priority 1, map block 1
    std::fill_n(f.vram.begin(), 64, 1);
    store16(&f.pal[2], 0x7c00); // blue foreground
    f.ppu.set_view_margins(24,24,0,0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    gba::g_ws_obj_margin_provider = margin_object_row;
    f.ppu.render(wide.data(),0x1100,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),0,0,255,"margin NPC must stay behind foreground BG");
    store16(&f.io[0x08], 0x0183); // BG moves behind NPC
    f.ppu.render(wide.data(),0x1100,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),255,0,0,"authored margin NPC missing");
    expect_pixel(wide.data()+24*3,0,0,255,"authored NPC altered native center");
    expect_pixel(wide.data()+264*3,255,0,0,"right margin NPC missing");
    // Emerald's ordinary field window: all world layers inside the native
    // viewport, only BG0 in WINOUT. Decoded NPC pixels must survive this final
    // compositor gate when the game explicitly authors its margin layers.
    store16(&f.io[0x40],0x00ff); store16(&f.io[0x44],0x00ff);
    store16(&f.io[0x48],0x001f); store16(&f.io[0x4a],0x0001);
    f.ppu.render(wide.data(),0x3100,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),0,0,255,"default OBJ margin ignored native window policy");
    gba::g_ws_authored_margin_layers = 1;
    f.ppu.render(wide.data(),0x3100,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),255,0,0,"WINOUT culled authored NPC margin");
    expect_pixel(wide.data()+24*3,0,0,255,"authored NPC window policy leaked into native center");
    gba::g_ws_authored_margin_layers = 0;
    margin_object_semitransparent = true;
    store16(&f.io[0x50], 0x0100); // BG0 is second target; OBJ mode forces alpha.
    store16(&f.io[0x52], 0x0808);
    f.ppu.render(wide.data(),0x1100,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),132,0,132,"authored semitransparent OBJ lost alpha");
    expect_pixel(wide.data()+24*3,0,0,255,"authored alpha changed native center");
    // Authored weather remains semi-transparent when the native window
    // disables color effects and OBJ visibility outside the stock viewport.
    gba::g_ws_authored_margin_layers = 1;
    f.ppu.render(wide.data(),0x3100,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),132,0,132,"window mask made authored left OBJ opaque");
    expect_pixel(wide.data()+264*3,132,0,132,"window mask made authored right OBJ opaque");
    expect_pixel(wide.data()+24*3,0,0,255,"authored window alpha changed native center");
    gba::g_ws_authored_margin_layers = 0;
    margin_object_semitransparent = false;
    f.ppu.render(wide.data(),0x0100,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),0,0,255,"authored NPC ignored OBJ disable");
    f.ppu.set_view_margins(0,0,0,0);
    f.ppu.render(f.rgb.data(),0x1100,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(f.rgb.data(),0,0,255,"native PPU consumed margin callback");
    gba::g_ws_obj_margin_provider = nullptr;
}

void test_extended_view_extends_nearest_window_edge() {
    Fixture f;
    store16(&f.io[0x08], 0x0180);  // BG0 256-color, screen block 1.
    std::fill_n(f.vram.begin(), 64, static_cast<uint8_t>(1));
    store16(&f.vram[0x800], 0);
    store16(&f.pal[2], 0x001F);     // Red.
    store16(&f.io[0x40], 0x00F0);   // WIN0 X=[0,240).
    store16(&f.io[0x44], 0x00A0);   // WIN0 Y=[0,160).
    store16(&f.io[0x48], 0x0001);   // WIN0 enables BG0.
    store16(&f.io[0x4A], 0x0000);   // WINOUT disables everything.
    f.ppu.set_view_margins(24, 24, 0, 0);
    gba::g_ws_tilemap_provider = test_margin_tilemap;
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    f.ppu.render(wide.data(), 0x2100, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 255, 0, 0,
                 "left margin inherited visible window edge");
    expect_pixel(wide.data() + (287u * 3u), 255, 0, 0,
                 "right margin inherited visible window edge");

    // A game can explicitly retain a wrapped entry for an intentionally
    // tiled effect without weakening the default fail-closed margin policy.
    std::fill_n(f.vram.begin() + 64, 64, static_cast<uint8_t>(2));
    store16(&f.pal[4], 0x03E0);     // Green.
    store16(&f.vram[0x800 + 29 * 2], 1);  // hx=-24 wraps to tile column 29.
    g_margin_provider_action = gba::kWsTilemapKeepWrapped;
    std::fill(wide.begin(), wide.end(), 0);
    f.ppu.render(wide.data(), 0x2100, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 0, 255, 0,
                 "provider did not retain authored wrapped overlay");
    g_margin_provider_action = gba::kWsTilemapReplace;

    // With both authentic edges outside a smaller iris, margins inherit the
    // masked edge instead of bypassing WINOUT.
    store16(&f.io[0x40], 0x32BE);   // WIN0 X=[50,190).
    std::fill(wide.begin(), wide.end(), 0);
    f.ppu.render(wide.data(), 0x2100, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 0, 0, 0,
                 "left margin inherited masked iris edge");
    expect_pixel(wide.data() + (287u * 3u), 0, 0, 0,
                 "right margin inherited masked iris edge");

    // Inverse apertures can make the authentic edge visible while the center
    // is hidden. Extending that edge would leak scenery around a closed wipe.
    store16(&f.io[0x48], 0x0000);
    store16(&f.io[0x4A], 0x0001);
    std::fill(wide.begin(), wide.end(), 0);
    f.ppu.render(wide.data(), 0x2100, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 0, 0, 0,
                 "inverse aperture failed margin closed");
    expect_pixel(wide.data() + (287u * 3u), 0, 0, 0,
                 "inverse aperture failed right margin closed");

    // A narrow guest mask between the edge and center probes is still a
    // non-uniform scanline. The former edge/center-only classifier missed it
    // and extended visible WINOUT into both margins.
    store16(&f.io[0x40], 0x1428);   // WIN0 X=[20,40), covers no edge or center.
    store16(&f.io[0x48], 0x0000);   // WIN0 disables BG0.
    store16(&f.io[0x4A], 0x0001);   // WINOUT enables BG0.
    store16(&f.pal[0], 0x03E0);      // Nonblack green backdrop.
    std::vector<uint8_t> authentic(gba::GbaPpu::kFramebufferBytes, 0);
    f.ppu.set_view_margins(0, 0, 0, 0);
    f.ppu.render(authentic.data(), 0x2100, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    f.ppu.set_view_margins(24, 24, 0, 0);
    std::fill(wide.begin(), wide.end(), 0);
    f.ppu.render(wide.data(), 0x2100, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 0, 0, 0,
                 "narrow off-center mask failed left margin closed");
    expect_pixel(wide.data() + (287u * 3u), 0, 0, 0,
                 "narrow off-center mask failed right margin closed");
    for (uint32_t row = 0; row < gba::GbaPpu::kScreenHeight; ++row) {
        const uint8_t* got = wide.data() +
            (row * f.ppu.render_width() + f.ppu.view_extra_left()) * 3u;
        const uint8_t* expected = authentic.data() +
            row * gba::GbaPpu::kScreenWidth * 3u;
        if (std::memcmp(got, expected,
                        gba::GbaPpu::kScreenWidth * 3u) != 0) {
            std::fprintf(stderr,
                         "narrow mask changed authentic center row %u\n", row);
            std::exit(1);
        }
    }

    // Minish's full-room buffers are independent of native 240px HUD/dialog
    // windows. Its separate opt-in may reconstruct only the regular-BG
    // margins while leaving the authentic center masked exactly as authored.
    store16(&f.io[0x40], 0x32BE);   // Non-uniform native window.
    store16(&f.io[0x48], 0x0000);   // Disable BG0 inside WIN0.
    store16(&f.io[0x4A], 0x0000);   // Disable BG0 in WINOUT too.
    gba::g_ws_authored_margin_layers = 1;
    std::fill(wide.begin(), wide.end(), 0);
    f.ppu.render(wide.data(), 0x2100, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 255, 0, 0,
                 "authored provider did not reconstruct left margin");
    expect_pixel(wide.data() + (287u * 3u), 255, 0, 0,
                 "authored provider did not reconstruct right margin");
    expect_pixel(wide.data() + ((24u + 100u) * 3u), 0, 255, 0,
                 "authored margin policy changed native window center");
    gba::g_ws_authored_margin_layers = 0;
    gba::g_ws_tilemap_provider = nullptr;
    g_margin_provider_action = gba::kWsTilemapReplace;
}

int window_mapper_calls = 0;
int scale_window_x(int hx, int, int* output) {
    ++window_mapper_calls;
    *output = (hx + 120) / 2; // Physical 480px output -> native 240px mask.
    return 1;
}
int unchanged_window_x(int, int, int* output) { *output = -999; return 0; }
int constant_window_x(int, int, int* output) { *output = 10; return 1; }
int remap_window_bg(int bg, int hx, int y, int* sx, int* sy) {
    if (bg != 0) return 0;
    *sx = hx + 24; *sy = y;
    return 1;
}
int authored_window_obj_y(int, uint16_t attr0, uint16_t, uint16_t, int* output) {
    *output = attr0 & 255; return 1;
}

void test_wide_window_mapping_circle_and_native_isolation() {
    Fixture f;
    store16(&f.io[0x08], 0x0180); // BG0, 8bpp, map block 1.
    store16(&f.pal[0], 0x7c00); // Blue masked backdrop.
    for (unsigned x = 0; x < 8; ++x) {
        store16(&f.pal[2 * (x + 1)], static_cast<uint16_t>(3 * (x + 1)));
        for (unsigned y = 0; y < 8; ++y) f.vram[y * 8 + x] = x + 1;
    }
    // WIN1 masks everything except the per-row WIN0 circle. Its full-native
    // width must stretch too; WINOUT deliberately enables BG0 to detect leaks.
    store16(&f.io[0x42], 0x00f0); store16(&f.io[0x46], 0x00a0);
    store16(&f.io[0x44], 0x148c); // Keep original vertical extent [20,140).
    store16(&f.io[0x48], 0x0001); store16(&f.io[0x4a], 0x0001);
    f.ppu.set_view_margins(120, 120, 0, 0);
    std::vector<uint8_t> texture(f.ppu.render_bytes());
    f.ppu.render(texture.data(), 0x0100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    const auto render_circle = [&](auto provider) {
        gba::g_ws_window_x_provider = provider;
        for (int y = 0; y < 160; ++y) {
            const int dy = y - 80;
            int radius = 0;
            while ((radius + 1) * (radius + 1) + dy * dy <= 70 * 70) ++radius;
            store16(&f.io[0x40], static_cast<uint16_t>(((120 - radius) << 8) | (120 + radius)));
            f.ppu.render_scanline(y, 0x6100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
        }
        f.ppu.mark_framebuffer_latched();
        const auto* pixels = f.ppu.latched_framebuffer();
        return std::vector<uint8_t>(pixels, pixels + f.ppu.render_bytes());
    };
    gba::g_ws_tilemap_provider = test_margin_tilemap;
    for (unsigned authored : {0u, 1u}) {
        gba::g_ws_authored_margin_layers = authored;
        const auto legacy = render_circle(static_cast<decltype(gba::g_ws_window_x_provider)>(nullptr));
        // Exercise the ordered text-plane path too when that backend is built.
        gba::publish_read_only_wide_bg_providers(nullptr, true);
        const auto mapped = render_circle(scale_window_x);
        for (int y = 0; y < 160; ++y) {
            const int dy = y - 80;
            int radius = 0;
            while ((radius + 1) * (radius + 1) + dy * dy <= 70 * 70) ++radius;
            for (int x = 0; x < 480; ++x) {
                const int native_x = x / 2;
                const int dx = native_x - 120;
                const bool visible = y >= 20 && y < 140 && dx >= -radius && dx < radius;
                const auto offset = (y * 480 + x) * 3;
                if (visible) {
                    if (std::memcmp(mapped.data() + offset, texture.data() + offset, 3)) {
                        std::fprintf(stderr, "window mapping changed texture at %d,%d\n", x, y);
                        std::exit(1);
                    }
                } else expect_pixel(mapped.data() + offset, 0, 0, 255, "mapped circle leaked outside output mask");
            }
        }
        if (legacy == mapped) { std::fprintf(stderr, "circle fixture did not exercise window mapping\n"); std::exit(1); }
        gba::clear_read_only_wide_bg_providers();
        if (render_circle(static_cast<decltype(gba::g_ws_window_x_provider)>(nullptr)) != legacy) {
            std::fprintf(stderr, "null hook changed legacy authored-margin policy\n"); std::exit(1);
        }
    }
    gba::g_ws_tilemap_provider = nullptr; gba::g_ws_authored_margin_layers = 0;
    // Return 0 ignores even a written output value and preserves coordinates.
    const auto unmapped = render_circle(static_cast<decltype(gba::g_ws_window_x_provider)>(nullptr));
    if (render_circle(unchanged_window_x) != unmapped) std::exit(1);
    f.ppu.set_view_margins(0, 0, 0, 0);
    for (unsigned scale : {1u, 2u}) {
        f.ppu.set_internal_resolution(scale);
        const auto native = render_circle(static_cast<decltype(gba::g_ws_window_x_provider)>(nullptr));
        window_mapper_calls = 0;
        if (render_circle(scale_window_x) != native || window_mapper_calls != 0) {
            std::fprintf(stderr, "wide window hook affected native 240 rendering\n"); std::exit(1);
        }
    }
    gba::g_ws_window_x_provider = nullptr;
}

void test_wide_window_mapping_remaps_blend_and_obj_masks() {
    Fixture f;
    disable_all_objects(f);
    store16(&f.io[0x08], 0x0180);
    std::fill_n(f.vram.begin(), 64, 1); store16(&f.pal[2], 0x001f);
    store16(&f.pal[0], 0x7c00);
    store16(&f.io[0x40], 0x6478); // WIN0 [100,120).
    store16(&f.io[0x44], 0x00a0);
    store16(&f.io[0x48], 0x0021); // BG0 + color effects inside.
    store16(&f.io[0x4a], 0x0001); // BG0 outside, without effects.
    store16(&f.io[0x50], 0x00c1); store16(&f.io[0x54], 8); // 50% darkening.
    f.ppu.set_view_margins(120, 120, 0, 0);
    std::vector<uint8_t> image(f.ppu.render_bytes());
    gba::g_ws_window_x_provider = scale_window_x;
    gba::g_ws_bg_xy_provider = remap_window_bg; gba::g_ws_bg_xy_provider_layers = 1;
    gba::g_ws_tilemap_provider = test_margin_tilemap;
    for (unsigned authored : {0u, 1u}) {
        gba::g_ws_authored_margin_layers = authored;
        f.ppu.render(image.data(), 0x2100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
        expect_pixel(image.data() + 235 * 3, 132, 0, 0, "BGXY blend must use output mask");
        expect_pixel(image.data() + 195 * 3, 255, 0, 0, "BGXY source mask must not change output blend");
        store16(&f.io[0x4a], 0); // Output outside must reject remapped/authored BGs.
        f.ppu.render(image.data(), 0x2100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
        expect_pixel(image.data(), 0, 0, 255, "authored or BGXY bypass leaked through output mask");
        expect_pixel(image.data() + 235 * 3, 132, 0, 0, "source mask incorrectly culled remapped output");
        // Synthetic authored OBJ rows are subject to the same output gate.
        gba::g_ws_obj_margin_provider = margin_object_row;
        f.ppu.render(image.data(), 0x3100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
        expect_pixel(image.data() + 96 * 3, 0, 0, 255, "authored OBJ ignored output window gate");
        gba::g_ws_obj_margin_provider = nullptr;
        store16(&f.io[0x4a], 1);
    }
    gba::g_ws_bg_xy_provider = nullptr; gba::g_ws_bg_xy_provider_layers = 0xf;
    gba::g_ws_tilemap_provider = nullptr; gba::g_ws_authored_margin_layers = 0;
    std::fill_n(f.vram.begin() + 0x10000, 32, 0x11);
    store16(&f.pal[0x202], 0x03e0); // Green authored OBJ.
    store16(&f.io[0x48], 0x0031); store16(&f.io[0x4a], 0);
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_obj_attr_y_provider = authored_window_obj_y;
    store16(&f.oam[0], 0); store16(&f.oam[2], 508); store16(&f.oam[4], 0);
    store16(&f.oam[8], 0); store16(&f.oam[10], 86); store16(&f.oam[12], 0);
    f.ppu.render(image.data(), 0x3100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    expect_pixel(image.data() + 116 * 3, 0, 0, 255, "authored OAM margin bypassed output mask");
    expect_pixel(image.data() + 206 * 3, 0, 255, 0, "mapped output window hid visible OAM");
    gba::g_ws_obj_attr_y_provider = nullptr; gba::g_ws_authored_margin_layers = 0;
    gba::g_ws_window_x_provider = constant_window_x;
    store16(&f.io[0x50], 0); store16(&f.io[0x4a], 1); // OBJ window hides BG0.
    disable_all_objects(f);
    store16(&f.oam[0], 0x0800); store16(&f.oam[2], 10); store16(&f.oam[4], 0);
    f.ppu.render(image.data(), 0xb100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
    expect_pixel(image.data() + 130 * 3, 0, 0, 255, "OBJ window lost physical mask position");
    expect_pixel(image.data() + 129 * 3, 255, 0, 0, "OBJ window moved with mapped WIN0 X");
    expect_pixel(image.data(), 255, 0, 0, "mapped X incorrectly indexed OBJ stencil in margin");
    gba::g_ws_window_x_provider = nullptr;
    // Installing only a no-op stencil mapper must not change the rectangular
    // window provider's legacy uniform/authored margin policy.
    disable_all_objects(f);
    store16(&f.io[0x40], 0x00f0); store16(&f.io[0x48], 0x003f);
    store16(&f.io[0x4a], 0);
    gba::g_ws_tilemap_provider = test_margin_tilemap;
    for (unsigned authored : {0u, 1u}) {
        gba::g_ws_authored_margin_layers = authored;
        f.ppu.render(image.data(), 0x2100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
        const auto legacy = image;
        gba::g_ws_obj_window_x_provider = +[](int, int, int*) { return 0; };
        f.ppu.render(image.data(), 0x2100, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
        if (image != legacy) {
            std::fprintf(stderr, "no-op OBJ stencil hook changed rectangular margin policy\n");
            std::exit(1);
        }
        gba::g_ws_obj_window_x_provider = nullptr;
    }
    gba::g_ws_tilemap_provider = nullptr; gba::g_ws_authored_margin_layers = 0;
}

void test_bitmap_mode3_direct_color_and_affine_origin() {
    Fixture f;
    set_bg2_identity(f);
    store16(&f.pal[0], 0x7C00);  // Blue backdrop.

    store16(&f.vram[(0 * 240 + 0) * 2], 0x001F);      // Red.
    store16(&f.vram[(9 * 240 + 17) * 2], 0x03E0);     // Green.
    store16(&f.vram[(159 * 240 + 239) * 2], 0x7C00);  // Blue.

    f.ppu.render(f.rgb.data(), 0x0403, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(0 * 240 + 0) * 3], 255, 0, 0,
                 "mode 3 first direct-color pixel");
    expect_pixel(&f.rgb[(9 * 240 + 17) * 3], 0, 255, 0,
                 "mode 3 interior direct-color pixel");
    expect_pixel(&f.rgb[(159 * 240 + 239) * 3], 0, 0, 255,
                 "mode 3 last direct-color pixel");

    // Shift the affine origin by (17,9): screen pixel (0,0) must sample the
    // green texel above.
    store32(&f.io[0x28], 17u << 8);
    store32(&f.io[0x2C], 9u << 8);
    f.ppu.render(f.rgb.data(), 0x0403, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 0, 255, 0,
                 "mode 3 affine origin");
}

void test_bitmap_mode4_palette_transparency_and_page_flip() {
    Fixture f;
    set_bg2_identity(f);
    store16(&f.pal[0], 0x7C00);  // Blue backdrop / transparent index 0.
    store16(&f.pal[2], 0x001F);  // Index 1 red.
    store16(&f.pal[4], 0x03E0);  // Index 2 green.

    f.vram[0] = 0;
    f.vram[1] = 1;
    f.vram[0xA000] = 0;
    f.vram[0xA001] = 2;

    f.ppu.render(f.rgb.data(), 0x0404, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[0], 0, 0, 255,
                 "mode 4 palette index 0 transparency");
    expect_pixel(&f.rgb[3], 255, 0, 0,
                 "mode 4 frame 0 palette lookup");

    f.ppu.render(f.rgb.data(), 0x0414, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[0], 0, 0, 255,
                 "mode 4 frame 1 index 0 transparency");
    expect_pixel(&f.rgb[3], 0, 255, 0,
                 "mode 4 frame 1 page selection");
}

void test_bitmap_mode5_bounds_and_page_flip() {
    Fixture f;
    set_bg2_identity(f);
    store16(&f.pal[0], 0x7FFF);  // White backdrop.

    store16(&f.vram[(0 * 160 + 0) * 2], 0x001F);
    store16(&f.vram[(127 * 160 + 159) * 2], 0x03E0);
    store16(&f.vram[0xA000], 0x7C00);

    f.ppu.render(f.rgb.data(), 0x0405, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(0 * 240 + 0) * 3], 255, 0, 0,
                 "mode 5 frame 0 first pixel");
    expect_pixel(&f.rgb[(127 * 240 + 159) * 3], 0, 255, 0,
                 "mode 5 frame 0 last pixel");
    expect_pixel(&f.rgb[(0 * 240 + 160) * 3], 255, 255, 255,
                 "mode 5 right letterbox");
    expect_pixel(&f.rgb[(128 * 240 + 0) * 3], 255, 255, 255,
                 "mode 5 bottom letterbox");

    f.ppu.render(f.rgb.data(), 0x0415, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 0, 0, 255,
                 "mode 5 frame 1 page selection");
}

void test_bitmap_mode_obj_compositing_and_obj_window() {
    Fixture f;
    set_bg2_identity(f);
    disable_all_objects(f);
    store16(&f.io[0x0C], 1);      // BG2 priority 1.
    store16(&f.pal[0], 0x7C00);   // Blue backdrop.
    store16(&f.pal[2], 0x03E0);   // BG index 1 green.
    store16(&f.pal[0x202], 0x001F);  // OBJ index 1 red.
    std::fill_n(f.vram.begin(), 240 * 160, static_cast<uint8_t>(1));
    std::fill_n(f.vram.begin() + 0x14000, 32, static_cast<uint8_t>(0x11));

    // Normal 8x8, 4bpp OBJ at (0,0), hardware tile 512, priority 0.
    // Bitmap modes do not rebase tile 0 to 0x14000; tiles 0..511 are ignored.
    store16(&f.oam[0], 0x0000);
    store16(&f.oam[2], 0x0000);
    store16(&f.oam[4], 0x0200);
    f.ppu.render(f.rgb.data(), 0x1404, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 255, 0, 0,
                 "mode 4 OBJ over bitmap BG");
    expect_pixel(&f.rgb[8 * 3], 0, 255, 0,
                 "mode 4 bitmap BG outside OBJ");

    // A populated lower OBJ tile remains unavailable in bitmap modes.
    std::fill_n(f.vram.begin() + 0x10000, 32, static_cast<uint8_t>(0x11));
    store16(&f.oam[4], 0x0000);
    f.ppu.render(f.rgb.data(), 0x1404, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 0, 255, 0,
                 "mode 4 illegal lower OBJ tile was not ignored");

    // Turn that OBJ into an OBJ-window stencil. Outside enables BG2; inside
    // disables every layer, revealing the backdrop.
    store16(&f.oam[0], 0x0800);
    store16(&f.oam[4], 0x0200);
    store16(&f.io[0x4A], 0x0004);
    f.ppu.render(f.rgb.data(), 0x8404, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 0, 0, 255,
                 "mode 4 OBJ-window mask");
    expect_pixel(&f.rgb[8 * 3], 0, 255, 0,
                 "mode 4 outside OBJ-window");
}

void test_bitmap_mode_wide_center_and_margins() {
    Fixture f;
    set_bg2_identity(f);
    store16(&f.pal[0], 0x7C00);  // Blue backdrop.
    store16(&f.pal[2], 0x001F);  // Red.
    store16(&f.pal[4], 0x03E0);  // Green.
    f.vram[0] = 1;
    f.vram[239] = 2;
    f.ppu.set_view_margins(24, 24, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);

    f.ppu.render(wide.data(), 0x0404, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(wide.data(), 0, 0, 255,
                 "mode 4 wide left margin");
    expect_pixel(&wide[24 * 3], 255, 0, 0,
                 "mode 4 wide authentic first pixel");
    expect_pixel(&wide[(24 + 239) * 3], 0, 255, 0,
                 "mode 4 wide authentic last pixel");
    expect_pixel(&wide[(24 + 240) * 3], 0, 0, 255,
                 "mode 4 wide right margin");
}

void test_trusted_foreign_background_keeps_guest_objects_and_resets() {
    Fixture f;
    disable_all_objects(f);
    std::array<uint16_t, gba::GbaPpu::kScreenWidth * gba::GbaPpu::kScreenHeight>
        foreign{};
    std::array<uint16_t, 1> overlay_pixels{0x001F};
    std::array<uint8_t, 1> overlay_alpha{16};
    const GbaForeignScreenOverlay overlay{
        GBA_FOREIGN_SCREEN_OVERLAY_ABI_VERSION,
        overlay_pixels.data(), overlay_alpha.data(),
        0, 0, 1, 1, 1, 0, 0,
    };
    const GbaForeignObjFocusTransform focus{
        GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION,
        0, 0, 8, 8,
        8, 8,
        GBA_FOREIGN_OBJ_FOCUS_PRESERVE_UNFOCUSED,
        0, 0,
        0, 0,
        0, 0, 0, 0,
    };
    foreign.fill(0x001F);  // Red foreign terrain.

    // Stock backdrop is blue, which gives a byte-for-byte inactive baseline.
    store16(&f.pal[0], 0x7C00);
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    const auto stock = f.rgb;

    // A normal priority-3 OBJ remains above the foreign background.  Its tile
    // is green in OBJ palette bank zero and appears at the top-left.
    std::fill_n(f.vram.begin() + 0x10000, 32, static_cast<uint8_t>(0x11));
    store16(&f.pal[0x202], 0x03E0);
    store16(&f.oam[0], 0x0000);
    store16(&f.oam[2], 0x0000);
    store16(&f.oam[4], 0x0C00);  // Tile 0, OBJ priority 3.
    gba::foreign_presentation_internal::set_background(foreign.data());
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 0, 255, 0,
                 "foreign background keeps guest OBJ");
    expect_pixel(&f.rgb[8 * 3], 255, 0, 0,
                 "foreign background replaces guest backdrop");

    // The normal semitransparent-OBJ path still blends against the foreign
    // BG2 replacement when the game's BLDCNT names BG2 as second target.
    store16(&f.oam[0], 0x0400);  // OBJ mode 1 = semitransparent.
    store16(&f.io[0x50], 0x0440);  // Alpha, BG2 second target.
    store16(&f.io[0x52], 0x0808);  // Equal OBJ/foreign blend.
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 132, 123, 0,
                 "foreign background is semitransparent OBJ target");

    // A trusted foreign frame is opaque to stale native windows. The one-pixel
    // WIN0 disables guest BG2, but must not reveal screen-fixed guest room
    // tiles over a later foreign room; OBJ composition remains covered above.
    store16(&f.io[0x40], 0x0001);  // WIN0 x=[0,1)
    store16(&f.io[0x44], 0x00A0);  // WIN0 y=[0,160)
    store16(&f.io[0x48], 0x0010);  // WIN0: OBJ only, no BG2.
    store16(&f.io[0x4A], 0x0004);  // Outside: BG2.
    disable_all_objects(f);
    f.ppu.render(f.rgb.data(), 0x3000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(f.rgb.data(), 255, 0, 0,
                 "foreign background ignores stale native BG2 window mask");

    // Reset and clearing the provider both return to the literal stock path;
    // neither stale host presentation nor a callback survives reset.
    gbarecomp::debug::SnapshotWriter writer;
    f.ppu.serialize(writer);
    gbarecomp::debug::SnapshotReader reader(writer.buffer().data(),
                                              writer.buffer().size());
    gba::foreign_presentation_internal::set_obj_focus(&focus);
    gba::foreign_presentation_internal::set_screen_overlay(&overlay);
    f.ppu.deserialize(reader);
    if (gba::foreign_presentation_internal::background() != nullptr ||
        gba::foreign_presentation_internal::obj_focus() != nullptr ||
        gba::foreign_presentation_internal::screen_overlay() != nullptr) {
        std::fprintf(stderr, "foreign presentation survived PPU savestate load\n");
        std::exit(1);
    }
    gba::foreign_presentation_internal::set_background(foreign.data());
    gba::foreign_presentation_internal::set_obj_focus(&focus);
    gba::foreign_presentation_internal::set_screen_overlay(&overlay);
    f.ppu.reset();
    if (gba::foreign_presentation_internal::background() != nullptr ||
        gba::foreign_presentation_internal::obj_focus() != nullptr ||
        gba::foreign_presentation_internal::screen_overlay() != nullptr) {
        std::fprintf(stderr, "foreign presentation survived PPU reset\n");
        std::exit(1);
    }
    disable_all_objects(f);
    f.ppu.render(f.rgb.data(), 0x0000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    if (std::memcmp(f.rgb.data(), stock.data(), stock.size()) != 0) {
        std::fprintf(stderr, "inactive foreign background changed stock PPU output\n");
        std::exit(1);
    }
}

void test_bounded_foreign_screen_overlay_composites_under_objects() {
    Fixture f;
    disable_all_objects(f);
    // Native background/backdrop is blue. The overlay uses red at 50% alpha,
    // then fully opaque red, and one transparent texel. This is deliberately
    // independent of foreign-world art or a game-specific tile allocation.
    store16(&f.pal[0], 0x7C00);
    std::array<uint16_t, 12> pixels{};
    std::array<uint8_t, 12> alpha{};
    pixels.fill(0x001F);
    alpha.fill(16);
    alpha[0] = 0;
    alpha[1] = 8;
    const GbaForeignScreenOverlay overlay{
        GBA_FOREIGN_SCREEN_OVERLAY_ABI_VERSION,
        pixels.data(), alpha.data(),
        10, 10, 4, 3, 4, 0, 0,
    };
    gba::foreign_presentation_internal::set_screen_overlay(&overlay);
    f.ppu.render(f.rgb.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(10 * 240 + 10) * 3], 0, 0, 255,
                 "transparent portal texel keeps native terrain");
    expect_pixel(&f.rgb[(10 * 240 + 11) * 3], 132, 0, 132,
                 "Q4 portal alpha mixes in native color domain");
    expect_pixel(&f.rgb[(10 * 240 + 12) * 3], 255, 0, 0,
                 "opaque portal texel covers native terrain");

    // Native window masks apply to the synthetic BG2 identity: a room
    // transition/window may hide the portal without it piercing the mask.
    // WIN0 covers X=[12,13), Y=[10,11) and permits no layer there; WINOUT
    // keeps normal native layers visible elsewhere.
    store16(&f.io[0x40], 0x0C0D);
    store16(&f.io[0x44], 0x0A0B);
    store16(&f.io[0x48], 0x0000);
    store16(&f.io[0x4A], 0x003F);
    f.ppu.render(f.rgb.data(), 0x2000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(10 * 240 + 12) * 3], 0, 0, 255,
                 "native WIN0 hides portal through BG2 mask");
    // The same synthetic BG2 target identity enters the normal brightness
    // pipeline; a black channel brightens to the expected native-domain value.
    store16(&f.io[0x50], 0x0084);  // Brighten, BG2 first target.
    store16(&f.io[0x54], 8);
    f.ppu.render(f.rgb.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(10 * 240 + 12) * 3], 255, 132, 132,
                 "native brightness effect applies to portal BG2 identity");
    store16(&f.io[0x50], 0x0000);
    store16(&f.io[0x54], 0);

    // A normal guest OBJ must win even where the portal rectangle is opaque.
    std::fill_n(f.vram.begin() + 0x10000, 32, static_cast<uint8_t>(0x11));
    store16(&f.pal[0x202], 0x03E0);
    store16(&f.oam[0], 10);
    store16(&f.oam[2], 10);
    store16(&f.oam[4], 0x0C00);  // tile zero, priority 3
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(10 * 240 + 12) * 3], 0, 255, 0,
                 "guest OBJ draws above native portal overlay");

    // Clipping is native-screen based, rather than relying on any game camera
    // behavior. The first source column is clipped, source column one appears.
    const GbaForeignScreenOverlay clipped{
        GBA_FOREIGN_SCREEN_OVERLAY_ABI_VERSION,
        pixels.data(), alpha.data(),
        -1, 20, 4, 3, 4, 0, 0,
    };
    disable_all_objects(f);
    gba::foreign_presentation_internal::set_screen_overlay(&clipped);
    f.ppu.render(f.rgb.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(20 * 240 + 0) * 3], 132, 0, 132,
                 "clipped portal source columns map safely");

    // PPU-side validation is defensive too: direct/internal publication of a
    // descriptor with nonzero reserved fields fails closed, and a later corrupt
    // alpha texel cannot become an accidental opaque pixel.
    GbaForeignScreenOverlay malformed = overlay;
    malformed.reserved32 = 1;
    gba::foreign_presentation_internal::set_screen_overlay(&malformed);
    f.ppu.render(f.rgb.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(10 * 240 + 12) * 3], 0, 0, 255,
                 "reserved overlay descriptor fails closed");
    alpha[2] = 17;
    gba::foreign_presentation_internal::set_screen_overlay(&overlay);
    f.ppu.render(f.rgb.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(10 * 240 + 12) * 3], 0, 0, 255,
                 "out-of-range Q4 alpha fails closed per texel");
    alpha[2] = 16;

    // Full foreign terrain owns the complete BG plane and suppresses a stale
    // native-world overlay without relying on the plugin to clear it first.
    std::array<uint16_t, gba::GbaPpu::kScreenWidth * gba::GbaPpu::kScreenHeight>
        foreign{};
    foreign.fill(0x03E0);
    gba::foreign_presentation_internal::set_background(foreign.data());
    gba::foreign_presentation_internal::set_screen_overlay(&overlay);
    f.ppu.render(f.rgb.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(10 * 240 + 12) * 3], 0, 255, 0,
                 "full foreign background suppresses native portal overlay");
    gba::foreign_presentation_internal::clear();
}

void test_wide_foreign_screen_overlay_stays_in_native_viewport() {
    Fixture f;
    disable_all_objects(f);
    constexpr uint32_t margin = 24;
    f.ppu.set_view_margins(margin, margin, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);
    store16(&f.pal[0], 0x7C00);  // Native backdrop blue.

    std::array<uint16_t, 4> pixels{};
    std::array<uint8_t, 4> alpha{};
    pixels.fill(0x001F);  // Red portal.
    alpha.fill(16);
    alpha[0] = 0;
    const GbaForeignScreenOverlay overlay{
        GBA_FOREIGN_SCREEN_OVERLAY_ABI_VERSION,
        pixels.data(), alpha.data(),
        10, 10, 4, 1, 4, 0, 0,
    };
    gba::foreign_presentation_internal::set_screen_overlay(&overlay);
    f.ppu.render(wide.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&wide[(10 * (240 + margin * 2) + margin + 10) * 3],
                 0, 0, 255,
                 "wide transparent portal texel keeps centered native terrain");
    expect_pixel(&wide[(10 * (240 + margin * 2) + margin + 12) * 3],
                 255, 0, 0,
                 "wide portal uses centered native screen coordinate");
    expect_pixel(&wide[(10 * (240 + margin * 2) + margin - 1) * 3],
                 0, 0, 255,
                 "wide portal never appears in left margin");
    expect_pixel(&wide[(10 * (240 + margin * 2) + margin + 240) * 3],
                 0, 0, 255,
                 "wide portal never appears in right margin");

    // Guest OBJ coordinates are centered by the same margin and still win
    // above the portal in the wide compositor.
    std::fill_n(f.vram.begin() + 0x10000, 32, static_cast<uint8_t>(0x11));
    store16(&f.pal[0x202], 0x03E0);
    store16(&f.oam[0], 10);
    store16(&f.oam[2], 10);
    store16(&f.oam[4], 0x0C00);
    f.ppu.render(wide.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&wide[(10 * (240 + margin * 2) + margin + 12) * 3],
                 0, 255, 0,
                 "wide guest OBJ draws above centered portal overlay");

    // Foreign terrain owns the centered native viewport in both layouts;
    // expanding the view must not restore the stale portal overlay.
    std::array<uint16_t, gba::GbaPpu::kScreenWidth * gba::GbaPpu::kScreenHeight>
        foreign{};
    foreign.fill(0x03E0);
    disable_all_objects(f);
    gba::foreign_presentation_internal::set_background(foreign.data());
    f.ppu.render(wide.data(), 0, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&wide[(10 * (240 + margin * 2) + margin + 12) * 3],
                 0, 255, 0,
                 "wide foreign background publication suppresses portal overlay");
    gba::foreign_presentation_internal::clear();
}

void test_foreign_background_preserves_only_named_hud_bg_map_cells() {
    Fixture f;
    disable_all_objects(f);
    std::array<uint16_t, gba::GbaPpu::kScreenWidth * gba::GbaPpu::kScreenHeight>
        foreign{};
    foreign.fill(0x7C00);  // Blue foreign terrain.

    // BG0 map cell (1,1) contains one red, nontransparent texel. BG1 is a
    // green room/playfield layer above it everywhere. The HUD declaration is
    // in BG0 *map-cell* coordinates, after HOFS=8 maps that cell to x=0.
    // Preserving the composed screen pixel would incorrectly preserve BG1.
    const uint16_t dispcnt = 0x0300;  // mode 0, BG0 + BG1.
    store16(&f.io[0x08], 0x0181);  // BG0: 256-color, map block 1, priority 1.
    store16(&f.io[0x0A], 0x0280);  // BG1: 256-color, map block 2, priority 0.
    store16(&f.io[0x10], 8);       // BG0 HOFS => output x0 is source tile x1.
    store16(&f.io[0x14], 8);       // BG1 follows the same scroll.
    f.vram[0] = 1;                 // BG0 tile 0: red only at texel (0,0).
    std::fill_n(f.vram.begin() + 64, 64, static_cast<uint8_t>(2));
    store16(&f.vram[0x800 + (1 * 32 + 1) * 2], 0);  // BG0 tile 0 at (1,1).
    for (int tile_y = 0; tile_y < 32; ++tile_y) {
        for (int tile_x = 0; tile_x < 32; ++tile_x) {
            store16(&f.vram[0x1000 + (tile_y * 32 + tile_x) * 2], 1);
        }
    }
    store16(&f.pal[2], 0x001F);  // Red BG0 HUD texel.
    store16(&f.pal[4], 0x03E0);  // Green native room BG1.

    const GbaForeignObjFocusTransform focus{
        GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION,
        0, 0, 0, 0,
        0, 0,
        GBA_FOREIGN_OBJ_FOCUS_PRESERVE_UNFOCUSED,
        0, 0,
        0, 0,
        0, 0, 0, 0,
        1, 1, 0,
        1, 1, 1, 1,
        0, 8, 8, 8,
    };
    gba::foreign_presentation_internal::set_background(foreign.data());
    gba::foreign_presentation_internal::set_obj_focus(&focus);
    f.ppu.render(f.rgb.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(8 * 240 + 0) * 3], 255, 0, 0,
                 "foreign HUD map-cell keeps direct BG0 heart texel");
    expect_pixel(&f.rgb[(8 * 240 + 1) * 3], 0, 0, 255,
                 "transparent HUD BG0 texel exposes foreign terrain");
    expect_pixel(&f.rgb[(8 * 240 + 8) * 3], 0, 0, 255,
                 "unnamed native BG1 terrain cannot leak over foreign frame");

    // The same BG0 map cell can wrap into a playfield output row when the
    // guest changes VOFS after dialogue. Map-cell identity alone is therefore
    // insufficient: the source-backed native HUD output rectangle must also
    // match, otherwise the foreign terrain stays visible.
    store16(&f.io[0x12], 128);
    f.ppu.render(f.rgb.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(136 * 240 + 0) * 3], 0, 0, 255,
                 "wrapped HUD map cell outside output bounds exposes foreign terrain");

    // The inactive form is canonical: no stale map/output field may remain
    // when count is zero. It fails closed rather than retaining a partial HUD
    // policy from a prior descriptor publication.
    GbaForeignObjFocusTransform dangling = focus;
    dangling.hud_bg_map_rect_count = 0;
    store16(&f.io[0x12], 0);
    gba::foreign_presentation_internal::set_obj_focus(&dangling);
    f.ppu.render(f.rgb.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(8 * 240 + 0) * 3], 0, 0, 255,
                 "noncanonical inactive HUD policy fails closed");

    // Descriptor bounds are part of the trusted presentation gate: malformed
    // map coordinates retain no guest HUD pixels and cannot expose terrain.
    GbaForeignObjFocusTransform malformed = focus;
    malformed.hud_bg_map_tile_x = 64;
    gba::foreign_presentation_internal::set_obj_focus(&malformed);
    f.ppu.render(f.rgb.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&f.rgb[(8 * 240 + 0) * 3], 0, 0, 255,
                 "malformed HUD map-cell policy fails closed to foreign terrain");
    gba::foreign_presentation_internal::clear();
}

void test_trusted_foreign_obj_focus_transforms_only_matching_objects() {
    // Normal OBJ origin matching, unrelated OBJ preservation, and inactive
    // byte identity use the same native composition path.
    Fixture f;
    disable_all_objects(f);
    store16(&f.pal[0], 0x7C00);       // Blue backdrop.
    store16(&f.pal[0x202], 0x001F);   // OBJ palette 1 red.
    store16(&f.pal[0x204], 0x03E0);   // OBJ palette 2 green.
    std::fill_n(f.vram.begin() + 0x10000, 32, static_cast<uint8_t>(0x11));
    std::fill_n(f.vram.begin() + 0x10020, 32, static_cast<uint8_t>(0x22));
    store16(&f.oam[0], 20);
    store16(&f.oam[2], 20);
    store16(&f.oam[4], 0);
    store16(&f.oam[8], 20);
    store16(&f.oam[10], 80);
    store16(&f.oam[12], 1);
    // 32x32 OBJ whose origin is outside the focus rectangle but whose center
    // is inside it, exercising the Link-body association fallback.
    store16(&f.oam[16], 4);
    store16(&f.oam[18], 0x8000 | 4);
    store16(&f.oam[20], 1);
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    const auto stock = f.rgb;

    const GbaForeignObjFocusTransform focus{
        GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION,
        20, 20, 30, 28,
        8, 8,
        GBA_FOREIGN_OBJ_FOCUS_PRESERVE_UNFOCUSED,
        0, 0,
        0, 0,
        0, 0, 0,
    };
    gba::foreign_presentation_internal::set_obj_focus(&focus);
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    dump_focus_screenshot_if_requested(f.rgb.data());
    expect_pixel(&f.rgb[(20 * 240 + 20) * 3], 0, 0, 255,
                 "focused normal OBJ leaves source location");
    expect_pixel(&f.rgb[(28 * 240 + 30) * 3], 255, 0, 0,
                 "focused normal OBJ reaches destination");
    expect_pixel(&f.rgb[(4 * 240 + 4) * 3], 0, 0, 255,
                 "focused center-match OBJ leaves source location");
    expect_pixel(&f.rgb[(12 * 240 + 14) * 3], 0, 255, 0,
                 "focused center-match OBJ reaches destination");
    for (int y = 20; y < 28; ++y) {
        if (std::memcmp(&f.rgb[(y * 240 + 80) * 3],
                        &stock[(y * 240 + 80) * 3], 8 * 3) != 0) {
            std::fprintf(stderr, "unfocused OBJ changed during focus transform\n");
            std::exit(1);
        }
    }
    gba::foreign_presentation_internal::set_obj_focus(nullptr);
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    if (std::memcmp(f.rgb.data(), stock.data(), stock.size()) != 0) {
        std::fprintf(stderr, "inactive OBJ focus changed stock PPU output\n");
        std::exit(1);
    }

    // Source-mapped player presentation uses a bounded native-playfield
    // association. These values model the captured Minish house portal frame:
    // Link source feet at (112,85), the visible 32x32 door at (103,48), and
    // the production 32x40 focus radius. Its center is inside that rectangle
    // even though its origin is high above Link; a distant HUD-like object is
    // deliberately outside it.
    Fixture strict;
    disable_all_objects(strict);
    store16(&strict.pal[0], 0x7C00);
    store16(&strict.pal[0x202], 0x001F);
    store16(&strict.pal[0x204], 0x03E0);
    std::fill_n(strict.vram.begin() + 0x10000, 32,
                static_cast<uint8_t>(0x11));
    std::fill_n(strict.vram.begin() + 0x10020, 32,
                static_cast<uint8_t>(0x22));
    std::fill_n(strict.vram.begin() + 0x10040, 32,
                static_cast<uint8_t>(0x22));
    std::fill_n(strict.vram.begin() + 0x10060, 32,
                static_cast<uint8_t>(0x22));
    std::fill_n(strict.vram.begin() + 0x10080, 32,
                static_cast<uint8_t>(0x22));
    std::fill_n(strict.vram.begin() + 0x100A0, 32,
                static_cast<uint8_t>(0x22));
    store16(&strict.oam[0], 85);
    store16(&strict.oam[2], 112);
    store16(&strict.oam[4], 0);
    store16(&strict.oam[8], 48);
    store16(&strict.oam[10], 0x8000 | 103);  // 32x32 door at (103,48).
    store16(&strict.oam[12], 0x0C01);  // Low-priority 32x32 room prop.
    store16(&strict.oam[16], 0x4000 | 93); // 16x8 source-player shadow.
    store16(&strict.oam[18], 114);
    store16(&strict.oam[20], 2);
    // A small native playfield effect inside the source association must not
    // stay frozen after the player moves. The distant tile is HUD-like and
    // proves that this is not a blanket OBJ hide.
    store16(&strict.oam[24], 85);
    store16(&strict.oam[26], 140);
    store16(&strict.oam[28], 0x0803);  // Native playfield priority 2.
    store16(&strict.oam[32], 20);
    store16(&strict.oam[34], 200);
    store16(&strict.oam[36], 4);
    // A second priority-2 native prop is intentionally farther than the
    // 32x40 Link rectangle. It proves foreign presentation does not leave a
    // visible room prop merely because the portal was entered farther away.
    store16(&strict.oam[40], 120);
    store16(&strict.oam[42], 10);
    store16(&strict.oam[44], 0x0805);
    const GbaForeignObjFocusTransform origin_only{
        GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION,
        112, 85, 160, 100,
        32, 40,
        GBA_FOREIGN_OBJ_FOCUS_PRESERVE_UNFOCUSED |
            GBA_FOREIGN_OBJ_FOCUS_ORIGIN_ONLY |
            GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE |
            GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_LARGE_NEARBY |
            GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NEARBY_NONMATCHING |
            GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM,
        0, 1,
        2, 1,
        0, 0, UINT64_C(1) << 4, 0,
    };
    gba::foreign_presentation_internal::set_obj_focus(&origin_only);
    strict.ppu.render(strict.rgb.data(), 0x1000, strict.io.data(),
                      strict.vram.data(), strict.oam.data(), strict.pal.data());
    expect_pixel(&strict.rgb[(100 * 240 + 160) * 3], 255, 0, 0,
                 "origin-only focus moves source player origin");
    expect_pixel(&strict.rgb[(108 * 240 + 162) * 3], 0, 255, 0,
                 "source focus moves the bounded player shadow allocation");
    expect_pixel(&strict.rgb[(48 * 240 + 103) * 3], 0, 0, 255,
                 "bounded source focus suppresses observed house-door anchor");
    expect_pixel(&strict.rgb[(63 * 240 + 151) * 3], 0, 0, 255,
                 "house door is not translated to foreign destination");
    expect_pixel(&strict.rgb[(85 * 240 + 140) * 3], 0, 0, 255,
                 "bounded source focus suppresses small native playfield OBJ");
    expect_pixel(&strict.rgb[(120 * 240 + 10) * 3], 0, 0, 255,
                 "HUD-class focus suppresses distant native playfield OBJ");
    expect_pixel(&strict.rgb[(20 * 240 + 200) * 3], 0, 255, 0,
                 "bounded source focus preserves distant HUD-like OBJ");
    gba::foreign_presentation_internal::set_obj_focus(nullptr);

    // A source player is a composite of independent body and shadow OBJs.
    // Scaling every matched component around one Link-feet anchor keeps the
    // pieces contiguous: do not merely shrink them at their old origins.
    Fixture scaled;
    disable_all_objects(scaled);
    store16(&scaled.pal[0], 0x7C00);       // Blue backdrop.
    store16(&scaled.pal[0x202], 0x001F);   // Tile 0 pixel 0: red.
    store16(&scaled.pal[0x204], 0x03E0);   // Tile 0 pixel 1: green.
    store16(&scaled.pal[0x206], 0x7C00);   // Tile 0 pixel 2: blue.
    store16(&scaled.pal[0x208], 0x7FFF);   // Tile 0 pixel 3: white.
    store16(&scaled.pal[0x20A], 0x03FF);   // Tile 0 pixel 4: cyan.
    store16(&scaled.pal[0x20C], 0x7C1F);   // Tile 0 pixel 5: magenta.
    store16(&scaled.pal[0x20E], 0x7FE0);   // Tile 0 pixel 6: yellow.
    store16(&scaled.pal[0x210], 0x4210);   // Tile 0 pixel 7: grey.
    for (int row = 0; row < 8; ++row) {
        for (int col = 0; col < 8; ++col) {
            const std::size_t byte = 0x10000u + row * 4u + col / 2u;
            scaled.vram[byte] |= static_cast<uint8_t>((col + 1) <<
                ((col & 1) != 0 ? 4 : 0));
        }
    }
    std::fill_n(scaled.vram.begin() + 0x10020, 32,
                static_cast<uint8_t>(0x22));  // Green second body piece.
    std::fill_n(scaled.vram.begin() + 0x10040, 64,
                static_cast<uint8_t>(0x44));  // White 16x8 shadow.
    store16(&scaled.oam[0], 20);              // 8x8 body left at (20,20).
    store16(&scaled.oam[2], 20);
    store16(&scaled.oam[4], 0);
    store16(&scaled.oam[8], 20);              // 8x8 body right at (28,20).
    store16(&scaled.oam[10], 28);
    store16(&scaled.oam[12], 1);
    store16(&scaled.oam[16], 0x4000 | 28);    // 16x8 shadow at (20,28).
    store16(&scaled.oam[18], 20);
    store16(&scaled.oam[20], 2);
    const GbaForeignObjFocusTransform scaled_focus{
        GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION,
        20, 28, 100, 100,
        16, 16,
        GBA_FOREIGN_OBJ_FOCUS_PRESERVE_UNFOCUSED |
            GBA_FOREIGN_OBJ_FOCUS_ORIGIN_ONLY |
            GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE,
        0, 2,
        2, 1,
        192, 0, 0, 0,
    };
    gba::foreign_presentation_internal::set_obj_focus(&scaled_focus);
    scaled.ppu.render(scaled.rgb.data(), 0x1000, scaled.io.data(),
                      scaled.vram.data(), scaled.oam.data(), scaled.pal.data());
    dump_focus_screenshot_if_requested(scaled.rgb.data());
    // Pixel-center nearest-neighbor maps the 8px left tile to source columns
    // 0,2,3,4,6,7. Its scaled 6px span is immediately followed by the second
    // component's scaled span: no body gap or unscaled source residue.
    expect_pixel(&scaled.rgb[(94 * 240 + 100) * 3], 255, 0, 0,
                 "scaled composite samples first source pixel");
    expect_pixel(&scaled.rgb[(94 * 240 + 101) * 3], 0, 0, 255,
                 "scaled composite nearest-neighbor samples source pixel 2");
    expect_pixel(&scaled.rgb[(94 * 240 + 102) * 3], 255, 255, 255,
                 "scaled composite nearest-neighbor samples source pixel 3");
    expect_pixel(&scaled.rgb[(94 * 240 + 105) * 3], 132, 132, 132,
                 "scaled composite retains the right edge source pixel");
    expect_pixel(&scaled.rgb[(94 * 240 + 106) * 3], 0, 255, 0,
                 "scaled composite keeps second body piece contiguous");
    expect_pixel(&scaled.rgb[(100 * 240 + 100) * 3], 255, 255, 255,
                 "scaled source shadow follows the common feet anchor");
    expect_pixel(&scaled.rgb[(100 * 240 + 111) * 3], 255, 255, 255,
                 "scaled 16px shadow has a 12px nearest-neighbor span");
    expect_pixel(&scaled.rgb[(94 * 240 + 112) * 3], 0, 0, 255,
                 "scaled composite leaves pixels outside its new bounds alone");

    // The same descriptor clips normally at the native PPU edge; clipping is
    // still applied after the shared-anchor scale rather than mutating OAM.
    GbaForeignObjFocusTransform clipped_focus = scaled_focus;
    clipped_focus.destination_link_feet_x = -2;
    gba::foreign_presentation_internal::set_obj_focus(&clipped_focus);
    scaled.ppu.render(scaled.rgb.data(), 0x1000, scaled.io.data(),
                      scaled.vram.data(), scaled.oam.data(), scaled.pal.data());
    expect_pixel(&scaled.rgb[(94 * 240 + 0) * 3], 255, 255, 255,
                 "scaled composite clips its negative left edge");
    expect_pixel(&scaled.rgb[(94 * 240 + 4) * 3], 0, 255, 0,
                 "scaled composite keeps the clipped second piece aligned");
    gba::foreign_presentation_internal::set_obj_focus(nullptr);

    // The PPU independently validates the immutable descriptor. A corrupted
    // pointer that bypassed publication fails closed to the stock result.
    GbaForeignObjFocusTransform malformed_focus = focus;
    malformed_focus.flags = 0x80000000u;
    gba::foreign_presentation_internal::set_obj_focus(&malformed_focus);
    f.ppu.render(f.rgb.data(), 0x1000, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    if (std::memcmp(f.rgb.data(), stock.data(), stock.size()) != 0) {
        std::fprintf(stderr, "malformed OBJ focus did not fail closed\n");
        std::exit(1);
    }
    gba::foreign_presentation_internal::set_obj_focus(nullptr);

    // Affine and semi-transparent modes use the same translated decoded
    // coordinates before their established PPU paths, not a special blit.
    Fixture affine;
    disable_all_objects(affine);
    store16(&affine.pal[0], 0x7C00);
    store16(&affine.pal[0x202], 0x001F);
    std::fill_n(affine.vram.begin() + 0x10000, 32,
                static_cast<uint8_t>(0x11));
    // Matrix group zero is stored in the interleaved entries 0..3. OBJ 4 uses
    // it while those entries remain disabled.
    store16(&affine.oam[6], 0x0100);
    store16(&affine.oam[14], 0);
    store16(&affine.oam[22], 0);
    store16(&affine.oam[30], 0x0100);
    store16(&affine.oam[32], 0x0100 | 40);  // Affine OBJ at (20,40).
    store16(&affine.oam[34], 20);
    store16(&affine.oam[36], 0);
    const GbaForeignObjFocusTransform affine_focus{
        GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION,
        20, 40, 30, 50,
        8, 8,
        0,
        0, 0,
        0, 0,
        0, 0, 0,
    };
    gba::foreign_presentation_internal::set_obj_focus(&affine_focus);
    affine.ppu.render(affine.rgb.data(), 0x1000, affine.io.data(),
                      affine.vram.data(), affine.oam.data(), affine.pal.data());
    expect_pixel(&affine.rgb[(50 * 240 + 30) * 3], 255, 0, 0,
                 "focused affine OBJ reaches destination");

    Fixture translucent;
    disable_all_objects(translucent);
    store16(&translucent.pal[0], 0x7C00);
    store16(&translucent.pal[0x202], 0x001F);
    std::fill_n(translucent.vram.begin() + 0x10000, 32,
                static_cast<uint8_t>(0x11));
    store16(&translucent.oam[0], 0x0400 | 60);  // Mode 1 at (20,60).
    store16(&translucent.oam[2], 20);
    store16(&translucent.oam[4], 0);
    store16(&translucent.io[0x50], 0x2000);  // Backdrop is second target.
    store16(&translucent.io[0x52], 0x0808);
    const GbaForeignObjFocusTransform translucent_focus{
        GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION,
        20, 60, 30, 70,
        8, 8,
        GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE,
        0, 1,
        0, 0,
        192, 0, 0,
    };
    gba::foreign_presentation_internal::set_obj_focus(&translucent_focus);
    translucent.ppu.render(translucent.rgb.data(), 0x1000,
                            translucent.io.data(), translucent.vram.data(),
                            translucent.oam.data(), translucent.pal.data());
    expect_pixel(&translucent.rgb[(70 * 240 + 30) * 3], 132, 0, 132,
                 "focused semitransparent OBJ blends at destination");
    expect_pixel(&translucent.rgb[(70 * 240 + 36) * 3], 0, 0, 255,
                 "scaled semitransparent OBJ clips at its nearest-neighbor bounds");

    // Signed OAM wrap happens before focus; a clipped (-4,-4) OBJ can become
    // visible at (0,0) without mutating the wrapped guest OAM value.
    Fixture wrapped;
    disable_all_objects(wrapped);
    store16(&wrapped.pal[0], 0x7C00);
    store16(&wrapped.pal[0x202], 0x001F);
    std::fill_n(wrapped.vram.begin() + 0x10000, 32,
                static_cast<uint8_t>(0x11));
    store16(&wrapped.oam[0], 0x00FC);
    store16(&wrapped.oam[2], 0x01FC);
    store16(&wrapped.oam[4], 0);
    const GbaForeignObjFocusTransform wrapped_focus{
        GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION,
        0, 0, 4, 4,
        8, 8,
        0,
        0, 0,
        0, 0,
        0, 0, 0,
    };
    gba::foreign_presentation_internal::set_obj_focus(&wrapped_focus);
    wrapped.ppu.render(wrapped.rgb.data(), 0x1000, wrapped.io.data(),
                       wrapped.vram.data(), wrapped.oam.data(), wrapped.pal.data());
    expect_pixel(&wrapped.rgb[(4 * 240 + 4) * 3], 255, 0, 0,
                 "focused wrapped OBJ reaches unclipped destination");
    gba::foreign_presentation_internal::set_obj_focus(nullptr);
}

void test_affine_reference_reload_overrides_scanline_accumulation() {
    Fixture f;
    disable_all_objects(f);

    // Mode 1 BG2, 128x128 affine map at block 0, 256-color tiles at
    // character block 1. Tile 0 is red; its right-hand neighbor is green.
    const uint16_t dispcnt = 0x0401;
    store16(&f.io[0x0C], 0x0084);
    f.vram[0] = 0;
    f.vram[1] = 1;
    std::fill_n(f.vram.begin() + 0x4000, 64, static_cast<uint8_t>(1));
    std::fill_n(f.vram.begin() + 0x4040, 64, static_cast<uint8_t>(2));
    store16(&f.pal[2], 0x001F);
    store16(&f.pal[4], 0x03E0);

    store16(&f.io[0x20], 0x0100);  // PA = 1 pixel per output pixel.
    store16(&f.io[0x22], 0x0800);  // PB = 8 pixels per scanline.
    store16(&f.io[0x24], 0x0000);
    store16(&f.io[0x26], 0x0000);
    store32(&f.io[0x28], 0);
    store32(&f.io[0x2C], 0);

    f.ppu.render_scanline(0, dispcnt, f.io.data(), f.vram.data(),
                          f.oam.data(), f.pal.data());

    // HBlank DMA writes the same zero BG2X again. The write itself reloads the
    // hidden affine reference, so line 1 must still begin at red tile 0. The
    // old ref + y*PB shortcut incorrectly began at green tile 1.
    f.ppu.note_affine_reference_write(2, false);
    f.ppu.render_scanline(1, dispcnt, f.io.data(), f.vram.data(),
                          f.oam.data(), f.pal.data());

    // With no second reload, the internal reference advances by PB and line 2
    // correctly begins at green tile 1.
    f.ppu.render_scanline(2, dispcnt, f.io.data(), f.vram.data(),
                          f.oam.data(), f.pal.data());
    // Retain the three observed lines in a complete owned GPU frame.
    for (unsigned y = 3; y < 160; ++y)
        f.ppu.render_scanline(y, dispcnt, f.io.data(), f.vram.data(),
                              f.oam.data(), f.pal.data());
    f.ppu.mark_framebuffer_latched();
    const uint8_t* frame = f.ppu.latched_framebuffer();
    expect_pixel(frame + (0 * 240) * 3, 255, 0, 0,
                 "affine line 0 reference");
    expect_pixel(frame + (1 * 240) * 3, 255, 0, 0,
                 "affine HBlank reference reload");
    expect_pixel(frame + (2 * 240) * 3, 0, 255, 0,
                 "affine internal reference accumulation");
}

void test_wide_affine_filter_is_selective_and_bilinear() {
    Fixture f;
    disable_all_objects(f);

    // Mode 1 BG2, 128x128 affine map at block 0, 256-color tile data at
    // character block 1. Sample halfway between a red and green texel.
    const uint16_t dispcnt = 0x0401;
    store16(&f.io[0x0C], 0x0084);
    f.vram[0] = 0;
    f.vram[0x4000] = 1;
    f.vram[0x4001] = 2;
    f.vram[0x4008] = 1;
    f.vram[0x4009] = 2;
    store16(&f.pal[2], 0x001F);
    store16(&f.pal[4], 0x03E0);
    set_bg2_identity(f);
    store32(&f.io[0x28], 0x80);

    constexpr uint32_t margin = 24;
    f.ppu.set_view_margins(margin, margin, 0, 0);
    std::vector<uint8_t> wide(gba::GbaPpu::kMaxFramebufferBytes, 0);

    gba::g_ws_affine_filter_enabled = 0;
    gba::g_ws_affine_filter_provider = test_affine_filter;
    f.ppu.render(wide.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&wide[margin * 3], 255, 0, 0,
                 "wide affine nearest baseline");

    gba::g_ws_affine_filter_enabled = 1;
    f.ppu.render(wide.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&wide[margin * 3], 132, 132, 0,
                 "wide affine bilinear sample");

    gba::g_ws_affine_filter_provider = nullptr;
    f.ppu.render(wide.data(), dispcnt, f.io.data(), f.vram.data(),
                 f.oam.data(), f.pal.data());
    expect_pixel(&wide[margin * 3], 255, 0, 0,
                 "wide affine provider opt-in");
    gba::g_ws_affine_filter_enabled = 0;
}

// The latched frame is a VBlank snapshot: scanlines of the NEXT frame being
// composited must never show through latched_framebuffer(). (Regression test
// for the Minish Cap walk "warble": render_scanline used to write directly
// into the latched buffer, so any consumer reading it after the guest ran
// into the next frame's visible lines saw a horizontal one-frame tear.)
void test_latched_frame_immune_to_in_progress_scanlines() {
    Fixture f;
    f.ppu.reset();
    const uint16_t dispcnt = 0;  // mode 0, no layers -> backdrop everywhere

    store16(&f.pal[0], 0x001F);  // frame A backdrop: red
    for (uint32_t y = 0; y < gba::GbaPpu::kScreenHeight; ++y)
        f.ppu.render_scanline(y, dispcnt, f.io.data(), f.vram.data(),
                              f.oam.data(), f.pal.data());
    f.ppu.mark_framebuffer_latched();
    if (!f.ppu.has_latched_framebuffer()) {
        std::fprintf(stderr, "latch immunity: frame A did not latch\n");
        std::exit(1);
    }
    std::array<uint8_t, gba::GbaPpu::kFramebufferBytes> frame_a{};
    std::memcpy(frame_a.data(), f.ppu.latched_framebuffer(), frame_a.size());

    // Frame B starts compositing (guest ran past VBlank into visible lines).
    store16(&f.pal[0], 0x03E0);  // frame B backdrop: green
    for (uint32_t y = 0; y < gba::GbaPpu::kScreenHeight / 2; ++y)
        f.ppu.render_scanline(y, dispcnt, f.io.data(), f.vram.data(),
                              f.oam.data(), f.pal.data());
    if (std::memcmp(f.ppu.latched_framebuffer(), frame_a.data(),
                    frame_a.size()) != 0) {
        std::fprintf(stderr,
                     "latch immunity: in-progress frame B scanlines leaked "
                     "into the latched frame A snapshot\n");
        std::exit(1);
    }

    // Completing frame B and latching publishes it.
    for (uint32_t y = gba::GbaPpu::kScreenHeight / 2;
         y < gba::GbaPpu::kScreenHeight; ++y)
        f.ppu.render_scanline(y, dispcnt, f.io.data(), f.vram.data(),
                              f.oam.data(), f.pal.data());
    f.ppu.mark_framebuffer_latched();
    if (std::memcmp(f.ppu.latched_framebuffer(), frame_a.data(),
                    frame_a.size()) == 0) {
        std::fprintf(stderr,
                     "latch immunity: completed frame B failed to publish\n");
        std::exit(1);
    }
    expect_pixel(f.ppu.latched_framebuffer(), 0, 255, 0,
                 "latch immunity: frame B backdrop");
}

} // namespace

int ui_pixel_calls = 0;
int authored_ui_pixel(int x, int y, std::uint16_t* color) {
    ++ui_pixel_calls;
    if (x != -1 || y != -1) return 0;
    *color = 31;
    return 1;
}
void test_authored_ui_pixels_are_expanded_only() {
    Fixture f;
    store16(f.pal.data(),0x7C00);
    gba::g_ws_ui_pixel_provider = authored_ui_pixel;
    f.ppu.render(f.rgb.data(),0,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    if (ui_pixel_calls) std::exit(1);
    expect_pixel(f.rgb.data(),0,0,255,"native UI provider must be inert");
    f.ppu.set_view_margins(1,1,1,1);
    gba::g_ws_authored_margin_layers = 1;
    gba::g_ws_tilemap_provider = test_margin_tilemap;
    std::vector<std::uint8_t> wide(242*162*3);
    f.ppu.render(wide.data(),0,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),255,0,0,"authored UI at portrait/landscape corner");
    expect_pixel(wide.data()+(1*242+1)*3,0,0,255,"UI provider must preserve other pixels");
    gba::g_ws_ui_pixel_provider = nullptr;
    f.ppu.render(wide.data(),0,f.io.data(),f.vram.data(),f.oam.data(),f.pal.data());
    expect_pixel(wide.data(),0,0,255,"UI provider reset");
    gba::g_ws_authored_margin_layers = 0;
    gba::g_ws_tilemap_provider = nullptr;
}

// A zoomed-out room: two map layers larger than the screen and a HUD layer
// whose top left part moves to the corner of the picture.
struct RoomView {
    static constexpr int kPhaseX = 3, kPhaseY = 5, kWidth = 640, kHeight = 400;
    unsigned calls = 0;
    int edited_from = 1000;  // the room changes when this row is drawn
};
RoomView g_room;

int room_tiles(int bg, int x, int y, uint16_t* entry) {
    ++g_room.calls;
    if (bg == 0) return gba::kWsTilemapUnavailable;
    x += 200 + g_room.kPhaseX; y += 120 + g_room.kPhaseY;
    if (x < 0 || y < 0 || x >= g_room.kWidth || y >= g_room.kHeight) return gba::kWsTilemapUnavailable;
    const unsigned cell = unsigned(y >> 3) * 80u + unsigned(x >> 3) + unsigned(bg) * 977u +
        (y - 120 - g_room.kPhaseY >= g_room.edited_from ? 5u : 0u);
    *entry = uint16_t((cell * 40503u) & 0xffffu);
    return gba::kWsTilemapReplace;
}
int room_hud(int bg, int x, int y, int* sx, int* sy) {
    ++g_room.calls;
    if (bg != 0) return 0;
    if (x >= -240 && x < -112 && y >= -160 && y < -128) { *sx = (x + 240) / 2; *sy = (y + 160) / 2; return 1; }
    return x >= 0 && x < 64 && y >= 0 && y < 16 ? -1 : 0;
}
int room_span(int bg, int x, int y, int* columns, int* rows) {
    ++g_room.calls;
    *columns = *rows = 4096;
    if (bg == 0) {
        if (y < -128) return 0;
        if (y >= 0 && y < 16) { *rows = 16 - y; if (x < 0) *columns = -x; else if (x < 64) *columns = 64 - x; }
        else if (y < 0) *rows = -y;
        return 1;
    }
    x += 200 + g_room.kPhaseX; y += 120 + g_room.kPhaseY;
    if (x < 0) *columns = -x; else if (x < g_room.kWidth) *columns = 8 - (x & 7);
    if (y < 0) *rows = -y; else if (y < g_room.kHeight) *rows = 8 - (y & 7);
    return 1;
}

void test_large_views_ask_hooks_per_area() {
    Fixture f;
    unsigned seed = 1;
    for (auto& byte : f.vram) byte = uint8_t((seed = seed * 1103515245u + 12345u) >> 16);
    for (auto& byte : f.pal) byte = uint8_t((seed = seed * 1103515245u + 12345u) >> 16);
    disable_all_objects(f);
    for (int bg = 0; bg < 3; ++bg) {
        store16(&f.io[8 + bg * 2], uint16_t(bg | ((24 + bg * 2) << 8)));
        store16(&f.io[0x10 + bg * 4], uint16_t(g_room.kPhaseX + bg * 8));
        store16(&f.io[0x12 + bg * 4], g_room.kPhaseY);
    }
    store16(&f.io[0x50], 0x0442); store16(&f.io[0x52], 0x0808); // BG1 over BG2, half and half.
    constexpr uint16_t dispcnt = 0x0700;
    gba::g_ws_tilemap_provider = room_tiles;
    gba::g_ws_bg_xy_provider = room_hud; gba::g_ws_bg_xy_provider_layers = 1;
    gba::g_ws_authored_margin_layers = 1;
    f.ppu.set_view_margins(240, 240, 160, 160);
    const auto draw = [&](bool live, bool spans, int edited_from) {
        gba::g_ws_bg_span_provider = spans ? room_span : nullptr;
        g_room = {}; g_room.edited_from = edited_from;
        std::vector<uint8_t> image(f.ppu.render_bytes());
        if (!live) f.ppu.render(image.data(), dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
        else {
            for (unsigned y = 0; y < 160; ++y)
                f.ppu.render_scanline(y, dispcnt, f.io.data(), f.vram.data(), f.oam.data(), f.pal.data());
            f.ppu.mark_framebuffer_latched();
            std::memcpy(image.data(), f.ppu.latched_framebuffer(), image.size());
        }
        return image;
    };
    const auto require = [](bool ok, const char* what) {
        if (!ok) { std::fprintf(stderr, "%s\n", what); std::exit(1); }
    };
    for (bool live : {false, true}) {
        const auto single = draw(live, false, 1000);
        const unsigned single_calls = g_room.calls;
        require(draw(live, true, 1000) == single, "asking per area changed the picture");
        require(g_room.calls * 10 < single_calls, "a large view still asks for every sample");
    }
    // Rows drawn later see a room that changed in between, tile or no tile.
    // 3 is no multiple of 8: the change falls inside a row of map tiles.
    // Only the native rows are drawn later, so only they may be asked again.
    for (int row : {3, 60}) {
        const auto single = draw(true, false, row);
        require(draw(true, true, row) == single, "a promise outlived the moment it was made");
    }
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    // 720x480 with three layers was 38 MB per picture before rows shared lines.
    const auto before = test_gpu::context().stats();
    draw(true, true, 1000);
    const auto after = test_gpu::context().stats();
    require(after.frames > before.frames, "large view was not drawn");
    require((after.plane_bytes - before.plane_bytes) / (after.frames - before.frames) < 6000000,
        "a large view uploads equal rows more than once");
    require((after.draw_calls - before.draw_calls) / (after.frames - before.frames) < 12,
        "equal rows are drawn one at a time");
#endif
    gba::g_ws_bg_span_provider = nullptr;
    gba::g_ws_bg_xy_provider = nullptr; gba::g_ws_bg_xy_provider_layers = 0xf;
    gba::g_ws_tilemap_provider = nullptr; gba::g_ws_authored_margin_layers = 0;
}

int main() {
    test_authored_ui_pixels_are_expanded_only();
    test_large_views_ask_hooks_per_area();
    test_alpha_native_domain_and_green_precision();
    test_brightness_native_domain_and_green_precision();
    test_semitransparent_obj_ignores_window_effect_mask();
    test_obj_color_effects_follow_bldcnt();
    test_transparent_obj_lowers_stored_priority();
    test_extended_view_geometry_and_clamp();
    test_authored_portrait_geometry_and_composition();
    test_authored_ui_xy_uses_source_window_and_effects();
    test_extended_view_capability_policy();
    test_resize_driven_view_policy();
    test_extended_view_preserves_authentic_center();
    test_extended_bg_sample_remap_is_opt_in_and_native_inert();
    test_extended_view_snapshot_latch_policy();
    test_obj_only_palette_backdrop_is_not_policy_black();
    test_extended_view_obj_x_is_explicitly_opt_in();
    test_extended_view_obj_attr_x_is_explicitly_opt_in();
    test_extended_view_obj_native_clip_is_opt_in();
    test_world_bounds_clip_only_margin_world_objects();
    test_authored_margin_objects_preserve_center_and_depth();
    test_extended_view_extends_nearest_window_edge();
    test_wide_window_mapping_circle_and_native_isolation();
    test_wide_window_mapping_remaps_blend_and_obj_masks();
    test_bitmap_mode3_direct_color_and_affine_origin();
    test_bitmap_mode4_palette_transparency_and_page_flip();
    test_bitmap_mode5_bounds_and_page_flip();
    test_bitmap_mode_obj_compositing_and_obj_window();
    test_bitmap_mode_wide_center_and_margins();
    test_trusted_foreign_background_keeps_guest_objects_and_resets();
    test_bounded_foreign_screen_overlay_composites_under_objects();
    test_wide_foreign_screen_overlay_stays_in_native_viewport();
    test_foreign_background_preserves_only_named_hud_bg_map_cells();
    test_trusted_foreign_obj_focus_transforms_only_matching_objects();
    test_affine_reference_reload_overrides_scanline_accumulation();
    test_wide_affine_filter_is_selective_and_bilinear();
    test_latched_frame_immune_to_in_progress_scanlines();
    std::puts("ppu_smoke_tests: PASS");
    return 0;
}

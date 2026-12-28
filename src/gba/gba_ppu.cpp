// gba_ppu.cpp â€” see gba_ppu.h.

#include "gba_ppu.h"
#include "gba_color.h"
#include "gba_blend.h"
#include "gba_ui_layers.h"
#include "gba_render_profile.h"
#include "foreign_presentation_internal.h"
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
#include "gba_native_draw_frame.h"
#include "gba_native_raster.h"
#endif

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include "snapshot.h"

namespace gba {

#if defined(GBARECOMP_ORDERED_DRAW_TEST_COVERAGE)
static uint64_t ordered_draw_test_rows = 0;
extern "C" uint64_t gba_ordered_draw_test_rows() { return ordered_draw_test_rows; }
static uint64_t ordered_wide_draw_test_rows = 0;
extern "C" uint64_t gba_ordered_wide_draw_test_rows() { return ordered_wide_draw_test_rows; }
static uint64_t ordered_wide_text_span_test_jobs = 0;
extern "C" uint64_t gba_ordered_wide_text_span_test_jobs() { return ordered_wide_text_span_test_jobs; }
#endif

// Widescreen margin tilemap provider (Step C). When set (by the runtime-side
// sidecar) and the wide path samples a margin column (hardware x outside
// 0..239), the BG text-tilemap entry is sourced from this hook (the true
// extended world) instead of the wrapped 256px ring. Returns nonzero + fills
// *out_entry when data is available. nullptr (default) = vanilla wide behavior.
// Layering-clean: the PPU only calls a nullable pointer; the sidecar owns it.
extern "C" int (*g_ws_tilemap_provider)(int bg, int hw_x, int screen_y,
                                        uint16_t* out_entry) = nullptr;
extern "C" int (*g_ws_bg_x_provider)(int bg, int output_x, int screen_y,
                                     int* out_hw_x) = nullptr;
extern "C" unsigned g_ws_bg_x_provider_layers = 0xFu;
extern "C" int (*g_ws_bg_xy_provider)(int, int, int, int*, int*) = nullptr;
extern "C" unsigned g_ws_bg_xy_provider_layers = 0xFu;
extern "C" int (*g_ws_window_x_provider)(int, int, int*) = nullptr;
extern "C" int (*g_ws_ui_pixel_provider)(int, int, std::uint16_t*) = nullptr;
extern "C" int g_ws_affine_filter_enabled = 0;
extern "C" int (*g_ws_affine_filter_provider)(int, int) = nullptr;
extern "C" int g_ws_authored_margin_layers = 0;
extern "C" int g_ws_native_view_left = -1;

// Widescreen pillarbox (Step C policy): when nonzero, the wide path renders the
// margin columns (outside the central 240) as solid black instead of extended
// world â€” used for non-overworld screens (menus, battles, transitions) so they
// are letterboxed rather than garbled. Set per-frame by the runtime policy.
extern "C" int g_ws_pillarbox = 0;
extern "C" int g_ws_pillarbox_left = 0;
extern "C" int g_ws_pillarbox_right = 0;
extern "C" int (*g_ws_obj_x_provider)(int, int*) = nullptr;
extern "C" int (*g_ws_obj_attr_x_provider)(int, std::uint16_t,
                                            std::uint16_t, std::uint16_t,
                                            int*) = nullptr;
// Opt-in OBJ margin policy: clip OBJ pixels to the native 240px viewport in
// expanded rendering. Games routinely park sprites just past the visible edge
// (signed 9-bit OAM X, or Y-wrapped); without this clip those parked sprites
// become visible inside widescreen margins. Default off preserves each
// established per-game behavior. g_ws_obj_attr_x_provider/g_ws_obj_x_provider
// still run first, so a game can re-place known-safe HUD sprites and clip the
// rest.
extern "C" int g_ws_obj_native_clip = 0;
extern "C" int (*g_ws_obj_world_bounds_provider)(int, int*, int*) = nullptr;
extern "C" int (*g_ws_obj_x_period_provider)(int, std::uint16_t,
    std::uint16_t, std::uint16_t) = nullptr;
extern "C" int (*g_ws_obj_window_x_provider)(int, int, int*) = nullptr;
extern "C" int (*g_ws_bg_span_provider)(int, int, int, int*, int*) = nullptr;
extern "C" unsigned (*g_ws_obj_scale_provider)(int) = nullptr;
extern "C" int (*g_ws_obj_attr_y_provider)(int, std::uint16_t,
                                            std::uint16_t, std::uint16_t,
                                            int*) = nullptr;
extern "C" const WsMarginObjPixel* (*g_ws_obj_margin_provider)(int, int*, int*) = nullptr;

namespace {
struct ReadOnlyWideBgProviders {
    decltype(g_ws_tilemap_provider) tilemap = nullptr;
    decltype(g_ws_bg_x_provider) x = nullptr;
    decltype(g_ws_bg_xy_provider) xy = nullptr;
    WsBgXRowProvider x_rows = nullptr;
    bool published = false, tilemap_tile_invariant = false;
    bool matches() const {
        return published && tilemap == g_ws_tilemap_provider &&
            x == g_ws_bg_x_provider && xy == g_ws_bg_xy_provider;
    }
};
ReadOnlyWideBgProviders read_only_wide_bg;
}

void publish_read_only_wide_bg_providers(WsBgXRowProvider x_rows,
                                         bool tilemap_tile_invariant) {
    read_only_wide_bg = {g_ws_tilemap_provider, g_ws_bg_x_provider,
        g_ws_bg_xy_provider, x_rows, true, tilemap_tile_invariant};
}
void clear_read_only_wide_bg_providers() { read_only_wide_bg = {}; }

namespace {

// These pointers have no C linkage and are deliberately not declared by the
// public PPU header. Only the engine-internal seam below can publish them.
const std::uint16_t* g_foreign_background = nullptr;
const GbaForeignObjFocusTransform* g_foreign_obj_focus = nullptr;
const GbaForeignScreenOverlay* g_foreign_screen_overlay = nullptr;

}  // namespace

namespace foreign_presentation_internal {

void set_background(const std::uint16_t* pixels) { g_foreign_background = pixels; }
const std::uint16_t* background() { return g_foreign_background; }
void set_obj_focus(const GbaForeignObjFocusTransform* focus) {
    g_foreign_obj_focus = focus;
}
const GbaForeignObjFocusTransform* obj_focus() { return g_foreign_obj_focus; }
void set_screen_overlay(const GbaForeignScreenOverlay* overlay) {
    g_foreign_screen_overlay = overlay;
}
const GbaForeignScreenOverlay* screen_overlay() { return g_foreign_screen_overlay; }
void clear() {
    g_foreign_background = nullptr;
    g_foreign_obj_focus = nullptr;
    g_foreign_screen_overlay = nullptr;
}

}  // namespace foreign_presentation_internal

GbaPpu::GbaPpu()  = default;
GbaPpu::~GbaPpu() = default;

void GbaPpu::serialize(gbarecomp::debug::SnapshotWriter& w) const {
    w.u32(scanline_);
    w.u32(dot_in_scanline_);
    w.u32(cycle_in_dot_);
    w.u16(vcount_);
    w.u64(frame_count_);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    // Presentation caches are not guest state. Saving hardware state must not
    // request GPU pixels or depend on whether an observer read a frame.
    w.boolean(false);
    const std::array<uint8_t, kFramebufferBytes> blank{};
    w.bytes(blank.data(), blank.size());
#else
    w.boolean(has_latched_fb_);
    // Snapshot layout remains the fixed native 240x160 payload. At native width
    // retain the historical byte-for-byte path. A wide latch is row-major at
    // render_width(), so its first kFramebufferBytes are NOT the native image;
    // explicitly crop the authentic center instead. This also makes a wide save
    // useful when loaded later in faithful mode.
    if (!view_expanded()) {
        w.bytes(latched_fb_.data(), kFramebufferBytes);
    } else {
        std::array<uint8_t, kFramebufferBytes> center{};
        constexpr std::size_t kNativeStride = kScreenWidth * 3u;
        const std::size_t wide_stride = render_width() * 3u;
        const std::size_t center_x = extra_left_ * 3u;
        for (std::size_t y = 0; y < kScreenHeight; ++y) {
            std::memcpy(center.data() + y * kNativeStride,
                        latched_fb_.data() + (y + extra_top_) * wide_stride + center_x,
                        kNativeStride);
        }
        w.bytes(center.data(), center.size());
    }
#endif
}

void GbaPpu::deserialize(gbarecomp::debug::SnapshotReader& r) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    invalidate_native_draw();
#endif
    if (high_resolution_) high_resolution_->invalidate();
    // Foreign presentation is intentionally not save-state data.  A selected
    // trusted mod must explicitly republish a newly valid buffer after load.
    foreign_presentation_internal::clear();
    scanline_        = r.u32();
    dot_in_scanline_ = r.u32();
    cycle_in_dot_    = r.u32();
    vcount_          = r.u16();
    frame_count_     = r.u64();
    const bool serialized_latch = r.boolean();
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    std::array<uint8_t, kFramebufferBytes> ignored_presentation{};
    r.bytes(ignored_presentation.data(), ignored_presentation.size());
    (void)serialized_latch;
    has_latched_fb_ = false;
    // The next complete hardware capture regenerates the host display.
    std::fill(work_fb_.begin(), work_fb_.end(), 0);
    std::fill(latched_fb_.begin(), latched_fb_.end(), 0);
#else
    if (!view_expanded()) {
        // Historical native-width restore path, deliberately unchanged.
        has_latched_fb_ = serialized_latch;
        r.bytes(latched_fb_.data(), kFramebufferBytes);
        // Seed the scanline compositor with the restored frame: a state saved
        // mid-frame resumes rendering at scanline_, so rows at and below it
        // are not re-rendered until the frame after next. Without the seed
        // those rows of the first latched frame would be stale garbage.
        std::memcpy(work_fb_.data(), latched_fb_.data(), kFramebufferBytes);
    } else {
        // The fixed-size payload has no authored wide margins. Consume it to
        // preserve snapshot framing, then invalidate only the presentation
        // latch; the next present renders a fresh wide frame from restored GBA
        // state. Device timing/frame counters above remain fully restored.
        std::array<uint8_t, kFramebufferBytes> native_latch{};
        r.bytes(native_latch.data(), native_latch.size());
        has_latched_fb_ = false;
        // Seed the compositor's authentic center from the restored native
        // frame (margins stay whatever the pillarbox policy paints), so rows
        // the resumed mid-frame render never revisits before the next latch
        // show the restored image instead of stale pre-load pixels.
        constexpr std::size_t kNativeStride = kScreenWidth * 3u;
        const std::size_t wide_stride = render_width() * 3u;
        const std::size_t center_x = extra_left_ * 3u;
        for (std::size_t y = 0; y < kScreenHeight; ++y) {
            std::memcpy(work_fb_.data() + (y + extra_top_) * wide_stride + center_x,
                        native_latch.data() + y * kNativeStride,
                        kNativeStride);
        }
        // A host may re-present immediately after load, before a game-owned
        // state-epoch hook has invalidated/rebuilt its margin caches. Fail those
        // unauthored margins closed for that interim render; the game's normal
        // publish policy reauthorizes them once restored-state data is ready.
        g_ws_pillarbox = g_ws_authored_margin_layers ? 0 : 1;
        g_ws_pillarbox_left = 0;
        g_ws_pillarbox_right = 0;
    }
#endif
    // The snapshot format predates the PPU's internal affine reference
    // accumulator. Reconstruct it from live BGxX/Y on the next scanline.
    affine_line_ = {};
}

void GbaPpu::reset() {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    invalidate_native_draw();
#endif
    if (high_resolution_) high_resolution_->invalidate();
    foreign_presentation_internal::clear();
    scanline_ = 0;
    dot_in_scanline_ = 0;
    cycle_in_dot_ = 0;
    vcount_ = 0;
    frame_count_ = 0;
    has_latched_fb_ = false;
    affine_line_ = {};
    std::memset(latched_fb_.data(), 0xFF, latched_fb_.size());
    std::memset(work_fb_.data(), 0xFF, work_fb_.size());
}

void GbaPpu::set_view_margins(uint32_t left, uint32_t right,
                              uint32_t top, uint32_t bottom) {
    // Geometry alone cannot authorize vertical content. The compositor also
    // requires authored providers; otherwise those rows stay black.
    const uint32_t next_left = left > kMaxExtraX ? kMaxExtraX : left;
    const uint32_t next_right = right > kMaxExtraX ? kMaxExtraX : right;
    const uint32_t next_top = top > kMaxExtraY ? kMaxExtraY : top;
    const uint32_t next_bottom = bottom > kMaxExtraY ? kMaxExtraY : bottom;
    if (next_left != extra_left_ || next_right != extra_right_ ||
        next_top != extra_top_ || next_bottom != extra_bottom_) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        invalidate_native_draw();
#endif
        // A latched frame is laid out at the old stride. Force one fresh
        // render after a live resize rather than interpreting it at the new
        // dimensions. Timing state and guest memory remain untouched.
        has_latched_fb_ = false;
        if (high_resolution_) high_resolution_->invalidate();
    }
    extra_left_ = next_left;
    extra_right_ = next_right;
    extra_top_ = next_top;
    extra_bottom_ = next_bottom;
}

GbaPpu::TickEvents GbaPpu::tick(uint32_t cycles, uint16_t vcount_compare) {
    // Coarse but correct: walk dot-by-dot, advancing scanline counters
    // as we cross dot boundaries. The cycle_in_dot_ accumulator lets
    // sub-dot ticks (less than 4 cycles) stash residue for the next
    // call.
    TickEvents ev{};
    cycle_in_dot_ += cycles;
    while (cycle_in_dot_ >= kCyclesPerDot) {
        cycle_in_dot_ -= kCyclesPerDot;
        bool was_visible = (dot_in_scanline_ < kDotsVisible);
        ++dot_in_scanline_;
        if (was_visible && dot_in_scanline_ == kDotsVisible) {
            ev.hblank_started = true;
        }
        if (dot_in_scanline_ >= kDotsPerScanline) {
            dot_in_scanline_ = 0;
            bool was_in_visible_window = (scanline_ < kLinesVisible);
            ++scanline_;
            if (scanline_ >= kLinesTotal) {
                scanline_ = 0;
                ++frame_count_;
                ev.frame_completed = true;
            }
            vcount_ = static_cast<uint16_t>(scanline_);
            if (was_in_visible_window && scanline_ == kLinesVisible) {
                ev.vblank_started = true;
            }
            if (vcount_ == vcount_compare) {
                ev.vcount_matched = true;
            }
        }
    }
    return ev;
}

uint32_t GbaPpu::cycles_until_next_event() const {
    uint32_t target_dot = (dot_in_scanline_ < kDotsVisible)
        ? kDotsVisible
        : kDotsPerScanline;
    uint32_t cycles = (target_dot - dot_in_scanline_) * kCyclesPerDot;
    if (cycles > cycle_in_dot_) cycles -= cycle_in_dot_;
    else cycles = 1;
    return cycles ? cycles : 1;
}

// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// Renderer (Phase 2.4)
// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
//
// Scope: enough to draw the GBA BIOS boot intro. The BIOS intro uses
// DISPCNT = 0x1002 (BG mode 2, OBJ enabled, all BGs disabled), so we
// only need OBJ (sprite) compositing for this milestone.
//
// References: GBATEK Â§ "GBA OBJs - OAM", Â§ "GBA Palettes",
//             Â§ "GBA VRAM Character Data".

namespace {

// Sprite shape Ã— size â†’ (width, height) in pixels.
//   shape: 0=square, 1=horizontal, 2=vertical
//   size:  0..3
constexpr int kSpriteWH[3][4][2] = {
    // square
    {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
    // horizontal
    {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
    // vertical
    {{8, 16}, {8, 32}, {16, 32}, {32, 64}},
};

// Keep the descriptor bounded to the visible native PPU domain. This limits
// the trusted presentation input without imposing game-specific coordinates.
bool valid_foreign_obj_focus(const GbaForeignObjFocusTransform* focus) {
    return focus &&
           focus->abi_version == GBA_FOREIGN_OBJ_FOCUS_ABI_VERSION &&
           focus->source_radius_x <= GbaPpu::kScreenWidth &&
           focus->source_radius_y <= GbaPpu::kScreenHeight &&
           (focus->source_obj_scale_q8_8 == 0 ||
            (focus->source_obj_scale_q8_8 >=
                 GBA_FOREIGN_OBJ_FOCUS_SCALE_MIN_Q8_8 &&
             focus->source_obj_scale_q8_8 <=
                 GBA_FOREIGN_OBJ_FOCUS_SCALE_MAX_Q8_8 &&
             (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) != 0)) &&
           focus->reserved == 0 &&
           focus->hud_bg_layer_mask <= 0x0fu &&
           focus->hud_bg_map_rect_count <= GBA_FOREIGN_OBJ_FOCUS_MAX_HUD_BG_MAP_RECTS &&
           focus->hud_bg_reserved == 0 &&
           ((focus->hud_bg_map_rect_count == 0 &&
             focus->hud_bg_layer_mask == 0 &&
             focus->hud_bg_map_tile_x == 0 && focus->hud_bg_map_tile_y == 0 &&
             focus->hud_bg_map_tile_width == 0 &&
             focus->hud_bg_map_tile_height == 0 &&
             focus->hud_bg_output_x == 0 && focus->hud_bg_output_y == 0 &&
             focus->hud_bg_output_width == 0 &&
             focus->hud_bg_output_height == 0) ||
            (focus->hud_bg_map_rect_count == 1 &&
             focus->hud_bg_layer_mask != 0 &&
             focus->hud_bg_map_tile_width != 0 &&
             focus->hud_bg_map_tile_height != 0 &&
             focus->hud_bg_map_tile_x < 64 && focus->hud_bg_map_tile_y < 64 &&
             static_cast<unsigned>(focus->hud_bg_map_tile_x) +
                     focus->hud_bg_map_tile_width <= 64 &&
             static_cast<unsigned>(focus->hud_bg_map_tile_y) +
                     focus->hud_bg_map_tile_height <= 64 &&
             focus->hud_bg_output_width != 0 &&
             focus->hud_bg_output_height != 0 &&
             focus->hud_bg_output_x < GbaPpu::kScreenWidth &&
             focus->hud_bg_output_y < GbaPpu::kScreenHeight &&
             static_cast<unsigned>(focus->hud_bg_output_x) +
                     focus->hud_bg_output_width <= GbaPpu::kScreenWidth &&
             static_cast<unsigned>(focus->hud_bg_output_y) +
                     focus->hud_bg_output_height <= GbaPpu::kScreenHeight)) &&
           (focus->flags & ~(GBA_FOREIGN_OBJ_FOCUS_PRESERVE_UNFOCUSED |
                             GBA_FOREIGN_OBJ_FOCUS_ORIGIN_ONLY |
                             GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE |
                             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_LARGE_NEARBY |
                             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NEARBY_NONMATCHING |
                             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM)) == 0 &&
           ((focus->flags &
             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM) == 0 ||
            (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) != 0) &&
           ((focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) == 0 ||
            (focus->source_obj_tile_count != 0 &&
             focus->source_obj_tile_base < 1024u &&
             static_cast<unsigned>(focus->source_obj_tile_base) +
                 static_cast<unsigned>(focus->source_obj_tile_count) <= 1024u &&
             (focus->source_aux_obj_tile_count == 0 ||
              (focus->source_aux_obj_tile_base < 1024u &&
               static_cast<unsigned>(focus->source_aux_obj_tile_base) +
                   static_cast<unsigned>(focus->source_aux_obj_tile_count) <= 1024u))));
}

// Keep the portal/effect input small enough to be independently reviewable
// and to bound all per-scanline pointer arithmetic. Pointer lifetime remains
// owned by the trusted publishing plugin, just as it does for the existing
// foreign background/focus descriptors.
bool valid_foreign_screen_overlay(const GbaForeignScreenOverlay* overlay) {
    return overlay &&
           overlay->abi_version == GBA_FOREIGN_SCREEN_OVERLAY_ABI_VERSION &&
           overlay->pixels && overlay->alpha_q4 &&
           overlay->width != 0 && overlay->height != 0 &&
           overlay->width <= GBA_FOREIGN_SCREEN_OVERLAY_MAX_WIDTH &&
           overlay->height <= GBA_FOREIGN_SCREEN_OVERLAY_MAX_HEIGHT &&
           overlay->stride >= overlay->width &&
           overlay->stride <= GBA_FOREIGN_SCREEN_OVERLAY_MAX_WIDTH &&
           overlay->reserved16 == 0 && overlay->reserved32 == 0;
}

bool focus_contains(const GbaForeignObjFocusTransform& focus, int x, int y) {
    const int min_x = static_cast<int>(focus.source_link_feet_x) -
                      static_cast<int>(focus.source_radius_x);
    const int max_x = static_cast<int>(focus.source_link_feet_x) +
                      static_cast<int>(focus.source_radius_x);
    const int min_y = static_cast<int>(focus.source_link_feet_y) -
                      static_cast<int>(focus.source_radius_y);
    const int max_y = static_cast<int>(focus.source_link_feet_y) +
                      static_cast<int>(focus.source_radius_y);
    return x >= min_x && x <= max_x && y >= min_y && y <= max_y;
}

bool foreign_hud_bg_map_contains(const GbaForeignObjFocusTransform* focus,
                                 uint32_t layer, uint32_t tile_x,
                                 uint32_t tile_y, uint32_t output_x,
                                 uint32_t output_y) {
    return valid_foreign_obj_focus(focus) &&
           focus->hud_bg_map_rect_count != 0 && layer < 4 &&
           (focus->hud_bg_layer_mask & (1u << layer)) != 0 &&
           tile_x >= focus->hud_bg_map_tile_x &&
           tile_y >= focus->hud_bg_map_tile_y &&
           tile_x < static_cast<uint32_t>(focus->hud_bg_map_tile_x) +
                        focus->hud_bg_map_tile_width &&
           tile_y < static_cast<uint32_t>(focus->hud_bg_map_tile_y) +
                        focus->hud_bg_map_tile_height &&
           output_x >= focus->hud_bg_output_x &&
           output_y >= focus->hud_bg_output_y &&
           output_x < static_cast<uint32_t>(focus->hud_bg_output_x) +
                          focus->hud_bg_output_width &&
           output_y < static_cast<uint32_t>(focus->hud_bg_output_y) +
                          focus->hud_bg_output_height;
}

// Presentation-only translation. It reads a trusted immutable descriptor and
// operates on decoded local coordinates; guest OAM and memory stay untouched.
enum class ForeignObjFocusAction { kKeep, kTranslate, kSuppress };

struct ForeignObjFocusResult {
    ForeignObjFocusAction action = ForeignObjFocusAction::kKeep;
    int scale_q8_8 = GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8;
};

int round_scaled_offset(int offset, int scale_q8_8) {
    const int scaled = offset * scale_q8_8;
    return scaled >= 0 ?
        (scaled + GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8 / 2) /
            GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8 :
        -((-scaled + GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8 / 2) /
          GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8);
}

int scaled_extent(int extent, int scale_q8_8) {
    const int scaled = (extent * scale_q8_8 +
                        static_cast<int>(GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8) / 2) /
                       static_cast<int>(GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8);
    return std::max(1, scaled);
}

int nearest_source_pixel(int destination_pixel, int source_extent,
                         int destination_extent) {
    // Map pixel centers, rather than tile origins, so a nearest-neighbor
    // downscale retains both edges of an 8x8 source tile.
    return ((destination_pixel * 2 + 1) * source_extent) /
           (destination_extent * 2);
}

ForeignObjFocusResult apply_foreign_obj_focus(int* sx, int* sy, int width,
                                              int height, uint32_t tile_num,
                                              bool scale_non_affine,
                                              uint32_t oam_index) {
    const GbaForeignObjFocusTransform* focus =
        foreign_presentation_internal::obj_focus();
    if (!sx || !sy || width <= 0 || height <= 0 ||
        !valid_foreign_obj_focus(focus)) {
        return {};
    }
    const bool origin_matches = focus_contains(*focus, *sx, *sy);
    const bool center_matches =
        focus_contains(*focus, *sx + width / 2, *sy + height / 2);
    const bool in_main_range =
        tile_num >= focus->source_obj_tile_base &&
        tile_num < static_cast<uint32_t>(focus->source_obj_tile_base) +
                       focus->source_obj_tile_count;
    const bool in_aux_range = focus->source_aux_obj_tile_count != 0 &&
        tile_num >= focus->source_aux_obj_tile_base &&
        tile_num < static_cast<uint32_t>(focus->source_aux_obj_tile_base) +
                       focus->source_aux_obj_tile_count;
    const bool tile_matches =
        (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) == 0 ||
        in_main_range || in_aux_range;
    if (!tile_matches) {
        if ((focus->flags &
             GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NONMATCHING_EXCEPT_HUD_OAM) != 0) {
            // The plugin's exact bit is derived from current gHUD metadata and
            // this OAM entry, so a playfield OBJ cannot survive by sharing a
            // broad native priority class with a heart or button glyph.
            const bool is_hud = oam_index < 64u
                ? (focus->hud_oam_mask_lo & (UINT64_C(1) << oam_index)) != 0
                : (focus->hud_oam_mask_hi & (UINT64_C(1) << (oam_index - 64u))) != 0;
            if (is_hud) return {};
            return {ForeignObjFocusAction::kSuppress};
        }
        const bool nearby = origin_matches || center_matches;
        const bool suppress_any =
            (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_NEARBY_NONMATCHING) != 0;
        const bool suppress_large =
            (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SUPPRESS_LARGE_NEARBY) != 0 &&
            (width >= 32 || height >= 32);
        if (nearby && (suppress_any || suppress_large)) {
            return {ForeignObjFocusAction::kSuppress};
        }
        return {};
    }
    if (!origin_matches &&
        ((focus->flags & GBA_FOREIGN_OBJ_FOCUS_ORIGIN_ONLY) != 0 ||
         !center_matches)) {
        return {};
    }
    // Scaling needs the same explicit, bounded source allocation that selects
    // Link's composite body/shadow. A geometry-only focus may translate but
    // cannot accidentally resample a nearby guest OBJ.
    const bool has_bounded_source_tiles =
        (focus->flags & GBA_FOREIGN_OBJ_FOCUS_SOURCE_TILE_RANGE) != 0;
    const int scale_q8_8 =
        scale_non_affine && has_bounded_source_tiles &&
            focus->source_obj_scale_q8_8 != 0 ?
        focus->source_obj_scale_q8_8 : GBA_FOREIGN_OBJ_FOCUS_SCALE_IDENTITY_Q8_8;
    *sx = static_cast<int>(focus->destination_link_feet_x) +
        round_scaled_offset(*sx - static_cast<int>(focus->source_link_feet_x),
                            scale_q8_8);
    *sy = static_cast<int>(focus->destination_link_feet_y) +
        round_scaled_offset(*sy - static_cast<int>(focus->source_link_feet_y),
                            scale_q8_8);
    return {ForeignObjFocusAction::kTranslate, scale_q8_8};
}

// Convert 16-bit GBA color (0BBBBBGGGGGRRRRR) to 24-bit RGB888.
using color::to_rgb888;
using color::blend_alpha_gba555;
using color::brighten_gba555;
using color::darken_gba555;

inline uint16_t load_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
} // namespace

// Read a signed 16-bit Q8.8 affine parameter from IO.
static inline int32_t read_s16(const uint8_t* io, uint32_t off) {
    int16_t v = static_cast<int16_t>(
        io[off] | (io[off + 1] << 8));
    return static_cast<int32_t>(v);
}

// Read a signed 28-bit Q19.8 reference coord from IO (BGxX/BGxY).
// Bits 27..0 are the value; the field is sign-extended from bit 27.
static inline int32_t read_s28_ref(const uint8_t* io, uint32_t off) {
    uint32_t v = static_cast<uint32_t>(io[off]) |
                 (static_cast<uint32_t>(io[off + 1]) <<  8) |
                 (static_cast<uint32_t>(io[off + 2]) << 16) |
                 (static_cast<uint32_t>(io[off + 3]) << 24);
    v &= 0x0FFFFFFFu;
    if (v & 0x08000000u) v |= 0xF0000000u;
    return static_cast<int32_t>(v);
}

static inline void write_s28_ref(uint8_t* io, uint32_t off, int32_t value) {
    const uint32_t v = static_cast<uint32_t>(value) & 0x0FFFFFFFu;
    io[off + 0] = static_cast<uint8_t>(v);
    io[off + 1] = static_cast<uint8_t>(v >> 8);
    io[off + 2] = static_cast<uint8_t>(v >> 16);
    io[off + 3] = static_cast<uint8_t>(v >> 24);
}

namespace {

bool obj_texel_opaque(const uint8_t* vram,
                      uint32_t obj_tile_base,
                      bool obj_1d_mapping,
                      uint32_t tile_num,
                      int tiles_w,
                      bool color256,
                      int tex_x,
                      int tex_y) {
    int tile_x_in_sprite = tex_x >> 3;
    int tile_y_in_sprite = tex_y >> 3;
    int px_in_tile       = tex_x & 7;
    int py_in_tile       = tex_y & 7;

    uint32_t this_tile;
    if (obj_1d_mapping) {
        this_tile = tile_num + (tile_y_in_sprite * tiles_w + tile_x_in_sprite) *
                                (color256 ? 2u : 1u);
    } else {
        this_tile = tile_num + (tile_y_in_sprite * 32u) +
                    tile_x_in_sprite * (color256 ? 2u : 1u);
    }
    uint32_t tile_off = obj_tile_base + this_tile * 32u;
    if (color256) {
        uint32_t off = tile_off + py_in_tile * 8 + px_in_tile;
        if (off + 1 > 96u * 1024u) return false;
        return vram[off] != 0;
    }
    uint32_t off = tile_off + py_in_tile * 4 + (px_in_tile / 2);
    if (off + 1 > 96u * 1024u) return false;
    uint8_t b = vram[off];
    uint8_t pal_index = (px_in_tile & 1) ? (b >> 4) : (b & 0x0F);
    return pal_index != 0;
}

void mark_obj_window_scanline(bool* mask,
                              uint32_t y,
                              uint16_t dispcnt,
                              const uint8_t* vram,
                              const uint8_t* oam,
                              uint32_t kScreenWidth,
                              uint32_t kScreenHeight) {
    if (y >= kScreenHeight) return;
    if ((dispcnt & 0x8000u) == 0) return;

    uint32_t bg_mode = dispcnt & 0x07u;
    constexpr uint32_t obj_tile_base = 0x10000u;
    bool obj_1d_mapping = (dispcnt & 0x0040u) != 0;

    for (int idx = 127; idx >= 0; --idx) {
        const uint8_t* entry = oam + idx * 8;
        uint16_t attr0 = load_u16_le(&entry[0]);
        uint16_t attr1 = load_u16_le(&entry[2]);
        uint16_t attr2 = load_u16_le(&entry[4]);

        bool rot_scale = (attr0 & 0x0100u) != 0;
        bool disable_or_double = (attr0 & 0x0200u) != 0;
        if (!rot_scale && disable_or_double) continue;
        uint32_t obj_mode = (attr0 >> 10) & 0x3u;
        if (obj_mode != 2) continue;

        uint32_t shape = (attr0 >> 14) & 0x3u;
        if (shape >= 3) continue;
        uint32_t size  = (attr1 >> 14) & 0x3u;
        int sw = kSpriteWH[shape][size][0];
        int sh = kSpriteWH[shape][size][1];

        int sy = static_cast<int>(attr0 & 0xFFu);
        int sx = static_cast<int>(attr1 & 0x1FFu);
        if (sy >= 160) sy -= 256;
        if (sx & 0x100) sx -= 0x200;

        bool color256 = (attr0 & 0x2000u) != 0;
        uint32_t tile_num = attr2 & 0x3FFu;
        // Bitmap BGs consume the lower half of OBJ VRAM. Hardware preserves
        // the normal tile-number origin and ignores tiles 0..511 rather than
        // rebasing tile 0 to 0x14000.
        if (bg_mode >= 3 && tile_num < 512u) continue;
        int tiles_w = sw / 8;
        int tiles_h = sh / 8;

        if (rot_scale) {
            int bw = disable_or_double ? sw * 2 : sw;
            int bh = disable_or_double ? sh * 2 : sh;
            int j = static_cast<int>(y) - sy;
            if (j < 0 || j >= bh) continue;

            int affine_group = (attr1 >> 9) & 0x1Fu;
            const uint8_t* ag = oam + affine_group * 0x20u;
            int32_t pa = read_s16(ag, 0x06);
            int32_t pb = read_s16(ag, 0x0E);
            int32_t pc = read_s16(ag, 0x16);
            int32_t pd = read_s16(ag, 0x1E);

            int half_bw = bw >> 1;
            int half_bh = bh >> 1;
            int half_sw = sw >> 1;
            int half_sh = sh >> 1;
            int dy = j - half_bh;
            for (int i = 0; i < bw; ++i) {
                int screen_x = sx + i;
                if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) continue;
                int dx = i - half_bw;
                int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                if (tex_x < 0 || tex_x >= sw) continue;
                if (tex_y < 0 || tex_y >= sh) continue;
                if (obj_texel_opaque(vram, obj_tile_base, obj_1d_mapping,
                                     tile_num, tiles_w, color256,
                                     tex_x, tex_y)) {
                    mask[screen_x] = true;
                }
            }
            continue;
        }

        int line = static_cast<int>(y) - sy;
        if (line < 0 || line >= sh) continue;
        bool hflip = (attr1 & 0x1000u) != 0;
        bool vflip = (attr1 & 0x2000u) != 0;
        int ty = line >> 3;
        int py = line & 7;
        int src_ty = vflip ? (tiles_h - 1 - ty) : ty;
        int src_py = vflip ? (7 - py) : py;
        for (int tx = 0; tx < tiles_w; ++tx) {
            int src_tx = hflip ? (tiles_w - 1 - tx) : tx;
            for (int px = 0; px < 8; ++px) {
                int screen_x = sx + tx * 8 + px;
                if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) continue;
                int src_px = hflip ? (7 - px) : px;
                int tex_x = src_tx * 8 + src_px;
                int tex_y = src_ty * 8 + src_py;
                if (obj_texel_opaque(vram, obj_tile_base, obj_1d_mapping,
                                     tile_num, tiles_w, color256,
                                     tex_x, tex_y)) {
                    mask[screen_x] = true;
                }
            }
        }
    }
}

inline uint32_t tap_gba555_to_argb(uint16_t c) {
    uint32_t r = static_cast<uint32_t>(c & 0x1Fu);
    uint32_t g = static_cast<uint32_t>((c >> 5) & 0x1Fu);
    uint32_t b = static_cast<uint32_t>((c >> 10) & 0x1Fu);
    r = (r << 3) | (r >> 2);
    g = (g << 3) | (g >> 2);
    b = (b << 3) | (b >> 2);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

template<bool Ordered, bool HardwareOnly = false, bool UiDual = false>
void render_scanline_impl(uint8_t* rgb,
                              uint32_t y,
                              uint16_t dispcnt,
                              const uint8_t* io,
                              const uint8_t* vram,
                              const uint8_t* oam,
                              const uint8_t* pal,
                              uint32_t kScreenWidth,
                              uint32_t kScreenHeight,
                              const GbaUiLayerJob* ui_job = nullptr,
                              const GbaUiLayerOutput* ui_output = nullptr,
                              const std::array<bool, 240>* ui_needed = nullptr,
                              GbaPpu::LayerTapTarget* taps = nullptr) {
    GBA_RENDER_PHASE_BEGIN(profile, NativePrepare);
    if (y >= kScreenHeight) return;

    uint8_t* row = rgb + y * kScreenWidth * 3;
    if (dispcnt & 0x0080u) {
        std::memset(row, 0xFF, kScreenWidth * 3);
        return;
    }

    struct PixelCandidate {
#if !defined(GBARECOMP_SCANLINE_HLE)
        uint8_t rgb[3] = {0, 0, 0};
#endif
        uint16_t color = 0;
        int key = 0x7FFFFFFF;
        uint8_t layer = 5;
        bool target1 = false;
        bool target2 = false;
        bool valid = false;
        bool semi = false;  // semi-transparent OBJ (gba_blend.h)
    };

    // â”€â”€ Windows (GBATEK "LCD I/O Windows") â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
    // window_control(x) returns the 6-bit per-pixel mask (BG0-3, OBJ, and bit5
    // = color-special-effect enable) chosen by region, priority WIN0 > WIN1 >
    // OBJ-window > outside. WIN0/WIN1 are COORDINATE windows: WINnH gives
    // [X1,X2), WINnV gives [Y1,Y2). The per-scanline WIN0H the game rewrites
    // each line is what carves the circular IRIS used by room transitions â€” it
    // blanks everything outside the circle to the backdrop, hiding the room's
    // VRAM/palette reload (MC-HP-003). With no window enabled, every layer is on.
    const bool win0_en   = (dispcnt & 0x2000u) != 0;
    const bool win1_en   = (dispcnt & 0x4000u) != 0;
    const bool objwin_en = (dispcnt & 0x8000u) != 0;
    const bool any_window = win0_en || win1_en || objwin_en;
    uint16_t winin  = static_cast<uint16_t>(io[0x48] | (io[0x49] << 8));
    uint16_t winout = static_cast<uint16_t>(io[0x4A] | (io[0x4B] << 8));
    // y within WINnV [Y1,Y2)? GBATEK: Y2>height or Y1>Y2 â†’ Y2=height.
    auto win_v_row = [&](uint32_t vreg) -> bool {
        uint32_t v  = static_cast<uint32_t>(io[vreg] | (io[vreg + 1] << 8));
        uint32_t y1 = (v >> 8) & 0xFFu, y2 = v & 0xFFu;
        if (y2 > kScreenHeight || y1 > y2) y2 = kScreenHeight;
        return y >= y1 && y < y2;
    };
    // x within WINnH [X1,X2)? GBATEK: X2>width or X1>X2 â†’ X2=width.
    auto win_h_in = [&](uint32_t hreg, uint32_t x) -> bool {
        uint32_t h  = static_cast<uint32_t>(io[hreg] | (io[hreg + 1] << 8));
        uint32_t x1 = (h >> 8) & 0xFFu, x2 = h & 0xFFu;
        if (x2 > kScreenWidth || x1 > x2) x2 = kScreenWidth;
        return x >= x1 && x < x2;
    };
    const bool win0_row = win0_en && win_v_row(0x44);
    const bool win1_row = win1_en && win_v_row(0x46);
    bool obj_window_storage[GbaPpu::kScreenWidth] = {};
    bool* obj_window_mask = nullptr;
    if (objwin_en) {
        mark_obj_window_scanline(obj_window_storage, y, dispcnt, vram, oam,
                                 kScreenWidth, kScreenHeight);
        obj_window_mask = obj_window_storage;
    }
    auto window_control = [&](uint32_t x) -> uint16_t {
        if (!any_window) return 0x3Fu;
        if (win0_row && win_h_in(0x40, x)) return winin & 0x3Fu;
        if (win1_row && win_h_in(0x42, x)) return (winin >> 8) & 0x3Fu;
        if (obj_window_mask && obj_window_mask[x])
            return static_cast<uint16_t>((winout >> 8) & 0x3Fu);
        return static_cast<uint16_t>(winout & 0x3Fu);
    };
#if defined(GBARECOMP_SCANLINE_HLE)
    // The caller gives an immutable row snapshot. Resolve windows once, not
    // once per candidate/layer. No cross-row state or VRAM cache is retained.
    uint8_t row_control[GbaPpu::kScreenWidth];
    for (uint32_t x = 0; x < kScreenWidth; ++x)
        row_control[x] = static_cast<uint8_t>(window_control(x));
#endif
    std::array<uint8_t, UiDual ? GbaPpu::kScreenWidth : 1> ui_control{}, world_control{};
    unsigned ui_variants = 3;
    if constexpr (UiDual) {
        for (unsigned x = 0; x < kScreenWidth; ++x) if ((*ui_needed)[x]) {
            ui_control[x] = static_cast<uint8_t>(window_control(x));
            // The world variant has OBJ windows disabled, but preserves the
            // coordinate-window priority and outside control of the snapshot.
            world_control[x] = ui_job->world_obj_window ? ui_control[x] :
                !(win0_en || win1_en) ? 0x3f :
                win0_row && win_h_in(0x40, x) ? uint8_t(winin & 0x3f) :
                win1_row && win_h_in(0x42, x) ? uint8_t((winin >> 8) & 0x3f) :
                uint8_t(winout & 0x3f);
        }
    }
    // 0: no opaque candidate; 1: top needs the immediately following layer;
    // 2: final output is known. Jobs are globally ordered before sampling, so
    // completed pixels need no further tile, palette or candidate work.
    uint8_t coverage[GbaPpu::kScreenWidth] = {};
    uint32_t unresolved = kScreenWidth;
    auto layer_enabled = [&](uint32_t x, uint32_t layer_bit) -> bool {
        if constexpr (UiDual) {
            if (!(*ui_needed)[x]) return false;
            // Authored BG0 opacity is needed even when a window or DISPCNT
            // suppresses its color. Other regular-layer texels outside the
            // requested regions are skipped.
            if (layer_bit == 0) return true;
            return ((ui_variants & 1) && (ui_control[x] & (1u << layer_bit))) ||
                   ((ui_variants & 2) && !(ui_job->world_hidden_layers & (1u << layer_bit)) &&
                    (world_control[x] & (1u << layer_bit)));
        }
        if constexpr (Ordered) if (coverage[x] == 2) return false;
        return (
#if defined(GBARECOMP_SCANLINE_HLE)
                row_control[x]
#else
                window_control(x)
#endif
                & (1u << layer_bit)) != 0;
    };
    auto blend_enabled = [&](uint32_t x) -> bool {
        if constexpr (UiDual) return (ui_control[x] & 0x20) != 0;
        return (
#if defined(GBARECOMP_SCANLINE_HLE)
                row_control[x]
#else
                window_control(x)
#endif
                & (1u << 5)) != 0;
    };

    uint16_t bldcnt = static_cast<uint16_t>(io[0x50] | (io[0x51] << 8));
    uint16_t bldalpha = static_cast<uint16_t>(io[0x52] | (io[0x53] << 8));
    uint32_t first_targets = bldcnt & 0x3Fu;
    uint32_t second_targets = (bldcnt >> 8) & 0x3Fu;
    uint32_t effect = (bldcnt >> 6) & 0x3u;

    PixelCandidate top[GbaPpu::kScreenWidth];
    PixelCandidate second[GbaPpu::kScreenWidth];
    PixelCandidate world_top[UiDual ? GbaPpu::kScreenWidth : 1];
    PixelCandidate world_second[UiDual ? GbaPpu::kScreenWidth : 1];
    // This is deliberately a per-layer candidate, not a copy of `top`: a
    // room BG with higher priority may cover the HUD's BG0 cells. Capturing
    // only the explicitly declared source map cells keeps that room terrain
    // out of the foreign frame.
    PixelCandidate foreign_hud_bg[GbaPpu::kScreenWidth] = {};
    const GbaForeignObjFocusTransform* foreign_focus = (Ordered || HardwareOnly) ? nullptr :
        foreign_presentation_internal::obj_focus();
    const uint16_t backdrop_color = load_u16_le(&pal[0]);
#if !defined(GBARECOMP_SCANLINE_HLE)
    uint8_t backdrop_rgb[3];
    to_rgb888(backdrop_color, backdrop_rgb);
#endif
    for (uint32_t x = 0; x < kScreenWidth; ++x) {
#if !defined(GBARECOMP_SCANLINE_HLE)
        top[x].rgb[0] = backdrop_rgb[0];
        top[x].rgb[1] = backdrop_rgb[1];
        top[x].rgb[2] = backdrop_rgb[2];
#endif
        top[x].color = backdrop_color;
        top[x].key = 0x70000000;
        top[x].layer = 5;
        top[x].target1 = blend_enabled(x) && ((first_targets & (1u << 5)) != 0);
        top[x].target2 = (second_targets & (1u << 5)) != 0;
        top[x].valid = true;
        if constexpr (UiDual) {
            world_top[x] = top[x];
            world_top[x].target1 = (world_control[x] & 0x20) && (first_targets & 0x20);
            if ((*ui_needed)[x]) ui_output->bg0_opaque[y * kScreenWidth + x] = 0;
        }
    }
    auto submit = [&](uint32_t x,
                      uint16_t color,
                      int key,
                      uint8_t layer,
                      bool target1,
                      bool target2,
                      bool semi = false) {
        PixelCandidate cand;
        cand.color = color;
#if !defined(GBARECOMP_SCANLINE_HLE)
        to_rgb888(color, cand.rgb);
#endif
        cand.key = key;
        cand.layer = layer;
        cand.target1 = target1;
        cand.target2 = target2;
        cand.valid = true;
        cand.semi = semi;
        if (taps && layer < 5 && y < taps->height && x < taps->width && taps->work_layers[layer]) {
            taps->work_layers[layer][static_cast<size_t>(y) * taps->width + x] =
                tap_gba555_to_argb(color);
        }
        if constexpr (UiDual) {
            if ((ui_variants & 1) && (ui_control[x] & (1u << layer)) &&
                (layer >= 4 || (dispcnt & (0x100u << layer))))
                blend::insert(top[x], second[x], cand);
            if ((ui_variants & 2) && !(ui_job->world_hidden_layers & (1u << layer)) &&
                (world_control[x] & (1u << layer)) &&
                (layer >= 4 || (dispcnt & (0x100u << layer)))) {
                cand.target1 = (world_control[x] & 0x20) && (first_targets & (1u << layer)) != 0;
                blend::insert(world_top[x], world_second[x], cand);
            }
            return;
        }
        if constexpr (Ordered) {
            if (coverage[x] == 2) return;
            if (coverage[x] == 0) {
                top[x] = cand;
                if (blend::needs_second(effect, target1, semi)) {
                    coverage[x] = 1;
                } else {
                    coverage[x] = 2;
                    --unresolved;
                }
            } else {
                // The OBJ layer offers only its frontmost pixel; an OBJ behind
                // it is hidden. Otherwise the immediate next candidate is
                // authoritative even when it cannot blend. Never search for a
                // more distant second target.
                if (layer == blend::kObjLayer && top[x].layer == blend::kObjLayer) return;
                second[x] = cand;
                coverage[x] = 2;
                --unresolved;
            }
            return;
        }
        blend::insert(top[x], second[x], cand);
    };

    uint32_t bg_mode = dispcnt & 0x07u;
    auto render_regular_bg = [&](uint32_t layer,
                                 uint32_t cnt_off,
                                 uint32_t scroll_off) {
        if ((dispcnt & (0x0100u << layer)) == 0 && !(UiDual && layer == 0)) return;

        uint16_t bgcnt = static_cast<uint16_t>(
            io[cnt_off] | (io[cnt_off + 1] << 8));
        uint32_t char_base = ((bgcnt >> 2) & 0x3u) * 0x4000u;
        uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        bool color256 = (bgcnt & 0x0080u) != 0;
        uint32_t size_code = (bgcnt >> 14) & 0x3u;
        uint32_t bg_priority = bgcnt & 0x3u;
        uint32_t hofs = static_cast<uint16_t>(
            io[scroll_off] | (io[scroll_off + 1] << 8)) & 0x01FFu;
        uint32_t vofs = static_cast<uint16_t>(
            io[scroll_off + 2] | (io[scroll_off + 3] << 8)) & 0x01FFu;

        uint32_t width_tiles = (size_code & 1u) ? 64u : 32u;
        uint32_t height_tiles = (size_code & 2u) ? 64u : 32u;
        uint32_t width_px = width_tiles * 8u;
        uint32_t height_px = height_tiles * 8u;
        uint32_t block_cols = width_tiles / 32u;

#if defined(GBARECOMP_SCANLINE_HLE)
        const uint32_t tex_y = (y + vofs) & (height_px - 1u);
        const uint32_t tile_y = tex_y >> 3;
        const uint32_t map_row = screen_base + (tile_y >> 5) * block_cols * 0x800u +
                                 (tile_y & 31u) * 64u;
        const int key = static_cast<int>(bg_priority * 256u + 128u + layer);
        const bool target1 = (first_targets & (1u << layer)) != 0;
        const bool target2 = (second_targets & (1u << layer)) != 0;
        for (uint32_t x = 0; x < kScreenWidth;) {
            const uint32_t tex_x = (x + hofs) & (width_px - 1u);
            const uint32_t tile_x = tex_x >> 3;
            const uint32_t begin = tex_x & 7u;
            const uint32_t count = std::min(8u - begin, kScreenWidth - x);
            const uint32_t map_off = map_row + (tile_x >> 5) * 0x800u +
                                     (tile_x & 31u) * 2u;
            if (map_off + 1u >= 96u * 1024u) { x += count; continue; }
            const uint16_t entry = load_u16_le(&vram[map_off]);
            const uint32_t py = (entry & 0x0800u) ? 7u - (tex_y & 7u) : tex_y & 7u;
            const uint32_t tile_row = char_base + (entry & 0x03FFu) *
                (color256 ? 64u : 32u) + py * (color256 ? 8u : 4u);
            const uint32_t palette_bank = (entry >> 12) & 15u;
            for (uint32_t j = 0; j < count; ++j) {
                const uint32_t screen_x = x + j;
                if (!layer_enabled(screen_x, layer)) continue;
                const uint32_t px = (entry & 0x0400u) ? 7u - (begin + j) : begin + j;
                const uint32_t addr = tile_row + (color256 ? px : px >> 1);
                if (addr >= 96u * 1024u) continue;
                const uint8_t packed = vram[addr];
                uint32_t index = color256 ? packed : ((px & 1u) ? packed >> 4 : packed & 15u);
                if constexpr (UiDual) if (layer == 0)
                    ui_output->bg0_opaque[y * kScreenWidth + screen_x] = addr < 0x10000u && index != 0;
                if (!index) continue;
                if (!color256) index |= palette_bank << 4;
                const uint16_t color = load_u16_le(&pal[index * 2]);
                const bool t1 = blend_enabled(screen_x) && target1;
                if (!Ordered && !HardwareOnly && foreign_hud_bg_map_contains(foreign_focus, layer, tile_x,
                                                tile_y, screen_x, y)) {
                    PixelCandidate& hud = foreign_hud_bg[screen_x];
                    hud.color = color; hud.key = key;
                    hud.layer = static_cast<uint8_t>(layer);
                    hud.target1 = t1; hud.target2 = target2; hud.valid = true;
                }
                submit(screen_x, color, key, static_cast<uint8_t>(layer), t1, target2);
            }
            x += count;
        }
#else
        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            if (!layer_enabled(x, layer)) continue;
            uint32_t tex_x = (x + hofs) & (width_px - 1u);
            uint32_t tex_y = (y + vofs) & (height_px - 1u);
            uint32_t tile_x = tex_x >> 3;
            uint32_t tile_y = tex_y >> 3;
            uint32_t block = (tile_x >> 5) + (tile_y >> 5) * block_cols;
            uint32_t map_off = screen_base + block * 0x800u +
                ((tile_y & 31u) * 32u + (tile_x & 31u)) * 2u;
            if (map_off + 1 >= 96u * 1024u) continue;

            uint16_t entry = load_u16_le(&vram[map_off]);
            uint32_t tile_num = entry & 0x03FFu;
            bool hflip = (entry & 0x0400u) != 0;
            bool vflip = (entry & 0x0800u) != 0;
            uint32_t palette_bank = (entry >> 12) & 0x0Fu;
            uint32_t px = tex_x & 7u;
            uint32_t py = tex_y & 7u;
            if (hflip) px = 7u - px;
            if (vflip) py = 7u - py;

            uint8_t pal_idx = 0;
            if (color256) {
                uint32_t tile_addr = char_base + tile_num * 64u + py * 8u + px;
                if (tile_addr >= 96u * 1024u) continue;
                pal_idx = vram[tile_addr];
            } else {
                uint32_t tile_addr = char_base + tile_num * 32u +
                    py * 4u + (px >> 1);
                if (tile_addr >= 96u * 1024u) continue;
                uint8_t packed = vram[tile_addr];
                pal_idx = (px & 1u) ? (packed >> 4) : (packed & 0x0Fu);
                pal_idx = static_cast<uint8_t>(
                    pal_idx | static_cast<uint8_t>(palette_bank << 4));
            }
            if constexpr (UiDual) if (layer == 0) {
                const unsigned py_mask = (entry & 0x0800u) ? 7u - (tex_y & 7u) : tex_y & 7u;
                const unsigned offset = char_base + (entry & 1023u) * 32u + py_mask * 4u + px / 2u;
                ui_output->bg0_opaque[y * kScreenWidth + x] = offset < 0x10000u && (pal_idx & 15u) != 0;
            }
            if ((pal_idx & (color256 ? 0xFFu : 0x0Fu)) == 0) continue;

            const uint16_t color = load_u16_le(&pal[pal_idx * 2]);
            if (!Ordered && !HardwareOnly && foreign_hud_bg_map_contains(foreign_focus, layer, tile_x,
                                            tile_y, x, y)) {
                PixelCandidate& hud = foreign_hud_bg[x];
                hud.color = color;
#if !defined(GBARECOMP_SCANLINE_HLE)
                to_rgb888(color, hud.rgb);
#endif
                hud.key = static_cast<int>(bg_priority * 256u + 128u + layer);
                hud.layer = static_cast<uint8_t>(layer);
                hud.target1 = blend_enabled(x) &&
                    ((first_targets & (1u << layer)) != 0);
                hud.target2 = (second_targets & (1u << layer)) != 0;
                hud.valid = true;
            }
            submit(x, color,
                   static_cast<int>(bg_priority * 256u + 128u + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
#endif
    };

    auto render_affine_bg = [&](uint32_t layer,
                                uint32_t cnt_off,
                                uint32_t param_off) {
        if ((dispcnt & (0x0100u << layer)) == 0) return;

        uint16_t bgcnt = static_cast<uint16_t>(io[cnt_off] |
                                               (io[cnt_off + 1] << 8));
        uint32_t char_base   = ((bgcnt >> 2) & 0x3u) * 0x4000u;
        uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        bool wrap            = (bgcnt & 0x2000u) != 0;
        uint32_t size_code   = (bgcnt >> 14) & 0x3u;
        int bg_pixels = 128 << size_code;
        int bg_tiles  = bg_pixels / 8;
        int bg_priority = static_cast<int>(bgcnt & 0x3u);

        int32_t pa = read_s16(io, param_off + 0x00);
        int32_t pb = read_s16(io, param_off + 0x02);
        int32_t pc = read_s16(io, param_off + 0x04);
        int32_t pd = read_s16(io, param_off + 0x06);
        int32_t refx = read_s28_ref(io, param_off + 0x08);
        int32_t refy = read_s28_ref(io, param_off + 0x0C);
        int32_t xt = refx + static_cast<int32_t>(y) * pb;
        int32_t yt = refy + static_cast<int32_t>(y) * pd;
        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            int32_t tex_x = xt >> 8;
            int32_t tex_y = yt >> 8;
            xt += pa;
            yt += pc;
            if (!layer_enabled(x, layer)) continue;
            if (wrap) {
                tex_x &= (bg_pixels - 1);
                tex_y &= (bg_pixels - 1);
            } else if (tex_x < 0 || tex_x >= bg_pixels ||
                       tex_y < 0 || tex_y >= bg_pixels) {
                continue;
            }
            uint32_t map_off = screen_base + (tex_y >> 3) * bg_tiles + (tex_x >> 3);
            if (map_off >= 96u * 1024u) continue;
            uint8_t tile_index = vram[map_off];
            uint32_t tile_addr = char_base + tile_index * 64u +
                                 (tex_y & 7) * 8 + (tex_x & 7);
            if (tile_addr >= 96u * 1024u) continue;
            uint8_t pal_idx = vram[tile_addr];
            if (pal_idx == 0) continue;
            const uint16_t color = load_u16_le(&pal[pal_idx * 2]);
            submit(x, color,
                   static_cast<int>(bg_priority * 256 + 128 + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };

    // â”€â”€ Bitmap BG modes 3/4/5 (GBATEK "LCD VRAM Bitmap BG Modes") â”€â”€â”€â”€â”€â”€â”€
    // All three present a single framebuffer through BG2's affine transform,
    // so the sampling loop mirrors render_affine_bg above:
    //   Mode 3  240x160, 16bpp BGR555 direct colour, one frame at 0x00000.
    //   Mode 4  240x160, 8bpp palette indices; frame 0 at 0x00000 and
    //           frame 1 at 0x0A000, selected by DISPCNT bit 4.
    //   Mode 5  160x128, 16bpp direct colour, same two frame bases.
    //
    // Transparency: mode 4 is palette-indexed, so index 0 is transparent
    // exactly like the tiled layers. Modes 3/5 are direct colour and have no
    // transparent index, so every in-bounds texel is opaque. Texels outside
    // the bitmap stay transparent and show the backdrop â€” that is what
    // letterboxes mode 5's 160x128 image inside the 240x160 screen.
    //
    // BG2CNT bit13 (display-area overflow / wraparound) is defined for the
    // TILED affine BGs; a bitmap is not a power-of-two tile map, so an
    // out-of-range texel here is transparent rather than wrapped.
    auto render_bitmap_bg = [&]() {
        if ((dispcnt & 0x0400u) == 0) return;   // DISPCNT bit10 = BG2 enable
        constexpr uint32_t layer = 2;
        uint16_t bgcnt = static_cast<uint16_t>(io[0x0C] | (io[0x0D] << 8));
        int bg_priority = static_cast<int>(bgcnt & 0x3u);

        const bool     direct = (bg_mode != 4);
        const int      bmp_w  = (bg_mode == 5) ? 160 : 240;
        const int      bmp_h  = (bg_mode == 5) ? 128 : 160;
        const uint32_t bpp    = direct ? 2u : 1u;
        const uint32_t frame_base =
            (bg_mode != 3 && (dispcnt & 0x0010u) != 0) ? 0xA000u : 0x0000u;

        int32_t pa   = read_s16(io, 0x20);
        int32_t pb   = read_s16(io, 0x22);
        int32_t pc   = read_s16(io, 0x24);
        int32_t pd   = read_s16(io, 0x26);
        int32_t refx = read_s28_ref(io, 0x28);
        int32_t refy = read_s28_ref(io, 0x2C);
        int32_t xt = refx + static_cast<int32_t>(y) * pb;
        int32_t yt = refy + static_cast<int32_t>(y) * pd;
        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            int32_t tex_x = xt >> 8;
            int32_t tex_y = yt >> 8;
            xt += pa;
            yt += pc;
            if (!layer_enabled(x, layer)) continue;
            if (tex_x < 0 || tex_x >= bmp_w || tex_y < 0 || tex_y >= bmp_h)
                continue;
            const uint32_t off = frame_base +
                (static_cast<uint32_t>(tex_y) * static_cast<uint32_t>(bmp_w) +
                 static_cast<uint32_t>(tex_x)) * bpp;
            if (off + bpp > 96u * 1024u) continue;
            uint16_t color;
            if (direct) {
                color = load_u16_le(&vram[off]);
            } else {
                uint8_t pal_idx = vram[off];
                if (pal_idx == 0) continue;
                color = load_u16_le(&pal[pal_idx * 2]);
            }
            submit(x, color,
                   static_cast<int>(bg_priority * 256 + 128 + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };

    GBA_RENDER_PHASE_MARK(profile, NativeBackground);
    if constexpr (!Ordered) {
        if (bg_mode == 0) {
            render_regular_bg(3, 0x0E, 0x1C);
            render_regular_bg(2, 0x0C, 0x18);
            render_regular_bg(1, 0x0A, 0x14);
            render_regular_bg(0, 0x08, 0x10);
        } else if (bg_mode == 1) {
            render_affine_bg(2, 0x0C, 0x20);
            render_regular_bg(1, 0x0A, 0x14);
            render_regular_bg(0, 0x08, 0x10);
        } else if (bg_mode == 2) {
            render_affine_bg(3, 0x0E, 0x30);
            render_affine_bg(2, 0x0C, 0x20);
        } else if (bg_mode <= 5) {
            // Modes 6/7 are prohibited (GBATEK); leave them backdrop-only.
            render_bitmap_bg();
        }

    }
    GBA_RENDER_PHASE_MARK(profile, NativeForeign);
    // A bounded host-owned overlay is intentionally a native-world-only
    // presentation layer. It is composed after every guest BG candidate has
    // resolved but before the normal guest OBJ pass, so Link/HUD objects remain
    // in front without any guest OAM/VRAM writes. It retains the synthetic
    // BG2 identity for native WIN0/WIN1/OBJ-window and color-effect routing,
    // so room-authored masks and fades still apply. A full foreign background
    // is authoritative and therefore suppresses this overlay automatically.
    if constexpr (!Ordered && !HardwareOnly) {
        if (foreign_presentation_internal::background() == nullptr) {
            if (const auto* overlay = foreign_presentation_internal::screen_overlay();
                valid_foreign_screen_overlay(overlay)) {
                const int left = overlay->x;
                const int top_y = overlay->y;
                for (unsigned oy = 0; oy < overlay->height; ++oy) {
                    const int screen_y = top_y + static_cast<int>(oy);
                    if (screen_y != static_cast<int>(y)) continue;
                    for (unsigned ox = 0; ox < overlay->width; ++ox) {
                        const int screen_x = left + static_cast<int>(ox);
                        if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth))
                            continue;
                        const unsigned x = static_cast<unsigned>(screen_x);
                        // This is a native presentation layer, not a window
                        // bypass. Honor the current BG2 mask at the output pixel.
                        if (!layer_enabled(x, 2)) continue;
                        const std::size_t source =
                            static_cast<std::size_t>(oy) * overlay->stride + ox;
                        const std::uint8_t alpha = overlay->alpha_q4[source];
                        // A mutable/corrupt descriptor must fail closed at the
                        // texel boundary as well as at publish time.
                        if (alpha == 0 || alpha > 16) continue;
                        const PixelCandidate old_top = top[x];
                        PixelCandidate cand;
                        cand.color = blend_alpha_gba555(overlay->pixels[source],
                                                         old_top.color, alpha,
                                                         16u - alpha);
    #if !defined(GBARECOMP_SCANLINE_HLE)
                        to_rgb888(cand.color, cand.rgb);
    #endif
                        // Same synthetic BG2 identity as a full foreign frame;
                        // regular guest OBJ keys are always in front of 0x10000.
                        cand.key = 0x10000;
                        cand.layer = 2;
                        cand.target1 = blend_enabled(x) &&
                            ((first_targets & (1u << 2)) != 0);
                        cand.target2 = (second_targets & (1u << 2)) != 0;
                        cand.valid = true;
                        top[x] = cand;
                        second[x] = old_top;
                    }
                }
            }
        }

        // The foreign background is consumed as immutable data, never through a
        // mod callback.  It replaces all native guest BG/backdrop candidates at
        // the last safe point before OBJ composition.  A deliberately back-most
        // key keeps every guest OBJ visible while preserving authentic OBJ order,
        // OBJ-window masking, and the normal BLDCNT effects pipeline.  Treat it
        // as BG2 for color-effect target bits so authored fades still apply.
        // Unlike a guest BG2, a committed foreign frame is intentionally opaque
        // to native BG/window state: keeping a room-authored window mask here
        // leaked screen-fixed house/door tiles over later foreign rooms. Guest
        // OBJ composition (including the focused Link OBJ) still happens below.
        if (const uint16_t* foreign = foreign_presentation_internal::background()) {
            for (uint32_t x = 0; x < kScreenWidth; ++x) {
                if (foreign_hud_bg[x].valid) {
                    top[x] = foreign_hud_bg[x];
                    second[x] = PixelCandidate{};
                    continue;
                }
                PixelCandidate cand;
                cand.color = foreign[y * GbaPpu::kScreenWidth + x];
    #if !defined(GBARECOMP_SCANLINE_HLE)
                to_rgb888(cand.color, cand.rgb);
    #endif
                cand.key = 0x10000;
                cand.layer = 2;
                cand.target1 = blend_enabled(x) &&
                    ((first_targets & (1u << 2)) != 0);
                cand.target2 = (second_targets & (1u << 2)) != 0;
                cand.valid = true;
                top[x] = cand;
                second[x] = PixelCandidate{};
            }
        }

    }
    GBA_RENDER_PHASE_MARK(profile, NativeObjects);
    constexpr uint32_t obj_tile_base = 0x10000u;
    const bool obj_1d_mapping = (dispcnt & 0x0040u) != 0;
    const uint8_t* obj_pal = pal + 0x200;
    // The OBJ layer is one pixel per dot, built in ascending OAM order before it
    // meets the BGs (blend::cover_object).
    struct ObjectDot {
        uint16_t color = 0;
        bool valid = false, semi = false;
        int key = 0;
    };
    ObjectDot object_dots[GbaPpu::kScreenWidth];
    ObjectDot world_object_dots[UiDual ? GbaPpu::kScreenWidth : 1];
    auto render_obj = [&](int idx, unsigned variants = 3, bool double_bounds = false) {
        if constexpr (UiDual) ui_variants = variants;
        const uint8_t* entry = oam + idx * 8;
        uint16_t attr0 = load_u16_le(&entry[0]);
        if constexpr (UiDual) if (double_bounds) attr0 |= 0x200u;
        uint16_t attr1 = load_u16_le(&entry[2]);
        uint16_t attr2 = load_u16_le(&entry[4]);
        bool rot_scale = (attr0 & 0x0100u) != 0;
        bool disable_or_double = (attr0 & 0x0200u) != 0;
        if (!rot_scale && disable_or_double) return;
        uint32_t obj_mode = (attr0 >> 10) & 0x3u;
        if (obj_mode == 3) return;
        uint32_t shape = (attr0 >> 14) & 0x3u;
        if (shape >= 3) return;
        uint32_t size  = (attr1 >> 14) & 0x3u;
        int sw = kSpriteWH[shape][size][0];
        int sh = kSpriteWH[shape][size][1];
        int sy = static_cast<int>(attr0 & 0xFFu);
        int sx = static_cast<int>(attr1 & 0x1FFu);
        if (sy >= 160) sy -= 256;
        if (sx & 0x100) sx -= 0x200;
        bool color256 = (attr0 & 0x2000u) != 0;
        uint32_t tile_num = attr2 & 0x3FFu;
        if (bg_mode >= 3 && tile_num < 512u) return;
        uint32_t palette_bank = (attr2 >> 12) & 0xFu;
        int tiles_w = sw / 8;
        int tiles_h = sh / 8;
        int priority = static_cast<int>((attr2 >> 10) & 0x3u);
        // Composite key (lower = front). Per-priority stride 256 with OBJ in
        // [p*256, p*256+127] (tie-break by OAM idx) and BG in [p*256+128,
        // p*256+131] (tie-break by layer) yields the exact GBA order
        // OBJ0<BG0<OBJ1<BG1<OBJ2<BG2<OBJ3<BG3: an OBJ is in front of a same-
        // priority BG, but a BG of priority p sits in front of any OBJ of
        // priority p+1 (this is what lets the player walk BEHIND roof/tree
        // tops). The stride MUST exceed 128 so OBJ idx (0..127) can't bleed
        // into the next priority's BG band.
        int key = priority * 256 + idx;
        auto emit_obj = [&](int tex_x, int tex_y, int screen_x) {
            if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) return;
            const uint32_t ux = static_cast<uint32_t>(screen_x);
            if constexpr (!UiDual) {
                const ObjectDot& dot = object_dots[ux];
                if (!blend::object_can_change(dot.valid, dot.key, priority)) return;
            }
            if (!layer_enabled(ux, 4)) return;
            auto cover = [&](bool opaque, uint16_t color) {
                const ObjectDot dot{color, true, obj_mode == 1, key};
                if (ui_variants & 1) blend::cover_object(object_dots[ux], priority, opaque, dot);
                if constexpr (UiDual)
                    if (ui_variants & 2) blend::cover_object(world_object_dots[ux], priority, opaque, dot);
            };
            int tile_x_in_sprite = tex_x >> 3;
            int tile_y_in_sprite = tex_y >> 3;
            int px_in_tile = tex_x & 7;
            int py_in_tile = tex_y & 7;
            uint32_t this_tile;
            if (obj_1d_mapping) {
                this_tile = tile_num + (tile_y_in_sprite * tiles_w + tile_x_in_sprite) *
                                        (color256 ? 2u : 1u);
            } else {
                this_tile = tile_num + (tile_y_in_sprite * 32u) +
                            tile_x_in_sprite * (color256 ? 2u : 1u);
            }
            uint32_t tile_off = obj_tile_base + this_tile * 32u;
            uint8_t pal_index;
            if (color256) {
                uint32_t off = tile_off + py_in_tile * 8 + px_in_tile;
                if (off + 1 > 96u * 1024u) return;
                pal_index = vram[off];
                if (pal_index == 0) { cover(false, 0); return; }
            } else {
                uint32_t off = tile_off + py_in_tile * 4 + (px_in_tile / 2);
                if (off + 1 > 96u * 1024u) return;
                uint8_t b = vram[off];
                pal_index = (px_in_tile & 1) ? (b >> 4) : (b & 0x0F);
                if (pal_index == 0) { cover(false, 0); return; }
                pal_index = static_cast<uint8_t>(pal_index | (palette_bank << 4));
            }
            // An opaque OBJ-window dot only sets the window stencil.
            if (obj_mode != 2) cover(true, load_u16_le(&obj_pal[pal_index * 2]));
        };
        if (rot_scale) {
            int bw = disable_or_double ? sw * 2 : sw;
            int bh = disable_or_double ? sh * 2 : sh;
            if (!Ordered && !HardwareOnly && apply_foreign_obj_focus(&sx, &sy, bw, bh, tile_num,
                                        false, static_cast<uint32_t>(idx)).action ==
                ForeignObjFocusAction::kSuppress) return;
            int j = static_cast<int>(y) - sy;
            if (j < 0 || j >= bh) return;
            int affine_group = (attr1 >> 9) & 0x1Fu;
            const uint8_t* ag = oam + affine_group * 0x20u;
            int32_t pa = read_s16(ag, 0x06);
            int32_t pb = read_s16(ag, 0x0E);
            int32_t pc = read_s16(ag, 0x16);
            int32_t pd = read_s16(ag, 0x1E);
            int half_bw = bw >> 1;
            int half_bh = bh >> 1;
            int half_sw = sw >> 1;
            int half_sh = sh >> 1;
            int dy = j - half_bh;
            for (int i = 0; i < bw; ++i) {
                int dx = i - half_bw;
                int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                if (tex_x < 0 || tex_x >= sw) continue;
                if (tex_y < 0 || tex_y >= sh) continue;
                emit_obj(tex_x, tex_y, sx + i);
            }
            return;
        }
        const ForeignObjFocusResult focus_result = [&] {
            if constexpr (Ordered || HardwareOnly) return ForeignObjFocusResult{};
            else return apply_foreign_obj_focus(&sx, &sy, sw, sh, tile_num, true,
                                               static_cast<uint32_t>(idx));
        }();
        if (focus_result.action == ForeignObjFocusAction::kSuppress) return;
        const int draw_w = scaled_extent(sw, focus_result.scale_q8_8);
        const int draw_h = scaled_extent(sh, focus_result.scale_q8_8);
        int line = static_cast<int>(y) - sy;
        if (line < 0 || line >= draw_h) return;
        bool hflip = (attr1 & 0x1000u) != 0;
        bool vflip = (attr1 & 0x2000u) != 0;
        const int source_y = nearest_source_pixel(line, sh, draw_h);
        int ty = source_y >> 3;
        int py = source_y & 7;
        int src_ty = vflip ? (tiles_h - 1 - ty) : ty;
        int src_py = vflip ? (7 - py) : py;
        for (int dx = 0; dx < draw_w; ++dx) {
            const int source_x = nearest_source_pixel(dx, sw, draw_w);
            const int tx = source_x >> 3;
            int src_tx = hflip ? (tiles_w - 1 - tx) : tx;
            const int px = source_x & 7;
            int src_px = hflip ? (7 - px) : px;
            emit_obj(src_tx * 8 + src_px, src_ty * 8 + src_py, sx + dx);
        }
    };
    // OBJ is an ordinary BLDCNT 1st target inside an effect window. A
    // semi-transparent OBJ also forces alpha independently of the window
    // color-effect flag. OBJ visibility was checked while sampling.
    auto submit_objects = [&](const ObjectDot* dots, int from_key, int below_key) {
        for (uint32_t x = 0; x < kScreenWidth; ++x)
            if (dots[x].valid && dots[x].key >= from_key && dots[x].key < below_key)
                submit(x, dots[x].color, dots[x].key, 4,
                       blend_enabled(x) && (first_targets & (1u << 4)) != 0,
                       (second_targets & (1u << 4)) != 0, dots[x].semi);
    };
    if constexpr (!Ordered) {
        if (dispcnt & 0x1000u) {
            for (int idx = 0; idx < 128; ++idx) {
                if constexpr (UiDual) {
                    const auto attr0 = load_u16_le(oam + idx * 8);
                    const bool changed = ui_job->world_disable[idx] && !(attr0 & 0x200);
                    render_obj(idx, changed ? 1 : 3);
                    // Preserve bit-9 semantics even for unusual affine cursor
                    // pieces; only that changed object needs another sample.
                    if (changed && (attr0 & 0x100)) render_obj(idx, 2, true);
                } else render_obj(idx);
            }
            if constexpr (UiDual) ui_variants = 1;
            submit_objects(object_dots, 0, 1024);
            if constexpr (UiDual) {
                ui_variants = 2;
                submit_objects(world_object_dots, 0, 1024);
            }
        }
    } else {
        GBA_RENDER_PHASE_MARK(profile, NativeJobs);
        struct DrawJob { int key; unsigned layer; };
        DrawJob jobs[4];
        unsigned count = 0;
        for (unsigned layer = 0; layer < 4; ++layer) {
            const bool active = bg_mode == 0 ||
                (bg_mode == 1 && layer <= 2) ||
                (bg_mode == 2 && layer >= 2) ||
                (bg_mode >= 3 && bg_mode <= 5 && layer == 2);
            if (active && (dispcnt & (0x100u << layer))) {
                const auto bgcnt = load_u16_le(io + 8 + layer * 2);
                jobs[count++] = {int((bgcnt & 3u) * 256u + 128u + layer), layer};
            }
        }
        bool objects = false;
        if (dispcnt & 0x1000u) for (unsigned index = 0; index < 128; ++index) {
            const uint8_t* entry = oam + index * 8;
            const auto a0 = load_u16_le(entry);
            const auto a1 = load_u16_le(entry + 2);
            const auto a2 = load_u16_le(entry + 4);
            const bool affine = (a0 & 0x100) != 0;
            if ((!affine && (a0 & 0x200)) || ((a0 >> 10) & 3) == 3) continue;
            const unsigned shape = a0 >> 14, size = a1 >> 14;
            if (shape >= 3 || (bg_mode >= 3 && (a2 & 0x3ff) < 512)) continue;
            int sy = a0 & 255;
            if (sy >= 160) sy -= 256;
            const int height = kSpriteWH[shape][size][1] *
                ((affine && (a0 & 0x200)) ? 2 : 1);
            if (int(y) < sy || int(y) >= sy + height) continue;
            render_obj(int(index));
            objects = true;
        }
        std::sort(jobs, jobs + count, [](const DrawJob& a, const DrawJob& b) {
            return a.key < b.key;
        });
        int object_key = 0;
        for (unsigned index = 0; index < count && unresolved; ++index) {
            const auto& job = jobs[index];
            if (objects) submit_objects(object_dots, object_key, job.key);
            object_key = job.key;
            if (bg_mode == 0 || (bg_mode == 1 && job.layer < 2))
                render_regular_bg(job.layer, 8 + job.layer * 2, 0x10 + job.layer * 4);
            else if (bg_mode <= 2)
                render_affine_bg(job.layer, 8 + job.layer * 2, 0x20 + (job.layer - 2) * 0x10);
            else render_bitmap_bg();
        }
        if (objects && unresolved) submit_objects(object_dots, object_key, 1024);
        // The backdrop is the last opaque layer. Only pixels with an alpha
        // top need it as their second candidate; empty pixels already contain
        // the initialized backdrop. No guest memory or callbacks are touched.
        for (unsigned x = 0; x < kScreenWidth; ++x) if (coverage[x] == 1) {
            second[x].color = backdrop_color;
            second[x].key = 0x70000000;
            second[x].layer = 5;
            second[x].target2 = (second_targets & (1u << 5)) != 0;
            second[x].valid = true;
        }
    }

    GBA_RENDER_PHASE_MARK(profile, NativeOutput);
    // BLDY brightness coefficient (clamped to 16/16 = full).
    uint32_t bldy = static_cast<uint32_t>(io[0x54] | (io[0x55] << 8)) & 0x1Fu;
    if (bldy > 16u) bldy = 16u;
    auto write_pixel = [&](uint8_t* dst, const PixelCandidate& first, const PixelCandidate& next) {
        // Alpha blend top (1st target) with the layer below (2nd target). Per
        // GBATEK this occurs when effect==1 OR top is a semi-transparent OBJ
        // (mode 1 forces alpha regardless of BLDCNT). NOT gated on EVA!=0:
        // EVA=0/EVB=16 is a valid blend (1st target fully fades into the 2nd) â€”
        // the Oak-intro character fade endpoint that previously snapped back to
        // opaque, leaving body/feet (BG2 + semi-transparent OBJ) out of sync.
        const blend::Op op = blend::select(effect, first.target1, first.semi,
                                           next.valid && next.target2);
        if (op == blend::Op::Alpha) {
            const uint16_t blended = blend_alpha_gba555(
                first.color, next.color,
                bldalpha & 0x1Fu, (bldalpha >> 8) & 0x1Fu);
            to_rgb888(blended, dst);
        } else if (op != blend::Op::None && bldy != 0u) {
            // Brightness, like alpha, operates on native GBA channels before
            // RGB888 expansion and observes palette bit 15 as green precision.
            const uint16_t adjusted = op == blend::Op::Brighten
                ? brighten_gba555(first.color, bldy)
                : darken_gba555(first.color, bldy);
            to_rgb888(adjusted, dst);
        } else {
#if defined(GBARECOMP_SCANLINE_HLE)
            to_rgb888(first.color, dst);
#else
            dst[0] = first.rgb[0];
            dst[1] = first.rgb[1];
            dst[2] = first.rgb[2];
#endif
        }
    };
    for (uint32_t x = 0; x < kScreenWidth; ++x) {
        if constexpr (UiDual) {
            if (!(*ui_needed)[x]) continue;
            write_pixel(ui_output->world_rgb.data() + (y * kScreenWidth + x) * 3,
                        world_top[x], world_second[x]);
        }
        write_pixel(row + x * 3, top[x], second[x]);
    }
    return;
}

void render_scanline_internal(uint8_t* rgb, uint32_t y, uint16_t dispcnt,
                              const uint8_t* io, const uint8_t* vram,
                              const uint8_t* oam, const uint8_t* pal,
                              uint32_t width, uint32_t height,
                              GbaPpu::LayerTapTarget* taps = nullptr) {
#if !defined(GBARECOMP_SCANLINE_UNORDERED_REFERENCE)  // the ordered-corpus oracle's reference build only
    if (!taps &&
        !foreign_presentation_internal::background() &&
        !foreign_presentation_internal::obj_focus() &&
        !foreign_presentation_internal::screen_overlay()) {
#if defined(GBARECOMP_ORDERED_DRAW_TEST_COVERAGE)
        ++ordered_draw_test_rows;
#endif
        render_scanline_impl<true>(rgb,y,dispcnt,io,vram,oam,pal,width,height);
        return;
    }
#endif
    render_scanline_impl<false>(rgb,y,dispcnt,io,vram,oam,pal,width,height,nullptr,nullptr,nullptr,taps);
}

// â”€â”€ Wide (view-expanded) scanline compositor â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// Renders output scanline `y` into an `out_w`-pixel row, where output column x
// maps to hardware column hx = x - ox (ox = left margin). This path is ONLY
// entered when view-area expansion is active; the faithful build always takes
// render_scanline_internal above, so OFF-mode stays byte-identical by construc-
// tion. For central hx in [0,240) the per-pixel logic is the same as vanilla;
// margin columns extend the BG scroll / affine extrapolation / OBJ sampling into
// the surrounding map. WIN0/WIN1 register tests are NOT widened â€” a margin hx
// falls outside [X1,X2) so it naturally resolves to WINOUT (the conservative
// policy for columns the game never authored). OAM X keeps its 9-bit signed
// decode and is tested against the expanded viewport, so wrapped-negative sprites
// (left) and x>=240 sprites (right) both appear in the margins. Signed `y`
// addresses authored vertical rows, where raw OAM/affine/bitmap extrapolation
// is prohibited; only validated game providers may contribute content.
template<bool Ordered>
void render_scanline_wide_impl(uint8_t* rgb, int y, uint16_t dispcnt,
                          const uint8_t* io, const uint8_t* vram,
                          const uint8_t* oam, const uint8_t* pal,
                          uint32_t out_w, uint32_t ox, uint32_t oy = 0,
                          GbaHighResolutionFrame* hd = nullptr,
                          bool* native_equivalent = nullptr,
                          GbaPpu::LayerTapTarget* taps = nullptr) {
    GBA_RENDER_PHASE_BEGIN(profile, WidePrepare);
    constexpr uint32_t kVanW = GbaPpu::kScreenWidth;   // 240
    constexpr uint32_t kVanH = GbaPpu::kScreenHeight;  // 160
    if (g_ws_native_view_left >= 0)
        ox = std::min(static_cast<uint32_t>(g_ws_native_view_left), out_w - kVanW);
    const bool native_row = y >= 0 && y < static_cast<int>(kVanH);
    if (native_equivalent) *native_equivalent=native_row && out_w==kVanW && ox==0 && oy==0;
    uint8_t* row = rgb + (y + static_cast<int>(oy)) * out_w * 3;
    if (!native_row && (!g_ws_authored_margin_layers || !g_ws_tilemap_provider || g_ws_pillarbox)) {
        std::memset(row, 0, out_w * 3); return;
    }
    if (dispcnt & 0x0080u) { std::memset(row, 0xFF, out_w * 3); return; }

    struct PixelCandidate {
#if !defined(GBARECOMP_SCANLINE_HLE)
        uint8_t rgb[3] = {0, 0, 0};
#endif
        uint16_t color = 0;
        int key = 0x7FFFFFFF;
        uint8_t layer = 5;
        bool target1 = false;
        bool target2 = false;
        bool valid = false;
        bool semi = false;  // semi-transparent OBJ (gba_blend.h)
    };

    const bool win0_en   = (dispcnt & 0x2000u) != 0;
    const bool win1_en   = (dispcnt & 0x4000u) != 0;
    const bool objwin_en = (dispcnt & 0x8000u) != 0;
    const bool any_window = win0_en || win1_en || objwin_en;
    uint16_t winin  = static_cast<uint16_t>(io[0x48] | (io[0x49] << 8));
    uint16_t winout = static_cast<uint16_t>(io[0x4A] | (io[0x4B] << 8));
    auto win_v_row = [&](uint32_t vreg, int sample_y) -> bool {
        uint32_t v  = static_cast<uint32_t>(io[vreg] | (io[vreg + 1] << 8));
        uint32_t y1 = (v >> 8) & 0xFFu, y2 = v & 0xFFu;
        if (y2 > kVanH || y1 > y2) y2 = kVanH;
        return sample_y >= static_cast<int>(y1) && sample_y < static_cast<int>(y2);
    };
    auto win_h_in = [&](uint32_t hreg, int hx) -> bool {
        uint32_t h  = static_cast<uint32_t>(io[hreg] | (io[hreg + 1] << 8));
        int x1 = static_cast<int>((h >> 8) & 0xFFu), x2 = static_cast<int>(h & 0xFFu);
        if (x2 > static_cast<int>(kVanW) || x1 > x2) x2 = static_cast<int>(kVanW);
        return hx >= x1 && hx < x2;
    };
    const bool win0_row = win0_en && win_v_row(0x44, y);
    const bool win1_row = win1_en && win_v_row(0x46, y);
    // OBJ-window stencil is built in vanilla 240-space; margin columns (hx
    // outside [0,240)) get no OBJ-window (WINOUT), consistent with WIN0/1.
    bool obj_window_storage[GbaPpu::kScreenWidth] = {};
    bool* obj_window_mask = nullptr;
    if (objwin_en && native_row) {
        mark_obj_window_scanline(obj_window_storage, y, dispcnt, vram, oam,
                                 kVanW, kVanH);
        obj_window_mask = obj_window_storage;
    }
    const bool authoritative_windows = g_ws_window_x_provider && out_w != kVanW;
    auto window_control_at_xy = [&](int hx, int sy) -> uint16_t {
        if (!any_window) return 0x3Fu;
        int window_x = hx;
        if (authoritative_windows && g_ws_window_x_provider) {
            int mapped_x = hx;
            if (g_ws_window_x_provider(hx, sy, &mapped_x) == 1) window_x = mapped_x;
        }
        if ((sy == y ? win0_row : win0_en && win_v_row(0x44, sy)) &&
            win_h_in(0x40, window_x)) return winin & 0x3Fu;
        if ((sy == y ? win1_row : win1_en && win_v_row(0x46, sy)) &&
            win_h_in(0x42, window_x)) return (winin >> 8) & 0x3Fu;
        if (sy != y) {
            // Do not invent an OBJ-window stencil for a different scanline.
            return objwin_en ? 0u : static_cast<uint16_t>(winout & 0x3Fu);
        }
        int stencil_x = hx;
        if (obj_window_mask && authoritative_windows && g_ws_obj_window_x_provider) {
            int mapped_x = hx;
            if (g_ws_obj_window_x_provider(hx, sy, &mapped_x) == 1)
                stencil_x = mapped_x;
        }
        if (obj_window_mask && stencil_x >= 0 && stencil_x < static_cast<int>(kVanW) &&
            obj_window_mask[stencil_x])
            return static_cast<uint16_t>((winout >> 8) & 0x3Fu);
        return static_cast<uint16_t>(winout & 0x3Fu);
    };
    auto window_control_at_hx = [&](int hx) { return window_control_at_xy(hx, y); };
    // A guest-authored window has no defined continuation beyond the native
    // 240-pixel scanline. Extend it into the margins only when every authentic
    // pixel selects the same window control. Sampling just an edge and the
    // center misses narrow apertures (including OBJ-window stencils) that lie
    // between those probes and can leak scenery around transitions.
    uint16_t uniform_window_control = authoritative_windows ? 0 : window_control_at_hx(0);
    bool window_control_is_uniform = true;
    if (!authoritative_windows && g_ws_tilemap_provider && any_window) {
        for (int hx = 1; hx < static_cast<int>(kVanW); ++hx) {
            if (window_control_at_hx(hx) != uniform_window_control) {
                window_control_is_uniform = false;
                break;
            }
        }
    }
    const bool black_nonuniform_window_margins =
        !authoritative_windows && g_ws_tilemap_provider && any_window && !window_control_is_uniform &&
        !g_ws_authored_margin_layers;
    auto window_control = [&](uint32_t x) -> uint16_t {
        int hx = static_cast<int>(x) - static_cast<int>(ox);
        if (!authoritative_windows && g_ws_tilemap_provider &&
            (hx < 0 || hx >= static_cast<int>(kVanW))) {
            // Minish's room provider treats expanded columns as lying outside
            // every native WIN0/WIN1 rectangle, so WINOUT controls the world
            // there. Other providers retain the established fail-closed rule.
            if (g_ws_authored_margin_layers)
                return window_control_at_hx(hx);
            return window_control_is_uniform ? uniform_window_control : 0u;
        }
        return window_control_at_hx(hx);
    };
    // Every later compositor stage asks the same window questions for the
    // same output column. Resolve them once per scanline instead of repeating
    // WIN0/WIN1/OBJ-window branches for the backdrop, every BG, and every OBJ
    // pixel. The fixed-size stack array covers the renderer's clamped width.
    uint8_t window_controls[GbaPpu::kMaxRenderWidth];
    for (uint32_t x = 0; x < out_w; ++x) {
        window_controls[x] = static_cast<uint8_t>(window_control(x) & 0x3Fu);
        if (hd) hd->window(x, window_controls[x]);
    }
    auto layer_enabled = [&](uint32_t x, uint32_t layer_bit) -> bool {
        return (window_controls[x] & (1u << layer_bit)) != 0;
    };
    auto blend_enabled = [&](uint32_t x) -> bool {
        return (window_controls[x] & (1u << 5)) != 0;
    };

    uint16_t bldcnt = static_cast<uint16_t>(io[0x50] | (io[0x51] << 8));
    uint16_t bldalpha = static_cast<uint16_t>(io[0x52] | (io[0x53] << 8));
    uint32_t first_targets = bldcnt & 0x3Fu;
    uint32_t second_targets = (bldcnt >> 8) & 0x3Fu;
    uint32_t effect = (bldcnt >> 6) & 0x3u;

    PixelCandidate top[GbaPpu::kMaxRenderWidth];
    PixelCandidate second[GbaPpu::kMaxRenderWidth];
    const uint16_t backdrop_color = load_u16_le(&pal[0]);
#if !defined(GBARECOMP_SCANLINE_HLE)
    uint8_t backdrop_rgb[3];
    to_rgb888(backdrop_color, backdrop_rgb);
#endif
    for (uint32_t x = 0; x < out_w; ++x) {
#if !defined(GBARECOMP_SCANLINE_HLE)
        top[x].rgb[0] = backdrop_rgb[0];
        top[x].rgb[1] = backdrop_rgb[1];
        top[x].rgb[2] = backdrop_rgb[2];
#endif
        top[x].color = backdrop_color;
        top[x].key = 0x70000000;
        top[x].layer = 5;
        top[x].target1 = blend_enabled(x) && ((first_targets & (1u << 5)) != 0);
        top[x].target2 = (second_targets & (1u << 5)) != 0;
        top[x].valid = true;
    }
    auto submit = [&](uint32_t x, uint16_t color, int key, uint8_t layer,
                      bool target1, bool target2, bool semi = false) {
        if (hd) hd->submit(x, color, key, layer, target1, target2, semi);
        PixelCandidate cand;
        cand.color = color;
#if !defined(GBARECOMP_SCANLINE_HLE)
        to_rgb888(color, cand.rgb);
#endif
        cand.key = key;
        cand.layer = layer;
        cand.target1 = target1;
        cand.target2 = target2;
        cand.valid = true;
        cand.semi = semi;
        if (taps && layer < 5 && taps->work_layers[layer]) {
            const int tap_y = y + static_cast<int>(oy);
            if (tap_y >= 0 && static_cast<uint32_t>(tap_y) < taps->height && x < taps->width) {
                taps->work_layers[layer][static_cast<size_t>(tap_y) * taps->width + x] =
                    tap_gba555_to_argb(color);
            }
        }
        blend::insert(top[x], second[x], cand);
    };

    // The best two candidates of a union can be found by merging each
    // component's best candidates. Process BG jobs front to back; an opaque
    // top needs no lower BG, while alpha needs the immediate next candidate
    // even when that candidate is not a blend target. Later OBJ insertion can
    // only promote the already retained BG top/second, never a discarded third.
    auto useful = [&](uint32_t x, int key) {
        if constexpr (!Ordered) return true;
        if (key < top[x].key) return true;
        return blend::needs_second(effect, top[x].target1, top[x].semi) &&
               key < second[x].key;
    };

    uint32_t bg_mode = dispcnt & 0x07u;
    auto render_regular_bg = [&](uint32_t layer, uint32_t cnt_off,
                                 uint32_t scroll_off) {
        if ((dispcnt & (0x0100u << layer)) == 0) return;
        uint16_t bgcnt = static_cast<uint16_t>(io[cnt_off] | (io[cnt_off + 1] << 8));
        uint32_t char_base = ((bgcnt >> 2) & 0x3u) * 0x4000u;
        uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        bool color256 = (bgcnt & 0x0080u) != 0;
        uint32_t size_code = (bgcnt >> 14) & 0x3u;
        uint32_t bg_priority = bgcnt & 0x3u;
        uint32_t hofs = static_cast<uint16_t>(
            io[scroll_off] | (io[scroll_off + 1] << 8)) & 0x01FFu;
        uint32_t vofs = static_cast<uint16_t>(
            io[scroll_off + 2] | (io[scroll_off + 3] << 8)) & 0x01FFu;
        uint32_t width_tiles = (size_code & 1u) ? 64u : 32u;
        uint32_t height_tiles = (size_code & 2u) ? 64u : 32u;
        uint32_t width_px = width_tiles * 8u;
        uint32_t height_px = height_tiles * 8u;
        uint32_t block_cols = width_tiles / 32u;
        const int candidate_key = static_cast<int>(bg_priority * 256u + 128u + layer);
        WsBgXSpan x_spans[8];
        int x_span_count = 0, x_span_index = 0;
        if constexpr (Ordered) {
            if (g_ws_bg_x_provider && (g_ws_bg_x_provider_layers & (1u << layer)) &&
                read_only_wide_bg.x_rows) {
                x_span_count = read_only_wide_bg.x_rows(static_cast<int>(layer), y,
                    static_cast<int>(out_w), static_cast<int>(ox), x_spans, 8);
                bool valid = x_span_count > 0 && x_span_count <= 8;
                int end = 0;
                for (int i = 0; valid && i < x_span_count; ++i) {
                    const auto& s = x_spans[i];
                    valid = s.begin == end && s.end > s.begin &&
                        s.end <= static_cast<int>(out_w) && s.action >= -1 &&
                        s.action <= 1 && s.step >= -1 && s.step <= 1 &&
                        s.source_x >= -static_cast<int>(GbaPpu::kMaxRenderWidth) &&
                        s.source_x <= static_cast<int>(GbaPpu::kMaxRenderWidth);
                    end = s.end;
                }
                if (!valid || end != static_cast<int>(out_w)) x_span_count = 0;
            }
        }
        bool tile_cached = false;
        uint64_t cached_tile_x = 0, cached_tile_y = 0;
        unsigned cached_margin = 0;
        int cached_action = 0;
        uint16_t cached_entry = 0;
#if defined(GBARECOMP_SCANLINE_HLE)
        if constexpr (Ordered) {
            const bool mapped_x = g_ws_bg_x_provider &&
                (g_ws_bg_x_provider_layers & (1u << layer));
            const bool mapped_xy = g_ws_bg_xy_provider &&
                (g_ws_bg_xy_provider_layers & (1u << layer));
            // A published mapping is the input to the complete text-plane
            // job. Installation of the scalar callback no longer forces tile,
            // palette and map preparation back into a per-pixel service.
            // Pixel-dependent/unknown mappings retain the maintained path.
            if (!mapped_xy && (!mapped_x || x_span_count) &&
                (!g_ws_tilemap_provider || read_only_wide_bg.tilemap_tile_invariant)) {
#if defined(GBARECOMP_ORDERED_DRAW_TEST_COVERAGE)
                ++ordered_wide_text_span_test_jobs;
#endif
                if (!mapped_x) {
                    x_spans[0] = {0, static_cast<int>(out_w), 0, 1, 0};
                    x_span_count = 1;
                }
                const uint32_t tex_y = static_cast<uint32_t>(y + vofs) & (height_px - 1u);
                const uint32_t tile_y = tex_y >> 3;
                const uint32_t map_row = screen_base + (tile_y >> 5) * block_cols * 0x800u +
                    (tile_y & 31u) * 64u;
                const bool target1 = (first_targets & (1u << layer)) != 0;
                const bool target2 = (second_targets & (1u << layer)) != 0;
                for (int span_index = 0; span_index < x_span_count; ++span_index) {
                    const auto& span = x_spans[span_index];
                    if (span.action < 0) {
                        if (native_equivalent) *native_equivalent = false;
                        continue;
                    }
                    const bool remapped = span.action > 0;
                    const int direction = remapped ? span.step : 1;
                    if (native_equivalent && remapped &&
                        (direction != 1 || span.source_x != span.begin - static_cast<int>(ox)))
                        *native_equivalent = false;
                    for (uint32_t x = static_cast<uint32_t>(span.begin);
                         x < static_cast<uint32_t>(span.end);) {
                        const int source_x = remapped
                            ? span.source_x + direction * (static_cast<int>(x) - span.begin)
                            : static_cast<int>(x) - static_cast<int>(ox);
                        const uint32_t tex_x = static_cast<uint32_t>(source_x + static_cast<int>(hofs)) &
                            (width_px - 1u);
                        const uint32_t begin = tex_x & 7u;
                        uint32_t count = static_cast<uint32_t>(span.end) - x;
                        if (direction > 0) count = std::min(count, 8u - begin);
                        else if (direction < 0) count = std::min(count, begin + 1u);
                        // The same scrolled tile can straddle native/margin
                        // domains. A provider's tile-invariance promise covers
                        // each domain separately, including signed outer rows.
                        if (direction > 0) {
                            if (source_x < 0) count = std::min(count, static_cast<uint32_t>(-source_x));
                            else if (source_x < 240) count = std::min(count, 240u - static_cast<uint32_t>(source_x));
                        } else if (direction < 0) {
                            if (source_x >= 240) count = std::min(count, static_cast<uint32_t>(source_x - 239));
                            else if (source_x >= 0) count = std::min(count, static_cast<uint32_t>(source_x + 1));
                        }
                        const uint32_t map_off = map_row + (tex_x >> 8) * 0x800u +
                            ((tex_x >> 3) & 31u) * 2u;
                        bool prepared = false, present = false;
                        uint16_t entry = 0;
                        uint64_t texels = 0;
                        uint32_t palette_bank = 0;
                        for (uint32_t j = 0; j < count; ++j) {
                            const uint32_t output_x = x + j;
                            if (!useful(output_x, candidate_key)) continue;
                            const int hx = static_cast<int>(output_x) - static_cast<int>(ox);
                            const bool authored_margin = !authoritative_windows && g_ws_authored_margin_layers &&
                                (!native_row || hx < 0 || hx >= 240);
                            if (!layer_enabled(output_x, layer) && !authored_margin) continue;
                            const int sample_x = source_x + direction * static_cast<int>(j);
                            if (!authoritative_windows && remapped && (hx < 0 || hx >= 240) && sample_x >= 0 && sample_x < 240 &&
                                !(window_control_at_xy(sample_x, y) & (1u << layer))) continue;
                            if (!prepared) {
                                prepared = true;
                                if (map_off + 1u >= 96u * 1024u) continue;
                                entry = load_u16_le(vram + map_off);
                                if (g_ws_tilemap_provider &&
                                    (sample_x < 0 || sample_x >= 240 || y < 0 || y >= 160)) {
                                    uint16_t ext = 0;
                                    const int action = g_ws_tilemap_provider(static_cast<int>(layer), sample_x, y, &ext);
                                    if (action == kWsTilemapReplace) entry = ext;
                                    else if (action != kWsTilemapKeepWrapped) continue;
                                }
                                const uint32_t py = (entry & 0x0800u) ? 7u - (tex_y & 7u) : tex_y & 7u;
                                const uint32_t row_bytes = color256 ? 8u : 4u;
                                const uint32_t row = char_base + (entry & 0x03FFu) *
                                    (color256 ? 64u : 32u) + py * row_bytes;
                                if (row + row_bytes > 96u * 1024u) continue;
                                // One portable row load serves forward, reversed
                                // and repeated-column runs. No cached data lives
                                // across a raster/guest-write boundary.
                                texels = uint64_t(load_u16_le(vram + row)) |
                                    (uint64_t(load_u16_le(vram + row + 2u)) << 16);
                                if (color256) texels |=
                                    (uint64_t(load_u16_le(vram + row + 4u)) << 32) |
                                    (uint64_t(load_u16_le(vram + row + 6u)) << 48);
                                palette_bank = color256 ? 0u : (entry >> 12) << 4;
                                present = true;
                            }
                            if (!present) continue;
                            uint32_t px = static_cast<uint32_t>(static_cast<int>(begin) +
                                direction * static_cast<int>(j));
                            if (entry & 0x0400u) px = 7u - px;
                            uint32_t index = static_cast<uint32_t>(texels >> (px * (color256 ? 8u : 4u))) &
                                (color256 ? 255u : 15u);
                            if (!index) continue;
                            index |= palette_bank;
                            submit(output_x, load_u16_le(pal + index * 2u), candidate_key,
                                   static_cast<uint8_t>(layer), blend_enabled(output_x) && target1, target2);
                        }
                        x += count;
                    }
                }
                return;
            }
        }
        // Prepare ordinary text tiles as native row jobs. Mapping callbacks
        // retain their per-pixel contract; only columns with no such callback
        // are batched. All source bytes are live for this immutable scanline,
        // so direct plugin writes, DMA and restore need no cross-row cache.
        const bool span_row = native_row &&
            !(g_ws_bg_xy_provider && (g_ws_bg_xy_provider_layers & (1u << layer))) &&
            !(g_ws_bg_x_provider && (g_ws_bg_x_provider_layers & (1u << layer)));
        const uint32_t span_begin = g_ws_tilemap_provider ? ox : 0u;
        const uint32_t span_end = g_ws_tilemap_provider ? std::min(ox + kVanW, out_w) : out_w;
        if (span_row) {
            const uint32_t tex_y = (y + vofs) & (height_px - 1u);
            const uint32_t tile_y = tex_y >> 3;
            const uint32_t map_row = screen_base + (tile_y >> 5) * block_cols * 0x800u +
                (tile_y & 31u) * 64u;
            const int key = static_cast<int>(bg_priority * 256u + 128u + layer);
            const bool target1 = (first_targets & (1u << layer)) != 0;
            const bool target2 = (second_targets & (1u << layer)) != 0;
            for (uint32_t x = span_begin; x < span_end;) {
                const uint32_t tex_x = (x - ox + hofs) & (width_px - 1u);
                const uint32_t begin = tex_x & 7u;
                const uint32_t count = std::min(8u - begin, span_end - x);
                const uint32_t map_off = map_row + ((tex_x >> 8) * 0x800u) +
                    ((tex_x >> 3) & 31u) * 2u;
                if (map_off + 1u >= 96u * 1024u) { x += count; continue; }
                const uint16_t entry = load_u16_le(vram + map_off);
                const uint32_t py = (entry & 0x0800u) ? 7u - (tex_y & 7u) : tex_y & 7u;
                const uint32_t tile_row = char_base + (entry & 0x03ffu) *
                    (color256 ? 64u : 32u) + py * (color256 ? 8u : 4u);
                const uint32_t palette_bank = (entry >> 12) << 4;
                for (uint32_t j = 0; j < count; ++j) {
                    const uint32_t sx = x + j;
                    if (!useful(sx, candidate_key)) continue;
                    const bool margin = !authoritative_windows && g_ws_authored_margin_layers &&
                        (sx < ox || sx >= ox + kVanW);
                    if (!layer_enabled(sx, layer) && !margin) continue;
                    const uint32_t px = (entry & 0x0400u) ? 7u - begin - j : begin + j;
                    const uint32_t addr = tile_row + (color256 ? px : px >> 1);
                    if (addr >= 96u * 1024u) continue;
                    const uint8_t packed = vram[addr];
                    uint32_t index = color256 ? packed : ((px & 1u) ? packed >> 4 : packed & 15u);
                    if (!index) continue;
                    if (!color256) index |= palette_bank;
                    submit(sx, load_u16_le(pal + index * 2u), key, static_cast<uint8_t>(layer),
                           blend_enabled(sx) && target1, target2);
                }
                x += count;
            }
        }
#endif
        for (uint32_t x = 0; x < out_w; ++x) {
#if defined(GBARECOMP_SCANLINE_HLE)
            if (span_row && x >= span_begin && x < span_end) { x = span_end - 1; continue; }
#endif
            if (!useful(x, candidate_key)) continue;
            int hx = static_cast<int>(x) - static_cast<int>(ox);
            const bool authored_margin = !authoritative_windows && g_ws_authored_margin_layers &&
                (!native_row || hx < 0 || hx >= static_cast<int>(kVanW));
            // Minish supplies room-map entries for margins independently of
            // the native 240px WIN0/WIN1 HUD/dialog masks. Ignore only their
            // regular-BG layer gate there; unsupported UI BGs still fail in
            // the provider below, so they cannot repeat.
            int sample_hx = hx;
            int sample_y = y;
            bool remapped = false;
            bool xy_remapped = false;
            if (g_ws_bg_xy_provider && (g_ws_bg_xy_provider_layers & (1u << layer))) {
                int provided_x = hx, provided_y = y;
                const int action = g_ws_bg_xy_provider(layer, hx, y, &provided_x, &provided_y);
                if (native_equivalent && (action<0 || (action>0 && (provided_x!=hx || provided_y!=y))))
                    *native_equivalent=false;
                if (action < 0) continue;
                if (action > 0) {
                    sample_hx = provided_x; sample_y = provided_y;
                    remapped = xy_remapped = true;
                }
            }
            if (!layer_enabled(x, layer) && !authored_margin &&
                (!xy_remapped || authoritative_windows)) continue;
            if (g_ws_bg_x_provider &&
                (g_ws_bg_x_provider_layers & (1u << layer)) && !remapped) {
                int provided_hx = hx;
                int action;
                if constexpr (Ordered) {
                    if (x_span_count) {
                        while (static_cast<int>(x) >= x_spans[x_span_index].end) ++x_span_index;
                        const auto& span = x_spans[x_span_index];
                        action = span.action;
                        provided_hx = span.source_x + span.step * (static_cast<int>(x) - span.begin);
                    } else action = g_ws_bg_x_provider(static_cast<int>(layer),
                        static_cast<int>(x), y, &provided_hx);
                } else action = g_ws_bg_x_provider(static_cast<int>(layer),
                    static_cast<int>(x), y, &provided_hx);
                if (native_equivalent && (action<0 || (action>0 && provided_hx!=hx)))
                    *native_equivalent=false;
                if (action < 0) continue;
                if (action > 0) { sample_hx = provided_hx; remapped = true; }
            }
            // A remapped margin sample continues an authentic viewport
            // column, so gate it by that column's own window control instead
            // of the margin's WINOUT fallback. Otherwise reflected
            // continuations vanish exactly when a guest window covers the
            // scenery they mirror (e.g. battle arenas whose WINOUT drops the
            // world layer behind HUD windows). Non-remapped margins keep the
            // established WINOUT/fail-closed behavior.
            if (!authoritative_windows && remapped && (xy_remapped || hx < 0 || hx >= static_cast<int>(kVanW)) &&
                sample_hx >= 0 && sample_hx < static_cast<int>(kVanW) &&
                (window_control_at_xy(sample_hx, sample_y) & (1u << layer)) == 0)
                continue;
            uint32_t tex_x = static_cast<uint32_t>(
                                 sample_hx + static_cast<int>(hofs)) &
                             (width_px - 1u);
            uint32_t tex_y = (sample_y + vofs) & (height_px - 1u);
            uint32_t tile_x = tex_x >> 3;
            uint32_t tile_y = tex_y >> 3;
            uint32_t block = (tile_x >> 5) + (tile_y >> 5) * block_cols;
            uint32_t map_off = screen_base + block * 0x800u +
                ((tile_y & 31u) * 32u + (tile_x & 31u)) * 2u;
            if (map_off + 1 >= 96u * 1024u) continue;
            uint16_t entry = load_u16_le(&vram[map_off]);
            // Widescreen margin (hardware column outside 0..239): the 256px ring
            // entry here is the wrapped/aliased seam. If the sidecar can supply
            // the true off-screen world tile, use it; if it's armed but has no
            // data, leave the pixel transparent (no seam) rather than draw the
            // wrap. With no sidecar, keep vanilla wide behavior.
            if (sample_hx < 0 || sample_hx >= 240 || sample_y < 0 || sample_y >= 160) {
                if (g_ws_tilemap_provider) {
                    uint16_t ext = 0;
                    int action;
                    if constexpr (Ordered) {
                        const uint64_t tile_x_tag = static_cast<uint64_t>(
                            static_cast<int64_t>(sample_hx) + hofs) >> 3;
                        const uint64_t tile_y_tag = static_cast<uint64_t>(
                            static_cast<int64_t>(sample_y) + vofs) >> 3;
                        const unsigned margin = (sample_hx < 0 ? 1u : sample_hx >= 240 ? 2u : 0u) |
                            (sample_y < 0 ? 4u : sample_y >= 160 ? 8u : 0u);
                        if (read_only_wide_bg.tilemap_tile_invariant && tile_cached &&
                            tile_x_tag == cached_tile_x && tile_y_tag == cached_tile_y && margin == cached_margin) {
                            action = cached_action; ext = cached_entry;
                        } else {
                            action = g_ws_tilemap_provider(static_cast<int>(layer), sample_hx, sample_y, &ext);
                            tile_cached = true; cached_tile_x = tile_x_tag; cached_tile_y = tile_y_tag;
                            cached_margin = margin; cached_action = action; cached_entry = ext;
                        }
                    } else action = g_ws_tilemap_provider(static_cast<int>(layer), sample_hx, sample_y, &ext);
                    if (action == kWsTilemapReplace) {
                        entry = ext;
                    } else if (action != kWsTilemapKeepWrapped) {
                        continue;
                    }
                }
            }
            uint32_t tile_num = entry & 0x03FFu;
            bool hflip = (entry & 0x0400u) != 0;
            bool vflip = (entry & 0x0800u) != 0;
            uint32_t palette_bank = (entry >> 12) & 0x0Fu;
            uint32_t px = tex_x & 7u;
            uint32_t py = tex_y & 7u;
            if (hflip) px = 7u - px;
            if (vflip) py = 7u - py;
            uint8_t pal_idx = 0;
            if (color256) {
                uint32_t tile_addr = char_base + tile_num * 64u + py * 8u + px;
                if (tile_addr >= 96u * 1024u) continue;
                pal_idx = vram[tile_addr];
            } else {
                uint32_t tile_addr = char_base + tile_num * 32u + py * 4u + (px >> 1);
                if (tile_addr >= 96u * 1024u) continue;
                uint8_t packed = vram[tile_addr];
                pal_idx = (px & 1u) ? (packed >> 4) : (packed & 0x0Fu);
                pal_idx = static_cast<uint8_t>(
                    pal_idx | static_cast<uint8_t>(palette_bank << 4));
            }
            if ((pal_idx & (color256 ? 0xFFu : 0x0Fu)) == 0) continue;
            const uint16_t color = load_u16_le(&pal[pal_idx * 2]);
            const bool sample_blend = xy_remapped && !authoritative_windows
                ? (window_control_at_xy(sample_hx, sample_y) & 0x20) != 0
                : blend_enabled(x);
            submit(x, color,
                   static_cast<int>(bg_priority * 256u + 128u + layer),
                   static_cast<uint8_t>(layer),
                   sample_blend && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };
    auto render_affine_bg = [&](uint32_t layer, uint32_t cnt_off,
                                uint32_t param_off) {
        if (!native_row) return;
        if ((dispcnt & (0x0100u << layer)) == 0) return;
        uint16_t bgcnt = static_cast<uint16_t>(io[cnt_off] | (io[cnt_off + 1] << 8));
        uint32_t char_base   = ((bgcnt >> 2) & 0x3u) * 0x4000u;
        uint32_t screen_base = ((bgcnt >> 8) & 0x1Fu) * 0x800u;
        bool wrap            = (bgcnt & 0x2000u) != 0;
        uint32_t size_code   = (bgcnt >> 14) & 0x3u;
        int bg_pixels = 128 << size_code;
        int bg_tiles  = bg_pixels / 8;
        int bg_priority = static_cast<int>(bgcnt & 0x3u);
        int32_t pa = read_s16(io, param_off + 0x00);
        int32_t pb = read_s16(io, param_off + 0x02);
        int32_t pc = read_s16(io, param_off + 0x04);
        int32_t pd = read_s16(io, param_off + 0x06);
        int32_t refx = read_s28_ref(io, param_off + 0x08);
        int32_t refy = read_s28_ref(io, param_off + 0x0C);
        // Extrapolate from the scanline reference using the signed logical x:
        // output column 0 is hardware x = -ox, so pre-advance by (-ox)*PA/PC.
        int32_t xt = refx + static_cast<int32_t>(y) * pb +
                     static_cast<int32_t>(-static_cast<int>(ox)) * pa;
        int32_t yt = refy + static_cast<int32_t>(y) * pd +
                     static_cast<int32_t>(-static_cast<int>(ox)) * pc;
        const bool filter =
            g_ws_affine_filter_enabled &&
            g_ws_affine_filter_provider &&
            g_ws_affine_filter_provider(
                static_cast<int>(layer), static_cast<int>(y));
        auto sample_color = [&](int32_t tex_x, int32_t tex_y,
                                uint16_t* out_color) -> bool {
            if (wrap) {
                tex_x &= (bg_pixels - 1);
                tex_y &= (bg_pixels - 1);
            } else if (tex_x < 0 || tex_x >= bg_pixels ||
                       tex_y < 0 || tex_y >= bg_pixels) {
                return false;
            }
            const uint32_t map_off =
                screen_base + (tex_y >> 3) * bg_tiles + (tex_x >> 3);
            if (map_off >= 96u * 1024u) return false;
            const uint8_t tile_index = vram[map_off];
            const uint32_t tile_addr =
                char_base + tile_index * 64u +
                (tex_y & 7) * 8 + (tex_x & 7);
            if (tile_addr >= 96u * 1024u) return false;
            const uint8_t pal_idx = vram[tile_addr];
            if (pal_idx == 0) return false;
            *out_color = load_u16_le(&pal[pal_idx * 2]);
            return true;
        };
        for (uint32_t x = 0; x < out_w; ++x) {
            const int32_t sample_x = xt;
            const int32_t sample_y = yt;
            xt += pa;
            yt += pc;
            if (!useful(x, static_cast<int>(bg_priority * 256 + 128 + layer)) ||
                !layer_enabled(x, layer)) continue;
            const int32_t tex_x = sample_x >> 8;
            const int32_t tex_y = sample_y >> 8;
            uint16_t color = 0;
            if (!filter) {
                if (!sample_color(tex_x, tex_y, &color)) continue;
            } else {
                uint16_t c00 = 0, c10 = 0, c01 = 0, c11 = 0;
                if (!sample_color(tex_x, tex_y, &c00)) continue;
                if (sample_color(tex_x + 1, tex_y, &c10) &&
                    sample_color(tex_x, tex_y + 1, &c01) &&
                    sample_color(tex_x + 1, tex_y + 1, &c11)) {
                    const uint32_t fx =
                        static_cast<uint32_t>(sample_x) & 0xFFu;
                    const uint32_t fy =
                        static_cast<uint32_t>(sample_y) & 0xFFu;
                    const uint32_t ix = 256u - fx;
                    const uint32_t iy = 256u - fy;
                    const uint32_t w00 = ix * iy;
                    const uint32_t w10 = fx * iy;
                    const uint32_t w01 = ix * fy;
                    const uint32_t w11 = fx * fy;
                    auto blend_channel = [&](unsigned shift) {
                        const uint32_t sum =
                            ((c00 >> shift) & 31u) * w00 +
                            ((c10 >> shift) & 31u) * w10 +
                            ((c01 >> shift) & 31u) * w01 +
                            ((c11 >> shift) & 31u) * w11;
                        return (sum + 0x8000u) >> 16;
                    };
                    color = static_cast<uint16_t>(
                        blend_channel(0) |
                        (blend_channel(5) << 5) |
                        (blend_channel(10) << 10));
                } else {
                    color = c00;
                }
            }
            submit(x, color,
                   static_cast<int>(bg_priority * 256 + 128 + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };
    // Bitmap BG modes 3/4/5 â€” see the commentary on render_bitmap_bg in
    // render_scanline_internal above for the format/transparency rules.
    // A bitmap has a fixed width (240, or 160 in mode 5), so there is no
    // extra image data to reveal in the expanded margins: the affine
    // pre-advance by -ox places the bitmap exactly where it belongs and the
    // margins fall outside its bounds, staying backdrop.
    auto render_bitmap_bg = [&]() {
        if (!native_row) return;
        if ((dispcnt & 0x0400u) == 0) return;   // DISPCNT bit10 = BG2 enable
        constexpr uint32_t layer = 2;
        uint16_t bgcnt = static_cast<uint16_t>(io[0x0C] | (io[0x0D] << 8));
        int bg_priority = static_cast<int>(bgcnt & 0x3u);

        const bool     direct = (bg_mode != 4);
        const int      bmp_w  = (bg_mode == 5) ? 160 : 240;
        const int      bmp_h  = (bg_mode == 5) ? 128 : 160;
        const uint32_t bpp    = direct ? 2u : 1u;
        const uint32_t frame_base =
            (bg_mode != 3 && (dispcnt & 0x0010u) != 0) ? 0xA000u : 0x0000u;

        int32_t pa   = read_s16(io, 0x20);
        int32_t pb   = read_s16(io, 0x22);
        int32_t pc   = read_s16(io, 0x24);
        int32_t pd   = read_s16(io, 0x26);
        int32_t refx = read_s28_ref(io, 0x28);
        int32_t refy = read_s28_ref(io, 0x2C);
        int32_t xt = refx + static_cast<int32_t>(y) * pb +
                     static_cast<int32_t>(-static_cast<int>(ox)) * pa;
        int32_t yt = refy + static_cast<int32_t>(y) * pd +
                     static_cast<int32_t>(-static_cast<int>(ox)) * pc;
        for (uint32_t x = 0; x < out_w; ++x) {
            int32_t tex_x = xt >> 8;
            int32_t tex_y = yt >> 8;
            xt += pa;
            yt += pc;
            if (!useful(x, static_cast<int>(bg_priority * 256 + 128 + layer)) ||
                !layer_enabled(x, layer)) continue;
            if (tex_x < 0 || tex_x >= bmp_w || tex_y < 0 || tex_y >= bmp_h)
                continue;
            const uint32_t off = frame_base +
                (static_cast<uint32_t>(tex_y) * static_cast<uint32_t>(bmp_w) +
                 static_cast<uint32_t>(tex_x)) * bpp;
            if (off + bpp > 96u * 1024u) continue;
            uint16_t color;
            if (direct) {
                color = load_u16_le(&vram[off]);
            } else {
                uint8_t pal_idx = vram[off];
                if (pal_idx == 0) continue;
                color = load_u16_le(&pal[pal_idx * 2]);
            }
            submit(x, color,
                   static_cast<int>(bg_priority * 256 + 128 + layer),
                   static_cast<uint8_t>(layer),
                   blend_enabled(x) && ((first_targets & (1u << layer)) != 0),
                   (second_targets & (1u << layer)) != 0);
        }
    };
    GBA_RENDER_PHASE_MARK(profile, WideBackground);
    if constexpr (Ordered) {
        struct BgJob { unsigned layer, kind; int key; };
        BgJob jobs[4]; unsigned count = 0;
        auto add = [&](unsigned layer, unsigned kind) {
            if (!(dispcnt & (0x100u << layer))) return;
            jobs[count++] = {layer, kind, static_cast<int>((load_u16_le(io + 8 + layer * 2) & 3u) * 256u + 128u + layer)};
        };
        if (bg_mode == 0) for (unsigned layer = 0; layer < 4; ++layer) add(layer,0);
        else if (bg_mode == 1) { add(0,0); add(1,0); add(2,1); }
        else if (bg_mode == 2) { add(2,1); add(3,1); }
        else if (bg_mode <= 5) add(2,2);
        std::sort(jobs,jobs+count,[](const BgJob& lhs,const BgJob& rhs) { return lhs.key < rhs.key; });
        for (unsigned i = 0; i < count; ++i) {
            const auto& job = jobs[i];
            bool visible = false;
            for (uint32_t x = 0; x < out_w; ++x) {
                if (useful(x,job.key)) { visible = true; break; }
            }
            // Remaining keys are farther away, so they cannot contribute
            // either when this entire job is below the completed stack.
            if (!visible) break;
            if (job.kind == 0) render_regular_bg(job.layer,8+job.layer*2,0x10+job.layer*4);
            else if (job.kind == 1) render_affine_bg(job.layer,8+job.layer*2,0x20+(job.layer-2)*0x10);
            else render_bitmap_bg();
        }
    } else {
    if (bg_mode == 0) {
        render_regular_bg(3, 0x0E, 0x1C);
        render_regular_bg(2, 0x0C, 0x18);
        render_regular_bg(1, 0x0A, 0x14);
        render_regular_bg(0, 0x08, 0x10);
    } else if (bg_mode == 1) {
        render_affine_bg(2, 0x0C, 0x20);
        render_regular_bg(1, 0x0A, 0x14);
        render_regular_bg(0, 0x08, 0x10);
    } else if (bg_mode == 2) {
        render_affine_bg(3, 0x0E, 0x30);
        render_affine_bg(2, 0x0C, 0x20);
    } else if (bg_mode <= 5) {
        // Modes 6/7 are prohibited (GBATEK); leave them backdrop-only.
        render_bitmap_bg();
    }

    }

    GBA_RENDER_PHASE_MARK(profile, WideForeign);
    // Keep the bounded native-screen overlay in the centered hardware
    // viewport when adaptive view expansion is active. It deliberately does
    // not extend into either margin: its coordinates are still the canonical
    // 240x160 GBA screen domain. As in the faithful path, it is synthetic BG2
    // for window/effect handling, is below guest OBJ, and disappears whenever
    // a full foreign background has been published.
    if (foreign_presentation_internal::background() == nullptr) {
        if (const auto* overlay = foreign_presentation_internal::screen_overlay();
            valid_foreign_screen_overlay(overlay)) {
            const int left = static_cast<int>(ox) + overlay->x;
            const int top_y = overlay->y;
            for (unsigned oy = 0; oy < overlay->height; ++oy) {
                const int screen_y = top_y + static_cast<int>(oy);
                if (screen_y != static_cast<int>(y)) continue;
                for (unsigned ix = 0; ix < overlay->width; ++ix) {
                    const int screen_x = left + static_cast<int>(ix);
                    if (screen_x < 0 || screen_x >= static_cast<int>(out_w))
                        continue;
                    const unsigned x = static_cast<unsigned>(screen_x);
                    if (!layer_enabled(x, 2)) continue;
                    const std::size_t source =
                        static_cast<std::size_t>(oy) * overlay->stride + ix;
                    const std::uint8_t alpha = overlay->alpha_q4[source];
                    if (alpha == 0 || alpha > 16) continue;
                    const PixelCandidate old_top = top[x];
                    PixelCandidate cand;
                    cand.color = blend_alpha_gba555(overlay->pixels[source],
                                                     old_top.color, alpha,
                                                     16u - alpha);
#if !defined(GBARECOMP_SCANLINE_HLE)
                    to_rgb888(cand.color, cand.rgb);
#endif
                    cand.key = 0x10000;
                    cand.layer = 2;
                    cand.target1 = blend_enabled(x) &&
                        ((first_targets & (1u << 2)) != 0);
                    cand.target2 = (second_targets & (1u << 2)) != 0;
                    cand.valid = true;
                    top[x] = cand;
                    second[x] = old_top;
                }
            }
        }
    }

    GBA_RENDER_PHASE_MARK(profile, WideObjects);
    if ((native_row || g_ws_obj_attr_y_provider) && (dispcnt & 0x1000u)) {
        constexpr uint32_t obj_tile_base = 0x10000u;
        bool obj_1d_mapping = (dispcnt & 0x0040u) != 0;
        const uint8_t* obj_pal = pal + 0x200;
        // One OBJ-layer pixel per dot in ascending OAM order (blend::cover_object).
        struct ObjectDot {
            uint16_t color = 0;
            bool valid = false, semi = false;
            int key = 0;
        };
        ObjectDot object_dots[GbaPpu::kMaxRenderWidth];
        int world_left = 0, world_right = 0;
        const bool world_bounds = g_ws_obj_world_bounds_provider &&
            g_ws_obj_world_bounds_provider(y, &world_left, &world_right);
        for (int idx = 0; idx < 128; ++idx) {
            const uint8_t* entry = oam + idx * 8;
            uint16_t attr0 = load_u16_le(&entry[0]);
            uint16_t attr1 = load_u16_le(&entry[2]);
            uint16_t attr2 = load_u16_le(&entry[4]);
            bool rot_scale = (attr0 & 0x0100u) != 0;
            bool disable_or_double = (attr0 & 0x0200u) != 0;
            if (!rot_scale && disable_or_double) continue;
            uint32_t obj_mode = (attr0 >> 10) & 0x3u;
            if (obj_mode == 3) continue;
            // An OBJ window belongs to the native screen. Presentation hooks
            // never place it, but its transparent dots still carry priority.
            const bool obj_window = obj_mode == 2;
            uint32_t shape = (attr0 >> 14) & 0x3u;
            if (shape >= 3) continue;
            uint32_t size  = (attr1 >> 14) & 0x3u;
            int sw = kSpriteWH[shape][size][0];
            int sh = kSpriteWH[shape][size][1];
            int sy = static_cast<int>(attr0 & 0xFFu);
            // OAM X is normally signed 9-bit. An opted-in game may reinterpret
            // values that its widened guest writer emitted beyond hardware X.
            const int raw_sx = static_cast<int>(attr1 & 0x1FFu);
            int sx = raw_sx;
            if (sy >= 160) sy -= 256;
            int authored_sy = sy;
            const bool authored_y = !obj_window && g_ws_obj_attr_y_provider &&
                g_ws_obj_attr_y_provider(idx, attr0, attr1, attr2, &authored_sy);
            if (native_equivalent && authored_y && authored_sy!=sy) *native_equivalent=false;
            if (!native_row && !authored_y) continue;
            if (authored_y) sy = authored_sy;
            bool screen_space = false;
            auto resolve_sx = [&] {
                int provided_sx = sx;
                if (obj_window) {
                    if (sx & 0x100) sx -= 0x200;
                    return;
                }
                if (const int placed = g_ws_obj_attr_x_provider
                        ? g_ws_obj_attr_x_provider(idx, attr0, attr1, attr2, &provided_sx) : 0) {
                    sx = provided_sx;
                    screen_space = placed == kWsObjScreenSpace;
                } else if (g_ws_obj_x_provider &&
                    g_ws_obj_x_provider(raw_sx, &provided_sx)) {
                    sx = provided_sx;
                } else if (sx & 0x100) {
                    sx -= 0x200;
                }
                if (native_equivalent && sx!=(raw_sx&0x100 ? raw_sx-512 : raw_sx))
                    *native_equivalent=false;
            };
            const bool obj_focus_active = !obj_window &&
                valid_foreign_obj_focus(foreign_presentation_internal::obj_focus());
            bool color256 = (attr0 & 0x2000u) != 0;
            uint32_t tile_num = attr2 & 0x3FFu;
            if (bg_mode >= 3 && tile_num < 512u) continue;
            uint32_t palette_bank = (attr2 >> 12) & 0xFu;
            int tiles_w = sw / 8;
            int tiles_h = sh / 8;
            int priority = static_cast<int>((attr2 >> 10) & 0x3u);
            // Composite key (lower = front). Per-priority stride 256 with OBJ in
            // [p*256, p*256+127] (tie-break by OAM idx) and BG in [p*256+128,
            // p*256+131] (tie-break by layer) yields the exact GBA order
            // OBJ0<BG0<OBJ1<BG1<OBJ2<BG2<OBJ3<BG3: an OBJ is in front of a same-
            // priority BG, but a BG of priority p sits in front of any OBJ of
            // priority p+1 (this is what lets the player walk BEHIND roof/tree
            // tops). The stride MUST exceed 128 so OBJ idx (0..127) can't bleed
            // into the next priority's BG band.
            int key = priority * 256 + idx;
            const bool repeat_native_x = !obj_window && g_ws_obj_x_period_provider &&
                g_ws_obj_x_period_provider(idx, attr0, attr1, attr2) ==
                    static_cast<int>(kVanW);
            auto emit_at = [&](int tex_x, int tex_y, int screen_x) {
                if (screen_x < 0 || screen_x >= static_cast<int>(out_w)) return;
                const uint32_t ux = static_cast<uint32_t>(screen_x);
                ObjectDot& dot = object_dots[ux];
                if (!blend::object_can_change(dot.valid, dot.key, priority)) return;
                // Opt-in policy: hardware-faithful OBJ placement only within
                // the native viewport; margin columns never show sprites the
                // guest believed were off-screen.
                if ((g_ws_obj_native_clip || obj_window) &&
                    (screen_x < static_cast<int>(ox) ||
                     screen_x >= static_cast<int>(ox) + static_cast<int>(kVanW)))
                    return;
                const int hx = screen_x - static_cast<int>(ox);
                if (world_bounds && !screen_space &&
                    (!native_row || hx < 0 || hx >= static_cast<int>(kVanW)) &&
                    (hx < world_left || hx >= world_right)) return;
                const bool authored_margin = !authoritative_windows && authored_y && g_ws_authored_margin_layers &&
                    (!native_row || screen_x < static_cast<int>(ox) ||
                     screen_x >= static_cast<int>(ox) + static_cast<int>(kVanW));
                if (!layer_enabled(ux, 4) && !authored_margin) return;
                auto cover = [&](bool opaque, uint16_t color) {
                    blend::cover_object(dot, priority, opaque,
                                        ObjectDot{color, true, obj_mode == 1, key});
                };
                int tile_x_in_sprite = tex_x >> 3;
                int tile_y_in_sprite = tex_y >> 3;
                int px_in_tile = tex_x & 7;
                int py_in_tile = tex_y & 7;
                uint32_t this_tile;
                if (obj_1d_mapping) {
                    this_tile = tile_num + (tile_y_in_sprite * tiles_w + tile_x_in_sprite) *
                                            (color256 ? 2u : 1u);
                } else {
                    this_tile = tile_num + (tile_y_in_sprite * 32u) +
                                tile_x_in_sprite * (color256 ? 2u : 1u);
                }
                uint32_t tile_off = obj_tile_base + this_tile * 32u;
                uint8_t pal_index;
                if (color256) {
                    uint32_t off = tile_off + py_in_tile * 8 + px_in_tile;
                    if (off + 1 > 96u * 1024u) return;
                    pal_index = vram[off];
                    if (pal_index == 0) { cover(false, 0); return; }
                } else {
                    uint32_t off = tile_off + py_in_tile * 4 + (px_in_tile / 2);
                    if (off + 1 > 96u * 1024u) return;
                    uint8_t b = vram[off];
                    pal_index = (px_in_tile & 1) ? (b >> 4) : (b & 0x0F);
                    if (pal_index == 0) { cover(false, 0); return; }
                    pal_index = static_cast<uint8_t>(pal_index | (palette_bank << 4));
                }
                // An opaque OBJ-window dot only sets the window stencil.
                if (!obj_window) cover(true, load_u16_le(&obj_pal[pal_index * 2]));
            };
            auto emit_obj = [&](int tex_x, int tex_y, int screen_x) {
                if (!repeat_native_x) {
                    emit_at(tex_x, tex_y, screen_x);
                    return;
                }
                // Repeat only texels actually visible in the native field.
                // A game may already publish seam copies at X-240/X+240;
                // clipping the source prevents double alpha composition and
                // retains the original OAM priority of each visible piece.
                const int hx = screen_x - static_cast<int>(ox);
                if (hx < 0 || hx >= static_cast<int>(kVanW)) return;
                emit_at(tex_x, tex_y, screen_x);
                for (int x = screen_x - static_cast<int>(kVanW); x >= 0;
                     x -= static_cast<int>(kVanW))
                    emit_at(tex_x, tex_y, x);
                for (int x = screen_x + static_cast<int>(kVanW);
                     x < static_cast<int>(out_w); x += static_cast<int>(kVanW))
                    emit_at(tex_x, tex_y, x);
            };
            if (rot_scale) {
                int bw = disable_or_double ? sw * 2 : sw;
                int bh = disable_or_double ? sh * 2 : sh;
                // Preserve the existing callback timing exactly while focus
                // is inactive. When active, resolve the game-owned widened X
                // first, then apply pure data-only focus before clipping.
                if (obj_focus_active) {
                    resolve_sx();
                    if (apply_foreign_obj_focus(&sx, &sy, bw, bh, tile_num,
                                                false, static_cast<uint32_t>(idx)).action ==
                        ForeignObjFocusAction::kSuppress) continue;
                }
                int j = static_cast<int>(y) - sy;
                if (j < 0 || j >= bh) continue;
                if (!obj_focus_active) resolve_sx();
                int affine_group = (attr1 >> 9) & 0x1Fu;
                const uint8_t* ag = oam + affine_group * 0x20u;
                int32_t pa = read_s16(ag, 0x06);
                int32_t pb = read_s16(ag, 0x0E);
                int32_t pc = read_s16(ag, 0x16);
                int32_t pd = read_s16(ag, 0x1E);
                int half_bw = bw >> 1;
                int half_bh = bh >> 1;
                int half_sw = sw >> 1;
                int half_sh = sh >> 1;
                int dy = j - half_bh;
                for (int i = 0; i < bw; ++i) {
                    int dx = i - half_bw;
                    int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                    int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                    if (tex_x < 0 || tex_x >= sw) continue;
                    if (tex_y < 0 || tex_y >= sh) continue;
                    emit_obj(tex_x, tex_y, sx + i + static_cast<int>(ox));
                }
                continue;
            }
            ForeignObjFocusResult focus_result;
            if (obj_focus_active) {
                resolve_sx();
                focus_result =
                    apply_foreign_obj_focus(&sx, &sy, sw, sh, tile_num, true,
                                            static_cast<uint32_t>(idx));
                if (focus_result.action == ForeignObjFocusAction::kSuppress) continue;
            }
            const int draw_w = scaled_extent(sw, focus_result.scale_q8_8);
            const int draw_h = scaled_extent(sh, focus_result.scale_q8_8);
            int line = static_cast<int>(y) - sy;
            if (line < 0 || line >= draw_h) continue;
            if (!obj_focus_active) resolve_sx();
            bool hflip = (attr1 & 0x1000u) != 0;
            bool vflip = (attr1 & 0x2000u) != 0;
            const int source_y = nearest_source_pixel(line, sh, draw_h);
            int ty = source_y >> 3;
            int py = source_y & 7;
            int src_ty = vflip ? (tiles_h - 1 - ty) : ty;
            int src_py = vflip ? (7 - py) : py;
            for (int dx = 0; dx < draw_w; ++dx) {
                const int source_x = nearest_source_pixel(dx, sw, draw_w);
                const int tx = source_x >> 3;
                int src_tx = hflip ? (tiles_w - 1 - tx) : tx;
                const int px = source_x & 7;
                int src_px = hflip ? (7 - px) : px;
                emit_obj(src_tx * 8 + src_px, src_ty * 8 + src_py,
                         sx + dx + static_cast<int>(ox));
            }
        }
        // Ordinary BLDCNT 1st target inside an effect window; mode 1 also
        // forces alpha regardless of the window effect flag.
        for (uint32_t x = 0; x < out_w; ++x)
            if (object_dots[x].valid)
                submit(x, object_dots[x].color, object_dots[x].key, 4,
                       blend_enabled(x) && (first_targets & (1u << 4)) != 0,
                       (second_targets & (1u << 4)) != 0, object_dots[x].semi);
    }

    uint32_t bldy = static_cast<uint32_t>(io[0x54] | (io[0x55] << 8)) & 0x1Fu;
    if (bldy > 16u) bldy = 16u;
    if ((dispcnt & 0x1000u) && g_ws_obj_margin_provider && !g_ws_pillarbox) {
        int left = 0, width = 0;
        const auto* pixels = g_ws_obj_margin_provider(static_cast<int>(y), &left, &width);
        if (pixels && width > 0 && width <= static_cast<int>(GbaPpu::kMaxRenderWidth) &&
            left >= -static_cast<int>(GbaPpu::kMaxRenderWidth) &&
            left <= static_cast<int>(GbaPpu::kMaxRenderWidth)) {
            for (int i = 0; i < width; ++i) {
                const int hx = left + i, x = hx + static_cast<int>(ox);
                if ((native_row && hx >= 0 && hx < 240) || x < 0 || x >= static_cast<int>(out_w)) continue;
                const auto& pixel = pixels[i];
                // Authored world margins are independent of native HUD/window
                // rectangles, just like the regular-BG providers above. A
                // game's WINOUT often disables OBJ beyond the stock screen.
                if ((pixel.color & 0x8000) || pixel.priority > 3 ||
                    (!layer_enabled(x, 4) && (authoritative_windows || !g_ws_authored_margin_layers))) continue;
                submit(x, pixel.color, pixel.priority * 256 + (pixel.order & 127), 4,
                       blend_enabled(x) && (first_targets & (1u << 4)) != 0,
                       (second_targets & (1u << 4)) != 0, pixel.semi_transparent);
            }
        }
    }
    GBA_RENDER_PHASE_MARK(profile, WideOutput);
    for (uint32_t x = 0; x < out_w; ++x) {
        uint16_t ui_color = 0;
        if (g_ws_ui_pixel_provider &&
            g_ws_ui_pixel_provider(static_cast<int>(x) - static_cast<int>(ox), y, &ui_color)) {
            if (native_equivalent) *native_equivalent=false;
            submit(x, ui_color & 0x7FFFu, -1, 0, false, false);
        }
        uint8_t* dst = row + x * 3;
        // OBJ-only presentations (notably the real GBA BIOS logo) author the
        // whole backdrop through palette entry 0. There is no regular-BG
        // alias to protect in the margins, so preserve that authentic color
        // instead of replacing it with policy black; OBJ remains centered.
        const bool palette_backdrop_only = (dispcnt & 0x0F00u) == 0u;
        // Pillarbox policy: black out the margin columns on non-overworld
        // screens so menus/battles are letterboxed, not garbled.
        const bool left_margin = x < ox;
        const bool right_margin = x >= ox + 240u;
        if ((black_nonuniform_window_margins &&
             (left_margin || right_margin)) ||
            (!palette_backdrop_only &&
             ((g_ws_pillarbox && (left_margin || right_margin)) ||
              (g_ws_pillarbox_left && left_margin) ||
              (g_ws_pillarbox_right && right_margin)))) {
            dst[0] = dst[1] = dst[2] = 0;
            if (hd) hd->black_column(x);
            continue;
        }
        // Alpha blend top (1st target) with the layer below (2nd target). Per
        // GBATEK this occurs when effect==1 OR top is a semi-transparent OBJ
        // (mode 1 forces alpha regardless of BLDCNT). NOT gated on EVA!=0:
        // EVA=0/EVB=16 is a valid blend (1st target fully fades into the 2nd) â€”
        // the Oak-intro character fade endpoint that previously snapped back to
        // opaque, leaving body/feet (BG2 + semi-transparent OBJ) out of sync.
        const blend::Op op = blend::select(effect, top[x].target1, top[x].semi,
                                           second[x].valid && second[x].target2);
        if (op == blend::Op::Alpha) {
            const uint16_t blended = blend_alpha_gba555(
                top[x].color, second[x].color,
                bldalpha & 0x1Fu, (bldalpha >> 8) & 0x1Fu);
            to_rgb888(blended, dst);
        } else if (op != blend::Op::None && bldy != 0u) {
            const uint16_t adjusted = op == blend::Op::Brighten
                ? brighten_gba555(top[x].color, bldy)
                : darken_gba555(top[x].color, bldy);
            to_rgb888(adjusted, dst);
        } else {
#if defined(GBARECOMP_SCANLINE_HLE)
            to_rgb888(top[x].color, dst);
#else
            dst[0] = top[x].rgb[0];
            dst[1] = top[x].rgb[1];
            dst[2] = top[x].rgb[2];
#endif
        }
    }
    GBA_RENDER_PHASE_STOP(profile);
    if (hd) hd->resolve();
}

void render_scanline_wide(uint8_t* rgb, int y, uint16_t dispcnt,
                          const uint8_t* io, const uint8_t* vram,
                          const uint8_t* oam, const uint8_t* pal,
                          uint32_t out_w, uint32_t ox, uint32_t oy = 0,
                          GbaHighResolutionFrame* hd = nullptr,
                          bool* native_equivalent = nullptr,
                          GbaPpu::LayerTapTarget* taps = nullptr) {
#if !defined(GBARECOMP_SCANLINE_UNORDERED_REFERENCE)  // the ordered-corpus oracle's reference build only
    const bool no_bg_callbacks = !g_ws_tilemap_provider && !g_ws_bg_x_provider && !g_ws_bg_xy_provider;
    if (!taps && !hd && (no_bg_callbacks || read_only_wide_bg.matches()) &&
        !foreign_presentation_internal::background() &&
        !foreign_presentation_internal::obj_focus() &&
        !foreign_presentation_internal::screen_overlay()) {
#if defined(GBARECOMP_ORDERED_DRAW_TEST_COVERAGE)
        ++ordered_wide_draw_test_rows;
#endif
        render_scanline_wide_impl<true>(rgb,y,dispcnt,io,vram,oam,pal,out_w,ox,oy,hd,native_equivalent);
        return;
    }
#endif
    render_scanline_wide_impl<false>(rgb,y,dispcnt,io,vram,oam,pal,out_w,ox,oy,hd,native_equivalent,taps);
}


}  // namespace

bool render_ui_layers(const GbaUiLayerJob& job, const GbaUiLayerOutput& output) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    return render_native_ui_layers(job, output);
#else
    constexpr unsigned width = 240, height = 160, pixels = width * height;
    if (job.io.size() < 0x60 || job.vram.size() != 0x18000 ||
        job.oam.size() != 1024 || job.palette.size() != 1024 ||
        !job.io.data() || !job.vram.data() || !job.oam.data() || !job.palette.data() ||
        job.regions.size() > 32 || output.ui_rgb.size() < pixels * 3 ||
        output.world_rgb.size() < pixels * 3 || output.bg0_opaque.size() < pixels ||
        (job.world_hidden_layers & ~0x1fu) ||
        (load_u16_le(job.io.data()) & 0x87u) ||
        (load_u16_le(job.io.data() + 8) & 0xc080u) ||
        foreign_presentation_internal::background() ||
        foreign_presentation_internal::obj_focus() ||
        foreign_presentation_internal::screen_overlay()) return false;
    if (job.world_obj_window) for (unsigned object = 0; object < 128; ++object) {
        const auto attr0 = load_u16_le(job.oam.data() + object * 8);
        if (job.world_disable[object] && !(attr0 & 0x200) && ((attr0 >> 10) & 3) == 2)
            return false;
    }
    for (const auto& r : job.regions)
        if (r.width < 0 || r.height < 0 || r.width > int(width) || r.height > int(height)) return false;
    // No live pointers or partial output survive a publication. Each row's
    // candidate stacks are prepared once from this immutable input and shared
    // by both consumers. Rows outside the region union are skipped; window
    // and object preparation retain the original snapshot semantics.
    for (unsigned y = 0; y < height; ++y) {
        std::array<bool, width> needed{};
        bool active = false;
        for (const auto& r : job.regions) {
            if (int64_t(y) < r.y || int64_t(y) >= int64_t(r.y) + r.height) continue;
            const int begin = int(std::clamp<int64_t>(r.x, 0, width));
            const int end = int(std::clamp<int64_t>(int64_t(r.x) + r.width, 0, width));
            for (int x = begin; x < end; ++x) { needed[x] = true; active = true; }
        }
        if (!active) continue;
        render_scanline_impl<false, true, true>(output.ui_rgb.data(), y,
            load_u16_le(job.io.data()), job.io.data(), job.vram.data(),
            job.oam.data(), job.palette.data(), width, height, &job, &output, &needed);
    }
    return true;
#endif
}

#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
namespace {
// Rows captured together, at one moment. For each background: how many of the
// next rows keep the samples of the last one.
struct NativeCaptureBatch { std::array<int,4> rows{}; };

// Capture presentation policy, never decoded guest texels or composition.
GbaNativeDrawFrame::RowPolicy capture_native_policy(
    const GbaNativeDrawFrame::Geometry& geometry, int y, uint16_t dispcnt,
    const uint8_t* io, const uint8_t* oam, HighResolutionAffineProvider hd_provider,
    const GbaNativeDrawFrame::Line* previous = nullptr, NativeCaptureBatch* batch = nullptr) {
    using Frame=GbaNativeDrawFrame;
    Frame::RowPolicy row;
    const bool wide=geometry.expanded(),native_row=y>=0 && y<160;
    row.native_left=geometry.left;
    if(wide && g_ws_native_view_left>=0)row.native_left=std::min(unsigned(g_ws_native_view_left),geometry.width-240);
    row.authoritative_windows=wide && g_ws_window_x_provider && geometry.width!=240;
    row.has_tilemap_provider=wide && g_ws_tilemap_provider;
    row.authored_margin_layers=wide && g_ws_authored_margin_layers;
    row.native_obj_clip=wide && g_ws_obj_native_clip;
    row.pillarbox=wide && g_ws_pillarbox;
    row.pillarbox_left=wide && g_ws_pillarbox_left;
    row.pillarbox_right=wide && g_ws_pillarbox_right;
    row.black_row=!native_row && (!row.authored_margin_layers || !row.has_tilemap_provider || row.pillarbox);
    if(row.black_row || (dispcnt&0x80))return row;
    const unsigned mode=dispcnt&7;
    const auto* foreign=foreign_presentation_internal::background();
    const auto* focus=foreign_presentation_internal::obj_focus();
    const auto* overlay=foreign_presentation_internal::screen_overlay();
    row.foreign_background=foreign!=nullptr;
    if(foreign && native_row) {
        row.foreign_pixels.resize(geometry.width);
        for(unsigned x=0;x<geometry.width;++x) {
            const int hx=int(x)-int(row.native_left);
            if(hx>=0 && hx<240)row.foreign_pixels[x]=foreign[y*240+hx];
        }
    }
    if(row.authoritative_windows) {
        row.windows.resize(geometry.width);
        for(unsigned x=0;x<geometry.width;++x) {
            const int hx=int(x)-int(row.native_left);
            auto& w=row.windows[x];w.rectangle_x=w.object_x=hx;
            int mapped=hx;
            if(g_ws_window_x_provider(hx,y,&mapped)==1)w.rectangle_x=mapped;
            mapped=hx;
            if(g_ws_obj_window_x_provider && g_ws_obj_window_x_provider(hx,y,&mapped)==1)w.object_x=mapped;
        }
    }
    // The line above, when it was drawn from the same settings.
    const bool follows=previous && previous->native_y+1==y && previous->dispcnt==dispcnt &&
        (previous->native_y>=0 && previous->native_y<160)==native_row;
    for(unsigned bg=0;bg<4;++bg) {
        const bool text=mode==0 || (mode==1 && bg<2);
        if(!text || !(dispcnt&(0x100u<<bg)) || (!wide && !foreign))continue;
        constexpr int unlimited=INT_MAX/2;
        const bool below=follows && previous->policy.backgrounds[bg].size()==geometry.width;
        if(batch && batch->rows[bg]>0 && below) {
            --batch->rows[bg];row.backgrounds[bg]=previous->policy.backgrounds[bg];continue;
        }
        static thread_local std::vector<Frame::BackgroundSample> samples;
        samples.resize(geometry.width);
        const unsigned cnt=load_u16_le(io+8+bg*2),map_w=(cnt&0x4000)?512:256,map_h=(cnt&0x8000)?512:256;
        const unsigned hofs=load_u16_le(io+0x10+bg*4)&511,vofs=load_u16_le(io+0x12+bg*4)&511;
        const bool xy=wide && g_ws_bg_xy_provider && (g_ws_bg_xy_provider_layers&(1u<<bg));
        const bool remap_x=wide && g_ws_bg_x_provider && (g_ws_bg_x_provider_layers&(1u<<bg));
        int held=unlimited;
        for(unsigned x=0;x<geometry.width;) {
            const int hx=int(x)-int(row.native_left);
            // One hook answer covers columns x rows; never across a native edge.
            int columns=1,rows=1;
            const bool plain=native_row && hx>=0 && hx<240 && !xy && !remap_x;
            if(!foreign) {
                if(plain)columns=rows=unlimited;
                else if(!g_ws_bg_span_provider || g_ws_bg_span_provider(int(bg),hx,y,&columns,&rows)!=1 ||
                    columns<1 || rows<1)columns=rows=1;
                columns=std::min(columns,int(geometry.width-x));
                if(hx<0)columns=std::min(columns,-hx);
                else if(hx<240)columns=std::min(columns,240-hx);
            }
            Frame::BackgroundSample b;b.x=hx;b.y=y;
            if(row.authored_margin_layers && !row.authoritative_windows && (!native_row || hx<0 || hx>=240))b.flags|=Frame::BgAuthoredMargin;
            bool suppressed=false;
            if(xy) {
                int sx=hx,sy=y;const int action=g_ws_bg_xy_provider(bg,hx,y,&sx,&sy);
                if(action<0){b.flags|=Frame::BgSuppress;suppressed=true;}
                if(action>0){b.x=sx;b.y=sy;b.flags|=Frame::BgRemapped|Frame::BgXYRemapped;}
            }
            if(!suppressed && !(b.flags&Frame::BgRemapped) && remap_x) {
                int sx=hx;const int action=g_ws_bg_x_provider(bg,int(x),y,&sx);
                if(action<0){b.flags|=Frame::BgSuppress;suppressed=true;}
                if(action>0){b.x=sx;b.flags|=Frame::BgRemapped;}
            }
            if(!suppressed && row.has_tilemap_provider && (b.x<0 || b.x>=240 || b.y<0 || b.y>=160)) {
                uint16_t entry=0;const int action=g_ws_tilemap_provider(bg,b.x,b.y,&entry);
                if(action==kWsTilemapReplace){b.tile_entry=entry;b.flags|=Frame::BgTileOverride;}
                else if(action!=kWsTilemapKeepWrapped)b.flags|=Frame::BgSuppress;
            }
            if(!suppressed && foreign && hx>=0 && hx<240 && native_row && foreign_hud_bg_map_contains(focus,bg,
                ((unsigned(b.x)+hofs)&(map_w-1))/8,((unsigned(b.y)+vofs)&(map_h-1))/8,unsigned(hx),unsigned(y)))b.flags|=Frame::BgForeignHud;
            // A moved sample never repeats, whatever the promise said.
            if(b.flags&Frame::BgRemapped)columns=rows=1;
            if(!(b.flags&Frame::BgXYRemapped)){b.y=0;b.flags|=Frame::BgRowY;}
            held=std::min(held,rows);
            for(int i=0;i<columns;++i,++b.x)samples[x+unsigned(i)]=b;
            x+=unsigned(columns);
        }
        if(batch)batch->rows[bg]=held-1;
        static_assert(sizeof(Frame::BackgroundSample)==16);
        if(below && !std::memcmp(previous->policy.backgrounds[bg].data(),samples.data(),samples.size()*sizeof(samples[0])))
            row.backgrounds[bg]=previous->policy.backgrounds[bg];
        else row.backgrounds[bg]=Frame::BackgroundRow(samples);
    }
    if(wide && g_ws_obj_world_bounds_provider) {
        int left=0,right=0;
        if(g_ws_obj_world_bounds_provider(y,&left,&right)) {
            row.world_bounds=true;row.world_left=left;row.world_right=right;
        }
    }
    for(unsigned index=0;index<128;++index) {
        const auto* e=oam+index*8;const unsigned a0=load_u16_le(e),a1=load_u16_le(e+2),a2=load_u16_le(e+4);
        const bool affine=a0&0x100;const unsigned shape=a0>>14,size=a1>>14;
        if(shape>=3 || (!affine && (a0&0x200)) || ((a0>>10)&3)>=2)continue;
        auto& object=row.objects[index];object.captured=true;
        const int raw_x=a1&511;int sx=(raw_x&256)?raw_x-512:raw_x,sy=a0&255;
        if(sy>=160)sy-=256;
        object.authored_y=wide && g_ws_obj_attr_y_provider && g_ws_obj_attr_y_provider(index,a0,a1,a2,&sy);
        if(!native_row && !object.authored_y){object.enabled=false;continue;}
        if(wide) {
            int mapped=raw_x;
            const int placed=g_ws_obj_attr_x_provider ? g_ws_obj_attr_x_provider(index,a0,a1,a2,&mapped) : 0;
            object.screen_space=placed==kWsObjScreenSpace;
            if(placed || (g_ws_obj_x_provider && g_ws_obj_x_provider(raw_x,&mapped)))sx=mapped;
            object.repeat_native_x=g_ws_obj_x_period_provider && g_ws_obj_x_period_provider(index,a0,a1,a2)==240;
        }
        const int w=kSpriteWH[shape][size][0],h=kSpriteWH[shape][size][1];
        const auto transform=apply_foreign_obj_focus(&sx,&sy,w*(affine && (a0&0x200)?2:1),h*(affine && (a0&0x200)?2:1),a2&1023,!affine,index);
        object.enabled=transform.action!=ForeignObjFocusAction::kSuppress;
        object.x=sx;object.y=sy;object.scale_q8=uint16_t(transform.scale_q8_8);
        if(wide && g_ws_obj_scale_provider) {
            unsigned scale=g_ws_obj_scale_provider(index);
            if(scale) object.scale_q8=uint16_t(scale);
        }
    }
    if(wide && (dispcnt&0x1000) && g_ws_obj_margin_provider && !row.pillarbox) {
        int left=0,count=0;const auto* pixels=g_ws_obj_margin_provider(y,&left,&count);
        if(pixels && count>0 && count<=int(GbaPpu::kMaxRenderWidth)) {
            row.margin_objects.resize(geometry.width);const unsigned bld=load_u16_le(io+0x50);
            for(int i=0;i<count;++i) {
                const int x=int(row.native_left)+left+i,hx=x-int(row.native_left);
                if(x<0 || x>=int(geometry.width) || (native_row && hx>=0 && hx<240) || (pixels[i].color&0x8000))continue;
                // target1 names the BLDCNT OBJ 1st-target bit; the compositor
                // applies the window effect flag of the output column.
                row.margin_objects[x]={pixels[i].color,int(pixels[i].priority)*256+(pixels[i].order&127),4,true,
                    (bld&0x10)!=0,(bld&0x1000)!=0,row.authored_margin_layers&&!row.authoritative_windows,
                    pixels[i].semi_transparent!=0};
            }
        }
    }
    if(wide && g_ws_ui_pixel_provider) {
        row.ui.resize(geometry.width);
        for(unsigned x=0;x<geometry.width;++x) {
            uint16_t color=0;
            if(g_ws_ui_pixel_provider(int(x)-int(row.native_left),y,&color))row.ui[x]={uint16_t(color&0x7fff),-1,0,true,false,false,true};
        }
    }
    if(!foreign && valid_foreign_screen_overlay(overlay) && y>=overlay->y && y<int(overlay->y)+overlay->height) {
        row.overlay.resize(geometry.width);
        for(unsigned ix=0;ix<overlay->width;++ix) {
            const int x=int(row.native_left)+overlay->x+int(ix);const auto source=size_t(y-overlay->y)*overlay->stride+ix;
            if(x>=0 && x<int(geometry.width) && overlay->alpha_q4[source]<=16)row.overlay[x]={overlay->pixels[source],overlay->alpha_q4[source]};
        }
    }
    if(native_row && !foreign && !valid_foreign_screen_overlay(overlay))for(unsigned i=0;i<2;++i) {
        const unsigned bg=i+2,param=0x20+i*0x10;
        if(!(dispcnt&(0x100u<<bg)) || !(mode==2 || (mode==1 && bg==2)))continue;
        auto& a=row.affine[i];a.high_resolution=geometry.scale>1 && hd_provider && hd_provider(bg,y);
        a.filter=g_ws_affine_filter_enabled && wide && g_ws_affine_filter_provider && g_ws_affine_filter_provider(bg,y);
        a.high_resolution_filter=a.high_resolution && g_ws_affine_filter_enabled;
        a.pa=read_s16(io,param);a.pc=read_s16(io,param+4);a.dx=read_s16(io,param+2);a.dv=read_s16(io,param+6);
        a.x=read_s28_ref(io,param+8)+y*a.dx;a.v=read_s28_ref(io,param+12)+y*a.dv;
        if(a.high_resolution && previous && previous->native_y+1==y && previous->policy.affine[i].high_resolution &&
            load_u16_le(previous->io.data()+8+bg*2)==load_u16_le(io+8+bg*2)) {
            const auto& old=previous->policy.affine[i];a.dx=int32_t(uint32_t(a.x-old.x)<<4)>>4;a.dv=int32_t(uint32_t(a.v-old.v)<<4)>>4;
            a.dpa=a.pa-old.pa;a.dpc=a.pc-old.pc;
        }
    }
    return row;
}
}
#endif

#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
std::shared_ptr<const GbaNativeDrawFrame> GbaPpu::native_snapshot(uint16_t dispcnt,
        const uint8_t* io, const uint8_t* vram, const uint8_t* oam, const uint8_t* pal) const {
    GbaNativeDrawBuilder builder;
    const GbaNativeDrawFrame::Geometry geometry{render_width(),render_height(),extra_left_,extra_top_,internal_resolution()};
    builder.configure(geometry);
    GbaDrawMemory memory;
    NativeCaptureBatch batch;
    for(int y=-int(extra_top_);y<int(kScreenHeight+extra_bottom_);++y) {
        const auto* previous=builder.lines().empty()?nullptr:&builder.lines().back();
        auto policy=capture_native_policy(geometry,y,dispcnt,io,oam,high_resolution_provider_,previous,&batch);
        if(!builder.capture_row(y,dispcnt,{io,0x60},{oam,1024},{pal,1024},
            {vram,GbaDrawMemory::kVramBytes},memory,std::move(policy)))
            throw std::logic_error("native snapshot capture failed");
    }
    const auto frame=builder.finish();
    if(!frame)throw std::logic_error("native snapshot incomplete");
    return frame;
}
#endif

void GbaPpu::render(uint8_t* rgb,
                    uint16_t dispcnt,
                    const uint8_t* io,
                    const uint8_t* vram,
                    const uint8_t* oam,
                    const uint8_t* pal) const {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    const auto frame=native_snapshot(dispcnt,io,vram,oam,pal);
    const auto pixels=read_native_pixels(frame);
    std::copy(pixels.begin(),pixels.end(),rgb);
    return;
#else
    if (!view_expanded()) {
        // Faithful path â€” literally unchanged from before view expansion existed.
        for (uint32_t y = 0; y < kScreenHeight; ++y) {
            render_scanline_internal(rgb, y, dispcnt, io, vram, oam, pal,
                                     kScreenWidth, kScreenHeight);
        }
        return;
    }
    const uint32_t ow = render_width();
    for (int y = -static_cast<int>(extra_top_); y < static_cast<int>(kScreenHeight + extra_bottom_); ++y) {
        render_scanline_wide(rgb, y, dispcnt, io, vram, oam, pal, ow, extra_left_, extra_top_);
    }
#endif
}

#if 0
    (void)oam;  // referenced below
    // Start with backdrop (palette entry 0) for every pixel. Backdrop
    // is the BG palette index 0, at PAL[0..1].
    uint16_t backdrop = load_u16_le(&pal[0]);
    uint8_t bd_rgb[3];
    to_rgb888(backdrop, bd_rgb);
    for (uint32_t y = 0; y < kScreenHeight; ++y) {
        for (uint32_t x = 0; x < kScreenWidth; ++x) {
            uint8_t* p = rgb + (y * kScreenWidth + x) * 3;
            p[0] = bd_rgb[0]; p[1] = bd_rgb[1]; p[2] = bd_rgb[2];
        }
    }

    // Forced blank (DISPCNT bit 7): output all-white per hardware.
    if (dispcnt & 0x0080u) {
        std::memset(rgb, 0xFF, kFramebufferBytes);
        return;
    }

    // Render background layers BEFORE OBJ so sprites composite on top.
    // Phase 2.5 scope: BG3 affine for BG mode 2 (GBA BIOS Nintendo
    // logo intro uses this). Other BG configurations land later.
    uint32_t bg_mode = dispcnt & 0x07u;
    bool bg3_enabled = (dispcnt & 0x0800u) != 0;
    if (bg3_enabled && (bg_mode == 1 || bg_mode == 2)) {
        // BG3 controls: BG3CNT at 0x0E, params at 0x30..0x3F.
        render_affine_bg(rgb, io, vram, pal,
                         0x0E, 0x30,
                         kScreenWidth, kScreenHeight);
    }

    // OBJ disabled?
    bool obj_enabled = (dispcnt & 0x1000u) != 0;
    if (!obj_enabled) return;

    // OBJ tile data starts at VRAM 0x10000 in tile modes (0/1/2) and
    // at VRAM 0x14000 in bitmap modes (3/4/5).
    uint32_t obj_tile_base = (bg_mode >= 3) ? 0x14000u : 0x10000u;
    bool obj_1d_mapping = (dispcnt & 0x0040u) != 0;

    // OBJ palette starts at PAL[0x200..0x3FF].
    const uint8_t* obj_pal = pal + 0x200;

    // Walk 128 OAM entries in priority-table order. For Phase 2.4 we
    // ignore priority bits and just back-to-front-draw so higher
    // OAM indices appear on top â€” close enough for the BIOS intro.
    for (int idx = 127; idx >= 0; --idx) {
        const uint8_t* entry = oam + idx * 8;
        uint16_t attr0 = load_u16_le(&entry[0]);
        uint16_t attr1 = load_u16_le(&entry[2]);
        uint16_t attr2 = load_u16_le(&entry[4]);

        bool rot_scale = (attr0 & 0x0100u) != 0;
        bool disable_or_double = (attr0 & 0x0200u) != 0;
        // For non-affine sprites bit 9 is the disable bit; for affine
        // sprites it's the double-size flag (handled in the affine
        // pass). Skip disabled non-affine sprites so the BIOS intro
        // screen blanks correctly once the BIOS clears the wordmark
        // by setting these bits.
        if (!rot_scale && disable_or_double) continue;

        // OBJ Mode (attr0 bits 10-11) per GBATEK Â§ "GBA OBJs â€” OAM
        // Attribute 0":
        //   0 = Normal  (visible pixel)
        //   1 = Semi-Transparent (alpha-blend with BLDALPHA)
        //   2 = OBJ Window (the sprite's opaque pixels define a
        //       window region; sprite itself is NOT drawn)
        //   3 = Prohibited
        // Without this check the BIOS intro's OBJ-Window stencil
        // sprites leak into the visible frame as garbage pink pixels.
        uint32_t obj_mode = (attr0 >> 10) & 0x3u;
        if (obj_mode == 2) continue;            // window stencil â€” invisible
        if (obj_mode == 3) continue;            // prohibited
        // Semi-transparent (mode 1) renders as normal for now; proper
        // alpha blending lands when we wire BLDCNT / BLDALPHA.

        uint32_t shape = (attr0 >> 14) & 0x3u;
        if (shape >= 3) continue;
        uint32_t size  = (attr1 >> 14) & 0x3u;
        int sw = kSpriteWH[shape][size][0];
        int sh = kSpriteWH[shape][size][1];

        int sy = static_cast<int>(attr0 & 0xFFu);
        int sx = static_cast<int>(attr1 & 0x1FFu);
        // Y wraps at 256 (GBATEK).
        if (sy >= 160) sy -= 256;
        // X is 9 bits signed.
        if (sx & 0x100) sx -= 0x200;

        bool color256 = (attr0 & 0x2000u) != 0;
        uint32_t tile_num = attr2 & 0x3FFu;
        uint32_t palette_bank = (attr2 >> 12) & 0xFu;

        // For 1D mapping each row of tiles is contiguous in VRAM.
        // For 2D mapping each row of OBJ tiles is 32 tiles wide.
        int tiles_w = sw / 8;
        int tiles_h = sh / 8;

        // Texel sampler shared by affine + non-affine paths. Returns
        // false on transparent / out-of-VRAM, otherwise writes the
        // RGB888 pixel at (screen_x, screen_y).
        auto sample_and_emit = [&](int tex_x, int tex_y,
                                   int screen_x, int screen_y) {
            int tile_x_in_sprite = tex_x >> 3;
            int tile_y_in_sprite = tex_y >> 3;
            int px_in_tile       = tex_x & 7;
            int py_in_tile       = tex_y & 7;

            uint32_t this_tile;
            if (obj_1d_mapping) {
                this_tile = tile_num + (tile_y_in_sprite * tiles_w + tile_x_in_sprite) *
                                            (color256 ? 2u : 1u);
            } else {
                this_tile = tile_num + (tile_y_in_sprite * 32u) +
                            tile_x_in_sprite * (color256 ? 2u : 1u);
            }
            uint32_t tile_off = obj_tile_base + this_tile * 32u;

            uint8_t pal_index;
            if (color256) {
                uint32_t off = tile_off + py_in_tile * 8 + px_in_tile;
                if (off + 1 > 96u * 1024u) return;
                pal_index = vram[off];
                if (pal_index == 0) return;  // transparent
            } else {
                uint32_t off = tile_off + py_in_tile * 4 + (px_in_tile / 2);
                if (off + 1 > 96u * 1024u) return;
                uint8_t b = vram[off];
                pal_index = (px_in_tile & 1) ? (b >> 4) : (b & 0x0F);
                if (pal_index == 0) return;  // transparent
                pal_index = static_cast<uint8_t>(pal_index | (palette_bank << 4));
            }

            uint16_t color = load_u16_le(&obj_pal[pal_index * 2]);
            uint8_t* dst = rgb + (screen_y * kScreenWidth + screen_x) * 3;
            to_rgb888(color, dst);
        };

        if (rot_scale) {
            // Affine sprite. Bounding box is 2x the sprite size when
            // the double-size flag is set, otherwise = sprite size.
            int bw = disable_or_double ? sw * 2 : sw;
            int bh = disable_or_double ? sh * 2 : sh;

            int affine_group = (attr1 >> 9) & 0x1Fu;
            const uint8_t* ag = oam + affine_group * 0x20u;
            // PA/PB/PC/PD live at offsets 0x06, 0x0E, 0x16, 0x1E within
            // the 32-byte affine block (the other bytes belong to OBJ
            // attr0/1/2 entries that share the same 8-byte slots).
            int32_t pa = read_s16(ag, 0x06);
            int32_t pb = read_s16(ag, 0x0E);
            int32_t pc = read_s16(ag, 0x16);
            int32_t pd = read_s16(ag, 0x1E);

            int half_bw = bw >> 1;
            int half_bh = bh >> 1;
            int half_sw = sw >> 1;
            int half_sh = sh >> 1;

            for (int j = 0; j < bh; ++j) {
                int screen_y = sy + j;
                if (screen_y < 0 || screen_y >= static_cast<int>(kScreenHeight)) continue;
                int dy = j - half_bh;
                for (int i = 0; i < bw; ++i) {
                    int screen_x = sx + i;
                    if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) continue;
                    int dx = i - half_bw;

                    // (tex_x, tex_y) = matrix * (dx, dy) + sprite_center.
                    int tex_x = ((pa * dx + pb * dy) >> 8) + half_sw;
                    int tex_y = ((pc * dx + pd * dy) >> 8) + half_sh;
                    if (tex_x < 0 || tex_x >= sw) continue;
                    if (tex_y < 0 || tex_y >= sh) continue;

                    sample_and_emit(tex_x, tex_y, screen_x, screen_y);
                }
            }
            continue;
        }

        // Non-affine sprite from here on.
        bool hflip = (attr1 & 0x1000u) != 0;
        bool vflip = (attr1 & 0x2000u) != 0;

        for (int ty = 0; ty < tiles_h; ++ty) {
            for (int tx = 0; tx < tiles_w; ++tx) {
                // Compute the source tile index, taking flips into
                // account (flipping the tile *layout* on top of
                // per-pixel flip).
                int src_tx = hflip ? (tiles_w - 1 - tx) : tx;
                int src_ty = vflip ? (tiles_h - 1 - ty) : ty;

                uint32_t this_tile;
                if (obj_1d_mapping) {
                    this_tile = tile_num + (src_ty * tiles_w + src_tx) *
                                                (color256 ? 2 : 1);
                } else {
                    // 2D mapping: the OBJ tile area is always 32
                    // *slots* wide regardless of color depth. Each
                    // 4bpp tile occupies 1 slot; each 8bpp tile
                    // occupies 2 horizontally-adjacent slots.
                    // Row stride in slot units is always 32.
                    this_tile = tile_num + (src_ty * 32u) +
                                src_tx * (color256 ? 2u : 1u);
                }
                // OBJ tile numbers are in 32-byte *slot* units
                // regardless of color depth. An 8bpp visible tile
                // (64 bytes) occupies 2 consecutive slots.
                uint32_t tile_off = obj_tile_base + this_tile * 32u;

                // Per-pixel emit.
                for (int py = 0; py < 8; ++py) {
                    int screen_y = sy + ty * 8 + py;
                    if (screen_y < 0 || screen_y >= static_cast<int>(kScreenHeight)) continue;
                    int src_py = vflip ? (7 - py) : py;
                    for (int px = 0; px < 8; ++px) {
                        int screen_x = sx + tx * 8 + px;
                        if (screen_x < 0 || screen_x >= static_cast<int>(kScreenWidth)) continue;
                        int src_px = hflip ? (7 - px) : px;

                        uint8_t pal_index;
                        if (color256) {
                            // 1 byte per pixel.
                            uint32_t off = tile_off + src_py * 8 + src_px;
                            if (off + 1 > 96 * 1024) continue;
                            pal_index = vram[off];
                        } else {
                            // 4bpp: 4 bytes per row, low nibble = even
                            // pixel, high nibble = odd pixel.
                            uint32_t off = tile_off + src_py * 4 + (src_px / 2);
                            if (off + 1 > 96 * 1024) continue;
                            uint8_t b = vram[off];
                            pal_index = (src_px & 1) ? (b >> 4) : (b & 0x0F);
                            if (pal_index == 0) continue;  // transparent
                            pal_index |= (palette_bank << 4);
                        }
                        if (color256 && pal_index == 0) continue;

                        uint16_t color = load_u16_le(&obj_pal[pal_index * 2]);
                        uint8_t* dst = rgb +
                            (screen_y * kScreenWidth + screen_x) * 3;
                        to_rgb888(color, dst);
                    }
                }
            }
        }
    }
}

#endif

void GbaPpu::render_scanline(uint32_t y,
                             uint16_t dispcnt,
                             const uint8_t* io,
                             const uint8_t* vram,
                             const uint8_t* oam,
                             const uint8_t* pal
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
                             , GbaDrawMemory* draw_memory
#endif
                             ) {
    if (high_resolution_) {
        high_resolution_->configure(render_width(), render_height());
        if (y == 0) high_resolution_->begin_frame();
    }
    if (presentation_) presentation_->scanline(*this, y, dispcnt, io, vram, oam, pal);
    // BG2/BG3 affine coordinates are backed by hidden current-reference
    // registers. With constant PB/PD, ref + y*delta is equivalent. Mario Kart
    // HBlank-DMAs PA/PB/PC/PD/X/Y for every road scanline, however: each X/Y
    // write reloads the hidden reference and must be used directly rather than
    // multiplied by the absolute screen Y. Track the hardware accumulator and
    // rewrite a local IO image so the established compositor receives the
    // effective reference for this line through its ref + y*delta interface.
    std::array<uint8_t, 0x60> affine_io{};
    std::memcpy(affine_io.data(), io, affine_io.size());
    for (unsigned index = 0; index < affine_line_.size(); ++index) {
        AffineLineState& state = affine_line_[index];
        const uint32_t base = index == 0 ? 0x20u : 0x30u;
        const int32_t external_x = read_s28_ref(io, base + 0x08u);
        const int32_t external_y = read_s28_ref(io, base + 0x0Cu);
        if (y == 0 || !state.valid_x || state.reload_x) {
            state.x = external_x;
            state.valid_x = true;
        }
        if (y == 0 || !state.valid_y || state.reload_y) {
            state.y = external_y;
            state.valid_y = true;
        }
        state.reload_x = false;
        state.reload_y = false;

        const int32_t pb = read_s16(io, base + 0x02u);
        const int32_t pd = read_s16(io, base + 0x06u);
        write_s28_ref(affine_io.data(), base + 0x08u,
                      state.x - static_cast<int32_t>(y) * pb);
        write_s28_ref(affine_io.data(), base + 0x0Cu,
                      state.y - static_cast<int32_t>(y) * pd);
        state.x += pb;
        state.y += pd;
    }

    if (!rasterization_enabled_) return;
    LayerTapTarget* active_taps = nullptr;
    if (layer_tap_ && layer_tap_->width == render_width() && layer_tap_->height == render_height() &&
        layer_tap_->work_layers[0]) {
        active_taps = layer_tap_;
        if (y == 0) {
            const size_t n = static_cast<size_t>(active_taps->width) * active_taps->height;
            for (int i = 0; i < 5; ++i) {
                if (active_taps->work_layers[i]) {
                    std::memset(active_taps->work_layers[i], 0, n * sizeof(uint32_t));
                }
            }
        }
        if (y == 0 || y == 80) {
            active_taps->work_dispcnt = dispcnt;
            for (int bg = 0; bg < 4; ++bg) {
                active_taps->work_bgcnt[bg] = load_u16_le(io + 0x08u + static_cast<size_t>(bg) * 2u);
                active_taps->work_hofs[bg] =
                    static_cast<int16_t>(load_u16_le(io + 0x10u + static_cast<size_t>(bg) * 4u) & 0x01FFu);
                active_taps->work_vofs[bg] =
                    static_cast<int16_t>(load_u16_le(io + 0x12u + static_cast<size_t>(bg) * 4u) & 0x01FFu);
            }
        }
        if (y == kLinesVisible - 1u) {
            std::memcpy(active_taps->work_io, io, 0x60u);
            std::memcpy(active_taps->work_oam, oam, 1024u);
            std::memcpy(active_taps->work_pal, pal, 1024u);
            std::memcpy(active_taps->work_obj_vram, vram + 0x10000u, 32768u);
        }
    }
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (!native_draw_enabled_) throw std::logic_error("native renderer disabled in native build");
    const GbaNativeDrawFrame::Geometry geometry{render_width(),render_height(),extra_left_,extra_top_,internal_resolution()};
    if(y==0 || native_builder_.lines().empty()) {
        native_builder_.configure(geometry);
    }
    // Mirrors and direct snapshot callers have no bus journal. Compare their
    // owned local journal instead; this is still capture, never LLE rendering.
    auto& memory=draw_memory?*draw_memory:native_local_memory_;
    if(!draw_memory)memory.mark(0,GbaDrawMemory::kVramBytes);
    auto capture=[&](int sy,const uint8_t* registers,NativeCaptureBatch* batch=nullptr) {
        const auto* previous=native_builder_.lines().empty()?nullptr:&native_builder_.lines().back();
        auto policy=capture_native_policy(geometry,sy,dispcnt,registers,oam,high_resolution_provider_,previous,batch);
        if(!native_builder_.capture_row(sy,dispcnt,{registers,0x60},{oam,1024},{pal,1024},
            {vram,GbaDrawMemory::kVramBytes},memory,std::move(policy)))
            throw std::logic_error("native raster publication failed");
    };
    NativeCaptureBatch margins;
    if(y==0)for(int sy=-int(extra_top_);sy<int(kScreenHeight+extra_bottom_);++sy)
        if(sy<0 || sy>=int(kScreenHeight))capture(sy,io,&margins);
    capture(int(y),affine_io.data());
    ++native_draw_rows_;
    if (active_taps) {
        if (!view_expanded()) {
            render_scanline_internal(work_fb_.data(), y, dispcnt, affine_io.data(), vram, oam, pal,
                                     kScreenWidth, kScreenHeight, active_taps);
        } else {
            if (y == 0 && (extra_top_ || extra_bottom_)) {
                for (int sy = -static_cast<int>(extra_top_); sy < static_cast<int>(kScreenHeight + extra_bottom_); ++sy) {
                    if (sy >= 0 && sy < static_cast<int>(kScreenHeight)) continue;
                    render_scanline_wide(work_fb_.data(), sy, dispcnt, io, vram, oam, pal,
                                         render_width(), extra_left_, extra_top_, nullptr, nullptr, active_taps);
                }
            }
            render_scanline_wide(work_fb_.data(), y, dispcnt, affine_io.data(), vram, oam, pal,
                                 render_width(), extra_left_, extra_top_, nullptr, nullptr, active_taps);
        }
    }
    return;
#else

    // The enhanced surface consumes only published raster inputs. Its tile
    // stack and history never replace native pixels or advance device time.
    GbaHighResolutionFrame* hd = high_resolution_.get();
    const bool hd_line = hd && hd->begin_line(int(y), extra_left_, extra_top_,
        dispcnt, affine_io.data(), vram, pal,
        foreign_presentation_internal::background() ||
        foreign_presentation_internal::screen_overlay() ? nullptr : high_resolution_provider_,
        g_ws_affine_filter_enabled != 0);
    if (!view_expanded()) {
        // Canonical and enhanced pixels can share preparation when the latter
        // has no presentation-only coordinate/content policy. Their outputs
        // remain different: native samples are unfiltered and never use HD
        // interpolation. Materialize them immediately for snapshots/readers.
        const bool shared=!active_taps && hd_line && hd->deferred_rendering() &&
            !foreign_presentation_internal::background() &&
            !foreign_presentation_internal::obj_focus() &&
            !foreign_presentation_internal::screen_overlay();
        if (shared) {
            bool native_equivalent=false;
            render_scanline_wide(hd->native_scratch(),int(y),dispcnt,
                affine_io.data(),vram,oam,pal,render_width(),0,0,hd,&native_equivalent);
            if (native_equivalent && hd->try_render_native_line(work_fb_.data()+y*kScreenWidth*3,dispcnt)) return;
        }
        render_scanline_internal(work_fb_.data(), y, dispcnt,
                                 affine_io.data(), vram, oam, pal,
                                 kScreenWidth, kScreenHeight, active_taps);
        if (hd_line && !shared) {
            // The expanded compositor may apply optional presentation filters.
            // Keep its native scratch entirely separate from canonical pixels.
            render_scanline_wide(hd->native_scratch(), int(y), dispcnt,
                affine_io.data(), vram, oam, pal, render_width(), 0, 0, hd);
        } else if (hd && !hd_line) hd->upscale_line(y, work_fb_.data() + y * render_width() * 3);
        return;
    }
    // Host-authored extra rows use this frame's published state once, at
    // scanline zero. They never run emulated scanline timing or affine updates.
    if (y == 0 && (extra_top_ || extra_bottom_)) {
        for (int sy = -static_cast<int>(extra_top_); sy < static_cast<int>(kScreenHeight + extra_bottom_); ++sy) {
            if (sy >= 0 && sy < static_cast<int>(kScreenHeight)) continue;
            render_scanline_wide(work_fb_.data(), sy, dispcnt, io, vram, oam, pal,
                                 render_width(), extra_left_, extra_top_, nullptr, nullptr, active_taps);
            if (hd) hd->upscale_line(unsigned(sy + int(extra_top_)),
                work_fb_.data() + size_t(sy + int(extra_top_)) * render_width() * 3);
        }
    }
    render_scanline_wide(work_fb_.data(), y, dispcnt, affine_io.data(),
                         vram, oam, pal, render_width(), extra_left_, extra_top_, hd_line ? hd : nullptr, nullptr, active_taps);
    if (hd && !hd_line) hd->upscale_line(y + extra_top_,
        work_fb_.data() + size_t(y + extra_top_) * render_width() * 3);
#endif
}

void GbaPpu::note_affine_reference_write(unsigned bg, bool y_axis) {
    if (bg < 2 || bg > 3) return;
    AffineLineState& state = affine_line_[bg - 2];
    if (y_axis) state.reload_y = true;
    else state.reload_x = true;
}

void GbaPpu::render_presentation_scanline(const GbaPpu& source, uint32_t y,
                                          uint16_t dispcnt, const uint8_t* io,
                                          const uint8_t* vram, const uint8_t* oam,
                                          const uint8_t* pal) {
    affine_line_ = source.affine_line_;
    render_scanline(y, dispcnt, io, vram, oam, pal);
}

void GbaPpu::latch_framebuffer(uint16_t dispcnt,
                               const uint8_t* io,
                               const uint8_t* vram,
                               const uint8_t* oam,
                               const uint8_t* pal) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    invalidate_native_draw();
    const GbaNativeDrawFrame::Geometry geometry{render_width(),render_height(),extra_left_,extra_top_,internal_resolution()};
    native_builder_.configure(geometry);
    for(int y=-int(extra_top_);y<int(kScreenHeight+extra_bottom_);++y) {
        const auto* previous=native_builder_.lines().empty()?nullptr:&native_builder_.lines().back();
        auto policy=capture_native_policy(geometry,y,dispcnt,io,oam,high_resolution_provider_,previous);
        if(!native_builder_.capture_row(y,dispcnt,{io,0x60},{oam,1024},{pal,1024},
            {vram,GbaDrawMemory::kVramBytes},native_local_memory_,std::move(policy)))
            throw std::logic_error("native latch snapshot failed");
    }
#else
    render(work_fb_.data(), dispcnt, io, vram, oam, pal);
#endif
    mark_framebuffer_latched();
}

void GbaPpu::mark_framebuffer_latched() {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (auto frame = native_builder_.finish()) {
        native_latched_ = std::move(frame);
        native_latched_materialized_ = false;
        ++native_draw_frames_;
    } else {
        native_builder_.reset();
        native_latched_.reset();
        native_latched_materialized_ = true;
    }
    // A restore or live resize may begin capture midway through a frame.
    // Ask the caller for an owned complete snapshot instead of declaring a
    // partial raster (or a framebuffer with an obsolete stride) complete.
    has_latched_fb_ = native_latched_ != nullptr || !rasterization_enabled_;
#else
    if (rasterization_enabled_)
        std::memcpy(latched_fb_.data(), work_fb_.data(), render_bytes());
    has_latched_fb_ = true;
#endif
    if (rasterization_enabled_ && layer_tap_ &&
        layer_tap_->width == render_width() && layer_tap_->height == render_height() &&
        layer_tap_->work_layers[0] && layer_tap_->latched_layers[0]) {
        const size_t n = static_cast<size_t>(layer_tap_->width) * layer_tap_->height;
        for (int i = 0; i < 5; ++i) {
            if (layer_tap_->work_layers[i] && layer_tap_->latched_layers[i]) {
                std::memcpy(layer_tap_->latched_layers[i], layer_tap_->work_layers[i], n * sizeof(uint32_t));
            }
        }
        layer_tap_->latched_dispcnt = layer_tap_->work_dispcnt;
        std::memcpy(layer_tap_->latched_bgcnt, layer_tap_->work_bgcnt, sizeof(layer_tap_->latched_bgcnt));
        std::memcpy(layer_tap_->latched_hofs, layer_tap_->work_hofs, sizeof(layer_tap_->latched_hofs));
        std::memcpy(layer_tap_->latched_vofs, layer_tap_->work_vofs, sizeof(layer_tap_->latched_vofs));
        std::memcpy(layer_tap_->latched_io, layer_tap_->work_io, sizeof(layer_tap_->latched_io));
        std::memcpy(layer_tap_->latched_oam, layer_tap_->work_oam, sizeof(layer_tap_->latched_oam));
        std::memcpy(layer_tap_->latched_pal, layer_tap_->work_pal, sizeof(layer_tap_->latched_pal));
        std::memcpy(layer_tap_->latched_obj_vram, layer_tap_->work_obj_vram, sizeof(layer_tap_->latched_obj_vram));
        layer_tap_->latched_width = render_width();
        layer_tap_->latched_height = render_height();
        layer_tap_->latched_extra_left = extra_left_;
        layer_tap_->latched_extra_top = extra_top_;
        layer_tap_->has_latched = true;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
        std::memcpy(latched_fb_.data(), work_fb_.data(), render_bytes());
        has_remix_latched_rgb_ = true;
#endif
    }
    if (high_resolution_) high_resolution_->latch();
    if (presentation_) presentation_->frame_ready();
}

#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
std::vector<uint8_t> GbaPpu::read_native_pixels(
        const std::shared_ptr<const GbaNativeDrawFrame>& frame) const {
    if (!native_pixel_reader_)
        throw std::runtime_error("Game image capture requires the GPU renderer");
    std::vector<uint8_t> pixels;
    if (!native_pixel_reader_(frame, pixels) ||
        pixels.size() != size_t(frame->width()) * frame->height() * 3)
        throw std::runtime_error("GPU renderer could not capture the game image");
    return pixels;
}
void GbaPpu::materialize_native_latch() const {
    if (!native_latched_ || native_latched_materialized_) return;
    const auto pixels = read_native_pixels(native_latched_);
    auto& self = const_cast<GbaPpu&>(*this); // Logical cache, no simulation mutation.
    std::copy(pixels.begin(),pixels.end(),self.latched_fb_.begin());
    native_latched_materialized_ = true;
    ++native_pixel_reads_;
}
void GbaPpu::invalidate_native_draw() {
    native_builder_.reset();
    native_latched_.reset();
    native_latched_materialized_ = true;
    has_latched_fb_ = false;
    std::fill(latched_fb_.begin(), latched_fb_.end(), 0);
}
void GbaPpu::set_native_draw_enabled(bool enabled, NativePixelReader reader) {
    invalidate_native_draw();
    native_draw_enabled_ = enabled;
    native_pixel_reader_ = std::move(reader);
}
#endif

const uint8_t* GbaPpu::latched_framebuffer() const {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    if (!native_pixel_reader_)
        throw std::runtime_error("Game image capture requires the GPU renderer");
    materialize_native_latch();
#endif
    return latched_fb_.data();
}

void GbaPpu::set_rasterization_enabled(bool enabled) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    invalidate_native_draw();
#endif
    rasterization_enabled_ = enabled;
    if (!enabled) {
        std::fill(work_fb_.begin(),work_fb_.end(),0);
        std::fill(latched_fb_.begin(),latched_fb_.end(),0);
    }
}

}  // namespace gba

namespace gba {
void GbaPpu::set_internal_resolution(unsigned scale, HighResolutionAffineProvider provider) {
    if (scale < 1 || scale > GbaHighResolutionFrame::kMaxScale)
        throw std::invalid_argument("internal resolution must be from 1 through 64");
    high_resolution_provider_ = provider;
    if (scale == internal_resolution()) return;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    invalidate_native_draw();
    has_latched_fb_=false;
#endif
    if (scale == 1) high_resolution_.reset();
    else {
        high_resolution_ = std::make_unique<GbaHighResolutionFrame>(scale);
        high_resolution_->set_deferred_rendering(deferred_hd_);
        high_resolution_->configure(render_width(), render_height());
    }
}
} // namespace gba

// gba_ppu.h — GBA PPU minimal state.
//
// Phase 2.3 scope: enough PPU to advance VCOUNT and the DISPSTAT
// VBlank/HBlank/VCount-match flags. Real rendering (BG modes,
// sprites, blending, etc.) lands in Phase 2.4+.
//
// Cycle accounting per GBATEK § "GBA Picture Processing Unit":
//   1 dot           = 4 cycles
//   HDraw window    = 252 dots (1008 cycles) per scanline
//   HBlank window   = 56 dots  (224 cycles) per scanline
//   scanline total  = 308 dots / 1232 cycles
//   visible lines   = 160
//   VBlank lines    = 68 (scanlines 160..227)
//   frame total     = 228 scanlines = 280896 cycles
//
// VCOUNT increments at the start of each scanline. HBlank flag sets
// at dot 252 (cycle 1008 of the line), clears at start of next line.

#pragma once
#define GBARECOMP_PUBLISHED_TEXT_SPANS_API 1

#include <array>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <memory>
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
#include "gba_native_draw_frame.h"
#include <functional>
#endif
#include "gba_high_resolution.h"

namespace gbarecomp::debug { class SnapshotWriter; class SnapshotReader; }

namespace gba {
class GbaNativeDrawFrame;

class GbaPpu {
public:
    // Optional downstream sampling density. Source artwork stays native;
    // approved affine backgrounds receive fractional samples. Never serialized.
    void set_internal_resolution(unsigned scale, HighResolutionAffineProvider provider = nullptr);
    void set_deferred_hd_rendering(bool enabled) {
        deferred_hd_ = enabled;
        if (high_resolution_) high_resolution_->set_deferred_rendering(enabled);
    }
    unsigned internal_resolution() const { return high_resolution_ ? high_resolution_->scale() : 1; }
    const GbaHighResolutionFrame* high_resolution() const { return high_resolution_.get(); }
    const uint8_t* high_resolution_framebuffer() const {
        return high_resolution_ ? high_resolution_->pixels() : nullptr;
    }
    void invalidate_high_resolution() {
        if (high_resolution_) high_resolution_->invalidate();
    }

    // Hardware constants.
    static constexpr uint32_t kDotsVisible      = 252;
    static constexpr uint32_t kDotsHBlank       = 56;
    static constexpr uint32_t kDotsPerScanline  = kDotsVisible + kDotsHBlank;  // 308
    static constexpr uint32_t kCyclesPerDot     = 4;
    static constexpr uint32_t kCyclesPerScanline =
        kDotsPerScanline * kCyclesPerDot;                                       // 1232
    static constexpr uint32_t kLinesVisible     = 160;
    static constexpr uint32_t kLinesTotal       = 228;
    static constexpr uint32_t kCyclesPerFrame   =
        kLinesTotal * kCyclesPerScanline;                                       // 280896

    GbaPpu();
    ~GbaPpu();

    // Optional host-only mirror. Runs at the actual raster boundary with
    // read-only device memory; never participates in timing or snapshots.
    struct PresentationObserver {
        virtual ~PresentationObserver() = default;
        virtual void scanline(const GbaPpu&, uint32_t y, uint16_t dispcnt,
                              const uint8_t* io, const uint8_t* vram,
                              const uint8_t* oam, const uint8_t* pal) = 0;
        virtual void frame_ready() = 0;
        virtual void restored() noexcept = 0;
    };
    void set_presentation_observer(PresentationObserver* observer) { presentation_ = observer; }
    PresentationObserver* presentation_observer() const { return presentation_; }
    // Timing-only canonical consoles retain all PPU events/affine state and
    // invoke their observer, but keep native pixel buffers zero. Every console
    // in a network match uses this policy; only its host mirror draws pixels.
    void set_rasterization_enabled(bool enabled);
    bool rasterization_enabled() const { return rasterization_enabled_; }
    // Compose a separate surface using the source's pre-scanline affine
    // registers, including HBlank DMA reloads. Does not advance either PPU.
    void render_presentation_scanline(const GbaPpu& source, uint32_t y,
                                     uint16_t dispcnt, const uint8_t* io,
                                     const uint8_t* vram, const uint8_t* oam,
                                     const uint8_t* pal);

    // Events that fired during a tick. The caller routes these to
    // the IRQ controller (gating on the DISPSTAT enable bits the BIOS
    // sets). Keeping events as a return value rather than a callback
    // keeps the PPU pure / portable.
    struct TickEvents {
        bool vblank_started = false;  // scanline crossed from 159 → 160
        bool hblank_started = false;  // dot crossed visible → HBlank
        bool vcount_matched = false;  // scanline became == compare value
        bool frame_completed = false; // scanline wrapped 227 → 0
    };

    // Advance the PPU by `cycles` host cycles. Increments dot/scanline
    // counters and toggles VBlank/HBlank flags appropriately. The
    // caller (scheduler) accumulates the cycle budget per CPU step.
    //
    // `vcount_compare` is the value DISPSTAT[15:8] specifies; we
    // surface VCount-match in the returned events.
    TickEvents tick(uint32_t cycles, uint16_t vcount_compare = 0xFFFFu);

    // Live state for IO reads.
    uint16_t vcount() const { return static_cast<uint16_t>(vcount_); }
    bool     in_vblank() const { return scanline_ >= kLinesVisible; }
    bool     in_hblank() const { return dot_in_scanline_ >= kDotsVisible; }
    uint32_t cycles_until_next_event() const;

    // VCount-match: returns true when current VCOUNT equals the value
    // configured in DISPSTAT bits 8..15 (the IO layer holds that
    // value; we just expose vcount() for the comparison).
    // For Phase 2.3 the bus owns the comparison; this stays simple.

    // Reset to scanline 0, dot 0. Used by the runtime on cold boot.
    void reset();

    // Save-state serialization (device timing; LLE also carries its frame).
    // No live pointers to skip. See debug/snapshot.h.
    void serialize(gbarecomp::debug::SnapshotWriter& w) const;
    void deserialize(gbarecomp::debug::SnapshotReader& r);

    // Total frames completed since reset — useful for sync points.
    uint64_t frame_count() const { return frame_count_; }

    // Render the current frame into a 240*160 RGB888 buffer.
    // Phase 2.4 scope: OBJ (sprite) rendering for non-affine
    // sprites only. BG layers and affine sprites land in 2.5+.
    static constexpr uint32_t kScreenWidth  = 240;
    static constexpr uint32_t kScreenHeight = 160;
    static constexpr std::size_t kFramebufferBytes =
        kScreenWidth * kScreenHeight * 3;

    // ── View-area expansion (opt-in enhancement; default OFF = faithful) ──
    // Generic "render extra margin columns/rows" runner capability. With every
    // margin 0 the PPU runs the LITERAL vanilla path (render_scanline_internal),
    // so OFF-mode is byte-identical to the faithful build BY CONSTRUCTION — not
    // by algebraic equivalence (per the widescreen design review). Horizontal
    // widening reuses each scanline's latched register state. Vertical margins
    // require authored providers: they run once at frame start and never
    // advance VCOUNT, HBlank DMA, or affine scanline accumulators.
    // These margins are present-time host state and are NEVER serialized into
    // the snapshot (the save format is unchanged).
    // Horizontal capacity includes 32:9 (569x160) and 50:9 (889x160).
    // Individual games still advertise their own ceilings (RunOptions
    // max_view_width / max_resize_view_width, GbaNetplayViewPolicy::max_width);
    // this is only the engine's storage capacity. Native remains the default.
    static constexpr uint32_t kMaxExtraX = 520;
    static constexpr uint32_t kMaxExtraY = 352;
    static constexpr uint32_t kMaxRenderWidth  = kScreenWidth  + 2u * kMaxExtraX;  // 1280
    static constexpr uint32_t kMaxRenderHeight = kScreenHeight + 2u * kMaxExtraY;  // 864
    static constexpr std::size_t kMaxFramebufferBytes =
        static_cast<std::size_t>(kMaxRenderWidth) * kMaxRenderHeight * 3;

    // Set the per-side view margins (clamped to the compile-time max per axis).
    // Call once at runtime init from the runner's --widescreen wiring.
    void set_view_margins(uint32_t left, uint32_t right,
                          uint32_t top, uint32_t bottom);
    uint32_t view_extra_left()   const { return extra_left_; }
    uint32_t view_extra_right()  const { return extra_right_; }
    uint32_t view_extra_top()    const { return extra_top_; }
    uint32_t view_extra_bottom() const { return extra_bottom_; }
    bool     view_expanded()     const {
        return (extra_left_ | extra_right_ | extra_top_ | extra_bottom_) != 0;
    }
    // Active output dimensions = vanilla + active margins (== 240/160 when OFF).
    uint32_t render_width()  const { return kScreenWidth  + extra_left_ + extra_right_; }
    uint32_t render_height() const { return kScreenHeight + extra_top_ + extra_bottom_; }
    std::size_t render_bytes() const {
        return static_cast<std::size_t>(render_width()) * render_height() * 3;
    }

    void render(uint8_t* rgb,
                uint16_t dispcnt,
                const uint8_t* io,    // 1 KB IO page for BGxCNT, BGxX/Y/PA/PB/PC/PD
                const uint8_t* vram,
                const uint8_t* oam,
                const uint8_t* pal) const;
    void render_scanline(uint32_t y,
                         uint16_t dispcnt,
                         const uint8_t* io,
                         const uint8_t* vram,
                         const uint8_t* oam,
                         const uint8_t* pal
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
                         , GbaDrawMemory* draw_memory = nullptr
#endif
                         );

    // The affine reference registers have an internal scanline accumulator.
    // Any write to BG2X/Y or BG3X/Y reloads that accumulator immediately;
    // games may DMA new references every HBlank. GbaIo calls this after the
    // backing register byte/halfword is committed.
    void note_affine_reference_write(unsigned bg, bool y_axis);

    // Latch the just-finished visible frame. The BIOS mutates OAM/PAL
    // during VBlank; screenshots must therefore use the frame captured
    // at VBlank start, not whatever live memory contains later.
    void latch_framebuffer(uint16_t dispcnt,
                           const uint8_t* io,
                           const uint8_t* vram,
                           const uint8_t* oam,
                           const uint8_t* pal);
    void mark_framebuffer_latched();
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    // Hardware capture does not need a renderer. Pixel observers require a
    // bound GPU readback provider and report an error if it cannot render.
    using NativePixelReader = std::function<bool(
        const std::shared_ptr<const GbaNativeDrawFrame>&, std::vector<uint8_t>&)>;
    void set_native_draw_enabled(bool enabled, NativePixelReader reader = {});
    // Rebuild the display from the current snapshot without stepping the
    // guest, e.g. when paused immediately after restore or a viewport change.
    std::shared_ptr<const GbaNativeDrawFrame> native_snapshot(uint16_t dispcnt,
        const uint8_t* io, const uint8_t* vram, const uint8_t* oam, const uint8_t* pal) const;
    std::shared_ptr<const GbaNativeDrawFrame> native_draw_frame() const { return native_latched_; }
    void invalidate_native_draw();
    uint64_t native_draw_rows() const { return native_draw_rows_; }
    uint64_t native_draw_frames() const { return native_draw_frames_; }
    uint64_t native_pixel_reads() const { return native_pixel_reads_; }
#endif
    // Optional host-only layer tap target for 2D runtime visual remix plugins.
    // Zero cost when nullptr (default); never serialized into snapshots.
    struct LayerTapTarget {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t* work_layers[5] = {};
        uint32_t* latched_layers[5] = {};
        uint16_t work_dispcnt = 0;
        uint16_t work_bgcnt[4] = {};
        int16_t work_hofs[4] = {};
        int16_t work_vofs[4] = {};
        uint8_t work_io[0x60] = {};
        uint8_t work_oam[1024] = {};
        uint8_t work_pal[1024] = {};
        uint8_t work_obj_vram[32768] = {};
        uint16_t latched_dispcnt = 0;
        uint16_t latched_bgcnt[4] = {};
        int16_t latched_hofs[4] = {};
        int16_t latched_vofs[4] = {};
        uint8_t latched_io[0x60] = {};
        uint8_t latched_oam[1024] = {};
        uint8_t latched_pal[1024] = {};
        uint8_t latched_obj_vram[32768] = {};
        uint32_t latched_width = 0;
        uint32_t latched_height = 0;
        uint32_t latched_extra_left = 0;
        uint32_t latched_extra_top = 0;
        bool has_latched = false;
    };
    void set_layer_tap_target(LayerTapTarget* target) { layer_tap_ = target; }
    LayerTapTarget* layer_tap_target() const { return layer_tap_; }
    bool has_remix_latched_rgb() const { return layer_tap_ && has_remix_latched_rgb_; }
    const uint8_t* remix_latched_rgb() const { return latched_fb_.data(); }

    const uint8_t* latched_framebuffer() const;
    bool has_latched_framebuffer() const { return has_latched_fb_; }

private:
    friend class SimulationStateCodec;
    std::unique_ptr<GbaHighResolutionFrame> high_resolution_;
    bool deferred_hd_ = false;
    HighResolutionAffineProvider high_resolution_provider_ = nullptr;
    PresentationObserver* presentation_ = nullptr; // borrowed; not serialized
    LayerTapTarget* layer_tap_ = nullptr; // borrowed; not serialized
    bool has_remix_latched_rgb_ = false;
    bool rasterization_enabled_ = true; // host configuration, not serialized
    uint32_t scanline_        = 0;   // 0..227
    uint32_t dot_in_scanline_ = 0;   // 0..307 (in dots, not cycles)
    uint32_t cycle_in_dot_    = 0;   // 0..3
    uint16_t vcount_          = 0;
    uint64_t frame_count_     = 0;
    // Oversized to the compile-time max so the widened frame fits without
    // reallocation; only the first render_bytes() are used (vanilla = 115200).
    // work_fb_ is the scanline compositor's target: render_scanline() writes
    // each line here as the PPU reaches it, so mid-frame it holds a mix of the
    // frame in progress (top) and the previous frame (bottom). latched_fb_
    // only ever holds COMPLETE frames: mark_framebuffer_latched() snapshots
    // work_fb_ at VBlank start. Consumers (present, framedump, TCP screenshot)
    // read latched_fb_ at arbitrary guest-time points — handing them work_fb_
    // directly produced a horizontal one-frame-stale tear band at whatever
    // scanline the guest happened to have rendered to (the Minish Cap
    // walk-scroll "warble").
    std::vector<uint8_t> work_fb_ = std::vector<uint8_t>(kMaxFramebufferBytes);
    std::vector<uint8_t> latched_fb_ = std::vector<uint8_t>(kMaxFramebufferBytes);
    bool has_latched_fb_ = false;

    struct AffineLineState {
        int32_t x = 0;
        int32_t y = 0;
        bool valid_x = false;
        bool valid_y = false;
        bool reload_x = false;
        bool reload_y = false;
    };
    std::array<AffineLineState, 2> affine_line_{};

    // View-area margins (present-time host state; NOT serialized — see above).
    uint32_t extra_left_   = 0;
    uint32_t extra_right_  = 0;
    uint32_t extra_top_    = 0;
    uint32_t extra_bottom_ = 0;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    bool native_draw_enabled_ = true;
    GbaDrawMemory native_local_memory_;
    GbaNativeDrawBuilder native_builder_;
    std::shared_ptr<const GbaNativeDrawFrame> native_latched_;
    NativePixelReader native_pixel_reader_;
    mutable bool native_latched_materialized_ = true;
    uint64_t native_draw_rows_ = 0, native_draw_frames_ = 0;
    mutable uint64_t native_pixel_reads_ = 0;
    std::vector<uint8_t> read_native_pixels(const std::shared_ptr<const GbaNativeDrawFrame>&) const;
    void materialize_native_latch() const;
#endif
};

// Widescreen margin tilemap provider (Step C; see gba_ppu.cpp). Set by the
// runtime-side sidecar; nullptr = vanilla wide behavior.
// Result 0 means no authored continuation, 1 replaces the wrapped hardware
// entry through out_entry, and 2 explicitly accepts the wrapped entry for a
// deliberately tiled effect rather than room geometry.
enum WsTilemapProviderResult : int {
    kWsTilemapUnavailable = 0,
    kWsTilemapReplace = 1,
    kWsTilemapKeepWrapped = 2,
};
extern "C" int (*g_ws_tilemap_provider)(int bg, int hw_x, int screen_y,
                                        uint16_t* out_entry);
// Optional per-game presentation remap for regular BG samples in the expanded
// renderer. The callback receives the physical output X and may suppress the
// sample (-1), leave the hardware X unchanged (0), or provide an authentic
// hardware X through out_hw_x (1). The native 240x160 renderer never calls it.
extern "C" int (*g_ws_bg_x_provider)(int bg, int output_x, int screen_y,
                                     int* out_hw_x);
// Bitmask of regular BG layers that may use g_ws_bg_x_provider. Defaults to
// all layers; game adapters can narrow it to avoid per-pixel callback traffic.
extern "C" unsigned g_ws_bg_x_provider_layers;
// Optional 2D UI placement in native-relative coordinates, including signed
// margin coordinates. Same -1/0/1 actions as the X hook. Remapped samples use
// the source's window masks; the guest's tilemap and graphics stay untouched.
extern "C" int (*g_ws_bg_xy_provider)(int bg, int x, int y, int* source_x, int* source_y);
extern "C" unsigned g_ws_bg_xy_provider_layers;

// Optional promise that lets the expanded renderer ask the BG hooks above once
// per area instead of once per sample. Input is native-relative. Return 1 with
// the size of the area right of and below (x,y), that sample included, in which
// the installed X or XY hook keeps answering 0 or keeps answering -1 and the
// tilemap hook keeps its action and entry. Return 0 to ask for each sample.
// The promise covers one moment; rows drawn later are asked again.
extern "C" int (*g_ws_bg_span_provider)(int bg, int x, int y, int* columns, int* rows);

// Optional authoritative WIN0/WIN1 mapping for expanded horizontal output.
// Input X is physical output X minus the native viewport's left offset; Y
// retains its native-relative scanline. Return 0 to keep X, or 1 to use
// *out_window_x. This changes masks only, never BG/OBJ texture coordinates or
// vertical window bounds. While installed, output window controls also gate
// authored margins and remapped BG/OBJ pixels; source-window bypasses are off.
// OBJ-window stencil indexing stays at the original physical native-relative X.
// Native 240-wide rendering (including internal upscaling) ignores this hook.
extern "C" int (*g_ws_window_x_provider)(int native_relative_x, int y,
                                         int* out_window_x);

// Additional native OBJ-window stencil mapping, active only alongside an
// installed g_ws_window_x_provider in expanded horizontal output. Without
// that authoritative rectangular provider this hook is ignored. It does
// not change WIN0/WIN1, their margin policy, or object texture coordinates.
// Return 0 to keep
// the physical native-relative X, or 1 to index the stencil at *out_window_x.
// Default-null preserves the existing physical-stencil window-provider
// contract. Native 240-wide rendering ignores this hook too.
extern "C" int (*g_ws_obj_window_x_provider)(int native_relative_x, int y,
                                             int* out_window_x);

// A game can publish read-only BG samplers whose results depend only on the
// row's immutable inputs. This allows candidate ordering/occlusion to omit
// hidden samples. The exact three scalar bindings are captured here: replacing
// any of them automatically keeps the original callback order instead.
// No guest writes, callback-count effects or device advancement are permitted.
// An optional complete X mapping partitions [0,out_width) into <=8 spans.
// action is -1 (suppress), 0 (unchanged hardware X), or 1 (source_x + step*dx).
// Invalid/incomplete span output falls back to the captured scalar callback.
#define GBARECOMP_WIDE_BG_SAMPLER_API 1
struct WsBgXSpan {
    int begin = 0, end = 0;
    int source_x = 0, step = 1, action = 0;
};
using WsBgXRowProvider = int (*)(int bg, int screen_y, int out_width,
                                int native_left, WsBgXSpan* spans, int capacity);
void publish_read_only_wide_bg_providers(WsBgXRowProvider x_rows = nullptr,
                                         bool tilemap_tile_invariant = false);
// Clear before changing a sampler's hidden delegate/behavior even when its
// public function pointer remains the same.
void clear_read_only_wide_bg_providers();
// tilemap_tile_invariant promises the result is constant within an unwrapped
// 8x8 text-map cell (including BG scroll), separately for each margin side.
// Registration is host presentation state, not serialized guest state.
// Optional already-composited, read-only UI pixels in expanded/native-origin
// coordinates. Return nonzero to submit RGB555 above the scene. Native 240x160
// rendering never calls this provider.
extern "C" int (*g_ws_ui_pixel_provider)(int x, int y, std::uint16_t* color);
// Optional enhancement for affine backgrounds in expanded rendering. The
// global switch is presentation configuration; the provider lets a game
// authorize only known-safe layers and scenes.
extern "C" int g_ws_affine_filter_enabled;
extern "C" int (*g_ws_affine_filter_provider)(int bg, int screen_y);
// Per-game policy for self-sufficient authored margin providers. Off keeps the
// established fail-closed window/savestate behavior. On lets provider-sourced
// regular BG margins continue independently beside native HUD/dialog windows.
extern "C" int g_ws_authored_margin_layers;
// Host-only placement of native X=0 within an expanded canvas. Negative keeps
// the configured left margin; otherwise clamped to [0, render_width - 240].
// All BG, OBJ, window and authored-margin coordinates share this origin.
// The native renderer ignores it; it is never serialized as guest state.
extern "C" int g_ws_native_view_left;
extern "C" int g_ws_pillarbox;  // Step C policy: black margins on non-field screens
extern "C" int g_ws_pillarbox_left;
extern "C" int g_ws_pillarbox_right;
// Optional per-game interpretation of the 9-bit OBJ X field in expanded-view
// rendering. Hardware-faithful signed decoding remains the default.
extern "C" int (*g_ws_obj_x_provider)(int raw_x, int* out_x);
// Richer per-game OBJ placement hook for screen-space UI. Called only by the
// expanded renderer and before g_ws_obj_x_provider; receives the OAM index and
// raw attributes so a game can distinguish HUD sprites from world objects.
extern "C" int (*g_ws_obj_attr_x_provider)(int oam_index,
                                            std::uint16_t attr0,
                                            std::uint16_t attr1,
                                            std::uint16_t attr2,
                                            int* out_x);
// Authenticated sprite Y in native-relative coordinates. Only objects
// accepted by this hook may draw outside the native vertical band; raw OAM
// keeps its original 8-bit wrap interpretation and cannot authorize margins.
// Optional Q8 display scale for a captured object after authored placement.
extern "C" unsigned (*g_ws_obj_scale_provider)(int oam_index);
extern "C" int (*g_ws_obj_attr_y_provider)(int oam_index,
                                            std::uint16_t attr0,
                                            std::uint16_t attr1,
                                            std::uint16_t attr2,
                                            int* out_y);
// Opt-in policy for expanded rendering: when nonzero, OBJ pixels are clipped
// to the native 240px viewport so sprites the guest parked just off-screen
// (signed 9-bit X idiom) never appear inside widescreen margins. The OBJ x
// providers above run first and may re-place known-safe sprites. Default 0
// keeps the established expanded-viewport OBJ test.
extern "C" int g_ws_obj_native_clip;
// Opt-in world edge for expanded rendering. Return 1 with the native-relative
// half-open X range that holds world content on this row (empty when the row
// lies outside the world). World OBJ dots in the margins outside it are not
// drawn, so a sprite parked past a room edge stays as hidden as on hardware.
// The native 240x160 screen is never clipped. A sprite the attr_x provider
// placed with kWsObjScreenSpace is exempt.
constexpr int kWsObjScreenSpace = 2;
extern "C" int (*g_ws_obj_world_bounds_provider)(int screen_y, int* left, int* right);

// Optional display-only continuation of a cyclic native scanline. Return 240
// for a world OBJ whose visible native texels should repeat into wide margins,
// or zero for ordinary placement (for example screen-space HUD objects).
// Other periods are rejected. Native columns, OAM and the canonical renderer
// are never modified; native wrap copies contribute only their visible part.
extern "C" int (*g_ws_obj_x_period_provider)(int oam_index,
    std::uint16_t attr0, std::uint16_t attr1, std::uint16_t attr2);

// Read-only, game-authored OBJ coverage for expanded margins. RGB555 bit 15
// marks a transparent pixel. Priority uses the hardware 0..3 BG/OBJ order.
// The PPU never consumes this layer inside the native 240x160 viewport.
// g_ws_authored_margin_layers makes it independent of native window masks,
// matching authored BG margins. DISPCNT, BG depth and color effects still apply.
struct WsMarginObjPixel {
    std::uint16_t color = 0x8000;
    std::uint8_t priority = 3;
    std::uint8_t order = 127;
    bool semi_transparent = false;
};
extern "C" const WsMarginObjPixel* (*g_ws_obj_margin_provider)(
    int screen_y, int* hardware_left, int* width);

}  // namespace gba

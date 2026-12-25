#include "gba_native_draw_frame.h"
#include "gba_native_raster.h"
#include "gba_color.h"
#include "gba_blend.h"
#include "gba_ui_layers.h"
#include "foreign_presentation_internal.h"
#include <algorithm>
#include <limits>

namespace gba {
namespace {
using Frame = GbaNativeDrawFrame;
unsigned half(std::span<const std::uint8_t> data, unsigned offset) {
    return data[offset] | (unsigned(data[offset + 1]) << 8);
}
template<class Row> void validate_width(const Row& values, unsigned width) {
    if (!values.empty() && values.size() != width)
        throw std::invalid_argument("native row policy width mismatch");
}
NativeRasterPixel primitive(const Frame::PixelPrimitive& p) {
    return {p.color, p.key, p.layer, p.target1, p.target2, p.valid, p.semi};
}
int modulo(int value, int period) { return (value % period + period) % period; }

// Internal composition for the authored UI-layer service only. Game frames
// and pixel observers are rendered by the GPU provider.
std::vector<std::uint8_t> render_ui_snapshot(const Frame& frame, unsigned scale = 1) {
    const auto& g = frame.geometry();
    if (!scale || !g.width || !g.height || g.width < 240 || g.height < 160 ||
        g.left > g.width - 240 || g.top > g.height - 160)
        throw std::invalid_argument("invalid native CPU geometry");
    const std::size_t width = std::size_t(g.width) * scale;
    const std::size_t height = std::size_t(g.height) * scale;
    if (width > std::numeric_limits<std::size_t>::max() / 3 / height)
        throw std::overflow_error("native CPU framebuffer size overflow");
    std::vector<std::uint8_t> rgb(width * height * 3);
    if (frame.lines().empty()) return rgb;
    if (!frame.lines().front().memory.reset)
        throw std::invalid_argument("native CPU frame has no owned memory base");
    std::array<std::uint8_t, GbaDrawMemory::kVramBytes> vram{};
    std::vector<bool> written(g.height);
    std::uint64_t sequence = 0;
    for (const auto& line : frame.lines()) {
        if (!GbaDrawMemory::apply(line.memory, vram, sequence))
            throw std::invalid_argument("invalid native CPU memory transaction");
        const int output_y = line.native_y + int(g.top);
        if (output_y < 0 || unsigned(output_y) >= g.height || written[output_y])
            throw std::invalid_argument("invalid native CPU output row");
        written[output_y] = true;
        const auto& policy = line.policy;
        if (policy.native_left > g.width - 240)
            throw std::invalid_argument("invalid native CPU viewport origin");
        for (const auto& values : policy.backgrounds) validate_width(values, g.width);
        validate_width(policy.windows, g.width);
        validate_width(policy.margin_objects, g.width);
        validate_width(policy.ui, g.width);
        validate_width(policy.overlay, g.width);
        validate_width(policy.foreign_pixels, g.width);
        if (policy.black_row) continue;
        auto io = line.io;
        io[0] = std::uint8_t(line.dispcnt); io[1] = std::uint8_t(line.dispcnt >> 8);
        NativeRasterMemory memory{io, vram, line.oam, line.palette};
        const unsigned display = line.dispcnt;
        const unsigned blend = half(io, 0x50);
        const bool native_row = line.native_y >= 0 && line.native_y < 160;
        std::array<bool, 240> stencil{};
        if ((display & 0x8000) && native_row) {
            for (unsigned object = 0; object < 128; ++object) {
                const unsigned a0 = half(line.oam, object * 8);
                if (((a0 >> 10) & 3) != 2) continue;
                const unsigned a1 = half(line.oam, object * 8 + 2);
                int sx = a1 & 511, sy = a0 & 255;
                if (sx & 256) sx -= 512;
                if (sy >= 160) sy -= 256;
                for (int x = 0; x < 240; ++x)
                    if (native_object_pixel(memory, object, x, line.native_y, sx, sy).valid) stencil[x] = true;
            }
        }
        auto raw_window = [&](int x, int y, int object_x) {
            const bool objwin = y == line.native_y && object_x >= 0 && object_x < 240 && stencil[object_x];
            bool rectangular = false;
            unsigned control = native_window_control(memory, x, y, objwin, &rectangular);
            if (y != line.native_y && (display & 0x8000) && !rectangular) {
                // A different row has no captured OBJ stencil. WIN0/1 remain
                // valid; outside them the old provider contract suppresses it.
                control = 0;
            }
            return control;
        };
        const unsigned uniform_window = raw_window(0, line.native_y, 0);
        bool uniform = true;
        for (int x = 1; x < 240; ++x)
            if (raw_window(x, line.native_y, x) != uniform_window) { uniform = false; break; }
        const bool black_nonuniform = !policy.authoritative_windows && policy.has_tilemap_provider &&
            (display & 0xe000) && !uniform && !policy.authored_margin_layers;
        for (unsigned sy = 0; sy < scale; ++sy) for (unsigned x = 0; x < g.width; ++x) {
            const int hx = int(x) - int(policy.native_left);
            const bool margin = !native_row || hx < 0 || hx >= 240;
            unsigned control;
            if (!policy.authoritative_windows && policy.has_tilemap_provider && (hx < 0 || hx >= 240) && !policy.authored_margin_layers)
                control = uniform ? uniform_window : 0;
            else {
                const auto window = policy.windows.empty() ? Frame::WindowSample{hx, hx} : policy.windows[x];
                control = raw_window(window.rectangle_x, line.native_y, window.object_x);
            }
            const bool black = black_nonuniform && (hx < 0 || hx >= 240) ||
                ((display & 0x0f00) && ((policy.pillarbox && (hx < 0 || hx >= 240)) ||
                (policy.pillarbox_left && hx < 0) || (policy.pillarbox_right && hx >= 240)));
            for (unsigned sx = 0; sx < scale; ++sx) {
                auto* destination = rgb.data() + ((std::size_t(output_y) * scale + sy) * width + std::size_t(x) * scale + sx) * 3;
                if (display & 128) { native_write_rgb(0x7fff, destination); continue; }
                if (black) continue;
                NativeRasterPixel top{std::uint16_t(half(line.palette, 0)), 0x70000000, 5,
                    bool((control & 32) && (blend & 32)), bool(blend & 0x2000), true}, second;
                if (policy.foreign_background && !policy.foreign_pixels.empty())
                    top = {policy.foreign_pixels[x], 0x10000, 2,
                        bool((control & 32) && (blend & 4)), bool(blend & 0x400), true};
                for (unsigned layer = 0; layer < 4; ++layer) {
                    const unsigned mode = display & 7;
                    const bool text_layer = mode == 0 || (mode == 1 && layer < 2);
                    if (!native_row && !text_layer) continue;
                    const auto sample = policy.backgrounds[layer].empty()
                        ? Frame::BackgroundSample{hx, line.native_y, 0, 0} : policy.backgrounds[layer].at(x, line.native_y);
                    if (sample.flags & Frame::BgSuppress) continue;
                    if (policy.foreign_background && !(sample.flags & Frame::BgForeignHud)) continue;
                    const bool authored = sample.flags & Frame::BgAuthoredMargin;
                    if (!(control & (1u << layer)) && !authored &&
                        (!(sample.flags & Frame::BgXYRemapped) || policy.authoritative_windows)) continue;
                    if (!policy.authoritative_windows && (sample.flags & Frame::BgRemapped) &&
                        ((sample.flags & Frame::BgXYRemapped) || margin) && sample.x >= 0 && sample.x < 240 &&
                        !(raw_window(sample.x, sample.y, sample.x) & (1u << layer))) continue;
                    NativeAffineCoordinates coordinates;
                    const NativeAffineCoordinates* affine = nullptr;
                    bool filter = false;
                    if (layer >= 2) {
                        const auto& a = policy.affine[layer - 2];
                        filter = a.filter;
                        if (a.high_resolution && scale > 1) {
                            filter = a.high_resolution_filter;
                            const auto pa = a.pa + a.dpa * sy / scale;
                            const auto pc = a.pc + a.dpc * sy / scale;
                            coordinates.u = a.x + a.dx * sy / scale + std::int64_t(hx) * pa + pa * sx / scale;
                            coordinates.v = a.v + a.dv * sy / scale + std::int64_t(hx) * pc + pc * sx / scale;
                            affine = &coordinates;
                        }
                    }
                    auto candidate = native_background_pixel(memory, layer, std::int64_t(sample.x) * 256,
                        std::int64_t(sample.y) * 256, sample.flags & Frame::BgTileOverride ? int(sample.tile_entry) : -1, filter, affine);
                    const unsigned blend_control = !policy.authoritative_windows && (sample.flags & Frame::BgXYRemapped)
                        ? raw_window(sample.x, sample.y, sample.x) : control;
                    candidate.target1 = candidate.target1 && (blend_control & 32);
                    if (policy.foreign_background && candidate.valid && top.key == 0x10000) { top = candidate; second = {}; }
                    else native_insert_pixel(top, second, candidate);
                }
                if (!policy.foreign_background && !policy.overlay.empty() && (control & 4) && policy.overlay[x].alpha_q4) {
                    const auto& overlay = policy.overlay[x];
                    if (overlay.alpha_q4 > 16) throw std::invalid_argument("invalid native overlay alpha");
                    const auto old = top;
                    top = {color::blend_alpha_gba555(overlay.color, old.color, overlay.alpha_q4, 16 - overlay.alpha_q4),
                        0x10000, 2, bool((control & 32) && (blend & 4)), bool(blend & 0x400), true};
                    second = old;
                }
                NativeRasterPixel object_pixel;
                if (display & 0x1000) for (unsigned object = 0; object < 128; ++object) {
                    const auto& placement = policy.objects[object];
                    if (placement.captured && !placement.enabled) continue;
                    if (!native_row && (!placement.captured || !placement.authored_y)) continue;
                    if (policy.native_obj_clip && (hx < 0 || hx >= 240)) continue;
                    if (policy.world_bounds && margin && !placement.screen_space &&
                        (hx < policy.world_left || hx >= policy.world_right)) continue;
                    if (!(control & 16) && !(placement.authored_y && policy.authored_margin_layers && margin && !policy.authoritative_windows)) continue;
                    const unsigned a0 = half(line.oam, object * 8), a1 = half(line.oam, object * 8 + 2);
                    int ox = a1 & 511, oy = a0 & 255;
                    if (ox & 256) ox -= 512;
                    if (oy >= 160) oy -= 256;
                    if (placement.captured) { ox = placement.x; oy = placement.y; }
                    const int source_x = placement.repeat_native_x ? modulo(hx, 240) : hx;
                    const unsigned priority = (half(line.oam, object * 8 + 4) >> 10) & 3;
                    if (!blend::object_can_change(object_pixel.valid, object_pixel.key, priority)) continue;
                    unsigned mode = 0;
                    bool covered = false;
                    auto candidate = native_object_pixel(memory, object, source_x, line.native_y, ox, oy,
                        placement.captured ? placement.scale_q8 : 256, &mode, &covered);
                    // An opaque OBJ-window dot only sets the native stencil.
                    if (!covered || (mode == 2 && (candidate.valid || margin))) continue;
                    // An OBJ is an ordinary 1st target inside an effect window.
                    // Semi-transparent OBJ (candidate.semi) forces alpha even
                    // when the window disables effects. Visibility is separate.
                    candidate.target1 = candidate.target1 && (control & 32);
                    blend::cover_object(object_pixel, priority, candidate.valid, candidate);
                }
                native_insert_pixel(top, second, object_pixel);
                if (!policy.margin_objects.empty() && policy.margin_objects[x].valid) {
                    const auto& p = policy.margin_objects[x];
                    if (p.bypass_window || (control & (1u << p.layer))) {
                        auto candidate = primitive(p);
                        candidate.target1 = candidate.target1 && (control & 32);
                        native_insert_pixel(top, second, candidate);
                    }
                }
                if (!policy.ui.empty() && policy.ui[x].valid) {
                    const auto& p = policy.ui[x];
                    if (p.bypass_window || (control & (1u << p.layer))) native_insert_pixel(top, second, primitive(p));
                }
                native_write_rgb(native_resolve_pixel(memory, top, second), destination);
            }
        }
    }
    return rgb;
}
}

bool render_native_ui_layers(const GbaUiLayerJob& job, const GbaUiLayerOutput& output) {
    constexpr unsigned pixels = 240 * 160;
    if (job.io.size() < 0x60 || job.vram.size() != GbaDrawMemory::kVramBytes ||
        job.oam.size() != 1024 || job.palette.size() != 1024 || job.regions.size() > 32 ||
        output.ui_rgb.size() < pixels * 3 || output.world_rgb.size() < pixels * 3 ||
        output.bg0_opaque.size() < pixels || (job.world_hidden_layers & ~0x1fu) ||
        (half(job.io, 0) & 0x87u) || (half(job.io, 8) & 0xc080u) ||
        foreign_presentation_internal::background() ||
        foreign_presentation_internal::obj_focus() ||
        foreign_presentation_internal::screen_overlay()) return false;
    if (job.world_obj_window) for (unsigned object = 0; object < 128; ++object) {
        const unsigned a0 = half(job.oam, object * 8);
        if (job.world_disable[object] && !(a0 & 0x200) && ((a0 >> 10) & 3) == 2)
            return false;
    }
    for (const auto& r : job.regions)
        if (r.width < 0 || r.height < 0 || r.width > 240 || r.height > 160) return false;
    auto render_snapshot = [&](bool world) {
        std::array<std::uint8_t, 0x60> io;
        std::copy_n(job.io.begin(), io.size(), io.begin());
        std::array<std::uint8_t, 1024> oam;
        std::copy(job.oam.begin(), job.oam.end(), oam.begin());
        unsigned display = half(io, 0);
        if (world) {
            display &= ~(unsigned(job.world_hidden_layers) << 8);
            if (!job.world_obj_window) display &= ~0x8000u;
            for (unsigned object = 0; object < 128; ++object)
                if (job.world_disable[object]) oam[object * 8 + 1] |= 2;
        }
        GbaNativeDrawBuilder builder;
        builder.configure({240, 160, 0, 0, 1});
        GbaDrawMemory memory;
        for (unsigned y = 0; y < 160; ++y) {
            if (!builder.capture_row(y, display, io, oam, job.palette, job.vram, memory))
                throw std::logic_error("native UI frame capture failed");
        }
        const auto frame = builder.finish();
        if (!frame) throw std::logic_error("incomplete native UI frame");
        return render_ui_snapshot(*frame);
    };
    const auto ui = render_snapshot(false), world = render_snapshot(true);
    auto mask_io = std::array<std::uint8_t, 0x60>{};
    std::copy_n(job.io.begin(), mask_io.size(), mask_io.begin());
    // The opacity mask names the authored text layer independently of display
    // windows, not the winning color of the composited UI image.
    mask_io[0] = 0; mask_io[1] = 1;
    // The authored BG mask cannot sample the separate OBJ tile area.
    const NativeRasterMemory mask_memory{mask_io, job.vram.first(0x10000), job.oam, job.palette};
    for (const auto& r : job.regions) {
        const int left = int(std::clamp<std::int64_t>(r.x, 0, 240));
        const int right = int(std::clamp<std::int64_t>(std::int64_t(r.x) + r.width, 0, 240));
        const int top = int(std::clamp<std::int64_t>(r.y, 0, 160));
        const int bottom = int(std::clamp<std::int64_t>(std::int64_t(r.y) + r.height, 0, 160));
        for (int y = top; y < bottom; ++y) for (int x = left; x < right; ++x) {
            const auto pixel = unsigned(y * 240 + x);
            std::copy_n(ui.data() + pixel * 3, 3, output.ui_rgb.data() + pixel * 3);
            std::copy_n(world.data() + pixel * 3, 3, output.world_rgb.data() + pixel * 3);
            output.bg0_opaque[pixel] = native_background_pixel(mask_memory, 0, x * 256, y * 256).valid;
        }
    }
    return true;
}
} // namespace gba

#pragma once
#include "gba_draw_memory.h"
#include <memory>
#include <stdexcept>

namespace gba {

// Owned rendering input, never guest/snapshot state. Capture may evaluate
// presentation providers; consumers may not call providers or read live memory.
class GbaNativeDrawFrame {
public:
    static constexpr unsigned kWidth = 240, kLines = 160;
    struct Geometry {
        unsigned width = kWidth, height = kLines;
        unsigned left = 0, top = 0, scale = 1;
        bool expanded() const { return width != kWidth || height != kLines || left || top; }
    };
    enum BackgroundFlags : std::uint32_t {
        BgSuppress = 1u << 0,
        BgRemapped = 1u << 1,
        BgXYRemapped = 1u << 2,
        BgTileOverride = 1u << 3,
        BgAuthoredMargin = 1u << 4,
        BgForeignHud = 1u << 5,
        BgRowY = 1u << 6, // y is the line's own native_y, whatever is stored.
    };
    struct BackgroundSample {
        // Native-relative source coordinates, BEFORE BG scroll/mosaic.
        // Empty background policy means identity (x-native_left, native_y).
        std::int32_t x = 0, y = 0;
        std::uint32_t flags = 0;
        std::uint32_t tile_entry = 0;
    };
    // One background's samples for a line. Lines with equal samples share them.
    class BackgroundRow {
    public:
        BackgroundRow() = default;
        explicit BackgroundRow(const std::vector<BackgroundSample>& samples)
            : samples_(std::make_shared<const std::vector<BackgroundSample>>(samples)) {}
        bool empty() const { return !samples_; }
        std::size_t size() const { return samples_ ? samples_->size() : 0; }
        const BackgroundSample* data() const { return samples_ ? samples_->data() : nullptr; }
        BackgroundSample at(unsigned x, std::int32_t native_y) const {
            auto sample = (*samples_)[x];
            if (sample.flags & BgRowY) sample.y = native_y;
            return sample;
        }
    private:
        std::shared_ptr<const std::vector<BackgroundSample>> samples_;
    };
    struct WindowSample {
        // Rectangular and native OBJ-stencil coordinates are independent.
        std::int32_t rectangle_x = 0, object_x = 0;
    };
    struct ObjectPlacement {
        // Capture resolves title remaps/foreign focus into final geometry.
        // No sprite texel decoding or hardware composition occurs in capture.
        std::int32_t x = 0, y = 0;
        std::uint16_t scale_q8 = 256;
        bool captured = false, enabled = true, authored_y = false;
        bool repeat_native_x = false;
        bool screen_space = false; // Exempt from the row's world bounds.
    };
    struct PixelPrimitive {
        std::uint16_t color = 0;
        std::int32_t key = 0;
        std::uint8_t layer = 0;
        bool valid = false, target1 = false, target2 = false;
        bool bypass_window = false;
        bool semi = false;  // semi-transparent OBJ (gba_blend.h)
    };
    struct OverlayPixel {
        // Native authored overlay over composed BGs, before hardware OBJs.
        std::uint16_t color = 0;
        std::uint8_t alpha_q4 = 0;
    };
    struct AffineSampling {
        // Same fixed-point coefficient/inter-row interpolation units as the
        // existing HD affine job; zero deltas mean the captured row is fixed.
        bool high_resolution = false, filter = false, high_resolution_filter = false;
        std::int64_t x = 0, v = 0, pa = 0, pc = 0;
        std::int64_t dx = 0, dv = 0, dpa = 0, dpc = 0;
    };
    struct RowPolicy {
        unsigned native_left = 0;
        bool authoritative_windows = false;
        bool has_tilemap_provider = false, authored_margin_layers = false;
        bool native_obj_clip = false;
        // Margin dots of world objects outside [left, right) are not drawn.
        bool world_bounds = false;
        std::int32_t world_left = 0, world_right = 0;
        bool black_row = false;
        bool pillarbox = false, pillarbox_left = false, pillarbox_right = false;
        // Each row is either empty (identity/no primitive), or exactly
        // geometry.width elements. The row remains independent of callbacks.
        std::array<BackgroundRow, 4> backgrounds;
        std::vector<WindowSample> windows;
        std::array<ObjectPlacement, 128> objects{};
        std::array<AffineSampling, 2> affine{};
        std::vector<PixelPrimitive> margin_objects, ui;
        std::vector<OverlayPixel> overlay;
        // Authored foreign framebuffer is a BG primitive, not a precomposited
        // hardware row. Hardware HUD texels/OBJs still belong to the backend.
        bool foreign_background = false;
        std::vector<std::uint16_t> foreign_pixels;
    };
    struct Line {
        // Output row is native_y + geometry.top. Rows are ordered by capture,
        // not screen position: authored vertical margins are captured at y=0.
        std::int32_t native_y = 0;
        std::uint16_t dispcnt = 0;
        std::array<std::uint8_t, 0x60> io{};
        std::array<std::uint8_t, 1024> oam{}, palette{};
        GbaDrawMemory::Delta memory;
        RowPolicy policy;
    };
    const Geometry& geometry() const { return geometry_; }
    unsigned width() const { return geometry_.width; }
    unsigned height() const { return geometry_.height; }
    unsigned scale() const { return geometry_.scale; }
    unsigned sampled_width() const { return width() * scale(); }
    unsigned sampled_height() const { return height() * scale(); }
    std::span<const Line> lines() const { return lines_; }
    std::size_t payload_bytes() const {
        std::size_t result = 0;
        for (const auto& line : lines_) result += line.memory.payload.size();
        return result;
    }
private:
    friend class GbaNativeDrawBuilder;
    GbaNativeDrawFrame() = default;
    Geometry geometry_;
    std::vector<Line> lines_;
};

class GbaNativeDrawBuilder {
public:
    void configure(GbaNativeDrawFrame::Geometry geometry) {
        if (geometry.width < GbaNativeDrawFrame::kWidth ||
            geometry.height < GbaNativeDrawFrame::kLines || !geometry.scale ||
            geometry.left + GbaNativeDrawFrame::kWidth > geometry.width ||
            geometry.top + GbaNativeDrawFrame::kLines > geometry.height)
            throw std::invalid_argument("invalid native frame geometry");
        reset(); geometry_ = geometry;
    }
    bool capture_row(int native_y, std::uint16_t dispcnt,
                 std::span<const std::uint8_t> io,
                 std::span<const std::uint8_t> oam,
                 std::span<const std::uint8_t> palette,
                 std::span<const std::uint8_t> vram,
                 GbaDrawMemory& memory,
                 GbaNativeDrawFrame::RowPolicy policy = {}) {
        if (native_y < -int(geometry_.top) ||
            native_y >= int(geometry_.height - geometry_.top) ||
            io.size() < 0x60 || oam.size() != 1024 || palette.size() != 1024 ||
            vram.size() != GbaDrawMemory::kVramBytes) return false;
        for (const auto& row : lines_) if (row.native_y == native_y) return false;
        if (lines_.empty()) {
            lines_.reserve(geometry_.height);
            memory.invalidate(); // Every retained frame is self-contained.
        }
        GbaNativeDrawFrame::Line line;
        line.native_y = native_y;
        line.dispcnt = dispcnt;
        std::copy_n(io.begin(), line.io.size(), line.io.begin());
        std::copy(oam.begin(), oam.end(), line.oam.begin());
        std::copy(palette.begin(), palette.end(), line.palette.begin());
        line.memory = memory.publish(vram);
        line.policy = std::move(policy);
        lines_.push_back(std::move(line));
        if (native_y >= 0 && native_y < int(GbaNativeDrawFrame::kLines)) ++native_rows_;
        return true;
    }
    bool capture(unsigned y, std::uint16_t dispcnt,
                 std::span<const std::uint8_t> io,
                 std::span<const std::uint8_t> oam,
                 std::span<const std::uint8_t> palette,
                 std::span<const std::uint8_t> vram,
                 GbaDrawMemory& memory) {
        if (!y && !lines_.empty()) reset();
        return capture_row(int(y), dispcnt, io, oam, palette, vram, memory);
    }
    std::shared_ptr<const GbaNativeDrawFrame> snapshot() const {
        auto frame = std::shared_ptr<GbaNativeDrawFrame>(new GbaNativeDrawFrame);
        frame->geometry_ = geometry_; frame->lines_ = lines_; return frame;
    }
    std::shared_ptr<const GbaNativeDrawFrame> finish() {
        if (native_rows_ != GbaNativeDrawFrame::kLines || lines_.size() != geometry_.height) return {};
        auto frame = std::shared_ptr<GbaNativeDrawFrame>(new GbaNativeDrawFrame);
        frame->geometry_ = geometry_;
        frame->lines_ = std::move(lines_);
        native_rows_ = 0;
        return frame;
    }
    void reset() { lines_.clear(); native_rows_ = 0; }
    std::span<const GbaNativeDrawFrame::Line> lines() const { return lines_; }
private:
    GbaNativeDrawFrame::Geometry geometry_;
    std::vector<GbaNativeDrawFrame::Line> lines_;
    unsigned native_rows_ = 0;
};

} // namespace gba

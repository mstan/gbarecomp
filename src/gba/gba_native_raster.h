#pragma once

#include <cstdint>
#include <span>

namespace gba {

// Portable hardware primitives used by owned native draw jobs. All memory
// belongs to the immutable job being consumed; no bus or provider is called.
struct NativeRasterMemory {
    std::span<const std::uint8_t> io, vram, oam, palette;
};

struct NativeRasterPixel {
    std::uint16_t color = 0;
    int key = 0x7fffffff;
    unsigned layer = 5;
    bool target1 = false, target2 = false, valid = false;
    bool semi = false;  // semi-transparent OBJ (gba_blend.h)
};
struct NativeAffineCoordinates { std::int64_t u = 0, v = 0; }; // Q8 texel position

// Coordinates are signed Q8, relative to the original viewport. Text and
// bitmap samples retain their original texels; affine inputs may be finer.
NativeRasterPixel native_background_pixel(const NativeRasterMemory&, unsigned layer,
    std::int64_t x_q8, std::int64_t y_q8, int tile_entry_override = -1,
    bool filtering = false, const NativeAffineCoordinates* affine_coordinates = nullptr);

// Placement is supplied by the captured presentation policy. Hardware-only
// jobs pass the signed OAM position and scale256. Mode2 is an OBJ stencil.
// *covered reports a dot inside the OBJ area even when its texel is transparent
// (gba_blend.h, cover_object); the result is valid only for an opaque texel.
NativeRasterPixel native_object_pixel(const NativeRasterMemory&, unsigned object,
    int x, int y, int origin_x, int origin_y, unsigned scale256 = 256,
    unsigned* object_mode = nullptr, bool* covered = nullptr);

void native_insert_pixel(NativeRasterPixel& top, NativeRasterPixel& second,
                         NativeRasterPixel candidate);
std::uint16_t native_resolve_pixel(const NativeRasterMemory&,
    const NativeRasterPixel& top, const NativeRasterPixel& second);
unsigned native_window_control(const NativeRasterMemory&, int x, int y, bool object_window,
                               bool* rectangular = nullptr);
void native_write_rgb(std::uint16_t color, std::uint8_t* destination);
struct GbaUiLayerJob;
struct GbaUiLayerOutput;
bool render_native_ui_layers(const GbaUiLayerJob&, const GbaUiLayerOutput&);

} // namespace gba

#include "gba_native_raster.h"
#include "gba_color.h"
#include "gba_blend.h"
#include <algorithm>

namespace gba {
namespace {
unsigned byte(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return offset < bytes.size() ? bytes[offset] : 0;
}
unsigned half(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return byte(bytes, offset) | (byte(bytes, offset + 1) << 8);
}
int signed_half(std::span<const std::uint8_t> bytes, std::size_t offset) {
    const int value = half(bytes, offset);
    return value >= 32768 ? value - 65536 : value;
}
int reference(std::span<const std::uint8_t> bytes, std::size_t offset) {
    const int value = half(bytes, offset) | ((half(bytes, offset + 2) & 4095) << 16);
    return value >= 134217728 ? value - 268435456 : value;
}
std::int64_t floor_div(std::int64_t value, std::int64_t divisor) {
    return value >= 0 ? value / divisor : -((-value + divisor - 1) / divisor);
}
bool inside_window(int coordinate, unsigned value, int limit) {
    const int first = (value >> 8) & 255;
    int last = value & 255;
    if (last > limit || first > last) last = limit;
    return coordinate >= first && coordinate < last;
}
NativeRasterPixel pixel(const NativeRasterMemory& m, unsigned layer,
                         unsigned color, int key, bool semi = false) {
    const unsigned blend = half(m.io, 0x50);
    // target1 is the BLDCNT bit only; callers apply the window effect flag.
    return {static_cast<std::uint16_t>(color), key, layer,
        bool(blend & (1u << layer)), bool(blend & (0x100u << layer)), true, semi};
}
}

NativeRasterPixel native_background_pixel(const NativeRasterMemory& m, unsigned layer,
    std::int64_t x_q8, std::int64_t y_q8, int entry_override, bool filtering,
    const NativeAffineCoordinates* affine_coordinates) {
    if (layer >= 4) return {};
    const unsigned display = half(m.io, 0), mode = display & 7;
    if (!(display & (0x100u << layer))) return {};
    const unsigned cnt = half(m.io, 8 + layer * 2);
    if (cnt & 64) {
        const unsigned mosaic = half(m.io, 0x4c);
        const auto horizontal = std::int64_t((mosaic & 15) + 1) * 256;
        const auto vertical = std::int64_t(((mosaic >> 4) & 15) + 1) * 256;
        x_q8 = floor_div(x_q8, horizontal) * horizontal;
        y_q8 = floor_div(y_q8, vertical) * vertical;
    }
    const int key = (cnt & 3) * 256 + 128 + layer;
    const unsigned character = ((cnt >> 2) & 3) * 16384;
    const unsigned screen = ((cnt >> 8) & 31) * 2048;
    if (mode == 0 || (mode == 1 && layer < 2)) {
        const unsigned size = (cnt >> 14) & 3;
        const unsigned width = size & 1 ? 512 : 256, height = size & 2 ? 512 : 256;
        const unsigned x = (floor_div(x_q8, 256) + (half(m.io, 16 + layer * 4) & 511)) & (width - 1);
        const unsigned y = (floor_div(y_q8, 256) + (half(m.io, 18 + layer * 4) & 511)) & (height - 1);
        const unsigned cx = x / 8, cy = y / 8;
        const unsigned map = screen + (cx / 32 + (cy / 32) * (width / 256)) * 2048 + ((cy & 31) * 32 + (cx & 31)) * 2;
        if (entry_override < 0 && map + 1 >= m.vram.size()) return {};
        const unsigned entry = entry_override >= 0 ? unsigned(entry_override) : half(m.vram, map);
        unsigned px = x & 7, py = y & 7;
        if (entry & 1024) px = 7 - px;
        if (entry & 2048) py = 7 - py;
        const bool color256 = cnt & 128;
        const unsigned offset = character + (entry & 1023) * (color256 ? 64 : 32) + py * (color256 ? 8 : 4) + (color256 ? px : px / 2);
        if (offset >= m.vram.size()) return {};
        unsigned index = byte(m.vram, offset);
        if (!color256) index = (index >> ((px & 1) * 4)) & 15;
        if (!index) return {};
        if (!color256) index |= ((entry >> 12) & 15) << 4;
        return pixel(m, layer, half(m.palette, index * 2), key);
    }
    const bool affine = (mode == 1 && layer == 2) || (mode == 2 && layer >= 2);
    const bool bitmap = mode >= 3 && mode <= 5 && layer == 2;
    if (!affine && !bitmap) return {};
    const unsigned base = 32 + (layer - 2) * 16;
    const std::int64_t u = affine_coordinates ? affine_coordinates->u * 256 : std::int64_t(reference(m.io, base + 8)) * 256 +
        y_q8 * signed_half(m.io, base + 2) + x_q8 * signed_half(m.io, base);
    const std::int64_t v = affine_coordinates ? affine_coordinates->v * 256 : std::int64_t(reference(m.io, base + 12)) * 256 +
        y_q8 * signed_half(m.io, base + 6) + x_q8 * signed_half(m.io, base + 4);
    int tx = int(floor_div(u, 65536)), ty = int(floor_div(v, 65536));
    if (affine) {
        const int size = 128 << ((cnt >> 14) & 3);
        auto sample = [&](int x, int y, unsigned& color) {
            if (cnt & 8192) { x &= size - 1; y &= size - 1; }
            else if (x < 0 || y < 0 || x >= size || y >= size) return false;
            const unsigned map = screen + (y / 8) * (size / 8) + x / 8;
            if (map >= m.vram.size()) return false;
            const unsigned offset = character + byte(m.vram, map) * 64 + (y & 7) * 8 + (x & 7);
            if (offset >= m.vram.size()) return false;
            const unsigned index = byte(m.vram, offset);
            if (!index) return false;
            color = half(m.palette, index * 2); return true;
        };
        unsigned c00 = 0;
        if (!sample(tx, ty, c00)) return {};
        if (filtering) {
            unsigned c10 = 0, c01 = 0, c11 = 0;
            if (sample(tx + 1, ty, c10) && sample(tx, ty + 1, c01) && sample(tx + 1, ty + 1, c11)) {
                const auto fx = unsigned(floor_div(u, 256)) & 255;
                const auto fy = unsigned(floor_div(v, 256)) & 255;
                unsigned blended = 0;
                for (unsigned shift : {0u, 5u, 10u}) {
                    const unsigned a = ((c00 >> shift) & 31) * (256 - fx) + ((c10 >> shift) & 31) * fx;
                    const unsigned b = ((c01 >> shift) & 31) * (256 - fx) + ((c11 >> shift) & 31) * fx;
                    blended |= ((a * (256 - fy) + b * fy + 32768) >> 16) << shift;
                }
                c00 = blended;
            }
        }
        return pixel(m, layer, c00, key);
    }
    const int width = mode == 5 ? 160 : 240, height = mode == 5 ? 128 : 160;
    if (tx < 0 || ty < 0 || tx >= width || ty >= height) return {};
    const unsigned offset = (mode != 3 && (display & 16) ? 40960 : 0) + (ty * width + tx) * (mode == 4 ? 1 : 2);
    if (offset + (mode == 4 ? 0 : 1) >= m.vram.size()) return {};
    if (mode == 4) {
        const unsigned index = byte(m.vram, offset);
        if (!index) return {};
        return pixel(m, layer, half(m.palette, index * 2), key);
    }
    return pixel(m, layer, half(m.vram, offset), key);
}

NativeRasterPixel native_object_pixel(const NativeRasterMemory& m, unsigned object,
    int x, int y, int sx, int sy, unsigned scale256, unsigned* object_mode, bool* covered) {
    if (covered) *covered = false;
    if (object >= 128 || !scale256) return {};
    const unsigned base = object * 8;
    const unsigned a0 = half(m.oam, base), a1 = half(m.oam, base + 2), a2 = half(m.oam, base + 4);
    const bool affine = a0 & 256, doubled = a0 & 512;
    const unsigned mode = (a0 >> 10) & 3, shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;
    if (object_mode) *object_mode = mode;
    if ((!affine && doubled) || mode == 3 || shape == 3) return {};
    constexpr unsigned dimensions[3][4][2] = {
        {{8,8},{16,16},{32,32},{64,64}},
        {{16,8},{32,8},{32,16},{64,32}},
        {{8,16},{8,32},{16,32},{32,64}}};
    const int width = dimensions[shape][size][0], height = dimensions[shape][size][1];
    int px = x - sx, py = y - sy;
    if (affine) {
        const int bw = width * (doubled ? 2 : 1), bh = height * (doubled ? 2 : 1);
        if (px < 0 || py < 0 || px >= bw || py >= bh) return {};
        if (a0 & 4096) {
            const unsigned mosaic = half(m.io, 0x4c);
            const int horizontal = ((mosaic >> 8) & 15) + 1;
            const int vertical = ((mosaic >> 12) & 15) + 1;
            px = std::clamp(int(floor_div(x, horizontal)) * horizontal - sx, 0, bw - 1);
            py = std::clamp(int(floor_div(y, vertical)) * vertical - sy, 0, bh - 1);
        }
        const int dx = px - bw / 2, dy = py - bh / 2;
        const unsigned group = ((a1 >> 9) & 31) * 32;
        px = int(floor_div(std::int64_t(signed_half(m.oam, group + 6)) * dx + std::int64_t(signed_half(m.oam, group + 14)) * dy, 256)) + width / 2;
        py = int(floor_div(std::int64_t(signed_half(m.oam, group + 22)) * dx + std::int64_t(signed_half(m.oam, group + 30)) * dy, 256)) + height / 2;
    } else {
        const unsigned draw_w = std::max(1u, (unsigned(width) * scale256 + 128) / 256);
        const unsigned draw_h = std::max(1u, (unsigned(height) * scale256 + 128) / 256);
        if (px < 0 || py < 0 || unsigned(px) >= draw_w || unsigned(py) >= draw_h) return {};
        if (a0 & 4096) {
            const unsigned mosaic = half(m.io, 0x4c);
            const int horizontal = ((mosaic >> 8) & 15) + 1;
            const int vertical = ((mosaic >> 12) & 15) + 1;
            px = std::clamp(int(floor_div(x, horizontal)) * horizontal - sx, 0, int(draw_w) - 1);
            py = std::clamp(int(floor_div(y, vertical)) * vertical - sy, 0, int(draw_h) - 1);
        }
        px = int(((std::uint64_t(px) * 2 + 1) * width) / (std::uint64_t(draw_w) * 2));
        py = int(((std::uint64_t(py) * 2 + 1) * height) / (std::uint64_t(draw_h) * 2));
        if (a1 & 4096) px = width - 1 - px;
        if (a1 & 8192) py = height - 1 - py;
    }
    if (px < 0 || py < 0 || px >= width || py >= height) return {};
    unsigned tile = a2 & 1023;
    const unsigned display = half(m.io, 0);
    if ((display & 7) >= 3 && tile < 512) return {};
    const bool color256 = a0 & 8192;
    if (display & 64) tile += ((py / 8) * (width / 8) + px / 8) * (color256 ? 2 : 1);
    else tile += (py / 8) * 32 + (px / 8) * (color256 ? 2 : 1);
    const unsigned offset = 65536 + tile * 32 + (py & 7) * (color256 ? 8 : 4) + (color256 ? (px & 7) : (px & 7) / 2);
    if (offset >= m.vram.size()) return {};
    unsigned index = byte(m.vram, offset);
    if (!color256) index = (index >> ((px & 1) * 4)) & 15;
    if (covered) *covered = true;
    if (!index) return {};
    if (!color256) index |= ((a2 >> 12) & 15) << 4;
    return pixel(m, 4, half(m.palette, 512 + index * 2), ((a2 >> 10) & 3) * 256 + object, mode == 1);
}

void native_insert_pixel(NativeRasterPixel& top, NativeRasterPixel& second, NativeRasterPixel candidate) {
    if (!candidate.valid) return;
    blend::insert(top, second, candidate);
}
std::uint16_t native_resolve_pixel(const NativeRasterMemory& m,
    const NativeRasterPixel& top, const NativeRasterPixel& second) {
    const unsigned effect = (half(m.io, 0x50) >> 6) & 3;
    switch (blend::select(effect, top.target1, top.semi, second.valid && second.target2)) {
    case blend::Op::Alpha: {
        const unsigned alpha = half(m.io, 0x52);
        return color::blend_alpha_gba555(top.color, second.color, alpha & 31, (alpha >> 8) & 31);
    }
    case blend::Op::Brighten: return color::brighten_gba555(top.color, half(m.io, 0x54) & 31);
    case blend::Op::Darken: return color::darken_gba555(top.color, half(m.io, 0x54) & 31);
    case blend::Op::None: break;
    }
    return top.color;
}
unsigned native_window_control(const NativeRasterMemory& m, int x, int y, bool object_window, bool* rectangular) {
    const unsigned display = half(m.io, 0);
    if (rectangular) *rectangular = false;
    if (!(display & 0xe000)) return 63;
    if ((display & 8192) && inside_window(y, half(m.io, 0x44), 160) && inside_window(x, half(m.io, 0x40), 240)) {
        if (rectangular) *rectangular = true;
        return half(m.io, 0x48) & 63;
    }
    if ((display & 16384) && inside_window(y, half(m.io, 0x46), 160) && inside_window(x, half(m.io, 0x42), 240)) {
        if (rectangular) *rectangular = true;
        return (half(m.io, 0x48) >> 8) & 63;
    }
    return (half(m.io, 0x4a) >> (object_window && (display & 32768) ? 8 : 0)) & 63;
}
void native_write_rgb(std::uint16_t color, std::uint8_t* destination) {
    for (unsigned component = 0; component < 3; ++component) {
        const unsigned value = (color >> (component * 5)) & 31;
        destination[component] = (value << 3) | (value >> 2);
    }
}
} // namespace gba

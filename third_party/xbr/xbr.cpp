// SPDX-License-Identifier: MIT
/*
   Hyllian's xBR-lv2 Shader, ported to portable C++.

   Copyright (C) 2011-2016 Hyllian - sergiogdb@gmail.com

   Permission is hereby granted, free of charge, to any person obtaining a copy
   of this software and associated documentation files (the "Software"), to deal
   in the Software without restriction, including without limitation the rights
   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
   copies of the Software, and to permit persons to whom the Software is
   furnished to do so, subject to the following conditions:

   The above copyright notice and this permission notice shall be included in
   all copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
   THE SOFTWARE.

   Incorporates some of the ideas from SABR shader. Thanks to Joshua Street.
*/
// Port of upstream/xbr-lv2.glsl with its default parameters (corner rule C,
// smooth tips). The shader decides per output pixel; every decision that only
// depends on the source pixel is made once here, and the straight-line weights
// of the sixteen output positions are tabulated. Luma and every comparison use
// exact integers in units of 1/255000 of the shader's scale, so ties, which are
// common with the console's 32 levels per component, resolve the same everywhere.
#include "xbr.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace gbarecomp {
namespace {
constexpr int kPad = 2;
constexpr unsigned kScale = XbrScaler::kScale;
constexpr unsigned kCells = kScale * kScale;
constexpr std::int32_t kUnit = 255000;
constexpr std::int32_t kEqThreshold = 15 * kUnit;
constexpr std::int32_t kLv2Coefficient = 2;
enum Rule : unsigned { kTip = 1, kDiagonal = 2, kShallow = 4, kSteep = 8 };

inline std::int32_t df(std::int32_t a, std::int32_t b) { return a < b ? b - a : a - b; }
inline bool eq(std::int32_t a, std::int32_t b) { return df(a, b) <= kEqThreshold; }
inline bool neq(std::int32_t a, std::int32_t b) { return !eq(a, b); }
inline std::int32_t luma(std::uint32_t pixel) {
    return std::int32_t(pixel >> 16 & 255u) * 14352 + std::int32_t(pixel >> 8 & 255u) * 28176 +
           std::int32_t(pixel & 255u) * 5472;
}

// Blend weight of each output position for each rotation and rule combination.
struct Weights {
    float value[4][16][kCells];
    Weights() {
        // Line equations A*y + B*x compared with C, one column per rotation.
        constexpr float ao[4] = {1, -1, -1, 1}, bo[4] = {1, 1, -1, -1}, co[4] = {1.5f, 0.5f, -0.5f, 0.5f};
        constexpr float bx[4] = {0.5f, 2, -0.5f, -2}, cx[4] = {1, 1, -0.5f, 0};
        constexpr float by[4] = {2, 0.5f, -2, -0.5f}, cy[4] = {2, 0, -1, 0.5f};
        constexpr float third = 1.0f / 3.0f, sixth = 0.5f / 3.0f;
        constexpr float shallow[4] = {sixth, third, sixth, third};
        constexpr float steep[4] = {third, sixth, third, sixth};
        const auto ramp = [](float distance, float delta) {
            return std::clamp((distance + delta) / (2.0f * delta), 0.0f, 1.0f);
        };
        for (unsigned cell = 0; cell < kCells; ++cell) {
            const float x = (float(cell % kScale) + 0.5f) / kScale;
            const float y = (float(cell / kScale) + 0.5f) / kScale;
            for (unsigned r = 0; r < 4; ++r) {
                const float line = ao[r] * y + bo[r] * x;
                const float weight[4] = {
                    ramp(line - co[r] - 0.25f, third),
                    ramp(line - co[r], third),
                    ramp(ao[r] * y + bx[r] * x - cx[r], shallow[r]),
                    ramp(ao[r] * y + by[r] * x - cy[r], steep[r])};
                for (unsigned rules = 0; rules < 16; ++rules) {
                    float best = 0.0f;
                    for (unsigned bit = 0; bit < 4; ++bit)
                        if (rules >> bit & 1u) best = std::max(best, weight[bit]);
                    value[r][rules][cell] = best;
                }
            }
        }
    }
};

// Blends work on 0 to 255 component values; the shader's 0 to 1 range only
// scales them.
struct Color { float r, g, b; };
inline Color unpack(std::uint32_t pixel) {
    return {float(pixel >> 16 & 255u), float(pixel >> 8 & 255u), float(pixel & 255u)};
}
inline Color mix(const Color& a, const Color& b, float t) {
    const float s = 1.0f - t;
    return {a.r * s + b.r * t, a.g * s + b.g * t, a.b * s + b.b * t};
}
inline float distance(const Color& a, const Color& b) {
    return std::fabs(a.r - b.r) + std::fabs(a.g - b.g) + std::fabs(a.b - b.b);
}
inline std::uint32_t pack(const Color& c) {
    return 0xff000000u | std::uint32_t(c.r + 0.5f) << 16 |
           std::uint32_t(c.g + 0.5f) << 8 | std::uint32_t(c.b + 0.5f);
}
}

struct XbrScaler::Work {
    std::vector<std::uint32_t> pixels;
    std::vector<std::int32_t> luma;
};
XbrScaler::XbrScaler() : work_(new Work) {}
XbrScaler::~XbrScaler() { delete work_; }

void XbrScaler::scale(const std::uint32_t* source, std::uint32_t* destination,
                      unsigned width, unsigned height) {
    static const Weights weights;
    if (!width || !height) return;
    const std::ptrdiff_t stride = std::ptrdiff_t(width) + 2 * kPad;
    const std::size_t total = std::size_t(stride) * (std::size_t(height) + 2 * kPad);
    work_->pixels.resize(total);
    work_->luma.resize(total);
    for (std::ptrdiff_t y = 0; y < std::ptrdiff_t(height) + 2 * kPad; ++y) {
        const auto row = std::clamp<std::ptrdiff_t>(y - kPad, 0, std::ptrdiff_t(height) - 1);
        const std::uint32_t* in = source + row * std::ptrdiff_t(width);
        std::uint32_t* out = work_->pixels.data() + y * stride;
        std::fill_n(out, kPad, in[0]);
        std::copy_n(in, width, out + kPad);
        std::fill_n(out + kPad + width, kPad, in[width - 1]);
    }
    for (std::size_t i = 0; i < total; ++i) work_->luma[i] = luma(work_->pixels[i]);

    // Offsets from the centre pixel, one column per 90 degree rotation.
    const std::ptrdiff_t s = stride;
    const std::ptrdiff_t oB[4] = {-s, -1, s, 1}, oC[4] = {1 - s, -1 - s, s - 1, s + 1};
    const std::ptrdiff_t oI4[4] = {2 + s, 1 - 2 * s, -2 - s, 2 * s - 1};
    const std::ptrdiff_t oI5[4] = {1 + 2 * s, 2 - s, -1 - 2 * s, s - 2};
    const std::ptrdiff_t oH5[4] = {2 * s, 2, -2 * s, -2};

    const std::size_t out_stride = std::size_t(width) * kScale;
    for (unsigned y = 0; y < height; ++y) {
        const std::uint32_t* p = work_->pixels.data() + (y + kPad) * stride + kPad;
        const std::int32_t* l = work_->luma.data() + (y + kPad) * stride + kPad;
        std::uint32_t* out = destination + std::size_t(y) * kScale * out_stride;
        for (unsigned x = 0; x < width; ++x, ++p, ++l, out += kScale) {
            const std::int32_t e = *l;
            const std::int32_t b[4] = {l[oB[0]], l[oB[1]], l[oB[2]], l[oB[3]]};
            const float* blend[4];
            Color toward[4];
            unsigned active = 0;
            // Rotations 0 to 3 test the corners right/below, above/right,
            // left/above and below/left of the centre.
            for (unsigned r = 0; r < 4; ++r) {
                const std::int32_t f = b[(r + 3) & 3], h = b[(r + 2) & 3];
                if (e == f || e == h) continue;
                const std::int32_t above = b[r], d = b[(r + 1) & 3];
                const std::int32_t c = l[oC[r]], g = l[oC[(r + 2) & 3]], i = l[oC[(r + 3) & 3]];
                const std::int32_t i4 = l[oI4[r]], i5 = l[oI5[r]];
                const std::int32_t h5 = l[oH5[r]], f4 = l[oH5[(r + 1) & 3]];
                const std::int32_t wd1 = df(e, c) + df(e, g) + df(i, h5) + df(i, f4) + 4 * df(h, f);
                const std::int32_t wd2 = df(h, d) + df(h, i5) + df(f, i4) + df(f, above) + 4 * df(e, i);
                if (wd1 > wd2) continue;
                unsigned rules = kTip;
                if (wd1 + kUnit / 10 <= wd2 &&
                    ((neq(f, above) && neq(f, c)) || (neq(h, d) && neq(h, g)) ||
                     (eq(e, i) && ((neq(f, f4) && neq(f, i4)) || (neq(h, h5) && neq(h, i5)))) ||
                     eq(e, g) || eq(e, c))) {
                    rules |= kDiagonal;
                    const std::int32_t fg = df(f, g), hc = df(h, c);
                    if (e != g && d != g && kLv2Coefficient * fg <= hc) rules |= kShallow;
                    if (e != c && above != c && kLv2Coefficient * hc <= fg) rules |= kSteep;
                }
                blend[r] = weights.value[r][rules];
                toward[r] = unpack(p[df(e, f) <= df(e, h) ? oB[(r + 3) & 3] : oB[(r + 2) & 3]]);
                active |= 1u << r;
            }
            const std::uint32_t centre = 0xff000000u | *p;
            if (!active) {
                for (unsigned sy = 0; sy < kScale; ++sy)
                    std::fill_n(out + sy * out_stride, kScale, centre);
                continue;
            }
            const Color ce = unpack(*p);
            for (unsigned cell = 0; cell < kCells; ++cell) {
                // Opposite corners share a result; the stronger change wins.
                Color first = ce, second = ce;
                bool changed = false;
                for (unsigned r = 0; r < 4; ++r) {
                    if (!(active >> r & 1u)) continue;
                    const float t = blend[r][cell];
                    if (t == 0.0f) continue;
                    Color& target = r & 1u ? second : first;
                    target = mix(target, toward[r], t);
                    changed = true;
                }
                out[cell / kScale * out_stride + cell % kScale] = !changed ? centre :
                    pack(distance(ce, first) <= distance(ce, second) ? second : first);
            }
        }
    }
}
}

// SPDX-License-Identifier: MIT
/*
   ScaleFX by Sp00kyFox, 2017-03-01, ported to portable C++.

   Copyright (c) 2016 Sp00kyFox - ScaleFX@web.de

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
*/
// Port of upstream/scalefx-pass0.glsl to scalefx-pass4.glsl with their default
// parameters (threshold 0.5, anti-aliased and corner filtering on). The four
// analysis passes keep their results in plain arrays: packed edge bits replace
// the fractions the shaders store in eight-bit textures.
#include "scalefx.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace gbarecomp {
namespace {
constexpr float kThreshold = 0.5f;
constexpr std::ptrdiff_t kEdgePad = 3;

// Four values per pixel. Metrics: distance to the pixels up-left, up, up-right
// and right. Strengths: corners up-left, up-right, down-right and down-left.
struct Quad { float x, y, z, w; };

// Component values as the shader samples them.
struct Levels {
    float value[256];
    constexpr Levels() : value() {
        for (int i = 0; i < 256; ++i) value[i] = float(i) / 255.0f;
    }
};
constexpr Levels kLevels;

// http://www.compuphase.com/cmetric.htm
inline float distance(std::uint32_t a, std::uint32_t b) {
    if (((a ^ b) & 0xffffffu) == 0) return 0.0f;
    const float* level = kLevels.value;
    const float ar = level[a >> 16 & 255u], br = level[b >> 16 & 255u];
    const float r = 0.5f * (ar + br), dr = ar - br;
    const float dg = level[a >> 8 & 255u] - level[b >> 8 & 255u];
    const float db = level[a & 255u] - level[b & 255u];
    return std::sqrt((2.0f + r) * dr * dr + 4.0f * dg * dg + (3.0f - r) * db * db) / 3.0f;
}

inline float strength(float d, float ax, float ay, float bx, float by) {
    if (ax == 0.0f || ay == 0.0f || d >= kThreshold) return 0.0f;
    const float diff = ax - ay;
    const float weight = (kThreshold - d) / kThreshold;
    const float shape = std::clamp((1.0f - d) +
        (std::min(ax, bx) + ax > std::min(ay, by) + ay ? diff : -diff), 0.0f, 1.0f);
    return weight * shape * (ax * ay);
}

// Repeats the outermost interior cells over the padding.
template <typename T>
void extend(std::vector<T>& cells, std::ptrdiff_t width, std::ptrdiff_t height, std::ptrdiff_t pad) {
    const std::ptrdiff_t stride = width + 2 * pad;
    for (std::ptrdiff_t y = 0; y < height; ++y) {
        T* row = cells.data() + (y + pad) * stride;
        std::fill_n(row, pad, row[pad]);
        std::fill_n(row + pad + width, pad, row[pad + width - 1]);
    }
    for (std::ptrdiff_t y = 0; y < pad; ++y) {
        std::copy_n(cells.data() + pad * stride, stride, cells.data() + y * stride);
        std::copy_n(cells.data() + (pad + height - 1) * stride, stride,
                    cells.data() + (pad + height + y) * stride);
    }
}

// Junction of four pixels, clockwise from up-left. Each pixel contributes the
// strength of the corner it points at the junction. The low four bits say which
// corners dominate; the high four add corners that cause no contradiction.
inline std::uint8_t junction(const Quad& a, const Quad& b, const Quad& c, const Quad& d) {
    const float s[4] = {a.z, b.w, c.x, d.y};
    if (s[0] == 0.0f && s[1] == 0.0f && s[2] == 0.0f && s[3] == 0.0f) return 0;
    const float lead[4] = {2.0f * a.z - (a.y + a.w), 2.0f * b.w - (b.z + b.x),
                           2.0f * c.x - (c.w + c.y), 2.0f * d.y - (d.x + d.z)};
    unsigned wins = 0, result = 0;
    for (unsigned k = 0; k < 4; ++k) {
        const float next = lead[(k + 1) & 3], previous = lead[(k + 3) & 3];
        if (lead[k] > 0.0f && ((next <= 0.0f && previous <= 0.0f) ||
                               lead[k] + lead[(k + 2) & 3] > next + previous))
            wins |= 1u << k;
    }
    for (unsigned k = 0; k < 4; ++k) {
        const unsigned next = (k + 1) & 3, across = (k + 2) & 3, previous = (k + 3) & 3;
        if ((wins >> k & 1u) ||
            (!(wins >> next & 1u) && !(wins >> previous & 1u) && s[k] > 0.0f &&
             ((wins >> across & 1u) || s[k] + s[across] > s[next] + s[previous])))
            result |= 1u << k;
    }
    return std::uint8_t(wins | result << 4);
}

// Both diagonal neighbors must differ at least as much as the orthogonal edges.
inline bool clear_corner(float cx, float cy, float ax, float ay, float bx, float by) {
    return cx >= std::max(std::min(ax, ay), std::min(bx, by)) &&
           cy >= std::max(std::min(ax, by), std::min(bx, ay));
}

// Edge bits of one pixel: corners, horizontal edges, vertical edges and
// orientation, four bits each in the order up-left, up-right, down-right,
// down-left.
enum : unsigned { kHorizontal = 4, kVertical = 8, kOrientation = 12, X = 0, Y = 1, Z = 2, W = 3 };
struct Edges {
    unsigned bits;
    bool c(unsigned k) const { return bits >> k & 1u; }
    bool h(unsigned k) const { return bits >> (kHorizontal + k) & 1u; }
    bool v(unsigned k) const { return bits >> (kVertical + k) & 1u; }
    bool o(unsigned k) const { return bits >> (kOrientation + k) & 1u; }
};
// Output pixel sources: the pixel itself, then one and two steps left, right,
// up and down.
enum : unsigned char { E0, D0, D00, F0, F00, B0, B00, H0, H00 };
}

struct ScaleFxScaler::Work {
    std::vector<Quad> metric, corner;
    std::vector<std::uint8_t> junctions;
    std::vector<std::uint16_t> edges;
};
ScaleFxScaler::ScaleFxScaler() : work_(new Work) {}
ScaleFxScaler::~ScaleFxScaler() { delete work_; }

void ScaleFxScaler::scale(const std::uint32_t* source, std::uint32_t* destination,
                          unsigned source_width, unsigned source_height) {
    if (!source_width || !source_height) return;
    const std::ptrdiff_t width = source_width, height = source_height;
    const std::ptrdiff_t s = width + 2, cells = s * (height + 2);
    auto& metric = work_->metric;
    auto& corner = work_->corner;
    auto& junctions = work_->junctions;
    auto& edges = work_->edges;
    metric.resize(std::size_t(cells));
    corner.resize(std::size_t(cells));
    junctions.resize(std::size_t((width + 1) * (height + 1)));

    // Pass 0: color distances.
    for (std::ptrdiff_t y = 0; y < height; ++y) {
        const std::uint32_t* row = source + y * width;
        const std::uint32_t* up = source + std::max<std::ptrdiff_t>(y - 1, 0) * width;
        Quad* out = metric.data() + (y + 1) * s + 1;
        for (std::ptrdiff_t x = 0; x < width; ++x) {
            const std::ptrdiff_t left = std::max<std::ptrdiff_t>(x - 1, 0);
            const std::ptrdiff_t right = std::min(x + 1, width - 1);
            out[x] = {distance(row[x], up[left]), distance(row[x], up[x]),
                      distance(row[x], up[right]), distance(row[x], row[right])};
        }
    }
    extend(metric, width, height, 1);

    // Pass 1: strength of each corner that could be interpolated.
    for (std::ptrdiff_t y = 0; y < height; ++y) {
        const Quad* m = metric.data() + (y + 1) * s + 1;
        Quad* out = corner.data() + (y + 1) * s + 1;
        for (std::ptrdiff_t x = 0; x < width; ++x, ++m) {
            const Quad &d = m[-1], &e = m[0], &h = m[s];
            // Every corner needs a horizontal and a vertical edge at this pixel.
            if ((d.w == 0.0f && e.w == 0.0f) || (e.y == 0.0f && h.y == 0.0f)) {
                out[x] = {};
                continue;
            }
            const Quad &a = m[-s - 1], &b = m[-s], &f = m[1], &g = m[s - 1], &i = m[s + 1];
            out[x] = {strength(d.z, d.w, e.y, a.w, d.y), strength(f.x, e.w, e.y, b.w, f.y),
                      strength(h.z, e.w, h.y, h.w, i.y), strength(h.x, d.w, h.y, g.w, g.y)};
        }
    }
    extend(corner, width, height, 1);

    // Pass 2: resolve corners that meet, then note the edges around each pixel.
    for (std::ptrdiff_t y = 0; y <= height; ++y) {
        const Quad* c = corner.data() + y * s;
        std::uint8_t* out = junctions.data() + y * (width + 1);
        for (std::ptrdiff_t x = 0; x <= width; ++x, ++c)
            out[x] = junction(c[0], c[1], c[s + 1], c[s]);
    }
    const std::ptrdiff_t es = width + 2 * kEdgePad;
    edges.resize(std::size_t(es * (height + 2 * kEdgePad)));
    for (std::ptrdiff_t y = 0; y < height; ++y) {
        const Quad* m = metric.data() + (y + 1) * s + 1;
        const std::uint8_t* j = junctions.data() + y * (width + 1);
        std::uint16_t* out = edges.data() + (y + kEdgePad) * es + kEdgePad;
        for (std::ptrdiff_t x = 0; x < width; ++x, ++m, ++j) {
            const Quad &d = m[-1], &e = m[0], &h = m[s];
            // This pixel is the third, fourth, first and second member of the
            // junctions at its four corners.
            const unsigned jx = j[0], jy = j[1], jz = j[width + 2], jw = j[width + 1];
            const unsigned wins = (jx >> 2 & 1u) | (jy >> 3 & 1u) << 1 | (jz & 1u) << 2 | (jw >> 1 & 1u) << 3;
            const unsigned found = (jx >> 6 & 1u) | (jy >> 7 & 1u) << 1 | (jz >> 4 & 1u) << 2 | (jw >> 5 & 1u) << 3;
            // Drop single pixels and line ends.
            const unsigned both = (found << 1 | found >> 3) & (found >> 1 | found << 3);
            unsigned bits = found & (wins | ~both) & 15u;
            if (d.w != 0.0f || e.w != 0.0f || e.y != 0.0f || h.y != 0.0f) {
                const Quad &a = m[-s - 1], &b = m[-s], &f = m[1], &g = m[s - 1], &i = m[s + 1];
                const bool clear[4] = {clear_corner(d.z, e.x, d.w, e.y, a.w, d.y),
                                       clear_corner(f.x, e.z, e.w, e.y, b.w, f.y),
                                       clear_corner(h.z, i.x, e.w, h.y, h.w, i.y),
                                       clear_corner(h.x, g.z, d.w, h.y, g.w, g.y)};
                const float across[4] = {std::min(d.w, a.w), std::min(e.w, b.w), std::min(e.w, h.w), std::min(d.w, g.w)};
                const float down[4] = {std::min(e.y, d.y), std::min(e.y, f.y), std::min(h.y, i.y), std::min(h.y, g.y)};
                const float side[4] = {d.w, e.w, e.w, d.w}, top[4] = {e.y, e.y, h.y, h.y};
                for (unsigned k = 0; k < 4; ++k) {
                    if (clear[k] && across[k] < down[k]) bits |= 1u << (kHorizontal + k);
                    if (clear[k] && across[k] > down[k]) bits |= 1u << (kVertical + k);
                    if (across[k] + side[k] > down[k] + top[k]) bits |= 1u << (kOrientation + k);
                }
            }
            out[x] = std::uint16_t(bits);
        }
    }
    extend(edges, width, height, kEdgePad);

    // Passes 3 and 4: find the slope each edge belongs to and copy subpixels.
    const std::size_t out_stride = std::size_t(width) * kScale;
    for (std::ptrdiff_t y = 0; y < height; ++y) {
        const std::uint16_t* t = edges.data() + (y + kEdgePad) * es + kEdgePad;
        const std::uint32_t* in = source + y * width;
        std::uint32_t* out = destination + std::size_t(y) * kScale * out_stride;
        for (std::ptrdiff_t x = 0; x < width; ++x, ++t, out += kScale) {
            const std::uint32_t centre = 0xff000000u | in[x];
            // Every rule needs a corner in this pixel or a direct neighbor.
            if (!((t[0] | t[-1] | t[1] | t[-es] | t[es]) & 15u)) {
                for (unsigned sy = 0; sy < kScale; ++sy)
                    std::fill_n(out + sy * out_stride, kScale, centre);
                continue;
            }
            const Edges e{t[0]}, d{t[-1]}, d0{t[-2]}, d1{t[-3]}, f{t[1]}, f0{t[2]}, f1{t[3]};
            const Edges b{t[-es]}, b0{t[-2 * es]}, b1{t[-3 * es]}, h{t[es]}, h0{t[2 * es]}, h1{t[3 * es]};

            // Level 1 corners. "a" results follow a horizontal edge or the
            // left/upper half, "b" results a vertical edge or the other half.
            const bool l1x = e.c(X), l1y = e.c(Y), l1z = e.c(Z), l1w = e.c(W);
            // Level 2 middles.
            const bool l2xa = e.c(X) && e.h(Y) && d.c(Z), l2xb = e.c(Y) && e.h(X) && f.c(W);
            const bool l2ya = e.c(Y) && e.v(Z) && b.c(W), l2yb = e.c(Z) && e.v(Y) && h.c(X);
            const bool l2za = e.c(W) && e.h(Z) && d.c(Y), l2zb = e.c(Z) && e.h(W) && f.c(X);
            const bool l2wa = e.c(X) && e.v(W) && b.c(Z), l2wb = e.c(W) && e.v(X) && h.c(Y);
            // Level 3 corners.
            const bool l3xa = l2xb && d.h(Y) && d.h(X) && f.h(Z), l3xb = l2wb && b.v(W) && b.v(X) && h.v(Z);
            const bool l3ya = l2xa && f.h(X) && f.h(Y) && d.h(W), l3yb = l2yb && b.v(Z) && b.v(Y) && h.v(W);
            const bool l3za = l2za && f.h(W) && f.h(Z) && d.h(X), l3zb = l2ya && h.v(Y) && h.v(Z) && b.v(X);
            const bool l3wa = l2zb && d.h(Z) && d.h(W) && f.h(Y), l3wb = l2wa && h.v(X) && h.v(W) && b.v(Y);
            // Level 4 corners.
            const bool l4xa = d.c(X) && d.h(Y) && e.h(X) && e.h(Y) && f.h(X) && f.h(Y) && d0.c(Z) && d0.h(W);
            const bool l4xb = b.c(X) && b.v(W) && e.v(X) && e.v(W) && h.v(X) && h.v(W) && b0.c(Z) && b0.v(Y);
            const bool l4ya = f.c(Y) && f.h(X) && e.h(Y) && e.h(X) && d.h(Y) && d.h(X) && f0.c(W) && f0.h(Z);
            const bool l4yb = b.c(Y) && b.v(Z) && e.v(Y) && e.v(Z) && h.v(Y) && h.v(Z) && b0.c(W) && b0.v(X);
            const bool l4za = f.c(Z) && f.h(W) && e.h(Z) && e.h(W) && d.h(Z) && d.h(W) && f0.c(X) && f0.h(Y);
            const bool l4zb = h.c(Z) && h.v(Y) && e.v(Z) && e.v(Y) && b.v(Z) && b.v(Y) && h0.c(X) && h0.v(W);
            const bool l4wa = d.c(W) && d.h(Z) && e.h(W) && e.h(Z) && f.h(W) && f.h(Z) && d0.c(Y) && d0.h(X);
            const bool l4wb = h.c(W) && h.v(X) && e.v(W) && e.v(X) && b.v(W) && b.v(X) && h0.c(Y) && h0.v(Z);
            // Level 5 middles.
            const bool l5xa = l4xa && f0.h(X) && f0.h(Y) && d1.h(Z) && d1.h(W);
            const bool l5xb = l4ya && d0.h(Y) && d0.h(X) && f1.h(W) && f1.h(Z);
            const bool l5ya = l4yb && h0.v(Y) && h0.v(Z) && b1.v(W) && b1.v(X);
            const bool l5yb = l4zb && b0.v(Z) && b0.v(Y) && h1.v(X) && h1.v(W);
            const bool l5za = l4wa && f0.h(W) && f0.h(Z) && d1.h(Y) && d1.h(X);
            const bool l5zb = l4za && d0.h(Z) && d0.h(W) && f1.h(X) && f1.h(Y);
            const bool l5wa = l4xb && h0.v(X) && h0.v(W) && b1.v(Z) && b1.v(Y);
            const bool l5wb = l4wb && b0.v(W) && b0.v(X) && h1.v(Y) && h1.v(Z);
            // Level 6 corners.
            const bool l6xa = l5xb && d1.h(Y) && d1.h(X), l6xb = l5wb && b1.v(W) && b1.v(X);
            const bool l6ya = l5xa && f1.h(X) && f1.h(Y), l6yb = l5yb && b1.v(Z) && b1.v(Y);
            const bool l6za = l5za && f1.h(W) && f1.h(Z), l6zb = l5ya && h1.v(Y) && h1.v(Z);
            const bool l6wa = l5zb && d1.h(Z) && d1.h(W), l6wb = l5wa && h1.v(X) && h1.v(W);

            unsigned char tag[9] = {};
            tag[0] = (l1x && e.o(X)) || (l3xa && e.o(Y)) || (l4xa && d.o(X)) || (l6xa && f.o(Y)) ? B0 :
                     l1x || (l3xb && !e.o(W)) || (l4xb && !b.o(X)) || (l6xb && !h.o(W)) ? D0 :
                     l3xa ? F0 : l3xb ? H0 : l4xa ? D00 : l4xb ? B00 : l6xa ? F00 : l6xb ? H00 : E0;
            tag[2] = (l1y && e.o(Y)) || (l3ya && e.o(X)) || (l4ya && f.o(Y)) || (l6ya && d.o(X)) ? B0 :
                     l1y || (l3yb && !e.o(Z)) || (l4yb && !b.o(Y)) || (l6yb && !h.o(Z)) ? F0 :
                     l3ya ? D0 : l3yb ? H0 : l4ya ? F00 : l4yb ? B00 : l6ya ? D00 : l6yb ? H00 : E0;
            tag[8] = (l1z && e.o(Z)) || (l3za && e.o(W)) || (l4za && f.o(Z)) || (l6za && d.o(W)) ? H0 :
                     l1z || (l3zb && !e.o(Y)) || (l4zb && !h.o(Z)) || (l6zb && !b.o(Y)) ? F0 :
                     l3za ? D0 : l3zb ? B0 : l4za ? F00 : l4zb ? H00 : l6za ? D00 : l6zb ? B00 : E0;
            tag[6] = (l1w && e.o(W)) || (l3wa && e.o(Z)) || (l4wa && d.o(W)) || (l6wa && f.o(Z)) ? H0 :
                     l1w || (l3wb && !e.o(X)) || (l4wb && !h.o(W)) || (l6wb && !b.o(X)) ? D0 :
                     l3wa ? F0 : l3wb ? B0 : l4wa ? D00 : l4wb ? H00 : l6wa ? F00 : l6wb ? B00 : E0;

            tag[1] = (l2xa && e.o(X)) || (l2xb && e.o(Y)) || (l5xa && d.o(X)) || (l5xb && f.o(Y)) ? B0 :
                     l2xa ? D0 : l2xb ? F0 : l5xa ? D00 : l5xb ? F00 :
                     e.c(X) && d.c(Z) && e.c(Y) && f.c(W) ? (e.o(X) ? (e.o(Y) ? B0 : F0) : D0) : E0;
            tag[5] = (l2ya && !e.o(Y)) || (l2yb && !e.o(Z)) || (l5ya && !b.o(Y)) || (l5yb && !h.o(Z)) ? F0 :
                     l2ya ? B0 : l2yb ? H0 : l5ya ? B00 : l5yb ? H00 :
                     e.c(Y) && b.c(W) && e.c(Z) && h.c(X) ? (!e.o(Y) ? (!e.o(Z) ? F0 : H0) : B0) : E0;
            tag[7] = (l2za && e.o(W)) || (l2zb && e.o(Z)) || (l5za && d.o(W)) || (l5zb && f.o(Z)) ? H0 :
                     l2za ? D0 : l2zb ? F0 : l5za ? D00 : l5zb ? F00 :
                     e.c(Z) && f.c(X) && e.c(W) && d.c(Y) ? (e.o(Z) ? (e.o(W) ? H0 : D0) : F0) : E0;
            tag[3] = (l2wa && !e.o(X)) || (l2wb && !e.o(W)) || (l5wa && !b.o(X)) || (l5wb && !h.o(W)) ? D0 :
                     l2wa ? B0 : l2wb ? H0 : l5wa ? B00 : l5wb ? H00 :
                     e.c(W) && h.c(Y) && e.c(X) && b.c(Z) ? (!e.o(W) ? (!e.o(X) ? D0 : B0) : H0) : E0;

            for (unsigned cell = 0; cell < 9; ++cell) {
                std::ptrdiff_t sx = x, sy = y;
                switch (tag[cell]) {
                    case D0: sx -= 1; break;
                    case D00: sx -= 2; break;
                    case F0: sx += 1; break;
                    case F00: sx += 2; break;
                    case B0: sy -= 1; break;
                    case B00: sy -= 2; break;
                    case H0: sy += 1; break;
                    case H00: sy += 2; break;
                    default: break;
                }
                sx = std::clamp<std::ptrdiff_t>(sx, 0, width - 1);
                sy = std::clamp<std::ptrdiff_t>(sy, 0, height - 1);
                out[cell / kScale * out_stride + cell % kScale] = 0xff000000u | source[sy * width + sx];
            }
        }
    }
}
}

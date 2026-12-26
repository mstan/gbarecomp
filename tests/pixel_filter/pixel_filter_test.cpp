// Compares the C++ ports with pictures made by the pinned upstream shaders
// (make_reference.cpp), then checks selection and size handling.
#include "pixel_filter_adapter.h"
#include "test_images.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>

using namespace gbarecomp;
using namespace pixel_filter_test;

static void check(bool ok, const std::string& text) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", text.c_str()); std::exit(1); }
}

static std::vector<std::uint8_t> read_reference(const std::string& path, unsigned width, unsigned height) {
    std::ifstream file(path, std::ios::binary);
    std::string magic; unsigned w = 0, h = 0, depth = 0;
    file >> magic >> w >> h >> depth;
    file.get();
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
    check(magic == "P6" && w == width && h == height && depth == 255 &&
          bytes.size() == std::size_t(w) * h * 3, "reference picture " + path);
    return bytes;
}

// True when one of the shader's comparisons for this source pixel is an exact
// tie. Rounding then decides it, and two GPUs already disagree there.
static bool xbr_tie(const Image& image, int x, int y) {
    const auto luma = [&](int dx, int dy) {
        const int sx = std::clamp(x + dx, 0, int(image.width) - 1), sy = std::clamp(y + dy, 0, int(image.height) - 1);
        const std::uint8_t* p = image.rgb.data() + (std::size_t(sy) * image.width + unsigned(sx)) * 3;
        return std::int64_t(p[0]) * 14352 + p[1] * 28176 + p[2] * 5472;  // 255000 per shader unit
    };
    const auto df = [](std::int64_t a, std::int64_t b) { return std::abs(a - b); };
    for (int turn = 0; turn < 4; ++turn) {
        // The corner right of and below the pixel, turned by 90 degrees.
        const auto at = [&](int dx, int dy) {
            for (int i = 0; i < turn; ++i) { const int old = dx; dx = dy; dy = -old; }
            return luma(dx, dy);
        };
        const auto b = at(0, -1), c = at(1, -1), d = at(-1, 0), e = at(0, 0), f = at(1, 0);
        const auto g = at(-1, 1), h = at(0, 1), i = at(1, 1);
        const auto f4 = at(2, 0), i4 = at(2, 1), h5 = at(0, 2), i5 = at(1, 2);
        const auto wd1 = df(e, c) + df(e, g) + df(i, h5) + df(i, f4) + 4 * df(h, f);
        const auto wd2 = df(h, d) + df(h, i5) + df(f, i4) + df(f, b) + 4 * df(e, i);
        if (wd1 == wd2 || wd1 + 25500 == wd2 || df(e, f) == df(e, h) ||
            2 * df(f, g) == df(h, c) || 2 * df(h, c) == df(f, g)) return true;
        for (const auto difference : {df(f, b), df(f, c), df(h, d), df(h, g), df(e, i), df(f, f4),
                                      df(f, i4), df(h, h5), df(h, i5), df(e, g), df(e, c)})
            if (difference == 15 * 255000) return true;
    }
    return false;
}

int main(int argc, char** argv) {
    check(argc == 2, "usage: pixel_filter_tests <reference directory>");
    PixelFilter filter;
    const struct { PixelFilterKind kind; const char* id; int tolerance; } kinds[] = {
        // ScaleFX only copies source colors, so it must match exactly. xBR
        // blends; a GPU may round the last bit of a blend the other way, and
        // may decide an exact tie the other way.
        {PixelFilterKind::ScaleFx, "scalefx", 0}, {PixelFilterKind::Xbr, "xbr", 1}};
    for (const auto& [kind, id, tolerance] : kinds) {
        const unsigned scale = pixel_filter_scale(kind);
        for (const Image& image : {shapes(), dither(), gradients()}) {
            const auto before = image.rgb;
            const std::string name = std::string(id) + "-" + image.name;
            const auto expected = read_reference(std::string(argv[1]) + "/" + name + ".ppm",
                                                 image.width * scale, image.height * scale);
            const std::uint8_t* actual = filter.apply(image.rgb.data(), image.width, image.height, kind);
            check(actual && image.rgb == before, name + " leaves the source picture untouched");
            int worst = 0;
            std::size_t different = 0, ties = 0, wrong = 0, changed = 0;
            for (std::size_t i = 0; i < expected.size(); i += 3) {
                int error = 0;
                for (int c = 0; c < 3; ++c) error = std::max(error, std::abs(int(actual[i + c]) - int(expected[i + c])));
                worst = std::max(worst, error);
                different += error != 0;
                const std::size_t x = i / 3 % (image.width * scale) / scale, y = i / 3 / (image.width * scale) / scale;
                if (error > tolerance) {
                    // The last comparison picks the blend farther from the source pixel.
                    const std::uint8_t* centre = image.rgb.data() + (y * image.width + x) * 3;
                    int balance = 0;
                    for (int c = 0; c < 3; ++c)
                        balance += std::abs(int(actual[i + c]) - centre[c]) - std::abs(int(expected[i + c]) - centre[c]);
                    const bool tie = kind == PixelFilterKind::Xbr &&
                                     (std::abs(balance) <= 3 || xbr_tie(image, int(x), int(y)));
                    ++(tie ? ties : wrong);
                }
                changed += !std::equal(actual + i, actual + i + 3, image.rgb.data() + (y * image.width + x) * 3);
            }
            std::printf("%s: %zu pixels, %zu smoothed, %zu differ from upstream (worst %d, %zu at ties, %zu wrong)\n",
                        name.c_str(), expected.size() / 3, changed, different, worst, ties, wrong);
            check(wrong == 0 && ties * 200 < expected.size() / 3, name + " matches the upstream shader");
            check(changed > 0, name + " smooths edges");
        }
        // A flat picture stays flat at every size, including one pixel.
        for (const auto [w, h] : {std::pair{1u, 1u}, {1u, 7u}, {9u, 1u}, {2u, 3u}}) {
            const Image flat{"flat", w, h, std::vector<std::uint8_t>(std::size_t(w) * h * 3, 173)};
            const std::uint8_t* out = filter.apply(flat.rgb.data(), w, h, kind);
            check(out && std::all_of(out, out + flat.rgb.size() * scale * scale,
                                     [](std::uint8_t v) { return v == 173; }), "flat pictures are unchanged");
        }
        std::uint8_t pixel[3] = {};
        check(!filter.apply(nullptr, 1, 1, kind) && !filter.apply(pixel, 0, 1, kind) &&
              !filter.apply(pixel, std::numeric_limits<unsigned>::max(), 1, kind), "invalid input is rejected");
        check(pixel_filter_from_option(id, PixelFilterKind::Off) == kind, "saved option value");
        set_pixel_filter(kind);
        check(pixel_filter() == kind, "one filter is selected");
    }
    set_pixel_filter(PixelFilterKind::Off);
    std::uint8_t pixel[3] = {};
    check(pixel_filter() == PixelFilterKind::Off && !filter.apply(pixel, 1, 1, PixelFilterKind::Off),
          "off leaves normal pixels");
    check(pixel_filter_from_option("hq2x", PixelFilterKind::Off) == PixelFilterKind::Hq2x &&
          pixel_filter_from_option("hq3x", PixelFilterKind::Off) == PixelFilterKind::Hq3x &&
          pixel_filter_from_option("hq4x", PixelFilterKind::Off) == PixelFilterKind::Hq4x,
          "existing HQ choices keep their values");
    check(pixel_filter_from_option(nullptr, PixelFilterKind::Hq2x) == PixelFilterKind::Hq2x &&
          pixel_filter_from_option("other", PixelFilterKind::Hq2x) == PixelFilterKind::Hq2x,
          "a toggle saved without a choice keeps its filter");
    std::puts("pixel filters: passed");
}

#pragma once
// Synthetic pictures shared by the filter test and the reference generator.
#include <cstdint>
#include <vector>

namespace pixel_filter_test {
struct Image {
    const char* name;
    unsigned width, height;
    std::vector<std::uint8_t> rgb;
    void put(int x, int y, unsigned r, unsigned g, unsigned b) {
        if (x < 0 || y < 0 || x >= int(width) || y >= int(height)) return;
        std::uint8_t* p = rgb.data() + (std::size_t(y) * width + unsigned(x)) * 3;
        // Five-bit components, expanded as the console's palette is.
        p[0] = std::uint8_t(r << 3 | r >> 2);
        p[1] = std::uint8_t(g << 3 | g >> 2);
        p[2] = std::uint8_t(b << 3 | b >> 2);
    }
};

inline Image blank(const char* name, unsigned width, unsigned height) {
    return {name, width, height, std::vector<std::uint8_t>(std::size_t(width) * height * 3)};
}

// Lines of every slope, a disc, an outlined sprite over a patterned layer,
// small text-like dots, and shapes that run off each border and corner.
inline Image shapes() {
    Image image = blank("shapes", 64, 48);
    for (int y = 0; y < 48; ++y)
        for (int x = 0; x < 64; ++x) image.put(x, y, 4, unsigned(8 + y / 4), 28);
    for (int slope = 1; slope <= 6; ++slope)
        for (int i = 0; i < 30; ++i) {
            image.put(i, 2 + slope * 3 + i / slope, 31, 31, 31);
            image.put(34 + i / slope, 47 - i - slope, 28, unsigned(slope * 4), 2);
        }
    for (int y = -8; y <= 8; ++y)
        for (int x = -8; x <= 8; ++x) {
            const int d = x * x + y * y;
            if (d <= 64) image.put(48 + x, 12 + y, 31, d > 44 ? 6 : 24, d > 44 ? 4 : 10);
        }
    static const char* const sprite[] = {
        "...XXXX...", "..XooooX..", ".XoXooXoX.", "XooooooooX", "XoXooooXoX",
        "XooXXXXooX", ".XooooooX.", "..XXooXX..", ".X..XX..X.", "XX......XX"};
    for (int y = 0; y < 14; ++y)
        for (int x = 0; x < 16; ++x)
            image.put(44 + x, 30 + y, (x ^ y) & 1 ? 9 : 12, (x ^ y) & 1 ? 20 : 23, 7);
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 10; ++x) {
            if (sprite[y][x] == 'X') image.put(47 + x, 32 + y, 1, 1, 3);
            if (sprite[y][x] == 'o') image.put(47 + x, 32 + y, 30, 26, 8);
        }
    for (int i = 0; i < 12; ++i) {
        image.put(4 + (i * 5) % 12, 40 + i % 4, 31, 31, 0);
        image.put(i, 11 - i, 2, 2, 2);
        image.put(63 - i, 47 - i / 2, 31, 0, 31);
        image.put(0, 20 + i, 31, 0, 0);
        image.put(63, 20 + i * 2, 0, 31, 0);
        image.put(18 + i, 47, 31, 16, 0);
        image.put(18 + i, 0, 0, 0, 0);
    }
    return image;
}

// Four colors in a fixed pseudorandom order: corners meet in every way.
inline Image dither() {
    static const unsigned colors[4][3] = {{2, 2, 6}, {31, 30, 24}, {24, 6, 5}, {8, 20, 9}};
    Image image = blank("dither", 32, 32);
    std::uint32_t state = 0x2545F491u;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            const unsigned* c = colors[y < 16 ? state >> 30 : state >> 31];
            image.put(x, y, c[0], c[1], c[2]);
        }
    return image;
}

// Soft gradients with small uneven steps, near the thresholds of both filters.
inline Image gradients() {
    Image image = blank("gradients", 32, 32);
    std::uint32_t state = 0x9E3779B9u;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            const unsigned range = y < 16 ? 1 : 3;
            image.put(x, y, unsigned(x + y) / 3 + (state >> 29) % (range + 1),
                      unsigned(x * 2 + y) / 4 + (state >> 20 & 7u) % range,
                      unsigned(31 - (x + 2 * y) / 4) - (state >> 12 & 1u));
        }
    return image;
}
}

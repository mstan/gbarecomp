#pragma once
// SPDX-License-Identifier: MIT
#include <cstdint>

namespace gbarecomp {
// xBR level 2 at 4x. Pixels are 0xAARRGGBB; destination holds 4*width x
// 4*height pixels. Reads past the picture border repeat the border pixel.
class XbrScaler {
public:
    static constexpr unsigned kScale = 4;
    XbrScaler();
    ~XbrScaler();
    XbrScaler(const XbrScaler&) = delete;
    XbrScaler& operator=(const XbrScaler&) = delete;
    void scale(const std::uint32_t* source, std::uint32_t* destination,
               unsigned width, unsigned height);
private:
    struct Work;
    Work* work_;
};
}

#pragma once
// SPDX-License-Identifier: MIT
#include <cstdint>

namespace gbarecomp {
// ScaleFX at its native 3x. Pixels are 0xAARRGGBB; destination holds 3*width x
// 3*height pixels. Every output pixel is one of the source colors. Reads past
// the picture border repeat the border pixel.
class ScaleFxScaler {
public:
    static constexpr unsigned kScale = 3;
    ScaleFxScaler();
    ~ScaleFxScaler();
    ScaleFxScaler(const ScaleFxScaler&) = delete;
    ScaleFxScaler& operator=(const ScaleFxScaler&) = delete;
    void scale(const std::uint32_t* source, std::uint32_t* destination,
               unsigned width, unsigned height);
private:
    struct Work;
    Work* work_;
};
}

#pragma once
#include "pixel_filter.h"
#include "scalefx.h"
#include "xbr.h"
#include <cstdint>
#include <vector>
#if defined(GBARECOMP_ENABLE_HQ2X)
#include "hq2x_filter.h"
#endif

namespace gbarecomp {
// Presentation-only RGB888 adapter. The input is never modified. Returns
// nullptr when off or unavailable, so ordinary presentation continues.
class PixelFilter {
public:
    const std::uint8_t* apply(const std::uint8_t* rgb, unsigned width, unsigned height,
                              PixelFilterKind kind);
private:
#if defined(GBARECOMP_ENABLE_HQ2X)
    Hq2xFilter hqx_;
#endif
    XbrScaler xbr_;
    ScaleFxScaler scalefx_;
    std::vector<std::uint32_t> input_, output_;
    std::vector<std::uint8_t> rgb_;
};
}

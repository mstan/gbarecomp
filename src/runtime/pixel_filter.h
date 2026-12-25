#pragma once

namespace gbarecomp {
// The one optional pixel-art filter applied to the finished picture. Exactly
// one value is selected at a time, so filters never combine.
enum class PixelFilterKind : unsigned char { Off, Hq2x, Hq3x, Hq4x, Xbr, ScaleFx };

PixelFilterKind pixel_filter() noexcept;
void set_pixel_filter(PixelFilterKind kind) noexcept;
// Saved option values: "hq2x", "hq3x", "hq4x", "xbr" and "scalefx". An unknown
// or missing value returns the fallback.
PixelFilterKind pixel_filter_from_option(const char* value, PixelFilterKind fallback) noexcept;
// Output pixels per source pixel in each direction; 1 when off.
unsigned pixel_filter_scale(PixelFilterKind kind) noexcept;
}

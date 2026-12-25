#include "pixel_filter_adapter.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>

namespace gbarecomp {
namespace {
std::atomic<PixelFilterKind> selected{PixelFilterKind::Off};
}
PixelFilterKind pixel_filter() noexcept { return selected.load(std::memory_order_relaxed); }
void set_pixel_filter(PixelFilterKind kind) noexcept { selected.store(kind, std::memory_order_relaxed); }

PixelFilterKind pixel_filter_from_option(const char* value, PixelFilterKind fallback) noexcept {
    static constexpr struct { const char* id; PixelFilterKind kind; } kChoices[] = {
        {"hq2x", PixelFilterKind::Hq2x}, {"hq3x", PixelFilterKind::Hq3x},
        {"hq4x", PixelFilterKind::Hq4x}, {"xbr", PixelFilterKind::Xbr},
        {"scalefx", PixelFilterKind::ScaleFx}};
    if (value)
        for (const auto& choice : kChoices)
            if (std::strcmp(value, choice.id) == 0) return choice.kind;
    return fallback;
}

unsigned pixel_filter_scale(PixelFilterKind kind) noexcept {
    switch (kind) {
        case PixelFilterKind::Hq2x: return 2;
        case PixelFilterKind::Hq3x: return 3;
        case PixelFilterKind::Hq4x: return 4;
        case PixelFilterKind::Xbr: return XbrScaler::kScale;
        case PixelFilterKind::ScaleFx: return ScaleFxScaler::kScale;
        case PixelFilterKind::Off: break;
    }
    return 1;
}

const std::uint8_t* PixelFilter::apply(const std::uint8_t* rgb, unsigned width, unsigned height,
                                       PixelFilterKind kind) {
    if (kind != PixelFilterKind::Xbr && kind != PixelFilterKind::ScaleFx) {
        if (kind == PixelFilterKind::Off) return nullptr;
#if defined(GBARECOMP_ENABLE_HQ2X)
        return hqx_.apply(rgb, width, height, pixel_filter_scale(kind));
#else
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true))
            std::fprintf(stderr, "Pixel smoothing: HQ filters are not in this build; using normal pixels.\n");
        return nullptr;
#endif
    }
    const std::uint64_t factor = pixel_filter_scale(kind);
    const std::uint64_t count = std::uint64_t(width) * height;
    // Bound every allocation product, including on 32-bit hosts, before
    // allocating or reading any source pixels.
    if (!rgb || !width || !height ||
        count > std::uint64_t(std::numeric_limits<int>::max()) / (4 * factor * factor)) return nullptr;
    input_.resize(std::size_t(count));
    output_.resize(std::size_t(count * factor * factor));
    rgb_.resize(output_.size() * 3);
    for (std::size_t i = 0; i < input_.size(); ++i)
        input_[i] = 0xff000000u | std::uint32_t(rgb[i * 3]) << 16 |
                    std::uint32_t(rgb[i * 3 + 1]) << 8 | rgb[i * 3 + 2];
    if (kind == PixelFilterKind::Xbr) xbr_.scale(input_.data(), output_.data(), width, height);
    else scalefx_.scale(input_.data(), output_.data(), width, height);
    for (std::size_t i = 0; i < output_.size(); ++i) {
        rgb_[i * 3] = std::uint8_t(output_[i] >> 16);
        rgb_[i * 3 + 1] = std::uint8_t(output_[i] >> 8);
        rgb_[i * 3 + 2] = std::uint8_t(output_[i]);
    }
    return rgb_.data();
}
}

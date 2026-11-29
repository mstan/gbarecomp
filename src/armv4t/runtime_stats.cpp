#include "runtime_stats.h"

extern "C" GbaStageCounters g_gba_stage{};

namespace {
struct ClockOrigin {
    uint64_t clock = gba_stage_clock();
    std::chrono::steady_clock::time_point wall = std::chrono::steady_clock::now();
};
const ClockOrigin g_origin;
}  // namespace

double gba_stage_clock_per_ns() {
#if defined(GBARECOMP_STAGE_CLOCK_TSC)
    const uint64_t clock = gba_stage_clock();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - g_origin.wall).count();
    if (ns <= 0 || clock <= g_origin.clock) return 1.0;
    return static_cast<double>(clock - g_origin.clock) / static_cast<double>(ns);
#else
    return 1.0;
#endif
}

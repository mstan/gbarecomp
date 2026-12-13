#include "runtime_stats.h"

#include <cstdio>

extern "C" GbaStageCounters g_gba_stage{};
extern "C" uint8_t g_gba_session_yield = GBA_SESSION_YIELD_NONE;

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

void gba_stage_report_units(const char* path, uint64_t frames) {
    const GbaStageCounters& s = g_gba_stage;
    const double n = frames ? static_cast<double>(frames) : 1.0;
    std::fprintf(stderr,
        "[GBA-UNITS] path=%s frames=%llu per_frame runtime_ticks=%.0f bus_calls=%.0f "
        "swi_bios_lle=%.2f swi_native_hle=%.2f firmware_native=%.2f dma_unit_words=%.1f "
        "dma_bulk_words=%.1f scanlines=%.1f device_runs=%.1f device_ms=%.4f scanline_ms=%.4f\n",
        path, static_cast<unsigned long long>(frames), s.ticks / n, (s.bus_reads + s.bus_writes) / n,
        s.swi_lle / n, s.swi_hle / n, s.firmware_hle / n, s.dma_unit_words / n,
        s.dma_bulk_words / n, s.scanlines / n, s.device_runs / n,
        s.device_clock / gba_stage_clock_per_ns() / 1e6 / n,
        s.scanline_clock / gba_stage_clock_per_ns() / 1e6 / n);
}
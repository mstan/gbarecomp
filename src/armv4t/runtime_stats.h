// Always-on path audit and stage record (HLE-HEADROOM A2/A3).
//
// Plain counters and a cheap per-call clock on the device scheduler. Nothing
// is armed: the runner reads deltas at every presented frame into its frame
// ring and prints one exit report. The clock is the x86-64 time-stamp counter
// where available (calibrated against steady_clock at report time) and
// steady_clock everywhere else; both satisfy the same caller contract.
#pragma once

#include <chrono>
#include <cstdint>

#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#define GBARECOMP_STAGE_CLOCK_TSC 1
#endif

struct GbaStageCounters {
    uint64_t ticks = 0;          // runtime_tick calls (per generated instruction + services)
    uint64_t block_boundaries = 0; // block-timed boundaries (leaders + requested)
    uint64_t device_runs = 0;    // tick_devices materializations
    uint64_t device_clock = 0;   // stage clock inside tick_devices (includes scanlines)
    uint64_t scanlines = 0;      // render_scanline calls
    uint64_t scanline_clock = 0; // stage clock inside render_scanline
    uint64_t bus_reads = 0;      // out-of-line bus_read_* calls
    uint64_t bus_writes = 0;     // out-of-line bus_write_* calls
    uint64_t swi_lle = 0;        // SWIs entering the recompiled BIOS vector
    uint64_t swi_hle = 0;        // SWIs serviced natively before exception entry
    uint64_t firmware_hle = 0;   // IRQ entry/return and wait services handled natively
    uint64_t dma_unit_words = 0; // DMA units moved one bus access at a time
    uint64_t dma_bulk_words = 0; // DMA units moved by the contiguous-RAM bulk copy
};

extern "C" GbaStageCounters g_gba_stage;

// Why the most recent embedded-session dispatch suspended. Host-only, written
// at the suspension sites and read by the session scheduler; it never changes
// when or whether a dispatch yields.
enum GbaSessionYield : uint8_t {
    GBA_SESSION_YIELD_NONE = 0,     // dispatch returned without a recorded suspension
    GBA_SESSION_YIELD_DEADLINE,     // slice reached its cycle deadline
    GBA_SESSION_YIELD_UNSAFE,       // next/previous instruction not provably slice-safe (I/O etc.)
    GBA_SESSION_YIELD_INSTRUCTION,  // reference single-instruction mode (no slice)
    GBA_SESSION_YIELD_IRQ_ENTRY,    // IRQ taken; handler continues as its own dispatch
    GBA_SESSION_YIELD_IRQ_RETURN,   // IRQ handler returned to the interrupted code
    GBA_SESSION_YIELD_KINDS
};
extern "C" uint8_t g_gba_session_yield;

inline uint64_t gba_stage_clock() {
#if defined(GBARECOMP_STAGE_CLOCK_TSC)
    return __rdtsc();
#else
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

// Stage-clock units per nanosecond, measured over the process lifetime so far.
double gba_stage_clock_per_ns();

// One exit line with every unit counter, for runners without the frame ring.
void gba_stage_report_units(const char* path, uint64_t frames);

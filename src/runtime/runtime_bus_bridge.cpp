// runtime_bus_bridge.cpp — overrides the weak bus-accessor stubs in
// runtime_arm.cpp with real implementations that delegate to the
// active gba::GbaBus.
//
// The runner's main() must call `gbarecomp::set_active_bus(&bus)`
// before any recompiled cart code executes.

#include "../armv4t/runtime_arm.h"
#include "../armv4t/runtime_native_region.h"
#include "../armv4t/runtime_context.h"
#include "../armv4t/runtime_stats.h"
#include "runtime_bus_bridge.h"
#include "mobile_platform.h"
#include "multiplayer_slice.h"
#include "../armv4t/arm_ir.h"
#include "../armv4t/symbol_lookup.h"
#include "../gba/gba_bus.h"
#include "../gba/gba_irq.h"
#include "../gba/gba_m4a.h"
#include "../gba/gba_ppu.h"

#ifdef GBA_COSIM
#include "../debug/cosim.h"   // cosim_on_tick() — first-divergence checkpoint hook
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

// Debug PC breakpoint (MC-HP-002 sound-engine investigation). When set
// (via the TCP `set_break_pc` command), the per-instruction
// runtime_should_yield() returns true the moment the guest PC reaches
// this address, unwinding the current runtime_dispatch back to the exec
// loop so the TCP server can inspect register/memory state. The spin we
// need to inspect (0x08004286) lives inside a single runtime_dispatch,
// so ordinary step granularity can't enter it. 0 disables (no overhead).
extern "C" uint32_t g_runtime_break_pc = 0;
extern "C" unsigned g_runtime_native_region_context = 1;

// Count of PPU VBlank-start events (scanline 159->160), incremented
// unconditionally in runtime_tick regardless of DISPSTAT IRQ-enable.
// The debug step-one-frame primitive (runtime.cpp step_frame) stops when
// this advances, so the recomp's TCP `step` parks at VBlank-start — the
// same PPU phase the interpreter (tools/bios_smoke step_one_frame) and
// mGBA (runFrame) park at. Stopping at scanline-WRAP instead (the old
// ppu.frame_count() convention) parked the recomp ~68 scanlines / one
// frame of game-logic later than the oracles, manufacturing a spurious
// "recomp runs a frame ahead" when diffing memory at the same step index.
extern "C" unsigned long long g_runtime_vblank_starts = 0;

// ── Phase profiler (GBARECOMP_PHASE_PROF=1) ─────────────────────────────────
// De-confounds the guest-PC sampler's biggest attribution trap: PPU pixel
// composition runs per-visible-scanline inside tick_devices, which runs inside
// runtime_tick — called from EVERY recompiled guest instruction, including the
// WaitForVBlank busy-spin. A guest-PC profiler therefore charges composition to
// whatever PC was live (usually the spin). Timing render_scanline directly
// measures composition's true wall-time share. ~160 timed calls/frame, so the
// steady_clock overhead is negligible; fully gated off (no clock reads) unless
// the env var is set. Dumped to stderr at exit.
extern "C" unsigned long long g_prof_scanline_ns = 0;
extern "C" unsigned long long g_prof_scanline_count = 0;
#if defined(GBARECOMP_DETAILED_PHASE_PROFILE)
static unsigned long long g_prof_device_ns[6]{}, g_prof_device_count[6]{};
#endif
// Native event service is deliberately separate from frame presentation and
// guest input. It keeps a window responsive while one emulated frame spends a
// long time in translated software-rendering or decode code.
std::function<void()> g_host_service_hook;
// Optional game-owned extended-view policy. It runs on the emulation thread at
// the exact frame boundary, before scanline 0 of the next frame is composed.
// Null preserves the established renderer path for every existing game.
std::function<void()> g_frame_start_hook;
// Optional host input policy (touch -> synthesized keys). Runs at VBlank start,
// before the VBlank IRQ is requested, so the guest's per-frame input read sees
// the policy's answer for this frame. Null preserves the established path.
std::function<void()> g_vblank_input_hook;
static const bool g_phase_prof = [] {
    const char* e = std::getenv("GBARECOMP_PHASE_PROF");
    bool on = (e != nullptr) && !(e[0] == '0' && e[1] == '\0');
    if (on) {
        std::atexit([] {
            std::fprintf(stderr,
                "[phase] render_scanline: %llu ns over %llu calls "
                "(avg %.1f ns/call)\n",
                g_prof_scanline_ns, g_prof_scanline_count,
                g_prof_scanline_count
                    ? static_cast<double>(g_prof_scanline_ns) /
                          static_cast<double>(g_prof_scanline_count)
                    : 0.0);
#if defined(GBARECOMP_DETAILED_PHASE_PROFILE)
            constexpr const char* names[]{"audio", "timers-and-fifo-dma", "serial", "ppu-tick", "hblank-dma", "vblank-latch-dma"};
            for (unsigned i=0;i<6;++i)
                std::fprintf(stderr,"[phase] %s: %llu ns over %llu calls\n",
                    names[i],g_prof_device_ns[i],g_prof_device_count[i]);
#endif
        });
    }
    return on;
}();
#if defined(GBARECOMP_DETAILED_PHASE_PROFILE)
template<class Work> static auto profile_device(unsigned phase, Work work) {
    if (!g_phase_prof) return work();
    const auto start=std::chrono::steady_clock::now();
    const auto record=[&] {
        g_prof_device_ns[phase]+=std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-start).count();
        ++g_prof_device_count[phase];
    };
    if constexpr (std::is_void_v<decltype(work())>) { work(); record(); }
    else { auto result=work(); record(); return result; }
}
#define GBA_DEVICE_PHASE(index, expression) profile_device(index,[&] { return (expression); })
#else
#define GBA_DEVICE_PHASE(index, expression) (expression)
#endif
static unsigned long long g_runtime_yielded_vblank_start = 0;
static bool g_session_execution = false;
static const void* g_session_private_memory_owner = nullptr;
static std::uint64_t g_session_private_memory_deadline = 0;
static bool (*g_session_private_memory_owner_check)(const void*, const gba::GbaBus&) = nullptr;
static bool g_session_instruction_started = false;
static bool g_session_slice = false, g_session_slice_stopped = false;
static std::uint64_t g_session_slice_deadline = 0;
// Valid only while an independent machine owns the execution scope.
static std::uint64_t* g_solo_clock = nullptr;
static std::uint64_t g_solo_instruction_start = 0;
// Live IRQ-handler nesting depth (defined in armv4t/runtime_arm.cpp: ++ on IRQ
// entry, -- after the handler unwinds). Used by the vblank-yield guard below to
// avoid yielding while an IRQ handler is on the host stack.
extern "C" uint32_t g_irq_nest_depth;

// Cumulative guest-cycle clock (MC-HP-002 cycle-aligned divergence hunt).
// Incremented by runtime_tick on EVERY tick — both the per-instruction exec
// ticks emitted by generated code and the halt-pump chunks — so it is the
// authoritative total guest-cycle count. (runtime.cpp's `cycles_elapsed` only
// summed the halt path, which is why it was incomparable to the interpreter's
// fixed-quantum clock.) runtime_trace_event stamps this onto every ring entry
// so the recomp and the bios_smoke interp oracle align by identical cycles.
extern "C" unsigned long long g_runtime_cycles = 0;

// ── Stage 2 idle-loop elision: disturbance epoch + skip counters ─────────────
// Bumped whenever something happens that could change a watched poll value or
// the timing rules: a guest memory write, an MMIO read (disqualifies MMIO
// polling), or a device-event materialization (tick_devices). The per-site
// prover (runtime_idle_backedge) requires it unchanged across the two proof
// iterations. See runtime_arm.h.
extern "C" unsigned long long g_idle_disturb_epoch = 0;
extern "C" unsigned long long g_runtime_state_epoch = 0;
// Diagnostics for the exit banner: cycles/iterations the prover fast-forwarded.
static unsigned long long g_idle_skipped_cycles = 0;
static unsigned long long g_idle_skipped_iters  = 0;
static unsigned long long g_idle_confirmed_sites = 0;
static uint32_t g_last_mmio_read_addr = 0;
static uint32_t g_last_mmio_read_width = 0;
static uint32_t g_last_mmio_read_pc = 0;
static unsigned long long g_vcount_spin_progress = 0;

// P6 sljit differential gate — shadow-tick mode. While g_runtime_shadow_tick is
// set (during a throwaway validation or transactional guest re-run), runtime_tick
// accumulates the shard's cycle cost into g_runtime_shadow_cycles and does
// NOTHING else: no device pump, no IRQ delivery, no real-clock advance. MMIO
// catch-up/rescheduling obey the same contract below; otherwise merely reaching
// a trapped MMIO access could mutate devices before the transaction rejects it.
// Default 0 → normal play / the gcc path are untouched.
extern "C" unsigned          g_runtime_shadow_tick   = 0;
extern "C" unsigned long long g_runtime_shadow_cycles = 0;

// Opcode-fetch wait-state table read by generated code (runtime_arm.h): the
// live copy of the active bus's table (GbaBus::bind_wait_table), power-on
// values while no bus is active.
static RuntimeWaitTable power_on_waits() {
    RuntimeWaitTable t{};
    gba::waits_reset(t);
    return t;
}
// Declared extern "C" in runtime_arm.h.
RuntimeWaitTable g_runtime_waits = power_on_waits();

namespace gbarecomp {

void runtime_notify_mod_memory_changed() { ++g_idle_disturb_epoch; }

static gba::GbaBus* g_active_bus = nullptr;
static gba::GbaPpu* g_active_ppu = nullptr;

// ── Guest-PC sampling profiler (debug tooling) ─────────────────────────
// A background thread samples the guest PC (g_cpu.R[15]) while the
// single-threaded interpreter core runs, building a histogram. Racy
// reads are fine for statistical sampling. Enabled by GBARECOMP_SAMPLE;
// the top hot PCs are printed to stderr at process exit. This is what
// localized the MC-HP-002 transition freeze to the M4A sound-engine
// sequence walker (0x08004286) when reasoning + per-call timing failed.
static std::thread       g_sampler;
static std::atomic<bool> g_sampling{false};
static std::unordered_map<uint32_t, uint64_t> g_pc_hist;  // sampler-thread only

static void dump_sample_hist(const char* tag) {
    std::vector<std::pair<uint32_t, uint64_t>> v(g_pc_hist.begin(),
                                                 g_pc_hist.end());
    std::sort(v.begin(), v.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    uint64_t total = 0;
    for (const auto& p : v) total += p.second;
    if (total == 0) return;

    auto* ppu = g_active_ppu;
    std::fprintf(stderr,
                 "[sample] %s samples=%llu current_pc=0x%08X cpsr=0x%08X "
                 "cycles=%llu",
                 tag ? tag : "dump",
                 static_cast<unsigned long long>(total),
                 g_cpu.R[15],
                 g_cpu.cpsr,
                 static_cast<unsigned long long>(g_runtime_cycles));
    if (ppu) {
        std::fprintf(stderr, " ppu_frame=%llu vcount=%u",
                     static_cast<unsigned long long>(ppu->frame_count()),
                     static_cast<unsigned>(ppu->vcount()));
    }
    std::fprintf(stderr, "\n");

    for (std::size_t i = 0; i < v.size() && i < 30; ++i) {
        uint32_t off = 0;
        const char* sym = gba_symbol_lookup(v[i].first, &off);
        char symbuf[96];
        symbuf[0] = '\0';
        if (sym) {
            std::snprintf(symbuf, sizeof(symbuf), " <%s+0x%X>", sym, off);
        }
        std::fprintf(stderr, "  0x%08X%s  %5.2f%%  (%llu)\n",
                     v[i].first,
                     symbuf,
                     100.0 * static_cast<double>(v[i].second) /
                         static_cast<double>(total),
                     static_cast<unsigned long long>(v[i].second));
    }
    std::fflush(stderr);
}

static long long sampler_live_seconds() {
    const char* e = std::getenv("GBARECOMP_SAMPLE_LIVE_SECONDS");
    long long s = e ? std::atoll(e) : 0;
    return s > 0 ? s : 0;
}

static void sampler_loop() {
    const long long live_secs = sampler_live_seconds();
    auto next_dump = std::chrono::steady_clock::now() +
        std::chrono::seconds(live_secs > 0 ? live_secs : 86400);
    while (g_sampling.load(std::memory_order_relaxed)) {
        g_pc_hist[g_cpu.R[15]]++;  // racy read; approximate is fine
        if (live_secs > 0 && std::chrono::steady_clock::now() >= next_dump) {
            dump_sample_hist("live");
            next_dump = std::chrono::steady_clock::now() +
                std::chrono::seconds(live_secs);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
}

static void start_sampler() {
    // Binding an instance is a hot path. Read this launch-time diagnostic
    // option once: Windows getenv scans/locks the environment on every call.
    static const bool enabled = std::getenv("GBARECOMP_SAMPLE") != nullptr;
    if (!enabled) return;
    if (g_sampling.exchange(true)) return;  // start once
    g_sampler = std::thread(sampler_loop);
    std::atexit([] {
        g_sampling.store(false);
        if (g_sampler.joinable()) g_sampler.join();
        dump_sample_hist("exit");
    });
}

bool should_trace_unmapped_read(uint32_t addr) {
    return (addr >> 24) >= 0x0Eu;
}

void trace_unmapped_read(uint32_t addr, uint32_t value, uint32_t width) {
    if (runtime_trace_enabled() && should_trace_unmapped_read(addr)) {
        runtime_trace_event(RUNTIME_TRACE_MEM_READ, g_cpu.R[15], addr, value,
                            width);
    }
}

void sync_bios_access() {
    if (g_active_bus) {
        g_active_bus->set_bios_access_enabled(g_cpu.R[15] < 0x00004000u);
        // Stash the live PC so an unmapped (open-bus) read returns the CURRENT
        // prefetch of the executing code (GBATEK open-bus). MC-HP-002.
        g_active_bus->note_pc(g_cpu.R[15], (g_cpu.cpsr & CPSR_T_BIT) != 0);
    }
}

void set_active_bus(gba::GbaBus* bus) {
    g_active_bus = bus;
    g_runtime_ram_code_view = [](uint32_t address, uint32_t size) -> const uint8_t* {
        return g_active_bus ? g_active_bus->native_code_view(address,size) : nullptr;
    };
#if defined(GBARECOMP_NATIVE_RAM_CODE_VIEWS)
    g_runtime_native_ram_code_source = {
        g_runtime_ram_code_view,
        bus ? bus->ewram_ptr() : nullptr,
        bus ? bus->iwram_ptr() : nullptr
    };
#endif
    if (bus) {
        bus->bind_wait_table(&g_runtime_waits);
    } else if (gba::GbaBus* owner = gba::GbaBus::wait_table_owner()) {
        owner->bind_wait_table(nullptr);
        gba::waits_reset(g_runtime_waits);
    }
    start_sampler();  // no-op unless GBARECOMP_SAMPLE is set
}

void set_active_ppu(gba::GbaPpu* ppu) {
    g_active_ppu = ppu;
}

gba::GbaBus* active_bus() {
    return g_active_bus;
}

gba::GbaPpu* active_ppu() {
    return g_active_ppu;
}

// Always-on hang watchdog capture. Called once when the watchdog trips;
// snapshots the live MP2K channel state (the MC-HP-002 spin walks a
// corrupt voice pointer) to stderr and hang_dump.log next to the runner.
// Pure observation — does not alter execution. See PRINCIPLES.md
// "always-on ring first": the freeze documents itself, no attach timing.
static void dump_hang_state(const char* reason) {
    if (!g_active_bus) return;
    std::string m4a;
    gba::mp2k_dump_live(*g_active_bus, m4a);

    // Full CPU register snapshot — the hang is a busy loop, so r0..r15 pin the
    // object/pointer it is walking (MC-HP-002: UpdateAnimationVariableFrames
    // walks a corrupt frame-list pointer r1 = *(animObj+0x5c)). Also dump the
    // candidate animation object (r0) and the word it loads at +0x5c so the
    // corrupt value is attributable without a second run.
    char regs[512];
    int n = 0;
    for (int i = 0; i < 16; ++i) {
        n += std::snprintf(regs + n, sizeof(regs) - n, "r%d=0x%08X ",
                           i, g_cpu.R[i]);
    }
    uint32_t r0 = g_cpu.R[0];
    uint32_t cmdptr = g_active_bus->read32(r0 + 0x5cu);
    char objbuf[256];
    int m = std::snprintf(objbuf, sizeof(objbuf),
                          "obj@r0=0x%08X  *(r0+0x5c)=0x%08X  obj[0x00..0x60]:",
                          r0, cmdptr);
    for (uint32_t off = 0; off < 0x60u && m < (int)sizeof(objbuf) - 4; off += 4) {
        m += std::snprintf(objbuf + m, sizeof(objbuf) - m, " %08X",
                           g_active_bus->read32(r0 + off));
    }

    std::fprintf(stderr,
                 "\n[hang-watchdog] %s\n  pc=0x%08X cpsr=0x%08X cycles=%llu "
                 "vblank_starts=%llu\n  %s\n  %s\n  m4a=%s\n",
                 reason, g_cpu.R[15], g_cpu.cpsr,
                 static_cast<unsigned long long>(g_runtime_cycles),
                 static_cast<unsigned long long>(g_runtime_vblank_starts),
                 regs, objbuf, m4a.c_str());
    if (FILE* f = std::fopen("hang_dump.log", "w")) {
        std::fprintf(f,
                     "reason=%s\npc=0x%08X\ncpsr=0x%08X\ncycles=%llu\n"
                     "vblank_starts=%llu\nregs=%s\n%s\nm4a=%s\n",
                     reason, g_cpu.R[15], g_cpu.cpsr,
                     static_cast<unsigned long long>(g_runtime_cycles),
                     static_cast<unsigned long long>(g_runtime_vblank_starts),
                     regs, objbuf, m4a.c_str());
        std::fclose(f);
    }

    // Self-documenting execution history: dump the tail of the always-on
    // per-instruction fingerprint ring so the PCs the game thread executed
    // leading INTO the freeze are on disk (PRINCIPLES.md "always-on ring
    // first" — query the ring for the window, never arm-then-capture). This
    // is what distinguishes a native cart spin (a small cycling PC set) from a
    // marching pointer walk (monotonic PC/addr) from an interp-bridge over RAM
    // code (PCs in 0x02/0x03) WITHOUT a second run. Requires GBARECOMP_INSN_TRACE
    // armed at launch; harmlessly writes 0 records if the ring is empty.
    uint32_t fpn = runtime_fp_save_tail_csv("hang_fp_tail.csv", 16384);
    std::fprintf(stderr, "[hang-watchdog] wrote hang_fp_tail.csv (%u records); "
                 "arm GBARECOMP_INSN_TRACE=1 if 0.\n", fpn);

    // Recent mem-write/branch trace ring (ALWAYS-ON — emitted unconditionally by
    // codegen, independent of GBARECOMP_INSN_TRACE). A busy-spin freeze loop
    // performs only reads, so this ring is FROZEN at the instant the spin began:
    // it still holds the WRITES that produced the corrupt state the loop chokes
    // on (e.g. whoever wrote the bad pointer being walked). Dumping it makes the
    // writer of a wrong value attributable from the freeze alone — trace-the-
    // writer without a second run (PRINCIPLES.md "find the first divergence").
    {
        static RuntimeTraceEntry tr[4096];
        uint32_t ntr = runtime_trace_copy_recent(tr, 4096);
        if (FILE* tf = std::fopen("hang_trace.csv", "w")) {
            std::fprintf(tf, "seq,cycles,kind,pc,addr,value,aux,"
                             "r0,r1,r2,r3,r4,r5,r12,sp,lr\n");
            for (uint32_t i = 0; i < ntr; ++i) {
                const RuntimeTraceEntry& e = tr[i];
                std::fprintf(tf,
                    "%u,%llu,%u,0x%08X,0x%08X,0x%08X,0x%X,"
                    "0x%08X,0x%08X,0x%08X,0x%08X,0x%08X,0x%08X,0x%08X,0x%08X,0x%08X\n",
                    e.seq, static_cast<unsigned long long>(e.cycles), e.kind,
                    e.pc, e.addr, e.value, e.aux, e.r0, e.r1, e.r2, e.r3,
                    e.r4, e.r5, e.r12, e.r13, e.r14);
            }
            std::fclose(tf);
            std::fprintf(stderr,
                "[hang-watchdog] wrote hang_trace.csv (%u mem-write/branch "
                "records — frozen at spin onset; find the corrupt-value writer "
                "here).\n", ntr);
        }
    }
}

}  // namespace gbarecomp

// ── Stage 1: lazy device catch-up (MMIO access hooks) ───────────────────────
// runtime_tick now accumulates guest cycles and only materializes device state
// at the next scheduled-event horizon (see runtime_tick below). Any MMIO access
// must therefore first catch the devices up to 'now' so the access observes
// current state; a config-changing write additionally reschedules the horizon.
// Defined after tick_devices. The IO region is 0x04000000-0x040003FF (page 4).
extern "C" void runtime_mmio_catch_up(void);     // materialize lagged device state to now
extern "C" void runtime_resync_horizon(void);    // recompute next-event budget after a write
static inline bool is_io_addr(uint32_t addr) {
    return (addr & 0xFF000000u) == 0x04000000u;
}

static inline void note_mmio_read(uint32_t addr, uint32_t width) {
    if (!is_io_addr(addr)) return;
    g_last_mmio_read_addr = addr;
    g_last_mmio_read_width = width;
    g_last_mmio_read_pc = g_cpu.R[15];
}

static inline bool read_touched_vcount(uint32_t addr, uint32_t width) {
    const uint32_t vcount_addr = 0x04000006u;
    return addr <= vcount_addr && width != 0u &&
           (addr + width) > vcount_addr;
}

// Stage 2: is a load from `addr` safe to treat as side-effect-free and stable
// inside an idle-candidate loop? Only writable RAM whose every mutation bumps
// g_idle_disturb_epoch (EWRAM/IWRAM and guarded cartridge mod commits), and
// immutable BIOS memory qualify.
// Everything else — MMIO (read side effects / FIFOs), the cartridge GPIO window
// (RTC etc. clock state out on read), save/flash (0x0E/0x0F, command state
// machine), palette/VRAM/OAM, open-bus/unmapped — is rejected: a load from such
// a region bumps the disturbance epoch so the loop can never reach a confirmed
// fixed point and is never elided. (ChatGPT-validated "probe memory-class
// check" — registers + epoch are sufficient ONLY with this guard. The bless of
// the omitted explicit load trace is conditional on it.)
static inline bool is_idle_safe_read(uint32_t addr) {
    const uint32_t region = addr >> 24;
    if (region == 0x02u || region == 0x03u) return true;   // EWRAM / IWRAM
    if (addr < 0x00004000u) return true;                   // BIOS (immutable)
    if (region >= 0x08u && region <= 0x0Du) {              // loaded cartridge …
        const uint32_t off = addr & 0x01FFFFFFu;
        // … except the GPIO window 0x080000C4-0x080000C8 (RTC/sensor reads have
        // side effects). A small guard band covers wide accesses straddling it.
        if (off >= 0x000000C0u && off < 0x000000CCu) return false;
        return true;
    }
    return false;  // MMIO, palette, VRAM, OAM, save/flash, open-bus, unmapped
}

static inline uint32_t apply_bus_read_override(uint32_t addr, uint32_t width,
                                               uint32_t value) {
    uint32_t overridden = value;
    if (g_runtime_bus_read_override &&
        g_runtime_bus_read_override(g_cpu.R[15], addr, width, value,
                                    &overridden)) {
        if (width == 1u) return overridden & 0xFFu;
        if (width == 2u) return overridden & 0xFFFFu;
        return overridden;
    }
    return value;
}

// The native implementation replaces ordinary RAM transactions only. Keep
// devices, observability, override ordering and idle-loop accounting shared.
template<unsigned Width> static uint32_t read_memory(uint32_t addr) {
    auto* bus = gbarecomp::g_active_bus;
    if (!bus) return 0;
#if defined(GBARECOMP_NATIVE_MEMORY)
    uint32_t value;
    if (bus->native_ram_read<Width>(addr, value)) return value;
#endif
    if constexpr (Width == 1) return bus->read8(addr);
    if constexpr (Width == 2) return bus->read16(addr);
    return bus->read32(addr);
}
template<unsigned Width> static void write_memory(uint32_t addr, uint32_t value) {
    auto* bus = gbarecomp::g_active_bus;
    if (!bus) return;
#if defined(GBARECOMP_NATIVE_MEMORY)
    if (bus->native_ram_write<Width>(addr, value)) return;
#endif
    if constexpr (Width == 1) bus->write8(addr, uint8_t(value));
    else if constexpr (Width == 2) bus->write16(addr, uint16_t(value));
    else bus->write32(addr, value);
}

extern "C" uint32_t bus_read_u32(uint32_t addr) {
    ++g_gba_stage.bus_reads;
    if (is_io_addr(addr)) runtime_mmio_catch_up();
    if (!is_idle_safe_read(addr)) ++g_idle_disturb_epoch;
    note_mmio_read(addr, 4u);
    gbarecomp::sync_bios_access();
    uint32_t v = read_memory<4>(addr);
    v = apply_bus_read_override(addr, 4u, v);
    gbarecomp::trace_unmapped_read(addr, v, 4u);
    return v;
}

extern "C" uint16_t bus_read_u16(uint32_t addr) {
    ++g_gba_stage.bus_reads;
    if (is_io_addr(addr)) runtime_mmio_catch_up();
    if (!is_idle_safe_read(addr)) ++g_idle_disturb_epoch;
    note_mmio_read(addr, 2u);
    gbarecomp::sync_bios_access();
    uint16_t v = static_cast<uint16_t>(read_memory<2>(addr));
    v = static_cast<uint16_t>(apply_bus_read_override(addr, 2u, v));
    gbarecomp::trace_unmapped_read(addr, v, 2u);
    return v;
}

extern "C" uint8_t bus_read_u8(uint32_t addr) {
    ++g_gba_stage.bus_reads;
    if (is_io_addr(addr)) runtime_mmio_catch_up();
    if (!is_idle_safe_read(addr)) ++g_idle_disturb_epoch;
    note_mmio_read(addr, 1u);
    gbarecomp::sync_bios_access();
    uint8_t v = static_cast<uint8_t>(read_memory<1>(addr));
    v = static_cast<uint8_t>(apply_bus_read_override(addr, 1u, v));
    gbarecomp::trace_unmapped_read(addr, v, 1u);
    return v;
}

extern "C" void bus_write_u32(uint32_t addr, uint32_t val) {
    ++g_gba_stage.bus_writes;
    bool io = is_io_addr(addr);
    if (io) runtime_mmio_catch_up();
    write_memory<4>(addr, val);
    ++g_idle_disturb_epoch;   // any guest write may change a watched poll value
    if (io) {
        runtime_resync_horizon();
        // Device stores (HALTCNT, IE/IME, timers, DMA) take effect at the next
        // instruction boundary in block-timed code too.
        g_runtime_slow_path |= 1u;
    }
}

extern "C" void bus_write_u16(uint32_t addr, uint16_t val) {
    ++g_gba_stage.bus_writes;
    bool io = is_io_addr(addr);
    if (io) runtime_mmio_catch_up();
    write_memory<2>(addr, val);
    ++g_idle_disturb_epoch;
    if (io) {
        runtime_resync_horizon();
        // Device stores (HALTCNT, IE/IME, timers, DMA) take effect at the next
        // instruction boundary in block-timed code too.
        g_runtime_slow_path |= 1u;
    }
}

extern "C" void bus_write_u8(uint32_t addr, uint8_t val) {
    ++g_gba_stage.bus_writes;
    bool io = is_io_addr(addr);
    if (io) runtime_mmio_catch_up();
    write_memory<1>(addr, val);
    ++g_idle_disturb_epoch;
    if (io) {
        runtime_resync_horizon();
        // Device stores (HALTCNT, IE/IME, timers, DMA) take effect at the next
        // instruction boundary in block-timed code too.
        g_runtime_slow_path |= 1u;
    }
}

extern "C" uint32_t runtime_mem_cycles(uint32_t addr, uint32_t width,
                                       uint32_t sequential) {
    auto* bus = gbarecomp::g_active_bus;
    return bus ? bus->access_cycles(addr, static_cast<uint8_t>(width),
                                    sequential != 0u)
               : 1u;
}

extern "C" uint32_t runtime_prefetch_stall_delta(uint32_t wait, uint32_t pc,
                                                 uint32_t thumb) {
    const int32_t w = static_cast<int32_t>(wait);
    if (g_runtime_shadow_tick) {
        RuntimeWaitTable scratch = g_runtime_waits;
        return static_cast<uint32_t>(rwt_prefetch_stall(&scratch, w, pc, thumb) - w);
    }
    return static_cast<uint32_t>(rwt_prefetch_stall(&g_runtime_waits, w, pc, thumb) - w);
}

extern "C" uint32_t runtime_mul_cycles(uint32_t rs_value,
                                       uint32_t signed_variant,
                                       uint32_t extra) {
    return armv4t::mul_wait_cycles(rs_value, signed_variant != 0u, extra);
}

// Advance the devices (audio, timers, PPU) by `cycles`, rendering scanlines
// and raising IRQ-pending bits (IF) as events occur — but WITHOUT taking the
// IRQ. Shared by runtime_tick's normal path and the wake-from-HALT latency
// pump, so the delay window ticks devices identically without re-vectoring.
// True while inside tick_devices. Timed/FIFO DMA fires from here and accumulates
// its stolen cycles in GbaIo; the drain (which itself ticks devices) must run
// OUTSIDE this window to avoid re-entrancy — this guard makes that explicit.
static bool g_in_device_tick = false;
struct DeviceTickGuard {
    bool prev;
    DeviceTickGuard() : prev(g_in_device_tick) { g_in_device_tick = true; }
    ~DeviceTickGuard() { g_in_device_tick = prev; }
};

static void tick_devices_body(gba::GbaBus* bus, gba::GbaPpu* ppu, uint32_t cycles);
static void tick_devices(gba::GbaBus* bus, gba::GbaPpu* ppu, uint32_t cycles) {
    // Always-on stage record: one clock pair per materialization (nested
    // drains are attributed once, to the outermost call).
    if (g_in_device_tick) { tick_devices_body(bus, ppu, cycles); return; }
    const uint64_t start = gba_stage_clock();
    tick_devices_body(bus, ppu, cycles);
    ++g_gba_stage.device_runs;
    g_gba_stage.device_clock += gba_stage_clock() - start;
}
static void tick_devices_body(gba::GbaBus* bus, gba::GbaPpu* ppu, uint32_t cycles) {
    DeviceTickGuard _dtg;
    // Stage 2: materializing device state can raise IF, advance the PPU phase,
    // run timed DMA into watched RAM, etc. Any of these can change a polled
    // value or the timing rules, so it disturbs an in-flight idle proof.
    ++g_idle_disturb_epoch;
    uint32_t remaining = cycles;
    while (remaining != 0) {
        uint32_t chunk = remaining;
        uint32_t until_sample = bus->audio().cycles_until_next_shared_event();
        uint32_t until_timer = bus->io().cycles_until_next_timer_event();
        uint32_t until_sio = bus->io().cycles_until_next_sio_event();
        uint32_t until_ppu = ppu->cycles_until_next_event();
        if (until_sample < chunk) chunk = until_sample;
        if (until_timer < chunk) chunk = until_timer;
        if (until_sio < chunk) chunk = until_sio;
        if (until_ppu < chunk) chunk = until_ppu;
        if (chunk == 0) chunk = 1;

        GBA_DEVICE_PHASE(0,bus->audio().tick(chunk));
        GBA_DEVICE_PHASE(1,bus->io().tick_timers(chunk));
        GBA_DEVICE_PHASE(2,bus->io().tick_sio(chunk));
        if (auto* reader = bus->ereader()) reader->tick(chunk);

        uint16_t vc_compare = static_cast<uint16_t>(
            (bus->io().dispstat() >> 8) & 0xFFu);
        auto events = GBA_DEVICE_PHASE(3,ppu->tick(chunk, vc_compare));
        uint16_t ds = bus->io().dispstat();
        if (events.hblank_started &&
            ppu->vcount() < gba::GbaPpu::kLinesVisible) {
            std::chrono::steady_clock::time_point _prof_t0;
            if (g_phase_prof) _prof_t0 = std::chrono::steady_clock::now();
            const uint64_t scanline_start = gba_stage_clock();
            ppu->render_scanline(ppu->vcount(),
                                 bus->io().read16(0x000),
                                 bus->io().raw(),
                                 bus->vram_read_view().data(),
                                 bus->oam_ptr(),
                                 bus->pal_ptr()
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
                                 , bus->draw_memory_supported() ? bus->draw_memory() : nullptr
#endif
                                 );
            ++g_gba_stage.scanlines;
            g_gba_stage.scanline_clock += gba_stage_clock() - scanline_start;
            if (g_phase_prof) {
                g_prof_scanline_ns += static_cast<unsigned long long>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - _prof_t0).count());
                ++g_prof_scanline_count;
            }
            // HBlank-timed DMA fires on each visible-line HBlank — AFTER the
            // line is rendered, so line N used the value the previous HBlank's
            // DMA loaded (matching the HBlank-IRQ ordering below and hardware:
            // the DMA at HBlank N loads the register used by line N+1). This is
            // what walks the per-scanline WIN0H circle table for the transition
            // iris (MC-HP-003).
            GBA_DEVICE_PHASE(4,bus->io().run_timed_dma(2));
        }
        if (events.vblank_started) {
            GBA_DEVICE_PHASE(5,ppu->mark_framebuffer_latched());
            ++g_runtime_vblank_starts;
            GBA_DEVICE_PHASE(5,bus->io().run_timed_dma(1));   // VBlank-timed DMA
            if (!g_session_execution && g_vblank_input_hook) g_vblank_input_hook();
        }
        if (!g_session_execution && events.frame_completed && g_frame_start_hook) {
            g_frame_start_hook();
        }
        if (events.vblank_started && (ds & 0x0008u)) {
            bus->io().request_irq(gba::GbaIo::IrqVBlank);
        }
        if (events.hblank_started && (ds & 0x0010u)) {
            bus->io().request_irq(gba::GbaIo::IrqHBlank);
        }
        if (events.vcount_matched && (ds & 0x0020u)) {
            bus->io().request_irq(gba::GbaIo::IrqVCount);
        }

        remaining -= chunk;
    }
}

// ── LP-005 clock-event probe (env GBARECOMP_CYC_LO / GBARECOMP_CYC_HI) ───────
// One-shot diagnostic: when g_runtime_cycles is within [LO,HI], log every event
// that advances the master clock (runtime_tick, drain_dma_steal, resync) with
// the current guest PC. Off by default (both env unset). Harness-only; compiled
// out cost is a single env read cached in statics.
extern "C" const char* g_tick_ctx = "gen";  // set by interp/bridge paths around runtime_tick
static inline void cyc_probe(const char* what, uint32_t amt) {
    static long long lo = -1, hi = -1;
    if (lo < 0) {
        const char* l = std::getenv("GBARECOMP_CYC_LO");
        const char* h = std::getenv("GBARECOMP_CYC_HI");
        lo = l ? std::atoll(l) : 0;
        hi = h ? std::atoll(h) : 0;
    }
    if (hi == 0) return;  // probe disabled
    unsigned long long now = g_runtime_cycles;
    if (static_cast<long long>(now) < lo ||
        static_cast<long long>(now) > hi) return;
    std::fprintf(stderr, "[cycprobe] %-12s [%s] +%u  clk=%llu->%llu  pc=%08x cpsr=%08x\n",
                 what, g_tick_ctx, amt, now, now + amt, g_cpu.R[15], g_cpu.cpsr);
}

// ── Stage 1: lazy device catch-up state ─────────────────────────────────────
// g_pending_cycles: guest cycles advanced on the master clock but not yet
// materialized into device state. g_event_budget: cycles remaining until the
// next scheduled device event; when it reaches 0, runtime_tick materializes
// (tick_devices) and reschedules. tick_devices chunks internally to exact
// sub-event boundaries, so materializing a batched delta is bit-identical to
// per-instruction ticking — at a fraction of the call overhead.
static unsigned long long g_pending_cycles = 0;
static long long          g_event_budget   = 0;

static inline void recompute_event_budget(gba::GbaBus* bus, gba::GbaPpu* ppu) {
    uint32_t h  = ppu->cycles_until_next_event();
    uint32_t ut = bus->io().cycles_until_next_timer_event();
    uint32_t us = bus->audio().cycles_until_next_shared_event();
    uint32_t usio = bus->io().cycles_until_next_sio_event();
    if (ut < h) h = ut;
    if (us < h) h = us;
    if (usio < h) h = usio;
    if (h == 0u) h = 1u;
    g_event_budget = static_cast<long long>(h);
}

// Charge DMA-stolen bus cycles (accumulated by the GbaIo DMA loops) to the
// master clock and advance devices for that window — i.e. model cycle-stealing.
// Called OUTSIDE tick_devices (end of runtime_tick for timed/FIFO DMA; after a
// guest write for immediate DMA), so its own tick_devices is not re-entrant.
// Guarded against the (currently unreachable) in-tick case for safety.
static inline void drain_dma_steal(gba::GbaBus* bus, gba::GbaPpu* ppu) {
    if (!bus || !ppu) return;
    uint32_t cyc = bus->io().take_dma_steal_cycles();
    if (cyc == 0) return;
    cyc_probe("dma_steal", cyc);
    g_runtime_cycles += cyc;
    if (g_in_device_tick) {
        // Defensive: defer the device-advance into the pending window.
        g_pending_cycles += cyc;
        g_event_budget   -= static_cast<long long>(cyc);
        return;
    }
    if (g_pending_cycles) {
        tick_devices(bus, ppu, static_cast<uint32_t>(g_pending_cycles));
        g_pending_cycles = 0;
    }
    tick_devices(bus, ppu, cyc);
    recompute_event_budget(bus, ppu);
}

// Materialize lagged device state up to 'now'. Called before any MMIO access so
// the access observes current device state. Fires NO events: between flushes
// g_pending_cycles < g_event_budget (we flush the instant the budget hits 0),
// so the accumulated delta never reaches the next event boundary. The budget
// already accounts for these cycles (runtime_tick debited it as they accrued),
// so it is left unchanged here.
extern "C" void runtime_mmio_catch_up(void) {
    if (g_session_execution) {
        if (g_solo_clock) gbarecomp::runtime_session_sync_device_access();
        return;
    }
    // A shadow/transactional re-run must not materialize the real machine's
    // pending time. The bus observer will reject or diagnose the MMIO access;
    // flushing here first would irreversibly advance PPU/audio/timers despite
    // the guest transaction subsequently being rolled back.
    if (g_runtime_shadow_tick) return;
    auto* bus = gbarecomp::g_active_bus;
    auto* ppu = gbarecomp::g_active_ppu;
    if (!bus || !ppu || g_pending_cycles == 0) return;
    tick_devices(bus, ppu, static_cast<uint32_t>(g_pending_cycles));
    g_pending_cycles = 0;
}

// Recompute the next-event horizon after a config-changing MMIO write (timer
// reload/control, DISPSTAT, DMA registers, etc. move the next event).
extern "C" void runtime_resync_horizon(void) {
    if (g_session_execution) return; // DMA cycle debt is collected by the owner
    // Device stores are suppressed by the shadow transaction's bus observer.
    // Do not drain DMA or rewrite the real scheduler horizon for that rejected
    // store. This also keeps the established shadow-tick promise symmetric with
    // runtime_mmio_catch_up() and runtime_tick().
    if (g_runtime_shadow_tick) return;
    auto* bus = gbarecomp::g_active_bus;
    auto* ppu = gbarecomp::g_active_ppu;
    if (!bus || !ppu) return;
    // An immediate-mode DMA may have been triggered by the just-completed guest
    // write; charge its stolen cycles before re-arming the horizon.
    cyc_probe("resync", 0);
    drain_dma_steal(bus, ppu);
    recompute_event_budget(bus, ppu);
}

static uint32_t g_service_tick_divider = 0;
static void account_host_service_instructions(uint32_t count) {
    const uint32_t previous = g_service_tick_divider;
    g_service_tick_divider += count;
    if (!g_host_service_hook || (previous & 0x3fffu) + count < 0x4000u) return;
    static auto last_service = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last_service >= std::chrono::milliseconds(8)) {
        g_host_service_hook();
        last_service = now;
    }
}

extern "C" void runtime_tick(uint32_t cycles) {
    ++g_gba_stage.ticks;
    if (g_session_execution) { g_runtime_cycles += cycles; return; }
    // P6 shadow-tick: a healed shard's validation re-run only accumulates its
    // cycle cost (for the cycle diff); the interpreter pass already pumped the
    // devices / delivered IRQs for this window, so do nothing else here.
    if (g_runtime_shadow_tick) { g_runtime_shadow_cycles += cycles; return; }

    auto* bus = gbarecomp::g_active_bus;
    auto* ppu = gbarecomp::g_active_ppu;
    if (!bus || !ppu || cycles == 0) return;

    // Some software renderers execute millions of guest instructions before
    // reaching a GBA frame boundary. Downsample the wall-clock check so native
    // window messages keep flowing without putting a clock read on every guest
    // instruction.
    if (g_host_service_hook) account_host_service_instructions(1);

    cyc_probe("tick", cycles);
    g_runtime_cycles += cycles;
    // Lazy device catch-up: advance the master clock every instruction (cheap),
    // but materialize device state only when the next-event horizon is reached.
    // (IRQ-eligibility is still checked every instruction below — that is cheap,
    // and IF can only change at a flush, so checking between flushes is exact.)
    g_pending_cycles += cycles;
    g_event_budget   -= static_cast<long long>(cycles);
    if (g_event_budget <= 0) {
        tick_devices(bus, ppu, static_cast<uint32_t>(g_pending_cycles));
        g_pending_cycles = 0;
        recompute_event_budget(bus, ppu);
    }

    // A timed/FIFO DMA may have fired inside that flush; charge its stolen bus
    // cycles (advancing the clock + devices) before the IRQ-eligibility check,
    // so a DMA-end IRQ or a timer that overflowed during the steal is seen now.
    drain_dma_steal(bus, ppu);

    if (bus->io().irq_pending() && (g_cpu.cpsr & CPSR_I_BIT) == 0) {
        g_runtime_irq_from_halt = bus->io().halted() ? 1u : 0u;
        if (bus->io().halted()) {
            // Wake-from-HALT IRQ latency. The ARM7TDMI does not vector the
            // instant the IRQ pends out of HALT, and the interpreter oracle
            // (bios_smoke) models this delay. Taking it immediately here
            // vectored ~kIrqWakeDelayCycles early every VBlank (the game
            // VBlankIntrWaits each frame), shifting m4a sequencer phase enough
            // to double-tick a channel once a fade started → MC-HP-002 hang.
            // Pump the devices for the latency window WITHOUT re-taking the
            // IRQ (tick_devices, not runtime_tick), then vector — matching the
            // oracle exactly. Newly-pended bits stay in IF for the next check.
            // These wake-delay cycles really elapse on hardware, so they must
            // also advance the cumulative cycle clock (the oracle's pump_step
            // counts them in cycles_elapsed). Omitting this left g_runtime_cycles
            // 7 cyc/IRQ short of the oracle, growing the fingerprint cycle skew
            // by -7/IRQ (the MC-HP-002 cycle drift) — cosmetic for execution
            // (the PPU/audio above are ticked regardless) but it broke cycle-
            // aligned diffing.
            bus->io().clear_halt();
            // Materialize any cycles accumulated before the wake first (preserve
            // device ordering), then the wake-latency window, then re-arm the
            // horizon — all devices are now current as of this cycle.
            if (g_pending_cycles) {
                tick_devices(bus, ppu, static_cast<uint32_t>(g_pending_cycles));
                g_pending_cycles = 0;
            }
            cyc_probe("irq_wake", gba::kIrqWakeDelayCycles);
            g_runtime_cycles += gba::kIrqWakeDelayCycles;
            tick_devices(bus, ppu, gba::kIrqWakeDelayCycles);
            recompute_event_budget(bus, ppu);
        }
        runtime_irq(g_cpu.R[15]);
    } else if (bus->io().halt_wake_pending()) {
        bus->io().clear_halt();
    }

#ifdef GBA_COSIM
    // First-divergence co-simulation checkpoint. runtime_tick is the shared
    // per-instruction master-clock advance for BOTH backends (generated code emits
    // it per instruction; the force-interp driver calls it per instruction), so
    // this is the alignment clock: it records/parks at cycle-stride boundaries so
    // the recomp and interp instances stop at identical guest cycles. Placed at the
    // very end so g_runtime_cycles reflects this instruction's cost + any DMA-steal
    // / HALT-wake cycles added above. See COSIM_ORACLE.md §3.
    cosim_on_tick();
#endif
}

extern "C" void runtime_irq_check(void) {
    if (g_session_execution || g_runtime_shadow_tick) return;
    auto* bus = gbarecomp::g_active_bus;
    if (!bus || !gbarecomp::g_active_ppu || bus->io().halted()) return;
    if (bus->io().irq_pending() && (g_cpu.cpsr & CPSR_I_BIT) == 0) {
        g_runtime_irq_from_halt = 0u;
        runtime_irq(g_cpu.R[15]);
    }
}

// ── Stage 2: idle-loop elision prover ───────────────────────────────────────
// Per back-edge of a statically-eligible quiescent loop (codegen emits the
// call), prove the loop idle via a rolling fixed point and fast-forward the
// Stage-1 master clock to one period before the next scheduled event. See
// runtime_arm.h for the full contract and the cycle-accuracy argument.
namespace {
struct IdleSite {
    uint32_t regs[15];                 // R0-R14 at the previous back-edge
    uint32_t cpsr;                     // full CPSR at the previous back-edge
    // GamePak prefetch-buffer position: part of the timing state, so a loop
    // is only a fixed point when every iteration starts from the same one.
    uint32_t prefetched_pc;
    unsigned long long last_cycles;    // g_runtime_cycles at previous back-edge
    unsigned long long last_epoch;     // g_idle_disturb_epoch at previous edge
    unsigned long long period;         // measured per-iteration cycle cost
    int  matches;                      // period-stable confirmations (>=1 → skip)
    bool have_period;
    bool valid;
};
static std::unordered_map<uint32_t, IdleSite> g_idle_sites;
static const bool g_idle_elision_on = [] {
    const char* e = std::getenv("GBARECOMP_IDLE_ELISION");
    bool on = !(e && e[0] == '0' && e[1] == '\0');   // default ON
    if (on) {
        std::atexit([] {
            if (g_idle_skipped_cycles == 0) return;
            std::fprintf(stderr,
                "[idle] elided %llu loop iterations (%llu cycles) over %llu "
                "skip ops (%zu tracked standalone sites)\n",
                g_idle_skipped_iters, g_idle_skipped_cycles,
                g_idle_confirmed_sites, g_idle_sites.size());
        });
    }
    return on;
}();
}  // namespace

extern "C" void runtime_idle_backedge(uint32_t header_pc) {
    if (g_session_execution) return;
    if (!g_idle_elision_on) return;
    if (g_runtime_shadow_tick) return;  // never alter time during a shadow re-run

    const unsigned long long now   = g_runtime_cycles;
    const unsigned long long epoch = g_idle_disturb_epoch;

    IdleSite& s = g_idle_sites[header_pc];

    static const bool vcount_spin_elision_on = [] {
        const char* e = std::getenv("GBARECOMP_VCOUNT_SPIN_ELISION");
        return !(e && e[0] == '0' && e[1] == '\0');
    }();
    const bool vcount_poll =
        vcount_spin_elision_on && g_last_mmio_read_pc == header_pc &&
        read_touched_vcount(g_last_mmio_read_addr, g_last_mmio_read_width);
    const bool vcount_only_disturbance =
        vcount_poll && s.valid && epoch == (s.last_epoch + 1ull);

    bool regs_match = s.valid && s.cpsr == g_cpu.cpsr &&
                      s.prefetched_pc == g_runtime_waits.last_prefetched_pc;
    if (regs_match) {
        for (int i = 0; i < 15; ++i) {
            if (s.regs[i] != g_cpu.R[i]) { regs_match = false; break; }
        }
    }
    const bool undisturbed =
        s.valid && (epoch == s.last_epoch || vcount_only_disturbance);
    const unsigned long long delta = s.valid ? (now - s.last_cycles) : 0ull;

    // Rolling fixed point: the prior iteration left identical {R0-R14, CPSR},
    // nothing disturbed the watched state, and the period is stable. The loaded
    // poll value flows into a register, so an unchanged register set proves the
    // load returned the same value — no explicit load trace needed given the
    // static no-store / no-MMIO filter and the disturbance epoch.
    bool confirmed = false;
    if (regs_match && undisturbed && delta != 0ull) {
        if (s.have_period && delta == s.period) {
            if (++s.matches >= 1) confirmed = true;
        } else {
            s.period = delta;
            s.have_period = true;
            s.matches = 0;
        }
    } else {
        s.have_period = false;
        s.matches = 0;
    }

    if (confirmed && s.period != 0ull &&
        g_event_budget > static_cast<long long>(s.period)) {
        // next_event - now == g_event_budget (Stage-1 horizon). Skip whole
        // periods that all end strictly before it: periods = (budget-1)/period
        // guarantees now+skipped < next_event, so NO event fires in the hook.
        const unsigned long long budget =
            static_cast<unsigned long long>(g_event_budget);
        const unsigned long long periods = (budget - 1ull) / s.period;
        if (periods != 0ull) {
            const unsigned long long skipped = periods * s.period;
            g_runtime_cycles += skipped;   // master clock
            g_pending_cycles += skipped;   // materialized lazily at the horizon
            g_event_budget   -= static_cast<long long>(skipped);
            g_idle_skipped_cycles += skipped;
            g_idle_skipped_iters  += periods;
            ++g_idle_confirmed_sites;
            if (vcount_poll) ++g_vcount_spin_progress;
        }
    }

    // Snapshot for the next iteration. Registers are unchanged by a skip;
    // last_cycles takes the post-skip clock so the next delta measures one real
    // period.
    for (int i = 0; i < 15; ++i) s.regs[i] = g_cpu.R[i];
    s.cpsr = g_cpu.cpsr;
    s.prefetched_pc = g_runtime_waits.last_prefetched_pc;
    s.last_cycles = g_runtime_cycles;
    s.last_epoch  = g_idle_disturb_epoch;
    s.valid = true;
}

// Frame-present hook (present-in-place). When set, the per-VBlank frame-present
// yield does NOT unwind the guest stack: it calls this hook (which presents the
// frame, polls input, paces) and resumes the guest in place — so R15 is never
// re-dispatched from an arbitrary interior PC, eliminating the whole class of
// frame-boundary resume dispatch-misses. The hook returns true to request quit
// (then the yield DOES unwind, so the runner can exit). Set by the windowed
// runner and by bounded, passive headless frame runs; unset for TCP and
// frame-driven input/replay paths, which keep the unwind-and-redispatch path.
std::function<bool()> g_frame_present_hook;
// Shows the completed frame when its VBlank finds the guest inside an interrupt
// handler, where the present hook has to wait. A handler that runs for part of
// the next frame would otherwise delay the picture by as much, and leave the
// work of up to two frames for the interval after it. Display, sound and pacing
// only: it must not touch the guest or unwind it.
std::function<void()> g_frame_early_present_hook;
unsigned long long g_early_presented_vblank_start = 0;
// Sticky quit: once the present hook requests exit, EVERY subsequent yield must
// unwind (return true) so the guest's whole host call stack pops back to the
// runner — one return only frees one frame. Cleared when a hook is (re)set.
bool g_frame_present_quit = false;
void gbarecomp::runtime_request_mod_stop() { g_frame_present_quit = true; }
// One-shot (non-sticky) unwind requested from inside the hook: the guest pops
// back to the runner once and the runner redispatches the published PC.
// Diagnostic replay playback uses it after restoring its first checkpoint so
// the restored machine never resumes inside an unrelated host call chain.
bool g_frame_present_unwind = false;
// True only while the present hook runs: an unwind request made anywhere else
// (the runner loop, where the guest is already unwound) has nothing to do.
bool g_in_frame_present_hook = false;

// Present-in-place deliberately preserves the generated host call chain across
// frames, but some guest script engines keep a call active for thousands of
// frames. Periodically unwind at a completed VBlank before the fixed generated
// call-return stack reaches its hard limit. The runner immediately redispatches
// the already-published PC, so guest execution is unchanged.
constexpr uint32_t kPresentInPlaceCallDepthLimit = 512u;

uint32_t present_in_place_call_depth_limit() {
    static const uint32_t limit = [] {
        const char* value = std::getenv(
            "GBARECOMP_PRESENT_IN_PLACE_CALL_DEPTH");
        if (!value || value[0] == '\0')
            return kPresentInPlaceCallDepthLimit;
        const unsigned long parsed = std::strtoul(value, nullptr, 0);
        return parsed > 0u && parsed < 1024u
            ? static_cast<uint32_t>(parsed)
            : kPresentInPlaceCallDepthLimit;
    }();
    return limit;
}

// Present-in-place keeps the host call chain alive across frames, and the
// guest call-return depth above does not bound it: non-returning indirect
// transfers (BX/LDR PC chains through runtime_dispatch) nest host frames that
// never appear on the guest call stack. Measure the real host stack instead
// and unwind at a completed VBlank once it passes this budget. The runner
// redispatches the published PC, so guest execution is unchanged.
constexpr std::size_t kPresentInPlaceStackBudget = 1024u * 1024u;
std::uintptr_t g_present_stack_base = 0;

std::size_t present_in_place_stack_budget() {
    static const std::size_t budget = [] {
        const char* value = std::getenv("GBARECOMP_PRESENT_IN_PLACE_STACK_KB");
        if (!value || value[0] == '\0') return kPresentInPlaceStackBudget;
        const unsigned long kb = std::strtoul(value, nullptr, 0);
        return kb >= 64u && kb <= 64u * 1024u ? static_cast<std::size_t>(kb) * 1024u
                                              : kPresentInPlaceStackBudget;
    }();
    return budget;
}

std::size_t present_in_place_stack_used() {
    if (!g_present_stack_base) return 0;
    volatile char here = 0;
    const auto at = reinterpret_cast<std::uintptr_t>(&here);
    return g_present_stack_base > at ? g_present_stack_base - at : 0;
}

void runtime_mark_present_stack_base() {
    volatile char here = 0;
    g_present_stack_base = reinterpret_cast<std::uintptr_t>(&here);
}

void runtime_set_frame_present_hook(std::function<bool()> h) {
    g_frame_present_hook = std::move(h);
    g_frame_present_quit = false;
    g_frame_present_unwind = false;
}

void runtime_set_frame_early_present_hook(std::function<void()> h) {
    g_frame_early_present_hook = std::move(h);
    g_early_presented_vblank_start = g_runtime_vblank_starts;
}

void runtime_request_present_unwind() {
    if (g_in_frame_present_hook) g_frame_present_unwind = true;
}

void runtime_set_host_service_hook(std::function<void()> h) {
    g_host_service_hook = std::move(h);
}

void runtime_set_frame_start_hook(std::function<void()> h) {
    g_frame_start_hook = std::move(h);
}

void runtime_set_vblank_input_hook(std::function<void()> h) {
    g_vblank_input_hook = std::move(h);
}

// Block CPU timing boundary (see runtime_arm.h). Persistent reasons keep bit 1
// set while instruction granularity is required; the one-shot bit 0 is
// consumed here.
static inline uint32_t persistent_slow_path() {
    return (g_runtime_force_interp_hook || g_runtime_insn_trace || g_runtime_break_pc ||
            g_session_execution) ? 2u : 0u;
}
extern "C" bool runtime_block_boundary(uint32_t pending_cycles) {
    ++g_gba_stage.block_boundaries;
    g_runtime_slow_path = persistent_slow_path();
    if (pending_cycles) runtime_tick(pending_cycles);
    if (runtime_should_yield()) return true;
    if (g_runtime_insn_trace) runtime_insn_fp();
    // Hooks and sessions can change inside a presented frame.
    g_runtime_slow_path |= persistent_slow_path();
    return false;
}
// An embedded client can poll several flags across generated functions.
// Observe one lap starting anywhere in that loop, within one device interval.
// Only admit Thumb literal loads, byte loads from work RAM, immediate compares
// and conditional branches. No writes, calls, devices or instruction hooks.
// Start over at every scheduler boundary, even if the PC hasn't changed.
namespace {
struct SessionPoll {
    uint32_t regs[16], cpsr, prefetch;
    unsigned long long start, epoch;
    unsigned remaining;
};
SessionPoll session_poll{};

static void observe_session_poll(const gba::GbaBus& bus) {
    auto& p = session_poll;
    const uint32_t pc = g_cpu.R[15];
    if (!g_session_instruction_started) {
        p.remaining = 0;
        if (!g_idle_elision_on || !(g_cpu.cpsr & CPSR_T_BIT) || g_irq_nest_depth ||
            g_runtime_shadow_tick || g_runtime_insn_trace || g_runtime_trace_enabled ||
            g_runtime_break_pc || g_runtime_force_interp_hook || g_runtime_fn_entry_hook ||
            g_runtime_bus_read_override || g_runtime_thumb_alu_imm_override ||
            gbarecomp::g_sampling.load(std::memory_order_relaxed)) return;
        std::copy_n(g_cpu.R, 16, p.regs);
        p.cpsr = g_cpu.cpsr;
        p.prefetch = g_runtime_waits.last_prefetched_pc;
        p.start = g_runtime_cycles;
        p.epoch = g_idle_disturb_epoch;
        p.remaining = 17;
    } else if (pc == p.regs[15]) {
        p.remaining = 0;
        const auto period = g_runtime_cycles - p.start;
        if (!period || g_runtime_cycles >= g_session_slice_deadline ||
            p.epoch != g_idle_disturb_epoch || p.cpsr != g_cpu.cpsr ||
            p.prefetch != g_runtime_waits.last_prefetched_pc ||
            !std::equal(p.regs, p.regs + 15, g_cpu.R)) return;

        // The session will advance the devices once on return. Leave the
        // instruction that reaches the event to the ordinary generated path.
        const auto laps = (g_session_slice_deadline - g_runtime_cycles - 1) / period;
        if (laps) {
            g_runtime_cycles += laps * period;
            g_idle_skipped_cycles += laps * period;
            g_idle_skipped_iters += laps;
            ++g_idle_confirmed_sites;
        }
        return;
    }
    uint32_t op;
    if (!--p.remaining || !bus.native_ram_read<2>(pc, op)) {
        p.remaining = 0;
        return;
    }
    if ((op & 0xf800u) == 0x4800u || (op & 0xf800u) == 0x2800u ||
        (op >= 0xd000u && op < 0xde00u)) return;
    if ((op & 0xf800u) == 0x7800u) {
        const auto region = (g_cpu.R[(op >> 3) & 7u] + ((op >> 6) & 31u)) >> 24;
        if (region == 2 || region == 3) return;
    }
    p.remaining = 0;
}
} // namespace

extern "C" bool runtime_should_yield(void) {
    // Host-stack budget guard: branch/dispatch chains that fail to unwind
    // (e.g. a busy-wait split across generated functions whose wake flag
    // never arrives) nest host frames without bound on finite-stack threads
    // (mobile game thread; desktop TCP game thread — armed via
    // host_stack_guard_arm_current). Unwind at the same instruction-boundary
    // protocol as the vblank yield, gated the same way (never inside a live
    // IRQ handler, whose dispatch must complete), before the stack is
    // exhausted. Inert while no budget is armed.
    if constexpr (gbarecomp::host_stack_guard_supported()) {
        char probe;
        const bool in_handler = g_irq_nest_depth != 0u;
        const bool fire =
            (in_handler ? gbarecomp::host_stack_critically_low(&probe)
                        : gbarecomp::mobile_stack_over_budget(&probe));
        if (fire) {
            static unsigned long long guard_unwinds = 0;
            ++guard_unwinds;
            if (guard_unwinds <= 4u ||
                (guard_unwinds & (guard_unwinds - 1u)) == 0u) {
                std::fprintf(stderr,
                    "runtime: host-stack guard unwind count=%llu pc=0x%08X"
                    "%s\n",
                    guard_unwinds, g_cpu.R[15],
                    in_handler ? " (nested)" : "");
            }
            return true;
        }
    }
    if (g_session_execution) {
        if (gbarecomp::runtime_dispatch_suspended()) return true;
        auto* bus = gbarecomp::g_active_bus;
        // A lone Joy Bus client synchronizes on actual device accesses.
        // Do not decode every guest opcode again to predict those accesses.
        const bool safe = g_session_slice && bus &&
            (g_solo_clock || gbarecomp::multiplayer_slice_safe(*bus,g_cpu));
        if (g_session_instruction_started && (!g_session_slice || g_session_slice_stopped ||
            !safe || g_runtime_cycles >= g_session_slice_deadline)) {
            g_gba_session_yield = !g_session_slice ? GBA_SESSION_YIELD_INSTRUCTION :
                (g_session_slice_stopped || !safe) ? GBA_SESSION_YIELD_UNSAFE : GBA_SESSION_YIELD_DEADLINE;
            return gbarecomp::runtime_suspend_dispatch();
        }
        if (bus && bus->io().irq_pending() && !(g_cpu.cpsr & CPSR_I_BIT)) {
            runtime_irq(g_cpu.R[15]);
            if (gbarecomp::runtime_dispatch_suspended()) return true;
        }
        if (g_solo_clock) {
            if (!g_session_instruction_started || session_poll.remaining)
                observe_session_poll(*bus);
            g_solo_instruction_start = g_runtime_cycles;
        }
        g_session_instruction_started = true;
        if (!safe) g_session_slice_stopped = true;
    }
    auto* bus = gbarecomp::g_active_bus;

    // ── BIOS open-bus prefetch latch (MC-HP-002) ─────────────────────────
    // Called once per guest instruction (the generated prologue calls this with
    // g_cpu.R[15] == the current PC). While PC is in the BIOS, keep the bus's
    // biosPrefetch latch current; when the BIOS hands control to the cart it
    // then holds the prefetch at the exit instruction — exactly what a later
    // cart read of the protected BIOS region must return (mGBA biosPrefetch;
    // for the GBA SWI return at BIOS 0x188 that is mem[0x190]=0xE3A02004). A
    // single compare per instruction; the image read happens only inside the
    // BIOS. See gba_bus.cpp prefetch_word / the open-bus read paths.
    if (bus && g_cpu.R[15] < 0x00004000u)
        bus->latch_bios_prefetch(g_cpu.R[15], (g_cpu.cpsr & CPSR_T_BIT) != 0);
    if (g_session_execution) return false;

    // Generated direct calls can enter mutable/self-modifying code without
    // crossing runtime_dispatch. Unwind stale AOT at its per-instruction
    // prologue; the outer execution loop will re-enter this PC through the
    // live interpreter. Do not re-trigger while the interpreter itself checks
    // the ordinary halt/frame/debug yield conditions below.
    if (!g_runtime_force_interp_step_active &&
        g_runtime_force_interp_hook &&
        g_runtime_force_interp_hook(
            g_cpu.R[15] & ~1u,
            (g_cpu.cpsr & CPSR_T_BIT) != 0 ? 1 : 0)) {
        return true;
    }

    // Present-in-place quit: fully unwind the guest to the runner once requested.
    if (g_frame_present_quit) return true;

    bool halted = bus && bus->io().halted();

    // Some games, including Pokemon FireRed, busy-wait on a VBlank flag instead
    // of entering HALT. Yield once per VBlank-start in normal guest modes so the
    // host runner can present frames, poll input, and honor --frames even while
    // the guest stays inside one long-running dispatch. Do NOT yield from inside
    // an exception handler; runtime_irq runs the whole IRQ chain synchronously
    // (runtime_dispatch(0x18) between ++/-- g_irq_nest_depth), so yielding there
    // would unwind that nested dispatch and abandon the handler before it acks
    // the interrupt — the FireRed VBlank freeze. The cpsr mode alone is NOT a
    // sufficient guard: a GBA IRQ dispatcher (intr_main) switches IRQ→System mode
    // mid-handler to allow nested IRQs, so it would pass a User/System-mode test
    // while still inside the IRQ. Gate on the live IRQ nesting depth too.
    static const bool yield_on_vblank = [] {
        const char* e = std::getenv("GBARECOMP_YIELD_ON_VBLANK");
        return !(e && e[0] == '0' && e[1] == '\0');
    }();
    if (g_irq_nest_depth != 0u && g_frame_early_present_hook &&
        g_runtime_vblank_starts != g_runtime_yielded_vblank_start &&
        g_runtime_vblank_starts != g_early_presented_vblank_start) {
        g_early_presented_vblank_start = g_runtime_vblank_starts;
        g_frame_early_present_hook();
    }
    if (yield_on_vblank && g_irq_nest_depth == 0u &&
        g_runtime_vblank_starts != g_runtime_yielded_vblank_start) {
        const uint32_t mode = g_cpu.cpsr & 0x1Fu;
        if (mode == 0x10u || mode == 0x1Fu) {
            g_runtime_yielded_vblank_start = g_runtime_vblank_starts;
            // Present-in-place when a hook is registered (windowed runner): the
            // frame is presented from here and the guest resumes WITHOUT
            // unwinding — no interior-PC re-dispatch, so no frame-boundary
            // dispatch-miss. Only unwind (return true) when the hook asks to
            // quit. With no hook (headless/TCP), keep the original unwind path.
            if (g_frame_present_hook) {
                g_in_frame_present_hook = true;
                bool quit = g_frame_present_hook();
                g_in_frame_present_hook = false;
                if (quit) {
                    g_frame_present_quit = true;  // sticky: full unwind
                    return true;
                }
                if (g_frame_present_unwind) {
                    g_frame_present_unwind = false;
                    return true;
                }
                const uint32_t call_depth = runtime_call_stack_depth();
                const uint32_t call_depth_limit =
                    present_in_place_call_depth_limit();
                if (call_depth >= call_depth_limit) {
                    static unsigned long long forced_unwinds = 0;
                    ++forced_unwinds;
                    // Keep the diagnostic useful without flooding stderr in a
                    // guest that repeatedly builds long-lived script chains.
                    if ((forced_unwinds & (forced_unwinds - 1u)) == 0u) {
                        std::fprintf(stderr,
                            "runtime: present-in-place call-depth unwind "
                            "depth=%u limit=%u count=%llu pc=0x%08X\n",
                            call_depth, call_depth_limit, forced_unwinds,
                            g_cpu.R[15]);
                    }
                    return true;
                }
                const std::size_t stack_used = present_in_place_stack_used();
                if (stack_used >= present_in_place_stack_budget()) {
                    static unsigned long long stack_unwinds = 0;
                    ++stack_unwinds;
                    if ((stack_unwinds & (stack_unwinds - 1u)) == 0u) {
                        std::fprintf(stderr,
                            "runtime: present-in-place host-stack unwind "
                            "used=%zu budget=%zu guest_depth=%u count=%llu "
                            "pc=0x%08X\n",
                            stack_used, present_in_place_stack_budget(),
                            call_depth, stack_unwinds, g_cpu.R[15]);
                    }
                    return true;
                }
                return false;
            }
            return true;
        }
    }

    // ── Always-on hang watchdog ──────────────────────────────────────
    // A healthy GBA game HALTs (VBlankIntrWait) ~60x/sec; the MC-HP-002
    // freeze is a busy-spin in the M4A mixer that NEVER halts (the PPU
    // still ticks, so frame counters keep advancing — "no frames" is the
    // wrong signal; "no HALT" is the right one). If we go many seconds of
    // wall-clock with no HALT, snapshot the live M4A state ONCE and keep
    // running (observation, not a fix). Enable with
    // GBARECOMP_HANG_WATCHDOG=1; tune seconds with GBARECOMP_HANG_SECONDS.
    static const bool wd_on = [] {
        const char* e = std::getenv("GBARECOMP_HANG_WATCHDOG");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    if (wd_on) {
        static const long long wd_secs = [] {
            const char* e = std::getenv("GBARECOMP_HANG_SECONDS");
            long long s = e ? std::atoll(e) : 0;
            return s > 0 ? s : 4;
        }();
        static bool tripped = false;
        static std::chrono::steady_clock::time_point last_halt =
            std::chrono::steady_clock::now();
        static unsigned long long last_vcount_spin_progress = 0;
        static unsigned long long last_vcount_spin_vblank = g_runtime_vblank_starts;
        static unsigned long long calls = 0;
        if (halted) {
            last_halt = std::chrono::steady_clock::now();
        } else if (g_vcount_spin_progress != last_vcount_spin_progress &&
                   g_runtime_vblank_starts != last_vcount_spin_vblank) {
            last_vcount_spin_progress = g_vcount_spin_progress;
            last_vcount_spin_vblank = g_runtime_vblank_starts;
            last_halt = std::chrono::steady_clock::now();
        } else if (!tripped && (++calls & 0xFFFFFull) == 0) {
            auto idle = std::chrono::steady_clock::now() - last_halt;
            if (std::chrono::duration_cast<std::chrono::seconds>(idle).count() >= wd_secs) {
                gbarecomp::dump_hang_state(
                    "guest has not HALTed for several seconds — likely a busy-spin "
                    "freeze (MC-HP-002 class)");
                tripped = true;
            }
        }
    }

    if (g_runtime_break_pc != 0u && g_cpu.R[15] == g_runtime_break_pc) {
        // Debug breakpoint hit — unwind to the exec loop. Env-gated forensic
        // hook: dump the instruction ring at the park. The last record is
        // the instruction that TRANSFERRED to the break pc (with its full
        // register set), so a breakpoint-caught anomaly is recoverable on
        // surfaces without an fp_save command (e.g. --tcp-observe).
        const char* fp = std::getenv("GBARECOMP_BREAK_FP");
        if (fp != nullptr && *fp != '\0') {
            const std::uint32_t n = runtime_fp_save_file(fp);
            std::fprintf(stderr,
                "runtime_break: pc=0x%08X — instruction ring dumped to %s "
                "(%u records)\n", g_cpu.R[15], fp, n);
        }
        return true;  // debug breakpoint hit — unwind to the exec loop
    }
    return halted;
}

namespace gbarecomp {
void runtime_capture_timing_context(RuntimeTimingContext& out) {
    out.cycles = g_runtime_cycles;
    out.vblank_starts = g_runtime_vblank_starts;
    out.yielded_vblank = g_runtime_yielded_vblank_start;
    out.pending_cycles = g_pending_cycles;
    out.event_budget = g_event_budget;
}
bool native_service_window_allowed() {
    // Session machines run whole native BIOS services inside one guest
    // instruction, as single play does; a shadow re-run never commits them.
    return !g_runtime_shadow_tick;
}
void runtime_restore_timing_values(const RuntimeTimingContext& in) {
    g_runtime_cycles = in.cycles;
    g_runtime_vblank_starts = in.vblank_starts;
    g_runtime_yielded_vblank_start = in.yielded_vblank;
    g_pending_cycles = in.pending_cycles;
    g_event_budget = in.event_budget;
}
void runtime_restore_timing_context(const RuntimeTimingContext& in) {
    g_runtime_cycles = in.cycles;
    g_runtime_vblank_starts = in.vblank_starts;
    g_runtime_yielded_vblank_start = in.yielded_vblank;
    g_pending_cycles = in.pending_cycles;
    g_event_budget = in.event_budget;
    // These are speculative idle proofs, not guest state. Invalidating them
    // on rebinding prevents one machine's proof being applied to another.
    g_idle_sites.clear();
    g_last_mmio_read_addr = g_last_mmio_read_width = g_last_mmio_read_pc = 0;
    g_vcount_spin_progress = 0;
    ++g_idle_disturb_epoch;
    ++g_runtime_state_epoch;
}
void runtime_session_execution(bool enabled) {
    g_runtime_native_region_context=enabled?0u:1u;
    g_session_execution = enabled;
    g_solo_clock = nullptr;
    g_session_instruction_started = false;
    g_session_slice = false;
    g_session_private_memory_owner = nullptr;
    g_session_private_memory_deadline = 0;
    g_session_private_memory_owner_check = nullptr;
}
// No device edge can precede the slice horizon. Consume just the prefix
// before the MMIO or BIOS operation. The scheduler then owns the suffix
// including any DMA debt, new IRQ, HALT or timer configuration.
void runtime_session_sync_device_access() {
    if (!g_solo_clock || g_in_device_tick || g_session_slice_stopped) return;
    g_session_slice_stopped=true;
    if (!g_session_instruction_started || g_solo_instruction_start <= *g_solo_clock) return;
    const auto delta=static_cast<std::uint32_t>(g_solo_instruction_start - *g_solo_clock);
    tick_devices(g_active_bus,g_active_ppu,delta);
    g_active_bus->rtc().advance_emulated_clock(delta);
    *g_solo_clock=g_solo_instruction_start;
}
void runtime_session_begin_instruction() {
    g_solo_clock = nullptr;
    g_session_instruction_started = false; g_session_slice = false;
}
void runtime_session_begin_slice(std::uint64_t deadline,std::uint64_t* solo_clock) {
    g_solo_clock = solo_clock;
    g_session_instruction_started = false; g_session_slice = true;
    g_session_slice_stopped = false; g_session_slice_deadline = deadline;
}
void runtime_session_ram_dispatch_boundary(std::uint32_t pc) {
    if (!g_session_execution) return;
    if (g_session_instruction_started) {
        // The generated caller already installed any return continuation.
        // Resume at its target after every machine's devices pay the caller's
        // cycle debt, before even the callback's validation reads take place.
        g_cpu.R[15]=pc;
        throw RuntimeDispatchYield{};
    }
    // A callback is trusted native coverage, but not decoded by the batching
    // classifier. Its generated body runs through the reference safe points.
    g_session_slice=false;
    g_solo_clock=nullptr;
}
void runtime_session_private_memory_owner(const void* owner, std::uint64_t deadline,
    bool (*check)(const void*, const gba::GbaBus&)) {
    g_session_private_memory_owner = owner;
    g_session_private_memory_deadline = deadline;
    g_session_private_memory_owner_check = check;
}
bool runtime_session_private_memory_begin(RuntimeNativeRegion& region, std::uint32_t cycles) {
#if defined(GBA_COSIM)
    return false;
#else
    auto* bus = active_bus();
    auto* ppu = active_ppu();
    if (!g_session_execution || !g_session_private_memory_owner_check ||
        g_session_instruction_started || !bus || !ppu ||
        !g_session_private_memory_owner_check(g_session_private_memory_owner, *bus) ||
        !cycles || cycles > 65536 || !(g_cpu.cpsr & CPSR_I_BIT) ||
        g_runtime_cycles > g_session_private_memory_deadline ||
        cycles > g_session_private_memory_deadline - g_runtime_cycles ||
        g_runtime_shadow_tick || g_force_interp || g_runtime_force_interp_step_active ||
        g_runtime_force_interp_hook || g_runtime_fn_entry_hook || g_runtime_insn_trace ||
        g_runtime_trace_enabled || g_runtime_break_pc || g_runtime_bus_read_override ||
        g_runtime_thumb_alu_imm_override ||
        gba::g_rom_read16_override || gba::g_rom_read32_override ||
        bus->has_write_observer() || bus->matrix().active() || bus->io().halted() ||
        bus->io().pending_dma_steal_cycles() ||
        gbarecomp::g_sampling.load(std::memory_order_relaxed)) return false;
    // Neither PPU DMA nor timer/FIFO DMA may observe an intermediate RAM
    // publication. Audio's intervening sample events consume only its owned
    // FIFO state. Serial completion changes device registers/IF, not RAM, and
    // cannot enter a guest handler while CPSR.I remains set.
    if (cycles >= ppu->cycles_until_next_event() ||
        cycles >= bus->io().cycles_until_next_timer_event()) return false;
    region.owner_bus = bus;
    region.start_cycles = g_runtime_cycles;
    region.bound = cycles;
    return true;
#endif
}
void runtime_session_private_memory_end(RuntimeNativeRegion& region) {
    auto* bus = active_bus();
    if (!g_session_execution || !bus || region.owner_bus != bus ||
        region.start_cycles != g_runtime_cycles || region.cycles != region.bound ||
        g_runtime_cycles > g_session_private_memory_deadline ||
        region.cycles > g_session_private_memory_deadline - g_runtime_cycles ||
        !(g_cpu.cpsr & CPSR_I_BIT) || !(region.cpu.cpsr & CPSR_I_BIT)) {
        std::fprintf(stderr, "runtime: invalid private-memory settlement\n");
        std::abort();
    }
    std::copy_n(region.cpu.R, 16, g_cpu.R);
    g_cpu.cpsr = region.cpu.cpsr;
    g_runtime_waits = region.waits;
    g_idle_disturb_epoch += region.writes;
    if (region.had_read) {
        bus->set_bios_access_enabled(false);
        bus->note_pc(region.last_read_pc, (g_cpu.cpsr & CPSR_T_BIT) != 0);
    }
    g_runtime_compiled_guest_instructions += region.instructions;
    region.owner_bus = nullptr;
    g_session_instruction_started = true;
    g_session_slice_stopped = true;
    runtime_tick(region.cycles);
}
void runtime_session_tick_devices(std::uint32_t cycles) {
    if (g_active_bus && g_active_ppu) tick_devices(g_active_bus, g_active_ppu, cycles);
}
bool runtime_session_tick_owned_devices(gba::GbaBus& bus, gba::GbaPpu& ppu,
    RuntimeTimingContext& timing, std::uint32_t pc, std::uint32_t cycles) {
#if defined(GBA_COSIM)
    return false;
#else
    // All raster/provider callbacks retain their complete legacy execution
    // window. DMA observers and cartridge hooks may also inspect guest CPU
    // state; ordinary hardware audio/timers/SIO operate on their owned devices.
    if (!g_session_execution || !cycles || cycles >= ppu.cycles_until_next_event() ||
        bus.has_write_observer() || gba::g_rom_read16_override ||
        gba::g_rom_read32_override || g_runtime_shadow_tick)
        return false;
    set_active_bus(&bus); set_active_ppu(&ppu);
    runtime_restore_timing_context(timing);
    // GbaIo records DMA/IRQ diagnostics through runtime_current_pc(). No
    // instruction/continuation executes in this interval. Restore even when
    // device advancement throws, leaving the last bound ARM window intact.
    struct DiagnosticPcScope {
        std::uint32_t previous = g_cpu.R[15];
        explicit DiagnosticPcScope(std::uint32_t value) { g_cpu.R[15] = value; }
        ~DiagnosticPcScope() { g_cpu.R[15] = previous; }
    } diagnostic_pc(pc);
    tick_devices(&bus, &ppu, cycles);
    runtime_capture_timing_context(timing);
    return true;
#endif
}
} // namespace gbarecomp

#if defined(GBARECOMP_NATIVE_REGIONS)
namespace {
uint64_t g_native_region_trials=0, g_native_region_accepted=0, g_native_region_instructions=0;
struct NativeRegionReport {
    ~NativeRegionReport() {
        if(g_native_region_trials) std::fprintf(stderr,
            "native_regions trials=%llu accepted=%llu instructions=%llu\n",
            static_cast<unsigned long long>(g_native_region_trials),
            static_cast<unsigned long long>(g_native_region_accepted),
            static_cast<unsigned long long>(g_native_region_instructions));
    }
} g_native_region_report;
}
#endif

extern "C" int runtime_instruction_run_should_yield(uint64_t* counter,
                                                    uint32_t remaining) {
    try { return runtime_should_yield() ? 1 : 0; }
    catch (...) { *counter -= remaining; throw; }
}

extern "C" int runtime_instruction_run_block_boundary(uint32_t pending_cycles,
                                                       uint64_t* counter,
                                                       uint32_t remaining) {
    try { return runtime_block_boundary(pending_cycles) ? 1 : 0; }
    catch (...) { *counter -= remaining; throw; }
}

extern "C" void runtime_instruction_run_tick(uint32_t cycles, uint64_t* counter,
                                             uint32_t remaining_after) {
    try { runtime_tick(cycles); }
    catch (...) { *counter -= remaining_after; throw; }
}

extern "C" uint64_t runtime_native_region_instruction_count() {
#if defined(GBARECOMP_NATIVE_REGIONS)
    return g_native_region_instructions;
#else
    return 0;
#endif
}

extern "C" bool runtime_native_region_begin(RuntimeNativeRegion* region,
    uint32_t count, uint32_t pc, uint32_t thumb) {
#if !defined(GBARECOMP_NATIVE_REGIONS) || defined(GBA_COSIM)
    (void)region; (void)count; (void)pc; (void)thumb;
    return false;
#else
    ++g_native_region_trials;
    auto* bus=gbarecomp::active_bus();
    auto* ppu=gbarecomp::active_ppu();
    if(!region || !bus || !ppu || count==0 || count>64 ||
       g_session_execution || g_runtime_shadow_tick || g_force_interp ||
       g_runtime_force_interp_step_active || g_runtime_force_interp_hook ||
       g_runtime_insn_trace || g_runtime_trace_enabled || g_runtime_break_pc ||
       g_runtime_bus_read_override || gba::g_rom_read16_override || gba::g_rom_read32_override ||
       bus->has_write_observer() || bus->io().halted() ||
       bus->io().pending_dma_steal_cycles() || bus->matrix().active() ||
       gbarecomp::g_sampling.load(std::memory_order_relaxed)) return false;
    static const bool cycle_probe=std::getenv("GBARECOMP_CYC_HI")!=nullptr;
    if(cycle_probe) return false;
    const uint32_t code_region=pc>>24;
    const uint32_t bytes=count*(thumb?2u:4u);
    const uint32_t offset=pc&0x01ffffffu;
    if(code_region<8 || code_region>13 || thumb>1 || (pc&(thumb?1u:3u)) || g_cpu.R[15]!=pc ||
       bool(g_cpu.cpsr&CPSR_T_BIT)!=bool(thumb) ||
       ((pc+bytes-1)>>24)!=code_region || offset>bus->rom_size() ||
       bytes>bus->rom_size()-offset || (offset<0xccu && offset+bytes>0xc0u) ||
       (!(g_cpu.cpsr&CPSR_I_BIT) && bus->io().irq_pending())) return false;
    if(runtime_should_yield()) return false;
    // Eligible instructions have no multiply, block transfer, branch or PC
    // write. Eight cycles cover fixed/internal/shift costs; a positive
    // prefetch adjustment cannot exceed the active sequential halfword wait.
    const uint32_t bound=runtime_native_region_bound(g_runtime_waits,count,pc);
    if(g_event_budget<=bound) return false;
    region->cpu.cpsr=g_cpu.cpsr;
    std::copy_n(g_cpu.R,16,region->cpu.R);
    region->waits=g_runtime_waits;
    region->ewram=bus->ewram_ptr();region->iwram=bus->iwram_ptr();
    region->rom=bus->rom_ptr();region->rom_bytes=static_cast<uint32_t>(bus->rom_size());
    region->cycles=region->writes=region->instructions=region->last_read_pc=0;
    region->had_read=false;region->bound=bound;
    region->owner_bus=bus;region->start_cycles=g_runtime_cycles;
    ++g_native_region_accepted;
    return true;
#endif
}

extern "C" void runtime_native_region_end(RuntimeNativeRegion* region) {
    auto* bus=gbarecomp::active_bus();
    if(!region || region->owner_bus!=bus || !bus ||
       region->start_cycles!=g_runtime_cycles || region->cycles>region->bound ||
       g_event_budget<=region->cycles) {
        std::fprintf(stderr,"runtime: invalid native-region settlement\n");
        std::abort();
    }
    std::copy_n(region->cpu.R,16,g_cpu.R);
    g_cpu.cpsr=region->cpu.cpsr;
    g_runtime_waits=region->waits;
    g_idle_disturb_epoch+=region->writes;
    if(region->had_read) {
        bus->set_bios_access_enabled(false);
        bus->note_pc(region->last_read_pc,(g_cpu.cpsr&CPSR_T_BIT)!=0);
    }
    const uint32_t instructions=region->instructions;
    g_runtime_compiled_guest_instructions += instructions;
#if defined(GBARECOMP_NATIVE_REGIONS)
    g_native_region_instructions+=instructions;
#endif
    region->owner_bus=nullptr;
    runtime_tick(region->cycles);
    if(g_host_service_hook && instructions>1)
        account_host_service_instructions(instructions-1);
}

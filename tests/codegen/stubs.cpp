// tests/codegen/stubs.cpp — host-side glue for the codegen test
// runner.
//
// The codegen test binary links gbarecomp_armv4t directly but does
// NOT pull in gbarecomp_runtime (which would drag in the real
// GbaBus, the runtime exec loop, etc.). To satisfy the linker we
// provide:
//   - bus_read_*/bus_write_* against a singleton FlatBus
//   - kDispatchTable + kDispatchTableLen (empty stubs)
//   - runtime_dispatch_miss + runtime_swi overrides that DO NOT
//     abort — they record what was called so the runner can
//     verify branch tests
//
// runtime_arm.cpp's stock runtime_dispatch_miss + runtime_swi are
// marked __attribute__((weak)) — these strong definitions win at
// link time.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "arm_ir.h"
#include "gba_waitstates.h"
#include "runtime_arm.h"
#include "stubs.h"

static RuntimeWaitTable power_on_waits() {
    RuntimeWaitTable t{};
    gba::waits_reset(t);
    return t;
}
// Declared extern "C" in runtime_arm.h.
RuntimeWaitTable g_runtime_waits = power_on_waits();

namespace codegen_test {
RuntimeWaitTable& g_waits = g_runtime_waits;
}  // namespace codegen_test

extern "C" uint32_t runtime_prefetch_stall_delta(uint32_t wait, uint32_t pc,
                                                 uint32_t thumb) {
    const int32_t w = static_cast<int32_t>(wait);
    return static_cast<uint32_t>(
        rwt_prefetch_stall(&codegen_test::g_waits, w, pc, thumb) - w);
}

namespace {

// Single bus shared across all test cases. The runner calls
// codegen_test::bus_reset() before each test and seeds it with the
// test case's mem_init entries.
std::vector<uint8_t> g_mem;
uint32_t             g_mem_base = 0;
bool                 g_mem_oob_seen = false;

inline bool in_range(uint32_t addr, std::size_t w) {
    if (addr < g_mem_base) return false;
    std::size_t off = addr - g_mem_base;
    return off + w <= g_mem.size();
}

}  // namespace

namespace codegen_test {

void bus_reset(uint32_t base, uint32_t size) {
    g_mem.assign(size, 0);
    g_mem_base = base;
    g_mem_oob_seen = false;
    g_last_dispatch_target = 0;
    g_dispatch_called = false;
    g_dispatch_fallback = nullptr;
    g_last_swi_imm = 0;
    g_swi_called = false;
    g_fellthrough = false;
    g_named_sink_called = false;
    g_mod_entry_calls = 0;
    g_mod_entry_pc = 0;
    g_ticked_cycles = 0;
    g_cpsr_at_first_tick = UINT32_MAX;
    g_unimplemented_called = false;
    if (g_unimplemented_op) {
        std::free(reinterpret_cast<void*>(
            const_cast<char*>(g_unimplemented_op)));
        g_unimplemented_op = nullptr;
    }
    g_unimplemented_pc = 0;
}

void bus_write_u32_direct(uint32_t addr, uint32_t v) {
    if (!in_range(addr, 4)) { g_mem_oob_seen = true; return; }
    uint8_t* p = &g_mem[addr - g_mem_base];
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

uint32_t bus_read_u32_direct(uint32_t addr) {
    if (!in_range(addr, 4)) { g_mem_oob_seen = true; return 0; }
    const uint8_t* p = &g_mem[addr - g_mem_base];
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool bus_oob_seen() { return g_mem_oob_seen; }
uint32_t bus_base() { return g_mem_base; }
uint32_t bus_size() { return static_cast<uint32_t>(g_mem.size()); }

const uint8_t* bus_data() {
    return g_mem.empty() ? nullptr : g_mem.data();
}

// Cycle accounting recorder (see stubs.h).
uint64_t g_ticked_cycles        = 0;
uint32_t g_cpsr_at_first_tick   = UINT32_MAX;

// Dispatch / SWI recorders.
uint32_t g_last_dispatch_target = 0;
bool     g_dispatch_called      = false;
void   (*g_dispatch_fallback)(uint32_t) = nullptr;
uint32_t g_last_swi_imm         = 0;
bool     g_swi_called           = false;
bool     g_fellthrough          = false;
bool     g_named_sink_called    = false;
unsigned g_mod_entry_calls      = 0;
uint32_t g_mod_entry_pc         = 0;
bool     g_unimplemented_called = false;
const char* g_unimplemented_op  = nullptr;
uint32_t g_unimplemented_pc     = 0;

}  // namespace codegen_test

// ── DispatchEntry definitions ──────────────────────────────────────
// runtime_arm.cpp declares:
//   struct DispatchEntry {
//       uint32_t addr; uint8_t thumb; uint8_t resume; void (*fn)(void);
//   };
//   extern "C" const DispatchEntry kDispatchTable[];
//   extern "C" const unsigned kDispatchTableLen;
// Reserve two entries for stale mutable-code regression tests. Other
// dispatches reach runtime_dispatch_miss, which we override below.
struct DispatchEntry {
    uint32_t addr;
    uint8_t thumb;
    uint8_t resume;
    void (*fn)(void);
};

static void fixed_ram_stub(void) { codegen_test::g_named_sink_called = true; }
extern "C" const DispatchEntry kDispatchTable[2] = {
    {0x03001002u, 1u, 0u, fixed_ram_stub},
    {0x08001002u, 1u, 0u, fixed_ram_stub},
};
extern "C" const unsigned kDispatchTableLen = 2u;

// BIOS dispatch table — empty for L1 tests. The runtime consults
// kBiosDispatchTable first for PC < 0x4000; with length 0 every BIOS
// PC falls through to kDispatchTable, then to runtime_dispatch_miss,
// which is the stubbed recorder above.
extern "C" const DispatchEntry kBiosDispatchTable[1] = {
    {0xFFFFFFFFu, 0u, 0u, nullptr},
};
extern "C" const unsigned kBiosDispatchTableLen = 0u;

// VBlank-start counter the runtime defines in runtime_bus_bridge.cpp and
// runtime_arm.cpp references for the watchpoint frame-gate. The L1 codegen
// harness links the armv4t lib without the runtime, so it provides its own.
extern "C" unsigned long long g_runtime_vblank_starts = 0;

// Cumulative guest-cycle clock. The production definition + increment live in
// runtime_bus_bridge.cpp (not linked here); runtime_arm.cpp's runtime_trace_event
// stamps it and runtime_trace_reset zeroes it, so the L1 harness must supply the
// symbol. The stub runtime_tick below doesn't touch it (no cycle-aligned diffing
// in unit tests), so it simply stays 0.
extern "C" unsigned long long g_runtime_cycles = 0;
extern "C" int g_force_interp = 0;

extern "C" void runtime_force_interp_step(void) {}
extern "C" int runtime_bridge_interpret(uint32_t, bool, uint32_t, uint64_t) {
    return 0;
}

// ── Bus accessors used by generated test functions ─────────────────

extern "C" uint8_t bus_read_u8(uint32_t addr) {
    if (!in_range(addr, 1)) { g_mem_oob_seen = true; return 0; }
    return g_mem[addr - g_mem_base];
}

extern "C" uint16_t bus_read_u16(uint32_t addr) {
    if (!in_range(addr, 2)) { g_mem_oob_seen = true; return 0; }
    const uint8_t* p = &g_mem[addr - g_mem_base];
    return static_cast<uint16_t>(p[0]) |
           (static_cast<uint16_t>(p[1]) << 8);
}

extern "C" uint32_t bus_read_u32(uint32_t addr) {
    return codegen_test::bus_read_u32_direct(addr);
}

extern "C" void bus_write_u8(uint32_t addr, uint8_t v) {
    if (!in_range(addr, 1)) { g_mem_oob_seen = true; return; }
    g_mem[addr - g_mem_base] = v;
}

extern "C" void bus_write_u16(uint32_t addr, uint16_t v) {
    if (!in_range(addr, 2)) { g_mem_oob_seen = true; return; }
    uint8_t* p = &g_mem[addr - g_mem_base];
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

extern "C" void bus_write_u32(uint32_t addr, uint32_t v) {
    codegen_test::bus_write_u32_direct(addr, v);
}

// ── Test-specific definitions of the runtime-level helpers ─────────
// gbarecomp_armv4t has no defaults for runtime_dispatch_miss and
// runtime_unimplemented_op (production builds get those from
// src/runtime/runtime_arm_default_aborts.cpp). Tests link only the
// armv4t lib, so we MUST supply them here — and we make them
// record-instead-of-abort so the runner can verify branch /
// unimplemented-op behavior cleanly.
//
// runtime_swi is NOT overridden — the production version in
// runtime_arm.cpp does the SVC exception entry and calls
// runtime_dispatch(0x08). That dispatch falls through to the stub
// runtime_dispatch_miss below, which records and returns. SWI tests
// then observe exception-entry state + that dispatch was called
// for pc=0x08.

extern "C" void tc_named_sink(void) {
    codegen_test::g_named_sink_called = true;
}

extern "C" void codegen_test_fellthrough(void) {
    codegen_test::g_fellthrough = true;
}

extern "C" void runtime_dispatch_miss(uint32_t target_pc) {
    codegen_test::g_dispatch_called = true;
    codegen_test::g_last_dispatch_target = target_pc;
    if (codegen_test::g_dispatch_fallback)
        codegen_test::g_dispatch_fallback(target_pc);
}

// Stage-2 self-heal third dispatch tier. The L1 harness links only
// gbarecomp_armv4t (not the runtime lib that defines the real one), so supply a
// null stub: no overlay is ever healed under test, every dispatch falls through
// to the recorder above.
extern "C" int overlay_try_dispatch(uint32_t /*pc*/, int /*thumb*/) {
    return 0;
}

extern "C" void runtime_unimplemented_op(const char* op_name,
                                          uint32_t pc) {
    codegen_test::g_unimplemented_called = true;
    if (op_name) {
        codegen_test::g_unimplemented_op = strdup(op_name);
    } else {
        codegen_test::g_unimplemented_op = nullptr;
    }
    codegen_test::g_unimplemented_pc = pc;
    // Don't abort — let the runner report the failure cleanly.
}

extern "C" void runtime_irq_check(void) {}

extern "C" void runtime_tick(uint32_t cycles) {
    // Accumulate so the runner can diff the recompiled instruction's
    // total cycle cost against the interpreter's per-instruction count.
    // (No PPU/audio/IRQ side effects here — production runners link the
    // real runtime_tick from runtime_bus_bridge.cpp for those.)
    if (codegen_test::g_cpsr_at_first_tick == UINT32_MAX)
        codegen_test::g_cpsr_at_first_tick = g_cpu.cpsr;
    codegen_test::g_ticked_cycles += cycles;
}

extern "C" bool runtime_should_yield(void) {
    return false;
}

extern "C" bool runtime_block_boundary(uint32_t pending_cycles) {
    if (pending_cycles) runtime_tick(pending_cycles);
    return runtime_should_yield();
}

// Generated run accounting uses the same exception refunds as the production
// bridge, while this runner retains its local cycle/yield implementations.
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

// The FlatBus on the interpreter side uses armv4t::Bus's default
// access_cycles (1 cycle / access), so the L1 cycle diff validates
// base costs, the shift/PC-write surcharges, multiply operand waits,
// and LDM/STM access *counts*. Region-specific waitstates live in
// gba::GbaBus::access_cycles (shared by both execution paths in the
// full build) and are exercised by the differential oracle, not here.
extern "C" uint32_t runtime_mem_cycles(uint32_t /*addr*/, uint32_t /*width*/,
                                       uint32_t /*sequential*/) {
    return 1u;
}

extern "C" uint32_t runtime_mul_cycles(uint32_t rs_value,
                                       uint32_t signed_variant,
                                       uint32_t extra) {
    return armv4t::mul_wait_cycles(rs_value, signed_variant != 0u, extra);
}

extern "C" int gba_mod_function_entry(uint32_t pc,int thumb,ArmCpuState* cpu) {
    if (thumb!=1 || cpu!=&g_cpu) std::abort();
    ++codegen_test::g_mod_entry_calls;
    codegen_test::g_mod_entry_pc=pc;
    return 0; // exercise the ordinary native path after a declined reviewed hook
}

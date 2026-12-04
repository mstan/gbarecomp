// tests/codegen/stubs.h — exposes the host-side glue that
// stubs.cpp provides to the test runner.

#pragma once

#include <cstdint>

#include "runtime_arm_types.h"

namespace codegen_test {

// Wait-state table shared by both sides of the diff: generated code reads it
// through g_runtime_waits, the interpreter's FlatBus through code_wait /
// prefetch_stall. The runner configures it per pass.
extern RuntimeWaitTable& g_waits;

// Re-seed the singleton bus before each test. `size` bytes starting
// at `base`. Also resets dispatch / SWI / unimplemented recorders.
void bus_reset(uint32_t base, uint32_t size);

// Bypass the C-ABI wrappers when seeding initial memory or reading
// final memory from the runner. (The runner shouldn't go through
// bus_read_u32/bus_write_u32 because those flip oob bookkeeping.)
void     bus_write_u32_direct(uint32_t addr, uint32_t v);
uint32_t bus_read_u32_direct(uint32_t addr);

bool     bus_oob_seen();
uint32_t bus_base();
uint32_t bus_size();
const uint8_t* bus_data();

// Filled in by the strong overrides of runtime_dispatch_miss / swi.
// The runner reads these after each test to assert branch behavior.
// Total cycles passed to runtime_tick during the most recent recomp
// function run. Reset by bus_reset(); compared by the runner against
// the interpreter's per-instruction cycle count.
extern uint64_t g_ticked_cycles;
// Packed CPSR observed by the first runtime_tick call. Exchange branches must
// publish their new T bit before the tick can deliver an IRQ.
extern uint32_t g_cpsr_at_first_tick;

extern uint32_t g_last_dispatch_target;
extern bool     g_dispatch_called;
// Optional real-interpreter fallback for authored guard tests; bus_reset clears it.
extern void   (*g_dispatch_fallback)(uint32_t);
extern uint32_t g_last_swi_imm;
extern bool     g_swi_called;
// Set by codegen_test_fellthrough(), which each generated tc_<idx> calls
// after its body: true iff control fell through past the instruction.
extern bool     g_fellthrough;
// Set when a named-target variant calls its resolved branch target.
extern bool     g_named_sink_called;
extern unsigned g_mod_entry_calls;
extern uint32_t g_mod_entry_pc;
extern bool     g_unimplemented_called;
extern const char* g_unimplemented_op;
extern uint32_t g_unimplemented_pc;

}  // namespace codegen_test

// tests/codegen/test_main.cpp — the L1 codegen test runner.
//
// For each entry in kTestCases:
//   1. Build an armv4t::CPUState + a per-test FlatBus from the
//      snapshot. Run armv4t::Interpreter::step on the decoded Instr.
//   2. Mirror the same snapshot into g_cpu and the singleton stub
//      bus. Invoke kTestFns[i]() (the generated recompiled function).
//   3. Diff: R[0..14] + (R[15] when the case is a branch) + CPSR +
//      memory + branch-side-effects (dispatch target, SWI imm).
//
// Any divergence is a real codegen bug to fix in arm_codegen.cpp.
// Per PRINCIPLES.md "Interpreter is informative, never load-bearing":
// the interpreter is the semantic reference. If the diff fails the
// FIX goes in the recompiler, never in the interpreter or in the
// generated code.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "arm_decode.h"
#include "arm_ir.h"
#include "bus.h"
#include "cpu_state.h"
#include "interpreter.h"
#include "overlay_abi.h"
#include "runtime_arm.h"
#include "runtime_context.h"
#include "stubs.h"
#include "test_cases.h"
#include "thumb_decode.h"
#include "gba_waitstates.h"

extern "C" int overlay_runtime_trace_gate_compile_smoke(
    const GbaOverlayCallbacks* callbacks);
extern "C" void ram_mutation_fixture_0(void);
extern "C" void ram_mutation_fixture_1(void);
extern "C" const TestFn kNativeParamFns[2][2];

namespace {

// ── Bus that mirrors stubs.cpp's singleton for the interpreter side
// of the diff. The two buses are seeded identically per-test, and
// the runner compares their contents at the end.
struct FlatBus : armv4t::Bus {
    std::vector<uint8_t> mem;
    uint32_t base = 0;
    bool oob = false;

    FlatBus(std::size_t size, uint32_t base_addr)
        : mem(size, 0), base(base_addr) {}

    bool in(uint32_t addr, std::size_t w) {
        if (addr < base) return false;
        std::size_t off = addr - base;
        return off + w <= mem.size();
    }

    uint8_t read8(uint32_t addr) override {
        if (!in(addr, 1)) { oob = true; return 0; }
        return mem[addr - base];
    }
    uint16_t read16(uint32_t addr) override {
        if (!in(addr, 2)) { oob = true; return 0; }
        const uint8_t* p = &mem[addr - base];
        return static_cast<uint16_t>(p[0]) |
               (static_cast<uint16_t>(p[1]) << 8);
    }
    uint32_t read32(uint32_t addr) override {
        if (!in(addr, 4)) { oob = true; return 0; }
        const uint8_t* p = &mem[addr - base];
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }
    void write8(uint32_t addr, uint8_t v) override {
        if (!in(addr, 1)) { oob = true; return; }
        mem[addr - base] = v;
    }
    void write16(uint32_t addr, uint16_t v) override {
        if (!in(addr, 2)) { oob = true; return; }
        uint8_t* p = &mem[addr - base];
        p[0] = static_cast<uint8_t>(v & 0xFF);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    }
    void write32(uint32_t addr, uint32_t v) override {
        if (!in(addr, 4)) { oob = true; return; }
        uint8_t* p = &mem[addr - base];
        p[0] = static_cast<uint8_t>(v & 0xFF);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    }
    // Fetch waits + prefetch come from the same table the generated side
    // reads through g_runtime_waits (stubs.cpp), exactly as the real GbaBus
    // and the runtime share gba::GbaBus::wait_table().
    uint32_t code_wait(uint32_t pc, bool thumb, bool seq) const override {
        return gba::waits_code(codegen_test::g_waits, pc, thumb, seq);
    }
    int32_t prefetch_stall(int32_t wait, uint32_t pc, bool thumb) override {
        return gba::waits_prefetch_stall(codegen_test::g_waits, wait, pc, thumb);
    }
};

// ── CPSR pack / unpack between interpreter-style and recomp-style ──
// The interpreter uses CPSR-as-struct (bitfields), while runtime_arm
// uses the packed uint32_t form.

uint32_t pack_cpsr(const armv4t::CPSR& c) {
    uint32_t r = c.mode & 0x1Fu;
    if (c.t) r |= (1u << 5);
    if (c.f) r |= (1u << 6);
    if (c.i) r |= (1u << 7);
    if (c.v) r |= (1u << 28);
    if (c.c) r |= (1u << 29);
    if (c.z) r |= (1u << 30);
    if (c.n) r |= (1u << 31);
    return r;
}

armv4t::CPSR unpack_cpsr(uint32_t w) {
    armv4t::CPSR c{};
    c.mode = static_cast<uint8_t>(w & 0x1Fu);
    c.t = (w >> 5) & 1u;
    c.f = (w >> 6) & 1u;
    c.i = (w >> 7) & 1u;
    c.v = (w >> 28) & 1u;
    c.c = (w >> 29) & 1u;
    c.z = (w >> 30) & 1u;
    c.n = (w >> 31) & 1u;
    return c;
}

// ── Setup helpers ──────────────────────────────────────────────────

armv4t::Instr decode_one(const TestCase& tc) {
    if (tc.thumb) {
        return armv4t::ThumbDecoder::decode(
            static_cast<uint16_t>(tc.word & 0xFFFFu), tc.pc);
    }
    return armv4t::ArmDecoder::decode(tc.word, tc.pc);
}

// Compute the singleton bus region: union of all mem_init addresses,
// rounded out generously. For simplicity we just give every test a
// 64 KB window from 0 — every test case's working set fits.
struct BusGeom { uint32_t base; uint32_t size; };
BusGeom default_bus_geom() { return {0u, 64u * 1024u}; }

void set_env_var(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void unset_env_var(const char* name) {
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

struct EnvSnapshot {
    struct Entry {
        const char* name;
        bool present;
        std::string value;
    };
    std::vector<Entry> entries;

    explicit EnvSnapshot(const char* const* names, std::size_t count) {
        entries.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const char* value = std::getenv(names[i]);
            entries.push_back({names[i], value != nullptr,
                               value ? std::string(value) : std::string()});
        }
    }

    ~EnvSnapshot() {
        for (const Entry& e : entries) {
            if (e.present) {
                set_env_var(e.name, e.value.c_str());
            } else {
                unset_env_var(e.name);
            }
        }
        runtime_trace_reset();
    }
};

constexpr const char* kTraceEnvVars[] = {
    "GBARECOMP_RUNTIME_TRACE",
    "GBARECOMP_TRACE_ON_DISPATCH_MISS",
    "GBARECOMP_ABORT_ON_BIOS_WRITE",
    "GBARECOMP_ABORT_ON_MEM_WRITE_ADDR",
    "GBARECOMP_ABORT_ON_MEM_READ_HIGH",
    "GBARECOMP_ABORT_AFTER_BRANCHES",
    "GBARECOMP_ABORT_ON_BRANCH_PC",
};

void clear_trace_env() {
    for (const char* name : kTraceEnvVars) unset_env_var(name);
}

void seed_trace_state() {
    std::memset(&g_cpu, 0, sizeof(g_cpu));
    for (uint32_t i = 0; i < 16; ++i) {
        g_cpu.R[i] = 0x10000000u + i * 0x1111111u;
    }
    g_cpu.cpsr = CPSR_N_BIT | CPSR_C_BIT | 0x1Fu;
    g_runtime_cycles = 0x123456789ull;
}

bool cpu_and_cycles_match(const ArmCpuState& cpu_before,
                          unsigned long long cycles_before) {
    return std::memcmp(&g_cpu, &cpu_before, sizeof(g_cpu)) == 0 &&
           g_runtime_cycles == cycles_before;
}

bool trace_event_preserves_guest_state(const char* label) {
    ArmCpuState cpu_before = g_cpu;
    unsigned long long cycles_before = g_runtime_cycles;
    runtime_trace_event(RUNTIME_TRACE_BRANCH, 0x08000100u, 0x08000200u,
                        0xA5A55A5Au, 0x1234u);
    if (!cpu_and_cycles_match(cpu_before, cycles_before)) {
        std::printf("FAIL runtime_trace_gate: %s mutated guest state\n",
                    label);
        return false;
    }
    return true;
}

bool expect_trace_state(const char* label, bool enabled) {
    if ((g_runtime_trace_enabled != 0u) != enabled) {
        std::printf("FAIL runtime_trace_gate: %s enabled=%u expected=%u\n",
                    label, g_runtime_trace_enabled, enabled ? 1u : 0u);
        return false;
    }
    return true;
}

bool expect_empty_trace(const char* label) {
    RuntimeTraceEntry entries[1] = {};
    uint32_t count = runtime_trace_copy_recent(entries, 1);
    if (count != 0u) {
        std::printf("FAIL runtime_trace_gate: %s copied %u entries\n",
                    label, count);
        return false;
    }
    return true;
}

bool run_runtime_trace_gate_cases() {
    EnvSnapshot env(kTraceEnvVars,
                    sizeof(kTraceEnvVars) / sizeof(kTraceEnvVars[0]));
    clear_trace_env();
    constexpr bool expected_enabled = GBARECOMP_DEBUG_RINGS != 0;

    runtime_trace_reset();
    if (!expect_trace_state("build profile", expected_enabled)) return false;
    seed_trace_state();
    if (!trace_event_preserves_guest_state("build-selected trace")) return false;
    if (!expected_enabled && !expect_empty_trace("player trace")) return false;

    set_env_var("GBARECOMP_RUNTIME_TRACE", "");
    runtime_trace_reset();
    if (!expect_trace_state("empty legacy trace env", expected_enabled)) return false;

    set_env_var("GBARECOMP_RUNTIME_TRACE", "0");
    runtime_trace_reset();
    if (!expect_trace_state("legacy trace env 0", expected_enabled)) return false;

    set_env_var("GBARECOMP_RUNTIME_TRACE", "1");
    runtime_trace_reset();
    if (!expect_trace_state("legacy trace env 1", expected_enabled)) return false;
    seed_trace_state();
    if (!trace_event_preserves_guest_state("enabled trace")) return false;
    RuntimeTraceEntry entries[1] = {};
    uint32_t count = runtime_trace_copy_recent(entries, 1);
    if (expected_enabled && (count != 1u || entries[0].kind != RUNTIME_TRACE_BRANCH ||
        entries[0].pc != 0x08000100u ||
        entries[0].cycles != 0x123456789ull)) {
        std::printf("FAIL runtime_trace_gate: enabled trace entry mismatch "
                    "count=%u kind=%u pc=0x%08X cycles=%llu\n",
                    count, entries[0].kind, entries[0].pc,
                    entries[0].cycles);
        return false;
    }
    if (!expected_enabled && !expect_empty_trace("legacy env cannot arm player trace")) return false;

    unset_env_var("GBARECOMP_RUNTIME_TRACE");
    runtime_trace_reset();
    if (!expect_trace_state("reset keeps build profile", expected_enabled)) {
        return false;
    }
    if (!expect_empty_trace("reset clears trace ring")) return false;

    set_env_var("GBARECOMP_ABORT_AFTER_BRANCHES", "0");
    runtime_trace_reset();
    if (!expect_trace_state("numeric branch-count watchpoint", expected_enabled)) {
        return false;
    }

    unset_env_var("GBARECOMP_ABORT_AFTER_BRANCHES");
    set_env_var("GBARECOMP_ABORT_ON_MEM_WRITE_ADDR", "0");
    runtime_trace_reset();
    if (!expect_trace_state("numeric mem-write watchpoint", expected_enabled)) {
        return false;
    }

    unset_env_var("GBARECOMP_ABORT_ON_MEM_WRITE_ADDR");
    set_env_var("GBARECOMP_ABORT_ON_BRANCH_PC", "0");
    runtime_trace_reset();
    if (!expect_trace_state("numeric branch-PC watchpoint", expected_enabled)) {
        return false;
    }

    unset_env_var("GBARECOMP_ABORT_ON_BRANCH_PC");
    set_env_var("GBARECOMP_ABORT_ON_BIOS_WRITE", "0");
    runtime_trace_reset();
    if (!expect_trace_state("existing BIOS watchpoint presence", expected_enabled)) {
        return false;
    }

    unset_env_var("GBARECOMP_ABORT_ON_BIOS_WRITE");
    set_env_var("GBARECOMP_ABORT_ON_MEM_READ_HIGH", "0");
    runtime_trace_reset();
    if (!expect_trace_state("existing mem-read-high presence", expected_enabled)) {
        return false;
    }

    return true;
}

bool run_overlay_runtime_trace_gate_cases() {
    unsigned trace_enabled = 0;
    GbaOverlayCallbacks callbacks = {};
    callbacks.runtime_trace_enabled = &trace_enabled;

    if (overlay_runtime_trace_gate_compile_smoke(&callbacks) != 0) {
        std::printf("FAIL overlay_runtime_trace_gate: disabled pointer read\n");
        return false;
    }
    trace_enabled = 1;
    if (overlay_runtime_trace_gate_compile_smoke(&callbacks) != 1) {
        std::printf("FAIL overlay_runtime_trace_gate: enabled pointer read\n");
        return false;
    }
    return true;
}

// ── Diff machinery ─────────────────────────────────────────────────

struct Diff {
    bool failed = false;
    std::string msg;
};

void note(Diff& d, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (!d.msg.empty()) d.msg += "\n    ";
    d.msg += buf;
    d.failed = true;
}

void diff_state(const TestCase& tc,
                const armv4t::CPUState& cpu_interp,
                const FlatBus& bus_interp,
                Diff& d) {
    // R[0..14]: always diff.
    for (int r = 0; r < 15; ++r) {
        if (g_cpu.R[r] != cpu_interp.R[r]) {
            note(d, "R[%d]: interp=0x%08X recomp=0x%08X",
                 r, cpu_interp.R[r], g_cpu.R[r]);
        }
    }
    // R[15]: only diff when the instruction branches. For non-
    // branch ops the interpreter has already advanced R[15] by
    // 4/2 while the recomp leaves it alone.
    if (tc.branches) {
        if (g_cpu.R[15] != cpu_interp.R[15]) {
            note(d, "R[15] (branch): interp=0x%08X recomp=0x%08X",
                 cpu_interp.R[15], g_cpu.R[15]);
        }
    }
    // CPSR: interpreter uses struct; pack and diff.
    uint32_t cpsr_interp = pack_cpsr(cpu_interp.cpsr);
    if (g_cpu.cpsr != cpsr_interp) {
        note(d, "CPSR: interp=0x%08X recomp=0x%08X (diff=0x%08X)",
             cpsr_interp, g_cpu.cpsr, cpsr_interp ^ g_cpu.cpsr);
    }
    // Memory: word-grained byte-equality over the entire bus
    // window. The two buses are seeded identically and the same
    // size; mismatches mean the recomp wrote something different.
    if (bus_interp.mem.size() != codegen_test::bus_size()) {
        note(d, "bus size mismatch: interp=%zu recomp=%u",
             bus_interp.mem.size(), codegen_test::bus_size());
    } else {
        const uint8_t* a = bus_interp.mem.data();
        const uint8_t* b = codegen_test::bus_data();
        std::size_t n = bus_interp.mem.size();
        for (std::size_t i = 0; i < n; ++i) {
            if (a[i] != b[i]) {
                note(d,
                    "mem[0x%08X]: interp=0x%02X recomp=0x%02X",
                    static_cast<uint32_t>(i + bus_interp.base),
                    a[i], b[i]);
                // Cap noise: only print the first 4 diffs.
                int extras = 0;
                for (std::size_t j = i + 1; j < n; ++j) {
                    if (a[j] != b[j]) ++extras;
                }
                if (extras) {
                    note(d, "+ %d more memory bytes differ", extras);
                }
                break;
            }
        }
    }
}

// ── Main per-case runner ───────────────────────────────────────────

// Wait-state configuration a pass runs under. `overlap` seeds the prefetch
// buffer just ahead of each instruction (exercising GBAMemoryStall's
// previous-loads path) instead of far away.
struct WaitConfig {
    const char* name;
    uint16_t waitcnt;
    uint32_t memctl;
    bool overlap;
};

void apply_wait_config(const WaitConfig& wc, const TestCase& tc) {
    gba::waits_reset(codegen_test::g_waits);
    gba::waits_apply_waitcnt(codegen_test::g_waits, wc.waitcnt);
    gba::waits_apply_memctl(codegen_test::g_waits, wc.memctl);
    codegen_test::g_waits.last_prefetched_pc =
        wc.overlap ? tc.pc + (tc.thumb ? 4u : 8u) + 6u : 0u;
}

const WaitConfig kPowerOn = {"power-on", 0x0000u, 0x0D000020u, false};

bool run_case(const TestCase& tc, std::size_t idx, TestFn fn,
              const WaitConfig& wc) {
    apply_wait_config(wc, tc);
    BusGeom geom = default_bus_geom();
    if (tc.mem_size) {
        geom = BusGeom{tc.mem_base, tc.mem_size};
    }

    // ── Interpreter path ─────────────────────────────────────────
    armv4t::Instr ins = decode_one(tc);

    armv4t::CPUState cpu_interp{};
    cpu_interp.cpsr = unpack_cpsr(tc.cpsr_init);
    cpu_interp.thumb = cpu_interp.cpsr.t;
    for (int r = 0; r < 16; ++r) cpu_interp.R[r] = tc.r_init[r];
    cpu_interp.R[15] = tc.pc;  // PC starts at the instruction's own addr

    FlatBus bus_interp(geom.size, geom.base);
    for (std::size_t k = 0; k < tc.mem_init_count; ++k) {
        bus_interp.write32(tc.mem_init[k].addr, tc.mem_init[k].value);
    }

    uint32_t saved_pc = cpu_interp.R[15];
    uint32_t interp_cycles = 0;
    const RuntimeWaitTable waits_before = codegen_test::g_waits;
    auto r = armv4t::Interpreter::step(cpu_interp, bus_interp, ins,
                                       &interp_cycles);
    const uint32_t interp_prefetched = codegen_test::g_waits.last_prefetched_pc;
    codegen_test::g_waits = waits_before;  // recomp starts from the same state
    if (r == armv4t::Interpreter::Result::NotImplemented) {
        std::printf("FAIL [%zu] %s: interpreter NotImplemented for "
                    "this instruction shape — fix the interpreter or "
                    "drop the case.\n", idx, tc.name);
        return false;
    }
    if (r == armv4t::Interpreter::Result::Undefined) {
        std::printf("FAIL [%zu] %s: interpreter Undefined.\n",
                    idx, tc.name);
        return false;
    }
    // For non-branch cases, restore PC so we diff against the
    // recomp's "PC unchanged" convention.
    if (!tc.branches) {
        cpu_interp.R[15] = saved_pc;
    }

    // ── Recomp path ──────────────────────────────────────────────
    std::memset(&g_cpu, 0, sizeof(g_cpu));
    for (int rg = 0; rg < 16; ++rg) g_cpu.R[rg] = tc.r_init[rg];
    g_cpu.cpsr = tc.cpsr_init;
    g_cpu.R[15] = tc.pc;  // matches the interpreter side

    codegen_test::bus_reset(geom.base, geom.size);
    for (std::size_t k = 0; k < tc.mem_init_count; ++k) {
        codegen_test::bus_write_u32_direct(
            tc.mem_init[k].addr, tc.mem_init[k].value);
    }

    fn();

    // Check for unimplemented op aborts.
    if (codegen_test::g_unimplemented_called) {
        std::printf("FAIL [%zu] %s: recomp hit runtime_unimplemented_op"
                    " op=%s pc=0x%08X — add lowering in arm_codegen.cpp\n",
                    idx, tc.name,
                    codegen_test::g_unimplemented_op
                        ? codegen_test::g_unimplemented_op : "(null)",
                    codegen_test::g_unimplemented_pc);
        return false;
    }

    // For non-branch cases the recomp doesn't touch R[15]; we
    // already restored cpu_interp.R[15], so the diff is direct.
    Diff d;
    diff_state(tc, cpu_interp, bus_interp, d);

    // Cycle-cost parity. The recomp's total runtime_tick() cycles for
    // this instruction must equal the interpreter's per-instruction
    // count. Both sides use armv4t::Bus::access_cycles == 1, so this
    // validates the fixed base cost, the register-shift and PC-write
    // surcharges, the multiply operand waits, and LDM/STM access counts;
    // region-specific waitstates live in gba::GbaBus and are checked by
    // the differential oracle, not here.
    if (codegen_test::g_ticked_cycles != interp_cycles) {
        note(d, "cycles [%s pc=0x%08X]: interp=%u recomp=%llu", wc.name,
             tc.pc, interp_cycles,
             static_cast<unsigned long long>(codegen_test::g_ticked_cycles));
    }
    if (codegen_test::g_waits.last_prefetched_pc != interp_prefetched) {
        note(d, "prefetch buffer [%s]: interp=0x%08X recomp=0x%08X", wc.name,
             interp_prefetched, codegen_test::g_waits.last_prefetched_pc);
    }
    // Tail-transfer contract. GBARECOMP_TAIL_* natively expands to
    // `call; return`, so a transfer that does not link must leave the
    // function, and an instruction the interpreter does not branch on must
    // continue to the next one. A transfer may leave by dispatching or, for a
    // self-loop, by returning with R15 set for the caller to redispatch. BL
    // keeps its continuation (call, then return-address check) and is exempt.
    const bool links = ins.op == armv4t::IrOp::BL ||
                       ins.op == armv4t::IrOp::BL_suffix ||
                       ins.op == armv4t::IrOp::BLX_reg;
    const uint32_t next_pc = tc.pc + (tc.thumb ? 2u : 4u);
    const bool taken = tc.branches && cpu_interp.R[15] != next_pc;
    if (!links && (taken || codegen_test::g_dispatch_called) &&
        codegen_test::g_fellthrough) {
        note(d, "transfer (dispatch=%d target=0x%08X) fell through instead "
                "of returning", codegen_test::g_dispatch_called ? 1 : 0,
             codegen_test::g_last_dispatch_target);
    }
    if (!taken && !codegen_test::g_dispatch_called &&
        !codegen_test::g_fellthrough) {
        note(d, "returned although nothing was transferred");
    }
    // Same instruction with its direct target resolved to a named function:
    // B must leave through GBARECOMP_TAIL_CALL, BL must call and continue its
    // return-address check, and a not-taken branch must call nothing.
    if (fn == kTestFns[idx] && kNamedTestFns[idx]) {
        std::memset(&g_cpu, 0, sizeof(g_cpu));
        for (int rg = 0; rg < 16; ++rg) g_cpu.R[rg] = tc.r_init[rg];
        g_cpu.cpsr = tc.cpsr_init;
        g_cpu.R[15] = tc.pc;
        codegen_test::bus_reset(geom.base, geom.size);
        for (std::size_t k = 0; k < tc.mem_init_count; ++k) {
            codegen_test::bus_write_u32_direct(
                tc.mem_init[k].addr, tc.mem_init[k].value);
        }
        kNamedTestFns[idx]();
        if (taken != codegen_test::g_named_sink_called) {
            note(d, "named target: taken=%d but named call=%d", taken ? 1 : 0,
                 codegen_test::g_named_sink_called ? 1 : 0);
        }
        if (taken && !links && codegen_test::g_fellthrough) {
            note(d, "named target: GBARECOMP_TAIL_CALL fell through");
        }
        if (!taken && !codegen_test::g_fellthrough) {
            note(d, "named target: not-taken branch did not fall through");
        }
    }
    // runtime_tick can synchronously deliver an IRQ. BX must therefore expose
    // the destination instruction-set mode before ticking, not merely before
    // dispatching the destination.
    if (ins.op == armv4t::IrOp::BX &&
        codegen_test::g_cpsr_at_first_tick != UINT32_MAX) {
        constexpr uint32_t kT = 1u << 5;
        if ((codegen_test::g_cpsr_at_first_tick & kT) !=
            (cpu_interp.cpsr.t ? kT : 0u)) {
            note(d, "BX mode at tick: expected T=%u, observed cpsr=0x%08X",
                 cpu_interp.cpsr.t ? 1u : 0u,
                 codegen_test::g_cpsr_at_first_tick);
        }
    }

    if (d.failed) {
        std::printf("FAIL [%zu] %s\n    %s\n",
                    idx, tc.name, d.msg.c_str());
        return false;
    }
    return true;
}

bool run_call_return_stack_cases() {
    runtime_init(nullptr);

    runtime_call_push_return(0x00000100u);
    runtime_call_push_return(0x00000200u);
    if (!runtime_call_should_return(0x00000101u)) {
        std::printf("FAIL runtime_call_return_stack: non-local return "
                    "did not match older frame\n");
        runtime_shutdown();
        return false;
    }
    if (runtime_call_should_return(0x00000200u)) {
        std::printf("FAIL runtime_call_return_stack: non-local return "
                    "left younger frame active\n");
        runtime_shutdown();
        return false;
    }

    runtime_call_push_return(0x00000300u);
    if (!runtime_call_should_return(0x00000301u)) {
        std::printf("FAIL runtime_call_return_stack: top-frame return "
                    "did not ignore THUMB bit\n");
        runtime_shutdown();
        return false;
    }

    runtime_shutdown();
    return true;
}

// A restored (host-less) stack that the guest never returns through must not
// abort a session when it fills: suspended multiplayer dispatch keeps these
// continuations, and MKSC's far-branch BLs used to leak one per frame.
bool run_call_return_eviction_cases() {
    auto fail = [](const char* why) {
        std::printf("FAIL runtime_call_return_eviction: %s\n", why);
        runtime_shutdown();
        return false;
    };
    constexpr uint32_t kCap = 1024u;
    std::vector<uint32_t> leaked(kCap);
    for (uint32_t i = 0; i < kCap; ++i) leaked[i] = 0x08001000u + i * 4u;

    // Full host-less stack: the next push evicts the older half.
    runtime_init(nullptr);
    const unsigned long long before = g_runtime_call_return_evictions;
    runtime_call_stack_restore(leaked.data(), kCap);
    runtime_call_push_return(0x08100000u);
    if (g_runtime_call_return_evictions != before + 1u)
        return fail("full host-less stack did not evict");
    if (runtime_call_stack_depth() != kCap / 2u + 1u)
        return fail("eviction did not drop exactly the older half");
    const uint32_t* s = runtime_call_stack_data();
    if (s[0] != leaked[kCap / 2u] || s[kCap / 2u - 1u] != leaked[kCap - 1u] ||
        s[kCap / 2u] != 0x08100000u)
        return fail("eviction reordered surviving entries");
    // Survivors still behave as return hints.
    if (!runtime_call_should_return(leaked[kCap - 1u]))
        return fail("surviving newest host-less entry no longer matches");

    // The host-less mark follows the depth down: a return into slot 3 leaves
    // 3 host-less entries. Filling the rest with host-backed pushes, the next
    // push may evict only from those 3 (the older 2), never a host frame.
    runtime_call_stack_restore(leaked.data(), 8u);
    if (!runtime_call_should_return(leaked[3]))
        return fail("return into restored frame did not match");
    for (uint32_t i = 0; i < kCap - 3u; ++i) runtime_call_push_return(0x09000000u + i * 4u);
    const unsigned long long mid = g_runtime_call_return_evictions;
    runtime_call_push_return(0x09F00000u);
    if (g_runtime_call_return_evictions != mid + 1u)
        return fail("host-less prefix below a full stack was not evicted");
    s = runtime_call_stack_data();
    if (runtime_call_stack_depth() != kCap - 1u || s[0] != leaked[2] ||
        s[1] != 0x09000000u)
        return fail("eviction touched host-backed frames or kept too many");
    runtime_shutdown();

    // Entries below the IRQ floor belong to the interrupted mainline and are
    // never evicted, even when host-less.
    gbarecomp::RuntimeArmContext ctx;
    ctx.returns = leaked;
    ctx.return_floor = kCap - 2u;
    runtime_init(nullptr);
    gbarecomp::runtime_restore_arm_context(ctx);
    const unsigned long long floor_before = g_runtime_call_return_evictions;
    runtime_call_push_return(0x08200000u);
    s = runtime_call_stack_data();
    if (g_runtime_call_return_evictions != floor_before + 1u ||
        runtime_call_stack_depth() != kCap ||
        s[kCap - 3u] != leaked[kCap - 3u] || s[kCap - 2u] != leaked[kCap - 1u] ||
        s[kCap - 1u] != 0x08200000u)
        return fail("eviction crossed the IRQ floor");
    runtime_shutdown();
    return true;
}

int thumb_alu_imm_test_override(uint32_t pc, uint32_t original,
                                uint32_t* out) {
    if (pc == 0x0800E2D2u && original == 12u) {
        *out = 15u;
        return 1;
    }
    if (pc == 0x080B291Cu && original == 240u) {
        *out = 360u;
        return 1;
    }
    return 0;
}

int thumb_alu_imm_accept_everything(uint32_t, uint32_t, uint32_t* out) {
    *out = 99u;
    return 1;
}

bool run_thumb_alu_immediate_override_cases() {
    std::size_t sub_idx = kTestCasesCount;
    std::size_t add_idx = kTestCasesCount;
    std::size_t unconfigured_idx = kTestCasesCount;
    std::size_t arm_cmp_idx = kTestCasesCount;
    for (std::size_t i = 0; i < kTestCasesCount; ++i) {
        if (std::strcmp(kTestCases[i].name,
                        "thumb_sub_imm_override_fixture") == 0) {
            sub_idx = i;
        } else if (std::strcmp(kTestCases[i].name,
                               "thumb_add_imm_override_fixture") == 0) {
            add_idx = i;
        } else if (std::strcmp(kTestCases[i].name, "thumb_mov_imm") == 0) {
            unconfigured_idx = i;
        } else if (std::strcmp(kTestCases[i].name,
                               "arm_cmp_imm_override_fixture") == 0) {
            arm_cmp_idx = i;
        }
    }
    if (sub_idx == kTestCasesCount || add_idx == kTestCasesCount ||
        unconfigured_idx == kTestCasesCount ||
        arm_cmp_idx == kTestCasesCount) {
        std::printf("FAIL thumb_alu_immediate_override: fixture missing\n");
        return false;
    }

    // The same exact-PC chokepoint supports ARM rotated immediates. This is
    // the form used by Minish Cap's IWRAM sprite renderer.
    std::memset(&g_cpu, 0, sizeof(g_cpu));
    g_cpu.R[2] = 300u;
    g_cpu.cpsr = 0x1Fu;
    g_runtime_thumb_alu_imm_override = thumb_alu_imm_test_override;
    kTestFns[arm_cmp_idx]();
    if (cpsr_n() != 1u || cpsr_z() != 0u || cpsr_c() != 0u ||
        cpsr_v() != 0u) {
        std::printf("FAIL alu_immediate_override: ARM accepted flags "
                    "cpsr=0x%08X\n", g_cpu.cpsr);
        g_runtime_thumb_alu_imm_override = nullptr;
        return false;
    }

    codegen_test::bus_reset(0u, 64u * 1024u);
    std::memset(&g_cpu, 0, sizeof(g_cpu));
    g_cpu.R[1] = 100u;
    g_cpu.cpsr = (1u << 5) | 0x1Fu;
    g_runtime_thumb_alu_imm_override = thumb_alu_imm_test_override;
    kTestFns[sub_idx]();
    if (g_cpu.R[1] != 85u || cpsr_c() != 1u || cpsr_n() != 0u ||
        cpsr_z() != 0u || cpsr_v() != 0u) {
        std::printf("FAIL thumb_alu_immediate_override: accepted value/flags "
                    "r1=%u cpsr=0x%08X\n", g_cpu.R[1], g_cpu.cpsr);
        g_runtime_thumb_alu_imm_override = nullptr;
        return false;
    }

    // The callback rejects this other exact PC, so the original immediate
    // remains in force.
    std::memset(&g_cpu, 0, sizeof(g_cpu));
    g_cpu.R[5] = 100u;
    g_cpu.cpsr = (1u << 5) | 0x1Fu;
    kTestFns[add_idx]();
    if (g_cpu.R[5] != 112u) {
        std::printf("FAIL thumb_alu_immediate_override: rejected site changed "
                    "r5=%u\n", g_cpu.R[5]);
        g_runtime_thumb_alu_imm_override = nullptr;
        return false;
    }

    // Even an accepting callback cannot affect an ordinary THUMB immediate:
    // the generator omitted the chokepoint because PC 0x100 was not opted in.
    std::memset(&g_cpu, 0, sizeof(g_cpu));
    g_cpu.cpsr = (1u << 5) | 0x1Fu;
    g_runtime_thumb_alu_imm_override = thumb_alu_imm_accept_everything;
    kTestFns[unconfigured_idx]();
    if (g_cpu.R[0] != 5u) {
        std::printf("FAIL thumb_alu_immediate_override: unconfigured site "
                    "changed r0=%u\n", g_cpu.R[0]);
        g_runtime_thumb_alu_imm_override = nullptr;
        return false;
    }

    // Null is the faithful fast path.
    g_runtime_thumb_alu_imm_override = nullptr;
    std::memset(&g_cpu, 0, sizeof(g_cpu));
    g_cpu.R[1] = 100u;
    g_cpu.cpsr = (1u << 5) | 0x1Fu;
    kTestFns[sub_idx]();
    if (g_cpu.R[1] != 88u) {
        std::printf("FAIL thumb_alu_immediate_override: null path r1=%u\n",
                    g_cpu.R[1]);
        return false;
    }
    return true;
}

}  // namespace

namespace {
uint8_t ram_match_memory[32] = {};
uint32_t ram_match_base = 0, ram_match_seen_base = 0, ram_match_seen_resume = 0;
const uint8_t* ram_match_view(uint32_t address, uint32_t size) {
    if (address < ram_match_base || address - ram_match_base > sizeof(ram_match_memory) ||
        size > sizeof(ram_match_memory) - (address - ram_match_base)) return nullptr;
    return ram_match_memory + (address - ram_match_base);
}
void ram_match_body() {
    ram_match_seen_base = g_runtime_native_ram_base;
    ram_match_seen_resume = g_runtime_resume_pc;
    g_runtime_resume_pc = 0;
}
bool run_native_ram_matching_cases() {
    const uint8_t code[] = {0x01, 0x20, 0x70, 0x47};
    const RuntimeNativeRamTemplate templates[] = {{code, sizeof(code), 1, ram_match_body,ram_match_body}};
    const RuntimeNativeRamEntry entries[] = {{0x4003u, 0, 0}, {0x8EE1u, 0, 2}};
    const auto previous_view = g_runtime_ram_code_view;
    g_runtime_ram_code_view = ram_match_view;
    runtime_register_native_ram_templates(templates, 1, entries, 2);
    bool ok = true;
    for (uint32_t base : {0x03001002u, 0x02001002u,0x08001002u,0x0C001002u}) {
        ram_match_base = base;
        std::memcpy(ram_match_memory, code, sizeof(code));
        g_cpu.cpsr = CPSR_T_BIT | 0x1Fu;
        g_runtime_native_ram_base = 0xA5A5u;
        g_runtime_resume_pc = 0x5A5Au;
        const auto ticks = codegen_test::g_ticked_cycles;
        ok &= runtime_has_static_entry(base, 1) != 0;
        ok &= runtime_has_static_entry(base+2, 1) != 0;
        ok &= runtime_has_static_entry(base, 0) == 0;
        ok &= g_runtime_native_ram_base == 0xA5A5u && g_runtime_resume_pc == 0x5A5Au;
        ok &= codegen_test::g_ticked_cycles == ticks;
        runtime_dispatch(base+2);
        ok &= ram_match_seen_base == base && ram_match_seen_resume ==
            (base>=0x08000000u ? 0x08000002u : 0x03000002u);
        ok &= runtime_native_ram_instruction_matches(base, 0x2001u, 2) != 0;
        // A cache hit must revalidate the complete body, including later bytes.
        ram_match_memory[2] ^= 1u;
        ok &= runtime_has_static_entry(base, 1) == 0;
        codegen_test::g_named_sink_called = false;
        codegen_test::g_dispatch_called = false;
        runtime_dispatch(base);
        ok &= codegen_test::g_dispatch_called &&
              codegen_test::g_last_dispatch_target == base &&
              !codegen_test::g_named_sink_called;
        ok &= runtime_native_ram_instruction_matches(base+2, 0x4770u, 2) == 0;
        std::memcpy(ram_match_memory, code, sizeof(code));
        ok &= runtime_has_static_entry(base, 1) != 0;
        ok &= runtime_has_static_entry(base + sizeof(ram_match_memory) - 2u, 1) == 0;
    }
    runtime_register_native_ram_templates(nullptr, 0, nullptr, 0);
    g_runtime_ram_code_view = previous_view;
    g_runtime_resume_pc = 0;
    if (!ok) std::printf("FAIL native RAM byte verification / relocation / resume\n");
    return ok;
}
const uint8_t* ram_fixture_view(uint32_t address, uint32_t size) {
    const auto base = codegen_test::bus_base();
    const auto length = codegen_test::bus_size();
    if (address < base || address - base > length || size > length - (address-base))
        return nullptr;
    return codegen_test::bus_data() + (address-base);
}

uint32_t initialized_fallback_steps = 0;
bool initialized_fallback_ok = true;
void interpret_initialized_fixture(uint32_t target) {
    const auto base = codegen_test::bus_base();
    FlatBus bus(codegen_test::bus_size(), base);
    std::memcpy(bus.mem.data(), codegen_test::bus_data(), bus.mem.size());
    armv4t::CPUState cpu{};
    for (unsigned r=0;r<16;++r) cpu.R[r]=g_cpu.R[r];
    cpu.cpsr=unpack_cpsr(g_cpu.cpsr);
    cpu.thumb=(g_cpu.cpsr&CPSR_T_BIT)!=0;
    cpu.R[15]=target&~1u;
    const uint32_t return_pc=cpu.R[14]&~1u;
    // The existing miss recorder calls this only for this authored three-op
    // fixture. Count actual interpreter steps, rather than dispatch attempts.
    for (unsigned i=0;i<3 && cpu.R[15]>=base && cpu.R[15]<base+6u;++i) {
        if (!cpu.thumb) { initialized_fallback_ok=false; break; }
        const auto ins=armv4t::ThumbDecoder::decode(bus.read16(cpu.R[15]),cpu.R[15]);
        uint32_t cycles=0;
        if (armv4t::Interpreter::step(cpu,bus,ins,&cycles)==
            armv4t::Interpreter::Result::NotImplemented) {
            initialized_fallback_ok=false;
            break;
        }
        ++initialized_fallback_steps;
        runtime_tick(cycles);
    }
    for (unsigned r=0;r<16;++r) g_cpu.R[r]=cpu.R[r];
    g_cpu.cpsr=pack_cpsr(cpu.cpsr);
    for (uint32_t at=0;at<bus.mem.size();at+=4u)
        codegen_test::bus_write_u32_direct(base+at,bus.read32(base+at));
    initialized_fallback_ok &= !bus.oob && initialized_fallback_steps==3u &&
        cpu.R[15]==return_pc && runtime_call_should_return(return_pc)!=0;
}

bool run_native_ram_initializer_case() {
    // Original authored bytes contain MOV r2,#1. The guarded initializer word
    // replaces that with the exact MOV r2,#2 bytes of ram_mutation_fixture_1.
    const uint8_t source[]={0x01,0x80,0x01,0x22,0x70,0x47};
    constexpr const char* source_sha1="dd4a4c75414bb9751e165c64842e3dc9570c6894";
    constexpr uint32_t base=0x03001002u; // also has a deliberately stale fixed entry
    const RuntimeNativeRamEntry entry={0x10003u,0,0};
    const auto previous_view=g_runtime_ram_code_view;
    const auto previous_fallback=codegen_test::g_dispatch_fallback;
    g_runtime_ram_code_view=ram_fixture_view;
    bool ok=true;
    for (bool wrong_expected : {false,true}) {
        codegen_test::bus_reset(base,32);
        gba::waits_reset(codegen_test::g_waits);
        codegen_test::bus_write_u32_direct(base,0x22018001u);
        codegen_test::bus_write_u32_direct(base+4u,0x4770u);
        const RuntimeNativeRamInitializerWord patch={0,
            wrong_expected ? 0x22018000u : 0x22018001u,0x22028001u};
        RuntimeNativeRamTemplate t{};
        t.size=sizeof(source); t.thumb=1; t.fn=ram_mutation_fixture_1;
        t.source_image_size=sizeof(source); t.source_image_sha1=source_sha1;
        t.initializer_words=&patch; t.initializer_word_count=1;
        runtime_register_native_ram_templates(&t,1,&entry,1);
        ok &= runtime_bind_native_ram_image(source,sizeof(source),source_sha1)==
            (wrong_expected ? 0 : 1);
        // Even the valid binding must require the patched live bytes.
        ok &= runtime_has_static_entry(base,1)==0;
        codegen_test::bus_write_u32_direct(base,0x22028001u);
        ok &= (runtime_has_static_entry(base,1)!=0)==!wrong_expected;

        std::memset(&g_cpu,0,sizeof(g_cpu));
        g_cpu.cpsr=CPSR_T_BIT|0x1Fu;
        g_cpu.R[0]=base+16u; g_cpu.R[1]=0xBEEFu; g_cpu.R[2]=0xFEu;
        g_cpu.R[14]=0x08000101u; g_cpu.R[15]=base;
        runtime_init(nullptr);
        runtime_call_push_return(0x08000100u);
        initialized_fallback_steps=0; initialized_fallback_ok=true;
        codegen_test::g_dispatch_fallback=interpret_initialized_fixture;
        const auto compiled_before=g_runtime_compiled_guest_instructions;
        runtime_dispatch(base);
        ok &= g_cpu.R[2]==2u && g_cpu.R[15]==0x08000100u &&
            (codegen_test::bus_read_u32_direct(base+16u)&0xFFFFu)==0xBEEFu &&
            !codegen_test::g_named_sink_called && !codegen_test::bus_oob_seen() &&
            runtime_call_stack_depth()==0 && codegen_test::g_ticked_cycles>0;
        if (wrong_expected) {
            ok &= codegen_test::g_dispatch_called &&
                codegen_test::g_last_dispatch_target==base &&
                initialized_fallback_ok && initialized_fallback_steps==3u &&
                g_runtime_compiled_guest_instructions==compiled_before;
        } else {
            ok &= !codegen_test::g_dispatch_called && initialized_fallback_steps==0 &&
                g_runtime_compiled_guest_instructions-compiled_before==3u;
        }
    }
    runtime_register_native_ram_templates(nullptr,0,nullptr,0);
    g_runtime_ram_code_view=previous_view;
    codegen_test::g_dispatch_fallback=previous_fallback;
    if (!ok) std::printf("FAIL startup initializer binding / compiled RAM / counted fallback\n");
    return ok;
}

bool run_native_ram_mutation_cases() {
    const uint8_t a[] = {0x01,0x80,0x01,0x22,0x70,0x47};
    const uint8_t b[] = {0x01,0x80,0x02,0x22,0x70,0x47};
    const RuntimeNativeRamTemplate templates[] = {
        {a, sizeof(a), 1, ram_mutation_fixture_0},
        {b, sizeof(b), 1, ram_mutation_fixture_1}};
    const RuntimeNativeRamEntry entries[] = {
        {0x4403u,0,2},{0x4405u,1,2},
        {0x8EE1u,0,4},{0x8EE1u,1,4},
        {0x10003u,0,0},{0x10003u,1,0}};
    const auto old_view = g_runtime_ram_code_view;
    g_runtime_ram_code_view = ram_fixture_view;
    runtime_register_native_ram_templates(templates, 2, entries, 6);
    bool ok = true;
    for (uint32_t base : {0x03001000u,0x03001002u,0x02001000u,0x02001002u}) {
        gba::waits_reset(codegen_test::g_waits);
        FlatBus reference_bus(32, base);
        for (unsigned i = 0; i < sizeof(a); ++i) reference_bus.write8(base+i,a[i]);
        armv4t::CPUState reference{};
        reference.cpsr = unpack_cpsr(CPSR_T_BIT | 0x1Fu);
        reference.thumb = true;
        reference.R[0] = base+2;
        reference.R[1] = 0x2202u;
        reference.R[14] = 0x08000101u;
        reference.R[15] = base;
        const auto initial_waits = codegen_test::g_waits;
        uint32_t reference_cycles = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const auto pc = reference.R[15];
            const auto ins = armv4t::ThumbDecoder::decode(reference_bus.read16(pc),pc);
            uint32_t cycles = 0;
            armv4t::Interpreter::step(reference,reference_bus,ins,&cycles);
            reference_cycles += cycles;
        }
        codegen_test::g_waits = initial_waits;
        codegen_test::bus_reset(base,32);
        codegen_test::bus_write_u32_direct(base,0x22018001u);
        codegen_test::bus_write_u32_direct(base+4,0x4770u);
        std::memset(&g_cpu,0,sizeof(g_cpu));
        g_cpu.cpsr = CPSR_T_BIT | 0x1Fu;
        g_cpu.R[0] = base+2;
        g_cpu.R[1] = 0x2202u;
        g_cpu.R[14] = 0x08000101u;
        runtime_init(nullptr);
        runtime_call_push_return(0x08000100u);
        runtime_dispatch(base);
        for (unsigned r = 0; r < 16; ++r) ok &= g_cpu.R[r] == reference.R[r];
        ok &= codegen_test::g_ticked_cycles == reference_cycles;
        ok &= std::memcmp(codegen_test::bus_data(),reference_bus.mem.data(),32) == 0;
        ok &= !codegen_test::g_dispatch_called && runtime_call_stack_depth() == 0;
        const bool reviewed=(base>>24)==3u;
        ok &= codegen_test::g_mod_entry_calls==(reviewed ? 1u : 0u);
        if (reviewed) ok &= codegen_test::g_mod_entry_pc==0x03001002u;
    }
    runtime_register_native_ram_templates(nullptr,0,nullptr,0);
    g_runtime_ram_code_view = old_view;
    if (!ok) std::printf("FAIL native RAM instruction mutation / placement parity\n");
    return ok;
}

bool run_native_parameter_cases() {
    const auto old_view=g_runtime_ram_code_view;
    g_runtime_ram_code_view=ram_fixture_view;
    const WaitConfig waits[]={{"parameter-reset",0,0x0D000020u,false},
                              {"parameter-prefetch",0x4317u,0x0D000020u,true}};
    unsigned runs=0;
    for (unsigned region=0;region<2;++region) for (unsigned op=0;op<2;++op)
    for (uint32_t flags : {0u,0xF0000000u}) for (const auto& wait : waits)
    for (uint32_t encoded=0;encoded<4096u;++encoded) {
        TestCase tc{};
        tc.name="live ARM immediate"; tc.pc=region ? 0x08001000u : 0x03001000u;
        tc.word=(op ? 0xE2800000u : 0xE3A0A000u)|encoded;
        tc.r_init[0]=0xFFFFFF00u; tc.r_init[10]=0x87654321u;
        tc.cpsr_init=0x1Fu|flags; tc.mem_base=tc.pc; tc.mem_size=16u;
        const TestMemInit code={tc.pc,tc.word}; tc.mem_init=&code; tc.mem_init_count=1;
        if (!run_case(tc,0,kNativeParamFns[region][op],wait)) {
            g_runtime_ram_code_view=old_view; return false;
        }
        ++runs;
    }
    // Masked entry lookup must revalidate the full operation/register/flag
    // fields, even after a cached match and at an interior resume point.
    const uint8_t code[]={0,0xA0,0xA0,0xE3,0x1E,0xFF,0x2F,0xE1};
    const uint8_t masks[]={0,0xF0,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    const RuntimeNativeRamTemplate templates[]={{code,8u,0,ram_match_body,ram_match_body,masks}};
    const RuntimeNativeRamEntry entries[]={{uint64_t(0xE12FFF1Eu)<<1,0,4},
                                           {uint64_t(0xE3A0A000u)<<1,0,0}};
    g_runtime_ram_code_view=ram_match_view;
    runtime_register_native_ram_templates(templates,1,entries,2);
    bool ok=true;
    for (uint32_t base : {0x03001000u,0x02001000u,0x08001000u,0x0C001000u}) {
        ram_match_base=base; std::memcpy(ram_match_memory,code,sizeof(code));
        for (uint32_t encoded=0;encoded<4096u;++encoded) {
            ram_match_memory[0]=uint8_t(encoded);
            ram_match_memory[1]=uint8_t(0xA0u|(encoded>>8));
            ok &= runtime_has_static_entry(base,0) && runtime_has_static_entry(base+4u,0);
            ok &= runtime_native_ram_instruction_matches_masked(base,0xE3A0A000u,4u,0xFFFFF000u)!=0;
        }
        for (unsigned byte : {1u,2u,3u,4u}) {
            ram_match_memory[byte]^=0x10u;
            ok &= runtime_has_static_entry(base,0)==0;
            ram_match_memory[byte]^=0x10u;
        }
    }
    runtime_register_native_ram_templates(nullptr,0,nullptr,0);
    g_runtime_ram_code_view=old_view;
    std::printf("codegen_tests: %u live ARM immediate differential runs\n",runs);
    if (!ok) std::printf("FAIL native ARM parameter guard/cache boundaries\n");
    return ok;
}
}  // namespace

static int live_immediate_override(uint32_t,uint32_t original,uint32_t* result) {
    *result=original+7u;
    return 1;
}
static bool run_live_immediate_cases() {
    bool ok=true;
    for (const char* name : {"runtime_pc_ram_reviewed_imm","runtime_pc_cart_reviewed_imm"}) {
        std::size_t index=0;
        while (index<kTestCasesCount && std::strcmp(kTestCases[index].name,name)!=0) ++index;
        if (index==kTestCasesCount) return false;
        const auto& tc=kTestCases[index];
        g_runtime_thumb_alu_imm_override=live_immediate_override;
        for (uint32_t delta : {0u,2u}) {
            std::memset(&g_cpu,0,sizeof(g_cpu));
            g_cpu.cpsr=tc.cpsr_init;
            g_cpu.R[15]=tc.pc+delta;
            kTestFns[index]();
            ok &= g_cpu.R[0]==(delta ? 5u : 12u);
        }
        g_runtime_thumb_alu_imm_override=nullptr;
    }
    if (!ok) std::printf("FAIL live placement exact immediate-hook allowlist\n");
    return ok;
}

int main() {
    std::printf("codegen_tests: %zu cases\n", kTestCasesCount);
    if (kTestCasesCount != kTestFnsCount) {
        std::printf("FAIL: corpus size (%zu) != generated fn count (%u)\n",
                    kTestCasesCount, kTestFnsCount);
        return 2;
    }

    int failures = 0;
    for (std::size_t i = 0; i < kTestCasesCount; ++i) {
        if (!run_case(kTestCases[i], i, kTestFns[i], kPowerOn)) ++failures;
    }
    // Cartridge-ROM relocations under the WAITCNT settings games use: the
    // power-on 4/2, the common 3/1 with and without the prefetch buffer,
    // the fastest 2/1 with a prefetch buffer already running ahead, and
    // 8/1 with a 1-wait EWRAM. Cycles and the prefetch position must match
    // the interpreter (Bus::code_wait / prefetch_stall) exactly.
    const WaitConfig kRomConfigs[] = {
        {"rom power-on", 0x0000u, 0x0D000020u, false},
        {"rom 3/1 prefetch", 0x4317u, 0x0D000020u, false},
        {"rom 3/1", 0x0317u, 0x0D000020u, false},
        {"rom 2/1 prefetch overlap", 0x4318u, 0x0D000020u, true},
        {"rom 8/1 prefetch ewram1", 0x401Cu, 0x0E000020u, false},
    };
    std::size_t rom_runs = 0;
    for (const WaitConfig& wc : kRomConfigs) {
        for (std::size_t i = 0; i < kTestCasesCount; ++i) {
            TestCase tc = kTestCases[i];
            tc.pc = rom_relocated_pc(tc.pc);
            ++rom_runs;
            if (!run_case(tc, i, kRomTestFns[i], wc)) ++failures;
            if (kTestCases[i].runtime_pc_base) {
                ++rom_runs;
                if (!run_case(kTestCases[i],i,kTestFns[i],wc)) ++failures;
            }
        }
    }
    std::printf("codegen_tests: %zu cartridge-ROM wait-state runs\n", rom_runs);
    if (!run_call_return_stack_cases()) ++failures;
    if (!run_call_return_eviction_cases()) ++failures;
    if (!run_thumb_alu_immediate_override_cases()) ++failures;
    if (!run_runtime_trace_gate_cases()) ++failures;
    if (!run_overlay_runtime_trace_gate_cases()) ++failures;
    if (!run_native_ram_matching_cases()) ++failures;
    if (!run_native_ram_initializer_case()) ++failures;
    if (!run_native_ram_mutation_cases()) ++failures;
    if (!run_live_immediate_cases()) ++failures;
    if (!run_native_parameter_cases()) ++failures;
    if (failures) {
        std::printf("\ncodegen_tests: %d / %zu failed\n",
                    failures, kTestCasesCount);
        return 1;
    }
    std::printf("codegen_tests: all %zu cases passed\n", kTestCasesCount);
    return 0;
}

// A long BIOS service must let interrupts in while it runs: they are delivered
// by runtime_tick, so its cost has to be spent in small steps. A single large
// step silenced software mixers, which need one interrupt per block of samples.
#include "bios_hle.h"
#include "runtime_arm.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>

extern bool g_stub_in_session;

namespace {
uint64_t total = 0;
uint32_t longest = 0;
}

extern "C" {
ArmCpuState g_cpu{};
int (*g_bios_hle_hook)(uint32_t) = nullptr;
uint8_t bus_read_u8(uint32_t) { return 0; }
uint16_t bus_read_u16(uint32_t) { return 0; }
uint32_t bus_read_u32(uint32_t) { return 0; }
void bus_write_u8(uint32_t, uint8_t) {}
void bus_write_u16(uint32_t, uint16_t) {}
void bus_write_u32(uint32_t, uint32_t) {}
void runtime_tick(uint32_t cycles) {
    total += cycles;
    longest = std::max(longest, cycles);
}
}

int main() {
    gba::bios_hle_set_mode(gba::BiosHleMode::On);
    int failures = 0;
    struct { const char* name; uint32_t swi, control; uint64_t cycles; } cases[]{
        // One cycle per access here: 45 for the call, then the loop.
        {"CpuSet copy", 0x0B, 0x1000, 45 + 0x1000 * 9},
        {"CpuSet fill", 0x0B, 0x01001000, 45 + 0x1000 * 6},
        {"CpuFastSet copy", 0x0C, 0x1000, 45 + 0x200 * 23},
        {"CpuFastSet fill", 0x0C, 0x01001000, 45 + 0x200 * 13},
    };
    for (const auto& test : cases) {
        g_cpu = {};
        g_cpu.R[0] = 0x02000000u;
        g_cpu.R[1] = 0x02010000u;
        g_cpu.R[2] = test.control;
        total = longest = 0;
        if (!g_bios_hle_hook(test.swi) || longest > 16 || total != test.cycles) {
            std::fprintf(stderr, "%s: %llu cycles, %llu expected, longest step %u\n", test.name,
                         (unsigned long long)total, (unsigned long long)test.cycles, longest);
            ++failures;
        }
    }
    // A linked session takes no interrupt before the copy ends: it keeps the short cost.
    g_stub_in_session = true;
    for (const auto& test : cases) {
        g_cpu = {};
        g_cpu.R[0] = 0x02000000u;
        g_cpu.R[1] = 0x02010000u;
        g_cpu.R[2] = test.control;
        total = 0;
        if (!g_bios_hle_hook(test.swi) || total != 10 + 0x1000 * 2) {
            std::fprintf(stderr, "%s in a session: %llu cycles\n", test.name, (unsigned long long)total);
            ++failures;
        }
    }
    return failures ? 1 : 0;
}

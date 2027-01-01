// RunOptions::cpu_speed: how much device time a tick of the guest CPU takes.
#include "gba_bus.h"
#include "gba_ppu.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include <cstdio>
#include <memory>
#include <vector>

int main() {
    auto bus = std::make_unique<gba::GbaBus>();
    auto ppu = std::make_unique<gba::GbaPpu>();
    std::vector<uint8_t> rom(0x2000);
    bus->set_rom(rom.data(), rom.size());
    bus->io().set_bus(bus.get());
    bus->io().set_ppu(ppu.get());
    ppu->set_rasterization_enabled(false);
    gbarecomp::set_active_bus(bus.get());
    gbarecomp::set_active_ppu(ppu.get());
    runtime_init(bus.get());
    g_cpu = {};
    g_cpu.cpsr = 0xdf;
    gbarecomp::runtime_restore_timing_context({});
    runtime_resync_horizon();

    int failures = 0;
    const auto takes = [&](const char* what, uint32_t cycles, unsigned long long expected) {
        const unsigned long long before = g_runtime_cycles;
        runtime_tick(cycles);
        if (g_runtime_cycles - before == expected) return;
        std::fprintf(stderr, "FAIL %s: %u cycles took %llu\n", what, cycles, g_runtime_cycles - before);
        ++failures;
    };
    takes("hardware speed", 5, 5);
    gbarecomp::runtime_set_cpu_speed(2);
    takes("twice, one cycle left", 5, 2);
    gbarecomp::RuntimeTimingContext timing;
    gbarecomp::runtime_capture_timing_context(timing);
    takes("twice, with that cycle", 5, 3);
    takes("a single cycle", 1, 0);
    gbarecomp::runtime_restore_timing_values(timing);
    takes("twice, after a restore", 1, 1);
    // Scanlines last as long as before: a line is 1232 device cycles.
    const uint16_t line = ppu->vcount();
    for (int i = 0; i < 1232; ++i) runtime_tick(2);
    if (ppu->vcount() != line + 1) { std::fprintf(stderr, "FAIL scanline\n"); ++failures; }
    bus->write8(0x04000301, 0);  // HALTCNT
    takes("halted", 6, 6);
    gbarecomp::runtime_set_cpu_speed(7);
    if (gbarecomp::runtime_cpu_speed() != 2) { std::fprintf(stderr, "FAIL limit\n"); ++failures; }
    return failures != 0;
}

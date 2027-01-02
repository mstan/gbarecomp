// A vblank hook that reads MMIO must leave the devices where a hook that does
// not read leaves them, and must not be run from inside itself.
#include "gba_bus.h"
#include "gba_ppu.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include <cstdio>
#include <functional>
#include <memory>
#include <vector>

void runtime_set_vblank_input_hook(std::function<void()>);  // as in runtime.cpp

namespace {
struct Result {
    unsigned hooks = 0, deepest = 0;
    unsigned long long frames = 0;
    unsigned vcount = 0, next_event = 0, timer = 0;
};

Result run(bool reads) {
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
    g_cpu.R[15] = 0x08000100;
    gbarecomp::runtime_restore_timing_context({});
    bus->io().write16(0x102, 0x0080);  // timer 0, one count a cycle
    runtime_resync_horizon();

    Result out;
    unsigned depth = 0;
    runtime_set_vblank_input_hook([&] {
        ++out.hooks;
        if (++depth > out.deepest) out.deepest = depth;
        if (reads && depth < 8) (void)bus_read_u16(0x04000130);  // KEYINPUT
        --depth;
    });
    // 7 cycles a step never end on an event, so cycles are pending at each one.
    for (unsigned i = 0; i < 3 * 280896 / 7; ++i) runtime_tick(7);
    runtime_mmio_catch_up();
    runtime_set_vblank_input_hook(nullptr);
    out.frames = ppu->frame_count();
    out.vcount = ppu->vcount();
    out.next_event = ppu->cycles_until_next_event();
    out.timer = bus->io().read16(0x100);
    gbarecomp::set_active_bus(nullptr);
    gbarecomp::set_active_ppu(nullptr);
    return out;
}
}  // namespace

int main() {
    const Result plain = run(false), reading = run(true);
    for (const Result* r : {&plain, &reading})
        std::printf("hooks=%u deepest=%u frames=%llu vcount=%u next=%u timer=%u\n", r->hooks, r->deepest,
                    r->frames, r->vcount, r->next_event, r->timer);
    if (plain.hooks != 3 || reading.hooks != plain.hooks || reading.deepest != 1 ||
        reading.frames != plain.frames || reading.vcount != plain.vcount ||
        reading.next_event != plain.next_event || reading.timer != plain.timer) {
        std::fprintf(stderr, "FAIL: a vblank hook that reads MMIO moved the devices\n");
        return 1;
    }
    std::puts("PASS");
    return 0;
}

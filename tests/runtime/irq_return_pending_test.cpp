#include "gba_bios.h"
#include "gba_bus.h"
#include "gba_ppu.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "runtime_context.h"
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

extern "C" uint32_t g_irq_nest_depth;
extern "C" uint32_t g_irq_iret_depth;
extern "C" unsigned long long g_runtime_irq_entries;

namespace {

constexpr uint32_t kResume = 0x03000100u;

// Runs the end of an IRQ handler the way generated code does for
// `subs pc, lr, #4`: tick the instruction, then restore the CPSR.
// `pending` leaves a VBlank request in IF; `spsr` is the state returned to.
bool run(const char* name, const gba::GbaBios& bios, bool pending,
         uint32_t spsr, unsigned long long expected_entries) {
    auto bus = std::make_unique<gba::GbaBus>();
    auto ppu = std::make_unique<gba::GbaPpu>();
    bus->set_bios(&bios);
    bus->io().set_bus(bus.get()); bus->io().set_ppu(ppu.get());
    gbarecomp::set_active_bus(bus.get());
    gbarecomp::set_active_ppu(ppu.get());
    runtime_init(bus.get());
    bus->write16(0x04000200u, 0x0001u);  // IE: VBlank
    bus->write16(0x04000208u, 0x0001u);  // IME
    if (pending) bus->io().request_irq(gba::GbaIo::IrqVBlank);
    g_cpu = {};
    g_cpu.cpsr = 0x92u;                  // IRQ mode, IRQs masked
    g_cpu.banked_spsr[ARM_BANK_IRQ] = spsr;
    g_cpu.R[14] = kResume + 4u;
    g_irq_nest_depth = 1; g_irq_iret_depth = 0;
    g_force_interp = 1;                  // the next handler is interpreted
    const unsigned long long before = g_runtime_irq_entries;

    const uint32_t target = g_cpu.R[14] - 4u;
    runtime_tick(3u + runtime_exception_return_refill(target));
    runtime_exception_return(target);

    const unsigned long long entries = g_runtime_irq_entries - before;
    const bool ok = entries == expected_entries && g_cpu.R[15] == kResume &&
                    g_cpu.cpsr == spsr && g_irq_nest_depth == 1 &&
                    g_irq_iret_depth == 1 &&
                    bus->io().irq_pending() == (pending && expected_entries == 0);
    std::printf("%s: entries=%llu pc=%08X cpsr=%08X pending=%d %s\n", name,
                entries, g_cpu.R[15], g_cpu.cpsr,
                bus->io().irq_pending() ? 1 : 0, ok ? "ok" : "FAIL");
    g_force_interp = 0;
    g_irq_nest_depth = g_irq_iret_depth = 0;
    gbarecomp::set_active_bus(nullptr); gbarecomp::set_active_ppu(nullptr);
    runtime_shutdown();
    return ok;
}

}  // namespace

int main() {
    // An authored IRQ vector, not BIOS code: acknowledge VBlank and return.
    std::vector<uint8_t> image(16 * 1024, 0);
    const uint32_t vector[] = {
        0xE3A00301u,  // mov  r0, #0x04000000
        0xE2800C02u,  // add  r0, r0, #0x200
        0xE3A01001u,  // mov  r1, #1
        0xE1C010B2u,  // strh r1, [r0, #2]    IF
        0xE25EF004u,  // subs pc, lr, #4
    };
    for (unsigned i = 0; i < sizeof(vector) / sizeof(vector[0]); ++i)
        for (unsigned b = 0; b < 4; ++b)
            image[0x18u + 4u * i + b] = uint8_t(vector[i] >> (8u * b));
    gba::GbaBios bios;
    std::string error;
    if (!bios.load_from_bytes(image.data(), image.size(), "", &error)) {
        std::printf("bios: %s\n", error.c_str());
        return 1;
    }

    // System mode, Thumb; the last case returns with IRQs still masked.
    bool ok = run("pending at the return", bios, true, 0x3Fu, 1);
    ok = run("nothing pending", bios, false, 0x3Fu, 0) && ok;
    ok = run("pending, IRQs masked", bios, true, 0xBFu, 0) && ok;
    return ok ? 0 : 1;
}

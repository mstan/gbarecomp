// SPDX-License-Identifier: MIT
// A JoyBoot client runs without a firmware image. Its Halt, IntrWait and
// VBlankIntrWait calls must sleep in session execution until the PPU's VBlank
// interrupt runs the client's own handler, then resume, without a busy spin.
#include "joyboot.h"
#include "multiplayer_session.h"

#include <cstdio>
#include <cstdlib>
#include <memory>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)

namespace {
using namespace gbarecomp;
constexpr std::uint32_t kEntry = 0x020000e0u, kWait = kEntry + 4u, kLoop = kEntry + 8u;
constexpr std::uint32_t kHandler = 0x02000200u;
constexpr std::uint32_t kCompletions = 0x02000100u, kHandled = 0x02000104u, kLine = 0x02000108u;
constexpr std::uint64_t kFrame = 280896u, kVBlank = 160u * 1232u;
std::uint32_t service;

// Native ABI fixture for the downloaded client (ARM, in EWRAM).
int client(std::uint32_t pc, int thumb) {
    if (thumb || (pc != kEntry && pc != kWait && pc != kLoop && pc != kHandler)) return 0;
    if (runtime_should_yield()) return 1;
    switch (pc) {
    case kEntry:
        bus_write_u32(0x03007ffcu, kHandler);
        bus_write_u32(kWait, 0xef000000u | service << 16); // swi service
        bus_write_u16(0x04000004u, 0x0008u); // DISPSTAT VBlank IRQ
        bus_write_u16(0x04000200u, 0x0001u); // IE VBlank
        bus_write_u16(0x04000208u, 1u);
        g_cpu.R[0] = g_cpu.R[1] = 1; // IntrWait(discard, VBlank)
        g_cpu.R[15] = kWait;
        break;
    case kLoop: // the service's return address
        // As on hardware the waking interrupt is taken inside the service,
        // before it returns: Halt included.
        CHECK(bus_read_u32(kHandled) == bus_read_u32(kCompletions) + 1u);
        bus_write_u32(kCompletions, bus_read_u32(kCompletions) + 1u);
        bus_write_u32(kLine, bus_read_u16(0x04000006u));
        g_cpu.R[0] = g_cpu.R[1] = 1;
        g_cpu.R[15] = kWait;
        break;
    case kWait: // generated SWI ABI: return address in PC, then the service
        g_cpu.R[15] = pc + 4u;
        runtime_swi(service << 16);
        return 1;
    case kHandler: {
        // The cartridge handler contract: acknowledge IF and record the
        // serviced flags in the firmware's wait latch at 0x03007FF8.
        CHECK(g_cpu.R[0] == 0x04000000u && g_cpu.R[14] == 0x138u);
        // The interrupt preempts the parked service itself (firmware frame:
        // r0-r3, r12, lr), as when hardware wakes from the HALTCNT store.
        CHECK(bus_read_u32(g_cpu.R[13] + 20u) == (service == 2u ? 0x1b8u : 0x34cu));
        const std::uint16_t flags = bus_read_u16(0x04000200u) & bus_read_u16(0x04000202u);
        bus_write_u16(0x04000202u, flags);
        bus_write_u16(0x03007ff8u, bus_read_u16(0x03007ff8u) | flags);
        bus_write_u32(kHandled, bus_read_u32(kHandled) + 1u);
        g_cpu.R[15] = g_cpu.R[14];
        break;
    }
    }
    runtime_tick(1);
    return 1;
}

GbaSessionConfig config() {
    return GbaSessionConfig{{{7, "joyboot-client", std::string(40, 'a'), GbaBootSource::Multiboot}}, {}, {7}};
}

std::unique_ptr<GbaMultiplayerSession> boot() {
    auto session = std::make_unique<GbaMultiplayerSession>(config());
    session->set_native_slices(true);
    auto& m = session->machine(7);
    JoyBoot::enter_loader(m);
    m.execution.program_dispatch = client;
    return session;
}

std::uint32_t word(GbaMultiplayerSession& s, std::uint32_t address) { return s.machine(7).bus.read32(address); }

void wait_for_vblank(std::uint32_t swi) {
    service = swi;
    auto session = boot();
    CHECK(session->machine(7).bus.native_bios());
    // Park inside the first wait, then save and restore the suspended service.
    session->run_until(kVBlank / 2);
    CHECK(session->machine(7).bus.io().halted() && word(*session, kCompletions) == 0);
    const auto parked = session->machine(7).execution.cpu.R[15];
    CHECK(parked == (swi == 2u ? 0x1b4u : 0x348u));
    const auto saved = session->save_state();
    std::string error;
    CHECK(session->load_state(saved, &error));
    CHECK(session->machine(7).bus.native_bios() && session->machine(7).execution.cpu.R[15] == parked);

    session->run_until(4 * kFrame);
    const auto& counters = session->counters();
    std::fprintf(stderr, "swi %02x: completions=%u handled=%u line=%u dispatches=%llu halted_skips=%llu halt_wakes=%llu\n",
                 swi, word(*session, kCompletions), word(*session, kHandled), word(*session, kLine),
                 static_cast<unsigned long long>(counters.dispatches),
                 static_cast<unsigned long long>(counters.halted_skips),
                 static_cast<unsigned long long>(counters.halt_wakes));
    // One VBlank per frame: lines 160 of frames 0..3 fall before 4 frames.
    CHECK(word(*session, kCompletions) == 4u && word(*session, kHandled) == 4u);
    CHECK(word(*session, kLine) == 160u);
    CHECK(session->machine(7).bus.read16(0x03007ff8u) == (swi == 2u ? 1u : 0u));
    // The machine sleeps between interrupts: far fewer dispatches than the
    // 1.1M cycles a spinning wait would execute.
    CHECK(counters.halted_skips > 0 && counters.halt_wakes >= 4u && counters.dispatches < 2000u);
}
}

int main() {
    wait_for_vblank(5); // VBlankIntrWait
    wait_for_vblank(4); // IntrWait(1, 1)
    wait_for_vblank(2); // Halt
    std::puts("native BIOS wait session tests passed");
}

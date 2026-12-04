#include "multiplayer_session.h"
#include "multiplayer_slice.h"
#include "simulation_archive.h"
#include "runtime_native_region.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)
namespace {
void checkpoint_parts(const gbarecomp::GbaMultiplayerSession& session) {
    gbarecomp::GbaSessionStateLayout layout;
    const auto bytes=session.save_state(&layout);
    CHECK(bytes==session.save_state());
    // The retained reference captures independent machine/link archives.
    CHECK(gbarecomp::GbaMultiplayerSession::state_hash_parts(bytes,layout)==session.state_hash_parts());
    for (const auto bad:std::array<gbarecomp::GbaSessionStateLayout,4>{{
            {}, {layout.first_machine_end,layout.header_end,layout.machines_end},
            {layout.header_end,layout.machines_end+1,layout.machines_end},
            {layout.header_end,layout.first_machine_end,bytes.size()+1}}}) {
        bool rejected=false;
        try { (void)gbarecomp::GbaMultiplayerSession::state_hash_parts(bytes,bad); }
        catch (const std::invalid_argument&) { rejected=true; }
        CHECK(rejected);
    }
}
void bounded_sections() {
    using gba::SimulationArchive;
    const std::uint16_t marker=0x7351;
    std::vector<std::uint8_t> payload(8193);
    for (unsigned i=0;i<payload.size();++i) payload[i]=i*37;
    SimulationArchive<false> framed, direct;
    framed(marker); framed.vector(payload,9000);
    direct(marker);
    direct.write_section(9000,[&](auto& section) { section.blob(payload,payload.size()); });
    CHECK(direct.bytes()==framed.bytes());
    const auto stable=direct.bytes();
    try {
        direct.write_section(8192,[&](auto& section) { section.blob(payload,payload.size()); });
        CHECK(false);
    } catch (const std::invalid_argument&) {}
    CHECK(direct.bytes()==stable);
    try {
        direct.write_section(9000,[&](auto& section) {
            section(marker); throw std::runtime_error("failed device capture");
        });
        CHECK(false);
    } catch (const std::runtime_error&) {}
    CHECK(direct.bytes()==stable);
    SimulationArchive<false> nested;
    nested.write_section(9004,[&](auto& outer) {
        outer.write_section(9000,[&](auto& inner) { inner.blob(payload,payload.size()); });
    });
    SimulationArchive<true> reader(nested.bytes());
    std::vector<std::uint8_t> outer, inner;
    reader.vector(outer,9004); CHECK(reader.remaining()==0);
    SimulationArchive<true> inner_reader(outer);
    inner_reader.vector(inner,9000);
    CHECK(inner==payload && inner_reader.remaining()==0);
    direct.write_section(0,[](auto&) {});
    CHECK(direct.bytes().size()==stable.size()+4);
}
void slice_classification_cache() {
    auto bus=std::make_unique<gba::GbaBus>();
    ArmCpuState cpu{}; cpu.cpsr=CPSR_T_BIT; cpu.R[15]=0x02000000;
    auto safe=[&] { return gbarecomp::multiplayer_slice_safe(*bus,cpu); };
    for(unsigned word=0;word<0x4800;++word) {
        bus->write16(0x02000000,word); CHECK(safe());
    }
    // Same opcode, live base register changed from RAM to a device.
    bus->write16(0x02000000,0x6808); cpu.R[1]=0x02000100; CHECK(safe());
    cpu.R[1]=0x04000128; CHECK(!safe());
    cpu.R[1]=0x02000100; CHECK(safe());
    // Self-modified RAM and undefined/SWI encodings must never reuse a safe hit.
    bus->write16(0x02000000,0xdf00); CHECK(!safe());
    bus->write16(0x02000000,0xe800); CHECK(!safe());
    bus->write16(0x02000000,0x6808); CHECK(safe());
    // Literal LDR's address uses the current PC, even with opcode-keyed IR.
    std::array<std::uint8_t,512> rom{};
    rom[0xBC]=rom[0xFC]=0; rom[0xBD]=rom[0xFD]=0x48;
    bus->set_rom(rom.data(),rom.size());
    cpu.R[15]=0x080000FC; CHECK(safe());
    cpu.R[15]=0x080000BC; CHECK(!safe()); // cartridge GPIO, not plain ROM
    cpu.cpsr=0; cpu.R[15]=0x02000000;
    bus->write32(0x02000000,0xe5910000); CHECK(safe());
    cpu.R[1]=0x04000128; CHECK(!safe());
    bus->write32(0x02000000,0xef000000); CHECK(!safe());
}
void return_yield_continuation() {
    using namespace gbarecomp;
    RuntimeArmContext original, guest;
    RuntimeTimingContext timing;
    runtime_capture_arm_context(original); runtime_capture_timing_context(timing);
    guest.cpu.cpsr=0xd3;
    guest.cpu.R[15]=0x08000000;
    guest.returns={0x08000004,0x08000008};
    runtime_restore_arm_context(guest); runtime_set_resumable_context(&guest);
    runtime_session_execution(true); runtime_session_begin_instruction();
    runtime_set_return_yield(true);
    CHECK(!runtime_should_yield());
    runtime_tick(1); g_cpu.R[15]=0x08000004;
    const auto cycles=g_runtime_cycles;
    CHECK(runtime_should_yield());
    // Nested generated callers cancel only their native frames on a suspended
    // return. A matching caller return PC must not accidentally resume it.
    runtime_call_cancel_return(0x08000008);
    runtime_call_cancel_return(0x08000004);
    CHECK(runtime_call_stack_depth()==2);
    g_cpu.R[15]=0x08000100; // another caller's instruction prologue
    CHECK(runtime_should_yield());
    CHECK(g_cpu.R[15]==0x08000004 && g_runtime_cycles==cycles);
    // Neither fall-through dispatch nor its custom RAM callback may execute.
    guest.ram_dispatch=[](std::uint32_t,int) { CHECK(false); return 0; };
    g_runtime_ram_dispatch_hook=guest.ram_dispatch;
    runtime_dispatch(0x03000000);
    CHECK(g_cpu.R[15]==0x08000004 && runtime_call_stack_depth()==2);
    runtime_set_return_yield(false); // next dispatch consumes real guest returns
    CHECK(runtime_call_should_return(0x08000008));
    CHECK(runtime_call_should_return(0x08000004));
    runtime_session_execution(false); runtime_set_resumable_context(nullptr);
    runtime_restore_arm_context(original); runtime_restore_timing_context(timing);
}
gba::GbaLinkHub* callback_cable=nullptr;
unsigned callback_visits=0;
int ram_callback(std::uint32_t pc,int) {
    CHECK(pc==0x03000000);
    // Validation reads are already a callback side effect: the scheduler must
    // reach this boundary before entering it, not wait for its first prologue.
    CHECK(g_runtime_cycles==3);
    CHECK(callback_cable->cycle(0)==3 && callback_cable->cycle(1)==3);
    ++callback_visits;
    CHECK(!runtime_should_yield());
    runtime_tick(1); g_cpu.R[15]=0x08000004;
    return 1;
}
int ram_caller(std::uint32_t pc,int) {
    if (pc==0x08000000) {
        CHECK(!runtime_should_yield());
        runtime_tick(3);
        runtime_dispatch(0x03000000);
        return 1;
    }
    if (pc==0x08000004) {
        CHECK(!runtime_should_yield());
        runtime_tick(1); bus_write_u8(0x04000301,0); return 1;
    }
    return 0;
}
// Small native instruction fixture obeying the generated ABI. It performs an
// actual MMIO cable exchange and stores the result into each machine's RAM.
int program(std::uint32_t pc, int) {
    if (pc < 0x08000000 || pc > 0x08000018) return 0;
    if (runtime_should_yield()) return 1;
    const auto instruction = (pc - 0x08000000) / 4;
    g_cpu.R[15] = pc + 4;
    switch (instruction) {
    case 0: bus_write_u16(0x04000134, 0); break;
    case 1: bus_write_u16(0x04000128, 0x2003); break;
    case 2: bus_write_u16(0x0400012a, static_cast<std::uint16_t>(g_cpu.R[0])); break;
    case 3: if (g_cpu.R[0] == 0x1111) bus_write_u16(0x04000128, 0x2083); break;
    case 4:
        if (bus_read_u16(0x04000128) & 0x80) g_cpu.R[15] = pc;
        break;
    case 5: bus_write_u32(0x02000000, bus_read_u32(0x04000120)); break;
    case 6: bus_write_u8(0x04000301, 0); g_cpu.R[15] = pc; break;
    }
    runtime_tick(1);
    return 1;
}
gbarecomp::GbaSessionConfig config() {
    using namespace gbarecomp;
    GbaSessionConfig c;
    c.machines = {{10,"fixture",std::string(40,'a')}, {30,"fixture",std::string(40,'a')}};
    c.input_machines = {30,10}; // seats and cable ports are independent
    c.links = {{GbaLinkMedium::Cable,{10,30}}};
    return c;
}
bool private_window = false;
int private_packet(std::uint32_t pc, int) {
    using namespace gbarecomp;
    if (pc == 0x08000000) {
        auto* bus = active_bus();
        // Both paths leave identical timer configuration behind the probe.
        bus->io().write16(0x100, 0xffce); bus->io().write16(0x102, 0x80);
        if (private_window) {
            RuntimeNativeRegion rejected{};
            CHECK(!runtime_session_private_memory_begin(rejected, 100));
        }
        bus->io().write16(0x102, 0);
        if (private_window) {
            RuntimeNativeRegion region{};
            std::copy_n(g_cpu.R, 16, region.cpu.R);
            region.cpu.cpsr = g_cpu.cpsr;
            region.waits = g_runtime_waits;
            region.ewram = bus->ewram_ptr(); region.iwram = bus->iwram_ptr();
            // Disabled/foreign owners and real DMA/event boundaries decline
            // without changing CPU, RAM or the simulated timestamp.
            CHECK(!runtime_session_private_memory_begin(region, 0));
            CHECK(!runtime_session_private_memory_begin(region,
                active_ppu()->cycles_until_next_event()));
            g_cpu.cpsr &= ~CPSR_I_BIT;
            CHECK(!runtime_session_private_memory_begin(region, 100));
            g_cpu.cpsr |= CPSR_I_BIT;
            // Quick builds enable trace rings by default. An active trace is
            // observable and must refuse this private compute interval.
            const auto trace = g_runtime_trace_enabled;
            g_runtime_trace_enabled = 1;
            CHECK(!runtime_session_private_memory_begin(region, 100));
            g_runtime_trace_enabled = trace;
            CHECK(runtime_session_private_memory_begin(region, 100));
            region.bus_write_u32(0x03000100, 0x6b617274);
            region.cpu.R[15] = pc + 4; region.cycles = 100;
            runtime_session_private_memory_end(region);
        } else {
            // A private compute interval with no externally observable access.
            bus_write_u32(0x03000100, 0x6b617274);
            g_cpu.R[15] = pc + 4; runtime_tick(100);
        }
        return 1;
    }
    if (pc == 0x08000004) {
        CHECK(g_runtime_cycles == 100);
        CHECK(active_bus()->io().if_reg() & 0x80);
        if (runtime_should_yield()) return 1;
        g_cpu.R[15] = pc + 4;
        bus_write_u8(0x04000301, 0); runtime_tick(1);
        return 1;
    }
    return 0;
}
void private_packet_interval() {
    using namespace gbarecomp;
    std::vector<std::uint8_t> expected;
    for (const bool native : {false, true}) {
        private_window = native;
        auto session = std::make_unique<GbaMultiplayerSession>(config());
        for (auto id : {10, 30}) {
            auto& machine = session->machine(id);
            machine.execution.cpu.R[15] = 0x08000000;
            machine.execution.program_dispatch = private_packet;
            machine.bus.io().write16(0x134, 0);
        }
        // This real 64-cycle serial completion occurs inside the private
        // 100-cycle CPU interval. Hardware still advances, raising pending IF
        // while the masked guest cannot enter another IRQ handler.
        session->machine(30).bus.io().write16(0x128, 0x4080);
        session->machine(10).bus.io().write16(0x128, 0x4083);
        session->run_until(200);
        for (auto id : {10, 30}) {
            const auto& machine = session->machine(id);
            CHECK(machine.timing.cycles == 101);
            CHECK(machine.bus.io().if_reg() & 0x80);
            CHECK(machine.bus.iwram_ptr()[0x100] == 0x74);
        }
        const auto checkpoint = session->save_state();
        session->run_until(400);
        const auto final = session->save_state();
        std::string error;
        CHECK(session->load_state(checkpoint, &error));
        session->run_until(400);
        CHECK(session->save_state() == final);
        if (native) CHECK(final == expected);
        else expected = final;
    }
    private_window = false;
}
int private_packet_steps(std::uint32_t pc, int) {
    using namespace gbarecomp;
    constexpr std::uint32_t start = 0x08000100;
    if (pc < start || pc > start + 20 || ((pc - start) & 3u)) return 0;
    if (pc == start && private_window) {
        RuntimeNativeRegion region{};
        std::copy_n(g_cpu.R, 16, region.cpu.R);
        region.cpu.cpsr = g_cpu.cpsr; region.waits = g_runtime_waits;
        auto* bus = active_bus();
        region.ewram = bus->ewram_ptr(); region.iwram = bus->iwram_ptr();
        if (runtime_session_private_memory_begin(region, 100)) {
            region.bus_write_u32(0x03000104, 0x7061636b);
            region.cpu.R[15] = start + 20; region.cycles = 100;
            runtime_session_private_memory_end(region);
            return 1;
        }
    }
    if (runtime_should_yield()) return 1;
    if (pc == start + 20) {
        CHECK(active_bus()->io().if_reg() & 0x80);
        g_cpu.R[15] = pc + 4;
        bus_write_u8(0x04000301, 0); runtime_tick(1);
        return 1;
    }
    // Reference's five instruction-sized phases only publish in the last
    // phase. A short caller boundary must retain this partial execution.
    if (pc == start + 16) bus_write_u32(0x03000104, 0x7061636b);
    g_cpu.R[15] = pc + 4; runtime_tick(20);
    return 1;
}
void private_packet_caller_deadline() {
    using namespace gbarecomp;
    std::vector<std::uint8_t> expected_mid, expected_final;
    for (const bool native : {false, true}) {
        private_window = native;
        auto session = std::make_unique<GbaMultiplayerSession>(config());
        for (auto id : {10, 30}) {
            auto& machine = session->machine(id);
            machine.execution.cpu.R[15] = 0x08000100;
            machine.execution.program_dispatch = private_packet_steps;
            machine.bus.io().write16(0x134, 0);
        }
        session->machine(30).bus.io().write16(0x128, 0x4080);
        session->machine(10).bus.io().write16(0x128, 0x4083);
        session->run_until(32);
        for (auto id : {10, 30}) {
            auto& machine = session->machine(id);
            CHECK(machine.timing.cycles == 40);
            CHECK(machine.execution.cpu.R[15] == 0x08000108);
            CHECK(machine.bus.read32(0x03000104) == 0);
        }
        const auto mid = session->save_state();
        session->run_until(200);
        const auto final = session->save_state();
        std::string error; CHECK(session->load_state(mid, &error));
        session->run_until(200); CHECK(session->save_state() == final);
        if (native) { CHECK(mid == expected_mid); CHECK(final == expected_final); }
        else { expected_mid = mid; expected_final = final; }
    }
    private_window = false;
}
void ram_dispatch_rendezvous() {
    using namespace gbarecomp;
    auto session=std::make_unique<GbaMultiplayerSession>(config());
    callback_cable=&session->cable(); callback_visits=0;
    for (auto id:{10,30}) {
        auto& execution=session->machine(id).execution;
        execution.cpu.R[15]=0x08000000;
        execution.program_dispatch=ram_caller;
        execution.ram_dispatch=ram_callback;
    }
    session->run_until(3);
    CHECK(callback_visits==0);
    const auto before=session->save_state();
    session->run_until(8); CHECK(callback_visits==2);
    const auto after=session->save_state();
    std::string error; CHECK(session->load_state(before,&error));
    callback_cable=&session->cable(); callback_visits=0;
    session->set_native_slices(true);
    session->run_until(8); CHECK(callback_visits==2);
    CHECK(session->save_state()==after);
    callback_cable=nullptr;
}
void wireless_session_restore() {
    using namespace gbarecomp;
    auto cfg=config(); cfg.links[0].medium=GbaLinkMedium::Wireless;
    auto session=std::make_unique<GbaMultiplayerSession>(cfg);
    for (auto id:{10,30}) {
        auto& io=session->machine(id).bus.io();
        io.write8(0x301,0); // HALT: only the shared deterministic devices run.
        io.write16(0x134,0);
        io.write32(0x120,0x7fff494e);
        io.write16(0x128,0x5081);
    }
    session->run_until(1024);
    CHECK(session->machine(10).bus.io().read16(0x128)&0x80);
    checkpoint_parts(*session);
    const auto mid=session->save_state();
    session->run_until(2048);
    for (auto id:{10,30}) {
        auto& io=session->machine(id).bus.io();
        CHECK(!(io.read16(0x128)&0x80));
        CHECK(io.read16(0x202)&0x80);
        CHECK(io.read32(0x120)==0);
    }
    const auto expected=session->save_state();
    checkpoint_parts(*session);
    std::string error;
    CHECK(session->load_state(mid,&error));
    checkpoint_parts(*session);
    session->run_until(2048);
    CHECK(session->save_state()==expected);
    auto cable=std::make_unique<GbaMultiplayerSession>(config());
    const auto before=cable->save_state();
    CHECK(!cable->load_state(expected,&error));
    CHECK(cable->save_state()==before);
    CHECK(!session->load_state(before,&error));
    CHECK(session->save_state()==expected);
}
void native_exchange() {
    using namespace gbarecomp;
    g_cpu.R[4] = 0xabcdef01;
    auto session = std::make_unique<GbaMultiplayerSession>(config());
    auto& a = session->machine(10);
    auto& b = session->machine(30);
    for (auto* m : {&a,&b}) {
        m->execution.cpu.R[15] = 0x08000000;
        m->execution.program_dispatch = program;
        m->bus.write16(0x04000084,0x80);
        m->bus.write16(0x04000080,0x2077);
        m->bus.write16(0x04000082,2);
        m->bus.write16(0x04000068,0xf080);
        m->bus.write16(0x0400006c,0x87c0);
    }
    a.execution.cpu.R[0] = 0x1111;
    b.execution.cpu.R[0] = 0x2222;
    a.bus.write32(0x02000100, 0x55555555);
    b.bus.write32(0x02000100, 0xaaaaaaaa);
    session->run_until(100);
    CHECK(session->cable().transfer_active());
    checkpoint_parts(*session);
    CHECK(a.bus.read32(0x02000000) == 0);
    a.bus.audio().discard_output();b.bus.audio().discard_output();
    const auto baseline = session->save_state();
    const auto baseline_hash = session->state_hash();
    std::printf("two-machine fixture snapshot: %zu bytes\n", baseline.size());
    std::string error;
    auto bad = baseline;
    bad[0] ^= 1;
    CHECK(!session->load_state(bad,&error));
    CHECK(session->state_hash() == baseline_hash);
    for (auto size : {std::size_t{0}, baseline.size()/2, baseline.size()-1}) {
        CHECK(!session->load_state(std::span(baseline.data(),size),&error));
        CHECK(session->state_hash() == baseline_hash);
    }
    session->run_until(6000);
    CHECK(!session->cable().transfer_active());
    CHECK(a.bus.read32(0x02000000) == 0x22221111);
    CHECK(b.bus.read32(0x02000000) == 0x22221111);
    CHECK(a.bus.read32(0x02000100) == 0x55555555);
    CHECK(b.bus.read32(0x02000100) == 0xaaaaaaaa);
    CHECK(g_cpu.R[4] == 0xabcdef01);
    CHECK(!runtime_has_resumable_context());
    CHECK(session->cable().cycle(0) == session->cycle());
    CHECK(session->cable().cycle(1) == session->cycle());
    const auto expected = session->save_state();
    std::array<int16_t,128> first_pcm{},replay_pcm{};
    const auto pcm_frames=a.bus.audio().drain_stereo_samples(first_pcm.data(),64);
    bool audible=false;
    for(size_t i=0;i<pcm_frames;++i){audible|=first_pcm[i*2]!=0;CHECK(first_pcm[i*2+1]==0);}
    CHECK(audible);
    CHECK(session->load_state(baseline,&error));
    CHECK(session->state_hash() == baseline_hash);
    checkpoint_parts(*session);
    session->run_until(6000);
    CHECK(session->save_state() == expected);
    CHECK(session->machine(10).bus.audio().drain_stereo_samples(replay_pcm.data(),64)==pcm_frames);
    CHECK(first_pcm==replay_pcm);
    const std::uint16_t inputs[] = {1, 2};
    session->run_frame(inputs);
    CHECK((session->machine(10).bus.io().read16(0x130) & 0x3ff) == 0x3fd);
    CHECK((session->machine(30).bus.io().read16(0x130) & 0x3ff) == 0x3fe);
}
void swi_snapshot_roundtrip() {
    using namespace gbarecomp;
    auto session = std::make_unique<GbaMultiplayerSession>(config());
    session->machine(10).execution.swi_returns = {{0x08001002u, 0x08001000u}};
    session->machine(30).execution.swi_returns = {{0x08002002u, 0x08002000u}};
    const auto saved = session->save_state();
    session->machine(10).execution.swi_returns.clear();
    session->machine(30).execution.swi_returns.clear();
    std::string error;
    CHECK(session->load_state(saved, &error));
    CHECK(session->machine(10).execution.swi_returns.size() == 1);
    CHECK(session->machine(10).execution.swi_returns[0].continuation == 0x08001002u);
    CHECK(session->machine(30).execution.swi_returns[0].continuation == 0x08002002u);
    CHECK(session->save_state() == saved);
}
// Same exchange with every SIOMULTI word captured (ports 2/3 included).
int program_all(std::uint32_t pc, int) {
    if (pc < 0x08000000 || pc > 0x0800001c) return 0;
    if (runtime_should_yield()) return 1;
    const auto instruction = (pc - 0x08000000) / 4;
    g_cpu.R[15] = pc + 4;
    switch (instruction) {
    case 0: bus_write_u16(0x04000134, 0); break;
    case 1: bus_write_u16(0x04000128, 0x2003); break;
    case 2: bus_write_u16(0x0400012a, static_cast<std::uint16_t>(g_cpu.R[0])); break;
    case 3: if (g_cpu.R[0] == 0x1111) bus_write_u16(0x04000128, 0x2083); break;
    case 4:
        if (bus_read_u16(0x04000128) & 0x80) g_cpu.R[15] = pc;
        break;
    case 5: bus_write_u32(0x02000000, bus_read_u32(0x04000120)); break;
    case 6: bus_write_u32(0x02000004, bus_read_u32(0x04000124)); break;
    case 7: bus_write_u8(0x04000301, 0); g_cpu.R[15] = pc; break;
    }
    runtime_tick(1);
    return 1;
}
// Three- and four-console cables: stable non-contiguous machine IDs, seats in
// a different order from the ports, all words delivered to every console,
// the 3/4-player 115200-baud durations, and exact snapshot replay.
void native_exchange_n(unsigned players) {
    using namespace gbarecomp;
    GbaSessionConfig c;
    std::vector<GbaMachineId> ports;
    for (unsigned port = 0; port < players; ++port) {
        c.machines.push_back({10*(port+1),"fixture",std::string(40,'a')});
        ports.push_back(10*(port+1));
    }
    for (unsigned seat = 0; seat < players; ++seat) c.input_machines.push_back(10*(players-seat));
    c.links = {{GbaLinkMedium::Cable,ports}};
    auto session = std::make_unique<GbaMultiplayerSession>(c);
    CHECK(session->machine_count() == players && session->cable().port_count() == players);
    for (unsigned port = 0; port < players; ++port) {
        auto& m = session->machine(ports[port]);
        m.execution.cpu.R[15] = 0x08000000;
        m.execution.program_dispatch = program_all;
        m.execution.cpu.R[0] = (port+1)*0x1111;
    }
    session->run_until(100);
    CHECK(session->cable().transfer_active());
    const auto started = session->cable().completion_cycle() - (players == 3 ? 8376u : 10486u);
    const auto baseline = session->save_state();
    std::printf("%u-machine fixture snapshot: %zu bytes\n", players, baseline.size());
    session->run_until(started + (players == 3 ? 8376u : 10486u) - 1);
    CHECK(session->cable().transfer_active());
    session->run_until(15000);
    CHECK(!session->cable().transfer_active());
    const std::uint32_t high = players == 4 ? 0x44443333u : 0xffff3333u;
    for (unsigned port = 0; port < players; ++port) {
        auto& bus = session->machine(ports[port]).bus;
        CHECK(bus.read32(0x02000000) == 0x22221111);
        CHECK(bus.read32(0x02000004) == high);
        CHECK(session->cable().cycle(port) == session->cycle());
    }
    const auto expected = session->save_state();
    std::string error;
    CHECK(session->load_state(baseline,&error));
    session->set_native_slices(true);
    session->run_until(15000);
    CHECK(session->save_state() == expected);
    // Seat s drives machine input_machines[s]; a short row is refused.
    std::vector<std::uint16_t> inputs;
    for (unsigned seat = 0; seat < players; ++seat) inputs.push_back(static_cast<std::uint16_t>(1u << seat));
    session->run_frame(inputs);
    for (unsigned seat = 0; seat < players; ++seat)
        CHECK((session->input_machine(seat).bus.io().read16(0x130) & 0x3ff) == (0x3ff & ~(1u << seat)));
    CHECK(session->input_machine(0).descriptor.id == 10*players);
    inputs.pop_back();
    bool refused = false;
    try { session->run_frame(inputs); } catch (const std::invalid_argument&) { refused = true; }
    CHECK(refused);
    // A snapshot names its exact wiring: another cable size cannot load it.
    auto other = c; other.machines.pop_back(); other.input_machines.clear(); other.links[0].machines.pop_back();
    for (const auto& m : other.machines) other.input_machines.push_back(m.id);
    auto smaller = std::make_unique<GbaMultiplayerSession>(other);
    const auto untouched = smaller->save_state();
    CHECK(!smaller->load_state(expected,&error));
    CHECK(smaller->save_state() == untouched);
}
void exception_continuations(bool return_yield) {
    using namespace gbarecomp;
    const auto suspend=[&](auto operation) {
        runtime_set_return_yield(return_yield);
        if (return_yield) {
            operation(); CHECK(runtime_dispatch_suspended());
            runtime_set_return_yield(false);
        } else {
            try { operation(); CHECK(false); } catch (const RuntimeDispatchYield&) {}
        }
    };
    RuntimeArmContext original;
    runtime_capture_arm_context(original);
    RuntimeArmContext a, b;
    a.cpu.cpsr = 0x1f;
    a.cpu.R[0] = 123;
    a.cpu.R[12] = 456;
    a.returns = {0x08001234};
    runtime_restore_arm_context(a);
    runtime_set_resumable_context(&a);
    suspend([] { runtime_irq(0x08000040); });
    CHECK(g_cpu.R[15] == 0x18);
    CHECK(a.interrupts.size() == 1);
    runtime_capture_arm_context(a);
    b.cpu.cpsr = 0x1f;
    b.cpu.R[0] = 999;
    runtime_restore_arm_context(b);
    runtime_set_resumable_context(&b);
    CHECK(g_cpu.R[0] == 999 && runtime_call_stack_depth() == 0);
    runtime_restore_arm_context(a);
    runtime_set_resumable_context(&a);
    CHECK(g_cpu.R[0] == 123 && runtime_call_stack_depth() == 1);
    g_cpu.R[0] = 777;
    const auto outer_spsr = g_cpu.banked_spsr[ARM_BANK_IRQ];
    // Model a nested IRQ after the handler unmasks IRQs.
    g_cpu.cpsr &= ~CPSR_I_BIT;
    suspend([] { runtime_irq(0x00000140); });
    CHECK(a.interrupts.size() == 2);
    g_cpu.R[0] = 888;
    suspend([] { runtime_exception_return(0x140); });
    CHECK(g_cpu.R[0] == 777 && a.interrupts.size() == 1);
    // A real nested IRQ wrapper saves/restores this banked SPSR in guest RAM.
    g_cpu.banked_spsr[ARM_BANK_IRQ] = outer_spsr;
    suspend([] { runtime_exception_return(0x08000040); });
    CHECK(g_cpu.R[0] == 123 && g_cpu.R[12] == 456);
    CHECK(g_cpu.R[15] == 0x08000040 && a.interrupts.empty());
    CHECK(g_cpu.cpsr == 0x1f);
    runtime_set_resumable_context(nullptr);
    runtime_restore_arm_context(original);
}
}
int main() {
    bounded_sections();
    slice_classification_cache();
    return_yield_continuation();
    const auto trace = g_runtime_trace_enabled;
    std::fprintf(stderr, "private-memory fixture: default trace=%u; testing trace-on refusal and trace-off native admission\n", trace);
    g_runtime_trace_enabled = 0;
    private_packet_interval();
    private_packet_caller_deadline();
    g_runtime_trace_enabled = trace;
    exception_continuations(false); exception_continuations(true);
    native_exchange(); native_exchange_n(3); native_exchange_n(4); ram_dispatch_rendezvous();
    wireless_session_restore();
    swi_snapshot_roundtrip();
    std::puts("native multiplayer session tests passed");
}

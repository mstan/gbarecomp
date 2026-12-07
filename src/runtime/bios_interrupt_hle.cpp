// SPDX-License-Identifier: MPL-2.0
#include "bios_hle.h"

#include "gba_bus.h"
#include "gba_ppu.h"
#include "mp2k_native.h"
#include "mp2k_bios_music.h"
#include "gba_multiboot.h"
#include "gba_serial_device.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"

#include <array>
#include <cstdio>

extern "C" uint32_t g_irq_nest_depth;

// Defined in runtime_arm.cpp: 0 while the firmware boot intro runs.
extern "C" uint32_t g_bios_cart_started;

namespace gba {
namespace {

constexpr uint32_t kIrqVector = 0x18u;
constexpr uint32_t kIrqReturn = 0x138u;
constexpr uint32_t kIrqHandler = 0x03fffffcu;
constexpr uint32_t kIrqMode = 0x12u;
constexpr uint32_t kSvcMode = 0x13u;
constexpr uint32_t kSystemMode = 0x1fu;
constexpr uint32_t kSwiVector = 0x08u;
constexpr uint32_t kSwiReturn = 0x188u;
constexpr uint32_t kHaltResume = 0x1b4u;
constexpr uint32_t kWaitResume = 0x348u;
constexpr uint32_t kWaitFlags = 0x03fffff8u;
constexpr uint32_t kIoBase = 0x04000000u;
constexpr uint32_t kMasterEnable = kIoBase + 0x208u;
constexpr uint32_t kHaltControl = kIoBase + 0x301u;
constexpr uint32_t kIrqMask = 0x80u;
constexpr std::array<unsigned, 6> kSavedRegisters{0, 1, 2, 3, 12, 14};
constexpr uint32_t kStackBytes = kSavedRegisters.size() * 4;

// Cartridge-facing IRQ ABI and protected BIOS reads are documented in GBATEK,
// BIOS Interrupt Handling and Reading from BIOS Memory. The cartridge owns
// interrupt acknowledgement and decides when to allow nesting.
void irq_enter(GbaBus& bus) {
    // Vector branch, then the stack save. Use the engine's existing N/S data
    // costs so a relocated IRQ stack retains its memory-region timing.
    runtime_tick(3);
    g_cpu.R[15] = 0x128u;
    const uint32_t stack = g_cpu.R[13] - kStackBytes;
    uint32_t cycles = 1;
    for (unsigned i = 0; i < kSavedRegisters.size(); ++i) {
        const uint32_t address = (stack + i * 4u) & ~3u;
        cycles += runtime_mem_cycles(address, 4, i != 0);
        bus_write_u32(address, g_cpu.R[kSavedRegisters[i]]);
    }
    g_cpu.R[13] = stack;
    runtime_tick(cycles);

    g_cpu.R[0] = 0x04000000u;
    g_cpu.R[14] = kIrqReturn;
    runtime_tick(2);
    g_cpu.R[15] = 0x134u;
    bus.latch_bios_prefetch(g_cpu.R[15], false);
    const uint32_t target = bus_read_u32(kIrqHandler) & ~3u;
    runtime_tick(4 + runtime_mem_cycles(kIrqHandler, 4, 0) +
                 runtime_refill_cycles(target, 0));
    g_cpu.R[15] = target;
}

void irq_return(GbaBus& bus) {
    const uint32_t stack = g_cpu.R[13];
    uint32_t cycles = 2;
    for (unsigned i = 0; i < kSavedRegisters.size(); ++i) {
        const uint32_t address = (stack + i * 4u) & ~3u;
        cycles += runtime_mem_cycles(address, 4, i != 0);
        g_cpu.R[kSavedRegisters[i]] = bus_read_u32(address);
    }
    g_cpu.R[13] = stack + kStackBytes;
    runtime_tick(cycles);

    g_cpu.R[15] = 0x13cu;
    bus.latch_bios_prefetch(g_cpu.R[15], false);
    const uint32_t target = g_cpu.R[14] - 4u;
    runtime_tick(3 + runtime_exception_return_refill(target));
    runtime_exception_return(target);
}

template<std::size_t N>
uint32_t push_frame(const std::array<uint32_t, N>& data) {
    const uint32_t stack = g_cpu.R[13] - 4u * N;
    uint32_t cycles = 1;
    for (std::size_t i = 0; i < N; ++i) {
        const uint32_t address = (stack + 4u * i) & ~3u;
        cycles += runtime_mem_cycles(address, 4, i != 0);
        bus_write_u32(address, data[i]);
    }
    g_cpu.R[13] = stack;
    return cycles;
}

template<std::size_t N>
uint32_t pop_frame(std::array<uint32_t, N>& data) {
    const uint32_t stack = g_cpu.R[13];
    uint32_t cycles = 2;
    for (std::size_t i = 0; i < N; ++i) {
        const uint32_t address = (stack + 4u * i) & ~3u;
        cycles += runtime_mem_cycles(address, 4, i != 0);
        data[i] = bus_read_u32(address);
    }
    g_cpu.R[13] = stack + 4u * N;
    return cycles;
}

uint32_t consume_interrupt_flags() {
    // The cartridge's handler populates the software latch. Only consume its
    // selected bits. IME is enabled on every exit, including a spurious wake.
    bus_write_u8(kMasterEnable, 0);
    const uint16_t flags = bus_read_u16(kWaitFlags);
    const uint16_t accepted = flags & g_cpu.R[1];
    g_cpu.R[0] = accepted;
    g_cpu.R[2] = flags & ~accepted;
    if (accepted) bus_write_u16(kWaitFlags, g_cpu.R[2]);
    bus_write_u8(kMasterEnable, 1);
    return accepted ? 15u : 14u;
}

void wait_at_interrupt(GbaBus& bus) {
    // Existing HALT scheduling pumps PPU, audio and timers and performs IRQ
    // delivery with the existing wake latency. A saved PC and the guest's two
    // stack frames carry the suspended service across host steps and snapshots.
    g_cpu.R[15] = kWaitResume;
    if (bus.native_bios()) bus.latch_bios_prefetch(kWaitResume, false);
    bus_write_u8(kHaltControl, 0);
    runtime_tick(2);
}

void return_from_swi(GbaBus& bus, uint32_t cycles) {
    std::array<uint32_t, 2> caller_frame;
    cycles += pop_frame(caller_frame) + 2;
    g_cpu.R[2] = caller_frame[0];
    g_cpu.R[14] = caller_frame[1];
    runtime_msr_cpsr(kSvcMode | 0xc0u, 9);
    std::array<uint32_t, 1> status;
    std::array<uint32_t, 3> supervisor;
    cycles += pop_frame(status) + 1;
    runtime_msr_spsr(status[0], 9);
    cycles += pop_frame(supervisor) + 3;
    g_cpu.R[11] = supervisor[0];
    g_cpu.R[12] = supervisor[1];
    g_cpu.R[14] = supervisor[2];
    g_cpu.R[15] = kSwiReturn;
    bus.latch_bios_prefetch(kSwiReturn, false);
    const uint32_t next = g_cpu.R[14];
    runtime_tick(cycles + runtime_exception_return_refill(next));
    runtime_exception_return(next);
}

void wait_return(GbaBus& bus) {
    std::array<uint32_t, 2> wait_frame;
    const uint32_t cycles = pop_frame(wait_frame) + 3;
    g_cpu.R[4] = wait_frame[0];
    return_from_swi(bus, cycles);
}


constexpr uint32_t kMusicResume=0x3d00u;
constexpr uint32_t kMusicFrameMagic=0x4d555331u;
constexpr uint32_t kMusicSwiReturn=0x3df0u;
constexpr uint32_t kMusicSwiMagic=0x4d535731u;

bool music_function_supported(uint32_t target) {
    if (!(target&1u)) return false;
    const auto pc=target&~1u;
    for (unsigned i=0;i!=36;++i) if ((mp2k_bios_music_entry(i)&~1u)==pc) return true;
    switch (pc) {
    case 0x1708:case 0x13c4:case 0x1434:case 0x14c0:case 0x14fc:case 0x1514:
    case 0x1664:case 0x179c:case 0x2148:case 0x2424:return true;
    default:return false;
    }
}
void music_return(uint32_t target) {
    g_cpu.R[15]=target&~1u;
    g_cpu.cpsr=(g_cpu.cpsr&~CPSR_T_BIT)|((target&1u)?CPSR_T_BIT:0u);
    runtime_tick(3);
}
void music_task_poll(GbaBus& bus) {
    const uint32_t stack=g_cpu.R[13];
    std::array<uint32_t,Mp2kBiosMusicTask::kWords> words;
    for (unsigned i=0;i!=words.size();++i) words[i]=bus_read_u32(stack+i*4u);
    Mp2kBiosMusicTask task;
    if (!task.restore(words)) {bios_hle_fail_music("invalid native music continuation");return;}
    task.result=g_cpu.R[0];
    const auto step=task.poll(bios_music_memory(bus));
    words=task.words();
    for (unsigned i=0;i!=words.size();++i) bus_write_u32(stack+i*4u,words[i]);
    using Kind=Mp2kBiosMusicStep::Kind;
    if (step.kind==Kind::Complete) {
        g_cpu.R[13]+=4u*words.size();
        std::array<uint32_t,12> saved;
        const uint32_t cycles=pop_frame(saved);
        if (saved[0]!=kMusicFrameMagic) {bios_hle_fail_music("invalid native music frame");return;}
        for (unsigned i=0;i!=8;++i) g_cpu.R[4+i]=saved[3+i];
        g_cpu.R[12]=saved[11];g_cpu.R[14]=saved[1];
        g_cpu.cpsr=(g_cpu.cpsr&~CPSR_T_BIT)|((saved[1]&1u)?CPSR_T_BIT:0u);
        g_cpu.R[15]=saved[1]&~1u;runtime_tick(cycles+step.cycles);return;
    }
    if (step.kind==Kind::Unsupported || step.kind==Kind::Invalid) {
        bios_hle_fail_music(step.kind==Kind::Invalid ?
            "invalid legacy music state" : "legacy music source is outside native coverage");
        return;
    }
    g_cpu.R[15]=kMusicResume;g_cpu.cpsr|=CPSR_T_BIT;
    if (step.kind==Kind::Call) {
        const auto target=step.target;
        if ((target&~1u)<0x4000u && !music_function_supported(target)) {
            if (!bus.bios()) {bios_hle_fail_music("music callback requires uncovered firmware");return;}
            bios_hle_note_music_function(target,false);
        }
        for (unsigned i=0;i!=3;++i) g_cpu.R[i]=step.args[i];
        g_cpu.R[14]=kMusicResume|1u;
        g_cpu.R[15]=target&~1u;
        g_cpu.cpsr=(g_cpu.cpsr&~CPSR_T_BIT)|((target&1u)?CPSR_T_BIT:0u);
        runtime_tick(step.cycles);return;
    }
    if (step.kind==Kind::WaitVideo) {
        const auto* ppu=gbarecomp::active_ppu();
        const auto distance=ppu?ppu->cycles_until_next_event():1u;
        runtime_tick(distance?distance:1u);return;
    }
    runtime_tick(step.cycles);
}
void music_task_enter(GbaBus& bus,Mp2kBiosMusicTaskKind kind,uint32_t player,
                      uint32_t track,uint32_t argument,uint32_t area=0) {
    uint32_t cycles=push_frame(std::array{kMusicFrameMagic,g_cpu.R[14],g_cpu.cpsr,
        g_cpu.R[4],g_cpu.R[5],g_cpu.R[6],g_cpu.R[7],g_cpu.R[8],g_cpu.R[9],
        g_cpu.R[10],g_cpu.R[11],g_cpu.R[12]});
    g_cpu.R[13]-=4u*Mp2kBiosMusicTask::kWords;
    g_cpu.R[4]=g_cpu.R[13];g_cpu.R[6]=kMusicFrameMagic;
    g_cpu.R[7]=g_cpu.R[13]+4u*Mp2kBiosMusicTask::kWords;
    Mp2kBiosMusicTask task;task.kind=uint32_t(kind);task.player=player;task.track=track;
    task.a=argument;task.area=area;
    const auto words=task.words();
    for (unsigned i=0;i!=words.size();++i) bus_write_u32(g_cpu.R[13]+i*4u,words[i]);
    g_cpu.R[15]=kMusicResume;g_cpu.cpsr|=CPSR_T_BIT;
    runtime_tick(cycles);music_task_poll(bus);
}
bool dispatch_music(GbaBus& bus,uint32_t pc) {
    if (pc==kMusicResume && g_cpu.R[4]==g_cpu.R[13] && g_cpu.R[6]==kMusicFrameMagic &&
        g_cpu.R[7]==g_cpu.R[13]+4u*Mp2kBiosMusicTask::kWords &&
        bus_read_u32(g_cpu.R[7])==kMusicFrameMagic) {music_task_poll(bus);return true;}
    if (pc!=kMusicResume && !music_function_supported(pc|1u)) return false;
    if (pc!=kMusicResume) bios_hle_note_music_function(pc,true);
    auto task=[&](Mp2kBiosMusicTaskKind kind,uint32_t player,uint32_t track,uint32_t arg,uint32_t area=0) {
        music_task_enter(bus,kind,player,track,arg,area);return true;
    };
    switch (pc) {
    case 0x1708: music_return(g_cpu.R[14]);return true;
    case 0x13c4:
        mp2k_bios_player_open(bios_music_memory(bus),g_cpu.R[0],g_cpu.R[1],int32_t(g_cpu.R[2]));
        music_return(g_cpu.R[14]);return true;
    case 0x1434:return task(Mp2kBiosMusicTaskKind::PlayerStart,g_cpu.R[0],0,g_cpu.R[1]);
    case 0x14c0:return task(Mp2kBiosMusicTaskKind::PlayerStop,g_cpu.R[0],0,0);
    case 0x14fc:mp2k_bios_player_continue(bios_music_memory(bus),g_cpu.R[0]);music_return(g_cpu.R[14]);return true;
    case 0x1514:mp2k_bios_player_fade_out(bios_music_memory(bus),g_cpu.R[0],uint16_t(g_cpu.R[1]));music_return(g_cpu.R[14]);return true;
    case 0x1664:return task(Mp2kBiosMusicTaskKind::DriverInit,0,0,0,g_cpu.R[0]);
    case 0x170a:return task(Mp2kBiosMusicTaskKind::Frequency,0,0,g_cpu.R[0]);
    case 0x179c:return task(Mp2kBiosMusicTaskKind::DriverMode,0,0,g_cpu.R[0]);
    case 0x2148:return task(Mp2kBiosMusicTaskKind::PlayerTick,g_cpu.R[0],0,0);
    case 0x2424:return task(Mp2kBiosMusicTaskKind::NoteOn,g_cpu.R[1],g_cpu.R[2],g_cpu.R[0]);
    case 0x23e6:return task(Mp2kBiosMusicTaskKind::TrackStop,g_cpu.R[0],g_cpu.R[1],0);
    case 0x1534:return task(Mp2kBiosMusicTaskKind::Fade,g_cpu.R[0],0,0);
    case 0x159c:return task(Mp2kBiosMusicTaskKind::Levels,g_cpu.R[0],g_cpu.R[1],0);
    case 0x23c6:mp2k_bios_music_unlink(bios_music_memory(bus),g_cpu.R[0]);music_return(g_cpu.R[14]);return true;
    case 0x23b0:mp2k_bios_music_clear_track(bios_music_memory(bus),g_cpu.R[0]);g_cpu.R[0]+=64u;music_return(g_cpu.R[14]);return true;
    default:break;
    }
    for (unsigned i=0;i!=30;++i) if ((mp2k_bios_music_entry(i)&~1u)==pc) {
        const auto result=mp2k_bios_music_command(bios_music_memory(bus),g_cpu.R[0],g_cpu.R[1],i);
        if (result!=Mp2kBiosMusicResult::Complete) {
            bios_hle_fail_music("invalid or uncovered legacy music command source");return true;
        }
        music_return(g_cpu.R[14]);return true;
    }
    return false;
}

constexpr uint32_t kSoundClearReturn = 0x185au;
constexpr uint32_t kSoundAreaMagic = 0x68736d53u;

void sound_service_finish(GbaBus& bus) {
    std::array<uint32_t, 4> saved;
    const uint32_t cycles = pop_frame(saved);
    for (unsigned i = 0; i != saved.size(); ++i) g_cpu.R[4 + i] = saved[i];
    return_from_swi(bus, cycles + 4u);
}

bool sound_callback_available(uint32_t target, uint32_t swi) {
    if ((target & ~1u) >= 0x4000u || music_function_supported(target)) return true;
    auto* bus = gbarecomp::active_bus();
    if (bus && bus->bios()) {
        bios_hle_note_firmware_fallback(swi);
        bios_hle_note_music_function(target,false);
        return true;
    }
    bios_hle_fail_service(swi, "sound callback requires an uncovered firmware function");
    return false;
}

void sound_clear_call() {
    const uint32_t target = bus_read_u32(g_cpu.R[7] + 0x2cu);
    if (!sound_callback_available(target, 0x1eu)) return;
    g_cpu.R[0] = g_cpu.R[4];
    g_cpu.R[1] = target;
    g_cpu.R[14] = kSoundClearReturn | 1u;
    g_cpu.R[15] = target & ~1u;
    g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_T_BIT) | ((target & 1u) ? CPSR_T_BIT : 0u);
    // No host callback frame survives this boundary: the actual cartridge
    // callback runs on its normal dispatcher, and all continuation data lives
    // in the emulated registers/stack, including across IRQs and snapshots.
    runtime_tick(4);
}

void sound_clear_resume(GbaBus& bus) {
    ++g_cpu.R[4];
    g_cpu.R[5] += 0x40u;
    if (g_cpu.R[4] <= 4u) { sound_clear_call(); return; }
    bus_write_u8(g_cpu.R[5], 0);
    bus_write_u32(g_cpu.R[7], kSoundAreaMagic);
    sound_service_finish(bus);
}

void sound_clear_enter(GbaBus& bus) {
    const uint32_t area = bus_read_u32(0x03007ff0u);
    if (bus_read_u32(area) != kSoundAreaMagic) {
        return_from_swi(bus, 4);
        return;
    }
    runtime_tick(push_frame(std::array{g_cpu.R[4], g_cpu.R[5], g_cpu.R[6], g_cpu.R[7]}));
    g_cpu.R[6] = kSoundAreaMagic;
    g_cpu.R[7] = area;
    bus_write_u32(area, kSoundAreaMagic + 1u);
    for (uint32_t channel = 0; channel != 12; ++channel)
        bus_write_u8(area + 0x50u + channel * 0x40u, 0);
    g_cpu.R[5] = bus_read_u32(area + 0x1cu);
    if (!g_cpu.R[5]) {
        bus_write_u32(area, kSoundAreaMagic);
        sound_service_finish(bus);
        return;
    }
    g_cpu.R[4] = 1;
    sound_clear_call();
}

constexpr uint32_t kSoundMainFirstReturn = 0x1df0u;
constexpr uint32_t kSoundMainMix = 0x1df8u;

void sound_main_call(uint32_t target, uint32_t argument, uint32_t continuation) {
    if (!sound_callback_available(target, 0x1cu)) return;
    g_cpu.R[0] = argument;
    g_cpu.R[3] = target;
    g_cpu.R[14] = continuation | 1u;
    g_cpu.R[15] = target & ~1u;
    g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_T_BIT) | ((target & 1u) ? CPSR_T_BIT : 0u);
    runtime_tick(4);
}

void sound_main_second() {
    const uint32_t area = bus_read_u32(g_cpu.R[13] + 20u);
    sound_main_call(bus_read_u32(area + 0x28u), area, kSoundMainMix);
}

void sound_main_original_or_error(GbaBus& bus, uint32_t area) {
    if (!bus.bios()) {
        bios_hle_fail_service(0x1cu, "SoundDriverMain PCM input is outside native coverage");
        return;
    }
    bios_hle_note_firmware_fallback(0x1cu);
    bios_hle_note_music_function(kSoundMainMix+4u,false);
    // Continue the maintained original mixer after the two callbacks, never
    // re-enter the whole SWI and repeat their effects. The real prologue and
    // local/return frames were retained; this entry resumes after LDR R3.
    g_cpu.R[0] = area;
    g_cpu.R[3] = bus_read_u32(area + 0x10u);
    g_cpu.R[15] = kSoundMainMix + 4u;
    g_cpu.cpsr |= CPSR_T_BIT;
    runtime_tick(1);
}

void sound_main_mix(GbaBus& bus) {
    // Settle the previous audio/DMA window before publishing new PCM bytes.
    // The native operation owns no earlier samples and must not let deferred
    // device work consume the future ring contents.
    runtime_mmio_catch_up();
    const uint32_t area = bus_read_u32(g_cpu.R[13] + 20u);
    const uint32_t samples = bus_read_u32(area + 0x10u);
    const uint32_t counter = bus_read_u8(area + 4u);
    const uint32_t blocks = bus_read_u8(area + 11u);
    if (bus.rom_size() > 0x02000000u || g_runtime_bus_read_override ||
        gba::g_rom_read16_override || gba::g_rom_read32_override ||
        (counter > 1u && counter - 1u > blocks)) {
        sound_main_original_or_error(bus, area);
        return;
    }
    const uint64_t output = uint64_t(area) + 0x350u +
        (counter > 1u ? uint64_t(blocks - (counter - 1u)) * samples : 0u);
    if (output > UINT32_MAX) { sound_main_original_or_error(bus, area); return; }
    Mp2kNativeMemory memory{std::span(bus.rom_ptr(), bus.rom_size()),
        std::span(bus.ewram_ptr(), 0x40000), std::span(bus.iwram_ptr(), 0x8000)};
    memory.commit_context = &bus;
    memory.commit_byte = [](void* context, uint32_t address, uint8_t value) {
        static_cast<GbaBus*>(context)->write8(address, value);
    };
    memory.commit_word = [](void* context, uint32_t address, uint32_t value) {
        static_cast<GbaBus*>(context)->write32(address, value);
    };
    Mp2kNativeCall call{area, uint32_t(output), samples, counter, UINT32_MAX,
                       Mp2kNativeFamily::Stereo, Mp2kNativePhase::BiosFrequency};
    Mp2kNativeStats work;
    if (mp2k_native_mix(memory, call, &work) != Mp2kNativeResult::Complete) {
        sound_main_original_or_error(bus, area);
        return;
    }
    // Only a completed native PCM operation counts as a native Main service.
    // The original path above is named separately and remains visible.
    bios_hle_note_firmware_service(0x1cu);
    g_cpu.R[13] += 20u;
    std::array<uint32_t, 5> high;
    uint32_t cycles = pop_frame(high);
    for (unsigned i = 0; i != 4; ++i) g_cpu.R[8 + i] = high[1 + i];
    std::array<uint32_t, 5> low;
    cycles += pop_frame(low);
    for (unsigned i = 0; i != 4; ++i) g_cpu.R[4 + i] = low[i];
    return_from_swi(bus, cycles + work.guest_cycle_estimate);
}

void sound_main_enter(GbaBus& bus) {
    const uint32_t area = bus_read_u32(0x03007ff0u);
    if (bus_read_u32(area) != kSoundAreaMagic) {
        bios_hle_note_firmware_service(0x1cu);
        return_from_swi(bus, 4);
        return;
    }
    bus_write_u32(area, kSoundAreaMagic + 1u);
    // Preserve the actual firmware call frame, including its unused locals,
    // so a supported image-backed continuation can take over without repeated
    // callbacks or any invented successful result.
    uint32_t cycles = push_frame(std::array{g_cpu.R[4], g_cpu.R[5], g_cpu.R[6],
                                           g_cpu.R[7], 0x170u});
    cycles += push_frame(std::array{area, g_cpu.R[8], g_cpu.R[9], g_cpu.R[10], g_cpu.R[11]});
    g_cpu.R[13] -= 20u;
    g_cpu.R[6] = kSoundAreaMagic;
    g_cpu.R[7] = area;
    runtime_tick(cycles);
    const uint32_t first = bus_read_u32(area + 0x20u);
    if (first) sound_main_call(first, bus_read_u32(area + 0x24u), kSoundMainFirstReturn);
    else sound_main_second();
}

constexpr uint32_t kMultibootResume = 0x2980u;
constexpr uint32_t kMultibootFrameMagic = 0x4d425331u;
constexpr uint32_t kSerialBase = 0x04000120u;

void multiboot_sender_step(GbaBus& bus) {
    std::array<uint32_t, GbaMultibootSender::kWords> words;
    for (unsigned i = 0; i != words.size(); ++i)
        words[i] = bus_read_u32(g_cpu.R[4] + i * 4u);
    GbaMultibootSender sender;
    if (!sender.restore(words)) {
        bios_hle_fail_service(0x25u, "invalid native MultiBoot continuation");
        return;
    }
    const auto step = sender.poll(bus);
    words = sender.words();
    for (unsigned i = 0; i != words.size(); ++i)
        bus_write_u32(g_cpu.R[4] + i * 4u, words[i]);
    if (step.kind == GbaMultibootSenderStep::Kind::Finished) {
        g_cpu.R[13] += 4u * words.size();
        std::array<uint32_t, 10> saved;
        const uint32_t cycles = pop_frame(saved);
        g_cpu.R[1] = saved[0]; g_cpu.R[3] = saved[1];
        for (unsigned i = 0; i != 8; ++i) g_cpu.R[4 + i] = saved[2 + i];
        g_cpu.R[0] = step.result;
        std::fprintf(stderr, "[GBA-BIOS-MULTIBOOT] native_sender=1 result=%u "
            "payload_bytes=%u mode=%u\n", step.result, sender.bytes, sender.mode);
        return_from_swi(bus, cycles + 4u);
        return;
    }
    // Every suspended bit lives in ordinary guest RAM/registers before a
    // device wait. CPU IRQ/FIQ remain masked as in the real upload service.
    g_cpu.R[15] = kMultibootResume;
    g_cpu.cpsr |= CPSR_T_BIT;
    if (step.kind == GbaMultibootSenderStep::Kind::WaitCycles) {
        runtime_tick(step.cycles);
        return;
    }
    auto* device = bus.io().serial_device();
    const uint32_t distance = device ? device->cycles_until_event() : 1u;
    runtime_tick(distance == UINT32_MAX ? 32u : distance ? distance : 1u);
}

void multiboot_sender_enter(GbaBus& bus) {
    runtime_msr_cpsr(kSystemMode | 0xc0u, 9);
    GbaMultibootSender sender;
    if (!sender.begin(bus, g_cpu.R[0], g_cpu.R[1])) {
        g_cpu.R[0] = 1;
        return_from_swi(bus, 45);
        return;
    }
    uint32_t cycles = push_frame(std::array{g_cpu.R[1], g_cpu.R[3], g_cpu.R[4],
        g_cpu.R[5], g_cpu.R[6], g_cpu.R[7], g_cpu.R[8], g_cpu.R[9], g_cpu.R[10], g_cpu.R[11]});
    g_cpu.R[13] -= 4u * GbaMultibootSender::kWords;
    g_cpu.R[4] = g_cpu.R[13];
    g_cpu.R[6] = kMultibootFrameMagic;
    g_cpu.R[7] = kSerialBase;
    const auto words = sender.words();
    for (unsigned i = 0; i != words.size(); ++i)
        bus_write_u32(g_cpu.R[4] + i * 4u, words[i]);
    g_cpu.R[15] = kMultibootResume;
    g_cpu.cpsr |= CPSR_T_BIT;
    runtime_tick(cycles);
    multiboot_sender_step(bus);
}

bool enter_interrupt_service(GbaBus& bus) {
    const uint32_t caller_status = g_cpu.banked_spsr[ARM_BANK_SUPERVISOR];
    // ARM puts the function in immediate bits 23:16 and Thumb in bits 7:0.
    // In either instruction set the byte two positions before LR holds it.
    const uint32_t swi_address = g_cpu.R[14] - 2u;
    const uint32_t swi = bus.read8(swi_address);
    const uint32_t custom_halt = g_cpu.R[2] & 0xffu;
    if (swi != 2u && swi != 3u && swi != 4u && swi != 5u && swi != 0x27u && swi != 0x1eu && swi != 0x1bu && swi != 0x1cu && swi != 0x25u && swi != 0x1au && swi != 0x21u && swi != 0x22u) return false;
    if (swi == 0x1bu && ((g_cpu.R[0] >> 16) & 15u) > 12u) return false;
    if (swi == 0x27u && custom_halt != 0 && custom_halt != 0x80u) return false;
    const bool stop = swi == 3u || (swi == 0x27u && custom_halt == 0x80u);
    if (swi != 0x1cu && swi != 0x1au && swi != 0x1bu && swi != 0x21u && swi != 0x22u) bios_hle_note_firmware_service(swi);

    // Preserve the supervisor return state and run the service in System mode
    // with the caller's IRQ mask. The cartridge IRQ handler sees its ordinary
    // banks and stack rather than a live host frame across the wait.
    uint32_t cycles = 12 + runtime_mem_cycles(swi_address, 1, 0);
    cycles += push_frame(std::array{g_cpu.R[11], g_cpu.R[12], g_cpu.R[14]});
    cycles += push_frame(std::array{caller_status});
    g_cpu.R[11] = kSystemMode | (caller_status & kIrqMask);
    runtime_tick(cycles);
    runtime_msr_cpsr(g_cpu.R[11], 9);
    cycles = push_frame(std::array{g_cpu.R[2], g_cpu.R[14]}) + 4;
    if (swi == 0x25u) {
        runtime_tick(cycles);
        multiboot_sender_enter(bus);
        return true;
    }
    if (swi == 0x1cu) {
        runtime_tick(cycles);
        sound_main_enter(bus);
        return true;
    }
    if (swi==0x1au || swi==0x1bu || swi==0x21u || swi==0x22u) {
        const auto kind=swi==0x1au?Mp2kBiosMusicTaskKind::DriverInit:
            swi==0x1bu?Mp2kBiosMusicTaskKind::DriverMode:
            swi==0x21u?Mp2kBiosMusicTaskKind::PlayerStart:Mp2kBiosMusicTaskKind::PlayerStop;
        const auto first=g_cpu.R[0], second=g_cpu.R[1];
        g_cpu.R[11]=swi;g_cpu.R[12]=kMusicSwiMagic;g_cpu.R[14]=kMusicSwiReturn|1u;
        runtime_tick(cycles);
        music_task_enter(bus,kind,(swi==0x21u||swi==0x22u)?first:0u,0,
            swi==0x1bu?first:second,swi==0x1au?first:0u);
        return true;
    }
    if (swi == 0x1eu) {
        runtime_tick(cycles);
        sound_clear_enter(bus);
        return true;
    }
    if (swi == 2u || swi == 3u || swi == 0x27u) {
        // Standalone Halt preserves all caller registers and never consumes
        // the software wait latch. Its parked PC and guest frames survive a
        // save made while the devices are still running.
        g_cpu.R[14] = 0x170u;
        g_cpu.R[15] = kHaltResume - 4u;
        // R2 is already preserved in the guest frame. While STOP is parked,
        // retain SOUNDBIAS and the service tag across snapshots/IRQ delivery.
        // HALTCNT may be written by the cartridge IRQ handler before return.
        g_cpu.R[2] = stop ? 0x80000000u | bus_read_u16(kIoBase + 0x88u) : 0u;
        if (stop) bus_write_u16(kIoBase + 0x88u, 0);
        g_cpu.R[12] = kIoBase;
        runtime_tick(cycles + 5);
        g_cpu.R[15] = kHaltResume;
        bus.latch_bios_prefetch(kHaltResume, false);
        bus_write_u8(kHaltControl, stop ? 0x80u : 0u);
        runtime_tick(2);
        return true;
    }
    cycles += push_frame(std::array{g_cpu.R[4], 0x170u});
    g_cpu.R[3] = 0;
    g_cpu.R[4] = 1;
    g_cpu.R[12] = kIoBase;
    if (swi == 5u) {
        g_cpu.R[0] = g_cpu.R[1] = 1;
        cycles += 2;
    }
    const bool discard_previous = g_cpu.R[0] != 0;
    g_cpu.R[14] = discard_previous ? kWaitResume - 4u : kWaitResume + 4u;
    g_cpu.R[15] = kWaitResume;
    cycles += 3 + (discard_previous ? 3u : 1u) + consume_interrupt_flags();
    runtime_tick(cycles);
    if (!discard_previous && g_cpu.R[0]) wait_return(bus);
    else wait_at_interrupt(bus);
    return true;
}

int dispatch_firmware(uint32_t pc, int thumb) {
    if (!gbarecomp::native_service_window_allowed()) return 0;
    const uint32_t mode = g_cpu.cpsr & 0x1fu;
    auto* bus = gbarecomp::active_bus();
    if (!bus) return 0;
    // Until the firmware hands off to the cartridge its own intro interrupt and
    // wait code runs as is.
    if (!g_bios_cart_started) return 0;
    if (thumb) {
        if (pc==kMusicSwiReturn && mode==kSystemMode && g_cpu.R[12]==kMusicSwiMagic) {
            bios_hle_note_firmware_service(g_cpu.R[11]);return_from_swi(*bus,4);return 1;
        }
        if (dispatch_music(*bus,pc)) return 1;
        if (pc == kMultibootResume && mode == kSystemMode &&
            g_cpu.R[6] == kMultibootFrameMagic && g_cpu.R[7] == kSerialBase &&
            g_cpu.R[4] == g_cpu.R[13]) {
            multiboot_sender_step(*bus);
            return 1;
        }
        if (mode == kSystemMode && g_cpu.R[6] == kSoundAreaMagic &&
            (pc == kSoundMainFirstReturn || pc == kSoundMainMix) &&
            bus_read_u32(g_cpu.R[13] + 20u) == g_cpu.R[7]) {
            if (pc == kSoundMainFirstReturn) { sound_main_second(); return 1; }
            if (pc == kSoundMainMix) { sound_main_mix(*bus); return 1; }
        }
        if (mode != kSystemMode || g_cpu.R[6] != kSoundAreaMagic ||
            g_cpu.R[4] < 1u || g_cpu.R[4] > 4u) return 0;
        if (pc != kSoundClearReturn) return 0;
        sound_clear_resume(*bus);
        return 1;
    }
    // SWIs issued by the firmware itself (the boot intro) keep the firmware path.
    if (pc == kSwiVector && mode == kSvcMode)
        return g_cpu.R[14] >= 0x4000u ? enter_interrupt_service(*bus) : 0;
    if (pc == kHaltResume && mode == kSystemMode && g_cpu.R[14] == 0x170u &&
        g_cpu.R[12] == kIoBase) {
        if (g_cpu.R[2] & 0x80000000u)
            bus_write_u16(kIoBase + 0x88u, static_cast<uint16_t>(g_cpu.R[2]));
        return_from_swi(*bus, 3);
        return 1;
    }
    if (pc == kWaitResume && mode == kSystemMode && g_cpu.R[12] == kIoBase &&
        g_cpu.R[3] == 0 && g_cpu.R[4] == 1) {
        // The interrupt that ended the halt is taken before the wait checks its
        // flags. A multi-machine session delivers interrupts only at instruction
        // boundaries, so take it here explicitly; the handler returns to this PC.
        if (bus->io().irq_pending() && !(g_cpu.cpsr & kIrqMask)) {
            runtime_irq(pc);
            return 1;
        }
        g_cpu.R[14] = kWaitResume + 4u;
        const uint32_t check_cost = consume_interrupt_flags();
        runtime_tick(3u + check_cost + (g_cpu.R[0] ? 1u : 3u));
        if (g_cpu.R[0]) wait_return(*bus);
        else wait_at_interrupt(*bus);
        return 1;
    }
    if ((pc != kIrqVector && pc != kIrqReturn) || !g_irq_nest_depth ||
        mode != kIrqMode || !(g_cpu.cpsr & kIrqMask))
        return 0;
    g_runtime_resume_pc = 0;
    g_cpu.R[15] = pc;
    if (pc == kIrqVector) irq_enter(*bus);
    else irq_return(*bus);
    return 1;
}

}  // namespace

Mp2kBiosMusicMemory bios_music_memory(GbaBus& bus) {
    return {bus,&bus_read_u8,&bus_read_u16,&bus_read_u32,
            &bus_write_u8,&bus_write_u16,&bus_write_u32};
}

void bios_hle_set_interrupts_enabled(bool enabled) {
    g_bios_hle_dispatch_hook = bios_hle_firmware_hook(enabled);
}

int (*bios_hle_firmware_hook(bool enabled))(uint32_t, int) {
    return enabled ? &dispatch_firmware : nullptr;
}

}  // namespace gba

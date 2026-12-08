#include "mp2k_runtime.h"
#include "mp2k_native.h"
#include "native_program.h"
#include "runtime_arm.h"
#include "runtime_bus_bridge.h"
#include "gba_bus.h"

#include <array>
#include <cstring>

namespace gbarecomp {
namespace {
uint32_t load32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
bool ram_address(uint32_t address) {
    return address >> 24 == 2 || address >> 24 == 3;
}
} // namespace

int mp2k_native_dispatch(uint32_t pc, int thumb) {
    if (!thumb || g_runtime_resume_pc) return 0;
    auto* bus = active_bus();
    if (!bus) return 0;
    uint32_t count = 0;
    const auto* bindings = runtime_native_mp2k_bindings(&count);
    if (!bindings || !count) return 0;
    gba::Mp2kNativeMemory memory{std::span(bus->rom_ptr(), bus->rom_size()),
        std::span(bus->ewram_ptr(), 0x40000), std::span(bus->iwram_ptr(), 0x8000)};
    for (uint32_t index = 0; index < count; ++index) {
        const auto& binding = bindings[index];
        const bool declared_entry = pc == binding.entry_pc;
        const auto* live = memory.read(pc, binding.guard_size);
        const bool range_valid = binding.rom_offset <= memory.rom.size() &&
            binding.guard_size <= memory.rom.size() - binding.rom_offset;
        const auto* original = range_valid ? memory.rom.data() + binding.rom_offset : nullptr;
        // The SDK can move the same routine to a different RAM location. Its
        // complete supported core, not one fixed address or linker symbol,
        // identifies that relocation. Unknown families count only known entries.
        const bool equal = binding.guard_size && original && live &&
            !std::memcmp(live, original, binding.guard_size);
        if (!declared_entry && !(ram_address(pc) && equal)) continue;
        auto& audit = bus->mp2k_native_audit();
        ++audit.calls;
        if (binding.family == gba::Mp2kNativeFamily::Unknown) {
            ++audit.guest_family;
            return 0;
        }
        // This memory service resolves the linear cartridge aperture. Banked
        // media retain their normal guest bus reads rather than mixing from
        // the wrong physical sample bank.
        if (bus->rom_size() > 0x02000000u) { ++audit.guest_input; return 0; }
        // The cartridge is writable by valid mod plans too. Comparing against
        // the loaded cartridge alone would incorrectly accept a changed driver
        // copied into RAM; retain the generated SDK-family identity as well.
        if (!equal || (pc & 3) || gba::mp2k_native_classify(
                std::span(original, binding.guard_size)) != binding.family) {
            ++audit.guest_bytes;
            return 0;
        }
        if (!native_service_window_allowed() ||
                g_runtime_bus_read_override || gba::g_rom_read16_override || gba::g_rom_read32_override ||
                g_runtime_fn_entry_hook || g_runtime_insn_trace) {
            ++audit.guest_window;
            return 0;
        }
        if (binding.info_register >= 16 || binding.output_register >= 16 ||
                binding.samples_register >= 16 || binding.dma_register >= 16 ||
                binding.stack_info + 4 > binding.stack_bytes ||
                binding.stack_deadline + 4 > binding.stack_bytes ||
                binding.stack_saved + 36 > binding.stack_bytes) {
            ++audit.guest_input;
            return 0;
        }
        const auto* stack = memory.read(g_cpu.R[13], binding.stack_bytes);
        if ((g_cpu.R[13] & 3) || !stack || load32(stack + binding.stack_info) !=
                g_cpu.R[binding.info_register]) {
            ++audit.guest_input;
            return 0;
        }
        const uint32_t vcount = bus_read_u8(0x04000006);
        const uint16_t ie = bus->io().read16(0x200);
        if (vcount < 160 || vcount >= 227 || (ie & ~0x2005u) || bus->io().irq_pending()) {
            ++audit.guest_window;
            return 0;
        }
        uint32_t lines = 227 - vcount;
        const uint32_t compare = bus->io().dispstat() >> 8;
        if ((ie & 4) && compare > vcount && compare < 228)
            lines = compare <= vcount + 1 ? 0 : compare - vcount - 1;
        const uint32_t deadline = load32(stack + binding.stack_deadline);
        if (deadline && deadline <= vcount + 1) lines = 0;
        else if (deadline && deadline - vcount - 1 < lines) lines = deadline - vcount - 1;
        if (!lines) { ++audit.guest_window; return 0; }
        gba::Mp2kNativeCall call{g_cpu.R[binding.info_register], g_cpu.R[binding.output_register],
            g_cpu.R[binding.samples_register], g_cpu.R[binding.dma_register], lines * 1232,
            binding.family};
        const auto* info = memory.read(call.sound_info, 0x50);
        if (!info) { ++audit.guest_input; return 0; }
        const uint32_t info_bytes = 0x350 + 0x630 *
            (binding.family == gba::Mp2kNativeFamily::Stereo ? 2u : 1u);
        const auto info_begin = reinterpret_cast<uintptr_t>(info);
        const auto stack_begin = reinterpret_cast<uintptr_t>(stack);
        if (info_begin < stack_begin + binding.stack_bytes && stack_begin < info_begin + info_bytes) {
            ++audit.guest_input;
            return 0;
        }
        const uint32_t period = load32(info + 0x18);
        std::array<uint32_t, 9> saved;
        for (unsigned i = 0; i != saved.size(); ++i)
            saved[i] = load32(stack + binding.stack_saved + i * 4);
        if (bus->has_write_observer()) {
            memory.commit_context = bus;
            memory.commit_byte = [](void* context, uint32_t address, uint8_t value) {
                static_cast<gba::GbaBus*>(context)->write8(address, value);
            };
            memory.commit_word = [](void* context, uint32_t address, uint32_t value) {
                static_cast<gba::GbaBus*>(context)->write32(address, value);
            };
        }
        gba::Mp2kNativeStats work;
        if (gba::mp2k_native_mix(memory, call, &work) != gba::Mp2kNativeResult::Complete) {
            if (work.guest_cycle_upper_bound > call.max_guest_cycles) ++audit.guest_window;
            else ++audit.guest_input;
            return 0;
        }
        ++audit.native;
        for (unsigned i = 0; i != 8; ++i) g_cpu.R[i] = saved[i];
        for (unsigned i = 0; i != 4; ++i) g_cpu.R[8 + i] = saved[i];
        g_cpu.R[3] = saved[8];
        g_cpu.R[12] = period;
        g_cpu.R[13] += binding.stack_bytes;
        const uint32_t target = saved[8];
        g_cpu.R[15] = target & ~1u;
        g_cpu.cpsr = (g_cpu.cpsr & ~0xf0000020u) | 0x60000000u | ((target & 1u) ? 0x20u : 0u);
        // A bounded native operation settles connected devices once. This is
        // the SDK ABI continuation, not a matching-instruction timing promise.
        runtime_tick(work.guest_cycle_estimate);
        if (!runtime_call_should_return(target)) runtime_dispatch_with_exchange(target);
        return 1;
    }
    return 0;
}
} // namespace gbarecomp

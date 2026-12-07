// Native MusicPlayer2000 PCM service. This is a replacement for the
// reviewed SoundMainRAM operation, not a presentation shadow mixer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace gba {

enum class Mp2kNativeFamily : uint8_t { Unknown, Mono, Stereo };
// The BIOS uses a frequency-domain accumulator; the cartridge SDK cores use
// fixed-point sample phases. The shared PCM operation preserves each ABI.
enum class Mp2kNativePhase : uint8_t { Fixed23, BiosFrequency };

// SDK operation/ABI facts only. Placement is generated from the original image
// and its declared code copies; no title addresses belong to the engine.
struct Mp2kNativeBinding {
    uint32_t entry_pc = 0;
    uint32_t rom_offset = 0;
    uint32_t guard_size = 0;
    Mp2kNativeFamily family = Mp2kNativeFamily::Unknown;
    uint8_t info_register = 0, output_register = 5, samples_register = 8, dma_register = 4;
    uint8_t stack_info = 24, stack_deadline = 20, stack_saved = 28, stack_bytes = 64;
};

struct Mp2kNativeAudit {
    uint64_t calls = 0, native = 0;
    uint64_t guest_family = 0, guest_bytes = 0, guest_window = 0, guest_input = 0;
};

bool mp2k_native_entry_signature(std::span<const uint8_t> code);
Mp2kNativeFamily mp2k_native_classify(std::span<const uint8_t> code);
uint32_t mp2k_native_code_size(Mp2kNativeFamily family);

struct Mp2kNativeMemory {
    std::span<const uint8_t> rom;
    std::span<uint8_t> ewram;
    std::span<uint8_t> iwram;
    // Optional ordinary-bus publication for observed RAM. Both callbacks must
    // be supplied together; reads retain the actual bus backing bytes.
    void* commit_context = nullptr;
    void (*commit_byte)(void*, uint32_t, uint8_t) = nullptr;
    void (*commit_word)(void*, uint32_t, uint32_t) = nullptr;
    void store8(uint32_t address, uint8_t value) const;
    void store32(uint32_t address, uint32_t value) const;
    const uint8_t* read(uint32_t address, std::size_t bytes) const;
    uint8_t* write(uint32_t address, std::size_t bytes) const;
};

struct Mp2kNativeCall {
    uint32_t sound_info = 0;
    uint32_t pcm_buffer = 0;
    uint32_t samples = 0;
    uint32_t dma_counter = 0;
    uint32_t max_guest_cycles = 0xffffffffu;
    Mp2kNativeFamily family = Mp2kNativeFamily::Mono;
    Mp2kNativePhase phase = Mp2kNativePhase::Fixed23;
};

struct Mp2kNativeStats {
    uint32_t channels = 0;
    uint32_t mixed_channels = 0;
    uint32_t direct_samples = 0;
    uint32_t interpolated_samples = 0;
    uint32_t source_advances = 0;
    uint32_t loop_wraps = 0;
    uint32_t guest_cycle_upper_bound = 0;
    uint32_t guest_cycle_estimate = 0;
};

enum class Mp2kNativeResult {
    Complete,
    UnsupportedInput,
};

// Stock drivers with 0x40-byte channels at +0x50 and 0x630-byte PCM rings at
// +0x350 (mono), or +0x350/+0x980 (stereo). Integer arithmetic reproduces
// the driver's PCM bytes and persistent channel/envelope state. All inputs
// are validated before mutation; unsupported inputs leave memory unchanged.
//
// This memory-only operation does not advance devices or restore the guest
// call ABI. Runtime selection/timing/continuation belong to its adapter. Borrowed
// views last for this invocation only; no pointers or state survive restore.
Mp2kNativeResult mp2k_native_mix(const Mp2kNativeMemory& memory,
                               const Mp2kNativeCall& call,
                               Mp2kNativeStats* stats = nullptr);

} // namespace gba

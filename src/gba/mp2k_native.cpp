#include "mp2k_native.h"
#include "signed_bits.h"
#include "sha1.h"

#include <array>
#include <cstring>

namespace gba {
namespace {

constexpr uint32_t kMagic = 0x68736d53;
constexpr uint32_t kChannels = 0x50;
constexpr uint32_t kStride = 0x40;
constexpr uint32_t kPcm = 0x350;
constexpr uint32_t kPcmBytes = 0x630;

uint32_t load32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
void store32(uint8_t* p, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i) p[i] = uint8_t(value >> (8 * i));
}
int32_t signed_byte(uint8_t value) { return signed_bits<int8_t>(value); }
int32_t arithmetic_shift(uint32_t bits, unsigned n) {
    return signed_bits<int32_t>(bits) >> n;
}
bool overlaps(const uint8_t* a, std::size_t a_bytes,
              const uint8_t* b, std::size_t b_bytes) {
    const auto left = reinterpret_cast<uintptr_t>(a);
    const auto right = reinterpret_cast<uintptr_t>(b);
    return left < right + b_bytes && right < left + a_bytes;
}

struct Channel {
    std::array<uint8_t, kStride> bytes{};
    const uint8_t* data = nullptr;
    const uint8_t* loop = nullptr;
    uint32_t data_address = 0;
    uint32_t remaining = 0;
    uint32_t loop_length = 0;
    uint32_t loop_address = 0;
    uint32_t fraction = 0;
    uint32_t step = 0;
    bool active = false;
    bool fixed_rate = false;
};

bool prepare_channel(const Mp2kNativeMemory& memory, const uint8_t* source,
                     uint32_t period, uint8_t master, const uint8_t* info,
                     uint32_t info_bytes, bool stereo, bool bios_phase,
                     Channel& channel) {
    std::memcpy(channel.bytes.data(), source, kStride);
    auto* c = channel.bytes.data();
    unsigned status = c[0];
    if ((status & 0xc7) == 0) return true;
    // The cartridge SDK reverse/compressed decoder is a separate operation.
    // The BIOS mixer only distinguishes fixed-rate bit3 and otherwise reads
    // ordinary PCM, regardless of these SDK-specific flag bits.
    if (!bios_phase && (c[1] & 0x37)) return false;
    unsigned envelope = c[9];
    const uint32_t wave_address = load32(c + 0x24);
    // Planning all voices before committing is valid only when a preceding
    // voice cannot rewrite a later voice's wave header or sample data.
    if (status & 0x90) {
        const auto* wave = memory.read(wave_address, 16);
        if ((wave_address & 3) || !wave ||
            overlaps(wave, 16, info, info_bytes)) return false;
    }
    if (status & 0x80) {
        if (status & 0x40) { c[0] = 0; return true; }
        const auto* wave = memory.read(wave_address, 16);
        if (!wave) return false;
        status = 3;
        const uint32_t start = stereo && !bios_phase ? load32(c + 0x18) : 0;
        if (start >= load32(wave + 12)) return false;
        store32(c + 0x28, wave_address + 16 + start);
        store32(c + 0x18, load32(wave + 12) - start);
        c[9] = 0;
        store32(c + 0x1c, 0);
        envelope = 0;
        if (wave[3] & 0xc0) status |= 0x10;
        c[0] = uint8_t(status);
        envelope += c[4];
        if (envelope >= 255) { envelope = 255; c[0] = uint8_t(--status); }
    } else if (status & 4) {
        const unsigned length = c[13];
        c[13] = uint8_t(length - 1);
        if (length <= 1) { c[0] = 0; return true; }
    } else {
        bool echo = false;
        if (status & 0x40) {
            envelope = (envelope * c[7]) >> 8;
            echo = envelope <= c[12];
        } else if ((status & 3) == 2) {
            envelope = (envelope * c[5]) >> 8;
            if (envelope <= c[6]) {
                envelope = c[6];
                if (envelope == 0) echo = true;
                else c[0] = uint8_t(--status);
            }
        } else if ((status & 3) == 3) {
            envelope += c[4];
            if (envelope >= 255) { envelope = 255; c[0] = uint8_t(--status); }
        }
        if (echo) {
            envelope = c[12];
            if (envelope == 0) { c[0] = 0; return true; }
            c[0] = uint8_t(status |= 4);
        }
    }
    c[9] = uint8_t(envelope);
    const unsigned volume = (envelope * (unsigned(master) + 1)) >> 4;
    if (stereo) {
        c[10] = uint8_t((volume * c[2]) >> 8);
        c[11] = uint8_t((volume * c[3]) >> 8);
    } else c[10] = uint8_t((volume * (unsigned(c[2]) + c[3])) >> 9);
    if (status & 0x10) {
        const auto* wave = memory.read(wave_address, 16);
        if (!wave) return false;
        const uint32_t length = load32(wave + 12);
        const uint32_t start = load32(wave + 8);
        if (length <= start) return false;
        channel.loop_length = length - start;
        channel.loop_address = wave_address + 16 + start;
    }
    channel.data_address = load32(c + 0x28);
    channel.remaining = load32(c + 0x18);
    channel.fraction = load32(c + 0x1c);
    channel.step = bios_phase ? load32(c + 0x20)
        : period * load32(c + 0x20); // ARM MUL retains low 32 bits.
    channel.fixed_rate = (c[1] & 8) != 0;
    // The supported driver reads the next byte for linear interpolation.
    // A nonpositive count/corrupt pointer is outside this native contract.
    if (channel.remaining == 0 || channel.remaining > 0x01000000) return false;
    channel.data = memory.read(channel.data_address,
                               std::size_t(channel.remaining) + 1);
    if (!channel.data || overlaps(channel.data, std::size_t(channel.remaining) + 1,
                                  info, info_bytes)) return false;
    if (channel.loop_length) {
        channel.loop = memory.read(channel.loop_address,
                                   std::size_t(channel.loop_length) + 1);
        if (!channel.loop || overlaps(channel.loop, std::size_t(channel.loop_length) + 1,
                                      info, info_bytes)) return false;
    }
    // The reviewed PCM mixer has no compressed/reverse decode branch. Other
    // driver families must get their own qualified operation, not this one.
    channel.active = true;
    return true;
}

} // namespace

bool mp2k_native_entry_signature(std::span<const uint8_t> code) {
    // ldrb r3,[r0,#5]; cmp r3,#0; beq <no reverb>; adr r1,...; bx r1.
    return code.size() >= 10 && code[0] == 0x43 && code[1] == 0x79 &&
        code[2] == 0 && code[3] == 0x2b && code[5] == 0xd0 &&
        code[6] == 1 && code[7] == 0xa1 && code[8] == 8 && code[9] == 0x47;
}

uint32_t mp2k_native_code_size(Mp2kNativeFamily family) {
    return family == Mp2kNativeFamily::Mono ? 0x330u :
           family == Mp2kNativeFamily::Stereo ? 0x3bcu : 0u;
}

Mp2kNativeFamily mp2k_native_classify(std::span<const uint8_t> code) {
    if (!mp2k_native_entry_signature(code)) return Mp2kNativeFamily::Unknown;
    // Exact original-derived SDK core identities, never copied game bytes.
    // Stereo's optional compressed/reverse helper is outside this core and
    // never reached by the supported uncompressed forward PCM operation.
    if (code.size() >= 0x330 && sha1(code.data(), 0x330).hex() ==
            "580c11d1e1e37a846bdd63db94c5a6d7da4994c5") return Mp2kNativeFamily::Mono;
    if (code.size() >= 0x3bc && sha1(code.data(), 0x3bc).hex() ==
            "5605c22bf56a33c4280815236590a99c95cc6c41") return Mp2kNativeFamily::Stereo;
    return Mp2kNativeFamily::Unknown;
}

const uint8_t* Mp2kNativeMemory::read(uint32_t address, std::size_t bytes) const {
    std::span<const uint8_t> region;
    std::size_t offset;
    switch (address >> 24) {
    case 2: region = ewram; offset = address & 0x3ffff; break;
    case 3: region = iwram; offset = address & 0x7fff; break;
    case 8: case 9: case 10: case 11: case 12: case 13:
        region = rom; offset = address & 0x1ffffff; break;
    default: return nullptr;
    }
    if (offset > region.size() || bytes > region.size() - offset) return nullptr;
    return region.data() + offset;
}
uint8_t* Mp2kNativeMemory::write(uint32_t address, std::size_t bytes) const {
    if ((address >> 24) != 2 && (address >> 24) != 3) return nullptr;
    return const_cast<uint8_t*>(read(address, bytes));
}

void Mp2kNativeMemory::store8(uint32_t address, uint8_t value) const {
    if (commit_byte) commit_byte(commit_context, address, value);
    else *write(address, 1) = value;
}
void Mp2kNativeMemory::store32(uint32_t address, uint32_t value) const {
    if (commit_word) commit_word(commit_context, address, value);
    else {
        auto* bytes = write(address, 4);
        for (unsigned byte = 0; byte != 4; ++byte) bytes[byte] = uint8_t(value >> (8 * byte));
    }
}

Mp2kNativeResult mp2k_native_mix(const Mp2kNativeMemory& memory,
                               const Mp2kNativeCall& call,
                               Mp2kNativeStats* stats) {
    if (bool(memory.commit_byte) != bool(memory.commit_word))
        return Mp2kNativeResult::UnsupportedInput;
    if (call.family != Mp2kNativeFamily::Mono && call.family != Mp2kNativeFamily::Stereo)
        return Mp2kNativeResult::UnsupportedInput;
    const bool stereo = call.family == Mp2kNativeFamily::Stereo;
    if (call.phase != Mp2kNativePhase::Fixed23 &&
        call.phase != Mp2kNativePhase::BiosFrequency)
        return Mp2kNativeResult::UnsupportedInput;
    const bool bios_phase = call.phase == Mp2kNativePhase::BiosFrequency;
    const uint32_t info_bytes = kPcm + kPcmBytes * (stereo ? 2u : 1u);
    auto* info = memory.write(call.sound_info, info_bytes);
    if (!info || ((call.sound_info | call.pcm_buffer) & 3) ||
        load32(info) != kMagic + 1 ||
        info[6] == 0 || info[6] > 12 || call.samples < 16 ||
        call.samples > kPcmBytes || (call.samples & 3) ||
        call.pcm_buffer < call.sound_info + kPcm ||
        uint64_t(call.pcm_buffer) + call.samples >
            uint64_t(call.sound_info) + kPcm + kPcmBytes)
        return Mp2kNativeResult::UnsupportedInput;

    auto* output = memory.write(call.pcm_buffer, call.samples);
    auto* left = stereo ? memory.write(call.pcm_buffer + kPcmBytes, call.samples) : nullptr;
    if (!output || (stereo && !left)) return Mp2kNativeResult::UnsupportedInput;
    const uint8_t reverb = info[5];
    const uint32_t other_address = call.dma_counter == 2
        ? call.sound_info + kPcm : call.pcm_buffer + call.samples;
    const uint8_t* other = reverb ? memory.read(other_address, call.samples) : nullptr;
    const uint8_t* other_left = reverb && stereo
        ? memory.read(other_address + kPcmBytes, call.samples) : nullptr;
    if (reverb && (!other || (stereo && !other_left) ||
            uint64_t(other_address) + call.samples > uint64_t(call.sound_info) + kPcm + kPcmBytes))
        return Mp2kNativeResult::UnsupportedInput;

    const uint32_t period = load32(info + 0x18);
    const uint32_t denominator = bios_phase ? load32(info + 0x14) : 0x800000u;
    if (denominator == 0) return Mp2kNativeResult::UnsupportedInput;
    std::array<Channel, 12> channels{};
    for (unsigned i = 0; i < info[6]; ++i) {
        if (!prepare_channel(memory, info + kChannels + i * kStride,
                             period, info[7], info, info_bytes, stereo, bios_phase,
                             channels[i]))
            return Mp2kNativeResult::UnsupportedInput;
    }

    // A conservative instruction/data-wait bound for an atomic service window.
    // Source advances and short loops are included, so high pitches cannot
    // turn a small PCM block into unbounded SDK loop work. This selects an
    // atomic device window, never a cycle/PCM equality acceptance gate.
    uint64_t bound = 200 + uint64_t(call.samples) * (reverb ? 40 : 4) +
        uint64_t(info[6]) * 240;
    for (unsigned i = 0; i < info[6]; ++i) {
        const auto& channel = channels[i];
        if (!channel.active) continue;
        bound += uint64_t(call.samples) * (channel.fixed_rate ? 40 : 64);
        if (!channel.fixed_rate) {
            const uint64_t advances = (uint64_t(channel.fraction) +
                uint64_t(channel.step) * call.samples) / denominator;
            bound += advances * 16;
            if (channel.loop_length) bound += (1 + advances / channel.loop_length) * 12;
        }
    }
    if (stereo) bound *= 2;
    Mp2kNativeStats work{};
    work.guest_cycle_upper_bound = uint32_t(bound);
    if (stats) *stats = work;
    if (bound > call.max_guest_cycles) return Mp2kNativeResult::UnsupportedInput;
    if (!reverb) {
        if (!memory.commit_byte) {
            std::memset(output, 0, call.samples);
            if (stereo) std::memset(left, 0, call.samples);
        } else for (uint32_t sample = 0; sample != call.samples; ++sample) {
            memory.store8(call.pcm_buffer + sample, 0);
            if (stereo) memory.store8(call.pcm_buffer + kPcmBytes + sample, 0);
        }
    }
    else for (uint32_t i = 0; i < call.samples; ++i) {
        int32_t sum = signed_byte(output[i]) + signed_byte(other[i]);
        if (stereo) sum += signed_byte(left[i]) + signed_byte(other_left[i]);
        int32_t value = (sum * reverb) >> (stereo ? 9 : 8);
        if (value & 0x80) ++value;
        memory.store8(call.pcm_buffer + i, uint8_t(value));
        if (stereo) memory.store8(call.pcm_buffer + kPcmBytes + i, uint8_t(value));
    }

    for (unsigned i = 0; i < info[6]; ++i) {
        ++work.channels;
        auto& channel = channels[i];
        const uint32_t destination = call.sound_info + kChannels + i * kStride;
        const auto* c = channel.bytes.data();
        // Commit only the fields the guest operation can write. Inactive
        // channel payload and unrelated SDK links/callbacks remain untouched.
        memory.store8(destination + 0u, c[0]);
        memory.store8(destination + 9u, c[9]);
        memory.store8(destination + 10u, c[10]);
        if (stereo) memory.store8(destination + 11u, c[11]);
        memory.store8(destination + 13u, c[13]);
        memory.store32(destination + 0x18, load32(c + 0x18));
        memory.store32(destination + 0x1c, load32(c + 0x1c));
        memory.store32(destination + 0x28, load32(c + 0x28));
        if (!channel.active) continue;
        ++work.mixed_channels;
        const uint8_t* source = channel.data;
        uint32_t source_address = channel.data_address;
        uint32_t remaining = channel.remaining;
        uint32_t fraction = channel.fraction;
        bool ended = false;
        int32_t first = signed_byte(source[0]);
        int32_t difference = signed_byte(source[1]) - first;
        auto advance_source = [&](uint32_t advance) {
            if (!advance) return true;
            work.source_advances += advance;
            if (advance >= remaining) {
                if (!channel.loop_length) {
                    memory.store8(destination, 0);
                    ended = true;
                    return false;
                }
                uint32_t overrun = advance - remaining;
                work.loop_wraps += 1 + overrun / channel.loop_length;
                overrun %= channel.loop_length;
                remaining = channel.loop_length - overrun;
                source = channel.loop + overrun;
                source_address = channel.loop_address + overrun;
            } else {
                remaining -= advance;
                source += advance;
                source_address += advance;
            }
            if (!channel.fixed_rate) {
                first = signed_byte(source[0]);
                difference = signed_byte(source[1]) - first;
            }
            return true;
        };
        for (uint32_t sample = 0; sample < call.samples; ++sample) {
            int32_t value;
            uint32_t advance = 0;
            if (channel.fixed_rate) {
                value = signed_byte(*source);
                advance = 1;
                ++work.direct_samples;
            } else if (bios_phase) {
                // BIOS phases are measured in playback-frequency units and
                // are normalized before a sample. Its last increment remains
                // pending in the guest channel until the next invocation.
                advance = fraction / denominator;
                fraction %= denominator;
                if (!advance_source(advance)) break;
                const uint32_t interpolation = fraction * period;
                value = first + arithmetic_shift(interpolation * uint32_t(difference), 23);
                fraction += channel.step;
                advance = 0;
                ++work.interpolated_samples;
            } else {
                value = first + arithmetic_shift(fraction * uint32_t(difference), 23);
                fraction += channel.step;
                advance = fraction >> 23;
                if (advance) fraction &= ~0x3f800000u;
                ++work.interpolated_samples;
            }
            const int32_t contribution = (value * c[10]) >> 8;
            memory.store8(call.pcm_buffer + sample,
                uint8_t(uint32_t(output[sample]) + uint32_t(contribution)));
            if (stereo) memory.store8(call.pcm_buffer + kPcmBytes + sample,
                uint8_t(uint32_t(left[sample]) + uint32_t((value * c[11]) >> 8)));
            if (!advance_source(advance)) break;
        }
        // Completion of a non-looping voice clears status without publishing
        // its transient count/fraction/data registers (the original ABI).
        if (!ended) {
            memory.store32(destination + 0x18, remaining);
            memory.store32(destination + 0x28, source_address);
            if (!channel.fixed_rate) memory.store32(destination + 0x1c, fraction);
        }
    }
    memory.store32(call.sound_info, kMagic);
    work.guest_cycle_estimate = 100 + call.samples * (reverb ? 20u : 2u) +
        work.channels * 60 + work.direct_samples * 12 +
        work.interpolated_samples * 24 + work.source_advances * 8 + work.loop_wraps * 12;
    if (stereo) work.guest_cycle_estimate *= 2;
    if (stats) *stats = work;
    return Mp2kNativeResult::Complete;
}

} // namespace gba

// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <cstdint>
#include <array>
namespace gba {
class GbaBus;
class GbaBios;
// The runtime supplies its existing bridge so content/read overrides and
// write observers remain first-class. Standalone callers use the same bus.
struct Mp2kBiosMusicMemory {
    GbaBus& device;
    uint8_t (*read_byte)(uint32_t)=nullptr;
    uint16_t (*read_half)(uint32_t)=nullptr;
    uint32_t (*read_word)(uint32_t)=nullptr;
    void (*write_byte)(uint32_t,uint8_t)=nullptr;
    void (*write_half)(uint32_t,uint16_t)=nullptr;
    void (*write_word)(uint32_t,uint32_t)=nullptr;
    uint8_t read8(uint32_t address) const;
    uint16_t read16(uint32_t address) const;
    uint32_t read32(uint32_t address) const;
    void write8(uint32_t address,uint8_t value) const;
    void write16(uint32_t address,uint16_t value) const;
    void write32(uint32_t address,uint32_t value) const;
    const GbaBios* bios() const;
};
// The legacy BIOS music format, independent of CPU instruction execution.
// Command numbers are the public 36-entry SoundGetJumpList ABI. This layer
// performs data/voice-list operations; the runtime owns callback suspension.
enum class Mp2kBiosMusicResult { Complete, Unsupported, InvalidVoiceList };
Mp2kBiosMusicResult mp2k_bios_music_command(Mp2kBiosMusicMemory bus, uint32_t player,
                                         uint32_t track, unsigned command);
Mp2kBiosMusicResult mp2k_bios_music_unlink(Mp2kBiosMusicMemory bus, uint32_t voice);
void mp2k_bios_music_clear_track(Mp2kBiosMusicMemory bus, uint32_t track);
void mp2k_bios_music_track_levels(Mp2kBiosMusicMemory bus, uint32_t track);
void mp2k_bios_player_open(Mp2kBiosMusicMemory bus,uint32_t player,uint32_t tracks,int32_t count);
void mp2k_bios_player_continue(Mp2kBiosMusicMemory bus,uint32_t player);
void mp2k_bios_player_fade_out(Mp2kBiosMusicMemory bus,uint32_t player,uint16_t speed);
uint32_t mp2k_bios_music_entry(unsigned index);
bool mp2k_bios_frequency_prepare(Mp2kBiosMusicMemory bus,uint32_t area,uint32_t flags);
void mp2k_bios_vsync_off(Mp2kBiosMusicMemory bus,uint32_t area);
uint32_t mp2k_bios_note_frequency(Mp2kBiosMusicMemory bus, uint32_t wave, uint32_t key, uint32_t fraction);
enum class Mp2kBiosMusicTaskKind : uint32_t { TrackStop=1, Fade, Levels, NoteOn, PlayerTick, DriverInit, Frequency, DriverMode, PlayerStart, PlayerStop };
struct Mp2kBiosMusicStep {
    enum class Kind { Progress, Call, WaitVideo, Complete, Unsupported, Invalid } kind = Kind::Progress;
    uint32_t target = 0;
    uint32_t args[3]{};
    uint32_t cycles = 16;
};
// All suspension state is portable guest-sized data. Runtime adapters must
// persist these words before running a real cartridge callback or yielding.
struct Mp2kBiosMusicTask {
    static constexpr unsigned kWords = 16;
    uint32_t kind=0, phase=0, player=0, track=0, voice=0, area=0, remaining=0,
             mask=0, bit=0, index=0, a=0, b=0, c=0, d=0, result=0, guard=0;
    Mp2kBiosMusicStep poll(Mp2kBiosMusicMemory bus);
    std::array<uint32_t,kWords> words() const;
    bool restore(const std::array<uint32_t,kWords>& data);
};
}

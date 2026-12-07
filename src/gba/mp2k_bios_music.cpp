// SPDX-License-Identifier: MPL-2.0
#include "mp2k_bios_music.h"
#include "gba_bus.h"
#include "signed_bits.h"
#include <algorithm>
#include <array>
#include <optional>
#include <initializer_list>

namespace gba {
uint8_t Mp2kBiosMusicMemory::read8(uint32_t a) const {return read_byte?read_byte(a):device.read8(a);}
uint16_t Mp2kBiosMusicMemory::read16(uint32_t a) const {return read_half?read_half(a):device.read16(a);}
uint32_t Mp2kBiosMusicMemory::read32(uint32_t a) const {return read_word?read_word(a):device.read32(a);}
void Mp2kBiosMusicMemory::write8(uint32_t a,uint8_t v) const {if(write_byte)write_byte(a,v);else device.write8(a,v);}
void Mp2kBiosMusicMemory::write16(uint32_t a,uint16_t v) const {if(write_half)write_half(a,v);else device.write16(a,v);}
void Mp2kBiosMusicMemory::write32(uint32_t a,uint32_t v) const {if(write_word)write_word(a,v);else device.write32(a,v);}
const GbaBios* Mp2kBiosMusicMemory::bios() const {return device.bios();}
namespace {
constexpr std::array<uint8_t,49> kDurations{
    0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,
    28,30,32,36,40,42,44,48,52,54,56,60,64,66,68,72,76,78,80,84,88,90,92,96};
// Callable BIOS entry identities are ABI addresses, not executable bytes.
constexpr std::array<uint32_t, 36> kEntries{
    0x2665,0x26cf,0x26ef,0x2709,0x271d,0x2665,0x2665,0x2665,0x2665,
    0x274b,0x2755,0x2769,0x277b,0x27a9,0x27bb,0x27cf,0x27e3,0x27f5,
    0x2805,0x280f,0x281f,0x2665,0x2665,0x2837,0x2665,0x2665,0x2665,
    0x284b,0x2665,0x2629,0x170b,0x23e7,0x1535,0x159d,0x23c7,0x23b1};
std::optional<uint8_t> guarded_byte(Mp2kBiosMusicMemory bus, uint32_t address) {
    if (address >= 0x02000000u) return bus.read8(address);
    if (address < 0x3738u || address >= 0x4000u) return uint8_t{0};
    if (address - 0x3738u < kEntries.size() * 4u)
        return uint8_t(kEntries[(address - 0x3738u) / 4u] >>
                       (((address - 0x3738u) & 3u) * 8u));
    if (bus.bios() && bus.bios()->loaded()) return bus.bios()->read8(address);
    return std::nullopt;
}
std::optional<uint32_t> guarded_word(Mp2kBiosMusicMemory bus, uint32_t address) {
    // The firmware guards the source start, then reads the complete word.
    if (address >= 0x02000000u) return bus.read32(address);
    if (address < 0x3738u || address >= 0x4000u) return uint32_t{0};
    uint32_t word = 0;
    for (unsigned i = 0; i != 4; ++i) {
        auto byte = guarded_byte(bus, address + i);
        if (!byte) return std::nullopt;
        word |= uint32_t(*byte) << (i * 8u);
    }
    return word;
}
void dirty(Mp2kBiosMusicMemory bus, uint32_t track, uint8_t mask) {
    bus.write8(track, bus.read8(track) | mask);
}
Mp2kBiosMusicResult fine(Mp2kBiosMusicMemory bus, uint32_t track) {
    uint32_t voice = bus.read32(track + 0x20u);
    // There are twelve direct-sound and four CGB hardware voices. A cycle or
    // a longer list is malformed guest state, not a successful end command.
    for (unsigned n = 0; voice && n != 16; ++n) {
        const auto next = bus.read32(voice + 0x34u);
        const auto status = bus.read8(voice);
        if (status & 0xc7u) bus.write8(voice, status | 0x40u);
        mp2k_bios_music_unlink(bus, voice);
        voice = next;
    }
    if (voice) return Mp2kBiosMusicResult::InvalidVoiceList;
    bus.write8(track, 0);
    return Mp2kBiosMusicResult::Complete;
}
}

Mp2kBiosMusicResult mp2k_bios_music_unlink(Mp2kBiosMusicMemory bus, uint32_t voice) {
    const auto owner = bus.read32(voice + 0x2cu);
    if (owner) {
        const auto previous = bus.read32(voice + 0x30u);
        const auto next = bus.read32(voice + 0x34u);
        if (previous) bus.write32(previous + 0x34u, next);
        else bus.write32(owner + 0x20u, next);
        if (next) bus.write32(next + 0x30u, previous);
        bus.write32(voice + 0x2cu, 0);
    }
    return Mp2kBiosMusicResult::Complete;
}
void mp2k_bios_music_clear_track(Mp2kBiosMusicMemory bus, uint32_t track) {
    for (unsigned offset = 0; offset != 64; offset += 4)
        bus.write32(track + offset, 0);
}
void mp2k_bios_music_track_levels(Mp2kBiosMusicMemory bus, uint32_t track) {
    const auto status = bus.read8(track);
    auto signed_byte = [&](unsigned offset) {
        return int32_t(signed_bits<int8_t>(bus.read8(track + offset)));
    };
    if (status & 1u) {
        int32_t volume = (uint32_t(bus.read8(track + 0x12u)) *
                          bus.read8(track + 0x13u)) >> 5u;
        const auto modulation = bus.read8(track + 0x18u);
        if (modulation == 1u) volume += signed_byte(0x16u);
        int32_t pan = 2 * signed_byte(0x14u) + signed_byte(0x15u);
        if (modulation == 2u) pan += signed_byte(0x16u);
        pan = std::clamp(pan, -128, 127);
        bus.write8(track + 0x10u, uint32_t((pan + 128) * volume) >> 8u);
        bus.write8(track + 0x11u, uint32_t((127 - pan) * volume) >> 8u);
    }
    if (status & 4u) {
        int32_t pitch = 4 * signed_byte(0x0eu) * bus.read8(track + 0x0fu) +
                        4 * signed_byte(0x0cu) + 256 * signed_byte(0x0au) +
                        256 * signed_byte(0x0bu) + bus.read8(track + 0x0du);
        if (bus.read8(track + 0x18u) == 0) pitch += 16 * signed_byte(0x16u);
        bus.write8(track + 8u, uint32_t(pitch >> 8u));
        bus.write8(track + 9u, uint32_t(pitch));
    }
    // The real +0x3C callback follows these writes. The runtime clears the
    // dirty bits only after that callback returns, not in this data helper.
}

Mp2kBiosMusicResult mp2k_bios_music_command(Mp2kBiosMusicMemory bus, uint32_t player,
                                         uint32_t track, unsigned command) {
    if (command >= 30u) return Mp2kBiosMusicResult::Unsupported;
    if (kEntries[command] == 0x2665u) return fine(bus, track);
    auto stream = bus.read32(track + 0x40u);
    auto take = [&]() -> std::optional<uint8_t> {
        auto value = guarded_byte(bus, stream);
        if (value) bus.write32(track + 0x40u, ++stream);
        return value;
    };
    auto jump = [&](uint32_t address) {
        // The lower byte is source-guarded; the other three bytes have the
        // firmware's ordinary byte-read semantics, including unaligned data.
        auto low = guarded_byte(bus, address);
        if (!low) return Mp2kBiosMusicResult::Unsupported;
        uint32_t target=*low;
        for (unsigned i=1;i!=4;++i) {
            const uint32_t source=address+i;
            uint8_t value=0;
            if (source>=0x3738u && source-0x3738u<kEntries.size()*4u) {
                const auto known=guarded_byte(bus,source);
                value=*known;
            } else if (source<0x4000u) {
                if (!bus.bios() || !bus.bios()->loaded()) return Mp2kBiosMusicResult::Unsupported;
                value=bus.bios()->read8(source);
            } else value=bus.read8(source);
            target|=uint32_t(value)<<(8u*i);
        }
        bus.write32(track + 0x40u, target);
        return Mp2kBiosMusicResult::Complete;
    };
    if (command == 1u) return jump(stream);
    if (command == 2u) {
        const auto depth = bus.read8(track + 2u);
        if (depth >= 3u) return fine(bus, track);
        bus.write32(track + 0x44u + 4u * depth, stream + 4u);
        bus.write8(track + 2u, depth + 1u);
        return jump(stream);
    }
    if (command == 3u) {
        const auto depth = bus.read8(track + 2u);
        if (depth) {
            bus.write8(track + 2u, depth - 1u);
            bus.write32(track + 0x40u, bus.read32(track + 0x44u + 4u * (depth - 1u)));
        }
        return Mp2kBiosMusicResult::Complete;
    }
    if (command == 4u) {
        const auto count = bus.read8(stream);
        if (!count) return jump(stream + 1u);
        auto limit = guarded_byte(bus, stream);
        if (!limit) return Mp2kBiosMusicResult::Unsupported;
        const unsigned repeated = unsigned(bus.read8(track + 3u)) + 1u;
        bus.write8(track + 3u, repeated);
        if (repeated < *limit) return jump(stream + 1u);
        bus.write8(track + 3u, 0);
        bus.write32(track + 0x40u, stream + 5u);
        return Mp2kBiosMusicResult::Complete;
    }
    if (command == 12u) {
        const auto voice = bus.read8(stream);
        const auto source = bus.read32(player + 0x30u) + uint32_t(voice) * 12u;
        std::array<uint32_t,3> instrument;
        for (unsigned i = 0; i != instrument.size(); ++i) {
            auto word = guarded_word(bus, source + i * 4u);
            if (!word) return Mp2kBiosMusicResult::Unsupported;
            instrument[i] = *word;
        }
        bus.write32(track + 0x40u, stream + 1u);
        for (unsigned i = 0; i != instrument.size(); ++i)
            bus.write32(track + 0x24u + i * 4u, instrument[i]);
        return Mp2kBiosMusicResult::Complete;
    }
    if (command == 27u) {
        const auto reg = bus.read8(stream);
        const auto value = guarded_byte(bus, stream + 1u);
        if (!value) return Mp2kBiosMusicResult::Unsupported;
        bus.write32(track + 0x40u, stream + 2u);
        bus.write8(0x04000060u + reg, *value);
        return Mp2kBiosMusicResult::Complete;
    }
    if (command == 29u) {
        auto key = bus.read8(stream);
        if (key < 0x80u) {
            bus.write8(track + 5u, key);
            bus.write32(track + 0x40u, stream + 1u);
        } else key = bus.read8(track + 5u);
        auto voice = bus.read32(track + 0x20u);
        for (unsigned n = 0; voice && n != 16; ++n) {
            const auto status = bus.read8(voice);
            if ((status & 0x83u) && bus.read8(voice + 0x11u) == key) {
                bus.write8(voice, status | 0x40u);
                return Mp2kBiosMusicResult::Complete;
            }
            voice = bus.read32(voice + 0x34u);
        }
        return voice ? Mp2kBiosMusicResult::InvalidVoiceList : Mp2kBiosMusicResult::Complete;
    }
    const auto value = take();
    if (!value) return Mp2kBiosMusicResult::Unsupported;
    switch (command) {
    case 9: bus.write8(track + 0x1du, *value); break;
    case 10: {
        const uint32_t tempo = uint32_t(*value) * 2u;
        bus.write16(player + 0x1cu, tempo);
        bus.write16(player + 0x20u, (tempo * bus.read16(player + 0x1eu)) >> 8u);
        break;
    }
    case 11: bus.write8(track + 0x0au, *value); dirty(bus,track,12); break;
    case 13: bus.write8(track + 0x12u, *value); dirty(bus,track,3); break;
    case 14: bus.write8(track + 0x14u, uint32_t(*value) - 64u); dirty(bus,track,3); break;
    case 15: bus.write8(track + 0x0eu, uint32_t(*value) - 64u); dirty(bus,track,12); break;
    case 16: bus.write8(track + 0x0fu, *value); dirty(bus,track,12); break;
    case 17: bus.write8(track + 0x19u, *value); if (!*value) bus.write8(track+0x16u,0); break;
    case 18: bus.write8(track + 0x1bu, *value); break;
    case 19: bus.write8(track + 0x17u, *value); if (!*value) bus.write8(track+0x16u,0); break;
    case 20:
        if (bus.read8(track + 0x18u) != *value) {
            bus.write8(track + 0x18u, *value); dirty(bus,track,15);
        }
        break;
    case 23: bus.write8(track + 0x0cu, uint32_t(*value) - 64u); dirty(bus,track,12); break;
    default: return Mp2kBiosMusicResult::Unsupported;
    }
    return Mp2kBiosMusicResult::Complete;
}
} // namespace gba


uint32_t mp2k_bios_music_entry(unsigned index) {return index<kEntries.size()?kEntries[index]:0u;}
void mp2k_bios_player_open(Mp2kBiosMusicMemory bus,uint32_t player,uint32_t tracks,int32_t count) {
    constexpr uint32_t magic=0x68736d53u;
    if (count<1) return;
    count=std::min(count,16);
    mp2k_bios_music_clear_track(bus,player);
    bus.write32(player+0x2cu,tracks);bus.write8(player+8u,count);
    bus.write32(player+4u,0x80000000u);
    for (int32_t i=0;i<count;++i) bus.write8(tracks+uint32_t(i)*0x50u,0);
    const auto area=bus.read32(0x03007ff0u);
    if (bus.read32(area)!=magic) return;
    bus.write32(area,magic+1u);
    if (const auto previous=bus.read32(area+0x20u)) {
        bus.write32(player+0x38u,previous);
        bus.write32(player+0x3cu,bus.read32(area+0x24u));
        bus.write32(area+0x20u,0);
    }
    bus.write32(area+0x24u,player);bus.write32(area+0x20u,0x2149u);
    bus.write32(area,magic);bus.write32(player+0x34u,magic);
}
void mp2k_bios_player_continue(Mp2kBiosMusicMemory bus,uint32_t player) {
    if (bus.read32(player+0x34u)==0x68736d53u)
        bus.write32(player+4u,bus.read32(player+4u)&0x7fffffffu);
}
void mp2k_bios_player_fade_out(Mp2kBiosMusicMemory bus,uint32_t player,uint16_t speed) {
    if (bus.read32(player+0x34u)!=0x68736d53u) return;
    bus.write32(player+0x34u,0x68736d54u);
    bus.write16(player+0x26u,speed);bus.write16(player+0x24u,speed);
    bus.write16(player+0x28u,256);bus.write32(player+0x34u,0x68736d53u);
}
void mp2k_bios_vsync_off(Mp2kBiosMusicMemory bus,uint32_t area) {
    const auto magic=bus.read32(area);
    if (magic<0x68736d53u || magic>0x68736d54u) return;
    bus.write32(area,magic+1u);bus.write16(0x040000c6u,0);bus.write16(0x040000d2u,0);
    bus.write8(area+4u,0);
    for (uint32_t offset=0x350u;offset!=0xfb0u;offset+=4u) bus.write32(area+offset,0);
    bus.write32(area,bus.read32(area)-1u);
}
bool mp2k_bios_frequency_prepare(Mp2kBiosMusicMemory bus,uint32_t area,uint32_t flags) {
    constexpr std::array<uint16_t,12> samples_per_field{96,132,176,224,264,304,352,448,528,608,672,704};
    const auto index=(flags>>16u)&15u;
    if (!index || index>samples_per_field.size()) return false;
    const uint32_t samples=samples_per_field[index-1u];
    const uint32_t rate=(samples*597275u+5000u)/10000u;
    bus.write8(area+8u,index);bus.write32(area+0x10u,samples);
    bus.write8(area+11u,0x630u/samples);bus.write32(area+0x14u,rate);
    bus.write32(area+0x18u,((0x1000000u/rate)+1u)>>1u);
    bus.write16(0x04000102u,0);bus.write16(0x04000100u,uint16_t(0u-280896u/samples));
    bus.write16(0x040000c6u,0xb600u);bus.write16(0x040000d2u,0xb600u);
    return true;
}
uint32_t mp2k_bios_note_frequency(Mp2kBiosMusicMemory bus, uint32_t wave, uint32_t key, uint32_t fraction) {
    // Rounded Q31 equal-tempered semitone ratios: round(2^31 * 2^(n/12)).
    // Octaves follow arithmetically; no firmware byte table or host float
    // conversion is needed, including the documented top-key clamp.
    constexpr std::array<uint32_t,12> semitone{
        0x80000000u,0x879c7c97u,0x8facd61eu,0x9837f052u,
        0xa14517ccu,0xaadc0848u,0xb504f334u,0xbfc886bbu,
        0xcb2ff52au,0xd744fccbu,0xe411f03au,0xf1a1bf39u};
    if (key>178u) {key=178u;fraction=255u;}
    auto pitch=[&](uint32_t note) {return semitone[note%12u]>>(14u-note/12u);};
    const uint32_t first=pitch(key),second=pitch(key+1u);
    const uint32_t interpolated=first+uint32_t((uint64_t(second-first)*(fraction&255u))>>8u);
    return uint32_t((uint64_t(bus.read32(wave+4u))*interpolated)>>32u);
}

std::array<uint32_t,Mp2kBiosMusicTask::kWords> Mp2kBiosMusicTask::words() const {
    return {kind,phase,player,track,voice,area,remaining,mask,bit,index,a,b,c,d,result,guard};
}
bool Mp2kBiosMusicTask::restore(const std::array<uint32_t,kWords>& w) {
    if (w[0] < 1u || w[0] > 10u || w[15] > 16u) return false;
    bool phase_valid=false;
    switch (Mp2kBiosMusicTaskKind(w[0])) {
    case Mp2kBiosMusicTaskKind::TrackStop:case Mp2kBiosMusicTaskKind::Fade:
    case Mp2kBiosMusicTaskKind::NoteOn:case Mp2kBiosMusicTaskKind::Frequency:
    case Mp2kBiosMusicTaskKind::PlayerStop:phase_valid=w[1]<=2u;break;
    case Mp2kBiosMusicTaskKind::Levels:case Mp2kBiosMusicTaskKind::DriverInit:
    case Mp2kBiosMusicTaskKind::DriverMode:phase_valid=w[1]<=1u;break;
    case Mp2kBiosMusicTaskKind::PlayerStart:phase_valid=w[1]<=3u;break;
    case Mp2kBiosMusicTaskKind::PlayerTick:
        phase_valid=w[1]<=10u || w[1]==12u || (w[1]>=20u&&w[1]<=25u) || w[1]==28u;break;
    }
    if (!phase_valid) return false;
    if ((w[0]==uint32_t(Mp2kBiosMusicTaskKind::Fade) ||
         w[0]==uint32_t(Mp2kBiosMusicTaskKind::PlayerTick) ||
         w[0]==uint32_t(Mp2kBiosMusicTaskKind::PlayerStart) ||
         w[0]==uint32_t(Mp2kBiosMusicTaskKind::PlayerStop)) && w[6]>16u) return false;
    kind=w[0];phase=w[1];player=w[2];track=w[3];voice=w[4];area=w[5];remaining=w[6];
    mask=w[7];bit=w[8];index=w[9];a=w[10];b=w[11];c=w[12];d=w[13];result=w[14];guard=w[15];
    return true;
}
Mp2kBiosMusicStep Mp2kBiosMusicTask::poll(Mp2kBiosMusicMemory bus) {
    using Step = Mp2kBiosMusicStep;
    using Kind = Step::Kind;
    auto done = [&]() { return Step{Kind::Complete}; };
    auto call = [&](uint32_t target, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t next) {
        phase=next;
        return Step{Kind::Call,target,{r0,r1,r2},24};
    };
    auto invalid = [&]() { return Step{Kind::Invalid}; };
    auto levels_callback = [&]() {
        mp2k_bios_music_track_levels(bus,track);
        return bus.read32(area+0x3cu);
    };
    if (!area && kind!=uint32_t(Mp2kBiosMusicTaskKind::DriverInit)) area=bus.read32(0x03007ff0u);
    if (kind == uint32_t(Mp2kBiosMusicTaskKind::TrackStop)) {
        if (phase==0) {
            if (!(bus.read8(track)&0x80u)) return done();
            voice=bus.read32(track+0x20u); guard=0; phase=1;
        }
        if (phase==2) {
            bus.write8(voice,0); bus.write32(voice+0x2cu,0);
            voice=bus.read32(voice+0x34u); phase=1;
        }
        if (!voice) { bus.write32(track+0x20u,0); return done(); }
        if (++guard>16u) return invalid();
        const uint32_t status=bus.read8(voice), type=bus.read8(voice+1u)&7u;
        if (status && type)
            return call(bus.read32(area+0x2cu),type,track,0,2);
        if (status) { bus.write8(voice,0); bus.write32(voice+0x2cu,0); }
        voice=bus.read32(voice+0x34u);
        return {};
    }
    if (kind == uint32_t(Mp2kBiosMusicTaskKind::Levels)) {
        if (!phase) return call(levels_callback(),player,track,0,1);
        bus.write8(track,bus.read8(track)&~5u);
        return done();
    }
    if (kind == uint32_t(Mp2kBiosMusicTaskKind::Fade)) {
        if (!phase) {
            const auto period=bus.read16(player+0x24u);
            if (!period) return done();
            const auto counter=uint16_t(bus.read16(player+0x26u)-1u);
            bus.write16(player+0x26u,counter);
            if (counter) return done();
            const auto volume=uint16_t(bus.read16(player+0x28u)-16u);
            bus.write16(player+0x28u,volume);
            remaining=bus.read8(player+8u);track=bus.read32(player+0x2cu);
            if (signed_bits<int16_t>(volume)>0) {
                bus.write16(player+0x26u,period);
                for (unsigned i=0;i<remaining;++i) {
                    const auto current=track+0x50u*i;
                    if (bus.read8(current)&0x80u) {
                        bus.write8(current+0x13u,volume>>2u);dirty(bus,current,3);
                    }
                }
                return done();
            }
            phase=1;
        }
        if (phase==2) {
            bus.write8(track,0);track+=0x50u;--remaining;phase=1;
        }
        if (!remaining) return done();
        return call(0x23e7u,player,track,0,2);
    }
    if (kind == uint32_t(Mp2kBiosMusicTaskKind::NoteOn)) {
        if (!phase) {
            if (a>=kDurations.size()) return invalid();
            bus.write8(track+4u,kDurations[a]);
            auto stream=bus.read32(track+0x40u);
            auto key=bus.read8(stream);
            if (key<0x80u) {
                bus.write8(track+5u,key);++stream;
                auto velocity=bus.read8(stream);
                if (velocity<0x80u) {
                    bus.write8(track+6u,velocity);++stream;
                    const auto extra=bus.read8(stream);
                    if (extra<0x80u) { bus.write8(track+4u,bus.read8(track+4u)+extra);++stream; }
                }
                bus.write32(track+0x40u,stream);
            }
            a=track+0x24u;
            const auto type=bus.read8(a);
            b=bus.read8(track+5u);
            if (type&0xc0u) {
                const auto selection=(type&0x40u) ?
                    bus.read8(bus.read32(track+0x2cu)+b) : b;
                a=bus.read32(track+0x28u)+uint32_t(selection)*12u;
                if (bus.read8(a)&0xc0u) return done();
                if (type&0x80u) {
                    const auto pan=bus.read8(a+3u);
                    if (pan&0x80u) { bus.write8(track+0x15u,uint32_t(pan-192u)*2u);dirty(bus,track,3); }
                    b=bus.read8(a+1u);
                }
            }
            c=std::min(unsigned(bus.read8(player+9u))+bus.read8(track+0x1du),255u);
            d=bus.read8(a)&7u;
            if (d) {
                voice=bus.read32(area+0x1cu);
                if (!voice) return done();
                voice+=0x40u*(d-1u);
                const auto status=bus.read8(voice);
                if ((status&0xc7u) && !(status&0x40u)) {
                    const auto priority=bus.read8(voice+0x13u);
                    if (priority>c || (priority==c && bus.read32(voice+0x2cu)<track)) return done();
                }
            } else {
                const unsigned channels=bus.read8(area+6u);
                if (!channels || channels>12u) return invalid();
                voice=0;uint32_t priority=c,owner=track;bool released=false;
                for (unsigned i=0;i<channels;++i) {
                    const auto candidate=area+0x50u+0x40u*i;
                    const auto status=bus.read8(candidate);
                    if (!(status&0xc7u)) {voice=candidate;break;}
                    if (status&0x40u) {
                        if (!released) {
                            released=true;priority=bus.read8(candidate+0x13u);
                            owner=bus.read32(candidate+0x2cu);voice=candidate;continue;
                        }
                    } else if (released) continue;
                    const auto candidate_priority=bus.read8(candidate+0x13u);
                    const auto candidate_owner=bus.read32(candidate+0x2cu);
                    if (candidate_priority<priority ||
                        (candidate_priority==priority && candidate_owner>=owner)) {
                        priority=candidate_priority;owner=candidate_owner;voice=candidate;
                    }
                }
                if (!voice) return done();
            }
            mp2k_bios_music_unlink(bus,voice);
            bus.write32(voice+0x30u,0);
            const auto first=bus.read32(track+0x20u);
            bus.write32(voice+0x34u,first);
            if (first) bus.write32(first+0x30u,voice);
            bus.write32(track+0x20u,voice);bus.write32(voice+0x2cu,track);
            const auto delay=bus.read8(track+0x1bu);
            bus.write8(track+0x1cu,delay);
            if (delay) {bus.write8(track+0x1au,0);bus.write8(track+0x16u,0);}
            return call(levels_callback(),player,track,0,1);
        }
        if (phase==1) {
            bus.write8(track,bus.read8(track)&~5u);
            bus.write32(voice+0x10u,bus.read32(track+4u));
            bus.write8(voice+0x13u,c);bus.write8(voice+8u,b);
            bus.write8(voice+1u,bus.read8(a));
            bus.write32(voice+0x24u,bus.read32(a+4u));
            bus.write32(voice+4u,bus.read32(a+8u));
            bus.write16(voice+0x0cu,bus.read16(track+0x1eu));
            const auto velocity=bus.read8(voice+0x12u);
            bus.write8(voice+2u,(uint32_t(bus.read8(track+0x10u))*velocity)>>7u);
            bus.write8(voice+3u,(uint32_t(bus.read8(track+0x11u))*velocity)>>7u);
            const auto pitch=std::max(0,int32_t(bus.read8(voice+8u))+
                int32_t(signed_bits<int8_t>(bus.read8(track+8u))));
            if (d) {
                bus.write8(voice+0x1eu,bus.read8(a+2u));
                const auto sweep=bus.read8(a+3u);
                if (!(sweep&0x80u)) bus.write8(voice+0x1fu,sweep);
                return call(bus.read32(area+0x30u),d,uint32_t(pitch),bus.read8(track+9u),2);
            }
            result=mp2k_bios_note_frequency(bus,bus.read32(voice+0x24u),uint32_t(pitch),bus.read8(track+9u));
            phase=2;
        }
        if (phase==2) {
            bus.write32(voice+0x20u,result);bus.write8(voice,0x80u);
            bus.write8(track,bus.read8(track)&0xf0u);
            return done();
        }
    }

    if (kind == uint32_t(Mp2kBiosMusicTaskKind::PlayerTick)) {
        constexpr uint32_t magic=0x68736d53u;
        auto finish=[&]() {bus.write32(player+0x34u,magic);return done();};
        switch (phase) {
        case 0:
            if (bus.read32(player+0x34u)!=magic) return done();
            bus.write32(player+0x34u,magic+1u);
            if (const auto previous=bus.read32(player+0x38u))
                return call(previous,bus.read32(player+0x3cu),0,0,1);
            phase=1;return {};
        case 1:
            if (bus.read32(player+4u)&0x80000000u) return finish();
            area=bus.read32(0x03007ff0u);
            return call(0x1535u,player,0,0,2);
        case 2:
            a=uint32_t(bus.read16(player+0x22u))+bus.read16(player+0x20u);
            bus.write16(player+0x22u,a);phase=a>=150u?3u:20u;return {};
        case 3:
            remaining=bus.read8(player+8u);track=bus.read32(player+0x2cu);
            mask=0;bit=1;phase=4;return {};
        case 4:
            if (!remaining) {
                if (!mask) {bus.write32(player+4u,0x80000000u);return finish();}
                bus.write32(player+4u,mask);
                a=uint32_t(bus.read16(player+0x22u))-150u;
                bus.write16(player+0x22u,a);phase=a>=150u?3u:20u;return {};
            }
            if (!(bus.read8(track)&0x80u)) {phase=12;return {};}
            mask|=bit;voice=bus.read32(track+0x20u);guard=0;phase=5;return {};
        case 5:
            if (!voice) {phase=6;return {};}
            if (++guard>16u) return invalid();
            if (const auto status=bus.read8(voice);status&0xc7u) {
                if (const auto gate=bus.read8(voice+0x10u)) {
                    bus.write8(voice+0x10u,gate-1u);
                    if (gate==1u) bus.write8(voice,status|0x40u);
                }
            } else mp2k_bios_music_unlink(bus,voice);
            voice=bus.read32(voice+0x34u);return {};
        case 6:
            if (bus.read8(track)&0x40u) {
                mp2k_bios_music_clear_track(bus,track);
                bus.write8(track,0x80u);bus.write8(track+0x0fu,2);
                bus.write8(track+0x13u,64);bus.write8(track+0x19u,22);
                bus.write8(track+0x24u,1);
            }
            phase=7;return {};
        case 7: {
            const auto wait=bus.read8(track+1u);
            if (wait) {bus.write8(track+1u,wait-1u);phase=10;return {};}
            auto stream=bus.read32(track+0x40u);
            uint32_t code=bus.read8(stream);
            if (code<0x80u) code=bus.read8(track+7u);
            else {
                bus.write32(track+0x40u,stream+1u);
                if (code>=0xbdu) bus.write8(track+7u,code);
            }
            if (code>=0xcfu)
                return call(bus.read32(area+0x38u),code-0xcfu,player,track,8);
            if (code>0xb0u) {
                const auto command=code-0xb1u;
                bus.write8(player+0x0au,command);
                const auto target=guarded_word(bus,bus.read32(area+0x34u)+command*4u);
                if (!target) return Step{Kind::Unsupported};
                return call(*target,player,track,0,9);
            }
            if (code<0x80u || code-0x80u>=kDurations.size()) return invalid();
            bus.write8(track+1u,kDurations[code-0x80u]);return {};
        }
        case 8: phase=7;return {};
        case 9: phase=bus.read8(track)?7u:12u;return {};
        case 10: {
            const auto speed=bus.read8(track+0x19u),depth=bus.read8(track+0x17u);
            if (speed && depth) {
                if (const auto delay=bus.read8(track+0x1cu)) bus.write8(track+0x1cu,delay-1u);
                else {
                    const int32_t position=int32_t(bus.read8(track+0x1au))+speed;
                    bus.write8(track+0x1au,position);
                    const int32_t triangle=signed_bits<int8_t>(uint8_t(position-64))<0 ?
                        int32_t(signed_bits<int8_t>(uint8_t(position))) : 128-position;
                    const auto modulation=uint8_t((triangle*depth)>>6u);
                    if (bus.read8(track+0x16u)!=modulation) {
                        bus.write8(track+0x16u,modulation);
                        dirty(bus,track,bus.read8(track+0x18u)?3u:12u);
                    }
                }
            }
            phase=12;return {};
        }
        case 12:
            --remaining;track+=0x50u;bit<<=1u;phase=4;return {};
        case 20:
            remaining=bus.read8(player+8u);track=bus.read32(player+0x2cu);phase=21;return {};
        case 21:
            if (!remaining) return finish();
            if ((bus.read8(track)&0x80u) && (bus.read8(track)&15u))
                return call(0x159du,player,track,0,22);
            phase=28;return {};
        case 22:
            voice=bus.read32(track+0x20u);guard=0;phase=23;return {};
        case 23: {
            if (!voice) {bus.write8(track,bus.read8(track)&0xf0u);phase=28;return {};}
            if (++guard>16u) return invalid();
            if (!(bus.read8(voice)&0xc7u)) {
                mp2k_bios_music_unlink(bus,voice);phase=25;return {};
            }
            const uint32_t type=bus.read8(voice+1u)&7u,status=bus.read8(track);
            if (status&3u) {
                const auto velocity=bus.read8(voice+0x12u);
                bus.write8(voice+2u,(uint32_t(bus.read8(track+0x10u))*velocity)>>7u);
                bus.write8(voice+3u,(uint32_t(bus.read8(track+0x11u))*velocity)>>7u);
                if (type) bus.write8(voice+0x1du,bus.read8(voice+0x1du)|1u);
            }
            if (status&12u) {
                const auto key=std::max(0,int32_t(bus.read8(voice+8u))+
                    int32_t(signed_bits<int8_t>(bus.read8(track+8u))));
                if (type)
                    return call(bus.read32(area+0x30u),type,uint32_t(key),bus.read8(track+9u),24);
                bus.write32(voice+0x20u,mp2k_bios_note_frequency(bus,
                    bus.read32(voice+0x24u),uint32_t(key),bus.read8(track+9u)));
            }
            phase=25;return {};
        }
        case 24:
            bus.write32(voice+0x20u,result);
            bus.write8(voice+0x1du,bus.read8(voice+0x1du)|2u);phase=25;return {};
        case 25: voice=bus.read32(voice+0x34u);phase=23;return {};
        case 28: --remaining;track+=0x50u;phase=21;return {};
        default: return invalid();
        }
    }

    if (kind==uint32_t(Mp2kBiosMusicTaskKind::Frequency)) {
        if (!phase) {
            if (!mp2k_bios_frequency_prepare(bus,area,a)) return Step{Kind::Unsupported};
            phase=1;
        }
        const auto scanline=bus.read8(0x04000006u);
        if (phase==1 && scanline!=159u) phase=2;
        if (phase==2 && scanline==159u) {bus.write16(0x04000102u,0x80u);return done();}
        Step wait;wait.kind=Kind::WaitVideo;return wait;
    }
    if (kind==uint32_t(Mp2kBiosMusicTaskKind::DriverInit)) {
        if (!phase) {
            bus.write16(0x040000c6u,0);bus.write16(0x040000d2u,0);
            bus.write16(0x04000084u,0x8fu);bus.write16(0x04000082u,0xa90eu);
            bus.write8(0x04000089u,(bus.read8(0x04000089u)&0x3fu)|0x40u);
            bus.write32(0x040000bcu,area+0x350u);bus.write32(0x040000c0u,0x040000a0u);
            bus.write32(0x040000c8u,area+0x980u);bus.write32(0x040000ccu,0x040000a4u);
            bus.write32(0x03007ff0u,area);
            for (uint32_t offset=0;offset!=0xfb0u;offset+=4u) bus.write32(area+offset,0);
            bus.write8(area+6u,8);bus.write8(area+7u,15);
            bus.write32(area+0x38u,0x2425u);
            for (auto offset:{0x28u,0x2cu,0x30u,0x3cu}) bus.write32(area+offset,0x1709u);
            bus.write32(area+0x34u,0x3738u);
            return call(0x170bu,0x40000u,0,0,1);
        }
        bus.write32(area,0x68736d53u);return done();
    }
    if (kind==uint32_t(Mp2kBiosMusicTaskKind::DriverMode)) {
        if (!phase) {
            if (bus.read32(area)!=0x68736d53u) return done();
            if (((a>>16u)&15u)>12u) return Step{Kind::Unsupported};
            bus.write32(area,0x68736d54u);
            if (a&255u) bus.write8(area+5u,a&127u);
            if (a&0xf00u) {
                bus.write8(area+6u,(a>>8u)&15u);
                for (unsigned i=0;i!=12;++i) bus.write8(area+0x50u+0x40u*i,0);
            }
            if (a&0xf000u) bus.write8(area+7u,(a>>12u)&15u);
            if (a&0xb00000u) bus.write8(0x04000089u,
                (bus.read8(0x04000089u)&0x3fu)|((a>>14u)&0xc0u));
            if (a&0xf0000u) {
                mp2k_bios_vsync_off(bus,area);return call(0x170bu,a&0xf0000u,0,0,1);
            }
        }
        bus.write32(area,0x68736d53u);return done();
    }
    if (kind==uint32_t(Mp2kBiosMusicTaskKind::PlayerStart) ||
        kind==uint32_t(Mp2kBiosMusicTaskKind::PlayerStop)) {
        constexpr uint32_t magic=0x68736d53u;
        const bool start=kind==uint32_t(Mp2kBiosMusicTaskKind::PlayerStart);
        if (!phase) {
            if (bus.read32(player+0x34u)!=magic) return done();
            bus.write32(player+0x34u,magic+1u);
            if (start) {
                bus.write32(player+4u,0);bus.write32(player,a);
                bus.write32(player+0x30u,bus.read32(a+4u));
                bus.write8(player+9u,bus.read8(a+2u));
                bus.write16(player+0x1cu,150);bus.write16(player+0x20u,150);
                bus.write16(player+0x1eu,256);bus.write16(player+0x22u,0);
                bus.write16(player+0x24u,0);
            } else bus.write32(player+4u,bus.read32(player+4u)|0x80000000u);
            remaining=bus.read8(player+8u);track=bus.read32(player+0x2cu);index=0;phase=1;
        }
        if (phase==2) {
            if (start) {
                if (index<bus.read8(a)) {
                    bus.write8(track,0xc0u);bus.write32(track+0x40u,bus.read32(a+8u+4u*index));
                } else bus.write8(track,0);
            }
            ++index;--remaining;track+=0x50u;phase=1;
        }
        if (phase==1 && remaining) return call(0x23e7u,player,track,0,2);
        if (phase==1 && start && (bus.read8(a+3u)&0x80u))
            return call(0x179du,bus.read8(a+3u),0,0,3);
        bus.write32(player+0x34u,magic);return done();
    }
    return Step{Kind::Unsupported};
}
} // namespace gba

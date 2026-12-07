// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this file,
// You can obtain one at https://mozilla.org/MPL/2.0/.
// Full text: third_party/MPL-2.0.txt
//
// bios_hle.cpp — default High-Level Emulation of GBA BIOS SWI calls.
//
// See bios_hle.h for native service selection and named LLE builds. Uncovered
// services use the image-backed route only when an image is supplied. This file services a SWI by
// computing its effect directly on the recompiled register file (g_cpu) and
// guest memory (the bus_* bridge), then returning 1 so runtime_swi resumes the
// caller at LR without an SVC-mode entry or BIOS dispatch.
//
// SWI semantics are ported from mGBA's src/gba/bios.c (MPL-2.0,
// © Jeffrey Pfau) and GBATEK. See THIRD_PARTY_ATTRIBUTION.md.
//
// TIMING NOTE: the cycle cost charged per SWI is an approximation. The LLE
// (recompiled real BIOS) accrues the exact hardware cycle count as it executes;
// HLE cannot reproduce that bit-for-bit without re-deriving every stall. Where
// mGBA provides a closed-form stall (Div/Sqrt/ArcTan/LZ77) we port it; the rest
// charge a nominal cost. Cycle-exact behavior is not a requirement of the native service contract.
//
// FLOAT NOTE: the affine SWIs (BgAffineSet/ObjAffineSet) use
// host float math (matching mGBA), which can differ from the real BIOS fixed
// point in the low bits — another reason LLE stays the oracle.

#include "bios_hle.h"
#include "gba_bus.h"
#include "gba_ppu.h"
#include "gba_multiboot.h"
#include "mp2k_bios_music.h"
#include "runtime_context.h"
#include "../gba/signed_bits.h"

#include "runtime_arm.h"  // g_cpu, runtime_tick, bus_read_u*/bus_write_u*
#include "runtime_bus_bridge.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>  // div, abs

extern "C" uint32_t g_bios_cart_started;

namespace gba {
namespace {

BiosHleMode g_mode = BiosHleMode::Off;
struct SwiObservation {
    uint64_t calls = 0, catalog_native = 0, firmware_entries = 0;
    uint64_t native_firmware = 0, unavailable = 0, no_peer_errors = 0, original_firmware = 0;
};
SwiObservation g_observed[256];
struct MusicObservation {uint64_t native_entries=0,original_entries=0;};
MusicObservation g_music[0x2000]; // fixed BIOS halfword-address domain
uint64_t g_music_unavailable=0;
char g_failure[256]{};

// ── register / memory shorthands ───────────────────────────────────────────
inline uint32_t  R(int i)               { return g_cpu.R[i]; }
inline void      setR(int i, uint32_t v){ g_cpu.R[i] = v; }
inline uint32_t  rd32(uint32_t a)       { return bus_read_u32(a); }
inline uint16_t  rd16(uint32_t a)       { return bus_read_u16(a); }
inline uint8_t   rd8 (uint32_t a)       { return bus_read_u8 (a); }
inline void      wr32(uint32_t a, uint32_t v){ bus_write_u32(a, v); }
inline void      wr16(uint32_t a, uint16_t v){ bus_write_u16(a, v); }
inline void      wr8 (uint32_t a, uint8_t  v){ bus_write_u8 (a, v); }

inline int clz32(uint32_t x) { return std::countl_zero(x); }

constexpr float kPi = 3.14159265358979323846f;

// GBA SWI numbers (GBATEK).
enum : uint32_t {
    SWI_SOFT_RESET          = 0x00,
    SWI_REGISTER_RAM_RESET  = 0x01,
    SWI_HALT                = 0x02,
    SWI_STOP                = 0x03,
    SWI_INTR_WAIT           = 0x04,
    SWI_VBLANK_INTR_WAIT    = 0x05,
    SWI_DIV                 = 0x06,
    SWI_DIV_ARM             = 0x07,
    SWI_SQRT                = 0x08,
    SWI_ARCTAN              = 0x09,
    SWI_ARCTAN2             = 0x0A,
    SWI_CPU_SET             = 0x0B,
    SWI_CPU_FAST_SET        = 0x0C,
    SWI_GET_BIOS_CHECKSUM   = 0x0D,
    SWI_BG_AFFINE_SET       = 0x0E,
    SWI_OBJ_AFFINE_SET      = 0x0F,
    SWI_BIT_UNPACK          = 0x10,
    SWI_LZ77_UNCOMP_WRAM    = 0x11,
    SWI_LZ77_UNCOMP_VRAM    = 0x12,
    SWI_HUFFMAN_UNCOMP      = 0x13,
    SWI_RL_UNCOMP_WRAM      = 0x14,
    SWI_RL_UNCOMP_VRAM      = 0x15,
    SWI_DIFF_8BIT_UNFILTER_WRAM = 0x16,
    SWI_DIFF_8BIT_UNFILTER_VRAM = 0x17,
    SWI_DIFF_16BIT_UNFILTER = 0x18,
    SWI_SOUND_BIAS          = 0x19,
    SWI_MIDI_KEY_2_FREQ     = 0x1F,
    SWI_HARD_RESET         = 0x26,
    SWI_MULTI_BOOT         = 0x25,
    SWI_CUSTOM_HALT        = 0x27,
};

constexpr uint32_t GBA_BIOS_CHECKSUM = 0xBAAE187Fu;
constexpr uint32_t SIZE_BIOS         = 0x4000u;
constexpr uint32_t REG_SOUNDBIAS     = 0x04000088u;

// ── arithmetic SWIs ─────────────────────────────────────────────────────────

int _mulWait(int32_t r) {
    if ((r & 0xFFFFFF00) == 0xFFFFFF00 || !(r & 0xFFFFFF00)) return 1;
    if ((r & 0xFFFF0000) == 0xFFFF0000 || !(r & 0xFFFF0000)) return 2;
    if ((r & 0xFF000000) == 0xFF000000 || !(r & 0xFF000000)) return 3;
    return 4;
}

// Div (num,denom) → r0=quot, r1=rem, r3=abs(quot). Returns the cycle stall.
uint32_t do_div(int32_t num, int32_t denom) {
    if (denom == 0) {
        setR(0, (num < 0) ? 0xFFFFFFFFu : 1u);
        setR(1, static_cast<uint32_t>(num));
        setR(3, 1u);
    } else if (denom == -1 && num == INT32_MIN) {
        setR(0, static_cast<uint32_t>(INT32_MIN));
        setR(1, 0u);
        setR(3, static_cast<uint32_t>(INT32_MIN));
    } else {
        div_t res = div(num, denom);
        setR(0, static_cast<uint32_t>(res.quot));
        setR(1, static_cast<uint32_t>(res.rem));
        const uint32_t quotient = static_cast<uint32_t>(res.quot);
        setR(3, res.quot < 0 ? 0u - quotient : quotient);
    }
    int loops = clz32(static_cast<uint32_t>(denom)) - clz32(static_cast<uint32_t>(num));
    if (loops < 1) loops = 1;
    return 4u + 13u * static_cast<uint32_t>(loops) + 7u;
}

// The BIOS polynomial uses ARM register-sized products/shifts. Express the
// wrapping bits explicitly, including negative coordinates, rather than
// relying on signed overflow or left-shifting a negative C++ value.
int32_t mul32(int32_t a, int32_t b) {
    return signed_bits<int32_t>(uint32_t(a) * uint32_t(b));
}
int32_t neg32(int32_t value) {
    return signed_bits<int32_t>(0u - uint32_t(value));
}
int32_t ratio14(int32_t numerator, int32_t denominator) {
    const int32_t scaled = signed_bits<int32_t>(uint32_t(numerator) << 14);
    if (scaled == INT32_MIN && denominator == -1) return INT32_MIN;
    return scaled / denominator;
}

int16_t _ArcTan(int32_t i, int32_t* r1, int32_t* r3, uint32_t* cycles) {
    uint32_t c = 37;
    const int32_t square = mul32(i, i);
    c += _mulWait(square);
    int32_t a = -(square >> 14);
    c += _mulWait(mul32(0xA9, a));
    int32_t b = (mul32(0xA9, a) >> 14) + 0x390;
    c += _mulWait(mul32(b, a)); b = (mul32(b, a) >> 14) + 0x91C;
    c += _mulWait(mul32(b, a)); b = (mul32(b, a) >> 14) + 0xFB6;
    c += _mulWait(mul32(b, a)); b = (mul32(b, a) >> 14) + 0x16AA;
    c += _mulWait(mul32(b, a)); b = (mul32(b, a) >> 14) + 0x2081;
    c += _mulWait(mul32(b, a)); b = (mul32(b, a) >> 14) + 0x3651;
    c += _mulWait(mul32(b, a)); b = (mul32(b, a) >> 14) + 0xA2F9;
    if (r1) *r1 = a;
    if (r3) *r3 = b;
    *cycles = c;
    return static_cast<int16_t>(mul32(i, b) >> 16);
}

int32_t _ArcTan2(int32_t x, int32_t y, int32_t* r1, uint32_t* cycles) {
    // BIOS returns the entire register, including 0x10000 when a small
    // negative angle rounds to zero before the final quadrant addition.
    if (!y) { *cycles = 11; return x >= 0 ? 0 : 0x8000; }
    if (!x) { *cycles = 11; return y >= 0 ? 0x4000 : 0xC000; }
    if (y >= 0) {
        if (x >= 0) {
            if (x >= y) return _ArcTan(ratio14(y, x), r1, nullptr, cycles);
        } else if (neg32(x) >= y) {
            return _ArcTan(ratio14(y, x), r1, nullptr, cycles) + 0x8000;
        }
        return 0x4000 - _ArcTan(ratio14(x, y), r1, nullptr, cycles);
    } else {
        if (x <= 0) {
            if (neg32(x) > neg32(y)) return _ArcTan(ratio14(y, x), r1, nullptr, cycles) + 0x8000;
        } else if (x >= neg32(y)) {
            return _ArcTan(ratio14(y, x), r1, nullptr, cycles) + 0x10000;
        }
        return 0xC000 - _ArcTan(ratio14(x, y), r1, nullptr, cycles);
    }
}

int32_t _Sqrt(uint32_t x, uint32_t* cycles) {
    if (!x) { *cycles = 53; return 0; }
    int32_t c = 15;
    uint32_t upper = x, bound = 1, lower;
    while (bound < upper) { upper >>= 1; bound <<= 1; c += 6; }
    while (true) {
        c += 6;
        upper = x;
        uint32_t accum = 0;
        lower = bound;
        while (true) {
            c += 5;
            uint32_t oldLower = lower;
            if (lower <= upper >> 1) lower <<= 1;
            if (oldLower >= upper >> 1) break;
        }
        while (true) {
            c += 8;
            accum <<= 1;
            if (upper >= lower) { ++accum; upper -= lower; }
            if (lower == bound) break;
            lower >>= 1;
        }
        uint32_t oldBound = bound;
        bound += accum;
        bound >>= 1;
        if (bound >= oldBound) { bound = oldBound; break; }
    }
    *cycles = static_cast<uint32_t>(c);
    return static_cast<int32_t>(bound);
}

// ── memory-copy SWIs ────────────────────────────────────────────────────────

void do_cpu_set() {
    uint32_t src = R(0), dst = R(1), ctrl = R(2);
    uint32_t count = ctrl & 0x1FFFFFu;
    bool fixed = (ctrl >> 24) & 1u;
    bool w32   = (ctrl >> 26) & 1u;
    if (w32) {
        for (uint32_t i = 0; i < count; ++i) {
            wr32(dst, rd32(src));
            dst += 4; if (!fixed) src += 4;
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            wr16(dst, rd16(src));
            dst += 2; if (!fixed) src += 2;
        }
    }
}

bool do_cpu_fast_set() {
    uint32_t src = R(0), dst = R(1), ctrl = R(2);
    // LDM/STM alignment and writeback are part of the BIOS caller contract.
    // Keep unaligned requests on the maintained BIOS route before any effect.
    if ((src | dst) & 3u) return false;
    const uint32_t count = ctrl & 0x1FFFFFu;
    if (!count) return true;
    const bool fixed = (ctrl >> 24) & 1u;
    uint32_t words[8];
    if (fixed) {
        const uint32_t value = rd32(src);
        for (auto& word : words) word = value;
    }
    // The BIOS rounds a final partial request up to a complete eight-word
    // group. Load the whole group before storing it: a word-at-a-time copy
    // incorrectly propagates forward overlap within the group.
    for (uint32_t i = 0; i < count; i += 8) {
        if (!fixed) {
            for (unsigned j = 0; j < 8; ++j) words[j] = rd32(src + j * 4u);
            src += 32;
        }
        for (unsigned j = 0; j < 8; ++j) wr32(dst + j * 4u, words[j]);
        dst += 32;
    }
    // The original-BIOS caller exposes the second word of the final block
    // in r3, while r2 and the other saved registers retain their input values.
    setR(0, src); setR(1, dst); setR(3, words[1]);
    return true;
}

// ── affine SWIs (float, matches mGBA) ───────────────────────────────────────

void do_bg_affine_set() {
    uint32_t off = R(0), dest = R(1);
    int32_t i = static_cast<int32_t>(R(2));
    while (i-- > 0) {
        float ox = static_cast<int32_t>(rd32(off))      / 256.f;
        float oy = static_cast<int32_t>(rd32(off + 4))  / 256.f;
        float cx = static_cast<int16_t>(rd16(off + 8));
        float cy = static_cast<int16_t>(rd16(off + 10));
        float sx = static_cast<int16_t>(rd16(off + 12)) / 256.f;
        float sy = static_cast<int16_t>(rd16(off + 14)) / 256.f;
        float theta = (rd16(off + 16) >> 8) / 128.f * kPi;
        off += 20;
        float a, b, c, d;
        a = d = cosf(theta);
        b = c = sinf(theta);
        a *= sx; b *= -sx; c *= sy; d *= sy;
        float rx = ox - (a * cx + b * cy);
        float ry = oy - (c * cx + d * cy);
        wr16(dest,      static_cast<uint16_t>(static_cast<int32_t>(a * 256.f)));
        wr16(dest + 2,  static_cast<uint16_t>(static_cast<int32_t>(b * 256.f)));
        wr16(dest + 4,  static_cast<uint16_t>(static_cast<int32_t>(c * 256.f)));
        wr16(dest + 6,  static_cast<uint16_t>(static_cast<int32_t>(d * 256.f)));
        wr32(dest + 8,  static_cast<uint32_t>(static_cast<int32_t>(rx * 256.f)));
        wr32(dest + 12, static_cast<uint32_t>(static_cast<int32_t>(ry * 256.f)));
        dest += 16;
    }
}

void do_obj_affine_set() {
    uint32_t off = R(0), dest = R(1);
    int32_t i = static_cast<int32_t>(R(2));
    int32_t diff = static_cast<int32_t>(R(3));
    while (i-- > 0) {
        float sx = static_cast<int16_t>(rd16(off))     / 256.f;
        float sy = static_cast<int16_t>(rd16(off + 2)) / 256.f;
        float theta = (rd16(off + 4) >> 8) / 128.f * kPi;
        off += 8;
        float a, b, c, d;
        a = d = cosf(theta);
        b = c = sinf(theta);
        a *= sx; b *= -sx; c *= sy; d *= sy;
        wr16(dest,            static_cast<uint16_t>(static_cast<int32_t>(a * 256.f)));
        wr16(dest + diff,     static_cast<uint16_t>(static_cast<int32_t>(b * 256.f)));
        wr16(dest + diff * 2, static_cast<uint16_t>(static_cast<int32_t>(c * 256.f)));
        wr16(dest + diff * 3, static_cast<uint16_t>(static_cast<int32_t>(d * 256.f)));
        dest += diff * 4;
    }
}

// ── decompression SWIs ──────────────────────────────────────────────────────

uint32_t do_unLz77(int width) {
    uint32_t source = R(0), dest = R(1);
    uint32_t cycles = 20;
    int remaining = (rd32(source) & 0xFFFFFF00u) >> 8;
    int blockheader = 0;
    source += 4;
    int blocksRemaining = 0;
    uint32_t disp; int bytes, byte; int halfword = 0;
    while (remaining > 0) {
        cycles += 14;
        if (blocksRemaining) {
            cycles += 18;
            if (blockheader & 0x80) {
                int block = rd8(source + 1) | (rd8(source) << 8);
                source += 2;
                disp = dest - (block & 0x0FFF) - 1;
                bytes = (block >> 12) + 3;
                while (bytes--) {
                    cycles += 10;
                    if (remaining) --remaining;  // else improperly-compressed (overrun on HW)
                    if (width == 2) {
                        byte = static_cast<int16_t>(rd16(disp & ~1u));
                        byte >>= (disp & 1) * 8;
                        if (dest & 1) { halfword |= byte << 8; wr16(dest ^ 1, static_cast<uint16_t>(halfword)); }
                        else          { halfword = byte & 0xFF; }
                        cycles += 4;
                    } else {
                        byte = rd8(disp);
                        wr8(dest, static_cast<uint8_t>(byte));
                    }
                    ++disp; ++dest;
                }
            } else {
                byte = rd8(source); ++source;
                if (width == 2) {
                    if (dest & 1) { halfword |= byte << 8; wr16(dest ^ 1, static_cast<uint16_t>(halfword)); }
                    else          { halfword = byte; }
                } else {
                    wr8(dest, static_cast<uint8_t>(byte));
                }
                ++dest; --remaining;
            }
            blockheader <<= 1;
            --blocksRemaining;
        } else {
            blockheader = rd8(source); ++source;
            blocksRemaining = 8;
        }
    }
    setR(0, source); setR(1, dest); setR(3, 0);
    return cycles;
}

void do_unHuffman() {
    uint32_t source = R(0) & 0xFFFFFFFCu, dest = R(1);
    uint32_t header = rd32(source);
    int remaining = header >> 8;
    unsigned bits = header & 0xF;
    if (bits == 0) bits = 8;
    if ((32 % bits) || bits == 1) return;  // unimplemented unaligned Huffman
    int treesize = (rd8(source + 4) << 1) + 1;
    int block = 0;
    uint32_t treeBase = source + 5;
    source += 5 + treesize;
    uint32_t nPointer = treeBase;
    uint8_t node; int bitsSeen = 0;
    node = rd8(nPointer);
    while (remaining > 0) {
        uint32_t bitstream = rd32(source);
        source += 4;
        for (int bitsRemaining = 32; bitsRemaining > 0 && remaining > 0;
             --bitsRemaining, bitstream <<= 1) {
            uint32_t next = (nPointer & ~1u) + (node & 0x3F) * 2 + 2;  // Offset = bits[5:0]
            int readBits;
            if (bitstream & 0x80000000u) {
                if (node & 0x40) { readBits = rd8(next + 1); }        // RTerm = bit 6
                else { nPointer = next + 1; node = rd8(nPointer); continue; }
            } else {
                if (node & 0x80) { readBits = rd8(next); }            // LTerm = bit 7
                else { nPointer = next; node = rd8(nPointer); continue; }
            }
            block |= (readBits & ((1 << bits) - 1)) << bitsSeen;
            bitsSeen += bits;
            nPointer = treeBase; node = rd8(nPointer);
            if (bitsSeen == 32) {
                bitsSeen = 0; wr32(dest, block); dest += 4; remaining -= 4; block = 0;
            }
        }
    }
    setR(0, source); setR(1, dest);
}

void do_unRl(int width) {
    uint32_t source = R(0);
    int remaining = (rd32(source & 0xFFFFFFFCu) & 0xFFFFFF00u) >> 8;
    int padding = (4 - remaining) & 0x3;
    source += 4;
    uint32_t dest = R(1);
    int halfword = 0;
    while (remaining > 0) {
        int blockheader = rd8(source); ++source;
        if (blockheader & 0x80) {
            blockheader &= 0x7F; blockheader += 3;
            int block = rd8(source); ++source;
            while (blockheader-- && remaining) {
                --remaining;
                if (width == 2) {
                    if (dest & 1) { halfword |= block << 8; wr16(dest ^ 1, static_cast<uint16_t>(halfword)); }
                    else          { halfword = block; }
                } else { wr8(dest, static_cast<uint8_t>(block)); }
                ++dest;
            }
        } else {
            blockheader++;
            while (blockheader-- && remaining) {
                --remaining;
                int byte = rd8(source); ++source;
                if (width == 2) {
                    if (dest & 1) { halfword |= byte << 8; wr16(dest ^ 1, static_cast<uint16_t>(halfword)); }
                    else          { halfword = byte; }
                } else { wr8(dest, static_cast<uint8_t>(byte)); }
                ++dest;
            }
        }
    }
    if (width == 2) {
        if (dest & 1) { --padding; ++dest; }
        for (; padding > 0; padding -= 2, dest += 2) wr16(dest, 0);
    } else {
        while (padding--) { wr8(dest, 0); ++dest; }
    }
    setR(0, source); setR(1, dest);
}

void do_unFilter(int inwidth, int outwidth) {
    uint32_t source = R(0) & 0xFFFFFFFCu, dest = R(1);
    uint32_t header = rd32(source);
    int remaining = header >> 8;
    uint16_t halfword = 0, old = 0;
    source += 4;
    while (remaining > 0) {
        uint16_t nw = (inwidth == 1) ? rd8(source) : rd16(source);
        nw += old;
        if (outwidth > inwidth) {
            halfword >>= 8; halfword |= (nw << 8);
            if (source & 1) { wr16(dest, halfword); dest += outwidth; remaining -= outwidth; }
        } else if (outwidth == 1) {
            wr8(dest, static_cast<uint8_t>(nw)); dest += outwidth; remaining -= outwidth;
        } else {
            wr16(dest, nw); dest += outwidth; remaining -= outwidth;
        }
        old = nw;
        source += inwidth;
    }
    setR(0, source); setR(1, dest);
}

void do_unBitPack() {
    uint32_t source = R(0), dest = R(1), info = R(2);
    unsigned sourceLen   = rd16(info);
    unsigned sourceWidth = rd8(info + 2);
    unsigned destWidth   = rd8(info + 3);
    switch (sourceWidth) { case 1: case 2: case 4: case 8: break; default: return; }
    switch (destWidth)   { case 1: case 2: case 4: case 8: case 16: case 32: break; default: return; }
    uint32_t bias = rd32(info + 4);
    uint8_t in = 0; uint32_t out = 0;
    int bitsRemaining = 0, bitsEaten = 0;
    while (sourceLen > 0 || bitsRemaining) {
        if (!bitsRemaining) { in = rd8(source); bitsRemaining = 8; ++source; --sourceLen; }
        unsigned scaled = in & ((1u << sourceWidth) - 1);
        in >>= sourceWidth;
        if (scaled || (bias & 0x80000000u)) scaled += bias & 0x7FFFFFFFu;
        bitsRemaining -= sourceWidth;
        out |= scaled << bitsEaten;
        bitsEaten += destWidth;
        if (bitsEaten == 32) { wr32(dest, out); bitsEaten = 0; out = 0; dest += 4; }
    }
    setR(0, source); setR(1, dest);
}

void do_midi_key_2_freq() {
    setR(0,mp2k_bios_note_frequency(bios_music_memory(*gbarecomp::active_bus()),R(0),R(1),R(2)));
}

// ── dispatcher ──────────────────────────────────────────────────────────────
// Returns 1 (serviced in HLE) or 0 (fall through to the recompiled LLE BIOS).
// The default of any un-cased SWI is 0, so LLE handles everything HLE omits
// for unsupported input shapes. Stateful sleep
// and wait services use the existing native firmware entry hook.
int dispatch_math(uint32_t swi) {
    uint32_t cost = 0;
    switch (swi) {
    case SWI_DIV:              cost = do_div(static_cast<int32_t>(R(0)), static_cast<int32_t>(R(1))); break;
    case SWI_DIV_ARM:          cost = do_div(static_cast<int32_t>(R(1)), static_cast<int32_t>(R(0))); break;
    case SWI_ARCTAN2: {
        uint32_t c; int32_t r1 = static_cast<int32_t>(R(1));
        int32_t v = _ArcTan2(static_cast<int32_t>(R(0)), static_cast<int32_t>(R(1)), &r1, &c);
        setR(0, static_cast<uint32_t>(v)); setR(1, static_cast<uint32_t>(r1));
        setR(3, 0x170u); cost = c; break;
    }
    default:
        return 0;
    }
    runtime_tick(cost);
    return 1;
}

// BIOS SoundDriver DMA/ring services. They publish through ordinary bus
// writes so RAM observers, DMA start edges and snapshots see the same live
// sound area; no shadow audio state or retained host pointers are involved.
constexpr uint32_t kSoundAreaPointer = 0x03007ff0u;
constexpr uint32_t kSoundAreaMagic = 0x68736d53u;
constexpr uint32_t kSoundDma1Control = 0x040000c6u;
constexpr uint32_t kSoundDma2Control = 0x040000d2u;

void sound_dma_enable() {
    wr16(kSoundDma1Control, 0xb600u);
    wr16(kSoundDma2Control, 0xb600u);
}

void do_sound_driver_vsync() {
    const uint32_t area = rd32(kSoundAreaPointer);
    if (rd32(area) != kSoundAreaMagic) return;
    const int remaining = int(rd8(area + 4u)) - 1;
    wr8(area + 4u, static_cast<uint8_t>(remaining));
    if (remaining > 0) return;
    wr8(area + 4u, rd8(area + 11u));
    // Disable first: enabling an already enabled DMA does not reload its
    // internal source address. The restart edge returns both FIFO streams to
    // their programmed PCM-ring sources.
    wr16(kSoundDma1Control, 0);
    wr16(kSoundDma2Control, 0);
    sound_dma_enable();
}

void do_sound_driver_vsync_off() {
    mp2k_bios_vsync_off(bios_music_memory(*gbarecomp::active_bus()),rd32(kSoundAreaPointer));
}

void do_register_ram_reset();
void do_soft_reset();
void do_hard_reset();

int dispatch(uint32_t swi) {
    if (dispatch_math(swi)) return 1;
    uint32_t cost = 45;  // nominal SWI overhead for the non-stall cases
    switch (swi) {
    case SWI_SOFT_RESET:       do_soft_reset(); return 1;
    case SWI_REGISTER_RAM_RESET: do_register_ram_reset(); return 1;
    case SWI_HARD_RESET:       do_hard_reset(); return 1;
    case SWI_MULTI_BOOT:
        // No serial endpoint means there can be no receiving machine. Return
        // the documented failed status; do not invent a completed transfer.
        // Connected transfers enter the resumable native firmware adapter.
        if (gbarecomp::active_bus()->io().serial_device()) return 0;
        setR(0, 1u);
        ++g_observed[SWI_MULTI_BOOT].no_peer_errors;
        break;
    case SWI_SQRT: {
        uint32_t c; setR(0, static_cast<uint32_t>(_Sqrt(R(0), &c))); cost = c; break;
    }
    case SWI_ARCTAN: {
        uint32_t c; int32_t r1, r3;
        int16_t v = _ArcTan(static_cast<int32_t>(R(0)), &r1, &r3, &c);
        setR(0, static_cast<uint32_t>(static_cast<int32_t>(v)));
        setR(1, static_cast<uint32_t>(r1)); setR(3, static_cast<uint32_t>(r3)); cost = c; break;
    }
    case SWI_GET_BIOS_CHECKSUM:
        setR(0, GBA_BIOS_CHECKSUM); setR(1, 1u); setR(3, SIZE_BIOS); break;
    case SWI_CPU_SET:          do_cpu_set(); cost = 10 + (R(2) & 0x1FFFFF) * 2; break;
    case SWI_CPU_FAST_SET:
        if (!do_cpu_fast_set()) return 0;
        cost = 10 + (((R(2) & 0x1FFFFF) + 7u) & ~7u) * 2;
        break;
    case SWI_BG_AFFINE_SET:    do_bg_affine_set(); cost = 10 + R(2) * 60; break;
    case SWI_OBJ_AFFINE_SET:   do_obj_affine_set(); cost = 10 + R(2) * 40; break;
    case SWI_BIT_UNPACK:       do_unBitPack(); break;
    case SWI_LZ77_UNCOMP_WRAM: cost = do_unLz77(1); break;
    case SWI_LZ77_UNCOMP_VRAM: cost = do_unLz77(2); break;
    case SWI_HUFFMAN_UNCOMP:   do_unHuffman(); break;
    case SWI_RL_UNCOMP_WRAM:   do_unRl(1); break;
    case SWI_RL_UNCOMP_VRAM:   do_unRl(2); break;
    case SWI_DIFF_8BIT_UNFILTER_WRAM: do_unFilter(1, 1); break;
    case SWI_DIFF_8BIT_UNFILTER_VRAM: do_unFilter(1, 2); break;
    case SWI_DIFF_16BIT_UNFILTER:     do_unFilter(2, 2); break;
    case 0x20: mp2k_bios_player_open(bios_music_memory(*gbarecomp::active_bus()),R(0),R(1),signed_bits<int32_t>(R(2)));cost=45;break;
    case 0x23: mp2k_bios_player_continue(bios_music_memory(*gbarecomp::active_bus()),R(0));cost=24;break;
    case 0x24: mp2k_bios_player_fade_out(bios_music_memory(*gbarecomp::active_bus()),R(0),uint16_t(R(1)));cost=32;break;
    case 0x2a:
        for (unsigned i=0;i!=36;++i) wr32(R(0)+4u*i,mp2k_bios_music_entry(i));
        setR(0,R(0)+144u);setR(1,0);setR(3,mp2k_bios_music_entry(35));cost=180;break;
    case 0x1d: do_sound_driver_vsync(); cost = 45; break;
    case 0x28: do_sound_driver_vsync_off(); cost = 45 + 0xc60u / 2u; break;
    case 0x29: sound_dma_enable(); cost = 45; break;
    case SWI_SOUND_BIAS:
        wr16(REG_SOUNDBIAS, static_cast<uint16_t>((rd16(REG_SOUNDBIAS) & 0xfc00u) |
                                               (R(0) ? 0x200u : 0u)));
        break;
    case SWI_MIDI_KEY_2_FREQ:  do_midi_key_2_freq(); break;
    default:
        return 0;  // fall through to the recompiled LLE BIOS
    }
    runtime_tick(cost);
    return 1;
}

void do_register_ram_reset() {
    const uint32_t flags = R(0);
    // GBATEK RegisterRamReset; mGBA src/gba/bios.c. Keep the BIOS stack
    // area intact, and use bus writes so device state and observers see reset.
    auto clear = [](uint32_t begin, uint32_t end) {
        for (uint32_t address = begin; address < end; address += 4)
            wr32(address, 0);
    };
    wr16(0x04000000u, 0x0080u); // forced blank, even with no reset flags
    wr16(0x04000120u, 0);       // BIOS also clears SIODATA32's low half
    if (flags & 0x01u) clear(0x02000000u, 0x02040000u);
    if (flags & 0x02u) clear(0x03000000u, 0x03007e00u);
    if (flags & 0x04u) clear(0x05000000u, 0x05000400u);
    if (flags & 0x08u) clear(0x06000000u, 0x06018000u);
    if (flags & 0x10u) clear(0x07000000u, 0x07000400u);
    if (flags & 0x20u) {
        wr16(0x04000128u, 0);
        wr16(0x04000134u, 0x8000u);
        wr16(0x0400012au, 0);
        wr16(0x04000140u, 0);
        wr32(0x04000150u, 0);
        wr32(0x04000154u, 0);
    }
    if (flags & 0x40u) {
        for (uint32_t address = 0x04000060u; address <= 0x04000084u; address += 2)
            wr16(address, 0);
        wr16(REG_SOUNDBIAS, 0x0200u);
        // Wave RAM has two banks; select each while clearing it.
        wr16(0x04000070u, 0x0040u);
        clear(0x04000090u, 0x040000a0u);
        wr16(0x04000070u, 0);
        clear(0x04000090u, 0x040000a0u);
    }
    if (flags & 0x80u) {
        for (uint32_t address = 0x04000004u; address < 0x04000060u; address += 2)
            wr16(address, 0);
        wr16(0x04000020u, 0x0100u);
        wr16(0x04000026u, 0x0100u);
        wr16(0x04000030u, 0x0100u);
        wr16(0x04000036u, 0x0100u);
        clear(0x040000b0u, 0x040000e0u);
        clear(0x04000100u, 0x04000110u);
        wr16(0x04000200u, 0);
        wr16(0x04000202u, 0xffffu);
        wr16(0x04000204u, 0);
        wr16(0x04000208u, 0);
    }
    runtime_tick(45);
}

void do_soft_reset() {
    // GBATEK SoftReset: read the boot flag before clearing the reserved stack
    // area, initialize the three BIOS banks, and branch rather than returning
    // to the SWI caller. Generated SWIs tail-dispatch; the changed PC unwinds
    // callers through their existing guest-return checks.
    const uint32_t entry = rd8(0x03007ffau) ? 0x02000000u : 0x08000000u;
    runtime_msr_cpsr(0xdfu, 9); // System, IRQ/FIQ masked during reset
    for (uint32_t address = 0x03007e00u; address < 0x03008000u; address += 4)
        wr32(address, 0);
    for (unsigned i = 0; i < 13; ++i) setR(i, 0);
    for (unsigned i = 0; i < 5; ++i) g_cpu.r8_12_user[i] = 0;
    g_cpu.banked_sp[ARM_BANK_SUPERVISOR] = 0x03007fe0u;
    g_cpu.banked_sp[ARM_BANK_IRQ] = 0x03007fa0u;
    g_cpu.banked_sp[ARM_BANK_USER] = 0x03007f00u;
    g_cpu.banked_lr[ARM_BANK_SUPERVISOR] = g_cpu.banked_lr[ARM_BANK_IRQ] = 0;
    g_cpu.banked_spsr[ARM_BANK_SUPERVISOR] = g_cpu.banked_spsr[ARM_BANK_IRQ] = 0;
    g_cpu.banked_lr[ARM_BANK_USER] = entry;
    setR(13, 0x03007f00u);
    setR(14, entry);
    runtime_tick(45);
    g_cpu.cpsr = 0x1fu;
    setR(15, entry);
    gbarecomp::runtime_reset_guest_continuations();
    g_bios_cart_started = 1;
    gbarecomp::active_bus()->latch_bios_prefetch(0xdcu, false);
    std::fprintf(stderr, "[GBA-PATH-AUDIT] phase=soft-reset service=native target=0x%08X\n", entry);
}

void do_hard_reset() {
    // Restart through the same CPU and cartridge handoff as a fresh native
    // launch. Volatile RAM/devices reset; cartridge battery storage stays owned
    // by the bus and is not erased or replaced.
    gbarecomp::active_bus()->io().clear_halt();
    setR(0, 0xffu);
    do_register_ram_reset();
    for (uint32_t address = 0x03007e00u; address < 0x03008000u; address += 4)
        wr32(address, 0);
    runtime_mmio_catch_up();
    auto* bus = gbarecomp::active_bus();
    bus->io().reset_for_cartridge();
    bus->audio().reset();
    bus->matrix().reset_for_cartridge();
    if (auto* ppu = gbarecomp::active_ppu()) ppu->reset_for_cartridge();
    gbarecomp::RuntimeTimingContext retained_time;
    gbarecomp::runtime_capture_timing_context(retained_time);
    runtime_reset_cpu();
    // CPU reset also clears the legacy diagnostic cycle clock. A running
    // linked machine must retain its shared timeline and frame sequence.
    gbarecomp::runtime_restore_timing_context(retained_time);
    gbarecomp::runtime_reset_guest_continuations();
    if (bus->download_boot()) {
        g_bios_cart_started = 0;
        setR(15, GbaMultibootReceiver::kResumePc);
    } else if (bus->native_bios()) {
        bios_hle_boot_skip(0x08000000u);
        g_bios_cart_started = 1;
        bus->latch_bios_prefetch(0xdcu, false);
    } else {
        // With a supplied image, retain HardReset's original intro behavior.
        // The native service has reset the machine; image-backed intro code
        // remains visibly accounted as firmware execution until cart handoff.
        g_bios_cart_started = 0;
    }
    runtime_resync_horizon();
    runtime_tick(45);
}

int dispatch_native(uint32_t swi) {
    // These services already have a native, suspension-safe firmware entry
    // hook. Let SWI enter SVC so that hook preserves its guest stack/IRQ ABI;
    // no firmware image is needed to execute it.
    if ((swi == SWI_MULTI_BOOT && gbarecomp::active_bus()->io().serial_device()) ||
        (swi == 0x1bu && ((R(0) >> 16) & 15u) <= 12u) || swi == 0x1au || swi == 0x21u || swi == 0x22u || swi == 0x1eu || swi == 0x1cu || swi == SWI_HALT || swi == SWI_STOP || swi == SWI_INTR_WAIT || swi == SWI_VBLANK_INTR_WAIT ||
        (swi == SWI_CUSTOM_HALT && ((R(2) & 0xffu) == 0 || (R(2) & 0xffu) == 0x80u)))
        return 0;
    if (!dispatch(swi)) {
        // Never execute image-backed firmware against protected/open-bus data.
        // Report an uncovered dynamic request through ordinary cleanup rather
        // than executing image-backed firmware or inventing success.
        std::snprintf(g_failure, sizeof(g_failure),
            "BIOS service 0x%02X is unavailable without a BIOS file. "
            "Select a BIOS in Settings before using this feature.", swi);
        std::fprintf(stderr, "[GBA-BIOS-ERROR] %s\n", g_failure);
        gbarecomp::runtime_request_stop();
        return -1;
    }
    if (swi == SWI_SOFT_RESET || swi == SWI_HARD_RESET) return 1;
    gbarecomp::active_bus()->latch_bios_prefetch(0x188u, false);
    return 1;
}

int record_result(uint32_t swi, int result) {
    auto& observed = g_observed[swi & 0xffu];
    ++observed.calls;
    if (result > 0) ++observed.catalog_native;
    else if (result < 0) ++observed.unavailable;
    else ++observed.firmware_entries;
    return result;
}
int dispatch_recorded(uint32_t swi) { return record_result(swi, dispatch(swi)); }
int dispatch_native_recorded(uint32_t swi) { return record_result(swi, dispatch_native(swi)); }

}  // namespace

void bios_hle_set_mode(BiosHleMode mode) {
    g_mode = mode;
    g_failure[0] = '\0';
    switch (mode) {
    case BiosHleMode::Off:
        g_bios_hle_hook = nullptr;
        break;
    case BiosHleMode::On: g_bios_hle_hook = &dispatch_recorded; break;
    case BiosHleMode::Native: g_bios_hle_hook = &dispatch_native_recorded; break;
    }
}

bool bios_hle_build_default() {
#if defined(GBARECOMP_BIOS_LLE)
    return false;
#else
    return true;
#endif
}

int (*bios_hle_swi_hook(BiosHleMode mode))(uint32_t) {
    switch (mode) {
    case BiosHleMode::On: return &dispatch_recorded;
    case BiosHleMode::Native: return &dispatch_native_recorded;
    default: return nullptr;
    }
}

void bios_hle_note_firmware_service(uint32_t swi) {
    ++g_observed[swi & 0xffu].native_firmware;
}

void bios_hle_note_firmware_fallback(uint32_t swi) {
    ++g_observed[swi & 0xffu].original_firmware;
}

void bios_hle_fail_service(uint32_t swi, const char* reason) {
    ++g_observed[swi & 0xffu].unavailable;
    std::snprintf(g_failure, sizeof(g_failure), "BIOS service 0x%02X: %s.", swi, reason);
    std::fprintf(stderr, "[GBA-BIOS-ERROR] %s\n", g_failure);
    gbarecomp::runtime_request_stop();
}

void bios_hle_note_music_function(uint32_t pc,bool native) {
    if (pc>=0x4000u) return;
    auto& count=g_music[(pc&~1u)/2u];
    if (native) ++count.native_entries;else ++count.original_entries;
}
void bios_hle_fail_music(const char* reason) {
    ++g_music_unavailable;
    std::snprintf(g_failure,sizeof(g_failure),"BIOS sound: %s.",reason);
    std::fprintf(stderr,"[GBA-BIOS-MUSIC-ERROR] %s pc=0x%08X\n",g_failure,g_cpu.R[15]);
    gbarecomp::runtime_request_stop();
}

const char* bios_hle_failure() { return g_failure[0] ? g_failure : nullptr; }

void bios_hle_report(std::FILE* output) {
    for (uint32_t swi = 0; swi != 256; ++swi) {
        const auto& observed = g_observed[swi];
        if (!observed.calls) continue;
        std::fprintf(output,
            "[GBA-BIOS-CALL] swi=0x%02X calls=%llu catalog_native=%llu "
            "firmware_entries=%llu native_firmware=%llu unavailable=%llu no_peer_errors=%llu "
            "original_firmware_entries=%llu scope=cartridge-host-session\n", swi,
            static_cast<unsigned long long>(observed.calls),
            static_cast<unsigned long long>(observed.catalog_native),
            static_cast<unsigned long long>(observed.firmware_entries),
            static_cast<unsigned long long>(observed.native_firmware),
            static_cast<unsigned long long>(observed.unavailable),
            static_cast<unsigned long long>(observed.no_peer_errors),
            static_cast<unsigned long long>(observed.original_firmware));
    }
    std::fprintf(output,"[GBA-BIOS-FIRMWARE] original_runtime_dispatches=%llu "
        "boot_intro_dispatches=%llu scope=physical-host-session\n",
        static_cast<unsigned long long>(gbarecomp::runtime_original_bios_dispatches(true)),
        static_cast<unsigned long long>(gbarecomp::runtime_original_bios_dispatches(false)));
    uint64_t native_music=0,original_music=0;
    for (uint32_t i=0;i!=0x2000u;++i) {
        native_music+=g_music[i].native_entries;original_music+=g_music[i].original_entries;
        if (g_music[i].native_entries || g_music[i].original_entries)
            std::fprintf(output,"[GBA-BIOS-MUSIC-FUNCTION] pc=0x%04X native_entries=%llu original_entries=%llu\n",i*2u,
                static_cast<unsigned long long>(g_music[i].native_entries),
                static_cast<unsigned long long>(g_music[i].original_entries));
    }
    if (native_music || original_music || g_music_unavailable)
        std::fprintf(output,"[GBA-BIOS-MUSIC] native_function_entries=%llu "
            "original_function_entries=%llu unavailable=%llu scope=physical-host-session\n",
            static_cast<unsigned long long>(native_music),
            static_cast<unsigned long long>(original_music),
            static_cast<unsigned long long>(g_music_unavailable));
}

void bios_hle_boot_skip(uint32_t cart_entry) {
    // Synthesize the state the real BIOS leaves when it hands off to the cart
    // (GBATEK "GBA Reset"; the same state NanoBoyAdvance / mGBA HLE reproduce),
    // then jump straight to the cart entry — the boot logo/chime never runs.
    // reset_recomp_cpu() already seeded the canonical banked SPs; we flip to
    // System mode, point the active SP at the System/User bank, clear the
    // low registers, and zero the user IRQ-handler pointer the recompiled BIOS
    // dispatcher (vector 0x18) reads. R13/R14/R15 are set explicitly below.
    for (int i = 0; i < 13; ++i) g_cpu.R[i] = 0;
    g_cpu.banked_sp[ARM_BANK_SUPERVISOR] = 0x03007FE0u;
    g_cpu.banked_sp[ARM_BANK_IRQ]        = 0x03007FA0u;
    g_cpu.banked_sp[ARM_BANK_USER]       = 0x03007F00u;
    g_cpu.banked_lr[ARM_BANK_SUPERVISOR] = 0;
    g_cpu.banked_lr[ARM_BANK_IRQ]        = 0;
    g_cpu.R[13] = 0x03007F00u;   // active SP = System/User bank
    g_cpu.R[14] = 0;
    g_cpu.cpsr  = 0x0000001Fu;   // System mode, ARM state, IRQ/FIQ enabled
    g_cpu.R[15] = cart_entry;
    // User IRQ handler pointer the BIOS IRQ dispatcher reads; the game installs
    // its own during init. Zero = none yet. (IME defaults to 0, so no IRQ can
    // vector before the game programs IE/IME anyway.)
    bus_write_u32(0x03007FFCu, 0);
    // Cartridge boot handoff: GPIO mode distinguishes a normal boot from
    // multiboot, and POSTFLG marks completed BIOS startup.
    bus_write_u16(0x04000134u, 0x8000u);
    bus_write_u8(0x04000300u, 1u);
    if (auto* bus = gbarecomp::active_bus(); bus && bus->native_bios())
        bus->latch_bios_prefetch(0xdcu, false);
}

BiosHleMode bios_hle_mode() { return g_mode; }

const char* bios_hle_mode_name(BiosHleMode mode) {
    switch (mode) {
    case BiosHleMode::Off: return "LLE (recompiled BIOS; GBARECOMP_BIOS_IMPLEMENTATION=LLE)";
    case BiosHleMode::On:  return "HLE (native SWI catalog + firmware IRQ/wait; uncovered SWIs run the recompiled BIOS)";
    case BiosHleMode::Native: return "HLE (no firmware image)";
    }
    return "unknown";
}

}  // namespace gba

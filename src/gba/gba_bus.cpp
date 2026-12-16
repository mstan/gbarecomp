// gba_bus.cpp â€” see gba_bus.h.
//
// Region dispatch follows `gba_memory.h::classify()` and uses the
// canonical mirror behavior from `resolve_offset()`. The hot loop
// reads/writes directly into the backing array for each region;
// BIOS reads go through `GbaBios::read*()` so the loader can refuse
// to serve bytes before the hash is verified.

#include "gba_bus.h"
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
#include "gba_draw_memory.h"
#endif
#include <utility>

#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "snapshot.h"

namespace gba {

extern "C" int (*g_rom_read16_override)(std::uint32_t, std::uint16_t,
                                         std::uint16_t*) = nullptr;
extern "C" int (*g_rom_read32_override)(std::uint32_t, std::uint32_t,
                                         std::uint32_t*) = nullptr;

namespace {
// The bus whose wait-state table currently lives in the runtime's live copy
// (at most one). Cleared by that bus's destructor, so the runtime never
// unbinds a destroyed bus.
GbaBus* g_wait_table_owner = nullptr;
}  // namespace

GbaBus::GbaBus() {
    io_dispatch_.set_audio(&audio_);
    waits_reset(*waits_);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    enable_draw_memory();
#endif
}
GbaBus::~GbaBus() {
    if (g_wait_table_owner == this) g_wait_table_owner = nullptr;
    const auto& audio = mp2k_native_audit_;
    std::fprintf(stderr, "[GBA-PATH-AUDIT] mp2k_calls=%llu mp2k_native=%llu guest_family=%llu "
        "guest_bytes=%llu guest_window=%llu guest_input=%llu\n",
        (unsigned long long)audio.calls, (unsigned long long)audio.native,
        (unsigned long long)audio.guest_family, (unsigned long long)audio.guest_bytes,
        (unsigned long long)audio.guest_window, (unsigned long long)audio.guest_input);
}

#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
bool GbaBus::enable_draw_memory() {
    if (!draw_memory_) draw_memory_ = std::make_unique<GbaDrawMemory>();
    return true;
}
void GbaBus::disable_draw_memory() { draw_memory_.reset(); }
bool GbaBus::draw_memory_supported() const {
    return bool(draw_memory_);
}
GbaDrawMemory* GbaBus::draw_memory() {
    // Raw mod/debug aliases may write without the bus chokepoint. Inspect all
    // blocks at the next real raster observation; retain the same native
    // consumer instead of silently returning to the old compositor.
    if (draw_memory_ && (draw_vram_alias_exposed_ || write_observer_))
        draw_memory_->mark(0, GbaDrawMemory::kVramBytes);
    return draw_memory_.get();
}
void GbaBus::invalidate_draw_memory() {
    if (draw_memory_) draw_memory_->invalidate();
}
bool GbaBus::try_write_draw_vram(std::size_t offset, std::span<const uint8_t> bytes) {
    if (write_observer_ || offset > vram_.size() || bytes.size() > vram_.size() - offset)
        return false;
    if (!bytes.empty()) std::memmove(vram_.data() + offset, bytes.data(), bytes.size());
    if (draw_memory_supported()) draw_memory_->mark(offset, bytes.size());
    return true;
}
#endif

void GbaBus::serialize(gbarecomp::debug::SnapshotWriter& w) const {
    w.bytes(ewram_.data(), ewram_.size());
    w.bytes(iwram_.data(), iwram_.size());
    w.bytes(pal_.data(),   pal_.size());
    w.bytes(vram_.data(),  vram_.size());
    w.bytes(oam_.data(),   oam_.size());
    w.u32(last_fetched_);
    w.boolean(bios_access_enabled_);
    w.u64(unmapped_count_);
    rtc_.serialize(w);
    matrix_.serialize(w);
    // Wait states: WAITCNT itself lives in the IO page; the EWRAM wait is
    // the last ACCEPTED memory-control setting (a rejected write keeps it).
    w.u32(memctl_);
    w.u32(waits_->n16[0x2]);
    w.u32(waits_->last_prefetched_pc);
    w.u32(bios_prefetch_);
}

void GbaBus::deserialize(gbarecomp::debug::SnapshotReader& r) {
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
    invalidate_draw_memory();
#endif
    r.bytes(ewram_.data(), ewram_.size());
    r.bytes(iwram_.data(), iwram_.size());
    r.bytes(pal_.data(),   pal_.size());
    r.bytes(vram_.data(),  vram_.size());
    r.bytes(oam_.data(),   oam_.size());
    last_fetched_        = r.u32();
    bios_access_enabled_ = r.boolean();
    unmapped_count_      = static_cast<std::size_t>(r.u64());
    if (r.remaining() != 0) {
        rtc_.deserialize(r);
    }
    if (r.remaining() != 0) {
        matrix_.deserialize(r);
    }
    // Older snapshots predate the wait-state model: power-on EWRAM control
    // and an empty prefetch buffer. WAITCNT is re-derived after the IO page
    // loads (refresh_waitstates, called by the snapshot orchestrator).
    waits_reset(*waits_);
    memctl_ = 0x0D000020u;
    if (r.remaining() != 0) {
        memctl_ = r.u32();
        const uint32_t ewram_wait = r.u32();
        if (ewram_wait >= 1u && ewram_wait <= 15u)
            waits_->n16[0x2] = static_cast<uint8_t>(ewram_wait);
        waits_->last_prefetched_pc = r.u32();
    }
    bios_prefetch_ = r.remaining() ? r.u32() : 0u;
    refresh_waitstates();
}

GbaBus* GbaBus::wait_table_owner() { return g_wait_table_owner; }

void GbaBus::bind_wait_table(RuntimeWaitTable* live) {
    if (live) {
        if (g_wait_table_owner && g_wait_table_owner != this)
            g_wait_table_owner->bind_wait_table(nullptr);
        if (waits_ != live) {
            *live = *waits_;
            waits_ = live;
        }
        g_wait_table_owner = this;
        return;
    }
    if (waits_ != &own_waits_) {
        own_waits_ = *waits_;
        waits_ = &own_waits_;
    }
    if (g_wait_table_owner == this) g_wait_table_owner = nullptr;
}

void GbaBus::refresh_waitstates() {
    const uint8_t* io = io_dispatch_.raw();
    waits_apply_waitcnt(*waits_, static_cast<uint16_t>(io[0x204] | (io[0x205] << 8)));
    // EWRAM entries follow the accepted wait (n16[2]; 1..15 by construction).
    waits_apply_memctl(*waits_, (15u - (waits_->n16[0x2] & 0xFu)) << 24);
}

namespace {
bool is_memctl(std::size_t off) {
    const std::size_t o = off & 0xFFFFu;
    return o >= 0x800u && o < 0x804u;
}
}  // namespace

uint32_t GbaBus::memctl_read(uint32_t off, uint8_t width) const {
    const uint32_t shift = 8u * (off & 3u);
    const uint32_t v = memctl_ >> shift;
    return width == 1 ? (v & 0xFFu) : width == 2 ? (v & 0xFFFFu) : v;
}

void GbaBus::memctl_write(uint32_t off, uint32_t value, uint8_t width) {
    const uint32_t shift = 8u * (off & 3u);
    const uint32_t mask = (width == 1 ? 0xFFu : width == 2 ? 0xFFFFu
                                                           : 0xFFFFFFFFu) << shift;
    memctl_ = (memctl_ & ~mask) | ((value << shift) & mask);
    if (mask & 0xFF000000u) waits_apply_memctl(*waits_, memctl_);
}

// WAITCNT (4000204h) is the only IO register the bus itself interprets.
// Bits 13 and 15 are read-only zero on a GBA cartridge (mGBA io.c masks
// writes with 0x5FFF).
void GbaBus::note_io_write(uint32_t off, uint8_t width) {
    if (off + width <= 0x204u || off > 0x205u) return;
    const uint8_t* io = io_dispatch_.raw();
    const uint16_t raw = static_cast<uint16_t>(io[0x204] | (io[0x205] << 8));
    const uint16_t masked = static_cast<uint16_t>(raw & 0x5FFFu);
    if (masked != raw) io_dispatch_.write16(0x204u, masked);
    waits_apply_waitcnt(*waits_, masked);
}

namespace {

// Helper: read a little-endian halfword/word from a byte buffer at
// the given offset. Caller has already bounds-checked.
uint16_t load_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
uint32_t load_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0] | (p[1] << 8) |
                                 (p[2] << 16) | (p[3] << 24));
}
void store_u16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}
void store_u32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

bool is_eeprom_addr(uint32_t addr, const GbaSave& save) {
    return save.eeprom_enabled() && ((addr >> 24) == 0x0Du);
}

}  // namespace

// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// Reads
// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

// GBA open-bus: the value a protected-BIOS / unmapped read returns is the
// recently pre-fetched opcode. We read it straight from the BIOS/ROM image at
// the prefetch slot (ARM: word at PC+8; THUMB: the PC+4 halfword mirrored into
// both halves, per GBATEK). The prefetch source is the same image the CPU is
// fetching from â€” never recurse through the bus accessors.
uint32_t GbaBus::prefetch_word(uint32_t pc, bool thumb) const {
    auto code32 = [&](uint32_t a) -> uint32_t {
        if (a < 0x00004000u) {
            if (bios_) return bios_->read32(a);
            if (!native_bios_) return 0u;
            // ARM pipeline words observable at host-native firmware boundaries.
            // See GBATEK, Reading from BIOS Memory. These are bus data only.
            switch (a) {
            case 0x0E4u: return 0xE129F000u;  // cartridge handoff
            case 0x13Cu: return 0xE25EF004u;  // IRQ callback entry
            case 0x144u: return 0xE55EC002u;  // IRQ return
            case 0x190u: return 0xE3A02004u;  // SWI return
            case 0x1BCu: return 0x03007FA0u;  // parked Halt
            case 0x350u: return 0xE8BD4010u;  // parked interrupt wait
            default: return bios_prefetch_;
            }
        }
        if (rom_ && a >= 0x08000000u && a < 0x0E000000u) {
            std::size_t o = (a - 0x08000000u) & 0x01FFFFFFu;
            std::size_t physical = 0;
            if (matrix_.translate(o, 4, &physical))
                return load_u32(&rom_[physical]);
        }
        return 0u;
    };
    auto code16 = [&](uint32_t a) -> uint16_t {
        if (a < 0x00004000u) return bios_ ? bios_->read16(a & 0x3FFFu) : uint16_t{0};
        if (rom_ && a >= 0x08000000u && a < 0x0E000000u) {
            std::size_t o = (a - 0x08000000u) & 0x01FFFFFFu;
            std::size_t physical = 0;
            if (matrix_.translate(o, 2, &physical))
                return load_u16(&rom_[physical]);
        }
        return 0u;
    };
    if (thumb) {
        uint32_t h = code16(pc + 4u);
        return h | (h << 16);
    }
    return code32(pc + 8u);
}

uint8_t GbaBus::read8(uint32_t addr) {
    if (ereader_ && (addr & 0x0e00ff80u) == 0x0e00ff80u) return ereader_->read_control(addr);
    auto region = classify(addr);
    auto off    = resolve_offset(addr, region);
    switch (region) {
        case Region::Bios:
            if (bios_ && bios_access_enabled_)
                return bios_->read8(static_cast<uint32_t>(off));
            return static_cast<uint8_t>(bios_prefetch_ >> (8u * (addr & 3u)));
        case Region::Ewram: return ewram_[off];
        case Region::Iwram: return iwram_[off];
        case Region::Pal:   return pal_[off];
        case Region::Vram:  if (off < vram_.size()) return vram_[off]; break;
        case Region::Oam:   return oam_[off];
        case Region::Rom: {
            // Cartridge GPIO (RTC) at 0x080000C4..0xC9 when readable; else
            // the bus returns ordinary ROM (write-only GPIO mode).
            if (gpio_.active() && gpio_.read_enabled() && off >= 0xC4u && off <= 0xC9u)
                return gpio_.read(static_cast<uint32_t>(off));
            if (is_eeprom_addr(addr, save_)) {
                return static_cast<uint8_t>(save_.eeprom_read_bit());
            }
            std::size_t physical = 0;
            if (rom_ && matrix_.translate(off, 1, &physical))
                return rom_[physical];
            // No-cart open-bus: ROM reads return the cart-address-bus
            // value (per GBATEK Â§ "GBA Cartridge ROM" â€” when no cart
            // asserts data, the 16-bit address drives the data lines).
            // read16(0x08000000 + 2N) = N. Byte reads pick the right
            // half. Native must match mGBA here for BIOS-only diff.
            uint32_t halfword_index = static_cast<uint32_t>(off >> 1);
            uint16_t hw = static_cast<uint16_t>(halfword_index & 0xFFFFu);
            return (off & 1) ? static_cast<uint8_t>(hw >> 8)
                             : static_cast<uint8_t>(hw & 0xFFu);
        }
        case Region::Io:
            if (write_observer_) write_observer_->on_bus_read(addr);
            if (is_memctl(off))
                return static_cast<uint8_t>(memctl_read(static_cast<uint32_t>(off), 1));
            return io_dispatch_.read8(static_cast<uint32_t>(off));
        case Region::Save:
            if (save_.sram_enabled())
                return save_.sram_read(static_cast<uint32_t>(off));
            if (save_.flash_enabled())
                return save_.flash_read(static_cast<uint32_t>(off));
            log_unmapped(addr, 0, false, 1);
            return 0;
        case Region::OpenBus:
        case Region::Unknown: {
            uint32_t ob = prefetch_word(open_bus_pc_, open_bus_thumb_);
            log_unmapped(addr, ob, false, 1);
            return static_cast<uint8_t>(ob >> (8u * (addr & 3u)));
        }
    }
    return 0;
}

uint16_t GbaBus::read16(uint32_t addr) {
    if (ereader_ && (addr & 0x0e00ff80u) == 0x0e00ff80u) {
        return ereader_->read_control(addr) * 0x101u;
    }
    if (ereader_ && (addr & 0x0ff80000u) == 0x0df80000u) return ereader_->read(addr);
    auto region = classify(addr);
    auto off    = resolve_offset(addr, region);
    switch (region) {
        case Region::Bios:
            if (bios_ && bios_access_enabled_)
                return bios_->read16(static_cast<uint32_t>(off));
            return static_cast<uint16_t>(bios_prefetch_ >> (8u * (addr & 2u)));
        case Region::Ewram: return load_u16(&ewram_[off]);
        case Region::Iwram: return load_u16(&iwram_[off]);
        case Region::Pal:   return load_u16(&pal_[off]);
        case Region::Vram:
            if (off + 1 < vram_.size()) return load_u16(&vram_[off]);
            break;
        case Region::Oam:   return load_u16(&oam_[off]);
        case Region::Rom: {
            if (gpio_.active() && gpio_.read_enabled() && off >= 0xC4u && off <= 0xC8u) {
                uint32_t o = static_cast<uint32_t>(off);
                return static_cast<uint16_t>(gpio_.read(o) | (gpio_.read(o + 1) << 8));
            }
            if (is_eeprom_addr(addr, save_)) {
                return save_.eeprom_read_bit();
            }
            std::size_t physical = 0;
            if (rom_ && matrix_.translate(off, 2, &physical)) {
                const uint16_t original = load_u16(&rom_[physical]);
                uint16_t overridden = original;
                if (g_rom_read16_override &&
                    g_rom_read16_override(addr, original, &overridden)) {
                    return overridden;
                }
                return original;
            }
            // No-cart open-bus: read16 returns the halfword index.
            return static_cast<uint16_t>((off >> 1) & 0xFFFFu);
        }
        case Region::Io:
            if (write_observer_) write_observer_->on_bus_read(addr);
            if (is_memctl(off))
                return static_cast<uint16_t>(memctl_read(static_cast<uint32_t>(off), 2));
            return io_dispatch_.read16(static_cast<uint32_t>(off));
        case Region::Save:
            if (save_.sram_enabled()) {
                uint8_t b = save_.sram_read(static_cast<uint32_t>(off));
                return static_cast<uint16_t>(b | (b << 8));  // 8-bit bus mirror
            }
            if (save_.flash_enabled()) {
                uint8_t b = save_.flash_read(static_cast<uint32_t>(off));
                return static_cast<uint16_t>(b | (b << 8));  // 8-bit bus mirror
            }
            log_unmapped(addr, 0, false, 2);
            return 0;
        case Region::OpenBus:
        case Region::Unknown: {
            uint32_t ob = prefetch_word(open_bus_pc_, open_bus_thumb_);
            log_unmapped(addr, ob, false, 2);
            return static_cast<uint16_t>(ob >> (8u * (addr & 2u)));
        }
    }
    return 0;
}

uint32_t GbaBus::read32(uint32_t addr) {
    if (ereader_ && (addr & 0x0e00ff80u) == 0x0e00ff80u) {
        return ereader_->read_control(addr) * 0x1010101u;
    }
    auto region = classify(addr);
    auto off    = resolve_offset(addr, region);
    uint32_t v = 0;
    switch (region) {
        case Region::Bios:
            if (bios_ && bios_access_enabled_) {
                v = bios_->read32(static_cast<uint32_t>(off));
                last_fetched_ = v;
                return v;
            }
            return bios_prefetch_;
        case Region::Ewram: return load_u32(&ewram_[off]);
        case Region::Iwram: return load_u32(&iwram_[off]);
        case Region::Pal:   return load_u32(&pal_[off]);
        case Region::Vram:
            if (off + 3 < vram_.size()) return load_u32(&vram_[off]);
            break;
        case Region::Oam:   return load_u32(&oam_[off]);
        case Region::Rom: {
            if (gpio_.active() && gpio_.read_enabled() && off >= 0xC4u && off <= 0xC6u) {
                uint32_t o = static_cast<uint32_t>(off);
                return gpio_.read(o) | (gpio_.read(o + 1) << 8) |
                       (gpio_.read(o + 2) << 16) | (gpio_.read(o + 3) << 24);
            }
            if (is_eeprom_addr(addr, save_)) {
                return save_.eeprom_read_bit();
            }
            std::size_t physical = 0;
            if (rom_ && matrix_.translate(off, 4, &physical)) {
                const uint32_t original = load_u32(&rom_[physical]);
                uint32_t overridden = original;
                if (g_rom_read32_override &&
                    g_rom_read32_override(addr, original, &overridden)) {
                    return overridden;
                }
                return original;
            }
            // No-cart open-bus: two consecutive halfwords.
            uint32_t hw_lo = (off >> 1) & 0xFFFFu;
            uint32_t hw_hi = ((off >> 1) + 1) & 0xFFFFu;
            return hw_lo | (hw_hi << 16);
        }
        case Region::Io:
            if (write_observer_) write_observer_->on_bus_read(addr);
            if (is_memctl(off)) return memctl_read(static_cast<uint32_t>(off), 4);
            return io_dispatch_.read32(static_cast<uint32_t>(off));
        case Region::Save:
            if (save_.sram_enabled()) {
                uint8_t b = save_.sram_read(static_cast<uint32_t>(off));
                return static_cast<uint32_t>(b) * 0x01010101u;  // 8-bit bus mirror
            }
            if (save_.flash_enabled()) {
                uint8_t b = save_.flash_read(static_cast<uint32_t>(off));
                return static_cast<uint32_t>(b) * 0x01010101u;  // 8-bit bus mirror
            }
            log_unmapped(addr, 0, false, 4);
            return 0;
        case Region::OpenBus:
        case Region::Unknown: {
            uint32_t ob = prefetch_word(open_bus_pc_, open_bus_thumb_);
            log_unmapped(addr, ob, false, 4);
            return ob;
        }
    }
    return 0;
}

// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// Writes
// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

bool GbaBus::observe_write(Region region, std::size_t off, uint32_t addr,
                           uint8_t width, uint32_t new_value) {
    BusWriteRegion br;
    const uint8_t* p = nullptr;
    std::size_t cap = 0;
    switch (region) {
        case Region::Ewram: br = BusWriteRegion::Ewram; p = ewram_.data(); cap = ewram_.size(); break;
        case Region::Iwram: br = BusWriteRegion::Iwram; p = iwram_.data(); cap = iwram_.size(); break;
        case Region::Pal:   br = BusWriteRegion::Pal;   p = pal_.data();   cap = pal_.size();   break;
        case Region::Vram:  br = BusWriteRegion::Vram;  p = vram_.data();  cap = vram_.size();  break;
        case Region::Oam:   br = BusWriteRegion::Oam;   p = oam_.data();   cap = oam_.size();   break;
        default:            br = BusWriteRegion::Device; break;
    }
    uint32_t old = 0;
    if (p && off + width <= cap) {
        if (width == 1) old = p[off];
        else if (width == 2) old = uint32_t(p[off]) | (uint32_t(p[off + 1]) << 8);
        else old = uint32_t(p[off]) | (uint32_t(p[off + 1]) << 8) |
                   (uint32_t(p[off + 2]) << 16) | (uint32_t(p[off + 3]) << 24);
    }
    return write_observer_->on_bus_write(br, static_cast<uint32_t>(off), addr,
                                         width, old, new_value);
}

void GbaBus::write8(uint32_t addr, uint8_t v) {
    if (ereader_ && (addr & 0x0e00ff80u) == 0x0e00ff80u) return ereader_->write_control(addr,v);
    auto region = classify(addr);
    auto off    = resolve_offset(addr, region);
    if (write_observer_ && observe_write(region, off, addr, 1, v)) return;
    switch (region) {
        case Region::Ewram: ewram_[off] = v; return;
        case Region::Iwram: iwram_[off] = v; return;
        case Region::Pal:   pal_[off]   = v; return;
        case Region::Vram:
            if (off < vram_.size()) {
                vram_[off] = v;
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
                if (draw_memory_ && !draw_vram_alias_exposed_) draw_memory_->mark(off, 1);
#endif
            }
            return;
        case Region::Oam:   oam_[off] = v; return;
        case Region::Bios:
            // BIOS is read-only; hardware ignores writes to this window.
            return;
        case Region::Rom:
            if (matrix_.active() &&
                GbaMatrixMemory::is_register_address(addr)) {
                // Matrix Memory does not define an 8-bit command path.
                log_unmapped(addr, v, true, 1);
                return;
            }
            if (gpio_.active() && off >= 0xC4u && off <= 0xC9u) {
                gpio_.write(static_cast<uint32_t>(off), v);
                return;
            }
            if (is_eeprom_addr(addr, save_)) {
                save_.eeprom_write_bit(v);
                return;
            }
            // Cartridge ROM is read-only at write time (writes to ROM
            // are used by some save-chip protocols, but that's the
            // SAVE region, not the ROM region itself).
            log_unmapped(addr, v, true, 1);
            return;
        case Region::Io:
            if (is_memctl(off)) {
                memctl_write(static_cast<uint32_t>(off), v, 1);
                return;
            }
            io_dispatch_.write8(static_cast<uint32_t>(off), v);
            note_io_write(static_cast<uint32_t>(off), 1);
            return;
        case Region::Save:
            if (save_.sram_enabled()) {
                save_.sram_write(static_cast<uint32_t>(off), v);
                return;
            }
            if (save_.flash_enabled()) {
                save_.flash_write(static_cast<uint32_t>(off), v);
                return;
            }
            log_unmapped(addr, v, true, 1);
            return;
        case Region::OpenBus:
        case Region::Unknown:
            log_unmapped(addr, v, true, 1);
            return;
    }
}

void GbaBus::write16(uint32_t addr, uint16_t v) {
    if (ereader_ && (addr & 0x0e00ff80u) == 0x0e00ff80u) {
        ereader_->write_control(addr, static_cast<uint8_t>(v)); return;
    }
    if (ereader_ && (addr & 0x0ff80000u) == 0x0df80000u) return ereader_->write(addr,v);
    auto region = classify(addr);
    auto off    = resolve_offset(addr, region);
    if (write_observer_ && observe_write(region, off, addr, 2, v)) return;
    switch (region) {
        case Region::Ewram: store_u16(&ewram_[off], v); return;
        case Region::Iwram: store_u16(&iwram_[off], v); return;
        case Region::Pal:   store_u16(&pal_[off], v);   return;
        case Region::Vram:
            if (off + 1 < vram_.size()) {
                store_u16(&vram_[off], v);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
                if (draw_memory_ && !draw_vram_alias_exposed_) draw_memory_->mark(off, 2);
#endif
            }
            return;
        case Region::Oam:   store_u16(&oam_[off], v); return;
        case Region::Bios:
            // BIOS is read-only; hardware ignores writes to this window.
            return;
        case Region::Rom:
            if (matrix_.active() &&
                GbaMatrixMemory::is_register_address(addr)) {
                matrix_.write16(addr, v);
                return;
            }
            if (region == Region::Rom && gpio_.active() && off >= 0xC4u && off <= 0xC8u) {
                gpio_.write(static_cast<uint32_t>(off), static_cast<uint8_t>(v & 0xFF));
                return;
            }
            if (region == Region::Rom && is_eeprom_addr(addr, save_)) {
                save_.eeprom_write_bit(v);
                return;
            }
            log_unmapped(addr, v, true, 2);
            return;
        case Region::Io:
            if (is_memctl(off)) {
                memctl_write(static_cast<uint32_t>(off), v, 2);
                return;
            }
            io_dispatch_.write16(static_cast<uint32_t>(off), v);
            note_io_write(static_cast<uint32_t>(off), 2);
            return;
        case Region::Save:
            if (save_.sram_enabled()) {
                save_.sram_write(static_cast<uint32_t>(off),
                                 static_cast<uint8_t>(v & 0xFF));
                return;
            }
            if (save_.flash_enabled()) {
                save_.flash_write(static_cast<uint32_t>(off),
                                  static_cast<uint8_t>(v & 0xFF));
                return;
            }
            log_unmapped(addr, v, true, 2);
            return;
        case Region::OpenBus:
        case Region::Unknown:
            log_unmapped(addr, v, true, 2);
            return;
    }
}

bool GbaBus::dma_copy_ram(uint32_t src, uint32_t dst, uint32_t bytes) {
    if (write_observer_ || !bytes) return false;
    auto span = [&](uint32_t addr) -> std::pair<uint8_t*, std::size_t> {
        if ((addr >> 24) == 2u) {
            const uint32_t off = addr & 0x3FFFFu;
            if (bytes <= ewram_.size() - off) return {ewram_.data() + off, bytes};
        } else if ((addr >> 24) == 3u) {
            const uint32_t off = addr & 0x7FFFu;
            if (bytes <= iwram_.size() - off) return {iwram_.data() + off, bytes};
        }
        return {nullptr, 0};
    };
    const auto source = span(src), destination = span(dst);
    if (!source.first || !destination.first) return false;
    const uintptr_t s = reinterpret_cast<uintptr_t>(source.first);
    const uintptr_t d = reinterpret_cast<uintptr_t>(destination.first);
    if (s < d + bytes && d < s + bytes) return false;
    std::memcpy(destination.first, source.first, bytes);
    return true;
}

void GbaBus::write32(uint32_t addr, uint32_t v) {
    if (ereader_ && (addr & 0x0e00ff80u) == 0x0e00ff80u) {
        ereader_->write_control(addr, static_cast<uint8_t>(v)); return;
    }
    auto region = classify(addr);
    auto off    = resolve_offset(addr, region);
    if (write_observer_ && observe_write(region, off, addr, 4, v)) return;
    switch (region) {
        case Region::Ewram: store_u32(&ewram_[off], v); return;
        case Region::Iwram: store_u32(&iwram_[off], v); return;
        case Region::Pal:   store_u32(&pal_[off], v);   return;
        case Region::Vram:
            if (off + 3 < vram_.size()) {
                store_u32(&vram_[off], v);
#if defined(GBARECOMP_NATIVE_DRAW_JOBS)
                if (draw_memory_ && !draw_vram_alias_exposed_) draw_memory_->mark(off, 4);
#endif
            }
            return;
        case Region::Oam:   store_u32(&oam_[off], v); return;
        case Region::Bios:
            // BIOS is read-only; hardware ignores writes to this window.
            return;
        case Region::Rom:
            if (matrix_.active() &&
                GbaMatrixMemory::is_register_address(addr)) {
                matrix_.write32(addr, v);
                return;
            }
            if (region == Region::Rom && gpio_.active() && off >= 0xC4u && off <= 0xC6u) {
                gpio_.write(static_cast<uint32_t>(off), static_cast<uint8_t>(v & 0xFF));
                return;
            }
            if (region == Region::Rom && is_eeprom_addr(addr, save_)) {
                save_.eeprom_write_bit(static_cast<uint16_t>(v));
                return;
            }
            log_unmapped(addr, v, true, 4);
            return;
        case Region::Io:
            if (is_memctl(off)) {
                memctl_write(static_cast<uint32_t>(off), v, 4);
                return;
            }
            io_dispatch_.write32(static_cast<uint32_t>(off), v);
            note_io_write(static_cast<uint32_t>(off), 4);
            return;
        case Region::Save:
            if (save_.sram_enabled()) {
                save_.sram_write(static_cast<uint32_t>(off),
                                 static_cast<uint8_t>(v & 0xFF));
                return;
            }
            if (save_.flash_enabled()) {
                save_.flash_write(static_cast<uint32_t>(off),
                                  static_cast<uint8_t>(v & 0xFF));
                return;
            }
            log_unmapped(addr, v, true, 4);
            return;
        case Region::OpenBus:
        case Region::Unknown:
            log_unmapped(addr, v, true, 4);
            return;
    }
}

// Per-region access cost: one base bus cycle plus the region's wait states
// for the access width and sequentiality, from the live wait-state table
// (WAITCNT for ROM/SRAM, internal memory control for EWRAM; fixed bus
// widths elsewhere). Sources: GBATEK "GBA Memory Map", "GBA System
// Control"; mGBA 1d201b22 memory.c. See gba_waitstates.h.
uint32_t GbaBus::access_cycles(uint32_t addr, uint8_t width,
                               bool sequential) const {
    return waits_access_cycles(*waits_, addr, width, sequential);
}

const uint8_t* GbaBus::native_code_view(uint32_t address,uint32_t size) const {
    if (!size) return nullptr;
    const uint32_t region=address>>24;
    if (uint64_t(address)+size>(uint64_t(region+1u)<<24)) return nullptr;
    static thread_local uint8_t scratch[64];
    if (region==2u || region==3u) {
        const uint32_t mask=region==2u ? 0x3FFFFu : 0x7FFFu;
        const uint8_t* ram=region==2u ? ewram_.data() : iwram_.data();
        const uint32_t offset=address & mask;
        if (size<=mask+1u-offset) return ram+offset;
        if (size>sizeof(scratch)) return nullptr;
        for (uint32_t n=0;n<size;++n) scratch[n]=ram[(offset+n)&mask];
        return scratch;
    }
    const uint32_t offset=address & 0x01FFFFFFu;
    if (region<8u || region>13u || !matrix_.active() ||
        offset>=GbaMatrixMemory::kApertureSize || !rom_) return nullptr;
    std::size_t first=0,last=0;
    if (!matrix_.translate(offset,1,&first) ||
        !matrix_.translate(uint64_t(offset)+size-1u,1,&last)) return nullptr;
    if (size<=GbaMatrixMemory::kPageSize-(offset & (GbaMatrixMemory::kPageSize-1u)) ||
        (size<=GbaMatrixMemory::kPageSize && last==first+size-1u)) return rom_+first;
    if (size>sizeof(scratch)) return nullptr;
    for (uint32_t n=0;n<size;++n) {
        std::size_t physical=0;
        if (!matrix_.translate(offset+n,1,&physical)) return nullptr;
        scratch[n]=rom_[physical];
    }
    return scratch;
}

void GbaBus::log_unmapped(uint32_t addr, uint32_t value, bool is_write, uint8_t width) {
    ++unmapped_count_;
    // Keep the counter hot-path cheap by default. Full stderr logging is
    // useful when chasing a specific bus issue, but gameplay can produce
    // millions of open-bus-style reads and that makes TCP replays unusable.
    if (!std::getenv("GBARECOMP_LOG_UNMAPPED")) {
        return;
    }
    std::fprintf(stderr,
                 "[gba:bus] UNMAPPED %s%u @ 0x%08x = 0x%x\n",
                 is_write ? "W" : "R", width, addr, value);
}

}  // namespace gba

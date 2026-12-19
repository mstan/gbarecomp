// SPDX-License-Identifier: MIT
#include "joyboot.h"
#include "multiplayer_session.h"
#include "bios_hle.h"

namespace gbarecomp {
namespace {
constexpr unsigned control = 0x140, receive = 0x150, transmit = 0x154, status = 0x158;
constexpr std::uint32_t base = 0x02000000u, header = 0xc0;
constexpr std::uint32_t multiplier = 0x6177614b, other = 0x6f646573;
// Derive the challenge deterministically, applying the firmware's Joy Bus
// format and ready bit. The console checks bit 15 after its DSP decodes it.
constexpr std::uint32_t challenge = (0x12345678u & ~0xe0u) | 0x80a0u;
constexpr std::uint32_t capacity = 256 * 1024;
}

void JoyBoot::enter_loader(GbaInstance& m) {
    // Enter the downloaded loader using the multiboot BIOS handoff.
    auto& cpu = m.execution.cpu;
    cpu.banked_sp[ARM_BANK_SUPERVISOR] = 0x03007fe0;
    cpu.banked_sp[ARM_BANK_IRQ] = 0x03007fa0;
    cpu.R[13] = cpu.banked_sp[ARM_BANK_USER] = 0x03007f00;
    cpu.R[15] = base + 0xe0; // target of the BIOS-installed branch at base
    cpu.cpsr = 0x1f;
    m.execution.bios_cart_started = 1;
    m.execution.bios_hook = [](uint32_t swi) {
        if (swi == 0x26) throw HardReset{};
        return gba::bios_hle_swi_hook(gba::BiosHleMode::Native)(swi);
    };
    // No firmware image: IRQ entry and the interrupt waits are native in
    // every build selection.
    m.execution.bios_dispatch_hook = gba::bios_hle_firmware_hook(true);
    m.bus.enable_native_bios();
    m.bus.latch_bios_prefetch(0xdc, false);
    m.bus.io().write8(0x300, 1);
}

void JoyBoot::start_cartridge(GbaInstance& m) {
    enter_loader(m); // shared native BIOS state and supervisor/IRQ stacks
    m.execution.cpu.R[15] = 0x08000000;
    phase_ = Phase::Running;
}

bool JoyBoot::request(GbaInstance& m, std::uint8_t* buffer, unsigned tx, unsigned rx, std::uint8_t* finish) {
    *finish = 0;
    if (running()) {
        reject_ = Reject::None;
        return m.bus.io().joybus_request(buffer, tx, rx, finish, &joybus_reject_) || reject(Reject::Joybus);
    }
    return transfer(m, buffer, tx, rx);
}

void JoyBoot::finish(GbaInstance& m, std::uint8_t code) {
    if (running() && code) m.bus.io().joybus_finish(code);
}

// Cartridge multiboot uses a different reset response, length and receipt
// protocol from the empty-slot BIOS. Service the serial interrupt at the
// wire boundary, with a deterministic pair of scanline/counter samples.
bool JoyBoot::game_download(GbaInstance& m, std::uint8_t* buffer, unsigned tx, unsigned rx) {
    auto& io=m.bus.io();
    const auto cmd=buffer[0];
    constexpr std::uint32_t game=0x45565841, counter=0x35, key_b=0x49350000u | 0x5200u;
    constexpr std::uint32_t receipt=(0x49u<<24)-1;
    auto hash=[](std::uint32_t v) {
        for (unsigned i=0;i<32;i++) v=(v>>1)^((v&1)?0xa1c1u:0u);
        return v;
    };
    io.write16(0x134,0xc000);
    if (!io.joybus_transfer(buffer,tx,rx,&joybus_reject_)) return reject(Reject::Joybus);
    if (!cmd) return true;
    io.write16(control,7);
    if (cmd==0xff) {
        io.read32(receive);
        io.write32(transmit,game);
        io.write16(status,0x10);
        offset_=size_=step_=0;
        phase_=Phase::Challenge;
        return true;
    }
    if (cmd==0x14) {
        switch (step_) {
        case 0: case 3: case 7: ++step_; return true;
        case 6:
            io.write32(transmit,(hash(checksum_^receipt)<<8)|0xff);
            ++step_;
            return true;
        default: return reject(Reject::Command);
        }
    }
    if (cmd!=0x15) return reject(Reject::Command);
    auto word=io.read32(receive);
    switch (step_) {
    case 1:
        if (word!=game) return reject(Reject::Command);
        ++step_;
        return true;
    case 2:
        if (word>>24!=0xdd) return reject(Reject::Command);
        checksum_=word^key_b;
        seed_=multiplier*checksum_+1;
        io.write32(transmit,key_b|0xee);
        io.write16(status,0x30);
        phase_=Phase::Length;
        ++step_;
        return true;
    case 4:
        if (word>=0x4000 || word<23) return reject(Reject::Capacity);
        size_=(word+1)*8;
        phase_=Phase::Download;
        ++step_;
        return true;
    case 5:
        io.write16(status,(offset_&4)?0x30:0x20);
        if (offset_>=0xa0) {
            word=(word^seed_)+checksum_;
            checksum_=hash(checksum_^word);
            seed_=multiplier*seed_+1;
        }
        m.bus.write32(base+offset_,word);
        offset_+=4;
        if (offset_==size_) {
            io.write32(transmit,(counter<<8)|0xcc);
            phase_=Phase::Receipt;
            ++step_;
        }
        return true;
    case 8: {
        if (word>>24!=0xbb || (word&0xffff)!=hash(receipt^0xbb)) return reject(Reject::Checksum);
        const auto code=m.bus.read32(base+0xac);
        if (code!=expected_code_) return reject(Reject::Download);
        // Multiple downloads share the same console identifier. The real
        // LZ10 header gives the expanded extent of the transferred program.
        // Both images were independently checked against compiled identities.
        auto client=primary_;
        if (secondary_.data) {
            if (stream_offset_>size_-4 || (stream_offset_&3) ||
                secondary_.size==primary_.size) return reject(Reject::Download);
            const auto stream=m.bus.read32(base+stream_offset_);
            if ((stream&0xff)!=0x10) return reject(Reject::Download);
            selected_secondary_=(stream>>8)==secondary_.size;
            if (selected_secondary_) client=secondary_;
            if ((stream>>8)!=client.size) return reject(Reject::Download);
        }
        if (client.size>capacity || client.size<header)
            return reject(Reject::Download);
        // The loader expands over itself, preserving the game's identifier.
        // Use the exact expansion already checked against the native program.
        for (unsigned i=0;i<client.size;++i) m.bus.write8(base+i,client.data[i]);
        m.bus.write32(base+0xac,code);
        io.write16(status,0);
        enter_loader(m);
        m.execution.cpu.R[15]=base+header;
        phase_=Phase::Running;
        return true;
    }
    default: return reject(Reject::Command);
    }
}

bool JoyBoot::transfer(GbaInstance& m, std::uint8_t* buffer, unsigned tx, unsigned rx) {
    auto& io = m.bus.io();
    reject_ = Reject::None;
    joybus_reject_ = gba::JoybusReject::None;
    if (running())
        return io.joybus_transfer(buffer, tx, rx, &joybus_reject_) || reject(Reject::Joybus);
    if (!buffer || !tx) {
        joybus_reject_ = gba::JoybusReject::NoBuffer;
        return reject(Reject::Joybus);
    }
    if (primary_.data) return game_download(m,buffer,tx,rx);
    io.write16(0x134, 0xc000);
    const auto command = buffer[0];
    // In the BIOS receive loop the idle handheld writes zero to JOY_TRANS
    // before clearing the application flags. This arms the transmit latch
    // (status 08) for RESET. Only the subsequent status query sees 18.
    if (phase_ == Phase::Waiting || command == 0xff) {
        io.read32(receive);
        io.write32(transmit, 0);
        io.write16(status, 0);
    }
    if (!io.joybus_transfer(buffer, tx, rx, &joybus_reject_)) return reject(Reject::Joybus);
    // The console sees the hardware response before the firmware processes
    // the interrupt. Type queries never advance the download.
    if (command == 0) return true;
    io.write16(control, 7);
    if (command == 0xff) {
        seed_ = challenge;
        offset_ = size_ = 0;
        crc_ = 0x15a0;
        io.read32(receive);
        io.write32(transmit, seed_ ^ other);
        io.write16(status, 0x10);
        phase_ = Phase::Challenge;
        return true;
    }
    if (command == 0x14 && phase_ == Phase::Challenge) {
        phase_ = Phase::Length;
        return true;
    }
    if (command == 0x14 && phase_ == Phase::Receipt) {
        enter_loader(m);
        phase_ = Phase::Running;
        return true;
    }
    if (command != 0x15) return reject(Reject::Command);
    auto word = io.read32(receive);
    if (phase_ == Phase::Length) {
        const auto key = word ^ ((word & 0x200) ? other : multiplier);
        const auto sum = key + (key >> 8) + (key >> 16) - (key >> 24);
        if ((key & 0x80808080u) != 0x80808080u || (sum & 127)) return reject(Reject::LengthKey);
        const auto units = (key & 127) | ((key >> 1) & 0x3f80) | ((key >> 2) & 0x4000);
        size_ = (units + 63) * 8 + 12;
        if (size_ > capacity) return reject(Reject::Capacity);
        io.write16(status, 0x20);
        phase_ = Phase::Download;
        return true;
    }
    if (phase_ != Phase::Download || offset_ >= size_) return reject(Reject::Download);
    io.write16(status, io.read16(status) ^ 0x10);
    if (offset_ >= header) {
        seed_ = multiplier * seed_ + 1;
        word ^= seed_ ^ (0u - (base + offset_)) ^ 0x20796220u;
        if (offset_ + 4 == size_) {
            io.write16(status, 0);
            if (static_cast<std::uint16_t>(word) != crc_) {
                phase_ = Phase::Waiting;
                return reject(Reject::Checksum);
            }
            m.bus.write32(base + offset_, 0);
            // The BIOS acknowledgement samples the final pair of words
            // in the first 512 bytes, after the HLE decryption above.
            io.write32(transmit, m.bus.read32(base + 0x1f8) * m.bus.read32(base + 0x1fc));
            m.bus.write32(base, 0xea000036);
            m.bus.write8(base + 0xc4, 1);
            phase_ = Phase::Receipt;
            return true;
        }
        for (auto bits = word, i = 0u; i < 32; ++i, bits >>= 1)
            crc_ = (crc_ >> 1) ^ (((crc_ ^ bits) & 1) ? 0xa1c1 : 0);
    }
    m.bus.write32(base + offset_, word);
    offset_ += 4;
    return true;
}
}

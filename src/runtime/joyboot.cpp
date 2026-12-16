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

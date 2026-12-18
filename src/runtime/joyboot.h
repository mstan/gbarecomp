// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include "gba_io.h"

namespace gbarecomp {
struct GbaInstance;

// One RAM download receiver per Joy Bus port. The transferred bytes live
// directly in the machine's EWRAM, never in a host-global cartridge.
class JoyBoot {
public:
    // A hard reset never returns to the downloaded client. Unwind the
    // active guest slice before replacing the machine at the port boundary.
    struct HardReset {};
    bool transfer(GbaInstance&, std::uint8_t* buffer, unsigned tx, unsigned rx);
    // A running program sees a transfer at its two Joy Bus points; *finish
    // carries the end-of-transfer flags to finish(). Download transfers are
    // answered whole at the request (finish code 0).
    bool request(GbaInstance&, std::uint8_t* buffer, unsigned tx, unsigned rx, std::uint8_t* finish);
    void finish(GbaInstance&, std::uint8_t code);
    // The firmware's multiboot handoff to the loader at 0x020000E0 on a
    // machine with no firmware image: registers, native BIOS services,
    // native IRQ entry and interrupt waits.
    static void enter_loader(GbaInstance&);
    void start_cartridge(GbaInstance&);
    // Borrow the verified, expanded client from the owning port.
    void wait_cartridge(const std::uint8_t* client, std::uint32_t size) {
        client_ = client;
        client_size_ = size;
    }
    unsigned phase() const { return static_cast<unsigned>(phase_); }
    std::uint32_t received() const { return offset_; }
    bool running() const { return phase_ == Phase::Running; }
    // Why the most recent transfer() returned false (host-only observation).
    enum class Reject : std::uint8_t {
        None = 0, Joybus, Command, LengthKey, Capacity, Download, Checksum,
    };
    Reject last_reject() const { return reject_; }
    gba::JoybusReject last_joybus_reject() const { return joybus_reject_; }
private:
    enum class Phase { Waiting, Challenge, Length, Download, Receipt, Running };
    bool game_download(GbaInstance&, std::uint8_t*, unsigned, unsigned);
    const std::uint8_t* client_ = nullptr;
    std::uint32_t client_size_ = 0, checksum_ = 0;
    unsigned step_ = 0;
    Phase phase_ = Phase::Waiting;
    std::uint32_t seed_ = 0, size_ = 0, offset_ = 0;
    std::uint16_t crc_ = 0;
    Reject reject_ = Reject::None;
    gba::JoybusReject joybus_reject_ = gba::JoybusReject::None;
    bool reject(Reject why) { reject_ = why; return false; }
};
}

// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>

namespace gbarecomp {
struct GbaInstance;

// One RAM download receiver per Joy Bus port. The transferred bytes live
// directly in the machine's EWRAM, never in a host-global cartridge.
class JoyBoot {
public:
    bool transfer(GbaInstance&, std::uint8_t* buffer, unsigned tx, unsigned rx);
    unsigned phase() const { return static_cast<unsigned>(phase_); }
    std::uint32_t received() const { return offset_; }
    bool running() const { return phase_ == Phase::Running; }
private:
    enum class Phase { Waiting, Challenge, Length, Download, Receipt, Running };
    Phase phase_ = Phase::Waiting;
    std::uint32_t seed_ = 0, size_ = 0, offset_ = 0;
    std::uint16_t crc_ = 0;
};
}

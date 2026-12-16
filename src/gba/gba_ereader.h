// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <memory>
#include <span>

namespace gba {
class GbaIo;
class GbaSave;

// The cartridge owns one scanner. Call only from the simulation thread.
class EReader {
public:
    struct Device;
    EReader(GbaIo&, GbaSave&);
    ~EReader();
    uint16_t read(uint32_t address) const;
    void write(uint32_t address, uint16_t value);
    uint8_t read_control(uint32_t address) const;
    void write_control(uint32_t address, uint8_t value);
    void tick(uint32_t cycles);
    bool ready() const;
    bool insert(std::span<const uint8_t> strip);
private:
    std::unique_ptr<Device> device_;
};
}

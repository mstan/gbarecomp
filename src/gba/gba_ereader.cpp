/* Copyright (c) 2013-2020 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
// SPDX-License-Identifier: MPL-2.0
// Scanner peripheral adapted from mGBA 0.10.5 src/gba/cart/ereader.c
// and include/mgba/internal/gba/cart/ereader.h. Raw strips only, no CPU,
// image recognition or card library. Timing and ownership use GbaBus.
#include "gba_ereader.h"
#include "gba_io.h"
#include "gba_save.h"
#include <cstring>
#include <algorithm>
#include <stdexcept>

namespace gba {
constexpr int EREADER_DOTCODE_STRIDE = 1420;
constexpr int EREADER_DOTCODE_SIZE = EREADER_DOTCODE_STRIDE * 40;
constexpr int EREADER_BLOCK_SIZE = 40;
using EReaderControl0 = uint8_t;
using EReaderControl1 = uint8_t;
static bool EReaderControl0IsData(uint8_t v) { return v & 1; }
static bool EReaderControl0IsClock(uint8_t v) { return v & 2; }
static bool EReaderControl0IsDirection(uint8_t v) { return v & 4; }
static bool EReaderControl0IsLedEnable(uint8_t v) { return v & 8; }
static bool EReaderControl0IsScan(uint8_t v) { return v & 16; }
static uint8_t EReaderControl0GetData(uint8_t v) { return v & 1; }
static uint8_t EReaderControl0SetData(uint8_t v,int bit) { return (v & 0xfe) | (bit & 1); }
static uint8_t EReaderControl0ClearData(uint8_t v) { return v & 0xfe; }
static bool EReaderControl1IsScanline(uint8_t v) { return v & 2; }
static uint8_t EReaderControl1FillScanline(uint8_t v) { return v | 2; }
enum EReaderStateMachine {
    EREADER_SERIAL_INACTIVE = 0,
    EREADER_SERIAL_STARTING,
    EREADER_SERIAL_BIT_0,
    EREADER_SERIAL_BIT_1,
    EREADER_SERIAL_BIT_2,
    EREADER_SERIAL_BIT_3,
    EREADER_SERIAL_BIT_4,
    EREADER_SERIAL_BIT_5,
    EREADER_SERIAL_BIT_6,
    EREADER_SERIAL_BIT_7,
    EREADER_SERIAL_END_BIT,
};

enum EReaderCommand {
    EREADER_COMMAND_IDLE = 0, // TODO: Verify on hardware
    EREADER_COMMAND_WRITE_DATA = 1,
    EREADER_COMMAND_SET_INDEX = 0x22,
    EREADER_COMMAND_READ_DATA = 0x23,
};


struct EReader::Device {
    GbaIo* io;
    uint16_t data[44]{};
    uint8_t serial[128]{};
    uint16_t registerUnk{}, registerReset{}, registerLed{};
    uint8_t registerControl0{}, registerControl1{};
    int state{}, command{};
    uint8_t activeRegister{}, byte{};
    int scanX{}, scanY{};
    bool inserted{};
    uint32_t row_delay{};
    uint8_t dots[EREADER_DOTCODE_SIZE]{};
};
using GBACartEReader = EReader::Device;
static void _eReaderReset(GBACartEReader* ereader);
static void _eReaderWriteControl0(GBACartEReader* ereader, uint8_t value);
static void _eReaderWriteControl1(GBACartEReader* ereader, uint8_t value);
static void _eReaderReadData(GBACartEReader* ereader);
const int EREADER_NYBBLE_5BIT[16][5] = {
    { 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 1 },
    { 0, 0, 0, 1, 0 },
    { 1, 0, 0, 1, 0 },
    { 0, 0, 1, 0, 0 },
    { 0, 0, 1, 0, 1 },
    { 0, 0, 1, 1, 0 },
    { 1, 0, 1, 1, 0 },
    { 0, 1, 0, 0, 0 },
    { 0, 1, 0, 0, 1 },
    { 0, 1, 0, 1, 0 },
    { 1, 0, 1, 0, 0 },
    { 0, 1, 1, 0, 0 },
    { 0, 1, 1, 0, 1 },
    { 1, 0, 0, 0, 1 },
    { 1, 0, 0, 0, 0 }
};
const uint8_t EREADER_CALIBRATION_TEMPLATE[] = {
    0x43, 0x61, 0x72, 0x64, 0x2d, 0x45, 0x20, 0x52, 0x65, 0x61, 0x64, 0x65, 0x72, 0x20, 0x32, 0x30,
    0x30, 0x31, 0x00, 0x00, 0xcf, 0x72, 0x2f, 0x37, 0x3a, 0x3a, 0x3a, 0x38, 0x33, 0x30, 0x30, 0x37,
    0x3a, 0x39, 0x37, 0x35, 0x33, 0x2f, 0x2f, 0x34, 0x36, 0x36, 0x37, 0x36, 0x34, 0x31, 0x2d, 0x30,
    0x32, 0x34, 0x35, 0x35, 0x34, 0x30, 0x2a, 0x2d, 0x2d, 0x2f, 0x31, 0x32, 0x31, 0x2f, 0x29, 0x2a,
    0x2c, 0x2b, 0x2c, 0x2e, 0x2e, 0x2d, 0x18, 0x2d, 0x8f, 0x03, 0x00, 0x00, 0xc0, 0xfd, 0x77, 0x00,
    0x00, 0x00, 0x01
};

const uint16_t EREADER_ADDRESS_CODES[] = {
    1023,
    1174,
    2628,
    3373,
    4233,
    6112,
    6450,
    7771,
    8826,
    9491,
    11201,
    11432,
    12556,
    13925,
    14519,
    16350,
    16629,
    18332,
    18766,
    20007,
    21379,
    21738,
    23096,
    23889,
    24944,
    26137,
    26827,
    28578,
    29190,
    30063,
    31677,
    31956,
    33410,
    34283,
    35641,
    35920,
    37364,
    38557,
    38991,
    40742,
    41735,
    42094,
    43708,
    44501,
    45169,
    46872,
    47562,
    48803,
    49544,
    50913,
    51251,
    53082,
    54014,
    54679
};

EReader::EReader(GbaIo& io, GbaSave& save) : device_(std::make_unique<Device>()) {
    device_->io = &io;
    _eReaderReset(device_.get());
    // Factory sensor calibration is required even with a blank flash.
    auto flash = save.flash_bytes();
    if (flash.size() < 65536) throw std::invalid_argument("Missing e-Reader flash");
    for (auto start : {0xd000,0xe000}) {
        if (flash[start] != 0xff) continue;
        std::memset(flash.data()+start,0,4096);
        std::memcpy(flash.data()+start,EREADER_CALIBRATION_TEMPLATE,sizeof(EREADER_CALIBRATION_TEMPLATE));
    }
    if (!save.load_flash_bytes(flash.data(),flash.size())) throw std::runtime_error("e-Reader calibration failed");
}
EReader::~EReader() = default;

void EReader::write(uint32_t address, uint16_t value) {
    auto* ereader = device_.get();
    address &= 0x700FF;
    switch (address >> 17) {
    case 0:
        ereader->registerUnk = value & 0xF;
        break;
    case 1:
        ereader->registerReset = (value & 0x8A) | 4;
        if (value & 2) {
            _eReaderReset(ereader);
        }
        break;
    case 2:

        break;
    default: break;
    }
}

void EReader::write_control(uint32_t address, uint8_t value) {
    auto* ereader = device_.get();
    address &= 0xFFFF;
    switch (address) {
    case 0xFFB0:
        _eReaderWriteControl0(ereader, value);
        break;
    case 0xFFB1:
        _eReaderWriteControl1(ereader, value);
        break;
    case 0xFFB2:
        ereader->registerLed &= 0xFF00;
        ereader->registerLed |= value;
        break;
    case 0xFFB3:
        ereader->registerLed &= 0x00FF;
        ereader->registerLed |= value << 8;
        break;
    default: break;
    }
}

uint16_t EReader::read(uint32_t address) const {
    auto* ereader = device_.get();
    address &= 0x700FF;
    uint16_t value;
    switch (address >> 17) {
    case 0:
        return ereader->registerUnk;
    case 1:
        return ereader->registerReset;
    case 2:
        if ((address & 0xfe) >= sizeof(ereader->data)) {
            return 0;
        }
        value = ereader->data[(address & 0xfe)/2];
        return value;
    }

    return 0;
}

uint8_t EReader::read_control(uint32_t address) const {
    auto* ereader = device_.get();
    address &= 0xFFFF;
    switch (address) {
    case 0xFFB0:
        return ereader->registerControl0;
    case 0xFFB1:
        return ereader->registerControl1;
    default:

        return 0;
    }
}

static void _eReaderAnchor(uint8_t* origin) {
    origin[EREADER_DOTCODE_STRIDE * 0 + 1] = 1;
    origin[EREADER_DOTCODE_STRIDE * 0 + 2] = 1;
    origin[EREADER_DOTCODE_STRIDE * 0 + 3] = 1;
    origin[EREADER_DOTCODE_STRIDE * 1 + 0] = 1;
    origin[EREADER_DOTCODE_STRIDE * 1 + 1] = 1;
    origin[EREADER_DOTCODE_STRIDE * 1 + 2] = 1;
    origin[EREADER_DOTCODE_STRIDE * 1 + 3] = 1;
    origin[EREADER_DOTCODE_STRIDE * 1 + 4] = 1;
    origin[EREADER_DOTCODE_STRIDE * 2 + 0] = 1;
    origin[EREADER_DOTCODE_STRIDE * 2 + 1] = 1;
    origin[EREADER_DOTCODE_STRIDE * 2 + 2] = 1;
    origin[EREADER_DOTCODE_STRIDE * 2 + 3] = 1;
    origin[EREADER_DOTCODE_STRIDE * 2 + 4] = 1;
    origin[EREADER_DOTCODE_STRIDE * 3 + 0] = 1;
    origin[EREADER_DOTCODE_STRIDE * 3 + 1] = 1;
    origin[EREADER_DOTCODE_STRIDE * 3 + 2] = 1;
    origin[EREADER_DOTCODE_STRIDE * 3 + 3] = 1;
    origin[EREADER_DOTCODE_STRIDE * 3 + 4] = 1;
    origin[EREADER_DOTCODE_STRIDE * 4 + 1] = 1;
    origin[EREADER_DOTCODE_STRIDE * 4 + 2] = 1;
    origin[EREADER_DOTCODE_STRIDE * 4 + 3] = 1;
}

static void _eReaderAlignment(uint8_t* origin) {
    origin[8] = 1;
    origin[10] = 1;
    origin[12] = 1;
    origin[14] = 1;
    origin[16] = 1;
    origin[18] = 1;
    origin[21] = 1;
    origin[23] = 1;
    origin[25] = 1;
    origin[27] = 1;
    origin[29] = 1;
    origin[31] = 1;
}

static void _eReaderAddress(uint8_t* origin, int a) {
    origin[EREADER_DOTCODE_STRIDE * 7 + 2] = 1;
    uint16_t addr = EREADER_ADDRESS_CODES[a];
    int i;
    for (i = 0; i < 16; ++i) {
        origin[EREADER_DOTCODE_STRIDE * (16 + i) + 2] = (addr >> (15 - i)) & 1;
    }
}


void EReader::tick(uint32_t cycles) {
    auto& d = *device_;
    if (!d.row_delay) return;
    if (d.row_delay > cycles) {
        d.row_delay -= cycles;
        return;
    }
    d.row_delay = 0;
    if (EReaderControl0IsScan(d.registerControl0) && EReaderControl0IsLedEnable(d.registerControl0))
        d.io->request_irq(1u << 13);
}

bool EReader::ready() const {
    return EReaderControl0IsScan(device_->registerControl0) && !device_->inserted;
}

bool EReader::insert(std::span<const uint8_t> strip) {
    if (!ready() || (strip.size()!=2912 && strip.size()!=1872)) return false;
    auto* ereader = device_.get();
    const auto* cdata = strip.data();
    const size_t blocks = strip.size()/104;
    const int base = blocks==28 ? 25 : 1;
    size_t i;
    ereader->scanX = -24;
    ereader->inserted = true;
    std::memset(ereader->dots,0,sizeof(ereader->dots));
    for (i = 0; i < blocks + 1; ++i) {
        uint8_t* origin = &ereader->dots[35 * i + 200];
        _eReaderAnchor(&origin[EREADER_DOTCODE_STRIDE * 0]);
        _eReaderAnchor(&origin[EREADER_DOTCODE_STRIDE * 35]);
        _eReaderAddress(origin, base + i);
    }
    for (i = 0; i < blocks; ++i) {
        uint8_t block[1040];
        uint8_t* origin = &ereader->dots[35 * i + 200];
        _eReaderAlignment(&origin[EREADER_DOTCODE_STRIDE * 2]);
        _eReaderAlignment(&origin[EREADER_DOTCODE_STRIDE * 37]);

        const uint8_t* blockData = &cdata[i * 104];
        int b;
        for (b = 0; b < 104; ++b) {
            const int* nybble5;
            nybble5 = EREADER_NYBBLE_5BIT[blockData[b] >> 4];
            block[b * 10 + 0] = nybble5[0];
            block[b * 10 + 1] = nybble5[1];
            block[b * 10 + 2] = nybble5[2];
            block[b * 10 + 3] = nybble5[3];
            block[b * 10 + 4] = nybble5[4];
            nybble5 = EREADER_NYBBLE_5BIT[blockData[b] & 0xF];
            block[b * 10 + 5] = nybble5[0];
            block[b * 10 + 6] = nybble5[1];
            block[b * 10 + 7] = nybble5[2];
            block[b * 10 + 8] = nybble5[3];
            block[b * 10 + 9] = nybble5[4];
        }

        b = 0;
        int y;
        for (y = 0; y < 3; ++y) {
            memcpy(&origin[EREADER_DOTCODE_STRIDE * (4 + y) + 7], &block[b], 26);
            b += 26;
        }
        for (y = 0; y < 26; ++y) {
            memcpy(&origin[EREADER_DOTCODE_STRIDE * (7 + y) + 3], &block[b], 34);
            b += 34;
        }
        for (y = 0; y < 3; ++y) {
            memcpy(&origin[EREADER_DOTCODE_STRIDE * (33 + y) + 7], &block[b], 26);
            b += 26;
        }
    }

    return true;
}
void _eReaderReset(GBACartEReader* ereader) {
    memset(ereader->data, 0, sizeof(ereader->data));
    ereader->registerUnk = 0;
    ereader->registerReset = 4;
    ereader->registerControl0 = 0;
    ereader->registerControl1 = 0x80;
    ereader->registerLed = 0;
    ereader->row_delay = 0;
    ereader->state = 0;
    ereader->inserted = false;
    ereader->scanX = ereader->scanY = 0;
    ereader->activeRegister = 0;
}

void _eReaderWriteControl0(GBACartEReader* ereader, uint8_t value) {
    EReaderControl0 control = value & 0x7F;
    EReaderControl0 oldControl = ereader->registerControl0;
    if (ereader->state == EREADER_SERIAL_INACTIVE) {
        if (EReaderControl0IsClock(oldControl) && EReaderControl0IsData(oldControl) && !EReaderControl0IsData(control)) {
            ereader->state = EREADER_SERIAL_STARTING;
            ereader->byte = 0;
        }
    } else if (EReaderControl0IsClock(oldControl) && !EReaderControl0IsData(oldControl) && EReaderControl0IsData(control)) {
        ereader->state = EREADER_SERIAL_INACTIVE;

    } else if (ereader->state == EREADER_SERIAL_STARTING) {
        if (EReaderControl0IsClock(oldControl) && !EReaderControl0IsData(oldControl) && !EReaderControl0IsClock(control)) {
            ereader->state = EREADER_SERIAL_BIT_0;
            ereader->command = EREADER_COMMAND_IDLE;
        }
    } else if (EReaderControl0IsClock(oldControl) && !EReaderControl0IsClock(control)) {

        // TODO: Improve direction control
        if (EReaderControl0IsDirection(control)) {
            ereader->byte |= EReaderControl0GetData(control) << (7 - (ereader->state - EREADER_SERIAL_BIT_0));
            ++ereader->state;
            if (ereader->state == EREADER_SERIAL_END_BIT) {

                switch (ereader->command) {
                case EREADER_COMMAND_IDLE:
                    ereader->command = ereader->byte;
                    break;
                case EREADER_COMMAND_SET_INDEX:
                    ereader->activeRegister = ereader->byte;
                    ereader->command = EREADER_COMMAND_WRITE_DATA;
                    break;
                case EREADER_COMMAND_WRITE_DATA:
                    switch (ereader->activeRegister & 0x7F) {
                    case 0:
                    case 0x57:
                    case 0x58:
                    case 0x59:
                    case 0x5A:
                        // Read-only

                        break;
                    default:
                        if ((ereader->activeRegister & 0x7F) > 0x5A) {

                            break;
                        }
                        ereader->serial[ereader->activeRegister & 0x7F] = ereader->byte;
                        break;
                    }
                    ++ereader->activeRegister;
                    break;
                default:

                    break;
                }
                ereader->state = EREADER_SERIAL_BIT_0;
                ereader->byte = 0;
            }
        } else if (ereader->command == EREADER_COMMAND_READ_DATA) {
            if (ereader->state == EREADER_SERIAL_END_BIT) ereader->state = EREADER_SERIAL_BIT_0;
            int bit = ereader->serial[ereader->activeRegister & 0x7F] >> (7 - (ereader->state - EREADER_SERIAL_BIT_0));
            control = EReaderControl0SetData(control, bit);
            ++ereader->state;
            if (ereader->state == EREADER_SERIAL_END_BIT) {
                ++ereader->activeRegister;

            }
        }
    } else if (!EReaderControl0IsDirection(control)) {
        // Clear the error bit
        control = EReaderControl0ClearData(control);
    }
    ereader->registerControl0 = control;
    if (!EReaderControl0IsScan(control) || !EReaderControl0IsLedEnable(control)) ereader->row_delay = 0;
    if (!EReaderControl0IsScan(oldControl) && EReaderControl0IsScan(control)) {
        if (ereader->scanX > 1000) {
            ereader->inserted = false;
        }
        ereader->scanX = 0;
        ereader->scanY = 0;
    } else if (EReaderControl0IsLedEnable(control) && EReaderControl0IsScan(control) && !EReaderControl1IsScanline(ereader->registerControl1)) {
        _eReaderReadData(ereader);
    }

}

void _eReaderWriteControl1(GBACartEReader* ereader, uint8_t value) {
    EReaderControl1 control = (value & 0x32) | 0x80;
    ereader->registerControl1 = control;
    if (EReaderControl0IsScan(ereader->registerControl0) && !EReaderControl1IsScanline(control)) {
        if (ereader->scanY < 65536) ++ereader->scanY;
        if (ereader->scanY == (ereader->serial[0x15] | (ereader->serial[0x14] << 8))) {
            ereader->scanY = 0;
            if (ereader->scanX < 3400) {
                ereader->scanX += 210;
            }
        }
        _eReaderReadData(ereader);
    }

}

void _eReaderReadData(GBACartEReader* ereader) {
    memset(ereader->data, 0, EREADER_BLOCK_SIZE);
    if (ereader->inserted) {
        int y = ereader->scanY - 10;
        if (y < 0 || y >= 120) {
            memset(ereader->data, 0, EREADER_BLOCK_SIZE);
        } else {
            int i;
            uint8_t* origin = &ereader->dots[EREADER_DOTCODE_STRIDE * (y / 3) + 16];
            for (i = 0; i < 20; ++i) {
                uint16_t word = 0;
                int x = ereader->scanX + i * 16;
                word |= origin[(x +  0) / 3] << 8;
                word |= origin[(x +  1) / 3] << 9;
                word |= origin[(x +  2) / 3] << 10;
                word |= origin[(x +  3) / 3] << 11;
                word |= origin[(x +  4) / 3] << 12;
                word |= origin[(x +  5) / 3] << 13;
                word |= origin[(x +  6) / 3] << 14;
                word |= origin[(x +  7) / 3] << 15;
                word |= origin[(x +  8) / 3];
                word |= origin[(x +  9) / 3] << 1;
                word |= origin[(x + 10) / 3] << 2;
                word |= origin[(x + 11) / 3] << 3;
                word |= origin[(x + 12) / 3] << 4;
                word |= origin[(x + 13) / 3] << 5;
                word |= origin[(x + 14) / 3] << 6;
                word |= origin[(x + 15) / 3] << 7;
                ereader->data[19 - i] = word;
            }
        }
    }
    ereader->registerControl1 = EReaderControl1FillScanline(ereader->registerControl1);
    if (EReaderControl0IsLedEnable(ereader->registerControl0)) {
        // The sensor exposes a row after the LED integration interval.
        // Reasserting Game Pak IRQ inside the acknowledge write can prevent
        // the reader from ever returning to the image decoder.
        ereader->row_delay = std::clamp(unsigned(ereader->registerLed) * 2u, 1u, 0x4000u);
    }
}
} // namespace gba

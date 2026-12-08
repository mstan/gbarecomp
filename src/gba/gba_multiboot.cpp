// SPDX-License-Identifier: MPL-2.0
#include "gba_multiboot.h"
#include "gba_bus.h"

namespace gba {
namespace {
constexpr uint32_t kIo = 0x04000000u;
constexpr uint16_t kSerialIrq = 0x0080u;
constexpr uint32_t kRam = 0x02000000u;

uint32_t crc_word(uint32_t crc, uint32_t word, uint32_t polynomial) {
    crc ^= word;
    for (unsigned bit = 0; bit != 32; ++bit)
        crc = (crc >> 1) ^ ((crc & 1u) ? polynomial : 0u);
    return crc;
}
} // namespace

bool GbaMultibootReceiver::begin(unsigned cable_port) {
    if (cable_port == 0 || cable_port > 3) return false;
    *this = GbaMultibootReceiver{};
    port = uint8_t(cable_port);
    // The protocol permits receiver-chosen bytes. These stable choices avoid
    // injecting host randomness into rollback or same-build peer agreement.
    client = uint8_t(0x10u + 0x29u * port);
    random = uint8_t(0x20u + 0x17u * port);
    phase = Phase::Recognition;
    return true;
}

bool GbaMultibootReceiver::valid() const {
    if (phase > Phase::Failed || half > 1 || (selected & ~0x0eu)) return false;
    if (phase == Phase::Idle) return port == 0;
    if (port < 1 || port > 3 || (wire_mode && wire_mode != 0x1000u && wire_mode != 0x2000u))
        return false;
    if (normal() && port != 1) return false;
    if (header_bytes > 0xc0u || (header_bytes & 1u) || payload_bytes > 0x3ff40u ||
        (payload_bytes & 15u) || received > payload_bytes || (received & 3u)) return false;
    if (phase >= Phase::Data && phase <= Phase::Ready && payload_bytes < 0x100u) return false;
    return phase != Phase::Ready || (received == payload_bytes && half == 0);
}

void GbaMultibootReceiver::publish(GbaBus& bus, uint32_t echo) {
    if (!irq_saved) { saved_ie = bus.read16(kIo + 0x200u); irq_saved = true; }
    bus.write16(kIo + 0x200u, bus.read16(kIo + 0x200u) | kSerialIrq);
    bus.write16(kIo + 0x134u, 0); // actual serial mode, not GPIO
    if (normal()) {
        bus.write32(kIo + 0x120u, (uint32_t(response) << 16) | (echo & 0xffffu));
        // External-clock normal transfer must be armed before the master starts.
        bus.write16(kIo + 0x128u, 0x5080u);
    } else {
        bus.write16(kIo + 0x12au, response);
        bus.write16(kIo + 0x128u, 0x6003u);
    }
}

void GbaMultibootReceiver::release_irq(GbaBus& bus) {
    if (irq_saved) bus.write16(kIo + 0x200u,
        (bus.read16(kIo + 0x200u) & ~kSerialIrq) | (saved_ie & kSerialIrq));
}

bool GbaMultibootReceiver::peer_bytes(GbaBus& bus, std::array<uint8_t, 3>& out,
                                     uint8_t own) const {
    out.fill(0xff);
    if (normal()) { out[0] = own; return selected == 2u; }
    for (unsigned peer = 1; peer != 4; ++peer) {
        if (!(selected & (1u << peer))) continue;
        const uint16_t value = bus.read16(kIo + 0x120u + peer * 2u);
        if ((value >> 8) != 0x73u) return false;
        out[peer - 1] = uint8_t(value);
    }
    return true;
}

void GbaMultibootReceiver::receive_word(GbaBus& bus, uint32_t encoded) {
    seed = 0x6f646573u * seed + 1u;
    const uint32_t address = kRam + 0xc0u + received;
    const uint32_t value = encoded ^ (0u - address) ^ seed ^
                           (normal() ? 0x43202f2fu : 0x6465646fu);
    checksum = crc_word(checksum, value, normal() ? 0xc37bu : 0xa517u);
    bus.write32(address, value);
    received += 4u;
}

bool GbaMultibootReceiver::consume(GbaBus& bus, uint32_t word) {
    const uint16_t command = uint16_t(word);
    const uint16_t own_bit = uint16_t(1u << port);
    switch (phase) {
    case Phase::Recognition:
        response = 0x7200u | own_bit;
        if ((command & 0xfff0u) == 0x6100u) {
            selected = command & 0x0eu;
            if (!(selected & own_bit)) return true;
            if (normal() && selected != 2u) return false;
            phase = Phase::Header;
            header_bytes = 0;
            response = 0x6000u | own_bit;
        }
        return true;
    case Phase::Header:
        bus.write16(kRam + header_bytes, command);
        header_bytes += 2u;
        if (header_bytes == 0xc0u) {
            // Cartridge header integrity, with no embedded proprietary logo.
            unsigned sum = 0x19u;
            for (uint32_t at = 0xa0u; at <= 0xbdu; ++at) sum += bus.read8(kRam + at);
            if (sum & 0xffu) return false;
            phase = Phase::HeaderDone;
            response = own_bit;
        } else response = uint16_t(((0xc0u - header_bytes) / 2u) << 8) | own_bit;
        return true;
    case Phase::HeaderDone:
    case Phase::Palette:
        if ((command & 0xff00u) == 0x6300u) {
            palette = uint8_t(command);
            response = 0x7300u | client;
            phase = Phase::Palette;
            return true;
        }
        if ((command & 0xff00u) == 0x6400u && phase == Phase::Palette) {
            if (!peer_bytes(bus, clients, client)) return false;
            handshake = uint8_t(command);
            seed = palette | (uint32_t(clients[0]) << 8) |
                   (uint32_t(clients[1]) << 16) | (uint32_t(clients[2]) << 24);
            response = 0x7300u | random;
            phase = Phase::Length;
            return true;
        }
        response = 0x7200u | own_bit;
        return (command & 0xfff0u) == 0x6200u;
    case Phase::Length:
        if (!peer_bytes(bus, randoms, random)) return false;
        // SWI25 sends payload length/4-0x34, excluding the earlier header.
        payload_bytes = (uint32_t(command) + 0x34u) * 4u;
        if (payload_bytes < 0x100u || payload_bytes > 0x3ff40u || (payload_bytes & 15u))
            return false;
        finish = handshake | (uint32_t(randoms[0]) << 8) |
                 (uint32_t(randoms[1]) << 16) | (uint32_t(randoms[2]) << 24);
        checksum = normal() ? 0xc387u : 0xfff8u;
        received = partial = half = 0;
        response = 0x00c0u;
        phase = Phase::Data;
        return true;
    case Phase::Data:
        if (normal()) receive_word(bus, word);
        else if (!half) { partial = command; half = 1; }
        else { receive_word(bus, partial | (uint32_t(command) << 16)); half = 0; }
        response = uint16_t(0xc0u + received + (half ? 2u : 0u));
        if (received == payload_bytes && !half) phase = Phase::Completion;
        return true;
    case Phase::Completion:
        if (command == 0x65u) {
            if (response != 0x75u)
                checksum = crc_word(checksum, finish, normal() ? 0xc37bu : 0xa517u);
            response = 0x75u;
            return true;
        }
        if (command != 0x66u || response != 0x75u) return false;
        response = uint16_t(checksum);
        phase = Phase::Checksum;
        return true;
    case Phase::Checksum:
        if (command != uint16_t(checksum)) return false;
        // Publish the real downloaded boot metadata only after CRC agreement.
        bus.write8(kRam + 0xc4u, normal() ? 2u : 3u);
        bus.write8(kRam + 0xc5u, port);
        phase = Phase::Ready;
        return true;
    default: return false;
    }
}

GbaMultibootReceiver::Result GbaMultibootReceiver::poll(GbaBus& bus,
                                                       uint16_t master_control) {
    if (phase == Phase::Ready) return Result::ReadyToStart;
    if (phase == Phase::Failed || phase == Phase::Idle) return Result::Failed;
    const uint16_t mode = master_control & 0x3000u;
    if (mode != 0x1000u && mode != 0x2000u) {
        if (phase == Phase::Recognition) return Result::Waiting;
        phase = Phase::Failed; release_irq(bus); return Result::Failed;
    }
    if (wire_mode != mode) {
        if (phase != Phase::Recognition || (mode == 0x1000u && port != 1)) {
            phase = Phase::Failed;
            release_irq(bus);
            return Result::Failed;
        }
        wire_mode = mode;
        bus.write16(kIo + 0x202u, kSerialIrq);
        publish(bus, 0);
        return Result::Waiting;
    }
    if (!(bus.read16(kIo + 0x202u) & kSerialIrq)) return Result::Waiting;
    bus.write16(kIo + 0x202u, kSerialIrq);
    const uint32_t word = normal() ? bus.read32(kIo + 0x120u) : bus.read16(kIo + 0x120u);
    if (!consume(bus, word)) {
        phase = Phase::Failed; release_irq(bus); return Result::Failed;
    }
    if (phase == Phase::Ready) { release_irq(bus); return Result::ReadyToStart; }
    publish(bus, word);
    return Result::Waiting;
}

bool GbaMultibootSender::begin(GbaBus& bus, uint32_t parameters,
                              uint32_t transfer_mode) {
    *this = GbaMultibootSender{};
    const uint32_t region = parameters >> 24;
    if ((region != 2u && region != 3u) || (parameters & 3u) ||
        ((parameters + 0x4bu) >> 24) != region || transfer_mode > 2u ||
        !bus.io().serial_device()) return false;
    for (uint32_t channel = 0; channel != 4; ++channel)
        if (bus.read16(kIo + 0xbau + channel * 12u) & 0x8000u) return false;
    mode = transfer_mode;
    selected = bus.read8(parameters + 0x1eu) & 0x0eu;
    if (!selected || (normal() && selected != 2u)) return false;
    source = bus.read32(parameters + 0x20u);
    const uint32_t end = bus.read32(parameters + 0x24u);
    if ((source | end) & 3u || end < source) return false;
    bytes = end - source;
    if (bytes < 0x100u || bytes > 0x3ff40u || (bytes & 15u)) return false;
    for (unsigned peer = 1; peer != 4; ++peer)
        if ((selected & (1u << peer)) && (reply(bus, peer) >> 8) != 0x73u) return false;
    seed = bus.read8(parameters + 0x1cu);
    for (unsigned peer = 1; peer != 4; ++peer)
        seed |= uint32_t(bus.read8(parameters + 0x18u + peer)) << (peer * 8u);
    // The parameter handshake byte is for normal mode. Multiplayer takes
    // the low byte of the actual completed 64hh master exchange.
    finish = normal() ? bus.read8(parameters + 0x14u) : uint8_t(bus.read16(kIo + 0x120u));
    checksum = normal() ? 0xc387u : 0xfff8u;
    phase = Phase::Delay;
    return true;
}

bool GbaMultibootSender::valid() const {
    if (phase > Phase::Failed || mode > 2u || (selected & ~0x0eu) ||
        post_delay > 1u || ready_polled > 1u) return false;
    if (phase == Phase::Idle || phase == Phase::Failed) return true;
    return selected && (!normal() || selected == 2u) &&
        bytes >= 0x100u && bytes <= 0x3ff40u && !(bytes & 15u) &&
        offset <= bytes && !(offset & 3u) && !(source & 3u) &&
        uint64_t(source) + bytes <= UINT32_MAX;
}

std::array<uint32_t, GbaMultibootSender::kWords> GbaMultibootSender::words() const {
    return {0x4d425331u, uint32_t(phase), mode, selected, source, bytes, offset,
            seed, checksum, finish, encoded, post_delay, ready_polled, 0, 0, 0};
}
bool GbaMultibootSender::restore(const std::array<uint32_t, kWords>& data) {
    if (data[0] != 0x4d425331u || data[13] || data[14] || data[15]) return false;
    GbaMultibootSender staged;
    staged.phase = Phase(data[1]); staged.mode = data[2]; staged.selected = data[3];
    staged.source = data[4]; staged.bytes = data[5]; staged.offset = data[6];
    staged.seed = data[7]; staged.checksum = data[8]; staged.finish = data[9];
    staged.encoded = data[10]; staged.post_delay = data[11]; staged.ready_polled = data[12];
    if (!staged.valid()) return false;
    *this = staged;
    return true;
}

uint16_t GbaMultibootSender::reply(GbaBus& bus, unsigned peer) const {
    return normal() && peer != 1 ? 0xffffu : bus.read16(kIo + 0x120u + peer * 2u);
}
bool GbaMultibootSender::replies_equal(GbaBus& bus, uint16_t value) const {
    for (unsigned peer = 1; peer != 4; ++peer)
        if ((selected & (1u << peer)) && reply(bus, peer) != value) return false;
    return true;
}

GbaMultibootSenderStep GbaMultibootSender::send(GbaBus& bus, uint32_t word,
                                               Phase waiting) {
    bus.write16(kIo + 0x134u, 0);
    if (normal()) bus.write32(kIo + 0x120u, word);
    else bus.write16(kIo + 0x12au, uint16_t(word));
    const uint16_t control = mode == 0 ? 0x1001u : mode == 2 ? 0x1003u : 0x2003u;
    phase = waiting;
    post_delay = 0;
    bus.write16(kIo + 0x128u, control | 0x80u);
    return {GbaMultibootSenderStep::Kind::WaitSerial, 0, 1};
}

GbaMultibootSenderStep GbaMultibootSender::poll(GbaBus& bus) {
    using Kind = GbaMultibootSenderStep::Kind;
    if (phase == Phase::Idle || phase == Phase::Failed) return {Kind::Finished, 0, 1};
    if (phase == Phase::Done) return {Kind::Finished, 0, 0};
    if (!bus.io().serial_device()) { phase = Phase::Failed; return {Kind::Finished, 0, 1}; }
    switch (phase) {
    case Phase::Delay:
        phase = Phase::SendLength;
        return {Kind::WaitCycles, 1u << 20, 1};
    case Phase::SendLength: return send(bus, bytes / 4u - 0x34u, Phase::WaitLength);
    case Phase::SendLow:
        if (offset == bytes) {
            checksum = crc_word(checksum, finish, normal() ? 0xc37bu : 0xa517u);
            phase = Phase::SendReady;
            return poll(bus);
        } else {
            const uint32_t value = bus.read32(source + offset);
            checksum = crc_word(checksum, value, normal() ? 0xc37bu : 0xa517u);
            seed = 0x6f646573u * seed + 1u;
            encoded = value ^ (0u - (kRam + 0xc0u + offset)) ^ seed ^
                      (normal() ? 0x43202f2fu : 0x6465646fu);
            return send(bus, normal() ? encoded : uint16_t(encoded), Phase::WaitLow);
        }
    case Phase::SendHigh: return send(bus, encoded >> 16, Phase::WaitHigh);
    case Phase::SendReady: return send(bus, 0x65u, Phase::WaitReady);
    case Phase::SendSignal: return send(bus, 0x66u, Phase::WaitSignal);
    case Phase::SendChecksum: return send(bus, checksum, Phase::WaitChecksum);
    default: break;
    }
    const uint16_t control = bus.read16(kIo + 0x128u);
    if (!normal() && (control & 0x40u)) {
        phase = Phase::Failed;
        return {Kind::Finished, 0, 1};
    }
    if (control & 0x80u) return {Kind::WaitSerial, 0, 1};
    if (!post_delay) {
        post_delay = 1;
        // The serial protocol's actual settling interval, not a host timeout.
        return {Kind::WaitCycles, 604u, 1};
    }
    switch (phase) {
    case Phase::WaitLength:
        for (unsigned peer = 1; peer != 4; ++peer) {
            const uint16_t value = reply(bus, peer);
            if ((selected & (1u << peer)) && (value >> 8) != 0x73u) {
                phase = Phase::Failed;
                return {Kind::Finished, 0, 1};
            }
            finish |= uint32_t(uint8_t(value)) << (peer * 8u);
        }
        phase = Phase::SendLow;
        return poll(bus);
    case Phase::WaitLow:
        if (normal()) { offset += 4u; phase = Phase::SendLow; }
        else phase = Phase::SendHigh;
        return poll(bus);
    case Phase::WaitHigh:
        offset += 4u;
        phase = Phase::SendLow;
        return poll(bus);
    case Phase::WaitReady:
        if (!ready_polled) { ready_polled = 1; phase = Phase::SendReady; return poll(bus); }
        if (replies_equal(bus, 0x75u)) { phase = Phase::SendSignal; return poll(bus); }
        for (unsigned peer = 1; peer != 4; ++peer) {
            if (!(selected & (1u << peer))) continue;
            const auto value = reply(bus, peer);
            if (value != 0x74u && value != 0x75u) {
                phase = Phase::Failed; return {Kind::Finished, 0, 1};
            }
        }
        phase = Phase::SendReady;
        return poll(bus);
    case Phase::WaitSignal:
        if (!replies_equal(bus, 0x75u)) { phase = Phase::Failed; return {Kind::Finished, 0, 1}; }
        phase = Phase::SendChecksum;
        return poll(bus);
    case Phase::WaitChecksum:
        phase = replies_equal(bus, uint16_t(checksum)) ? Phase::Done : Phase::Failed;
        return {Kind::Finished, 0, phase == Phase::Done ? 0u : 1u};
    default:
        phase = Phase::Failed;
        return {Kind::Finished, 0, 1};
    }
}
} // namespace gba

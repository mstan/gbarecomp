// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <cstdint>

namespace gba {
class GbaBus;

// Native receiving-machine boot state. The enclosing cable session serializes
// every field; no host clock, pointer, thread or compiler belongs to it.
struct GbaMultibootReceiver {
    static constexpr uint32_t kResumePc = 0x3e00u;
    enum class Phase : uint8_t { Idle, Recognition, Header, HeaderDone, Palette,
                                Length, Data, Completion, Checksum, Ready, Failed };
    enum class Result { Waiting, ReadyToStart, Failed };
    Phase phase = Phase::Idle;
    uint8_t port = 0, selected = 0, palette = 0, handshake = 0;
    uint8_t client = 0, random = 0, half = 0;
    uint16_t wire_mode = 0, response = 0, saved_ie = 0;
    bool irq_saved = false;
    uint32_t header_bytes = 0, payload_bytes = 0, received = 0;
    uint32_t partial = 0, seed = 0, checksum = 0, finish = 0;
    std::array<uint8_t, 3> clients{0xff, 0xff, 0xff};
    std::array<uint8_t, 3> randoms{0xff, 0xff, 0xff};

    bool begin(unsigned cable_port);
    // Called at a synchronized session edge. The real endpoint's serial IRQ
    // latch identifies a completed transfer, including repeated equal words.
    Result poll(GbaBus&, uint16_t master_control);
    bool valid() const;
    bool ready() const { return phase == Phase::Ready; }
    template<class Archive> void state(Archive& a) { fields(a, *this); }
    template<class Archive> void state(Archive& a) const { fields(a, *this); }
private:
    template<class Archive, class Self> static void fields(Archive& a, Self& s) {
        a(s.phase, s.port, s.selected, s.palette, s.handshake, s.client, s.random, s.half,
          s.wire_mode, s.response, s.saved_ie, s.irq_saved, s.header_bytes, s.payload_bytes,
          s.received, s.partial, s.seed, s.checksum, s.finish, s.clients, s.randoms);
    }
    bool normal() const { return wire_mode == 0x1000u; }
    void publish(GbaBus&, uint32_t echo);
    void release_irq(GbaBus&);
    bool peer_bytes(GbaBus&, std::array<uint8_t, 3>&, uint8_t own) const;
    bool consume(GbaBus&, uint32_t word);
    void receive_word(GbaBus&, uint32_t encoded);
};

// One bounded native sender step. The firmware adapter stores its explicit
// words in the guest stack before waiting; no C++ frame survives suspension.
struct GbaMultibootSenderStep {
    enum class Kind { WaitCycles, WaitSerial, Finished };
    Kind kind = Kind::Finished;
    uint32_t cycles = 0, result = 1;
};
struct GbaMultibootSender {
    enum class Phase : uint32_t { Idle, Delay, SendLength, WaitLength,
        SendLow, WaitLow, SendHigh, WaitHigh, SendReady, WaitReady,
        SendSignal, WaitSignal, SendChecksum, WaitChecksum, Done, Failed };
    static constexpr unsigned kWords = 16;
    Phase phase = Phase::Idle;
    uint32_t mode = 0, selected = 0, source = 0, bytes = 0, offset = 0;
    uint32_t seed = 0, checksum = 0, finish = 0, encoded = 0;
    uint32_t post_delay = 0, ready_polled = 0;

    bool begin(GbaBus&, uint32_t parameters, uint32_t transfer_mode);
    GbaMultibootSenderStep poll(GbaBus&);
    std::array<uint32_t, kWords> words() const;
    bool restore(const std::array<uint32_t, kWords>&);
    bool valid() const;
private:
    bool normal() const { return mode != 1u; }
    uint16_t reply(GbaBus&, unsigned peer) const;
    GbaMultibootSenderStep send(GbaBus&, uint32_t word, Phase waiting);
    bool replies_equal(GbaBus&, uint16_t value) const;
};
} // namespace gba

// gba_audio.cpp — see gba_audio.h. SOUND1/2 (square), SOUND3 (wave RAM),
// SOUND4 (noise), and Direct Sound A/B FIFOs, mixed in mix_one_sample().

#include "gba_audio.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "snapshot.h"

namespace gba {

namespace {

// Duty patterns for the four duty cycles (12.5 / 25 / 50 / 75 %).
// 8-step waveform; each entry is "1 if output high at this phase".
constexpr uint8_t kDutyPatterns[4][8] = {
    {0, 0, 0, 0, 0, 0, 0, 1},  // 12.5%
    {1, 0, 0, 0, 0, 0, 0, 1},  // 25%
    {1, 0, 0, 0, 0, 1, 1, 1},  // 50%
    {0, 1, 1, 1, 1, 1, 1, 0},  // 75% (alias of 25% inverted)
};

constexpr std::size_t kRingSize = 1u << 14;  // 16384 samples ~ 0.5 s

bool fifo_trace_enabled() {
#if GBARECOMP_DEBUG_RINGS
    static const bool enabled = [] {
        const char* value = std::getenv("GBARECOMP_AUDIO_FIFO_TRACE");
        return value && *value && *value != '0';
    }();
    return enabled;
#else
    return false;
#endif
}

}  // namespace

GbaAudio::GbaAudio() {
    ring_.assign(kRingSize, StereoFrame{});
    ring_rate_.assign(kRingSize, 0);
#if GBARECOMP_DEBUG_RINGS
    cap_ring_.assign(kCapRingSize, CapSample{});
#endif
    reset();
}
GbaAudio::~GbaAudio() = default;

void GbaAudio::serialize(gbarecomp::debug::SnapshotWriter& w) const {
    // Channels + FIFOs are POD nested structs (no pointers); raw bytes
    // are stable within a build and the snapshot version gates layout.
    w.bytes(&ch1_, sizeof(ch1_));
    w.bytes(&ch2_, sizeof(ch2_));
    w.bytes(&ch3_, sizeof(ch3_));
    w.bytes(&ch4_, sizeof(ch4_));
    w.bytes(wave_ram_, sizeof(wave_ram_));
    w.boolean(master_enable_);
    w.u8(volume_l_);
    w.u8(volume_r_);
    w.boolean(ch1_left_enable_);
    w.boolean(ch1_right_enable_);
    w.boolean(ch2_left_enable_);
    w.boolean(ch2_right_enable_);
    w.boolean(ch3_left_enable_);
    w.boolean(ch3_right_enable_);
    w.boolean(ch4_left_enable_);
    w.boolean(ch4_right_enable_);
    w.u8(dmg_volume_ratio_);
    w.bytes(&fifo_a_, sizeof(fifo_a_));
    w.bytes(&fifo_b_, sizeof(fifo_b_));
    w.boolean(direct_a_left_);
    w.boolean(direct_a_right_);
    w.boolean(direct_a_timer1_);
    w.boolean(direct_a_full_volume_);
    w.boolean(direct_b_left_);
    w.boolean(direct_b_right_);
    w.boolean(direct_b_timer1_);
    w.boolean(direct_b_full_volume_);
    w.u16(soundbias_);
    w.u32(cycles_per_sample_);
    w.u32(cycle_accumulator_);
    // Pending host output ring so playback resumes seamlessly.
    w.u32(static_cast<uint32_t>(ring_.size()));
    if (!ring_.empty()) w.bytes(ring_.data(), ring_.size() * sizeof(StereoFrame));
    w.u64(ring_head_);
    w.u64(ring_tail_);
    w.u64(samples_generated_);
    w.bytes(current_samples_, sizeof(current_samples_));
    w.u32(sample_index_);
}

void GbaAudio::deserialize(gbarecomp::debug::SnapshotReader& r) {
    r.bytes(&ch1_, sizeof(ch1_));
    r.bytes(&ch2_, sizeof(ch2_));
    r.bytes(&ch3_, sizeof(ch3_));
    r.bytes(&ch4_, sizeof(ch4_));
    r.bytes(wave_ram_, sizeof(wave_ram_));
    master_enable_    = r.boolean();
    volume_l_         = r.u8();
    volume_r_         = r.u8();
    ch1_left_enable_  = r.boolean();
    ch1_right_enable_ = r.boolean();
    ch2_left_enable_  = r.boolean();
    ch2_right_enable_ = r.boolean();
    ch3_left_enable_ = r.boolean();
    ch3_right_enable_ = r.boolean();
    ch4_left_enable_ = r.boolean();
    ch4_right_enable_ = r.boolean();
    dmg_volume_ratio_ = r.u8();
    r.bytes(&fifo_a_, sizeof(fifo_a_));
    r.bytes(&fifo_b_, sizeof(fifo_b_));
    direct_a_left_        = r.boolean();
    direct_a_right_       = r.boolean();
    direct_a_timer1_      = r.boolean();
    direct_a_full_volume_ = r.boolean();
    direct_b_left_        = r.boolean();
    direct_b_right_       = r.boolean();
    direct_b_timer1_      = r.boolean();
    direct_b_full_volume_ = r.boolean();
    soundbias_         = r.u16();
    cycles_per_sample_ = r.u32();
    cycle_accumulator_ = r.u32();
    uint32_t ring_len = r.u32();
    if (!r.ok() || ring_len != kRingSize ||
        r.remaining() < kRingSize * sizeof(StereoFrame) + 28 + sizeof(current_samples_)) {
        r.reject(); return;
    }
    ring_.assign(ring_len, StereoFrame{});
    ring_rate_.assign(ring_len, 0);
    if (ring_len) r.bytes(ring_.data(), ring_len * sizeof(StereoFrame));
    const auto head = r.u64(), tail = r.u64();
    if (head >= kRingSize || tail >= kRingSize) { r.reject(); return; }
    ring_head_ = static_cast<std::size_t>(head);
    ring_tail_ = static_cast<std::size_t>(tail);
    samples_generated_ = r.u64();
    r.bytes(current_samples_, sizeof(current_samples_));
    sample_index_      = r.u32();
    if (sample_index_ > kMaxSamplesPerEvent || volume_l_ > 7 || volume_r_ > 7 ||
        dmg_volume_ratio_ > 3 || cycles_per_sample_ != (512u >> (soundbias_ >> 14)) ||
        cycle_accumulator_ > kSampleEventCycles) r.reject();
    std::fill(std::begin(current_sample_rates_), std::end(current_sample_rates_), uint8_t{0});
}

void GbaAudio::reset() {
    ch1_ = Sound1{};
    ch2_ = Sound2{};
    ch3_ = Sound3{};
    ch4_ = Sound4{};
    std::fill(std::begin(wave_ram_), std::end(wave_ram_), uint8_t{0});
    master_enable_ = false;
    volume_l_ = 7;
    volume_r_ = 7;
    ch1_left_enable_  = false;
    ch1_right_enable_ = false;
    ch2_left_enable_  = false;
    ch2_right_enable_ = false;
    ch3_left_enable_  = false;
    ch3_right_enable_ = false;
    ch4_left_enable_  = false;
    ch4_right_enable_ = false;
    dmg_volume_ratio_ = 1;
    fifo_reset(fifo_a_);
    fifo_reset(fifo_b_);
    direct_a_left_ = false;
    direct_a_right_ = false;
    direct_a_timer1_ = false;
    direct_a_full_volume_ = false;
    direct_b_left_ = false;
    direct_b_right_ = false;
    direct_b_timer1_ = false;
    direct_b_full_volume_ = false;
    soundbias_ = 0x0200;
    cycles_per_sample_ = kDefaultCyclesPerSample;
    // mGBA schedules the GBA audio sample event at reset time and then
    // every 1024 CPU cycles. Prime the accumulator so the first host
    // tick emits that reset-time event, matching the oracle stream.
    cycle_accumulator_ = kSampleEventCycles;
    ring_head_ = ring_tail_ = 0;
    samples_generated_ = 0;
    sample_index_ = 0;
    std::fill(std::begin(current_samples_), std::end(current_samples_),
              StereoFrame{});
    trace_write_ = 0;
    trace_count_ = 0;
    std::fill(ring_.begin(), ring_.end(), StereoFrame{});
    psg_lp_[0] = {}; psg_lp_[1] = {};
}

void GbaAudio::write_io8(uint32_t off, uint8_t v) {
    // Promote to 16-bit writes by tracking the matching pair byte
    // via an internal cache. For now, treat any 8-bit write to a
    // pair as a partial update — only the byte changed counts.
    // The bus has the canonical store; we just need to react.
    switch (off) {
        // SOUND1CNT_L (0x060..0x061): sweep
        case 0x060: {
            sample_until_current_time();
            ch1_.sweep_shift    = static_cast<uint8_t>(v & 0x7);
            ch1_.sweep_decrease = (v & 0x08) != 0;
            ch1_.sweep_time     = static_cast<uint8_t>((v >> 4) & 0x7);
            break;
        }
        // SOUND1CNT_H (0x062..0x063): length+duty + envelope (same
        // layout as SOUND2CNT_L at 0x068).
        case 0x062: {
            sample_until_current_time();
            ch1_.length = static_cast<uint8_t>(64 - (v & 0x3F));
            ch1_.duty   = static_cast<uint8_t>((v >> 6) & 0x3);
            break;
        }
        case 0x063: {
            sample_until_current_time();
            ch1_.envelope_step     = static_cast<uint8_t>(v & 0x7);
            ch1_.envelope_increase = (v & 0x08) != 0;
            ch1_.envelope_initial  = static_cast<uint8_t>((v >> 4) & 0xF);
            break;
        }
        // SOUND1CNT_X (0x064..0x065): frequency + length-enable + initial
        case 0x064: {
            sample_until_current_time();
            ch1_.frequency = static_cast<uint16_t>(
                (ch1_.frequency & 0x0700) | v);
            break;
        }
        case 0x065: {
            sample_until_current_time();
            ch1_.frequency = static_cast<uint16_t>(
                (ch1_.frequency & 0x00FF) | (static_cast<uint16_t>(v & 0x7) << 8));
            ch1_.length_enabled = (v & 0x40) != 0;
            if (v & 0x80) ch1_trigger();
            break;
        }
        // SOUND2CNT_L (0x068..0x069): length+duty/envelope
        case 0x068: {
            sample_until_current_time();
            ch2_.length = static_cast<uint8_t>(64 - (v & 0x3F));
            ch2_.duty   = static_cast<uint8_t>((v >> 6) & 0x3);
            break;
        }
        case 0x069: {
            sample_until_current_time();
            ch2_.envelope_step    = static_cast<uint8_t>(v & 0x7);
            ch2_.envelope_increase = (v & 0x08) != 0;
            ch2_.envelope_initial = static_cast<uint8_t>((v >> 4) & 0xF);
            // Envelope of 0 with direction "decrease" silences the
            // DAC at next trigger; spec quirk we model on trigger.
            break;
        }
        // SOUND2CNT_H (0x06C..0x06D): frequency + length-enable + initial
        case 0x06C: {
            sample_until_current_time();
            ch2_.frequency = static_cast<uint16_t>(
                (ch2_.frequency & 0x0700) | v);
            break;
        }
        case 0x06D: {
            sample_until_current_time();
            ch2_.frequency = static_cast<uint16_t>(
                (ch2_.frequency & 0x00FF) | (static_cast<uint16_t>(v & 0x7) << 8));
            ch2_.length_enabled = (v & 0x40) != 0;
            if (v & 0x80) ch2_trigger();
            break;
        }
        // ── SOUND3 (wave RAM) ─────────────────────────────────────
        // SOUND3CNT_L (0x070): dimension (bit5), bank (bit6), DAC on (bit7).
        case 0x070: {
            sample_until_current_time();
            ch3_.two_banks = (v & 0x20) != 0;
            ch3_.bank      = static_cast<uint8_t>((v >> 6) & 0x1);
            ch3_.dac_on    = (v & 0x80) != 0;
            if (!ch3_.dac_on) ch3_.active = false;
            break;
        }
        // SOUND3CNT_H (0x072..0x073): length (0x072 bits0-7), volume code
        // (0x073 bits5-6 = SOUND3CNT_H bits13-14), force-75% (0x073 bit7).
        case 0x072: {
            sample_until_current_time();
            ch3_.length = static_cast<uint16_t>(256u - v);
            break;
        }
        case 0x073: {
            sample_until_current_time();
            ch3_.volume_code  = static_cast<uint8_t>((v >> 5) & 0x3);
            ch3_.force_volume = (v & 0x80) != 0;
            break;
        }
        // SOUND3CNT_X (0x074..0x075): frequency + length-enable + trigger.
        case 0x074: {
            sample_until_current_time();
            ch3_.frequency = static_cast<uint16_t>(
                (ch3_.frequency & 0x0700) | v);
            break;
        }
        case 0x075: {
            sample_until_current_time();
            ch3_.frequency = static_cast<uint16_t>(
                (ch3_.frequency & 0x00FF) |
                (static_cast<uint16_t>(v & 0x7) << 8));
            ch3_.length_enabled = (v & 0x40) != 0;
            if (v & 0x80) ch3_trigger();
            break;
        }
        // ── SOUND4 (noise) ────────────────────────────────────────
        // SOUND4CNT_L (0x078): length (bits0-5); 0x079: envelope (same
        // layout as SOUND2CNT_L high byte at 0x069).
        case 0x078: {
            sample_until_current_time();
            ch4_.length = static_cast<uint8_t>(64 - (v & 0x3F));
            break;
        }
        case 0x079: {
            sample_until_current_time();
            ch4_.envelope_step     = static_cast<uint8_t>(v & 0x7);
            ch4_.envelope_increase = (v & 0x08) != 0;
            ch4_.envelope_initial  = static_cast<uint8_t>((v >> 4) & 0xF);
            break;
        }
        // SOUND4CNT_H (0x07C): divisor (bits0-2), width (bit3), shift
        // (bits4-7); 0x07D: length-enable (bit6) + trigger (bit7).
        case 0x07C: {
            sample_until_current_time();
            ch4_.divisor_code = static_cast<uint8_t>(v & 0x7);
            ch4_.width_7bit   = (v & 0x08) != 0;
            ch4_.shift        = static_cast<uint8_t>((v >> 4) & 0xF);
            break;
        }
        case 0x07D: {
            sample_until_current_time();
            ch4_.length_enabled = (v & 0x40) != 0;
            if (v & 0x80) ch4_trigger();
            break;
        }
        // SOUNDCNT_L (0x080..0x081): master L/R volumes + channel routes
        case 0x080: {
            sample_until_current_time();
            volume_r_ = static_cast<uint8_t>(v & 0x7);
            volume_l_ = static_cast<uint8_t>((v >> 4) & 0x7);
            break;
        }
        case 0x081: {
            sample_until_current_time();
            // bits 0..3 = right enables (1=SOUND1, 2=SOUND2, ...)
            // bits 4..7 = left enables
            ch1_right_enable_ = (v & 0x01) != 0;
            ch2_right_enable_ = (v & 0x02) != 0;
            ch3_right_enable_ = (v & 0x04) != 0;
            ch4_right_enable_ = (v & 0x08) != 0;
            ch1_left_enable_  = (v & 0x10) != 0;
            ch2_left_enable_  = (v & 0x20) != 0;
            ch3_left_enable_  = (v & 0x40) != 0;
            ch4_left_enable_  = (v & 0x80) != 0;
            break;
        }
        // SOUNDCNT_H (0x082..0x083): DMG channel volume ratio +
        // SOUND A/B DMA controls. We only model the DMG ratio for
        // now (bits 0..1 of low byte).
        case 0x082: {
            dmg_volume_ratio_ = static_cast<uint8_t>(v & 0x3);
            direct_a_full_volume_ = (v & 0x04) != 0;
            direct_b_full_volume_ = (v & 0x08) != 0;
            break;
        }
        case 0x083: {
            direct_a_right_ = (v & 0x01) != 0;
            direct_a_left_  = (v & 0x02) != 0;
            direct_a_timer1_ = (v & 0x04) != 0;
            if (v & 0x08) fifo_clear_queue(fifo_a_);
            direct_b_right_ = (v & 0x10) != 0;
            direct_b_left_  = (v & 0x20) != 0;
            direct_b_timer1_ = (v & 0x40) != 0;
            if (v & 0x80) fifo_clear_queue(fifo_b_);
            break;
        }
        // SOUNDBIAS (0x088..0x089): bias + output resolution.
        case 0x088: {
            sample_until_current_time();
            update_soundbias(static_cast<uint16_t>(
                (soundbias_ & 0xFF00u) | v));
            break;
        }
        case 0x089: {
            sample_until_current_time();
            update_soundbias(static_cast<uint16_t>(
                (soundbias_ & 0x00FFu) |
                (static_cast<uint16_t>(v) << 8)));
            break;
        }
        // SOUNDCNT_X (0x084): master enable + per-channel ON flags
        case 0x084: {
            sample_until_current_time();
            master_enable_ = (v & 0x80) != 0;
            if (!master_enable_) {
                // Disabling kills all channel state per hardware.
                ch1_.active = false;
                ch2_.active = false;
                ch3_.active = false;
                ch4_.active = false;
            }
            break;
        }
        default:
            // Wave RAM (0x090..0x09F): the CPU window maps to the bank NOT
            // selected for playback (SOUND3CNT_L bit6), so a game can fill the
            // next bank while the current one plays (mGBA model). wave_ram_ is
            // 32 bytes = two 16-byte banks (bank0 = bytes 0-15, bank1 = 16-31).
            if (off >= 0x090 && off <= 0x09F) {
                sample_until_current_time();
                uint32_t bank_base = (ch3_.bank ^ 1u) ? 16u : 0u;
                wave_ram_[bank_base + (off - 0x090u)] = v;
            }
            break;
    }
}

void GbaAudio::write_io16(uint32_t off, uint16_t v) {
    write_io8(off,     static_cast<uint8_t>(v & 0xFF));
    write_io8(off + 1, static_cast<uint8_t>((v >> 8) & 0xFF));
}

void GbaAudio::write_io32(uint32_t off, uint32_t v) {
    if (off == 0x0A0) {
        fifo_push_word(fifo_a_, v);
        return;
    }
    if (off == 0x0A4) {
        fifo_push_word(fifo_b_, v);
        return;
    }
    write_io16(off,     static_cast<uint16_t>(v & 0xFFFF));
    write_io16(off + 2, static_cast<uint16_t>((v >> 16) & 0xFFFF));
}

void GbaAudio::ch1_trigger() {
    ch1_.active = true;
    if (ch1_.length == 0) ch1_.length = 64;
    ch1_.volume          = ch1_.envelope_initial;
    ch1_.waveform_cycles = 0;
    ch1_.waveform_phase  = 0;
    ch1_.envelope_cycles = 0;
    ch1_.length_cycles   = 0;
    ch1_.sweep_cycles    = 0;
    if (ch1_.envelope_initial == 0 && !ch1_.envelope_increase) {
        ch1_.active = false;
    }
}

void GbaAudio::ch2_trigger() {
    ch2_.active = true;
    if (ch2_.length == 0) ch2_.length = 64;
    ch2_.volume          = ch2_.envelope_initial;
    ch2_.waveform_cycles = 0;
    ch2_.waveform_phase  = 0;
    ch2_.envelope_cycles = 0;
    ch2_.length_cycles   = 0;
    // A DAC-disabled trigger (init volume 0, decrease envelope) is
    // still considered "started" by the channel but emits silence.
    if (ch2_.envelope_initial == 0 && !ch2_.envelope_increase) {
        ch2_.active = false;
    }
}

void GbaAudio::ch3_trigger() {
    // SOUND3CNT_X bit15. With the DAC off (bit7 of SOUND3CNT_L) the channel
    // produces no output regardless of the trigger.
    if (!ch3_.dac_on) { ch3_.active = false; return; }
    ch3_.active = true;
    if (ch3_.length == 0) ch3_.length = 256;
    ch3_.wave_pos    = 0;   // restart at the first digit of the selected bank
    ch3_.wave_cycles = 0;
    ch3_.length_cycles = 0;
}

void GbaAudio::ch4_trigger() {
    ch4_.active = true;
    if (ch4_.length == 0) ch4_.length = 64;
    ch4_.volume          = ch4_.envelope_initial;
    ch4_.lfsr            = 0x7FFF;   // all-ones reload per hardware
    ch4_.noise_cycles    = 0;
    ch4_.envelope_cycles = 0;
    ch4_.length_cycles   = 0;
    // DAC-disabled trigger (init vol 0, decreasing envelope) → silent.
    if (ch4_.envelope_initial == 0 && !ch4_.envelope_increase) {
        ch4_.active = false;
    }
}

void GbaAudio::ring_push(StereoFrame s, uint8_t rate_tag) {
    ring_[ring_head_] = s;
    ring_rate_[ring_head_] = rate_tag;
    ring_head_ = (ring_head_ + 1) % kRingSize;
    if (ring_head_ == ring_tail_) {
        // Overrun — drop oldest by advancing tail.
        ring_tail_ = (ring_tail_ + 1) % kRingSize;
    }
    ++samples_generated_;
}

void GbaAudio::cap_push(const CapSample& s) {
#if GBARECOMP_DEBUG_RINGS
    // Indexed by the absolute sample number that ring_push is about to assign
    // (samples_generated_ is bumped by ring_push immediately after). Keeping
    // the two in lockstep means cap_ring_[idx % N] holds the same sample the
    // playback FIFO received at absolute index idx.
    cap_ring_[samples_generated_ % kCapRingSize] = s;
#else
    (void)s;
#endif
}

std::size_t GbaAudio::query_capture(uint64_t start, std::size_t count,
                                    CapSample* out, uint64_t& out_first) const {
#if GBARECOMP_DEBUG_RINGS
    if (cap_ring_.empty() || count == 0) { out_first = start; return 0; }
    uint64_t oldest = capture_oldest_index();
    uint64_t head   = samples_generated_;          // one past newest
    if (start < oldest) start = oldest;
    if (start >= head) { out_first = start; return 0; }
    uint64_t avail = head - start;
    std::size_t n = count < avail ? count
                                  : static_cast<std::size_t>(avail);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = cap_ring_[(start + i) % kCapRingSize];
    }
    out_first = start;
    return n;
#else
    (void)count;
    (void)out;
    out_first = start;
    return 0;
#endif
}

std::size_t GbaAudio::drain_output(int16_t* out, std::size_t max,
                                   bool stereo, uint32_t* rate) {
    if (!out || !max) return 0;
    if (rate) {
        while (ring_tail_ != ring_head_ &&
               (ring_rate_[ring_tail_]<1 || ring_rate_[ring_tail_]>4))
            ring_tail_ = (ring_tail_ + 1) % kRingSize;
    }
    if (ring_tail_ == ring_head_) return 0;
    const uint8_t tag=ring_rate_[ring_tail_];
    if (rate) *rate=32768u << (tag-1);
    std::size_t n = 0;
    while (n < max && ring_tail_ != ring_head_ &&
           (!rate || ring_rate_[ring_tail_] == tag)) {
        const auto frame=ring_[ring_tail_];
        if (stereo) {out[n*2]=frame.left;out[n*2+1]=frame.right;}
        else out[n]=frame.mono();
        ++n;
        ring_tail_ = (ring_tail_ + 1) % kRingSize;
    }
    return n;
}
std::size_t GbaAudio::drain_sample_block(int16_t* out,std::size_t max,uint32_t& rate) {
    return drain_output(out,max,false,&rate);
}
std::size_t GbaAudio::drain_stereo_sample_block(int16_t* out,std::size_t max,uint32_t& rate) {
    return drain_output(out,max,true,&rate);
}
std::size_t GbaAudio::drain_stereo_samples(int16_t* out,std::size_t max) {
    return drain_output(out,max,true,nullptr);
}
std::size_t GbaAudio::drain_samples(int16_t* out, std::size_t max) {
    return drain_output(out,max,false,nullptr);
}

void GbaAudio::fifo_reset(DirectFifo& fifo) {
    fifo = DirectFifo{};
}

void GbaAudio::fifo_clear_queue(DirectFifo& fifo) {
    fifo.write = 0;
    fifo.read = 0;
    fifo.count = 0;
}

void GbaAudio::fifo_push_word(DirectFifo& fifo, uint32_t word) {
    fifo.words[fifo.write] = word;
    fifo.write = static_cast<uint8_t>((fifo.write + 1) & 7u);
    if (fifo.count < 8) {
        ++fifo.count;
    } else {
        fifo.read = static_cast<uint8_t>((fifo.read + 1) & 7u);
    }
}

void GbaAudio::fifo_timer_step(DirectFifo& fifo, int fifo_id) {
    if (fifo.bytes_remaining == 0 && fifo.count != 0) {
        fifo.shift_word = fifo.words[fifo.read];
        fifo.read = static_cast<uint8_t>((fifo.read + 1) & 7u);
        --fifo.count;
        fifo.bytes_remaining = 4;
    }
    int8_t sample = static_cast<int8_t>(fifo.shift_word & 0xFFu);
    uint32_t slots = samples_per_event();
    uint32_t until_cycles = cycles_until_next_sample_event();
    uint32_t until = ((until_cycles - 1u) + cycles_per_sample_) /
        cycles_per_sample_;
    if (until > slots) until = slots;
    uint32_t start = slots - until;
    for (uint32_t i = start; i < slots; ++i) {
        fifo.samples[i] = sample;
    }
#if GBARECOMP_DEBUG_RINGS
    if (fifo_trace_enabled()) {
        if (trace_.empty()) trace_.resize(kFifoTraceSize);
        FifoTrace& trace = trace_[trace_write_];
        trace.sample_base = samples_generated_;
        trace.fifo_id = static_cast<uint8_t>(fifo_id);
        trace.until_cycles = until_cycles;
        trace.start_slot = start;
        trace.slots = slots;
        trace.count = fifo.count;
        trace.bytes_remaining = fifo.bytes_remaining;
        trace.sample = sample;
        trace_write_ = (trace_write_ + 1u) % kFifoTraceSize;
        if (trace_count_ < kFifoTraceSize) ++trace_count_;
    }
#endif
    if (fifo.bytes_remaining != 0) {
        fifo.shift_word >>= 8;
        --fifo.bytes_remaining;
    }
}

void GbaAudio::update_soundbias(uint16_t value) {
    soundbias_ = value;
    uint32_t resolution = (value >> 14) & 0x3u;
    cycles_per_sample_ = 0x200u >> resolution;
    if (cycles_per_sample_ == 0) cycles_per_sample_ = 1;
}

void GbaAudio::timer_overflow(int timer_id) {
    if (timer_id == (direct_a_timer1_ ? 1 : 0)) {
        fifo_timer_step(fifo_a_, 0);
    }
    if (timer_id == (direct_b_timer1_ ? 1 : 0)) {
        fifo_timer_step(fifo_b_, 1);
    }
}

bool GbaAudio::fifo_needs_dma(int fifo_id) const {
    const DirectFifo& fifo = (fifo_id == 0) ? fifo_a_ : fifo_b_;
    return fifo.count < 4;
}

GbaAudio::FifoDebugState GbaAudio::debug_fifo_state(int fifo_id) const {
    const DirectFifo& fifo = (fifo_id == 0) ? fifo_a_ : fifo_b_;
    FifoDebugState out{};
    out.write = fifo.write;
    out.read = fifo.read;
    out.count = fifo.count;
    out.shift_word = fifo.shift_word;
    out.bytes_remaining = fifo.bytes_remaining;
    for (uint32_t i = 0; i < kMaxSamplesPerEvent; ++i) {
        out.samples[i] = fifo.samples[i];
    }
    return out;
}

bool GbaAudio::debug_fifo_trace_enabled() { return fifo_trace_enabled(); }

GbaAudio::FifoTrace GbaAudio::debug_trace_entry(uint32_t index) const {
    if (trace_.empty() || index >= trace_count_) return FifoTrace{};
    uint32_t start = (trace_write_ + kFifoTraceSize - trace_count_) %
        kFifoTraceSize;
    return trace_[(start + index) % kFifoTraceSize];
}

// ─────────────────────────────────────────────────────────────────────
// Sample generation
// ─────────────────────────────────────────────────────────────────────

uint32_t GbaAudio::samples_per_event() const {
    uint32_t samples = kSampleEventCycles / cycles_per_sample_;
    if (samples == 0) samples = 1;
    if (samples > kMaxSamplesPerEvent) samples = kMaxSamplesPerEvent;
    return samples;
}

uint32_t GbaAudio::cycles_until_next_sample_event() const {
    if (cycle_accumulator_ >= kSampleEventCycles) return 1;
    uint32_t remaining = kSampleEventCycles - cycle_accumulator_;
    return remaining ? remaining : 1;
}

void GbaAudio::sample_until_current_time() {
    uint32_t slots = samples_per_event();
    uint32_t elapsed = cycle_accumulator_ / cycles_per_sample_;
    if (elapsed > slots) elapsed = slots;
    while (sample_index_ < elapsed) {
        mix_slot(sample_index_);
        ++sample_index_;
    }
}

GbaAudio::StereoFrame GbaAudio::mix_one_sample(uint32_t direct_slot, bool include_direct,
                                 ChannelTap* tap) {
    if (!master_enable_) return {};

    // Per-channel contributions in the range [-15, +15]. Routing
    // bits independently gate the left and right output buses.
    int32_t ch1_sample = 0;
    int32_t ch2_sample = 0;

    // ── Channel 1 (square + sweep) ───────────────────────────────
    if (ch1_.active) {
        uint32_t freq_period = (2048u - ch1_.frequency) * 16u;
        if (freq_period == 0) freq_period = 16u;
        ch1_.waveform_cycles += cycles_per_sample_;
        while (ch1_.waveform_cycles >= freq_period) {
            ch1_.waveform_cycles -= freq_period;
            ch1_.waveform_phase = (ch1_.waveform_phase + 1) & 7;
        }
        if (ch1_.envelope_step != 0) {
            ++ch1_.envelope_cycles;
            uint32_t env_period = ch1_.envelope_step * (sample_rate() / 64u);
            if (ch1_.envelope_cycles >= env_period) {
                ch1_.envelope_cycles = 0;
                if (ch1_.envelope_increase) {
                    if (ch1_.volume < 15) ++ch1_.volume;
                } else {
                    if (ch1_.volume > 0) --ch1_.volume;
                }
            }
        }
        if (ch1_.length_enabled) {
            ++ch1_.length_cycles;
            if (ch1_.length_cycles >= (sample_rate() / 256u)) {
                ch1_.length_cycles = 0;
                if (ch1_.length > 0) {
                    --ch1_.length;
                    if (ch1_.length == 0) ch1_.active = false;
                }
            }
        }
        // Sweep clock: 128 Hz (every 1/128 s adjust frequency by
        // freq +/- (freq >> shift)). sweep_time=0 disables.
        if (ch1_.sweep_time != 0) {
            ++ch1_.sweep_cycles;
            uint32_t sweep_period = ch1_.sweep_time * (sample_rate() / 128u);
            if (ch1_.sweep_cycles >= sweep_period) {
                ch1_.sweep_cycles = 0;
                uint16_t delta = static_cast<uint16_t>(
                    ch1_.frequency >> ch1_.sweep_shift);
                if (ch1_.sweep_decrease) {
                    if (delta <= ch1_.frequency) ch1_.frequency -= delta;
                } else {
                    if (ch1_.frequency + delta > 2047) {
                        // Sweep overflow disables the channel per spec.
                        ch1_.active = false;
                    } else {
                        ch1_.frequency = static_cast<uint16_t>(
                            ch1_.frequency + delta);
                    }
                }
            }
        }
        if (ch1_.active) {
            uint8_t high = kDutyPatterns[ch1_.duty][ch1_.waveform_phase];
            ch1_sample = (high ? 1 : -1) * static_cast<int32_t>(ch1_.volume);
        }
    }

    // ── Channel 2 ────────────────────────────────────────────────
    if (ch2_.active) {
        // Advance the waveform timer. The square-wave clock is
        // 131072 Hz scaled by (2048 - frequency). One waveform
        // period is 8 phases, so the per-phase increment in cycles
        // is (2048 - freq) * 16. (Per GBATEK § "GBA Sound Channel 2".)
        uint32_t freq_period = (2048u - ch2_.frequency) * 16u;
        ch2_.waveform_cycles += cycles_per_sample_;
        while (ch2_.waveform_cycles >= freq_period) {
            ch2_.waveform_cycles -= freq_period;
            ch2_.waveform_phase = (ch2_.waveform_phase + 1) & 7;
        }
        // Envelope clock: 1/64 second per step = kSampleRate/64 = 512
        // sample-ticks per step.
        if (ch2_.envelope_step != 0) {
            ++ch2_.envelope_cycles;
            uint32_t env_period = ch2_.envelope_step * (sample_rate() / 64u);
            if (ch2_.envelope_cycles >= env_period) {
                ch2_.envelope_cycles = 0;
                if (ch2_.envelope_increase) {
                    if (ch2_.volume < 15) ++ch2_.volume;
                } else {
                    if (ch2_.volume > 0) --ch2_.volume;
                }
            }
        }
        // Length clock: 256 Hz = kSampleRate/256 = 128 sample-ticks.
        if (ch2_.length_enabled) {
            ++ch2_.length_cycles;
            if (ch2_.length_cycles >= (sample_rate() / 256u)) {
                ch2_.length_cycles = 0;
                if (ch2_.length > 0) {
                    --ch2_.length;
                    if (ch2_.length == 0) ch2_.active = false;
                }
            }
        }
        if (ch2_.active) {
            uint8_t high = kDutyPatterns[ch2_.duty][ch2_.waveform_phase];
            ch2_sample = (high ? 1 : -1) * static_cast<int32_t>(ch2_.volume);
        }
    }

    // ── Channel 3 (wave RAM, 4-bit PCM) ──────────────────────────
    int32_t ch3_sample = 0;
    if (ch3_.active && ch3_.dac_on) {
        // One 4-bit digit advances every (2048-freq)*8 cycles (32 digits per
        // waveform; half ch1/ch2's per-phase period since the wave has 4× the
        // steps). Per GBATEK § "GBA Sound Channel 3".
        uint32_t digit_period = (2048u - ch3_.frequency) * 8u;
        if (digit_period == 0) digit_period = 8u;
        uint32_t digits = ch3_.two_banks ? 64u : 32u;
        ch3_.wave_cycles += cycles_per_sample_;
        while (ch3_.wave_cycles >= digit_period) {
            ch3_.wave_cycles -= digit_period;
            ch3_.wave_pos = static_cast<uint8_t>((ch3_.wave_pos + 1u) % digits);
        }
        if (ch3_.length_enabled) {
            ++ch3_.length_cycles;
            if (ch3_.length_cycles >= (sample_rate() / 256u)) {
                ch3_.length_cycles = 0;
                if (ch3_.length > 0) {
                    --ch3_.length;
                    if (ch3_.length == 0) ch3_.active = false;
                }
            }
        }
        if (ch3_.active) {
            uint32_t abs_digit =
                (static_cast<uint32_t>(ch3_.bank) * 32u + ch3_.wave_pos) & 63u;
            uint8_t byte = wave_ram_[abs_digit >> 1];
            uint8_t digit = (abs_digit & 1u) ? (byte & 0x0Fu)
                                             : static_cast<uint8_t>(byte >> 4);
            // Volume: force-75% overrides the 2-bit code
            // (0=mute,1=100%,2=50%,3=25%).
            int32_t num, den;
            if (ch3_.force_volume) { num = 3; den = 4; }
            else switch (ch3_.volume_code) {
                case 0:  num = 0; den = 1; break;
                case 1:  num = 1; den = 1; break;
                case 2:  num = 1; den = 2; break;
                default: num = 1; den = 4; break;
            }
            // 4-bit unsigned digit → signed swing ±15 (matching ch1/ch2 max),
            // scaled by the volume fraction.
            ch3_sample = ((2 * static_cast<int32_t>(digit) - 15) * num) / den;
        }
    }

    // ── Channel 4 (noise, LFSR) ──────────────────────────────────
    int32_t ch4_sample = 0;
    if (ch4_.active) {
        // LFSR steps at 524288 / r / 2^(s+1) Hz: GB divisor table {8,16,…,112}
        // (r=0 → 8) shifted left by s, ×4 for the GBA's 4× system clock.
        static constexpr uint32_t kNoiseDiv[8] =
            {8u, 16u, 32u, 48u, 64u, 80u, 96u, 112u};
        uint32_t step_period =
            (kNoiseDiv[ch4_.divisor_code] << ch4_.shift) * 4u;
        if (step_period == 0) step_period = 4u;
        ch4_.noise_cycles += cycles_per_sample_;
        while (ch4_.noise_cycles >= step_period) {
            ch4_.noise_cycles -= step_period;
            uint32_t fb = (ch4_.lfsr ^ (ch4_.lfsr >> 1)) & 1u;
            ch4_.lfsr = static_cast<uint16_t>((ch4_.lfsr >> 1) | (fb << 14));
            if (ch4_.width_7bit) {
                ch4_.lfsr = static_cast<uint16_t>(
                    (ch4_.lfsr & ~(1u << 6)) | (fb << 6));
            }
        }
        if (ch4_.envelope_step != 0) {
            ++ch4_.envelope_cycles;
            uint32_t env_period = ch4_.envelope_step * (sample_rate() / 64u);
            if (ch4_.envelope_cycles >= env_period) {
                ch4_.envelope_cycles = 0;
                if (ch4_.envelope_increase) {
                    if (ch4_.volume < 15) ++ch4_.volume;
                } else {
                    if (ch4_.volume > 0) --ch4_.volume;
                }
            }
        }
        if (ch4_.length_enabled) {
            ++ch4_.length_cycles;
            if (ch4_.length_cycles >= (sample_rate() / 256u)) {
                ch4_.length_cycles = 0;
                if (ch4_.length > 0) {
                    --ch4_.length;
                    if (ch4_.length == 0) ch4_.active = false;
                }
            }
        }
        if (ch4_.active) {
            // Output is high when LFSR bit 0 is 0.
            int32_t high = ((ch4_.lfsr & 1u) == 0) ? 1 : -1;
            ch4_sample = high * static_cast<int32_t>(ch4_.volume);
        }
    }

    int32_t mix_left=0,mix_right=0;
    auto route_psg=[&](int32_t value,bool left,bool right) {
        if(left) mix_left+=value;
        if(right) mix_right+=value;
    };
    route_psg(ch1_sample,ch1_left_enable_,ch1_right_enable_);
    route_psg(ch2_sample,ch2_left_enable_,ch2_right_enable_);
    route_psg(ch3_sample,ch3_left_enable_,ch3_right_enable_);
    route_psg(ch4_sample,ch4_left_enable_,ch4_right_enable_);

    // DMG volume ratio (SOUNDCNT_H bits 0..1): 0=25% 1=50% 2=100%.
    // We bake this into the output scale.
    int32_t dmg_scale_num = 1;
    int32_t dmg_scale_den = 4;
    switch (dmg_volume_ratio_) {
        case 0: dmg_scale_num = 1; dmg_scale_den = 4; break;  // 25%
        case 1: dmg_scale_num = 1; dmg_scale_den = 2; break;  // 50%
        case 2: dmg_scale_num = 1; dmg_scale_den = 1; break;  // 100%
        default: dmg_scale_num = 0; dmg_scale_den = 1; break; // prohibited
    }

    // One step of the 10-bit DAC, in output units. A PSG volume step is 8 of
    // them at full volume, a full-volume Direct Sound step is 4 (GBATEK, and
    // the same balance as mGBA).
    constexpr int32_t kDacStep = 48;
    constexpr int32_t kGain = 8 * kDacStep;
    int32_t out_left=(((mix_left*volume_l_)/7)*dmg_scale_num/dmg_scale_den)*kGain;
    int32_t out_right=(((mix_right*volume_r_)/7)*dmg_scale_num/dmg_scale_den)*kGain;

    // Direct Sound FIFO contribution. Omitted when the MP2K shadow is
    // substituting (the caller adds the shadow's direct mix instead).
    if (include_direct) {
        int32_t direct_left = 0;
        int32_t direct_right = 0;
        auto add_direct = [&](const DirectFifo& fifo, bool left, bool right,
                              bool full_volume) {
            int32_t scale = full_volume ? 4 : 2;
            int32_t sample =
                static_cast<int32_t>(fifo.samples[direct_slot]) * scale;
            if (left) direct_left += sample;
            if (right) direct_right += sample;
        };
        add_direct(fifo_a_, direct_a_left_, direct_a_right_,
                   direct_a_full_volume_);
        add_direct(fifo_b_, direct_b_left_, direct_b_right_,
                   direct_b_full_volume_);
        out_left += direct_left*kDacStep;
        out_right += direct_right*kDacStep;
        // The DAC only has 10 bits around SOUNDBIAS: a loud mix clips there.
        const int32_t bias = soundbias_ & 0x03FE;
        const int32_t low = -bias * kDacStep;
        const int32_t high = (0x03FF - bias) * kDacStep;
        out_left = std::clamp(out_left, low, high);
        out_right = std::clamp(out_right, low, high);
    }


    if (tap) {
        // Raw per-channel synthesis values for the always-on capture ring.
        // ch[] are the pure PSG outputs in [-15,15] (deterministic from the
        // IO write stream → bit-reproducible). direct_* are the raw FIFO DAC
        // bytes for this slot ([-128,127]); zero when include_direct=false.
        tap->ch[0] = static_cast<int16_t>(ch1_sample);
        tap->ch[1] = static_cast<int16_t>(ch2_sample);
        tap->ch[2] = static_cast<int16_t>(ch3_sample);
        tap->ch[3] = static_cast<int16_t>(ch4_sample);
        tap->direct_a = include_direct
            ? static_cast<int16_t>(fifo_a_.samples[direct_slot]) : 0;
        tap->direct_b = include_direct
            ? static_cast<int16_t>(fifo_b_.samples[direct_slot]) : 0;
    }
    return {static_cast<int16_t>(std::clamp(out_left,-32767,32767)),
            static_cast<int16_t>(std::clamp(out_right,-32767,32767))};
}

void GbaAudio::configure_shadow(const std::vector<Mp2kSig>& sigs,
                                const uint8_t* rom, std::size_t rom_len,
                                const uint8_t* ewram, std::size_t ewram_len,
                                const uint8_t* iwram, std::size_t iwram_len,
                                bool enable_request) {
    shadow_mem_.rom = rom;       shadow_mem_.rom_len = rom_len;
    shadow_mem_.ewram = ewram;   shadow_mem_.ewram_len = ewram_len;
    shadow_mem_.iwram = iwram;   shadow_mem_.iwram_len = iwram_len;
    shadow_sigs_ = sigs;
    shadow_.init(sigs);
    shadow_cursor_ = 0;
    // Opt-in. `enable_request` is the per-game default ([audio].shadow in
    // game.toml); GBARECOMP_AUDIO_SHADOW overrides it ("0" forces off, any
    // other value forces on). Only takes effect if the ROM links MP2K.
    bool want = enable_request;
    if (const char* e = std::getenv("GBARECOMP_AUDIO_SHADOW")) {
        want = !(e[0] == '0' && e[1] == '\0');
    }
    shadow_enabled_ = shadow_.armed() && want;
    if (shadow_enabled_) {
        std::fprintf(stderr, "[audio] MP2K shadow mixer ARMED (verified-"
                             "enhancement; reverts to hardware mix on divergence)\n");
    }
}

void GbaAudio::set_shadow_enabled(bool on) {
    if (!shadow_.armed() || on == shadow_enabled_) return;
    if (on) {
        shadow_ = Mp2kShadow{};  // voices and verifier start over
        shadow_.init(shadow_sigs_);
        shadow_cursor_ = 0;
    }
    shadow_enabled_ = on;
    std::fprintf(stderr, "[audio] MP2K shadow mixer %s by the player\n",
                 on ? "ARMED" : "off");
}

std::size_t GbaAudio::shadow_hook_pcs(uint32_t* out, std::size_t max) const {
    if (!shadow_.armed()) return 0;
    std::size_t n = 0;
    for (const auto& sig : shadow_sigs_) {
        if (n == max) break;
        out[n++] = sig.sound_main_ram & ~1u;
    }
    return n;
}

void GbaAudio::shadow_driver_tick(uint32_t pc, bool thumb) {
    // Each tick, at its exact point: a fixed-rate poll drifts against the
    // driver's VBlank cadence and mostly finds SoundInfo idle (not 'Smsh'+1),
    // or past the mixer's note-on processing.
    if (!shadow_enabled_ || sample_rate() != 65536u) return;
    shadow_.frame_hook(shadow_mem_, shadow_cursor_, thumb ? (pc | 1u) : pc);
}

void GbaAudio::log_shadow_summary(const char* when) const {
    if (!shadow_.armed() || shadow_enabled_samples_ == 0) return;
    const double rate = sample_rate() ? sample_rate() : 65536.0;
    std::fprintf(stderr,
                 "[audio] MP2K shadow (%s): live %.1f%% of %.1f s, driver ticks "
                 "%llu (stale %llu), reverts %llu, unsupported waves %llu\n",
                 when,
                 100.0 * static_cast<double>(shadow_live_samples_) /
                     static_cast<double>(shadow_enabled_samples_),
                 static_cast<double>(shadow_enabled_samples_) / rate,
                 static_cast<unsigned long long>(shadow_.hooks()),
                 static_cast<unsigned long long>(shadow_.stale_ticks()),
                 static_cast<unsigned long long>(shadow_.pauses()),
                 static_cast<unsigned long long>(shadow_.bad_waves()));
}

int16_t GbaAudio::psg_low_pass(int16_t in, PsgLowPass& f) {
    const uint32_t rate = sample_rate();
    if (f.rate != rate) {
        constexpr float kCutoffHz = 8000.0f;
        constexpr float kQ = 0.70710678f;
        const float w0 = 6.28318530f * kCutoffHz / static_cast<float>(rate);
        const float alpha = std::sin(w0) / (2.0f * kQ);
        const float cw = std::cos(w0);
        const float a0 = 1.0f + alpha;
        f.b0 = (1.0f - cw) * 0.5f / a0;
        f.b1 = (1.0f - cw) / a0;
        f.b2 = f.b0;
        f.a1 = -2.0f * cw / a0;
        f.a2 = (1.0f - alpha) / a0;
        f.rate = rate;
        f.primed = false;
    }
    const float x = static_cast<float>(in);
    if (!f.primed) {
        // Start at the current level: no step when substitution begins.
        f.x1 = f.x2 = f.y1 = f.y2 = x;
        f.primed = true;
    }
    const float y = f.b0 * x + f.b1 * f.x1 + f.b2 * f.x2 - f.a1 * f.y1 - f.a2 * f.y2;
    f.x2 = f.x1; f.x1 = x;
    f.y2 = f.y1; f.y1 = y;
    return static_cast<int16_t>(std::lround(std::clamp(y, -32767.0f, 32767.0f)));
}

void GbaAudio::mix_slot(uint32_t slot) {
    bool substitute = false;
    float sl = 0.0f, sr = 0.0f;
    // Mp2kShadow advances on a fixed 65536-Hz grid. Other SOUNDBIAS rates
    // retain the faithful mixer until rate-aware shadow rendering exists.
    if (shadow_enabled_ && sample_rate() == 65536u) {
        std::string degraded;
        shadow_.render(shadow_mem_, fifo_a_.samples[slot],
                       fifo_b_.samples[slot], sl, sr, degraded);
        if (!degraded.empty()) {
            std::fprintf(stderr, "[audio] MP2K shadow DEGRADED: %s\n",
                         degraded.c_str());
        }
        ++shadow_cursor_;
        substitute = shadow_.live();
        ++shadow_enabled_samples_;
        if (substitute) ++shadow_live_samples_;
    }
    // When the shadow is proven-live, mix PSG-only canon + the shadow's
    // direct-sound render; otherwise the full canon mix (incl. FIFO).
    ChannelTap tap;
    StereoFrame s = mix_one_sample(slot, /*include_direct=*/!substitute, &tap);
    if (substitute) {
        // The PSG channels are synthesized with ideal hard edges. Under the
        // canon mix the FIFO's 8-bit sample-and-hold at the driver rate
        // masks them; next to the clean shadow they are heard as crackle
        // (MOTHER 3's noise-channel percussion). Smooth them like a
        // device's output stage would: 2nd-order Butterworth at 8 kHz.
        s.left = psg_low_pass(s.left, psg_lp_[0]);
        s.right = psg_low_pass(s.right, psg_lp_[1]);

        // The shadow's right/left are MP2K's FIFO A/B streams in the bus
        // float domain (full-scale DAC = 0.25, i.e. 128 in s8 units).
        // Route and scale them exactly as mix_one_sample does the FIFO
        // bytes (SOUNDCNT_H volume and L/R enables), so the music keeps
        // its level against the PSG channels. The former fixed 24000
        // scale played it about 12 dB low (a full-scale DAC gave 6000
        // against the canon's 24576).
        const float fifo_a = sr * 512.0f;
        const float fifo_b = sl * 512.0f;
        const float a = fifo_a * (direct_a_full_volume_ ? 4.0f : 2.0f);
        const float b = fifo_b * (direct_b_full_volume_ ? 4.0f : 2.0f);
        const float direct_left =
            (direct_a_left_ ? a : 0.0f) + (direct_b_left_ ? b : 0.0f);
        const float direct_right =
            (direct_a_right_ ? a : 0.0f) + (direct_b_right_ ? b : 0.0f);
        s.left = static_cast<int16_t>(std::clamp(
            static_cast<int32_t>(s.left)+static_cast<int32_t>(direct_left*48.0f),-32767,32767));
        s.right = static_cast<int16_t>(std::clamp(
            static_cast<int32_t>(s.right)+static_cast<int32_t>(direct_right*48.0f),-32767,32767));
    } else {
        psg_lp_[0].primed = psg_lp_[1].primed = false;
    }
    current_samples_[slot] = s;
    current_sample_rates_[slot] = 1 + ((soundbias_ >> 14) & 3);
#if GBARECOMP_DEBUG_RINGS
    CapSample& cap = current_caps_[slot];
    cap.mixed = s.mono();
    cap.ch[0] = tap.ch[0];
    cap.ch[1] = tap.ch[1];
    cap.ch[2] = tap.ch[2];
    cap.ch[3] = tap.ch[3];
    cap.direct_a = tap.direct_a;
    cap.direct_b = tap.direct_b;
#endif
}

void GbaAudio::run_sample_event() {
    uint32_t samples = samples_per_event();
    while (sample_index_ < samples) {
        mix_slot(sample_index_);
        ++sample_index_;
    }
    for (uint32_t i = 0; i < samples; ++i) {
        // cap_push first (keyed by samples_generated_ pre-increment), then
        // ring_push which bumps samples_generated_ — keeps the two aligned.
#if GBARECOMP_DEBUG_RINGS
        cap_push(current_caps_[i]);
#endif
        ring_push(current_samples_[i], current_sample_rates_[i]);
    }
    sample_index_ = 0;

    int8_t last_a = fifo_a_.samples[samples - 1u];
    int8_t last_b = fifo_b_.samples[samples - 1u];
    std::fill(std::begin(fifo_a_.samples), std::end(fifo_a_.samples), last_a);
    std::fill(std::begin(fifo_b_.samples), std::end(fifo_b_.samples), last_b);
}

void GbaAudio::tick(uint32_t cycles) {
    cycle_accumulator_ += cycles;
    while (cycle_accumulator_ >= kSampleEventCycles) {
        cycle_accumulator_ -= kSampleEventCycles;
        run_sample_event();
    }
}

uint32_t GbaAudio::cycles_until_next_sample() const {
    return cycles_until_next_sample_event();
}

uint32_t GbaAudio::cycles_until_next_shared_event() const {
    if (!shadow_enabled_) return UINT32_MAX;
    return cycles_until_next_sample_event();
}

}  // namespace gba

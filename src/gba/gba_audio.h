// gba_audio.h — GBA sound channels + sample mixer.
//
// Implemented and mixed into the output: SOUND1 (square + sweep),
// SOUND2 (square), SOUND3 (wave RAM), SOUND4 (noise), and the
// DMA-driven Direct Sound A / B FIFOs (the streamed-PCM path the
// MP2K/m4a music driver uses) — fed via timer_overflow() + DMA refill,
// mixed in mix_one_sample(). The mixer generates 16-bit signed samples;
// the rate follows SOUNDBIAS resolution (32768 Hz default, 65536 Hz
// when the BIOS raises it).
//
// SOUND3/SOUND4 drive many sound EFFECTS (door open, bumps, menu blips,
// percussion); they were previously decoded but silent, so those SFX
// were missing. Now implemented per GBATEK. Audio correctness vs the
// mGBA oracle is validated separately (differential audio sweeps).
//
// References:
//   GBATEK § "GBA Sound Channel 2 - Tone"
//   GBATEK § "GBA Sound Channels 1-4 — Tone Generation"
//   GBATEK § "GBA Sound Controller" (SOUNDCNT_L/H/X master)

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "gba_m4a.h"
#include "mp2k_shadow.h"

namespace gbarecomp::debug { class SnapshotWriter; class SnapshotReader; }

namespace gba {

class GbaAudio {
public:
    GbaAudio();
    ~GbaAudio();

    // GBA runs at 16.777216 MHz; we sample at exactly 16777216 / 512 =
    // 32768 Hz so timing math is integer-clean.
    static constexpr uint32_t kSystemHz       = 16777216u;
    static constexpr uint32_t kDefaultSampleRate = 32768u;
    static constexpr uint32_t kDefaultCyclesPerSample =
        kSystemHz / kDefaultSampleRate;  // 512
    static constexpr uint32_t kSampleEventCycles = 1024u;
    static constexpr uint32_t kMaxSamplesPerEvent = 16u;

    // Reset all channel state. Called by the bus on power-on.
    void reset();

    // Write to an audio IO register. `off` is relative to 0x04000000
    // (so SOUND1CNT_L is 0x060, SOUND2CNT_L is 0x068, etc.). The
    // backing IO array still stores the byte; this method updates
    // the channel state machines for side effects (envelope reload,
    // length reset, frequency re-trigger).
    void write_io8 (uint32_t off, uint8_t  v);
    void write_io16(uint32_t off, uint16_t v);
    void write_io32(uint32_t off, uint32_t v);

    // Advance the audio subsystem by `cycles` system cycles.
    // Generates samples into the output ring whenever the cycle
    // accumulator crosses the active SOUNDBIAS sample interval.
    void tick(uint32_t cycles);
    uint32_t cycles_until_next_sample() const;
    // Hardware samples observe only audio-owned state. Timer/FIFO, MMIO and
    // other device barriers can advance their entire elapsed window at once.
    // The optional Shadow mixer reads guest RAM and retains sample barriers.
    uint32_t cycles_until_next_shared_event() const;

    // Drain up to `max` samples from the ring into `out`. Returns
    // the number actually written. Used by the host audio backend
    // and by the TCP audio_samples command.
    std::size_t drain_samples(int16_t* out, std::size_t max);
    // Interleaved signed S16 L,R frames. Capacity/return values are FRAMES;
    // callers provide room for 2*max_frames scalar samples. Legacy drains
    // above/below retain a diagnostic (L+R)/2 downmix.
    static constexpr std::size_t kOutputChannels = 2;
    std::size_t drain_stereo_samples(int16_t* out, std::size_t max_frames);
    std::size_t drain_stereo_sample_block(int16_t* out, std::size_t max_frames,
                                         uint32_t& rate);
    // Drop host playback only; preserve deterministic mixer/FIFO state.
    void discard_output() { ring_tail_ = ring_head_; }

    // Playback-only rate tags are deliberately absent from serialized state.
    // Unknown restored tags are discarded by this API, never guessed.
    std::size_t drain_sample_block(int16_t* out, std::size_t max, uint32_t& rate);
    void discard_playback() { ring_tail_ = ring_head_; }

    uint32_t sample_rate() const { return kSystemHz / cycles_per_sample_; }

    // Total samples generated since reset — useful for sync diff.
    uint64_t samples_generated() const { return samples_generated_; }

    // ── Always-on, non-destructive audio capture ring (observability) ──
    // The playback FIFO (ring_) is consume-once and is drained by BOTH the
    // SDL host pump and the legacy audio_samples TCP cmd (they compete). THIS
    // ring is never drained: it records every generated mixed sample plus the
    // raw per-channel PSG ([-15,15]) and Direct-Sound FIFO ([-128,127])
    // contributions, keyed by the absolute samples_generated_ index. Probes
    // QUERY a [start,count] window backward from the live head — never arm,
    // never drain (project ring-buffer discipline). Sample-generation is
    // cycle-deterministic, so PSG channels are bit-reproducible across runs.
    struct CapSample {
        int16_t mixed = 0;     // final mono mixer output (what playback hears)
        int16_t ch[4] = {};    // SOUND1..4 raw synthesis value, range [-15,15]
        int16_t direct_a = 0;  // Direct-Sound FIFO A raw byte for this slot
        int16_t direct_b = 0;  // Direct-Sound FIFO B raw byte for this slot
    };
    static constexpr std::size_t kCapRingSize = 1u << 18;  // 262144 (~8 s @32k)

    // Earliest absolute sample index still retained in the capture ring.
    uint64_t capture_oldest_index() const {
        if (cap_ring_.empty()) return samples_generated_;
        return samples_generated_ > kCapRingSize
                   ? samples_generated_ - kCapRingSize
                   : 0;
    }
    // Copy up to `count` capture samples starting at absolute index `start`
    // (clamped into the retained window) into `out`. Returns the number
    // copied; sets `out_first` to the absolute index of out[0]. Non-mutating.
    std::size_t query_capture(uint64_t start, std::size_t count,
                              CapSample* out, uint64_t& out_first) const;

    struct FifoDebugState {
        uint8_t write = 0;
        uint8_t read = 0;
        uint8_t count = 0;
        uint32_t shift_word = 0;
        uint8_t bytes_remaining = 0;
        int8_t samples[kMaxSamplesPerEvent] = {};
    };
    FifoDebugState debug_fifo_state(int fifo_id) const;
    uint32_t debug_cycle_accumulator() const { return cycle_accumulator_; }
    uint32_t debug_samples_per_event() const { return samples_per_event(); }
    uint32_t debug_cycles_until_event() const {
        return cycles_until_next_sample_event();
    }
    uint16_t debug_soundbias() const { return soundbias_; }

    // SOUNDCNT_X (0x084) live read composition. Bit 7 is the master
    // enable the CPU wrote; bits 0-3 are READ-ONLY hardware status
    // (GBATEK: "Sound 1-4 ON flag") reflecting whether each channel is
    // CURRENTLY playing — they are not backed by whatever byte the CPU
    // last wrote (a game/BIOS write to those bits has no hardware
    // effect). gba_io.cpp's generic register read is a raw shadow-array
    // passthrough, so this composes the live value the same way it
    // already does for DISPSTAT/VCOUNT.
    uint8_t soundcnt_x() const {
        uint8_t v = master_enable_ ? 0x80u : 0x00u;
        if (ch1_.active) v |= 0x01u;
        if (ch2_.active) v |= 0x02u;
        if (ch3_.active) v |= 0x04u;
        if (ch4_.active) v |= 0x08u;
        return v;
    }

    struct FifoTrace {
        uint64_t sample_base = 0;
        uint8_t fifo_id = 0;
        uint32_t until_cycles = 0;
        uint32_t start_slot = 0;
        uint32_t slots = 0;
        uint8_t count = 0;
        uint8_t bytes_remaining = 0;
        int8_t sample = 0;
    };
    static constexpr uint32_t kFifoTraceSize = 1024u;
    // Opt-in FIFO timer trace, enabled by GBARECOMP_AUDIO_FIFO_TRACE=1.
    static bool debug_fifo_trace_enabled();
    uint32_t debug_trace_count() const { return trace_count_; }
    FifoTrace debug_trace_entry(uint32_t index) const;

    // Timer overflow hook for direct sound FIFO A/B. `timer_id` is
    // 0 or 1; SOUNDCNT_H selects which timer clocks each FIFO.
    void timer_overflow(int timer_id);
    bool fifo_needs_dma(int fifo_id) const;

    // Arm the MP2K HLE shadow mixer (QoL — verified-enhancement HLE, see
    // PRINCIPLES.md). `sigs` come from mp2k_detect over the ROM; the region
    // pointers back the shadow's side-effect-free MemView. Off unless the
    // ROM links MP2K *and* GBARECOMP_AUDIO_SHADOW is set; canon mix is
    // unchanged and remains the verify oracle when disabled. The bus calls
    // this from set_rom.
    void configure_shadow(const std::vector<Mp2kSig>& sigs,
                          const uint8_t* rom, std::size_t rom_len,
                          const uint8_t* ewram, std::size_t ewram_len,
                          const uint8_t* iwram, std::size_t iwram_len,
                          bool enable_request);
    bool shadow_live() const { return shadow_enabled_ && shadow_.live(); }
    // The ROM links MP2K, so the shadow can be switched on.
    bool shadow_available() const { return shadow_.armed(); }
    bool shadow_enabled() const { return shadow_enabled_; }
    // Player toggle (in-game menu). Switching on starts from a fresh shadow
    // that has to prove itself again; switching off returns to the canon
    // mix at once. No effect when the ROM does not link MP2K.
    void set_shadow_enabled(bool on);
    // Entry PCs (Thumb bit clear) of the detected SoundMainRAM copies; the
    // runtime calls shadow_driver_tick() when guest code dispatches to one.
    std::size_t shadow_hook_pcs(uint32_t* out, std::size_t max) const;
    // One MP2K driver tick: SoundMain has updated the channels and is about
    // to mix. The shadow re-reads the channel state here.
    void shadow_driver_tick(uint32_t pc, bool thumb);
    // One log line: how long the shadow substituted, ticks seen, reverts.
    void log_shadow_summary(const char* when) const;

    // Save-state serialization. Captures the full guest mixer state
    // (channels, FIFOs, master, soundbias, sample accumulator) plus the
    // pending host output ring so playback resumes seamlessly. The
    // diagnostic FIFO trace ring is NOT serialized. See debug/snapshot.h.
    void serialize(gbarecomp::debug::SnapshotWriter& w) const;
    void deserialize(gbarecomp::debug::SnapshotReader& r);

private:
    friend class SimulationStateCodec;
    // ── Channel 1: square wave with frequency sweep ──────────────
    struct Sound1 {
        bool     active = false;
        uint8_t  duty = 2;
        uint8_t  length = 64;
        bool     length_enabled = false;
        uint8_t  envelope_initial = 0;
        bool     envelope_increase = false;
        uint8_t  envelope_step  = 0;
        uint8_t  volume = 0;
        uint16_t frequency = 0;
        uint32_t waveform_cycles = 0;
        uint8_t  waveform_phase  = 0;
        uint32_t envelope_cycles = 0;
        uint32_t length_cycles   = 0;
        // Sweep state (SOUND1 only — the BIOS chime uses sweep).
        uint8_t  sweep_shift     = 0;   // 0..7
        bool     sweep_decrease  = false;
        uint8_t  sweep_time      = 0;   // 0..7 (0 = disabled)
        uint32_t sweep_cycles    = 0;
    };
    Sound1 ch1_{};

    // ── Channel 2: square wave ────────────────────────────────────
    struct Sound2 {
        // Live envelope + length state.
        bool     active = false;            // playing
        uint8_t  duty = 2;                  // 0..3 (12.5/25/50/75 % high)
        uint8_t  length = 64;               // remaining length (0..64); 0 = stop if length_enabled
        bool     length_enabled = false;    // bit 14 of SOUND2CNT_H
        uint8_t  envelope_initial = 0;      // 0..15 starting volume
        bool     envelope_increase = false; // direction
        uint8_t  envelope_step  = 0;        // 0..7 (period in 1/64 s steps)
        uint8_t  volume = 0;                // current envelope volume 0..15
        uint16_t frequency = 0;             // 11-bit "frequency" field
        // Internal cycle accumulators (in 1/kSampleRate units for the
        // length / envelope clocks, in dot units for the waveform).
        uint32_t waveform_cycles = 0;
        uint8_t  waveform_phase  = 0;       // 0..7 within the duty pattern
        uint32_t envelope_cycles = 0;
        uint32_t length_cycles   = 0;
    };
    Sound2 ch2_{};

    // ── Channel 3: wave RAM (4-bit PCM, 32/64 digits) ─────────────
    struct Sound3 {
        bool     active = false;
        bool     dac_on = false;          // SOUND3CNT_L bit7 (0=stop, 1=play)
        bool     two_banks = false;       // bit5 (0=32 digits, 1=64 digits)
        uint8_t  bank = 0;                 // bit6 (bank selected for playback)
        uint16_t length = 256;             // 0..256 (256-N); 256Hz clock
        bool     length_enabled = false;   // SOUND3CNT_X bit14
        uint8_t  volume_code = 0;          // bits13..14 (0=mute,1=100,2=50,3=25)
        bool     force_volume = false;     // bit15 (force 75%)
        uint16_t frequency = 0;            // 11-bit rate field
        uint32_t wave_cycles = 0;          // per-digit cycle accumulator
        uint8_t  wave_pos = 0;             // 0..63 current digit
        uint32_t length_cycles = 0;
    };
    Sound3 ch3_{};
    // Two 16-byte banks = 64 4-bit digits. CPU access at 0x090-0x09F maps to
    // the bank NOT selected for playback (Bit 6), so a game can fill the next
    // bank while the current plays (mGBA model).
    uint8_t wave_ram_[32] = {};

    // ── Channel 4: noise (LFSR) ───────────────────────────────────
    struct Sound4 {
        bool     active = false;
        uint8_t  length = 64;              // 0..64 (64-N); 256Hz clock
        bool     length_enabled = false;   // SOUND4CNT_H bit14
        uint8_t  envelope_initial = 0;
        bool     envelope_increase = false;
        uint8_t  envelope_step  = 0;
        uint8_t  volume = 0;
        uint8_t  divisor_code = 0;         // SOUND4CNT_H bits0..2 (r)
        bool     width_7bit = false;       // bit3 (0=15-bit, 1=7-bit LFSR)
        uint8_t  shift = 0;                // bits4..7 (s)
        uint16_t lfsr = 0x7FFF;            // 15-bit linear-feedback shift reg
        uint32_t noise_cycles = 0;         // per-LFSR-step cycle accumulator
        uint32_t envelope_cycles = 0;
        uint32_t length_cycles   = 0;
    };
    Sound4 ch4_{};

    // ── Master state ──────────────────────────────────────────────
    bool    master_enable_ = false;  // SOUNDCNT_X bit 7
    uint8_t volume_l_ = 7;           // SOUNDCNT_L master volume left (0..7)
    uint8_t volume_r_ = 7;           // SOUNDCNT_L master volume right (0..7)
    bool    ch1_left_enable_  = false;
    bool    ch1_right_enable_ = false;
    bool    ch2_left_enable_  = false;
    bool    ch2_right_enable_ = false;
    bool    ch3_left_enable_  = false;
    bool    ch3_right_enable_ = false;
    bool    ch4_left_enable_  = false;
    bool    ch4_right_enable_ = false;
    // SOUNDCNT_H (0x082..0x083) bits 0..1: DMG output ratio.
    //   0=25% 1=50% 2=100% 3=prohibited (treated as 0).
    uint8_t dmg_volume_ratio_ = 1;

    struct DirectFifo {
        uint32_t words[8] = {};
        uint8_t write = 0;
        uint8_t read = 0;
        uint8_t count = 0;
        uint32_t shift_word = 0;
        uint8_t bytes_remaining = 0;
        int8_t samples[kMaxSamplesPerEvent] = {};
    };

    DirectFifo fifo_a_{};
    DirectFifo fifo_b_{};
    bool direct_a_left_ = false;
    bool direct_a_right_ = false;
    bool direct_a_timer1_ = false;
    bool direct_a_full_volume_ = false;
    bool direct_b_left_ = false;
    bool direct_b_right_ = false;
    bool direct_b_timer1_ = false;
    bool direct_b_full_volume_ = false;
    uint16_t soundbias_ = 0x0200;
    uint32_t cycles_per_sample_ = kDefaultCyclesPerSample;

    // Accumulates toward mGBA's 1024-cycle audio event. Each event
    // posts 2, 4, 8, or 16 samples depending on SOUNDBIAS resolution.
    uint32_t cycle_accumulator_ = 0;

    // Output ring of stereo frames, tagged with the production rate.
    struct StereoFrame {
        int16_t left=0, right=0;
        int16_t mono() const {
            return static_cast<int16_t>((static_cast<int32_t>(left)+right)/2);
        }
    };
    static_assert(sizeof(StereoFrame)==2*sizeof(int16_t));
    std::vector<StereoFrame> ring_;
    std::vector<uint8_t> ring_rate_;
    std::size_t ring_head_ = 0;
    std::size_t ring_tail_ = 0;
    uint64_t    samples_generated_ = 0;

    // Development capture ring. Kept empty in player builds; no allocation
    // or capture writes are compiled there. Keep the class ABI profile-neutral.
    std::vector<CapSample> cap_ring_;
    void cap_push(const CapSample& s);
    StereoFrame current_samples_[kMaxSamplesPerEvent] = {};
    uint8_t current_sample_rates_[kMaxSamplesPerEvent] = {};
    CapSample current_caps_[kMaxSamplesPerEvent] = {};
    // 2nd-order Butterworth low-pass (8 kHz) on the PSG part while the MP2K
    // shadow substitutes; see mix_slot().
    struct PsgLowPass {
        uint32_t rate = 0;
        float b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        float x1 = 0, x2 = 0, y1 = 0, y2 = 0;
        bool  primed = false;
    } psg_lp_[2];
    uint32_t sample_index_ = 0;
    std::vector<FifoTrace> trace_;
    uint32_t trace_write_ = 0;
    uint32_t trace_count_ = 0;

    void ring_push(StereoFrame s, uint8_t rate_tag);
    std::size_t drain_output(int16_t* out, std::size_t max_frames,
                              bool stereo, uint32_t* rate);
    void fifo_push_word(DirectFifo& fifo, uint32_t word);
    void fifo_clear_queue(DirectFifo& fifo);
    void fifo_reset(DirectFifo& fifo);
    void fifo_timer_step(DirectFifo& fifo, int fifo_id);
    void update_soundbias(uint16_t value);
    uint32_t samples_per_event() const;
    uint32_t cycles_until_next_sample_event() const;
    void sample_until_current_time();
    // Mixes one output slot of the current event: canon, or PSG plus the
    // MP2K shadow while it substitutes. The single place both the event and
    // the mid-event catch-up (sample_until_current_time) produce samples.
    void mix_slot(uint32_t slot);
    int16_t psg_low_pass(int16_t in, PsgLowPass& filter);
    void run_sample_event();
    void ch1_trigger();
    void ch2_trigger();
    void ch3_trigger();
    void ch4_trigger();
    // include_direct=false omits the Direct Sound FIFO contribution (PSG
    // only) — used when the MP2K shadow substitutes the direct-sound mix.
    // `tap`, if non-null, receives the raw per-channel breakdown for the
    // always-on capture ring (does not affect the returned mixed sample).
    struct ChannelTap {
        int16_t ch[4] = {};
        int16_t direct_a = 0;
        int16_t direct_b = 0;
    };
    StereoFrame mix_one_sample(uint32_t direct_slot, bool include_direct = true,
                           ChannelTap* tap = nullptr);

    // ── MP2K HLE shadow (verified-enhancement; default off) ──────
    Mp2kShadow shadow_{};
    std::vector<Mp2kSig> shadow_sigs_;  // kept to re-arm on a player toggle
    MemView    shadow_mem_{};
    bool       shadow_enabled_ = false;
    uint64_t   shadow_cursor_ = 0;          // running grid-sample count
    uint64_t   shadow_enabled_samples_ = 0;  // samples rendered while enabled
    uint64_t   shadow_live_samples_ = 0;     // ... of which substituted
};

}  // namespace gba

// host_platform.h — Host-side things: file I/O, time, threads,
// window + audio device output.

#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

namespace gbarecomp {

// Read an entire file into memory. Returns empty vector + sets `error`
// on failure. Used for ROM and BIOS loading.
std::vector<unsigned char> read_file(const std::string& path,
                                     std::string* error = nullptr);

// ── FramePacer ─────────────────────────────────────────────────────
// Wall-clock frame limiter. Emulation speed must be governed by the
// GBA's real frame rate (59.7275 Hz), NOT by the host monitor's refresh
// rate — relying on SDL's PRESENTVSYNC made the game run at monitor
// speed (e.g. 2.75x on a 164 Hz panel; see MinishCapRecomp MC-HP-004).
//
// Maintains a monotonic deadline advanced by exactly one GBA frame
// period each call. wait() blocks until that deadline using a hybrid
// sleep-then-spin (Windows' default ~15.6 ms timer granularity is too
// coarse for a 16.74 ms target, so the pacer raises timer resolution to
// 1 ms for its lifetime and spins the final sub-ms). If the host falls
// more than a frame behind, the deadline resyncs to now rather than
// trying to catch up (no death spiral). Uncapping enables fast-forward.
class FramePacer {
public:
    // GBA: 16'777'216 Hz / 280'896 cycles-per-frame = 59.7275 Hz.
    static constexpr double kGbaFrameHz = 16777216.0 / 280896.0;

    explicit FramePacer(double target_hz = kGbaFrameHz);
    ~FramePacer();

    FramePacer(const FramePacer&) = delete;
    FramePacer& operator=(const FramePacer&) = delete;

    // Block until the next frame's deadline. Call once per presented
    // frame. No-op while uncapped.
    //
    // `frames` is the banked-frame count for this present (normally 1).
    // A present can cover k>1 guest frames when stale-frame presents were
    // skipped (the present hook only presents on frame change): without
    // accounting, those banked frames escape throttling and the guest
    // wall-clock runs fast (measured +5% in battle, with audio-bridge
    // flood as the audible symptom). The deadline advances by the banked
    // count so one wait throttles all of them; frames==1 is exactly the
    // old behavior. Fast-forward presents one frame per wait already, so
    // it is unaffected. The behind-resync below still bounds real stalls.
    void wait_for_next_frame(uint64_t frames = 1);

    // Schedule a display sample without advancing the guest deadline.
    bool wait_for_sample(uint64_t offset, uint64_t interval, uint64_t span) const;
    uint64_t timeline() const { return timeline_; }

    // Realign the deadline to "now". Call after any non-real-time jump
    // (startup, save-state load) so the pacer doesn't try to catch up.
    void reset();

    // Fast-forward toggle. While uncapped, wait_for_next_frame() returns
    // immediately and the deadline tracks now.
    void set_uncapped(bool on) { uncapped_ = on; }
    bool uncapped() const { return uncapped_; }

private:
    using clock = std::chrono::steady_clock;
    void wait_until(clock::time_point target) const;
    uint64_t timeline_ = 0;
    std::chrono::nanoseconds period_{};
    clock::time_point next_{};
    bool uncapped_ = false;
    bool raised_timer_res_ = false;
    // HP-002: Windows high-resolution waitable timer (HANDLE, void* here to
    // keep windows.h out of this header). sleep_until quantizes to the 64 Hz
    // system tick under load; the phase drift between that grid and the
    // 16.742 ms frame period produced a measured 234 ms beat of 20-24 ms
    // oversleeps (52/75 late frames in the frame-phase ring). The hi-res
    // timer waits on the exact deadline instead; null = pre-1803 fallback
    // to the old hybrid sleep.
    void* wait_timer_ = nullptr;
};

}  // namespace gbarecomp

#include <retro_presentation/pacing.h>
#include "host_platform.h"

#include <cstdio>
#include <filesystem>
#include <thread>

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <timeapi.h>  // timeBeginPeriod/timeEndPeriod (excluded by LEAN_AND_MEAN)
#  if defined(_MSC_VER)
#    pragma comment(lib, "winmm.lib")  // MinGW links winmm via CMake
#  endif
#endif

namespace gbarecomp {

FramePacer::FramePacer(double target_hz) {
    if (target_hz <= 0.0) target_hz = kGbaFrameHz;
    period_ = std::chrono::nanoseconds(
        static_cast<long long>(1e9 / target_hz + 0.5));
#if defined(_WIN32)
    // Raise the scheduler timer resolution to 1 ms so sleep_until is
    // accurate enough for ~16.74 ms frame pacing.
    if (timeBeginPeriod(1) == TIMERR_NOERROR) raised_timer_res_ = true;
    // HP-002: high-resolution waitable timer (Win10 1803+). sleep_until
    // quantizes to the system tick under load; its phase drift against the
    // 16.742 ms frame period measured as a 234 ms beat of 20-24 ms
    // oversleeps. This timer honors sub-millisecond due times. Null on
    // older Windows -> the hybrid sleep below still applies.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    wait_timer_ = CreateWaitableTimerExW(
        nullptr, nullptr,
        CREATE_WAITABLE_TIMER_MANUAL_RESET |
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS);
#endif
    reset();
}

FramePacer::~FramePacer() {
#if defined(_WIN32)
    if (wait_timer_) CloseHandle(static_cast<HANDLE>(wait_timer_));
    if (raised_timer_res_) timeEndPeriod(1);
#endif
}

void FramePacer::reset() {
    ++timeline_;
    next_ = clock::now() + period_;
}

bool FramePacer::wait_for_sample(uint64_t offset, uint64_t interval, uint64_t span) const {
    // Render one display interval before the sample deadline. If already
    // late, drop redundant presents and keep the final sample of this step.
    auto time_at = [&](uint64_t t) {
        return next_ - period_ * int64_t(span - t) / int64_t(span);
    };
    if (uncapped_ || (offset + interval <= span && clock::now() >= time_at(offset)))
        return false;
    if (offset > interval) wait_until(time_at(offset - interval));
    return true;
}

void FramePacer::wait_for_next_frame(uint64_t frames) {
    if (uncapped_) {
        next_ = clock::now();  // keep the deadline current for re-cap
        return;
    }
    // Throttle banked frames: a present covering k>1 guest frames (after
    // stale-frame skips) advances the deadline by the banked count before
    // waiting, so this one wait paces all of them. Clamped defensively;
    // a genuine multi-second stall still resyncs below. frames==1 skips
    // the adjustment entirely (bit-identical to the old path).
    if (frames > 1) {
        uint64_t extra = frames - 1u;
        if (extra > 15u) extra = 15u;
        next_ += period_ * static_cast<std::chrono::nanoseconds::rep>(extra);
    }
    const auto ticks = [](clock::time_point t) {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count());
    };
    const clock::time_point now = clock::now();
    uint64_t deadline = ticks(next_);
    if (!retro_fixed_deadline_begin(ticks(now), &deadline, period_.count(), 0)) {
        next_ = clock::time_point(std::chrono::nanoseconds(deadline));
        return;
    }
    wait_until(next_);

    // Never pay back a late wake with a shortened following frame. That
    // short/long pair is especially visible during steady pixel scrolling.
    // Normal sub-millisecond timer error retains the absolute cadence; a
    // scheduler or present stall above 1.5 ms establishes a fresh full-frame
    // period instead of producing a visibly short recovery frame.
    const clock::time_point woke = clock::now();
    next_ = clock::time_point(std::chrono::nanoseconds(
        retro_fixed_deadline_finish(ticks(next_), ticks(woke), period_.count(), 1500000)));
}

void FramePacer::wait_until(clock::time_point target) const {
    const clock::time_point now = clock::now();
    // A high-resolution waitable timer is already precise enough on modern
    // Windows. Waiting directly on it avoids a 1.2 ms yield/spin tail whose
    // wake time becomes erratic when the game process runs at Idle priority.
#if defined(_WIN32)
    if (target > now) {
        if (wait_timer_) {
            const auto due_ns = std::chrono::duration_cast<
                std::chrono::nanoseconds>(target - now).count();
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(
                due_ns >= 100 ? due_ns / 100 : 1);
            HANDLE t = static_cast<HANDLE>(wait_timer_);
            if (SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(t, INFINITE);
            } else {
                std::this_thread::sleep_until(target);
            }
        } else {
            std::this_thread::sleep_until(target);
        }
    }
#else
    // Hybrid wait: sleep most of the gap (cheap, but coarse), then yield
    // through the final ~1 ms for deadline accuracy.
    constexpr auto kSpinTail = std::chrono::microseconds(1200);
    if (target - now > kSpinTail) {
        std::this_thread::sleep_until(target - kSpinTail);
    }
#endif
    while (clock::now() < target) {
        std::this_thread::yield();
    }
}

std::vector<unsigned char> read_file(const std::string& path, std::string* error) {
    std::vector<unsigned char> out;
#if defined(_WIN32)
    // Catalog/launcher paths are UTF-8 even without an active-code-page
    // manifest (for example on older Windows Server installations).
    std::FILE* f = nullptr;
    try { f = _wfopen(std::filesystem::u8path(path).c_str(), L"rb"); }
    catch (const std::exception&) {
        if (error) *error = "invalid UTF-8 file path: " + path;
        return out;
    }
#else
    std::FILE* f = std::fopen(path.c_str(), "rb");
#endif
    if (!f) {
        if (error) *error = "open failed: " + path;
        return out;
    }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        if (error) *error = "ftell failed: " + path;
        std::fclose(f);
        return out;
    }
    out.resize(static_cast<std::size_t>(sz));
    std::size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    if (got != out.size()) {
        out.clear();
        if (error) *error = "short read: " + path;
    }
    return out;
}

}  // namespace gbarecomp

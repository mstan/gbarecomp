#pragma once

namespace gbarecomp {

struct HostAudioSizing {
    double target_ms;
    double preroll_ms;
};

// The bridge cushion must be expressed against what the device actually does,
// not a fixed millisecond guess: SDL may hand back a different frequency (and
// therefore a different callback duration) than requested. Four callbacks of
// steady cushion gives the fill servo room between callbacks; sixteen callbacks
// of pre-roll hides the cold-start recomp hitch. Both floor at the ecosystem
// values (60 ms / 250 ms), which equal 3.84 / 16 periods at 65536 Hz with a
// 1024-frame callback.
inline HostAudioSizing host_audio_sizing(int device_frames, int device_rate) {
    if (device_frames <= 0 || device_rate <= 0) return {60.0, 250.0};
    const double period_ms = 1000.0 * static_cast<double>(device_frames) /
                             static_cast<double>(device_rate);
    HostAudioSizing s;
    s.target_ms = period_ms * 4.0;
    if (s.target_ms < 60.0) s.target_ms = 60.0;
    s.preroll_ms = period_ms * 16.0;
    if (s.preroll_ms < 250.0) s.preroll_ms = 250.0;
    return s;
}

}  // namespace gbarecomp

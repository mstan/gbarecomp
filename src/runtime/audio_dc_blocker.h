#pragma once
// Removes the constant part of the host output. A game can stop its sound timer
// and leave Direct Sound holding a nonzero sample; some speakers thump on that.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace gbarecomp {
class AudioDcBlocker {
public:
    void reset() { level_[0] = level_[1] = 0.0; }

    // Interleaved stereo S16. `out` may alias `in`. Removing the level can double
    // the range, so the volume is applied before the only clamp.
    void process(const int16_t* in, std::size_t frames, uint32_t rate, int volume_percent,
                 int16_t* out) {
        // One-pole high-pass at 5 Hz, well below audible bass.
        const double k = 1.0 - std::exp(-2.0 * 3.14159265358979 * 5.0 / rate);
        const double gain = volume_percent / 100.0;
        for (std::size_t i = 0; i < frames * 2; ++i) {
            double& level = level_[i & 1];
            const double x = in[i];
            level += (x - level) * k;
            out[i] = static_cast<int16_t>(
                std::lround(std::clamp((x - level) * gain, -32768.0, 32767.0)));
        }
    }

private:
    double level_[2] = {0.0, 0.0};
};
}  // namespace gbarecomp

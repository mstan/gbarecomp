#include "audio_dc_blocker.h"

#include <cmath>
#include <cstdio>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main() {
    for (const uint32_t rate : {32768u, 65536u, 131072u, 262144u}) {
        // A held level, on one channel only, settles to exact silence.
        gbarecomp::AudioDcBlocker held;
        std::vector<int16_t> pcm(rate * 2);
        for (std::size_t i = 0; i < pcm.size(); i += 2) pcm[i] = -192;
        held.process(pcm.data(), rate, rate, 100, pcm.data());
        for (std::size_t i = rate; i < pcm.size(); ++i) CHECK(pcm[i] == 0);

        // Low bass on top of an offset keeps its loudness, and only loses the offset.
        gbarecomp::AudioDcBlocker bass;
        for (std::size_t i = 0; i < pcm.size(); ++i)
            pcm[i] = static_cast<int16_t>(
                2000 + std::lround(8000 * std::sin(2 * 3.14159265358979 * 40 * double(i / 2) / rate)));
        bass.process(pcm.data(), rate, rate, 100, pcm.data());
        int low = 0, high = 0;
        for (std::size_t i = rate; i < pcm.size(); ++i) {
            low = std::min<int>(low, pcm[i]);
            high = std::max<int>(high, pcm[i]);
        }
        CHECK(high > 7900 && high <= 8000 && low < -7900 && low >= -8000);

        // A full-scale swing clamps instead of wrapping around.
        gbarecomp::AudioDcBlocker swing;
        for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = i < rate ? -32768 : 32767;
        swing.process(pcm.data(), rate, rate, 100, pcm.data());
        CHECK(pcm[rate] == 32767);

        // The volume comes before the clamp: this swing fits at 50%.
        gbarecomp::AudioDcBlocker quiet;
        for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = i < rate ? -24576 : 24384;
        quiet.process(pcm.data(), rate, rate, 50, pcm.data());
        CHECK(pcm[rate] > 24400 && pcm[rate] <= 24480);

        // After a reset, the old level doesn't leak into the new stream.
        quiet.reset();
        std::vector<int16_t> silence(2000);
        quiet.process(silence.data(), 1000, rate, 100, silence.data());
        for (const int16_t sample : silence) CHECK(sample == 0);
    }
    return 0;
}

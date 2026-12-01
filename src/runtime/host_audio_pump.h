#pragma once

#include <cstddef>
#include <cstdint>

namespace gbarecomp {

// Move every sample the GBA mixer produced since the last video frame into the
// host audio sink.
//
// This is deliberately a loop, not a single drain. The mixer's playback ring
// holds 16384 frames, while one 59.7 Hz video frame produces:
//   32768 Hz  ->  550 frames
//   65536 Hz  -> 1097 frames
//  131072 Hz  -> 2194 frames
//  262144 Hz  -> 4389 frames
// A single drain bounded by `max_frames` (2048) therefore strands 146 frames
// per frame at 131072 Hz and 2341 per frame at 262144 Hz. The ring then
// overruns and drops the oldest audio -- over half of every frame at
// 262144 Hz -- which is heard as continuous crackle. Draining every block
// keeps production and consumption equal at all four SOUNDBIAS rates.
//
// `drain` must return a run of frames that share one rate tag (the GbaAudio
// contract); each block is delivered with its own tag. `budget` bounds the
// worst case per frame; 16 x 2048 frames covers one 262144 Hz frame (4389)
// and any ring backlog up to the 16384-frame ring capacity.
template <class Drain, class Mix, class Push>
inline void pump_host_audio_blocks(Drain&& drain, int16_t* scratch,
                                   std::size_t max_frames, int budget,
                                   Mix&& mix, Push&& push) {
    for (int i = 0; i < budget; ++i) {
        uint32_t rate = 0;
        const std::size_t frames = drain(scratch, max_frames, rate);
        if (frames == 0) return;
        mix(scratch, frames, rate);
        push(scratch, frames, rate);
    }
}

}  // namespace gbarecomp

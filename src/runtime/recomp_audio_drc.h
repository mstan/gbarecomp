#pragma once
#include <recomp_audio/drc.h>
static inline void gba_audio_config_defaults(rab_config* config) {
    rab_config_defaults(config);
    config->delivery_profile = 2;
    /* GBA authority: phones render below real time, so the servo must follow a
     * few percent of production deficit; the boot pre-roll must drain in
     * seconds rather than at 5 ms/s; and concealment must cover a stall long
     * enough to rebuild the cushion after the producer resumes. */
    config->kp             = 0.08;
    config->max_correction = 0.05;
    config->slew_pp_per_s  = 3.0;
    config->stretch_limit_ms = 300.0;
}
#define rab_config_defaults gba_audio_config_defaults

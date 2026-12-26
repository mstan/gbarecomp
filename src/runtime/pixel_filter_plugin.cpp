// Title-side half of the "Pixel Smoothing" mod. gbarecomp_target_pixel_smoothing
// compiles it into a title with the ids of that title's own package.
#include "mod_runtime.h"
#include "pixel_filter.h"

namespace {
void reset_smoothing() { gbarecomp::set_pixel_filter(gbarecomp::PixelFilterKind::Off); }
void activate_smoothing() {
    // Older packages saved the toggle without a choice; that toggle was HQ2x.
    gbarecomp::set_pixel_filter(gbarecomp::pixel_filter_from_option(
        gba_mod_option_value(GBARECOMP_SMOOTHING_PACKAGE, GBARECOMP_SMOOTHING_FEATURE, "filter"),
        gbarecomp::PixelFilterKind::Hq2x));
}
}
GBA_MOD_CONSTRUCTOR(gbarecomp_register_pixel_smoothing) {
    (void)gba_mod_register_reset_callback(reset_smoothing);
    (void)gba_mod_register_activation_plugin(GBARECOMP_SMOOTHING_PLUGIN, activate_smoothing);
}

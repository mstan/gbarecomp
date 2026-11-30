// The BIOS HLE unit tests drive bios_hle.cpp without a runner or bus library:
// there is no active bus, so the native-BIOS prefetch latch is never reached.
#include "gba_bus.h"

namespace gbarecomp {
gba::GbaBus* active_bus() { return nullptr; }
}
uint32_t gba::GbaBus::prefetch_word(uint32_t, bool) const { return 0; }

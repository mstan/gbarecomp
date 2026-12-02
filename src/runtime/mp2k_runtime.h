#pragma once
#include <cstdint>

namespace gbarecomp {
// Hook the shared dispatch boundary; descriptors follow the selected native
// cartridge program and all persistent mixer state stays in that machine's RAM.
int mp2k_native_dispatch(std::uint32_t pc, int thumb);
}

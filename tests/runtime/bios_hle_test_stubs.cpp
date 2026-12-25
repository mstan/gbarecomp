// The BIOS HLE unit tests drive bios_hle.cpp without a runner or bus library:
// there is no active bus, so the native-BIOS prefetch latch is never reached.
#include "gba_bus.h"
#include "runtime_arm.h"

#include <cstdio>
#include <cstdlib>

namespace {
[[noreturn]] void unexpected_runner_callback(const char* name) {
    std::fprintf(stderr, "BIOS HLE fixture reached unused runner callback: %s\n", name);
    std::abort();
}
}

// SoftReset shares this translation unit with the tested math/copy services,
// but is not exercised by these fixtures. Resolve its runner-only references
// here rather than extracting the full runtime and its own CPU globals.
bool g_stub_in_session = false;
namespace gbarecomp {
bool runtime_in_session_execution() { return g_stub_in_session; }
}

extern "C" {
uint32_t g_bios_cart_started = 1;
uint32_t g_runtime_resume_pc = 0;
void runtime_msr_cpsr(uint32_t, uint32_t) {
    unexpected_runner_callback("runtime_msr_cpsr");
}
uint32_t runtime_mem_cycles(uint32_t, uint32_t, uint32_t) { return 1; }
// No firmware provider is bound: native interrupt waits are not exercised.
int (*g_bios_hle_dispatch_hook)(uint32_t, int) = nullptr;
}

#include "bios_hle.h"
int (*gba::bios_hle_firmware_hook(bool))(uint32_t, int) {
    unexpected_runner_callback("bios_hle_firmware_hook");
}

namespace gbarecomp {
gba::GbaBus* active_bus() { return nullptr; }
}
uint32_t gba::GbaBus::prefetch_word(uint32_t, bool) const {
    unexpected_runner_callback("GbaBus::prefetch_word");
}

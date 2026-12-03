#include "execution_coverage.h"
#include "runtime_arm.h"
#include "self_heal.h"

#include <cstdio>

namespace gbarecomp {
namespace {
void percent(char (&out)[32], std::uint64_t native, std::uint64_t guest,
             bool available) {
    const long double total = static_cast<long double>(native) + guest;
    if (!available || total == 0) {
        std::snprintf(out, sizeof(out), "n/a");
        return;
    }
    std::snprintf(out, sizeof(out), "%.2f", static_cast<double>(100.0L * native / total));
}
} // namespace

void report_execution_coverage(const gba::Mp2kNativeAudit& mixer,
                               bool accounting_trustworthy) {
    const auto compiled = g_runtime_compiled_guest_instructions;
    const auto interpreted = self_heal_interpreted_insns();
    const bool available = accounting_trustworthy &&
        runtime_compiled_guest_instruction_accounting_available();
    char cpu_percent[32], mixer_percent[32], compiled_text[32];
    if (available) std::snprintf(compiled_text, sizeof(compiled_text), "%llu",
                                 static_cast<unsigned long long>(compiled));
    else std::snprintf(compiled_text, sizeof(compiled_text), "unavailable");
    percent(cpu_percent, compiled, interpreted, available);
    const bool mixer_valid = mixer.native <= mixer.calls;
    const auto guest_calls = mixer_valid ? mixer.calls - mixer.native : 0;
    percent(mixer_percent, mixer.native, guest_calls, mixer_valid);
    std::fprintf(stderr,
        "[GBA-NATIVE-SHARE] phase=exit guest_instructions_native_pct=%s "
        "guest_compiled_instructions=%s guest_interpreted_instructions=%llu "
        "guest_accounting=%s guest_scope=process_including_rollback_reruns_excluding_shadow "
        "sound_work_native_pct=n/a sound_work_units=unmeasured "
        "mp2k_pcm_native_call_pct=%s mp2k_pcm_native_calls=%llu "
        "mp2k_pcm_guest_calls=%llu mp2k_scope=current_machine_audit_epochs\n",
        cpu_percent, compiled_text,
        static_cast<unsigned long long>(interpreted), available ? "complete" : "unavailable",
        mixer_percent, static_cast<unsigned long long>(mixer.native),
        static_cast<unsigned long long>(guest_calls));
}

} // namespace gbarecomp

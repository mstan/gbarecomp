#pragma once

#include "mp2k_native.h"

namespace gbarecomp {

// Host diagnostics only. These counters never enter guest state or peer hashes.
// Mixer entries describe the supplied machines' current audit epochs; they do
// not measure all sound-driver work or instruction-equivalent HLE work.
void report_execution_coverage(const gba::Mp2kNativeAudit& mixer,
                               bool accounting_trustworthy = true);

} // namespace gbarecomp

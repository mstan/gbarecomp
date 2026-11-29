// emit_function.h — lower ONE discovered function to its C body text.
//
// Extracted from tools/gba_recompile/main.cpp so the SAME emitter serves
// both the offline corpus build (the tool) AND the runtime self-healing
// recompiler (Stage 2: a dispatch miss → emit this one function → gcc → DLL).
// emit_function_body_str() returns the statements that go INSIDE the
// `void name(void) { ... }` wrapper, byte-for-byte identical to what the
// tool has always written — which is what lets a runtime-recompiled overlay
// be fingerprint-identical to the static corpus.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "function_finder.h"  // gbarecomp::Function, CpuMode

namespace gbarecomp {

// True when every path from `target` overwrites LR before anything reads it,
// i.e. a BL to `target` is a far branch whose link value can never be
// returned through (compilers use THUMB BL for jumps beyond B's +/-2 KB).
// Conservative: any indirect transfer, SWI, MSR, undecodable or out-of-image
// instruction, or an exhausted budget answers false. Only immutable
// cartridge ROM / BIOS targets are analysed; RAM code always answers false.
bool link_register_dead_at(const uint8_t* image, std::size_t image_size,
                           uint32_t image_base, uint32_t target, bool thumb);

// Body text for `fn` (the inside of `void <name>(void) { ... }`).
// `names_by_key` maps (addr<<1)|thumb → function name for resolving direct
// B/BL targets to C calls; an EMPTY map lowers every B/BL to
// runtime_dispatch(target) (the form Stage-2 overlays use — all inter-function
// flow routes back through the host dispatcher).
std::string emit_function_body_str(
    const Function& fn, const uint8_t* rom, std::size_t rom_size,
    uint32_t rom_base,
    const std::unordered_map<uint64_t, std::string>& names_by_key,
    const std::unordered_set<uint32_t>*
        alu_immediate_override_pcs = nullptr,
    const std::unordered_set<uint64_t>*
        mod_function_hook_keys = nullptr,
    bool runtime_ram_placement = false,
    bool native_regions = false,
    bool block_timing = false);

// Thin FILE* wrapper: emit_function_body_str + fputs. Used by the offline
// tool's write_body() so its output stays byte-identical.
void emit_function_body(
    std::FILE* f, const Function& fn, const uint8_t* rom,
    std::size_t rom_size, uint32_t rom_base,
    const std::unordered_map<uint64_t, std::string>& names_by_key,
    const std::unordered_set<uint32_t>*
        alu_immediate_override_pcs = nullptr,
    const std::unordered_set<uint64_t>*
        mod_function_hook_keys = nullptr,
    bool native_regions = false,
    bool block_timing = false);

// Build default for production emission (gba_recompile and runtime self-heal):
// block CPU timing unless GBARECOMP_CPU_TIMING_IMPLEMENTATION=LLE selected the
// exact per-instruction emission.
constexpr bool kDefaultBlockCpuTiming =
#if defined(GBARECOMP_CPU_TIMING_EXACT)
    false;
#else
    true;
#endif

}  // namespace gbarecomp

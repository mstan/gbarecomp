// runtime_arm_default_aborts.cpp — production definitions of
// runtime_dispatch_miss + runtime_unimplemented_op.
//
// These would conceptually live alongside the rest of runtime_arm.cpp
// in gbarecomp_armv4t, but MinGW's PE-COFF target doesn't reliably
// resolve weak symbols out of static archives — so we can't use the
// "weak default + strong override" pattern that works on ELF. Instead
// we split: gbarecomp_armv4t has no defaults for these symbols, and
// every consumer must supply them.
//
//   * runtime_unimplemented_op — a CODEGEN gap (an IrOp the recompiler
//     hasn't lowered). This ALWAYS aborts loudly: it is a P0
//     codegen-completion task, never self-healed (PRINCIPLES.md
//     "Genuine interpreter gaps still abort loudly").
//
//   * runtime_dispatch_miss — a DISPATCH gap (a guest PC with no
//     generated function: the finder didn't reach it, or it was
//     deliberately excluded). As of Stage 1 this SELF-HEALS: it bridges
//     the missed call through the reference interpreter and returns
//     control to recompiled code, while recording the miss for a reviewed
//     TOML proposal. Routine per-PC logging is opt-in so console I/O cannot
//     stall gameplay. See PRINCIPLES.md
//     "Honest self-healing" and src/runtime/self_heal.h.
//
// Test consumers (tests/codegen/stubs.cpp) link only gbarecomp_armv4t
// and supply their own versions that record state for the diff runner.

#include "runtime_arm.h"
#include "runtime_context.h"
#include "mod_function_hooks.h"
#include "symbol_lookup.h"
#include "self_heal.h"
#include "overlay_loader.h"
#include "arm_cpu_bridge.h"
#include "runtime_bus_bridge.h"

#include "cpu_state.h"
#include "interpreter.h"
#include "arm_decode.h"
#include "thumb_decode.h"
#include "arm_ir.h"

#include "../gba/gba_bus.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <vector>
#if defined(_WIN32)
#include <process.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

// ── Self-heal coverage bookkeeping ─────────────────────────────────
// Per-missed-PC record. `thumb` is the instruction-set state at the
// miss; `count` is how many times the bridge ran for this PC.
struct MissRec {
    bool          thumb = false;
    std::uint64_t count = 0;
    // The top-level/empty-stack "fallback bridge" stderr line is emitted ONCE
    // per PC (like the dispatch-miss line); per-occurrence counts live in the
    // exit report. A hot interior-resume bridge (e.g. the WaitForVBlank poll
    // yielding at an interior PC every frame) would otherwise flood stderr —
    // and console I/O is slow enough to dominate windowed wall-time. (recomp-
    // template PRINCIPLES: structured debug surface, never printf spam.)
    bool          toplevel_logged = false;
};

std::map<std::uint32_t, MissRec> g_misses;        // keyed by PC & ~1
std::uint64_t                    g_interp_insns = 0;
bool                             g_miss_notice_logged = false;

// ── Fatal-abort crash log ──────────────────────────────────────────
// Every fatal site below prints to stderr, which a GUI-subsystem build (or a
// desktop-launched AppImage) never shows. fatal_abort() mirrors the same line,
// plus this session's bridged dispatch misses, into crash.log beside the
// executable so a player-box crash is diagnosable from the artifact alone.
// Where the executable directory cannot be resolved or written, only stderr is
// used, exactly as before.
std::string crash_log_path() {
#if defined(_WIN32)
    char buf[MAX_PATH];
    const DWORD n = GetModuleFileNameA(nullptr, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return {};
    const std::string path(buf, n);
#elif defined(__linux__)
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    const std::string path(buf, static_cast<std::size_t>(n));
#else
    const std::string path;
#endif
    const std::size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) return {};
    return path.substr(0, slash + 1) + "crash.log";
}

void crash_log_write(const char* message) {
    const std::string path = crash_log_path();
    if (path.empty()) return;
    std::FILE* f = std::fopen(path.c_str(), "a");
    if (!f) return;
    std::fputs(message, f);
    std::fprintf(f, "session dispatch misses: %zu distinct PCs\n", g_misses.size());
    for (const auto& [pc, rec] : g_misses)
        std::fprintf(f, "  pc=0x%08X (%s) count=%llu\n", pc,
                     rec.thumb ? "thumb" : "arm",
                     static_cast<unsigned long long>(rec.count));
    std::fputs("\n", f);
    std::fclose(f);
}

// Print a fatal diagnostic to stderr, mirror it to crash.log, dump the recent
// dispatch trace, and abort. Every fatal site in this file goes through here.
[[noreturn]] void fatal_abort(const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
void fatal_abort(const char* fmt, ...) {
    char message[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    std::fputs(message, stderr);
    std::fflush(stderr);
    crash_log_write(message);
    runtime_trace_dump_recent(96);
    std::abort();
}

bool self_heal_verbose() {
    const char* value = std::getenv("GBARECOMP_SELFHEAL_VERBOSE");
    return value && value[0] != '\0' && value[0] != '0';
}

void reject_strict_interpreter(uint32_t pc,const char* path) {
    if (!GBARECOMP_QA_STOP) return;
    std::fprintf(stderr,"runtime_arm: STRICT_STATIC %s interpreter execution for "
        "pc=0x%08X is forbidden; use verified AOT coverage.\n",path,pc);
    runtime_trace_dump_recent(96);
    std::abort();
}

// Program identity, set once at startup, stamped into the persisted miss/
// coverage logs so they are never ambiguous about which game produced them
// (and so per-game default filenames don't clobber each other).
std::string g_prog_title;
std::string g_prog_code;
std::string g_prog_sha1;

// Hard backstop so a runaway bridge (e.g. an interpreted infinite loop
// that never reaches the stop address) fails loudly instead of hanging
// forever. Far above any real BIOS/cart subroutine length.
constexpr std::uint64_t kBridgeIterationCap = 200'000'000ull;

// Always-on, per-bridge history of the most recent control transfers, kept on
// the bridge's own stack (no arming, no allocation) and printed by every bridge
// abort, so a runaway names what the interpreted subtree was doing instead of
// only its last PC. kind: 'B' branch/return, 'C' call, 'S' SWI (to = PC after
// runtime_swi), 'I' IRQ taken during the instruction's tick (to = PC after).
struct BridgeXfer {
    std::uint32_t from = 0;
    std::uint32_t to   = 0;
    std::uint64_t insn = 0;  // bridged-instruction index of the transfer
    char          kind = 0;
};
constexpr std::uint32_t kBridgeXferRing = 32;

struct BridgeHistory {
    BridgeXfer    ring[kBridgeXferRing];
    std::uint32_t write = 0;
    std::uint32_t count = 0;
    std::uint64_t swis = 0;
    std::uint64_t irqs = 0;
    void note(char kind, std::uint32_t from, std::uint32_t to,
              std::uint64_t insn) {
        ring[write] = BridgeXfer{from, to, insn, kind};
        write = (write + 1u) % kBridgeXferRing;
        if (count < kBridgeXferRing) ++count;
    }
};

}  // namespace

namespace gbarecomp {

void self_heal_reset() {
    g_misses.clear();
    g_interp_insns = 0;
}

void self_heal_set_program_identity(const char* title, const char* code,
                                    const char* sha1) {
    g_prog_title = title ? title : "";
    g_prog_code  = code ? code : "";
    g_prog_sha1  = sha1 ? sha1 : "";
}

bool self_heal_any_misses() { return !g_misses.empty(); }

std::uint32_t self_heal_distinct_misses() {
    return static_cast<std::uint32_t>(g_misses.size());
}

std::uint64_t self_heal_interpreted_insns() { return g_interp_insns; }
void self_heal_restore_interpreted_insns(std::uint64_t count) {
    g_interp_insns = count;
}

}  // namespace gbarecomp

namespace {

// Jump-table grouping shared by the banner, the frag and the coverage JSON:
// a tight run of same-mode misses is the signature of a computed-jump
// switch's case targets the finder couldn't size (the Kid_Head lesson,
// 0x08062894..0x08062920). kJtMaxGap spans an un-hit case block between two
// hit targets without merging genuinely separate functions.
constexpr std::uint32_t kJtMaxGap = 0x80;  // bytes between case targets
constexpr std::size_t   kJtMinRun = 3;     // run length to call it a table

std::vector<gbarecomp::SelfHealMiss> sorted_misses() {
    // std::map already orders by PC.
    std::vector<gbarecomp::SelfHealMiss> sorted;
    sorted.reserve(g_misses.size());
    for (const auto& kv : g_misses)
        sorted.push_back({kv.first, kv.second.thumb, kv.second.count});
    return sorted;
}

// Write `body` to `path` through a sibling temporary and a replacing rename,
// so a reader (or a crash mid-write) never sees a truncated file.
bool write_file_atomically(const std::string& path, const std::string& body,
                           const char* what) {
    static std::atomic<unsigned long long> sequence{0};
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    const std::string tmp = path + "." + std::to_string(pid) + "." +
        std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "self_heal: could not open %s for the %s\n",
                     tmp.c_str(), what);
        return false;
    }
    const bool wrote =
        std::fwrite(body.data(), 1, body.size(), f) == body.size();
    const bool closed = std::fclose(f) == 0;
    std::error_code ec;
    if (wrote && closed) std::filesystem::rename(tmp, path, ec);
    if (!wrote || !closed || ec) {
        std::fprintf(stderr, "self_heal: could not write %s for the %s%s%s\n",
                     path.c_str(), what, ec ? ": " : "",
                     ec ? ec.message().c_str() : "");
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

std::string frag_text() {
    const auto sorted = sorted_misses();
    const auto clusters =
        gbarecomp::self_heal_cluster_misses(sorted, kJtMaxGap, kJtMinRun);
    std::string out;
    char buf[1024];
    out +=
        "# recomp_master_misses.toml.frag — AUTO-GENERATED proposal.\n"
        "# These guest PCs were reached by runtime_dispatch with no generated\n"
        "# function and were bridged through the interpreter this session.\n"
        "# A HUMAN reviews these and merges the genuine ones into the binary's\n"
        "# config; this file is NEVER auto-merged (PRINCIPLES.md \"Never\n"
        "# auto-write game.toml\").\n"
        "#\n"
        "# Proposal shapes:\n"
        "#   [[extra_func]]  — a standalone missed function entry.\n"
        "#   [[jump_table]]  — flagged in a comment when a tight run of\n"
        "#       consecutive same-mode misses looks like a computed-jump\n"
        "#       switch's case targets. Sizing the table covers the whole\n"
        "#       switch in ONE entry; prefer it over the per-case [[extra_func]].\n"
        "# BIOS PCs (< 0x4000) belong in bios/gba_bios.toml; cart PCs in the\n"
        "# game's game.toml.\n";
    std::snprintf(buf, sizeof(buf),
        "#\n# game:  %s\n# code:  %s\n# sha1:  %s\n\n",
        g_prog_title.empty() ? "(unknown)" : g_prog_title.c_str(),
        g_prog_code.empty()  ? "(unknown)" : g_prog_code.c_str(),
        g_prog_sha1.empty()  ? "(unknown)" : g_prog_sha1.c_str());
    out += buf;
    for (const auto& c : clusters) {
        if (c.jump_table_candidate) {
            std::snprintf(buf, sizeof(buf),
                "# ── JUMP-TABLE CANDIDATE: %zu consecutive %s misses in "
                "[0x%08X, 0x%08X] ──\n"
                "# Likely the case targets of a computed-jump switch the finder\n"
                "# could not size. PREFER one sized [[jump_table]] over the %zu\n"
                "# [[extra_func]] below: find the abs32 table base (the\n"
                "# `ldr rT,[pc,#..]; add rT,index<<2; ldr/mov pc` dispatcher) and\n"
                "# add `[[jump_table]] addr=<base> stride=4 count=<CMP bound> "
                "format=\"abs32\" entries_mode=\"auto\"`.\n",
                c.end - c.begin, sorted[c.begin].thumb ? "thumb" : "arm",
                sorted[c.begin].pc, sorted[c.end - 1].pc, c.end - c.begin);
            out += buf;
        }
        for (std::size_t k = c.begin; k < c.end; ++k) {
            std::snprintf(buf, sizeof(buf),
                "[[extra_func]]\n"
                "addr = 0x%08X\n"
                "mode = \"%s\"\n"
                "note = \"proposed from self-heal miss-log; bridged x%llu%s\"\n\n",
                sorted[k].pc, sorted[k].thumb ? "thumb" : "arm",
                static_cast<unsigned long long>(sorted[k].count),
                c.jump_table_candidate
                  ? "; part of a JUMP-TABLE CANDIDATE (prefer a sized [[jump_table]])"
                  : "");
            out += buf;
        }
    }
    return out;
}

std::string misses_json(const char* phase) {
    std::uint64_t healed = 0, native_calls = 0, inflight = 0, failed = 0;
    gbarecomp::overlay_counters(&healed, &native_calls, &inflight, &failed);

    // Reuse the proposal writer's jump-table-candidate grouping so the
    // machine-readable summary flags which misses are case targets of an
    // unsized computed-jump switch (build loop / CI can prefer a sized
    // [[jump_table]] over the per-PC [[extra_func]] runs).
    const auto sorted = sorted_misses();
    const auto clusters =
        gbarecomp::self_heal_cluster_misses(sorted, kJtMaxGap, kJtMinRun);
    std::map<std::uint32_t, bool> jt_pc;  // pc -> in a jump-table candidate run
    std::size_t jt_regions = 0;
    for (const auto& c : clusters) {
        if (c.jump_table_candidate) ++jt_regions;
        for (std::size_t k = c.begin; k < c.end; ++k)
            jt_pc[sorted[k].pc] = c.jump_table_candidate;
    }

    // FULLY_STATIC iff nothing was bridged AND nothing was healed (a warm
    // cache heals with zero misses but is still NOT fully static).
    const bool fully_static = g_misses.empty() && healed == 0 && g_interp_insns == 0;

    std::string out;
    char buf[640];
    std::snprintf(buf, sizeof(buf),
        "{\"ok\":true,\"program\":\"%s\",\"code\":\"%s\",\"sha1\":\"%s\","
        "\"coverage\":\"%s\",\"enabled\":%s,"
        "\"distinct_misses\":%zu,\"interpreted_insns\":%llu,"
        "\"healed_native\":%llu,\"native_calls\":%llu,\"inflight\":%llu,"
        "\"failed\":%llu,\"jump_table_candidate_regions\":%zu,",
        g_prog_title.c_str(), g_prog_code.c_str(), g_prog_sha1.c_str(),
        fully_static ? "FULLY_STATIC" : "NOT_STATIC",
        gbarecomp::overlay_was_enabled() ? "true" : "false",
        g_misses.size(),
        static_cast<unsigned long long>(g_interp_insns),
        static_cast<unsigned long long>(healed),
        static_cast<unsigned long long>(native_calls),
        static_cast<unsigned long long>(inflight),
        static_cast<unsigned long long>(failed),
        jt_regions);
    out += buf;
    // Persisted files say whether they are the final exit report, an abort
    // flush, or an in-session snapshot (rewritten on every new distinct miss).
    if (phase) {
        out += "\"phase\":\"";
        out += phase;
        out += "\",";
    }
    out += "\"misses\":[";

    bool first = true;
    for (const auto& kv : g_misses) {
        std::uint64_t ncalls = 0;
        const bool is_healed =
            gbarecomp::overlay_query(kv.first, kv.second.thumb, &ncalls);
        std::snprintf(buf, sizeof(buf),
            "%s{\"pc\":\"0x%08X\",\"mode\":\"%s\",\"bridged\":%llu,"
            "\"healed\":%s,\"native_calls\":%llu,\"jump_table_candidate\":%s}",
            first ? "" : ",", kv.first, kv.second.thumb ? "thumb" : "arm",
            static_cast<unsigned long long>(kv.second.count),
            is_healed ? "true" : "false",
            static_cast<unsigned long long>(ncalls),
            jt_pc[kv.first] ? "true" : "false");
        out += buf;
        first = false;
    }
    out += "]}";
    return out;
}

// Persisted miss-proposal + coverage paths (empty = not configured). Set once
// at startup by the runner; the files are then kept current for the whole
// session instead of only at a clean exit (see self_heal_persist).
std::string g_persist_frag;
std::string g_persist_cov;
using SignalHandler = void (*)(int);
SignalHandler g_prev_sigabrt = SIG_DFL;
volatile std::sig_atomic_t g_in_abort_flush = 0;

void persist_on_sigabrt(int sig) {
    // Every std::abort() in the process (bridge runaway, interpreter gap,
    // STRICT_STATIC, call-stack overflow, IRQ storm, std::terminate, ...)
    // raises SIGABRT synchronously on the aborting thread, so the bookkeeping
    // is consistent here. Flush once, then hand the signal on.
    if (!g_in_abort_flush) {
        g_in_abort_flush = 1;
        gbarecomp::self_heal_persist("abort");
    }
    std::signal(sig, g_prev_sigabrt == SIG_ERR ? SIG_DFL : g_prev_sigabrt);
    std::raise(sig);
}

}  // namespace

namespace gbarecomp {

void self_heal_write_report(const char* frag_path) {
    // Stage-2: a warm-cache run can heal PCs to native with ZERO misses this
    // session (the overlay tier catches them before the bridge). Healed-from-
    // cache is STILL NOT fully static (PRINCIPLES.md "Coverage honesty is
    // load-bearing"), so the banner must factor in heals, not just misses.
    std::uint64_t healed = 0, native_calls = 0, inflight = 0, failed = 0;
    gbarecomp::overlay_counters(&healed, &native_calls, &inflight, &failed);

    if (g_misses.empty() && healed == 0 && g_interp_insns == 0) {
        std::printf("self_heal_coverage=FULLY_STATIC dispatch_misses=0 "
                    "interpreted_insns=0 healed_native=0\n");
        return;
    }

    // Coverage honesty: this run was NOT fully static.
    std::printf("self_heal_coverage=NOT_STATIC dispatch_misses=%zu "
                "interpreted_insns=%llu healed_native=%llu native_calls=%llu "
                "inflight=%llu failed=%llu\n",
                g_misses.size(),
                static_cast<unsigned long long>(g_interp_insns),
                static_cast<unsigned long long>(healed),
                static_cast<unsigned long long>(native_calls),
                static_cast<unsigned long long>(inflight),
                static_cast<unsigned long long>(failed));
    const auto clusters = gbarecomp::self_heal_cluster_misses(
        sorted_misses(), kJtMaxGap, kJtMinRun);
    std::size_t jt_candidates = 0;
    for (const auto& c : clusters)
        if (c.jump_table_candidate) ++jt_candidates;

    if (!g_misses.empty()) {
        std::printf("  (the interpreter bridged %zu distinct PC(s) this session; "
                    "see %s for [[extra_func]] / [[jump_table]] proposals — "
                    "human-review + merge, never auto-merged)\n",
                    g_misses.size(), frag_path ? frag_path : "(none)");
        if (jt_candidates) {
            std::printf("  %zu jump-table candidate region(s) flagged — prefer a "
                        "sized [[jump_table]] over the per-PC [[extra_func]] "
                        "runs.\n", jt_candidates);
        }
    }
    for (const auto& kv : g_misses) {
        std::uint32_t off = 0;
        const char* sym = gba_symbol_lookup(kv.first, &off);
        std::uint64_t ncalls = 0;
        const bool is_healed =
            gbarecomp::overlay_query(kv.first, kv.second.thumb, &ncalls);
        std::printf("    bridged 0x%08X (%s) x%llu%s%s%s\n",
                    kv.first, kv.second.thumb ? "thumb" : "arm",
                    static_cast<unsigned long long>(kv.second.count),
                    is_healed ? " [HEALED->native]" : "",
                    sym ? " near " : "", sym ? sym : "");
        (void)ncalls;
    }

    if (g_misses.empty() || !frag_path) return;
    write_file_atomically(frag_path, frag_text(), "miss proposal");
}

std::string self_heal_misses_json() { return misses_json(nullptr); }

bool self_heal_write_coverage_json(const char* path) {
    if (!path) return false;
    // Written on EVERY exit (unlike the frag, which only writes on misses) so
    // the build loop can read one file to confirm FULLY_STATIC or drive the
    // TOML merge loop. Same content as the TCP `misses` command, plus "phase".
    return write_file_atomically(path, misses_json("exit") + "\n",
                                 "coverage summary");
}

void self_heal_set_persist_paths(const char* frag_path,
                                 const char* coverage_path) {
    g_persist_frag = frag_path ? frag_path : "";
    g_persist_cov  = coverage_path ? coverage_path : "";
    static bool handler_installed = false;
    if (!handler_installed) {
        handler_installed = true;
        g_prev_sigabrt = std::signal(SIGABRT, persist_on_sigabrt);
    }
    // Replace any previous session's coverage file right away: a run that is
    // later killed must not leave another run's verdict behind.
    self_heal_persist("running");
}

void self_heal_persist(const char* phase) {
    if (!g_persist_frag.empty())
        write_file_atomically(g_persist_frag, frag_text(), "miss proposal");
    if (!g_persist_cov.empty())
        write_file_atomically(g_persist_cov, misses_json(phase) + "\n",
                              "coverage summary");
}

}  // namespace gbarecomp

namespace {

// Record a bridged miss. Detailed first-occurrence logging is opt-in; the
// default emits one session notice and leaves per-PC detail to the persisted
// proposal/coverage reports and live debug surface.
void record_and_log_miss(std::uint32_t pc, bool thumb) {
    MissRec& r = g_misses[pc];
    bool first = (r.count == 0);
    r.thumb = thumb;
    ++r.count;
    if (first) {
        // Keep the persisted proposal/coverage current: a run that later
        // aborts or is killed must not lose what it already discovered.
        gbarecomp::self_heal_persist("running");
        char symbuf[96];
        symbuf[0] = '\0';
        std::uint32_t off = 0;
        const char* sym = gba_symbol_lookup(pc, &off);
        if (sym) std::snprintf(symbuf, sizeof(symbuf), " <near %s+0x%X>", sym, off);
        if (self_heal_verbose()) {
            std::fprintf(stderr,
                "runtime_arm: SELF-HEAL dispatch miss for pc=0x%08X%s (%s) - "
                "no generated function; bridging through the interpreter and "
                "recording for a TOML proposal (Stage-1 self-healing; NOT fully "
                "static). %s\n",
                pc, symbuf, thumb ? "thumb" : "arm",
                pc < 0x00004000u
                    ? "Re-run `gba_recompile --bios bios/gba_bios.bin "
                      "--config bios/gba_bios.toml` after merging the proposal."
                    : "Merge the proposal into game.toml and regenerate.");
        } else if (!g_miss_notice_logged) {
            g_miss_notice_logged = true;
            std::fprintf(stderr,
                "self_heal: NOT_STATIC; missing static coverage detected; "
                "interpreter bridge active, recording a TOML proposal. Set "
                "GBARECOMP_SELFHEAL_VERBOSE=1 for per-PC diagnostics.\n");
        }

        const char* trace_on_miss = std::getenv("GBARECOMP_TRACE_ON_DISPATCH_MISS");
        if (trace_on_miss && trace_on_miss[0] != '\0') {
            bool dump = trace_on_miss[0] == '1' && trace_on_miss[1] == '\0';
            if (!dump) {
                const std::uint32_t wanted =
                    static_cast<std::uint32_t>(std::strtoul(trace_on_miss, nullptr, 0));
                dump = wanted == (pc & ~1u);
            }
            if (dump) {
                std::uint32_t depth = 512u;
                if (const char* depth_env = std::getenv("GBARECOMP_TRACE_DUMP_DEPTH")) {
                    const std::uint32_t parsed =
                        static_cast<std::uint32_t>(std::strtoul(depth_env, nullptr, 0));
                    if (parsed != 0u) depth = parsed;
                }
                std::fprintf(stderr,
                             "runtime_trace: dispatch-miss trace for pc=0x%08X\n",
                             pc);
                runtime_trace_dump_recent(depth);
            }
        }
    }
}

}  // namespace

// runtime_dispatch_miss — Stage-1 self-healing interpreter bridge.
//
// Stop-address contract (validated against the codegen direct-call ABI in
// src/armv4t/arm_codegen.cpp): the recompiled caller that reached this miss
// did `runtime_call_push_return(return_pc); runtime_dispatch(target)`. So the
// address control must resume at — when the missed subroutine returns — is the
// top of the call-return stack. We:
//   1. snapshot the call-return stack and capture stop_pc = top frame;
//   2. load g_cpu into the interpreter and point it at target_pc;
//   3. interpret the WHOLE missed call subtree (recompiled callees included)
//      purely, ticking each instruction so IRQs self-deliver via runtime_tick
//      -> runtime_irq into the recompiled BIOS, and routing SWIs via
//      runtime_swi, until the interpreter's PC reaches stop_pc;
//   4. write the interpreter state back into g_cpu and pop exactly the one
//      frame the recompiled callee's `bx lr` would have popped, so the caller
//      resumes as if the subroutine had been a normal recompiled call.
//
// Every interpreted instruction is fingerprinted into the SAME always-on ring
// the generated prologue uses (runtime_insn_fp), so a bridged run diffs
// bit-identically against a non-excluded build.
// Max ARM call-nesting depth reached during the most recent bridge pass. The P6
// sljit gate reads this after its interpreter pass: re-running a healed shard
// recurses one host C-stack frame per nested dispatch, so a function whose call
// nesting exceeds the safe stack headroom is pinned rather than re-run. Tracked
// by the flat interp loop below (which itself costs O(1) host stack), so it is a
// cheap pre-flight of how deep the shard re-run would recurse. Reset at entry.
extern "C" uint32_t g_bridge_max_call_depth = 0;

// LP-005 probe: tick-origin tag consumed by cyc_probe() in runtime_bus_bridge.cpp.
extern "C" const char* g_tick_ctx;

// Set by runtime_irq() in runtime_arm.cpp (>0 while an IRQ handler is on the host
// stack). When an in-handler SWI unwinds and runtime_irq() re-dispatches a mid-
// handler PC that MISSES, the bridge must DRIVE the handler forward (heal back to
// native at the first static entry so the recompiled intr_main can iret) rather
// than stopping at the LR fallback / call-stack-top — otherwise the handler's
// tail (e.g. LeafGreen VBlankIntr's gMain.intrCheck |= VBLANK) is skipped and the
// game's VBlank wait spins forever. Pairs with the call-return floor in
// runtime_irq() (g_call_return_floor): the floor keeps the cancel cascade from
// corrupting mainline frames; this keeps the self-heal bridge from bailing early.
extern "C" uint32_t g_irq_nest_depth;
extern "C" uint32_t g_irq_iret_depth;
extern "C" unsigned long long g_runtime_irq_entries;

// runtime_bridge_interpret — the interpret-the-missed-subtree core, factored out
// of runtime_dispatch_miss so the P6 sljit differential gate can reuse it as its
// "interpreter pass": the kept, correct result a healed shard is validated
// against. Interprets from (entry_pc, entry_thumb) using the SAME stop-address
// contract and per-instruction tick (IRQ self-delivery + SWI routing) as the
// on-miss bridge, mutating g_cpu live. The miss log + heal enqueue belong to the
// dispatch-miss handler (below), not here.
extern "C" int runtime_bridge_interpret(uint32_t entry_pc, bool entry_thumb,
                                        uint32_t forced_stop_pc,
                                        std::uint64_t max_instrs) {
    using gbarecomp::active_bus;
    reject_strict_interpreter(entry_pc,"bridge");

    // Instruction budget: 0 → the default 200M abort-on-runaway (the on-miss
    // bridge); non-zero → a bounded gate pass that returns 0 instead of aborting.
    const std::uint64_t cap = max_instrs != 0u ? max_instrs : kBridgeIterationCap;

    gba::GbaBus* bus = active_bus();
    if (!bus) {
        // No bus bound (e.g. a unit harness that didn't set one up): we
        // cannot bridge. Stay loud — this is not a self-healable state.
        fatal_abort("runtime_arm: bridge interpret for pc=0x%08X with no active "
                     "bus — cannot bridge.\n", entry_pc);
    }

    // ── (1) Stop-address contract ──────────────────────────────────
    const std::uint32_t entry_depth = runtime_call_stack_depth();
    std::uint32_t stop_pc;
    bool top_level = (entry_depth == 0);
    if (forced_stop_pc != 0u) {
        // Caller-supplied stop (the P6 gate passes the entry LR). A function
        // reached by a computed jump has no matching call-return frame, so the
        // stack-top contract below would mis-target and the walk would run away.
        stop_pc = forced_stop_pc & ~1u;
    } else if (!top_level) {
        stop_pc = runtime_call_stack_data()[entry_depth - 1] & ~1u;
    } else {
        // No pending direct-call return — a vector/top-level miss (e.g. an
        // exception-return that dispatched a mid-function resume point, like
        // the GBA BIOS IntrWait/Halt continuation at 0xBD4). There is no
        // reliable return address: LR can equal entry_pc, a stop the routine
        // never reaches, which would interpret the whole program and run away
        // to a garbage PC. Use LR as a fallback stop, but the loop below ALSO
        // heals-to-static: it hands control back the instant execution
        // re-enters a statically-recompiled function. Stay loud + capped.
        stop_pc = g_cpu.R[14] & ~1u;
        // Detailed once-per-PC diagnostics are opt-in; counts remain available
        // in the exit miss report. Mirrors record_and_log_miss.
        const std::size_t known = g_misses.size();
        MissRec& mr = g_misses[entry_pc & ~1u];
        if (g_misses.size() != known) {
            // First sight of this PC without runtime_dispatch_miss (e.g. the
            // force-interpreter dispatch hook): record its mode and persist.
            mr.thumb = entry_thumb;
            gbarecomp::self_heal_persist("running");
        }
        if (!mr.toplevel_logged) {
            mr.toplevel_logged = true;
            if (self_heal_verbose()) std::fprintf(stderr,
                         "runtime_arm: SELF-HEAL bridge entered at top level "
                         "(empty call-return stack) for pc=0x%08X; LR=0x%08X "
                         "(fallback stop) - will heal to the next static entry. "
                         "[logged once/PC; see exit miss-report for counts]\n",
                         entry_pc, stop_pc);
        }
    }
    // IRQ-continuation mode: bridging a dispatch miss while an IRQ handler is in
    // progress (runtime_irq() re-dispatched a mid-handler PC after an in-handler
    // SWI unwound). The normal stop contract (LR fallback / call-stack-top) is
    // invalid here — drive forward and heal to native at the first static entry
    // so the recompiled intr_main reaches its iret. (forced_stop_pc != 0 is the
    // sljit gate's bounded pass — never an IRQ continuation.)
    const bool irq_cont = (g_irq_nest_depth != 0u) && (forced_stop_pc == 0u);

    // 2026-10-09: every dispatch miss logs one line of entry context —
    // misses are rare in steady state, and the wrong-mode/computed-reach
    // family (FFTA 0x0FF8 thumb->ARM, 0x08000494 ARM->thumb) needs the
    // entry mode + LR/SP/CPSR at the miss instant to be classifiable from
    // a run log alone.
    if (self_heal_verbose()) std::fprintf(stderr,
        "runtime_arm: bridge entry pc=0x%08X thumb=%u stop=0x%08X "
        "lr=0x%08X sp=0x%08X cpsr=0x%08X depth=%u top_level=%u\n",
        entry_pc, entry_thumb ? 1u : 0u, stop_pc,
        g_cpu.R[14], g_cpu.R[13], g_cpu.cpsr,
        entry_depth, top_level ? 1u : 0u);
    // The bridge's own interpreted records overwrite the ring within ~1 s
    // (every interpreted instruction records), so the ONLY moment with the
    // pre-miss generated-code context still in the ring is entry.
    // Env-gated: dump the ring here for wrong-mode/computed-reach
    // post-mortems (the FFTA 0x0FF8 / 0x08000494 family).
    {
        const char* fp_entry = std::getenv("GBARECOMP_BRIDGE_ENTRY_FP");
        if (fp_entry != nullptr && *fp_entry != '\0') {
            const std::uint32_t n = runtime_fp_save_file(fp_entry);
            std::fprintf(stderr,
                "runtime_arm: bridge entry — instruction ring dumped to %s "
                "(%u records)\n", fp_entry, n);
        }
    }

    // Snapshot the entry stack so we can restore it exactly (minus the popped
    // frame) regardless of how IRQ/SWI excursions perturb it mid-bridge.
    std::vector<std::uint32_t> entry_stack;
    if (entry_depth > 0) {
        const std::uint32_t* data = runtime_call_stack_data();
        entry_stack.assign(data, data + entry_depth);
    }

    // ── (2) Enter the interpreter at target_pc ─────────────────────
    armv4t::CPUState cpu{};
    gbarecomp::load_arm_cpu_into_interp(g_cpu, cpu);
    cpu.R[15]    = entry_pc;
    cpu.cpsr.t   = entry_thumb;
    cpu.thumb    = entry_thumb;

    // ── (3) Interpret the subtree until control returns to stop_pc ──
    // Call-nesting pre-flight (for the gate's depth bound): a stack of the
    // return addresses of currently-open BL/BLX calls. Push when a call branches,
    // pop when the PC lands back on an open return address. The high-water mark is
    // a conservative estimate of how deep the shard re-run will recurse on the
    // host C stack. Over-counting is safe (pins more); we only pop on an actual
    // branch to avoid a spurious pop under-counting the depth.
    std::vector<std::uint32_t> call_nest;
    g_bridge_max_call_depth = 0;
    std::uint64_t iters = 0;
    std::uint64_t bridged_insns = 0;
    BridgeHistory hist;
    const unsigned long long start_vblanks = g_runtime_vblank_starts;
    const unsigned long long start_cycles  = g_runtime_cycles;
    // Everything a runaway report needs, printed before any abort out of the
    // bridge loop (the cap, an interpreter gap). Also folds this bridge's
    // instructions into the session tally so the abort-time coverage flush
    // (self_heal_persist from the SIGABRT handler) counts them.
    auto report_bridge_state = [&]() {
        g_interp_insns += bridged_insns;
        gba::GbaBus* b = active_bus();
        std::fprintf(stderr,
            "runtime_arm: bridge state for 0x%08X: mode=%s entry_depth=%u "
            "floor=%u irq_nest=%u cpsr=0x%08X halted=%d insns=%llu "
            "vblanks=+%llu cycles=+%llu swis=%llu irqs=%llu\n",
            entry_pc,
            irq_cont ? "irq-continuation" : top_level ? "top-level" : "call",
            entry_depth, runtime_call_stack_floor(), g_irq_nest_depth,
            g_cpu.cpsr, (b && b->io().halted()) ? 1 : 0,
            static_cast<unsigned long long>(bridged_insns),
            g_runtime_vblank_starts - start_vblanks,
            g_runtime_cycles - start_cycles,
            static_cast<unsigned long long>(hist.swis),
            static_cast<unsigned long long>(hist.irqs));
        std::fprintf(stderr, "  last %u bridged control transfers (oldest first):\n",
                     hist.count);
        const std::uint32_t first =
            (hist.write + kBridgeXferRing - hist.count) % kBridgeXferRing;
        for (std::uint32_t i = 0; i < hist.count; ++i) {
            const BridgeXfer& x = hist.ring[(first + i) % kBridgeXferRing];
            std::fprintf(stderr, "    #%llu %c 0x%08X -> 0x%08X\n",
                         static_cast<unsigned long long>(x.insn), x.kind,
                         x.from, x.to);
        }
        RuntimeIrqLogEntry irq_tail[8];
        const std::uint32_t n_irq = runtime_irq_log_copy_recent(irq_tail, 8u);
        std::fprintf(stderr, "  last %u IRQ vectors:\n", n_irq);
        for (std::uint32_t i = 0; i < n_irq; ++i) {
            std::fprintf(stderr,
                "    cyc=%llu src=0x%04X ret=0x%08X cpsr=0x%08X from_halt=%u\n",
                irq_tail[i].cycles, irq_tail[i].src, irq_tail[i].ret,
                irq_tail[i].cpsr, irq_tail[i].from_halt);
        }
    };
    // A subtree may return PAST its own frame: a shared epilogue reached by BL
    // (`add sp; pop {..}; pop {r0}; bx r0`) pops the caller's frame and returns
    // to the grandparent. Native code handles that in
    // runtime_call_should_return (match any open frame above the IRQ floor,
    // trim the stack to it, cascade the host frames). Mirror it here, or the
    // bridge never sees its stop_pc and interprets the whole game loop.
    const std::uint32_t entry_floor = runtime_call_stack_floor();
    std::uint32_t unwound_depth = UINT32_MAX;
    for (;;) {
        // Sync interp -> g_cpu (pre-execution state) so the fingerprint ring,
        // the BIOS-read gate, and any IRQ/SWI excursion all see exactly what
        // the generated per-instruction prologue would have set.
        gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
        const std::uint32_t pc = cpu.R[15];
        const bool was_thumb = cpu.thumb;
        const std::uint32_t old_mode = cpu.cpsr.mode;
        g_cpu.R[15] = pc;  // store_interp already set this; explicit for clarity
        // The bridge has no generated prologue, so it owns the entry decision.
        // Do this before fetch/fingerprint/timing. A handled callback authored
        // g_cpu's return state and replaces the entire bridged subtree.
        if (gba_mod_function_entry(pc, was_thumb ? 1 : 0, &g_cpu)) {
            g_interp_insns += bridged_insns;
            bus->set_bios_access_enabled(g_cpu.R[15] < 0x00004000u);
            if (!top_level && !irq_cont) {
                runtime_call_stack_restore(entry_stack.data(),
                                           entry_depth - 1);
            }
            return 1;
        }
        bus->set_bios_access_enabled(pc < 0x00004000u);
        if (g_runtime_insn_trace) runtime_insn_fp();

        // Fetch + decode at the current PC.
        armv4t::Instr insn{};
        if (cpu.thumb) {
            insn = armv4t::ThumbDecoder::decode(bus->read16(pc), pc);
        } else {
            insn = armv4t::ArmDecoder::decode(bus->read32(pc), pc);
        }

        std::uint32_t cyc = 1;
        armv4t::Interpreter::Result r =
            armv4t::Interpreter::step(cpu, *bus, insn, &cyc);
        ++bridged_insns;

        if (r == armv4t::Interpreter::Result::NotImplemented ||
            r == armv4t::Interpreter::Result::Undefined) {
            // A genuine interpreter gap inside the bridged subtree. The
            // interpreter is the reference model; if IT can't execute this,
            // self-healing has nothing to fall back to. Stay loud (this is the
            // interpreter's own NotImplemented gate — PRINCIPLES.md "Genuine
            // interpreter gaps still abort loudly").
            gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
            report_bridge_state();
            runtime_trace_dump_recent(96);
            fatal_abort("runtime_arm: SELF-HEAL bridge hit interpreter %s at "
                "pc=0x%08X while bridging dispatch miss 0x%08X. The reference "
                "interpreter cannot execute this op; add its lowering in "
                "src/armv4t/interpreter.cpp.\n",
                r == armv4t::Interpreter::Result::Undefined ? "Undefined"
                                                            : "NotImplemented",
                pc, entry_pc);
        }

        if (r == armv4t::Interpreter::Result::Swi) {
            // Route the SWI through the recompiled BIOS exactly as generated
            // SWI codegen does: set the return address, then runtime_swi
            // (which masks IRQs, ticks the SWI's 3 cycles, and dispatches to
            // the recompiled BIOS SWI vector). Do NOT use the interpreter's
            // enter_swi, and do NOT additionally tick here.
            const std::uint32_t next_pc = pc + (cpu.thumb ? 2u : 4u);
            gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
            g_cpu.R[15] = next_pc;
            runtime_swi(insn.swi_imm);
            ++hist.swis;
            hist.note('S', pc, g_cpu.R[15], bridged_insns);
            gbarecomp::load_arm_cpu_into_interp(g_cpu, cpu);
        } else {
            // Normal / Branched / ExceptionReturn: tick the instruction's
            // cost. runtime_tick
            // self-delivers any pending IRQ via runtime_irq into the
            // recompiled BIOS (mutating g_cpu), so sync around it.
            gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
            if (r == armv4t::Interpreter::Result::ExceptionReturn) {
                runtime_note_interpreted_exception_return(old_mode);
            }
            const unsigned long long irqs_before = g_runtime_irq_entries;
            g_tick_ctx = "bridge"; runtime_tick(cyc); g_tick_ctx = "gen";
            if (g_runtime_irq_entries != irqs_before) {
                hist.irqs += g_runtime_irq_entries - irqs_before;
                hist.note('I', pc, g_cpu.R[15], bridged_insns);
            }
            gbarecomp::load_arm_cpu_into_interp(g_cpu, cpu);
        }

        // Call-nesting pre-flight update (see the call_nest declaration above).
        {
            const std::uint32_t newpc  = cpu.R[15] & ~1u;
            const std::uint32_t seqpc  = (pc + (was_thumb ? 2u : 4u)) & ~1u;
            const bool branched = (newpc != seqpc);
            // Pop returns: an actual branch landing on an open call's return addr.
            if (branched)
                while (!call_nest.empty() && newpc == (call_nest.back() & ~1u))
                    call_nest.pop_back();
            // Push calls: BL/BL_suffix(THUMB)/BLX that actually transferred.
            const bool is_call = branched &&
                (insn.op == armv4t::IrOp::BL ||
                 insn.op == armv4t::IrOp::BL_suffix ||
                 insn.op == armv4t::IrOp::BLX_reg);
            if (branched && r != armv4t::Interpreter::Result::Swi)
                hist.note(is_call ? 'C' : 'B', pc, newpc, bridged_insns);
            if (is_call) {
                call_nest.push_back(cpu.R[14]);  // the return address the call set
                if (call_nest.size() > g_bridge_max_call_depth)
                    g_bridge_max_call_depth =
                        static_cast<std::uint32_t>(call_nest.size());
            }
        }

        if (!irq_cont && (cpu.R[15] & ~1u) == stop_pc) break;

        // Return into an outer frame (see entry_floor above). Only a transfer
        // that is neither a call nor the return of a call opened inside this
        // subtree can be such a return.
        if (!irq_cont && !top_level && forced_stop_pc == 0u && entry_depth >= 2u) {
            const std::uint32_t newpc = cpu.R[15] & ~1u;
            const std::uint32_t seqpc = (pc + (was_thumb ? 2u : 4u)) & ~1u;
            const bool is_call = insn.op == armv4t::IrOp::BL ||
                                 insn.op == armv4t::IrOp::BL_suffix ||
                                 insn.op == armv4t::IrOp::BLX_reg;
            const bool inner_return =
                std::find_if(call_nest.begin(), call_nest.end(),
                             [&](std::uint32_t r) { return (r & ~1u) == newpc; }) !=
                call_nest.end();
            if (newpc != seqpc && !is_call && !inner_return) {
                for (std::uint32_t slot = entry_depth - 1u; slot-- > entry_floor;) {
                    if ((entry_stack[slot] & ~1u) == newpc) {
                        unwound_depth = slot;
                        break;
                    }
                }
                if (unwound_depth != UINT32_MAX) {
                    if (self_heal_verbose())
                        std::fprintf(stderr,
                            "runtime_arm: SELF-HEAL bridge for 0x%08X returned past "
                            "its frame from pc=0x%08X to 0x%08X (outer frame %u of "
                            "%u, stop_pc=0x%08X)\n",
                            entry_pc, pc, newpc, unwound_depth, entry_depth, stop_pc);
                    break;
                }
            }
        }
        // An IRQ continuation ends at its own iret. runtime_irq() was entered
        // from the interrupted code's runtime_tick and returns into it, so that
        // code resumes the interrupted instruction natively. Interpreting past
        // the iret would execute those instructions a second time when it does.
        // Heal-to-static below does not catch this when the interrupted code is
        // the BIOS SWI handler: the BIOS table only lists function entries, so
        // the bridge ran on from 0x164 through `push {r2, lr}` and `bx r12`,
        // and the native handler then pushed again (System SP off by 8, LR
        // 0x170 as the caller's LR: a later return lands in ARM state inside
        // Thumb code, or at the reset vector).
        // (A resumable context has no native frame waiting: runtime_irq()
        // returned at once and the outer dispatcher resumes by PC.)
        if (irq_cont && r == armv4t::Interpreter::Result::ExceptionReturn &&
            old_mode == 0x12u && g_irq_iret_depth == g_irq_nest_depth &&
            !gbarecomp::runtime_has_resumable_context()) {
            break;
        }

        // Heal-to-static: for a top-level miss (no reliable return address),
        // the moment the bridged subtree branches/returns back into a
        // statically-recompiled function, stop interpreting and let the main
        // dispatch loop resume native execution there. g_cpu.R[15] is already
        // synced (store_interp_into_arm_cpu above), so returning hands the PC
        // straight to runtime_dispatch. Without this, a degenerate stop_pc
        // (LR == entry_pc) makes the bridge interpret the whole program and
        // eventually run away to a garbage PC (FireRed BIOS IntrWait).
        // Heal to static for an IRQ continuation too (regardless of top_level):
        // the moment execution re-enters a recompiled function, hand it back to
        // native so the recompiled intr_main can run its iret (which sets
        // g_irq_iret_depth via runtime_exception_return) and terminate
        // runtime_irq()'s drive loop.
        if ((irq_cont || top_level) && (cpu.R[15] & ~1u) != entry_pc &&
            runtime_has_static_entry(cpu.R[15], cpu.thumb ? 1 : 0)) {
            break;
        }

        if (++iters > cap) {
            if (max_instrs != 0u) {
                // Gate (bounded) mode: the validation's interp pass didn't reach
                // its stop within the budget — almost always a wrong stop (a
                // function reached via a computed jump whose LR points far up the
                // call chain). Don't abort; return 0 so the gate restores the
                // pre-call state and falls back to the normal dispatch path.
                gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
                return 0;
            }
            gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
            {
                const char* fp_dump = std::getenv("GBARECOMP_BRIDGE_ABORT_FP");
                if (fp_dump != nullptr && *fp_dump != '\0') {
                    const std::uint32_t n = runtime_fp_save_file(fp_dump);
                    std::fprintf(stderr,
                        "runtime_arm: bridge runaway — instruction ring "
                        "dumped to %s (%u records)\n", fp_dump, n);
                }
            }
            runtime_trace_dump_recent(96);
            report_bridge_state();
            fatal_abort("runtime_arm: SELF-HEAL bridge for 0x%08X exceeded %llu "
                "instructions without returning to stop_pc=0x%08X (current "
                "pc=0x%08X). Aborting rather than spinning silently.\n",
                entry_pc,
                static_cast<unsigned long long>(kBridgeIterationCap),
                stop_pc, cpu.R[15]);
        }
    }

    g_interp_insns += bridged_insns;

    // ── (4) Write back + pop the returned frame ────────────────────
    gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);  // g_cpu.R[15] == stop_pc
    bus->set_bios_access_enabled(g_cpu.R[15] < 0x00004000u);
    // An IRQ continuation that healed to static is not a subroutine return —
    // runtime_irq()'s loop re-dispatches the static entry natively — so do not
    // pop a call-return frame here.
    if (unwound_depth != UINT32_MAX) {
        // Returned into an outer frame: drop that frame and every frame above
        // it, exactly as runtime_call_should_return does natively. The
        // recompiled BL site sees R15 != its return address and cascades the
        // host frames up to the frame that owns this PC.
        runtime_call_stack_restore(entry_stack.data(), unwound_depth);
    } else if (!top_level && !irq_cont) {
        // Restore the entry stack minus exactly the one frame the missed
        // subroutine's return idiom (`bx lr` / `pop {pc}`) would have popped
        // via runtime_call_should_return.
        runtime_call_stack_restore(entry_stack.data(), entry_depth - 1);
    }
    // Control returns to the recompiled caller's BL site, which checks
    // g_cpu.R[15] == its pushed return address (== stop_pc) and continues.
    return 1;
}

// ── Whole-program force-interpreter backend (GBA_COSIM / GBARECOMP_FORCE_INTERP) ──
// The recomp-vs-interp co-simulation's "interp" backend (COSIM_ORACLE.md §1). Set
// from env at startup (runtime.cpp); when nonzero, the main loop calls
// runtime_force_interp_step() once per guest instruction INSTEAD of dispatching a
// generated function. Each call fetches/decodes/steps ONE instruction through the
// reference interpreter and advances the shared machine through the SAME
// runtime_tick (master clock + device catch-up + IRQ self-delivery into the
// recompiled BIOS) and runtime_swi (recompiled BIOS SWI) the generated backend
// uses. So the two co-sim backends share the ENTIRE device / IRQ / BIOS /
// master-clock path and differ ONLY in how a main-thread guest instruction is
// executed — isolating recompiler codegen correctness. This is the proven
// self-heal bridge body (runtime_bridge_interpret) minus the subtree stop/heal/
// call-nest return contract: there is no native frame to return to, and guest
// branches are handled inside the interpreter, so runtime_dispatch is never
// called from here.
//
// v1 LIMITATION (documented, closeable later): SWI handlers route through
// runtime_swi and IRQ handlers through runtime_tick -> runtime_irq, both of which
// run the RECOMPILED BIOS (and any game IRQ callback the BIOS dispatches runs
// generated). So BIOS + IRQ-handler code executes recompiled on BOTH co-sim sides
// and is NOT compared. Acceptable for v1 (BIOS is gate-validated flawless) and it
// keeps device/IRQ timing byte-identical across backends. Closing it (force-interp
// the dispatch inside runtime_irq) is a v2 item.
extern "C" int g_force_interp = 0;

// The recomp routes EVERY guest data access through these bridge accessors
// (runtime_bus_bridge.cpp), which do runtime_mmio_catch_up() on IO addresses —
// materializing lazily-lagged device state MID-instruction — plus the idle-disturb
// epoch bump and unmapped-read trace. The interpreter's raw GbaBus accessors skip
// all of that, so a timed sound-FIFO DMA cycle-steal lands at a different
// instruction boundary between the two backends (a benign ±N transient that nets to
// zero, but it flags the cosim). Routing the force-interp interpreter's DATA
// accesses through the SAME bridge makes the two memory paths bit-identical.
extern "C" uint8_t  bus_read_u8 (uint32_t);
extern "C" uint16_t bus_read_u16(uint32_t);
extern "C" uint32_t bus_read_u32(uint32_t);
extern "C" void     bus_write_u8 (uint32_t, uint8_t);
extern "C" void     bus_write_u16(uint32_t, uint16_t);
extern "C" void     bus_write_u32(uint32_t, uint32_t);

namespace {
// armv4t::Bus adapter whose data accesses forward to the runtime bridge (identical
// to the recomp path). access_cycles forwards to the real bus (the bridge's
// runtime_mem_cycles does the same), so cycle COST is unchanged — only the
// device-materialization timing is now matched. NOT used for the instruction FETCH
// (code fetches don't route through the bridge in the recomp either).
struct ForceInterpBus : armv4t::Bus {
    gba::GbaBus* raw;
    explicit ForceInterpBus(gba::GbaBus* b) : raw(b) {}
    uint8_t  read8 (uint32_t a) override { return bus_read_u8(a); }
    uint16_t read16(uint32_t a) override { return bus_read_u16(a); }
    uint32_t read32(uint32_t a) override { return bus_read_u32(a); }
    void write8 (uint32_t a, uint8_t  v) override { bus_write_u8(a, v); }
    void write16(uint32_t a, uint16_t v) override { bus_write_u16(a, v); }
    void write32(uint32_t a, uint32_t v) override { bus_write_u32(a, v); }
    uint32_t access_cycles(uint32_t a, uint8_t w, bool s) const override {
        return raw->access_cycles(a, w, s);
    }
    // Fetch waits and the prefetch buffer are bus timing state, not data
    // accesses: forward to the real bus exactly like access_cycles.
    uint32_t code_wait(uint32_t pc, bool t, bool s) const override {
        return raw->code_wait(pc, t, s);
    }
    int32_t prefetch_stall(int32_t w, uint32_t pc, bool t) override {
        return raw->prefetch_stall(w, pc, t);
    }
};
}  // namespace

extern "C" void runtime_force_interp_step(void) {
    using gbarecomp::active_bus;
    gba::GbaBus* bus = active_bus();
    if (!bus) return;

    // Whole-program / forced interpreter execution has no generated function
    // prologue. Check the registry once at the current instruction boundary;
    // non-matching entries are inert and a handled callback owns g_cpu's next
    // PC, exactly as the static and healed prologues do.
    if (gba_mod_function_entry(g_cpu.R[15],
                               (g_cpu.cpsr & CPSR_T_BIT) != 0 ? 1 : 0,
                               &g_cpu)) {
        return;
    }

    // Per-instruction prologue, matching the generated-code prologue exactly
    // (arm_codegen.cpp: "if (runtime_should_yield()) return;"). runtime_should_yield
    // ALSO latches the BIOS open-bus prefetch (runtime_bus_bridge.cpp) while PC is in
    // the BIOS, so the interp backend maintains the SAME bios_prefetch_ / open-bus
    // state the recomp does — without this the co-sim's prefetch sub-hash split every
    // BIOS instruction. On a yield, return without executing (step_once re-enters
    // next iteration), exactly as the generated function returns to the runner.
    const bool should_yield = [] {
        struct ActiveStep {
            int previous = g_runtime_force_interp_step_active;
            ActiveStep() { g_runtime_force_interp_step_active = 1; }
            ~ActiveStep() { g_runtime_force_interp_step_active = previous; }
        } active;
        return runtime_should_yield();
    }();
    if (should_yield) return;

    reject_strict_interpreter(g_cpu.R[15],"forced");

    armv4t::CPUState cpu{};
    gbarecomp::load_arm_cpu_into_interp(g_cpu, cpu);
    const std::uint32_t pc = cpu.R[15];
    const std::uint32_t old_mode = cpu.cpsr.mode;
    bus->set_bios_access_enabled(pc < 0x00004000u);
    if (g_runtime_insn_trace) runtime_insn_fp();

    armv4t::Instr insn{};
    if (cpu.thumb) {
        insn = armv4t::ThumbDecoder::decode(bus->read16(pc), pc);
    } else {
        insn = armv4t::ArmDecoder::decode(bus->read32(pc), pc);
    }

    // Data accesses route through the runtime bridge (device catch-up matched to
    // the recomp); the instruction fetch above stayed on the raw bus, as in the
    // recomp (generated code does not re-fetch its own opcode via the bridge).
    ForceInterpBus fib(bus);
    std::uint32_t cyc = 1;
    const armv4t::Interpreter::Result r =
        armv4t::Interpreter::step(cpu, fib, insn, &cyc);

    if (r == armv4t::Interpreter::Result::NotImplemented ||
        r == armv4t::Interpreter::Result::Undefined) {
        // A genuine interpreter gap. The interpreter is the reference model here;
        // stay loud (PRINCIPLES.md "Genuine interpreter gaps still abort loudly").
        gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
        fatal_abort("runtime_arm: FORCE-INTERP hit interpreter %s at pc=0x%08X. The "
            "reference interpreter cannot execute this op; add its lowering in "
            "src/armv4t/interpreter.cpp.\n",
            r == armv4t::Interpreter::Result::Undefined ? "Undefined"
                                                        : "NotImplemented",
            pc);
    }

    ++g_interp_insns;
    if (r == armv4t::Interpreter::Result::Swi) {
        // Route the SWI through the recompiled BIOS exactly as generated SWI
        // codegen (and the self-heal bridge) does: set the return address, then
        // runtime_swi (masks IRQs, ticks the SWI's cycles, dispatches the
        // recompiled BIOS SWI vector). Do NOT use the interpreter's enter_swi,
        // and do NOT additionally tick here.
        const std::uint32_t next_pc = pc + (cpu.thumb ? 2u : 4u);
        gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
        g_cpu.R[15] = next_pc;
        runtime_swi(insn.swi_imm);
    } else {
        // Normal / Branched / ExceptionReturn: tick the instruction's cost.
        // runtime_tick
        // self-delivers any pending IRQ via runtime_irq into the recompiled BIOS.
        gbarecomp::store_interp_into_arm_cpu(cpu, g_cpu);
        if (r == armv4t::Interpreter::Result::ExceptionReturn) {
            runtime_note_interpreted_exception_return(old_mode);
        }
        g_tick_ctx = "finterp"; runtime_tick(cyc); g_tick_ctx = "gen";
    }
    bus->set_bios_access_enabled(g_cpu.R[15] < 0x00004000u);

    // Post-HALT open-bus prefetch latch — faithfulness parity with the recomp.
    // The recomp's generated code is a contiguous block stream: after the
    // instruction that writes HALTCNT, control falls through to the NEXT block's
    // prologue, which latches the BIOS prefetch for the post-halt PC and only THEN
    // yields on `halted`. The force-interp path instead returns to step_once, whose
    // halt branch intercepts before the next instruction — so that final latch is
    // missed and the open-bus value freezes one instruction early (cosim LP-004:
    // recomp latched prefetch_word(0x348)=BIOS[0x350]=PC+8, the correct ARM fetch;
    // force-interp froze at prefetch_word(0x344)=PC+4). Re-latch here for the new
    // PC when we just halted, matching the recomp's fall-through prologue. (Only
    // the HALT path needs this: a VBlank-spin yield goes through the
    // runtime_should_yield() call at the TOP of this function, which already
    // latches; HALT is checked in step_once before this function is entered.)
    if (bus->io().halted() && g_cpu.R[15] < 0x00004000u) {
        bus->latch_bios_prefetch(g_cpu.R[15], (g_cpu.cpsr & CPSR_T_BIT) != 0);
    }
}

// runtime_dispatch_miss — Stage-1 self-healing entry: log the miss, enqueue a
// Stage-2 heal (so the NEXT hit dispatches native), then bridge through the
// interpreter via runtime_bridge_interpret. See that function's note above.
extern "C" void runtime_dispatch_miss(uint32_t target_pc) {
    const std::uint32_t entry_pc = target_pc & ~1u;
    const bool entry_thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0;
    if (entry_pc < 0x00004000u) {
        if (const auto* bus = gbarecomp::active_bus(); bus && bus->native_bios()) {
            fatal_abort("runtime_arm: native BIOS service is missing at 0x%08X (%s).\n",
                        entry_pc, entry_thumb ? "Thumb" : "ARM");
        }
    }
    static bool miss_ewram_captured = false;
    static bool miss_iwram_captured = false;
    if (!miss_ewram_captured &&
        entry_pc >= 0x02000000u && entry_pc < 0x02040000u) {
        if (const char* path = std::getenv("GBARECOMP_MISS_EWRAM_DUMP")) {
            if (gba::GbaBus* bus = gbarecomp::active_bus()) {
                if (std::FILE* f = std::fopen(path, "wb")) {
                    std::fwrite(bus->ewram_ptr(), 1, 256 * 1024, f);
                    std::fclose(f);
                    miss_ewram_captured = true;
                    std::fprintf(stderr,
                        "runtime_arm: captured live EWRAM at RAM dispatch miss "
                        "pc=0x%08X path=\"%s\"\n", entry_pc, path);
                }
            }
        }
    }
    if (!miss_iwram_captured &&
        entry_pc >= 0x03000000u && entry_pc < 0x03008000u) {
        if (const char* path = std::getenv("GBARECOMP_MISS_IWRAM_DUMP")) {
            if (gba::GbaBus* bus = gbarecomp::active_bus()) {
                if (std::FILE* f = std::fopen(path, "wb")) {
                    std::fwrite(bus->iwram_ptr(), 1, 32 * 1024, f);
                    std::fclose(f);
                    miss_iwram_captured = true;
                    std::fprintf(stderr,
                        "runtime_arm: captured live IWRAM at RAM dispatch miss "
                        "pc=0x%08X path=\"%s\"\n", entry_pc, path);
                }
            }
        }
    }
    const bool strict_static = GBARECOMP_QA_STOP != 0;
    if (strict_static) {
        fatal_abort("runtime_arm: STRICT_STATIC dispatch miss for pc=0x%08X (%s) — "
            "interpreter and overlay fallback are disabled. Add reviewed "
            "static discovery/code-copy metadata and regenerate.\n",
            entry_pc, entry_thumb ? "thumb" : "arm");
    }
    record_and_log_miss(entry_pc, entry_thumb);
    if (gbarecomp::overlay_request_compile(entry_pc, entry_thumb) &&
        overlay_try_dispatch(entry_pc, entry_thumb ? 1 : 0)) {
        return;
    }
    runtime_bridge_interpret(entry_pc, entry_thumb, /*forced_stop_pc=*/0u,
                             /*max_instrs=*/0u);
}

extern "C" void runtime_unimplemented_op(const char* op_name,
                                          uint32_t pc) {
    fatal_abort("runtime_arm: unimplemented op %s at pc=0x%08X "
                 "(a CODEGEN gap, not a dispatch miss — NOT self-healed). "
                 "Add the lowering in src/armv4t/arm_codegen.cpp.\n",
                 op_name ? op_name : "(null)", pc);
}

// overlay_loader.cpp — see overlay_loader.h.

#include "overlay_loader.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "overlay_abi.h"
#include "overlay_compile.h"      // overlay_compile_one, HealBackend, heal_backend_name
#include "runtime_arm.h"          // g_cpu, g_runtime_*, every runtime/bus/arm fn
#include "runtime_bus_bridge.h"   // active_bus
#include "../gba/gba_bus.h"       // rom_ptr / rom_size
#include "../gba/gba_bios.h"      // GbaBios snapshot

#ifndef GBARECOMP_SELFHEAL_RECOMPILE_DEFAULT
#  define GBARECOMP_SELFHEAL_RECOMPILE_DEFAULT 1
#endif

namespace fs = std::filesystem;

namespace gbarecomp {

namespace {

// ── Key: (pc & ~1) << 1 | thumb ────────────────────────────────────
inline uint64_t heal_key(uint32_t pc, bool thumb) {
    return (static_cast<uint64_t>(pc & ~1u) << 1) | (thumb ? 1u : 0u);
}

// ── Healed native function (game-thread-only) ──────────────────────
struct HealedEntry {
    uint32_t addr  = 0;
    bool     thumb = false;
    void   (*fn)(void) = nullptr;
    void*    module = nullptr;   // HMODULE of the loaded shard DLL
    uint32_t crc = 0;
    uint32_t end = 0;
    uint64_t native_calls = 0;
};

// ── Worker → game-thread result ────────────────────────────────────
struct ReadyEntry {
    uint64_t key = 0;
    bool     ok = false;
    OverlayCompiled c;
};

// ── Host arch token for the cache namespace ────────────────────────
// Keeps a Windows-x64 gcc DLL and a future Linux-arm64 tcc DLL for the same
// function in separate subdirs so a stale-arch artifact never wins.
const char* overlay_arch_abi() {
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64))
    return "windows-x64";
#elif defined(_WIN32)
    return "windows-x86";
#elif defined(__APPLE__) && defined(__aarch64__)
    return "macos-arm64";
#elif defined(__APPLE__)
    return "macos-x64";
#elif defined(__aarch64__)
    return "linux-arm64";
#else
    return "linux-x64";
#endif
}

// ── State ──────────────────────────────────────────────────────────
bool                     s_active = false;       // feature on AND inited
bool                     s_ever_active = false;   // ever inited this session (sticky)
std::string              s_cache_base;            // cache_root/<image_sha1>
std::string              s_active_cache_dir;      // base/<backend>/<arch> (worker writes here)
HealBackend              s_backend = HealBackend::Gcc;  // resolved producer
std::vector<uint8_t>     s_bios_bytes;            // 16 KB BIOS snapshot (base 0)
GbaOverlayCallbacks      g_callbacks{};

bool self_heal_verbose() {
    const char* value = std::getenv("GBARECOMP_SELFHEAL_VERBOSE");
    return value && value[0] != '\0' && value[0] != '0';
}

bool ram_overlay_heal_enabled() {
    const char* value = std::getenv("GBARECOMP_RAM_OVERLAY_HEAL");
    return !value || (value[0] != '\0' && value[0] != '0');
}

bool sync_overlay_heal_enabled() {
    const char* value = std::getenv("GBARECOMP_SYNC_OVERLAY_HEAL");
    return !value || (value[0] != '\0' && value[0] != '0');
}

// Game-thread-only:
std::unordered_map<uint64_t, HealedEntry> g_healed;
std::unordered_set<uint64_t>              s_inflight;
std::unordered_set<uint64_t>              s_failed;
uint64_t                                  s_native_calls_total = 0;

// Cross-thread work/ready queues:
std::mutex                  s_work_mtx;
std::condition_variable     s_work_cv;
std::deque<OverlayWorkItem> s_work;
std::thread                 s_worker;
std::atomic<bool>           s_stop{false};

std::mutex                  s_ready_mtx;
std::deque<ReadyEntry>      s_ready;
std::atomic<int>            s_ready_pending{0};

// Diagnostic replay adoption (see overlay_loader.h). Game-thread-only.
OverlayAdoptionMode                          s_adoption = OverlayAdoptionMode::Immediate;
std::unordered_map<uint64_t, OverlayCompiled> s_parked_results;  // Boundary
std::unordered_map<uint64_t, HealedEntry>     s_pool;            // Replay

// The cache subdir a given backend writes to / is scanned from:
//   recomp_cache/<image_sha1>/<gcc|tcc>/<os-arch>/<pc>_<crc>_<a|t>.dll
std::string cache_dir_for(HealBackend b) {
    const std::string abi_dir =
        "abi" + std::to_string(static_cast<unsigned>(GBA_OVERLAY_ABI_VERSION)) +
        "-ram3";
    return (fs::path(s_cache_base) / heal_backend_name(b) / overlay_arch_abi() /
            abi_dir)
        .string();
}

// ── Toolchain probe: is a real g++/gcc reachable on PATH? ───────────
// Determines the `auto` backend: a dev/production box (gcc present) produces
// optimized gcc DLLs; a toolchain-less player box falls back to bundled tcc.
bool gcc_toolchain_available() {
    static int s_cached = -1;
    if (s_cached >= 0) return s_cached != 0;
    int found = 0;
    if (const char* path = std::getenv("PATH"); path && *path) {
#ifdef _WIN32
        const char sep = ';';
        static const char* exes[] = {"g++.exe", "gcc.exe", "cc.exe", "clang.exe"};
#else
        const char sep = ':';
        static const char* exes[] = {"g++", "gcc", "cc", "clang"};
#endif
        const char* p = path;
        while (*p && !found) {
            const char* e = std::strchr(p, sep);
            std::size_t dlen = e ? static_cast<std::size_t>(e - p) : std::strlen(p);
            if (dlen > 0 && dlen < 480) {
                for (const char* exe : exes) {
                    char cand[512];
                    std::snprintf(cand, sizeof(cand), "%.*s/%s",
                                  static_cast<int>(dlen), p, exe);
                    if (std::FILE* f = std::fopen(cand, "rb")) {
                        std::fclose(f);
                        found = 1;
                        break;
                    }
                }
            }
            if (!e) break;
            p = e + 1;
        }
    }
    s_cached = found;
    return found != 0;
}

// Resolve the production heal backend: GBARECOMP_HEAL_BACKEND = gcc | tcc |
// auto (default auto). `auto` prefers the release-bundled tcc when present so a
// player's stale/partial MinGW install cannot hijack self-heal through PATH.
// Dev trees without a bundled tcc keep preferring gcc when a real toolchain is
// reachable, else fall back to tcc on PATH.
HealBackend resolve_backend() {
    const char* be = std::getenv("GBARECOMP_HEAL_BACKEND");
    if (be && be[0]) {
        if (std::strcmp(be, "gcc") == 0) return HealBackend::Gcc;
        if (std::strcmp(be, "tcc") == 0) return HealBackend::Tcc;
        // auto-no-gcc: pretend this is a toolchain-less player box even though
        // gcc is present — force tcc + the bundled include (heal_simulate_shipped
        // in overlay_compile.cpp). Mirrors psxrecomp's OVERLAY_BACKEND_AUTO_NO_GCC.
        if (std::strcmp(be, "auto-no-gcc") == 0) return HealBackend::Tcc;
        // anything else (incl. "auto") → auto-resolve below
    }
    if (overlay_bundled_tcc_available()) return HealBackend::Tcc;
    return gcc_toolchain_available() ? HealBackend::Gcc : HealBackend::Tcc;
}

// ── Region resolution: the immutable code image a PC lives in ──────
bool region_bytes(uint32_t pc, const uint8_t** bytes, std::size_t* size,
                  uint32_t* base) {
    if (pc < 0x00004000u) {
        if (s_bios_bytes.empty()) return false;
        *bytes = s_bios_bytes.data();
        *size  = s_bios_bytes.size();
        *base  = 0u;
        return true;
    }
    gba::GbaBus* bus = active_bus();
    if (!bus || !bus->rom_ptr() || bus->rom_size() == 0) return false;
    const uint32_t rom_base = 0x08000000u;
    const uint64_t rom_end =
        static_cast<uint64_t>(rom_base) + static_cast<uint64_t>(bus->rom_size());
    if (pc < rom_base || static_cast<uint64_t>(pc) >= rom_end) return false;
    *bytes = bus->rom_ptr();
    *size  = bus->rom_size();
    *base  = rom_base;
    return true;
}

bool snapshot_ram_region(uint32_t pc, OverlayWorkItem* w) {
    if (!ram_overlay_heal_enabled() || !w) return false;
    gba::GbaBus* bus = active_bus();
    if (!bus) return false;

    const uint8_t* src = nullptr;
    std::size_t size = 0;
    uint32_t base = 0;
    if (pc >= 0x02000000u && pc < 0x02040000u) {
        src = bus->ewram_ptr();
        size = 256u * 1024u;
        base = 0x02000000u;
    } else if (pc >= 0x03000000u && pc < 0x03008000u) {
        src = bus->iwram_ptr();
        size = 32u * 1024u;
        base = 0x03000000u;
    } else {
        return false;
    }

    w->bytes = nullptr;
    w->size = size;
    w->base = base;
    w->owned_bytes.assign(src, src + size);
    return true;
}

void install_healed(uint64_t key, const OverlayCompiled& c) {
    HealedEntry h;
    h.addr = c.pc;
    h.thumb = c.thumb;
    h.fn = c.fn;
    h.module = c.module;
    h.crc = c.crc;
    h.end = c.end;
    g_healed[key] = h;
}

// ── DLL callback table ─────────────────────────────────────────────
// runtime_should_yield returns bool (C++); the ABI field is int. Adapt rather
// than reinterpret_cast a differing return type.
int ovl_should_yield(void) { return runtime_should_yield() ? 1 : 0; }

void fill_callbacks() {
    g_callbacks.abi_version = GBA_OVERLAY_ABI_VERSION;

    g_callbacks.cpu                = &g_cpu;
    g_callbacks.runtime_insn_trace = &g_runtime_insn_trace;
    g_callbacks.runtime_compiled_guest_instructions = &g_runtime_compiled_guest_instructions;
    g_callbacks.runtime_instruction_run_should_yield = runtime_instruction_run_should_yield;
    g_callbacks.runtime_instruction_run_block_boundary = runtime_instruction_run_block_boundary;
    g_callbacks.runtime_instruction_run_tick = runtime_instruction_run_tick;
    g_callbacks.runtime_trace_enabled = &g_runtime_trace_enabled;
    g_callbacks.runtime_cycles     = &g_runtime_cycles;
    g_callbacks.runtime_break_pc   = &g_runtime_break_pc;
    g_callbacks.runtime_resume_pc  = &g_runtime_resume_pc;
    g_callbacks.runtime_native_ram_base = &g_runtime_native_ram_base;
    g_callbacks.runtime_fn_entry_hook = &g_runtime_fn_entry_hook;
    g_callbacks.gba_mod_function_entry = gba_mod_function_entry;

    g_callbacks.bus_read_u32  = bus_read_u32;
    g_callbacks.bus_read_u16  = bus_read_u16;
    g_callbacks.bus_read_u8   = bus_read_u8;
    g_callbacks.bus_write_u32 = bus_write_u32;
    g_callbacks.bus_write_u16 = bus_write_u16;
    g_callbacks.bus_write_u8  = bus_write_u8;

    g_callbacks.arm_cond_passes   = arm_cond_passes;
    g_callbacks.arm_shift_lsl     = arm_shift_lsl;
    g_callbacks.arm_shift_lsr     = arm_shift_lsr;
    g_callbacks.arm_shift_asr     = arm_shift_asr;
    g_callbacks.arm_shift_ror     = arm_shift_ror;
    g_callbacks.arm_set_nz        = arm_set_nz;
    g_callbacks.arm_set_nzc_logic = arm_set_nzc_logic;
    g_callbacks.arm_set_nzcv_add  = arm_set_nzcv_add;
    g_callbacks.arm_set_nzcv_adc  = arm_set_nzcv_adc;
    g_callbacks.arm_set_nzcv_sub  = arm_set_nzcv_sub;
    g_callbacks.arm_set_nzcv_sbc  = arm_set_nzcv_sbc;

    g_callbacks.runtime_dispatch               = runtime_dispatch;
    g_callbacks.runtime_dispatch_with_exchange = runtime_dispatch_with_exchange;
    g_callbacks.runtime_call_push_return       = runtime_call_push_return;
    g_callbacks.runtime_call_should_return     = runtime_call_should_return;
    g_callbacks.runtime_call_cancel_return     = runtime_call_cancel_return;

    g_callbacks.runtime_tick       = runtime_tick;
    g_callbacks.runtime_should_yield = ovl_should_yield;
    g_callbacks.runtime_idle_backedge = runtime_idle_backedge;
    g_callbacks.runtime_mem_cycles = runtime_mem_cycles;
    g_callbacks.runtime_mul_cycles = runtime_mul_cycles;
    g_callbacks.runtime_waits      = &g_runtime_waits;
    g_callbacks.runtime_exception_return_refill = runtime_exception_return_refill;
    g_callbacks.runtime_prefetch_stall_delta = runtime_prefetch_stall_delta;

    g_callbacks.runtime_swi                  = runtime_swi;
    g_callbacks.runtime_irq                  = runtime_irq;
    g_callbacks.runtime_mrs_cpsr             = runtime_mrs_cpsr;
    g_callbacks.runtime_mrs_spsr             = runtime_mrs_spsr;
    g_callbacks.runtime_msr_cpsr             = runtime_msr_cpsr;
    g_callbacks.runtime_msr_spsr             = runtime_msr_spsr;
    g_callbacks.runtime_read_user_reg        = runtime_read_user_reg;
    g_callbacks.runtime_write_user_reg       = runtime_write_user_reg;
    g_callbacks.runtime_exception_return     = runtime_exception_return;
    g_callbacks.runtime_restore_cpsr_from_spsr = runtime_restore_cpsr_from_spsr;

    g_callbacks.runtime_insn_fp          = runtime_insn_fp;
    g_callbacks.runtime_trace_event      = runtime_trace_event;
    g_callbacks.runtime_unimplemented_op = runtime_unimplemented_op;
}

// ── Worker thread ──────────────────────────────────────────────────
// The game thread NEVER compiles. Every miss hands the immutable region to the
// worker, which emits the overlay C and runs the resolved compiler (gcc or
// tcc) to a cached DLL; the game thread installs it into g_healed at a frame
// boundary (overlay_drain_ready). Keeps the 60 fps loop + audio stall-free.
void worker_main() {
    for (;;) {
        OverlayWorkItem w;
        {
            std::unique_lock<std::mutex> lk(s_work_mtx);
            s_work_cv.wait(lk, [] { return s_stop.load() || !s_work.empty(); });
            // Shutdown abandons anything still queued: each queued item spawns
            // a compiler subprocess, and draining a backlog here is what can
            // stall the close path. The in-flight item still finishes; queued
            // misses are already journaled (record-time frag) and are
            // re-requested by the next session.
            if (s_stop.load()) return;
            w = s_work.front();
            s_work.pop_front();
        }

        ReadyEntry r;
        r.key = heal_key(w.pc, w.thumb);
        std::string err;
        r.ok = overlay_compile_one(w, s_active_cache_dir, &g_callbacks,
                                   /*compile_if_missing=*/true, s_backend,
                                   &r.c, &err);
        if (r.ok && self_heal_verbose()) {
            std::fprintf(stderr,
                "self_heal: HEALED 0x%08X (%s) -> native via %s (crc=%08X, "
                "[0x%08X,0x%08X)); the interpreter bridge stops for this PC.\n",
                w.pc, w.thumb ? "thumb" : "arm", heal_backend_name(s_backend),
                r.c.crc, w.pc, r.c.end);
        } else if (!r.ok) {
            std::fprintf(stderr,
                "self_heal: compile FAILED for 0x%08X (%s): %s - staying on the "
                "interpreter bridge this session.\n",
                w.pc, w.thumb ? "thumb" : "arm", err.c_str());
        }

        {
            std::lock_guard<std::mutex> lk(s_ready_mtx);
            s_ready.push_back(r);
            s_ready_pending.fetch_add(1, std::memory_order_release);
        }
    }
}

// Warm-load every cached DLL in `dir` (load-only: never compiles at startup).
// Filenames are "<pc:08X>_<crc:08X>_<a|t>.dll"; we recover (pc, mode) and let
// overlay_compile_one re-derive the extent + validate the CRC. `seen` dedups
// across the gcc and tcc namespaces so the higher-priority one (scanned first)
// wins — consumption is producer-blind.
int warm_load_cache_dir(const std::string& dir, HealBackend backend,
                        std::unordered_set<uint64_t>& seen) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) return 0;
    int loaded = 0;
    for (const auto& de : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!de.is_regular_file()) continue;
        const std::string fn = de.path().filename().string();
        // "PPPPPPPP_CCCCCCCC_m.dll" == 8 + 1 + 8 + 1 + 1 + 4 = 23 chars.
        if (fn.size() != 23 || fn.compare(19, 4, ".dll") != 0) continue;
        if (fn[8] != '_' || fn[17] != '_') continue;
        char mode = fn[18];
        if (mode != 'a' && mode != 't') continue;
        const uint32_t pc =
            static_cast<uint32_t>(std::strtoul(fn.substr(0, 8).c_str(), nullptr, 16));
        const bool thumb = (mode == 't');
        const uint64_t key = heal_key(pc, thumb);
        if (!seen.insert(key).second) continue;  // already covered (gcc wins)

        OverlayWorkItem w;
        w.pc = pc;
        w.thumb = thumb;
        if (!region_bytes(pc, &w.bytes, &w.size, &w.base)) continue;

        OverlayCompiled c;
        std::string err;
        if (overlay_compile_one(w, dir, &g_callbacks,
                                /*compile_if_missing=*/false, backend, &c, &err)) {
            install_healed(key, c);
            ++loaded;
        }
    }
    return loaded;
}

// Warm-load both producer namespaces, gcc first so a shipped gcc DLL supersedes
// a player's local tcc shard for the same function (gcc > tcc consumption).
int warm_load_cache() {
    std::unordered_set<uint64_t> seen;
    int loaded = 0;
    loaded += warm_load_cache_dir(cache_dir_for(HealBackend::Gcc),
                                  HealBackend::Gcc, seen);
    loaded += warm_load_cache_dir(cache_dir_for(HealBackend::Tcc),
                                  HealBackend::Tcc, seen);
    return loaded;
}

}  // namespace

void overlay_loader_init(const std::string& cache_root,
                         const std::string& image_sha1,
                         const gba::GbaBios* bios) {
#if defined(GBARECOMP_ALLOW_RUNTIME_COMPILATION) && !GBARECOMP_ALLOW_RUNTIME_COMPILATION
    // Player programs contain compiled game code. Environment variables cannot
    // start a source compiler; uncovered execution keeps its counted bridge.
    s_active = false;
    std::printf("self_heal_recompile=DEVELOPER_ONLY interpreter_bridge=COUNTED\n");
    return;
#endif
    // Acceptance/CI mode: prove that the linked static corpus is sufficient.
    // Do not even inspect the overlay cache, because a warm shard would hide a
    // missing generated dispatch entry before runtime_dispatch_miss can fail.
    const char* strict_env = std::getenv("GBARECOMP_STRICT_STATIC");
    const bool strict_static =
        strict_env && strict_env[0] != '\0' && strict_env[0] != '0';
    if (strict_static) {
        s_active = false;
        std::printf("strict_static=ENABLED self_heal_recompile=DISABLED "
                    "cache_load=DISABLED interpreter_bridge=ABORT\n");
        return;
    }

#if defined(__EMSCRIPTEN__)
    s_active = false;
    std::printf("self_heal_recompile=UNAVAILABLE host=wasm "
                "interpreter_bridge=NOT_STATIC proposals=MEMFS\n");
    return;
#endif

    // Self-improving native healing is a build-time default with an env
    // override. Dynamic/overlay-heavy games can keep it ON; fixed-ROM games
    // with proven static coverage can default it OFF so player runs never spawn
    // a compiler unless diagnostics explicitly request it.
    const char* sh_env = std::getenv("GBARECOMP_SELFHEAL_RECOMPILE");
    bool sh_enabled = GBARECOMP_SELFHEAL_RECOMPILE_DEFAULT != 0;
    if (sh_env && sh_env[0]) {
        sh_enabled = !(std::strcmp(sh_env, "0") == 0 ||
                       std::strcmp(sh_env, "false") == 0 ||
                       std::strcmp(sh_env, "off") == 0);
    }
    if (!sh_enabled) {
        s_active = false;
        std::printf("self_heal_recompile=DISABLED "
                    "(%s - pure Stage-1 interpreter bridge this session)\n",
                    sh_env && sh_env[0]
                        ? "GBARECOMP_SELFHEAL_RECOMPILE=0"
                        : "build default");
        return;
    }

    const char* root_env = std::getenv("GBARECOMP_HEAL_CACHE");
    const std::string root =
        (root_env && root_env[0]) ? root_env
                                  : (cache_root.empty() ? "recomp_cache"
                                                        : cache_root);
    s_cache_base = (fs::path(root) / image_sha1).string();

    // Resolve the producer (env > auto) and create its namespaced cache dir.
    s_backend = resolve_backend();
    s_active_cache_dir = cache_dir_for(s_backend);
    std::error_code ec;
    fs::create_directories(s_active_cache_dir, ec);

    // Snapshot the 16 KB BIOS as the immutable code image for BIOS heals.
    s_bios_bytes.clear();
    if (bios && bios->loaded()) {
        s_bios_bytes.resize(gba::GbaBios::kSize);
        for (std::size_t i = 0; i < gba::GbaBios::kSize; ++i) {
            s_bios_bytes[i] = bios->read8(static_cast<uint32_t>(i));
        }
    }

    fill_callbacks();
    s_active = true;
    s_ever_active = true;  // sticky: survives shutdown for the exit report

    int warm = warm_load_cache();
    s_stop.store(false);
    s_worker = std::thread(worker_main);

    std::printf("self_heal_recompile=ENABLED backend=%s cache=\"%s\" warm_loaded=%d\n",
                heal_backend_name(s_backend), s_active_cache_dir.c_str(), warm);
}

void overlay_loader_shutdown() {
    if (s_worker.joinable()) {
        s_stop.store(true);
        s_work_cv.notify_all();
        s_worker.join();  // bounded: at most the in-flight compile finishes
    }
    // DLLs are left loaded (immutable code, process-lifetime); the OS reclaims
    // them at exit. Drain any last results so counters/banner are accurate.
    overlay_drain_ready();
    s_active = false;
}

bool overlay_request_compile(uint32_t pc, bool thumb) {
    if (!s_active) return false;
    pc &= ~1u;
    const uint64_t key = heal_key(pc, thumb);
    if (g_healed.count(key)) return true;
    if (s_inflight.count(key) || s_failed.count(key)) {
        return false;
    }

    const uint8_t* bytes = nullptr;
    std::size_t size = 0;
    uint32_t base = 0;
    OverlayWorkItem w;
    w.pc = pc;
    w.thumb = thumb;
    if (!region_bytes(pc, &bytes, &size, &base)) {
        // No immutable image (e.g. a RAM PC) — Stage 4 territory. Don't retry.
        if (!snapshot_ram_region(pc, &w)) {
            s_failed.insert(key);
            return false;
        }
    } else {
        w.bytes = bytes;
        w.size = size;
        w.base = base;
    }

    if (sync_overlay_heal_enabled() || !w.owned_bytes.empty()) {
        OverlayCompiled c;
        std::string err;
        const bool ok = overlay_compile_one(w, s_active_cache_dir, &g_callbacks,
                                            /*compile_if_missing=*/true, s_backend,
                                            &c, &err);
        if (ok) {
            install_healed(key, c);
            if (self_heal_verbose()) {
                std::fprintf(stderr,
                    "self_heal: HEALED %s0x%08X (%s) -> native via %s "
                    "(crc=%08X, [0x%08X,0x%08X)); dispatching immediately.\n",
                    !w.owned_bytes.empty() ? "RAM " : "",
                    pc, thumb ? "thumb" : "arm", heal_backend_name(s_backend),
                    c.crc, pc, c.end);
            }
            return true;
        }
        s_failed.insert(key);
        std::fprintf(stderr,
            "self_heal: sync compile FAILED for 0x%08X (%s): %s - staying on "
            "the interpreter bridge this session.\n",
            pc, thumb ? "thumb" : "arm", err.c_str());
        return false;
    }

    // Production rule: the game thread NEVER compiles. Hand the region to the
    // worker thread; the game thread keeps interpreting this PC until the shard
    // is installed at a frame boundary (overlay_drain_ready). First hit
    // enqueues — it does not compile.
    // Replay adopts only what the recording adopted, at the recorded frame
    // boundaries; it never starts background work of its own.
    if (s_adoption == OverlayAdoptionMode::Replay) return false;
    s_inflight.insert(key);
    {
        std::lock_guard<std::mutex> lk(s_work_mtx);
        s_work.push_back(w);
    }
    s_work_cv.notify_one();
    return false;
}

void overlay_drain_ready() {
    if (s_ready_pending.load(std::memory_order_acquire) == 0) return;
    std::deque<ReadyEntry> local;
    {
        std::lock_guard<std::mutex> lk(s_ready_mtx);
        local.swap(s_ready);
        s_ready_pending.store(0, std::memory_order_release);
    }
    for (const ReadyEntry& r : local) {
        s_inflight.erase(r.key);
        if (r.ok) {
            // Game-thread install: publish the worker-produced code into the
            // dispatch map. This validates + installs only — it never compiles.
            // A capture defers the install to the next frame boundary.
            if (s_adoption == OverlayAdoptionMode::Boundary)
                s_parked_results[r.key] = r.c;
            else
                install_healed(r.key, r.c);
        } else {
            s_failed.insert(r.key);
        }
    }
}

bool overlay_query(uint32_t pc, bool thumb, uint64_t* native_calls) {
    auto it = g_healed.find(heal_key(pc, thumb));
    if (it == g_healed.end()) return false;
    if (native_calls) *native_calls = it->second.native_calls;
    return true;
}

uint64_t overlay_game_thread_compile_ns() {
    // The game thread never compiles any more (both gcc and tcc run on the
    // worker thread). Always 0 — kept so the coverage banner's stall metric
    // stays wired and reads as a clean zero.
    return 0;
}

void overlay_counters(uint64_t* healed_native, uint64_t* native_calls_total,
                      uint64_t* inflight, uint64_t* failed) {
    if (healed_native)      *healed_native      = g_healed.size();
    if (native_calls_total) *native_calls_total = s_native_calls_total;
    if (inflight)           *inflight           = s_inflight.size();
    if (failed)             *failed             = s_failed.size();
}

void overlay_set_adoption_mode(OverlayAdoptionMode mode) {
    if (s_adoption == OverlayAdoptionMode::Boundary && mode != s_adoption)
        overlay_adopt_parked();
    s_adoption = mode;
}

std::vector<uint64_t> overlay_adopt_parked() {
    std::vector<uint64_t> keys;
    for (const auto& [key, c] : s_parked_results) {
        install_healed(key, c);
        keys.push_back(key);
    }
    s_parked_results.clear();
    std::sort(keys.begin(), keys.end());
    return keys;
}

std::vector<uint64_t> overlay_active_keys() {
    std::vector<uint64_t> keys;
    keys.reserve(g_healed.size());
    for (const auto& [key, e] : g_healed) keys.push_back(key);
    std::sort(keys.begin(), keys.end());
    return keys;
}

bool overlay_replay_set_active(const std::vector<uint64_t>& keys, std::string* err) {
    std::unordered_set<uint64_t> want(keys.begin(), keys.end());
    for (auto it = g_healed.begin(); it != g_healed.end();) {
        if (want.count(it->first)) { ++it; continue; }
        s_pool[it->first] = it->second;
        it = g_healed.erase(it);
    }
    std::string missing;
    for (const uint64_t key : keys) {
        if (g_healed.count(key)) continue;
        if (auto pooled = s_pool.find(key); pooled != s_pool.end()) {
            g_healed[key] = pooled->second;
            s_pool.erase(pooled);
            continue;
        }
        // Not cached here: compile it now (playback may stall; it is offline).
        OverlayWorkItem w;
        w.pc = static_cast<uint32_t>(key >> 1);
        w.thumb = (key & 1u) != 0;
        bool have = s_active && region_bytes(w.pc, &w.bytes, &w.size, &w.base);
        if (!have && s_active) {
            if (gba::GbaBus* bus = active_bus()) {
                const bool iw = w.pc >= 0x03000000u && w.pc < 0x03008000u;
                const bool ew = w.pc >= 0x02000000u && w.pc < 0x02040000u;
                if (iw || ew) {
                    const uint8_t* src = iw ? bus->iwram_ptr() : bus->ewram_ptr();
                    w.size = iw ? 32u * 1024u : 256u * 1024u;
                    w.base = iw ? 0x03000000u : 0x02000000u;
                    w.owned_bytes.assign(src, src + w.size);
                    have = true;
                }
            }
        }
        OverlayCompiled c;
        std::string why;
        if (have && overlay_compile_one(w, s_active_cache_dir, &g_callbacks,
                                        /*compile_if_missing=*/true, s_backend, &c, &why)) {
            install_healed(key, c);
            continue;
        }
        char item[48];
        std::snprintf(item, sizeof(item), "%s0x%08X(%s)", missing.empty() ? "" : " ",
                      w.pc, w.thumb ? "thumb" : "arm");
        missing += item;
    }
    if (!missing.empty() && err)
        *err = "cannot make native here: " + missing +
               (s_active ? "" : " (self-heal recompile is disabled)");
    return missing.empty();
}

bool overlay_enabled() { return s_active; }

// Sticky: true once the heal feature initialized this session, and stays true
// after overlay_loader_shutdown() so the exit coverage report (which runs
// after shutdown drains/joins the worker) honestly states the feature was on.
bool overlay_was_enabled() { return s_ever_active; }

}  // namespace gbarecomp

// ── Hot-path dispatch tier (extern "C" — reached from gbarecomp_armv4t's
// runtime_dispatch, which must not depend on the runtime lib) ──────────
extern "C" int overlay_try_dispatch(uint32_t pc, int thumb) {
    if (!gbarecomp::s_active) return 0;
    auto it = gbarecomp::g_healed.find(
        gbarecomp::heal_key(pc, thumb != 0));
    if (it == gbarecomp::g_healed.end() || !it->second.fn) return 0;
    gbarecomp::HealedEntry& e = it->second;

    ++e.native_calls;
    ++gbarecomp::s_native_calls_total;
    e.fn();
    return 1;
}

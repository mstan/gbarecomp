// gba_recompile — read a GBA ROM or BIOS image, discover functions
// reachable from the entry point + seeded symbols, lower their
// ARM/THUMB bodies through the armv4t IR into C++ source, and write
// the result to a per-game `generated/` directory (or, for BIOS, to
// `gbarecomp/src/runtime/generated_bios/`).
//
// Two modes:
//   --rom  <rom.gba>      cartridge recompilation (rom_base=0x08000000)
//   --bios <bios.bin>     BIOS recompilation (rom_base=0x00000000),
//                         seeds reset/SWI/IRQ vectors at 0x00/0x08/0x18.
//
// CLI:
//   gba_recompile --rom <rom.gba>
//                 --entry 0x080000C0
//                 [--symbols <imported_symbols.tsv>]
//                 [--data-symbols <imported_data_symbols.tsv>]
//                 [--config <game.toml> [--config <overlay.toml> ...]]
//                 [--out <out_dir>]
//                 [--rom-base 0x08000000]
//                 [--max-functions 4096]
//                 [--codegen-shards N]
//
// --config is repeatable: the first is the base per-binary TOML, each
// later one a supplemental overlay merged on top (the base wins every
// conflict). --symbols names the generated functions; --data-symbols
// names memory operands in runtime debug output. Both are produced by
// tools/symbol_import/import_decomp_symbols.py — see
// docs/SYMBOL_OVERLAY.md.
//
//   gba_recompile --bios <bios.bin>
//                 [--out <out_dir>]
//                 [--max-functions 256]
//
// Cart output (default --out = "generated"):
//   <out_dir>/recompiled_NNN.cpp    sharded function bodies (2+ files)
//   <out_dir>/recompiled.h          forward declarations
//   <out_dir>/dispatch_table.cpp    kDispatchTable / kDispatchTableLen
//   <out_dir>/symbol_map.cpp        PC -> function name (debug)
//   <out_dir>/data_symbol_map.cpp   address -> data name (debug; only
//                                   with --data-symbols)
//
// BIOS output (default --out = "src/runtime/generated_bios"):
//   <out_dir>/bios_recompiled.cpp   function bodies
//   <out_dir>/bios_recompiled.h     forward declarations
//   <out_dir>/bios_dispatch_table.cpp  kBiosDispatchTable[] /
//                                       kBiosDispatchTableLen

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "config.h"
#include "codegen_shards.h"
#include "dispatch_table_entries.h"
#include <stdexcept>
#include "function_finder.h"
#include "arm_decode.h"    // armv4t::ArmDecoder
#include "thumb_decode.h"  // armv4t::ThumbDecoder
#include "arm_ir.h"        // armv4t::Instr, ir_op_name
#include "emit_function.h"
#include "ram_templates.h"
#include "arm_codegen.h"
#include "arm_decode.h"
#include "thumb_decode.h"
#include "arm_ir.h"
#include "sha1.h"
#include "mp2k_native.h"

using gbarecomp::Config;
using gbarecomp::CpuMode;
using gbarecomp::Function;
using gbarecomp::FunctionFinder;
using gbarecomp::FunctionSeed;

namespace {

struct Cli {
    std::string rom_path;       // --rom (cart mode)
    std::string rom_ips_path;   // guarded overlay applied only after original identity validation
    std::string rom_ips_sha1;
    std::string overlay_sha1;
    bool rom_ips_requested = false;
    std::string bios_path;      // --bios (BIOS mode); mutually exclusive
    std::string symbols_path;
    std::string data_symbols_path;  // --data-symbols <TSV> (debugger names)
    // --config <path>, repeatable. The first is the base per-binary TOML;
    // each later one is a supplemental overlay merged on top of it (see
    // config.h load_config_overlay). Overlays let a generated symbol import
    // compose with a hand-authored game.toml instead of replacing it.
    std::vector<std::string> config_paths;
    std::string out_dir;
    std::string output_prefix;  // --output-prefix <identifier_prefix>
    uint32_t entry = 0x080000C0u;
    uint32_t rom_base = 0x08000000u;
    std::size_t max_functions = 4096;
    uint32_t codegen_shards = 0; // 0 = config value or adaptive default
    bool ok = true;
    bool help_requested = false;
    bool bios_mode = false;     // set when --bios is parsed
    bool emit_symbol_map = true; // --no-symbol-map opts out (debug aid)
    bool native_regions = false; // --native-regions: experimental static regions
    // Cartridge code uses block CPU timing unless --exact-cpu-timing (or the
    // GBARECOMP_CPU_TIMING_IMPLEMENTATION=LLE build) selects per-instruction emission.
    bool block_cpu_timing = gbarecomp::kDefaultBlockCpuTiming;
};

void print_usage() {
    std::printf(
        "gba_recompile --rom <path> [--entry HEX] [--symbols TSV]\n"
        "              [--data-symbols TSV] [--config TOML]...\n"
        "              [--out DIR] [--rom-base HEX]\n"
        "              [--max-functions N] [--codegen-shards N]\n"
        "              [--output-prefix IDENTIFIER_PREFIX]\n"
        "              [--rom-ips IPS --rom-ips-sha1 HASH --overlay-sha1 HASH]\n"
        "              [--native-regions] [--exact-cpu-timing]\n"
        "\n"
        "  Cart-recompile mode. Discovers functions reachable from\n"
        "  --entry + --symbols seeds and writes two or more deterministic\n"
        "  <out>/recompiled_NNN.cpp shards + recompiled.h +\n"
        "  dispatch_table.cpp. Monolithic cart output is prohibited.\n"
        "  --rom-ips applies a hash-guarded IPS to the loaded image in memory.\n"
        "  --rom remains the original file, verified by the base config.\n"
        "  The patch and resulting image must match their supplied SHA-1s.\n"
        "\n"
        "gba_recompile --bios <path>\n"
        "              [--config TOML] [--out DIR] [--max-functions N]\n"
        "\n"
        "  BIOS-recompile mode. rom_base=0x00000000, default --out is\n"
        "  src/runtime/generated_bios. Seeds reset (0x00 ARM),\n"
        "  SWI (0x08 ARM), IRQ (0x18 ARM). Output is\n"
        "  bios_recompiled.{cpp,h} + bios_dispatch_table.cpp.\n"
        "\n"
        "  --config <TOML>  Per-binary configuration (manual function\n"
        "                   seeds, data-range exclusions, jump tables,\n"
        "                   identity hash). See docs/TOML_SCHEMA.md.\n"
        "                   Repeatable: the FIRST is the base config and\n"
        "                   each later one a supplemental overlay merged\n"
        "                   on top. An overlay carries no [program]; its\n"
        "                   [identity] must match the base. The base wins\n"
        "                   every conflict, so a generated symbol import\n"
        "                   never overrides reviewed hand-authored entries.\n"
        "  --symbols <TSV>  addr/mode/name function seeds; a seed's name\n"
        "                   becomes the generated C function name.\n"
        "  --data-symbols   addr/region/size/name data symbols, emitted as\n"
        "                   <out>/data_symbol_map.cpp so runtime debug\n"
        "                   output can name memory operands too.\n"
        "  --output-prefix  Namespace generated filenames, function symbols,\n"
        "                   and dispatch-table symbols so multiple immutable\n"
        "                   code images can be linked into one executable.\n");
}

bool parse_hex(const char* s, uint32_t& out) {
    if (!s) return false;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    char* end = nullptr;
    unsigned long v = std::strtoul(s, &end, 16);
    if (end == s) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

Cli parse_cli(int argc, char** argv) {
    Cli c;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> const char* {
            return (i + 1 < argc) ? argv[++i] : nullptr;
        };
        if (a == "--rom")               c.rom_path     = next() ? argv[i] : "";
        else if (a == "--rom-ips" || a == "--rom-ips-sha1" || a == "--overlay-sha1") {
            c.rom_ips_requested = true;
            const char* value = next();
            if (a == "--rom-ips") c.rom_ips_path = value ? value : "";
            else if (a == "--rom-ips-sha1") c.rom_ips_sha1 = value ? value : "";
            else c.overlay_sha1 = value ? value : "";
        }
        else if (a == "--bios") {
            c.bios_path = next() ? argv[i] : "";
            c.bios_mode = true;
        }
        else if (a == "--entry")        parse_hex(next(), c.entry);
        else if (a == "--symbols")      c.symbols_path = next() ? argv[i] : "";
        else if (a == "--config") {
            const char* v = next();
            if (v) c.config_paths.emplace_back(v);
        }
        else if (a == "--data-symbols") c.data_symbols_path =
                                             next() ? argv[i] : "";
        else if (a == "--out")          c.out_dir      = next() ? argv[i] : "";
        else if (a == "--output-prefix")
            c.output_prefix = next() ? argv[i] : "";
        else if (a == "--rom-base")     parse_hex(next(), c.rom_base);
        else if (a == "--no-symbol-map") c.emit_symbol_map = false;
        else if (a == "--native-regions") c.native_regions = true;
        else if (a == "--exact-cpu-timing") c.block_cpu_timing = false;
        else if (a == "--symbol-map")    c.emit_symbol_map = true;
        else if (a == "--codegen-shards") {
            const char* v = next();
            char* end = nullptr;
            const unsigned long parsed = v ? std::strtoul(v, &end, 10) : 0;
            if (!v || end == v || *end != '\0' || parsed < 2 ||
                parsed > 256) {
                std::fprintf(stderr,
                    "--codegen-shards requires an integer in [2, 256]\n");
                c.ok = false;
                return c;
            }
            c.codegen_shards = static_cast<uint32_t>(parsed);
        }
        else if (a == "--max-functions") {
            const char* v = next();
            if (v) c.max_functions =
                static_cast<std::size_t>(std::strtoul(v, nullptr, 10));
        } else if (a == "--help" || a == "-h") {
            c.ok = false;
            c.help_requested = true;
            return c;
        } else {
            std::fprintf(stderr, "unknown arg: %s\n", a.c_str());
            c.ok = false;
            return c;
        }
    }
    if (c.bios_mode) {
        if (!c.rom_path.empty()) {
            std::fprintf(stderr,
                "--bios and --rom are mutually exclusive\n");
            c.ok = false;
            return c;
        }
        if (c.bios_path.empty()) {
            std::fprintf(stderr, "--bios needs a path argument\n");
            c.ok = false;
            return c;
        }
        // BIOS mode defaults: rom_base=0, out_dir=src/runtime/generated_bios.
        c.rom_base = 0x00000000u;
        if (c.out_dir.empty()) c.out_dir = "src/runtime/generated_bios";
    } else {
        if (c.rom_path.empty()) {
            std::fprintf(stderr, "missing --rom (or --bios for BIOS mode)\n");
            c.ok = false;
        }
        if (c.out_dir.empty()) c.out_dir = "generated";
    }
    if (!c.output_prefix.empty()) {
        const auto is_start = [](char ch) {
            return (ch >= 'A' && ch <= 'Z') ||
                   (ch >= 'a' && ch <= 'z') || ch == '_';
        };
        const auto is_continue = [&](char ch) {
            return is_start(ch) || (ch >= '0' && ch <= '9');
        };
        if (!is_start(c.output_prefix.front()) ||
            !std::all_of(c.output_prefix.begin() + 1,
                         c.output_prefix.end(), is_continue)) {
            std::fprintf(stderr,
                "--output-prefix must be a C identifier prefix\n");
            c.ok = false;
        }
    }
    const auto valid_sha1 = [](const std::string& value) {
        return value.size() == 40 && std::all_of(value.begin(), value.end(), [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        });
    };
    if (c.rom_ips_requested) {
        if (c.bios_mode || c.rom_ips_path.empty() || c.config_paths.empty() ||
            !valid_sha1(c.rom_ips_sha1) || !valid_sha1(c.overlay_sha1)) {
            std::fprintf(stderr, "--rom-ips requires cart mode, the original identity config, "
                                 "--rom-ips-sha1 and --overlay-sha1 (40 lowercase hex digits)\n");
            c.ok = false;
        }
    }
    return c;
}

std::vector<uint8_t> read_file(const std::string& path,
                                std::string* err) {
    std::vector<uint8_t> out;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { *err = "open failed: " + path; return out; }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); *err = "empty or unseekable"; return out; }
    out.resize(static_cast<std::size_t>(sz));
    std::size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    if (got != out.size()) {
        *err = "short read";
        out.clear();
    }
    return out;
}

// Developer-time overlays use the original file as input. Decode and validate
// the complete patch into a private copy, then publish that copy transactionally.
// No patched cartridge or rewritten identity config is written to disk.
bool apply_ips_overlay(const Cli& cli, std::vector<uint8_t>& image,
                       std::string& error) {
    if (cli.rom_ips_path.empty()) return true;
    const auto patch = read_file(cli.rom_ips_path, &error);
    if (patch.size() < 8 || std::memcmp(patch.data(), "PATCH", 5) != 0) {
        error = "IPS overlay has no PATCH header";
        return false;
    }
    if (gba::sha1(patch.data(), patch.size()).hex() != cli.rom_ips_sha1) {
        error = "IPS overlay SHA-1 mismatch";
        return false;
    }
    auto prepared = image;
    std::size_t pos = 5;
    bool ended = false;
    while (pos + 3 <= patch.size()) {
        if (std::memcmp(patch.data() + pos, "EOF", 3) == 0) {
            pos += 3;
            ended = true;
            break;
        }
        const std::size_t offset = (std::size_t(patch[pos]) << 16) |
                                  (std::size_t(patch[pos + 1]) << 8) | patch[pos + 2];
        pos += 3;
        if (pos + 2 > patch.size()) { error = "truncated IPS record"; return false; }
        std::size_t size = (std::size_t(patch[pos]) << 8) | patch[pos + 1];
        pos += 2;
        if (size == 0) {
            if (pos + 3 > patch.size()) { error = "truncated IPS RLE record"; return false; }
            size = (std::size_t(patch[pos]) << 8) | patch[pos + 1];
            const uint8_t value = patch[pos + 2];
            pos += 3;
            if (!size || offset > prepared.size() || size > prepared.size() - offset) {
                error = "IPS RLE record is outside the original image"; return false;
            }
            std::fill_n(prepared.data() + offset, size, value);
        } else {
            if (size > patch.size() - pos || offset > prepared.size() ||
                size > prepared.size() - offset) {
                error = "IPS record is truncated or outside the original image"; return false;
            }
            std::copy_n(patch.data() + pos, size, prepared.data() + offset);
            pos += size;
        }
    }
    // IPS may append a final image length. This overlay service preserves the
    // original cartridge aperture; an equal-size footer is accepted.
    if (ended && pos + 3 == patch.size()) {
        const std::size_t size = (std::size_t(patch[pos]) << 16) |
                                 (std::size_t(patch[pos + 1]) << 8) | patch[pos + 2];
        if (size != prepared.size()) { error = "IPS overlay must preserve original image size"; return false; }
        pos += 3;
    }
    if (!ended || pos != patch.size()) { error = "IPS overlay has no valid final EOF"; return false; }
    if (gba::sha1(prepared.data(), prepared.size()).hex() != cli.overlay_sha1) {
        error = "prepared image SHA-1 mismatch";
        return false;
    }
    image.swap(prepared);
    std::fprintf(stderr, "IPS overlay verified in memory: patch=%s program=%s original_file_read_only=1\n",
                 cli.rom_ips_sha1.c_str(), cli.overlay_sha1.c_str());
    return true;
}

// Parse the importer's TSV:
//   # comments...
//   0x080000C0\tarm\tname_or_blank
std::vector<FunctionSeed> load_symbols(const std::string& path) {
    std::vector<FunctionSeed> out;
    if (path.empty()) return out;
    std::ifstream in(path);
    if (!in) {
        std::fprintf(stderr, "warn: symbols file not readable: %s\n",
                     path.c_str());
        return out;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::stringstream ss(line);
        std::string addr_s, mode_s, name_s;
        if (!std::getline(ss, addr_s, '\t')) continue;
        if (!std::getline(ss, mode_s, '\t')) continue;
        std::getline(ss, name_s, '\t');
        uint32_t addr = 0;
        if (addr_s.size() > 2 && addr_s[0] == '0' &&
            (addr_s[1] == 'x' || addr_s[1] == 'X')) {
            addr = static_cast<uint32_t>(
                std::strtoul(addr_s.c_str() + 2, nullptr, 16));
        } else {
            continue;
        }
        CpuMode m = (mode_s == "arm") ? CpuMode::Arm : CpuMode::Thumb;
        out.push_back(FunctionSeed{addr, m, name_s});
    }
    return out;
}

// A data symbol: a named region of guest memory (a global, a buffer, an
// MMIO register). Unlike a function seed this never influences discovery or
// codegen — it exists only so runtime debug output can print
// `<gKeyBuf+0x2>` instead of a bare address.
struct DataSymbol {
    uint32_t addr;
    uint32_t size;     // 0 = extent unknown (an absolute symbol with no size)
    std::string name;
};

// Parse the importer's data-symbol TSV:
//   # comments...
//   0x03004F30\tiwram\t0x18\tgKeyBuf
// The region column is informational; the address already implies it.
std::vector<DataSymbol> load_data_symbols(const std::string& path) {
    std::vector<DataSymbol> out;
    if (path.empty()) return out;
    std::ifstream in(path);
    if (!in) {
        std::fprintf(stderr, "warn: data symbols file not readable: %s\n",
                     path.c_str());
        return out;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::stringstream ss(line);
        std::string addr_s, region_s, size_s, name_s;
        if (!std::getline(ss, addr_s, '\t')) continue;
        if (!std::getline(ss, region_s, '\t')) continue;
        if (!std::getline(ss, size_s, '\t')) continue;
        std::getline(ss, name_s, '\t');
        if (name_s.empty()) continue;
        if (addr_s.size() <= 2 || addr_s[0] != '0' ||
            (addr_s[1] != 'x' && addr_s[1] != 'X')) {
            continue;
        }
        const uint32_t addr = static_cast<uint32_t>(
            std::strtoul(addr_s.c_str() + 2, nullptr, 16));
        uint32_t size = 0;
        if (size_s.size() > 2 && size_s[0] == '0' &&
            (size_s[1] == 'x' || size_s[1] == 'X')) {
            size = static_cast<uint32_t>(
                std::strtoul(size_s.c_str() + 2, nullptr, 16));
        } else {
            size = static_cast<uint32_t>(std::strtoul(size_s.c_str(),
                                                      nullptr, 10));
        }
        out.push_back(DataSymbol{addr, size, name_s});
    }
    return out;
}

// ─────────────────────────────────────────────────────────────────────
// Emitter — the per-function lowering now lives in
// src/recompile/emit_function.{h,cpp} (gbarecomp::emit_function_body),
// shared with the Stage-2 runtime self-healing recompiler. write_body()
// below calls it via the FILE* wrapper.
// ─────────────────────────────────────────────────────────────────────

// Output naming: cart mode uses recompiled_NNN.cpp shards + recompiled.h +
// dispatch_table.cpp with kDispatchTable. BIOS mode uses bios_recompiled.{cpp,h} +
// bios_dispatch_table.cpp with kBiosDispatchTable. The runtime
// consults kBiosDispatchTable first for PC < 0x4000 and falls
// through to kDispatchTable otherwise.
struct OutputNames {
    std::string header;
    std::string body;
    std::string dispatch;
    std::string table_symbol;
    std::string table_len_symbol;
    std::string description;
};

OutputNames names_for_mode(bool bios_mode, const std::string& prefix) {
    if (bios_mode) {
        return {
            prefix + "bios_recompiled.h",
            prefix + "bios_recompiled.cpp",
            prefix + "bios_dispatch_table.cpp",
            prefix + "kBiosDispatchTable",
            prefix + "kBiosDispatchTableLen",
            "recompiled GBA BIOS",
        };
    }
    return {
        prefix + "recompiled.h",
        prefix + "recompiled.cpp",
        prefix + "dispatch_table.cpp",
        prefix + "kDispatchTable",
        prefix + "kDispatchTableLen",
        "recompiled cart code",
    };
}

// ── C++ identifier sanitization ──────────────────────────────────────
//
// Each guest function is emitted as `void <name>(void)`, and that same
// <name> is referenced from the header decl, the dispatch table, and
// inter-function call sites in the bodies. The name comes from the decomp
// seed where known (readable codegen) — but a seed name is just a symbol-
// table string and can be a C++ keyword, the std namespace ("std" is a real
// libc routine in pokefirered at 0x081E8108), or a duplicate of another
// local symbol. Any of those breaks the C++ compile. We KEEP the readable
// name wherever it is already a unique, valid, non-reserved identifier and
// only disambiguate the offenders by appending the (unique) guest address,
// so the generated diff stays minimal and the debug symbol map still
// matches the emitted code one-for-one.
bool is_cxx_reserved_name(const std::string& s) {
    static const std::unordered_set<std::string> kReserved = {
        // C++ keywords and alternative tokens
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand",
        "bitor", "bool", "break", "case", "catch", "char", "char8_t",
        "char16_t", "char32_t", "class", "compl", "concept", "const",
        "consteval", "constexpr", "constinit", "const_cast", "continue",
        "co_await", "co_return", "co_yield", "decltype", "default", "delete",
        "do", "double", "dynamic_cast", "else", "enum", "explicit", "export",
        "extern", "false", "float", "for", "friend", "goto", "if", "inline",
        "int", "long", "mutable", "namespace", "new", "noexcept", "not",
        "not_eq", "nullptr", "operator", "or", "or_eq", "private", "protected",
        "public", "register", "reinterpret_cast", "requires", "return",
        "short", "signed", "sizeof", "static", "static_assert", "static_cast",
        "struct", "switch", "template", "this", "thread_local", "throw",
        "true", "try", "typedef", "typeid", "typename", "union", "unsigned",
        "using", "virtual", "void", "volatile", "wchar_t", "while", "xor",
        "xor_eq",
        // The standard namespace + macros the generated body pulls into scope.
        "std", "NULL",
    };
    return kReserved.count(s) != 0;
}

bool is_valid_c_identifier(const std::string& s) {
    if (s.empty()) return false;
    auto is_ident_start = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    };
    auto is_ident_cont = [&](char c) {
        return is_ident_start(c) || (c >= '0' && c <= '9');
    };
    if (!is_ident_start(s[0])) return false;
    for (char c : s) {
        if (!is_ident_cont(c)) return false;
    }
    return true;
}

// Rewrite funcs[].name so every name is a valid, unique C++ identifier that
// cannot collide with a host symbol. Deterministic: processes in vector
// order, uses the guest address (unique per function) as the disambiguating
// suffix. Mutates in place.
//
// Cart functions are emitted `extern "C"` into the SAME global symbol
// namespace as the host program — libc, the GCC builtins, and the gbarecomp
// runtime API. pokefirered's AGB libc contributes real symbols named
// `memcpy`, `memset`, `_exit`, `strcpy`, `abort`, `fflush`, … and a guest
// function emitted under one of those names would HIJACK the host's symbol
// at link: every host `memcpy`/`memset` call — including the C-runtime
// startup that runs *before* our constructors — would jump into guest code
// operating on an uninitialised g_cpu, which is exactly the pre-main hang
// FireRed showed. (Minish Cap never tripped this: its symbol set contains no
// libc names.) A reserved `gf_` prefix the host never uses makes the
// collision impossible by construction, and subsumes C++ keyword / `std`
// namespace collisions for free. BIOS functions are NOT prefixed — they
// dispatch through a separate table and their seed names (reset/swi/irq)
// don't collide — but still get keyword/duplicate hardening.
void sanitize_function_identifiers(std::vector<Function>& funcs,
                                   bool prefix_guest) {
    std::unordered_set<std::string> used;
    used.reserve(funcs.size() * 2);
    int renamed = 0;
    for (auto& fn : funcs) {
        std::string ident = fn.name;
        // Coerce to syntactically valid identifier chars. Seed names are
        // normally already valid; this is defensive against odd symbol-table
        // strings.
        if (!is_valid_c_identifier(ident)) {
            std::string fixed;
            fixed.reserve(ident.size() + 1);
            for (char c : ident) {
                bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '_';
                fixed.push_back(ok ? c : '_');
            }
            if (fixed.empty() ||
                !((fixed[0] >= 'A' && fixed[0] <= 'Z') ||
                  (fixed[0] >= 'a' && fixed[0] <= 'z') || fixed[0] == '_')) {
                fixed.insert(fixed.begin(), '_');
            }
            ident = fixed;
        }
        if (prefix_guest) {
            // Host-collision-proof by construction (also neutralises keywords
            // and the std namespace).
            ident = "gf_" + ident;
        } else if (is_cxx_reserved_name(ident)) {
            // BIOS path: keep the name but disambiguate a reserved word.
            char suffix[16];
            std::snprintf(suffix, sizeof(suffix), "_%08X", fn.addr);
            ident += suffix;
        }
        // Guarantee uniqueness against any earlier function (duplicate local
        // symbols, or a prefixed name that coincides with another) by
        // appending the unique guest address.
        if (used.count(ident)) {
            char suffix[16];
            std::snprintf(suffix, sizeof(suffix), "_%08X", fn.addr);
            ident += suffix;
            // Residual-collision guard (e.g. ARM + THUMB at one address).
            while (used.count(ident)) ident += "_";
        }
        if (ident != fn.name) ++renamed;
        used.insert(ident);
        fn.name = std::move(ident);
    }
    if (renamed) {
        std::printf("  sanitized %d function name(s) -> collision-proof C++ "
                    "identifiers%s\n", renamed,
                    prefix_guest ? " (gf_ prefix)" : " (reserved/duplicate)");
    }
}

void commit_generated_file(const std::string& temp,
                           const std::string& path);

void write_header(const std::string& dir,
                   const std::vector<Function>& funcs,
                   const std::vector<gbarecomp::RamCodeTemplate>& ram_templates,
                   const OutputNames& names) {
    std::string path = dir + "/" + names.header;
    std::string temp = path + ".tmp";
    std::FILE* f = std::fopen(temp.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "cannot write %s\n", temp.c_str());
        return;
    }
    std::fprintf(f,
        "// AUTO-GENERATED by gba_recompile. DO NOT EDIT.\n"
        "// Forward declarations for the %s.\n"
        "//\n"
        "// Total functions: %zu\n"
        "\n"
        "#pragma once\n\n"
        "extern \"C\" {\n",
        names.description.c_str(), funcs.size());
    for (const auto& fn : funcs) {
        std::fprintf(f, "void %s(void);  /* 0x%08X %s */\n",
                     fn.name.c_str(), fn.addr,
                     fn.mode == CpuMode::Thumb ? "thumb" : "arm");
    }
    for (const auto& t : ram_templates) {
        std::fprintf(f, "void %s(void);\n", t.function.name.c_str());
        if (!t.cart_function.name.empty())
            std::fprintf(f,"void %s(void);\n",t.cart_function.name.c_str());
    }
    std::fprintf(f, "}  /* extern \"C\" */\n");
    std::fclose(f);
    commit_generated_file(temp, path);
}

void write_dispatch_table(const std::string& dir,
                           const std::vector<Function>& funcs,
                           const std::vector<gbarecomp::RamCodeTemplate>& ram_templates,
    const OutputNames& names, uint32_t image_base, std::size_t image_size,
    const uint8_t* image) {
    std::string guard_image_sha1;
    std::vector<uint8_t> guard_source_valid(ram_templates.size(),0);
    std::size_t initialized_guards=0, initializer_words=0, unbound_guards=0, guard_bytes=0;
    if (!ram_templates.empty()) {
        guard_image_sha1 = gba::sha1(image, image_size).hex();
        for (std::size_t i=0;i<ram_templates.size();++i) {
            const auto& t=ram_templates[i];
            initialized_guards += !t.initializer_words.empty();
            initializer_words += t.initializer_words.size();
            const uint64_t source = t.function.source_addr;
            bool valid=!t.bytes.empty() && image_size<=0xFFFFFFFFu && source>=image_base &&
                source-image_base<=image_size && t.bytes.size()<=image_size-(source-image_base) &&
                (t.masks.empty() || t.masks.size()==t.bytes.size());
            if (valid) {
                const auto offset=source-image_base;
                std::vector<uint8_t> expected(image+offset,image+offset+t.bytes.size());
                // Only the finder's proven compare-and-replace words may
                // transform the immutable source into an initialized guard.
                for (const auto& patch:t.initializer_words) {
                    if ((patch.offset&3u) || patch.offset>expected.size() ||
                        expected.size()-patch.offset<4u) { valid=false; break; }
                    uint32_t word=0;
                    for (uint32_t b=0;b<4u;++b) word|=uint32_t(expected[patch.offset+b])<<(8u*b);
                    if (word!=patch.expected) { valid=false; break; }
                    for (uint32_t b=0;b<4u;++b)
                        expected[patch.offset+b]=uint8_t(patch.replacement>>(8u*b));
                }
                for (std::size_t n=0;valid && n<t.bytes.size();++n)
                    valid=((t.bytes[n]^expected[n]) & (t.masks.empty()?0xFFu:t.masks[n]))==0;
            }
            guard_source_valid[i]=valid;
            if (valid) guard_bytes+=t.bytes.size();
            else {
                ++unbound_guards;
                std::fprintf(stderr,"Native RAM source guard remains unbound: %s (per-function counted fallback)\n",
                             t.function.name.c_str());
            }
        }
        std::printf("==> Native RAM guards: %zu templates, %zu initialized, %zu initializer words, %zu unbound, %zu guarded source bytes\n",
            ram_templates.size(),initialized_guards,initializer_words,unbound_guards,guard_bytes);
    }
    std::string path = dir + "/" + names.dispatch;
    std::string temp = path + ".tmp";
    std::FILE* f = std::fopen(temp.c_str(), "wb");
    if (!f) return;
    std::fprintf(f,
        "// AUTO-GENERATED by gba_recompile. DO NOT EDIT.\n"
        "// Dispatch table: maps recompiled function addresses to\n"
        "// the corresponding generated C function pointer. The\n"
        "// runtime calls runtime_dispatch(addr) which binary-searches\n"
        "// this table by address and current CPSR.T mode.\n\n"
        "#include <cstdint>\n"
        "#include \"native_program.h\"\n"
        "#include \"%s\"\n\n"
        "extern \"C\" const DispatchEntry %s[] = {\n",
        names.header.c_str(), names.table_symbol.c_str());
    const auto entries =
        gbarecomp::build_dispatch_table_entries(funcs);
    for (const auto& entry : entries) {
        const auto& fn = funcs[entry.function_index];
        std::fprintf(f, "    {0x%08Xu, %uu, %uu, %s},\n",
                     entry.addr,
                     entry.thumb ? 1u : 0u,
                     entry.resume ? 1u : 0u,
                     fn.name.c_str());
    }
    std::fprintf(f,
        "};\n"
        "extern \"C\" const unsigned %s = %zu;\n",
        names.table_len_symbol.c_str(), entries.size());
    // Multiboot code has fixed EWRAM addresses alongside relocatable RAM
    // routines. Emit one expected instruction per actual dispatch boundary.
    if (image_base == 0x02000000u && names.table_symbol == "kDispatchTable") {
        std::fprintf(f, "extern \"C\" void runtime_register_multiboot_guards(const uint32_t*, unsigned);\n"
                        "namespace {\nconst uint32_t expected_opcodes[] = {\n");
        for (const auto& entry : entries) {
            const auto offset = entry.addr - image_base;
            const unsigned width = entry.thumb ? 2u : 4u;
            if (offset >= image_size || width > image_size - offset)
                throw std::runtime_error("Multiboot code lies outside the supplied program");
            uint32_t opcode = 0;
            for (unsigned j=0; j<width; ++j) opcode |= uint32_t(image[offset+j]) << (8*j);
            std::fprintf(f,"0x%08Xu,\n",opcode);
        }
        std::fprintf(f,"};\nstruct MultibootGuards { MultibootGuards() { "
                       "runtime_register_multiboot_guards(expected_opcodes,kDispatchTableLen); "
                       "} } multiboot_guards;\n}\n");
    }
    const bool cartridge = names.table_symbol.find("kBiosDispatchTable") == std::string::npos;
    const char* guest_instruction_accounting =
#if defined(ARMV4T_GBA_HAS_RUN_INSTRUCTION_ACCOUNTING)
        "true";
#else
        "false";
#endif
    if (names.table_symbol == "kDispatchTable" ||
        names.table_symbol == "kBiosDispatchTable") {
        std::fprintf(f,
            "namespace { struct RegisterInstructionAccounting {\n"
            "RegisterInstructionAccounting() { "
            "runtime_register_compiled_guest_instruction_accounting(%s, %s); }\n"
            "} register_instruction_accounting; }\n",
            cartridge ? "false" : "true", guest_instruction_accounting);
    }
    std::vector<gba::Mp2kNativeBinding> mp2k;
    if (cartridge) {
        for (const auto& fn : funcs) {
            const uint32_t source = fn.source_addr ? fn.source_addr : fn.addr;
            if (fn.mode != CpuMode::Thumb || source < image_base ||
                    uint64_t(source - image_base) >= image_size) continue;
            const uint32_t offset = source - image_base;
            const std::span<const uint8_t> code(image + offset, image_size - offset);
            if (!gba::mp2k_native_entry_signature(code)) continue;
            const auto family = gba::mp2k_native_classify(code);
            mp2k.push_back({fn.addr, offset, gba::mp2k_native_code_size(family), family});
        }
        std::fprintf(f, "\n#include \"mp2k_native.h\"\nnamespace {\nconst gba::Mp2kNativeBinding mp2k_bindings[] = {\n");
        for (const auto& binding : mp2k)
            std::fprintf(f, "{0x%08Xu, %uu, %uu, gba::Mp2kNativeFamily::%s, 0,5,8,4,24,20,28,64},\n",
                binding.entry_pc, binding.rom_offset, binding.guard_size,
                binding.family == gba::Mp2kNativeFamily::Mono ? "Mono" :
                binding.family == gba::Mp2kNativeFamily::Stereo ? "Stereo" : "Unknown");
        if (mp2k.empty()) std::fprintf(f, "{},\n");
        std::fprintf(f, "};\n");
        if (names.table_symbol == "kDispatchTable")
            std::fprintf(f, "struct RegisterMp2k { RegisterMp2k() { runtime_register_native_mp2k_bindings(mp2k_bindings, %zuu); } } register_mp2k;\n", mp2k.size());
        std::fprintf(f, "} // namespace\n");
        std::printf("==> MP2K service bindings: %zu (%zu supported PCM, remainder counted guest coverage)\n",
            mp2k.size(), static_cast<std::size_t>(std::count_if(mp2k.begin(), mp2k.end(), [](const auto& b) {
                return b.family != gba::Mp2kNativeFamily::Unknown;
            })));
    }
    if (cartridge) {
        // Mirror every source span scanned by the emitter, including the
        // predecessor used to recognize split epilogues. Separately owned
        // switch blocks are dependencies too. Data loads read the live bus.
        std::vector<std::pair<uint32_t, uint32_t>> ranges;
        bool complete = true;
        for (const auto& fn : funcs) {
            auto blocks = fn.switch_blocks;
            const auto source = fn.source_addr ? fn.source_addr : fn.addr;
            const uint32_t step = fn.mode == CpuMode::Thumb ? 2u : 4u;
            const auto start = source >= image_base && source - image_base >= step
                && fn.addr >= step ? fn.addr - step : fn.addr;
            blocks.push_back({start, fn.end_addr});
            for (const auto& block : blocks) {
                if (block.end <= block.start) continue;
                const int64_t start = int64_t(source) + int64_t(block.start) - fn.addr - image_base;
                const uint64_t size = uint64_t(block.end) - block.start;
                if (start < 0 || uint64_t(start) > image_size || size > image_size - uint64_t(start)) {
                    complete = false;
                    continue;
                }
                ranges.emplace_back(uint32_t(start), uint32_t(uint64_t(start) + size));
            }
        }
        // The RAM-template collector can discover additional copied routines
        // absent from the cartridge dispatch roots. Their source bytes still
        // determine native code and must participate in the same guard.
        for (const auto& t : ram_templates) {
            const auto source = t.function.source_addr;
            if (source < image_base || uint64_t(source - image_base) > image_size ||
                    t.bytes.size() > image_size - uint64_t(source - image_base)) {
                complete = false;
                continue;
            }
            ranges.emplace_back(source - image_base,
                                uint32_t(source - image_base + t.bytes.size()));
        }
        for (const auto& binding : mp2k)
            if (binding.guard_size)
                ranges.emplace_back(binding.rom_offset, binding.rom_offset + binding.guard_size);
        std::sort(ranges.begin(), ranges.end());
        std::vector<std::pair<uint32_t, uint32_t>> merged;
        for (auto range : ranges) {
            if (!merged.empty() && range.first <= merged.back().second)
                merged.back().second = std::max(merged.back().second, range.second);
            else merged.push_back(range);
        }
        std::fprintf(f, "namespace {\nconst RuntimeNativeImageRange image_ranges[] = {\n");
        for (auto range : merged)
            std::fprintf(f, "{%uu, %uu},\n", range.first, range.second - range.first);
        if (merged.empty()) std::fprintf(f, "{0u, 0u},\n");
        std::fprintf(f, "};\nconst RuntimeNativeImageDependencies image_dependencies = {image_ranges, %zuu, %s};\n",
                     merged.size(), complete ? "true" : "false");
        if (names.table_symbol == "kDispatchTable")
            std::fprintf(f, "struct RegisterImageDependencies { RegisterImageDependencies() { runtime_register_native_image_dependencies(&image_dependencies); } } register_image_dependencies;\n");
        std::fprintf(f, "} // namespace\n");
    }
    if (!ram_templates.empty()) {
        std::fprintf(f, "\n#include \"runtime_arm.h\"\nnamespace {\n");
        struct RamEntry { uint64_t key; uint32_t index, offset; };
        std::vector<RamEntry> ram_entries;
        for (std::size_t i = 0; i < ram_templates.size(); ++i) {
            const auto& t = ram_templates[i];
            const bool has_masks=!t.masks.empty() && t.masks.size()==t.bytes.size();
            if (has_masks) {
                std::fprintf(f,"const uint8_t ram_masks_%zu[] = {",i);
                for (uint8_t b : t.masks) std::fprintf(f,"%uu,",unsigned(b));
                std::fprintf(f,"};\n");
            }
            if (guard_source_valid[i] && !t.initializer_words.empty()) {
                std::fprintf(f,"const RuntimeNativeRamInitializerWord ram_initializer_words_%zu[] = {\n",i);
                for (const auto& patch:t.initializer_words)
                    std::fprintf(f,"{%uu, 0x%08Xu, 0x%08Xu},\n",patch.offset,patch.expected,patch.replacement);
                std::fprintf(f,"};\n");
            }
            const bool thumb = t.function.mode == CpuMode::Thumb;
            const uint32_t step = thumb ? 2u : 4u;
            for (uint32_t offset = 0; offset+step <= t.bytes.size(); offset += step) {
                uint32_t opcode = 0;
                for (uint32_t b = 0; b < step; ++b)
                    opcode |= uint32_t(t.bytes[offset+b] &
                        (has_masks ? t.masks[offset+b] : 0xFFu)) << (8u*b);
                ram_entries.push_back({(uint64_t(opcode)<<1)|unsigned(thumb),
                                       uint32_t(i), offset});
            }
        }
        std::fprintf(f, "const RuntimeNativeRamTemplate ram_templates[] = {\n");
        for (std::size_t i = 0; i < ram_templates.size(); ++i) {
            const auto& t = ram_templates[i];
            const auto masks=t.masks.empty() || t.masks.size()!=t.bytes.size()
                ? std::string("nullptr") : "ram_masks_"+std::to_string(i);
            const auto patches=guard_source_valid[i] && !t.initializer_words.empty()
                ? "ram_initializer_words_"+std::to_string(i) : std::string("nullptr");
            if (guard_source_valid[i])
                std::fprintf(f, "/* Immutable source guard %zu: offset=0x%08X, size=%zu, image_sha1=%s */\n",
                    i, t.function.source_addr - image_base, t.bytes.size(), guard_image_sha1.c_str());
            else std::fprintf(f,"/* Unbound source guard %zu: size=%zu */\n",i,t.bytes.size());
            const auto hash=guard_source_valid[i] ? "\""+guard_image_sha1+"\"" : std::string("nullptr");
            std::fprintf(f, "{nullptr, %zuu, %uu, %s, %s, %s, %uu, %zuu, %s, %s, %zuu},\n",
                t.bytes.size(), t.function.mode == CpuMode::Thumb ? 1u : 0u,
                t.function.name.c_str(),t.cart_function.name.empty()
                    ? "nullptr" : t.cart_function.name.c_str(),masks.c_str(),
                guard_source_valid[i] ? t.function.source_addr-image_base : 0u,
                guard_source_valid[i] ? image_size : 0u,hash.c_str(),patches.c_str(),
                guard_source_valid[i] ? t.initializer_words.size() : 0u);
        }
        std::fprintf(f, "};\nconst RuntimeNativeRamEntry ram_entries[] = {\n");
        std::sort(ram_entries.begin(), ram_entries.end(), [&](const auto& a, const auto& b) {
            if (a.key != b.key) return a.key < b.key;
            const auto as = ram_templates[a.index].bytes.size();
            const auto bs = ram_templates[b.index].bytes.size();
            if (as != bs) return as > bs;
            if (a.index != b.index) return a.index < b.index;
            return a.offset < b.offset;
        });
        for (const auto& e : ram_entries)
            std::fprintf(f, "{0x%llXull, %uu, %uu},\n",
                         static_cast<unsigned long long>(e.key), e.index, e.offset);
        if (names.table_symbol == "kDispatchTable") {
            std::fprintf(f,
                "};\nstruct RegisterNativeRam { RegisterNativeRam() {\n"
                "runtime_register_native_ram_templates(ram_templates, %zuu, "
                "ram_entries, %zuu);\n} } register_native_ram;\n} // namespace\n",
                ram_templates.size(), ram_entries.size());
        } else {
            const auto prefix = names.table_symbol.substr(0,
                names.table_symbol.size() - std::string("kDispatchTable").size());
            std::fprintf(f,
                "};\n} // namespace\n"
                "extern \"C\" const RuntimeNativeProgram %skNativeProgram = {\n"
                "%s, %s, ram_templates, %zuu, ram_entries, %zuu, &image_dependencies, mp2k_bindings, %zuu, %s};\n",
                prefix.c_str(), names.table_symbol.c_str(),
                names.table_len_symbol.c_str(), ram_templates.size(), ram_entries.size(), mp2k.size(),
                guest_instruction_accounting);
        }
    }
    if (ram_templates.empty() && names.table_symbol != "kDispatchTable" &&
        names.table_symbol.find("kBiosDispatchTable") == std::string::npos) {
        const auto prefix = names.table_symbol.substr(0,
            names.table_symbol.size() - std::string("kDispatchTable").size());
        std::fprintf(f, "extern \"C\" const RuntimeNativeProgram %skNativeProgram = {"
            "%s, %s, nullptr, 0, nullptr, 0, &image_dependencies, mp2k_bindings, %zuu, %s};\n", prefix.c_str(),
            names.table_symbol.c_str(), names.table_len_symbol.c_str(), mp2k.size(),
            guest_instruction_accounting);
    }
    std::fclose(f);
    commit_generated_file(temp, path);
}

// Emit a sorted address->name map for the runtime debugger. This is what
// turns raw `pc=0x08004260` in trace dumps / dispatch-miss reports / TCP
// into `pc=0x08004260 <UpdateAnimationVariableFrames+0x10>`. Names come
// from the decomp seeds where known, else the generated tfunc_/afunc_.
// The runtime links these via WEAK externs (src/armv4t/symbol_lookup.cpp),
// so a binary without a generated map degrades gracefully to no names.
// Cart mode emits symbol_map.cpp/kGbaSymbolMap; BIOS mode emits
// bios_symbol_map.cpp/kGbaBiosSymbolMap.
void write_symbol_map(const std::string& dir,
                      const std::vector<Function>& funcs,
                      bool bios_mode,
                      const std::string& output_prefix) {
    const std::string file = output_prefix +
        (bios_mode ? "bios_symbol_map.cpp" : "symbol_map.cpp");
    const char* tab  = bios_mode ? "kGbaBiosSymbolMap" : "kGbaSymbolMap";
    const char* cnt  = bios_mode ? "kGbaBiosSymbolMapCount" : "kGbaSymbolMapCount";
    std::string path = dir + "/" + file;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "cannot write %s\n", path.c_str());
        return;
    }
    // Sort by address (ascending) so the runtime can binary-search for the
    // nearest function entry <= pc. Functions may collide at one address in
    // different modes; either name is fine for a PC->name annotation.
    std::vector<const Function*> sorted;
    sorted.reserve(funcs.size());
    for (const auto& fn : funcs) sorted.push_back(&fn);
    std::sort(sorted.begin(), sorted.end(),
              [](const Function* a, const Function* b) {
                  return a->addr < b->addr;
              });
    const char* reg = bios_mode ? "gba_symbol_register_bios"
                                 : "gba_symbol_register_cart";
    std::fprintf(f,
        "// AUTO-GENERATED by gba_recompile. DO NOT EDIT.\n"
        "// Address -> function-name map for the runtime debugger\n"
        "// (trace dumps, dispatch-miss reports, TCP `symbol`). Sorted by\n"
        "// address; the runtime binary-searches for the nearest entry <= pc.\n"
        "// A static initializer registers this table with the resolver in\n"
        "// src/armv4t/symbol_lookup.cpp (registration, not weak externs,\n"
        "// because MinGW PE-COFF weak symbols are unreliable from archives).\n\n"
        "#include <cstdint>\n\n"
        "struct GbaSymbol { uint32_t addr; const char* name; };\n"
        "extern \"C\" void %s(const GbaSymbol* tab, unsigned count);\n\n"
        "static const GbaSymbol %s[] = {\n",
        reg, tab);
    for (const Function* fn : sorted) {
        std::fprintf(f, "    {0x%08Xu, \"%s\"},\n", fn->addr, fn->name.c_str());
    }
    std::fprintf(f,
        "};\n"
        "static const unsigned %s = %zu;\n\n"
        "namespace {\n"
        "struct GbaSymbolMapInstaller {\n"
        "    GbaSymbolMapInstaller() { %s(%s, %s); }\n"
        "};\n"
        "static GbaSymbolMapInstaller g_gba_symbol_map_installer;\n"
        "}  // namespace\n",
        cnt, sorted.size(), reg, tab, cnt);
    std::fclose(f);
}

// Emit a sorted address->name map of guest DATA symbols. This is the memory
// counterpart of write_symbol_map(): it turns `addr=0x03004F32` in a trace
// dump or watchpoint report into `addr=0x03004F32 <gKeyBuf+0x2>`.
//
// Entries carry their extent, because unlike a function map a nearest-below
// lookup is not good enough here — guest memory is sparse, and the symbol
// 700 KB below an address says nothing about it. The runtime resolver only
// reports a hit inside the symbol's own bytes (see
// src/armv4t/symbol_lookup.h).
//
// Cart-only: the BIOS has no imported data symbols.
void write_data_symbol_map(const std::string& dir,
                           const std::vector<DataSymbol>& syms,
                           const std::string& output_prefix) {
    const std::string path =
        dir + "/" + output_prefix + "data_symbol_map.cpp";
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "cannot write %s\n", path.c_str());
        return;
    }
    // Sort by address, then by descending size so a nested symbol never
    // hides the enclosing one's start, and dedupe exact addresses (a decomp
    // commonly declares several names for one address).
    std::vector<const DataSymbol*> sorted;
    sorted.reserve(syms.size());
    for (const auto& s : syms) sorted.push_back(&s);
    std::sort(sorted.begin(), sorted.end(),
              [](const DataSymbol* a, const DataSymbol* b) {
                  if (a->addr != b->addr) return a->addr < b->addr;
                  return a->size > b->size;
              });
    sorted.erase(std::unique(sorted.begin(), sorted.end(),
                             [](const DataSymbol* a, const DataSymbol* b) {
                                 return a->addr == b->addr;
                             }),
                 sorted.end());
    std::fprintf(f,
        "// AUTO-GENERATED by gba_recompile. DO NOT EDIT.\n"
        "// Address -> data-symbol map for the runtime debugger (trace\n"
        "// dumps, watchpoint reports, TCP `symbol`). Sorted by address;\n"
        "// each entry carries its extent so a lookup only resolves inside\n"
        "// the symbol's own bytes. A static initializer registers the\n"
        "// table with the resolver in src/armv4t/symbol_lookup.cpp\n"
        "// (registration, not weak externs, because MinGW PE-COFF weak\n"
        "// symbols are unreliable from archives).\n\n"
        "#include <cstdint>\n\n"
        "struct GbaDataSymbol { uint32_t addr; uint32_t size; "
        "const char* name; };\n"
        "extern \"C\" void gba_data_symbol_register_cart(\n"
        "    const GbaDataSymbol* tab, unsigned count);\n\n"
        "static const GbaDataSymbol kGbaDataSymbolMap[] = {\n");
    for (const DataSymbol* s : sorted) {
        std::fprintf(f, "    {0x%08Xu, 0x%Xu, \"%s\"},\n",
                     s->addr, s->size, s->name.c_str());
    }
    std::fprintf(f,
        "};\n"
        "static const unsigned kGbaDataSymbolMapCount = %zu;\n\n"
        "namespace {\n"
        "struct GbaDataSymbolMapInstaller {\n"
        "    GbaDataSymbolMapInstaller() {\n"
        "        gba_data_symbol_register_cart(kGbaDataSymbolMap,\n"
        "                                      kGbaDataSymbolMapCount);\n"
        "    }\n"
        "};\n"
        "static GbaDataSymbolMapInstaller g_gba_data_symbol_map_installer;\n"
        "}  // namespace\n",
        sorted.size());
    std::fclose(f);
    std::printf("==> wrote %s (%zu data symbols)\n", path.c_str(),
                sorted.size());
}

uint64_t stable_shard_hash(const Function& fn) {
    uint64_t x = (static_cast<uint64_t>(fn.addr) << 1u) |
        (fn.mode == CpuMode::Thumb ? 1u : 0u);
    x ^= x >> 30u;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27u;
    x *= 0x94D049BB133111EBull;
    return x ^ (x >> 31u);
}

bool files_equal(const std::string& a, const std::string& b) {
    std::error_code ec;
    if (!std::filesystem::exists(a, ec) ||
        std::filesystem::file_size(a, ec) !=
            std::filesystem::file_size(b, ec)) {
        return false;
    }
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    char ba[64 * 1024], bb[64 * 1024];
    while (fa && fb) {
        fa.read(ba, sizeof(ba));
        fb.read(bb, sizeof(bb));
        const auto na = fa.gcount();
        const auto nb = fb.gcount();
        if (na != nb || std::memcmp(ba, bb, static_cast<std::size_t>(na)) != 0)
            return false;
    }
    return true;
}

void commit_generated_file(const std::string& temp,
                           const std::string& path) {
    std::error_code ec;
    if (files_equal(temp, path)) {
        std::filesystem::remove(temp, ec);
        return;
    }
    std::filesystem::remove(path, ec);
    ec.clear();
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        std::fprintf(stderr, "cannot replace %s: %s\n",
                     path.c_str(), ec.message().c_str());
    }
}

void write_body(const std::string& dir,
                const std::vector<Function>& funcs,
                const std::vector<gbarecomp::RamCodeTemplate>& ram_templates,
                const uint8_t* rom, std::size_t rom_size,
                uint32_t rom_base,
                const OutputNames& names,
                uint32_t shard_count,
                const std::unordered_set<uint32_t>*
                    alu_immediate_override_pcs,
                const std::unordered_set<uint64_t>* mod_function_hook_keys,
                bool native_regions, bool block_cpu_timing) {
    std::unordered_map<uint64_t, std::string> name_by_key;
    const bool mutable_cartridge=std::any_of(ram_templates.begin(),ram_templates.end(),
        [](const auto& t) { return !t.cart_function.name.empty(); });
    for (const auto& fn : funcs) {
        const auto region=fn.addr>>24;
        if (region==2u || region==3u || (mutable_cartridge &&
            region>=8u && region<=13u && (fn.addr & 0x01FFFFFFu)<0x2000u))
            continue; // mutable targets must pass byte verification at dispatch
        uint64_t key = (static_cast<uint64_t>(fn.addr) << 1u) |
            (fn.mode == CpuMode::Thumb ? 1u : 0u);
        name_by_key[key] = fn.name;
    }

    const std::string body_name = names.body;
    const std::string suffix = ".cpp";
    const std::string stem = body_name.size() > suffix.size() &&
            body_name.compare(body_name.size() - suffix.size(), suffix.size(),
                              suffix) == 0
        ? body_name.substr(0, body_name.size() - suffix.size())
        : body_name;

    std::unordered_set<std::string> expected;
    for (uint32_t shard = 0; shard < shard_count; ++shard) {
        char filename[128];
        if (shard_count == 1) {
            std::snprintf(
                filename, sizeof(filename), "%s", names.body.c_str());
        } else {
            std::snprintf(filename, sizeof(filename), "%s_%03u.cpp",
                          stem.c_str(), shard);
        }
        expected.insert(filename);
        const std::string path = dir + "/" + filename;
        const std::string temp = path + ".tmp";
        std::FILE* f = std::fopen(temp.c_str(), "wb");
        if (!f) {
            std::fprintf(stderr, "cannot write %s\n", temp.c_str());
            continue;
        }
        std::fprintf(f,
        "// AUTO-GENERATED by gba_recompile. DO NOT EDIT.\n"
        "// Deterministic guest-code shard %u of %u.\n"
        "//\n"
        "// Each guest function is lowered to a void C function whose\n"
        "// body operates on g_cpu, bus_*, arm_shift_*, arm_set_*, and\n"
        "// runtime_dispatch (see src/armv4t/runtime_arm.h). A dispatch\n"
        "// MISS self-heals (interpreter bridge + on-the-fly recompile +\n"
        "// loud log); an IrOp the codegen can't yet lower is a codegen\n"
        "// gap (NOT a miss) and aborts via runtime_unimplemented_op.\n"
        "// See PRINCIPLES.md \"Honest self-healing\" + \"Coverage\n"
        "// honesty is load-bearing\".\n\n"
        "#include \"runtime_arm.h\"\n"
        "#include \"%s\"\n\n",
        shard, shard_count, names.header.c_str());
        if(native_regions) std::fprintf(f,
            "#if defined(GBARECOMP_NATIVE_REGIONS) && defined(__cplusplus)\n"
            "#include \"runtime_native_region.h\"\n#endif\n\n");
        for (const auto& fn : funcs) {
            if (shard_count > 1 &&
                stable_shard_hash(fn) % shard_count != shard) {
                continue;
            }
        std::fprintf(f,
            "/* 0x%08X  mode=%s  end=0x%08X  branches=%zu%s */\n"
            "void %s(void) {\n",
            fn.addr,
            fn.mode == CpuMode::Thumb ? "thumb" : "arm",
            fn.end_addr,
            fn.direct_branch_targets.size(),
            fn.has_indirect_transfer ? "  indirect" : "",
            fn.name.c_str());
        emit_function_body(f, fn, rom, rom_size, rom_base, name_by_key,
                           alu_immediate_override_pcs,
                           mod_function_hook_keys,native_regions,block_cpu_timing);
        std::fprintf(f, "}\n\n");
        }
        const std::unordered_map<uint64_t, std::string> no_direct_names;
        for (std::size_t i = shard; i < ram_templates.size(); i += shard_count) {
            const auto& t = ram_templates[i];
            std::fprintf(f, "/* Byte-verified ROM copy from 0x%08X */\n"
                            "void %s(void) {\n", t.function.source_addr,
                            t.function.name.c_str());
            const auto body = emit_function_body_str(t.function, t.bytes.data(), t.bytes.size(),
                t.function.source_addr, no_direct_names, alu_immediate_override_pcs, mod_function_hook_keys, true,
                false, block_cpu_timing);
            std::fwrite(body.data(), 1, body.size(), f);
            std::fprintf(f, "}\n\n");
            if (!t.cart_function.name.empty()) {
                std::fprintf(f,"void %s(void) {\n",t.cart_function.name.c_str());
                const auto cart_body=emit_function_body_str(t.cart_function,t.bytes.data(),t.bytes.size(),
                    t.cart_function.source_addr,no_direct_names,alu_immediate_override_pcs,mod_function_hook_keys,true,
                    false,block_cpu_timing);
                std::fwrite(cart_body.data(),1,cart_body.size(),f);
                std::fprintf(f,"}\n\n");
            }
        }
        std::fclose(f);
        commit_generated_file(temp, path);
    }

    // Remove legacy/stale body units so a CMake glob cannot link duplicate
    // definitions after changing shard counts.
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) continue;
        const std::string filename = entry.path().filename().string();
        const bool legacy = filename == body_name;
        const std::string shard_prefix = stem + "_";
        const std::size_t digits_begin = shard_prefix.size();
        const bool shard =
            filename.size() == shard_prefix.size() + 3 + suffix.size() &&
            filename.compare(0, shard_prefix.size(), shard_prefix) == 0 &&
            filename.compare(filename.size() - suffix.size(), suffix.size(),
                             suffix) == 0 &&
            std::all_of(filename.begin() + digits_begin,
                        filename.begin() + digits_begin + 3,
                        [](char c) { return c >= '0' && c <= '9'; });
        if ((legacy || shard) && expected.count(filename) == 0) {
            std::filesystem::remove(entry.path(), ec);
            ec.clear();
        }
    }
}

bool validate_thumb_alu_immediate_override_sites(
        const Config& cfg, const std::vector<Function>& funcs,
        const uint8_t* rom, std::size_t rom_size, uint32_t rom_base) {
    auto is_data_processing = [](armv4t::IrOp op) {
        switch (op) {
            case armv4t::IrOp::AND: case armv4t::IrOp::EOR:
            case armv4t::IrOp::SUB: case armv4t::IrOp::RSB:
            case armv4t::IrOp::ADD: case armv4t::IrOp::ADC:
            case armv4t::IrOp::SBC: case armv4t::IrOp::RSC:
            case armv4t::IrOp::TST: case armv4t::IrOp::TEQ:
            case armv4t::IrOp::CMP: case armv4t::IrOp::CMN:
            case armv4t::IrOp::ORR: case armv4t::IrOp::MOV:
            case armv4t::IrOp::BIC: case armv4t::IrOp::MVN:
                return true;
            default:
                return false;
        }
    };

    for (const auto& entry : cfg.thumb_alu_immediate_overrides) {
        const Function* owner = nullptr;
        for (const auto& fn : funcs) {
            if (fn.mode == CpuMode::Thumb && entry.addr >= fn.addr &&
                entry.addr < fn.end_addr) {
                owner = &fn;
                break;
            }
        }
        if (!owner) {
            std::fprintf(stderr,
                "ERROR: [[thumb_alu_immediate_override]] 0x%08X is not "
                "present in a statically emitted THUMB function\n",
                entry.addr);
            return false;
        }

        const uint32_t source_start = owner->source_addr
            ? owner->source_addr : owner->addr;
        const int64_t source_pc = static_cast<int64_t>(source_start) +
            (static_cast<int64_t>(entry.addr) - owner->addr);
        if (source_pc < static_cast<int64_t>(rom_base) ||
            static_cast<uint64_t>(source_pc - rom_base) + 2u > rom_size) {
            std::fprintf(stderr,
                "ERROR: [[thumb_alu_immediate_override]] 0x%08X has no "
                "immutable source bytes in its static host function\n",
                entry.addr);
            return false;
        }
        const std::size_t off =
            static_cast<std::size_t>(source_pc - rom_base);
        const uint16_t hw = static_cast<uint16_t>(rom[off]) |
            (static_cast<uint16_t>(rom[off + 1]) << 8);
        const armv4t::Instr ins =
            armv4t::ThumbDecoder::decode(hw, entry.addr);
        if (ins.is_undefined || !is_data_processing(ins.op) ||
            ins.op2.kind != armv4t::Op2::Kind::Imm) {
            std::fprintf(stderr,
                "ERROR: [[thumb_alu_immediate_override]] 0x%08X does not "
                "decode as a THUMB ALU-immediate instruction (%s)\n",
                entry.addr, armv4t::format_ir(ins).c_str());
            return false;
        }
    }
    return true;
}

bool validate_alu_immediate_override_sites(
        const Config& cfg, const std::vector<Function>& funcs,
        const uint8_t* rom, std::size_t rom_size, uint32_t rom_base) {
    auto is_data_processing = [](armv4t::IrOp op) {
        switch (op) {
            case armv4t::IrOp::AND: case armv4t::IrOp::EOR:
            case armv4t::IrOp::SUB: case armv4t::IrOp::RSB:
            case armv4t::IrOp::ADD: case armv4t::IrOp::ADC:
            case armv4t::IrOp::SBC: case armv4t::IrOp::RSC:
            case armv4t::IrOp::TST: case armv4t::IrOp::TEQ:
            case armv4t::IrOp::CMP: case armv4t::IrOp::CMN:
            case armv4t::IrOp::ORR: case armv4t::IrOp::MOV:
            case armv4t::IrOp::BIC: case armv4t::IrOp::MVN:
                return true;
            default:
                return false;
        }
    };

    for (const auto& entry : cfg.alu_immediate_overrides) {
        const Function* owner = nullptr;
        for (const auto& fn : funcs) {
            const uint32_t step = fn.mode == CpuMode::Thumb ? 2u : 4u;
            if (entry.addr >= fn.addr && entry.addr < fn.end_addr &&
                (entry.addr % step) == 0) {
                owner = &fn;
                break;
            }
        }
        if (!owner) {
            std::fprintf(stderr,
                "ERROR: [[alu_immediate_override]] 0x%08X is not present "
                "in a statically emitted function\n", entry.addr);
            return false;
        }

        const uint32_t source_start = owner->source_addr
            ? owner->source_addr : owner->addr;
        const int64_t source_pc = static_cast<int64_t>(source_start) +
            (static_cast<int64_t>(entry.addr) - owner->addr);
        const uint32_t width = owner->mode == CpuMode::Thumb ? 2u : 4u;
        if (source_pc < static_cast<int64_t>(rom_base) ||
            static_cast<uint64_t>(source_pc - rom_base) + width > rom_size) {
            std::fprintf(stderr,
                "ERROR: [[alu_immediate_override]] 0x%08X has no immutable "
                "source bytes in its static host function\n", entry.addr);
            return false;
        }
        const std::size_t off =
            static_cast<std::size_t>(source_pc - rom_base);
        armv4t::Instr ins;
        if (owner->mode == CpuMode::Thumb) {
            const uint16_t hw = static_cast<uint16_t>(rom[off]) |
                (static_cast<uint16_t>(rom[off + 1]) << 8);
            ins = armv4t::ThumbDecoder::decode(hw, entry.addr);
        } else {
            const uint32_t word = static_cast<uint32_t>(rom[off]) |
                (static_cast<uint32_t>(rom[off + 1]) << 8) |
                (static_cast<uint32_t>(rom[off + 2]) << 16) |
                (static_cast<uint32_t>(rom[off + 3]) << 24);
            ins = armv4t::ArmDecoder::decode(word, entry.addr);
        }
        if (ins.is_undefined || !is_data_processing(ins.op) ||
            ins.op2.kind != armv4t::Op2::Kind::Imm) {
            std::fprintf(stderr,
                "ERROR: [[alu_immediate_override]] 0x%08X does not decode "
                "as an ALU-immediate instruction (%s)\n",
                entry.addr, armv4t::format_ir(ins).c_str());
            return false;
        }
    }
    return true;
}

bool audit_mod_function_hooks(const Config& cfg,
                              const std::vector<Function>& funcs,
                              std::unordered_set<uint64_t>* matched) {
    for (const auto& hook : cfg.mod_function_hooks) {
        const uint64_t key = (static_cast<uint64_t>(hook.addr) << 1u) |
            (hook.mode == CpuMode::Thumb ? 1u : 0u);
        const auto found = std::find_if(funcs.begin(), funcs.end(),
            [&](const Function& fn) {
                return fn.addr == hook.addr && fn.mode == hook.mode;
            });
        if (found == funcs.end()) {
            std::fprintf(stderr,
                "ERROR: [[mod_function_hook]] "
                "addr=0x%08X mode=%s matched no emitted function\n",
                hook.addr, hook.mode == CpuMode::Thumb ? "thumb" : "arm");
            return false;
        }
        matched->insert(key);
    }
    if (!cfg.mod_function_hooks.empty()) {
        std::printf("[gba_recompile] mod function hooks: %zu declared, %zu matched\n",
                    cfg.mod_function_hooks.size(), matched->size());
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    Cli cli = parse_cli(argc, argv);
    if (!cli.ok) {
        print_usage();
        return cli.help_requested ? 0 : 2;
    }

    std::string err;
    const std::string& input_path = cli.bios_mode ? cli.bios_path
                                                  : cli.rom_path;
    auto rom = read_file(input_path, &err);
    if (rom.empty()) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    // ── Optional TOML config ───────────────────────────────────────
    // Per-binary configuration: manual function seeds, data-range
    // exclusions, jump tables, identity hash. See
    // docs/TOML_SCHEMA.md. When present, the binary's SHA-1 is
    // verified against [identity].sha1 before any discovery runs.
    //
    // When present, [program].load_address and [program].entry_pc
    // become the discovery base/entry. CLI --rom-base/--entry remain
    // the no-config path and quick-spike overrides.
    Config cfg;
    bool have_cfg = false;
    if (!cli.config_paths.empty()) {
        // The first --config is the base: it owns [program] and [identity],
        // and its hash is verified against the actual bytes before anything
        // else runs. Later --config paths are supplemental overlays (a
        // generated symbol import, typically) merged on top; the base wins
        // every conflict. See config.h load_config_overlay.
        if (!gbarecomp::load_config(cli.config_paths.front(), cfg)) {
            return 1;
        }
        if (!gbarecomp::verify_identity(cfg, rom.data(), rom.size())) {
            return 1;
        }
        gbarecomp::print_config_summary(cfg);
        for (std::size_t i = 1; i < cli.config_paths.size(); ++i) {
            if (!gbarecomp::load_config_overlay(cli.config_paths[i], cfg)) {
                return 1;
            }
        }
        have_cfg = true;
    }

    if (!apply_ips_overlay(cli, rom, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    const uint32_t effective_rom_base =
        have_cfg ? cfg.program.load_address : cli.rom_base;
    const uint32_t effective_entry =
        have_cfg ? cfg.program.entry_pc : cli.entry;

    FunctionFinder finder(rom.data(), rom.size(), effective_rom_base);
    if (have_cfg) {
        finder.set_speculative_literal_harvest(
            cfg.program.speculative_literal_harvest);
        finder.set_aot_scan_range(
            cfg.program.aot_scan_start, cfg.program.aot_scan_end);
        finder.set_static_resume_all(cfg.program.static_resume_all);
    }

    // ── Apply TOML config to the finder ──────────────────────────
    // Order: data_ranges + excludes first (so seed validation can
    // run against them), then jump_table expansion (which adds
    // both auto-data-ranges for the table bytes AND extra seeds),
    // then extra_func seeds.
    std::size_t jump_table_expanded_seeds = 0;
    if (have_cfg) {
        for (const auto& dr : cfg.data_ranges) {
            finder.add_data_range(dr.start, dr.end, dr.note);
        }
        for (const auto& cc : cfg.code_copies) {
            finder.add_code_copy(cc.runtime_start, cc.source_start,
                                 cc.size, cc.note);
        }
        for (const auto& ex : cfg.exclude_funcs) {
            finder.add_exclude(ex.addr, ex.reason);
        }
        for (const auto& jt : cfg.jump_tables) {
            if (jt.format == gbarecomp::JumpTableFormat::U8RelThumb ||
                jt.format == gbarecomp::JumpTableFormat::U16RelThumb) {
                if (jt.addr < effective_rom_base ||
                    static_cast<uint64_t>(jt.addr) +
                        static_cast<uint64_t>(jt.count) * jt.stride >
                        static_cast<uint64_t>(effective_rom_base) + rom.size()) {
                    std::fprintf(stderr, "Thumb relative jump_table outside ROM\n");
                    return 1;
                }
                finder.add_thumb_relative_table(jt.addr, jt.stride, jt.count, jt.base);
                jump_table_expanded_seeds += jt.count;
                continue;
            }
            // Auto-exclude the table's bytes from code decoding.
            const uint32_t table_bytes = jt.count * jt.stride;
            const uint32_t table_end = jt.addr + table_bytes;
            std::string note = "jump_table bytes";
            if (!jt.name.empty()) {
                note += " (" + jt.name + ")";
            }
            finder.add_data_range(jt.addr, table_end, note);

            // Decode each entry, expand to a seed.
            for (uint32_t i = 0; i < jt.count; ++i) {
                const uint32_t entry_pos = jt.addr + i * jt.stride;
                uint32_t target_addr = 0;
                gbarecomp::CpuMode target_mode = gbarecomp::CpuMode::Arm;
                if (jt.format == gbarecomp::JumpTableFormat::Abs32 ||
                    jt.format == gbarecomp::JumpTableFormat::PcrelArm ||
                    jt.format == gbarecomp::JumpTableFormat::PcrelThumb) {
                    const uint32_t raw = finder.read_u32_public(entry_pos);
                    switch (jt.format) {
                    case gbarecomp::JumpTableFormat::Abs32:
                        if (jt.entries_mode ==
                            gbarecomp::JumpTableEntriesMode::Auto) {
                            target_addr = raw & ~uint32_t{1};
                            target_mode = (raw & 1u)
                                ? gbarecomp::CpuMode::Thumb
                                : gbarecomp::CpuMode::Arm;
                        } else {
                            target_addr = raw;
                            target_mode = (jt.entries_mode ==
                                gbarecomp::JumpTableEntriesMode::Thumb)
                                ? gbarecomp::CpuMode::Thumb
                                : gbarecomp::CpuMode::Arm;
                        }
                        break;
                    case gbarecomp::JumpTableFormat::PcrelArm:
                        target_addr = entry_pos +
                            static_cast<int32_t>(raw);
                        target_mode = gbarecomp::CpuMode::Arm;
                        break;
                    case gbarecomp::JumpTableFormat::PcrelThumb:
                        target_addr = entry_pos +
                            static_cast<int32_t>(raw);
                        // Relative callbacks used with BX/BLX carry the
                        // THUMB-state bit in the computed pointer just like
                        // absolute interworking pointers do. FunctionFinder
                        // stores normalized instruction addresses.
                        target_addr &= ~uint32_t{1};
                        target_mode = gbarecomp::CpuMode::Thumb;
                        break;
                    default: break;
                    }
                } else if (jt.format == gbarecomp::JumpTableFormat::Abs16) {
                    if (entry_pos + 2u > effective_rom_base + rom.size() ||
                        entry_pos < effective_rom_base) continue;
                    std::size_t off = entry_pos - effective_rom_base;
                    uint16_t v = static_cast<uint16_t>(rom[off])
                        | (static_cast<uint16_t>(rom[off + 1]) << 8);
                    target_addr = v;
                    target_mode = (jt.entries_mode ==
                        gbarecomp::JumpTableEntriesMode::Thumb)
                        ? gbarecomp::CpuMode::Thumb
                        : gbarecomp::CpuMode::Arm;
                }
                // Skip null/empty entries (some tables pad with zeros).
                if (target_addr == 0) continue;

                char buf[96];
                if (!jt.name.empty()) {
                    std::snprintf(buf, sizeof(buf), "%s_%02u",
                                  jt.name.c_str(), i);
                } else {
                    std::snprintf(buf, sizeof(buf),
                                  "jumptab_%08X_%02u", jt.addr, i);
                }
                finder.add_seed(FunctionSeed{
                    target_addr, target_mode, std::string(buf)});
                ++jump_table_expanded_seeds;
            }
        }
        for (const auto& ef : cfg.extra_funcs) {
            FunctionSeed seed{ef.addr, ef.mode, ef.name};
            seed.source_addr = ef.source_addr;
            seed.alias_candidate = ef.resume;  // interior/resume seed -> alias
            finder.add_seed(seed);
        }
        for (const auto& rr : cfg.resume_ranges) {
            const uint32_t step = rr.mode == CpuMode::Thumb ? 2u : 4u;
            finder.add_seed(FunctionSeed{rr.start, rr.mode, {}});
            for (uint32_t pc = rr.start + step; pc < rr.end; pc += step) {
                FunctionSeed seed{pc, rr.mode, {}};
                seed.alias_candidate = true;
                finder.add_seed(seed);
            }
        }
    }

    if (cli.bios_mode) {
        // GBA BIOS exception vector layout (ARM ARM A2.6):
        //   0x00 reset       — power-on entry
        //   0x04 undef       — undefined-instruction trap (skipped)
        //   0x08 SWI         — software interrupt
        //   0x0C prefetch    — prefetch abort (skipped)
        //   0x10 data        — data abort (skipped)
        //   0x14 reserved    — (skipped)
        //   0x18 IRQ         — IRQ entry
        //   0x1C FIQ         — FIQ entry (skipped — GBA doesn't use FIQ)
        // All vectors are ARM-state. Each is a single B instruction
        // whose target the function-finder follows, so we don't need
        // to seed the actual handler bodies.
        finder.add_seed(FunctionSeed{0x00000000u, CpuMode::Arm,
                                      "bios_reset_vector"});
        finder.add_seed(FunctionSeed{0x00000008u, CpuMode::Arm,
                                      "bios_swi_vector"});
        finder.add_seed(FunctionSeed{0x00000018u, CpuMode::Arm,
                                      "bios_irq_vector"});
        std::printf("==> BIOS mode: rom_base=0x00000000 size=%zu seeds=3\n",
                    rom.size());
    } else {
        auto seeds = load_symbols(cli.symbols_path);
        std::printf("==> loaded %zu seed symbols from %s\n",
                    seeds.size(),
                    cli.symbols_path.empty() ? "(none)"
                                              : cli.symbols_path.c_str());
        finder.add_seed(FunctionSeed{effective_entry, CpuMode::Arm,
                                      "start_vector"});
        for (const auto& s : seeds) finder.add_seed(s);
    }
    finder.run(cli.max_functions);

    // Control-flow into a data_range. Two very different cases:
    //
    //  * AUTHORITATIVE range (readelf [[data_range]] or a manual
    //    [[jump_table]] hint): the operator asserted these bytes are data,
    //    so flow into them is a genuine contradiction — HARD ERROR, and the
    //    human must resolve it (shrink the range / exclude the caller).
    //
    //  * AUTO jump_table (the finder's own speculative abs32-table guess):
    //    real code can never branch *into* a true code-pointer table, so a
    //    collision here is proof the guess mis-modeled some packed/offset
    //    THUMB switch (e.g. LeafGreen rev1 @ 0x0801A8E8 — 48 case handlers
    //    that each branch to a shared address inside the table bytes, which
    //    readelf confirms ARE data). The data_range itself is correct; only
    //    the decoded branches are artifacts. Downgrade to a WARNING: keep
    //    the bytes as data and let the residual indirect branches resolve
    //    through the runtime's honest self-heal path. Never a build failure.
    const auto& cols = finder.collisions();
    std::size_t fatal = 0, auto_jt = 0;
    for (const auto& c : cols) {
        if (c.range_note == "auto jump_table") ++auto_jt; else ++fatal;
    }
    if (auto_jt > 0) {
        std::fprintf(stderr,
            "WARNING: %zu control-flow entries into an auto-detected "
            "jump_table (mis-modeled switch; bytes kept as data, residual "
            "branches self-heal at runtime). Sample:\n", auto_jt);
        std::size_t shown = 0;
        for (const auto& c : cols) {
            if (c.range_note != "auto jump_table") continue;
            if (shown++ >= 3) break;
            std::fprintf(stderr,
                "  [0x%08X,0x%08X) auto jump_table <- 0x%08X via %s",
                c.range_start, c.range_end, c.flow_target_addr,
                c.flow_origin_kind.c_str());
            if (c.flow_origin_addr != 0)
                std::fprintf(stderr, " in fn 0x%08X", c.flow_origin_addr);
            std::fprintf(stderr, "\n");
        }
    }
    if (fatal > 0) {
        std::fprintf(stderr,
            "ERROR: %zu control-flow entries into [[data_range]]\n", fatal);
        for (const auto& c : cols) {
            if (c.range_note == "auto jump_table") continue;
            std::fprintf(stderr,
                "  data_range [0x%08X, 0x%08X)%s%s\n"
                "    entered at 0x%08X via %s",
                c.range_start, c.range_end,
                c.range_note.empty() ? "" : "  ",
                c.range_note.c_str(),
                c.flow_target_addr, c.flow_origin_kind.c_str());
            if (!c.flow_origin_name.empty()) {
                std::fprintf(stderr, " \"%s\"", c.flow_origin_name.c_str());
            }
            if (c.flow_origin_addr != 0) {
                std::fprintf(stderr, " in function at 0x%08X",
                             c.flow_origin_addr);
            }
            std::fprintf(stderr, "\n");
        }
        std::fprintf(stderr,
            "Resolve by either:\n"
            "  - shrinking/removing the [[data_range]] covering the "
            "target, or\n"
            "  - marking the offending caller with "
            "[[exclude_func]] if it's a false-positive function.\n");
        return 1;
    }

    const auto& funcs = finder.functions();
    const auto& stats = finder.stats();
    if (have_cfg && !validate_thumb_alu_immediate_override_sites(
            cfg, funcs, rom.data(), rom.size(), effective_rom_base)) {
        return 1;
    }
    if (have_cfg && !validate_alu_immediate_override_sites(
            cfg, funcs, rom.data(), rom.size(), effective_rom_base)) {
        return 1;
    }
    std::printf("==> discovered %zu functions "
                "(arm=%zu thumb=%zu indirect=%zu undefined=%zu "
                "branch_targets=%zu)\n",
                stats.functions_total, stats.functions_arm,
                stats.functions_thumb, stats.indirect_transfer_count,
                stats.undefined_instr_count,
                stats.branch_targets_discovered);

    if (have_cfg) {
        std::printf("[gba_recompile discovery summary]\n");
        std::printf("  discovered_by_walk:    %zu  finder-only\n",
                    stats.discovered_by_walk_only);
        std::printf("  redundant_manual:      %zu  in both — "
                    "TOML carries documentation value\n",
                    stats.redundant_manual);
        std::printf("  manual_seeds_only:     %zu  "
                    "would be lost without TOML\n",
                    stats.manual_seeds_only);
        std::printf("  jump_table_expanded:   %zu  "
                    "seeds from [[jump_table]] decode\n",
                    jump_table_expanded_seeds);
        std::printf("  auto_jump_tables:      %zu  (%zu targets) "
                    "auto-detected, no hint\n",
                    stats.auto_jump_tables,
                    stats.auto_jump_table_targets);
        std::printf("  jt_confirm_events:     %zu  (%zu distinct: emitted %zu, "
                    "overlap %zu, rejected %zu unsized + %zu bound-mismatch)\n",
                    stats.jt_confirmations,
                    stats.auto_jump_tables + stats.jt_overlap_suppressed +
                        stats.jt_rejected_unsized +
                        stats.jt_rejected_bound_mismatch,
                    stats.auto_jump_tables,
                    stats.jt_overlap_suppressed,
                    stats.jt_rejected_unsized,
                    stats.jt_rejected_bound_mismatch);
        std::printf("  literal_pool_seeds:    %zu kept / %zu PC-rel "
                    "literals (speculative code-pointer harvest)\n",
                    stats.literal_pool_seeds_kept,
                    stats.literal_pool_words_seen);
        std::printf("  aot_scan_seeds:        %zu table prologues + %zu "
                    "address-taken leaves from %zu pointer tables; "
                    "%zu code-copy prologues\n",
                    stats.aot_prologue_seeds,
                    stats.aot_pointer_seeds,
                    stats.aot_pointer_tables,
                    stats.aot_code_copy_seeds);
        std::printf("  aot_callbacks:         %zu seeds; %zu referenced descriptors\n",
                    stats.aot_callback_seeds, stats.aot_callback_objects);
        std::printf("  data_ranges_honored:   %zu\n",
                    cfg.data_ranges.size() + cfg.jump_tables.size());
        std::printf("  code_copies:           %zu\n",
                    cfg.code_copies.size());
        std::printf("  midfn_aliases:         %zu entries -> %zu hosts "
                    "(rolled-up interior resume points)\n",
                    stats.alias_entries_total, stats.alias_hosts_total);
        std::printf("  excluded:              %zu\n",
                    stats.excluded_count);
        std::printf("  TOTAL emitted:         %zu\n",
                    stats.functions_total);
        // Per-table dump so the auto-detected bases can be diffed
        // against the manual ground-truth set (MC-HP-000 validation).
        for (const auto& jt : finder.auto_jump_tables()) {
            std::printf("  auto_jt 0x%08X count=%u stride=%u site=0x%08X "
                        "%s %s\n",
                        jt.base, jt.count, jt.stride, jt.site_pc,
                        jt.interworking ? "BX" : (jt.stride < 4 ? "ADDpc" : "MOVpc"),
                        jt.bounded ? "bounded" : "walked");
        }
    }
    // Flush the discovery summary now so it's observable before the
    // (much slower) codegen pass — lets a measurement run read the
    // numbers without waiting for full generation.
    std::fflush(stdout);

    // Make sure the output dir exists.
#ifdef _WIN32
    std::string mkdir_cmd = "cmd /c mkdir \"" + cli.out_dir + "\" 2>nul";
#else
    std::string mkdir_cmd = "mkdir -p \"" + cli.out_dir + "\"";
#endif
    std::system(mkdir_cmd.c_str());

    // Sanitize function names to valid, unique, non-reserved C++ identifiers
    // before emission. Work on a copy so the finder's canonical vector (and
    // anything that consults it by reference) is untouched. The SAME sanitized
    // vector feeds every emitter, so the header decl, body def, dispatch table,
    // inter-function calls, and debug symbol map all agree on each name.
    std::vector<Function> emit_funcs = funcs;
    sanitize_function_identifiers(emit_funcs, /*prefix_guest=*/!cli.bios_mode);
    if (!cli.output_prefix.empty()) {
        for (auto& fn : emit_funcs) fn.name = cli.output_prefix + fn.name;
    }

    OutputNames names = names_for_mode(cli.bios_mode, cli.output_prefix);
    if (cli.emit_symbol_map) {
        write_symbol_map(
            cli.out_dir, emit_funcs, cli.bios_mode, cli.output_prefix);
        // The data-symbol map is cart-only and opt-in: it needs an imported
        // symbol set, and the BIOS has none.
        if (!cli.bios_mode && !cli.data_symbols_path.empty()) {
            auto data_syms = load_data_symbols(cli.data_symbols_path);
            std::printf("==> loaded %zu data symbols from %s\n",
                        data_syms.size(), cli.data_symbols_path.c_str());
            write_data_symbol_map(
                cli.out_dir, data_syms, cli.output_prefix);
        }
    }
    const auto ram_templates = cli.bios_mode
        ? std::vector<gbarecomp::RamCodeTemplate>{}
        : gbarecomp::collect_ram_code_templates(emit_funcs, rom.data(), rom.size(),
                                               effective_rom_base, cli.output_prefix,
                                                 &finder.data_ranges(), &finder.code_copies(),
                                                 &finder.constant_code_patches());
    if (!cli.bios_mode)
        std::printf("==> native RAM copy templates: %zu\n", ram_templates.size());
    if (!cli.bios_mode)
        std::printf("==> primary finder RAM initializer sites: %zu\n",finder.constant_code_patches().size());
    write_header(cli.out_dir, emit_funcs, ram_templates, names);
    uint32_t codegen_shards = cli.codegen_shards != 0
        ? cli.codegen_shards
        : (have_cfg ? cfg.program.codegen_shards : 0u);
    if (cli.bios_mode) {
        if (codegen_shards > 1u) {
            std::fprintf(stderr,
                "warn: BIOS output is small and requires one translation "
                "unit; ignoring codegen_shards=%u\n", codegen_shards);
        }
        codegen_shards = 1u;
    } else if (codegen_shards < gbarecomp::kMinCartCodegenShards) {
        if (codegen_shards == 1u) {
            std::fprintf(stderr,
                "warn: codegen_shards=1 is no longer supported for "
                "cartridges; selecting adaptive shards\n");
        }
        codegen_shards = gbarecomp::choose_auto_codegen_shards(
            emit_funcs.size() + ram_templates.size());
    }
    if (!cli.bios_mode) {
        std::printf("==> codegen shards: %u%s\n", codegen_shards,
                    (cli.codegen_shards == 0 &&
                     (!have_cfg || cfg.program.codegen_shards < 2u))
                        ? " (adaptive)" : "");
    }
    std::unordered_set<uint32_t> alu_immediate_override_pcs;
    std::unordered_set<uint64_t> mod_function_hook_keys;
    if (have_cfg) {
        for (const auto& entry : cfg.thumb_alu_immediate_overrides) {
            alu_immediate_override_pcs.insert(entry.addr);
        }
        for (const auto& entry : cfg.alu_immediate_overrides) {
            alu_immediate_override_pcs.insert(entry.addr);
        }
        if (!audit_mod_function_hooks(cfg, emit_funcs,
                                      &mod_function_hook_keys)) {
            return 1;
        }
    }
    write_body(cli.out_dir, emit_funcs, ram_templates, rom.data(), rom.size(), effective_rom_base,
               names, codegen_shards,
               alu_immediate_override_pcs.empty()
                   ? nullptr : &alu_immediate_override_pcs,
               mod_function_hook_keys.empty()
                   ? nullptr : &mod_function_hook_keys,cli.native_regions,cli.block_cpu_timing);
    write_dispatch_table(cli.out_dir, emit_funcs, ram_templates, names, effective_rom_base, rom.size(), rom.data());
    std::printf("==> wrote %s/{%s, %s%s, %s}\n",
                cli.out_dir.c_str(),
                names.header.c_str(),
                codegen_shards == 1u ? names.body.c_str() : "shards=",
                codegen_shards == 1u ? "" : std::to_string(codegen_shards).c_str(),
                names.dispatch.c_str());

    return 0;
}

#pragma once

#include <stdint.h>
#include "../gba/foreign_obj_focus.h"
#include "../gba/foreign_screen_overlay.h"

#ifdef __cplusplus
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "codebreaker.h"
#include "../gba/sha1.h"

struct RecompLauncherCModProvider;

namespace gbarecomp {

// Load the package catalog rooted at <exe>/mods for one verified game.
// An optional separate state_root holds writable selections only; bundled
// packages and resource lookup stay under root.
bool mod_runtime_initialize(const std::filesystem::path& root,
                            const std::string& game_id,
                            const std::string& rom_sha1,
                            std::string* error = nullptr,
                            const std::filesystem::path& state_root = {});

// Validate and persist the staged feature selections for the selected ROM.
bool mod_runtime_commit(const std::filesystem::path& rom_path = {},
                        std::string* error = nullptr);

// Reset game-owned mod state, then invoke the committed trusted plugins.
void mod_runtime_activate_plugins();

// Whether an enabled mod requests a one-time backup before a native save.
bool mod_runtime_save_backup();
// A title correcting incompatible progress on load can use the same guard.
void mod_runtime_request_save_backup();
bool mod_runtime_feature_enabled(const char* package_id, const char* feature_id);

const RecompLauncherCModProvider* mod_runtime_launcher_provider();

// Returns the locally-selected, hash-verified path for an asset declared by
// an enabled package after a successful commit. The pointer is owned by the
// mod runtime and remains valid until its next initialize/commit cycle.
const char* mod_runtime_required_asset_path(const std::string& package_id,
                                            const std::string& asset_id);

struct ModAssetMember {
    const char* name = nullptr;
    std::size_t size = 0;
    const char* sha1 = nullptr;
};
// Read an enabled, committed required asset, revalidating its manifest identity.
// An optional exact ZIP member is extracted transiently, size/hash checked and
// removed. Inputs are read-only; failure leaves the caller's bytes unchanged.
bool mod_runtime_read_required_asset(const std::string& package_id,
    const std::string& asset_id, std::vector<std::uint8_t>* bytes,
    std::string* error = nullptr, const ModAssetMember* member = nullptr);

struct ModIpsRecord {
    std::size_t offset;
    std::vector<std::uint8_t> bytes;
};
// Pure portable patch-plan helpers are inline so standalone data adapters do
// not need to link the UI/catalog runtime. No title data is compiled here.
inline bool decode_mod_ips(const std::vector<std::uint8_t>& input,
    std::size_t image_size, std::vector<ModIpsRecord>* output, const char** error) {
    const auto fail = [&](const char* message) { if (error) *error = message; return false; };
    if (error) *error = nullptr;
    if (!output || image_size > 32u * 1024u * 1024u || input.size() < 8 ||
        std::memcmp(input.data(), "PATCH", 5)) return fail("Invalid IPS patch header");
    std::vector<ModIpsRecord> parsed;
    std::size_t at = 5, decoded = 0;
    const auto word = [&](std::size_t p) { return unsigned(input[p]) * 256u + input[p + 1]; };
    for (;;) {
        if (input.size() - at < 3) return fail("Truncated IPS patch");
        if (!std::memcmp(input.data() + at, "EOF", 3)) {
            if (at + 3 != input.size()) return fail("IPS patch cannot resize the cartridge");
            break;
        }
        if (input.size() - at < 5) return fail("Truncated IPS patch record");
        const std::size_t offset = (std::size_t(input[at]) << 16) |
            (std::size_t(input[at + 1]) << 8) | input[at + 2];
        std::size_t count = word(at + 3);
        at += 5;
        const bool literal = count != 0;
        if (!literal) {
            if (input.size() - at < 3 || !(count = word(at))) return fail("Invalid IPS repeat");
        } else if (count > input.size() - at) return fail("Truncated IPS patch data");
        if (offset > image_size || count > image_size - offset)
            return fail("IPS patch exceeds the cartridge");
        if (count > image_size - decoded || parsed.size() >= 65536)
            return fail("IPS patch has too much decoded data");
        ModIpsRecord record{offset, {}};
        if (literal) {
            record.bytes.assign(input.begin() + at, input.begin() + at + count);
            at += count;
        } else {
            record.bytes.assign(count, input[at + 2]);
            at += 3;
        }
        decoded += count;
        parsed.push_back(std::move(record));
    }
    // IPS records are ordered: a later author record may replace an earlier
    // one. Resolve that sequence into disjoint spans before combining patches.
    struct Edge { std::size_t offset, record; bool begin; };
    std::vector<Edge> edges;
    for (std::size_t i = 0; i < parsed.size(); ++i) {
        edges.push_back({parsed[i].offset, i, true});
        edges.push_back({parsed[i].offset + parsed[i].bytes.size(), i, false});
    }
    std::sort(edges.begin(), edges.end(), [](const auto& a, const auto& b) { return a.offset < b.offset; });
    std::set<std::size_t> active;
    std::vector<ModIpsRecord> normalized;
    for (std::size_t edge = 0; edge < edges.size();) {
        const auto offset = edges[edge].offset;
        do {
            const auto& current = edges[edge++];
            if (current.begin) active.insert(current.record);
            else active.erase(current.record);
        } while (edge < edges.size() && edges[edge].offset == offset);
        if (edge == edges.size() || active.empty()) continue;
        const auto& source = parsed[*active.rbegin()];
        const auto begin = source.bytes.begin() + (offset - source.offset);
        const auto end = begin + (edges[edge].offset - offset);
        if (normalized.empty() || normalized.back().offset + normalized.back().bytes.size() != offset)
            normalized.push_back({offset, {}});
        normalized.back().bytes.insert(normalized.back().bytes.end(), begin, end);
    }
    if (output->size() > 65536 || normalized.size() > 65536 - output->size())
        return fail("Combined IPS plan has too many records");
    output->insert(output->end(), std::make_move_iterator(normalized.begin()), std::make_move_iterator(normalized.end()));
    return true;
}

inline bool apply_mod_ips(std::uint8_t* image, std::size_t image_size,
    const std::vector<std::vector<std::uint8_t>>& patches,
    const char* original_sha1, const char* prepared_sha1, const char** error) {
    const auto fail = [&](const char* message) { if (error) *error = message; return false; };
    if (error) *error = nullptr;
    if (!image || image_size < 0xC0 || image_size > 32u * 1024u * 1024u ||
        !original_sha1 || gba::sha1(image, image_size).hex() != original_sha1)
        return fail("The patches require the supported original cartridge");
    if (patches.empty() || patches.size() > 16) return fail("Invalid IPS patch selection");
    std::vector<ModIpsRecord> plan;
    for (const auto& patch : patches)
        if (!decode_mod_ips(patch, image_size, &plan, error)) return false;
    std::sort(plan.begin(), plan.end(), [](const auto& a, const auto& b) { return a.offset < b.offset; });
    for (std::size_t i = 1; i < plan.size(); ++i)
        if (plan[i - 1].offset + plan[i - 1].bytes.size() > plan[i].offset)
            return fail("Selected IPS patches overlap");
    std::vector<std::uint8_t> prepared(image, image + image_size);
    for (const auto& record : plan)
        std::memcpy(prepared.data() + record.offset, record.bytes.data(), record.bytes.size());
    if (prepared_sha1 && *prepared_sha1 && gba::sha1(prepared.data(), prepared.size()).hex() != prepared_sha1)
        return fail("The patched cartridge does not match its native program");
    // This is the caller's private preparation buffer. The existing runtime
    // publishes its diff through rmod_apply with expected-byte claims and a
    // plan fingerprint; no device-visible image is written by this helper.
    for (const auto& record : plan)
        std::memcpy(image + record.offset, prepared.data() + record.offset, record.bytes.size());
    return true;
}


// Declarative cheats ([[cheat]] records, docs/MOD_PACKAGES.md). The committed
// set is the enabled cheat features of the last successful commit; it is
// empty until a commit, after initialize, and whenever the catalog is not
// loaded at all (netplay never loads it). The runner calls
// mod_runtime_run_cheats once per guest frame only while the count is
// non-zero, so a session without enabled cheats is byte-identical to stock.
std::size_t mod_runtime_committed_cheat_count();
std::vector<std::string> mod_runtime_committed_cheat_names();
std::vector<codebreaker::NamedProgram> mod_runtime_committed_cheat_programs();
void mod_runtime_run_cheats(const codebreaker::Memory& memory);

}  // namespace gbarecomp
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*GBAModActivationCallback)(void);

int gba_mod_register_activation_plugin(const char* id,
                                       GBAModActivationCallback callback);
int gba_mod_register_reset_callback(GBAModActivationCallback callback);
// Resolve the committed package that enabled a trusted plugin: its id and the
// installed root that holds its data files. Returns 0 unless plugin_id is part
// of the committed plan and both buffers are large enough.
int gba_mod_committed_plugin_package(const char* plugin_id,
                                     char* package_id, size_t package_id_cap,
                                     char* root, size_t root_cap);

// Trusted presentation plugins may request the engine's adaptive view. The
// game's RunOptions capability gate remains authoritative.
int gba_mod_set_adaptive_view_enabled(int enabled);
int gba_mod_adaptive_view_enabled(void);

// A trusted diagnostics feature may select replay capture for this launch.
// -1 means no catalog request: retain the title/config default. Activation
// clears the request before reset callbacks run. GBARECOMP_DIAGNOSTICS still
// overrides the selection for automated runs and explicit player requests.
int gba_mod_set_diagnostic_replay_enabled(int enabled);
int gba_mod_diagnostic_replay_enabled(void);
// Optional presentation density, 1..16; 0 clears the request. Reset on each
// activation pass. This selects pixels, never HLE/LLE simulation backends.
int gba_mod_set_internal_resolution(int scale);
int gba_mod_internal_resolution(void);

// Optional initial/fixed logical width; 0 means no plugin request. The runner
// still clamps this to the game's capability. Reset on every activation pass.
int gba_mod_set_view_width(int width);
int gba_mod_view_width(void);

// Immutable values from the last successful commit, only for enabled features
// of matching packages. Null for unavailable values. Valid until next commit
// or initialize; editing staged launcher choices does not change this snapshot.
const char* gba_mod_option_value(const char* package_id, const char* feature_id,
                                 const char* option_id);

// Publish an immutable native-sized BGR555 foreign background for a plugin
// that is present in the currently committed, hash-validated feature set.
// The pointer is consumed only by the PPU compositor; nullptr is rejected so
// clearing cannot accidentally become authorization. Activation passes clear
// the presentation endpoint before callbacks run.
int gba_mod_publish_foreign_background(const char* plugin_id,
                                       const uint16_t* pixels);
void gba_mod_clear_foreign_background(void);

// Publish a stable, immutable foreign OBJ focus descriptor. The selected
// plugin is authorized exactly as it is for the foreign background. A null,
// incompatible, or out-of-bounds descriptor is rejected; clearing is a
// separate explicit operation and is performed automatically on reactivation.
int gba_mod_publish_foreign_obj_focus(const char* plugin_id,
                                      const GbaForeignObjFocusTransform* focus);
void gba_mod_clear_foreign_obj_focus(void);

// Publish one bounded, immutable BGR555/Q4-alpha rectangle over native guest
// backgrounds. Guest OBJ composition remains above it. This presentation is
// automatically suppressed while a full foreign background is active.
int gba_mod_publish_foreign_screen_overlay(
    const char* plugin_id, const GbaForeignScreenOverlay* overlay);
void gba_mod_clear_foreign_screen_overlay(void);

// Trusted game plugins use this after their package has committed. It returns
// null for disabled, wrong-target, uncommitted, missing, or stale assets.
const char* gba_mod_required_asset_path(const char* package_id,
                                        const char* asset_id);

int gba_mod_runtime_initialize_c(const char* root,
                                 const char* game_id,
                                 const char* rom_sha1);
int gba_mod_runtime_commit_c(const char* rom_path);
void gba_mod_runtime_activate_plugins_c(void);
const char* gba_mod_runtime_last_error_c(void);
const struct RecompLauncherCModProvider*
gba_mod_runtime_launcher_provider_c(void);

#if defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
#define GBA_MOD_CONSTRUCTOR(name)                                           \
    static void __cdecl name(void);                                         \
    __declspec(allocate(".CRT$XCU"))                                        \
    static void (__cdecl* name##_constructor)(void) = name;                 \
    static void __cdecl name(void)
#elif defined(__GNUC__) || defined(__clang__)
#define GBA_MOD_CONSTRUCTOR(name)                                           \
    static void name(void) __attribute__((constructor));                    \
    static void name(void)
#else
#error "GBA mod plugin registration needs a supported constructor mechanism"
#endif

#ifdef __cplusplus
}
#endif

// Visual Remix adapter against a real recomp-remix-api implementation.
//   RRMX_TEST_CORE=0  public stub (what a default opted-in build links)
//   RRMX_TEST_CORE=1  public sample core, plus the real mod runtime end to end
//   RRMX_TEST_CORE=2  a core supplied through RECOMP_REMIX_CORE_DIR
#include "gba_remix.h"

#include "gba_ppu.h"
#include "recomp_remix_api.h"

#if defined(GBARECOMP_ENABLE_MODS)
#include "mod_runtime.h"
#include "sha1.h"
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace remix = gbarecomp::remix;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            ++g_failures;                                                        \
            std::cout << "FAIL " << __LINE__ << ": " #cond << std::endl;         \
        }                                                                        \
    } while (0)

const char* kStderrFile = "visual_remix_adapter_stderr_" RRMX_TEST_CORE_NAME ".txt";
std::string stderr_text() {
    std::fflush(stderr);
    std::ifstream in(kStderrFile, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
size_t count_of(const std::string& text, const std::string& what) {
    size_t n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}

const std::string kExamples = RRMX_TEST_EXAMPLES_DIR;
const std::string kSamplePack = kExamples + "/sample-remix-pack";
constexpr char kGameId[] = "example-game-us";

std::vector<std::uint8_t> test_picture(unsigned w, unsigned h) {
    std::vector<std::uint8_t> rgb(size_t(w) * h * 3);
    for (size_t i = 0; i < rgb.size(); ++i) rgb[i] = std::uint8_t(i * 7u + (i >> 5));
    return rgb;
}

#if defined(GBARECOMP_ENABLE_MODS)
bool write_text(const fs::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
    return static_cast<bool>(file);
}

// The whole route a player takes: a data-only package in the catalog, its
// feature enabled, commit, plugin activation, then the game's identity.
void test_mod_runtime() {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path sandbox =
        fs::temp_directory_path() / ("gbarecomp-visual-remix-" + std::to_string(nonce));
    const fs::path mods = sandbox / "mods";
    const fs::path package = mods / "packages" / "example.remix" / "1.0.0";
    const fs::path rom_path = sandbox / "test.gba";
    std::error_code ec;
    fs::create_directories(package, ec);
    CHECK(!ec);
    const std::vector<unsigned char> rom = {'r', 'e', 'm', 'i', 'x', '-', 'r', 'o', 'm'};
    {
        std::ofstream file(rom_path, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(rom.data()), std::streamsize(rom.size()));
    }
    const std::string sha1 = gba::sha1(rom.data(), rom.size()).hex();
    CHECK(write_text(package / "manifest.toml",
        "format_version = 1\n"
        "id = \"example.remix\"\n"
        "version = \"1.0.0\"\n"
        "name = \"Example Remix\"\n"
        "author = \"gbarecomp\"\n"
        "description = \"Data-only Visual Remix package.\"\n"
        "license = \"MIT\"\n"
        "resolver = \"declarative\"\n"
        "save_compatibility = \"shared\"\n\n"
        "[[target]]\n"
        "game_id = \"" + std::string(kGameId) + "\"\n"
        "rom_sha1 = \"" + sha1 + "\"\n\n"
        "[[feature]]\n"
        "id = \"visual-remix\"\n"
        "name = \"Visual Remix\"\n"
        "group = \"Display\"\n"
        "default_enabled = false\n\n"
        "[[plugin]]\n"
        "feature = \"visual-remix\"\n"
        "id = \"gbarecomp.visual_remix\"\n"));
    fs::copy_file(fs::path(kSamplePack) / "remix.json", package / "remix.json", ec);
    CHECK(!ec);
    const auto write_state = [&](bool enabled) {
        return write_text(mods / "state.toml",
            "format_version = 1\n\n"
            "[[package]]\n"
            "id = \"example.remix\"\n"
            "version = \"1.0.0\"\n\n"
            "[[feature]]\n"
            "package_id = \"example.remix\"\n"
            "id = \"visual-remix\"\n"
            "enabled = " + std::string(enabled ? "true\n" : "false\n"));
    };
    const std::string log_before = stderr_text();
    std::string error;

    // The plugin id is unknown to an executable built without the adapter, so
    // an enabled remix package is refused before boot instead of ignored.
    CHECK(write_state(true));
    CHECK(gbarecomp::mod_runtime_initialize(mods, kGameId, sha1, &error));
    CHECK(!gbarecomp::mod_runtime_commit(rom_path, &error));

    remix::register_mod_plugin();
    remix::register_mod_plugin();  // idempotent

    // Installed but not enabled (the default): nothing happens at all.
    CHECK(write_state(false));
    CHECK(gbarecomp::mod_runtime_initialize(mods, kGameId, sha1, &error));
    CHECK(gbarecomp::mod_runtime_commit(rom_path, &error));
    gbarecomp::mod_runtime_activate_plugins();
    remix::set_identity(kGameId, "Example Game");
    CHECK(!remix::active());
    char id[64] = "", root[1024] = "";
    CHECK(!gba_mod_committed_plugin_package(remix::kPluginId, id, sizeof(id), root, sizeof(root)));
    CHECK(stderr_text() == log_before);

    // Enabled: activates from the committed package's own root.
    CHECK(write_state(true));
    CHECK(gbarecomp::mod_runtime_initialize(mods, kGameId, sha1, &error));
    CHECK(gbarecomp::mod_runtime_commit(rom_path, &error));
    gbarecomp::mod_runtime_activate_plugins();
    CHECK(remix::active());
    CHECK(gba_mod_committed_plugin_package(remix::kPluginId, id, sizeof(id), root, sizeof(root)));
    CHECK(std::string(id) == "example.remix");
    CHECK(fs::exists(fs::path(root) / "remix.json"));
    char tiny[4];
    CHECK(!gba_mod_committed_plugin_package(remix::kPluginId, tiny, sizeof(tiny), root, sizeof(root)));
    CHECK(!gba_mod_committed_plugin_package("gbarecomp.other", id, sizeof(id), root, sizeof(root)));
    {
        gba::GbaPpu ppu;
        remix::PpuBinding binding(ppu);
        CHECK(ppu.presentation_observer() != nullptr);
        const auto picture = test_picture(240, 160);
        unsigned w = 0, h = 0;
        CHECK(remix::process(picture.data(), 240, 160, &w, &h) != nullptr);
        CHECK(w == 480 && h == 320);  // the sample pack asks for hd_scale 2
    }
    CHECK(!remix::active());  // the binding ends the remix with its PPU
    CHECK(stderr_text() == log_before);

    // Disabled again: the reset callback clears it and nothing re-activates.
    CHECK(write_state(false));
    CHECK(gbarecomp::mod_runtime_initialize(mods, kGameId, sha1, &error));
    CHECK(gbarecomp::mod_runtime_commit(rom_path, &error));
    gbarecomp::mod_runtime_activate_plugins();
    remix::set_identity(kGameId, "Example Game");
    CHECK(!remix::active());

    // A package made for another game is refused by the mod runtime's target
    // check; one that lies in its manifest is refused by the remix core.
    CHECK(write_state(true));
    CHECK(gbarecomp::mod_runtime_initialize(mods, kGameId, sha1, &error));
    CHECK(gbarecomp::mod_runtime_commit(rom_path, &error));
    remix::set_identity("another-game", "Another Game");
    gbarecomp::mod_runtime_activate_plugins();
    CHECK(!remix::active());
    CHECK(count_of(stderr_text(), "[gba_remix] package disabled: ") ==
          count_of(log_before, "[gba_remix] package disabled: ") + 1);
    remix::set_identity(kGameId, "Example Game");
    CHECK(remix::active());
    remix::shutdown();

    fs::remove_all(sandbox, ec);
}
#endif

}  // namespace

int main() {
    if (!std::freopen(kStderrFile, "w", stderr)) return 2;
    const auto picture = test_picture(240, 160);
    const std::vector<std::uint8_t> original = picture;
    unsigned w = 9, h = 9;

    // Nothing enabled: one null check, no output, no log line, no core call.
    CHECK(!remix::active());
    CHECK(remix::process(picture.data(), 240, 160, &w, &h) == nullptr);
    CHECK(w == 9 && h == 9);
    remix::shutdown();  // harmless when idle
    CHECK(stderr_text().empty());

    char version[64] = "untouched";
    char error[256] = "";

#if RRMX_TEST_CORE == 0
    // No core: the caller's version string comes back as the same pointer.
    const char* base = "1.2.3";
    CHECK(remix::format_build_version(base, version, sizeof(version)) == base);
    CHECK(remix::format_build_version(nullptr, version, sizeof(version)) == nullptr);
    CHECK(std::string(version) == "untouched");

    // A player enabled a remix package on a build without a core: one plain
    // notice, then the game runs normally.
    CHECK(remix::activate_package(kGameId, "Example Game", kSamplePack.c_str(),
                                  error, sizeof(error)) == RRMX_STATUS_CORE_ABSENT);
    CHECK(error[0] != '\0');
    CHECK(!remix::active());
    {
        gba::GbaPpu ppu;
        remix::PpuBinding binding(ppu);
        CHECK(ppu.presentation_observer() == nullptr);
    }
    CHECK(remix::process(picture.data(), 240, 160, &w, &h) == nullptr);
    const std::string log = stderr_text();
    CHECK(count_of(log, "[gba_remix] ") == 1 && count_of(log, "\n") == 1);
    CHECK(count_of(log, "Running normally.") == 1);
#else
    RrmxBuildInfo info{};
    rrmx_api_get_build_info(&info);
    CHECK(info.core_present && info.version_tag && info.version_tag[0]);
    CHECK(std::string(remix::format_build_version("1.2.3", version, sizeof(version))) ==
          std::string("1.2.3+") + info.version_tag);

    // Packages that must fail closed, each with exactly one log line.
    struct Bad {
        const char* game;
        std::string root;
    };
    const Bad bad[] = {
        {kGameId, kExamples + "/malformed-remix-pack/bad_json"},
        {kGameId, kExamples + "/malformed-remix-pack/bad_path"},
        {kGameId, kExamples + "/malformed-remix-pack/bad_version"},
        {kGameId, kExamples + "/no-such-pack"},
        {"another-game", kSamplePack},
    };
    size_t expected_lines = 0;
    for (const Bad& item : bad) {
        error[0] = '\0';
        const int status = remix::activate_package(item.game, "Example Game", item.root.c_str(),
                                                   error, sizeof(error));
        CHECK(status != RRMX_STATUS_OK);
        CHECK(error[0] != '\0');
        CHECK(!remix::active());
        CHECK(remix::process(picture.data(), 240, 160, &w, &h) == nullptr);
        ++expected_lines;
        CHECK(count_of(stderr_text(), "\n") == expected_lines);
    }
    CHECK(remix::activate_package(kGameId, "Example Game", nullptr, error, sizeof(error)) ==
          RRMX_STATUS_INVALID_ARGUMENT);
    CHECK(count_of(stderr_text(), "[gba_remix] ") == expected_lines);

    const int status = remix::activate_package(kGameId, "Example Game", kSamplePack.c_str(),
                                               error, sizeof(error));
#if RRMX_TEST_CORE == 2
    // A GPU core may find no usable device on a headless machine. That is a
    // plain notice, never a failure to run.
    if (status == RRMX_STATUS_PLATFORM_UNSUPPORTED) {
        CHECK(!remix::active());
        CHECK(count_of(stderr_text(), "Running normally.") == 1);
        std::cout << "visual_remix_core: platform unsupported here, notice path checked"
                  << std::endl;
        std::fflush(stderr);
        return g_failures ? 1 : 0;
    }
#endif
    CHECK(status == RRMX_STATUS_OK);
    CHECK(remix::active());
    if (remix::active()) {
        const std::uint8_t* out = remix::process(picture.data(), 240, 160, &w, &h);
        CHECK(out != nullptr);
        CHECK(w >= 240 && h >= 160 && w % 240 == 0 && h % 160 == 0 && w / 240 == h / 160);
        CHECK(picture == original);  // the input picture is read-only
        // Same input, same output: presentation is repeatable.
        std::vector<std::uint8_t> first;
        if (out) first.assign(out, out + size_t(w) * h * 3);
        unsigned w2 = 0, h2 = 0;
        const std::uint8_t* again = remix::process(picture.data(), 240, 160, &w2, &h2);
        CHECK(again && w2 == w && h2 == h &&
              std::memcmp(again, first.data(), first.size()) == 0);
        // Other picture sizes (widescreen, internal resolution) pass through too.
        const auto wide = test_picture(432, 160);
        CHECK(remix::process(wide.data(), 432, 160, &w2, &h2) != nullptr);
        CHECK(w2 >= 432 && h2 >= 160);
        // Refused input never reaches the core.
        CHECK(remix::process(nullptr, 240, 160, &w2, &h2) == nullptr);
        CHECK(remix::process(picture.data(), 0, 160, &w2, &h2) == nullptr);
        CHECK(remix::process(picture.data(), 240, 160, nullptr, &h2) == nullptr);
    }
    // Activating again replaces the previous context; shutdown is repeatable.
    CHECK(remix::activate_package(kGameId, "Example Game", kSamplePack.c_str(), nullptr, 0) ==
          RRMX_STATUS_OK);
    remix::shutdown();
    remix::shutdown();
    CHECK(!remix::active());
    CHECK(remix::process(picture.data(), 240, 160, &w, &h) == nullptr);
    CHECK(count_of(stderr_text(), "\n") == expected_lines);
#endif

#if defined(GBARECOMP_ENABLE_MODS)
    test_mod_runtime();
#endif

    std::fflush(stderr);
    if (g_failures) {
        std::cout << g_failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "visual_remix_adapter (" RRMX_TEST_CORE_NAME "): OK" << std::endl;
    return 0;
}

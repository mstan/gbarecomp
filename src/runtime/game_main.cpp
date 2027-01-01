#include "game_entry.h"
#include "game_launcher_boot.h"
#include "mobile_platform.h"
#ifdef GBARECOMP_DESKTOP_REVIEW
#include <recomp_diagnostics/review_server.h>
#endif
#if defined(GBAGAME_NETPLAY)
#include "multiplayer_launch.h"
#endif
#include <cstdio>
#include <exception>
#include <filesystem>

namespace {
void select_game_config(std::vector<std::string>& args, const char* filename) {
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--config") return;
        if (args[i].rfind("--config=", 0) == 0) {
            const auto path = args[i].substr(9);
            args[i] = "--config";
            args.insert(args.begin() + i + 1, path);
            return;
        }
        if (!args[i].empty() && args[i][0] != '-' &&
            std::filesystem::path(args[i]).extension() == ".toml") return;
    }
    if (!filename || !*filename || args.empty()) return;
    const auto executable = std::filesystem::absolute(args.front()).parent_path();
    const std::filesystem::path candidates[] = {
        filename, executable / filename, executable.parent_path() / filename};
    for (const auto& path : candidates) {
        std::error_code error;
        if (std::filesystem::is_regular_file(path, error)) {
            args.emplace_back("--config");
            args.push_back(std::filesystem::absolute(path).string());
            return;
        }
    }
}

int game_main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    for (const auto& arg : args) {
        if (arg == "--version") {
            std::printf("%s %s\n", GBARECOMP_PROGRAM_NAME, GBARECOMP_GAME_VERSION);
            return 0;
        }
    }
    gbarecomp::MobileProcessOptions mobile;
    mobile.game_config = GBARECOMP_DEFAULT_GAME_CONFIG;
    mobile.program_name = GBARECOMP_PROGRAM_NAME;
    const bool on_mobile = gbarecomp::mobile_prepare_process(args, mobile);
    if (gbarecomp::mobile_platform() && !on_mobile) return 1;
    gbarecomp::RunOptions opts;
    opts.launcher_game_version = GBARECOMP_GAME_VERSION;
    opts.launcher_game_config = GBARECOMP_DEFAULT_GAME_CONFIG;
    const auto entry = gbarecomp::game_entry();
    try {
        if (entry.configure) entry.configure(opts, on_mobile);
        if (entry.prepare_arguments) {
            const int result = entry.prepare_arguments(args, opts, on_mobile);
            if (result >= 0) return result;
        }
#ifdef GBARECOMP_DESKTOP_REVIEW
        char endpoint[4096]{}, profile[4096]{};
        if (recomp_review_environment("RECOMP_REVIEW_ENDPOINT_FILE", endpoint, sizeof endpoint)) {
            if (recomp_review_environment("RECOMP_REVIEW_PROFILE_DIR", profile, sizeof profile) != 1) {
                std::fprintf(stderr, "Review requires an isolated profile directory.\n");
                return 1;
            }
            opts.config_dir = profile;
            args.emplace_back("--start-paused");
        }
#endif
        select_game_config(args, opts.launcher_game_config);
#if defined(GBAGAME_NETPLAY)
        if (opts.netplay) gbarecomp::parse_gba_netplay_arguments(args, *opts.netplay);
#endif
        if (game_launcher_preboot(args, opts)) return 0;
        std::vector<char*> av;
        av.reserve(args.size() + 1);
        for (auto& arg : args) av.push_back(arg.data());
        av.push_back(nullptr);
        return gbarecomp::run_game(static_cast<int>(args.size()), av.data(), opts);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s: %s\n", GBARECOMP_PROGRAM_NAME, error.what());
        return 1;
    }
}
}

#if defined(__ANDROID__)
extern "C" int SDL_main(int argc, char** argv) {
    return gbarecomp::mobile_run_with_stack(game_main, argc, argv);
}
#else
int main(int argc, char** argv) { return game_main(argc, argv); }
#endif

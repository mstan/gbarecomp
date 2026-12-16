#pragma once

#include "host_window.h"
#include <recomp_diagnostics/review_server.h>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>

namespace gbarecomp {
// The shared listener runs callbacks synchronously on the emulation thread.
// Only the optimized desktop review target includes this adapter.
class ReviewSession {
    RecompReviewServer* server_ = nullptr;
    const char* scene_ = "none";
    bool prepared_ = false;
    static ReviewSession& self(void* user) { return *static_cast<ReviewSession*>(user); }
    static bool fail(char* out, size_t n, const char* why) {
        std::snprintf(out, n, "%s", why);
        return false;
    }
    bool prepare(const char* args, char* error, size_t size) {
        pause(true);
        scene_ = "failed";
        char key[128]{};
        const int has_key = recomp_review_json_string(args, "checkpoint", key, sizeof key);
        if (has_key == 0) {
            if (prepared_) return fail(error, size, "Reopen the game for a fresh start");
            scene_ = "cold_start";
        } else {
            char profile[4096]{};
            if (has_key != 1 || !*key || std::string(key).find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos ||
                recomp_review_environment("RECOMP_REVIEW_PROFILE_DIR", profile, sizeof profile) != 1)
                return fail(error, size, "Invalid review checkpoint");
            const auto file = std::filesystem::u8path(profile) / "states" / (std::string(key) + ".state");
            std::string detail;
            if (!restore(file.string(), detail)) return fail(error, size, detail.c_str());
            scene_ = "restored";
        }
        prepared_ = true;
        return true;
    }
    bool capture(const char* path, char* error, size_t size) {
        char folder[4096]{};
        const auto file = std::filesystem::u8path(path);
        std::error_code ec;
        if (recomp_review_environment("RECOMP_REVIEW_CAPTURE_DIR", folder, sizeof folder) != 1 ||
            file.extension() != ".png" || !std::filesystem::equivalent(
                file.parent_path(), std::filesystem::u8path(folder), ec) ||
            std::filesystem::exists(file))
            return fail(error, size, "Use a new PNG in the session capture folder");
        HostWindow::ReviewImage image;
        render(image);
        if (!image.width || !image.height)
            return fail(error, size, "No picture is available yet");
        return recomp_review_write_png_rgba(path, image.width, image.height,
            image.rgba.data(), size_t(image.width) * 4, error, size);
    }
public:
    std::function<bool(const std::string&,std::string&)> restore;
    std::function<void(bool)> pause;
    std::function<void(HostWindow::ReviewImage&)> render;
    std::function<void()> quit;
    std::function<uint64_t()> frame;
    std::function<bool()> paused;
    ~ReviewSession() { if (server_) recomp_review_destroy(server_); }
    void poll() { if (server_) recomp_review_poll(server_); }
    bool start() {
        RecompReviewConfig c{};
        c.user = this;
        c.engine = "gbarecomp";
        c.build_json = R"({"profile":"review","graphics":"native GPU"})";
        c.prepare = "in_process";
        c.restart = "relaunch_owner_play";
        c.status = [](void* p, RecompReviewStatus* s) {
            auto& r = self(p);
            s->paused = r.paused();
            s->scripted_input = false;
            s->frame = r.frame();
            s->scene = r.scene_;
            s->phase = !s->paused ? "running" : r.prepared_ ? "ready" : "paused";
        };
        c.prepare_case = [](void* p, const char*, const char*, const char* args, char* e, size_t n) {
            return self(p).prepare(args, e, n);
        };
        c.pause = [](void* p, char*, size_t) { self(p).pause(true); return true; };
        c.resume = [](void* p, char*, size_t) { self(p).pause(false); return true; };
        c.capture_png = [](void* p, const char* path, const char*, char* e, size_t n) {
            return self(p).capture(path, e, n);
        };
        c.request_quit = [](void* p) { self(p).quit(); };
        char error[512]{};
        server_ = recomp_review_create_from_env(&c, error, sizeof error);
        if (error[0]) std::fprintf(stderr, "Review startup failed: %s\n", error);
        return !error[0];
    }
};
} // namespace gbarecomp

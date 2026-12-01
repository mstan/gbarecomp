#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define RECOMP_AUDIO_DRC_IMPL
#include "recomp_audio_drc.h"
#include "host_audio_config.h"

namespace {

constexpr double kPi = 3.14159265358979323846;
// GBA video frame: 280896 cycles at 16.777216 MHz.
constexpr double kVideoMs = 280896.0 / 16777216.0 * 1000.0;
constexpr double kSourceRate = 65536.0;

int stall_concealment_test() {
    rab_config cfg;
    rab_config_defaults(&cfg);
    cfg.channels = 1;
    cfg.source_rate = 48000.0;
    cfg.host_rate = 48000.0;
    cfg.target_ms = 10.0;
    cfg.ring_ms = 100.0;
    cfg.preroll_ms = 10.0;
    cfg.stretch_limit_ms = 20.0;

    rab_bridge bridge{};
    if (rab_init(&bridge, &cfg) != 0) {
        std::fprintf(stderr, "rab_init failed\n");
        return 1;
    }

    std::vector<int16_t> input(2400);
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<int16_t>(
            std::sin(2.0 * kPi * 440.0 * static_cast<double>(i) /
                     cfg.source_rate) *
            12000.0);
    }
    rab_push(&bridge, input.data(), static_cast<int>(input.size()));

    std::vector<int16_t> output(6000);
    rab_pull(&bridge, output.data(), static_cast<int>(output.size()));

    rab_stats stats{};
    rab_get_stats(&bridge, &stats);
    const uint64_t limit_frames =
        static_cast<uint64_t>(cfg.stretch_limit_ms * cfg.host_rate / 1000.0);
    if (stats.stretch_frames == 0 || stats.stretch_frames > limit_frames) {
        std::fprintf(stderr,
                     "stall concealment exceeded limit: stretch=%llu limit=%llu\n",
                     static_cast<unsigned long long>(stats.stretch_frames),
                     static_cast<unsigned long long>(limit_frames));
        rab_free(&bridge);
        return 2;
    }

    const auto tail_begin = output.end() - 256;
    const int16_t tail_peak = *std::max_element(
        tail_begin, output.end(),
        [](int16_t a, int16_t b) { return std::abs(a) < std::abs(b); });
    if (std::abs(static_cast<int>(tail_peak)) > 1) {
        std::fprintf(stderr, "stalled output did not fade to silence: peak=%d\n",
                     static_cast<int>(tail_peak));
        rab_free(&bridge);
        return 3;
    }

    rab_free(&bridge);
    return 0;
}

struct Scenario {
    const char* name;
    double speed;         // producer media rate for the whole run
    double change_at;     // >=0: switch speed_after at this wall time
    double speed_after;
    double stall_at;      // >=0: producer pauses at this wall time
    double stall_ms;
    double seconds;
    double tolerance_ms;  // allowed |fill - target| once settled
};

struct PathResult {
    double target_ms = 0.0;
    double fill_settled_ms = 0.0;   // 1 s before the end
    double fill_end_ms = 0.0;
    double worst_silence_ms = 0.0;
    double recovery_ms = -1.0;
    double rate_est = 0.0;
    uint64_t underrun_after_1s = 0;
    uint64_t pushed = 0;
    uint64_t pulled = 0;
    uint64_t calls = 0;
    bool full_buffers = true;
};

// The producer is the emulated CPU thread: it pushes at the media rate and
// stops during a stall. Only the device write is stubbed.
bool run_path(double host, int quantum, const Scenario& sc, PathResult* out) {
    const gbarecomp::HostAudioSizing sizing =
        gbarecomp::host_audio_sizing(quantum, static_cast<int>(host));
    rab_config cfg;
    rab_config_defaults(&cfg);
    cfg.channels = 2;
    cfg.source_rate = kSourceRate;
    cfg.host_rate = host;
    cfg.target_ms = sizing.target_ms;
    cfg.preroll_ms = sizing.preroll_ms;

    rab_bridge bridge{};
    if (rab_init(&bridge, &cfg) != 0) {
        std::fprintf(stderr, "%s: rab_init failed\n", sc.name);
        return false;
    }
    out->target_ms = sizing.target_ms;

    uint64_t pushed = 0;
    auto media_at = [&](double t) {
        double m;
        if (sc.stall_at >= 0.0) {
            if (t < sc.stall_at) m = t;
            else if (t < sc.stall_at + sc.stall_ms) m = sc.stall_at;
            else m = t - sc.stall_ms;
        } else if (sc.change_at >= 0.0) {
            m = (t <= sc.change_at)
                    ? t * sc.speed
                    : sc.change_at * sc.speed +
                          (t - sc.change_at) * sc.speed_after;
        } else {
            m = t * sc.speed;
        }
        return m < 0.0 ? 0.0 : m;
    };
    auto push_to = [&](double media_ms) {
        const uint64_t want =
            static_cast<uint64_t>(std::llround(media_ms * kSourceRate / 1000.0));
        while (pushed < want) {
            const int n =
                static_cast<int>(std::min<uint64_t>(1098, want - pushed));
            std::vector<int16_t> block(static_cast<std::size_t>(n) * 2);
            for (int i = 0; i < n; ++i) {
                const double ph = 2.0 * kPi * 440.0 *
                                  static_cast<double>(pushed + i) / kSourceRate;
                const auto v =
                    static_cast<int16_t>(std::lrint(std::sin(ph) * 12000.0));
                block[static_cast<std::size_t>(i) * 2] = v;
                block[static_cast<std::size_t>(i) * 2 + 1] = v;
            }
            rab_push(&bridge, block.data(), n);
            pushed += static_cast<uint64_t>(n);
        }
    };

    const double block_ms = 1000.0 * static_cast<double>(quantum) / host;
    const double total_ms = sc.seconds * 1000.0;
    double next_pull = 0.0;
    double silence_run = 0.0, worst_silence = 0.0;
    uint64_t calls = 0;
    uint64_t under_ref = 0;
    bool under_ref_taken = false;
    rab_stats stats{};
    std::vector<int16_t> out_buf(static_cast<std::size_t>(quantum) * 2);
    const int16_t sentinel = 0x5a5a;

    for (double t = 0.0; t <= total_ms; t += 1.0) {
        push_to(media_at(t));
        while (next_pull <= t + 1e-9) {
            push_to(media_at(next_pull));
            std::fill(out_buf.begin(), out_buf.end(), sentinel);
            rab_pull(&bridge, out_buf.data(), quantum);
            const std::size_t last = static_cast<std::size_t>(quantum) * 2 - 1;
            if (out_buf[last] == sentinel && out_buf[last - 1] == sentinel)
                out->full_buffers = false;
            ++calls;
            const double fill = rab_fill_ms(&bridge);
            if (t >= 1000.0) {
                for (int i = 0; i < quantum; ++i) {
                    if (out_buf[static_cast<std::size_t>(i) * 2] == 0 &&
                        out_buf[static_cast<std::size_t>(i) * 2 + 1] == 0) {
                        silence_run += 1.0;
                        if (silence_run > worst_silence) worst_silence = silence_run;
                    } else {
                        silence_run = 0.0;
                    }
                }
            }
            if (sc.stall_at >= 0.0 && t >= sc.stall_at + sc.stall_ms &&
                out->recovery_ms < 0.0 &&
                fill >= sizing.target_ms - 1.0) {
                out->recovery_ms = t - (sc.stall_at + sc.stall_ms);
            }
            out->fill_settled_ms = fill;
            next_pull += block_ms;
        }
        // Count starvation only once the producer is running: a 500 ms stall
        // legitimately fades after the concealment bound, and those dry frames
        // are not producer starvation. For a stall scenario the reference is
        // taken at resume; otherwise after the first second of priming.
        const double ref_at = sc.stall_at >= 0.0
                                  ? sc.stall_at + sc.stall_ms
                                  : 1000.0;
        if (!under_ref_taken && t >= ref_at) {
            rab_get_stats(&bridge, &stats);
            under_ref = stats.underrun_events;
            under_ref_taken = true;
        }
    }
    rab_get_stats(&bridge, &stats);
    out->fill_end_ms = rab_fill_ms(&bridge);
    out->worst_silence_ms = worst_silence * 1000.0 / host;
    out->underrun_after_1s = stats.underrun_events - under_ref;
    out->pushed = pushed;
    out->pulled = stats.pulled_frames;
    out->calls = calls;
    out->rate_est = bridge.rate_est;

    const bool accounting =
        stats.pushed_frames == pushed &&
        stats.pulled_frames == calls * static_cast<uint64_t>(quantum);
    rab_free(&bridge);
    return accounting;
}

int path_case(double host, const Scenario& sc) {
    PathResult r;
    if (!run_path(host, 1024, sc, &r)) {
        std::fprintf(stderr, "%s @%.0f: frame accounting mismatch\n", sc.name, host);
        return 1;
    }
    const double nominal = kSourceRate / host;
    const double expected_speed = sc.change_at >= 0.0 ? sc.speed_after : sc.speed;
    const double tol = sc.tolerance_ms;
    const double declared_silence = 300.0;  // stretch_limit_ms for GBA
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::fprintf(stderr, "FAIL %s @%.0f: %s\n", sc.name, host, what);
            ++failures;
        }
    };
    check(r.full_buffers, "every device callback was written in full");
    check(r.underrun_after_1s == 0, "no starvation while the producer runs");
    check(std::fabs(r.fill_settled_ms - r.target_ms) <= tol,
          "fill converges to the declared target");
    check(r.worst_silence_ms <= declared_silence + 5.0,
          "silent run stays within the declared concealment bound");
    if (sc.stall_at >= 0.0) {
        check(r.recovery_ms >= 0.0 && r.recovery_ms <= 200.0,
              "cushion recovery after the stall is bounded");
    }
    if (expected_speed < 0.999) {
        check(std::fabs(r.rate_est - expected_speed * nominal) <= 0.02 * nominal,
              "production-rate estimate follows the slow producer");
    }
    std::printf(
        "%-10s host=%.0f tgt=%.1f fill=%.1f silence=%.0fms recover=%.0fms "
        "rate=%.4f/%.4f pushed=%llu pulled=%llu under=%llu\n",
        sc.name, host, r.target_ms, r.fill_settled_ms, r.worst_silence_ms,
        r.recovery_ms, r.rate_est, nominal,
        static_cast<unsigned long long>(r.pushed),
        static_cast<unsigned long long>(r.pulled),
        static_cast<unsigned long long>(r.underrun_after_1s));
    return failures;
}

}  // namespace

int main() {
    int rc = stall_concealment_test();
    if (rc != 0) return rc;

    const Scenario cases[] = {
        {"steady",   1.00, -1.0, 1.00, -1.0, 0.0, 20.0, 8.0},
        {"stall200", 1.00, -1.0, 1.00, 8000.0, 200.0, 15.0, 8.0},
        {"stall500", 1.00, -1.0, 1.00, 8000.0, 500.0, 15.0, 8.0},
        {"slow95",   0.95, -1.0, 0.95, -1.0, 0.0, 20.0, 8.0},
        {"slow90",   0.90, -1.0, 0.90, -1.0, 0.0, 20.0, 8.0},
        {"resume",   0.95, 8000.0, 1.00, -1.0, 0.0, 16.0, 8.0},
    };
    for (double host : {65536.0, 48000.0}) {
        for (const Scenario& sc : cases) {
            rc += path_case(host, sc);
        }
    }
    if (rc != 0) return 1;
    std::printf("host audio path: sustained, stall and slow-producer bounds met\n");
    return 0;
}

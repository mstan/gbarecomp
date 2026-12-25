// tcp_step_inst_tests: step_inst / step_inst_n count only steps that retired
// guest work. The fake step callback stands in for the force-interpreter
// backend, whose step returns without executing when runtime_should_yield()
// unwinds (once per VBlank start on a headless/TCP host).

#include <cstdint>
#include <cstdio>
#include <string>

#include "runtime_arm.h"
#include "tcp_debug_server.h"

namespace {

using gbarecomp::debug::TcpDebugServer;

int failures = 0;

void check(const char* test, const char* what, bool cond) {
    if (!cond) {
        std::printf("FAIL %s: %s\n", test, what);
        ++failures;
    }
}

bool has(const std::string& reply, const char* field) {
    return reply.find(field) != std::string::npos;
}

// Each real step retires 3 cycles and advances PC by 2. With
// yield_every_other, every odd-numbered call returns without doing anything.
struct FakeCore {
    ArmCpuState cpu{};
    uint64_t cycles = 0;
    int calls = 0;
    int fail_on_real_step = 0;  // 1-based; 0 = never fail
    int real_steps = 0;
    bool yield_every_other = true;
    bool always_yield = false;

    TcpDebugServer::Context context(bool wire_cycles = true) {
        TcpDebugServer::Context ctx;
        ctx.recomp_cpu = &cpu;
        if (wire_cycles) ctx.cycles_elapsed = &cycles;
        ctx.step_inst = [this] {
            ++calls;
            if (always_yield) return true;
            if (yield_every_other && (calls % 2) == 1) return true;
            ++real_steps;
            if (fail_on_real_step && real_steps == fail_on_real_step)
                return false;
            cycles += 3;
            cpu.R[15] += 2;
            return true;
        };
        return ctx;
    }
};

void test_step_inst_skips_yield() {
    const char* t = "step_inst_skips_yield";
    FakeCore core;
    auto ctx = core.context();
    const std::string r = TcpDebugServer::execute(ctx, R"({"cmd":"step_inst"})");
    check(t, "ok", has(r, "\"ok\":true"));
    check(t, "pc advanced one step", has(r, "\"pc\":2,"));
    check(t, "cycles retired", core.cycles == 3);
    check(t, "yield retried", core.calls == 2);
    check(t, "no executed field on single step", !has(r, "\"executed\""));
}

void test_step_inst_n_counts_real_steps() {
    const char* t = "step_inst_n_counts_real_steps";
    FakeCore core;
    auto ctx = core.context();
    const std::string r =
        TcpDebugServer::execute(ctx, R"({"cmd":"step_inst_n","count":5})");
    check(t, "ok", has(r, "\"ok\":true"));
    check(t, "executed 5", has(r, "\"executed\":5,"));
    check(t, "pc advanced five steps", has(r, "\"pc\":10,"));
    check(t, "cycles retired", core.cycles == 15);
    check(t, "every yield retried", core.calls == 10);
    check(t, "registers included", has(r, "\"r14\":") && has(r, "\"cpsr\":"));
}

void test_step_inst_n_stops_on_failure() {
    const char* t = "step_inst_n_stops_on_failure";
    FakeCore core;
    core.yield_every_other = false;
    core.fail_on_real_step = 3;
    auto ctx = core.context();
    const std::string r =
        TcpDebugServer::execute(ctx, R"({"cmd":"step_inst_n","count":10})");
    check(t, "not ok", has(r, "\"ok\":false"));
    check(t, "failed step not counted", has(r, "\"executed\":2,"));
    check(t, "stopped at the failure", core.calls == 3);
}

void test_unwired_cycle_counter_steps_once() {
    const char* t = "unwired_cycle_counter_steps_once";
    FakeCore core;
    auto ctx = core.context(/*wire_cycles=*/false);
    TcpDebugServer::execute(ctx, R"({"cmd":"step_inst"})");
    check(t, "callback called exactly once", core.calls == 1);
}

void test_retry_is_bounded() {
    const char* t = "retry_is_bounded";
    FakeCore core;
    core.always_yield = true;
    auto ctx = core.context();
    TcpDebugServer::execute(ctx, R"({"cmd":"step_inst"})");
    check(t, "1 call + 64 retries", core.calls == 65);
}

}  // namespace

int main() {
    test_step_inst_skips_yield();
    test_step_inst_n_counts_real_steps();
    test_step_inst_n_stops_on_failure();
    test_unwired_cycle_counter_steps_once();
    test_retry_is_bounded();
    if (failures) {
        std::printf("\n%d failure(s)\n", failures);
        return 1;
    }
    std::printf("tcp_step_inst_tests: OK\n");
    return 0;
}

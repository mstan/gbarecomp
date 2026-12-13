#pragma once

#include "multiplayer_config.h"
#include "runtime_bus_bridge.h"
#include "runtime_context.h"
#include "gba_bus.h"
#include "gba_ppu.h"
#include "gba_link_hub.h"
#include "gba_wireless.h"
#include <memory>
#include <span>

namespace gbarecomp {
struct GbaInstance {
    GbaMachineDescriptor descriptor;
    RuntimeArmContext execution;
    RuntimeTimingContext timing;
    gba::GbaBus bus;
    gba::GbaPpu ppu;
    // Trusted presentation-only immediate hook: must return zero and leave
    // guest CPU/memory untouched. Opt in only after differential qualification.
    // Allows generated instruction batching with an observation callback.
    bool immediate_override_is_observer = false;
    explicit GbaInstance(GbaMachineDescriptor descriptor);
private:
    friend class GbaMultiplayerSession;
    gba::GbaSerialDevice* session_endpoint_ = nullptr;
};

// Host-only scheduler observation, never serialized and never consulted by
// scheduling. yields[] is indexed by GbaSessionYield (runtime_stats.h); the
// last slot counts dispatches that left their machine halted.
struct GbaSessionCounters {
    static constexpr unsigned kYieldKinds = 7;
    static constexpr unsigned kHalt = kYieldKinds - 1;
    std::uint64_t run_until_calls = 0, passes = 0, dispatches = 0, cycles = 0;
    std::uint64_t halted_skips = 0, halt_wakes = 0, zero_cycle_passes = 0;
    std::uint64_t yields[kYieldKinds]{};
};

// Host-owned ranges in one exact save_state() result. These are not wire or
// simulation state: the serialized format and all digest domains stay intact.
struct GbaSessionStateLayout {
    std::size_t header_end = 0, first_machine_end = 0, machines_end = 0;
};

// Conservative local-link qualification backend. It uses recompiled dispatch
// with per-instruction suspension; batching must pass this same scheduler's
// traces before replacing it. No network/presentation/filesystem operations.
class GbaMultiplayerSession {
public:
    explicit GbaMultiplayerSession(GbaSessionConfig config);
    ~GbaMultiplayerSession();
    GbaMultiplayerSession(const GbaMultiplayerSession&) = delete;
    GbaMultiplayerSession& operator=(const GbaMultiplayerSession&) = delete;
    GbaInstance& machine(GbaMachineId);
    const GbaInstance& machine(GbaMachineId) const;
    void run_frame(std::span<const std::uint16_t> buttons);
    void run_until(std::uint64_t cycle);
    std::vector<std::uint8_t> save_state() const;
    std::vector<std::uint8_t> save_state(GbaSessionStateLayout* layout) const;
    // Successful load atomically replaces machines; reacquire machine(id)
    // afterwards. Failure leaves all live state and wiring untouched.
    bool load_state(std::span<const std::uint8_t>, std::string* error);
    std::uint32_t state_hash() const;
    // state_hash() of already serialized save_state() bytes.
    static std::uint32_t state_digest(std::span<const std::uint8_t>);
    std::array<std::uint32_t,3> state_hash_parts() const;
    static std::array<std::uint32_t,3> state_hash_parts(
        std::span<const std::uint8_t>, const GbaSessionStateLayout&);
    void discard_audio_output();
    std::size_t input_count() const { return config_.input_machines.size(); }
    GbaInstance& input_machine(std::size_t seat) { return machine(config_.input_machines.at(seat)); }
    // Experimental event-bounded native batching; reference mode stays
    // available for differential qualification. Does not change saved state.
    void set_native_slices(bool enabled) { native_slices_ = enabled; }
    // Differential/performance reference: keep exception-based suspension
    // while retaining the same slice and device boundaries.
    void set_return_yields(bool enabled) { return_yields_ = enabled; }
    // Differential reference for the host-only device ownership path. The
    // interval, device order and serialized simulation state are unchanged.
    void set_owned_device_intervals(bool enabled) { owned_device_intervals_ = enabled; }
    std::uint64_t cycle() const { return cycle_; }
    std::size_t machine_count() const { return machines_.size(); }
    gba::GbaLinkHub& cable();
    const GbaSessionCounters& counters() const { return counters_; }
private:
    void bind(GbaInstance&);
    void capture(GbaInstance&);
    GbaSessionConfig config_;
    std::vector<std::unique_ptr<GbaInstance>> machines_;
    std::unique_ptr<gba::GbaLinkHub> cable_;
    std::unique_ptr<gba::GbaWirelessDomain> wireless_;
    std::vector<std::uint8_t> link_state() const;
    std::uint64_t cycle_ = 0;
    bool native_slices_ = false;
    bool return_yields_ = true;
    bool owned_device_intervals_ = true;
    GbaSessionCounters counters_;
};
} // namespace gbarecomp

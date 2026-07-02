#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

// The fast-forwardable season clock. Phase 6 already injects time as a
// function (Scheduler::Clock, epoch seconds); this is the simulation-side
// implementation of that seam -- the SeasonSimulator advances it past lock /
// kickoff / payout instants and the unmodified Phase 6 scheduler fires exactly
// as it would against the real wall clock. Atomic so a background scheduler
// thread (live-demo mode) may read it while the harness advances it.
namespace exchange::sim {

class SimulatedClock {
public:
    explicit SimulatedClock(std::int64_t start_epoch_s) : now_s_(start_epoch_s) {}

    std::int64_t now() const { return now_s_.load(std::memory_order_relaxed); }

    // Monotonic: advancing to the past is a no-op, never a rewind (re-firing a
    // time window the scheduler already handled would be harmless -- lock and
    // payout are idempotent -- but a rewinding clock has no real-world analogue
    // and would only mask harness bugs).
    void advance_to(std::int64_t epoch_s) {
        std::int64_t current = now_s_.load(std::memory_order_relaxed);
        while (epoch_s > current &&
               !now_s_.compare_exchange_weak(current, epoch_s, std::memory_order_relaxed)) {
        }
    }

    void advance_by(std::int64_t seconds) { now_s_.fetch_add(seconds, std::memory_order_relaxed); }

    // Adapter for the injected-clock seams (Scheduler::Clock and the world's
    // result gate). The returned function borrows this clock.
    std::function<std::int64_t()> fn() {
        return [this] { return now(); };
    }

private:
    std::atomic<std::int64_t> now_s_;
};

}  // namespace exchange::sim

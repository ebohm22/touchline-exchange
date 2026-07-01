#include "exchange/app/scheduler.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <utility>

namespace exchange::server::app {

namespace {
// Timing rules: lock one hour before the gameweek's first kickoff,
// pay one day after its last match concludes (a match is taken to last two hours).
constexpr std::int64_t kLockLeadSeconds = 3600;
constexpr std::int64_t kMatchDurationSeconds = 2 * 3600;
constexpr std::int64_t kPayoutDelaySeconds = 24 * 3600;
}  // namespace

Scheduler::Scheduler(const custody::SeasonProvider& season, custody::DividendEngine& dividends, Clock clock)
    : season_(season), dividends_(dividends), clock_(std::move(clock)) {
    // Derive each gameweek's lock/payout window from its fixtures' kickoff times.
    std::map<std::uint32_t, GameweekTiming> by_gameweek;
    for (const auto& f : season_.fixtures()) {
        auto& t = by_gameweek[f.gameweek];
        if (t.fixtures.empty()) {
            t.gameweek = f.gameweek;
            t.lock_time = std::numeric_limits<std::int64_t>::max();
            t.payout_time = std::numeric_limits<std::int64_t>::min();
        }
        t.lock_time = std::min(t.lock_time, f.kickoff_epoch_s - kLockLeadSeconds);
        t.payout_time =
            std::max(t.payout_time, f.kickoff_epoch_s + kMatchDurationSeconds + kPayoutDelaySeconds);
        t.fixtures.push_back(f);
    }
    for (auto& [gameweek, timing] : by_gameweek) {
        (void)gameweek;
        timings_.push_back(std::move(timing));
    }
}

void Scheduler::tick() {
    const std::int64_t now = clock_();
    for (const auto& t : timings_) {
        if (now >= t.lock_time && !dividends_.is_snapshotted(t.gameweek)) {
            dividends_.snapshot(t.gameweek);
        }
        if (now >= t.payout_time && !dividends_.is_paid(t.gameweek)) {
            dividends_.pay(t.gameweek, t.fixtures, season_.results(t.gameweek));
        }
    }
}

void Scheduler::run(std::int64_t poll_interval_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopped_) {
        lock.unlock();
        tick();
        lock.lock();
        cv_.wait_for(lock, std::chrono::milliseconds(poll_interval_ms), [this] { return stopped_; });
    }
}

void Scheduler::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
    }
    cv_.notify_all();
}

}  // namespace exchange::server::app

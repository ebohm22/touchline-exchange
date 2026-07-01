#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include "exchange/custody/dividend_engine.hpp"
#include "exchange/custody/season_provider.hpp"

namespace exchange::server::app {

// The gameweek clock: a lightweight timer that fires the two
// time-based events -- lock (record-date snapshot) and payout -- against fixture
// times, rather than order flow. Time is injected (a clock function) so tests
// advance it deterministically; production passes a real wall-clock. The actual
// lock/payout work is idempotent in DividendEngine, so re-ticking is harmless.
class Scheduler {
public:
    using Clock = std::function<std::int64_t()>;  // epoch seconds

    Scheduler(const custody::SeasonProvider& season, custody::DividendEngine& dividends, Clock clock);

    // Fire every lock/payout event that is due as of clock() now. Snapshot is
    // checked before payout for each gameweek, so a single tick can lock and pay
    // a gameweek whose whole window has elapsed. Safe to call repeatedly.
    void tick();

    // Background loop: tick() then wait poll_interval_ms (interruptible), until
    // stop(). Intended to run on its own thread.
    void run(std::int64_t poll_interval_ms);
    void stop();

private:
    struct GameweekTiming {
        std::uint32_t gameweek;
        std::int64_t lock_time;
        std::int64_t payout_time;
        std::vector<custody::Fixture> fixtures;
    };

    const custody::SeasonProvider& season_;
    custody::DividendEngine& dividends_;
    Clock clock_;
    std::vector<GameweekTiming> timings_;

    std::mutex mutex_;
    std::condition_variable cv_;
    bool stopped_ = false;
};

}  // namespace exchange::server::app

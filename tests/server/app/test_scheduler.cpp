// Scheduler specification: with an injected clock, it fires
// the record-date snapshot one hour before first kickoff and the payout one day
// after the last match, each once.

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/app/scheduler.hpp"
#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/dividend_engine.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/season_provider.hpp"

using namespace exchange;
using namespace exchange::custody;
using namespace exchange::server::app;

TEST_CASE("01 the scheduler locks before kickoff and pays after the match window", "[scheduler]") {
    // One fixture, gameweek 1, kickoff at epoch 1'000'000.
    // lock   = 1'000'000 - 3600            = 996'400
    // payout = 1'000'000 + 7200 + 86'400   = 1'093'600
    StaticSeasonProvider season({Fixture{1, 1, "ARS", "CHE", 1'000'000}}, {MatchResult{1, 2, 0, true}});

    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 0);
    ledger.issue_shares(2, "ARS", 10);  // broker 2 holds 10 ARS
    DividendEngine div(ledger, store, DividendFormula{});

    std::int64_t now = 0;
    Scheduler sched(season, div, [&now] { return now; });

    // Before lock: nothing happens.
    now = 996'000;
    sched.tick();
    REQUIRE_FALSE(div.is_snapshotted(1));

    // After lock, before payout: the record-date snapshot is taken.
    now = 1'000'000;
    sched.tick();
    REQUIRE(div.is_snapshotted(1));
    REQUIRE_FALSE(div.is_paid(1));

    // After the payout time: the dividend is paid (ARS 2-0 => 70/share * 10).
    now = 1'093'601;
    sched.tick();
    REQUIRE(div.is_paid(1));
    REQUIRE(ledger.cash(2) == 700);
}

// DividendEngine specification: a record-date snapshot at lock, an
// integer floored-at-zero dividend from results at payout, credited to the
// LOCKED holdings, idempotent per gameweek.

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/dividend_engine.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/season_provider.hpp"
#include "exchange/custody/types.hpp"

using namespace exchange;
using namespace exchange::custody;

namespace {

// ARS (home) vs CHE (away), gameweek 1.
std::vector<Fixture> gw1_fixtures() {
    return {Fixture{1, 1, "ARS", "CHE", 1'000'000}};
}
std::vector<MatchResult> gw1_ars_win_2_0() {
    return {MatchResult{1, 2, 0, true}};  // ARS 2-0 CHE
}

}  // namespace

TEST_CASE("01 dividend per share sums win/goal/clean-sheet by the formula", "[dividend]") {
    NullStore store;
    CustodyLedger ledger(store);
    DividendEngine div(ledger, store, DividendFormula{});  // win 50, draw 20, loss 0, goal 5, clean 10

    // ARS won 2-0: win(50) + 2*goal(5) + clean sheet(10) = 70.
    REQUIRE(div.dividend_per_share(2, 0) == 70);
    // A 1-1 draw conceding: draw(20) + 1*goal(5) = 25.
    REQUIRE(div.dividend_per_share(1, 1) == 25);
    // A 0-3 loss conceding 3: loss(0) + 0 = 0.
    REQUIRE(div.dividend_per_share(0, 3) == 0);
}

TEST_CASE("02 a losing result floors the dividend at zero, never negative", "[dividend]") {
    NullStore store;
    CustodyLedger ledger(store);
    DividendFormula punitive{};
    punitive.loss_base = -100;  // even a punitive formula cannot pay a negative dividend
    DividendEngine div(ledger, store, punitive);

    REQUIRE(div.dividend_per_share(0, 2) == 0);
}

TEST_CASE("03 pay credits qty times dividend-per-share to snapshot holders", "[dividend]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 0);
    ledger.issue_shares(2, "ARS", 10);  // broker 2 holds 10 ARS
    DividendEngine div(ledger, store, DividendFormula{});

    div.snapshot(1);
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());

    REQUIRE(ledger.cash(2) == 10 * 70);  // 700
}

TEST_CASE("04 paying the same gameweek twice credits only once", "[dividend]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 0);
    ledger.issue_shares(2, "ARS", 10);
    DividendEngine div(ledger, store, DividendFormula{});

    div.snapshot(1);
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());  // replay

    REQUIRE(ledger.cash(2) == 700);
}

TEST_CASE("05 a broker who sells after lock still receives the locked-quantity dividend",
          "[dividend]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);
    ledger.issue_shares(2, "ARS", 10);
    DividendEngine div(ledger, store, DividendFormula{});

    // Record date: broker holds 10.
    div.snapshot(1);

    // After lock, the broker sells all 10 (live position -> 0).
    ledger.apply_account_fill(AccountFill{2, "ARS", Side::Sell, 1'000, 10, 0, 1});
    REQUIRE(ledger.position(2, "ARS") == 0);
    const Cents cash_before_payout = ledger.cash(2);

    // Payout still pays on the LOCKED 10 shares, not the current 0.
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());
    REQUIRE(ledger.cash(2) == cash_before_payout + 700);
}

TEST_CASE("06 snapshots and paid gameweeks survive a restart via the store", "[dividend]") {
    NullStore null_store;
    // Use a real map-backed store double to prove reload; NullStore drops state,
    // so exercise reload through two engines sharing one store's data.
    struct MemStore : NullStore {
        std::vector<PositionSnapshot> snaps;
        std::vector<std::uint32_t> paid;
        void add_snapshot_row(const PositionSnapshot& r) override { snaps.push_back(r); }
        std::vector<PositionSnapshot> load_snapshots() override { return snaps; }
        void mark_gameweek_paid(std::uint32_t gw) override { paid.push_back(gw); }
        std::vector<std::uint32_t> load_paid_gameweeks() override { return paid; }
    };
    MemStore store;
    CustodyLedger ledger(null_store);
    ledger.open_account(2, 0);
    ledger.issue_shares(2, "ARS", 10);

    {
        DividendEngine div(ledger, store, DividendFormula{});
        div.snapshot(1);
        div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());
    }
    // A restarted engine reloads snapshots + paid gameweeks: re-paying is a no-op.
    DividendEngine reloaded(ledger, store, DividendFormula{});
    REQUIRE(reloaded.is_snapshotted(1));
    REQUIRE(reloaded.is_paid(1));
    reloaded.pay(1, gw1_fixtures(), gw1_ars_win_2_0());
    REQUIRE(ledger.cash(2) == 700);  // still once
}

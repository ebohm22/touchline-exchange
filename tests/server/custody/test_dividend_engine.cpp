// DividendEngine specification: a record-date snapshot at lock, an
// integer floored-at-zero dividend from results at payout, credited to the
// LOCKED holdings, idempotent per gameweek.

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/config.hpp"
#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/dividend_engine.hpp"
#include "exchange/custody/margin_engine.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/price_oracle.hpp"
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

class MapOracle : public PriceOracle {
public:
    void set(const Symbol& s, Price p) { prices_[s] = p; }
    Price last_price(const Symbol& s) const override {
        auto it = prices_.find(s);
        return it == prices_.end() ? 0 : it->second;
    }

private:
    std::unordered_map<Symbol, Price> prices_;
};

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

TEST_CASE("07 an account short at lock pays the dividend rather than receiving it", "[dividend]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);
    ledger.apply_account_fill(AccountFill{2, "ARS", Side::Sell, 100, 10, 0, 1});  // short 10, cash +1'000
    REQUIRE(ledger.position(2, "ARS") == -10);
    const Cents cash_before_payout = ledger.cash(2);

    DividendEngine div(ledger, store, DividendFormula{});
    div.snapshot(1);
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());  // dps 70; short 10 -> debit 700

    REQUIRE(ledger.cash(2) == cash_before_payout - 700);
}

TEST_CASE("08 lock-window arbitrage regression: shorting across a dividend event costs "
          "exactly the dividend when price is unchanged, never a free ride",
          "[dividend]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 0);
    ledger.apply_account_fill(AccountFill{2, "ARS", Side::Sell, 1'000, 10, 0, 1});  // short just before lock
    REQUIRE(ledger.cash(2) == 10'000);

    DividendEngine div(ledger, store, DividendFormula{});
    div.snapshot(1);
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());  // dps 70 -> debit 700
    REQUIRE(ledger.cash(2) == 9'300);

    ledger.apply_account_fill(AccountFill{2, "ARS", Side::Buy, 1'000, 10, 0, 2});  // cover, same price
    REQUIRE(ledger.position(2, "ARS") == 0);

    // Net P&L is exactly -700 (the dividend cost): price didn't move, so a
    // short across the lock is not free -- it pays precisely what a long
    // holder would have received, never less.
    REQUIRE(ledger.cash(2) == -700);
}

TEST_CASE("09 a payout-induced margin breach is re-checked synchronously within pay()", "[dividend]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 2'000);
    ledger.apply_account_fill(AccountFill{2, "ARS", Side::Sell, 100, 10, 0, 1});  // cash 3'000, short 10 @ 100

    MapOracle prices;
    prices.set("ARS", 100);
    MarginEngine engine(ledger, prices, MarginConfig{});
    engine.on_position_changed(2, "ARS");
    REQUIRE_FALSE(engine.state(2).breached);  // equity 2'000 >= 0.3 * 1'000

    DividendFormula big_dividend{};
    big_dividend.win_base = 290;
    big_dividend.goal_bonus = 0;
    big_dividend.clean_sheet_bonus = 0;
    big_dividend.draw_base = 0;
    big_dividend.loss_base = 0;
    DividendEngine div(ledger, store, big_dividend, &engine);

    int fired = 0;
    engine.set_breach_handler([&](AccountId, const Symbol&, MarginState) { ++fired; });

    div.snapshot(1);
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());  // dps 290 -> debit 2'900, cash 3'000-2'900=100

    REQUIRE(fired == 1);
    REQUIRE(engine.state(2).breached);  // equity 100 - 1'000 = -900 < 0.3 * 1'000
}

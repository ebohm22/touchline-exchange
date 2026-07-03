// MarginEngine specification: synchronous, event-driven mark-to-market and
// maintenance-breach detection for short positions. Re-marking happens from
// three hooks (position change, price tick, dividend payout) -- never
// scheduler polling -- and only for accounts actually holding a short in the
// symbol that changed.

#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/margin_engine.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"

using namespace exchange;
using namespace exchange::custody;

namespace {

// Tracks last_price() call counts per symbol, so a test can prove an
// unaffected account's state was never recomputed (it would have called
// last_price for the symbols THAT account holds).
class SpyOracle : public PriceOracle {
public:
    void set(const Symbol& s, Price p) { prices_[s] = p; }
    Price last_price(const Symbol& s) const override {
        ++calls_by_symbol_[s];
        auto it = prices_.find(s);
        return it == prices_.end() ? 0 : it->second;
    }
    int calls(const Symbol& s) const {
        auto it = calls_by_symbol_.find(s);
        return it == calls_by_symbol_.end() ? 0 : it->second;
    }

private:
    std::unordered_map<Symbol, Price> prices_;
    mutable std::unordered_map<Symbol, int> calls_by_symbol_;
};

AccountFill sell(AccountId a, const Symbol& s, Price price, Qty qty, std::uint64_t seq) {
    return AccountFill{a, s, Side::Sell, price, qty, /*order_id*/ 0, seq};
}
AccountFill buy(AccountId a, const Symbol& s, Price price, Qty qty, std::uint64_t seq) {
    return AccountFill{a, s, Side::Buy, price, qty, /*order_id*/ 0, seq};
}

}  // namespace

TEST_CASE("01 equity and short_liability track a price move against an open short", "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 100'000);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));  // position -10, cash 100'000 + 1'000 = 101'000

    SpyOracle oracle;
    oracle.set("ARS", 100);
    MarginEngine engine(ledger, oracle, MarginConfig{});
    engine.on_position_changed(2, "ARS");

    MarginState st = engine.state(2);
    REQUIRE(st.equity == 100'000);       // 101'000 cash - 10*100 marked position
    REQUIRE(st.short_liability == 1'000);
    REQUIRE_FALSE(st.breached);

    oracle.set("ARS", 200);  // price moves against the short
    engine.on_price_update("ARS", 200);

    st = engine.state(2);
    REQUIRE(st.equity == 99'000);         // 101'000 - 10*200
    REQUIRE(st.short_liability == 2'000);
}

TEST_CASE("02 a maintenance breach fires the handler exactly once, not per tick", "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 2'000);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));  // position -10, cash 3'000

    SpyOracle oracle;
    oracle.set("ARS", 100);
    MarginEngine engine(ledger, oracle, MarginConfig{});
    engine.on_position_changed(2, "ARS");  // not breached yet

    int fired = 0;
    engine.set_breach_handler([&](AccountId, const Symbol&, MarginState) { ++fired; });

    oracle.set("ARS", 1'000);  // equity 3'000 - 10'000 = -7'000; short_liability 10'000; maintenance 3'000
    engine.on_price_update("ARS", 1'000);
    REQUIRE(fired == 1);
    REQUIRE(engine.state(2).breached);

    engine.on_price_update("ARS", 1'000);  // repeat tick, still breached: must not re-fire
    REQUIRE(fired == 1);
}

TEST_CASE("03 a price update only rechecks accounts actually short in that symbol", "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);
    ledger.open_account(3, 1'000'000);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));  // account 2 short ARS only
    ledger.apply_account_fill(sell(3, "CHE", 100, 10, 2));  // account 3 short CHE only

    SpyOracle oracle;
    oracle.set("ARS", 100);
    oracle.set("CHE", 100);
    MarginEngine engine(ledger, oracle, MarginConfig{});
    engine.on_position_changed(2, "ARS");
    engine.on_position_changed(3, "CHE");

    const int ars_calls_before = oracle.calls("ARS");
    oracle.set("CHE", 150);
    engine.on_price_update("CHE", 150);  // must only recheck account 3 (CHE), never touch account 2 (ARS)

    REQUIRE(oracle.calls("ARS") == ars_calls_before);  // account 2 was never recomputed
}

TEST_CASE("04 a grace window lets a breach self-cure before the deadline without firing",
          "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 2'000);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));

    SpyOracle oracle;
    oracle.set("ARS", 100);
    MarginConfig cfg;
    cfg.grace_window_s = 100;
    MarginEngine engine(ledger, oracle, cfg);
    engine.on_position_changed(2, "ARS", /*now_s=*/0);

    int fired = 0;
    engine.set_breach_handler([&](AccountId, const Symbol&, MarginState) { ++fired; });

    oracle.set("ARS", 1'000);  // breach begins at now_s=1000; deadline = 1100
    engine.on_price_update("ARS", 1'000, /*now_s=*/1'000);
    REQUIRE(fired == 0);  // grace window just started, not yet expired

    oracle.set("ARS", 100);  // covers/resolves before the deadline
    engine.on_price_update("ARS", 100, /*now_s=*/1'050);
    REQUIRE(fired == 0);
    REQUIRE_FALSE(engine.state(2).breached);
}

TEST_CASE("05 a grace window fires once the deadline passes with the breach unresolved",
          "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 2'000);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));

    SpyOracle oracle;
    oracle.set("ARS", 100);
    MarginConfig cfg;
    cfg.grace_window_s = 100;
    MarginEngine engine(ledger, oracle, cfg);
    engine.on_position_changed(2, "ARS", /*now_s=*/0);

    int fired = 0;
    engine.set_breach_handler([&](AccountId, const Symbol&, MarginState) { ++fired; });

    oracle.set("ARS", 1'000);
    engine.on_price_update("ARS", 1'000, /*now_s=*/1'000);  // breach begins, deadline 1100
    REQUIRE(fired == 0);

    engine.on_price_update("ARS", 1'000, /*now_s=*/1'101);  // still breached, past the deadline
    REQUIRE(fired == 1);
}

TEST_CASE("06 on_dividend_paid re-checks the affected accounts", "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 2'000);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));  // position -10, cash 3'000

    SpyOracle oracle;
    oracle.set("ARS", 100);
    MarginEngine engine(ledger, oracle, MarginConfig{});
    engine.on_position_changed(2, "ARS");
    REQUIRE_FALSE(engine.state(2).breached);

    // A dividend debit lands directly in the ledger (as DividendEngine::pay
    // would do), then the harness calls on_dividend_paid to re-check margin.
    ledger.credit_cash(2, -2'900);  // cash 3'000 -> 100

    int fired = 0;
    engine.set_breach_handler([&](AccountId, const Symbol&, MarginState) { ++fired; });
    engine.on_dividend_paid(1, {2});

    REQUIRE(fired == 1);
    REQUIRE(engine.state(2).breached);
}

TEST_CASE("07 margin_consistency_check agrees with a raw ledger scan", "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));

    SpyOracle oracle;
    oracle.set("ARS", 150);
    MarginEngine engine(ledger, oracle, MarginConfig{});
    engine.on_position_changed(2, "ARS");

    REQUIRE(margin_consistency_check(ledger, engine, oracle));

    // A short position the engine was never told about (hook skipped) is a
    // real desync -- proves the check isn't a tautology.
    ledger.open_account(3, 1'000'000);
    ledger.apply_account_fill(sell(3, "CHE", 50, 4, 2));  // engine.on_position_changed(3, "CHE") NOT called
    oracle.set("CHE", 50);

    REQUIRE_FALSE(margin_consistency_check(ledger, engine, oracle));
}

TEST_CASE("09 max_additional_short's estimate is consistent with try_reserve_sell's own gate",
          "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 1'000'000);  // ample issuance: cap is not the binding constraint
    ledger.open_account(2, 1'000'000);

    SpyOracle oracle;
    oracle.set("ARS", 500);
    MarginConfig cfg;  // initial_buffer 0.5

    const Shares headroom = max_additional_short(ledger, oracle, 2, "ARS", cfg);
    REQUIRE(headroom == 1'333);

    REQUIRE(ledger.try_reserve_sell(2, "ARS", headroom, &oracle, &cfg) == ReserveOutcome::Ok);

    NullStore store2;
    CustodyLedger ledger2(store2);
    ledger2.issue_shares(HOUSE_ACCOUNT, "ARS", 1'000'000);
    ledger2.open_account(3, 1'000'000);
    REQUIRE(ledger2.try_reserve_sell(3, "ARS", headroom + 1, &oracle, &cfg) ==
            ReserveOutcome::InsufficientMargin);
}

TEST_CASE("10 max_additional_short accounts for short liability already held in other symbols",
          "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 1'000'000);  // ample issuance: cap is not the binding constraint
    ledger.open_account(2, 10'000);
    ledger.apply_account_fill(sell(2, "CHE", 100, 10, 1));  // cash 11'000, short 10 CHE @ 100

    SpyOracle oracle;
    oracle.set("CHE", 100);
    oracle.set("ARS", 500);
    MarginConfig cfg;

    REQUIRE(max_additional_short(ledger, oracle, 2, "ARS", cfg) == 11);
}

TEST_CASE("11 a symbol with no known price yields zero headroom", "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    SpyOracle oracle;  // "ARS" never set -> last_price returns 0
    MarginConfig cfg;

    REQUIRE(max_additional_short(ledger, oracle, 2, "ARS", cfg) == 0);
}

TEST_CASE("12 max_additional_short also respects the aggregate short-interest cap",
          "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 100);  // cap 40% => 40 shares
    ledger.open_account(2, 1'000'000'000);           // margin is not the binding constraint here
    ledger.apply_account_fill(sell(2, "ARS", 10, 30, 1));  // already short 30

    SpyOracle oracle;
    oracle.set("ARS", 10);  // cheap: margin headroom would otherwise be huge
    MarginConfig cfg;

    // Cap headroom: 40 - 30 = 10, far smaller than the margin-only estimate.
    REQUIRE(max_additional_short(ledger, oracle, 2, "ARS", cfg) == 10);
}

TEST_CASE("08 covering a short back to flat clears the breach latch", "[margin-engine]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 2'000);
    ledger.apply_account_fill(sell(2, "ARS", 100, 10, 1));

    SpyOracle oracle;
    oracle.set("ARS", 100);
    MarginEngine engine(ledger, oracle, MarginConfig{});
    engine.on_position_changed(2, "ARS");

    oracle.set("ARS", 1'000);
    engine.on_price_update("ARS", 1'000);  // breaches
    REQUIRE(engine.state(2).breached);

    ledger.apply_account_fill(buy(2, "ARS", 1'000, 10, 2));  // covers the whole short
    engine.on_position_changed(2, "ARS");

    REQUIRE_FALSE(engine.state(2).breached);
    REQUIRE(engine.state(2).short_liability == 0);
}

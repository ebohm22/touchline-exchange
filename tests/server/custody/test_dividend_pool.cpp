// Closed-economy specification: the transaction fee
// and IPO-proceeds diversion fund a system-level DividendPool; pool-funded
// dividends draw from it (pro-rata haircut rather than ever going negative);
// short pay-in-lieu is collected into it; and Σ(all account cash) + pool.balance
// is conserved across every fee and dividend movement (the zero-sum invariant).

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

std::vector<Fixture> gw1_fixtures() { return {Fixture{1, 1, "ARS", "CHE", 1'000'000}}; }
std::vector<MatchResult> gw1_ars_win_2_0() { return {MatchResult{1, 2, 0, true}}; }  // dps = 70

EconomyConfig closed_economy(std::int64_t fee_bps, std::int64_t ipo_bps) {
    EconomyConfig e;
    e.transaction_fee_bps = fee_bps;
    e.ipo_proceeds_pool_bps = ipo_bps;
    e.pool_funded_dividends = true;
    return e;
}

}  // namespace

TEST_CASE("11 the transaction fee is charged to both sides of a fill and credited to the pool",
          "[pool][fee]") {
    NullStore store;
    CustodyLedger ledger(store, closed_economy(/*fee*/ 100, /*ipo*/ 0));  // 1% per side
    ledger.open_account(2, 1'000'000);
    ledger.open_account(3, 1'000'000);
    ledger.issue_shares(3, "ARS", 100);  // seller 3 has inventory (no cash move)

    // A trade at 1000 x 10 = 10'000 notional; fee = 1% = 100 per side.
    ledger.apply_account_fill(AccountFill{2, "ARS", Side::Buy, 1'000, 10, 0, 1});
    ledger.apply_account_fill(AccountFill{3, "ARS", Side::Sell, 1'000, 10, 0, 1});

    REQUIRE(ledger.cash(2) == 1'000'000 - 10'000 - 100);  // buyer pays notional + fee
    REQUIRE(ledger.cash(3) == 1'000'000 + 10'000 - 100);  // seller receives notional - fee
    REQUIRE(ledger.dividend_pool_balance() == 200);       // both fees landed in the pool
}

TEST_CASE("12 the house's IPO sale diverts a fraction of proceeds to the pool", "[pool][ipo]") {
    NullStore store;
    CustodyLedger ledger(store, closed_economy(/*fee*/ 0, /*ipo*/ 3000));  // 30% diversion
    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 100);

    // House sells 10 @ 1000 = 10'000 proceeds; 30% = 3'000 routed to the pool.
    ledger.apply_account_fill(AccountFill{HOUSE_ACCOUNT, "ARS", Side::Sell, 1'000, 10, 0, 1});
    REQUIRE(ledger.cash(HOUSE_ACCOUNT) == 7'000);
    REQUIRE(ledger.dividend_pool_balance() == 3'000);

    // A NON-house sell never diverts (diversion is the underwriter's alone).
    ledger.open_account(2, 0);
    ledger.issue_shares(2, "ARS", 10);
    ledger.apply_account_fill(AccountFill{2, "ARS", Side::Sell, 1'000, 10, 0, 2});
    REQUIRE(ledger.cash(2) == 10'000);                    // full proceeds, no diversion
    REQUIRE(ledger.dividend_pool_balance() == 3'000);     // pool unchanged
}

TEST_CASE("13 a short's dividend pay-in-lieu is collected INTO the pool and funds the long",
          "[pool][dividend][short]") {
    NullStore store;
    CustodyLedger ledger(store, closed_economy(/*fee*/ 0, /*ipo*/ 0));
    ledger.open_account(2, 0);
    ledger.open_account(3, 100'000);
    ledger.issue_shares(2, "ARS", 10);                                     // broker 2 long 10
    ledger.apply_account_fill(AccountFill{3, "ARS", Side::Sell, 1'000, 10, 0, 1});  // broker 3 short 10

    DividendEngine div(ledger, store, DividendFormula{}, /*margin*/ nullptr, /*pool_funded*/ true);
    div.snapshot(1);
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());  // dps 70

    // The short pays 700 into the pool; the long is paid 700 straight back out.
    REQUIRE(ledger.cash(2) == 700);                       // long paid in full from the pool
    REQUIRE(ledger.cash(3) == 100'000 + 10'000 - 700);    // short's sale proceeds, minus pay-in-lieu
    REQUIRE(ledger.dividend_pool_balance() == 0);         // loop closed exactly
}

TEST_CASE("14 an underfunded pool haircuts long dividends pro-rata and never goes negative",
          "[pool][dividend][haircut]") {
    NullStore store;
    CustodyLedger ledger(store, closed_economy(/*fee*/ 100, /*ipo*/ 0));  // 1% fee seeds the pool
    ledger.open_account(2, 1'000'000);
    ledger.open_account(3, 1'000'000);
    ledger.issue_shares(3, "ARS", 100);

    const Cents initial_total = ledger.total_system_cash();
    REQUIRE(initial_total == 2'000'000);

    // One trade seeds the pool with 200 (100 fee each side); afterwards broker 2
    // holds 10 ARS and broker 3 holds 90.
    ledger.apply_account_fill(AccountFill{2, "ARS", Side::Buy, 1'000, 10, 0, 1});
    ledger.apply_account_fill(AccountFill{3, "ARS", Side::Sell, 1'000, 10, 0, 1});
    REQUIRE(ledger.dividend_pool_balance() == 200);

    DividendEngine div(ledger, store, DividendFormula{}, /*margin*/ nullptr, /*pool_funded*/ true);
    div.snapshot(1);
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());  // dps 70; total owed = 70*(10+90) = 7'000 >> 200

    // Pro-rata haircut ratio 200/7000: broker 2 owed 700 -> 20, broker 3 owed
    // 6300 -> 180. The pool is fully drained (never below zero) and conservation
    // holds to the cent.
    REQUIRE(ledger.cash(2) == 1'000'000 - 10'000 - 100 + 20);
    REQUIRE(ledger.cash(3) == 1'000'000 + 10'000 - 100 + 180);
    REQUIRE(ledger.dividend_pool_balance() == 0);
    REQUIRE(ledger.total_system_cash() == initial_total);  // the zero-sum invariant
}

TEST_CASE("15 default (open) economy is unchanged: no fee, dividends unfunded, pool untouched",
          "[pool][dividend]") {
    NullStore store;
    CustodyLedger ledger(store);  // default EconomyConfig: everything off
    ledger.open_account(2, 0);
    ledger.open_account(3, 100'000);
    ledger.issue_shares(2, "ARS", 10);
    ledger.apply_account_fill(AccountFill{3, "ARS", Side::Buy, 1'000, 10, 0, 1});

    REQUIRE(ledger.cash(3) == 100'000 - 10'000);   // no fee deducted
    REQUIRE(ledger.dividend_pool_balance() == 0);

    // A long is paid the FULL dividend as unfunded new money, even with an empty
    // pool -- the open-economy behavior.
    DividendEngine div(ledger, store, DividendFormula{});  // pool_funded defaults false
    div.snapshot(1);
    div.pay(1, gw1_fixtures(), gw1_ars_win_2_0());
    REQUIRE(ledger.cash(2) == 700);                // full dividend, from nowhere
    REQUIRE(ledger.dividend_pool_balance() == 0);  // pool never involved
}

TEST_CASE("16 the pool balance is persisted and reloaded across a restart", "[pool][persistence]") {
    // A shared in-memory-model store isn't available, but the invariant is that
    // load_pool_balance() feeds the ledger's opening balance; verify via a fake.
    struct RecordingStore : public NullStore {
        Cents pool = 0;
        void set_pool_balance(Cents cents) override { pool = cents; }
        Cents load_pool_balance() override { return pool; }
    };
    RecordingStore store;
    {
        CustodyLedger ledger(store, closed_economy(/*fee*/ 500, /*ipo*/ 0));
        ledger.open_account(2, 1'000'000);
        ledger.open_account(3, 0);
        ledger.issue_shares(3, "ARS", 10);
        ledger.apply_account_fill(AccountFill{2, "ARS", Side::Buy, 1'000, 10, 0, 1});
        REQUIRE(store.pool > 0);  // fee written through
    }
    // A fresh ledger over the same store reloads the pool it left behind.
    CustodyLedger reloaded(store, closed_economy(/*fee*/ 500, /*ipo*/ 0));
    REQUIRE(reloaded.dividend_pool_balance() == store.pool);
}

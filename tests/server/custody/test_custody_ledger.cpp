// CustodyLedger specification: the single source of truth for cash + share
// custody, driven only by account-attributed fills. Double-entry: every trade is
// two opposite movements. Idempotent on (fill_seq, side). Integrity invariant:
// issued shares == house remaining + Σ broker holdings, at all times.

#include <atomic>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/persistent_store.hpp"
#include "exchange/custody/price_oracle.hpp"
#include "exchange/custody/types.hpp"

using namespace exchange;
using namespace exchange::custody;

namespace {

// A trivial map-backed PriceOracle for net_worth tests.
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

AccountFill buy(AccountId a, const Symbol& s, Price price, Qty qty, std::uint64_t seq) {
    return AccountFill{a, s, Side::Buy, price, qty, /*order_id*/ 0, seq};
}
AccountFill sell(AccountId a, const Symbol& s, Price price, Qty qty, std::uint64_t seq) {
    return AccountFill{a, s, Side::Sell, price, qty, /*order_id*/ 0, seq};
}

}  // namespace

TEST_CASE("01 a buy fill debits cash and credits shares by exactly price times qty", "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    ledger.apply_account_fill(buy(2, "ARS", 500, 10, 1));

    REQUIRE(ledger.cash(2) == 995'000);
    REQUIRE(ledger.position(2, "ARS") == 10);
}

TEST_CASE("02 a sell fill credits cash and debits shares", "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);
    ledger.apply_account_fill(buy(2, "ARS", 500, 10, 1));

    ledger.apply_account_fill(sell(2, "ARS", 600, 4, 2));

    REQUIRE(ledger.cash(2) == 995'000 + 2'400);
    REQUIRE(ledger.position(2, "ARS") == 6);
}

TEST_CASE("03 issue_shares creates shares without moving cash", "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);

    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 1'000);

    REQUIRE(ledger.position(HOUSE_ACCOUNT, "ARS") == 1'000);
    REQUIRE(ledger.cash(HOUSE_ACCOUNT) == 0);
    REQUIRE(ledger.integrity_check("ARS").issued == 1'000);
}

TEST_CASE("04 re-applying the same (fill_seq, side) is a no-op", "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    ledger.apply_account_fill(buy(2, "ARS", 500, 10, 7));
    ledger.apply_account_fill(buy(2, "ARS", 500, 10, 7));  // replay

    REQUIRE(ledger.cash(2) == 995'000);
    REQUIRE(ledger.position(2, "ARS") == 10);
}

TEST_CASE("05 the two sides of one match are distinct events and both apply", "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);
    ledger.open_account(3, 1'000'000);
    ledger.issue_shares(3, "ARS", 100);

    // One match, fill_seq == 9: buyer (2) and seller (3) share the sequence.
    ledger.apply_account_fill(buy(2, "ARS", 500, 10, 9));
    ledger.apply_account_fill(sell(3, "ARS", 500, 10, 9));

    REQUIRE(ledger.cash(2) == 995'000);
    REQUIRE(ledger.position(2, "ARS") == 10);
    REQUIRE(ledger.cash(3) == 1'005'000);
    REQUIRE(ledger.position(3, "ARS") == 90);
}

TEST_CASE("06 net_worth is cash plus shares times last price", "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);
    ledger.apply_account_fill(buy(2, "ARS", 500, 10, 1));

    MapOracle oracle;
    oracle.set("ARS", 700);

    NetWorth nw = ledger.net_worth(2, oracle);
    REQUIRE(nw.cash == 995'000);
    REQUIRE(nw.holdings_value == 7'000);
    REQUIRE(nw.total == 1'002'000);
}

TEST_CASE("07 integrity: issued equals house remaining plus broker holdings after a transfer",
          "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 100);

    // Broker 2 buys 30 from the house: both sides attributed (same fill_seq).
    ledger.apply_account_fill(sell(HOUSE_ACCOUNT, "ARS", 500, 30, 1));
    ledger.apply_account_fill(buy(2, "ARS", 500, 30, 1));

    IntegrityReport r = ledger.integrity_check("ARS");
    REQUIRE(r.issued == 100);
    REQUIRE(r.house_remaining == 70);
    REQUIRE(r.sum_broker == 30);
    REQUIRE(r.balanced);
    REQUIRE(ledger.integrity_ok());
}

TEST_CASE("08 concurrent apply_account_fill of distinct fills is race-free", "[custody-ledger]") {
    constexpr int kThreads = 8;
    constexpr int kPerThread = 100;

    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kPerThread; ++i) {
                auto seq = static_cast<std::uint64_t>(t * kPerThread + i + 1);
                ledger.apply_account_fill(buy(2, "ARS", 1, 1, seq));
            }
        });
    }
    for (auto& th : threads) th.join();

    REQUIRE(ledger.position(2, "ARS") == kThreads * kPerThread);
    REQUIRE(ledger.cash(2) == 1'000'000 - kThreads * kPerThread);
}

TEST_CASE("09 concurrent share reservations never exceed the held position", "[custody-ledger]") {
    // The check-then-fill race: many concurrent one-share reservations against a
    // fixed holding must grant EXACTLY the position, never more (that would let
    // an account oversell). try_reserve_sell is the atomic gate; passing no
    // oracle/config is the "shorting disabled" mode, irrelevant here since the
    // reservations never go beyond the held position.
    constexpr int kThreads = 8;
    constexpr int kPerThread = 20;  // 160 attempts against 50 shares
    constexpr Shares kHeld = 50;

    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(2, "ARS", kHeld);

    std::atomic<int> granted{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kPerThread; ++i) {
                if (ledger.try_reserve_sell(2, "ARS", 1, nullptr, nullptr) == ReserveOutcome::Ok) {
                    granted.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) th.join();

    REQUIRE(granted.load() == kHeld);
    REQUIRE(ledger.reserved(2, "ARS") == kHeld);
    REQUIRE(ledger.available(2, "ARS") == 0);
}

TEST_CASE("10 a sell within held position is accepted with no margin system configured",
          "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(2, "ARS", 50);

    auto outcome = ledger.try_reserve_sell(2, "ARS", 50, nullptr, nullptr);

    REQUIRE(outcome == ReserveOutcome::Ok);
    REQUIRE(ledger.reserved(2, "ARS") == 50);
}

TEST_CASE("11 a sell beyond held position is rejected as shorting-disabled with no margin config",
          "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    auto outcome = ledger.try_reserve_sell(2, "ARS", 5, nullptr, nullptr);  // holds 0

    REQUIRE(outcome == ReserveOutcome::ShortingDisabled);
    REQUIRE(ledger.reserved(2, "ARS") == 0);
}

TEST_CASE("12 a sell beyond held position opens a short when equity covers initial margin",
          "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 10'000);  // ample issuance, cap is not the binding constraint
    ledger.open_account(2, 1'000'000);  // ample cash, no ARS position
    MapOracle oracle;
    oracle.set("ARS", 500);
    MarginConfig cfg;  // defaults: initial_buffer 0.5

    // Short 10 @500: short_liability = 5'000, required equity = 7'500 <= 1,000,000.
    auto outcome = ledger.try_reserve_sell(2, "ARS", 10, &oracle, &cfg);

    REQUIRE(outcome == ReserveOutcome::Ok);
    REQUIRE(ledger.reserved(2, "ARS") == 10);
}

TEST_CASE("13 a sell beyond held position is rejected for insufficient equity, no partial reservation",
          "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000);  // tiny cash, no ARS position
    MapOracle oracle;
    oracle.set("ARS", 500);
    MarginConfig cfg;

    // Short 1'000 @500: short_liability = 500'000, required = 750'000 > equity 1'000.
    auto outcome = ledger.try_reserve_sell(2, "ARS", 1'000, &oracle, &cfg);

    REQUIRE(outcome == ReserveOutcome::InsufficientMargin);
    REQUIRE(ledger.reserved(2, "ARS") == 0);
}

TEST_CASE("14 a sell that would push aggregate short interest over the cap is rejected "
          "even with ample margin",
          "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 100);  // issued=100, cap 40% => 40 shares
    ledger.open_account(2, 1'000'000);
    MapOracle oracle;
    oracle.set("ARS", 10);  // cheap, so margin is never the binding constraint
    MarginConfig cfg;

    auto outcome = ledger.try_reserve_sell(2, "ARS", 50, &oracle, &cfg);  // 50 > 40-share cap

    REQUIRE(outcome == ReserveOutcome::ShortInterestCapExceeded);
    REQUIRE(ledger.reserved(2, "ARS") == 0);
}

TEST_CASE("15 two accounts' sequential short opens: the second is rejected once the "
          "aggregate cap would be exceeded",
          "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.issue_shares(HOUSE_ACCOUNT, "ARS", 100);  // cap = 40 shares
    ledger.open_account(2, 1'000'000);
    ledger.open_account(3, 1'000'000);
    MapOracle oracle;
    oracle.set("ARS", 10);
    MarginConfig cfg;

    auto first = ledger.try_reserve_sell(2, "ARS", 30, &oracle, &cfg);   // aggregate -> 30, within cap
    auto second = ledger.try_reserve_sell(3, "ARS", 15, &oracle, &cfg);  // would push to 45 > 40

    REQUIRE(first == ReserveOutcome::Ok);
    REQUIRE(second == ReserveOutcome::ShortInterestCapExceeded);
    REQUIRE(ledger.reserved(2, "ARS") == 30);   // untouched by the second, rejected attempt
    REQUIRE(ledger.reserved(3, "ARS") == 0);
}

TEST_CASE("16 short_interest reflects actual filled short positions, not pending reservations",
          "[custody-ledger]") {
    NullStore store;
    CustodyLedger ledger(store);
    ledger.open_account(2, 1'000'000);

    ledger.apply_account_fill(sell(2, "ARS", 500, 10, 1));  // no prior position: goes to -10
    REQUIRE(ledger.position(2, "ARS") == -10);
    REQUIRE(ledger.short_interest("ARS") == 10);

    ledger.apply_account_fill(buy(2, "ARS", 500, 4, 2));  // covers 4: position -6
    REQUIRE(ledger.short_interest("ARS") == 6);
}

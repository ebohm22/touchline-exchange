// Market-balance metric specification: breadth, the
// performance-vs-price correlation, fundamentalist engagement, and archetype
// return dispersion, plus the pool projections -- all pure functions of a
// hand-built recording, the same discipline as the other projections.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "exchange/observer/projections.hpp"
#include "exchange/observer/season_metrics.hpp"

using namespace exchange::observer;
namespace custody = exchange::custody;

namespace {
constexpr custody::AccountId kHouse = custody::HOUSE_ACCOUNT;
}  // namespace

TEST_CASE("archetype_of strips the numeric instance suffix only", "[observer][metrics]") {
    REQUIRE(archetype_of("fundamentalist_3") == "fundamentalist");
    REQUIRE(archetype_of("biased_fan_12") == "biased_fan");   // internal underscore preserved
    REQUIRE(archetype_of("MarketMaker") == "MarketMaker");    // no suffix
    REQUIRE(archetype_of("noise_") == "noise_");              // trailing underscore, no digits
}

TEST_CASE("market-balance metrics: breadth, correlation, engagement", "[observer][metrics]") {
    SeasonRecording rec;
    rec.append(account_created_event(1, kHouse, "House", 0, true));
    rec.append(account_created_event(1, 2, "fundamentalist_1", 10'000, false));
    rec.append(account_created_event(1, 3, "fundamentalist_2", 10'000, false));
    rec.append(account_created_event(1, 4, "momentum_1", 10'000, false));
    rec.append(listing_event(1, "AAA", "Alpha", 100, 100));
    rec.append(listing_event(1, "BBB", "Beta", 100, 100));

    // AAA rises 100 -> 120; BBB falls 100 -> 80. f1 keeps 10 AAA; f2 buys then
    // sells all its BBB, ending flat (the zero-holdings value bot).
    rec.append(trade_event(2, 1, "AAA", 100, 10, 2, kHouse, exchange::Side::Buy));  // f1 long AAA
    rec.append(trade_event(2, 1, "AAA", 120, 5, 4, kHouse, exchange::Side::Buy));   // momentum pushes AAA up
    rec.append(trade_event(2, 1, "BBB", 100, 10, 3, kHouse, exchange::Side::Buy));  // f2 buys BBB
    rec.append(trade_event(2, 1, "BBB", 80, 10, 4, 3, exchange::Side::Sell));       // f2 sells all -> flat, BBB down

    // AAA thrashes (high performance), BBB thrashed (zero performance).
    rec.append(match_result_event(3, 1, "AAA", "BBB", 3, 0));
    rec.append(gameweek_boundary_event(4, 1));

    const custody::DividendFormula formula;  // win 50, goal 5, clean 10
    const MarketBalanceMetrics m = compute_market_balance(rec, formula, rec.latest_sequence());

    REQUIRE(m.clubs == 2);
    REQUIRE(m.clubs_below_open == 1);                                  // only BBB below open
    REQUIRE(m.breadth_below_open == Catch::Approx(0.5));
    REQUIRE(m.performance_price_correlation == Catch::Approx(1.0));    // merit and price move together

    REQUIRE(m.fundamentalist_bots == 2);
    REQUIRE(m.fundamentalist_active == 1);                            // f1 holds AAA, f2 is flat
    REQUIRE(m.fundamentalist_engagement == Catch::Approx(0.5));

    REQUIRE(m.archetype_count.at("fundamentalist") == 2);
    REQUIRE(m.archetype_count.at("momentum") == 1);
}

TEST_CASE("club_returns pairs cumulative performance with price return", "[observer][metrics]") {
    SeasonRecording rec;
    rec.append(account_created_event(1, kHouse, "House", 0, true));
    rec.append(listing_event(1, "AAA", "Alpha", 100, 100));
    rec.append(trade_event(2, 1, "AAA", 110, 1, 2, kHouse, exchange::Side::Buy));
    rec.append(match_result_event(3, 1, "AAA", "BBB", 2, 0));  // dps(2,0) = 50 + 10 + 10 = 70

    const auto rows = club_returns(rec, custody::DividendFormula{}, rec.latest_sequence());
    REQUIRE(rows.size() == 1);
    REQUIRE(rows[0].symbol == "AAA");
    REQUIRE(rows[0].price_return == Catch::Approx(0.10));
    REQUIRE(rows[0].performance == Catch::Approx(70.0));
}

TEST_CASE("float utilization and price stickiness", "[observer][metrics]") {
    SeasonRecording rec;
    rec.append(account_created_event(1, kHouse, "House", 0, true));
    rec.append(account_created_event(1, 2, "b_1", 1'000'000, false));
    rec.append(listing_event(1, "AAA", "Alpha", 100, 100));  // 100 issued to the house at open 100

    // Broker buys 42 from the house across three prints -> house holds 58 ->
    // float utilization 0.42. Prices 105/108 stay within +/-10% of 100; 130
    // breaks out -> 3 of the 4 points (open + 3 trades) are stuck.
    rec.append(trade_event(2, 1, "AAA", 105, 40, 2, kHouse, exchange::Side::Buy));
    rec.append(trade_event(3, 1, "AAA", 108, 1, 2, kHouse, exchange::Side::Buy));
    rec.append(trade_event(4, 1, "AAA", 130, 1, 2, kHouse, exchange::Side::Buy));

    const auto m = compute_market_balance(rec, custody::DividendFormula{}, rec.latest_sequence(), 0.10);
    REQUIRE(m.float_utilization.at("AAA") == Catch::Approx(0.42));
    REQUIRE(m.price_stickiness.at("AAA") == Catch::Approx(0.75));
}

TEST_CASE("pool projections track fees, diversion and dividend movement", "[observer][pool]") {
    SeasonRecording rec;
    rec.append(account_created_event(1, kHouse, "House", 0, true));
    rec.append(account_created_event(1, 2, "b_1", 100'000, false));
    rec.append(listing_event(1, "AAA", "Alpha", 100, 100));

    // A house IPO sale: per-side fee 5, diversion 30 -> pool += 2*5 + 30 = 40.
    rec.append(trade_event(2, 1, "AAA", 100, 10, 2, kHouse, exchange::Side::Buy, /*fee*/ 5, /*div*/ 30));
    REQUIRE(compute_pool_balance(rec, rec.latest_sequence()) == 40);

    // A long dividend of 25 draws from the pool.
    rec.append(dividend_event(3, 1, 2, "AAA", 25, 1, 25));
    REQUIRE(compute_pool_balance(rec, rec.latest_sequence()) == 15);

    // The boundary snapshot feeds the pool-over-time panel verbatim.
    rec.append(gameweek_boundary_event(4, 1, /*pool_balance*/ 15));
    const auto history = pool_history(rec, rec.latest_sequence());
    REQUIRE(history.size() == 1);
    REQUIRE(history[0].gameweek == 1);
    REQUIRE(history[0].balance == 15);
}

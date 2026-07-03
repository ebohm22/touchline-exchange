// Projection specification (plan 2.2): every view is a pure function of the
// recording up to a sequence number T. These tests hand-build a tiny season
// and pin the exact money math -- the same rules the production ledger uses
// (cash +/- notional, net worth at last trade price seeded by the opening
// price, house excluded from the leaderboard) -- plus purity itself: the same
// T twice gives identical answers, and an earlier T gives the earlier state.

#include <catch2/catch_test_macros.hpp>

#include "exchange/observer/projections.hpp"

using namespace exchange::observer;
namespace custody = exchange::custody;

namespace {

constexpr custody::AccountId kHouse = custody::HOUSE_ACCOUNT;
constexpr custody::AccountId kAlice = 2;
constexpr custody::AccountId kBob = 3;

// seq 1..3: accounts; 4..5: listings; 6..8: trades; 9: result; 10..11:
// dividends; 12: gw1 boundary; 13..14: BBB relegation settlement.
void fill_mini_season(SeasonRecording& recording) {
    recording.append(account_created_event(100, kHouse, "House", 0, true));
    recording.append(account_created_event(101, kAlice, "Alice", 10'000, false));
    recording.append(account_created_event(102, kBob, "Bob", 10'000, false));
    recording.append(listing_event(103, "AAA", "Alpha", 100, 50));
    recording.append(listing_event(104, "BBB", "Beta", 40, 30));
    recording.append(trade_event(200, 1, "AAA", 50, 10, kAlice, kHouse, exchange::Side::Buy));
    recording.append(trade_event(201, 1, "BBB", 30, 2, kBob, kHouse, exchange::Side::Buy));
    recording.append(trade_event(202, 1, "AAA", 52, 5, kBob, kAlice, exchange::Side::Buy));
    recording.append(match_result_event(300, 1, "AAA", "BBB", 2, 0));
    recording.append(dividend_event(400, 1, kAlice, "AAA", 70, 5, 350));
    recording.append(dividend_event(401, 1, kBob, "AAA", 70, 5, 350));
    recording.append(gameweek_boundary_event(402, 1));
    recording.append(relegation_settlement_event(500, 1, kBob, "BBB", 2, 60));
    recording.append(relegation_settlement_event(501, 1, kHouse, "BBB", 38, 0));
}

const LeaderboardRow* row_for(const std::vector<LeaderboardRow>& rows, custody::AccountId id) {
    for (const LeaderboardRow& row : rows) {
        if (row.account_id == id) return &row;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("01 leaderboard applies trades, dividends and last-trade valuation", "[observer][projections]") {
    SeasonRecording recording;
    fill_mini_season(recording);
    const auto rows = compute_leaderboard(recording, 12);

    REQUIRE(rows.size() == 2);  // the house is excluded, like the production leaderboard

    const auto* alice = row_for(rows, kAlice);
    REQUIRE(alice != nullptr);
    REQUIRE(alice->cash == 10'000 - 50 * 10 + 52 * 5 + 350);   // 10110
    REQUIRE(alice->holdings_value == 5 * 52);                  // 5 AAA at the last trade
    REQUIRE(alice->net_worth == 10'110 + 260);

    const auto* bob = row_for(rows, kBob);
    REQUIRE(bob != nullptr);
    REQUIRE(bob->cash == 10'000 - 30 * 2 - 52 * 5 + 350);      // 10030
    REQUIRE(bob->holdings_value == 5 * 52 + 2 * 30);           // BBB never re-traded: opening price
    REQUIRE(bob->net_worth == 10'030 + 320);

    REQUIRE(rows[0].account_id == kAlice);  // 10370 ahead of 10350
    REQUIRE(rows[1].account_id == kBob);
}

TEST_CASE("02 an earlier sequence projects the earlier state", "[observer][projections]") {
    SeasonRecording recording;
    fill_mini_season(recording);
    const auto rows = compute_leaderboard(recording, 8);  // before results and dividends

    const auto* alice = row_for(rows, kAlice);
    REQUIRE(alice != nullptr);
    REQUIRE(alice->cash == 10'000 - 500 + 260);
    REQUIRE(alice->net_worth == 9'760 + 260);

    const auto* bob = row_for(rows, kBob);
    REQUIRE(bob != nullptr);
    REQUIRE(bob->cash == 10'000 - 60 - 260);
    REQUIRE(bob->net_worth == 9'680 + 320);
}

TEST_CASE("03 projections are pure: same T twice, identical result", "[observer][projections]") {
    SeasonRecording recording;
    fill_mini_season(recording);
    REQUIRE(compute_leaderboard(recording, 12) == compute_leaderboard(recording, 12));
    REQUIRE(compute_holdings(recording, 14) == compute_holdings(recording, 14));
    REQUIRE(compute_price_history(recording, "AAA", 12) == compute_price_history(recording, "AAA", 12));
    REQUIRE(compute_leaderboard(recording, 8) != compute_leaderboard(recording, 12));
}

TEST_CASE("04 holdings track issuance, trades and the relegation write-off", "[observer][projections]") {
    SeasonRecording recording;
    fill_mini_season(recording);

    const HoldingsMatrix before = compute_holdings(recording, 12);
    REQUIRE(before.at(kHouse).at("AAA") == 90);
    REQUIRE(before.at(kHouse).at("BBB") == 38);
    REQUIRE(before.at(kAlice).at("AAA") == 5);
    REQUIRE(before.at(kBob).at("AAA") == 5);
    REQUIRE(before.at(kBob).at("BBB") == 2);

    const HoldingsMatrix after = compute_holdings(recording, 14);  // BBB settled away
    REQUIRE(after.at(kHouse).count("BBB") == 0);
    REQUIRE(after.at(kBob).count("BBB") == 0);
    REQUIRE(after.at(kHouse).at("AAA") == 90);

    // Relegation converts holdings to cash at the final price: net worth is unmoved.
    const auto rows_before = compute_leaderboard(recording, 12);
    const auto rows_after = compute_leaderboard(recording, 14);
    const auto* bob_before = row_for(rows_before, kBob);
    const auto* bob_after = row_for(rows_after, kBob);
    REQUIRE(bob_before != nullptr);
    REQUIRE(bob_after != nullptr);
    REQUIRE(bob_after->cash == bob_before->cash + 60);
    REQUIRE(bob_after->net_worth == bob_before->net_worth);
}

TEST_CASE("05 price history is the opening price followed by every trade", "[observer][projections]") {
    SeasonRecording recording;
    fill_mini_season(recording);
    const auto history = compute_price_history(recording, "AAA", 14);
    REQUIRE(history.size() == 3);
    REQUIRE(history[0] == PricePoint{4, 103, 50});
    REQUIRE(history[1] == PricePoint{6, 200, 50});
    REQUIRE(history[2] == PricePoint{8, 202, 52});

    REQUIRE(compute_price_history(recording, "AAA", 5).size() == 1);   // listed, not yet traded
    REQUIRE(compute_price_history(recording, "ZZZ", 14).empty());      // never listed
}

TEST_CASE("06 the tape returns the last N trades, oldest first", "[observer][projections]") {
    SeasonRecording recording;
    fill_mini_season(recording);
    const auto tape = trade_tape(recording, 14, 2);
    REQUIRE(tape.size() == 2);
    REQUIRE(tape[0].sequence == 7);
    REQUIRE(tape[1].sequence == 8);
    REQUIRE(trade_tape(recording, 6, 10).size() == 1);
    REQUIRE(trade_tape(recording, 14, 0).empty());
}

TEST_CASE("07 gameweek boundaries mark the scrub stops", "[observer][projections]") {
    SeasonRecording recording;
    fill_mini_season(recording);
    const auto markers = gameweek_boundaries(recording, 14);
    REQUIRE(markers.size() == 1);
    REQUIRE(markers[0] == GameweekMarker{1, 12});
    REQUIRE(gameweek_boundaries(recording, 11).empty());
}

TEST_CASE("08 a self-trade moves the tape price but never the account", "[observer][projections]") {
    SeasonRecording recording;
    recording.append(account_created_event(100, kHouse, "House", 0, true));
    recording.append(account_created_event(101, kAlice, "Alice", 10'000, false));
    recording.append(listing_event(102, "AAA", "Alpha", 100, 50));
    recording.append(trade_event(200, 1, "AAA", 50, 10, kAlice, kHouse, exchange::Side::Buy));
    recording.append(trade_event(201, 1, "AAA", 55, 4, kAlice, kAlice, exchange::Side::Buy));

    const auto rows = compute_leaderboard(recording, 5);
    const auto* alice = row_for(rows, kAlice);
    REQUIRE(alice != nullptr);
    REQUIRE(alice->cash == 10'000 - 500);            // the self-trade nets to zero
    REQUIRE(compute_holdings(recording, 5).at(kAlice).at("AAA") == 10);
    REQUIRE(alice->holdings_value == 10 * 55);       // ...but it IS the new last price
}

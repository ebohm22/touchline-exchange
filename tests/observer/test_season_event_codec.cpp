// SeasonEvent JSONL codec specification: every event kind round-trips
// losslessly through its one-line JSON form, and anything malformed parses to
// nullopt rather than a subtly wrong event -- the recording file and the
// observer feed share this exact shape (plan 2.1 / 5.2).

#include <catch2/catch_test_macros.hpp>

#include <sstream>
#include <vector>

#include "exchange/observer/season_event.hpp"
#include "exchange/observer/season_event_codec.hpp"

using namespace exchange::observer;
namespace custody = exchange::custody;

namespace {

std::vector<SeasonEvent> one_of_each() {
    std::vector<SeasonEvent> events;
    events.push_back(account_created_event(1'000, custody::HOUSE_ACCOUNT, "House", 0, true));
    events.push_back(account_created_event(1'001, 2, "Bot 01", 1'000'000, false));
    events.push_back(listing_event(1'002, "AAA", "Alpha", 250, 1'340));
    events.push_back(trade_event(2'000, 1, "AAA", 1'350, 10, 2, custody::HOUSE_ACCOUNT,
                                 exchange::Side::Buy));
    events.push_back(match_result_event(3'000, 1, "AAA", "BBB", 2, 0));
    events.push_back(dividend_event(4'000, 1, 2, "AAA", 70, 10, 700));
    events.push_back(gameweek_boundary_event(4'001, 1));
    events.push_back(relegation_settlement_event(9'000, 10, 2, "FFF", 12, 9'600));
    events.push_back(margin_call_event(5'000, 5, 2, -900, 1'000));
    events.push_back(forced_liquidation_event(5'001, 5, 2, "AAA", 1'050, 4));
    events.push_back(insolvency_event(5'002, 5, 2, -350));
    std::uint64_t seq = 0;
    for (auto& event : events) event.sequence = ++seq;
    return events;
}

}  // namespace

TEST_CASE("01 every event kind round-trips through its JSONL line", "[observer][codec]") {
    for (const SeasonEvent& original : one_of_each()) {
        const std::string line = to_jsonl_line(original);
        const auto parsed = parse_jsonl_line(line);
        REQUIRE(parsed.has_value());
        REQUIRE(*parsed == original);
    }
}

TEST_CASE("02 fields another kind owns stay absent from the line", "[observer][codec]") {
    const auto line = to_jsonl_line(gameweek_boundary_event(4'001, 1));
    REQUIRE(line.find("price") == std::string::npos);
    REQUIRE(line.find("account_id") == std::string::npos);
    const auto parsed = parse_jsonl_line(line);
    REQUIRE(parsed.has_value());
    REQUIRE_FALSE(parsed->trade_price.has_value());
    REQUIRE_FALSE(parsed->account_id.has_value());
    REQUIRE(parsed->gameweek == 1);
}

TEST_CASE("03 malformed input parses to nullopt, never a guessed event", "[observer][codec]") {
    REQUIRE_FALSE(parse_jsonl_line("not json at all").has_value());
    REQUIRE_FALSE(parse_jsonl_line("{}").has_value());                             // no type
    REQUIRE_FALSE(parse_jsonl_line(R"({"type":"coronation","seq":1,"ts":0})").has_value());
    REQUIRE_FALSE(parse_jsonl_line(R"({"type":"trade","ts":0})").has_value());     // no seq
    REQUIRE_FALSE(
        parse_jsonl_line(R"({"type":"trade","seq":1,"ts":0,"price":"expensive"})").has_value());
    REQUIRE_FALSE(
        parse_jsonl_line(R"({"type":"trade","seq":1,"ts":0,"taker_side":"hold"})").has_value());
}

TEST_CASE("04 a whole recording round-trips through a JSONL stream", "[observer][codec]") {
    const std::vector<SeasonEvent> original = one_of_each();
    std::stringstream file;
    write_season_events_jsonl(file, original);

    const auto reloaded = read_season_events_jsonl(file);
    REQUIRE(reloaded.has_value());
    REQUIRE(*reloaded == original);
}

TEST_CASE("05 one corrupt line fails the whole file read", "[observer][codec]") {
    std::stringstream file;
    file << to_jsonl_line(gameweek_boundary_event(1, 1)) << "\n";
    file << "{\"type\":\"trade\",\"seq\":2,\"ts\":0,\"qty\":\"many\"}\n";
    REQUIRE_FALSE(read_season_events_jsonl(file).has_value());
}

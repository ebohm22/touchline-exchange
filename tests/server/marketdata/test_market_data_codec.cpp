// Market-data wire codec specification: parses client subscribe/unsubscribe
// requests, serializes snapshot/trade/book_update events. Same validation
// discipline as the order-entry protocol codec: shape/type checks only,
// never throws, unknown extra fields tolerated.

#include <limits>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/marketdata/market_data_codec.hpp"

using namespace exchange;
using namespace exchange::server::marketdata;

TEST_CASE("01 parses a subscribe request with an explicit depth", "[market-data-codec]") {
    auto result = parse_client_request(R"({"type":"subscribe","symbol":"ACME","depth":10})");

    REQUIRE(std::holds_alternative<ClientRequest>(result));
    auto req = std::get<SubscribeRequest>(std::get<ClientRequest>(result));
    REQUIRE(req.symbol == "ACME");
    REQUIRE(req.depth == 10);
}

TEST_CASE("02 a subscribe request without 'depth' defaults to full depth", "[market-data-codec]") {
    auto result = parse_client_request(R"({"type":"subscribe","symbol":"ACME"})");

    REQUIRE(std::holds_alternative<ClientRequest>(result));
    auto req = std::get<SubscribeRequest>(std::get<ClientRequest>(result));
    REQUIRE(req.depth == std::numeric_limits<std::size_t>::max());
}

TEST_CASE("03 parses an unsubscribe request", "[market-data-codec]") {
    auto result = parse_client_request(R"({"type":"unsubscribe","symbol":"ACME"})");

    REQUIRE(std::holds_alternative<ClientRequest>(result));
    auto req = std::get<UnsubscribeRequest>(std::get<ClientRequest>(result));
    REQUIRE(req.symbol == "ACME");
}

TEST_CASE("04 malformed requests are rejected cleanly, never throw", "[market-data-codec]") {
    std::vector<std::string> bad_inputs = {
        "",
        "not json",
        "[]",
        R"({"symbol":"ACME"})",                              // missing type
        R"({"type":"unknown_type","symbol":"ACME"})",        // unrecognized type
        R"({"type":"subscribe"})",                            // missing symbol
        R"({"type":"subscribe","symbol":"ACME","depth":"x"})",  // wrong type
        R"({"type":"unsubscribe"})",                          // missing symbol
    };

    for (const auto& input : bad_inputs) {
        INFO("input: " << input);
        auto result = parse_client_request(input);
        REQUIRE(std::holds_alternative<ParseError>(result));
    }
}

TEST_CASE("05 serializes a snapshot event to the exact expected shape", "[market-data-codec]") {
    SnapshotEvent snap{"ACME", 10452, {{10025, 300, 1}, {10024, 150, 1}}, {{10026, 200, 1}}};
    std::string line = serialize(MarketDataEvent{snap});
    REQUIRE(line ==
            R"({"asks":[[10026,200]],"bids":[[10025,300],[10024,150]],"sequence":10452,"symbol":"ACME","type":"snapshot"})");
}

TEST_CASE("06 serializes a trade event to the exact expected shape", "[market-data-codec]") {
    TradeEvent trade{"ACME", 10453, 10026, 50};
    std::string line = serialize(MarketDataEvent{trade});
    REQUIRE(line == R"({"price":10026,"qty":50,"sequence":10453,"symbol":"ACME","type":"trade"})");
}

TEST_CASE("07 serializes a book_update event to the exact expected shape", "[market-data-codec]") {
    BookUpdateEvent update{"ACME", 10454, Side::Sell, 10026, 150};
    std::string line = serialize(MarketDataEvent{update});
    REQUIRE(line ==
            R"({"price":10026,"qty":150,"sequence":10454,"side":"ask","symbol":"ACME","type":"book_update"})");
}

TEST_CASE("08 a book_update on the buy side serializes side as 'bid'", "[market-data-codec]") {
    BookUpdateEvent update{"ACME", 1, Side::Buy, 10000, 5};
    std::string line = serialize(MarketDataEvent{update});
    REQUIRE(line.find(R"("side":"bid")") != std::string::npos);
}

TEST_CASE("09 an empty snapshot serializes with empty bid/ask arrays", "[market-data-codec]") {
    SnapshotEvent snap{"ACME", 0, {}, {}};
    std::string line = serialize(MarketDataEvent{snap});
    REQUIRE(line == R"({"asks":[],"bids":[],"sequence":0,"symbol":"ACME","type":"snapshot"})");
}

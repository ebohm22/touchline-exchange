// Wire protocol codec specification: newline-delimited JSON over TCP -- this
// codec handles one already-newline-stripped line at a time. Validation
// split: the codec checks JSON shape/type only; semantic bounds (MAX_QTY,
// non-positive price, ...) are MatchingEngine::submit_order's job and must
// not be duplicated here. Unknown extra fields are tolerated.

#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/protocol/protocol_codec.hpp"
#include "exchange/server/protocol/wire_types.hpp"

using namespace exchange;
using namespace exchange::server::protocol;

TEST_CASE("01 parses a valid new_order message", "[protocol-codec]") {
    auto result = parse_client_message(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10025,"qty":100,"order_type":"limit"})");

    REQUIRE(std::holds_alternative<ClientMessage>(result));
    auto msg = std::get<ClientMessage>(result);
    REQUIRE(std::holds_alternative<NewOrderMessage>(msg));
    auto order = std::get<NewOrderMessage>(msg);
    REQUIRE(order.symbol == "ACME");
    REQUIRE(order.side == exchange::Side::Buy);
    REQUIRE(order.order_type == exchange::OrderType::Limit);
    REQUIRE(order.price == 10025);
    REQUIRE(order.qty == 100);
}

TEST_CASE("02 parses a valid cancel message", "[protocol-codec]") {
    auto result = parse_client_message(R"({"type":"cancel","symbol":"ACME","order_id":4821})");

    REQUIRE(std::holds_alternative<ClientMessage>(result));
    auto msg = std::get<ClientMessage>(result);
    REQUIRE(std::holds_alternative<CancelMessage>(msg));
    auto cancel = std::get<CancelMessage>(msg);
    REQUIRE(cancel.symbol == "ACME");
    REQUIRE(cancel.order_id == 4821);
}

TEST_CASE("03 parses a sell/market new_order message", "[protocol-codec]") {
    auto result = parse_client_message(
        R"({"type":"new_order","symbol":"BETA","side":"sell","price":0,"qty":50,"order_type":"market"})");

    REQUIRE(std::holds_alternative<ClientMessage>(result));
    auto order = std::get<NewOrderMessage>(std::get<ClientMessage>(result));
    REQUIRE(order.side == exchange::Side::Sell);
    REQUIRE(order.order_type == exchange::OrderType::Market);
}

TEST_CASE("04 unknown extra fields are tolerated, not rejected", "[protocol-codec]") {
    auto result = parse_client_message(
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":10025,"qty":100,)"
        R"("order_type":"limit","client_tag":"abc123"})");

    REQUIRE(std::holds_alternative<ClientMessage>(result));
}

TEST_CASE("05 malformed input is rejected cleanly, never throws", "[protocol-codec]") {
    std::vector<std::string> bad_inputs = {
        "",
        "not json at all",
        "[]",                                                     // valid JSON, not an object
        R"({"symbol":"ACME","side":"buy","price":1,"qty":1})",     // missing "type"
        R"({"type":"unknown_type","symbol":"ACME"})",              // unrecognized type
        R"({"type":"new_order","side":"buy","price":1,"qty":1,"order_type":"limit"})",  // missing symbol
        R"({"type":"new_order","symbol":"ACME","price":1,"qty":1,"order_type":"limit"})",  // missing side
        R"({"type":"new_order","symbol":"ACME","side":"buy","qty":1,"order_type":"limit"})",  // missing price
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":1,"order_type":"limit"})",  // missing qty
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":1,"qty":1})",  // missing order_type
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":"abc","qty":1,"order_type":"limit"})",  // wrong type
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":1,"qty":true,"order_type":"limit"})",   // wrong type
        R"({"type":"new_order","symbol":"ACME","side":"sideways","price":1,"qty":1,"order_type":"limit"})",  // bad enum
        R"({"type":"cancel","symbol":"ACME"})",                    // missing order_id
        R"({"type":"cancel","order_id":1})",                       // missing symbol
        R"({"type":"new_order","symbol":"ACME","side":"buy","price":1,"qty":1,"order_type":"limit")",  // truncated
    };

    for (const auto& input : bad_inputs) {
        INFO("input: " << input);
        auto result = parse_client_message(input);
        REQUIRE(std::holds_alternative<ParseError>(result));
    }
}

TEST_CASE("06 serializes an ack payload to the exact expected shape", "[protocol-codec]") {
    std::string line = serialize(ServerMessage{AckPayload{4821}});
    REQUIRE(line == R"({"order_id":4821,"type":"ack"})");
}

TEST_CASE("07 serializes a fill payload to the exact expected shape", "[protocol-codec]") {
    std::string line = serialize(ServerMessage{FillPayload{4821, 4790, 10025, 50}});
    REQUIRE(line == R"({"counterparty_id":4790,"order_id":4821,"price":10025,"qty":50,"type":"fill"})");
}

TEST_CASE("08 serializes a reject payload to the exact expected shape", "[protocol-codec]") {
    std::string line = serialize(ServerMessage{RejectPayload{"invalid_price"}});
    REQUIRE(line == R"({"reason":"invalid_price","type":"reject"})");
}

// Gateway codec specification: the browser-facing order-entry wire format is
// the plain-TCP order-entry protocol plus an optional, echoed client_tag.
// Field validation itself is protocol_codec's job (and separately tested);
// these cases pin down only the tag handling and the reuse contract.

#include <type_traits>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/orderentry/gateway_codec.hpp"

using namespace exchange;
using namespace exchange::server;
using namespace exchange::server::orderentry;

namespace {

template <typename T>
const T& get_message(const GatewayParseResult& result) {
    REQUIRE(std::holds_alternative<GatewayRequest>(result));
    const auto& req = std::get<GatewayRequest>(result);
    REQUIRE(std::holds_alternative<T>(req.message));
    return std::get<T>(req.message);
}

}  // namespace

TEST_CASE("01 a new_order without a client_tag parses with no tag", "[gateway-codec]") {
    auto result = parse_gateway_request(
        R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5})");
    const auto& msg = get_message<protocol::NewOrderMessage>(result);
    REQUIRE(msg.symbol == "ALPHA");
    REQUIRE(msg.side == Side::Buy);
    REQUIRE(msg.order_type == OrderType::Limit);
    REQUIRE(msg.price == 10000);
    REQUIRE(msg.qty == 5);
    REQUIRE_FALSE(std::get<GatewayRequest>(result).client_tag.has_value());
}

TEST_CASE("02 a new_order carries its client_tag through", "[gateway-codec]") {
    auto result = parse_gateway_request(
        R"({"type":"new_order","symbol":"ALPHA","side":"sell","order_type":"limit","price":9999,"qty":3,"client_tag":"form-42"})");
    const auto& msg = get_message<protocol::NewOrderMessage>(result);
    REQUIRE(msg.side == Side::Sell);
    REQUIRE(std::get<GatewayRequest>(result).client_tag == "form-42");
}

TEST_CASE("03 a cancel carries its client_tag through", "[gateway-codec]") {
    auto result = parse_gateway_request(R"({"type":"cancel","symbol":"BETA","order_id":7,"client_tag":"c1"})");
    const auto& msg = get_message<protocol::CancelMessage>(result);
    REQUIRE(msg.symbol == "BETA");
    REQUIRE(msg.order_id == 7);
    REQUIRE(std::get<GatewayRequest>(result).client_tag == "c1");
}

TEST_CASE("04 malformed JSON yields a ParseError, never throws", "[gateway-codec]") {
    auto result = parse_gateway_request("not json");
    REQUIRE(std::holds_alternative<protocol::ParseError>(result));
}

TEST_CASE("05 a missing required field yields a ParseError (validation is reused)", "[gateway-codec]") {
    // No 'qty' -- protocol_codec must still be the one rejecting it.
    auto result = parse_gateway_request(
        R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"client_tag":"x"})");
    REQUIRE(std::holds_alternative<protocol::ParseError>(result));
}

TEST_CASE("06 a non-string client_tag is ignored rather than rejected", "[gateway-codec]") {
    auto result = parse_gateway_request(
        R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5,"client_tag":123})");
    REQUIRE(std::holds_alternative<GatewayRequest>(result));
    REQUIRE_FALSE(std::get<GatewayRequest>(result).client_tag.has_value());
}

TEST_CASE("07 serialize echoes the client_tag when present", "[gateway-codec]") {
    auto line = serialize_gateway_message(protocol::ServerMessage{protocol::AckPayload{42}}, "form-42");
    REQUIRE(line.find(R"("type":"ack")") != std::string::npos);
    REQUIRE(line.find(R"("order_id":42)") != std::string::npos);
    REQUIRE(line.find(R"("client_tag":"form-42")") != std::string::npos);
}

TEST_CASE("08 serialize omits the client_tag field entirely when absent", "[gateway-codec]") {
    auto line = serialize_gateway_message(protocol::ServerMessage{protocol::AckPayload{42}}, std::nullopt);
    REQUIRE(line.find(R"("type":"ack")") != std::string::npos);
    REQUIRE(line.find("client_tag") == std::string::npos);
}

TEST_CASE("09 a fill payload serializes with the same core fields as the TCP protocol", "[gateway-codec]") {
    auto line = serialize_gateway_message(
        protocol::ServerMessage{protocol::FillPayload{42, 41, 10000, 5}}, std::nullopt);
    REQUIRE(line.find(R"("type":"fill")") != std::string::npos);
    REQUIRE(line.find(R"("order_id":42)") != std::string::npos);
    REQUIRE(line.find(R"("counterparty_id":41)") != std::string::npos);
    REQUIRE(line.find(R"("price":10000)") != std::string::npos);
    REQUIRE(line.find(R"("qty":5)") != std::string::npos);
}

TEST_CASE("11 a new_order carries on_behalf_of through when present", "[gateway-codec]") {
    auto result = parse_gateway_request(
        R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5,"on_behalf_of":7})");
    REQUIRE(std::get<GatewayRequest>(result).on_behalf_of == custody::AccountId{7});
}

TEST_CASE("12 a new_order without on_behalf_of parses with no value", "[gateway-codec]") {
    auto result = parse_gateway_request(
        R"({"type":"new_order","symbol":"ALPHA","side":"buy","order_type":"limit","price":10000,"qty":5})");
    REQUIRE_FALSE(std::get<GatewayRequest>(result).on_behalf_of.has_value());
}

TEST_CASE("10 a reject payload serializes with its reason", "[gateway-codec]") {
    auto line = serialize_gateway_message(
        protocol::ServerMessage{protocol::RejectPayload{"unknown_symbol"}}, "form-9");
    REQUIRE(line.find(R"("type":"reject")") != std::string::npos);
    REQUIRE(line.find(R"("reason":"unknown_symbol")") != std::string::npos);
    REQUIRE(line.find(R"("client_tag":"form-9")") != std::string::npos);
}

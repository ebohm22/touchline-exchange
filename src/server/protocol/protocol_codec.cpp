#include "exchange/server/protocol/protocol_codec.hpp"

#include <optional>
#include <type_traits>

#include <nlohmann/json.hpp>

namespace exchange::server::protocol {

namespace {

using json = nlohmann::json;

std::optional<exchange::Side> parse_side(const std::string& s) {
    if (s == "buy") return exchange::Side::Buy;
    if (s == "sell") return exchange::Side::Sell;
    return std::nullopt;
}

std::optional<exchange::OrderType> parse_order_type(const std::string& s) {
    if (s == "limit") return exchange::OrderType::Limit;
    if (s == "market") return exchange::OrderType::Market;
    return std::nullopt;
}

ParseResult parse_new_order(const json& j) {
    if (!j.contains("symbol") || !j["symbol"].is_string()) return ParseError{"missing or invalid 'symbol'"};
    if (!j.contains("side") || !j["side"].is_string()) return ParseError{"missing or invalid 'side'"};
    if (!j.contains("price") || !j["price"].is_number_integer()) return ParseError{"missing or invalid 'price'"};
    if (!j.contains("qty") || !j["qty"].is_number_integer()) return ParseError{"missing or invalid 'qty'"};
    if (!j.contains("order_type") || !j["order_type"].is_string()) {
        return ParseError{"missing or invalid 'order_type'"};
    }

    auto side = parse_side(j.at("side").get<std::string>());
    if (!side) return ParseError{"unknown 'side' value"};
    auto order_type = parse_order_type(j.at("order_type").get<std::string>());
    if (!order_type) return ParseError{"unknown 'order_type' value"};

    NewOrderMessage msg;
    msg.symbol = j.at("symbol").get<std::string>();
    msg.side = *side;
    msg.order_type = *order_type;
    msg.price = j.at("price").get<exchange::Price>();
    msg.qty = j.at("qty").get<exchange::Qty>();
    return ClientMessage{msg};
}

ParseResult parse_cancel(const json& j) {
    if (!j.contains("symbol") || !j["symbol"].is_string()) return ParseError{"missing or invalid 'symbol'"};
    if (!j.contains("order_id") || !j["order_id"].is_number_integer()) {
        return ParseError{"missing or invalid 'order_id'"};
    }

    CancelMessage msg;
    msg.symbol = j.at("symbol").get<std::string>();
    msg.order_id = j.at("order_id").get<exchange::OrderId>();
    return ClientMessage{msg};
}

}  // namespace

ParseResult parse_client_message(std::string_view line) {
    json j = json::parse(line, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) return ParseError{"invalid JSON or not an object"};
    if (!j.contains("type") || !j["type"].is_string()) return ParseError{"missing or invalid 'type'"};

    auto type = j.at("type").get<std::string>();
    if (type == "new_order") return parse_new_order(j);
    if (type == "cancel") return parse_cancel(j);
    return ParseError{"unknown 'type' value"};
}

std::string serialize(const ServerMessage& msg) {
    json j = std::visit(
        [](auto&& m) -> json {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, AckPayload>) {
                return json{{"type", "ack"}, {"order_id", m.order_id}};
            } else if constexpr (std::is_same_v<T, FillPayload>) {
                return json{{"type", "fill"},
                            {"order_id", m.order_id},
                            {"counterparty_id", m.counterparty_id},
                            {"price", m.price},
                            {"qty", m.qty}};
            } else {
                return json{{"type", "reject"}, {"reason", m.reason}};
            }
        },
        msg);
    return j.dump();
}

}  // namespace exchange::server::protocol

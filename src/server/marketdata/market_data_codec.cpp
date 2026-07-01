#include "exchange/server/marketdata/market_data_codec.hpp"

#include <limits>
#include <type_traits>

#include <nlohmann/json.hpp>

namespace exchange::server::marketdata {

namespace {

using json = nlohmann::json;

ParseResult parse_subscribe(const json& j) {
    if (!j.contains("symbol") || !j["symbol"].is_string()) return ParseError{"missing or invalid 'symbol'"};

    std::size_t depth = std::numeric_limits<std::size_t>::max();
    if (j.contains("depth")) {
        if (!j["depth"].is_number_integer()) return ParseError{"invalid 'depth'"};
        depth = j.at("depth").get<std::size_t>();
    }

    return ClientRequest{SubscribeRequest{j.at("symbol").get<std::string>(), depth}};
}

ParseResult parse_unsubscribe(const json& j) {
    if (!j.contains("symbol") || !j["symbol"].is_string()) return ParseError{"missing or invalid 'symbol'"};
    return ClientRequest{UnsubscribeRequest{j.at("symbol").get<std::string>()}};
}

json price_levels_to_json(const std::vector<exchange::PriceLevel>& levels) {
    json array = json::array();
    for (const auto& level : levels) {
        array.push_back(json::array({level.price, level.aggregate_qty}));
    }
    return array;
}

}  // namespace

ParseResult parse_client_request(std::string_view line) {
    json j = json::parse(line, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) return ParseError{"invalid JSON or not an object"};
    if (!j.contains("type") || !j["type"].is_string()) return ParseError{"missing or invalid 'type'"};

    auto type = j.at("type").get<std::string>();
    if (type == "subscribe") return parse_subscribe(j);
    if (type == "unsubscribe") return parse_unsubscribe(j);
    return ParseError{"unknown 'type' value"};
}

std::string serialize(const MarketDataEvent& event) {
    json j = std::visit(
        [](auto&& e) -> json {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, SnapshotEvent>) {
                return json{{"type", "snapshot"},
                            {"symbol", e.symbol},
                            {"sequence", e.sequence},
                            {"bids", price_levels_to_json(e.bids)},
                            {"asks", price_levels_to_json(e.asks)}};
            } else if constexpr (std::is_same_v<T, TradeEvent>) {
                return json{{"type", "trade"},
                            {"symbol", e.symbol},
                            {"sequence", e.sequence},
                            {"price", e.price},
                            {"qty", e.qty}};
            } else {
                return json{{"type", "book_update"},
                            {"symbol", e.symbol},
                            {"sequence", e.sequence},
                            {"side", e.side == exchange::Side::Buy ? "bid" : "ask"},
                            {"price", e.price},
                            {"qty", e.qty}};
            }
        },
        event);
    return j.dump();
}

}  // namespace exchange::server::marketdata

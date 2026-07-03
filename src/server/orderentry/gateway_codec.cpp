#include "exchange/server/orderentry/gateway_codec.hpp"

#include <utility>

#include <nlohmann/json.hpp>

namespace exchange::server::orderentry {

namespace {

using json = nlohmann::json;

}  // namespace

GatewayParseResult parse_gateway_request(std::string_view frame) {
    json j = json::parse(frame, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object() || !j.contains("type") || !j["type"].is_string()) {
        return protocol::ParseError{"malformed message"};
    }
    const std::string type = j.at("type").get<std::string>();

    std::optional<std::string> tag;
    if (j.contains("client_tag") && j["client_tag"].is_string()) {
        tag = j.at("client_tag").get<std::string>();
    }
    std::optional<custody::AccountId> on_behalf_of;
    if (j.contains("on_behalf_of") && j["on_behalf_of"].is_number_unsigned()) {
        on_behalf_of = j.at("on_behalf_of").get<custody::AccountId>();
    }
    auto with_tag = [&](GatewayClientMessage m) -> GatewayParseResult {
        return GatewayRequest{std::move(m), tag, on_behalf_of};
    };

    if (type == "new_order" || type == "cancel") {
        // Delegate order-field validation to protocol_codec (the single
        // authority), then unwrap its ClientMessage into the flattened variant.
        auto parsed = protocol::parse_client_message(frame);
        if (std::holds_alternative<protocol::ParseError>(parsed)) {
            return std::get<protocol::ParseError>(parsed);
        }
        return std::visit([&](auto&& m) -> GatewayParseResult { return with_tag(m); },
                          std::get<protocol::ClientMessage>(parsed));
    }
    if (type == "signup") {
        if (!j.contains("broker_name") || !j["broker_name"].is_string()) {
            return protocol::ParseError{"signup requires a string broker_name"};
        }
        return with_tag(SignupRequest{j.at("broker_name").get<std::string>()});
    }
    if (type == "authenticate") {
        if (!j.contains("account_id") || !j["account_id"].is_number_unsigned() || !j.contains("token") ||
            !j["token"].is_string()) {
            return protocol::ParseError{"authenticate requires account_id and token"};
        }
        return with_tag(AuthenticateRequest{j.at("account_id").get<custody::AccountId>(),
                                            j.at("token").get<std::string>()});
    }
    if (type == "get_portfolio") return with_tag(GetPortfolioRequest{});
    if (type == "get_leaderboard") return with_tag(GetLeaderboardRequest{});
    if (type == "integrity_check") {
        std::optional<std::string> symbol;
        if (j.contains("symbol") && j["symbol"].is_string()) symbol = j.at("symbol").get<std::string>();
        return with_tag(IntegrityCheckRequest{symbol});
    }
    return protocol::ParseError{"unknown message type"};
}

std::string serialize_gateway_message(const protocol::ServerMessage& msg,
                                       const std::optional<std::string>& client_tag) {
    json j = json::parse(protocol::serialize(msg));
    if (client_tag.has_value()) {
        j["client_tag"] = *client_tag;
    }
    return j.dump();
}

std::string serialize_welcome(custody::AccountId account_id, const std::string& broker_name,
                              custody::Cents starting_cash, const std::optional<std::string>& token) {
    json j{{"type", "welcome"},
           {"account_id", account_id},
           {"broker_name", broker_name},
           {"starting_cash", starting_cash}};
    if (token.has_value()) j["token"] = *token;
    return j.dump();
}

std::string serialize_portfolio(custody::Cents cash, const custody::NetWorth& net_worth,
                                const std::vector<custody::Position>& positions) {
    json positions_json = json::array();
    for (const auto& p : positions) {
        positions_json.push_back({{"symbol", p.symbol}, {"qty", p.qty}});
    }
    json j{{"type", "portfolio"},
           {"cash", cash},
           {"net_worth",
            {{"cash", net_worth.cash}, {"holdings_value", net_worth.holdings_value}, {"total", net_worth.total}}},
           {"positions", positions_json}};
    return j.dump();
}

std::string serialize_leaderboard(const std::vector<LeaderboardRow>& rows) {
    json rows_json = json::array();
    for (const auto& r : rows) {
        rows_json.push_back({{"broker_name", r.broker_name}, {"net_worth", r.net_worth}});
    }
    return json{{"type", "leaderboard"}, {"rows", rows_json}}.dump();
}

std::string serialize_integrity_report(const custody::IntegrityReport& report) {
    return json{{"type", "integrity_report"},
                {"symbol", report.symbol},
                {"issued", report.issued},
                {"house_remaining", report.house_remaining},
                {"sum_broker", report.sum_broker},
                {"balanced", report.balanced}}
        .dump();
}

}  // namespace exchange::server::orderentry

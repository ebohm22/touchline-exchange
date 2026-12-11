#include "exchange/sim/play_service.hpp"

namespace exchange::sim {

using server::web::ApiResponse;

namespace {

std::string string_field(const nlohmann::json& body, const char* key) {
    const auto it = body.find(key);
    if (it == body.end() || !it->is_string()) return "";
    return it->get<std::string>();
}

std::int64_t int_field(const nlohmann::json& body, const char* key) {
    const auto it = body.find(key);
    if (it == body.end() || !it->is_number_integer()) return 0;
    return it->get<std::int64_t>();
}

}  // namespace

PlayService::PlayService(GameweekController& controller, auth::AuthService& auth)
    : controller_(controller), auth_(auth) {}

std::optional<custody::AccountId> PlayService::authenticated(const std::string& token) const {
    if (token.empty()) return std::nullopt;
    return auth_.account_for_token(token);
}

ApiResponse PlayService::register_user(const nlohmann::json& body) {
    const std::string username = string_field(body, "username");
    const std::string password = string_field(body, "password");
    const auth::AuthResult claimed = auth_.register_user(username, password);
    if (!claimed.ok) {
        const int status = claimed.error == "username_taken" ? 409 : 400;
        return {status, {{"error", claimed.error}}};
    }
    // The username is claimed; now mint the funded exchange account. If the
    // season can't take a new player, roll the claim back.
    const GameweekController::JoinOutcome joined = controller_.join(username);
    if (!joined.ok) {
        auth_.remove_user(username);
        return {409, {{"error", joined.error}}};
    }
    auth_.bind_account(username, joined.account_id);
    return {200,
            {{"token", claimed.token},
             {"account_id", joined.account_id},
             {"username", username},
             {"starting_cash", joined.starting_cash}}};
}

ApiResponse PlayService::login(const nlohmann::json& body) {
    const std::string username = string_field(body, "username");
    const std::string password = string_field(body, "password");
    const auth::AuthResult result = auth_.login(username, password);
    if (!result.ok) return {401, {{"error", result.error}}};
    const auto account = auth_.account_for_token(result.token);
    if (!account) return {409, {{"error", "no_account"}}};
    return {200, {{"token", result.token}, {"account_id", *account}, {"username", username}}};
}

ApiResponse PlayService::state(const std::string& token) {
    const auto account = authenticated(token);
    if (!account) return {401, {{"error", "unauthorized"}}};
    return {200, controller_.state(*account)};
}

ApiResponse PlayService::submit_order(const std::string& token, const nlohmann::json& body) {
    const auto account = authenticated(token);
    if (!account) return {401, {{"error", "unauthorized"}}};

    OrderIntent intent;
    intent.symbol = string_field(body, "symbol");
    const std::string side = string_field(body, "side");
    intent.side = side == "sell" ? exchange::Side::Sell : exchange::Side::Buy;
    intent.limit_price = int_field(body, "price");
    intent.qty = int_field(body, "qty");
    if (intent.symbol.empty() || (side != "buy" && side != "sell")) {
        return {400, {{"error", "invalid_order"}}};
    }

    const GameweekController::SubmitOutcome outcome = controller_.submit(*account, intent);
    if (!outcome.ok) return {409, {{"error", outcome.error}}};
    // A trading-level reject (insufficient cash, market frozen, ...) is a
    // domain outcome, not an HTTP error: 200 with accepted=false.
    nlohmann::json response{{"accepted", outcome.result.accepted}};
    if (outcome.result.accepted) {
        response["order_id"] = outcome.result.order_id;
        response["filled"] = outcome.result.filled;
        response["rested"] = outcome.result.rested;
        response["notional"] = outcome.result.notional;
        response["avg_price"] = outcome.result.avg_price;
    } else {
        response["reason"] = outcome.result.reject_reason;
    }
    return {200, response};
}

ApiResponse PlayService::cancel_order(const std::string& token, const nlohmann::json& body) {
    const auto account = authenticated(token);
    if (!account) return {401, {{"error", "unauthorized"}}};
    const std::int64_t order_id = int_field(body, "order_id");
    if (order_id <= 0) return {400, {{"error", "invalid_order_id"}}};
    const GameweekController::SubmitOutcome outcome =
        controller_.cancel(*account, static_cast<exchange::OrderId>(order_id));
    if (!outcome.ok) return {409, {{"error", outcome.error}}};
    nlohmann::json response{{"cancelled", outcome.result.accepted}};
    if (!outcome.result.accepted) response["reason"] = outcome.result.reject_reason;
    return {200, response};
}

ApiResponse PlayService::advance(const std::string& token) {
    const auto account = authenticated(token);
    if (!account) return {401, {{"error", "unauthorized"}}};
    const GameweekController::AdvanceOutcome outcome = controller_.advance();
    if (!outcome.ok) return {409, {{"error", outcome.error}}};
    nlohmann::json response{{"phase", to_string(outcome.phase)}, {"gameweek", outcome.gameweek}};
    if (!outcome.resolved.is_null()) response["resolved"] = outcome.resolved;
    return {200, response};
}

}  // namespace exchange::sim

#include "exchange/observer/season_event_codec.hpp"

#include <istream>
#include <ostream>
#include <utility>

namespace exchange::observer {

namespace {

using nlohmann::json;

std::string type_name(SeasonEventType type) {
    switch (type) {
        case SeasonEventType::AccountCreated: return "account_created";
        case SeasonEventType::Listing: return "listing";
        case SeasonEventType::Trade: return "trade";
        case SeasonEventType::Dividend: return "dividend";
        case SeasonEventType::MatchResult: return "match_result";
        case SeasonEventType::GameweekBoundary: return "gameweek_boundary";
        case SeasonEventType::RelegationSettlement: return "relegation";
        case SeasonEventType::MarginCall: return "margin_call";
        case SeasonEventType::ForcedLiquidation: return "forced_liquidation";
        case SeasonEventType::Insolvency: return "insolvency";
    }
    return "unknown";
}

std::optional<SeasonEventType> type_from_name(const std::string& name) {
    if (name == "account_created") return SeasonEventType::AccountCreated;
    if (name == "listing") return SeasonEventType::Listing;
    if (name == "trade") return SeasonEventType::Trade;
    if (name == "dividend") return SeasonEventType::Dividend;
    if (name == "match_result") return SeasonEventType::MatchResult;
    if (name == "gameweek_boundary") return SeasonEventType::GameweekBoundary;
    if (name == "relegation") return SeasonEventType::RelegationSettlement;
    if (name == "margin_call") return SeasonEventType::MarginCall;
    if (name == "forced_liquidation") return SeasonEventType::ForcedLiquidation;
    if (name == "insolvency") return SeasonEventType::Insolvency;
    return std::nullopt;
}

// One field <-> one key, applied uniformly in both directions so the codec
// cannot drift asymmetric. `ok` latches false on a present-but-mistyped field.
template <typename T>
void put(json& j, const char* key, const std::optional<T>& value) {
    if (value.has_value()) j[key] = *value;
}

template <typename T>
bool get(const json& j, const char* key, std::optional<T>& out) {
    const auto it = j.find(key);
    if (it == j.end()) return true;
    if constexpr (std::is_same_v<T, std::string>) {
        if (!it->is_string()) return false;
    } else if constexpr (std::is_same_v<T, bool>) {
        if (!it->is_boolean()) return false;
    } else {
        if (!it->is_number_integer() && !it->is_number_unsigned()) return false;
    }
    out = it->get<T>();
    return true;
}

}  // namespace

json to_json(const SeasonEvent& event) {
    json j;
    j["type"] = type_name(event.type);
    j["seq"] = event.sequence;
    j["ts"] = event.ts;
    put(j, "gw", event.gameweek);

    put(j, "account_id", event.account_id);
    put(j, "name", event.account_name);
    put(j, "starting_cash", event.starting_cash);
    put(j, "house", event.is_house);

    put(j, "symbol", event.symbol);
    put(j, "club_name", event.club_name);
    put(j, "issued", event.issued_shares);
    put(j, "open_price", event.opening_price);

    put(j, "buyer", event.buyer_id);
    put(j, "seller", event.seller_id);
    put(j, "price", event.trade_price);
    put(j, "qty", event.trade_qty);
    if (event.taker_side.has_value()) {
        j["taker_side"] = *event.taker_side == exchange::Side::Buy ? "buy" : "sell";
    }

    put(j, "amount", event.amount);
    put(j, "per_share", event.per_share);
    put(j, "shares", event.shares);

    put(j, "home", event.home_club);
    put(j, "away", event.away_club);
    put(j, "home_goals", event.home_score);
    put(j, "away_goals", event.away_score);

    put(j, "equity", event.equity);
    put(j, "short_liability", event.short_liability);

    put(j, "fee", event.fee);
    put(j, "pool_diversion", event.pool_diversion);
    put(j, "pool_balance", event.pool_balance);
    return j;
}

std::string to_jsonl_line(const SeasonEvent& event) { return to_json(event).dump(); }

std::optional<SeasonEvent> season_event_from_json(const json& j) {
    if (!j.is_object()) return std::nullopt;
    const auto type_it = j.find("type");
    if (type_it == j.end() || !type_it->is_string()) return std::nullopt;
    const auto type = type_from_name(type_it->get<std::string>());
    if (!type.has_value()) return std::nullopt;

    SeasonEvent event;
    event.type = *type;

    std::optional<std::uint64_t> sequence;
    std::optional<std::int64_t> ts;
    bool ok = get(j, "seq", sequence) && get(j, "ts", ts);
    if (!ok || !sequence.has_value() || !ts.has_value()) return std::nullopt;
    event.sequence = *sequence;
    event.ts = *ts;

    ok = get(j, "gw", event.gameweek) &&
         get(j, "account_id", event.account_id) &&
         get(j, "name", event.account_name) &&
         get(j, "starting_cash", event.starting_cash) &&
         get(j, "house", event.is_house) &&
         get(j, "symbol", event.symbol) &&
         get(j, "club_name", event.club_name) &&
         get(j, "issued", event.issued_shares) &&
         get(j, "open_price", event.opening_price) &&
         get(j, "buyer", event.buyer_id) &&
         get(j, "seller", event.seller_id) &&
         get(j, "price", event.trade_price) &&
         get(j, "qty", event.trade_qty) &&
         get(j, "amount", event.amount) &&
         get(j, "per_share", event.per_share) &&
         get(j, "shares", event.shares) &&
         get(j, "home", event.home_club) &&
         get(j, "away", event.away_club) &&
         get(j, "home_goals", event.home_score) &&
         get(j, "away_goals", event.away_score) &&
         get(j, "equity", event.equity) &&
         get(j, "short_liability", event.short_liability) &&
         get(j, "fee", event.fee) &&
         get(j, "pool_diversion", event.pool_diversion) &&
         get(j, "pool_balance", event.pool_balance);
    if (!ok) return std::nullopt;

    const auto side_it = j.find("taker_side");
    if (side_it != j.end()) {
        if (!side_it->is_string()) return std::nullopt;
        const auto side = side_it->get<std::string>();
        if (side == "buy") {
            event.taker_side = exchange::Side::Buy;
        } else if (side == "sell") {
            event.taker_side = exchange::Side::Sell;
        } else {
            return std::nullopt;
        }
    }
    return event;
}

std::optional<SeasonEvent> parse_jsonl_line(std::string_view line) {
    const json j = json::parse(line, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) return std::nullopt;
    return season_event_from_json(j);
}

std::optional<std::vector<SeasonEvent>> read_season_events_jsonl(std::istream& in) {
    std::vector<SeasonEvent> events;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        auto event = parse_jsonl_line(line);
        if (!event.has_value()) return std::nullopt;
        events.push_back(std::move(*event));
    }
    return events;
}

void write_season_events_jsonl(std::ostream& out, const std::vector<SeasonEvent>& events) {
    for (const SeasonEvent& event : events) out << to_jsonl_line(event) << '\n';
}

}  // namespace exchange::observer

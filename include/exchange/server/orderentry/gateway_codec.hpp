#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "exchange/custody/custody_ledger.hpp"
#include "exchange/custody/types.hpp"
#include "exchange/server/protocol/protocol_codec.hpp"
#include "exchange/server/protocol/wire_types.hpp"

// The wire codec for the browser-facing order-entry WebSocket gateway. It is a
// superset of the plain-TCP order-entry protocol (protocol_codec): the order
// message *shapes* are identical (new_order / cancel in, ack / fill / reject
// out), so order validation stays in exactly one place (protocol_codec + the
// engine). On top of that it adds:
//   - an optional client_tag echoed back on an order's responses (a UI
//     correlation token; see the connection), and
//   - the Phase 6 brokerage control messages (signup / authenticate /
//     get_portfolio / get_leaderboard / integrity_check in; welcome / portfolio
//     / leaderboard / integrity_report out) that turn an anonymous session into
//     an attributed broker account.
//
// None of this leaks into OrderRouter/OutboundSink/the actor -- it is handled
// entirely here and in the gateway connection.
namespace exchange::server::orderentry {

// --- brokerage control messages (gateway-only, not part of protocol_codec) ---
struct SignupRequest {
    std::string broker_name;
};
struct AuthenticateRequest {
    custody::AccountId account_id;
    std::string token;
};
struct GetPortfolioRequest {};
struct GetLeaderboardRequest {};
struct IntegrityCheckRequest {
    std::optional<std::string> symbol;  // absent == all symbols
};

// The flattened set of everything a gateway client can send. NewOrderMessage and
// CancelMessage are the first two arms (unwrapped from protocol::ClientMessage),
// so existing std::get<NewOrderMessage>(...) call sites keep working.
using GatewayClientMessage =
    std::variant<protocol::NewOrderMessage, protocol::CancelMessage, SignupRequest, AuthenticateRequest,
                 GetPortfolioRequest, GetLeaderboardRequest, IntegrityCheckRequest>;

// A parsed client request plus the optional correlation tag that accompanied
// it, and the optional account a new_order is submitted on behalf
// of. on_behalf_of is parsed the same way client_tag is -- universally, not
// just for new_order -- but is only ever honored by the connection when the
// session authenticated as LIQUIDATOR_ACCOUNT; any other session supplying it
// is rejected outright (defense in depth, not just client trust).
struct GatewayRequest {
    GatewayClientMessage message;
    std::optional<std::string> client_tag;
    std::optional<custody::AccountId> on_behalf_of;
};

using GatewayParseResult = std::variant<GatewayRequest, protocol::ParseError>;

// Parses one WebSocket text frame. Never throws -- any malformed JSON,
// missing/wrong-typed field, or unknown "type" yields a protocol::ParseError
// (order-message field validation is delegated to protocol_codec, the single
// authority). A non-string client_tag is ignored rather than rejected.
GatewayParseResult parse_gateway_request(std::string_view frame);

// --- outbound serializers ---

// Serializes an ack/fill/reject, echoing client_tag when present. Reuses the
// exact TCP JSON of protocol::serialize and only adds "client_tag" on top.
std::string serialize_gateway_message(const protocol::ServerMessage& msg,
                                       const std::optional<std::string>& client_tag);

// Sent after a successful signup or authenticate. The token is included only on
// signup (shown once); omitted on authenticate.
std::string serialize_welcome(custody::AccountId account_id, const std::string& broker_name,
                              custody::Cents starting_cash, const std::optional<std::string>& token);

// A broker's current cash, valued net worth, and non-zero share positions.
std::string serialize_portfolio(custody::Cents cash, const custody::NetWorth& net_worth,
                                const std::vector<custody::Position>& positions);

// One leaderboard entry: a broker's name and total net worth.
struct LeaderboardRow {
    std::string broker_name;
    custody::Cents net_worth;
};
std::string serialize_leaderboard(const std::vector<LeaderboardRow>& rows);

// The result of an integrity check for one symbol (Section 3.4).
std::string serialize_integrity_report(const custody::IntegrityReport& report);

}  // namespace exchange::server::orderentry

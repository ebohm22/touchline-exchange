#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <variant>

#include "exchange/server/marketdata/market_event.hpp"

namespace exchange::server::marketdata {

struct SubscribeRequest {
    std::string symbol;
    std::size_t depth;  // SIZE_MAX (the default when omitted) = full depth
};
struct UnsubscribeRequest {
    std::string symbol;
};
using ClientRequest = std::variant<SubscribeRequest, UnsubscribeRequest>;

// Human-readable, for logging + folded into a wire-level error upstream.
struct ParseError {
    std::string message;
};

// Not std::expected -- this project pins C++20, std::expected is C++23.
using ParseResult = std::variant<ClientRequest, ParseError>;

// Parses one line (already stripped of its trailing '\n'). Never throws --
// any malformed JSON, missing/wrong-typed field, or unknown "type" yields a
// ParseError. Only checks JSON shape/type, same discipline as the order-entry
// protocol codec.
ParseResult parse_client_request(std::string_view line);

// Serializes to a single JSON line, without a trailing '\n' -- the caller
// appends it.
std::string serialize(const MarketDataEvent& event);

}  // namespace exchange::server::marketdata

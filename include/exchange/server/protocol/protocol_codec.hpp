#pragma once

#include <string>
#include <string_view>
#include <variant>

#include "exchange/server/protocol/wire_types.hpp"

namespace exchange::server::protocol {

// Human-readable, for logging + folded into a RejectPayload upstream.
struct ParseError {
    std::string message;
};

// Not std::expected -- this project pins C++20, std::expected is C++23.
using ParseResult = std::variant<ClientMessage, ParseError>;

// Parses one line (already stripped of its trailing '\n'). Never throws --
// any malformed JSON, missing/wrong-typed field, or unknown "type" yields a
// ParseError. Only checks JSON shape/type: semantic bounds (MAX_QTY, price
// positivity, ...) are MatchingEngine::submit_order's job, not duplicated
// here. Unknown extra fields are tolerated (forward-compatible wire format).
ParseResult parse_client_message(std::string_view line);

// Serializes to a single JSON line, without a trailing '\n' -- the caller
// appends it.
std::string serialize(const ServerMessage& msg);

}  // namespace exchange::server::protocol

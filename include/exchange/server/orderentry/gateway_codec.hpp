#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "exchange/server/protocol/protocol_codec.hpp"
#include "exchange/server/protocol/wire_types.hpp"

// The wire codec for the browser-facing order-entry WebSocket gateway. It is
// deliberately a thin superset of the plain-TCP order-entry protocol
// (protocol_codec): the message *shapes* are identical (new_order / cancel in,
// ack / fill / reject out), so order validation stays in exactly one place
// (protocol_codec + the engine). The one addition is an optional client_tag --
// an opaque, browser-generated correlation token echoed back on the responses
// for the order it named, so the UI can tie a submitted form to its own acks
// and fills without the server exposing any per-order identity in the shared
// market-data feed (which stays aggregated).
//
// The tag is handled entirely here and in the gateway connection; it is never
// threaded into OrderRouter/OutboundSink/the actor, so no core type changes
// for a UI convenience.
namespace exchange::server::orderentry {

// A parsed client request plus the optional correlation tag that accompanied
// it. The message itself reuses protocol::ClientMessage verbatim.
struct GatewayRequest {
    protocol::ClientMessage message;
    std::optional<std::string> client_tag;
};

using GatewayParseResult = std::variant<GatewayRequest, protocol::ParseError>;

// Parses one WebSocket text frame. Never throws -- any malformed JSON,
// missing/wrong-typed field, or unknown "type" yields a protocol::ParseError,
// same discipline as protocol_codec (which does the actual field validation;
// this only additionally lifts out client_tag). A non-string client_tag is
// ignored (treated as absent) rather than rejected -- it's a UI convenience,
// not part of the order.
GatewayParseResult parse_gateway_request(std::string_view frame);

// Serializes an outbound server message, echoing client_tag when one is
// present. Reuses the exact ack/fill/reject JSON of protocol::serialize and
// only adds the "client_tag" field on top, so a gateway client and a TCP
// client see the same core payloads.
std::string serialize_gateway_message(const protocol::ServerMessage& msg,
                                       const std::optional<std::string>& client_tag);

}  // namespace exchange::server::orderentry

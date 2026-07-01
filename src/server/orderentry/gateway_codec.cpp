#include "exchange/server/orderentry/gateway_codec.hpp"

#include <nlohmann/json.hpp>

namespace exchange::server::orderentry {

namespace {

using json = nlohmann::json;

}  // namespace

GatewayParseResult parse_gateway_request(std::string_view frame) {
    // Validation (field presence/types, side/order_type values) is delegated
    // to protocol_codec so there is exactly one authority for order shape --
    // client_tag is the only thing this codec knows that protocol_codec does
    // not, so we lift just that out of the raw JSON separately. Re-parsing a
    // tiny frame twice is negligible at this scale and keeps protocol_codec
    // untouched.
    auto parsed = protocol::parse_client_message(frame);
    if (std::holds_alternative<protocol::ParseError>(parsed)) {
        return std::get<protocol::ParseError>(parsed);
    }

    GatewayRequest request{std::get<protocol::ClientMessage>(parsed), std::nullopt};

    json j = json::parse(frame, nullptr, /*allow_exceptions=*/false);
    // protocol_codec already accepted this frame, so it parses and is an
    // object; the guard is just defensive. A non-string client_tag is treated
    // as absent (it's a UI convenience, not part of the order).
    if (!j.is_discarded() && j.is_object() && j.contains("client_tag") && j["client_tag"].is_string()) {
        request.client_tag = j.at("client_tag").get<std::string>();
    }
    return request;
}

std::string serialize_gateway_message(const protocol::ServerMessage& msg,
                                       const std::optional<std::string>& client_tag) {
    // Reuse the TCP protocol's exact ack/fill/reject JSON, then splice in the
    // optional client_tag so a browser and a script client see identical core
    // payloads. Re-parsing our own just-produced JSON keeps a single source of
    // truth for the payload shape.
    json j = json::parse(protocol::serialize(msg));
    if (client_tag.has_value()) {
        j["client_tag"] = *client_tag;
    }
    return j.dump();
}

}  // namespace exchange::server::orderentry

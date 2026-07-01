#pragma once

#include <string>
#include <variant>

#include "exchange/types.hpp"

namespace exchange::server::protocol {

// Plain structs, deliberately JSON-free -- protocol_codec.hpp/.cpp is the
// only place that #includes <nlohmann/json.hpp>.

struct NewOrderMessage {
    std::string symbol;
    exchange::Side side;
    exchange::OrderType order_type;
    exchange::Price price;  // ignored for Market orders
    exchange::Qty qty;
};

struct CancelMessage {
    std::string symbol;
    exchange::OrderId order_id;
};

using ClientMessage = std::variant<NewOrderMessage, CancelMessage>;

struct AckPayload {
    exchange::OrderId order_id;
};
struct FillPayload {
    exchange::OrderId order_id;
    exchange::OrderId counterparty_id;
    exchange::Price price;
    exchange::Qty qty;
};
struct RejectPayload {
    std::string reason;
};

using ServerMessage = std::variant<AckPayload, FillPayload, RejectPayload>;

}  // namespace exchange::server::protocol

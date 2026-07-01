#include "exchange/server/orderentry/order_entry_connection.hpp"

#include <algorithm>
#include <type_traits>
#include <utility>
#include <variant>

#include "exchange/order_request.hpp"
#include "exchange/server/orderentry/account_attribution.hpp"
#include "exchange/server/orderentry/gateway_codec.hpp"
#include "exchange/server/protocol/protocol_codec.hpp"
#include "exchange/server/protocol/wire_types.hpp"

namespace exchange::server::orderentry {

namespace {

std::string reject_reason_to_string(exchange::RejectReason reason) {
    switch (reason) {
        case exchange::RejectReason::None: return "none";
        case exchange::RejectReason::BadQty: return "invalid_qty";
        case exchange::RejectReason::BadPrice: return "invalid_price";
        case exchange::RejectReason::BadSide: return "invalid_side";
        case exchange::RejectReason::UnknownType: return "unknown_type";
    }
    return "unknown";
}

std::string reject(const std::string& reason, const std::optional<std::string>& tag) {
    return serialize_gateway_message(protocol::ServerMessage{protocol::RejectPayload{reason}}, tag);
}

}  // namespace

OrderEntryWsConnection::OrderEntryWsConnection(boost::beast::websocket::stream<WsTcpStream> ws,
                                               OrderRouter& router, OutboundSink& sink, SessionId session_id,
                                               BrokerageContext* brokerage)
    : ws_(std::move(ws)),
      strand_(boost::asio::make_strand(ws_.get_executor())),
      router_(router),
      sink_(sink),
      session_id_(session_id),
      brokerage_(brokerage) {}

void OrderEntryWsConnection::start() {
    auto self = shared_from_this();
    // Register as this session's delivery target BEFORE the first read can route
    // an order. The callback fires from a SymbolEngineActor worker thread, so it
    // only hops the event onto our strand; all connection state (account_id_,
    // order_meta_, tag_by_order_id_) is then touched single-threaded on strand_.
    sink_.connect_session(session_id_, [this, self](OutboundEvent event) {
        boost::asio::post(strand_, [this, self, event = std::move(event)]() mutable { deliver(std::move(event)); });
    });

    ws_.async_accept(boost::asio::bind_executor(strand_, [this, self](boost::beast::error_code ec) {
        if (ec) {
            close();
            return;
        }
        ws_.text(true);
        do_read();
    }));
}

void OrderEntryWsConnection::do_read() {
    auto self = shared_from_this();
    ws_.async_read(read_buffer_, boost::asio::bind_executor(
                                     strand_, [this, self](boost::beast::error_code ec, std::size_t) {
                                         if (ec) {
                                             close();
                                             return;
                                         }
                                         std::string frame = boost::beast::buffers_to_string(read_buffer_.data());
                                         read_buffer_.consume(read_buffer_.size());
                                         handle_message(std::move(frame));
                                         do_read();
                                     }));
}

void OrderEntryWsConnection::handle_message(std::string frame) {
    auto parsed = parse_gateway_request(frame);
    if (std::holds_alternative<protocol::ParseError>(parsed)) {
        enqueue(reject(std::get<protocol::ParseError>(parsed).message, std::nullopt));
        return;
    }

    auto request = std::get<GatewayRequest>(parsed);
    const auto& tag = request.client_tag;
    std::visit(
        [this, &tag](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, protocol::NewOrderMessage>) {
                handle_new_order(m, tag);
            } else if constexpr (std::is_same_v<T, protocol::CancelMessage>) {
                handle_cancel(m, tag);
            } else if constexpr (std::is_same_v<T, SignupRequest>) {
                handle_signup(m);
            } else if constexpr (std::is_same_v<T, AuthenticateRequest>) {
                handle_authenticate(m);
            } else if constexpr (std::is_same_v<T, GetPortfolioRequest>) {
                handle_get_portfolio();
            } else if constexpr (std::is_same_v<T, GetLeaderboardRequest>) {
                handle_get_leaderboard();
            } else {
                handle_integrity_check(m);
            }
        },
        request.message);
}

void OrderEntryWsConnection::handle_new_order(const protocol::NewOrderMessage& m,
                                              const std::optional<std::string>& tag) {
    if (brokerage_enabled() && !authenticated()) {
        enqueue(reject("not_authenticated", tag));
        return;
    }
    if (brokerage_enabled() && brokerage_->frozen != nullptr && brokerage_->frozen->load()) {
        enqueue(reject("market_frozen", tag));
        return;
    }

    const bool is_short_checkable = brokerage_enabled() && brokerage_->ledger != nullptr &&
                                    m.side == exchange::Side::Sell && m.qty > 0;
    // Atomically check-and-reserve shares for a sell (closes the check-then-fill
    // race between concurrent sells of one account). A short sell is rejected
    // here, before the order ever reaches the engine (constraint 4.1).
    if (is_short_checkable) {
        if (!brokerage_->ledger->try_reserve_shares(account_id_, m.symbol, static_cast<custody::Shares>(m.qty))) {
            enqueue(reject("insufficient_shares", tag));
            return;
        }
    }

    exchange::OrderRequest req{m.side, m.order_type, m.price, m.qty};
    auto [result, id] = router_.route_new_order(m.symbol, req, session_id_);
    if (result == RouteResult::UnknownSymbol) {
        if (is_short_checkable) {
            brokerage_->ledger->release_reservation(account_id_, m.symbol, static_cast<custody::Shares>(m.qty));
        }
        enqueue(reject("unknown_symbol", tag));
        return;
    }

    if (tag.has_value()) tag_by_order_id_[id] = *tag;
    if (brokerage_enabled()) {
        const custody::Shares reserved = is_short_checkable ? static_cast<custody::Shares>(m.qty) : 0;
        order_meta_[id] = OrderMeta{m.symbol, m.side, reserved};
    }
}

void OrderEntryWsConnection::handle_cancel(const protocol::CancelMessage& m,
                                           const std::optional<std::string>& tag) {
    auto result = router_.route_cancel(m.symbol, m.order_id);
    if (result == RouteResult::UnknownSymbol) {
        enqueue(reject("unknown_symbol", tag));
        return;
    }
    // Release whatever this (sell) order still had reserved. Optimistic: if it
    // already filled, reserved_remaining is 0 and this is a no-op.
    if (brokerage_enabled() && brokerage_->ledger != nullptr) {
        auto it = order_meta_.find(m.order_id);
        if (it != order_meta_.end() && it->second.side == exchange::Side::Sell &&
            it->second.reserved_remaining > 0) {
            brokerage_->ledger->release_reservation(account_id_, it->second.symbol, it->second.reserved_remaining);
            it->second.reserved_remaining = 0;
        }
    }
}

void OrderEntryWsConnection::handle_signup(const SignupRequest& m) {
    if (!brokerage_enabled() || brokerage_->registry == nullptr) {
        enqueue(reject("signup_unavailable", std::nullopt));
        return;
    }
    auto result = brokerage_->registry->signup(m.broker_name);
    account_id_ = result.account.id;  // bind this session to the new account
    enqueue(serialize_welcome(result.account.id, result.account.broker_name, result.account.starting_cash,
                              result.token));
}

void OrderEntryWsConnection::handle_authenticate(const AuthenticateRequest& m) {
    if (!brokerage_enabled() || brokerage_->registry == nullptr) {
        enqueue(reject("auth_unavailable", std::nullopt));
        return;
    }
    if (!brokerage_->registry->authenticate(m.account_id, m.token)) {
        enqueue(reject("authentication_failed", std::nullopt));
        return;
    }
    account_id_ = m.account_id;
    auto account = brokerage_->registry->lookup(m.account_id);
    enqueue(serialize_welcome(m.account_id, account ? account->broker_name : std::string{},
                              account ? account->starting_cash : 0, std::nullopt));
}

void OrderEntryWsConnection::handle_get_portfolio() {
    if (!brokerage_enabled() || !authenticated()) {
        enqueue(reject("not_authenticated", std::nullopt));
        return;
    }
    push_portfolio();
}

void OrderEntryWsConnection::handle_get_leaderboard() {
    if (!brokerage_enabled() || brokerage_->registry == nullptr || brokerage_->ledger == nullptr) {
        enqueue(reject("unavailable", std::nullopt));
        return;
    }
    std::vector<LeaderboardRow> rows;
    for (const auto& account : brokerage_->registry->all_accounts()) {
        const custody::Cents net =
            brokerage_->prices != nullptr
                ? brokerage_->ledger->net_worth(account.id, *brokerage_->prices).total
                : brokerage_->ledger->cash(account.id);
        rows.push_back(LeaderboardRow{account.broker_name, net});
    }
    std::sort(rows.begin(), rows.end(),
              [](const LeaderboardRow& a, const LeaderboardRow& b) { return a.net_worth > b.net_worth; });
    enqueue(serialize_leaderboard(rows));
}

void OrderEntryWsConnection::handle_integrity_check(const IntegrityCheckRequest& m) {
    if (!brokerage_enabled() || brokerage_->ledger == nullptr) {
        enqueue(reject("unavailable", std::nullopt));
        return;
    }
    if (m.symbol.has_value()) {
        enqueue(serialize_integrity_report(brokerage_->ledger->integrity_check(*m.symbol)));
    } else {
        for (const auto& report : brokerage_->ledger->integrity_check_all()) {
            enqueue(serialize_integrity_report(report));
        }
    }
}

void OrderEntryWsConnection::deliver(OutboundEvent event) {
    // Runs on strand_. This is the session->account delivery point: it attributes
    // the fill into the ledger, releases sell reservations, pushes a fresh
    // portfolio, and (for every event) echoes the client_tag of the named order.
    std::visit(
        [this](auto&& e) {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, OutboundAck>) {
                enqueue(serialize_gateway_message(protocol::AckPayload{e.order_id}, lookup_tag(e.order_id)));
            } else if constexpr (std::is_same_v<T, OutboundFill>) {
                bool attributed = false;
                if (brokerage_ != nullptr && brokerage_->ledger != nullptr && authenticated()) {
                    auto it = order_meta_.find(e.order_id);
                    if (it != order_meta_.end()) {
                        attribute_fill(*brokerage_->ledger, account_id_, it->second.symbol, it->second.side, e);
                        if (it->second.side == exchange::Side::Sell) {
                            const custody::Shares rel =
                                std::min<custody::Shares>(it->second.reserved_remaining,
                                                          static_cast<custody::Shares>(e.qty));
                            if (rel > 0) {
                                brokerage_->ledger->release_reservation(account_id_, it->second.symbol, rel);
                                it->second.reserved_remaining -= rel;
                            }
                        }
                        attributed = true;
                    }
                }
                enqueue(serialize_gateway_message(
                    protocol::FillPayload{e.order_id, e.counterparty_id, e.price, e.qty}, lookup_tag(e.order_id)));
                if (attributed) push_portfolio();
            } else {  // OutboundReject
                if (brokerage_ != nullptr && brokerage_->ledger != nullptr && authenticated() &&
                    e.order_id != exchange::NO_ORDER_ID) {
                    auto it = order_meta_.find(e.order_id);
                    if (it != order_meta_.end() && it->second.side == exchange::Side::Sell &&
                        it->second.reserved_remaining > 0) {
                        brokerage_->ledger->release_reservation(account_id_, it->second.symbol,
                                                                it->second.reserved_remaining);
                        it->second.reserved_remaining = 0;
                    }
                }
                enqueue(serialize_gateway_message(
                    protocol::RejectPayload{reject_reason_to_string(e.reason)}, lookup_tag(e.order_id)));
            }
        },
        event);
}

void OrderEntryWsConnection::push_portfolio() {
    if (brokerage_ == nullptr || brokerage_->ledger == nullptr || !authenticated()) return;
    auto& ledger = *brokerage_->ledger;
    const custody::Cents cash = ledger.cash(account_id_);
    const auto positions = ledger.all_positions(account_id_);
    const custody::NetWorth nw = brokerage_->prices != nullptr
                                     ? ledger.net_worth(account_id_, *brokerage_->prices)
                                     : custody::NetWorth{cash, 0, cash};
    enqueue(serialize_portfolio(cash, nw, positions));
}

std::optional<std::string> OrderEntryWsConnection::lookup_tag(exchange::OrderId id) const {
    auto it = tag_by_order_id_.find(id);
    if (it == tag_by_order_id_.end()) return std::nullopt;
    return it->second;
}

void OrderEntryWsConnection::enqueue(std::string json_line) {
    bool idle = write_queue_.empty();
    write_queue_.push_back(std::move(json_line));
    if (idle) write_next();
}

void OrderEntryWsConnection::write_next() {
    auto self = shared_from_this();
    ws_.async_write(boost::asio::buffer(write_queue_.front()),
                     boost::asio::bind_executor(strand_, [this, self](boost::beast::error_code ec, std::size_t) {
                         if (ec) {
                             close();
                             return;
                         }
                         write_queue_.pop_front();
                         if (!write_queue_.empty()) write_next();
                     }));
}

void OrderEntryWsConnection::shutdown(std::function<void()> on_closed) {
    auto self = shared_from_this();
    boost::asio::post(strand_, [this, self, on_closed = std::move(on_closed)]() {
        close();
        if (on_closed) on_closed();
    });
}

void OrderEntryWsConnection::close() {
    boost::beast::error_code ec;
    ws_.next_layer().socket().close(ec);
    sink_.disconnect_session(session_id_);
}

}  // namespace exchange::server::orderentry

#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>

#include "exchange/custody/types.hpp"
#include "exchange/server/order_router.hpp"
#include "exchange/server/orderentry/brokerage_context.hpp"
#include "exchange/server/orderentry/gateway_codec.hpp"
#include "exchange/server/outbound_sink.hpp"
#include "exchange/types.hpp"

namespace exchange::server::orderentry {

// Concrete (non-type-erased) Beast executor, for the same reason the
// market-data stack uses one: strand<any_io_executor> + bind_executor on a
// composed Beast operation fails to compile in this Boost/Beast version.
// Declared here independently of the market-data typedefs so the two
// WebSocket stacks stay decoupled -- they happen to resolve to the same
// underlying type, but neither includes the other's header.
using WsExecutor = boost::asio::io_context::executor_type;
using WsTcpStream = boost::beast::basic_stream<boost::asio::ip::tcp, WsExecutor>;
using WsTcpSocket = boost::asio::basic_stream_socket<boost::asio::ip::tcp, WsExecutor>;
using WsAcceptor = boost::asio::basic_socket_acceptor<boost::asio::ip::tcp, WsExecutor>;

// One instance per accepted order-entry WebSocket connection -- the
// browser-reachable counterpart to the plain-TCP ConnectionHandler. It routes
// new_order/cancel through the SAME OrderRouter and registers on the SAME
// OutboundSink as ConnectionHandler (this is the concrete proof that
// OrderRouter is transport-agnostic), so a browser and a script client are
// indistinguishable to the matching path.
//
// Unlike ConnectionHandler there is no manual line-splitting: WebSocket
// framing already delimits messages, so one async_read yields one request
// (same as MarketDataConnection). The outbound side is a plain unbounded write
// queue rather than the bounded broadcast queue market data needs -- order
// entry is request/response, not fan-out, so there is no slow-consumer flood
// to bound against.
//
// client_tag handling lives entirely here: a browser-supplied correlation
// token is remembered per assigned order id and echoed back on that order's
// ack/fill, so nothing about it leaks into OrderRouter/OutboundSink/the actor.
class OrderEntryWsConnection : public std::enable_shared_from_this<OrderEntryWsConnection> {
public:
    // brokerage is optional (nullptr -> account-free gateway, for transport unit
    // tests). When present, this connection requires authentication before it
    // routes orders, attributes its fills into the ledger, rejects short sells,
    // and pushes portfolio updates.
    OrderEntryWsConnection(boost::beast::websocket::stream<WsTcpStream> ws, OrderRouter& router,
                           OutboundSink& sink, SessionId session_id,
                           BrokerageContext* brokerage = nullptr);

    void start();

    // Same shape as ConnectionHandler/MarketDataConnection::shutdown:
    // idempotent, safe from any thread, the actual close happens on this
    // connection's own strand, and on_closed (if given) runs after the close
    // completes so shutdown sequencing can wait for it.
    void shutdown(std::function<void()> on_closed = nullptr);

private:
    // Per-order state the gateway privately tracks (all strand-local, no lock):
    // the symbol+side it was submitted with (to build an AccountFill on delivery),
    // how many shares are still reserved for it (a sell that hasn't fully
    // filled/cancelled -- buys reserve nothing), and which account its fills
    // are attributed to. target_account equals the submitting session's own
    // account_id_ for every ordinary order; it differs only for an order the
    // LIQUIDATOR_ACCOUNT session submitted on_behalf_of a breached account --
    // that account, not the liquidator, owns the resulting fill.
    struct OrderMeta {
        custody::Symbol symbol;
        exchange::Side side;
        custody::Shares reserved_remaining;
        custody::AccountId target_account;
    };

    void do_read();
    void handle_message(std::string frame);
    // Brokerage message handlers (no-op / not-authenticated when brokerage_ is
    // null or the session is unauthenticated, as appropriate).
    void handle_new_order(const protocol::NewOrderMessage& m, const std::optional<std::string>& tag,
                          const std::optional<custody::AccountId>& on_behalf_of);
    void handle_cancel(const protocol::CancelMessage& m, const std::optional<std::string>& tag);
    void handle_signup(const SignupRequest& m);
    void handle_authenticate(const AuthenticateRequest& m);
    void handle_get_portfolio();
    void handle_get_leaderboard();
    void handle_integrity_check(const IntegrityCheckRequest& m);

    void deliver(OutboundEvent event);
    void push_portfolio();  // enqueue a portfolio snapshot for account_id_
    std::optional<std::string> lookup_tag(exchange::OrderId id) const;
    void enqueue(std::string json_line);
    void write_next();
    void close();

    bool brokerage_enabled() const { return brokerage_ != nullptr; }
    bool authenticated() const { return account_id_ != custody::NO_ACCOUNT; }

    boost::beast::websocket::stream<WsTcpStream> ws_;
    boost::asio::strand<WsExecutor> strand_;
    boost::beast::flat_buffer read_buffer_;
    OrderRouter& router_;
    OutboundSink& sink_;
    SessionId session_id_;
    BrokerageContext* brokerage_;
    // The account this session authenticated as (NO_ACCOUNT until it does).
    // Strand-local: set in handle_message, read in deliver (which posts to the
    // strand first), so no lock is needed.
    custody::AccountId account_id_ = custody::NO_ACCOUNT;
    std::deque<std::string> write_queue_;
    // order id -> the client_tag the submitter attached (strand-local).
    std::unordered_map<exchange::OrderId, std::string> tag_by_order_id_;
    // order id -> the gateway's private metadata for that order (strand-local).
    std::unordered_map<exchange::OrderId, OrderMeta> order_meta_;
};

}  // namespace exchange::server::orderentry

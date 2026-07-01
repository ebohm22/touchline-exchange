#include "exchange/server/marketdata/market_data_connection.hpp"

#include <type_traits>
#include <utility>
#include <variant>

#include <nlohmann/json.hpp>

#include "exchange/server/marketdata/market_data_codec.hpp"

namespace exchange::server::marketdata {

namespace {

std::string make_error_line(const std::string& reason) {
    return nlohmann::json{{"type", "error"}, {"reason", reason}}.dump();
}

}  // namespace

MarketDataConnection::MarketDataConnection(boost::beast::websocket::stream<WsTcpStream> ws, OrderRouter& router,
                                            MarketDataPublisher& publisher, SessionId session_id,
                                            std::size_t outbound_queue_capacity)
    : ws_(std::move(ws)),
      strand_(boost::asio::make_strand(ws_.get_executor())),
      router_(router),
      publisher_(publisher),
      session_id_(session_id),
      outbound_queue_(outbound_queue_capacity) {}

void MarketDataConnection::start() {
    auto self = shared_from_this();
    ws_.async_accept(boost::asio::bind_executor(strand_, [this, self](boost::beast::error_code ec) {
        if (ec) {
            close();
            return;
        }
        ws_.text(true);
        do_read();
    }));
}

void MarketDataConnection::do_read() {
    auto self = shared_from_this();
    ws_.async_read(read_buffer_, boost::asio::bind_executor(
                                     strand_, [this, self](boost::beast::error_code ec, std::size_t) {
                                         if (ec) {
                                             close();
                                             return;
                                         }
                                         std::string message = boost::beast::buffers_to_string(read_buffer_.data());
                                         read_buffer_.consume(read_buffer_.size());
                                         handle_message(std::move(message));
                                         do_read();
                                     }));
}

void MarketDataConnection::handle_message(std::string message) {
    auto parsed = parse_client_request(message);
    if (std::holds_alternative<ParseError>(parsed)) {
        queue_immediate(make_error_line(std::get<ParseError>(parsed).message));
        return;
    }

    auto request = std::get<ClientRequest>(parsed);
    std::visit(
        [this](auto&& r) {
            using T = std::decay_t<decltype(r)>;
            if constexpr (std::is_same_v<T, SubscribeRequest>) {
                auto result = router_.route_subscribe(r.symbol, session_id_, deliver_fn(), r.depth);
                if (result == RouteResult::UnknownSymbol) {
                    queue_immediate(make_error_line("unknown_symbol"));
                }
            } else {
                auto result = router_.route_unsubscribe(r.symbol, session_id_);
                if (result == RouteResult::UnknownSymbol) {
                    queue_immediate(make_error_line("unknown_symbol"));
                }
            }
        },
        request);
}

MarketDataDeliverFn MarketDataConnection::deliver_fn() {
    auto self = shared_from_this();
    return [this, self](MarketDataEvent event) {
        if (outbound_queue_.try_push(std::move(event))) {
            boost::asio::post(strand_, [this, self] { kick_write(); });
        } else {
            // Slow/stalled subscriber: disconnect rather than block the
            // publishing actor thread or grow memory without bound.
            shutdown(nullptr);
        }
    };
}

void MarketDataConnection::queue_immediate(std::string json_line) {
    auto self = shared_from_this();
    boost::asio::post(strand_, [this, self, json_line = std::move(json_line)]() mutable {
        immediate_queue_.push_back(std::move(json_line));
        kick_write();
    });
}

void MarketDataConnection::kick_write() {
    if (!writing_) {
        writing_ = true;
        do_write();
    }
}

void MarketDataConnection::do_write() {
    if (!immediate_queue_.empty()) {
        current_write_ = std::move(immediate_queue_.front());
        immediate_queue_.pop_front();
    } else if (auto event = outbound_queue_.try_pop()) {
        current_write_ = serialize(*event);
    } else {
        writing_ = false;
        return;
    }

    auto self = shared_from_this();
    ws_.async_write(boost::asio::buffer(current_write_),
                     boost::asio::bind_executor(strand_, [this, self](boost::beast::error_code ec, std::size_t) {
                         if (ec) {
                             close();
                             return;
                         }
                         do_write();
                     }));
}

void MarketDataConnection::shutdown(std::function<void()> on_closed) {
    auto self = shared_from_this();
    boost::asio::post(strand_, [this, self, on_closed = std::move(on_closed)]() {
        close();
        if (on_closed) on_closed();
    });
}

void MarketDataConnection::close() {
    boost::beast::error_code ec;
    ws_.next_layer().socket().close(ec);
    publisher_.unsubscribe_all(session_id_);
}

}  // namespace exchange::server::marketdata

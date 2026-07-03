#include "exchange/server/observer/observer_connection.hpp"

#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "exchange/observer/season_event_codec.hpp"

namespace exchange::server::observer {

ObserverConnection::ObserverConnection(boost::beast::websocket::stream<WsTcpStream> ws,
                                       exchange::observer::SeasonRecording& recording,
                                       std::size_t batch_size)
    : ws_(std::move(ws)),
      strand_(boost::asio::make_strand(ws_.get_executor())),
      recording_(recording),
      batch_size_(batch_size == 0 ? 1 : batch_size) {}

void ObserverConnection::start() {
    auto self = shared_from_this();
    ws_.async_accept(boost::asio::bind_executor(strand_, [this, self](boost::beast::error_code ec) {
        if (ec) {
            close();
            return;
        }
        ws_.text(true);
        // Register for wake-ups BEFORE the first catch-up pass: an append
        // landing between "slice came back empty" and registration would
        // otherwise be a missed wake-up and a stalled subscriber. The
        // listener body is cheap and lock-free by design -- append() invokes
        // it outside the recording's mutex, and all it does is post.
        listener_id_ = recording_.add_listener([this, self](std::uint64_t) {
            boost::asio::post(strand_, [this, self] { kick_write(); });
        });
        listener_registered_ = true;
        kick_write();
        do_read();
    }));
}

void ObserverConnection::do_read() {
    auto self = shared_from_this();
    ws_.async_read(read_buffer_,
                   boost::asio::bind_executor(strand_, [this, self](boost::beast::error_code ec, std::size_t) {
                       // The observer feed is read-only by hard rule (plan
                       // 3.5): there are no valid inbound frames, so ANY
                       // successful read -- like any transport error -- ends
                       // the connection. No parse, no dispatch, no reply.
                       (void)ec;
                       close();
                   }));
}

void ObserverConnection::kick_write() {
    if (closed_ || writing_) return;
    writing_ = true;
    do_write();
}

void ObserverConnection::do_write() {
    if (closed_) {
        writing_ = false;
        return;
    }
    const std::vector<exchange::observer::SeasonEvent> events =
        recording_.events_from(next_sequence_, batch_size_);
    if (events.empty()) {
        writing_ = false;  // caught up; the listener will kick us on the next append
        return;
    }
    next_sequence_ += events.size();

    nlohmann::json frame;
    frame["type"] = "events";
    nlohmann::json body = nlohmann::json::array();
    for (const auto& event : events) body.push_back(exchange::observer::to_json(event));
    frame["events"] = std::move(body);
    current_write_ = frame.dump();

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

void ObserverConnection::shutdown(std::function<void()> on_closed) {
    auto self = shared_from_this();
    boost::asio::post(strand_, [this, self, on_closed = std::move(on_closed)]() {
        close();
        if (on_closed) on_closed();
    });
}

void ObserverConnection::close() {
    if (closed_) return;
    closed_ = true;
    if (listener_registered_) {
        recording_.remove_listener(listener_id_);
        listener_registered_ = false;
    }
    boost::beast::error_code ec;
    ws_.next_layer().socket().close(ec);
}

}  // namespace exchange::server::observer

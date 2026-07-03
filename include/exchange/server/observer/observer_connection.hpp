#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>

#include "exchange/observer/season_recording.hpp"

namespace exchange::server::observer {

// Concrete (non-type-erased) executor, same rationale as the market-data
// stack: strand<any_io_executor> + bind_executor on a composed Beast
// operation fails to compile in this Boost/Beast version. Deliberately
// re-declared here rather than including the marketdata header -- the two
// stacks share a pattern, never a type.
using WsExecutor = boost::asio::io_context::executor_type;
using WsTcpStream = boost::beast::basic_stream<boost::asio::ip::tcp, WsExecutor>;
using WsTcpSocket = boost::asio::basic_stream_socket<boost::asio::ip::tcp, WsExecutor>;
using WsAcceptor = boost::asio::basic_socket_acceptor<boost::asio::ip::tcp, WsExecutor>;

// One spectator dashboard connection (plan 2.3): streams the entire season
// recording, from sequence 1, then tails live appends -- there is no separate
// "snapshot" protocol, because the recording IS the snapshot (plan 3.2).
//
// Delivery is CATCH-UP, not queued fan-out: this connection remembers only
// `next_sequence_` and repeatedly asks the recording for the next slice, so
// the log itself is the buffer. A slow subscriber simply reads older slices
// -- nothing accumulates per-connection and nobody blocks the producer. This
// deliberately differs from the market-data path's bounded-queue-or-disconnect:
// that feed's source is transient events which are gone if unqueued;
// this feed's source is a complete in-memory log that can be re-read at any
// offset.
//
// READ-ONLY by hard rule (plan 3.5): the observer protocol has no inbound
// messages at all. Any frame a client sends closes the connection.
class ObserverConnection : public std::enable_shared_from_this<ObserverConnection> {
public:
    ObserverConnection(boost::beast::websocket::stream<WsTcpStream> ws,
                       exchange::observer::SeasonRecording& recording, std::size_t batch_size);

    void start();

    // Idempotent, safe from any thread; the actual close happens on this
    // connection's strand, and on_closed (if given) runs after it completes.
    void shutdown(std::function<void()> on_closed = nullptr);

private:
    void do_read();
    void do_write();
    void kick_write();
    void close();

    boost::beast::websocket::stream<WsTcpStream> ws_;
    boost::asio::strand<WsExecutor> strand_;
    boost::beast::flat_buffer read_buffer_;
    exchange::observer::SeasonRecording& recording_;
    std::size_t batch_size_;

    // All strand-confined.
    std::uint64_t next_sequence_ = 1;
    std::string current_write_;
    bool writing_ = false;
    bool closed_ = false;
    bool listener_registered_ = false;
    exchange::observer::SeasonRecording::ListenerId listener_id_ = 0;
};

}  // namespace exchange::server::observer

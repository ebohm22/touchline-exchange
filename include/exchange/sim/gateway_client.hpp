#pragma once

#include <string>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

// A bot's connection to the exchange: a plain, SYNCHRONOUS WebSocket client
// speaking the same gateway protocol a browser does (plan 3.2 -- bots are
// ordinary clients of the same order-entry path, no backdoors). Synchronous
// on purpose: the season harness is lock-step (one in-flight action at a
// time, every expected message read by exact count), which is what makes a
// multi-threaded server byte-for-byte reproducible.
namespace exchange::sim {

class GatewayBotClient {
public:
    // Connects and completes the WebSocket handshake against localhost:port.
    GatewayBotClient(boost::asio::io_context& io, unsigned short port);

    void send(const nlohmann::json& message);
    nlohmann::json recv();  // blocking: exactly one frame

    // recv() + assert the frame's "type"; context is for the error message.
    nlohmann::json expect(const std::string& type, const std::string& context);

    void close();

private:
    boost::beast::websocket::stream<boost::asio::ip::tcp::socket> ws_;
};

}  // namespace exchange::sim

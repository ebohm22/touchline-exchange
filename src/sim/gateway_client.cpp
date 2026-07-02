#include "exchange/sim/gateway_client.hpp"

#include <stdexcept>

#include <sys/socket.h>
#include <sys/time.h>

namespace exchange::sim {

GatewayBotClient::GatewayBotClient(boost::asio::io_context& io, unsigned short port) : ws_(io) {
    ws_.next_layer().connect(
        boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));
    // Deadlock insurance, not flow control: the lock-step protocol only ever
    // reads frames it can PROVE are coming, so a blocking read that stalls
    // this long is a harness/protocol bug -- surface it as an error instead
    // of hanging the suite. Generous enough for sanitizer builds.
    timeval timeout{};
    timeout.tv_sec = 120;
    ::setsockopt(ws_.next_layer().native_handle(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ws_.handshake("localhost", "/");
    ws_.text(true);
}

void GatewayBotClient::send(const nlohmann::json& message) {
    ws_.write(boost::asio::buffer(message.dump()));
}

nlohmann::json GatewayBotClient::recv() {
    boost::beast::flat_buffer buffer;
    ws_.read(buffer);
    return nlohmann::json::parse(boost::beast::buffers_to_string(buffer.data()));
}

nlohmann::json GatewayBotClient::expect(const std::string& type, const std::string& context) {
    nlohmann::json message = recv();
    if (!message.contains("type") || message.at("type") != type) {
        throw std::runtime_error("gateway client: expected '" + type + "' while " + context + ", got: " +
                                 message.dump());
    }
    return message;
}

void GatewayBotClient::close() {
    boost::beast::error_code ec;
    ws_.next_layer().close(ec);  // abrupt close is fine; the server tolerates it
}

}  // namespace exchange::sim

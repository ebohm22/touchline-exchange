#pragma once

// A tiny synchronous test-only TCP client: connect, write a line, read a
// line. Never linked into the server binary -- test infrastructure only.

#include <istream>
#include <string>

#include <asio.hpp>

namespace exchange::server::test_support {

class TestTcpClient {
public:
    TestTcpClient(asio::io_context& io, unsigned short port) : socket_(io) {
        socket_.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
    }

    void send_line(const std::string& line) { asio::write(socket_, asio::buffer(line + "\n")); }

    std::string read_line() {
        asio::read_until(socket_, buffer_, '\n');
        std::istream is(&buffer_);
        std::string line;
        std::getline(is, line);
        return line;
    }

private:
    asio::ip::tcp::socket socket_;
    asio::streambuf buffer_;
};

}  // namespace exchange::server::test_support

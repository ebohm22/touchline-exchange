// Process entry point for the order-entry + market-data service. Usage:
//   exchange_server_main [symbol_registry_path] [order_entry_port] [market_data_port]
// Defaults to config/symbols.json, port 9000 (order entry, TCP+JSON), and
// port 9001 (market data, WebSocket).

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <thread>

#include "exchange/server/exchange_server.hpp"

namespace {

exchange::server::ExchangeServer* g_server = nullptr;

void handle_signal(int) {
    if (g_server) g_server->stop();
}

}  // namespace

int main(int argc, char** argv) {
    std::string registry_path = argc > 1 ? argv[1] : "config/symbols.json";
    unsigned short port = argc > 2 ? static_cast<unsigned short>(std::atoi(argv[2])) : 9000;
    unsigned short market_data_port = argc > 3 ? static_cast<unsigned short>(std::atoi(argv[3])) : 9001;

    exchange::server::ExchangeServerConfig config{
        registry_path, port, market_data_port, std::max<std::size_t>(1, std::thread::hardware_concurrency())};

    exchange::server::ExchangeServer server(std::move(config));
    g_server = &server;
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::cout << "exchange_server_main: starting on port " << port << " (order entry) and " << market_data_port
              << " (market data) with registry '" << registry_path << "'\n";
    server.run();
    std::cout << "exchange_server_main: shut down cleanly\n";
    return 0;
}

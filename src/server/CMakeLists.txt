# server_core: actor/queue/routing plumbing. Depends only on matching_engine +
# threads -- no Asio, no JSON.
add_library(server_core
  symbol_engine_actor.cpp
  order_router.cpp)
target_include_directories(server_core PUBLIC
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(server_core PUBLIC matching_engine Threads::Threads)
target_link_libraries(server_core PRIVATE exchange_warnings)
target_compile_features(server_core PUBLIC cxx_std_20)

# server_net: wire protocol + Asio networking. The only place Asio/nlohmann-json
# headers are visible.
add_library(server_net
  protocol/protocol_codec.cpp
  symbol_registry.cpp
  connection_handler.cpp
  exchange_server.cpp)
target_link_libraries(server_net PUBLIC server_core asio::asio nlohmann_json::nlohmann_json)
target_link_libraries(server_net PRIVATE exchange_warnings)

# A static-library .o is only pulled into the final link if it resolves some
# other undefined reference -- __tsan_default_suppressions is discovered by
# the TSan runtime itself, not called from our code, so it must be linked
# directly into each executable (not buried inside libserver_net.a) or the
# linker drops it.
if(EXCHANGE_TSAN)
  add_library(tsan_suppressions OBJECT tsan_suppressions.cpp)
  target_link_libraries(tsan_suppressions PRIVATE exchange_warnings)
endif()

# server_marketdata: WebSocket market-data fan-out (Boost.Beast + Boost.Asio).
# Kept as its own target so order-entry code (server_net, standalone Asio)
# never sees a Boost header -- the two I/O stacks coexist but stay isolated.
add_library(server_marketdata
  marketdata/market_data_codec.cpp
  marketdata/market_data_connection.cpp
  marketdata/market_data_server.cpp)
target_link_libraries(server_marketdata PUBLIC server_core Boost::headers nlohmann_json::nlohmann_json)
target_link_libraries(server_marketdata PRIVATE exchange_warnings)

# ExchangeServer composes both stacks (order entry + market data), so it's
# the one place that links both server_net and server_marketdata.
target_link_libraries(server_net PUBLIC server_marketdata)

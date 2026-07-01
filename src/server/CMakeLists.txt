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

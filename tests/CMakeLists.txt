# Catch2 v3 pulled in via FetchContent (pinned tag, shallow clone).
include(FetchContent)
FetchContent_Declare(
  Catch2
  GIT_REPOSITORY https://github.com/catchorg/Catch2.git
  GIT_TAG        v3.7.1
  GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(Catch2)

add_executable(unit_tests
  test_matching_engine.cpp
  server/test_thread_safe_queue.cpp
  server/test_order_id_allocator.cpp
  server/test_outbound_sink.cpp
  server/test_symbol_engine_actor.cpp
  server/test_order_router.cpp
  server/marketdata/test_market_data_publisher.cpp)

target_link_libraries(unit_tests PRIVATE
  matching_engine
  Catch2::Catch2WithMain)

# server_core (actor/queue/routing) test files get appended to unit_tests as
# they're written -- dependency-light (no Asio/JSON), so they belong in this
# fast executable rather than server_tests below.
if(EXCHANGE_BUILD_SERVER)
  target_link_libraries(unit_tests PRIVATE server_core)
endif()

# Slightly relaxed warnings for tests: Catch2 macros can trip -Wconversion in a
# way that is not our bug. The engine target keeps the strict set.
target_compile_options(unit_tests PRIVATE -Wall -Wextra)

# Register each TEST_CASE with CTest so `ctest` reports them individually.
list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
include(Catch)
catch_discover_tests(unit_tests)

# server_tests: everything that needs Asio/JSON (server_net), kept out of the
# fast unit_tests executable above.
if(EXCHANGE_BUILD_SERVER)
  add_executable(server_tests
    server/test_protocol_codec.cpp
    server/test_symbol_registry.cpp
    server/test_connection_handler.cpp
    server/test_integration_multi_client.cpp
    server/marketdata/test_market_data_codec.cpp
    server/marketdata/test_market_data_connection.cpp
    server/marketdata/test_market_data_server.cpp
    server/marketdata/test_integration_marketdata.cpp
    server/orderentry/test_gateway_codec.cpp
    server/orderentry/test_order_entry_connection.cpp
    server/orderentry/test_order_entry_server.cpp
    server/orderentry/test_integration_gateway.cpp)

  target_link_libraries(server_tests PRIVATE
    server_net
    Catch2::Catch2WithMain)

  if(EXCHANGE_TSAN)
    target_link_libraries(server_tests PRIVATE tsan_suppressions)
  endif()

  target_compile_options(server_tests PRIVATE -Wall -Wextra)

  catch_discover_tests(server_tests)
endif()

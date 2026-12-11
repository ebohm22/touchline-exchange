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
# fast executable rather than server_tests below. The Phase 6 `custody` layer is
# likewise Boost/Asio-free, so its unit tests live here too.
if(EXCHANGE_BUILD_SERVER)
  target_link_libraries(unit_tests PRIVATE server_core custody sim_core observer_core auth_core)
  target_sources(unit_tests PRIVATE
    auth/test_auth_service.cpp
    server/custody/test_custody_ledger.cpp
    server/custody/test_account_registry.cpp
    server/custody/test_sqlite_store.cpp
    server/custody/test_attribution.cpp
    server/custody/test_listing_book.cpp
    server/custody/test_dividend_engine.cpp
    server/custody/test_dividend_pool.cpp
    server/custody/test_margin_engine.cpp
    server/custody/test_liquidation_executor.cpp
    server/custody/test_config_loader.cpp
    sim/test_sim_foundations.cpp
    sim/test_synthetic_world.cpp
    sim/test_belief_model.cpp
    sim/test_valuation_model.cpp
    sim/test_archetypes.cpp
    sim/test_shadow_book.cpp
    sim/test_market_maker.cpp
    observer/test_season_event_codec.cpp
    observer/test_season_recording.cpp
    observer/test_projections.cpp
    observer/test_season_metrics.cpp)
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
    server/orderentry/test_gateway_brokerage.cpp
    server/orderentry/test_integration_gateway.cpp
    server/app/test_house_client.cpp
    server/app/test_last_trade_cache.cpp
    server/app/test_scheduler.cpp
    server/app/test_season_controller.cpp
    server/app/test_persistence_restart.cpp
    server/app/test_integration_brokerage.cpp
    server/sim/test_season_simulator.cpp
    server/sim/test_market_balance_season.cpp
    server/sim/test_underwriter_stabilization.cpp
    server/sim/test_market_maker_season.cpp
    server/sim/test_season_observer.cpp
    server/sim/test_short_squeeze.cpp
    server/observer/test_observer_server.cpp
    server/play/test_gameweek_controller.cpp
    server/play/test_play_mode.cpp)

  target_link_libraries(server_tests PRIVATE
    server_app
    sim_runner
    sim_play
    server_observer
    Catch2::Catch2WithMain)

  if(EXCHANGE_TSAN)
    target_link_libraries(server_tests PRIVATE tsan_suppressions)
  endif()

  target_compile_options(server_tests PRIVATE -Wall -Wextra)

  catch_discover_tests(server_tests)
endif()

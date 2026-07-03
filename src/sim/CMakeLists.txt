# Phase 7 season simulator, split the same way as the server targets (D20):
#
# sim_core -- the pure simulation logic: seeded world generation, bot belief/
# valuation/strategy models, and the shadow-book fill oracle. Pure computation
# over custody types: NO Asio, NO Boost, NO networking -- so its rich unit
# tests join the fast dependency-light `unit_tests` executable.
add_library(sim_core
  synthetic_world.cpp
  league_table.cpp
  belief_model.cpp
  valuation_model.cpp
  archetypes.cpp
  shadow_book.cpp
  market_maker.cpp)
target_include_directories(sim_core PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(sim_core PUBLIC custody)
target_link_libraries(sim_core PRIVATE exchange_warnings)
target_compile_features(sim_core PUBLIC cxx_std_20)

# sim_runner -- the harness that drives the REAL stack: a synchronous
# Boost.Beast gateway client per bot and the SeasonSimulator orchestrator
# (simulated clock + synthetic world + lock-step turn protocol) around a full
# server_app Application. The only sim target that sees Boost or the server.
add_library(sim_runner
  gateway_client.cpp
  season_simulator.cpp)
target_link_libraries(sim_runner PUBLIC sim_core server_app observer_core Boost::headers nlohmann_json::nlohmann_json)
target_link_libraries(sim_runner PRIVATE exchange_warnings)
target_compile_features(sim_runner PUBLIC cxx_std_20)

# The single command that simulates a whole season (Phase 7's definition of
# done). Lives beside the libraries it drives; same tsan-suppressions note as
# exchange_server_main (see the root CMakeLists).
add_executable(season_sim season_sim_main.cpp)
target_link_libraries(season_sim PRIVATE sim_runner server_observer exchange_warnings)
if(EXCHANGE_TSAN)
  target_link_libraries(season_sim PRIVATE tsan_suppressions)
endif()

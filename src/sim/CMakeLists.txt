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
  shadow_book.cpp)
target_include_directories(sim_core PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(sim_core PUBLIC custody)
target_link_libraries(sim_core PRIVATE exchange_warnings)
target_compile_features(sim_core PUBLIC cxx_std_20)

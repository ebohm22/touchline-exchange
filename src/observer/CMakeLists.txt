# The observer layer, split the same way as the other server-side targets:
#
# observer_core -- the season recording (the unified event log), its JSONL
# codec, and the pure projections every dashboard panel derives from. Pure
# computation over custody/engine value types + nlohmann-json for the codec:
# NO Asio, NO Boost, NO networking -- so its unit tests join the fast
# dependency-light `unit_tests` executable. The Beast WebSocket feed that
# serves this log lives in `server_observer` (src/server), mirroring the
# sim_core / sim_runner split.
add_library(observer_core
  season_event.cpp
  season_event_codec.cpp
  season_recording.cpp
  projections.cpp
  season_metrics.cpp)
target_include_directories(observer_core PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(observer_core PUBLIC custody nlohmann_json::nlohmann_json)
target_link_libraries(observer_core PRIVATE exchange_warnings)
target_compile_features(observer_core PUBLIC cxx_std_20)

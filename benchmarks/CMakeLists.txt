# Performance targets. Built only under EXCHANGE_BUILD_BENCHMARKS (see the
# `bench` preset), always with optimization -- benchmarking a Debug/sanitizer
# build produces meaningless numbers.

set(BENCH_SESSION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/data/session.orders")

# Microbenchmark A: the pure matching engine, via Google Benchmark.
add_executable(microbench microbench.cpp)
target_link_libraries(microbench PRIVATE matching_engine benchmark::benchmark)
target_include_directories(microbench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(microbench PRIVATE BENCH_SESSION_FILE="${BENCH_SESSION_FILE}")
target_compile_options(microbench PRIVATE -Wall -Wextra)

# Records the deterministic replay session to a file.
add_executable(record_session record_session.cpp)
target_link_libraries(record_session PRIVATE matching_engine)
target_include_directories(record_session PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(record_session PRIVATE -Wall -Wextra)

# A framework-free replay loop, for a sampling profiler to attach to.
add_executable(replay_driver replay_driver.cpp)
target_link_libraries(replay_driver PRIVATE matching_engine)
target_include_directories(replay_driver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(replay_driver PRIVATE BENCH_SESSION_FILE="${BENCH_SESSION_FILE}")
target_compile_options(replay_driver PRIVATE -Wall -Wextra)

# End-to-end load client B: needs a TCP client (standalone Asio, available when
# the server targets are built).
if(TARGET asio::asio)
  add_executable(load_client load_client.cpp)
  target_link_libraries(load_client PRIVATE matching_engine asio::asio)
  target_include_directories(load_client PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_definitions(load_client PRIVATE BENCH_SESSION_FILE="${BENCH_SESSION_FILE}")
  target_compile_options(load_client PRIVATE -Wall -Wextra)
endif()

cmake_minimum_required(VERSION 3.20)

project(my_exchange
  VERSION 0.1.0
  DESCRIPTION "A from-scratch exchange: matching engine core plus a networked order-entry service"
  LANGUAGES CXX)

# --- Language standard -------------------------------------------------------
# C++20: available everywhere in 2026, and gives us defaulted comparisons and
# cleaner structured bindings in the book/match code.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile_commands.json for editor/tooling (clangd etc.).
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Default to Debug for single-config generators so tests run with assertions on.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# --- Options -----------------------------------------------------------------
option(EXCHANGE_WERROR   "Treat warnings as errors for the engine target" ON)
option(EXCHANGE_SANITIZE "Enable Address + Undefined-Behaviour sanitizers" OFF)
option(EXCHANGE_TSAN     "Enable ThreadSanitizer (mutually exclusive with EXCHANGE_SANITIZE)" OFF)
option(EXCHANGE_BUILD_TESTS  "Build the Catch2 test suite" ON)
option(EXCHANGE_BUILD_SERVER "Build the networked server targets (needs Asio + nlohmann/json)" ON)
option(EXCHANGE_BUILD_BENCHMARKS "Build the Google Benchmark performance targets" OFF)

if(EXCHANGE_SANITIZE AND EXCHANGE_TSAN)
  message(FATAL_ERROR "EXCHANGE_SANITIZE (ASan/UBSan) and EXCHANGE_TSAN cannot both be ON: "
                       "ASan/UBSan and ThreadSanitizer instrumentation cannot be linked together.")
endif()

# Sanitizers are applied globally so every TU + the link line is instrumented.
# This is deliberately cheap to turn on: the matching engine's most likely bug
# class is iterator/reference invalidation, exactly what ASan/UBSan catch.
if(EXCHANGE_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

# The server introduces real shared-memory concurrency (per-symbol actor
# threads). ASan/UBSan do not catch data races -- only ThreadSanitizer does,
# and it must run alone (see the FATAL_ERROR guard above).
if(EXCHANGE_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
endif()

# Strict warnings, applied to our own targets only (never to fetched deps).
add_library(exchange_warnings INTERFACE)
target_compile_options(exchange_warnings INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
if(EXCHANGE_WERROR)
  target_compile_options(exchange_warnings INTERFACE -Werror)
endif()

# --- The engine library ------------------------------------------------------
add_library(matching_engine
  src/matching_engine.cpp)
target_include_directories(matching_engine PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(matching_engine PUBLIC cxx_std_20)
target_link_libraries(matching_engine PRIVATE exchange_warnings)

# --- Server (Asio + JSON), split from the dependency-free core --------------
# `server_core` (actor/queue/routing plumbing) depends on nothing but
# `matching_engine` + threads, so unit tests that exercise it stay fast and
# dependency-light. `server_net` (wire protocol + Asio networking) is the only
# place Asio/nlohmann-json headers are visible.
if(EXCHANGE_BUILD_SERVER)
  include(FetchContent)

  find_package(Threads REQUIRED)

  # Standalone Asio (NOT Boost.Asio): header-only, no Boost dependency. Older
  # tags ship no CMake config, so we hand-roll the INTERFACE target.
  FetchContent_Declare(
    asio
    GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
    GIT_TAG        asio-1-30-2
    GIT_SHALLOW    TRUE
  )
  FetchContent_MakeAvailable(asio)
  add_library(asio_standalone INTERFACE)
  target_include_directories(asio_standalone SYSTEM INTERFACE ${asio_SOURCE_DIR}/asio/include)
  target_compile_definitions(asio_standalone INTERFACE ASIO_STANDALONE ASIO_NO_DEPRECATED)
  target_link_libraries(asio_standalone INTERFACE Threads::Threads)
  add_library(asio::asio ALIAS asio_standalone)

  FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.11.3
    GIT_SHALLOW    TRUE
  )
  set(JSON_BuildTests OFF CACHE INTERNAL "")
  FetchContent_MakeAvailable(nlohmann_json)

  # Argon2 (reference implementation, pinned): password hashing for the
  # Phase 13 auth layer -- the phase's single new dependency, a local library
  # not a service. The repo ships no CMakeLists, so MakeAvailable only
  # populates the sources and we define the static target ourselves. C code,
  # so the C toolchain is enabled here (the rest of the build stays CXX).
  enable_language(C)
  FetchContent_Declare(
    argon2
    GIT_REPOSITORY https://github.com/P-H-C/phc-winner-argon2.git
    GIT_TAG        20190702
    GIT_SHALLOW    TRUE
  )
  FetchContent_MakeAvailable(argon2)
  add_library(argon2_ref STATIC
    ${argon2_SOURCE_DIR}/src/argon2.c
    ${argon2_SOURCE_DIR}/src/core.c
    ${argon2_SOURCE_DIR}/src/blake2/blake2b.c
    ${argon2_SOURCE_DIR}/src/thread.c
    ${argon2_SOURCE_DIR}/src/encoding.c
    ${argon2_SOURCE_DIR}/src/ref.c)
  target_include_directories(argon2_ref SYSTEM PUBLIC ${argon2_SOURCE_DIR}/include)
  target_compile_options(argon2_ref PRIVATE -w)  # vendored C, not held to our -Werror
  target_link_libraries(argon2_ref PUBLIC Threads::Threads)

  # Boost (system-installed, e.g. `brew install boost`) is used ONLY by the
  # market-data path (server_marketdata), for Beast's WebSocket support.
  # Order entry keeps running on standalone Asio, untouched -- these are two
  # separate io_context stacks that never share a type, by design.
  find_package(Boost CONFIG REQUIRED)

  # SQLite3 (system-installed / SDK) backs the Phase 6 custody layer's durable
  # store. Used only by `custody`; the engine and networking targets never see it.
  find_package(SQLite3 REQUIRED)

  # auth_core: the Phase 13 self-hosted auth layer (register/login/session).
  # Pure (no Asio/Boost/custody) so its tests join unit_tests.
  add_subdirectory(src/auth)

  # custody: the Phase 6 application layer (accounts/ledger/dividends/listing).
  # Built before src/server because the order-entry gateway links it.
  add_subdirectory(src/custody)

  # observer_core: the season recording + projections (custody types +
  # JSON only, no networking). Built before src/server because the observer
  # WebSocket feed (server_observer) serves it.
  add_subdirectory(src/observer)

  add_subdirectory(src/server)

  # The Phase 6 application composition layer (house/season/scheduler/wiring),
  # built on top of the full server stack.
  add_subdirectory(src/app)

  # The Phase 7 season simulator (synthetic world + broker bots + harness),
  # a well-behaved client of everything above.
  add_subdirectory(src/sim)

  add_executable(exchange_server_main src/server_main.cpp)
  target_link_libraries(exchange_server_main PRIVATE server_app)
  target_link_libraries(exchange_server_main PRIVATE exchange_warnings)
  if(EXCHANGE_TSAN)
    target_link_libraries(exchange_server_main PRIVATE tsan_suppressions)
  endif()
endif()

# --- Tests -------------------------------------------------------------------
if(EXCHANGE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

# --- Benchmarks --------------------------------------------------------------
# Off by default and never part of the test build: benchmarking a Debug/ASan
# binary produces meaningless numbers, so these are meant to be configured in a
# dedicated optimized preset (see the `bench` preset). Google Benchmark is
# fetched only when this is on.
if(EXCHANGE_BUILD_BENCHMARKS)
  include(FetchContent)
  FetchContent_Declare(
    benchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG        v1.9.1
    GIT_SHALLOW    TRUE
  )
  set(BENCHMARK_ENABLE_TESTING     OFF CACHE INTERNAL "")
  set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE INTERNAL "")
  set(BENCHMARK_ENABLE_INSTALL     OFF CACHE INTERNAL "")
  set(BENCHMARK_ENABLE_WERROR      OFF CACHE INTERNAL "")
  FetchContent_MakeAvailable(benchmark)
  add_subdirectory(benchmarks)
endif()

cmake_minimum_required(VERSION 3.20)

project(my_exchange
  VERSION 0.1.0
  DESCRIPTION "Phase 1 core matching engine (single-threaded, in-memory, single-symbol)"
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
option(EXCHANGE_BUILD_TESTS "Build the Catch2 test suite" ON)

# Sanitizers are applied globally so every TU + the link line is instrumented.
# This is deliberately cheap to turn on: the matching engine's most likely bug
# class is iterator/reference invalidation, exactly what ASan/UBSan catch.
if(EXCHANGE_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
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

# --- Tests -------------------------------------------------------------------
if(EXCHANGE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

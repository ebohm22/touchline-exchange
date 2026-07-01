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
  test_matching_engine.cpp)

target_link_libraries(unit_tests PRIVATE
  matching_engine
  Catch2::Catch2WithMain)

# Slightly relaxed warnings for tests: Catch2 macros can trip -Wconversion in a
# way that is not our bug. The engine target keeps the strict set.
target_compile_options(unit_tests PRIVATE -Wall -Wextra)

# Register each TEST_CASE with CTest so `ctest` reports them individually.
list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
include(Catch)
catch_discover_tests(unit_tests)

# auth_core -- Phase 13's bare-minimum self-hosted auth: Argon2id password
# hashing + in-memory session tokens. No Asio, no Boost, no custody -- pure
# enough for the dependency-light unit_tests executable. The only target that
# sees the vendored argon2 headers.
add_library(auth_core
  auth_service.cpp)
target_include_directories(auth_core PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(auth_core PUBLIC argon2_ref)
target_link_libraries(auth_core PRIVATE exchange_warnings)
target_compile_features(auth_core PUBLIC cxx_std_20)

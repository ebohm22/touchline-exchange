# custody: the Phase 6 application layer's clearing/custody function -- broker
# accounts, share custody, dividends, listing math, and durable persistence.
# Deliberately dependency-light: matching_engine (types only) + nlohmann_json
# (config) + SQLite3 (persistence) + threads. NO Asio, NO Boost -- so its rich
# unit tests join the fast dependency-light `unit_tests` executable, and it sits
# beside the sink (a client of the exchange), never inside the order flow.
add_library(custody
  custody_ledger.cpp
  account_registry.cpp
  listing_book.cpp
  dividend_engine.cpp
  margin_engine.cpp
  liquidation_executor.cpp
  config_loader.cpp
  sqlite_store.cpp)
target_include_directories(custody PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(custody PUBLIC
  matching_engine
  nlohmann_json::nlohmann_json
  SQLite3::SQLite3
  Threads::Threads)
target_link_libraries(custody PRIVATE exchange_warnings)
target_compile_features(custody PUBLIC cxx_std_20)

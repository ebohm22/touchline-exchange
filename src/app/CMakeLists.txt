# server_app: the Phase 6 application composition layer -- the in-process house
# client, the season controller, the gameweek scheduler, and the wiring
# that assembles the ledger/registry/house/scheduler into the running server. It
# sits at the very top: it links the whole server stack (server_net, which pulls
# in the WebSocket targets) plus custody.
add_library(server_app
  house_client.cpp
  scheduler.cpp
  season_controller.cpp
  application.cpp)
target_include_directories(server_app PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(server_app PUBLIC server_net custody)
target_link_libraries(server_app PRIVATE exchange_warnings)
target_compile_features(server_app PUBLIC cxx_std_20)

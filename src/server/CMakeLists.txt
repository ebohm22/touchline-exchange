# server_core: actor/queue/routing plumbing. Depends only on matching_engine +
# threads -- no Asio, no JSON.
add_library(server_core
  symbol_engine_actor.cpp
  order_router.cpp)
target_include_directories(server_core PUBLIC
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(server_core PUBLIC matching_engine Threads::Threads)
target_link_libraries(server_core PRIVATE exchange_warnings)
target_compile_features(server_core PUBLIC cxx_std_20)

# server_protocol: the order-entry wire format (new_order/cancel in,
# ack/fill/reject out). JSON-only -- no Asio and no Beast -- so it can be the
# single validation authority shared by BOTH transports: the plain-TCP
# order-entry path (server_net) and the browser-facing WebSocket gateway
# (server_orderentry). Extracted from server_net precisely so the gateway can
# reuse it without dragging Asio into the Beast target or duplicating order
# validation.
add_library(server_protocol
  protocol/protocol_codec.cpp)
target_link_libraries(server_protocol PUBLIC matching_engine nlohmann_json::nlohmann_json)
target_link_libraries(server_protocol PRIVATE exchange_warnings)

# server_net: the plain-TCP order-entry service (standalone Asio). The only
# place standalone-Asio headers are visible; deliberately never sees a Boost
# header (Boost lives only in the two WebSocket targets below).
add_library(server_net
  symbol_registry.cpp
  connection_handler.cpp
  exchange_server.cpp)
target_link_libraries(server_net PUBLIC server_core server_protocol asio::asio nlohmann_json::nlohmann_json)
target_link_libraries(server_net PRIVATE exchange_warnings)

# A static-library .o is only pulled into the final link if it resolves some
# other undefined reference -- __tsan_default_suppressions is discovered by
# the TSan runtime itself, not called from our code, so it must be linked
# directly into each executable (not buried inside libserver_net.a) or the
# linker drops it.
if(EXCHANGE_TSAN)
  add_library(tsan_suppressions OBJECT tsan_suppressions.cpp)
  target_link_libraries(tsan_suppressions PRIVATE exchange_warnings)
endif()

# server_marketdata: WebSocket market-data fan-out (Boost.Beast + Boost.Asio).
# Kept as its own target so order-entry code (server_net, standalone Asio)
# never sees a Boost header -- the two I/O stacks coexist but stay isolated.
add_library(server_marketdata
  marketdata/market_data_codec.cpp
  marketdata/market_data_connection.cpp
  marketdata/market_data_server.cpp)
target_link_libraries(server_marketdata PUBLIC server_core Boost::headers nlohmann_json::nlohmann_json)
target_link_libraries(server_marketdata PRIVATE exchange_warnings)

# server_orderentry: the browser-facing order-entry WebSocket gateway
# (Boost.Beast + Boost.Asio). A third, deliberately separate io_context stack --
# it shares only the OrderRouter + OutboundSink instances with the TCP
# order-entry path, and reuses server_protocol for validation. Like
# server_marketdata, it keeps Boost out of server_net.
add_library(server_orderentry
  orderentry/gateway_codec.cpp
  orderentry/order_entry_connection.cpp
  orderentry/order_entry_server.cpp)
# Links `custody` (Phase 6): the gateway is the session->account delivery point,
# so it attributes fills into the CustodyLedger and reads it for the short-sell
# precheck / portfolio. This is the one new dependency edge onto an existing net
# target, and it is one-directional (gateway -> custody, never the reverse).
target_link_libraries(server_orderentry PUBLIC server_core server_protocol custody Boost::headers nlohmann_json::nlohmann_json)
target_link_libraries(server_orderentry PRIVATE exchange_warnings)

# server_observer: the read-only spectator feed (Boost.Beast + Boost.Asio). A
# FOURTH deliberately separate io_context stack. Unlike every other server
# target it touches no router, no sink and no ledger -- its only collaborator
# is the observer_core SeasonRecording it streams, which is what makes the
# feed read-only by construction. Deliberately NOT composed into
# server_net/ExchangeServer: the elevated-access observer endpoint exists only
# where a simulation (or a test) explicitly wires it up.
add_library(server_observer
  observer/observer_connection.cpp
  observer/observer_server.cpp)
target_link_libraries(server_observer PUBLIC observer_core Boost::headers nlohmann_json::nlohmann_json)
target_link_libraries(server_observer PRIVATE exchange_warnings)

# ExchangeServer composes all three stacks (TCP order entry + WS market data +
# WS order-entry gateway), so it's the one place that links them together.
target_link_libraries(server_net PUBLIC server_marketdata server_orderentry)

# server_web: the Phase 13 HTTP front door (Boost.Beast) -- static files for
# the human web app + the JSON play API. A FIFTH deliberately separate
# io_context stack. Pure transport: its only collaborator is the abstract
# PlayApi seam (implemented by the play service over in sim), so it depends on
# no router, sink, ledger, or sim code, and is never composed into
# ExchangeServer.
add_library(server_web
  web/http_server.cpp)
target_include_directories(server_web PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(server_web PUBLIC Boost::headers nlohmann_json::nlohmann_json Threads::Threads)
target_link_libraries(server_web PRIVATE exchange_warnings)

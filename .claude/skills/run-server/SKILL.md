---
name: run-server
description: Build and launch the Phase 2 exchange_server_main process, then drive it by hand over a raw TCP connection to verify the wire protocol and lifecycle logging. Use for manual, interactive verification of networking/protocol changes — not for the automated Catch2 suite (see run-tests).
---

# Run and manually verify the exchange server

This is for real-process, real-socket verification: does the standalone
server actually accept connections, speak the newline-delimited JSON
protocol correctly, and shut down cleanly? The automated suite
(`server_tests`, especially `test_integration_multi_client.cpp`) is the
source of truth for correctness — use this skill to eyeball behavior a test
doesn't already assert, or to sanity-check a change before writing a test for
it.

## 1. Build

```sh
export PATH="/opt/homebrew/bin:$PATH"
cmake --preset debug
cmake --build --preset debug
```

The binary is `build/debug/exchange_server_main`.

## 2. Start it

```sh
./build/debug/exchange_server_main config/symbols.json 9000 &
```

Args are `[symbol_registry_path] [port]`, both optional
(defaults: `config/symbols.json`, port `9000`). It logs a startup line and
then a per-order lifecycle line (`received`/`routed`/`acked`/`rejected`/`filled`)
to stderr as traffic arrives (build plan 4.2).

## 3. Send a raw protocol line

`nc`'s read timing is unreliable for this (it can exit before printing the
reply) — prefer a short Python one-liner, which reads back the response
directly:

```sh
python3 - <<'EOF'
import socket
s = socket.create_connection(("127.0.0.1", 9000), timeout=3)
s.sendall(b'{"type":"new_order","symbol":"ALPHA","side":"buy","price":10000,"qty":5,"order_type":"limit"}\n')
print(s.recv(4096))
EOF
```

Expect back `{"order_id":1,"type":"ack"}\n`. Try a crossing pair (submit a
resting sell at the same price on a second connection, then submit a buy) to
see a `fill` line; try malformed JSON to see a `reject` line and confirm the
connection stays open for a follow-up valid message.

## 4. Shut it down cleanly

```sh
kill -INT %1   # or: kill -INT <pid>
```

Confirm the stderr log shows `exchange_server_main: shut down cleanly` and
the process actually exits (`jobs` / `ps` no longer lists it) — a hang here
means the shutdown sequencing (build plan 3.8) regressed. If it does hang,
this is exactly the class of bug the `tsan` preset and
`test_integration_multi_client.cpp`'s teardown are meant to catch — reproduce
under the debugger (`lldb -p <pid>` then `thread backtrace all`) rather than
guessing.

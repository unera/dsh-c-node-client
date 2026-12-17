# c-dshnc

The node side of [dsh-nodes](https://github.com/unera/dsh-nodes), in C. It
connects a machine to a DSH server, takes commands over HTTP, keeps a WebSocket
for signals and reports results back.

The protocol is the one documented in `dsh-nodes/spec/CLIENT-LOOP.md`:

- `PUT /v1/announce` — declare what the node can do and its two generations
  (`epoch` of the server, `client_epoch` of this connection);
- `wss://…/v1/ws` — signals only: the server pushes `state` when there is work,
  the client sends `state` ("I am waiting, I know up to N") and `ping`;
- `GET /v1/commands` — the work itself, until the answer is empty;
- `POST /v1/commands/<seq>/result` — the outcome.

`max_commandno` is adopted from the server (both from the fetch answer and from
a `state` frame), never recomputed by the client.

## State

Only the local control API exists so far: an HTTP server on a unix socket (or
loopback TCP where unix sockets are not available) serving

- `GET /api/status` — the process and protocol state;
- `POST /rpc` — `{"id":1,"method":"status.get","params":{}}`, the same table the
  local GUI uses.

Test-only methods (`test.*`) are always compiled in and are enabled at runtime by
`--test-api` or `CDSHNC_TEST_API=1`; without the flag they answer
`unknown_method` and are hidden from `rpc.list`.

The remote protocol loop is next.

## Build

```sh
cmake -B build
cmake --build build
```

The only dependency is libuv. Later the build adds a minimal static libcurl for
HTTP and WebSocket.

## Test

```sh
ctest --test-dir build --output-on-failure
```

Tests are Node scripts (`node --test`): they act as the remote server with
ready-made HTTP and WebSocket libraries and talk to the client through its own
unix socket, so they check the client as a whole, not its internals.

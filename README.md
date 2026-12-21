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

## What works

- the remote loop: `announce`, WebSocket signals, fetching commands, executing
  `shell.exec`, reporting results, the application-level ping with the growing
  delay, epoch/client-epoch resets on 409/4409/4001;
- `max_commandno` is adopted from the server (fetch answer and `state` frame),
  never recomputed from what arrived;
- `client_epoch` is kept in `<home>/c-dshnc.state.json`, so a restart of the
  client does not bring a stale connection counter to the server;
- `shell.exec`: stdout/stderr clipped at 48 KiB with a marker showing the real
  size, stderr marked `[stderr] `, `stdin` fed to the command, `#INTERNAL.CANCEL`
  kills the running process group, `#INTERNAL.FLUSH` is a real barrier,
  `#INTERNAL.APPROVE` runs the local approver tool from `ask.local`; sandbox
  `ro`/`rw` runs under `bwrap` (the same profile as the JS client: host
  read-only, no network, `rw` binds the allowed roots and `/tmp`), `full` runs
  as is, and the result report says which mode was enforced; the mode the server
  asked for is kept only when `approved` is present — the approval id the
  server sets as a string, like `Boolean(command.approved)` in the JS client;
- `session`: `chdir`, `mkdir`, `cwd`, `id`, `version`, `ping` (rules `flushAround`
  for chdir and `timing` for ping in announce's `applyRules`); session directories
  are kept in `<home>/c-dshnc.sessions`;
- `files`: `read`, `write`, `edit`, `list`, `stat`, `mkdir` inside the allowed
  roots; atomic writes, `ifVersion` staleness check, `ambiguous_edit`;
- `job`: `start`, `output` (one ring per job for both streams, absolute offsets),
  `kill`, `list`; `MAX_JOBS=8`, ring 128 KiB each, allocated once at start;
- `files`: `copyFromDevice` (streams the file as `POST /v1/upload-file?seq=…`,
  `x-mode` from the file) and `copyToDevice` (streams the answer into `<path>.inprogress`,
  checks `x-sha256`, renames atomically); SHA-256 is computed while streaming;
- `shell.pipeFromDevice` / `shell.pipeToDevice`: live streams — the child's stdout
  feeds the chunked upload through a 64 KiB ring (no temporary file, libcurl is
  paused when the ring is empty or full), the response body is written into the
  child's stdin from the same kind of ring; the verdict mirrors the JS client
  (`timeout`, `killed_by_signal`, `exit_nonzero`, `stoppedBySink` for an empty
  stream), `pendingPath` names the host's `.inprogress` file; the stderr tail is
  4 KiB;
- every announced api carries the client's own version `c-dshnc-<version>`, so
  the server never merges it with the JS client's contract;
- every result carries `now` (node clock) for the `timing` rule;
- parallel commands: `maxConcurrent` slots (default 5), each with its own arena
  (`arenaBytes`, default 1 MiB); a command and its result are built from that
  arena, reset when the slot is free again; a result that does not fit is
  answered `internal` "arena exhausted" from static memory;
- the local control API: an HTTP server on a unix socket (or loopback TCP where
  unix sockets are not available) with a fixed pool of connection slots
  (`controlSlots`, default 5, the rest of the pool waits) serving

- `GET /api/status` — the process and protocol state (including log fields);
- `POST /rpc` — `{"id":1,"method":"status.get","params":{}}`, the same table the
  local GUI uses: `status.get`, `ping`, `rpc.list`, `restart`, `log.rotate`, `event.send`
  (`POST /v1/events` with the params object as the event), `naming.get`
  (`GET /v1/naming`), `naming.set` (`PUT /v1/naming` with params `{name?, aliases?}`).

Not yet: portability (macOS/Windows, static build) and the local GUI itself
(later).

Test-only methods (`test.*`) are always compiled in and are enabled at runtime by
`--test-api` or `CDSHNC_TEST_API=1`; without the flag they answer
`unknown_method` and are hidden from `rpc.list`: `test.echo`, `test.setstate`,
`test.memdump`.

`/api/status` carries a `mem` block — live blocks and bytes of the client's own
allocations, their peak, allocation and free counters (`src/mem.c`).


## Config

The same `~/.dshnc/config.yaml` (or `-c <file>`) and `credentials.yaml` as the JS
client; `DSHNC_HOME` moves the directory. Keys the C client reads so far:
`server`, `name`, `workdir`, `roots`, `max`, `base`, `approver`,
`maxConcurrent`, `pingInterval`, `maxPingIntervalFactor`, plus the new

- `arenaFile` — a path to one file that backs all large pools (per-slot arenas,
  scratch, connection arenas, job rings, transport buffers) through a single
  `MAP_SHARED` mapping: under memory pressure the kernel can write the dirty
  pages back and drop them — for hosts without swap. On POSIX the file is
  unlinked right after `mmap`; without the key everything stays in plain
  memory;
- `control` — where the local control API listens: `unix:/path` or
  `tcp:127.0.0.1:PORT`; the default is `unix:$XDG_RUNTIME_DIR/c-dshnc.sock`
  (on Windows `tcp:127.0.0.1:0`; the actual listener address is written to
  `<home>/c-dshnc.control` so the GUI and the tests can find it);
- `logFile` — also write the log to a file (append); on Windows the default is
  `<home>\c-dshnc.log`, elsewhere empty means stderr/journal only;
- `logLevel` — `debug|info|warn|error` (CLI `--log-level` and `CDSHNC_LOG`
  override it); `logMaxBytes` — rotate the file above this size (default
  1 MiB, 0 — never); `logKeep` — rotated files to keep, `file.1 .. file.N`
  (default 3). The control API has `log.rotate` for rotating on demand;
  `--log-file`, `--log-level`, `--log-max-bytes`, `--log-keep` override the
  config for one run;
- `signals` — how long a drain may take:
  `signals: { int: { timeout: 5.0 }, term: { timeout: 0.2 } }`; a `timeout` of
  0 or less waits without a limit;
- `ask.local.enabled` / `ask.local.tool.command` — the local approval tool for
  `#INTERNAL.APPROVE` (the question text goes into `%s` in the template or to
  stdin when there is no `%s`; JSON payload and `DSHNC_APPROVAL_*` env describe
  the question); `approvalTtlSeconds` bounds the dialogue (default 86400);
- `controlToken` — bearer token the control API requires (also
  `CDSHNC_CTL_TOKEN` or `--token`), for the loopback case where unix socket
  permissions do not exist.

A unix socket is created with mode 0600.

## Signals

- **SIGINT** — stop taking new commands, wait for the running ones to finish
  (at most `signals.int.timeout`, 5 s by default), exit.
- **SIGTERM** — the same with `signals.term.timeout` (0.2 s by default).
- **SIGHUP** — stop taking new commands, wait for the running ones without a
  timeout, then `exec` itself (same PID, fresh process image; Unix only).
- **`restart` method of the control API** (`POST /rpc` with
  `{"method":"restart"}`) — the same drain-then-restart on every platform: on
  Unix it re-execs (same PID), on Windows it spawns itself detached and exits.
  This is the way for a GUI: put a new config in place, call `restart`.
  A SIGINT/SIGTERM that arrives during a restart drain turns it into a stop:
  the client waits for the commands and exits instead of exec'ing.

While draining the client does not ask for commands and does not send `state`
("I am waiting" would be a lie); it still answers the control API.

## Command line

`--listen <spec>`, `--config/-c <file>`, `--token <token>`, `--test-api`,
`--version`, `--help`; parsing by the vendored `optparse.h` (public domain).

## Other commands

- `c-dshnc connect <pair-link|server-url> [--name <name>]` — pairing by code or
  enrollment (waits for approval in the admin panel); writes `server`, `id`,
  `name` into `config.yaml` and the token into `credentials.yaml`.

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/unera/dsh-c-node-client/master/install.sh | bash -
```

Downloads the latest release binary for the current platform into `~/.local/bin`.
On Windows the release also has `c-dshnc-setup-x64.exe` (NSIS installer, per-user,
installs `c-dshnc.exe` and `c-dshnc-gui.exe` into `%LOCALAPPDATA%\Programs\dshnc`
and adds the directory to the user PATH).

## Build

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Linux needs libuv, libyaml and libcurl (8.11+ for `curl_ws_*`): `libuv1-dev
libyaml-dev libcurl4-openssl-dev`. macOS: `brew install libuv libyaml curl
pkg-config`. Windows: `vcpkg install --triplet x64-windows-static` and configure
with the vcpkg toolchain (see `.github/workflows/ci.yml`).

CI builds Linux, macOS and Windows binaries (including the FLTK GUI on Windows
from MSYS2, with the needed DLLs bundled next to it) and uploads them as workflow
artifacts (c-dshnc-linux-x64, c-dshnc-macos-arm64, c-dshnc-windows-x64, plus
`c-dshnc-setup-x64.exe` built with NSIS); a tag `v*` publishes them as GitHub release assets
(https://github.com/unera/dsh-c-node-client/releases). The Windows build is a
static MinGW one (a single exe, only system DLLs); it runs commands through
PowerShell, has no sandbox (only mode `full`), and its control API defaults to
loopback TCP. macOS has no sandbox without `bwrap` (mode `full` works).

Dependencies: libuv, libyaml (`yaml.h`) and libcurl (8.11+ for `curl_ws_*`).

## Test

```sh
npm install                      # only for the tests: the `ws` package
ctest --test-dir build --output-on-failure
# or directly:
CDSHNC_BIN=build/c-dshnc node --test tests/
```

Tests are Node scripts (`node --test`): they act as the remote server with
ready-made HTTP and WebSocket libraries and talk to the client through its own
unix socket, so they check the client as a whole, not its internals.

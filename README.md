# amux

An agent multiplexer: run many coding agents (Claude Code, Codex, Gemini CLI and others) side by side, keep them alive across restarts, and see at a glance which ones need you.

The design lives in the Google Doc "amux: Agent Multiplexer - Design Document". This repository is at **milestone M0 (spike)**.

## What works in M0

- **One static-capable binary** with three roles: the CLI, the daemon (`amux daemon run`), and the per-agent shim (`amux shim`).
- **Agents survive daemon crashes and restarts (ADR-3).** Each agent runs under a small shim process that owns its PTY or stdio pipes and buffers output the daemon has not yet saved. A restarted daemon reconnects and replays from the last saved byte.
- **ACP sessions (ADR-5).** amux acts as the Agent Client Protocol client: `initialize`, `session/new`, `session/prompt`, streaming `session/update`, and `session/request_permission`.
- **Approval flow that survives restarts.** Permission requests are written to SQLite before the shim is acknowledged, so a request still waiting for an answer can be answered after a daemon restart, under its original JSON-RPC id.
- **Raw terminal sessions** with a libvterm emulator in the daemon (ADR-4). `amux attach` repaints from the emulator, forwards keystrokes and window size, and detaches with Ctrl+].
- **SQLite store (ADR-7)** in WAL mode, plus append-only scrollback files.

## Build

Requires CMake 3.25+, Ninja, and Clang 17+ (GCC 13 also works).

With vcpkg (what CI uses):

```bash
export VCPKG_ROOT=/path/to/vcpkg
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

With distribution packages (Ubuntu 24.04: `libasio-dev nlohmann-json3-dev libspdlog-dev libsqlitecpp-dev libcli11-dev libgtest-dev`):

```bash
cmake --preset system-debug
cmake --build --preset system-debug
ctest --preset system-debug
```

Other presets: `release` (warnings are errors), `asan-ubsan`, `tsan`, `fuzz` (libFuzzer targets in `fuzz/`), and `static-musl` (run inside Alpine; see `.github/workflows/ci.yml`). Each vcpkg preset has a `system-*` twin.

## Use

```bash
amux new "fix the flaky test"              # Claude Code over ACP in the current directory
amux new --raw -- htop                      # any program in raw terminal mode
amux new "hello" -- ./my-acp-agent --acp    # any ACP agent
amux ls                                     # sessions and their states
amux inbox                                  # permission requests waiting for you
amux approve 3                              # or: amux approve 3 --always / amux deny 3
amux attach <id>                            # ACP: transcript and prompt line; raw: the terminal
amux send <id> "now run the linter"
amux logs <id>                              # transcript (ACP) or screen text (raw)
amux wait <id> --state idle
amux kill <id>
amux daemon status | restart | stop         # agents keep running through restart and stop
```

`--agent claude` (the default) runs `npx -y @agentclientprotocol/claude-agent-acp`. `--agent gemini` runs `gemini --experimental-acp`. Agents get the environment of the `amux new` command that started them.

Files: `$XDG_RUNTIME_DIR/amux/` (sockets) and `$XDG_STATE_HOME/amux/` (`amux.db`, `scrollback/`, `daemon.log`).

## Layout

```
src/proto     wire framing shared by shim, daemon and clients
src/shim      the shim: poll loop, output ring, no exceptions, no Asio
src/host      launching shims
src/daemon    daemon: agent hosting, ACP client, JSON-RPC server
src/acp       ACP message helpers (pure, fuzzed)
src/term      libvterm wrapper
src/store     SQLite schema and queries
src/cli       CLI and the blocking client
third_party/libvterm  libvterm 0.3.3 with one patch (see its CMakeLists.txt)
tests         unit tests, fake ACP agent, restart-survival integration test
fuzz          libFuzzer targets and seed corpora
```

## Known gaps (planned for M1 and later)

- No TUI yet: `amux` with no arguments prints the session list and inbox.
- The daemon runs on one Asio thread; per-agent strands and a thread pool come with M1.
- Daemon auto-start uses a double fork. `systemd-run --user` delegation (ADR-13) comes in M1, with shims in their own scope so stopping the unit does not kill agents.
- No worktrees, topics, revive, or MCP server yet.
- Raw-mode attach repaints the screen from the emulator. Terminal modes such as mouse reporting and bracketed paste are not yet forwarded to the client terminal.
- An agent that exits while the daemon is down is recorded when the daemon restarts. If the daemon never restarts, its shim exits after the 24-hour orphan timeout.
- The protocol types are written by hand; JSON Schema code generation arrives in M1 (ADR-8).

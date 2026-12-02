# amux

An agent multiplexer: run many coding agents (Claude Code, Codex, Gemini CLI and others) side by side, keep them alive across restarts, and see at a glance which ones need you.

The design lives in the Google Doc "amux: Agent Multiplexer - Design Document". This repository is a **first usable proof of concept**: milestone M0 plus the core of M1.

## What works

- **A keyboard-driven TUI** (`amux`): topics on the left, an Attention Inbox of approvals and finished turns, and every session with its state, mode, model and latest activity. Approve from the inbox without opening the session.
- **ACP sessions (ADR-5).** amux is the Agent Client Protocol client: prompts, streamed output, tool calls, plans and permission requests. A session view shows the transcript with a prompt composer.
- **Selectors (ADR-16).** The launcher picks the agent, ACP or raw mode, permission mode, model, topic, folder and first prompt. Mode and model can be changed live; the lists come from what the agent advertises.
- **Topics, history and revive (ADR-14).** Sessions are grouped by topic. `/` searches every session's title and transcript, including ended ones. Reviving an ended session uses the agent's own `session/load` when it supports it, and otherwise starts a fresh agent session in the same amux session.
- **Agents survive daemon crashes and restarts (ADR-3).** Each agent runs under a small shim that owns its PTY or stdio pipes and buffers unsaved output; a restarted daemon replays from the last saved byte. Approvals still waiting for an answer survive too.
- **Raw terminal sessions** for any program, rendered by a libvterm emulator in the daemon (ADR-4). Opening one attaches the terminal; Ctrl+] detaches.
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

With distribution packages (Ubuntu 24.04: `libasio-dev nlohmann-json3-dev libspdlog-dev libsqlitecpp-dev libcli11-dev libgtest-dev`; FTXUI is fetched with git at configure time unless `CMAKE_PREFIX_PATH` finds it; the TUI test needs `python3-pyte`):

```bash
cmake --preset system-debug
cmake --build --preset system-debug
ctest --preset system-debug
```

Other presets: `release` (warnings are errors), `asan-ubsan`, `tsan`, `fuzz` (libFuzzer targets in `fuzz/`), and `static-musl` (run inside Alpine; see `.github/workflows/ci.yml`). Each vcpkg preset has a `system-*` twin.

## Use

Run `amux` for the TUI. It starts the daemon if needed; quitting leaves agents running.

| Key | Action |
|---|---|
| `n` / `Ctrl+N` | New session (launcher) |
| `Enter` | Open the selected session (raw sessions attach; `Ctrl+]` detaches) |
| `y` `a` `d` | Allow, always allow, or deny the selected approval |
| `Alt+Shift+Down` / `]` | Next item that needs you (`Alt+Shift+Up` / `[` previous) |
| `Ctrl+K` | Jump to any session |
| `/` | Search all sessions, including ended ones |
| `Tab` / `Shift+Tab`, `j` `k` | Move between and within Topics, Inbox and Sessions |
| `r` / `x` | Revive an ended session / stop a session |
| `m` / `t` / `p` | Move a session to a topic / new topic / pin topic |
| `M` / `P` | Pick model / permission mode (`Alt+M` / `Alt+P` inside a session) |
| `e` | Show or hide ended sessions |
| `Esc` | Back; marks the session read |
| `?` / `q` | Help / quit |

Every action is also a command:

```bash
amux new "fix the flaky test"                   # Claude Code over ACP in the current directory
amux new -t payments -m plan "draft a plan"     # topic and permission mode
amux new --raw -- htop                           # any program in raw terminal mode
amux new "hello" -- ./my-acp-agent --acp         # any ACP agent
amux ls [--topic T] [--all]                      # sessions and their states
amux inbox                                       # permission requests waiting for you
amux approve 3 [--always]   |   amux deny 3
amux attach <id>                                 # line-mode ACP view, or the raw terminal
amux send <id> "now run the linter"
amux set <id> mode plan     |   amux set <id> model <model-id>
amux topic new|ls|pin|archive   |   amux mv <id> <topic>
amux history "flaky"                             # search titles and transcripts
amux resume <id> ["prompt"]                      # revive an ended session
amux logs <id>   |   amux wait <id> --state idle   |   amux kill <id>
amux daemon status | restart | stop              # agents keep running through restart and stop
```

`--agent claude` (the default) runs `npx -y @agentclientprotocol/claude-agent-acp`; `--agent gemini` runs `gemini --experimental-acp`. Agents get the environment of the command that started them.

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
src/tui       FTXUI terminal UI
third_party/libvterm  libvterm 0.3.3 with one patch (see its CMakeLists.txt)
tests         unit tests, fake ACP agent, restart-survival integration test
fuzz          libFuzzer targets and seed corpora
```

## Known gaps

- The daemon runs on one Asio thread; per-agent strands and a thread pool are later M1 work.
- No git worktrees yet (ADR-6): sessions run in the folder you choose.
- The TUI polls the daemon every 400 ms instead of subscribing to events, and raw sessions take over the screen when opened instead of rendering in a pane.
- Effort is not selectable: ACP does not expose it yet.
- Revive without `session/load` support starts a fresh agent session; the transcript handoff (ADR-14) is not automatic yet.
- Daemon auto-start uses a double fork; `systemd-run --user` delegation (ADR-13) comes later, with shims in their own scope.
- No MCP server (ADR-10), plans or review queue yet (M2, M3).
- Terminal modes such as mouse reporting are not forwarded to an attached raw session.
- An agent that exits while the daemon is down is recorded when the daemon restarts; if it never does, the shim exits after the 24-hour orphan timeout.
- Protocol types are hand-written; JSON Schema code generation is planned (ADR-8).

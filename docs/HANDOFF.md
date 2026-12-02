# amux handoff

Design doc: Google Drive, "amux: Agent Multiplexer - Design Document" (the current version). All ADRs (1 to 17) are decided.

## Decisions
- ADR-1 C++20, CMake + vcpkg, static musl release builds; fuzzing, sanitizers and hardening flags required.
- ADR-2 Own terminal layer. ADR-4 Full emulation in the daemon (libvterm); hybrid passthrough only if fidelity problems appear.
- ADR-3 Per-agent shim with PTY and stdio transports; the daemon persists agent requests before acknowledging them.
- ADR-5 ACP first, raw terminal as fallback. ADR-16 ACP sessions switch model and mode through the protocol.
- ADR-6 git worktrees. ADR-7 SQLite (WAL) plus scrollback files. ADR-8 JSON-RPC plus binary streams (hand-written types in M0, codegen in M1).
- ADR-9 Static plans (M2), bounded dynamic spawning (M3). ADR-10 MCP via ACP session/new, amux CLI fallback.
- ADR-11 No sandbox in v1. ADR-12 Local review queue. ADR-13 Auto-start; shims outside the daemon's cgroup scope.
- ADR-14 Session with runs; native resume, handoff fallback. ADR-15 Deterministic summaries first. ADR-17 Slack keymap.

## Product requirements from the user
- Topics group sessions; track, search, and revive old sessions.
- Top-down Overview + Attention Inbox so many concurrent threads need little mental context.
- Claude Code-style selectors: agent, model, permission mode, effort.
- Fully keyboard driven, shortcuts taken from Slack where possible.

## Status: first usable POC (M0 plus the core of M1)
Done and tested locally (Ubuntu 24.04, clang 18 and gcc 13):
- Shim, daemon, ACP client with approvals, raw attach, SQLite store, CLI (M0).
- FTXUI TUI: Home view (topics, Attention Inbox, sessions), ACP session view with composer, launcher with agent,
  mode, permission-mode and model selectors, Ctrl+K switcher, history search, revive, Slack keys with fallbacks.
- Topics, persisted read state, history search, revive (session/load when offered, else a fresh agent session).
- Live permission-mode and model switching through ACP (ADR-16).
- Tests: 27 unit tests, restart-survival integration test, TUI smoke test driven through a PTY with pyte.
  All pass under ASan/UBSan, TSan, gcc and clang (-Werror); clang-tidy clean; four libFuzzer targets.

Not verified here: the vcpkg build path and the GitHub Actions workflow (this container cannot download GitHub
archives), the static musl job, and a full prompt plus approval round trip with real Claude Code (only the ACP
handshake was checked, to avoid spending the cloud session's credentials).

Notable: libvterm 0.3.3 loops forever on `CSI b` (REP) with no previous glyph. It is vendored in
third_party/libvterm with a one-line fix.

## Next
Git worktrees per session (ADR-6); event subscriptions instead of TUI polling; raw sessions rendered in a pane;
transcript handoff on revive when the agent cannot load sessions; per-agent strands; systemd-run delegation;
MCP server (ADR-10); plans and the review queue (M2, M3).

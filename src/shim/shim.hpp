// amux shim: a tiny per-agent process that owns the agent's PTY (raw mode) or
// stdio pipes (ACP mode), so the agent survives daemon crashes and upgrades.
// See the "Shim design" section of the design document (ADR-3).
#pragma once

namespace amux::shim {

// Entry point for `amux shim --spec-fd N`. Reads the spec from `spec_fd`,
// detaches, starts the agent, reports readiness on `spec_fd`, then serves the
// daemon until the agent has exited and the daemon has recorded the exit.
int shim_main(int spec_fd) noexcept;

}  // namespace amux::shim

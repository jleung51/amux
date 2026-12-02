// Starts `amux shim` for one agent (ADR-3).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace amux::host {

struct ShimSpec {
  std::string agent_id;
  std::string socket_path;
  std::string cwd;
  std::string stderr_path;
  std::vector<std::string> argv;
  std::vector<std::string> env;
  bool pty = true;
  std::uint16_t rows = 24;
  std::uint16_t cols = 80;
};

struct ShimStarted {
  bool ok = false;
  int shim_pid = 0;
  int child_pid = 0;
  std::string error;
};

// Forks and execs `<self> shim --spec-fd 3`, sends the spec, and waits (up
// to `timeout_ms`) for the shim to report that the agent has started. The
// shim detaches, so it is not a child of the caller once this returns.
ShimStarted launch_shim(const std::string& self_exe, const ShimSpec& spec, int timeout_ms = 10000);

}  // namespace amux::host

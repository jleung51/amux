// File system layout from the design document ("File system layout").
#pragma once

#include <filesystem>
#include <string>

namespace amux {

struct Paths {
  std::filesystem::path runtime_dir;  // $XDG_RUNTIME_DIR/amux
  std::filesystem::path state_dir;    // $XDG_STATE_HOME/amux

  std::filesystem::path control_socket() const { return runtime_dir / "control.sock"; }
  std::filesystem::path shim_socket(const std::string& agent_id) const {
    return runtime_dir / "shims" / (agent_id + ".sock");
  }
  std::filesystem::path database() const { return state_dir / "amux.db"; }
  std::filesystem::path scrollback(const std::string& agent_id) const {
    return state_dir / "scrollback" / (agent_id + ".log");
  }
  std::filesystem::path agent_stderr(const std::string& agent_id) const {
    return state_dir / "scrollback" / (agent_id + ".stderr");
  }
  std::filesystem::path daemon_log() const { return state_dir / "daemon.log"; }

  // Resolves directories from XDG variables with the usual fallbacks.
  static Paths from_environment();

  // Creates the directories with mode 0700. Throws if the runtime directory
  // exists but is owned by another user.
  void ensure() const;
};

}  // namespace amux

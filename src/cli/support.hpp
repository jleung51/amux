#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "cli/client.hpp"

namespace amux::cli {

std::string self_exe();

// Built-in agent catalog. ACP commands per ADR-5.
struct CatalogEntry {
  std::vector<std::string> acp;
  std::vector<std::string> raw;
};
const std::map<std::string, CatalogEntry>& catalog();

// Connects to the daemon, starting it first if needed (ADR-13), and
// completes the protocol handshake.
Client connected();
std::vector<std::string> environment();
std::pair<int, int> terminal_size();

// Raw-mode attach: forwards the terminal until Ctrl+] or the agent exits.
int attach_raw(Client& c, const std::string& id);

}  // namespace amux::cli

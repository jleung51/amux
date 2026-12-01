// SQLite store (ADR-7): WAL mode, one writer (the daemon's I/O thread).
#pragma once

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Transaction.h>

#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace amux::store {

struct AgentRecord {
  std::string id;
  std::string mode;   // "acp" or "raw"
  std::string state;  // see agent_state.hpp
  std::string title;
  std::string cwd;
  nlohmann::json argv = nlohmann::json::array();
  int shim_pid = 0;
  int child_pid = 0;
  std::int64_t acked = 0;  // agent output offset persisted (and acknowledged to the shim)
  std::optional<int> exit_status;
  std::string acp_session_id;
  std::string initial_prompt;  // sent once the ACP session exists
  std::int64_t created_at = 0;
  std::int64_t updated_at = 0;
};

// A JSON-RPC request the agent sent us that still needs an answer, such as a
// permission request. Persisted before the shim is acknowledged so that a
// restarted daemon can answer it under the original request id.
struct PendingRequest {
  std::int64_t seq = 0;
  std::string agent_id;
  nlohmann::json rpc_id;
  std::string method;
  nlohmann::json params;
  std::int64_t created_at = 0;
};

// A JSON-RPC request we sent to the agent and whose response is outstanding.
struct OutboundRequest {
  std::string agent_id;
  std::int64_t rpc_id = 0;
  std::string method;
  nlohmann::json params;
};

struct TranscriptEntry {
  std::int64_t seq = 0;
  std::string agent_id;
  std::string kind;  // user, agent, thought, tool, permission, system
  std::string text;
  std::int64_t created_at = 0;
};

std::int64_t now_ms();

class Store {
 public:
  explicit Store(const std::filesystem::path& path);

  SQLite::Transaction transaction() { return SQLite::Transaction(db_); }

  void insert_agent(const AgentRecord& a);
  std::optional<AgentRecord> get_agent(const std::string& id);
  std::vector<AgentRecord> list_agents(bool live_only);
  void set_state(const std::string& id, const std::string& state);
  void set_pids(const std::string& id, int shim_pid, int child_pid);
  void set_exit(const std::string& id, int wait_status, const std::string& state);
  void set_acked(const std::string& id, std::int64_t offset);
  void set_acp_session(const std::string& id, const std::string& session_id);
  void clear_initial_prompt(const std::string& id);

  std::int64_t alloc_rpc_id(const std::string& agent_id);
  void add_outbound(const OutboundRequest& r);
  std::optional<OutboundRequest> take_outbound(const std::string& agent_id, std::int64_t rpc_id);
  std::vector<OutboundRequest> outbound(const std::string& agent_id);

  std::int64_t add_pending(const PendingRequest& r);
  std::vector<PendingRequest> pending(const std::optional<std::string>& agent_id);
  std::optional<PendingRequest> get_pending(std::int64_t seq);
  void resolve_pending(std::int64_t seq, const nlohmann::json& answer);

  // Consecutive streaming chunks of the same kind are merged into one entry.
  void add_transcript(const std::string& agent_id, const std::string& kind, const std::string& text,
                      bool merge_with_previous);
  std::vector<TranscriptEntry> transcript(const std::string& agent_id, std::int64_t after_seq);

  void add_event(const std::string& agent_id, const std::string& kind, const nlohmann::json& data);

 private:
  void migrate();
  SQLite::Database db_;
};

}  // namespace amux::store

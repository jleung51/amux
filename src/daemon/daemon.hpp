// The amux daemon: owns agents (through their shims), persists state, and
// serves clients over the control socket.
//
// M0 runs everything on one Asio thread. The design's per-agent strands and
// thread pool arrive with the multiplexer work in M1.
#pragma once

#include <asio.hpp>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

#include "acp/acp.hpp"
#include "common/paths.hpp"
#include "proto/wire.hpp"
#include "store/store.hpp"
#include "term/terminal.hpp"

namespace amux::daemon {

using json = nlohmann::json;
using asio::local::stream_protocol;

class Daemon;
class ClientSession;

// Agent states (design doc, "Agent lifecycle state machine").
namespace state {
inline constexpr const char* kStarting = "starting";
inline constexpr const char* kWorking = "working";
inline constexpr const char* kIdle = "idle";
inline constexpr const char* kAwaitingApproval = "awaiting_approval";
inline constexpr const char* kExited = "exited";
inline constexpr const char* kFailed = "failed";
inline constexpr const char* kLost = "lost";
bool is_terminal(const std::string& s);
}  // namespace state

class RpcError : public std::runtime_error {
 public:
  RpcError(int code, const std::string& message) : std::runtime_error(message), code_(code) {}
  int code() const { return code_; }

 private:
  int code_;
};

class Agent : public std::enable_shared_from_this<Agent> {
 public:
  Agent(Daemon& daemon, store::AgentRecord record, bool fresh);
  ~Agent();
  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;
  Agent(Agent&&) = delete;
  Agent& operator=(Agent&&) = delete;

  void start();
  const std::string& id() const { return rec_.id; }
  const store::AgentRecord& record() const { return rec_; }
  bool is_acp() const { return rec_.mode == "acp"; }
  bool connected() const { return connected_; }

  // Client operations.
  void send_input(std::string_view bytes);
  void resize(int rows, int cols);
  void signal(int signo);
  void prompt(const std::string& text);
  void answer(std::int64_t seq, acp::Decision decision);
  void attach(const std::shared_ptr<ClientSession>& client, int rows, int cols);
  void detach(const ClientSession* client);
  std::string screen_text() const;
  void set_topic(const std::string& topic_id) { rec_.topic_id = topic_id; }
  void set_option(const std::string& key, const std::string& value);  // "mode" or "model"
  json to_json() const;

 private:
  asio::awaitable<void> run();
  asio::awaitable<void> write_loop();
  void enqueue_frame(proto::ShimMsg type, std::span<const std::uint8_t> a,
                     std::span<const std::uint8_t> b = {});
  void send_u64(proto::ShimMsg type, std::uint64_t v);
  void on_frame(const proto::ShimFrame& f);
  void on_data(std::uint64_t offset, std::span<const std::uint8_t> bytes);
  void on_exit(int wait_status);
  void on_disconnected();

  // ACP
  void on_acp_line(std::string_view line, std::uint64_t end_offset, std::vector<json>& outgoing);
  void handle_acp_response(const acp::Message& m, std::vector<json>& outgoing);
  json acp_request(const std::string& method, json params);  // records it; caller sends
  void send_initial_prompt(std::vector<json>& outgoing);
  void absorb_session_info(const json& result);
  void update_acp_info(const std::string& key, const std::string& value);
  void apply_requested_options(std::vector<json>& outgoing);
  void send_acp(const json& message);

  void set_state(const std::string& s);
  void add_transcript(const std::string& kind, const std::string& text, bool merge);
  void schedule_render();
  void notify(const json& event);

  Daemon& d_;
  store::AgentRecord rec_;
  bool fresh_;
  stream_protocol::socket sock_;
  std::deque<std::vector<std::uint8_t>> txq_;
  bool writing_ = false;
  bool connected_ = false;
  bool exit_seen_ = false;
  bool loading_ = false;  // session/load in flight: updates replay history we already have
  int log_fd_ = -1;
  std::uint64_t log_end_ = 0;
  acp::LineSplitter splitter_;
  std::unique_ptr<term::Terminal> term_;
  asio::steady_timer render_timer_;
  bool render_scheduled_ = false;
  std::vector<std::weak_ptr<ClientSession>> watchers_;
};

class ClientSession : public std::enable_shared_from_this<ClientSession> {
 public:
  ClientSession(Daemon& daemon, stream_protocol::socket sock);
  void start();
  void send(std::uint8_t channel, std::string_view payload);
  void notify(const std::string& method, const json& params);
  const std::string& attached_agent() const { return attached_; }

 private:
  asio::awaitable<void> read_loop();
  asio::awaitable<void> write_loop();
  void on_control(std::string_view payload);
  json dispatch(const std::string& method, const json& params);

  Daemon& d_;
  stream_protocol::socket sock_;
  std::deque<std::vector<std::uint8_t>> txq_;
  bool writing_ = false;
  bool closed_ = false;
  std::string attached_;
};

class Daemon {
 public:
  Daemon(asio::io_context& io, Paths paths, std::string self_exe);

  // Recovers agents from the store, then serves clients until stopped.
  void run();
  void stop();

  asio::io_context& io() { return io_; }
  store::Store& store() { return store_; }
  const Paths& paths() const { return paths_; }
  const std::string& self_exe() const { return self_exe_; }

  std::shared_ptr<Agent> agent(const std::string& id);
  json spawn(const json& params);
  json resume(const json& params);
  json topics();
  json list_agents(bool all);
  json status();
  json attention();
  void forget_client(ClientSession* c);
  void register_client(const std::shared_ptr<ClientSession>& c);

 private:
  asio::awaitable<void> accept_loop();
  void recover();
  json launch(const store::AgentRecord& rec, const json& params);

  asio::io_context& io_;
  Paths paths_;
  std::string self_exe_;
  store::Store store_;
  stream_protocol::acceptor acceptor_;
  asio::signal_set signals_;
  std::map<std::string, std::shared_ptr<Agent>> agents_;
  std::set<std::shared_ptr<ClientSession>> clients_;
  std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};

// Runs the daemon in the foreground. Returns the process exit code.
int run_daemon(const std::string& self_exe);

}  // namespace amux::daemon

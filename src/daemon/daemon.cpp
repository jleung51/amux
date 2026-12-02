#include "daemon/daemon.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <asio/as_tuple.hpp>
#include <filesystem>
#include <random>
#include <tuple>

#include "host/shim_launcher.hpp"

namespace amux::daemon {

namespace fs = std::filesystem;
using asio::awaitable;
using asio::use_awaitable;
constexpr auto use_tuple = asio::as_tuple(use_awaitable);

constexpr const char* kVersion = "0.0.1";
constexpr int kProtocolMajor = 1;

bool state::is_terminal(const std::string& s) { return s == kExited || s == kFailed || s == kLost; }

namespace {

std::string random_id() {
  static std::random_device rd;
  static const char* hex = "0123456789abcdef";
  std::string s;
  for (int i = 0; i < 8; ++i) s += hex[rd() % 16];
  return s;
}

bool peer_is_same_user(int fd) {
  ucred cred{};
  socklen_t len = sizeof cred;
  return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.uid == getuid();
}

std::vector<std::uint8_t> client_frame(std::uint8_t channel, std::string_view payload) {
  std::vector<std::uint8_t> f(proto::kClientHeaderSize + payload.size());
  proto::put_client_header(f.data(), channel, static_cast<std::uint32_t>(payload.size()));
  std::memcpy(f.data() + proto::kClientHeaderSize, payload.data(), payload.size());
  return f;
}

std::string last_line(const std::string& text) {
  std::size_t end = text.size();
  while (end > 0) {
    std::size_t start = text.rfind('\n', end - 1);
    start = start == std::string::npos ? 0 : start + 1;
    std::string line = text.substr(start, end - start);
    if (line.find_first_not_of(" \t\n") != std::string::npos) return line;
    if (start == 0) break;
    end = start - 1;
  }
  return {};
}

std::string describe_wait_status(int st) {
  if (WIFEXITED(st)) return "exit code " + std::to_string(WEXITSTATUS(st));
  if (WIFSIGNALED(st)) return "signal " + std::to_string(WTERMSIG(st));
  return "status " + std::to_string(st);
}

const json& require(const json& params, const char* key) {
  auto it = params.find(key);
  if (it == params.end()) throw RpcError(-32602, std::string("missing parameter: ") + key);
  return *it;
}

std::string require_string(const json& params, const char* key) {
  const json& v = require(params, key);
  if (!v.is_string()) throw RpcError(-32602, std::string("parameter must be a string: ") + key);
  return v.get<std::string>();
}

}  // namespace

// ===========================================================================
// Agent
// ===========================================================================

Agent::Agent(Daemon& daemon, store::AgentRecord record, bool fresh)
    : d_(daemon), rec_(std::move(record)), fresh_(fresh), sock_(daemon.io()), render_timer_(daemon.io()) {}

Agent::~Agent() {
  if (log_fd_ >= 0) ::close(log_fd_);
}

void Agent::start() {
  for (const auto& o : d_.store().outbound(rec_.id)) {
    if (o.method == "session/load") loading_ = true;  // restarted mid-load
  }
  // The scrollback log holds agent output in offset order. Anything past the
  // persisted offset was never acknowledged, and the shim will replay it.
  const auto log_path = d_.paths().scrollback(rec_.id);
  log_fd_ = ::open(log_path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (log_fd_ < 0) throw std::runtime_error("cannot open " + log_path.string());
  if (::ftruncate(log_fd_, static_cast<off_t>(rec_.acked)) != 0) {
    spdlog::warn("agent {}: cannot truncate scrollback: {}", rec_.id, std::strerror(errno));
  }
  log_end_ = static_cast<std::uint64_t>(rec_.acked);
  splitter_.reset(log_end_);

  if (!is_acp()) {
    term_ = std::make_unique<term::Terminal>(24, 80);
    // Rebuild the screen from the tail of the scrollback.
    constexpr off_t kTail = 4L * 1024 * 1024;
    const off_t start = rec_.acked > kTail ? static_cast<off_t>(rec_.acked) - kTail : 0;
    std::vector<std::uint8_t> buf(64UL * 1024);
    off_t pos = start;
    for (;;) {
      ssize_t n = ::pread(log_fd_, buf.data(), buf.size(), pos);
      if (n <= 0) break;
      term_->feed({buf.data(), static_cast<std::size_t>(n)});
      pos += n;
    }
    term_->take_output();  // replies to old queries must not be resent
  }
  asio::co_spawn(d_.io(), [self = shared_from_this()] { return self->run(); }, asio::detached);
}

awaitable<void> Agent::run() {
  auto self = shared_from_this();
  stream_protocol::endpoint ep(d_.paths().shim_socket(rec_.id).string());
  asio::steady_timer wait(d_.io());
  const int attempts = fresh_ ? 50 : 3;
  for (int i = 0; i < attempts; ++i) {
    auto [ec] = co_await sock_.async_connect(ep, use_tuple);
    if (!ec) {
      connected_ = true;
      break;
    }
    sock_.close();
    wait.expires_after(std::chrono::milliseconds(100));
    co_await wait.async_wait(use_tuple);
  }
  if (!connected_) {
    spdlog::warn("agent {}: shim unreachable; marking lost", rec_.id);
    if (!state::is_terminal(rec_.state)) {
      set_state(state::kLost);
      add_transcript("system", "shim unreachable after daemon restart", false);
    }
    co_return;
  }
  spdlog::info("agent {}: connected to shim, replaying from {}", rec_.id, rec_.acked);
  send_u64(proto::ShimMsg::ReplayFrom, static_cast<std::uint64_t>(rec_.acked));

  if (fresh_ && is_acp()) {
    auto tx = d_.store().transaction();
    json req = acp_request("initialize", acp::initialize_params());
    tx.commit();
    send_acp(req);
  }

  std::vector<std::uint8_t> buf;
  std::vector<std::uint8_t> tmp(64UL * 1024);
  for (;;) {
    auto [ec, n] = co_await sock_.async_read_some(asio::buffer(tmp), use_tuple);
    if (ec) break;
    buf.insert(buf.end(), tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(n));
    std::size_t used = 0;
    bool bad = false;
    for (;;) {
      auto d = proto::decode_shim_frame(std::span<const std::uint8_t>(buf).subspan(used));
      if (d.status == proto::DecodeStatus::NeedMore) break;
      if (d.status == proto::DecodeStatus::TooLarge) {
        bad = true;
        break;
      }
      try {
        on_frame(d.frame);
      } catch (const std::exception& e) {
        spdlog::error("agent {}: error handling shim frame: {}", rec_.id, e.what());
      }
      used += d.consumed;
    }
    buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(used));
    if (bad) {
      spdlog::error("agent {}: oversized frame from shim", rec_.id);
      break;
    }
  }
  on_disconnected();
}

void Agent::on_disconnected() {
  connected_ = false;
  asio::error_code ignored;
  sock_.close(ignored);
  txq_.clear();
  if (!exit_seen_ && !state::is_terminal(rec_.state)) {
    spdlog::warn("agent {}: shim connection lost", rec_.id);
    set_state(state::kLost);
    add_transcript("system", "connection to shim lost", false);
  }
}

void Agent::enqueue_frame(proto::ShimMsg type, std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
  std::vector<std::uint8_t> f(proto::kShimHeaderSize + a.size() + b.size());
  proto::put_shim_header(f.data(), type, static_cast<std::uint32_t>(a.size() + b.size()));
  if (!a.empty()) std::memcpy(f.data() + proto::kShimHeaderSize, a.data(), a.size());
  if (!b.empty()) std::memcpy(f.data() + proto::kShimHeaderSize + a.size(), b.data(), b.size());
  txq_.push_back(std::move(f));
  if (connected_ && !writing_) {
    writing_ = true;
    asio::co_spawn(d_.io(), [self = shared_from_this()] { return self->write_loop(); }, asio::detached);
  }
}

awaitable<void> Agent::write_loop() {
  auto self = shared_from_this();
  while (!txq_.empty() && connected_) {
    auto [ec, n] = co_await asio::async_write(sock_, asio::buffer(txq_.front()), use_tuple);
    if (ec) break;
    txq_.pop_front();
  }
  writing_ = false;
}

void Agent::send_u64(proto::ShimMsg type, std::uint64_t v) {
  std::uint8_t b[8];
  proto::put_u64(b, v);
  enqueue_frame(type, b);
}

void Agent::on_frame(const proto::ShimFrame& f) {
  switch (f.type) {
    case proto::ShimMsg::Status: {
      proto::ShimStatus s;
      if (proto::decode_status(f.payload, s)) {
        spdlog::info("agent {}: shim status pid={} exited={} acked={} total={}", rec_.id, s.child_pid, s.exited,
                     s.acked, s.total);
      }
      break;
    }
    case proto::ShimMsg::Data:
      if (f.payload.size() >= 8) on_data(proto::get_u64(f.payload.data()), f.payload.subspan(8));
      break;
    case proto::ShimMsg::Exit:
      if (f.payload.size() >= 4) on_exit(static_cast<int>(proto::get_u32(f.payload.data())));
      break;
    default:
      break;
  }
}

void Agent::on_data(std::uint64_t offset, std::span<const std::uint8_t> bytes) {
  if (offset + bytes.size() <= log_end_) return;  // already have it
  if (offset > log_end_) {
    spdlog::error("agent {}: gap in agent output ({} > {})", rec_.id, offset, log_end_);
    log_end_ = offset;
    splitter_.reset(offset);
  }
  auto data = bytes.subspan(static_cast<std::size_t>(log_end_ - offset));
  for (std::size_t done = 0; done < data.size();) {
    ssize_t w = ::write(log_fd_, data.data() + done, data.size() - done);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) {
      spdlog::error("agent {}: scrollback write failed: {}", rec_.id, std::strerror(errno));
      break;
    }
    done += static_cast<std::size_t>(w);
  }
  log_end_ += data.size();

  if (!is_acp()) {
    term_->feed(data);
    std::string reply = term_->take_output();
    if (!reply.empty()) send_input(reply);
    d_.store().set_acked(rec_.id, static_cast<std::int64_t>(log_end_));
    rec_.acked = static_cast<std::int64_t>(log_end_);
    send_u64(proto::ShimMsg::Ack, log_end_);
    schedule_render();
    return;
  }

  // ACP: each complete line is handled and its end offset persisted in one
  // transaction, so a restarted daemon resumes exactly after the last
  // handled message.
  const std::int64_t before = rec_.acked;
  std::vector<json> outgoing;
  splitter_.feed(data, [&](std::string_view line, std::uint64_t end) {
    auto tx = d_.store().transaction();
    on_acp_line(line, end, outgoing);
    d_.store().set_acked(rec_.id, static_cast<std::int64_t>(end));
    tx.commit();
    rec_.acked = static_cast<std::int64_t>(end);
  });
  for (const auto& m : outgoing) send_acp(m);
  if (rec_.acked != before) send_u64(proto::ShimMsg::Ack, static_cast<std::uint64_t>(rec_.acked));
}

void Agent::on_exit(int wait_status) {
  exit_seen_ = true;
  const bool ok = WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0;
  {
    auto tx = d_.store().transaction();
    for (const auto& p : d_.store().pending(rec_.id)) d_.store().resolve_pending(p.seq, {{"cancelled", "agent exited"}});
    d_.store().set_exit(rec_.id, wait_status, ok ? state::kExited : state::kFailed);
    tx.commit();
  }
  spdlog::info("agent {}: exited with {}", rec_.id, describe_wait_status(wait_status));
  rec_.exit_status = wait_status;
  rec_.state = ok ? state::kExited : state::kFailed;
  add_transcript("system", "agent exited with " + describe_wait_status(wait_status), false);
  notify({{"type", "state"}, {"state", rec_.state}});
  notify({{"type", "exit"}, {"status", describe_wait_status(wait_status)}});
  enqueue_frame(proto::ShimMsg::Close, {});
}

// ---------------------------------------------------------------------------
// ACP client
// ---------------------------------------------------------------------------

json Agent::acp_request(const std::string& method, json params) {
  const std::int64_t id = d_.store().alloc_rpc_id(rec_.id);
  d_.store().add_outbound({rec_.id, id, method, params});
  return acp::make_request(id, method, std::move(params));
}

void Agent::send_acp(const json& message) { send_input(acp::encode(message)); }

void Agent::on_acp_line(std::string_view line, std::uint64_t, std::vector<json>& outgoing) {
  acp::Message m = acp::classify(line);
  switch (m.kind) {
    case acp::Kind::Invalid:
      if (!line.empty()) spdlog::warn("agent {}: ignoring non-JSON-RPC output line", rec_.id);
      break;
    case acp::Kind::Notification:
      if (m.method == "session/update") {
        const json& upd = m.params.is_object() ? m.params.value("update", json::object()) : json::object();
        if (upd.is_object() && upd.value("sessionUpdate", "") == "current_mode_update") {
          update_acp_info("mode", upd.value("currentModeId", ""));
        } else if (!loading_) {
          if (auto t = acp::describe_update(m.params); t && !t->text.empty()) add_transcript(t->kind, t->text, t->merge);
        }
      }
      break;
    case acp::Kind::Request:
      if (m.method == "session/request_permission") {
        store::PendingRequest p;
        p.agent_id = rec_.id;
        p.rpc_id = m.id;
        p.method = m.method;
        p.params = m.params;
        const std::int64_t seq = d_.store().add_pending(p);
        add_transcript("permission", acp::describe_permission(m.params), false);
        set_state(state::kAwaitingApproval);
        notify({{"type", "attention"}, {"seq", seq}, {"title", acp::describe_permission(m.params)}});
      } else {
        outgoing.push_back(acp::make_error(m.id, -32601, "method not supported by amux: " + m.method));
      }
      break;
    case acp::Kind::Response:
      handle_acp_response(m, outgoing);
      break;
  }
}

void Agent::handle_acp_response(const acp::Message& m, std::vector<json>& outgoing) {
  if (!m.id.is_number_integer()) return;
  auto req = d_.store().take_outbound(rec_.id, m.id.get<std::int64_t>());
  if (!req) return;
  if (!m.error.is_null()) {
    std::string msg = m.error.value("message", std::string("unknown error"));
    add_transcript("system", req->method + " failed: " + msg, false);
    if (req->method == "session/prompt") {
      set_state(state::kIdle);
    } else if (req->method == "session/set_mode" || req->method == "session/set_model") {
      // The session keeps working with its previous setting.
    } else if (req->method == "session/load") {
      // ADR-14 fallback: the agent lost the session; start a fresh one.
      loading_ = false;
      rec_.acp_session_id.clear();
      d_.store().set_acp_session(rec_.id, "");
      add_transcript("system", "starting a new agent session; earlier context is in this transcript only", false);
      outgoing.push_back(acp_request("session/new", acp::new_session_params(rec_.cwd)));
    } else {
      set_state(state::kFailed);
    }
    return;
  }
  if (req->method == "initialize") {
    const bool can_load = m.result.is_object() && m.result.contains("agentCapabilities") &&
                          m.result["agentCapabilities"].is_object() &&
                          m.result["agentCapabilities"].value("loadSession", false);
    if (!rec_.acp_session_id.empty() && can_load) {
      loading_ = true;
      add_transcript("system", "resuming agent session " + rec_.acp_session_id, false);
      outgoing.push_back(acp_request("session/load", acp::load_session_params(rec_.acp_session_id, rec_.cwd)));
    } else {
      if (!rec_.acp_session_id.empty()) {
        add_transcript("system", "agent cannot resume sessions; starting a new one", false);
        rec_.acp_session_id.clear();
        d_.store().set_acp_session(rec_.id, "");
      }
      outgoing.push_back(acp_request("session/new", acp::new_session_params(rec_.cwd)));
    }
  } else if (req->method == "session/load") {
    loading_ = false;
    absorb_session_info(m.result);
    set_state(state::kIdle);
    apply_requested_options(outgoing);
    send_initial_prompt(outgoing);
  } else if (req->method == "session/new") {
    std::string sid = m.result.is_object() ? m.result.value("sessionId", std::string()) : std::string();
    if (sid.empty()) {
      add_transcript("system", "agent did not return a session id", false);
      set_state(state::kFailed);
      return;
    }
    d_.store().set_acp_session(rec_.id, sid);
    rec_.acp_session_id = sid;
    absorb_session_info(m.result);
    set_state(state::kIdle);
    apply_requested_options(outgoing);
    send_initial_prompt(outgoing);
  } else if (req->method == "session/set_mode") {
    const std::string mode = req->params.value("modeId", "");
    update_acp_info("mode", mode);
    add_transcript("system", "permission mode: " + mode, false);
  } else if (req->method == "session/set_model") {
    const std::string model = req->params.value("modelId", "");
    update_acp_info("model", model);
    add_transcript("system", "model: " + model, false);
  } else if (req->method == "session/prompt") {
    std::string reason = m.result.is_object() ? m.result.value("stopReason", std::string("end_turn")) : "end_turn";
    add_transcript("system", "turn ended: " + reason, false);
    if (d_.store().pending(rec_.id).empty()) set_state(state::kIdle);
  }
}

// Records the modes and models an agent offers (ACP session/new and
// session/load results), for the selectors and the session header.
void Agent::absorb_session_info(const json& result) {
  if (!result.is_object()) return;
  json info = rec_.acp_info;
  if (result.contains("modes") && result["modes"].is_object()) {
    const json& modes = result["modes"];
    info["mode"] = modes.value("currentModeId", "");
    info["modes"] = json::array();
    for (const auto& m : modes.value("availableModes", json::array())) {
      if (m.is_object()) info["modes"].push_back({{"id", m.value("id", "")}, {"name", m.value("name", "")}});
    }
  }
  if (result.contains("models") && result["models"].is_object()) {
    const json& models = result["models"];
    info["model"] = models.value("currentModelId", "");
    info["models"] = json::array();
    for (const auto& m : models.value("availableModels", json::array())) {
      if (m.is_object()) info["models"].push_back({{"id", m.value("modelId", "")}, {"name", m.value("name", "")}});
    }
  }
  rec_.acp_info = info;
  d_.store().set_acp_info(rec_.id, info);
}

void Agent::update_acp_info(const std::string& key, const std::string& value) {
  if (value.empty()) return;
  rec_.acp_info[key] = value;
  d_.store().set_acp_info(rec_.id, rec_.acp_info);
  notify({{"type", "info"}, {key, value}});
}

namespace {
bool offers(const json& info, const char* list, const std::string& id) {
  if (!info.contains(list) || !info[list].is_array()) return false;
  for (const auto& e : info[list]) {
    if (e.value("id", "") == id) return true;
  }
  return false;
}
}  // namespace

// ADR-16: settings chosen in the launcher are applied through the protocol
// once the agent has said which modes and models it offers.
void Agent::apply_requested_options(std::vector<json>& outgoing) {
  for (const auto& [key, list, method, param] :
       {std::tuple{"mode", "modes", "session/set_mode", "modeId"},
        std::tuple{"model", "models", "session/set_model", "modelId"}}) {
    const std::string want = rec_.options.value(key, "");
    if (want.empty() || want == rec_.acp_info.value(key, "")) continue;
    if (!offers(rec_.acp_info, list, want)) {
      add_transcript("system", std::string("agent does not offer ") + key + " '" + want + "'", false);
      continue;
    }
    outgoing.push_back(acp_request(method, {{"sessionId", rec_.acp_session_id}, {param, want}}));
  }
}

void Agent::set_option(const std::string& key, const std::string& value) {
  if (!is_acp()) throw RpcError(-32000, "selectors need an ACP session");
  if (key != "mode" && key != "model") throw RpcError(-32602, "unknown setting " + key);
  rec_.options[key] = value;
  d_.store().set_options(rec_.id, rec_.options);
  if (!connected_ || rec_.acp_session_id.empty() || loading_) return;  // applied when the session is ready
  std::vector<json> outgoing;
  {
    auto tx = d_.store().transaction();
    apply_requested_options(outgoing);
    tx.commit();
  }
  for (const auto& m : outgoing) send_acp(m);
}

void Agent::send_initial_prompt(std::vector<json>& outgoing) {
  if (rec_.initial_prompt.empty()) return;
  std::string text = std::move(rec_.initial_prompt);
  rec_.initial_prompt.clear();
  d_.store().clear_initial_prompt(rec_.id);
  add_transcript("user", text, false);
  outgoing.push_back(acp_request("session/prompt", acp::prompt_params(rec_.acp_session_id, text)));
  set_state(state::kWorking);
}

// ---------------------------------------------------------------------------
// Client operations
// ---------------------------------------------------------------------------

void Agent::send_input(std::string_view bytes) {
  auto b = proto::as_bytes(bytes);
  for (std::size_t i = 0; i < b.size(); i += proto::kMaxDataChunk) {
    enqueue_frame(proto::ShimMsg::Input, b.subspan(i, std::min(proto::kMaxDataChunk, b.size() - i)));
  }
}

void Agent::resize(int rows, int cols) {
  if (rows <= 0 || cols <= 0 || rows > 999 || cols > 999) throw RpcError(-32602, "invalid size");
  if (term_) term_->resize(rows, cols);
  std::uint8_t b[4];
  proto::put_u16(b, static_cast<std::uint16_t>(rows));
  proto::put_u16(b + 2, static_cast<std::uint16_t>(cols));
  enqueue_frame(proto::ShimMsg::Resize, b);
}

void Agent::signal(int signo) {
  if (!connected_) throw RpcError(-32000, "agent is not running");
  std::uint8_t b[4];
  proto::put_u32(b, static_cast<std::uint32_t>(signo));
  enqueue_frame(proto::ShimMsg::Signal, b);
}

void Agent::prompt(const std::string& text) {
  if (!is_acp()) throw RpcError(-32000, "agent is in raw terminal mode; use agent.input");
  if (rec_.acp_session_id.empty()) throw RpcError(-32000, "agent session is not ready (state " + rec_.state + ")");
  if (rec_.state != state::kIdle) throw RpcError(-32000, "agent is busy (state " + rec_.state + ")");
  auto tx = d_.store().transaction();
  add_transcript("user", text, false);
  json req = acp_request("session/prompt", acp::prompt_params(rec_.acp_session_id, text));
  set_state(state::kWorking);
  tx.commit();
  send_acp(req);
}

void Agent::answer(std::int64_t seq, acp::Decision decision) {
  auto p = d_.store().get_pending(seq);
  if (!p || p->agent_id != rec_.id) throw RpcError(-32602, "no open request " + std::to_string(seq));
  auto option = acp::pick_option(p->params, decision);
  if (!option) throw RpcError(-32000, "the agent offered no matching option");
  auto tx = d_.store().transaction();
  d_.store().resolve_pending(seq, {{"optionId", *option}});
  add_transcript("permission", "answered: " + *option, false);
  if (d_.store().pending(rec_.id).empty()) set_state(state::kWorking);
  tx.commit();
  send_acp(acp::make_response(p->rpc_id, acp::permission_selected(*option)));
}

void Agent::attach(const std::shared_ptr<ClientSession>& client, int rows, int cols) {
  watchers_.push_back(client);
  if (!is_acp()) {
    if (rows > 0 && cols > 0 && connected_) resize(rows, cols);
    client->send(proto::kTerminalChannel, term_->render_full());
  }
}

void Agent::detach(const ClientSession* client) {
  std::erase_if(watchers_, [client](const std::weak_ptr<ClientSession>& w) {
    auto s = w.lock();
    return !s || s.get() == client;
  });
}

std::string Agent::screen_text() const { return term_ ? term_->text() : std::string(); }

json Agent::to_json() const {
  return {{"id", rec_.id},
          {"mode", rec_.mode},
          {"state", rec_.state},
          {"title", rec_.title},
          {"cwd", rec_.cwd},
          {"argv", rec_.argv},
          {"child_pid", rec_.child_pid},
          {"shim_pid", rec_.shim_pid},
          {"connected", connected_},
          {"created_at", rec_.created_at},
          {"updated_at", rec_.updated_at},
          {"topic", rec_.topic_id},
          {"acp", rec_.acp_info},
          {"options", rec_.options}};
}

void Agent::set_state(const std::string& s) {
  if (rec_.state == s) return;
  rec_.state = s;
  d_.store().set_state(rec_.id, s);
  d_.store().add_event(rec_.id, "state", {{"state", s}});
  notify({{"type", "state"}, {"state", s}});
}

void Agent::add_transcript(const std::string& kind, const std::string& text, bool merge) {
  d_.store().add_transcript(rec_.id, kind, text, merge);
  notify({{"type", "transcript"}, {"kind", kind}, {"text", text}, {"merge", merge}});
}

void Agent::schedule_render() {
  if (render_scheduled_ || watchers_.empty()) return;
  render_scheduled_ = true;
  render_timer_.expires_after(std::chrono::milliseconds(16));
  render_timer_.async_wait([self = shared_from_this()](const asio::error_code& ec) {
    self->render_scheduled_ = false;
    if (ec) return;
    std::string frame = self->term_->render_dirty();
    if (frame.empty()) return;
    for (auto& w : self->watchers_) {
      if (auto c = w.lock()) c->send(proto::kTerminalChannel, frame);
    }
  });
}

void Agent::notify(const json& event) {
  if (watchers_.empty()) return;
  json e = event;
  e["agent"] = rec_.id;
  for (auto& w : watchers_) {
    if (auto c = w.lock()) c->notify("agent.event", e);
  }
}

// ===========================================================================
// ClientSession
// ===========================================================================

ClientSession::ClientSession(Daemon& daemon, stream_protocol::socket sock) : d_(daemon), sock_(std::move(sock)) {}

void ClientSession::start() {
  asio::co_spawn(d_.io(), [self = shared_from_this()] { return self->read_loop(); }, asio::detached);
}

awaitable<void> ClientSession::read_loop() {
  auto self = shared_from_this();
  std::vector<std::uint8_t> buf;
  std::vector<std::uint8_t> tmp(64UL * 1024);
  bool bad = false;
  while (!bad) {
    auto [ec, n] = co_await sock_.async_read_some(asio::buffer(tmp), use_tuple);
    if (ec) break;
    buf.insert(buf.end(), tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(n));
    std::size_t used = 0;
    for (;;) {
      auto d = proto::decode_client_frame(std::span<const std::uint8_t>(buf).subspan(used));
      if (d.status == proto::DecodeStatus::NeedMore) break;
      if (d.status == proto::DecodeStatus::TooLarge) {
        bad = true;
        break;
      }
      used += d.consumed;
      if (d.frame.channel == proto::kControlChannel) {
        on_control(proto::as_string_view(d.frame.payload));
      } else if (d.frame.channel == proto::kTerminalChannel && !attached_.empty()) {
        if (auto a = d_.agent(attached_)) a->send_input(proto::as_string_view(d.frame.payload));
      }
    }
    buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(used));
  }
  closed_ = true;
  if (!attached_.empty()) {
    if (auto a = d_.agent(attached_)) a->detach(this);
  }
  asio::error_code ignored;
  sock_.close(ignored);
  d_.forget_client(this);
}

void ClientSession::send(std::uint8_t channel, std::string_view payload) {
  if (closed_) return;
  txq_.push_back(client_frame(channel, payload));
  if (!writing_) {
    writing_ = true;
    asio::co_spawn(d_.io(), [self = shared_from_this()] { return self->write_loop(); }, asio::detached);
  }
}

awaitable<void> ClientSession::write_loop() {
  auto self = shared_from_this();
  while (!txq_.empty() && !closed_) {
    auto [ec, n] = co_await asio::async_write(sock_, asio::buffer(txq_.front()), use_tuple);
    if (ec) {
      txq_.clear();
      break;
    }
    txq_.pop_front();
  }
  writing_ = false;
}

void ClientSession::notify(const std::string& method, const json& params) {
  json msg = {{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
  send(proto::kControlChannel, msg.dump(-1, ' ', false, json::error_handler_t::replace));
}

void ClientSession::on_control(std::string_view payload) {
  json req = json::parse(payload, nullptr, false);
  json id = nullptr;
  json reply;
  if (!req.is_object() || !req.contains("method") || !req["method"].is_string()) {
    reply = acp::make_error(nullptr, -32700, "invalid request");
  } else {
    if (req.contains("id")) id = req["id"];
    json params = req.value("params", json::object());
    try {
      reply = acp::make_response(id, dispatch(req["method"].get<std::string>(), params));
    } catch (const RpcError& e) {
      reply = acp::make_error(id, e.code(), e.what());
    } catch (const std::exception& e) {
      spdlog::error("rpc {} failed: {}", req["method"].get<std::string>(), e.what());
      reply = acp::make_error(id, -32603, e.what());
    }
    if (id.is_null()) return;  // notification: no reply
  }
  send(proto::kControlChannel, reply.dump(-1, ' ', false, json::error_handler_t::replace));
}

json ClientSession::dispatch(const std::string& method, const json& params) {
  auto need_agent = [&]() {
    auto a = d_.agent(require_string(params, "id"));
    if (!a) throw RpcError(-32602, "no such agent: " + params["id"].get<std::string>());
    return a;
  };

  if (method == "hello") {
    const int major = params.value("protocol", kProtocolMajor);
    if (major != kProtocolMajor) {
      throw RpcError(-32000, "protocol mismatch (client " + std::to_string(major) + ", daemon " +
                                 std::to_string(kProtocolMajor) + "); run `amux daemon restart`");
    }
    return {{"version", kVersion}, {"protocol", kProtocolMajor}, {"pid", ::getpid()}};
  }
  if (method == "daemon.status") return d_.status();
  if (method == "daemon.stop") {
    auto timer = std::make_shared<asio::steady_timer>(d_.io(), std::chrono::milliseconds(50));
    timer->async_wait([timer, &d = d_](const asio::error_code&) { d.stop(); });
    return json::object();
  }
  if (method == "agent.spawn") return d_.spawn(params);
  if (method == "agent.resume") return d_.resume(params);
  if (method == "agent.move") {
    auto a = need_agent();
    const std::string topic = d_.store().ensure_topic(require_string(params, "topic")).id;
    d_.store().move_agent(a->id(), topic);
    a->set_topic(topic);
    return json::object();
  }
  if (method == "topic.list") return d_.topics();
  if (method == "agent.mark_read") {
    d_.store().mark_read(need_agent()->id());
    return json::object();
  }
  if (method == "session.set_mode" || method == "session.set_model") {
    need_agent()->set_option(method == "session.set_mode" ? "mode" : "model", require_string(params, "value"));
    return json::object();
  }
  if (method == "topic.create") {
    auto t = d_.store().ensure_topic(require_string(params, "name"));
    return {{"id", t.id}, {"name", t.name}};
  }
  if (method == "topic.pin" || method == "topic.archive") {
    const std::string id = require_string(params, "id");
    if (!d_.store().get_topic(id)) throw RpcError(-32602, "no such topic: " + id);
    const bool on = params.value("on", true);
    if (method == "topic.pin") {
      d_.store().set_topic_flags(id, on, std::nullopt);
    } else {
      d_.store().set_topic_flags(id, std::nullopt, on);
    }
    return json::object();
  }
  if (method == "session.search") {
    json hits = json::array();
    for (const auto& h : d_.store().search(params.value("query", std::string()), 50)) {
      hits.push_back({{"id", h.agent_id}, {"title", h.title}, {"state", h.state}, {"topic", h.topic_id},
                      {"snippet", h.snippet}, {"updated_at", h.updated_at}});
    }
    return hits;
  }
  if (method == "agent.list") return d_.list_agents(params.value("all", false));
  if (method == "agent.get") return need_agent()->to_json();
  if (method == "agent.kill") {
    need_agent()->signal(params.value("signal", SIGTERM));
    return json::object();
  }
  if (method == "agent.input") {
    need_agent()->send_input(require_string(params, "text"));
    return json::object();
  }
  if (method == "agent.resize") {
    need_agent()->resize(params.value("rows", 24), params.value("cols", 80));
    return json::object();
  }
  if (method == "agent.screen") return {{"text", need_agent()->screen_text()}};
  if (method == "agent.transcript") {
    auto a = need_agent();
    json entries = json::array();
    for (const auto& e : d_.store().transcript(a->id(), params.value("after", std::int64_t{0}))) {
      entries.push_back({{"seq", e.seq}, {"kind", e.kind}, {"text", e.text}, {"created_at", e.created_at}});
    }
    return {{"entries", entries}};
  }
  if (method == "agent.attach") {
    auto a = need_agent();
    if (!attached_.empty()) {
      if (auto prev = d_.agent(attached_)) prev->detach(this);
    }
    attached_ = a->id();
    a->attach(shared_from_this(), params.value("rows", 0), params.value("cols", 0));
    return a->to_json();
  }
  if (method == "agent.detach") {
    if (auto a = d_.agent(attached_)) a->detach(this);
    attached_.clear();
    return json::object();
  }
  if (method == "session.prompt") {
    need_agent()->prompt(require_string(params, "text"));
    return json::object();
  }
  if (method == "attention.list") return d_.attention();
  if (method == "attention.answer") {
    const json& seq = require(params, "seq");
    if (!seq.is_number_integer()) throw RpcError(-32602, "seq must be an integer");
    auto p = d_.store().get_pending(seq.get<std::int64_t>());
    if (!p) throw RpcError(-32602, "no open request " + seq.dump());
    auto a = d_.agent(p->agent_id);
    if (!a || !a->connected()) throw RpcError(-32000, "agent " + p->agent_id + " is not connected");
    const std::string decision = params.value("decision", std::string("allow"));
    acp::Decision d = acp::Decision::AllowOnce;
    if (decision == "allow_always") d = acp::Decision::AllowAlways;
    else if (decision == "deny") d = acp::Decision::Reject;
    else if (decision != "allow") throw RpcError(-32602, "decision must be allow, allow_always or deny");
    a->answer(p->seq, d);
    return json::object();
  }
  throw RpcError(-32601, "unknown method: " + method);
}

// ===========================================================================
// Daemon
// ===========================================================================

Daemon::Daemon(asio::io_context& io, Paths paths, std::string self_exe)
    : io_(io),
      paths_(std::move(paths)),
      self_exe_(std::move(self_exe)),
      store_(paths_.database()),
      acceptor_(io),
      signals_(io, SIGINT, SIGTERM) {}

void Daemon::run() {
  const std::string sock_path = paths_.control_socket().string();
  if (fs::exists(sock_path)) {
    stream_protocol::socket probe(io_);
    asio::error_code ec;
    probe.connect(stream_protocol::endpoint(sock_path), ec);
    if (!ec) throw std::runtime_error("another amux daemon is already running");
    fs::remove(sock_path);
  }
  const mode_t old = ::umask(077);
  acceptor_.open(stream_protocol());
  acceptor_.bind(stream_protocol::endpoint(sock_path));
  acceptor_.listen();
  ::umask(old);
  ::chmod(sock_path.c_str(), 0600);

  ::signal(SIGPIPE, SIG_IGN);
  signals_.async_wait([this](const asio::error_code& ec, int sig) {
    if (!ec) {
      spdlog::info("received signal {}; stopping (agents keep running)", sig);
      stop();
    }
  });

  recover();
  asio::co_spawn(io_, accept_loop(), asio::detached);
  spdlog::info("amux daemon {} listening on {}", kVersion, sock_path);
  io_.run();
  spdlog::info("amux daemon stopped");
}

void Daemon::stop() {
  asio::error_code ignored;
  acceptor_.close(ignored);
  ::unlink(paths_.control_socket().c_str());
  io_.stop();
}

void Daemon::recover() {
  for (auto& rec : store_.list_agents(/*live_only=*/true)) {
    if (rec.shim_pid == 0) {
      store_.set_state(rec.id, state::kFailed);
      continue;
    }
    spdlog::info("recovering agent {} (state {}, acked {})", rec.id, rec.state, rec.acked);
    auto a = std::make_shared<Agent>(*this, rec, /*fresh=*/false);
    agents_[rec.id] = a;
    a->start();
  }
}

awaitable<void> Daemon::accept_loop() {
  for (;;) {
    auto [ec, sock] = co_await acceptor_.async_accept(use_tuple);
    if (ec) co_return;
    if (!peer_is_same_user(sock.native_handle())) {
      spdlog::warn("rejected client connection from another user");
      continue;
    }
    auto c = std::make_shared<ClientSession>(*this, std::move(sock));
    register_client(c);
    c->start();
  }
}

void Daemon::register_client(const std::shared_ptr<ClientSession>& c) { clients_.insert(c); }

void Daemon::forget_client(ClientSession* c) {
  std::erase_if(clients_, [c](const std::shared_ptr<ClientSession>& s) { return s.get() == c; });
}

std::shared_ptr<Agent> Daemon::agent(const std::string& id) {
  auto it = agents_.find(id);
  return it == agents_.end() ? nullptr : it->second;
}

json Daemon::spawn(const json& params) {
  store::AgentRecord rec;
  rec.mode = params.value("mode", std::string("acp"));
  if (rec.mode != "acp" && rec.mode != "raw") throw RpcError(-32602, "mode must be acp or raw");
  const json& argv = require(params, "argv");
  if (!argv.is_array() || argv.empty()) throw RpcError(-32602, "argv must be a non-empty array");
  for (const auto& a : argv) {
    if (!a.is_string()) throw RpcError(-32602, "argv entries must be strings");
  }
  rec.argv = argv;
  rec.cwd = params.value("cwd", std::string("/"));
  if (!fs::is_directory(rec.cwd)) throw RpcError(-32602, "cwd is not a directory: " + rec.cwd);
  rec.title = params.value("title", fs::path(argv[0].get<std::string>()).filename().string());
  rec.initial_prompt = params.value("prompt", std::string());
  if (!rec.initial_prompt.empty() && rec.mode != "acp") throw RpcError(-32602, "an initial prompt needs ACP mode");
  for (const auto& [param, key] : {std::pair{"permission_mode", "mode"}, std::pair{"model", "model"}}) {
    if (params.contains(param) && params[param].is_string() && !params[param].get<std::string>().empty()) {
      rec.options[key] = params[param];
    }
  }
  const std::string topic = params.value("topic", std::string("general"));
  try {
    rec.topic_id = store_.ensure_topic(topic).id;
  } catch (const std::invalid_argument& e) {
    throw RpcError(-32602, e.what());
  }
  rec.state = state::kStarting;
  do {
    rec.id = random_id();
  } while (store_.get_agent(rec.id));
  store_.insert_agent(rec);
  return launch(rec, params);
}

json Daemon::resume(const json& params) {
  const std::string id = require_string(params, "id");
  auto rec = store_.get_agent(id);
  if (!rec) throw RpcError(-32602, "no such agent: " + id);
  if (!state::is_terminal(rec->state)) throw RpcError(-32000, "agent " + id + " is still running");
  const std::string prompt = params.value("prompt", std::string());
  if (!prompt.empty() && rec->mode != "acp") throw RpcError(-32602, "an initial prompt needs ACP mode");
  agents_.erase(id);
  store_.begin_new_run(id);
  // Keep the previous run's raw output next to the new one.
  std::error_code ec;
  const auto log = paths_.scrollback(id);
  if (fs::exists(log, ec)) fs::rename(log, log.string() + "." + std::to_string(store::now_ms()), ec);
  if (!prompt.empty()) {
    rec->initial_prompt = prompt;
    store_.set_initial_prompt(id, prompt);
  }
  store_.add_transcript(id, "system", "revived", false);
  rec = store_.get_agent(id);
  if (!rec) throw RpcError(-32603, "agent " + id + " disappeared");
  return launch(*rec, params);
}

json Daemon::launch(const store::AgentRecord& rec, const json& params) {
  const json& argv = rec.argv;
  host::ShimSpec spec;
  spec.agent_id = rec.id;
  spec.socket_path = paths_.shim_socket(rec.id).string();
  spec.cwd = rec.cwd;
  spec.stderr_path = paths_.agent_stderr(rec.id).string();
  for (const auto& a : argv) spec.argv.push_back(a.get<std::string>());
  spec.pty = rec.mode == "raw";
  spec.rows = static_cast<std::uint16_t>(std::clamp(params.value("rows", 24), 1, 999));
  spec.cols = static_cast<std::uint16_t>(std::clamp(params.value("cols", 80), 1, 999));
  if (params.contains("env") && params["env"].is_array()) {
    for (const auto& e : params["env"]) {
      if (!e.is_string()) continue;
      const std::string s = e.get<std::string>();
      if (s.rfind("AMUX_", 0) == 0 || (spec.pty && s.rfind("TERM=", 0) == 0)) continue;
      spec.env.push_back(s);
    }
  }
  spec.env.push_back("AMUX_AGENT_ID=" + rec.id);
  spec.env.push_back("AMUX_SOCKET=" + paths_.control_socket().string());
  if (spec.pty) spec.env.push_back("TERM=xterm-256color");

  auto started = host::launch_shim(self_exe_, spec);
  if (!started.ok) {
    store_.set_state(rec.id, state::kFailed);
    store_.add_transcript(rec.id, "system", "failed to start: " + started.error, false);
    throw RpcError(-32000, "failed to start agent: " + started.error);
  }
  store_.set_pids(rec.id, started.shim_pid, started.child_pid);
  if (rec.mode == "raw") store_.set_state(rec.id, state::kWorking);
  auto stored = store_.get_agent(rec.id);
  if (!stored) throw RpcError(-32603, "agent " + rec.id + " disappeared");
  auto a = std::make_shared<Agent>(*this, *stored, /*fresh=*/true);
  agents_[rec.id] = a;
  a->start();
  spdlog::info("spawned agent {} ({}) pid {}", rec.id, rec.mode, started.child_pid);
  return a->to_json();
}

json Daemon::list_agents(bool all) {
  json out = json::array();
  for (const auto& rec : store_.list_agents(!all)) {
    auto a = agent(rec.id);
      json j = a ? a->to_json()
               : json{{"id", rec.id},     {"mode", rec.mode}, {"state", rec.state},  {"title", rec.title},
                      {"cwd", rec.cwd},   {"argv", rec.argv}, {"child_pid", rec.child_pid},
                      {"shim_pid", rec.shim_pid}, {"connected", false}, {"created_at", rec.created_at},
                      {"topic", rec.topic_id}, {"updated_at", rec.updated_at}};
    j["updated_at"] = rec.updated_at;  // the store is authoritative; the in-memory copy lags
    j["read_at"] = rec.read_at;
    j["attention"] = store_.pending(rec.id).size();
    j["summary"] = (a && rec.mode == "raw") ? last_line(a->screen_text()) : store_.last_activity(rec.id);
    out.push_back(j);
  }
  return out;
}

json Daemon::topics() {
  json out = json::array();
  const auto agents = store_.list_agents(/*live_only=*/false);
  for (const auto& t : store_.list_topics(false)) {
    int live = 0;
    int ended = 0;
    std::size_t needs = 0;
    for (const auto& a : agents) {
      if (a.topic_id != t.id) continue;
      if (state::is_terminal(a.state)) {
        ++ended;
      } else {
        ++live;
        needs += store_.pending(a.id).size();
      }
    }
    out.push_back({{"id", t.id}, {"name", t.name}, {"pinned", t.pinned}, {"live", live}, {"ended", ended},
                   {"attention", needs}});
  }
  return out;
}

json Daemon::status() {
  json counts = json::object();
  for (const auto& rec : store_.list_agents(true)) counts[rec.state] = counts.value(rec.state, 0) + 1;
  const auto uptime =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_).count();
  return {{"version", kVersion},
          {"pid", ::getpid()},
          {"uptime_s", uptime},
          {"agents", counts},
          {"clients", clients_.size()},
          {"socket", paths_.control_socket().string()}};
}

json Daemon::attention() {
  json out = json::array();
  for (const auto& p : store_.pending(std::nullopt)) {
    json options = json::array();
    if (p.params.is_object() && p.params.contains("options") && p.params["options"].is_array()) {
      for (const auto& o : p.params["options"]) {
        if (o.is_object()) {
          options.push_back({{"optionId", o.value("optionId", "")}, {"name", o.value("name", "")},
                             {"kind", o.value("kind", "")}});
        }
      }
    }
    out.push_back({{"seq", p.seq},
                   {"agent", p.agent_id},
                   {"kind", "approval"},
                   {"title", acp::describe_permission(p.params)},
                   {"options", options},
                   {"created_at", p.created_at}});
  }
  return out;
}

int run_daemon(const std::string& self_exe) {
  try {
    Paths paths = Paths::from_environment();
    paths.ensure();
    auto logger = spdlog::basic_logger_mt("amux", paths.daemon_log().string());
    logger->flush_on(spdlog::level::info);
    spdlog::set_default_logger(logger);
    asio::io_context io;
    Daemon d(io, paths, self_exe);
    d.run();
    return 0;
  } catch (const std::exception& e) {
    spdlog::error("daemon failed: {}", e.what());
    std::fprintf(stderr, "amux daemon: %s\n", e.what());
    return 1;
  }
}

}  // namespace amux::daemon

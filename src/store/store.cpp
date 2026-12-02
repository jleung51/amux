#include "store/store.hpp"

#include <SQLiteCpp/Statement.h>

#include <cctype>
#include <chrono>
#include <stdexcept>

namespace amux::store {

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

namespace {
constexpr int kSchemaVersion = 2;

const char* kSchema = R"sql(
CREATE TABLE IF NOT EXISTS agents(
  id TEXT PRIMARY KEY, mode TEXT NOT NULL, state TEXT NOT NULL, title TEXT NOT NULL DEFAULT '',
  cwd TEXT NOT NULL, argv TEXT NOT NULL, shim_pid INT NOT NULL DEFAULT 0, child_pid INT NOT NULL DEFAULT 0,
  acked INT NOT NULL DEFAULT 0, exit_status INT NULL, acp_session_id TEXT NOT NULL DEFAULT '',
  next_rpc_id INT NOT NULL DEFAULT 1, initial_prompt TEXT NOT NULL DEFAULT '',
  created_at INT NOT NULL, updated_at INT NOT NULL);
CREATE TABLE IF NOT EXISTS acp_pending(
  seq INTEGER PRIMARY KEY AUTOINCREMENT, agent_id TEXT NOT NULL REFERENCES agents(id),
  rpc_id TEXT NOT NULL, method TEXT NOT NULL, params TEXT NOT NULL, created_at INT NOT NULL,
  answered INT NOT NULL DEFAULT 0, answer TEXT NULL, answered_at INT NULL);
CREATE INDEX IF NOT EXISTS acp_pending_open ON acp_pending(answered, agent_id);
CREATE TABLE IF NOT EXISTS acp_outbound(
  agent_id TEXT NOT NULL REFERENCES agents(id), rpc_id INT NOT NULL, method TEXT NOT NULL,
  params TEXT NOT NULL, created_at INT NOT NULL, PRIMARY KEY(agent_id, rpc_id));
CREATE TABLE IF NOT EXISTS transcript(
  seq INTEGER PRIMARY KEY AUTOINCREMENT, agent_id TEXT NOT NULL REFERENCES agents(id),
  kind TEXT NOT NULL, text TEXT NOT NULL, created_at INT NOT NULL);
CREATE INDEX IF NOT EXISTS transcript_agent ON transcript(agent_id, seq);
CREATE TABLE IF NOT EXISTS events(
  seq INTEGER PRIMARY KEY AUTOINCREMENT, agent_id TEXT NOT NULL, kind TEXT NOT NULL,
  data TEXT NOT NULL, created_at INT NOT NULL);
)sql";

// Version 2: topics group sessions (design doc, "Topics and session organization").
const char* kSchemaV2 = R"sql(
CREATE TABLE IF NOT EXISTS topics(
  id TEXT PRIMARY KEY, name TEXT NOT NULL UNIQUE, pinned INT NOT NULL DEFAULT 0,
  archived INT NOT NULL DEFAULT 0, created_at INT NOT NULL);
INSERT OR IGNORE INTO topics(id, name, created_at) VALUES('general', 'general', 0);
ALTER TABLE agents ADD COLUMN topic_id TEXT NOT NULL DEFAULT 'general';
ALTER TABLE agents ADD COLUMN options TEXT NOT NULL DEFAULT '{}';
ALTER TABLE agents ADD COLUMN acp_info TEXT NOT NULL DEFAULT '{}';
ALTER TABLE agents ADD COLUMN read_at INT NOT NULL DEFAULT 0;
)sql";

AgentRecord read_agent(SQLite::Statement& q) {
  AgentRecord a;
  a.id = q.getColumn("id").getString();
  a.mode = q.getColumn("mode").getString();
  a.state = q.getColumn("state").getString();
  a.title = q.getColumn("title").getString();
  a.cwd = q.getColumn("cwd").getString();
  a.argv = nlohmann::json::parse(q.getColumn("argv").getString(), nullptr, false);
  a.shim_pid = q.getColumn("shim_pid").getInt();
  a.child_pid = q.getColumn("child_pid").getInt();
  a.acked = q.getColumn("acked").getInt64();
  if (!q.getColumn("exit_status").isNull()) a.exit_status = q.getColumn("exit_status").getInt();
  a.acp_session_id = q.getColumn("acp_session_id").getString();
  a.initial_prompt = q.getColumn("initial_prompt").getString();
  a.topic_id = q.getColumn("topic_id").getString();
  a.read_at = q.getColumn("read_at").getInt64();
  a.options = nlohmann::json::parse(q.getColumn("options").getString(), nullptr, false);
  a.acp_info = nlohmann::json::parse(q.getColumn("acp_info").getString(), nullptr, false);
  if (!a.options.is_object()) a.options = nlohmann::json::object();
  if (!a.acp_info.is_object()) a.acp_info = nlohmann::json::object();
  a.created_at = q.getColumn("created_at").getInt64();
  a.updated_at = q.getColumn("updated_at").getInt64();
  return a;
}

PendingRequest read_pending(SQLite::Statement& q) {
  PendingRequest p;
  p.seq = q.getColumn("seq").getInt64();
  p.agent_id = q.getColumn("agent_id").getString();
  p.rpc_id = nlohmann::json::parse(q.getColumn("rpc_id").getString(), nullptr, false);
  p.method = q.getColumn("method").getString();
  p.params = nlohmann::json::parse(q.getColumn("params").getString(), nullptr, false);
  p.created_at = q.getColumn("created_at").getInt64();
  return p;
}
}  // namespace

Store::Store(const std::filesystem::path& path)
    : db_(path.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE | SQLite::OPEN_FULLMUTEX) {
  db_.setBusyTimeout(5000);  // first, so a daemon that is still shutting down cannot fail us
  db_.exec("PRAGMA journal_mode=WAL");
  db_.exec("PRAGMA synchronous=NORMAL");
  db_.exec("PRAGMA foreign_keys=ON");
  migrate();
}

void Store::migrate() {
  const int version = db_.execAndGet("PRAGMA user_version").getInt();
  if (version > kSchemaVersion) throw std::runtime_error("database schema is newer than this amux binary");
  SQLite::Transaction tx(db_);
  if (version < 1) db_.exec(kSchema);
  if (version < 2) db_.exec(kSchemaV2);
  db_.exec("PRAGMA user_version=" + std::to_string(kSchemaVersion));
  tx.commit();
}

void Store::insert_agent(const AgentRecord& a) {
  SQLite::Statement q(db_,
                      "INSERT INTO agents(id, mode, state, title, cwd, argv, initial_prompt, topic_id, options, created_at, "
                      "updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)");
  const auto now = now_ms();
  q.bind(1, a.id);
  q.bind(2, a.mode);
  q.bind(3, a.state);
  q.bind(4, a.title);
  q.bind(5, a.cwd);
  q.bind(6, a.argv.dump());
  q.bind(7, a.initial_prompt);
  q.bind(8, a.topic_id.empty() ? std::string("general") : a.topic_id);
  q.bind(9, a.options.dump());
  q.bind(10, now);
  q.bind(11, now);
  q.exec();
}

std::optional<AgentRecord> Store::get_agent(const std::string& id) {
  SQLite::Statement q(db_, "SELECT * FROM agents WHERE id = ?");
  q.bind(1, id);
  if (!q.executeStep()) return std::nullopt;
  return read_agent(q);
}

std::vector<AgentRecord> Store::list_agents(bool live_only) {
  SQLite::Statement q(db_, live_only ? "SELECT * FROM agents WHERE state NOT IN ('exited','failed','lost') "
                                       "ORDER BY created_at"
                                     : "SELECT * FROM agents ORDER BY created_at");
  std::vector<AgentRecord> out;
  while (q.executeStep()) out.push_back(read_agent(q));
  return out;
}

void Store::set_state(const std::string& id, const std::string& state) {
  SQLite::Statement q(db_, "UPDATE agents SET state = ?, updated_at = ? WHERE id = ?");
  q.bind(1, state);
  q.bind(2, now_ms());
  q.bind(3, id);
  q.exec();
}

void Store::set_pids(const std::string& id, int shim_pid, int child_pid) {
  SQLite::Statement q(db_, "UPDATE agents SET shim_pid = ?, child_pid = ?, updated_at = ? WHERE id = ?");
  q.bind(1, shim_pid);
  q.bind(2, child_pid);
  q.bind(3, now_ms());
  q.bind(4, id);
  q.exec();
}

void Store::set_exit(const std::string& id, int wait_status, const std::string& state) {
  SQLite::Statement q(db_, "UPDATE agents SET exit_status = ?, state = ?, updated_at = ? WHERE id = ?");
  q.bind(1, wait_status);
  q.bind(2, state);
  q.bind(3, now_ms());
  q.bind(4, id);
  q.exec();
}

void Store::set_acked(const std::string& id, std::int64_t offset) {
  SQLite::Statement q(db_, "UPDATE agents SET acked = ? WHERE id = ?");
  q.bind(1, offset);
  q.bind(2, id);
  q.exec();
}

void Store::set_acp_session(const std::string& id, const std::string& session_id) {
  SQLite::Statement q(db_, "UPDATE agents SET acp_session_id = ?, updated_at = ? WHERE id = ?");
  q.bind(1, session_id);
  q.bind(2, now_ms());
  q.bind(3, id);
  q.exec();
}

void Store::clear_initial_prompt(const std::string& id) {
  SQLite::Statement q(db_, "UPDATE agents SET initial_prompt = '' WHERE id = ?");
  q.bind(1, id);
  q.exec();
}

void Store::mark_read(const std::string& id) {
  SQLite::Statement q(db_, "UPDATE agents SET read_at = ? WHERE id = ?");
  q.bind(1, now_ms());
  q.bind(2, id);
  q.exec();
}

void Store::set_options(const std::string& id, const nlohmann::json& options) {
  SQLite::Statement q(db_, "UPDATE agents SET options = ? WHERE id = ?");
  q.bind(1, options.dump());
  q.bind(2, id);
  q.exec();
}

void Store::set_acp_info(const std::string& id, const nlohmann::json& info) {
  SQLite::Statement q(db_, "UPDATE agents SET acp_info = ? WHERE id = ?");
  q.bind(1, info.dump());
  q.bind(2, id);
  q.exec();
}

void Store::set_initial_prompt(const std::string& id, const std::string& prompt) {
  SQLite::Statement q(db_, "UPDATE agents SET initial_prompt = ? WHERE id = ?");
  q.bind(1, prompt);
  q.bind(2, id);
  q.exec();
}

std::int64_t Store::alloc_rpc_id(const std::string& agent_id) {
  SQLite::Statement q(db_, "UPDATE agents SET next_rpc_id = next_rpc_id + 1 WHERE id = ? RETURNING next_rpc_id - 1");
  q.bind(1, agent_id);
  if (!q.executeStep()) throw std::runtime_error("unknown agent " + agent_id);
  return q.getColumn(0).getInt64();
}

void Store::add_outbound(const OutboundRequest& r) {
  SQLite::Statement q(db_, "INSERT INTO acp_outbound(agent_id, rpc_id, method, params, created_at) VALUES(?,?,?,?,?)");
  q.bind(1, r.agent_id);
  q.bind(2, r.rpc_id);
  q.bind(3, r.method);
  q.bind(4, r.params.dump());
  q.bind(5, now_ms());
  q.exec();
}

std::optional<OutboundRequest> Store::take_outbound(const std::string& agent_id, std::int64_t rpc_id) {
  SQLite::Statement q(db_, "DELETE FROM acp_outbound WHERE agent_id = ? AND rpc_id = ? RETURNING method, params");
  q.bind(1, agent_id);
  q.bind(2, rpc_id);
  if (!q.executeStep()) return std::nullopt;
  OutboundRequest r;
  r.agent_id = agent_id;
  r.rpc_id = rpc_id;
  r.method = q.getColumn(0).getString();
  r.params = nlohmann::json::parse(q.getColumn(1).getString(), nullptr, false);
  return r;
}

std::vector<OutboundRequest> Store::outbound(const std::string& agent_id) {
  SQLite::Statement q(db_, "SELECT rpc_id, method, params FROM acp_outbound WHERE agent_id = ? ORDER BY rpc_id");
  q.bind(1, agent_id);
  std::vector<OutboundRequest> out;
  while (q.executeStep()) {
    OutboundRequest r;
    r.agent_id = agent_id;
    r.rpc_id = q.getColumn(0).getInt64();
    r.method = q.getColumn(1).getString();
    r.params = nlohmann::json::parse(q.getColumn(2).getString(), nullptr, false);
    out.push_back(std::move(r));
  }
  return out;
}

std::int64_t Store::add_pending(const PendingRequest& r) {
  SQLite::Statement q(db_, "INSERT INTO acp_pending(agent_id, rpc_id, method, params, created_at) VALUES(?,?,?,?,?)");
  q.bind(1, r.agent_id);
  q.bind(2, r.rpc_id.dump());
  q.bind(3, r.method);
  q.bind(4, r.params.dump());
  q.bind(5, now_ms());
  q.exec();
  return db_.getLastInsertRowid();
}

std::vector<PendingRequest> Store::pending(const std::optional<std::string>& agent_id) {
  SQLite::Statement q(db_, agent_id ? "SELECT * FROM acp_pending WHERE answered = 0 AND agent_id = ? ORDER BY seq"
                                    : "SELECT * FROM acp_pending WHERE answered = 0 ORDER BY seq");
  if (agent_id) q.bind(1, *agent_id);
  std::vector<PendingRequest> out;
  while (q.executeStep()) out.push_back(read_pending(q));
  return out;
}

std::optional<PendingRequest> Store::get_pending(std::int64_t seq) {
  SQLite::Statement q(db_, "SELECT * FROM acp_pending WHERE seq = ? AND answered = 0");
  q.bind(1, seq);
  if (!q.executeStep()) return std::nullopt;
  return read_pending(q);
}

void Store::resolve_pending(std::int64_t seq, const nlohmann::json& answer) {
  SQLite::Statement q(db_, "UPDATE acp_pending SET answered = 1, answer = ?, answered_at = ? WHERE seq = ?");
  q.bind(1, answer.dump());
  q.bind(2, now_ms());
  q.bind(3, seq);
  q.exec();
}

void Store::add_transcript(const std::string& agent_id, const std::string& kind, const std::string& text,
                           bool merge_with_previous) {
  if (merge_with_previous) {
    SQLite::Statement last(db_, "SELECT seq, kind FROM transcript WHERE agent_id = ? ORDER BY seq DESC LIMIT 1");
    last.bind(1, agent_id);
    if (last.executeStep() && last.getColumn(1).getString() == kind) {
      SQLite::Statement upd(db_, "UPDATE transcript SET text = text || ? WHERE seq = ?");
      upd.bind(1, text);
      upd.bind(2, last.getColumn(0).getInt64());
      upd.exec();
      return;
    }
  }
  SQLite::Statement q(db_, "INSERT INTO transcript(agent_id, kind, text, created_at) VALUES(?,?,?,?)");
  q.bind(1, agent_id);
  q.bind(2, kind);
  q.bind(3, text);
  q.bind(4, now_ms());
  q.exec();
}

std::vector<TranscriptEntry> Store::transcript(const std::string& agent_id, std::int64_t after_seq) {
  SQLite::Statement q(db_, "SELECT seq, kind, text, created_at FROM transcript WHERE agent_id = ? AND seq > ? ORDER BY seq");
  q.bind(1, agent_id);
  q.bind(2, after_seq);
  std::vector<TranscriptEntry> out;
  while (q.executeStep()) {
    TranscriptEntry e;
    e.seq = q.getColumn(0).getInt64();
    e.agent_id = agent_id;
    e.kind = q.getColumn(1).getString();
    e.text = q.getColumn(2).getString();
    e.created_at = q.getColumn(3).getInt64();
    out.push_back(std::move(e));
  }
  return out;
}

void Store::add_event(const std::string& agent_id, const std::string& kind, const nlohmann::json& data) {
  SQLite::Statement q(db_, "INSERT INTO events(agent_id, kind, data, created_at) VALUES(?,?,?,?)");
  q.bind(1, agent_id);
  q.bind(2, kind);
  q.bind(3, data.dump());
  q.bind(4, now_ms());
  q.exec();
}

// ---------------------------------------------------------------------------
// Topics, revival and search
// ---------------------------------------------------------------------------

namespace {
TopicRecord read_topic(SQLite::Statement& q) {
  TopicRecord t;
  t.id = q.getColumn("id").getString();
  t.name = q.getColumn("name").getString();
  t.pinned = q.getColumn("pinned").getInt() != 0;
  t.archived = q.getColumn("archived").getInt() != 0;
  t.created_at = q.getColumn("created_at").getInt64();
  return t;
}
}  // namespace

std::string topic_id_for(const std::string& name) {
  std::string id;
  for (char c : name) {
    const auto u = static_cast<unsigned char>(c);
    if (std::isalnum(u)) {
      id += static_cast<char>(std::tolower(u));
    } else if (!id.empty() && id.back() != '-') {
      id += '-';
    }
  }
  while (!id.empty() && id.back() == '-') id.pop_back();
  return id;
}

TopicRecord Store::ensure_topic(const std::string& name) {
  const std::string id = topic_id_for(name);
  if (id.empty() || id.size() > 64) throw std::invalid_argument("invalid topic name: " + name);
  SQLite::Statement ins(db_, "INSERT OR IGNORE INTO topics(id, name, created_at) VALUES(?,?,?)");
  ins.bind(1, id);
  ins.bind(2, name);
  ins.bind(3, now_ms());
  ins.exec();
  auto topic = get_topic(id);
  if (!topic) throw std::runtime_error("topic " + id + " was not stored");
  return *topic;
}

std::optional<TopicRecord> Store::get_topic(const std::string& id) {
  SQLite::Statement q(db_, "SELECT * FROM topics WHERE id = ?");
  q.bind(1, id);
  if (!q.executeStep()) return std::nullopt;
  return read_topic(q);
}

std::vector<TopicRecord> Store::list_topics(bool include_archived) {
  SQLite::Statement q(db_, include_archived ? "SELECT * FROM topics ORDER BY pinned DESC, name"
                                            : "SELECT * FROM topics WHERE archived = 0 ORDER BY pinned DESC, name");
  std::vector<TopicRecord> out;
  while (q.executeStep()) out.push_back(read_topic(q));
  return out;
}

void Store::set_topic_flags(const std::string& id, std::optional<bool> pinned, std::optional<bool> archived) {
  if (pinned) {
    SQLite::Statement q(db_, "UPDATE topics SET pinned = ? WHERE id = ?");
    q.bind(1, *pinned ? 1 : 0);
    q.bind(2, id);
    q.exec();
  }
  if (archived) {
    SQLite::Statement q(db_, "UPDATE topics SET archived = ? WHERE id = ?");
    q.bind(1, *archived ? 1 : 0);
    q.bind(2, id);
    q.exec();
  }
}

void Store::move_agent(const std::string& agent_id, const std::string& topic_id) {
  SQLite::Statement q(db_, "UPDATE agents SET topic_id = ?, updated_at = ? WHERE id = ?");
  q.bind(1, topic_id);
  q.bind(2, now_ms());
  q.bind(3, agent_id);
  q.exec();
}

void Store::begin_new_run(const std::string& agent_id) {
  SQLite::Statement q(db_,
                      "UPDATE agents SET state = 'starting', acked = 0, exit_status = NULL, shim_pid = 0, "
                      "child_pid = 0, updated_at = ? WHERE id = ?");
  q.bind(1, now_ms());
  q.bind(2, agent_id);
  q.exec();
  SQLite::Statement del(db_, "DELETE FROM acp_outbound WHERE agent_id = ?");
  del.bind(1, agent_id);
  del.exec();
}

std::vector<SearchHit> Store::search(const std::string& query, std::size_t limit) {
  std::string pattern = "%";
  for (char c : query) {
    if (c == '%' || c == '_' || c == '\\') pattern += '\\';
    pattern += c;
  }
  pattern += '%';
  SQLite::Statement q(db_,
                      "SELECT a.id, a.title, a.state, a.topic_id, a.updated_at, "
                      "(SELECT t.text FROM transcript t WHERE t.agent_id = a.id AND t.text LIKE ?1 ESCAPE '\\' "
                      " ORDER BY t.seq DESC LIMIT 1) AS hit "
                      "FROM agents a WHERE a.title LIKE ?1 ESCAPE '\\' OR hit IS NOT NULL "
                      "ORDER BY a.updated_at DESC LIMIT ?2");
  q.bind(1, pattern);
  q.bind(2, static_cast<std::int64_t>(limit));
  std::vector<SearchHit> out;
  while (q.executeStep()) {
    SearchHit h;
    h.agent_id = q.getColumn(0).getString();
    h.title = q.getColumn(1).getString();
    h.state = q.getColumn(2).getString();
    h.topic_id = q.getColumn(3).getString();
    h.updated_at = q.getColumn(4).getInt64();
    h.snippet = q.getColumn(5).isNull() ? std::string() : q.getColumn(5).getString();
    out.push_back(std::move(h));
  }
  return out;
}

std::string Store::last_activity(const std::string& agent_id) {
  SQLite::Statement q(db_,
                      "SELECT text FROM transcript WHERE agent_id = ? "
                      "ORDER BY kind IN ('agent','tool','permission','plan') DESC, seq DESC LIMIT 1");
  q.bind(1, agent_id);
  if (!q.executeStep()) return {};
  return q.getColumn(0).getString();
}

}  // namespace amux::store

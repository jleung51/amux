#include "acp/acp.hpp"

namespace amux::acp {

namespace {
std::string str_or(const json& j, const char* key, std::string fallback = {}) {
  if (j.is_object()) {
    auto it = j.find(key);
    if (it != j.end() && it->is_string()) return it->get<std::string>();
  }
  return fallback;
}

// Extracts text from an ACP content block, or a short placeholder.
std::string content_text(const json& block) {
  if (!block.is_object()) return {};
  const std::string type = str_or(block, "type");
  if (type == "text") return str_or(block, "text");
  if (type == "resource_link") return "[" + str_or(block, "name", "resource") + "]";
  if (type.empty()) return {};
  return "[" + type + "]";
}

bool valid_id(const json& id) { return id.is_number_integer() || id.is_string(); }
}  // namespace

Message classify(std::string_view line) {
  Message m;
  json j = json::parse(line, nullptr, /*allow_exceptions=*/false);
  if (!j.is_object()) return m;
  auto method = j.find("method");
  auto id = j.find("id");
  const bool has_id = id != j.end() && valid_id(*id);
  if (method != j.end()) {
    if (!method->is_string()) return m;
    m.method = method->get<std::string>();
    auto params = j.find("params");
    m.params = params != j.end() ? *params : json::object();
    if (has_id) {
      m.kind = Kind::Request;
      m.id = *id;
    } else {
      m.kind = Kind::Notification;
    }
    return m;
  }
  if (has_id) {
    auto result = j.find("result");
    auto error = j.find("error");
    if (result != j.end()) {
      m.kind = Kind::Response;
      m.id = *id;
      m.result = *result;
    } else if (error != j.end() && error->is_object()) {
      m.kind = Kind::Response;
      m.id = *id;
      m.error = *error;
    }
  }
  return m;
}

std::string encode(const json& message) {
  std::string s = message.dump(-1, ' ', false, json::error_handler_t::replace);
  s += '\n';
  return s;
}

json make_request(std::int64_t id, std::string_view method, json params) {
  return {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}};
}

json make_response(const json& id, json result) {
  return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

json make_error(const json& id, int code, std::string_view message) {
  return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

json initialize_params() {
  return {
      {"protocolVersion", kProtocolVersion},
      {"clientCapabilities",
       {{"fs", {{"readTextFile", false}, {"writeTextFile", false}}}, {"terminal", false}}},
      {"clientInfo", {{"name", "amux"}, {"version", "0.0.1"}}},
  };
}

json new_session_params(const std::string& cwd) {
  // ADR-10: the amux MCP server is added here once it exists (M3).
  return {{"cwd", cwd}, {"mcpServers", json::array()}};
}

json load_session_params(const std::string& session_id, const std::string& cwd) {
  return {{"sessionId", session_id}, {"cwd", cwd}, {"mcpServers", json::array()}};
}

json prompt_params(const std::string& session_id, const std::string& text) {
  return {{"sessionId", session_id}, {"prompt", json::array({{{"type", "text"}, {"text", text}}})}};
}

std::optional<std::string> pick_option(const json& request_params, Decision decision) {
  if (!request_params.is_object()) return std::nullopt;
  auto options = request_params.find("options");
  if (options == request_params.end() || !options->is_array()) return std::nullopt;
  const char* preferred[2];
  switch (decision) {
    case Decision::AllowOnce:
      preferred[0] = "allow_once";
      preferred[1] = "allow_always";
      break;
    case Decision::AllowAlways:
      preferred[0] = "allow_always";
      preferred[1] = "allow_once";
      break;
    case Decision::Reject:
      preferred[0] = "reject_once";
      preferred[1] = "reject_always";
      break;
  }
  for (const char* kind : preferred) {
    for (const auto& opt : *options) {
      if (str_or(opt, "kind") == kind) {
        std::string id = str_or(opt, "optionId");
        if (!id.empty()) return id;
      }
    }
  }
  return std::nullopt;
}

json permission_selected(const std::string& option_id) {
  return {{"outcome", {{"outcome", "selected"}, {"optionId", option_id}}}};
}

json permission_cancelled() { return {{"outcome", {{"outcome", "cancelled"}}}}; }

std::string describe_permission(const json& request_params) {
  if (!request_params.is_object()) return "permission requested";
  auto tc = request_params.find("toolCall");
  if (tc != request_params.end() && tc->is_object()) {
    std::string title = str_or(*tc, "title");
    if (!title.empty()) return title;
    std::string kind = str_or(*tc, "kind");
    if (!kind.empty()) return kind;
  }
  return "permission requested";
}

std::optional<TranscriptText> describe_update(const json& params) {
  if (!params.is_object()) return std::nullopt;
  auto upd = params.find("update");
  if (upd == params.end() || !upd->is_object()) return std::nullopt;
  const std::string type = str_or(*upd, "sessionUpdate");
  auto content = upd->find("content");
  if (type == "agent_message_chunk" && content != upd->end())
    return TranscriptText{"agent", content_text(*content), true};
  if (type == "agent_thought_chunk" && content != upd->end())
    return TranscriptText{"thought", content_text(*content), true};
  if (type == "user_message_chunk" && content != upd->end())
    return TranscriptText{"user", content_text(*content), true};
  if (type == "tool_call") {
    std::string status = str_or(*upd, "status", "pending");
    return TranscriptText{"tool", str_or(*upd, "title", "tool call") + " (" + status + ")", false};
  }
  if (type == "tool_call_update") {
    std::string status = str_or(*upd, "status");
    if (status.empty()) return std::nullopt;
    std::string title = str_or(*upd, "title", str_or(*upd, "toolCallId", "tool call"));
    return TranscriptText{"tool", title + " (" + status + ")", false};
  }
  if (type == "plan") {
    auto entries = upd->find("entries");
    if (entries == upd->end() || !entries->is_array()) return std::nullopt;
    std::string text;
    for (const auto& e : *entries) {
      text += "[" + str_or(e, "status", "pending") + "] " + str_or(e, "content") + "\n";
    }
    return TranscriptText{"plan", text, false};
  }
  return std::nullopt;  // mode, command and other updates are not transcript text
}

void LineSplitter::feed(std::span<const std::uint8_t> bytes, const Callback& cb) {
  std::uint64_t offset = start_ + buf_.size();
  for (std::uint8_t byte : bytes) {
    ++offset;
    if (byte == '\n') {
      if (discarding_) {
        discarding_ = false;
        ++dropped_;
      } else {
        std::string_view line(buf_);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        cb(line, offset);
      }
      buf_.clear();
      start_ = offset;
      continue;
    }
    if (discarding_) {
      start_ = offset;
      continue;
    }
    buf_.push_back(static_cast<char>(byte));
    if (buf_.size() > max_line_) {
      buf_.clear();
      discarding_ = true;
      start_ = offset;
    }
  }
}

}  // namespace amux::acp

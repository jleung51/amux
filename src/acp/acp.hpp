// Agent Client Protocol helpers (ADR-5). amux is the ACP client; agents speak
// newline-delimited JSON-RPC 2.0 on stdio. These functions are pure so they
// can be unit tested and fuzzed.
#pragma once

#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace amux::acp {

using json = nlohmann::json;

inline constexpr int kProtocolVersion = 1;

enum class Kind { Request, Notification, Response, Invalid };

struct Message {
  Kind kind = Kind::Invalid;
  json id;  // null for notifications
  std::string method;
  json params;
  json result;
  json error;  // set for error responses
};

// Parses one line of agent output. Never throws.
Message classify(std::string_view line);

std::string encode(const json& message);  // serialized message plus '\n'
json make_request(std::int64_t id, std::string_view method, json params);
json make_response(const json& id, json result);
json make_error(const json& id, int code, std::string_view message);

json initialize_params();
json new_session_params(const std::string& cwd);
json load_session_params(const std::string& session_id, const std::string& cwd);
json prompt_params(const std::string& session_id, const std::string& text);

// Permission requests: choose which of the agent's offered options to send.
enum class Decision { AllowOnce, AllowAlways, Reject };
std::optional<std::string> pick_option(const json& request_params, Decision decision);
json permission_selected(const std::string& option_id);
json permission_cancelled();
std::string describe_permission(const json& request_params);

// A session/update notification rendered for the transcript.
struct TranscriptText {
  std::string kind;  // agent, thought, tool, plan, user
  std::string text;
  bool merge = false;  // append to the previous entry of the same kind
};
std::optional<TranscriptText> describe_update(const json& notification_params);

// Splits a byte stream into lines, reporting the stream offset just past
// each line's newline. Lines longer than `max_line` are dropped.
class LineSplitter {
 public:
  using Callback = std::function<void(std::string_view line, std::uint64_t end_offset)>;

  explicit LineSplitter(std::size_t max_line = 32UL * 1024 * 1024) : max_line_(max_line) {}

  void reset(std::uint64_t offset) {
    buf_.clear();
    start_ = offset;
    discarding_ = false;
  }
  // Bytes must follow on directly from the data fed so far.
  void feed(std::span<const std::uint8_t> bytes, const Callback& cb);
  std::uint64_t pending_start() const { return start_; }
  std::size_t dropped_lines() const { return dropped_; }

 private:
  std::string buf_;
  std::uint64_t start_ = 0;  // stream offset of buf_[0]
  std::size_t max_line_;
  bool discarding_ = false;
  std::size_t dropped_ = 0;
};

}  // namespace amux::acp

// Scripted ACP agent for tests. Speaks newline-delimited JSON-RPC on stdio.
//
// Prompt text controls behavior:
//   contains "permission"  ask for permission before finishing the turn
//   contains "exit"        exit with status 0 after the turn
// FAKE_AGENT_LOAD=1 advertises loadSession; session/load replays one message.
// FAKE_AGENT_LOG, if set, names a file that receives every line read.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

using json = nlohmann::json;

namespace {
std::ofstream g_log;

void send(const json& j) {
  std::cout << j.dump() << "\n";
  std::cout.flush();
}

void chunk(const std::string& text) {
  send({{"jsonrpc", "2.0"},
        {"method", "session/update"},
        {"params",
         {{"sessionId", "fake-1"},
          {"update", {{"sessionUpdate", "agent_message_chunk"}, {"content", {{"type", "text"}, {"text", text}}}}}}}});
}

std::optional<json> read_message() {
  std::string line;
  while (std::getline(std::cin, line)) {
    if (g_log.is_open()) g_log << line << std::endl;
    json j = json::parse(line, nullptr, false);
    if (j.is_object()) return j;
  }
  return std::nullopt;
}
}  // namespace

int main() {
  if (const char* path = std::getenv("FAKE_AGENT_LOG")) g_log.open(path, std::ios::app);
  int perm_seq = 0;
  while (auto msg = read_message()) {
    const std::string method = msg->value("method", "");
    const json id = msg->contains("id") ? (*msg)["id"] : json();
    if (method == "initialize") {
      const bool can_load = std::getenv("FAKE_AGENT_LOAD") != nullptr;
      send({{"jsonrpc", "2.0"},
            {"id", id},
            {"result", {{"protocolVersion", 1}, {"agentCapabilities", {{"loadSession", can_load}}}}}});
    } else if (method == "session/load") {
      chunk("REPLAYED HISTORY");  // a client must not show this twice
      send({{"jsonrpc", "2.0"}, {"id", id}, {"result", nullptr}});
    } else if (method == "session/new") {
      send({{"jsonrpc", "2.0"},
            {"id", id},
            {"result",
             {{"sessionId", "fake-1"},
              {"modes",
               {{"currentModeId", "default"},
                {"availableModes", json::array({{{"id", "default"}, {"name", "Default"}},
                                                {{"id", "plan"}, {"name", "Plan"}}})}}},
              {"models",
               {{"currentModelId", "small"},
                {"availableModels", json::array({{{"modelId", "small"}, {"name", "Small"}},
                                                 {{"modelId", "large"}, {"name", "Large"}}})}}}}}});
    } else if (method == "session/set_mode" || method == "session/set_model") {
      send({{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}});
    } else if (method == "session/prompt") {
      std::string text = (*msg)["params"]["prompt"][0].value("text", "");
      chunk("Working on: " + text);
      if (text.find("permission") != std::string::npos) {
        const std::string perm_id = "perm-" + std::to_string(++perm_seq);
        send({{"jsonrpc", "2.0"},
              {"id", perm_id},
              {"method", "session/request_permission"},
              {"params",
               {{"sessionId", "fake-1"},
                {"toolCall", {{"toolCallId", "call-1"}, {"title", "Run tests"}, {"kind", "execute"}}},
                {"options",
                 json::array({{{"optionId", "allow"}, {"name", "Allow"}, {"kind", "allow_once"}},
                              {{"optionId", "always"}, {"name", "Always allow"}, {"kind", "allow_always"}},
                              {{"optionId", "reject"}, {"name", "Reject"}, {"kind", "reject_once"}}})}}}});
        // Wait for the answer to this exact request id.
        for (;;) {
          auto reply = read_message();
          if (!reply) return 1;
          if (reply->contains("id") && (*reply)["id"] == perm_id && reply->contains("result")) {
            const json& outcome = (*reply)["result"]["outcome"];
            if (outcome.value("outcome", "") == "selected") {
              chunk(" approved: " + outcome.value("optionId", ""));
            } else {
              chunk(" cancelled");
            }
            break;
          }
        }
      }
      send({{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"stopReason", "end_turn"}}}});
      if (text.find("exit") != std::string::npos) return 0;
    } else if (!id.is_null() && !method.empty()) {
      send({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32601}, {"message", "not implemented"}}}});
    }
  }
  return 0;
}

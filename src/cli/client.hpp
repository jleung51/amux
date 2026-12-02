// Blocking client for the daemon's control socket (used by the CLI).
#pragma once

#include <cstdint>
#include <deque>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace amux::cli {

using json = nlohmann::json;

class RpcFailure : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct Frame {
  std::uint8_t channel = 0;
  std::string payload;
};

class Client {
 public:
  // Returns nullopt if no daemon is listening at `socket_path`.
  static std::optional<Client> connect(const std::string& socket_path);

  Client(Client&& other) noexcept;
  Client& operator=(Client&& other) noexcept;
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  ~Client();

  // Sends a request and waits for its response. Frames that arrive in the
  // meantime are queued for next_frame(). Throws RpcFailure on an error reply.
  json call(const std::string& method, const json& params = json::object());
  // Sends a request without waiting; returns its id.
  std::int64_t send_request(const std::string& method, const json& params);
  // Sends a JSON-RPC notification (no reply).
  void notify(const std::string& method, const json& params);
  void send_frame(std::uint8_t channel, std::string_view payload);
  // Next frame from the queue or the socket; nullopt when the daemon closes
  // the connection. With `timeout_ms` >= 0, also returns nullopt on timeout.
  std::optional<Frame> next_frame(int timeout_ms = -1);
  bool has_queued() const { return !queued_.empty(); }
  bool closed() const { return closed_; }
  int fd() const { return fd_; }

 private:
  explicit Client(int fd) : fd_(fd) {}
  std::optional<Frame> read_frame(int timeout_ms);

  int fd_ = -1;
  std::vector<std::uint8_t> buf_;
  std::deque<Frame> queued_;
  std::int64_t next_id_ = 1;
  bool closed_ = false;
};

}  // namespace amux::cli

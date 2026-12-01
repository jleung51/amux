#include "cli/client.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "proto/wire.hpp"

namespace amux::cli {

std::optional<Client> Client::connect(const std::string& socket_path) {
  sockaddr_un addr{};
  if (socket_path.size() >= sizeof addr.sun_path) return std::nullopt;
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return std::nullopt;
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    ::close(fd);
    return std::nullopt;
  }
  return Client(fd);
}

Client::Client(Client&& other) noexcept
    : fd_(other.fd_),
      buf_(std::move(other.buf_)),
      queued_(std::move(other.queued_)),
      next_id_(other.next_id_),
      closed_(other.closed_) {
  other.fd_ = -1;
}

Client& Client::operator=(Client&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = other.fd_;
    buf_ = std::move(other.buf_);
    queued_ = std::move(other.queued_);
    next_id_ = other.next_id_;
    closed_ = other.closed_;
    other.fd_ = -1;
  }
  return *this;
}

Client::~Client() {
  if (fd_ >= 0) ::close(fd_);
}

void Client::send_frame(std::uint8_t channel, std::string_view payload) {
  std::vector<std::uint8_t> f(proto::kClientHeaderSize + payload.size());
  proto::put_client_header(f.data(), channel, static_cast<std::uint32_t>(payload.size()));
  std::memcpy(f.data() + proto::kClientHeaderSize, payload.data(), payload.size());
  const std::uint8_t* p = f.data();
  std::size_t n = f.size();
  while (n > 0) {
    ssize_t w = ::send(fd_, p, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) throw RpcFailure("connection to daemon lost");
    p += w;
    n -= static_cast<std::size_t>(w);
  }
}

std::int64_t Client::send_request(const std::string& method, const json& params) {
  const std::int64_t id = next_id_++;
  json req = {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
  send_frame(proto::kControlChannel, req.dump());
  return id;
}

void Client::notify(const std::string& method, const json& params) {
  json req = {{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
  send_frame(proto::kControlChannel, req.dump());
}

json Client::call(const std::string& method, const json& params) {
  const std::int64_t id = send_request(method, params);
  std::deque<Frame> others;
  for (;;) {
    auto f = read_frame(-1);
    if (!f) throw RpcFailure("daemon closed the connection");
    if (f->channel == proto::kControlChannel) {
      json msg = json::parse(f->payload, nullptr, false);
      if (msg.is_object() && msg.contains("id") && msg["id"] == id) {
        for (auto& o : others) queued_.push_back(std::move(o));
        if (msg.contains("error")) {
          throw RpcFailure(msg["error"].value("message", std::string("request failed")));
        }
        return msg.value("result", json::object());
      }
    }
    others.push_back(std::move(*f));
  }
}

std::optional<Frame> Client::next_frame(int timeout_ms) {
  if (!queued_.empty()) {
    Frame f = std::move(queued_.front());
    queued_.pop_front();
    return f;
  }
  return read_frame(timeout_ms);
}

std::optional<Frame> Client::read_frame(int timeout_ms) {
  for (;;) {
    auto d = proto::decode_client_frame(buf_);
    if (d.status == proto::DecodeStatus::TooLarge) throw RpcFailure("oversized frame from daemon");
    if (d.status == proto::DecodeStatus::Ok) {
      Frame f{d.frame.channel, std::string(proto::as_string_view(d.frame.payload))};
      buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(d.consumed));
      return f;
    }
    if (timeout_ms >= 0) {
      pollfd pfd{fd_, POLLIN, 0};
      int rc = ::poll(&pfd, 1, timeout_ms);
      if (rc < 0 && errno == EINTR) continue;
      if (rc == 0) return std::nullopt;
    }
    std::uint8_t tmp[64 * 1024];
    ssize_t n = ::read(fd_, tmp, sizeof tmp);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      closed_ = true;
      return std::nullopt;
    }
    buf_.insert(buf_.end(), tmp, tmp + n);
  }
}

}  // namespace amux::cli

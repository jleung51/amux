#include "host/shim_launcher.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "proto/wire.hpp"

namespace amux::host {
namespace {

void add_field(std::vector<std::uint8_t>& out, std::string_view key, std::string_view value) {
  const std::size_t len = key.size() + 1 + value.size();
  const std::size_t at = out.size();
  out.resize(at + proto::kShimHeaderSize + len);
  proto::put_shim_header(out.data() + at, proto::ShimMsg::SpecField, static_cast<std::uint32_t>(len));
  std::memcpy(out.data() + at + proto::kShimHeaderSize, key.data(), key.size());
  out[at + proto::kShimHeaderSize + key.size()] = 0;
  std::memcpy(out.data() + at + proto::kShimHeaderSize + key.size() + 1, value.data(), value.size());
}

bool write_all(int fd, const std::uint8_t* p, std::size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    p += w;
    n -= static_cast<std::size_t>(w);
  }
  return true;
}
}  // namespace

ShimStarted launch_shim(const std::string& self_exe, const ShimSpec& spec, int timeout_ms) {
  ShimStarted result;
  std::vector<std::uint8_t> frames;
  add_field(frames, "id", spec.agent_id);
  add_field(frames, "socket", spec.socket_path);
  add_field(frames, "cwd", spec.cwd);
  add_field(frames, "stderr", spec.stderr_path);
  add_field(frames, "transport", spec.pty ? "pty" : "stdio");
  add_field(frames, "rows", std::to_string(spec.rows));
  add_field(frames, "cols", std::to_string(spec.cols));
  for (const auto& a : spec.argv) add_field(frames, "arg", a);
  for (const auto& e : spec.env) add_field(frames, "env", e);
  add_field(frames, "end", "");

  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
    result.error = std::strerror(errno);
    return result;
  }

  pid_t pid = fork();
  if (pid < 0) {
    result.error = std::strerror(errno);
    close(sv[0]);
    close(sv[1]);
    return result;
  }
  if (pid == 0) {
    // Child: put the spec socket on fd 3 and drop every other inherited fd.
    if (sv[1] != 3) {
      dup2(sv[1], 3);
    } else {
      fcntl(3, F_SETFD, 0);
    }
    syscall(SYS_close_range, 4U, ~0U, 0U);
    const char* argv[] = {self_exe.c_str(), "shim", "--spec-fd", "3", nullptr};
    execv(self_exe.c_str(), const_cast<char* const*>(argv));
    _exit(127);
  }

  close(sv[1]);
  const bool sent = write_all(sv[0], frames.data(), frames.size());
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  if (!sent) {
    result.error = "shim did not accept its spec";
    close(sv[0]);
    return result;
  }

  std::vector<std::uint8_t> buf;
  std::uint8_t tmp[1024];
  for (;;) {
    auto d = proto::decode_shim_frame(buf);
    if (d.status == proto::DecodeStatus::Ok && d.frame.type == proto::ShimMsg::Ready && d.frame.payload.size() >= 9) {
      const auto& p = d.frame.payload;
      result.ok = p[0] != 0;
      result.shim_pid = static_cast<int>(proto::get_u32(p.data() + 1));
      result.child_pid = static_cast<int>(proto::get_u32(p.data() + 5));
      result.error.assign(reinterpret_cast<const char*>(p.data() + 9), p.size() - 9);
      break;
    }
    if (d.status != proto::DecodeStatus::NeedMore) {
      result.error = "malformed reply from shim";
      break;
    }
    pollfd pfd{sv[0], POLLIN, 0};
    int rc = poll(&pfd, 1, timeout_ms);
    if (rc < 0 && errno == EINTR) continue;
    if (rc <= 0) {
      result.error = "timed out waiting for shim";
      break;
    }
    ssize_t n = read(sv[0], tmp, sizeof tmp);
    if (n <= 0) {
      result.error = "shim exited before starting the agent";
      break;
    }
    buf.insert(buf.end(), tmp, tmp + n);
  }
  close(sv[0]);
  return result;
}

}  // namespace amux::host

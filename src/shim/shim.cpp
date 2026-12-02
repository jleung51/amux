// Built with -fno-exceptions and without Asio. Only poll(2) and buffers that
// are allocated once at startup. Keep this file small and boring: if the shim
// crashes, its agent dies.
#include "shim/shim.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "proto/wire.hpp"
#include "shim/ring.hpp"

extern char** environ;

namespace amux::shim {
namespace {

using proto::ShimMsg;

struct Spec {
  std::string id;
  std::string socket_path;
  std::string cwd;
  std::string stderr_path;
  std::vector<std::string> argv;
  std::vector<std::string> env;
  bool pty = true;
  std::uint16_t rows = 24;
  std::uint16_t cols = 80;
  std::size_t ring = 256UL * 1024;
  long orphan_timeout_s = 24L * 3600;
};

bool parse_number(std::string_view s, long& out) {
  if (s.empty() || s.size() > 12) return false;
  long v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  out = v;
  return true;
}

bool apply_field(Spec& spec, std::string_view key, std::string_view value) {
  long n = 0;
  if (key == "id") spec.id = value;
  else if (key == "socket") spec.socket_path = value;
  else if (key == "cwd") spec.cwd = value;
  else if (key == "stderr") spec.stderr_path = value;
  else if (key == "arg") spec.argv.emplace_back(value);
  else if (key == "env") spec.env.emplace_back(value);
  else if (key == "transport") spec.pty = (value == "pty");
  else if (key == "rows" && parse_number(value, n) && n > 0 && n < 1000) spec.rows = static_cast<std::uint16_t>(n);
  else if (key == "cols" && parse_number(value, n) && n > 0 && n < 1000) spec.cols = static_cast<std::uint16_t>(n);
  else if (key == "ring" && parse_number(value, n) && n >= 4096 && n <= (64L << 20)) spec.ring = static_cast<std::size_t>(n);
  else if (key == "orphan_timeout" && parse_number(value, n)) spec.orphan_timeout_s = n;
  else return false;
  return true;
}

// Reads SpecField frames until a field named "end" arrives.
bool read_spec(int fd, Spec& spec) {
  std::vector<std::uint8_t> buf;
  std::uint8_t tmp[4096];
  for (;;) {
    for (;;) {
      auto d = proto::decode_shim_frame(buf);
      if (d.status == proto::DecodeStatus::TooLarge) return false;
      if (d.status == proto::DecodeStatus::NeedMore) break;
      if (d.frame.type != ShimMsg::SpecField) return false;
      std::string_view f = proto::as_string_view(d.frame.payload);
      auto nul = f.find('\0');
      if (nul == std::string_view::npos) return false;
      std::string_view key = f.substr(0, nul);
      if (key == "end") return !spec.argv.empty() && !spec.socket_path.empty();
      if (!apply_field(spec, key, f.substr(nul + 1))) return false;
      buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(d.consumed));
    }
    ssize_t n = read(fd, tmp, sizeof tmp);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    buf.insert(buf.end(), tmp, tmp + n);
  }
}

void write_all(int fd, const std::uint8_t* p, std::size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return;
    p += w;
    n -= static_cast<std::size_t>(w);
  }
}

void report_ready(int fd, bool ok, pid_t child, std::string_view message) {
  std::vector<std::uint8_t> f(proto::kShimHeaderSize + 9 + message.size());
  proto::put_shim_header(f.data(), ShimMsg::Ready, static_cast<std::uint32_t>(9 + message.size()));
  f[5] = ok ? 1 : 0;
  proto::put_u32(f.data() + 6, static_cast<std::uint32_t>(getpid()));
  proto::put_u32(f.data() + 10, static_cast<std::uint32_t>(child));
  std::memcpy(f.data() + 14, message.data(), message.size());
  write_all(fd, f.data(), f.size());
}

void set_nonblocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

void reset_child_signals() {
  struct sigaction sa {};
  sa.sa_handler = SIG_DFL;
  for (int s = 1; s < NSIG; ++s) sigaction(s, &sa, nullptr);
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, nullptr);
}

[[noreturn]] void exec_agent(const Spec& spec, int err_fd) {
  std::vector<char*> argv;
  for (const auto& a : spec.argv) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  std::vector<char*> envp;
  for (const auto& e : spec.env) envp.push_back(const_cast<char*>(e.c_str()));
  envp.push_back(nullptr);
  if (!spec.cwd.empty() && chdir(spec.cwd.c_str()) != 0) {
    int e = errno;
    write_all(err_fd, reinterpret_cast<const std::uint8_t*>(&e), sizeof e);
    _exit(127);
  }
  environ = envp.data();  // execvp resolves argv[0] against the agent's PATH
  execvp(argv[0], argv.data());
  int e = errno;
  write_all(err_fd, reinterpret_cast<const std::uint8_t*>(&e), sizeof e);
  _exit(127);
}

struct Agent {
  pid_t pid = -1;
  int out_fd = -1;  // PTY master, or read end of the agent's stdout
  int in_fd = -1;   // PTY master, or write end of the agent's stdin
};

// Returns an errno-style code on failure.
int spawn_agent(const Spec& spec, Agent& agent) {
  int errpipe[2];
  if (pipe2(errpipe, O_CLOEXEC) != 0) return errno;

  int master = -1;
  std::string slave_path;
  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int err_file = -1;

  if (spec.pty) {
    master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0) return errno;
    char name[128];
    if (ptsname_r(master, name, sizeof name) != 0) return errno;
    slave_path = name;
    winsize ws{};
    ws.ws_row = spec.rows;
    ws.ws_col = spec.cols;
    ioctl(master, TIOCSWINSZ, &ws);
  } else {
    if (pipe2(in_pipe, O_CLOEXEC) != 0 || pipe2(out_pipe, O_CLOEXEC) != 0) return errno;
    const char* path = spec.stderr_path.empty() ? "/dev/null" : spec.stderr_path.c_str();
    err_file = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (err_file < 0) return errno;
  }

  pid_t pid = fork();
  if (pid < 0) return errno;
  if (pid == 0) {
    reset_child_signals();
    setsid();
    if (spec.pty) {
      int slave = open(slave_path.c_str(), O_RDWR);
      if (slave < 0) _exit(127);
      ioctl(slave, TIOCSCTTY, 0);
      dup2(slave, 0);
      dup2(slave, 1);
      dup2(slave, 2);
      if (slave > 2) close(slave);
    } else {
      dup2(in_pipe[0], 0);
      dup2(out_pipe[1], 1);
      dup2(err_file, 2);
    }
    exec_agent(spec, errpipe[1]);
  }

  close(errpipe[1]);
  int child_errno = 0;
  ssize_t n = 0;
  do {
    n = read(errpipe[0], &child_errno, sizeof child_errno);
  } while (n < 0 && errno == EINTR);
  close(errpipe[0]);
  if (n == static_cast<ssize_t>(sizeof child_errno)) {
    waitpid(pid, nullptr, 0);
    return child_errno;
  }

  agent.pid = pid;
  if (spec.pty) {
    agent.out_fd = agent.in_fd = master;
  } else {
    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_file);
    agent.in_fd = in_pipe[1];
    agent.out_fd = out_pipe[0];
  }
  set_nonblocking(agent.out_fd);
  set_nonblocking(agent.in_fd);
  return 0;
}

int listen_on(const std::string& path) {
  sockaddr_un addr{};
  if (path.size() >= sizeof addr.sun_path) return -1;
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -1;
  unlink(path.c_str());
  mode_t old = umask(077);
  int rc = bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
  umask(old);
  if (rc != 0 || listen(fd, 4) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

long now_s() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec;
}

// Fixed-capacity byte queue used for socket and agent-input buffering.
class ByteQueue {
 public:
  explicit ByteQueue(std::size_t cap) : buf_(std::make_unique<std::uint8_t[]>(cap)), cap_(cap) {}
  std::size_t size() const { return end_ - begin_; }
  std::size_t space() const { return cap_ - size(); }
  const std::uint8_t* data() const { return buf_.get() + begin_; }
  void consume(std::size_t n) {
    begin_ += n;
    if (begin_ == end_) begin_ = end_ = 0;
  }
  // Ensures `n` contiguous bytes at the tail; false if they cannot fit.
  std::uint8_t* reserve(std::size_t n) {
    if (space() < n) return nullptr;
    if (cap_ - end_ < n) {
      std::memmove(buf_.get(), buf_.get() + begin_, size());
      end_ -= begin_;
      begin_ = 0;
    }
    return buf_.get() + end_;
  }
  void commit(std::size_t n) { end_ += n; }
  void clear() { begin_ = end_ = 0; }

 private:
  std::unique_ptr<std::uint8_t[]> buf_;
  std::size_t cap_;
  std::size_t begin_ = 0;
  std::size_t end_ = 0;
};

class Server {
 public:
  Server(const Spec& spec, Agent agent, int listen_fd)
      : spec_(spec),
        agent_(agent),
        listen_fd_(listen_fd),
        storage_(std::make_unique<std::uint8_t[]>(spec.ring)),
        ring_(storage_.get(), spec.ring),
        rx_(proto::kShimHeaderSize + proto::kMaxShimPayload),
        tx_(2 * (proto::kShimHeaderSize + 8 + proto::kMaxDataChunk)),
        input_(1024UL * 1024),
        pidfd_(static_cast<int>(syscall(SYS_pidfd_open, agent.pid, 0))) {}

  int run() {
    while (!done_) {
      pollfd fds[5];
      int n = 0;
      int i_listen = -1, i_conn = -1, i_out = -1, i_in = -1, i_pid = -1;
      fds[n] = {listen_fd_, POLLIN, 0};
      i_listen = n++;
      if (conn_ >= 0) {
        short ev = rx_.space() > 0 ? POLLIN : 0;
        if (tx_.size() > 0) ev |= POLLOUT;
        fds[n] = {conn_, ev, 0};
        i_conn = n++;
      }
      if (!out_eof_ && ring_.free_space() > 0) {
        fds[n] = {agent_.out_fd, POLLIN, 0};
        i_out = n++;
      }
      if (input_.size() > 0 && agent_.in_fd >= 0) {
        fds[n] = {agent_.in_fd, POLLOUT, 0};
        i_in = n++;
      }
      if (!exited_ && pidfd_ >= 0) {
        fds[n] = {pidfd_, POLLIN, 0};
        i_pid = n++;
      }

      int rc = poll(fds, static_cast<nfds_t>(n), 1000);
      if (rc < 0 && errno != EINTR) return 1;

      if (i_pid >= 0 && fds[i_pid].revents) reap();
      if (!exited_ && pidfd_ < 0) reap();  // kernels without pidfd_open
      if (i_out >= 0 && fds[i_out].revents) read_agent();
      if (i_in >= 0 && fds[i_in].revents) {
        write_agent();
        process_frames();  // frames held back while agent input was full
      }
      if (i_listen >= 0 && (fds[i_listen].revents & POLLIN)) accept_conn();
      if (i_conn >= 0 && conn_ >= 0 && (fds[i_conn].revents & (POLLIN | POLLHUP | POLLERR))) read_conn();
      if (exited_ && !out_eof_) drain_after_exit();
      pump();
      if (i_conn >= 0 && conn_ >= 0 && tx_.size() > 0) flush();
      check_orphan();
    }
    unlink(spec_.socket_path.c_str());
    return 0;
  }

 private:
  void reap() {
    int st = 0;
    pid_t r = waitpid(agent_.pid, &st, WNOHANG);
    if (r == agent_.pid) {
      exited_ = true;
      wait_status_ = st;
      orphan_since_ = now_s();
    }
  }

  void read_agent() {
    auto w = ring_.writable();
    if (w.empty()) return;
    ssize_t r = read(agent_.out_fd, w.data(), w.size());
    if (r > 0) {
      ring_.commit(static_cast<std::size_t>(r));
    } else if (r == 0 || (errno != EAGAIN && errno != EINTR)) {
      out_eof_ = true;  // EIO on a PTY master means every slave fd is closed
    }
  }

  // After the agent exits, processes it left behind may still hold the PTY
  // slave or stdout pipe. Read what is buffered, then stop.
  void drain_after_exit() {
    while (!out_eof_ && ring_.free_space() > 0) {
      auto w = ring_.writable();
      ssize_t r = read(agent_.out_fd, w.data(), w.size());
      if (r > 0) {
        ring_.commit(static_cast<std::size_t>(r));
      } else {
        out_eof_ = true;
      }
    }
  }

  void write_agent() {
    ssize_t w = write(agent_.in_fd, input_.data(), input_.size());
    if (w > 0) {
      input_.consume(static_cast<std::size_t>(w));
    } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
      input_.clear();  // the agent closed its input; drop what is pending
    }
  }

  void accept_conn() {
    int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    ucred cred{};
    socklen_t len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != getuid()) {
      close(fd);
      return;
    }
    if (conn_ >= 0) close(conn_);  // a newer daemon replaces the old connection
    conn_ = fd;
    rx_.clear();
    tx_.clear();
    streaming_ = false;
    exit_sent_ = false;
    send_status();
  }

  void drop_conn() {
    if (conn_ >= 0) close(conn_);
    conn_ = -1;
    streaming_ = false;
    orphan_since_ = now_s();
  }

  void read_conn() {
    std::size_t room = std::min<std::size_t>(rx_.space(), 64UL * 1024);
    if (room == 0) {
      process_frames();  // a pending Input frame is waiting for the agent
      return;
    }
    std::uint8_t* p = rx_.reserve(room);
    ssize_t r = read(conn_, p, room);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
      drop_conn();
      return;
    }
    if (r > 0) rx_.commit(static_cast<std::size_t>(r));
    process_frames();
  }

  void process_frames() {
    while (conn_ >= 0) {
      auto d = proto::decode_shim_frame({rx_.data(), rx_.size()});
      if (d.status == proto::DecodeStatus::TooLarge) {
        drop_conn();
        return;
      }
      if (d.status == proto::DecodeStatus::NeedMore) return;
      if (!handle(d.frame)) return;  // keep the frame; retry when input drains
      rx_.consume(d.consumed);
    }
  }

  // Returns false if the frame must be retried later.
  bool handle(const proto::ShimFrame& f) {
    const auto& p = f.payload;
    switch (f.type) {
      case ShimMsg::Input: {
        std::uint8_t* dst = input_.reserve(p.size());
        if (dst == nullptr) return false;
        if (!p.empty()) std::memcpy(dst, p.data(), p.size());
        input_.commit(p.size());
        break;
      }
      case ShimMsg::Resize:
        if (p.size() == 4 && spec_.pty) {
          winsize ws{};
          ws.ws_row = proto::get_u16(p.data());
          ws.ws_col = proto::get_u16(p.data() + 2);
          ioctl(agent_.in_fd, TIOCSWINSZ, &ws);
        }
        break;
      case ShimMsg::Signal:
        if (p.size() == 4 && !exited_) {
          int sig = static_cast<int>(proto::get_u32(p.data()));
          if (sig > 0 && sig < NSIG && kill(-agent_.pid, sig) != 0) kill(agent_.pid, sig);
        }
        break;
      case ShimMsg::Ack:
        if (p.size() == 8) {
          ring_.ack(proto::get_u64(p.data()));
          if (sent_ < ring_.acked()) sent_ = ring_.acked();
        }
        break;
      case ShimMsg::ReplayFrom:
        if (p.size() == 8) {
          std::uint64_t off = proto::get_u64(p.data());
          ring_.ack(off);
          sent_ = off < ring_.acked() ? ring_.acked() : (off > ring_.total() ? ring_.total() : off);
          streaming_ = true;
        }
        break;
      case ShimMsg::Close:
        if (exited_ && out_eof_) done_ = true;
        break;
      default:
        break;  // unknown frames are ignored for forward compatibility
    }
    return true;
  }

  bool queue(ShimMsg type, const std::uint8_t* a, std::size_t an, const std::uint8_t* b = nullptr,
             std::size_t bn = 0) {
    std::size_t total = proto::kShimHeaderSize + an + bn;
    std::uint8_t* p = tx_.reserve(total);
    if (p == nullptr) return false;
    proto::put_shim_header(p, type, static_cast<std::uint32_t>(an + bn));
    if (an) std::memcpy(p + proto::kShimHeaderSize, a, an);
    if (bn) std::memcpy(p + proto::kShimHeaderSize + an, b, bn);
    tx_.commit(total);
    return true;
  }

  void send_status() {
    proto::ShimStatus s;
    s.child_pid = agent_.pid;
    s.exited = exited_;
    s.wait_status = wait_status_;
    s.acked = ring_.acked();
    s.total = ring_.total();
    s.transport = spec_.pty ? 0 : 1;
    std::uint8_t buf[proto::kShimStatusSize];
    proto::encode_status(buf, s);
    queue(ShimMsg::Status, buf, sizeof buf);
  }

  // Moves ring data and the exit notice into the transmit queue.
  void pump() {
    if (conn_ < 0 || !streaming_) return;
    while (sent_ < ring_.total()) {
      std::size_t room = tx_.space();
      if (room <= proto::kShimHeaderSize + 8) return;
      auto chunk = ring_.readable(sent_, std::min(proto::kMaxDataChunk, room - proto::kShimHeaderSize - 8));
      if (chunk.empty()) return;
      std::uint8_t off[8];
      proto::put_u64(off, sent_);
      if (!queue(ShimMsg::Data, off, 8, chunk.data(), chunk.size())) return;
      sent_ += chunk.size();
    }
    if (exited_ && out_eof_ && !exit_sent_) {
      std::uint8_t buf[12];
      proto::put_u32(buf, static_cast<std::uint32_t>(wait_status_));
      proto::put_u64(buf + 4, ring_.total());
      if (queue(ShimMsg::Exit, buf, sizeof buf)) exit_sent_ = true;
    }
  }

  void flush() {
    while (tx_.size() > 0) {
      ssize_t w = send(conn_, tx_.data(), tx_.size(), MSG_NOSIGNAL);
      if (w > 0) {
        tx_.consume(static_cast<std::size_t>(w));
        continue;
      }
      if (w < 0 && (errno == EAGAIN || errno == EINTR)) return;
      drop_conn();
      return;
    }
  }

  void check_orphan() {
    if (exited_ && out_eof_ && conn_ < 0 && now_s() - orphan_since_ >= spec_.orphan_timeout_s) done_ = true;
  }

  const Spec& spec_;
  Agent agent_;
  int listen_fd_;
  int conn_ = -1;
  std::unique_ptr<std::uint8_t[]> storage_;
  Ring ring_;
  ByteQueue rx_;
  ByteQueue tx_;
  ByteQueue input_;
  int pidfd_;
  std::uint64_t sent_ = 0;
  bool streaming_ = false;
  bool exited_ = false;
  bool out_eof_ = false;
  bool exit_sent_ = false;
  bool done_ = false;
  int wait_status_ = 0;
  long orphan_since_ = 0;
};

}  // namespace

int shim_main(int spec_fd) noexcept {
  Spec spec;
  if (!read_spec(spec_fd, spec)) {
    report_ready(spec_fd, false, -1, "invalid spec");
    return 2;
  }

  // Detach: the daemon waits for this first process; the grandchild lives on
  // in its own session so a daemon exit does not deliver SIGHUP to it.
  pid_t p = fork();
  if (p < 0) {
    report_ready(spec_fd, false, -1, std::strerror(errno));
    return 3;
  }
  if (p > 0) _exit(0);
  setsid();

  signal(SIGPIPE, SIG_IGN);
  signal(SIGHUP, SIG_IGN);
  signal(SIGINT, SIG_IGN);
  int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
  if (devnull >= 0) {
    dup2(devnull, 0);
    dup2(devnull, 1);
    dup2(devnull, 2);
    if (devnull > 2) close(devnull);
  }

  int listen_fd = listen_on(spec.socket_path);
  if (listen_fd < 0) {
    report_ready(spec_fd, false, -1, "cannot listen on shim socket");
    return 4;
  }

  Agent agent;
  if (int err = spawn_agent(spec, agent); err != 0) {
    std::string msg = "cannot start agent: ";
    msg += std::strerror(err);
    report_ready(spec_fd, false, -1, msg);
    unlink(spec.socket_path.c_str());
    return 5;
  }
  report_ready(spec_fd, true, agent.pid, "");
  close(spec_fd);

  Server server(spec, agent, listen_fd);
  return server.run();
}

}  // namespace amux::shim

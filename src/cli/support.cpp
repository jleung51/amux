// Helpers shared by the CLI commands and the TUI.
#include "cli/support.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>

#include "common/paths.hpp"
#include "proto/wire.hpp"

extern char** environ;

namespace amux::cli {

namespace fs = std::filesystem;

std::string self_exe() {
  std::error_code ec;
  auto p = fs::read_symlink("/proc/self/exe", ec);
  return ec ? std::string("amux") : p.string();
}

const std::map<std::string, CatalogEntry>& catalog() {
  static const std::map<std::string, CatalogEntry> c = {
      {"claude", {{"npx", "-y", "@agentclientprotocol/claude-agent-acp"}, {"claude"}}},
      {"gemini", {{"gemini", "--experimental-acp"}, {"gemini"}}},
  };
  return c;
}

namespace {
Client connect_or_start() {
  Paths paths = Paths::from_environment();
  const std::string sock = paths.control_socket().string();
  if (auto c = Client::connect(sock)) return std::move(*c);

  // ADR-13: auto-start on first use. The daemon double-forks so it is not a
  // child of this CLI process. (systemd-run delegation arrives in M1.)
  paths.ensure();
  pid_t pid = ::fork();
  if (pid < 0) throw RpcFailure("cannot fork daemon");
  if (pid == 0) {
    ::setsid();
    if (::fork() != 0) ::_exit(0);
    int devnull = ::open("/dev/null", O_RDWR);
    ::dup2(devnull, 0);
    ::dup2(devnull, 1);
    ::dup2(devnull, 2);
    const std::string exe = self_exe();
    const char* argv[] = {exe.c_str(), "daemon", "run", nullptr};
    ::execv(exe.c_str(), const_cast<char* const*>(argv));
    ::_exit(127);
  }
  ::waitpid(pid, nullptr, 0);
  for (int i = 0; i < 100; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (auto c = Client::connect(sock)) return std::move(*c);
  }
  throw RpcFailure("daemon did not start; see " + paths.daemon_log().string());
}
}  // namespace

Client connected() {
  Client c = connect_or_start();
  c.call("hello", {{"protocol", 1}});
  return c;
}

std::vector<std::string> environment() {
  std::vector<std::string> env;
  for (char** e = environ; *e != nullptr; ++e) env.emplace_back(*e);
  return env;
}

std::pair<int, int> terminal_size() {
  winsize ws{};
  if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) return {ws.ws_row, ws.ws_col};
  return {24, 80};
}


namespace {
volatile sig_atomic_t g_winch = 0;

void write_stdout(std::string_view s) {
  while (!s.empty()) {
    ssize_t n = ::write(STDOUT_FILENO, s.data(), s.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return;
    s.remove_prefix(static_cast<std::size_t>(n));
  }
}

}  // namespace

int attach_raw(Client& c, const std::string& id) {
  auto [rows, cols] = terminal_size();
  c.call("agent.attach", {{"id", id}, {"rows", rows}, {"cols", cols}});

  termios saved{};
  const bool tty = ::tcgetattr(STDIN_FILENO, &saved) == 0;
  if (tty) {
    termios raw = saved;
    ::cfmakeraw(&raw);
    ::tcsetattr(STDIN_FILENO, TCSANOW, &raw);
  }
  struct sigaction sa {};
  sa.sa_handler = [](int) { g_winch = 1; };
  ::sigaction(SIGWINCH, &sa, nullptr);

  std::string reason = "detached";
  bool running = true;
  // Returns false when the agent has exited.
  auto handle = [&](const Frame& f) {
    if (f.channel == proto::kTerminalChannel) {
      write_stdout(f.payload);
      return true;
    }
    json m = json::parse(f.payload, nullptr, false);
    if (m.is_object() && m.value("method", "") == "agent.event" && m["params"].value("type", "") == "exit") {
      reason = "agent exited (" + m["params"].value("status", "") + ")";
      return false;
    }
    return true;
  };
  while (running && c.has_queued()) {
    if (auto f = c.next_frame(0)) running = handle(*f);
  }
  while (running) {
    if (g_winch) {
      g_winch = 0;
      auto [r, k] = terminal_size();
      c.notify("agent.resize", {{"id", id}, {"rows", r}, {"cols", k}});
    }
    pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {c.fd(), POLLIN, 0}};
    int rc = ::poll(fds, 2, 1000);
    if (rc < 0 && errno == EINTR) continue;
    if (fds[0].revents & (POLLIN | POLLHUP)) {
      char buf[4096];
      ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
      if (n <= 0) break;
      std::string_view in(buf, static_cast<std::size_t>(n));
      auto pos = in.find('\x1d');  // Ctrl+] detaches
      if (pos != std::string_view::npos) {
        if (pos > 0) c.send_frame(proto::kTerminalChannel, in.substr(0, pos));
        break;
      }
      c.send_frame(proto::kTerminalChannel, in);
    }
    if (fds[1].revents & (POLLIN | POLLHUP)) {
      while (running) {
        auto f = c.next_frame(0);
        if (!f) break;
        running = handle(*f);
      }
      if (c.closed()) {
        reason = "daemon closed the connection";
        break;
      }
    }
  }
  if (tty) ::tcsetattr(STDIN_FILENO, TCSANOW, &saved);
  std::cout << "\x1b[0m\x1b[?25h\r\n[" << reason << "]\n";
  return 0;
}


}  // namespace amux::cli

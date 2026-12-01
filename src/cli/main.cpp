// amux command line. One binary: `amux daemon run` is the daemon, `amux shim`
// is the per-agent shim, everything else is a client of the daemon.
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <CLI/CLI.hpp>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <thread>

#include "cli/client.hpp"
#include "common/paths.hpp"
#include "daemon/daemon.hpp"
#include "proto/wire.hpp"
#include "shim/shim.hpp"

extern char** environ;

namespace amux::cli {
namespace {

namespace fs = std::filesystem;

std::string self_exe() {
  std::error_code ec;
  auto p = fs::read_symlink("/proc/self/exe", ec);
  return ec ? std::string("amux") : p.string();
}

// Built-in agent catalog for M0. ACP commands per ADR-5.
struct CatalogEntry {
  std::vector<std::string> acp;
  std::vector<std::string> raw;
};
const std::map<std::string, CatalogEntry>& catalog() {
  static const std::map<std::string, CatalogEntry> c = {
      {"claude", {{"npx", "-y", "@agentclientprotocol/claude-agent-acp"}, {"claude"}}},
      {"gemini", {{"gemini", "--experimental-acp"}, {"gemini"}}},
  };
  return c;
}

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

std::string pad(std::string s, std::size_t n) {
  if (s.size() < n) s.append(n - s.size(), ' ');
  return s;
}

void print_agents(const json& agents) {
  std::cout << pad("ID", 10) << pad("MODE", 6) << pad("STATE", 19) << pad("NEEDS", 7) << "TITLE\n";
  for (const auto& a : agents) {
    std::size_t needs = a.value("attention", std::size_t{0});
    std::cout << pad(a.value("id", ""), 10) << pad(a.value("mode", ""), 6) << pad(a.value("state", ""), 19)
              << pad(needs ? std::to_string(needs) : "", 7) << a.value("title", "") << "\n";
  }
}

// ANSI styling only when stdout is a terminal.
const char* style(const char* code) {
  static const bool tty = ::isatty(STDOUT_FILENO) != 0;
  return tty ? code : "";
}

void print_entry(const std::string& kind, const std::string& text, bool continuation) {
  const char* reset = style("\x1b[0m");
  if (kind == "agent" || (continuation && kind != "thought")) {
    std::cout << text;
  } else if (kind == "thought") {
    std::cout << style("\x1b[2m") << text << reset;
  } else if (kind == "user") {
    std::cout << "\n" << style("\x1b[1m") << "> " << text << reset << "\n";
  } else if (kind == "tool") {
    std::cout << "\n  " << style("\x1b[36m") << "[tool]" << reset << " " << text << "\n";
  } else if (kind == "permission") {
    std::cout << "\n  " << style("\x1b[33m") << "[permission]" << reset << " " << text << "\n";
  } else if (kind == "plan") {
    std::cout << "\n  [plan]\n" << text;
  } else {
    std::cout << "\n  " << style("\x1b[2m") << "-- " << text << reset << "\n";
  }
  std::cout.flush();
}

void print_inbox(const json& items) {
  if (items.empty()) {
    std::cout << "Nothing needs you.\n";
    return;
  }
  for (const auto& it : items) {
    std::cout << pad("#" + std::to_string(it.value("seq", 0)), 6) << pad(it.value("agent", ""), 10)
              << it.value("title", "") << "\n";
    for (const auto& o : it.value("options", json::array())) {
      std::cout << "        " << pad(o.value("kind", ""), 14) << o.value("name", "") << "\n";
    }
  }
}

// ---------------------------------------------------------------------------
// attach
// ---------------------------------------------------------------------------

volatile sig_atomic_t g_winch = 0;

void write_stdout(std::string_view s) {
  while (!s.empty()) {
    ssize_t n = ::write(STDOUT_FILENO, s.data(), s.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return;
    s.remove_prefix(static_cast<std::size_t>(n));
  }
}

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

void handle_acp_event(const json& m, std::string& last_kind) {
  if (!m.is_object()) return;
  if (m.contains("error")) {
    std::cout << "\n  \x1b[31merror:\x1b[0m " << m["error"].value("message", "") << "\n";
    return;
  }
  if (m.value("method", "") != "agent.event") return;
  const json& p = m["params"];
  const std::string type = p.value("type", "");
  if (type == "transcript") {
    const std::string kind = p.value("kind", "");
    const bool cont = p.value("merge", false) && kind == last_kind;
    print_entry(kind, p.value("text", ""), cont);
    last_kind = kind;
  } else if (type == "attention") {
    std::cout << "  \x1b[33mneeds you:\x1b[0m /allow, /always or /deny  (#" << p.value("seq", 0) << ")\n";
    last_kind.clear();
  } else if (type == "state") {
    if (p.value("state", "") == "idle") std::cout << "\n\x1b[2m[idle]\x1b[0m ";
    std::cout.flush();
  }
}

int attach_acp(Client& c, const std::string& id) {
  json agent = c.call("agent.attach", {{"id", id}});
  std::string last_kind;
  const json transcript = c.call("agent.transcript", {{"id", id}});
  for (const auto& e : transcript["entries"]) {
    print_entry(e.value("kind", ""), e.value("text", ""), false);
    last_kind = e.value("kind", "");
  }
  std::cout << "\n\x1b[2m[attached to " << id << " (" << agent.value("state", "")
            << "). Type a prompt, /allow, /always, /deny, or /quit]\x1b[0m\n";
  std::cout.flush();

  std::string line;
  for (;;) {
    while (c.has_queued()) {
      auto f = c.next_frame(0);
      if (f && f->channel == proto::kControlChannel) handle_acp_event(json::parse(f->payload, nullptr, false), last_kind);
    }
    pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {c.fd(), POLLIN, 0}};
    int rc = ::poll(fds, 2, -1);
    if (rc < 0 && errno == EINTR) continue;
    if (fds[1].revents & (POLLIN | POLLHUP)) {
      while (auto f = c.next_frame(0)) {
        if (f->channel == proto::kControlChannel) handle_acp_event(json::parse(f->payload, nullptr, false), last_kind);
      }
      if (c.closed()) {
        std::cout << "\n[daemon closed the connection]\n";
        return 1;
      }
    }
    if (fds[0].revents & (POLLIN | POLLHUP)) {
      if (!std::getline(std::cin, line) || line == "/quit") break;
      if (line.empty()) continue;
      if (line == "/allow" || line == "/always" || line == "/deny") {
        json items = c.call("attention.list");
        bool found = false;
        for (const auto& it : items) {
          if (it.value("agent", "") != id) continue;
          const std::string decision = line == "/allow" ? "allow" : line == "/always" ? "allow_always" : "deny";
          c.send_request("attention.answer", {{"seq", it["seq"]}, {"decision", decision}});
          found = true;
          break;
        }
        if (!found) std::cout << "  nothing to answer\n";
        continue;
      }
      c.send_request("session.prompt", {{"id", id}, {"text", line}});
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// commands
// ---------------------------------------------------------------------------

int cmd_wait(const std::string& id, const std::string& want, int timeout_s) {
  Client c = connected();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
  for (;;) {
    json a = c.call("agent.get", {{"id", id}});
    const std::string s = a.value("state", "");
    if (s == want) return 0;
    if ((s == "exited" || s == "failed" || s == "lost") && want != s) {
      std::cerr << "agent " << id << " is " << s << "\n";
      return 1;
    }
    if (std::chrono::steady_clock::now() > deadline) {
      std::cerr << "timed out; agent " << id << " is " << s << "\n";
      return 2;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

int run(int argc, char** argv) {
  // `amux new [options] [prompt] -- command args...`: everything after "--"
  // is the agent command, kept away from option parsing.
  std::vector<std::string> command;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--") == 0) {
      for (int j = i + 1; j < argc; ++j) command.emplace_back(argv[j]);
      argc = i;
      break;
    }
  }
  CLI::App app{"amux: agent multiplexer"};
  app.footer("Start an agent with an explicit command: amux new [--raw] [prompt] -- command args...");
  app.require_subcommand(0, 1);
  bool json_out = false;

  // daemon
  auto* daemon = app.add_subcommand("daemon", "Daemon control");
  daemon->require_subcommand(1);
  auto* d_run = daemon->add_subcommand("run", "Run the daemon in the foreground");
  auto* d_start = daemon->add_subcommand("start", "Start the daemon if it is not running");
  auto* d_stop = daemon->add_subcommand("stop", "Stop the daemon (agents keep running)");
  auto* d_restart = daemon->add_subcommand("restart", "Restart the daemon (agents keep running)");
  auto* d_status = daemon->add_subcommand("status", "Show daemon status");

  // new
  auto* cmd_new = app.add_subcommand("new", "Start an agent session");
  std::string agent_name = "claude";
  bool raw = false;
  std::string cwd = fs::current_path().string();
  std::string title;
  std::string prompt;
  cmd_new->add_option("--agent", agent_name, "Agent from the catalog (claude, gemini)");
  cmd_new->add_flag("--raw", raw, "Raw terminal mode instead of ACP");
  cmd_new->add_option("--cwd", cwd, "Working directory");
  cmd_new->add_option("--title", title, "Session title");
  cmd_new->add_option("prompt", prompt, "Initial prompt (ACP mode)");

  auto* cmd_ls = app.add_subcommand("ls", "List agents");
  bool all = false;
  cmd_ls->add_flag("--all", all, "Include ended agents");
  cmd_ls->add_flag("--json", json_out, "JSON output");

  std::string id;
  auto* cmd_attach = app.add_subcommand("attach", "Attach to an agent (Ctrl+] detaches in raw mode)");
  cmd_attach->add_option("agent", id)->required();

  auto* cmd_send = app.add_subcommand("send", "Send a prompt to an agent");
  std::string text;
  cmd_send->add_option("agent", id)->required();
  cmd_send->add_option("prompt", text)->required();

  auto* cmd_inbox = app.add_subcommand("inbox", "List items that need you");
  cmd_inbox->add_flag("--json", json_out, "JSON output");

  std::int64_t seq = 0;
  bool always = false;
  auto* cmd_approve = app.add_subcommand("approve", "Approve a permission request from the inbox");
  cmd_approve->add_option("item", seq, "Inbox item number")->required();
  cmd_approve->add_flag("--always", always, "Allow this kind of action from now on");
  auto* cmd_deny = app.add_subcommand("deny", "Deny a permission request from the inbox");
  cmd_deny->add_option("item", seq, "Inbox item number")->required();

  auto* cmd_logs = app.add_subcommand("logs", "Print an agent's transcript or screen");
  bool logs_raw = false;
  cmd_logs->add_option("agent", id)->required();
  cmd_logs->add_flag("--raw", logs_raw, "Raw output bytes from the scrollback log");

  std::string want_state = "idle";
  int timeout_s = 600;
  auto* cmd_wait_ = app.add_subcommand("wait", "Block until an agent reaches a state");
  cmd_wait_->add_option("agent", id)->required();
  cmd_wait_->add_option("--state", want_state, "State to wait for");
  cmd_wait_->add_option("--timeout", timeout_s, "Seconds before giving up");

  std::string signal_name = "TERM";
  auto* cmd_kill = app.add_subcommand("kill", "Stop an agent");
  cmd_kill->add_option("agent", id)->required();
  cmd_kill->add_option("--signal", signal_name, "TERM, INT, KILL or HUP");

  CLI11_PARSE(app, argc, argv);

  if (*d_run) return daemon::run_daemon(self_exe());

  try {
    if (*d_start) {
      Client c = connected();
      std::cout << "amux daemon running (pid " << c.call("daemon.status").value("pid", 0) << ")\n";
      return 0;
    }
    if (*d_stop || *d_restart) {
      Paths paths = Paths::from_environment();
      if (auto c = Client::connect(paths.control_socket().string())) {
        c->call("daemon.stop");
        for (int i = 0; i < 100 && fs::exists(paths.control_socket()); ++i)
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      if (*d_stop) return 0;
      Client c = connected();
      std::cout << "amux daemon restarted (pid " << c.call("daemon.status").value("pid", 0) << ")\n";
      return 0;
    }
    if (*d_status) {
      Client c = connected();
      std::cout << c.call("daemon.status").dump(2) << "\n";
      return 0;
    }
    if (*cmd_new) {
      if (command.empty()) {
        auto it = catalog().find(agent_name);
        if (it == catalog().end()) {
          std::cerr << "unknown agent '" << agent_name << "'; pass the agent command after --\n";
          return 2;
        }
        command = raw ? it->second.raw : it->second.acp;
      }
      auto [rows, cols] = terminal_size();
      json params = {{"mode", raw ? "raw" : "acp"},
                     {"argv", command},
                     {"cwd", fs::absolute(cwd).string()},
                     {"env", environment()},
                     {"rows", rows},
                     {"cols", cols}};
      if (!title.empty()) params["title"] = title;
      if (!prompt.empty()) params["prompt"] = prompt;
      Client c = connected();
      json a = c.call("agent.spawn", params);
      std::cout << a.value("id", "") << "\n";
      return 0;
    }
    if (*cmd_ls) {
      Client c = connected();
      json agents = c.call("agent.list", {{"all", all}});
      if (json_out) {
        std::cout << agents.dump(2) << "\n";
      } else {
        print_agents(agents);
      }
      return 0;
    }
    if (*cmd_attach) {
      Client c = connected();
      json a = c.call("agent.get", {{"id", id}});
      return a.value("mode", "") == "raw" ? attach_raw(c, id) : attach_acp(c, id);
    }
    if (*cmd_send) {
      Client c = connected();
      c.call("session.prompt", {{"id", id}, {"text", text}});
      return 0;
    }
    if (*cmd_inbox) {
      Client c = connected();
      json items = c.call("attention.list");
      if (json_out) {
        std::cout << items.dump(2) << "\n";
      } else {
        print_inbox(items);
      }
      return 0;
    }
    if (*cmd_approve || *cmd_deny) {
      Client c = connected();
      const std::string decision = *cmd_deny ? "deny" : (always ? "allow_always" : "allow");
      c.call("attention.answer", {{"seq", seq}, {"decision", decision}});
      return 0;
    }
    if (*cmd_logs) {
      Client c = connected();
      json a = c.call("agent.get", {{"id", id}});
      if (logs_raw) {
        Paths paths = Paths::from_environment();
        std::ifstream f(paths.scrollback(id), std::ios::binary);
        if (!f) return 1;
        std::cout << f.rdbuf();
      } else if (a.value("mode", "") == "raw") {
        std::cout << c.call("agent.screen", {{"id", id}}).value("text", "");
      } else {
        const json transcript = c.call("agent.transcript", {{"id", id}});
        for (const auto& e : transcript["entries"]) {
          print_entry(e.value("kind", ""), e.value("text", ""), false);
        }
        std::cout << "\n";
      }
      return 0;
    }
    if (*cmd_wait_) return cmd_wait(id, want_state, timeout_s);
    if (*cmd_kill) {
      static const std::map<std::string, int> sigs = {{"TERM", SIGTERM}, {"INT", SIGINT}, {"KILL", SIGKILL}, {"HUP", SIGHUP}};
      auto it = sigs.find(signal_name);
      if (it == sigs.end()) {
        std::cerr << "unknown signal " << signal_name << "\n";
        return 2;
      }
      Client c = connected();
      c.call("agent.kill", {{"id", id}, {"signal", it->second}});
      return 0;
    }

    // No subcommand: the TUI arrives in M1; show the session list for now.
    Client c = connected();
    print_agents(c.call("agent.list", {{"all", false}}));
    json items = c.call("attention.list");
    if (!items.empty()) {
      std::cout << "\nNEEDS YOU\n";
      print_inbox(items);
    }
    return 0;
  } catch (const RpcFailure& e) {
    std::cerr << "amux: " << e.what() << "\n";
    return 1;
  }
}

}  // namespace
}  // namespace amux::cli

int main(int argc, char** argv) {
  // The shim path avoids CLI parsing and everything else in this binary.
  if (argc == 4 && std::strcmp(argv[1], "shim") == 0 && std::strcmp(argv[2], "--spec-fd") == 0) {
    char* end = nullptr;
    const long fd = std::strtol(argv[3], &end, 10);
    if (end == argv[3] || *end != '\0' || fd < 0 || fd > INT_MAX) return 2;
    return amux::shim::shim_main(static_cast<int>(fd));
  }
  try {
    return amux::cli::run(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "amux: %s\n", e.what());
    return 1;
  }
}

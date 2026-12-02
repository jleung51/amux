// The amux TUI: a Home view (topics, attention inbox, sessions), an ACP
// session view with a prompt composer, a launcher with selectors, a Ctrl+K
// switcher and history search. Keys follow Slack where possible (ADR-17), with
// plain-key fallbacks for terminals that cannot report the modified keys.
//
// FTXUI draws; this file owns all key handling in one place so focus
// behaviour stays predictable.
#include "tui/tui.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/loop.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <thread>

#include "cli/support.hpp"

namespace amux::tui {
namespace {

using namespace ftxui;
using cli::Client;
using cli::RpcFailure;
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

// Escape sequences FTXUI has no named events for.
const Event kAltShiftDown = Event::Special("\x1b[1;4B");
const Event kAltShiftUp = Event::Special("\x1b[1;4A");
const Event kAltDown = Event::Special("\x1b[1;3B");
const Event kAltUp = Event::Special("\x1b[1;3A");

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

// Truncates to `n` code points (not bytes), adding an ellipsis.
std::string fit(const std::string& s, std::size_t n) {
  std::size_t count = 0;
  for (std::size_t i = 0; i < s.size(); ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
      if (count == n) return s.substr(0, i > 0 ? i : 0) + "…";
      ++count;
    }
  }
  return s;
}

std::string one_line(std::string s) {
  std::replace(s.begin(), s.end(), '\n', ' ');
  std::replace(s.begin(), s.end(), '\r', ' ');
  std::replace(s.begin(), s.end(), '\t', ' ');
  return s;
}

std::string ago(std::int64_t ms) {
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  const auto s = std::max<std::int64_t>(0, (now - ms) / 1000);
  if (s < 60) return std::to_string(s) + "s";
  if (s < 3600) return std::to_string(s / 60) + "m";
  if (s < 86400) return std::to_string(s / 3600) + "h";
  return std::to_string(s / 86400) + "d";
}

bool is_ended(const std::string& state) { return state == "exited" || state == "failed" || state == "lost"; }

int state_rank(const json& a) {
  const std::string s = a.value("state", "");
  if (a.value("attention", 0) > 0 || s == "awaiting_approval") return 0;
  if (s == "working" || s == "starting") return 1;
  if (s == "idle") return 2;
  return 3;
}

Element state_badge(const std::string& s) {
  if (s == "awaiting_approval") return text("! needs you") | color(Color::Red) | bold;
  if (s == "working") return text("~ working") | color(Color::Yellow);
  if (s == "starting") return text("… starting") | color(Color::Yellow);
  if (s == "idle") return text("· idle") | color(Color::Green);
  if (s == "exited") return text("✓ exited") | dim;
  if (s == "failed") return text("x failed") | color(Color::Red) | dim;
  if (s == "lost") return text("? lost") | color(Color::Magenta);
  return text(s);
}

// Single-line text editor used by every input field.
struct LineEdit {
  std::string text;

  bool handle(const Event& e) {
    if (e.is_character()) {
      text += e.character();
      return true;
    }
    if (e == Event::Backspace) {
      while (!text.empty()) {
        const auto c = static_cast<unsigned char>(text.back());
        text.pop_back();
        if ((c & 0xC0) != 0x80) break;  // removed a whole UTF-8 sequence
      }
      return true;
    }
    if (e == Event::CtrlU) {
      text.clear();
      return true;
    }
    if (e == Event::CtrlW) {
      while (!text.empty() && text.back() == ' ') text.pop_back();
      while (!text.empty() && text.back() != ' ') text.pop_back();
      return true;
    }
    return false;
  }

  Element render(bool active, const std::string& placeholder = "") const {
    if (text.empty() && !active) return ftxui::text(placeholder) | dim;
    Element body = ftxui::text(text);
    if (!active) return body;
    return hbox({body, ftxui::text(" ") | inverted});
  }
};

std::vector<std::string> split_words(const std::string& s) {
  std::istringstream in(s);
  std::vector<std::string> out;
  for (std::string w; in >> w;) out.push_back(w);
  return out;
}

// ---------------------------------------------------------------------------
// The UI
// ---------------------------------------------------------------------------

enum class View { Home, Session, Launcher, Jump, Input, Picker, Help };
enum class Pane { Topics, Inbox, Sessions };

class Tui {
 public:
  Tui(Client client, App& screen) : client_(std::move(client)), screen_(screen) {}

  void refresh();
  Element render();
  bool on_event(const Event& e);

 private:
  // Data from the daemon.
  json call(const std::string& method, const json& params = json::object());
  std::vector<json> visible_sessions() const;
  std::vector<json> inbox_items() const;
  const json* find_agent(const std::string& id) const;
  std::string selected_topic() const;

  // Views.
  Element render_header() const;
  Element render_home();
  Element render_session();
  Element render_launcher();
  Element render_jump();
  Element render_input();
  Element render_picker();
  Element render_help();
  Element footer(const std::string& keys) const;

  bool on_home(const Event& e);
  bool on_session(const Event& e);
  bool on_launcher(const Event& e);
  bool on_jump(const Event& e);
  bool on_input(const Event& e);
  bool on_picker(const Event& e);

  // Actions.
  void open_session(const std::string& id);
  void answer(const std::string& agent_id, const std::string& decision);
  void jump_to_next_attention(int dir);
  void start_launcher();
  void launch();
  void ask(const std::string& title, std::function<void(const std::string&)> done, std::string initial = "");
  void pick(const std::string& title, std::vector<std::pair<std::string, std::string>> items,
            std::function<void(const std::string&)> done);
  void pick_setting(const std::string& agent_id, const std::string& key);
  void flash(const std::string& msg) {
    status_ = msg;
    status_at_ = Clock::now();
  }
  void mark_read(const std::string& id);

  Client client_;
  App& screen_;
  json topics_ = json::array();
  json agents_ = json::array();
  json approvals_ = json::array();

  View view_ = View::Home;
  View back_view_ = View::Home;
  Pane pane_ = Pane::Sessions;
  int topic_sel_ = 0;  // 0 = all topics
  int inbox_sel_ = 0;
  int session_sel_ = 0;
  bool show_ended_ = false;
  std::string status_;
  Clock::time_point status_at_;

  // Session view.
  std::string open_id_;
  json transcript_ = json::array();
  int scroll_ = 0;  // entries hidden below the bottom
  LineEdit composer_;

  // Launcher.
  int l_field_ = 0;
  int l_agent_ = 0;
  int l_raw_ = 0;
  int l_perm_ = 0;
  LineEdit l_model_, l_topic_, l_cmd_, l_cwd_, l_prompt_;

  // Ctrl+K switcher and history search.
  LineEdit jump_;
  int jump_sel_ = 0;
  bool jump_history_ = false;
  json jump_results_ = json::array();

  // Generic text prompt and picker.
  std::string input_title_;
  LineEdit input_;
  std::function<void(const std::string&)> input_done_;
  std::string picker_title_;
  std::vector<std::pair<std::string, std::string>> picker_items_;
  int picker_sel_ = 0;
  std::function<void(const std::string&)> picker_done_;
};

const std::vector<std::string> kAgents = {"claude", "gemini", "custom"};
const std::vector<std::string> kPermModes = {"agent default", "default", "acceptEdits", "plan", "bypassPermissions"};

json Tui::call(const std::string& method, const json& params) {
  try {
    return client_.call(method, params);
  } catch (const RpcFailure& e) {
    if (client_.closed()) {
      // The daemon restarted (or crashed); reconnect and retry once.
      client_ = cli::connected();
      return client_.call(method, params);
    }
    throw;
  }
}

void Tui::refresh() {
  try {
    agents_ = call("agent.list", {{"all", true}});
    topics_ = call("topic.list");
    approvals_ = call("attention.list");
    if (view_ == View::Session && !open_id_.empty()) {
      transcript_ = call("agent.transcript", {{"id", open_id_}})["entries"];
      const json* a = find_agent(open_id_);
      if (a != nullptr && a->value("updated_at", std::int64_t{0}) > a->value("read_at", std::int64_t{0})) {
        mark_read(open_id_);
      }
    }
    if (view_ == View::Jump && jump_history_) {
      jump_results_ = call("session.search", {{"query", jump_.text}});
    }
  } catch (const std::exception& e) {
    flash(std::string("daemon: ") + e.what());
  }
}

// Read state lives in the daemon, so the inbox survives restarting the UI.
void Tui::mark_read(const std::string& id) {
  call("agent.mark_read", {{"id", id}});
  for (auto& a : agents_) {
    if (a.value("id", "") == id) a["read_at"] = a.value("updated_at", std::int64_t{0});
  }
}

const json* Tui::find_agent(const std::string& id) const {
  for (const auto& a : agents_) {
    if (a.value("id", "") == id) return &a;
  }
  return nullptr;
}

std::string Tui::selected_topic() const {
  if (topic_sel_ <= 0 || topic_sel_ > static_cast<int>(topics_.size())) return {};
  return topics_[static_cast<std::size_t>(topic_sel_ - 1)].value("id", "");
}

std::vector<json> Tui::visible_sessions() const {
  const std::string topic = selected_topic();
  std::vector<json> out;
  for (const auto& a : agents_) {
    if (!topic.empty() && a.value("topic", "") != topic) continue;
    if (!show_ended_ && is_ended(a.value("state", ""))) continue;
    out.push_back(a);
  }
  std::stable_sort(out.begin(), out.end(), [](const json& x, const json& y) {
    const int rx = state_rank(x);
    const int ry = state_rank(y);
    if (rx != ry) return rx < ry;
    return x.value("updated_at", std::int64_t{0}) > y.value("updated_at", std::int64_t{0});
  });
  return out;
}

// The Attention Inbox: approvals first, then sessions whose turn finished or
// that failed since the user last looked at them.
std::vector<json> Tui::inbox_items() const {
  std::vector<json> out;
  for (const auto& p : approvals_) {
    json item = p;
    item["kind"] = "approval";
    if (const json* agent = find_agent(p.value("agent", ""))) {
      item["title"] = agent->value("title", "") + ": " + p.value("title", "");
    }
    out.push_back(item);
  }
  for (const auto& a : agents_) {
    const std::string id = a.value("id", "");
    const std::string s = a.value("state", "");
    const bool unread = a.value("updated_at", std::int64_t{0}) > a.value("read_at", std::int64_t{0});
    if (!unread || id == open_id_) continue;
    if (s == "idle" || s == "failed" || s == "lost") {
      out.push_back({{"kind", s == "idle" ? "ready" : s},
                     {"agent", id},
                     {"title", a.value("title", "") + ": " + a.value("summary", "")},
                     {"created_at", a.value("updated_at", std::int64_t{0})}});
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

Element Tui::render_header() const {
  int working = 0;
  int idle = 0;
  int ended = 0;
  for (const auto& a : agents_) {
    const std::string s = a.value("state", "");
    if (s == "working" || s == "starting") ++working;
    else if (s == "idle") ++idle;
    else if (is_ended(s)) ++ended;
  }
  const auto needs = inbox_items().size();
  Element needs_el = text(" NEEDS YOU: " + std::to_string(needs) + " ") | bold;
  if (needs > 0) needs_el = needs_el | bgcolor(Color::Red) | color(Color::White);
  return hbox({text(" amux ") | bold | inverted, filler(), needs_el,
               text("  working " + std::to_string(working) + "  idle " + std::to_string(idle) + "  ended " +
                    std::to_string(ended) + " ") |
                   dim});
}

Element Tui::footer(const std::string& keys) const {
  Element left = text(" " + keys) | dim;
  if (!status_.empty() && Clock::now() - status_at_ < std::chrono::seconds(6)) {
    return vbox({separator(), hbox({left, filler(), text(fit(status_, 60) + " ") | color(Color::Yellow)})});
  }
  return vbox({separator(), left});
}

Element Tui::render_home() {
  // Topics pane.
  Elements topic_rows;
  int total_live = 0;
  std::size_t total_needs = 0;
  for (const auto& t : topics_) {
    total_live += t.value("live", 0);
    total_needs += t.value("attention", std::size_t{0});
  }
  auto topic_row = [&](int idx, const std::string& name, int live, std::size_t needs, bool pinned) {
    std::string label = (pinned ? "* " : "  ") + fit(name, 14);
    Element row = hbox({text(label), filler(),
                        needs ? text(std::to_string(needs) + "! ") | color(Color::Red) | bold : text(""),
                        text(live ? std::to_string(live) : "") | dim});
    if (idx == topic_sel_) row = pane_ == Pane::Topics ? row | inverted : row | bold;
    return row;
  };
  topic_rows.push_back(topic_row(0, "all", total_live, total_needs, false));
  for (std::size_t i = 0; i < topics_.size(); ++i) {
    const auto& t = topics_[i];
    topic_rows.push_back(topic_row(static_cast<int>(i) + 1, t.value("name", ""), t.value("live", 0),
                                   t.value("attention", std::size_t{0}), t.value("pinned", false)));
  }
  Element topics_pane = vbox({text(" TOPICS") | bold | dim, vbox(topic_rows) | yframe | flex}) |
                        size(WIDTH, EQUAL, 24);

  // Inbox.
  auto items = inbox_items();
  inbox_sel_ = std::clamp(inbox_sel_, 0, std::max(0, static_cast<int>(items.size()) - 1));
  Elements inbox_rows;
  for (std::size_t i = 0; i < items.size(); ++i) {
    const auto& it = items[i];
    const std::string kind = it.value("kind", "");
    Element tag = kind == "approval" ? text(" ! approve ") | color(Color::Red) | bold
                  : kind == "ready"  ? text(" ✓ ready   ") | color(Color::Green)
                                     : text(" x " + fit(kind, 8) + " ") | color(Color::Magenta);
    std::string title = one_line(it.value("title", ""));
    Element row = hbox({tag, text(it.value("agent", "") + "  "), text(fit(title, 60)) | flex,
                        text(" " + ago(it.value("created_at", std::int64_t{0})) + " ") | dim});
    if (static_cast<int>(i) == inbox_sel_) {
      row = pane_ == Pane::Inbox ? row | inverted : row | bold;
      if (pane_ == Pane::Inbox) row = row | focus;
    }
    inbox_rows.push_back(row);
  }
  if (inbox_rows.empty()) inbox_rows.push_back(text("  Nothing needs you.") | dim);

  // Sessions.
  auto sessions = visible_sessions();
  session_sel_ = std::clamp(session_sel_, 0, std::max(0, static_cast<int>(sessions.size()) - 1));
  Elements session_rows;
  for (std::size_t i = 0; i < sessions.size(); ++i) {
    const auto& a = sessions[i];
    const json acp = a.value("acp", json::object());
    std::string settings = a.value("mode", "") == "raw" ? "raw" : acp.value("mode", "");
    if (!acp.value("model", "").empty()) settings += "/" + acp.value("model", "");
    Element row = hbox({
        state_badge(a.value("state", "")) | size(WIDTH, EQUAL, 12),
        text(a.value("id", "")) | dim | size(WIDTH, EQUAL, 9),
        text(fit(a.value("title", ""), 18)) | bold | size(WIDTH, EQUAL, 19),
        text(fit(settings, 16)) | dim | size(WIDTH, EQUAL, 17),
        text(fit(one_line(a.value("summary", "")), 200)) | flex,
        text(" " + ago(a.value("updated_at", std::int64_t{0})) + " ") | dim,
    });
    if (static_cast<int>(i) == session_sel_) {
      row = pane_ == Pane::Sessions ? row | inverted : row | bold;
      if (pane_ == Pane::Sessions) row = row | focus;
    }
    session_rows.push_back(row);
  }
  if (session_rows.empty()) session_rows.push_back(text("  No sessions here. Press n to start one.") | dim);

  const std::string topic = selected_topic();
  Element main = vbox({
      text(" NEEDS YOU") | bold | dim,
      vbox(inbox_rows) | yframe | size(HEIGHT, LESS_THAN, 8),
      separator(),
      text(" SESSIONS · " + (topic.empty() ? std::string("all topics") : topic) + (show_ended_ ? " · with ended" : "")) |
          bold | dim,
      vbox(session_rows) | yframe | flex,
  });
  return vbox({
      render_header(),
      separator(),
      hbox({topics_pane, separator(), main | flex}) | flex,
      footer("n new  ⏎ open  y/a/d answer  ⌥⇧↓ next  ^K jump  / search  r revive  x stop  m move  t topic  "
             "M/P model/mode  e ended  ? help  q quit"),
  });
}

Element Tui::render_session() {
  const json* a = find_agent(open_id_);
  if (a == nullptr) return vbox({render_header(), text(" session not found") | dim});
  const json acp = a->value("acp", json::object());
  Element head = hbox({
      text(" " + a->value("title", "") + " ") | bold,
      text(a->value("id", "") + "  ") | dim,
      state_badge(a->value("state", "")),
      text("  topic " + a->value("topic", "")) | dim,
      text(acp.value("mode", "").empty() ? "" : "  mode " + acp.value("mode", "")) | dim,
      text(acp.value("model", "").empty() ? "" : "  model " + acp.value("model", "")) | dim,
  });

  Elements lines;
  std::string last_kind;
  for (const auto& e : transcript_) {
    const std::string kind = e.value("kind", "");
    const std::string body = e.value("text", "");
    Element el;
    if (kind == "user") {
      el = hbox({text("> ") | bold | color(Color::Cyan), paragraph(body) | bold});
    } else if (kind == "agent") {
      el = paragraph(body);
    } else if (kind == "thought") {
      el = paragraph(body) | dim | italic;
    } else if (kind == "tool") {
      el = hbox({text("  [tool] ") | color(Color::Cyan), paragraph(body) | dim});
    } else if (kind == "permission") {
      el = hbox({text("  [permission] ") | color(Color::Yellow), paragraph(body)});
    } else if (kind == "plan") {
      el = vbox({text("  [plan]") | color(Color::Cyan), paragraph(body) | dim});
    } else {
      el = text("  -- " + one_line(body)) | dim;
    }
    if (!last_kind.empty() && (kind == "user" || last_kind == "user")) lines.push_back(text(""));
    lines.push_back(el);
    last_kind = kind;
  }
  if (lines.empty()) lines.push_back(text(" (no messages yet)") | dim);
  scroll_ = std::clamp(scroll_, 0, static_cast<int>(lines.size()) - 1);
  const std::size_t focus_idx = lines.size() - 1 - static_cast<std::size_t>(scroll_);
  lines[focus_idx] = lines[focus_idx] | focus;

  Elements bottom;
  std::vector<json> mine;
  for (const auto& p : approvals_) {
    if (p.value("agent", "") == open_id_) mine.push_back(p);
  }
  if (!mine.empty()) {
    Elements opts;
    for (const auto& o : mine.front().value("options", json::array())) {
      opts.push_back(text("[" + o.value("name", "") + "] ") | dim);
    }
    bottom.push_back(hbox({text(" ! " + one_line(mine.front().value("title", "")) + "  ") | color(Color::Red) | bold,
                           text("y allow  a always  d deny  ") | bold, hbox(opts)}));
  }
  const std::string s = a->value("state", "");
  if (is_ended(s)) {
    bottom.push_back(text(" This session has ended. Ctrl+R revives it.") | color(Color::Yellow));
  }
  bottom.push_back(hbox({text(" > ") | bold, composer_.render(true, "")}));

  return vbox({
      render_header(),
      separator(),
      head,
      separator(),
      vbox(lines) | yframe | flex,
      separator(),
      vbox(bottom),
      footer("⏎ send  esc back  PgUp/PgDn scroll  ⌥P mode  ⌥M model  ^R revive  ^X stop  "
             "(y/a/d answer when the prompt is empty)"),
  });
}

Element Tui::render_launcher() {
  auto row = [&](int idx, const std::string& label, Element value) {
    Element r = hbox({text(label) | size(WIDTH, EQUAL, 12), value | flex});
    if (idx == l_field_) r = hbox({text("▸ ") | bold, r | bold});
    else r = hbox({text("  "), r});
    return r;
  };
  auto choice = [&](const std::vector<std::string>& opts, int sel) {
    return text("◂ " + opts[static_cast<std::size_t>(sel)] + " ▸");
  };
  const bool custom = kAgents[static_cast<std::size_t>(l_agent_)] == "custom";
  Elements rows = {
      row(0, "Agent", choice(kAgents, l_agent_)),
      row(1, "Terminal", choice({"ACP (structured)", "raw terminal"}, l_raw_)),
      row(2, "Permission", l_raw_ ? text("(raw mode: set inside the agent)") | dim : choice(kPermModes, l_perm_)),
      row(3, "Model", l_model_.render(l_field_ == 3, "agent default")),
      row(4, "Topic", l_topic_.render(l_field_ == 4, "general")),
      row(5, "Command", l_cmd_.render(l_field_ == 5, custom ? "program and arguments" : "(from the catalog)")),
      row(6, "Folder", l_cwd_.render(l_field_ == 6, "")),
      row(7, "Prompt", l_prompt_.render(l_field_ == 7, l_raw_ ? "(raw mode: type after attaching)" : "optional")),
  };
  return vbox({
      render_header(),
      separator(),
      window(text(" New session "), vbox(rows)) | size(WIDTH, LESS_THAN, 100),
      text(""),
      text("  Effort is not exposed by ACP agents yet; set it in the prompt or the agent's own config.") | dim,
      filler(),
      footer("↑↓/tab field  ←→ change  ⏎ start  esc cancel"),
  });
}

Element Tui::render_jump() {
  Elements rows;
  std::vector<json> results;
  if (jump_history_) {
    for (const auto& h : jump_results_) results.push_back(h);
  } else {
    for (const auto& a : agents_) {
      const std::string hay = a.value("id", "") + " " + a.value("title", "") + " " + a.value("topic", "") + " " +
                              a.value("summary", "");
      std::string lower_hay = hay;
      std::string lower_q = jump_.text;
      std::transform(lower_hay.begin(), lower_hay.end(), lower_hay.begin(), ::tolower);
      std::transform(lower_q.begin(), lower_q.end(), lower_q.begin(), ::tolower);
      if (lower_hay.find(lower_q) != std::string::npos) results.push_back(a);
    }
  }
  jump_sel_ = std::clamp(jump_sel_, 0, std::max(0, static_cast<int>(results.size()) - 1));
  for (std::size_t i = 0; i < results.size() && i < 200; ++i) {
    const auto& r = results[i];
    const std::string extra = jump_history_ ? one_line(r.value("snippet", "")) : one_line(r.value("summary", ""));
    Element row = hbox({state_badge(r.value("state", "")) | size(WIDTH, EQUAL, 12),
                        text(r.value("id", "")) | dim | size(WIDTH, EQUAL, 9),
                        text(fit(r.value("title", ""), 20)) | bold | size(WIDTH, EQUAL, 21),
                        text(fit(r.value("topic", ""), 14)) | dim | size(WIDTH, EQUAL, 15), text(fit(extra, 200)) | flex});
    if (static_cast<int>(i) == jump_sel_) row = row | inverted | focus;
    rows.push_back(row);
  }
  if (rows.empty()) rows.push_back(text("  no matches") | dim);
  return vbox({
      render_header(),
      separator(),
      hbox({text(jump_history_ ? " Search history: " : " Jump to: ") | bold, jump_.render(true)}),
      separator(),
      vbox(rows) | yframe | flex,
      footer("type to filter  ↑↓ select  ⏎ open  esc cancel"),
  });
}

Element Tui::render_input() {
  return vbox({render_header(), separator(), filler(),
               window(text(" " + input_title_ + " "), input_.render(true)) | size(WIDTH, LESS_THAN, 80) | center,
               filler(), footer("⏎ confirm  esc cancel")});
}

Element Tui::render_picker() {
  Elements rows;
  for (std::size_t i = 0; i < picker_items_.size(); ++i) {
    Element row = text("  " + picker_items_[i].second + "  ");
    if (static_cast<int>(i) == picker_sel_) row = row | inverted | focus;
    rows.push_back(row);
  }
  return vbox({render_header(), separator(), filler(),
               window(text(" " + picker_title_ + " "), vbox(rows) | yframe | size(HEIGHT, LESS_THAN, 15)) | center,
               filler(), footer("↑↓ select  ⏎ choose  esc cancel")});
}

Element Tui::render_help() {
  auto line = [](const std::string& k, const std::string& d) {
    return hbox({text("  " + k) | bold | size(WIDTH, EQUAL, 26), text(d)});
  };
  return vbox({
      render_header(),
      separator(),
      text(" Keys (Slack-style, with fallbacks)") | bold,
      line("Ctrl+K", "jump to any session"),
      line("Alt+Shift+Down / ]", "next session that needs you (Alt+Shift+Up / [ previous)"),
      line("Ctrl+N / n", "new session"),
      line("Tab / Shift+Tab", "move between Topics, Inbox and Sessions"),
      line("j k / arrows", "move in a list"),
      line("Enter", "open session (raw sessions attach; Ctrl+] detaches)"),
      line("y  a  d", "allow, always allow, deny the selected approval"),
      line("Esc", "back; marks the session read"),
      line("/", "search all sessions, including ended ones"),
      line("r", "revive an ended session (native resume when the agent supports it)"),
      line("x", "stop a session (SIGTERM)"),
      line("m", "move session to a topic"),
      line("t", "new topic;  p pin topic"),
      line("M / P", "pick model / permission mode (Alt+M / Alt+P inside a session)"),
      line("e", "show or hide ended sessions"),
      line("q", "quit (agents keep running)"),
      filler(),
      footer("esc close"),
  });
}

Element Tui::render() {
  switch (view_) {
    case View::Home: return render_home();
    case View::Session: return render_session();
    case View::Launcher: return render_launcher();
    case View::Jump: return render_jump();
    case View::Input: return render_input();
    case View::Picker: return render_picker();
    case View::Help: return render_help();
  }
  return text("");
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

bool Tui::on_event(const Event& e) {
  if (e == Event::Custom) return false;
  try {
    switch (view_) {
      case View::Home: return on_home(e);
      case View::Session: return on_session(e);
      case View::Launcher: return on_launcher(e);
      case View::Jump: return on_jump(e);
      case View::Input: return on_input(e);
      case View::Picker: return on_picker(e);
      case View::Help:
        if (e == Event::Escape || e == Event::Character('?') || e == Event::Character('q')) view_ = View::Home;
        return true;
    }
  } catch (const std::exception& ex) {
    flash(ex.what());
    refresh();
  }
  return true;
}

void Tui::jump_to_next_attention(int dir) {
  auto items = inbox_items();
  if (items.empty()) {
    flash("Nothing needs you.");
    return;
  }
  pane_ = Pane::Inbox;
  const int n = static_cast<int>(items.size());
  inbox_sel_ = ((inbox_sel_ + dir) % n + n) % n;
}

bool Tui::on_home(const Event& e) {
  // Global keys.
  if (e == Event::Character('q')) {
    screen_.Exit();
    return true;
  }
  if (e == Event::Character('?')) {
    view_ = View::Help;
    return true;
  }
  if (e == Event::CtrlK) {
    jump_.text.clear();
    jump_sel_ = 0;
    jump_history_ = false;
    view_ = View::Jump;
    return true;
  }
  if (e == Event::Character('/')) {
    jump_.text.clear();
    jump_sel_ = 0;
    jump_history_ = true;
    jump_results_ = call("session.search", {{"query", ""}});
    view_ = View::Jump;
    return true;
  }
  if (e == Event::CtrlN || e == Event::Character('n')) {
    start_launcher();
    return true;
  }
  if (e == kAltShiftDown || e == kAltDown || e == Event::Character(']')) {
    jump_to_next_attention(+1);
    return true;
  }
  if (e == kAltShiftUp || e == kAltUp || e == Event::Character('[')) {
    jump_to_next_attention(-1);
    return true;
  }
  if (e == Event::Tab) {
    pane_ = pane_ == Pane::Topics ? Pane::Inbox : pane_ == Pane::Inbox ? Pane::Sessions : Pane::Topics;
    return true;
  }
  if (e == Event::TabReverse) {
    pane_ = pane_ == Pane::Topics ? Pane::Sessions : pane_ == Pane::Sessions ? Pane::Inbox : Pane::Topics;
    return true;
  }
  if (e == Event::Character('i')) {
    pane_ = Pane::Inbox;
    return true;
  }
  if (e == Event::Character('e')) {
    show_ended_ = !show_ended_;
    return true;
  }
  if (e == Event::Character('t')) {
    ask("New topic", [this](const std::string& name) {
      if (name.empty()) return;
      call("topic.create", {{"name", name}});
      refresh();
      flash("Created topic " + name);
    });
    return true;
  }

  const bool down = e == Event::ArrowDown || e == Event::Character('j');
  const bool up = e == Event::ArrowUp || e == Event::Character('k');
  auto items = inbox_items();
  auto sessions = visible_sessions();

  // The agent the selection refers to, in either list.
  std::string target;
  std::int64_t target_seq = -1;
  if (pane_ == Pane::Inbox && inbox_sel_ < static_cast<int>(items.size())) {
    target = items[static_cast<std::size_t>(inbox_sel_)].value("agent", "");
    if (items[static_cast<std::size_t>(inbox_sel_)].value("kind", "") == "approval") {
      target_seq = items[static_cast<std::size_t>(inbox_sel_)].value("seq", std::int64_t{-1});
    }
  } else if (pane_ == Pane::Sessions && session_sel_ < static_cast<int>(sessions.size())) {
    target = sessions[static_cast<std::size_t>(session_sel_)].value("id", "");
  }

  switch (pane_) {
    case Pane::Topics:
      if (down) topic_sel_ = std::min(topic_sel_ + 1, static_cast<int>(topics_.size()));
      if (up) topic_sel_ = std::max(topic_sel_ - 1, 0);
      if (down || up) session_sel_ = 0;
      if (e == Event::Return) pane_ = Pane::Sessions;
      if (e == Event::Character('p') && topic_sel_ > 0) {
        const auto& t = topics_[static_cast<std::size_t>(topic_sel_ - 1)];
        call("topic.pin", {{"id", t.value("id", "")}, {"on", !t.value("pinned", false)}});
        refresh();
      }
      return true;
    case Pane::Inbox:
      if (down) inbox_sel_ = std::min(inbox_sel_ + 1, std::max(0, static_cast<int>(items.size()) - 1));
      if (up) inbox_sel_ = std::max(inbox_sel_ - 1, 0);
      break;
    case Pane::Sessions:
      if (down) session_sel_ = std::min(session_sel_ + 1, std::max(0, static_cast<int>(sessions.size()) - 1));
      if (up) session_sel_ = std::max(session_sel_ - 1, 0);
      break;
  }
  if (down || up || target.empty()) return true;

  if (e == Event::Return) {
    open_session(target);
    return true;
  }
  if (e == Event::Character('y') || e == Event::Character('a') || e == Event::Character('d')) {
    const std::string decision = e == Event::Character('y') ? "allow" : e == Event::Character('a') ? "allow_always" : "deny";
    if (target_seq >= 0) {
      call("attention.answer", {{"seq", target_seq}, {"decision", decision}});
      flash("Answered: " + decision);
      refresh();
    } else {
      answer(target, decision);
    }
    return true;
  }
  if (e == Event::Escape) {
    mark_read(target);  // dismiss a "ready" item
    return true;
  }
  if (e == Event::Character('x')) {
    call("agent.kill", {{"id", target}});
    flash("Stopping " + target + " (r revives it)");
    refresh();
    return true;
  }
  if (e == Event::Character('r')) {
    auto [rows, cols] = cli::terminal_size();
    call("agent.resume", {{"id", target}, {"env", cli::environment()}, {"rows", rows}, {"cols", cols}});
    flash("Reviving " + target);
    refresh();
    return true;
  }
  if (e == Event::Character('m')) {
    ask("Move " + target + " to topic", [this, target](const std::string& topic) {
      if (topic.empty()) return;
      call("agent.move", {{"id", target}, {"topic", topic}});
      refresh();
      flash("Moved to " + topic);
    });
    return true;
  }
  if (e == Event::Character('M')) {
    pick_setting(target, "model");
    return true;
  }
  if (e == Event::Character('P')) {
    pick_setting(target, "mode");
    return true;
  }
  return true;
}

void Tui::answer(const std::string& agent_id, const std::string& decision) {
  for (const auto& p : approvals_) {
    if (p.value("agent", "") == agent_id) {
      call("attention.answer", {{"seq", p["seq"]}, {"decision", decision}});
      flash("Answered: " + decision);
      refresh();
      return;
    }
  }
  flash("Nothing to answer for " + agent_id);
}

void Tui::open_session(const std::string& id) {
  const json* a = find_agent(id);
  if (a == nullptr) return;
  if (a->value("mode", "") == "raw" && !is_ended(a->value("state", ""))) {
    // Raw sessions take over the terminal until Ctrl+] (ADR-4).
    screen_.WithRestoredIO([id] {
      Client c = cli::connected();
      cli::attach_raw(c, id);
    })();
    mark_read(id);
    refresh();
    return;
  }
  open_id_ = id;
  scroll_ = 0;
  composer_.text.clear();
  view_ = View::Session;
  refresh();
}

bool Tui::on_session(const Event& e) {
  const json* a = find_agent(open_id_);
  const bool composer_empty = composer_.text.empty();
  if (e == Event::Escape) {
    mark_read(open_id_);
    open_id_.clear();
    view_ = View::Home;
    return true;
  }
  if (e == Event::PageUp) {
    scroll_ += 5;
    return true;
  }
  if (e == Event::PageDown) {
    scroll_ = std::max(0, scroll_ - 5);
    return true;
  }
  if (e == Event::CtrlK) {
    jump_.text.clear();
    view_ = View::Jump;
    jump_history_ = false;
    return true;
  }
  if (e == kAltShiftDown || e == kAltDown) {
    auto items = inbox_items();
    if (!items.empty()) open_session(items.front().value("agent", ""));
    return true;
  }
  if (e == Event::AltP) {
    pick_setting(open_id_, "mode");
    return true;
  }
  if (e == Event::AltM) {
    pick_setting(open_id_, "model");
    return true;
  }
  if (e == Event::CtrlR && a != nullptr && is_ended(a->value("state", ""))) {
    auto [rows, cols] = cli::terminal_size();
    call("agent.resume", {{"id", open_id_}, {"env", cli::environment()}, {"rows", rows}, {"cols", cols}});
    flash("Reviving");
    refresh();
    return true;
  }
  if (e == Event::CtrlX) {
    call("agent.kill", {{"id", open_id_}});
    flash("Stopping (Ctrl+R revives)");
    return true;
  }
  if (composer_empty && (e == Event::Character('y') || e == Event::Character('a') || e == Event::Character('d'))) {
    bool pending = false;
    for (const auto& p : approvals_) pending = pending || p.value("agent", "") == open_id_;
    if (pending) {
      answer(open_id_, e == Event::Character('y') ? "allow" : e == Event::Character('a') ? "allow_always" : "deny");
      return true;
    }
  }
  if (e == Event::Return) {
    if (composer_.text.empty()) return true;
    call("session.prompt", {{"id", open_id_}, {"text", composer_.text}});
    composer_.text.clear();
    scroll_ = 0;
    refresh();
    return true;
  }
  composer_.handle(e);
  return true;
}

void Tui::start_launcher() {
  l_field_ = 0;
  l_agent_ = 0;
  l_raw_ = 0;
  l_perm_ = 0;
  l_model_.text.clear();
  l_cmd_.text.clear();
  l_prompt_.text.clear();
  const std::string topic = selected_topic();
  l_topic_.text = topic.empty() ? "general" : topic;
  l_cwd_.text = std::filesystem::current_path().string();
  view_ = View::Launcher;
}

bool Tui::on_launcher(const Event& e) {
  constexpr int kFields = 8;
  if (e == Event::Escape) {
    view_ = View::Home;
    return true;
  }
  if (e == Event::ArrowDown || e == Event::Tab) {
    l_field_ = (l_field_ + 1) % kFields;
    return true;
  }
  if (e == Event::ArrowUp || e == Event::TabReverse) {
    l_field_ = (l_field_ + kFields - 1) % kFields;
    return true;
  }
  if (e == Event::Return) {
    launch();
    return true;
  }
  const int step = e == Event::ArrowRight ? 1 : e == Event::ArrowLeft ? -1 : 0;
  auto cycle = [step](int v, std::size_t n) { return (v + step + static_cast<int>(n)) % static_cast<int>(n); };
  switch (l_field_) {
    case 0: l_agent_ = cycle(l_agent_, kAgents.size()); break;
    case 1: l_raw_ = cycle(l_raw_, 2); break;
    case 2: l_perm_ = cycle(l_perm_, kPermModes.size()); break;
    case 3: l_model_.handle(e); break;
    case 4: l_topic_.handle(e); break;
    case 5: l_cmd_.handle(e); break;
    case 6: l_cwd_.handle(e); break;
    case 7: l_prompt_.handle(e); break;
    default: break;
  }
  return true;
}

void Tui::launch() {
  const std::string agent = kAgents[static_cast<std::size_t>(l_agent_)];
  std::vector<std::string> argv;
  if (!l_cmd_.text.empty()) {
    argv = split_words(l_cmd_.text);
  } else if (agent != "custom") {
    const auto& entry = cli::catalog().at(agent);
    argv = l_raw_ ? entry.raw : entry.acp;
  }
  if (argv.empty()) {
    flash("Enter a command for a custom agent");
    l_field_ = 5;
    return;
  }
  auto [rows, cols] = cli::terminal_size();
  json params = {{"mode", l_raw_ ? "raw" : "acp"},
                 {"argv", argv},
                 {"cwd", l_cwd_.text},
                 {"env", cli::environment()},
                 {"rows", rows},
                 {"cols", cols},
                 {"topic", l_topic_.text.empty() ? std::string("general") : l_topic_.text}};
  if (!l_raw_) {
    if (l_perm_ > 0) params["permission_mode"] = kPermModes[static_cast<std::size_t>(l_perm_)];
    if (!l_model_.text.empty()) params["model"] = l_model_.text;
    if (!l_prompt_.text.empty()) params["prompt"] = l_prompt_.text;
  }
  json a = call("agent.spawn", params);
  refresh();
  view_ = View::Home;
  flash("Started " + a.value("id", ""));
  open_session(a.value("id", ""));
}

bool Tui::on_jump(const Event& e) {
  if (e == Event::Escape) {
    view_ = open_id_.empty() ? View::Home : View::Session;
    return true;
  }
  if (e == Event::ArrowDown) {
    ++jump_sel_;
    return true;
  }
  if (e == Event::ArrowUp) {
    jump_sel_ = std::max(0, jump_sel_ - 1);
    return true;
  }
  if (e == Event::Return) {
    std::vector<std::string> ids;
    if (jump_history_) {
      for (const auto& h : jump_results_) ids.push_back(h.value("id", ""));
    } else {
      std::string q = jump_.text;
      std::transform(q.begin(), q.end(), q.begin(), ::tolower);
      for (const auto& a : agents_) {
        std::string hay = a.value("id", "") + " " + a.value("title", "") + " " + a.value("topic", "") + " " +
                          a.value("summary", "");
        std::transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
        if (hay.find(q) != std::string::npos) ids.push_back(a.value("id", ""));
      }
    }
    if (jump_sel_ < static_cast<int>(ids.size())) {
      view_ = View::Home;
      open_session(ids[static_cast<std::size_t>(jump_sel_)]);
    }
    return true;
  }
  if (jump_.handle(e)) {
    jump_sel_ = 0;
    if (jump_history_) jump_results_ = call("session.search", {{"query", jump_.text}});
  }
  return true;
}

void Tui::ask(const std::string& title, std::function<void(const std::string&)> done, std::string initial) {
  back_view_ = view_;
  input_title_ = title;
  input_.text = std::move(initial);
  input_done_ = std::move(done);
  view_ = View::Input;
}

bool Tui::on_input(const Event& e) {
  if (e == Event::Escape) {
    view_ = back_view_;
    return true;
  }
  if (e == Event::Return) {
    view_ = back_view_;
    auto done = input_done_;
    done(input_.text);
    return true;
  }
  input_.handle(e);
  return true;
}

void Tui::pick(const std::string& title, std::vector<std::pair<std::string, std::string>> items,
               std::function<void(const std::string&)> done) {
  if (items.empty()) {
    flash("Nothing to choose from");
    return;
  }
  back_view_ = view_;
  picker_title_ = title;
  picker_items_ = std::move(items);
  picker_sel_ = 0;
  picker_done_ = std::move(done);
  view_ = View::Picker;
}

// Model and permission-mode pickers list what the agent itself advertises
// (ADR-16); the daemon applies the choice through ACP.
void Tui::pick_setting(const std::string& agent_id, const std::string& key) {
  const json* a = find_agent(agent_id);
  if (a == nullptr) return;
  if (a->value("mode", "") != "acp") {
    flash("Raw sessions are configured inside the agent");
    return;
  }
  const json acp = a->value("acp", json::object());
  const json list = acp.value(key == "mode" ? "modes" : "models", json::array());
  std::vector<std::pair<std::string, std::string>> items;
  const std::string current = acp.value(key, "");
  for (const auto& m : list) {
    const std::string id = m.value("id", "");
    std::string label = m.value("name", id);
    if (label != id) label += "  (" + id + ")";
    if (id == current) label += "  ✓";
    items.emplace_back(id, label);
  }
  if (items.empty()) {
    flash("This agent does not offer " + key + " choices");
    return;
  }
  pick(key == "mode" ? "Permission mode" : "Model", items, [this, agent_id, key](const std::string& value) {
    call(key == "mode" ? "session.set_mode" : "session.set_model", {{"id", agent_id}, {"value", value}});
    flash(key + " → " + value);
    refresh();
  });
}

bool Tui::on_picker(const Event& e) {
  if (e == Event::Escape) {
    view_ = back_view_;
    return true;
  }
  if (e == Event::ArrowDown || e == Event::Character('j')) {
    picker_sel_ = std::min(picker_sel_ + 1, static_cast<int>(picker_items_.size()) - 1);
  } else if (e == Event::ArrowUp || e == Event::Character('k')) {
    picker_sel_ = std::max(picker_sel_ - 1, 0);
  } else if (e == Event::Return) {
    view_ = back_view_;
    auto done = picker_done_;
    done(picker_items_[static_cast<std::size_t>(picker_sel_)].first);
  }
  return true;
}

}  // namespace

int run() {
  if (::isatty(STDIN_FILENO) == 0 || ::isatty(STDOUT_FILENO) == 0) {
    std::fprintf(stderr, "amux: the UI needs a terminal; try `amux ls`\n");
    return 2;
  }
  Client client = cli::connected();
  auto screen = App::FullscreenAlternateScreen();
  Tui tui(std::move(client), screen);
  tui.refresh();
  auto root = CatchEvent(Renderer([&] { return tui.render(); }), [&](const Event& e) { return tui.on_event(e); });
  Loop loop(&screen, root);
  auto last = Clock::now();
  while (!loop.HasQuitted()) {
    loop.RunOnce();
    if (Clock::now() - last > std::chrono::milliseconds(400)) {
      tui.refresh();
      last = Clock::now();
      screen.PostEvent(Event::Custom);  // redraw
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  return 0;
}

}  // namespace amux::tui

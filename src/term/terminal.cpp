#include "term/terminal.hpp"

#include <vterm.h>

#include <algorithm>

namespace amux::term {

struct Callbacks {
  static int damage(VTermRect rect, void* user) {
    static_cast<Terminal*>(user)->mark_rows(rect.start_row, rect.end_row);
    return 1;
  }
  static int moverect(VTermRect dest, VTermRect src, void* user) {
    auto* t = static_cast<Terminal*>(user);
    t->mark_rows(std::min(dest.start_row, src.start_row), std::max(dest.end_row, src.end_row));
    return 1;
  }
  static int movecursor(VTermPos pos, VTermPos old, int, void* user) {
    auto* t = static_cast<Terminal*>(user);
    t->mark_rows(old.row, old.row + 1);
    t->mark_rows(pos.row, pos.row + 1);
    return 1;
  }
  static int settermprop(VTermProp prop, VTermValue* val, void* user) {
    auto* t = static_cast<Terminal*>(user);
    if (prop == VTERM_PROP_CURSORVISIBLE) {
      t->cursor_visible_ = val->boolean != 0;
      t->any_dirty_ = true;
    }
    return 1;
  }
  static void output(const char* s, size_t len, void* user) {
    static_cast<Terminal*>(user)->output_.append(s, len);
  }
};

namespace {
const VTermScreenCallbacks kScreenCallbacks = {
    .damage = &Callbacks::damage,
    .moverect = &Callbacks::moverect,
    .movecursor = &Callbacks::movecursor,
    .settermprop = &Callbacks::settermprop,
    .bell = nullptr,
    .resize = nullptr,
    .sb_pushline = nullptr,
    .sb_popline = nullptr,
    .sb_clear = nullptr,
};

void append_utf8(std::string& out, std::uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x110000) {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += "\xEF\xBF\xBD";
  }
}

void append_color(std::string& out, const VTermColor& c, bool fg) {
  if (fg ? VTERM_COLOR_IS_DEFAULT_FG(&c) : VTERM_COLOR_IS_DEFAULT_BG(&c)) {
    out += fg ? ";39" : ";49";
  } else if (VTERM_COLOR_IS_INDEXED(&c)) {
    out += fg ? ";38;5;" : ";48;5;";
    out += std::to_string(c.indexed.idx);
  } else {
    out += fg ? ";38;2;" : ";48;2;";
    out += std::to_string(c.rgb.red) + ';' + std::to_string(c.rgb.green) + ';' + std::to_string(c.rgb.blue);
  }
}

bool same_color(const VTermColor& a, const VTermColor& b) { return vterm_color_is_equal(&a, &b) != 0; }

bool same_pen(const VTermScreenCell& a, const VTermScreenCell& b) {
  return a.attrs.bold == b.attrs.bold && a.attrs.underline == b.attrs.underline &&
         a.attrs.italic == b.attrs.italic && a.attrs.blink == b.attrs.blink &&
         a.attrs.reverse == b.attrs.reverse && a.attrs.conceal == b.attrs.conceal &&
         a.attrs.strike == b.attrs.strike && same_color(a.fg, b.fg) && same_color(a.bg, b.bg);
}

void append_sgr(std::string& out, const VTermScreenCell& c) {
  out += "\x1b[0";
  if (c.attrs.bold) out += ";1";
  if (c.attrs.italic) out += ";3";
  if (c.attrs.underline) out += ";4";
  if (c.attrs.blink) out += ";5";
  if (c.attrs.reverse) out += ";7";
  if (c.attrs.conceal) out += ";8";
  if (c.attrs.strike) out += ";9";
  append_color(out, c.fg, true);
  append_color(out, c.bg, false);
  out += 'm';
}
}  // namespace

Terminal::Terminal(int rows, int cols)
    : vt_(vterm_new(rows, cols)),
      screen_(vterm_obtain_screen(vt_)),
      rows_(rows),
      cols_(cols),
      dirty_rows_(static_cast<size_t>(rows), 1) {
  vterm_set_utf8(vt_, 1);
  vterm_output_set_callback(vt_, &Callbacks::output, this);
  vterm_screen_set_callbacks(screen_, &kScreenCallbacks, this);
  vterm_screen_enable_altscreen(screen_, 1);
  vterm_screen_reset(screen_, 1);
}

Terminal::~Terminal() { vterm_free(vt_); }

void Terminal::feed(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) return;
  vterm_input_write(vt_, reinterpret_cast<const char*>(bytes.data()), bytes.size());
  vterm_screen_flush_damage(screen_);
}

void Terminal::resize(int rows, int cols) {
  if (rows == rows_ && cols == cols_) return;
  rows_ = rows;
  cols_ = cols;
  dirty_rows_.assign(static_cast<size_t>(rows), 1);
  vterm_set_size(vt_, rows, cols);
  vterm_screen_flush_damage(screen_);
  any_dirty_ = true;
}

void Terminal::mark_rows(int start, int end) {
  start = std::max(start, 0);
  end = std::min(end, rows_);
  for (int r = start; r < end; ++r) dirty_rows_[static_cast<size_t>(r)] = 1;
  any_dirty_ = true;
}

void Terminal::render_row(std::string& out, int row) const {
  out += "\x1b[" + std::to_string(row + 1) + ";1H";
  VTermScreenCell prev{};
  bool have_prev = false;
  for (int col = 0; col < cols_;) {
    VTermScreenCell cell{};
    vterm_screen_get_cell(screen_, VTermPos{row, col}, &cell);
    if (!have_prev || !same_pen(cell, prev)) {
      append_sgr(out, cell);
      prev = cell;
      have_prev = true;
    }
    if (cell.chars[0] == 0) {
      out += ' ';
    } else {
      for (int i = 0; i < VTERM_MAX_CHARS_PER_CELL && cell.chars[i] != 0; ++i) append_utf8(out, cell.chars[i]);
    }
    col += std::max<int>(cell.width, 1);
  }
  out += "\x1b[0m";
}

void Terminal::render_cursor(std::string& out) const {
  VTermPos pos{};
  vterm_state_get_cursorpos(vterm_obtain_state(vt_), &pos);
  out += "\x1b[" + std::to_string(pos.row + 1) + ';' + std::to_string(pos.col + 1) + 'H';
  out += cursor_visible_ ? "\x1b[?25h" : "\x1b[?25l";
}

std::string Terminal::render_full() {
  std::string out = "\x1b[?25l\x1b[0m\x1b[H\x1b[2J";
  for (int r = 0; r < rows_; ++r) render_row(out, r);
  render_cursor(out);
  std::fill(dirty_rows_.begin(), dirty_rows_.end(), 0);
  any_dirty_ = false;
  return out;
}

std::string Terminal::render_dirty() {
  if (!any_dirty_) return {};
  std::string out = "\x1b[?25l";
  for (int r = 0; r < rows_; ++r) {
    if (dirty_rows_[static_cast<size_t>(r)]) render_row(out, r);
  }
  render_cursor(out);
  std::fill(dirty_rows_.begin(), dirty_rows_.end(), 0);
  any_dirty_ = false;
  return out;
}

std::string Terminal::text() const {
  std::string out;
  std::vector<char> line(static_cast<size_t>(cols_) * 4 + 4);
  for (int r = 0; r < rows_; ++r) {
    VTermRect rect{r, r + 1, 0, cols_};
    size_t n = vterm_screen_get_text(screen_, line.data(), line.size(), rect);
    std::string s(line.data(), n);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    out += s;
    out += '\n';
  }
  while (out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n') out.pop_back();
  return out;
}

std::string Terminal::take_output() {
  std::string out;
  out.swap(output_);
  return out;
}

}  // namespace amux::term

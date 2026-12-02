// Terminal emulator wrapper (ADR-4: full emulation in the daemon). libvterm
// stays behind this interface so it can be replaced.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

struct VTerm;
struct VTermScreen;

namespace amux::term {

class Terminal {
 public:
  Terminal(int rows, int cols);
  ~Terminal();
  Terminal(const Terminal&) = delete;
  Terminal& operator=(const Terminal&) = delete;
  Terminal(Terminal&&) = delete;
  Terminal& operator=(Terminal&&) = delete;

  void feed(std::span<const std::uint8_t> bytes);
  void resize(int rows, int cols);
  int rows() const { return rows_; }
  int cols() const { return cols_; }

  // ANSI that repaints the whole screen on a client terminal.
  std::string render_full();
  // ANSI that repaints only rows changed since the last render.
  std::string render_dirty();
  bool dirty() const { return any_dirty_; }

  // Screen contents as plain text, one line per row, trailing spaces trimmed.
  std::string text() const;

  // Bytes the emulator wants to send back to the program (replies to
  // terminal queries such as cursor position reports).
  std::string take_output();

 private:
  friend struct Callbacks;
  void mark_rows(int start, int end);
  void render_row(std::string& out, int row) const;
  void render_cursor(std::string& out) const;

  VTerm* vt_ = nullptr;
  VTermScreen* screen_ = nullptr;
  int rows_;
  int cols_;
  std::vector<std::uint8_t> dirty_rows_;
  bool any_dirty_ = true;
  bool cursor_visible_ = true;
  std::string output_;
};

}  // namespace amux::term

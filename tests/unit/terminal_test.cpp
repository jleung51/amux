#include <gtest/gtest.h>

#include <string>

#include "term/terminal.hpp"

using amux::term::Terminal;

namespace {
void feed(Terminal& t, const std::string& s) {
  t.feed({reinterpret_cast<const std::uint8_t*>(s.data()), s.size()});
}
}  // namespace

TEST(Terminal, TracksTextAndCursorMovement) {
  Terminal t(5, 20);
  feed(t, "hello\r\nworld\x1b[1;1HJ");
  EXPECT_EQ(t.text(), "Jello\nworld\n");
}

TEST(Terminal, RendersAttributesAndOnlyDirtyRows) {
  Terminal t(3, 10);
  feed(t, "\x1b[1mbold\x1b[0m");
  std::string full = t.render_full();
  EXPECT_NE(full.find("\x1b[0;1;39;49mbold"), std::string::npos);
  EXPECT_FALSE(t.dirty());
  feed(t, "\x1b[3;1Hx");
  std::string delta = t.render_dirty();
  EXPECT_NE(delta.find("\x1b[3;1H"), std::string::npos);
  EXPECT_EQ(delta.find("\x1b[2;1H"), std::string::npos);
}

TEST(Terminal, AnswersDeviceStatusQueries) {
  Terminal t(5, 20);
  feed(t, "\x1b[2;3H\x1b[6n");
  EXPECT_EQ(t.take_output(), "\x1b[2;3R");
  EXPECT_EQ(t.take_output(), "");
}

TEST(Terminal, ResizeKeepsWorking) {
  Terminal t(5, 20);
  feed(t, "abc");
  t.resize(10, 40);
  EXPECT_EQ(t.rows(), 10);
  feed(t, "\x1b[10;1Hbottom");
  EXPECT_NE(t.text().find("bottom"), std::string::npos);
}

// Regression: libvterm 0.3.3 looped forever on REP with no previous glyph.
TEST(Terminal, RepeatWithoutPreviousGlyphTerminates) {
  Terminal t(5, 20);
  feed(t, "\x1b[1b;s1mr\r\n\x87");
  feed(t, "\xe2\x80\x8b\x1b[5b");  // zero-width glyph, then REP
  feed(t, "a\x1b[3b");
  EXPECT_NE(t.text().find("aaaa"), std::string::npos);
}

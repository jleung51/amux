// Terminal emulator wrapper: arbitrary agent output, then every render path.
#include <cstddef>
#include <cstdint>
#include <span>

#include "term/terminal.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  amux::term::Terminal t(24, 80);
  const std::size_t half = size / 2;
  t.feed(std::span<const std::uint8_t>(data, half));
  (void)t.render_dirty();
  t.resize(10, 33);
  t.feed(std::span<const std::uint8_t>(data + half, size - half));
  (void)t.render_full();
  (void)t.text();
  (void)t.take_output();
  return 0;
}

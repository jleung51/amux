#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "shim/ring.hpp"

using amux::shim::Ring;

namespace {
void push(Ring& r, const std::string& s) {
  std::size_t done = 0;
  while (done < s.size()) {
    auto w = r.writable();
    ASSERT_FALSE(w.empty());
    std::size_t n = std::min(w.size(), s.size() - done);
    std::memcpy(w.data(), s.data() + done, n);
    r.commit(n);
    done += n;
  }
}

std::string read_all(const Ring& r, std::uint64_t from) {
  std::string out;
  while (from < r.total()) {
    auto c = r.readable(from, 1000);
    out.append(reinterpret_cast<const char*>(c.data()), c.size());
    from += c.size();
  }
  return out;
}
}  // namespace

TEST(Ring, NeverOverwritesUnackedData) {
  std::vector<std::uint8_t> storage(8);
  Ring r(storage.data(), storage.size());
  push(r, "abcdefgh");
  EXPECT_EQ(r.free_space(), 0u);
  EXPECT_TRUE(r.writable().empty());
  EXPECT_EQ(read_all(r, 0), "abcdefgh");
}

TEST(Ring, WrapsAroundAfterAck) {
  std::vector<std::uint8_t> storage(8);
  Ring r(storage.data(), storage.size());
  push(r, "abcdef");
  r.ack(4);
  push(r, "ghijkl");
  EXPECT_EQ(r.total(), 12u);
  EXPECT_EQ(read_all(r, 4), "efghijkl");
  EXPECT_TRUE(r.readable(3, 10).empty());  // before the acked window
  EXPECT_TRUE(r.readable(12, 10).empty());  // past the end
}

TEST(Ring, AckIsClampedAndMonotonic) {
  std::vector<std::uint8_t> storage(8);
  Ring r(storage.data(), storage.size());
  push(r, "abc");
  r.ack(100);
  EXPECT_EQ(r.acked(), 3u);
  r.ack(1);
  EXPECT_EQ(r.acked(), 3u);
}

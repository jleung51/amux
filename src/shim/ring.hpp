// Output ring for the shim: holds agent output that the daemon has not yet
// acknowledged, addressed by a monotonically increasing byte offset.
//
// The ring never overwrites unacknowledged bytes. When it is full the shim
// stops reading from the agent, so the agent blocks on write until the daemon
// catches up. Nothing is lost while the daemon is down.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace amux::shim {

class Ring {
 public:
  Ring(std::uint8_t* storage, std::size_t capacity) noexcept : buf_(storage), cap_(capacity) {}

  std::uint64_t acked() const noexcept { return acked_; }
  std::uint64_t total() const noexcept { return total_; }
  std::size_t capacity() const noexcept { return cap_; }
  std::size_t used() const noexcept { return static_cast<std::size_t>(total_ - acked_); }
  std::size_t free_space() const noexcept { return cap_ - used(); }

  // Contiguous free region where new agent output can be read into.
  std::span<std::uint8_t> writable() noexcept {
    const std::size_t pos = static_cast<std::size_t>(total_ % cap_);
    const std::size_t n = std::min(free_space(), cap_ - pos);
    return {buf_ + pos, n};
  }

  void commit(std::size_t n) noexcept { total_ += std::min(n, free_space()); }

  // Contiguous bytes starting at `offset`, at most `max` long. Empty if the
  // offset is outside [acked, total).
  std::span<const std::uint8_t> readable(std::uint64_t offset, std::size_t max) const noexcept {
    if (offset < acked_ || offset >= total_) return {};
    const std::size_t pos = static_cast<std::size_t>(offset % cap_);
    const std::size_t avail = static_cast<std::size_t>(total_ - offset);
    const std::size_t n = std::min({avail, cap_ - pos, max});
    return {buf_ + pos, n};
  }

  // Releases everything before `offset`. Offsets outside the held window are
  // clamped, so a confused peer cannot corrupt the ring.
  void ack(std::uint64_t offset) noexcept {
    if (offset > total_) offset = total_;
    if (offset > acked_) acked_ = offset;
  }

 private:
  std::uint8_t* buf_;
  std::size_t cap_;
  std::uint64_t acked_ = 0;
  std::uint64_t total_ = 0;
};

}  // namespace amux::shim

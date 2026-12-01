// Binary framing shared by the shim, the daemon and clients.
//
// Everything here is header-only, allocation-free and noexcept so the shim
// (built without exceptions) can use it. Every length read from the wire is
// checked against a hard cap before it is trusted.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace amux::proto {

// ---------------------------------------------------------------------------
// Little-endian helpers
// ---------------------------------------------------------------------------

inline void put_u16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v);
  p[1] = static_cast<std::uint8_t>(v >> 8);
}
inline void put_u32(std::uint8_t* p, std::uint32_t v) noexcept {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
inline void put_u64(std::uint8_t* p, std::uint64_t v) noexcept {
  for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
inline std::uint16_t get_u16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
inline std::uint32_t get_u32(const std::uint8_t* p) noexcept {
  std::uint32_t v = 0;
  for (int i = 3; i >= 0; --i) v = (v << 8) | p[i];
  return v;
}
inline std::uint64_t get_u64(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
  return v;
}

enum class DecodeStatus : std::uint8_t { Ok, NeedMore, TooLarge };

// ---------------------------------------------------------------------------
// Shim protocol: [u8 type][u32 length][payload]
// ---------------------------------------------------------------------------

enum class ShimMsg : std::uint8_t {
  Data = 1,        // shim -> daemon: u64 offset, bytes
  Input = 2,       // daemon -> shim: bytes for the agent's stdin / PTY
  Resize = 3,      // daemon -> shim: u16 rows, u16 cols
  Signal = 4,      // daemon -> shim: u32 signal number
  Status = 5,      // shim -> daemon: see ShimStatus
  Ack = 6,         // daemon -> shim: u64 offset persisted by the daemon
  ReplayFrom = 7,  // daemon -> shim: u64 offset to resume streaming from
  Exit = 8,        // shim -> daemon: i32 wait status, u64 final offset
  Close = 9,       // daemon -> shim: exit recorded, the shim may terminate
  SpecField = 10,  // daemon -> shim (spec fd): key '\0' value
  Ready = 11,      // shim -> daemon (spec fd): u8 ok, i32 shim pid, i32 child pid, message
};

inline constexpr std::size_t kShimHeaderSize = 5;
inline constexpr std::uint32_t kMaxShimPayload = 256 * 1024;
inline constexpr std::size_t kMaxDataChunk = 64UL * 1024;

struct ShimFrame {
  ShimMsg type{};
  std::span<const std::uint8_t> payload;
};

struct ShimDecode {
  DecodeStatus status = DecodeStatus::NeedMore;
  std::size_t consumed = 0;
  ShimFrame frame;
};

inline ShimDecode decode_shim_frame(std::span<const std::uint8_t> buf) noexcept {
  ShimDecode r;
  if (buf.size() < kShimHeaderSize) return r;
  const std::uint32_t len = get_u32(buf.data() + 1);
  if (len > kMaxShimPayload) {
    r.status = DecodeStatus::TooLarge;
    return r;
  }
  if (buf.size() - kShimHeaderSize < len) return r;
  r.status = DecodeStatus::Ok;
  r.consumed = kShimHeaderSize + len;
  r.frame.type = static_cast<ShimMsg>(buf[0]);
  r.frame.payload = buf.subspan(kShimHeaderSize, len);
  return r;
}

// Writes a header for a frame whose payload follows; returns header size.
inline std::size_t put_shim_header(std::uint8_t* out, ShimMsg type, std::uint32_t len) noexcept {
  out[0] = static_cast<std::uint8_t>(type);
  put_u32(out + 1, len);
  return kShimHeaderSize;
}

struct ShimStatus {
  std::int32_t child_pid = 0;
  bool exited = false;
  std::int32_t wait_status = 0;
  std::uint64_t acked = 0;  // first offset still held in the ring
  std::uint64_t total = 0;  // offset one past the last byte read from the agent
  std::uint8_t transport = 0;  // 0 = pty, 1 = stdio
};
inline constexpr std::size_t kShimStatusSize = 4 + 1 + 4 + 8 + 8 + 1;

inline void encode_status(std::uint8_t* p, const ShimStatus& s) noexcept {
  put_u32(p, static_cast<std::uint32_t>(s.child_pid));
  p[4] = s.exited ? 1 : 0;
  put_u32(p + 5, static_cast<std::uint32_t>(s.wait_status));
  put_u64(p + 9, s.acked);
  put_u64(p + 17, s.total);
  p[25] = s.transport;
}

inline bool decode_status(std::span<const std::uint8_t> p, ShimStatus& s) noexcept {
  if (p.size() != kShimStatusSize) return false;
  s.child_pid = static_cast<std::int32_t>(get_u32(p.data()));
  s.exited = p[4] != 0;
  s.wait_status = static_cast<std::int32_t>(get_u32(p.data() + 5));
  s.acked = get_u64(p.data() + 9);
  s.total = get_u64(p.data() + 17);
  s.transport = p[25];
  return true;
}

// ---------------------------------------------------------------------------
// Client protocol: [u32 length][u8 channel][payload]
// Channel 0 carries JSON-RPC 2.0; channels 1+ carry binary streams.
// ---------------------------------------------------------------------------

inline constexpr std::size_t kClientHeaderSize = 5;
inline constexpr std::uint32_t kMaxClientPayload = 16 * 1024 * 1024;
inline constexpr std::uint8_t kControlChannel = 0;
inline constexpr std::uint8_t kTerminalChannel = 1;

struct ClientFrame {
  std::uint8_t channel = 0;
  std::span<const std::uint8_t> payload;
};

struct ClientDecode {
  DecodeStatus status = DecodeStatus::NeedMore;
  std::size_t consumed = 0;
  ClientFrame frame;
};

inline ClientDecode decode_client_frame(std::span<const std::uint8_t> buf) noexcept {
  ClientDecode r;
  if (buf.size() < kClientHeaderSize) return r;
  const std::uint32_t len = get_u32(buf.data());
  if (len > kMaxClientPayload) {
    r.status = DecodeStatus::TooLarge;
    return r;
  }
  if (buf.size() - kClientHeaderSize < len) return r;
  r.status = DecodeStatus::Ok;
  r.consumed = kClientHeaderSize + len;
  r.frame.channel = buf[4];
  r.frame.payload = buf.subspan(kClientHeaderSize, len);
  return r;
}

inline std::size_t put_client_header(std::uint8_t* out, std::uint8_t channel, std::uint32_t len) noexcept {
  put_u32(out, len);
  out[4] = channel;
  return kClientHeaderSize;
}

inline std::string_view as_string_view(std::span<const std::uint8_t> s) noexcept {
  return {reinterpret_cast<const char*>(s.data()), s.size()};
}

inline std::span<const std::uint8_t> as_bytes(std::string_view s) noexcept {
  return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

}  // namespace amux::proto

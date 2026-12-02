// Shim protocol decoder: arbitrary bytes from a (possibly confused) peer.
#include <cstddef>
#include <cstdint>
#include <span>

#include "proto/wire.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  std::span<const std::uint8_t> buf(data, size);
  while (!buf.empty()) {
    auto d = amux::proto::decode_shim_frame(buf);
    if (d.status != amux::proto::DecodeStatus::Ok) break;
    if (d.frame.type == amux::proto::ShimMsg::Status) {
      amux::proto::ShimStatus s;
      (void)amux::proto::decode_status(d.frame.payload, s);
    }
    buf = buf.subspan(d.consumed);
  }
  return 0;
}

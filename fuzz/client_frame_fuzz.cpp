// Client protocol decoder plus the JSON-RPC parse every control frame goes through.
#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <span>

#include "proto/wire.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  std::span<const std::uint8_t> buf(data, size);
  while (!buf.empty()) {
    auto d = amux::proto::decode_client_frame(buf);
    if (d.status != amux::proto::DecodeStatus::Ok) break;
    if (d.frame.channel == amux::proto::kControlChannel) {
      auto j = nlohmann::json::parse(amux::proto::as_string_view(d.frame.payload), nullptr, false);
      if (j.is_object()) (void)j.value("method", std::string());
    }
    buf = buf.subspan(d.consumed);
  }
  return 0;
}

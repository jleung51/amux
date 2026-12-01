// ACP agent output: line splitting, message classification and rendering.
#include <cstddef>
#include <cstdint>
#include <span>

#include "acp/acp.hpp"

using namespace amux::acp;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  LineSplitter splitter(4096);
  splitter.reset(0);
  splitter.feed(std::span<const std::uint8_t>(data, size), [](std::string_view line, std::uint64_t) {
    Message m = classify(line);
    if (m.kind == Kind::Notification) (void)describe_update(m.params);
    if (m.kind == Kind::Request) {
      (void)describe_permission(m.params);
      (void)pick_option(m.params, Decision::AllowOnce);
      (void)pick_option(m.params, Decision::Reject);
    }
  });
  return 0;
}

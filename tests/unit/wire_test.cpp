#include <gtest/gtest.h>

#include <vector>

#include "proto/wire.hpp"

using namespace amux::proto;

TEST(Wire, ShimFrameRoundTrip) {
  std::vector<std::uint8_t> buf(kShimHeaderSize + 3);
  put_shim_header(buf.data(), ShimMsg::Input, 3);
  buf[5] = 'a';
  buf[6] = 'b';
  buf[7] = 'c';
  auto d = decode_shim_frame(buf);
  ASSERT_EQ(d.status, DecodeStatus::Ok);
  EXPECT_EQ(d.consumed, buf.size());
  EXPECT_EQ(d.frame.type, ShimMsg::Input);
  EXPECT_EQ(as_string_view(d.frame.payload), "abc");
}

TEST(Wire, ShimFrameNeedsMoreUntilComplete) {
  std::vector<std::uint8_t> buf(kShimHeaderSize + 10);
  put_shim_header(buf.data(), ShimMsg::Data, 10);
  for (std::size_t n = 0; n < buf.size(); ++n) {
    EXPECT_EQ(decode_shim_frame(std::span(buf).first(n)).status, DecodeStatus::NeedMore) << n;
  }
  EXPECT_EQ(decode_shim_frame(buf).status, DecodeStatus::Ok);
}

TEST(Wire, ShimFrameRejectsOversizedLengthBeforeAllocating) {
  std::uint8_t hdr[kShimHeaderSize];
  put_shim_header(hdr, ShimMsg::Data, kMaxShimPayload + 1);
  EXPECT_EQ(decode_shim_frame(hdr).status, DecodeStatus::TooLarge);
}

TEST(Wire, ClientFrameRoundTrip) {
  std::vector<std::uint8_t> buf(kClientHeaderSize + 2);
  put_client_header(buf.data(), kTerminalChannel, 2);
  buf[5] = 'h';
  buf[6] = 'i';
  auto d = decode_client_frame(buf);
  ASSERT_EQ(d.status, DecodeStatus::Ok);
  EXPECT_EQ(d.frame.channel, kTerminalChannel);
  EXPECT_EQ(as_string_view(d.frame.payload), "hi");
  std::uint8_t big[kClientHeaderSize];
  put_client_header(big, 0, kMaxClientPayload + 1);
  EXPECT_EQ(decode_client_frame(big).status, DecodeStatus::TooLarge);
}

TEST(Wire, StatusRoundTrip) {
  ShimStatus s{1234, true, 256, 100, 5000, 1};
  std::uint8_t buf[kShimStatusSize];
  encode_status(buf, s);
  ShimStatus out;
  ASSERT_TRUE(decode_status(buf, out));
  EXPECT_EQ(out.child_pid, 1234);
  EXPECT_TRUE(out.exited);
  EXPECT_EQ(out.wait_status, 256);
  EXPECT_EQ(out.acked, 100u);
  EXPECT_EQ(out.total, 5000u);
  EXPECT_EQ(out.transport, 1);
  EXPECT_FALSE(decode_status(std::span(buf).first(kShimStatusSize - 1), out));
}

TEST(Wire, U64LittleEndian) {
  std::uint8_t b[8];
  put_u64(b, 0x0102030405060708ULL);
  EXPECT_EQ(b[0], 0x08);
  EXPECT_EQ(b[7], 0x01);
  EXPECT_EQ(get_u64(b), 0x0102030405060708ULL);
}

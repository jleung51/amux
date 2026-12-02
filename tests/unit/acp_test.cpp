#include <gtest/gtest.h>

#include <vector>

#include "acp/acp.hpp"

using namespace amux::acp;

TEST(Acp, ClassifiesMessages) {
  EXPECT_EQ(classify(R"({"jsonrpc":"2.0","id":3,"method":"session/request_permission","params":{}})").kind,
            Kind::Request);
  EXPECT_EQ(classify(R"({"jsonrpc":"2.0","method":"session/update","params":{}})").kind, Kind::Notification);
  auto r = classify(R"({"jsonrpc":"2.0","id":7,"result":{"sessionId":"s"}})");
  EXPECT_EQ(r.kind, Kind::Response);
  EXPECT_EQ(r.id, 7);
  auto e = classify(R"({"jsonrpc":"2.0","id":"x","error":{"code":1,"message":"no"}})");
  EXPECT_EQ(e.kind, Kind::Response);
  EXPECT_TRUE(e.error.is_object());
  EXPECT_EQ(classify("not json").kind, Kind::Invalid);
  EXPECT_EQ(classify("[1,2]").kind, Kind::Invalid);
  EXPECT_EQ(classify(R"({"id":{"bad":1},"result":1})").kind, Kind::Invalid);
}

TEST(Acp, PicksPermissionOptionsByKind) {
  json params = json::parse(R"({"options":[
    {"optionId":"a","name":"Allow","kind":"allow_once"},
    {"optionId":"b","name":"Always","kind":"allow_always"},
    {"optionId":"r","name":"Reject","kind":"reject_once"}]})");
  EXPECT_EQ(pick_option(params, Decision::AllowOnce), "a");
  EXPECT_EQ(pick_option(params, Decision::AllowAlways), "b");
  EXPECT_EQ(pick_option(params, Decision::Reject), "r");
  json only_always = json::parse(R"({"options":[{"optionId":"b","kind":"allow_always"}]})");
  EXPECT_EQ(pick_option(only_always, Decision::AllowOnce), "b");
  EXPECT_EQ(pick_option(only_always, Decision::Reject), std::nullopt);
  EXPECT_EQ(pick_option(json::array(), Decision::AllowOnce), std::nullopt);
}

TEST(Acp, DescribesUpdates) {
  auto t = describe_update(json::parse(
      R"({"update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"hi"}}})"));
  ASSERT_TRUE(t);
  EXPECT_EQ(t->kind, "agent");
  EXPECT_EQ(t->text, "hi");
  EXPECT_TRUE(t->merge);
  auto tool = describe_update(json::parse(R"({"update":{"sessionUpdate":"tool_call","title":"Read file","status":"pending"}})"));
  ASSERT_TRUE(tool);
  EXPECT_EQ(tool->text, "Read file (pending)");
  EXPECT_FALSE(describe_update(json::parse(R"({"update":{"sessionUpdate":"current_mode_update"}})")));
  EXPECT_FALSE(describe_update(json(42)));
}

TEST(Acp, LineSplitterReportsEndOffsets) {
  LineSplitter s;
  s.reset(100);
  std::vector<std::pair<std::string, std::uint64_t>> lines;
  auto cb = [&](std::string_view l, std::uint64_t end) { lines.emplace_back(std::string(l), end); };
  std::string a = "one\r\ntw";
  std::string b = "o\nthree";
  s.feed({reinterpret_cast<const std::uint8_t*>(a.data()), a.size()}, cb);
  s.feed({reinterpret_cast<const std::uint8_t*>(b.data()), b.size()}, cb);
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(lines[0], (std::pair<std::string, std::uint64_t>{"one", 105}));
  EXPECT_EQ(lines[1], (std::pair<std::string, std::uint64_t>{"two", 109}));
  EXPECT_EQ(s.pending_start(), 109u);
}

TEST(Acp, LineSplitterDropsOverlongLines) {
  LineSplitter s(4);
  std::vector<std::string> lines;
  std::string in = "toolong\nok\n";
  s.feed({reinterpret_cast<const std::uint8_t*>(in.data()), in.size()},
         [&](std::string_view l, std::uint64_t) { lines.emplace_back(l); });
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0], "ok");
  EXPECT_EQ(s.dropped_lines(), 1u);
}

TEST(Acp, EncodesOneLinePerMessage) {
  std::string s = encode(make_request(1, "initialize", initialize_params()));
  EXPECT_EQ(s.back(), '\n');
  EXPECT_EQ(s.find('\n'), s.size() - 1);
  EXPECT_EQ(json::parse(s)["params"]["protocolVersion"], kProtocolVersion);
}

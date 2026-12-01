#include <gtest/gtest.h>

#include <filesystem>

#include <unistd.h>

#include "store/store.hpp"

using namespace amux::store;
using json = nlohmann::json;

namespace {
std::filesystem::path temp_db() {
  auto dir = std::filesystem::temp_directory_path() / ("amux-store-test-" + std::to_string(::getpid()));
  std::filesystem::create_directories(dir);
  auto p = dir / "amux.db";
  std::filesystem::remove(p);
  return p;
}

AgentRecord sample() {
  AgentRecord a;
  a.id = "abc12345";
  a.mode = "acp";
  a.state = "starting";
  a.cwd = "/tmp";
  a.argv = {"agent"};
  a.initial_prompt = "hi";
  return a;
}
}  // namespace

TEST(Store, PendingRequestsSurviveReopen) {
  auto path = temp_db();
  std::int64_t seq = 0;
  {
    Store s(path);
    s.insert_agent(sample());
    PendingRequest p;
    p.agent_id = "abc12345";
    p.rpc_id = "perm-1";
    p.method = "session/request_permission";
    p.params = {{"options", json::array()}};
    seq = s.add_pending(p);
    s.set_acked("abc12345", 42);
  }
  Store s(path);
  auto pending = s.pending(std::string("abc12345"));
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].rpc_id, "perm-1");
  EXPECT_EQ(s.get_agent("abc12345")->acked, 42);
  EXPECT_EQ(s.get_agent("abc12345")->initial_prompt, "hi");
  s.resolve_pending(seq, {{"optionId", "allow"}});
  EXPECT_TRUE(s.pending(std::nullopt).empty());
}

TEST(Store, OutboundRequestsAreTakenOnce) {
  Store s(temp_db());
  s.insert_agent(sample());
  auto id1 = s.alloc_rpc_id("abc12345");
  auto id2 = s.alloc_rpc_id("abc12345");
  EXPECT_EQ(id2, id1 + 1);
  s.add_outbound({"abc12345", id1, "initialize", json::object()});
  EXPECT_EQ(s.take_outbound("abc12345", id1)->method, "initialize");
  EXPECT_FALSE(s.take_outbound("abc12345", id1));
}

TEST(Store, TranscriptMergesStreamingChunks) {
  Store s(temp_db());
  s.insert_agent(sample());
  s.add_transcript("abc12345", "agent", "Hel", true);
  s.add_transcript("abc12345", "agent", "lo", true);
  s.add_transcript("abc12345", "tool", "Read", false);
  s.add_transcript("abc12345", "agent", "Done", true);
  auto t = s.transcript("abc12345", 0);
  ASSERT_EQ(t.size(), 3u);
  EXPECT_EQ(t[0].text, "Hello");
  EXPECT_EQ(t[2].text, "Done");
}

TEST(Store, LiveAgentsExcludeTerminalStates) {
  Store s(temp_db());
  s.insert_agent(sample());
  EXPECT_EQ(s.list_agents(true).size(), 1u);
  s.set_exit("abc12345", 0, "exited");
  EXPECT_TRUE(s.list_agents(true).empty());
  EXPECT_EQ(s.list_agents(false).size(), 1u);
}

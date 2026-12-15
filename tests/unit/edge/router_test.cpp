#include "edge/router.hpp"

#include <gtest/gtest.h>

using confide::common::ErrCode;
using confide::edge::EdgeConfig;
using confide::edge::NeighborCfg;
using confide::edge::RouteCfg;
using confide::edge::Router;

namespace {

EdgeConfig config() {
  EdgeConfig c;
  c.name = "edge1";
  c.hop_down_s = 30;
  c.max_hops = 4;
  c.neighbors = {
      NeighborCfg{.name = "siteA", .host = "a", .send_to = {"siteB", "siteD"}},
      NeighborCfg{.name = "siteB", .host = "b", .send_to = {}},
      NeighborCfg{.name = "siteB2", .host = "b2"},
      NeighborCfg{.name = "edge2", .host = "e2", .send_to = {"siteA"}},
      NeighborCfg{.name = "core", .host = "core", .send_any = true},
  };
  c.routes = {
      RouteCfg{.destination = "siteB", .next = {"siteB", "siteB2"}},
      RouteCfg{.destination = "*", .next = {"edge2"}},
      RouteCfg{.destination = "siteA", .next = {"siteA"}},
  };
  return c;
}

struct FakeClock {
  std::chrono::steady_clock::time_point now{};
};

}  // namespace

TEST(EdgeRouter, Policy) {
  const auto cfg = config();
  const Router r(cfg);
  EXPECT_TRUE(r.check_policy("siteA", "siteB"));
  EXPECT_EQ(r.check_policy("siteA", "siteC").error().code, ErrCode::forbidden);
  EXPECT_EQ(r.check_policy("siteB", "siteA").error().code, ErrCode::forbidden);  // receive only
  EXPECT_TRUE(r.check_policy("core", "anything"));
  EXPECT_EQ(r.check_policy("stranger", "siteB").error().code, ErrCode::forbidden);
}

TEST(EdgeRouter, ExactRouteBeforeDefault) {
  const auto cfg = config();
  const Router r(cfg);
  auto b = r.next_hops("siteB");
  ASSERT_TRUE(b);
  ASSERT_EQ(b->size(), 2U);
  EXPECT_EQ((*b)[0]->name, "siteB");
  EXPECT_EQ(r.next_hops("siteA").value()[0]->name, "siteA");  // exact after "*"
  EXPECT_EQ(r.next_hops("siteD").value()[0]->name, "edge2");  // default
  auto none = EdgeConfig{config()};
  none.routes.erase(none.routes.begin() + 1);
  const Router r2(none);
  EXPECT_EQ(r2.next_hops("siteD").error().code, ErrCode::unknown_destination);
}

TEST(EdgeRouter, DownHopsAreSkippedUntilTheyExpire) {
  const auto cfg = config();
  FakeClock clock;
  Router r(cfg, [&] { return clock.now; });
  r.mark_down("siteB");
  auto hops = r.next_hops("siteB");
  ASSERT_EQ(hops->size(), 1U);
  EXPECT_EQ((*hops)[0]->name, "siteB2");
  r.mark_down("siteB2");
  EXPECT_EQ(r.next_hops("siteB").error().code, ErrCode::unavailable);
  clock.now += std::chrono::seconds{31};
  EXPECT_EQ(r.next_hops("siteB")->size(), 2U);
  r.mark_down("siteB");
  r.mark_up("siteB");
  EXPECT_FALSE(r.is_down("siteB"));
}

TEST(EdgeRouter, ViaLoopAndHopLimit) {
  const auto cfg = config();
  const Router r(cfg);
  EXPECT_TRUE(r.check_via(""));
  EXPECT_TRUE(r.check_via("edge0, edge2"));
  auto loop = r.check_via("edge2, edge1");
  ASSERT_FALSE(loop);
  EXPECT_EQ(loop.error().code, ErrCode::unknown_destination);
  EXPECT_NE(loop.error().detail.find("routing loop via edge2, edge1, edge1"), std::string::npos);
  EXPECT_TRUE(r.check_via("a, b, c"));          // 3 + this edge = 4
  EXPECT_FALSE(r.check_via("a, b, c, d"));      // would be 5
  EXPECT_EQ(r.append_via(""), "edge1");
  EXPECT_EQ(r.append_via(" edge0 "), "edge0, edge1");
  EXPECT_EQ(Router::split_via(" a,b ,, c"), (std::vector<std::string>{"a", "b", "c"}));
}

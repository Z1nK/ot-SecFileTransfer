#include "edge/audit.hpp"

#include <gtest/gtest.h>

#include <mutex>
#include <string>
#include <vector>

using confide::edge::AuditLog;
using confide::edge::DenyRecord;
using confide::edge::RelayRecord;

namespace {

class Lines final : public confide::logging::ILogSink {
public:
  explicit Lines(std::vector<std::string>& out) : out_(out) {}
  void write(confide::logging::LogLevel, std::string_view line) override { out_.emplace_back(line); }

private:
  std::vector<std::string>& out_;
};

}  // namespace

TEST(AuditLog, RelayedLineHasMetadataOnly) {
  std::vector<std::string> lines;
  AuditLog log(std::make_unique<Lines>(lines), false);
  log.relayed(RelayRecord{.tx = "tx-1", .from = "siteA", .dest = "siteB", .next = "siteB",
                          .via = {"edge1"}, .requests = 2, .files = 1, .bytes = 42,
                          .paths = {"secret/plan.pdf"}, .ms = 7, .result = "ok"});
  ASSERT_EQ(lines.size(), 1U);
  const auto& l = lines[0];
  EXPECT_NE(l.find(R"("event":"relayed")"), std::string::npos);
  EXPECT_NE(l.find(R"("tx":"tx-1")"), std::string::npos);
  EXPECT_NE(l.find(R"("via":["edge1"])"), std::string::npos);
  EXPECT_NE(l.find(R"("bytes":42)"), std::string::npos);
  EXPECT_EQ(l.find("plan.pdf"), std::string::npos);  // log_paths is off
}

TEST(AuditLog, PathsOnlyWithLogPaths) {
  std::vector<std::string> lines;
  AuditLog log(std::make_unique<Lines>(lines), true);
  log.relayed(RelayRecord{.paths = {"a/b.txt"}, .result = "ok"});
  EXPECT_NE(lines.at(0).find("a/b.txt"), std::string::npos);
}

TEST(AuditLog, DenialsAreRateLimitedPerSource) {
  std::vector<std::string> lines;
  auto now = std::chrono::system_clock::now();
  AuditLog log(std::make_unique<Lines>(lines), false, [&] { return now; });
  for (int i = 0; i < 5; ++i) {
    log.denied(DenyRecord{.source = "10.0.0.9", .from_ip = "10.0.0.9", .reason = "bad cert"});
  }
  log.denied(DenyRecord{.source = "siteB", .from = "siteB", .dest = "x", .reason = "send_to"});
  ASSERT_EQ(lines.size(), 2U);  // first of each source
  log.flush();
  EXPECT_EQ(lines.size(), 2U);  // minute not over
  now += std::chrono::seconds{61};
  log.flush();
  ASSERT_EQ(lines.size(), 3U);
  EXPECT_NE(lines[2].find(R"("event":"denied_summary")"), std::string::npos);
  EXPECT_NE(lines[2].find(R"("count":4)"), std::string::npos);
  log.denied(DenyRecord{.source = "10.0.0.9", .from_ip = "10.0.0.9", .reason = "again"});
  EXPECT_EQ(lines.size(), 4U);  // a new window logs at once
}

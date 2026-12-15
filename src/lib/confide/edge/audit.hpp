#pragma once
// The edge's logs (edge_arch.md §10.2): everything goes to stdout, one JSON
// object per line, and never payload, tokens or Authorization headers.
//
//   relayed  one line per relayed upstream connection
//   denied   refused handshakes, send_to refusals, routing loops, bad
//            requests; rate-limited per source: the first in a minute is
//            logged, the rest are counted into one `denied_summary` line.

#include "logging/sink.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace confide::edge {

// stdout, one lock for every writer in the process, so the technical log's
// writer thread and the relay threads never interleave inside a line.
class StdoutSink final : public logging::ILogSink {
public:
  void write(logging::LogLevel level, std::string_view line) override;
  static std::mutex& mutex();
};

struct RelayRecord {
  std::string tx{};           // transaction id from the path; empty if none
  std::string from{};         // upstream neighbour
  std::string dest{};         // X-Confide-Destination
  std::string next{};         // neighbour it was relayed to
  std::vector<std::string> via{};  // X-Confide-Via as sent on
  std::uint32_t requests = 0;
  std::uint32_t files = 0;  // PUTs relayed
  std::uint64_t bytes = 0;  // request body bytes relayed
  std::vector<std::string> paths{};  // only with log_paths
  std::int64_t ms = 0;
  std::string result{};       // "ok" or the error code of the last failure
};

struct DenyRecord {
  std::string source{};      // rate-limit key: certificate name, neighbour or IP
  std::string from_ip{};
  std::string from{};      // neighbour, once identified
  std::string cert{};      // certificate subject, if not a neighbour
  std::string dest{};
  std::string reason{};
};

class AuditLog {
public:
  using Clock = std::function<std::chrono::system_clock::time_point()>;

  AuditLog(std::unique_ptr<logging::ILogSink> sink, bool log_paths,
           Clock clock = std::chrono::system_clock::now);

  void relayed(const RelayRecord& r);
  void denied(const DenyRecord& d);

  // Writes the summary lines of sources whose minute is over. Called by a
  // timer, so a burst's count is not held back until the next refusal.
  void flush();

  bool log_paths() const { return log_paths_; }

private:
  struct Window {
    std::chrono::system_clock::time_point start;
    std::uint64_t suppressed = 0;
    std::string last_reason;
  };
  void write(const std::string& line);
  std::string summary(const std::string& source, const Window& w) const;

  std::unique_ptr<logging::ILogSink> sink_;
  bool log_paths_;
  Clock clock_;
  std::mutex mu_;
  std::map<std::string, Window> windows_;
};

}  // namespace confide::edge

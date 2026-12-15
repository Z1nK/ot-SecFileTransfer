#pragma once
// confide-edge's configuration, edge.toml (edge_arch.md §4.2, §5.4, §6,
// §10, Appendix A.4). Plain data, validated by load_config().

#include "common/error.hpp"
#include "logging/sink.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace confide::edge {

using common::Result;

// [listener]: the relay port, serving exactly a server's /internal API (E-7).
struct ListenerCfg {
  std::string bind = "0.0.0.0";
  std::uint16_t port = 8443;
  std::uint32_t threads = 0;  // 0 = hardware_concurrency
};

// [tls]: presented to both sides, as server to upstreams and as client to
// downstreams, so it needs serverAuth and clientAuth.
struct EdgeTlsCfg {
  std::filesystem::path cert;
  std::filesystem::path key;
};

// [management]: GET /status, plain HTTP, never on the relay port (§10.1).
struct ManagementCfg {
  bool enabled = true;
  std::string bind = "127.0.0.1";
  std::uint16_t port = 9090;
  // Bearer token for /status; may be empty only on a loopback address.
  std::string token{};
};

// [buffer] (§6.2-§6.4). Only `end_to_end` acknowledgement in this version.
struct BufferCfg {
  std::uint64_t max_bytes = 2ULL << 30;
  std::uint64_t per_conn_bytes = 512ULL << 20;
  std::uint64_t chunk_bytes = 1ULL << 20;
  std::uint32_t min_stream_chunks = 2;
  std::uint32_t max_streams = 64;
  double high_mark = 1.0;   // stop reading at this share of a stream's cap
  double low_mark = 0.75;   // read again below this share
  std::uint32_t max_drain_s = 120;  // cap = min(per_conn_bytes, drain rate x this)
  std::uint64_t initial_conn_bytes = 16ULL << 20;  // cap before a rate is measured
  std::uint32_t sender_io_timeout_s = 300;  // what the senders use (forwarder io_timeout)
  std::uint32_t stall_s = 60;  // no downstream progress this long -> abort
  bool allow_unlocked = false;  // run even if the pool can't be mlock()ed
};

// [[neighbor]] (§5.4): a machine on either side.
struct NeighborCfg {
  std::string name{};
  std::string host{};          // for routes towards it
  std::uint16_t port = 8443;
  std::filesystem::path ca{};  // signs its certificate
  std::string cert_name{};     // in its certificate; default host
  // Destinations pushes from it may name. send_any = ["*"].
  std::vector<std::string> send_to{};
  bool send_any = false;
};

// [[route]] (§4.2): destination server -> next hops, tried in order.
struct RouteCfg {
  std::string destination;  // or "*" for the default route
  std::vector<std::string> next;
};

// [log] (§10.2). Logs go to stdout only.
struct EdgeLogCfg {
  logging::LogLevel level = logging::LogLevel::info;
  bool log_paths = false;  // file paths in relay audit lines (can be sensitive)
};

struct EdgeConfig {
  std::string name;
  ListenerCfg listener{};
  EdgeTlsCfg tls{};
  ManagementCfg management{};
  BufferCfg buffer{};
  std::vector<NeighborCfg> neighbors{};
  std::vector<RouteCfg> routes{};
  std::uint32_t hop_down_s = 30;  // a next hop that failed to connect is skipped this long
  std::uint32_t max_hops = 4;     // longest X-Confide-Via, this edge included
  EdgeLogCfg log{};
  // Notices to log at startup (unknown keys, policy notes).
  std::vector<std::string> warnings{};

  const NeighborCfg* find_neighbor(std::string_view n) const;
};

// Reads and validates edge.toml. Relative paths are resolved against the
// file's directory. `validation` with the reason on any mistake.
Result<EdgeConfig> load_config(const std::filesystem::path& path);
Result<EdgeConfig> parse_config(std::string_view toml,
                                const std::filesystem::path& base_dir = {});

}  // namespace confide::edge

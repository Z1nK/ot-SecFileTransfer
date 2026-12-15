#include "edge/config.hpp"

#include "common/name.hpp"
#include "config/toml_util.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <set>
#include <sstream>

namespace confide::edge {

namespace fs = std::filesystem;
namespace tu = config::toml_util;
using tu::get;
using tu::invalid;

namespace {

constexpr std::string_view kAny = "*";

bool is_loopback(std::string_view host) {
  return host.starts_with("127.") || host == "::1" || host == "localhost";
}

// "127.0.0.1:9090", "[::1]:9090" or a bare host; the port stays as it is
// when the text has none.
Result<void> split_bind(std::string text, ManagementCfg& out) {
  std::string host = text;
  std::string port;
  if (text.starts_with('[')) {
    const auto close = text.find(']');
    if (close == std::string::npos) {
      return invalid(std::format("management.bind: '{}' has no closing ']'", text));
    }
    host = text.substr(1, close - 1);
    if (close + 1 < text.size()) {
      if (text[close + 1] != ':') {
        return invalid(std::format("management.bind: '{}' is not [address]:port", text));
      }
      port = text.substr(close + 2);
    }
  } else if (std::ranges::count(text, ':') == 1) {
    const auto colon = text.find(':');
    host = text.substr(0, colon);
    port = text.substr(colon + 1);
  }
  if (!port.empty()) {
    std::uint16_t p = 0;
    const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), p);
    if (ec != std::errc{} || end != port.data() + port.size() || p == 0) {
      return invalid(std::format("management.bind: bad port in '{}'", text));
    }
    out.port = p;
  }
  out.bind = std::move(host);
  return {};
}

class Parser {
public:
  Parser(const toml::value& root, fs::path base) : root_(root), base_(std::move(base)) {}

  Result<EdgeConfig> run() {
    tu::warn_unknown(root_, "",
                     {"name", "listener", "tls", "management", "buffer", "neighbor", "route",
                      "hop_down_s", "max_hops", "log"},
                     cfg_.warnings);
    CFD_TRYV(get(root_, "name", "config", cfg_.name));
    if (!common::is_valid_name(cfg_.name)) {
      return invalid(std::format("name: '{}' must be 1-64 chars of [A-Za-z0-9._-]", cfg_.name));
    }
    CFD_TRYV(get(root_, "hop_down_s", "config", cfg_.hop_down_s));
    CFD_TRYV(get(root_, "max_hops", "config", cfg_.max_hops));
    if (cfg_.max_hops == 0 || cfg_.max_hops > 32) {
      return invalid("max_hops must be in [1, 32]");
    }
    CFD_TRYV(listener());
    CFD_TRYV(tls());
    CFD_TRYV(management());
    CFD_TRYV(buffer());
    CFD_TRYV(log());
    CFD_TRYV(neighbors());
    CFD_TRYV(routes());
    CFD_TRYV(policy_notes());
    return std::move(cfg_);
  }

private:
  Result<void> path(const toml::value& t, const char* key, std::string_view where, fs::path& out) {
    return tu::get_path(t, key, where, base_, out);
  }

  Result<void> listener() {
    CFD_TRY(t, tu::section(root_, "listener"));
    if (t == nullptr) {
      return {};
    }
    tu::warn_unknown(*t, "listener.", {"bind", "port", "threads"}, cfg_.warnings);
    auto& l = cfg_.listener;
    CFD_TRYV(get(*t, "bind", "listener", l.bind));
    CFD_TRYV(get(*t, "port", "listener", l.port));
    CFD_TRYV(get(*t, "threads", "listener", l.threads));
    if (l.bind.empty() || l.port == 0) {
      return invalid("listener: bind must not be empty and port must be in [1, 65535]");
    }
    if (l.threads > 1024) {
      return invalid("listener.threads must be <= 1024 (0 = number of cores)");
    }
    return {};
  }

  Result<void> tls() {
    CFD_TRY(t, tu::section(root_, "tls"));
    if (t != nullptr) {
      tu::warn_unknown(*t, "tls.", {"cert", "key"}, cfg_.warnings);
      CFD_TRYV(path(*t, "cert", "tls", cfg_.tls.cert));
      CFD_TRYV(path(*t, "key", "tls", cfg_.tls.key));
    }
    if (cfg_.tls.cert.empty() || cfg_.tls.key.empty()) {
      return invalid("tls.cert and tls.key are required: every hop is mutual TLS");
    }
    return {};
  }

  Result<void> management() {
    CFD_TRY(t, tu::section(root_, "management"));
    auto& m = cfg_.management;
    if (t != nullptr) {
      tu::warn_unknown(*t, "management.", {"enabled", "bind", "port", "token"}, cfg_.warnings);
      CFD_TRYV(get(*t, "enabled", "management", m.enabled));
      CFD_TRYV(get(*t, "port", "management", m.port));
      std::string bind;
      CFD_TRYV(get(*t, "bind", "management", bind));
      if (!bind.empty()) {
        CFD_TRYV(split_bind(bind, m));
      }
      CFD_TRYV(get(*t, "token", "management", m.token));
    }
    if (!m.enabled) {
      return {};
    }
    if (m.port == 0 || m.bind.empty()) {
      return invalid("management: bind must not be empty and port must be in [1, 65535]");
    }
    if (m.token.empty() && !is_loopback(m.bind)) {
      return invalid(std::format(
          "management.token is required when the status page listens on {} (not loopback)",
          m.bind));
    }
    if (!m.token.empty() && m.token.size() < 16) {
      return invalid("management.token must be at least 16 characters");
    }
    return {};
  }

  Result<void> buffer() {
    CFD_TRY(t, tu::section(root_, "buffer"));
    auto& b = cfg_.buffer;
    if (t != nullptr) {
      tu::warn_unknown(*t, "buffer.",
                       {"max_bytes", "per_conn_bytes", "chunk_bytes", "min_stream_chunks",
                        "max_streams", "ack", "drain_grace_s", "high_mark", "low_mark",
                        "max_drain_s", "initial_conn_bytes", "sender_io_timeout_s", "stall_s",
                        "allow_unlocked"},
                       cfg_.warnings);
      std::string ack = "end_to_end";
      CFD_TRYV(get(*t, "ack", "buffer", ack));
      if (ack != "end_to_end") {
        return invalid(std::format(
            "buffer.ack = \"{}\": only \"end_to_end\" is supported in this version", ack));
      }
      if (t->contains("drain_grace_s")) {
        cfg_.warnings.emplace_back("buffer.drain_grace_s: only used by buffered mode, ignored");
      }
      CFD_TRYV(tu::get_size(*t, "max_bytes", "buffer", b.max_bytes));
      CFD_TRYV(tu::get_size(*t, "per_conn_bytes", "buffer", b.per_conn_bytes));
      CFD_TRYV(tu::get_size(*t, "chunk_bytes", "buffer", b.chunk_bytes));
      CFD_TRYV(tu::get_size(*t, "initial_conn_bytes", "buffer", b.initial_conn_bytes));
      CFD_TRYV(get(*t, "min_stream_chunks", "buffer", b.min_stream_chunks));
      CFD_TRYV(get(*t, "max_streams", "buffer", b.max_streams));
      CFD_TRYV(get(*t, "high_mark", "buffer", b.high_mark));
      CFD_TRYV(get(*t, "low_mark", "buffer", b.low_mark));
      CFD_TRYV(get(*t, "max_drain_s", "buffer", b.max_drain_s));
      CFD_TRYV(get(*t, "sender_io_timeout_s", "buffer", b.sender_io_timeout_s));
      CFD_TRYV(get(*t, "stall_s", "buffer", b.stall_s));
      CFD_TRYV(get(*t, "allow_unlocked", "buffer", b.allow_unlocked));
    }
    if (b.chunk_bytes < 4096 || b.chunk_bytes > (64ULL << 20)) {
      return invalid("buffer.chunk_bytes must be between 4KiB and 64MiB");
    }
    if (b.min_stream_chunks == 0 || b.max_streams == 0) {
      return invalid("buffer.min_stream_chunks and buffer.max_streams must be > 0");
    }
    // §6.2: every admitted stream can always get its guaranteed chunks.
    const auto reserved = std::uint64_t{b.max_streams} * b.min_stream_chunks * b.chunk_bytes;
    if (reserved > b.max_bytes) {
      return invalid(std::format(
          "buffer: max_streams x min_stream_chunks x chunk_bytes = {} bytes is more than "
          "max_bytes = {}; lower max_streams or raise max_bytes",
          reserved, b.max_bytes));
    }
    if (b.per_conn_bytes < std::uint64_t{b.min_stream_chunks} * b.chunk_bytes) {
      return invalid("buffer.per_conn_bytes must hold at least min_stream_chunks chunks");
    }
    if (!(b.low_mark > 0.0 && b.low_mark < b.high_mark && b.high_mark <= 1.0)) {
      return invalid("buffer: need 0 < low_mark < high_mark <= 1");
    }
    if (b.max_drain_s == 0 || b.stall_s == 0 || b.sender_io_timeout_s == 0) {
      return invalid("buffer: max_drain_s, stall_s and sender_io_timeout_s must be > 0");
    }
    // §6.4: draining a full queue must end well before the sender gives up.
    if (std::uint64_t{b.max_drain_s} * 3 > std::uint64_t{b.sender_io_timeout_s} * 2) {
      cfg_.warnings.push_back(std::format(
          "buffer.max_drain_s = {} is not clearly below the senders' io timeout ({} s, "
          "buffer.sender_io_timeout_s): a full queue may outlast it and cause needless retries",
          b.max_drain_s, b.sender_io_timeout_s));
    }
    if (b.stall_s >= b.sender_io_timeout_s) {
      cfg_.warnings.push_back(
          "buffer.stall_s is not below sender_io_timeout_s: the sender gives up first");
    }
    return {};
  }

  Result<void> log() {
    CFD_TRY(t, tu::section(root_, "log"));
    if (t == nullptr) {
      return {};
    }
    tu::warn_unknown(*t, "log.", {"level", "log_paths", "format"}, cfg_.warnings);
    std::string level;
    CFD_TRYV(get(*t, "level", "log", level));
    if (!level.empty()) {
      bool found = false;
      using logging::LogLevel;
      for (auto l :
           {LogLevel::trace, LogLevel::debug, LogLevel::info, LogLevel::warn, LogLevel::error}) {
        if (logging::to_string(l) == level) {
          cfg_.log.level = l;
          found = true;
        }
      }
      if (!found) {
        return invalid(
            std::format("log.level: '{}' is not one of trace, debug, info, warn, error", level));
      }
    }
    std::string format = "json";
    CFD_TRYV(get(*t, "format", "log", format));
    if (format != "json") {
      return invalid("log.format: only \"json\" (one JSON object per line) is supported");
    }
    CFD_TRYV(get(*t, "log_paths", "log", cfg_.log.log_paths));
    return {};
  }

  Result<void> neighbors() {
    CFD_TRY(list, tu::table_array(root_, "neighbor"));
    if (list.empty()) {
      return invalid("no [[neighbor]]: the edge would accept and reach nobody");
    }
    std::set<std::string, std::less<>> names;
    std::set<std::string, std::less<>> cert_names;
    std::size_t i = 0;
    for (const auto* t : list) {
      const std::string where = std::format("neighbor[{}]", i++);
      tu::warn_unknown(*t, where + ".", {"name", "host", "port", "ca", "cert_name", "send_to"},
                       cfg_.warnings);
      NeighborCfg n;
      CFD_TRYV(get(*t, "name", where, n.name));
      CFD_TRYV(get(*t, "host", where, n.host));
      CFD_TRYV(get(*t, "port", where, n.port));
      CFD_TRYV(path(*t, "ca", where, n.ca));
      CFD_TRYV(get(*t, "cert_name", where, n.cert_name));
      CFD_TRYV(get(*t, "send_to", where, n.send_to));
      if (!common::is_valid_name(n.name)) {
        return invalid(
            std::format("{}.name: '{}' must be 1-64 chars of [A-Za-z0-9._-]", where, n.name));
      }
      if (n.name == cfg_.name) {
        return invalid(std::format("{}.name: '{}' is this edge's own name", where, n.name));
      }
      if (!names.insert(n.name).second) {
        return invalid(std::format("{}.name: duplicate neighbour '{}'", where, n.name));
      }
      if (n.ca.empty()) {
        return invalid(std::format("{}.ca is required: the CA that signs '{}'", where, n.name));
      }
      if (n.cert_name.empty()) {
        n.cert_name = n.host;
      }
      if (n.cert_name.empty()) {
        return invalid(std::format("{}: cert_name (or host) is required", where));
      }
      if (!cert_names.insert(n.cert_name).second) {
        return invalid(
            std::format("{}.cert_name '{}' is used by another neighbour", where, n.cert_name));
      }
      if (n.port == 0) {
        return invalid(std::format("{}.port must be in [1, 65535]", where));
      }
      if (std::ranges::find(n.send_to, kAny) != n.send_to.end()) {
        if (n.send_to.size() != 1) {
          return invalid(
              std::format("{}.send_to: \"*\" must be the only entry, not mixed with names", where));
        }
        n.send_to.clear();
        n.send_any = true;
      }
      for (const auto& d : n.send_to) {
        if (!common::is_valid_name(d)) {
          return invalid(std::format("{}.send_to: '{}' is not a server name", where, d));
        }
      }
      cfg_.neighbors.push_back(std::move(n));
    }
    return {};
  }

  Result<void> routes() {
    CFD_TRY(list, tu::table_array(root_, "route"));
    std::set<std::string, std::less<>> seen;
    std::size_t i = 0;
    for (const auto* t : list) {
      const std::string where = std::format("route[{}]", i++);
      tu::warn_unknown(*t, where + ".", {"destination", "next"}, cfg_.warnings);
      RouteCfg r;
      CFD_TRYV(get(*t, "destination", where, r.destination));
      CFD_TRYV(get(*t, "next", where, r.next));
      if (r.destination != kAny && !common::is_valid_name(r.destination)) {
        return invalid(std::format("{}.destination: '{}' is not a server name or \"*\"", where,
                                   r.destination));
      }
      if (r.destination == cfg_.name) {
        return invalid(std::format("{}.destination: '{}' is this edge itself", where, r.destination));
      }
      if (!seen.insert(r.destination).second) {
        return invalid(std::format("{}: duplicate route for '{}'", where, r.destination));
      }
      if (r.next.empty()) {
        return invalid(std::format("{}.next must name at least one neighbour", where));
      }
      for (const auto& n : r.next) {
        if (cfg_.find_neighbor(n) == nullptr) {
          return invalid(std::format("{}.next: '{}' is not a [[neighbor]]", where, n));
        }
        if (cfg_.find_neighbor(n)->host.empty()) {
          return invalid(
              std::format("{}.next: neighbour '{}' has no host to connect to", where, n));
        }
      }
      cfg_.routes.push_back(std::move(r));
    }
    if (cfg_.routes.empty()) {
      cfg_.warnings.emplace_back("no [[route]]: every push will be refused");
    }
    return {};
  }

  Result<void> policy_notes() {
    const bool default_route = std::ranges::any_of(
        cfg_.routes, [](const RouteCfg& r) { return r.destination == kAny; });
    for (const auto& n : cfg_.neighbors) {
      if (n.send_any) {
        cfg_.warnings.push_back(std::format(
            "neighbour '{}' has send_to = [\"*\"]: it may push to {}; adding a route widens this",
            n.name, default_route ? "any destination at all (default route)"
                                  : "every routed destination"));
      }
      for (const auto& d : n.send_to) {
        const bool routed = default_route || std::ranges::any_of(cfg_.routes, [&](const auto& r) {
                              return r.destination == d;
                            });
        if (!routed) {
          cfg_.warnings.push_back(std::format(
              "neighbour '{}' may send to '{}', but no route leads there", n.name, d));
        }
      }
    }
    return {};
  }

  const toml::value& root_;
  fs::path base_;
  EdgeConfig cfg_;
};

}  // namespace

const NeighborCfg* EdgeConfig::find_neighbor(std::string_view n) const {
  const auto it = std::ranges::find(neighbors, n, &NeighborCfg::name);
  return it == neighbors.end() ? nullptr : &*it;
}

Result<EdgeConfig> parse_config(std::string_view text, const fs::path& base_dir) {
  std::istringstream is{std::string{text}};
  CFD_TRY(root, tu::parse(is, "edge.toml"));
  if (!root.is_table()) {
    return invalid("config root must be a table");
  }
  return Parser(root, base_dir).run();
}

Result<EdgeConfig> load_config(const fs::path& path) {
  std::ifstream in(path);
  if (!in) {
    return std::unexpected(
        common::Error::make(common::ErrCode::io, path.string() + ": cannot be read"));
  }
  CFD_TRY(root, tu::parse(in, path.string()));
  if (!root.is_table()) {
    return invalid("config root must be a table");
  }
  return Parser(root, path.parent_path()).run();
}

}  // namespace confide::edge

// [peer_listener], [[edge]] and how peers use them (edge_arch.md §4.3, §5).
#include "config/parser.hpp"

#include <algorithm>
#include <unordered_set>

namespace confide::config::detail {

Result<void> Parser::parse_peer_listener(std::optional<PeerListenerCfg>& out, const TlsCfg& tls) {
  CFD_TRY(tbl, section(root_, "peer_listener"));
  if (tbl == nullptr) {
    return {};
  }
  warn_unknown(*tbl, "peer_listener.", {"bind", "port", "cert", "key", "threads"});
  PeerListenerCfg cfg;
  CFD_TRYV(get(*tbl, "bind", "peer_listener", cfg.bind));
  CFD_TRYV(get(*tbl, "port", "peer_listener", cfg.port));
  CFD_TRYV(get(*tbl, "cert", "peer_listener", cfg.cert_path));
  CFD_TRYV(get(*tbl, "key", "peer_listener", cfg.key_path));
  CFD_TRYV(get(*tbl, "threads", "peer_listener", cfg.threads));
  if (!tls.enabled) {
    return invalid("peer_listener needs TLS: it requires client certificates ([tls] enabled)");
  }
  if (cfg.bind.empty()) {
    return invalid("peer_listener.bind must not be empty");
  }
  if (cfg.port == 0) {
    return invalid("peer_listener.port must be in [1, 65535]");
  }
  if (cfg.threads > 1024) {
    return invalid("peer_listener.threads must be <= 1024 (0 = like rest.threads)");
  }
  if (cfg.cert_path.empty() != cfg.key_path.empty()) {
    return invalid("peer_listener: set both cert and key, or neither to use the [tls] files");
  }
  if (cfg.cert_path.empty()) {
    cfg.cert_path = tls.cert_path;
    cfg.key_path = tls.key_path;
  }
  out = std::move(cfg);
  return {};
}

Result<void> Parser::parse_edges(std::vector<EdgeCfg>& out, const std::string& instance_name) {
  CFD_TRY(edges, toml_util::table_array(root_, "edge"));
  std::unordered_set<std::string> seen;
  std::size_t i = 0;
  for (const auto* e : edges) {
    const std::string where = std::format("edge[{}]", i++);
    warn_unknown(*e, where + ".", {"name", "host", "port", "ca", "cert_name"});
    EdgeCfg edge;
    CFD_TRYV(get(*e, "name", where, edge.name));
    CFD_TRYV(get(*e, "host", where, edge.host));
    CFD_TRYV(get(*e, "port", where, edge.port));
    CFD_TRYV(get(*e, "ca", where, edge.ca));
    CFD_TRYV(get(*e, "cert_name", where, edge.cert_name));
    if (!is_valid_name(edge.name)) {
      return invalid(
          std::format("{}.name: '{}' must be 1-64 chars of [A-Za-z0-9._-]", where, edge.name));
    }
    if (edge.name == instance_name) {
      return invalid(std::format("{}.name: '{}' is this instance's own name", where, edge.name));
    }
    if (!seen.insert(edge.name).second) {
      return invalid(std::format("{}.name: duplicate edge '{}'", where, edge.name));
    }
    if (edge.host.empty()) {
      return invalid(std::format("{}.host is required", where));
    }
    if (edge.port == 0) {
      return invalid(std::format("{}.port must be in [1, 65535]", where));
    }
    // Trust is per neighbour, never the system store (§5.3).
    if (edge.ca.empty()) {
      return invalid(std::format("{}.ca is required: the CA that signs edge '{}'", where,
                                 edge.name));
    }
    if (edge.cert_name.empty()) {
      edge.cert_name = edge.host;
    }
    out.push_back(std::move(edge));
  }
  return {};
}

Result<void> Parser::check_relay(const RelayCfg& relay, std::vector<PeerCfg>& peers) {
  for (const auto& p : peers) {
    for (const auto& v : p.via) {
      if (std::ranges::find(relay.edges, v, &EdgeCfg::name) == relay.edges.end()) {
        return invalid(std::format("peer '{}': via names '{}', which is no [[edge]]", p.name, v));
      }
    }
    if (std::ranges::find(relay.edges, p.name, &EdgeCfg::name) != relay.edges.end()) {
      return invalid(std::format("'{}' is both a [[peer]] and an [[edge]]", p.name));
    }
  }

  const bool mtls_peer = std::ranges::any_of(peers, [](const auto& p) { return !p.ca.empty(); });
  if (!relay.peer_listener) {
    // Edges and mTLS peers check our client certificate, which is the
    // peer listener's.
    if (!relay.edges.empty()) {
      return invalid("[[edge]] needs [peer_listener]: its certificate is what we present to edges");
    }
    if (mtls_peer) {
      return invalid("a [[peer]] with ca needs [peer_listener] (mTLS between servers)");
    }
    return {};
  }
  if (relay.edges.empty() && !mtls_peer) {
    return invalid("[peer_listener] accepts only [[edge]] blocks and [[peer]] blocks with ca; "
                   "there is none, so nobody could connect to it");
  }
  // A peer that pushes to us directly over plain [tls] Bearer only would
  // now be refused: /internal leaves the user port (§5.2).
  for (const auto& p : peers) {
    if (p.via.empty() && p.ca.empty()) {
      warnings_.push_back(std::format(
          "peer '{}' has neither via nor ca: it can no longer push to us, since /internal "
          "moves to [peer_listener]; we still push to it on {}:{} without a client check",
          p.name, p.host, p.port));
    }
  }
  return {};
}

}  // namespace confide::config::detail

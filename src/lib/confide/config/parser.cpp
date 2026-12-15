#include "config/parser.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace confide::config::detail {

namespace fs = std::filesystem;

Result<Config> Parser::parse(std::istream& is, const std::string& source_name, fs::path base_dir) {
  CFD_TRY(root, toml_util::parse(is, source_name));
  return Parser(root, std::move(base_dir)).run();
}

Result<Config> Parser::run() {
  if (!root_.is_table()) {
    return invalid("config root must be a table");
  }
  warn_unknown(root_, "",
               {"instance_name", "storage", "rest", "tls", "auth", "user", "group", "log",
                "retention", "peer", "peer_listener", "edge"});

  std::string instance_name;
  CFD_TRYV(get(root_, "instance_name", "config", instance_name));
  if (!is_valid_name(instance_name)) {
    return invalid(
        std::format("instance_name: '{}' must be 1-64 chars of [A-Za-z0-9._-]", instance_name));
  }

  StorageCfg storage;
  RestCfg rest;
  TlsCfg tls;
  AuthCfg auth;
  LogCfg log;
  RetentionCfg retention;
  std::vector<PeerCfg> peers;
  CFD_TRYV(parse_storage(storage));
  CFD_TRYV(parse_rest(rest));
  CFD_TRYV(parse_tls(tls));
  CFD_TRYV(parse_auth(auth));
  CFD_TRYV(parse_log(log, storage));
  CFD_TRYV(parse_retention(retention));
  CFD_TRYV(parse_peers(peers, instance_name));
  RelayCfg relay;
  CFD_TRYV(parse_peer_listener(relay.peer_listener, tls));
  CFD_TRYV(parse_edges(relay.edges, instance_name));
  CFD_TRYV(check_relay(relay, peers));

  return Config(std::move(instance_name), std::move(storage), std::move(rest), std::move(tls),
                std::move(auth), std::move(log), retention, std::move(peers), std::move(warnings_),
                std::move(relay));
}

}  // namespace confide::config::detail

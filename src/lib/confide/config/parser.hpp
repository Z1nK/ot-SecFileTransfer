#pragma once

// Internal to the config library: only config.cpp and the parser*.cpp files
// include this. Parser's members are split by section: parser.cpp (entry
// point, getters), parser/sections.cpp, parser/auth.cpp, parser/ldap.cpp. Everyone else goes through ConfigLoader.

#include "config/config.hpp"
#include "config/toml_util.hpp"

#include <toml.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <istream>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace confide::config::detail {

using toml_util::invalid;

// Turns one TOML document into a validated Config. Every getter leaves the
// target untouched when the key is absent, so the struct defaults in
// config.hpp stay the single source of truth for default values.
class Parser {
public:
  // `source_name` shows up in syntax error messages. Relative paths in the
  // document are resolved against `base_dir`; empty = keep them as written.
  static Result<Config> parse(std::istream& is, const std::string& source_name,
                              std::filesystem::path base_dir);

private:
  Parser(const toml::value& root, std::filesystem::path base_dir)
      : root_(root), base_dir_(std::move(base_dir)) {}

  Result<Config> run();

  Result<void> parse_storage(StorageCfg& out);
  Result<void> parse_rest(RestCfg& out);
  // `trusted_proxies` of `[rest]`, each entry checked as an IP or CIDR block.
  static Result<void> parse_trusted_proxies(const toml::value& rest, std::vector<std::string>& out);
  Result<void> parse_tls(TlsCfg& out);
  Result<void> parse_auth(AuthCfg& out);
  // admin_group and the admin token times, from the `[auth]` table.
  static Result<void> parse_admin(const toml::value& auth, AuthCfg& out);
  Result<void> parse_ldap(const toml::value* auth, LdapCfg& out);
  // Reads a one-secret file (e.g. a bind password) into `out`.
  Result<void> read_secret(const std::filesystem::path& path, std::string_view key,
                           std::string& out);
  // Reads `name:password_hash` lines from `path` into `out.users`.
  Result<void> parse_users_file(const std::filesystem::path& path,
                                std::unordered_set<std::string>& seen, AuthCfg& out);
  // `[[user]]` blocks into `out.users`.
  Result<void> parse_inline_users(std::unordered_set<std::string>& seen, AuthCfg& out);
  // Reads `name:member,...` lines from `path` into `out.groups`. `users` are
  // the user names already loaded.
  Result<void> parse_groups_file(const std::filesystem::path& path,
                                 const std::unordered_set<std::string>& users,
                                 std::unordered_set<std::string>& seen, AuthCfg& out);
  // `[[group]]` blocks into `out.groups`.
  Result<void> parse_inline_groups(const std::unordered_set<std::string>& users,
                                   std::unordered_set<std::string>& seen, AuthCfg& out);
  Result<void> parse_log(LogCfg& out, const StorageCfg& storage);
  Result<void> parse_retention(RetentionCfg& out);
  Result<void> parse_peers(std::vector<PeerCfg>& out, const std::string& instance_name);
  // parser/relay.cpp: [peer_listener], [[edge]], and the checks between
  // them and the peers' via / ca / cert_name.
  Result<void> parse_peer_listener(std::optional<PeerListenerCfg>& out, const TlsCfg& tls);
  Result<void> parse_edges(std::vector<EdgeCfg>& out, const std::string& instance_name);
  Result<void> check_relay(const RelayCfg& relay, std::vector<PeerCfg>& peers);

  // Thin wrappers over config/toml_util.hpp, shared with the edge config.
  static Result<const toml::value*> section(const toml::value& tbl, const std::string& key) {
    return toml_util::section(tbl, key);
  }
  template <class T>
  static Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                          T& out) {
    return toml_util::get(tbl, key, where, out);
  }
  // Relative paths are resolved against the config file's directory, so the
  // server behaves the same whatever its working directory is.
  Result<void> get(const toml::value& tbl, const std::string& key, std::string_view where,
                   std::filesystem::path& out) const {
    return toml_util::get_path(tbl, key, where, base_dir_, out);
  }
  void warn_unknown(const toml::value& tbl, std::string_view where,
                    std::initializer_list<std::string_view> known) {
    toml_util::warn_unknown(tbl, where, known, warnings_);
  }

  const toml::value& root_;
  std::filesystem::path base_dir_;
  std::vector<std::string> warnings_;
};

}  // namespace confide::config::detail

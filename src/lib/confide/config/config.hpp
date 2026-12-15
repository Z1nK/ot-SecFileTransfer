#pragma once

#include "common/error.hpp"
#include "common/name.hpp"
#include "logging/tech_log.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace confide::config {

using common::Result;

// 1-64 chars of [A-Za-z0-9._-]; defined in common so that `transaction` can
// apply the same rule without depending on `config`.
using common::is_valid_name;

// Root of the on-disk layout: `<root>/tmp/` and `<root>/transactions/`
struct StorageCfg {
  std::filesystem::path root;
};

// HTTP API listener configuration. 
struct RestCfg {
  std::string bind = "0.0.0.0";
  uint16_t port = 8080;
  uint32_t threads = 0;  // 0 = hardware_concurrency
  uint32_t blocking_threads = 0;  // 0 = 2 * hardware_concurrency, at least 4
  uint32_t request_timeout_ms = 30'000;
  uint64_t max_upload_bytes = 0;  // largest request body (one file); 0 = no limit
  // Reverse proxies (IPs or CIDR blocks) whose X-Forwarded-For is believed;
  // validated by common::IpNetworks::parse. Empty = the header is ignored and
  // the socket's address is the client.
  std::vector<std::string> trusted_proxies{};
};

// On by default. Same cert/key serve the API and outgoing forwards.
struct TlsCfg {
  bool enabled = true;
  std::filesystem::path cert_path;
  std::filesystem::path key_path;
  // CA bundle used to verify peer servers; empty = system default.
  std::filesystem::path ca_path;
};

// local user; only the password hash is ever stored.
struct UserCfg {
  std::string name;
  std::string password_hash;
};

// named set of local users; a transaction sent to the group reaches every
// member. Shares one namespace with users.
struct GroupCfg {
  std::string name;
  std::vector<std::string> members;
};

// Where users and groups come from: local files/blocks or an LDAP directory.
// Exactly one is used.
enum class AuthProvider : uint8_t { local, ldap };

// `[auth.ldap]`, used with `provider = "ldap"`. Plain data: the config
// library knows nothing about the LDAP client. Empty filters/attributes keep
// the preset's default.
struct LdapCfg {
  std::string preset = "openldap";  // or "active_directory"
  // ldap://host:389 or ldaps://host:636; several, space-separated = failover.
  std::string uri;
  bool start_tls = false;
  bool tls_verify = true;  // false = accept any certificate (tests only)
  std::filesystem::path ca_file{};
  uint32_t timeout_s = 5;
  // Service account for lookups; empty bind_dn = anonymous. The password
  // comes from `bind_password` or is read from `bind_password_file`.
  std::string bind_dn{};
  std::string bind_password{};
  std::filesystem::path bind_password_file{};
  std::string user_base_dn{};
  std::string user_filter{};  // with {username}
  std::string username_attribute{};
  // Empty group_base_dn = no groups.
  std::string group_base_dn{};
  std::string group_filter{};
  std::string member_of_filter{};  // with {dn} / {username}
  std::string group_name_attribute{};
  // How long a verified password and looked-up users/groups are reused
  // without asking the server again; 0 = always ask.
  uint32_t cache_ttl_s = 300;
};

struct AuthCfg {
  // users from `users_file` and from `[[user]]` blocks, merged.
  std::vector<UserCfg> users;
  // passwd-like file with one `name:password_hash` per line; empty = none.
  std::filesystem::path users_file{};
  // groups from `groups_file` and from `[[group]]` blocks, merged.
  std::vector<GroupCfg> groups{};
  // group-like file with one `name:member,member,...` per line; empty = none.
  std::filesystem::path groups_file{};
  // User tokens from POST /auth/token: lifetime from login, and how long
  // one may go unused before it is dropped.
  uint32_t token_ttl_s = 3600;
  uint32_t token_idle_s = 900;
  // Members of this group may use /admin/*; empty = no admin API. A local
  // group must exist; an LDAP one is looked up by name like any group.
  std::string admin_group{};
  // Admin tokens from POST /admin/token; default to the user values.
  uint32_t admin_token_ttl_s = 3600;
  uint32_t admin_token_idle_s = 900;
  AuthProvider provider = AuthProvider::local;
  // Only used with provider = ldap; users/groups above stay empty then.
  LdapCfg ldap{};
};

// `technical.log` and `business.log` are both written into `dir`.
struct LogCfg {
  confide::logging::LogLevel level = confide::logging::LogLevel::info;
  std::filesystem::path dir;
  uint64_t rotate_bytes = 64ULL * 1024 * 1024;
};

// per-transaction retention, bounded by `max_days`.
struct RetentionCfg {
  uint32_t default_days = 30;
  uint32_t max_days = 365;
  uint32_t sweep_interval_s = 3600;
  // An upload interrupted part-way keeps its bytes for a resume (FR-15);
  // the sweep deletes them once no byte arrived for this long.
  uint32_t partial_ttl_h = 24;
};

// Shortest peer token the config accepts, e.g. `openssl rand -hex 32` (64).
inline constexpr std::size_t kMinPeerTokenLength = 32;

// one server we can forward committed transactions to. `token` is
// the one WE present to `name`; `accept_token` is the one `name` must
// present to us -- never reuse one secret in both directions. Both are at
// least kMinPeerTokenLength visible ASCII characters, not starting with
// "ftu_" or "fta_" (user and admin tokens), and every secret appears once across all peers:
// the accept_token alone tells which peer is calling.
//
// `via` (edge_arch.md §4.3): names of [[edge]] blocks to push through, tried
// in order; host/port are then not needed. `ca` and `cert_name` identify the
// peer on our [peer_listener] when it connects directly (mTLS, §5.3), and
// verify it when we push to it directly; cert_name defaults to host.
struct PeerCfg {
  std::string name;
  std::string host;
  uint16_t port = 8080;
  std::string token;
  std::string accept_token;
  std::vector<std::string> via{};
  std::filesystem::path ca{};
  std::string cert_name{};
};

// `[peer_listener]` (edge_arch.md §5.2): a second HTTPS listener for
// /internal only, where every caller must present a client certificate
// from a configured [[edge]] or [[peer]]. Its cert/key (default: the [tls]
// files) are also presented as client certificate on our own pushes, so
// they need both serverAuth and clientAuth.
struct PeerListenerCfg {
  std::string bind = "0.0.0.0";
  uint16_t port = 8443;
  std::filesystem::path cert_path;
  std::filesystem::path key_path;
  uint32_t threads = 0;  // 0 = like rest.threads
};

// `[[edge]]`: a confide-edge we push through (named in a peer's `via`) and
// accept pushes from on the peer listener.
struct EdgeCfg {
  std::string name;
  std::string host;
  uint16_t port = 8443;
  std::filesystem::path ca;  // CA that signs the edge's certificate
  std::string cert_name;     // name in it; defaults to host
};

// Edge relay settings, grouped so that Config's constructor stays short.
struct RelayCfg {
  std::optional<PeerListenerCfg> peer_listener{};
  std::vector<EdgeCfg> edges{};
};

// Immutable typed view of a parsed TOML config file. Construct only via
// ConfigLoader, which guarantees every field has already been validated.
class Config {
public:
  Config(std::string instance_name, StorageCfg storage, RestCfg rest, TlsCfg tls, AuthCfg auth,
         LogCfg log, RetentionCfg retention, std::vector<PeerCfg> peers = {},
         std::vector<std::string> warnings = {}, RelayCfg relay = {})
      : instance_name_(std::move(instance_name))
      , storage_(std::move(storage))
      , rest_(std::move(rest))
      , tls_(std::move(tls))
      , auth_(std::move(auth))
      , log_(std::move(log))
      , retention_(retention)
      , peers_(std::move(peers))
      , warnings_(std::move(warnings))
      , relay_(std::move(relay)) {}

  const std::string& instance_name() const { return instance_name_; }
  const StorageCfg& storage() const { return storage_; }
  const RestCfg& rest() const { return rest_; }
  const TlsCfg& tls() const { return tls_; }
  const AuthCfg& auth() const { return auth_; }
  const LogCfg& log() const { return log_; }
  const RetentionCfg& retention() const { return retention_; }
  const std::vector<PeerCfg>& peers() const { return peers_; }
  // Set when /internal is served on its own mTLS listener.
  const std::optional<PeerListenerCfg>& peer_listener() const { return relay_.peer_listener; }
  const std::vector<EdgeCfg>& edges() const { return relay_.edges; }

  const EdgeCfg* find_edge(std::string_view name) const {
    for (const auto& e : relay_.edges) {
      if (e.name == name) {
        return &e;
      }
    }
    return nullptr;
  }

  // nullptr if no peer/user with that name is configured (FR-13).
  const PeerCfg* find_peer(std::string_view name) const {
    for (const auto& p : peers_) {
      if (p.name == name) {
        return &p;
      }
    }
    return nullptr;
  }
  const UserCfg* find_user(std::string_view name) const {
    for (const auto& u : auth_.users) {
      if (u.name == name) {
        return &u;
      }
    }
    return nullptr;
  }
  const GroupCfg* find_group(std::string_view name) const {
    for (const auto& g : auth_.groups) {
      if (g.name == name) {
        return &g;
      }
    }
    return nullptr;
  }
  // true if `user` is listed in group `group`; false for unknown groups.
  bool is_member(std::string_view user, std::string_view group) const {
    const auto* g = find_group(group);
    return g != nullptr && std::ranges::find(g->members, user) != g->members.end();
  }

  // Non-fatal notices collected while parsing -- the caller prints these;
  // ConfigLoader itself has no logger to print through.
  const std::vector<std::string>& warnings() const { return warnings_; }

private:
  std::string instance_name_;
  StorageCfg storage_;
  RestCfg rest_;
  TlsCfg tls_;
  AuthCfg auth_;
  LogCfg log_;
  RetentionCfg retention_;
  std::vector<PeerCfg> peers_;
  std::vector<std::string> warnings_;
  RelayCfg relay_;
};

class ConfigLoader {
public:
  static Result<Config> from_file(const std::filesystem::path& path);
  static Result<Config> from_string(std::string_view toml);
};

}  // namespace confide::config

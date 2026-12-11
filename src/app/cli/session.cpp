#include "session.hpp"

#include "password.hpp"

#include <openssl/crypto.h>

#include <chrono>
#include <iostream>
#include <utility>

namespace confide::cli {

std::string_view token_target(Scope scope) {
  return scope == Scope::admin ? HttpClient::kAdminTokenTarget : HttpClient::kUserTokenTarget;
}

Result<net::Login> login(HttpClient& client, const std::string& user, const TokenCache& cache,
                         Scope scope) {
  CFD_TRY(password, read_password(user));
  auto reply = client.login({.user = user, .password = password}, token_target(scope));
  OPENSSL_cleanse(password.data(), password.size());
  if (!reply) {
    return std::unexpected(std::move(reply).error());
  }
  CFD_TRYV(cache.save(reply->token));
  return reply;
}

Result<Session> open_session(const Global& global, Scope scope) {
  if (global.server.empty()) {
    return fail(ErrCode::validation,
                "no server: use --server, FTC_SERVER or server in ftc.toml (see ftc config)");
  }
  if (global.user.empty()) {
    return fail(
        ErrCode::validation,
        "no user: use --user, FTC_USER or user in ftc.toml (could not determine the OS user)");
  }
  CFD_TRY(url, net::ServerUrl::parse(global.server));
  // Without TLS anyone on the network can read the password and the token.
  // Checked before the password is asked for.
  if (!url.tls) {
    if (!global.allow_http) {
      return fail(ErrCode::validation,
                  "refusing to send credentials over plain http: use an https:// URL "
                  "(or --allow-http for local testing)");
    }
    std::cerr << "ftc: warning: plain http, the password and token are sent unencrypted\n";
  }
  CFD_TRY(cache, TokenCache::for_server(url, global.user, scope == Scope::admin));
  // A connection where nothing moves for this long counts as broken, so a
  // crashed server or a dropped network ends in a retry (FR-15) instead of
  // a wait forever: without the peer's reset nothing else would notice.
  // Long enough for the server to fsync a large file or re-hash a large
  // transaction on commit.
  constexpr std::chrono::minutes kIdleTimeout{2};
  CFD_TRY(client, HttpClient::create(std::move(url), {.ca_file = global.ca_file,
                                                      .io_timeout = kIdleTimeout,
                                                      .user_agent = "ftc"}));
  return Session{.client = std::move(client), .cache = std::move(cache), .scope = scope};
}

Result<HttpClient> connect(const Global& global, Scope scope) {
  CFD_TRY(session, open_session(global, scope));
  auto& client = session.client;
  const auto& cache = session.cache;
  CFD_TRY(saved, cache.load());
  if (saved) {
    client.set_token(*saved);
  } else {
    CFD_TRYV(login(client, global.user, cache, scope));
  }
  if (can_ask_password()) {
    client.on_expired([user = global.user, cache, scope](HttpClient& c) -> Result<std::string> {
      std::cerr << "ftc: session expired, log in again\n";
      CFD_TRY(reply, login(c, user, cache, scope));
      return reply.token;
    });
  }
  return std::move(client);
}

}  // namespace confide::cli

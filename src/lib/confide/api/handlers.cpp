#include "api/handlers.hpp"

#include "api/blocking.hpp"
#include "api/json.hpp"

#include <boost/json.hpp>

#include <array>
#include <charconv>
#include <cstdint>
#include <format>
#include <string>
#include <utility>
#include <vector>

namespace confide::api {

namespace {

using common::ErrCode;
using common::Error;

std::string_view sv(beast::string_view s) {
  return {s.data(), s.size()};
}

Result<std::uint64_t> parse_size(std::string_view text, std::string_view name) {
  std::uint64_t value = 0;
  const auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (text.empty() || err != std::errc{} || end != text.data() + text.size()) {
    return std::unexpected(
        Error::make(ErrCode::validation, std::format("{}: not a byte count", name)));
  }
  return value;
}

Result<common::Sha256Digest> parse_digest(std::string_view text, std::string_view name) {
  if (text.empty()) {
    return std::unexpected(Error::make(ErrCode::validation, std::format("{} is missing", name)));
  }
  auto digest = common::Sha256Digest::from_hex(text);
  if (!digest) {
    return std::unexpected(Error::make(ErrCode::validation,
                                       std::format("{}: {}", name, digest.error().detail)));
  }
  return *digest;
}

// The UploadKey from X-Checksum-SHA256 and X-Upload-Length, both required.
Result<storage::UploadKey> upload_key(std::string_view sha_text, std::string_view length_text,
                                      std::string_view sha_name, std::string_view length_name,
                                      std::uint64_t max_bytes) {
  CFD_TRY(sha, parse_digest(sha_text, sha_name));
  if (length_text.empty()) {
    return std::unexpected(
        Error::make(ErrCode::validation, std::format("{} is missing", length_name)));
  }
  CFD_TRY(length, parse_size(length_text, length_name));
  if (max_bytes != 0 && length > max_bytes) {
    return std::unexpected(Error::make(
        ErrCode::validation, std::format("file is larger than the limit of {} bytes", max_bytes)));
  }
  return storage::UploadKey{.sha256 = sha, .length = length};
}

}  // namespace

TransactionHandlers::TransactionHandlers(transaction::TransactionService& service,
                                         logging::BusinessLog& blog, logging::TechLog& tlog,
                                         HandlerOptions options)
    : service_(service), blog_(blog), tlog_(tlog), options_(std::move(options)) {}

Result<void> TransactionHandlers::register_routes(Router& router) {
  CFD_TRYV(register_user_routes(router));
  return register_internal_routes(router);
}

Result<void> TransactionHandlers::register_user_routes(Router& router) {
  return add_routes(router, false);
}

Result<void> TransactionHandlers::register_internal_routes(Router& router) {
  return add_routes(router, true);
}

Result<void> TransactionHandlers::check_relay_headers(RequestContext& ctx) const {
  const auto& req = ctx.exchange.request();
  if (const auto relay = sv(req[net::kRelayHeader]);
      !relay.empty() && relay != net::kRelayVersion) {
    return std::unexpected(Error::make(
        ErrCode::validation,
        std::format("{}: version '{}' is not supported (this server knows {})", net::kRelayHeader,
                    relay, net::kRelayVersion)));
  }
  // Catches a wrong route table on an edge early (§4.1).
  if (const auto dest = sv(req[net::kDestinationHeader]);
      !dest.empty() && !options_.local_server.empty() && dest != options_.local_server) {
    return std::unexpected(
        Error::make(ErrCode::unknown_destination,
                    std::format("this is {}, not {}", options_.local_server, dest)));
  }
  ctx.caller.via = std::string{sv(req[net::kViaHeader])};
  return {};
}

asio::awaitable<void> TransactionHandlers::internal_call(RequestContext& ctx, Method fn) {
  if (auto ok = check_relay_headers(ctx); !ok) {
    return fail_owned(ctx, std::move(ok).error());
  }
  return (this->*fn)(ctx);
}

asio::awaitable<void> TransactionHandlers::fail_owned(RequestContext& ctx, Error err) {
  co_await fail(ctx, err);
}

Result<void> TransactionHandlers::add_routes(Router& router, bool internal) {
  using http::verb;
  using M = asio::awaitable<void> (TransactionHandlers::*)(RequestContext&);
  struct Def {
    verb method;
    const char* pattern;
    Access access;
    M fn;
  };
  const std::array defs{
      Def{
          .method = verb::post,
          .pattern = "/transactions",
          .access = Access::user,
          .fn = &TransactionHandlers::create,
      },
      Def{
          .method = verb::get,
          .pattern = "/transactions",
          .access = Access::user,
          .fn = &TransactionHandlers::list,
      },
      Def{
          .method = verb::get,
          .pattern = "/transactions/{id}",
          .access = Access::user,
          .fn = &TransactionHandlers::get,
      },
      Def{
          .method = verb::delete_,
          .pattern = "/transactions/{id}",
          .access = Access::user,
          .fn = &TransactionHandlers::discard,
      },
      Def{
          .method = verb::post,
          .pattern = "/transactions/{id}/commit",
          .access = Access::user,
          .fn = &TransactionHandlers::commit,
      },
      Def{
          .method = verb::post,
          .pattern = "/transactions/{id}/retry",
          .access = Access::user,
          .fn = &TransactionHandlers::retry,
      },
      Def{
          .method = verb::get,
          .pattern = "/transactions/{id}/files",
          .access = Access::user,
          .fn = &TransactionHandlers::list_files,
      },
      Def{
          .method = verb::put,
          .pattern = "/transactions/{id}/files/{path*}",
          .access = Access::user,
          .fn = &TransactionHandlers::upload,
      },
      Def{
          .method = verb::get,
          .pattern = "/transactions/{id}/files/{path*}",
          .access = Access::user,
          .fn = &TransactionHandlers::download,
      },
      Def{
          .method = verb::delete_,
          .pattern = "/transactions/{id}/files/{path*}",
          .access = Access::user,
          .fn = &TransactionHandlers::remove_file,
      },
      Def{
          .method = verb::get,
          .pattern = "/transactions/{id}/uploads/{path*}",
          .access = Access::user,
          .fn = &TransactionHandlers::upload_offset,
      },
      Def{
          .method = verb::post,
          .pattern = "/internal/transactions",
          .access = Access::peer,
          .fn = &TransactionHandlers::receive,
      },
      Def{
          .method = verb::get,
          .pattern = "/internal/transactions/{id}",
          .access = Access::peer,
          .fn = &TransactionHandlers::get,
      },
      Def{
          .method = verb::put,
          .pattern = "/internal/transactions/{id}/files/{path*}",
          .access = Access::peer,
          .fn = &TransactionHandlers::upload,
      },
      Def{
          .method = verb::get,
          .pattern = "/internal/transactions/{id}/uploads/{path*}",
          .access = Access::peer,
          .fn = &TransactionHandlers::upload_offset,
      },
      Def{
          .method = verb::post,
          .pattern = "/internal/transactions/{id}/commit",
          .access = Access::peer,
          .fn = &TransactionHandlers::commit,
      },
  };
  for (const auto& d : defs) {
    if ((d.access == Access::peer) != internal) {
      continue;
    }
    Handler handler;
    if (internal) {
      handler = [this, fn = d.fn](RequestContext& ctx) { return internal_call(ctx, fn); };
    } else {
      handler = [this, fn = d.fn](RequestContext& ctx) { return (this->*fn)(ctx); };
    }
    CFD_TRYV(router.add(Route{
        .method = d.method,
        .pattern = d.pattern,
        .access = d.access,
        .handler = std::move(handler),
    }));
  }
  return {};
}

// --- Users ------------------------------------------------------------------

asio::awaitable<void> TransactionHandlers::create(RequestContext& ctx) {
  auto body = co_await ctx.exchange.read_body_string(options_.max_json_bytes);
  if (!body) {
    co_return co_await fail(ctx, body.error());
  }
  auto req = decode_create(*body);
  if (!req) {
    co_return co_await fail(ctx, req.error());
  }
  auto tx = co_await offload(ctx.blocking, [&] { return service_.create(ctx.caller, *req); });
  if (!tx) {
    co_return co_await fail(ctx, tx.error());
  }
  co_await ctx.exchange.send(Response::json(http::status::created, encode_transaction(*tx)));
}

asio::awaitable<void> TransactionHandlers::list(RequestContext& ctx) {
  const auto box_text = ctx.query_value("box").value_or("in");
  transaction::Box box{};
  if (box_text == "in") {
    box = transaction::Box::in;
  } else if (box_text == "out") {
    box = transaction::Box::out;
  } else {
    co_return co_await fail(ctx, Error::make(ErrCode::validation, "box must be 'in' or 'out'"));
  }
  // Off the network threads, like every call that checks who may read: for
  // a group target that can mean asking LDAP.
  const auto txs = co_await offload(ctx.blocking, [&] { return service_.list(ctx.caller, box); });
  co_await ctx.exchange.send(Response::json(http::status::ok, encode_transaction_list(txs)));
}

asio::awaitable<void> TransactionHandlers::get(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  auto tx = co_await offload(ctx.blocking, [&] { return service_.get(ctx.caller, *id); });
  if (!tx) {
    co_return co_await fail(ctx, tx.error());
  }
  co_await ctx.exchange.send(Response::json(http::status::ok, encode_transaction(*tx)));
}

asio::awaitable<void> TransactionHandlers::upload(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  auto path = path_param(ctx);
  if (!path) {
    co_return co_await fail(ctx, path.error());
  }

  const auto& req = ctx.exchange.request();
  auto key = upload_key(sv(req[kChecksumHeader]), sv(req[kUploadLengthHeader]), kChecksumHeader,
                        kUploadLengthHeader, options_.max_upload_bytes);
  if (!key) {
    co_return co_await fail(ctx, key.error());
  }
  std::uint64_t offset = 0;
  if (const auto text = sv(req[kUploadOffsetHeader]); !text.empty()) {
    auto parsed = parse_size(text, kUploadOffsetHeader);
    if (!parsed) {
      co_return co_await fail(ctx, parsed.error());
    }
    offset = *parsed;
  }
  if (offset > key->length) {
    co_return co_await fail(
        ctx, Error::make(ErrCode::validation, std::format("{} is past {}", kUploadOffsetHeader,
                                                          kUploadLengthHeader)));
  }
  if (const auto body = ctx.exchange.content_length(); body && *body != key->length - offset) {
    co_return co_await fail(
        ctx, Error::make(ErrCode::validation,
                         std::format("body has {} bytes, {} - {} = {} expected", *body,
                                     kUploadLengthHeader, kUploadOffsetHeader,
                                     key->length - offset)));
  }

  auto pending = co_await offload(ctx.blocking, [&] {
    return service_.begin_upload(ctx.caller, *id, *path, *key, offset);
  });
  if (!pending) {
    co_return co_await fail(ctx, pending.error());
  }
  if (offset != 0) {
    tlog_.info("api", "{} {}: resuming at byte {} of {}", id->str(), path->str(), offset,
               key->length);
  }

  std::vector<std::byte> buf(storage::kChunkBytes);
  while (true) {
    auto n = co_await ctx.exchange.read_body(buf);
    if (!n) {
      // Usually the connection is gone: keep what arrived for a resume.
      auto kept = co_await offload(ctx.blocking, [&] { return pending->suspend(); });
      tlog_.info("api", "{} {}: interrupted at byte {} of {}{}: {}", id->str(), path->str(),
                 pending->size(), key->length, kept ? ", kept for a resume" : "",
                 n.error().detail);
      co_return co_await fail(ctx, n.error());
    }
    if (*n == 0) {
      break;
    }
    auto written = co_await offload(
        ctx.blocking, [&] { return pending->write(common::ByteSpan{buf.data(), *n}); });
    if (!written) {
      co_return co_await fail(ctx, written.error());
    }
  }

  // fsync and rename: may take long for a large file.
  auto entry = co_await offload(ctx.blocking, [&] { return pending->finish(); });
  if (!entry) {
    co_return co_await fail(ctx, entry.error());
  }
  co_await ctx.exchange.send(Response::json(http::status::created, encode_file(*entry)));
}

asio::awaitable<void> TransactionHandlers::upload_offset(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  auto path = path_param(ctx);
  if (!path) {
    co_return co_await fail(ctx, path.error());
  }
  auto key = upload_key(ctx.query_value("sha256").value_or(""),
                        ctx.query_value("length").value_or(""), "sha256", "length",
                        options_.max_upload_bytes);
  if (!key) {
    co_return co_await fail(ctx, key.error());
  }
  auto offset = co_await offload(
      ctx.blocking, [&] { return service_.upload_offset(ctx.caller, *id, *path, *key); });
  if (!offset) {
    co_return co_await fail(ctx, offset.error());
  }
  co_await ctx.exchange.send(Response::json(
      http::status::ok, boost::json::serialize(boost::json::object{{"offset", *offset}})));
}

asio::awaitable<void> TransactionHandlers::remove_file(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  auto path = path_param(ctx);
  if (!path) {
    co_return co_await fail(ctx, path.error());
  }
  auto removed = co_await offload(ctx.blocking,
                                  [&] { return service_.remove_file(ctx.caller, *id, *path); });
  if (!removed) {
    co_return co_await fail(ctx, removed.error());
  }
  co_await ctx.exchange.send(Response::no_content());
}

asio::awaitable<void> TransactionHandlers::discard(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  // Deletes the transaction folder with all its files.
  auto removed = co_await offload(ctx.blocking, [&] { return service_.discard(ctx.caller, *id); });
  if (!removed) {
    co_return co_await fail(ctx, removed.error());
  }
  co_await ctx.exchange.send(Response::no_content());
}

asio::awaitable<void> TransactionHandlers::commit(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  // Re-hashes every file (NFR-6): may take long for a large transaction.
  auto tx = co_await offload(ctx.blocking, [&] { return service_.commit(ctx.caller, *id); });
  if (!tx) {
    co_return co_await fail(ctx, tx.error());
  }
  co_await ctx.exchange.send(Response::json(http::status::ok, encode_transaction(*tx)));
}

asio::awaitable<void> TransactionHandlers::retry(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  auto tx = co_await offload(ctx.blocking, [&] { return service_.retry_forward(ctx.caller, *id); });
  if (!tx) {
    co_return co_await fail(ctx, tx.error());
  }
  co_await ctx.exchange.send(Response::json(http::status::ok, encode_transaction(*tx)));
}

asio::awaitable<void> TransactionHandlers::list_files(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  auto tx = co_await offload(ctx.blocking, [&] { return service_.get(ctx.caller, *id); });
  if (!tx) {
    co_return co_await fail(ctx, tx.error());
  }
  co_await ctx.exchange.send(Response::json(http::status::ok, encode_files(tx->files)));
}

asio::awaitable<void> TransactionHandlers::download(RequestContext& ctx) {
  auto id = id_param(ctx);
  if (!id) {
    co_return co_await fail(ctx, id.error());
  }
  auto path = path_param(ctx);
  if (!path) {
    co_return co_await fail(ctx, path.error());
  }

  // open_download() applies the access and state rules; the transaction is
  // immutable once readable, so the entry read here matches the file.
  auto file = co_await offload(ctx.blocking,
                               [&] { return service_.open_download(ctx.caller, *id, *path); });
  if (!file) {
    co_return co_await fail(ctx, file.error());
  }
  auto tx = co_await offload(ctx.blocking, [&] { return service_.get(ctx.caller, *id); });
  if (!tx) {
    co_return co_await fail(ctx, tx.error());
  }
  const auto* entry = tx->find_file(*path);
  if (entry == nullptr) {
    co_return co_await fail(ctx, Error::make(ErrCode::notfound, "no such file: " + path->str()));
  }

  auto sent = co_await ctx.exchange.send_file(*file, entry->sha256);
  if (!sent) {
    tlog_.warn("api", "download {} {} aborted: {}", id->str(), path->str(), sent.error().detail);
    co_return;
  }

  blog_.record({
      .type = logging::BizEventType::downloaded,
      .tx = *id,
      .actor = ctx.caller.name,
      .from_user = tx->sender,
      .to_user = tx->target_user,
      .to_server = tx->target_server,
      .file = path->str(),
      .size = entry->size,
      .sha256 = entry->sha256.to_hex(),
  });
}

// --- Peers ------------------------------------------------------------------

asio::awaitable<void> TransactionHandlers::receive(RequestContext& ctx) {
  auto body = co_await ctx.exchange.read_body_string(options_.max_json_bytes);
  if (!body) {
    co_return co_await fail(ctx, body.error());
  }
  auto req = decode_receive(*body);
  if (!req) {
    co_return co_await fail(ctx, req.error());
  }
  auto tx = co_await offload(ctx.blocking, [&] { return service_.receive(ctx.caller, *req); });
  if (!tx) {
    co_return co_await fail(ctx, tx.error());
  }
  co_await ctx.exchange.send(Response::json(http::status::created, encode_transaction(*tx)));
}

// --- Helpers ----------------------------------------------------------------

Result<common::TransactionId> TransactionHandlers::id_param(const RequestContext& ctx) {
  const auto* text = ctx.param("id");
  if (text == nullptr) {
    return std::unexpected(Error::make(ErrCode::internal, "route has no {id}"));
  }
  return common::TransactionId::parse(*text);
}

Result<common::RelativePath> TransactionHandlers::path_param(const RequestContext& ctx) {
  const auto* text = ctx.param("path");
  if (text == nullptr) {
    return std::unexpected(Error::make(ErrCode::internal, "route has no {path*}"));
  }
  return common::RelativePath::parse(*text);
}

asio::awaitable<void> TransactionHandlers::fail(RequestContext& ctx, const Error& err) {
  if (ctx.exchange.responded()) {
    co_return;
  }

  const auto& req = ctx.exchange.request();
  if (status_for(err.code) == http::status::internal_server_error) {
    tlog_.error("api", "{} {}: {}: {} ({}:{})", sv(req.method_string()), sv(req.target()),
                common::to_string(err.code), err.detail, err.origin.file_name(),
                err.origin.line());
  } else if (ctx.caller.is_peer) {
    // A refused push is otherwise visible only in the sending server's log.
    // `conflict` is a sender resuming an interrupted push: expected.
    if (err.code == ErrCode::conflict) {
      tlog_.info("api", "{} {} from peer {}: {}: {}", sv(req.method_string()), sv(req.target()),
                 ctx.caller.name, common::to_string(err.code), err.detail);
    } else {
      tlog_.warn("api", "{} {} from peer {}: {}: {}", sv(req.method_string()), sv(req.target()),
                 ctx.caller.name, common::to_string(err.code), err.detail);
    }
  }

  if (err.code == ErrCode::forbidden) {
    co_await ctx.exchange.send(
        Response::error(Error::make(ErrCode::notfound, "no such transaction")));
    co_return;
  }
  co_await ctx.exchange.send(Response::error(err));
}

}  // namespace confide::api

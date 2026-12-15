#pragma once
#include "api/router.hpp"
#include "logging/business_log.hpp"
#include "logging/tech_log.hpp"
#include "transaction/service.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace confide::api {

struct HandlerOptions {
  std::size_t max_json_bytes = std::size_t{64} * 1024;  // limit for JSON request bodies
  // Largest file (X-Upload-Length); 0 = no limit. The server's body limit
  // only sees one request, and a resumed file arrives in several.
  std::uint64_t max_upload_bytes = 0;
  // This server's instance_name. /internal requests that name another
  // destination (X-Confide-Destination, edge_arch.md §4.1) are refused with
  // 422 `unknown_destination`; empty = no check (tests).
  std::string local_server{};
};

// Translates REST calls into TransactionService calls and errors into status
// codes (Architecture §8). No business rules here: state and access checks
// are the service's job.
//
// `forbidden` from the service is answered as 404, so outsiders can't probe
// which transaction ids exist (NFR-7).
class TransactionHandlers {
public:
  TransactionHandlers(transaction::TransactionService& service, logging::BusinessLog& blog,
                      logging::TechLog& tlog, HandlerOptions options = {});

  // Adds every route below to `router`; the handlers must outlive it.
  // register_routes() = register_user_routes() + register_internal_routes(),
  // for a server that serves both on one port.
  Result<void> register_routes(Router& router);
  // /transactions/* (Access::user), for the user listener.
  Result<void> register_user_routes(Router& router);
  // /internal/* (Access::peer), for the peer listener (edge_arch.md §5.2).
  // Before the handler runs, the relay headers are checked: an unknown
  // X-Confide-Relay version is 400 `validation`, another server's name in
  // X-Confide-Destination is 422 `unknown_destination`, and X-Confide-Via
  // goes into Caller::via.
  Result<void> register_internal_routes(Router& router);

  // --- Users (Access::user) -----------------------------------------------

  // POST /transactions                     -> 201 + transaction
  asio::awaitable<void> create(RequestContext& ctx);

  // GET /transactions?box=in|out           -> 200 + list (box defaults to in)
  asio::awaitable<void> list(RequestContext& ctx);

  // GET /transactions/{id}                 -> 200 + transaction
  asio::awaitable<void> get(RequestContext& ctx);

  // PUT /transactions/{id}/files/{path*}   -> 201 + file entry
  // Required headers: X-Checksum-SHA256 and X-Upload-Length (the whole
  // file); X-Upload-Offset (default 0) continues an interrupted upload, and
  // the body is then the rest of the file (FR-15). Streams the body into
  // PendingUpload in storage::kChunkBytes chunks (`integrity` -> 422). If
  // the connection breaks, the bytes received so far are kept.
  asio::awaitable<void> upload(RequestContext& ctx);

  // GET /transactions/{id}/uploads/{path*}?sha256=HEX&length=N
  //                                        -> 200 + {"offset": N}
  // Where to continue an interrupted upload of this content: 0 if there is
  // nothing to continue (409 `resume_conflict` while it is still running).
  asio::awaitable<void> upload_offset(RequestContext& ctx);

  // DELETE /transactions/{id}/files/{path*} -> 204
  asio::awaitable<void> remove_file(RequestContext& ctx);

  // DELETE /transactions/{id}              -> 204
  // The sender's own transaction, only while open (409 once committed).
  asio::awaitable<void> discard(RequestContext& ctx);

  // POST /transactions/{id}/commit         -> 200 + transaction
  asio::awaitable<void> commit(RequestContext& ctx);

  // POST /transactions/{id}/retry          -> 200 + transaction
  // Another attempt to forward it to its target server, now (sender only).
  asio::awaitable<void> retry(RequestContext& ctx);

  // GET /transactions/{id}/files           -> 200 + file list
  asio::awaitable<void> list_files(RequestContext& ctx);

  // GET /transactions/{id}/files/{path*}   -> 200 + streamed file
  // Logs `downloaded` only after the whole file was sent.
  asio::awaitable<void> download(RequestContext& ctx);

  // --- Peers (Access::peer, Architecture §7) -------------------------------

  // POST /internal/transactions            -> 201 + transaction
  asio::awaitable<void> receive(RequestContext& ctx);

  // GET  /internal/transactions/{id},
  // PUT  /internal/transactions/{id}/files/{path*},
  // GET  /internal/transactions/{id}/uploads/{path*} and
  // POST /internal/transactions/{id}/commit use get(), upload(),
  // upload_offset() and commit():
  // the Caller carries is_peer, and the service applies the peer rules. The
  // GET lets a forwarder that retries see how far an earlier push got.

private:
  using Method = asio::awaitable<void> (TransactionHandlers::*)(RequestContext&);
  Result<void> add_routes(Router& router, bool internal);
  Result<void> check_relay_headers(RequestContext& ctx) const;
  // check_relay_headers(), then `fn`. Not a coroutine: GCC 14 crashes on
  // `co_await (this->*fn)(ctx)` (internal compiler error in gimplify).
  asio::awaitable<void> internal_call(RequestContext& ctx, Method fn);
  // fail() with an error it owns, for internal_call().
  asio::awaitable<void> fail_owned(RequestContext& ctx, common::Error err);

  // Parses the {id} / {path*} parameters; `validation` (400) if malformed.
  static Result<common::TransactionId> id_param(const RequestContext& ctx);
  static Result<common::RelativePath> path_param(const RequestContext& ctx);

  // Response::error() with `forbidden` turned into `notfound`; logs 5xx
  // errors to the technical log.
  asio::awaitable<void> fail(RequestContext& ctx, const common::Error& err);

  transaction::TransactionService& service_;
  logging::BusinessLog& blog_;
  logging::TechLog& tlog_;
  HandlerOptions options_;
};

}  // namespace confide::api

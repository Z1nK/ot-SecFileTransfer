#pragma once
// Building an outgoing transaction: create, upload, commit. In ftc, shared by
// `send` (all steps at once) and `create` / `add` / `rm` / `commit` (one step each).
#include "client.hpp"
#include "local_files.hpp"

#include <common/id.hpp>
#include <net/http_client.hpp>

#include <boost/json.hpp>

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace confide::client {

struct NewTransaction {
  std::string to;  // USER or GROUP, optionally @SERVER
  std::optional<int> retention_days;
  std::optional<std::string> comment;
};

// POST /transactions; returns the new transaction's id.
Result<common::TransactionId> create_transaction(net::HttpClient& client,
                                                 const NewTransaction& req);

// Called after each file is stored, e.g. to show progress. `skipped` is
// true for a file the transaction already holds with the same content.
using OnUploaded = std::function<void(const LocalFile&, bool skipped)>;

// What to do when the connection breaks (FR-15). An upload continues where
// it stopped, so a retry only sends the rest of the file.
struct RetryOptions {
  // Failed attempts in a row before giving up; an attempt that got bytes
  // further than the one before starts the count again. 0 = no retry.
  int retries = 5;
  // Wait before the first retry, doubled for each further one up to `max_wait`.
  std::chrono::milliseconds first_wait{2000};
  std::chrono::milliseconds max_wait{30'000};
  // Told about each retry before its wait, e.g. to print it. `failures`
  // counts from 1 up to `retries`.
  std::function<void(const Error& err, int failures, int retries, std::chrono::milliseconds wait)>
      on_retry{};
  // How to wait; tests replace it.
  std::function<void(std::chrono::milliseconds)> sleep{};
};

// Uploads each file with its checksum, calling `on_uploaded` once it is
// stored. A file already in the transaction under the same path is replaced,
// or skipped if it has the same content (so `add` after a failed `send`
// only sends what is missing). An upload cut off part-way is continued
// where it stopped, as `retry` allows; a file whose content changed
// meanwhile is sent again from the start.
Result<void> upload_files(net::HttpClient& client, const common::TransactionId& id,
                          const std::vector<LocalFile>& files,
                          const OnUploaded& on_uploaded = {}, const RetryOptions& retry = {});

// Commits; returns the transaction as the server sent it back. If the
// connection breaks, asks whether the commit went through before trying
// again, as `retry` allows.
Result<boost::json::object> commit_transaction(net::HttpClient& client,
                                               const common::TransactionId& id,
                                               const RetryOptions& retry = {});

}  // namespace confide::client

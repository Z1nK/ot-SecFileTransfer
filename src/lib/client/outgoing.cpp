#include "outgoing.hpp"

#include "reply.hpp"

#include <boost/beast/http/verb.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <string>
#include <system_error>
#include <thread>

namespace confide::client {

namespace {

using http_verb = boost::beast::http::verb;

// The connection broke or the server can't take it right now: a retry may
// get through. Anything else (no access, committed, a local read error, ...)
// would fail the same way again.
bool retryable(ErrCode code) {
  return code == ErrCode::unavailable || code == ErrCode::resume_conflict;
}

// Counts failed attempts in a row and waits before the next one. `progress`
// says whether this attempt got further than the one before.
class Retrier {
public:
  explicit Retrier(const RetryOptions& options) : options_(options) {}

  // Ok: wait done, try again. The error: give up with it.
  Result<void> failed(Error err, bool progress) {
    if (progress) {
      failures_ = 0;
    }
    if (!retryable(err.code) || failures_ >= options_.retries) {
      if (failures_ > 0) {
        err.detail += std::format(" (gave up after {} attempts)", failures_ + 1);
      }
      return std::unexpected(std::move(err));
    }
    ++failures_;
    auto wait = options_.first_wait;
    for (int i = 1; i < failures_ && wait < options_.max_wait; ++i) {
      wait *= 2;
    }
    wait = std::min(wait, options_.max_wait);
    if (options_.on_retry) {
      options_.on_retry(err, failures_, options_.retries, wait);
    }
    if (options_.sleep) {
      options_.sleep(wait);
    } else {
      std::this_thread::sleep_for(wait);
    }
    return {};
  }

private:
  const RetryOptions& options_;
  int failures_ = 0;
};

// Files already in the transaction: path -> sha256 hex.
Result<std::map<std::string, std::string, std::less<>>> stored_files(
    net::HttpClient& client, const common::TransactionId& id) {
  CFD_TRY(reply, client.call(http_verb::get, tx_target(id) + "/files"));
  CFD_TRY(list, parse_list(reply, "files"));
  std::map<std::string, std::string, std::less<>> out;
  for (const auto& item : list) {
    if (const auto* obj = item.if_object()) {
      out.emplace(str(*obj, "path"), str(*obj, "sha256"));
    }
  }
  return out;
}

Result<std::uint64_t> local_size(const std::filesystem::path& p) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(p, ec);
  if (ec) {
    return fail(ErrCode::io, std::format("{}: {}", p.string(), ec.message()));
  }
  return size;
}

// One file, continued where an earlier attempt stopped.
Result<void> upload_one(net::HttpClient& client, const common::TransactionId& id,
                        const LocalFile& file, const RetryOptions& options) {
  const auto encoded = net::url_encode_path(file.path.str());
  const auto files_target = tx_target(id) + "/files/" + encoded;

  // Hashed again if the server finds the bytes don't match: the file
  // changed while it was being sent. That restart happens once.
  bool rehashed = false;
  CFD_TRY(sha, hash_file(file.source));
  CFD_TRY(length, local_size(file.source));

  Retrier retrier(options);
  std::uint64_t reached = 0;  // furthest offset the server reported
  while (true) {
    bool progress = false;
    auto attempt = [&]() -> Result<void> {
      CFD_TRY(reply, client.call(http_verb::get,
                                 std::format("{}/uploads/{}?sha256={}&length={}", tx_target(id),
                                             encoded, sha.to_hex(), length)));
      CFD_TRY(obj, parse_object(reply));
      const auto offset = num(obj, "offset");
      progress = offset > reached;
      reached = std::max(reached, offset);
      CFD_TRYV(client.upload(files_target, file.source,
                             net::UploadRange{.sha256 = sha, .length = length, .offset = offset}));
      return {};
    };
    auto res = attempt();
    if (res) {
      return {};
    }
    if (res.error().code == ErrCode::integrity && !rehashed) {
      rehashed = true;
      CFD_TRY(new_sha, hash_file(file.source));
      CFD_TRY(new_length, local_size(file.source));
      sha = new_sha;
      length = new_length;
      reached = 0;
      continue;
    }
    CFD_TRYV(retrier.failed(std::move(res).error(), progress));
  }
}

}  // namespace

Result<common::TransactionId> create_transaction(net::HttpClient& client,
                                                 const NewTransaction& req) {
  const auto at = req.to.rfind('@');
  json::object body{{"target_user", req.to.substr(0, at)}};
  if (at != std::string::npos) {
    body["target_server"] = req.to.substr(at + 1);
  }
  if (req.retention_days) {
    body["retention_days"] = *req.retention_days;
  }
  if (req.comment) {
    body["comment"] = *req.comment;
  }

  CFD_TRY(created, client.call(http_verb::post, "/transactions", json::serialize(body)));
  CFD_TRY(tx, parse_object(created));
  return common::TransactionId::parse(str(tx, "id"));
}

Result<void> upload_files(net::HttpClient& client, const common::TransactionId& id,
                          const std::vector<LocalFile>& files, const OnUploaded& on_uploaded,
                          const RetryOptions& retry) {
  std::map<std::string, std::string, std::less<>> stored;
  {
    Retrier retrier(retry);
    while (true) {
      auto res = stored_files(client, id);
      if (res) {
        stored = std::move(*res);
        break;
      }
      CFD_TRYV(retrier.failed(std::move(res).error(), false));
    }
  }

  for (const auto& file : files) {
    bool skipped = false;
    if (const auto it = stored.find(file.path.str()); it != stored.end()) {
      CFD_TRY(sha, hash_file(file.source));
      skipped = it->second == sha.to_hex();
    }
    if (!skipped) {
      CFD_TRYV(upload_one(client, id, file, retry));
    }
    if (on_uploaded) {
      on_uploaded(file, skipped);
    }
  }
  return {};
}

Result<json::object> commit_transaction(net::HttpClient& client, const common::TransactionId& id,
                                        const RetryOptions& retry) {
  Retrier retrier(retry);
  bool asked_before = false;
  while (true) {
    if (asked_before) {
      // The last request may have been committed with only the answer lost.
      if (auto reply = client.call(http_verb::get, tx_target(id)); reply) {
        CFD_TRY(tx, parse_object(*reply));
        if (str(tx, "state") != "open") {
          return tx;
        }
      } else {
        CFD_TRYV(retrier.failed(std::move(reply).error(), false));
        continue;
      }
    }
    asked_before = true;
    auto reply = client.call(http_verb::post, tx_target(id) + "/commit");
    if (reply) {
      return parse_object(*reply);
    }
    CFD_TRYV(retrier.failed(std::move(reply).error(), false));
  }
}

}  // namespace confide::client

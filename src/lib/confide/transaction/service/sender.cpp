#include "transaction/service/detail.hpp"
#include "transaction/state_machine.hpp"

#include <algorithm>
#include <optional>
#include <vector>

namespace confide::transaction {

using namespace detail;  // NOLINT(google-build-using-namespace)

namespace {

void upsert_file(std::vector<FileEntry>& files, FileEntry entry) {
  const auto it = std::ranges::lower_bound(files, entry.path, {}, &FileEntry::path);
  if (it != files.end() && it->path == entry.path) {
    *it = std::move(entry);
  } else {
    files.insert(it, std::move(entry));
  }
}

}  // namespace

Result<Transaction> TransactionService::create(const Caller& caller, const CreateRequest& req) {
  if (caller.is_peer) {
    return fail(ErrCode::forbidden, "peers cannot create transactions");
  }
  if (req.target_user.empty()) {
    return fail(ErrCode::validation, "target_user is empty");
  }
  if (req.retention_days < 0) {
    return fail(ErrCode::validation, "retention_days must not be negative");
  }
  if (req.retention_days > options_.max_retention_days) {
    return fail(ErrCode::validation, std::format("retention_days must be at most {}, got {}",
                                                 options_.max_retention_days, req.retention_days));
  }
  CFD_TRYV(check_comment(req.comment, options_.max_comment_length));

  const bool local_target = req.target_server.empty() || req.target_server == options_.local_server;
  const std::string target_server = local_target ? std::string{} : req.target_server;

  std::string target_user = req.target_user;
  if (options_.check_destination) {
    CFD_TRY(canonical, options_.check_destination(req.target_user, target_server));
    target_user = std::move(canonical);
  }

  const auto created = clock_.now();
  const int days = req.retention_days == 0 ? options_.default_retention_days : req.retention_days;
  CFD_TRY(expires, common::expires_at(created, days));

  Transaction tx{
      .id = common::TransactionId::generate(),
      .sender = caller.name,
      .target_user = std::move(target_user),
      .target_server = target_server,
      .origin_server = {},
      .comment = req.comment,
      .state = State::open,
      .created_at = created,
      .expires_at = expires,
  };
  CFD_TRYV(repo_.insert(tx));

  blog_.record(event_for(BizEventType::tx_created, tx, caller));
  return tx;
}

void detail::UploadSlotRelease::operator()(UploadSlot* slot) const noexcept {
  {
    const std::scoped_lock lock(slot->service->uploads_mu_);
    slot->service->active_uploads_.erase({slot->id, slot->path});
  }
  delete slot;  // NOLINT(cppcoreguidelines-owning-memory)
}

Result<std::unique_ptr<detail::UploadSlot, detail::UploadSlotRelease>>
TransactionService::claim_upload(const common::TransactionId& id,
                                 const common::RelativePath& path) {
  const std::scoped_lock lock(uploads_mu_);
  if (!active_uploads_.emplace(id, path.str()).second) {
    return fail(ErrCode::resume_conflict, "'" + path.str() + "' is being uploaded right now");
  }
  return std::unique_ptr<detail::UploadSlot, detail::UploadSlotRelease>(
      new detail::UploadSlot{.service = this, .id = id, .path = path.str()});  // NOLINT
}

bool TransactionService::upload_active(const common::TransactionId& id,
                                       const common::RelativePath& path) const {
  const std::scoped_lock lock(uploads_mu_);
  return active_uploads_.contains({id, path.str()});
}

Result<PendingUpload> TransactionService::begin_upload(const Caller& caller,
                                                       const common::TransactionId& id,
                                                       const common::RelativePath& path,
                                                       const storage::UploadKey& key,
                                                       std::uint64_t offset) {
  CFD_TRY(mu, lock_existing(id));
  const std::scoped_lock lock(*mu);

  const auto tx = repo_.find(id);
  if (!tx) {
    return not_found(id);
  }
  if (!may_write(caller, *tx)) {
    return forbidden(id);
  }
  CFD_TRYV(require_mutable(tx->state));

  // The lock is released before any bytes arrive; finish() checks again.
  // A resume re-reads the bytes already there while holding it: other
  // calls on this transaction wait that long (a local read, not a network
  // transfer).
  CFD_TRY(slot, claim_upload(id, path));
  CFD_TRY(upload, store_.begin_upload(id, path, key, offset));
  return PendingUpload(*this, id, caller, std::move(slot), std::move(upload));
}

Result<std::uint64_t> TransactionService::upload_offset(const Caller& caller,
                                                        const common::TransactionId& id,
                                                        const common::RelativePath& path,
                                                        const storage::UploadKey& key) {
  CFD_TRY(mu, lock_existing(id));
  const std::scoped_lock lock(*mu);

  const auto tx = repo_.find(id);
  if (!tx) {
    return not_found(id);
  }
  if (!may_write(caller, *tx)) {
    return forbidden(id);
  }
  CFD_TRYV(require_mutable(tx->state));
  if (upload_active(id, path)) {
    // Its size is still growing, and a mismatching key would delete it.
    return fail(ErrCode::resume_conflict, "'" + path.str() + "' is being uploaded right now");
  }
  return store_.partial_offset(id, path, key);
}

Result<FileEntry> PendingUpload::finish() {
  CFD_TRY(mu, service_->lock_existing(id_));
  const std::scoped_lock lock(*mu);

  auto tx = service_->repo_.find(id_);
  if (!tx) {
    return not_found(id_);
  }
  // Committed or expired while the bytes were arriving: the temp file is
  // dropped with `upload_`.
  CFD_TRYV(require_mutable(tx->state));

  CFD_TRY(stored, upload_.commit());
  slot_.reset();  // the file is in place: the path is free for the next upload
  FileEntry entry{.path = stored.path, .size = stored.size, .sha256 = stored.sha256};
  upsert_file(tx->files, entry);
  CFD_TRYV(service_->repo_.save(*tx));

  auto ev = event_for(BizEventType::file_added, *tx, caller_);
  ev.file = entry.path.str();
  ev.size = entry.size;
  ev.sha256 = entry.sha256.to_hex();
  service_->blog_.record(ev);
  return entry;
}

Result<void> TransactionService::remove_file(const Caller& caller, const common::TransactionId& id,
                                             const common::RelativePath& path) {
  CFD_TRY(mu, lock_existing(id));
  const std::scoped_lock lock(*mu);

  auto tx = repo_.find(id);
  if (!tx) {
    return not_found(id);
  }
  if (!may_write(caller, *tx)) {
    return forbidden(id);
  }
  CFD_TRYV(require_mutable(tx->state));

  if (!upload_active(id, path)) {
    // An interrupted upload of it goes too, or a resume would bring it back.
    (void)store_.remove_partial(id, path);
  }
  const auto it = std::ranges::find(tx->files, path, &FileEntry::path);
  if (it == tx->files.end()) {
    return fail(ErrCode::notfound, "no such file: " + path.str());
  }
  CFD_TRYV(store_.remove_file(id, path));
  tx->files.erase(it);
  CFD_TRYV(repo_.save(*tx));

  auto ev = event_for(BizEventType::file_removed, *tx, caller);
  ev.file = path.str();
  blog_.record(ev);
  return {};
}

Result<Transaction> TransactionService::commit(const Caller& caller,
                                               const common::TransactionId& id) {
  std::optional<Transaction> committed;
  {
    CFD_TRY(mu, lock_existing(id));
    const std::scoped_lock lock(*mu);

    auto found = repo_.find(id);
    if (!found) {
      return not_found(id);
    }
    auto tx = std::move(*found);
    if (!may_write(caller, tx)) {
      return forbidden(id);
    }
    CFD_TRYV(check_transition(tx.state, State::committed));

    // NFR-6: the bytes on disk must still be the ones that were uploaded.
    for (const auto& entry : tx.files) {
      CFD_TRY(actual, store_.hash_file(id, entry.path));
      if (actual.size != entry.size || actual.sha256 != entry.sha256) {
        return fail(ErrCode::integrity, "file changed on disk: " + entry.path.str());
      }
    }

    tx.state = State::committed;
    tx.committed_at = clock_.now();
    CFD_TRYV(repo_.save_manifest(tx));
    CFD_TRYV(repo_.save(tx));
    // Uploads not finished by now can never be: their bytes go. An upload
    // still running fails in finish() and its suspend() finds no folder.
    (void)store_.remove_partials(id);

    const bool pushed = is_origin_peer(caller, tx);
    auto ev = event_for(pushed ? BizEventType::received : BizEventType::committed, tx, caller);
    ev.file_count = static_cast<std::uint32_t>(tx.files.size());
    ev.total_bytes = tx.total_bytes();
    blog_.record(ev);
    committed = std::move(tx);
  }

  if (options_.on_committed) {
    options_.on_committed(*committed);
  }
  return std::move(*committed);
}

Result<Transaction> TransactionService::retry_forward(const Caller& caller,
                                                      const common::TransactionId& id) {
  std::optional<Transaction> queued;
  {
    CFD_TRY(mu, lock_existing(id));
    const std::scoped_lock lock(*mu);

    auto found = repo_.find(id);
    if (!found) {
      return not_found(id);
    }
    auto tx = std::move(*found);
    if (!is_sender(caller, tx)) {
      return forbidden(id);
    }
    if (tx.state == State::expired) {
      return fail(ErrCode::gone, "transaction has expired");
    }
    if (!is_outgoing(tx)) {
      return fail(ErrCode::conflict,
                  std::format("transaction {} is {}{}, not waiting to be forwarded", id.str(),
                              to_string(tx.state),
                              tx.target_server.empty() ? " for a local user" : ""));
    }
    // Keeps attempts and the last error: the sender still sees why it
    // failed until the next attempt says otherwise. Already `pending`: the
    // attempt is scheduled, asking again neither moves it nor writes.
    if (tx.forwarding && tx.forwarding->status != ForwardStatus::pending) {
      auto& fwd = *tx.forwarding;
      auto at = clock_.now();
      if (fwd.last_attempt_at) {
        at = std::max(at, *fwd.last_attempt_at + options_.retry_min_interval);
      }
      if (fwd.status == ForwardStatus::retrying && fwd.next_attempt_at) {
        at = std::min(at, *fwd.next_attempt_at);  // never later than it was going to be
      }
      fwd.status = ForwardStatus::pending;
      fwd.next_attempt_at = at;
      CFD_TRYV(repo_.save(tx));
    }
    queued = std::move(tx);
  }

  if (options_.on_retry) {
    options_.on_retry(*queued);
  }
  return std::move(*queued);
}

Result<void> TransactionService::discard(const Caller& caller, const common::TransactionId& id) {
  return destroy(id, BizEventType::discarded, caller, [&](const Transaction& tx) -> Result<void> {
    // The sender only: not the target, and not the peer that pushed it.
    if (!is_sender(caller, tx)) {
      return forbidden(id);
    }
    return require_mutable(tx.state);
  });
}

}  // namespace confide::transaction

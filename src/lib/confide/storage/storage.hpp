#pragma once
#include "common/error.hpp"
#include "common/id.hpp"
#include "common/path_sanitizer.hpp"
#include "common/sha256.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace confide::storage {

using common::Result;

// Suggested buffer size for streamed reads and writes.
inline constexpr std::size_t kChunkBytes = std::size_t{1} << 20;

// A payload file inside a transaction, as found on disk.
struct FileInfo {
  common::RelativePath path;
  std::uint64_t size = 0;
};

// A payload file together with the SHA-256 of its content.
struct StoredFile {
  common::RelativePath path;
  std::uint64_t size = 0;
  common::Sha256Digest sha256;
};

// What a resumable upload is for, as the client declared it: the SHA-256 and
// size of the whole file. A partial file is only continued by an upload with
// the same key, so a file that changed on the client side starts over.
struct UploadKey {
  common::Sha256Digest sha256;
  std::uint64_t length = 0;

  bool operator==(const UploadKey&) const = default;
};

// Small JSON documents kept next to a transaction's files. 
enum class Document : std::uint8_t {
  meta,      // meta.json: sender, target, state, created, retention
  manifest,  // manifest.json: written on commit, file list with sha256
};

std::string_view file_name(Document doc);

namespace detail {
struct FileCloser {
  void operator()(std::FILE* f) const noexcept;
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;
}  // namespace detail

// An upload in progress: bytes go to a file outside files/ and into a SHA-256
// hasher. Only commit() moves the file into the transaction, with an atomic
// rename, so an interrupted upload never leaves a partial file there (NFR-6).
//
// Two kinds:
//   - a payload file (FileStore::begin_upload) is written to
//     transactions/<id>/partial/. Dropping it without commit() keeps the
//     bytes received so far (suspend()), so a later upload with the same
//     UploadKey continues from there (FR-15).
//   - a document (meta.json, manifest.json) is written to tmp/; dropping it
//     deletes the temp file.
//
// A failed write() or a commit() that fails on the content (checksum,
// clash, disk) deletes the file; the Upload is finished after that and
// further calls return `internal`.
class Upload {
public:
  Upload(Upload&& other) noexcept;
  Upload& operator=(Upload&& other) noexcept;
  Upload(const Upload&) = delete;
  Upload& operator=(const Upload&) = delete;
  ~Upload();

  Result<void> write(common::ByteSpan chunk);
  Result<void> write(std::string_view chunk);

  // Bytes in the file so far, including those of an earlier attempt that
  // this one continues.
  std::uint64_t size() const noexcept { return size_; }

  // Flushes and fsyncs the temp file, checks the digest and renames the file
  // into place, replacing an existing file with the same path. A payload
  // file is checked against its UploadKey, a document against `expected`.
  //   `validation` - a payload file is shorter than its UploadKey says; the
  //                  bytes are kept for a later attempt
  //   `integrity`  - digest differs from the expected one
  //   `conflict`   - the path clashes with a directory, or a parent
  //                  component is an existing file ("a" vs "a/b")
  //   `io`         - flush, fsync, mkdir or rename failed
  Result<StoredFile> commit(const std::optional<common::Sha256Digest>& expected = std::nullopt);

  // Ends a payload upload without committing it: flushes and fsyncs what
  // arrived so it can be continued later. Called by the destructor too (best
  // effort there); call it explicitly to see errors. For a document, same as
  // dropping it: the temp file is deleted.
  Result<void> suspend();

private:
  friend class FileStore;

  Upload(detail::FilePtr file, common::Sha256 hasher, std::filesystem::path tmp_path,
         std::filesystem::path final_path, common::RelativePath path);

  // A payload upload: `key_path` is the file holding `key` next to the
  // partial file `tmp_path`, which already holds `size` bytes.
  Upload(detail::FilePtr file, common::Sha256 hasher, std::filesystem::path tmp_path,
         std::filesystem::path final_path, common::RelativePath path, std::filesystem::path key_path,
         UploadKey key, std::uint64_t size);

  Result<StoredFile> finish(const std::optional<common::Sha256Digest>& expected);
  void discard() noexcept;

  detail::FilePtr file_;
  common::Sha256 hasher_;
  std::filesystem::path tmp_path_;
  std::filesystem::path final_path_;
  common::RelativePath path_;
  std::filesystem::path key_path_;  // empty for a document
  std::optional<UploadKey> key_;    // set for a payload file
  std::uint64_t size_ = 0;
  bool done_ = false;
};

// A stored file opened for streamed reading.
class Download {
public:
  // Reads up to buf.size() bytes; returns 0 at end of file.
  Result<std::size_t> read(std::span<std::byte> buf);

  // Moves to `offset` bytes from the start, e.g. to send only the rest of a
  // file the other side already has part of. `validation` past the end.
  Result<void> seek(std::uint64_t offset);

  // File size at the time it was opened.
  std::uint64_t size() const noexcept { return size_; }

private:
  friend class FileStore;

  Download(detail::FilePtr file, std::uint64_t size) : file_(std::move(file)), size_(size) {}

  detail::FilePtr file_;
  std::uint64_t size_ = 0;
};

// Disk layout (Architecture §9):
//
//   <root>/
//   ├── tmp/                         document writes in progress, cleared by open()
//   └── transactions/
//       └── <transaction-id>/
//           ├── meta.json
//           ├── manifest.json
//           ├── files/<relative/path>
//           └── partial/             payload uploads not finished yet (FR-15)
//               ├── <h>.part         bytes received so far
//               └── <h>.key          "<sha256 hex> <length>": the UploadKey
//                                    (<h> = SHA-256 hex of the relative path)
//
class FileStore {
public:
  // Creates the layout under `root` if needed and deletes leftovers in tmp/
  // from a previous run. `io` if a directory can't be created or cleaned.
  static Result<FileStore> open(std::filesystem::path root);

  const std::filesystem::path& root() const noexcept { return root_; }

  // --- Transactions -------------------------------------------------------

  // `conflict` if the transaction folder already exists.
  Result<void> create_transaction(const common::TransactionId& id);

  // Deletes the folder with all files and documents. `notfound` if absent.
  Result<void> remove_transaction(const common::TransactionId& id);

  bool has_transaction(const common::TransactionId& id) const;

  // Ids of all transaction folders, e.g. to load the repository on startup.
  // Folders whose name is not a valid id are skipped.
  Result<std::vector<common::TransactionId>> list_transactions() const;

  // --- Payload files ------------------------------------------------------

  // Starts or continues the upload of `path`. `offset` is where the bytes
  // of this attempt start: 0 starts over (an earlier partial file is
  // dropped); anything else continues the partial file, which must have
  // the same `key` and exactly `offset` bytes. On resume the bytes already
  // there are read once to rebuild the hasher.
  //   `notfound`        - the transaction does not exist
  //   `validation`      - offset > key.length
  //   `resume_conflict` - nothing to continue at `offset` with this key
  Result<Upload> begin_upload(const common::TransactionId& id, const common::RelativePath& path,
                              const UploadKey& key, std::uint64_t offset = 0);

  // Bytes of `path` already received for an upload with `key`, i.e. the
  // offset to continue from. 0 if there is no partial file; a partial file
  // for another key is deleted (the file changed on the client side).
  // `notfound` if the transaction does not exist.
  Result<std::uint64_t> partial_offset(const common::TransactionId& id,
                                       const common::RelativePath& path, const UploadKey& key);

  // Deletes the partial file of `path`, if any.
  Result<void> remove_partial(const common::TransactionId& id, const common::RelativePath& path);

  // Deletes every partial file of the transaction, e.g. on commit.
  Result<void> remove_partials(const common::TransactionId& id);

  // Deletes partial files, in every transaction, that got no bytes for
  // longer than `max_idle` (by file modification time). Returns how many.
  Result<std::size_t> sweep_partials(std::chrono::seconds max_idle);

  // `notfound` if the transaction or the file does not exist.
  Result<Download> open_read(const common::TransactionId& id,
                             const common::RelativePath& path) const;

  Result<FileInfo> stat(const common::TransactionId& id, const common::RelativePath& path) const;

  // Re-reads the file and computes its SHA-256 (checksum check on commit).
  Result<StoredFile> hash_file(const common::TransactionId& id,
                               const common::RelativePath& path) const;

  // Deletes the file and any parent folders left empty. `notfound` if absent.
  Result<void> remove_file(const common::TransactionId& id, const common::RelativePath& path);

  // All payload files of a transaction, sorted by path.
  Result<std::vector<FileInfo>> list_files(const common::TransactionId& id) const;

  // --- Documents ----------------------------------------------------------

  // Replaces the document atomically (temp file + fsync + rename).
  Result<void> write_document(const common::TransactionId& id, Document doc,
                              std::string_view content);

  // `notfound` if the transaction or the document does not exist.
  Result<std::string> read_document(const common::TransactionId& id, Document doc) const;

private:
  explicit FileStore(std::filesystem::path root) : root_(std::move(root)) {}

  std::filesystem::path tmp_dir() const;
  std::filesystem::path transaction_dir(const common::TransactionId& id) const;
  std::filesystem::path files_dir(const common::TransactionId& id) const;
  std::filesystem::path partial_dir(const common::TransactionId& id) const;

  // partial/<h>.part and partial/<h>.key of `path`.
  struct PartialPaths {
    std::filesystem::path part;
    std::filesystem::path key;
  };
  Result<PartialPaths> partial_paths(const common::TransactionId& id,
                                     const common::RelativePath& path) const;

  Result<Upload> begin_write(const common::TransactionId& id, std::filesystem::path final_path,
                             common::RelativePath path);

  std::filesystem::path root_;
};

}  // namespace confide::storage

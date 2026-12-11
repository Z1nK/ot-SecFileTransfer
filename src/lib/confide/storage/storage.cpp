#include "storage/storage.hpp"

#include "storage/impl/io.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <optional>
#include <format>
#include <system_error>

// Upload is in impl/upload.cpp, Download and the shared file helpers in
// impl/io.cpp, the meta/manifest documents in impl/documents.cpp.

namespace confide::storage {

namespace fs = std::filesystem;

using common::ByteSpan;
using common::ErrCode;
using common::RelativePath;
using common::Sha256;
using common::Sha256Digest;
using common::TransactionId;
using detail::fail;
using detail::io_error;
using detail::open_file;

namespace {

constexpr std::string_view kTmpDir = "tmp";
constexpr std::string_view kTransactionsDir = "transactions";
constexpr std::string_view kFilesDir = "files";
constexpr std::string_view kPartialDir = "partial";
constexpr std::string_view kPartExt = ".part";
constexpr std::string_view kKeyExt = ".key";

// Unique temp file name within this process. tmp/ is cleared on startup and
// one storage dir belongs to one server, so a counter is enough.
std::string next_tmp_name(const TransactionId& id) {
  static std::atomic<std::uint64_t> counter{0};
  return std::format("{}-{}.part", id.str(), counter.fetch_add(1, std::memory_order_relaxed));
}

bool is_regular(const fs::path& p) {
  std::error_code ec;
  return fs::is_regular_file(p, ec);
}

std::string encode_key(const UploadKey& key) {
  return std::format("{} {}\n", key.sha256.to_hex(), key.length);
}

// nullopt if the file is missing or not what encode_key() wrote (e.g. torn
// by a crash): the partial file is then treated as one for another key.
std::optional<UploadKey> read_key(const fs::path& p) {
  auto file = open_file(p, "rb", kKeyExt);
  if (!file) {
    return std::nullopt;
  }
  char buf[128] = {};  // NOLINT(cppcoreguidelines-avoid-c-arrays)
  const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, file->get());
  const std::string_view text{buf, n};
  const auto space = text.find(' ');
  if (space == std::string_view::npos || text.empty() || text.back() != '\n') {
    return std::nullopt;
  }
  auto sha = Sha256Digest::from_hex(text.substr(0, space));
  const auto digits = text.substr(space + 1, text.size() - space - 2);
  std::uint64_t length = 0;
  const auto [end, err] = std::from_chars(digits.data(), digits.data() + digits.size(), length);
  if (!sha || err != std::errc{} || end != digits.data() + digits.size() || digits.empty()) {
    return std::nullopt;
  }
  return UploadKey{.sha256 = *sha, .length = length};
}

// Writes the key next to a fresh partial file; fsynced, so a key on disk
// never names bytes that are not there.
Result<void> write_key(const fs::path& p, const UploadKey& key, std::string_view subject) {
  CFD_TRY(file, open_file(p, "wb", subject));
  const auto text = encode_key(key);
  if (std::fwrite(text.data(), 1, text.size(), file.get()) != text.size()) {
    return io_error("write key of", subject, detail::last_errno());
  }
  return detail::sync_file(file.get(), subject);
}

void remove_pair(const fs::path& part, const fs::path& key) {
  std::error_code ec;
  fs::remove(part, ec);
  fs::remove(key, ec);
}

}  // namespace

// --- FileStore --------------------------------------------------------------

Result<FileStore> FileStore::open(fs::path root) {
  std::error_code ec;
  fs::create_directories(root / kTransactionsDir, ec);
  if (ec) {
    return io_error("create", kTransactionsDir, ec);
  }
  // Anything in tmp/ is an upload interrupted by the previous shutdown.
  fs::remove_all(root / kTmpDir, ec);
  if (ec) {
    return io_error("clean", kTmpDir, ec);
  }
  fs::create_directories(root / kTmpDir, ec);
  if (ec) {
    return io_error("create", kTmpDir, ec);
  }
  return FileStore{std::move(root)};
}

fs::path FileStore::tmp_dir() const {
  return root_ / kTmpDir;
}

// TransactionId is a validated UUID, so it is safe as a folder name.
fs::path FileStore::transaction_dir(const TransactionId& id) const {
  return root_ / kTransactionsDir / id.str();
}

fs::path FileStore::files_dir(const TransactionId& id) const {
  return transaction_dir(id) / kFilesDir;
}

fs::path FileStore::partial_dir(const TransactionId& id) const {
  return transaction_dir(id) / kPartialDir;
}

// Named by a hash of the path: flat, fixed length, and nothing in the
// client's path ends up in a file name outside files/.
Result<FileStore::PartialPaths> FileStore::partial_paths(const TransactionId& id,
                                                         const RelativePath& path) const {
  CFD_TRY(digest, Sha256::of(path.str()));
  const auto base = partial_dir(id) / digest.to_hex();
  auto part = base;
  part += kPartExt;
  auto key = base;
  key += kKeyExt;
  return PartialPaths{.part = std::move(part), .key = std::move(key)};
}

Result<void> FileStore::create_transaction(const TransactionId& id) {
  std::error_code ec;
  const bool created = fs::create_directory(transaction_dir(id), ec);
  if (ec) {
    return io_error("create transaction", id.str(), ec);
  }
  if (!created) {
    return fail(ErrCode::conflict, std::format("storage: transaction {} exists", id.str()));
  }
  fs::create_directory(files_dir(id), ec);
  if (ec) {
    return io_error("create transaction", id.str(), ec);
  }
  return {};
}

Result<void> FileStore::remove_transaction(const TransactionId& id) {
  std::error_code ec;
  const auto removed = fs::remove_all(transaction_dir(id), ec);
  if (ec) {
    return io_error("remove transaction", id.str(), ec);
  }
  if (removed == 0) {
    return fail(ErrCode::notfound, std::format("storage: no transaction {}", id.str()));
  }
  return {};
}

bool FileStore::has_transaction(const TransactionId& id) const {
  std::error_code ec;
  return fs::is_directory(files_dir(id), ec);
}

Result<std::vector<TransactionId>> FileStore::list_transactions() const {
  std::vector<TransactionId> ids;
  std::error_code ec;
  for (fs::directory_iterator it{root_ / kTransactionsDir, ec}, end; !ec && it != end;
       it.increment(ec)) {
    if (!it->is_directory(ec)) {
      continue;
    }
    if (auto id = TransactionId::parse(it->path().filename().string())) {
      ids.push_back(std::move(*id));
    }
  }
  if (ec) {
    return io_error("list", kTransactionsDir, ec);
  }
  std::ranges::sort(ids);
  return ids;
}

Result<Upload> FileStore::begin_write(const TransactionId& id, fs::path final_path,
                                      RelativePath path) {
  if (!has_transaction(id)) {
    return fail(ErrCode::notfound, std::format("storage: no transaction {}", id.str()));
  }
  auto tmp_path = tmp_dir() / next_tmp_name(id);
  CFD_TRY(file, open_file(tmp_path, "wb", path.str()));
  CFD_TRY(hasher, Sha256::create());
  return Upload{std::move(file), std::move(hasher), std::move(tmp_path), std::move(final_path),
                std::move(path)};
}

Result<Upload> FileStore::begin_upload(const TransactionId& id, const RelativePath& path,
                                       const UploadKey& key, std::uint64_t offset) {
  if (!has_transaction(id)) {
    return fail(ErrCode::notfound, std::format("storage: no transaction {}", id.str()));
  }
  if (offset > key.length) {
    return fail(ErrCode::validation,
                std::format("storage: offset {} is past the end of '{}' ({} bytes)", offset,
                            path.str(), key.length));
  }
  CFD_TRY(paths, partial_paths(id, path));
  CFD_TRY(hasher, Sha256::create());

  if (offset == 0) {
    std::error_code ec;
    fs::create_directories(partial_dir(id), ec);
    if (ec) {
      return io_error("create partial folder of", id.str(), ec);
    }
    // Key first, then a truncated .part: a crash in between leaves a key
    // with an empty or missing file, which partial_offset() reads as 0.
    CFD_TRYV(write_key(paths.key, key, path.str()));
    CFD_TRY(file, open_file(paths.part, "wb", path.str()));
    return Upload{std::move(file), std::move(hasher), std::move(paths.part),
                  path.under(files_dir(id)), path, std::move(paths.key), key, 0};
  }

  const auto refuse = [&](std::string_view why) {
    return fail(ErrCode::resume_conflict,
                std::format("storage: can't continue '{}' at byte {}: {}", path.str(), offset, why));
  };
  if (read_key(paths.key) != key) {
    return refuse("no partial file for this content");
  }
  std::error_code ec;
  const auto have = fs::file_size(paths.part, ec);
  if (ec) {
    return refuse("no partial file for this content");
  }
  if (have != offset) {
    return refuse(std::format("{} bytes received so far", have));
  }

  // Rebuild the hasher from the bytes already there. Only reads a local
  // file, so it is much faster than receiving them again.
  {
    CFD_TRY(in, open_file(paths.part, "rb", path.str()));
    std::vector<std::byte> buf(kChunkBytes);
    std::uint64_t left = offset;
    while (left > 0) {
      const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
      const std::size_t n = std::fread(buf.data(), 1, want, in.get());
      if (n != want) {
        return io_error("read partial", path.str(), detail::last_errno());
      }
      CFD_TRYV(hasher.update(ByteSpan{buf.data(), n}));
      left -= n;
    }
  }
  CFD_TRY(file, open_file(paths.part, "ab", path.str()));
  return Upload{std::move(file), std::move(hasher), std::move(paths.part),
                path.under(files_dir(id)), path, std::move(paths.key), key, offset};
}

Result<std::uint64_t> FileStore::partial_offset(const TransactionId& id, const RelativePath& path,
                                                const UploadKey& key) {
  if (!has_transaction(id)) {
    return fail(ErrCode::notfound, std::format("storage: no transaction {}", id.str()));
  }
  CFD_TRY(paths, partial_paths(id, path));
  std::error_code ec;
  const auto have = fs::file_size(paths.part, ec);
  if (ec) {
    return std::uint64_t{0};
  }
  if (read_key(paths.key) != key || have > key.length) {
    remove_pair(paths.part, paths.key);
    return std::uint64_t{0};
  }
  return have;
}

Result<void> FileStore::remove_partial(const TransactionId& id, const RelativePath& path) {
  CFD_TRY(paths, partial_paths(id, path));
  std::error_code ec;
  fs::remove(paths.part, ec);
  if (ec) {
    return io_error("remove partial", path.str(), ec);
  }
  fs::remove(paths.key, ec);
  if (ec) {
    return io_error("remove partial", path.str(), ec);
  }
  return {};
}

Result<void> FileStore::remove_partials(const TransactionId& id) {
  std::error_code ec;
  fs::remove_all(partial_dir(id), ec);
  if (ec) {
    return io_error("remove partial files of", id.str(), ec);
  }
  return {};
}

Result<std::size_t> FileStore::sweep_partials(std::chrono::seconds max_idle) {
  CFD_TRY(ids, list_transactions());
  const auto cutoff = fs::file_time_type::clock::now() - max_idle;
  std::size_t removed = 0;
  for (const auto& id : ids) {
    std::error_code ec;
    std::vector<fs::path> stale;
    for (fs::directory_iterator it{partial_dir(id), ec}, end; !ec && it != end;
         it.increment(ec)) {
      if (it->path().extension() != kPartExt) {
        continue;
      }
      const auto mtime = it->last_write_time(ec);
      if (!ec && mtime < cutoff) {
        stale.push_back(it->path());
      }
    }
    // A missing partial/ is the usual case; other errors only skip this one.
    for (const auto& part : stale) {
      auto key = part;
      key.replace_extension(kKeyExt);
      remove_pair(part, key);
      ++removed;
    }
  }
  return removed;
}

Result<Download> FileStore::open_read(const TransactionId& id, const RelativePath& path) const {
  CFD_TRY(info, stat(id, path));
  CFD_TRY(file, open_file(path.under(files_dir(id)), "rb", path.str()));
  return Download{std::move(file), info.size};
}

Result<FileInfo> FileStore::stat(const TransactionId& id, const RelativePath& path) const {
  const auto p = path.under(files_dir(id));
  std::error_code ec;
  if (!fs::is_regular_file(p, ec)) {
    return fail(ErrCode::notfound, std::format("storage: no such file '{}'", path.str()));
  }
  const auto size = fs::file_size(p, ec);
  if (ec) {
    return io_error("stat", path.str(), ec);
  }
  return FileInfo{.path=path, .size=size};
}

Result<StoredFile> FileStore::hash_file(const TransactionId& id, const RelativePath& path) const {
  CFD_TRY(download, open_read(id, path));
  CFD_TRY(hasher, Sha256::create());
  std::vector<std::byte> buf(kChunkBytes);
  std::uint64_t size = 0;
  while (true) {
    CFD_TRY(n, download.read(buf));
    if (n == 0) {
      break;
    }
    CFD_TRYV(hasher.update(ByteSpan{buf.data(), n}));
    size += n;
  }
  CFD_TRY(digest, hasher.finish());
  return StoredFile{.path=path, .size=size, .sha256=digest};
}

Result<void> FileStore::remove_file(const TransactionId& id, const RelativePath& path) {
  const auto files = files_dir(id);
  const auto p = path.under(files);
  if (!is_regular(p)) {
    return fail(ErrCode::notfound, std::format("storage: no such file '{}'", path.str()));
  }
  std::error_code ec;
  fs::remove(p, ec);
  if (ec) {
    return io_error("remove", path.str(), ec);
  }
  // Drop folders emptied by the removal; stop at files/ itself. Best effort:
  // a leftover empty folder is harmless and list_files() ignores it.
  for (auto dir = p.parent_path(); dir != files && dir.native().size() > files.native().size();
       dir = dir.parent_path()) {
    if (!fs::is_empty(dir, ec) || ec) {
      break;
    }
    fs::remove(dir, ec);
    if (ec) {
      break;
    }
  }
  return {};
}

Result<std::vector<FileInfo>> FileStore::list_files(const TransactionId& id) const {
  const auto files = files_dir(id);
  if (!has_transaction(id)) {
    return fail(ErrCode::notfound, std::format("storage: no transaction {}", id.str()));
  }
  std::vector<FileInfo> out;
  std::error_code ec;
  for (fs::recursive_directory_iterator it{files, ec}, end; !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec)) {
      continue;
    }
    const auto size = it->file_size(ec);
    if (ec) {
      break;
    }
    CFD_TRY(rel, RelativePath::from_local(files, it->path()));
    out.push_back(FileInfo{.path=std::move(rel), .size=size});
  }
  if (ec) {
    return io_error("list files of", id.str(), ec);
  }
  std::ranges::sort(out, {}, &FileInfo::path);
  return out;
}

}  // namespace confide::storage

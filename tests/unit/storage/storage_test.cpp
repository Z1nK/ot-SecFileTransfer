#include <storage/storage.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

using confide::common::ErrCode;
using confide::common::RelativePath;
using confide::common::Sha256;
using confide::common::Sha256Digest;
using confide::common::TransactionId;
using confide::storage::Document;
using confide::storage::FileStore;
using confide::storage::UploadKey;

namespace fs = std::filesystem;

namespace {

RelativePath rel(std::string_view s) {
  return RelativePath::parse(s).value();
}

std::string read_all(confide::storage::Download& d) {
  std::string out;
  std::vector<std::byte> buf(7);  // small on purpose: exercises chunking
  while (true) {
    const auto n = d.read(buf).value();
    if (n == 0) {
      break;
    }
    out.append(reinterpret_cast<const char*>(buf.data()), n);  // NOLINT
  }
  return out;
}

std::size_t count_entries(const fs::path& dir) {
  if (!fs::exists(dir)) {
    return 0;
  }
  return static_cast<std::size_t>(std::distance(fs::directory_iterator{dir}, {}));
}

// The key of an upload whose whole content is `content`.
UploadKey key_of(std::string_view content) {
  return UploadKey{.sha256 = Sha256::of(content).value(), .length = content.size()};
}

class FileStoreTest : public ::testing::Test {
protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    dir_ = fs::temp_directory_path() / (std::string{"confide_storage_"} + info->name());
    fs::remove_all(dir_);
    store_.emplace(FileStore::open(dir_).value());
    ASSERT_TRUE(store_->create_transaction(id_));
  }

  void TearDown() override {
    store_.reset();
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  void put(std::string_view path, std::string_view content) {
    auto up = store_->begin_upload(id_, rel(path), key_of(content)).value();
    ASSERT_TRUE(up.write(content));
    ASSERT_TRUE(up.commit());
  }

  fs::path partial_dir() const { return dir_ / "transactions" / id_.str() / "partial"; }

  // Starts an upload of `whole` and stops after its first `sent` bytes, as
  // a broken connection does.
  void interrupt(std::string_view path, std::string_view whole, std::size_t sent) {
    auto up = store_->begin_upload(id_, rel(path), key_of(whole)).value();
    ASSERT_TRUE(up.write(whole.substr(0, sent)));
  }

  fs::path dir_;
  std::optional<FileStore> store_;
  TransactionId id_ = TransactionId::generate();
};

TEST_F(FileStoreTest, OpenCreatesLayoutAndClearsTmp) {
  EXPECT_TRUE(fs::is_directory(dir_ / "transactions"));
  std::ofstream(dir_ / "tmp" / "leftover.part") << "x";
  auto reopened = FileStore::open(dir_);
  ASSERT_TRUE(reopened);
  EXPECT_EQ(count_entries(dir_ / "tmp"), 0U);
  EXPECT_TRUE(reopened->has_transaction(id_));
}

TEST_F(FileStoreTest, UploadInChunksThenDownload) {
  auto up = store_->begin_upload(id_, rel("report/img/b.png"), key_of("hello world")).value();
  ASSERT_TRUE(up.write("hello "));
  ASSERT_TRUE(up.write("world"));
  EXPECT_EQ(up.size(), 11U);

  // Not visible until commit.
  EXPECT_EQ(store_->stat(id_, rel("report/img/b.png")).error().code, ErrCode::notfound);

  const auto stored = up.commit().value();
  EXPECT_EQ(stored.size, 11U);
  EXPECT_EQ(stored.sha256, Sha256::of("hello world").value());
  EXPECT_EQ(count_entries(partial_dir()), 0U);

  auto d = store_->open_read(id_, rel("report/img/b.png")).value();
  EXPECT_EQ(d.size(), 11U);
  EXPECT_EQ(read_all(d), "hello world");
}

TEST_F(FileStoreTest, ChecksumMismatchLeavesNothing) {
  // The key says "abd", the bytes are "abc".
  auto up = store_->begin_upload(id_, rel("a.txt"), key_of("abd")).value();
  ASSERT_TRUE(up.write("abc"));
  const auto r = up.commit();
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error().code, ErrCode::integrity);
  EXPECT_EQ(store_->stat(id_, rel("a.txt")).error().code, ErrCode::notfound);
  EXPECT_EQ(count_entries(partial_dir()), 0U);
  EXPECT_EQ(up.write("more").error().code, ErrCode::internal);
}

TEST_F(FileStoreTest, DroppedUploadKeepsBytesForResume) {
  interrupt("a.txt", "partial content", 7);
  EXPECT_EQ(count_entries(partial_dir()), 2U);  // .part and .key
  EXPECT_EQ(store_->stat(id_, rel("a.txt")).error().code, ErrCode::notfound);
  EXPECT_EQ(store_->partial_offset(id_, rel("a.txt"), key_of("partial content")).value(), 7U);
  EXPECT_EQ(store_->partial_offset(id_, rel("b.txt"), key_of("partial content")).value(), 0U);
}

TEST_F(FileStoreTest, ResumeContinuesAtOffset) {
  const std::string whole = "hello world";
  interrupt("dir/a.txt", whole, 6);

  auto up = store_->begin_upload(id_, rel("dir/a.txt"), key_of(whole), 6).value();
  EXPECT_EQ(up.size(), 6U);
  ASSERT_TRUE(up.write("world"));
  const auto stored = up.commit().value();
  EXPECT_EQ(stored.size, whole.size());
  EXPECT_EQ(stored.sha256, Sha256::of(whole).value());
  EXPECT_EQ(count_entries(partial_dir()), 0U);

  auto d = store_->open_read(id_, rel("dir/a.txt")).value();
  EXPECT_EQ(read_all(d), whole);
}

TEST_F(FileStoreTest, ResumeAfterServerRestart) {
  const std::string big(3 * confide::storage::kChunkBytes / 2, 'r');
  interrupt("big.bin", big, confide::storage::kChunkBytes + 5);
  store_.emplace(FileStore::open(dir_).value());  // tmp/ is wiped, partial/ stays

  const auto offset = store_->partial_offset(id_, rel("big.bin"), key_of(big)).value();
  ASSERT_EQ(offset, confide::storage::kChunkBytes + 5);
  auto up = store_->begin_upload(id_, rel("big.bin"), key_of(big), offset).value();
  ASSERT_TRUE(up.write(std::string_view{big}.substr(offset)));
  EXPECT_EQ(up.commit().value().sha256, Sha256::of(big).value());
}

TEST_F(FileStoreTest, ChangedContentStartsOver) {
  // Interrupted, then the file was edited on the client side: same path and
  // size, other SHA-256.
  interrupt("config.toml", "port = 8080\n", 5);
  const auto edited = key_of("port = 9090\n");
  EXPECT_EQ(store_->begin_upload(id_, rel("config.toml"), edited, 5).error().code,
            ErrCode::resume_conflict);
  EXPECT_EQ(store_->partial_offset(id_, rel("config.toml"), edited).value(), 0U);
  EXPECT_EQ(count_entries(partial_dir()), 0U);  // the old bytes are gone

  // Other size, same path: likewise.
  interrupt("config.toml", "port = 8080\n", 5);
  EXPECT_EQ(store_->partial_offset(id_, rel("config.toml"), key_of("port = 8080\n\n")).value(),
            0U);
}

TEST_F(FileStoreTest, WrongOffsetIsRefused) {
  interrupt("a.txt", "hello world", 6);
  EXPECT_EQ(store_->begin_upload(id_, rel("a.txt"), key_of("hello world"), 3).error().code,
            ErrCode::resume_conflict);
  EXPECT_EQ(store_->begin_upload(id_, rel("a.txt"), key_of("hello world"), 12).error().code,
            ErrCode::validation);
  EXPECT_EQ(store_->begin_upload(id_, rel("b.txt"), key_of("hello world"), 6).error().code,
            ErrCode::resume_conflict);
  // Still there for the right offset.
  EXPECT_EQ(store_->partial_offset(id_, rel("a.txt"), key_of("hello world")).value(), 6U);
}

TEST_F(FileStoreTest, OffsetZeroStartsOver) {
  interrupt("a.txt", "hello world", 6);
  auto up = store_->begin_upload(id_, rel("a.txt"), key_of("hello world"), 0).value();
  EXPECT_EQ(up.size(), 0U);
  ASSERT_TRUE(up.write("hello world"));
  EXPECT_EQ(up.commit().value().size, 11U);
}

TEST_F(FileStoreTest, MoreBytesThanDeclaredIsRefused) {
  auto up = store_->begin_upload(id_, rel("a.txt"), key_of("abc")).value();
  EXPECT_EQ(up.write("abcd").error().code, ErrCode::validation);
  EXPECT_EQ(count_entries(partial_dir()), 0U);
}

TEST_F(FileStoreTest, ShortCommitKeepsBytes) {
  auto up = store_->begin_upload(id_, rel("a.txt"), key_of("hello world")).value();
  ASSERT_TRUE(up.write("hello"));
  EXPECT_EQ(up.commit().error().code, ErrCode::validation);
  EXPECT_EQ(store_->partial_offset(id_, rel("a.txt"), key_of("hello world")).value(), 5U);
}

TEST_F(FileStoreTest, RemovePartials) {
  interrupt("a.txt", "hello world", 6);
  interrupt("b.txt", "hello world", 6);
  ASSERT_TRUE(store_->remove_partial(id_, rel("a.txt")));
  EXPECT_EQ(store_->partial_offset(id_, rel("a.txt"), key_of("hello world")).value(), 0U);
  EXPECT_EQ(store_->partial_offset(id_, rel("b.txt"), key_of("hello world")).value(), 6U);
  ASSERT_TRUE(store_->remove_partial(id_, rel("never.txt")));  // nothing there: fine

  ASSERT_TRUE(store_->remove_partials(id_));
  EXPECT_FALSE(fs::exists(partial_dir()));
  ASSERT_TRUE(store_->remove_partials(id_));
}

TEST_F(FileStoreTest, SweepRemovesIdlePartials) {
  interrupt("old.txt", "hello world", 6);
  interrupt("new.txt", "hello world", 6);
  // No byte for old.txt in the last two hours.
  const auto old_part = partial_dir() / (Sha256::of("old.txt").value().to_hex() + ".part");
  ASSERT_TRUE(fs::exists(old_part));
  fs::last_write_time(old_part, fs::file_time_type::clock::now() - std::chrono::hours{2});
  EXPECT_EQ(store_->sweep_partials(std::chrono::hours{1}).value(), 1U);
  EXPECT_EQ(store_->partial_offset(id_, rel("old.txt"), key_of("hello world")).value(), 0U);
  EXPECT_EQ(store_->partial_offset(id_, rel("new.txt"), key_of("hello world")).value(), 6U);
  EXPECT_EQ(count_entries(partial_dir()), 2U);  // new.txt's .part and .key
}

TEST_F(FileStoreTest, DownloadSeek) {
  put("a.txt", "hello world");
  auto d = store_->open_read(id_, rel("a.txt")).value();
  ASSERT_TRUE(d.seek(6));
  EXPECT_EQ(read_all(d), "world");
  EXPECT_EQ(d.seek(12).error().code, ErrCode::validation);
}

TEST_F(FileStoreTest, MovedUploadKeepsTempFile) {
  auto up = store_->begin_upload(id_, rel("a.txt"), key_of("xy")).value();
  ASSERT_TRUE(up.write("x"));
  auto moved = std::move(up);
  ASSERT_TRUE(moved.write("y"));
  EXPECT_EQ(moved.commit().value().size, 2U);
}

TEST_F(FileStoreTest, UploadReplacesExistingFile) {
  put("a.txt", "old");
  put("a.txt", "new!");
  EXPECT_EQ(store_->stat(id_, rel("a.txt")).value().size, 4U);
}

TEST_F(FileStoreTest, FileVersusDirectoryClashIsConflict) {
  put("a", "file");
  auto up = store_->begin_upload(id_, rel("a/b"), key_of("")).value();
  EXPECT_EQ(up.commit().error().code, ErrCode::conflict);

  put("d/e", "x");
  auto up2 = store_->begin_upload(id_, rel("d"), key_of("")).value();
  EXPECT_EQ(up2.commit().error().code, ErrCode::conflict);
}

TEST_F(FileStoreTest, UnknownTransaction) {
  const auto other = TransactionId::generate();
  EXPECT_FALSE(store_->has_transaction(other));
  EXPECT_EQ(store_->begin_upload(other, rel("a"), key_of("")).error().code, ErrCode::notfound);
  EXPECT_EQ(store_->open_read(other, rel("a")).error().code, ErrCode::notfound);
  EXPECT_EQ(store_->list_files(other).error().code, ErrCode::notfound);
  EXPECT_EQ(store_->remove_transaction(other).error().code, ErrCode::notfound);
  EXPECT_EQ(store_->read_document(other, Document::meta).error().code, ErrCode::notfound);
}

TEST_F(FileStoreTest, CreateTwiceIsConflict) {
  EXPECT_EQ(store_->create_transaction(id_).error().code, ErrCode::conflict);
}

TEST_F(FileStoreTest, ListFilesSorted) {
  put("z.txt", "1");
  put("report/b.csv", "22");
  put("report/a.csv", "333");
  const auto files = store_->list_files(id_).value();
  ASSERT_EQ(files.size(), 3U);
  EXPECT_EQ(files[0].path.str(), "report/a.csv");
  EXPECT_EQ(files[0].size, 3U);
  EXPECT_EQ(files[1].path.str(), "report/b.csv");
  EXPECT_EQ(files[2].path.str(), "z.txt");
}

TEST_F(FileStoreTest, HashFileMatchesUpload) {
  const std::string big(3 * confide::storage::kChunkBytes / 2, 'q');
  auto up = store_->begin_upload(id_, rel("big.bin"), key_of(big)).value();
  ASSERT_TRUE(up.write(big));
  const auto stored = up.commit().value();
  const auto hashed = store_->hash_file(id_, rel("big.bin")).value();
  EXPECT_EQ(hashed.size, big.size());
  EXPECT_EQ(hashed.sha256, stored.sha256);
}

TEST_F(FileStoreTest, RemoveFilePrunesEmptyFolders) {
  put("a/b/c.txt", "x");
  put("a/keep.txt", "y");
  ASSERT_TRUE(store_->remove_file(id_, rel("a/b/c.txt")));
  const auto files_dir = dir_ / "transactions" / id_.str() / "files";
  EXPECT_FALSE(fs::exists(files_dir / "a" / "b"));
  EXPECT_TRUE(fs::exists(files_dir / "a" / "keep.txt"));

  ASSERT_TRUE(store_->remove_file(id_, rel("a/keep.txt")));
  EXPECT_FALSE(fs::exists(files_dir / "a"));
  EXPECT_TRUE(fs::is_directory(files_dir));

  EXPECT_EQ(store_->remove_file(id_, rel("a/keep.txt")).error().code, ErrCode::notfound);
}

TEST_F(FileStoreTest, Documents) {
  ASSERT_TRUE(store_->write_document(id_, Document::meta, R"({"state":"open"})"));
  ASSERT_TRUE(store_->write_document(id_, Document::meta, R"({"state":"committed"})"));
  EXPECT_EQ(store_->read_document(id_, Document::meta).value(), R"({"state":"committed"})");
  EXPECT_EQ(store_->read_document(id_, Document::manifest).error().code, ErrCode::notfound);
  EXPECT_TRUE(store_->list_files(id_).value().empty());  // documents aren't payload
}

TEST_F(FileStoreTest, ListAndRemoveTransactions) {
  const auto second = TransactionId::generate();
  ASSERT_TRUE(store_->create_transaction(second));
  fs::create_directory(dir_ / "transactions" / "not-an-id");

  auto ids = store_->list_transactions().value();
  ASSERT_EQ(ids.size(), 2U);

  put("a.txt", "x");
  ASSERT_TRUE(store_->remove_transaction(id_));
  EXPECT_FALSE(store_->has_transaction(id_));
  ids = store_->list_transactions().value();
  ASSERT_EQ(ids.size(), 1U);
  EXPECT_EQ(ids[0], second);
}

}  // namespace

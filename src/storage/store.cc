#include "storage/store.h"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <sqlite3.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <cmath>
#include <map>
#include <limits>
#include <set>
#include <utility>

namespace rbc {
namespace {
[[noreturn]] void DatabaseError(sqlite3* db) {
  throw Error(sqlite3_errcode(db) == SQLITE_FULL ? ErrorCode::capacity : ErrorCode::io, sqlite3_errmsg(db));
}
[[noreturn]] void Io(std::string_view operation) {
  const int error = errno;
  const auto code = error == ENOSPC || error == EDQUOT ? ErrorCode::capacity : ErrorCode::io;
  throw Error(code, std::string(operation) + ": " + std::strerror(error));
}
void Sql(sqlite3* db, const char* query) {
  if (sqlite3_exec(db, query, nullptr, nullptr, nullptr) != SQLITE_OK)
    DatabaseError(db);
}
class Statement {
 public:
  Statement(sqlite3* db, const char* query) : db_(db) {
    if (sqlite3_prepare_v2(db, query, -1, &stmt_, nullptr) != SQLITE_OK)
      throw Error(ErrorCode::io, sqlite3_errmsg(db));
  }
  ~Statement() { sqlite3_finalize(stmt_); }
  void Text(int index, std::string_view value) {
    if (sqlite3_bind_text(stmt_, index, value.data(), static_cast<int>(value.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK)
      throw Error(ErrorCode::io, sqlite3_errmsg(db_));
  }
  void Bytes(int index, std::string_view value) {
    const int result = value.empty() ? sqlite3_bind_zeroblob(stmt_, index, 0)
                                    : sqlite3_bind_blob64(stmt_, index, value.data(), value.size(), SQLITE_TRANSIENT);
    if (result != SQLITE_OK)
      throw Error(ErrorCode::io, sqlite3_errmsg(db_));
  }
  void Integer(int index, std::int64_t value) {
    if (sqlite3_bind_int64(stmt_, index, value) != SQLITE_OK)
      throw Error(ErrorCode::io, sqlite3_errmsg(db_));
  }
  void Real(int index, double value) {
    if (sqlite3_bind_double(stmt_, index, value) != SQLITE_OK)
      throw Error(ErrorCode::io, sqlite3_errmsg(db_));
  }
  double RealColumn(int index) { return sqlite3_column_double(stmt_, index); }
  std::int64_t IntegerColumn(int index) { return sqlite3_column_int64(stmt_, index); }
  bool Step() {
    const auto result = sqlite3_step(stmt_);
    if (result != SQLITE_ROW && result != SQLITE_DONE)
      DatabaseError(db_);
    return result == SQLITE_ROW;
  }
  std::string Column(int index) {
    const auto* data = static_cast<const char*>(sqlite3_column_blob(stmt_, index));
    return data ? std::string(data, static_cast<std::size_t>(sqlite3_column_bytes(stmt_, index)))
                : std::string();
  }
 private:
  sqlite3* db_;
  sqlite3_stmt* stmt_ = nullptr;
};
class Transaction {
 public:
  explicit Transaction(sqlite3* db) : db_(db) { Sql(db_, "BEGIN IMMEDIATE"); }
  ~Transaction() { if (!committed_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
  void Commit() { Sql(db_, "COMMIT"); committed_ = true; }
 private:
  sqlite3* db_;
  bool committed_ = false;
};
std::string Hex(const unsigned char* data, std::size_t size) {
  constexpr char chars[] = "0123456789abcdef";
  std::string text(size * 2, '0');
  for (std::size_t i = 0; i < size; ++i) {
    text[i * 2] = chars[data[i] >> 4];
    text[i * 2 + 1] = chars[data[i] & 15];
  }
  return text;
}
void SyncDirectory(const std::filesystem::path& directory) {
  const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) Io("open directory");
  const int result = ::fsync(fd);
  const int saved = errno;
  ::close(fd);
  if (result != 0) { errno = saved; Io("sync directory"); }
}
void EnsureDirectory(const std::filesystem::path& directory) {
  if (directory.empty() || std::filesystem::is_directory(directory)) return;
  const auto parent = directory.parent_path();
  EnsureDirectory(parent);
  if (std::filesystem::create_directory(directory)) {
    SyncDirectory(directory);
    SyncDirectory(parent.empty() ? std::filesystem::path(".") : parent);
  }
}
Digest FromKey(const std::string& key) {
  const auto separator = key.find('-');
  if (separator != 64) throw Error(ErrorCode::io, "invalid digest in database");
  Digest digest{key.substr(0, separator), std::stoll(key.substr(separator + 1))};
  digest.Validate();
  return digest;
}
}  // namespace

void Digest::Validate() const {
  if (size < 0 || hash.size() != 64 || !std::all_of(hash.begin(), hash.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      })) throw Error(ErrorCode::invalid, "expected a lowercase SHA-256 hash and nonnegative size");
}
std::string Digest::Key() const { Validate(); return hash + "-" + std::to_string(size); }
Digest Hash(std::string_view bytes) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> hash{};
  unsigned int size = 0;
  if (EVP_Digest(bytes.data(), bytes.size(), hash.data(), &size, EVP_sha256(), nullptr) != 1)
    throw Error(ErrorCode::io, "SHA-256 failed");
  return {Hex(hash.data(), size), static_cast<std::int64_t>(bytes.size())};
}

Upload::Upload(Store& store, Digest digest, std::filesystem::path path, int fd)
    : store_(store), digest_(std::move(digest)), path_(std::move(path)), fd_(fd),
      hash_(EVP_MD_CTX_new()) {
  if (!hash_ || EVP_DigestInit_ex(hash_, EVP_sha256(), nullptr) != 1) {
    EVP_MD_CTX_free(hash_);
    hash_ = nullptr;
    throw Error(ErrorCode::io, "cannot initialize SHA-256");
  }
}
Upload::~Upload() {
  if (fd_ >= 0) ::close(fd_);
  EVP_MD_CTX_free(hash_);
  std::error_code ignored;
  std::filesystem::remove(path_, ignored);
  // If cleanup fails, keep the reservation charged until restart reconciliation.
  if (reserved_ && !ignored) store_.Release(static_cast<std::uint64_t>(digest_.size));
}
void Upload::Append(std::int64_t offset, std::string_view bytes) {
  if (!reserved_) throw Error(ErrorCode::conflict, "upload is already finalized");
  if (offset != offset_) throw Error(ErrorCode::range, "write offset does not match accepted bytes");
  if (bytes.size() > static_cast<std::uint64_t>(digest_.size - offset_))
    throw Error(ErrorCode::invalid, "upload exceeds declared size");
  std::size_t written = 0;
  while (written < bytes.size()) {
    const auto n = ::write(fd_, bytes.data() + written, bytes.size() - written);
    if (n < 0) { if (errno == EINTR) continue; Io("write upload"); }
    if (n == 0) throw Error(ErrorCode::io, "write made no progress");
    if (EVP_DigestUpdate(hash_, bytes.data() + written, static_cast<std::size_t>(n)) != 1)
      throw Error(ErrorCode::io, "SHA-256 update failed");
    written += static_cast<std::size_t>(n);
    offset_ += n;
  }
}
void Upload::Finish() {
  if (!reserved_) throw Error(ErrorCode::conflict, "upload is already finalized");
  if (offset_ != digest_.size) throw Error(ErrorCode::invalid, "upload is incomplete");
  // Copy the hashing context so validation does not consume resumable state.
  auto* copy = EVP_MD_CTX_new();
  std::array<unsigned char, EVP_MAX_MD_SIZE> actual{};
  unsigned int size = 0;
  const bool ok = copy && EVP_MD_CTX_copy_ex(copy, hash_) == 1 &&
                  EVP_DigestFinal_ex(copy, actual.data(), &size) == 1;
  EVP_MD_CTX_free(copy);
  if (!ok) throw Error(ErrorCode::io, "SHA-256 finalization failed");
  if (Hex(actual.data(), size) != digest_.hash)
    throw Error(ErrorCode::invalid, "upload SHA-256 mismatch");
  if (::fsync(fd_) != 0) Io("sync upload");
  if (store_.options_.publication_observer)
    store_.options_.publication_observer(PublicationPoint::file_synced, digest_);
  store_.Publish(*this);
}

Reader::~Reader() {
  if (fd_ >= 0) ::close(fd_);
  if (owner_) owner_->ReleaseReader(key_);
}
Reader::Reader(Reader&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), owner_(std::exchange(other.owner_, nullptr)),
      key_(std::move(other.key_)) {}
std::string Reader::Read(std::size_t limit) {
  std::string bytes(limit, '\0');
  ssize_t count;
  do { count = ::read(fd_, bytes.data(), limit); } while (count < 0 && errno == EINTR);
  if (count < 0) Io("read blob");
  bytes.resize(static_cast<std::size_t>(count));
  return bytes;
}
void Reader::Seek(std::int64_t offset) {
  if (offset < 0) throw Error(ErrorCode::invalid, "negative read offset");
  if (::lseek(fd_, offset, SEEK_SET) < 0) Io("seek blob");
}

Store::Store(StoreOptions options) : options_(std::move(options)) {
  if (options_.root.empty()) throw Error(ErrorCode::invalid, "cache root must not be empty");
  if (options_.read_grace.count() < 0 || options_.upload_protection.count() < 0)
    throw Error(ErrorCode::invalid, "protection durations must be nonnegative");
  EnsureDirectory(options_.root);
  lock_fd_ = ::open((options_.root / "cache.lock").c_str(),
                    O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (lock_fd_ < 0) Io("open cache lock");
  if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
    ::close(lock_fd_); lock_fd_ = -1;
    throw Error(ErrorCode::conflict, "another process owns this cache directory");
  }
  try {
    EnsureDirectory(options_.root / "blobs/default/sha256");
    EnsureDirectory(options_.root / "staging");
    if (sqlite3_open((options_.root / "index.sqlite").c_str(), &db_) != SQLITE_OK)
      throw Error(ErrorCode::io, "cannot open SQLite index");
    Sql(db_, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON;");
    Sql(db_, "CREATE TABLE IF NOT EXISTS blobs (digest TEXT PRIMARY KEY);"
             "CREATE TABLE IF NOT EXISTS action_results (digest TEXT PRIMARY KEY, result BLOB NOT NULL);"
             "CREATE TABLE IF NOT EXISTS action_blobs (action TEXT NOT NULL REFERENCES action_results(digest)"
             " ON DELETE CASCADE, blob TEXT NOT NULL REFERENCES blobs(digest), PRIMARY KEY(action,blob));"
             "CREATE INDEX IF NOT EXISTS action_blobs_reverse ON action_blobs(blob);");
    std::int64_t version = 0;
    {
      Statement query(db_, "PRAGMA user_version");
      if (query.Step()) version = query.IntegerColumn(0);
    }
    if (version > 4) throw Error(ErrorCode::io, "unsupported future database schema");
    if (version == 0) {
      Transaction migration(db_);
      Sql(db_, "ALTER TABLE blobs ADD COLUMN state TEXT NOT NULL DEFAULT 'available';"
               "ALTER TABLE blobs ADD COLUMN protected_until INTEGER NOT NULL DEFAULT 0;"
               "ALTER TABLE blobs ADD COLUMN grace_until INTEGER NOT NULL DEFAULT 0;"
               "ALTER TABLE action_results ADD COLUMN last_access INTEGER NOT NULL DEFAULT 0;"
               "ALTER TABLE action_results ADD COLUMN grace_until INTEGER NOT NULL DEFAULT 0;"
               "CREATE INDEX action_lru ON action_results(grace_until,last_access);"
               "PRAGMA user_version=1;");
      migration.Commit();
    }
    if (version < 2) {
      Transaction migration(db_);
      Sql(db_, "ALTER TABLE action_results ADD COLUMN execution_seconds REAL;"
               "ALTER TABLE action_results ADD COLUMN reuse_score REAL NOT NULL DEFAULT 0;"
               "ALTER TABLE action_results ADD COLUMN reuse_at INTEGER NOT NULL DEFAULT 0;"
               "CREATE TABLE observations (id TEXT PRIMARY KEY, action TEXT NOT NULL"
               " REFERENCES action_results(digest) ON DELETE CASCADE);"
               "PRAGMA user_version=2;");
      migration.Commit();
    }
    if (version < 3) {
      Transaction migration(db_);
      Sql(db_, "ALTER TABLE blobs ADD COLUMN last_access INTEGER NOT NULL DEFAULT 0;"
               "CREATE INDEX blob_lru ON blobs(last_access,digest); PRAGMA user_version=3;");
      migration.Commit();
    }
    if (version < 4) {
      Transaction migration(db_);
      Sql(db_, "ALTER TABLE blobs ADD COLUMN prefetch_run TEXT NOT NULL DEFAULT '';"
               "CREATE TABLE traces (key TEXT PRIMARY KEY, trace BLOB NOT NULL, touched INTEGER NOT NULL);"
               "PRAGMA user_version=4;");
      migration.Commit();
    }
    // Reserve 64 MiB of the 1 GiB metadata allowance for a checkpointed WAL.
    // 4096-byte SQLite pages are the default on this reference platform.
    Sql(db_, "PRAGMA wal_autocheckpoint=128; PRAGMA journal_size_limit=67108864;");
    {
      Statement page(db_, "PRAGMA page_size"); page.Step();
      const auto limit = (1024LL * 1024 * 1024 - 64LL * 1024 * 1024) / page.IntegerColumn(0);
      const auto pragma = "PRAGMA max_page_count=" + std::to_string(limit);
      Sql(db_, pragma.c_str());
    }
    Sql(db_, "CREATE INDEX IF NOT EXISTS action_lru_order ON action_results(last_access,digest);"
             "CREATE INDEX IF NOT EXISTS blob_reclamation ON blobs(state,protected_until,grace_until);");
    Recover();
    if (used_ > options_.budget_bytes && options_.eviction_enabled) EvictLocked(0);
    if (used_ > options_.budget_bytes)
      throw Error(ErrorCode::capacity, "existing cache cannot fit the configured payload budget");
    // Clients may omit uploading empty outputs; the standard empty blob is always available.
    Put(Hash(""), "");
  } catch (...) {
    if (db_) sqlite3_close(db_);
    ::close(lock_fd_);
    throw;
  }
}
Store::~Store() {
  sqlite3_close(db_);
  ::close(lock_fd_);
}
std::filesystem::path Store::BlobPath(const Digest& digest) const {
  return options_.root / "blobs/default/sha256" / digest.hash.substr(0, 2) / digest.Key();
}
void Store::Recover() {
  // Recovery owns the directory exclusively and finishes before serving requests.
  FinishDeletionsLocked(true);
  for (const auto& entry : std::filesystem::directory_iterator(options_.root / "staging"))
    if (!entry.is_directory()) std::filesystem::remove(entry.path());
  std::set<std::filesystem::path> indexed;
  std::vector<std::string> missing;
  {
    Statement query(db_, "SELECT digest FROM blobs");
    while (query.Step()) {
      const auto key = query.Column(0);
      const auto digest = FromKey(key);
      const auto path = BlobPath(digest);
      struct stat info{};
      if (::lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size == digest.size) {
        indexed.insert(path);
        used_ += static_cast<std::uint64_t>(digest.size);
      } else {
        missing.push_back(key);
      }
    }
  }
  Transaction transaction(db_);
  for (const auto& key : missing) {
    Statement invalidate(db_, "DELETE FROM action_results WHERE digest IN"
                              " (SELECT action FROM action_blobs WHERE blob=?)");
    invalidate.Text(1, key); invalidate.Step();
    Statement remove(db_, "DELETE FROM blobs WHERE digest=?");
    remove.Text(1, key); remove.Step();
  }
  transaction.Commit();
  Sql(db_, "UPDATE blobs SET grace_until=0, protected_until=0;"
           "UPDATE action_results SET grace_until=0;");
  for (const auto& entry : std::filesystem::recursive_directory_iterator(options_.root / "blobs")) {
    if (!entry.is_directory() && !indexed.contains(entry.path()))
      std::filesystem::remove(entry.path());
  }
}
std::unique_ptr<Upload> Store::Begin(const Digest& digest) {
  digest.Validate();
  std::lock_guard lock(mutex_);
  const auto size = static_cast<std::uint64_t>(digest.size);
  FinishDeletionsLocked();
  const auto fits = [&] {
    return used_ <= options_.budget_bytes && reserved_ <= options_.budget_bytes - used_ &&
           size <= options_.budget_bytes - used_ - reserved_;
  };
  if (size > options_.budget_bytes) throw Error(ErrorCode::capacity, "blob exceeds payload budget");
  const auto staging_limit = options_.budget_bytes / 5;
  // One full-size upload may exceed the staging share, but cannot overlap another.
  if (reserved_ != 0 && (size > staging_limit || reserved_ > staging_limit - size))
    throw Error(ErrorCode::capacity, "concurrent staging exceeds 20 percent of payload budget");
  if (!fits() && options_.eviction_enabled) EvictLocked(size);
  if (!fits())
    throw Error(ErrorCode::capacity, "payload budget exhausted");
  const auto available = std::filesystem::space(options_.root).available;
  if (reserved_ > available || size > available - reserved_ ||
      options_.free_space_floor_bytes > available - reserved_ - size)
    throw Error(ErrorCode::capacity, "physical disk free-space floor reached");
  std::array<unsigned char, 16> random{};
  if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1)
    throw Error(ErrorCode::io, "cannot generate upload ID");
  const auto path = options_.root / "staging" / Hex(random.data(), random.size());
  const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) Io("create upload");
  try {
    auto upload = std::unique_ptr<Upload>(new Upload(*this, digest, path, fd));
    reserved_ += size;
    return upload;
  } catch (...) { ::close(fd); std::filesystem::remove(path); throw; }
}
void Store::Release(std::uint64_t bytes) noexcept {
  std::lock_guard lock(mutex_);
  reserved_ -= bytes;
}
void Store::Publish(Upload& upload) {
  std::lock_guard lock(mutex_);
  FinishDeletionsLocked();
  if (!ContainsLocked(upload.digest_)) {
    bool already_indexed = false;
    {
      Statement existing(db_, "SELECT 1 FROM blobs WHERE digest=?");
      existing.Text(1, upload.digest_.Key()); already_indexed = existing.Step();
    }
    const auto path = BlobPath(upload.digest_);
    const bool new_directory = std::filesystem::create_directory(path.parent_path());
    if (new_directory) SyncDirectory(path.parent_path().parent_path());
    std::filesystem::rename(upload.path_, path);
    SyncDirectory(path.parent_path());
    if (options_.publication_observer)
      options_.publication_observer(PublicationPoint::file_renamed, upload.digest_);
    Statement insert(db_, "INSERT INTO blobs(digest,protected_until,last_access) VALUES(?,?,?)"
                          " ON CONFLICT(digest) DO UPDATE SET state='available',"
                          " protected_until=excluded.protected_until");
    insert.Text(1, upload.digest_.Key());
    insert.Integer(2, Now() + options_.upload_protection.count());
    insert.Integer(3, Now());
    try { insert.Step(); }
    catch (...) { std::filesystem::remove(path); throw; }
    if (options_.publication_observer)
      options_.publication_observer(PublicationPoint::metadata_committed, upload.digest_);
    if (!already_indexed) used_ += static_cast<std::uint64_t>(upload.digest_.size);
  } else {
    Statement protect(db_, "UPDATE blobs SET protected_until=MAX(protected_until,?) WHERE digest=?");
    protect.Integer(1, Now() + options_.upload_protection.count());
    protect.Text(2, upload.digest_.Key()); protect.Step();
    // Remove the duplicate's physical staging bytes before releasing its reservation.
    ::close(upload.fd_);
    upload.fd_ = -1;
    std::filesystem::remove(upload.path_);
  }
  reserved_ -= static_cast<std::uint64_t>(upload.digest_.size);
  upload.reserved_ = false;
}
void Store::Put(const Digest& digest, std::string_view bytes) {
  digest.Validate();
  if (Hash(bytes) != digest) throw Error(ErrorCode::invalid, "upload SHA-256 or size mismatch");
  if (ProtectUpload(digest)) return;
  auto upload = Begin(digest);
  upload->Append(0, bytes);
  upload->Finish();
}
bool Store::ContainsLocked(const Digest& digest) {
  Statement query(db_, "SELECT 1 FROM blobs WHERE digest=? AND state='available'");
  query.Text(1, digest.Key());
  if (!query.Step()) return false;
  struct stat info{};
  return ::lstat(BlobPath(digest).c_str(), &info) == 0 &&
         S_ISREG(info.st_mode) && info.st_size == digest.size;
}
bool Store::Contains(const Digest& digest) {
  std::lock_guard lock(mutex_);
  return ContainsLocked(digest);
}
bool Store::ProtectUpload(const Digest& digest) {
  std::lock_guard lock(mutex_);
  if (!ContainsLocked(digest)) return false;
  Statement protect(db_, "UPDATE blobs SET protected_until=MAX(protected_until,?) WHERE digest=?");
  protect.Integer(1, Now() + options_.upload_protection.count()); protect.Text(2, digest.Key()); protect.Step();
  return true;
}
Reader Store::Open(const Digest& digest) {
  std::lock_guard lock(mutex_);
  if (!ContainsLocked(digest)) throw Error(ErrorCode::missing, "blob not found");
  Statement touch(db_, "UPDATE blobs SET last_access=? WHERE digest=?");
  touch.Integer(1, Now()); touch.Text(2, digest.Key()); touch.Step();
  auto key = digest.Key();
  const int fd = ::open(BlobPath(digest).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) Io("open blob");
  try { ++readers_[key]; }
  catch (...) { ::close(fd); throw; }
  return Reader(fd, this, std::move(key));
}
std::string Store::Read(const Digest& digest, std::size_t max_bytes) {
  digest.Validate();
  if (static_cast<std::uint64_t>(digest.size) > max_bytes)
    throw Error(ErrorCode::capacity, "blob exceeds buffered-read limit");
  auto reader = Open(digest);
  std::string result;
  while (result.size() < static_cast<std::uint64_t>(digest.size)) {
    auto chunk = reader.Read(std::min<std::size_t>(256 * 1024,
                          static_cast<std::size_t>(digest.size) - result.size()));
    if (chunk.empty()) throw Error(ErrorCode::io, "unexpected end of blob");
    result += chunk;
  }
  return result;
}
void Store::PutAction(const Digest& action, std::string_view serialized,
                      const std::vector<Digest>& dependencies) {
  action.Validate();
  if (serialized.size() > 4 * 1024 * 1024)
    throw Error(ErrorCode::capacity, "action result exceeds 4 MiB");
  std::lock_guard lock(mutex_);
  for (const auto& blob : dependencies)
    if (!ContainsLocked(blob)) throw Error(ErrorCode::missing, "action dependency is absent");
  Transaction transaction(db_);
  {
    Statement count(db_, "SELECT (SELECT COUNT(*) FROM action_results),"
                         "(SELECT COUNT(*) FROM action_results WHERE digest=?),"
                         "(SELECT COUNT(*) FROM action_blobs),"
                         "(SELECT COUNT(*) FROM action_blobs WHERE action=?)");
    count.Text(1, action.Key()); count.Text(2, action.Key()); count.Step();
    std::set<std::string> unique;
    for (const auto& digest : dependencies) unique.insert(digest.Key());
    if ((count.IntegerColumn(1) == 0 && static_cast<std::uint64_t>(count.IntegerColumn(0)) >= options_.max_actions) ||
        static_cast<std::uint64_t>(count.IntegerColumn(2) - count.IntegerColumn(3)) + unique.size() > options_.max_dependencies)
      throw Error(ErrorCode::capacity, "action metadata quota exhausted");
  }
  Statement insert(db_, "INSERT INTO action_results(digest,result,last_access) VALUES(?,?,?)"
                        " ON CONFLICT(digest) DO UPDATE SET result=excluded.result,last_access=excluded.last_access");
  insert.Text(1, action.Key()); insert.Bytes(2, serialized); insert.Integer(3, Now()); insert.Step();
  Statement remove(db_, "DELETE FROM action_blobs WHERE action=?");
  remove.Text(1, action.Key()); remove.Step();
  for (const auto& dependency : dependencies) {
    Statement link(db_, "INSERT OR IGNORE INTO action_blobs(action,blob) VALUES(?,?)");
    link.Text(1, action.Key()); link.Text(2, dependency.Key()); link.Step();
    Statement admit(db_, "UPDATE blobs SET protected_until=0 WHERE digest=?");
    admit.Text(1, dependency.Key()); admit.Step();
  }
  transaction.Commit();
}
std::optional<std::string> Store::GetAction(const Digest& action) {
  std::lock_guard lock(mutex_);
  std::string result;
  double reuse = 0;
  {
    Statement query(db_, "SELECT result,reuse_score,reuse_at FROM action_results WHERE digest=?");
    query.Text(1, action.Key());
    if (!query.Step()) return std::nullopt;
    result = query.Column(0);
    reuse = query.RealColumn(1) * std::exp2(-static_cast<double>(
        std::max<std::int64_t>(0, Now() - query.IntegerColumn(2))) / 86400000.0) + 1;
    Statement dependencies(db_, "SELECT blob FROM action_blobs WHERE action=?");
    dependencies.Text(1, action.Key());
    while (dependencies.Step()) if (!ContainsLocked(FromKey(dependencies.Column(0)))) return std::nullopt;
  }
  // Finalize read statements before the write, so they do not obstruct WAL checkpoints.
  Transaction transaction(db_);
  const auto now = Now();
  const auto deadline = now + options_.read_grace.count();
  Statement touch(db_, "UPDATE action_results SET last_access=?,grace_until=MAX(grace_until,?),"
                       "reuse_score=?,reuse_at=? WHERE digest=?");
  touch.Integer(1, now); touch.Integer(2, deadline); touch.Real(3, reuse);
  touch.Integer(4, now); touch.Text(5, action.Key()); touch.Step();
  Statement protect(db_, "UPDATE blobs SET grace_until=MAX(grace_until,?) WHERE digest IN"
                         " (SELECT blob FROM action_blobs WHERE action=?)");
  protect.Integer(1, deadline); protect.Text(2, action.Key()); protect.Step();
  transaction.Commit();
  return result;
}
bool Store::Observe(const Digest& action, std::string_view id, double seconds) {
  action.Validate();
  if (id.empty() || id.size() > 256 || !std::isfinite(seconds) || seconds < 0 || seconds > 86400)
    throw Error(ErrorCode::invalid, "invalid observation ID or execution duration (0..86400 seconds)");
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  Statement query(db_, "SELECT 1 FROM action_results WHERE digest=?");
  query.Text(1, action.Key());
  if (!query.Step()) throw Error(ErrorCode::missing, "observation action is not cached");
  Statement insert(db_, "INSERT OR IGNORE INTO observations(id,action) VALUES(?,?)");
  insert.Text(1, id); insert.Text(2, action.Key()); insert.Step();
  const bool added = sqlite3_changes(db_) != 0;
  if (added) {
    Statement update(db_, "UPDATE action_results SET execution_seconds=CASE WHEN execution_seconds IS NULL"
                          " THEN ? ELSE 0.8*execution_seconds+0.2*? END WHERE digest=?");
    update.Real(1, seconds); update.Real(2, seconds); update.Text(3, action.Key()); update.Step();
  }
  transaction.Commit();
  return added;
}
std::uint64_t Store::used_bytes() const { std::lock_guard lock(mutex_); return used_; }
std::uint64_t Store::reserved_bytes() const { std::lock_guard lock(mutex_); return reserved_; }
std::uint64_t Store::evicted_actions() const { std::lock_guard lock(mutex_); return evicted_actions_; }
PolicyStats Store::policy_stats() const { std::lock_guard lock(mutex_); return policy_stats_; }
std::int64_t Store::Now() const {
  if (options_.clock_ms) return options_.clock_ms();
  return std::chrono::duration_cast<std::chrono::milliseconds>(
           std::chrono::system_clock::now().time_since_epoch()).count();
}
void Store::ReleaseReader(const std::string& key) noexcept {
  std::lock_guard lock(mutex_);
  const auto it = readers_.find(key);
  if (it != readers_.end() && --it->second == 0) readers_.erase(it);
}
void Store::MarkUnreferencedLocked(std::uint64_t bytes_needed) {
  std::vector<std::string> candidates;
  std::uint64_t reclaimable = 0;
  {
    Statement query(db_, "SELECT digest FROM blobs WHERE state='available' AND protected_until<=?"
                         " AND grace_until<=? AND NOT EXISTS"
                         " (SELECT 1 FROM action_blobs WHERE blob=blobs.digest)"
                         " ORDER BY (prefetch_run=''),last_access,digest");
    query.Integer(1, Now()); query.Integer(2, Now());
    while (query.Step()) {
      const auto key = query.Column(0);
      const auto size = static_cast<std::uint64_t>(FromKey(key).size);
      if (!readers_.contains(key) && size > 0) {
        candidates.push_back(key);
        if (size >= bytes_needed - reclaimable) break;
        reclaimable += size;
      }
    }
  }
  if (candidates.empty()) return;
  Transaction transaction(db_);
  for (const auto& key : candidates) {
    Statement mark(db_, "UPDATE blobs SET state='deleting' WHERE digest=?");
    mark.Text(1, key); mark.Step();
  }
  transaction.Commit();
  if (options_.deletion_observer)
    for (const auto& key : candidates) options_.deletion_observer(DeletionPoint::marked, FromKey(key));
}
void Store::FinishDeletionsLocked(bool recovering) {
  std::vector<Digest> pending;
  {
    Statement query(db_, "SELECT digest FROM blobs WHERE state='deleting'");
    while (query.Step()) pending.push_back(FromKey(query.Column(0)));
  }
  for (const auto& digest : pending) {
    std::filesystem::remove(BlobPath(digest));
    if (std::filesystem::is_directory(BlobPath(digest).parent_path()))
      SyncDirectory(BlobPath(digest).parent_path());
    if (options_.deletion_observer) options_.deletion_observer(DeletionPoint::unlinked, digest);
    if (!recovering) {
      Statement query(db_, "SELECT 1 FROM blobs WHERE digest=? AND prefetch_run<>''");
      query.Text(1, digest.Key());
      if (query.Step()) prefetched_evicted_ += static_cast<std::uint64_t>(digest.size);
    }
    Statement remove(db_, "DELETE FROM blobs WHERE digest=?");
    remove.Text(1, digest.Key()); remove.Step();
    if (!recovering) used_ -= static_cast<std::uint64_t>(digest.size);
  }
}
void Store::EvictLocked(std::uint64_t incoming) {
  if (reserved_ > options_.budget_bytes || incoming > options_.budget_bytes - reserved_) return;
  const auto target = options_.budget_bytes - reserved_ - incoming;
  while (used_ > target) {
    MarkUnreferencedLocked(used_ - target);
    FinishDeletionsLocked();
    if (used_ <= target) return;
    std::vector<std::string> victims;
    if (options_.cost_aware) {
      const auto started = std::chrono::steady_clock::now();
      victims = CostVictimsLocked();
      ++policy_stats_.evaluations;
      if (victims.empty()) ++policy_stats_.fallbacks;
      policy_stats_.nanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - started).count());
    }
    if (victims.empty()) {
      Statement query(db_, "SELECT digest FROM action_results WHERE grace_until<=?"
                           " ORDER BY last_access,digest LIMIT 1");
      query.Integer(1, Now());
      if (query.Step()) victims.push_back(query.Column(0));
    }
    if (victims.empty()) return;
    Transaction transaction(db_);
    for (const auto& victim : victims) {
      Statement remove(db_, "DELETE FROM action_results WHERE digest=?");
      remove.Text(1, victim); remove.Step();
    }
    transaction.Commit();
    evicted_actions_ += victims.size();
    // The action and its reference rows disappeared together. Marking the
    // resulting orphans is a separate durable step; either crash state is safe.
  }
}

std::vector<std::string> Store::CostVictimsLocked() {
  struct Candidate { std::string key; double value; bool known; std::vector<std::string> blobs; };
  struct Blob { std::uint64_t size; std::int64_t owners; bool eligible; };
  std::vector<Candidate> candidates;
  std::map<std::string, Blob> blobs;
  const auto now = Now();
  {
    Statement query(db_, "SELECT digest,execution_seconds,reuse_score,reuse_at,"
                         "execution_seconds IS NOT NULL FROM action_results WHERE grace_until<=?"
                         " ORDER BY last_access,digest LIMIT 128");
    query.Integer(1, now);
    while (query.Step()) {
      const double reuse = query.RealColumn(2) * std::exp2(-static_cast<double>(
          std::max<std::int64_t>(0, now - query.IntegerColumn(3))) / 86400000.0);
      candidates.push_back({query.Column(0), (.25 + reuse) * query.RealColumn(1),
                            query.IntegerColumn(4) != 0, {}});
    }
  }
  std::size_t scanned = 0;
  for (auto& candidate : candidates) {
    Statement query(db_, "SELECT b.digest,b.state,b.protected_until,b.grace_until,"
                         "(SELECT COUNT(*) FROM action_blobs r WHERE r.blob=b.digest)"
                         " FROM action_blobs a JOIN blobs b ON b.digest=a.blob WHERE a.action=?");
    query.Text(1, candidate.key);
    while (query.Step()) {
      // Bound coordinator work even for adversarial directory outputs. LRU is safe fallback.
      if (++scanned > 100000) return {};
      auto key = query.Column(0);
      candidate.blobs.push_back(key);
      blobs.try_emplace(key, Blob{static_cast<std::uint64_t>(FromKey(key).size),
          query.IntegerColumn(4), query.Column(1) == "available" && query.IntegerColumn(2) <= now &&
          query.IntegerColumn(3) <= now && !readers_.contains(key)});
    }
  }
  std::vector<std::string> best;
  double best_score = std::numeric_limits<double>::infinity();
  const auto evaluate = [&](const std::vector<std::size_t>& group) {
    double value = 0;
    std::map<std::string, std::int64_t> counts;
    for (const auto index : group) {
      const auto& candidate = candidates[index];
      if (!candidate.known) return;
      value += candidate.value;
      for (const auto& key : candidate.blobs) ++counts[key];
    }
    std::uint64_t bytes = 0;
    for (const auto& [key, count] : counts) {
      const auto& blob = blobs.at(key);
      if (blob.eligible && blob.owners == count) bytes += blob.size;
    }
    if (bytes == 0) return;
    const auto score = value / static_cast<double>(bytes);
    if (score < best_score) {
      best_score = score;
      best.clear();
      for (const auto index : group) best.push_back(candidates[index].key);
    }
  };
  // Evaluate in LRU order so exact score ties prefer the oldest group.
  std::vector<std::size_t> prefix;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    prefix.push_back(i);
    evaluate(prefix);
    if (i != 0) evaluate({i});
  }
  return best;
}

std::uint64_t Store::Scrub() {
  std::lock_guard lock(mutex_);
  if (reserved_ != 0 || !readers_.empty())
    throw Error(ErrorCode::conflict, "scrub requires no active uploads or readers");
  std::vector<Digest> digests, corrupt;
  {
    Statement query(db_, "SELECT digest FROM blobs WHERE state='available'");
    while (query.Step()) digests.push_back(FromKey(query.Column(0)));
  }
  for (const auto& digest : digests) {
    const int fd = ::open(BlobPath(digest).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) Io("open blob for scrub");
    Reader reader(fd, nullptr, {});
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
      throw Error(ErrorCode::io, "cannot initialize scrub hash");
    std::int64_t bytes = 0;
    for (;;) {
      auto chunk = reader.Read(256 * 1024);
      if (chunk.empty()) break;
      bytes += static_cast<std::int64_t>(chunk.size());
      if (EVP_DigestUpdate(hash.get(), chunk.data(), chunk.size()) != 1)
        throw Error(ErrorCode::io, "scrub hash failed");
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> result{};
    unsigned int size = 0;
    if (EVP_DigestFinal_ex(hash.get(), result.data(), &size) != 1)
      throw Error(ErrorCode::io, "scrub hash failed");
    if (bytes != digest.size || Hex(result.data(), size) != digest.hash) corrupt.push_back(digest);
  }
  {
    Transaction transaction(db_);
    for (const auto& digest : corrupt) {
      Statement invalidate(db_, "DELETE FROM action_results WHERE digest IN"
                                " (SELECT action FROM action_blobs WHERE blob=?)");
      invalidate.Text(1, digest.Key()); invalidate.Step();
      Statement mark(db_, "UPDATE blobs SET state='deleting' WHERE digest=?");
      mark.Text(1, digest.Key()); mark.Step();
    }
    transaction.Commit();
  }
  FinishDeletionsLocked();
  return corrupt.size();
}
std::optional<std::string> Store::GetTrace(std::string_view key) {
  std::lock_guard lock(mutex_);
  Statement query(db_, "SELECT trace FROM traces WHERE key=?");
  query.Text(1, key);
  if (!query.Step()) return std::nullopt;
  return query.Column(0);
}
void Store::PutTrace(std::string_view key, std::string_view trace) {
  if (key.size() != 64 || trace.size() > 8 * 1024 * 1024)
    throw Error(ErrorCode::invalid, "trace key or size exceeds limit");
  std::lock_guard lock(mutex_);
  Transaction transaction(db_);
  Statement put(db_, "INSERT INTO traces(key,trace,touched) VALUES(?,?,?) ON CONFLICT(key)"
                     " DO UPDATE SET trace=excluded.trace,touched=excluded.touched");
  put.Text(1, key); put.Bytes(2, trace); put.Integer(3, Now()); put.Step();
  for (;;) {
    Statement count(db_, "SELECT COUNT(*),COALESCE(SUM(length(trace)),0) FROM traces"); count.Step();
    if (count.IntegerColumn(0) <= 1000 && count.IntegerColumn(1) <= 64 * 1024 * 1024) break;
    Sql(db_, "DELETE FROM traces WHERE key=(SELECT key FROM traces ORDER BY touched,key LIMIT 1)");
  }
  transaction.Commit();
}
void Store::MarkPrefetched(const Digest& digest, std::string_view run_id) {
  std::lock_guard lock(mutex_);
  Statement update(db_, "UPDATE blobs SET prefetch_run=? WHERE digest=?");
  update.Text(1, run_id); update.Text(2, digest.Key()); update.Step();
}
std::string Store::ConsumePrefetched(const Digest& digest) {
  std::lock_guard lock(mutex_);
  std::string origin;
  {
    Statement query(db_, "SELECT prefetch_run FROM blobs WHERE digest=?");
    query.Text(1, digest.Key());
    if (query.Step()) origin = query.Column(0);
  }
  Statement update(db_, "UPDATE blobs SET prefetch_run='',last_access=? WHERE digest=?");
  update.Integer(1, Now()); update.Text(2, digest.Key()); update.Step();
  return origin;
}
std::uint64_t Store::prefetched_evicted_bytes() const {
  std::lock_guard lock(mutex_); return prefetched_evicted_;
}
}  // namespace rbc

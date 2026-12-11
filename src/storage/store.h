#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

struct sqlite3;
struct evp_md_ctx_st;

namespace rbc {

enum class ErrorCode { invalid, missing, capacity, conflict, io, range, cancelled };
class Error : public std::runtime_error {
 public:
  Error(ErrorCode code, const std::string& message) : std::runtime_error(message), code(code) {}
  ErrorCode code;
};

struct Digest {
  std::string hash;
  std::int64_t size = 0;
  void Validate() const;
  std::string Key() const;
  bool operator==(const Digest&) const = default;
};
Digest Hash(std::string_view bytes);

enum class PublicationPoint { file_synced, file_renamed, metadata_committed };
enum class DeletionPoint { marked, unlinked };
struct StoreOptions {
  std::filesystem::path root;
  std::uint64_t budget_bytes = 1024ULL * 1024 * 1024;
  std::uint64_t free_space_floor_bytes = 512ULL * 1024 * 1024;
  // Test-only observer for deterministic crash injection; no production CLI enables it.
  std::function<void(PublicationPoint, const Digest&)> publication_observer;
  bool eviction_enabled = true;
  std::chrono::milliseconds read_grace{60000};
  std::chrono::milliseconds upload_protection{300000};
  std::function<std::int64_t()> clock_ms;
  std::function<void(DeletionPoint, const Digest&)> deletion_observer;
  bool cost_aware = false;
  std::uint64_t max_actions = 100000;
  std::uint64_t max_dependencies = 2000000;
};

class Store;
struct PolicyStats {
  std::uint64_t evaluations = 0, fallbacks = 0, nanoseconds = 0;
};
class Upload {
 public:
  ~Upload();
  Upload(const Upload&) = delete;
  Upload& operator=(const Upload&) = delete;
  void Append(std::int64_t offset, std::string_view bytes);
  void Finish();
  std::int64_t offset() const { return offset_; }
  const Digest& digest() const { return digest_; }

 private:
  friend class Store;
  Upload(Store& store, Digest digest, std::filesystem::path path, int fd);
  Store& store_;
  Digest digest_;
  std::filesystem::path path_;
  int fd_ = -1;
  evp_md_ctx_st* hash_ = nullptr;
  std::int64_t offset_ = 0;
  bool reserved_ = true;
};

// An open descriptor plus a pin that prevents eviction until the read finishes.
// The owning Store must outlive its Readers.
class Reader {
 public:
  ~Reader();
  Reader(Reader&& other) noexcept;
  Reader& operator=(Reader&&) = delete;
  Reader(const Reader&) = delete;
  std::string Read(std::size_t limit);
  void Seek(std::int64_t offset);

 private:
  friend class Store;
  Reader(int fd, Store* owner, std::string key) : fd_(fd), owner_(owner), key_(std::move(key)) {}
  int fd_;
  Store* owner_;
  std::string key_;
};

class Store {
 public:
  explicit Store(StoreOptions options);
  ~Store();
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;
  std::unique_ptr<Upload> Begin(const Digest& digest);
  void Put(const Digest& digest, std::string_view bytes);
  bool Contains(const Digest& digest);
  bool ProtectUpload(const Digest& digest);
  Reader Open(const Digest& digest);
  std::string Read(const Digest& digest, std::size_t max_bytes = 64 * 1024 * 1024);
  void PutAction(const Digest& action, std::string_view serialized,
                 const std::vector<Digest>& dependencies);
  std::optional<std::string> GetAction(const Digest& action);
  // Idempotent per observation ID; call only with successful local execution timings.
  bool Observe(const Digest& action, std::string_view observation_id, double seconds);
  // Maintenance operation: refuses live readers/uploads; invalidates corrupt dependencies.
  std::uint64_t Scrub();
  std::optional<std::string> GetTrace(std::string_view key);
  void PutTrace(std::string_view key, std::string_view trace);
  void MarkPrefetched(const Digest& digest, std::string_view run_id);
  std::string ConsumePrefetched(const Digest& digest);
  std::uint64_t prefetched_evicted_bytes() const;
  std::uint64_t used_bytes() const;
  std::uint64_t reserved_bytes() const;
  std::uint64_t evicted_actions() const;
  PolicyStats policy_stats() const;

 private:
  friend class Upload;
  friend class Reader;
  std::filesystem::path BlobPath(const Digest& digest) const;
  bool ContainsLocked(const Digest& digest);
  void Publish(Upload& upload);
  void Release(std::uint64_t bytes) noexcept;
  void Recover();
  void ReleaseReader(const std::string& key) noexcept;
  std::int64_t Now() const;
  void EvictLocked(std::uint64_t incoming);
  std::vector<std::string> CostVictimsLocked();
  void MarkUnreferencedLocked(std::uint64_t bytes_needed);
  void FinishDeletionsLocked(bool recovering = false);
  StoreOptions options_;
  mutable std::mutex mutex_;
  sqlite3* db_ = nullptr;
  int lock_fd_ = -1;
  std::uint64_t used_ = 0;
  std::uint64_t reserved_ = 0;
  std::uint64_t evicted_actions_ = 0;
  PolicyStats policy_stats_;
  std::uint64_t prefetched_evicted_ = 0;
  std::unordered_map<std::string, std::size_t> readers_;
};
}  // namespace rbc

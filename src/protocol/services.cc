#include "protocol/services.h"
#include "protocol/progress.h"

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <charconv>
#include <functional>
#include <queue>
#include <set>
#include <unordered_map>

namespace rbc {
namespace {
constexpr std::size_t kBatchBytes = 4 * 1024 * 1024;
constexpr std::size_t kChunkBytes = 256 * 1024;
constexpr std::size_t kMaxEntries = 100000;
constexpr std::size_t kDirectoryBytes = 64 * 1024 * 1024;
Digest Convert(const re::Digest& digest) {
  Digest result{digest.hash(), digest.size_bytes()};
  result.Validate();
  return result;
}
void SetDigest(re::Digest* out, const Digest& digest) {
  out->set_hash(digest.hash); out->set_size_bytes(digest.size);
}
void Instance(const std::string& instance) {
  if (instance != "default") throw Error(ErrorCode::invalid, "instance must be 'default'");
}
void Function(re::DigestFunction::Value value) {
  if (value != re::DigestFunction::UNKNOWN && value != re::DigestFunction::SHA256)
    throw Error(ErrorCode::invalid, "only SHA-256 is supported");
}
template <typename Fn> grpc::Status Guard(Fn&& fn) {
  try { fn(); return grpc::Status::OK; }
  catch (const Error& error) {
    grpc::StatusCode code = grpc::StatusCode::INTERNAL;
    switch (error.code) {
      case ErrorCode::invalid: code = grpc::StatusCode::INVALID_ARGUMENT; break;
      case ErrorCode::missing: code = grpc::StatusCode::NOT_FOUND; break;
      case ErrorCode::capacity: code = grpc::StatusCode::RESOURCE_EXHAUSTED; break;
      case ErrorCode::conflict: code = grpc::StatusCode::ABORTED; break;
      case ErrorCode::range: code = grpc::StatusCode::OUT_OF_RANGE; break;
      case ErrorCode::cancelled: code = grpc::StatusCode::CANCELLED; break;
      case ErrorCode::io: break;
    }
    return {code, error.what()};
  } catch (const std::exception& error) {
    return {grpc::StatusCode::INTERNAL, error.what()};
  }
}
class StreamSlot {
 public:
  explicit StreamSlot(std::atomic<unsigned>& count) : count_(count) {
    if (count_.fetch_add(1) >= 32) {
      count_.fetch_sub(1);
      throw Error(ErrorCode::capacity, "concurrent stream limit reached");
    }
  }
  ~StreamSlot() { count_.fetch_sub(1); }
 private:
  std::atomic<unsigned>& count_;
};
Digest Resource(const std::string& resource, bool upload) {
  if (resource.size() > 4096) throw Error(ErrorCode::invalid, "resource name too long");
  std::vector<std::string_view> parts;
  std::string_view remaining = resource;
  for (;;) {
    const auto slash = remaining.find('/');
    parts.push_back(remaining.substr(0, slash));
    if (slash == std::string_view::npos) break;
    remaining.remove_prefix(slash + 1);
  }
  const std::size_t base = upload ? 4 : 2;
  if (parts.size() < base + 2 || (!upload && parts.size() != 4) || parts[0] != "default" ||
      (upload && (parts[1] != "uploads" || parts[2].empty() || parts[2].size() > 128 ||
       !std::all_of(parts[2].begin(), parts[2].end(), [](char c) {
         return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_';
       }))) || parts[base - 1] != "blobs")
    throw Error(ErrorCode::invalid, "malformed uncompressed resource name");
  std::int64_t size = -1;
  const auto text = parts[base + 1];
  const auto result = std::from_chars(text.data(), text.data() + text.size(), size);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || size < 0 ||
      std::to_string(size) != text)
    throw Error(ErrorCode::invalid, "invalid resource size");
  Digest digest{std::string(parts[base]), size};
  digest.Validate();
  return digest;
}
void Name(const std::string& name) {
  if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
      name.find('\0') != std::string::npos)
    throw Error(ErrorCode::invalid, "invalid directory entry name");
}
void OutputPath(const std::string& path) {
  if (path.empty() || path.front() == '/' || path.find('\0') != std::string::npos)
    throw Error(ErrorCode::invalid, "invalid output path");
  std::string_view remaining = path;
  for (;;) {
    const auto slash = remaining.find('/');
    Name(std::string(remaining.substr(0, slash)));
    if (slash == std::string_view::npos) break;
    remaining.remove_prefix(slash + 1);
  }
}
void DirectoryFiles(const re::Directory& directory, std::vector<Digest>& dependencies,
                    std::size_t& entries) {
  std::set<std::string> names;
  const auto check = [&](const std::string& name) {
    Name(name);
    if (++entries > kMaxEntries) throw Error(ErrorCode::capacity, "directory entry limit exceeded");
    if (!names.insert(name).second) throw Error(ErrorCode::invalid, "duplicate directory entry");
  };
  for (const auto& file : directory.files()) {
    check(file.name()); dependencies.push_back(Convert(file.digest()));
  }
  for (const auto& child : directory.directories()) { check(child.name()); Convert(child.digest()); }
  for (const auto& symlink : directory.symlinks()) {
    check(symlink.name());
    if (symlink.target().find('\0') != std::string::npos)
      throw Error(ErrorCode::invalid, "NUL in symlink target");
  }
}
}  // namespace

Services::Services(Store& store, AccessPolicy access) : store_(store), access_(std::move(access)), cleanup_([this](std::stop_token stop) {
  std::unique_lock lock(sessions_mutex_);
  while (!stop.stop_requested()) {
    cleanup_wakeup_.wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      auto session = it->second;
      std::unique_lock writer_lock(session->writer_mutex, std::try_to_lock);
      std::unique_lock session_lock(session->mutex, std::try_to_lock);
      if (writer_lock.owns_lock() && session_lock.owns_lock() &&
          (session->done || !session->upload ||
           std::chrono::steady_clock::now() - session->touched > std::chrono::minutes(10)))
        it = sessions_.erase(it);
      else ++it;
    }
  }
}) {}
Services::~Services() { cleanup_.request_stop(); cleanup_wakeup_.notify_all(); cleanup_.join(); }
void Services::Register(grpc::ServerBuilder& builder) {
  builder.RegisterService(static_cast<re::Capabilities::Service*>(this));
  builder.RegisterService(static_cast<re::ActionCache::Service*>(this));
  builder.RegisterService(static_cast<re::ContentAddressableStorage::Service*>(this));
  builder.RegisterService(static_cast<bs::ByteStream::Service*>(this));
}
grpc::Status Services::GetCapabilities(grpc::ServerContext* context, const re::GetCapabilitiesRequest* request,
                               re::ServerCapabilities* response) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  return Guard([&] {
    Instance(request->instance_name());
    response->mutable_low_api_version()->set_major(2);
    response->mutable_high_api_version()->set_major(2);
    response->mutable_high_api_version()->set_minor(10);
    auto* cache = response->mutable_cache_capabilities();
    cache->add_digest_functions(re::DigestFunction::SHA256);
    cache->mutable_action_cache_update_capabilities()->set_update_enabled(true);
    cache->set_max_batch_total_size_bytes(kBatchBytes);
    cache->set_symlink_absolute_path_strategy(re::SymlinkAbsolutePathStrategy::ALLOWED);
  });
}
grpc::Status Services::GetActionResult(grpc::ServerContext* context, const re::GetActionResultRequest* request,
                                      re::ActionResult* response) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  return Guard([&] {
    StreamSlot slot(active_streams_);
    Instance(request->instance_name()); Function(request->digest_function());
    const auto result = store_.GetAction(Convert(request->action_digest()));
    if (!result) { ++action_misses; throw Error(ErrorCode::missing, "action result not found"); }
    if (!response->ParseFromString(*result)) throw Error(ErrorCode::io, "corrupt action metadata");
    std::size_t remaining = kBatchBytes - std::min(kBatchBytes, response->ByteSizeLong());
    const auto inline_blob = [&](const re::Digest& digest, std::string* output) {
      const auto blob = Convert(digest);
      if (static_cast<std::uint64_t>(blob.size) > remaining)
        throw Error(ErrorCode::capacity, "requested inline result exceeds response limit");
      *output = store_.Read(blob, remaining); remaining -= output->size();
    };
    if (request->inline_stdout() && response->has_stdout_digest())
      inline_blob(response->stdout_digest(), response->mutable_stdout_raw());
    if (request->inline_stderr() && response->has_stderr_digest())
      inline_blob(response->stderr_digest(), response->mutable_stderr_raw());
    const std::set<std::string> inline_files(request->inline_output_files().begin(),
                                              request->inline_output_files().end());
    for (auto& file : *response->mutable_output_files())
      if (inline_files.contains(file.path())) inline_blob(file.digest(), file.mutable_contents());
    ++action_hits;
  });
}
std::vector<Digest> Services::Dependencies(re::ActionResult& result) {
  std::vector<Digest> dependencies;
  std::set<std::string> output_paths;
  const auto output_path = [&](const std::string& path, bool allow_empty = false) {
    if (!allow_empty || !path.empty()) OutputPath(path);
    if (!output_paths.insert(path).second) throw Error(ErrorCode::invalid, "duplicate output path");
  };
  for (auto& file : *result.mutable_output_files()) {
    output_path(file.path());
    const auto digest = Convert(file.digest());
    if (!file.contents().empty()) {
      if (Hash(file.contents()) != digest) throw Error(ErrorCode::invalid, "inline output digest mismatch");
      store_.Put(digest, file.contents()); file.clear_contents();
    }
    dependencies.push_back(digest);
  }
  const auto log = [&](std::string* raw, re::Digest* digest, bool had_digest) {
    if (!raw->empty()) {
      const auto actual = Hash(*raw);
      if (had_digest && Convert(*digest) != actual)
        throw Error(ErrorCode::invalid, "inline log digest mismatch");
      store_.Put(actual, *raw); SetDigest(digest, actual); raw->clear();
    }
    dependencies.push_back(Convert(*digest));
  };
  if (!result.stdout_raw().empty() || result.has_stdout_digest()) {
    const bool had = result.has_stdout_digest();
    log(result.mutable_stdout_raw(), result.mutable_stdout_digest(), had);
  }
  if (!result.stderr_raw().empty() || result.has_stderr_digest()) {
    const bool had = result.has_stderr_digest();
    log(result.mutable_stderr_raw(), result.mutable_stderr_digest(), had);
  }
  const auto output_symlink = [&](const re::OutputSymlink& link) {
    output_path(link.path());
    if (link.target().find('\0') != std::string::npos)
      throw Error(ErrorCode::invalid, "NUL in output symlink target");
  };
  for (const auto& link : result.output_file_symlinks()) output_symlink(link);
  for (const auto& link : result.output_directory_symlinks()) output_symlink(link);
  for (const auto& link : result.output_symlinks()) output_symlink(link);
  std::size_t entries = 0, bytes = 0;
  for (const auto& output : result.output_directories()) {
    output_path(output.path(), true);
    if (!output.has_tree_digest() && !output.has_root_directory_digest())
      throw Error(ErrorCode::invalid, "output directory has no representation");
    if (output.has_tree_digest()) {
      const auto tree_digest = Convert(output.tree_digest());
      dependencies.push_back(tree_digest);
      const auto data = store_.Read(tree_digest, kDirectoryBytes - bytes);
      bytes += data.size();
      re::Tree tree;
      if (!tree.ParseFromString(data) || !tree.has_root())
        throw Error(ErrorCode::invalid, "malformed output Tree");
      if (output.has_root_directory_digest() &&
          Convert(output.root_directory_digest()) != Hash(tree.root().SerializeAsString()))
        throw Error(ErrorCode::invalid, "Tree root does not match root_directory_digest");
      std::unordered_map<std::string, const re::Directory*> children;
      for (const auto& child : tree.children()) children.emplace(Hash(child.SerializeAsString()).Key(), &child);
      std::queue<const re::Directory*> pending;
      std::set<std::string> visited;
      pending.push(&tree.root());
      while (!pending.empty()) {
        const auto* directory = pending.front(); pending.pop();
        if (!visited.insert(Hash(directory->SerializeAsString()).Key()).second) continue;
        DirectoryFiles(*directory, dependencies, entries);
        for (const auto& child : directory->directories()) {
          const auto it = children.find(Convert(child.digest()).Key());
          if (it == children.end()) throw Error(ErrorCode::invalid, "Tree has a missing child directory");
          pending.push(it->second);
        }
      }
    }
    if (output.has_root_directory_digest()) {
      std::queue<Digest> pending;
      std::set<std::string> visited;
      pending.push(Convert(output.root_directory_digest()));
      while (!pending.empty()) {
        const auto digest = pending.front(); pending.pop();
        if (!visited.insert(digest.Key()).second) continue;
        if (visited.size() > kMaxEntries) throw Error(ErrorCode::capacity, "too many directories");
        dependencies.push_back(digest);
        const auto data = store_.Read(digest, kDirectoryBytes - bytes);
        bytes += data.size();
        re::Directory directory;
        if (!directory.ParseFromString(data)) throw Error(ErrorCode::invalid, "malformed Directory");
        DirectoryFiles(directory, dependencies, entries);
        for (const auto& child : directory.directories()) pending.push(Convert(child.digest()));
      }
    }
  }
  return dependencies;
}
grpc::Status Services::UpdateActionResult(grpc::ServerContext* context, const re::UpdateActionResultRequest* request,
                                         re::ActionResult* response) {
  if (auto status = access_.Check(context, true); !status.ok()) return status;
  auto status = Guard([&] {
    StreamSlot slot(active_streams_);
    Instance(request->instance_name()); Function(request->digest_function());
    if (request->action_result().ByteSizeLong() > kBatchBytes)
      throw Error(ErrorCode::capacity, "action result exceeds 4 MiB");
    const auto action = Convert(request->action_digest());
    *response = request->action_result();
    const auto dependencies = Dependencies(*response);
    store_.PutAction(action, response->SerializeAsString(), dependencies);
  });
  if (status.error_code() == grpc::StatusCode::NOT_FOUND)
    return {grpc::StatusCode::FAILED_PRECONDITION, status.error_message()};
  return status;
}
grpc::Status Services::FindMissingBlobs(grpc::ServerContext* context, const re::FindMissingBlobsRequest* request,
                                       re::FindMissingBlobsResponse* response) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  return Guard([&] {
    Instance(request->instance_name()); Function(request->digest_function());
    for (const auto& digest : request->blob_digests())
      if (!store_.Contains(Convert(digest))) *response->add_missing_blob_digests() = digest;
  });
}
grpc::Status Services::BatchUpdateBlobs(grpc::ServerContext* context, const re::BatchUpdateBlobsRequest* request,
                                       re::BatchUpdateBlobsResponse* response) {
  if (auto status = access_.Check(context, true); !status.ok()) return status;
  return Guard([&] {
    StreamSlot slot(active_streams_);
    Instance(request->instance_name()); Function(request->digest_function());
    std::size_t total = 0;
    for (const auto& item : request->requests()) {
      total += item.data().size();
      if (total > kBatchBytes) throw Error(ErrorCode::capacity, "batch payload exceeds 4 MiB");
    }
    for (const auto& item : request->requests()) {
      auto* result = response->add_responses(); *result->mutable_digest() = item.digest();
      const auto status = Guard([&] {
        if (item.compressor() != re::Compressor::IDENTITY)
          throw Error(ErrorCode::invalid, "compressed uploads are unsupported");
        store_.Put(Convert(item.digest()), item.data()); ++blob_writes;
      });
      result->mutable_status()->set_code(status.error_code());
      result->mutable_status()->set_message(status.error_message());
    }
  });
}
grpc::Status Services::BatchReadBlobs(grpc::ServerContext* context, const re::BatchReadBlobsRequest* request,
                                     re::BatchReadBlobsResponse* response) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  return Guard([&] {
    StreamSlot slot(active_streams_);
    Instance(request->instance_name()); Function(request->digest_function());
    std::uint64_t total = 0;
    for (const auto& item : request->digests()) {
      Digest digest;
      try { digest = Convert(item); }
      catch (const Error&) { continue; }  // Report malformed items in their own response below.
      if (static_cast<std::uint64_t>(digest.size) > kBatchBytes - total)
        throw Error(ErrorCode::capacity, "batch response payload exceeds 4 MiB");
      total += static_cast<std::uint64_t>(digest.size);
    }
    for (const auto& digest : request->digests()) {
      auto* result = response->add_responses(); *result->mutable_digest() = digest;
      const auto status = Guard([&] {
        result->set_data(store_.Read(Convert(digest), kBatchBytes)); ++blob_reads;
      });
      result->mutable_status()->set_code(status.error_code());
      result->mutable_status()->set_message(status.error_message());
    }
  });
}
grpc::Status Services::GetTree(grpc::ServerContext* context, const re::GetTreeRequest* request,
                              grpc::ServerWriter<re::GetTreeResponse>* writer) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  return Guard([&] {
    StreamSlot slot(active_streams_);
    Progress progress(*context);
    Instance(request->instance_name()); Function(request->digest_function());
    if (!request->page_token().empty() || request->page_size() < 0)
      throw Error(ErrorCode::invalid, "pagination tokens unsupported; use an empty token");
    std::queue<Digest> pending; pending.push(Convert(request->root_digest()));
    std::set<std::string> visited;
    std::size_t bytes = 0, entries = 0;
    while (!pending.empty()) {
      const auto digest = pending.front(); pending.pop();
      if (!visited.insert(digest.Key()).second) continue;
      if (visited.size() > kMaxEntries) throw Error(ErrorCode::capacity, "too many directories");
      const auto data = store_.Read(digest, kBatchBytes);
      if (data.size() > kDirectoryBytes - bytes) throw Error(ErrorCode::capacity, "tree is too large");
      bytes += data.size();
      re::GetTreeResponse response;
      auto* directory = response.add_directories();
      if (!directory->ParseFromString(data)) throw Error(ErrorCode::invalid, "malformed Directory");
      std::vector<Digest> files;
      DirectoryFiles(*directory, files, entries);
      for (const auto& child : directory->directories()) pending.push(Convert(child.digest()));
      if (context->IsCancelled() || !writer->Write(response))
        throw Error(ErrorCode::cancelled, "tree read canceled");
      progress.Touch();
    }
  });
}
grpc::Status Services::Read(grpc::ServerContext* context, const bs::ReadRequest* request,
                           grpc::ServerWriter<bs::ReadResponse>* writer) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  return Guard([&] {
    StreamSlot slot(active_streams_);
    Progress progress(*context);
    const auto digest = Resource(request->resource_name(), false);
    if (request->read_offset() < 0 || request->read_limit() < 0)
      throw Error(ErrorCode::invalid, "invalid read range");
    if (request->read_offset() > digest.size)
      throw Error(ErrorCode::range, "read offset exceeds blob size");
    auto reader = store_.Open(digest); reader.Seek(request->read_offset());
    std::int64_t remaining = digest.size - request->read_offset();
    if (request->read_limit() > 0) remaining = std::min(remaining, request->read_limit());
    while (remaining > 0) {
      bs::ReadResponse response;
      response.set_data(reader.Read(static_cast<std::size_t>(std::min<std::int64_t>(remaining, kChunkBytes))));
      if (response.data().empty()) throw Error(ErrorCode::io, "unexpected end of blob");
      remaining -= static_cast<std::int64_t>(response.data().size());
      if (context->IsCancelled() || !writer->Write(response))
        throw Error(ErrorCode::cancelled, "blob read canceled");
      progress.Touch();
    }
    ++blob_reads;
  });
}
grpc::Status Services::Write(grpc::ServerContext* context, grpc::ServerReader<bs::WriteRequest>* reader,
                            bs::WriteResponse* response) {
  if (auto status = access_.Check(context, true); !status.ok()) return status;
  return Guard([&] {
    StreamSlot slot(active_streams_);
    Progress progress(*context);
    bs::WriteRequest request;
    if (!reader->Read(&request)) throw Error(ErrorCode::invalid, "empty upload stream");
    const auto name = request.resource_name();
    const auto digest = Resource(name, true);
    std::shared_ptr<Session> session;
    {
      std::lock_guard lock(sessions_mutex_);
      const auto found = sessions_.find(name);
      if (found != sessions_.end()) session = found->second;
      else {
        for (auto it = sessions_.begin(); it != sessions_.end();) {
          auto old = it->second;
          std::unique_lock old_lock(old->mutex, std::try_to_lock);
          if (old_lock.owns_lock() && (old->done || !old->upload)) it = sessions_.erase(it);
          else ++it;
        }
        if (sessions_.size() >= 64) throw Error(ErrorCode::capacity, "upload session limit reached");
        session = std::make_shared<Session>(); session->digest = digest;
        if (store_.ProtectUpload(digest)) session->done = true;
        else session->upload = store_.Begin(digest);
        sessions_.emplace(name, session);
      }
    }
    std::unique_lock writer_lock(session->writer_mutex, std::try_to_lock);
    if (!writer_lock.owns_lock()) throw Error(ErrorCode::conflict, "upload session already has a writer");
    {
      std::lock_guard session_lock(session->mutex);
      if (session->done) {
        if (store_.ProtectUpload(digest)) { response->set_committed_size(digest.size); return; }
        session->done = false;
        session->upload = store_.Begin(digest);
      }
      if (!session->upload) throw Error(ErrorCode::missing, "upload session was invalidated");
    }
    bool finished = false;
    do {
      if ((!request.resource_name().empty() && request.resource_name() != name) || finished)
        throw Error(ErrorCode::invalid, "resource changed or data followed finish_write");
      std::lock_guard session_lock(session->mutex);
      session->touched = std::chrono::steady_clock::now();
      try {
        session->upload->Append(request.write_offset(), request.data());
        if (!request.data().empty() || request.finish_write()) progress.Touch();
        if (request.finish_write()) {
          session->upload->Finish(); session->upload.reset(); session->done = true;
          finished = true; ++blob_writes;
        }
      } catch (const Error& error) {
        // A completed bad hash cannot be repaired by resuming. Discard that staging file.
        if (error.code == ErrorCode::io || error.code == ErrorCode::capacity ||
            (error.code == ErrorCode::invalid && request.finish_write() &&
             session->upload && session->upload->offset() == digest.size))
          session->upload.reset();
        throw;
      }
    } while (reader->Read(&request));
    if (context->IsCancelled()) throw Error(ErrorCode::cancelled, "upload cancelled");
    if (!finished) throw Error(ErrorCode::conflict, "upload unfinished; query status and resume");
    response->set_committed_size(digest.size);
  });
}
grpc::Status Services::QueryWriteStatus(grpc::ServerContext* context, const bs::QueryWriteStatusRequest* request,
                                       bs::QueryWriteStatusResponse* response) {
  if (auto status = access_.Check(context, true); !status.ok()) return status;
  return Guard([&] {
    const auto digest = Resource(request->resource_name(), true);
    std::shared_ptr<Session> session;
    {
      std::lock_guard lock(sessions_mutex_);
      const auto found = sessions_.find(request->resource_name());
      if (found != sessions_.end()) session = found->second;
    }
    if (session) {
      std::lock_guard lock(session->mutex);
      if (!session->done && !session->upload) throw Error(ErrorCode::missing, "upload invalidated");
      response->set_complete(session->done);
      response->set_committed_size(session->done ? digest.size : session->upload->offset());
    } else if (store_.Contains(digest)) {
      response->set_complete(true); response->set_committed_size(digest.size);
    } else throw Error(ErrorCode::missing, "upload session not found");
  });
}
}  // namespace rbc

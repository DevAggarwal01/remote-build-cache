#include "protocol/edge.h"
#include <charconv>

namespace rbc {
namespace {
Digest Convert(const re::Digest& value) { Digest digest{value.hash(), value.size_bytes()}; digest.Validate(); return digest; }
std::string Resource(const Digest& digest) { return "default/blobs/" + digest.hash + "/" + std::to_string(digest.size); }
Digest ParseResource(const std::string& value) {
  const std::string prefix = "default/blobs/";
  if (!value.starts_with(prefix) || value.size() > 128)
    throw Error(ErrorCode::invalid, "invalid read resource");
  const auto slash = value.find('/', prefix.size());
  if (slash == std::string::npos) throw Error(ErrorCode::invalid, "invalid read resource");
  Digest digest{value.substr(prefix.size(), slash - prefix.size()), 0};
  auto result = std::from_chars(value.data() + slash + 1, value.data() + value.size(), digest.size);
  if (result.ec != std::errc{} || result.ptr != value.data() + value.size())
    throw Error(ErrorCode::invalid, "invalid read size");
  digest.Validate(); return digest;
}
grpc::Status Failure(const Error& error) {
  auto code = grpc::StatusCode::INTERNAL;
  if (error.code == ErrorCode::invalid) code = grpc::StatusCode::INVALID_ARGUMENT;
  if (error.code == ErrorCode::missing) code = grpc::StatusCode::NOT_FOUND;
  if (error.code == ErrorCode::capacity) code = grpc::StatusCode::RESOURCE_EXHAUSTED;
  if (error.code == ErrorCode::range) code = grpc::StatusCode::OUT_OF_RANGE;
  return {code, error.what()};
}
struct Permit {
  std::counting_semaphore<8>& semaphore;
  std::atomic<unsigned>& active;
  Permit(std::counting_semaphore<8>& value, std::atomic<unsigned>& count) : semaphore(value), active(count) {
    if (!semaphore.try_acquire()) throw Error(ErrorCode::capacity, "edge foreground slots exhausted");
    ++active;
  }
  ~Permit() { --active; semaphore.release(); }
};
}
Edge::Edge(Store& store, std::shared_ptr<grpc::Channel> channel, AccessPolicy access, std::string token)
    : Services(store, access), local_(store), access_(std::move(access)), token_(std::move(token)),
      capabilities_(re::Capabilities::NewStub(channel)), actions_(re::ActionCache::NewStub(channel)),
      cas_(re::ContentAddressableStorage::NewStub(channel)), stream_(bs::ByteStream::NewStub(channel)) {}
void Edge::Prepare(grpc::ClientContext& upstream, grpc::ServerContext* downstream) {
  auto deadline = std::chrono::system_clock::now() + std::chrono::seconds(120);
  if (downstream) deadline = std::min(deadline, downstream->deadline());
  upstream.set_deadline(deadline);
  if (!token_.empty()) upstream.AddMetadata("authorization", "Bearer " + token_);
}
void Edge::Demand(const Digest& digest) {
  const auto origin = local_.ConsumePrefetched(digest);
  if (on_read) on_read(digest, origin);
}
#define RBC_FORWARD(METHOD, REQUEST, RESPONSE, STUB, WRITE) \
grpc::Status Edge::METHOD(grpc::ServerContext* context, const REQUEST* request, RESPONSE* response) { \
  if (auto status = access_.Check(context, WRITE); !status.ok()) return status; \
  grpc::ClientContext upstream; Prepare(upstream, context); \
  return STUB->METHOD(&upstream, *request, response); \
}
RBC_FORWARD(GetCapabilities, re::GetCapabilitiesRequest, re::ServerCapabilities, capabilities_, false)
RBC_FORWARD(UpdateActionResult, re::UpdateActionResultRequest, re::ActionResult, actions_, true)
RBC_FORWARD(FindMissingBlobs, re::FindMissingBlobsRequest, re::FindMissingBlobsResponse, cas_, false)
RBC_FORWARD(BatchUpdateBlobs, re::BatchUpdateBlobsRequest, re::BatchUpdateBlobsResponse, cas_, true)
RBC_FORWARD(QueryWriteStatus, bs::QueryWriteStatusRequest, bs::QueryWriteStatusResponse, stream_, true)
#undef RBC_FORWARD
grpc::Status Edge::GetActionResult(grpc::ServerContext* context, const re::GetActionResultRequest* request,
                                    re::ActionResult* response) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  grpc::ClientContext upstream; Prepare(upstream, context);
  const auto status = actions_->GetActionResult(&upstream, *request, response);
  if (status.ok()) ++action_hits;
  else if (status.error_code() == grpc::StatusCode::NOT_FOUND) ++action_misses;
  return status;
}
std::unique_ptr<Reader> Edge::Fill(const Digest& digest, std::stop_token stop,
                                  bool background, double bytes_per_second, std::string_view run_id) {
  digest.Validate();
  std::shared_ptr<FillState> serial;
  {
    std::lock_guard lock(fills_mutex_);
    for (auto it = filling_.begin(); it != filling_.end();)
      if (it->second.expired()) it = filling_.erase(it); else ++it;
    auto& entry = filling_[digest.Key()];
    serial = entry.lock();
    if (!serial) { serial = std::make_shared<FillState>(); entry = serial; }
  }
  if (!background) serial->foreground = true;
  std::unique_lock lock(serial->mutex, std::defer_lock);
  if (!lock.try_lock()) {
    ++coalesced;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (!lock.try_lock_for(std::chrono::milliseconds(100))) {
      if (stop.stop_requested()) throw Error(ErrorCode::cancelled, "prefetch wait cancelled");
      if (std::chrono::steady_clock::now() >= deadline) throw Error(ErrorCode::capacity, "fill wait timed out");
    }
  }
  try {
    auto reader = std::make_unique<Reader>(local_.Open(digest));
    if (!background) { ++local_hits; hit_bytes += static_cast<std::uint64_t>(digest.size); }
    return reader;
  }
  catch (const Error& error) { if (error.code != ErrorCode::missing) throw; }
  auto upload = local_.Begin(digest);
  grpc::ClientContext context; Prepare(context);
  std::stop_callback cancellation(stop, [&] { context.TryCancel(); });
  const auto started = std::chrono::steady_clock::now();
  bs::ReadRequest request; request.set_resource_name(Resource(digest));
  auto reader = stream_->Read(&context, request);
  bs::ReadResponse chunk;
  while (reader->Read(&chunk)) {
    upstream_bytes += chunk.data().size();
    if (background && !serial->foreground) prefetch_bytes += chunk.data().size();
    if (background && bytes_per_second > 0) {
      const auto expected = std::chrono::duration<double>(
          static_cast<double>(upload->offset() + static_cast<std::int64_t>(chunk.data().size())) / bytes_per_second);
      while (!serial->foreground && !stop.stop_requested() &&
             std::chrono::steady_clock::now() - started < expected)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (stop.stop_requested()) throw Error(ErrorCode::cancelled, "prefetch cancelled");
    upload->Append(upload->offset(), chunk.data());
  }
  auto status = reader->Finish();
  if (!status.ok()) throw Error(status.error_code() == grpc::StatusCode::NOT_FOUND ? ErrorCode::missing : ErrorCode::io,
                                "upstream fill failed: " + status.error_message());
  upload->Finish(); ++fills;
  if (background && !serial->foreground) local_.MarkPrefetched(digest, run_id);
  try { return std::make_unique<Reader>(local_.Open(digest)); }
  catch (const Error& error) {
    if (error.code == ErrorCode::missing)
      throw Error(ErrorCode::capacity, "filled blob was evicted before a reader could pin it");
    throw;
  }
}
grpc::Status Edge::Read(grpc::ServerContext* context, const bs::ReadRequest* request,
                        grpc::ServerWriter<bs::ReadResponse>* writer) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  try {
    Permit permit(foreground_, foreground_active_);
    const auto digest = ParseResource(request->resource_name());
    if (on_request) on_request(digest);
    if (request->read_offset() < 0 || request->read_limit() < 0)
      throw Error(ErrorCode::invalid, "negative read range");
    if (request->read_offset() > digest.size) throw Error(ErrorCode::range, "offset exceeds blob size");
    std::unique_ptr<Reader> reader;
    try { reader = Fill(digest); }
    catch (const Error& error) {
      if (error.code != ErrorCode::capacity) throw;
      // No room for a complete verified fill. Foreground clients may bypass the
      // edge and verify the authoritative upstream bytes themselves, as Bazel does.
      ++bypasses;
      grpc::ClientContext upstream; Prepare(upstream, context);
      auto incoming = stream_->Read(&upstream, *request);
      bs::ReadResponse response;
      while (incoming->Read(&response)) {
        upstream_bytes += response.data().size();
        if (!writer->Write(response)) { upstream.TryCancel(); break; }
      }
      auto status = incoming->Finish();
      if (status.ok()) Demand(digest);
      return status;
    }
    reader->Seek(request->read_offset());
    auto remaining = digest.size - request->read_offset();
    if (request->read_limit()) remaining = std::min(remaining, request->read_limit());
    while (remaining > 0) {
      bs::ReadResponse response;
      response.set_data(reader->Read(static_cast<std::size_t>(std::min<std::int64_t>(remaining, 256 * 1024))));
      if (response.data().empty()) throw Error(ErrorCode::io, "short cached blob");
      remaining -= static_cast<std::int64_t>(response.data().size());
      if (context->IsCancelled() || !writer->Write(response)) return {grpc::StatusCode::CANCELLED, "read cancelled"};
    }
    Demand(digest);
    return grpc::Status::OK;
  } catch (const Error& error) { return Failure(error); }
    catch (const std::exception& error) { return {grpc::StatusCode::INTERNAL, error.what()}; }
}
grpc::Status Edge::BatchReadBlobs(grpc::ServerContext* context, const re::BatchReadBlobsRequest* request,
                                 re::BatchReadBlobsResponse* response) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  if (request->instance_name() != "default" ||
      (request->digest_function() != re::DigestFunction::UNKNOWN && request->digest_function() != re::DigestFunction::SHA256))
    return {grpc::StatusCode::INVALID_ARGUMENT, "only default/SHA256 supported"};
  try {
    Permit permit(foreground_, foreground_active_);
    std::uint64_t total = 0;
    for (const auto& value : request->digests()) {
      if (value.size_bytes() < 0) continue;
      const auto size = static_cast<std::uint64_t>(value.size_bytes());
      if (size > 4 * 1024 * 1024 - total)
        return {grpc::StatusCode::RESOURCE_EXHAUSTED, "batch exceeds 4 MiB"};
      total += size;
    }
    for (const auto& value : request->digests()) {
      auto* result = response->add_responses(); *result->mutable_digest() = value;
      try {
        const auto digest = Convert(value);
        if (on_request) on_request(digest);
        auto reader = Fill(digest);
        while (result->data().size() < static_cast<std::uint64_t>(digest.size)) {
          auto chunk = reader->Read(256 * 1024);
          if (chunk.empty()) throw Error(ErrorCode::io, "short cached blob");
          result->mutable_data()->append(chunk);
        }
        Demand(digest);
      } catch (const Error& error) {
        if (error.code == ErrorCode::capacity) {
          re::BatchReadBlobsRequest one = *request; one.clear_digests(); *one.add_digests() = value;
          re::BatchReadBlobsResponse upstream_response;
          grpc::ClientContext upstream; Prepare(upstream, context);
          const auto status = cas_->BatchReadBlobs(&upstream, one, &upstream_response);
          if (status.ok() && upstream_response.responses_size() == 1) {
            *result = upstream_response.responses(0); ++bypasses;
            upstream_bytes += result->data().size();
            if (result->status().code() == 0) Demand(Convert(value));
          } else { result->mutable_status()->set_code(status.ok() ? grpc::StatusCode::INTERNAL : status.error_code()); }
        } else {
          auto status = Failure(error); result->mutable_status()->set_code(status.error_code());
          result->mutable_status()->set_message(status.error_message()); result->clear_data();
        }
      }
    }
    return grpc::Status::OK;
  } catch (const Error& error) { return Failure(error); }
    catch (const std::exception& error) { return {grpc::StatusCode::INTERNAL, error.what()}; }
}
grpc::Status Edge::GetTree(grpc::ServerContext* context, const re::GetTreeRequest* request,
                          grpc::ServerWriter<re::GetTreeResponse>* writer) {
  if (auto status = access_.Check(context, false); !status.ok()) return status;
  grpc::ClientContext upstream; Prepare(upstream, context);
  auto reader = cas_->GetTree(&upstream, *request);
  re::GetTreeResponse response;
  while (reader->Read(&response)) if (!writer->Write(response)) { upstream.TryCancel(); break; }
  return reader->Finish();
}
grpc::Status Edge::Write(grpc::ServerContext* context, grpc::ServerReader<bs::WriteRequest>* reader,
                         bs::WriteResponse* response) {
  if (auto status = access_.Check(context, true); !status.ok()) return status;
  grpc::ClientContext upstream; Prepare(upstream, context);
  auto writer = stream_->Write(&upstream, response);
  bs::WriteRequest request;
  while (reader->Read(&request)) if (!writer->Write(request)) break;
  writer->WritesDone(); return writer->Finish();
}
}

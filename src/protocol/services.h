#pragma once

#include "storage/store.h"
#include "protocol/access.h"
#include "build/bazel/remote/execution/v2/remote_execution.grpc.pb.h"
#include "google/bytestream/bytestream.grpc.pb.h"
#include <grpcpp/server_builder.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <thread>

namespace rbc {
namespace re = build::bazel::remote::execution::v2;
namespace bs = google::bytestream;

class Services : public re::Capabilities::Service,
                       public re::ActionCache::Service,
                       public re::ContentAddressableStorage::Service,
                       public bs::ByteStream::Service {
 public:
  explicit Services(Store& store, AccessPolicy access = {});
  ~Services() override;
  void Register(grpc::ServerBuilder& builder);
  std::atomic<std::uint64_t> action_hits{0}, action_misses{0}, blob_reads{0}, blob_writes{0};

  grpc::Status GetCapabilities(grpc::ServerContext*, const re::GetCapabilitiesRequest*,
                               re::ServerCapabilities*) override;
  grpc::Status GetActionResult(grpc::ServerContext*, const re::GetActionResultRequest*,
                               re::ActionResult*) override;
  grpc::Status UpdateActionResult(grpc::ServerContext*, const re::UpdateActionResultRequest*,
                                  re::ActionResult*) override;
  grpc::Status FindMissingBlobs(grpc::ServerContext*, const re::FindMissingBlobsRequest*,
                                re::FindMissingBlobsResponse*) override;
  grpc::Status BatchUpdateBlobs(grpc::ServerContext*, const re::BatchUpdateBlobsRequest*,
                                re::BatchUpdateBlobsResponse*) override;
  grpc::Status BatchReadBlobs(grpc::ServerContext*, const re::BatchReadBlobsRequest*,
                              re::BatchReadBlobsResponse*) override;
  grpc::Status GetTree(grpc::ServerContext*, const re::GetTreeRequest*,
                       grpc::ServerWriter<re::GetTreeResponse>*) override;
  grpc::Status Read(grpc::ServerContext*, const bs::ReadRequest*,
                    grpc::ServerWriter<bs::ReadResponse>*) override;
  grpc::Status Write(grpc::ServerContext*, grpc::ServerReader<bs::WriteRequest>*,
                     bs::WriteResponse*) override;
  grpc::Status QueryWriteStatus(grpc::ServerContext*, const bs::QueryWriteStatusRequest*,
                                bs::QueryWriteStatusResponse*) override;

 private:
  struct Session {
    std::mutex writer_mutex;
    std::mutex mutex;
    std::unique_ptr<Upload> upload;
    std::chrono::steady_clock::time_point touched = std::chrono::steady_clock::now();
    Digest digest;
    bool done = false;
  };
  Store& store_;
  AccessPolicy access_;
  std::atomic<unsigned> active_streams_{0};
  std::mutex sessions_mutex_;
  std::map<std::string, std::shared_ptr<Session>> sessions_;
  std::condition_variable_any cleanup_wakeup_;
  std::jthread cleanup_;
  std::vector<Digest> Dependencies(re::ActionResult& result);
};
}  // namespace rbc

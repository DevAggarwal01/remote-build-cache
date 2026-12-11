#pragma once
#include "protocol/services.h"
#include <semaphore>

namespace rbc {
// All metadata and writes remain authoritative at the central cache. Only
// immutable, verified CAS bytes are retained here.
class Edge final : public Services {
 public:
  Edge(Store& store, std::shared_ptr<grpc::Channel> channel, AccessPolicy access = {},
       std::string upstream_token = {});
  std::atomic<std::uint64_t> local_hits{0}, fills{0}, upstream_bytes{0}, bypasses{0};
  std::atomic<std::uint64_t> prefetch_bytes{0};
  std::atomic<std::uint64_t> hit_bytes{0}, coalesced{0};
  bool foreground_busy() const { return foreground_active_.load() != 0; }
  std::function<void(const Digest&)> on_request;
  std::function<void(const Digest&, const std::string&)> on_read;
  std::unique_ptr<Reader> Fill(const Digest& digest, std::stop_token stop = {},
                             bool background = false, double bytes_per_second = 0,
                             std::string_view run_id = {});
  grpc::Status GetCapabilities(grpc::ServerContext*, const re::GetCapabilitiesRequest*, re::ServerCapabilities*) override;
  grpc::Status GetActionResult(grpc::ServerContext*, const re::GetActionResultRequest*, re::ActionResult*) override;
  grpc::Status UpdateActionResult(grpc::ServerContext*, const re::UpdateActionResultRequest*, re::ActionResult*) override;
  grpc::Status FindMissingBlobs(grpc::ServerContext*, const re::FindMissingBlobsRequest*, re::FindMissingBlobsResponse*) override;
  grpc::Status BatchUpdateBlobs(grpc::ServerContext*, const re::BatchUpdateBlobsRequest*, re::BatchUpdateBlobsResponse*) override;
  grpc::Status BatchReadBlobs(grpc::ServerContext*, const re::BatchReadBlobsRequest*, re::BatchReadBlobsResponse*) override;
  grpc::Status GetTree(grpc::ServerContext*, const re::GetTreeRequest*, grpc::ServerWriter<re::GetTreeResponse>*) override;
  grpc::Status Read(grpc::ServerContext*, const bs::ReadRequest*, grpc::ServerWriter<bs::ReadResponse>*) override;
  grpc::Status Write(grpc::ServerContext*, grpc::ServerReader<bs::WriteRequest>*, bs::WriteResponse*) override;
  grpc::Status QueryWriteStatus(grpc::ServerContext*, const bs::QueryWriteStatusRequest*, bs::QueryWriteStatusResponse*) override;
 private:
  void Prepare(grpc::ClientContext&, grpc::ServerContext* = nullptr);
  void Demand(const Digest&);
  Store& local_;
  AccessPolicy access_;
  std::string token_;
  std::unique_ptr<re::Capabilities::Stub> capabilities_;
  std::unique_ptr<re::ActionCache::Stub> actions_;
  std::unique_ptr<re::ContentAddressableStorage::Stub> cas_;
  std::unique_ptr<bs::ByteStream::Stub> stream_;
  std::counting_semaphore<8> foreground_{8};
  std::atomic<unsigned> foreground_active_{0};
  std::mutex fills_mutex_;
  struct FillState { std::timed_mutex mutex; std::atomic<bool> foreground{false}; };
  std::map<std::string, std::weak_ptr<FillState>> filling_;
};
}

#pragma once
#include "protocol/control.h"
#include "protocol/edge.h"
#include <set>

namespace rbc {
class Runs final : public Control {
 public:
  Runs(Store& store, AccessPolicy access, std::shared_ptr<grpc::Channel> upstream,
       std::string token, std::string bind_host, std::shared_ptr<grpc::ServerCredentials> credentials,
       std::uint64_t edge_budget, double upstream_bytes_per_second);
  ~Runs() override;
  grpc::Status BeginRun(grpc::ServerContext*, const control::BeginRunRequest*, control::RunReply*) override;
  grpc::Status HeartbeatRun(grpc::ServerContext*, const control::RunRequest*, control::RunReply*) override;
  grpc::Status EndRun(grpc::ServerContext*, const control::EndRunRequest*, control::RunReply*) override;
 private:
  struct Run {
    std::string id, key;
    int port = 0;
    std::chrono::steady_clock::time_point heartbeat = std::chrono::steady_clock::now();
    std::unique_ptr<Edge> edge;
    std::unique_ptr<grpc::Server> server;
    std::mutex mutex;
    std::vector<Digest> order;
    std::set<std::string> requested, completed, used;
    std::map<std::string, Digest> prefetched;
    std::uint64_t demand_bytes = 0, used_bytes = 0, later_bytes = 0;
    std::vector<std::jthread> workers;
    void Stop();
    ~Run() { Stop(); }
  };
  void Reply(Run&, control::RunReply&);
  Store& store_;
  AccessPolicy access_;
  std::shared_ptr<grpc::Channel> upstream_;
  std::string token_, host_;
  std::shared_ptr<grpc::ServerCredentials> credentials_;
  std::uint64_t budget_;
  double rate_;
  std::mutex mutex_;
  std::shared_ptr<Run> active_;
  control::RunReply last_reply_;
  bool last_success_ = false;
  std::jthread reaper_;
};
}

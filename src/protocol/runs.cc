#include "protocol/runs.h"
#include <algorithm>

namespace rbc {
namespace {
bool RunId(const std::string& id) {
  if (id.size() != 36) return false;
  for (std::size_t i = 0; i < id.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) { if (id[i] != '-') return false; }
    else if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return false;
  }
  return true;
}
std::string GroupKey(const control::BeginRunRequest& request) {
  auto group = request;
  group.clear_run_id(); group.clear_commit(); group.clear_prefetch();
  std::sort(group.mutable_targets()->begin(), group.mutable_targets()->end());
  return Hash(group.SerializeAsString()).hash;
}
}
Runs::Runs(Store& store, AccessPolicy access, std::shared_ptr<grpc::Channel> upstream,
           std::string token, std::string host, std::shared_ptr<grpc::ServerCredentials> credentials,
           std::uint64_t budget, double rate)
    : Control(store, access, false), store_(store), access_(std::move(access)), upstream_(std::move(upstream)),
      token_(std::move(token)), host_(std::move(host)), credentials_(std::move(credentials)), budget_(budget), rate_(rate) {
  reaper_ = std::jthread([this](std::stop_token stop) {
    while (!stop.stop_requested()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      {
        std::lock_guard lock(mutex_);
        if (active_ && std::chrono::steady_clock::now() - active_->heartbeat > std::chrono::minutes(2)) {
          active_->Stop();
          active_.reset();
        }
      }
      // Hold admission closed until an abandoned run's workers have stopped.
      // Abandoned runs never replace the last successful trace.
    }
  });
}
Runs::~Runs() {
  reaper_.request_stop(); reaper_.join();
  if (active_) active_->Stop();
}
void Runs::Run::Stop() {
  for (auto& worker : workers) worker.request_stop();
  workers.clear();
  if (server) {
    server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(5));
    server->Wait(); server.reset();
  }
}
grpc::Status Runs::BeginRun(grpc::ServerContext* context, const control::BeginRunRequest* request,
                            control::RunReply* reply) {
  if (auto status = access_.Check(context, true); !status.ok()) return status;
  if (!RunId(request->run_id()) || request->repository().empty() || request->targets().empty() ||
      request->platform().empty() || request->toolchain().empty() || request->configuration().empty() ||
      request->ByteSizeLong() > 65536)
    return {grpc::StatusCode::INVALID_ARGUMENT, "UUID and nonempty repository/targets/platform/toolchain/configuration required"};
  std::lock_guard lock(mutex_);
  if (last_reply_.run_id() == request->run_id())
    return {grpc::StatusCode::ALREADY_EXISTS, "completed run ID cannot be reused"};
  if (active_) {
    if (active_->id == request->run_id() && active_->key == GroupKey(*request)) {
      active_->heartbeat = std::chrono::steady_clock::now(); Reply(*active_, *reply); return grpc::Status::OK;
    }
    return {grpc::StatusCode::RESOURCE_EXHAUSTED, "one instrumented run at a time"};
  }
  std::shared_ptr<Run> run;
  try {
    run = std::make_shared<Run>(); run->id = request->run_id(); run->key = GroupKey(*request);
    run->edge = std::make_unique<Edge>(store_, upstream_, access_, token_);
    std::weak_ptr<Run> weak = run;
    run->edge->on_request = [weak](const Digest& digest) {
      if (auto current = weak.lock()) {
        std::lock_guard guard(current->mutex);
        if (current->requested.size() < 100000 && current->requested.insert(digest.Key()).second)
          current->order.push_back(digest);
      }
    };
    run->edge->on_read = [weak](const Digest& digest, const std::string& origin) {
      if (auto current = weak.lock()) {
        std::lock_guard guard(current->mutex);
        if (current->completed.size() < 100000 && current->completed.insert(digest.Key()).second)
          current->demand_bytes += static_cast<std::uint64_t>(digest.size);
        if (!origin.empty() && current->used.insert(digest.Key()).second) {
          if (origin == current->id) current->used_bytes += static_cast<std::uint64_t>(digest.size);
          else current->later_bytes += static_cast<std::uint64_t>(digest.size);
        }
      }
    };
    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(8 * 1024 * 1024); builder.SetMaxSendMessageSize(8 * 1024 * 1024);
    builder.AddListeningPort(host_ + ":0", credentials_, &run->port);
    run->edge->Register(builder); run->server = builder.BuildAndStart();
    if (!run->server || !run->port) throw std::runtime_error("cannot bind per-run cache listener");
    control::Trace trace;
    if (request->prefetch()) {
      if (auto saved = store_.GetTrace(run->key); saved && !trace.ParseFromString(*saved))
        throw std::runtime_error("corrupt saved trace");
    }
    auto queue = std::make_shared<std::vector<Digest>>();
    std::uint64_t admitted = 0;
    for (const auto& value : trace.digests()) {
      Digest digest{value.hash(), value.size_bytes()}; digest.Validate();
      if (store_.Contains(digest)) continue;
      const auto size = static_cast<std::uint64_t>(digest.size);
      if (size > budget_ / 10 - admitted) continue;
      admitted += size; queue->push_back(digest);
    }
    auto next = std::make_shared<std::atomic<std::size_t>>(0);
    for (int i = 0; i < 2 && !queue->empty(); ++i) {
      run->workers.emplace_back([weak, queue, next, rate = rate_ / 10.0](std::stop_token stop) {
        auto current = weak.lock();
        if (!current) return;
        while (!stop.stop_requested()) {
          while (!stop.stop_requested() && current->edge->foreground_busy())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          if (stop.stop_requested()) break;
          const auto index = next->fetch_add(1);
          if (index >= queue->size()) break;
          const auto& digest = queue->at(index);
          try {
            auto reader = current->edge->Fill(digest, stop, true, rate, current->id);
            std::lock_guard guard(current->mutex);
            current->prefetched.emplace(digest.Key(), digest);
          } catch (const std::exception&) { /* Warming is best effort; demand retries normally. */ }
        }
      });
    }
    active_ = run; Reply(*run, *reply); return grpc::Status::OK;
  } catch (const std::exception& error) {
    if (run) run->Stop();
    return {grpc::StatusCode::INTERNAL, error.what()};
  }
}
void Runs::Reply(Run& run, control::RunReply& reply) {
  std::lock_guard lock(run.mutex);
  reply.set_run_id(run.id); reply.set_cache_endpoint(host_ + ":" + std::to_string(run.port));
  reply.set_demand_bytes(run.demand_bytes);
  const auto background = run.edge->prefetch_bytes.load();
  const auto total = run.edge->upstream_bytes.load();
  reply.set_prefetch_upstream_bytes(background);
  reply.set_foreground_upstream_bytes(total - background);
  reply.set_bypasses(run.edge->bypasses); reply.set_prefetched_used_bytes(run.used_bytes);
  reply.set_edge_hit_bytes(run.edge->hit_bytes); reply.set_coalesced_fills(run.edge->coalesced);
  reply.set_prefetched_used_later_bytes(run.later_bytes);
  for (const auto& [key, digest] : run.prefetched) {
    if (run.completed.contains(key)) continue;
    if (store_.Contains(digest)) reply.set_prefetched_unused_bytes(reply.prefetched_unused_bytes() + digest.size);
    else reply.set_prefetched_evicted_unused_bytes(reply.prefetched_evicted_unused_bytes() + digest.size);
  }
}
grpc::Status Runs::HeartbeatRun(grpc::ServerContext* context, const control::RunRequest* request,
                                control::RunReply* reply) {
  if (auto status = access_.Check(context, true); !status.ok()) return status;
  std::lock_guard lock(mutex_);
  if (!active_ || active_->id != request->run_id()) return {grpc::StatusCode::NOT_FOUND, "run not active"};
  active_->heartbeat = std::chrono::steady_clock::now(); Reply(*active_, *reply); return grpc::Status::OK;
}
grpc::Status Runs::EndRun(grpc::ServerContext* context, const control::EndRunRequest* request,
                          control::RunReply* reply) {
  if (auto status = access_.Check(context, true); !status.ok()) return status;
  // Keep the lifecycle lock until shutdown/trace commit so another run cannot
  // overlap its predecessor's still-running fills or final provenance accounting.
  std::lock_guard lock(mutex_);
  if (!active_ || active_->id != request->run_id()) {
    if (last_reply_.run_id() == request->run_id()) {
      if (last_success_ != request->success())
        return {grpc::StatusCode::FAILED_PRECONDITION, "run completion outcome cannot change"};
      *reply = last_reply_; return grpc::Status::OK;
    }
    return {grpc::StatusCode::NOT_FOUND, "run not active"};
  }
  auto run = active_;
  run->Stop();
  try {
    if (request->success()) {
      control::Trace trace;
      std::lock_guard guard(run->mutex);
      for (const auto& digest : run->order) if (run->completed.contains(digest.Key())) {
        auto* value = trace.add_digests(); value->set_hash(digest.hash); value->set_size_bytes(digest.size);
      }
      store_.PutTrace(run->key, trace.SerializeAsString());
    }
    Reply(*run, *reply); last_reply_ = *reply; last_success_ = request->success();
    active_.reset(); return grpc::Status::OK;
  } catch (const std::exception& error) { active_.reset(); return {grpc::StatusCode::INTERNAL, error.what()}; }
}
}

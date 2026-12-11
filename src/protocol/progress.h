#pragma once
#include <grpcpp/grpcpp.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace rbc {
// Cancels blocked synchronous streaming operations after two minutes without
// progress. The watchdog is joined before its ServerContext can be destroyed.
class Progress {
 public:
  explicit Progress(grpc::ServerContext& context) : context_(context), worker_([this](std::stop_token stop) {
    std::unique_lock lock(mutex_);
    while (!stop.stop_requested()) {
      wake_.wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
      if (!stop.stop_requested() && Tick() - last_.load() >= 120000) {
        context_.TryCancel(); break;
      }
    }
  }) {}
  ~Progress() { worker_.request_stop(); wake_.notify_all(); }
  void Touch() { last_ = Tick(); }
 private:
  static std::int64_t Tick() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  grpc::ServerContext& context_;
  std::atomic<std::int64_t> last_{Tick()};
  std::mutex mutex_;
  std::condition_variable_any wake_;
  std::jthread worker_;
};
}

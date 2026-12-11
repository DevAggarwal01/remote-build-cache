#pragma once
#include "protocol/access.h"
#include "storage/store.h"
#include "rbc/control.grpc.pb.h"
#include <cmath>

namespace rbc {
class Control : public control::Control::Service {
 public:
  Control(Store& store, AccessPolicy access, bool observations_enabled)
      : store_(store), access_(std::move(access)), enabled_(observations_enabled) {}
  grpc::Status SubmitObservations(grpc::ServerContext* context,
      const control::ObservationReport* report, control::ObservationReply* reply) override {
    if (auto status = access_.Check(context, true); !status.ok()) return status;
    if (!enabled_) return {grpc::StatusCode::FAILED_PRECONDITION, "cost estimates are frozen"};
    if (report->observations_size() > 10000)
      return {grpc::StatusCode::RESOURCE_EXHAUSTED, "at most 10000 observations per request"};
    // Validate the entire request before applying any observations. Individual commits
    // make retries safe if the connection drops halfway through ingestion.
    for (const auto& item : report->observations()) {
      try { Digest{item.action_digest().hash(), item.action_digest().size_bytes()}.Validate(); }
      catch (const Error& error) { return {grpc::StatusCode::INVALID_ARGUMENT, error.what()}; }
      if (item.observation_id().empty() || item.observation_id().size() > 256 ||
          !std::isfinite(item.execution_seconds()) || item.execution_seconds() < 0 ||
          item.execution_seconds() > 86400)
        return {grpc::StatusCode::INVALID_ARGUMENT, "invalid observation"};
    }
    try {
      for (const auto& item : report->observations()) {
        try {
          if (store_.Observe({item.action_digest().hash(), item.action_digest().size_bytes()},
                            item.observation_id(), item.execution_seconds()))
            reply->set_accepted(reply->accepted() + 1);
          else reply->set_duplicate(reply->duplicate() + 1);
        } catch (const Error& error) {
          if (error.code != ErrorCode::missing) throw;
          reply->set_missing(reply->missing() + 1);
        }
      }
      return grpc::Status::OK;
    } catch (const std::exception& error) { return {grpc::StatusCode::INTERNAL, error.what()}; }
  }
 private:
  Store& store_;
  AccessPolicy access_;
  bool enabled_;
};
}

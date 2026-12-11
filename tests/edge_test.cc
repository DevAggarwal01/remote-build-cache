#include "protocol/edge.h"
#include "protocol/runs.h"
#include <gtest/gtest.h>
#include <array>
#include <future>
#include <fstream>
#include <unistd.h>

namespace rbc {
namespace {
struct Server {
  std::unique_ptr<grpc::Server> server;
  int port = 0;
  ~Server() { Stop(); }
  void Stop() { if (server) { server->Shutdown(); server->Wait(); server.reset(); } }
  std::shared_ptr<grpc::Channel> Channel() {
    return grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
  }
  void Start(Services* services, grpc::Service* control = nullptr) {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    if (services) services->Register(builder);
    if (control) builder.RegisterService(control);
    server = builder.BuildAndStart();
    if (!server) throw std::runtime_error("cannot start test server");
  }
};
class EdgeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::array<char, 64> pattern{};
    std::string path = "/tmp/rbc-edge-XXXXXX"; std::copy(path.begin(), path.end(), pattern.begin());
    root = ::mkdtemp(pattern.data());
    StoreOptions options{root / "central", 16 * 1024 * 1024, 0};
    central = std::make_unique<Store>(options);
    options.root = root / "edge"; options.upload_protection = std::chrono::milliseconds(0);
    local = std::make_unique<Store>(options);
    services = std::make_unique<Services>(*central);
    upstream.Start(services.get());
    edge = std::make_unique<Edge>(*local, upstream.Channel());
    downstream.Start(edge.get());
  }
  void TearDown() override {
    downstream.Stop(); upstream.Stop(); edge.reset(); services.reset(); local.reset(); central.reset();
    std::filesystem::remove_all(root);
  }
  static std::pair<grpc::Status, std::string> Read(std::shared_ptr<grpc::Channel> channel, const Digest& digest) {
    auto stub = bs::ByteStream::NewStub(channel);
    grpc::ClientContext context; context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
    bs::ReadRequest request; request.set_resource_name("default/blobs/" + digest.hash + "/" + std::to_string(digest.size));
    auto reader = stub->Read(&context, request); bs::ReadResponse response; std::string data;
    while (reader->Read(&response)) data += response.data();
    return {reader->Finish(), data};
  }
  std::filesystem::path root;
  std::unique_ptr<Store> central, local;
  std::unique_ptr<Services> services;
  std::unique_ptr<Edge> edge;
  Server upstream, downstream;
};
TEST_F(EdgeTest, VerifiedFillRemainsReadableWhenUpstreamStops) {
  central->Put(Hash("artifact"), "artifact");
  auto first = Read(downstream.Channel(), Hash("artifact"));
  EXPECT_TRUE(first.first.ok()); EXPECT_EQ(first.second, "artifact");
  upstream.Stop();
  auto second = Read(downstream.Channel(), Hash("artifact"));
  EXPECT_TRUE(second.first.ok()); EXPECT_EQ(second.second, "artifact");
  EXPECT_EQ(edge->fills, 1); EXPECT_EQ(edge->upstream_bytes, 8);
}
TEST_F(EdgeTest, ConcurrentRequestsCoalesceOneFill) {
  const std::string data(256 * 1024, 'x'); central->Put(Hash(data), data);
  std::vector<std::future<std::string>> reads;
  for (int i = 0; i < 8; ++i) reads.push_back(std::async(std::launch::async, [&] {
    auto result = Read(downstream.Channel(), Hash(data));
    EXPECT_TRUE(result.first.ok()); return result.second;
  }));
  for (auto& read : reads) EXPECT_EQ(read.get(), data);
  EXPECT_EQ(edge->fills, 1); EXPECT_EQ(edge->upstream_bytes, data.size());
}
TEST_F(EdgeTest, ForegroundPromotesSlowPrefetchAndCancellationReleasesStaging) {
  const std::string bytes(256 * 1024, 'b'); const auto digest = Hash(bytes);
  central->Put(digest, bytes);
  {
    std::jthread background([&](std::stop_token stop) {
      try { edge->Fill(digest, stop, true, 1, "prefetch-test"); }
      catch (const Error&) { /* Cancellation is expected if foreground fails. */ }
    });
    for (int i = 0; i < 100 && local->reserved_bytes() == 0; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_GT(local->reserved_bytes(), 0);
    const auto start = std::chrono::steady_clock::now();
    auto result = Read(downstream.Channel(), digest);
    EXPECT_TRUE(result.first.ok()); EXPECT_EQ(result.second, bytes);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
  }
  const std::string second(256 * 1024, 'c'); const auto other = Hash(second);
  central->Put(other, second);
  {
    std::jthread background([&](std::stop_token stop) {
      try { edge->Fill(other, stop, true, 1, "cancel-test"); }
      catch (const Error&) {}
    });
    for (int i = 0; i < 100 && local->reserved_bytes() == 0; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_GT(local->reserved_bytes(), 0);
  }
  EXPECT_EQ(local->reserved_bytes(), 0); EXPECT_FALSE(local->Contains(other));
}
TEST_F(EdgeTest, CorruptUpstreamNeverPublishesOrServesAnEdgeFill) {
  const auto digest = Hash("good"); central->Put(digest, "good");
  { std::ofstream file(root / "central/blobs/default/sha256" / digest.hash.substr(0, 2) / digest.Key()); file << "evil"; }
  auto result = Read(downstream.Channel(), digest);
  EXPECT_FALSE(result.first.ok()); EXPECT_TRUE(result.second.empty()); EXPECT_FALSE(local->Contains(digest));
}
TEST_F(EdgeTest, OversizedForegroundBlobBypassesEdge) {
  downstream.Stop(); edge.reset(); local.reset();
  StoreOptions options{root / "tiny", 2, 0}; options.upload_protection = std::chrono::milliseconds(0);
  local = std::make_unique<Store>(options); edge = std::make_unique<Edge>(*local, upstream.Channel());
  downstream.Start(edge.get()); central->Put(Hash("large"), "large");
  auto result = Read(downstream.Channel(), Hash("large"));
  EXPECT_TRUE(result.first.ok()); EXPECT_EQ(result.second, "large");
  EXPECT_EQ(edge->bypasses, 1); EXPECT_FALSE(local->Contains(Hash("large")));
}
TEST_F(EdgeTest, RolesRejectAnonymousAndReadOnlyWrites) {
  downstream.Stop(); edge.reset();
  edge = std::make_unique<Edge>(*local, upstream.Channel(), AccessPolicy{"reader", "writer"});
  downstream.Start(edge.get());
  auto capabilities = re::Capabilities::NewStub(downstream.Channel());
  re::GetCapabilitiesRequest request; request.set_instance_name("default"); re::ServerCapabilities response;
  grpc::ClientContext anonymous;
  EXPECT_EQ(capabilities->GetCapabilities(&anonymous, request, &response).error_code(), grpc::UNAUTHENTICATED);
  grpc::ClientContext reader; reader.AddMetadata("authorization", "Bearer reader");
  EXPECT_TRUE(capabilities->GetCapabilities(&reader, request, &response).ok());
  auto cas = re::ContentAddressableStorage::NewStub(downstream.Channel());
  re::BatchUpdateBlobsRequest write; write.set_instance_name("default"); re::BatchUpdateBlobsResponse written;
  grpc::ClientContext denied; denied.AddMetadata("authorization", "Bearer reader");
  EXPECT_EQ(cas->BatchUpdateBlobs(&denied, write, &written).error_code(), grpc::PERMISSION_DENIED);
  grpc::ClientContext writer; writer.AddMetadata("authorization", "Bearer writer");
  EXPECT_TRUE(cas->BatchUpdateBlobs(&writer, write, &written).ok());
}
TEST_F(EdgeTest, ObservationsRequireWriterAreIdempotentAndFreezeDuringTrials) {
  const auto action = Hash("compile"); central->PutAction(action, "result", {});
  Control control_service(*central, AccessPolicy{"reader", "writer"}, true);
  Server control_server; control_server.Start(nullptr, &control_service);
  auto client = control::Control::NewStub(control_server.Channel());
  control::ObservationReport report;
  auto* observation = report.add_observations(); observation->set_observation_id("run:compile");
  observation->mutable_action_digest()->set_hash(action.hash);
  observation->mutable_action_digest()->set_size_bytes(action.size);
  observation->set_execution_seconds(2.5);
  control::ObservationReply response;
  grpc::ClientContext denied; denied.AddMetadata("authorization", "Bearer reader");
  EXPECT_EQ(client->SubmitObservations(&denied, report, &response).error_code(), grpc::PERMISSION_DENIED);
  grpc::ClientContext writer; writer.AddMetadata("authorization", "Bearer writer");
  EXPECT_TRUE(client->SubmitObservations(&writer, report, &response).ok()); EXPECT_EQ(response.accepted(), 1);
  grpc::ClientContext duplicate; duplicate.AddMetadata("authorization", "Bearer writer");
  EXPECT_TRUE(client->SubmitObservations(&duplicate, report, &response).ok()); EXPECT_EQ(response.duplicate(), 1);
  Control frozen(*central, {}, false); Server frozen_server; frozen_server.Start(nullptr, &frozen);
  auto frozen_client = control::Control::NewStub(frozen_server.Channel()); grpc::ClientContext trial;
  EXPECT_EQ(frozen_client->SubmitObservations(&trial, report, &response).error_code(), grpc::FAILED_PRECONDITION);
}
TEST_F(EdgeTest, RunsUseDedicatedListenersAndOnlySuccessfulMatchingTracesWarm) {
  Runs runs(*local, {}, upstream.Channel(), {}, "127.0.0.1", grpc::InsecureServerCredentials(),
            16 * 1024 * 1024, 12500000);
  Server control_server; control_server.Start(nullptr, &runs);
  auto control = control::Control::NewStub(control_server.Channel());
  control::BeginRunRequest begin;
  begin.set_run_id("00000000-0000-4000-8000-000000000001");
  begin.set_repository("fixture"); begin.add_targets("//:demo"); begin.set_platform("linux");
  begin.set_toolchain("clang18"); begin.set_configuration("debug"); begin.set_commit("first");
  central->Put(Hash("artifact"), "artifact");
  grpc::ClientContext start; control::RunReply started;
  ASSERT_TRUE(control->BeginRun(&start, begin, &started).ok());
  auto channel = grpc::CreateChannel(started.cache_endpoint(), grpc::InsecureChannelCredentials());
  EXPECT_TRUE(Read(channel, Hash("artifact")).first.ok());
  control::BeginRunRequest conflicting = begin; conflicting.set_run_id("00000000-0000-4000-8000-000000000099");
  grpc::ClientContext conflict; control::RunReply ignored;
  EXPECT_EQ(control->BeginRun(&conflict, conflicting, &ignored).error_code(), grpc::RESOURCE_EXHAUSTED);
  grpc::ClientContext finish; control::EndRunRequest end; end.set_run_id(begin.run_id()); end.set_success(true);
  control::RunReply finished; ASSERT_TRUE(control->EndRun(&finish, end, &finished).ok());
  EXPECT_EQ(finished.demand_bytes(), 8);
  // Force eviction between runs without changing the trace. No active readers remain.
  const std::string pressure(16 * 1024 * 1024, 'p'); local->Put(Hash(pressure), pressure);
  ASSERT_FALSE(local->Contains(Hash("artifact")));
  begin.set_run_id("00000000-0000-4000-8000-000000000002"); begin.set_commit("second"); begin.set_prefetch(true);
  grpc::ClientContext again; control::RunReply next;
  ASSERT_TRUE(control->BeginRun(&again, begin, &next).ok());
  bool warmed = false;
  for (int i = 0; i < 100; ++i) {
    if (local->Contains(Hash("artifact"))) { warmed = true; break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(warmed);
  channel = grpc::CreateChannel(next.cache_endpoint(), grpc::InsecureChannelCredentials());
  EXPECT_TRUE(Read(channel, Hash("artifact")).first.ok());
  end.set_run_id(begin.run_id()); end.set_success(false);
  grpc::ClientContext stop; control::RunReply stopped;
  EXPECT_TRUE(control->EndRun(&stop, end, &stopped).ok());
  EXPECT_EQ(stopped.prefetch_upstream_bytes(), 8); EXPECT_EQ(stopped.prefetched_used_bytes(), 8);
  grpc::ClientContext retry; control::RunReply retried;
  EXPECT_TRUE(control->EndRun(&retry, end, &retried).ok());
  EXPECT_EQ(retried.SerializeAsString(), stopped.SerializeAsString());
}
}
}

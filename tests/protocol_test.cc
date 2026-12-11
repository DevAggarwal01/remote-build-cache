#include "protocol/services.h"

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <array>

namespace rbc {
namespace {
void Set(re::Digest* to, const Digest& from) {
  to->set_hash(from.hash); to->set_size_bytes(from.size);
}
std::string ResourceName(const Digest& digest, bool upload = false) {
  return std::string(upload ? "default/uploads/test-upload/blobs/" : "default/blobs/") +
         digest.hash + "/" + std::to_string(digest.size);
}
class ProtocolTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::array<char, 64> pattern{};
    const auto name = (std::filesystem::temp_directory_path() / "rbc-rpc-XXXXXX").string();
    std::copy(name.begin(), name.end(), pattern.begin());
    const auto* path = ::mkdtemp(pattern.data());
    ASSERT_NE(path, nullptr);
    root = path;
    store = std::make_unique<Store>(StoreOptions{root, 16 * 1024 * 1024, 0});
    services = std::make_unique<Services>(*store);
    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    services->Register(builder);
    server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);
    auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
    actions = re::ActionCache::NewStub(channel);
    cas = re::ContentAddressableStorage::NewStub(channel);
    capabilities = re::Capabilities::NewStub(channel);
    stream = bs::ByteStream::NewStub(channel);
  }
  void TearDown() override {
    if (server) { server->Shutdown(); server->Wait(); }
    services.reset(); store.reset();
    std::filesystem::remove_all(root);
  }
  std::filesystem::path root;
  std::unique_ptr<Store> store;
  std::unique_ptr<Services> services;
  std::unique_ptr<grpc::Server> server;
  std::unique_ptr<re::ActionCache::Stub> actions;
  std::unique_ptr<re::ContentAddressableStorage::Stub> cas;
  std::unique_ptr<re::Capabilities::Stub> capabilities;
  std::unique_ptr<bs::ByteStream::Stub> stream;
};

TEST_F(ProtocolTest, AdvertisesSupportedCapabilitiesAndRejectsUnknownInstances) {
  grpc::ClientContext context;
  re::GetCapabilitiesRequest request; request.set_instance_name("default");
  re::ServerCapabilities response;
  ASSERT_TRUE(capabilities->GetCapabilities(&context, request, &response).ok());
  EXPECT_TRUE(response.cache_capabilities().action_cache_update_capabilities().update_enabled());
  EXPECT_EQ(response.cache_capabilities().digest_functions(0), re::DigestFunction::SHA256);
  grpc::ClientContext bad;
  request.set_instance_name("../../outside");
  EXPECT_EQ(capabilities->GetCapabilities(&bad, request, &response).error_code(), grpc::INVALID_ARGUMENT);
}
TEST_F(ProtocolTest, BatchOperationsReportEachItemsStatus) {
  re::BatchUpdateBlobsRequest request; request.set_instance_name("default");
  auto* good = request.add_requests(); Set(good->mutable_digest(), Hash("good")); good->set_data("good");
  auto* bad = request.add_requests(); Set(bad->mutable_digest(), Hash("other")); bad->set_data("wrong");
  re::BatchUpdateBlobsResponse response;
  grpc::ClientContext context;
  ASSERT_TRUE(cas->BatchUpdateBlobs(&context, request, &response).ok());
  ASSERT_EQ(response.responses_size(), 2);
  EXPECT_EQ(response.responses(0).status().code(), 0);
  EXPECT_EQ(response.responses(1).status().code(), grpc::INVALID_ARGUMENT);
  re::BatchReadBlobsRequest reads; reads.set_instance_name("default");
  Set(reads.add_digests(), Hash("good")); Set(reads.add_digests(), Hash("other"));
  reads.add_digests()->set_hash("bad-hash");
  re::BatchReadBlobsResponse blobs;
  grpc::ClientContext read_context;
  ASSERT_TRUE(cas->BatchReadBlobs(&read_context, reads, &blobs).ok());
  EXPECT_EQ(blobs.responses(0).data(), "good");
  EXPECT_EQ(blobs.responses(1).status().code(), grpc::NOT_FOUND);
  EXPECT_EQ(blobs.responses(2).status().code(), grpc::INVALID_ARGUMENT);
}
TEST_F(ProtocolTest, UploadResumesAndRangeReadReturnsExactBytes) {
  const auto digest = Hash("hello world");
  const auto name = ResourceName(digest, true);
  {
    grpc::ClientContext context;
    bs::WriteResponse response;
    auto writer = stream->Write(&context, &response);
    bs::WriteRequest request; request.set_resource_name(name); request.set_data("hello ");
    ASSERT_TRUE(writer->Write(request)); writer->WritesDone();
    EXPECT_EQ(writer->Finish().error_code(), grpc::ABORTED);
  }
  {
    grpc::ClientContext context;
    bs::QueryWriteStatusRequest request; request.set_resource_name(name);
    bs::QueryWriteStatusResponse response;
    ASSERT_TRUE(stream->QueryWriteStatus(&context, request, &response).ok());
    EXPECT_EQ(response.committed_size(), 6); EXPECT_FALSE(response.complete());
  }
  {
    grpc::ClientContext context;
    bs::WriteResponse response;
    auto writer = stream->Write(&context, &response);
    bs::WriteRequest request; request.set_resource_name(name); request.set_write_offset(6);
    request.set_data("world"); request.set_finish_write(true);
    ASSERT_TRUE(writer->Write(request)); writer->WritesDone();
    ASSERT_TRUE(writer->Finish().ok()); EXPECT_EQ(response.committed_size(), 11);
  }
  grpc::ClientContext context;
  bs::ReadRequest request; request.set_resource_name(ResourceName(digest));
  request.set_read_offset(6); request.set_read_limit(3);
  auto reader = stream->Read(&context, request);
  bs::ReadResponse response;
  std::string bytes;
  while (reader->Read(&response)) bytes += response.data();
  ASSERT_TRUE(reader->Finish().ok()); EXPECT_EQ(bytes, "wor");
}
TEST_F(ProtocolTest, ActionResultsRequireDependenciesAndSupportInlineLogs) {
  const auto action = Hash("action");
  re::UpdateActionResultRequest request; request.set_instance_name("default");
  Set(request.mutable_action_digest(), action);
  auto* file = request.mutable_action_result()->add_output_files(); file->set_path("obj/main.o");
  Set(file->mutable_digest(), Hash("object"));
  request.mutable_action_result()->set_stdout_raw("compiler log");
  re::ActionResult response;
  grpc::ClientContext missing;
  EXPECT_EQ(actions->UpdateActionResult(&missing, request, &response).error_code(), grpc::FAILED_PRECONDITION);
  EXPECT_FALSE(store->GetAction(action));
  store->Put(Hash("object"), "object");
  grpc::ClientContext update;
  ASSERT_TRUE(actions->UpdateActionResult(&update, request, &response).ok());
  EXPECT_TRUE(response.stdout_raw().empty()); EXPECT_TRUE(response.has_stdout_digest());
  re::GetActionResultRequest lookup; lookup.set_instance_name("default");
  Set(lookup.mutable_action_digest(), action); lookup.set_inline_stdout(true);
  lookup.add_inline_output_files("obj/main.o");
  grpc::ClientContext hit;
  ASSERT_TRUE(actions->GetActionResult(&hit, lookup, &response).ok());
  EXPECT_EQ(response.stdout_raw(), "compiler log");
  EXPECT_EQ(response.output_files(0).contents(), "object");
  EXPECT_EQ(services->action_hits, 1);
}
TEST_F(ProtocolTest, TreeDependenciesIncludeNestedFilesAndRejectMissingChildren) {
  re::Tree tree;
  auto* child = tree.add_children();
  auto* file = child->add_files(); file->set_name("value.txt"); Set(file->mutable_digest(), Hash("value"));
  auto* link = tree.mutable_root()->add_directories(); link->set_name("child");
  Set(link->mutable_digest(), Hash(child->SerializeAsString()));
  const auto data = tree.SerializeAsString();
  store->Put(Hash(data), data);
  re::UpdateActionResultRequest request; request.set_instance_name("default");
  Set(request.mutable_action_digest(), Hash("tree-action"));
  auto* directory = request.mutable_action_result()->add_output_directories(); directory->set_path("generated");
  Set(directory->mutable_tree_digest(), Hash(data));
  re::ActionResult response;
  grpc::ClientContext missing;
  EXPECT_EQ(actions->UpdateActionResult(&missing, request, &response).error_code(), grpc::FAILED_PRECONDITION);
  store->Put(Hash("value"), "value");
  grpc::ClientContext good;
  EXPECT_TRUE(actions->UpdateActionResult(&good, request, &response).ok());
  tree.clear_children();
  const auto bad_data = tree.SerializeAsString(); store->Put(Hash(bad_data), bad_data);
  Set(directory->mutable_tree_digest(), Hash(bad_data));
  grpc::ClientContext bad;
  EXPECT_EQ(actions->UpdateActionResult(&bad, request, &response).error_code(), grpc::INVALID_ARGUMENT);
}
TEST_F(ProtocolTest, InvalidFinalHashNeverBecomesVisible) {
  const auto digest = Hash("right");
  grpc::ClientContext context;
  bs::WriteResponse response;
  auto writer = stream->Write(&context, &response);
  bs::WriteRequest request; request.set_resource_name(ResourceName(digest, true));
  request.set_data("wrong"); request.set_finish_write(true);
  ASSERT_TRUE(writer->Write(request)); writer->WritesDone();
  EXPECT_EQ(writer->Finish().error_code(), grpc::INVALID_ARGUMENT);
  EXPECT_FALSE(store->Contains(digest)); EXPECT_EQ(store->reserved_bytes(), 0);
}
TEST_F(ProtocolTest, RootDirectoryEncodingAndGetTreeSupportTheWholeWorkingDirectory) {
  store->Put(Hash("value"), "value");
  re::Directory root_directory;
  auto* file = root_directory.add_files(); file->set_name("value.txt");
  Set(file->mutable_digest(), Hash("value"));
  const auto bytes = root_directory.SerializeAsString();
  store->Put(Hash(bytes), bytes);
  re::UpdateActionResultRequest update; update.set_instance_name("default");
  Set(update.mutable_action_digest(), Hash("directory-action"));
  auto* output = update.mutable_action_result()->add_output_directories();
  output->set_path("");  // The protocol permits an empty directory output path.
  Set(output->mutable_root_directory_digest(), Hash(bytes));
  grpc::ClientContext update_context;
  re::ActionResult result;
  ASSERT_TRUE(actions->UpdateActionResult(&update_context, update, &result).ok());
  re::GetTreeRequest request; request.set_instance_name("default");
  Set(request.mutable_root_digest(), Hash(bytes));
  grpc::ClientContext context;
  auto reader = cas->GetTree(&context, request);
  re::GetTreeResponse response;
  int directories = 0;
  while (reader->Read(&response)) {
    directories += response.directories_size();
    EXPECT_EQ(response.directories(0).files(0).name(), "value.txt");
  }
  EXPECT_TRUE(reader->Finish().ok()); EXPECT_EQ(directories, 1);
}
TEST_F(ProtocolTest, StatusQueriesDoNotWaitForAnOpenUploadStreamToFinish) {
  const auto digest = Hash("hello world");
  const auto name = ResourceName(digest, true);
  grpc::ClientContext write_context;
  bs::WriteResponse write_response;
  auto writer = stream->Write(&write_context, &write_response);
  bs::WriteRequest first; first.set_resource_name(name); first.set_data("hello ");
  ASSERT_TRUE(writer->Write(first));
  bool observed = false;
  for (int i = 0; i < 20; ++i) {
    grpc::ClientContext query_context;
    query_context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(1));
    bs::QueryWriteStatusRequest query; query.set_resource_name(name);
    bs::QueryWriteStatusResponse status;
    const auto result = stream->QueryWriteStatus(&query_context, query, &status);
    if (result.ok() && status.committed_size() == 6) { observed = true; break; }
    if (result.error_code() != grpc::NOT_FOUND && !result.ok()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(observed);
  bs::WriteRequest last; last.set_write_offset(6); last.set_data("world"); last.set_finish_write(true);
  EXPECT_TRUE(writer->Write(last)); writer->WritesDone();
  EXPECT_TRUE(writer->Finish().ok());
}
}  // namespace
}  // namespace rbc

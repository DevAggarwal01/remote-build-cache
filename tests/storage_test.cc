#include "storage/store.h"

#include <gtest/gtest.h>
#include <unistd.h>
#include <sys/wait.h>

#include <array>
#include <barrier>
#include <future>
#include <fstream>

namespace rbc {
namespace {
class StorageTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::array<char, 64> pattern{};
    const std::string name = (std::filesystem::temp_directory_path() / "rbc-test-XXXXXX").string();
    std::copy(name.begin(), name.end(), pattern.begin());
    const auto* path = ::mkdtemp(pattern.data());
    ASSERT_NE(path, nullptr);
    root = path;
  }
  void TearDown() override { std::filesystem::remove_all(root); }
  StoreOptions Options(std::uint64_t budget = 1024 * 1024) { return {root, budget, 0}; }
  StoreOptions LruOptions(std::uint64_t budget) {
    auto options = Options(budget);
    options.read_grace = std::chrono::milliseconds(0);
    options.upload_protection = std::chrono::milliseconds(0);
    options.clock_ms = [&] { return clock; };
    return options;
  }
  std::int64_t clock = 1000;
  std::filesystem::path root;
};

TEST_F(StorageTest, PublishedBytesAndActionSurviveReopening) {
  const auto blob = Hash("object file");
  const auto action = Hash("compile command and inputs");
  {
    Store store(Options());
    store.Put(blob, "object file");
    store.PutAction(action, std::string("result\0binary", 13), {blob, blob});
    EXPECT_EQ(store.Read(blob), "object file");
    EXPECT_EQ(store.used_bytes(), 11);
  }
  Store reopened(Options());
  EXPECT_EQ(reopened.Read(blob), "object file");
  EXPECT_EQ(reopened.GetAction(action), std::string("result\0binary", 13));
  EXPECT_EQ(reopened.used_bytes(), 11);
}
TEST_F(StorageTest, ScrubRefusesPinnedReaders) {
  Store store(Options());
  const auto blob = Hash("good"), action = Hash("compile");
  store.Put(blob, "good"); store.PutAction(action, "result", {blob});
  auto reader = store.Open(blob);
  EXPECT_THROW(store.Scrub(), Error);
}
TEST_F(StorageTest, ScrubRemovesCorruptionAndMetadataQuotaPreservesPreviousResults) {
  auto options = Options(); options.max_actions = 1; options.max_dependencies = 1;
  Store store(options);
  const auto blob = Hash("good"), action = Hash("compile");
  store.Put(blob, "good"); store.PutAction(action, "result", {blob});
  EXPECT_THROW(store.PutAction(Hash("second"), "no", {}), Error);
  store.Put(Hash("next"), "next");
  EXPECT_THROW(store.PutAction(action, "no", {blob, Hash("next")}), Error);
  EXPECT_EQ(store.GetAction(action), "result");
  {
    std::ofstream bytes(root / "blobs/default/sha256" / blob.hash.substr(0, 2) / blob.Key());
    bytes << "evil";
  }
  EXPECT_EQ(store.Scrub(), 1);
  EXPECT_FALSE(store.Contains(blob)); EXPECT_FALSE(store.GetAction(action));
  EXPECT_EQ(store.Scrub(), 0);
  store.Put(blob, "good"); EXPECT_EQ(store.Read(blob), "good");
}
TEST_F(StorageTest, CostPolicyKeepsExpensiveOldActionAndDeduplicatesObservations) {
  auto options = LruOptions(10);
  options.cost_aware = true;
  Store store(options);
  const auto expensive = Hash("expensive"), cheap = Hash("cheap");
  store.Put(Hash("aaaaa"), "aaaaa");
  store.PutAction(expensive, "expensive", {Hash("aaaaa")});
  EXPECT_TRUE(store.Observe(expensive, "run:expensive", 100));
  EXPECT_FALSE(store.Observe(expensive, "run:expensive", 0));
  ++clock;
  store.Put(Hash("bbbbb"), "bbbbb");
  store.PutAction(cheap, "cheap", {Hash("bbbbb")});
  store.Observe(cheap, "run:cheap", .001);
  store.Put(Hash("ccccc"), "ccccc");
  EXPECT_TRUE(store.GetAction(expensive));
  EXPECT_FALSE(store.GetAction(cheap));
  EXPECT_EQ(store.used_bytes(), 10);
  EXPECT_THROW(store.Observe(expensive, "bad", -1), Error);
  EXPECT_THROW(store.Observe(Hash("missing"), "missing", 1), Error);
}
TEST_F(StorageTest, UnknownCostsFallBackToLruAndSmallerRestartBudgetIsEnforced) {
  const auto first = Hash("first"), second = Hash("second");
  auto options = LruOptions(10); options.cost_aware = true;
  {
    Store store(options);
    store.Put(Hash("aaaaa"), "aaaaa"); store.PutAction(first, "first", {Hash("aaaaa")});
    ++clock;
    store.Put(Hash("bbbbb"), "bbbbb"); store.PutAction(second, "second", {Hash("bbbbb")});
    store.Put(Hash("ccccc"), "ccccc");
    EXPECT_FALSE(store.GetAction(first)); EXPECT_TRUE(store.GetAction(second));
  }
  options.budget_bytes = 5;
  Store reopened(options);
  EXPECT_LE(reopened.used_bytes(), 5);
}
TEST_F(StorageTest, CostPolicyReclaimsSharedGroupsAndFallsBackWithoutCosts) {
  auto options = LruOptions(10);
  options.cost_aware = true;
  Store store(options);
  store.Put(Hash("aaaaa"), "aaaaa");
  store.PutAction(Hash("a"), "a", {Hash("aaaaa")});
  store.PutAction(Hash("b"), "b", {Hash("aaaaa")});
  store.Observe(Hash("a"), "a", .01);
  store.Observe(Hash("b"), "b", .01);
  ++clock;
  store.Put(Hash("bbbbb"), "bbbbb");
  store.PutAction(Hash("c"), "c", {Hash("bbbbb")});
  store.Observe(Hash("c"), "c", 100);
  store.Put(Hash("ccccc"), "ccccc");
  EXPECT_FALSE(store.GetAction(Hash("a")));
  EXPECT_FALSE(store.GetAction(Hash("b")));
  EXPECT_TRUE(store.GetAction(Hash("c")));
  ++clock;
  store.PutAction(Hash("d"), "d", {Hash("ccccc")});
  // Known expensive action is a valid cost candidate; unknown d is not scored as zero.
  store.Put(Hash("ddddd"), "ddddd");
  EXPECT_TRUE(store.GetAction(Hash("d")));
}
TEST_F(StorageTest, IncompleteAndInvalidUploadsStayInvisibleAndReleaseReservations) {
  Store store(Options());
  const auto digest = Hash("hello");
  {
    auto upload = store.Begin(digest);
    upload->Append(0, "he");
    EXPECT_THROW(upload->Finish(), Error);
    EXPECT_FALSE(store.Contains(digest));
    EXPECT_EQ(store.reserved_bytes(), 5);
    EXPECT_THROW(upload->Append(0, "wrong offset"), Error);
    upload->Append(2, "llo");
    upload->Finish();
  }
  EXPECT_EQ(store.reserved_bytes(), 0);
  const auto other = Hash("world");
  {
    auto upload = store.Begin(other);
    upload->Append(0, "wrong");
    EXPECT_THROW(upload->Finish(), Error);
  }
  EXPECT_FALSE(store.Contains(other));
  EXPECT_EQ(store.reserved_bytes(), 0);
  EXPECT_EQ(store.used_bytes(), 5);
}
TEST_F(StorageTest, ConcurrentDuplicateUploadsPublishOneCopy) {
  Store store(Options());
  const std::string contents(8192, 'x');
  const auto digest = Hash(contents);
  std::vector<std::future<void>> futures;
  for (int i = 0; i < 8; ++i)
    futures.push_back(std::async(std::launch::async, [&] { store.Put(digest, contents); }));
  for (auto& future : futures) future.get();
  EXPECT_EQ(store.Read(digest), contents);
  EXPECT_EQ(store.used_bytes(), contents.size());
  EXPECT_EQ(store.reserved_bytes(), 0);
}
TEST_F(StorageTest, BudgetIncludesEntireStagingReservation) {
  Store store(Options(10));
  auto upload = store.Begin(Hash("12345678"));
  EXPECT_THROW(store.Begin(Hash("abc")), Error);
  upload.reset();
  store.Put(Hash("abc"), "abc");
  EXPECT_EQ(store.used_bytes(), 3);
  EXPECT_THROW(store.Begin(Hash("12345678")), Error);
}
TEST_F(StorageTest, ActionReplacementIsAtomicAndRequiresAllDependencies) {
  Store store(Options());
  const auto action = Hash("action");
  const auto first = Hash("first");
  store.Put(first, "first");
  store.PutAction(action, "old", {first});
  EXPECT_THROW(store.PutAction(action, "new", {Hash("missing")}), Error);
  EXPECT_EQ(store.GetAction(action), "old");
  store.PutAction(action, "new", {});
  EXPECT_EQ(store.GetAction(action), "new");
}
TEST_F(StorageTest, MissingDependencyMakesActionAMissAndRecoveryInvalidatesIt) {
  const auto blob = Hash("hello");
  const auto action = Hash("action");
  {
    Store store(Options());
    store.Put(blob, "hello");
    store.PutAction(action, "result", {blob});
    std::filesystem::remove(root / "blobs/default/sha256" / blob.hash.substr(0, 2) / blob.Key());
    EXPECT_FALSE(store.GetAction(action));
  }
  Store reopened(Options());
  EXPECT_FALSE(reopened.GetAction(action));
  EXPECT_EQ(reopened.used_bytes(), 0);
}
TEST_F(StorageTest, DirectoryCannotBeOpenedByTwoStores) {
  Store first(Options());
  EXPECT_THROW(Store second(Options()), Error);
}
TEST_F(StorageTest, ReuploadRepairsAMissingIndexedBlobWithoutDoubleCountingBytes) {
  Store store(Options());
  const auto blob = Hash("hello"), action = Hash("action");
  store.Put(blob, "hello"); store.PutAction(action, "result", {blob});
  std::filesystem::remove(root / "blobs/default/sha256" / blob.hash.substr(0, 2) / blob.Key());
  EXPECT_FALSE(store.GetAction(action));
  store.Put(blob, "hello");
  EXPECT_EQ(store.Read(blob), "hello"); EXPECT_EQ(store.used_bytes(), 5);
  EXPECT_EQ(store.GetAction(action), "result");
}
TEST_F(StorageTest, RejectsMalformedDigestsAndSymlinkBlobFiles) {
  Store store(Options());
  EXPECT_THROW(store.Begin({"../../escape", 10}), Error);
  EXPECT_THROW(store.Begin({std::string(64, 'a'), -1}), Error);
  const auto digest = Hash("hello");
  store.Put(digest, "hello");
  const auto path = root / "blobs/default/sha256" / digest.hash.substr(0, 2) / digest.Key();
  std::filesystem::remove(path);
  std::filesystem::create_symlink(root / "index.sqlite", path);
  EXPECT_FALSE(store.Contains(digest));
  EXPECT_THROW(store.Open(digest), Error);
}
TEST_F(StorageTest, EmptyBlobAndIndependentOffsetReaders) {
  Store store(Options());
  store.Put(Hash(""), "");
  EXPECT_EQ(store.Read(Hash("")), "");
  store.PutAction(Hash("empty result"), std::string_view{}, {});
  ASSERT_TRUE(store.GetAction(Hash("empty result")));
  EXPECT_EQ(*store.GetAction(Hash("empty result")), "");
  const auto digest = Hash("abcdef");
  store.Put(digest, "abcdef");
  auto first = store.Open(digest);
  auto second = store.Open(digest);
  first.Seek(3);
  EXPECT_EQ(first.Read(9), "def");
  EXPECT_EQ(second.Read(2), "ab");
}
TEST_F(StorageTest, AbruptProcessExitPreservesAcknowledgedDataAndDiscardsStaging) {
  const auto completed = Hash("completed");
  const auto incomplete = Hash("incomplete");
  const auto action = Hash("action");
  const auto pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    try {
      Store store(Options());
      store.Put(completed, "completed");
      store.PutAction(action, "result", {completed});
      auto upload = store.Begin(incomplete);
      upload->Append(0, "in");
      ::_exit(0);  // Deliberately bypass destructors and SQLite's normal close path.
    } catch (...) { ::_exit(1); }
  }
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  Store recovered(Options());
  EXPECT_EQ(recovered.Read(completed), "completed");
  EXPECT_EQ(recovered.GetAction(action), "result");
  EXPECT_FALSE(recovered.Contains(incomplete));
  EXPECT_TRUE(std::filesystem::is_empty(root / "staging"));
  EXPECT_EQ(recovered.reserved_bytes(), 0);
}
TEST_F(StorageTest, RecoveryAtPublicationCrashBoundariesNeverExposesPartialBytes) {
  const auto blob = Hash("complete object");
  for (const auto point : {PublicationPoint::file_synced, PublicationPoint::file_renamed,
                           PublicationPoint::metadata_committed}) {
    auto options = Options();
    options.root /= std::to_string(static_cast<int>(point));
    const auto pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      options.publication_observer = [&](PublicationPoint reached, const Digest& digest) {
        if (reached == point && digest == blob) ::_exit(0);
      };
      try { Store store(options); store.Put(blob, "complete object"); }
      catch (...) { ::_exit(2); }
      ::_exit(3);  // A zero exit proves the selected boundary was reached.
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    Store recovered(options);
    if (point == PublicationPoint::metadata_committed) {
      EXPECT_TRUE(recovered.Contains(blob));
      EXPECT_EQ(recovered.Read(blob), "complete object");
    } else {
      EXPECT_FALSE(recovered.Contains(blob));
      EXPECT_EQ(recovered.used_bytes(), 0);
    }
    EXPECT_TRUE(std::filesystem::is_empty(options.root / "staging"));
    recovered.Put(blob, "complete object");
    EXPECT_EQ(recovered.Read(blob), "complete object");
  }
}
TEST_F(StorageTest, LruEvictsOldActionsWithoutRemovingBlobsSharedBySurvivors) {
  Store store(LruOptions(6));
  const auto shared = Hash("xxxx"), unique = Hash("aa");
  const auto old = Hash("old action"), newer = Hash("new action");
  store.Put(shared, "xxxx"); store.Put(unique, "aa");
  store.PutAction(old, "old", {shared, unique});
  ++clock; store.PutAction(newer, "new", {shared});
  store.Put(Hash("zz"), "zz");
  EXPECT_FALSE(store.GetAction(old));
  EXPECT_EQ(store.GetAction(newer), "new");
  EXPECT_TRUE(store.Contains(shared)); EXPECT_FALSE(store.Contains(unique));
  EXPECT_EQ(store.used_bytes(), 6); EXPECT_EQ(store.evicted_actions(), 1);
}
TEST_F(StorageTest, SharedOnlyActionsCanRequireMultipleVictimsToFreeAnyBytes) {
  Store store(LruOptions(4));
  const auto shared = Hash("xxxx");
  store.Put(shared, "xxxx");
  store.PutAction(Hash("A"), "A", {shared});
  ++clock; store.PutAction(Hash("B"), "B", {shared});
  store.Put(Hash("yyyy"), "yyyy");
  EXPECT_EQ(store.evicted_actions(), 2);
  EXPECT_FALSE(store.Contains(shared)); EXPECT_EQ(store.used_bytes(), 4);
}
TEST_F(StorageTest, UsableLookupProtectsDelayedReadsUntilGraceExpires) {
  auto options = LruOptions(4);
  options.read_grace = std::chrono::milliseconds(100);
  Store store(options);
  const auto blob = Hash("xxxx"), action = Hash("action");
  store.Put(blob, "xxxx"); store.PutAction(action, "result", {blob});
  EXPECT_EQ(store.GetAction(action), "result");
  clock += 99;
  EXPECT_THROW(store.Put(Hash("yyyy"), "yyyy"), Error);
  EXPECT_EQ(store.Read(blob), "xxxx");
  clock += 2;
  store.Put(Hash("yyyy"), "yyyy");
  EXPECT_FALSE(store.GetAction(action)); EXPECT_FALSE(store.Contains(blob));
}
TEST_F(StorageTest, OpenReadersPinBytesUntilTheirDescriptorsClose) {
  Store store(LruOptions(4));
  const auto blob = Hash("xxxx");
  store.Put(blob, "xxxx"); store.PutAction(Hash("action"), "result", {blob});
  {
    auto reader = store.Open(blob);
    EXPECT_THROW(store.Put(Hash("yyyy"), "yyyy"), Error);
    EXPECT_EQ(reader.Read(4), "xxxx"); EXPECT_EQ(store.used_bytes(), 4);
  }
  store.Put(Hash("yyyy"), "yyyy");
  EXPECT_FALSE(store.Contains(blob)); EXPECT_EQ(store.used_bytes(), 4);
}
TEST_F(StorageTest, ConcurrentReadPinsSurviveRepeatedEvictionPressure) {
  Store store(LruOptions(4096));
  const std::string bytes(4096, 'x');
  const std::string replacement(4096, 'y');
  const auto blob = Hash(bytes);
  store.Put(blob, bytes); store.PutAction(Hash("action"), "result", {blob});
  {
    auto pinned = store.Open(blob);
    std::barrier start(2);
    auto writer = std::async(std::launch::async, [&] {
      start.arrive_and_wait();
      for (int i = 0; i < 20; ++i) {
        try { store.Put(Hash(replacement), replacement); return false; }
        catch (const Error& error) { if (error.code != ErrorCode::capacity) throw; }
      }
      return true;
    });
    start.arrive_and_wait();
    for (int i = 0; i < 20; ++i) EXPECT_EQ(store.Read(blob), bytes);
    EXPECT_TRUE(writer.get());
    EXPECT_EQ(pinned.Read(bytes.size()), bytes);
  }
  store.Put(Hash(replacement), replacement);
  EXPECT_FALSE(store.Contains(blob));
}
TEST_F(StorageTest, OrphansAreReclaimedBeforeReferencedActions) {
  Store store(LruOptions(7));
  store.Put(Hash("keep"), "keep"); store.PutAction(Hash("action"), "result", {Hash("keep")});
  store.Put(Hash("old"), "old");
  store.Put(Hash("new"), "new");
  EXPECT_FALSE(store.Contains(Hash("old")));
  EXPECT_EQ(store.GetAction(Hash("action")), "result");
  EXPECT_EQ(store.evicted_actions(), 0); EXPECT_EQ(store.used_bytes(), 7);
}
TEST_F(StorageTest, UploadsRemainProtectedBeforeTheirActionResultArrives) {
  auto options = LruOptions(3);
  options.upload_protection = std::chrono::milliseconds(100);
  Store store(options);
  store.Put(Hash("old"), "old");
  EXPECT_THROW(store.Put(Hash("new"), "new"), Error);
  clock += 101;
  store.Put(Hash("new"), "new");
  EXPECT_FALSE(store.Contains(Hash("old"))); EXPECT_EQ(store.used_bytes(), 3);
}
TEST_F(StorageTest, RecencyUpdatesChangeTheLruVictimAfterProtectionExpires) {
  Store store(LruOptions(8));
  store.Put(Hash("aaaa"), "aaaa"); store.PutAction(Hash("A"), "A", {Hash("aaaa")});
  ++clock;
  store.Put(Hash("bbbb"), "bbbb"); store.PutAction(Hash("B"), "B", {Hash("bbbb")});
  ++clock; ASSERT_TRUE(store.GetAction(Hash("A")));
  store.Put(Hash("cccc"), "cccc");
  EXPECT_TRUE(store.GetAction(Hash("A"))); EXPECT_FALSE(store.GetAction(Hash("B")));
}
TEST_F(StorageTest, RestartFinishesInterruptedDeletionsBeforeRepublishingSameDigest) {
  const auto blob = Hash("xxxx");
  for (const auto point : {DeletionPoint::marked, DeletionPoint::unlinked}) {
    auto options = LruOptions(4);
    options.root /= std::to_string(static_cast<int>(point));
    const auto pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      options.deletion_observer = [&](DeletionPoint reached, const Digest& digest) {
        if (reached == point && digest == blob) ::_exit(0);
      };
      try {
        Store store(options);
        store.Put(blob, "xxxx"); store.PutAction(Hash("A"), "A", {blob});
        store.Put(Hash("yyyy"), "yyyy");
      } catch (...) { ::_exit(2); }
      ::_exit(3);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status)); ASSERT_EQ(WEXITSTATUS(status), 0);
    Store recovered(options);
    EXPECT_FALSE(recovered.Contains(blob)); EXPECT_FALSE(recovered.GetAction(Hash("A")));
    EXPECT_EQ(recovered.used_bytes(), 0);
    recovered.Put(blob, "xxxx"); EXPECT_EQ(recovered.Read(blob), "xxxx");
  }
}
}  // namespace
}  // namespace rbc

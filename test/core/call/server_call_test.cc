// Copyright 2024 gRPC authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "src/core/call/server_call.h"

#include <grpc/compression.h>
#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/impl/propagation_bits.h>
#include <grpc/status.h>
#include <grpc/support/time.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "src/core/channelz/channelz.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/promise/promise.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/surface/call.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/sync.h"
#include "src/core/util/time.h"
#include "test/core/call/batch_builder.h"
#include "test/core/call/yodel/yodel_test.h"
#include "test/core/end2end/cq_verifier.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

namespace {
const absl::string_view kDefaultPath = "/foo/bar";

// Minimal Call subclass acting as a child of ServerCall via Call's parent/child
// publication contract, independent of Call-V1/LegacyChannel.
class FakeChildCall final : public Call {
 public:
  FakeChildCall(Call* parent, uint32_t propagation_mask,
                RefCountedPtr<Arena> arena)
      : Call(/*is_client=*/true, Timestamp::InfFuture(), std::move(arena)) {
    SourceConstructed();
    GRPC_CHECK_OK(InitParent(parent, propagation_mask));
    PublishToParent(parent);
  }

  ~FakeChildCall() override {
    Unpublish();
    SourceDestructing();
  }

  void Unpublish() {
    if (!unpublished_.exchange(true, std::memory_order_acq_rel)) {
      MaybeUnpublishFromParent();
    }
  }

  std::optional<absl::Status> cancel_status() const {
    MutexLock lock(mu_);
    return cancel_status_;
  }

  bool Completed() override { return false; }
  void CancelWithError(grpc_error_handle error) override {
    MutexLock lock(mu_);
    cancel_status_ = std::move(error);
  }
  void SetCompletionQueue(grpc_completion_queue*) override {
    GRPC_CHECK(false);
  }
  char* GetPeer() override {
    GRPC_CHECK(false);
    return nullptr;
  }
  char* GetLocalAddress() override {
    GRPC_CHECK(false);
    return nullptr;
  }
  grpc_call_error StartBatch(const grpc_op*, size_t, void*, bool) override {
    GRPC_CHECK(false);
    return GRPC_CALL_ERROR;
  }
  void FailBatchImmediately(void*, bool, grpc_error_handle) override {
    GRPC_CHECK(false);
  }
  bool failed_before_recv_message() const override { return false; }
  bool is_trailers_only() const override { return false; }
  absl::string_view GetServerAuthority() const override { return ""; }
  void ExternalRef() override { refs_.fetch_add(1, std::memory_order_relaxed); }
  void ExternalUnref() override {
    if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }
  void InternalRef(const char*) override {
    refs_.fetch_add(1, std::memory_order_relaxed);
  }
  void InternalUnref(const char*) override {
    if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }
  uint32_t test_only_message_flags() override { return 0; }
  grpc_call_stack* call_stack() override { return nullptr; }
  grpc_compression_algorithm incoming_compression_algorithm() override {
    return GRPC_COMPRESS_NONE;
  }
  grpc_compression_options compression_options() override {
    return {0, {0, GRPC_COMPRESS_LEVEL_NONE}, {0, GRPC_COMPRESS_NONE}};
  }
  void SetIncomingCompressionAlgorithm(grpc_compression_algorithm) override {}

 private:
  std::atomic<size_t> refs_{1};
  std::atomic<bool> unpublished_{false};
  mutable Mutex mu_;
  std::optional<absl::Status> cancel_status_ ABSL_GUARDED_BY(mu_);
};
}  // namespace

class ServerCallTest : public YodelTest {
 protected:
  using YodelTest::YodelTest;

  ~ServerCallTest() override {
    grpc_metadata_array_destroy(&publish_initial_metadata_);
  }

  grpc_call* InitCall(
      ClientMetadataHandle client_initial_metadata,
      std::shared_ptr<std::atomic<bool>> parent_arena_destroyed = nullptr) {
    CHECK_EQ(call_, nullptr);
    auto arena = SimpleArenaAllocator()->MakeArena();
    if (parent_arena_destroyed != nullptr) {
      struct ArenaDestroyFlag {
        explicit ArenaDestroyFlag(std::shared_ptr<std::atomic<bool>> destroyed)
            : destroyed(std::move(destroyed)) {}
        ~ArenaDestroyFlag() {
          destroyed->store(true, std::memory_order_release);
        }
        std::shared_ptr<std::atomic<bool>> destroyed;
      };
      arena->ManagedNew<ArenaDestroyFlag>(std::move(parent_arena_destroyed));
    }
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine().get());
    auto call =
        MakeCallPair(std::move(client_initial_metadata), std::move(arena));
    call.initiator.SpawnGuarded(
        "initial_metadata",
        [this, handler = call.handler.StartCall()]() mutable {
          return TrySeq(
              handler.PullClientInitialMetadata(),
              [this,
               handler](ClientMetadataHandle client_initial_metadata) mutable {
                call_.store(MakeServerCall(std::move(handler),
                                           std::move(client_initial_metadata),
                                           test_server_.get(), cq_,
                                           &publish_initial_metadata_),
                            std::memory_order_release);
                return absl::OkStatus();
              });
        });
    while (true) {
      auto* result = call_.load(std::memory_order_acquire);
      if (result != nullptr) return result;
    }
  }

  ClientMetadataHandle MakeClientInitialMetadata(
      std::initializer_list<std::pair<absl::string_view, absl::string_view>>
          md) {
    auto client_initial_metadata =
        Arena::MakePooledForOverwrite<ClientMetadata>();
    client_initial_metadata->Set(HttpPathMetadata(),
                                 Slice::FromCopiedString(kDefaultPath));
    for (const auto& pair : md) {
      client_initial_metadata->Append(
          pair.first, Slice::FromCopiedBuffer(pair.second),
          [](absl::string_view error, const Slice&) { Crash(error); });
    }
    return client_initial_metadata;
  }

  std::optional<std::string> GetClientInitialMetadata(absl::string_view key) {
    CHECK_NE(call_.load(std::memory_order_acquire), nullptr);
    return FindInMetadataArray(publish_initial_metadata_, key);
  }

  BatchBuilder NewBatch(int tag) {
    return BatchBuilder(call_.load(std::memory_order_acquire),
                        cq_verifier_.get(), tag);
  }

  // Creates a FakeChildCall with the ServerCall as its parent.
  void CreateChildCall(uint32_t propagation_mask) {
    GRPC_CHECK_EQ(child_call_, nullptr);
    auto arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine().get());
    Call* parent = Call::FromC(call_.load(std::memory_order_acquire));
    GRPC_CHECK_NE(parent, nullptr);
    child_call_ = new FakeChildCall(parent, propagation_mask, std::move(arena));
  }

  void UnrefChildCall() {
    if (FakeChildCall* child = std::exchange(child_call_, nullptr);
        child != nullptr) {
      child->Unpublish();
      child->ExternalUnref();
    }
  }

  void UnrefParentCall() {
    if (grpc_call* call = call_.exchange(nullptr, std::memory_order_acq_rel);
        call != nullptr) {
      grpc_call_unref(call);
    }
  }

  std::optional<absl::Status> ChildCancelStatus() const {
    GRPC_CHECK_NE(child_call_, nullptr);
    return child_call_->cancel_status();
  }

  // Completes the server call: sends status and receives close.
  void CompleteServerCall(int send_tag, int close_tag) {
    IncomingCloseOnServer close;
    NewBatch(send_tag).SendStatusFromServer(GRPC_STATUS_OK, "ok", {});
    NewBatch(close_tag).RecvCloseOnServer(close);
    Expect(send_tag, true);
    Expect(close_tag, true);
    TickThroughCqExpectations();
    EXPECT_FALSE(close.was_cancelled());
  }

  using ExpectedResult = CqVerifier::ExpectedResult;
  void Expect(int tag, ExpectedResult result, SourceLocation whence = {}) {
    expectations_++;
    cq_verifier_->Expect(CqVerifier::tag(tag), std::move(result), whence);
  }

  void TickThroughCqExpectations(std::optional<Duration> timeout = std::nullopt,
                                 SourceLocation whence = {}) {
    if (expectations_ == 0) {
      cq_verifier_->VerifyEmpty(timeout.value_or(Duration::Seconds(1)), whence);
      return;
    }
    expectations_ = 0;
    cq_verifier_->Verify(timeout.value_or(Duration::Minutes(5)), whence);
  }

  // Without this, calls get a null channelz node, like a server with channelz
  // disabled.
  void EnableChannelz() {
    channelz_node_ = MakeRefCounted<channelz::ServerNode>(0u);
    test_server_->SetChannelzNode(channelz_node_);
  }

  void ExpectCallCounts(const int64_t started, const int64_t succeeded,
                        const int64_t failed) const {
    const channelz::CallCounts counts = channelz_node_->GetCallCounts();
    EXPECT_EQ(counts.calls_started, started);
    EXPECT_EQ(counts.calls_succeeded, succeeded);
    EXPECT_EQ(counts.calls_failed, failed);
  }

  void DestroyServer() { test_server_.reset(); }

 private:
  class TestServer final : public ServerInterface {
   public:
    const ChannelArgs& channel_args() const override { return channel_args_; }
    channelz::ServerNode* channelz_node() const override {
      return channelz_node_.get();
    }
    void SetChannelzNode(RefCountedPtr<channelz::ServerNode> channelz_node) {
      channelz_node_ = std::move(channelz_node);
    }
    ServerCallTracerFactory* server_call_tracer_factory() const override {
      return nullptr;
    }
    grpc_compression_options compression_options() const override {
      return {
          1,
          {0, GRPC_COMPRESS_LEVEL_NONE},
          {0, GRPC_COMPRESS_NONE},
      };
    }

   private:
    ChannelArgs channel_args_;
    RefCountedPtr<channelz::ServerNode> channelz_node_;
  };

  void InitTest() override {
    cq_ = grpc_completion_queue_create_for_next(nullptr);
    cq_verifier_ = std::make_unique<CqVerifier>(
        cq_, CqVerifier::FailUsingGprCrash,
        [this](
            grpc_event_engine::experimental::EventEngine::Duration max_step) {
          event_engine()->Tick(max_step);
        });
  }

  void Shutdown() override {
    UnrefChildCall();
    UnrefParentCall();
    grpc_completion_queue_shutdown(cq_);
    auto ev = grpc_completion_queue_next(
        cq_, gpr_inf_future(GPR_CLOCK_REALTIME), nullptr);
    CHECK_EQ(ev.type, GRPC_QUEUE_SHUTDOWN);
    grpc_completion_queue_destroy(cq_);
  }

  grpc_completion_queue* cq_{nullptr};
  std::atomic<grpc_call*> call_{nullptr};
  FakeChildCall* child_call_ = nullptr;
  CallInitiator call_initiator_;
  std::unique_ptr<TestServer> test_server_ = std::make_unique<TestServer>();
  RefCountedPtr<channelz::ServerNode> channelz_node_;
  grpc_metadata_array publish_initial_metadata_{0, 0, nullptr};
  std::unique_ptr<CqVerifier> cq_verifier_;
  int expectations_ = 0;
};

#define SERVER_CALL_TEST(name) YODEL_TEST(ServerCallTest, name)

SERVER_CALL_TEST(NoOp) { InitCall(MakeClientInitialMetadata({})); }

SERVER_CALL_TEST(InitialMetadataPassedThrough) {
  InitCall(MakeClientInitialMetadata({{"foo", "bar"}}));
  EXPECT_EQ(GetClientInitialMetadata("foo"), "bar");
}

// Asserts that sending status on an active call succeeds.
SERVER_CALL_TEST(SendStatusFromServerSucceeds) {
  InitCall(MakeClientInitialMetadata({}));
  NewBatch(1).SendStatusFromServer(GRPC_STATUS_OK, "ok", {});
  Expect(1, true);
  TickThroughCqExpectations();
  WaitForAllPendingWork();
}

// Asserts that sending status after the call was cancelled fails because
// cancellation already pushed the server trailing metadata, and that
// RECV_CLOSE_ON_SERVER reports the call as cancelled.
SERVER_CALL_TEST(SendStatusFromServerAfterCancelFails) {
  grpc_call* const call = InitCall(MakeClientInitialMetadata({}));
  EXPECT_EQ(grpc_call_cancel(call, nullptr), GRPC_CALL_OK);
  WaitForAllPendingWork();
  IncomingCloseOnServer close;
  NewBatch(1).SendStatusFromServer(GRPC_STATUS_OK, "ok", {});
  NewBatch(2).RecvCloseOnServer(close);
  Expect(1, false);
  Expect(2, true);
  TickThroughCqExpectations();
  EXPECT_TRUE(close.was_cancelled());
  WaitForAllPendingWork();
}

// Tests for ServerCall parent-call lifecycle and cancellation propagation.

// Creating a child of an active server call succeeds and the child is not
// cancelled.
SERVER_CALL_TEST(ChildOfActiveServerCallIsNotCancelled) {
  InitCall(MakeClientInitialMetadata({}));
  CreateChildCall(GRPC_PROPAGATE_DEFAULTS);
  EXPECT_EQ(ChildCancelStatus(), std::nullopt);
  WaitForAllPendingWork();
}

// A child created after the server call completed is cancelled immediately.
SERVER_CALL_TEST(ChildOfCompletedServerCallIsCancelled) {
  InitCall(MakeClientInitialMetadata({}));
  CompleteServerCall(1, 2);
  CreateChildCall(GRPC_PROPAGATE_DEFAULTS);
  auto status = ChildCancelStatus();
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->code(), absl::StatusCode::kCancelled);
  WaitForAllPendingWork();
}

// Completing the server call cancels children that inherit cancellation.
SERVER_CALL_TEST(CompletingServerCallCancelsChild) {
  InitCall(MakeClientInitialMetadata({}));
  CreateChildCall(GRPC_PROPAGATE_DEFAULTS);
  CompleteServerCall(1, 2);
  auto status = ChildCancelStatus();
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->code(), absl::StatusCode::kCancelled);
  WaitForAllPendingWork();
}

// Completing the server call does not cancel children that did not ask for
// cancellation propagation.
SERVER_CALL_TEST(CompletingServerCallDoesNotCancelChildWithoutPropagation) {
  InitCall(MakeClientInitialMetadata({}));
  CreateChildCall(GRPC_PROPAGATE_DEFAULTS & ~GRPC_PROPAGATE_CANCELLATION);
  CompleteServerCall(1, 2);
  EXPECT_EQ(ChildCancelStatus(), std::nullopt);
  WaitForAllPendingWork();
}

// Cancelling the server call while RECV_CLOSE_ON_SERVER is pending cancels
// children that inherit cancellation.
SERVER_CALL_TEST(CancellingServerCallCancelsChild) {
  grpc_call* const call = InitCall(MakeClientInitialMetadata({}));
  IncomingCloseOnServer close;
  NewBatch(1).RecvCloseOnServer(close);
  CreateChildCall(GRPC_PROPAGATE_DEFAULTS);
  EXPECT_EQ(grpc_call_cancel(call, nullptr), GRPC_CALL_OK);
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_TRUE(close.was_cancelled());
  auto status = ChildCancelStatus();
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(status->code(), absl::StatusCode::kCancelled);
  WaitForAllPendingWork();
}

// Dropping the server call's external ref without posting RECV_CLOSE_ON_SERVER
// does not cancel a child even with GRPC_PROPAGATE_DEFAULTS (matching
// FilterStackCall), and the child's weak ref keeps the parent ServerCall and
// its arena alive until the child is unreffed and unpublishes.
SERVER_CALL_TEST(ChildOutlivesParentExternalRef) {
  auto parent_arena_destroyed = std::make_shared<std::atomic<bool>>(false);
  InitCall(MakeClientInitialMetadata({}), parent_arena_destroyed);
  CreateChildCall(GRPC_PROPAGATE_DEFAULTS);
  UnrefParentCall();
  event_engine()->TickUntilIdle();
  EXPECT_FALSE(parent_arena_destroyed->load(std::memory_order_acquire));
  EXPECT_EQ(ChildCancelStatus(), std::nullopt);
  UnrefChildCall();
  event_engine()->TickUntilIdle();
  EXPECT_TRUE(parent_arena_destroyed->load(std::memory_order_acquire));
}

// Channelz also shows calls that are still running, so a call has to count as
// started right away, not only once it has finished.
SERVER_CALL_TEST(ChannelzRecordsCallSucceeded) {
  EnableChannelz();
  InitCall(MakeClientInitialMetadata({}));
  // The application hasn't replied yet.
  ExpectCallCounts(/*started=*/1, /*succeeded=*/0, /*failed=*/0);
  CompleteServerCall(1, 2);
  ExpectCallCounts(/*started=*/1, /*succeeded=*/1, /*failed=*/0);
  WaitForAllPendingWork();
}

// This call isn't cancelled, so only the status that the application sent shows
// that it failed.
SERVER_CALL_TEST(ChannelzRecordsCallFailedOnErrorStatus) {
  EnableChannelz();
  InitCall(MakeClientInitialMetadata({}));

  IncomingCloseOnServer close;
  NewBatch(1)
      .SendStatusFromServer(GRPC_STATUS_UNIMPLEMENTED, "unimplemented", {})
      .RecvCloseOnServer(close);
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_FALSE(close.was_cancelled());
  ExpectCallCounts(/*started=*/1, /*succeeded=*/0, /*failed=*/1);
  WaitForAllPendingWork();
}

// The application sends OK after the call was cancelled. The client never gets
// that status, so it must not make the call count as succeeded.
SERVER_CALL_TEST(ChannelzRecordsCallFailedOnCancel) {
  EnableChannelz();
  grpc_call* const call = InitCall(MakeClientInitialMetadata({}));
  EXPECT_EQ(grpc_call_cancel(call, nullptr), GRPC_CALL_OK);
  WaitForAllPendingWork();

  IncomingCloseOnServer close;
  NewBatch(1).SendStatusFromServer(GRPC_STATUS_OK, "ok", {});
  NewBatch(2).RecvCloseOnServer(close);
  Expect(1, false);
  Expect(2, true);
  TickThroughCqExpectations();
  EXPECT_TRUE(close.was_cancelled());
  ExpectCallCounts(/*started=*/1, /*succeeded=*/0, /*failed=*/1);
  WaitForAllPendingWork();
}

// The server may be gone by the time the call closes, so the call must not need
// it to record the result.
SERVER_CALL_TEST(ChannelzRecordsCallResultAfterServerIsDestroyed) {
  EnableChannelz();
  InitCall(MakeClientInitialMetadata({}));
  DestroyServer();
  CompleteServerCall(1, 2);
  ExpectCallCounts(/*started=*/1, /*succeeded=*/1, /*failed=*/0);
  WaitForAllPendingWork();
}

}  // namespace grpc_core

// Copyright 2026 gRPC authors.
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

#include "src/core/handshaker/handshaker.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <utility>

#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/endpoint.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/sync.h"
#include "src/core/util/time.h"
#include "test/core/event_engine/mock_event_engine.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace {

using ::grpc_event_engine::experimental::EventEngine;
using ::grpc_event_engine::experimental::MockEventEngine;

struct FakeEndpoint {
  grpc_endpoint base;
  bool* destroyed;
};

void FakeEndpointDestroy(grpc_endpoint* ep) {
  auto* fake = reinterpret_cast<FakeEndpoint*>(ep);
  *fake->destroyed = true;
  delete fake;
}

const grpc_endpoint_vtable kFakeEndpointVtable = {
    /*read=*/nullptr,
    /*write=*/nullptr,
    /*add_to_pollset=*/nullptr,
    /*add_to_pollset_set=*/nullptr,
    /*delete_from_pollset_set=*/nullptr,
    FakeEndpointDestroy,
    /*get_peer=*/nullptr,
    /*get_local_address=*/nullptr,
    /*get_fd=*/nullptr,
    /*can_track_err=*/nullptr,
};

OrphanablePtr<grpc_endpoint> MakeFakeEndpoint(bool* destroyed) {
  auto* ep = new FakeEndpoint{{&kFakeEndpointVtable}, destroyed};
  return OrphanablePtr<grpc_endpoint>(&ep->base);
}

class FakeEventEngine : public MockEventEngine {
 public:
  void Run(absl::AnyInvocable<void()> closure) override {
    MutexLock lock(mu_);
    run_queue_.push_back(std::move(closure));
  }

  TaskHandle RunAfter(Duration /*when*/,
                      absl::AnyInvocable<void()> closure) override {
    MutexLock lock(mu_);
    TaskHandle handle{next_id_++, 0};
    timers_.emplace(handle.keys[0], std::move(closure));
    return handle;
  }

  bool Cancel(TaskHandle handle) override {
    absl::AnyInvocable<void()> cancelled;
    {
      MutexLock lock(mu_);
      auto it = timers_.find(handle.keys[0]);
      if (it == timers_.end()) return false;
      cancelled = std::move(it->second);
      timers_.erase(it);
    }
    return true;
  }

  void DrainRunQueue() {
    while (true) {
      absl::AnyInvocable<void()> cb;
      {
        MutexLock lock(mu_);
        if (run_queue_.empty()) break;
        cb = std::move(run_queue_.front());
        run_queue_.pop_front();
      }
      cb();
    }
  }

  void FireNextTimer() {
    absl::AnyInvocable<void()> cb;
    {
      MutexLock lock(mu_);
      ASSERT_FALSE(timers_.empty());
      auto it = timers_.begin();
      cb = std::move(it->second);
      timers_.erase(it);
    }
    cb();
  }

 private:
  Mutex mu_;
  intptr_t next_id_ ABSL_GUARDED_BY(mu_) = 1;
  std::deque<absl::AnyInvocable<void()>> run_queue_ ABSL_GUARDED_BY(mu_);
  std::map<intptr_t, absl::AnyInvocable<void()>> timers_ ABSL_GUARDED_BY(mu_);
};

// A handshaker whose completion is triggered manually, allowing tests to model
// Shutdown() racing with an already-completed handshaker's OkStatus() callback.
class FakeHandshaker final : public Handshaker {
 public:
  explicit FakeHandshaker(bool exit_early = false) : exit_early_(exit_early) {}

  absl::string_view name() const override { return "fake"; }

  void DoHandshake(
      HandshakerArgs* args,
      absl::AnyInvocable<void(absl::Status)> on_handshake_done) override {
    ++do_handshake_count_;
    args_ = args;
    on_handshake_done_ = std::move(on_handshake_done);
  }

  void Shutdown(absl::Status error) override {
    ++shutdown_count_;
    shutdown_error_ = std::move(error);
  }

  void Finish(absl::Status status) {
    ASSERT_NE(on_handshake_done_, nullptr);
    if (status.ok() && exit_early_) {
      args_->exit_early = true;
    }
    auto cb = std::move(on_handshake_done_);
    cb(std::move(status));
  }

  size_t do_handshake_count() const { return do_handshake_count_; }
  size_t shutdown_count() const { return shutdown_count_; }

 private:
  const bool exit_early_;
  size_t do_handshake_count_ = 0;
  size_t shutdown_count_ = 0;
  HandshakerArgs* args_ = nullptr;
  absl::AnyInvocable<void(absl::Status)> on_handshake_done_;
  absl::Status shutdown_error_;
};

class HandshakeManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    event_engine_ = std::make_shared<::testing::NiceMock<FakeEventEngine>>();
    args_ = ChannelArgs().SetObject<EventEngine>(event_engine_);
  }

  void TearDown() override {
    ExecCtx exec_ctx;
    event_engine_->DrainRunQueue();
    mgr_.reset();
  }

  void StartHandshake(grpc_endpoint** raw_endpoint_out = nullptr) {
    auto endpoint = MakeFakeEndpoint(&endpoint_destroyed_);
    if (raw_endpoint_out != nullptr) *raw_endpoint_out = endpoint.get();
    ExecCtx exec_ctx;
    mgr_->DoHandshake(std::move(endpoint), args_, Timestamp::InfFuture(),
                      /*acceptor=*/nullptr,
                      [this](absl::StatusOr<HandshakerArgs*> result) {
                        ASSERT_FALSE(result_.has_value());
                        result_ = std::move(result);
                      });
  }

  std::shared_ptr<::testing::NiceMock<FakeEventEngine>> event_engine_;
  ChannelArgs args_;
  RefCountedPtr<HandshakeManager> mgr_ = MakeRefCounted<HandshakeManager>();
  bool endpoint_destroyed_ = false;
  std::optional<absl::StatusOr<HandshakerArgs*>> result_;
};

TEST_F(HandshakeManagerTest, LastHandshakerSucceedsAfterShutdown) {
  auto h1 = MakeRefCounted<FakeHandshaker>();
  mgr_->Add(h1);
  grpc_endpoint* raw_endpoint = nullptr;
  StartHandshake(&raw_endpoint);
  ASSERT_EQ(h1->do_handshake_count(), 1u);

  {
    ExecCtx exec_ctx;
    mgr_->Shutdown(absl::CancelledError("shutdown"));
  }
  EXPECT_EQ(h1->shutdown_count(), 1u);
  EXPECT_FALSE(result_.has_value());

  {
    ExecCtx exec_ctx;
    h1->Finish(absl::OkStatus());
  }
  event_engine_->DrainRunQueue();
  ASSERT_TRUE(result_.has_value());
  if (IsServerConnectionManagementEnabled()) {
    EXPECT_TRUE(result_->ok()) << result_->status();
    EXPECT_EQ((**result_)->endpoint.get(), raw_endpoint);
    EXPECT_FALSE(endpoint_destroyed_);
  } else {
    EXPECT_FALSE(result_->ok());
    EXPECT_TRUE(endpoint_destroyed_);
  }
}

TEST_F(HandshakeManagerTest, SecondOfTwoHandshakersSucceedsAfterShutdown) {
  auto h1 = MakeRefCounted<FakeHandshaker>();
  auto h2 = MakeRefCounted<FakeHandshaker>();
  mgr_->Add(h1);
  mgr_->Add(h2);
  grpc_endpoint* raw_endpoint = nullptr;
  StartHandshake(&raw_endpoint);
  ASSERT_EQ(h1->do_handshake_count(), 1u);
  EXPECT_EQ(h2->do_handshake_count(), 0u);

  {
    ExecCtx exec_ctx;
    h1->Finish(absl::OkStatus());
  }
  ASSERT_EQ(h2->do_handshake_count(), 1u);

  {
    ExecCtx exec_ctx;
    mgr_->Shutdown(absl::CancelledError("shutdown"));
  }
  EXPECT_EQ(h2->shutdown_count(), 1u);

  {
    ExecCtx exec_ctx;
    h2->Finish(absl::OkStatus());
  }
  event_engine_->DrainRunQueue();
  ASSERT_TRUE(result_.has_value());
  if (IsServerConnectionManagementEnabled()) {
    EXPECT_TRUE(result_->ok()) << result_->status();
    EXPECT_EQ((**result_)->endpoint.get(), raw_endpoint);
    EXPECT_FALSE(endpoint_destroyed_);
  } else {
    EXPECT_FALSE(result_->ok());
    EXPECT_TRUE(endpoint_destroyed_);
  }
}

TEST_F(HandshakeManagerTest, NonLastHandshakerSucceedsAfterShutdown) {
  auto h1 = MakeRefCounted<FakeHandshaker>();
  auto h2 = MakeRefCounted<FakeHandshaker>();
  mgr_->Add(h1);
  mgr_->Add(h2);
  StartHandshake();
  ASSERT_EQ(h1->do_handshake_count(), 1u);

  {
    ExecCtx exec_ctx;
    mgr_->Shutdown(absl::CancelledError("shutdown"));
    h1->Finish(absl::OkStatus());
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(h2->do_handshake_count(), 0u);
  ASSERT_TRUE(result_.has_value());
  EXPECT_FALSE(result_->ok());
  EXPECT_TRUE(endpoint_destroyed_);
}

TEST_F(HandshakeManagerTest, NonLastHandshakerExitsEarlyAfterShutdown) {
  auto h1 = MakeRefCounted<FakeHandshaker>(/*exit_early=*/true);
  auto h2 = MakeRefCounted<FakeHandshaker>();
  mgr_->Add(h1);
  mgr_->Add(h2);
  StartHandshake();
  ASSERT_EQ(h1->do_handshake_count(), 1u);

  {
    ExecCtx exec_ctx;
    mgr_->Shutdown(absl::CancelledError("shutdown"));
    h1->Finish(absl::OkStatus());
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(h2->do_handshake_count(), 0u);
  ASSERT_TRUE(result_.has_value());
  EXPECT_FALSE(result_->ok());
  EXPECT_TRUE(endpoint_destroyed_);
}

TEST_F(HandshakeManagerTest, LastHandshakerFailsAfterShutdown) {
  auto h1 = MakeRefCounted<FakeHandshaker>();
  mgr_->Add(h1);
  StartHandshake();
  ASSERT_EQ(h1->do_handshake_count(), 1u);

  {
    ExecCtx exec_ctx;
    mgr_->Shutdown(absl::CancelledError("shutdown"));
    h1->Finish(absl::UnavailableError("boom"));
  }
  event_engine_->DrainRunQueue();
  ASSERT_TRUE(result_.has_value());
  EXPECT_EQ(result_->status(), absl::UnavailableError("boom"));
}

TEST_F(HandshakeManagerTest, ShutdownBeforeDoHandshakeWithEmptyList) {
  {
    ExecCtx exec_ctx;
    mgr_->Shutdown(absl::CancelledError("shutdown"));
  }
  StartHandshake();
  event_engine_->DrainRunQueue();
  ASSERT_TRUE(result_.has_value());
  EXPECT_FALSE(result_->ok());
  EXPECT_TRUE(endpoint_destroyed_);
}

TEST_F(HandshakeManagerTest, ShutdownBeforeDoHandshakeWithHandshaker) {
  auto h1 = MakeRefCounted<FakeHandshaker>();
  mgr_->Add(h1);
  {
    ExecCtx exec_ctx;
    mgr_->Shutdown(absl::CancelledError("shutdown"));
  }
  StartHandshake();
  event_engine_->DrainRunQueue();
  EXPECT_EQ(h1->do_handshake_count(), 0u);
  ASSERT_TRUE(result_.has_value());
  EXPECT_FALSE(result_->ok());
  EXPECT_TRUE(endpoint_destroyed_);
}

TEST_F(HandshakeManagerTest, EmptyListWithoutShutdownSucceeds) {
  grpc_endpoint* raw_endpoint = nullptr;
  StartHandshake(&raw_endpoint);
  event_engine_->DrainRunQueue();
  ASSERT_TRUE(result_.has_value());
  EXPECT_TRUE(result_->ok()) << result_->status();
  EXPECT_EQ((**result_)->endpoint.get(), raw_endpoint);
  EXPECT_FALSE(endpoint_destroyed_);
}

TEST_F(HandshakeManagerTest, LastHandshakerSucceedsAfterDeadlineTimeout) {
  auto h1 = MakeRefCounted<FakeHandshaker>();
  mgr_->Add(h1);
  grpc_endpoint* raw_endpoint = nullptr;
  StartHandshake(&raw_endpoint);
  ASSERT_EQ(h1->do_handshake_count(), 1u);

  event_engine_->FireNextTimer();
  EXPECT_EQ(h1->shutdown_count(), 1u);

  {
    ExecCtx exec_ctx;
    h1->Finish(absl::OkStatus());
  }
  event_engine_->DrainRunQueue();
  ASSERT_TRUE(result_.has_value());
  if (IsServerConnectionManagementEnabled()) {
    EXPECT_TRUE(result_->ok()) << result_->status();
    EXPECT_EQ((**result_)->endpoint.get(), raw_endpoint);
    EXPECT_FALSE(endpoint_destroyed_);
  } else {
    EXPECT_FALSE(result_->ok());
    EXPECT_TRUE(endpoint_destroyed_);
  }
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
#ifndef GRPC_EXPERIMENTS_ARE_FINAL
  grpc_core::ForceEnableExperiment("server_connection_management", true);
#endif
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

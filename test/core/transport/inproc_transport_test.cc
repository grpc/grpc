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

#include "src/core/ext/transport/inproc/inproc_transport.h"

#include <grpc/grpc.h>

#include <utility>
#include <vector>

#include "src/core/call/call_destination.h"
#include "src/core/call/call_spine.h"
#include "src/core/config/core_configuration.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"

namespace grpc_core {
namespace {

class MockCallDestination : public UnstartedCallDestination {
 public:
  MockCallDestination() : UnstartedCallDestination("MockCallDestination") {}
  MOCK_METHOD(void, Orphaned, (), (override));
  MOCK_METHOD(void, StartCall, (UnstartedCallHandler unstarted_call_handler),
              (override));
};

class RecordingConnectivityWatcher final
    : public ConnectivityStateWatcherInterface {
 public:
  explicit RecordingConnectivityWatcher(
      std::vector<std::pair<grpc_connectivity_state, absl::Status>>* states,
      bool* destroyed = nullptr)
      : states_(states), destroyed_(destroyed) {}

  ~RecordingConnectivityWatcher() override {
    if (destroyed_ != nullptr) *destroyed_ = true;
  }

  void Notify(grpc_connectivity_state new_state,
              const absl::Status& status) override {
    states_->emplace_back(new_state, status);
  }

 private:
  std::vector<std::pair<grpc_connectivity_state, absl::Status>>* states_;
  bool* destroyed_;
};

ChannelArgs DefaultServerArgs() {
  return CoreConfiguration::Get()
      .channel_args_preconditioning()
      .PreconditionChannelArgs(nullptr);
}

TEST(InprocServerTransportTest, PerformOpDisconnectBeforeSetCallDestination) {
  auto pair = MakeInProcessTransportPair(DefaultServerArgs());
  ServerTransport* server = pair.second->server_transport();
  ASSERT_NE(server, nullptr);

  const absl::Status disconnect_err =
      absl::UnavailableError("early disconnect");
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->disconnect_with_error = disconnect_err;
    server->PerformOp(op);
  }

  auto call_destination =
      MakeRefCounted<::testing::StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  server->SetCallDestination(std::move(call_destination));

  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  bool watcher_destroyed = false;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
    op->start_connectivity_watch = MakeOrphanable<RecordingConnectivityWatcher>(
        &states, &watcher_destroyed);
    server->PerformOp(op);
  }
  EXPECT_TRUE(watcher_destroyed);
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);
  EXPECT_EQ(states[0].second, disconnect_err);

  // Watching with initial_state == SHUTDOWN does not notify, and still consumes
  // the watcher.
  std::vector<std::pair<grpc_connectivity_state, absl::Status>> noop_states;
  bool noop_watcher_destroyed = false;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->start_connectivity_watch_state = GRPC_CHANNEL_SHUTDOWN;
    op->start_connectivity_watch = MakeOrphanable<RecordingConnectivityWatcher>(
        &noop_states, &noop_watcher_destroyed);
    server->PerformOp(op);
  }
  EXPECT_TRUE(noop_watcher_destroyed);
  EXPECT_TRUE(noop_states.empty());
}

TEST(InprocServerTransportTest, OrphanBeforeSetCallDestination) {
  auto pair = MakeInProcessTransportPair(DefaultServerArgs());
  auto server_ref = pair.second->RefAsSubclass<ServerTransport>();
  pair.second.reset();  // Calls Orphan().

  auto call_destination =
      MakeRefCounted<::testing::StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  server_ref->SetCallDestination(std::move(call_destination));

  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  auto watcher = MakeOrphanable<RecordingConnectivityWatcher>(&states);
  auto* watcher_ptr = watcher.get();
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
    op->start_connectivity_watch = std::move(watcher);
    server_ref->PerformOp(op);

    // stop_connectivity_watch after disconnect is a safe no-op.
    grpc_transport_op* stop_op = grpc_make_transport_op(nullptr);
    stop_op->stop_connectivity_watch = watcher_ptr;
    server_ref->PerformOp(stop_op);
  }
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);
  EXPECT_EQ(states[0].second.code(), absl::StatusCode::kUnavailable);
}

TEST(InprocServerTransportTest, ConnectivityWatchBeforeSetCallDestination) {
  auto pair = MakeInProcessTransportPair(DefaultServerArgs());
  ServerTransport* server = pair.second->server_transport();
  ASSERT_NE(server, nullptr);

  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->start_connectivity_watch_state = GRPC_CHANNEL_IDLE;
    op->start_connectivity_watch =
        MakeOrphanable<RecordingConnectivityWatcher>(&states);
    server->PerformOp(op);
  }
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_CONNECTING);

  auto call_destination =
      MakeRefCounted<::testing::StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  server->SetCallDestination(std::move(call_destination));
  ASSERT_EQ(states.size(), 2);
  EXPECT_EQ(states[1].first, GRPC_CHANNEL_READY);

  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->disconnect_with_error = absl::UnavailableError("closing");
    server->PerformOp(op);
  }
  ASSERT_EQ(states.size(), 3);
  EXPECT_EQ(states[2].first, GRPC_CHANNEL_SHUTDOWN);
}

TEST(InprocServerTransportTest, PerformOpGoawayBeforeSetCallDestinationIsSafe) {
  auto pair = MakeInProcessTransportPair(DefaultServerArgs());
  ServerTransport* server = pair.second->server_transport();
  ASSERT_NE(server, nullptr);

  bool consumed = false;
  grpc_closure on_consumed;
  GRPC_CLOSURE_INIT(
      &on_consumed,
      [](void* arg, grpc_error_handle) { *static_cast<bool*>(arg) = true; },
      &consumed, nullptr);
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(&on_consumed);
    op->goaway_error = absl::UnavailableError("goaway");
    server->PerformOp(op);
  }
  EXPECT_TRUE(consumed);

  auto call_destination =
      MakeRefCounted<::testing::StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  server->SetCallDestination(std::move(call_destination));
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

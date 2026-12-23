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
#include <grpc/impl/channel_arg_names.h>
#include <grpc/support/time.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "src/core/call/call_destination.h"
#include "src/core/call/call_spine.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/config/core_configuration.h"
#include "src/core/ext/transport/inproc/legacy_inproc_transport.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/surface/channel.h"
#include "src/core/lib/surface/channel_stack_type.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/server/server.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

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

struct TestLegacyStream {
  TestLegacyStream(FilterStackTransport* transport, const void* server_data)
      : transport(transport),
        arena(SimpleArenaAllocator()->MakeArena()),
        storage((transport->SizeOfStream() + sizeof(std::max_align_t) - 1) /
                sizeof(std::max_align_t)) {
    GRPC_STREAM_REF_INIT(&refcount, 1, OnDestroy, this, "TestLegacyStream");
    transport->InitStream(stream(), &refcount, server_data, arena.get());
  }

  ~TestLegacyStream() {
    {
      ExecCtx exec_ctx;
#ifndef NDEBUG
      grpc_stream_unref(&refcount, "TestLegacyStream");
#else
      grpc_stream_unref(&refcount);
#endif
    }
    GRPC_CHECK(destroyed);
  }

  grpc_stream* stream() {
    return reinterpret_cast<grpc_stream*>(storage.data());
  }

  absl::Status RecvInitialMetadata() {
    struct CallbackState {
      bool ready_called = false;
      bool complete_called = false;
      absl::Status ready_status;
      absl::Status complete_status;
    };
    CallbackState state;
    grpc_metadata_batch md;
    grpc_closure ready_closure;
    grpc_closure complete_closure;
    GRPC_CLOSURE_INIT(
        &ready_closure,
        [](void* arg, grpc_error_handle err) {
          auto* s = static_cast<CallbackState*>(arg);
          s->ready_called = true;
          s->ready_status = err;
        },
        &state, nullptr);
    GRPC_CLOSURE_INIT(
        &complete_closure,
        [](void* arg, grpc_error_handle err) {
          auto* s = static_cast<CallbackState*>(arg);
          s->complete_called = true;
          s->complete_status = err;
        },
        &state, nullptr);
    grpc_transport_stream_op_batch_payload payload;
    grpc_transport_stream_op_batch op;
    op.payload = &payload;
    op.on_complete = &complete_closure;
    op.recv_initial_metadata = true;
    payload.recv_initial_metadata.recv_initial_metadata = &md;
    payload.recv_initial_metadata.recv_initial_metadata_ready = &ready_closure;
    {
      ExecCtx exec_ctx;
      transport->PerformStreamOp(stream(), &op);
    }
    EXPECT_TRUE(state.ready_called);
    EXPECT_TRUE(state.complete_called);
    return state.ready_status;
  }

  static void OnDestroy(void* arg, grpc_error_handle) {
    auto* self = static_cast<TestLegacyStream*>(arg);
    GRPC_CLOSURE_INIT(
        &self->destroy_done,
        [](void* arg, grpc_error_handle) {
          static_cast<TestLegacyStream*>(arg)->destroyed = true;
        },
        self, nullptr);
    self->transport->DestroyStream(self->stream(), &self->destroy_done);
  }

  FilterStackTransport* transport;
  RefCountedPtr<Arena> arena;
  std::vector<std::max_align_t> storage;
  grpc_stream_refcount refcount;
  grpc_closure destroy_done;
  bool destroyed = false;
};

class LegacyInprocTransportTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!IsServerConnectionManagementEnabled()) {
      GTEST_SKIP() << "Requires server_connection_management experiment";
    }
  }
};

TEST_F(LegacyInprocTransportTest,
       GoawayClearsAcceptStreamAndRejectsNewStreams) {
  auto pair = MakeLegacyInProcessTransportPair();
  auto* client = pair.first->filter_stack_transport();
  auto* server = pair.second->filter_stack_transport();
  ASSERT_NE(client, nullptr);
  ASSERT_NE(server, nullptr);

  int accept_calls = 0;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->set_accept_stream = true;
    op->set_accept_stream_fn = [](void* user_data, Transport*, const void*) {
      ++(*static_cast<int*>(user_data));
    };
    op->set_accept_stream_user_data = &accept_calls;
    server->PerformOp(op);

    grpc_transport_op* goaway_op = grpc_make_transport_op(nullptr);
    goaway_op->goaway_error = absl::UnavailableError("server shutting down");
    server->PerformOp(goaway_op);
  }

  {
    ExecCtx exec_ctx;
    TestLegacyStream client_stream(client, /*server_data=*/nullptr);
    EXPECT_EQ(accept_calls, 0);
    EXPECT_EQ(client_stream.RecvInitialMetadata().code(),
              absl::StatusCode::kUnavailable);
  }
}

TEST_F(LegacyInprocTransportTest, SetAcceptStreamIgnoredAfterClose) {
  auto pair = MakeLegacyInProcessTransportPair();
  auto* client = pair.first->filter_stack_transport();
  auto* server = pair.second->filter_stack_transport();
  ASSERT_NE(client, nullptr);
  ASSERT_NE(server, nullptr);

  int accept_calls = 0;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* disconnect_op = grpc_make_transport_op(nullptr);
    disconnect_op->disconnect_with_error =
        absl::UnavailableError("early disconnect");
    server->PerformOp(disconnect_op);

    grpc_transport_op* accept_op = grpc_make_transport_op(nullptr);
    accept_op->set_accept_stream = true;
    accept_op->set_accept_stream_fn = [](void* user_data, Transport*,
                                         const void*) {
      ++(*static_cast<int*>(user_data));
    };
    accept_op->set_accept_stream_user_data = &accept_calls;
    server->PerformOp(accept_op);
  }

  {
    ExecCtx exec_ctx;
    TestLegacyStream client_stream(client, /*server_data=*/nullptr);
    EXPECT_EQ(accept_calls, 0);
    EXPECT_EQ(client_stream.RecvInitialMetadata().code(),
              absl::StatusCode::kUnavailable);
  }
}

TEST_F(LegacyInprocTransportTest,
       ClearAcceptStreamDefersOnConsumedUntilInFlightCallbackReturns) {
  auto pair = MakeLegacyInProcessTransportPair();
  auto* client = pair.first->filter_stack_transport();
  auto* server = pair.second->filter_stack_transport();
  ASSERT_NE(client, nullptr);
  ASSERT_NE(server, nullptr);

  struct AcceptContext {
    FilterStackTransport* server;
    bool accept_called = false;
    bool on_cleared_called = false;
    bool on_cleared_during_callback = false;
    absl::Status server_recv_status;
    grpc_closure on_cleared;
    std::unique_ptr<TestLegacyStream> server_stream;
  };
  AcceptContext ctx{server};
  GRPC_CLOSURE_INIT(
      &ctx.on_cleared,
      [](void* arg, grpc_error_handle) {
        static_cast<AcceptContext*>(arg)->on_cleared_called = true;
      },
      &ctx, nullptr);

  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->set_accept_stream = true;
    op->set_accept_stream_fn = [](void* user_data, Transport*,
                                  const void* server_data) {
      auto* ctx = static_cast<AcceptContext*>(user_data);
      ctx->accept_called = true;
      // Simulate concurrent server close + ChannelData::Destroy() clearing
      // accept_stream_cb while accept_stream_cb is already in flight.
      grpc_transport_op* goaway_op = grpc_make_transport_op(nullptr);
      goaway_op->goaway_error = absl::UnavailableError("server closing");
      ctx->server->PerformOp(goaway_op);

      grpc_transport_op* clear_op = grpc_make_transport_op(&ctx->on_cleared);
      clear_op->set_accept_stream = true;
      ctx->server->PerformOp(clear_op);

      ExecCtx::Get()->Flush();
      ctx->on_cleared_during_callback = ctx->on_cleared_called;

      // Construct server stream after transport closed; it must be immediately
      // cancelled rather than left live.
      ctx->server_stream =
          std::make_unique<TestLegacyStream>(ctx->server, server_data);
      ctx->server_recv_status = ctx->server_stream->RecvInitialMetadata();
    };
    op->set_accept_stream_user_data = &ctx;
    server->PerformOp(op);
  }

  {
    ExecCtx exec_ctx;
    TestLegacyStream client_stream(client, /*server_data=*/nullptr);
    ExecCtx::Get()->Flush();
    EXPECT_TRUE(ctx.accept_called);
    EXPECT_FALSE(ctx.on_cleared_during_callback);
    EXPECT_TRUE(ctx.on_cleared_called);
    EXPECT_EQ(ctx.server_recv_status.code(), absl::StatusCode::kUnavailable);
    EXPECT_EQ(client_stream.RecvInitialMetadata().code(),
              absl::StatusCode::kUnavailable);
    ctx.server_stream.reset();
  }
}

TEST_F(LegacyInprocTransportTest,
       ConcurrentClearAcceptStreamWaitsForInFlightCallback) {
  auto pair = MakeLegacyInProcessTransportPair();
  auto* client = pair.first->filter_stack_transport();
  auto* server = pair.second->filter_stack_transport();
  ASSERT_NE(client, nullptr);
  ASSERT_NE(server, nullptr);

  struct SyncContext {
    FilterStackTransport* server;
    absl::Notification entered_callback;
    absl::Notification clear_submitted;
    std::atomic<bool> on_cleared_called{false};
    std::unique_ptr<TestLegacyStream> server_stream;
  };
  SyncContext ctx{server};

  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->set_accept_stream = true;
    op->set_accept_stream_fn = [](void* user_data, Transport*,
                                  const void* server_data) {
      auto* ctx = static_cast<SyncContext*>(user_data);
      ctx->entered_callback.Notify();
      ctx->clear_submitted.WaitForNotification();
      // Give the clearing thread time to flush its ExecCtx; on_consumed must
      // not have fired while this callback is still running.
      absl::SleepFor(absl::Milliseconds(20));
      EXPECT_FALSE(ctx->on_cleared_called.load());
      ctx->server_stream =
          std::make_unique<TestLegacyStream>(ctx->server, server_data);
    };
    op->set_accept_stream_user_data = &ctx;
    server->PerformOp(op);
  }

  grpc_closure on_cleared;
  GRPC_CLOSURE_INIT(
      &on_cleared,
      [](void* arg, grpc_error_handle) {
        static_cast<SyncContext*>(arg)->on_cleared_called.store(true);
      },
      &ctx, nullptr);

  std::thread clear_thread([&]() {
    ctx.entered_callback.WaitForNotification();
    {
      ExecCtx exec_ctx;
      grpc_transport_op* goaway_op = grpc_make_transport_op(nullptr);
      goaway_op->goaway_error = absl::UnavailableError("server closing");
      server->PerformOp(goaway_op);

      grpc_transport_op* clear_op = grpc_make_transport_op(&on_cleared);
      clear_op->set_accept_stream = true;
      server->PerformOp(clear_op);
    }
    ctx.clear_submitted.Notify();
  });

  {
    ExecCtx exec_ctx;
    TestLegacyStream client_stream(client, /*server_data=*/nullptr);
    ExecCtx::Get()->Flush();
    EXPECT_TRUE(ctx.on_cleared_called.load());
    EXPECT_EQ(client_stream.RecvInitialMetadata().code(),
              absl::StatusCode::kUnavailable);
    ctx.server_stream.reset();
  }
  clear_thread.join();
}

TEST_F(LegacyInprocTransportTest,
       ClientOrphanAndDisconnectTransitionServerToShutdown) {
  // Verify client Orphan() transitions server transport to SHUTDOWN.
  {
    auto pair = MakeLegacyInProcessTransportPair();
    std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
    {
      ExecCtx exec_ctx;
      grpc_transport_op* op = grpc_make_transport_op(nullptr);
      op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
      op->start_connectivity_watch =
          MakeOrphanable<RecordingConnectivityWatcher>(&states);
      pair.second->PerformOp(op);
    }
    EXPECT_TRUE(states.empty());
    {
      ExecCtx exec_ctx;
      pair.first.reset();
    }
    ASSERT_EQ(states.size(), 1);
    EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);
  }

  // Verify client PerformOp(disconnect_with_error) transitions server
  // transport to SHUTDOWN.
  {
    auto pair = MakeLegacyInProcessTransportPair();
    std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
    {
      ExecCtx exec_ctx;
      grpc_transport_op* watch_op = grpc_make_transport_op(nullptr);
      watch_op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
      watch_op->start_connectivity_watch =
          MakeOrphanable<RecordingConnectivityWatcher>(&states);
      pair.second->PerformOp(watch_op);

      grpc_transport_op* disconnect_op = grpc_make_transport_op(nullptr);
      disconnect_op->disconnect_with_error =
          absl::UnavailableError("client disconnected");
      pair.first->PerformOp(disconnect_op);
    }
    ASSERT_EQ(states.size(), 1);
    EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);
  }
}

TEST_F(LegacyInprocTransportTest,
       ChannelDestroyAndChannelCreateFailureCleanUpServerConnection) {
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  grpc_server* server = grpc_server_create(nullptr, nullptr);
  grpc_server_register_completion_queue(server, cq, nullptr);
  grpc_server_start(server);

  auto wait_for_no_open_connections = [server]() {
    const absl::Time deadline = absl::Now() + absl::Seconds(5);
    while (Server::FromC(server)->HasOpenConnections() &&
           absl::Now() < deadline) {
      absl::SleepFor(absl::Milliseconds(5));
    }
    return !Server::FromC(server)->HasOpenConnections();
  };

  // Normal channel destroy must clean up the server-side connection before
  // server shutdown.
  grpc_channel* channel =
      grpc_legacy_inproc_channel_create(server, nullptr, nullptr);
  ASSERT_NE(channel, nullptr);
  EXPECT_FALSE(Channel::FromC(channel)->IsLame());
  EXPECT_TRUE(Server::FromC(server)->HasOpenConnections());
  grpc_channel_destroy(channel);
  EXPECT_TRUE(wait_for_no_open_connections());

  // ChannelCreate() failure must return a lame channel without double-orphaning
  // server_transport or leaking a zombie server connection.
  static std::atomic<bool> strip_default_authority{false};
  if (grpc_channel_args_get_client_channel_creation_mutator() == nullptr) {
    grpc_channel_args_set_client_channel_creation_mutator(
        [](const char* /*target*/, const ChannelArgs& args,
           grpc_channel_stack_type type) {
          if (type == GRPC_CLIENT_DIRECT_CHANNEL &&
              strip_default_authority.load()) {
            return args.Remove(GRPC_ARG_DEFAULT_AUTHORITY);
          }
          return args;
        });
  }
  strip_default_authority.store(true);
  grpc_channel* lame_channel =
      grpc_legacy_inproc_channel_create(server, nullptr, nullptr);
  strip_default_authority.store(false);
  ASSERT_NE(lame_channel, nullptr);
  EXPECT_TRUE(Channel::FromC(lame_channel)->IsLame());
  EXPECT_TRUE(wait_for_no_open_connections());
  grpc_channel_destroy(lame_channel);

  grpc_server_shutdown_and_notify(server, cq, reinterpret_cast<void*>(1));
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_future(GPR_CLOCK_REALTIME), nullptr);
  EXPECT_EQ(ev.type, GRPC_OP_COMPLETE);
  grpc_server_destroy(server);
  grpc_completion_queue_shutdown(cq);
  while (grpc_completion_queue_next(cq, gpr_inf_future(GPR_CLOCK_REALTIME),
                                    nullptr)
             .type != GRPC_QUEUE_SHUTDOWN) {
  }
  grpc_completion_queue_destroy(cq);
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
#ifndef GRPC_EXPERIMENTS_ARE_FINAL
  grpc_core::ForceEnableExperiment("server_connection_management", true);
#endif
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

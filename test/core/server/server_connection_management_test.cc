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

#include <grpc/connection.h>
#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/support/time.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/call_connection_context.h"
#include "src/core/call/call_destination.h"
#include "src/core/call/call_spine.h"
#include "src/core/call/metadata.h"
#include "src/core/channelz/channelz.h"
#include "src/core/config/core_configuration.h"
#include "src/core/handshaker/endpoint_info/endpoint_info_handshaker.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/iomgr/resolved_address.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/connection_quota.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/server/server.h"
#include "src/core/server/server_config_selector.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/sync.h"
#include "src/core/util/time.h"
#include "test/core/event_engine/mock_event_engine.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace testing {

using grpc_event_engine::experimental::EventEngine;
using TaskHandle = EventEngine::TaskHandle;

class ListenerStateTestPeer {
 public:
  explicit ListenerStateTestPeer(Server::ListenerState* listener_state)
      : listener_state_(listener_state) {}

  template <typename Conn>
  auto ExtractActiveConnectionLocked(Conn* connection)
      ABSL_NO_THREAD_SAFETY_ANALYSIS {
    return listener_state_->ExtractActiveConnectionLocked(connection);
  }

  template <typename Fn>
  void ForEachActiveConnectionLocked(Fn fn) ABSL_NO_THREAD_SAFETY_ANALYSIS {
    for (const auto& conn : listener_state_->active_connections_) {
      fn(conn);
    }
  }

  void ClearHandshakingConnectionsLocked() ABSL_NO_THREAD_SAFETY_ANALYSIS {
    listener_state_->handshaking_connections_.clear();
  }

 private:
  Server::ListenerState* listener_state_;
};

class ServerTestPeer {
 public:
  using Connection = Server::Connection;

  explicit ServerTestPeer(Server* server) : server_(server) {}

  Server::ListenerState* FirstListenerState() {
    return server_->listener_states_.front().get();
  }

  Server::ListenerState* LastListenerState() {
    return server_->listener_states_.back().get();
  }

  absl::StatusOr<RefCountedPtr<UnstartedCallDestination>>
  MakeCallDestinationWithoutConnection(const ChannelArgs& args) {
    return server_->MakeCallDestination(args, GRPC_SERVER_CHANNEL,
                                        /*cq_idx=*/0);
  }

  size_t DrainingBucketCount() {
    MutexLock lock(server_->mu_global_);
    return server_->draining_connections_.size();
  }

  size_t NumDrainingConnections() {
    MutexLock lock(server_->mu_global_);
    return server_->NumDrainingConnectionsLocked();
  }

  bool HasOpenConnections() {
    MutexLock lock(server_->mu_global_);
    return server_->HasOpenConnectionsLocked();
  }

  std::optional<TaskHandle> DrainGraceTimerHandle() {
    MutexLock lock(server_->mu_global_);
    return server_->drain_grace_timer_handle_;
  }

  void StartDrainingEmpty(absl::string_view reason, Duration grace_period) {
    MutexLock lock(server_->mu_global_);
    Server::ConnectionSet empty;
    server_->StartDrainingConnectionsLocked(std::move(empty), reason,
                                            grace_period);
  }

  void StartDrainingConnection(Server::ListenerState* listener_state,
                               Connection* connection, absl::string_view reason,
                               Duration grace_period) {
    MutexLock lock(server_->mu_global_);
    auto owned = ListenerStateTestPeer(listener_state)
                     .ExtractActiveConnectionLocked(connection);
    ASSERT_NE(owned, nullptr);
    server_->StartDrainingConnectionLocked(std::move(owned), reason,
                                           grace_period);
  }

  void RemoveDrainingConnection(Connection* connection) {
    MutexLock lock(server_->mu_global_);
    server_->RemoveDrainingConnectionLocked(connection);
  }

  std::vector<Connection*> ActiveConnections(
      Server::ListenerState* listener_state) {
    MutexLock lock(server_->mu_global_);
    std::vector<Connection*> result;
    ListenerStateTestPeer(listener_state)
        .ForEachActiveConnectionLocked(
            [&result](const Server::OwningConnectionPtr& conn) {
              result.push_back(conn.get());
            });
    return result;
  }

  std::shared_ptr<Connection> ShareActiveConnection(
      Server::ListenerState* listener_state, Connection* target) {
    MutexLock lock(server_->mu_global_);
    std::shared_ptr<Connection> result;
    ListenerStateTestPeer(listener_state)
        .ForEachActiveConnectionLocked(
            [&result, target](const Server::OwningConnectionPtr& conn) {
              if (conn.get() == target) result = conn.conn_;
            });
    return result;
  }

  bool RunDisconnectBetweenRegisterAndStart(
      Server::ListenerState* listener_state, OrphanablePtr<Transport> transport,
      const ChannelArgs& args, bool hold_connection_quota) {
    auto connection = std::make_shared<Server::Connection>(
        listener_state->Ref(), args, hold_connection_quota);
    auto call_destination = server_->PrepareCallLinkageForTransport(
        connection, std::move(transport), nullptr, args);
    EXPECT_TRUE(call_destination.ok()) << call_destination.status();
    if (!call_destination.ok()) return false;
    {
      MutexLock lock(server_->mu_global_);
      server_->StartDrainingConnectionLocked(
          Server::OwningConnectionPtr(connection), "Server shutdown",
          Duration::Infinity());
    }
    // Simulate CancelAllCalls() calling DisconnectImmediately() without
    // removing the connection from draining_connections_.
    server_->CancelAllCalls();
    return connection->Start(connection, listener_state->Ref(),
                             std::move(*call_destination));
  }

  bool IsShutdownPublished() {
    MutexLock lock(server_->mu_global_);
    return server_->shutdown_published_;
  }

  void ClearHandshakingConnections(Server::ListenerState* listener_state) {
    MutexLock lock(server_->mu_global_);
    ListenerStateTestPeer(listener_state).ClearHandshakingConnectionsLocked();
  }

 private:
  Server* server_;
};

namespace {

using HandleKey = std::pair<intptr_t, intptr_t>;

HandleKey ToKey(TaskHandle handle) { return {handle.keys[0], handle.keys[1]}; }

class FakeTimeSource final : public Timestamp::ScopedSource {
 public:
  explicit FakeTimeSource(Timestamp initial) : now_(initial) {}

  Timestamp Now() override { return now_; }
  void InvalidateCache() override {}

  void SetNow(Timestamp now) { now_ = now; }
  void Advance(Duration d) { now_ = now_ + d; }

 private:
  Timestamp now_;
};

class FakeEventEngine
    : public grpc_event_engine::experimental::MockEventEngine {
 public:
  void Run(Closure* closure) override {
    Run([closure]() { closure->Run(); });
  }

  void Run(absl::AnyInvocable<void()> closure) override {
    MutexLock lock(mu_);
    run_queue_.push_back(std::move(closure));
  }

  TaskHandle RunAfter(Duration when, Closure* closure) override {
    return RunAfter(when, [closure]() { closure->Run(); });
  }

  TaskHandle RunAfter(Duration when,
                      absl::AnyInvocable<void()> closure) override {
    MutexLock lock(mu_);
    run_after_durations_.push_back(when);
    if (when <= Duration::zero()) {
      run_queue_.push_back(std::move(closure));
      return TaskHandle::kInvalid;
    }
    TaskHandle handle{next_id_++, 1};
    timers_.emplace(ToKey(handle), std::move(closure));
    last_handle_ = handle;
    return handle;
  }

  bool Cancel(TaskHandle handle) override {
    MutexLock lock(mu_);
    EXPECT_NE(handle, TaskHandle::kInvalid);
    EXPECT_TRUE(cancel_attempted_.insert(ToKey(handle)).second)
        << "Cancel() called twice on the same TaskHandle";
    ++cancel_count_;
    auto it = timers_.find(ToKey(handle));
    if (it == timers_.end()) return false;
    if (fail_next_cancel_) {
      fail_next_cancel_ = false;
      in_flight_timers_.emplace(it->first, std::move(it->second));
      timers_.erase(it);
      return false;
    }
    timers_.erase(it);
    return true;
  }

  void FailNextCancel() {
    MutexLock lock(mu_);
    fail_next_cancel_ = true;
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

  void FireTimer(TaskHandle handle) {
    absl::AnyInvocable<void()> cb;
    {
      MutexLock lock(mu_);
      if (auto it = timers_.find(ToKey(handle)); it != timers_.end()) {
        cb = std::move(it->second);
        timers_.erase(it);
      } else if (auto it2 = in_flight_timers_.find(ToKey(handle));
                 it2 != in_flight_timers_.end()) {
        cb = std::move(it2->second);
        in_flight_timers_.erase(it2);
      }
    }
    ASSERT_NE(cb, nullptr);
    cb();
  }

  size_t ActiveTimerCount() {
    MutexLock lock(mu_);
    return timers_.size();
  }

  size_t RunAfterCount() {
    MutexLock lock(mu_);
    return run_after_durations_.size();
  }

  Duration LastRunAfterDuration() {
    MutexLock lock(mu_);
    return run_after_durations_.back();
  }

  TaskHandle LastTimerHandle() {
    MutexLock lock(mu_);
    return last_handle_;
  }

  size_t CancelCount() {
    MutexLock lock(mu_);
    return cancel_count_;
  }

 private:
  Mutex mu_;
  intptr_t next_id_ = 1;
  bool fail_next_cancel_ = false;
  size_t cancel_count_ = 0;
  TaskHandle last_handle_ = TaskHandle::kInvalid;
  std::vector<Duration> run_after_durations_;
  std::deque<absl::AnyInvocable<void()>> run_queue_;
  std::map<HandleKey, absl::AnyInvocable<void()>> timers_;
  std::map<HandleKey, absl::AnyInvocable<void()>> in_flight_timers_;
  std::set<HandleKey> cancel_attempted_;
};

class FakeListener final : public Server::ListenerInterface {
 public:
  FakeListener() { addr_.len = 0; }

  void Start() override {}
  channelz::ListenSocketNode* channelz_listen_socket_node() const override {
    return nullptr;
  }
  void SetServerListenerState(
      RefCountedPtr<Server::ListenerState> /*listener_state*/) override {}
  const grpc_resolved_address* resolved_address() const override {
    return &addr_;
  }
  void SetOnDestroyDone(grpc_closure* on_destroy_done) override {
    on_destroy_done_ = on_destroy_done;
  }
  void Orphan() override {
    if (on_destroy_done_ != nullptr) {
      ExecCtx::Run(DEBUG_LOCATION, on_destroy_done_, absl::OkStatus());
    }
    Unref();
  }

 private:
  grpc_resolved_address addr_{};
  grpc_closure* on_destroy_done_ = nullptr;
};

class FakeHandshakingConnection final : public Orphanable {
 public:
  void Orphan() override { delete this; }
};

class FakeServerTransport final : public ServerTransport {
 public:
  FilterStackTransport* filter_stack_transport() override { return nullptr; }
  ClientTransport* client_transport() override { return nullptr; }
  ServerTransport* server_transport() override { return this; }

  absl::string_view GetTransportName() const override {
    return "FakeServerTransport";
  }

  void Orphan() override {
    RefCountedPtr<UnstartedCallDestination> destination;
    {
      MutexLock lock(mu_);
      orphaned_ = true;
      destination = std::move(call_destination_);
      if (state_tracker_.state() != GRPC_CHANNEL_SHUTDOWN) {
        state_tracker_.SetState(GRPC_CHANNEL_SHUTDOWN,
                                absl::UnavailableError("orphaned"), "orphaned");
      }
    }
    destination.reset();
    Unref();
  }

  void PerformOp(grpc_transport_op* op) override {
    {
      MutexLock lock(mu_);
      if (op->start_connectivity_watch != nullptr) {
        ++watch_count_;
        state_tracker_.AddWatcher(op->start_connectivity_watch_state,
                                  std::move(op->start_connectivity_watch));
      }
      if (op->stop_connectivity_watch != nullptr) {
        state_tracker_.RemoveWatcher(op->stop_connectivity_watch);
      }
      if (!op->goaway_error.ok()) {
        ++goaway_count_;
        goaway_reasons_.emplace_back(op->goaway_error.message());
      }
      if (!op->disconnect_with_error.ok()) {
        ++disconnect_count_;
        if (state_tracker_.state() != GRPC_CHANNEL_SHUTDOWN) {
          state_tracker_.SetState(GRPC_CHANNEL_SHUTDOWN,
                                  op->disconnect_with_error, "disconnected");
        }
      }
    }
    ExecCtx::Run(DEBUG_LOCATION, op->on_consumed, absl::OkStatus());
  }

  void SetPollset(grpc_stream*, grpc_pollset*) override {}
  void SetPollsetSet(grpc_stream*, grpc_pollset_set*) override {}
  void SetCallDestination(
      RefCountedPtr<UnstartedCallDestination> destination) override {
    absl::AnyInvocable<void()> cb;
    {
      MutexLock lock(mu_);
      ++set_call_destination_count_;
      if (!orphaned_) {
        call_destination_ = std::move(destination);
      }
      cb = std::move(on_set_call_destination_);
    }
    if (cb != nullptr) cb();
  }
  void SetOnSetCallDestination(absl::AnyInvocable<void()> cb) {
    MutexLock lock(mu_);
    on_set_call_destination_ = std::move(cb);
  }
  void StartWatch(RefCountedPtr<StateWatcher> /*watcher*/) override {}
  void StopWatch(RefCountedPtr<StateWatcher> /*watcher*/) override {}
  RefCountedPtr<channelz::SocketNode> GetSocketNode() const override {
    return nullptr;
  }

  size_t goaway_count() {
    MutexLock lock(mu_);
    return goaway_count_;
  }

  std::vector<std::string> goaway_reasons() {
    MutexLock lock(mu_);
    return goaway_reasons_;
  }

  RefCountedPtr<UnstartedCallDestination> call_destination() {
    MutexLock lock(mu_);
    return call_destination_;
  }

  size_t disconnect_count() {
    MutexLock lock(mu_);
    return disconnect_count_;
  }

  size_t watch_count() {
    MutexLock lock(mu_);
    return watch_count_;
  }

  size_t set_call_destination_count() {
    MutexLock lock(mu_);
    return set_call_destination_count_;
  }

  bool orphaned() {
    MutexLock lock(mu_);
    return orphaned_;
  }

 private:
  Mutex mu_;
  ConnectivityStateTracker state_tracker_{"fake_server_transport",
                                          GRPC_CHANNEL_READY};
  size_t goaway_count_ = 0;
  size_t disconnect_count_ = 0;
  size_t watch_count_ = 0;
  size_t set_call_destination_count_ = 0;
  bool orphaned_ = false;
  std::vector<std::string> goaway_reasons_;
  RefCountedPtr<UnstartedCallDestination> call_destination_;
  absl::AnyInvocable<void()> on_set_call_destination_;
};

class ServerConnectionManagementTest : public ::testing::Test {
 protected:
  void SetUp() override {
    time_source_ = std::make_unique<FakeTimeSource>(
        Timestamp::FromMillisecondsAfterProcessEpoch(100000));
    event_engine_ = std::make_shared<::testing::NiceMock<FakeEventEngine>>();
    args_ = CoreConfiguration::Get()
                .channel_args_preconditioning()
                .PreconditionChannelArgs(nullptr)
                .SetObject<EventEngine>(event_engine_);
    server_ = MakeOrphanable<Server>(args_);
    server_->AddListener(MakeOrphanable<FakeListener>());
    cq_ = grpc_completion_queue_create_for_next(nullptr);
    server_->RegisterCompletionQueue(cq_);
    {
      ExecCtx exec_ctx;
      server_->Start();
    }
    listener_state_ = ServerTestPeer(server_.get()).FirstListenerState();
    listener_state_->connection_quota()->SetMaxIncomingConnections(10);
  }

  void TearDown() override {
    if (server_ != nullptr) {
      {
        ExecCtx exec_ctx;
        server_->ShutdownAndNotify(cq_, reinterpret_cast<void*>(1));
        server_->CancelAllCalls();
      }
      event_engine_->DrainRunQueue();
      grpc_event ev = grpc_completion_queue_next(
          cq_, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
      EXPECT_EQ(ev.type, GRPC_OP_COMPLETE);
      EXPECT_EQ(ev.tag, reinterpret_cast<void*>(1));
      EXPECT_TRUE(ev.success);
      {
        ExecCtx exec_ctx;
        server_.reset();
      }
      event_engine_->DrainRunQueue();
    }
    grpc_completion_queue_destroy(cq_);
    time_source_.reset();
  }

  struct AddedConnection {
    ServerTestPeer::Connection* connection;
    RefCountedPtr<FakeServerTransport> transport;
  };

  AddedConnection AddActiveConnection(absl::string_view peer_address = "") {
    EXPECT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
        listener_state_->memory_quota(), "peer"));
    auto handshaking = MakeOrphanable<FakeHandshakingConnection>();
    auto* handshaking_ptr = handshaking.get();
    ChannelArgs conn_args = args_;
    if (!peer_address.empty()) {
      conn_args = conn_args.Set(GRPC_ARG_ENDPOINT_PEER_ADDRESS, peer_address);
    }
    auto handshake_args = listener_state_->AddHandshakingConnection(
        std::move(handshaking), conn_args, nullptr);
    EXPECT_TRUE(handshake_args.has_value());
    auto transport = MakeOrphanable<FakeServerTransport>();
    auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
    auto before =
        ServerTestPeer(server_.get()).ActiveConnections(listener_state_);
    absl::flat_hash_set<ServerTestPeer::Connection*> before_set(before.begin(),
                                                                before.end());
    {
      ExecCtx exec_ctx;
      EXPECT_TRUE(listener_state_->OnHandshakeDone(
          handshaking_ptr, std::move(transport), nullptr, *handshake_args));
    }
    event_engine_->DrainRunQueue();
    auto after =
        ServerTestPeer(server_.get()).ActiveConnections(listener_state_);
    ServerTestPeer::Connection* added = nullptr;
    for (auto* conn : after) {
      if (!before_set.contains(conn)) {
        added = conn;
        break;
      }
    }
    EXPECT_NE(added, nullptr);
    return {added, std::move(transport_ref)};
  }

  std::unique_ptr<FakeTimeSource> time_source_;
  std::shared_ptr<FakeEventEngine> event_engine_;
  ChannelArgs args_;
  OrphanablePtr<Server> server_;
  Server::ListenerState* listener_state_ = nullptr;
  grpc_completion_queue* cq_ = nullptr;
};

TEST_F(ServerConnectionManagementTest, OutOfOrderDrainGracePeriods) {
  ServerTestPeer peer(server_.get());
  auto conn_a = AddActiveConnection();
  auto conn_b = AddActiveConnection();

  // Start draining A with 1 hour.
  peer.StartDrainingConnection(listener_state_, conn_a.connection, "drain A",
                               Duration::Hours(1));
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_a.transport->goaway_count(), 1);
  EXPECT_EQ(conn_a.transport->disconnect_count(), 0);
  EXPECT_EQ(peer.DrainingBucketCount(), 1);
  ASSERT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(), std::chrono::hours(1));
  TaskHandle timer_a = event_engine_->LastTimerHandle();

  // Start draining B with 100 ms; timer should cancel and reschedule to 100 ms.
  peer.StartDrainingConnection(listener_state_, conn_b.connection, "drain B",
                               Duration::Milliseconds(100));
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_b.transport->goaway_count(), 1);
  EXPECT_EQ(peer.DrainingBucketCount(), 2);
  EXPECT_EQ(event_engine_->CancelCount(), 1);
  ASSERT_EQ(event_engine_->RunAfterCount(), 2);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(),
            std::chrono::milliseconds(100));
  TaskHandle timer_b = event_engine_->LastTimerHandle();
  EXPECT_NE(timer_a, timer_b);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 1);

  // Advance 100 ms and fire B's timer. Only B should disconnect.
  time_source_->Advance(Duration::Milliseconds(100));
  event_engine_->FireTimer(timer_b);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_b.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn_b.transport->orphaned());
  EXPECT_EQ(conn_a.transport->disconnect_count(), 0);
  EXPECT_FALSE(conn_a.transport->orphaned());
  EXPECT_EQ(peer.DrainingBucketCount(), 1);
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
  ASSERT_EQ(event_engine_->RunAfterCount(), 3);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(),
            std::chrono::hours(1) - std::chrono::milliseconds(100));
  TaskHandle timer_a2 = event_engine_->LastTimerHandle();

  // Advance remaining time and fire A's timer.
  time_source_->Advance(Duration::Hours(1) - Duration::Milliseconds(100));
  event_engine_->FireTimer(timer_a2);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_a.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn_a.transport->orphaned());
  EXPECT_EQ(peer.DrainingBucketCount(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 0);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());
}

TEST_F(ServerConnectionManagementTest, CoalescesEqualDeadlines) {
  ServerTestPeer peer(server_.get());
  auto conn_a = AddActiveConnection();
  auto conn_b = AddActiveConnection();

  peer.StartDrainingConnection(listener_state_, conn_a.connection, "drain A",
                               Duration::Seconds(10));
  TaskHandle timer = event_engine_->LastTimerHandle();
  peer.StartDrainingConnection(listener_state_, conn_b.connection, "drain B",
                               Duration::Seconds(10));
  event_engine_->DrainRunQueue();

  EXPECT_EQ(peer.DrainingBucketCount(), 1);
  EXPECT_EQ(peer.NumDrainingConnections(), 2);
  EXPECT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(event_engine_->CancelCount(), 0);

  time_source_->Advance(Duration::Seconds(10));
  event_engine_->FireTimer(timer);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_a.transport->disconnect_count(), 1);
  EXPECT_EQ(conn_b.transport->disconnect_count(), 1);
  EXPECT_EQ(peer.DrainingBucketCount(), 0);
}

TEST_F(ServerConnectionManagementTest, InfiniteGracePeriodSkipsTimer) {
  ServerTestPeer peer(server_.get());
  auto conn_inf = AddActiveConnection();
  auto conn_short = AddActiveConnection();

  peer.StartDrainingConnection(listener_state_, conn_inf.connection, "inf",
                               Duration::Infinity());
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_inf.transport->goaway_count(), 1);
  EXPECT_EQ(event_engine_->RunAfterCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());

  // Adding a finite deadline schedules a timer.
  peer.StartDrainingConnection(listener_state_, conn_short.connection, "short",
                               Duration::Seconds(10));
  EXPECT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 1);

  // Removing the finite connection cancels the timer and leaves no timer for
  // the infinite entry.
  peer.RemoveDrainingConnection(conn_short.connection);
  EXPECT_EQ(event_engine_->CancelCount(), 1);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
}

TEST_F(ServerConnectionManagementTest,
       FailedCancelDefersRescheduleNoDoubleCancel) {
  ServerTestPeer peer(server_.get());
  auto conn_a = AddActiveConnection();
  auto conn_b = AddActiveConnection();
  auto conn_c = AddActiveConnection();

  peer.StartDrainingConnection(listener_state_, conn_a.connection, "drain A",
                               Duration::Seconds(100));
  TaskHandle timer_a = event_engine_->LastTimerHandle();

  // Simulate timer_a already firing and blocked on mu_global_.
  event_engine_->FailNextCancel();
  peer.StartDrainingConnection(listener_state_, conn_b.connection, "drain B",
                               Duration::Seconds(10));
  EXPECT_EQ(event_engine_->CancelCount(), 1);
  EXPECT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(peer.DrainGraceTimerHandle(), TaskHandle::kInvalid);

  // Another earlier deadline before timer_a runs must NOT call Cancel() again
  // or spawn a duplicate timer.
  peer.StartDrainingConnection(listener_state_, conn_c.connection, "drain C",
                               Duration::Seconds(5));
  EXPECT_EQ(event_engine_->CancelCount(), 1);
  EXPECT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(peer.DrainGraceTimerHandle(), TaskHandle::kInvalid);

  // When in-flight timer_a finally runs (at t = 0), nothing disconnects and it
  // schedules a single timer for conn_c (5 s).
  event_engine_->FireTimer(timer_a);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_a.transport->disconnect_count(), 0);
  EXPECT_EQ(conn_b.transport->disconnect_count(), 0);
  EXPECT_EQ(conn_c.transport->disconnect_count(), 0);
  ASSERT_EQ(event_engine_->RunAfterCount(), 2);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(), std::chrono::seconds(5));
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 1);
}

TEST_F(ServerConnectionManagementTest,
       ImmediateTimerKInvalidTrackedAsInFlight) {
  ServerTestPeer peer(server_.get());
  auto conn_a = AddActiveConnection();
  auto conn_b = AddActiveConnection();

  // Zero grace period causes RunAfter() to return TaskHandle::kInvalid and
  // queue the callback via Run().
  peer.StartDrainingConnection(listener_state_, conn_a.connection, "zero",
                               Duration::Zero());
  EXPECT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(peer.DrainGraceTimerHandle(), TaskHandle::kInvalid);

  // Negative grace period arriving before the queued callback runs must not
  // call Cancel(kInvalid) or schedule a duplicate callback.
  peer.StartDrainingConnection(listener_state_, conn_b.connection, "neg",
                               Duration::Seconds(-1));
  EXPECT_EQ(event_engine_->CancelCount(), 0);
  EXPECT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(peer.DrainGraceTimerHandle(), TaskHandle::kInvalid);

  // Draining the run queue executes the single callback and disconnects both.
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_a.transport->disconnect_count(), 1);
  EXPECT_EQ(conn_b.transport->disconnect_count(), 1);
  EXPECT_EQ(peer.DrainingBucketCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());
}

TEST_F(ServerConnectionManagementTest, RemoveFrontBucketWhenCancelFails) {
  ServerTestPeer peer(server_.get());
  auto conn_a = AddActiveConnection();
  auto conn_b = AddActiveConnection();

  peer.StartDrainingConnection(listener_state_, conn_a.connection, "drain A",
                               Duration::Seconds(10));
  TaskHandle timer_a = event_engine_->LastTimerHandle();
  peer.StartDrainingConnection(listener_state_, conn_b.connection, "drain B",
                               Duration::Seconds(100));

  event_engine_->FailNextCancel();
  peer.RemoveDrainingConnection(conn_a.connection);
  // Empty bucket is erased immediately even when Cancel() returned false.
  EXPECT_EQ(peer.DrainingBucketCount(), 1);
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
  EXPECT_EQ(peer.DrainGraceTimerHandle(), TaskHandle::kInvalid);

  // Firing stale timer_a at t = 10 s must NOT prematurely disconnect conn_b.
  time_source_->Advance(Duration::Seconds(10));
  event_engine_->FireTimer(timer_a);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_b.transport->disconnect_count(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
  ASSERT_EQ(event_engine_->RunAfterCount(), 2);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(), std::chrono::seconds(90));
}

TEST_F(ServerConnectionManagementTest, EarlyTimerWakeupRearms) {
  ServerTestPeer peer(server_.get());
  auto conn = AddActiveConnection();

  peer.StartDrainingConnection(listener_state_, conn.connection, "drain",
                               Duration::Seconds(10));
  TaskHandle timer = event_engine_->LastTimerHandle();

  // Wake up 100 ms early.
  time_source_->Advance(Duration::Milliseconds(9900));
  event_engine_->FireTimer(timer);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->disconnect_count(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
  ASSERT_EQ(event_engine_->RunAfterCount(), 2);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(),
            std::chrono::milliseconds(100));
}

TEST_F(ServerConnectionManagementTest, StartDrainingEmptyIsNoOp) {
  ServerTestPeer peer(server_.get());
  peer.StartDrainingEmpty("empty", Duration::Seconds(5));
  EXPECT_EQ(peer.DrainingBucketCount(), 0);
  EXPECT_EQ(event_engine_->RunAfterCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());
}

TEST_F(ServerConnectionManagementTest, QuotaReleasedOnNullTransportTracked) {
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto handshaking = MakeOrphanable<FakeHandshakingConnection>();
  auto* handshaking_ptr = handshaking.get();
  ASSERT_TRUE(
      listener_state_
          ->AddHandshakingConnection(std::move(handshaking), args_, nullptr)
          .has_value());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(listener_state_->OnHandshakeDone(handshaking_ptr, nullptr,
                                                  nullptr, args_));
  }
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest, QuotaReleasedOnNullTransportUntracked) {
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto handshaking = MakeOrphanable<FakeHandshakingConnection>();
  auto* handshaking_ptr = handshaking.get();
  ASSERT_TRUE(
      listener_state_
          ->AddHandshakingConnection(std::move(handshaking), args_, nullptr)
          .has_value());
  ServerTestPeer(server_.get()).ClearHandshakingConnections(listener_state_);
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(listener_state_->OnHandshakeDone(handshaking_ptr, nullptr,
                                                  nullptr, args_));
  }
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest, QuotaReleasedOnSetupFailureTracked) {
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto handshaking = MakeOrphanable<FakeHandshakingConnection>();
  auto* handshaking_ptr = handshaking.get();
  ASSERT_TRUE(
      listener_state_
          ->AddHandshakingConnection(std::move(handshaking), args_, nullptr)
          .has_value());
  // Trigger ServerConfigSelectorInterceptor::Create() failure by passing a
  // non-object value for the channel arg.
  ChannelArgs bad_args =
      args_.Set(ServerConfigSelectorProvider::ChannelArgName(), 0);
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(listener_state_->OnHandshakeDone(
        handshaking_ptr, MakeOrphanable<FakeServerTransport>(), nullptr,
        bad_args));
  }
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest,
       QuotaReleasedOnceOnSetupFailureUntracked) {
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto handshaking = MakeOrphanable<FakeHandshakingConnection>();
  auto* handshaking_ptr = handshaking.get();
  ASSERT_TRUE(
      listener_state_
          ->AddHandshakingConnection(std::move(handshaking), args_, nullptr)
          .has_value());
  ServerTestPeer(server_.get()).ClearHandshakingConnections(listener_state_);
  ChannelArgs bad_args =
      args_.Set(ServerConfigSelectorProvider::ChannelArgName(), 0);
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(listener_state_->OnHandshakeDone(
        handshaking_ptr, MakeOrphanable<FakeServerTransport>(), nullptr,
        bad_args));
  }
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest, QuotaReleasedOnActiveConnectionClose) {
  auto conn = AddActiveConnection();
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  {
    ExecCtx exec_ctx;
    conn.transport->DisconnectWithError(
        absl::UnavailableError("client closed"));
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest,
       HeldSharedPtrDoesNotPinTransportOrQuotaAfterClose) {
  ServerTestPeer peer(server_.get());
  auto conn = AddActiveConnection();
  std::shared_ptr<ServerTestPeer::Connection> external_handle =
      peer.ShareActiveConnection(listener_state_, conn.connection);
  ASSERT_NE(external_handle, nullptr);
  std::weak_ptr<ServerTestPeer::Connection> weak_handle = external_handle;
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  {
    ExecCtx exec_ctx;
    conn.transport->DisconnectWithError(
        absl::UnavailableError("client closed"));
  }
  event_engine_->DrainRunQueue();

  // Even while an external shared_ptr keeps the hollowed-out Connection alive,
  // quota is released, the transport is orphaned, and the server has no open
  // connections.
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  EXPECT_TRUE(conn.transport->orphaned());
  EXPECT_FALSE(peer.HasOpenConnections());
  EXPECT_FALSE(weak_handle.expired());

  // Dropping the external shared_ptr without an ExecCtx destroys Connection.
  external_handle.reset();
  EXPECT_TRUE(weak_handle.expired());
}

TEST_F(ServerConnectionManagementTest,
       SetCallDestinationRunsAfterActiveRegistration) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto handshaking = MakeOrphanable<FakeHandshakingConnection>();
  auto* handshaking_ptr = handshaking.get();
  auto handshake_args = listener_state_->AddHandshakingConnection(
      std::move(handshaking), args_, nullptr);
  ASSERT_TRUE(handshake_args.has_value());

  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  size_t active_during_set_call_destination = 0;
  transport->SetOnSetCallDestination([&]() {
    active_during_set_call_destination =
        peer.ActiveConnections(listener_state_).size();
  });
  {
    ExecCtx exec_ctx;
    EXPECT_TRUE(listener_state_->OnHandshakeDone(
        handshaking_ptr, std::move(transport), nullptr, *handshake_args));
  }
  EXPECT_EQ(transport_ref->set_call_destination_count(), 1);
  EXPECT_EQ(active_during_set_call_destination, 1);
  EXPECT_EQ(transport_ref->watch_count(), 1);
}

TEST_F(ServerConnectionManagementTest,
       SetCallDestinationRunsAfterDrainingRegistration) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto handshaking = MakeOrphanable<FakeHandshakingConnection>();
  auto* handshaking_ptr = handshaking.get();
  auto handshake_args = listener_state_->AddHandshakingConnection(
      std::move(handshaking), args_, nullptr);
  ASSERT_TRUE(handshake_args.has_value());
  peer.ClearHandshakingConnections(listener_state_);

  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  size_t draining_during_set_call_destination = 0;
  transport->SetOnSetCallDestination([&]() {
    draining_during_set_call_destination = peer.NumDrainingConnections();
  });
  {
    ExecCtx exec_ctx;
    EXPECT_TRUE(listener_state_->OnHandshakeDone(
        handshaking_ptr, std::move(transport), nullptr, *handshake_args));
  }
  EXPECT_EQ(transport_ref->set_call_destination_count(), 1);
  EXPECT_EQ(draining_during_set_call_destination, 1);
  EXPECT_EQ(transport_ref->watch_count(), 1);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->goaway_count(), 1);
}

TEST_F(ServerConnectionManagementTest,
       DisconnectBetweenRegisterAndStartCleansUpWithoutQuotaDoubleRelease) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(peer.RunDisconnectBetweenRegisterAndStart(
        listener_state_, std::move(transport), args_,
        /*hold_connection_quota=*/true));
  }
  EXPECT_EQ(transport_ref->set_call_destination_count(), 0);
  EXPECT_EQ(transport_ref->watch_count(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 0);
  EXPECT_FALSE(peer.HasOpenConnections());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->disconnect_count(), 1);
  EXPECT_TRUE(transport_ref->orphaned());
}

TEST_F(ServerConnectionManagementTest,
       OnHandshakeDoneAfterShutdownPublishedDiscardsWithoutStarting) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto handshaking = MakeOrphanable<FakeHandshakingConnection>();
  auto* handshaking_ptr = handshaking.get();
  auto handshake_args = listener_state_->AddHandshakingConnection(
      std::move(handshaking), args_, nullptr);
  ASSERT_TRUE(handshake_args.has_value());

  {
    ExecCtx exec_ctx;
    server_->ShutdownAndNotify(cq_, reinterpret_cast<void*>(2));
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq_, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_EQ(ev.tag, reinterpret_cast<void*>(2));
  EXPECT_TRUE(ev.success);
  ASSERT_TRUE(peer.IsShutdownPublished());

  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(listener_state_->OnHandshakeDone(
        handshaking_ptr, std::move(transport), nullptr, *handshake_args));
  }
  EXPECT_EQ(transport_ref->set_call_destination_count(), 0);
  EXPECT_EQ(transport_ref->watch_count(), 0);
  EXPECT_FALSE(peer.HasOpenConnections());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->disconnect_count(), 1);
  EXPECT_TRUE(transport_ref->orphaned());
}

TEST_F(ServerConnectionManagementTest,
       ServerConnectionShutdownGracePeriodAndReason) {
  ServerTestPeer peer(server_.get());
  auto conn = AddActiveConnection("ipv4:127.0.0.1:4321");
  std::shared_ptr<experimental::ServerConnection> handle =
      peer.ShareActiveConnection(listener_state_, conn.connection);
  ASSERT_NE(handle, nullptr);

  // Invoke Shutdown() directly without an active ExecCtx (application thread).
  handle->Shutdown("load shedding", absl::Milliseconds(250));
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->goaway_count(), 1);
  EXPECT_THAT(conn.transport->goaway_reasons(),
              ::testing::ElementsAre("load shedding"));
  EXPECT_EQ(conn.transport->disconnect_count(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
  ASSERT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(),
            std::chrono::milliseconds(250));

  // Repeated Shutdown() on an already-draining connection is a no-op.
  handle->Shutdown("second call", absl::ZeroDuration());
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->goaway_count(), 1);
  EXPECT_EQ(conn.transport->disconnect_count(), 0);
  EXPECT_EQ(event_engine_->RunAfterCount(), 1);

  // Firing the grace timer disconnects the transport.
  TaskHandle timer = event_engine_->LastTimerHandle();
  time_source_->Advance(Duration::Milliseconds(250));
  event_engine_->FireTimer(timer);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn.transport->orphaned());
  EXPECT_EQ(peer.NumDrainingConnections(), 0);
}

TEST_F(ServerConnectionManagementTest,
       ServerConnectionShutdownDurationEdgeCases) {
  ServerTestPeer peer(server_.get());
  auto conn_zero = AddActiveConnection();
  auto conn_neg = AddActiveConnection();
  auto conn_subms = AddActiveConnection();
  auto conn_inf = AddActiveConnection();

  std::shared_ptr<experimental::ServerConnection> h_zero =
      peer.ShareActiveConnection(listener_state_, conn_zero.connection);
  std::shared_ptr<experimental::ServerConnection> h_neg =
      peer.ShareActiveConnection(listener_state_, conn_neg.connection);
  std::shared_ptr<experimental::ServerConnection> h_subms =
      peer.ShareActiveConnection(listener_state_, conn_subms.connection);
  std::shared_ptr<experimental::ServerConnection> h_inf =
      peer.ShareActiveConnection(listener_state_, conn_inf.connection);

  // InfiniteDuration sends GOAWAY with no forced-disconnect timer.
  h_inf->Shutdown("inf", absl::InfiniteDuration());
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_inf.transport->goaway_count(), 1);
  EXPECT_EQ(conn_inf.transport->disconnect_count(), 0);
  EXPECT_EQ(event_engine_->RunAfterCount(), 0);

  // Positive sub-millisecond duration clamps to Duration::Epsilon() (1 ms)
  // rather than disconnecting immediately.
  h_subms->Shutdown("subms", absl::Microseconds(100));
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_subms.transport->goaway_count(), 1);
  EXPECT_EQ(conn_subms.transport->disconnect_count(), 0);
  ASSERT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(),
            std::chrono::milliseconds(1));

  // Zero duration disconnects immediately when the run queue drains.
  h_zero->Shutdown("zero", absl::ZeroDuration());
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_zero.transport->goaway_count(), 1);
  EXPECT_EQ(conn_zero.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn_zero.transport->orphaned());

  // Negative duration is clamped to zero and disconnects immediately.
  h_neg->Shutdown("neg", absl::Seconds(-5));
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_neg.transport->goaway_count(), 1);
  EXPECT_EQ(conn_neg.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn_neg.transport->orphaned());

  // Sub-ms connection disconnects once 1 ms elapses (its timer was rescheduled
  // after the immediate timers drained).
  EXPECT_EQ(conn_subms.transport->disconnect_count(), 0);
  TaskHandle subms_timer = event_engine_->LastTimerHandle();
  time_source_->Advance(Duration::Milliseconds(1));
  event_engine_->FireTimer(subms_timer);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_subms.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn_subms.transport->orphaned());

  // InfiniteDuration connection is still alive until global server shutdown.
  EXPECT_EQ(conn_inf.transport->disconnect_count(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
}

TEST_F(ServerConnectionManagementTest,
       ServerConnectionPeerAddressAndPostDestroySafety) {
  ServerTestPeer peer(server_.get());
  auto conn_with_peer = AddActiveConnection("ipv4:127.0.0.1:54321");
  auto conn_without_peer = AddActiveConnection();
  std::shared_ptr<experimental::ServerConnection> h_with =
      peer.ShareActiveConnection(listener_state_, conn_with_peer.connection);
  std::shared_ptr<experimental::ServerConnection> h_without =
      peer.ShareActiveConnection(listener_state_, conn_without_peer.connection);
  ASSERT_NE(h_with, nullptr);
  ASSERT_NE(h_without, nullptr);

  EXPECT_EQ(h_with->peer_address(), "ipv4:127.0.0.1:54321");
  EXPECT_EQ(h_without->peer_address(), "");

  // LegacyAddConnection also populates peer_address().
  auto legacy_transport = MakeOrphanable<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    EXPECT_TRUE(
        server_
            ->LegacyAddConnection(
                std::move(legacy_transport), nullptr,
                args_.Set(GRPC_ARG_ENDPOINT_PEER_ADDRESS, "ipv6:[::1]:9999"))
            .ok());
  }
  event_engine_->DrainRunQueue();
  auto legacy_conns = peer.ActiveConnections(peer.LastListenerState());
  ASSERT_EQ(legacy_conns.size(), 1);
  std::shared_ptr<experimental::ServerConnection> h_legacy =
      peer.ShareActiveConnection(peer.LastListenerState(), legacy_conns[0]);
  ASSERT_NE(h_legacy, nullptr);
  EXPECT_EQ(h_legacy->peer_address(), "ipv6:[::1]:9999");

  // Shut down and destroy the server while retaining handles.
  {
    ExecCtx exec_ctx;
    server_->ShutdownAndNotify(cq_, reinterpret_cast<void*>(10));
    server_->CancelAllCalls();
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq_, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_EQ(ev.tag, reinterpret_cast<void*>(10));
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server_.reset();
  }
  event_engine_->DrainRunQueue();

  // Retained handles remain safe to inspect, shut down, and destroy without
  // an ExecCtx after Server has been destroyed.
  EXPECT_EQ(h_with->peer_address(), "ipv4:127.0.0.1:54321");
  EXPECT_EQ(h_legacy->peer_address(), "ipv6:[::1]:9999");
  h_with->Shutdown("after server destroy", absl::ZeroDuration());
  h_without->Shutdown("after server destroy", absl::ZeroDuration());
  h_legacy->Shutdown("after server destroy", absl::ZeroDuration());
}

TEST_F(ServerConnectionManagementTest,
       V3CallDestinationSetsCallConnectionContextOnArena) {
  ServerTestPeer peer(server_.get());
  auto conn = AddActiveConnection("ipv4:127.0.0.1:2222");
  std::shared_ptr<experimental::ServerConnection> handle =
      peer.ShareActiveConnection(listener_state_, conn.connection);
  ASSERT_NE(handle, nullptr);
  std::weak_ptr<experimental::ServerConnection> weak_handle = handle;

  RefCountedPtr<UnstartedCallDestination> dest =
      conn.transport->call_destination();
  ASSERT_NE(dest, nullptr);

  // Start a call through ConnectionContextCallDestination and verify
  // CallConnectionContext is populated on the call arena.
  {
    ExecCtx exec_ctx;
    auto arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<EventEngine>(event_engine_.get());
    Arena* raw_arena = arena.get();
    auto call = MakeCallPair(Arena::MakePooledForOverwrite<ClientMetadata>(),
                             std::move(arena));
    call.initiator.SpawnInfallible(
        "start_call", [dest, handler = std::move(call.handler)]() mutable {
          dest->StartCall(std::move(handler));
          return Empty{};
        });
    event_engine_->DrainRunQueue();
    auto* ctx = raw_arena->GetContext<CallConnectionContext>();
    ASSERT_NE(ctx, nullptr);
    EXPECT_EQ(ctx->connection, handle);
    EXPECT_EQ(ctx->connection->peer_address(), "ipv4:127.0.0.1:2222");

    call.initiator.SpawnInfallible("cancel_call", [&call]() {
      call.initiator.Cancel();
      return Empty{};
    });
    event_engine_->DrainRunQueue();
  }
  event_engine_->DrainRunQueue();

  // MakeCallDestination without a connection does not set the context.
  {
    ExecCtx exec_ctx;
    auto dest_no_conn = peer.MakeCallDestinationWithoutConnection(
        args_.SetObject(conn.transport.get()));
    ASSERT_TRUE(dest_no_conn.ok()) << dest_no_conn.status();
    auto arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<EventEngine>(event_engine_.get());
    Arena* raw_arena = arena.get();
    auto call = MakeCallPair(Arena::MakePooledForOverwrite<ClientMetadata>(),
                             std::move(arena));
    call.initiator.SpawnInfallible(
        "start_call_no_conn", [dest_no_conn = *dest_no_conn,
                               handler = std::move(call.handler)]() mutable {
          dest_no_conn->StartCall(std::move(handler));
          return Empty{};
        });
    event_engine_->DrainRunQueue();
    EXPECT_EQ(raw_arena->GetContext<CallConnectionContext>(), nullptr);
    call.initiator.SpawnInfallible("cancel_call", [&call]() {
      call.initiator.Cancel();
      return Empty{};
    });
    event_engine_->DrainRunQueue();
  }
  event_engine_->DrainRunQueue();

  // Closing the transport orphans ConnectionContextCallDestination and
  // releases its shared_ptr<ServerConnection>.
  dest.reset();
  {
    ExecCtx exec_ctx;
    conn.transport->DisconnectWithError(
        absl::UnavailableError("client closed"));
  }
  event_engine_->DrainRunQueue();
  EXPECT_TRUE(conn.transport->orphaned());
  EXPECT_FALSE(weak_handle.expired());
  handle.reset();
  EXPECT_TRUE(weak_handle.expired());
}

}  // namespace
}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc_core::ForceEnableExperiment("server_connection_management", true);
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

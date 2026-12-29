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
#include <utility>
#include <vector>

#include "src/core/call/call_destination.h"
#include "src/core/channelz/channelz.h"
#include "src/core/config/core_configuration.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/iomgr/resolved_address.h"
#include "src/core/lib/iomgr/sockaddr.h"
#include "src/core/lib/resource_quota/connection_quota.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/server/server.h"
#include "src/core/server/server_config_selector.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/status_helper.h"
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
namespace testing {

using grpc_event_engine::experimental::EventEngine;
using TaskHandle = EventEngine::TaskHandle;

class ListenerStateTestPeer {
 public:
  explicit ListenerStateTestPeer(Server::ListenerState* listener_state)
      : listener_state_(listener_state) {}

  template <typename OwnedConn>
  void AddActiveConnectionLocked(OwnedConn owned_connection)
      ABSL_NO_THREAD_SAFETY_ANALYSIS {
    listener_state_->active_connections_.insert(std::move(owned_connection));
  }

  template <typename Conn>
  auto ExtractActiveConnectionLocked(Conn* connection)
      ABSL_NO_THREAD_SAFETY_ANALYSIS {
    return listener_state_->ExtractActiveConnectionLocked(connection);
  }

  void ClearActiveConnectionsLocked() ABSL_NO_THREAD_SAFETY_ANALYSIS {
    listener_state_->active_connections_.clear();
  }

  template <typename Fn>
  void ForEachActiveConnectionLocked(Fn fn) ABSL_NO_THREAD_SAFETY_ANALYSIS {
    for (const auto& conn : listener_state_->active_connections_) {
      fn(conn);
    }
  }

 private:
  Server::ListenerState* listener_state_;
};

class ServerTestPeer {
 public:
  using Connection = Server::Connection;
  using OwningConnectionPtr = Server::OwningConnectionPtr;

  explicit ServerTestPeer(Server* server) : server_(server) {}

  Server::ListenerState* FirstListenerState() {
    return server_->listener_states_.front().get();
  }

  std::shared_ptr<Connection> MakeConnection(
      Server::ListenerState* listener_state, bool hold_connection_quota) {
    return std::make_shared<Connection>(listener_state->Ref(),
                                        hold_connection_quota);
  }

  absl::StatusOr<RefCountedPtr<UnstartedCallDestination>>
  PrepareCallLinkageForTransport(Connection* connection,
                                 OrphanablePtr<Transport> transport,
                                 const ChannelArgs& args) {
    return server_->PrepareCallLinkageForTransport(
        connection, std::move(transport), nullptr, args);
  }

  void RegisterActiveConnection(Server::ListenerState* listener_state,
                                std::shared_ptr<Connection> connection) {
    MutexLock lock(server_->mu_global_);
    ListenerStateTestPeer(listener_state)
        .AddActiveConnectionLocked(OwningConnectionPtr(std::move(connection)));
  }

  OwningConnectionPtr ExtractActiveConnection(
      Server::ListenerState* listener_state, Connection* connection) {
    MutexLock lock(server_->mu_global_);
    return ListenerStateTestPeer(listener_state)
        .ExtractActiveConnectionLocked(connection);
  }

  void ClearActiveConnections(Server::ListenerState* listener_state) {
    MutexLock lock(server_->mu_global_);
    ListenerStateTestPeer(listener_state).ClearActiveConnectionsLocked();
  }

  std::vector<Connection*> ActiveConnections(
      Server::ListenerState* listener_state) {
    MutexLock lock(server_->mu_global_);
    std::vector<Connection*> result;
    ListenerStateTestPeer(listener_state)
        .ForEachActiveConnectionLocked(
            [&result](const OwningConnectionPtr& conn) {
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
            [&result, target](const OwningConnectionPtr& conn) {
              if (conn.get() == target) result = conn.conn_;
            });
    return result;
  }

  size_t DrainingBucketCount() {
    MutexLock lock(server_->mu_global_);
    return server_->draining_connections_.size();
  }

  size_t NumDrainingConnections() {
    MutexLock lock(server_->mu_global_);
    return server_->NumDrainingConnectionsLocked();
  }

  std::optional<TaskHandle> DrainGraceTimerHandle() {
    MutexLock lock(server_->mu_global_);
    return server_->drain_grace_timer_handle_;
  }

  void StartDrainingEmpty(absl::string_view reason, Duration grace_period) {
    MutexLock lock(server_->mu_global_);
    Server::ConnectionSet empty;
    server_->StartDrainingConnectionsLocked(std::move(empty), reason,
                                            Timestamp::Now() + grace_period);
  }

  void StartDrainingConnection(Server::ListenerState* listener_state,
                               Connection* connection, absl::string_view reason,
                               Duration grace_period) {
    MutexLock lock(server_->mu_global_);
    auto owned = ListenerStateTestPeer(listener_state)
                     .ExtractActiveConnectionLocked(connection);
    ASSERT_NE(owned, nullptr);
    server_->StartDrainingConnectionLocked(std::move(owned), reason,
                                           Timestamp::Now() + grace_period);
  }

  void RemoveDrainingConnection(Connection* connection) {
    MutexLock lock(server_->mu_global_);
    server_->RemoveDrainingConnectionLocked(connection);
  }

  void DisconnectAllDrainingConnections() {
    MutexLock lock(server_->mu_global_);
    server_->DisconnectAllDrainingConnectionsLocked();
  }

  bool RunDisconnectBetweenDrainingRegisterAndStart(
      Server::ListenerState* listener_state, OrphanablePtr<Transport> transport,
      const ChannelArgs& args, bool hold_connection_quota) {
    auto connection = std::make_shared<Server::Connection>(
        listener_state->Ref(), hold_connection_quota);
    auto call_destination = server_->PrepareCallLinkageForTransport(
        connection.get(), std::move(transport), nullptr, args);
    EXPECT_TRUE(call_destination.ok()) << call_destination.status();
    if (!call_destination.ok()) return false;
    {
      MutexLock lock(server_->mu_global_);
      server_->StartDrainingConnectionLocked(
          Server::OwningConnectionPtr(connection), "Server shutdown",
          Timestamp::InfFuture());
      server_->DisconnectAllDrainingConnectionsLocked();
    }
    return connection->Start(connection, listener_state->Ref(),
                             std::move(*call_destination));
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
  FakeListener() {
    auto* sin = reinterpret_cast<grpc_sockaddr_in*>(addr_.addr);
    sin->sin_family = GRPC_AF_INET;
    addr_.len = sizeof(grpc_sockaddr_in);
  }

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

class FakeFilterStackTransport final : public FilterStackTransport {
 public:
  explicit FakeFilterStackTransport(int* orphan_count)
      : orphan_count_(orphan_count) {}

  void Orphan() override {
    {
      MutexLock lock(mu_);
      ++(*orphan_count_);
      if (state_tracker_.state() != GRPC_CHANNEL_SHUTDOWN) {
        state_tracker_.SetState(GRPC_CHANNEL_SHUTDOWN,
                                absl::UnavailableError("orphaned"), "orphaned");
      }
    }
    Unref();
  }

  FilterStackTransport* filter_stack_transport() override { return this; }
  ClientTransport* client_transport() override { return nullptr; }
  ServerTransport* server_transport() override { return nullptr; }
  absl::string_view GetTransportName() const override {
    return "FakeFilterStackTransport";
  }
  RefCountedPtr<channelz::SocketNode> GetSocketNode() const override {
    return nullptr;
  }
  void SetPollset(grpc_stream*, grpc_pollset*) override {}
  void SetPollsetSet(grpc_stream*, grpc_pollset_set*) override {}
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
        last_goaway_error_ = op->goaway_error;
      }
      if (!op->disconnect_with_error.ok()) {
        ++disconnect_count_;
        last_disconnect_status_ = op->disconnect_with_error;
        if (state_tracker_.state() != GRPC_CHANNEL_SHUTDOWN) {
          state_tracker_.SetState(GRPC_CHANNEL_SHUTDOWN,
                                  op->disconnect_with_error, "disconnected");
        }
      }
    }
    ExecCtx::Run(DEBUG_LOCATION, op->on_consumed, absl::OkStatus());
  }
  void StartWatch(RefCountedPtr<StateWatcher>) override {}
  void StopWatch(RefCountedPtr<StateWatcher>) override {}
  size_t SizeOfStream() const override { return 0; }
  void InitStream(grpc_stream*, grpc_stream_refcount*, const void*,
                  Arena*) override {}
  bool HackyDisableStreamOpBatchCoalescingInConnectedChannel() const override {
    return false;
  }
  void PerformStreamOp(grpc_stream*, grpc_transport_stream_op_batch*) override {
  }
  void DestroyStream(grpc_stream*, grpc_closure*) override {}

  size_t goaway_count() {
    MutexLock lock(mu_);
    return goaway_count_;
  }
  absl::Status last_goaway_error() {
    MutexLock lock(mu_);
    return last_goaway_error_;
  }
  size_t disconnect_count() {
    MutexLock lock(mu_);
    return disconnect_count_;
  }
  size_t watch_count() {
    MutexLock lock(mu_);
    return watch_count_;
  }

 private:
  Mutex mu_;
  int* orphan_count_;
  ConnectivityStateTracker state_tracker_{"fake_filter_stack_transport",
                                          GRPC_CHANNEL_READY};
  size_t goaway_count_ = 0;
  absl::Status last_goaway_error_;
  size_t disconnect_count_ = 0;
  absl::Status last_disconnect_status_;
  size_t watch_count_ = 0;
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
    {
      MutexLock lock(mu_);
      ++orphan_count_;
      if (state_tracker_.state() != GRPC_CHANNEL_SHUTDOWN) {
        state_tracker_.SetState(GRPC_CHANNEL_SHUTDOWN,
                                absl::UnavailableError("orphaned"), "orphaned");
      }
    }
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
        last_goaway_error_ = op->goaway_error;
      }
      if (!op->disconnect_with_error.ok()) {
        ++disconnect_count_;
        last_disconnect_status_ = op->disconnect_with_error;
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
      RefCountedPtr<UnstartedCallDestination> /*destination*/) override {
    absl::AnyInvocable<void()> cb;
    {
      MutexLock lock(mu_);
      ++set_call_destination_count_;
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
  absl::Status last_goaway_error() {
    MutexLock lock(mu_);
    return last_goaway_error_;
  }
  size_t disconnect_count() {
    MutexLock lock(mu_);
    return disconnect_count_;
  }
  absl::Status last_disconnect_status() {
    MutexLock lock(mu_);
    return last_disconnect_status_;
  }
  size_t watch_count() {
    MutexLock lock(mu_);
    return watch_count_;
  }
  size_t set_call_destination_count() {
    MutexLock lock(mu_);
    return set_call_destination_count_;
  }
  size_t orphan_count() {
    MutexLock lock(mu_);
    return orphan_count_;
  }
  bool orphaned() { return orphan_count() > 0; }

 private:
  Mutex mu_;
  ConnectivityStateTracker state_tracker_{"fake_server_transport",
                                          GRPC_CHANNEL_READY};
  size_t goaway_count_ = 0;
  absl::Status last_goaway_error_;
  size_t disconnect_count_ = 0;
  absl::Status last_disconnect_status_;
  size_t watch_count_ = 0;
  size_t set_call_destination_count_ = 0;
  size_t orphan_count_ = 0;
  absl::AnyInvocable<void()> on_set_call_destination_;
};

class ServerConnectionManagementTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!IsServerConnectionManagementEnabled()) {
      GTEST_SKIP() << "Requires server_connection_management experiment";
    }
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
    if (server_ == nullptr) return;
    {
      ExecCtx exec_ctx;
      // Clear any remaining active/draining connections before shutdown until
      // Server shutdown is wired to ListenerState and draining_connections_.
      ServerTestPeer peer(server_.get());
      peer.ClearActiveConnections(listener_state_);
      peer.DisconnectAllDrainingConnections();
    }
    event_engine_->DrainRunQueue();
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
    grpc_completion_queue_destroy(cq_);
    time_source_.reset();
  }

  struct AddedConnection {
    ServerTestPeer::Connection* connection;
    RefCountedPtr<FakeServerTransport> transport;
  };

  AddedConnection AddActiveConnection(bool hold_connection_quota = true) {
    ServerTestPeer peer(server_.get());
    if (hold_connection_quota) {
      EXPECT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
          listener_state_->memory_quota(), "peer"));
    }
    auto transport = MakeOrphanable<FakeServerTransport>();
    auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
    auto connection =
        peer.MakeConnection(listener_state_, hold_connection_quota);
    auto* conn_ptr = connection.get();
    {
      ExecCtx exec_ctx;
      auto call_destination = peer.PrepareCallLinkageForTransport(
          connection.get(), std::move(transport), args_);
      EXPECT_TRUE(call_destination.ok()) << call_destination.status();
      if (call_destination.ok()) {
        peer.RegisterActiveConnection(listener_state_, connection);
        EXPECT_TRUE(connection->Start(connection, listener_state_->Ref(),
                                      std::move(*call_destination)));
      }
    }
    event_engine_->DrainRunQueue();
    return {conn_ptr, std::move(transport_ref)};
  }

  std::unique_ptr<FakeTimeSource> time_source_;
  std::shared_ptr<FakeEventEngine> event_engine_;
  ChannelArgs args_;
  OrphanablePtr<Server> server_;
  Server::ListenerState* listener_state_ = nullptr;
  grpc_completion_queue* cq_ = nullptr;
};

TEST_F(ServerConnectionManagementTest, OwningConnectionPtrMoveAndReset) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      2);

  ServerTestPeer::OwningConnectionPtr empty;
  EXPECT_FALSE(static_cast<bool>(empty));
  EXPECT_EQ(empty, nullptr);
  ServerTestPeer::OwningConnectionPtr null_ptr(nullptr);
  EXPECT_EQ(null_ptr, nullptr);

  auto conn1 =
      peer.MakeConnection(listener_state_, /*hold_connection_quota=*/true);
  auto conn2 =
      peer.MakeConnection(listener_state_, /*hold_connection_quota=*/true);
  ServerTestPeer::OwningConnectionPtr owner1(conn1);
  EXPECT_TRUE(static_cast<bool>(owner1));
  EXPECT_NE(owner1, nullptr);
  EXPECT_EQ(owner1.get(), conn1.get());

  // Move-construct transfers ownership without closing.
  ServerTestPeer::OwningConnectionPtr owner1_moved(std::move(owner1));
  EXPECT_EQ(owner1, nullptr);  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(owner1_moved.get(), conn1.get());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      2);

  // Move-assign closes the displaced target (conn1) and takes over conn2.
  ServerTestPeer::OwningConnectionPtr owner2(conn2);
  owner1_moved = std::move(owner2);
  EXPECT_EQ(owner2, nullptr);  // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(owner1_moved.get(), conn2.get());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  // Explicit reset closes conn2; second reset is a no-op.
  owner1_moved.reset();
  EXPECT_EQ(owner1_moved, nullptr);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  owner1_moved.reset();
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest, PrepareAndStartV3ConnectionLifecycle) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));

  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  size_t active_during_set_call_destination = 0;
  transport->SetOnSetCallDestination([&]() {
    active_during_set_call_destination =
        peer.ActiveConnections(listener_state_).size();
  });

  auto connection =
      peer.MakeConnection(listener_state_, /*hold_connection_quota=*/true);
  absl::StatusOr<RefCountedPtr<UnstartedCallDestination>> call_destination;
  {
    ExecCtx exec_ctx;
    call_destination = peer.PrepareCallLinkageForTransport(
        connection.get(), std::move(transport), args_);
  }
  ASSERT_TRUE(call_destination.ok()) << call_destination.status();
  EXPECT_NE(*call_destination, nullptr);
  // Prepare must not start call acceptance or connectivity watching.
  EXPECT_EQ(transport_ref->set_call_destination_count(), 0);
  EXPECT_EQ(transport_ref->watch_count(), 0);

  peer.RegisterActiveConnection(listener_state_, connection);
  {
    ExecCtx exec_ctx;
    EXPECT_TRUE(connection->Start(connection, listener_state_->Ref(),
                                  std::move(*call_destination)));
  }
  EXPECT_EQ(transport_ref->set_call_destination_count(), 1);
  EXPECT_EQ(active_during_set_call_destination, 1);
  EXPECT_EQ(transport_ref->watch_count(), 1);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  // Transport disconnect triggers ConnectivityWatcher -> RemoveConnectionLocked
  // -> Close() -> quota release + async orphan.
  {
    ExecCtx exec_ctx;
    transport_ref->DisconnectWithError(absl::UnavailableError("client closed"));
  }
  EXPECT_TRUE(peer.ActiveConnections(listener_state_).empty());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  event_engine_->DrainRunQueue();
  EXPECT_TRUE(transport_ref->orphaned());
}

TEST_F(ServerConnectionManagementTest,
       PrepareV3FailureOrphansTransportAndDoesNotReleaseQuota) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));

  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  auto connection =
      peer.MakeConnection(listener_state_, /*hold_connection_quota=*/true);
  // Trigger ServerConfigSelectorInterceptor::Create() failure by passing a
  // non-object value for the channel arg.
  ChannelArgs bad_args =
      args_.Set(ServerConfigSelectorProvider::ChannelArgName(), 0);
  {
    ExecCtx exec_ctx;
    auto call_destination = peer.PrepareCallLinkageForTransport(
        connection.get(), std::move(transport), bad_args);
    EXPECT_FALSE(call_destination.ok());
  }
  EXPECT_EQ(transport_ref->orphan_count(), 1);
  // Prepare failure does not call Close(); caller remains responsible for
  // releasing quota.
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  listener_state_->connection_quota()->ReleaseConnections(1);
}

TEST_F(ServerConnectionManagementTest,
       PrepareV1FilterInitFailureOrphansTransportOnce) {
  ServerTestPeer peer(server_.get());
  auto connection =
      peer.MakeConnection(listener_state_, /*hold_connection_quota=*/false);
  ChannelArgs bad_args =
      args_.Set(ServerConfigSelectorProvider::ChannelArgName(), 0);
  int orphan_count = 0;
  {
    ExecCtx exec_ctx;
    auto call_destination = peer.PrepareCallLinkageForTransport(
        connection.get(),
        MakeOrphanable<FakeFilterStackTransport>(&orphan_count), bad_args);
    EXPECT_FALSE(call_destination.ok());
  }
  EXPECT_EQ(orphan_count, 1);
}

TEST_F(ServerConnectionManagementTest, PrepareAndStartV1ConnectionLifecycle) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));

  int orphan_count = 0;
  auto transport = MakeOrphanable<FakeFilterStackTransport>(&orphan_count);
  auto transport_ref = transport->RefAsSubclass<FakeFilterStackTransport>();
  auto connection =
      peer.MakeConnection(listener_state_, /*hold_connection_quota=*/true);
  absl::StatusOr<RefCountedPtr<UnstartedCallDestination>> call_destination;
  {
    ExecCtx exec_ctx;
    call_destination = peer.PrepareCallLinkageForTransport(
        connection.get(), std::move(transport), args_);
  }
  ASSERT_TRUE(call_destination.ok()) << call_destination.status();
  // v1 returns a null call_destination.
  EXPECT_EQ(*call_destination, nullptr);
  EXPECT_EQ(transport_ref->watch_count(), 0);

  peer.RegisterActiveConnection(listener_state_, connection);
  {
    ExecCtx exec_ctx;
    EXPECT_TRUE(connection->Start(connection, listener_state_->Ref(),
                                  std::move(*call_destination)));
  }
  EXPECT_EQ(transport_ref->watch_count(), 1);

  // SendGoaway forwards through V1ChannelTransport to the FilterStackTransport.
  connection->SendGoaway("v1 drain");
  EXPECT_EQ(transport_ref->goaway_count(), 0);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->goaway_count(), 1);
  EXPECT_EQ(transport_ref->last_goaway_error().message(), "v1 drain");
  intptr_t http2_error = -1;
  EXPECT_TRUE(grpc_error_get_int(transport_ref->last_goaway_error(),
                                 StatusIntProperty::kHttp2Error, &http2_error));
  EXPECT_EQ(http2_error,
            static_cast<intptr_t>(http2::Http2ErrorCode::kNoError));

  // Transport disconnect cleans up active connection, releases quota, and
  // orphans V1ChannelTransport -> FakeFilterStackTransport asynchronously.
  {
    ExecCtx exec_ctx;
    transport_ref->DisconnectWithError(absl::UnavailableError("client closed"));
  }
  EXPECT_TRUE(peer.ActiveConnections(listener_state_).empty());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(orphan_count, 1);
}

TEST_F(ServerConnectionManagementTest, SendGoawayDispatchesAsyncWithNoError) {
  auto conn = AddActiveConnection();
  conn.connection->SendGoaway("test drain reason");
  // Must hop through EventEngine rather than calling transport synchronously.
  EXPECT_EQ(conn.transport->goaway_count(), 0);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->goaway_count(), 1);
  EXPECT_EQ(conn.transport->disconnect_count(), 0);
  EXPECT_FALSE(conn.transport->orphaned());
  EXPECT_EQ(conn.transport->last_goaway_error().code(),
            absl::StatusCode::kUnavailable);
  EXPECT_EQ(conn.transport->last_goaway_error().message(), "test drain reason");
  intptr_t http2_error = -1;
  EXPECT_TRUE(grpc_error_get_int(conn.transport->last_goaway_error(),
                                 StatusIntProperty::kHttp2Error, &http2_error));
  EXPECT_EQ(http2_error,
            static_cast<intptr_t>(http2::Http2ErrorCode::kNoError));

  // After DisconnectImmediately(), SendGoaway() is a no-op.
  conn.connection->DisconnectImmediately(
      absl::UnavailableError("disconnecting"));
  conn.connection->SendGoaway("ignored");
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->goaway_count(), 1);
}

TEST_F(ServerConnectionManagementTest,
       DisconnectImmediatelyDispatchesAsyncAndIsIdempotent) {
  auto conn = AddActiveConnection();
  conn.connection->DisconnectImmediately(
      absl::UnavailableError("Cancelling all calls"));
  // Must hop through EventEngine rather than disconnecting synchronously.
  EXPECT_EQ(conn.transport->disconnect_count(), 0);
  EXPECT_FALSE(conn.transport->orphaned());

  // Second DisconnectImmediately() is a no-op.
  conn.connection->DisconnectImmediately(absl::UnavailableError("duplicate"));
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->disconnect_count(), 1);
  EXPECT_EQ(conn.transport->last_disconnect_status().message(),
            "Cancelling all calls");
  EXPECT_EQ(conn.transport->orphan_count(), 1);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest,
       CloseReleasesQuotaOnlyWhenHeldAndIsIdempotent) {
  ServerTestPeer peer(server_.get());
  auto conn_without_quota =
      AddActiveConnection(/*hold_connection_quota=*/false);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  auto owned_no_quota = peer.ExtractActiveConnection(
      listener_state_, conn_without_quota.connection);
  ASSERT_NE(owned_no_quota, nullptr);
  owned_no_quota->Close();
  owned_no_quota->Close();
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_without_quota.transport->disconnect_count(), 1);
  EXPECT_EQ(conn_without_quota.transport->orphan_count(), 1);

  auto conn_with_quota = AddActiveConnection(/*hold_connection_quota=*/true);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  auto owned_with_quota =
      peer.ExtractActiveConnection(listener_state_, conn_with_quota.connection);
  ASSERT_NE(owned_with_quota, nullptr);
  owned_with_quota->Close();
  // Second Close() must not double-release quota or re-disconnect.
  owned_with_quota->Close();
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_with_quota.transport->disconnect_count(), 1);
  EXPECT_EQ(conn_with_quota.transport->orphan_count(), 1);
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
  // quota is released, the transport is orphaned, and the connection is removed
  // from active tracking.
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  EXPECT_TRUE(conn.transport->orphaned());
  EXPECT_TRUE(peer.ActiveConnections(listener_state_).empty());
  EXPECT_FALSE(weak_handle.expired());

  // Dropping the external shared_ptr without an ExecCtx destroys Connection.
  external_handle.reset();
  EXPECT_TRUE(weak_handle.expired());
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
  auto connection =
      peer.MakeConnection(listener_state_, /*hold_connection_quota=*/true);
  {
    ExecCtx exec_ctx;
    auto call_destination = peer.PrepareCallLinkageForTransport(
        connection.get(), std::move(transport), args_);
    ASSERT_TRUE(call_destination.ok()) << call_destination.status();
    peer.RegisterActiveConnection(listener_state_, connection);
    // Simulate DisconnectImmediately() racing between register and Start().
    connection->DisconnectImmediately(
        absl::UnavailableError("Cancelling all calls"));
    EXPECT_FALSE(connection->Start(connection, listener_state_->Ref(),
                                   std::move(*call_destination)));
  }
  EXPECT_EQ(transport_ref->set_call_destination_count(), 0);
  EXPECT_EQ(transport_ref->watch_count(), 0);
  EXPECT_TRUE(peer.ActiveConnections(listener_state_).empty());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->disconnect_count(), 1);
  EXPECT_EQ(transport_ref->orphan_count(), 1);
}

TEST_F(ServerConnectionManagementTest,
       CloseBetweenRegisterAndStartReturnsFalseWithoutStarting) {
  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));

  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  auto connection =
      peer.MakeConnection(listener_state_, /*hold_connection_quota=*/true);
  {
    ExecCtx exec_ctx;
    auto call_destination = peer.PrepareCallLinkageForTransport(
        connection.get(), std::move(transport), args_);
    ASSERT_TRUE(call_destination.ok()) << call_destination.status();
    peer.RegisterActiveConnection(listener_state_, connection);
    // Simulate removing/closing the connection between register and Start().
    peer.ClearActiveConnections(listener_state_);
    EXPECT_FALSE(connection->Start(connection, listener_state_->Ref(),
                                   std::move(*call_destination)));
  }
  EXPECT_EQ(transport_ref->set_call_destination_count(), 0);
  EXPECT_EQ(transport_ref->watch_count(), 0);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->disconnect_count(), 1);
  EXPECT_EQ(transport_ref->orphan_count(), 1);
}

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

TEST_F(ServerConnectionManagementTest,
       ExpiredConnectionsStayTrackedInInfFutureUntilTransportShutdown) {
  ServerTestPeer peer(server_.get());
  auto conn = AddActiveConnection();

  peer.StartDrainingConnection(listener_state_, conn.connection, "drain",
                               Duration::Seconds(10));
  TaskHandle timer = event_engine_->LastTimerHandle();
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->goaway_count(), 1);

  // Fire timer without draining run queue yet: connection moves to InfFuture()
  // bucket with no re-armed timer until async DisconnectWithError() runs.
  time_source_->Advance(Duration::Seconds(10));
  event_engine_->FireTimer(timer);
  EXPECT_EQ(conn.transport->disconnect_count(), 0);
  EXPECT_EQ(peer.DrainingBucketCount(), 1);
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  // Draining run queue delivers DisconnectWithError -> ConnectivityWatcher ->
  // RemoveDrainingConnectionLocked -> Close() -> quota released & orphaned.
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn.transport->orphaned());
  EXPECT_EQ(peer.DrainingBucketCount(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 0);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest,
       FiniteExpiryMergesIntoExistingInfiniteGraceBucket) {
  ServerTestPeer peer(server_.get());
  auto conn_inf = AddActiveConnection();
  auto conn_short = AddActiveConnection();

  peer.StartDrainingConnection(listener_state_, conn_inf.connection, "inf",
                               Duration::Infinity());
  peer.StartDrainingConnection(listener_state_, conn_short.connection, "short",
                               Duration::Seconds(10));
  TaskHandle timer = event_engine_->LastTimerHandle();
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_inf.transport->goaway_count(), 1);
  EXPECT_EQ(conn_short.transport->goaway_count(), 1);
  EXPECT_EQ(peer.DrainingBucketCount(), 2);
  EXPECT_EQ(peer.NumDrainingConnections(), 2);

  // Fire timer without draining run queue yet: conn_short merges into the
  // existing InfFuture() bucket alongside conn_inf without overwriting it.
  time_source_->Advance(Duration::Seconds(10));
  event_engine_->FireTimer(timer);
  EXPECT_EQ(conn_inf.transport->disconnect_count(), 0);
  EXPECT_FALSE(conn_inf.transport->orphaned());
  EXPECT_EQ(peer.DrainingBucketCount(), 1);
  EXPECT_EQ(peer.NumDrainingConnections(), 2);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());

  // After draining run queue, only conn_short disconnects and is removed;
  // conn_inf remains open and tracked in the InfFuture() bucket.
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_short.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn_short.transport->orphaned());
  EXPECT_EQ(conn_inf.transport->disconnect_count(), 0);
  EXPECT_FALSE(conn_inf.transport->orphaned());
  EXPECT_EQ(peer.DrainingBucketCount(), 1);
  EXPECT_EQ(peer.NumDrainingConnections(), 1);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
}

TEST_F(ServerConnectionManagementTest,
       DisconnectAllDrainingConnectionsDisconnectsAndClearsTimers) {
  ServerTestPeer peer(server_.get());
  auto conn_a = AddActiveConnection();
  auto conn_b = AddActiveConnection();

  peer.StartDrainingConnection(listener_state_, conn_a.connection, "drain A",
                               Duration::Seconds(10));
  peer.StartDrainingConnection(listener_state_, conn_b.connection, "drain B",
                               Duration::Infinity());
  EXPECT_EQ(peer.DrainingBucketCount(), 2);
  EXPECT_EQ(peer.NumDrainingConnections(), 2);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 1);

  peer.DisconnectAllDrainingConnections();
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_a.transport->disconnect_count(), 1);
  EXPECT_EQ(conn_b.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn_a.transport->orphaned());
  EXPECT_TRUE(conn_b.transport->orphaned());
  EXPECT_EQ(peer.DrainingBucketCount(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 0);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest,
       DisconnectDrainingConnectionBetweenRegisterAndStartCleansUp) {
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
    EXPECT_FALSE(peer.RunDisconnectBetweenDrainingRegisterAndStart(
        listener_state_, std::move(transport), args_,
        /*hold_connection_quota=*/true));
  }
  EXPECT_EQ(transport_ref->set_call_destination_count(), 0);
  EXPECT_EQ(transport_ref->watch_count(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 0);
  EXPECT_EQ(peer.DrainingBucketCount(), 0);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->disconnect_count(), 1);
  EXPECT_TRUE(transport_ref->orphaned());
}

TEST_F(ServerConnectionManagementTest,
       LegacyAddConnectionNullTransportReturnsUnavailable) {
  ExecCtx exec_ctx;
  absl::Status status = server_->LegacyAddConnection(nullptr, nullptr, args_);
  EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
}

TEST_F(ServerConnectionManagementTest,
       LegacyAddConnectionV3FailureOrphansTransportOnce) {
  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  // Trigger ServerConfigSelectorInterceptor::Create() failure by passing a
  // non-object value for the channel arg.
  ChannelArgs bad_args =
      args_.Set(ServerConfigSelectorProvider::ChannelArgName(), 0);
  {
    ExecCtx exec_ctx;
    absl::Status status =
        server_->LegacyAddConnection(std::move(transport), nullptr, bad_args);
    EXPECT_FALSE(status.ok());
  }
  EXPECT_EQ(transport_ref->orphan_count(), 1);
}

TEST_F(ServerConnectionManagementTest,
       LegacyAddConnectionV1FailureOrphansTransportOnce) {
  // Trigger server channel stack filter initialization failure by passing a
  // non-object value for the channel arg.
  ChannelArgs bad_args =
      args_.Set(ServerConfigSelectorProvider::ChannelArgName(), 0);
  int orphan_count = 0;
  {
    ExecCtx exec_ctx;
    absl::Status status = server_->LegacyAddConnection(
        MakeOrphanable<FakeFilterStackTransport>(&orphan_count), nullptr,
        bad_args);
    EXPECT_FALSE(status.ok());
  }
  EXPECT_EQ(orphan_count, 1);
}

}  // namespace
}  // namespace testing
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

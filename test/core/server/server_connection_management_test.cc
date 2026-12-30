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
#include <grpc/credentials.h>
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
#include "src/core/credentials/transport/transport_credentials.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/handshaker/endpoint_info/endpoint_info_handshaker.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/iomgr/resolved_address.h"
#include "src/core/lib/iomgr/sockaddr.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/connection_quota.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/server/server.h"
#include "src/core/server/server_config_selector.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/json/json.h"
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
#include "absl/container/flat_hash_set.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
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

  void ClearHandshakingConnectionsLocked() ABSL_NO_THREAD_SAFETY_ANALYSIS {
    listener_state_->handshaking_connections_.clear();
  }

  void AddHandshakingConnectionDirectlyLocked(
      OrphanablePtr<Orphanable> handshaking_connection)
      ABSL_NO_THREAD_SAFETY_ANALYSIS {
    listener_state_->handshaking_connections_.emplace(
        std::move(handshaking_connection));
  }

  bool IsStartedLocked() ABSL_NO_THREAD_SAFETY_ANALYSIS {
    return listener_state_->state_ == Server::ListenerState::State::kStarted;
  }

 private:
  Server::ListenerState* listener_state_;
};

class ServerTestPeer {
 public:
  using Connection = Server::Connection;
  using OwningConnectionPtr = Server::OwningConnectionPtr;

  explicit ServerTestPeer(Server* server) : server_(server) {}

  RefCountedPtr<Server> Ref() { return server_->Ref(); }

  Server::ListenerState* FirstListenerState() {
    return server_->listener_states_.front().get();
  }

  Server::ListenerState* LegacyListenerState() {
    MutexLock lock(server_->mu_global_);
    return server_->legacy_listener_state_.get();
  }

  absl::StatusOr<RefCountedPtr<UnstartedCallDestination>>
  MakeCallDestinationWithoutConnection(const ChannelArgs& args) {
    return server_->MakeCallDestination(args, /*cq_idx=*/0);
  }

  std::shared_ptr<Connection> MakeConnection(
      Server::ListenerState* listener_state, bool hold_connection_quota,
      const ChannelArgs& args = ChannelArgs()) {
    return std::make_shared<Connection>(listener_state->Ref(), args,
                                        hold_connection_quota);
  }

  absl::StatusOr<RefCountedPtr<UnstartedCallDestination>>
  PrepareCallLinkageForTransport(const std::shared_ptr<Connection>& connection,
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

  size_t NumListenerStates() {
    MutexLock lock(server_->mu_global_);
    return server_->listener_states_.size();
  }

  bool IsListenerStarted(Server::ListenerState* listener_state) {
    MutexLock lock(server_->mu_global_);
    return ListenerStateTestPeer(listener_state).IsStartedLocked();
  }

  size_t DrainingBucketCount() {
    MutexLock lock(server_->mu_global_);
    return server_->draining_connections_.size();
  }

  size_t NumHandshakingConnections() {
    MutexLock lock(server_->mu_global_);
    return server_->NumHandshakingConnectionsLocked();
  }

  size_t NumActiveConnections() {
    MutexLock lock(server_->mu_global_);
    return server_->NumActiveConnectionsLocked();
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

  void DrainConnections(Server::ListenerState* listener_state,
                        absl::string_view reason, Duration grace_period) {
    MutexLock lock(server_->mu_global_);
    listener_state->DrainConnectionsLocked(reason, grace_period);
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
        listener_state->Ref(), args, hold_connection_quota);
    auto call_destination = server_->PrepareCallLinkageForTransport(
        connection, std::move(transport), nullptr, args);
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
          Timestamp::InfFuture());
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

  void AddHandshakingConnectionDirectly(
      Server::ListenerState* listener_state,
      OrphanablePtr<Orphanable> handshaking_connection) {
    MutexLock lock(server_->mu_global_);
    ListenerStateTestPeer(listener_state)
        .AddHandshakingConnectionDirectlyLocked(
            std::move(handshaking_connection));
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
  explicit FakeListener(int* start_count = nullptr, int* orphan_count = nullptr,
                        absl::AnyInvocable<void()> on_start = nullptr)
      : start_count_(start_count),
        orphan_count_(orphan_count),
        on_start_(std::move(on_start)) {
    auto* sin = reinterpret_cast<grpc_sockaddr_in*>(addr_.addr);
    sin->sin_family = GRPC_AF_INET;
    addr_.len = sizeof(grpc_sockaddr_in);
  }

  void Start() override {
    if (start_count_ != nullptr) ++(*start_count_);
    if (on_start_ != nullptr) on_start_();
  }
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
    if (orphan_count_ != nullptr) ++(*orphan_count_);
    if (on_destroy_done_ != nullptr) {
      ExecCtx::Run(DEBUG_LOCATION, on_destroy_done_, absl::OkStatus());
    }
    Unref();
  }

 private:
  grpc_resolved_address addr_{};
  grpc_closure* on_destroy_done_ = nullptr;
  int* start_count_ = nullptr;
  int* orphan_count_ = nullptr;
  absl::AnyInvocable<void()> on_start_;
};

class FakeConnectionManager final
    : public ServerConfigFetcher::ConnectionManager {
 public:
  explicit FakeConnectionManager(
      absl::AnyInvocable<void()> on_update_channel_args = nullptr)
      : on_update_channel_args_(std::move(on_update_channel_args)) {}

  void Orphaned() override {}
  absl::StatusOr<ChannelArgs> UpdateChannelArgsForConnection(
      const ChannelArgs& args, grpc_endpoint* /*tcp*/) override {
    if (on_update_channel_args_ != nullptr) on_update_channel_args_();
    return args.SetObject(RefCountedPtr<grpc_server_credentials>(
        grpc_insecure_server_credentials_create()));
  }

 private:
  absl::AnyInvocable<void()> on_update_channel_args_;
};

class FakeConfigFetcher final : public ServerConfigFetcher {
 public:
  explicit FakeConfigFetcher(
      absl::AnyInvocable<void(WatcherInterface*)> on_start_watch = nullptr)
      : on_start_watch_(std::move(on_start_watch)) {}

  void StartWatch(std::string /*listening_address*/,
                  std::unique_ptr<WatcherInterface> watcher) override {
    watcher_ = std::move(watcher);
    if (on_start_watch_ != nullptr) on_start_watch_(watcher_.get());
  }

  void CancelWatch(WatcherInterface* watcher) override {
    EXPECT_EQ(watcher, watcher_.get());
    ++cancel_watch_count_;
    watcher_.reset();
  }

  grpc_pollset_set* interested_parties() override { return nullptr; }

  WatcherInterface* watcher() const { return watcher_.get(); }
  int cancel_watch_count() const { return cancel_watch_count_; }

 private:
  absl::AnyInvocable<void(WatcherInterface*)> on_start_watch_;
  std::unique_ptr<WatcherInterface> watcher_;
  int cancel_watch_count_ = 0;
};

class FakeHandshakingConnection final : public Orphanable {
 public:
  explicit FakeHandshakingConnection(bool* orphaned = nullptr)
      : orphaned_(orphaned) {}

  void Orphan() override {
    if (orphaned_ != nullptr) *orphaned_ = true;
    delete this;
  }

 private:
  bool* orphaned_ = nullptr;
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
    RefCountedPtr<UnstartedCallDestination> destination;
    {
      MutexLock lock(mu_);
      ++orphan_count_;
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
      RefCountedPtr<UnstartedCallDestination> destination) override {
    absl::AnyInvocable<void()> cb;
    {
      MutexLock lock(mu_);
      ++set_call_destination_count_;
      if (orphan_count_ == 0) {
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
  std::vector<std::string> goaway_reasons_;
  RefCountedPtr<UnstartedCallDestination> call_destination_;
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
    if (cq_ != nullptr) grpc_completion_queue_destroy(cq_);
    time_source_.reset();
  }

  struct AddedConnection {
    ServerTestPeer::Connection* connection;
    RefCountedPtr<FakeServerTransport> transport;
  };

  AddedConnection AddActiveConnection(absl::string_view peer_address = "",
                                      bool hold_connection_quota = true) {
    if (!hold_connection_quota) {
      ServerTestPeer peer(server_.get());
      auto transport = MakeOrphanable<FakeServerTransport>();
      auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
      ChannelArgs conn_args = args_;
      if (!peer_address.empty()) {
        conn_args = conn_args.Set(GRPC_ARG_ENDPOINT_PEER_ADDRESS, peer_address);
      }
      auto connection = peer.MakeConnection(
          listener_state_, /*hold_connection_quota=*/false, conn_args);
      auto* conn_ptr = connection.get();
      {
        ExecCtx exec_ctx;
        auto call_destination = peer.PrepareCallLinkageForTransport(
            connection, std::move(transport), conn_args);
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
        connection, std::move(transport), args_);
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
        connection, std::move(transport), bad_args);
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
        connection, MakeOrphanable<FakeFilterStackTransport>(&orphan_count),
        bad_args);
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
        connection, std::move(transport), args_);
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
      AddActiveConnection(/*peer_address=*/"", /*hold_connection_quota=*/false);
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

  auto conn_with_quota =
      AddActiveConnection(/*peer_address=*/"", /*hold_connection_quota=*/true);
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
  // quota is released, the transport is orphaned, and the server has no open
  // connections.
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  EXPECT_TRUE(conn.transport->orphaned());
  EXPECT_TRUE(peer.ActiveConnections(listener_state_).empty());
  EXPECT_FALSE(peer.HasOpenConnections());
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
        connection, std::move(transport), args_);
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
        connection, std::move(transport), args_);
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
       CancelAllCallsBetweenRegisterAndStartCleansUpWithoutQuotaDoubleRelease) {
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
  auto legacy_conns = peer.ActiveConnections(peer.LegacyListenerState());
  ASSERT_EQ(legacy_conns.size(), 1);
  std::shared_ptr<experimental::ServerConnection> h_legacy =
      peer.ShareActiveConnection(peer.LegacyListenerState(), legacy_conns[0]);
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

TEST_F(ServerConnectionManagementTest,
       ShutdownAndNotifyAtomicallyRejectsNewHandshakesAndLegacyConnections) {
  ServerTestPeer peer(server_.get());
  {
    ExecCtx exec_ctx;
    server_->ShutdownAndNotify(cq_, reinterpret_cast<void*>(2));
  }
  // Before DrainRunQueue() runs FinishStop(), listeners must already be
  // kStopped so neither handshaking nor legacy connections enter active state.
  EXPECT_FALSE(peer.IsShutdownPublished());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  bool handshaking_orphaned = false;
  auto handshaking =
      MakeOrphanable<FakeHandshakingConnection>(&handshaking_orphaned);
  auto handshake_args = listener_state_->AddHandshakingConnection(
      std::move(handshaking), args_, nullptr);
  EXPECT_FALSE(handshake_args.has_value());
  EXPECT_TRUE(handshaking_orphaned);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);

  auto legacy_transport = MakeOrphanable<FakeServerTransport>();
  auto legacy_transport_ref =
      legacy_transport->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    absl::Status status = server_->LegacyAddConnection(
        std::move(legacy_transport), nullptr, args_);
    EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
  }
  EXPECT_EQ(peer.NumActiveConnections(), 0u);
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);
  EXPECT_EQ(legacy_transport_ref->set_call_destination_count(), 0);
  EXPECT_EQ(legacy_transport_ref->watch_count(), 0);

  {
    ExecCtx exec_ctx;
    server_->CancelAllCalls();
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq_, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_EQ(ev.tag, reinterpret_cast<void*>(2));
  EXPECT_TRUE(ev.success);
}

TEST_F(ServerConnectionManagementTest,
       StopListeningOrphansHandshakingAsyncAndKeepsActiveConnections) {
  auto server = MakeOrphanable<Server>(args_);
  int orphan_count = 0;
  server->AddListener(
      MakeOrphanable<FakeListener>(/*start_count=*/nullptr, &orphan_count));
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  ServerTestPeer peer(server.get());
  Server::ListenerState* listener_state = peer.FirstListenerState();
  listener_state->connection_quota()->SetMaxIncomingConnections(10);

  // Add one active connection.
  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  auto active_hs = MakeOrphanable<FakeHandshakingConnection>();
  auto* active_hs_ptr = active_hs.get();
  auto active_args = listener_state->AddHandshakingConnection(
      std::move(active_hs), args_, nullptr);
  ASSERT_TRUE(active_args.has_value());
  auto active_transport = MakeOrphanable<FakeServerTransport>();
  auto active_transport_ref =
      active_transport->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    ASSERT_TRUE(listener_state->OnHandshakeDone(
        active_hs_ptr, std::move(active_transport), nullptr, *active_args));
  }

  // Add one handshaking connection.
  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  bool hs_orphaned = false;
  auto hs = MakeOrphanable<FakeHandshakingConnection>(&hs_orphaned);
  auto* hs_ptr = hs.get();
  auto hs_args =
      listener_state->AddHandshakingConnection(std::move(hs), args_, nullptr);
  ASSERT_TRUE(hs_args.has_value());

  {
    ExecCtx exec_ctx;
    server->StopListening();
  }
  // State transitions to kStopped synchronously; orphaning happens async.
  EXPECT_FALSE(hs_orphaned);
  EXPECT_EQ(orphan_count, 0);
  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  EXPECT_FALSE(
      listener_state
          ->AddHandshakingConnection(
              MakeOrphanable<FakeHandshakingConnection>(), args_, nullptr)
          .has_value());

  // Second StopListening() is a no-op.
  {
    ExecCtx exec_ctx;
    server->StopListening();
  }
  event_engine_->DrainRunQueue();
  EXPECT_TRUE(hs_orphaned);
  EXPECT_EQ(orphan_count, 1);
  // Active connection remains active with no GOAWAY.
  EXPECT_EQ(peer.NumActiveConnections(), 1u);
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);
  EXPECT_EQ(active_transport_ref->goaway_count(), 0);

  // Late OnHandshakeDone() for the removed handshaking connection drains.
  auto late_transport = MakeOrphanable<FakeServerTransport>();
  auto late_transport_ref =
      late_transport->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    EXPECT_TRUE(listener_state->OnHandshakeDone(
        hs_ptr, std::move(late_transport), nullptr, *hs_args));
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(peer.NumActiveConnections(), 1u);
  EXPECT_EQ(peer.NumDrainingConnections(), 1u);
  EXPECT_EQ(late_transport_ref->goaway_count(), 1);

  {
    ExecCtx exec_ctx;
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
    server->CancelAllCalls();
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST_F(ServerConnectionManagementTest, ConfigUpdateAfterShutdownIsIgnored) {
  auto config_fetcher = MakeRefCounted<FakeConfigFetcher>();
  auto server = MakeOrphanable<Server>(
      args_.SetObject<ServerConfigFetcher>(config_fetcher));
  int start_count = 0;
  int orphan_count = 0;
  server->AddListener(
      MakeOrphanable<FakeListener>(&start_count, &orphan_count));
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  ASSERT_NE(config_fetcher->watcher(), nullptr);
  EXPECT_EQ(start_count, 0);

  {
    ExecCtx exec_ctx;
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
  }
  // Deliver config updates before FinishStop() cancels the watch.
  {
    ExecCtx exec_ctx;
    config_fetcher->watcher()->UpdateConnectionManager(
        MakeRefCounted<FakeConnectionManager>());
    config_fetcher->watcher()->StopServing();
  }
  EXPECT_EQ(start_count, 0);
  EXPECT_EQ(config_fetcher->cancel_watch_count(), 0);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(config_fetcher->cancel_watch_count(), 1);
  EXPECT_EQ(orphan_count, 1);
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST_F(ServerConnectionManagementTest,
       StopWhileListenerStartInFlightDefersFinishStop) {
  auto config_fetcher = MakeRefCounted<FakeConfigFetcher>();
  auto server = MakeOrphanable<Server>(
      args_.SetObject<ServerConfigFetcher>(config_fetcher));
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  int start_count = 0;
  int orphan_count = 0;
  bool hs_orphaned = false;
  Server::ListenerState* listener_state = nullptr;
  server->AddListener(
      MakeOrphanable<FakeListener>(&start_count, &orphan_count, [&]() {
        ServerTestPeer peer(server.get());
        peer.AddHandshakingConnectionDirectly(
            listener_state,
            MakeOrphanable<FakeHandshakingConnection>(&hs_orphaned));
        server->StopListening();
        EXPECT_FALSE(hs_orphaned);
        event_engine_->DrainRunQueue();
        // Handshaking connection is orphaned immediately, while FinishStop() is
        // deferred until listener_->Start() returns.
        EXPECT_TRUE(hs_orphaned);
        EXPECT_EQ(orphan_count, 0);
        EXPECT_EQ(config_fetcher->cancel_watch_count(), 0);
        server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
        event_engine_->DrainRunQueue();
        EXPECT_EQ(orphan_count, 0);
        EXPECT_FALSE(peer.IsShutdownPublished());
      }));
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  listener_state = ServerTestPeer(server.get()).FirstListenerState();
  ASSERT_NE(config_fetcher->watcher(), nullptr);

  {
    ExecCtx exec_ctx;
    config_fetcher->watcher()->UpdateConnectionManager(
        MakeRefCounted<FakeConnectionManager>());
  }
  EXPECT_EQ(start_count, 1);
  // FinishStop() is scheduled asynchronously once Start() returns.
  EXPECT_EQ(orphan_count, 0);
  EXPECT_EQ(config_fetcher->cancel_watch_count(), 0);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(config_fetcher->cancel_watch_count(), 1);
  EXPECT_EQ(orphan_count, 1);
  EXPECT_TRUE(ServerTestPeer(server.get()).IsShutdownPublished());
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST_F(ServerConnectionManagementTest,
       SynchronousInitialConfigInStartWatchStartsListener) {
  auto config_fetcher = MakeRefCounted<FakeConfigFetcher>(
      [](ServerConfigFetcher::WatcherInterface* watcher) {
        watcher->UpdateConnectionManager(
            MakeRefCounted<FakeConnectionManager>());
      });
  auto server = MakeOrphanable<Server>(
      args_.SetObject<ServerConfigFetcher>(config_fetcher));
  int start_count = 0;
  server->AddListener(MakeOrphanable<FakeListener>(&start_count));
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  ServerTestPeer peer(server.get());
  EXPECT_EQ(start_count, 1);
  EXPECT_TRUE(peer.IsListenerStarted(peer.FirstListenerState()));
  {
    ExecCtx exec_ctx;
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST_F(ServerConnectionManagementTest,
       SynchronousStopServingInStartWatchStartsOnLaterConfig) {
  auto config_fetcher = MakeRefCounted<FakeConfigFetcher>(
      [](ServerConfigFetcher::WatcherInterface* watcher) {
        watcher->StopServing();
      });
  auto server = MakeOrphanable<Server>(
      args_.SetObject<ServerConfigFetcher>(config_fetcher));
  int start_count = 0;
  server->AddListener(MakeOrphanable<FakeListener>(&start_count));
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  EXPECT_EQ(start_count, 0);
  {
    ExecCtx exec_ctx;
    config_fetcher->watcher()->UpdateConnectionManager(
        MakeRefCounted<FakeConnectionManager>());
  }
  ServerTestPeer peer(server.get());
  EXPECT_EQ(start_count, 1);
  EXPECT_TRUE(peer.IsListenerStarted(peer.FirstListenerState()));
  {
    ExecCtx exec_ctx;
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST_F(ServerConnectionManagementTest,
       LegacyAddConnectionDuringRealListenerStartIsActive) {
  auto server = MakeOrphanable<Server>(args_);
  RefCountedPtr<FakeServerTransport> legacy_transport_ref;
  server->AddListener(MakeOrphanable<FakeListener>(
      /*start_count=*/nullptr, /*orphan_count=*/nullptr, [&]() {
        auto transport = MakeOrphanable<FakeServerTransport>();
        legacy_transport_ref = transport->RefAsSubclass<FakeServerTransport>();
        EXPECT_TRUE(
            server->LegacyAddConnection(std::move(transport), nullptr, args_)
                .ok());
      }));
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  event_engine_->DrainRunQueue();
  ServerTestPeer peer(server.get());
  EXPECT_EQ(peer.NumListenerStates(), 1u);
  EXPECT_EQ(peer.NumActiveConnections(), 1u);
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);
  ASSERT_NE(legacy_transport_ref, nullptr);
  EXPECT_EQ(legacy_transport_ref->goaway_count(), 0);

  {
    ExecCtx exec_ctx;
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
    server->CancelAllCalls();
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST_F(ServerConnectionManagementTest,
       ZeroListenerServerShutsDownImmediatelyAndDrainsLegacyConnections) {
  auto server = MakeOrphanable<Server>(args_);
  // Before Start(), LegacyAddConnection() returns Unavailable and orphans.
  {
    auto pre_start_transport = MakeOrphanable<FakeServerTransport>();
    auto pre_start_ref =
        pre_start_transport->RefAsSubclass<FakeServerTransport>();
    ExecCtx exec_ctx;
    absl::Status status = server->LegacyAddConnection(
        std::move(pre_start_transport), nullptr, args_);
    EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
    EXPECT_TRUE(pre_start_ref->orphaned());
  }
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  ServerTestPeer peer(server.get());
  EXPECT_EQ(peer.NumListenerStates(), 0u);
  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    ASSERT_TRUE(
        server->LegacyAddConnection(std::move(transport), nullptr, args_).ok());
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
  }
  EXPECT_FALSE(peer.IsShutdownPublished());
  EXPECT_EQ(peer.NumActiveConnections(), 0u);
  EXPECT_EQ(peer.NumDrainingConnections(), 1u);
  {
    ExecCtx exec_ctx;
    server->CancelAllCalls();
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->disconnect_count(), 1);
  EXPECT_TRUE(peer.IsShutdownPublished());
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);

  // With no connections, shutdown finishes immediately without DrainRunQueue().
  auto idle_server = MakeOrphanable<Server>(args_);
  grpc_completion_queue* idle_cq =
      grpc_completion_queue_create_for_next(nullptr);
  idle_server->RegisterCompletionQueue(idle_cq);
  {
    ExecCtx exec_ctx;
    idle_server->Start();
    idle_server->ShutdownAndNotify(idle_cq, reinterpret_cast<void*>(2));
  }
  EXPECT_TRUE(ServerTestPeer(idle_server.get()).IsShutdownPublished());
  grpc_event idle_ev = grpc_completion_queue_next(
      idle_cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(idle_ev.type, GRPC_OP_COMPLETE);
  EXPECT_EQ(idle_ev.tag, reinterpret_cast<void*>(2));
  EXPECT_TRUE(idle_ev.success);
  {
    ExecCtx exec_ctx;
    idle_server.reset();
  }
  grpc_completion_queue_destroy(idle_cq);
}

Json::Object GetServerChannelzProperties(Server* server) {
  Json json = server->channelz_node()->RenderJson();
  EXPECT_EQ(json.type(), Json::Type::kObject);
  auto it_info = json.object().find("additionalInfo");
  if (it_info == json.object().end() ||
      it_info->second.type() != Json::Type::kArray) {
    return {};
  }
  for (const auto& item : it_info->second.array()) {
    if (item.type() != Json::Type::kObject) continue;
    auto it_name = item.object().find("name");
    if (it_name != item.object().end() &&
        it_name->second.type() == Json::Type::kString &&
        it_name->second.string() == "server") {
      auto it_value = item.object().find("value");
      if (it_value != item.object().end() &&
          it_value->second.type() == Json::Type::kObject) {
        return it_value->second.object();
      }
    }
  }
  return {};
}

TEST_F(ServerConnectionManagementTest,
       ChannelzAddDataReportsNewCountsAndExcludesLegacyListener) {
  auto server =
      MakeOrphanable<Server>(args_.Set(GRPC_ARG_ENABLE_CHANNELZ, true));
  ASSERT_NE(server->channelz_node(), nullptr);
  server->AddListener(MakeOrphanable<FakeListener>());
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  ServerTestPeer peer(server.get());
  Server::ListenerState* listener_state = peer.FirstListenerState();
  listener_state->connection_quota()->SetMaxIncomingConnections(10);

  // 1 handshaking connection.
  peer.AddHandshakingConnectionDirectly(
      listener_state, MakeOrphanable<FakeHandshakingConnection>());
  // 1 active connection on the real listener.
  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  auto hs1 = MakeOrphanable<FakeHandshakingConnection>();
  auto* hs1_ptr = hs1.get();
  auto hs1_args =
      listener_state->AddHandshakingConnection(std::move(hs1), args_, nullptr);
  ASSERT_TRUE(hs1_args.has_value());
  {
    ExecCtx exec_ctx;
    ASSERT_TRUE(listener_state->OnHandshakeDone(
        hs1_ptr, MakeOrphanable<FakeServerTransport>(), nullptr, *hs1_args));
  }
  // 1 draining connection on the real listener.
  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  auto hs2 = MakeOrphanable<FakeHandshakingConnection>();
  auto* hs2_ptr = hs2.get();
  auto hs2_args =
      listener_state->AddHandshakingConnection(std::move(hs2), args_, nullptr);
  ASSERT_TRUE(hs2_args.has_value());
  {
    ExecCtx exec_ctx;
    ASSERT_TRUE(listener_state->OnHandshakeDone(
        hs2_ptr, MakeOrphanable<FakeServerTransport>(), nullptr, *hs2_args));
  }
  auto active = peer.ActiveConnections(listener_state);
  ASSERT_EQ(active.size(), 2u);
  {
    ExecCtx exec_ctx;
    peer.StartDrainingConnection(listener_state, active.back(), "test",
                                 Duration::Infinity());
  }
  // 1 active connection via LegacyAddConnection().
  {
    ExecCtx exec_ctx;
    ASSERT_TRUE(server
                    ->LegacyAddConnection(MakeOrphanable<FakeServerTransport>(),
                                          nullptr, args_)
                    .ok());
  }

  auto expect_num = [](const Json::Object& props, absl::string_view key,
                       absl::string_view expected) {
    auto it = props.find(std::string(key));
    ASSERT_NE(it, props.end()) << "missing key: " << key;
    EXPECT_EQ(it->second.type(), Json::Type::kNumber) << "key: " << key;
    EXPECT_EQ(it->second.string(), expected) << "key: " << key;
  };
  {
    Json::Object props = GetServerChannelzProperties(server.get());
    expect_num(props, "num_handshaking_connections", "1");
    expect_num(props, "num_active_connections", "2");
    expect_num(props, "num_draining_connections", "1");
    expect_num(props, "num_listener_states", "1");
    expect_num(props, "listeners_destroyed", "0");
    EXPECT_EQ(props.find("num_channels"), props.end());
    EXPECT_EQ(props.find("num_connections"), props.end());
  }

  {
    ExecCtx exec_ctx;
    server->StopListening();
  }
  event_engine_->DrainRunQueue();
  {
    Json::Object props = GetServerChannelzProperties(server.get());
    expect_num(props, "num_handshaking_connections", "0");
    expect_num(props, "num_active_connections", "2");
    expect_num(props, "num_draining_connections", "1");
    expect_num(props, "num_listener_states", "1");
    expect_num(props, "listeners_destroyed", "1");
  }

  {
    ExecCtx exec_ctx;
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
    server->CancelAllCalls();
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);

  // Hold a ref across Orphan() and verify AddData() stays safe once
  // listener_states_ and legacy_listener_state_ are moved out under mu_global_.
  auto server_ref = peer.Ref();
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  {
    Json::Object props = GetServerChannelzProperties(server_ref.get());
    expect_num(props, "num_handshaking_connections", "0");
    expect_num(props, "num_active_connections", "0");
    expect_num(props, "num_draining_connections", "0");
    expect_num(props, "num_listener_states", "0");
  }
  {
    ExecCtx exec_ctx;
    server_ref.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST_F(ServerConnectionManagementTest,
       OnDrainGraceTimerKeepsConnectionsTrackedUntilShutdown) {
  ServerTestPeer peer(server_.get());
  auto conn = AddActiveConnection();
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  peer.StartDrainingConnection(listener_state_, conn.connection, "drain",
                               Duration::Seconds(10));
  TaskHandle timer = event_engine_->LastTimerHandle();
  {
    ExecCtx exec_ctx;
    server_->ShutdownAndNotify(cq_, reinterpret_cast<void*>(2));
  }
  // Destroy the listener; shutdown stays unpublished while conn is draining.
  event_engine_->DrainRunQueue();
  EXPECT_FALSE(peer.IsShutdownPublished());

  // Expire the grace timer, but do NOT run the queued DisconnectWithError yet.
  time_source_->Advance(Duration::Seconds(10));
  event_engine_->FireTimer(timer);
  EXPECT_EQ(conn.transport->disconnect_count(), 0);
  EXPECT_FALSE(conn.transport->orphaned());
  EXPECT_EQ(peer.NumDrainingConnections(), 1u);
  EXPECT_EQ(peer.DrainingBucketCount(), 1u);
  EXPECT_TRUE(peer.HasOpenConnections());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  EXPECT_FALSE(peer.IsShutdownPublished());
  // Moved to InfFuture() bucket, so no timer is re-armed.
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0u);
  EXPECT_FALSE(peer.DrainGraceTimerHandle().has_value());

  // Running DisconnectWithError notifies ConnectivityWatcher and finishes.
  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn.transport->orphaned());
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);
  EXPECT_EQ(peer.DrainingBucketCount(), 0u);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  EXPECT_TRUE(peer.IsShutdownPublished());
  grpc_event ev = grpc_completion_queue_next(
      cq_, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_EQ(ev.tag, reinterpret_cast<void*>(2));
  EXPECT_TRUE(ev.success);
}

TEST_F(ServerConnectionManagementTest,
       OnDrainGraceTimerMergesIntoExistingInfFutureBucket) {
  ServerTestPeer peer(server_.get());
  auto conn_inf = AddActiveConnection();
  auto conn_short = AddActiveConnection();
  peer.StartDrainingConnection(listener_state_, conn_inf.connection, "inf",
                               Duration::Infinity());
  peer.StartDrainingConnection(listener_state_, conn_short.connection, "short",
                               Duration::Seconds(5));
  TaskHandle timer = event_engine_->LastTimerHandle();
  event_engine_->DrainRunQueue();

  time_source_->Advance(Duration::Seconds(5));
  event_engine_->FireTimer(timer);
  EXPECT_EQ(peer.DrainingBucketCount(), 1u);
  EXPECT_EQ(peer.NumDrainingConnections(), 2u);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0u);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(conn_short.transport->disconnect_count(), 1);
  EXPECT_TRUE(conn_short.transport->orphaned());
  EXPECT_EQ(conn_inf.transport->disconnect_count(), 0);
  EXPECT_FALSE(conn_inf.transport->orphaned());
  EXPECT_EQ(peer.NumDrainingConnections(), 1u);
}

TEST_F(ServerConnectionManagementTest,
       LateOnHandshakeDoneAfterCancelAllCallsDiscardsWithoutDraining) {
  ServerTestPeer peer(server_.get());
  auto active = AddActiveConnection();
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto hs = MakeOrphanable<FakeHandshakingConnection>();
  auto* hs_ptr = hs.get();
  auto hs_args =
      listener_state_->AddHandshakingConnection(std::move(hs), args_, nullptr);
  ASSERT_TRUE(hs_args.has_value());

  {
    ExecCtx exec_ctx;
    server_->ShutdownAndNotify(cq_, reinterpret_cast<void*>(2));
    server_->CancelAllCalls();
  }
  // shutdown_published_ is still false, while calls_cancelled_ is true.
  ASSERT_FALSE(peer.IsShutdownPublished());

  auto late_transport = MakeOrphanable<FakeServerTransport>();
  auto late_ref = late_transport->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(listener_state_->OnHandshakeDone(
        hs_ptr, std::move(late_transport), nullptr, *hs_args));
  }
  EXPECT_EQ(late_ref->set_call_destination_count(), 0);
  EXPECT_EQ(late_ref->watch_count(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 1u);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  event_engine_->DrainRunQueue();
  EXPECT_EQ(late_ref->goaway_count(), 0);
  EXPECT_EQ(late_ref->disconnect_count(), 1);
  EXPECT_TRUE(late_ref->orphaned());
  EXPECT_TRUE(active.transport->orphaned());
  EXPECT_TRUE(peer.IsShutdownPublished());
  grpc_event ev = grpc_completion_queue_next(
      cq_, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_EQ(ev.tag, reinterpret_cast<void*>(2));
  EXPECT_TRUE(ev.success);
}

TEST_F(ServerConnectionManagementTest,
       UntrackedOnHandshakeDoneUsesLastDrainDeadline) {
  ServerTestPeer peer(server_.get());
  auto add_hs = [&]() {
    EXPECT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
        listener_state_->memory_quota(), "peer"));
    auto hs = MakeOrphanable<FakeHandshakingConnection>();
    Orphanable* ptr = hs.get();
    auto handshake_args = listener_state_->AddHandshakingConnection(
        std::move(hs), args_, nullptr);
    EXPECT_TRUE(handshake_args.has_value());
    return std::make_pair(ptr, *handshake_args);
  };

  // Coalesces into the exact existing drain deadline bucket.
  auto active = AddActiveConnection();
  auto [hs1_ptr, hs1_args] = add_hs();
  peer.DrainConnections(listener_state_, "config update",
                        Duration::Seconds(30));
  TaskHandle timer = event_engine_->LastTimerHandle();
  EXPECT_EQ(event_engine_->RunAfterCount(), 1u);

  time_source_->Advance(Duration::Seconds(10));
  auto t1 = MakeOrphanable<FakeServerTransport>();
  auto t1_ref = t1->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    EXPECT_TRUE(listener_state_->OnHandshakeDone(hs1_ptr, std::move(t1),
                                                 nullptr, hs1_args));
  }
  EXPECT_EQ(peer.DrainingBucketCount(), 1u);
  EXPECT_EQ(peer.NumDrainingConnections(), 2u);
  EXPECT_EQ(event_engine_->RunAfterCount(), 1u);

  time_source_->Advance(Duration::Seconds(20));
  event_engine_->FireTimer(timer);
  event_engine_->DrainRunQueue();
  EXPECT_TRUE(active.transport->orphaned());
  EXPECT_TRUE(t1_ref->orphaned());
  EXPECT_EQ(t1_ref->goaway_count(), 1);
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);

  // Zero-grace drain updates last_drain_deadline_ even with no active
  // connections, so a late OnHandshakeDone() is discarded without starting.
  auto [hs2_ptr, hs2_args] = add_hs();
  peer.DrainConnections(listener_state_, "zero grace", Duration::Zero());
  auto t2 = MakeOrphanable<FakeServerTransport>();
  auto t2_ref = t2->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(listener_state_->OnHandshakeDone(hs2_ptr, std::move(t2),
                                                  nullptr, hs2_args));
  }
  EXPECT_EQ(t2_ref->set_call_destination_count(), 0);
  EXPECT_EQ(t2_ref->watch_count(), 0);
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0u);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(t2_ref->goaway_count(), 0);
  EXPECT_EQ(t2_ref->disconnect_count(), 1);
  EXPECT_TRUE(t2_ref->orphaned());

  // StopListening() resets a stale expired deadline back to InfFuture().
  auto [hs3_ptr, hs3_args] = add_hs();
  {
    ExecCtx exec_ctx;
    server_->StopListening();
  }
  auto t3 = MakeOrphanable<FakeServerTransport>();
  auto t3_ref = t3->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    EXPECT_TRUE(listener_state_->OnHandshakeDone(hs3_ptr, std::move(t3),
                                                 nullptr, hs3_args));
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(peer.NumDrainingConnections(), 1u);
  EXPECT_EQ(event_engine_->ActiveTimerCount(), 0u);
  EXPECT_EQ(t3_ref->goaway_count(), 1);
  EXPECT_EQ(t3_ref->disconnect_count(), 0);
}

TEST_F(ServerConnectionManagementTest,
       LegacyAddConnectionAfterStopListeningReturnsUnavailableAndDiscards) {
  ServerTestPeer peer(server_.get());
  {
    ExecCtx exec_ctx;
    server_->StopListening();
  }
  auto transport = MakeOrphanable<FakeServerTransport>();
  auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    absl::Status status =
        server_->LegacyAddConnection(std::move(transport), nullptr, args_);
    EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
  }
  EXPECT_EQ(peer.NumActiveConnections(), 0u);
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);
  EXPECT_EQ(transport_ref->set_call_destination_count(), 0);
  EXPECT_EQ(transport_ref->watch_count(), 0);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport_ref->goaway_count(), 0);
  EXPECT_EQ(transport_ref->disconnect_count(), 1);
  EXPECT_TRUE(transport_ref->orphaned());
}

TEST_F(ServerConnectionManagementTest,
       FilterInitFailureOrphansV1TransportOnce) {
  ChannelArgs bad_args =
      args_.Set(ServerConfigSelectorProvider::ChannelArgName(), 0);
  // Via OnHandshakeDone().
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto hs = MakeOrphanable<FakeHandshakingConnection>();
  auto* hs_ptr = hs.get();
  ASSERT_TRUE(
      listener_state_->AddHandshakingConnection(std::move(hs), args_, nullptr)
          .has_value());
  int orphan_count = 0;
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(listener_state_->OnHandshakeDone(
        hs_ptr, MakeOrphanable<FakeFilterStackTransport>(&orphan_count),
        nullptr, bad_args));
  }
  EXPECT_EQ(orphan_count, 1);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);

  // Via LegacyAddConnection().
  int legacy_orphan_count = 0;
  {
    ExecCtx exec_ctx;
    absl::Status status = server_->LegacyAddConnection(
        MakeOrphanable<FakeFilterStackTransport>(&legacy_orphan_count), nullptr,
        bad_args);
    EXPECT_FALSE(status.ok());
  }
  EXPECT_EQ(legacy_orphan_count, 1);
}

TEST_F(ServerConnectionManagementTest,
       StartAfterShutdownSkipsStoppedListenersAndLegacyListener) {
  // Plain TCP listener: ShutdownAndNotify() before Start() sets kStopped and
  // schedules async FinishStop(). A subsequent Start() must not start the
  // listener, clobber kStopped, or install legacy_listener_state_.
  {
    auto server = MakeOrphanable<Server>(args_);
    int start_count = 0;
    int orphan_count = 0;
    server->AddListener(
        MakeOrphanable<FakeListener>(&start_count, &orphan_count));
    grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
    server->RegisterCompletionQueue(cq);
    {
      ExecCtx exec_ctx;
      server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
      // FinishStop() has not run yet (still in EventEngine run queue).
      EXPECT_EQ(orphan_count, 0);
      server->Start();
    }
    EXPECT_EQ(start_count, 0);
    // LegacyAddConnection() must fail because legacy_listener_state_ was not
    // installed after shutdown.
    auto transport = MakeOrphanable<FakeServerTransport>();
    auto transport_ref = transport->RefAsSubclass<FakeServerTransport>();
    {
      ExecCtx exec_ctx;
      absl::Status status =
          server->LegacyAddConnection(std::move(transport), nullptr, args_);
      EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
    }
    EXPECT_TRUE(transport_ref->orphaned());

    event_engine_->DrainRunQueue();
    EXPECT_EQ(orphan_count, 1);
    EXPECT_TRUE(ServerTestPeer(server.get()).IsShutdownPublished());
    grpc_event ev = grpc_completion_queue_next(
        cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
    ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
    EXPECT_EQ(ev.tag, reinterpret_cast<void*>(1));
    EXPECT_TRUE(ev.success);
    {
      ExecCtx exec_ctx;
      server.reset();
    }
    grpc_completion_queue_destroy(cq);
  }

  // xDS config-fetcher listener: ShutdownAndNotify() before Start() must not
  // start a config watch or clobber kStopped.
  {
    auto config_fetcher = MakeRefCounted<FakeConfigFetcher>();
    auto server = MakeOrphanable<Server>(
        args_.SetObject<ServerConfigFetcher>(config_fetcher));
    int start_count = 0;
    int orphan_count = 0;
    server->AddListener(
        MakeOrphanable<FakeListener>(&start_count, &orphan_count));
    grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
    server->RegisterCompletionQueue(cq);
    {
      ExecCtx exec_ctx;
      server->ShutdownAndNotify(cq, reinterpret_cast<void*>(2));
      server->Start();
    }
    EXPECT_EQ(start_count, 0);
    EXPECT_EQ(config_fetcher->watcher(), nullptr);
    EXPECT_EQ(config_fetcher->cancel_watch_count(), 0);

    event_engine_->DrainRunQueue();
    EXPECT_EQ(orphan_count, 1);
    EXPECT_EQ(config_fetcher->cancel_watch_count(), 0);
    EXPECT_TRUE(ServerTestPeer(server.get()).IsShutdownPublished());
    grpc_event ev = grpc_completion_queue_next(
        cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
    ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
    EXPECT_EQ(ev.tag, reinterpret_cast<void*>(2));
    EXPECT_TRUE(ev.success);
    {
      ExecCtx exec_ctx;
      server.reset();
    }
    grpc_completion_queue_destroy(cq);
  }
}

TEST_F(ServerConnectionManagementTest,
       DrainConnectionsOrphansHandshakingAsynchronously) {
  // Verifies that DrainConnectionsLocked() orphans handshaking connections
  // asynchronously outside Server::mu_global_, so an Orphan() implementation
  // that synchronously calls ListenerState::OnHandshakeDone() cannot deadlock.
  class ReenteringHandshakingConnection final : public Orphanable {
   public:
    ReenteringHandshakingConnection(Server::ListenerState* listener_state,
                                    ChannelArgs args, bool* orphaned)
        : listener_state_(listener_state),
          args_(std::move(args)),
          orphaned_(orphaned) {}

    void Orphan() override {
      *orphaned_ = true;
      listener_state_->OnHandshakeDone(this, /*transport=*/nullptr, nullptr,
                                       args_);
      delete this;
    }

   private:
    Server::ListenerState* listener_state_;
    ChannelArgs args_;
    bool* orphaned_;
  };

  ServerTestPeer peer(server_.get());
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  bool orphaned = false;
  auto hs = MakeOrphanable<ReenteringHandshakingConnection>(listener_state_,
                                                            args_, &orphaned);
  ASSERT_TRUE(
      listener_state_->AddHandshakingConnection(std::move(hs), args_, nullptr)
          .has_value());
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  peer.DrainConnections(listener_state_, "config update",
                        Duration::Seconds(10));
  // Orphan() must NOT run synchronously while mu_global_ is held.
  EXPECT_FALSE(orphaned);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  event_engine_->DrainRunQueue();
  EXPECT_TRUE(orphaned);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(ServerConnectionManagementTest,
       AddHandshakingConnectionConfigChangeToctouRejectsAndReleasesQuota) {
  auto config_fetcher = MakeRefCounted<FakeConfigFetcher>();
  auto server = MakeOrphanable<Server>(
      args_.SetObject<ServerConfigFetcher>(config_fetcher));
  int start_count = 0;
  server->AddListener(MakeOrphanable<FakeListener>(&start_count));
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  ServerTestPeer peer(server.get());
  auto* listener_state = peer.FirstListenerState();
  listener_state->connection_quota()->SetMaxIncomingConnections(10);
  ASSERT_NE(config_fetcher->watcher(), nullptr);

  // Install a ConnectionManager that updates the config mid-flight during
  // UpdateChannelArgsForConnection() (while mu_global_ is released).
  {
    ExecCtx exec_ctx;
    config_fetcher->watcher()->UpdateConnectionManager(
        MakeRefCounted<FakeConnectionManager>([&]() {
          config_fetcher->watcher()->UpdateConnectionManager(
              MakeRefCounted<FakeConnectionManager>());
        }));
  }
  EXPECT_EQ(start_count, 1);

  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  bool hs_orphaned = false;
  std::optional<ChannelArgs> new_args;
  {
    ExecCtx exec_ctx;
    new_args = listener_state->AddHandshakingConnection(
        MakeOrphanable<FakeHandshakingConnection>(&hs_orphaned), args_,
        nullptr);
  }
  // TOCTOU re-check sees connection_manager != connection_manager_, rejects
  // the connection, orphans it, and releases quota.
  EXPECT_FALSE(new_args.has_value());
  EXPECT_TRUE(hs_orphaned);
  EXPECT_EQ(peer.NumHandshakingConnections(), 0u);
  EXPECT_EQ(
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);

  // A subsequent connection against the new ConnectionManager succeeds.
  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  bool hs2_orphaned = false;
  {
    ExecCtx exec_ctx;
    new_args = listener_state->AddHandshakingConnection(
        MakeOrphanable<FakeHandshakingConnection>(&hs2_orphaned), args_,
        nullptr);
  }
  EXPECT_TRUE(new_args.has_value());
  EXPECT_FALSE(hs2_orphaned);
  EXPECT_EQ(peer.NumHandshakingConnections(), 1u);
  EXPECT_EQ(
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  {
    ExecCtx exec_ctx;
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
  }
  event_engine_->DrainRunQueue();
  EXPECT_TRUE(hs2_orphaned);
  listener_state->connection_quota()->ReleaseConnections(1);
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST_F(ServerConnectionManagementTest,
       ConfigFetcherStartedToInvalidConfigToStartedFlap) {
  auto config_fetcher = MakeRefCounted<FakeConfigFetcher>();
  auto server = MakeOrphanable<Server>(
      args_.SetObject<ServerConfigFetcher>(config_fetcher)
          .Set(GRPC_ARG_SERVER_CONFIG_CHANGE_DRAIN_GRACE_TIME_MS, 5000));
  int start_count = 0;
  server->AddListener(MakeOrphanable<FakeListener>(&start_count));
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  server->RegisterCompletionQueue(cq);
  {
    ExecCtx exec_ctx;
    server->Start();
  }
  EXPECT_EQ(start_count, 0);
  ServerTestPeer peer(server.get());
  auto* listener_state = peer.FirstListenerState();
  listener_state->connection_quota()->SetMaxIncomingConnections(10);
  ASSERT_NE(config_fetcher->watcher(), nullptr);

  // Initial valid config -> kStarted (starts listener once).
  {
    ExecCtx exec_ctx;
    config_fetcher->watcher()->UpdateConnectionManager(
        MakeRefCounted<FakeConnectionManager>());
  }
  EXPECT_EQ(start_count, 1);

  // Accept an active connection while in kStarted.
  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  auto hs1 = MakeOrphanable<FakeHandshakingConnection>();
  auto* hs1_ptr = hs1.get();
  std::optional<ChannelArgs> hs1_args;
  {
    ExecCtx exec_ctx;
    hs1_args = listener_state->AddHandshakingConnection(std::move(hs1), args_,
                                                        nullptr);
  }
  ASSERT_TRUE(hs1_args.has_value());
  auto transport1 = MakeOrphanable<FakeServerTransport>();
  auto transport1_ref = transport1->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    // Pass args_ directly (without the security connector added by
    // AddHandshakingConnection) since this unit test skips SecurityHandshaker.
    ASSERT_TRUE(listener_state->OnHandshakeDone(hs1_ptr, std::move(transport1),
                                                nullptr, args_));
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(peer.NumActiveConnections(), 1u);
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);

  // kStarted -> kInvalidConfig: drains existing connection with the configured
  // grace period and rejects new handshaking connections.
  {
    ExecCtx exec_ctx;
    config_fetcher->watcher()->StopServing();
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(peer.NumActiveConnections(), 0u);
  EXPECT_EQ(peer.NumDrainingConnections(), 1u);
  EXPECT_EQ(transport1_ref->goaway_count(), 1);
  EXPECT_EQ(transport1_ref->disconnect_count(), 0);
  ASSERT_EQ(event_engine_->RunAfterCount(), 1);
  EXPECT_EQ(event_engine_->LastRunAfterDuration(), std::chrono::seconds(5));
  TaskHandle drain_timer = event_engine_->LastTimerHandle();

  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  bool rejected_orphaned = false;
  {
    ExecCtx exec_ctx;
    EXPECT_FALSE(
        listener_state
            ->AddHandshakingConnection(
                MakeOrphanable<FakeHandshakingConnection>(&rejected_orphaned),
                args_, nullptr)
            .has_value());
  }
  EXPECT_TRUE(rejected_orphaned);
  // Only the draining connection still holds quota.
  EXPECT_EQ(
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  // kInvalidConfig -> kStarted: resumes accepting connections without calling
  // listener_->Start() a second time.
  {
    ExecCtx exec_ctx;
    config_fetcher->watcher()->UpdateConnectionManager(
        MakeRefCounted<FakeConnectionManager>());
  }
  EXPECT_EQ(start_count, 1);

  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  auto hs2 = MakeOrphanable<FakeHandshakingConnection>();
  auto* hs2_ptr = hs2.get();
  std::optional<ChannelArgs> hs2_args;
  {
    ExecCtx exec_ctx;
    hs2_args = listener_state->AddHandshakingConnection(std::move(hs2), args_,
                                                        nullptr);
  }
  ASSERT_TRUE(hs2_args.has_value());
  auto transport2 = MakeOrphanable<FakeServerTransport>();
  auto transport2_ref = transport2->RefAsSubclass<FakeServerTransport>();
  {
    ExecCtx exec_ctx;
    ASSERT_TRUE(listener_state->OnHandshakeDone(hs2_ptr, std::move(transport2),
                                                nullptr, args_));
  }
  event_engine_->DrainRunQueue();
  EXPECT_EQ(peer.NumActiveConnections(), 1u);
  EXPECT_EQ(peer.NumDrainingConnections(), 1u);

  // Firing the 5s config-change drain timer disconnects only transport1.
  time_source_->Advance(Duration::Seconds(5));
  event_engine_->FireTimer(drain_timer);
  event_engine_->DrainRunQueue();
  EXPECT_EQ(transport1_ref->disconnect_count(), 1);
  EXPECT_TRUE(transport1_ref->orphaned());
  EXPECT_EQ(transport2_ref->disconnect_count(), 0);
  EXPECT_FALSE(transport2_ref->orphaned());
  EXPECT_EQ(peer.NumActiveConnections(), 1u);
  EXPECT_EQ(peer.NumDrainingConnections(), 0u);
  EXPECT_EQ(
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  {
    ExecCtx exec_ctx;
    server->ShutdownAndNotify(cq, reinterpret_cast<void*>(1));
    server->CancelAllCalls();
  }
  event_engine_->DrainRunQueue();
  grpc_event ev = grpc_completion_queue_next(
      cq, gpr_inf_past(GPR_CLOCK_MONOTONIC), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  EXPECT_TRUE(ev.success);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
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

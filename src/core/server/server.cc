//
// Copyright 2015-2016 gRPC authors.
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
//

#include "src/core/server/server.h"

#include <grpc/byte_buffer.h>
#include <grpc/grpc.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/impl/connectivity_state.h>
#include <grpc/slice.h>
#include <grpc/status.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/time.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <list>
#include <memory>
#include <new>
#include <optional>
#include <queue>
#include <type_traits>
#include <utility>
#include <vector>

#include "src/core/call/call_connection_context.h"
#include "src/core/call/call_destination.h"
#include "src/core/call/interception_chain.h"
#include "src/core/call/server_call.h"
#include "src/core/channelz/channel_trace.h"
#include "src/core/channelz/channelz.h"
#include "src/core/channelz/property_list.h"
#include "src/core/config/core_configuration.h"
#include "src/core/credentials/transport/transport_credentials.h"
#include "src/core/handshaker/endpoint_info/endpoint_info_handshaker.h"
#include "src/core/lib/address_utils/sockaddr_utils.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/channel/channel_args_preconditioning.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/iomgr/pollset_set.h"
#include "src/core/lib/promise/activity.h"
#include "src/core/lib/promise/cancel_callback.h"
#include "src/core/lib/promise/context.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/pipe.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/promise.h"
#include "src/core/lib/promise/seq.h"
#include "src/core/lib/promise/try_join.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/slice/slice_internal.h"
#include "src/core/lib/surface/call.h"
#include "src/core/lib/surface/call_utils.h"
#include "src/core/lib/surface/channel.h"
#include "src/core/lib/surface/channel_stack_type.h"
#include "src/core/lib/surface/completion_queue.h"
#include "src/core/lib/surface/legacy_channel.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/error_utils.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/telemetry/stats.h"
#include "src/core/util/crash.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/mpscq.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/shared_bit_gen.h"
#include "src/core/util/status_helper.h"
#include "src/core/util/useful.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/log.h"
#include "absl/status/status.h"

namespace grpc_core {

using http2::Http2ErrorCode;

//
// Server::ChannelData::V1ChannelTransport
//

class Server::ChannelData::V1ChannelTransport final : public ServerTransport {
 public:
  explicit V1ChannelTransport(RefCountedPtr<Channel> channel)
      : channel_(std::move(channel)) {}

  FilterStackTransport* filter_stack_transport() override { return nullptr; }
  ClientTransport* client_transport() override { return nullptr; }
  ServerTransport* server_transport() override { return this; }

  absl::string_view GetTransportName() const override {
    return "V1ChannelTransport";
  }

  // Under the server_connection_management experiment, ChannelData::Destroy()
  // accesses no state guarded by Server::mu_global_, so Orphan() may be called
  // without holding mu_global_ (e.g., from an EventEngine callback).
  // TODO(roth): Remove ABSL_NO_THREAD_SAFETY_ANALYSIS here (and
  // ABSL_EXCLUSIVE_LOCKS_REQUIRED on ChannelData::Destroy()) when removing the
  // server_connection_management experiment.
  void Orphan() override ABSL_NO_THREAD_SAFETY_ANALYSIS {
    ChannelData* chand = static_cast<ChannelData*>(
        grpc_channel_stack_element(channel_->channel_stack(), 0)->channel_data);
    chand->Destroy();
    Unref();
  }

  void PerformOp(grpc_transport_op* op) override {
    auto* elem = grpc_channel_stack_element(channel_->channel_stack(), 0);
    elem->filter->start_transport_op(elem, op);
  }

  // Remaining methods are unused and implemented as no-ops.
  void SetPollset(grpc_stream*, grpc_pollset*) override {}
  void SetPollsetSet(grpc_stream*, grpc_pollset_set*) override {}
  void SetCallDestination(RefCountedPtr<UnstartedCallDestination>) override {}
  void StartWatch(RefCountedPtr<StateWatcher>) override {}
  void StopWatch(RefCountedPtr<StateWatcher>) override {}
  RefCountedPtr<channelz::SocketNode> GetSocketNode() const override {
    return nullptr;
  }

 private:
  const RefCountedPtr<Channel> channel_;
};

//
// Server::ListenerState::ConfigFetcherWatcher
//

void Server::ListenerState::ConfigFetcherWatcher::UpdateConnectionManager(
    RefCountedPtr<ServerConfigFetcher::ConnectionManager> connection_manager) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << listener_state_->server_.get() << " listener_state "
      << listener_state_ << " config_fetcher_watcher " << this
      << "] UpdateConnectionManager(" << connection_manager.get() << ")";
  RefCountedPtr<ServerConfigFetcher::ConnectionManager>
      connection_manager_to_destroy;
  if (!IsServerConnectionManagementEnabled()) {
    {
      MutexLock lock(listener_state_->mu_);
      connection_manager_to_destroy =
          listener_state_->legacy_connection_manager_;
      listener_state_->legacy_connection_manager_ =
          std::move(connection_manager);
      listener_state_->DrainConnectionsLocked();
      if (listener_state_->server_->ShutdownCalled()) {
        return;
      }
      listener_state_->is_serving_ = true;
      if (listener_state_->started_) return;
      listener_state_->started_ = true;
    }
    listener_state_->listener_->Start();
    return;
  }
  bool start_transport_listener = false;
  {
    MutexLock lock(listener_state_->server_->mu_global_);
    if (listener_state_->state_ == State::kStopped) return;
    GRPC_DCHECK(!listener_state_->server_->ShutdownCalled());
    GRPC_DCHECK(listener_state_->state_ != State::kInit);
    connection_manager_to_destroy = listener_state_->connection_manager_;
    listener_state_->connection_manager_ = std::move(connection_manager);
    listener_state_->DrainConnectionsOnConfigUpdateLocked();
    if (listener_state_->state_ == State::kAwaitingInitialConfig ||
        listener_state_->state_ == State::kInvalidConfigBeforeStart) {
      start_transport_listener = true;
      GRPC_DCHECK(!listener_state_->starting_listener_);
      listener_state_->starting_listener_ = true;
    }
    listener_state_->state_ = State::kStarted;
  }
  if (start_transport_listener) {
    listener_state_->listener_->Start();
    MutexLock lock(listener_state_->server_->mu_global_);
    listener_state_->starting_listener_ = false;
    if (listener_state_->state_ == State::kStopped) {
      listener_state_->ScheduleFinishStopLocked();
    }
  }
}

void Server::ListenerState::ConfigFetcherWatcher::StopServing() {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << listener_state_->server_.get() << " listener_state "
      << listener_state_ << " config_fetcher_watcher " << this
      << "] StopServing()";
  if (!IsServerConnectionManagementEnabled()) {
    MutexLock lock(listener_state_->mu_);
    listener_state_->is_serving_ = false;
    listener_state_->DrainConnectionsLocked();
    return;
  }
  MutexLock lock(listener_state_->server_->mu_global_);
  if (listener_state_->state_ == State::kStopped) return;
  GRPC_DCHECK(!listener_state_->server_->ShutdownCalled());
  GRPC_DCHECK(listener_state_->state_ != State::kInit);
  if (listener_state_->state_ == State::kStarted) {
    listener_state_->state_ = State::kInvalidConfig;
  } else if (listener_state_->state_ == State::kAwaitingInitialConfig) {
    listener_state_->state_ = State::kInvalidConfigBeforeStart;
  }
  listener_state_->DrainConnectionsOnConfigUpdateLocked();
}

//
// Server::ListenerState
//

Server::ListenerState::ListenerState(RefCountedPtr<Server> server,
                                     OrphanablePtr<ListenerInterface> l)
    : server_(std::move(server)),
      memory_quota_(
          server_->channel_args().GetObject<ResourceQuota>()->memory_quota()),
      connection_quota_(MakeRefCounted<ConnectionQuota>()),
      event_engine_(
          server_->channel_args()
              .GetObject<grpc_event_engine::experimental::EventEngine>()),
      listener_(std::move(l)) {
  auto max_allowed_incoming_connections =
      server_->channel_args().GetInt(GRPC_ARG_MAX_ALLOWED_INCOMING_CONNECTIONS);
  if (max_allowed_incoming_connections.has_value()) {
    connection_quota_->SetMaxIncomingConnections(
        max_allowed_incoming_connections.value());
  }
}

void Server::ListenerState::Start() {
  GRPC_TRACE_LOG(server, INFO) << "[server " << server_.get()
                               << " listener_state " << this << "] Start()";
  if (listener_ != nullptr && server_->config_fetcher() != nullptr) {
    if (IsServerConnectionManagementEnabled()) {
      MutexLock lock(server_->mu_global_);
      GRPC_DCHECK(state_ == State::kInit);
      state_ = State::kAwaitingInitialConfig;
    }
    auto watcher = std::make_unique<ConfigFetcherWatcher>(this);
    config_fetcher_watcher_ = watcher.get();
    server_->config_fetcher()->StartWatch(
        grpc_sockaddr_to_string(listener_->resolved_address(), false).value(),
        std::move(watcher));
  } else {
    if (IsServerConnectionManagementEnabled()) {
      MutexLock lock(server_->mu_global_);
      state_ = State::kStarted;
    } else {
      MutexLock lock(mu_);
      started_ = true;
      is_serving_ = true;
    }
    if (listener_ != nullptr) listener_->Start();
  }
}

void Server::ListenerState::Stop() {
  GRPC_DCHECK(!IsServerConnectionManagementEnabled());
  GRPC_TRACE_LOG(server, INFO) << "[server " << server_.get()
                               << " listener_state " << this << "] Stop()";
  absl::flat_hash_set<OrphanablePtr<ListenerInterface::LogicalConnection>>
      connections;
  {
    MutexLock lock(mu_);
    // Orphan the connections so that they can start cleaning up.
    connections = std::move(connections_);
    connections_.clear();
    is_serving_ = false;
  }
  if (config_fetcher_watcher_ != nullptr) {
    GRPC_CHECK_NE(server_->config_fetcher(), nullptr);
    server_->config_fetcher()->CancelWatch(config_fetcher_watcher_);
  }
  GRPC_CLOSURE_INIT(&destroy_done_, OnDestroyDone, this, nullptr);
  listener_->SetOnDestroyDone(&destroy_done_);
  listener_.reset();
}

void Server::ListenerState::StopLocked() {
  GRPC_DCHECK(IsServerConnectionManagementEnabled());
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] StopLocked()";
  if (state_ == State::kStopped) return;
  state_ = State::kStopped;
  // Reset so a handshake cleared by StopLocked() does not inherit a stale
  // expired deadline from an earlier config update.
  last_drain_deadline_ = Timestamp::InfFuture();
  if (listener_ == nullptr) {
    // Synthetic legacy listener has no underlying listener, config watcher,
    // or handshaking connections, and is not counted in listeners_destroyed_.
    GRPC_DCHECK(config_fetcher_watcher_ == nullptr);
    GRPC_DCHECK(handshaking_connections_.empty());
    GRPC_DCHECK(!starting_listener_);
    return;
  }
  auto handshaking_connections = std::move(handshaking_connections_);
  handshaking_connections_.clear();
  if (starting_listener_) {
    // UpdateConnectionManager() is currently calling listener_->Start()
    // outside mu_global_; defer FinishStop() until Start() returns, while still
    // orphaning any in-flight handshaking connections immediately.
    if (!handshaking_connections.empty()) {
      server_->event_engine_->Run([handshaking_connections = std::move(
                                       handshaking_connections)]() mutable {
        ExecCtx exec_ctx;
        handshaking_connections.clear();  // While ExecCtx is in scope.
      });
    }
    return;
  }
  ScheduleFinishStopLocked(std::move(handshaking_connections));
}

void Server::ListenerState::ScheduleFinishStopLocked(
    absl::flat_hash_set<OrphanablePtr<Orphanable>> handshaking_connections) {
  GRPC_DCHECK(state_ == State::kStopped);
  GRPC_DCHECK(handshaking_connections_.empty());
  server_->event_engine_->Run(
      [self = Ref(),
       handshaking_connections = std::move(handshaking_connections)]() mutable {
        ExecCtx exec_ctx;
        handshaking_connections.clear();
        self->FinishStop();
        exec_ctx.Flush();
        self.reset();  // While ExecCtx is in scope.
      });
}

void Server::ListenerState::FinishStop() {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] FinishStop()";
  if (config_fetcher_watcher_ != nullptr) {
    GRPC_CHECK_NE(server_->config_fetcher(), nullptr);
    server_->config_fetcher()->CancelWatch(config_fetcher_watcher_);
  }
  GRPC_CLOSURE_INIT(&destroy_done_, OnDestroyDone, this, nullptr);
  GRPC_DCHECK_NE(listener_, nullptr);
  channelz::ListenSocketNode* channelz_listen_socket_node =
      listener_->channelz_listen_socket_node();
  if (server_->channelz_node_ != nullptr &&
      channelz_listen_socket_node != nullptr) {
    channelz_listen_socket_node->RemoveParent(server_->channelz_node_.get());
  }
  listener_->SetOnDestroyDone(&destroy_done_);
  listener_.reset();
}

void Server::ListenerState::OnDestroyDone(void* arg,
                                          grpc_error_handle /*error*/) {
  ListenerState* self = static_cast<ListenerState*>(arg);
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << self->server_.get() << " listener_state " << self
      << "] ListenerState::OnDestroyDone()";
  MutexLock lock(self->server_->mu_global_);
  self->server_->listeners_destroyed_++;
  self->server_->MaybeFinishShutdown();
}

std::optional<ChannelArgs> Server::ListenerState::AddLogicalConnection(
    OrphanablePtr<ListenerInterface::LogicalConnection> connection,
    const ChannelArgs& args, grpc_endpoint* endpoint) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] AddLogicalConnection(): connection=" << connection.get();
  RefCountedPtr<ServerConfigFetcher::ConnectionManager> connection_manager;
  {
    MutexLock lock(mu_);
    if (!is_serving_) {
      // Not serving
      return std::nullopt;
    }
    connection_manager = legacy_connection_manager_;
  }
  // The following section is intentionally outside the critical section. The
  // operation to update channel args for a connection is heavy and complicated.
  // For example, if using the xDS config fetcher, an involved matching process
  // is performed to determine the filter chain to apply for this connection,
  // prepare the filters, config selector and credentials. Subsequently, the
  // credentials are used to create a security connector as well. Doing this
  // outside the critical region allows us to get a larger degree of parallelism
  // for the handling of incoming connections.
  ChannelArgs new_args = args;
  if (server_->config_fetcher() != nullptr) {
    if (connection_manager == nullptr) {
      // Connection manager not available
      return std::nullopt;
    }
    absl::StatusOr<ChannelArgs> args_result =
        connection_manager->UpdateChannelArgsForConnection(new_args, endpoint);
    if (!args_result.ok()) {
      return std::nullopt;
    }
    auto* server_credentials =
        (*args_result).GetObject<grpc_server_credentials>();
    if (server_credentials == nullptr) {
      // Could not find server credentials
      return std::nullopt;
    }
    auto security_connector =
        server_credentials->create_security_connector(*args_result);
    if (security_connector == nullptr) {
      // Unable to create secure server with credentials
      return std::nullopt;
    }
    new_args = (*args_result).SetObject(security_connector);
  }
  MutexLock lock(mu_);
  // Since we let go of the lock earlier, we need to protect ourselves against
  // time-of-check-to-time-of-use cases. The server may have stopped serving
  // or the connection manager may have changed before we add the connection
  // to the list of tracked connections.
  if (!is_serving_ || connection_manager != legacy_connection_manager_) {
    // Not serving
    return std::nullopt;
  }
  connections_.emplace(std::move(connection));
  return new_args;
}

void Server::ListenerState::OnHandshakeDone(
    ListenerInterface::LogicalConnection* connection) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] OnHandshakeDone(connection=" << connection << ")";
  if (server_->config_fetcher() != nullptr) {
    return;
  }
  // There is no config fetcher, so we can remove this connection from being
  // tracked immediately.
  OrphanablePtr<ListenerInterface::LogicalConnection> connection_to_remove;
  {
    // Remove the connection if it wasn't already removed.
    MutexLock lock(mu_);
    auto connection_handle = connections_.extract(connection);
    if (!connection_handle.empty()) {
      connection_to_remove = std::move(connection_handle.value());
      GRPC_TRACE_LOG(server, INFO) << "removed connection";
    }
    // We do not need to check connections_to_be_drained_list_ since that only
    // gets set if there is a config fetcher.
  }
}

void Server::ListenerState::RemoveLogicalConnection(
    ListenerInterface::LogicalConnection* connection) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] RemoveLogicalConnection(connection=" << connection << ")";
  OrphanablePtr<ListenerInterface::LogicalConnection> connection_to_remove;
  // Remove the connection if it wasn't already removed.
  MutexLock lock(mu_);
  auto connection_handle = connections_.extract(connection);
  if (!connection_handle.empty()) {
    connection_to_remove = std::move(connection_handle.value());
    return;
  }
  // The connection might be getting drained.
  for (auto it = connections_to_be_drained_list_.begin();
       it != connections_to_be_drained_list_.end(); ++it) {
    auto connection_handle = it->connections.extract(connection);
    if (!connection_handle.empty()) {
      connection_to_remove = std::move(connection_handle.value());
      RemoveConnectionsToBeDrainedOnEmptyLocked(it);
      return;
    }
  }
}

std::optional<ChannelArgs> Server::ListenerState::AddHandshakingConnection(
    OrphanablePtr<Orphanable> handshaking_connection, const ChannelArgs& args,
    grpc_endpoint* endpoint) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] AddHandshakingConnection(handshaking_connection="
      << handshaking_connection.get() << ")";
  auto retval = AddHandshakingConnectionImpl(std::move(handshaking_connection),
                                             args, endpoint);
  if (!retval.has_value()) connection_quota_->ReleaseConnections(1);
  return retval;
}

std::optional<ChannelArgs> Server::ListenerState::AddHandshakingConnectionImpl(
    OrphanablePtr<Orphanable> handshaking_connection, const ChannelArgs& args,
    grpc_endpoint* endpoint) {
  RefCountedPtr<ServerConfigFetcher::ConnectionManager> connection_manager;
  {
    MutexLock lock(server_->mu_global_);
    if (state_ != State::kStarted) {
      // Not serving
      return std::nullopt;
    }
    connection_manager = connection_manager_;
  }
  // The following section is intentionally outside the critical section. The
  // operation to update channel args for a connection is heavy and complicated.
  // For example, if using the xDS config fetcher, an involved matching process
  // is performed to determine the filter chain to apply for this connection,
  // prepare the filters, config selector and credentials. Subsequently, the
  // credentials are used to create a security connector as well. Doing this
  // outside the critical region allows us to get a larger degree of parallelism
  // for the handling of incoming connections.
  ChannelArgs new_args = args;
  if (server_->config_fetcher() != nullptr) {
    if (connection_manager == nullptr) {
      // Connection manager not available
      return std::nullopt;
    }
    absl::StatusOr<ChannelArgs> args_result =
        connection_manager->UpdateChannelArgsForConnection(new_args, endpoint);
    if (!args_result.ok()) {
      return std::nullopt;
    }
    auto* server_credentials =
        (*args_result).GetObject<grpc_server_credentials>();
    if (server_credentials == nullptr) {
      // Could not find server credentials
      return std::nullopt;
    }
    auto security_connector =
        server_credentials->create_security_connector(*args_result);
    if (security_connector == nullptr) {
      // Unable to create secure server with credentials
      return std::nullopt;
    }
    new_args = (*args_result).SetObject(security_connector);
  }
  MutexLock lock(server_->mu_global_);
  // Since we let go of the lock earlier, we need to protect ourselves against
  // time-of-check-to-time-of-use cases. The server may have stopped serving
  // or the connection manager may have changed before we add the connection
  // to the list of tracked connections.
  if (state_ != State::kStarted || connection_manager != connection_manager_) {
    // Not serving
    return std::nullopt;
  }
  handshaking_connections_.emplace(std::move(handshaking_connection));
  return new_args;
}

bool Server::ListenerState::OnHandshakeDone(Orphanable* handshaking_connection,
                                            OrphanablePtr<Transport> transport,
                                            grpc_pollset* accepting_pollset,
                                            const ChannelArgs& args) {
  GRPC_LATENT_SEE_SCOPE("Server::ListenerState::OnHandshakeDone");
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] OnHandshakeDone(handshaking_connection=" << handshaking_connection
      << ", transport=" << transport.get() << ")";
  // Step 1: Prepare connection and call linkage without starting reading.
  std::shared_ptr<Connection> connection;
  OwningConnectionPtr owned_connection;
  absl::StatusOr<RefCountedPtr<UnstartedCallDestination>> call_destination =
      absl::UnavailableError("handshake failed");
  if (transport != nullptr) {
    connection = std::make_shared<Connection>(Ref(), args,
                                              /*hold_connection_quota=*/true);
    call_destination = server_->PrepareCallLinkageForTransport(
        connection, std::move(transport), accepting_pollset, args);
    if (call_destination.ok()) {
      owned_connection = OwningConnectionPtr(connection);
    } else {
      GRPC_TRACE_LOG(server, INFO)
          << "failed to create connection: " << call_destination.status();
      connection.reset();
    }
  }
  // Step 2: Remove the handshaking connection and (if prepared) register the
  // new connection before starting the transport so early calls cannot race
  // ahead of registration.
  OrphanablePtr<Orphanable> handshaking_connection_to_orphan;
  {
    MutexLock lock(server_->mu_global_);
    // Find the handshaking connection.
    auto nh = handshaking_connections_.extract(handshaking_connection);
    if (!nh.empty()) {
      GRPC_TRACE_LOG(server, INFO) << "cleaning up handshaking connection";
      // Found the handshaking connection.  We'll orphan it.
      handshaking_connection_to_orphan = std::move(nh.value());
      if (owned_connection != nullptr) {
        GRPC_TRACE_LOG(server, INFO) << "tracking new active connection";
        active_connections_.insert(std::move(owned_connection));
        owned_connection = nullptr;  // Eliminate use-after-move warnings below.
      }
    } else {
      GRPC_TRACE_LOG(server, INFO) << "did NOT find handshaking connection";
      // If the connection succeeded but we didn't find the handshaking
      // connection to orphan, that means that we hit a race condition:
      // we orphaned it while the call to OnHandshakeDone() was in flight.
      // At this point, the connection has finished handshaking and therefore
      // may start receiving RPCs, so we need to drain it gracefully.
      //
      // Note that if the server has already published shutdown or cancelled
      // all calls, or the last drain deadline has already elapsed, close and
      // discard the connection outside mu_global_ without starting it.
      if (owned_connection != nullptr && !server_->shutdown_published_ &&
          !server_->calls_cancelled_ &&
          (last_drain_deadline_ == Timestamp::InfFuture() ||
           last_drain_deadline_ > Timestamp::Now())) {
        GRPC_TRACE_LOG(server, INFO) << "immediately draining new connection";
        server_->StartDrainingConnectionLocked(std::move(owned_connection),
                                               "server closing connection",
                                               last_drain_deadline_);
        owned_connection = nullptr;  // Eliminate use-after-move warnings below.
      }
    }
  }
  if (!call_destination.ok()) {
    connection_quota_->ReleaseConnections(1);
    return false;
  }
  if (owned_connection != nullptr) {
    // Server had already published shutdown, cancelled all calls, or passed
    // last_drain_deadline_; ~OwningConnectionPtr() runs Close() outside
    // mu_global_, releasing quota without starting.
    return false;
  }
  // Step 3: Start call linkage and connectivity watch.  If the connection was
  // already disconnected/closed between steps 2 and 3, Start() cleans up and
  // returns false (connection quota is released by Connection::Close()).
  return connection->Start(connection, Ref(), std::move(*call_destination));
}

absl::Status Server::ListenerState::LegacyAddActiveConnection(
    OrphanablePtr<Transport> transport, grpc_pollset* accepting_pollset,
    const ChannelArgs& args) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] LegacyAddActiveConnection(transport=" << transport.get() << ")";
  if (transport == nullptr) return absl::UnavailableError("handshake failed");
  auto connection = std::make_shared<Connection>(
      Ref(), args, /*hold_connection_quota=*/false);
  absl::StatusOr<RefCountedPtr<UnstartedCallDestination>> call_destination =
      server_->PrepareCallLinkageForTransport(connection, std::move(transport),
                                              accepting_pollset, args);
  if (!call_destination.ok()) {
    GRPC_TRACE_LOG(server, INFO)
        << "failed to create connection: " << call_destination.status();
    return call_destination.status();
  }
  OwningConnectionPtr owned_connection(connection);
  {
    MutexLock lock(server_->mu_global_);
    if (state_ == State::kStarted && !server_->shutdown_published_ &&
        !server_->calls_cancelled_) {
      GRPC_TRACE_LOG(server, INFO) << "tracking new active connection";
      active_connections_.insert(std::move(owned_connection));
      owned_connection = nullptr;  // Eliminate use-after-move warnings below.
    }
  }
  if (owned_connection != nullptr) {
    owned_connection.reset();
    return absl::UnavailableError("server is not serving");
  }
  if (!connection->Start(connection, Ref(), std::move(*call_destination))) {
    return absl::UnavailableError("connection closed before starting");
  }
  return absl::OkStatus();
}

void Server::ListenerState::DrainConnectionsOnConfigUpdateLocked() {
  DrainConnectionsLocked(
      "server received configuration update",
      std::max(Duration::Zero(),
               server_->channel_args_
                   .GetDurationFromIntMillis(
                       GRPC_ARG_SERVER_CONFIG_CHANGE_DRAIN_GRACE_TIME_MS)
                   .value_or(Duration::Minutes(10))));
}

void Server::ListenerState::DrainConnectionsLocked(absl::string_view reason,
                                                   Duration grace_period) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] DrainConnectionsLocked(reason=\"" << reason
      << "\", grace_period=" << grace_period
      << "): " << handshaking_connections_.size()
      << " handshaking connections, " << active_connections_.size()
      << " active connections";
  const Timestamp deadline = Timestamp::Now() + grace_period;
  last_drain_deadline_ = deadline;
  // For handshaking connections, orphan them immediately.
  handshaking_connections_.clear();
  // If there are any active connections, start draining them.
  if (active_connections_.empty()) return;
  server_->StartDrainingConnectionsLocked(std::move(active_connections_),
                                          reason, deadline);
  active_connections_.clear();
}

Server::OwningConnectionPtr
Server::ListenerState::ExtractActiveConnectionLocked(Connection* connection) {
  auto nh = active_connections_.extract(connection);
  if (nh.empty()) return nullptr;
  return std::move(nh.value());
}

void Server::ListenerState::RemoveConnectionLocked(Connection* connection) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] RemoveConnectionLocked(connection=" << connection << ")";
  // First, check active connections.
  OwningConnectionPtr owned_connection =
      ExtractActiveConnectionLocked(connection);
  if (owned_connection != nullptr) {
    GRPC_TRACE_LOG(server, INFO) << "found active connection";
    return;
  }
  // If we didn't find it there, look for a draining connection.
  server_->RemoveDrainingConnectionLocked(connection);
}

void Server::ListenerState::DrainConnectionsLocked() {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] DrainConnectionsLocked()";
  if (connections_.empty()) {
    return;
  }
  // Send GOAWAYs on the transports so that they disconnect when existing
  // RPCs finish.
  for (auto& connection : connections_) {
    connection->SendGoAway();
  }
  connections_to_be_drained_list_.emplace_back();
  auto& connections_to_be_drained = connections_to_be_drained_list_.back();
  connections_to_be_drained.connections = std::move(connections_);
  connections_.clear();
  connections_to_be_drained.timestamp =
      Timestamp::Now() +
      std::max(Duration::Zero(),
               server_->channel_args()
                   .GetDurationFromIntMillis(
                       GRPC_ARG_SERVER_CONFIG_CHANGE_DRAIN_GRACE_TIME_MS)
                   .value_or(Duration::Minutes(10)));
  MaybeStartNewGraceTimerLocked();
}

void Server::ListenerState::OnDrainGraceTimer() {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] OnDrainGraceTimer()";
  absl::flat_hash_set<OrphanablePtr<ListenerInterface::LogicalConnection>>
      connections_to_be_drained;
  {
    MutexLock lock(mu_);
    if (connections_to_be_drained_list_.empty()) {
      return;
    }
    connections_to_be_drained =
        std::move(connections_to_be_drained_list_.front().connections);
    connections_to_be_drained_list_.pop_front();
    MaybeStartNewGraceTimerLocked();
  }
  for (auto& connection : connections_to_be_drained) {
    connection->DisconnectImmediately();
  }
}

void Server::ListenerState::MaybeStartNewGraceTimerLocked() {
  if (connections_to_be_drained_list_.empty()) {
    return;
  }
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " listener_state " << this
      << "] starting graceful drain timer";
  drain_grace_timer_handle_ = event_engine()->RunAfter(
      connections_to_be_drained_list_.front().timestamp - Timestamp::Now(),
      [self = Ref()]() mutable {
        ExecCtx exec_ctx;
        self->OnDrainGraceTimer();
        // resetting within an active ExecCtx
        self.reset();
      });
}

void Server::ListenerState::RemoveConnectionsToBeDrainedOnEmptyLocked(
    std::deque<ConnectionsToBeDrained>::iterator it) {
  if (it->connections.empty()) {
    // Cancel the timer if the set of connections is now empty.
    if (event_engine()->Cancel(drain_grace_timer_handle_)) {
      // Only remove the entry from the list if the cancellation was
      // actually successful. OnDrainGraceTimer() will remove if
      // cancellation is not successful.
      connections_to_be_drained_list_.erase(it);
      MaybeStartNewGraceTimerLocked();
    }
  }
}

//
// Server::OwningConnectionPtr
//

void Server::OwningConnectionPtr::reset() {
  if (conn_ != nullptr) {
    conn_->Close();
    conn_.reset();
  }
}

//
// Server::Connection::ConnectivityWatcher
//

class Server::Connection::ConnectivityWatcher final
    : public AsyncConnectivityStateWatcherInterface {
 public:
  ConnectivityWatcher(std::weak_ptr<Connection> connection,
                      RefCountedPtr<ListenerState> listener_state)
      : connection_(std::move(connection)),
        listener_state_(std::move(listener_state)) {}

  void OnConnectivityStateChange(grpc_connectivity_state new_state,
                                 const absl::Status& /*status*/) override {
    GRPC_TRACE_LOG(server, INFO)
        << "[server " << listener_state_->server_.get() << " listener_state "
        << listener_state_.get()
        << "] ConnectivityWatcher::OnConnectivityStateChange(): state="
        << ConnectivityStateName(new_state);
    // Don't do anything until we are being shut down.
    if (new_state != GRPC_CHANNEL_SHUTDOWN) return;
    // Shut down channel.  Holding listener_state_ keeps Server alive across
    // mu_global_ even after RemoveConnectionLocked() runs Connection::Close().
    MutexLock lock(listener_state_->server_->mu_global_);
    if (auto conn = connection_.lock()) {
      listener_state_->RemoveConnectionLocked(conn.get());
    }
    listener_state_->server_->stream_quota_->DecrementOpenChannels();
    listener_state_->server_->MaybeFinishShutdown();
  }

 private:
  std::weak_ptr<Connection> connection_;
  RefCountedPtr<ListenerState> listener_state_;
};

//
// Server::Connection
//

namespace {

Duration AbslDurationToCoreDuration(absl::Duration d) {
  if (d == absl::InfiniteDuration()) return Duration::Infinity();
  if (d <= absl::ZeroDuration()) return Duration::Zero();
  const int64_t millis = absl::ToInt64Milliseconds(d);
  if (millis == 0) return Duration::Epsilon();
  return Duration::Milliseconds(millis);
}

class ConnectionContextCallDestination final : public UnstartedCallDestination {
 public:
  ConnectionContextCallDestination(
      RefCountedPtr<UnstartedCallDestination> wrapped,
      std::shared_ptr<experimental::Connection> connection)
      : wrapped_(std::move(wrapped)), connection_(std::move(connection)) {}

  void Orphaned() override {
    wrapped_.reset();
    connection_.reset();
  }

  void StartCall(UnstartedCallHandler unstarted_call_handler) override {
    MaybeSetCallConnectionContext(unstarted_call_handler.arena(), connection_);
    wrapped_->StartCall(std::move(unstarted_call_handler));
  }

 private:
  RefCountedPtr<UnstartedCallDestination> wrapped_;
  std::shared_ptr<experimental::Connection> connection_;
};

}  // namespace

Server::Connection::Connection(RefCountedPtr<ListenerState> listener_state,
                               const ChannelArgs& args,
                               bool hold_connection_quota)
    : listener_state_(std::move(listener_state)),
      hold_connection_quota_(hold_connection_quota),
      peer_address_(
          args.GetOwnedString(GRPC_ARG_ENDPOINT_PEER_ADDRESS).value_or("")) {}

void Server::Connection::Shutdown(absl::string_view reason,
                                  absl::Duration grace_period) {
  ExecCtx exec_ctx;
  RefCountedPtr<ListenerState> listener_state;
  {
    MutexLock lock(mu_);
    listener_state = listener_state_;
  }
  if (listener_state == nullptr) return;
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << listener_state->server_.get() << " listener_state "
      << listener_state.get() << " connection " << this
      << "] Shutdown(reason=\"" << reason << "\", grace_period=" << grace_period
      << ")";
  MutexLock lock(listener_state->server_->mu_global_);
  OwningConnectionPtr owned_connection =
      listener_state->ExtractActiveConnectionLocked(this);
  if (owned_connection == nullptr) return;
  listener_state->server_->StartDrainingConnectionLocked(
      std::move(owned_connection), reason,
      Timestamp::Now() + AbslDurationToCoreDuration(grace_period));
}

void Server::Connection::SetTransport(
    OrphanablePtr<ServerTransport> transport) {
  MutexLock lock(mu_);
  GRPC_DCHECK(transport_ == nullptr);
  transport_ = std::move(transport);
}

bool Server::Connection::Start(
    const std::shared_ptr<Connection>& self,
    RefCountedPtr<ListenerState> listener_state,
    RefCountedPtr<UnstartedCallDestination> call_destination) {
  RefCountedPtr<ServerTransport> transport_ref;
  {
    MutexLock lock(mu_);
    if (transport_ != nullptr) {
      GRPC_TRACE_LOG(server, INFO)
          << "[server " << listener_state->server_.get() << " listener_state "
          << listener_state.get() << " connection " << this
          << "] Start(): transport=" << transport_.get();
      transport_ref = transport_->RefAsSubclass<ServerTransport>();
    }
  }
  if (transport_ref == nullptr) {
    // Disconnected or closed between registration and Start().  Remove from
    // server tracking if still present (e.g., CancelAllCalls() calls
    // DisconnectImmediately() without removing from draining_connections_).
    MutexLock lock(listener_state->server_->mu_global_);
    listener_state->RemoveConnectionLocked(self.get());
    listener_state->server_->MaybeFinishShutdown();
    return false;
  }
  if (call_destination != nullptr) {
    // Call SetCallDestination() outside Connection::mu_ so any inline call
    // startup cannot re-enter Connection::mu_ or acquire Server::mu_global_.
    // Concurrent PerformOp() / Orphan() is guaranteed safe by the
    // ServerTransport contract.
    transport_ref->SetCallDestination(std::move(call_destination));
  }
  listener_state->server_->stream_quota_->IncrementOpenChannels();
  transport_ref->StartConnectivityWatch(
      MakeOrphanable<ConnectivityWatcher>(self, std::move(listener_state)));
  return true;
}

void Server::Connection::Close() {
  RefCountedPtr<ListenerState> listener_state;
  OrphanablePtr<ServerTransport> transport;
  {
    MutexLock lock(mu_);
    listener_state = std::move(listener_state_);
    transport = std::move(transport_);
  }
  if (listener_state == nullptr) return;
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << listener_state->server_.get() << " listener_state "
      << listener_state.get() << " connection " << this
      << "] Close(): transport=" << transport.get();
  if (hold_connection_quota_) {
    listener_state->connection_quota_->ReleaseConnections(1);
  }
  if (transport != nullptr) {
    listener_state->server_->event_engine_->Run(
        [transport = std::move(transport)]() mutable {
          ExecCtx exec_ctx;
          transport->DisconnectWithError(
              absl::UnavailableError("server closing connection"));
          transport.reset();  // While ExecCtx is in scope.
        });
  }
}

void Server::Connection::SendGoaway(absl::string_view reason) {
  RefCountedPtr<ServerTransport> transport;
  grpc_event_engine::experimental::EventEngine* event_engine = nullptr;
  {
    MutexLock lock(mu_);
    if (transport_ == nullptr) return;
    GRPC_TRACE_LOG(server, INFO)
        << "[server " << listener_state_->server_.get() << " listener_state "
        << listener_state_.get() << " connection " << this
        << "] SendGoaway(reason=\"" << reason
        << "\"): transport=" << transport_.get();
    transport = transport_->RefAsSubclass<ServerTransport>();
    event_engine = listener_state_->server_->event_engine_;
  }
  // Do an async hop here, so that we're not calling into the transport
  // while holding the server's lock.
  event_engine->Run([transport = std::move(transport),
                     reason = std::string(reason)]() mutable {
    ExecCtx exec_ctx;
    transport->SendGoaway(reason);
    transport.reset();  // While ExecCtx is in scope.
  });
}

void Server::Connection::DisconnectImmediately(absl::Status status) {
  GRPC_DCHECK(!status.ok());
  OrphanablePtr<ServerTransport> transport;
  grpc_event_engine::experimental::EventEngine* event_engine = nullptr;
  {
    MutexLock lock(mu_);
    if (transport_ == nullptr) return;
    GRPC_TRACE_LOG(server, INFO)
        << "[server " << listener_state_->server_.get() << " listener_state "
        << listener_state_.get() << " connection " << this
        << "] DisconnectImmediately(status=" << status
        << "): transport=" << transport_.get();
    transport = std::move(transport_);
    event_engine = listener_state_->server_->event_engine_;
  }
  // Do an async hop here, so that we're not calling into the transport
  // while holding the server's lock.
  event_engine->Run(
      [transport = std::move(transport), status = std::move(status)]() mutable {
        ExecCtx exec_ctx;
        transport->DisconnectWithError(std::move(status));
        transport.reset();  // While ExecCtx is in scope.
      });
}

//
// Server::RequestMatcherInterface
//

// RPCs that come in from the transport must be matched against RPC requests
// from the application. An incoming request from the application can be matched
// to an RPC that has already arrived or can be queued up for later use.
// Likewise, an RPC coming in from the transport can either be matched to a
// request that already arrived from the application or can be queued up for
// later use (marked pending). If there is a match, the request's tag is posted
// on the request's notification CQ.
//
// RequestMatcherInterface is the base class to provide this functionality.
class Server::RequestMatcherInterface {
 public:
  virtual ~RequestMatcherInterface() {}

  // Unref the calls associated with any incoming RPCs in the pending queue (not
  // yet matched to an application-requested RPC).
  virtual void ZombifyPending() = 0;

  // Mark all application-requested RPCs failed if they have not been matched to
  // an incoming RPC. The error parameter indicates why the RPCs are being
  // failed (always server shutdown in all current implementations).
  virtual void KillRequests(grpc_error_handle error) = 0;

  // How many request queues are supported by this matcher. This is an abstract
  // concept that essentially maps to gRPC completion queues.
  virtual size_t request_queue_count() const = 0;

  // This function is invoked when the application requests a new RPC whose
  // information is in the call parameter. The request_queue_index marks the
  // queue onto which to place this RPC, and is typically associated with a gRPC
  // CQ. If there are pending RPCs waiting to be matched, publish one (match it
  // and notify the CQ).
  virtual void RequestCallWithPossiblePublish(size_t request_queue_index,
                                              RequestedCall* call) = 0;

  class MatchResult {
   public:
    MatchResult(Server* server, size_t cq_idx, RequestedCall* requested_call)
        : server_(server), cq_idx_(cq_idx), requested_call_(requested_call) {}
    ~MatchResult() {
      if (requested_call_ != nullptr) {
        server_->FailCall(cq_idx_, requested_call_, absl::CancelledError());
      }
    }

    MatchResult(const MatchResult&) = delete;
    MatchResult& operator=(const MatchResult&) = delete;

    MatchResult(MatchResult&& other) noexcept
        : server_(other.server_),
          cq_idx_(other.cq_idx_),
          requested_call_(std::exchange(other.requested_call_, nullptr)) {}

    RequestedCall* TakeCall() {
      return std::exchange(requested_call_, nullptr);
    }

    grpc_completion_queue* cq() const { return server_->cqs_[cq_idx_]; }
    size_t cq_idx() const { return cq_idx_; }

   private:
    Server* server_;
    size_t cq_idx_;
    RequestedCall* requested_call_;
  };

  // This function is invoked on an incoming promise based RPC.
  // The RequestMatcher will try to match it against an application-requested
  // RPC if possible or will place it in the pending queue otherwise. To enable
  // some measure of fairness between server CQs, the match is done starting at
  // the start_request_queue_index parameter in a cyclic order rather than
  // always starting at 0.
  virtual ArenaPromise<absl::StatusOr<MatchResult>> MatchRequest(
      size_t start_request_queue_index) = 0;

  // This function is invoked on an incoming RPC, represented by the calld
  // object. The RequestMatcher will try to match it against an
  // application-requested RPC if possible or will place it in the pending queue
  // otherwise. To enable some measure of fairness between server CQs, the match
  // is done starting at the start_request_queue_index parameter in a cyclic
  // order rather than always starting at 0.
  virtual void MatchOrQueue(size_t start_request_queue_index,
                            CallData* calld) = 0;

  // Returns the server associated with this request matcher
  virtual Server* server() const = 0;
};

//
// Server::RegisteredMethod
//

struct Server::RegisteredMethod {
  RegisteredMethod(
      const char* method_arg, const char* host_arg,
      grpc_server_register_method_payload_handling payload_handling_arg,
      uint32_t flags_arg)
      : method(method_arg == nullptr ? "" : method_arg),
        host(host_arg == nullptr ? "" : host_arg),
        payload_handling(payload_handling_arg),
        flags(flags_arg) {}

  ~RegisteredMethod() = default;

  const std::string method;
  const std::string host;
  const grpc_server_register_method_payload_handling payload_handling;
  const uint32_t flags;
  // One request matcher per method.
  std::unique_ptr<RequestMatcherInterface> matcher;
};

//
// Server::RequestedCall
//

struct Server::RequestedCall {
  enum class Type { BATCH_CALL, REGISTERED_CALL };

  RequestedCall(void* tag_arg, grpc_completion_queue* call_cq,
                grpc_call** call_arg, grpc_metadata_array* initial_md,
                grpc_call_details* details)
      : type(Type::BATCH_CALL),
        tag(tag_arg),
        cq_bound_to_call(call_cq),
        call(call_arg),
        initial_metadata(initial_md) {
    data.batch.details = details;
  }

  RequestedCall(void* tag_arg, grpc_completion_queue* call_cq,
                grpc_call** call_arg, grpc_metadata_array* initial_md,
                RegisteredMethod* rm, gpr_timespec* deadline,
                grpc_byte_buffer** optional_payload)
      : type(Type::REGISTERED_CALL),
        tag(tag_arg),
        cq_bound_to_call(call_cq),
        call(call_arg),
        initial_metadata(initial_md) {
    data.registered.method = rm;
    data.registered.deadline = deadline;
    data.registered.optional_payload = optional_payload;
  }

  template <typename OptionalPayload>
  void Complete(OptionalPayload payload, ClientMetadata& md) {
    Timestamp deadline =
        md.get(GrpcTimeoutMetadata()).value_or(Timestamp::InfFuture());
    switch (type) {
      case RequestedCall::Type::BATCH_CALL:
        GRPC_CHECK(!payload.has_value());
        data.batch.details->host =
            CSliceRef(md.get_pointer(HttpAuthorityMetadata())->c_slice());
        data.batch.details->method =
            CSliceRef(md.Take(HttpPathMetadata())->c_slice());
        data.batch.details->deadline =
            deadline.as_timespec(GPR_CLOCK_MONOTONIC);
        break;
      case RequestedCall::Type::REGISTERED_CALL:
        md.Remove(HttpPathMetadata());
        *data.registered.deadline = deadline.as_timespec(GPR_CLOCK_MONOTONIC);
        if (data.registered.optional_payload != nullptr) {
          if (payload.has_value()) {
            auto* sb = payload.value()->payload()->c_slice_buffer();
            *data.registered.optional_payload =
                grpc_raw_byte_buffer_create(sb->slices, sb->count);
          } else {
            *data.registered.optional_payload = nullptr;
          }
        }
        break;
      default:
        GPR_UNREACHABLE_CODE(abort());
    }
  }

  MultiProducerSingleConsumerQueue::Node mpscq_node;
  const Type type;
  void* const tag;
  grpc_completion_queue* const cq_bound_to_call;
  grpc_call** const call;
  grpc_cq_completion completion;
  grpc_metadata_array* const initial_metadata;
  union {
    struct {
      grpc_call_details* details;
    } batch;
    struct {
      RegisteredMethod* method;
      gpr_timespec* deadline;
      grpc_byte_buffer** optional_payload;
    } registered;
  } data;
};

// The RealRequestMatcher is an implementation of RequestMatcherInterface that
// actually uses all the features of RequestMatcherInterface: expecting the
// application to explicitly request RPCs and then matching those to incoming
// RPCs, along with a slow path by which incoming RPCs are put on a locked
// pending list if they aren't able to be matched to an application request.
class Server::RealRequestMatcher : public RequestMatcherInterface {
 public:
  explicit RealRequestMatcher(Server* server)
      : server_(server), requests_per_cq_(server->cqs_.size()) {}

  ~RealRequestMatcher() override {
    for (LockedMultiProducerSingleConsumerQueue& queue : requests_per_cq_) {
      GRPC_CHECK_EQ(queue.Pop(), nullptr);
    }
    GRPC_CHECK(pending_filter_stack_.empty());
    GRPC_CHECK(pending_promises_.empty());
  }

  void ZombifyPending() override {
    while (!pending_filter_stack_.empty()) {
      pending_filter_stack_.front().calld->SetState(
          CallData::CallState::ZOMBIED);
      pending_filter_stack_.front().calld->KillZombie();
      pending_filter_stack_.pop();
    }
    while (!pending_promises_.empty()) {
      pending_promises_.front()->Finish(absl::InternalError("Server closed"));
      pending_promises_.pop();
    }
    zombified_ = true;
  }

  void KillRequests(grpc_error_handle error) override {
    for (size_t i = 0; i < requests_per_cq_.size(); i++) {
      RequestedCall* rc;
      while ((rc = reinterpret_cast<RequestedCall*>(
                  requests_per_cq_[i].Pop())) != nullptr) {
        server_->FailCall(i, rc, error);
      }
    }
  }

  size_t request_queue_count() const override {
    return requests_per_cq_.size();
  }

  void RequestCallWithPossiblePublish(size_t request_queue_index,
                                      RequestedCall* call) override {
    if (requests_per_cq_[request_queue_index].Push(&call->mpscq_node)) {
      // this was the first queued request: we need to lock and start
      // matching calls
      struct NextPendingCall {
        RequestedCall* rc = nullptr;
        CallData* pending_filter_stack = nullptr;
        PendingCallPromises pending_promise;
      };
      while (true) {
        NextPendingCall pending_call;
        {
          MutexLock lock(server_->mu_call_);
          while (!pending_filter_stack_.empty() &&
                 pending_filter_stack_.front().Age() >
                     server_->max_time_in_pending_queue_) {
            pending_filter_stack_.front().calld->SetState(
                CallData::CallState::ZOMBIED);
            pending_filter_stack_.front().calld->KillZombie();
            pending_filter_stack_.pop();
          }
          if (!pending_promises_.empty()) {
            pending_call.rc = reinterpret_cast<RequestedCall*>(
                requests_per_cq_[request_queue_index].Pop());
            if (pending_call.rc != nullptr) {
              pending_call.pending_promise =
                  std::move(pending_promises_.front());
              pending_promises_.pop();
            }
          } else if (!pending_filter_stack_.empty()) {
            pending_call.rc = reinterpret_cast<RequestedCall*>(
                requests_per_cq_[request_queue_index].Pop());
            if (pending_call.rc != nullptr) {
              pending_call.pending_filter_stack =
                  pending_filter_stack_.front().calld;
              pending_filter_stack_.pop();
            }
          }
        }
        if (pending_call.rc == nullptr) break;
        if (pending_call.pending_filter_stack != nullptr) {
          if (!pending_call.pending_filter_stack->MaybeActivate()) {
            // Zombied Call
            pending_call.pending_filter_stack->KillZombie();
            requests_per_cq_[request_queue_index].Push(
                &pending_call.rc->mpscq_node);
          } else {
            pending_call.pending_filter_stack->Publish(request_queue_index,
                                                       pending_call.rc);
          }
        } else {
          if (!pending_call.pending_promise->Finish(
                  server(), request_queue_index, pending_call.rc)) {
            requests_per_cq_[request_queue_index].Push(
                &pending_call.rc->mpscq_node);
          }
        }
      }
    }
  }

  void MatchOrQueue(size_t start_request_queue_index,
                    CallData* calld) override {
    for (size_t i = 0; i < requests_per_cq_.size(); i++) {
      size_t cq_idx = (start_request_queue_index + i) % requests_per_cq_.size();
      RequestedCall* rc =
          reinterpret_cast<RequestedCall*>(requests_per_cq_[cq_idx].TryPop());
      if (rc != nullptr) {
        calld->SetState(CallData::CallState::ACTIVATED);
        calld->Publish(cq_idx, rc);
        return;
      }
    }
    // No cq to take the request found; queue it on the slow list.
    // We need to ensure that all the queues are empty.  We do this under
    // the server mu_call_ lock to ensure that if something is added to
    // an empty request queue, it will block until the call is actually
    // added to the pending list.
    RequestedCall* rc = nullptr;
    size_t cq_idx = 0;
    size_t loop_count;
    {
      MutexLock lock(server_->mu_call_);
      for (loop_count = 0; loop_count < requests_per_cq_.size(); loop_count++) {
        cq_idx =
            (start_request_queue_index + loop_count) % requests_per_cq_.size();
        rc = reinterpret_cast<RequestedCall*>(requests_per_cq_[cq_idx].Pop());
        if (rc != nullptr) {
          break;
        }
      }
      if (rc == nullptr) {
        if (IsOptimization04Enabled() &&
            server_->pending_backlog_protector_.Reject(
                pending_filter_stack_.size(), SharedBitGen())) {
          calld->FailCallCreation();
          return;
        }
        calld->SetState(CallData::CallState::PENDING);
        pending_filter_stack_.push(PendingCallFilterStack{calld});
        return;
      }
    }
    calld->SetState(CallData::CallState::ACTIVATED);
    calld->Publish(cq_idx, rc);
  }

  ArenaPromise<absl::StatusOr<MatchResult>> MatchRequest(
      size_t start_request_queue_index) override {
    for (size_t i = 0; i < requests_per_cq_.size(); i++) {
      size_t cq_idx = (start_request_queue_index + i) % requests_per_cq_.size();
      RequestedCall* rc =
          reinterpret_cast<RequestedCall*>(requests_per_cq_[cq_idx].TryPop());
      if (rc != nullptr) {
        return Immediate(MatchResult(server(), cq_idx, rc));
      }
    }
    // No cq to take the request found; queue it on the slow list.
    // We need to ensure that all the queues are empty.  We do this under
    // the server mu_call_ lock to ensure that if something is added to
    // an empty request queue, it will block until the call is actually
    // added to the pending list.
    RequestedCall* rc = nullptr;
    size_t cq_idx = 0;
    size_t loop_count;
    {
      std::vector<std::shared_ptr<ActivityWaiter>> removed_pending;
      MutexLock lock(server_->mu_call_);
      while (!pending_promises_.empty() &&
             pending_promises_.front()->Age() >
                 server_->max_time_in_pending_queue_) {
        removed_pending.push_back(std::move(pending_promises_.front()));
        pending_promises_.pop();
      }
      for (loop_count = 0; loop_count < requests_per_cq_.size(); loop_count++) {
        cq_idx =
            (start_request_queue_index + loop_count) % requests_per_cq_.size();
        rc = reinterpret_cast<RequestedCall*>(requests_per_cq_[cq_idx].Pop());
        if (rc != nullptr) break;
      }
      if (rc == nullptr) {
        if (server_->pending_backlog_protector_.Reject(pending_promises_.size(),
                                                       SharedBitGen())) {
          return Immediate(absl::ResourceExhaustedError(
              "Too many pending requests for this server"));
        }
        if (zombified_) {
          return Immediate(absl::InternalError("Server closed"));
        }
        auto w = std::make_shared<ActivityWaiter>(
            GetContext<Activity>()->MakeOwningWaker());
        pending_promises_.push(w);
        return OnCancel(
            [w]() -> Poll<absl::StatusOr<MatchResult>> {
              std::unique_ptr<absl::StatusOr<MatchResult>> r(
                  w->result.exchange(nullptr, std::memory_order_acq_rel));
              if (r == nullptr) return Pending{};
              return std::move(*r);
            },
            [w]() { w->Finish(absl::CancelledError()); });
      }
    }
    return Immediate(MatchResult(server(), cq_idx, rc));
  }

  Server* server() const final { return server_; }

 private:
  Server* const server_;
  struct PendingCallFilterStack {
    CallData* calld;
    Timestamp created = Timestamp::Now();
    Duration Age() { return Timestamp::Now() - created; }
  };
  struct ActivityWaiter {
    using ResultType = absl::StatusOr<MatchResult>;
    explicit ActivityWaiter(Waker waker) : waker(std::move(waker)) {}
    ~ActivityWaiter() { delete result.load(std::memory_order_acquire); }
    void Finish(absl::Status status) {
      ResultType* expected = nullptr;
      ResultType* new_value = new ResultType(std::move(status));
      if (!result.compare_exchange_strong(expected, new_value,
                                          std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
        delete new_value;
        return;
      }
      waker.WakeupAsync();
    }
    // Returns true if requested_call consumed, false otherwise.
    GRPC_MUST_USE_RESULT bool Finish(Server* server, size_t cq_idx,
                                     RequestedCall* requested_call) {
      ResultType* expected = nullptr;
      ResultType* new_value =
          new ResultType(MatchResult(server, cq_idx, requested_call));
      if (!result.compare_exchange_strong(expected, new_value,
                                          std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
        GRPC_CHECK(new_value->value().TakeCall() == requested_call);
        delete new_value;
        return false;
      }
      waker.WakeupAsync();
      return true;
    }
    Duration Age() { return Timestamp::Now() - created; }
    Waker waker;
    std::atomic<ResultType*> result{nullptr};
    const Timestamp created = Timestamp::Now();
  };
  using PendingCallPromises = std::shared_ptr<ActivityWaiter>;
  std::queue<PendingCallFilterStack> pending_filter_stack_;
  std::queue<PendingCallPromises> pending_promises_;
  std::vector<LockedMultiProducerSingleConsumerQueue> requests_per_cq_;
  bool zombified_ = false;
};

// AllocatingRequestMatchers don't allow the application to request an RPC in
// advance or queue up any incoming RPC for later match. Instead, MatchOrQueue
// will call out to an allocation function passed in at the construction of the
// object. These request matchers are designed for the C++ callback API, so they
// only support 1 completion queue (passed in at the constructor). They are also
// used for the sync API.
class Server::AllocatingRequestMatcherBase : public RequestMatcherInterface {
 public:
  AllocatingRequestMatcherBase(Server* server, grpc_completion_queue* cq)
      : server_(server), cq_(cq) {
    size_t idx;
    for (idx = 0; idx < server->cqs_.size(); idx++) {
      if (server->cqs_[idx] == cq) {
        break;
      }
    }
    GRPC_CHECK(idx < server->cqs_.size());
    cq_idx_ = idx;
  }

  void ZombifyPending() override {}

  void KillRequests(grpc_error_handle /*error*/) override {}

  size_t request_queue_count() const override { return 0; }

  void RequestCallWithPossiblePublish(size_t /*request_queue_index*/,
                                      RequestedCall* /*call*/) final {
    Crash("unreachable");
  }

  Server* server() const final { return server_; }

  // Supply the completion queue related to this request matcher
  grpc_completion_queue* cq() const { return cq_; }

  // Supply the completion queue's index relative to the server.
  size_t cq_idx() const { return cq_idx_; }

 private:
  Server* const server_;
  grpc_completion_queue* const cq_;
  size_t cq_idx_;
};

// An allocating request matcher for non-registered methods (used for generic
// API and unimplemented RPCs).
class Server::AllocatingRequestMatcherBatch
    : public AllocatingRequestMatcherBase {
 public:
  AllocatingRequestMatcherBatch(Server* server, grpc_completion_queue* cq,
                                std::function<BatchCallAllocation()> allocator)
      : AllocatingRequestMatcherBase(server, cq),
        allocator_(std::move(allocator)) {}

  void MatchOrQueue(size_t /*start_request_queue_index*/,
                    CallData* calld) override {
    const bool still_running = server()->ShutdownRefOnRequest();
    auto cleanup_ref =
        absl::MakeCleanup([this] { server()->ShutdownUnrefOnRequest(); });
    if (still_running) {
      BatchCallAllocation call_info = allocator_();
      GRPC_CHECK(server()->ValidateServerRequest(
                     cq(), static_cast<void*>(call_info.tag), nullptr,
                     nullptr) == GRPC_CALL_OK);
      RequestedCall* rc = new RequestedCall(
          static_cast<void*>(call_info.tag), call_info.cq, call_info.call,
          call_info.initial_metadata, call_info.details);
      calld->SetState(CallData::CallState::ACTIVATED);
      calld->Publish(cq_idx(), rc);
    } else {
      calld->FailCallCreation();
    }
  }

  ArenaPromise<absl::StatusOr<MatchResult>> MatchRequest(
      size_t /*start_request_queue_index*/) override {
    const bool still_running = server()->ShutdownRefOnRequest();
    absl::Cleanup cleanup_ref = [this] { server()->ShutdownUnrefOnRequest(); };
    if (!still_running) {
      return Immediate(absl::UnavailableError("Server shutdown"));
    }
    BatchCallAllocation call_info = allocator_();
    GRPC_CHECK(server()->ValidateServerRequest(
                   cq(), static_cast<void*>(call_info.tag), nullptr, nullptr) ==
               GRPC_CALL_OK);
    RequestedCall* rc = new RequestedCall(
        static_cast<void*>(call_info.tag), call_info.cq, call_info.call,
        call_info.initial_metadata, call_info.details);
    return Immediate(MatchResult(server(), cq_idx(), rc));
  }

 private:
  std::function<BatchCallAllocation()> allocator_;
};

// An allocating request matcher for registered methods.
class Server::AllocatingRequestMatcherRegistered
    : public AllocatingRequestMatcherBase {
 public:
  AllocatingRequestMatcherRegistered(
      Server* server, grpc_completion_queue* cq, RegisteredMethod* rm,
      std::function<RegisteredCallAllocation()> allocator)
      : AllocatingRequestMatcherBase(server, cq),
        registered_method_(rm),
        allocator_(std::move(allocator)) {}

  void MatchOrQueue(size_t /*start_request_queue_index*/,
                    CallData* calld) override {
    auto cleanup_ref =
        absl::MakeCleanup([this] { server()->ShutdownUnrefOnRequest(); });
    if (server()->ShutdownRefOnRequest()) {
      RegisteredCallAllocation call_info = allocator_();
      GRPC_CHECK(server()->ValidateServerRequest(
                     cq(), call_info.tag, call_info.optional_payload,
                     registered_method_) == GRPC_CALL_OK);
      RequestedCall* rc =
          new RequestedCall(call_info.tag, call_info.cq, call_info.call,
                            call_info.initial_metadata, registered_method_,
                            call_info.deadline, call_info.optional_payload);
      calld->SetState(CallData::CallState::ACTIVATED);
      calld->Publish(cq_idx(), rc);
    } else {
      calld->FailCallCreation();
    }
  }

  ArenaPromise<absl::StatusOr<MatchResult>> MatchRequest(
      size_t /*start_request_queue_index*/) override {
    const bool still_running = server()->ShutdownRefOnRequest();
    absl::Cleanup cleanup_ref = [this] { server()->ShutdownUnrefOnRequest(); };
    if (!still_running) {
      return Immediate(absl::UnavailableError("Server shutdown"));
    }
    RegisteredCallAllocation call_info = allocator_();
    GRPC_CHECK(server()->ValidateServerRequest(
                   cq(), call_info.tag, call_info.optional_payload,
                   registered_method_) == GRPC_CALL_OK);
    RequestedCall* rc = new RequestedCall(
        call_info.tag, call_info.cq, call_info.call, call_info.initial_metadata,
        registered_method_, call_info.deadline, call_info.optional_payload);
    return Immediate(MatchResult(server(), cq_idx(), rc));
  }

 private:
  RegisteredMethod* const registered_method_;
  std::function<RegisteredCallAllocation()> allocator_;
};

//
// ChannelBroadcaster
//

namespace {

class ChannelBroadcaster {
 public:
  // This can have an empty constructor and destructor since we want to control
  // when the actual setup and shutdown broadcast take place.

  // Copies over the channels from the locked server.
  void FillChannelsLocked(std::vector<RefCountedPtr<Channel>> channels) {
    GRPC_DCHECK(channels_.empty());
    channels_ = std::move(channels);
  }

  // Broadcasts a shutdown on each channel.
  void BroadcastShutdown(bool send_goaway, grpc_error_handle force_disconnect) {
    for (const RefCountedPtr<Channel>& channel : channels_) {
      SendShutdown(channel.get(), send_goaway, force_disconnect);
    }
    channels_.clear();  // just for safety against double broadcast
  }

 private:
  struct ShutdownCleanupArgs {
    grpc_closure closure;
    grpc_slice slice;
  };

  static void ShutdownCleanup(void* arg, grpc_error_handle /*error*/) {
    ShutdownCleanupArgs* a = static_cast<ShutdownCleanupArgs*>(arg);
    CSliceUnref(a->slice);
    delete a;
  }

  static void SendShutdown(Channel* channel, bool send_goaway,
                           grpc_error_handle send_disconnect) {
    ShutdownCleanupArgs* sc = new ShutdownCleanupArgs;
    GRPC_CLOSURE_INIT(&sc->closure, ShutdownCleanup, sc,
                      grpc_schedule_on_exec_ctx);
    grpc_transport_op* op = grpc_make_transport_op(&sc->closure);
    grpc_channel_element* elem;
    op->goaway_error =
        send_goaway
            ? grpc_error_set_int(GRPC_ERROR_CREATE("Server shutdown"),
                                 StatusIntProperty::kHttp2Error,
                                 static_cast<int>(Http2ErrorCode::kNoError))
            : absl::OkStatus();
    sc->slice = grpc_slice_from_copied_string("Server shutdown");
    op->disconnect_with_error = send_disconnect;
    elem = grpc_channel_stack_element(channel->channel_stack(), 0);
    elem->filter->start_transport_op(elem, op);
  }

  std::vector<RefCountedPtr<Channel>> channels_;
};

}  // namespace

//
// Server::TransportConnectivityWatcher
//

class Server::TransportConnectivityWatcher
    : public AsyncConnectivityStateWatcherInterface {
 public:
  TransportConnectivityWatcher(RefCountedPtr<ServerTransport> transport,
                               RefCountedPtr<Server> server)
      : transport_(std::move(transport)), server_(std::move(server)) {}

 private:
  void OnConnectivityStateChange(grpc_connectivity_state new_state,
                                 const absl::Status& /*status*/) override {
    GRPC_TRACE_LOG(server, INFO)
        << "[server " << server_.get() << " transport " << transport_.get()
        << "] TransportConnectivityWatcher::OnConnectivityStateChange(): "
           "state="
        << ConnectivityStateName(new_state);
    // Don't do anything until we are being shut down.
    if (new_state != GRPC_CHANNEL_SHUTDOWN) return;
    // Shut down channel.
    MutexLock lock(server_->mu_global_);
    server_->connections_.erase(transport_.get());
    server_->stream_quota_->DecrementOpenChannels();
    server_->MaybeFinishShutdown();
  }

  RefCountedPtr<ServerTransport> transport_;
  RefCountedPtr<Server> server_;
};

//
// Server
//

const grpc_channel_filter Server::kServerTopFilter = {
    Server::CallData::StartTransportStreamOpBatch,
    grpc_channel_next_op,
    sizeof(Server::CallData),
    Server::CallData::InitCallElement,
    grpc_call_stack_ignore_set_pollset_or_pollset_set,
    Server::CallData::DestroyCallElement,
    sizeof(Server::ChannelData),
    Server::ChannelData::InitChannelElement,
    grpc_channel_stack_no_post_init,
    Server::ChannelData::DestroyChannelElement,
    grpc_channel_next_get_info,
    GRPC_UNIQUE_TYPE_NAME_HERE("server"),
};

namespace {

RefCountedPtr<channelz::ServerNode> CreateChannelzNode(
    const ChannelArgs& args) {
  RefCountedPtr<channelz::ServerNode> channelz_node;
  if (args.GetBool(GRPC_ARG_ENABLE_CHANNELZ)
          .value_or(GRPC_ENABLE_CHANNELZ_DEFAULT)) {
    size_t channel_tracer_max_memory = std::max(
        0, args.GetInt(GRPC_ARG_MAX_CHANNEL_TRACE_EVENT_MEMORY_PER_NODE)
               .value_or(GRPC_MAX_CHANNEL_TRACE_EVENT_MEMORY_PER_NODE_DEFAULT));
    channelz_node =
        MakeRefCounted<channelz::ServerNode>(channel_tracer_max_memory);
    GRPC_CHANNELZ_LOG(channelz_node) << "Server created";
    channelz_node->SetChannelArgs(args);
  }
  return channelz_node;
}

absl::StatusOr<ClientMetadataHandle> CheckClientMetadata(
    ValueOrFailure<ClientMetadataHandle> md) {
  if (!md.ok()) {
    return absl::InternalError("Error reading metadata");
  }
  if (!md.value()->get_pointer(HttpPathMetadata())) {
    return absl::InternalError("Missing :path header");
  }
  if (!md.value()->get_pointer(HttpAuthorityMetadata())) {
    return absl::InternalError("Missing :authority header");
  }
  return std::move(*md);
}
}  // namespace

auto Server::MatchRequestAndMaybeReadFirstMessage(CallHandler call_handler,
                                                  ClientMetadataHandle md,
                                                  const size_t cq_idx) {
  auto* registered_method = static_cast<RegisteredMethod*>(
      md->get(GrpcRegisteredMethod()).value_or(nullptr));
  RequestMatcherInterface* rm;
  grpc_server_register_method_payload_handling payload_handling =
      GRPC_SRM_PAYLOAD_NONE;
  if (registered_method == nullptr) {
    rm = unregistered_request_matcher_.get();
  } else {
    payload_handling = registered_method->payload_handling;
    rm = registered_method->matcher.get();
  }
  using FirstMessageResult = ValueOrFailure<std::optional<MessageHandle>>;
  auto maybe_read_first_message = If(
      payload_handling == GRPC_SRM_PAYLOAD_READ_INITIAL_BYTE_BUFFER,
      [call_handler]() mutable {
        return Map(
            call_handler.PullMessage(),
            [](ClientToServerNextMessage next_msg) -> FirstMessageResult {
              if (!next_msg.ok()) return Failure{};
              if (!next_msg.has_value()) {
                return FirstMessageResult(std::nullopt);
              }
              return FirstMessageResult(next_msg.TakeValue());
            });
      },
      []() -> FirstMessageResult { return FirstMessageResult(std::nullopt); });
  return TryJoin<absl::StatusOr>(
      std::move(maybe_read_first_message), rm->MatchRequest(cq_idx),
      [md = std::move(md)]() mutable {
        return ValueOrFailure<ClientMetadataHandle>(std::move(md));
      });
}

auto Server::MatchAndPublishCall(CallHandler call_handler,
                                 const size_t cq_idx) {
  call_handler.SpawnGuarded("request_matcher", [this, call_handler,
                                                cq_idx]() mutable {
    return TrySeq(
        call_handler.UntilCallCompletes(TrySeq(
            // Wait for initial metadata to pass through all filters
            Map(call_handler.PullClientInitialMetadata(), CheckClientMetadata),
            // Match request with requested call
            [this, call_handler, cq_idx](ClientMetadataHandle md) mutable {
              return MatchRequestAndMaybeReadFirstMessage(
                  std::move(call_handler), std::move(md), cq_idx);
            })),
        // Publish call to cq
        [call_handler, this](std::tuple<std::optional<MessageHandle>,
                                        RequestMatcherInterface::MatchResult,
                                        ClientMetadataHandle>
                                 r) {
          RequestMatcherInterface::MatchResult& mr = std::get<1>(r);
          auto md = std::move(std::get<2>(r));
          auto* rc = mr.TakeCall();
          rc->Complete(std::move(std::get<0>(r)), *md);
          RefCountedPtr<Arena> parent_arena = nullptr;
          Arena* raw_arena = channel_args_.GetPointer<Arena>(
              GRPC_ARG_SERVER_INTERNAL_PARENT_CALL_ARENA);
          if (raw_arena != nullptr) {
            parent_arena = raw_arena->Ref();
          }
          grpc_call* call = MakeServerCall(
              call_handler, std::move(md), this, rc->cq_bound_to_call,
              rc->initial_metadata, std::move(parent_arena));
          *rc->call = call;
          return Map(WaitForCqEndOp(false, rc->tag, absl::OkStatus(), mr.cq()),
                     [rc = std::unique_ptr<RequestedCall>(rc)](Empty) {
                       return absl::OkStatus();
                     });
        });
  });
}

absl::StatusOr<RefCountedPtr<UnstartedCallDestination>>
Server::MakeCallDestination(
    const ChannelArgs& args, grpc_channel_stack_type channel_stack_type,
    const size_t cq_idx, std::shared_ptr<experimental::Connection> connection) {
  InterceptionChainBuilder builder(args);
  // TODO(ctiller): find a way to avoid adding a server ref per call
  builder.AddOnClientInitialMetadata([self = Ref()](ClientMetadata& md) {
    self->SetRegisteredMethodOnMetadata(md);
  });
  CoreConfiguration::Get().channel_init().AddToInterceptionChainBuilder(
      channel_stack_type, builder);
  auto destination = builder.Build(MakeCallDestinationFromHandlerFunction(
      [this, cq_idx](CallHandler handler) {
        return MatchAndPublishCall(std::move(handler), cq_idx);
      }));
  if (!destination.ok() || connection == nullptr) return destination;
  return MakeRefCounted<ConnectionContextCallDestination>(
      std::move(*destination), std::move(connection));
}

Server::Server(const ChannelArgs& args)
    : channelz::DataSource(CreateChannelzNode(args)),
      channel_args_(args.SetObject(
          GlobalStatsPluginRegistry::GetStatsPluginsForServer(args))),
      channelz_node_(channelz::DataSource::channelz_node() == nullptr
                         ? nullptr
                         : channelz::DataSource::channelz_node()
                               ->RefAsSubclass<channelz::ServerNode>()),
      config_fetcher_(channel_args_.GetObjectRef<ServerConfigFetcher>()),
      server_call_tracer_factory_(ServerCallTracerFactory::Get(channel_args_)),
      compression_options_(CompressionOptionsFromChannelArgs(channel_args_)),
      max_time_in_pending_queue_(Duration::Seconds(
          channel_args_
              .GetInt(GRPC_ARG_SERVER_MAX_UNREQUESTED_TIME_IN_SERVER_SECONDS)
              .value_or(30))),
      event_engine_(
          channel_args_
              .GetObject<grpc_event_engine::experimental::EventEngine>()),
      stream_quota_(channel_args_.GetObject<ResourceQuota>()->stream_quota()) {
  SourceConstructed();
}

Server::~Server() {
  SourceDestructing();
  // Remove the cq pollsets from the config_fetcher.
  if (started_ && config_fetcher_ != nullptr &&
      config_fetcher_->interested_parties() != nullptr) {
    for (grpc_pollset* pollset : pollsets_) {
      grpc_pollset_set_del_pollset(config_fetcher_->interested_parties(),
                                   pollset);
    }
  }
  for (size_t i = 0; i < cqs_.size(); i++) {
    GRPC_CQ_INTERNAL_UNREF(cqs_[i], "server");
  }
}

void Server::AddData(channelz::DataSink sink) {
  MutexLock global_lock(mu_global_);
  channelz::PropertyList properties;
  properties
      // TODO(ctiller): config_fetcher?
      // TODO(ctiller): server_call_tracer_factory?
      // TODO(ctiller): compression_options?
      // TODO(ctiller): unregistered_request_matcher?
      // TODO(ctiller): connection_manager?
      .Set("registered_cqs", cqs_.size())
      .Set("pollsets", pollsets_.size())
      .Set("started", started_)
      .Set("starting", starting_)
      .Set("registered_methods",
           [this]() {
             channelz::PropertyGrid grid;
             for (auto& [host_method, rm] : registered_methods_) {
               grid.Set("host", host_method.second, host_method.first)
                   .Set("payload_handling", host_method.second,
                        rm->payload_handling ==
                                GRPC_SRM_PAYLOAD_READ_INITIAL_BYTE_BUFFER
                            ? "READ_INITIAL_BYTE_BUFFER"
                            : "PAYLOAD_NONE");
             }
             return grid;
           }())
      .Set("shutdown_refs", shutdown_refs_.load(std::memory_order_relaxed))
      .Set("shutdown_published", shutdown_published_)
      .Set("num_shutdown_tags", shutdown_tags_.size())
      .Set("max_time_in_pending_queue", max_time_in_pending_queue_);
  if (IsServerConnectionManagementEnabled()) {
    properties
        .Set("num_handshaking_connections", NumHandshakingConnectionsLocked())
        .Set("num_active_connections", NumActiveConnectionsLocked())
        .Set("num_draining_connections", NumDrainingConnectionsLocked());
  } else {
    properties.Set("num_channels", channels_.size())
        .Set("num_connections", connections_.size());
  }
  properties.Set("num_listener_states", listener_states_.size())
      .Set("listeners_destroyed", listeners_destroyed_);
  sink.AddData("server", std::move(properties));
}

void Server::AddListener(OrphanablePtr<ListenerInterface> listener) {
  channelz::ListenSocketNode* listen_socket_node =
      listener->channelz_listen_socket_node();
  if (listen_socket_node != nullptr && channelz_node_ != nullptr) {
    listen_socket_node->AddParent(channelz_node_.get());
  }
  ListenerInterface* ptr = listener.get();
  listener_states_.emplace_back(
      MakeRefCounted<ListenerState>(Ref(), std::move(listener)));
  ptr->SetServerListenerState(listener_states_.back());
}

void Server::Start() {
  started_ = true;
  for (grpc_completion_queue* cq : cqs_) {
    if (grpc_cq_can_listen(cq)) {
      pollsets_.push_back(grpc_cq_pollset(cq));
    }
  }
  if (unregistered_request_matcher_ == nullptr) {
    unregistered_request_matcher_ = std::make_unique<RealRequestMatcher>(this);
  }
  for (auto& rm : registered_methods_) {
    if (rm.second->matcher == nullptr) {
      rm.second->matcher = std::make_unique<RealRequestMatcher>(this);
    }
  }
  RefCountedPtr<ListenerState> legacy_listener_state;
  if (IsServerConnectionManagementEnabled()) {
    // Create and start the synthetic ListenerState before starting any real
    // listeners so legacy connections added mid-Start() see kStarted.
    legacy_listener_state = MakeRefCounted<ListenerState>(Ref(), nullptr);
    legacy_listener_state->Start();
  }
  {
    MutexLock lock(mu_global_);
    legacy_listener_state_ = std::move(legacy_listener_state);
    starting_ = true;
  }
  // Register the interested parties from the config fetcher to the cq pollsets
  // before starting listeners so that config fetcher is being polled when the
  // listeners start watch the fetcher.
  if (config_fetcher_ != nullptr &&
      config_fetcher_->interested_parties() != nullptr) {
    for (grpc_pollset* pollset : pollsets_) {
      grpc_pollset_set_add_pollset(config_fetcher_->interested_parties(),
                                   pollset);
    }
  }
  for (auto& listener_state : listener_states_) {
    listener_state->Start();
  }
  MutexLock lock(mu_global_);
  starting_ = false;
  starting_cv_.Signal();
}

size_t Server::PickCqIndexForTransport(grpc_pollset* accepting_pollset) const {
  size_t cq_idx;
  for (cq_idx = 0; cq_idx < cqs_.size(); cq_idx++) {
    if (grpc_cq_pollset(cqs_[cq_idx]) == accepting_pollset) break;
  }
  if (cq_idx == cqs_.size()) {
    // Completion queue not found.  Pick a random one to publish new calls to.
    cq_idx = static_cast<size_t>(rand()) % std::max<size_t>(1, cqs_.size());
  }
  return cq_idx;
}

absl::Status Server::LegacyAddConnection(OrphanablePtr<Transport> transport,
                                         grpc_pollset* accepting_pollset,
                                         const ChannelArgs& args) {
  GRPC_LATENT_SEE_SCOPE("Server::LegacyAddConnection");
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << this
      << "] LegacyAddConnection(transport=" << transport.get() << ")";
  RefCountedPtr<ListenerState> legacy_listener_state;
  {
    MutexLock lock(mu_global_);
    legacy_listener_state = legacy_listener_state_;
  }
  if (legacy_listener_state == nullptr) {
    return absl::UnavailableError("server is not serving");
  }
  return legacy_listener_state->LegacyAddActiveConnection(
      std::move(transport), accepting_pollset, args);
}

absl::StatusOr<RefCountedPtr<UnstartedCallDestination>>
Server::PrepareCallLinkageForTransport(
    const std::shared_ptr<Connection>& connection,
    OrphanablePtr<Transport> transport, grpc_pollset* accepting_pollset,
    const ChannelArgs& args) {
  global_stats().IncrementServerChannelsCreated();
  auto socket_node = transport->GetSocketNode();  // Will be used below
  OrphanablePtr<ServerTransport> owned_transport;
  RefCountedPtr<UnstartedCallDestination> call_destination;
  if (transport->server_transport() != nullptr) {
    // Take ownership.
    owned_transport.reset(transport.release()->server_transport());
    auto destination = MakeCallDestination(
        args.SetObject(owned_transport.get())
            .SetObject<channelz::BaseNode>(socket_node),
        GRPC_SERVER_CHANNEL, PickCqIndexForTransport(accepting_pollset),
        connection);
    if (!destination.ok()) return destination.status();
    call_destination = std::move(*destination);
  } else {
    GRPC_CHECK(transport->filter_stack_transport() != nullptr);
    // LegacyChannel::Create() takes ownership of the transport and orphans it
    // even if channel stack initialization fails (matching subchannel.cc).
    Transport* raw_transport = transport.release();
    absl::StatusOr<RefCountedPtr<Channel>> channel =
        LegacyChannel::Create("",
                              args.SetObject(raw_transport)
                                  .SetObject<channelz::BaseNode>(socket_node),
                              GRPC_SERVER_CHANNEL);
    if (!channel.ok()) return channel.status();
    GRPC_CHECK(*channel != nullptr);
    auto* channel_stack = (*channel)->channel_stack();
    GRPC_CHECK(channel_stack != nullptr);
    ChannelData* chand = static_cast<ChannelData*>(
        grpc_channel_stack_element(channel_stack, 0)->channel_data);
    // Keep a local reference to the channel alive during setup to prevent
    // premature destruction if the transport fails concurrently.
    RefCountedPtr<Channel> channel_keep_alive = *channel;
    // Wrap the channel in a transport, just to make it look the same as v3.
    owned_transport = MakeOrphanable<ChannelData::V1ChannelTransport>(*channel);
    // TODO(snohria): Remove this as part of cleaning up the vRPC code.
    if (auto* parent_arena =
            args.GetPointer<Arena>(GRPC_ARG_SERVER_INTERNAL_PARENT_CALL_ARENA);
        parent_arena != nullptr) {
      chand->set_parent_arena(parent_arena->Ref());
    }
    // Set up call linkage.  For v1 transports, InitTransport() only registers
    // accept_stream callbacks and does not start reading, so running it here
    // cannot deliver RPCs before the connection is registered.
    chand->InitTransport(Ref(), std::move(*channel),
                         PickCqIndexForTransport(accepting_pollset),
                         raw_transport, connection);
  }
  // Setup channelz node.
  if (socket_node != nullptr) socket_node->AddParent(channelz_node_.get());
  connection->SetTransport(std::move(owned_transport));
  return call_destination;
}

grpc_error_handle Server::SetupTransport(Transport* transport,
                                         grpc_pollset* accepting_pollset,
                                         const ChannelArgs& args) {
  return SetupTransport(transport, accepting_pollset, args,
                        GRPC_SERVER_CHANNEL);
}

grpc_error_handle Server::SetupTransport(
    Transport* transport, grpc_pollset* accepting_pollset,
    const ChannelArgs& args, grpc_channel_stack_type channel_stack_type) {
  GRPC_LATENT_SEE_SCOPE("Server::SetupTransport");
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << this << "] SetupTransport(transport=" << transport
      << ")";
  // Create channel.
  global_stats().IncrementServerChannelsCreated();
  // Set up channelz node.
  if (transport->server_transport() != nullptr) {
    // Take ownership
    // TODO(ctiller): post-v3-transition make this method take an
    // OrphanablePtr<ServerTransport> directly.
    OrphanablePtr<ServerTransport> t(transport->server_transport());
    auto destination = MakeCallDestination(
        args.SetObject(transport).SetObject<channelz::BaseNode>(
            transport->GetSocketNode()),
        channel_stack_type, PickCqIndexForTransport(accepting_pollset));
    if (!destination.ok()) return destination.status();
    t->SetCallDestination(std::move(*destination));
    MutexLock lock(mu_global_);
    if (ShutdownCalled()) {
      t->DisconnectWithError(GRPC_ERROR_CREATE("Server shutdown"));
    }
    t->StartConnectivityWatch(MakeOrphanable<TransportConnectivityWatcher>(
        t->RefAsSubclass<ServerTransport>(), Ref()));
    if (auto socket_node = transport->GetSocketNode(); socket_node != nullptr) {
      socket_node->AddParent(channelz_node_.get());
    }
    GRPC_TRACE_LOG(server, INFO) << "adding connection";
    connections_.emplace(std::move(t));
    stream_quota_->IncrementOpenChannels();
  } else {
    GRPC_CHECK(transport->filter_stack_transport() != nullptr);
    absl::StatusOr<RefCountedPtr<Channel>> channel = LegacyChannel::Create(
        "",
        args.SetObject(transport).SetObject<channelz::BaseNode>(
            transport->GetSocketNode()),
        channel_stack_type);
    if (!channel.ok()) return channel.status();
    GRPC_CHECK(*channel != nullptr);
    auto* channel_stack = (*channel)->channel_stack();
    GRPC_CHECK(channel_stack != nullptr);
    ChannelData* chand = static_cast<ChannelData*>(
        grpc_channel_stack_element(channel_stack, 0)->channel_data);
    if (auto socket_node = transport->GetSocketNode(); socket_node != nullptr) {
      socket_node->AddParent(channelz_node_.get());
    }
    // Keep a local reference to the channel alive during setup to prevent
    // premature destruction if the transport fails concurrently.
    RefCountedPtr<Channel> channel_keep_alive = *channel;
    chand->InitTransport(Ref(), std::move(*channel),
                         PickCqIndexForTransport(accepting_pollset), transport);
    auto* parent_arena =
        args.GetPointer<Arena>(GRPC_ARG_SERVER_INTERNAL_PARENT_CALL_ARENA);
    if (parent_arena != nullptr) {
      chand->set_parent_arena(parent_arena->Ref());
    }
    stream_quota_->IncrementOpenChannels();
  }
  return absl::OkStatus();
}

bool Server::HasOpenConnections() {
  MutexLock lock(mu_global_);
  return HasOpenConnectionsLocked();
}

bool Server::HasOpenConnectionsLocked() {
  if (!IsServerConnectionManagementEnabled()) {
    return !channels_.empty() || !connections_.empty();
  }
  if (legacy_listener_state_ != nullptr &&
      legacy_listener_state_->NumOpenConnectionsLocked() > 0) {
    return true;
  }
  for (const auto& listener_state : listener_states_) {
    if (listener_state->NumOpenConnectionsLocked() > 0) return true;
  }
  return !draining_connections_.empty();
}

size_t Server::NumHandshakingConnectionsLocked() {
  size_t num_handshaking_connections = 0;
  for (const auto& listener_state : listener_states_) {
    num_handshaking_connections +=
        listener_state->NumHandshakingConnectionsLocked();
  }
  if (legacy_listener_state_ != nullptr) {
    GRPC_DCHECK_EQ(legacy_listener_state_->NumHandshakingConnectionsLocked(),
                   0u);
  }
  return num_handshaking_connections;
}

size_t Server::NumActiveConnectionsLocked() {
  size_t num_open_connections =
      legacy_listener_state_ != nullptr
          ? legacy_listener_state_->NumOpenConnectionsLocked()
          : 0;
  for (const auto& listener_state : listener_states_) {
    num_open_connections += listener_state->NumOpenConnectionsLocked();
  }
  return num_open_connections;
}

size_t Server::NumDrainingConnectionsLocked() {
  size_t num_draining_connections = 0;
  for (const auto& entry : draining_connections_) {
    num_draining_connections += entry.second.size();
  }
  return num_draining_connections;
}

void Server::RemoveDrainingConnectionLocked(Connection* connection) {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << this
      << "] RemoveDrainingConnectionLocked(connection=" << connection << ")";
  for (auto it = draining_connections_.begin();
       it != draining_connections_.end(); ++it) {
    auto nh = it->second.extract(connection);
    if (!nh.empty()) {
      GRPC_TRACE_LOG(server, INFO) << "found draining connection";
      // If this set of draining connections is now empty, clean it up.
      if (it->second.empty()) {
        const bool was_first = (it == draining_connections_.begin());
        draining_connections_.erase(it);
        if (was_first) {
          RescheduleDrainGraceTimerLocked();
        }
      }
      return;
    }
  }
  GRPC_TRACE_LOG(server, INFO) << "did NOT find draining connection";
}

void Server::StartDrainingConnectionLocked(OwningConnectionPtr connection,
                                           absl::string_view reason,
                                           Timestamp deadline) {
  ConnectionSet connections;
  connections.insert(std::move(connection));
  StartDrainingConnectionsLocked(std::move(connections), reason, deadline);
}

void Server::StartDrainingConnectionsLocked(ConnectionSet connections,
                                            absl::string_view reason,
                                            Timestamp deadline) {
  if (connections.empty()) return;
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << this << "] StartDrainingConnectionsLocked("
      << connections.size() << " connections, reason=\"" << reason
      << "\", deadline=" << deadline << ")";
  // Send a GOAWAY on each connection.
  for (auto& connection : connections) {
    connection->SendGoaway(reason);
  }
  // Add to the draining map ordered by expiration timestamp.
  auto [it, inserted] = draining_connections_.try_emplace(deadline);
  if (inserted) {
    it->second = std::move(connections);
  } else {
    it->second.merge(connections);
  }
  if (inserted && it == draining_connections_.begin()) {
    RescheduleDrainGraceTimerLocked();
  }
}

void Server::OnDrainGraceTimer() {
  GRPC_TRACE_LOG(server, INFO) << "[server " << this << "] OnDrainGraceTimer()";
  MutexLock lock(mu_global_);
  drain_grace_timer_handle_.reset();
  const Timestamp now = Timestamp::Now();
  ConnectionSet expired_connections;
  while (!draining_connections_.empty() &&
         draining_connections_.begin()->first != Timestamp::InfFuture() &&
         draining_connections_.begin()->first <= now) {
    if (expired_connections.empty()) {
      expired_connections = std::move(draining_connections_.begin()->second);
    } else {
      expired_connections.merge(draining_connections_.begin()->second);
    }
    draining_connections_.erase(draining_connections_.begin());
  }
  for (auto& connection : expired_connections) {
    connection->DisconnectImmediately(absl::UnavailableError(
        "Drain grace time expired. Closing connection immediately."));
  }
  // Keep expired connections tracked in the InfFuture() bucket (so
  // RescheduleDrainGraceTimerLocked() does not busy-loop) until their
  // ConnectivityWatcher observes GRPC_CHANNEL_SHUTDOWN (or Connection::Start()
  // cleans up if unstarted).
  if (!expired_connections.empty()) {
    auto [it, inserted] =
        draining_connections_.try_emplace(Timestamp::InfFuture());
    if (inserted) {
      it->second = std::move(expired_connections);
    } else {
      it->second.merge(expired_connections);
    }
  }
  RescheduleDrainGraceTimerLocked();
}

void Server::RescheduleDrainGraceTimerLocked() {
  using TaskHandle = grpc_event_engine::experimental::EventEngine::TaskHandle;
  if (drain_grace_timer_handle_.has_value()) {
    if (*drain_grace_timer_handle_ == TaskHandle::kInvalid ||
        !event_engine_->Cancel(*drain_grace_timer_handle_)) {
      // Callback is already queued/running and waiting on mu_global_;
      // let OnDrainGraceTimer() reschedule once it acquires mu_global_.
      drain_grace_timer_handle_ = TaskHandle::kInvalid;
      return;
    }
    drain_grace_timer_handle_.reset();
  }
  if (draining_connections_.empty() ||
      draining_connections_.begin()->first == Timestamp::InfFuture()) {
    return;
  }
  drain_grace_timer_handle_ = event_engine_->RunAfter(
      draining_connections_.begin()->first - Timestamp::Now(),
      [self = Ref()]() mutable {
        ExecCtx exec_ctx;
        self->OnDrainGraceTimer();
        // resetting within an active ExecCtx
        self.reset();
      });
}

void Server::DisconnectAllDrainingConnectionsLocked() {
  if (draining_connections_.empty()) return;
  for (auto& entry : draining_connections_) {
    for (auto& connection : entry.second) {
      connection->DisconnectImmediately(
          GRPC_ERROR_CREATE("Cancelling all calls"));
    }
  }
}

void Server::StartDrainingAllConnectionsLocked() {
  if (legacy_listener_state_ != nullptr) {
    legacy_listener_state_->DrainConnectionsLocked("Server shutdown",
                                                   Duration::Infinity());
  }
  for (const auto& listener_state : listener_states_) {
    listener_state->DrainConnectionsLocked("Server shutdown",
                                           Duration::Infinity());
  }
}

void Server::SetRegisteredMethodAllocator(
    grpc_completion_queue* cq, void* method_tag,
    std::function<RegisteredCallAllocation()> allocator) {
  RegisteredMethod* rm = static_cast<RegisteredMethod*>(method_tag);
  rm->matcher = std::make_unique<AllocatingRequestMatcherRegistered>(
      this, cq, rm, std::move(allocator));
}

void Server::SetBatchMethodAllocator(
    grpc_completion_queue* cq, std::function<BatchCallAllocation()> allocator) {
  GRPC_DCHECK(unregistered_request_matcher_ == nullptr);
  unregistered_request_matcher_ =
      std::make_unique<AllocatingRequestMatcherBatch>(this, cq,
                                                      std::move(allocator));
}

void Server::RegisterCompletionQueue(grpc_completion_queue* cq) {
  for (grpc_completion_queue* queue : cqs_) {
    if (queue == cq) return;
  }
  GRPC_CQ_INTERNAL_REF(cq, "server");
  cqs_.push_back(cq);
}

Server::RegisteredMethod* Server::RegisterMethod(
    const char* method, const char* host,
    grpc_server_register_method_payload_handling payload_handling,
    uint32_t flags) {
  if (started_) {
    Crash("Attempting to register method after server started");
  }

  if (!method) {
    LOG(ERROR) << "grpc_server_register_method method string cannot be NULL";
    return nullptr;
  }
  auto key = std::pair(host ? host : "", method);
  if (registered_methods_.find(key) != registered_methods_.end()) {
    LOG(ERROR) << "duplicate registration for " << method << "@"
               << (host ? host : "*");
    return nullptr;
  }
  if (flags != 0) {
    LOG(ERROR) << "grpc_server_register_method invalid flags "
               << absl::StrFormat("0x%08x", flags);
    return nullptr;
  }
  auto it = registered_methods_.emplace(
      key, std::make_unique<RegisteredMethod>(method, host, payload_handling,
                                              flags));
  return it.first->second.get();
}

void Server::DoneRequestEvent(void* req, grpc_cq_completion* /*c*/) {
  delete static_cast<RequestedCall*>(req);
}

void Server::FailCall(size_t cq_idx, RequestedCall* rc,
                      grpc_error_handle error) {
  *rc->call = nullptr;
  rc->initial_metadata->count = 0;
  GRPC_CHECK(!error.ok());
  grpc_cq_end_op(cqs_[cq_idx], rc->tag, error, DoneRequestEvent, rc,
                 &rc->completion);
}

void Server::MaybeFinishShutdown() {
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << this << "] MaybeFinishShutdown()";
  if (!ShutdownReady() || shutdown_published_) {
    return;
  }
  {
    MutexLock lock(mu_call_);
    KillPendingWorkLocked(GRPC_ERROR_CREATE("Server Shutdown"));
  }
  const bool has_open_connections =
      IsServerConnectionManagementEnabled()
          ? HasOpenConnectionsLocked()
          : (!channels_.empty() || !connections_.empty());
  if (has_open_connections || listeners_destroyed_ < listener_states_.size()) {
    if (GRPC_TRACE_FLAG_ENABLED(server)) {
      LOG(INFO) << "Waiting for " << channels_.size() << " channels, "
                << connections_.size() << " connections, "
                << NumActiveConnectionsLocked() << " active connections, "
                << NumDrainingConnectionsLocked()
                << " draining connections, and "
                << listener_states_.size() - listeners_destroyed_ << "/"
                << listener_states_.size()
                << " listeners to be destroyed before shutting down server";
    } else {
      VLOG_EVERY_N_SEC(2, 1)
          << "Waiting for " << channels_.size() << " channels, "
          << connections_.size() << " connections, "
          << NumActiveConnectionsLocked() << " active connections, "
          << NumDrainingConnectionsLocked() << " draining connections, and "
          << listener_states_.size() - listeners_destroyed_ << "/"
          << listener_states_.size()
          << " listeners to be destroyed before shutting down server";
    }
    return;
  }
  GRPC_TRACE_LOG(server, INFO) << "Finishing shutdown";
  shutdown_published_ = true;
  for (auto& shutdown_tag : shutdown_tags_) {
    Ref().release();
    grpc_cq_end_op(shutdown_tag.cq, shutdown_tag.tag, absl::OkStatus(),
                   DoneShutdownEvent, this, &shutdown_tag.completion);
  }
}

void Server::KillPendingWorkLocked(grpc_error_handle error) {
  if (started_) {
    unregistered_request_matcher_->KillRequests(error);
    unregistered_request_matcher_->ZombifyPending();
    for (auto& rm : registered_methods_) {
      rm.second->matcher->KillRequests(error);
      rm.second->matcher->ZombifyPending();
    }
  }
}

std::vector<RefCountedPtr<Channel>> Server::GetChannelsLocked() const {
  std::vector<RefCountedPtr<Channel>> channels;
  channels.reserve(channels_.size());
  for (const ChannelData* chand : channels_) {
    channels.push_back(chand->channel()->RefAsSubclass<Channel>());
  }
  return channels;
}

namespace {

void DonePublishedShutdown(void* /*done_arg*/, grpc_cq_completion* storage) {
  delete storage;
}

// CallV3 counterpart of ChannelBroadcaster::BroadcastShutdown: performs a
// shutdown grpc_transport_op on every transport in `connections`. The caller
// must hold Server::mu_global_, which guards `connections`.
//
// - send_goaway: if true, requests a graceful GOAWAY with HTTP/2 NO_ERROR,
//   asking the peer to stop sending new streams while in-flight ones drain.
//   If false, no graceful GOAWAY is requested.
// - force_disconnect: if non-ok, closes the transport immediately and fails
//   all in-flight calls with this status. The transport sends an immediate
//   GOAWAY as part of the close.
//
//   Note that force_disconnect takes precedence over send_goaway.
void BroadcastShutdownToConnectionsLocked(
    const absl::flat_hash_set<OrphanablePtr<ServerTransport>>& connections,
    const bool send_goaway, grpc_error_handle force_disconnect) {
  for (const OrphanablePtr<ServerTransport>& transport : connections) {
    grpc_transport_op* const op =
        grpc_make_transport_op(/*on_complete=*/nullptr);
    op->goaway_error =
        send_goaway
            ? grpc_error_set_int(GRPC_ERROR_CREATE("Server shutdown"),
                                 StatusIntProperty::kHttp2Error,
                                 static_cast<int>(Http2ErrorCode::kNoError))
            : absl::OkStatus();
    op->disconnect_with_error = force_disconnect;
    transport->PerformOp(op);
  }
}

}  // namespace

// - Kills all pending requests-for-incoming-RPC-calls (i.e., the requests made
//   via grpc_server_request_call() and grpc_server_request_registered_call()
//   will now be cancelled). See KillPendingWorkLocked().
//
// - Shuts down the listeners (i.e., the server will no longer listen on the
//   port for new incoming channels).
//
// - Iterates through all channels on the server and sends shutdown msg (see
//   ChannelBroadcaster::BroadcastShutdown() for details) to the clients via
//   the transport layer. The transport layer then guarantees the following:
//    -- Sends shutdown to the client (e.g., HTTP2 transport sends GOAWAY).
//    -- If the server has outstanding calls that are in the process, the
//       connection is NOT closed until the server is done with all those calls.
//    -- Once there are no more calls in progress, the channel is closed.
void Server::ShutdownAndNotify(grpc_completion_queue* cq, void* tag) {
  GRPC_TRACE_LOG(server, INFO) << "[server " << this << "] ShutdownAndNotify()";
  ChannelBroadcaster broadcaster;
  {
    // Wait for startup to be finished.  Locks mu_global.
    MutexLock lock(mu_global_);
    while (starting_) {
      starting_cv_.Wait(&mu_global_);
    }
    // Stay locked, and gather up some stuff to do.
    GRPC_CHECK(grpc_cq_begin_op(cq, tag));
    if (shutdown_published_) {
      grpc_cq_end_op(cq, tag, absl::OkStatus(), DonePublishedShutdown, nullptr,
                     new grpc_cq_completion);
      return;
    }
    shutdown_tags_.emplace_back(tag, cq);
    if (ShutdownCalled()) {
      return;
    }
    if (IsServerConnectionManagementEnabled()) {
      StartDrainingAllConnectionsLocked();
      StopListeningLocked();
    } else {
      broadcaster.FillChannelsLocked(GetChannelsLocked());
    }
    // Collect all unregistered then registered calls.
    {
      MutexLock lock(mu_call_);
      KillPendingWorkLocked(GRPC_ERROR_CREATE("Server Shutdown"));
    }
    ShutdownUnrefOnShutdownCall();
  }
  if (!IsServerConnectionManagementEnabled()) StopListening();
  broadcaster.BroadcastShutdown(/*send_goaway=*/true, absl::OkStatus());
  if (IsCallv3ServerShutdownBroadcastEnabled()) {
    MutexLock lock(mu_global_);
    // This only initiates a graceful shutdown on each transport. A connection
    // is removed from connections_ later, in TransportConnectivityWatcher, once
    // its transport reports that its shutdown is
    // complete (GRPC_CHANNEL_SHUTDOWN).
    BroadcastShutdownToConnectionsLocked(connections_, /*send_goaway=*/true,
                                         absl::OkStatus());
  }
}

void Server::StopListening() {
  GRPC_TRACE_LOG(server, INFO) << "[server " << this << "] StopListening()";
  if (IsServerConnectionManagementEnabled()) {
    MutexLock lock(mu_global_);
    StopListeningLocked();
    return;
  }
  for (auto& listener_state : listener_states_) {
    if (listener_state->listener() == nullptr) {
      continue;
    }
    channelz::ListenSocketNode* channelz_listen_socket_node =
        listener_state->listener()->channelz_listen_socket_node();
    if (channelz_node_ != nullptr && channelz_listen_socket_node != nullptr) {
      channelz_listen_socket_node->RemoveParent(channelz_node_.get());
    }
    listener_state->Stop();
  }
}

void Server::StopListeningLocked() {
  if (legacy_listener_state_ != nullptr) {
    legacy_listener_state_->StopLocked();
  }
  for (auto& listener_state : listener_states_) {
    listener_state->StopLocked();
  }
}

void Server::CancelAllCalls() {
  GRPC_TRACE_LOG(server, INFO) << "[server " << this << "] CancelAllCalls()";
  if (!IsServerConnectionManagementEnabled()) {
    ChannelBroadcaster broadcaster;
    {
      MutexLock lock(mu_global_);
      broadcaster.FillChannelsLocked(GetChannelsLocked());
      if (IsCallv3ServerShutdownBroadcastEnabled()) {
        // Starts an immediate shutdown on each transport.
        BroadcastShutdownToConnectionsLocked(
            connections_, /*send_goaway=*/false,
            GRPC_ERROR_CREATE("Cancelling all calls"));
      }
    }
    broadcaster.BroadcastShutdown(
        /*send_goaway=*/false, GRPC_ERROR_CREATE("Cancelling all calls"));
    return;
  }
  MutexLock lock(mu_global_);
  calls_cancelled_ = true;
  DisconnectAllDrainingConnectionsLocked();
}

void Server::SendGoaways() {
  GRPC_TRACE_LOG(server, INFO) << "[server " << this << "] SendGoaways()";
  if (!IsServerConnectionManagementEnabled()) {
    ChannelBroadcaster broadcaster;
    {
      MutexLock lock(mu_global_);
      broadcaster.FillChannelsLocked(GetChannelsLocked());
      if (IsCallv3ServerShutdownBroadcastEnabled()) {
        BroadcastShutdownToConnectionsLocked(connections_, /*send_goaway=*/true,
                                             absl::OkStatus());
      }
    }
    broadcaster.BroadcastShutdown(/*send_goaway=*/true, absl::OkStatus());
    return;
  }
  MutexLock lock(mu_global_);
  StartDrainingAllConnectionsLocked();
}

void Server::Orphan() {
  GRPC_TRACE_LOG(server, INFO) << "[server " << this << "] Orphan()";
  std::list<RefCountedPtr<ListenerState>> listener_states;
  RefCountedPtr<ListenerState> legacy_listener_state;
  {
    MutexLock lock(mu_global_);
    GRPC_CHECK(ShutdownCalled() ||
               (listener_states_.empty() && legacy_listener_state_ == nullptr));
    GRPC_CHECK_EQ(listeners_destroyed_, listener_states_.size());
    listener_states = std::move(listener_states_);
    legacy_listener_state = std::move(legacy_listener_state_);
  }
  listener_states.clear();
  legacy_listener_state.reset();
  Unref();
}

grpc_call_error Server::ValidateServerRequest(
    grpc_completion_queue* cq_for_notification, void* tag,
    grpc_byte_buffer** optional_payload, RegisteredMethod* rm) {
  if ((rm == nullptr && optional_payload != nullptr) ||
      ((rm != nullptr) && ((optional_payload == nullptr) !=
                           (rm->payload_handling == GRPC_SRM_PAYLOAD_NONE)))) {
    return GRPC_CALL_ERROR_PAYLOAD_TYPE_MISMATCH;
  }
  if (!grpc_cq_begin_op(cq_for_notification, tag)) {
    return GRPC_CALL_ERROR_COMPLETION_QUEUE_SHUTDOWN;
  }
  return GRPC_CALL_OK;
}

grpc_call_error Server::ValidateServerRequestAndCq(
    size_t* cq_idx, grpc_completion_queue* cq_for_notification, void* tag,
    grpc_byte_buffer** optional_payload, RegisteredMethod* rm) {
  size_t idx;
  for (idx = 0; idx < cqs_.size(); idx++) {
    if (cqs_[idx] == cq_for_notification) {
      break;
    }
  }
  if (idx == cqs_.size()) {
    return GRPC_CALL_ERROR_NOT_SERVER_COMPLETION_QUEUE;
  }
  grpc_call_error error =
      ValidateServerRequest(cq_for_notification, tag, optional_payload, rm);
  if (error != GRPC_CALL_OK) {
    return error;
  }
  *cq_idx = idx;
  return GRPC_CALL_OK;
}

grpc_call_error Server::QueueRequestedCall(size_t cq_idx, RequestedCall* rc) {
  if (ShutdownCalled()) {
    FailCall(cq_idx, rc, GRPC_ERROR_CREATE("Server Shutdown"));
    return GRPC_CALL_OK;
  }
  RequestMatcherInterface* rm;
  switch (rc->type) {
    case RequestedCall::Type::BATCH_CALL:
      rm = unregistered_request_matcher_.get();
      break;
    case RequestedCall::Type::REGISTERED_CALL:
      rm = rc->data.registered.method->matcher.get();
      break;
  }
  rm->RequestCallWithPossiblePublish(cq_idx, rc);
  return GRPC_CALL_OK;
}

grpc_call_error Server::RequestCall(grpc_call** call,
                                    grpc_call_details* details,
                                    grpc_metadata_array* request_metadata,
                                    grpc_completion_queue* cq_bound_to_call,
                                    grpc_completion_queue* cq_for_notification,
                                    void* tag) {
  size_t cq_idx;
  grpc_call_error error = ValidateServerRequestAndCq(
      &cq_idx, cq_for_notification, tag, nullptr, nullptr);
  if (error != GRPC_CALL_OK) {
    return error;
  }
  RequestedCall* rc =
      new RequestedCall(tag, cq_bound_to_call, call, request_metadata, details);
  return QueueRequestedCall(cq_idx, rc);
}

grpc_call_error Server::RequestRegisteredCall(
    RegisteredMethod* rm, grpc_call** call, gpr_timespec* deadline,
    grpc_metadata_array* request_metadata, grpc_byte_buffer** optional_payload,
    grpc_completion_queue* cq_bound_to_call,
    grpc_completion_queue* cq_for_notification, void* tag_new) {
  size_t cq_idx;
  grpc_call_error error = ValidateServerRequestAndCq(
      &cq_idx, cq_for_notification, tag_new, optional_payload, rm);
  if (error != GRPC_CALL_OK) {
    return error;
  }
  RequestedCall* rc =
      new RequestedCall(tag_new, cq_bound_to_call, call, request_metadata, rm,
                        deadline, optional_payload);
  return QueueRequestedCall(cq_idx, rc);
}

//
// Server::ChannelData::ConnectivityWatcher
//

// TODO(roth): Remove this as part of removing the
// server_connection_management experiment.
class Server::ChannelData::ConnectivityWatcher
    : public AsyncConnectivityStateWatcherInterface {
 public:
  explicit ConnectivityWatcher(ChannelData* chand)
      : chand_(chand), channel_(chand_->channel_->RefAsSubclass<Channel>()) {}

 private:
  void OnConnectivityStateChange(grpc_connectivity_state new_state,
                                 const absl::Status& /*status*/) override {
    GRPC_TRACE_LOG(server, INFO)
        << "[server " << chand_->server_.get() << " channel " << channel_.get()
        << "] ConnectivityWatcher::OnConnectivityStateChange(): state="
        << ConnectivityStateName(new_state);
    // Don't do anything until we are being shut down.
    if (new_state != GRPC_CHANNEL_SHUTDOWN) return;
    chand_->server_->stream_quota_->DecrementOpenChannels();
    // Shut down channel.
    MutexLock lock(chand_->server_->mu_global_);
    chand_->Destroy();
  }

  ChannelData* const chand_;
  const RefCountedPtr<Channel> channel_;
};

//
// Server::ChannelData
//

Server::ChannelData::~ChannelData() {
  if (server_ != nullptr) {
    if (!IsServerConnectionManagementEnabled()) {
      server_->stream_quota_->DecrementOpenChannels();
      MutexLock lock(server_->mu_global_);
      if (list_position_.has_value()) {
        server_->channels_.erase(*list_position_);
        list_position_.reset();
      }
      server_->MaybeFinishShutdown();
    }
  }
}

void Server::ChannelData::InitTransport(
    RefCountedPtr<Server> server, RefCountedPtr<Channel> channel, size_t cq_idx,
    Transport* transport,
    std::shared_ptr<experimental::Connection> connection) {
  server_ = std::move(server);
  channel_ = std::move(channel);
  cq_idx_ = cq_idx;
  connection_ = std::move(connection);

  // Publish channel.
  if (!IsServerConnectionManagementEnabled()) {
    MutexLock lock(server_->mu_global_);
    server_->channels_.push_front(this);
    list_position_ = server_->channels_.begin();
  }

  // Start accept_stream transport op.
  grpc_transport_op* op = grpc_make_transport_op(nullptr);
  GRPC_CHECK(transport->filter_stack_transport() != nullptr);
  op->set_accept_stream = true;
  op->set_accept_stream_fn = AcceptStream;
  op->set_registered_method_matcher_fn = [](void* arg,
                                            ClientMetadata* metadata) {
    static_cast<ChannelData*>(arg)->server_->SetRegisteredMethodOnMetadata(
        *metadata);
  };
  op->set_accept_stream_user_data = this;
  if (!IsServerConnectionManagementEnabled()) {
    op->start_connectivity_watch = MakeOrphanable<ConnectivityWatcher>(this);
    if (server_->ShutdownCalled()) {
      op->disconnect_with_error = GRPC_ERROR_CREATE("Server shutdown");
    }
  }
  transport->PerformOp(op);
}

Server::RegisteredMethod* Server::GetRegisteredMethod(
    const absl::string_view& host, const absl::string_view& path) {
  if (registered_methods_.empty()) return nullptr;
  // check for an exact match with host
  auto it = registered_methods_.find(std::pair(host, path));
  if (it != registered_methods_.end()) {
    return it->second.get();
  }
  // check for wildcard method definition (no host set)
  it = registered_methods_.find(std::pair("", path));
  if (it != registered_methods_.end()) {
    return it->second.get();
  }
  return nullptr;
}

void Server::SetRegisteredMethodOnMetadata(ClientMetadata& metadata) {
  auto* authority = metadata.get_pointer(HttpAuthorityMetadata());
  if (authority == nullptr) {
    authority = metadata.get_pointer(HostMetadata());
    if (authority == nullptr) {
      // Authority not being set is an RPC error.
      return;
    }
  }
  auto* path = metadata.get_pointer(HttpPathMetadata());
  if (path == nullptr) {
    // Path not being set would result in an RPC error.
    return;
  }
  RegisteredMethod* method =
      GetRegisteredMethod(authority->as_string_view(), path->as_string_view());
  // insert in metadata
  metadata.Set(GrpcRegisteredMethod(), method);
}

void Server::ChannelData::AcceptStream(void* arg, Transport* /*transport*/,
                                       const void* transport_server_data) {
  auto* chand = static_cast<Server::ChannelData*>(arg);
  // create a call
  grpc_call_create_args args;
  args.channel = chand->channel_->RefAsSubclass<Channel>();
  args.server = chand->server_.get();
  args.parent = nullptr;
  args.propagation_mask = 0;
  args.cq = nullptr;
  args.pollset_set_alternative = nullptr;
  args.server_transport_data = transport_server_data;
  args.send_deadline = Timestamp::InfFuture();
  auto arena_init = [chand](Arena* arena) {
    MaybeSetCallConnectionContext(arena, chand->connection_);
  };
  args.arena_init_function = arena_init;
  grpc_call* call;
  grpc_error_handle error = grpc_call_create(&args, &call);

  if (chand->parent_arena() != nullptr && call != nullptr) {
    auto* call_arena = grpc_call_get_arena(call);
    auto* parent_link = call_arena->New<ParentCallContext>();
    parent_link->arena = chand->parent_arena()->Ref();
    call_arena->SetContext<ParentCallContext>(parent_link);
  }
  grpc_call_stack* call_stack = grpc_call_get_call_stack(call);
  GRPC_CHECK_NE(call_stack, nullptr);
  grpc_call_element* elem = grpc_call_stack_element(call_stack, 0);
  auto* calld = static_cast<Server::CallData*>(elem->call_data);
  if (!error.ok()) {
    calld->FailCallCreation();
    return;
  }
  calld->Start(elem);
}

void Server::ChannelData::FinishDestroy(void* arg,
                                        grpc_error_handle /*error*/) {
  auto* chand = static_cast<Server::ChannelData*>(arg);
  Server* server = chand->server_.get();
  auto* channel_stack = chand->channel_->channel_stack();
  chand->channel_.reset();
  chand->connection_.reset();
  server->Unref();
  GRPC_CHANNEL_STACK_UNREF(channel_stack, "Server::ChannelData::Destroy");
}

void Server::ChannelData::Destroy() {
  if (!IsServerConnectionManagementEnabled()) {
    if (!list_position_.has_value()) return;
    GRPC_CHECK(server_ != nullptr);
  } else {
    if (server_ == nullptr) return;
  }
  server_->Ref().release();  // Released in FinishDestroy().
  if (!IsServerConnectionManagementEnabled()) {
    server_->channels_.erase(*list_position_);
    list_position_.reset();
    server_->MaybeFinishShutdown();
  }
  // Unreffed by FinishDestroy
  GRPC_CHANNEL_STACK_REF(channel_->channel_stack(),
                         "Server::ChannelData::Destroy");
  GRPC_CLOSURE_INIT(&finish_destroy_channel_closure_, FinishDestroy, this,
                    grpc_schedule_on_exec_ctx);
  GRPC_TRACE_LOG(server, INFO)
      << "[server " << server_.get() << " channel_data " << this
      << "] disconnected client";
  grpc_transport_op* op =
      grpc_make_transport_op(&finish_destroy_channel_closure_);
  op->set_accept_stream = true;
  grpc_channel_next_op(grpc_channel_stack_element(channel_->channel_stack(), 0),
                       op);
}

grpc_error_handle Server::ChannelData::InitChannelElement(
    grpc_channel_element* elem, grpc_channel_element_args* args) {
  GRPC_CHECK(args->is_first);
  GRPC_CHECK(!args->is_last);
  new (elem->channel_data) ChannelData();
  return absl::OkStatus();
}

void Server::ChannelData::DestroyChannelElement(grpc_channel_element* elem) {
  auto* chand = static_cast<ChannelData*>(elem->channel_data);
  chand->~ChannelData();
}

//
// Server::CallData
//

Server::CallData::CallData(grpc_call_element* elem,
                           const grpc_call_element_args& args,
                           RefCountedPtr<Server> server)
    : server_(std::move(server)),
      call_(grpc_call_from_top_element(elem)),
      call_combiner_(args.call_combiner) {
  GRPC_CLOSURE_INIT(&recv_initial_metadata_ready_, RecvInitialMetadataReady,
                    elem, grpc_schedule_on_exec_ctx);
  GRPC_CLOSURE_INIT(&recv_trailing_metadata_ready_, RecvTrailingMetadataReady,
                    elem, grpc_schedule_on_exec_ctx);

  // TODO(snohria) : [PH2][P1][Server] : Add the same for Call-V3 as well.
  server_->stream_quota_->IncrementOutstandingRequests();
}

Server::CallData::~CallData() {
  GRPC_CHECK(state_.load(std::memory_order_relaxed) != CallState::PENDING);
  grpc_metadata_array_destroy(&initial_metadata_);
  grpc_byte_buffer_destroy(payload_);

  if (server_ != nullptr) {
    // TODO(snohria) : [PH2][P1][Server] : Add the same for Call-V3 as well.
    server_->stream_quota_->DecrementOutstandingRequests();
  }
}

void Server::CallData::SetState(CallState state) {
  state_.store(state, std::memory_order_relaxed);
}

bool Server::CallData::MaybeActivate() {
  CallState expected = CallState::PENDING;
  return state_.compare_exchange_strong(expected, CallState::ACTIVATED,
                                        std::memory_order_acq_rel,
                                        std::memory_order_relaxed);
}

void Server::CallData::FailCallCreation() {
  CallState expected_not_started = CallState::NOT_STARTED;
  CallState expected_pending = CallState::PENDING;
  if (state_.compare_exchange_strong(expected_not_started, CallState::ZOMBIED,
                                     std::memory_order_acq_rel,
                                     std::memory_order_acquire)) {
    KillZombie();
  } else if (state_.compare_exchange_strong(
                 expected_pending, CallState::ZOMBIED,
                 std::memory_order_acq_rel, std::memory_order_relaxed)) {
    // Zombied call will be destroyed when it's removed from the pending
    // queue... later.
  }
}

void Server::CallData::Start(grpc_call_element* elem) {
  grpc_op op;
  op.op = GRPC_OP_RECV_INITIAL_METADATA;
  op.flags = 0;
  op.reserved = nullptr;
  op.data.recv_initial_metadata.recv_initial_metadata = &initial_metadata_;
  GRPC_CLOSURE_INIT(&recv_initial_metadata_batch_complete_,
                    RecvInitialMetadataBatchComplete, elem,
                    grpc_schedule_on_exec_ctx);
  grpc_call_start_batch_and_execute(call_, &op, 1,
                                    &recv_initial_metadata_batch_complete_);
}

void Server::CallData::Publish(size_t cq_idx, RequestedCall* rc) {
  grpc_call_set_completion_queue(call_, rc->cq_bound_to_call);
  *rc->call = call_;
  cq_new_ = server_->cqs_[cq_idx];
  std::swap(*rc->initial_metadata, initial_metadata_);
  switch (rc->type) {
    case RequestedCall::Type::BATCH_CALL:
      GRPC_CHECK(host_.has_value());
      GRPC_CHECK(path_.has_value());
      rc->data.batch.details->host = CSliceRef(host_->c_slice());
      rc->data.batch.details->method = CSliceRef(path_->c_slice());
      rc->data.batch.details->deadline =
          deadline_.as_timespec(GPR_CLOCK_MONOTONIC);
      break;
    case RequestedCall::Type::REGISTERED_CALL:
      *rc->data.registered.deadline =
          deadline_.as_timespec(GPR_CLOCK_MONOTONIC);
      if (rc->data.registered.optional_payload != nullptr) {
        *rc->data.registered.optional_payload = payload_;
        payload_ = nullptr;
      }
      break;
    default:
      GPR_UNREACHABLE_CODE(return);
  }
  grpc_cq_end_op(cq_new_, rc->tag, absl::OkStatus(), Server::DoneRequestEvent,
                 rc, &rc->completion, true);
}

void Server::CallData::PublishNewRpc(void* arg, grpc_error_handle error) {
  grpc_call_element* call_elem = static_cast<grpc_call_element*>(arg);
  auto* calld = static_cast<Server::CallData*>(call_elem->call_data);
  auto* chand = static_cast<Server::ChannelData*>(call_elem->channel_data);
  RequestMatcherInterface* rm = calld->matcher_;
  Server* server = rm->server();
  if (!error.ok() || server->ShutdownCalled()) {
    calld->state_.store(CallState::ZOMBIED, std::memory_order_relaxed);
    calld->KillZombie();
    return;
  }
  rm->MatchOrQueue(chand->cq_idx(), calld);
}

namespace {

void KillZombieClosure(void* call, grpc_error_handle /*error*/) {
  grpc_call_unref(static_cast<grpc_call*>(call));
}

}  // namespace

void Server::CallData::KillZombie() {
  GRPC_CLOSURE_INIT(&kill_zombie_closure_, KillZombieClosure, call_,
                    grpc_schedule_on_exec_ctx);
  ExecCtx::Run(DEBUG_LOCATION, &kill_zombie_closure_, absl::OkStatus());
}

// If this changes, change MakeCallPromise too.
void Server::CallData::StartNewRpc(grpc_call_element* elem) {
  if (server_->ShutdownCalled()) {
    state_.store(CallState::ZOMBIED, std::memory_order_relaxed);
    KillZombie();
    return;
  }
  // Find request matcher.
  matcher_ = server_->unregistered_request_matcher_.get();
  grpc_server_register_method_payload_handling payload_handling =
      GRPC_SRM_PAYLOAD_NONE;
  if (path_.has_value() && host_.has_value()) {
    RegisteredMethod* rm = static_cast<RegisteredMethod*>(
        recv_initial_metadata_->get(GrpcRegisteredMethod()).value_or(nullptr));
    if (rm != nullptr) {
      matcher_ = rm->matcher.get();
      payload_handling = rm->payload_handling;
    }
  }
  // Start recv_message op if needed.
  switch (payload_handling) {
    case GRPC_SRM_PAYLOAD_NONE:
      PublishNewRpc(elem, absl::OkStatus());
      break;
    case GRPC_SRM_PAYLOAD_READ_INITIAL_BYTE_BUFFER: {
      grpc_op op;
      op.op = GRPC_OP_RECV_MESSAGE;
      op.flags = 0;
      op.reserved = nullptr;
      op.data.recv_message.recv_message = &payload_;
      GRPC_CLOSURE_INIT(&publish_, PublishNewRpc, elem,
                        grpc_schedule_on_exec_ctx);
      grpc_call_start_batch_and_execute(call_, &op, 1, &publish_);
      break;
    }
  }
}

void Server::CallData::RecvInitialMetadataBatchComplete(
    void* arg, grpc_error_handle error) {
  grpc_call_element* elem = static_cast<grpc_call_element*>(arg);
  auto* calld = static_cast<Server::CallData*>(elem->call_data);
  if (!error.ok()) {
    VLOG(2) << "Failed call creation: " << StatusToString(error);
    calld->FailCallCreation();
    return;
  }
  calld->StartNewRpc(elem);
}

void Server::CallData::StartTransportStreamOpBatchImpl(
    grpc_call_element* elem, grpc_transport_stream_op_batch* batch) {
  if (batch->recv_initial_metadata) {
    recv_initial_metadata_ =
        batch->payload->recv_initial_metadata.recv_initial_metadata;
    original_recv_initial_metadata_ready_ =
        batch->payload->recv_initial_metadata.recv_initial_metadata_ready;
    batch->payload->recv_initial_metadata.recv_initial_metadata_ready =
        &recv_initial_metadata_ready_;
  }
  if (batch->recv_trailing_metadata) {
    original_recv_trailing_metadata_ready_ =
        batch->payload->recv_trailing_metadata.recv_trailing_metadata_ready;
    batch->payload->recv_trailing_metadata.recv_trailing_metadata_ready =
        &recv_trailing_metadata_ready_;
  }
  grpc_call_next_op(elem, batch);
}

void Server::CallData::RecvInitialMetadataReady(void* arg,
                                                grpc_error_handle error) {
  grpc_call_element* elem = static_cast<grpc_call_element*>(arg);
  CallData* calld = static_cast<CallData*>(elem->call_data);
  if (error.ok()) {
    calld->path_ = calld->recv_initial_metadata_->Take(HttpPathMetadata());
    auto* host =
        calld->recv_initial_metadata_->get_pointer(HttpAuthorityMetadata());
    if (host != nullptr) calld->host_.emplace(host->Ref());
  }
  auto op_deadline = calld->recv_initial_metadata_->get(GrpcTimeoutMetadata());
  if (op_deadline.has_value()) {
    calld->deadline_ = *op_deadline;
    if (IsFailRecvMetadataOnDeadlineExceededEnabled()) {
      error = Call::FromC(calld->call_)->UpdateDeadline(*op_deadline);
    } else {
      Call::FromC(calld->call_)->UpdateDeadline(*op_deadline).IgnoreError();
    }
  }
  if (calld->host_.has_value() && calld->path_.has_value()) {
    // do nothing
  } else if (error.ok()) {
    // Pass the error reference to calld->recv_initial_metadata_error
    error = absl::UnknownError("Missing :authority or :path");
    calld->recv_initial_metadata_error_ = error;
  }
  grpc_closure* closure = calld->original_recv_initial_metadata_ready_;
  calld->original_recv_initial_metadata_ready_ = nullptr;
  if (calld->seen_recv_trailing_metadata_ready_) {
    GRPC_CALL_COMBINER_START(calld->call_combiner_,
                             &calld->recv_trailing_metadata_ready_,
                             calld->recv_trailing_metadata_error_,
                             "continue server recv_trailing_metadata_ready");
  }
  Closure::Run(DEBUG_LOCATION, closure, error);
}

void Server::CallData::RecvTrailingMetadataReady(void* arg,
                                                 grpc_error_handle error) {
  grpc_call_element* elem = static_cast<grpc_call_element*>(arg);
  CallData* calld = static_cast<CallData*>(elem->call_data);
  if (calld->original_recv_initial_metadata_ready_ != nullptr) {
    calld->recv_trailing_metadata_error_ = error;
    calld->seen_recv_trailing_metadata_ready_ = true;
    GRPC_CLOSURE_INIT(&calld->recv_trailing_metadata_ready_,
                      RecvTrailingMetadataReady, elem,
                      grpc_schedule_on_exec_ctx);
    GRPC_CALL_COMBINER_STOP(calld->call_combiner_,
                            "deferring server recv_trailing_metadata_ready "
                            "until after recv_initial_metadata_ready");
    return;
  }
  error = grpc_error_add_child(error, calld->recv_initial_metadata_error_);
  Closure::Run(DEBUG_LOCATION, calld->original_recv_trailing_metadata_ready_,
               error);
}

grpc_error_handle Server::CallData::InitCallElement(
    grpc_call_element* elem, const grpc_call_element_args* args) {
  auto* chand = static_cast<ChannelData*>(elem->channel_data);
  new (elem->call_data) Server::CallData(elem, *args, chand->server());
  return absl::OkStatus();
}

void Server::CallData::DestroyCallElement(
    grpc_call_element* elem, const grpc_call_final_info* /*final_info*/,
    grpc_closure* /*ignored*/) {
  auto* calld = static_cast<CallData*>(elem->call_data);
  calld->~CallData();
}

void Server::CallData::StartTransportStreamOpBatch(
    grpc_call_element* elem, grpc_transport_stream_op_batch* batch) {
  auto* calld = static_cast<CallData*>(elem->call_data);
  calld->StartTransportStreamOpBatchImpl(elem, batch);
}

}  // namespace grpc_core

//
// C-core API
//

grpc_server* grpc_server_create(const grpc_channel_args* args, void* reserved) {
  grpc_core::ExecCtx exec_ctx;
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_server_create(" << args << ", " << reserved << ")";
  grpc_core::Server* server =
      new grpc_core::Server(grpc_core::CoreConfiguration::Get()
                                .channel_args_preconditioning()
                                .PreconditionChannelArgs(args));
  return server->c_ptr();
}

void grpc_server_register_completion_queue(grpc_server* server,
                                           grpc_completion_queue* cq,
                                           void* reserved) {
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_server_register_completion_queue(server=" << server
      << ", cq=" << cq << ", reserved=" << reserved << ")";
  GRPC_CHECK(!reserved);
  auto cq_type = grpc_get_cq_completion_type(cq);
  if (cq_type != GRPC_CQ_NEXT && cq_type != GRPC_CQ_CALLBACK) {
    VLOG(2) << "Completion queue of type " << static_cast<int>(cq_type)
            << " is being registered as a server-completion-queue";
    // Ideally we should log an error and abort but ruby-wrapped-language API
    // calls grpc_completion_queue_pluck() on server completion queues
  }
  grpc_core::Server::FromC(server)->RegisterCompletionQueue(cq);
}

void* grpc_server_register_method(
    grpc_server* server, const char* method, const char* host,
    grpc_server_register_method_payload_handling payload_handling,
    uint32_t flags) {
  GRPC_TRACE_LOG(api, INFO) << "grpc_server_register_method(server=" << server
                            << ", method=" << method << ", host=" << host
                            << ", flags=" << absl::StrFormat("0x%08x", flags);
  return grpc_core::Server::FromC(server)->RegisterMethod(
      method, host, payload_handling, flags);
}

void grpc_server_start(grpc_server* server) {
  grpc_core::ExecCtx exec_ctx;
  GRPC_TRACE_LOG(api, INFO) << "grpc_server_start(server=" << server << ")";
  grpc_core::Server::FromC(server)->Start();
}

void grpc_server_shutdown_and_notify(grpc_server* server,
                                     grpc_completion_queue* cq, void* tag) {
  grpc_core::ExecCtx exec_ctx;
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_server_shutdown_and_notify(server=" << server << ", cq=" << cq
      << ", tag=" << tag << ")";
  grpc_core::Server::FromC(server)->ShutdownAndNotify(cq, tag);
}

void grpc_server_cancel_all_calls(grpc_server* server) {
  grpc_core::ExecCtx exec_ctx;
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_server_cancel_all_calls(server=" << server << ")";
  grpc_core::Server::FromC(server)->CancelAllCalls();
}

void grpc_server_destroy(grpc_server* server) {
  grpc_core::ExecCtx exec_ctx;
  GRPC_TRACE_LOG(api, INFO) << "grpc_server_destroy(server=" << server << ")";
  grpc_core::Server::FromC(server)->Orphan();
}

grpc_call_error grpc_server_request_call(
    grpc_server* server, grpc_call** call, grpc_call_details* details,
    grpc_metadata_array* request_metadata,
    grpc_completion_queue* cq_bound_to_call,
    grpc_completion_queue* cq_for_notification, void* tag) {
  grpc_core::ExecCtx exec_ctx;
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_server_request_call(" << "server=" << server << ", call=" << call
      << ", details=" << details << ", initial_metadata=" << request_metadata
      << ", cq_bound_to_call=" << cq_bound_to_call
      << ", cq_for_notification=" << cq_for_notification << ", tag=" << tag;
  return grpc_core::Server::FromC(server)->RequestCall(
      call, details, request_metadata, cq_bound_to_call, cq_for_notification,
      tag);
}

grpc_call_error grpc_server_request_registered_call(
    grpc_server* server, void* registered_method, grpc_call** call,
    gpr_timespec* deadline, grpc_metadata_array* request_metadata,
    grpc_byte_buffer** optional_payload,
    grpc_completion_queue* cq_bound_to_call,
    grpc_completion_queue* cq_for_notification, void* tag_new) {
  grpc_core::ExecCtx exec_ctx;
  auto* rm =
      static_cast<grpc_core::Server::RegisteredMethod*>(registered_method);
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_server_request_registered_call(" << "server=" << server
      << ", registered_method=" << registered_method << ", call=" << call
      << ", deadline=" << deadline << ", request_metadata=" << request_metadata
      << ", optional_payload=" << optional_payload
      << ", cq_bound_to_call=" << cq_bound_to_call
      << ", cq_for_notification=" << cq_for_notification << ", tag=" << tag_new
      << ")";
  return grpc_core::Server::FromC(server)->RequestRegisteredCall(
      rm, call, deadline, request_metadata, optional_payload, cq_bound_to_call,
      cq_for_notification, tag_new);
}

void grpc_server_config_fetcher_unref(
    grpc_server_config_fetcher* server_config_fetcher) {
  grpc_core::ExecCtx exec_ctx;
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_server_config_fetcher_unref(config_fetcher="
      << server_config_fetcher << ")";
  grpc_core::ServerConfigFetcher::FromC(server_config_fetcher)->Unref();
}

const grpc_arg_pointer_vtable* grpc_server_config_fetcher_arg_vtable(void) {
  return grpc_core::ChannelArgTypeTraits<
      grpc_core::ServerConfigFetcher>::VTable();
}

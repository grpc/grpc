//
//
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
//
//

#include <grpc/grpc.h>

#include <thread>

#include "src/core/call/metadata_batch.h"
#include "src/core/config/core_configuration.h"
#include "src/core/credentials/transport/insecure/insecure_credentials.h"
#include "src/core/credentials/transport/tls/grpc_tls_credentials_options.h"
#include "src/core/credentials/transport/tls/tls_credentials.h"
#include "src/core/credentials/transport/transport_credentials.h"
#include "src/core/ext/transport/chttp2/server/chttp2_server.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_manager.h"
#include "src/core/handshaker/handshaker.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/mitigation_engine/mitigation_engine.h"
#include "src/core/server/server.h"
#include "src/core/util/host_port.h"
#include "test/core/end2end/cq_verifier.h"
#include "test/core/test_util/mock_endpoint.h"
#include "test/core/test_util/port.h"
#include "test/core/test_util/test_config.h"
#include "test/core/test_util/tls_utils.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/notification.h"

using grpc_event_engine::experimental::EventEngine;

namespace grpc_core {
namespace testing {

class Chttp2ServerListenerTestPeer {
 public:
  explicit Chttp2ServerListenerTestPeer(NewChttp2ServerListener* listener)
      : listener_(listener) {}

  static OrphanablePtr<NewChttp2ServerListener> MakeListener(
      const ChannelArgs& args) {
    return MakeOrphanable<NewChttp2ServerListener>(args);
  }

  void OnAccept(grpc_endpoint* tcp, grpc_pollset* accepting_pollset,
                grpc_tcp_server_acceptor* server_acceptor) {
    NewChttp2ServerListener::OnAccept(listener_, tcp, accepting_pollset,
                                      server_acceptor);
  }

  RefCountedPtr<NewChttp2ServerListener> Ref() {
    return listener_->RefAsSubclass<NewChttp2ServerListener>();
  }

 private:
  NewChttp2ServerListener* listener_;
};

class ActiveConnectionTestPeer {
 public:
  explicit ActiveConnectionTestPeer(
      NewChttp2ServerListener::ActiveConnection* connection)
      : connection_(connection) {}

  void OnClose() { connection_->OnClose(); }

  NewChttp2ServerListener::ActiveConnection::HandshakingState*
  handshaking_state() {
    absl::Notification notification;
    NewChttp2ServerListener::ActiveConnection::HandshakingState*
        handshaking_state = nullptr;
    connection_->work_serializer_.Run(
        [&]() {
          handshaking_state = std::get<OrphanablePtr<
              NewChttp2ServerListener::ActiveConnection::HandshakingState>>(
                                  connection_->state_)
                                  .get();
          notification.Notify();
        },
        DEBUG_LOCATION);
    notification.WaitForNotificationWithTimeout(absl::Seconds(5) *
                                                grpc_test_slowdown_factor());
    return handshaking_state;
  }

 private:
  NewChttp2ServerListener::ActiveConnection* connection_;
};

class HandshakingStateTestPeer {
 public:
  explicit HandshakingStateTestPeer(
      NewChttp2ServerListener::ActiveConnection::HandshakingState*
          handshaking_state)
      : handshaking_state_(handshaking_state) {}

  RefCountedPtr<NewChttp2ServerListener::ActiveConnection::HandshakingState>
  Ref() {
    return handshaking_state_->Ref();
  }

  bool WaitForSettingsFrame() {
    absl::Notification settings_received_notification;
    absl::Time deadline =
        absl::Now() + absl::Seconds(5) * grpc_test_slowdown_factor();
    // When settings frame is received, the handshaking state will no longer
    // have a valid timer.
    do {
      absl::Notification callback_done;
      handshaking_state_->connection_->work_serializer_.Run(
          [&]() {
            if (!handshaking_state_->timer_handle_.has_value()) {
              settings_received_notification.Notify();
            }
            callback_done.Notify();
          },
          DEBUG_LOCATION);
      if (!callback_done.WaitForNotificationWithDeadline(deadline)) {
        break;
      }
    } while (!settings_received_notification.HasBeenNotified() &&
             absl::Now() < deadline);
    return settings_received_notification.HasBeenNotified();
  }

 private:
  NewChttp2ServerListener::ActiveConnection::HandshakingState*
      handshaking_state_;
};

class HandshakingConnectionTestPeer {
 public:
  explicit HandshakingConnectionTestPeer(
      NewChttp2ServerListener::HandshakingConnection* connection)
      : connection_(connection) {}

  RefCountedPtr<NewChttp2ServerListener::HandshakingConnection> Ref() {
    return connection_->Ref();
  }

  bool HasHandshakeMgr() {
    bool has_mgr = false;
    absl::Notification done;
    connection_->work_serializer_.Run(
        [&]() {
          has_mgr = connection_->handshake_mgr_ != nullptr;
          done.Notify();
        },
        DEBUG_LOCATION);
    done.WaitForNotification();
    return has_mgr;
  }

  bool IsShutdown() {
    bool shutdown = false;
    absl::Notification done;
    connection_->work_serializer_.Run(
        [&]() {
          shutdown = connection_->shutdown_;
          done.Notify();
        },
        DEBUG_LOCATION);
    done.WaitForNotification();
    return shutdown;
  }

  void InvokeOnHandshakeDone(absl::StatusOr<HandshakerArgs*> result) {
    absl::Notification done;
    connection_->work_serializer_.Run(
        [&]() {
          connection_->OnHandshakeDoneLocked(std::move(result));
          done.Notify();
        },
        DEBUG_LOCATION);
    done.WaitForNotification();
  }

 private:
  NewChttp2ServerListener::HandshakingConnection* connection_;
};

class ServerTestPeer {
 public:
  explicit ServerTestPeer(Server* server) : server_(server) {}

  const std::list<RefCountedPtr<Server::ListenerState>>& listener_states()
      const {
    return server_->listener_states_;
  }

  size_t NumDrainingConnections() {
    MutexLock lock(server_->mu_global_);
    return server_->NumDrainingConnectionsLocked();
  }

 private:
  Server* server_;
};

class ListenerStateTestPeer {
 public:
  explicit ListenerStateTestPeer(Server::ListenerState* listener_state)
      : listener_state_(listener_state) {}

  // Returns the number of connections currently being actively tracked
  size_t ConnectionsSize() {
    MutexLock lock(listener_state_->mu_);
    return listener_state_->connections_.size();
  }

 private:
  Server::ListenerState* listener_state_;
};

namespace {

class TestMitigationEngine : public MitigationEngine {
 public:
  std::optional<Action> EvaluateIncomingConnection(
      const EvaluateArgs& args) override {
    if (args.peer_address == "ipv4:127.0.0.1:12345") {
      return Action::kCloseConnection;
    }
    return std::nullopt;
  }

  std::optional<Action> EvaluateIncomingMetadata(
      absl::string_view, absl::string_view,
      const EvaluateArgs& /*args*/) override {
    return std::nullopt;
  }

  std::optional<Action> EvaluateAllIncomingMetadata(
      const grpc_metadata_batch&, const EvaluateArgs& /*args*/) override {
    return std::nullopt;
  }
};

class TestMitigationEngineProvider : public MitigationEngineProvider {
 public:
  explicit TestMitigationEngineProvider(RefCountedPtr<MitigationEngine> engine)
      : engine_(std::move(engine)) {}
  RefCountedPtr<MitigationEngine> GetEngine() override { return engine_; }

 private:
  RefCountedPtr<MitigationEngine> engine_;
};

class Chttp2ServerListenerTest : public ::testing::Test {
 protected:
  void SetUpServer(const RefCountedPtr<grpc_server_credentials>& creds =
                       MakeRefCounted<InsecureServerCredentials>()) {
    args_ = CoreConfiguration::Get()
                .channel_args_preconditioning()
                .PreconditionChannelArgs(nullptr);
    server_ = MakeOrphanable<Server>(args_);
    grpc_server_add_http2_port(
        server_->c_ptr(),
        JoinHostPort("localhost", grpc_pick_unused_port_or_die()).c_str(),
        creds.get());
    cq_ = grpc_completion_queue_create_for_next(/*reserved=*/nullptr);
    server_->RegisterCompletionQueue(cq_);
    grpc_server_start(server_->c_ptr());
    listener_state_ =
        ServerTestPeer(server_.get()).listener_states().front().get();
    listener_ = DownCast<NewChttp2ServerListener*>(listener_state_->listener());
  }

  void TearDown() override {
    if (server_ == nullptr) return;
    CqVerifier cqv(cq_);
    grpc_server_shutdown_and_notify(server_->c_ptr(), cq_, CqVerifier::tag(-1));
    // In some cases, the server has a lingering connection with an established
    // transport. In such cases, server shutdown results in the start of
    // graceful GOAWAYs which can take a long time for a non-responsive client.
    // grpc_server_cancel_all_calls results in immediate disconnection.
    grpc_server_cancel_all_calls(server_->c_ptr());
    cqv.Expect(CqVerifier::tag(-1), true);
    cqv.Verify();
    server_.reset();
    grpc_completion_queue_destroy(cq_);
  }

  ChannelArgs args_;
  OrphanablePtr<Server> server_;
  Server::ListenerState* listener_state_;
  NewChttp2ServerListener* listener_;
  grpc_completion_queue* cq_ = nullptr;
};

TEST_F(Chttp2ServerListenerTest, Basic) {
  SetUpServer();
  listener_state_->connection_quota()->SetMaxIncomingConnections(10);
  auto mock_endpoint_controller =
      grpc_event_engine::experimental::MockEndpointController::Create(
          args_.GetObjectRef<EventEngine>());
  Chttp2ServerListenerTestPeer(listener_).OnAccept(
      /*tcp=*/mock_endpoint_controller->TakeCEndpoint(),
      /*accepting_pollset=*/nullptr,
      /*server_acceptor=*/nullptr);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
}

TEST_F(Chttp2ServerListenerTest, NoConnectionQuota) {
  SetUpServer();
  listener_state_->connection_quota()->SetMaxIncomingConnections(0);
  auto mock_endpoint_controller =
      grpc_event_engine::experimental::MockEndpointController::Create(
          args_.GetObjectRef<EventEngine>());
  Chttp2ServerListenerTestPeer(listener_).OnAccept(
      /*tcp=*/mock_endpoint_controller->TakeCEndpoint(),
      /*accepting_pollset=*/nullptr,
      /*server_acceptor=*/nullptr);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(Chttp2ServerListenerTest, ConnectionRefusedAfterShutdown) {
  SetUpServer();
  listener_state_->connection_quota()->SetMaxIncomingConnections(10);
  // Take ref on listener to prevent destruction of listener
  RefCountedPtr<NewChttp2ServerListener> listener_ref =
      Chttp2ServerListenerTestPeer(listener_).Ref();
  grpc_server_shutdown_and_notify(server_->c_ptr(), cq_, CqVerifier::tag(1));
  auto mock_endpoint_controller =
      grpc_event_engine::experimental::MockEndpointController::Create(
          args_.GetObjectRef<EventEngine>());
  Chttp2ServerListenerTestPeer(listener_).OnAccept(
      /*tcp=*/mock_endpoint_controller->TakeCEndpoint(),
      /*accepting_pollset=*/nullptr,
      /*server_acceptor=*/nullptr);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  // Let go of the ref to allow server shutdown to complete.
  {
    // TODO(yashykt): Remove ExecCtx when we are no longer using it for shutdown
    // notification.
    ExecCtx exec_ctx;
    listener_ref.reset();
  }
  CqVerifier cqv(cq_);
  cqv.Expect(CqVerifier::tag(1), true);
  cqv.Verify();
}

TEST_F(Chttp2ServerListenerTest, EvaluateIncomingConnectionRejected) {
  auto engine = MakeRefCounted<TestMitigationEngine>();
  auto provider = MakeRefCounted<TestMitigationEngineProvider>(engine);

  args_ = CoreConfiguration::Get()
              .channel_args_preconditioning()
              .PreconditionChannelArgs(nullptr);
  args_ = args_.SetObject(provider);

  server_ = MakeOrphanable<Server>(args_);
  grpc_server_add_http2_port(
      server_->c_ptr(),
      JoinHostPort("localhost", grpc_pick_unused_port_or_die()).c_str(),
      MakeRefCounted<InsecureServerCredentials>().get());
  cq_ = grpc_completion_queue_create_for_next(/*reserved=*/nullptr);
  server_->RegisterCompletionQueue(cq_);
  grpc_server_start(server_->c_ptr());
  listener_state_ =
      ServerTestPeer(server_.get()).listener_states().front().get();
  listener_ = DownCast<NewChttp2ServerListener*>(listener_state_->listener());

  listener_state_->connection_quota()->SetMaxIncomingConnections(10);

  auto mock_endpoint_controller =
      grpc_event_engine::experimental::MockEndpointController::Create(
          args_.GetObjectRef<EventEngine>());

  Chttp2ServerListenerTestPeer(listener_).OnAccept(
      /*tcp=*/mock_endpoint_controller->TakeCEndpoint(),
      /*accepting_pollset=*/nullptr,
      /*server_acceptor=*/nullptr);

  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

class Chttp2ActiveConnectionTest : public Chttp2ServerListenerTest {
 protected:
  void SetUp() override {
    if (IsServerConnectionManagementEnabled()) {
      GTEST_SKIP()
          << "Requires server_connection_management experiment to be disabled";
    }
  }
};

TEST_F(Chttp2ActiveConnectionTest, CloseWithoutHandshakeStarting) {
  SetUpServer();
  listener_state_->connection_quota()->SetMaxIncomingConnections(10);
  // Add a connection
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto connection = MakeOrphanable<NewChttp2ServerListener::ActiveConnection>(
      listener_state_->Ref(), /*tcp_server=*/nullptr,
      /*accepting_pollset=*/nullptr,
      /*acceptor=*/nullptr, args_,
      listener_state_->memory_quota()->CreateMemoryOwner(), nullptr);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  // On close, the connection count should go back to 0.
  ActiveConnectionTestPeer(connection.get()).OnClose();
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

RefCountedPtr<grpc_server_credentials> CreateSecureServerCredentials() {
  std::string ca_cert =
      testing::GetFileContents("src/core/tsi/test_creds/client.pem");
  std::string server_cert =
      testing::GetFileContents("src/core/tsi/test_creds/server1.pem");
  std::string server_key =
      testing::GetFileContents("src/core/tsi/test_creds/server1.key");
  grpc_tls_credentials_options* options = grpc_tls_credentials_options_create();
  // Set credential provider.
  grpc_tls_identity_pairs* server_pairs = grpc_tls_identity_pairs_create();
  grpc_tls_identity_pairs_add_pair(server_pairs, server_key.c_str(),
                                   server_cert.c_str());
  grpc_tls_certificate_provider* server_provider =
      grpc_tls_certificate_provider_in_memory_create();
  grpc_tls_certificate_provider_in_memory_set_root_certificate(server_provider,
                                                               ca_cert.c_str());
  grpc_tls_certificate_provider_in_memory_set_identity_certificate(
      server_provider, server_pairs);
  grpc_tls_credentials_options_set_root_certificate_provider(options,
                                                             server_provider);
  grpc_tls_credentials_options_set_identity_certificate_provider(
      options, server_provider);
  grpc_tls_certificate_provider_release(server_provider);
  // Set client certificate request type.
  grpc_tls_credentials_options_set_cert_request_type(
      options, GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  grpc_server_credentials* creds = grpc_tls_server_credentials_create(options);
  return RefCountedPtr<grpc_server_credentials>(creds);
}

TEST_F(Chttp2ActiveConnectionTest, CloseDuringHandshake) {
  // Use TlsCreds to make sure handshake doesn't complete.
  SetUpServer(CreateSecureServerCredentials());
  listener_state_->connection_quota()->SetMaxIncomingConnections(10);
  // Add a connection
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto connection = MakeOrphanable<NewChttp2ServerListener::ActiveConnection>(
      listener_state_->Ref(), /*tcp_server=*/nullptr,
      /*accepting_pollset=*/nullptr,
      /*acceptor=*/nullptr, args_,
      listener_state_->memory_quota()->CreateMemoryOwner(), nullptr);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  // On close, the connection count should go back to 0.
  ActiveConnectionTestPeer(connection.get()).OnClose();
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
}

TEST_F(Chttp2ActiveConnectionTest, CloseAfterHandshakeButBeforeSettingsFrame) {
  SetUpServer();
  listener_state_->connection_quota()->SetMaxIncomingConnections(10);
  // Add a connection
  auto mock_endpoint_controller =
      grpc_event_engine::experimental::MockEndpointController::Create(
          args_.GetObjectRef<EventEngine>());
  mock_endpoint_controller->NoMoreReads();
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto connection = MakeOrphanable<NewChttp2ServerListener::ActiveConnection>(
      listener_state_->Ref(), /*tcp_server=*/nullptr,
      /*accepting_pollset=*/nullptr,
      /*acceptor=*/nullptr, args_,
      listener_state_->memory_quota()->CreateMemoryOwner(),
      OrphanablePtr<grpc_endpoint>(mock_endpoint_controller->TakeCEndpoint()));
  auto* connection_ptr = connection.get();
  listener_state_->AddLogicalConnection(std::move(connection), args_,
                                        /*endpoint=*/nullptr);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  connection_ptr->Start(args_);
  // Wait for handshake to be done. When handshake is done, the connection will
  // be removed from the ListenerState's connection map since there is no config
  // fetcher.
  absl::Time test_deadline =
      absl::Now() + absl::Seconds(10) * grpc_test_slowdown_factor();
  while (ListenerStateTestPeer(listener_state_).ConnectionsSize() != 0) {
    ASSERT_LE(absl::Now(), test_deadline);
    // Yield for other threads to make progress.
    // If the test turns out to be flaky, convert this to a sleep.
    std::this_thread::yield();
  }
  // Trigger close from the server
  grpc_server_cancel_all_calls(server_->c_ptr());
  while (listener_state_->connection_quota()
             ->TestOnlyActiveIncomingConnections() != 0) {
    ASSERT_LE(absl::Now(), test_deadline);
    // Yield for other threads to make progress.
    // If the test turns out to be flaky, convert this to a sleep.
    std::this_thread::yield();
  }
}

TEST_F(Chttp2ActiveConnectionTest, CloseAfterSettingsFrame) {
  SetUpServer();
  listener_state_->connection_quota()->SetMaxIncomingConnections(10);
  // Add a connection
  auto mock_endpoint_controller =
      grpc_event_engine::experimental::MockEndpointController::Create(
          args_.GetObjectRef<EventEngine>());
  // Provide settings frame to the mock endpoint
  mock_endpoint_controller->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(
          "PRI * "
          "HTTP/2.0\r\n\r\nSM\r\n\r\n\x00\x00\x00\x04\x00\x00\x00\x00\x00"));
  mock_endpoint_controller->NoMoreReads();
  ASSERT_TRUE(listener_state_->connection_quota()->AllowIncomingConnection(
      listener_state_->memory_quota(), "peer"));
  auto connection = MakeOrphanable<NewChttp2ServerListener::ActiveConnection>(
      listener_state_->Ref(), /*tcp_server=*/nullptr,
      /*accepting_pollset=*/nullptr,
      /*acceptor=*/nullptr, args_,
      listener_state_->memory_quota()->CreateMemoryOwner(),
      OrphanablePtr<grpc_endpoint>(mock_endpoint_controller->TakeCEndpoint()));
  auto* connection_ptr = connection.get();
  // Keep the handshaking state alive for verification
  RefCountedPtr<NewChttp2ServerListener::ActiveConnection::HandshakingState>
      handshaking_state =
          HandshakingStateTestPeer(
              ActiveConnectionTestPeer(connection_ptr).handshaking_state())
              .Ref();
  listener_state_->AddLogicalConnection(std::move(connection), args_,
                                        /*endpoint=*/nullptr);
  EXPECT_EQ(
      listener_state_->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  connection_ptr->Start(args_);
  // Wait for handshake to be done. When handshake is done, the connection will
  // be removed from the ListenerState's connection map since there is no config
  // fetcher.
  absl::Time test_deadline =
      absl::Now() + absl::Seconds(10) * grpc_test_slowdown_factor();
  while (ListenerStateTestPeer(listener_state_).ConnectionsSize() != 0) {
    ASSERT_LE(absl::Now(), test_deadline);
    // Yield for other threads to make progress.
    // If the test turns out to be flaky, convert this to a sleep.
    std::this_thread::yield();
  }
  // Wait for settings frame to be received.
  ASSERT_TRUE(
      HandshakingStateTestPeer(handshaking_state.get()).WaitForSettingsFrame());
  // Trigger close from the server
  grpc_server_cancel_all_calls(server_->c_ptr());
  while (listener_state_->connection_quota()
             ->TestOnlyActiveIncomingConnections() != 0) {
    ASSERT_LE(absl::Now(), test_deadline);
    // Yield for other threads to make progress.
    // If the test turns out to be flaky, convert this to a sleep.
    std::this_thread::yield();
  }
}

TEST(HandshakingConnectionTest, OrphanBeforeStartReleasesQuota) {
  if (!IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Requires server_connection_management experiment";
  }
  ChannelArgs args = CoreConfiguration::Get()
                         .channel_args_preconditioning()
                         .PreconditionChannelArgs(nullptr);
  OrphanablePtr<Server> server = MakeOrphanable<Server>(args);
  server->AddListener(Chttp2ServerListenerTestPeer::MakeListener(args));
  grpc_completion_queue* cq =
      grpc_completion_queue_create_for_next(/*reserved=*/nullptr);
  server->RegisterCompletionQueue(cq);
  grpc_server_start(server->c_ptr());
  Server::ListenerState* listener_state =
      ServerTestPeer(server.get()).listener_states().front().get();
  listener_state->connection_quota()->SetMaxIncomingConnections(10);

  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  auto connection =
      MakeOrphanable<NewChttp2ServerListener::HandshakingConnection>(
          listener_state->Ref(), /*tcp_server=*/nullptr,
          /*accepting_pollset=*/nullptr, /*acceptor=*/nullptr, args);
  auto connection_ref = HandshakingConnectionTestPeer(connection.get()).Ref();
  HandshakingConnectionTestPeer peer(connection_ref.get());
  std::optional<ChannelArgs> new_args =
      listener_state->AddHandshakingConnection(std::move(connection), args,
                                               /*endpoint=*/nullptr);
  ASSERT_TRUE(new_args.has_value());
  EXPECT_EQ(
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);

  // Shut down the server so DrainConnectionsLocked() posts
  // HandshakingConnection::Orphan() to the EventEngine. Wait for Orphan() to
  // run on the WorkSerializer (setting shutdown_ = true) before calling
  // Start(nullptr, *new_args) so StartLocked() deterministically takes its
  // early-return path instead of invoking DoHandshake().
  grpc_server_shutdown_and_notify(server->c_ptr(), cq, CqVerifier::tag(-1));
  absl::Time test_deadline =
      absl::Now() + absl::Seconds(10) * grpc_test_slowdown_factor();
  while (!peer.IsShutdown()) {
    ASSERT_LE(absl::Now(), test_deadline);
    std::this_thread::yield();
  }
  connection_ref->Start(/*endpoint=*/nullptr, *new_args);
  connection_ref.reset();

  while (
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections() !=
      0) {
    ASSERT_LE(absl::Now(), test_deadline);
    std::this_thread::yield();
  }

  CqVerifier cqv(cq);
  cqv.Expect(CqVerifier::tag(-1), true);
  cqv.Verify();
  server.reset();
  grpc_completion_queue_destroy(cq);
}

TEST(HandshakingConnectionTest, OrphanBeforeHandshakeDoneDrains) {
  if (!IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Requires server_connection_management experiment";
  }
  ChannelArgs args = CoreConfiguration::Get()
                         .channel_args_preconditioning()
                         .PreconditionChannelArgs(nullptr)
                         .Set(GRPC_ARG_USE_V3_STACK, false);
  OrphanablePtr<Server> server = MakeOrphanable<Server>(args);
  server->AddListener(Chttp2ServerListenerTestPeer::MakeListener(args));
  grpc_completion_queue* cq =
      grpc_completion_queue_create_for_next(/*reserved=*/nullptr);
  server->RegisterCompletionQueue(cq);
  grpc_server_start(server->c_ptr());
  Server::ListenerState* listener_state =
      ServerTestPeer(server.get()).listener_states().front().get();
  listener_state->connection_quota()->SetMaxIncomingConnections(10);

  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  auto connection =
      MakeOrphanable<NewChttp2ServerListener::HandshakingConnection>(
          listener_state->Ref(), /*tcp_server=*/nullptr,
          /*accepting_pollset=*/nullptr, /*acceptor=*/nullptr, args);
  auto connection_ref = HandshakingConnectionTestPeer(connection.get()).Ref();
  HandshakingConnectionTestPeer peer(connection_ref.get());
  std::optional<ChannelArgs> new_args =
      listener_state->AddHandshakingConnection(std::move(connection), args,
                                               /*endpoint=*/nullptr);
  ASSERT_TRUE(new_args.has_value());

  // StopListening() extracts the handshaking connection and queues Orphan()
  // without publishing shutdown.
  {
    ExecCtx exec_ctx;
    server->StopListening();
  }
  absl::Time test_deadline =
      absl::Now() + absl::Seconds(10) * grpc_test_slowdown_factor();
  while (!peer.IsShutdown()) {
    ASSERT_LE(absl::Now(), test_deadline);
    std::this_thread::yield();
  }
  // handshake_mgr_ must remain alive until destruction so HandshakerArgs* stays
  // valid for OnHandshakeDoneLocked().
  EXPECT_TRUE(peer.HasHandshakeMgr());

  auto mock_endpoint_controller =
      grpc_event_engine::experimental::MockEndpointController::Create(
          args.GetObjectRef<EventEngine>());
  Http2SettingsManager settings;
  std::ignore = settings.MaybeSendUpdate();
  HandshakerArgs handshaker_args;
  handshaker_args.endpoint.reset(mock_endpoint_controller->TakeCEndpoint());
  handshaker_args.args = new_args->SetObject(
      MakeRefCounted<Http2SettingsHandshakeResult>(settings, Timestamp::Now()));
  peer.InvokeOnHandshakeDone(&handshaker_args);
  EXPECT_EQ(ServerTestPeer(server.get()).NumDrainingConnections(), 1u);
  EXPECT_EQ(
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections(),
      1);
  {
    ExecCtx exec_ctx;
    connection_ref.reset();
  }

  grpc_server_shutdown_and_notify(server->c_ptr(), cq, CqVerifier::tag(-1));
  grpc_server_cancel_all_calls(server->c_ptr());
  CqVerifier cqv(cq);
  cqv.Expect(CqVerifier::tag(-1), true);
  cqv.Verify();
  EXPECT_EQ(
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  {
    ExecCtx exec_ctx;
    server.reset();
  }
  grpc_completion_queue_destroy(cq);
}

TEST(HandshakingConnectionTest, OrphanBeforeHandshakeDoneErrorReleasesQuota) {
  if (!IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Requires server_connection_management experiment";
  }
  ChannelArgs args = CoreConfiguration::Get()
                         .channel_args_preconditioning()
                         .PreconditionChannelArgs(nullptr);
  OrphanablePtr<Server> server = MakeOrphanable<Server>(args);
  server->AddListener(Chttp2ServerListenerTestPeer::MakeListener(args));
  grpc_completion_queue* cq =
      grpc_completion_queue_create_for_next(/*reserved=*/nullptr);
  server->RegisterCompletionQueue(cq);
  grpc_server_start(server->c_ptr());
  Server::ListenerState* listener_state =
      ServerTestPeer(server.get()).listener_states().front().get();
  listener_state->connection_quota()->SetMaxIncomingConnections(10);

  ASSERT_TRUE(listener_state->connection_quota()->AllowIncomingConnection(
      listener_state->memory_quota(), "peer"));
  auto connection =
      MakeOrphanable<NewChttp2ServerListener::HandshakingConnection>(
          listener_state->Ref(), /*tcp_server=*/nullptr,
          /*accepting_pollset=*/nullptr, /*acceptor=*/nullptr, args);
  auto connection_ref = HandshakingConnectionTestPeer(connection.get()).Ref();
  HandshakingConnectionTestPeer peer(connection_ref.get());
  ASSERT_TRUE(listener_state
                  ->AddHandshakingConnection(std::move(connection), args,
                                             /*endpoint=*/nullptr)
                  .has_value());

  {
    ExecCtx exec_ctx;
    server->StopListening();
  }
  absl::Time test_deadline =
      absl::Now() + absl::Seconds(10) * grpc_test_slowdown_factor();
  while (!peer.IsShutdown()) {
    ASSERT_LE(absl::Now(), test_deadline);
    std::this_thread::yield();
  }
  EXPECT_TRUE(peer.HasHandshakeMgr());

  peer.InvokeOnHandshakeDone(absl::UnavailableError("cancelled"));
  EXPECT_EQ(ServerTestPeer(server.get()).NumDrainingConnections(), 0u);
  EXPECT_EQ(
      listener_state->connection_quota()->TestOnlyActiveIncomingConnections(),
      0);
  {
    ExecCtx exec_ctx;
    connection_ref.reset();
  }

  grpc_server_shutdown_and_notify(server->c_ptr(), cq, CqVerifier::tag(-1));
  CqVerifier cqv(cq);
  cqv.Expect(CqVerifier::tag(-1), true);
  cqv.Verify();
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
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

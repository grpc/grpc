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

#include <grpc/grpc.h>
#include <grpcpp/channel.h>
#include <grpcpp/client_context.h>
#include <grpcpp/completion_queue.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <grpcpp/server_connection.h>
#include <grpcpp/server_context.h>
#include <grpcpp/support/channel_arguments.h>
#include <grpcpp/support/server_callback.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/proto/grpc/testing/echo.grpc.pb.h"
#include "test/core/test_util/test_config.h"
#include "test/cpp/end2end/end2end_test_utils.h"
#include "gtest/gtest.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace grpc {
namespace testing {
namespace {

using ::grpc::experimental::GetConnection;
using ::grpc::experimental::ServerConnection;

class ConnectionTrackingService final : public EchoTestService::Service {
 public:
  Status Echo(ServerContext* context, const EchoRequest* request,
              EchoResponse* response) override {
    const ServerContext& const_ctx = *context;
    auto conn = GetConnection(const_ctx);
    std::string peer = context->peer();
    {
      std::lock_guard<std::mutex> lock(mu_);
      last_connection_ = conn;
      last_peer_ = std::move(peer);
      if (on_echo_ != nullptr) {
        on_echo_(conn);
      }
    }
    response->set_message(request->message());
    return Status::OK;
  }

  Status BidiStream(
      ServerContext* context,
      ServerReaderWriter<EchoResponse, EchoRequest>* stream) override {
    auto conn = GetConnection(*context);
    {
      std::lock_guard<std::mutex> lock(mu_);
      last_connection_ = conn;
    }
    EchoRequest request;
    while (stream->Read(&request)) {
      EchoResponse response;
      response.set_message(request.message());
      if (!stream->Write(response)) break;
    }
    return Status::OK;
  }

  std::shared_ptr<ServerConnection> last_connection() {
    std::lock_guard<std::mutex> lock(mu_);
    return last_connection_;
  }

  std::string last_peer() {
    std::lock_guard<std::mutex> lock(mu_);
    return last_peer_;
  }

  void ClearLastConnection() {
    std::lock_guard<std::mutex> lock(mu_);
    last_connection_.reset();
  }

  void SetOnEcho(std::function<void(std::shared_ptr<ServerConnection>)> cb) {
    std::lock_guard<std::mutex> lock(mu_);
    on_echo_ = std::move(cb);
  }

 private:
  std::mutex mu_;
  std::shared_ptr<ServerConnection> last_connection_;
  std::string last_peer_;
  std::function<void(std::shared_ptr<ServerConnection>)> on_echo_;
};

class ConnectionTrackingCallbackService final
    : public EchoTestService::CallbackService {
 public:
  ServerUnaryReactor* Echo(CallbackServerContext* context,
                           const EchoRequest* request,
                           EchoResponse* response) override {
    const CallbackServerContext& const_ctx = *context;
    auto conn = GetConnection(const_ctx);
    {
      std::lock_guard<std::mutex> lock(mu_);
      last_connection_ = std::move(conn);
    }
    response->set_message(request->message());
    auto* reactor = context->DefaultReactor();
    reactor->Finish(Status::OK);
    return reactor;
  }

  std::shared_ptr<ServerConnection> last_connection() {
    std::lock_guard<std::mutex> lock(mu_);
    return last_connection_;
  }

 private:
  std::mutex mu_;
  std::shared_ptr<ServerConnection> last_connection_;
};

class ServerConnectionShutdownTest : public ::testing::Test {
 protected:
  void StartServer() {
    ServerBuilder builder;
    int selected_port = 0;
    builder.AddListeningPort("127.0.0.1:0", InsecureServerCredentials(),
                             &selected_port);
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    ASSERT_NE(server_, nullptr);
    ASSERT_GT(selected_port, 0);
    server_address_ = absl::StrCat("127.0.0.1:", selected_port);
  }

  void TearDown() override {
    if (server_ != nullptr) {
      server_->Shutdown(std::chrono::system_clock::now());
      server_.reset();
    }
  }

  std::unique_ptr<EchoTestService::Stub> MakeStub(
      bool use_local_subchannel_pool = false) {
    ChannelArguments args;
    ApplyCommonChannelArguments(args);
    if (use_local_subchannel_pool) {
      args.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
    }
    auto channel = grpc::CreateCustomChannel(
        server_address_, InsecureChannelCredentials(), args);
    return EchoTestService::NewStub(channel);
  }

  Status DoEcho(EchoTestService::Stub* stub,
                const std::string& message = "hello") {
    ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() +
                     std::chrono::seconds(10 * grpc_test_slowdown_factor()));
    EchoRequest req;
    req.set_message(message);
    EchoResponse resp;
    Status s = stub->Echo(&ctx, req, &resp);
    if (s.ok()) {
      EXPECT_EQ(resp.message(), message);
    }
    return s;
  }

  // Polls Echo RPCs on `stub` until one lands on a ServerConnection distinct
  // from `old_conn`, proving the client observed the GOAWAY and opened a new
  // connection.
  std::shared_ptr<ServerConnection> WaitForNewConnection(
      EchoTestService::Stub* stub,
      const std::shared_ptr<ServerConnection>& old_conn) {
    const absl::Time deadline =
        absl::Now() + absl::Seconds(10) * grpc_test_slowdown_factor();
    while (absl::Now() < deadline) {
      Status s = DoEcho(stub, "probe");
      if (s.ok()) {
        auto current = service_.last_connection();
        if (current != nullptr && current != old_conn) {
          return current;
        }
      }
      absl::SleepFor(absl::Milliseconds(10));
    }
    return nullptr;
  }

  ConnectionTrackingService service_;
  std::unique_ptr<Server> server_;
  std::string server_address_;
};

TEST_F(ServerConnectionShutdownTest, UnboundContextReturnsNull) {
  const ServerContext sync_ctx;
  EXPECT_EQ(GetConnection(sync_ctx), nullptr);
  const CallbackServerContext callback_ctx;
  EXPECT_EQ(GetConnection(callback_ctx), nullptr);
}

TEST_F(ServerConnectionShutdownTest, ExperimentDisabledReturnsNull) {
  if (grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management disabled";
  }
  StartServer();
  auto stub = MakeStub();
  ASSERT_TRUE(DoEcho(stub.get()).ok());
  EXPECT_EQ(service_.last_connection(), nullptr);
}

TEST_F(ServerConnectionShutdownTest,
       SyncSameAndDistinctConnectionsPeerAddressAndWeakPtr) {
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  StartServer();
  auto stub1 = MakeStub(/*use_local_subchannel_pool=*/true);
  auto stub2 = MakeStub(/*use_local_subchannel_pool=*/true);

  ASSERT_TRUE(DoEcho(stub1.get(), "rpc1").ok());
  auto conn1a = service_.last_connection();
  std::string peer1 = service_.last_peer();
  ASSERT_NE(conn1a, nullptr);
  EXPECT_TRUE(absl::StartsWith(conn1a->peer_address(), "ipv4:127.0.0.1:"))
      << "peer_address=" << conn1a->peer_address();
  EXPECT_EQ(conn1a->peer_address(), peer1);

  ASSERT_TRUE(DoEcho(stub1.get(), "rpc2").ok());
  auto conn1b = service_.last_connection();
  ASSERT_NE(conn1b, nullptr);
  EXPECT_EQ(conn1a, conn1b);
  EXPECT_EQ(std::hash<std::shared_ptr<ServerConnection>>()(conn1a),
            std::hash<std::shared_ptr<ServerConnection>>()(conn1b));

  ASSERT_TRUE(DoEcho(stub2.get(), "rpc3").ok());
  auto conn2 = service_.last_connection();
  ASSERT_NE(conn2, nullptr);
  EXPECT_NE(conn1a, conn2);
  std::unordered_set<std::shared_ptr<ServerConnection>> conn_set{conn1a, conn1b,
                                                                 conn2};
  EXPECT_EQ(conn_set.size(), 2);

  // Converting to std::weak_ptr stays lockable while the connection is open,
  // even after dropping all test-held shared_ptrs, and expires once closed.
  std::weak_ptr<ServerConnection> weak_conn1 = conn1a;
  std::string saved_peer(conn1a->peer_address());
  conn_set.clear();
  conn1a.reset();
  conn1b.reset();
  service_.ClearLastConnection();
  EXPECT_FALSE(weak_conn1.expired());
  auto locked = weak_conn1.lock();
  ASSERT_NE(locked, nullptr);
  EXPECT_EQ(locked->peer_address(), saved_peer);

  // Close conn1 by dropping stub1 and waiting for weak_ptr to expire.
  locked.reset();
  stub1.reset();
  const absl::Time deadline =
      absl::Now() + absl::Seconds(10) * grpc_test_slowdown_factor();
  while (!weak_conn1.expired() && absl::Now() < deadline) {
    absl::SleepFor(absl::Milliseconds(10));
  }
  EXPECT_TRUE(weak_conn1.expired());
}

TEST_F(ServerConnectionShutdownTest,
       AsyncCompletionQueueHandlerGetsConnection) {
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  EchoTestService::AsyncService async_service;
  ServerBuilder builder;
  int selected_port = 0;
  builder.AddListeningPort("127.0.0.1:0", InsecureServerCredentials(),
                           &selected_port);
  builder.RegisterService(&async_service);
  auto cq = builder.AddCompletionQueue();
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);
  ASSERT_GT(selected_port, 0);

  std::shared_ptr<ServerConnection> observed_conn;
  std::thread cq_thread([&]() {
    ServerContext ctx;
    EchoRequest req;
    ServerAsyncResponseWriter<EchoResponse> responder(&ctx);
    async_service.RequestEcho(&ctx, &req, &responder, cq.get(), cq.get(),
                              reinterpret_cast<void*>(1));
    void* tag = nullptr;
    bool ok = false;
    ASSERT_TRUE(cq->Next(&tag, &ok));
    ASSERT_TRUE(ok);
    ASSERT_EQ(tag, reinterpret_cast<void*>(1));
    observed_conn = GetConnection(ctx);
    EchoResponse resp;
    resp.set_message(req.message());
    responder.Finish(resp, Status::OK, reinterpret_cast<void*>(2));
    ASSERT_TRUE(cq->Next(&tag, &ok));
    ASSERT_TRUE(ok);
    ASSERT_EQ(tag, reinterpret_cast<void*>(2));
  });

  ChannelArguments args;
  ApplyCommonChannelArguments(args);
  auto channel =
      grpc::CreateCustomChannel(absl::StrCat("127.0.0.1:", selected_port),
                                InsecureChannelCredentials(), args);
  auto stub = EchoTestService::NewStub(channel);
  ASSERT_TRUE(DoEcho(stub.get(), "async").ok());

  cq_thread.join();
  ASSERT_NE(observed_conn, nullptr);
  EXPECT_TRUE(
      absl::StartsWith(observed_conn->peer_address(), "ipv4:127.0.0.1:"))
      << "peer_address=" << observed_conn->peer_address();

  server->Shutdown();
  cq->Shutdown();
  void* tag = nullptr;
  bool ok = false;
  while (cq->Next(&tag, &ok)) {
  }
}

TEST_F(ServerConnectionShutdownTest, CallbackHandlerGetsConnection) {
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  ConnectionTrackingCallbackService callback_service;
  ServerBuilder builder;
  int selected_port = 0;
  builder.AddListeningPort("127.0.0.1:0", InsecureServerCredentials(),
                           &selected_port);
  builder.RegisterService(&callback_service);
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);
  ASSERT_GT(selected_port, 0);

  ChannelArguments args;
  ApplyCommonChannelArguments(args);
  auto channel =
      grpc::CreateCustomChannel(absl::StrCat("127.0.0.1:", selected_port),
                                InsecureChannelCredentials(), args);
  auto stub = EchoTestService::NewStub(channel);
  ASSERT_TRUE(DoEcho(stub.get(), "callback").ok());

  auto conn = callback_service.last_connection();
  ASSERT_NE(conn, nullptr);
  EXPECT_TRUE(absl::StartsWith(conn->peer_address(), "ipv4:127.0.0.1:"))
      << "peer_address=" << conn->peer_address();

  server->Shutdown();
}

TEST_F(ServerConnectionShutdownTest,
       InProcessChannelReturnsConnectionWithEmptyPeerAddress) {
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  StartServer();
  auto channel = server_->InProcessChannel(ChannelArguments());
  auto stub = EchoTestService::NewStub(channel);
  ASSERT_TRUE(DoEcho(stub.get(), "inproc").ok());
  auto conn = service_.last_connection();
  ASSERT_NE(conn, nullptr);
  EXPECT_EQ(conn->peer_address(), "");
}

TEST_F(ServerConnectionShutdownTest,
       ShutdownGracePeriodAllowsInFlightRpcToComplete) {
  SKIP_TEST_FOR_PH2_CLIENT(
      "PH2 client orphans transport and aborts in-flight streams on graceful "
      "GOAWAY");
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  StartServer();
  auto stub = MakeStub(/*use_local_subchannel_pool=*/true);

  ClientContext bidi_ctx;
  bidi_ctx.set_deadline(std::chrono::system_clock::now() +
                        std::chrono::seconds(20 * grpc_test_slowdown_factor()));
  auto stream = stub->BidiStream(&bidi_ctx);
  EchoRequest req;
  req.set_message("ping");
  ASSERT_TRUE(stream->Write(req));
  EchoResponse resp;
  ASSERT_TRUE(stream->Read(&resp));
  EXPECT_EQ(resp.message(), "ping");

  auto conn = service_.last_connection();
  ASSERT_NE(conn, nullptr);

  // Gracefully shut down with a generous grace period.
  conn->Shutdown("draining gracefully",
                 absl::Seconds(15) * grpc_test_slowdown_factor());

  // New RPCs on the same channel should open a new connection after GOAWAY.
  auto new_conn = WaitForNewConnection(stub.get(), conn);
  ASSERT_NE(new_conn, nullptr);
  EXPECT_NE(new_conn, conn);

  // Meanwhile, the in-flight bidi stream completes cleanly within the grace
  // period.
  req.set_message("final");
  ASSERT_TRUE(stream->Write(req));
  ASSERT_TRUE(stream->Read(&resp));
  EXPECT_EQ(resp.message(), "final");
  ASSERT_TRUE(stream->WritesDone());
  EXPECT_FALSE(stream->Read(&resp));
  EXPECT_TRUE(stream->Finish().ok());
}

TEST_F(ServerConnectionShutdownTest,
       ShutdownGracePeriodExpiredDisconnectsInFlightRpc) {
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  StartServer();
  auto stub = MakeStub(/*use_local_subchannel_pool=*/true);

  ClientContext bidi_ctx;
  bidi_ctx.set_deadline(std::chrono::system_clock::now() +
                        std::chrono::seconds(20 * grpc_test_slowdown_factor()));
  auto stream = stub->BidiStream(&bidi_ctx);
  EchoRequest req;
  req.set_message("ping");
  ASSERT_TRUE(stream->Write(req));
  EchoResponse resp;
  ASSERT_TRUE(stream->Read(&resp));

  auto conn = service_.last_connection();
  ASSERT_NE(conn, nullptr);

  conn->Shutdown("grace expired",
                 absl::Milliseconds(200) * grpc_test_slowdown_factor());

  // In-flight RPC does not finish; it must be terminated once the grace period
  // expires.
  EXPECT_FALSE(stream->Read(&resp));
  Status finish_status = stream->Finish();
  EXPECT_EQ(finish_status.error_code(), StatusCode::UNAVAILABLE)
      << finish_status.error_message();

  // Subsequent RPCs succeed on a new connection.
  auto new_conn = WaitForNewConnection(stub.get(), conn);
  ASSERT_NE(new_conn, nullptr);
  EXPECT_NE(new_conn, conn);
}

TEST_F(ServerConnectionShutdownTest,
       ShutdownZeroAndNegativeGracePeriodDisconnectsImmediately) {
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  StartServer();
  for (absl::Duration grace : {absl::ZeroDuration(), absl::Seconds(-5)}) {
    auto stub = MakeStub(/*use_local_subchannel_pool=*/true);
    ClientContext bidi_ctx;
    bidi_ctx.set_deadline(
        std::chrono::system_clock::now() +
        std::chrono::seconds(20 * grpc_test_slowdown_factor()));
    auto stream = stub->BidiStream(&bidi_ctx);
    EchoRequest req;
    req.set_message("ping");
    ASSERT_TRUE(stream->Write(req));
    EchoResponse resp;
    ASSERT_TRUE(stream->Read(&resp));

    auto conn = service_.last_connection();
    ASSERT_NE(conn, nullptr);
    conn->Shutdown("immediate", grace);

    EXPECT_FALSE(stream->Read(&resp));
    Status finish_status = stream->Finish();
    EXPECT_EQ(finish_status.error_code(), StatusCode::UNAVAILABLE)
        << "grace=" << grace << " msg=" << finish_status.error_message();
  }
}

TEST_F(ServerConnectionShutdownTest,
       ShutdownInfiniteGracePeriodAllowsInFlightAndGlobalShutdownOverrides) {
  SKIP_TEST_FOR_PH2_CLIENT(
      "PH2 client orphans transport and aborts in-flight streams on graceful "
      "GOAWAY");
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  StartServer();
  auto stub = MakeStub(/*use_local_subchannel_pool=*/true);

  ClientContext bidi_ctx;
  bidi_ctx.set_deadline(std::chrono::system_clock::now() +
                        std::chrono::seconds(20 * grpc_test_slowdown_factor()));
  auto stream = stub->BidiStream(&bidi_ctx);
  EchoRequest req;
  req.set_message("ping");
  ASSERT_TRUE(stream->Write(req));
  EchoResponse resp;
  ASSERT_TRUE(stream->Read(&resp));

  auto conn = service_.last_connection();
  ASSERT_NE(conn, nullptr);

  conn->Shutdown("infinite drain", absl::InfiniteDuration());

  // GOAWAY causes subsequent RPCs to open a new connection.
  auto new_conn = WaitForNewConnection(stub.get(), conn);
  ASSERT_NE(new_conn, nullptr);
  EXPECT_NE(new_conn, conn);

  // Original stream stays open past a short wait.
  absl::SleepFor(absl::Milliseconds(100));
  req.set_message("still_open");
  ASSERT_TRUE(stream->Write(req));
  ASSERT_TRUE(stream->Read(&resp));
  EXPECT_EQ(resp.message(), "still_open");

  // Global server shutdown still takes precedence and terminates the stream.
  server_->Shutdown(std::chrono::system_clock::now());
  EXPECT_FALSE(stream->Read(&resp));
  EXPECT_FALSE(stream->Finish().ok());
  server_.reset();
}

TEST_F(ServerConnectionShutdownTest,
       OutOfOrderGracePeriodsDisconnectShorterFirst) {
  SKIP_TEST_FOR_PH2_CLIENT(
      "PH2 client orphans transport and aborts in-flight streams on graceful "
      "GOAWAY");
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  StartServer();
  auto stub_a = MakeStub(/*use_local_subchannel_pool=*/true);
  auto stub_b = MakeStub(/*use_local_subchannel_pool=*/true);

  ClientContext ctx_a;
  ctx_a.set_deadline(std::chrono::system_clock::now() +
                     std::chrono::seconds(20 * grpc_test_slowdown_factor()));
  auto stream_a = stub_a->BidiStream(&ctx_a);
  EchoRequest req;
  req.set_message("a1");
  ASSERT_TRUE(stream_a->Write(req));
  EchoResponse resp;
  ASSERT_TRUE(stream_a->Read(&resp));
  auto conn_a = service_.last_connection();
  ASSERT_NE(conn_a, nullptr);

  ClientContext ctx_b;
  ctx_b.set_deadline(std::chrono::system_clock::now() +
                     std::chrono::seconds(20 * grpc_test_slowdown_factor()));
  auto stream_b = stub_b->BidiStream(&ctx_b);
  req.set_message("b1");
  ASSERT_TRUE(stream_b->Write(req));
  ASSERT_TRUE(stream_b->Read(&resp));
  auto conn_b = service_.last_connection();
  ASSERT_NE(conn_b, nullptr);
  ASSERT_NE(conn_a, conn_b);

  // Shut down conn_a with a long grace period first, then conn_b with a short
  // grace period.
  conn_a->Shutdown("long drain", absl::Hours(1));
  conn_b->Shutdown("short drain",
                   absl::Milliseconds(200) * grpc_test_slowdown_factor());

  // conn_b must disconnect promptly once its 200ms grace period expires.
  EXPECT_FALSE(stream_b->Read(&resp));
  Status status_b = stream_b->Finish();
  EXPECT_EQ(status_b.error_code(), StatusCode::UNAVAILABLE)
      << status_b.error_message();

  // conn_a must still be alive and able to finish cleanly.
  req.set_message("a2");
  ASSERT_TRUE(stream_a->Write(req));
  ASSERT_TRUE(stream_a->Read(&resp));
  EXPECT_EQ(resp.message(), "a2");
  ASSERT_TRUE(stream_a->WritesDone());
  EXPECT_FALSE(stream_a->Read(&resp));
  EXPECT_TRUE(stream_a->Finish().ok());
}

TEST_F(ServerConnectionShutdownTest,
       RepeatedShutdownAndSharedPtrOutlivesServer) {
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  // Declared before `server` so it is destroyed after `~Server()`.
  std::shared_ptr<ServerConnection> retained_conn;
  ConnectionTrackingService service;
  ServerBuilder builder;
  int selected_port = 0;
  builder.AddListeningPort("127.0.0.1:0", InsecureServerCredentials(),
                           &selected_port);
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);
  ASSERT_GT(selected_port, 0);

  ChannelArguments args;
  ApplyCommonChannelArguments(args);
  auto channel =
      grpc::CreateCustomChannel(absl::StrCat("127.0.0.1:", selected_port),
                                InsecureChannelCredentials(), args);
  auto stub = EchoTestService::NewStub(channel);
  ASSERT_TRUE(DoEcho(stub.get(), "retain").ok());

  retained_conn = service.last_connection();
  ASSERT_NE(retained_conn, nullptr);
  std::string saved_peer(retained_conn->peer_address());
  EXPECT_FALSE(saved_peer.empty());

  // Repeated Shutdown() calls are idempotent.
  retained_conn->Shutdown("first", absl::Seconds(10));
  retained_conn->Shutdown("second", absl::ZeroDuration());

  service.ClearLastConnection();
  server->Shutdown(std::chrono::system_clock::now());
  server.reset();

  // Calling Shutdown() and peer_address() after server destruction is safe.
  EXPECT_EQ(retained_conn->peer_address(), saved_peer);
  retained_conn->Shutdown("after destroy", absl::ZeroDuration());
}

TEST_F(ServerConnectionShutdownTest, ConcurrentShutdownAndRpcStress) {
  if (!grpc_core::IsServerConnectionManagementEnabled()) {
    GTEST_SKIP() << "Test requires server_connection_management enabled";
  }
  StartServer();
  std::atomic<int> echo_count{0};
  service_.SetOnEcho([&echo_count](std::shared_ptr<ServerConnection> conn) {
    ASSERT_NE(conn, nullptr);
    EXPECT_FALSE(conn->peer_address().empty());
    if (echo_count.fetch_add(1, std::memory_order_relaxed) % 5 == 0) {
      conn->Shutdown("stress", absl::Milliseconds(10));
    }
  });

  static constexpr int kNumThreads = 4;
  static constexpr int kRpcsPerThread = 25;
  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([this, t]() {
      auto stub = MakeStub(/*use_local_subchannel_pool=*/true);
      for (int i = 0; i < kRpcsPerThread; ++i) {
        // RPCs may succeed or fail with UNAVAILABLE if the connection closed
        // concurrently; either is valid under concurrent shutdown stress.
        (void)DoEcho(stub.get(), absl::StrCat("t", t, "_", i));
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_GT(echo_count.load(std::memory_order_relaxed), 0);
}

}  // namespace
}  // namespace testing
}  // namespace grpc

int main(int argc, char** argv) {
  grpc_core::ForceEnableExperiment("server_connection_management", true);
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

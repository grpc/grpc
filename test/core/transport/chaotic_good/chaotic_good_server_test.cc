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

#include "src/core/ext/transport/chaotic_good/server/chaotic_good_server.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/status.h>
#include <grpcpp/server.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "src/core/credentials/call/call_credentials.h"
#include "src/core/credentials/transport/fake/fake_credentials.h"
#include "src/core/credentials/transport/security_connector.h"
#include "src/core/ext/transport/chaotic_good/chaotic_good.h"
#include "src/core/ext/transport/chaotic_good/client/chaotic_good_connector.h"
#include "src/core/ext/transport/chaotic_good_legacy/server/chaotic_good_server.h"
#include "src/core/lib/address_utils/parse_address.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/server/server.h"
#include "src/core/transport/endpoint_transport.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/notification.h"
#include "src/core/util/time.h"
#include "src/core/util/uri.h"
#include "test/core/event_engine/event_engine_test_utils.h"
#include "test/core/test_util/build.h"
#include "test/core/test_util/port.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace chaotic_good {
namespace testing {

enum class CredentialsType {
  kInsecure,
  kFake,
};

class ChaoticGoodServerTest : public ::testing::TestWithParam<CredentialsType> {
 public:
  ChaoticGoodServerTest() {
    StartServer();
    ConstructConnector();
  }

  ~ChaoticGoodServerTest() override {
    {
      ExecCtx exec_ctx;
      if (connecting_successful_) {
        connecting_result_.transport->Orphan();
      }
      if (connector_ != nullptr) connector_->Shutdown(absl::CancelledError());
      connector_.reset();
    }
    args_.channel_args = ChannelArgs();
    auto* shutdown_cq = grpc_completion_queue_create_for_pluck(nullptr);
    grpc_server_shutdown_and_notify(server_, shutdown_cq, nullptr);
    auto ev = grpc_completion_queue_pluck(
        shutdown_cq, nullptr, grpc_timeout_milliseconds_to_deadline(15000),
        nullptr);
    if (ev.type == GRPC_QUEUE_TIMEOUT) {
      AsanAssertNoLeaks();
    }
    GRPC_CHECK_EQ(ev.type, GRPC_OP_COMPLETE);
    GRPC_CHECK_EQ(ev.tag, nullptr);
    grpc_completion_queue_destroy(shutdown_cq);
    grpc_server_destroy(server_);
  }

  void StartServer() {
    port_ = grpc_pick_unused_port_or_die();
    addr_ = absl::StrCat("[::1]:", port_);
    server_ =
        grpc_server_create(ChannelArgs()
                               .Set(GRPC_ARG_PREFERRED_TRANSPORT_PROTOCOLS,
                                    WireFormatPreferences())
                               .ToC()
                               .get(),
                           nullptr);
    grpc_server_credentials* creds;
    switch (GetParam()) {
      case CredentialsType::kInsecure:
        creds = grpc_insecure_server_credentials_create();
        break;
      case CredentialsType::kFake:
        creds = grpc_fake_transport_security_server_credentials_create();
        break;
    }
    grpc_server_add_http2_port(server_, addr_.c_str(), creds);
    grpc_server_credentials_release(creds);
    grpc_server_start(server_);
  }

  void ConstructConnector() {
    auto uri = URI::Parse("ipv6:" + addr_);
    GRPC_CHECK_OK(uri);
    GRPC_CHECK(grpc_parse_uri(*uri, &resolved_addr_));
    args_.address = &resolved_addr_;
    args_.deadline = Timestamp::Now() + Duration::Seconds(15);
    args_.channel_args = channel_args();
    grpc_channel_credentials* channel_creds = nullptr;
    switch (GetParam()) {
      case CredentialsType::kInsecure:
        channel_creds = grpc_insecure_credentials_create();
        break;
      case CredentialsType::kFake:
        channel_creds = grpc_fake_transport_security_credentials_create();
        break;
    }
    LOG(ERROR) << "addr: " << uri->ToString();
    args_.channel_args =
        args_.channel_args.SetObject<grpc_channel_security_connector>(
            channel_creds->create_security_connector(
                nullptr, uri->ToString().c_str(), &args_.channel_args));
    grpc_channel_credentials_release(channel_creds);
    connector_ = MakeRefCounted<ChaoticGoodConnector>();
  }

 protected:
  static void OnConnectingFinished(void* arg, grpc_error_handle error) {
    LOG(ERROR) << "OnConnectingFinished: " << arg << " " << error.ToString();
    ChaoticGoodServerTest* test = static_cast<ChaoticGoodServerTest*>(arg);
    test->connecting_successful_ = error.ok();
    test->connect_finished_.Notify();
  }

  ChannelArgs channel_args() {
    return CoreConfiguration::Get()
        .channel_args_preconditioning()
        .PreconditionChannelArgs(nullptr);
  }

  grpc_server* server_;
  ChaoticGoodConnector::Args args_;
  ChaoticGoodConnector::Result connecting_result_;
  bool connecting_successful_ = false;
  grpc_closure on_connecting_finished_;
  Notification connect_finished_;
  int port_;
  std::string addr_;
  grpc_resolved_address resolved_addr_;
  RefCountedPtr<ChaoticGoodConnector> connector_;
};

TEST_P(ChaoticGoodServerTest, Connect) {
  if (!IsChaoticGoodFramingLayerEnabled()) {
    GTEST_SKIP() << "Chaotic Good framing layer is not enabled";
  }
  GRPC_CLOSURE_INIT(&on_connecting_finished_, OnConnectingFinished, this,
                    grpc_schedule_on_exec_ctx);
  connector_->Connect(args_, &connecting_result_, &on_connecting_finished_);
  connect_finished_.WaitForNotification();
  absl::SleepFor(absl::Seconds(1));
  EXPECT_TRUE(connecting_successful_);
}

TEST_P(ChaoticGoodServerTest, ConnectAndShutdown) {
  if (!IsChaoticGoodFramingLayerEnabled()) {
    GTEST_SKIP() << "Chaotic Good framing layer is not enabled";
  }
  Notification connect_finished;
  GRPC_CLOSURE_INIT(&on_connecting_finished_, OnConnectingFinished, this,
                    grpc_schedule_on_exec_ctx);
  {
    ExecCtx exec_ctx;
    connector_->Connect(args_, &connecting_result_, &on_connecting_finished_);
    connector_->Shutdown(absl::InternalError("shutdown"));
  }
  connect_finished_.WaitForNotification();
}

INSTANTIATE_TEST_SUITE_P(ChaoticGoodServerTest, ChaoticGoodServerTest,
                         ::testing::Values(CredentialsType::kInsecure,
                                           CredentialsType::kFake));

class DeferringEventEngine final
    : public grpc_event_engine::experimental::EventEngine {
 public:
  explicit DeferringEventEngine(
      std::shared_ptr<EventEngine> wrapped =
          grpc_event_engine::experimental::GetDefaultEventEngine())
      : wrapped_(std::move(wrapped)) {}

  void Run(Closure* closure) override {
    std::lock_guard<std::mutex> lock(mu_);
    pending_.emplace_back([closure]() { closure->Run(); });
  }

  void Run(absl::AnyInvocable<void()> closure) override {
    std::lock_guard<std::mutex> lock(mu_);
    pending_.push_back(std::move(closure));
  }

  bool RunOne() {
    absl::AnyInvocable<void()> fn;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (pending_.empty()) return false;
      fn = std::move(pending_.front());
      pending_.erase(pending_.begin());
    }
    fn();
    return true;
  }

  void Drain() {
    while (RunOne()) {
    }
  }

  size_t CancelCount() const {
    return cancel_count_.load(std::memory_order_acquire);
  }

  void ResetCancelCount() { cancel_count_.store(0, std::memory_order_release); }

  class FakeListener final : public Listener {
   public:
    FakeListener(DeferringEventEngine* ee, Listener::AcceptCallback on_accept,
                 absl::AnyInvocable<void(absl::Status)> on_shutdown)
        : ee_(ee),
          on_accept_(std::move(on_accept)),
          on_shutdown_(std::move(on_shutdown)) {
      std::lock_guard<std::mutex> lock(ee_->mu_);
      ee_->active_listener_ = this;
    }

    ~FakeListener() override {
      std::lock_guard<std::mutex> lock(ee_->mu_);
      if (ee_->active_listener_ == this) ee_->active_listener_ = nullptr;
    }

    absl::StatusOr<int> Bind(const ResolvedAddress&) override { return 12345; }
    absl::Status Start() override { return absl::OkStatus(); }

    void Accept(std::unique_ptr<Endpoint> ep) {
      on_accept_(std::move(ep),
                 grpc_event_engine::experimental::MemoryAllocator());
    }

   private:
    DeferringEventEngine* ee_;
    Listener::AcceptCallback on_accept_;
    absl::AnyInvocable<void(absl::Status)> on_shutdown_;
  };

  size_t PendingCount() {
    std::lock_guard<std::mutex> lock(mu_);
    return pending_.size();
  }

  void TriggerAccept(std::unique_ptr<Endpoint> ep) {
    FakeListener* listener = nullptr;
    {
      std::lock_guard<std::mutex> lock(mu_);
      listener = active_listener_;
    }
    ASSERT_NE(listener, nullptr);
    listener->Accept(std::move(ep));
  }

  absl::StatusOr<std::unique_ptr<Listener>> CreateListener(
      Listener::AcceptCallback on_accept,
      absl::AnyInvocable<void(absl::Status)> on_shutdown,
      const grpc_event_engine::experimental::EndpointConfig&,
      std::unique_ptr<grpc_event_engine::experimental::MemoryAllocatorFactory>)
      override {
    return std::make_unique<FakeListener>(this, std::move(on_accept),
                                          std::move(on_shutdown));
  }
  ConnectionHandle Connect(
      OnConnectCallback on_connect, const ResolvedAddress& addr,
      const grpc_event_engine::experimental::EndpointConfig& args,
      grpc_event_engine::experimental::MemoryAllocator memory_allocator,
      Duration timeout) override {
    return wrapped_->Connect(std::move(on_connect), addr, args,
                             std::move(memory_allocator), timeout);
  }
  bool CancelConnect(ConnectionHandle handle) override {
    return wrapped_->CancelConnect(handle);
  }
  bool IsWorkerThread() override { return wrapped_->IsWorkerThread(); }
  absl::StatusOr<std::unique_ptr<DNSResolver>> GetDNSResolver(
      const DNSResolver::ResolverOptions& options) override {
    return wrapped_->GetDNSResolver(options);
  }
  TaskHandle RunAfter(Duration when, Closure* closure) override {
    return wrapped_->RunAfter(when, closure);
  }
  TaskHandle RunAfter(Duration when,
                      absl::AnyInvocable<void()> closure) override {
    return wrapped_->RunAfter(when, std::move(closure));
  }
  bool Cancel(TaskHandle handle) override {
    cancel_count_.fetch_add(1, std::memory_order_acq_rel);
    return wrapped_->Cancel(handle);
  }

 private:
  std::shared_ptr<EventEngine> wrapped_;
  std::mutex mu_;
  std::vector<absl::AnyInvocable<void()>> pending_;
  FakeListener* active_listener_ = nullptr;
  std::atomic<size_t> cancel_count_{0};
};

class TrackingEndpoint final
    : public grpc_event_engine::experimental::EventEngine::Endpoint {
 public:
  struct Stats {
    std::atomic<int> read_calls{0};
    std::atomic<int> write_calls{0};
    std::atomic<bool> destroyed{false};
  };

  explicit TrackingEndpoint(std::shared_ptr<Stats> stats)
      : stats_(std::move(stats)),
        addr_(grpc_event_engine::experimental::URIToResolvedAddress(
                  "ipv4:127.0.0.1:12345")
                  .value()) {}

  ~TrackingEndpoint() override {
    stats_->destroyed.store(true, std::memory_order_release);
  }

  bool Read(absl::AnyInvocable<void(absl::Status)>,
            grpc_event_engine::experimental::SliceBuffer*, ReadArgs) override {
    stats_->read_calls.fetch_add(1, std::memory_order_acq_rel);
    return false;
  }

  bool Write(absl::AnyInvocable<void(absl::Status)>,
             grpc_event_engine::experimental::SliceBuffer*,
             WriteArgs) override {
    stats_->write_calls.fetch_add(1, std::memory_order_acq_rel);
    return false;
  }

  const grpc_event_engine::experimental::EventEngine::ResolvedAddress&
  GetPeerAddress() const override {
    return addr_;
  }

  const grpc_event_engine::experimental::EventEngine::ResolvedAddress&
  GetLocalAddress() const override {
    return addr_;
  }

  std::shared_ptr<TelemetryInfo> GetTelemetryInfo() const override {
    return nullptr;
  }

 private:
  std::shared_ptr<Stats> stats_;
  grpc_event_engine::experimental::EventEngine::ResolvedAddress addr_;
};

TEST(ChaoticGoodActiveConnectionTest,
     OrphanBeforeHandshakeDoneDoesNotStartActivity) {
  // Verifies that in both v2 and legacy ChaoticGoodServerListener, when
  // ActiveConnection::Orphan() runs before HandshakingState::OnHandshakeDone()
  // executes, OnHandshakeDone() closes the endpoint and returns without
  // starting the settings activity or issuing any endpoint reads/writes.
  auto ee = std::make_shared<DeferringEventEngine>();
  ChannelArgs args =
      CoreConfiguration::Get()
          .channel_args_preconditioning()
          .PreconditionChannelArgs(nullptr)
          .Set(GRPC_ARG_ENABLE_CHANNELZ, true)
          .SetObject<grpc_event_engine::experimental::EventEngine>(ee);
  auto addr =
      grpc_event_engine::experimental::URIToResolvedAddress("ipv4:127.0.0.1:0")
          .value();

  // V2 ChaoticGoodServerListener::ActiveConnection.
  {
    ee->ResetCancelCount();
    auto server = MakeOrphanable<Server>(args);
    auto listener =
        MakeOrphanable<ChaoticGoodServerListener>(server.get(), args);
    ASSERT_TRUE(listener->Bind(addr).ok());
    auto stats = std::make_shared<TrackingEndpoint::Stats>();
    ee->TriggerAccept(std::make_unique<TrackingEndpoint>(stats));
    // Advance handshakers until HandshakeManager cancels its deadline timer
    // and enqueues HandshakingState::OnHandshakeDone(OkStatus) on `ee`.
    while (ee->CancelCount() == 0) {
      ASSERT_TRUE(ee->RunOne());
    }
    EXPECT_EQ(ee->PendingCount(), 1u);
    EXPECT_FALSE(stats->destroyed.load(std::memory_order_acquire));
    {
      ExecCtx exec_ctx;
      // Orphan listener -> ActiveConnection::Orphan() before
      // DeferringEventEngine runs OnHandshakeDone().
      listener.reset();
    }
    EXPECT_FALSE(stats->destroyed.load(std::memory_order_acquire));
    ASSERT_TRUE(ee->RunOne());
    EXPECT_EQ(ee->PendingCount(), 0u);
    EXPECT_EQ(stats->read_calls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(stats->write_calls.load(std::memory_order_acquire), 0);
    EXPECT_TRUE(stats->destroyed.load(std::memory_order_acquire));
    {
      ExecCtx exec_ctx;
      server.reset();
    }
    ee->Drain();
  }

  // Legacy chaotic_good_legacy::ChaoticGoodServerListener::ActiveConnection.
  {
    ee->ResetCancelCount();
    auto server = MakeOrphanable<Server>(args);
    auto listener =
        MakeOrphanable<chaotic_good_legacy::ChaoticGoodServerListener>(
            server.get(), args);
    ASSERT_TRUE(listener->Bind(addr).ok());
    auto stats = std::make_shared<TrackingEndpoint::Stats>();
    ee->TriggerAccept(std::make_unique<TrackingEndpoint>(stats));
    // Advance handshakers until HandshakeManager cancels its deadline timer
    // and enqueues HandshakingState::OnHandshakeDone(OkStatus) on `ee`.
    while (ee->CancelCount() == 0) {
      ASSERT_TRUE(ee->RunOne());
    }
    EXPECT_EQ(ee->PendingCount(), 1u);
    EXPECT_FALSE(stats->destroyed.load(std::memory_order_acquire));
    {
      ExecCtx exec_ctx;
      // Orphan listener -> ActiveConnection::Orphan() before
      // DeferringEventEngine runs OnHandshakeDone().
      listener.reset();
    }
    EXPECT_FALSE(stats->destroyed.load(std::memory_order_acquire));
    ASSERT_TRUE(ee->RunOne());
    EXPECT_EQ(ee->PendingCount(), 0u);
    EXPECT_EQ(stats->read_calls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(stats->write_calls.load(std::memory_order_acquire), 0);
    EXPECT_TRUE(stats->destroyed.load(std::memory_order_acquire));
    {
      ExecCtx exec_ctx;
      server.reset();
    }
    ee->Drain();
  }
}

}  // namespace testing
}  // namespace chaotic_good
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);

  // Register a comparator for the Fake credentials.
  grpc_core::CoreConfiguration::RegisterEphemeralBuilder(
      [&](grpc_core::CoreConfiguration::Builder* builder) {
        builder->auth_context_comparator_registry()->RegisterComparator(
            std::string("Fake"),
            std::make_unique<absl::AnyInvocable<bool(
                const grpc_auth_context*, const grpc_auth_context*)>>(
                [&](const grpc_auth_context* one,
                    const grpc_auth_context* two) -> bool {
                  LOG(ERROR) << "compare";
                  return true;
                }));
      });

  // Must call to create default EventEngine.
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

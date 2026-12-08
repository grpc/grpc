//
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
//

#include "src/core/xds/grpc/xds_transport_grpc.h"

#include <grpc/channel_factory.h>
#include <grpc/grpc.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/core/client_channel/channel_factory.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/context.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/surface/call.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/util/down_cast.h"
#include "src/core/util/json/json_reader.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/validation_errors.h"
#include "src/core/xds/grpc/certificate_provider_store.h"
#include "src/core/xds/grpc/xds_server_grpc.h"
#include "src/core/xds/grpc/xds_transport_factory_grpc.h"
#include "test/core/test_util/fake_stats_plugin.h"
#include "test/core/test_util/port.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"

namespace grpc_core {
namespace testing {
namespace {

class FakeStreamingCallEventHandler
    : public XdsTransport::StreamingCall::EventHandler {
 public:
  explicit FakeStreamingCallEventHandler(
      absl::Notification* on_status_received = nullptr,
      absl::Status* status = nullptr)
      : on_status_received_(on_status_received), status_(status) {}

  void OnRequestSent(bool /*ok*/) override {}
  void OnRecvMessage(absl::string_view /*payload*/) override {}
  void OnStatusReceived(absl::Status status) override {
    if (status_ != nullptr) *status_ = std::move(status);
    if (on_status_received_ != nullptr) {
      on_status_received_->Notify();
    }
  }

 private:
  absl::Notification* on_status_received_;
  absl::Status* status_;
};

// Records the census_context that client call tracers see when they are
// created for calls to kTracedMethod.  Tracing systems (e.g., OpenTelemetry)
// use it as the parent of the call's span.
class ParentCensusContextRecordingStatsPlugin : public FakeStatsPlugin {
 public:
  static constexpr absl::string_view kTracedMethod = "/test.Service/Traced";

  ClientCallTracerInterface* GetClientCallTracer(
      const Slice& path, bool /*registered_method*/,
      std::shared_ptr<StatsPlugin::ScopeConfig> /*scope_config*/) override {
    if (path.as_string_view() == kTracedMethod) {
      parent_census_context_ =
          GetContext<Arena>()->GetContext<census_context>();
      saw_call_ = true;
    }
    return nullptr;
  }

  bool saw_call() const { return saw_call_; }
  census_context* parent_census_context() const {
    return parent_census_context_;
  }

 private:
  // Calls are created synchronously by CreateStreamingCall() on the test
  // thread, so no synchronization is needed.
  bool saw_call_ = false;
  census_context* parent_census_context_ = nullptr;
};

class GrpcXdsTransportTest : public ::testing::Test {
 protected:
  void SetUp() override {
    server_uri_ = absl::StrCat("localhost:", grpc_pick_unused_port_or_die());
    auto json = JsonParse(
        "{\"channel_creds\": [{\"type\": \"insecure\"}], "
        "\"call_creds\": [{\"type\": \"jwt_token_file\", "
        "\"config\": {\"jwt_token_file\": \"/path/to/file\"}}]}");
    ASSERT_TRUE(json.ok()) << json.status().ToString();
    ValidationErrors errors;
    channel_creds_config_ =
        ParseXdsBootstrapChannelCreds(*json, JsonArgs(), &errors);
    ASSERT_TRUE(errors.ok());
    ASSERT_NE(channel_creds_config_, nullptr);
    call_creds_configs_ =
        ParseXdsBootstrapCallCreds(*json, JsonArgs(), &errors);
    ASSERT_TRUE(errors.ok());
    ASSERT_GT(call_creds_configs_.size(), 0);
    auto store = MakeRefCounted<CertificateProviderStore>(
        CertificateProviderStore::PluginDefinitionMap{});
    factory_ = MakeRefCounted<GrpcXdsTransportFactory>(ChannelArgs(),
                                                       std::move(store));
  }

  // Returns a target with insecure channel creds and no call creds.
  std::shared_ptr<const GrpcXdsServerTarget> MakeTarget(
      std::string server_uri) const {
    return std::make_shared<GrpcXdsServerTarget>(
        std::move(server_uri), channel_creds_config_,
        /*call_creds_configs=*/
        std::vector<RefCountedPtr<const CallCredsConfig>>{},
        /*initial_metadata=*/std::vector<std::pair<std::string, std::string>>{},
        Duration::Seconds(10));
  }

  std::string server_uri_;
  RefCountedPtr<const ChannelCredsConfig> channel_creds_config_;
  std::vector<RefCountedPtr<const CallCredsConfig>> call_creds_configs_;
  RefCountedPtr<GrpcXdsTransportFactory> factory_;
};

TEST_F(GrpcXdsTransportTest, IdenticalTargetsShareTransport) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target(server_uri_, channel_creds_config_,
                             /*call_creds_configs=*/{},
                             /*initial_metadata=*/{{"key1", "val1"}},
                             Duration::Seconds(10));
  absl::Status status1;
  auto transport1 = factory_->GetTransport(target, &status1);
  ASSERT_TRUE(status1.ok()) << status1.ToString();
  absl::Status status2;
  auto transport2 = factory_->GetTransport(target, &status2);
  ASSERT_TRUE(status2.ok()) << status2.ToString();
  EXPECT_EQ(transport1, transport2);
}

TEST_F(GrpcXdsTransportTest, DifferingCallCredsSharesChannel) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target1(server_uri_, channel_creds_config_,
                              /*call_creds_configs=*/{},
                              /*initial_metadata=*/{}, Duration::Seconds(10));
  GrpcXdsServerTarget target2(server_uri_, channel_creds_config_,
                              /*call_creds_configs=*/call_creds_configs_,
                              /*initial_metadata=*/{}, Duration::Seconds(10));
  EXPECT_NE(target1.Key(), target2.Key());
  absl::Status status1;
  auto transport1 = factory_->GetTransport(target1, &status1);
  ASSERT_TRUE(status1.ok()) << status1.ToString();
  absl::Status status2;
  auto transport2 = factory_->GetTransport(target2, &status2);
  ASSERT_TRUE(status2.ok()) << status2.ToString();
  EXPECT_NE(transport1, transport2);
  auto* grpc_transport1 = DownCast<GrpcXdsTransport*>(transport1.get());
  auto* grpc_transport2 = DownCast<GrpcXdsTransport*>(transport2.get());
  EXPECT_EQ(grpc_transport1->channel(), grpc_transport2->channel());
}

TEST_F(GrpcXdsTransportTest, DifferingMetadataSharesChannel) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target1(server_uri_, channel_creds_config_,
                              /*call_creds_configs=*/{},
                              /*initial_metadata=*/{{"key1", "val1"}},
                              Duration::Seconds(10));
  GrpcXdsServerTarget target2(server_uri_, channel_creds_config_,
                              /*call_creds_configs=*/{},
                              /*initial_metadata=*/{{"key2", "val2"}},
                              Duration::Seconds(10));
  EXPECT_NE(target1.Key(), target2.Key());
  absl::Status status1;
  auto transport1 = factory_->GetTransport(target1, &status1);
  ASSERT_TRUE(status1.ok()) << status1.ToString();
  absl::Status status2;
  auto transport2 = factory_->GetTransport(target2, &status2);
  ASSERT_TRUE(status2.ok()) << status2.ToString();
  EXPECT_NE(transport1, transport2);
  auto* grpc_transport1 = DownCast<GrpcXdsTransport*>(transport1.get());
  auto* grpc_transport2 = DownCast<GrpcXdsTransport*>(transport2.get());
  EXPECT_EQ(grpc_transport1->channel(), grpc_transport2->channel());
}

TEST_F(GrpcXdsTransportTest, DifferingTimeoutSharesChannel) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target1(server_uri_, channel_creds_config_,
                              /*call_creds_configs=*/{},
                              /*initial_metadata=*/{{"key1", "val1"}},
                              Duration::Seconds(10));
  GrpcXdsServerTarget target2(server_uri_, channel_creds_config_,
                              /*call_creds_configs=*/{},
                              /*initial_metadata=*/{{"key1", "val1"}},
                              Duration::Seconds(20));
  EXPECT_NE(target1.Key(), target2.Key());
  absl::Status status1;
  auto transport1 = factory_->GetTransport(target1, &status1);
  ASSERT_TRUE(status1.ok()) << status1.ToString();
  absl::Status status2;
  auto transport2 = factory_->GetTransport(target2, &status2);
  ASSERT_TRUE(status2.ok()) << status2.ToString();
  EXPECT_NE(transport1, transport2);
  auto* grpc_transport1 = DownCast<GrpcXdsTransport*>(transport1.get());
  auto* grpc_transport2 = DownCast<GrpcXdsTransport*>(transport2.get());
  EXPECT_EQ(grpc_transport1->channel(), grpc_transport2->channel());
}

TEST_F(GrpcXdsTransportTest, DifferingServerUriDoesNotShareChannel) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target1(server_uri_, channel_creds_config_,
                              /*call_creds_configs=*/{},
                              /*initial_metadata=*/{{"key1", "val1"}},
                              Duration::Seconds(10));
  GrpcXdsServerTarget target2(
      absl::StrCat("localhost:", grpc_pick_unused_port_or_die()),
      channel_creds_config_, /*call_creds_configs=*/{},
      /*initial_metadata=*/{{"key1", "val1"}}, Duration::Seconds(10));
  EXPECT_NE(target1.Key(), target2.Key());
  absl::Status status1;
  auto transport1 = factory_->GetTransport(target1, &status1);
  ASSERT_TRUE(status1.ok()) << status1.ToString();
  absl::Status status2;
  auto transport2 = factory_->GetTransport(target2, &status2);
  ASSERT_TRUE(status2.ok()) << status2.ToString();
  EXPECT_NE(transport1, transport2);
  auto* grpc_transport1 = DownCast<GrpcXdsTransport*>(transport1.get());
  auto* grpc_transport2 = DownCast<GrpcXdsTransport*>(transport2.get());
  EXPECT_NE(grpc_transport1->channel(), grpc_transport2->channel());
}

TEST_F(GrpcXdsTransportTest, StreamingCallOrphan) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target(server_uri_, channel_creds_config_,
                             /*call_creds_configs=*/{},
                             /*initial_metadata=*/{}, Duration::Seconds(10));
  absl::Status status;
  auto transport = factory_->GetTransport(target, &status);
  ASSERT_TRUE(status.ok()) << status.ToString();
  absl::Notification on_status_received;
  absl::Status call_status;
  auto call = transport->CreateStreamingCall(
      "/test.Service/TestMethod",
      std::make_unique<FakeStreamingCallEventHandler>(&on_status_received,
                                                      &call_status),
      XdsTransport::CallOptions().set_wait_for_ready(true));
  ASSERT_NE(call, nullptr);
  exec_ctx.Flush();
  on_status_received.WaitForNotification();
  // Nothing is listening on server_uri_, but with wait-for-ready enabled,
  // the call stays queued until the deadline instead of failing when the
  // connection attempt fails.
  EXPECT_EQ(call_status.code(), absl::StatusCode::kDeadlineExceeded)
      << call_status;
  // Orphan the call after status is received. This invokes Orphan(), which
  // cleans up the call and releases the initial reference.
  call.reset();
}

TEST_F(GrpcXdsTransportTest, StreamingCallWithoutWaitForReadyFails) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target(server_uri_, channel_creds_config_,
                             /*call_creds_configs=*/{},
                             /*initial_metadata=*/{}, Duration::Seconds(10));
  absl::Status status;
  auto transport = factory_->GetTransport(target, &status);
  ASSERT_TRUE(status.ok()) << status.ToString();
  absl::Notification on_status_received;
  absl::Status call_status;
  auto call = transport->CreateStreamingCall(
      "/test.Service/TestMethod",
      std::make_unique<FakeStreamingCallEventHandler>(&on_status_received,
                                                      &call_status));
  ASSERT_NE(call, nullptr);
  exec_ctx.Flush();
  // Nothing is listening on server_uri_, so the call fails as soon as the
  // connection attempt fails, rather than being queued until the deadline.
  on_status_received.WaitForNotification();
  EXPECT_EQ(call_status.code(), absl::StatusCode::kUnavailable) << call_status;
}

// Tests a unary RPC: the call is created with start_upon_send_message,
// and the request is sent with the half-close in the same batch.
TEST_F(GrpcXdsTransportTest, UnaryCall) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target(server_uri_, channel_creds_config_,
                             /*call_creds_configs=*/{},
                             /*initial_metadata=*/{{"key1", "val1"}},
                             Duration::Seconds(10));
  absl::Status status;
  auto transport = factory_->GetTransport(target, &status);
  ASSERT_TRUE(status.ok()) << status.ToString();
  absl::Notification on_status_received;
  absl::Status call_status;
  auto call = transport->CreateStreamingCall(
      "/test.Service/TestMethod",
      std::make_unique<FakeStreamingCallEventHandler>(&on_status_received,
                                                      &call_status),
      XdsTransport::CallOptions().set_start_upon_send_message(true));
  ASSERT_NE(call, nullptr);
  call->StartRecvMessage();
  call->SendMessage("request", /*send_half_close=*/true);
  exec_ctx.Flush();
  // There is no server listening on this port, so the call fails as soon as
  // the connection attempt fails.
  on_status_received.WaitForNotification();
  EXPECT_EQ(call_status.code(), absl::StatusCode::kUnavailable) << call_status;
  call.reset();
}

TEST_F(GrpcXdsTransportTest, UnaryCallWithWaitForReady) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target(server_uri_, channel_creds_config_,
                             /*call_creds_configs=*/{},
                             /*initial_metadata=*/{{"key1", "val1"}},
                             Duration::Seconds(5));
  absl::Status status;
  auto transport = factory_->GetTransport(target, &status);
  ASSERT_TRUE(status.ok()) << status.ToString();
  absl::Notification on_status_received;
  absl::Status call_status;
  auto call = transport->CreateStreamingCall(
      "/test.Service/TestMethod",
      std::make_unique<FakeStreamingCallEventHandler>(&on_status_received,
                                                      &call_status),
      XdsTransport::CallOptions()
          .set_start_upon_send_message(true)
          .set_wait_for_ready(true));
  ASSERT_NE(call, nullptr);
  call->StartRecvMessage();
  call->SendMessage("request", /*send_half_close=*/true);
  exec_ctx.Flush();
  // With wait-for-ready enabled on the deferred initial-metadata batch, the
  // call stays queued until the deadline.
  on_status_received.WaitForNotification();
  EXPECT_EQ(call_status.code(), absl::StatusCode::kDeadlineExceeded)
      << call_status;
  call.reset();
}

// A call created with start_upon_send_message does not send initial metadata
// if SendMessage() is not called, and can be orphaned before sending a message.
TEST_F(GrpcXdsTransportTest, UnaryCallOrphanedBeforeSendMessage) {
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target(server_uri_, channel_creds_config_,
                             /*call_creds_configs=*/{},
                             /*initial_metadata=*/{}, Duration::Seconds(1));
  absl::Status status;
  auto transport = factory_->GetTransport(target, &status);
  ASSERT_TRUE(status.ok()) << status.ToString();
  absl::Notification on_status_received;
  auto call = transport->CreateStreamingCall(
      "/test.Service/TestMethod",
      std::make_unique<FakeStreamingCallEventHandler>(&on_status_received),
      XdsTransport::CallOptions().set_start_upon_send_message(true));
  ASSERT_NE(call, nullptr);
  call.reset();
  exec_ctx.Flush();
  on_status_received.WaitForNotification();
}

// Returns the XdsTransport inside an
// experimental::ChannelFactory::ChannelHandle.
XdsTransport* GetXdsTransport(
    const experimental::ChannelFactory::ChannelHandle& channel) {
  return DownCast<const ChannelHandleImpl&>(channel).transport().get();
}

// Starts a streaming call on transport and returns its final status.
absl::Status RunStreamingCall(XdsTransport& transport) {
  ExecCtx exec_ctx;
  absl::Notification on_status_received;
  absl::Status call_status;
  auto call = transport.CreateStreamingCall(
      "/test.Service/TestMethod",
      std::make_unique<FakeStreamingCallEventHandler>(&on_status_received,
                                                      &call_status));
  EXPECT_NE(call, nullptr);
  exec_ctx.Flush();
  on_status_received.WaitForNotification();
  call.reset();
  return call_status;
}

TEST_F(GrpcXdsTransportTest, WrapperKnownKeyReturnsFactoryTransport) {
  ExecCtx exec_ctx;
  auto target = MakeTarget(server_uri_);
  XdsTransportFactoryWrapper::TargetMap targets;
  targets.emplace("key1", target);
  XdsTransportFactoryWrapper wrapper(factory_, std::move(targets));
  auto channel = wrapper.CreateChannel("key1");
  ASSERT_NE(channel, nullptr);
  absl::Status status;
  auto factory_transport = factory_->GetTransport(*target, &status);
  ASSERT_TRUE(status.ok()) << status;
  EXPECT_EQ(GetXdsTransport(*channel), factory_transport.get());
}

TEST_F(GrpcXdsTransportTest, WrapperTwoKeysSameTargetShareTransport) {
  ExecCtx exec_ctx;
  auto target = MakeTarget(server_uri_);
  XdsTransportFactoryWrapper::TargetMap targets;
  targets.emplace("key1", target);
  targets.emplace("key2", target);
  XdsTransportFactoryWrapper wrapper(factory_, std::move(targets));
  auto channel1 = wrapper.CreateChannel("key1");
  auto channel2 = wrapper.CreateChannel("key2");
  ASSERT_NE(channel1, nullptr);
  ASSERT_NE(channel2, nullptr);
  EXPECT_EQ(GetXdsTransport(*channel1), GetXdsTransport(*channel2));
}

TEST_F(GrpcXdsTransportTest, WrapperUnknownKeyReturnsLameTransport) {
  ExecCtx exec_ctx;
  XdsTransportFactoryWrapper wrapper(factory_, /*targets=*/{});
  auto channel = wrapper.CreateChannel("unknown");
  ASSERT_NE(channel, nullptr);
  absl::Status call_status = RunStreamingCall(*GetXdsTransport(*channel));
  EXPECT_EQ(call_status.code(), absl::StatusCode::kUnavailable) << call_status;
  EXPECT_EQ(call_status.message(), "channel key not allowed: unknown");
}

TEST_F(GrpcXdsTransportTest,
       WrapperSharesTransportWhileHandlesAliveThenRecreates) {
  ExecCtx exec_ctx;
  XdsTransportFactoryWrapper::TargetMap targets;
  targets.emplace("key1", MakeTarget(server_uri_));
  XdsTransportFactoryWrapper wrapper(factory_, std::move(targets));
  auto channel1 = wrapper.CreateChannel("key1");
  auto channel2 = wrapper.CreateChannel("key1");
  ASSERT_NE(channel1, nullptr);
  ASSERT_NE(channel2, nullptr);
  // While the handles are alive, the key gets the same transport.
  EXPECT_EQ(GetXdsTransport(*channel1), GetXdsTransport(*channel2));
  // Keep the old transport's memory alive, so that a new transport
  // cannot get the same address.
  WeakRefCountedPtr<XdsTransport> old_transport =
      GetXdsTransport(*channel1)->WeakRef();
  channel1.reset();
  channel2.reset();
  // After all handles are released, the key gets a new transport.
  auto channel3 = wrapper.CreateChannel("key1");
  ASSERT_NE(channel3, nullptr);
  EXPECT_NE(GetXdsTransport(*channel3), old_transport.get());
}

TEST_F(GrpcXdsTransportTest,
       WrapperTwoKeysDifferentTargetsUseDifferentTransports) {
  ExecCtx exec_ctx;
  XdsTransportFactoryWrapper::TargetMap targets;
  targets.emplace("key1", MakeTarget(server_uri_));
  targets.emplace("key2", MakeTarget(absl::StrCat(
                              "localhost:", grpc_pick_unused_port_or_die())));
  XdsTransportFactoryWrapper wrapper(factory_, std::move(targets));
  auto channel1 = wrapper.CreateChannel("key1");
  auto channel2 = wrapper.CreateChannel("key2");
  ASSERT_NE(channel1, nullptr);
  ASSERT_NE(channel2, nullptr);
  EXPECT_NE(GetXdsTransport(*channel1), GetXdsTransport(*channel2));
}

class GrpcXdsServerTargetTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto json = JsonParse("{\"channel_creds\": [{\"type\": \"insecure\"}]}");
    ASSERT_TRUE(json.ok()) << json.status().ToString();
    ValidationErrors errors;
    insecure_creds_ = ParseXdsBootstrapChannelCreds(*json, JsonArgs(), &errors);
    ASSERT_TRUE(errors.ok());
    ASSERT_NE(insecure_creds_, nullptr);
    auto json_gd =
        JsonParse("{\"channel_creds\": [{\"type\": \"google_default\"}]}");
    ASSERT_TRUE(json_gd.ok()) << json_gd.status().ToString();
    google_default_creds_ =
        ParseXdsBootstrapChannelCreds(*json_gd, JsonArgs(), &errors);
    ASSERT_TRUE(errors.ok());
    ASSERT_NE(google_default_creds_, nullptr);
    auto json_call = JsonParse(
        "{\"call_creds\": [{\"type\": \"jwt_token_file\", \"config\": "
        "{\"jwt_token_file\": \"/foo\"}}]}");
    ASSERT_TRUE(json_call.ok()) << json_call.status().ToString();
    call_creds_ = ParseXdsBootstrapCallCreds(*json_call, JsonArgs(), &errors);
    ASSERT_TRUE(errors.ok());
    ASSERT_FALSE(call_creds_.empty());
  }

  RefCountedPtr<const ChannelCredsConfig> insecure_creds_;
  RefCountedPtr<const ChannelCredsConfig> google_default_creds_;
  std::vector<RefCountedPtr<const CallCredsConfig>> call_creds_;
};

TEST_F(GrpcXdsServerTargetTest, IdenticalTargetsAreEqual) {
  GrpcXdsServerTarget target1("localhost:1234", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(10));
  GrpcXdsServerTarget target2("localhost:1234", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(10));
  EXPECT_EQ(target1, target2);
  EXPECT_EQ(target1.Key(), target2.Key());
}

TEST_F(GrpcXdsServerTargetTest, DifferentUriAreNotEqual) {
  GrpcXdsServerTarget target1("localhost:1234", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(10));
  GrpcXdsServerTarget target2("localhost:5678", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(10));
  EXPECT_NE(target1, target2);
  EXPECT_NE(target1.Key(), target2.Key());
}

TEST_F(GrpcXdsServerTargetTest, DifferentChannelCredsAreNotEqual) {
  GrpcXdsServerTarget target1("localhost:1234", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(10));
  GrpcXdsServerTarget target2("localhost:1234", google_default_creds_,
                              call_creds_, {{"k1", "v1"}},
                              Duration::Seconds(10));
  EXPECT_NE(target1, target2);
  EXPECT_NE(target1.Key(), target2.Key());
}

TEST_F(GrpcXdsServerTargetTest, DifferentCallCredsAreNotEqual) {
  GrpcXdsServerTarget target1("localhost:1234", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(10));
  GrpcXdsServerTarget target2("localhost:1234", insecure_creds_, {},
                              {{"k1", "v1"}}, Duration::Seconds(10));
  EXPECT_NE(target1, target2);
  EXPECT_NE(target1.Key(), target2.Key());
}

TEST_F(GrpcXdsServerTargetTest, DifferentInitialMetadataAreNotEqual) {
  GrpcXdsServerTarget target1("localhost:1234", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(10));
  GrpcXdsServerTarget target2("localhost:1234", insecure_creds_, call_creds_,
                              {{"k2", "v2"}}, Duration::Seconds(10));
  EXPECT_NE(target1, target2);
  EXPECT_NE(target1.Key(), target2.Key());
}

TEST_F(GrpcXdsServerTargetTest, DifferentTimeoutAreNotEqual) {
  GrpcXdsServerTarget target1("localhost:1234", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(10));
  GrpcXdsServerTarget target2("localhost:1234", insecure_creds_, call_creds_,
                              {{"k1", "v1"}}, Duration::Seconds(20));
  EXPECT_NE(target1, target2);
  EXPECT_NE(target1.Key(), target2.Key());
}

TEST_F(GrpcXdsServerTargetTest, KeyFormatsNullCallCreds) {
  ASSERT_EQ(call_creds_.size(), 1u);
  GrpcXdsServerTarget with_null("localhost:1234", insecure_creds_,
                                {call_creds_[0], nullptr}, {},
                                Duration::Seconds(10));
  EXPECT_EQ(with_null.Key(),
            absl::StrCat("{server_uri=localhost:1234, "
                         "channel_creds={type=insecure, config={}}, "
                         "call_creds={type=jwt_token_file, "
                         "config={path=\"/foo\"}}, "
                         "call_creds=null, timeout=",
                         Duration::Seconds(10).ToString(), "}"));
  GrpcXdsServerTarget without_null("localhost:1234", insecure_creds_,
                                   {call_creds_[0]}, {},
                                   Duration::Seconds(10));
  EXPECT_NE(with_null.Key(), without_null.Key());
}

TEST_F(GrpcXdsServerTargetTest, EqualsHandlesNullChannelCreds) {
  GrpcXdsServerTarget null1("localhost:1234", /*channel_creds_config=*/nullptr,
                            {}, {}, Duration::Seconds(10));
  GrpcXdsServerTarget null2("localhost:1234", /*channel_creds_config=*/nullptr,
                            {}, {}, Duration::Seconds(10));
  GrpcXdsServerTarget non_null("localhost:1234", insecure_creds_, {}, {},
                               Duration::Seconds(10));
  EXPECT_TRUE(null1.Equals(null2));
  EXPECT_FALSE(null1.Equals(non_null));
  EXPECT_FALSE(non_null.Equals(null1));
  EXPECT_TRUE(non_null.Equals(GrpcXdsServerTarget(
      "localhost:1234", insecure_creds_, {}, {}, Duration::Seconds(10))));
}

TEST_F(GrpcXdsServerTargetTest, EqualsHandlesNullCallCreds) {
  ASSERT_EQ(call_creds_.size(), 1u);
  auto json_other = JsonParse(
      "{\"call_creds\": [{\"type\": \"jwt_token_file\", \"config\": "
      "{\"jwt_token_file\": \"/bar\"}}]}");
  ASSERT_TRUE(json_other.ok()) << json_other.status().ToString();
  ValidationErrors errors;
  auto other_call_creds =
      ParseXdsBootstrapCallCreds(*json_other, JsonArgs(), &errors);
  ASSERT_TRUE(errors.ok());
  ASSERT_EQ(other_call_creds.size(), 1u);

  GrpcXdsServerTarget target("localhost:1234", insecure_creds_,
                             {call_creds_[0], nullptr}, {},
                             Duration::Seconds(10));
  GrpcXdsServerTarget same("localhost:1234", insecure_creds_,
                           {call_creds_[0], nullptr}, {},
                           Duration::Seconds(10));
  GrpcXdsServerTarget non_null_at_idx("localhost:1234", insecure_creds_,
                                      {call_creds_[0], other_call_creds[0]}, {},
                                      Duration::Seconds(10));
  GrpcXdsServerTarget null_first("localhost:1234", insecure_creds_,
                                 {nullptr, call_creds_[0]}, {},
                                 Duration::Seconds(10));
  GrpcXdsServerTarget diff_token("localhost:1234", insecure_creds_,
                                 {other_call_creds[0], nullptr}, {},
                                 Duration::Seconds(10));
  GrpcXdsServerTarget two_nulls("localhost:1234", insecure_creds_,
                                {nullptr, nullptr}, {}, Duration::Seconds(10));
  GrpcXdsServerTarget one_null("localhost:1234", insecure_creds_, {nullptr}, {},
                               Duration::Seconds(10));
  EXPECT_TRUE(target.Equals(same));
  EXPECT_TRUE(same.Equals(target));
  EXPECT_FALSE(target.Equals(non_null_at_idx));
  EXPECT_FALSE(non_null_at_idx.Equals(target));
  EXPECT_FALSE(target.Equals(null_first));
  EXPECT_FALSE(null_first.Equals(target));
  EXPECT_FALSE(target.Equals(diff_token));
  EXPECT_FALSE(diff_token.Equals(target));
  EXPECT_FALSE(two_nulls.Equals(one_null));
  EXPECT_FALSE(one_null.Equals(two_nulls));
  EXPECT_TRUE(two_nulls.Equals(GrpcXdsServerTarget(
      "localhost:1234", insecure_creds_, {nullptr, nullptr}, {},
      Duration::Seconds(10))));
}

TEST_F(GrpcXdsTransportTest, ParentCensusContextIsSetOnCall) {
  // Must be registered before the transport creates its channel.
  auto stats_plugin =
      std::make_shared<ParentCensusContextRecordingStatsPlugin>();
  GlobalStatsPluginRegistry::RegisterStatsPlugin(stats_plugin);
  ExecCtx exec_ctx;
  GrpcXdsServerTarget target(server_uri_, channel_creds_config_,
                             /*call_creds_configs=*/{},
                             /*initial_metadata=*/{}, Duration::Seconds(10));
  absl::Status status;
  auto transport = factory_->GetTransport(target, &status);
  ASSERT_TRUE(status.ok()) << status.ToString();
  // The call never dereferences the context, so any non-null pointer will do.
  int parent_context_storage = 0;
  auto* parent_context =
      reinterpret_cast<census_context*>(&parent_context_storage);
  auto call = transport->CreateStreamingCall(
      std::string(ParentCensusContextRecordingStatsPlugin::kTracedMethod)
          .c_str(),
      std::make_unique<FakeStreamingCallEventHandler>(),
      XdsTransport::CallOptions()
          .set_start_upon_send_message(true)
          .set_parent_census_context(parent_context));
  ASSERT_NE(call, nullptr);
  ASSERT_TRUE(stats_plugin->saw_call());
  EXPECT_EQ(stats_plugin->parent_census_context(), parent_context);
  call.reset();
}

TEST_F(GrpcXdsTransportTest, GetTransportSkipsNullCallCredsConfig) {
  ExecCtx exec_ctx;
  ASSERT_EQ(call_creds_configs_.size(), 1u);
  // Null entry after a valid entry exercises the composite-creds path where
  // CreateCallCreds() returns nullptr.
  GrpcXdsServerTarget target_trailing_null(
      server_uri_, channel_creds_config_, {call_creds_configs_[0], nullptr},
      /*initial_metadata=*/{}, Duration::Seconds(10));
  absl::Status status1;
  auto transport1 = factory_->GetTransport(target_trailing_null, &status1);
  ASSERT_TRUE(status1.ok()) << status1.ToString();
  EXPECT_NE(transport1, nullptr);

  // Leading null followed by valid entry.
  GrpcXdsServerTarget target_leading_null(
      server_uri_, channel_creds_config_, {nullptr, call_creds_configs_[0]},
      /*initial_metadata=*/{}, Duration::Seconds(10));
  absl::Status status2;
  auto transport2 = factory_->GetTransport(target_leading_null, &status2);
  ASSERT_TRUE(status2.ok()) << status2.ToString();
  EXPECT_NE(transport2, nullptr);

  // Two valid entries still compose normally.
  GrpcXdsServerTarget target_composite(
      server_uri_, channel_creds_config_,
      {call_creds_configs_[0], call_creds_configs_[0]},
      /*initial_metadata=*/{}, Duration::Seconds(10));
  absl::Status status3;
  auto transport3 = factory_->GetTransport(target_composite, &status3);
  ASSERT_TRUE(status3.ok()) << status3.ToString();
  EXPECT_NE(transport3, nullptr);
}

}  // namespace
}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestEnvironment env(&argc, argv);
  grpc_init();
  int r = RUN_ALL_TESTS();
  grpc_shutdown();
  return r;
}

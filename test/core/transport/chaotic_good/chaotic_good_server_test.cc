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
#include <grpc/grpc_security.h>
#include <grpc/grpc_security_constants.h>
#include <grpc/status.h>
#include <grpcpp/server.h>

#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "src/core/credentials/call/call_credentials.h"
#include "src/core/credentials/transport/fake/fake_credentials.h"
#include "src/core/credentials/transport/security_connector.h"
#include "src/core/ext/transport/chaotic_good/chaotic_good.h"
#include "src/core/ext/transport/chaotic_good/client/chaotic_good_connector.h"
#include "src/core/ext/transport/chaotic_good/pending_connection.h"
#include "src/core/lib/address_utils/parse_address.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/transport/promise_endpoint.h"
#include "src/core/server/server.h"
#include "src/core/transport/auth_context.h"
#include "src/core/transport/endpoint_transport.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/notification.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "src/core/util/uri.h"
#include "test/core/event_engine/event_engine_test_utils.h"
#include "test/core/test_util/build.h"
#include "test/core/test_util/port.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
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

namespace {

RefCountedPtr<grpc_auth_context> MakeAuthContext(
    absl::string_view protocol, absl::string_view security_type,
    absl::string_view security_level, absl::string_view id_prop_name = "",
    absl::string_view id_value = "", absl::string_view leaf_cert = "") {
  RefCountedPtr<grpc_auth_context> ctx =
      MakeRefCounted<grpc_auth_context>(nullptr);
  if (!protocol.empty()) {
    ctx->set_protocol(protocol);
  }
  if (!security_type.empty()) {
    grpc_auth_context_add_property(ctx.get(),
                                   GRPC_TRANSPORT_SECURITY_TYPE_PROPERTY_NAME,
                                   security_type.data(), security_type.size());
  }
  if (!security_level.empty()) {
    grpc_auth_context_add_property(
        ctx.get(), GRPC_TRANSPORT_SECURITY_LEVEL_PROPERTY_NAME,
        security_level.data(), security_level.size());
  }
  if (!id_prop_name.empty()) {
    const std::string prop_name(id_prop_name);
    grpc_auth_context_add_property(ctx.get(), prop_name.c_str(),
                                   id_value.data(), id_value.size());
    GRPC_CHECK_EQ(grpc_auth_context_set_peer_identity_property_name(
                      ctx.get(), prop_name.c_str()),
                  1);
  }
  if (!leaf_cert.empty()) {
    grpc_auth_context_add_property(ctx.get(), GRPC_X509_PEM_CERT_PROPERTY_NAME,
                                   leaf_cert.data(), leaf_cert.size());
  }
  return ctx;
}

absl::Status RunFinishDataConnection(
    RefCountedPtr<grpc_auth_context> control_ctx,
    RefCountedPtr<grpc_auth_context> data_ctx) {
  auto listener =
      MakeRefCounted<ChaoticGoodServerListener::DataConnectionListener>(
          []() { return std::string("conn-id"); }, Duration::Seconds(10),
          grpc_event_engine::experimental::GetDefaultEventEngine());
  ChannelArgs args;
  if (control_ctx != nullptr) {
    args = args.SetObject(std::move(control_ctx));
  }
  PendingConnection pending = listener->RequestDataConnection(args);
  listener->FinishDataConnection(pending.id(), PromiseEndpoint(),
                                 std::move(data_ctx));
  auto poll = pending.Await()();
  GRPC_CHECK(poll.ready());
  return poll.value().status();
}

}  // namespace

// Why: Null auth contexts on both endpoints mean no security handshaker ran,
// whereas a null auth context on only one side is a mismatch (and previously
// dereferenced null when data_ctx was null).
// What: Accepts both-null and rejects one-null in either direction.
TEST(DataConnectionAuthContextTest, NullAuthContexts) {
  RefCountedPtr<grpc_auth_context> ctx =
      MakeAuthContext("Insecure", "insecure", "TSI_SECURITY_NONE");
  EXPECT_TRUE(RunFinishDataConnection(nullptr, nullptr).ok());
  EXPECT_EQ(RunFinishDataConnection(ctx, nullptr).code(),
            absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(RunFinishDataConnection(nullptr, ctx).code(),
            absl::StatusCode::kUnauthenticated);
}

// Why: Registered protocol comparators must remain authoritative when present.
// What: Accepts when registered comparator returns true and rejects when it
// returns false.
TEST(DataConnectionAuthContextTest, RegisteredComparatorAuthoritative) {
  RefCountedPtr<grpc_auth_context> fake1 =
      MakeAuthContext("Fake", "fake", "TSI_FAKE_SECURITY_LEVEL");
  RefCountedPtr<grpc_auth_context> fake2 =
      MakeAuthContext("Fake", "fake", "TSI_FAKE_SECURITY_LEVEL");
  EXPECT_TRUE(RunFinishDataConnection(fake1, fake2).ok());

  // main() registers a comparator for "FakeDeny" that always returns false, so
  // even identical contexts must be rejected.
  RefCountedPtr<grpc_auth_context> deny1 =
      MakeAuthContext("FakeDeny", "fake", "TSI_FAKE_SECURITY_LEVEL");
  RefCountedPtr<grpc_auth_context> deny2 =
      MakeAuthContext("FakeDeny", "fake", "TSI_FAKE_SECURITY_LEVEL");
  EXPECT_EQ(RunFinishDataConnection(deny1, deny2).code(),
            absl::StatusCode::kUnauthenticated);
}

// Why: Control and data endpoints must use the same security protocol and
// transport security level; previously protocol mismatch returned std::nullopt
// and failed open.
// What: Rejects differing protocols, security types, and security levels.
TEST(DataConnectionAuthContextTest, RejectsProtocolOrSecurityLevelMismatch) {
  RefCountedPtr<grpc_auth_context> tls =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A");
  RefCountedPtr<grpc_auth_context> insecure =
      MakeAuthContext("Insecure", "insecure", "TSI_SECURITY_NONE");
  EXPECT_EQ(RunFinishDataConnection(tls, insecure).code(),
            absl::StatusCode::kUnauthenticated);

  RefCountedPtr<grpc_auth_context> weaker_level =
      MakeAuthContext("Tls", "tls", "TSI_INTEGRITY_ONLY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A");
  EXPECT_EQ(RunFinishDataConnection(tls, weaker_level).code(),
            absl::StatusCode::kUnauthenticated);

  // One empty protocol vs one populated protocol must be rejected.
  RefCountedPtr<grpc_auth_context> no_proto =
      MakeAuthContext("", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A");
  EXPECT_EQ(RunFinishDataConnection(tls, no_proto).code(),
            absl::StatusCode::kUnauthenticated);
}

// Why: Insecure and one-way TLS have no client identity or comparator, so
// matching unauthenticated peers must still succeed.
// What: Accepts matching unauthenticated contexts; rejects mixed or unknown.
TEST(DataConnectionAuthContextTest, UnauthenticatedFallback) {
  RefCountedPtr<grpc_auth_context> insec1 =
      MakeAuthContext("Insecure", "insecure", "TSI_SECURITY_NONE");
  RefCountedPtr<grpc_auth_context> insec2 =
      MakeAuthContext("Insecure", "insecure", "TSI_SECURITY_NONE");
  EXPECT_TRUE(RunFinishDataConnection(insec1, insec2).ok());

  RefCountedPtr<grpc_auth_context> one_way_tls1 =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY");
  RefCountedPtr<grpc_auth_context> one_way_tls2 =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY");
  EXPECT_TRUE(RunFinishDataConnection(one_way_tls1, one_way_tls2).ok());

  RefCountedPtr<grpc_auth_context> mtls =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A");
  EXPECT_EQ(RunFinishDataConnection(mtls, one_way_tls1).code(),
            absl::StatusCode::kUnauthenticated);

  // Unknown or empty unauthenticated protocols must fail closed unless a
  // comparator is registered.
  RefCountedPtr<grpc_auth_context> empty_proto1 =
      MakeAuthContext("", "insecure", "TSI_SECURITY_NONE");
  RefCountedPtr<grpc_auth_context> empty_proto2 =
      MakeAuthContext("", "insecure", "TSI_SECURITY_NONE");
  EXPECT_EQ(RunFinishDataConnection(empty_proto1, empty_proto2).code(),
            absl::StatusCode::kUnauthenticated);

  RefCountedPtr<grpc_auth_context> custom_proto1 =
      MakeAuthContext("CustomTls", "custom_tls", "TSI_PRIVACY_AND_INTEGRITY");
  RefCountedPtr<grpc_auth_context> custom_proto2 =
      MakeAuthContext("CustomTls", "custom_tls", "TSI_PRIVACY_AND_INTEGRITY");
  EXPECT_EQ(RunFinishDataConnection(custom_proto1, custom_proto2).code(),
            absl::StatusCode::kUnauthenticated);
}

// Why: Authenticated protocols without a registered comparator (e.g. Tls mTLS,
// ALTS) previously failed open on std::nullopt.
// What: Accepts matching peer identities and leaf certs, and rejects differing
// peer identities or leaf certs.
TEST(DataConnectionAuthContextTest,
     AuthenticatedFallbackChecksIdentityAndCert) {
  RefCountedPtr<grpc_auth_context> peer_a1 = MakeAuthContext(
      "Alts", "alts", "TSI_PRIVACY_AND_INTEGRITY", "service_account", "svc-a");
  RefCountedPtr<grpc_auth_context> peer_a2 = MakeAuthContext(
      "Alts", "alts", "TSI_PRIVACY_AND_INTEGRITY", "service_account", "svc-a");
  RefCountedPtr<grpc_auth_context> peer_b = MakeAuthContext(
      "Alts", "alts", "TSI_PRIVACY_AND_INTEGRITY", "service_account", "svc-b");
  EXPECT_TRUE(RunFinishDataConnection(peer_a1, peer_a2).ok());
  EXPECT_EQ(RunFinishDataConnection(peer_a1, peer_b).code(),
            absl::StatusCode::kUnauthenticated);

  // Same SAN but different X.509 leaf certificate must be rejected.
  RefCountedPtr<grpc_auth_context> cert_a =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_CERT_A");
  RefCountedPtr<grpc_auth_context> cert_a_same =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_CERT_A");
  RefCountedPtr<grpc_auth_context> cert_b_same_san =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_CERT_B");
  EXPECT_TRUE(RunFinishDataConnection(cert_a, cert_a_same).ok());
  EXPECT_EQ(RunFinishDataConnection(cert_a, cert_b_same_san).code(),
            absl::StatusCode::kUnauthenticated);

  // CN-less X.509 certs populate an empty x509_common_name identity property.
  RefCountedPtr<grpc_auth_context> empty_cn1 =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_CN_PROPERTY_NAME, "", "PEM_CERT_A");
  RefCountedPtr<grpc_auth_context> empty_cn2 =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_CN_PROPERTY_NAME, "", "PEM_CERT_A");
  EXPECT_TRUE(RunFinishDataConnection(empty_cn1, empty_cn2).ok());
}

// Why: Unknown or incomplete auth contexts without transport security metadata
// cannot be verified and must fail closed instead of being accepted.
// What: Rejects missing/empty security metadata, empty protocol, or missing id.
TEST(DataConnectionAuthContextTest, MissingSecurityMetadataFailsClosed) {
  RefCountedPtr<grpc_auth_context> empty1 = MakeAuthContext("Unknown", "", "");
  RefCountedPtr<grpc_auth_context> empty2 = MakeAuthContext("Unknown", "", "");
  EXPECT_EQ(RunFinishDataConnection(empty1, empty2).code(),
            absl::StatusCode::kUnauthenticated);

  // Empty (zero-length) transport security type or level must fail closed.
  auto make_empty_meta_tls = []() {
    RefCountedPtr<grpc_auth_context> ctx =
        MakeRefCounted<grpc_auth_context>(nullptr);
    ctx->set_protocol("Tls");
    grpc_auth_context_add_property(
        ctx.get(), GRPC_TRANSPORT_SECURITY_TYPE_PROPERTY_NAME, "", 0);
    grpc_auth_context_add_property(
        ctx.get(), GRPC_TRANSPORT_SECURITY_LEVEL_PROPERTY_NAME, "", 0);
    return ctx;
  };
  EXPECT_EQ(
      RunFinishDataConnection(make_empty_meta_tls(), make_empty_meta_tls())
          .code(),
      absl::StatusCode::kUnauthenticated);

  // Empty protocol must fail closed even when both peers are authenticated.
  RefCountedPtr<grpc_auth_context> empty_proto_auth1 =
      MakeAuthContext("", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A");
  RefCountedPtr<grpc_auth_context> empty_proto_auth2 =
      MakeAuthContext("", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A");
  EXPECT_EQ(
      RunFinishDataConnection(empty_proto_auth1, empty_proto_auth2).code(),
      absl::StatusCode::kUnauthenticated);

  // A control context naming a peer identity property absent from its
  // properties must fail closed rather than downgrading to unauthenticated.
  RefCountedPtr<grpc_auth_context> missing_id =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY");
  missing_id->set_peer_identity_property_name("missing_prop");
  RefCountedPtr<grpc_auth_context> unauth_tls =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY");
  EXPECT_EQ(RunFinishDataConnection(missing_id, unauth_tls).code(),
            absl::StatusCode::kUnauthenticated);
}

// Why: ServerAuthFilter's auth_metadata_processor can mutate the shared
// control grpc_auth_context concurrently with or before FinishDataConnection.
// What: Snapshots chained control contexts so later mutations never race or
// cause false rejections.
TEST(DataConnectionAuthContextTest, ControlContextMutationAfterRequest) {
  auto listener =
      MakeRefCounted<ChaoticGoodServerListener::DataConnectionListener>(
          [next_id = 0]() mutable { return absl::StrCat("conn-", next_id++); },
          Duration::Seconds(10),
          grpc_event_engine::experimental::GetDefaultEventEngine());

  // Chained control context mutated before FinishDataConnection.
  RefCountedPtr<grpc_auth_context> base_ctx =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A");
  RefCountedPtr<grpc_auth_context> control_ctx =
      MakeRefCounted<grpc_auth_context>(base_ctx);
  control_ctx->set_protocol("Tls");
  ChannelArgs args = ChannelArgs().SetObject(control_ctx);
  PendingConnection pending_match = listener->RequestDataConnection(args);
  PendingConnection pending_mismatch = listener->RequestDataConnection(args);

  for (int i = 0; i < 16; ++i) {
    const std::string key = absl::StrCat("app_prop_", i);
    grpc_auth_context_add_cstring_property(control_ctx.get(), key.c_str(),
                                           "val");
  }
  grpc_auth_context_add_cstring_property(control_ctx.get(), "app_user",
                                         "user-1");
  GRPC_CHECK_EQ(grpc_auth_context_set_peer_identity_property_name(
                    control_ctx.get(), "app_user"),
                1);

  listener->FinishDataConnection(
      pending_match.id(), PromiseEndpoint(),
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A"));
  auto match_poll = pending_match.Await()();
  ASSERT_TRUE(match_poll.ready());
  EXPECT_TRUE(match_poll.value().ok()) << match_poll.value().status();

  listener->FinishDataConnection(
      pending_mismatch.id(), PromiseEndpoint(),
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-b", "PEM_B"));
  auto mismatch_poll = pending_mismatch.Await()();
  ASSERT_TRUE(mismatch_poll.ready());
  EXPECT_EQ(mismatch_poll.value().status().code(),
            absl::StatusCode::kUnauthenticated);

  // Concurrent mutation of the control auth context during
  // FinishDataConnection.
  RefCountedPtr<grpc_auth_context> racing_control =
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A");
  PendingConnection pending_concurrent =
      listener->RequestDataConnection(ChannelArgs().SetObject(racing_control));
  std::thread mutator([&racing_control]() {
    for (int i = 0; i < 16; ++i) {
      const std::string key = absl::StrCat("race_prop_", i);
      grpc_auth_context_add_cstring_property(racing_control.get(), key.c_str(),
                                             "val");
    }
    grpc_auth_context_add_cstring_property(racing_control.get(), "app_user",
                                           "user-2");
    GRPC_CHECK_EQ(grpc_auth_context_set_peer_identity_property_name(
                      racing_control.get(), "app_user"),
                  1);
  });
  listener->FinishDataConnection(
      pending_concurrent.id(), PromiseEndpoint(),
      MakeAuthContext("Tls", "tls", "TSI_PRIVACY_AND_INTEGRITY",
                      GRPC_X509_SAN_PROPERTY_NAME, "client-a", "PEM_A"));
  mutator.join();
  auto concurrent_poll = pending_concurrent.Await()();
  ASSERT_TRUE(concurrent_poll.ready());
  EXPECT_TRUE(concurrent_poll.value().ok()) << concurrent_poll.value().status();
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
        builder->auth_context_comparator_registry()->RegisterComparator(
            std::string("FakeDeny"),
            std::make_unique<absl::AnyInvocable<bool(
                const grpc_auth_context*, const grpc_auth_context*)>>(
                [](const grpc_auth_context*, const grpc_auth_context*) -> bool {
                  return false;
                }));
      });

  // Must call to create default EventEngine.
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

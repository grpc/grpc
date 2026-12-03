//
//
// Copyright 2023 gRPC authors.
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
#include <grpc/grpc_security.h>
#include <grpc/grpc_security_constants.h>
#include <grpcpp/channel.h>
#include <grpcpp/client_context.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/security/tls_certificate_provider.h>
#include <grpcpp/security/tls_certificate_verifier.h>
#include <grpcpp/security/tls_credentials_options.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>

#include <memory>
#include <mutex>
#include <utility>

#include "test/core/test_util/port.h"
#include "test/core/test_util/test_config.h"
#include "test/core/test_util/tls_utils.h"
#include "test/cpp/end2end/test_service_impl.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"

namespace grpc {
namespace testing {
namespace {

using ::grpc::experimental::ExternalCertificateVerifier;
using ::grpc::experimental::TlsChannelCredentialsOptions;

constexpr char kCaCertPath[] = "src/core/tsi/test_creds/ca.pem";
constexpr char kServerCertPath[] = "src/core/tsi/test_creds/server1.pem";
constexpr char kServerKeyPath[] = "src/core/tsi/test_creds/server1.key";
constexpr char kServerEcdsaCertPath[] =
    "test/core/tsi/test_creds/ecdsa/server_ecdsa.pem";
constexpr char kServerEcdsaKeyPath[] =
    "test/core/tsi/test_creds/ecdsa/server_ecdsa.key";
constexpr char kClientCertPath[] = "src/core/tsi/test_creds/client.pem";
constexpr char kClientKeyPath[] = "src/core/tsi/test_creds/client.key";
constexpr char kClientEcdsaCertPath[] =
    "test/core/tsi/test_creds/ecdsa/client_ecdsa.pem";
constexpr char kClientEcdsaKeyPath[] =
    "test/core/tsi/test_creds/ecdsa/client_ecdsa.key";
constexpr char kBadClientCertPath[] = "src/core/tsi/test_creds/badclient.pem";
constexpr char kBadClientKeyPath[] = "src/core/tsi/test_creds/badclient.key";
constexpr char kBadClientEcdsaCertPath[] =
    "test/core/tsi/test_creds/ecdsa/badclient_ecdsa.pem";
constexpr char kBadClientEcdsaKeyPath[] =
    "test/core/tsi/test_creds/ecdsa/badclient_ecdsa.key";
constexpr char kSni1CertPath[] = "src/core/tsi/test_creds/sni1.pem";
constexpr char kSni1KeyPath[] = "src/core/tsi/test_creds/sni1.key";
constexpr char kSni2CertPath[] = "src/core/tsi/test_creds/sni2.pem";
constexpr char kSni2KeyPath[] = "src/core/tsi/test_creds/sni2.key";
constexpr char kMessage[] = "Hello";

class NoOpCertificateVerifier : public ExternalCertificateVerifier {
 public:
  ~NoOpCertificateVerifier() override = default;

  bool Verify(grpc::experimental::TlsCustomVerificationCheckRequest*,
              std::function<void(grpc::Status)>,
              grpc::Status* sync_status) override {
    *sync_status = grpc::Status(grpc::StatusCode::OK, "");
    return true;
  }

  void Cancel(grpc::experimental::TlsCustomVerificationCheckRequest*) override {
  }
};

class KeyExchangeGroupCheckingVerifier : public ExternalCertificateVerifier {
 public:
  explicit KeyExchangeGroupCheckingVerifier(absl::string_view expected_group)
      : expected_group_(expected_group) {}

  ~KeyExchangeGroupCheckingVerifier() override = default;

  bool Verify(grpc::experimental::TlsCustomVerificationCheckRequest* request,
              std::function<void(grpc::Status)>,
              grpc::Status* sync_status) override {
    grpc::string_ref negotiated_group =
        request->negotiated_key_exchange_group();
    if (negotiated_group != expected_group_) {
      *sync_status = grpc::Status(
          grpc::StatusCode::UNAUTHENTICATED,
          "Key exchange group mismatch: expected " + expected_group_ +
              ", got " +
              std::string(negotiated_group.data(), negotiated_group.length()));
    } else {
      *sync_status = grpc::Status(grpc::StatusCode::OK, "");
    }
    return true;
  }

  void Cancel(grpc::experimental::TlsCustomVerificationCheckRequest*) override {
  }

 private:
  std::string expected_group_;
};

// NOLINTNEXTLINE(clang-diagnostic-unused-function)
absl::string_view StripTrailingNewlines(absl::string_view s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

class PeerCertCheckingVerifier : public ExternalCertificateVerifier {
 public:
  explicit PeerCertCheckingVerifier(std::string expected_peer_cert)
      : expected_peer_cert_(std::move(expected_peer_cert)) {}

  ~PeerCertCheckingVerifier() override = default;

  bool Verify(grpc::experimental::TlsCustomVerificationCheckRequest* request,
              std::function<void(grpc::Status)>,
              grpc::Status* sync_status) override {
    absl::string_view actual = StripTrailingNewlines(absl::string_view(
        request->peer_cert().data(), request->peer_cert().length()));
    absl::string_view expected = StripTrailingNewlines(expected_peer_cert_);
    if (actual != expected) {
      *sync_status = grpc::Status(grpc::StatusCode::UNAUTHENTICATED,
                                  "Peer certificate mismatch");
    } else {
      *sync_status = grpc::Status(grpc::StatusCode::OK, "");
    }
    return true;
  }

  void Cancel(grpc::experimental::TlsCustomVerificationCheckRequest*) override {
  }

 private:
  std::string expected_peer_cert_;
};

struct CapturedPeerCert {
  mutable std::mutex mu;
  std::string cert;

  std::string Get() const {
    std::lock_guard<std::mutex> lock(mu);
    return cert;
  }

  void Set(absl::string_view value) {
    std::lock_guard<std::mutex> lock(mu);
    cert = std::string(value);
  }
};

class PeerCertCapturingVerifier : public ExternalCertificateVerifier {
 public:
  explicit PeerCertCapturingVerifier(
      std::shared_ptr<CapturedPeerCert> captured_peer_cert)
      : captured_peer_cert_(std::move(captured_peer_cert)) {}

  ~PeerCertCapturingVerifier() override = default;

  bool Verify(grpc::experimental::TlsCustomVerificationCheckRequest* request,
              std::function<void(grpc::Status)>,
              grpc::Status* sync_status) override {
    captured_peer_cert_->Set(absl::string_view(request->peer_cert().data(),
                                               request->peer_cert().length()));
    *sync_status = grpc::Status(grpc::StatusCode::OK, "");
    return true;
  }

  void Cancel(grpc::experimental::TlsCustomVerificationCheckRequest*) override {
  }

 private:
  std::shared_ptr<CapturedPeerCert> captured_peer_cert_;
};

// Intercepts server Echo to capture the TLS Exported Keying Material from the
// server's AuthContext.
class EkmCapturingService : public TestServiceImpl {
 public:
  Status Echo(ServerContext* context, const EchoRequest* request,
              EchoResponse* response) override {
    std::shared_ptr<const AuthContext> auth_context = context->auth_context();
    if (auth_context != nullptr) {
      std::vector<grpc::string_ref> properties =
          auth_context->FindPropertyValues(
              GRPC_SSL_EXPORTED_KEYING_MATERIAL_PROPERTY_NAME);
      if (!properties.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        server_ekm_ = std::string(properties[0].data(), properties[0].length());
      }
    }
    return TestServiceImpl::Echo(context, request, response);
  }

  std::string server_ekm() const {
    std::lock_guard<std::mutex> lock(mu_);
    return server_ekm_;
  }

 private:
  mutable std::mutex mu_;
  std::string server_ekm_;
};

class TlsCredentialsTest : public ::testing::Test {
 protected:
  void RunServer(
      absl::Notification* notification,
      const std::vector<grpc_tls_key_exchange_group>* key_exchange_groups =
          nullptr,
      const std::string* ekm_label = nullptr, size_t ekm_length = 0,
      absl::string_view ca_cert_path = kCaCertPath,
      absl::string_view server_cert_path = kServerCertPath,
      absl::string_view server_key_path = kServerKeyPath,
      grpc_ssl_client_certificate_request_type cert_request_type =
          GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE,
      const std::vector<grpc_tls_signature_algorithm>* signature_algorithms =
          nullptr,
      bool send_client_ca_list = false) {
    std::string root_cert =
        grpc_core::testing::GetFileContents(std::string(ca_cert_path));
    std::string server_key =
        grpc_core::testing::GetFileContents(std::string(server_key_path));
    std::string server_cert =
        grpc_core::testing::GetFileContents(std::string(server_cert_path));
    auto certificate_provider =
        std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
    ASSERT_TRUE(certificate_provider->UpdateRoot(root_cert).ok());
    ASSERT_TRUE(certificate_provider
                    ->UpdateIdentityKeyCertPair(
                        {grpc::experimental::IdentityKeyOrSignerCertPair{
                            server_key, server_cert}})
                    .ok());
    auto server_options_or =
        grpc::experimental::TlsServerCredentialsOptions::Create(
            certificate_provider);
    ASSERT_TRUE(server_options_or.ok());
    grpc::experimental::TlsServerCredentialsOptions server_options =
        *std::move(server_options_or);
    server_options.set_root_certificate_provider(certificate_provider);
    server_options.set_cert_request_type(cert_request_type);
    if (send_client_ca_list) {
      server_options.set_send_client_ca_list(true);
    }
    if (key_exchange_groups != nullptr) {
      server_options.set_key_exchange_groups(*key_exchange_groups);
    }
    if (signature_algorithms != nullptr) {
      server_options.set_signature_algorithms(*signature_algorithms);
    }
    if (ekm_label != nullptr) {
      server_options.set_exported_keying_material_options(*ekm_label,
                                                          ekm_length);
    }
    grpc::ServerBuilder builder;
    builder.AddListeningPort(
        server_addr_, grpc::experimental::TlsServerCredentials(server_options));
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    notification->Notify();
    server_->Wait();
  }

  void RunServer(absl::Notification* notification,
                 grpc_ssl_client_certificate_request_type cert_request_type) {
    RunServer(notification, /*key_exchange_groups=*/nullptr,
              /*ekm_label=*/nullptr, /*ekm_length=*/0, kCaCertPath,
              kServerCertPath, kServerKeyPath, cert_request_type,
              /*signature_algorithms=*/nullptr, /*send_client_ca_list=*/true);
  }

  void RunServerWithMultipleCerts(
      absl::Notification* notification,
      const std::vector<grpc::experimental::IdentityKeyOrSignerCertPair>&
          identity_pairs,
      grpc_ssl_client_certificate_request_type cert_request_type =
          GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE,
      const std::vector<grpc_tls_signature_algorithm>* signature_algorithms =
          nullptr,
      std::shared_ptr<grpc::experimental::CertificateVerifier>
          certificate_verifier = nullptr,
      absl::string_view root_cert_pem = "") {
    std::string root_cert =
        root_cert_pem.empty() ? grpc_core::testing::GetFileContents(kCaCertPath)
                              : std::string(root_cert_pem);
    auto certificate_provider =
        std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
    ASSERT_TRUE(certificate_provider->UpdateRoot(root_cert).ok());
    ASSERT_TRUE(
        certificate_provider->UpdateIdentityKeyCertPair(identity_pairs).ok());
    auto server_options_or =
        grpc::experimental::TlsServerCredentialsOptions::Create(
            certificate_provider);
    ASSERT_TRUE(server_options_or.ok());
    grpc::experimental::TlsServerCredentialsOptions server_options =
        *std::move(server_options_or);
    server_options.set_root_certificate_provider(certificate_provider);
    server_options.set_cert_request_type(cert_request_type);
    server_options.set_send_client_ca_list(true);
    if (signature_algorithms != nullptr) {
      server_options.set_signature_algorithms(*signature_algorithms);
    }
    if (certificate_verifier != nullptr) {
      server_options.set_certificate_verifier(std::move(certificate_verifier));
    }
    grpc::ServerBuilder builder;
    builder.AddListeningPort(
        server_addr_, grpc::experimental::TlsServerCredentials(server_options));
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    notification->Notify();
    server_->Wait();
  }

  void TearDown() override {
    if (server_ != nullptr) {
      server_->Shutdown();
      server_thread_->join();
      delete server_thread_;
    }
  }

  // Declared before server_ so it outlives the server.
  EkmCapturingService service_;
  std::unique_ptr<Server> server_ = nullptr;
  std::thread* server_thread_ = nullptr;
  std::string server_addr_;
};

// NOLINTNEXTLINE(clang-diagnostic-unused-function)
// NOLINTNEXTLINE(clang-diagnostic-unused-function)
grpc::Status SendRpc(const std::string& server_addr,
                     const TlsChannelCredentialsOptions& tls_options,
                     absl::string_view expected_key_exchange_group = "") {
  std::shared_ptr<Channel> channel =
      grpc::CreateChannel(server_addr, TlsCredentials(tls_options));

  auto stub = grpc::testing::EchoTestService::NewStub(channel);
  grpc::testing::EchoRequest request;
  grpc::testing::EchoResponse response;
  request.set_message(kMessage);
  ClientContext context;
  context.set_deadline(grpc_timeout_seconds_to_deadline(/*time_s=*/10));
  grpc::Status result = stub->Echo(&context, request, &response);
  if (result.ok()) {
    EXPECT_EQ(response.message(), kMessage);
    if (!expected_key_exchange_group.empty()) {
      std::shared_ptr<const AuthContext> auth_context = context.auth_context();
      EXPECT_NE(auth_context, nullptr);
      if (auth_context != nullptr) {
        std::vector<grpc::string_ref> properties =
            auth_context->FindPropertyValues(
                GRPC_SSL_NEGOTIATED_KEY_EXCHANGE_GROUP_PROPERTY_NAME);
        EXPECT_EQ(properties.size(), 1u);
        if (!properties.empty()) {
          EXPECT_EQ(
              expected_key_exchange_group,
              absl::string_view(properties[0].data(), properties[0].length()));
        }
      }
    }
  }
  return result;
}

// NOLINTNEXTLINE(clang-diagnostic-unused-function)
void DoRpc(const std::string& server_addr,
           const TlsChannelCredentialsOptions& tls_options,
           absl::string_view expected_key_exchange_group = "") {
  grpc::Status result =
      SendRpc(server_addr, tls_options, expected_key_exchange_group);
  EXPECT_TRUE(result.ok()) << "Echo failed: " << result.error_code() << ", "
                           << result.error_message() << ", "
                           << result.error_details();
}

// NOLINTNEXTLINE(clang-diagnostic-unused-function)
void DoRpcAndExpectFailure(const std::string& server_addr,
                           const TlsChannelCredentialsOptions& tls_options,
                           grpc::StatusCode expected_code,
                           const std::string& expected_message_substr = "") {
  std::shared_ptr<Channel> channel =
      grpc::CreateChannel(server_addr, TlsCredentials(tls_options));

  auto stub = grpc::testing::EchoTestService::NewStub(channel);
  grpc::testing::EchoRequest request;
  grpc::testing::EchoResponse response;
  request.set_message(kMessage);
  ClientContext context;
  context.set_deadline(grpc_timeout_seconds_to_deadline(/*time_s=*/10));
  grpc::Status result = stub->Echo(&context, request, &response);
  EXPECT_EQ(result.error_code(), expected_code)
      << "Expected failure with code " << expected_code << ", but got code "
      << result.error_code() << ", message: " << result.error_message();
  if (!expected_message_substr.empty()) {
    EXPECT_NE(result.error_message().find(expected_message_substr),
              std::string::npos)
        << "Expected error message containing '" << expected_message_substr
        << "', got: '" << result.error_message() << "'";
  }
}

// TODO(gregorycooke) - failing with OpenSSL1.0.2
#if OPENSSL_VERSION_NUMBER >= 0x10100000
// How do we test that skipping server certificate verification works as
// expected? Give the server credentials that chain up to a custom CA (that does
// not belong to the default or OS trust store), do not configure the client to
// have this CA in its trust store, and attempt to establish a connection
// between the client and server.
TEST_F(TlsCredentialsTest, SkipServerCertificateVerification) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  server_thread_ = new std::thread([&]() { RunServer(&notification); });
  notification.WaitForNotification();

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(/*check_call_host=*/false);
  tls_options.set_verify_server_certs(/*verify_server_certs=*/false);

  DoRpc(server_addr_, tls_options);
}

TEST_F(TlsCredentialsTest, ExportedKeyingMaterial) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  const std::string kEkmLabel = "test_label";
  constexpr size_t kEkmLength = 32;
  server_thread_ = new std::thread([&]() {
    RunServer(&notification, /*key_exchange_groups=*/nullptr, &kEkmLabel,
              kEkmLength);
  });
  notification.WaitForNotification();

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_verify_server_certs(false);
  tls_options.set_exported_keying_material_options(kEkmLabel, kEkmLength);

  std::shared_ptr<Channel> channel =
      grpc::CreateChannel(server_addr_, TlsCredentials(tls_options));
  auto stub = grpc::testing::EchoTestService::NewStub(channel);
  grpc::testing::EchoRequest request;
  grpc::testing::EchoResponse response;
  request.set_message(kMessage);
  ClientContext context;
  context.set_deadline(grpc_timeout_seconds_to_deadline(/*time_s=*/10));
  grpc::Status result = stub->Echo(&context, request, &response);
  EXPECT_TRUE(result.ok()) << "Echo failed: " << result.error_code() << ", "
                           << result.error_message() << ", "
                           << result.error_details();
  EXPECT_EQ(response.message(), kMessage);

  std::shared_ptr<const AuthContext> client_auth_context =
      context.auth_context();
  ASSERT_NE(client_auth_context, nullptr);
  // Extract EKM from the client AuthContext and verify it's valid and equal
  // to the EKM that the server derives.
  std::vector<grpc::string_ref> client_properties =
      client_auth_context->FindPropertyValues(
          GRPC_SSL_EXPORTED_KEYING_MATERIAL_PROPERTY_NAME);
  ASSERT_EQ(client_properties.size(), 1u);
  EXPECT_EQ(client_properties[0].length(), kEkmLength);
  std::string client_ekm(client_properties[0].data(),
                         client_properties[0].length());

  EXPECT_FALSE(client_ekm.empty());
  // Ensure that implementation doesn't just derive a null-filled buffer.
  EXPECT_THAT(client_ekm, ::testing::Not(::testing::Each('\0')));
  EXPECT_EQ(service_.server_ekm(), client_ekm);
}

// Both peers must configure the same label to derive the same value, so a
// label mismatch must produce different keying material on each side. This
// also ensures the label is actually an input to the derivation.
TEST_F(TlsCredentialsTest, ExportedKeyingMaterialWithDifferentLabelsDiffers) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  const std::string kServerEkmLabel = "server_label";
  const std::string kClientEkmLabel = "client_label";
  constexpr size_t kEkmLength = 32;
  server_thread_ = new std::thread([&]() {
    RunServer(&notification, /*key_exchange_groups=*/nullptr, &kServerEkmLabel,
              kEkmLength);
  });
  notification.WaitForNotification();

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_verify_server_certs(false);
  tls_options.set_exported_keying_material_options(kClientEkmLabel, kEkmLength);

  std::shared_ptr<Channel> channel =
      grpc::CreateChannel(server_addr_, TlsCredentials(tls_options));
  auto stub = grpc::testing::EchoTestService::NewStub(channel);
  grpc::testing::EchoRequest request;
  grpc::testing::EchoResponse response;
  request.set_message(kMessage);
  ClientContext context;
  context.set_deadline(grpc_timeout_seconds_to_deadline(/*time_s=*/10));
  grpc::Status result = stub->Echo(&context, request, &response);
  ASSERT_TRUE(result.ok()) << "Echo failed: " << result.error_code() << ", "
                           << result.error_message() << ", "
                           << result.error_details();

  std::shared_ptr<const AuthContext> client_auth_context =
      context.auth_context();
  ASSERT_NE(client_auth_context, nullptr);
  std::vector<grpc::string_ref> client_properties =
      client_auth_context->FindPropertyValues(
          GRPC_SSL_EXPORTED_KEYING_MATERIAL_PROPERTY_NAME);
  ASSERT_EQ(client_properties.size(), 1u);
  std::string client_ekm(client_properties[0].data(),
                         client_properties[0].length());
  std::string server_ekm = service_.server_ekm();
  ASSERT_EQ(client_ekm.length(), kEkmLength);
  ASSERT_EQ(server_ekm.length(), kEkmLength);
  EXPECT_NE(client_ekm, server_ekm);
}

TEST_F(TlsCredentialsTest, ExportedKeyingMaterialNotConfigured) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  server_thread_ = new std::thread([&]() { RunServer(&notification); });
  notification.WaitForNotification();

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_verify_server_certs(false);
  // Don't set EKM options on tls_options here.

  std::shared_ptr<Channel> channel =
      grpc::CreateChannel(server_addr_, TlsCredentials(tls_options));
  auto stub = grpc::testing::EchoTestService::NewStub(channel);
  grpc::testing::EchoRequest request;
  grpc::testing::EchoResponse response;
  request.set_message(kMessage);
  ClientContext context;
  context.set_deadline(grpc_timeout_seconds_to_deadline(/*time_s=*/10));
  grpc::Status result = stub->Echo(&context, request, &response);
  EXPECT_TRUE(result.ok()) << "Echo failed: " << result.error_code() << ", "
                           << result.error_message() << ", "
                           << result.error_details();
  EXPECT_EQ(response.message(), kMessage);

  // EKM should not be in the client AuthContext since it was not configured
  // in the TlsChannelCredentialsOptions.
  std::shared_ptr<const AuthContext> client_auth_context =
      context.auth_context();
  ASSERT_NE(client_auth_context, nullptr);
  std::vector<grpc::string_ref> client_properties =
      client_auth_context->FindPropertyValues(
          GRPC_SSL_EXPORTED_KEYING_MATERIAL_PROPERTY_NAME);
  EXPECT_TRUE(client_properties.empty());
}

TEST_F(TlsCredentialsTest, ExportedKeyingMaterialDerivationFailureFailsRpc) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  server_thread_ = new std::thread([&]() { RunServer(&notification); });
  notification.WaitForNotification();

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_verify_server_certs(false);
  tls_options.set_min_tls_version(grpc_tls_version::TLS1_3);
  // Under TLS 1.3, the exporter is built on HKDF-Expand, which cannot produce
  // more than 255 * HashLen bytes, so this length is guaranteed to be
  // underivable.
  tls_options.set_exported_keying_material_options("test_label",
                                                   /*length=*/100000);

  // Exporting keying material fails, so the RPC should also fail.
  DoRpcAndExpectFailure(server_addr_, tls_options,
                        grpc::StatusCode::UNAVAILABLE);
}
#endif  // OPENSSL_VERSION_NUMBER >= 0x1100000

#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30500000L
constexpr absl::string_view kCaMldsa44CertPath =
    "test/core/tsi/test_creds/mldsa/ca_mldsa44.pem";
constexpr absl::string_view kServerMldsa44CertPath =
    "test/core/tsi/test_creds/mldsa/server_mldsa44.pem";
constexpr absl::string_view kServerMldsa44KeyPath =
    "test/core/tsi/test_creds/mldsa/server_mldsa44.key";
constexpr absl::string_view kClientMldsa44CertPath =
    "test/core/tsi/test_creds/mldsa/client_mldsa44.pem";
constexpr absl::string_view kClientMldsa44KeyPath =
    "test/core/tsi/test_creds/mldsa/client_mldsa44.key";

constexpr absl::string_view kCaMldsa65CertPath =
    "test/core/tsi/test_creds/mldsa/ca_mldsa65.pem";
constexpr absl::string_view kServerMldsa65CertPath =
    "test/core/tsi/test_creds/mldsa/server_mldsa65.pem";
constexpr absl::string_view kServerMldsa65KeyPath =
    "test/core/tsi/test_creds/mldsa/server_mldsa65.key";
constexpr absl::string_view kClientMldsa65CertPath =
    "test/core/tsi/test_creds/mldsa/client_mldsa65.pem";
constexpr absl::string_view kClientMldsa65KeyPath =
    "test/core/tsi/test_creds/mldsa/client_mldsa65.key";

constexpr absl::string_view kCaMldsa87CertPath =
    "test/core/tsi/test_creds/mldsa/ca_mldsa87.pem";
constexpr absl::string_view kServerMldsa87CertPath =
    "test/core/tsi/test_creds/mldsa/server_mldsa87.pem";
constexpr absl::string_view kServerMldsa87KeyPath =
    "test/core/tsi/test_creds/mldsa/server_mldsa87.key";
constexpr absl::string_view kClientMldsa87CertPath =
    "test/core/tsi/test_creds/mldsa/client_mldsa87.pem";
constexpr absl::string_view kClientMldsa87KeyPath =
    "test/core/tsi/test_creds/mldsa/client_mldsa87.key";
constexpr absl::string_view kServerChainMldsa87CertPath =
    "test/core/tsi/test_creds/mldsa/server_chain_mldsa87.pem";
constexpr absl::string_view kServerChainMldsa87KeyPath =
    "test/core/tsi/test_creds/mldsa/server_chain_mldsa87.key";
constexpr absl::string_view kClientChainMldsa87CertPath =
    "test/core/tsi/test_creds/mldsa/client_chain_mldsa87.pem";
constexpr absl::string_view kClientChainMldsa87KeyPath =
    "test/core/tsi/test_creds/mldsa/client_chain_mldsa87.key";

TEST_F(TlsCredentialsTest, KeyExchangeGroupMlkem) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  const std::vector<grpc_tls_key_exchange_group> key_exchange_groups = {
      GRPC_TLS_GROUP_X25519_MLKEM768};
  server_thread_ = new std::thread(
      [&]() { RunServer(&notification, &key_exchange_groups); });
  notification.WaitForNotification();
  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<KeyExchangeGroupCheckingVerifier>(
          "X25519MLKEM768"));
  tls_options.set_check_call_host(false);
  tls_options.set_key_exchange_groups({GRPC_TLS_GROUP_X25519_MLKEM768});
  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  DoRpc(server_addr_, tls_options,
        /*expected_key_exchange_group=*/"X25519MLKEM768");
}

TEST_F(TlsCredentialsTest, KeyExchangeGroupMlkem1024) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  const std::vector<grpc_tls_key_exchange_group> key_exchange_groups = {
      GRPC_TLS_GROUP_MLKEM1024};
  server_thread_ = new std::thread(
      [&]() { RunServer(&notification, &key_exchange_groups); });
  notification.WaitForNotification();
  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<KeyExchangeGroupCheckingVerifier>(
          "id-alg-ml-kem-1024"));
  tls_options.set_check_call_host(false);
  tls_options.set_key_exchange_groups({GRPC_TLS_GROUP_MLKEM1024});
  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::StaticDataCertificateProvider>(
          root_cert);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  DoRpc(server_addr_, tls_options,
        /*expected_key_exchange_group=*/"id-alg-ml-kem-1024");
}

struct MldsaTestParam {
  std::string test_name;
  std::vector<absl::string_view> ca_cert_paths;
  absl::string_view server_cert_path;
  absl::string_view server_key_path;
  absl::string_view client_cert_path;
  absl::string_view client_key_path;
  std::vector<grpc_tls_signature_algorithm> server_signature_algorithms;
  std::vector<grpc_tls_signature_algorithm> client_signature_algorithms;
};

class TlsMldsaCredentialsTest
    : public TlsCredentialsTest,
      public ::testing::WithParamInterface<std::tuple<MldsaTestParam, bool>> {};

// Note on Mldsa87Chain with MutualTls:
// In TLS 1.3 mTLS, BoringSSL generates two NewSessionTicket messages on the
// server that each embed the client's certificate chain, and defers flushing
// them until the server's first SSL_write call (in the TSI frame protector).
// With a 2-certificate ML-DSA-87 client chain (~15 KB), the two queued session
// tickets (~30 KB) exceed the default 17 KB BIO pair buffer size, causing
// SSL_write to return SSL_ERROR_WANT_WRITE. That case verifies that DoSslWrite,
// SslProtectorProtect, and SslProtectorProtectFlush handle SSL_ERROR_WANT_WRITE
// (TSI_DRAIN_BUFFER) by draining the BIO across multiple flushes rather than
// failing the connection.
TEST_P(TlsMldsaCredentialsTest, HandshakeAndRpc) {
  const MldsaTestParam& param = std::get<0>(GetParam());
  const bool mutual_tls = std::get<1>(GetParam());
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  std::string root_cert;
  for (absl::string_view path : param.ca_cert_paths) {
    absl::StrAppend(&root_cert,
                    grpc_core::testing::GetFileContents(std::string(path)));
  }
  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    std::string server_key =
        grpc_core::testing::GetFileContents(std::string(param.server_key_path));
    std::string server_cert = grpc_core::testing::GetFileContents(
        std::string(param.server_cert_path));
    auto server_certificate_provider =
        std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
    ASSERT_EQ(server_certificate_provider->UpdateRoot(root_cert),
              absl::OkStatus());
    ASSERT_EQ(server_certificate_provider->UpdateIdentityKeyCertPair(
                  std::vector<grpc::experimental::IdentityKeyOrSignerCertPair>{
                      {server_key, server_cert}}),
              absl::OkStatus());
    auto server_options_or =
        grpc::experimental::TlsServerCredentialsOptions::Create(
            server_certificate_provider);
    ASSERT_TRUE(server_options_or.ok());
    grpc::experimental::TlsServerCredentialsOptions server_options =
        *std::move(server_options_or);
    server_options.set_signature_algorithms(param.server_signature_algorithms);
    if (mutual_tls) {
      server_options.set_root_certificate_provider(server_certificate_provider);
      server_options.set_cert_request_type(
          GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
    }
    grpc::ServerBuilder builder;
    builder.AddListeningPort(
        server_addr_, grpc::experimental::TlsServerCredentials(server_options));
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    notification.Notify();
    server_->Wait();
  });
  notification.WaitForNotification();

  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_EQ(client_certificate_provider->UpdateRoot(root_cert),
            absl::OkStatus());
  if (mutual_tls) {
    std::string client_key =
        grpc_core::testing::GetFileContents(std::string(param.client_key_path));
    std::string client_cert = grpc_core::testing::GetFileContents(
        std::string(param.client_cert_path));
    ASSERT_EQ(client_certificate_provider->UpdateIdentityKeyCertPair(
                  std::vector<grpc::experimental::IdentityKeyOrSignerCertPair>{
                      {client_key, client_cert}}),
              absl::OkStatus());
  }

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  if (mutual_tls) {
    tls_options.set_identity_certificate_provider(client_certificate_provider);
  }
  tls_options.set_sni_override("foo.test.google.fr");
  tls_options.set_signature_algorithms(param.client_signature_algorithms);
  DoRpc(server_addr_, tls_options);
}

INSTANTIATE_TEST_SUITE_P(
    TlsMldsaCredentialsTests, TlsMldsaCredentialsTest,
    ::testing::Combine(
        ::testing::Values(
            MldsaTestParam{"Mldsa44",
                           {kCaMldsa44CertPath},
                           kServerMldsa44CertPath,
                           kServerMldsa44KeyPath,
                           kClientMldsa44CertPath,
                           kClientMldsa44KeyPath,
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_44},
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_44}},
            MldsaTestParam{"Mldsa65",
                           {kCaMldsa65CertPath},
                           kServerMldsa65CertPath,
                           kServerMldsa65KeyPath,
                           kClientMldsa65CertPath,
                           kClientMldsa65KeyPath,
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65},
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65}},
            MldsaTestParam{"Mldsa87",
                           {kCaMldsa87CertPath},
                           kServerMldsa87CertPath,
                           kServerMldsa87KeyPath,
                           kClientMldsa87CertPath,
                           kClientMldsa87KeyPath,
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87},
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87}},
            MldsaTestParam{"Mldsa87Chain",
                           {kCaMldsa87CertPath},
                           kServerChainMldsa87CertPath,
                           kServerChainMldsa87KeyPath,
                           kClientChainMldsa87CertPath,
                           kClientChainMldsa87KeyPath,
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87},
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87}},
            MldsaTestParam{"MixedMldsa87ServerAndMldsa44Client",
                           {kCaMldsa87CertPath, kCaMldsa44CertPath},
                           kServerMldsa87CertPath,
                           kServerMldsa87KeyPath,
                           kClientMldsa44CertPath,
                           kClientMldsa44KeyPath,
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256,
                            GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_44,
                            GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87},
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65,
                            GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87,
                            GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_44}},
            MldsaTestParam{"MixedRsaServerAndMldsa65Client",
                           {kCaCertPath, kCaMldsa65CertPath},
                           kServerCertPath,
                           kServerKeyPath,
                           kClientMldsa65CertPath,
                           kClientMldsa65KeyPath,
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87,
                            GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65,
                            GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256},
                           {GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256,
                            GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256,
                            GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65}}),
        ::testing::Bool()),
    [](const ::testing::TestParamInfo<TlsMldsaCredentialsTest::ParamType>&
           info) {
      return absl::StrCat(std::get<0>(info.param).test_name, "_",
                          std::get<1>(info.param) ? "MutualTls" : "Tls");
    });

TEST_F(TlsCredentialsTest, Mldsa65SignatureAlgorithmMismatchFails) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  const std::vector<grpc_tls_signature_algorithm> server_signature_algorithms =
      {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65};
  server_thread_ = new std::thread([&]() {
    RunServer(&notification, /*key_exchange_groups=*/nullptr,
              /*ekm_label=*/nullptr, /*ekm_length=*/0, kCaMldsa65CertPath,
              kServerMldsa65CertPath, kServerMldsa65KeyPath,
              GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE,
              &server_signature_algorithms);
  });
  notification.WaitForNotification();

  std::string root_cert =
      grpc_core::testing::GetFileContents(std::string(kCaMldsa65CertPath));
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_EQ(client_certificate_provider->UpdateRoot(root_cert),
            absl::OkStatus());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  tls_options.set_signature_algorithms(
      {GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256});
  DoRpcAndExpectFailure(server_addr_, tls_options,
                        grpc::StatusCode::UNAVAILABLE);
}

TEST_F(TlsCredentialsTest,
       MixedMldsaCertsClientAlgorithmNotSupportedByServerFails) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  // Server presents an ML-DSA-87 certificate, but its signature algorithm list
  // does not include ML-DSA-44 (used by the client's certificate).
  const std::vector<grpc_tls_signature_algorithm> server_signature_algorithms =
      {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87,
       GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65};
  server_thread_ = new std::thread([&]() {
    RunServer(&notification, /*key_exchange_groups=*/nullptr,
              /*ekm_label=*/nullptr, /*ekm_length=*/0, kCaMldsa44CertPath,
              kServerMldsa87CertPath, kServerMldsa87KeyPath,
              GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY,
              &server_signature_algorithms);
  });
  notification.WaitForNotification();

  std::string root_cert =
      grpc_core::testing::GetFileContents(std::string(kCaMldsa87CertPath));
  std::string client_key =
      grpc_core::testing::GetFileContents(std::string(kClientMldsa44KeyPath));
  std::string client_cert =
      grpc_core::testing::GetFileContents(std::string(kClientMldsa44CertPath));
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_EQ(client_certificate_provider->UpdateRoot(root_cert),
            absl::OkStatus());
  ASSERT_EQ(client_certificate_provider->UpdateIdentityKeyCertPair(
                std::vector<grpc::experimental::IdentityKeyOrSignerCertPair>{
                    {client_key, client_cert}}),
            absl::OkStatus());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_identity_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  tls_options.set_signature_algorithms(
      {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87,
       GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_44});
  DoRpcAndExpectFailure(server_addr_, tls_options,
                        grpc::StatusCode::UNAVAILABLE);
}
#endif  // defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >=
        // 0x30500000L

#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30000000L
TEST_F(TlsCredentialsTest, KeyExchangeGroupX25519) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  const std::vector<grpc_tls_key_exchange_group> key_exchange_groups = {
      GRPC_TLS_GROUP_X25519};
  server_thread_ = new std::thread(
      [&]() { RunServer(&notification, &key_exchange_groups); });
  notification.WaitForNotification();
  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<KeyExchangeGroupCheckingVerifier>(
          "X25519"));
  tls_options.set_check_call_host(false);
  tls_options.set_key_exchange_groups({GRPC_TLS_GROUP_X25519});
  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  DoRpc(server_addr_, tls_options, /*expected_key_exchange_group=*/"X25519");
}

TEST_F(TlsCredentialsTest, KeyExchangeGroupSECP256R1) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  const std::vector<grpc_tls_key_exchange_group> key_exchange_groups = {
      GRPC_TLS_GROUP_SECP256R1};
  server_thread_ = new std::thread(
      [&]() { RunServer(&notification, &key_exchange_groups); });
  notification.WaitForNotification();
  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<KeyExchangeGroupCheckingVerifier>(
          "prime256v1"));
  tls_options.set_check_call_host(false);
  tls_options.set_key_exchange_groups({GRPC_TLS_GROUP_SECP256R1});
  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  DoRpc(server_addr_, tls_options,
        /*expected_key_exchange_group=*/"prime256v1");
}

TEST_F(TlsCredentialsTest, KeyExchangeGroupMismatchFailsWithTestVerifier) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  const std::vector<grpc_tls_key_exchange_group> key_exchange_groups = {
      GRPC_TLS_GROUP_X25519};
  server_thread_ = new std::thread(
      [&]() { RunServer(&notification, &key_exchange_groups); });
  notification.WaitForNotification();
  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<KeyExchangeGroupCheckingVerifier>(
          "prime256v1"));
  tls_options.set_check_call_host(false);
  tls_options.set_key_exchange_groups({GRPC_TLS_GROUP_X25519});
  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  EXPECT_EQ(client_certificate_provider->UpdateRoot(root_cert),
            absl::OkStatus());
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  DoRpcAndExpectFailure(
      server_addr_, tls_options, grpc::StatusCode::UNAVAILABLE,
      "Key exchange group mismatch: expected prime256v1, got X25519");
}
#endif  // defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >=
        // 0x30000000L

// The multi-certificate tests below behave the same with BoringSSL and
// OpenSSL.
TEST_F(TlsCredentialsTest, ServerMultipleCertsSelectFirstPasses) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  std::string sni1_key = grpc_core::testing::GetFileContents(kSni1KeyPath);
  std::string sni1_cert = grpc_core::testing::GetFileContents(kSni1CertPath);
  std::string sni2_key = grpc_core::testing::GetFileContents(kSni2KeyPath);
  std::string sni2_cert = grpc_core::testing::GetFileContents(kSni2CertPath);

  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{sni1_key, sni1_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{sni2_key, sni2_cert}});
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(sni1_cert));
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo");

  grpc::Status status = SendRpc(server_addr_, tls_options);
  EXPECT_TRUE(status.ok()) << "Expected RPC with SNI foo to succeed: "
                           << status.error_code() << ", "
                           << status.error_message();
}

TEST_F(TlsCredentialsTest, ServerMultipleCertsSelectSecondPasses) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  std::string sni1_key = grpc_core::testing::GetFileContents(kSni1KeyPath);
  std::string sni1_cert = grpc_core::testing::GetFileContents(kSni1CertPath);
  std::string sni2_key = grpc_core::testing::GetFileContents(kSni2KeyPath);
  std::string sni2_cert = grpc_core::testing::GetFileContents(kSni2CertPath);

  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{sni1_key, sni1_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{sni2_key, sni2_cert}});
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(sni2_cert));
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("bar");

  grpc::Status status = SendRpc(server_addr_, tls_options);
  EXPECT_TRUE(status.ok()) << "Expected RPC with SNI bar to succeed: "
                           << status.error_code() << ", "
                           << status.error_message();
}

TEST_F(TlsCredentialsTest, ServerMultipleCertsUnmatchedFails) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  std::string sni1_key = grpc_core::testing::GetFileContents(kSni1KeyPath);
  std::string sni1_cert = grpc_core::testing::GetFileContents(kSni1CertPath);
  std::string sni2_key = grpc_core::testing::GetFileContents(kSni2KeyPath);
  std::string sni2_cert = grpc_core::testing::GetFileContents(kSni2CertPath);

  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{sni1_key, sni1_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{sni2_key, sni2_cert}});
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_check_call_host(true);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("unmatched.domain.com");

  grpc::Status status = SendRpc(server_addr_, tls_options);
  EXPECT_FALSE(status.ok()) << "Expected RPC with unmatched SNI to fail";
}

TEST_F(TlsCredentialsTest, ClientSingleValidCertPasses) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    RunServer(&notification,
              GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string valid_client_key =
      grpc_core::testing::GetFileContents(kClientKeyPath);
  std::string valid_client_cert =
      grpc_core::testing::GetFileContents(kClientCertPath);

  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_certificate_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                          valid_client_key, valid_client_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_identity_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");

  grpc::Status status = SendRpc(server_addr_, tls_options);
  EXPECT_TRUE(status.ok()) << "Expected RPC to succeed with valid client cert: "
                           << status.error_code() << ", "
                           << status.error_message();
}

TEST_F(TlsCredentialsTest, ClientSingleBadCertFails) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    RunServer(&notification,
              GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string bad_client_key =
      grpc_core::testing::GetFileContents(kBadClientKeyPath);
  std::string bad_client_cert =
      grpc_core::testing::GetFileContents(kBadClientCertPath);

  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_certificate_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                          bad_client_key, bad_client_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_identity_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");

  grpc::Status status = SendRpc(server_addr_, tls_options);
  EXPECT_FALSE(status.ok()) << "Expected RPC to fail with bad client cert";
}

// The valid ECDSA credential is presented: BoringSSL because it is
// configured first, OpenSSL because the server's default
// signature_algorithms list prefers ECDSA.
TEST_F(TlsCredentialsTest,
       ClientMultipleCertsValidEcdsaFirstBadRsaSecondPasses) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    RunServer(&notification,
              GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string bad_rsa_key =
      grpc_core::testing::GetFileContents(kBadClientKeyPath);
  std::string bad_rsa_cert =
      grpc_core::testing::GetFileContents(kBadClientCertPath);
  std::string valid_ecdsa_key =
      grpc_core::testing::GetFileContents(kClientEcdsaKeyPath);
  std::string valid_ecdsa_cert =
      grpc_core::testing::GetFileContents(kClientEcdsaCertPath);

  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_certificate_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                           valid_ecdsa_key, valid_ecdsa_cert},
                       grpc::experimental::IdentityKeyOrSignerCertPair{
                           bad_rsa_key, bad_rsa_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_identity_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");

  grpc::Status status = SendRpc(server_addr_, tls_options);
  EXPECT_TRUE(status.ok())
      << "Expected RPC to succeed with valid ECDSA client cert: "
      << status.error_code() << ", " << status.error_message();
}

TEST_F(TlsCredentialsTest, ClientMultipleCertsAllInvalidFails) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    RunServer(&notification,
              GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string bad_rsa_key =
      grpc_core::testing::GetFileContents(kBadClientKeyPath);
  std::string bad_rsa_cert =
      grpc_core::testing::GetFileContents(kBadClientCertPath);
  std::string bad_ecdsa_key =
      grpc_core::testing::GetFileContents(kBadClientEcdsaKeyPath);
  std::string bad_ecdsa_cert =
      grpc_core::testing::GetFileContents(kBadClientEcdsaCertPath);

  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_certificate_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                           bad_rsa_key, bad_rsa_cert},
                       grpc::experimental::IdentityKeyOrSignerCertPair{
                           bad_ecdsa_key, bad_ecdsa_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_identity_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");

  grpc::Status status = SendRpc(server_addr_, tls_options);
  EXPECT_FALSE(status.ok()) << "Expected RPC to fail with all invalid certs";
}

TEST_F(TlsCredentialsTest,
       ServerMultipleCertsRsaAndEcdsaConnectWithRsaClientAndEcdsaClient) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{server_rsa_key,
                                                         server_rsa_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{server_ecdsa_key,
                                                         server_ecdsa_cert}},
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);

  // 1. Connect with client containing ONLY an RSA cert.
  {
    std::string client_rsa_key =
        grpc_core::testing::GetFileContents(kClientKeyPath);
    std::string client_rsa_cert =
        grpc_core::testing::GetFileContents(kClientCertPath);
    auto rsa_client_cert_provider =
        std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
    ASSERT_TRUE(rsa_client_cert_provider->UpdateRoot(root_cert).ok());
    ASSERT_TRUE(rsa_client_cert_provider
                    ->UpdateIdentityKeyCertPair(
                        {grpc::experimental::IdentityKeyOrSignerCertPair{
                            client_rsa_key, client_rsa_cert}})
                    .ok());

    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(rsa_client_cert_provider);
    tls_options.set_identity_certificate_provider(rsa_client_cert_provider);
    tls_options.set_sni_override("foo.test.google.fr");

    grpc::Status status = SendRpc(server_addr_, tls_options);
    EXPECT_TRUE(status.ok())
        << "Expected RPC to succeed with RSA client cert: "
        << status.error_code() << ", " << status.error_message();
  }

  // 2. Connect with client containing ONLY an ECDSA cert.
  {
    std::string client_ecdsa_key =
        grpc_core::testing::GetFileContents(kClientEcdsaKeyPath);
    std::string client_ecdsa_cert =
        grpc_core::testing::GetFileContents(kClientEcdsaCertPath);
    auto ecdsa_client_cert_provider =
        std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
    ASSERT_TRUE(ecdsa_client_cert_provider->UpdateRoot(root_cert).ok());
    ASSERT_TRUE(ecdsa_client_cert_provider
                    ->UpdateIdentityKeyCertPair(
                        {grpc::experimental::IdentityKeyOrSignerCertPair{
                            client_ecdsa_key, client_ecdsa_cert}})
                    .ok());

    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(ecdsa_client_cert_provider);
    tls_options.set_identity_certificate_provider(ecdsa_client_cert_provider);
    tls_options.set_sni_override("foo.test.google.fr");

    grpc::Status status = SendRpc(server_addr_, tls_options);
    EXPECT_TRUE(status.ok())
        << "Expected RPC to succeed with ECDSA client cert: "
        << status.error_code() << ", " << status.error_message();
  }
}

TEST_F(TlsCredentialsTest,
       ServerMultipleCertsClientSigalgsFiltersToSecondCert) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(&notification,
                               {grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_rsa_key, server_rsa_cert},
                                grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_ecdsa_key, server_ecdsa_cert}});
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  // Client allows only ECDSA -> server skips RSA (1st) and presents ECDSA
  // (2nd).
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_ecdsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256});
    DoRpc(server_addr_, tls_options);
  }

  // Client allows only RSA -> server presents RSA (1st).
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_rsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256});
    DoRpc(server_addr_, tls_options);
  }

  // Client allows an algorithm matching neither cert -> handshake fails.
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP384R1_SHA384});
    DoRpcAndExpectFailure(server_addr_, tls_options,
                          grpc::StatusCode::UNAVAILABLE);
  }
}

TEST_F(TlsCredentialsTest, ServerMultipleCertsLocalSigalgsFiltersToSecondCert) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  // Server configures [RSA, ECDSA] but restricts its own signature_algorithms
  // to ECDSA only. Server must skip RSA and select ECDSA even when the client
  // supports both.
  const std::vector<grpc_tls_signature_algorithm> server_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(&notification,
                               {grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_rsa_key, server_rsa_cert},
                                grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_ecdsa_key, server_ecdsa_cert}},
                               GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE,
                               &server_sigalgs);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
          server_ecdsa_cert));
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");

  DoRpc(server_addr_, tls_options);
}

TEST_F(TlsCredentialsTest,
       ClientMultipleCertsServerSigalgsFiltersToSecondCert) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  auto captured_client_cert = std::make_shared<CapturedPeerCert>();
  const std::vector<grpc_tls_signature_algorithm> ecdsa_only_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{server_rsa_key,
                                                         server_rsa_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{server_ecdsa_key,
                                                         server_ecdsa_cert}},
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY,
        &ecdsa_only_sigalgs,
        ExternalCertificateVerifier::Create<PeerCertCapturingVerifier>(
            captured_client_cert));
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string client_rsa_key =
      grpc_core::testing::GetFileContents(kClientKeyPath);
  std::string client_rsa_cert =
      grpc_core::testing::GetFileContents(kClientCertPath);
  std::string client_ecdsa_key =
      grpc_core::testing::GetFileContents(kClientEcdsaKeyPath);
  std::string client_ecdsa_cert =
      grpc_core::testing::GetFileContents(kClientEcdsaCertPath);

  // Client configures [RSA, ECDSA], server only accepts ECDSA -> client skips
  // RSA (1st) and presents ECDSA (2nd).
  auto client_cert_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_cert_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_cert_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_rsa_key, client_rsa_cert},
                       grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_ecdsa_key, client_ecdsa_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_cert_provider);
  tls_options.set_identity_certificate_provider(client_cert_provider);
  tls_options.set_sni_override("foo.test.google.fr");

  DoRpc(server_addr_, tls_options);
  EXPECT_EQ(StripTrailingNewlines(captured_client_cert->Get()),
            StripTrailingNewlines(client_ecdsa_cert));
}

TEST_F(TlsCredentialsTest, ClientMultipleCertsLocalSigalgsFiltersToSecondCert) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  auto captured_client_cert = std::make_shared<CapturedPeerCert>();
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{server_rsa_key,
                                                         server_rsa_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{server_ecdsa_key,
                                                         server_ecdsa_cert}},
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY,
        /*signature_algorithms=*/nullptr,
        ExternalCertificateVerifier::Create<PeerCertCapturingVerifier>(
            captured_client_cert));
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string client_rsa_key =
      grpc_core::testing::GetFileContents(kClientKeyPath);
  std::string client_rsa_cert =
      grpc_core::testing::GetFileContents(kClientCertPath);
  std::string client_ecdsa_key =
      grpc_core::testing::GetFileContents(kClientEcdsaKeyPath);
  std::string client_ecdsa_cert =
      grpc_core::testing::GetFileContents(kClientEcdsaCertPath);

  // Client configures [RSA, ECDSA] but restricts its own signature_algorithms
  // to ECDSA only -> client skips RSA (1st) and presents ECDSA (2nd).
  auto client_cert_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_cert_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_cert_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_rsa_key, client_rsa_cert},
                       grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_ecdsa_key, client_ecdsa_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_cert_provider);
  tls_options.set_identity_certificate_provider(client_cert_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  tls_options.set_signature_algorithms(
      {GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256});

  DoRpc(server_addr_, tls_options);
  EXPECT_EQ(StripTrailingNewlines(captured_client_cert->Get()),
            StripTrailingNewlines(client_ecdsa_cert));
}

// OpenSSL keeps only the first configured certificate of each public key type,
// and BoringSSL selects the first compatible credential in configuration order,
// so with two certificates of the same key type the first one always wins.
TEST_F(TlsCredentialsTest, ClientMultipleCertsSameKeyTypeFirstWins) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  server_thread_ = new std::thread([&]() {
    RunServer(&notification,
              GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string valid_rsa_key =
      grpc_core::testing::GetFileContents(kClientKeyPath);
  std::string valid_rsa_cert =
      grpc_core::testing::GetFileContents(kClientCertPath);
  std::string bad_rsa_key =
      grpc_core::testing::GetFileContents(kBadClientKeyPath);
  std::string bad_rsa_cert =
      grpc_core::testing::GetFileContents(kBadClientCertPath);

  // [valid RSA, untrusted RSA] -> the valid certificate is presented.
  {
    auto client_cert_provider =
        std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
    ASSERT_TRUE(client_cert_provider->UpdateRoot(root_cert).ok());
    ASSERT_TRUE(client_cert_provider
                    ->UpdateIdentityKeyCertPair(
                        {grpc::experimental::IdentityKeyOrSignerCertPair{
                             valid_rsa_key, valid_rsa_cert},
                         grpc::experimental::IdentityKeyOrSignerCertPair{
                             bad_rsa_key, bad_rsa_cert}})
                    .ok());
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_cert_provider);
    tls_options.set_identity_certificate_provider(client_cert_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    DoRpc(server_addr_, tls_options);
  }

  // [untrusted RSA, valid RSA] -> the untrusted certificate is presented.
  {
    auto client_cert_provider =
        std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
    ASSERT_TRUE(client_cert_provider->UpdateRoot(root_cert).ok());
    ASSERT_TRUE(client_cert_provider
                    ->UpdateIdentityKeyCertPair(
                        {grpc::experimental::IdentityKeyOrSignerCertPair{
                             bad_rsa_key, bad_rsa_cert},
                         grpc::experimental::IdentityKeyOrSignerCertPair{
                             valid_rsa_key, valid_rsa_cert}})
                    .ok());
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_cert_provider);
    tls_options.set_identity_certificate_provider(client_cert_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    grpc::Status status = SendRpc(server_addr_, tls_options);
    EXPECT_FALSE(status.ok())
        << "Expected RPC to fail when the untrusted cert is configured first";
  }
}
#if defined(OPENSSL_IS_BORINGSSL)
// BoringSSL evaluates configured credentials in configuration order and
// selects the first mutually-compatible credential, treating the peer's
// signature_algorithms list as an unordered allowlist.
TEST_F(TlsCredentialsTest,
       ServerMultipleCertsConfigOrderRsaFirstWinsOverClientSigalgs) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  // Both peers list ECDSA before RSA in signature_algorithms, but server
  // configures [RSA, ECDSA]. BoringSSL selects RSA (configuration order).
  const std::vector<grpc_tls_signature_algorithm> ecdsa_first_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256,
      GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(&notification,
                               {grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_rsa_key, server_rsa_cert},
                                grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_ecdsa_key, server_ecdsa_cert}},
                               GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE,
                               &ecdsa_first_sigalgs);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
          server_rsa_cert));
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  tls_options.set_signature_algorithms(ecdsa_first_sigalgs);

  DoRpc(server_addr_, tls_options);
}

TEST_F(TlsCredentialsTest,
       ServerMultipleCertsConfigOrderEcdsaFirstWinsOverClientSigalgs) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  // Both peers list RSA before ECDSA in signature_algorithms, but server
  // configures [ECDSA, RSA]. BoringSSL selects ECDSA (configuration order).
  const std::vector<grpc_tls_signature_algorithm> rsa_first_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256,
      GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(&notification,
                               {grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_ecdsa_key, server_ecdsa_cert},
                                grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_rsa_key, server_rsa_cert}},
                               GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE,
                               &rsa_first_sigalgs);
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
          server_ecdsa_cert));
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_certificate_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  tls_options.set_signature_algorithms(rsa_first_sigalgs);

  DoRpc(server_addr_, tls_options);
}

TEST_F(TlsCredentialsTest,
       ServerMultipleCertsMldsaFirstConfigOrderAndRsaFallback) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string root_cert = absl::StrCat(
      grpc_core::testing::GetFileContents(kCaCertPath),
      grpc_core::testing::GetFileContents(std::string(kCaMldsa65CertPath)));
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_mldsa_key =
      grpc_core::testing::GetFileContents(std::string(kServerMldsa65KeyPath));
  std::string server_mldsa_cert =
      grpc_core::testing::GetFileContents(std::string(kServerMldsa65CertPath));

  const std::vector<grpc_tls_signature_algorithm> server_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65,
      GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(&notification,
                               {grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_mldsa_key, server_mldsa_cert},
                                grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_rsa_key, server_rsa_cert}},
                               GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE,
                               &server_sigalgs,
                               /*certificate_verifier=*/nullptr, root_cert);
  });
  notification.WaitForNotification();

  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  // Client supports both RSA and ML-DSA-65 (even listing RSA first) ->
  // BoringSSL selects ML-DSA-65 because it is first in server config order.
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_mldsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256,
         GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65});
    DoRpc(server_addr_, tls_options);
  }

  // Client omits ML-DSA-65 (classical-only / opt-out) -> server falls back to
  // RSA.
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_rsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256});
    DoRpc(server_addr_, tls_options);
  }
}

TEST_F(TlsCredentialsTest,
       ServerMultipleCertsRsaFirstConfigOrderAndMldsaFallback) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string root_cert = absl::StrCat(
      grpc_core::testing::GetFileContents(kCaCertPath),
      grpc_core::testing::GetFileContents(std::string(kCaMldsa65CertPath)));
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_mldsa_key =
      grpc_core::testing::GetFileContents(std::string(kServerMldsa65KeyPath));
  std::string server_mldsa_cert =
      grpc_core::testing::GetFileContents(std::string(kServerMldsa65CertPath));

  const std::vector<grpc_tls_signature_algorithm> server_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65,
      GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(&notification,
                               {grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_rsa_key, server_rsa_cert},
                                grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_mldsa_key, server_mldsa_cert}},
                               GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE,
                               &server_sigalgs,
                               /*certificate_verifier=*/nullptr, root_cert);
  });
  notification.WaitForNotification();

  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  // Client supports both ML-DSA-65 and RSA (listing ML-DSA-65 first) ->
  // BoringSSL selects RSA because it is first in server config order.
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_rsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65,
         GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256});
    DoRpc(server_addr_, tls_options);
  }

  // Client allows only ML-DSA-65 -> server selects ML-DSA-65 (2nd cert).
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_mldsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65});
    DoRpc(server_addr_, tls_options);
  }
}

TEST_F(TlsCredentialsTest,
       ClientMultipleCertsConfigOrderRsaFirstWinsOverServerSigalgs) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  auto captured_client_cert = std::make_shared<CapturedPeerCert>();
  // Both peers list ECDSA before RSA in signature_algorithms, but client
  // configures [RSA, ECDSA]. BoringSSL selects RSA (configuration order).
  const std::vector<grpc_tls_signature_algorithm> ecdsa_first_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256,
      GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{server_rsa_key,
                                                         server_rsa_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{server_ecdsa_key,
                                                         server_ecdsa_cert}},
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY,
        &ecdsa_first_sigalgs,
        ExternalCertificateVerifier::Create<PeerCertCapturingVerifier>(
            captured_client_cert));
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string client_rsa_key =
      grpc_core::testing::GetFileContents(kClientKeyPath);
  std::string client_rsa_cert =
      grpc_core::testing::GetFileContents(kClientCertPath);
  std::string client_ecdsa_key =
      grpc_core::testing::GetFileContents(kClientEcdsaKeyPath);
  std::string client_ecdsa_cert =
      grpc_core::testing::GetFileContents(kClientEcdsaCertPath);

  auto client_cert_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_cert_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_cert_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_rsa_key, client_rsa_cert},
                       grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_ecdsa_key, client_ecdsa_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_cert_provider);
  tls_options.set_identity_certificate_provider(client_cert_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  tls_options.set_signature_algorithms(ecdsa_first_sigalgs);

  DoRpc(server_addr_, tls_options);
  EXPECT_EQ(StripTrailingNewlines(captured_client_cert->Get()),
            StripTrailingNewlines(client_rsa_cert));
}

TEST_F(TlsCredentialsTest,
       ClientMultipleCertsConfigOrderEcdsaFirstWinsOverServerSigalgs) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  auto captured_client_cert = std::make_shared<CapturedPeerCert>();
  // Both peers list RSA before ECDSA in signature_algorithms, but client
  // configures [ECDSA, RSA]. BoringSSL selects ECDSA (configuration order).
  const std::vector<grpc_tls_signature_algorithm> rsa_first_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256,
      GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{server_rsa_key,
                                                         server_rsa_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{server_ecdsa_key,
                                                         server_ecdsa_cert}},
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY,
        &rsa_first_sigalgs,
        ExternalCertificateVerifier::Create<PeerCertCapturingVerifier>(
            captured_client_cert));
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string client_rsa_key =
      grpc_core::testing::GetFileContents(kClientKeyPath);
  std::string client_rsa_cert =
      grpc_core::testing::GetFileContents(kClientCertPath);
  std::string client_ecdsa_key =
      grpc_core::testing::GetFileContents(kClientEcdsaKeyPath);
  std::string client_ecdsa_cert =
      grpc_core::testing::GetFileContents(kClientEcdsaCertPath);

  auto client_cert_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_cert_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_cert_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_ecdsa_key, client_ecdsa_cert},
                       grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_rsa_key, client_rsa_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_cert_provider);
  tls_options.set_identity_certificate_provider(client_cert_provider);
  tls_options.set_sni_override("foo.test.google.fr");
  tls_options.set_signature_algorithms(rsa_first_sigalgs);

  DoRpc(server_addr_, tls_options);
  EXPECT_EQ(StripTrailingNewlines(captured_client_cert->Get()),
            StripTrailingNewlines(client_ecdsa_cert));
}
#endif  // OPENSSL_IS_BORINGSSL

#if !defined(OPENSSL_IS_BORINGSSL)
// When built with OpenSSL, configured certificate order is not preserved
// across public key types. OpenSSL instead selects the certificate matching the
// earliest mutually-supported entry in the peer's signature_algorithms list.
TEST_F(TlsCredentialsTest,
       ServerMultipleCertsOpenSslSelectsByClientSigalgsOrder) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(&notification,
                               {grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_rsa_key, server_rsa_cert},
                                grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_ecdsa_key, server_ecdsa_cert}});
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  // Client lists ECDSA first -> ECDSA, even though RSA is configured first.
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_ecdsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256,
         GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256});
    DoRpc(server_addr_, tls_options);
  }

  // Client lists RSA first -> RSA.
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_rsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256,
         GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256});
    DoRpc(server_addr_, tls_options);
  }
}

TEST_F(TlsCredentialsTest, ServerMultipleCertsOpenSslIgnoresConfigOrder) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  // Same as above, but with the server configuration order reversed.
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(&notification,
                               {grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_ecdsa_key, server_ecdsa_cert},
                                grpc::experimental::IdentityKeyOrSignerCertPair{
                                    server_rsa_key, server_rsa_cert}});
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  auto client_certificate_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_certificate_provider->UpdateRoot(root_cert).ok());

  // Client lists RSA first -> RSA, even though ECDSA is configured first.
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_rsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256,
         GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256});
    DoRpc(server_addr_, tls_options);
  }

  // Client lists ECDSA first -> ECDSA.
  {
    TlsChannelCredentialsOptions tls_options;
    tls_options.set_certificate_verifier(
        ExternalCertificateVerifier::Create<PeerCertCheckingVerifier>(
            server_ecdsa_cert));
    tls_options.set_check_call_host(false);
    tls_options.set_root_certificate_provider(client_certificate_provider);
    tls_options.set_sni_override("foo.test.google.fr");
    tls_options.set_signature_algorithms(
        {GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256,
         GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256});
    DoRpc(server_addr_, tls_options);
  }
}

TEST_F(TlsCredentialsTest,
       ClientMultipleCertsOpenSslSelectsRsaByServerSigalgsOrder) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  auto captured_client_cert = std::make_shared<CapturedPeerCert>();
  // The server's CertificateRequest lists RSA before ECDSA.
  const std::vector<grpc_tls_signature_algorithm> rsa_first_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256,
      GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{server_rsa_key,
                                                         server_rsa_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{server_ecdsa_key,
                                                         server_ecdsa_cert}},
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY,
        &rsa_first_sigalgs,
        ExternalCertificateVerifier::Create<PeerCertCapturingVerifier>(
            captured_client_cert));
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string client_rsa_key =
      grpc_core::testing::GetFileContents(kClientKeyPath);
  std::string client_rsa_cert =
      grpc_core::testing::GetFileContents(kClientCertPath);
  std::string client_ecdsa_key =
      grpc_core::testing::GetFileContents(kClientEcdsaKeyPath);
  std::string client_ecdsa_cert =
      grpc_core::testing::GetFileContents(kClientEcdsaCertPath);

  // Client configures [ECDSA, RSA] -> OpenSSL presents RSA.
  auto client_cert_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_cert_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_cert_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_ecdsa_key, client_ecdsa_cert},
                       grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_rsa_key, client_rsa_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_cert_provider);
  tls_options.set_identity_certificate_provider(client_cert_provider);
  tls_options.set_sni_override("foo.test.google.fr");

  DoRpc(server_addr_, tls_options);
  EXPECT_EQ(StripTrailingNewlines(captured_client_cert->Get()),
            StripTrailingNewlines(client_rsa_cert));
}

TEST_F(TlsCredentialsTest,
       ClientMultipleCertsOpenSslSelectsEcdsaByServerSigalgsOrder) {
  server_addr_ = absl::StrCat("localhost:",
                              std::to_string(grpc_pick_unused_port_or_die()));
  absl::Notification notification;
  std::string server_rsa_key =
      grpc_core::testing::GetFileContents(kServerKeyPath);
  std::string server_rsa_cert =
      grpc_core::testing::GetFileContents(kServerCertPath);
  std::string server_ecdsa_key =
      grpc_core::testing::GetFileContents(kServerEcdsaKeyPath);
  std::string server_ecdsa_cert =
      grpc_core::testing::GetFileContents(kServerEcdsaCertPath);

  auto captured_client_cert = std::make_shared<CapturedPeerCert>();
  // The server's CertificateRequest lists ECDSA before RSA.
  const std::vector<grpc_tls_signature_algorithm> ecdsa_first_sigalgs = {
      GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256,
      GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256};
  server_thread_ = new std::thread([&]() {
    RunServerWithMultipleCerts(
        &notification,
        {grpc::experimental::IdentityKeyOrSignerCertPair{server_rsa_key,
                                                         server_rsa_cert},
         grpc::experimental::IdentityKeyOrSignerCertPair{server_ecdsa_key,
                                                         server_ecdsa_cert}},
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY,
        &ecdsa_first_sigalgs,
        ExternalCertificateVerifier::Create<PeerCertCapturingVerifier>(
            captured_client_cert));
  });
  notification.WaitForNotification();

  std::string root_cert = grpc_core::testing::GetFileContents(kCaCertPath);
  std::string client_rsa_key =
      grpc_core::testing::GetFileContents(kClientKeyPath);
  std::string client_rsa_cert =
      grpc_core::testing::GetFileContents(kClientCertPath);
  std::string client_ecdsa_key =
      grpc_core::testing::GetFileContents(kClientEcdsaKeyPath);
  std::string client_ecdsa_cert =
      grpc_core::testing::GetFileContents(kClientEcdsaCertPath);

  // Client configures [RSA, ECDSA] -> OpenSSL presents ECDSA.
  auto client_cert_provider =
      std::make_shared<grpc::experimental::InMemoryCertificateProvider>();
  ASSERT_TRUE(client_cert_provider->UpdateRoot(root_cert).ok());
  ASSERT_TRUE(client_cert_provider
                  ->UpdateIdentityKeyCertPair(
                      {grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_rsa_key, client_rsa_cert},
                       grpc::experimental::IdentityKeyOrSignerCertPair{
                           client_ecdsa_key, client_ecdsa_cert}})
                  .ok());

  TlsChannelCredentialsOptions tls_options;
  tls_options.set_certificate_verifier(
      ExternalCertificateVerifier::Create<NoOpCertificateVerifier>());
  tls_options.set_check_call_host(false);
  tls_options.set_root_certificate_provider(client_cert_provider);
  tls_options.set_identity_certificate_provider(client_cert_provider);
  tls_options.set_sni_override("foo.test.google.fr");

  DoRpc(server_addr_, tls_options);
  EXPECT_EQ(StripTrailingNewlines(captured_client_cert->Get()),
            StripTrailingNewlines(client_ecdsa_cert));
}
#endif  // !defined(OPENSSL_IS_BORINGSSL)

}  // namespace
}  // namespace testing
}  // namespace grpc

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  int ret = RUN_ALL_TESTS();
  return ret;
}

//
//
// Copyright 2018 gRPC authors.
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

#include "src/core/credentials/transport/tls/tls_security_connector.h"

#include <grpc/credentials.h>
#include <grpc/support/alloc.h>
#include <grpc/support/string_util.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "src/core/config/config_vars.h"
#include "src/core/credentials/transport/tls/grpc_tls_certificate_provider.h"
#include "src/core/credentials/transport/tls/grpc_tls_credentials_options.h"
#include "src/core/credentials/transport/tls/tls_credentials.h"
#include "src/core/credentials/transport/tls/tls_handshaker_factory_manager.h"
#include "src/core/handshaker/handshaker.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/transport/auth_context.h"
#include "src/core/tsi/ssl/session_cache/ssl_session_cache.h"
#include "src/core/tsi/transport_security.h"
#include "src/core/util/crash.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/sync.h"
#include "src/core/util/unique_type_name.h"
#include "test/core/test_util/test_call_creds.h"
#include "test/core/test_util/test_config.h"
#include "test/core/test_util/tls_utils.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#define CA_CERT_PATH "src/core/tsi/test_creds/ca.pem"
#define CLIENT_CERT_PATH "src/core/tsi/test_creds/multi-domain.pem"
#define SERVER_CERT_PATH_0 "src/core/tsi/test_creds/server0.pem"
#define SERVER_KEY_PATH_0 "src/core/tsi/test_creds/server0.key"
#define SERVER_CERT_PATH_1 "src/core/tsi/test_creds/server1.pem"
#define SERVER_KEY_PATH_1 "src/core/tsi/test_creds/server1.key"

namespace grpc_core {
namespace testing {

constexpr const char* kRootCertName = "root_cert_name";
constexpr const char* kIdentityCertName = "identity_cert_name";
constexpr const char* kErrorMessage = "error_message";
constexpr const char* kTargetName = "foo.bar.com:443";
constexpr absl::string_view kSpiffeBundlePath0 =
    "test/core/credentials/transport/tls/test_data/spiffe/"
    "client_spiffebundle.json";
constexpr absl::string_view kSpiffeBundlePath1 =
    "test/core/credentials/transport/tls/test_data/spiffe/test_bundles/"
    "spiffebundle2.json";

class TlsSecurityConnectorTest : public ::testing::Test {
 protected:
  TlsSecurityConnectorTest() {}

  void SetUp() override {
    root_cert_1_ = std::make_shared<tsi::RootCertInfo>(
        testing::GetFileContents(CA_CERT_PATH));
    root_cert_0_ = std::make_shared<tsi::RootCertInfo>(
        testing::GetFileContents(CLIENT_CERT_PATH));
    identity_pairs_1_.emplace_back(
        testing::GetFileContents(SERVER_KEY_PATH_1),
        testing::GetFileContents(SERVER_CERT_PATH_1));
    identity_pairs_0_.emplace_back(
        testing::GetFileContents(SERVER_KEY_PATH_0),
        testing::GetFileContents(SERVER_CERT_PATH_0));
    auto map0 = SpiffeBundleMap::FromFile(kSpiffeBundlePath0);
    GRPC_CHECK(map0.ok());
    spiffe_bundle_map_0_ =
        std::make_shared<tsi::RootCertInfo>(std::move(*map0));
    auto map1 = SpiffeBundleMap::FromFile(kSpiffeBundlePath1);
    GRPC_CHECK(map1.ok());
    spiffe_bundle_map_1_ =
        std::make_shared<tsi::RootCertInfo>(std::move(*map1));
  }

  static void VerifyExpectedErrorCallback(void* arg, grpc_error_handle error) {
    const char* expected_error_msg = static_cast<const char*>(arg);
    if (expected_error_msg == nullptr) {
      EXPECT_EQ(error, absl::OkStatus());
    } else {
      EXPECT_EQ(error.message(), expected_error_msg);
    }
  }

  static tsi_peer MakePeerWithAlpnAndProperty(const char* property_name,
                                              absl::string_view value) {
    tsi_peer peer;
    GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
    GRPC_CHECK(tsi_construct_string_peer_property(
                   TSI_SSL_ALPN_SELECTED_PROTOCOL, "h2", strlen("h2"),
                   &peer.properties[0]) == TSI_OK);
    GRPC_CHECK(tsi_construct_string_peer_property(
                   property_name, value.data(), value.size(),
                   &peer.properties[1]) == TSI_OK);
    return peer;
  }

  std::shared_ptr<tsi::RootCertInfo> root_cert_1_;
  std::shared_ptr<tsi::RootCertInfo> root_cert_0_;
  PemKeyCertPairList identity_pairs_1_;
  PemKeyCertPairList identity_pairs_0_;
  std::shared_ptr<tsi::RootCertInfo> spiffe_bundle_map_0_;
  std::shared_ptr<tsi::RootCertInfo> spiffe_bundle_map_1_;
  HostNameCertificateVerifier hostname_certificate_verifier_;
};

class TlsTestCertificateProvider : public grpc_tls_certificate_provider {
 public:
  explicit TlsTestCertificateProvider(
      RefCountedPtr<grpc_tls_certificate_distributor> distributor)
      : distributor_(std::move(distributor)) {}
  ~TlsTestCertificateProvider() override {}
  RefCountedPtr<grpc_tls_certificate_distributor> distributor() const override {
    return distributor_;
  }

  UniqueTypeName type() const override {
    static UniqueTypeName::Factory kFactory("tls_test");
    return kFactory.Create();
  }

 private:
  int CompareImpl(const grpc_tls_certificate_provider* other) const override {
    // TODO(yashykt): Maybe do something better here.
    return QsortCompare(static_cast<const grpc_tls_certificate_provider*>(this),
                        other);
  }

  RefCountedPtr<grpc_tls_certificate_distributor> distributor_;
};

//
// Tests for Certificate Providers in ChannelSecurityConnector.
//

TEST_F(TlsSecurityConnectorTest,
       RootAndIdentityCertsObtainedWhenCreateChannelSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  distributor->SetKeyMaterials(kRootCertName, root_cert_1_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_1_);
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_1_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_1_);
}

TEST_F(TlsSecurityConnectorTest,
       SystemRootsWhenCreateChannelSecurityConnector) {
  // Create options watching for no certificates.
  RefCountedPtr<grpc_tls_credentials_options> root_options =
      MakeRefCounted<grpc_tls_credentials_options>();
  RefCountedPtr<TlsCredentials> root_credential =
      MakeRefCounted<TlsCredentials>(root_options);
  ChannelArgs root_new_args;
  RefCountedPtr<grpc_channel_security_connector> root_connector =
      root_credential->create_security_connector(nullptr, "some_target",
                                                 &root_new_args);
  EXPECT_NE(root_connector, nullptr);
  TlsChannelSecurityConnector* tls_root_connector =
      static_cast<TlsChannelSecurityConnector*>(root_connector.get());
  EXPECT_NE(tls_root_connector->ClientHandshakerFactoryForTesting(), nullptr);
}

TEST_F(TlsSecurityConnectorTest,
       SystemRootsAndIdentityCertsObtainedWhenCreateChannelSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  // Create options only watching for identity certificates.
  RefCountedPtr<grpc_tls_credentials_options> root_options =
      MakeRefCounted<grpc_tls_credentials_options>();
  root_options->set_identity_certificate_provider(std::move(provider));
  root_options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsCredentials> root_credential =
      MakeRefCounted<TlsCredentials>(root_options);
  ChannelArgs root_new_args;
  RefCountedPtr<grpc_channel_security_connector> root_connector =
      root_credential->create_security_connector(nullptr, "some_target",
                                                 &root_new_args);
  EXPECT_NE(root_connector, nullptr);
  TlsChannelSecurityConnector* tls_root_connector =
      static_cast<TlsChannelSecurityConnector*>(root_connector.get());
  EXPECT_NE(tls_root_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_root_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  // If we have a root update, we shouldn't receive them in security connector,
  // since we claimed to use default system roots.
  distributor->SetKeyMaterials(kRootCertName, root_cert_1_, std::nullopt);
  EXPECT_NE(tls_root_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_NE(tls_root_connector->RootCertInfoForTesting(), root_cert_1_);
}

TEST_F(TlsSecurityConnectorTest,
       RootCertsObtainedWhenCreateChannelSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  // Create options only watching for root certificates.
  RefCountedPtr<grpc_tls_credentials_options> root_options =
      MakeRefCounted<grpc_tls_credentials_options>();
  root_options->set_root_certificate_provider(std::move(provider));
  root_options->set_root_cert_name(kRootCertName);
  RefCountedPtr<TlsCredentials> root_credential =
      MakeRefCounted<TlsCredentials>(root_options);
  ChannelArgs root_new_args;
  RefCountedPtr<grpc_channel_security_connector> root_connector =
      root_credential->create_security_connector(nullptr, "some_target",
                                                 &root_new_args);
  EXPECT_NE(root_connector, nullptr);
  TlsChannelSecurityConnector* tls_root_connector =
      static_cast<TlsChannelSecurityConnector*>(root_connector.get());
  EXPECT_NE(tls_root_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_root_connector->RootCertInfoForTesting(), root_cert_0_);
  distributor->SetKeyMaterials(kRootCertName, root_cert_1_, std::nullopt);
  EXPECT_NE(tls_root_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_root_connector->RootCertInfoForTesting(), root_cert_1_);
}

TEST_F(TlsSecurityConnectorTest,
       CertPartiallyObtainedWhenCreateChannelSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  // Registered the options watching both certs, but only root certs are
  // available at distributor right now.
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  // The client_handshaker_factory_ shouldn't be updated.
  EXPECT_EQ(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  // After updating the root certs, the client_handshaker_factory_ should be
  // updated.
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
}

TEST_F(TlsSecurityConnectorTest,
       DistributorHasErrorForChannelSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  // Calling SetErrorForCert on distributor shouldn't invalidate the previous
  // valid credentials.
  distributor->SetErrorForCert(kRootCertName, GRPC_ERROR_CREATE(kErrorMessage),
                               std::nullopt);
  distributor->SetErrorForCert(kIdentityCertName, std::nullopt,
                               GRPC_ERROR_CREATE(kErrorMessage));
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
}

TEST_F(TlsSecurityConnectorTest,
       CreateChannelSecurityConnectorFailNoTargetName) {
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, nullptr, &new_args);
  EXPECT_EQ(connector, nullptr);
}

TEST_F(TlsSecurityConnectorTest,
       CreateChannelSecurityConnectorFailNoCredentials) {
  auto connector =
      TlsChannelSecurityConnector::CreateTlsChannelSecurityConnector(
          nullptr, MakeRefCounted<grpc_tls_credentials_options>(), nullptr,
          kTargetName, nullptr, nullptr);
  EXPECT_EQ(connector, nullptr);
}

TEST_F(TlsSecurityConnectorTest, CreateChannelSecurityConnectorFailNoOptions) {
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  auto connector =
      TlsChannelSecurityConnector::CreateTlsChannelSecurityConnector(
          credential, nullptr, nullptr, kTargetName, nullptr, nullptr);
  EXPECT_EQ(connector, nullptr);
}

//
// Tests for Certificate Verifier in ChannelSecurityConnector.
//

TEST_F(TlsSecurityConnectorTest,
       ChannelSecurityConnectorWithSyncExternalVerifierSucceeds) {
  auto* sync_verifier_ = new SyncExternalVerifier(true);
  ExternalCertificateVerifier core_external_verifier(sync_verifier_->base());
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_verify_server_cert(true);
  options->set_certificate_verifier(core_external_verifier.Ref());
  options->set_check_call_host(false);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  // Construct a basic TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, nullptr, grpc_schedule_on_exec_ctx);
  ChannelArgs args;
  tls_connector->check_peer(peer, nullptr, args, &auth_context,
                            on_peer_checked);
}

TEST_F(TlsSecurityConnectorTest,
       ChannelSecurityConnectorWithSyncExternalVerifierFails) {
  auto* sync_verifier_ = new SyncExternalVerifier(false);
  ExternalCertificateVerifier core_external_verifier(sync_verifier_->base());
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_verify_server_cert(true);
  options->set_certificate_verifier(core_external_verifier.Ref());
  options->set_check_call_host(false);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  // Construct a basic TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  const char* expected_error_msg =
      "Custom verification check failed with error: UNAUTHENTICATED: "
      "SyncExternalVerifier failed";
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, const_cast<char*>(expected_error_msg),
      grpc_schedule_on_exec_ctx);
  tls_connector->check_peer(peer, nullptr, new_args, &auth_context,
                            on_peer_checked);
}

TEST_F(TlsSecurityConnectorTest,
       CompareChannelSecurityConnectorSucceedsOnSameCredentials) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs connector_args;
  ChannelArgs other_connector_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName,
                                            &connector_args);
  RefCountedPtr<grpc_channel_security_connector> other_connector =
      credential->create_security_connector(nullptr, kTargetName,
                                            &other_connector_args);
  // Comparing the equality of security connectors generated from the same
  // channel credentials with same settings should succeed.
  EXPECT_EQ(connector->cmp(other_connector.get()), 0);
}

TEST_F(TlsSecurityConnectorTest,
       CompareChannelSecurityConnectorFailsOnDifferentChannelCredentials) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_root_cert_name(kRootCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs connector_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName,
                                            &connector_args);
  auto other_options = MakeRefCounted<grpc_tls_credentials_options>();
  other_options->set_root_certificate_provider(provider);
  other_options->set_identity_certificate_provider(std::move(provider));
  other_options->set_root_cert_name(kRootCertName);
  other_options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsCredentials> other_credential =
      MakeRefCounted<TlsCredentials>(other_options);
  ChannelArgs other_connector_args;
  RefCountedPtr<grpc_channel_security_connector> other_connector =
      other_credential->create_security_connector(nullptr, kTargetName,
                                                  &other_connector_args);
  // Comparing the equality of security connectors generated from different
  // channel credentials should fail.
  EXPECT_NE(connector->cmp(other_connector.get()), 0);
}

TEST_F(TlsSecurityConnectorTest,
       CompareChannelSecurityConnectorFailsOnDifferentCallCredentials) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs connector_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName,
                                            &connector_args);
  grpc_call_credentials* call_creds =
      grpc_md_only_test_credentials_create("", "");
  ChannelArgs other_connector_args;
  RefCountedPtr<grpc_channel_security_connector> other_connector =
      credential->create_security_connector(
          RefCountedPtr<grpc_call_credentials>(call_creds), kTargetName,
          &other_connector_args);
  // Comparing the equality of security connectors generated with different call
  // credentials should fail.
  EXPECT_NE(connector->cmp(other_connector.get()), 0);
}

TEST_F(TlsSecurityConnectorTest,
       CompareChannelSecurityConnectorFailsOnDifferentTargetNames) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs connector_args;
  ChannelArgs other_connector_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName,
                                            &connector_args);
  RefCountedPtr<grpc_channel_security_connector> other_connector =
      credential->create_security_connector(nullptr, "", &other_connector_args);
  // Comparing the equality of security connectors generated with different
  // target names should fail.
  EXPECT_NE(connector->cmp(other_connector.get()), 0);
}

// Tests for ServerSecurityConnector.
TEST_F(TlsSecurityConnectorTest,
       ChannelSecurityConnectorWithAsyncExternalVerifierSucceeds) {
  auto* async_verifier = new AsyncExternalVerifier(true);
  auto* core_external_verifier =
      new ExternalCertificateVerifier(async_verifier->base());
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_verify_server_cert(true);
  options->set_certificate_verifier(core_external_verifier->Ref());
  options->set_check_call_host(false);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  // Construct a basic TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, nullptr, grpc_schedule_on_exec_ctx);
  tls_connector->check_peer(peer, nullptr, new_args, &auth_context,
                            on_peer_checked);
  core_external_verifier->Unref();
}

TEST_F(TlsSecurityConnectorTest,
       ChannelSecurityConnectorWithAsyncExternalVerifierFails) {
  auto* async_verifier = new AsyncExternalVerifier(false);
  auto* core_external_verifier =
      new ExternalCertificateVerifier(async_verifier->base());
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_verify_server_cert(true);
  options->set_certificate_verifier(core_external_verifier->Ref());
  options->set_check_call_host(false);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  // Construct a basic TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  const char* expected_error_msg =
      "Custom verification check failed with error: UNAUTHENTICATED: "
      "AsyncExternalVerifier failed";
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, const_cast<char*>(expected_error_msg),
      grpc_schedule_on_exec_ctx);
  tls_connector->check_peer(peer, nullptr, new_args, &auth_context,
                            on_peer_checked);
  core_external_verifier->Unref();
}

TEST_F(TlsSecurityConnectorTest,
       ChannelSecurityConnectorHostnameVerifierSucceeds) {
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_verify_server_cert(true);
  options->set_certificate_verifier(hostname_certificate_verifier_.Ref());
  options->set_check_call_host(false);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  // Construct a full TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(7, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_PEM_CERT_PROPERTY, "pem_cert", &peer.properties[2]) ==
             TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_SECURITY_LEVEL_PEER_PROPERTY,
                 tsi_security_level_to_string(TSI_PRIVACY_AND_INTEGRITY),
                 &peer.properties[3]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_PEM_CERT_CHAIN_PROPERTY, "pem_cert_chain",
                 &peer.properties[4]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[5]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY, "foo.baz.com",
                 &peer.properties[6]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, nullptr, grpc_schedule_on_exec_ctx);
  tls_connector->check_peer(peer, nullptr, new_args, &auth_context,
                            on_peer_checked);
}

TEST_F(TlsSecurityConnectorTest,
       ChannelSecurityConnectorHostnameVerifierFails) {
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_verify_server_cert(true);
  options->set_certificate_verifier(hostname_certificate_verifier_.Ref());
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  // Construct a full TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(7, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.com",
                 &peer.properties[1]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_PEM_CERT_PROPERTY, "pem_cert", &peer.properties[2]) ==
             TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_SECURITY_LEVEL_PEER_PROPERTY,
                 tsi_security_level_to_string(TSI_PRIVACY_AND_INTEGRITY),
                 &peer.properties[3]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_PEM_CERT_CHAIN_PROPERTY, "pem_cert_chain",
                 &peer.properties[4]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY, "*.com",
                 &peer.properties[5]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY, "foo.baz.com",
                 &peer.properties[6]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  const char* expected_error_msg =
      "Custom verification check failed with error: UNAUTHENTICATED: Hostname "
      "Verification "
      "Check failed.";
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, const_cast<char*>(expected_error_msg),
      grpc_schedule_on_exec_ctx);
  tls_connector->check_peer(peer, nullptr, new_args, &auth_context,
                            on_peer_checked);
}

TEST_F(TlsSecurityConnectorTest,
       ChannelSecurityConnectorWithVerifiedRootCertSubjectSucceeds) {
  auto* sync_verifier = new SyncExternalVerifier(true);
  ExternalCertificateVerifier core_external_verifier(sync_verifier->base());
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_verify_server_cert(true);
  options->set_certificate_verifier(core_external_verifier.Ref());
  options->set_check_call_host(false);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  // Construct a basic TSI Peer.
  std::string expected_subject =
      "CN=testca,O=Internet Widgits Pty Ltd,ST=Some-State,C=AU";
  tsi_peer peer;
  EXPECT_EQ(tsi_construct_peer(2, &peer), TSI_OK);
  EXPECT_EQ(
      tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL, "h2",
                                         strlen("h2"), &peer.properties[0]),
      TSI_OK);
  EXPECT_EQ(tsi_construct_string_peer_property_from_cstring(
                TSI_X509_VERIFIED_ROOT_CERT_SUBECT_PEER_PROPERTY,
                expected_subject.c_str(), &peer.properties[1]),
            TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, nullptr, grpc_schedule_on_exec_ctx);
  ChannelArgs args;
  tls_connector->check_peer(peer, nullptr, args, &auth_context,
                            on_peer_checked);
}

TEST_F(TlsSecurityConnectorTest,
       ChannelSecurityConnectorRejectsEmbeddedNullInPeerProperties) {
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_verify_server_cert(true);
  options->set_certificate_verifier(hostname_certificate_verifier_.Ref());
  options->set_check_call_host(false);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  ASSERT_NE(connector, nullptr);

  constexpr char kNullHost[] = "foo.bar.com\0.example.test";
  constexpr char kNullUri[] = "spiffe://foo.bar\0/other";
  const struct {
    const char* property_name;
    absl::string_view value;
    const char* expected_error;
  } kCases[] = {
      {TSI_X509_DNS_PEER_PROPERTY,
       absl::string_view(kNullHost, sizeof(kNullHost) - 1),
       "Peer property x509_dns contains an embedded null byte."},
      {TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY,
       absl::string_view(kNullHost, sizeof(kNullHost) - 1),
       "Peer property x509_subject_common_name contains an embedded null "
       "byte."},
      {TSI_X509_URI_PEER_PROPERTY,
       absl::string_view(kNullUri, sizeof(kNullUri) - 1),
       "Peer property x509_uri contains an embedded null byte."},
  };
  for (const auto& test_case : kCases) {
    SCOPED_TRACE(test_case.property_name);
    tsi_peer peer =
        MakePeerWithAlpnAndProperty(test_case.property_name, test_case.value);
    RefCountedPtr<grpc_auth_context> auth_context;
    ExecCtx exec_ctx;
    grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
        VerifyExpectedErrorCallback,
        const_cast<char*>(test_case.expected_error), grpc_schedule_on_exec_ctx);
    connector->check_peer(peer, nullptr, new_args, &auth_context,
                          on_peer_checked);
  }
}

TEST_F(TlsSecurityConnectorTest,
       ServerSecurityConnectorRejectsEmbeddedNullInDnsSan) {
  auto* sync_verifier = new SyncExternalVerifier(true);
  ExternalCertificateVerifier core_external_verifier(sync_verifier->base());
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_cert_request_type(GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE);
  options->set_certificate_verifier(core_external_verifier.Ref());
  options->set_identity_certificate_provider(
      MakeRefCounted<InMemoryCertificateProvider>());
  auto credentials = MakeRefCounted<TlsServerCredentials>(options);
  auto connector = credentials->create_security_connector(ChannelArgs());
  constexpr char kNullDnsSan[] = "foo.bar.com\0.example.test";
  tsi_peer peer = MakePeerWithAlpnAndProperty(
      TSI_X509_DNS_PEER_PROPERTY,
      absl::string_view(kNullDnsSan, sizeof(kNullDnsSan) - 1));
  RefCountedPtr<grpc_auth_context> auth_context;
  const char* expected_error_msg =
      "Peer property x509_dns contains an embedded null byte.";
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, const_cast<char*>(expected_error_msg),
      grpc_schedule_on_exec_ctx);
  ChannelArgs args;
  connector->check_peer(peer, nullptr, args, &auth_context, on_peer_checked);
}

//
// Tests for Certificate Providers in ServerSecurityConnector.
//

TEST_F(TlsSecurityConnectorTest,
       RootAndIdentityCertsObtainedWhenCreateServerSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsServerCredentials> credential =
      MakeRefCounted<TlsServerCredentials>(options);
  RefCountedPtr<grpc_server_security_connector> connector =
      credential->create_security_connector(ChannelArgs());
  EXPECT_NE(connector, nullptr);
  TlsServerSecurityConnector* tls_connector =
      static_cast<TlsServerSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  distributor->SetKeyMaterials(kRootCertName, root_cert_1_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_1_);
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_1_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_1_);
}

// Note that on server side, we don't have tests watching root certs only,
// because in TLS, the identity certs should always be presented. If we don't
// provide, it will try to load certs from some default system locations, and
// will hence fail on some systems.
TEST_F(TlsSecurityConnectorTest,
       IdentityCertsObtainedWhenCreateServerSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  // Create options only watching for identity certificates.
  RefCountedPtr<grpc_tls_credentials_options> identity_options =
      MakeRefCounted<grpc_tls_credentials_options>();
  identity_options->set_identity_certificate_provider(std::move(provider));
  identity_options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsServerCredentials> identity_credential =
      MakeRefCounted<TlsServerCredentials>(identity_options);
  RefCountedPtr<grpc_server_security_connector> identity_connector =
      identity_credential->create_security_connector(ChannelArgs());
  EXPECT_NE(identity_connector, nullptr);
  TlsServerSecurityConnector* tls_identity_connector =
      static_cast<TlsServerSecurityConnector*>(identity_connector.get());
  EXPECT_NE(tls_identity_connector->ServerHandshakerFactoryForTesting(),
            nullptr);
  EXPECT_EQ(tls_identity_connector->KeyCertPairListForTesting(),
            identity_pairs_0_);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_1_);
  EXPECT_NE(tls_identity_connector->ServerHandshakerFactoryForTesting(),
            nullptr);
  EXPECT_EQ(tls_identity_connector->KeyCertPairListForTesting(),
            identity_pairs_1_);
}

TEST_F(TlsSecurityConnectorTest,
       CertPartiallyObtainedWhenCreateServerSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  // Registered the options watching both certs, but only root certs are
  // available at distributor right now.
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsServerCredentials> credential =
      MakeRefCounted<TlsServerCredentials>(options);
  RefCountedPtr<grpc_server_security_connector> connector =
      credential->create_security_connector(ChannelArgs());
  EXPECT_NE(connector, nullptr);
  TlsServerSecurityConnector* tls_connector =
      static_cast<TlsServerSecurityConnector*>(connector.get());
  // The server_handshaker_factory_ shouldn't be updated.
  EXPECT_EQ(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  // After updating the root certs, the server_handshaker_factory_ should be
  // updated.
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
}

TEST_F(TlsSecurityConnectorTest,
       DistributorHasErrorForServerSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsServerCredentials> credential =
      MakeRefCounted<TlsServerCredentials>(options);
  RefCountedPtr<grpc_server_security_connector> connector =
      credential->create_security_connector(ChannelArgs());
  EXPECT_NE(connector, nullptr);
  TlsServerSecurityConnector* tls_connector =
      static_cast<TlsServerSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  // Calling SetErrorForCert on distributor shouldn't invalidate the previous
  // valid credentials.
  distributor->SetErrorForCert(kRootCertName, GRPC_ERROR_CREATE(kErrorMessage),
                               std::nullopt);
  distributor->SetErrorForCert(kIdentityCertName, std::nullopt,
                               GRPC_ERROR_CREATE(kErrorMessage));
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
}

TEST_F(TlsSecurityConnectorTest,
       CreateServerSecurityConnectorFailNoCredentials) {
  auto connector = TlsServerSecurityConnector::CreateTlsServerSecurityConnector(
      nullptr, MakeRefCounted<grpc_tls_credentials_options>());
  EXPECT_EQ(connector, nullptr);
}

TEST_F(TlsSecurityConnectorTest, CreateServerSecurityConnectorFailNoOptions) {
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  RefCountedPtr<TlsServerCredentials> credential =
      MakeRefCounted<TlsServerCredentials>(options);
  auto connector = TlsServerSecurityConnector::CreateTlsServerSecurityConnector(
      credential, nullptr);
  EXPECT_EQ(connector, nullptr);
}

TEST_F(TlsSecurityConnectorTest,
       CompareServerSecurityConnectorSucceedsOnSameCredentials) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_identity_certificate_provider(std::move(provider));
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsServerCredentials> credential =
      MakeRefCounted<TlsServerCredentials>(options);
  RefCountedPtr<grpc_server_security_connector> connector =
      credential->create_security_connector(ChannelArgs());
  RefCountedPtr<grpc_server_security_connector> other_connector =
      credential->create_security_connector(ChannelArgs());
  // Comparing the equality of security connectors generated from the same
  // server credentials with same settings should succeed.
  EXPECT_EQ(connector->cmp(other_connector.get()), 0);
}

TEST_F(TlsSecurityConnectorTest,
       CompareServerSecurityConnectorFailsOnDifferentServerCredentials) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_identity_certificate_provider(std::move(provider));
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsServerCredentials> credential =
      MakeRefCounted<TlsServerCredentials>(options);
  RefCountedPtr<grpc_server_security_connector> connector =
      credential->create_security_connector(ChannelArgs());
  RefCountedPtr<TlsServerCredentials> other_credential =
      MakeRefCounted<TlsServerCredentials>(options);
  RefCountedPtr<grpc_server_security_connector> other_connector =
      other_credential->create_security_connector(ChannelArgs());
  // Comparing the equality of security connectors generated from different
  // server credentials should fail.
  EXPECT_NE(connector->cmp(other_connector.get()), 0);
}

//
// Tests for Certificate Verifier in ServerSecurityConnector.
//

TEST_F(TlsSecurityConnectorTest,
       ServerSecurityConnectorWithSyncExternalVerifierSucceeds) {
  auto* sync_verifier = new SyncExternalVerifier(true);
  ExternalCertificateVerifier core_external_verifier(sync_verifier->base());
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_cert_request_type(GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE);
  options->set_certificate_verifier(core_external_verifier.Ref());
  auto provider = MakeRefCounted<InMemoryCertificateProvider>();
  options->set_identity_certificate_provider(std::move(provider));
  auto credentials = MakeRefCounted<TlsServerCredentials>(options);
  auto connector = credentials->create_security_connector(ChannelArgs());
  // Construct a basic TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, nullptr, grpc_schedule_on_exec_ctx);
  ChannelArgs args;
  connector->check_peer(peer, nullptr, args, &auth_context, on_peer_checked);
}

TEST_F(TlsSecurityConnectorTest,
       ServerSecurityConnectorWithSyncExternalVerifierFails) {
  auto* sync_verifier = new SyncExternalVerifier(false);
  ExternalCertificateVerifier core_external_verifier(sync_verifier->base());
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_cert_request_type(GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE);
  options->set_certificate_verifier(core_external_verifier.Ref());
  auto provider = MakeRefCounted<InMemoryCertificateProvider>();
  options->set_identity_certificate_provider(std::move(provider));
  auto credentials = MakeRefCounted<TlsServerCredentials>(options);
  auto connector = credentials->create_security_connector(ChannelArgs());
  // Construct a basic TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  const char* expected_error_msg =
      "Custom verification check failed with error: UNAUTHENTICATED: "
      "SyncExternalVerifier failed";
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, const_cast<char*>(expected_error_msg),
      grpc_schedule_on_exec_ctx);
  ChannelArgs args;
  connector->check_peer(peer, nullptr, args, &auth_context, on_peer_checked);
}

TEST_F(TlsSecurityConnectorTest,
       ServerSecurityConnectorWithAsyncExternalVerifierSucceeds) {
  auto* async_verifier = new AsyncExternalVerifier(true);
  auto* core_external_verifier =
      new ExternalCertificateVerifier(async_verifier->base());
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_cert_request_type(GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE);
  options->set_certificate_verifier(core_external_verifier->Ref());
  auto provider = MakeRefCounted<InMemoryCertificateProvider>();
  options->set_identity_certificate_provider(std::move(provider));
  auto credentials = MakeRefCounted<TlsServerCredentials>(options);
  auto connector = credentials->create_security_connector(ChannelArgs());
  // Construct a basic TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, nullptr, grpc_schedule_on_exec_ctx);
  ChannelArgs args;
  connector->check_peer(peer, nullptr, args, &auth_context, on_peer_checked);
  core_external_verifier->Unref();
}

TEST_F(TlsSecurityConnectorTest,
       ServerSecurityConnectorWithAsyncExternalVerifierFails) {
  auto* async_verifier = new AsyncExternalVerifier(false);
  auto* core_external_verifier =
      new ExternalCertificateVerifier(async_verifier->base());
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_cert_request_type(GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE);
  options->set_certificate_verifier(core_external_verifier->Ref());
  auto provider = MakeRefCounted<InMemoryCertificateProvider>();
  options->set_identity_certificate_provider(std::move(provider));
  auto credentials = MakeRefCounted<TlsServerCredentials>(options);
  auto connector = credentials->create_security_connector(ChannelArgs());
  // Construct a basic TSI Peer.
  tsi_peer peer;
  GRPC_CHECK(tsi_construct_peer(2, &peer) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL,
                                                "h2", strlen("h2"),
                                                &peer.properties[0]) == TSI_OK);
  GRPC_CHECK(tsi_construct_string_peer_property_from_cstring(
                 TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY, "foo.bar.com",
                 &peer.properties[1]) == TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  const char* expected_error_msg =
      "Custom verification check failed with error: UNAUTHENTICATED: "
      "AsyncExternalVerifier failed";
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, const_cast<char*>(expected_error_msg),
      grpc_schedule_on_exec_ctx);
  ChannelArgs args;
  connector->check_peer(peer, nullptr, args, &auth_context, on_peer_checked);
  core_external_verifier->Unref();
}

TEST_F(TlsSecurityConnectorTest,
       ServerSecurityConnectorWithVerifiedRootSubjectCertSucceeds) {
  auto* sync_verifier = new SyncExternalVerifier(true);
  ExternalCertificateVerifier core_external_verifier(sync_verifier->base());
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_cert_request_type(
      GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  options->set_certificate_verifier(core_external_verifier.Ref());
  auto provider = MakeRefCounted<InMemoryCertificateProvider>();
  options->set_identity_certificate_provider(std::move(provider));
  auto credentials = MakeRefCounted<TlsServerCredentials>(options);
  auto connector = credentials->create_security_connector(ChannelArgs());
  // Construct a basic TSI Peer.
  std::string expected_subject =
      "CN=testca,O=Internet Widgits Pty Ltd,ST=Some-State,C=AU";
  tsi_peer peer;
  EXPECT_EQ(tsi_construct_peer(2, &peer), TSI_OK);
  EXPECT_EQ(
      tsi_construct_string_peer_property(TSI_SSL_ALPN_SELECTED_PROTOCOL, "h2",
                                         strlen("h2"), &peer.properties[0]),
      TSI_OK);
  EXPECT_EQ(tsi_construct_string_peer_property_from_cstring(
                TSI_X509_VERIFIED_ROOT_CERT_SUBECT_PEER_PROPERTY,
                expected_subject.c_str(), &peer.properties[1]),
            TSI_OK);
  RefCountedPtr<grpc_auth_context> auth_context;
  ExecCtx exec_ctx;
  grpc_closure* on_peer_checked = GRPC_CLOSURE_CREATE(
      VerifyExpectedErrorCallback, nullptr, grpc_schedule_on_exec_ctx);
  ChannelArgs args;
  connector->check_peer(peer, nullptr, args, &auth_context, on_peer_checked);
}

// TODO(gtcooke94): Enable when support for SPIFFE verification is complete.
TEST_F(
    TlsSecurityConnectorTest,
    DISABLED_SpiffeRootAndIdentityCertsObtainedWhenCreateChannelSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, spiffe_bundle_map_0_,
                               std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), spiffe_bundle_map_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  distributor->SetKeyMaterials(kRootCertName, spiffe_bundle_map_1_,
                               std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_1_);
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), spiffe_bundle_map_1_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_1_);
}

// TODO(gtcooke94): Enable when support for SPIFFE verification is complete.
TEST_F(TlsSecurityConnectorTest,
       DISABLED_SpiffeDistributorHasErrorForChannelSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, spiffe_bundle_map_0_,
                               std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsCredentials> credential =
      MakeRefCounted<TlsCredentials>(options);
  ChannelArgs new_args;
  RefCountedPtr<grpc_channel_security_connector> connector =
      credential->create_security_connector(nullptr, kTargetName, &new_args);
  EXPECT_NE(connector, nullptr);
  TlsChannelSecurityConnector* tls_connector =
      static_cast<TlsChannelSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), spiffe_bundle_map_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  // Calling SetErrorForCert on distributor shouldn't invalidate the previous
  // valid credentials.
  distributor->SetErrorForCert(kRootCertName, GRPC_ERROR_CREATE(kErrorMessage),
                               std::nullopt);
  distributor->SetErrorForCert(kIdentityCertName, std::nullopt,
                               GRPC_ERROR_CREATE(kErrorMessage));
  EXPECT_NE(tls_connector->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), spiffe_bundle_map_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
}

// TODO(gtcooke94): Enable when support for SPIFFE verification is complete.
TEST_F(
    TlsSecurityConnectorTest,
    DISABLED_SpiffeRootAndIdentityCertsObtainedWhenCreateServerSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, spiffe_bundle_map_0_,
                               std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsServerCredentials> credential =
      MakeRefCounted<TlsServerCredentials>(options);
  RefCountedPtr<grpc_server_security_connector> connector =
      credential->create_security_connector(ChannelArgs());
  EXPECT_NE(connector, nullptr);
  TlsServerSecurityConnector* tls_connector =
      static_cast<TlsServerSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), spiffe_bundle_map_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  distributor->SetKeyMaterials(kRootCertName, spiffe_bundle_map_1_,
                               std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_1_);
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), spiffe_bundle_map_1_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_1_);
}

// TODO(gtcooke94): Enable when support for SPIFFE verification is complete.
TEST_F(TlsSecurityConnectorTest,
       DISABLED_SpiffeDistributorHasErrorForServerSecurityConnector) {
  RefCountedPtr<grpc_tls_certificate_distributor> distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, spiffe_bundle_map_0_,
                               std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  RefCountedPtr<grpc_tls_certificate_provider> provider =
      MakeRefCounted<TlsTestCertificateProvider>(distributor);
  RefCountedPtr<grpc_tls_credentials_options> options =
      MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  RefCountedPtr<TlsServerCredentials> credential =
      MakeRefCounted<TlsServerCredentials>(options);
  RefCountedPtr<grpc_server_security_connector> connector =
      credential->create_security_connector(ChannelArgs());
  EXPECT_NE(connector, nullptr);
  TlsServerSecurityConnector* tls_connector =
      static_cast<TlsServerSecurityConnector*>(connector.get());
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), spiffe_bundle_map_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
  // Calling SetErrorForCert on distributor shouldn't invalidate the previous
  // valid credentials.
  distributor->SetErrorForCert(kRootCertName, GRPC_ERROR_CREATE(kErrorMessage),
                               std::nullopt);
  distributor->SetErrorForCert(kIdentityCertName, std::nullopt,
                               GRPC_ERROR_CREATE(kErrorMessage));
  EXPECT_NE(tls_connector->ServerHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_connector->RootCertInfoForTesting(), spiffe_bundle_map_0_);
  EXPECT_EQ(tls_connector->KeyCertPairListForTesting(), identity_pairs_0_);
}

TEST_F(TlsSecurityConnectorTest,
       CreateChannelSecurityConnectorWithManagerFailNullArgs) {
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  auto creds = MakeRefCounted<TlsCredentials>(options);
  auto mgr = MakeRefCounted<TlsClientHandshakerFactoryManager>(
      /*creds=*/nullptr, options, /*ssl_session_cache=*/nullptr);
  EXPECT_EQ(TlsChannelSecurityConnector::CreateTlsChannelSecurityConnector(
                nullptr, options, mgr, nullptr, kTargetName, nullptr),
            nullptr);
  EXPECT_EQ(TlsChannelSecurityConnector::CreateTlsChannelSecurityConnector(
                creds, nullptr, mgr, nullptr, kTargetName, nullptr),
            nullptr);
  EXPECT_EQ(TlsChannelSecurityConnector::CreateTlsChannelSecurityConnector(
                creds, options,
                RefCountedPtr<TlsClientHandshakerFactoryManager>(nullptr),
                nullptr, kTargetName, nullptr),
            nullptr);
  EXPECT_EQ(TlsChannelSecurityConnector::CreateTlsChannelSecurityConnector(
                creds, options, mgr, nullptr, nullptr, nullptr),
            nullptr);
}

TEST_F(TlsSecurityConnectorTest,
       CreateServerSecurityConnectorWithManagerFailNullArgs) {
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  auto creds = MakeRefCounted<TlsServerCredentials>(options);
  auto mgr = MakeRefCounted<TlsServerHandshakerFactoryManager>(
      /*creds=*/nullptr, options);
  EXPECT_EQ(TlsServerSecurityConnector::CreateTlsServerSecurityConnector(
                nullptr, options, mgr),
            nullptr);
  EXPECT_EQ(TlsServerSecurityConnector::CreateTlsServerSecurityConnector(
                creds, nullptr, mgr),
            nullptr);
  EXPECT_EQ(TlsServerSecurityConnector::CreateTlsServerSecurityConnector(
                creds, options,
                RefCountedPtr<TlsServerHandshakerFactoryManager>(nullptr)),
            nullptr);
}

TEST_F(TlsSecurityConnectorTest,
       ClientHandshakerFactorySharedAcrossConnectors) {
  auto distributor = MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  auto provider = MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  auto credential = MakeRefCounted<TlsCredentials>(options);

  ChannelArgs args1;
  auto sc1 = credential->create_security_connector(
      nullptr, "host-a.example.com:443", &args1);
  ASSERT_NE(sc1, nullptr);
  ChannelArgs args2;
  auto sc2 = credential->create_security_connector(
      nullptr, "host-b.example.com:443", &args2);
  ASSERT_NE(sc2, nullptr);

  auto* tls_sc1 = static_cast<TlsChannelSecurityConnector*>(sc1.get());
  auto* tls_sc2 = static_cast<TlsChannelSecurityConnector*>(sc2.get());
  auto* factory1 = tls_sc1->ClientHandshakerFactoryForTesting();
  auto* factory2 = tls_sc2->ClientHandshakerFactoryForTesting();
  ASSERT_NE(factory1, nullptr);
  ASSERT_NE(factory2, nullptr);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_EQ(factory1, factory2);
  } else {
    EXPECT_NE(factory1, factory2);
  }
}

TEST_F(TlsSecurityConnectorTest,
       ServerHandshakerFactorySharedAcrossConnectors) {
  auto distributor = MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  auto provider = MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  auto credential = MakeRefCounted<TlsServerCredentials>(options);

  auto sc1 = credential->create_security_connector(ChannelArgs());
  ASSERT_NE(sc1, nullptr);
  auto sc2 = credential->create_security_connector(ChannelArgs());
  ASSERT_NE(sc2, nullptr);

  auto* tls_sc1 = static_cast<TlsServerSecurityConnector*>(sc1.get());
  auto* tls_sc2 = static_cast<TlsServerSecurityConnector*>(sc2.get());
  auto* factory1 = tls_sc1->ServerHandshakerFactoryForTesting();
  auto* factory2 = tls_sc2->ServerHandshakerFactoryForTesting();
  ASSERT_NE(factory1, nullptr);
  ASSERT_NE(factory2, nullptr);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_EQ(factory1, factory2);
  } else {
    EXPECT_NE(factory1, factory2);
  }
}

TEST_F(TlsSecurityConnectorTest,
       ClientHandshakerFactoryRotationSharedAndPreservedOnError) {
  auto distributor = MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  auto provider = MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  auto credential = MakeRefCounted<TlsCredentials>(options);

  ChannelArgs args1;
  auto sc1 = credential->create_security_connector(
      nullptr, "host-a.example.com:443", &args1);
  ASSERT_NE(sc1, nullptr);
  ChannelArgs args2;
  auto sc2 = credential->create_security_connector(
      nullptr, "host-b.example.com:443", &args2);
  ASSERT_NE(sc2, nullptr);
  auto* tls_sc1 = static_cast<TlsChannelSecurityConnector*>(sc1.get());
  auto* tls_sc2 = static_cast<TlsChannelSecurityConnector*>(sc2.get());
  auto* initial_factory1 = tls_sc1->ClientHandshakerFactoryForTesting();
  auto* initial_factory2 = tls_sc2->ClientHandshakerFactoryForTesting();
  ASSERT_NE(initial_factory1, nullptr);
  ASSERT_NE(initial_factory2, nullptr);

  distributor->SetKeyMaterials(kRootCertName, root_cert_1_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_1_);
  auto* rotated_factory1 = tls_sc1->ClientHandshakerFactoryForTesting();
  auto* rotated_factory2 = tls_sc2->ClientHandshakerFactoryForTesting();
  ASSERT_NE(rotated_factory1, nullptr);
  ASSERT_NE(rotated_factory2, nullptr);
  EXPECT_EQ(tls_sc1->RootCertInfoForTesting(), root_cert_1_);
  EXPECT_EQ(tls_sc2->RootCertInfoForTesting(), root_cert_1_);
  EXPECT_EQ(tls_sc1->KeyCertPairListForTesting(), identity_pairs_1_);
  EXPECT_EQ(tls_sc2->KeyCertPairListForTesting(), identity_pairs_1_);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_EQ(rotated_factory1, rotated_factory2);
    // Rotating malformed root PEM must preserve the previous valid factory.
    auto bad_roots = std::make_shared<tsi::RootCertInfo>("not a valid pem");
    distributor->SetKeyMaterials(kRootCertName, std::move(bad_roots),
                                 std::nullopt);
    EXPECT_EQ(tls_sc1->ClientHandshakerFactoryForTesting(), rotated_factory1);
    EXPECT_EQ(tls_sc2->ClientHandshakerFactoryForTesting(), rotated_factory1);
    // Handshaker creation must still succeed using the preserved valid factory.
    auto handshake_mgr = MakeRefCounted<HandshakeManager>();
    tls_sc1->add_handshakers(args1, nullptr, handshake_mgr.get());
  }
}

TEST_F(TlsSecurityConnectorTest,
       ServerHandshakerFactoryRotationSharedAndPreservedOnError) {
  auto distributor = MakeRefCounted<grpc_tls_certificate_distributor>();
  distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_0_);
  auto provider = MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  auto credential = MakeRefCounted<TlsServerCredentials>(options);

  auto sc1 = credential->create_security_connector(ChannelArgs());
  ASSERT_NE(sc1, nullptr);
  auto sc2 = credential->create_security_connector(ChannelArgs());
  ASSERT_NE(sc2, nullptr);
  auto* tls_sc1 = static_cast<TlsServerSecurityConnector*>(sc1.get());
  auto* tls_sc2 = static_cast<TlsServerSecurityConnector*>(sc2.get());
  ASSERT_NE(tls_sc1->ServerHandshakerFactoryForTesting(), nullptr);
  ASSERT_NE(tls_sc2->ServerHandshakerFactoryForTesting(), nullptr);

  distributor->SetKeyMaterials(kRootCertName, root_cert_1_, std::nullopt);
  distributor->SetKeyMaterials(kIdentityCertName, nullptr, identity_pairs_1_);
  auto* rotated_factory1 = tls_sc1->ServerHandshakerFactoryForTesting();
  auto* rotated_factory2 = tls_sc2->ServerHandshakerFactoryForTesting();
  ASSERT_NE(rotated_factory1, nullptr);
  ASSERT_NE(rotated_factory2, nullptr);
  EXPECT_EQ(tls_sc1->RootCertInfoForTesting(), root_cert_1_);
  EXPECT_EQ(tls_sc2->RootCertInfoForTesting(), root_cert_1_);
  EXPECT_EQ(tls_sc1->KeyCertPairListForTesting(), identity_pairs_1_);
  EXPECT_EQ(tls_sc2->KeyCertPairListForTesting(), identity_pairs_1_);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_EQ(rotated_factory1, rotated_factory2);
    // Rotating malformed identity PEM must preserve the previous valid factory.
    PemKeyCertPairList bad_identity;
    bad_identity.emplace_back("bad key", "bad cert");
    distributor->SetKeyMaterials(kIdentityCertName, nullptr,
                                 std::move(bad_identity));
    EXPECT_EQ(tls_sc1->ServerHandshakerFactoryForTesting(), rotated_factory1);
    EXPECT_EQ(tls_sc2->ServerHandshakerFactoryForTesting(), rotated_factory1);
    auto handshake_mgr = MakeRefCounted<HandshakeManager>();
    tls_sc1->add_handshakers(ChannelArgs(), nullptr, handshake_mgr.get());
  }
}

TEST_F(TlsSecurityConnectorTest, ClientSessionCacheOnOptionsSharesFactory) {
  auto options_cache = tsi::SslSessionLRUCache::Create(16);
  auto arg_cache = tsi::SslSessionLRUCache::Create(16);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_ssl_session_cache(options_cache);
  auto credential = MakeRefCounted<TlsCredentials>(options);

  ChannelArgs args1;
  auto sc1 = credential->create_security_connector(
      nullptr, "host-a.example.com:443", &args1);
  ASSERT_NE(sc1, nullptr);
  ChannelArgs args2;
  auto sc2 = credential->create_security_connector(
      nullptr, "host-b.example.com:443", &args2);
  ASSERT_NE(sc2, nullptr);
  // Setting GRPC_SSL_SESSION_CACHE_ARG when options already has a cache must
  // still use the options cache and share the factory.
  grpc_arg arg = grpc_ssl_session_cache_create_channel_arg(
      reinterpret_cast<grpc_ssl_session_cache*>(arg_cache->c_ptr()));
  grpc_channel_args c_args = {1, &arg};
  ChannelArgs args3 = ChannelArgs::FromC(c_args);
  auto sc3 = credential->create_security_connector(
      nullptr, "host-c.example.com:443", &args3);
  ASSERT_NE(sc3, nullptr);

  auto* f1 = static_cast<TlsChannelSecurityConnector*>(sc1.get())
                 ->ClientHandshakerFactoryForTesting();
  auto* f2 = static_cast<TlsChannelSecurityConnector*>(sc2.get())
                 ->ClientHandshakerFactoryForTesting();
  auto* f3 = static_cast<TlsChannelSecurityConnector*>(sc3.get())
                 ->ClientHandshakerFactoryForTesting();
  ASSERT_NE(f1, nullptr);
  ASSERT_NE(f2, nullptr);
  ASSERT_NE(f3, nullptr);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_EQ(f1, f2);
    EXPECT_EQ(f1, f3);
  } else {
    EXPECT_NE(f1, f2);
    EXPECT_NE(f1, f3);
  }
}

TEST_F(TlsSecurityConnectorTest,
       ClientSessionCacheChannelArgFallbackDoesNotShareFactory) {
  auto arg_cache = tsi::SslSessionLRUCache::Create(16);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  auto credential = MakeRefCounted<TlsCredentials>(options);

  ChannelArgs shared_args1;
  auto shared_sc1 = credential->create_security_connector(
      nullptr, "host-a.example.com:443", &shared_args1);
  ASSERT_NE(shared_sc1, nullptr);
  ChannelArgs shared_args2;
  auto shared_sc2 = credential->create_security_connector(
      nullptr, "host-b.example.com:443", &shared_args2);
  ASSERT_NE(shared_sc2, nullptr);

  grpc_arg arg = grpc_ssl_session_cache_create_channel_arg(
      reinterpret_cast<grpc_ssl_session_cache*>(arg_cache->c_ptr()));
  grpc_channel_args c_args = {1, &arg};
  ChannelArgs fallback_args1 = ChannelArgs::FromC(c_args);
  auto fallback_sc1 = credential->create_security_connector(
      nullptr, "host-c.example.com:443", &fallback_args1);
  ASSERT_NE(fallback_sc1, nullptr);
  ChannelArgs fallback_args2 = ChannelArgs::FromC(c_args);
  auto fallback_sc2 = credential->create_security_connector(
      nullptr, "host-d.example.com:443", &fallback_args2);
  ASSERT_NE(fallback_sc2, nullptr);

  auto* shared_f1 = static_cast<TlsChannelSecurityConnector*>(shared_sc1.get())
                        ->ClientHandshakerFactoryForTesting();
  auto* shared_f2 = static_cast<TlsChannelSecurityConnector*>(shared_sc2.get())
                        ->ClientHandshakerFactoryForTesting();
  auto* fallback_f1 =
      static_cast<TlsChannelSecurityConnector*>(fallback_sc1.get())
          ->ClientHandshakerFactoryForTesting();
  auto* fallback_f2 =
      static_cast<TlsChannelSecurityConnector*>(fallback_sc2.get())
          ->ClientHandshakerFactoryForTesting();
  ASSERT_NE(shared_f1, nullptr);
  ASSERT_NE(shared_f2, nullptr);
  ASSERT_NE(fallback_f1, nullptr);
  ASSERT_NE(fallback_f2, nullptr);
  EXPECT_NE(fallback_f1, fallback_f2);
  EXPECT_NE(fallback_f1, shared_f1);
  EXPECT_NE(fallback_f2, shared_f1);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_EQ(shared_f1, shared_f2);
  } else {
    EXPECT_NE(shared_f1, shared_f2);
  }
}

TEST_F(TlsSecurityConnectorTest,
       ClientHandshakerFactoryWatcherLifecycleAndOrphanedCleanup) {
  auto distributor = MakeRefCounted<grpc_tls_certificate_distributor>();
  Mutex callback_mu;
  bool root_watched = false;
  bool identity_watched = false;
  int root_watch_starts = 0;
  int root_watch_stops = 0;
  int identity_watch_starts = 0;
  int identity_watch_stops = 0;
  distributor->SetWatchStatusCallback([&](std::string cert_name,
                                          bool root_being_watched,
                                          bool identity_being_watched) {
    bool provide_root = false;
    bool provide_identity = false;
    {
      MutexLock lock(callback_mu);
      if (cert_name == kRootCertName) {
        if (root_being_watched && !root_watched) ++root_watch_starts;
        if (!root_being_watched && root_watched) ++root_watch_stops;
        root_watched = root_being_watched;
        provide_root = root_being_watched;
      }
      if (cert_name == kIdentityCertName) {
        if (identity_being_watched && !identity_watched) {
          ++identity_watch_starts;
        }
        if (!identity_being_watched && identity_watched) {
          ++identity_watch_stops;
        }
        identity_watched = identity_being_watched;
        provide_identity = identity_being_watched;
      }
    }
    if (provide_root) {
      distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
    }
    if (provide_identity) {
      distributor->SetKeyMaterials(kIdentityCertName, nullptr,
                                   identity_pairs_0_);
    }
  });

  auto provider = MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  auto credential = MakeRefCounted<TlsCredentials>(options);

  // Lazy init: constructing TlsCredentials must not register watchers yet.
  EXPECT_FALSE(root_watched);
  EXPECT_FALSE(identity_watched);
  EXPECT_EQ(root_watch_starts, 0);
  EXPECT_EQ(identity_watch_starts, 0);

  ChannelArgs args1;
  auto sc1 = credential->create_security_connector(
      nullptr, "host-a.example.com:443", &args1);
  ASSERT_NE(sc1, nullptr);
  EXPECT_TRUE(root_watched);
  EXPECT_TRUE(identity_watched);
  EXPECT_EQ(root_watch_starts, 1);
  EXPECT_EQ(identity_watch_starts, 1);
  auto* f1 = static_cast<TlsChannelSecurityConnector*>(sc1.get())
                 ->ClientHandshakerFactoryForTesting();
  ASSERT_NE(f1, nullptr);

  ChannelArgs args2;
  auto sc2 = credential->create_security_connector(
      nullptr, "host-b.example.com:443", &args2);
  ASSERT_NE(sc2, nullptr);
  EXPECT_EQ(root_watch_starts, 1);
  EXPECT_EQ(identity_watch_starts, 1);
  auto* f2 = static_cast<TlsChannelSecurityConnector*>(sc2.get())
                 ->ClientHandshakerFactoryForTesting();
  ASSERT_NE(f2, nullptr);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_EQ(f1, f2);
  }

  // Dropping one connector keeps watches active.
  sc1.reset();
  EXPECT_TRUE(root_watched);
  EXPECT_TRUE(identity_watched);
  EXPECT_EQ(root_watch_stops, 0);
  EXPECT_EQ(identity_watch_stops, 0);

  // Dropping the last connector triggers Orphaned() and cancels watches even
  // while TlsCredentials is still alive.
  sc2.reset();
  EXPECT_FALSE(root_watched);
  EXPECT_FALSE(identity_watched);
  EXPECT_EQ(root_watch_stops, 1);
  EXPECT_EQ(identity_watch_stops, 1);

  // Creating a subsequent connector cleanly constructs a new manager.
  ChannelArgs args3;
  auto sc3 = credential->create_security_connector(
      nullptr, "host-c.example.com:443", &args3);
  ASSERT_NE(sc3, nullptr);
  EXPECT_TRUE(root_watched);
  EXPECT_TRUE(identity_watched);
  EXPECT_EQ(root_watch_starts, 2);
  EXPECT_EQ(identity_watch_starts, 2);
  EXPECT_NE(static_cast<TlsChannelSecurityConnector*>(sc3.get())
                ->ClientHandshakerFactoryForTesting(),
            nullptr);

  sc3.reset();
  EXPECT_FALSE(root_watched);
  EXPECT_FALSE(identity_watched);
  EXPECT_EQ(root_watch_stops, 2);
  EXPECT_EQ(identity_watch_stops, 2);
  distributor->SetWatchStatusCallback(nullptr);
}

TEST_F(TlsSecurityConnectorTest,
       ServerHandshakerFactoryWatcherLifecycleAndOrphanedCleanup) {
  auto distributor = MakeRefCounted<grpc_tls_certificate_distributor>();
  Mutex callback_mu;
  bool root_watched = false;
  bool identity_watched = false;
  int root_watch_starts = 0;
  int root_watch_stops = 0;
  int identity_watch_starts = 0;
  int identity_watch_stops = 0;
  distributor->SetWatchStatusCallback([&](std::string cert_name,
                                          bool root_being_watched,
                                          bool identity_being_watched) {
    bool provide_root = false;
    bool provide_identity = false;
    {
      MutexLock lock(callback_mu);
      if (cert_name == kRootCertName) {
        if (root_being_watched && !root_watched) ++root_watch_starts;
        if (!root_being_watched && root_watched) ++root_watch_stops;
        root_watched = root_being_watched;
        provide_root = root_being_watched;
      }
      if (cert_name == kIdentityCertName) {
        if (identity_being_watched && !identity_watched) {
          ++identity_watch_starts;
        }
        if (!identity_being_watched && identity_watched) {
          ++identity_watch_stops;
        }
        identity_watched = identity_being_watched;
        provide_identity = identity_being_watched;
      }
    }
    if (provide_root) {
      distributor->SetKeyMaterials(kRootCertName, root_cert_0_, std::nullopt);
    }
    if (provide_identity) {
      distributor->SetKeyMaterials(kIdentityCertName, nullptr,
                                   identity_pairs_0_);
    }
  });

  auto provider = MakeRefCounted<TlsTestCertificateProvider>(distributor);
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(std::move(provider));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  auto credential = MakeRefCounted<TlsServerCredentials>(options);

  EXPECT_FALSE(root_watched);
  EXPECT_FALSE(identity_watched);
  EXPECT_EQ(root_watch_starts, 0);
  EXPECT_EQ(identity_watch_starts, 0);

  auto sc1 = credential->create_security_connector(ChannelArgs());
  ASSERT_NE(sc1, nullptr);
  EXPECT_TRUE(root_watched);
  EXPECT_TRUE(identity_watched);
  EXPECT_EQ(root_watch_starts, 1);
  EXPECT_EQ(identity_watch_starts, 1);
  auto* f1 = static_cast<TlsServerSecurityConnector*>(sc1.get())
                 ->ServerHandshakerFactoryForTesting();
  ASSERT_NE(f1, nullptr);

  auto sc2 = credential->create_security_connector(ChannelArgs());
  ASSERT_NE(sc2, nullptr);
  EXPECT_EQ(root_watch_starts, 1);
  EXPECT_EQ(identity_watch_starts, 1);
  auto* f2 = static_cast<TlsServerSecurityConnector*>(sc2.get())
                 ->ServerHandshakerFactoryForTesting();
  ASSERT_NE(f2, nullptr);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_EQ(f1, f2);
  }

  sc1.reset();
  EXPECT_TRUE(root_watched);
  EXPECT_TRUE(identity_watched);
  EXPECT_EQ(root_watch_stops, 0);
  EXPECT_EQ(identity_watch_stops, 0);

  sc2.reset();
  EXPECT_FALSE(root_watched);
  EXPECT_FALSE(identity_watched);
  EXPECT_EQ(root_watch_stops, 1);
  EXPECT_EQ(identity_watch_stops, 1);

  auto sc3 = credential->create_security_connector(ChannelArgs());
  ASSERT_NE(sc3, nullptr);
  EXPECT_TRUE(root_watched);
  EXPECT_TRUE(identity_watched);
  EXPECT_EQ(root_watch_starts, 2);
  EXPECT_EQ(identity_watch_starts, 2);
  EXPECT_NE(static_cast<TlsServerSecurityConnector*>(sc3.get())
                ->ServerHandshakerFactoryForTesting(),
            nullptr);

  sc3.reset();
  EXPECT_FALSE(root_watched);
  EXPECT_FALSE(identity_watched);
  EXPECT_EQ(root_watch_stops, 2);
  EXPECT_EQ(identity_watch_stops, 2);
  distributor->SetWatchStatusCallback(nullptr);
}

TEST_F(TlsSecurityConnectorTest, ClientSeparateRootAndIdentityDistributors) {
  auto root_distributor = MakeRefCounted<grpc_tls_certificate_distributor>();
  auto identity_distributor =
      MakeRefCounted<grpc_tls_certificate_distributor>();
  bool root_dist_watching_root = false;
  bool root_dist_watching_identity = false;
  bool identity_dist_watching_root = false;
  bool identity_dist_watching_identity = false;
  root_distributor->SetWatchStatusCallback([&](std::string cert_name,
                                               bool root_being_watched,
                                               bool identity_being_watched) {
    if (cert_name == kRootCertName) {
      root_dist_watching_root = root_being_watched;
      if (root_being_watched) {
        root_distributor->SetKeyMaterials(kRootCertName, root_cert_0_,
                                          std::nullopt);
      }
    }
    if (identity_being_watched) root_dist_watching_identity = true;
  });
  identity_distributor->SetWatchStatusCallback(
      [&](std::string cert_name, bool root_being_watched,
          bool identity_being_watched) {
        if (cert_name == kIdentityCertName) {
          identity_dist_watching_identity = identity_being_watched;
          if (identity_being_watched) {
            identity_distributor->SetKeyMaterials(kIdentityCertName, nullptr,
                                                  identity_pairs_0_);
          }
        }
        if (root_being_watched) identity_dist_watching_root = true;
      });

  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(
      MakeRefCounted<TlsTestCertificateProvider>(root_distributor));
  options->set_identity_certificate_provider(
      MakeRefCounted<TlsTestCertificateProvider>(identity_distributor));
  options->set_root_cert_name(kRootCertName);
  options->set_identity_cert_name(kIdentityCertName);
  auto credential = MakeRefCounted<TlsCredentials>(options);

  ChannelArgs args;
  auto sc = credential->create_security_connector(nullptr, kTargetName, &args);
  ASSERT_NE(sc, nullptr);
  auto* tls_sc = static_cast<TlsChannelSecurityConnector*>(sc.get());
  EXPECT_NE(tls_sc->ClientHandshakerFactoryForTesting(), nullptr);
  EXPECT_EQ(tls_sc->RootCertInfoForTesting(), root_cert_0_);
  EXPECT_EQ(tls_sc->KeyCertPairListForTesting(), identity_pairs_0_);
  EXPECT_TRUE(root_dist_watching_root);
  EXPECT_TRUE(identity_dist_watching_identity);
  if (IsTlsShareHandshakerFactoryOnCredentialsEnabled()) {
    EXPECT_FALSE(root_dist_watching_identity);
    EXPECT_FALSE(identity_dist_watching_root);
  }

  sc.reset();
  EXPECT_FALSE(root_dist_watching_root);
  EXPECT_FALSE(identity_dist_watching_identity);
  root_distributor->SetWatchStatusCallback(nullptr);
  identity_distributor->SetWatchStatusCallback(nullptr);
}

TEST_F(TlsSecurityConnectorTest, ClientHandshakerFactoryConcurrentStress) {
  auto provider = MakeRefCounted<InMemoryCertificateProvider>();
  ASSERT_TRUE(provider->UpdateRoot(root_cert_0_).ok());
  ASSERT_TRUE(provider->UpdateIdentityKeyCertPair(identity_pairs_0_).ok());
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(provider);
  auto credential = MakeRefCounted<TlsCredentials>(options);

  std::atomic<bool> stop{false};
  std::thread rotator([&]() {
    int i = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      if (i % 2 == 0) {
        ASSERT_TRUE(provider->UpdateRoot(root_cert_1_).ok());
        ASSERT_TRUE(
            provider->UpdateIdentityKeyCertPair(identity_pairs_1_).ok());
      } else {
        ASSERT_TRUE(provider->UpdateRoot(root_cert_0_).ok());
        ASSERT_TRUE(
            provider->UpdateIdentityKeyCertPair(identity_pairs_0_).ok());
      }
      ++i;
    }
  });

  constexpr int kNumWorkerThreads = 8;
  constexpr int kIterationsPerThread = 25;
  std::vector<std::thread> workers;
  workers.reserve(kNumWorkerThreads);
  for (int t = 0; t < kNumWorkerThreads; ++t) {
    workers.emplace_back([&, t]() {
      std::string target = "host-" + std::to_string(t) + ".example.com:443";
      for (int i = 0; i < kIterationsPerThread; ++i) {
        ChannelArgs args;
        auto sc = credential->create_security_connector(nullptr, target.c_str(),
                                                        &args);
        ASSERT_NE(sc, nullptr);
        auto handshake_mgr = MakeRefCounted<HandshakeManager>();
        sc->add_handshakers(args, nullptr, handshake_mgr.get());
        // Drop sc and handshake_mgr on every iteration to exercise 0-to-1 and
        // 1-to-0 Orphaned() vs RefIfNonZero() races.
      }
    });
  }
  for (auto& w : workers) w.join();
  stop.store(true, std::memory_order_relaxed);
  rotator.join();
}

TEST_F(TlsSecurityConnectorTest, ServerHandshakerFactoryConcurrentStress) {
  auto provider = MakeRefCounted<InMemoryCertificateProvider>();
  ASSERT_TRUE(provider->UpdateRoot(root_cert_0_).ok());
  ASSERT_TRUE(provider->UpdateIdentityKeyCertPair(identity_pairs_0_).ok());
  auto options = MakeRefCounted<grpc_tls_credentials_options>();
  options->set_root_certificate_provider(provider);
  options->set_identity_certificate_provider(provider);
  auto credential = MakeRefCounted<TlsServerCredentials>(options);

  std::atomic<bool> stop{false};
  std::thread rotator([&]() {
    int i = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      if (i % 2 == 0) {
        ASSERT_TRUE(provider->UpdateRoot(root_cert_1_).ok());
        ASSERT_TRUE(
            provider->UpdateIdentityKeyCertPair(identity_pairs_1_).ok());
      } else {
        ASSERT_TRUE(provider->UpdateRoot(root_cert_0_).ok());
        ASSERT_TRUE(
            provider->UpdateIdentityKeyCertPair(identity_pairs_0_).ok());
      }
      ++i;
    }
  });

  constexpr int kNumWorkerThreads = 8;
  constexpr int kIterationsPerThread = 25;
  std::vector<std::thread> workers;
  workers.reserve(kNumWorkerThreads);
  for (int t = 0; t < kNumWorkerThreads; ++t) {
    workers.emplace_back([&]() {
      for (int i = 0; i < kIterationsPerThread; ++i) {
        ChannelArgs args;
        auto sc = credential->create_security_connector(args);
        ASSERT_NE(sc, nullptr);
        auto handshake_mgr = MakeRefCounted<HandshakeManager>();
        sc->add_handshakers(args, nullptr, handshake_mgr.get());
      }
    });
  }
  for (auto& w : workers) w.join();
  stop.store(true, std::memory_order_relaxed);
  rotator.join();
}

}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  grpc_core::ConfigVars::Overrides overrides;
  overrides.default_ssl_roots_file_path = CA_CERT_PATH;
  grpc_core::ConfigVars::SetOverrides(overrides);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

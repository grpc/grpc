//
//
// Copyright 2025 gRPC authors.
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
#include <grpc/grpc_security_constants.h>
#include <grpc/private_key_signer.h>

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/core/lib/iomgr/timer_manager.h"
#include "src/core/tsi/ssl_transport_security.h"
#include "src/core/tsi/transport_security.h"
#include "src/core/util/wait_for_single_owner.h"
#include "test/core/event_engine/fuzzing_event_engine/fuzzing_event_engine.h"
#include "test/core/test_util/test_config.h"
#include "test/core/test_util/tls_utils.h"
#include "test/core/tsi/transport_security_test_lib.h"
#include "gtest/gtest.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/notification.h"

#if defined(OPENSSL_IS_BORINGSSL)
#include "test/core/tsi/private_key_signer_test_util.h"

namespace grpc_core {
namespace testing {

namespace {
constexpr absl::string_view kTestCredsRelativePath = "src/core/tsi/test_creds/";
constexpr absl::string_view kMlDsaCredsRelativePath =
    "test/core/tsi/test_creds/mldsa/";

enum class OffloadParty {
  kClient,
  kServer,
};

struct OffloadCredsConfig {
  std::string ca_cert_path;
  std::string server_key_path;
  std::string server_cert_path;
  std::string client_key_path;
  std::string client_cert_path;
  std::vector<grpc_tls_signature_algorithm> signature_algorithms;
};

class SslOffloadTsiTestFixture {
 public:
  SslOffloadTsiTestFixture(OffloadParty offload_party,
                           std::shared_ptr<PrivateKeySigner> signer,
                           tsi_tls_version tls_version, std::string sni = "",
                           OffloadCredsConfig creds_config = {})
      : offload_party_(offload_party),
        signer_(std::move(signer)),
        tls_version_(tls_version),
        sni_(std::move(sni)),
        signature_algorithms_(std::move(creds_config.signature_algorithms)) {
    tsi_test_fixture_init(&base_);
    base_.test_unused_bytes = true;
    base_.vtable = &kVtable;
    if (creds_config.ca_cert_path.empty()) {
      ca_cert_ =
          GetFileContents(absl::StrCat(kTestCredsRelativePath, "ca.pem"));
      server0_key_ =
          GetFileContents(absl::StrCat(kTestCredsRelativePath, "server0.key"));
      server0_cert_ =
          GetFileContents(absl::StrCat(kTestCredsRelativePath, "server0.pem"));
      server1_key_ =
          GetFileContents(absl::StrCat(kTestCredsRelativePath, "server1.key"));
      server1_cert_ =
          GetFileContents(absl::StrCat(kTestCredsRelativePath, "server1.pem"));
      client_key_ =
          GetFileContents(absl::StrCat(kTestCredsRelativePath, "client.key"));
      client_cert_ =
          GetFileContents(absl::StrCat(kTestCredsRelativePath, "client.pem"));
    } else {
      ca_cert_ = GetFileContents(creds_config.ca_cert_path);
      server0_key_ = GetFileContents(creds_config.server_key_path);
      server0_cert_ = GetFileContents(creds_config.server_cert_path);
      client_key_ = GetFileContents(creds_config.client_key_path);
      client_cert_ = GetFileContents(creds_config.client_cert_path);
    }
    if (signer_ == nullptr) {
      if (offload_party_ == OffloadParty::kClient) {
        signer_ = std::make_shared<SyncTestPrivateKeySigner>(client_key_);
      } else if (offload_party_ == OffloadParty::kServer) {
        signer_ = std::make_shared<SyncTestPrivateKeySigner>(server0_key_);
      }
    }
    if (offload_party_ == OffloadParty::kServer) {
      // Use the given signer for the default server certificate.
      server_pem_key_cert_pairs_.emplace_back(signer_, server0_cert_);
      if (!server1_cert_.empty()) {
        server_pem_key_cert_pairs_.emplace_back(
            std::make_shared<SyncTestPrivateKeySigner>(server1_key_),
            server1_cert_);
      }
      client_pem_key_cert_pair_ = PemKeyCertPair(client_key_, client_cert_);
    } else {
      server_pem_key_cert_pairs_.emplace_back(server0_key_, server0_cert_);
      if (!server1_cert_.empty()) {
        server_pem_key_cert_pairs_.emplace_back(server1_key_, server1_cert_);
      }
      client_pem_key_cert_pair_ = PemKeyCertPair(signer_, client_cert_);
    }
  }

  void Run(bool expect_success, bool expect_success_on_client,
           grpc_event_engine::experimental::FuzzingEventEngine* event_engine) {
    expect_success_ = expect_success;
    expect_success_on_client_ = expect_success_on_client;
    tsi_test_do_handshake(&base_, event_engine);
    event_engine->TickUntilIdle();
    tsi_test_fixture_destroy(&base_);
  }

  void Shutdown() {
    if (base_.client_handshaker != nullptr) {
      tsi_handshaker_shutdown(base_.client_handshaker);
    }
    if (base_.server_handshaker != nullptr) {
      tsi_handshaker_shutdown(base_.server_handshaker);
    }
  }

  ~SslOffloadTsiTestFixture() {
    tsi_ssl_server_handshaker_factory_unref(server_handshaker_factory_);
    tsi_ssl_client_handshaker_factory_unref(client_handshaker_factory_);
  }

 private:
  static void SetupHandshakers(tsi_test_fixture* fixture) {
    auto* self = reinterpret_cast<SslOffloadTsiTestFixture*>(fixture);
    self->SetupHandshakersImpl();
  }

  void SetupHandshakersImpl() {
    // Create client handshaker factory.
    tsi_ssl_client_handshaker_options client_options;
    client_options.root_cert_info =
        std::make_shared<tsi::RootCertInfo>(ca_cert_);
    client_options.min_tls_version = tls_version_;
    client_options.max_tls_version = tls_version_;
    client_options.pem_key_cert_pairs =
        PemKeyCertPairList{client_pem_key_cert_pair_};
    if (!signature_algorithms_.empty()) {
      client_options.signature_algorithms = signature_algorithms_;
    }
    ASSERT_EQ(tsi_create_ssl_client_handshaker_factory_with_options(
                  &client_options, &client_handshaker_factory_),
              TSI_OK);

    // Create server handshaker factory.
    tsi_ssl_server_handshaker_options server_options;
    server_options.root_cert_info =
        std::make_shared<tsi::RootCertInfo>(ca_cert_);
    server_options.client_certificate_request =
        TSI_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY;
    server_options.min_tls_version = tls_version_;
    server_options.max_tls_version = tls_version_;
    server_options.key_cert_pairs_or_selector = server_pem_key_cert_pairs_;
    if (!signature_algorithms_.empty()) {
      server_options.signature_algorithms = signature_algorithms_;
    }
    ASSERT_EQ(tsi_create_ssl_server_handshaker_factory_with_options(
                  &server_options, &server_handshaker_factory_),
              TSI_OK);

    // Create handshakers.
    tsi_handshaker* client_hs;
    tsi_handshaker* server_hs;
    ASSERT_EQ(
        tsi_ssl_client_handshaker_factory_create_handshaker(
            client_handshaker_factory_, sni_.empty() ? nullptr : sni_.c_str(),
            0, 0, std::nullopt, /*collection_scope=*/nullptr,
            /*target=*/sni_, /*locality=*/"",
            /*backend_service=*/"", &client_hs),
        TSI_OK);
    ASSERT_EQ(tsi_ssl_server_handshaker_factory_create_handshaker(
                  server_handshaker_factory_, 0, 0,
                  /*collection_scope=*/nullptr, &server_hs),
              TSI_OK);
    base_.client_handshaker = client_hs;
    base_.server_handshaker = server_hs;
  }

  static void CheckHandshakerPeers(tsi_test_fixture* fixture) {
    auto* self = reinterpret_cast<SslOffloadTsiTestFixture*>(fixture);
    self->CheckHandshakerPeersImpl();
  }

  void CheckHandshakerPeersImpl() {
    if (expect_success_) {
      tsi_peer peer;
      EXPECT_EQ(tsi_handshaker_result_extract_peer(base_.client_result, &peer),
                TSI_OK);
      if (!sni_.empty()) {
        EXPECT_EQ(tsi_ssl_peer_matches_name(&peer, sni_), 1);
      }
      tsi_peer_destruct(&peer);
      EXPECT_EQ(tsi_handshaker_result_extract_peer(base_.server_result, &peer),
                TSI_OK);
      tsi_peer_destruct(&peer);
    } else {
      EXPECT_EQ(base_.client_result != nullptr, expect_success_on_client_);
      EXPECT_EQ(base_.server_result, nullptr);
    }
  }

  static void Destruct(tsi_test_fixture* /*fixture*/) {
    // We don't delete here because we are managed by std::shared_ptr.
  }

  tsi_test_fixture base_;  // MUST BE FIRST
  static struct tsi_test_fixture_vtable kVtable;

  tsi_ssl_server_handshaker_factory* server_handshaker_factory_ = nullptr;
  tsi_ssl_client_handshaker_factory* client_handshaker_factory_ = nullptr;
  std::string ca_cert_;
  std::string server0_key_;
  std::string server0_cert_;
  std::string server1_key_;
  std::string server1_cert_;
  std::string client_key_;
  std::string client_cert_;
  PemKeyCertPairList server_pem_key_cert_pairs_;
  PemKeyCertPair client_pem_key_cert_pair_;
  OffloadParty offload_party_;
  std::shared_ptr<PrivateKeySigner> signer_;
  tsi_tls_version tls_version_;
  std::string sni_;
  std::vector<grpc_tls_signature_algorithm> signature_algorithms_;
  bool expect_success_ = false;
  bool expect_success_on_client_ = false;
};

struct tsi_test_fixture_vtable SslOffloadTsiTestFixture::kVtable = {
    &SslOffloadTsiTestFixture::SetupHandshakers,
    &SslOffloadTsiTestFixture::CheckHandshakerPeers,
    &SslOffloadTsiTestFixture::Destruct};

class PrivateKeyOffloadTest : public ::testing::TestWithParam<tsi_tls_version> {
 protected:
  void SetUp() override {
    // Without this the test had a failure dealing with grpc timers on TSAN
    grpc_timer_manager_set_start_threaded(false);
    event_engine_ =
        std::make_shared<grpc_event_engine::experimental::FuzzingEventEngine>(
            grpc_event_engine::experimental::FuzzingEventEngine::Options(),
            fuzzing_event_engine::Actions());
    grpc_init();
  }

  void TearDown() override {
    ExecCtx exec_ctx;
    event_engine_->FuzzingDone();
    exec_ctx.Flush();
    event_engine_->TickUntilIdle();
    event_engine_->UnsetGlobalHooks();
    WaitForSingleOwner(std::move(event_engine_));
    grpc_shutdown_blocking();
  }

  std::shared_ptr<grpc_event_engine::experimental::FuzzingEventEngine>
      event_engine_;
};

// Verifies that server-side signing offload succeeds without SNI.
TEST_P(PrivateKeyOffloadTest, OffloadOnServerSucceedsWithoutSNI) {
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer, nullptr, GetParam());
  fixture->Run(/*expect_success=*/true, /*expect_success_on_client*/ true,
               event_engine_.get());
}

// Verifies that server-side signing offload succeeds with SNI match.
TEST_P(PrivateKeyOffloadTest, OffloadOnServerSucceedsWithSNI) {
  // This signer should not be invoked because SNI should match server1.key.
  auto signer = std::make_shared<SyncTestPrivateKeySigner>(
      GetFileContents(absl::StrCat(kTestCredsRelativePath, "server0.key")),
      SyncTestPrivateKeySigner::Mode::kInvalidSignature);
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer, signer, GetParam(), "bar.test.google.fr");
  fixture->Run(/*expect_success=*/true, /*expect_success_on_client*/ true,
               event_engine_.get());
}

// Verifies that client-side signing offload succeeds.
TEST_P(PrivateKeyOffloadTest, OffloadOnClientSucceeds) {
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kClient, nullptr, GetParam());
  fixture->Run(/*expect_success=*/true, /*expect_success_on_client*/ true,
               event_engine_.get());
}

// Verifies that providing a completely malformed signature string on the server
// fails the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithBadSignatureOnServer) {
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer,
      std::make_shared<SyncTestPrivateKeySigner>(
          "", SyncTestPrivateKeySigner::Mode::kInvalidSignature),
      GetParam());
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
}

// Verifies that providing a completely malformed signature string on the client
// fails the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithBadSignatureOnClient) {
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kClient,
      std::make_shared<SyncTestPrivateKeySigner>(
          "", SyncTestPrivateKeySigner::Mode::kInvalidSignature),
      GetParam());
  fixture->Run(
      /*expect_success=*/false,
      /*expect_success_on_client*/ GetParam() == tsi_tls_version::TSI_TLS1_3,
      event_engine_.get());
}

// Verifies that an error returned by a synchronous signer on the server fails
// the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithSignerErrorOnServer) {
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer,
      std::make_shared<SyncTestPrivateKeySigner>(
          "", SyncTestPrivateKeySigner::Mode::kError),
      GetParam());
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
}

// Verifies that an error returned by a synchronous signer on the client fails
// the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithSignerErrorOnClient) {
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kClient,
      std::make_shared<SyncTestPrivateKeySigner>(
          "", SyncTestPrivateKeySigner::Mode::kError),
      GetParam());
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
}

// Verifies that an error returned by an asynchronous signer on the server fails
// the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithAsyncSignerErrorOnServer) {
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer,
      std::make_shared<AsyncTestPrivateKeySigner>(
          "", event_engine_, AsyncTestPrivateKeySigner::Mode::kError),
      GetParam());
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
}

// Verifies that an error returned by an asynchronous signer on the client fails
// the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithAsyncSignerErrorOnClient) {
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kClient,
      std::make_shared<AsyncTestPrivateKeySigner>(
          "", event_engine_, AsyncTestPrivateKeySigner::Mode::kError),
      GetParam());
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
}

// Verifies that providing a signature from the wrong key synchronously on the
// server fails the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithInvalidSignatureOnServer) {
  std::string server_key =
      GetFileContents(absl::StrCat(kTestCredsRelativePath, "server1.key"));
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer,
      std::make_shared<SyncTestPrivateKeySigner>(server_key), GetParam());
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
}

// Verifies that providing a signature from the wrong key synchronously on the
// client fails the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithInvalidSignatureOnClient) {
  std::string client_key =
      GetFileContents(absl::StrCat(kTestCredsRelativePath, "client1.key"));
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kClient,
      std::make_shared<SyncTestPrivateKeySigner>(client_key), GetParam());
  fixture->Run(
      /*expect_success=*/false,
      /*expect_success_on_client*/ GetParam() == tsi_tls_version::TSI_TLS1_3,
      event_engine_.get());
}

// Verifies that providing a signature from the wrong key asynchronously on the
// server fails the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithAsyncInvalidSignatureOnServer) {
  std::string server_key =
      GetFileContents(absl::StrCat(kTestCredsRelativePath, "server1.key"));
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer,
      std::make_shared<AsyncTestPrivateKeySigner>(server_key, event_engine_),
      GetParam());
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
}

// Verifies that providing a signature from the wrong key asynchronously on the
// client fails the handshake.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithAsyncInvalidSignatureOnClient) {
  std::string client_key =
      GetFileContents(absl::StrCat(kTestCredsRelativePath, "client1.key"));
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kClient,
      std::make_shared<AsyncTestPrivateKeySigner>(client_key, event_engine_),
      GetParam());
  fixture->Run(
      /*expect_success=*/false,
      /*expect_success_on_client*/ GetParam() == tsi_tls_version::TSI_TLS1_3,
      event_engine_.get());
}

// Verifies that server-side async signing is correctly cancelled when the
// handshaker is shut down.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithSignCancelledOnServer) {
  std::string server_key =
      GetFileContents(absl::StrCat(kTestCredsRelativePath, "server1.key"));
  auto signer =
      std::make_shared<AsyncTestPrivateKeySigner>(server_key, event_engine_);
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer, std::static_pointer_cast<PrivateKeySigner>(signer),
      GetParam());
  event_engine_->RunAfter(std::chrono::seconds(1),
                          [fixture]() { fixture->Shutdown(); });
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
  EXPECT_TRUE(signer->WasCancelled());
}

// Verifies that client-side async signing is correctly cancelled when the
// handshaker is shut down.
TEST_P(PrivateKeyOffloadTest, OffloadFailsWithSignCancelledOnClient) {
  std::string client_key =
      GetFileContents(absl::StrCat(kTestCredsRelativePath, "client.key"));
  auto signer =
      std::make_shared<AsyncTestPrivateKeySigner>(client_key, event_engine_);
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kClient, std::static_pointer_cast<PrivateKeySigner>(signer),
      GetParam());
  event_engine_->RunAfter(std::chrono::seconds(1),
                          [fixture]() { fixture->Shutdown(); });
  fixture->Run(/*expect_success=*/false, /*expect_success_on_client*/ false,
               event_engine_.get());
  EXPECT_TRUE(signer->WasCancelled());
}

// Verifies that server-side signing offload succeeds with ML-DSA-44.
TEST_P(PrivateKeyOffloadTest, OffloadOnServerSucceedsWithMlDsa44) {
  if (GetParam() == tsi_tls_version::TSI_TLS1_2) {
    GTEST_SKIP() << "ML-DSA requires TLS 1.3.";
  }
  std::string server_key = GetFileContents(
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa44.key"));
  auto signer = std::make_shared<SyncTestPrivateKeySigner>(server_key);
  OffloadCredsConfig creds_config;
  creds_config.ca_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "ca_mldsa44.pem");
  creds_config.server_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa44.key");
  creds_config.server_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa44.pem");
  creds_config.client_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa44.key");
  creds_config.client_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa44.pem");
  creds_config.signature_algorithms = {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_44};
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer, signer, GetParam(), /*sni=*/"",
      std::move(creds_config));
  fixture->Run(/*expect_success=*/true, /*expect_success_on_client=*/true,
               event_engine_.get());
  EXPECT_EQ(signer->observed_signature_algorithm(),
            PrivateKeySigner::SignatureAlgorithm::kMlDsa44);
}

// Verifies that server-side signing offload succeeds with ML-DSA-65.
TEST_P(PrivateKeyOffloadTest, OffloadOnServerSucceedsWithMlDsa65) {
  if (GetParam() == tsi_tls_version::TSI_TLS1_2) {
    GTEST_SKIP() << "ML-DSA requires TLS 1.3.";
  }
  std::string server_key = GetFileContents(
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa65.key"));
  auto signer = std::make_shared<SyncTestPrivateKeySigner>(server_key);
  OffloadCredsConfig creds_config;
  creds_config.ca_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "ca_mldsa65.pem");
  creds_config.server_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa65.key");
  creds_config.server_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa65.pem");
  creds_config.client_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa65.key");
  creds_config.client_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa65.pem");
  creds_config.signature_algorithms = {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65};
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer, signer, GetParam(), /*sni=*/"",
      std::move(creds_config));
  fixture->Run(/*expect_success=*/true, /*expect_success_on_client=*/true,
               event_engine_.get());
  EXPECT_EQ(signer->observed_signature_algorithm(),
            PrivateKeySigner::SignatureAlgorithm::kMlDsa65);
}

// Verifies that server-side signing offload succeeds with ML-DSA-87.
TEST_P(PrivateKeyOffloadTest, OffloadOnServerSucceedsWithMlDsa87) {
  if (GetParam() == tsi_tls_version::TSI_TLS1_2) {
    GTEST_SKIP() << "ML-DSA requires TLS 1.3.";
  }
  std::string server_key = GetFileContents(
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa87.key"));
  auto signer = std::make_shared<SyncTestPrivateKeySigner>(server_key);
  OffloadCredsConfig creds_config;
  creds_config.ca_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "ca_mldsa87.pem");
  creds_config.server_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa87.key");
  creds_config.server_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa87.pem");
  creds_config.client_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa87.key");
  creds_config.client_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa87.pem");
  creds_config.signature_algorithms = {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87};
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer, signer, GetParam(), /*sni=*/"",
      std::move(creds_config));
  fixture->Run(/*expect_success=*/true, /*expect_success_on_client=*/true,
               event_engine_.get());
  EXPECT_EQ(signer->observed_signature_algorithm(),
            PrivateKeySigner::SignatureAlgorithm::kMlDsa87);
}

// Verifies that async server-side signing offload succeeds with ML-DSA-87.
TEST_P(PrivateKeyOffloadTest, OffloadOnServerAsyncSucceedsWithMlDsa87) {
  if (GetParam() == tsi_tls_version::TSI_TLS1_2) {
    GTEST_SKIP() << "ML-DSA requires TLS 1.3.";
  }
  std::string server_key = GetFileContents(
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa87.key"));
  auto signer =
      std::make_shared<AsyncTestPrivateKeySigner>(server_key, event_engine_);
  OffloadCredsConfig creds_config;
  creds_config.ca_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "ca_mldsa87.pem");
  creds_config.server_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa87.key");
  creds_config.server_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa87.pem");
  creds_config.client_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa87.key");
  creds_config.client_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa87.pem");
  creds_config.signature_algorithms = {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87};
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kServer, signer, GetParam(), /*sni=*/"",
      std::move(creds_config));
  fixture->Run(/*expect_success=*/true, /*expect_success_on_client=*/true,
               event_engine_.get());
  EXPECT_EQ(signer->observed_signature_algorithm(),
            PrivateKeySigner::SignatureAlgorithm::kMlDsa87);
}

// Verifies that client-side signing offload succeeds with ML-DSA-87.
TEST_P(PrivateKeyOffloadTest, OffloadOnClientSucceedsWithMlDsa87) {
  if (GetParam() == tsi_tls_version::TSI_TLS1_2) {
    GTEST_SKIP() << "ML-DSA requires TLS 1.3.";
  }
  std::string client_key = GetFileContents(
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa87.key"));
  auto signer = std::make_shared<SyncTestPrivateKeySigner>(client_key);
  OffloadCredsConfig creds_config;
  creds_config.ca_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "ca_mldsa87.pem");
  creds_config.server_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa87.key");
  creds_config.server_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "server_mldsa87.pem");
  creds_config.client_key_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa87.key");
  creds_config.client_cert_path =
      absl::StrCat(kMlDsaCredsRelativePath, "client_mldsa87.pem");
  creds_config.signature_algorithms = {GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87};
  auto fixture = std::make_shared<SslOffloadTsiTestFixture>(
      OffloadParty::kClient, signer, GetParam(), /*sni=*/"",
      std::move(creds_config));
  fixture->Run(/*expect_success=*/true, /*expect_success_on_client=*/true,
               event_engine_.get());
  EXPECT_EQ(signer->observed_signature_algorithm(),
            PrivateKeySigner::SignatureAlgorithm::kMlDsa87);
}

std::string TestNameSuffix(
    const ::testing::TestParamInfo<tsi_tls_version>& version) {
  if (version.param == tsi_tls_version::TSI_TLS1_2) return "TLS_1_2";
  return "TLS_1_3";
}

INSTANTIATE_TEST_SUITE_P(PrivateKeyOffloadTest, PrivateKeyOffloadTest,
                         ::testing::Values(tsi_tls_version::TSI_TLS1_2,
                                           tsi_tls_version::TSI_TLS1_3),
                         TestNameSuffix);

}  // namespace
}  // namespace testing
}  // namespace grpc_core

#endif  // OPENSSL_IS_BORINGSSL

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

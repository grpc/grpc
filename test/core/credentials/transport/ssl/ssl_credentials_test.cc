//
//
// Copyright 2017 gRPC authors.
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

#include "src/core/credentials/transport/ssl/ssl_credentials.h"

#include <grpc/credentials.h>
#include <grpc/grpc_security.h>
#include <grpc/grpc_security_constants.h>
#include <grpc/support/alloc.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <thread>
#include <vector>

#include "src/core/credentials/transport/tls/ssl_utils.h"
#include "src/core/handshaker/handshaker.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/tsi/ssl_transport_security.h"
#include "src/core/util/ref_counted_ptr.h"
#include "test/core/test_util/test_config.h"
#include "test/core/test_util/tls_utils.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"

using grpc_core::ChannelArgs;
using grpc_core::ExecCtx;
using grpc_core::HandshakeManager;
using grpc_core::MakeRefCounted;
using grpc_core::RefCountedPtr;

constexpr char kCaCertPath[] = "src/core/tsi/test_creds/ca.pem";
constexpr char kServerCertPath[] = "src/core/tsi/test_creds/server1.pem";
constexpr char kServerKeyPath[] = "src/core/tsi/test_creds/server1.key";

TEST(SslCredentialsTest, ConvertGrpcToTsiCertPairs) {
  grpc_ssl_pem_key_cert_pair grpc_pairs[] = {{"private_key1", "cert_chain1"},
                                             {"private_key2", "cert_chain2"},
                                             {"private_key3", "cert_chain3"}};
  const size_t num_pairs = 3;

  {
    grpc_core::PemKeyCertPairList key_cert_pairs =
        grpc_convert_grpc_to_key_cert_pairs(grpc_pairs, 0);
    ASSERT_EQ(key_cert_pairs.size(), 0);
  }

  {
    grpc_core::PemKeyCertPairList key_cert_pairs =
        grpc_convert_grpc_to_key_cert_pairs(grpc_pairs, num_pairs);

    ASSERT_NE(key_cert_pairs.size(), 0);
    for (size_t i = 0; i < num_pairs; i++) {
      EXPECT_THAT(
          key_cert_pairs[i].private_key(),
          ::testing::VariantWith<std::string>(grpc_pairs[i].private_key));
      ASSERT_EQ(strncmp(grpc_pairs[i].cert_chain,
                        key_cert_pairs[i].cert_chain().c_str(),
                        strlen(grpc_pairs[i].cert_chain)),
                0);
    }
  }
}

class SslLeafHashComparatorTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ctx1_ = MakeRefCounted<grpc_auth_context>(nullptr);
    ctx2_ = MakeRefCounted<grpc_auth_context>(nullptr);
  }

  void TearDown() override {
    ctx1_.reset();
    ctx2_.reset();
  }

  RefCountedPtr<grpc_auth_context> ctx1_;
  RefCountedPtr<grpc_auth_context> ctx2_;
};

TEST_F(SslLeafHashComparatorTest, BothEmpty) {
  EXPECT_FALSE(SslLeafHashComparator(ctx1_.get(), ctx2_.get()));
}

TEST_F(SslLeafHashComparatorTest, OneEmpty) {
  grpc_auth_context_add_cstring_property(
      ctx1_.get(), GRPC_X509_PEM_CERT_PROPERTY_NAME, "cert");
  EXPECT_FALSE(SslLeafHashComparator(ctx1_.get(), ctx2_.get()));
  EXPECT_FALSE(SslLeafHashComparator(ctx2_.get(), ctx1_.get()));
}

TEST_F(SslLeafHashComparatorTest, Match) {
  grpc_auth_context_add_cstring_property(
      ctx1_.get(), GRPC_X509_PEM_CERT_PROPERTY_NAME, "cert");
  grpc_auth_context_add_cstring_property(
      ctx2_.get(), GRPC_X509_PEM_CERT_PROPERTY_NAME, "cert");
  EXPECT_TRUE(SslLeafHashComparator(ctx1_.get(), ctx2_.get()));
}

TEST_F(SslLeafHashComparatorTest, Mismatch) {
  grpc_auth_context_add_cstring_property(
      ctx1_.get(), GRPC_X509_PEM_CERT_PROPERTY_NAME, "cert1");
  grpc_auth_context_add_cstring_property(
      ctx2_.get(), GRPC_X509_PEM_CERT_PROPERTY_NAME, "cert2");
  EXPECT_FALSE(SslLeafHashComparator(ctx1_.get(), ctx2_.get()));
}

TEST_F(SslLeafHashComparatorTest, IgnoresOtherProperties) {
  grpc_auth_context_add_cstring_property(
      ctx1_.get(), GRPC_X509_PEM_CERT_PROPERTY_NAME, "cert");
  grpc_auth_context_add_cstring_property(ctx1_.get(), "other_prop", "val1");

  grpc_auth_context_add_cstring_property(
      ctx2_.get(), GRPC_X509_PEM_CERT_PROPERTY_NAME, "cert");
  grpc_auth_context_add_cstring_property(ctx2_.get(), "other_prop", "val2");

  EXPECT_TRUE(SslLeafHashComparator(ctx1_.get(), ctx2_.get()));
}

struct ServerCertFiles {
  std::string ca_cert;
  std::string cert;
  std::string key;
};

// Reports a new certificate config for every connection, so that every
// handshake replaces the connector's handshaker factory.
grpc_ssl_certificate_config_reload_status AlwaysReloadCertConfig(
    void* user_data, grpc_ssl_server_certificate_config** config) {
  const auto* files = static_cast<const ServerCertFiles*>(user_data);
  grpc_ssl_pem_key_cert_pair key_cert_pair = {files->key.c_str(),
                                              files->cert.c_str()};
  *config = grpc_ssl_server_certificate_config_create(files->ca_cert.c_str(),
                                                      &key_cert_pair, 1);
  return GRPC_SSL_CERTIFICATE_CONFIG_RELOAD_NEW;
}

// Regression test for https://github.com/grpc/grpc/issues/36693: a handshaker
// must not be created from a factory that a concurrent reload already freed.
TEST(SslServerSecurityConnectorTest, ConcurrentReloadAndHandshakerCreation) {
  constexpr int kNumThreads = 32;
  constexpr int kNumHandshakesPerThread = 50;
  ServerCertFiles files = {grpc_core::testing::GetFileContents(kCaCertPath),
                           grpc_core::testing::GetFileContents(kServerCertPath),
                           grpc_core::testing::GetFileContents(kServerKeyPath)};
  grpc_server_credentials* creds =
      grpc_ssl_server_credentials_create_with_options(
          grpc_ssl_server_credentials_create_options_using_config_fetcher(
              GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE, AlwaysReloadCertConfig,
              &files));
  ASSERT_NE(creds, nullptr);
  RefCountedPtr<grpc_server_security_connector> connector =
      creds->create_security_connector(ChannelArgs());
  ASSERT_NE(connector, nullptr);
  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&connector]() {
      for (int j = 0; j < kNumHandshakesPerThread; ++j) {
        ExecCtx exec_ctx;
        auto handshake_mgr = MakeRefCounted<HandshakeManager>();
        connector->add_handshakers(
            ChannelArgs(), /*interested_parties=*/nullptr, handshake_mgr.get());
        handshake_mgr->Shutdown(absl::OkStatus());
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  connector.reset();
  grpc_server_credentials_release(creds);
}

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestGrpcScope grpc_scope;
  return RUN_ALL_TESTS();
}

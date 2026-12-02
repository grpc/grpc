// Copyright 2021 gRPC authors.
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

#include "src/core/call/evaluate_args.h"

#include <grpc/grpc.h>
#include <grpc/grpc_security_constants.h>

#include <optional>

#include "src/core/credentials/transport/tls/tls_utils.h"
#include "src/core/lib/address_utils/sockaddr_utils.h"
#include "src/core/lib/iomgr/resolved_address.h"
#include "src/core/transport/auth_context.h"
#include "test/core/test_util/evaluate_args_test_util.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace grpc_core {

class EvaluateArgsTest : public ::testing::Test {
 protected:
  EvaluateArgsTestUtil util_;
};

TEST_F(EvaluateArgsTest, EmptyMetadata) {
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_THAT(args.GetPath(), ::testing::IsEmpty());
  EXPECT_THAT(args.GetMethod(), ::testing::IsEmpty());
  EXPECT_THAT(args.GetAuthority(), ::testing::IsEmpty());
  EXPECT_EQ(args.GetHeaderValue("some_key", nullptr), std::nullopt);
}

TEST_F(EvaluateArgsTest, GetPathSuccess) {
  util_.AddPairToMetadata(":path", "/expected/path");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetPath(), "/expected/path");
}

TEST_F(EvaluateArgsTest, GetAuthoritySuccess) {
  util_.AddPairToMetadata(":authority", "test.google.com");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetAuthority(), "test.google.com");
}

TEST_F(EvaluateArgsTest, GetAuthorityFallsBackToHostHeader) {
  util_.AddPairToMetadata("host", "host.google.com");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetAuthority(), "host.google.com");
}

TEST_F(EvaluateArgsTest, GetAuthorityPrefersAuthorityOverHostHeader) {
  util_.AddPairToMetadata(":authority", "test.google.com");
  util_.AddPairToMetadata("host", "host.google.com");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetAuthority(), "test.google.com");
}

TEST_F(EvaluateArgsTest, GetMethodSuccess) {
  util_.AddPairToMetadata(":method", "GET");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetMethod(), "GET");
}

TEST_F(EvaluateArgsTest, GetHeaderValueSuccess) {
  util_.AddPairToMetadata("key123", "value123");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  std::string concatenated_value;
  std::optional<absl::string_view> value =
      args.GetHeaderValue("key123", &concatenated_value);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(value.value(), "value123");
}

TEST_F(EvaluateArgsTest, GetHeaderValueAliasesHost) {
  util_.AddPairToMetadata(":authority", "test.google.com");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  std::string concatenated_value;
  std::optional<absl::string_view> value =
      args.GetHeaderValue("host", &concatenated_value);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(value.value(), "test.google.com");
}

TEST_F(EvaluateArgsTest, GetHeaderValueHostPrefersAuthority) {
  util_.AddPairToMetadata("host", "host.google.com");
  util_.AddPairToMetadata(":authority", "test.google.com");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  std::string concatenated_value;
  EXPECT_EQ(args.GetAuthority(), "test.google.com");
  EXPECT_EQ(args.GetHeaderValue("host", &concatenated_value),
            "test.google.com");
  EXPECT_EQ(args.GetHeaderValue(":authority", &concatenated_value),
            "test.google.com");
}

TEST_F(EvaluateArgsTest, GetHeaderValueAuthorityFallsBackToHost) {
  util_.AddPairToMetadata("host", "host.google.com");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  std::string concatenated_value;
  EXPECT_EQ(args.GetHeaderValue(":authority", &concatenated_value),
            "host.google.com");
  EXPECT_EQ(args.GetHeaderValue("host", &concatenated_value),
            "host.google.com");
}

TEST_F(EvaluateArgsTest, GetHeaderValueHostAndAuthorityAbsent) {
  EvaluateArgs args = util_.MakeEvaluateArgs();
  std::string concatenated_value;
  EXPECT_EQ(args.GetHeaderValue(":authority", &concatenated_value),
            std::nullopt);
  EXPECT_EQ(args.GetHeaderValue("host", &concatenated_value), std::nullopt);
}

TEST_F(EvaluateArgsTest, TestLocalAddressAndPort) {
  util_.SetLocalEndpoint("ipv6:[2001:0db8:85a3:0000:0000:8a2e:0370:7334]:456");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  grpc_resolved_address local_address = args.GetLocalAddress();
  EXPECT_EQ(grpc_sockaddr_to_uri(&local_address).value(),
            "ipv6:%5B2001:db8:85a3::8a2e:370:7334%5D:456");
  EXPECT_EQ(args.GetLocalAddressString(),
            "2001:0db8:85a3:0000:0000:8a2e:0370:7334");
  EXPECT_EQ(args.GetLocalPort(), 456);
}

TEST_F(EvaluateArgsTest, TestPeerAddressAndPort) {
  util_.SetPeerEndpoint("ipv4:255.255.255.255:123");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  grpc_resolved_address peer_address = args.GetPeerAddress();
  EXPECT_EQ(grpc_sockaddr_to_uri(&peer_address).value(),
            "ipv4:255.255.255.255:123");
  EXPECT_EQ(args.GetPeerAddressString(), "255.255.255.255");
  EXPECT_EQ(args.GetPeerPort(), 123);
}

// An endpoint address that is absent is reported as an empty (zero-length)
// sockaddr, not as indeterminate bytes.
TEST_F(EvaluateArgsTest, TestUnsetAddresses) {
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetLocalAddress().len, 0);
  EXPECT_EQ(args.GetPeerAddress().len, 0);
  EXPECT_EQ(args.GetLocalPort(), 0);
  EXPECT_EQ(args.GetPeerPort(), 0);
  EXPECT_TRUE(args.GetLocalAddressString().empty());
  EXPECT_TRUE(args.GetPeerAddressString().empty());
}

// Same for an address that is not an IPv4 or IPv6 address, such as a unix
// domain socket, which EvaluateArgs does not convert to a sockaddr.
TEST_F(EvaluateArgsTest, TestNonIpAddresses) {
  util_.SetLocalEndpoint("unix:/tmp/grpc-evaluate-args-test.sock");
  util_.SetPeerEndpoint("unix:/tmp/grpc-evaluate-args-test.sock");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetLocalAddress().len, 0);
  EXPECT_EQ(args.GetPeerAddress().len, 0);
}

TEST_F(EvaluateArgsTest, EmptyAuthContext) {
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetTransportSecurityType().empty());
  EXPECT_TRUE(args.GetSpiffeId().empty());
  EXPECT_TRUE(args.GetUriSans().empty());
  EXPECT_TRUE(args.GetDnsSans().empty());
  EXPECT_TRUE(args.GetSubject().empty());
  EXPECT_TRUE(args.GetCommonName().empty());
  EXPECT_TRUE(args.GetRequestedServerName().empty());
  EXPECT_TRUE(args.GetTlsVersion().empty());
  EXPECT_TRUE(args.GetLocalPrincipal().empty());
  EXPECT_TRUE(args.GetPeerPrincipal().empty());
}

TEST_F(EvaluateArgsTest, GetTransportSecurityTypeSuccessOneProperty) {
  util_.AddPropertyToAuthContext(GRPC_TRANSPORT_SECURITY_TYPE_PROPERTY_NAME,
                                 "ssl");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetTransportSecurityType(), "ssl");
}

TEST_F(EvaluateArgsTest, GetTransportSecurityTypeFailDuplicateProperty) {
  util_.AddPropertyToAuthContext(GRPC_TRANSPORT_SECURITY_TYPE_PROPERTY_NAME,
                                 "type1");
  util_.AddPropertyToAuthContext(GRPC_TRANSPORT_SECURITY_TYPE_PROPERTY_NAME,
                                 "type2");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetTransportSecurityType().empty());
}

TEST_F(EvaluateArgsTest, GetSpiffeIdSuccessOneProperty) {
  util_.AddPropertyToAuthContext(GRPC_PEER_SPIFFE_ID_PROPERTY_NAME, "id123");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetSpiffeId(), "id123");
}

TEST_F(EvaluateArgsTest, GetSpiffeIdFailDuplicateProperty) {
  util_.AddPropertyToAuthContext(GRPC_PEER_SPIFFE_ID_PROPERTY_NAME, "id123");
  util_.AddPropertyToAuthContext(GRPC_PEER_SPIFFE_ID_PROPERTY_NAME, "id456");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetSpiffeId().empty());
}

TEST_F(EvaluateArgsTest, GetUriSanSuccessMultipleProperties) {
  util_.AddPropertyToAuthContext(GRPC_PEER_URI_PROPERTY_NAME, "foo");
  util_.AddPropertyToAuthContext(GRPC_PEER_URI_PROPERTY_NAME, "bar");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_THAT(args.GetUriSans(), ::testing::ElementsAre("foo", "bar"));
}

TEST_F(EvaluateArgsTest, GetDnsSanSuccessMultipleProperties) {
  util_.AddPropertyToAuthContext(GRPC_PEER_DNS_PROPERTY_NAME, "foo");
  util_.AddPropertyToAuthContext(GRPC_PEER_DNS_PROPERTY_NAME, "bar");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_THAT(args.GetDnsSans(), ::testing::ElementsAre("foo", "bar"));
}

TEST_F(EvaluateArgsTest, GetCommonNameSuccessOneProperty) {
  util_.AddPropertyToAuthContext(GRPC_X509_CN_PROPERTY_NAME, "server123");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetCommonName(), "server123");
}

TEST_F(EvaluateArgsTest, GetCommonNameFailDuplicateProperty) {
  util_.AddPropertyToAuthContext(GRPC_X509_CN_PROPERTY_NAME, "server123");
  util_.AddPropertyToAuthContext(GRPC_X509_CN_PROPERTY_NAME, "server456");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetCommonName().empty());
}

TEST_F(EvaluateArgsTest, GetSubjectSuccessOneProperty) {
  util_.AddPropertyToAuthContext(GRPC_X509_SUBJECT_PROPERTY_NAME,
                                 "CN=abc,OU=Google");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetSubject(), "CN=abc,OU=Google");
}

TEST_F(EvaluateArgsTest, GetSubjectFailDuplicateProperty) {
  util_.AddPropertyToAuthContext(GRPC_X509_SUBJECT_PROPERTY_NAME,
                                 "CN=abc,OU=Google");
  util_.AddPropertyToAuthContext(GRPC_X509_SUBJECT_PROPERTY_NAME,
                                 "CN=def,OU=Google");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetSubject().empty());
}

TEST_F(EvaluateArgsTest, GetRequestedServerNameSuccessOneProperty) {
  util_.AddPropertyToAuthContext(GRPC_SSL_REQUESTED_SERVER_NAME_PROPERTY_NAME,
                                 "test.domain.com");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetRequestedServerName(), "test.domain.com");
}

TEST_F(EvaluateArgsTest, GetRequestedServerNameFailDuplicateProperty) {
  util_.AddPropertyToAuthContext(GRPC_SSL_REQUESTED_SERVER_NAME_PROPERTY_NAME,
                                 "server1");
  util_.AddPropertyToAuthContext(GRPC_SSL_REQUESTED_SERVER_NAME_PROPERTY_NAME,
                                 "server2");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetRequestedServerName().empty());
}

TEST_F(EvaluateArgsTest, GetTlsVersionSuccessOneProperty) {
  util_.AddPropertyToAuthContext(GRPC_SSL_TLS_VERSION_PROPERTY_NAME, "TLSv1.3");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetTlsVersion(), "TLSv1.3");
}

TEST_F(EvaluateArgsTest, GetTlsVersionFailDuplicateProperty) {
  util_.AddPropertyToAuthContext(GRPC_SSL_TLS_VERSION_PROPERTY_NAME, "TLSv1.2");
  util_.AddPropertyToAuthContext(GRPC_SSL_TLS_VERSION_PROPERTY_NAME, "TLSv1.3");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetTlsVersion().empty());
}

TEST_F(EvaluateArgsTest, GetLocalPrincipalSuccessOneProperty) {
  util_.AddPropertyToAuthContext(GRPC_X509_LOCAL_PRINCIPAL_PROPERTY_NAME,
                                 "spiffe://foo.com/server");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetLocalPrincipal(), "spiffe://foo.com/server");
}

// The peer's identity properties must not be reported as the local principal.
TEST_F(EvaluateArgsTest, GetLocalPrincipalIgnoresPeerProperties) {
  util_.AddPropertyToAuthContext(GRPC_PEER_URI_PROPERTY_NAME,
                                 "spiffe://foo.com/client");
  util_.AddPropertyToAuthContext(GRPC_PEER_DNS_PROPERTY_NAME,
                                 "client.example.com");
  util_.AddPropertyToAuthContext(GRPC_X509_SUBJECT_PROPERTY_NAME,
                                 "CN=client,OU=Google");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetLocalPrincipal().empty());
}

// The local principal must not be reported as any of the peer's identities.
TEST_F(EvaluateArgsTest, PeerAccessorsIgnoreLocalPrincipal) {
  util_.AddPropertyToAuthContext(GRPC_X509_LOCAL_PRINCIPAL_PROPERTY_NAME,
                                 "spiffe://foo.com/server");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetSpiffeId().empty());
  EXPECT_TRUE(args.GetUriSans().empty());
  EXPECT_TRUE(args.GetDnsSans().empty());
  EXPECT_TRUE(args.GetSubject().empty());
  EXPECT_TRUE(args.GetPeerPrincipal().empty());
}

TEST_F(EvaluateArgsTest, GetLocalPrincipalFailDuplicateProperty) {
  util_.AddPropertyToAuthContext(GRPC_X509_LOCAL_PRINCIPAL_PROPERTY_NAME,
                                 "uri1");
  util_.AddPropertyToAuthContext(GRPC_X509_LOCAL_PRINCIPAL_PROPERTY_NAME,
                                 "uri2");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_TRUE(args.GetLocalPrincipal().empty());
}

// The first non-empty URI SAN takes precedence over DNS SANs and the subject.
TEST_F(EvaluateArgsTest, GetPeerPrincipalPrefersUriSan) {
  util_.AddPropertyToAuthContext(GRPC_PEER_URI_PROPERTY_NAME, "");
  util_.AddPropertyToAuthContext(GRPC_PEER_URI_PROPERTY_NAME,
                                 "spiffe://foo.com/client");
  util_.AddPropertyToAuthContext(GRPC_PEER_URI_PROPERTY_NAME,
                                 "spiffe://foo.com/other");
  util_.AddPropertyToAuthContext(GRPC_PEER_DNS_PROPERTY_NAME,
                                 "client.example.com");
  util_.AddPropertyToAuthContext(GRPC_X509_SUBJECT_PROPERTY_NAME,
                                 "CN=client,OU=Google");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetPeerPrincipal(), "spiffe://foo.com/client");
}

// The first non-empty DNS SAN is used if there is no non-empty URI SAN.
TEST_F(EvaluateArgsTest, GetPeerPrincipalFallsBackToDnsSan) {
  util_.AddPropertyToAuthContext(GRPC_PEER_URI_PROPERTY_NAME, "");
  util_.AddPropertyToAuthContext(GRPC_PEER_DNS_PROPERTY_NAME, "");
  util_.AddPropertyToAuthContext(GRPC_PEER_DNS_PROPERTY_NAME,
                                 "client.example.com");
  util_.AddPropertyToAuthContext(GRPC_X509_SUBJECT_PROPERTY_NAME,
                                 "CN=client,OU=Google");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetPeerPrincipal(), "client.example.com");
}

// The subject is used if there are no non-empty SANs.
TEST_F(EvaluateArgsTest, GetPeerPrincipalFallsBackToSubject) {
  util_.AddPropertyToAuthContext(GRPC_PEER_DNS_PROPERTY_NAME, "");
  util_.AddPropertyToAuthContext(GRPC_X509_SUBJECT_PROPERTY_NAME,
                                 "CN=client,OU=Google");
  EvaluateArgs args = util_.MakeEvaluateArgs();
  EXPECT_EQ(args.GetPeerPrincipal(), "CN=client,OU=Google");
}

TEST_F(EvaluateArgsTest, GetPeerPrincipalWithoutChannelArgs) {
  grpc_metadata_batch metadata;
  EvaluateArgs args(&metadata, /*channel_args=*/nullptr);
  EXPECT_TRUE(args.GetPeerPrincipal().empty());
}

}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

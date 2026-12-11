//
//
// Copyright 2020 gRPC authors.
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

#include "src/core/credentials/transport/xds/xds_credentials.h"

#include <grpc/credentials.h>
#include <grpc/grpc.h>

#include <string>
#include <utility>
#include <vector>

#include "src/core/credentials/transport/fake/fake_credentials.h"
#include "src/core/util/matchers.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/xds/grpc/xds_certificate_provider.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace testing {
namespace {

TEST(XdsCredentialsTest, CompareSuccess) {
  auto* insecure_creds = grpc_insecure_credentials_create();
  auto* xds_creds_1 = grpc_xds_credentials_create(insecure_creds);
  auto* xds_creds_2 = grpc_xds_credentials_create(insecure_creds);
  EXPECT_EQ(xds_creds_1->cmp(xds_creds_2), 0);
  EXPECT_EQ(xds_creds_2->cmp(xds_creds_1), 0);
  grpc_channel_credentials_release(insecure_creds);
  grpc_channel_credentials_release(xds_creds_1);
  grpc_channel_credentials_release(xds_creds_2);
}

TEST(XdsCredentialsTest, CompareFailure) {
  auto* insecure_creds = grpc_insecure_credentials_create();
  auto* fake_creds = grpc_fake_transport_security_credentials_create();
  auto* xds_creds_1 = grpc_xds_credentials_create(insecure_creds);
  auto* xds_creds_2 = grpc_xds_credentials_create(fake_creds);
  EXPECT_NE(xds_creds_1->cmp(xds_creds_2), 0);
  EXPECT_NE(xds_creds_2->cmp(xds_creds_1), 0);
  grpc_channel_credentials_release(insecure_creds);
  grpc_channel_credentials_release(fake_creds);
  grpc_channel_credentials_release(xds_creds_1);
  grpc_channel_credentials_release(xds_creds_2);
}

StringMatcher ExactMatcher(const char* string, bool case_sensitive = true) {
  return StringMatcher::Create(StringMatcher::Type::kExact, string,
                               case_sensitive)
      .value();
}

StringMatcher PrefixMatcher(const char* string, bool case_sensitive = true) {
  return StringMatcher::Create(StringMatcher::Type::kPrefix, string,
                               case_sensitive)
      .value();
}

StringMatcher SuffixMatcher(const char* string, bool case_sensitive = true) {
  return StringMatcher::Create(StringMatcher::Type::kSuffix, string,
                               case_sensitive)
      .value();
}

StringMatcher ContainsMatcher(const char* string, bool case_sensitive = true) {
  return StringMatcher::Create(StringMatcher::Type::kContains, string,
                               case_sensitive)
      .value();
}

StringMatcher SafeRegexMatcher(const char* string) {
  return StringMatcher::Create(StringMatcher::Type::kSafeRegex, string).value();
}

TEST(XdsSanMatchingTest, EmptySansList) {
  std::vector<const char*> sans = {};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ExactMatcher("a.example.com"), ExactMatcher("b.example.com")}));
}

TEST(XdsSanMatchingTest, EmptyMatchersList) {
  std::vector<const char*> sans = {"a.example.com", "foo.example.com"};
  EXPECT_TRUE(
      TestOnlyXdsVerifySubjectAlternativeNames(sans.data(), sans.size(), {}));
}

TEST(XdsSanMatchingTest, ExactMatchIllegalValues) {
  std::vector<const char*> sans = {".a.example.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ExactMatcher(""), ExactMatcher("a.example.com"),
       ExactMatcher(".a.example.com")}));
  sans = {""};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ExactMatcher(""), ExactMatcher("a.example.com"),
       ExactMatcher(".a.example.com")}));
  sans = {"a.example.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ExactMatcher(""), ExactMatcher("a.example.com"),
       ExactMatcher(".a.example.com")}));
}

TEST(XdsSanMatchingTest, ExactMatchDns) {
  std::vector<const char*> sans = {"a.example.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("a.example.com")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("b.example.com")}));
  sans = {"b.example.com."};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("a.example.com.")}));
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("b.example.com.")}));
}

TEST(XdsSanMatchingTest, ExactMatchWithFullyQualifiedSan) {
  std::vector<const char*> sans = {"a.example.com."};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("a.example.com")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("b.example.com")}));
}

TEST(XdsSanMatchingTest, ExactMatchWithFullyQualifiedMatcher) {
  std::vector<const char*> sans = {"a.example.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("a.example.com.")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("b.example.com.")}));
}

TEST(XdsSanMatchingTest, ExactMatchDnsCaseInsensitive) {
  std::vector<const char*> sans = {"A.eXaMpLe.CoM"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("a.example.com")}));
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("a.ExAmPlE.cOm")}));
}

TEST(XdsSanMatchingTest, ExactMatchMultipleSansMultipleMatchers) {
  std::vector<const char*> sans = {"a.example.com", "foo.example.com",
                                   "b.example.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ExactMatcher("abc.example.com"), ExactMatcher("foo.example.com"),
       ExactMatcher("xyz.example.com")}));
}

TEST(XdsSanMatchingTest, ExactMatchWildCard) {
  std::vector<const char*> sans = {"*.example.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("a.example.com")}));
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("fOo.ExAmPlE.cOm")}));
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("BaR.eXaMpLe.CoM")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher(".example.com")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("example.com")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("foo.bar.com")}));
}

TEST(XdsSanMatchingTest, ExactMatchWildCardDoesNotMatchSingleLabelDomain) {
  std::vector<const char*> sans = {"*"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc.com.")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("bar.baz.com")}));
  sans = {"*."};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc.com.")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("bar.baz.com")}));
}

TEST(XdsSanMatchingTest, ExactMatchAsteriskOnlyPermittedInLeftMostDomainName) {
  std::vector<const char*> sans = {"*.example.*.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc.example.xyz.com")}));
  sans = {"*.exam*ple.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc.example.com")}));
}

TEST(XdsSanMatchingTest,
     ExactMatchAsteriskMustBeOnlyCharacterInLeftMostDomainName) {
  std::vector<const char*> sans = {"*c.example.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc.example.com")}));
}

TEST(XdsSanMatchingTest,
     ExactMatchAsteriskMatchingAcrossDomainLabelsNotPermitted) {
  std::vector<const char*> sans = {"*.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc.example.com")}));
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("foo.bar.baz.com")}));
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ExactMatcher("abc.com")}));
}

TEST(XdsSanMatchingTest, PrefixMatch) {
  std::vector<const char*> sans = {"abc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(sans.data(), sans.size(),
                                                       {PrefixMatcher("abc")}));
  sans = {"AbC.CoM"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {PrefixMatcher("abc")}));
  sans = {"xyz.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {PrefixMatcher("abc")}));
}

TEST(XdsSanMatchingTest, PrefixMatchIgnoreCase) {
  std::vector<const char*> sans = {"aBc.cOm"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {PrefixMatcher("AbC", false /* case_sensitive */)}));
  sans = {"abc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {PrefixMatcher("AbC", false /* case_sensitive */)}));
  sans = {"xyz.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {PrefixMatcher("AbC", false /* case_sensitive */)}));
}

TEST(XdsSanMatchingTest, SuffixMatch) {
  std::vector<const char*> sans = {"abc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {SuffixMatcher(".com")}));
  sans = {"AbC.CoM"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {SuffixMatcher(".com")}));
  sans = {"abc.xyz"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {SuffixMatcher(".com")}));
}

TEST(XdsSanMatchingTest, SuffixMatchIgnoreCase) {
  std::vector<const char*> sans = {"abc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {SuffixMatcher(".CoM", false /* case_sensitive */)}));
  sans = {"AbC.cOm"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {SuffixMatcher(".CoM", false /* case_sensitive */)}));
  sans = {"abc.xyz"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {SuffixMatcher(".CoM", false /* case_sensitive */)}));
}

TEST(XdsSanMatchingTest, ContainsMatch) {
  std::vector<const char*> sans = {"abc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ContainsMatcher("abc")}));
  sans = {"xyz.abc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ContainsMatcher("abc")}));
  sans = {"foo.AbC.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {ContainsMatcher("abc")}));
}

TEST(XdsSanMatchingTest, ContainsMatchIgnoresCase) {
  std::vector<const char*> sans = {"abc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ContainsMatcher("AbC", false /* case_sensitive */)}));
  sans = {"xyz.abc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ContainsMatcher("AbC", false /* case_sensitive */)}));
  sans = {"foo.aBc.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ContainsMatcher("AbC", false /* case_sensitive */)}));
  sans = {"foo.Ab.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(),
      {ContainsMatcher("AbC", false /* case_sensitive */)}));
}

TEST(XdsSanMatchingTest, RegexMatch) {
  std::vector<const char*> sans = {"abc.example.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {SafeRegexMatcher("(abc|xyz).example.com")}));
  sans = {"xyz.example.com"};
  EXPECT_TRUE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {SafeRegexMatcher("(abc|xyz).example.com")}));
  sans = {"foo.example.com"};
  EXPECT_FALSE(TestOnlyXdsVerifySubjectAlternativeNames(
      sans.data(), sans.size(), {SafeRegexMatcher("(abc|xyz).example.com")}));
}

TEST(XdsCertificateVerifierTest, CompareSuccess) {
  XdsCertificateVerifier verifier_1(nullptr, "");
  XdsCertificateVerifier verifier_2(nullptr, "");
  EXPECT_EQ(verifier_1.Compare(&verifier_2), 0);
  EXPECT_EQ(verifier_2.Compare(&verifier_1), 0);
}

TEST(XdsCertificateVerifierTest, CompareFailureDifferentCertificateProviders) {
  XdsCertificateVerifier verifier_1(
      MakeRefCounted<XdsCertificateProvider>(nullptr, "", nullptr, "", false),
      "");
  XdsCertificateVerifier verifier_2(
      MakeRefCounted<XdsCertificateProvider>(nullptr, "", nullptr, "", false),
      "");
  EXPECT_NE(verifier_1.Compare(&verifier_2), 0);
  EXPECT_NE(verifier_2.Compare(&verifier_1), 0);
}

TEST(XdsCertificateVerifierTest, CompareFailureDifferentSni) {
  XdsCertificateVerifier verifier_1(nullptr, "a");
  XdsCertificateVerifier verifier_2(nullptr, "b");
  EXPECT_NE(verifier_1.Compare(&verifier_2), 0);
  EXPECT_NE(verifier_2.Compare(&verifier_1), 0);
}

struct PeerSans {
  std::vector<const char*> uri_names;
  std::vector<const char*> ip_names;
  std::vector<const char*> dns_names;
  std::vector<const char*> email_names;

  static PeerSans Uri(std::vector<const char*> names) {
    PeerSans sans;
    sans.uri_names = std::move(names);
    return sans;
  }

  static PeerSans Ip(std::vector<const char*> names) {
    PeerSans sans;
    sans.ip_names = std::move(names);
    return sans;
  }

  static PeerSans Dns(std::vector<const char*> names) {
    PeerSans sans;
    sans.dns_names = std::move(names);
    return sans;
  }

  static PeerSans Email(std::vector<const char*> names) {
    PeerSans sans;
    sans.email_names = std::move(names);
    return sans;
  }
};

absl::Status VerifyPeerSansImpl(const std::vector<StringMatcher>& matchers,
                                const PeerSans& sans,
                                bool auto_sni_san_validation,
                                absl::string_view sni_name) {
  RefCountedPtr<XdsCertificateProvider> provider =
      MakeRefCounted<XdsCertificateProvider>(
          /*root_cert_provider=*/nullptr, /*root_cert_name=*/"",
          /*use_system_root_certs=*/false, /*identity_cert_provider=*/nullptr,
          /*identity_cert_name=*/"", matchers, std::string(sni_name),
          /*auto_host_sni=*/false, auto_sni_san_validation);
  XdsCertificateVerifier verifier(std::move(provider), sni_name);
  grpc_tls_custom_verification_check_request request = {};
  request.peer_info.san_names.uri_names =
      const_cast<char**>(sans.uri_names.data());
  request.peer_info.san_names.uri_names_size = sans.uri_names.size();
  request.peer_info.san_names.ip_names =
      const_cast<char**>(sans.ip_names.data());
  request.peer_info.san_names.ip_names_size = sans.ip_names.size();
  request.peer_info.san_names.dns_names =
      const_cast<char**>(sans.dns_names.data());
  request.peer_info.san_names.dns_names_size = sans.dns_names.size();
  request.peer_info.san_names.email_names =
      const_cast<char**>(sans.email_names.data());
  request.peer_info.san_names.email_names_size = sans.email_names.size();
  absl::Status sync_status;
  if (!verifier.Verify(&request, nullptr, &sync_status)) {
    return absl::InternalError(
        "Expected XdsCertificateVerifier::Verify to complete synchronously");
  }
  return sync_status;
}

absl::Status VerifyPeerSans(const std::vector<StringMatcher>& matchers,
                            const PeerSans& sans) {
  return VerifyPeerSansImpl(matchers, sans, /*auto_sni_san_validation=*/false,
                            /*sni_name=*/"");
}

absl::Status VerifyAutoSniSanValidation(absl::string_view sni_name,
                                        const PeerSans& sans) {
  return VerifyPeerSansImpl(/*matchers=*/{}, sans,
                            /*auto_sni_san_validation=*/true, sni_name);
}

TEST(XdsCertificateVerifierTest, ExactUriSanDoesNotUseDnsRules) {
  const std::vector<StringMatcher> matchers = {
      ExactMatcher("spiffe://lab.test/ns/owner/sa/private")};
  EXPECT_EQ(
      VerifyPeerSans(matchers,
                     PeerSans::Uri({"spiffe://lab.test/ns/owner/sa/private"})),
      absl::OkStatus());
  EXPECT_EQ(
      VerifyPeerSans(matchers,
                     PeerSans::Uri({"spiffe://lab.test/ns/owner/sa/PRIVATE"}))
          .code(),
      absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(
      VerifyPeerSans(matchers,
                     PeerSans::Uri({"spiffe://lab.test/ns/owner/sa/private."}))
          .code(),
      absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(
      VerifyPeerSans({ExactMatcher("spiffe://lab.test/ns/owner/sa/private.")},
                     PeerSans::Uri({"spiffe://lab.test/ns/owner/sa/private"}))
          .code(),
      absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(VerifyPeerSans({ExactMatcher("a.example.com")},
                           PeerSans::Uri({"*.example.com"}))
                .code(),
            absl::StatusCode::kUnauthenticated);
}

TEST(XdsCertificateVerifierTest, ExactUriSanMatchIgnoreCase) {
  const std::vector<StringMatcher> matchers = {ExactMatcher(
      "spiffe://lab.test/ns/owner/sa/private", /*case_sensitive=*/false)};
  EXPECT_EQ(
      VerifyPeerSans(matchers,
                     PeerSans::Uri({"spiffe://lab.test/ns/owner/sa/PRIVATE"})),
      absl::OkStatus());
  EXPECT_EQ(
      VerifyPeerSans(matchers,
                     PeerSans::Uri({"spiffe://lab.test/ns/owner/sa/unrelated"}))
          .code(),
      absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(
      VerifyPeerSans(matchers,
                     PeerSans::Uri({"spiffe://lab.test/ns/owner/sa/PRIVATE."}))
          .code(),
      absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(
      VerifyPeerSans({ExactMatcher("a.example.com", /*case_sensitive=*/false)},
                     PeerSans::Uri({"*.example.com"}))
          .code(),
      absl::StatusCode::kUnauthenticated);
}

TEST(XdsCertificateVerifierTest, ExactIpSanDoesNotUseDnsRules) {
  const std::vector<StringMatcher> matchers = {ExactMatcher("192.168.1.3")};
  EXPECT_EQ(VerifyPeerSans(matchers, PeerSans::Ip({"192.168.1.3"})),
            absl::OkStatus());
  EXPECT_EQ(VerifyPeerSans(matchers, PeerSans::Ip({"192.168.1.3."})).code(),
            absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(VerifyPeerSans(matchers, PeerSans::Ip({"192.168.1.4"})).code(),
            absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(VerifyPeerSans(matchers, PeerSans::Ip({"*.168.1.3"})).code(),
            absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(VerifyPeerSans({ExactMatcher("2001:db8::1")},
                           PeerSans::Ip({"2001:DB8::1"}))
                .code(),
            absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(
      VerifyPeerSans({ExactMatcher("2001:db8::1", /*case_sensitive=*/false)},
                     PeerSans::Ip({"2001:DB8::1"})),
      absl::OkStatus());
}

TEST(XdsCertificateVerifierTest, ExactDnsSanStillUsesDnsRules) {
  const std::vector<StringMatcher> matchers = {ExactMatcher("a.example.com")};
  EXPECT_EQ(VerifyPeerSans(matchers, PeerSans::Dns({"A.eXaMpLe.CoM"})),
            absl::OkStatus());
  EXPECT_EQ(VerifyPeerSans(matchers, PeerSans::Dns({"*.example.com"})),
            absl::OkStatus());
  EXPECT_EQ(VerifyPeerSans(matchers, PeerSans::Dns({"a.example.com."})),
            absl::OkStatus());
  EXPECT_EQ(VerifyPeerSans(matchers, PeerSans::Dns({"b.example.com"})).code(),
            absl::StatusCode::kUnauthenticated);
}

TEST(XdsCertificateVerifierTest, NonExactMatchersPreservedForNonDnsSans) {
  const std::vector<StringMatcher> matchers = {
      PrefixMatcher("spiffe://lab.test/ns/owner/")};
  EXPECT_EQ(
      VerifyPeerSans(matchers,
                     PeerSans::Uri({"spiffe://lab.test/ns/owner/sa/private"})),
      absl::OkStatus());
  EXPECT_EQ(
      VerifyPeerSans(matchers,
                     PeerSans::Uri({"spiffe://lab.test/ns/OWNER/sa/private"}))
          .code(),
      absl::StatusCode::kUnauthenticated);
}

TEST(XdsCertificateVerifierTest, MixedSanTypesRespectPerTypeRules) {
  PeerSans sans;
  sans.dns_names = {"*.example.com"};
  sans.uri_names = {"spiffe://lab.test/ns/owner/sa/private"};
  EXPECT_EQ(VerifyPeerSans(
                {ExactMatcher("spiffe://lab.test/ns/owner/sa/private")}, sans),
            absl::OkStatus());
  EXPECT_EQ(VerifyPeerSans(
                {ExactMatcher("spiffe://lab.test/ns/owner/sa/PRIVATE")}, sans)
                .code(),
            absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(VerifyPeerSans({ExactMatcher("a.example.com")}, sans),
            absl::OkStatus());
}

TEST(XdsCertificateVerifierTest, EmptyMatchersAcceptsAnyPeer) {
  EXPECT_EQ(VerifyPeerSans({}, PeerSans{}), absl::OkStatus());
}

TEST(XdsCertificateVerifierTest, EmailSanIsNotMatched) {
  EXPECT_EQ(VerifyPeerSans({ExactMatcher("user@example.com")},
                           PeerSans::Email({"user@example.com"}))
                .code(),
            absl::StatusCode::kUnauthenticated);
}

TEST(XdsCertificateVerifierTest, AutoSniSanValidationUsesDnsRules) {
  EXPECT_EQ(VerifyAutoSniSanValidation("a.example.com",
                                       PeerSans::Dns({"*.example.com"})),
            absl::OkStatus());
  EXPECT_EQ(VerifyAutoSniSanValidation("a.example.com",
                                       PeerSans::Dns({"A.EXAMPLE.COM"})),
            absl::OkStatus());
  EXPECT_EQ(VerifyAutoSniSanValidation("a.example.com",
                                       PeerSans::Uri({"a.example.com"}))
                .code(),
            absl::StatusCode::kUnauthenticated);
}

}  // namespace
}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestEnvironment env(&argc, argv);
  grpc_init();
  auto result = RUN_ALL_TESTS();
  grpc_shutdown();
  return result;
}

// Copyright 2026 The gRPC Authors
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

#include <optional>
#include <string>

#include "src/core/lib/iomgr/port.h"
#include "src/core/resolver/dns/service_config_helper.h"
#include "src/core/util/gethostname.h"
#include "gtest/gtest.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"

namespace grpc_core {
namespace {

int g_hostname_provider_calls = 0;

std::optional<std::string> ReturnNullHostname() {
  ++g_hostname_provider_calls;
  return std::nullopt;
}

std::optional<std::string> ReturnFixedHostname() {
  ++g_hostname_provider_calls;
  return "canary-host-01";
}

TEST(ServiceConfigHelperTest, ClientHostnameMatchesLocalHost) {
  std::optional<std::string> local_hostname = GetHostname();
#ifdef GRPC_GETHOSTNAME_FALLBACK
  EXPECT_FALSE(local_hostname.has_value());
  const std::string json =
      R"([{"clientHostname":["canary-host-01"],"serviceConfig":{"loadBalancingPolicy":"round_robin"}},)"
      R"({"serviceConfig":{"loadBalancingPolicy":"pick_first"}}])";
  absl::StatusOr<std::string> config = ChooseServiceConfig(json);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, R"({"loadBalancingPolicy":"pick_first"})");
#else
  ASSERT_TRUE(local_hostname.has_value());

  const std::string json = absl::StrCat(
      R"([{"clientHostname":[")", *local_hostname,
      R"("],"serviceConfig":{"loadBalancingPolicy":"round_robin"}}])");
  absl::StatusOr<std::string> config = ChooseServiceConfig(json);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, R"({"loadBalancingPolicy":"round_robin"})");
#endif
}

TEST(ServiceConfigHelperTest, ClientHostnameNonMatchingFallsBack) {
  const std::string json =
      R"([{"clientHostname":["non-matching-host-a"],"serviceConfig":{"loadBalancingPolicy":"round_robin"}},)"
      R"({"clientHostname":["non-matching-host-b"],"serviceConfig":{"loadBalancingPolicy":"grpclb"}},)"
      R"({"serviceConfig":{"loadBalancingPolicy":"pick_first"}}])";
  absl::StatusOr<std::string> config = ChooseServiceConfig(json);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, R"({"loadBalancingPolicy":"pick_first"})");
}

TEST(ServiceConfigHelperTest, ClientHostnameNoMatchReturnsEmpty) {
  const std::string json =
      R"([{"clientHostname":["non-matching-host"],"serviceConfig":{"loadBalancingPolicy":"round_robin"}}])";
  absl::StatusOr<std::string> config = ChooseServiceConfig(json);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, "");
}

TEST(ServiceConfigHelperTest,
     ClientHostnameUnavailableSkipsChoiceAndFallsBack) {
  g_hostname_provider_calls = 0;
  const std::string json =
      R"([{"clientHostname":["canary-host-01"],"serviceConfig":{"loadBalancingPolicy":"round_robin"}},)"
      R"({"clientHostname":["canary-host-02"],"serviceConfig":{"loadBalancingPolicy":"grpclb"}},)"
      R"({"serviceConfig":{"loadBalancingPolicy":"pick_first"}}])";
  absl::StatusOr<std::string> config =
      ChooseServiceConfig(json, ReturnNullHostname);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, R"({"loadBalancingPolicy":"pick_first"})");
  EXPECT_EQ(g_hostname_provider_calls, 1);
}

TEST(ServiceConfigHelperTest, ClientHostnameUnavailableNoFallbackReturnsEmpty) {
  g_hostname_provider_calls = 0;
  const std::string json =
      R"([{"clientHostname":["canary-host-01"],"serviceConfig":{"loadBalancingPolicy":"round_robin"}}])";
  absl::StatusOr<std::string> config =
      ChooseServiceConfig(json, ReturnNullHostname);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, "");
  EXPECT_EQ(g_hostname_provider_calls, 1);
}

TEST(ServiceConfigHelperTest,
     ClientHostnameUnavailableDoesNotMatchEmptyString) {
  g_hostname_provider_calls = 0;
  const std::string json =
      R"([{"clientHostname":[""],"serviceConfig":{"loadBalancingPolicy":"round_robin"}}])";
  absl::StatusOr<std::string> config =
      ChooseServiceConfig(json, ReturnNullHostname);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, "");
  EXPECT_EQ(g_hostname_provider_calls, 1);
}

TEST(ServiceConfigHelperTest, NullHostnameProviderTreatedAsUnavailable) {
  const std::string json =
      R"([{"clientHostname":["canary-host-01"],"serviceConfig":{"loadBalancingPolicy":"round_robin"}},)"
      R"({"serviceConfig":{"loadBalancingPolicy":"pick_first"}}])";
  absl::StatusOr<std::string> config = ChooseServiceConfig(json, nullptr);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, R"({"loadBalancingPolicy":"pick_first"})");
}

TEST(ServiceConfigHelperTest, ClientHostnameFetchedAtMostOnceAcrossChoices) {
  g_hostname_provider_calls = 0;
  const std::string json =
      R"([{"clientHostname":["other-host-1"],"serviceConfig":{"loadBalancingPolicy":"grpclb"}},)"
      R"({"clientHostname":["other-host-2","canary-host-01"],"serviceConfig":{"loadBalancingPolicy":"round_robin"}}])";
  absl::StatusOr<std::string> config =
      ChooseServiceConfig(json, ReturnFixedHostname);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, R"({"loadBalancingPolicy":"round_robin"})");
  EXPECT_EQ(g_hostname_provider_calls, 1);
}

TEST(ServiceConfigHelperTest, ClientHostnameNotFetchedWhenUnused) {
  g_hostname_provider_calls = 0;
  const std::string json =
      R"([{"clientLanguage":["java"],"clientHostname":["canary-host-01"],"serviceConfig":{"loadBalancingPolicy":"grpclb"}},)"
      R"({"clientHostname":[],"serviceConfig":{"loadBalancingPolicy":"pick_first"}}])";
  absl::StatusOr<std::string> config =
      ChooseServiceConfig(json, ReturnFixedHostname);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, R"({"loadBalancingPolicy":"pick_first"})");
  EXPECT_EQ(g_hostname_provider_calls, 0);
}

TEST(ServiceConfigHelperTest, ClientLanguageAndPercentageFilters) {
  const std::string json =
      R"([{"clientLanguage":["go"],"serviceConfig":{"loadBalancingPolicy":"grpclb"}},)"
      R"({"clientLanguage":["c++"],"percentage":0,"serviceConfig":{"loadBalancingPolicy":"round_robin"}},)"
      R"({"clientLanguage":["c++"],"percentage":100,"serviceConfig":{"loadBalancingPolicy":"pick_first"}}])";
  absl::StatusOr<std::string> config = ChooseServiceConfig(json);
  ASSERT_TRUE(config.ok()) << config.status();
  EXPECT_EQ(*config, R"({"loadBalancingPolicy":"pick_first"})");
}

TEST(ServiceConfigHelperTest, InvalidJsonReturnsError) {
  absl::StatusOr<std::string> config = ChooseServiceConfig("{not valid json");
  EXPECT_FALSE(config.ok());
}

}  // namespace
}  // namespace grpc_core

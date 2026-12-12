//
// Copyright 2019 gRPC authors.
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

#include "src/core/client_channel/client_channel_service_config.h"

#include <grpc/grpc.h>
#include <grpc/slice.h>

#include "src/core/config/core_configuration.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/service_config/service_config.h"
#include "src/core/service_config/service_config_impl.h"
#include "src/core/service_config/service_config_parser.h"
#include "src/core/util/time.h"
#include "test/core/test_util/scoped_env_var.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace grpc_core {
namespace testing {

// A regular expression to enter referenced or child errors.
#define CHILD_ERROR_TAG ".*children.*"

class ClientChannelParserTest : public ::testing::Test {
 protected:
  void SetUp() override {
    parser_index_ =
        CoreConfiguration::Get().service_config_parser().GetParserIndex(
            "client_channel");
  }

  size_t parser_index_;
};

TEST_F(ClientChannelParserTest, ValidLoadBalancingConfigPickFirst) {
  const char* test_json = "{\"loadBalancingConfig\": [{\"pick_first\":{}}]}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  auto lb_config = parsed_config->parsed_lb_config();
  EXPECT_EQ(lb_config->name(), "pick_first");
}

TEST_F(ClientChannelParserTest, ValidLoadBalancingConfigRoundRobin) {
  const char* test_json =
      "{\"loadBalancingConfig\": [{\"round_robin\":{}}, {}]}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  auto parsed_config = static_cast<internal::ClientChannelGlobalParsedConfig*>(
      (*service_config)->GetGlobalParsedConfig(parser_index_));
  auto lb_config = parsed_config->parsed_lb_config();
  EXPECT_EQ(lb_config->name(), "round_robin");
}

TEST_F(ClientChannelParserTest, ValidLoadBalancingConfigGrpclb) {
  const char* test_json =
      "{\"loadBalancingConfig\": "
      "[{\"grpclb\":{\"childPolicy\":[{\"pick_first\":{}}]}}]}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  auto lb_config = parsed_config->parsed_lb_config();
  EXPECT_EQ(lb_config->name(), "grpclb");
}

TEST_F(ClientChannelParserTest, UnknownLoadBalancingConfig) {
  const char* test_json = "{\"loadBalancingConfig\": [{\"unknown\":{}}]}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:loadBalancingConfig error:"
            "No known policies in list: unknown]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, InvalidGrpclbLoadBalancingConfig) {
  const char* test_json =
      "{\"loadBalancingConfig\": ["
      "  {\"grpclb\":{\"childPolicy\":1}},"
      "  {\"round_robin\":{}}"
      "]}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:loadBalancingConfig error:"
            "errors validating grpclb LB policy config: ["
            "field:childPolicy error:type should be array]]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, ValidLoadBalancingPolicy) {
  const char* test_json = "{\"loadBalancingPolicy\":\"pick_first\"}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  EXPECT_EQ(parsed_config->parsed_deprecated_lb_policy(), "pick_first");
}

TEST_F(ClientChannelParserTest, ValidLoadBalancingPolicyAllCaps) {
  const char* test_json = "{\"loadBalancingPolicy\":\"PICK_FIRST\"}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  EXPECT_EQ(parsed_config->parsed_deprecated_lb_policy(), "pick_first");
}

TEST_F(ClientChannelParserTest, UnknownLoadBalancingPolicy) {
  const char* test_json = "{\"loadBalancingPolicy\":\"unknown\"}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:loadBalancingPolicy error:unknown LB policy \"unknown\"]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest,
       LegacyLoadBalancingPolicySpecifiesPolicyThatRequiresConfig) {
  const char* test_json = "{\"loadBalancingPolicy\":\"rls_experimental\"}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:loadBalancingPolicy error:LB policy "
            "\"rls_experimental\" requires a config. Please "
            "use loadBalancingConfig instead.]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, ValidTimeout) {
  const char* test_json =
      "{\n"
      "  \"methodConfig\": [ {\n"
      "    \"name\": [\n"
      "      { \"service\": \"TestServ\", \"method\": \"TestMethod\" }\n"
      "    ],\n"
      "    \"timeout\": \"5s\"\n"
      "  } ]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* vector_ptr =
      (*service_config)
          ->GetMethodParsedConfigVector(
              grpc_slice_from_static_string("/TestServ/TestMethod"));
  ASSERT_NE(vector_ptr, nullptr);
  auto parsed_config = ((*vector_ptr)[parser_index_]).get();
  EXPECT_EQ(
      (static_cast<internal::ClientChannelMethodParsedConfig*>(parsed_config))
          ->timeout(),
      Duration::Seconds(5));
}

TEST_F(ClientChannelParserTest, InvalidTimeout) {
  const char* test_json =
      "{\n"
      "  \"methodConfig\": [ {\n"
      "    \"name\": [\n"
      "      { \"service\": \"service\", \"method\": \"method\" }\n"
      "    ],\n"
      "    \"timeout\": \"5sec\"\n"
      "  } ]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:methodConfig[0].timeout "
            "error:Not a duration (no s suffix)]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, ValidWaitForReady) {
  const char* test_json =
      "{\n"
      "  \"methodConfig\": [ {\n"
      "    \"name\": [\n"
      "      { \"service\": \"TestServ\", \"method\": \"TestMethod\" }\n"
      "    ],\n"
      "    \"waitForReady\": true\n"
      "  } ]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* vector_ptr =
      (*service_config)
          ->GetMethodParsedConfigVector(
              grpc_slice_from_static_string("/TestServ/TestMethod"));
  ASSERT_NE(vector_ptr, nullptr);
  auto parsed_config = ((*vector_ptr)[parser_index_]).get();
  ASSERT_TRUE(
      (static_cast<internal::ClientChannelMethodParsedConfig*>(parsed_config))
          ->wait_for_ready()
          .has_value());
  EXPECT_TRUE(
      (static_cast<internal::ClientChannelMethodParsedConfig*>(parsed_config))
          ->wait_for_ready()
          .value());
}

TEST_F(ClientChannelParserTest, InvalidWaitForReady) {
  const char* test_json =
      "{\n"
      "  \"methodConfig\": [ {\n"
      "    \"name\": [\n"
      "      { \"service\": \"service\", \"method\": \"method\" }\n"
      "    ],\n"
      "    \"waitForReady\": \"true\"\n"
      "  } ]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:methodConfig[0].waitForReady error:is not a boolean]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, ValidHealthCheck) {
  const char* test_json =
      "{\n"
      "  \"healthCheckConfig\": {\n"
      "    \"serviceName\": \"health_check_service_name\"\n"
      "  }\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  ASSERT_NE(parsed_config, nullptr);
  EXPECT_EQ(parsed_config->health_check_service_name(),
            "health_check_service_name");
}

TEST_F(ClientChannelParserTest, InvalidHealthCheckMultipleEntries) {
  const char* test_json =
      "{\n"
      "  \"healthCheckConfig\": {\n"
      "    \"serviceName\": \"health_check_service_name\"\n"
      "  },\n"
      "  \"healthCheckConfig\": {\n"
      "    \"serviceName\": \"health_check_service_name1\"\n"
      "  }\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "JSON parsing failed: ["
            "duplicate key \"healthCheckConfig\" at index 80]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, ConnectionScaling) {
  const char* test_json =
      "{\n"
      "  \"connectionScaling\": {\n"
      "    \"maxConnectionsPerSubchannel\": 7\n"
      "  }\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  ASSERT_NE(parsed_config, nullptr);
  EXPECT_EQ(parsed_config->max_connections_per_subchannel(), 7);
}

TEST_F(ClientChannelParserTest, ConnectionScalingUnset) {
  const char* test_json =
      "{\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  ASSERT_NE(parsed_config, nullptr);
  EXPECT_EQ(parsed_config->max_connections_per_subchannel(), 0);
}

TEST_F(ClientChannelParserTest, ConnectionScalingFieldUnset) {
  const char* test_json =
      "{\n"
      "  \"connectionScaling\": {\n"
      "  }\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  ASSERT_NE(parsed_config, nullptr);
  EXPECT_EQ(parsed_config->max_connections_per_subchannel(), 0);
}

TEST_F(ClientChannelParserTest, ConnectionScalingWrongType) {
  const char* test_json =
      "{\n"
      "  \"connectionScaling\": 3\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:connectionScaling error:is not an object]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, ConnectionScalingFieldHasWrongType) {
  const char* test_json =
      "{\n"
      "  \"connectionScaling\": {\n"
      "    \"maxConnectionsPerSubchannel\": true\n"
      "  }\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:connectionScaling.maxConnectionsPerSubchannel "
            "error:is not a number]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, ValidLoadBalancingConfigWeightedTarget) {
  const char* test_json =
      "{\n"
      "  \"loadBalancingConfig\": [{\n"
      "    \"weighted_target_experimental\": {\n"
      "      \"targets\": {\n"
      "        \"min_weight\": {\n"
      "          \"weight\": 1,\n"
      "          \"childPolicy\": [{\"round_robin\": {}}]\n"
      "        },\n"
      "        \"max_weight\": {\n"
      "          \"weight\": 4294967295,\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        },\n"
      "        \"string_weight\": {\n"
      "          \"weight\": \"1\",\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        }\n"
      "      }\n"
      "    }\n"
      "  }]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  ASSERT_NE(parsed_config, nullptr);
  auto lb_config = parsed_config->parsed_lb_config();
  ASSERT_NE(lb_config, nullptr);
  EXPECT_EQ(lb_config->name(), "weighted_target_experimental");
}

TEST_F(ClientChannelParserTest,
       ValidLoadBalancingConfigWeightedTargetEmptyTargets) {
  const char* test_json =
      "{\n"
      "  \"loadBalancingConfig\": [{\n"
      "    \"weighted_target_experimental\": {\n"
      "      \"targets\": {}\n"
      "    }\n"
      "  }]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  ASSERT_TRUE(service_config.ok()) << service_config.status();
  const auto* parsed_config =
      static_cast<internal::ClientChannelGlobalParsedConfig*>(
          (*service_config)->GetGlobalParsedConfig(parser_index_));
  ASSERT_NE(parsed_config, nullptr);
  auto lb_config = parsed_config->parsed_lb_config();
  ASSERT_NE(lb_config, nullptr);
  EXPECT_EQ(lb_config->name(), "weighted_target_experimental");
}

TEST_F(ClientChannelParserTest, InvalidWeightedTargetZeroWeight) {
  const char* test_json =
      "{\n"
      "  \"loadBalancingConfig\": [{\n"
      "    \"weighted_target_experimental\": {\n"
      "      \"targets\": {\n"
      "        \"a\": {\n"
      "          \"weight\": 0,\n"
      "          \"childPolicy\": [{\"round_robin\": {}}]\n"
      "        },\n"
      "        \"b\": {\n"
      "          \"weight\": 1,\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        }\n"
      "      }\n"
      "    }\n"
      "  }]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:loadBalancingConfig error:"
            "errors validating weighted_target LB policy config: ["
            "field:targets[\"a\"].weight error:must be greater than 0]]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest,
       InvalidWeightedTargetZeroWeightStringAndMultipleTargets) {
  const char* test_json =
      "{\n"
      "  \"loadBalancingConfig\": [{\n"
      "    \"weighted_target_experimental\": {\n"
      "      \"targets\": {\n"
      "        \"a\": {\n"
      "          \"weight\": \"0\"\n"
      "        },\n"
      "        \"b\": {\n"
      "          \"weight\": 0,\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        }\n"
      "      }\n"
      "    }\n"
      "  }]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(service_config.status().message(),
            "errors validating service config: ["
            "field:loadBalancingConfig error:"
            "errors validating weighted_target LB policy config: ["
            "field:targets[\"a\"].childPolicy error:field not present; "
            "field:targets[\"a\"].weight error:must be greater than 0; "
            "field:targets[\"b\"].weight error:must be greater than 0]]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest,
       InvalidWeightedTargetMalformedWeightNoDuplicateError) {
  const char* test_json =
      "{\n"
      "  \"loadBalancingConfig\": [{\n"
      "    \"weighted_target_experimental\": {\n"
      "      \"targets\": {\n"
      "        \"missing\": {\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        },\n"
      "        \"negative\": {\n"
      "          \"weight\": -1,\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        },\n"
      "        \"null_weight\": {\n"
      "          \"weight\": null,\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        },\n"
      "        \"overflow\": {\n"
      "          \"weight\": 4294967296,\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        },\n"
      "        \"wrong_type\": {\n"
      "          \"weight\": true,\n"
      "          \"childPolicy\": [{\"pick_first\": {}}]\n"
      "        }\n"
      "      }\n"
      "    }\n"
      "  }]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(
      service_config.status().message(),
      "errors validating service config: ["
      "field:loadBalancingConfig error:"
      "errors validating weighted_target LB policy config: ["
      "field:targets[\"missing\"].weight error:field not present; "
      "field:targets[\"negative\"].weight "
      "error:failed to parse non-negative number; "
      "field:targets[\"null_weight\"].weight error:field not present; "
      "field:targets[\"overflow\"].weight "
      "error:failed to parse non-negative number; "
      "field:targets[\"wrong_type\"].weight error:is not a number]]")
      << service_config.status();
}

TEST_F(ClientChannelParserTest, InvalidWeightedTargetNestedZeroWeight) {
  const char* test_json =
      "{\n"
      "  \"loadBalancingConfig\": [{\n"
      "    \"weighted_target_experimental\": {\n"
      "      \"targets\": {\n"
      "        \"outer\": {\n"
      "          \"weight\": 1,\n"
      "          \"childPolicy\": [{\n"
      "            \"weighted_target_experimental\": {\n"
      "              \"targets\": {\n"
      "                \"inner\": {\n"
      "                  \"weight\": 0,\n"
      "                  \"childPolicy\": [{\"pick_first\": {}}]\n"
      "                }\n"
      "              }\n"
      "            }\n"
      "          }]\n"
      "        }\n"
      "      }\n"
      "    }\n"
      "  }]\n"
      "}";
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), test_json);
  EXPECT_EQ(service_config.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(
      service_config.status().message(),
      "errors validating service config: ["
      "field:loadBalancingConfig error:"
      "errors validating weighted_target LB policy config: ["
      "field:targets[\"outer\"].childPolicy error:"
      "errors validating weighted_target LB policy config: ["
      "field:targets[\"inner\"].weight error:must be greater than 0]]]")
      << service_config.status();
}

}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestEnvironment env(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

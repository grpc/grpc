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

#include "src/core/load_balancing/ring_hash/ring_hash.h"

#include <grpc/grpc.h>
#include <grpc/support/json.h>
#include <stdint.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "src/core/load_balancing/lb_policy.h"
#include "src/core/resolver/endpoint_addresses.h"
#include "src/core/util/json/json.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/xxhash_inline.h"
#include "test/core/load_balancing/lb_policy_test_lib.h"
#include "test/core/test_util/scoped_env_var.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"

namespace grpc_core {
namespace testing {
namespace {

// TODO(roth): I created this file when I fixed a bug and wrote only a
// very basic test and the test needed for that bug.  When we have time,
// we need a lot more tests here to cover all of the policy's functionality.

class RingHashTest : public LoadBalancingPolicyTest {
 protected:
  RingHashTest() : LoadBalancingPolicyTest("ring_hash_experimental") {}

  static RefCountedPtr<LoadBalancingPolicy::Config> MakeRingHashConfig(
      int min_ring_size = 0, int max_ring_size = 0,
      const std::string& request_hash_header = "") {
    Json::Object fields;
    if (min_ring_size > 0) {
      fields["minRingSize"] = Json::FromString(absl::StrCat(min_ring_size));
    }
    if (max_ring_size > 0) {
      fields["maxRingSize"] = Json::FromString(absl::StrCat(max_ring_size));
    }
    if (!request_hash_header.empty()) {
      fields["requestHashHeader"] = Json::FromString(request_hash_header);
    }
    return MakeConfig(Json::FromArray({Json::FromObject(
        {{"ring_hash_experimental", Json::FromObject(fields)}})}));
  }

  RequestHashAttribute* MakeHashAttributeForString(absl::string_view key,
                                                   size_t index = 0) {
    std::string key_str = absl::StrCat(key, "_", index);
    uint64_t hash = XXH64(key_str.data(), key_str.size(), 0);
    attribute_storage_.emplace_back(
        std::make_unique<RequestHashAttribute>(hash));
    return attribute_storage_.back().get();
  }

  RequestHashAttribute* MakeHashAttribute(absl::string_view address) {
    return MakeHashAttributeForString(absl::StripPrefix(address, "ipv4:"));
  }

  std::vector<std::unique_ptr<RequestHashAttribute>> attribute_storage_;
};

TEST_F(RingHashTest, Basic) {
  const std::array<absl::string_view, 3> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:443"};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kAddresses, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  auto* address0_attribute = MakeHashAttribute(kAddresses[0]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  auto* subchannel = FindSubchannel(kAddresses[0]);
  ASSERT_NE(subchannel, nullptr);
  EXPECT_TRUE(subchannel->ConnectionRequested());
  subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  EXPECT_EQ(nullptr, FindSubchannel(kAddresses[1]));
  EXPECT_EQ(nullptr, FindSubchannel(kAddresses[2]));
  subchannel->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  auto address = ExpectPickComplete(picker.get(), {address0_attribute});
  EXPECT_EQ(address, kAddresses[0]);
}

TEST_F(RingHashTest, SameAddressListedMultipleTimes) {
  const std::array<absl::string_view, 3> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:441"};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kAddresses, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  auto* address0_attribute = MakeHashAttribute(kAddresses[0]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  auto* subchannel = FindSubchannel(kAddresses[0]);
  ASSERT_NE(subchannel, nullptr);
  EXPECT_TRUE(subchannel->ConnectionRequested());
  subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  subchannel->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  auto address = ExpectPickComplete(picker.get(), {address0_attribute});
  EXPECT_EQ(address, kAddresses[0]);
}

TEST_F(RingHashTest, MultipleAddressesPerEndpoint) {
  constexpr std::array<absl::string_view, 2> kEndpoint1Addresses = {
      "ipv4:127.0.0.1:443", "ipv4:127.0.0.1:444"};
  constexpr std::array<absl::string_view, 2> kEndpoint2Addresses = {
      "ipv4:127.0.0.1:445", "ipv4:127.0.0.1:446"};
  const std::array<EndpointAddresses, 2> kEndpoints = {
      MakeEndpointAddresses(kEndpoint1Addresses),
      MakeEndpointAddresses(kEndpoint2Addresses)};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kEndpoints, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  // Normal connection to first address of the first endpoint.
  auto* address0_attribute = MakeHashAttribute(kEndpoint1Addresses[0]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  auto* subchannel = FindSubchannel(kEndpoint1Addresses[0]);
  ASSERT_NE(subchannel, nullptr);
  EXPECT_TRUE(subchannel->ConnectionRequested());
  auto* subchannel2 = FindSubchannel(kEndpoint1Addresses[1]);
  ASSERT_NE(subchannel2, nullptr);
  EXPECT_FALSE(subchannel2->ConnectionRequested());
  subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  subchannel->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  auto address = ExpectPickComplete(picker.get(), {address0_attribute});
  EXPECT_EQ(address, kEndpoint1Addresses[0]);
  // Now that connection fails.
  subchannel->SetConnectivityState(GRPC_CHANNEL_IDLE);
  ExpectReresolutionRequest();
  picker = ExpectState(GRPC_CHANNEL_IDLE);
  EXPECT_FALSE(subchannel->ConnectionRequested());
  EXPECT_FALSE(subchannel2->ConnectionRequested());
  // The LB policy will try to reconnect when it gets another pick.
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  EXPECT_TRUE(subchannel->ConnectionRequested());
  subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  // The connection attempt fails.
  subchannel->SetConnectivityState(GRPC_CHANNEL_TRANSIENT_FAILURE,
                                   absl::UnavailableError("ugh"));
  // The PF child policy will try to connect to the second address for the
  // endpoint.
  EXPECT_TRUE(subchannel2->ConnectionRequested());
  subchannel2->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  subchannel2->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  address = ExpectPickComplete(picker.get(), {address0_attribute});
  EXPECT_EQ(address, kEndpoint1Addresses[1]);
}

TEST_F(RingHashTest,
       TriggersConnectionAttemptsInConnectingAndTransientFailureWithoutPicks) {
  const std::array<absl::string_view, 4> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:443",
      "ipv4:127.0.0.1:444"};
  std::array<SubchannelState*, 4> subchannels;
  for (size_t i = 0; i < subchannels.size(); ++i) {
    subchannels[i] = CreateSubchannel(kAddresses[i]);
  }
  absl::flat_hash_set<SubchannelState*> failed_subchannels;
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kAddresses, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  // Do a pick for subchannel 0.  This will trigger a connection attempt,
  // which will fail.
  auto* address0_attribute = MakeHashAttribute(kAddresses[0]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  EXPECT_TRUE(subchannels[0]->ConnectionRequested());
  for (size_t i = 1; i < subchannels.size(); ++i) {
    EXPECT_FALSE(subchannels[i]->ConnectionRequested()) << "index " << i;
  }
  subchannels[0]->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  for (size_t i = 0; i < subchannels.size(); ++i) {
    EXPECT_FALSE(subchannels[i]->ConnectionRequested()) << "index " << i;
  }
  subchannels[0]->SetConnectivityState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("connection attempt failed"));
  failed_subchannels.insert(subchannels[0]);
  // With one subchannel in state TF and the rest in IDLE, we report
  // CONNECTING.  This should automatically trigger a connection attempt
  // on exactly one other subchannel, even without picks.
  ExpectReresolutionRequest();
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  SubchannelState* connecting_subchannel = nullptr;
  for (size_t i = 0; i < subchannels.size(); ++i) {
    if (subchannels[i]->ConnectionRequested()) {
      ASSERT_EQ(connecting_subchannel, nullptr) << "index " << i;
      connecting_subchannel = subchannels[i];
    }
  }
  ASSERT_NE(connecting_subchannel, nullptr);
  // This subchannel will also fail to connect.
  connecting_subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  for (size_t i = 0; i < subchannels.size(); ++i) {
    EXPECT_FALSE(subchannels[i]->ConnectionRequested());
  }
  connecting_subchannel->SetConnectivityState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("connection attempt failed"));
  failed_subchannels.insert(connecting_subchannel);
  // Now that there are two subchannels in TF, the policy will report TF
  // to the channel.  It will also trigger a connection attempt on exactly
  // one more subchannel, still without any picks.
  ExpectReresolutionRequest();
  picker = ExpectState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("no reachable endpoints; last error: "
                             "UNAVAILABLE: connection attempt failed"));
  connecting_subchannel = nullptr;
  for (size_t i = 0; i < subchannels.size(); ++i) {
    if (subchannels[i]->ConnectionRequested()) {
      ASSERT_EQ(connecting_subchannel, nullptr) << "index " << i;
      connecting_subchannel = subchannels[i];
    }
  }
  ASSERT_NE(connecting_subchannel, nullptr);
  ASSERT_FALSE(failed_subchannels.contains(connecting_subchannel));
  // This subchannel will also fail to connect.
  connecting_subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("no reachable endpoints; last error: "
                             "UNAVAILABLE: connection attempt failed"));
  for (size_t i = 0; i < subchannels.size(); ++i) {
    EXPECT_FALSE(subchannels[i]->ConnectionRequested());
  }
  connecting_subchannel->SetConnectivityState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("connection attempt failed"));
  failed_subchannels.insert(connecting_subchannel);
  // The policy will once again report TF.  It will also trigger a connection
  // attempt on the last subchannel, again without any picks.
  ExpectReresolutionRequest();
  picker = ExpectState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("no reachable endpoints; last error: "
                             "UNAVAILABLE: connection attempt failed"));
  connecting_subchannel = nullptr;
  for (size_t i = 0; i < subchannels.size(); ++i) {
    if (subchannels[i]->ConnectionRequested()) {
      ASSERT_EQ(connecting_subchannel, nullptr) << "index " << i;
      connecting_subchannel = subchannels[i];
    }
  }
  ASSERT_NE(connecting_subchannel, nullptr);
  ASSERT_FALSE(failed_subchannels.contains(connecting_subchannel));
  // This subchannel will also fail to connect.
  connecting_subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("no reachable endpoints; last error: "
                             "UNAVAILABLE: connection attempt failed"));
  for (size_t i = 0; i < subchannels.size(); ++i) {
    EXPECT_FALSE(subchannels[i]->ConnectionRequested());
  }
  connecting_subchannel->SetConnectivityState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("connection attempt failed"));
  failed_subchannels.insert(connecting_subchannel);
  ExpectReresolutionRequest();
  picker = ExpectState(
      GRPC_CHANNEL_TRANSIENT_FAILURE,
      absl::UnavailableError("no reachable endpoints; last error: "
                             "UNAVAILABLE: connection attempt failed"));
  // Now one of the subchannels goes IDLE.  The pick_first child will
  // trigger a new connection attempt, which will succeed this time.
  subchannels[2]->SetConnectivityState(GRPC_CHANNEL_IDLE);
  EXPECT_TRUE(subchannels[2]->ConnectionRequested());
  subchannels[2]->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  subchannels[2]->SetConnectivityState(GRPC_CHANNEL_READY);
  // Now the policy will report READY.
  picker = ExpectState(GRPC_CHANNEL_READY);
  auto address = ExpectPickComplete(picker.get(), {address0_attribute});
  EXPECT_EQ(address, kAddresses[2]);
}

TEST_F(RingHashTest, EndpointHashKeys) {
  const std::array<absl::string_view, 3> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:443"};
  const std::array<absl::string_view, 3> kHashKeys = {"foo", "bar", "baz"};
  std::vector<EndpointAddresses> endpoints;
  for (size_t i = 0; i < 3; ++i) {
    endpoints.push_back(MakeEndpointAddresses(
        {kAddresses[i]},
        ChannelArgs().Set(GRPC_ARG_RING_HASH_ENDPOINT_HASH_KEY, kHashKeys[i])));
  };
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(endpoints, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  auto* hash_attribute = MakeHashAttributeForString(kHashKeys[1]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting, {hash_attribute});
  auto* subchannel = FindSubchannel(kAddresses[1]);
  ASSERT_NE(subchannel, nullptr);
  EXPECT_TRUE(subchannel->ConnectionRequested());
  subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting, {hash_attribute});
  EXPECT_EQ(nullptr, FindSubchannel(kAddresses[0]));
  EXPECT_EQ(nullptr, FindSubchannel(kAddresses[2]));
  subchannel->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  auto address = ExpectPickComplete(picker.get(), {hash_attribute});
  EXPECT_EQ(address, kAddresses[1]);
}

class RingHashEndpointHashKeyLengthTest
    : public RingHashTest,
      public ::testing::WithParamInterface<size_t> {};

TEST_P(RingHashEndpointHashKeyLengthTest, SingleEndpoint) {
  constexpr absl::string_view kAddress = "ipv4:127.0.0.1:441";
  const std::string hash_key(GetParam(), 'a');
  const std::array<EndpointAddresses, 1> kEndpoints = {MakeEndpointAddresses(
      {kAddress},
      ChannelArgs().Set(GRPC_ARG_RING_HASH_ENDPOINT_HASH_KEY, hash_key))};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kEndpoints, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  auto* hash_attribute = MakeHashAttributeForString(hash_key);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting, {hash_attribute});
  auto* subchannel = FindSubchannel(kAddress);
  ASSERT_NE(subchannel, nullptr);
  EXPECT_TRUE(subchannel->ConnectionRequested());
  subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  subchannel->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  EXPECT_EQ(ExpectPickComplete(picker.get(), {hash_attribute}), kAddress);
}

INSTANTIATE_TEST_SUITE_P(EndpointHashKeyLengths,
                         RingHashEndpointHashKeyLengthTest,
                         ::testing::Values(100, 192, 193, 194, 195, 196, 391,
                                           447, 511));

TEST_F(RingHashTest, MultipleLongEndpointHashKeys) {
  constexpr std::array<size_t, 6> kLengths = {195, 196, 391, 447, 511, 1023};
  constexpr std::array<absl::string_view, 6> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:443",
      "ipv4:127.0.0.1:444", "ipv4:127.0.0.1:445", "ipv4:127.0.0.1:446"};
  std::vector<std::string> hash_keys;
  std::vector<EndpointAddresses> endpoints;
  hash_keys.reserve(kLengths.size());
  endpoints.reserve(kLengths.size());
  for (size_t i = 0; i < kLengths.size(); ++i) {
    hash_keys.emplace_back(kLengths[i], static_cast<char>('a' + i));
    endpoints.push_back(MakeEndpointAddresses(
        {kAddresses[i]},
        ChannelArgs().Set(GRPC_ARG_RING_HASH_ENDPOINT_HASH_KEY, hash_keys[i])));
  }
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(endpoints, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  for (size_t i = 0; i < kLengths.size(); ++i) {
    auto* hash_attr_0 = MakeHashAttributeForString(hash_keys[i], 0);
    ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                     LoadBalancingPolicy::kDelayTypeConnecting, {hash_attr_0});
    auto* subchannel = FindSubchannel(kAddresses[i]);
    ASSERT_NE(subchannel, nullptr);
    EXPECT_TRUE(subchannel->ConnectionRequested());
    subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
    picker = ExpectState(i == 0 ? GRPC_CHANNEL_CONNECTING : GRPC_CHANNEL_READY);
    subchannel->SetConnectivityState(GRPC_CHANNEL_READY);
    picker = ExpectState(GRPC_CHANNEL_READY);
    EXPECT_EQ(ExpectPickComplete(picker.get(), {hash_attr_0}), kAddresses[i]);
    auto* hash_attr_10 = MakeHashAttributeForString(hash_keys[i], 10);
    EXPECT_EQ(ExpectPickComplete(picker.get(), {hash_attr_10}), kAddresses[i]);
  }
}

TEST_F(RingHashTest, PickFailsWithoutRequestHashAttribute) {
  const std::array<absl::string_view, 3> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:443"};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kAddresses, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  ExpectPickFail(picker.get(), [&](const absl::Status& status) {
    EXPECT_EQ(status, absl::InternalError("hash attribute not present"));
  });
}

TEST_F(RingHashTest, RequestHashHeaderNotEnabled) {
  ScopedEnvVar env("GRPC_EXPERIMENTAL_RING_HASH_SET_REQUEST_HASH_KEY", "false");
  const std::array<absl::string_view, 3> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:443"};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kAddresses, MakeRingHashConfig(0, 0, "foo")),
                  lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  ExpectPickFail(picker.get(), [&](const absl::Status& status) {
    EXPECT_EQ(status, absl::InternalError("hash attribute not present"));
  });
}

TEST_F(RingHashTest, RequestHashHeader) {
  const std::array<absl::string_view, 3> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:443"};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kAddresses, MakeRingHashConfig(0, 0, "foo")),
                  lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  std::string hash_key =
      absl::StrCat(absl::StripPrefix(kAddresses[0], "ipv4:"), "_0");
  std::map<std::string, std::string> metadata = {{"foo", hash_key}};
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   /*call_attributes=*/{}, metadata);
  auto* subchannel = FindSubchannel(kAddresses[0]);
  ASSERT_NE(subchannel, nullptr);
  EXPECT_TRUE(subchannel->ConnectionRequested());
  subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting, {}, metadata);
  EXPECT_EQ(nullptr, FindSubchannel(kAddresses[1]));
  EXPECT_EQ(nullptr, FindSubchannel(kAddresses[2]));
  subchannel->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  auto address = ExpectPickComplete(picker.get(), {}, metadata);
  EXPECT_EQ(address, kAddresses[0]);
}

TEST_F(RingHashTest, RequestHashHeaderNotPresent) {
  const std::array<absl::string_view, 3> kAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442", "ipv4:127.0.0.1:443"};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kAddresses, MakeRingHashConfig(0, 0, "foo")),
                  lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  ExpectPickQueued(picker.get(), "ring_hash: random endpoint connecting");
  // It will randomly pick one.
  size_t index = 0;
  SubchannelState* subchannel = nullptr;
  for (; index < kAddresses.size(); ++index) {
    subchannel = FindSubchannel(kAddresses[index]);
    if (subchannel != nullptr) {
      LOG(INFO) << "Randomly picked subchannel index " << index;
      break;
    }
  }
  ASSERT_NE(subchannel, nullptr);
  EXPECT_TRUE(subchannel->ConnectionRequested());
  subchannel->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: random endpoint connecting");
  // No other subchannels should have been created yet.
  for (size_t i = 0; i < kAddresses.size(); ++i) {
    if (i != index) EXPECT_EQ(nullptr, FindSubchannel(kAddresses[i]));
  }
  subchannel->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  auto address = ExpectPickComplete(picker.get());
  EXPECT_EQ(address, kAddresses[index]);
}

TEST_F(RingHashTest, FallbackDelayReason) {
  const std::array<absl::string_view, 2> kAddresses = {"ipv4:127.0.0.1:441",
                                                       "ipv4:127.0.0.1:442"};
  EXPECT_EQ(
      ApplyUpdate(BuildUpdate(kAddresses, MakeRingHashConfig()), lb_policy()),
      absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  auto* address0_attribute = MakeHashAttribute(kAddresses[0]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
  auto* subchannel0 = FindSubchannel(kAddresses[0]);
  ASSERT_NE(subchannel0, nullptr);
  EXPECT_TRUE(subchannel0->ConnectionRequested());
  subchannel0->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  subchannel0->SetConnectivityState(GRPC_CHANNEL_TRANSIENT_FAILURE,
                                    absl::UnavailableError("sc0 failed"));
  ExpectReresolutionRequest();
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  auto* subchannel1 = FindSubchannel(kAddresses[1]);
  ASSERT_NE(subchannel1, nullptr);
  EXPECT_TRUE(subchannel1->ConnectionRequested());
  subchannel1->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  ExpectPickQueued(picker.get(), "ring_hash: fallback endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address0_attribute});
}

TEST_F(RingHashTest, RequestConnectionForRemovedEndpoint) {
  const std::array<absl::string_view, 2> kInitialAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442"};
  EXPECT_EQ(ApplyUpdate(BuildUpdate(kInitialAddresses, MakeRingHashConfig()),
                        lb_policy()),
            absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  auto* address1_attribute = MakeHashAttribute(kInitialAddresses[1]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address1_attribute});
  // Remove endpoint 1 before the queued callback executes.
  const std::array<absl::string_view, 1> kRemainingAddresses = {
      "ipv4:127.0.0.1:441"};
  EXPECT_EQ(ApplyUpdate(BuildUpdate(kRemainingAddresses, MakeRingHashConfig()),
                        lb_policy()),
            absl::OkStatus());
  auto updated_picker = ExpectState(GRPC_CHANNEL_IDLE);
  DrainPendingWork();
  EXPECT_EQ(FindSubchannel(kInitialAddresses[0]), nullptr);
  EXPECT_EQ(FindSubchannel(kInitialAddresses[1]), nullptr);
  // A subsequent pick on the old picker also does not connect removed
  // endpoints.
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address1_attribute});
  DrainPendingWork();
  EXPECT_EQ(FindSubchannel(kInitialAddresses[0]), nullptr);
  EXPECT_EQ(FindSubchannel(kInitialAddresses[1]), nullptr);
  // The remaining endpoint connects normally via the updated picker.
  auto* address0_attribute = MakeHashAttribute(kRemainingAddresses[0]);
  ExpectPickQueued(
      updated_picker.get(), "ring_hash: primary endpoint connecting",
      LoadBalancingPolicy::kDelayTypeConnecting, {address0_attribute});
  auto* subchannel0 = FindSubchannel(kRemainingAddresses[0]);
  ASSERT_NE(subchannel0, nullptr);
  EXPECT_TRUE(subchannel0->ConnectionRequested());
}

TEST_F(RingHashTest, RequestConnectionForRetainedEndpointAfterUpdate) {
  const std::array<absl::string_view, 2> kInitialAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442"};
  EXPECT_EQ(ApplyUpdate(BuildUpdate(kInitialAddresses, MakeRingHashConfig()),
                        lb_policy()),
            absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  auto* address1_attribute = MakeHashAttribute(kInitialAddresses[1]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address1_attribute});
  // Remove endpoint 0 while retaining endpoint 1.
  const std::array<absl::string_view, 1> kRemainingAddresses = {
      "ipv4:127.0.0.1:442"};
  EXPECT_EQ(ApplyUpdate(BuildUpdate(kRemainingAddresses, MakeRingHashConfig()),
                        lb_policy()),
            absl::OkStatus());
  ExpectState(GRPC_CHANNEL_IDLE);
  DrainPendingWork();
  EXPECT_EQ(FindSubchannel(kInitialAddresses[0]), nullptr);
  auto* subchannel1 = FindSubchannel(kInitialAddresses[1]);
  ASSERT_NE(subchannel1, nullptr);
  EXPECT_TRUE(subchannel1->ConnectionRequested());
}

TEST_F(RingHashTest, RequestConnectionForRemovedEndpointAfterIdle) {
  const std::array<absl::string_view, 2> kInitialAddresses = {
      "ipv4:127.0.0.1:441", "ipv4:127.0.0.1:442"};
  EXPECT_EQ(ApplyUpdate(BuildUpdate(kInitialAddresses, MakeRingHashConfig()),
                        lb_policy()),
            absl::OkStatus());
  auto picker = ExpectState(GRPC_CHANNEL_IDLE);
  auto* address1_attribute = MakeHashAttribute(kInitialAddresses[1]);
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address1_attribute});
  auto* subchannel1 = FindSubchannel(kInitialAddresses[1]);
  ASSERT_NE(subchannel1, nullptr);
  EXPECT_TRUE(subchannel1->ConnectionRequested());
  subchannel1->SetConnectivityState(GRPC_CHANNEL_CONNECTING);
  picker = ExpectState(GRPC_CHANNEL_CONNECTING);
  subchannel1->SetConnectivityState(GRPC_CHANNEL_READY);
  picker = ExpectState(GRPC_CHANNEL_READY);
  // Transition endpoint 1 back to IDLE before queuing a new connection.
  subchannel1->SetConnectivityState(GRPC_CHANNEL_IDLE);
  ExpectReresolutionRequest();
  picker = ExpectState(GRPC_CHANNEL_IDLE);
  EXPECT_FALSE(subchannel1->ConnectionRequested());
  ExpectPickQueued(picker.get(), "ring_hash: primary endpoint connecting",
                   LoadBalancingPolicy::kDelayTypeConnecting,
                   {address1_attribute});
  // Remove endpoint 1 before the queued callback executes.
  const std::array<absl::string_view, 1> kRemainingAddresses = {
      "ipv4:127.0.0.1:441"};
  EXPECT_EQ(ApplyUpdate(BuildUpdate(kRemainingAddresses, MakeRingHashConfig()),
                        lb_policy()),
            absl::OkStatus());
  ExpectState(GRPC_CHANNEL_IDLE);
  DrainPendingWork();
  EXPECT_FALSE(subchannel1->ConnectionRequested());
  EXPECT_EQ(FindSubchannel(kInitialAddresses[0]), nullptr);
}

}  // namespace
}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestEnvironment env(&argc, argv);
  return RUN_ALL_TESTS();
}

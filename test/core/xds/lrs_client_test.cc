//
// Copyright 2026 gRPC authors.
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

#include <gtest/gtest.h>

#include <set>
#include <string>

#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "src/core/xds/xds_client/lrs_client.h"
#include "test/core/test_util/test_config.h"
#include "test/core/xds/lrs_client_test_peer.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace testing {
namespace {

// Encoded LoadStatsResponse with only send_all_clusters set (field 4,
// varint true). Field 2 (load_reporting_interval) is absent.
const char kResponseWithoutInterval[] = "\x20\x01";

// Same response with load_reporting_interval set to 5 seconds
// (field 2, length-delimited, Duration{seconds: 5}).
const char kResponseWithInterval[] = "\x20\x01\x12\x02\x08\x05";

TEST(LrsClientTest, ParseLrsResponseMissingIntervalDefaultsToTenSeconds) {
  // ParseLrsResponse only uses the client's def pool and mutex, so the
  // client can be constructed with null dependencies for this test.
  auto lrs_client = MakeRefCounted<LrsClient>(nullptr, "", "", nullptr,
                                              nullptr);
  LrsClientTestPeer peer(lrs_client.get());
  bool send_all_clusters = false;
  std::set<std::string> cluster_names;
  Duration load_reporting_interval;
  absl::Status status = peer.ParseLrsResponse(
      absl::string_view(kResponseWithoutInterval,
                        sizeof(kResponseWithoutInterval) - 1),
      &send_all_clusters, &cluster_names, &load_reporting_interval);
  // load_reporting_interval is optional in the LRS API: a missing
  // interval defaults to 10s (as in gRPC Java/Go) instead of rejecting
  // the response. Before the fix, this dereferenced the NULL interval
  // pointer and crashed the process (SIGSEGV); the PR then made it an
  // error, which still discarded the whole response.
  EXPECT_TRUE(status.ok());
  EXPECT_TRUE(send_all_clusters);
  EXPECT_EQ(load_reporting_interval, Duration::Seconds(10));
}

TEST(LrsClientTest, ParseLrsResponseWithIntervalReturnsOk) {
  auto lrs_client = MakeRefCounted<LrsClient>(nullptr, "", "", nullptr,
                                              nullptr);
  LrsClientTestPeer peer(lrs_client.get());
  bool send_all_clusters = false;
  std::set<std::string> cluster_names;
  Duration load_reporting_interval;
  absl::Status status = peer.ParseLrsResponse(
      absl::string_view(kResponseWithInterval,
                        sizeof(kResponseWithInterval) - 1),
      &send_all_clusters, &cluster_names, &load_reporting_interval);
  EXPECT_TRUE(status.ok());
  EXPECT_TRUE(send_all_clusters);
  EXPECT_EQ(load_reporting_interval, Duration::Seconds(5));
}

}  // namespace
}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestEnvironment env(&argc, argv);
  return RUN_ALL_TESTS();
}

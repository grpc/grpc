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

#include "src/core/call/call_arena_allocator.h"

#include <grpc/support/sync.h>
#include <grpc/support/time.h>
#include <inttypes.h>
#include <string.h>

#include <algorithm>
#include <iosfwd>
#include <limits>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/thd.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/strings/str_join.h"

namespace grpc_core {

TEST(CallArenaAllocatorTest, SettlesEmpty) {
  auto allocator = MakeRefCounted<CallArenaAllocator>(
      ResourceQuota::Default()->memory_quota()->CreateMemoryAllocator(
          "test-allocator"),
      1);
  for (int i = 0; i < 10000; i++) {
    allocator->MakeArena();
  }
  auto estimate = allocator->CallSizeEstimate();
  for (int i = 0; i < 10000; i++) {
    allocator->MakeArena();
  }
  EXPECT_EQ(estimate, allocator->CallSizeEstimate());
}

TEST(CallArenaAllocatorTest, SettlesWithAllocation) {
  auto allocator = MakeRefCounted<CallArenaAllocator>(
      ResourceQuota::Default()->memory_quota()->CreateMemoryAllocator(
          "test-allocator"),
      1);
  for (int i = 0; i < 10000; i++) {
    allocator->MakeArena()->Alloc(10000);
  }
  auto estimate = allocator->CallSizeEstimate();
  for (int i = 0; i < 10000; i++) {
    allocator->MakeArena()->Alloc(10000);
  }
  LOG(INFO) << estimate;
}

namespace {

// The largest value CallSizeEstimate() may return: the bound on the tracked
// estimate plus the round up slack added by CallSizeEstimate().
constexpr size_t kMaxReturnedEstimate =
    CallSizeEstimator::kMaxCallSizeEstimate + 512;

// Reports `size` to the estimator. An update is a single weak compare-exchange
// that is allowed to fail spuriously, so repeat it.
void Update(CallSizeEstimator& estimator, size_t size) {
  for (int i = 0; i < 16; i++) {
    estimator.UpdateCallSizeEstimate(size);
  }
}

}  // namespace

TEST(CallSizeEstimatorTest, InitialEstimateIsBounded) {
  for (size_t initial : {CallSizeEstimator::kMaxCallSizeEstimate + 256,
                         size_t{1} << 30, std::numeric_limits<size_t>::max()}) {
    CallSizeEstimator estimator(initial);
    EXPECT_GE(estimator.CallSizeEstimate(),
              CallSizeEstimator::kMaxCallSizeEstimate)
        << initial;
    EXPECT_LE(estimator.CallSizeEstimate(), kMaxReturnedEstimate) << initial;
  }
}

TEST(CallSizeEstimatorTest, UpdateIsBounded) {
  for (size_t size : {CallSizeEstimator::kMaxCallSizeEstimate + 256,
                      size_t{1} << 30, std::numeric_limits<size_t>::max()}) {
    CallSizeEstimator estimator(1024);
    Update(estimator, size);
    EXPECT_GE(estimator.CallSizeEstimate(),
              CallSizeEstimator::kMaxCallSizeEstimate)
        << size;
    EXPECT_LE(estimator.CallSizeEstimate(), kMaxReturnedEstimate) << size;
  }
}

TEST(CallSizeEstimatorTest, UpdateBelowBoundIsTracked) {
  CallSizeEstimator estimator(1024);
  Update(estimator, 10000);
  // 10000 plus the round up slack, rounded down to a multiple of 256.
  EXPECT_EQ(estimator.CallSizeEstimate(), size_t{10496});
}

TEST(CallSizeEstimatorTest, DecaysFromBound) {
  CallSizeEstimator estimator(1024);
  Update(estimator, size_t{1} << 30);
  EXPECT_EQ(estimator.CallSizeEstimate(), kMaxReturnedEstimate);
  for (int i = 0; i < 2000; i++) {
    estimator.UpdateCallSizeEstimate(1024);
  }
  EXPECT_LT(estimator.CallSizeEstimate(), size_t{4096});
}

TEST(CallArenaAllocatorTest, EstimateIsBoundedAfterLargeArena) {
  auto allocator = MakeRefCounted<CallArenaAllocator>(
      ResourceQuota::Default()->memory_quota()->CreateMemoryAllocator(
          "test-allocator"),
      1024);
  {
    auto arena = allocator->MakeArena();
    void* p = arena->Alloc(4 * CallSizeEstimator::kMaxCallSizeEstimate);
    EXPECT_NE(p, nullptr);
    EXPECT_GT(arena->TotalUsedBytes(),
              4 * CallSizeEstimator::kMaxCallSizeEstimate);
  }
  EXPECT_LE(allocator->CallSizeEstimate(), kMaxReturnedEstimate);
  // Later arenas are still usable beyond the bound.
  auto arena = allocator->MakeArena();
  EXPECT_NE(arena->Alloc(4 * CallSizeEstimator::kMaxCallSizeEstimate), nullptr);
}

TEST(CallArenaAllocatorTest, MakeArenaWithLargeInitialEstimate) {
  auto allocator = MakeRefCounted<CallArenaAllocator>(
      ResourceQuota::Default()->memory_quota()->CreateMemoryAllocator(
          "test-allocator"),
      size_t{1} << 30);
  EXPECT_LE(allocator->CallSizeEstimate(), kMaxReturnedEstimate);
  auto arena = allocator->MakeArena();
  EXPECT_NE(arena->Alloc(1024), nullptr);
}

}  // namespace grpc_core

int main(int argc, char* argv[]) {
  grpc::testing::TestEnvironment give_me_a_name(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

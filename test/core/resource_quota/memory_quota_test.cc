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

#include "src/core/lib/resource_quota/memory_quota.h"

#include <grpc/slice.h>
#include <grpc/support/log.h>
#include <stdint.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "src/core/config/config_vars.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/resource_tracker/resource_tracker.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/sync.h"
#include "test/core/resource_quota/call_checker.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace testing {

//
// Helpers
//

class MockResourceTracker : public ResourceTracker {
 public:
  std::vector<std::string> GetMetrics() const override { return {"memory"}; }

  absl::StatusOr<double> GetMetricValue(
      const std::string& metric_name) const override {
    if (metric_name == "memory") {
      return memory_pressure_;
    }
    return absl::NotFoundError("Metric not found");
  }

  void SetMemoryPressure(double pressure) { memory_pressure_ = pressure; }

 private:
  double memory_pressure_ = 0.0;
};

template <size_t kSize>
struct Sized {
  char blah[kSize];
  virtual ~Sized() {}
};

class ScopedExperiment {
 public:
  explicit ScopedExperiment(absl::string_view experiments) {
    ConfigVars::Reset();
    ConfigVars::Overrides overrides;
    overrides.experiments = std::string(experiments);
    ConfigVars::SetOverrides(overrides);
    TestOnlyReloadExperimentsFromConfigVariables();
  }
  ~ScopedExperiment() {
    ConfigVars::Reset();
    TestOnlyReloadExperimentsFromConfigVariables();
  }
};

//
// MemoryRequestTest
//

TEST(MemoryRequestTest, ConversionFromSize) {
  MemoryRequest request = 3;
  EXPECT_EQ(request.min(), 3);
  EXPECT_EQ(request.max(), 3);
}

TEST(MemoryRequestTest, MinMax) {
  MemoryRequest request(3, 7);
  EXPECT_EQ(request.min(), 3);
  EXPECT_EQ(request.max(), 7);
}

//
// MemoryQuotaTest
//

TEST(MemoryQuotaTest, NoOp) {
  MemoryQuota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
}

TEST(MemoryQuotaTest, CreateAllocatorNoOp) {
  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  auto memory_allocator = memory_quota.CreateMemoryAllocator("bar");
}

TEST(MemoryQuotaTest, CreateObjectFromAllocator) {
  ExecCtx exec_ctx;
  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  auto memory_allocator = memory_quota.CreateMemoryAllocator("bar");
  auto object = memory_allocator.MakeUnique<Sized<4096>>();
}

TEST(MemoryQuotaTest, CreateSomeObjectsAndExpectReclamation) {
  ExecCtx exec_ctx;

  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  memory_quota.SetSize(4096);
  auto memory_allocator = memory_quota.CreateMemoryOwner();
  auto object = memory_allocator.MakeUnique<Sized<2048>>();

  auto checker1 = CallChecker::Make();
  memory_allocator.PostReclaimer(
      ReclamationPass::kDestructive,
      [&object, checker1](std::optional<ReclamationSweep> sweep) {
        checker1->Called();
        EXPECT_TRUE(sweep.has_value());
        object.reset();
      });
  auto object2 = memory_allocator.MakeUnique<Sized<2048>>();
  exec_ctx.Flush();
  EXPECT_EQ(object.get(), nullptr);

  auto checker2 = CallChecker::Make();
  memory_allocator.PostReclaimer(
      ReclamationPass::kDestructive,
      [&object2, checker2](std::optional<ReclamationSweep> sweep) {
        checker2->Called();
        EXPECT_TRUE(sweep.has_value());
        object2.reset();
      });
  auto object3 = memory_allocator.MakeUnique<Sized<2048>>();
  exec_ctx.Flush();
  EXPECT_EQ(object2.get(), nullptr);
}

TEST(MemoryQuotaTest, ReserveRangeNoPressure) {
  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  auto memory_allocator = memory_quota.CreateMemoryAllocator("bar");
  size_t total = 0;
  for (int i = 0; i < 10000; i++) {
    ExecCtx exec_ctx;
    auto n = memory_allocator.Reserve(MemoryRequest(100, 40000));
    EXPECT_EQ(n, 40000);
    total += n;
  }
  memory_allocator.Release(total);
}

TEST(MemoryQuotaTest, MakeSlice) {
  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  auto memory_allocator = memory_quota.CreateMemoryAllocator("bar");
  std::vector<grpc_slice> slices;
  for (int i = 1; i < 1000; i++) {
    ExecCtx exec_ctx;
    int min = i;
    int max = (10 * i) - 9;
    slices.push_back(memory_allocator.MakeSlice(MemoryRequest(min, max)));
  }
  ExecCtx exec_ctx;
  for (grpc_slice slice : slices) {
    grpc_slice_unref(slice);
  }
}

// SliceRefCountSize() must be the exact size of the header that MakeSlice()
// places in front of the payload, so callers can subtract it from a block size.
TEST(MemoryQuotaTest, SliceRefCountSizeMatchesPayloadOffset) {
  ExecCtx exec_ctx;
  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  auto memory_allocator = memory_quota.CreateMemoryAllocator("bar");
  grpc_slice slice = memory_allocator.MakeSlice(MemoryRequest(100));
  EXPECT_EQ(static_cast<size_t>(slice.data.refcounted.bytes -
                                reinterpret_cast<uint8_t*>(slice.refcount)),
            GrpcMemoryAllocatorImpl::SliceRefCountSize());
  grpc_slice_unref(slice);
}

TEST(MemoryQuotaTest, ContainerAllocator) {
  ExecCtx exec_ctx;
  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  auto memory_allocator = memory_quota.CreateMemoryAllocator("bar");
  Vector<int> vec(&memory_allocator);
  for (int i = 0; i < 100000; i++) {
    vec.push_back(i);
  }
}

TEST(MemoryQuotaTest, NoBunchingIfIdle) {
  // Ensure that we don't queue up useless reclamations even if there are no
  // memory reclamations needed.
  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  std::atomic<size_t> count_reclaimers_called{0};

  for (size_t i = 0; i < 10000; i++) {
    ExecCtx exec_ctx;
    auto memory_owner = memory_quota.CreateMemoryOwner();
    memory_owner.PostReclaimer(
        ReclamationPass::kDestructive,
        [&count_reclaimers_called](std::optional<ReclamationSweep> sweep) {
          EXPECT_FALSE(sweep.has_value());
          count_reclaimers_called.fetch_add(1, std::memory_order_relaxed);
        });
    auto object = memory_owner.MakeUnique<Sized<2048>>();
  }

  EXPECT_GE(count_reclaimers_called.load(std::memory_order_relaxed), 8000);
}

TEST(MemoryQuotaTest, AllMemoryQuotas) {
  auto gather = []() {
    std::set<std::string> all_names;
    for (const auto& q : AllMemoryQuotas()) {
      all_names.emplace(q->name());
    }
    return all_names;
  };

  auto m1 = MakeMemoryQuota(MakeRefCounted<channelz::ResourceQuotaNode>("m1"));
  auto m2 = MakeMemoryQuota(MakeRefCounted<channelz::ResourceQuotaNode>("m2"));

  EXPECT_EQ(gather(), std::set<std::string>({"m1", "m2"}));
  m1.reset();
  EXPECT_EQ(gather(), std::set<std::string>({"m2"}));
}

TEST(MemoryQuotaTest, TakeCanRunWithoutExecCtx) {
  // Confirm that we are indeed running without an ExecCtx.
  EXPECT_EQ(ExecCtx::Get(), nullptr);

  // Create a resource quota with a small memory limit.
  auto quota = MakeResourceQuota("test_resource_quota");
  quota->memory_quota()->SetSize(1024);

  {
    // Create an allocator from this quota.
    auto allocator =
        quota->memory_quota()->CreateMemoryAllocator("test_allocator");

    // Since the quota is 1024 and we ask for 2048, it will enter overcommit.
    // In overcommit, Take() calls ForceWakeup() on the reclaimer activity.
    auto slice = allocator.MakeSlice(2048);
    grpc_slice_unref(slice);
  }
}

TEST(MemoryQuotaTest, ContainerMemoryAccountedFor) {
  MemoryQuota memory_quota(MakeRefCounted<channelz::ResourceQuotaNode>("foo"));
  memory_quota.SetSize(1000000);
  EXPECT_EQ(ContainerMemoryPressure(), 0.0);
  auto owner = memory_quota.CreateMemoryOwner();
  const double original_memory_pressure =
      owner.GetPressureInfo().instantaneous_pressure;
  EXPECT_LT(original_memory_pressure, 0.01);

  MockResourceTracker mock_tracker;
  ResourceTracker::Set(&mock_tracker);

  mock_tracker.SetMemoryPressure(1.0);
  EXPECT_EQ(owner.GetPressureInfo().instantaneous_pressure, 1.0);
  mock_tracker.SetMemoryPressure(0.0);
  EXPECT_EQ(owner.GetPressureInfo().instantaneous_pressure,
            original_memory_pressure);

  ResourceTracker::Set(nullptr);
}

TEST(MemoryQuotaTest, PerCpuCacheBoundsPhantomMemoryAcrossManyAllocators) {
  ScopedExperiment exp("resource_quota_per_cpu_cache");
  ExecCtx exec_ctx;

  constexpr size_t kQuotaSize = 64 * 1024 * 1024;
  auto quota =
      MakeMemoryQuota(MakeRefCounted<channelz::ResourceQuotaNode>("per_cpu"));
  quota->SetSize(kQuotaSize);

  // Create 1,000 allocators that each reserve and release 8 KiB. Even at the
  // 64-shard cap (cap = 64 KiB, refill = 32 KiB), 8 KiB stays inside the
  // per-CPU cache while bounding cached credit to O(cores) rather than
  // O(allocators).
  std::vector<MemoryOwner> owners;
  owners.reserve(1000);
  for (int i = 0; i < 1000; ++i) {
    owners.push_back(quota->CreateMemoryOwner());
    auto res = owners.back().MakeReservation(MemoryRequest(8 * 1024));
  }

  EXPECT_GT(quota->TestOnlyPerCpuCachedBytes(), 0u);
  EXPECT_LE(quota->TestOnlyPerCpuCachedBytes(), kQuotaSize / 16);
  EXPECT_LT(owners.front().GetPressureInfo().instantaneous_pressure, 0.10);
}

TEST(MemoryQuotaTest, PerCpuCacheFlushesOnOvercommitBeforeReclaiming) {
  ScopedExperiment exp("resource_quota_per_cpu_cache");
  ExecCtx exec_ctx;

  // 16 MiB quota -> shard cap >= 16 KiB (refill >= 8 KiB) for any core count
  // up to 64 shards.
  constexpr size_t kQuotaSize = 16 * 1024 * 1024;
  auto quota = MakeMemoryQuota(
      MakeRefCounted<channelz::ResourceQuotaNode>("per_cpu_flush"));
  quota->SetSize(kQuotaSize);

  auto owner_a = quota->CreateMemoryOwner();
  auto owner_b = quota->CreateMemoryOwner();
  bool reclaimer_called = false;
  owner_b.PostReclaimer(
      ReclamationPass::kBenign,
      [&reclaimer_called](std::optional<ReclamationSweep> sweep) {
        if (!sweep.has_value()) return;
        reclaimer_called = true;
      });

  // Prime the current CPU's shard with cached free credit.
  {
    auto tmp = owner_a.MakeReservation(MemoryRequest(8 * 1024));
  }
  const size_t cached = quota->TestOnlyPerCpuCachedBytes();
  ASSERT_GE(cached, 8 * 1024u);

  // Reserve (16 MiB - 4 KiB) via >512 KiB allocations (bypassing shard cache on
  // all core counts without calling GetPressureInfo()). Central free_bytes_
  // goes <= -4 KiB while actual live usage is < 100%; overcommit must flush the
  // shard and skip kBenign.
  std::vector<MemoryAllocator::Reservation> live;
  for (int i = 0; i < 15; ++i) {
    live.push_back(owner_b.MakeReservation(MemoryRequest(1024 * 1024)));
  }
  live.push_back(owner_b.MakeReservation(MemoryRequest(1020 * 1024)));
  exec_ctx.Flush();

  EXPECT_FALSE(reclaimer_called);
  EXPECT_LT(owner_b.GetPressureInfo().instantaneous_pressure, 1.0);
}

TEST(MemoryQuotaTest, PerCpuCacheMultiThreadedCrossThreadSliceTransfer) {
  ScopedExperiment exp("resource_quota_per_cpu_cache");

  constexpr size_t kLargeQuota = 64 * 1024 * 1024;
  constexpr size_t kSmallQuota = 4 * 1024 * 1024;
  auto quota = MakeMemoryQuota(
      MakeRefCounted<channelz::ResourceQuotaNode>("per_cpu_mt"));
  quota->SetSize(kLargeQuota);

  // Run producers, cross-thread consumers, and a concurrent SetSize() resizer
  // crossing above and below kMinPerCpuQuotaBytes (8 MiB), ending at
  // kSmallQuota with no post-join flush so shard stranding cannot be masked.
  constexpr int kProducers = 4;
  constexpr int kConsumers = 4;
  constexpr int kItersPerProducer = 250;
  Mutex queue_mu;
  std::vector<grpc_slice> queue;
  std::atomic<int> producers_done{0};

  std::vector<std::thread> producers;
  producers.reserve(kProducers);
  for (int t = 0; t < kProducers; ++t) {
    producers.emplace_back([&]() {
      ExecCtx exec_ctx;
      auto owner = quota->CreateMemoryOwner();
      for (int i = 0; i < kItersPerProducer; ++i) {
        const size_t sz = (i % 10 == 0) ? (512 * 1024) : 8192;
        grpc_slice s = owner.MakeSlice(MemoryRequest(sz));
        MutexLock lock(queue_mu);
        queue.push_back(s);
      }
      producers_done.fetch_add(1, std::memory_order_release);
    });
  }

  std::vector<std::thread> consumers;
  consumers.reserve(kConsumers);
  for (int t = 0; t < kConsumers; ++t) {
    consumers.emplace_back([&]() {
      ExecCtx exec_ctx;
      while (true) {
        grpc_slice s;
        bool has_slice = false;
        {
          MutexLock lock(queue_mu);
          if (!queue.empty()) {
            s = queue.back();
            queue.pop_back();
            has_slice = true;
          }
        }
        if (has_slice) {
          grpc_slice_unref(s);
        } else if (producers_done.load(std::memory_order_acquire) ==
                   kProducers) {
          break;
        } else {
          std::this_thread::yield();
        }
      }
    });
  }

  std::thread resizer([&]() {
    ExecCtx exec_ctx;
    for (int i = 0; i < 64; ++i) {
      quota->SetSize(kLargeQuota);
      std::this_thread::yield();
      quota->SetSize(kSmallQuota);
    }
  });

  for (auto& th : producers) th.join();
  for (auto& th : consumers) th.join();
  resizer.join();

  ExecCtx exec_ctx;
  EXPECT_EQ(quota->TestOnlyPerCpuCachedBytes(), 0u);
  EXPECT_EQ(quota->TestOnlyFreeBytes(), static_cast<intptr_t>(kSmallQuota));
}

TEST(MemoryQuotaTest, PerCpuCacheSpeculativeRefillDoesNotTriggerOvercommit) {
  ScopedExperiment exp("resource_quota_per_cpu_cache");
  ExecCtx exec_ctx;

  constexpr size_t kQuotaSize = 256 * 1024 * 1024;
  auto quota = MakeMemoryQuota(
      MakeRefCounted<channelz::ResourceQuotaNode>("per_cpu_no_spurious_oom"));
  quota->SetSize(kQuotaSize);
  auto owner = quota->CreateMemoryOwner();

  // Flush the shard primed by CreateMemoryOwner() so all shards start at 0 and
  // the 4 KiB reservation below must miss the shard and hit the refill guard.
  quota->SetSize(kQuotaSize - 1);
  quota->SetSize(kQuotaSize);
  ASSERT_EQ(quota->TestOnlyPerCpuCachedBytes(), 0u);

  bool reclaimer_called = false;
  owner.PostReclaimer(
      ReclamationPass::kBenign,
      [&reclaimer_called](std::optional<ReclamationSweep> sweep) {
        if (!sweep.has_value()) return;
        reclaimer_called = true;
      });

  // Leave only 16 KiB free (less than shard refill >= 128 KiB). A 4 KiB
  // reservation misses the empty shard and must take directly without
  // speculative refill pushing free_bytes_ <= 0.
  auto held = owner.MakeReservation(MemoryRequest(kQuotaSize - 16 * 1024));
  ASSERT_GT(quota->TestOnlyFreeBytes(), 0);
  auto small = owner.MakeReservation(MemoryRequest(4 * 1024));
  EXPECT_GT(quota->TestOnlyFreeBytes(), 0);
  EXPECT_EQ(quota->TestOnlyPerCpuCachedBytes(), 0u);
  exec_ctx.Flush();
  EXPECT_FALSE(reclaimer_called);
}

TEST(MemoryQuotaTest, PerCpuCachePressureFlushAndBoundarySizes) {
  ScopedExperiment exp("resource_quota_per_cpu_cache");
  ExecCtx exec_ctx;

  constexpr size_t kQuotaSize = 64 * 1024 * 1024;
  auto quota = MakeMemoryQuota(
      MakeRefCounted<channelz::ResourceQuotaNode>("per_cpu_pressure_boundary"));
  quota->SetSize(kQuotaSize);
  auto owner = quota->CreateMemoryOwner();

  // Prime the current CPU shard with cached bytes.
  {
    auto warm = owner.MakeReservation(MemoryRequest(16 * 1024));
  }
  const size_t cached = quota->TestOnlyPerCpuCachedBytes();
  ASSERT_GT(cached, 0u);

  // Reserve just below 90% live so (live + cached) >= 90% while live < 90%.
  // GetPressureInfo() must flush shards and report instantaneous_pressure <
  // 0.90 instead of false high pressure.
  const size_t live_target =
      static_cast<size_t>(kQuotaSize * 0.90) - cached / 2;
  {
    auto held = owner.MakeReservation(
        MemoryRequest(live_target - sizeof(GrpcMemoryAllocatorImpl)));
    ASSERT_LE(quota->TestOnlyFreeBytes(),
              static_cast<intptr_t>(kQuotaSize / 10));
    auto pressure = owner.GetPressureInfo();
    EXPECT_EQ(quota->TestOnlyPerCpuCachedBytes(), 0u);
    EXPECT_LT(pressure.instantaneous_pressure, 0.90);
  }

  // Below kMinPerCpuQuotaBytes (8 MiB), shards flush and accounting is direct.
  quota->SetSize(4 * 1024 * 1024);
  EXPECT_EQ(quota->TestOnlyPerCpuCachedBytes(), 0u);
  const intptr_t free_before = quota->TestOnlyFreeBytes();
  {
    auto small = owner.MakeReservation(MemoryRequest(4 * 1024));
    EXPECT_EQ(quota->TestOnlyPerCpuCachedBytes(), 0u);
    EXPECT_EQ(quota->TestOnlyFreeBytes(), free_before - 4 * 1024);
  }
  EXPECT_EQ(quota->TestOnlyPerCpuCachedBytes(), 0u);
  EXPECT_EQ(quota->TestOnlyFreeBytes(), free_before);

  // SetSize(0) with cached bytes flushes cleanly and reports pressure == 1.0.
  quota->SetSize(16 * 1024 * 1024);
  {
    auto warm = owner.MakeReservation(MemoryRequest(8 * 1024));
  }
  ASSERT_GT(quota->TestOnlyPerCpuCachedBytes(), 0u);
  quota->SetSize(0);
  EXPECT_EQ(quota->TestOnlyPerCpuCachedBytes(), 0u);
  EXPECT_DOUBLE_EQ(owner.GetPressureInfo().instantaneous_pressure, 1.0);
}

}  // namespace testing

namespace memory_quota_detail {
namespace testing {

//
// PressureControllerTest
//

TEST(PressureControllerTest, Init) {
  PressureController c{100, 3};
  EXPECT_EQ(c.Update(-1.0), 0.0);
  EXPECT_EQ(c.Update(1.0), 1.0);
}

TEST(PressureControllerTest, LowDecays) {
  PressureController c{100, 3};
  EXPECT_EQ(c.Update(1.0), 1.0);
  double last = 1.0;
  while (last > 1e-30) {
    double x = c.Update(-1.0);
    EXPECT_LE(x, last);
    last = x;
  }
}

//
// PressureTrackerTest
//

TEST(PressureTrackerTest, NoOp) { PressureTracker(); }

TEST(PressureTrackerTest, Decays) {
  PressureTracker tracker;
  int cur_ms = 0;
  auto step_time = [&] {
    ++cur_ms;
    return Timestamp::ProcessEpoch() + Duration::Seconds(1) +
           Duration::Milliseconds(cur_ms);
  };
  // At start pressure is zero and we should be reading zero back.
  {
    ExecCtx exec_ctx;
    exec_ctx.TestOnlySetNow(step_time());
    EXPECT_EQ(tracker.AddSampleAndGetControlValue(0.0), 0.0);
  }
  // If memory pressure goes to 100% or higher, we should *immediately* snap to
  // reporting 100%.
  {
    ExecCtx exec_ctx;
    exec_ctx.TestOnlySetNow(step_time());
    EXPECT_EQ(tracker.AddSampleAndGetControlValue(1.0), 1.0);
  }
  // Once memory pressure reduces, we should *eventually* get back to reporting
  // close to zero, and monotonically decrease.
  const int got_full = cur_ms;
  double last_reported = 1.0;
  while (true) {
    ExecCtx exec_ctx;
    exec_ctx.TestOnlySetNow(step_time());
    double new_reported = tracker.AddSampleAndGetControlValue(0.0);
    EXPECT_LE(new_reported, last_reported);
    last_reported = new_reported;
    if (new_reported < 0.1) break;
  }
  // Verify the above happened in a somewhat reasonable time.
  ASSERT_LE(cur_ms, got_full + 1000000);
}

TEST(PressureTrackerTest, ManyThreads) {
  PressureTracker tracker;
  std::vector<std::thread> threads;
  std::atomic<bool> shutdown{false};
  threads.reserve(10);
  for (int i = 0; i < 10; i++) {
    threads.emplace_back([&tracker, &shutdown] {
      std::random_device rng;
      std::uniform_real_distribution<double> dist(0.0, 1.0);
      while (!shutdown.load(std::memory_order_relaxed)) {
        ExecCtx exec_ctx;
        tracker.AddSampleAndGetControlValue(dist(rng));
      }
    });
  }
  std::this_thread::sleep_for(std::chrono::seconds(5));
  shutdown.store(true, std::memory_order_relaxed);
  for (auto& thread : threads) {
    thread.join();
  }
}

TEST(PressureTrackerTest, PressureThreshold) {
  const double kSamplePressure = 0.90;
  const double kHighTargetPressure = 0.95;
  const double kLowTargetPressure = 0.85;

  {
    ConfigVars::Reset();
    ConfigVars::Overrides overrides;
    overrides.experimental_target_memory_pressure = kHighTargetPressure;
    overrides.experimental_memory_pressure_threshold = kHighTargetPressure;
    ConfigVars::SetOverrides(overrides);

    PressureTracker tracker;
    // The added sample is lesser than the target pressure, so we should not
    // see any pressure.
    EXPECT_EQ(tracker.AddSampleAndGetControlValue(kSamplePressure), 0.0);
  }

  {
    ConfigVars::Reset();
    ConfigVars::Overrides overrides;
    overrides.experimental_target_memory_pressure = kLowTargetPressure;
    overrides.experimental_memory_pressure_threshold = kLowTargetPressure;
    ConfigVars::SetOverrides(overrides);

    PressureTracker tracker;
    // The added sample is lesser than the target pressure, so we should not
    // see any pressure.
    EXPECT_EQ(tracker.AddSampleAndGetControlValue(kSamplePressure), 1.0);
  }
}

TEST(PressureTrackerTest, TargetPressure) {
  const double kTargetPressure = 0.8;
  const double kThresholdPressure = 0.9;
  // Sample pressure is greater than the target pressure, but less than the
  // threshold pressure.
  const double kSamplePressure = 0.85;

  ConfigVars::Reset();
  ConfigVars::Overrides overrides;
  overrides.experimental_target_memory_pressure = kTargetPressure;
  overrides.experimental_memory_pressure_threshold = kThresholdPressure;
  ConfigVars::SetOverrides(overrides);

  PressureTracker tracker;
  // First sample doesn't trigger the periodic update, since the sample is
  // lesser than the threshold pressure.
  EXPECT_EQ(tracker.AddSampleAndGetControlValue(kSamplePressure), 0.0);

  // Sleep for 1 second to trigger the periodic update in the next sample.
  absl::SleepFor(absl::Seconds(1));

  // Second sample triggers the periodic update. Retuned control value is
  // expected to be 100%, since its the first time the tracker is seeing a
  // sample greater than the target pressure.
  EXPECT_EQ(tracker.AddSampleAndGetControlValue(kSamplePressure), 1.0);
}

}  // namespace testing
}  // namespace memory_quota_detail

}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment give_me_a_name(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  gpr_log_verbosity_init();
  return RUN_ALL_TESTS();
}

// Copyright 2024 gRPC authors.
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

#ifndef GRPC_SRC_CORE_CALL_CALL_ARENA_ALLOCATOR_H
#define GRPC_SRC_CORE_CALL_CALL_ARENA_ALLOCATOR_H

#include <grpc/support/port_platform.h>
#include <stddef.h>

#include <algorithm>
#include <atomic>
#include <cstddef>

#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/memory_quota.h"
#include "src/core/util/ref_counted.h"

namespace grpc_core {

class CallSizeEstimator final {
 public:
  // Upper bound on the tracked estimate. The estimate sizes the first block of
  // every new call arena, so it stays bounded regardless of how large any
  // earlier call grew. Calls that need more memory than this are unaffected
  // functionally: their arena grows on demand.
  static constexpr size_t kMaxCallSizeEstimate = 256 * 1024;

  explicit CallSizeEstimator(size_t initial_estimate)
      : call_size_estimate_(std::min(initial_estimate, kMaxCallSizeEstimate)) {}

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION size_t CallSizeEstimate() {
    // We round up our current estimate to the NEXT value of kRoundUpSize.
    // This ensures:
    //  1. a consistent size allocation when our estimate is drifting slowly
    //     (which is common) - which tends to help most allocators reuse memory
    //  2. a small amount of allowed growth over the estimate without hitting
    //     the arena size doubling case, reducing overall memory usage
    static constexpr size_t kRoundUpSize = 256;
    return (call_size_estimate_.load(std::memory_order_relaxed) +
            2 * kRoundUpSize) &
           ~(kRoundUpSize - 1);
  }

  GPR_ATTRIBUTE_ALWAYS_INLINE_FUNCTION void UpdateCallSizeEstimate(
      size_t size) {
    size = std::min(size, kMaxCallSizeEstimate);
    size_t cur = call_size_estimate_.load(std::memory_order_relaxed);
    if (cur < size) {
      // size grew: update estimate
      call_size_estimate_.compare_exchange_weak(
          cur, size, std::memory_order_relaxed, std::memory_order_relaxed);
      // if we lose: never mind, something else will likely update soon enough
    } else if (cur == size) {
      // no change: holding pattern
    } else if (cur > 0) {
      // size shrank: decrease estimate
      call_size_estimate_.compare_exchange_weak(
          cur, std::min(cur - 1, (255 * cur + size) / 256),
          std::memory_order_relaxed, std::memory_order_relaxed);
      // if we lose: never mind, something else will likely update soon enough
    }
  }

 private:
  std::atomic<size_t> call_size_estimate_;
};

class CallArenaAllocator final : public ArenaFactory {
 public:
  CallArenaAllocator(MemoryAllocator allocator, size_t initial_size)
      : ArenaFactory(std::move(allocator)),
        call_size_estimator_(initial_size),
        pooled_size_(0) {}

  RefCountedPtr<Arena> MakeArena() override {
    const size_t size =
        Arena::RoundedInitialSize(call_size_estimator_.CallSizeEstimate());
    if (pooled_size_.load(std::memory_order_relaxed) == size) {
      void* block = pool_.TryPop();
      if (block != nullptr) {
        return Arena::CreateAt(block, size, Ref());
      }
    }
    return Arena::Create(size, Ref());
  }

  void FinalizeArena(Arena* arena, size_t initial_zone_size,
                     size_t total_used) override;

  size_t CallSizeEstimate() { return call_size_estimator_.CallSizeEstimate(); }

 private:
  CallSizeEstimator call_size_estimator_;
  ArenaBlockPool pool_;
  std::atomic<size_t> pooled_size_;
};

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_CALL_CALL_ARENA_ALLOCATOR_H

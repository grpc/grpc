// Copyright 2022 gRPC authors.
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

#ifndef GRPC_SRC_CORE_UTIL_PER_CPU_H
#define GRPC_SRC_CORE_UTIL_PER_CPU_H

#include <grpc/support/cpu.h>
#include <grpc/support/port_platform.h>
#include <stdint.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <limits>
#include <memory>

#include "absl/numeric/bits.h"

// Sharded collections of objects
// This used to be per-cpu, now it's much less so - but still a way to limit
// contention.

namespace grpc_core {

class PerCpuOptions {
 public:
  // Set the number of cpus that colocate on the same shard
  PerCpuOptions SetCpusPerShard(size_t cpus_per_shard) {
    cpus_per_shard_ = std::max<size_t>(1, cpus_per_shard);
    return *this;
  }

  // Set the maximum number of allowable shards
  PerCpuOptions SetMaxShards(size_t max_shards) {
    max_shards_ = std::max<size_t>(1, max_shards);
    return *this;
  }

  size_t cpus_per_shard() const { return cpus_per_shard_; }
  size_t max_shards() const { return max_shards_; }

  size_t Shards();
  size_t ShardsForCpuCount(size_t cpu_count);

 private:
  size_t cpus_per_shard_ = 1;
  size_t max_shards_ = std::numeric_limits<size_t>::max();
};

#ifdef GPR_CPU_CUSTOM
class PerCpuShardingHelper {
 public:
  size_t GetShardingBits() { return gpr_cpu_current_cpu(); }
};
#else
class PerCpuShardingHelper {
 public:
  size_t GetShardingBits() {
    // We periodically refresh the last seen cpu to try to ensure that we spread
    // load evenly over all shards of a per-cpu data structure, even in the
    // event of shifting thread distributions, load patterns.
    // Ideally we'd just call gpr_cpu_current_cpu() every call of this function
    // to get perfect distribution, but that function is currently quite slow on
    // some platforms and so we need to cache it somewhat.
    if (GPR_UNLIKELY(state_.uses_until_refresh == 0)) state_ = State();
    --state_.uses_until_refresh;
    return state_.last_seen_cpu;
  }

 private:
  struct State {
    uint16_t last_seen_cpu = gpr_cpu_current_cpu();
    uint16_t uses_until_refresh = 65535;
  };
  static thread_local State state_;
};
#endif  // GPR_CPU_CUSTOM

template <typename T>
class PerCpu {
 public:
  // Iterates over the shards that have been allocated so far.
  template <typename U>
  class Iterator {
   public:
    Iterator(const std::atomic<T*>* slot, const std::atomic<T*>* end)
        : slot_(slot), end_(end) {
      SkipUnallocated();
    }
    U& operator*() const { return *slot_->load(std::memory_order_acquire); }
    Iterator& operator++() {
      ++slot_;
      SkipUnallocated();
      return *this;
    }
    bool operator!=(const Iterator& other) const {
      return slot_ != other.slot_;
    }

   private:
    void SkipUnallocated() {
      while (slot_ != end_ &&
             slot_->load(std::memory_order_acquire) == nullptr) {
        ++slot_;
      }
    }

    const std::atomic<T*>* slot_;
    const std::atomic<T*>* end_;
  };

  // Options are not defaulted to try and force consideration of what the
  // options specify.
  // Shard and group sizes are rounded down to powers of two so that indexing
  // is a shift and a mask.
  explicit PerCpu(PerCpuOptions options)
      : shards_(absl::bit_floor(options.Shards())),
        shift_(absl::bit_width(options.cpus_per_shard()) - 1) {}

  ~PerCpu() {
    for (T& shard : *this) delete &shard;
  }

  T& this_cpu() {
    const size_t cpu = sharding_helper_.GetShardingBits();
    std::atomic<T*>& slot = data_[(cpu >> shift_) & (shards_ - 1)];
    T* shard = slot.load(std::memory_order_acquire);
    if (GPR_UNLIKELY(shard == nullptr)) shard = Allocate(slot);
    return *shard;
  }

  Iterator<T> begin() { return {data_.get(), data_.get() + shards_}; }
  Iterator<T> end() { return {data_.get() + shards_, data_.get() + shards_}; }
  Iterator<const T> begin() const {
    return {data_.get(), data_.get() + shards_};
  }
  Iterator<const T> end() const {
    return {data_.get() + shards_, data_.get() + shards_};
  }

 private:
  // Out of line to keep T's constructor off the this_cpu() fast path.
  GPR_ATTRIBUTE_NOINLINE T* Allocate(std::atomic<T*>& slot) {
    T* shard = new T();
    T* existing = nullptr;
    if (slot.compare_exchange_strong(existing, shard,
                                     std::memory_order_acq_rel)) {
      return shard;
    }
    delete shard;
    return existing;
  }

  PerCpuShardingHelper sharding_helper_;
  const uint32_t shards_;
  const uint32_t shift_;
  std::unique_ptr<std::atomic<T*>[]> data_{new std::atomic<T*>[shards_]()};
};

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_UTIL_PER_CPU_H

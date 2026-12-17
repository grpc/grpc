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

#ifndef GRPC_SRC_CORE_LIB_TRANSPORT_CALL_FINAL_INFO_H
#define GRPC_SRC_CORE_LIB_TRANSPORT_CALL_FINAL_INFO_H

#include <grpc/status.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/time.h>

#include <cstdint>
#include <string>

#include "src/core/util/sync.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"

struct grpc_transport_one_way_stats {
  uint64_t framing_bytes = 0;
  uint64_t data_bytes = 0;
  uint64_t header_bytes = 0;
};

struct grpc_transport_stream_stats {
  grpc_transport_one_way_stats incoming;
  grpc_transport_one_way_stats outgoing;
  gpr_timespec latency = gpr_inf_future(GPR_TIMESPAN);
};

void grpc_transport_move_one_way_stats(grpc_transport_one_way_stats* from,
                                       grpc_transport_one_way_stats* to);

void grpc_transport_move_stats(grpc_transport_stream_stats* from,
                               grpc_transport_stream_stats* to);

struct grpc_call_stats {
  grpc_transport_stream_stats transport_stream_stats;
  gpr_timespec latency;  // From call creating to enqueuing of received status
};
/// Information about the call upon completion.
struct grpc_call_final_info {
  grpc_call_stats stats;
  grpc_status_code final_status = GRPC_STATUS_OK;
  const char* error_string = nullptr;
};

namespace grpc_core {

template <typename T>
struct ArenaContextType;

// Thread-safe Arena context wrapper around grpc_call_final_info for
// accumulating per-call transport stream stats across transport and call
// parties.
class SynchronizedCallFinalInfo {
 public:
  SynchronizedCallFinalInfo() = default;
  ~SynchronizedCallFinalInfo() = default;

  SynchronizedCallFinalInfo(const SynchronizedCallFinalInfo&) = delete;
  SynchronizedCallFinalInfo& operator=(const SynchronizedCallFinalInfo&) =
      delete;
  SynchronizedCallFinalInfo(SynchronizedCallFinalInfo&&) = delete;
  SynchronizedCallFinalInfo& operator=(SynchronizedCallFinalInfo&&) = delete;

  // Thread-safe. Accumulates incoming stream byte counters.
  void AddIncomingBytes(const grpc_transport_one_way_stats& stats);

  // Thread-safe. Accumulates outgoing stream byte counters.
  void AddOutgoingBytes(const grpc_transport_one_way_stats& stats);

  // Thread-safe. Records transport stream latency, overwriting any prior value.
  void SetTransportLatency(gpr_timespec latency);

  // Thread-safe. Records the final call status, error message (for non-OK
  // statuses), and call latency. The stored error string remains valid as long
  // as this object is not mutated again (e.g., during OnFinalize after
  // CallSpine::OnPartyOver()).
  void SetFinalStatus(grpc_status_code status, absl::string_view error_message);

  // Thread-safe. Returns a point-in-time value copy so callers can invoke
  // finalizers without holding the internal mutex.
  grpc_call_final_info Snapshot() const;

 private:
  const gpr_timespec creation_time_ = gpr_now(GPR_CLOCK_MONOTONIC);
  mutable Mutex mu_;
  grpc_call_final_info info_ ABSL_GUARDED_BY(mu_){};
  std::string error_string_ ABSL_GUARDED_BY(mu_);
};

template <>
struct ArenaContextType<SynchronizedCallFinalInfo> {
  static void Destroy(SynchronizedCallFinalInfo* const ptr) {
    ptr->~SynchronizedCallFinalInfo();
  }
};

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_LIB_TRANSPORT_CALL_FINAL_INFO_H

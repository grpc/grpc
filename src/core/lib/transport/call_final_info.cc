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

#include "src/core/lib/transport/call_final_info.h"

#include <grpc/status.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/time.h>

#include <utility>

#include "src/core/util/grpc_check.h"
#include "absl/strings/string_view.h"

static void move64bits(uint64_t* from, uint64_t* to) {
  *to += *from;
  *from = 0;
}

void grpc_transport_move_one_way_stats(grpc_transport_one_way_stats* from,
                                       grpc_transport_one_way_stats* to) {
  move64bits(&from->framing_bytes, &to->framing_bytes);
  move64bits(&from->data_bytes, &to->data_bytes);
  move64bits(&from->header_bytes, &to->header_bytes);
}

void grpc_transport_move_stats(grpc_transport_stream_stats* from,
                               grpc_transport_stream_stats* to) {
  grpc_transport_move_one_way_stats(&from->incoming, &to->incoming);
  grpc_transport_move_one_way_stats(&from->outgoing, &to->outgoing);
  to->latency = std::exchange(from->latency, gpr_inf_future(GPR_TIMESPAN));
}

namespace grpc_core {

namespace {

bool HasNonZeroBytes(const grpc_transport_one_way_stats& stats) {
  return stats.framing_bytes != 0u || stats.data_bytes != 0u ||
         stats.header_bytes != 0u;
}

}  // namespace

void SynchronizedCallFinalInfo::AddIncomingBytes(
    const grpc_transport_one_way_stats& stats) {
  if (!HasNonZeroBytes(stats)) return;
  MutexLock lock(mu_);
  info_.stats.transport_stream_stats.incoming.framing_bytes +=
      stats.framing_bytes;
  info_.stats.transport_stream_stats.incoming.data_bytes += stats.data_bytes;
  info_.stats.transport_stream_stats.incoming.header_bytes +=
      stats.header_bytes;
}

void SynchronizedCallFinalInfo::AddOutgoingBytes(
    const grpc_transport_one_way_stats& stats) {
  if (!HasNonZeroBytes(stats)) return;
  MutexLock lock(mu_);
  info_.stats.transport_stream_stats.outgoing.framing_bytes +=
      stats.framing_bytes;
  info_.stats.transport_stream_stats.outgoing.data_bytes += stats.data_bytes;
  info_.stats.transport_stream_stats.outgoing.header_bytes +=
      stats.header_bytes;
}

void SynchronizedCallFinalInfo::SetTransportLatency(
    const gpr_timespec latency) {
  MutexLock lock(mu_);
  info_.stats.transport_stream_stats.latency = latency;
}

void SynchronizedCallFinalInfo::SetFinalStatus(
    const grpc_status_code status, const absl::string_view error_message) {
  MutexLock lock(mu_);
  GRPC_DCHECK(!final_status_set_);
  GRPC_DCHECK_EQ(info_.error_string, nullptr);
  final_status_set_ = true;
  info_.final_status = status;
  if (status != GRPC_STATUS_OK && !error_message.empty()) {
    error_string_.assign(error_message.data(), error_message.size());
    info_.error_string = error_string_.c_str();
  }
  info_.stats.latency =
      gpr_time_sub(gpr_now(GPR_CLOCK_MONOTONIC), creation_time_);
}

grpc_call_final_info SynchronizedCallFinalInfo::Snapshot() const {
  MutexLock lock(mu_);
  return info_;
}

}  // namespace grpc_core

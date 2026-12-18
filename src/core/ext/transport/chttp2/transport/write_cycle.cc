//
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
//

#include "src/core/ext/transport/chttp2/transport/write_cycle.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/support/port_platform.h>

#include <climits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/lib/transport/promise_endpoint.h"
#include "src/core/telemetry/tcp_tracer.h"
#include "absl/container/inlined_vector.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace http2 {

// WriteQuota

std::string WriteQuota::DebugString() const {
  return absl::StrCat("WriteQuota{target=", target_write_size_,
                      ", consumed=", bytes_consumed_, "}");
}

// WriteBufferTracker
std::string WriteBufferTracker::DebugString() const {
  return absl::StrCat(
      "WriteBufferTracker{regular_frames_count=", regular_frames_.size(),
      ", urgent_frames_count=", urgent_frames_.size(),
      ", is_first_write=", is_first_write_, "}");
}

// WriteCycle

absl::InlinedVector<Http2Frame, WriteBufferTracker::kInlinedRegularFramesSize>&
WriteCycle::TestOnlyRegularFrames() {
  return write_buffer_tracker_.TestOnlyRegularFrames();
}

absl::InlinedVector<Http2Frame, WriteBufferTracker::kInlinedUrgentFramesSize>&
WriteCycle::TestOnlyUrgentFrames() {
  return write_buffer_tracker_.TestOnlyUrgentFrames();
}

std::string WriteCycle::DebugString() const {
  return absl::StrCat("WriteCycle{quota=", write_quota_.DebugString(),
                      ", tracker=", write_buffer_tracker_.DebugString(), "}");
}

// TransportWriteContext

std::string TransportWriteContext::DebugString() const {
  return absl::StrCat("TransportWriteContext{is_first_write=", is_first_write_,
                      "} ",
                      write_cycle_ ? write_cycle_->DebugString() : "null");
}

PromiseEndpoint::WriteArgs TransportWriteContext::GetWriteArgs(
    const Http2Settings& peer_settings) {
  PromiseEndpoint::WriteArgs args;
  int max_frame_size = peer_settings.preferred_receive_crypto_message_size();
  if (max_frame_size == 0) {
    max_frame_size = INT_MAX;
  }
  args.set_max_frame_size(max_frame_size);
  return args;
}

PromiseEndpoint::WriteArgs TransportWriteContext::GetWriteArgs(
    const Http2Settings& peer_settings,
    grpc_event_engine::experimental::EventEngine::Endpoint* const endpoint,
    std::vector<TcpCallTracerWithOffset> tcp_call_tracers) {
  using Endpoint = grpc_event_engine::experimental::EventEngine::Endpoint;
  using WriteEvent = Endpoint::WriteEvent;
  using WriteMetric = Endpoint::WriteMetric;

  PromiseEndpoint::WriteArgs args = GetWriteArgs(peer_settings);
  if (GPR_LIKELY(tcp_call_tracers.empty() || endpoint == nullptr)) {
    return args;
  }
  std::shared_ptr<Endpoint::TelemetryInfo> telemetry_info =
      endpoint->GetTelemetryInfo();
  if (telemetry_info == nullptr) {
    return args;
  }
  std::shared_ptr<Endpoint::MetricsSet> metrics_set =
      telemetry_info->GetFullMetricsSet();
  args.set_metrics_sink(Endpoint::WriteEventSink(
      std::move(metrics_set),
      {WriteEvent::kSendMsg, WriteEvent::kScheduled, WriteEvent::kSent,
       WriteEvent::kAcked, WriteEvent::kClosed},
      [tcp_call_tracers = std::move(tcp_call_tracers),
       telemetry_info = std::move(telemetry_info)](
          const WriteEvent event, const absl::Time timestamp,
          const std::vector<WriteMetric> metrics) {
        std::vector<TcpCallTracer::TcpEventMetric> tcp_metrics;
        tcp_metrics.reserve(metrics.size());
        for (const WriteMetric& metric : metrics) {
          const std::optional<absl::string_view> name =
              telemetry_info->GetMetricName(metric.key);
          if (name.has_value()) {
            tcp_metrics.push_back(
                TcpCallTracer::TcpEventMetric{name.value(), metric.value});
          }
        }
        for (const TcpCallTracerWithOffset& tracer : tcp_call_tracers) {
          tracer.tcp_call_tracer->RecordEvent(event, timestamp,
                                              tracer.byte_offset, tcp_metrics);
        }
      }));
  return args;
}

}  // namespace http2
}  // namespace grpc_core

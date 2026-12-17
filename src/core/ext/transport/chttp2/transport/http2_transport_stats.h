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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_HTTP2_TRANSPORT_STATS_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_HTTP2_TRANSPORT_STATS_H

#include <grpc/credentials.h>
#include <grpc/event_engine/event_engine.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/time.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "src/core/ext/transport/chttp2/transport/flow_control.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_stats_collector.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/extensions/tcp_trace.h"
#include "src/core/lib/event_engine/query_extensions.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/default_tcp_tracer.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/telemetry/stats_data.h"
#include "src/core/transport/auth_context.h"
#include "src/core/util/time.h"

namespace grpc_core {
namespace http2 {

// Encapsulates telemetry and metrics collection for HTTP/2 transports.
// Shared between Http2ClientTransport and Http2ServerTransport.
class Http2TransportStats {
 public:
  explicit Http2TransportStats(const ChannelArgs& channel_args)
      : stats_collector_(CreateHttp2StatsCollector(
            channel_args.GetObject<grpc_auth_context>())) {}
  ~Http2TransportStats() = default;

  // Http2TransportStats is non-copyable and non-movable.
  Http2TransportStats(const Http2TransportStats&) = delete;
  Http2TransportStats& operator=(const Http2TransportStats&) = delete;
  Http2TransportStats(Http2TransportStats&&) = delete;
  Http2TransportStats& operator=(Http2TransportStats&&) = delete;

  std::shared_ptr<Http2StatsCollector> GetStatsCollector() const {
    return stats_collector_;
  }

  // Records the payload size (in bytes) of an incoming DATA frame.
  void RecordReadDataFrameSize(const uint32_t data_frame_size) {
    stats_collector_->IncrementHttp2ReadDataFrameSize(data_frame_size);
  }

  // Records the payload size (in bytes) of an outgoing gRPC message.
  // This function is thread-safe.
  void RecordSendMessageSize(const uint64_t send_message_size) {
    stats_collector_->IncrementHttp2SendMessageSize(send_message_size);
  }

  // Increments the count of transport write cycles initiated and records the
  // target byte size available for writing in a transport write cycle.
  void BeginWrite(const size_t write_target_size) {
    stats_collector_->IncrementHttp2WritesBegun();
    stats_collector_->IncrementHttp2WriteTargetSize(write_target_size);
  }

  // Records the payload size (in bytes) of an outgoing DATA frame.
  void RecordWriteDataFrameSize(const size_t data_frame_size) {
    stats_collector_->IncrementHttp2WriteDataFrameSize(data_frame_size);
  }

  // Increments the count of non-ACK SETTINGS frames sent.
  void RecordSettingsWrites() {
    stats_collector_->IncrementHttp2SettingsWrites();
  }

  // Increments the count of non-ACK PING frames sent.
  void RecordPingsSent() { stats_collector_->IncrementHttp2PingsSent(); }

  // Records the window size increment from an incoming transport-level
  // WINDOW_UPDATE frame, and records the elapsed time (in ms) since the
  // previous transport-level WINDOW_UPDATE if one was previously received.
  void RecordTransportWindowUpdate(const uint32_t increment) {
    const Timestamp now = Timestamp::Now();
    if (last_transport_window_update_time_ != Timestamp::InfPast()) {
      stats_collector_->IncrementHttp2TransportWindowUpdatePeriod(
          (now - last_transport_window_update_time_).millis());
    }
    last_transport_window_update_time_ = now;
    stats_collector_->IncrementHttp2TransportRemoteWindowUpdate(increment);
  }

  // Records the window size increment from an incoming stream-level
  // WINDOW_UPDATE frame, and records the elapsed time (in ms) since the
  // previous WINDOW_UPDATE on that stream if one was previously received.
  // Returns the timestamp of the current update.
  Timestamp RecordStreamWindowUpdate(const uint32_t increment,
                                     const Timestamp last_window_update_time) {
    const Timestamp now = Timestamp::Now();
    if (last_window_update_time != Timestamp::InfPast()) {
      stats_collector_->IncrementHttp2StreamWindowUpdatePeriod(
          (now - last_window_update_time).millis());
    }
    stats_collector_->IncrementHttp2StreamRemoteWindowUpdate(increment);
    return now;
  }

  // Records a transport stall, where a write is attempted but blocked due to
  // lack of transport-level flow control tokens.
  void RecordTransportStalls() {
    stats_collector_->IncrementHttp2TransportStalls();
  }

  // Records a stream stall, where a write is attempted but blocked due to
  // lack of stream-level flow control tokens.
  void RecordStreamStalls() { stats_collector_->IncrementHttp2StreamStalls(); }

  // Records a transport or stream stall based on the provided `stall_type`.
  void MaybeRecordStall(const chttp2::StallType stall_type) {
    switch (stall_type) {
      case chttp2::StallType::kTransportStalled:
        RecordTransportStalls();
        break;
      case chttp2::StallType::kStreamStalled:
        RecordStreamStalls();
        break;
      case chttp2::StallType::kNone:
        break;
    }
  }

  // Records an HttpAnnotation for a sampled RPC with transport and stream
  // flow-control stats, plus optional target_write_size (used for
  // kHeadWritten).
  static void MaybeRecordHttpAnnotation(
      CallTracer* const call_tracer, const HttpAnnotation::Type type,
      const chttp2::TransportFlowControl& transport_flow_control,
      const chttp2::StreamFlowControl& stream_flow_control,
      const std::optional<size_t> target_write_size = std::nullopt) {
    if (GPR_UNLIKELY(call_tracer != nullptr && call_tracer->IsSampled())) {
      HttpAnnotation annotation(type, gpr_now(GPR_CLOCK_REALTIME));
      annotation.Add(transport_flow_control.stats())
          .Add(stream_flow_control.stats());
      if (target_write_size.has_value()) {
        annotation.Add(HttpAnnotation::WriteStats{*target_write_size});
      }
      call_tracer->RecordAnnotation(annotation);
    }
  }

  // Enables TCP telemetry and attaches a DefaultTcpTracer on the endpoint when
  // GRPC_ARG_TCP_TRACING_ENABLED is set and both TcpTraceExtension and
  // StatsPluginGroup are available.
  static void MaybeEnableTcpTracing(
      grpc_event_engine::experimental::EventEngine::Endpoint* const endpoint,
      const ChannelArgs& channel_args) {
    if (endpoint == nullptr ||
        !channel_args.GetBool(GRPC_ARG_TCP_TRACING_ENABLED).value_or(false)) {
      return;
    }
    grpc_event_engine::experimental::TcpTraceExtension* const
        tcp_trace_extension = grpc_event_engine::experimental::QueryExtension<
            grpc_event_engine::experimental::TcpTraceExtension>(endpoint);
    if (tcp_trace_extension == nullptr) {
      return;
    }
    std::shared_ptr<GlobalStatsPluginRegistry::StatsPluginGroup>
        stats_plugin_group =
            channel_args
                .GetObjectRef<GlobalStatsPluginRegistry::StatsPluginGroup>();
    if (stats_plugin_group != nullptr) {
      tcp_trace_extension->EnableTcpTelemetry(
          stats_plugin_group->GetCollectionScope(),
          /*is_control_endpoint=*/false,
          /*trace_full_buffer=*/false);
      tcp_trace_extension->SetTcpTracer(
          std::make_shared<DefaultTcpTracer>(std::move(stats_plugin_group)));
    }
  }

 private:
  std::shared_ptr<Http2StatsCollector> stats_collector_;
  Timestamp last_transport_window_update_time_ = Timestamp::InfPast();
};

class WriteFrameStatsVisitor {
 public:
  explicit WriteFrameStatsVisitor(Http2TransportStats& http2_transport_stats)
      : http2_transport_stats_(http2_transport_stats) {}
  ~WriteFrameStatsVisitor() = default;

  WriteFrameStatsVisitor(const WriteFrameStatsVisitor&) = delete;
  WriteFrameStatsVisitor& operator=(const WriteFrameStatsVisitor&) = delete;
  WriteFrameStatsVisitor(WriteFrameStatsVisitor&&) = delete;
  WriteFrameStatsVisitor& operator=(WriteFrameStatsVisitor&&) = delete;

  void operator()(const Http2DataFrame& frame) const {
    http2_transport_stats_.RecordWriteDataFrameSize(frame.payload.Length());
  }
  void operator()(const Http2HeaderFrame&) const {}
  void operator()(const Http2ContinuationFrame&) const {}
  void operator()(const Http2RstStreamFrame&) const {}
  void operator()(const Http2SettingsFrame& frame) const {
    if (!frame.ack) {
      http2_transport_stats_.RecordSettingsWrites();
    }
  }
  void operator()(const Http2PingFrame& frame) const {
    if (!frame.ack) {
      http2_transport_stats_.RecordPingsSent();
    }
  }
  void operator()(const Http2GoawayFrame&) const {}
  void operator()(const Http2WindowUpdateFrame&) const {}
  void operator()(const Http2SecurityFrame&) const {}
  void operator()(const Http2UnknownFrame&) const {}
  void operator()(const Http2EmptyFrame&) const {}

 private:
  Http2TransportStats& http2_transport_stats_;
};

}  // namespace http2
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_HTTP2_TRANSPORT_STATS_H

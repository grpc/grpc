//
//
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
//
//

#include "src/core/ext/transport/chttp2/transport/http2_server_transport.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/status.h>
#include <grpc/support/port_platform.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "src/core/call/call_arena_allocator.h"
#include "src/core/call/call_destination.h"
#include "src/core/call/call_spine.h"
#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/channelz/channelz.h"
#include "src/core/ext/transport/chttp2/transport/flow_control.h"
#include "src/core/ext/transport/chttp2/transport/flow_control_manager.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/goaway.h"
#include "src/core/ext/transport/chttp2/transport/header_assembler.h"
#include "src/core/ext/transport/chttp2/transport/hpack_encoder.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_promises.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport.h"
#include "src/core/ext/transport/chttp2/transport/http2_ztrace_collector.h"
#include "src/core/ext/transport/chttp2/transport/keepalive.h"
#include "src/core/ext/transport/chttp2/transport/message_assembler.h"
#include "src/core/ext/transport/chttp2/transport/ping_promise.h"
#include "src/core/ext/transport/chttp2/transport/read_context.h"
#include "src/core/ext/transport/chttp2/transport/security_frame.h"
#include "src/core/ext/transport/chttp2/transport/stream.h"
#include "src/core/ext/transport/chttp2/transport/stream_data_queue.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/all_ok.h"
#include "src/core/lib/promise/context.h"
#include "src/core/lib/promise/for_each.h"
#include "src/core/lib/promise/if.h"
#include "src/core/lib/promise/loop.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/party.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/promise.h"
#include "src/core/lib/promise/race.h"
#include "src/core/lib/promise/seq.h"
#include "src/core/lib/promise/sleep.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/resource_quota/telemetry.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/transport/call_final_info.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/promise_endpoint.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/latent_see.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/sync.h"
#include "src/core/util/time.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace http2 {

using grpc_event_engine::experimental::EventEngine;
using StreamWritabilityUpdate =
    StreamDataQueue<ServerMetadataHandle>::StreamWritabilityUpdate;

// Experimental : This is just the initial skeleton of class
// and it is functions. The code will be written iteratively.
// Do not use or edit any of these functions unless you are
// familiar with the PH2 project (Moving chttp2 to promises.)
// TODO(tjagtap) : [PH2][P3] : Delete this comment after CHTTP2 deletion.

constexpr bool kIsClient = false;
constexpr size_t kInitialCallArenaSize = 1024;

//////////////////////////////////////////////////////////////////////////////
// Channelz and ZTrace

RefCountedPtr<channelz::SocketNode> Http2ServerTransport::GetSocketNode()
    const {
  const channelz::BaseNode* node = channelz::DataSource::channelz_node();
  if (node == nullptr) {
    return nullptr;
  }
  return const_cast<channelz::BaseNode*>(node)
      ->RefAsSubclass<channelz::SocketNode>();
}

RefCountedPtr<Party> Http2ServerTransport::GetTransportPartyIfNotShutdown() {
  MutexLock lock(transport_mutex_);
  if (GPR_UNLIKELY(shutdown_tracker_.IsShutdownInitiated(transport_mutex_))) {
    return nullptr;
  }
  GRPC_DCHECK(transport_party_ != nullptr);
  return transport_party_;
}

void Http2ServerTransport::AddData(channelz::DataSink sink) {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::AddData Begin";

  event_engine_->Run([self = RefAsSubclass<Http2ServerTransport>(),
                      sink = std::move(sink)]() mutable {
    RefCountedPtr<Party> party = self->GetTransportPartyIfNotShutdown();
    ExecCtx exec_ctx;
    if (GPR_UNLIKELY(party == nullptr)) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::AddData: Transport is closed.";
    } else {
      self->SpawnAddChannelzData(std::move(party), std::move(sink));
    }
    self.reset();  // Cleanup with exec_ctx in scope
  });
}

void Http2ServerTransport::SpawnAddChannelzData(RefCountedPtr<Party> party,
                                                channelz::DataSink sink) {
  SpawnInfallible(
      std::move(party), "AddData",
      // This promise may be polled after CloseTransport() has already run.
      [self = RefAsSubclass<Http2ServerTransport>(),
       sink = std::move(sink)]() mutable {
        GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::SpawnAddChannelzData";
        sink.AddData(
            "Http2ServerTransport",
            channelz::PropertyList()
                .Set("keepalive_time", self->keepalive_time_)
                .Set("keepalive_permit_without_calls",
                     self->keepalive_permit_without_calls_)
                .Set("max_requests_per_read",
                     self->read_context_.max_new_streams_per_read_cycle())
                .Set("settings", self->settings_->ChannelzProperties())
                .Set("flow_control",
                     self->flow_control_.stats().ChannelzProperties())
                .Set("tarpit", self->tarpit_manager_.ChannelzProperties()));
        GetContext<Party>()->ExportToChannelz("Http2ServerTransport Party",
                                              std::move(sink));
        GRPC_HTTP2_SERVER_DLOG
            << "Http2ServerTransport::SpawnAddChannelzData End";
        return Empty{};
      });
}

//////////////////////////////////////////////////////////////////////////////
// Watchers

void Http2ServerTransport::StartWatch(RefCountedPtr<StateWatcher> watcher) {
  MutexLock lock(transport_mutex_);
  GRPC_CHECK(watcher_ == nullptr);
  watcher_ = std::move(watcher);
  if (shutdown_tracker_.IsShutdownInitiated(transport_mutex_)) {
    // TODO(tjagtap) : [PH2][P2] : Provide better status message and
    // disconnect info here.
    NotifyStateWatcherOnDisconnectLocked(
        absl::UnavailableError("transport closed before watcher started"), {});
  } else {
    // TODO(tjagtap) : [PH2][P2] : Notify the state watcher of the current
    // value of the peer's MAX_CONCURRENT_STREAMS setting.
  }
}

void Http2ServerTransport::StopWatch(RefCountedPtr<StateWatcher> watcher) {
  MutexLock lock(transport_mutex_);
  if (watcher_ == watcher) watcher_.reset();
}

void Http2ServerTransport::StartConnectivityWatch(
    grpc_connectivity_state state,
    OrphanablePtr<ConnectivityStateWatcherInterface> watcher) {
  MutexLock lock(transport_mutex_);
  state_tracker_.AddWatcher(state, std::move(watcher));
}

void Http2ServerTransport::StopConnectivityWatch(
    ConnectivityStateWatcherInterface* watcher) {
  MutexLock lock(transport_mutex_);
  state_tracker_.RemoveWatcher(watcher);
}

void Http2ServerTransport::NotifyStateWatcherOnDisconnectLocked(
    absl::Status status, StateWatcher::DisconnectInfo disconnect_info) {
  if (watcher_ == nullptr) return;
  event_engine_->Run([watcher = std::move(watcher_), status = std::move(status),
                      disconnect_info]() mutable {
    ExecCtx exec_ctx;
    watcher->OnDisconnect(std::move(status), disconnect_info);
    watcher.reset();  // Before ExecCtx goes out of scope.
  });
}

//////////////////////////////////////////////////////////////////////////////
// Test Only Functions

int64_t Http2ServerTransport::TestOnlyTransportFlowControlWindow() {
  return flow_control_.remote_window();
}

int64_t Http2ServerTransport::TestOnlyGetStreamFlowControlWindow(
    const uint32_t stream_id) {
  const RefCountedPtr<Stream> stream = LookupStream(stream_id);
  if (stream == nullptr) {
    return -1;
  }
  return stream->GetStreamFlowControl().remote_window_delta();
}

//////////////////////////////////////////////////////////////////////////////
// Endpoint Helpers

auto Http2ServerTransport::EndpointWrite(SliceBuffer&& output_buf) {
  const size_t output_buf_length = output_buf.Length();
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::EndpointWrite output_buf: "
                         << output_buf_length;

  transport_write_context_.GetWriteCycle().BeginWrite(output_buf_length);
  return Map(
      endpoint_.Write(std::forward<SliceBuffer>(output_buf),
                      TransportWriteContext::GetWriteArgs(settings_->peer())),
      [this](absl::Status status) {
        GRPC_HTTP2_SERVER_DLOG
            << "Http2ServerTransport::EndpointWrite complete with status = "
            << status;
        transport_write_context_.GetWriteCycle().EndWrite(status.ok());
        return status;
      });
}

auto Http2ServerTransport::SerializeAndWrite() {
  return AssertResultType<absl::Status>(If(
      transport_write_context_.GetWriteCycle().CanSerializeRegularFrames(),
      [this]() mutable {
        WriteCycle& write_cycle = transport_write_context_.GetWriteCycle();
        const uint64_t frame_count = write_cycle.GetRegularFrameCount();
        GRPC_HTTP2_SERVER_DLOG
            << "Http2ServerTransport::SerializeAndWrite frame count: "
            << frame_count;
        ztrace_collector_->Append(PromiseEndpointWriteTrace{frame_count});
        return EndpointWrite(
            write_cycle.SerializeRegularFrames(WriteCycle::SerializeStats{
                should_reset_ping_clock_, http2_transport_stats_}));
      },
      []() { return absl::OkStatus(); }));
}

//////////////////////////////////////////////////////////////////////////////
// Transport Read Path

Http2Status Http2ServerTransport::ProcessIncomingFrame(Http2DataFrame&& frame) {
  // https://www.rfc-editor.org/rfc/rfc9113.html#name-data
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(DataFrame) { stream_id="
      << frame.stream_id << ", end_stream:" << frame.end_stream
      << ", payload length=" << frame.payload.Length() << "}";

  ping_manager_->ReceivedDataFrame();
  http2_transport_stats_.RecordReadDataFrameSize(frame.payload.Length());

  const RefCountedPtr<Stream> stream = LookupStream(frame.stream_id);

  if (frame.payload.Length() > 0) {
    // DATA frames with empty payload are legitimate frames. CHTTP2 and PH2 send
    // empty DATA frames with END_Stream flag set to true.
    ValueOrHttp2Status<chttp2::FlowControlAction> flow_control_action =
        ProcessIncomingDataFrameFlowControl(
            read_context_.GetCurrentFrameHeader(), flow_control_, stream.get());
    if (!flow_control_action.IsOk()) {
      return ValueOrHttp2Status<chttp2::FlowControlAction>::TakeStatus(
          std::move(flow_control_action));
    }
    ActOnFlowControlAction(flow_control_action.value(), stream.get());
  }

  if (stream == nullptr) {
    // RFC9113 : If a DATA frame is received whose stream is not in the "open"
    // or "half-closed (local)" state, the recipient MUST respond with a stream
    // error (Section 5.4.2) of type STREAM_CLOSED.
    // However RFC9113 Section 5.1 also says that
    // an endpoint MUST ignore frames received on a closed stream after it has
    // sent RST_STREAM, because the peer may have already sent frames that
    // cannot be withdrawn. We cannot distinguish between the two cases once
    // the stream is cleaned up, so we ignore the frame. This matches CHTTP2.
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::ProcessIncomingFrame(DataFrame) { stream_id="
        << frame.stream_id << "} Lookup Failed. Ignoring the frame.";
    return Http2Status::Ok();
  }

  grpc_transport_one_way_stats incoming_stats{
      /*framing_bytes=*/kFrameHeaderSize,
      /*data_bytes=*/0u,
      /*header_bytes=*/0u};
  const absl::Cleanup record_incoming_bytes = [&stream, &incoming_stats]() {
    stream->AddIncomingBytes(incoming_stats);
  };

  // TODO(akshitpatel) : [PH2][P3] : We should add a check to reset stream if
  // the stream state is kIdle as well.

  Http2Status stream_status = stream->CanStreamReceiveDataFrames();
  if (!stream_status.IsOk()) {
    return stream_status;
  }

  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(DataFrame) "
         "AppendNewDataFrame";
  GrpcMessageAssembler& assembler = stream->GetGrpcMessageAssembler();
  Http2Status status =
      assembler.AppendNewDataFrame(frame.payload, frame.end_stream);
  if (!status.IsOk()) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::ProcessIncomingFrame(DataFrame) "
           "AppendNewDataFrame Failed";
    return status;
  }

  while (true) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::ProcessIncomingFrame(DataFrame) "
           "ExtractMessage";
    ValueOrHttp2Status<MessageHandle> result = assembler.ExtractMessage();
    if (!result.IsOk()) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::ProcessIncomingFrame(DataFrame) "
             "ExtractMessage Failed";
      return ValueOrHttp2Status<MessageHandle>::TakeStatus(std::move(result));
    }
    MessageHandle message = TakeValue(std::move(result));
    if (message != nullptr) {
      incoming_stats.framing_bytes += kGrpcHeaderSizeInBytes;
      incoming_stats.data_bytes += message->payload()->Length();
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::ProcessIncomingFrame(DataFrame) "
             "SpawnPushMessage ";
      stream->GetCallInitiator().SpawnPushMessage(std::move(message));
      continue;
    }
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::ProcessIncomingFrame(DataFrame) While Break";
    break;
  }

  if (frame.end_stream) {
    HandleStreamStateChange(*stream, stream->OnHalfCloseReceived());
  }
  return Http2Status::Ok();
}

template <typename T>
Http2Status Http2ServerTransport::ProcessIncomingMetadata(
    T&& frame, const RefCountedPtr<Stream>& stream) {
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingMetadata { stream_id="
      << frame.stream_id << ", end_headers=" << frame.end_headers << " }";
  ping_manager_->ReceivedDataFrame();

  read_context_.UpdateState(frame, /*is_existing_stream=*/stream != nullptr);

  // If rejected by validators above, parse & discard payload
  if (GPR_UNLIKELY(read_context_.IsDiscardingIncomingStream())) {
    if (frame.end_headers) {
      read_context_.SetIsDiscardingIncomingStream(false);
    }
    return read_context_.ParseAndDiscardHeaders(
        std::move(frame.payload), frame.end_headers, Http2Status::Ok(),
        settings_->acked().max_header_list_size());
  }

  if (stream != nullptr) {
    Http2Status validation_status =
        ValidateMetadataFrameState(frame, *stream, read_context_,
                                   settings_->acked().max_header_list_size());
    if (GPR_UNLIKELY(!validation_status.IsOk())) {
      return validation_status;
    }
  }

  Http2Status append_result =
      read_context_.header_assembler().AppendFrame(frame);
  if (GPR_UNLIKELY(!append_result.IsOk())) {
    return read_context_.ParseAndDiscardHeaders(
        std::move(frame.payload), frame.end_headers, std::move(append_result),
        settings_->acked().max_header_list_size());
  }

  Http2Status status = ProcessMetadata();
  if (GPR_UNLIKELY(!status.IsOk())) {
    return read_context_.ParseAndDiscardHeaders(
        SliceBuffer(), frame.end_headers, std::move(status),
        settings_->acked().max_header_list_size());
  }
  return Http2Status::Ok();
}

// Based on CHTTP2's init_header_frame_parser in parsing.cc.
Http2Status Http2ServerTransport::ProcessIncomingFrame(
    Http2HeaderFrame&& frame) {
  // https://www.rfc-editor.org/rfc/rfc9113.html#name-headers
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(HeaderFrame) end_stream="
      << frame.end_stream;

  const RefCountedPtr<Stream> stream = LookupStream(frame.stream_id);
  const bool is_new_stream = (stream == nullptr);

  if (is_new_stream) {
    // Based on CHTTP2's init_header_skip_frame_parser in parsing.cc:693-699:
    // When a HEADERS frame arrives for a stream not in stream_list_ and
    // frame.stream_id <= last_incoming_stream_id_, this can occur for an
    // out-of-order stream.
    // CHTTP2 logs and invokes init_header_skip_frame_parser to parse & discard
    // the headers (keeping the HPACK dynamic table synchronized) without
    // emitting a connection-level PROTOCOL_ERROR that would kill all other
    // concurrent RPCs.
    if (GPR_UNLIKELY(frame.stream_id <= last_incoming_stream_id_)) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::ProcessIncomingFrame(HeaderFrame) "
          << "ignoring out of order new stream request on server; "
          << "last_incoming_stream_id_=" << last_incoming_stream_id_
          << ", stream_id=" << frame.stream_id;
      read_context_.SetIsDiscardingIncomingStream(true);
      return ProcessIncomingMetadata(std::forward<Http2HeaderFrame>(frame),
                                     /*stream=*/nullptr);
    }

    last_incoming_stream_id_ = frame.stream_id;

    if (GPR_UNLIKELY(is_goaway_received_)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          std::string(RFC9113::kReceivedStreamAfterGoaway));
    }

    if (GPR_UNLIKELY(goaway_manager_.IsFinalGracefulGoawayScheduledOrSent())) {
      // Based on CHTTP2's init_header_frame_parser in parsing.cc : once the
      // final GOAWAY is scheduled/sent, new streams are silently skipped (no
      // RST_STREAM). The payload is still fed through the HPACK decoder in
      // ProcessIncomingMetadata to keep the HPACK table in sync.
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::ProcessIncomingFrame(HeaderFrame) "
          << "Final GOAWAY scheduled/sent. Ignoring new stream_id="
          << frame.stream_id;
      read_context_.SetIsDiscardingIncomingStream(true);
    } else {
      // ValidateIncomingStream:
      //    - Settings ACK quota (ReadContext check)
      //    - Transport shutdown / closed
      //    - Concurrency & overload protection
      //    - High memory pressure
      Http2Status validation_status = ValidateIncomingStream(frame.stream_id);
      if (GPR_UNLIKELY(!validation_status.IsOk())) {
        if (validation_status.GetType() ==
            Http2Status::Http2ErrorType::kConnectionError) {
          // Connection error : the transport will be torn down. No need to
          // update metadata state or keep HPACK in sync.
          return validation_status;
        }
        GRPC_DCHECK(validation_status.GetType() ==
                    Http2Status::Http2ErrorType::kStreamError);
        // Stream error : refuse the stream with RST_STREAM, then let
        // ProcessIncomingMetadata update state and parse & discard the
        // payload.
        EnqueueResetStreamFromTransportParty(
            frame.stream_id, Http2ErrorCodeToFrameErrorCode(
                                 validation_status.GetStreamErrorCode()));
        read_context_.SetIsDiscardingIncomingStream(true);
      }
    }
  }

  return ProcessIncomingMetadata(std::forward<Http2HeaderFrame>(frame), stream);
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(
    Http2RstStreamFrame&& frame) {
  // https://www.rfc-editor.org/rfc/rfc9113.html#name-rst_stream
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(ResetStreamFrame) { "
         "stream_id="
      << frame.stream_id << ", error_code=" << frame.error_code << " }";
  const ShouldSendPing should_send_ping = read_context_.OnResetFrameReceived();
  if (should_send_ping.should_send_ping_on_rst_stream) {
    SpawnInfallibleTransportParty("PingOnResetStream",
                                  UntilTransportClosed(PingOnResetStream()));
  }

  const Http2ErrorCode error_code =
      FrameErrorCodeToHttp2ErrorCode(frame.error_code);
  absl::Status status =
      error_code == Http2ErrorCode::kNoError
          ? absl::UnavailableError("RST_STREAM frame received with no error.")
          : absl::Status(ErrorCodeToAbslStatusCode(error_code),
                         "Reset stream frame received.");
  RefCountedPtr<Stream> stream = LookupStream(frame.stream_id);
  if (stream != nullptr) {
    // Based on CHTTP2's grpc_chttp2_rst_stream_parser_parse in
    // frame_rst_stream.cc, the stream is closed immediately, even if it is
    // tarpitted. This frees the MAX_CONCURRENT_STREAMS slot right away. For a
    // tarpitted stream, the pending tarpit entry is dropped when it expires,
    // because ActOnTarpitEntries will no longer find the stream.
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::ProcessIncomingFrame(ResetStreamFrame) "
           "closing stream_id="
        << frame.stream_id << " is_tarpitted=" << stream->IsTarpitted();
    stream->AddIncomingBytes({/*framing_bytes=*/kRstStreamFrameSize,
                              /*data_bytes=*/0u,
                              /*header_bytes=*/0u});
    HandleStreamStateChange(*stream,
                            stream->OnResetReceived(std::move(status)));
  }

  // In case of stream error, we do not want the Read Loop to be broken. Hence
  // returning an ok status.
  return Http2Status::Ok();
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(
    Http2SettingsFrame&& frame) {
  // https://www.rfc-editor.org/rfc/rfc9113.html#name-settings

  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(SettingsFrame) { ack="
      << frame.ack << ", settings length=" << frame.settings.size() << "}";

  if (!frame.ack) {
    read_context_.OnSettingsFrameReceived();
    Http2Status s = settings_->BufferPeerSettings(std::move(frame.settings));
    if (!s.IsOk()) {
      return s;
    }
    const absl::Status trigger_write_status = TriggerWriteCycle();
    if (!trigger_write_status.ok()) {
      return ToHttpOkOrConnError(trigger_write_status);
    }
    if (GPR_UNLIKELY(!settings_->IsFirstPeerSettingsApplied())) {
      // Apply the first settings before we read any other frames.
      read_context_.SetPauseReadLoop();
    }
  } else {
    Http2Status status = settings_->OnSettingsAckReceived();
    if (!status.IsOk()) {
      return status;
    }
    read_context_.OnSettingsAckReceived();
    read_context_.SetMaxHeaderTableSize(settings_->acked().header_table_size());
    read_context_.header_assembler().MaybeSetAllowTrueBinaryMetadataAcked(
        settings_->acked().allow_true_binary_metadata());
    ActOnFlowControlAction(flow_control_.SetAckedInitialWindow(
                               settings_->acked().initial_window_size()),
                           /*stream=*/nullptr);
  }

  return Http2Status::Ok();
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(Http2PingFrame&& frame) {
  // https://www.rfc-editor.org/rfc/rfc9113.html#name-ping
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(PingFrame) { ack="
      << frame.ack << ", opaque=" << frame.opaque << " }, "
      << ping_manager_->GetDebugString(!IsPingWithoutCallsAllowed() &&
                                       IsTransportIdle());
  if (frame.ack) {
    return ToHttpOkOrConnError(AckPing(frame.opaque));
  } else {
    read_context_.OnPingFrameReceived();
    if (GPR_UNLIKELY(ping_manager_->NotifyPingAbusePolicy(
            !IsPingWithoutCallsAllowed() && IsTransportIdle()))) {
      return Http2Status::Http2ConnectionError(Http2ErrorCode::kEnhanceYourCalm,
                                               "too_many_pings");
    }
    if (test_only_ack_pings_) {
      ping_manager_->AddPendingPingAck(frame.opaque);
      return ToHttpOkOrConnError(TriggerWriteCycle());
    } else {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::ProcessIncomingFrame(PingFrame) "
             "test_only_ack_pings_ is false. Ignoring the ping request.";
    }
  }
  return Http2Status::Ok();
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(
    Http2GoawayFrame&& frame) {
  // https://www.rfc-editor.org/rfc/rfc9113.html#name-goaway
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(GoawayFrame) { "
         "last_stream_id="
      << frame.last_stream_id << ", error_code=" << frame.error_code << "}";
  LOG_IF(ERROR,
         frame.error_code != static_cast<uint32_t>(Http2ErrorCode::kNoError))
      << "Received GOAWAY frame with error code: " << frame.error_code;

  is_goaway_received_ = true;

  absl::Status status(ErrorCodeToAbslStatusCode(
                          FrameErrorCodeToHttp2ErrorCode(frame.error_code)),
                      frame.debug_data.empty()
                          ? absl::string_view("GOAWAY received")
                          : frame.debug_data.as_string_view());

  StateWatcher::DisconnectInfo disconnect_info;
  disconnect_info.reason = Transport::StateWatcher::kGoaway;
  disconnect_info.http2_error_code =
      FrameErrorCodeToHttp2ErrorCode(frame.error_code);

  // We do not close the transport here. Instead we rely on the upper layers to
  // call Orphan. Meanwhile, if the client closes the TCP connection, we will
  // close transport anyway.
  //
  // lie: use transient failure from the transport to indicate goaway has
  // been received.
  ReportDisconnection(GRPC_CHANNEL_TRANSIENT_FAILURE, status, disconnect_info,
                      "got_goaway");
  return Http2Status::Ok();
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(
    Http2WindowUpdateFrame&& frame) {
  // https://www.rfc-editor.org/rfc/rfc9113.html#name-window_update
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(WindowUpdateFrame) { "
         " stream_id="
      << frame.stream_id << ", increment=" << frame.increment << "}";

  RefCountedPtr<Stream> stream = nullptr;
  if (frame.stream_id != 0u) {
    stream = LookupStream(frame.stream_id);
    if (stream != nullptr) {
      stream->AddIncomingBytes({/*framing_bytes=*/kWindowUpdateFrameSize,
                                /*data_bytes=*/0u,
                                /*header_bytes=*/0u});
    }
  }

  const bool should_trigger_write = ProcessIncomingWindowUpdateFrameFlowControl(
      frame, flow_control_, stream.get(), http2_transport_stats_);

  if (should_trigger_write) {
    return ToHttpOkOrConnError(TriggerWriteCycle());
  }

  if (stream != nullptr) {
    StreamWritabilityUpdate update =
        stream->UpdateStreamWritability(GetStreamFlowControlTokens(
            stream->GetStreamFlowControl(), settings_->peer()));
    if (update.became_writable) {
      absl::Status status = writable_stream_list_.EnqueueWrapper(
          stream, update.priority, AreTransportFlowControlTokensAvailable());
      if (!status.ok()) {
        return ToHttpOkOrConnError(status);
      }
    }
  }
  return Http2Status::Ok();
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(
    Http2ContinuationFrame&& frame) {
  // https://www.rfc-editor.org/rfc/rfc9113.html#name-continuation
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ProcessIncomingFrame(ContinuationFrame)";
  const RefCountedPtr<Stream> stream = LookupStream(frame.stream_id);
  return ProcessIncomingMetadata(std::forward<Http2ContinuationFrame>(frame),
                                 stream);
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(
    Http2SecurityFrame&& frame) {
  if (settings_->IsSecurityFrameExpected()) {
    security_frame_handler_->ProcessPayload(std::move(frame.payload));
  }
  return Http2Status::Ok();
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(
    GRPC_UNUSED Http2UnknownFrame&& frame) {
  // RFC9113: Implementations MUST ignore and discard frames of
  // unknown types.
  return Http2Status::Ok();
}

Http2Status Http2ServerTransport::ProcessIncomingFrame(
    GRPC_UNUSED Http2EmptyFrame&& frame) {
  LOG(DFATAL) << "ParseFramePayload should never return a Http2EmptyFrame";
  return Http2Status::Ok();
}

Http2Status Http2ServerTransport::ProcessMetadata() {
  HeaderAssembler& assembler = read_context_.header_assembler();
  // CallInitiator& call = stream->GetCallInitiator();

  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ProcessMetadata";
  if (assembler.IsReady()) {
    // Pass nullptr for call_tracer on the server: for client initial metadata,
    // the stream and arena do not exist yet, and server-side tracing filters
    // should record MetadataSizesAnnotation once the trace context is
    // initialized.
    ValueOrHttp2Status<ClientMetadataHandle> read_result =
        assembler.ReadMetadata(read_context_.parser(),
                               !read_context_.HeaderHasEndStream(),
                               /*max_header_list_size_soft_limit=*/
                               read_context_.soft_limit(),
                               /*max_header_list_size_hard_limit=*/
                               settings_->acked().max_header_list_size(),
                               /*call_tracer=*/nullptr);
    if (read_result.IsOk()) {
      ClientMetadataHandle metadata = TakeValue(std::move(read_result));
      // TODO(tjagtap): [PH2][P0] : Might be worth differentiating between
      // initial and trailing metadata based on the number of header frames
      // received.
      if (read_context_.HeaderHasEndStream()) {
        // TODO(akshitpatel) [PH2][P1] : Implement receiving trailing metadata.
        // Details:
        // - Standard gRPC clients do not send trailers (only EOS).
        // - If received (HEADERS with END_STREAM), mark stream as half-closed
        //   remote.
        // - Upper layers discard client trailers, so we are fine with not
        //   propagating them.
        //
        // With these assumptions, the flow will look like this:
        // - If the client sends trailing metadata with an OK status, we will
        //   mark the stream as half-closed remote and do nothing else.
        // - If the client sends trailing metadata with a non-OK status, this
        //   case needs to be handled.
        // TODO(akshitpatel) : [PH2][P0] : Verify this.
        RefCountedPtr<Stream> stream =
            LookupStream(read_context_.GetStreamId());
        stream->AddIncomingBytes(read_context_.TakeIncomingMetadataStats());
        HandleStreamStateChange(
            *stream, stream->OnTrailingMetadataReceived(std::move(metadata)));
      } else {
        GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ProcessMetadata "
                                  "SpawnPushServerInitialMetadata";
        metadata->Set(PeerString(), read_context_.peer_string());
        metadata->Set(LocalAddressString(),
                      read_context_.local_address_string());
        return IncomingStream(std::move(metadata), read_context_.GetStreamId());
      }
      return Http2Status::Ok();
    }
    GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ProcessMetadata Failed";
    return ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>>::TakeStatus(
        std::move(read_result));
  }
  return Http2Status::Ok();
}

absl::Status Http2ServerTransport::ProcessFrameHeader(Slice header_bytes) {
  Http2FrameHeader header = Http2FrameHeader::Parse(header_bytes.begin());
  // Validate the incoming frame as per the current state of the transport
  Http2Status status = read_context_.ValidateHeader(
      /*max_frame_size_setting=*/settings_->acked().max_frame_size(),
      /*current_frame_header=*/header,
      /*last_stream_id=*/GetLastStreamId(),
      /*is_first_settings_processed=*/
      settings_->IsFirstPeerSettingsApplied());

  if (GPR_UNLIKELY(!status.IsOk())) {
    GRPC_DCHECK(status.GetType() ==
                Http2Status::Http2ErrorType::kConnectionError);
    return HandleError(/*stream=*/nullptr, std::move(status));
  }
  read_context_.SetCurrentFrameHeader(header);
  return absl::OkStatus();
}

absl::Status Http2ServerTransport::ProcessFramePayload(
    absl::StatusOr<SliceBuffer>&& payload) {
  if (GPR_UNLIKELY(!payload.ok())) {
    return payload.status();
  }
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ReadAndProcessOneFrame "
                            "ParseFramePayload payload length: "
                         << payload.value().Length();
  ValueOrHttp2Status<Http2Frame> frame = ParseFramePayload(
      read_context_.GetCurrentFrameHeader(), TakeValue(std::move(payload)));
  if (GPR_UNLIKELY(!frame.IsOk())) {
    return HandleError(
        read_context_.GetCurrentFrameHeader().stream_id,
        ValueOrHttp2Status<Http2Frame>::TakeStatus(std::move(frame)));
  }
  Http2Status status = ProcessOneIncomingFrame(TakeValue(std::move(frame)));
  if (GPR_UNLIKELY(!status.IsOk())) {
    return HandleError(read_context_.GetCurrentFrameHeader().stream_id,
                       std::move(status));
  }
  return absl::OkStatus();
}

auto Http2ServerTransport::ReadAndProcessOneFrame() {
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ReadAndProcessOneFrame Factory";
  return AssertResultType<absl::Status>(TrySeq(
      // Fetch the first kFrameHeaderSize bytes of the Frame, these contain
      // the frame header.
      EndpointReadSlice(kFrameHeaderSize),
      // Parse the frame header.
      [this](Slice header_bytes) {
        return ProcessFrameHeader(std::move(header_bytes));
      },
      // Read the payload of the frame.
      [this]() {
        GRPC_HTTP2_SERVER_DLOG
            << "Http2ServerTransport::ReadAndProcessOneFrame Read Frame ";
        return AssertResultType<absl::Status>(
            Map(EndpointRead(read_context_.GetCurrentFrameHeader().length),
                [this](absl::StatusOr<SliceBuffer>&& payload) {
                  return ProcessFramePayload(std::move(payload));
                }));
      },
      [this]() -> Poll<absl::Status> {
        Poll<absl::Status> poll_result = read_context_.MaybePauseReadLoop();
        if (poll_result.pending()) {
          TriggerWriteCycleOrHandleError();
        }
        return poll_result;
      }));
}

void Http2ServerTransport::OnHandshakeReadBufferDrained() {
  if (settings_->NotifyHandshakeReadBufferDrained()) {
    MaybeSpawnWaitForSettingsTimeout();
  }
}

auto Http2ServerTransport::DrainHandshakeReadBuffer(
    const size_t initial_buffered_bytes) {
  // SpawnReadLoop() checks >= kFrameHeaderSize before calling this.
  GRPC_DCHECK_GE(initial_buffered_bytes, kFrameHeaderSize);
  return AssertResultType<absl::Status>(
      Loop([this, remaining = initial_buffered_bytes]() mutable {
        // Holds on entry and every Continue() (exits when < kFrameHeaderSize).
        GRPC_DCHECK_GE(remaining, kFrameHeaderSize);
        remaining -= kFrameHeaderSize;
        return TrySeq(
            EndpointReadSlice(kFrameHeaderSize),
            [this](Slice header_bytes) {
              return ProcessFrameHeader(std::move(header_bytes));
            },
            [this, &remaining]() {
              const size_t payload_length =
                  read_context_.GetCurrentFrameHeader().length;
              if (payload_length > remaining) {
                // Partial frame payload in the handshake buffer: we are about
                // to read from the network, so arm the settings timeout before
                // blocking on EndpointRead().
                remaining = 0;
                OnHandshakeReadBufferDrained();
              } else {
                remaining -= payload_length;
              }
              return AssertResultType<absl::Status>(
                  Map(EndpointRead(payload_length),
                      [this](absl::StatusOr<SliceBuffer>&& payload) {
                        return ProcessFramePayload(std::move(payload));
                      }));
            },
            [this, &remaining]() -> Poll<absl::Status> {
              Poll<absl::Status> poll_result =
                  read_context_.MaybePauseReadLoop();
              if (poll_result.pending() || remaining < kFrameHeaderSize ||
                  settings_->IsHandshakeReadBufferDrained()) {
                // Either we finished draining the initial handshake buffer,
                // processed the handshake SETTINGS ACK, or ReadLoop is about to
                // pause waiting on EndpointWrite(). Arm the handshake settings
                // timeout before blocking on network I/O so write backpressure
                // cannot defer the timeout indefinitely.
                remaining = 0;
                OnHandshakeReadBufferDrained();
              }
              if (poll_result.pending()) {
                TriggerWriteCycleOrHandleError();
              }
              return poll_result;
            },
            [this, &remaining]() -> LoopCtl<absl::Status> {
              if (remaining < kFrameHeaderSize ||
                  settings_->IsHandshakeReadBufferDrained()) {
                return absl::OkStatus();
              }
              return Continue();
            });
      }));
}

auto Http2ServerTransport::ReadLoop() {
  return AssertResultType<absl::Status>(Loop([this]() {
    return TrySeq(ReadAndProcessOneFrame(), []() -> LoopCtl<absl::Status> {
      GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ReadLoop Continue";
      return Continue();
    });
  }));
}

void Http2ServerTransport::SpawnReadLoop() {
  if (settings_->ShouldSpawnWaitForSettingsTimeout()) {
    const size_t buffered_bytes = endpoint_.BufferedBytes();
    if (buffered_bytes >= kFrameHeaderSize) {
      settings_->SetHandshakeReadBufferPending();
      SpawnWithOnDoneTransportParty(
          "DrainHandshakeReadBuffer",
          UntilTransportClosed(DrainHandshakeReadBuffer(buffered_bytes)),
          [self = RefAsSubclass<Http2ServerTransport>()](absl::Status status) {
            if (!status.ok()) {
              GRPC_UNUSED const absl::Status error = self->HandleError(
                  /*stream=*/nullptr, ToHttpOkOrConnError(status));
              return;
            }
            if (self->shutdown_tracker_.IsPartyShutdownInitiated()) {
              return;
            }
            self->OnHandshakeReadBufferDrained();
            self->SpawnGuardedTransportParty(
                "ReadLoop", self->UntilTransportClosed(self->ReadLoop()));
          });
      return;
    }
  }
  SpawnGuardedTransportParty("ReadLoop", UntilTransportClosed(ReadLoop()));
}

//////////////////////////////////////////////////////////////////////////////
// Transport Write Path

absl::Status Http2ServerTransport::PrepareControlFrames() {
  FrameSender frame_sender =
      transport_write_context_.GetWriteCycle().GetFrameSender();
  if (transport_write_context_.IsFirstWrite()) {
    // Send the first settings frame.
    settings_->MaybeGetSettingsAndSettingsAckFrames(flow_control_,
                                                    frame_sender);
  }

  // Order of Control Frames is important.
  // 1. GOAWAY - This is first because if this is the final GoAway, then we may
  //             not need to send anything else to the peer.
  // 2. SETTINGS and SETTINGS ACK
  // 3. PING and PING acks.
  // 4. WINDOW_UPDATE
  // 5. Custom gRPC security frame

  goaway_manager_.MaybeGetSerializedGoawayFrame(frame_sender);
  ApplySettingsResult apply_settings_result;

  const uint32_t old_initial_window_size =
      settings_->peer().initial_window_size();
  const http2::Http2ErrorCode apply_status =
      settings_->MaybeReportAndApplyBufferedPeerSettings(event_engine_.get(),
                                                         apply_settings_result);

  if (apply_status == http2::Http2ErrorCode::kNoError) {
    const uint32_t new_initial_window_size =
        settings_->peer().initial_window_size();
    if (new_initial_window_size > old_initial_window_size) {
      // TODO(akshitpatel) [PH2][P5] : Currently, if calling
      // UpdateAllStreamsWritability() makes one or more streams writable. Once
      // a stream is writable, it is enqueued to the writable stream list.
      // However, these streams are not written out until the next write cycle.
      // Might be worth considering to write out these streams immediately.
      settings_->IncrementInitialWindowSizeIncreaseCount();
      absl::Status status = UpdateAllStreamsWritability();
      if (GPR_UNLIKELY(!status.ok())) {
        return status;
      }
    }
  }

  if (apply_settings_result.should_spawn_security_frame_loop) {
    MaybeInitializeSecurityFrameHandler();
  }

  if (!goaway_manager_.IsImmediateGoAway() &&
      apply_status == http2::Http2ErrorCode::kNoError) {
    EnforceLatestIncomingSettings();
    settings_->MaybeGetSettingsAndSettingsAckFrames(flow_control_,
                                                    frame_sender);
    MaybeSpawnDelayedPing(ping_manager_->MaybeGetSerializedPingFrames(
        frame_sender, NextAllowedPingInterval()));
    MaybeGetWindowUpdateFrames(frame_sender);
    Http2Status security_frame_status =
        security_frame_handler_->MaybeAppendSecurityFrame(frame_sender);
    if (GPR_UNLIKELY(!security_frame_status.IsOk())) {
      return HandleError(/*stream=*/nullptr, std::move(security_frame_status));
    }
  }

  if (apply_status != http2::Http2ErrorCode::kNoError) {
    return HandleError(/*stream=*/nullptr,
                       Http2Status::Http2ConnectionError(
                           apply_status, "Failed to apply incoming settings"));
  }

  return absl::OkStatus();
}

auto Http2ServerTransport::MaybeWriteUrgentFrames() {
  return AssertResultType<absl::Status>(If(
      transport_write_context_.GetWriteCycle().CanSerializeUrgentFrames(),
      [this]() mutable {
        WriteCycle& write_cycle = transport_write_context_.GetWriteCycle();
        const uint64_t buffer_length = write_cycle.GetUrgentFrameCount();
        ztrace_collector_->Append(PromiseEndpointWriteTrace{buffer_length});
        GRPC_HTTP2_SERVER_DLOG
            << "Http2ServerTransport::MaybeWriteUrgentFrames frame count: "
            << buffer_length;
        return EndpointWrite(
            write_cycle.SerializeUrgentFrames(WriteCycle::SerializeStats{
                should_reset_ping_clock_, http2_transport_stats_}));
      },
      []() { return absl::OkStatus(); }));
}

void Http2ServerTransport::NotifyFramesWriteDone() {
  // Notify Control modules that we have sent the frames.
  // All notifications are expected to be synchronous.
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::NotifyFramesWriteDone";
  read_context_.ResumeReadLoopIfPaused();
  MaybeSpawnPingTimeout(ping_manager_->NotifyPingSent());
  goaway_manager_.NotifyGoawaySent();
  MaybeSpawnWaitForSettingsTimeout();
}

void Http2ServerTransport::NotifyUrgentFramesWriteDone() {}

absl::Status Http2ServerTransport::DequeueStreamFrames(
    RefCountedPtr<Stream> stream, WriteCycle& write_cycle) {
  // write_bytes_remaining_ is passed as an upper bound on the max
  // number of tokens that can be dequeued to prevent dequeuing huge
  // data frames when write_bytes_remaining_ is very low. As the
  // available transport tokens can only range from 0 to 2^31 - 1,
  // we are clamping the write_bytes_remaining_ to that range.
  FrameSender frame_sender = write_cycle.GetFrameSender();
  const uint32_t tokens = GetMaxPermittedDequeue(
      flow_control_, stream->GetStreamFlowControl(),
      write_cycle.GetWriteBytesRemaining(), settings_->peer());
  const uint32_t stream_flow_control_tokens =
      static_cast<uint32_t>(GetStreamFlowControlTokens(
          stream->GetStreamFlowControl(), settings_->peer()));
  StreamDataQueue<ServerMetadataHandle>::DequeueResult result =
      stream->DequeueFrames(tokens, stream_flow_control_tokens,
                            settings_->peer().max_frame_size(), encoder_,
                            frame_sender);
  stream->AddOutgoingBytes(result.outgoing_stats);
  // Look up CallTracer only when response metadata (initial or trailing) is
  // dequeued. Response metadata is pushed on the CallSpine party strictly after
  // OnClientInitialMetadata finishes installing CallTracer on the arena, and
  // StreamDataQueue synchronizes that push with this dequeue — avoiding both a
  // data race on Arena::GetContext<CallTracer>() and orphaned kStart
  // annotations on RST_STREAM-only writes. Record kStart and kHeadWritten
  // before consuming outgoing DATA frame flow-control tokens so flow-control
  // snapshots reflect pre-DATA window state.
  if (result.IsInitialMetadataDequeued()) {
    stream->MarkHttpStartRecorded();
    CallTracer* const call_tracer = stream->GetCallTracer();
    Http2TransportStats::MaybeRecordHttpAnnotation(
        call_tracer, HttpAnnotation::Type::kStart, flow_control_,
        stream->GetStreamFlowControl());
    Http2TransportStats::MaybeRecordHttpAnnotation(
        call_tracer, HttpAnnotation::Type::kHeadWritten, flow_control_,
        stream->GetStreamFlowControl(), write_cycle.GetTargetWriteSize());
  }
  ProcessOutgoingDataFrameFlowControl(stream->GetStreamFlowControl(),
                                      result.flow_control_tokens_consumed);
  // Only checks for flow control stalls when the stream still has pending DATA
  // frame bytes to send. Non-DATA frames (such as metadata or RST_STREAM) do
  // not consume flow control tokens, and a stream with no remaining DATA bytes
  // is not blocked by flow control even if the window is exhausted.
  if (result.is_next_frame_data) {
    http2_transport_stats_.MaybeRecordStall(
        stream->GetStreamFlowControl().ReportIfStalled(
            /*is_client=*/kIsClient, stream->GetStreamId(), settings_->peer()));
  }

  if (result.is_writable) {
    // Stream is still writable. Enqueue it back to the writable
    // stream list.
    absl::Status status = writable_stream_list_.EnqueueWrapper(
        stream, result.priority, AreTransportFlowControlTokensAvailable());

    if (GPR_UNLIKELY(!status.ok())) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::DequeueStreamFrames Failed to "
             "enqueue stream "
          << stream->GetStreamId() << " with status: " << status;
      // Close transport if we fail to enqueue stream.
      return HandleError(/*stream=*/nullptr, ToHttpOkOrConnError(status));
    }
  }

  if (result.IsInitialMetadataDequeued()) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::DequeueStreamFrames InitialMetadataDequeued "
           "stream_id = "
        << stream->GetStreamId();
  }

  if (result.IsTrailingMetadataDequeued()) {
    GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::DequeueStreamFrames "
                              "TrailingMetadataDequeued stream_id = "
                           << stream->GetStreamId();
    CallTracer* const call_tracer = stream->GetCallTracer();
    if (!stream->HasRecordedHttpStart()) {
      // Trailers-Only response (no initial metadata was sent): record kStart
      // and kHeadWritten before kEnd.
      stream->MarkHttpStartRecorded();
      Http2TransportStats::MaybeRecordHttpAnnotation(
          call_tracer, HttpAnnotation::Type::kStart, flow_control_,
          stream->GetStreamFlowControl());
      Http2TransportStats::MaybeRecordHttpAnnotation(
          call_tracer, HttpAnnotation::Type::kHeadWritten, flow_control_,
          stream->GetStreamFlowControl(), write_cycle.GetTargetWriteSize());
    }
    Http2TransportStats::MaybeRecordHttpAnnotation(
        call_tracer, HttpAnnotation::Type::kEnd, flow_control_,
        stream->GetStreamFlowControl());
    // Stream is not marked closed here as TrailingMetadata is always followed
    // by RST_STREAM and we close the stream when we dequeue the RST_STREAM.
  }

  if (result.IsResetStreamDequeued()) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::DequeueStreamFrames ResetStreamDequeued "
           "stream_id = "
        << stream->GetStreamId();
    // As Trailing metadata is already read from CallInitiator, no need to send
    // a status to the application.
    HandleStreamStateChange(*stream, stream->OnResetSent());
  }

  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::DequeueStreamFrames "
                            "After dequeue: "
                         << write_cycle.DebugString()
                         << " stream_id = " << stream->GetStreamId()
                         << " is_writable = " << result.is_writable
                         << " stream_priority = "
                         << static_cast<uint8_t>(result.priority);
  return absl::OkStatus();
}

// This MultiplexerLoop promise is responsible for Multiplexing multiple gRPC
// Requests (HTTP2 Streams) and writing them into one common endpoint.
auto Http2ServerTransport::MultiplexerLoop() {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::MultiplexerLoop Factory";
  return AssertResultType<absl::Status>(Loop([this]() {
    return TrySeq(
        Map(writable_stream_list_.WaitForReady(
                AreTransportFlowControlTokensAvailable()),
            [this](absl::StatusOr<Empty> status) -> absl::Status {
              if (GPR_UNLIKELY(!status.ok())) {
                return status.status();
              }
              StartWriteCycle();

              GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::MultiplexerLoop "
                                        "Start Iteration: "
                                     << transport_write_context_.DebugString();
              return PrepareControlFrames();
            }),
        [this] {
          return Map(MaybeWriteUrgentFrames(), [this](absl::Status status) {
            if (GPR_UNLIKELY(!status.ok())) {
              return status;
            }
            NotifyUrgentFramesWriteDone();
            WriteCycle& write_cycle = transport_write_context_.GetWriteCycle();
            // Drain all the writable streams till we have written
            // max_write_size_ bytes of data or there is no more data to send.
            // In some cases, we may write more than max_write_size_ bytes(like
            // writing metadata).
            while (write_cycle.GetWriteBytesRemaining() > 0) {
              std::optional<RefCountedPtr<Stream>> optional_stream =
                  writable_stream_list_.ImmediateNext(
                      AreTransportFlowControlTokensAvailable());
              if (!optional_stream.has_value()) {
                GRPC_HTTP2_SERVER_DLOG
                    << "Http2ServerTransport::MultiplexerLoop "
                       "No writable streams available ";
                break;
              }
              RefCountedPtr<Stream> stream = std::move(optional_stream.value());
              GRPC_HTTP2_SERVER_DLOG
                  << "Http2ServerTransport::MultiplexerLoop "
                     "Next writable stream id = "
                  << stream->GetStreamId()
                  << " is_closed_for_writes = " << stream->IsClosedForWrites();
              GRPC_DCHECK_NE(stream->GetStreamId(), kInvalidStreamId);

              if (GPR_LIKELY(!stream->IsClosedForWrites())) {
                absl::Status status = DequeueStreamFrames(
                    std::move(stream),
                    transport_write_context_.GetWriteCycle());
                if (GPR_UNLIKELY(!status.ok())) {
                  GRPC_HTTP2_SERVER_DLOG
                      << "Http2ServerTransport::MultiplexerLoop "
                         "Failed to dequeue stream frames with status: "
                      << status;
                  return status;
                }
              }
            }

            GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::MultiplexerLoop "
                                      "After draining all writable streams "
                                   << write_cycle.DebugString();

            return absl::OkStatus();
          });
        },
        [this]() {
          return Map(SerializeAndWrite(), [this](absl::Status status) {
            if (GPR_UNLIKELY(!status.ok())) {
              return status;
            }
            NotifyFramesWriteDone();
            return absl::OkStatus();
          });
        },
        [this]() -> LoopCtl<absl::Status> {
          if (should_reset_ping_clock_) {
            GRPC_HTTP2_SERVER_DLOG
                << "Http2ServerTransport::MultiplexerLoop ResetPingClock";
            ping_manager_->ResetPingClock(/*is_client=*/kIsClient);
            should_reset_ping_clock_ = false;
          }
          transport_write_context_.EndWriteCycle();
          return Continue();
        });
  }));
}

//////////////////////////////////////////////////////////////////////////////
// Settings

void Http2ServerTransport::EnforceLatestIncomingSettings() {
  encoder_.SetMaxTableSize(settings_->peer().header_table_size());
}

auto Http2ServerTransport::WaitForSettingsTimeoutOnDone() {
  return [self = RefAsSubclass<Http2ServerTransport>()](absl::Status status) {
    if (!status.ok()) {
      GRPC_UNUSED absl::Status result = self->HandleError(
          /*stream=*/nullptr, Http2Status::Http2ConnectionError(
                                  Http2ErrorCode::kProtocolError,
                                  std::string(RFC9113::kSettingsTimeout)));
    } else if (self->settings_->local() != self->settings_->acked()) {
      self->TriggerWriteCycleOrHandleError();
    }
  };
}

void Http2ServerTransport::MaybeSpawnWaitForSettingsTimeout() {
  if (settings_->ShouldSpawnWaitForSettingsTimeout()) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::MaybeSpawnWaitForSettingsTimeout Spawning";
    SpawnWithOnDoneTransportParty("WaitForSettingsTimeout",
                                  settings_->WaitForSettingsTimeout(),
                                  WaitForSettingsTimeoutOnDone());
  }
}

//////////////////////////////////////////////////////////////////////////////
// Flow Control and BDP

// Equivalent to grpc_chttp2_act_on_flowctl_action in chttp2_transport.cc
void Http2ServerTransport::ActOnFlowControlAction(
    const chttp2::FlowControlAction& action, Stream* stream) {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ActOnFlowControlAction"
                         << action.DebugString();
  if (action.send_stream_update() != kNoActionNeeded) {
    if (GPR_LIKELY(stream != nullptr)) {
      GRPC_DCHECK_GT(stream->GetStreamId(), 0u);
      if (stream->CanSendWindowUpdateFrames()) {
        flow_control_.AddStreamToWindowUpdateList(stream->GetStreamId());
        GRPC_HTTP2_SERVER_DLOG
            << "Http2ServerTransport::ActOnFlowControlAction "
               "added stream "
            << stream->GetStreamId() << " to window_update_list_";
      }
    } else {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::ActOnFlowControlAction stream is null";
    }
  }

  ActOnFlowControlActionSettings(action, settings_->mutable_local());

  if (action.AnyUpdateImmediately()) {
    // Prioritize sending flow control updates over reading data. If we
    // continue reading while urgent flow control updates are pending, we might
    // exhaust the flow control window. This prevents us from sending window
    // updates to the peer, causing the peer to block unnecessarily while
    // waiting for flow control tokens.
    read_context_.SetPauseReadLoop();
    if (!TriggerWriteCycleOrHandleError()) {
      return;
    }

    GRPC_HTTP2_SERVER_DLOG << "Update Immediately : "
                           << action.ImmediateUpdateReasons();
  }
}

void Http2ServerTransport::MaybeGetWindowUpdateFrames(
    FrameSender& frame_sender) {
  frame_sender.ReserveRegularFrames(flow_control_.window_update_list_size() +
                                    1);
  MaybeAddTransportWindowUpdateFrame(flow_control_, frame_sender);
  for (const uint32_t stream_id : flow_control_.DrainWindowUpdateList()) {
    RefCountedPtr<Stream> stream = LookupStream(stream_id);
    if (stream != nullptr) {
      MaybeAddStreamWindowUpdateFrame(*stream, frame_sender);
    }
  }
}

auto Http2ServerTransport::BdpLoop() {
  return AssertResultType<absl::Status>(Loop([this]() {
    return TrySeq(
        flow_control_.WaitForBdpActivation(),
        [this]() {
          // TODO(akshitpatel) : [PH2][P1] : Reset the keepalive ping timer
          // when a BDP ping is sent, similar to CHTTP2's start_bdp_ping_locked.
          TriggerWriteCycleOrHandleError();
          return ping_manager_->RequestPing(
              [this] { flow_control_.StartBdpPing(); },
              /*important=*/false);
        },
        [this]() {
          Duration sleep_duration = flow_control_.CompleteBdpPing();
          chttp2::FlowControlAction action = flow_control_.PeriodicUpdate();
          ActOnFlowControlAction(action, nullptr);
          return Sleep(sleep_duration);
        },
        []() -> LoopCtl<absl::Status> { return Continue{}; });
  }));
}

//////////////////////////////////////////////////////////////////////////////
// Stream List Operations

RefCountedPtr<Stream> Http2ServerTransport::LookupStream(
    const uint32_t stream_id) {
  MutexLock lock(transport_mutex_);
  auto it = stream_list_.find(stream_id);
  if (it == stream_list_.end()) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::LookupStream Stream not found stream_id="
        << stream_id;
    return nullptr;
  }
  return it->second;
}

void Http2ServerTransport::AddToStreamList(RefCountedPtr<Stream> stream) {
  MutexLock lock(transport_mutex_);
  GRPC_DCHECK(stream != nullptr) << "stream is null";
  GRPC_DCHECK_GT(stream->GetStreamId(), 0u) << "stream id is invalid";
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::AddToStreamList for stream id: "
      << stream->GetStreamId();
  const uint32_t stream_id = stream->GetStreamId();
  stream_list_.emplace(stream_id, std::move(stream));
}

void Http2ServerTransport::EnqueueResetStreamFromTransportParty(
    const uint32_t stream_id, const uint32_t reset_stream_error_code) {
  GRPC_HTTP2_SERVER_DLOG << "Enqueued ResetStream for stream_id=" << stream_id
                         << " with error code=" << reset_stream_error_code;
  // When no Stream object exists yet (e.g. stream rejected during
  // validation), queue RST_STREAM directly on transport write context.
  transport_write_context_.AddRstFrame(stream_id, reset_stream_error_code);
  TriggerWriteCycleOrHandleError();
  read_context_.OnResetFrameEnqueued(reset_stream_error_code);
}

void Http2ServerTransport::EnqueueResetStreamFromTransportParty(
    RefCountedPtr<Stream> stream, const uint32_t reset_stream_error_code) {
  GRPC_DCHECK(stream != nullptr);
  const absl::StatusOr<StreamWritabilityUpdate> enqueue_result =
      stream->EnqueueResetStream(reset_stream_error_code);
  GRPC_HTTP2_SERVER_DLOG << "Enqueued ResetStream with error code="
                         << reset_stream_error_code
                         << " status=" << enqueue_result.status();
  if (GPR_LIKELY(enqueue_result.ok())) {
    GRPC_UNUSED const absl::Status status = MaybeAddStreamToWritableStreamList(
        std::move(stream), enqueue_result.value());
  }
  // This function could be hit multiple times for the same stream. So there is
  // a chance that we may overcount induced frames.
  // It is a bug, but not worth fixing for now.
  read_context_.OnResetFrameEnqueued(reset_stream_error_code);
}

absl::Status Http2ServerTransport::MaybeAddStreamToWritableStreamList(
    RefCountedPtr<Stream> stream,
    const StreamDataQueue<ServerMetadataHandle>::StreamWritabilityUpdate
        result) {
  if (result.became_writable) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::MaybeAddStreamToWritableStreamList Stream "
           "id: "
        << stream->GetStreamId() << " became writable";
    // TODO(akshitpatel) [PH2][P4][Perf]: Might be worth exploring if this
    // function should take a raw stream ptr and take a ref here.
    absl::Status status =
        writable_stream_list_.Enqueue(std::move(stream), result.priority);
    if (!status.ok()) {
      return HandleError(
          /*stream=*/nullptr,
          Http2Status::Http2ConnectionError(
              Http2ErrorCode::kRefusedStream,
              std::string(GrpcErrors::kFailedToEnqueueStream)));
    }
  }
  return absl::OkStatus();
}

//////////////////////////////////////////////////////////////////////////////
// Stream Operations
auto Http2ServerTransport::HandleMetadataAndMessages(
    RefCountedPtr<Stream> stream) {
  auto send_message = [this, stream](MessageHandle&& message) mutable {
    http2_transport_stats_.RecordSendMessageSize(message->payload()->Length());
    return TrySeq(HandleStreamErrorOnFailure(
                      stream->EnqueueMessage(std::move(message)), stream),
                  [this, stream](const StreamWritabilityUpdate result) mutable {
                    GRPC_HTTP2_SERVER_DLOG
                        << "Http2ServerTransport::HandleMetadataAndMessages "
                           "Enqueued Message";
                    return MaybeAddStreamToWritableStreamList(std::move(stream),
                                                              result);
                  });
  };

  auto send_initial_metadata = [this, stream](
                                   ServerMetadataHandle&& metadata) mutable {
    absl::StatusOr<StreamWritabilityUpdate> enqueue_result =
        stream->EnqueueInitialMetadata(
            std::forward<ServerMetadataHandle>(metadata));
    if (GPR_UNLIKELY(!enqueue_result.ok())) {
      absl::Status status = enqueue_result.status();
      GRPC_UNUSED absl::Status unused = HandleError(
          stream, Http2Status::AbslStreamError(status.code(),
                                               std::string(status.message())));
      return status;
    }
    GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::HandleMetadataAndMessages "
                              "Enqueued Initial Metadata";
    return MaybeAddStreamToWritableStreamList(std::move(stream),
                                              enqueue_result.value());
  };

  return TrySeq(
      Map(stream->GetCallInitiator().PullServerInitialMetadata(),
          [send_initial_metadata = std::move(send_initial_metadata)](
              std::optional<ServerMetadataHandle> initial_metadata) mutable {
            if (initial_metadata.has_value()) {
              return send_initial_metadata(std::move(initial_metadata).value());
            }
            return absl::OkStatus();
          }),
      ForEach(MessagesFrom(stream->GetCallInitiator()),
              std::move(send_message)));
}

auto Http2ServerTransport::CallOutboundLoop(RefCountedPtr<Stream> stream) {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::CallOutboundLoop";
  GRPC_DCHECK(stream != nullptr);

  auto send_trailing_metadata = [this, stream](
                                    ServerMetadataHandle&& metadata) mutable {
    GRPC_DCHECK(metadata != nullptr);
    // Barrier: If stream is closed for writes or actively tarpitted, drop
    // trailing metadata.
    if (GPR_UNLIKELY(stream->IsClosedForWrites() ||
                     stream->IsTarpitTimerActive())) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::CallOutboundLoop ignoring trailing "
             "metadata for stream_id="
          << stream->GetStreamId()
          << " (writes_closed=" << stream->IsClosedForWrites()
          << ", tarpit_active=" << stream->IsTarpitTimerActive() << ")";
      return absl::OkStatus();
    }

    if (metadata->get(GrpcTarPit()).has_value() &&
        tarpit_manager_.allow_tarpit()) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::CallOutboundLoop Enqueuing Trailing "
             "Metadata for tarpitting, stream_id="
          << stream->GetStreamId();
      StatusFlag tarpit_status = tarpit_manager_.StartTarpitTrailers(
          stream->GetStreamId(), std::move(metadata));
      if (GPR_UNLIKELY(!tarpit_status.ok())) {
        MaybeSpawnCloseTransport(Http2Status::Http2ConnectionError(
            Http2ErrorCode::kInternalError, "Failed to enqueue tarpit entry"));
        return absl::InternalError("Failed to enqueue tarpit entry");
      }
      return absl::OkStatus();
    }
    const absl::StatusOr<StreamWritabilityUpdate> enqueue_result =
        stream->EnqueueTrailingMetadata(std::move(metadata));
    if (GPR_UNLIKELY(!enqueue_result.ok())) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::CallOutboundLoop Failed to enqueue "
             "trailing metadata: "
          << enqueue_result.status();
      return enqueue_result.status();
    }
    GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::CallOutboundLoop "
                              "Enqueued Trailing Metadata";
    return MaybeAddStreamToWritableStreamList(std::move(stream),
                                              enqueue_result.value());
  };

  return GRPC_LATENT_SEE_PROMISE(
      "Ph2CallOutboundLoop",
      Seq(
          Map(HandleMetadataAndMessages(stream),
              [](absl::Status&& status) {
                GRPC_HTTP2_SERVER_DLOG
                    << "Http2ServerTransport::CallOutboundLoop "
                       "Completed initial metadata and messages with status: "
                    << status;
                return Empty{};
              }),
          [stream, send_trailing_metadata =
                       std::move(send_trailing_metadata)]() mutable {
            return Map(stream->GetCallInitiator().PullServerTrailingMetadata(),
                       [stream, send_trailing_metadata =
                                    std::move(send_trailing_metadata)](
                           ServerMetadataHandle&& metadata) mutable {
                         GRPC_HTTP2_SERVER_DLOG
                             << "Http2ServerTransport::CallOutboundLoop "
                                "Received Server Trailing Metadata";
                         if (metadata != nullptr) {
                           const grpc_status_code status =
                               metadata->get(GrpcStatusMetadata())
                                   .value_or(GRPC_STATUS_UNKNOWN);
                           const Slice* const error_slice =
                               metadata->get_pointer(GrpcMessageMetadata());
                           stream->SetFinalStatus(
                               status, (status != GRPC_STATUS_OK &&
                                        error_slice != nullptr)
                                           ? error_slice->as_string_view()
                                           : absl::string_view());
                         }
                         return send_trailing_metadata(std::move(metadata));
                       });
          },
          // Do not remove this no-op step. When a Seq step resolves, its
          // promise, along with everything it captures, is destroyed only when
          // the Seq moves on to the next step.
          // Without this step, the previous step's promise, which holds a ref
          // to `stream` through send_trailing_metadata, would stay alive until
          // the CallOutboundLoop participant is destroyed, which can race with
          // ~Http2ServerTransport. With this step, the stream ref is dropped as
          // soon as send_trailing_metadata resolves.
          [](absl::Status status) { return status; }));
}

std::optional<RefCountedPtr<Stream>> Http2ServerTransport::MakeStream(
    CallInitiator&& call_initiator, const uint32_t stream_id) {
  return MakeRefCounted<Stream>(call_initiator, flow_control_, stream_id,
                                settings_->peer().allow_true_binary_metadata());
}

// Based on CHTTP2's use of GetConnectionMaxConcurrentRequests in parsing.cc
void Http2ServerTransport::UpdateMaxConcurrentStreamsFromStreamQuota() {
  uint32_t current_open_streams = 0;
  {
    MutexLock lock(transport_mutex_);
    current_open_streams = GetActiveStreamCountLocked();
  }
  const uint32_t max_concurrent_streams =
      stream_quota_->GetConnectionMaxConcurrentRequests(current_open_streams);
  settings_->mutable_local().UpdateMaxConcurrentStreams(max_concurrent_streams);
}

Http2Status Http2ServerTransport::ValidateIncomingStream(
    const uint32_t stream_id) {
  // 1. Transport shutdown & closed checks.
  if (GPR_UNLIKELY(shutdown_tracker_.IsPartyShutdownInitiated())) {
    return Http2Status::Http2ConnectionError(Http2ErrorCode::kRefusedStream,
                                             "shutdown");
  }
  {
    MutexLock lock(transport_mutex_);
    if (GPR_UNLIKELY(shutdown_tracker_.IsShutdownInitiated(transport_mutex_))) {
      return Http2Status::Http2ConnectionError(Http2ErrorCode::kRefusedStream,
                                               "shutdown");
    }
    // 2. Concurrency & overload protection checks under mutex.
    const uint32_t max_concurrent_streams =
        settings_->acked().max_concurrent_streams();
    const uint32_t active_stream_count = GetActiveStreamCountLocked();
    if (GPR_UNLIKELY(active_stream_count >= max_concurrent_streams)) {
      GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ValidateIncomingStream "
                             << "Exceeded MAX_CONCURRENT_STREAMS ("
                             << max_concurrent_streams
                             << "), refusing stream_id=" << stream_id;
      return Http2Status::Http2StreamError(
          Http2ErrorCode::kRefusedStream,
          std::string(RFC9113::kMaxConcurrentStreamsExceeded));
    }
    if (GPR_UNLIKELY(max_concurrent_streams_overload_protection_ &&
                     read_context_.HasReceivedSettingsAck() &&
                     active_stream_count >=
                         settings_->local().max_concurrent_streams())) {
      GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ValidateIncomingStream "
                             << "Rejecting stream due to overload protection, "
                                "refusing stream_id="
                             << stream_id;
      return Http2Status::Http2StreamError(
          Http2ErrorCode::kRefusedStream,
          std::string(GrpcErrors::kRejectStreamOverload));
    }
  }

  // 3. High memory pressure check
  if (GPR_UNLIKELY(memory_owner_.RejectNewStreamsUnderHighMemoryPressure())) {
    memory_owner_.telemetry_storage()->Increment(
        ResourceQuotaDomain::kCallsRejected);
    GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ValidateIncomingStream "
                           << "Rejecting stream due to high memory pressure, "
                              "refusing stream_id="
                           << stream_id;
    return Http2Status::Http2StreamError(
        Http2ErrorCode::kEnhanceYourCalm,
        std::string(GrpcErrors::kTransportUnderHighMemoryPressure));
  }

  // 4. Settings-ACK stream check on ReadContext.
  // Based on CHTTP2's num_incoming_streams_before_settings_ack check in
  // parsing.cc:790.
  Http2Status first_settings_ack_status =
      read_context_.ValidateIncomingStreamBeforeSettingsAck(stream_id);
  if (GPR_UNLIKELY(!first_settings_ack_status.IsOk())) {
    return first_settings_ack_status;
  }

  // TODO(vidhikpatel) : [PH2][P2] : Adding RandomEarlyDetection for
  // stream rejection.

  // 5. All validation checks passed. Consume one unit of the pre-SETTINGS-ACK
  // stream limit.
  // Based on CHTTP2's --t->num_incoming_streams_before_settings_ack in
  // parsing.cc:811.
  read_context_.ConsumeIncomingStreamBeforeSettingsAck();
  last_accepted_stream_id_ = stream_id;
  return Http2Status::Ok();
}

RefCountedPtr<Arena> Http2ServerTransport::MakeStreamArena() {
  RefCountedPtr<Arena> arena = call_arena_allocator_->MakeArena();
  arena->SetContext<EventEngine>(event_engine_.get());
  if (IsCallTracerInTransportEnabled() && stats_plugin_group_ != nullptr) {
    stats_plugin_group_->AddServerCallTracers(arena.get(),
                                              /*additional_tracers=*/{});
  }
  // TODO(akshitpatel): [PH2][P1] : Remove this once OnFinalize is removed.
  if (IsPh2ServerEnabled() || IsPh2ClientServerEnabled()) {
    arena->SetContext<SynchronizedCallFinalInfo>(
        arena->New<SynchronizedCallFinalInfo>());
  }
  return arena;
}

Http2Status Http2ServerTransport::IncomingStream(
    ClientMetadataHandle&& metadata, const uint32_t stream_id) {
  GRPC_DCHECK(LookupStream(stream_id) == nullptr);

  CallInitiatorAndHandler call =
      MakeCallPair(std::move(metadata), MakeStreamArena());

  // TODO(akshitpatel) : [PH2][P2] : For the server side, MakeStream most likely
  // will not fail. Evaluate this.
  std::optional<RefCountedPtr<Stream>> result =
      MakeStream(std::move(call.initiator), stream_id);
  if (!result.has_value()) {
    return Http2Status::Http2StreamError(
        Http2ErrorCode::kInternalError,
        std::string(GrpcErrors::kStreamCreationFailed));
  }
  RefCountedPtr<Stream> stream = std::move(result.value());
  stream->AddIncomingBytes(read_context_.TakeIncomingMetadataStats());
  AddToStreamList(stream);
  UpdateMaxConcurrentStreamsFromStreamQuota();
  stream->SetInitialMetadataReceived();

  stream->GetCallInitiator().SpawnGuarded(
      "CallOutboundLoop",
      [self = RefAsSubclass<Http2ServerTransport>(), stream = std::move(stream),
       call_handler = std::move(call.handler)]() mutable {
        self->call_destination_->StartCall(std::move(call_handler));
        return Map(self->CallOutboundLoop(std::move(stream)),
                   [self](absl::Status status) { return status; });
      });
  return Http2Status::Ok();
}

void Http2ServerTransport::BeginCloseStream(
    RefCountedPtr<Stream> stream, const uint32_t reset_stream_error_code,
    absl::Status trailing_metadata_status, const bool tarpit,
    const bool override_tarpit, DebugLocation whence) {
  GRPC_DCHECK(!trailing_metadata_status.ok());
  GRPC_DCHECK(stream != nullptr);
  // Early return if the stream is already fully closed, or currently active in
  // the tarpit lifecycle (unless override_tarpit is true). If a stream is
  // already actively being tarpitted (IsTarpitActive), subsequent close
  // requests (e.g. concurrent cancellation or timeout) must be ignored so that
  // the ongoing tarpit delay is not interrupted.
  if (stream->IsStreamClosed() ||
      (!override_tarpit && stream->IsTarpitTimerActive())) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::BeginCloseStream early return for stream id: "
        << stream->GetStreamId()
        << " is_stream_closed=" << stream->IsStreamClosed()
        << " is_tarpit_active=" << stream->IsTarpitTimerActive()
        << " error_code=" << reset_stream_error_code
        << " Status=" << trailing_metadata_status << " tarpit=" << tarpit
        << " override_tarpit=" << override_tarpit
        << " location=" << whence.file() << ":" << whence.line();
    return;
  }

  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::BeginCloseStream for stream id: "
      << stream->GetStreamId() << " error_code=" << reset_stream_error_code
      << " Status=" << trailing_metadata_status << " tarpit=" << tarpit
      << " override_tarpit=" << override_tarpit << " location=" << whence.file()
      << ":" << whence.line();

  // If tarpitting is requested and enabled (and not overridden), delegate
  // stream close to the TarpitManager. Duplicate entries will be dropped by
  // MakeTarpitDrainLoop.
  if (!override_tarpit && tarpit && tarpit_manager_.allow_tarpit()) {
    StatusFlag tarpit_status = tarpit_manager_.RequestCloseStream(
        stream->GetStreamId(), reset_stream_error_code,
        std::move(trailing_metadata_status));
    if (GPR_UNLIKELY(!tarpit_status.ok())) {
      GRPC_UNUSED const absl::Status unused = HandleError(
          /*stream=*/nullptr,
          Http2Status::Http2ConnectionError(Http2ErrorCode::kInternalError,
                                            "Failed to enqueue tarpit entry"),
          whence);
    }
    return;
  }

  // Non-tarpit path (or post-expiration reset or override): enqueue RST_STREAM
  // frame to the peer immediately and transition call handler to
  // cancelled/closed state.
  EnqueueResetStreamFromTransportParty(stream, reset_stream_error_code);
  HandleStreamStateChange(
      *stream, stream->OnInitiateReset(std::move(trailing_metadata_status)));
}

void Http2ServerTransport::HandleStreamStateChange(
    Stream& stream, const StreamStateChange change) {
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::HandleStreamStateChange for stream id: "
      << stream.GetStreamId() << " change: " << change.DebugString();
  if (change.reads_became_closed) {
    // If a stream is closing for reads and was actively waiting for a
    // continuation frame, parse the buffered HEADER/CONTINUATION frames
    if (read_context_.IsWaitingForContinuationFrame() &&
        read_context_.GetStreamId() == stream.GetStreamId()) {
      Http2Status result = read_context_.ParseAndDiscardHeaders(
          SliceBuffer(), /*is_end_headers=*/false,
          /*original_status=*/Http2Status::Ok(),
          settings_->acked().max_header_list_size());
      if (result.GetType() == Http2Status::Http2ErrorType::kConnectionError) {
        GRPC_HTTP2_SERVER_DLOG
            << "Http2ServerTransport::HandleStreamStateChange (DiscardHeaders) "
               "for stream id: "
            << stream.GetStreamId()
            << " failed to partially process header : " << result.DebugString();
        GRPC_UNUSED absl::Status status =
            HandleError(/*stream=*/nullptr, std::move(result));
      }
    }
  }
  if (change.stream_became_closed) {
    CleanupStream(stream);
  }
}

void Http2ServerTransport::CleanupStream(Stream& stream) {
  bool should_close = false;
  {
    MutexLock lock(transport_mutex_);
    stream_list_.erase(stream.GetStreamId());
    // Close transport if graceful GOAWAY has been sent and there are no more
    // streams.
    if (goaway_manager_.IsFinalGracefulGoawaySent() && stream_list_.empty()) {
      should_close = true;
    }
  }
  // Subtract any positive announced window delta of closed stream from the
  // transport flow control.
  stream.GetStreamFlowControl().OnStreamClosed();

  if (should_close) {
    MaybeSpawnCloseTransport(Http2Status::AbslConnectionError(
        absl::StatusCode::kUnavailable, "Graceful shutdown complete."));
  }
  stream.RecordTransportLatency();
}

absl::Status Http2ServerTransport::UpdateAllStreamsWritability() {
  MutexLock lock(transport_mutex_);
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::UpdateAllStreamsWritability total streams: "
      << stream_list_.size();
  // This loop iterates over all active streams. For each stream this would
  // internally take a stream specific lock and update the stream writability.
  // This is not optimal but should be fine as this function is only called when
  // initial window size is increased which in theory should not be very
  // frequent.
  for (const auto& [stream_id, stream] : stream_list_) {
    StreamWritabilityUpdate update =
        stream->UpdateStreamWritability(GetStreamFlowControlTokens(
            stream->GetStreamFlowControl(), settings_->peer()));
    absl::Status status = MaybeAddStreamToWritableStreamList(stream, update);
    if (GPR_UNLIKELY(!status.ok())) {
      GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::"
                                "UpdateAllStreamsWritability failed for stream "
                             << stream_id << " with status " << status;
      return status;
    }
  }

  return absl::OkStatus();
}

//////////////////////////////////////////////////////////////////////////////
// Ping Keepalive and Goaway

void Http2ServerTransport::MaybeSpawnPingTimeout(
    std::optional<PingManager::PingTimeoutArgs> ping_timeout_args) {
  if (!ping_timeout_args.has_value()) {
    return;
  }
  SpawnGuardedTransportParty(
      "PingTimeout",
      [self = RefAsSubclass<Http2ServerTransport>(),
       ping_timeout_args = std::move(*ping_timeout_args)]() mutable {
        return self->ping_manager_->TimeoutPromise(
            std::move(ping_timeout_args));
      });
}
void Http2ServerTransport::MaybeSpawnDelayedPing(
    std::optional<Duration> delayed_ping_wait) {
  if (delayed_ping_wait.has_value()) {
    SpawnGuardedTransportParty(
        "DelayedPing", [self = RefAsSubclass<Http2ServerTransport>(),
                        wait = *delayed_ping_wait]() {
          GRPC_HTTP2_PING_LOG << "Scheduling delayed ping after wait=" << wait;
          return self->ping_manager_->DelayedPingPromise(wait);
        });
  }
}

absl::Status Http2ServerTransport::AckPing(const uint64_t opaque_data) {
  // It is possible that the PingRatePolicy may decide to not send a ping
  // request (in cases like the number of inflight pings is too high).
  // When this happens, it becomes important to ensure that if a ping ack
  // is received and there is an "important" outstanding ping request, we
  // should retry to send it out now.
  if (ping_manager_->AckPing(opaque_data)) {
    if (ping_manager_->ImportantPingRequested()) {
      return TriggerWriteCycle();
    }
  } else {
    GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::AckPing Unknown ping "
                              "response received for ping id="
                           << opaque_data;
  }

  return absl::OkStatus();
}

void Http2ServerTransport::MaybeSpawnKeepaliveLoop() {
  if (keepalive_manager_->IsKeepAliveLoopNeeded()) {
    SpawnGuardedTransportParty(
        "KeepaliveLoop", [self = RefAsSubclass<Http2ServerTransport>()]() {
          return self->keepalive_manager_->KeepaliveLoop();
        });
  }
}

void Http2ServerTransport::SpawnGracefulGoawayPromise(Slice&& debug_data) {
  event_engine_->Run([self = RefAsSubclass<Http2ServerTransport>(),
                      debug_data = std::move(debug_data)]() mutable {
    RefCountedPtr<Party> party = self->GetTransportPartyIfNotShutdown();
    ExecCtx exec_ctx;
    if (GPR_UNLIKELY(party == nullptr)) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::SpawnGracefulGoawayPromise: Transport is "
             "closed.";
    } else {
      self->SpawnGuarded(
          party, "GracefulGoaway",
          [self, debug_data = std::move(debug_data)]() mutable {
            GRPC_HTTP2_SERVER_DLOG
                << "Http2ServerTransport::SpawnGracefulGoawayPromise: "
                   "Initiated graceful GOAWAY";
            return self->UntilTransportClosed(
                Map(self->goaway_manager_.RequestGoaway(
                        Http2ErrorCode::kNoError, std::move(debug_data),
                        self->GetLastStreamId(), /*immediate=*/false),
                    [self](absl::Status status) {
                      bool should_close = false;
                      {
                        MutexLock lock(self->transport_mutex_);
                        if (self->GetActiveStreamCountLocked() == 0) {
                          should_close = true;
                        }
                      }
                      if (should_close) {
                        self->MaybeSpawnCloseTransport(
                            Http2Status::AbslConnectionError(
                                absl::StatusCode::kUnavailable,
                                "Graceful shutdown complete."));
                      }
                      return status;
                    }));
          });
    }
    // Cleanup with exec_ctx in scope.
    party.reset();
    self.reset();
  });
}

//////////////////////////////////////////////////////////////////////////////
// Tarpit

void Http2ServerTransport::ActOnTarpitEntries(
    std::vector<TarpitEntry>&& entries) {
  for (TarpitEntry& entry : entries) {
    GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::ActOnTarpitEntries "
                           << " DebugString=" << entry.DebugString();
    RefCountedPtr<Stream> stream = LookupStream(entry.GetStreamId());
    if (stream == nullptr || stream->IsStreamClosed()) {
      GRPC_HTTP2_SERVER_DLOG
          << "Http2ServerTransport::ActOnTarpitEntries ignoring expired entry "
             "for closed/reclaimed stream_id="
          << entry.GetStreamId();
      continue;
    }
    stream->SetTarpitCompleted();
    if (entry.IsOutgoingReset()) {
      std::optional<TarpitEntry::OutgoingResetPayload> reset =
          entry.TakeOutgoingResetPayload();
      GRPC_DCHECK(reset.has_value());
      BeginCloseStream(std::move(stream), reset->http2_error_code,
                       std::move(reset->trailing_metadata_status),
                       /*tarpit=*/false);
    } else if (entry.IsOutgoingTrailingMetadata()) {
      std::optional<TarpitEntry::OutgoingTrailingMetadataPayload> trailers =
          entry.TakeOutgoingTrailingMetadataPayload();
      GRPC_DCHECK(trailers.has_value());
      const absl::StatusOr<StreamWritabilityUpdate> enqueue_result =
          stream->EnqueueTrailingMetadata(std::move(trailers->metadata));
      if (GPR_LIKELY(enqueue_result.ok())) {
        GRPC_UNUSED const absl::Status status =
            MaybeAddStreamToWritableStreamList(std::move(stream),
                                               *enqueue_result);
      } else {
        HandleStreamStateChange(*stream,
                                stream->ForceClose(absl::InternalError(
                                    "Failed to enqueue trailing metadata")));
      }
    } else {
      GRPC_DCHECK(false)
          << "Http2ServerTransport::ActOnTarpitEntries unhandled tarpit entry "
             "type for stream_id="
          << entry.GetStreamId() << " entry=" << entry.DebugString();
    }
  }
}

auto Http2ServerTransport::MakeTarpitTimerLoop() {
  return Loop([this]() {
    return TrySeq(
        tarpit_manager_.WaitForTimerExpire(),
        [this]() {
          ActOnTarpitEntries(tarpit_manager_.OnTimerExpired());
          return absl::OkStatus();
        },
        []() -> LoopCtl<absl::Status> { return Continue(); });
  });
}

auto Http2ServerTransport::MakeTarpitDrainLoop() {
  return AllOk<absl::Status>(
      Loop([this]() {
        return Map(
            tarpit_manager_.NextMessage(),
            [this](auto&& result) -> LoopCtl<absl::Status> {
              if (GPR_UNLIKELY(!result.ok())) {
                return absl::CancelledError("Tarpit drain loop cancelled");
              }
              TarpitEntry msg = std::move(*result.value());
              const RefCountedPtr<Stream> stream =
                  LookupStream(msg.GetStreamId());
              if (GPR_UNLIKELY(stream == nullptr || stream->IsStreamClosed())) {
                GRPC_HTTP2_SERVER_DLOG
                    << "Http2ServerTransport::MakeTarpitDrainLoop ignoring "
                       "tarpit entry for already closed stream_id="
                    << msg.GetStreamId();
                return Continue();
              }
              if (GPR_UNLIKELY(stream->IsTarpitted())) {
                GRPC_HTTP2_SERVER_DLOG
                    << "Http2ServerTransport::MakeTarpitDrainLoop ignoring "
                       "duplicate tarpit entry for stream_id="
                    << msg.GetStreamId();
                return Continue();
              }
              GRPC_HTTP2_SERVER_DLOG
                  << "Http2ServerTransport::MakeTarpitDrainLoop enqueuing "
                     "tarpit entry for stream_id="
                  << msg.GetStreamId();

              HandleStreamStateChange(
                  *stream, tarpit_manager_.OnTarpit(
                               *stream, msg.GetCancellationStatus()));
              tarpit_manager_.AddToQueue(std::move(msg));
              return Continue();
            });
      }),
      MakeTarpitTimerLoop());
}

//////////////////////////////////////////////////////////////////////////////
// Error Path and Close Path

absl::Status Http2ServerTransport::HandleError(RefCountedPtr<Stream> stream,
                                               Http2Status status,
                                               DebugLocation whence) {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::HandleError for stream id="
                         << (stream != nullptr
                                 ? absl::StrCat(stream->GetStreamId())
                                 : "nullopt")
                         << " status=" << status.DebugString()
                         << " location=" << whence.file() << ":"
                         << whence.line();
  const Http2Status::Http2ErrorType error_type = status.GetType();
  GRPC_DCHECK(error_type != Http2Status::Http2ErrorType::kOk);

  if (error_type == Http2Status::Http2ErrorType::kConnectionError) {
    GRPC_DCHECK(stream == nullptr);
    absl::Status absl_status = status.GetAbslConnectionError();
    MaybeSpawnCloseTransport(std::move(status), whence);
    return absl_status;
  } else if (error_type == Http2Status::Http2ErrorType::kStreamError) {
    const uint32_t reset_stream_error_code =
        Http2ErrorCodeToFrameErrorCode(status.GetStreamErrorCode());
    if (stream != nullptr) {
      BeginCloseStream(std::move(stream), reset_stream_error_code,
                       status.GetAbslStreamError(), /*tarpit=*/true,
                       /*override_tarpit=*/false, whence);
    }
    return absl::OkStatus();
  }

  GPR_UNREACHABLE_CODE(return absl::InternalError("Invalid error type"));
}

void Http2ServerTransport::CloseAllActiveStreams(
    absl::flat_hash_map<uint32_t, RefCountedPtr<Stream>>&& stream_list,
    const Http2Status& http2_status, DebugLocation whence) {
  // Close all the streams that are still active on the transport.
  absl::flat_hash_map<uint32_t, RefCountedPtr<Stream>> stream_list_2;
  {
    MutexLock lock(transport_mutex_);
    stream_list_2 = std::move(stream_list_);
    stream_list_.clear();
  }

  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::CloseAllActiveStreams "
                            "Cleaning up call stacks";

  auto close_streams =
      [&](const absl::flat_hash_map<uint32_t, RefCountedPtr<Stream>>& list) {
        for (const auto& pair : list) {
          RefCountedPtr<Stream> stream = pair.second;
          BeginCloseStream(std::move(stream),
                           Http2ErrorCodeToFrameErrorCode(
                               http2_status.GetConnectionErrorCode()),
                           http2_status.GetAbslConnectionError(),
                           /*tarpit=*/false, /*override_tarpit=*/true, whence);
        }
      };

  close_streams(stream_list);    // Snapshot 1
  close_streams(stream_list_2);  // Snapshot 2
}

auto Http2ServerTransport::CloseTransportFactory(
    absl::flat_hash_map<uint32_t, RefCountedPtr<Stream>> stream_list,
    Http2Status http2_status, DebugLocation whence) {
  return [self = RefAsSubclass<Http2ServerTransport>(),
          stream_list = std::move(stream_list),
          http2_status = std::move(http2_status), whence]() mutable {
    self->shutdown_tracker_.InitiatePartyShutdown();
    self->security_frame_handler_->OnTransportClosed();

    self->tarpit_manager_.Shutdown();
    self->CloseAllActiveStreams(std::move(stream_list), http2_status, whence);

    return AssertResultType<Empty>(Map(
        If(
            self->is_multiplexer_loop_spawned_,
            [&self, &http2_status]() {
              // Race the GOAWAY write against kGoawaySendTimeoutSeconds so
              // a stuck write cannot delay the close forever.
              return Race(
                  AssertResultType<absl::Status>(
                      self->goaway_manager_.RequestGoaway(
                          http2_status.GetConnectionErrorCode(),
                          Slice::FromCopiedString(std::string(
                              http2_status.GetAbslConnectionError().message())),
                          self->GetLastStreamId(), /*immediate=*/true)),
                  Sleep(Duration::Seconds(kGoawaySendTimeoutSeconds)));
            },
            []() {
              // MultiplexerLoop was never spawned. No GOAWAY can be written.
              GRPC_HTTP2_SERVER_DLOG
                  << "Http2ServerTransport::CloseTransportFactory "
                     "MultiplexerLoop not spawned. Closing immediately.";
              return Immediate(absl::OkStatus());
            }),
        [self](absl::Status) mutable {
          self->CloseTransport();
          return Empty{};
        }));
  };
}

void Http2ServerTransport::MaybeSpawnCloseTransport(Http2Status http2_status,
                                                    DebugLocation whence) {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::MaybeSpawnCloseTransport "
                            "status="
                         << http2_status.DebugString()
                         << " location=" << whence.file() << ":"
                         << whence.line();

  ReleasableMutexLock lock(transport_mutex_);
  if (shutdown_tracker_.IsShutdownInitiated(transport_mutex_)) {
    lock.Release();
    return;
  }
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::MaybeSpawnCloseTransport "
                            "Initiating transport close";
  shutdown_tracker_.InitiateShutdown(transport_mutex_);
  absl::flat_hash_map<uint32_t, RefCountedPtr<Stream>> stream_list =
      std::move(stream_list_);
  stream_list_.clear();
  ReportDisconnectionLocked(
      GRPC_CHANNEL_SHUTDOWN, http2_status.GetAbslConnectionError(), {},
      absl::StrCat("Transport closed: ", http2_status.DebugString()).c_str());
  lock.Release();

  SpawnInfallibleTransportParty(
      "CloseTransport", CloseTransportFactory(std::move(stream_list),
                                              std::move(http2_status), whence));
}

void Http2ServerTransport::CloseTransport() {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::CloseTransport";

  shutdown_tracker_.MarkShutdownComplete();
  settings_->HandleTransportShutdown(event_engine_.get());

  if (on_close_callback_ != nullptr) {
    event_engine_->Run(
        [on_close_callback = std::move(on_close_callback_)]() mutable {
          ExecCtx exec_ctx;
          on_close_callback();
          // Destroy callback while ExecCtx is in scope.
          on_close_callback = nullptr;
        });
  }

  transport_party_.reset();
}

//////////////////////////////////////////////////////////////////////////////
// Misc Transport Stuff

void Http2ServerTransport::ReportDisconnection(
    const grpc_connectivity_state state, const absl::Status& status,
    StateWatcher::DisconnectInfo disconnect_info, const char* reason) {
  MutexLock lock(transport_mutex_);
  ReportDisconnectionLocked(state, status, disconnect_info, reason);
}

void Http2ServerTransport::ReportDisconnectionLocked(
    const grpc_connectivity_state state, const absl::Status& status,
    StateWatcher::DisconnectInfo disconnect_info, const char* reason) {
  GRPC_HTTP2_SERVER_DLOG
      << "Http2ServerTransport::ReportDisconnectionLocked status="
      << status.ToString() << "; reason=" << reason;
  state_tracker_.SetState(state, status, reason);
  NotifyStateWatcherOnDisconnectLocked(status, disconnect_info);
}

void Http2ServerTransport::ReadChannelArgs(const ChannelArgs& channel_args,
                                           TransportChannelArgs& args) {
  http2::ReadChannelArgs(channel_args, args, settings_->mutable_local(),
                         flow_control_,
                         /*is_client=*/kIsClient);

  // Assign the channel args to the member variables.
  keepalive_time_ = args.keepalive_time;
  read_context_.set_soft_limit(args.max_header_list_size_soft_limit);
  read_context_.SetNumIncomingStreamsBeforeSettingsAck(
      settings_->local().max_concurrent_streams());
  keepalive_permit_without_calls_ = args.keepalive_permit_without_calls;
  test_only_ack_pings_ = args.test_only_ack_pings;
  max_concurrent_streams_overload_protection_ =
      args.max_concurrent_streams_overload_protection;

  settings_->SetSettingsTimeout(args.settings_timeout);
  if (args.max_usable_hpack_table_size >= 0) {
    encoder_.SetMaxUsableSize(args.max_usable_hpack_table_size);
  }
}

//////////////////////////////////////////////////////////////////////////////
// Inner Classes and Structs

std::unique_ptr<PingInterface>
Http2ServerTransport::PingSystemInterfaceImpl::Make(
    Http2ServerTransport* transport) {
  return std::make_unique<PingSystemInterfaceImpl>(
      PingSystemInterfaceImpl(transport));
}

absl::Status Http2ServerTransport::PingSystemInterfaceImpl::TriggerWrite() {
  return transport_->TriggerWriteCycle();
}

Promise<absl::Status>
Http2ServerTransport::PingSystemInterfaceImpl::PingTimeout() {
  // TODO(akshitpatel) : [PH2][P2] : The error code here has been chosen
  // based on CHTTP2's usage of GRPC_STATUS_UNAVAILABLE (which corresponds
  // to kRefusedStream). However looking at RFC9113, definition of
  // kRefusedStream doesn't seem to fit this case. We should revisit this
  // and update the error code.
  return Immediate(transport_->HandleError(
      nullptr,
      Http2Status::Http2ConnectionError(Http2ErrorCode::kRefusedStream,
                                        GRPC_CHTTP2_PING_TIMEOUT_STR)));
}

std::unique_ptr<KeepAliveInterface>
Http2ServerTransport::KeepAliveInterfaceImpl::Make(
    Http2ServerTransport* transport) {
  return std::make_unique<KeepAliveInterfaceImpl>(
      KeepAliveInterfaceImpl(transport));
}

Promise<absl::Status>
Http2ServerTransport::KeepAliveInterfaceImpl::SendPingAndWaitForAck() {
  return TrySeq(
      [transport = transport_] { return transport->TriggerWriteCycle(); },
      [transport = transport_] { return transport->WaitForPingAck(); });
}

Promise<absl::Status>
Http2ServerTransport::KeepAliveInterfaceImpl::OnKeepAliveTimeout() {
  GRPC_HTTP2_SERVER_DLOG
      << "KeepAliveInterfaceImpl::OnKeepAliveTimeout triggered";
  // TODO(akshitpatel) : [PH2][P2] : The error code here has been chosen
  // based on CHTTP2's usage of GRPC_STATUS_UNAVAILABLE (which corresponds
  // to kRefusedStream). However looking at RFC9113, definition of
  // kRefusedStream doesn't seem to fit this case. We should revisit this
  // and update the error code.
  return Immediate(transport_->HandleError(
      nullptr,
      Http2Status::Http2ConnectionError(Http2ErrorCode::kRefusedStream,
                                        GRPC_CHTTP2_KEEPALIVE_TIMEOUT_STR)));
}

bool Http2ServerTransport::KeepAliveInterfaceImpl::NeedToSendKeepAlivePing() {
  bool need_to_send_ping = false;
  {
    MutexLock lock(transport_->transport_mutex_);
    need_to_send_ping = (transport_->keepalive_permit_without_calls_ ||
                         transport_->GetActiveStreamCountLocked() > 0);
  }
  return need_to_send_ping;
}

std::unique_ptr<GoawayInterface>
Http2ServerTransport::GoawayInterfaceImpl::Make(
    Http2ServerTransport* transport) {
  return std::make_unique<GoawayInterfaceImpl>(GoawayInterfaceImpl(transport));
}

uint32_t Http2ServerTransport::GoawayInterfaceImpl::GetLastAcceptedStreamId() {
  return transport_->last_accepted_stream_id_;
}

//////////////////////////////////////////////////////////////////////////////
// Constructor, Destructor etc.

Http2ServerTransport::Http2ServerTransport(
    PromiseEndpoint endpoint, const ChannelArgs& channel_args,
    std::shared_ptr<EventEngine> event_engine,
    absl::AnyInvocable<void(absl::StatusOr<uint32_t>)> on_receive_settings,
    absl::AnyInvocable<void()> on_close_callback)
    : channelz::DataSource(http2::CreateChannelzSocketNode(
          endpoint.GetEventEngineEndpoint(), channel_args)),
      event_engine_(std::move(event_engine)),
      endpoint_(std::move(endpoint)),
      settings_(MakeRefCounted<SettingsPromiseManager>(
          kIsClient, std::move(on_receive_settings))),
      on_close_callback_(std::move(on_close_callback)),
      is_goaway_received_(false),
      should_reset_ping_clock_(false),
      max_concurrent_streams_overload_protection_(false),
      http2_transport_stats_(channel_args),
      read_context_(MaxNewStreamsPerRead(channel_args), endpoint_, kIsClient,
                    GetMaxSecurityFrameSize(channel_args),
                    GetPingOnRstStreamPercent(channel_args, kIsClient),
                    http2_transport_stats_),
      transport_write_context_(kIsClient),
      last_incoming_stream_id_(0u),
      last_accepted_stream_id_(0u),
      ping_manager_(std::nullopt),
      keepalive_manager_(std::nullopt),
      goaway_manager_(GoawayInterfaceImpl::Make(this)),
      memory_owner_(channel_args.GetObject<ResourceQuota>()
                        ->memory_quota()
                        ->CreateMemoryOwner()),
      call_arena_allocator_(MakeRefCounted<CallArenaAllocator>(
          channel_args.GetObject<ResourceQuota>()
              ->memory_quota()
              ->CreateMemoryAllocator("http2_server"),
          kInitialCallArenaSize)),
      stream_quota_(channel_args.GetObject<ResourceQuota>()->stream_quota()),
      flow_control_(
          /*peer_name=*/read_context_.peer_string().as_string_view(),
          channel_args.GetBool(GRPC_ARG_HTTP2_BDP_PROBE).value_or(true),
          &memory_owner_),
      security_frame_handler_(MakeRefCounted<SecurityFrameHandler>()),
      ztrace_collector_(std::make_shared<PromiseHttp2ZTraceCollector>()),
      tarpit_manager_(channel_args),
      stats_plugin_group_(
          channel_args
              .GetObjectRef<GlobalStatsPluginRegistry::StatsPluginGroup>()) {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport Constructor Begin";

  // Initialize the general party and write party.
  RefCountedPtr<Arena> party_arena = SimpleArenaAllocator(0)->MakeArena();
  party_arena->SetContext<EventEngine>(event_engine_.get());
  transport_party_ = Party::Make(std::move(party_arena));

  InitLocalSettings(settings_->mutable_local(), /*is_client=*/kIsClient);
  TransportChannelArgs args;
  ReadChannelArgs(channel_args, args);
  const auto* handshake_result =
      channel_args.GetObject<Http2SettingsHandshakeResult>();
  if (handshake_result != nullptr) {
    settings_->InitFromHandshake(handshake_result->settings(),
                                 handshake_result->settings_sent_time());
    flow_control_.InitFromHandshake(
        handshake_result->settings().local(),
        handshake_result->initial_window_update_sent());
    http2_transport_stats_.RecordSettingsWrites();
    EnforceLatestIncomingSettings();
    transport_write_context_.SetFirstWriteCompleted();
  }

  ping_manager_.emplace(channel_args, kIsClient, args.ping_timeout,
                        PingSystemInterfaceImpl::Make(this), event_engine_);

  // The keepalive loop is only spawned if the keepalive time is not infinity.
  keepalive_manager_.emplace(
      KeepAliveInterfaceImpl::Make(this),
      ((args.keepalive_timeout < args.ping_timeout) ? args.keepalive_timeout
                                                    : Duration::Infinity()),
      args.keepalive_time);

  GRPC_DCHECK(ping_manager_.has_value());
  GRPC_DCHECK(keepalive_manager_.has_value());
  SourceConstructed();

  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport Constructor End";
}

Http2ServerTransport::~Http2ServerTransport() {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport Destructor Begin";
  // GRPC_DCHECK(stream_list_.empty());
  // GRPC_DCHECK(transport_party_ == nullptr);
  // memory_owner_.Reset();

  // TODO(akshitpatel) : [PH2][P0][Close] : Remove call to
  // HandleTransportShutdown() from here and plumb CloseTransport() correctly.
  settings_->HandleTransportShutdown(event_engine_.get());
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport Destructor End";
}

//////////////////////////////////////////////////////////////////////////////
// Transport Functions

void Http2ServerTransport::SetCallDestination(
    RefCountedPtr<UnstartedCallDestination> unstarted_call_destination) {
  // This is called once in the lifetime of the transport.
  GRPC_CHECK(call_destination_ == nullptr);
  GRPC_CHECK(unstarted_call_destination != nullptr);
  call_destination_ = std::move(unstarted_call_destination);
  InitializeAndSpawnTransportLoops();
}

// PerformOp() can be invoked on any thread. So all processing in this function
// must be synchronous and must not block. Any work that may block or run the
// transport party must be deferred off the caller's thread (e.g.
// SpawnGracefulGoawayPromise() hops to the EventEngine).
void Http2ServerTransport::PerformOp(grpc_transport_op* op) {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport PerformOp Begin";
  bool did_stuff = false;
  if (op->start_connectivity_watch != nullptr) {
    StartConnectivityWatch(op->start_connectivity_watch_state,
                           std::move(op->start_connectivity_watch));
    did_stuff = true;
  }
  if (op->stop_connectivity_watch != nullptr) {
    StopConnectivityWatch(op->stop_connectivity_watch);
    did_stuff = true;
  }
  if (!op->disconnect_with_error.ok()) {
    MaybeSpawnCloseTransport(Http2Status::Http2ConnectionError(
        AbslStatusCodeToErrorCode(op->disconnect_with_error.code()),
        std::string(op->disconnect_with_error.message())));
    did_stuff = true;
  }
  // We always consider this case as a graceful shutdown.
  if (!op->goaway_error.ok()) {
    GRPC_HTTP2_SERVER_DLOG << "GracefulGoaway triggered with error: "
                           << op->goaway_error;
    SpawnGracefulGoawayPromise(
        Slice::FromCopiedString(op->goaway_error.message()));
    did_stuff = true;
  }
  GRPC_DCHECK(did_stuff) << "Unimplemented transport perform op ";

  ExecCtx::Run(DEBUG_LOCATION, op->on_consumed, absl::OkStatus());

  // TODO(tjagtap) : [PH2][P2] : Consider either not using a transport level
  // lock, or making this run on the Transport party - whatever is better.
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport PerformOp End";
}

void Http2ServerTransport::Orphan() {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::Orphan Begin";
  SourceDestructing();
  MaybeSpawnCloseTransport(
      ToHttpOkOrConnError(absl::UnavailableError("Orphaned")));
  Unref();
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::Orphan End";
}

void Http2ServerTransport::MaybeInitializeSecurityFrameHandler() {
  EventEngine::Endpoint* const endpoint =
      endpoint_.GetEventEngineEndpoint().get();
  const SecurityFrameHandler::EndpointExtensionState state =
      security_frame_handler_->Initialize(endpoint, event_engine_);
  if (state.is_set) {
    SpawnInfallibleTransportParty("SecurityFrameLoop",
                                  UntilTransportClosed(SecurityFrameLoop()));
  }
}

void Http2ServerTransport::SpawnTransportLoops() {
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::SpawnTransportLoops Begin";
  if (shutdown_tracker_.IsPartyShutdownInitiated()) {
    return;
  }
  MaybeSpawnKeepaliveLoop();

  if (!TriggerWriteCycleOrHandleError()) {
    return;
  }
  if (!transport_write_context_.IsFirstWrite() &&
      settings_->IsSecurityFrameExpected()) {
    MaybeInitializeSecurityFrameHandler();
  }
  // For Client, write happens before read. So MultiplexerLoop is spawned first.
  // ReadLoop is spawned after the first write.
  // For Server, read happens before write. So ReadLoop is spawned first.
  SpawnReadLoop();
  MaybeSpawnWaitForSettingsTimeout();
  GRPC_DCHECK(!is_multiplexer_loop_spawned_);
  SpawnGuardedTransportParty("MultiplexerLoop",
                             UntilTransportClosed(MultiplexerLoop()));
  is_multiplexer_loop_spawned_ = true;
  if (tarpit_manager_.allow_tarpit()) {
    SpawnGuardedTransportParty("TarpitDrainLoop",
                               UntilTransportClosed(MakeTarpitDrainLoop()));
  }
  if (flow_control_.bdp_probe()) {
    SpawnGuardedTransportParty("BdpLoop", UntilTransportClosed(BdpLoop()));
  }
  GRPC_HTTP2_SERVER_DLOG << "Http2ServerTransport::SpawnTransportLoops End";
}

void Http2ServerTransport::InitializeAndSpawnTransportLoops() {
  RefCountedPtr<Party> party = GetTransportPartyIfNotShutdown();
  if (GPR_UNLIKELY(party == nullptr)) {
    GRPC_HTTP2_SERVER_DLOG
        << "Http2ServerTransport::InitializeAndSpawnTransportLoops: Transport "
           "is closed.";
    return;
  }
  SpawnGuarded(
      party, "SpawnTransportLoops",
      [self = RefAsSubclass<Http2ServerTransport>()]() {
        return self->UntilTransportClosed(If(
            // Must be a lambda (promise) rather than a bool so that If() defers
            // constructing either branch until after UntilTransportClosed()
            // checks that the transport has not already closed. With a bool
            // condition, If<bool, ...> eagerly invokes the chosen branch
            // factory in its constructor before Race() polls
            // WaitShutdownComplete(), which would call SpawnTransportLoops() or
            // EndpointReadSlice() on an already-closed transport.
            [self]() -> Poll<bool> {
              return !self->transport_write_context_.IsFirstWrite();
            },
            [self]() {
              self->SpawnTransportLoops();
              return Immediate(absl::OkStatus());
            },
            [self]() {
              return Map(
                  self->EndpointReadSlice(GRPC_CHTTP2_CLIENT_CONNECT_STRLEN),
                  [self](absl::StatusOr<Slice> status) -> absl::Status {
                    Http2Status result =
                        ValidateIncomingConnectionPreface(status);
                    if (!result.IsOk()) {
                      return self->HandleError(nullptr, std::move(result));
                    }
                    self->SpawnTransportLoops();
                    return absl::OkStatus();
                  });
            }));
      });
}

}  // namespace http2
}  // namespace grpc_core

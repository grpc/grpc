//
//
// Copyright 2025 gRPC authors.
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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_READ_CONTEXT_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_READ_CONTEXT_H

#include <grpc/support/port_platform.h>

#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#include "src/core/call/metadata_info.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/header_assembler.h"
#include "src/core/ext/transport/chttp2/transport/hpack_parser.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport_stats.h"
#include "src/core/ext/transport/chttp2/transport/stream.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/transport/call_final_info.h"
#include "src/core/lib/transport/promise_endpoint.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/shared_bit_gen.h"
#include "absl/log/log.h"
#include "absl/random/distributions.h"
#include "absl/strings/str_cat.h"

namespace grpc_core {
namespace http2 {
constexpr uint32_t kCurrentCycleMaxResetStreams = 1024u;
constexpr uint32_t kCurrentCycleMaxSecurityFrames = 64u;

inline bool ShouldSendPingOnRstStream(
    const uint8_t ping_on_rst_stream_percent) {
  return absl::Bernoulli(SharedBitGen(), ping_on_rst_stream_percent / 100.0);
}

class ReadLoopPauseRestart {
 public:
  ReadLoopPauseRestart() = default;
  ReadLoopPauseRestart(const ReadLoopPauseRestart&) = delete;
  ReadLoopPauseRestart& operator=(const ReadLoopPauseRestart&) = delete;
  ReadLoopPauseRestart(ReadLoopPauseRestart&&) = delete;
  ReadLoopPauseRestart& operator=(ReadLoopPauseRestart&&) = delete;

  // Signals that the ReadLoop should pause. If it's already paused, this is a
  // no-op.
  void SetPauseReadLoop() { should_pause_read_loop_ = true; }

  // If SetPauseReadLoop() was called, this returns Pending and
  // registers a waker that will be woken by WakeReadLoop().
  // If the ReadLoop does not need to be paused, this returns OkStatus.
  // This should be polled by the ReadLoop to yield control when requested.
  Poll<absl::Status> MaybePauseReadLoop() {
    if (should_pause_read_loop_) {
      read_loop_waker_ = GetContext<Activity>()->MakeNonOwningWaker();
      return Pending{};
    }
    return absl::OkStatus();
  }

  // If SetPauseReadLoop() was called, resumes ReadLoop by waking it up.
  // This will cause a wakeup ONLY if the loop was paused because of
  // MaybePauseReadLoop(). If the ReadLoop was paused due to other
  // endpoint.Read(), this wakeup will not happen.
  void ResumeReadLoopIfPaused() {
    if (should_pause_read_loop_) {
      should_pause_read_loop_ = false;
      read_loop_waker_.Wakeup();
    }
  }

  bool TestOnlyCheckCounters(const bool should_pause) const {
    return should_pause_read_loop_ == should_pause;
  }

  std::string DebugString() const {
    return absl::StrCat("{ should_pause_read_loop : ",
                        should_pause_read_loop_ ? "true }" : "false }");
  }

 private:
  bool should_pause_read_loop_ = false;
  Waker read_loop_waker_;
};

class IncomingMetadataState {
  // Manages transport-wide state for incoming HEADERS and CONTINUATION frames.
  // RFC 9113 (Section 6.10) requires that if a HEADERS frame does not have
  // END_HEADERS set, it must be followed by a contiguous sequence of
  // CONTINUATION frames for the same stream, ending with END_HEADERS. No other
  // frame types or frames for other streams may be interleaved during this
  // sequence. This constraint makes tracking header sequence state a
  // transport-level concern, as only one stream can be receiving headers at
  // a time. This class is distinct from HeaderAssembler, which buffers header
  // payloads on a per-stream basis.
 public:
  IncomingMetadataState() = default;
  IncomingMetadataState(const IncomingMetadataState&) = delete;
  IncomingMetadataState& operator=(const IncomingMetadataState&) = delete;
  IncomingMetadataState(IncomingMetadataState&&) = delete;
  IncomingMetadataState& operator=(IncomingMetadataState&&) = delete;

  // Called when a HEADER frame is received.
  void UpdateState(const Http2HeaderFrame& frame) {
    GRPC_CHECK(!metadata_in_progress_);
    metadata_in_progress_ = !frame.end_headers;
    stream_id_ = frame.stream_id;
    end_stream_ = frame.end_stream;
    incoming_metadata_stats_ = {/*framing_bytes=*/kFrameHeaderSize,
                                /*data_bytes=*/0u,
                                /*header_bytes=*/frame.payload.Length()};
  }

  // Called when a CONTINUATION frame is received.
  void UpdateState(const Http2ContinuationFrame& frame) {
    GRPC_CHECK(metadata_in_progress_);
    GRPC_CHECK_EQ(frame.stream_id, stream_id_);
    metadata_in_progress_ = !frame.end_headers;
    incoming_metadata_stats_.framing_bytes += kFrameHeaderSize;
    incoming_metadata_stats_.header_bytes += frame.payload.Length();
  }

  // Returns and resets the accumulated framing and HPACK header byte stats for
  // the incoming HEADERS/CONTINUATION block to prevent accidental
  // double-counting.
  grpc_transport_one_way_stats TakeIncomingMetadataStats() {
    return std::exchange(incoming_metadata_stats_, {});
  }

  // Returns true if we are in the middle of receiving a header block
  // (i.e., HEADERS without END_HEADERS was received, and we are waiting for
  // CONTINUATION frames).
  bool IsWaitingForContinuationFrame() const { return metadata_in_progress_; }

  // Returns true if end_stream was set in the received header.
  bool HeaderHasEndStream() const { return end_stream_; }

  // Returns stream id of stream for which headers are being received.
  uint32_t GetStreamId() const { return stream_id_; }

  void SetIsDiscardingIncomingStream(const bool is_discarding) {
    is_discarding_incoming_stream_ = is_discarding;
  }

  // Set to true when:
  // 1. A header frame or continuation frame causes a STREAM_ERROR.
  // 2. The frame that caused the error did not have the END_HEADERS flag set.

  // This ensures that subsequent CONTINUATION frames are safely parsed and
  // discarded while keeping the HPACK table in sync. This function should be
  // called each time a CONTINUATION frame is received.

  // Returns true if the transport is actively discarding incoming
  // CONTINUATION frames after a HEADERS frame was rejected, while continuing
  // to decode their payload to keep the HPACK dynamic table in sync.
  bool IsDiscardingIncomingStream() const {
    return is_discarding_incoming_stream_;
  }

  // A gRPC server is permitted to send both initial metadata and trailing
  // metadata where initial metadata is optional.
  // A gRPC C++ client is permitted to send only initial metadata.
  // However, other gRPC Client implementations may send trailing metadata too.
  // So we allow only a maximum of 2 metadata per streams.
  bool DidReceiveDuplicateMetadata(
      const bool did_receive_initial_metadata,
      const bool did_receive_trailing_metadata) const {
    const bool is_duplicate_initial_metadata =
        !end_stream_ && did_receive_initial_metadata;
    const bool is_duplicate_trailing_metadata =
        end_stream_ && did_receive_trailing_metadata;
    return is_duplicate_initial_metadata || is_duplicate_trailing_metadata;
  }

  std::string DebugString() const {
    return absl::StrCat(
        "{ incoming_header_in_progress : ",
        metadata_in_progress_ ? "true" : "false",
        ", incoming_header_end_stream : ", end_stream_ ? "true" : "false",
        ", incoming_header_stream_id : ", stream_id_,
        ", is_discarding_incoming_stream_ : ",
        is_discarding_incoming_stream_ ? "true" : "false", "}");
  }

 private:
  bool metadata_in_progress_ = false;
  bool end_stream_ = false;
  // Indicates whether incoming CONTINUATION frames should have their payloads
  // discarded after a HEADERS frame was rejected, while still feeding the
  // payload through the HPACK decoder to maintain dynamic table
  // synchronization.
  bool is_discarding_incoming_stream_ = false;
  uint32_t stream_id_ = 0;
  grpc_transport_one_way_stats incoming_metadata_stats_;
};

struct ShouldSendPing {
  bool should_send_ping_on_rst_stream = false;
};

class ReadContext {
 public:
  explicit ReadContext(const uint32_t max_new_streams_per_read_cycle,
                       const PromiseEndpoint& endpoint, const bool is_client,
                       const uint32_t max_security_frame_size,
                       const uint8_t ping_on_rst_stream_percent,
                       const Http2TransportStats& http2_transport_stats)
      : max_new_streams_per_read_cycle_(max_new_streams_per_read_cycle),
        peer_string_(GetPeerString(endpoint)),
        local_address_string_(GetLocalAddressString(endpoint)),
        is_client_(is_client),
        ping_on_rst_stream_percent_(ping_on_rst_stream_percent),
        max_security_frame_size_(max_security_frame_size),
        header_assembler_(is_client) {
    GRPC_DCHECK(max_new_streams_per_read_cycle > 0u)
        << "0 is invalid, because we will never be able to create a stream.";
    parser_.hpack_table()->SetHttp2StatsCollector(
        http2_transport_stats.GetStatsCollector());
  }
  ~ReadContext() = default;

  ReadContext(ReadContext&& rvalue) = delete;
  ReadContext& operator=(ReadContext&& rvalue) = delete;
  ReadContext(const ReadContext&) = delete;
  ReadContext& operator=(const ReadContext&) = delete;

  //////////////////////////////////////////////////////////////////////////////
  // Peer String management.

  Slice peer_string() const { return peer_string_.Ref(); }
  Slice local_address_string() const { return local_address_string_.Ref(); }

  //////////////////////////////////////////////////////////////////////////////
  // HPack Parser Parsing and Management.

  void set_soft_limit(uint32_t limit) {
    max_header_list_size_soft_limit_ = limit;
  }
  uint32_t soft_limit() const { return max_header_list_size_soft_limit_; }

  uint32_t max_new_streams_per_read_cycle() const {
    return max_new_streams_per_read_cycle_;
  }

  HPackParser& parser() { return parser_; }
  HeaderAssembler& header_assembler() { return header_assembler_; }

  void SetMaxHeaderTableSize(const uint32_t size) {
    parser_.hpack_table()->SetMaxBytes(size);
  }

  // This function is used to partially process a HEADER or CONTINUATION frame.
  // `PARTIAL PROCESSING` means reading the payload of a HEADER or CONTINUATION
  // and processing it with the HPACK decoder, and then discarding the payload.
  // This is done to keep the transports HPACK parser in sync with peers HPACK.
  // Scenarios where 'partial processing' is used when we receive a HEADER or
  // CONTINUATION frames when a stream is closed, or there is a Stream Error. We
  // do not do partial processing for Connection Errors because the Transport
  // will be destroyed soon after.
  Http2Status ParseAndDiscardHeaders(
      SliceBuffer&& buffer, const bool is_end_headers,
      Http2Status&& original_status,
      const uint32_t max_header_list_size_hard_limit) {
    const HeaderAssembler::ParseHeaderArgs args{
        /*is_initial_metadata=*/!metadata_state_.HeaderHasEndStream(),
        /*is_end_headers=*/is_end_headers,
        /*is_client=*/is_client_,
        /*max_header_list_size_soft_limit=*/
        max_header_list_size_soft_limit_,
        /*max_header_list_size_hard_limit=*/max_header_list_size_hard_limit,
        /*stream_id=*/metadata_state_.GetStreamId(),
        /*call_tracer=*/nullptr,
    };
    GRPC_HTTP2_COMMON_DLOG << "ParseAndDiscardHeaders buffer size: "
                           << buffer.Length() << " args: " << args.DebugString()
                           << " stream_id: " << metadata_state_.GetStreamId()
                           << " original_status: "
                           << original_status.DebugString();

    // Parse any data in the header assembler buffer
    Http2Status result = header_assembler_.ParseAndDiscardHeaders(
        parser_, args.is_initial_metadata, args.max_header_list_size_soft_limit,
        args.max_header_list_size_hard_limit);
    if (!result.IsOk()) {
      GRPC_DCHECK(result.GetType() ==
                  Http2Status::Http2ErrorType::kConnectionError);
      LOG(ERROR) << "Connection Error: " << result;
      return result;
    }

    if (buffer.Length() == 0) {
      return std::move(original_status);
    }

    Http2Status status = HeaderAssembler::ParseHeader(
        parser_, std::move(buffer), /*grpc_metadata_batch=*/nullptr, args);

    return (status.IsOk()) ? std::move(original_status) : std::move(status);
  }

  //////////////////////////////////////////////////////////////////////////////
  // Incoming Header and Continuation State

  // Client : For a client, the last_stream_id is the last stream that is sent
  // by the Client.
  // Server : For a server, the last_stream_id is the last known stream that is
  // received by the Server.
  Http2Status ValidateHeader(const uint32_t max_frame_size_setting,
                             const Http2FrameHeader& current_frame_header,
                             const uint32_t last_stream_id,
                             const bool is_first_settings_processed) {
    GRPC_HTTP2_COMMON_DLOG << "ReadContext::ValidateHeader "
                           << current_frame_header.ToString();
    Http2Status status = ValidateFrameHeader(
        /*max_frame_size_setting=*/max_frame_size_setting,
        /*incoming_header_in_progress=*/
        metadata_state_.IsWaitingForContinuationFrame(),
        /*incoming_header_stream_id=*/metadata_state_.GetStreamId(),
        /*current_frame_header=*/current_frame_header,
        /*last_stream_id=*/last_stream_id,
        /*is_client=*/is_client_,
        /*is_first_settings_processed=*/is_first_settings_processed,
        /*tracker=*/tracker_,
        /*max_security_frame_size=*/max_security_frame_size_);
    if (GPR_UNLIKELY(!status.IsOk())) {
      return status;
    }
    if (GPR_UNLIKELY(current_frame_header.type == kSecurityFrameType)) {
      ++current_cycle_num_security_frames_;
      if (GPR_UNLIKELY(current_cycle_num_security_frames_ >
                       kCurrentCycleMaxSecurityFrames)) {
        GRPC_HTTP2_COMMON_DLOG
            << "ReadContext::ValidateHeader Too many security frames in "
               "current read cycle: "
            << current_cycle_num_security_frames_;
        return Http2Status::Http2ConnectionError(
            Http2ErrorCode::kEnhanceYourCalm,
            std::string(GrpcErrors::kTooManySecurityFrames));
      }
    }
    return status;
  }

  // Called when we are closing a stream.
  void OnResetFrameEnqueued(const uint32_t reset_stream_error_code) {
    if (reset_stream_error_code != 0u) {
      IncrementInducedFrames();
    }
  }
  void OnSettingsFrameReceived() { IncrementInducedFrames(); }
  void OnPingFrameReceived() { IncrementInducedFrames(); }

  // This is applicable only to servers.
  // Based on CHTTP2's num_incoming_streams_before_settings_ack in parsing.cc.
  // Sets the number of streams the peer may open before it acknowledges our
  // SETTINGS frame. Has no effect once the first SETTINGS ACK has been
  // received.
  void SetNumIncomingStreamsBeforeSettingsAck(const uint32_t limit) {
    num_incoming_streams_before_settings_ack_ = limit;
  }

  // Returns true once the peer has acknowledged our first SETTINGS frame.
  bool HasReceivedSettingsAck() const {
    return has_received_first_settings_ack_;
  }

  // Called when the first SETTINGS ACK frame is received.
  // Removes the incoming streams limit for the rest of the connection.
  void OnSettingsAckReceived() {
    has_received_first_settings_ack_ = true;
    num_incoming_streams_before_settings_ack_ =
        std::numeric_limits<uint32_t>::max();
  }

  // Rejects incoming streams with ENHANCE_YOUR_CALM if received before the
  // first settings ACK when limit is exhausted.
  // Based on CHTTP2's check in parsing.cc:790.
  Http2Status ValidateIncomingStreamBeforeSettingsAck(
      const uint32_t stream_id) const {
    if (GPR_LIKELY(has_received_first_settings_ack_)) {
      return Http2Status::Ok();
    } else if (GPR_UNLIKELY(num_incoming_streams_before_settings_ack_ == 0u)) {
      GRPC_HTTP2_COMMON_DLOG
          << "ReadContext::ValidateIncomingStreamBeforeSettingsAck "
          << "Rejecting stream before settings have been acknowledged, "
             "refusing stream_id="
          << stream_id;
      return Http2Status::Http2StreamError(
          Http2ErrorCode::kEnhanceYourCalm,
          std::string(GrpcErrors::kRejectStreamBeforeSettingsAck));
    }
    return Http2Status::Ok();
  }

  // Consumes one unit of the pre-SETTINGS-ACK stream limit once all stream
  // validation checks have passed and the stream is accepted.
  // Based on CHTTP2's --t->num_incoming_streams_before_settings_ack in
  // parsing.cc:811.
  void ConsumeIncomingStreamBeforeSettingsAck() {
    if (GPR_LIKELY(has_received_first_settings_ack_)) {
      return;
    }
    if (GPR_LIKELY(num_incoming_streams_before_settings_ack_ > 0u)) {
      --num_incoming_streams_before_settings_ack_;
    }
  }

  // Called when we read a RST_STREAM frame from the peer.
  // Returns true if a ping should be sent in response.
  ShouldSendPing OnResetFrameReceived() {
    IncrementResetStreamFrames();
    if (ping_on_rst_stream_percent_ > 0 && !ping_on_rst_stream_in_progress_ &&
        ShouldSendPingOnRstStream(ping_on_rst_stream_percent_)) {
      IncrementInducedFrames();
      return ShouldSendPing{true};
    }
    return ShouldSendPing{false};
  }
  void SetPingOnRstStreamInProgress(bool value) {
    GRPC_DCHECK(!is_client_);
    ping_on_rst_stream_in_progress_ = value;
  }

  // Called when a HEADER frame is received.
  void UpdateState(const Http2HeaderFrame& frame,
                   const bool is_existing_stream) {
    metadata_state_.UpdateState(frame);
    header_assembler_.SetStreamId(frame.stream_id);
    if (!is_client_ && !is_existing_stream) {
      // This is not relevant for clients, because only a client can initiate a
      // stream. Not a server.
      IncrementIncomingStreams();
    }
  }
  // Called when a CONTINUATION frame is received.
  void UpdateState(const Http2ContinuationFrame& frame,
                   GRPC_UNUSED const bool is_existing_stream) {
    metadata_state_.UpdateState(frame);
    if (frame.end_headers) {
      tracker_.OnLastContinuationFrame();
    }
  }

  // Returns true if we are in the middle of receiving a header block
  // (i.e., HEADERS without END_HEADERS was received, and we are waiting for
  // CONTINUATION frames).
  bool IsWaitingForContinuationFrame() const {
    return metadata_state_.IsWaitingForContinuationFrame();
  }

  // Returns true if end_stream was set in the received header.
  bool HeaderHasEndStream() const {
    return metadata_state_.HeaderHasEndStream();
  }

  // Returns stream id of stream for which headers are being received.
  uint32_t GetStreamId() const { return metadata_state_.GetStreamId(); }

  grpc_transport_one_way_stats TakeIncomingMetadataStats() {
    return metadata_state_.TakeIncomingMetadataStats();
  }

  bool IsDiscardingIncomingStream() const {
    return metadata_state_.IsDiscardingIncomingStream();
  }

  void SetIsDiscardingIncomingStream(const bool is_discarding) {
    metadata_state_.SetIsDiscardingIncomingStream(is_discarding);
  }

  // A gRPC server is permitted to send both initial metadata and trailing
  // metadata where initial metadata is optional.
  // A gRPC C++ client is permitted to send only initial metadata.
  // However, other gRPC Client implementations may send trailing metadata too.
  // So we allow only a maximum of 2 metadata per streams.
  bool DidReceiveDuplicateMetadata(
      const bool did_receive_initial_metadata,
      const bool did_receive_trailing_metadata) const {
    return metadata_state_.DidReceiveDuplicateMetadata(
        did_receive_initial_metadata, did_receive_trailing_metadata);
  }

  //////////////////////////////////////////////////////////////////////////////
  // Current Frame Header management.

  const Http2FrameHeader& GetCurrentFrameHeader() const {
    return current_frame_header_;
  }
  void SetCurrentFrameHeader(const Http2FrameHeader& header) {
    current_frame_header_ = header;
    IncrementReadCycleCounters(header.length);
  }

  //////////////////////////////////////////////////////////////////////////////
  // ReadLoopPauseRestart wrapper functions.

  // A note on stalling the ReadLoop:
  // We have intentionally decided against stalling the ReadLoop when receiving
  // one SETTINGS frame or one PING frame because we have anyway capped the
  // number of iterations of the ReadLoop. And so as long as the endpoint Read
  // in the ReadLoop is resolving immediately, we are ok to delay sending
  // SETTINGS ACK, PING ACK and applying the settings. We will only stall the
  // ReadLoop if certain per cycle limits are exceeded.
  // We are also not going to stall the ReadLoop on any urgent setting being
  // received because we have our ReadLoop capped at a max number of iterations,
  // and applying those new settings a little later is ok.

  void SetPauseReadLoop() {
    ResetReadCycleCounters();
    read_loop_manager_.SetPauseReadLoop();
  }

  Poll<absl::Status> MaybePauseReadLoop() {
    return read_loop_manager_.MaybePauseReadLoop();
  }

  void ResumeReadLoopIfPaused() {
    ResetReadCycleCounters();
    read_loop_manager_.ResumeReadLoopIfPaused();
  }

  bool TestOnlyCheckCounters(
      const uint64_t expected_bytes_read, const uint16_t expected_read_count,
      const bool should_pause,
      const uint32_t expected_security_frames = 0u) const {
    return current_cycle_read_count_ == expected_read_count &&
           current_cycle_bytes_read_ == expected_bytes_read &&
           current_cycle_num_security_frames_ == expected_security_frames &&
           read_loop_manager_.TestOnlyCheckCounters(should_pause);
  }

  std::string DebugString() const {
    return absl::StrCat(
        "{ metadata_state : ", metadata_state_.DebugString(),
        ", read_loop_manager : ", read_loop_manager_.DebugString(),
        ", tracker : ", tracker_.DebugString(),
        ", current_cycle_num_new_streams : ", current_cycle_num_new_streams_,
        ", max_new_streams_per_read_cycle : ", max_new_streams_per_read_cycle_,
        ", current_cycle_bytes_read : ", current_cycle_bytes_read_,
        ", current_cycle_read_count : ", current_cycle_read_count_,
        ", current_cycle_num_security_frames : ",
        current_cycle_num_security_frames_,
        ", current_frame_header : ", current_frame_header_.ToString(), "}");
  }

 private:
  static Slice GetPeerString(const PromiseEndpoint& endpoint) {
    absl::StatusOr<std::string> uri =
        grpc_event_engine::experimental::ResolvedAddressToURI(
            endpoint.GetPeerAddress());
    if (uri.ok()) {
      return Slice::FromCopiedString(*uri);
    }
    return Slice::FromCopiedString("unknown");
  }

  static Slice GetLocalAddressString(const PromiseEndpoint& endpoint) {
    absl::StatusOr<std::string> uri =
        grpc_event_engine::experimental::ResolvedAddressToURI(
            endpoint.GetLocalAddress());
    if (uri.ok()) {
      return Slice::FromCopiedString(*uri);
    }
    return Slice::FromCopiedString("unknown");
  }

  //////////////////////////////////////////////////////////////////////////////
  // Read Cycle Counter management.
  void ResetReadCycleCounters() {
    current_cycle_read_count_ = 0u;
    current_cycle_bytes_read_ = 0u;
    current_cycle_num_induced_frames_ = 0u;
    current_cycle_num_new_streams_ = 0u;
    current_cycle_num_reset_streams_ = 0u;
    current_cycle_num_security_frames_ = 0u;
  }
  void IncrementIncomingStreams() {
    ++current_cycle_num_new_streams_;
    if (current_cycle_num_new_streams_ >= max_new_streams_per_read_cycle_) {
      SetPauseReadLoop();
    }
  }
  void IncrementReadCycleCounters(const uint32_t payload_length) {
    current_cycle_bytes_read_ += kFrameHeaderSize + payload_length;
    ++current_cycle_read_count_;
    if (current_cycle_read_count_ >= kMaxFramesReadPerReadCycle) {
      SetPauseReadLoop();
    }
  }
  void IncrementInducedFrames() {
    ++current_cycle_num_induced_frames_;
    if (current_cycle_num_induced_frames_ >=
        GrpcErrors::kDefaultMaxPendingInducedFrames) {
      SetPauseReadLoop();
    }
  }
  void IncrementResetStreamFrames() {
    ++current_cycle_num_reset_streams_;
    if (current_cycle_num_reset_streams_ >= kCurrentCycleMaxResetStreams) {
      SetPauseReadLoop();
    }
  }
  // Counters to track total bytes and frames read per cycle.
  // Checked against limits to pause the ReadLoop when maxed out.
  // This yields execution to prevent starvation of other transport tasks.
  // As per RFC 9113, HTTP/2 frame sizes can vary significantly.
  // Some frames are very large, while others are extremely small.
  // We stall the ReadLoop based only on current_cycle_read_count_.
  // We measure current_cycle_bytes_read_ just for telemetry. We are not
  // stalling the ReadLoop based on the number of bytes read right now because
  // we think that current_cycle_read_count_ would be sufficient for now.
  uint64_t current_cycle_bytes_read_ = 0u;
  uint16_t current_cycle_read_count_ = 0u;
  uint32_t current_cycle_num_induced_frames_ = 0u;

  uint32_t current_cycle_num_new_streams_ = 0u;
  uint32_t current_cycle_num_reset_streams_ = 0u;
  uint32_t current_cycle_num_security_frames_ = 0u;
  // Unlike other limits, this cannot be a constexpr because it is set per
  // transport via a ChannelArg named "grpc.http2.max_requests_per_read".
  const uint32_t max_new_streams_per_read_cycle_;

  // Initialized only once at the time of transport creation.
  // Should remain constant for the lifetime of the transport.
  const Slice peer_string_;
  const Slice local_address_string_;
  const bool is_client_;

  const uint8_t ping_on_rst_stream_percent_;
  bool ping_on_rst_stream_in_progress_ = false;
  const uint32_t max_security_frame_size_;
  uint32_t max_header_list_size_soft_limit_ =
      DEFAULT_MAX_HEADER_LIST_SIZE_SOFT_LIMIT;
  HPackParser parser_;
  Http2FrameCountTracker tracker_;
  Http2FrameHeader current_frame_header_{/*length=*/0u, /*type=*/0u,
                                         /*flags=*/0u, /*stream_id=*/0u};
  ReadLoopPauseRestart read_loop_manager_;
  HeaderAssembler header_assembler_;
  IncomingMetadataState metadata_state_;
  // Number of streams the peer may still open before it acknowledges our
  // SETTINGS frame. Unused once has_received_first_settings_ack_ is true.
  uint32_t num_incoming_streams_before_settings_ack_ = 0u;
  bool has_received_first_settings_ack_ = false;
};

}  // namespace http2
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_READ_CONTEXT_H

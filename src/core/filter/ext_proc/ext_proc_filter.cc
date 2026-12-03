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

#include "src/core/filter/ext_proc/ext_proc_filter.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/impl/channel_arg_names.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "src/core/call/call_spine.h"
#include "src/core/call/evaluate_args.h"
#include "src/core/call/metadata.h"
#include "src/core/client_channel/client_channel_args.h"
#include "src/core/config/core_configuration.h"
#include "src/core/filter/ext_proc/ext_proc_messages.h"
#include "src/core/lib/debug/trace_impl.h"
#include "src/core/lib/promise/activity.h"
#include "src/core/lib/promise/for_each.h"
#include "src/core/lib/promise/if.h"
#include "src/core/lib/promise/inter_activity_latch.h"
#include "src/core/lib/promise/inter_activity_pipe.h"
#include "src/core/lib/promise/latch.h"
#include "src/core/lib/promise/loop.h"
#include "src/core/lib/promise/match_promise.h"
#include "src/core/lib/promise/promise.h"
#include "src/core/lib/promise/seq.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/promise/try_join.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/surface/call.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/transport/auth_context.h"
#include "src/core/util/down_cast.h"
#include "src/core/util/dual_ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/string.h"
#include "src/core/util/time.h"
#include "src/core/util/useful.h"
#include "src/core/xds/grpc/streaming_call_promise_wrapper.h"
#include "src/core/xds/grpc/xds_common_types.h"
#include "src/core/xds/xds_client/xds_transport.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

//
// ExtProcFilter::ClientTelemetryDomain
//

ExtProcFilter::ClientTelemetryDomain::DoubleHistogramHandle<
    ExponentialDoubleHistogramShape>
    ExtProcFilter::ClientTelemetryDomain::kClientHeadersDuration =
        ExtProcFilter::ClientTelemetryDomain::RegisterDoubleHistogram<
            ExponentialDoubleHistogramShape>(
            "grpc.client_ext_proc.client_headers_duration",
            "Time between when the ext_proc filter sees the client's headers "
            "and when it allows those headers to continue on to the next "
            "filter.",
            "s", 60, 20);

ExtProcFilter::ClientTelemetryDomain::DoubleHistogramHandle<
    ExponentialDoubleHistogramShape>
    ExtProcFilter::ClientTelemetryDomain::kClientHalfCloseDuration =
        ExtProcFilter::ClientTelemetryDomain::RegisterDoubleHistogram<
            ExponentialDoubleHistogramShape>(
            "grpc.client_ext_proc.client_half_close_duration",
            "Time between when the ext_proc filter sees the client's "
            "half-close and when it allows that half-close to continue on to "
            "the next filter.",
            "s", 60, 20);

ExtProcFilter::ClientTelemetryDomain::DoubleHistogramHandle<
    ExponentialDoubleHistogramShape>
    ExtProcFilter::ClientTelemetryDomain::kServerHeadersDuration =
        ExtProcFilter::ClientTelemetryDomain::RegisterDoubleHistogram<
            ExponentialDoubleHistogramShape>(
            "grpc.client_ext_proc.server_headers_duration",
            "Time between when the ext_proc filter sees the server's headers "
            "and when it allows those headers to continue on to the next "
            "filter.",
            "s", 60, 20);

ExtProcFilter::ClientTelemetryDomain::DoubleHistogramHandle<
    ExponentialDoubleHistogramShape>
    ExtProcFilter::ClientTelemetryDomain::kServerTrailersDuration =
        ExtProcFilter::ClientTelemetryDomain::RegisterDoubleHistogram<
            ExponentialDoubleHistogramShape>(
            "grpc.client_ext_proc.server_trailers_duration",
            "Time between when the ext_proc filter sees the server's "
            "trailers and when it allows those trailers to continue on to "
            "the next filter.",
            "s", 60, 20);

//
// ExtProcFilter::ServerTelemetryDomain
//

ExtProcFilter::ServerTelemetryDomain::DoubleHistogramHandle<
    ExponentialDoubleHistogramShape>
    ExtProcFilter::ServerTelemetryDomain::kClientHeadersDuration =
        ExtProcFilter::ServerTelemetryDomain::RegisterDoubleHistogram<
            ExponentialDoubleHistogramShape>(
            "grpc.server_ext_proc.client_headers_duration",
            "Time between when the ext_proc filter sees the client's headers "
            "and when it allows those headers to continue on to the next "
            "filter.",
            "s", 60, 20);

ExtProcFilter::ServerTelemetryDomain::DoubleHistogramHandle<
    ExponentialDoubleHistogramShape>
    ExtProcFilter::ServerTelemetryDomain::kClientHalfCloseDuration =
        ExtProcFilter::ServerTelemetryDomain::RegisterDoubleHistogram<
            ExponentialDoubleHistogramShape>(
            "grpc.server_ext_proc.client_half_close_duration",
            "Time between when the ext_proc filter sees the client's "
            "half-close and when it allows that half-close to continue on to "
            "the next filter.",
            "s", 60, 20);

ExtProcFilter::ServerTelemetryDomain::DoubleHistogramHandle<
    ExponentialDoubleHistogramShape>
    ExtProcFilter::ServerTelemetryDomain::kServerHeadersDuration =
        ExtProcFilter::ServerTelemetryDomain::RegisterDoubleHistogram<
            ExponentialDoubleHistogramShape>(
            "grpc.server_ext_proc.server_headers_duration",
            "Time between when the ext_proc filter sees the server's headers "
            "and when it allows those headers to continue on to the next "
            "filter.",
            "s", 60, 20);

ExtProcFilter::ServerTelemetryDomain::DoubleHistogramHandle<
    ExponentialDoubleHistogramShape>
    ExtProcFilter::ServerTelemetryDomain::kServerTrailersDuration =
        ExtProcFilter::ServerTelemetryDomain::RegisterDoubleHistogram<
            ExponentialDoubleHistogramShape>(
            "grpc.server_ext_proc.server_trailers_duration",
            "Time between when the ext_proc filter sees the server's "
            "trailers and when it allows those trailers to continue on to "
            "the next filter.",
            "s", 60, 20);

namespace {

bool IsProcessingEnabled(
    const std::optional<ExtProcFilter::ProcessingMode>& processing_mode) {
  if (!processing_mode.has_value()) return false;
  return processing_mode->send_request_headers ||
         processing_mode->send_response_headers ||
         processing_mode->send_response_trailers ||
         processing_mode->send_request_body ||
         processing_mode->send_response_body;
}

absl::Status ApplyHeaderMutations(
    const ExtProcResponse::HeaderMutation& mutations,
    const std::optional<HeaderMutationRules>& rules,
    grpc_metadata_batch& metadata) {
  const auto* rules_ptr = rules.has_value() ? &rules.value() : nullptr;
  for (const auto& remove : mutations.remove_headers) {
    auto status = ApplyXdsHeaderMutationsRemoval(remove, rules_ptr, metadata);
    if (!status.ok()) {
      return status;
    }
  }
  for (const auto& add : mutations.set_headers) {
    auto status = ApplyXdsHeaderMutationsAddition(add, rules_ptr, metadata);
    if (!status.ok()) {
      return status;
    }
  }
  return absl::OkStatus();
}

}  // namespace

//
// ExtProcFilter::Config
//

std::string ExtProcFilter::Config::ToString() const {
  std::string result = "{";
  bool is_first = true;
  Match(
      channel_info,
      [&](const GrpcXdsServerTarget& target) {
        StrAppend(result, "grpc_service=");
        StrAppend(result, target.Key());
        is_first = false;
      },
      [&](const RefCountedPtr<ExtProcChannel>& channel) {
        if (channel != nullptr) {
          StrAppend(result, "ext_proc_channel=");
          StrAppend(result, channel->server().Key());
          is_first = false;
        }
      });
  if (failure_mode_allow.value_or(false)) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "failure_mode_allow=true");
    is_first = false;
  }
  if (processing_mode.has_value()) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "processing_mode=");
    StrAppend(result, processing_mode->ToString());
    is_first = false;
  }
  if (!request_attributes.empty()) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "request_attributes=[");
    StrAppend(result, absl::StrJoin(request_attributes, ", "));
    StrAppend(result, "]");
    is_first = false;
  }
  if (!response_attributes.empty()) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "response_attributes=[");
    StrAppend(result, absl::StrJoin(response_attributes, ", "));
    StrAppend(result, "]");
    is_first = false;
  }
  if (mutation_rules.has_value()) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "mutation_rules=");
    StrAppend(result, mutation_rules->ToString());
    is_first = false;
  }
  if (!forwarding_allowed_headers.empty()) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "forwarding_allowed_headers=[");
    bool first_matcher = true;
    for (const auto& matcher : forwarding_allowed_headers) {
      if (!first_matcher) StrAppend(result, ", ");
      StrAppend(result, matcher.ToString());
      first_matcher = false;
    }
    StrAppend(result, "]");
    is_first = false;
  }
  if (!forwarding_disallowed_headers.empty()) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "forwarding_disallowed_headers=[");
    bool first_matcher = true;
    for (const auto& matcher : forwarding_disallowed_headers) {
      if (!first_matcher) StrAppend(result, ", ");
      StrAppend(result, matcher.ToString());
      first_matcher = false;
    }
    StrAppend(result, "]");
    is_first = false;
  }
  if (disable_immediate_response) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "disable_immediate_response=true");
    is_first = false;
  }
  if (observability_mode) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "observability_mode=true");
    is_first = false;
  }
  if (deferred_close_timeout != Duration::Zero()) {
    if (!is_first) StrAppend(result, ", ");
    StrAppend(result, "deferred_close_timeout=");
    StrAppend(result, deferred_close_timeout.ToString());
  }
  StrAppend(result, "}");
  return result;
}

bool ExtProcFilter::Config::Equals(const FilterConfig& other) const {
  const auto& o = DownCast<const Config&>(other);
  return channel_info == o.channel_info &&
         failure_mode_allow == o.failure_mode_allow &&
         processing_mode == o.processing_mode &&
         request_attributes == o.request_attributes &&
         response_attributes == o.response_attributes &&
         mutation_rules == o.mutation_rules &&
         forwarding_allowed_headers == o.forwarding_allowed_headers &&
         forwarding_disallowed_headers == o.forwarding_disallowed_headers &&
         disable_immediate_response == o.disable_immediate_response &&
         observability_mode == o.observability_mode &&
         deferred_close_timeout == o.deferred_close_timeout;
}

//
// ExtProcFilter::ExtProcChannel
//

ExtProcFilter::ExtProcChannel::ExtProcChannel(
    GrpcXdsServerTarget server, RefCountedPtr<XdsTransport> transport)
    : server_(std::move(server)), transport_(std::move(transport)) {
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << "creating channel " << this << " for server " << server_.server_uri();
}

ExtProcFilter::ExtProcChannel::~ExtProcChannel() {
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << "destroying ext_proc channel " << this << " for server "
      << server_.server_uri();
}

//
// ExtProcFilter::ExtProcCall
//

// High-Level Architecture of Concurrent Pipeline Loops across Activities:
//
//  [ Activity 1: handler_ ]
//  LOOP 1: Read-From-Client Pipeline Loop [HandleReadFromClientLoop()]
//  +-----------------------------------------------------------------------+
//  | TrySeq(                                                               |
//  |     handler_.PullClientInitialMetadata()                              |
//  |       -> HandleInitialMetadataFromClient(),                           |
//  |     ForEach(MessagesFrom(handler_))                                   |
//  |       -> HandleMessageFromClient(),                                   |
//  |     HandleHalfCloseFromClient())                                      |
//  +-----------------------------------------------------------------------+
//                                     ||
//                     Joined via TryJoin() in Run()
//                                     ||
//  LOOP 2: Read-From-Server Pipeline Loop [HandleReadFromServerActivityLoop()]
//  +-----------------------------------------------------------------------+
//  | Seq(                                                                  |
//  |     TrySeq(                                                           |
//  |         server_initial_metadata_latch_.Wait()                         |
//  |           -> HandleInitialMetadataFromServer(),                       |
//  |         If(has_initial_metadata,                                      |
//  |            ForEach(server_to_client_messages_.receiver)               |
//  |              -> HandleMessageFromServer())),                          |
//  |     server_trailing_metadata_latch_.Wait()                            |
//  |       -> HandleTrailingMetadataFromServer())                          |
//  +-----------------------------------------------------------------------+
//                                     ||
//                     Joined via TryJoin() in Run()
//                                     ||
//  LOOP 3: Side-Stream Pull Pipeline Loop [HandleReadFromSideStreamLoop()]
//  +-----------------------------------------------------------------------+
//  | Map(                                                                  |
//  |     TrySeq(                                                           |
//  |         Loop: streaming_call_->PullMessage()                          |
//  |           -> ProcessSideStreamResponse(),                             |
//  |         streaming_call_->PullServerTrailingMetadata()),               |
//  |     HandleSideStreamStatus(status))                                   |
//  +-----------------------------------------------------------------------+
//
//  [ Activity 2: initiator_ ] (Spawned on child call startup in
//  StartChildCall())
//  LOOP 4: Downstream Server Event Forwarding Loop
//  [SpawnReadFromServerLoop()]
//  +-----------------------------------------------------------------------+
//  | Seq(                                                                  |
//  |     initiator_.CancelIfFails(TrySeq(                                  |
//  |         initiator_.PullServerInitialMetadata()                        |
//  |           -> server_initial_metadata_latch_.Set(),                    |
//  |         If(has_initial_metadata,                                      |
//  |            ForEach(MessagesFrom(initiator_))                          |
//  |              -> server_to_client_messages_.sender.Push(),              |
//  |            server_to_client_messages_.sender.MarkClosed()))),         |
//  |     initiator_.PullServerTrailingMetadata()                           |
//  |       -> server_trailing_metadata_latch_.Set())                       |
//  +-----------------------------------------------------------------------+

class ExtProcFilter::ExtProcCall final : public DualRefCounted<ExtProcCall> {
 public:
  ExtProcCall(RefCountedPtr<ExtProcFilter> ext_proc_filter,
              RefCountedPtr<XdsTransport> transport, CallHandler handler);

  ~ExtProcCall() override;

  // Main entry point for an external processor call. Spawns and manages the
  // concurrent request (client-to-server) and response (server-to-client)
  // processing pipelines alongside side-stream message pulling.
  auto Run();

 private:
  // Tracks the state of outgoing message sends on the ext_proc side-stream.
  enum class SideStreamSendState {
    // Initial state: no message send is currently in flight.
    kIdle,
    // A message send operation has been claimed and is currently in flight on
    // the underlying transport wrapper.
    kSendInFlight,
    // The stream has been closed or terminated due to an error, preventing
    // subsequent sends.
    kSendFailed,
  };

  enum class SideStreamRequestEventState {
    // Expecting request headers response from external processor.
    kExpectHeaders,
    // Expecting request body response(s) from external processor.
    kExpectBody,
    // Expecting no further request responses from external processor.
    kExpectNothing,
  };

  enum class SideStreamResponseEventState {
    // Expecting response headers response from external processor.
    kExpectHeaders,
    // Expecting response body or trailers response from external processor.
    kExpectBodyOrTrailers,
    // Expecting response trailers response from external processor.
    kExpectTrailers,
    // Expecting no further response responses from external processor.
    kExpectNothing,
  };

  // Shared enum for tracking directional body drain states.
  enum class BodyDrainState : uint8_t {
    // Normal processing.
    kNotDraining,
    // ExtProc requested drain; drain_complete control frame sent, awaiting
    // server ack.
    kDrainInFlight,
    // ExtProc acknowledged drain_complete; data plane messages pass through
    // directly.
    kDrained,
  };

  // Handle the read-from-client loop on handler_.
  // Called when the ExtProcCall is created.
  //
  // Handles client initial metadata, client messages, and half-close.
  // Sends each event to the ext_proc side-stream and/or to the server,
  // based on the configuration.
  auto HandleReadFromClientLoop();

  // Handle the read-from-server loop on handler_.
  // Called when the ExtProcCall is created.
  //
  // Handles server initial metadata, server messages, and server
  // trailing metadata received from the initiator_ activity.
  // Sends each event to the ext_proc side-stream and/or to the client,
  // based on the configuration.
  auto HandleReadFromServerActivityLoop();

  // Handle the read-from-ext_proc-side-stream loop on handler_.
  // Called when the ExtProcCall is created.
  //
  // Handles all events on the call, forwarding data to either handler_
  // (client) or initiator_ (server).
  auto HandleReadFromSideStreamLoop();

  // Spawns the read-from-server loop on initiator_.
  // Called from StartChildCall().
  //
  // Pulls server initial metadata, messages, and trailing metadata from
  // downstream and immediately forwards them across inter-activity mechanisms
  // to the handler_ activity.
  void SpawnReadFromServerLoop();

  // Read-from-client event handlers
  auto HandleInitialMetadataFromClient(ClientMetadataHandle metadata);
  auto HandleMessageFromClient(MessageHandle message);
  auto HandleHalfCloseFromClient();

  // Read-from-server event handlers
  auto HandleInitialMetadataFromServer(
      std::optional<ServerMetadataHandle> metadata);
  auto HandleMessageFromServer(MessageHandle message);
  auto HandleTrailingMetadataFromServer(ServerMetadataHandle metadata);

  // Read-from-sidestream event handlers
  StatusFlag HandleClientInitialMetadataFromSidestream(
      const ExtProcResponse::RequestHeaders& response);
  // Returns a promise that resolves once any resulting message has been pushed
  // to the server.
  auto HandleClientMessageFromSidestream(
      const ExtProcResponse::RequestBody& response);
  StatusFlag HandleServerInitialMetadataFromSidestream(
      const ExtProcResponse::ResponseHeaders& response);
  // Returns a promise that resolves once any resulting message has been pushed
  // to the client.
  auto HandleServerMessageFromSidestream(
      const ExtProcResponse::ResponseBody& response);
  StatusFlag HandleServerTrailingMetadataFromSidestream(
      const ExtProcResponse::ResponseTrailers& response);
  StatusFlag HandleImmediateResponseFromSidestream(
      const ExtProcResponse::ImmediateResponse& response);

  // Initializes and starts the child call to the backend server, and spawns
  // the background task for the server-to-client response path.
  void StartChildCall(ClientMetadataHandle metadata);

  // Sends a message to the external processor side-stream.
  // Coordinates client-side and server-side message sources within the handler_
  // activity so that only one send is in-flight on streaming_call_ at a time,
  // using a single Waker without any queue or vector allocations.
  //
  // For body events (messages and half-close), `drain_state` may be set to the
  // drain state of their direction. Per gRFC A93, the ext_proc server echoes
  // back only the body events it receives before drain_complete, so if a drain
  // has started in that direction by the time the event would be sent, it is
  // not sent and this resolves to Failure; the caller must then forward the
  // event on the data plane once the drain completes. Otherwise, this always
  // resolves to Success; side-stream errors are handled by
  // HandleSideStreamStatus().
  auto SendMessageToSideStream(std::string payload,
                               const BodyDrainState* drain_state = nullptr);

  // Wait for an in-flight request or response body drain to complete.
  // Resolve to Failure if the drain did not complete successfully.
  auto WaitForRequestBodyDrain();
  auto WaitForResponseBodyDrain();

  // Parses and processes an incoming response message payload from the
  // side-stream, then waits for any resulting pushes onto the call to complete
  // and sends any resulting drain messages.
  auto ProcessSideStreamResponse(absl::string_view payload);

  // Handles transport status updates/closure on the ext_proc side-stream.
  // Returns true if the call remains active (either status is OK or fail-open
  // is allowed), or false if the call has been cancelled with an error.
  bool HandleSideStreamStatus(absl::Status status);

  const Config& config() const { return *ext_proc_filter_->config_; }

  const ProcessingMode& processing_mode() const {
    return *config().processing_mode;
  }

  // Returns true if this is the first message being sent on the side-stream,
  // resetting the internal flag. Used to attach ProcessingMode on the first
  // request.
  bool IsFirstMessageOnSideStream() {
    return std::exchange(is_first_message_on_side_stream_, false);
  }

  bool IsFailOpenAllowed() const {
    const bool allow = config().failure_mode_allow.value_or(false);
    if (config().observability_mode) return allow;
    return allow && !first_body_message_sent_;
  }

  // Returns pending accumulated client window increments to piggyback on an
  // outbound request.
  std::optional<ExtProcClientWindowUpdate> MaybeGetClientWindowUpdate();

  // Dispatches a standalone ClientWindowUpdate if pending increments cross the
  // threshold or if send windows are exhausted with pending increments.
  void MaybeSendStandaloneWindowUpdate();

  // Fails the intercepted data plane RPC with the given error status by
  // pushing error trailing metadata downstream to the client.
  void CancelCallWithError(absl::Status status) {
    GRPC_CHECK(!status.ok());
    auto error_md = CancelledServerMetadataFromStatus(status);
    handler_.PushServerTrailingMetadata(std::move(error_md));
  }

  void Orphaned() override {}

  static SideStreamRequestEventState InitialRequestEventState(
      const Config& config) {
    if (config.observability_mode) {
      return SideStreamRequestEventState::kExpectNothing;
    }
    if (config.processing_mode.has_value() &&
        config.processing_mode->send_request_headers) {
      return SideStreamRequestEventState::kExpectHeaders;
    }
    if (config.processing_mode.has_value() &&
        config.processing_mode->send_request_body) {
      return SideStreamRequestEventState::kExpectBody;
    }
    return SideStreamRequestEventState::kExpectNothing;
  }

  static SideStreamResponseEventState InitialResponseEventState(
      const Config& config) {
    if (config.observability_mode) {
      return SideStreamResponseEventState::kExpectNothing;
    }
    if (config.processing_mode.has_value() &&
        config.processing_mode->send_response_headers) {
      return SideStreamResponseEventState::kExpectHeaders;
    }
    if (config.processing_mode.has_value() &&
        config.processing_mode->send_response_body) {
      return SideStreamResponseEventState::kExpectBodyOrTrailers;
    }
    if (config.processing_mode.has_value() &&
        config.processing_mode->send_response_trailers) {
      return SideStreamResponseEventState::kExpectTrailers;
    }
    return SideStreamResponseEventState::kExpectNothing;
  }

  std::string DebugTag() const;

  // Track event states for request and response side-stream messages.
  // Synchronized by the handler_ activity.
  SideStreamRequestEventState request_event_state_;
  SideStreamResponseEventState response_event_state_;

  // Metadata handles stored during request/response processing.
  // Synchronized by the handler_ activity.
  ClientMetadataHandle client_initial_metadata_;
  ServerMetadataHandle server_initial_metadata_;
  ServerMetadataHandle server_trailing_metadata_;

  // Inter-activity communication mechanisms between initiator_ and handler_.
  InterActivityLatch<std::optional<ServerMetadataHandle>>
      server_initial_metadata_latch_;
  InterActivityPipe<MessageHandle, 1> server_to_client_messages_;
  InterActivityLatch<ServerMetadataHandle> server_trailing_metadata_latch_;

  // Timestamps recorded when events arrive from the data plane, used to
  // measure delay introduced by the external processor in normal mode.
  // Synchronized by the handler_ activity.
  Timestamp client_initial_metadata_start_time_;
  Timestamp client_half_close_start_time_;
  Timestamp server_initial_metadata_start_time_;
  Timestamp server_trailing_metadata_start_time_;

  // Temporary UPB arena holding request attributes until the first client body
  // request is sent to the sidestream. Synchronized by the handler_ activity.
  upb::Arena request_attributes_arena_;
  // Request attributes generated during request header processing to be
  // attached to subsequent request body processing requests. Synchronized by
  // the handler_ activity.
  ::google_protobuf_Struct* request_attributes_ = nullptr;
  // Request body drain state. Synchronized by the handler_ activity.
  BodyDrainState request_body_drain_state_ = BodyDrainState::kNotDraining;
  Latch<void> request_body_drain_complete_latch_;

  // Response body drain state. Synchronized by the handler_ activity.
  BodyDrainState response_body_drain_state_ = BodyDrainState::kNotDraining;
  Latch<void> response_body_drain_complete_latch_;
  // True if no messages have been sent on the external processor side-stream
  // yet. Used to include overall processing_mode in the initial stream header
  // request. Synchronized by the handler_ activity.
  bool is_first_message_on_side_stream_ = true;
  // Tracks whether the first body message has been sent on the side-stream,
  // used for fail-open determination. Synchronized by the handler_ activity.
  bool first_body_message_sent_ = false;
  // TODO(rishesh): Need to remove this once PH2 work is done.
  // Number of messages sent to ext_proc that are awaiting response processing
  // in S2C and C2S directions respectively. Synchronized by the handler_
  // activity.
  size_t outstanding_s2c_messages_ = 0;
  size_t outstanding_c2s_messages_ = 0;
  // Data plane stream state flags tracking directional write completion,
  // half-close, and trailers-only RPC mode. Synchronized by the handler_
  // activity.
  bool c2s_writes_done_ = false;
  bool is_trailers_only_ = false;
  // Set to true when the external processor indicates end of stream for
  // client-to-server messages (early half-close). Synchronized by the
  // handler_ activity.
  bool ext_proc_closed_c2s_ = false;
  // Latch signaled when the side-stream is closed or drained.
  Latch<void> side_stream_closed_latch_;
  // Latch signaled when the child call has been started (i.e., initiator_
  // has been set). Client messages and half-close wait on this before
  // being forwarded to initiator_. This matters only when observability
  // mode is off, the request header mode is SEND, and the request body mode
  // is NONE: in that case the child call is not started until the ext_proc
  // server responds to the request headers, but client messages and
  // half-close can be read from handler_ before then.
  // Synchronized by the handler_ activity.
  Latch<void> child_call_started_latch_;

  // Flow control windows and pending client window updates in bytes.
  int64_t downstream_to_sidestream_window_ = kExtProcInitialWindowSize;
  int64_t upstream_to_sidestream_window_ = kExtProcInitialWindowSize;
  int64_t pending_increment_sidestream_to_upstream_ = 0;
  int64_t pending_increment_sidestream_to_downstream_ = 0;
  // Flow control windows granted to the ext_proc server for sending messages
  // back to the filter, in bytes, as seen by the filter. Used to detect an
  // ext_proc server that does not respect flow control.
  int64_t sidestream_to_upstream_window_ = kExtProcInitialWindowSize;
  int64_t sidestream_to_downstream_window_ = kExtProcInitialWindowSize;
  Waker downstream_to_sidestream_waker_;
  Waker upstream_to_sidestream_waker_;

  // Send state and waiters for coordinating message sends on the side-stream
  // within the handler_ activity.
  SideStreamSendState ext_proc_send_state_ = SideStreamSendState::kIdle;
  IntraActivityWaiter ext_proc_send_waiter_;

  CallHandler handler_;
  CallInitiator initiator_;
  RefCountedPtr<XdsStreamingCallPromiseWrapper> streaming_call_;
  RefCountedPtr<ExtProcFilter> ext_proc_filter_;
};

ExtProcFilter::ExtProcCall::ExtProcCall(
    RefCountedPtr<ExtProcFilter> ext_proc_filter,
    RefCountedPtr<XdsTransport> transport, CallHandler handler)
    : request_event_state_(InitialRequestEventState(*ext_proc_filter->config_)),
      response_event_state_(
          InitialResponseEventState(*ext_proc_filter->config_)),
      handler_(handler),
      ext_proc_filter_(std::move(ext_proc_filter)) {
  const char* method = "/envoy.service.ext_proc.v3.ExternalProcessor/Process";
  // Pass the data plane RPC's tracing context, so that the ext_proc call is
  // traced as its child.
  streaming_call_ = MakeRefCounted<XdsStreamingCallPromiseWrapper>(
      *transport, method,
      XdsTransport::CallOptions().set_parent_census_context(
          handler_.arena()->GetContext<census_context>()));
}

std::string ExtProcFilter::ExtProcCall::DebugTag() const {
  std::string tag;
  StrAppend(tag, "[");
  StrAppend(tag, Activity::current() != nullptr
                     ? Activity::current()->DebugTag()
                     : "<unknown>");
  StrAppend(tag, " ext_proc_filter=0x");
  StrAppend(tag, absl::StrCat(absl::Hex(
                     reinterpret_cast<uintptr_t>(ext_proc_filter_.get()))));
  StrAppend(tag, " ext_proc_call=0x");
  StrAppend(tag, absl::StrCat(absl::Hex(reinterpret_cast<uintptr_t>(this))));
  StrAppend(tag, "] ");
  return tag;
}

ExtProcFilter::ExtProcCall::~ExtProcCall() {
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag() << "ExtProcCall destroyed";
  if (config().deferred_close_timeout != Duration::Zero() &&
      config().observability_mode) {
    ext_proc_filter_->event_engine_->RunAfter(
        config().deferred_close_timeout,
        [call = std::move(streaming_call_)]() mutable {
          // An ExecCtx is required on EventEngine threads when destroying the
          // underlying streaming call, as its cancellation schedules completion
          // closures.
          ExecCtx exec_ctx;
          call.reset();
        });
  } else {
    streaming_call_.reset();
  }
}

// This function role is to:
// - send the message to the ext proc server and wait for the send to get
// complete and then propagate the status
// - if a message is already in progress then wait for the in flight message to
// get complete and then send the previous one if the stream is not closed
// - Handle the failure mode allow
// - if `drain_state` is non-null, skip sending if a drain has started in that
// direction
auto ExtProcFilter::ExtProcCall::SendMessageToSideStream(
    std::string payload, const BodyDrainState* drain_state) {
  return Map(
      TrySeq(
          // Wait until no other send is in flight, then mark kSendInFlight,
          // unless the side-stream can no longer be used or a drain has
          // started. The drain check must happen here, when the send is
          // claimed, since that determines the order of this message relative
          // to drain_complete on the side-stream.
          [self = WeakRef(), drain_state]() -> Poll<StatusFlag> {
            if (self->ext_proc_send_state_ ==
                SideStreamSendState::kSendInFlight) {
              return self->ext_proc_send_waiter_.pending();
            }
            if (self->streaming_call_ == nullptr ||
                self->ext_proc_send_state_ ==
                    SideStreamSendState::kSendFailed ||
                self->side_stream_closed_latch_.is_set() ||
                (drain_state != nullptr &&
                 *drain_state != BodyDrainState::kNotDraining)) {
              return Failure{};
            }
            self->ext_proc_send_state_ = SideStreamSendState::kSendInFlight;
            return Success{};
          },
          // Push the payload.
          [self = WeakRef(), payload = std::move(payload)]() mutable {
            return self->streaming_call_->PushMessage(std::move(payload));
          }),
      [self = WeakRef(), drain_state](StatusFlag status) -> StatusFlag {
        // If the send was not claimed, the message was not sent. Return
        // Failure if that is because a drain has started, so that the caller
        // forwards the event on the data plane.
        if (self->ext_proc_send_state_ != SideStreamSendState::kSendInFlight) {
          if (drain_state != nullptr &&
              *drain_state != BodyDrainState::kNotDraining) {
            return Failure{};
          }
          return Success{};
        }
        // Reset send state and wake up any waiting senders.
        self->ext_proc_send_state_ =
            status.ok() && !self->side_stream_closed_latch_.is_set()
                ? SideStreamSendState::kIdle
                : SideStreamSendState::kSendFailed;
        self->ext_proc_send_waiter_.Wake();
        // Always return Success{} so that side-stream send failures don't
        // prematurely abort data-plane read loops (which run under TrySeq)
        // when fail-open (failure_mode_allow) is enabled. Side-stream errors
        // and policy decisions are handled by HandleSideStreamStatus.
        return Success{};
      });
}

auto ExtProcFilter::ExtProcCall::WaitForRequestBodyDrain() {
  return TrySeq(
      request_body_drain_complete_latch_.Wait(),
      [self = WeakRef()]() -> StatusFlag {
        if (self->request_body_drain_state_ != BodyDrainState::kDrained) {
          return Failure{};
        }
        return Success{};
      });
}

auto ExtProcFilter::ExtProcCall::WaitForResponseBodyDrain() {
  return TrySeq(
      response_body_drain_complete_latch_.Wait(),
      [self = WeakRef()]() -> StatusFlag {
        if (self->response_body_drain_state_ != BodyDrainState::kDrained) {
          return Failure{};
        }
        return Success{};
      });
}

std::optional<ExtProcClientWindowUpdate>
ExtProcFilter::ExtProcCall::MaybeGetClientWindowUpdate() {
  if (pending_increment_sidestream_to_upstream_ == 0 &&
      pending_increment_sidestream_to_downstream_ == 0) {
    return std::nullopt;
  }
  ExtProcClientWindowUpdate update;
  update.window_increment_sidestream_to_upstream =
      std::exchange(pending_increment_sidestream_to_upstream_, 0);
  update.window_increment_sidestream_to_downstream =
      std::exchange(pending_increment_sidestream_to_downstream_, 0);
  sidestream_to_upstream_window_ +=
      update.window_increment_sidestream_to_upstream;
  sidestream_to_downstream_window_ +=
      update.window_increment_sidestream_to_downstream;
  return update;
}

void ExtProcFilter::ExtProcCall::MaybeSendStandaloneWindowUpdate() {
  // Send a standalone update only if a pending increment has reached the
  // threshold, or if either window is non-positive, since then there may be no
  // upcoming payload to piggyback the update on.
  if (pending_increment_sidestream_to_upstream_ <
          kExtProcWindowUpdateThreshold &&
      pending_increment_sidestream_to_downstream_ <
          kExtProcWindowUpdateThreshold &&
      downstream_to_sidestream_window_ > 0 &&
      upstream_to_sidestream_window_ > 0) {
    return;
  }
  std::optional<ExtProcClientWindowUpdate> update =
      MaybeGetClientWindowUpdate();
  if (!update.has_value()) return;
  upb::Arena arena;
  auto payload = CreateExtProcClientWindowUpdateRequest(arena.ptr(), *update);
  if (!payload.ok()) {
    HandleSideStreamStatus(payload.status());
    return;
  }
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag()
      << "Sending standalone ClientWindowUpdate: sidestream_to_upstream="
      << update->window_increment_sidestream_to_upstream
      << ", sidestream_to_downstream="
      << update->window_increment_sidestream_to_downstream;
  handler_.SpawnGuarded("send_client_window_update",
                        [self = WeakRef(), payload = std::move(*payload)]() {
                          return self->SendMessageToSideStream(payload);
                        });
}

// Spawns the read-from-server loop on initiator_.
// Called from StartChildCall().
//
// Pulls server initial metadata, messages, and trailing metadata from
// downstream and immediately forwards them across inter-activity mechanisms
// to the handler_ activity.
void ExtProcFilter::ExtProcCall::SpawnReadFromServerLoop() {
  initiator_.SpawnInfallible("read_from_server", [self = WeakRef()]() {
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << self->DebugTag() << "read_from_server task started";
    return Seq(
        self->initiator_.CancelIfFails(TrySeq(
            self->initiator_.PullServerInitialMetadata(),
            [self](std::optional<ServerMetadataHandle> metadata) {
              const bool has_md = metadata.has_value();
              self->server_initial_metadata_latch_.Set(std::move(metadata));
              return Seq(
                  If(
                      has_md,
                      [self]() {
                        return ForEach(
                            MessagesFrom(self->initiator_),
                            [self](MessageHandle message) {
                              return Map(
                                  self->server_to_client_messages_.sender.Push(
                                      std::move(message)),
                                  [](bool x) { return StatusFlag(x); });
                            });
                      },
                      Immediate(StatusFlag(Success{}))),
                  [self](StatusFlag status) {
                    self->server_to_client_messages_.sender.MarkClosed();
                    return status;
                  });
            })),
        self->initiator_.PullServerTrailingMetadata(),
        [self](ServerMetadataHandle metadata) {
          self->server_trailing_metadata_latch_.Set(std::move(metadata));
        });
  });
}

void ExtProcFilter::ExtProcCall::StartChildCall(ClientMetadataHandle metadata) {
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag() << "Starting downstream child call";
  initiator_ = ext_proc_filter_->MakeChildCall(std::move(metadata),
                                               handler_.arena()->Ref());
  handler_.AddChildCall(initiator_);
  child_call_started_latch_.Set();
  SpawnReadFromServerLoop();
}

//
// Read-from-sidestream Event Handlers
//

StatusFlag
ExtProcFilter::ExtProcCall::HandleClientInitialMetadataFromSidestream(
    const ExtProcResponse::RequestHeaders& response) {
  if (request_event_state_ != SideStreamRequestEventState::kExpectHeaders) {
    CancelCallWithError(
        absl::InternalError("Received unexpected request headers response from "
                            "external processor"));
    return Failure{};
  }
  request_event_state_ = processing_mode().send_request_body
                             ? SideStreamRequestEventState::kExpectBody
                             : SideStreamRequestEventState::kExpectNothing;
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag()
      << "Processing external processor response for client initial "
         "metadata";
  if (auto status =
          ApplyHeaderMutations(response.mutation, config().mutation_rules,
                               *client_initial_metadata_);
      !status.ok()) {
    CancelCallWithError(status);
    return Failure{};
  }
  StartChildCall(std::move(client_initial_metadata_));
  ext_proc_filter_->RecordClientHeadersDuration(
      (Timestamp::Now() - client_initial_metadata_start_time_).seconds());
  return Success{};
}

auto ExtProcFilter::ExtProcCall::HandleClientMessageFromSidestream(
    const ExtProcResponse::RequestBody& response) {
  // Synchronously validate the response and update the call state, extracting
  // the message to push to the server (if any) and whether to half-close.
  MessageHandle new_msg;
  int64_t message_size = 0;
  bool finish_sends = false;
  const StatusFlag status = [&]() -> StatusFlag {
    if (response.mutation.drain_complete) {
      if (request_body_drain_state_ != BodyDrainState::kDrainInFlight) {
        CancelCallWithError(absl::InternalError(
            "Received unexpected drain_complete from external processor"));
        return Failure{};
      }
      request_body_drain_state_ = BodyDrainState::kDrained;
      request_body_drain_complete_latch_.Set();
      request_event_state_ = SideStreamRequestEventState::kExpectNothing;
      return Success{};
    }
    if (request_event_state_ != SideStreamRequestEventState::kExpectBody) {
      CancelCallWithError(absl::InternalError(
          "Received unexpected request body response from external "
          "processor"));
      return Failure{};
    }
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << DebugTag() << "Parsed request body response, eos: "
        << response.mutation.end_of_stream << ", eos_without_msg: "
        << response.mutation.end_of_stream_without_message;
    // TODO(rishesh): Remove this check when we stop using the
    // v3-to-v1 adaptor layer.
    if (outstanding_c2s_messages_ == 0) {
      CancelCallWithError(absl::InternalError(
          "Received unexpected request body response from external "
          "processor"));
      return Failure{};
    }
    --outstanding_c2s_messages_;
    // Handle message, if any.
    if (!response.mutation.end_of_stream ||
        !response.mutation.end_of_stream_without_message) {
      message_size = static_cast<int64_t>(response.mutation.body.size());
      // Per gRFC A93, the ext_proc server may send a message only while its
      // flow control window is positive.
      if (sidestream_to_upstream_window_ <= 0) {
        CancelCallWithError(absl::InternalError(
            "External processor exceeded flow control window for client "
            "messages"));
        return Failure{};
      }
      sidestream_to_upstream_window_ -= message_size;
      auto slice = Slice::FromCopiedString(response.mutation.body);
      new_msg = initiator_.arena()->MakePooled<Message>(
          SliceBuffer(std::move(slice)), /*flags=*/0);
    }
    // Handle EOS.
    if (response.mutation.end_of_stream) {
      ext_proc_closed_c2s_ = true;
      // TODO(rishesh): Remove this check when we stop using the
      // v3-to-v1 adaptor layer.
      if (outstanding_c2s_messages_ > 0 ||
          (response.mutation.end_of_stream_without_message &&
           !c2s_writes_done_)) {
        CancelCallWithError(absl::InternalError(
            "Client tried to send a message but external processor server "
            "has already force sent half close to the server"));
        return Failure{};
      }
      request_event_state_ = SideStreamRequestEventState::kExpectNothing;
      finish_sends = c2s_writes_done_;
    }
    return Success{};
  }();
  // Push the message to the server, if any, and then half-close if needed.
  // The half-close is not sent until the push has completed.
  const bool has_message = status.ok() && new_msg != nullptr;
  return TrySeq(
      If(
          has_message,
          [this, new_msg = std::move(new_msg), message_size]() mutable {
            // Per gRFC A93, the window for this message is returned to the
            // ext_proc server only once the message has passed flow control
            // upstream. The returned promise resolves on handler_'s party,
            // which is where the window state lives.
            return Map(
                initiator_.SpawnPushMessageWithWaiting(std::move(new_msg)),
                [self = WeakRef(), message_size](StatusFlag pushed) {
                  if (pushed.ok()) {
                    self->pending_increment_sidestream_to_upstream_ +=
                        message_size;
                    self->MaybeSendStandaloneWindowUpdate();
                  }
                  return pushed;
                });
          },
          Immediate(status)),
      [self = WeakRef(), finish_sends]() -> StatusFlag {
        if (finish_sends) {
          self->initiator_.SpawnFinishSends();
          self->ext_proc_filter_->RecordClientHalfCloseDuration(
              (Timestamp::Now() - self->client_half_close_start_time_)
                  .seconds());
        }
        return Success{};
      });
}

StatusFlag
ExtProcFilter::ExtProcCall::HandleServerInitialMetadataFromSidestream(
    const ExtProcResponse::ResponseHeaders& response) {
  if (response_event_state_ != SideStreamResponseEventState::kExpectHeaders) {
    CancelCallWithError(absl::InternalError(
        "Received unexpected response headers response from external "
        "processor"));
    return Failure{};
  }
  if (is_trailers_only_) {
    response_event_state_ = SideStreamResponseEventState::kExpectNothing;
  } else if (processing_mode().send_response_body) {
    response_event_state_ = SideStreamResponseEventState::kExpectBodyOrTrailers;
  } else if (processing_mode().send_response_trailers) {
    response_event_state_ = SideStreamResponseEventState::kExpectTrailers;
  } else {
    response_event_state_ = SideStreamResponseEventState::kExpectNothing;
  }
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag()
      << "Processing external processor response for server initial "
         "metadata";
  if (is_trailers_only_) {
    if (server_trailing_metadata_ == nullptr) {
      CancelCallWithError(absl::InternalError(
          "Server trailers not found in trailers-only response"));
      return Failure{};
    }
    if (auto status =
            ApplyHeaderMutations(response.mutation, config().mutation_rules,
                                 *server_trailing_metadata_);
        !status.ok()) {
      CancelCallWithError(status);
      return Failure{};
    }
    handler_.PushServerTrailingMetadata(std::move(server_trailing_metadata_));
    ext_proc_filter_->RecordServerTrailersDuration(
        (Timestamp::Now() - server_trailing_metadata_start_time_).seconds());
    return Success{};
  }
  if (server_initial_metadata_ == nullptr) {
    CancelCallWithError(
        absl::InternalError("Server initial metadata not found"));
    return Failure{};
  }
  if (auto status =
          ApplyHeaderMutations(response.mutation, config().mutation_rules,
                               *server_initial_metadata_);
      !status.ok()) {
    CancelCallWithError(status);
    return Failure{};
  }
  handler_.PushServerInitialMetadata(std::move(server_initial_metadata_));
  ext_proc_filter_->RecordServerHeadersDuration(
      (Timestamp::Now() - server_initial_metadata_start_time_).seconds());
  return Success{};
}

auto ExtProcFilter::ExtProcCall::HandleServerMessageFromSidestream(
    const ExtProcResponse::ResponseBody& response) {
  // Synchronously validate the response and update the call state, extracting
  // the message to push to the client (if any).
  MessageHandle new_msg;
  int64_t message_size = 0;
  const StatusFlag status = [&]() -> StatusFlag {
    if (response.mutation.drain_complete) {
      if (response_body_drain_state_ != BodyDrainState::kDrainInFlight) {
        CancelCallWithError(absl::InternalError(
            "Received unexpected drain_complete from external processor"));
        return Failure{};
      }
      response_body_drain_state_ = BodyDrainState::kDrained;
      response_body_drain_complete_latch_.Set();
      response_event_state_ =
          processing_mode().send_response_trailers
              ? SideStreamResponseEventState::kExpectTrailers
              : SideStreamResponseEventState::kExpectNothing;
      return Success{};
    }
    if (response_event_state_ !=
        SideStreamResponseEventState::kExpectBodyOrTrailers) {
      CancelCallWithError(absl::InternalError(
          "Received unexpected response body response from external "
          "processor"));
      return Failure{};
    }
    // TODO(rishesh): Remove this check when we stop using the v3-to-v1
    // bridge. We need this check in the short term because of the
    // restriction that the ext_proc server cannot change the number of
    // messages on the stream. However, once that restriction is removed, this
    // check will no longer be correct: even if the server sends a
    // trailers-only response, the ext_proc server should still be allowed to
    // insert its own headers and messages before sending status.
    if (is_trailers_only_) {
      CancelCallWithError(absl::InternalError(
          "Received response body response in a Trailers-Only call"));
      return Failure{};
    }
    if (outstanding_s2c_messages_ == 0) {
      CancelCallWithError(absl::InternalError(
          "Received unexpected response body response from external "
          "processor"));
      return Failure{};
    }
    --outstanding_s2c_messages_;
    message_size = static_cast<int64_t>(response.mutation.body.size());
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << DebugTag()
        << "Processing external processor response for server body";
    // Per gRFC A93, the ext_proc server may send a message only while its
    // flow control window is positive.
    if (sidestream_to_downstream_window_ <= 0) {
      CancelCallWithError(absl::InternalError(
          "External processor exceeded flow control window for server "
          "messages"));
      return Failure{};
    }
    sidestream_to_downstream_window_ -= message_size;
    auto slice = Slice::FromCopiedString(response.mutation.body);
    new_msg = handler_.arena()->MakePooled<Message>(
        SliceBuffer(std::move(slice)), /*flags=*/0);
    return Success{};
  }();
  // Push the message to the client, if any.
  const bool has_message = status.ok() && new_msg != nullptr;
  return If(
      has_message,
      [this, new_msg = std::move(new_msg), message_size]() mutable {
        // Per gRFC A93, the window for this message is returned to the
        // ext_proc server only once the message has passed flow control
        // downstream. The returned promise resolves on handler_'s party,
        // which is where the window state lives.
        return Map(handler_.SpawnPushMessageWithWaiting(std::move(new_msg)),
                   [self = WeakRef(), message_size](StatusFlag pushed) {
                     if (pushed.ok()) {
                       self->pending_increment_sidestream_to_downstream_ +=
                           message_size;
                       self->MaybeSendStandaloneWindowUpdate();
                     }
                     return pushed;
                   });
      },
      Immediate(status));
}

StatusFlag
ExtProcFilter::ExtProcCall::HandleServerTrailingMetadataFromSidestream(
    const ExtProcResponse::ResponseTrailers& response) {
  if (response_event_state_ !=
          SideStreamResponseEventState::kExpectBodyOrTrailers &&
      response_event_state_ != SideStreamResponseEventState::kExpectTrailers) {
    CancelCallWithError(absl::InternalError(
        "Received unexpected response trailers response from external "
        "processor"));
    return Failure{};
  }
  if (outstanding_s2c_messages_ > 0) {
    CancelCallWithError(absl::InternalError(
        "Received response trailers response before all outstanding "
        "response body responses were received"));
    return Failure{};
  }
  response_event_state_ = SideStreamResponseEventState::kExpectNothing;
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag()
      << "Processing external processor response for server trailing "
         "metadata";
  if (server_trailing_metadata_ == nullptr) {
    CancelCallWithError(
        absl::InternalError("Server trailing metadata not found"));
    return Failure{};
  }
  if (auto status =
          ApplyHeaderMutations(response.mutation, config().mutation_rules,
                               *server_trailing_metadata_);
      !status.ok()) {
    CancelCallWithError(status);
    return Failure{};
  }
  handler_.PushServerTrailingMetadata(std::move(server_trailing_metadata_));
  ext_proc_filter_->RecordServerTrailersDuration(
      (Timestamp::Now() - server_trailing_metadata_start_time_).seconds());
  return Success{};
}

StatusFlag ExtProcFilter::ExtProcCall::HandleImmediateResponseFromSidestream(
    const ExtProcResponse::ImmediateResponse& response) {
  if (config().disable_immediate_response) {
    CancelCallWithError(absl::InternalError(
        "unhandled immediate response due to config disabled it"));
    return Failure{};
  }
  request_event_state_ = SideStreamRequestEventState::kExpectNothing;
  response_event_state_ = SideStreamResponseEventState::kExpectNothing;
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag() << "Processing external processor immediate response";
  auto error_md = CancelledServerMetadataFromStatus(
      static_cast<grpc_status_code>(response.status), response.details);
  (void)ApplyHeaderMutations(response.mutation, config().mutation_rules,
                             *error_md);
  handler_.PushServerTrailingMetadata(std::move(error_md));
  return Success{};
}

auto ExtProcFilter::ExtProcCall::ProcessSideStreamResponse(
    absl::string_view payload) {
  std::optional<std::string> request_drain;
  std::optional<std::string> response_drain;
  ExtProcResponse::ResponseValue response_value;
  // Synchronously parse the response, collecting the response to dispatch and
  // any drain messages that need to be sent to the side-stream.
  const StatusFlag status = [&]() -> StatusFlag {
    // In observability mode, we only log the message and ignore it.
    // We must continue reading the stream to keep it alive.
    if (config().observability_mode) {
      GRPC_TRACE_LOG(ext_proc_filter, INFO)
          << DebugTag()
          << "message received in observability mode (ignored), size="
          << payload.size();
      return Success{};
    }
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << DebugTag() << "message received, size=" << payload.size();
    // Parse the response from the external processor.
    auto parsed_response = ExtProcResponse::Parse(payload);
    if (!parsed_response.ok()) {
      HandleSideStreamStatus(parsed_response.status());
      return Failure{};
    }
    // Apply server_window_update if present. Per gRFC A93, increments may be
    // positive or negative and must be applied immediately, so the available
    // window may go negative. Use saturating arithmetic since the values come
    // from the ext_proc server.
    if (parsed_response->server_window_update.has_value()) {
      const auto& update = *parsed_response->server_window_update;
      GRPC_TRACE_LOG(ext_proc_filter, INFO)
          << DebugTag()
          << "Processing ServerWindowUpdate: downstream_to_sidestream="
          << update.window_increment_downstream_to_sidestream
          << ", upstream_to_sidestream="
          << update.window_increment_upstream_to_sidestream;
      downstream_to_sidestream_window_ =
          SaturatingAdd(downstream_to_sidestream_window_,
                        update.window_increment_downstream_to_sidestream);
      if (downstream_to_sidestream_window_ > 0) {
        downstream_to_sidestream_waker_.Wakeup();
      }
      upstream_to_sidestream_window_ =
          SaturatingAdd(upstream_to_sidestream_window_,
                        update.window_increment_upstream_to_sidestream);
      if (upstream_to_sidestream_window_ > 0) {
        upstream_to_sidestream_waker_.Wakeup();
      }
      MaybeSendStandaloneWindowUpdate();
    }
    // Handle request body drain initiation.
    if (parsed_response->request_drain_requests &&
        processing_mode().send_request_body && !c2s_writes_done_ &&
        !ext_proc_closed_c2s_ &&
        request_body_drain_state_ == BodyDrainState::kNotDraining) {
      GRPC_TRACE_LOG(ext_proc_filter, INFO)
          << DebugTag() << "initiating request body drain";
      request_body_drain_state_ = BodyDrainState::kDrainInFlight;
      downstream_to_sidestream_waker_.Wakeup();
      upb::Arena arena;
      auto drain_payload = CreateExtProcClientBodyRequest(
          arena.ptr(), /*body=*/"", /*attributes=*/nullptr,
          config().observability_mode, /*processing_mode=*/std::nullopt,
          /*end_of_stream=*/false, /*end_of_stream_without_message=*/false,
          /*drain_complete=*/true, MaybeGetClientWindowUpdate());
      if (!drain_payload.ok()) {
        HandleSideStreamStatus(drain_payload.status());
        return Failure{};
      }
      request_drain = std::move(*drain_payload);
    }
    // Handle response body drain initiation.
    if (parsed_response->request_drain_responses &&
        processing_mode().send_response_body && !is_trailers_only_ &&
        server_trailing_metadata_ == nullptr &&
        response_body_drain_state_ == BodyDrainState::kNotDraining) {
      GRPC_TRACE_LOG(ext_proc_filter, INFO)
          << DebugTag() << "initiating response body drain";
      response_body_drain_state_ = BodyDrainState::kDrainInFlight;
      upstream_to_sidestream_waker_.Wakeup();
      upb::Arena arena;
      auto drain_payload = CreateExtProcServerBodyRequest(
          arena.ptr(), /*body=*/"", /*attributes=*/nullptr,
          config().observability_mode, /*processing_mode=*/std::nullopt,
          /*drain_complete=*/true, MaybeGetClientWindowUpdate());
      if (!drain_payload.ok()) {
        HandleSideStreamStatus(drain_payload.status());
        return Failure{};
      }
      response_drain = std::move(*drain_payload);
    }
    response_value = std::move(parsed_response->response);
    return Success{};
  }();
  // Send any drain messages to the side-stream.
  auto maybe_send = [self = WeakRef()](std::optional<std::string> message) {
    const bool has_message = message.has_value();
    return If(
        has_message,
        [self, message = std::move(message)]() mutable {
          return self->SendMessageToSideStream(std::move(*message));
        },
        []() { return StatusFlag(Success{}); });
  };
  // If parsing failed, nothing is dispatched or sent.
  return If(!status.ok(), Immediate(StatusFlag(Failure{})), [&]() {
    // Dispatch the parsed response to the appropriate handler based on the
    // response type. The handler runs synchronously here; the returned
    // promise resolves once any resulting message has been pushed onto the
    // call, which provides flow control feedback before we read the next
    // response from the side-stream.
    auto handle_response = MatchPromise(
        std::move(response_value),
        [this](const ExtProcResponse::ImmediateResponse& response) {
          return HandleImmediateResponseFromSidestream(response);
        },
        [this](const ExtProcResponse::RequestHeaders& response) {
          return HandleClientInitialMetadataFromSidestream(response);
        },
        [this](const ExtProcResponse::ResponseHeaders& response) {
          return HandleServerInitialMetadataFromSidestream(response);
        },
        [this](const ExtProcResponse::ResponseTrailers& response) {
          return HandleServerTrailingMetadataFromSidestream(response);
        },
        [this](const ExtProcResponse::RequestBody& response) {
          return HandleClientMessageFromSidestream(response);
        },
        [this](const ExtProcResponse::ResponseBody& response) {
          return HandleServerMessageFromSidestream(response);
        },
        [](std::monostate) { return StatusFlag(Success{}); });
    // TryJoin polls the handler's promise first, so if the handler fails,
    // no drain messages are sent.
    return Map(
        TryJoin<ValueOrFailure>(std::move(handle_response),
                                TrySeq(maybe_send(std::move(request_drain)),
                                       maybe_send(std::move(response_drain)))),
        [](auto x) { return x.status(); });
  });
}

bool ExtProcFilter::ExtProcCall::HandleSideStreamStatus(absl::Status status) {
  if (side_stream_closed_latch_.is_set()) {
    return true;
  }
  side_stream_closed_latch_.Set();
  downstream_to_sidestream_waker_.Wakeup();
  upstream_to_sidestream_waker_.Wakeup();
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag() << "status received: " << status;
  const bool has_outstanding_messages =
      outstanding_c2s_messages_ > 0 || outstanding_s2c_messages_ > 0;
  // Check if a clean stream closure violated draining or message-in-flight
  // requirements.
  if (status.ok()) {
    if (!config().observability_mode) {
      const bool send_request_body = processing_mode().send_request_body;
      const bool send_response_body = processing_mode().send_response_body;
      if (request_body_drain_state_ == BodyDrainState::kDrainInFlight ||
          (send_request_body && !c2s_writes_done_ && !ext_proc_closed_c2s_ &&
           request_body_drain_state_ != BodyDrainState::kDrained)) {
        status = absl::InternalError("Stream closed cleanly without drain");
      } else if (response_body_drain_state_ == BodyDrainState::kDrainInFlight ||
                 (send_response_body && !is_trailers_only_ &&
                  (server_trailing_metadata_ == nullptr) &&
                  response_body_drain_state_ != BodyDrainState::kDrained)) {
        status = absl::InternalError("Stream closed cleanly without drain");
      } else if (has_outstanding_messages) {
        status = absl::InternalError(
            "Stream closed cleanly with outstanding messages");
      }
    }
  } else if (status.code() != absl::StatusCode::kInternal) {
    status = absl::InternalError(
        absl::StrCat("External processor stream failed: ", status.ToString()));
  }
  const bool fail_data_plane_stream = !status.ok() && !IsFailOpenAllowed();
  if (fail_data_plane_stream) {
    CancelCallWithError(status);
    return false;
  }
  // Not failing, so make sure we process any outstanding processors by
  // forwarding unmutated metadata.
  if (request_event_state_ == SideStreamRequestEventState::kExpectHeaders &&
      client_initial_metadata_ != nullptr) {
    (void)HandleClientInitialMetadataFromSidestream(
        ExtProcResponse::RequestHeaders{});
  }
  if (response_event_state_ == SideStreamResponseEventState::kExpectHeaders &&
      ((!is_trailers_only_ && server_initial_metadata_ != nullptr) ||
       (is_trailers_only_ && server_trailing_metadata_ != nullptr))) {
    (void)HandleServerInitialMetadataFromSidestream(
        ExtProcResponse::ResponseHeaders{});
  }
  if ((response_event_state_ ==
           SideStreamResponseEventState::kExpectBodyOrTrailers ||
       response_event_state_ ==
           SideStreamResponseEventState::kExpectTrailers) &&
      !is_trailers_only_ && server_trailing_metadata_ != nullptr) {
    (void)HandleServerTrailingMetadataFromSidestream(
        ExtProcResponse::ResponseTrailers{});
  }
  request_body_drain_state_ = BodyDrainState::kDrained;
  response_body_drain_state_ = BodyDrainState::kDrained;
  if (!request_body_drain_complete_latch_.is_set()) {
    request_body_drain_complete_latch_.Set();
  }
  if (!response_body_drain_complete_latch_.is_set()) {
    response_body_drain_complete_latch_.Set();
  }
  return true;
}

//
// Read-from-client Event Handlers
//

auto ExtProcFilter::ExtProcCall::HandleInitialMetadataFromClient(
    ClientMetadataHandle metadata) {
  client_initial_metadata_start_time_ = Timestamp::Now();
  client_initial_metadata_ = std::move(metadata);
  const bool send_request_headers = processing_mode().send_request_headers;
  absl::StatusOr<std::string> payload = "";
  if (send_request_headers) {
    // Construct ext_proc request for client initial metadata.
    // Include processing mode in the request if this is the first message
    // on the stream.
    std::optional<ExtProcProcessingMode> processing_mode;
    if (IsFirstMessageOnSideStream()) {
      processing_mode = config().processing_mode;
    }
    upb::Arena arena;
    EvaluateArgs args(client_initial_metadata_.get(),
                      ext_proc_filter_->per_channel_evaluate_args());
    auto* header_attributes = CreateExtProcAttributesProtoStruct(
        arena.ptr(), config().request_attributes, args,
        ext_proc_filter_->default_authority_.as_string_view(),
        ext_proc_filter_->sha256_peer_certificate_digest_);
    payload = CreateExtProcClientHeadersRequest(
        arena.ptr(), client_initial_metadata_.get(),
        config().forwarding_allowed_headers,
        config().forwarding_disallowed_headers, header_attributes,
        config().observability_mode, processing_mode,
        MaybeGetClientWindowUpdate());
  }
  // If request body will be sent later and request attributes are
  // configured, extract initial attributes from client metadata.
  else if (processing_mode().send_request_body &&
           !config().request_attributes.empty()) {
    EvaluateArgs args(client_initial_metadata_.get(),
                      ext_proc_filter_->per_channel_evaluate_args());
    request_attributes_ = CreateExtProcAttributesProtoStruct(
        request_attributes_arena_.ptr(), config().request_attributes, args,
        ext_proc_filter_->default_authority_.as_string_view(),
        ext_proc_filter_->sha256_peer_certificate_digest_);
  }
  const bool call_cancelled =
      !payload.ok() && !HandleSideStreamStatus(payload.status());
  const bool send_to_sidestream = send_request_headers && payload.ok() &&
                                  !side_stream_closed_latch_.is_set();
  return If(
      call_cancelled, Immediate(StatusFlag(Failure{})),
      TrySeq(
          // Forward initial metadata to backend if not waiting for side-stream
          // or running in observability mode.
          If(
              !send_to_sidestream || config().observability_mode,
              [self = WeakRef()]() {
                // client_initial_metadata_ will be null if payload creation
                // failed with fail-open enabled, in which case
                // HandleSideStreamStatus() has already forwarded the metadata
                // and started the child call.
                if (self->client_initial_metadata_ != nullptr) {
                  self->StartChildCall(
                      std::move(self->client_initial_metadata_));
                }
                return Immediate(StatusFlag(Success{}));
              },
              Immediate(StatusFlag(Success{}))),
          // Send client initial metadata payload to the side-stream.
          If(
              send_to_sidestream,
              [self = WeakRef(), payload = std::move(payload)]() mutable {
                GRPC_TRACE_LOG(ext_proc_filter, INFO)
                    << self->DebugTag()
                    << "Sending client initial metadata to sidestream";
                return self->SendMessageToSideStream(std::move(*payload));
              },
              [self = WeakRef()]() {
                GRPC_TRACE_LOG(ext_proc_filter, INFO)
                    << self->DebugTag()
                    << "Skipping client initial metadata (processing mode "
                       "disabled)";
                return Immediate(StatusFlag(Success{}));
              })));
}

auto ExtProcFilter::ExtProcCall::HandleMessageFromClient(
    MessageHandle message) {
  const bool send_request_body =
      processing_mode().send_request_body &&
      !side_stream_closed_latch_.is_set() &&
      request_body_drain_state_ == BodyDrainState::kNotDraining;
  absl::StatusOr<std::string> payload = "";
  int64_t message_size = 0;
  if (request_body_drain_state_ != BodyDrainState::kNotDraining) {
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << DebugTag() << "Client message in drain mode";
  } else if (!send_request_body) {
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << DebugTag()
        << "Client message non-processing mode (processing disabled or "
           "closed)";
  }
  // TODO(rishesh): If the external processor has already closed client
  // sends (via end_of_stream or end_of_stream_without_message in
  // ProcessingResponse), any subsequent message from the client cannot be
  // processed. Since message dropping is not yet supported in Call v3,
  // fail the call here. Remove this once PH2 is implemented.
  else if (ext_proc_closed_c2s_) {
    payload = absl::InternalError(
        "Client tried to send a message but external processor server has "
        "already force sent half close to the server");
  } else {
    // Construct message for sidestream.
    std::string message_bytes;
    if (message != nullptr) {
      message_bytes = message->payload()->JoinIntoString();
    }
    message_size = static_cast<int64_t>(message_bytes.size());
    if (!config().observability_mode) {
      ++outstanding_c2s_messages_;
      // If we are about to block on flow control, flush any pending client
      // window update now rather than piggybacking it on this payload, which
      // would hold it back until the window opens.
      if (downstream_to_sidestream_window_ <= 0) {
        MaybeSendStandaloneWindowUpdate();
      }
    }
    std::optional<ExtProcProcessingMode> processing_mode;
    if (IsFirstMessageOnSideStream()) {
      processing_mode = config().processing_mode;
    }
    upb::Arena arena;
    payload = CreateExtProcClientBodyRequest(
        arena.ptr(), message_bytes, request_attributes_,
        config().observability_mode, processing_mode,
        /*end_of_stream=*/false,
        /*end_of_stream_without_message=*/false,
        /*drain_complete=*/false, MaybeGetClientWindowUpdate());
    request_attributes_ = nullptr;
  }
  const bool call_cancelled =
      !payload.ok() && !HandleSideStreamStatus(payload.status());
  const bool send_to_sidestream =
      send_request_body && payload.ok() && !side_stream_closed_latch_.is_set();
  return If(
      call_cancelled, Immediate(StatusFlag(Failure{})),
      TrySeq(
          // Wait for request body drain to complete if in flight.
          If(
              request_body_drain_state_ == BodyDrainState::kDrainInFlight,
              [self = WeakRef()]() { return self->WaitForRequestBodyDrain(); },
              Immediate(StatusFlag(Success{}))),
          // Wait for downstream_to_sidestream_window_ to be positive (or for
          // flow control to no longer apply), then charge this message
          // against the window. Per gRFC A93, in GRPC body send mode a single
          // message may be sent whenever the window is positive, even if the
          // message is larger than the window, so the window may go negative.
          // ext_proc-level flow control does not apply in observability mode.
          If(
              send_to_sidestream && !config().observability_mode,
              [self = WeakRef(), message_size]() -> Poll<StatusFlag> {
                // If the side-stream has failed or a drain has started, this
                // message will not be sent on the side-stream.
                if (self->side_stream_closed_latch_.is_set() ||
                    self->request_body_drain_state_ !=
                        BodyDrainState::kNotDraining ||
                    self->ext_proc_send_state_ ==
                        SideStreamSendState::kSendFailed) {
                  return Success{};
                }
                if (self->downstream_to_sidestream_window_ <= 0) {
                  self->downstream_to_sidestream_waker_ =
                      GetContext<Activity>()->MakeNonOwningWaker();
                  return Pending{};
                }
                self->downstream_to_sidestream_window_ -= message_size;
                if (self->downstream_to_sidestream_window_ <= 0) {
                  self->MaybeSendStandaloneWindowUpdate();
                }
                return Success{};
              },
              Immediate(StatusFlag(Success{}))),
          // Send client message payload to the side-stream, then forward it to
          // the backend if not waiting for side-stream or running in
          // observability mode. In observability mode, per gRFC A93, the
          // message must not proceed on the data plane until the side-stream
          // write completes, so that HTTP/2 flow control push-back on the
          // side-stream propagates to the originator of the message.
          // Note: This must be a factory rather than an If() so that the push
          // happens only after the previous steps complete; If() with a bool
          // condition invokes its factory eagerly upon construction.
          [self = WeakRef(), payload = std::move(payload),
           message = std::move(message), send_to_sidestream,
           forward =
               !send_to_sidestream || config().observability_mode]() mutable {
            return Seq(
                If(
                    send_to_sidestream,
                    [self, payload = std::move(payload)]() mutable {
                      self->first_body_message_sent_ = true;
                      // Drains do not apply in observability mode.
                      const BodyDrainState* drain_state = nullptr;
                      if (self->config().observability_mode) {
                        GRPC_TRACE_LOG(ext_proc_filter, INFO)
                            << self->DebugTag()
                            << "Client message observability mode";
                      } else {
                        drain_state = &self->request_body_drain_state_;
                      }
                      return self->SendMessageToSideStream(std::move(*payload),
                                                           drain_state);
                    },
                    Immediate(StatusFlag(Success{}))),
                // Failure means the message was not sent because a request
                // body drain started after it was read. The ext_proc server
                // will not echo it back, so forward it once the drain
                // completes, after any messages that the ext_proc server does
                // echo back.
                [self, message = std::move(message),
                 forward](StatusFlag sent) mutable {
                  if (!sent.ok()) --self->outstanding_c2s_messages_;
                  return TrySeq(
                      If(
                          !sent.ok(),
                          [self]() { return self->WaitForRequestBodyDrain(); },
                          Immediate(StatusFlag(Success{}))),
                      // Wait for the child call to be started before
                      // forwarding, since the message may be read before the
                      // ext_proc server has responded to the request headers.
                      [self, message = std::move(message),
                       forward = forward || !sent.ok()]() mutable {
                        return If(
                            forward,
                            [self, message = std::move(message)]() mutable {
                              return Seq(self->child_call_started_latch_.Wait(),
                                         [self, message = std::move(message)](
                                             Empty) mutable {
                                           return self->initiator_
                                               .SpawnPushMessageWithWaiting(
                                                   std::move(message));
                                         });
                            },
                            Immediate(StatusFlag(Success{})));
                      });
                });
          }));
}

auto ExtProcFilter::ExtProcCall::HandleHalfCloseFromClient() {
  client_half_close_start_time_ = Timestamp::Now();
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << DebugTag() << "HandleHalfCloseFromClient invoked";
  c2s_writes_done_ = true;
  const bool send_request_body =
      processing_mode().send_request_body && !ext_proc_closed_c2s_ &&
      !side_stream_closed_latch_.is_set() &&
      request_body_drain_state_ == BodyDrainState::kNotDraining;
  absl::StatusOr<std::string> payload = "";
  if (send_request_body) {
    if (!config().observability_mode) {
      ++outstanding_c2s_messages_;
    }
    std::optional<ExtProcProcessingMode> processing_mode;
    if (IsFirstMessageOnSideStream()) {
      processing_mode = config().processing_mode;
    }
    upb::Arena arena;
    payload = CreateExtProcClientBodyRequest(
        arena.ptr(), /*body=*/"", request_attributes_,
        config().observability_mode, processing_mode,
        /*end_of_stream=*/true,
        /*end_of_stream_without_message=*/true,
        /*drain_complete=*/false, MaybeGetClientWindowUpdate());
    request_attributes_ = nullptr;
  }
  const bool call_cancelled =
      !payload.ok() && !HandleSideStreamStatus(payload.status());
  const bool send_to_sidestream =
      send_request_body && payload.ok() && !side_stream_closed_latch_.is_set();
  return If(
      call_cancelled, Immediate(StatusFlag(Failure{})),
      TrySeq(
          // Wait for request body drain to complete if in flight.
          If(
              request_body_drain_state_ == BodyDrainState::kDrainInFlight,
              [self = WeakRef()]() { return self->WaitForRequestBodyDrain(); },
              Immediate(StatusFlag(Success{}))),
          // Forward half-close to backend if not waiting for side-stream
          // or running in observability mode. This is a promise factory
          // so that the half-close is not forwarded until the drain wait
          // above completes. Wait for the child call to be started first,
          // since if the client half-closes without sending any message,
          // the half-close may be read before the ext_proc server has
          // responded to the request headers. (Any message forwarded before
          // the half-close has already waited for the child call.)
          [self = WeakRef(), send_to_sidestream]() {
            return If(
                !send_to_sidestream || self->config().observability_mode,
                [self]() {
                  return Map(self->child_call_started_latch_.Wait(),
                             [self](Empty) {
                               self->initiator_.SpawnFinishSends();
                               return StatusFlag(Success{});
                             });
                },
                Immediate(StatusFlag(Success{})));
          },
          // Send client half-close payload to the side-stream.
          [self = WeakRef(), payload = std::move(payload),
           send_to_sidestream]() mutable {
            return Seq(If(
                           send_to_sidestream,
                           [self, payload = std::move(payload)]() mutable {
                             self->first_body_message_sent_ = true;
                             // Drains do not apply in observability mode.
                             const BodyDrainState* drain_state = nullptr;
                             if (!self->config().observability_mode) {
                               drain_state = &self->request_body_drain_state_;
                             }
                             return self->SendMessageToSideStream(
                                 std::move(*payload), drain_state);
                           },
                           Immediate(StatusFlag(Success{}))),
                       // Failure means the half-close was not sent because a
                       // request body drain started after it was read. The
                       // ext_proc server will not echo it back, so forward it
                       // once the drain completes.
                       [self](StatusFlag sent) {
                         if (!sent.ok()) --self->outstanding_c2s_messages_;
                         return If(
                             !sent.ok(),
                             [self]() {
                               return TrySeq(
                                   self->WaitForRequestBodyDrain(), [self]() {
                                     return Map(
                                         self->child_call_started_latch_.Wait(),
                                         [self](Empty) {
                                           self->initiator_.SpawnFinishSends();
                                           return StatusFlag(Success{});
                                         });
                                   });
                             },
                             Immediate(StatusFlag(Success{})));
                       });
          }));
}

//
// Read-from-server Event Handlers
//

auto ExtProcFilter::ExtProcCall::HandleInitialMetadataFromServer(
    std::optional<ServerMetadataHandle> metadata) {
  server_initial_metadata_start_time_ = Timestamp::Now();
  const bool is_trailers_only =
      !metadata.has_value() ||
      (*metadata)->get(GrpcTrailersOnly()).value_or(false);
  if (is_trailers_only) {
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << DebugTag() << "No server initial metadata (trailers-only response)";
    is_trailers_only_ = true;
  } else {
    server_initial_metadata_ = std::move(*metadata);
  }
  const bool send_response_headers =
      !is_trailers_only && processing_mode().send_response_headers &&
      !side_stream_closed_latch_.is_set() &&
      response_body_drain_state_ == BodyDrainState::kNotDraining;
  absl::StatusOr<std::string> payload = "";
  if (send_response_headers) {
    // Include processing mode if this is the first message on the
    // stream.
    std::optional<ExtProcProcessingMode> processing_mode;
    if (IsFirstMessageOnSideStream()) {
      processing_mode = config().processing_mode;
    }
    upb::Arena arena;
    payload = CreateExtProcServerHeadersRequest(
        arena.ptr(), server_initial_metadata_.get(),
        config().forwarding_allowed_headers,
        config().forwarding_disallowed_headers,
        /*attributes=*/nullptr, config().observability_mode, processing_mode,
        /*end_of_stream=*/false, MaybeGetClientWindowUpdate());
  }
  const bool call_cancelled =
      !payload.ok() && !HandleSideStreamStatus(payload.status());
  const bool send_to_sidestream = send_response_headers && payload.ok() &&
                                  !side_stream_closed_latch_.is_set();
  return If(
      call_cancelled, Immediate(StatusFlag(Failure{})),
      TrySeq(
          // Forward server initial metadata downstream to client if not
          // trailers-only and not waiting for side-stream or in observability
          // mode.
          If(
              !is_trailers_only &&
                  (!send_to_sidestream || config().observability_mode),
              [self = WeakRef()]() {
                // server_initial_metadata_ will be null if payload creation
                // failed with fail-open enabled, in which case
                // HandleSideStreamStatus() has already forwarded the metadata.
                if (self->server_initial_metadata_ != nullptr) {
                  self->handler_.PushServerInitialMetadata(
                      std::move(self->server_initial_metadata_));
                }
                return Immediate(StatusFlag(Success{}));
              },
              Immediate(StatusFlag(Success{}))),
          // Send server initial metadata payload to the side-stream.
          If(
              send_to_sidestream,
              [self = WeakRef(), payload = std::move(payload)]() mutable {
                GRPC_TRACE_LOG(ext_proc_filter, INFO)
                    << self->DebugTag()
                    << "Sending server initial metadata (observability_mode="
                    << (self->config().observability_mode ? "true" : "false")
                    << ")";
                return self->SendMessageToSideStream(std::move(*payload));
              },
              [self = WeakRef(), is_trailers_only]() {
                if (!is_trailers_only) {
                  GRPC_TRACE_LOG(ext_proc_filter, INFO)
                      << self->DebugTag()
                      << "Skipping server initial metadata (processing "
                         "disabled or stream closed)";
                }
                return Immediate(StatusFlag(Success{}));
              })));
}

auto ExtProcFilter::ExtProcCall::HandleTrailingMetadataFromServer(
    ServerMetadataHandle metadata) {
  server_trailing_metadata_start_time_ = Timestamp::Now();
  server_trailing_metadata_ = std::move(metadata);
  const bool send_metadata =
      (is_trailers_only_ || IsStatusOk(*server_trailing_metadata_)) &&
      !side_stream_closed_latch_.is_set() &&
      response_body_drain_state_ == BodyDrainState::kNotDraining &&
      (is_trailers_only_ ? processing_mode().send_response_headers
                         : processing_mode().send_response_trailers);
  absl::StatusOr<std::string> payload = "";
  if (send_metadata) {
    // Include processing mode if this is the first message on
    // the stream.
    std::optional<ExtProcProcessingMode> processing_mode;
    if (IsFirstMessageOnSideStream()) {
      processing_mode = config().processing_mode;
    }
    upb::Arena arena;
    payload = is_trailers_only_
                  ? CreateExtProcServerHeadersRequest(
                        arena.ptr(), server_trailing_metadata_.get(),
                        config().forwarding_allowed_headers,
                        config().forwarding_disallowed_headers,
                        /*attributes=*/nullptr, config().observability_mode,
                        processing_mode, /*end_of_stream=*/true,
                        MaybeGetClientWindowUpdate())
                  : CreateExtProcServerTrailersRequest(
                        arena.ptr(), server_trailing_metadata_.get(),
                        config().forwarding_allowed_headers,
                        config().forwarding_disallowed_headers,
                        /*attributes=*/nullptr, config().observability_mode,
                        processing_mode, MaybeGetClientWindowUpdate());
  }
  const bool call_cancelled =
      !payload.ok() && !HandleSideStreamStatus(payload.status());
  const bool send_to_sidestream =
      send_metadata && payload.ok() && !side_stream_closed_latch_.is_set();
  return If(
      call_cancelled, Immediate(StatusFlag(Failure{})),
      TrySeq(
          // Wait for response body drain to complete if in flight.
          If(
              response_body_drain_state_ == BodyDrainState::kDrainInFlight,
              [self = WeakRef()]() {
                GRPC_TRACE_LOG(ext_proc_filter, INFO)
                    << self->DebugTag()
                    << "Waiting for response body drain before handling server "
                       "trailing metadata";
                return self->WaitForResponseBodyDrain();
              },
              Immediate(StatusFlag(Success{}))),
          // Send server trailing metadata payload to the side-stream.
          // In observability mode, this must happen before forwarding the
          // trailing metadata downstream: forwarding completes the call,
          // after which this send may never run. Once the write is accepted,
          // deferred_close_timeout keeps the side-stream alive to flush it.
          If(
              send_to_sidestream,
              [self = WeakRef(), payload = std::move(payload)]() mutable {
                GRPC_TRACE_LOG(ext_proc_filter, INFO)
                    << self->DebugTag()
                    << "Sending server trailing metadata (observability_mode="
                    << (self->config().observability_mode ? "true" : "false")
                    << ")";
                return self->SendMessageToSideStream(std::move(*payload));
              },
              [self = WeakRef(), send_metadata]() {
                if (!send_metadata) {
                  GRPC_TRACE_LOG(ext_proc_filter, INFO)
                      << self->DebugTag()
                      << "Skipping server trailing metadata (processing "
                         "disabled or stream closed)";
                }
                return Immediate(StatusFlag(Success{}));
              }),
          // Forward server trailing metadata downstream to client if not
          // waiting for side-stream or running in observability mode.
          [self = WeakRef(),
           forward = !send_to_sidestream || config().observability_mode]() {
            // server_trailing_metadata_ will be null if payload creation
            // failed with fail-open enabled, in which case
            // HandleSideStreamStatus() has already forwarded the metadata.
            if (forward && self->server_trailing_metadata_ != nullptr) {
              self->handler_.PushServerTrailingMetadata(
                  std::move(self->server_trailing_metadata_));
            }
            return Immediate(StatusFlag(Success{}));
          }));
}

//
// ExtProcFilter::ExtProcCall Server Message Processing
//

auto ExtProcFilter::ExtProcCall::HandleMessageFromServer(
    MessageHandle message) {
  const bool send_body =
      processing_mode().send_response_body &&
      !side_stream_closed_latch_.is_set() &&
      response_body_drain_state_ == BodyDrainState::kNotDraining;
  absl::StatusOr<std::string> payload = "";
  int64_t message_size = 0;
  if (response_body_drain_state_ != BodyDrainState::kNotDraining) {
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << DebugTag() << "Server message in drain mode";
  } else if (!send_body) {
    GRPC_TRACE_LOG(ext_proc_filter, INFO)
        << DebugTag() << "Server message non-processing mode";
  } else {
    // Construct message for sidestream.
    std::string message_bytes;
    if (message != nullptr) {
      message_bytes = message->payload()->JoinIntoString();
    }
    message_size = static_cast<int64_t>(message_bytes.size());
    if (!config().observability_mode) {
      ++outstanding_s2c_messages_;
      // If we are about to block on flow control, flush any pending client
      // window update now rather than piggybacking it on this payload, which
      // would hold it back until the window opens.
      if (upstream_to_sidestream_window_ <= 0) {
        MaybeSendStandaloneWindowUpdate();
      }
    }
    std::optional<ExtProcProcessingMode> processing_mode;
    if (IsFirstMessageOnSideStream()) {
      processing_mode = config().processing_mode;
    }
    upb::Arena arena;
    payload = CreateExtProcServerBodyRequest(
        arena.ptr(), message_bytes, /*attributes=*/nullptr,
        config().observability_mode, processing_mode,
        /*drain_complete=*/false, MaybeGetClientWindowUpdate());
  }
  const bool call_cancelled =
      !payload.ok() && !HandleSideStreamStatus(payload.status());
  const bool send_to_sidestream =
      send_body && payload.ok() && !side_stream_closed_latch_.is_set();
  return If(
      call_cancelled, Immediate(StatusFlag(Failure{})),
      TrySeq(
          // Wait for response body drain to complete if in flight.
          If(
              response_body_drain_state_ == BodyDrainState::kDrainInFlight,
              [self = WeakRef()]() { return self->WaitForResponseBodyDrain(); },
              Immediate(StatusFlag(Success{}))),
          // Wait for upstream_to_sidestream_window_ to be positive (or for
          // flow control to no longer apply), then charge this message
          // against the window. Per gRFC A93, in GRPC body send mode a single
          // message may be sent whenever the window is positive, even if the
          // message is larger than the window, so the window may go negative.
          // ext_proc-level flow control does not apply in observability mode.
          If(
              send_to_sidestream && !config().observability_mode,
              [self = WeakRef(), message_size]() -> Poll<StatusFlag> {
                // If the side-stream has failed or a drain has started, this
                // message will not be sent on the side-stream.
                if (self->side_stream_closed_latch_.is_set() ||
                    self->response_body_drain_state_ !=
                        BodyDrainState::kNotDraining ||
                    self->ext_proc_send_state_ ==
                        SideStreamSendState::kSendFailed) {
                  return Success{};
                }
                if (self->upstream_to_sidestream_window_ <= 0) {
                  self->upstream_to_sidestream_waker_ =
                      GetContext<Activity>()->MakeNonOwningWaker();
                  return Pending{};
                }
                self->upstream_to_sidestream_window_ -= message_size;
                if (self->upstream_to_sidestream_window_ <= 0) {
                  self->MaybeSendStandaloneWindowUpdate();
                }
                return Success{};
              },
              Immediate(StatusFlag(Success{}))),
          // Send server message payload to the side-stream, then forward it
          // downstream to client if not waiting for side-stream or running in
          // observability mode. In observability mode, per gRFC A93, the
          // message must not proceed on the data plane until the side-stream
          // write completes, so that HTTP/2 flow control push-back on the
          // side-stream propagates to the originator of the message.
          // Note: This must be a factory rather than an If() so that the push
          // starts only after the previous steps complete; If() with a bool
          // condition invokes its factory eagerly upon construction, and
          // PushMessage() begins the push when the promise is created.
          [self = WeakRef(), payload = std::move(payload),
           message = std::move(message), send_to_sidestream,
           forward =
               !send_to_sidestream || config().observability_mode]() mutable {
            return Seq(
                If(
                    send_to_sidestream,
                    [self, payload = std::move(payload)]() mutable {
                      self->first_body_message_sent_ = true;
                      // Drains do not apply in observability mode.
                      const BodyDrainState* drain_state = nullptr;
                      if (self->config().observability_mode) {
                        GRPC_TRACE_LOG(ext_proc_filter, INFO)
                            << self->DebugTag()
                            << "Server message observability mode";
                      } else {
                        drain_state = &self->response_body_drain_state_;
                      }
                      return self->SendMessageToSideStream(std::move(*payload),
                                                           drain_state);
                    },
                    Immediate(StatusFlag(Success{}))),
                // Failure means the message was not sent because a response
                // body drain started after it was read. The ext_proc server
                // will not echo it back, so forward it once the drain
                // completes, after any messages that the ext_proc server does
                // echo back.
                [self, message = std::move(message),
                 forward](StatusFlag sent) mutable {
                  if (!sent.ok()) --self->outstanding_s2c_messages_;
                  return TrySeq(
                      If(
                          !sent.ok(),
                          [self]() { return self->WaitForResponseBodyDrain(); },
                          Immediate(StatusFlag(Success{}))),
                      [self, message = std::move(message),
                       forward = forward || !sent.ok()]() mutable {
                        return If(
                            forward,
                            [self, message = std::move(message)]() mutable {
                              return self->handler_.PushMessage(
                                  std::move(message));
                            },
                            Immediate(StatusFlag(Success{})));
                      });
                });
          }));
}

// Handle the read-from-client loop on handler_.
// Called when the ExtProcCall is created.
//
// Handles client initial metadata, client messages, and half-close.
// Sends each event to the ext_proc side-stream and/or to the server,
// based on the configuration.
auto ExtProcFilter::ExtProcCall::HandleReadFromClientLoop() {
  return TrySeq(
      handler_.PullClientInitialMetadata(),
      [self = WeakRef()](ClientMetadataHandle metadata) {
        return self->HandleInitialMetadataFromClient(std::move(metadata));
      },
      [self = WeakRef()]() {
        return ForEach(
            MessagesFrom(self->handler_), [self](MessageHandle message) {
              return self->HandleMessageFromClient(std::move(message));
            });
      },
      [self = WeakRef()]() { return self->HandleHalfCloseFromClient(); });
}

// Handle the read-from-server loop on handler_.
// Called when the ExtProcCall is created.
//
// Handles server initial metadata, server messages, and server
// trailing metadata received from the initiator_ activity.
// Sends each event to the ext_proc side-stream and/or to the client,
// based on the configuration.
auto ExtProcFilter::ExtProcCall::HandleReadFromServerActivityLoop() {
  return Seq(
      TrySeq(
          server_initial_metadata_latch_.Wait(),
          [self = WeakRef()](std::optional<ServerMetadataHandle> metadata) {
            const bool has_md = metadata.has_value();
            return TrySeq(
                self->HandleInitialMetadataFromServer(std::move(metadata)),
                If(
                    has_md,
                    [self]() {
                      return ForEach(
                          std::move(self->server_to_client_messages_.receiver),
                          [self](MessageHandle message) {
                            return self->HandleMessageFromServer(
                                std::move(message));
                          });
                    },
                    Immediate(StatusFlag(Success{}))));
          }),
      server_trailing_metadata_latch_.Wait(),
      [self = WeakRef()](ServerMetadataHandle metadata) {
        return self->HandleTrailingMetadataFromServer(std::move(metadata));
      });
}

// Continuously pulls response messages from the external processor side-stream
// and dispatches them until the stream closes or an error occurs.
auto ExtProcFilter::ExtProcCall::HandleReadFromSideStreamLoop() {
  return TrySeq(
      // Loop reading response messages from the side-stream until
      // end-of-stream or error.
      Loop([self = WeakRef()]() {
        return Seq(
            // Pull the next response message from the streaming call.
            If(self->streaming_call_ == nullptr,
               Immediate(std::optional<std::string>()),
               [self]() { return self->streaming_call_->PullMessage(); }),
            // Process the message; stop loop if end-of-stream (nullopt) or
            // error.
            [self](std::optional<std::string> msg) {
              const bool is_end_of_stream = !msg.has_value();
              return If(
                  is_end_of_stream, Immediate(LoopCtl<StatusFlag>(Success{})),
                  [self, msg = std::move(msg)]() mutable {
                    return Map(self->ProcessSideStreamResponse(std::move(*msg)),
                               [](StatusFlag status) -> LoopCtl<StatusFlag> {
                                 if (!status.ok()) return Failure{};
                                 return Continue();
                               });
                  });
            });
      }),
      // Once the message loop ends, pull the side-stream's final status and
      // handle it. A loop failure has already been reported (either to
      // HandleSideStreamStatus() or straight to CancelCallWithError()), so we
      // stop here: handling it a second time would re-run the fail-open path
      // on a call that we have already failed.
      [self = WeakRef()]() {
        return Map(
            // Obtain the side-stream's final status, synthesizing one if
            // the stream is already gone.
            If(self->streaming_call_ == nullptr,
               Immediate(absl::InternalError("Side stream unavailable")),
               [self]() {
                 return self->streaming_call_->PullServerTrailingMetadata();
               }),
            [self](absl::Status status) -> StatusFlag {
              GRPC_TRACE_LOG(ext_proc_filter, INFO)
                  << self->DebugTag()
                  << "HandleReadFromSideStreamLoop finished with status: "
                  << status;
              return StatusFlag(self->HandleSideStreamStatus(status));
            });
      });
}

// Runs the client-read, server-read, and side-stream-read loops until all
// complete.
auto ExtProcFilter::ExtProcCall::Run() {
  return Map(TryJoin<absl::StatusOr>(HandleReadFromClientLoop(),
                                     HandleReadFromServerActivityLoop(),
                                     HandleReadFromSideStreamLoop()),
             [](const auto& res) { return res.status(); });
}

//
// ExtProcFilter
//

const grpc_channel_filter ExtProcFilter::kFilterVtable = MakePromiseBasedFilter<
    ExtProcFilter, FilterEndpoint::kClient,
    kFilterExaminesServerInitialMetadata | kFilterExaminesOutboundMessages |
        kFilterExaminesInboundMessages | kFilterExaminesCallContext>();

absl::StatusOr<RefCountedPtr<ExtProcFilter>> ExtProcFilter::Create(
    const ChannelArgs& args, ChannelFilter::Args filter_args) {
  if (filter_args.config() == nullptr) {
    return absl::InvalidArgumentError("ext_proc filter config is missing");
  }
  if (filter_args.config()->type() != Config::Type()) {
    return absl::InternalError("ext_proc filter config has wrong type");
  }
  auto config = filter_args.config().TakeAsSubclass<const Config>();
  return MakeRefCounted<ExtProcFilter>(args, std::move(config));
}

ExtProcFilter::ExtProcFilter(const ChannelArgs& args,
                             RefCountedPtr<const Config> config)
    : V3InterceptorToV2Bridge<ExtProcFilter>(args),
      is_server_(args.GetBool(GRPC_ARG_IS_SERVER_FILTER_STACK).value_or(false)),
      config_(std::move(config)),
      event_engine_(
          args.GetObjectRef<grpc_event_engine::experimental::EventEngine>()),
      default_authority_([&]() -> Slice {
        // On the server, :authority always comes from the incoming request.
        if (is_server_) return Slice();
        if (auto authority = args.GetString(GRPC_ARG_DEFAULT_AUTHORITY);
            authority.has_value()) {
          return Slice::FromCopiedString(*authority);
        }
        return Slice::FromCopiedString(
            CoreConfiguration::Get().resolver_registry().GetDefaultAuthority(
                args.GetString(GRPC_ARG_SERVER_URI).value_or("")));
      }()),
      stats_plugin_group_(
          args.GetObjectRef<GlobalStatsPluginRegistry::StatsPluginGroup>()),
      telemetry_storage_([&]() -> TelemetryStorage {
        if (stats_plugin_group_ == nullptr) return std::monostate{};
        auto scope = stats_plugin_group_->GetCollectionScope();
        if (scope == nullptr) return std::monostate{};
        if (is_server_) {
          return ServerTelemetryDomain::GetStorage(std::move(scope));
        }
        return ClientTelemetryDomain::GetStorage(
            std::move(scope), args.GetString(GRPC_ARG_SERVER_URI).value_or(""));
      }()) {
  if (is_server_) {
    auth_context_ = args.GetObjectRef<grpc_auth_context>();
    per_channel_evaluate_args_.emplace(auth_context_.get(), args);
    if (std::find(config_->request_attributes.begin(),
                  config_->request_attributes.end(),
                  "connection.sha256_peer_certificate_digest") !=
        config_->request_attributes.end()) {
      sha256_peer_certificate_digest_ =
          ComputeSha256PeerCertificateDigest(auth_context_.get());
    }
  }
}

void ExtProcFilter::Orphaned() {
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << "ExtProcFilter " << this << " Orphaned()";
  event_engine_.reset();
  config_.reset();
  per_channel_evaluate_args_.reset();
  auth_context_.reset();
  stats_plugin_group_.reset();
  telemetry_storage_ = std::monostate{};
}

ExtProcFilter::~ExtProcFilter() {
  GRPC_TRACE_LOG(ext_proc_filter, INFO)
      << "ExtProcFilter " << this << " destroyed";
}

void ExtProcFilter::RecordDuration(ClientTelemetryDomain::DoubleHistogramHandle<
                                       ExponentialDoubleHistogramShape>
                                       client_metric,
                                   ServerTelemetryDomain::DoubleHistogramHandle<
                                       ExponentialDoubleHistogramShape>
                                       server_metric,
                                   double duration_seconds) const {
  Match(
      telemetry_storage_, [](const std::monostate&) {},
      [this, duration_seconds,
       client_metric](const InstrumentStorageRefPtr<ClientTelemetryDomain>& s) {
        if (s != nullptr) {
          s->Increment(client_metric, duration_seconds,
                       stats_plugin_group_->GetInstrumentRecorder());
        }
      },
      [this, duration_seconds,
       server_metric](const InstrumentStorageRefPtr<ServerTelemetryDomain>& s) {
        if (s != nullptr) {
          s->Increment(server_metric, duration_seconds,
                       stats_plugin_group_->GetInstrumentRecorder());
        }
      });
}

void ExtProcFilter::RecordClientHeadersDuration(double duration_seconds) const {
  RecordDuration(ClientTelemetryDomain::kClientHeadersDuration,
                 ServerTelemetryDomain::kClientHeadersDuration,
                 duration_seconds);
}

void ExtProcFilter::RecordClientHalfCloseDuration(
    double duration_seconds) const {
  RecordDuration(ClientTelemetryDomain::kClientHalfCloseDuration,
                 ServerTelemetryDomain::kClientHalfCloseDuration,
                 duration_seconds);
}

void ExtProcFilter::RecordServerHeadersDuration(double duration_seconds) const {
  RecordDuration(ClientTelemetryDomain::kServerHeadersDuration,
                 ServerTelemetryDomain::kServerHeadersDuration,
                 duration_seconds);
}

void ExtProcFilter::RecordServerTrailersDuration(
    double duration_seconds) const {
  RecordDuration(ClientTelemetryDomain::kServerTrailersDuration,
                 ServerTelemetryDomain::kServerTrailersDuration,
                 duration_seconds);
}

void ExtProcFilter::InterceptCall(UnstartedCallHandler unstarted_call_handler) {
  if (!IsProcessingEnabled(config_->processing_mode)) {
    PassThrough(std::move(unstarted_call_handler));
    return;
  }
  CallHandler handler = Consume(std::move(unstarted_call_handler));
  handler.SpawnGuarded(
      "ext_proc_call",
      [handler, ext_proc_filter = RefAsSubclass<ExtProcFilter>()]() mutable {
        GRPC_TRACE_LOG(ext_proc_filter, INFO)
            << "[" << Activity::current()->DebugTag()
            << " ext_proc_filter=" << ext_proc_filter.get()
            << "] InterceptCall promise chain start";
        auto ext_proc_call = MakeRefCounted<ExtProcCall>(
            ext_proc_filter, ext_proc_filter->channel()->transport(), handler);
        return ext_proc_call->Run();
      });
}

}  // namespace grpc_core

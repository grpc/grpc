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

#include "src/core/ext/transport/chttp2/transport/http2_client_transport.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/slice.h>
#include <grpc/grpc.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/status.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/time.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/call_filters.h"
#include "src/core/call/call_spine.h"
#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/channelz/channelz.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_manager.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport.h"
#include "src/core/ext/transport/chttp2/transport/read_context.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/seq.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/transport/call_final_info.h"
#include "src/core/lib/transport/transport_framing_endpoint_extension.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/util/crash.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "test/core/event_engine/fuzzing_event_engine/fuzzing_event_engine.h"
#include "test/core/test_util/mock_endpoint.h"
#include "test/core/transport/chttp2/http2_common_test_inputs.h"
#include "test/core/transport/chttp2/http2_frame_test_helper.h"
#include "test/core/transport/util/transport_test.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace http2 {
namespace testing {

using EventEngineSlice = grpc_event_engine::experimental::Slice;
using ::testing::MockFunction;
using ::testing::StrictMock;

constexpr absl::string_view kConnectionClosed = "Connection closed";
constexpr absl::string_view kPeerString =
    ":path: /demo.Service/Step, PeerString: ipv4:127.0.0.1:12345, "
    "GrpcStatusFromWire: true";

using EventSequenceEndpoint = util::testing::EventSequenceEndpoint;

class Http2ClientTransportTest : public Http2TransportTest {
 public:
  Http2ClientTransportTest() = default;

  Http2ClientTransportTest(const Http2ClientTransportTest&) = delete;
  Http2ClientTransportTest& operator=(const Http2ClientTransportTest&) = delete;
  Http2ClientTransportTest(Http2ClientTransportTest&&) = delete;
  Http2ClientTransportTest& operator=(Http2ClientTransportTest&&) = delete;

 protected:
  // Initializes the transport with the given channel args.
  void InitTransport(ChannelArgs channel_args,
                     absl::AnyInvocable<void(absl::StatusOr<uint32_t>)>
                         on_receive_settings = nullptr) {
    client_transport_ = MakeOrphanable<Http2ClientTransport>(
        std::move(endpoint()->promise_endpoint()), std::move(channel_args),
        event_engine(), std::move(on_receive_settings));
  }

  void SpawnTransportLoopsAndExchangeSettings() {
    ExecCtx ctx;
    std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
    AddTransportStartExpectations(step.get());
    client_transport_->SpawnTransportLoops();
    step->Wait();
    // This tick ensures that settings ack is read by the ReadLoop. This is
    // needed as the ReadLoop stalls after reading the first settings frame and
    // re-starts after sending the first settings ack frame.
    event_engine()->Tick();
  }

  void SpawnTransportLoops() { client_transport_->SpawnTransportLoops(); }

  void AddTransportStartExpectations(EventSequenceEndpoint::Step* step) {
    step->ThenExpectWrite({
        EventEngineSlice(
            grpc_slice_from_copied_string(GRPC_CHTTP2_CLIENT_CONNECT_STRING)),
        helper_.SerializedDefaultClientSettingsFrame(),
    });

    step->ThenPerformRead({helper_.SerializedDefaultServerSettingsFrame(),
                           helper_.SerializedSettingsFrameAck()});

    step->ThenExpectWrite({
        helper_.SerializedSettingsFrameAck(),
    });
  }

  void AddTransportCloseExpectations(EventSequenceEndpoint::Step* step) {
    step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
    step->ThenExpectWrite({
        helper_.SerializedGoawayFrame(
            /*debug_data=*/kConnectionClosed, /*last_stream_id=*/0,
            /*error_code=*/
            static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
    });
  }

  CallInitiator StartCall(ClientMetadataHandle initial_metadata) {
    CallInitiatorAndHandler call = MakeCall(std::move(initial_metadata));
    client_transport_->StartCall(call.handler.StartCall());
    return call.initiator;
  }

  // To allow access to protected members of TransportTest
  Http2ClientTransport* client_transport() const {
    return client_transport_.get();
  }

  OrphanablePtr<Http2ClientTransport> client_transport_;
};

////////////////////////////////////////////////////////////////////////////////
// Creation Test

TEST_F(Http2ClientTransportTest, TestHttp2ClientTransportObjectCreation) {
  // Event Engine      : FuzzingEventEngine
  // This test asserts :
  // 1. Tests Http2ClientTransport object creation and destruction. The object
  // creation itself begins the ReadLoop and the WriteLoop.
  // 2. Assert if the ReadLoop was invoked correctly or not.
  // 3. Tests trivial functions GetTransportName() , server_transport() and
  // client_transport().

  LOG(INFO) << "TestHttp2ClientTransportObjectCreation Begin";
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  EXPECT_EQ(client_transport_->filter_stack_transport(), nullptr);
  EXPECT_NE(client_transport_->client_transport(), nullptr);
  EXPECT_EQ(client_transport_->server_transport(), nullptr);
  EXPECT_EQ(client_transport_->GetTransportName(), "http2");

  std::unique_ptr<channelz::ZTrace> trace =
      client_transport()->GetZTrace("transport_frames");
  EXPECT_NE(trace, nullptr);

  RefCountedPtr<channelz::SocketNode> socket_node =
      client_transport()->GetSocketNode();
  EXPECT_NE(socket_node, nullptr);

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenPerformRead(
      {helper_.SerializedDataFrame(
           /*payload=*/"Hello!", /*stream_id=*/9, /*end_stream=*/false),
       helper_.SerializedDataFrame(
           /*payload=*/"Bye!", /*stream_id=*/11, /*end_stream=*/true)});
  step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/RFC9113::kUnknownStreamId, /*last_stream_id=*/0,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kProtocolError)),
  });
  step->Wait();

  // Uncomment this when you want to see ChannelZ Postmortem.
  // FAIL() << "Intentionally failing to display channelz data";

  // The stream object would have been deallocated already.
  // However, we would still have accounting of DATA frame message bytes written
  // in the transport flow control.
  // We did not write a DATA frame with a payload.
  EXPECT_EQ(client_transport()->TestOnlyTransportFlowControlWindow(),
            RFC9113::kHttp2InitialWindowSize);
  LOG(INFO) << "TestHttp2ClientTransportObjectCreation End";
}

////////////////////////////////////////////////////////////////////////////////
// Basic Transport Write Tests

TEST_F(Http2ClientTransportTest, TestHttp2ClientTransportWriteFromCall) {
  ExecCtx ctx;
  const std::string data_payload(kString1);

  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Client starts a new stream and sends Initial Metadata, Data frame and
  //    half-closes the stream.
  // 3. Server sends back Trailers-only.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  step->ThenExpectWrite({helper_.SerializedDataFrame(data_payload,
                                                     /*stream_id=*/1,
                                                     /*end_stream=*/true)});

  step->ThenPerformRead({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
      /*stream_id=*/1,
      /*end_headers=*/true, /*end_stream=*/true)});

  CallInitiator initiator = StartCall(TestInitialMetadata());

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString(kString1)), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 return Empty{};
               });
  });

  step->Wait();

  // The stream object would have been deallocated already.
  // However, we would still have accounting of DATA frame message bytes written
  // in the transport flow control.
  // 5 bytes added tois for the gRPC header.
  EXPECT_EQ(
      client_transport()->TestOnlyTransportFlowControlWindow(),
      RFC9113::kHttp2InitialWindowSize - (size_t(data_payload.size()) + 5u));

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

////////////////////////////////////////////////////////////////////////////////
// Ping tests

TEST_F(Http2ClientTransportTest, TestHttp2ClientTransportPingRead) {
  // Simple test to validate a proper ping ack is sent out on receiving a ping
  // request.
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Server sends a ping request.
  // 3. Client sends a ping ack.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenPerformRead({
      helper_.SerializedPingFrame(/*ack=*/false,
                                  /*opaque=*/1234),
  });

  step->ThenExpectWrite({
      helper_.SerializedPingFrame(/*ack=*/true,
                                  /*opaque=*/1234),
  });

  step->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

TEST_F(Http2ClientTransportTest, TestHttp2ClientTransportPingWrite) {
  // Test to validate  end-to-end ping request and response.
  // This test asserts the following:
  // 1. A ping request is written to the endpoint. The opaque id is not verified
  // while endpoint write as it is an internally generated random number.
  // 2. The ping request promise is resolved once ping ack is received.
  // 3. Redundant acks are ignored.
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Server sends a ping ack for an unknown opaque ID.
  // 3. Client sends a ping request.
  // 4. Server sends a ping ack for the ping request.
  StrictMock<MockFunction<void()>> ping_ack_received;
  EXPECT_CALL(ping_ack_received, Call());

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  // Redundant ack.
  step->ThenPerformRead({helper_.SerializedPingFrame(/*ack=*/true,
                                                     /*opaque=*/1234)});

  step->ThenExpectWrite([&, step](SliceBuffer& buffer) {
    uint64_t opaque_id =
        VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
    // Now that we know the opaque ID, we expect the Server (Mock) to send back:
    // 1. Ping Ack with the same opaque ID.
    step->InsertReadAtHead({helper_.SerializedPingFrame(/*ack=*/true,
                                                        /*opaque=*/opaque_id)});
  });

  client_transport()->TestOnlySpawnPromise("PingRequest", [this,
                                                           &ping_ack_received] {
    return Map(
        TrySeq([&] { return client_transport()->TestOnlyTriggerWriteCycle(); },
               [this] { return client_transport()->TestOnlySendPing([] {}); }),
        [&ping_ack_received](auto) {
          ping_ack_received.Call();
          LOG(INFO) << "PingAck Received. Ping Test done.";
        });
  });
  step->Wait();
  // Tick the event engine to process the Ping Ack.
  event_engine()->Tick();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

TEST_F(Http2ClientTransportTest, TestHttp2ClientTransportPingTimeout) {
  // Test to validate that the transport is closed when ping times out.
  // This test asserts the following:
  // 1. The ping request promise is never resolved as there is no ping ack.
  // 2. Transport is closed when ping times out.

  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs().Set("grpc.http2.ping_timeout_ms", 1000));
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Client sends a ping request.
  // 3. Ping timeout occurs and client transport is closed.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenExpectWrite([&](SliceBuffer& buffer) {
    GRPC_UNUSED uint64_t opaque_id =
        VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
  });

  step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/GRPC_CHTTP2_PING_TIMEOUT_STR, /*last_stream_id=*/0,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kRefusedStream)),
  });

  client_transport()->TestOnlySpawnPromise("PingRequest", [&] {
    return Map(
        TrySeq([&] { return client_transport()->TestOnlyTriggerWriteCycle(); },
               [&] { return client_transport()->TestOnlySendPing([] {}); }),
        [](auto) { Crash("Unreachable"); });
  });

  step->Wait();
}

////////////////////////////////////////////////////////////////////////////////
// Header, Data and Continuation Frame Read Tests

TEST_F(Http2ClientTransportTest, TestHeaderDataHeaderFrameOrder) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  // 2. Disable BDP because it alters the order of the writes.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  // 1. Client starts a new stream and sends Initial Metadata and half-closes
  //    the stream.
  // 2. Server sends Initial Metadata, Data frame and Trailing Metadata.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  step->ThenExpectWrite({
      helper_.SerializedEmptyDataFrame(/*stream_id=*/1,
                                       /*end_stream=*/true),
  });

  step->ThenPerformRead(
      {helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                 kPathDemoServiceStep.end()),
                                     /*stream_id=*/1,
                                     /*end_headers=*/true,
                                     /*end_stream=*/false),
       helper_.SerializedDataFrame(
           /*payload=*/"Hello", /*stream_id=*/1, /*end_stream=*/false),
       helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                 kPathDemoServiceStep.end()),
                                     /*stream_id=*/1,
                                     /*end_headers=*/true,
                                     /*end_stream=*/true)});

  CallInitiator initiator = StartCall(TestInitialMetadata());

  LOG(INFO) << "Client sends HalfClose using FinishSends";
  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  initiator.SpawnInfallible("test-wait", [initiator, &on_done, step]() mutable {
    return Seq(
        initiator.PullServerInitialMetadata(),
        [](std::optional<ServerMetadataHandle> header) {
          EXPECT_TRUE(header.has_value());
          EXPECT_EQ((*header)->DebugString(), kPeerString);
          LOG(INFO) << "PullServerInitialMetadata Resolved";
        },
        initiator.PullMessage(),
        [](ServerToClientNextMessage message) {
          EXPECT_TRUE(message.ok());
          EXPECT_TRUE(message.has_value());
          EXPECT_EQ(message.value().payload()->JoinIntoString(), "Hello");
          LOG(INFO) << "PullMessage Resolved";
        },
        initiator.PullServerTrailingMetadata(),
        [&on_done](std::optional<ServerMetadataHandle> header) {
          EXPECT_TRUE(header.has_value());
          EXPECT_EQ((*header)->DebugString(),
                    ":path: /demo.Service/Step, GrpcStatusFromWire: true");
          on_done.Call();
          LOG(INFO) << "PullServerTrailingMetadata Resolved";
          return Empty{};
        });
  });

  step->Wait();
  // Tick the event engine to process the pending read.
  event_engine()->Tick();

  // The stream object would have been deallocated already.
  // However, we would still have accounting of DATA frame message bytes written
  // in the transport flow control.
  // We did not write a DATA frame with a payload.
  EXPECT_EQ(client_transport()->TestOnlyTransportFlowControlWindow(),
            RFC9113::kHttp2InitialWindowSize);

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

TEST_F(Http2ClientTransportTest, TestCanStreamReceiveDataFrames) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  // 1. Client starts a new stream and sends Initial Metadata.
  // 2. Server sends a data frame on the new stream followed by a GoAway frame.
  // 3. Client closes the stream with a RST_STREAM frame.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/false),
  });

  step->ThenPerformRead({
      helper_.SerializedEmptyDataFrame(1, false),
      helper_.SerializedGoawayFrame(
          /*debug_data=*/"kthxbye", /*last_stream_id=*/1,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });

  step->ThenExpectWrite({helper_.SerializedResetStreamFrame(
      /*stream_id=*/1, /*error_code=*/
      static_cast<uint32_t>(Http2ErrorCode::kStreamClosed))});

  CallInitiator initiator = StartCall(TestInitialMetadata());
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(
        initiator.PullServerTrailingMetadata(),
        [&on_done](ServerMetadataHandle metadata) mutable {
          on_done.Call();
          EXPECT_EQ(metadata->get(GrpcStatusMetadata()).value(),
                    GRPC_STATUS_INTERNAL);
          EXPECT_EQ(
              metadata->get_pointer(GrpcMessageMetadata())->as_string_view(),
              GrpcErrors::kOutOfOrderDataFrame);
          return Empty{};
        });
  });

  step->Wait();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

////////////////////////////////////////////////////////////////////////////////
// Close Stream Tests

TEST_F(Http2ClientTransportTest, StreamCleanupTrailingMetadata) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  // 1. Client starts a new stream and sends Initial Metadata.
  // 2. Server sends Trailers-only.
  // 3. Client closes the stream and sends RST_STREAM.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/false),
  });
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/true),
  });
  step->ThenExpectWrite({
      helper_.SerializedEmptyDataFrame(/*stream_id=*/1,
                                       /*end_stream=*/true),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  initiator.SpawnGuarded("wait-for-trailing-metadata", [&]() {
    return Map(initiator.PullServerTrailingMetadata(),
               [&](absl::StatusOr<ServerMetadataHandle> metadata) {
                 EXPECT_TRUE(metadata.ok());
                 EXPECT_EQ(
                     (*metadata)->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 on_done.Call();
                 return absl::OkStatus();
               });
  });

  step->Wait();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

TEST_F(Http2ClientTransportTest, StreamCleanupTrailingMetadataWithResetStream) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call()).Times(1);

  // 1. Client starts a new stream and sends Initial Metadata.
  // 2. Server sends Trailers-only and RST_STREAM.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/false),
  });
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/true),
      helper_.SerializedResetStreamFrame(),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  initiator.SpawnGuarded("wait-for-trailing-metadata", [&]() {
    return Map(initiator.PullServerTrailingMetadata(),
               [&](absl::StatusOr<ServerMetadataHandle> metadata) {
                 EXPECT_TRUE(metadata.ok());
                 EXPECT_EQ(
                     (*metadata)->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 on_done.Call();
                 return absl::OkStatus();
               });
  });

  step->Wait();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

TEST_F(Http2ClientTransportTest, StreamCleanupResetStream) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  // 1. Client starts a new stream and sends Initial Metadata.
  // 2. Server sends RST_STREAM.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/false),
  });
  step->ThenPerformRead({
      helper_.SerializedResetStreamFrame(),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  initiator.SpawnGuarded("wait-for-trailing-metadata", [&]() {
    return Map(
        initiator.PullServerTrailingMetadata(),
        [&](absl::StatusOr<ServerMetadataHandle> metadata) {
          EXPECT_TRUE(metadata.ok());
          std::string debug_str = (*metadata)->DebugString();
          EXPECT_THAT(debug_str,
                      ::testing::HasSubstr(
                          "grpc-message: Reset stream frame received."));
          EXPECT_THAT(debug_str, ::testing::HasSubstr("grpc-status: INTERNAL"));
          EXPECT_THAT(debug_str,
                      ::testing::HasSubstr("GrpcCallWasCancelled: true"));
          on_done.Call();
          return absl::OkStatus();
        });
  });

  step->Wait();
  // Tick to allow the transport to process the reset stream frame.
  event_engine()->Tick();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

TEST_F(Http2ClientTransportTest, Http2ClientTransportStreamAbortTest) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 1. Client starts a new stream and sends Initial Metadata.
  // 2. Client cancels the stream and sends RST_STREAM.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/false),
  });
  step->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1,
          /*error_code=*/static_cast<uint32_t>(http2::Http2ErrorCode::kCancel)),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  initiator.SpawnGuarded("cancel-call", [initiator]() mutable {
    return Seq(
        [initiator]() mutable {
          return initiator.Cancel(absl::CancelledError("CANCELLED"));
        },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 std::string debug_str = metadata->DebugString();
                 EXPECT_THAT(debug_str,
                             ::testing::HasSubstr("grpc-message: CANCELLED"));
                 EXPECT_THAT(debug_str,
                             ::testing::HasSubstr("grpc-status: CANCELLED"));
                 EXPECT_THAT(debug_str, ::testing::HasSubstr(
                                            "GrpcCallWasCancelled: true"));
                 on_done.Call();
                 return Empty{};
               });
  });

  step->Wait();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

////////////////////////////////////////////////////////////////////////////////
// Close Transport Tests

TEST_F(Http2ClientTransportTest, Http2ClientTransportAbortTest) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 1. Client starts a new stream and sends Initial Metadata.
  // 2. Transport is closed by simulating a failed endpoint read.
  // 3. Client sends GOAWAY and RST_STREAM.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/false),
  });
  step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/0,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1, /*error_code=*/static_cast<uint32_t>(
              http2::Http2ErrorCode::kInternalError)),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(
        initiator.PullServerTrailingMetadata(),
        [&on_done](ServerMetadataHandle metadata) mutable {
          std::string debug_str = metadata->DebugString();
          EXPECT_THAT(debug_str,
                      ::testing::HasSubstr("grpc-message: Connection closed"));
          EXPECT_THAT(debug_str,
                      ::testing::HasSubstr("grpc-status: UNAVAILABLE"));
          EXPECT_THAT(debug_str,
                      ::testing::HasSubstr("GrpcCallWasCancelled: true"));
          on_done.Call();
          return Empty{};
        });
  });

  step->Wait();
}

////////////////////////////////////////////////////////////////////////////////
// Goaway tests

TEST_F(Http2ClientTransportTest, ReadGracefulGoaway) {
  // This test is to verify that the transport closes after closing the last
  // stream when graceful goaway is received.
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();
  std::string data_payload = "Hello!";

  // 1. Client starts a new stream with Initial Metadata and half close.
  // 2. Server sends graceful GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()))});
  step->ThenExpectWrite({
      helper_.SerializedDataFrame(data_payload,
                                  /*stream_id=*/1,
                                  /*end_stream=*/true),
  });

  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "Graceful GOAWAY", /*last_stream_id=*/1, /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 EXPECT_EQ(
                     metadata->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 return Empty{};
               });
  });
  step->Wait();
  // Tick to allow the transport to process the GOAWAY frame.
  event_engine()->Tick();

  // 3. Server sends Trailers-only for the stream.
  // 4. Client closes the stream, closes the transport and sends GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/true),
  });
  step2->Wait();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  AddTransportCloseExpectations(step3.get());
  step3->Wait();
}

TEST_F(Http2ClientTransportTest, ReadGracefulGoawayCannotStartNewStreams) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  std::string data_payload = "Hello!";
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call()).Times(2);

  // 1. Client starts a new stream with Initial Metadata and half close.
  // 2. Server sends graceful GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  // Check 1: Client sends headers and data
  step->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()))});
  step->ThenExpectWrite({
      helper_.SerializedDataFrame(data_payload,
                                  /*stream_id=*/1,
                                  /*end_stream=*/true),
  });

  // After stream 1 is started, server sends a GOAWAY and trailing metadata.
  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "Graceful GOAWAY",
          /*last_stream_id=*/RFC9113::kMaxStreamId31Bit, /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());
  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 EXPECT_EQ(
                     metadata->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 return Empty{};
               });
  });

  step->Wait();
  // Tick to allow the transport to process the GOAWAY frame.
  event_engine()->Tick();

  // 3. Client attempts to start a new stream and fails.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();

  CallInitiator initiator2 = StartCall(TestInitialMetadata());

  initiator2.SpawnGuarded("test-wait-call2", [&on_done, initiator2]() mutable {
    return Seq(
        initiator2.PullServerTrailingMetadata(),
        [&](ServerMetadataHandle metadata) mutable {
          EXPECT_EQ(
              metadata->get_pointer(GrpcMessageMetadata())->as_string_view(),
              "No more stream ids available");
          EXPECT_EQ(metadata->get(GrpcStatusMetadata()).value(),
                    GRPC_STATUS_RESOURCE_EXHAUSTED);
          on_done.Call();
          return absl::OkStatus();
        });
  });
  step2->Wait();

  // 4. Server sends trailers-only for the stream.
  // 5. Client closes the stream, closes the transport and sends GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/true),
  });
  step3->Wait();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get());
  step4->Wait();
}

TEST_F(Http2ClientTransportTest,
       ReadGoawayIncreasingLastStreamIdPreservesBound) {
  // RFC 9113 Section 6.8 forbids peers from increasing GOAWAY last_stream_id.
  // Receiving a second GOAWAY with a larger last_stream_id must not abort in
  // debug builds and must preserve the smaller max_allowed_stream_id_.
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  std::string data_payload = "Hello!";
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call()).Times(2);

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()))});
  step->ThenExpectWrite({
      helper_.SerializedDataFrame(data_payload,
                                  /*stream_id=*/1,
                                  /*end_stream=*/true),
  });
  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "first", /*last_stream_id=*/1,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
      helper_.SerializedGoawayFrame(
          "second", /*last_stream_id=*/5,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kProtocolError)),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());
  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 EXPECT_EQ(
                     metadata->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 return Empty{};
               });
  });

  step->Wait();
  event_engine()->Tick();

  // Stream 3 would be allowed if last_stream_id=5 overwrote the bound, so
  // rejecting it proves the original bound (1) was preserved.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  CallInitiator initiator2 = StartCall(TestInitialMetadata());
  initiator2.SpawnGuarded("test-wait-call2", [&on_done, initiator2]() mutable {
    return Seq(
        initiator2.PullServerTrailingMetadata(),
        [&](ServerMetadataHandle metadata) mutable {
          EXPECT_EQ(
              metadata->get_pointer(GrpcMessageMetadata())->as_string_view(),
              "No more stream ids available");
          EXPECT_EQ(metadata->get(GrpcStatusMetadata()).value(),
                    GRPC_STATUS_RESOURCE_EXHAUSTED);
          on_done.Call();
          return absl::OkStatus();
        });
  });
  step2->Wait();

  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/true),
  });
  step3->Wait();

  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get());
  step4->Wait();
}

TEST_F(Http2ClientTransportTest,
       ReadNonGracefulThenGracefulGoawayDoesNotIncreaseBound) {
  // When a non-graceful GOAWAY(last_stream_id=0) is followed by a graceful
  // GOAWAY while stream 1 is active (next_stream_id=3 -> computed
  // last_stream_id=1 > 0), SetMaxAllowedStreamId must keep 0 without aborting.
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  std::string data_payload = "Hello!";
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call()).Times(2);

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()))});
  step->ThenExpectWrite({
      helper_.SerializedDataFrame(data_payload,
                                  /*stream_id=*/1,
                                  /*end_stream=*/true),
  });
  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "closing", /*last_stream_id=*/0,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kProtocolError)),
      helper_.SerializedGoawayFrame(
          "graceful", /*last_stream_id=*/RFC9113::kMaxStreamId31Bit,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());
  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 EXPECT_EQ(
                     metadata->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 return Empty{};
               });
  });

  step->Wait();
  event_engine()->Tick();

  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  CallInitiator initiator2 = StartCall(TestInitialMetadata());
  initiator2.SpawnGuarded("test-wait-call2", [&on_done, initiator2]() mutable {
    return Seq(
        initiator2.PullServerTrailingMetadata(),
        [&](ServerMetadataHandle metadata) mutable {
          EXPECT_EQ(
              metadata->get_pointer(GrpcMessageMetadata())->as_string_view(),
              "No more stream ids available");
          EXPECT_EQ(metadata->get(GrpcStatusMetadata()).value(),
                    GRPC_STATUS_RESOURCE_EXHAUSTED);
          on_done.Call();
          return absl::OkStatus();
        });
  });
  step2->Wait();

  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/true),
  });
  step3->Wait();

  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get());
  step4->Wait();
}

TEST_F(Http2ClientTransportTest,
       ReadGoawayNonMonotonicSequenceKeepsLowestBound) {
  // Interleaved sequence 5 -> 9 (ignored) -> 3 (accepted) -> 7 (ignored)
  // allows stream 3 while bound is 5 and rejects stream 5 once bound drops
  // to 3.
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  std::string data_payload = "Hello!";
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call()).Times(3);

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()))});
  step->ThenExpectWrite({
      helper_.SerializedDataFrame(data_payload,
                                  /*stream_id=*/1,
                                  /*end_stream=*/true),
  });
  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "bound5", /*last_stream_id=*/5,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
      helper_.SerializedGoawayFrame(
          "inc9", /*last_stream_id=*/9,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
  });

  CallInitiator initiator1 = StartCall(TestInitialMetadata());
  initiator1.SpawnGuarded("test-send-1", [initiator1]() mutable {
    return Seq(
        initiator1.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator1 = initiator1]() mutable {
          return initiator1.FinishSends();
        },
        []() { return absl::OkStatus(); });
  });
  initiator1.SpawnInfallible("test-wait-1", [initiator1, &on_done]() mutable {
    return Seq(initiator1.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 EXPECT_EQ(
                     metadata->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 return Empty{};
               });
  });

  step->Wait();
  event_engine()->Tick();

  // Stream 3 is within bound 5; then GOAWAY(3) lowers the bound to 3 and
  // GOAWAY(7) is ignored so bound stays at 3.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  // HPACK dynamic table index 62 (0xbe) encodes ":path: /demo.Service/Step"
  // indexed by stream 1 above.
  step2->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(1, static_cast<char>(0xbe)), /*stream_id=*/3,
      /*end_headers=*/true, /*end_stream=*/false)});
  step2->ThenExpectWrite({
      helper_.SerializedDataFrame(data_payload,
                                  /*stream_id=*/3,
                                  /*end_stream=*/true),
  });
  step2->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "dec3", /*last_stream_id=*/3,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
      helper_.SerializedGoawayFrame(
          "inc7", /*last_stream_id=*/7,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
  });

  CallInitiator initiator2 = StartCall(TestInitialMetadata());
  initiator2.SpawnGuarded("test-send-2", [initiator2]() mutable {
    return Seq(
        initiator2.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator2 = initiator2]() mutable {
          return initiator2.FinishSends();
        },
        []() { return absl::OkStatus(); });
  });
  initiator2.SpawnInfallible("test-wait-2", [initiator2, &on_done]() mutable {
    return Seq(initiator2.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 EXPECT_EQ(
                     metadata->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 return Empty{};
               });
  });

  step2->Wait();
  event_engine()->Tick();

  // Stream 5 exceeds the lowered bound (3) even though GOAWAY(7) followed.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  CallInitiator initiator3 = StartCall(TestInitialMetadata());
  initiator3.SpawnGuarded("test-wait-call3", [&on_done, initiator3]() mutable {
    return Seq(
        initiator3.PullServerTrailingMetadata(),
        [&](ServerMetadataHandle metadata) mutable {
          EXPECT_EQ(
              metadata->get_pointer(GrpcMessageMetadata())->as_string_view(),
              "No more stream ids available");
          EXPECT_EQ(metadata->get(GrpcStatusMetadata()).value(),
                    GRPC_STATUS_RESOURCE_EXHAUSTED);
          on_done.Call();
          return absl::OkStatus();
        });
  });
  step3->Wait();

  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  step4->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/true),
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3,
          /*end_headers=*/true, /*end_stream=*/true),
  });
  step4->Wait();

  std::shared_ptr<EventSequenceEndpoint::Step> step5 = endpoint()->NewStep();
  AddTransportCloseExpectations(step5.get());
  step5->Wait();
}

TEST_F(Http2ClientTransportTest,
       ReadGoawayEqualAndDecreasingLastStreamIdPreserved) {
  // Valid equal (3 -> 3) and decreasing (3 -> 1) GOAWAY last_stream_id
  // updates continue to be accepted and enforced identically.
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  std::string data_payload = "Hello!";
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call()).Times(2);

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()))});
  step->ThenExpectWrite({
      helper_.SerializedDataFrame(data_payload,
                                  /*stream_id=*/1,
                                  /*end_stream=*/true),
  });
  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "bound3", /*last_stream_id=*/3,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
      helper_.SerializedGoawayFrame(
          "equal3", /*last_stream_id=*/3,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
      helper_.SerializedGoawayFrame(
          "dec1", /*last_stream_id=*/1,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());
  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 EXPECT_EQ(
                     metadata->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 return Empty{};
               });
  });

  step->Wait();
  event_engine()->Tick();

  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  CallInitiator initiator2 = StartCall(TestInitialMetadata());
  initiator2.SpawnGuarded("test-wait-call2", [&on_done, initiator2]() mutable {
    return Seq(
        initiator2.PullServerTrailingMetadata(),
        [&](ServerMetadataHandle metadata) mutable {
          EXPECT_EQ(
              metadata->get_pointer(GrpcMessageMetadata())->as_string_view(),
              "No more stream ids available");
          EXPECT_EQ(metadata->get(GrpcStatusMetadata()).value(),
                    GRPC_STATUS_RESOURCE_EXHAUSTED);
          on_done.Call();
          return absl::OkStatus();
        });
  });
  step2->Wait();

  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/true),
  });
  step3->Wait();

  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get());
  step4->Wait();
}

////////////////////////////////////////////////////////////////////////////////
// Flow Control Test

TEST_F(Http2ClientTransportTest, TestFlowControlWindow) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Server sends two WINDOW_UPDATE frames.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  // Simulate the client receiving two WINDOW_UPDATE frames from the peer.
  step->ThenPerformRead(
      {helper_.SerializedWindowUpdateFrame(/*stream_id=*/0,
                                           /*increment=*/1000),
       helper_.SerializedWindowUpdateFrame(/*stream_id=*/0,
                                           /*increment=*/500)});

  step->Wait();
  // Tick to allow the transport to process the WINDOW_UPDATE frames.
  event_engine()->Tick();

  EXPECT_TRUE(client_transport()->AreTransportFlowControlTokensAvailable());
  EXPECT_EQ(client_transport()->TestOnlyTransportFlowControlWindow(),
            RFC9113::kHttp2InitialWindowSize + 1000 + 500);

  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

////////////////////////////////////////////////////////////////////////////////
// ChannelArg Tests

TEST_F(Http2ClientTransportTest, TestInitialSequenceNumber) {
  // This test verifies the following:
  // 1. The initial sequence number is set to the value passed in the channel
  // args.

  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  constexpr uint32_t kInitialSequenceNumber = 5u;
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_INITIAL_SEQUENCE_NUMBER,
                                     kInitialSequenceNumber));
  SpawnTransportLoopsAndExchangeSettings();
  std::string data_payload = "Hello!";
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  // 2. Client starts a new stream (stream id = kInitialSequenceNumber) with
  //    Initial Metadata and half close.
  // 3. Server sends trailers-only for the stream.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
      /*stream_id=*/kInitialSequenceNumber, /*end_headers=*/true,
      /*end_stream=*/false)});
  step->ThenExpectWrite({
      helper_.SerializedDataFrame(data_payload,
                                  /*stream_id=*/kInitialSequenceNumber,
                                  /*end_stream=*/true),
  });

  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/kInitialSequenceNumber,
          /*end_headers=*/true, /*end_stream=*/true),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 return Empty{};
               });
  });
  step->Wait();
  // Tick to allow the transport to process the header frame.
  event_engine()->Tick();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get());
  step2->Wait();
}

TEST_F(Http2ClientTransportTest, TestMaxAllowedStreamId) {
  // This test verifies the following:
  // 1. Any new streams attempted after stream IDs are exhausted will fail with
  // RESOURCE_EXHAUSTED.
  // 2. The transport sends a GOAWAY frame when the last stream closes and no
  // more stream IDs are available.
  // Reads
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  constexpr uint32_t kMaxAllowedStreamId = RFC9113::kMaxStreamId31Bit;
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_INITIAL_SEQUENCE_NUMBER,
                                     kMaxAllowedStreamId));
  SpawnTransportLoopsAndExchangeSettings();
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call()).Times(2);

  // 2. Client starts a new stream (stream id = kMaxAllowedStreamId) with
  //    Initial Metadata and half close.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
      /*stream_id=*/kMaxAllowedStreamId, /*end_headers=*/true,
      /*end_stream=*/false)});

  CallInitiator initiator = StartCall(TestInitialMetadata());

  initiator.SpawnInfallible("test-wait", [&, initiator]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&](ServerMetadataHandle metadata) mutable {
                 EXPECT_EQ(
                     metadata->DebugString(),
                     ":path: /demo.Service/Step, GrpcStatusFromWire: true");
                 on_done.Call();
                 return Empty{};
               });
  });

  step->Wait();
  // Tick to allow the transport to process the header frame.
  event_engine()->Tick();

  // 3. Client attempts to start a new stream and fails.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  CallInitiator initiator2 = StartCall(TestInitialMetadata());
  initiator2.SpawnInfallible("test-wait-call2", [&, initiator2]() mutable {
    return Seq(
        initiator2.PullServerTrailingMetadata(),
        [&](ServerMetadataHandle metadata) mutable {
          std::string debug_str = metadata->DebugString();
          EXPECT_THAT(debug_str,
                      ::testing::HasSubstr(
                          "grpc-message: No more stream ids available"));
          EXPECT_THAT(debug_str,
                      ::testing::HasSubstr("grpc-status: RESOURCE_EXHAUSTED"));
          EXPECT_THAT(debug_str,
                      ::testing::HasSubstr("GrpcCallWasCancelled: true"));
          on_done.Call();
          return Empty{};
        });
  });

  step2->Wait();

  // 4. Server sends trailers-only for the stream.
  // 5. Client closes the stream, closes the transport and sends GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  step3->ThenPerformRead(
      {helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                 kPathDemoServiceStep.end()),
                                     /*stream_id=*/kMaxAllowedStreamId,
                                     /*end_headers=*/true, /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/kMaxAllowedStreamId)});
  step3->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get());
  step4->Wait();
}

///////////////////////////////////////////////////////////////////////////////
// Stream Stall/Unstall Tests

TEST_F(Http2ClientTransportTest,
       TestHttp2ClientStreamWindowUpdateUnblocksStream) {
  // This test asserts that when the peer sends a Stream WINDOW_UPDATE frame,
  // a stream that was stalled due to zero flow control window
  // becomes writable and sends its pending data.

  ExecCtx ctx;
  // 1. Initialize transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Peer reduces the initial window size to 0.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  std::vector<Http2SettingsFrame::Setting> settings;
  settings.push_back({Http2Settings::kInitialWindowSizeWireId, 0u});
  step->ThenPerformRead({
      helper_.SerializedSettingsFrame(settings),
  });
  step->ThenExpectWrite({
      helper_.SerializedSettingsFrameAck(),
  });
  step->Wait();

  // 3. Client starts call. Sends initial metadata, but NOT data (initial
  //    window size is 0).
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  step2->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/false),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 return Empty{};
               });
  });

  step2->Wait();
  event_engine()->Tick();

  // 4. Peer sends WINDOW_UPDATE frame.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedWindowUpdateFrame(
          /*stream_id=*/1, /*increment=*/65535),
  });

  // 5. Client processes the WINDOW_UPDATE frame and sends the stalled DATA
  //    frame.
  step3->ThenExpectWrite({
      helper_.SerializedDataFrame("Hello!",
                                  /*stream_id=*/1,
                                  /*end_stream=*/true),
  });

  // 6. Peer sends Trailing metadata.
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/true),
  });

  step3->Wait();
  // Tick to allow the transport to process the Trailing metadata.
  event_engine()->Tick();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get());
  step4->Wait();
}

TEST_F(Http2ClientTransportTest,
       TestHttp2ClientInitialWindowSizeIncreaseUnblocksStreams) {
  // This test asserts that when the peer increases the initial window size,
  // a stream that was stalled due to zero flow control window
  // becomes writable and sends its pending data.

  ExecCtx ctx;
  // 1. Initialize transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Peer reduces the initial window size to 0.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  std::vector<Http2SettingsFrame::Setting> settings;
  settings.push_back({Http2Settings::kInitialWindowSizeWireId, 0u});
  step->ThenPerformRead({
      helper_.SerializedSettingsFrame(settings),
  });
  step->ThenExpectWrite({
      helper_.SerializedSettingsFrameAck(),
  });
  step->Wait();

  // 3. Client starts call. Sends initial metadata, but NOT data (window is 0).
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  step2->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/false),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 return Empty{};
               });
  });

  step2->Wait();
  event_engine()->Tick();

  // 4. Peer increases the initial window size.
  // 5. Client processes the settings frame and sends the stalled DATA frame.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  settings.clear();
  settings.push_back({Http2Settings::kInitialWindowSizeWireId,
                      Http2Settings::kDefaultInitialWindowSize});
  step3->ThenPerformRead({
      helper_.SerializedSettingsFrame(settings),
  });

  step3->ThenExpectWrite({
      helper_.SerializedSettingsFrameAck(),
  });

  step3->ThenExpectWrite({
      helper_.SerializedDataFrame("Hello!",
                                  /*stream_id=*/1,
                                  /*end_stream=*/true),
  });

  // 7. Peer sends Trailing metadata.
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/true),
  });

  step3->Wait();
  // Tick to allow the transport to process the Trailing metadata.
  event_engine()->Tick();

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get());
  step4->Wait();
}

TEST_F(Http2ClientTransportTest, TestDestructionWithStalledStreamInQueue) {
  ExecCtx ctx;
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  // 1. Initialize transport BUT DO NOT spawn transport loops.
  InitTransport(GetChannelArgs());

  // 2. Start call and push message. This enqueues the stream to
  //    writable_stream_list_ synchronously on the Call party.
  //    Since transport loops are not running, it is never dequeued.
  CallInitiator initiator = StartCall(TestInitialMetadata());

  // Wait for server trailing metadata.
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 // Expect the call to be cancelled.
                 EXPECT_THAT(
                     metadata->get(GrpcCallWasCancelled()).value_or(false),
                     true);
                 on_done.Call();
                 return Empty{};
               });
  });

  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString("Hello!")), 0)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });

  // 3. Expect GOAWAY from Orphan when the transport ref is released.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/"Orphaned", /*last_stream_id=*/0,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });

  // 4. Reset transport immediately.
  // Stream is guaranteed to be in writable_stream_list_.
  client_transport_.reset();

  // Simulate upper-layer cancellation when connection is closed!
  initiator.SpawnInfallible("Cancel", [initiator]() mutable {
    initiator.Cancel(absl::CancelledError("Cancelled"));
  });
}

TEST_F(Http2ClientTransportTest, TestActiveStreamAllowedToDrainAfterGoaway) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  // 2. Disable BDP because it alters the order of the writes.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  // 1. Client starts a new stream and sends Initial Metadata, then half-closes
  //    it.
  // 2. Server sends a GoAway frame with last_stream_id=kMaxStreamId31Bit.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true, /*end_stream=*/false),
  });
  step->ThenExpectWrite({
      helper_.SerializedEmptyDataFrame(/*stream_id=*/1,
                                       /*end_stream=*/true),
  });

  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/"graceful_goaway",
          /*last_stream_id=*/RFC9113::kMaxStreamId31Bit,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());

  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });

  bool call_completed = false;
  initiator.SpawnInfallible(
      "test-wait", [initiator, &on_done, &call_completed]() mutable {
        return Seq(
            initiator.PullServerInitialMetadata(),
            [](std::optional<ServerMetadataHandle> header) {
              EXPECT_TRUE(header.has_value());
              EXPECT_EQ((*header)->DebugString(), kPeerString);
              LOG(INFO) << "PullServerInitialMetadata Resolved";
            },
            initiator.PullMessage(),
            [](ServerToClientNextMessage message) {
              EXPECT_TRUE(message.ok());
              EXPECT_TRUE(message.has_value());
              EXPECT_EQ(message.value().payload()->JoinIntoString(), "Hello");
              LOG(INFO) << "PullMessage Resolved";
            },
            initiator.PullServerTrailingMetadata(),
            [&on_done,
             &call_completed](std::optional<ServerMetadataHandle> header) {
              EXPECT_TRUE(header.has_value());
              EXPECT_EQ((*header)->DebugString(),
                        ":path: /demo.Service/Step, GrpcStatusFromWire: true");
              call_completed = true;
              on_done.Call();
              LOG(INFO) << "PullServerTrailingMetadata Resolved";
              return Empty{};
            });
      });

  step->Wait();
  // Tick the event engine to process the GOAWAY read.
  event_engine()->Tick();

  // At this point, the client transport has processed the graceful GOAWAY,
  // but the server has not yet sent any trailing metadata.
  // Since the transport layer correctly supports graceful draining, the stream
  // must NOT be aborted immediately.
  EXPECT_FALSE(call_completed);

  // 3. Server now sends initial metadata, data, and trailing metadata for
  // stream 1.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true,
          /*end_stream=*/false),
      helper_.SerializedDataFrame(
          /*payload=*/"Hello", /*stream_id=*/1, /*end_stream=*/false),
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true,
          /*end_stream=*/true),
  });

  step2->Wait();
  // Tick the event engine to process the server response.
  event_engine()->Tick();

  // Now that the server has finished the stream, the call must be completed
  // successfully.
  EXPECT_TRUE(call_completed);

  // Tear down the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  AddTransportCloseExpectations(step3.get());
  step3->Wait();
}

TEST_F(Http2ClientTransportTest, TestHttp2ClientTransportRecordsStats) {
  // Verifies that Http2ClientTransport records all Http2TransportStats metrics
  // (excluding window update periods):
  // 1. BeginWrite (http2_writes_begun and http2_write_target_size).
  // 2. RecordSettingsWrites (non-ACK SETTINGS only).
  // 3. RecordPingsSent (non-ACK PING only).
  // 4. RecordSendMessageSize, RecordWriteDataFrameSize, and
  //    RecordReadDataFrameSize.
  // 5. MaybeRecordStall (http2_stream_stalls and http2_transport_stalls).
  // 6. RecordStreamWindowUpdate and RecordTransportWindowUpdate increments.
  ExecCtx ctx;
  const Http2GlobalStatsTestHelper stats_helper;

  // Step 1: Initialize the client transport (BDP probe disabled) and exchange
  // initial settings.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Peer sets INITIAL_WINDOW_SIZE = 0 and MAX_FRAME_SIZE = 65535.
  const std::shared_ptr<EventSequenceEndpoint::Step> settings_step =
      endpoint()->NewStep();
  const std::vector<Http2SettingsFrame::Setting> peer_settings = {
      {Http2Settings::kInitialWindowSizeWireId, 0u},
      {Http2Settings::kMaxFrameSizeWireId, 65535u},
  };
  settings_step->ThenPerformRead({
      helper_.SerializedSettingsFrame(peer_settings),
  });
  settings_step->ThenExpectWrite({
      helper_.SerializedSettingsFrameAck(),
  });
  settings_step->Wait();

  // Step 3: Client sends an outgoing PING and receives PING ACK.
  StrictMock<MockFunction<void()>> ping_ack_received;
  EXPECT_CALL(ping_ack_received, Call());
  uint64_t opaque_id = 0u;
  const std::shared_ptr<EventSequenceEndpoint::Step> ping_step =
      endpoint()->NewStep();
  ping_step->ThenExpectWrite([this, &opaque_id](SliceBuffer& buffer) {
    opaque_id = VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
  });
  client_transport()->TestOnlySpawnPromise("PingRequest", [this,
                                                           &ping_ack_received] {
    return Map(
        TrySeq(
            [this] { return client_transport()->TestOnlyTriggerWriteCycle(); },
            [this] { return client_transport()->TestOnlySendPing([] {}); }),
        [&ping_ack_received](const absl::Status status) {
          EXPECT_TRUE(status.ok());
          ping_ack_received.Call();
          return Empty{};
        });
  });
  ping_step->Wait();
  event_engine()->Tick();

  const std::shared_ptr<EventSequenceEndpoint::Step> ping_ack_step =
      endpoint()->NewStep();
  ping_ack_step->ThenPerformRead(
      {helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/opaque_id)});
  ping_ack_step->Wait();
  event_engine()->Tick();

  // Step 4: Start a call and enqueue two messages plus half-close. Because the
  // peer's initial stream window is 0 while the transport window is 65535,
  // initial metadata HEADERS is sent first and attempting to dequeue message
  // DATA records a stream stall.
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  const std::string large_message_payload(
      Http2Settings::kDefaultInitialWindowSize - kGrpcHeaderSizeInBytes, 'a');

  const std::shared_ptr<EventSequenceEndpoint::Step> headers_step =
      endpoint()->NewStep();
  headers_step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });

  CallInitiator initiator = StartCall(TestInitialMetadata());
  initiator.SpawnGuarded("test-send", [initiator,
                                       large_message_payload]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromCopiedString(large_message_payload)), 0u)),
        [initiator]() mutable {
          return initiator.PushMessage(Arena::MakePooled<Message>(
              SliceBuffer(Slice::FromCopiedString(kString1)), 0u));
        },
        [initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(
        initiator.PullServerInitialMetadata(),
        [](std::optional<ServerMetadataHandle> header) {
          EXPECT_TRUE(header.has_value());
        },
        initiator.PullMessage(),
        [](ServerToClientNextMessage message) {
          EXPECT_TRUE(message.ok());
          EXPECT_TRUE(message.has_value());
        },
        initiator.PullServerTrailingMetadata(),
        [&on_done](ServerMetadataHandle /*metadata*/) mutable {
          on_done.Call();
          return Empty{};
        });
  });

  headers_step->Wait();
  event_engine()->Tick();

  // Step 5: Peer sends stream WINDOW_UPDATE(stream_id=1, increment=131070).
  // Sending the first DATA frame consumes the entire 65535 transport window
  // while the second message is still queued, recording a transport stall.
  const std::shared_ptr<EventSequenceEndpoint::Step> first_data_step =
      endpoint()->NewStep();
  first_data_step->ThenPerformRead({
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/1u,
                                          /*increment=*/131070u),
  });
  first_data_step->ThenExpectWrite({
      helper_.SerializedDataFrame(large_message_payload, /*stream_id=*/1u,
                                  /*end_stream=*/false),
  });
  first_data_step->Wait();

  // Step 6: Peer sends transport WINDOW_UPDATE(stream_id=0, increment=65535).
  // Client writes the remaining DATA frame (end_stream=true), and peer responds
  // with initial metadata, a DATA frame, and trailing metadata.
  const std::shared_ptr<EventSequenceEndpoint::Step> finish_step =
      endpoint()->NewStep();
  finish_step->ThenPerformRead({
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/0u,
                                          /*increment=*/65535u),
  });
  finish_step->ThenExpectWrite({
      helper_.SerializedDataFrame(kString1, /*stream_id=*/1u,
                                  /*end_stream=*/true),
  });
  finish_step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedDataFrame(kString3, /*stream_id=*/1u,
                                  /*end_stream=*/false),
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/true),
  });
  finish_step->Wait();
  event_engine()->Tick();

  // Step 7: Validate all recorded transport stats.
  constexpr int kInitialWriteTargetSize = 128 * 1024;
  stats_helper.ExpectWritesBegun(/*expected_count=*/8u);
  stats_helper.ExpectWriteTargetSize(/*value=*/kInitialWriteTargetSize,
                                     /*expected_count=*/8u);
  stats_helper.ExpectSettingsWrites(/*expected_count=*/1u);
  stats_helper.ExpectPingsSent(/*expected_count=*/1u);

  stats_helper.ExpectSendMessageSize(
      /*value=*/static_cast<int>(large_message_payload.size()),
      /*expected_count=*/1u);
  stats_helper.ExpectSendMessageSize(
      /*value=*/static_cast<int>(kString1.size()),
      /*expected_count=*/1u);

  stats_helper.ExpectWriteDataFrameSize(
      /*value=*/static_cast<int>(large_message_payload.size() +
                                 kGrpcHeaderSizeInBytes),
      /*expected_count=*/1u);
  stats_helper.ExpectWriteDataFrameSize(
      /*value=*/static_cast<int>(kString1.size() + kGrpcHeaderSizeInBytes),
      /*expected_count=*/1u);

  stats_helper.ExpectReadDataFrameSize(
      /*value=*/static_cast<int>(kString3.size() + kGrpcHeaderSizeInBytes),
      /*expected_count=*/1u);

  stats_helper.ExpectStreamStalls(/*expected_count=*/1u);
  stats_helper.ExpectTransportStalls(/*expected_count=*/1u);
  stats_helper.ExpectStreamRemoteWindowUpdate(/*value=*/131070,
                                              /*expected_count=*/1u);
  stats_helper.ExpectTransportRemoteWindowUpdate(/*value=*/65535,
                                                 /*expected_count=*/1u);

  // Step 8: Tear down the transport.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get());
  teardown_step->Wait();
}

TEST_F(Http2ClientTransportTest, TestHandshakeRecordsInitialSettingsWriteStat) {
  // Verifies that constructing Http2ClientTransport from an
  // Http2SettingsHandshakeResult records the initial non-ACK SETTINGS frame
  // sent by the handshaker in http2_settings_writes, and that writing the
  // subsequent SETTINGS ACK does not double-count it.
  ExecCtx ctx;
  const Http2GlobalStatsTestHelper stats_helper;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/true);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs().SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
          handshake_settings, Timestamp::Now()));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  SliceBuffer initial_read_buffer;
  EventEngineSlice ack = helper_.SerializedSettingsFrameAck();
  initial_read_buffer.Append(Slice(ack.TakeCSlice()));
  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          endpoint()),
      std::move(initial_read_buffer));
  client_transport_ = MakeOrphanable<Http2ClientTransport>(
      std::move(promise_endpoint), std::move(channel_args), event_engine(),
      /*on_receive_settings=*/nullptr);

  // The initial SETTINGS frame sent during handshake is recorded on
  // construction.
  stats_helper.ExpectSettingsWrites(/*expected_count=*/1u);

  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});
  client_transport_->SpawnTransportLoops();
  step->Wait();
  event_engine()->TickUntilIdle();

  // Sending SETTINGS ACK must not increment http2_settings_writes.
  stats_helper.ExpectSettingsWrites(/*expected_count=*/1u);

  const std::shared_ptr<EventSequenceEndpoint::Step> close_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(close_step.get());
  close_step->Wait();
  client_transport_.reset();
  event_engine()->TickUntilIdle();
}

class Http2ClientHttpAnnotationTest
    : public Http2ClientTransportTest,
      public ::testing::WithParamInterface<bool> {};

// Verifies that a client RPC records [kStart, kHeadWritten, kEnd]
// HttpAnnotations with flow-control stats when sampled, and records zero
// annotations when unsampled.
TEST_P(Http2ClientHttpAnnotationTest, RecordsHttpAnnotationsBasedOnSampling) {
  ExecCtx ctx;
  const bool is_sampled = GetParam();
  TestClientCallAttemptTracer attempt_tracer(is_sampled);
  const std::string data_payload(kString1);

  // Step 1: Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Expect client HEADERS + DATA(end_stream=true) and reply with
  // server Trailers-only.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  step->ThenExpectWrite({helper_.SerializedDataFrame(data_payload,
                                                     /*stream_id=*/1u,
                                                     /*end_stream=*/true)});
  step->ThenPerformRead({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
      /*stream_id=*/1u,
      /*end_headers=*/true, /*end_stream=*/true)});

  // Step 3: Attach the CallAttemptTracer to the call Arena and start the RPC.
  CallInitiatorAndHandler call = MakeCall(TestInitialMetadata());
  Arena* const call_arena = call.handler.arena();
  call_arena->SetContext<CallTracer>(
      WrapCallAttemptTracer(&attempt_tracer, call_arena));
  client_transport_->StartCall(call.handler.StartCall());
  CallInitiator initiator = call.initiator;

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(
        initiator.PushMessage(Arena::MakePooled<Message>(
            SliceBuffer(Slice::FromExternalString(kString1)), 0u)),
        [initiator = initiator]() mutable { return initiator.FinishSends(); },
        []() { return absl::OkStatus(); });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 return Empty{};
               });
  });

  step->Wait();

  // Step 4: Verify annotations match the sampling configuration.
  if (is_sampled) {
    ValidateHttpAnnotations(attempt_tracer.GetHttpAnnotations());
    // kEnd is recorded after DATA frame flow-control accounting, so
    // remote_window reflects the sent message payload.
    EXPECT_LT(attempt_tracer.GetHttpAnnotations()[2u]
                  .transport_stats()
                  ->remote_window,
              attempt_tracer.GetHttpAnnotations()[1u]
                  .transport_stats()
                  ->remote_window);
    EXPECT_LT(attempt_tracer.GetHttpAnnotations()[2u]
                  .stream_stats()
                  ->remote_window_delta,
              attempt_tracer.GetHttpAnnotations()[1u]
                  .stream_stats()
                  ->remote_window_delta);
  } else {
    EXPECT_EQ(attempt_tracer.GetTotalAnnotationsRecorded(), 0u);
    EXPECT_TRUE(attempt_tracer.GetHttpAnnotations().empty());
  }

  // Step 5: Tear down the transport cleanly before attempt_tracer goes out of
  // scope, ensuring the incoming server HEADERS frame has been processed.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get());
  teardown_step->Wait();

  // Incoming server response headers also record MetadataSizesAnnotation when
  // sampled.
  EXPECT_EQ(attempt_tracer.GetMetadataSizesAnnotationCount(),
            is_sampled ? 1u : 0u);
}

INSTANTIATE_TEST_SUITE_P(SamplingModes, Http2ClientHttpAnnotationTest,
                         ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "Sampled" : "Unsampled";
                         });

// Verifies that on a multi-step client call, kStart and kHeadWritten are
// recorded when initial metadata and the first message are written, while kEnd
// is deferred until HalfClose (END_STREAM) is written.
TEST_F(Http2ClientTransportTest,
       SampledStreamingCallRecordsEndOnlyOnHalfClose) {
  ExecCtx ctx;
  TestClientCallAttemptTracer attempt_tracer(/*is_sampled=*/true);
  const std::string data_payload(kString1);

  // Step 1: Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Start a sampled call and send Initial Metadata + first message
  // WITHOUT finishing sends yet.
  std::shared_ptr<EventSequenceEndpoint::Step> first_write_step =
      endpoint()->NewStep();
  first_write_step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  first_write_step->ThenExpectWrite({helper_.SerializedDataFrame(
      data_payload, /*stream_id=*/1u, /*end_stream=*/false)});

  CallInitiatorAndHandler call = MakeCall(TestInitialMetadata());
  Arena* const call_arena = call.handler.arena();
  call_arena->SetContext<CallTracer>(
      WrapCallAttemptTracer(&attempt_tracer, call_arena));
  client_transport_->StartCall(call.handler.StartCall());
  CallInitiator initiator = call.initiator;

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  initiator.SpawnGuarded("test-send-msg1", [initiator]() mutable {
    return Map(initiator.PushMessage(Arena::MakePooled<Message>(
                   SliceBuffer(Slice::FromExternalString(kString1)), 0u)),
               [](StatusFlag status) {
                 return status.ok() ? absl::OkStatus()
                                    : absl::InternalError("PushMessage failed");
               });
  });
  initiator.SpawnInfallible("test-wait", [initiator, &on_done]() mutable {
    return Seq(initiator.PullServerTrailingMetadata(),
               [&on_done](ServerMetadataHandle metadata) mutable {
                 on_done.Call();
                 return Empty{};
               });
  });

  first_write_step->Wait();

  // Step 3: Verify only kStart and kHeadWritten have been recorded so far.
  ASSERT_EQ(attempt_tracer.GetHttpAnnotations().size(), 2u);
  EXPECT_EQ(attempt_tracer.GetHttpAnnotations()[0u].http_type(),
            HttpAnnotation::Type::kStart);
  EXPECT_EQ(attempt_tracer.GetHttpAnnotations()[1u].http_type(),
            HttpAnnotation::Type::kHeadWritten);

  // Step 4: Finish sends (HalfClose -> empty DATA frame with end_stream=true)
  // and receive server Trailers-only.
  std::shared_ptr<EventSequenceEndpoint::Step> half_close_step =
      endpoint()->NewStep();
  half_close_step->ThenExpectWrite({helper_.SerializedEmptyDataFrame(
      /*stream_id=*/1u, /*end_stream=*/true)});
  half_close_step->ThenPerformRead({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
      /*stream_id=*/1u,
      /*end_headers=*/true, /*end_stream=*/true)});

  initiator.SpawnGuarded("test-finish-sends", [initiator]() mutable {
    return Seq([initiator]() mutable { return initiator.FinishSends(); },
               []() { return absl::OkStatus(); });
  });

  half_close_step->Wait();

  // Step 5: Verify kEnd is now recorded as the 3rd annotation.
  ValidateHttpAnnotations(attempt_tracer.GetHttpAnnotations());

  // Step 6: Tear down the transport cleanly.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get());
  teardown_step->Wait();
}

TEST_F(Http2ClientTransportTest,
       TestHttp2ClientTransportZeroLengthContinuationFlood) {
  // Verifies end-to-end zero-length CONTINUATION flood handling on the client.
  ExecCtx ctx;

  // Step 1: Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  // Step 2: Client starts stream 1, and server responds with an empty HEADERS
  // frame followed by kMaxNoopContinuationFrames - 1 empty CONTINUATION frames
  // without END_HEADERS. No GOAWAY should be written yet.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->ThenPerformRead([this](SliceBuffer& buffer) {
    buffer.Append(Slice(helper_
                            .SerializedHeaderFrame("", /*stream_id=*/1u,
                                                   /*end_headers=*/false,
                                                   /*end_stream=*/false)
                            .TakeCSlice()));
    for (uint16_t i = 0u; i < kMaxNoopContinuationFrames - 1u; ++i) {
      buffer.Append(
          Slice(helper_
                    .SerializedContinuationFrame("", /*stream_id=*/1u,
                                                 /*end_headers=*/false)
                    .TakeCSlice()));
    }
  });

  bool trailing_metadata_received = false;
  CallInitiator initiator = StartCall(TestInitialMetadata());
  initiator.SpawnInfallible(
      "test-wait",
      [initiator, &on_done, &trailing_metadata_received]() mutable {
        return Seq(
            initiator.PullServerTrailingMetadata(),
            [&on_done,
             &trailing_metadata_received](ServerMetadataHandle metadata) {
              trailing_metadata_received = true;
              EXPECT_EQ(metadata->get(GrpcStatusMetadata()),
                        GRPC_STATUS_RESOURCE_EXHAUSTED);
              EXPECT_THAT(
                  metadata->get_pointer(GrpcMessageMetadata()),
                  ::testing::Pointee(::testing::Property(
                      &Slice::as_string_view,
                      GrpcErrors::kTooManyZeroLengthContinuationFrames)));
              on_done.Call();
              return Empty{};
            });
      });

  step1->Wait();
  event_engine()->Tick();
  EXPECT_FALSE(trailing_metadata_received);

  // Step 3: Server sends the kMaxNoopContinuationFrames-th empty CONTINUATION
  // frame without END_HEADERS. Verify that the client sends
  // GOAWAY(ENHANCE_YOUR_CALM) and RST_STREAM(ENHANCE_YOUR_CALM) for stream 1.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedContinuationFrame("", /*stream_id=*/1u,
                                          /*end_headers=*/false),
  });
  step2->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/GrpcErrors::kTooManyZeroLengthContinuationFrames,
          /*last_stream_id=*/0u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step2->Wait();
  event_engine()->Tick();
  EXPECT_TRUE(trailing_metadata_received);
}

TEST_F(Http2ClientTransportTest,
       TestHttp2ClientTransportMaxSecurityFramesPerReadCycle) {
  // Verifies that up to kCurrentCycleMaxSecurityFrames SECURITY frames are
  // allowed per read cycle, completing a write cycle resets the counter, and
  // exceeding kCurrentCycleMaxSecurityFrames in a single cycle closes the
  // connection with GOAWAY(ENHANCE_YOUR_CALM).
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Server sends kCurrentCycleMaxSecurityFrames SECURITY frames followed by a
  // SETTINGS frame. Client writes a SETTINGS ACK back, completing a write cycle
  // and resetting the read-cycle counters.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead([this](SliceBuffer& buf) {
    for (uint32_t i = 0u; i < kCurrentCycleMaxSecurityFrames; ++i) {
      EventEngineSlice frame =
          helper_.SerializedSecurityFrame((i % 2u == 0u) ? "" : "key");
      buf.Append(Slice(frame.TakeCSlice()));
    }
    EventEngineSlice settings = helper_.SerializedSettingsFrame({});
    buf.Append(Slice(settings.TakeCSlice()));
  });
  step1->ThenExpectWrite({
      helper_.SerializedSettingsFrameAck(),
  });
  step1->Wait();
  event_engine()->Tick();

  // Verify that another kCurrentCycleMaxSecurityFrames frames from server will
  // not trigger a GOAWAY because the counter was reset.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead([this](SliceBuffer& buf) {
    for (uint32_t i = 0u; i < kCurrentCycleMaxSecurityFrames; ++i) {
      EventEngineSlice frame =
          helper_.SerializedSecurityFrame((i % 2u == 0u) ? "" : "payload");
      buf.Append(Slice(frame.TakeCSlice()));
    }
  });
  step2->Wait();
  event_engine()->Tick();

  // One more SECURITY frame must trigger GOAWAY(ENHANCE_YOUR_CALM).
  const std::shared_ptr<EventSequenceEndpoint::Step> step3 =
      endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedSecurityFrame("overflow"),
  });
  step3->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/GrpcErrors::kTooManySecurityFrames,
          /*last_stream_id=*/0u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step3->Wait();
}

namespace {

class TestFramingEndpointExtension : public TransportFramingEndpointExtension {
 public:
  void SetSendFrameCallback(
      absl::AnyInvocable<void(SliceBuffer)> send_frame_callback) override {
    send_frame_callback_ = std::move(send_frame_callback);
  }

  void ReceiveFrame(SliceBuffer payload) override {
    received_payloads_.push_back(payload.JoinIntoString());
  }

  absl::AnyInvocable<void(SliceBuffer)> send_frame_callback_;
  std::vector<std::string> received_payloads_;
};

class FramingMockEndpoint
    : public grpc_event_engine::experimental::MockEndpoint {
 public:
  FramingMockEndpoint(
      std::shared_ptr<
          grpc_event_engine::experimental::BaseMockEndpointController>
          controller,
      TransportFramingEndpointExtension* extension)
      : MockEndpoint(std::move(controller)), extension_(extension) {}

  void* QueryExtension(absl::string_view id) override {
    if (id == TransportFramingEndpointExtension::EndpointExtensionName()) {
      return extension_;
    }
    return MockEndpoint::QueryExtension(id);
  }

 private:
  TransportFramingEndpointExtension* extension_;
};

}  // namespace

TEST_F(Http2ClientTransportTest, TestHandshakePipelinedInvalidFrame) {
  // Verifies that when the peer pipelines an invalid frame immediately after
  // its initial SETTINGS frame (buffered in read_buffer at handshake handoff),
  // SpawnTransportLoops() executes safely on transport_party_ without racing
  // with ReadLoop/CloseTransport.
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/true);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs().SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
          handshake_settings, Timestamp::Now()));

  // Release EventSequenceEndpoint's default PromiseEndpoint so its MockEndpoint
  // does not retain a shared_ptr cycle back to endpoint().
  endpoint()->promise_endpoint() = PromiseEndpoint();
  // Pre-buffer an invalid DATA frame on stream 0.
  SliceBuffer initial_read_buffer;
  initial_read_buffer.Append(
      Slice::FromCopiedBuffer("\x00\x00\x00\x00\x00\x00\x00\x00\x00", 9));
  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          endpoint()),
      std::move(initial_read_buffer));
  client_transport_ = MakeOrphanable<Http2ClientTransport>(
      std::move(promise_endpoint), std::move(channel_args), event_engine(),
      /*on_receive_settings=*/nullptr);

  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  // First write cycle emits the handshake SETTINGS ACK; ReadLoop triggers
  // immediate GOAWAY(PROTOCOL_ERROR) in the next write cycle.
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});
  step->ThenExpectWrite([](SliceBuffer& buf) {
    ASSERT_GE(buf.Length(), 17u);
    uint8_t header[9];
    buf.CopyFirstNBytesIntoBuffer(9, header);
    Http2FrameHeader hdr = Http2FrameHeader::Parse(header);
    EXPECT_EQ(hdr.type, 7u);  // GOAWAY
  });
  client_transport_->SpawnTransportLoops();
  step->Wait();
  client_transport_.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ClientTransportTest, TestHandshakePipelinedSettingsAck) {
  // Verifies that a peer-pipelined SETTINGS ACK buffered in read_buffer at
  // handshake handoff is processed cleanly on transport_party_ without racing
  // with WaitForSettingsTimeout().
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/true);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs()
          .Set(GRPC_ARG_SETTINGS_TIMEOUT, 100)
          .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
              handshake_settings, Timestamp::Now() - Duration::Seconds(5)));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  SliceBuffer initial_read_buffer;
  EventEngineSlice ack = helper_.SerializedSettingsFrameAck();
  initial_read_buffer.Append(Slice(ack.TakeCSlice()));
  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          endpoint()),
      std::move(initial_read_buffer));
  client_transport_ = MakeOrphanable<Http2ClientTransport>(
      std::move(promise_endpoint), std::move(channel_args), event_engine(),
      /*on_receive_settings=*/nullptr);

  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});
  client_transport_->SpawnTransportLoops();
  step->Wait();
  // Advance past the settings timeout and confirm the connection did not close.
  event_engine()->TickForDuration(std::chrono::seconds(1));
  event_engine()->TickUntilIdle();

  const std::shared_ptr<EventSequenceEndpoint::Step> close_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(close_step.get());
  close_step->Wait();
  client_transport_.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ClientTransportTest, TestHandshakePipelinedSecurityFramePreserved) {
  // Verifies that a peer-pipelined SECURITY frame buffered right after the
  // initial SETTINGS frame is delivered to TransportFramingEndpointExtension
  // rather than dropped before MultiplexerLoop runs.
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/true);
  handshake_settings.mutable_local().SetAllowSecurityFrame(true);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs()
          .Set(GRPC_ARG_SECURITY_FRAME_ALLOWED, true)
          .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
              handshake_settings, Timestamp::Now()));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  TestFramingEndpointExtension framing_ext;
  SliceBuffer initial_read_buffer;
  EventEngineSlice sec_frame =
      helper_.SerializedSecurityFrame("pipelined-client-psp-key");
  initial_read_buffer.Append(Slice(sec_frame.TakeCSlice()));
  EventEngineSlice ack = helper_.SerializedSettingsFrameAck();
  initial_read_buffer.Append(Slice(ack.TakeCSlice()));
  PromiseEndpoint promise_endpoint(
      std::make_unique<FramingMockEndpoint>(endpoint(), &framing_ext),
      std::move(initial_read_buffer));
  client_transport_ = MakeOrphanable<Http2ClientTransport>(
      std::move(promise_endpoint), std::move(channel_args), event_engine(),
      /*on_receive_settings=*/nullptr);

  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});
  client_transport_->SpawnTransportLoops();
  step->Wait();
  event_engine()->TickUntilIdle();

  EXPECT_NE(framing_ext.send_frame_callback_, nullptr);
  EXPECT_THAT(framing_ext.received_payloads_,
              ::testing::ElementsAre("pipelined-client-psp-key"));

  const std::shared_ptr<EventSequenceEndpoint::Step> close_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(close_step.get());
  close_step->Wait();
  client_transport_.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ClientTransportTest,
       TestHandshakeDoesNotSendDuplicateTransportWindowUpdate) {
  // Verifies that when Http2SettingsHandshakeResult records an initial
  // connection-level WINDOW_UPDATE(0) already sent by the handshaker,
  // Http2ClientTransport's first write emits only the SETTINGS ACK and no
  // duplicate WINDOW_UPDATE(0).
  ExecCtx ctx;
  constexpr uint32_t kInitialWindow = 4u * 1024 * 1024;
  constexpr uint32_t kWindowUpdateSent = kInitialWindow - 65535u;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/true);
  handshake_settings.mutable_local().SetInitialWindowSize(kInitialWindow);
  handshake_settings.mutable_local().SetMaxFrameSize(kInitialWindow);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs().SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
          handshake_settings, Timestamp::Now(), kWindowUpdateSent));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  SliceBuffer initial_read_buffer;
  EventEngineSlice ack = helper_.SerializedSettingsFrameAck();
  initial_read_buffer.Append(Slice(ack.TakeCSlice()));
  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          endpoint()),
      std::move(initial_read_buffer));
  client_transport_ = MakeOrphanable<Http2ClientTransport>(
      std::move(promise_endpoint), std::move(channel_args), event_engine(),
      /*on_receive_settings=*/nullptr);

  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  // Strict write expectation: fails if a duplicate WINDOW_UPDATE(0) is written.
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});
  client_transport_->SpawnTransportLoops();
  step->Wait();
  event_engine()->TickUntilIdle();

  const std::shared_ptr<EventSequenceEndpoint::Step> close_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(close_step.get());
  close_step->Wait();
  client_transport_.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ClientTransportTest,
       TestCloseBeforeSpawnTransportLoopsClosesImmediately) {
  // Validates that closing the client transport before SpawnTransportLoops()
  // completes immediately without sending GOAWAY or waiting for
  // kGoawaySendTimeoutSeconds.
  ExecCtx ctx;
  std::shared_ptr<std::optional<absl::Status>> on_receive_settings_status =
      std::make_shared<std::optional<absl::Status>>();

  // 1. Initialize the transport without spawning transport loops.
  InitTransport(GetChannelArgs(),
                [on_receive_settings_status](absl::StatusOr<uint32_t> status) {
                  *on_receive_settings_status = status.status();
                });
  // Empty step fails on any write, ensuring no GOAWAY frame is sent.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  event_engine()->TickUntilIdle();
  ASSERT_FALSE(on_receive_settings_status->has_value());

  // 2. Orphan the transport and verify close completes without waiting
  //    kGoawaySendTimeoutSeconds.
  const grpc_event_engine::experimental::FuzzingEventEngine::Time
      close_start_time = event_engine()->Now();
  client_transport_.reset();
  event_engine()->TickUntilIdle();
  ASSERT_TRUE(on_receive_settings_status->has_value());
  EXPECT_EQ(on_receive_settings_status->value().code(),
            absl::StatusCode::kUnavailable);
  const int64_t close_elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          event_engine()->Now() - close_start_time)
          .count();
  EXPECT_LT(close_elapsed_ms,
            static_cast<int64_t>(kGoawaySendTimeoutSeconds) * 1000);
}

TEST_F(Http2ClientTransportTest,
       TestCloseBeforeMultiplexerLoopSpawnsClosesImmediately) {
  // Validates that when CloseTransport polls on the transport party before
  // SpawnTransportLoopsInternal() spawns MultiplexerLoop, teardown completes
  // immediately without waiting for kGoawaySendTimeoutSeconds.
  ExecCtx ctx;
  std::shared_ptr<std::optional<absl::Status>> on_receive_settings_status =
      std::make_shared<std::optional<absl::Status>>();

  // 1. Initialize the transport and register an empty step that fails on any
  //    write.
  InitTransport(GetChannelArgs(),
                [on_receive_settings_status](absl::StatusOr<uint32_t> status) {
                  *on_receive_settings_status = status.status();
                });
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  event_engine()->TickUntilIdle();
  ASSERT_FALSE(on_receive_settings_status->has_value());

  // 2. Occupy the transport party while queueing CloseTransport ahead of
  //    SpawnTransportLoops so CloseTransport polls before MultiplexerLoop is
  //    spawned, and SpawnTransportLoopsInternal() subsequently exits early.
  const grpc_event_engine::experimental::FuzzingEventEngine::Time
      close_start_time = event_engine()->Now();
  RefCountedPtr<Http2ClientTransport> transport_ref =
      client_transport()->RefAsSubclass<Http2ClientTransport>();
  client_transport()->TestOnlySpawnPromise(
      "BlockParty", [this, transport_ref = std::move(transport_ref)]() {
        client_transport_.reset();
        transport_ref->SpawnTransportLoops();
        return Empty{};
      });

  // 3. Verify close completes immediately without waiting
  //    kGoawaySendTimeoutSeconds.
  event_engine()->TickUntilIdle();
  ASSERT_TRUE(on_receive_settings_status->has_value());
  EXPECT_EQ(on_receive_settings_status->value().code(),
            absl::StatusCode::kUnavailable);
  const int64_t close_elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          event_engine()->Now() - close_start_time)
          .count();
  EXPECT_LT(close_elapsed_ms,
            static_cast<int64_t>(kGoawaySendTimeoutSeconds) * 1000);
}

TEST_F(Http2ClientTransportTest, PopulatesCallFinalInfoTransportStreamStats) {
  // Verifies that Http2ClientTransport populates SynchronizedCallFinalInfo's
  // transport_stream_stats (outgoing bytes, incoming bytes, and stream latency)
  // in the call Arena before server trailing metadata completes the call.
  ExecCtx ctx;

  // Step 1: Initialize transport with BDP disabled for deterministic framing
  // and exchange HTTP/2 settings.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Set up the initial HEADERS write expectation first (StartCall
  // synchronously triggers a write cycle), then create the call, retain a
  // reference to its Arena, and start the stream.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });

  CallInitiatorAndHandler call = MakeCall(TestInitialMetadata());
  const RefCountedPtr<Arena> call_arena = call.initiator.arena()->Ref();
  call_arena->SetContext<SynchronizedCallFinalInfo>(
      call_arena->New<SynchronizedCallFinalInfo>());
  client_transport_->StartCall(call.handler.StartCall());
  CallInitiator initiator = std::move(call.initiator);

  step1->Wait();

  // Step 3: Send a 6-byte request message ("Hello!") and half-close client
  // sends, coalesced into a single DATA frame with END_STREAM=true.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenExpectWrite({
      helper_.SerializedDataFrame("Hello!", /*stream_id=*/1u,
                                  /*end_stream=*/true),
  });
  initiator.SpawnGuarded("test-send", [initiator]() mutable {
    return Seq(initiator.PushMessage(Arena::MakePooled<Message>(
                   SliceBuffer(Slice::FromExternalString("Hello!")),
                   /*flags=*/0u)),
               [initiator]() mutable {
                 initiator.FinishSends();
                 return absl::OkStatus();
               });
  });
  step2->Wait();

  // Step 4: Peer sends server initial metadata, a 6-byte response message
  // ("World!"), and server trailing metadata (END_STREAM=true).
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());

  initiator.SpawnInfallible("test-recv", [initiator, &on_done]() mutable {
    return Seq(
        initiator.PullServerInitialMetadata(),
        [](std::optional<ServerMetadataHandle> header) {
          EXPECT_TRUE(header.has_value());
        },
        initiator.PullMessage(),
        [](ServerToClientNextMessage message) {
          EXPECT_TRUE(message.ok());
          EXPECT_TRUE(message.has_value());
          if (message.ok() && message.has_value()) {
            EXPECT_EQ(message.value().payload()->JoinIntoString(), "World!");
          }
        },
        initiator.PullServerTrailingMetadata(),
        [&on_done](ServerMetadataHandle /*metadata*/) {
          on_done.Call();
          return Empty{};
        });
  });

  const std::shared_ptr<EventSequenceEndpoint::Step> step3 =
      endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedDataFrame("World!", /*stream_id=*/1u,
                                  /*end_stream=*/false),
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/true),
  });
  step3->Wait();
  event_engine()->Tick();

  // Step 5: Tear down the transport.
  const std::shared_ptr<EventSequenceEndpoint::Step> step4 =
      endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get());
  step4->Wait();

  // Step 6: Verify SynchronizedCallFinalInfo in the call Arena carries exact
  // outgoing/incoming data, framing, and header byte counts and finite latency.
  const SynchronizedCallFinalInfo* const final_info_ctx =
      call_arena->GetContext<SynchronizedCallFinalInfo>();
  ASSERT_NE(final_info_ctx, nullptr);
  const grpc_call_final_info final_info = final_info_ctx->Snapshot();
  const grpc_transport_stream_stats& stream_stats =
      final_info.stats.transport_stream_stats;

  // Outgoing: 1 HEADERS frame (9 framing + 26 header bytes) + 1 DATA frame
  // (9 frame header + 5 gRPC message prefix = 14 framing bytes, 6 data bytes).
  EXPECT_EQ(stream_stats.outgoing.data_bytes, 6u);
  EXPECT_EQ(stream_stats.outgoing.framing_bytes,
            kFrameHeaderSize + kFrameHeaderSize + kGrpcHeaderSizeInBytes);
  EXPECT_EQ(stream_stats.outgoing.header_bytes, kPathDemoServiceStep.size());

  // Incoming: initial HEADERS (9 framing + 26 header bytes) + DATA (9 frame
  // header + 5 gRPC prefix = 14 framing bytes, 6 data bytes) + trailing HEADERS
  // (9 framing + 26 header bytes).
  EXPECT_EQ(stream_stats.incoming.data_bytes, 6u);
  EXPECT_EQ(stream_stats.incoming.framing_bytes,
            (3u * kFrameHeaderSize) + kGrpcHeaderSizeInBytes);
  EXPECT_EQ(stream_stats.incoming.header_bytes,
            2u * kPathDemoServiceStep.size());

  // Stream latency must be populated (not gpr_inf_future) and non-negative.
  EXPECT_NE(gpr_time_cmp(stream_stats.latency, gpr_inf_future(GPR_TIMESPAN)),
            0);
  EXPECT_GE(gpr_time_cmp(stream_stats.latency, gpr_time_0(GPR_TIMESPAN)), 0);
}

TEST_F(Http2ClientTransportTest, PopulatesCallFinalInfoLatencyOnWriteError) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenExpectWriteError(absl::UnavailableError("write failed"));

  CallInitiatorAndHandler call = MakeCall(TestInitialMetadata());
  const RefCountedPtr<Arena> call_arena = call.initiator.arena()->Ref();
  call_arena->SetContext<SynchronizedCallFinalInfo>(
      call_arena->New<SynchronizedCallFinalInfo>());
  client_transport_->StartCall(call.handler.StartCall());
  CallInitiator initiator = std::move(call.initiator);
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(on_done, Call());
  initiator.SpawnInfallible("test-recv", [initiator, &on_done]() mutable {
    return Seq(
        initiator.PullServerTrailingMetadata(),
        [&on_done](ServerMetadataHandle metadata) {
          EXPECT_TRUE(metadata->get(GrpcCallWasCancelled()).value_or(false));
          on_done.Call();
          return Empty{};
        });
  });
  step->Wait();

  client_transport_.reset();
  event_engine()->TickUntilIdle();

  const SynchronizedCallFinalInfo* const final_info_ctx =
      call_arena->GetContext<SynchronizedCallFinalInfo>();
  ASSERT_NE(final_info_ctx, nullptr);
  const gpr_timespec latency =
      final_info_ctx->Snapshot().stats.transport_stream_stats.latency;
  EXPECT_NE(gpr_time_cmp(latency, gpr_inf_future(GPR_TIMESPAN)), 0);
  EXPECT_GE(gpr_time_cmp(latency, gpr_time_0(GPR_TIMESPAN)), 0);
}

// TODO(tjagtap) : [PH2][P4] Write tests similar to
// TestHeaderDataHeaderFrameOrder for Continuation frame read.

// TODO(tjagtap) : [PH2][P4] Write tests
// 1. Client receives header frame with unknown stream id.
// 2. Client receives DATA frame with unknown stream id.
// 3. Client receives DATA frame when it is waiting for a continuation frame.
// 4. Received 1 initial metadata, and then 1 trailing metadata but trailing
// metadata HEADER frame does not have END_STREAM set.
// 5. Received HEADER frame after half close.
// 6. Received DATA frame after half close.
// 7. Data frame with unknown stream ID
// 8. Data frame with only half a message and then end stream
// 9. One data frame with a full message
// 10. Three data frames with one full message
// 11. One data frame with three full messages. All messages should be pushed.
// Will need to mock the call_initiator object and test this along with the
// Header reading code. Because we need a stream in place for the lookup to
// work.

}  // namespace testing

}  // namespace http2
}  // namespace grpc_core

// TODO(tjagtap) : [PH2][P4] : Write a test for Settings, and Settings
// Acks, Incoming and Outgoing

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  // Must call to create default EventEngine.
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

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
#include <grpc/event_engine/slice.h>
#include <grpc/grpc.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/slice.h>
#include <grpc/support/time.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/call_destination.h"
#include "src/core/call/call_filters.h"
#include "src/core/call/call_spine.h"
#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/call/metadata_info.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_manager.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport.h"
#include "src/core/ext/transport/chttp2/transport/read_context.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/loop.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/transport/call_final_info.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/lib/transport/transport_framing_endpoint_extension.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/util/crash.h"
#include "src/core/util/notification.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "test/core/event_engine/fuzzing_event_engine/fuzzing_event_engine.h"
#include "test/core/test_util/fake_stats_plugin.h"
#include "test/core/test_util/mock_endpoint.h"
#include "test/core/transport/chttp2/http2_common_test_inputs.h"
#include "test/core/transport/chttp2/http2_frame_test_helper.h"
#include "test/core/transport/util/transport_test.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace http2 {
namespace testing {

using EventEngineSlice = grpc_event_engine::experimental::Slice;
using ::testing::MockFunction;
using ::testing::Pointee;
using ::testing::Property;
using ::testing::StrictMock;
using util::testing::EventSequenceEndpoint;

constexpr absl::string_view kConnectionClosed = "Connection closed";
const std::vector<uint8_t> kGrpcStatusOK = {0x40, 0x0b, 0x67, 0x72, 0x70,
                                            0x63, 0x2d, 0x73, 0x74, 0x61,
                                            0x74, 0x75, 0x73, 0x01, 0x30};
const std::vector<uint8_t> kGrpcStatusCancelled = {
    0x40, 0x0b, 0x67, 0x72, 0x70, 0x63, 0x2d, 0x73, 0x74, 0x61,
    0x74, 0x75, 0x73, 0x01, 0x31, 0x00, 0x0c, 0x67, 0x72, 0x70,
    0x63, 0x2d, 0x6d, 0x65, 0x73, 0x73, 0x61, 0x67, 0x65, 0x00};
const std::vector<uint8_t> kGrpcStatusCancelledOnly = {
    0x40, 0x0b, 'g', 'r', 'p', 'c',  '-', 's',
    't',  'a',  't', 'u', 's', 0x01, '1'};

// Tarpit duration that only expires if a test advances the simulated clock
// past it.
constexpr int kLongTarpitDurationMs = 60 * 60 * 1000;  // 1 hour.

class Http2ServerTransportTest : public Http2TransportTest {
 public:
  Http2ServerTransportTest() = default;

  Http2ServerTransportTest(const Http2ServerTransportTest&) = delete;
  Http2ServerTransportTest& operator=(const Http2ServerTransportTest&) = delete;
  Http2ServerTransportTest(Http2ServerTransportTest&&) = delete;
  Http2ServerTransportTest& operator=(Http2ServerTransportTest&&) = delete;

  void TearDown() override {
    ExecCtx ctx;
    server_transport_.reset();
    Http2TransportTest::TearDown();
  }

 protected:
  // Initializes the transport with the given channel args.
  void InitTransport(ChannelArgs channel_args,
                     absl::AnyInvocable<void(absl::StatusOr<uint32_t>)>
                         on_receive_settings = nullptr) {
    server_transport_ = MakeOrphanable<Http2ServerTransport>(
        std::move(endpoint()->promise_endpoint()), std::move(channel_args),
        event_engine(), std::move(on_receive_settings),
        /*on_close_callback=*/nullptr);
  }

  void SpawnTransportLoopsAndExchangeSettings(
      const std::optional<std::vector<Http2SettingsFrame::Setting>>&
          expected_server_settings = std::nullopt) {
    ExecCtx ctx;
    const std::shared_ptr<EventSequenceEndpoint::Step> step =
        endpoint()->NewStep();
    server_transport_->SetCallDestination(
        MakeRefCounted<TestCallDestination>(this));
    AddTransportStartExpectations(step.get(), expected_server_settings);
    step->Wait();
    // This tick ensures that settings ack is read by the ReadLoop. This is
    // needed as the ReadLoop stalls after reading the first settings frame and
    // re-starts after sending the first settings ack frame.
    event_engine()->Tick();
  }

  void AddTransportStartExpectations(
      EventSequenceEndpoint::Step* step,
      const std::optional<std::vector<Http2SettingsFrame::Setting>>&
          expected_server_settings = std::nullopt) {
    step->ThenPerformRead({
        EventEngineSlice(
            grpc_slice_from_copied_string(GRPC_CHTTP2_CLIENT_CONNECT_STRING)),
        helper_.SerializedDefaultClientSettingsFrame(),
    });

    step->ThenExpectWrite({
        expected_server_settings.has_value()
            ? helper_.SerializedSettingsFrame(*expected_server_settings)
            : helper_.SerializedDefaultServerSettingsFrame(),
        helper_.SerializedSettingsFrameAck(),
    });

    step->ThenPerformRead({
        helper_.SerializedSettingsFrameAck(),
    });
  }

  // To allow access to protected members of TransportTest
  Http2ServerTransport* server_transport() const {
    return server_transport_.get();
  }

  void ResetServerTransport() { server_transport_.reset(); }

  class TestCallDestination : public UnstartedCallDestination {
   public:
    explicit TestCallDestination(Http2ServerTransportTest* test)
        : test_(test) {}
    void StartCall(UnstartedCallHandler unstarted_call_handler) override {
      LOG(INFO) << "TestCallDestination::StartCall";
      test_->stream_data_->StartCall(std::move(unstarted_call_handler));
    }
    void Orphaned() override { /*no-op*/ }

   private:
    Http2ServerTransportTest* test_;
  };

  struct StreamDataBase : public RefCounted<StreamDataBase> {
    virtual void StartCall(UnstartedCallHandler unstarted_call_handler) = 0;
  };

  template <typename PromiseFactoryFactory>
  struct StreamData : public StreamDataBase {
    explicit StreamData(PromiseFactoryFactory&& promise_factory_factory)
        : promise_factory_factory(
              std::forward<PromiseFactoryFactory>(promise_factory_factory)) {}

    void StartCall(UnstartedCallHandler unstarted_call_handler) override {
      LOG(INFO) << "StreamData::StartCall";
      auto call_handler = unstarted_call_handler.StartCall();
      call_handler.SpawnGuarded(
          "StreamData", std::move(promise_factory_factory(call_handler)));
    }

    PromiseFactoryFactory promise_factory_factory;
  };

  // The underlying promise passed to this function will be polled for the next
  // stream created on the transport. For now, we only support a single stream
  // active at a time.
  template <typename PromiseFactoryFactory>
  void AddStream(PromiseFactoryFactory&& promise_factory_factory) {
    stream_data_ = MakeRefCounted<StreamData<PromiseFactoryFactory>>(
        std::forward<PromiseFactoryFactory>(promise_factory_factory));
  }

  void AddTransportCloseExpectations(EventSequenceEndpoint::Step* step,
                                     const uint32_t last_stream_id = 0) {
    step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
    step->ThenExpectWrite({
        helper_.SerializedGoawayFrame(
            /*debug_data=*/kConnectionClosed, last_stream_id,
            /*error_code=*/
            static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
    });
  }

  // Initializes the server transport with `channel_args`, runs a single stream,
  // invokes `verify_arena` on the stream's arena, and closes the transport.
  void RunSingleStreamAndVerifyArena(
      ChannelArgs channel_args, absl::AnyInvocable<void(Arena*)> verify_arena) {
    InitTransport(std::move(channel_args));
    SpawnTransportLoopsAndExchangeSettings();

    StrictMock<MockFunction<void()>> on_stream_verified;
    EXPECT_CALL(on_stream_verified, Call());
    AddStream([&on_stream_verified, &verify_arena](CallHandler call_handler) {
      return [call_handler, &on_stream_verified, &verify_arena]() mutable {
        return TrySeq(
            call_handler.PullClientInitialMetadata(),
            [call_handler, &on_stream_verified,
             &verify_arena](ClientMetadataHandle /*metadata*/) mutable {
              verify_arena(call_handler.arena());
              on_stream_verified.Call();
              return Map(call_handler.WasCancelled(),
                         [](const bool /*cancelled*/) -> absl::Status {
                           return absl::OkStatus();
                         });
            });
      };
    });

    const std::shared_ptr<EventSequenceEndpoint::Step> step =
        endpoint()->NewStep();
    step->ThenPerformRead({
        helper_.SerializedHeaderFrame(
            /*payload=*/std::string(kPathDemoServiceStep.begin(),
                                    kPathDemoServiceStep.end()),
            /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
    });
    step->ThenPerformRead({
        helper_.SerializedResetStreamFrame(
            /*stream_id=*/1u,
            /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kCancel)),
    });
    step->Wait();
    event_engine()->Tick();

    const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
        endpoint()->NewStep();
    AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1u);
    teardown_step->Wait();
  }

  static constexpr absl::string_view kGoawayDebugData =
      "Server is stopping to serve requests.";

 private:
  OrphanablePtr<Http2ServerTransport> server_transport_;
  RefCountedPtr<StreamDataBase> stream_data_;
};

TEST_F(Http2ServerTransportTest, TestHttp2ServerTransportObjectCreation) {
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  EXPECT_EQ(server_transport()->filter_stack_transport(), nullptr);
  EXPECT_EQ(server_transport()->client_transport(), nullptr);
  EXPECT_NE(server_transport()->server_transport(), nullptr);
  EXPECT_EQ(server_transport()->GetTransportName(), "http2");
  EXPECT_GT(server_transport()->TestOnlyTransportFlowControlWindow(), 0);

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  AddTransportCloseExpectations(step.get());
  step->Wait();
}

TEST_F(Http2ServerTransportTest, TestHttp2ServerTransportWriteFromCall) {
  const std::string data_payload(kString1);

  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Client initiates a stream.
  auto step = endpoint()->NewStep();
  auto factory_factory = [](CallHandler call_handler) {
    LOG(INFO) << "New stream created on the server";

    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle metadata) mutable {
            LOG(INFO) << "Client initial metadata: " << metadata->DebugString();
            EXPECT_THAT(metadata->get_pointer(PeerString()),
                        Pointee(Property(&Slice::as_string_view,
                                         "ipv4:127.0.0.1:12345")));
            EXPECT_THAT(metadata->get_pointer(LocalAddressString()),
                        Pointee(Property(&Slice::as_string_view,
                                         "ipv4:127.0.0.1:6789")));
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            MessageHandle message = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString(kString1)), 0);
            return call_handler.PushMessage(std::move(message));
          },
          [call_handler]() mutable {
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(
                    ServerMetadataFromStatus(absl::CancelledError()));
            EXPECT_TRUE(push_status.ok());
          });
    };
  };
  AddStream(std::move(factory_factory));

  // Client sends a header frame.
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });

  step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(
           std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
           /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/false),
       helper_.SerializedDataFrame(
           std::string(kString1.begin(), kString1.end()),
           /*stream_id=*/1, /*end_stream=*/false),
       helper_.SerializedHeaderFrame(std::string(kGrpcStatusCancelled.begin(),
                                                 kGrpcStatusCancelled.end()),
                                     /*stream_id=*/1, /*end_headers=*/true,
                                     /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});
  step->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get(), /*last_stream_id=*/1);
  step2->Wait();
}

TEST_F(Http2ServerTransportTest, ClientInitiatedCancellationTest) {
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();
  StrictMock<MockFunction<void(bool)>> on_done;
  EXPECT_CALL(on_done, Call(true));

  auto factory_factory = [&on_done](CallHandler call_handler) {
    return [call_handler, &on_done]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler, &on_done](ClientMetadataHandle metadata) mutable {
            return Map(call_handler.WasCancelled(),
                       [&on_done](bool cancelled) -> absl::Status {
                         on_done.Call(cancelled);
                         return absl::OkStatus();
                       });
          });
    };
  };
  AddStream(std::move(factory_factory));

  auto step = endpoint()->NewStep();
  // Client sends a header frame to start stream 1.
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });
  // Client sends RST_STREAM.
  step->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kCancel)),
  });
  step->Wait();
  // Tick to allow the server transport to process the RST_STREAM frame and
  // cancel the stream.
  event_engine()->Tick();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get(), /*last_stream_id=*/1);
  step2->Wait();
}

TEST_F(Http2ServerTransportTest, ServerApplicationInitiatedCancellationTest) {
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle metadata) mutable {
                      call_handler.PushServerTrailingMetadata(
                          ServerMetadataFromStatus(absl::CancelledError()));
                      return absl::OkStatus();
                    });
    };
  };
  AddStream(std::move(factory_factory));

  auto step = endpoint()->NewStep();
  // Client sends a header frame to start stream 1.
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });

  // We expect Trailers-Only with CANCELLED status.
  // And we ALSO expect RST_STREAM(NO_ERROR) because trailing metadata is
  // followed by RST_STREAM.
  step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(std::string(kGrpcStatusCancelled.begin(),
                                                 kGrpcStatusCancelled.end()),
                                     /*stream_id=*/1, /*end_headers=*/true,
                                     /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});

  step->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get(), /*last_stream_id=*/1);
  step2->Wait();
}

TEST_F(Http2ServerTransportTest, ServerApplicationErrorTest) {
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [](ClientMetadataHandle metadata) -> absl::Status {
                      // Server application fails with error.
                      return absl::CancelledError();
                    });
    };
  };
  AddStream(std::move(factory_factory));

  auto step = endpoint()->NewStep();
  // Client sends a header frame to start stream 1.
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });

  // We expect Trailers-Only with CANCELLED status.
  // And we ALSO expect RST_STREAM(NO_ERROR) because trailing metadata is
  // followed by RST_STREAM.
  step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(std::string(kGrpcStatusCancelled.begin(),
                                                 kGrpcStatusCancelled.end()),
                                     /*stream_id=*/1, /*end_headers=*/true,
                                     /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});

  step->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get(), /*last_stream_id=*/1);
  step2->Wait();
}

// TODO(tjagtap): [PH2][P0] Re-enable this test once the bug is fixed.
TEST_F(Http2ServerTransportTest,
       DISABLED_ServerApplicationErrorClientHalfClosedTest) {
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [](ClientMetadataHandle metadata) -> absl::Status {
                      // Server application fails with error.
                      return absl::CancelledError();
                    });
    };
  };
  AddStream(std::move(factory_factory));

  auto step = endpoint()->NewStep();
  // Client sends a header frame to start stream 1, and half-closes.
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true,
          /*end_stream=*/true),
  });

  // We expect Trailers-Only with CANCELLED status.
  // And we ALSO expect RST_STREAM(NO_ERROR) because trailing metadata is
  // followed by RST_STREAM, even if the client already half-closed.
  step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(std::string(kGrpcStatusCancelled.begin(),
                                                 kGrpcStatusCancelled.end()),
                                     /*stream_id=*/1, /*end_headers=*/true,
                                     /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});

  step->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get(), /*last_stream_id=*/1);
  step2->Wait();
}

////////////////////////////////////////////////////////////////////////////////
// Ping tests

TEST_F(Http2ServerTransportTest, TestHttp2ServerTransportPingRead) {
  // Simple test to validate a proper ping ack is sent out on receiving a ping
  // request.
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Client sends a ping request.
  // 3. Server sends a ping ack.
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

TEST_F(Http2ServerTransportTest, TestHttp2ServerTransportPingWrite) {
  // Test to validate end-to-end ping request and response.
  // This test asserts the following:
  // 1. A ping request is written to the endpoint. The opaque id is not verified
  // while endpoint write as it is an internally generated random number.
  // 2. The ping request promise is resolved once ping ack is received.
  // 3. Redundant acks are ignored.
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Client sends a ping ack for an unknown opaque ID.
  // 3. Server sends a ping request.
  // 4. Client sends a ping ack for the ping request.
  StrictMock<MockFunction<void()>> ping_ack_received;
  EXPECT_CALL(ping_ack_received, Call());

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  // Redundant ack.
  step->ThenPerformRead({helper_.SerializedPingFrame(/*ack=*/true,
                                                     /*opaque=*/1234)});

  step->ThenExpectWrite([&, step](SliceBuffer& buffer) {
    uint64_t opaque_id =
        VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
    // Now that we know the opaque ID, we expect the Client (Mock) to send back:
    // 1. Ping Ack with the same opaque ID.
    step->InsertReadAtHead({helper_.SerializedPingFrame(/*ack=*/true,
                                                        /*opaque=*/opaque_id)});
  });

  server_transport()->TestOnlySpawnPromise("PingRequest", [this,
                                                           &ping_ack_received] {
    return Map(
        TrySeq([&] { return server_transport()->TestOnlyTriggerWriteCycle(); },
               [this] { return server_transport()->TestOnlySendPing([] {}); }),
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

TEST_F(Http2ServerTransportTest, TestHttp2ServerTransportPingTimeout) {
  // Test to validate that the transport is closed when ping times out.
  // This test asserts the following:
  // 1. The ping request promise is never resolved as there is no ping ack.
  // 2. Transport is closed when ping times out.

  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs().Set("grpc.http2.ping_timeout_ms", 1000));
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Server sends a ping request.
  // 3. Ping timeout occurs and server transport is closed.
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

  server_transport()->TestOnlySpawnPromise("PingRequest", [&] {
    return Map(
        TrySeq([&] { return server_transport()->TestOnlyTriggerWriteCycle(); },
               [&] { return server_transport()->TestOnlySendPing([] {}); }),
        [](auto) { Crash("Unreachable"); });
  });

  step->Wait();
}

TEST_F(Http2ServerTransportTest, TestHttp2ServerTransportPingAbusePolicy) {
  ExecCtx ctx;

  // Step 1: Initialize the transport with max_ping_strikes set to 1.
  InitTransport(GetChannelArgs()
                    .Set(GRPC_ARG_HTTP2_MAX_PING_STRIKES, 1)
                    .Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Send 3 ping requests and expect GOAWAY in response.
  // - Ping 1 (opaque 100): 0 strikes (sets last ping receive time).
  // - Ping 2 (opaque 101): Strike 1 (<= max_ping_strikes).
  // - Ping 3 (opaque 102): Strike 2 (> max_ping_strikes), triggering GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step1 = endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/100),
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/101),
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/102),
  });
  step1->ThenExpectWrite({
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/100),
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/101),
  });
  step1->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/"too_many_pings", /*last_stream_id=*/0,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step1->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportPingAbusePolicyWithActiveStream) {
  ExecCtx ctx;
  StrictMock<MockFunction<void()>> on_stream_closed;
  EXPECT_CALL(on_stream_closed, Call());

  // Step 1: Initialize the transport with max_ping_strikes set to 1.
  InitTransport(
      GetChannelArgs()
          .Set(GRPC_ARG_HTTP2_MAX_PING_STRIKES, 1)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  AddStream([&on_stream_closed](CallHandler call_handler) {
    return [call_handler, &on_stream_closed]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle) mutable {
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            return Map(call_handler.PullMessage(),
                       [](ClientToServerNextMessage next_msg)
                           -> absl::StatusOr<MessageHandle> {
                         if (!next_msg.ok() || !next_msg.has_value()) {
                           return absl::InternalError("Failed to pull message");
                         }
                         return next_msg.TakeValue();
                       });
          },
          [call_handler](MessageHandle) mutable {
            MessageHandle msg = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString(kString1)), 0);
            return call_handler.PushMessage(std::move(msg));
          },
          [call_handler]() mutable {
            return Map(call_handler.PullMessage(),
                       [](ClientToServerNextMessage next_msg)
                           -> absl::StatusOr<MessageHandle> {
                         if (!next_msg.ok() || !next_msg.has_value()) {
                           return absl::InternalError("Failed to pull message");
                         }
                         return next_msg.TakeValue();
                       });
          },
          [call_handler](MessageHandle) mutable {
            MessageHandle msg = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString(kString1)), 0);
            return call_handler.PushMessage(std::move(msg));
          },
          [call_handler, &on_stream_closed]() mutable {
            return Map(call_handler.WasCancelled(),
                       [&on_stream_closed](bool cancelled) {
                         EXPECT_TRUE(cancelled);
                         on_stream_closed.Call();
                         return absl::OkStatus();
                       });
          });
    };
  });

  // Step 2: Client sends a HEADER frame (stream 1), a DATA frame (stream 1),
  // and 2 PING frames (opaque 100 and 101). Because the server sends initial
  // metadata and a DATA frame in response, ping strikes are reset to 0, so both
  // pings are ACKed without GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step1 = endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/100),
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/101),
  });
  step1->ThenExpectWrite({
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/100),
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/101),
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/0, /*increment=*/21),
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/1, /*increment=*/22),
  });
  step1->ThenExpectWrite({
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/0, /*increment=*/1),
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
  });
  step1->Wait();

  // Step 3: Client sends a second DATA frame (stream 1) and 2 more PING frames
  // (opaque 102 and 103). Again, the server sends a DATA frame in response,
  // resetting ping strikes to 0, so both pings are ACKed without GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/102),
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/103),
  });
  step2->ThenExpectWrite({
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/102),
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/103),
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/0, /*increment=*/20),
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/1, /*increment=*/21),
  });
  step2->ThenExpectWrite({
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/0, /*increment=*/1),
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
  });
  step2->Wait();

  // Step 4: Client sends 3 PING frames (opaque 104, 105, 106) without any DATA
  // frame sent since Ping 103.
  // - Ping 104: 0 strikes (first ping after data reset).
  // - Ping 105: Strike 1 (<= max_ping_strikes) -> ACKed.
  // - Ping 106: Strike 2 (> max_ping_strikes), triggering GOAWAY
  // ("too_many_pings", last_stream_id = 1), cancelling stream 1 and invoking
  // on_stream_closed.Call().
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/104),
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/105),
      helper_.SerializedPingFrame(/*ack=*/false, /*opaque=*/106),
  });
  step3->ThenExpectWrite({
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/104),
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/105),
  });
  step3->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/"too_many_pings", /*last_stream_id=*/1,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step3->Wait();
  // Tick to allow the server transport to process stream cancellation and
  // invoke on_stream_closed.
  event_engine()->Tick();
}

TEST_F(Http2ServerTransportTest, TestServerInitiatedGoAway) {
  ExecCtx ctx;
  // 1. Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Expect a GOAWAY frame to be written and socket closed.
  auto step = endpoint()->NewStep();
  step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/"Server is stopping to serve requests.",
          /*last_stream_id=*/0,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kRefusedStream)),
  });

  // 3. Trigger server-initiated GOAWAY by calling PerformOp.
  grpc_transport_op* op = grpc_make_transport_op(nullptr);
  op->disconnect_with_error =
      absl::UnavailableError("Server is stopping to serve requests.");
  server_transport()->PerformOp(op);

  // 4. Wait for the GOAWAY frame to be written.
  step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestCloseBeforeClientPrefaceClosesImmediately) {
  // Test to validate that closing the transport before receiving the client
  // preface completes immediately without sending GOAWAY or waiting for
  // kGoawaySendTimeoutSeconds.
  ExecCtx ctx;
  std::shared_ptr<std::optional<absl::Status>> on_receive_settings_status =
      std::make_shared<std::optional<absl::Status>>();

  // 1. Initialize and start the transport without sending the client preface.
  InitTransport(GetChannelArgs(),
                [on_receive_settings_status](absl::StatusOr<uint32_t> status) {
                  *on_receive_settings_status = status.status();
                });
  // Empty step parks the preface read and fails on any write.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  server_transport()->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  event_engine()->TickUntilIdle();
  ASSERT_FALSE(on_receive_settings_status->has_value());

  // 2. Disconnect the transport.
  grpc_transport_op* op = grpc_make_transport_op(/*on_complete=*/nullptr);
  op->disconnect_with_error = absl::UnavailableError(
      "Did not receive HTTP/2 settings before handshake timeout");
  server_transport()->PerformOp(op);

  // 3. Verify the close completes without waiting kGoawaySendTimeoutSeconds.
  const grpc_event_engine::experimental::FuzzingEventEngine::Time
      close_start_time = event_engine()->Now();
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

TEST_F(Http2ServerTransportTest, TestKeepAliveTimeout) {
  // Test to validate that the transport is closed when keepalive ping times
  // out. This test asserts the following:
  // 1. Keepalive ping is sent after keepalive_time.
  // 2. Transport is closed when keepalive ping times out.
  // 3. GOAWAY frame with kRefusedStream and GRPC_CHTTP2_KEEPALIVE_TIMEOUT_STR
  // is written.
  ExecCtx ctx;

  // 1. Initialize transport with short keepalive time and timeout, and permit
  // keepalive without calls.
  InitTransport(GetChannelArgs()
                    .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 10)
                    .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 10)
                    .Set(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, true));
  SpawnTransportLoopsAndExchangeSettings();

  // 2. Expect the server to send a Keepalive Ping.
  auto step1 = endpoint()->NewStep();
  step1->ThenExpectWrite([&](SliceBuffer& buffer) {
    GRPC_UNUSED uint64_t opaque_id =
        VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
  });
  step1->Wait();

  // 3. Expect the server to write a GOAWAY frame with kRefusedStream and
  // Keepalive Timeout message, and close the socket.
  auto step2 = endpoint()->NewStep();
  step2->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/GRPC_CHTTP2_KEEPALIVE_TIMEOUT_STR,
          /*last_stream_id=*/0,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kRefusedStream)),
  });

  step2->Wait();
}

TEST_F(Http2ServerTransportTest, TestServerGracefulGoAway) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 1: Client initiates stream 1.
  auto step1 = endpoint()->NewStep();
  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle metadata) mutable {
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            return Map(call_handler.WasCancelled(),
                       [](bool) { return absl::OkStatus(); });
          });
    };
  });

  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });

  step1->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();

  // Step 2: Trigger graceful GOAWAY.
  uint64_t ping_opaque_id = 0;
  auto step2 = endpoint()->NewStep();
  step2->ThenExpectWrite(
      [&, expected_goaway = helper_.SerializedGoawayFrame(
              /*debug_data=*/kGoawayDebugData,
              /*last_stream_id=*/RFC9113::kMaxStreamId31Bit,
              /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))](
          SliceBuffer& buffer) mutable {
        Slice joined = buffer.JoinIntoSlice();
        size_t goaway_len = expected_goaway.length();
        EXPECT_GE(joined.length(), goaway_len + 17);
        EXPECT_EQ(absl::string_view(
                      reinterpret_cast<const char*>(joined.data()), goaway_len),
                  expected_goaway.as_string_view());

        Slice ping_slice =
            Slice::FromCopiedBuffer(joined.as_string_view().substr(goaway_len));
        SliceBuffer ping_buffer;
        ping_buffer.Append(std::move(ping_slice));
        ping_opaque_id =
            VerifyPingFrameAndReturnOpaqueId(ping_buffer, /*is_ack=*/false);
      });

  grpc_transport_op* op = grpc_make_transport_op(nullptr);
  op->goaway_error = absl::UnavailableError(kGoawayDebugData);
  server_transport()->PerformOp(op);

  step2->Wait();
  event_engine()->Tick();

  // Step 3: Accept a new stream (stream 3) while RTT ping is pending.
  auto step3 = endpoint()->NewStep();
  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle metadata) mutable {
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            return Map(call_handler.WasCancelled(),
                       [](bool) { return absl::OkStatus(); });
          });
    };
  });

  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });

  step3->ThenExpectWrite({
      helper_.SerializedHeaderFrame("\xbe",
                                    /*stream_id=*/3, /*end_headers=*/true,
                                    /*end_stream=*/false),
  });
  step3->Wait();

  // Step 4: Respond with PING ACK. Verify it writes final GOAWAY
  // (last_stream_id = 3).
  auto step4 = endpoint()->NewStep();
  step4->ThenPerformRead({
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/ping_opaque_id),
  });

  step4->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/"Server is stopping to serve requests.",
          /*last_stream_id=*/3,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });
  step4->Wait();

  // Step 5: Verify another stream (stream 5) is rejected (ignored) and is NOT
  // added to the transport stream list.
  auto step5 = endpoint()->NewStep();
  step5->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/5,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });
  step5->Wait();
  event_engine()->Tick();

  // Step 6: Close stream 1. Verify active stream count is 1.
  auto step6 = endpoint()->NewStep();
  step6->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kCancel)),
  });
  step6->Wait();
  event_engine()->Tick();

  // Step 7: Close stream 3. Verify connection closes when both are closed.
  std::shared_ptr<EventSequenceEndpoint::Step> step7 = endpoint()->NewStep();
  step7->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kCancel)),
  });
  step7->Wait();
  event_engine()->Tick();
}

TEST_F(Http2ServerTransportTest, PingOnRstStreamTest) {
  InitTransport(GetChannelArgs()
                    .Set("grpc.http2.ping_on_rst_stream_percent", 100)
                    // Disable all sources of pings except for RST streams.
                    .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX)
                    .Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();
  StrictMock<MockFunction<void(bool)>> on_done;
  EXPECT_CALL(on_done, Call(true));

  auto factory_factory = [&on_done](CallHandler call_handler) {
    return [call_handler, &on_done]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler, &on_done](ClientMetadataHandle metadata) mutable {
            return Map(call_handler.WasCancelled(),
                       [&on_done](bool cancelled) -> absl::Status {
                         on_done.Call(cancelled);
                         return absl::OkStatus();
                       });
          });
    };
  };
  AddStream(std::move(factory_factory));

  auto step = endpoint()->NewStep();
  // Client sends a header frame to start stream 1.
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });
  // Client sends RST_STREAM.
  step->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kCancel)),
  });
  // Server should send a PING frame due to the RST_STREAM.
  // We capture the outgoing PING, read its opaque_id, and provide an ACK.
  step->ThenExpectWrite([&, step](SliceBuffer& buffer) {
    uint64_t opaque_id =
        VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
    step->InsertReadAtHead({helper_.SerializedPingFrame(/*ack=*/true,
                                                        /*opaque=*/opaque_id)});
  });

  step->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step2 = endpoint()->NewStep();
  AddTransportCloseExpectations(step2.get(), /*last_stream_id=*/1);
  step2->Wait();
}

TEST_F(Http2ServerTransportTest, TestIfBdpPingIsSentWhenDataIsReceived) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs()
                    .Set(GRPC_ARG_HTTP2_BDP_PROBE, true)
                    // Disable all sources of pings except for BDP.
                    .Set("grpc.http2.ping_on_rst_stream_percent", 0)
                    .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX));
  SpawnTransportLoopsAndExchangeSettings();

  // The call handler does not write anything back to the client. It just keeps
  // the stream open till the transport is closed.
  auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](bool cancelled) {
                                   EXPECT_TRUE(cancelled);
                                   return absl::OkStatus();
                                 });
                    });
    };
  };
  AddStream(std::move(factory_factory));

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  // Client opens stream 1. No frames are expected to be written by the server.
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  // Client sends a DATA frame. This is the only trigger needed for a BDP ping.
  step->ThenPerformRead({
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
  });

  step->ThenExpectWrite([](SliceBuffer& buffer) {
    // The BDP PING is coalesced with the window updates for the DATA frame
    // that triggered it. The increments are flow control accounting details,
    // so they are deliberately not asserted here.
    EXPECT_THAT(ParseFrames(buffer),
                ::testing::ElementsAre(IsPingFrame(/*ack=*/false),
                                       IsWindowUpdateFrame(/*stream_id=*/0),
                                       IsWindowUpdateFrame(/*stream_id=*/1)));
  });
  step->Wait();

  // Teardown the transport. The call handler never finishes the stream, so
  // stream 1 is still open. The transport resets it in the same write batch
  // as the GOAWAY. AddTransportCloseExpectations is not used here because it
  // only expects the GOAWAY.
  std::shared_ptr<EventSequenceEndpoint::Step> step_close =
      endpoint()->NewStep();
  step_close->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  step_close->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/1,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  step_close->Wait();
}

TEST_F(Http2ServerTransportTest, TestBdpPingIsSentWithStreamWithoutAck) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs()
                    .Set(GRPC_ARG_HTTP2_BDP_PROBE, true)
                    // Disable all sources of pings except for BDP.
                    .Set("grpc.http2.ping_on_rst_stream_percent", 0)
                    .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX));
  SpawnTransportLoopsAndExchangeSettings();

  auto step1 = endpoint()->NewStep();

  auto factory_factory = [](CallHandler call_handler) {
    LOG(INFO) << "New stream created on the server";
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle metadata) mutable {
            LOG(INFO) << "Client initial metadata: " << metadata->DebugString();
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            return Map(call_handler.PullMessage(),
                       [](auto msg) { return absl::OkStatus(); });
          },
          [call_handler]() mutable {
            MessageHandle message = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString(kString1)), 0);
            return call_handler.PushMessage(std::move(message));
          },
          [call_handler]() mutable {
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(
                    ServerMetadataFromStatus(absl::CancelledError()));
            EXPECT_TRUE(push_status.ok());
          });
    };
  };
  AddStream(std::move(factory_factory));

  // Client sends a header frame.
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });

  step1->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();

  auto step2 = endpoint()->NewStep();
  // Client sends a data frame.
  step2->ThenPerformRead({
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
  });

  // The BDP write cycle is a write batch of its own. It carries only the BDP
  // PING and the window updates for the DATA frame that triggered it. The
  // application frames are not ready yet at this point.
  step2->ThenExpectWrite([&, step2](SliceBuffer& buffer) {
    const uint64_t opaque_id =
        VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
    // We do not read a PING ACK, because that will trigger CompleteBdpPing
    // which is a very time sensitive API and not suitable for this test suite.

    SliceBuffer expected;
    auto add_expected = [&](transport::testing::EventEngineSlice slice) {
      expected.Append(Slice(grpc_slice_copy(slice.c_slice())));
    };

    add_expected(helper_.SerializedPingFrame(/*ack=*/false, opaque_id));
    add_expected(helper_.SerializedWindowUpdateFrame(/*stream_id=*/0,
                                                     /*increment=*/21));
    add_expected(helper_.SerializedWindowUpdateFrame(/*stream_id=*/1,
                                                     /*increment=*/22));

    EXPECT_EQ(buffer.JoinIntoString(), expected.JoinIntoString());
    buffer.Clear();
  });

  // The application frames are flushed in the next write batch. The leading
  // transport window update is the residual announce delta. It is emitted
  // because MaybeAddTransportWindowUpdateFrame always passes
  // writing_anyway=true. See the known limitation documented there.
  step2->ThenExpectWrite({
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/0, /*increment=*/1),
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusCancelled.begin(), kGrpcStatusCancelled.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/true),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });
  step2->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  AddTransportCloseExpectations(step3.get(), /*last_stream_id=*/1);
  step3->Wait();
}

TEST_F(Http2ServerTransportTest, TestBdpProbeEnabledWithAck) {
  // This test MIGHT run into trouble because BDP code is time sensitive.
  // Disable it if it flakes on Kokoro.
  // Already tested 10k times locally, but Kokoro is very different.
  ExecCtx ctx;
  InitTransport(GetChannelArgs()
                    .Set(GRPC_ARG_HTTP2_BDP_PROBE, true)
                    // Disable all sources of pings except for BDP.
                    .Set("grpc.http2.ping_on_rst_stream_percent", 0)
                    .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX));
  SpawnTransportLoopsAndExchangeSettings();

  auto step1 = endpoint()->NewStep();

  auto factory_factory = [](CallHandler call_handler) {
    LOG(INFO) << "New stream created on the server";
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle metadata) mutable {
            LOG(INFO) << "Client initial metadata: " << metadata->DebugString();
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            return Map(call_handler.PullMessage(),
                       [](auto msg) { return absl::OkStatus(); });
          },
          [call_handler]() mutable {
            MessageHandle message = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString(kString1)), 0);
            return call_handler.PushMessage(std::move(message));
          },
          [call_handler]() mutable {
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(
                    ServerMetadataFromStatus(absl::CancelledError()));
            EXPECT_TRUE(push_status.ok());
          });
    };
  };
  AddStream(std::move(factory_factory));

  // Client sends a header frame.
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });

  step1->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();

  auto step2 = endpoint()->NewStep();
  // Client sends a data frame.
  step2->ThenPerformRead({
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
  });

  // The BDP write cycle is a write batch of its own. It carries only the BDP
  // PING and the window updates for the DATA frame that triggered it. The
  // application frames are not ready yet at this point.
  step2->ThenExpectWrite([&, step2](SliceBuffer& buffer) {
    const uint64_t opaque_id =
        VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
    step2->InsertReadAtHead(
        {helper_.SerializedPingFrame(/*ack=*/true,
                                     /*opaque=*/opaque_id)});

    SliceBuffer expected;
    auto add_expected = [&](transport::testing::EventEngineSlice slice) {
      expected.Append(Slice(grpc_slice_copy(slice.c_slice())));
    };

    add_expected(helper_.SerializedPingFrame(/*ack=*/false, opaque_id));
    add_expected(helper_.SerializedWindowUpdateFrame(/*stream_id=*/0,
                                                     /*increment=*/21));
    add_expected(helper_.SerializedWindowUpdateFrame(/*stream_id=*/1,
                                                     /*increment=*/22));

    EXPECT_EQ(buffer.JoinIntoString(), expected.JoinIntoString());
    buffer.Clear();
  });
  step2->Wait();

  // The PING ACK completes the BDP round. The BDP estimate grows, so the
  // transport re-advertises its window. The application frames are flushed in
  // this same batch.
  std::shared_ptr<EventSequenceEndpoint::Step> step3 = endpoint()->NewStep();
  step3->ThenExpectWrite({
      helper_.SerializedSettingsFrame(
          {{Http2Settings::kInitialWindowSizeWireId, 4194304},
           {Http2Settings::kMaxFrameSizeWireId, 4194304}}),
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/0,
                                          /*increment=*/4128770),
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1, /*end_stream=*/false),
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusCancelled.begin(), kGrpcStatusCancelled.end()),
          /*stream_id=*/1, /*end_headers=*/true, /*end_stream=*/true),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });
  step3->Wait();

  // Teardown the transport.
  std::shared_ptr<EventSequenceEndpoint::Step> step4 = endpoint()->NewStep();
  AddTransportCloseExpectations(step4.get(), /*last_stream_id=*/1);
  step4->Wait();
}

TEST_F(Http2ServerTransportTest, TestNextAllowedPingIntervalKeepaliveEnabled) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs().Set(GRPC_ARG_KEEPALIVE_TIME_MS, 1000));
  SpawnTransportLoopsAndExchangeSettings();
  EXPECT_EQ(server_transport()->TestOnlyNextAllowedPingInterval(),
            Duration::Milliseconds(500));

  auto step = endpoint()->NewStep();
  AddTransportCloseExpectations(step.get());
  step->Wait();
}

TEST_F(Http2ServerTransportTest, TestNextAllowedPingIntervalKeepaliveDisabled) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs().Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX));
  SpawnTransportLoopsAndExchangeSettings();
  EXPECT_EQ(server_transport()->TestOnlyNextAllowedPingInterval(),
            Duration::Seconds(20));

  auto step = endpoint()->NewStep();
  AddTransportCloseExpectations(step.get());
  step->Wait();
}

TEST_F(Http2ServerTransportTest, TestNextAllowedPingIntervalGracefulGoaway) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs().Set(GRPC_ARG_KEEPALIVE_TIME_MS, 1000));
  SpawnTransportLoopsAndExchangeSettings();

  EXPECT_EQ(server_transport()->TestOnlyNextAllowedPingInterval(),
            Duration::Milliseconds(500));

  uint64_t ping_opaque_id = 0;
  auto step = endpoint()->NewStep();
  step->ThenExpectWrite(
      [&, expected_goaway = helper_.SerializedGoawayFrame(
              /*debug_data=*/kGoawayDebugData,
              /*last_stream_id=*/0x7fffffff,
              /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))](
          SliceBuffer& buffer) mutable {
        Slice joined = buffer.JoinIntoSlice();
        size_t goaway_len = expected_goaway.length();
        EXPECT_GE(joined.length(), goaway_len + 17);
        EXPECT_EQ(absl::string_view(
                      reinterpret_cast<const char*>(joined.data()), goaway_len),
                  expected_goaway.as_string_view());

        Slice ping_slice =
            Slice::FromCopiedBuffer(joined.as_string_view().substr(goaway_len));
        SliceBuffer ping_buffer;
        ping_buffer.Append(std::move(ping_slice));
        ping_opaque_id =
            VerifyPingFrameAndReturnOpaqueId(ping_buffer, /*is_ack=*/false);
      });

  grpc_transport_op* op = grpc_make_transport_op(nullptr);
  op->goaway_error = absl::UnavailableError(kGoawayDebugData);
  server_transport()->PerformOp(op);

  step->Wait();

  EXPECT_EQ(server_transport()->TestOnlyNextAllowedPingInterval(),
            Duration::Zero());

  auto step2 = endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/ping_opaque_id),
  });
  step2->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kGoawayDebugData,
          /*last_stream_id=*/0,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });
  step2->Wait();
}

class MockStateWatcher : public Transport::StateWatcher {
 public:
  MOCK_METHOD(void, OnDisconnect,
              (absl::Status status,
               Transport::StateWatcher::DisconnectInfo disconnect_info),
              (override));
  void OnPeerMaxConcurrentStreamsUpdate(
      uint32_t /*max_concurrent_streams*/,
      std::unique_ptr<MaxConcurrentStreamsUpdateDoneHandle> /*on_done*/)
      override {}
  grpc_pollset_set* interested_parties() const override { return nullptr; }
};

TEST_F(Http2ServerTransportTest, ReadGoaway) {
  // Test to verify receiving a GOAWAY frame on Http2ServerTransport completes
  // successfully without closing the transport prematurely.
  ExecCtx ctx;

  // Step 1: Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Client sends a GOAWAY frame to the server indicating connection
  // teardown / client stopping.
  std::shared_ptr<EventSequenceEndpoint::Step> read_goaway_step =
      endpoint()->NewStep();
  read_goaway_step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "Client stopping", /*last_stream_id=*/0u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
  });
  read_goaway_step->Wait();

  // Step 3: Advance the event engine clock so the transport read loop processes
  // the incoming GOAWAY frame.
  event_engine()->Tick();

  // Step 4: Verify that the transport is not prematurely closed upon GOAWAY
  // receipt and closes cleanly.
  std::shared_ptr<EventSequenceEndpoint::Step> close_transport_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(close_transport_step.get(),
                                /*last_stream_id=*/0u);
  close_transport_step->Wait();
}

TEST_F(Http2ServerTransportTest, ReadGoawayWithActiveStream) {
  // Purpose: Verifies that receiving a GOAWAY frame when an active stream
  // exists allows the active stream to continue processing normally without
  // being aborted.
  ExecCtx ctx;

  // Step 1: Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();

  // Step 2: Configure a stream handler that responds to client requests with
  // initial metadata, a data frame, and trailing metadata.
  auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle metadata) mutable {
            EXPECT_EQ(
                metadata->get_pointer(HttpPathMetadata())->as_string_view(),
                "/demo.Service/Step");
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            MessageHandle message = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString(kString1)), 0);
            return call_handler.PushMessage(std::move(message));
          },
          [call_handler]() mutable {
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(
                    ServerMetadataFromStatus(absl::CancelledError()));
            EXPECT_TRUE(push_status.ok());
          });
    };
  };
  AddStream(std::move(factory_factory));

  // Step 3: Client sends a HEADERS frame to start stream 1, followed by a
  // GOAWAY frame.
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
      helper_.SerializedGoawayFrame(
          "Client stopping", /*last_stream_id=*/1u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
  });

  // Step 4: Expect the server to send response headers, data, trailing
  // metadata, and RST_STREAM for stream 1, proving the active stream was
  // not aborted by the GOAWAY frame.
  step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(
           std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
           /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
       helper_.SerializedDataFrame(
           std::string(kString1.begin(), kString1.end()),
           /*stream_id=*/1u, /*end_stream=*/false),
       helper_.SerializedHeaderFrame(std::string(kGrpcStatusCancelled.begin(),
                                                 kGrpcStatusCancelled.end()),
                                     /*stream_id=*/1u, /*end_headers=*/true,
                                     /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1u,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});

  step->Wait();

  // Step 5: Verify that the transport closes cleanly with last_stream_id equal
  // to 1.
  std::shared_ptr<EventSequenceEndpoint::Step> close_transport_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(close_transport_step.get(),
                                /*last_stream_id=*/1u);
  close_transport_step->Wait();
}

TEST_F(Http2ServerTransportTest, ReadGoawayNotifiesStateWatcher) {
  // Purpose: Verifies that a registered StateWatcher::OnDisconnect is invoked
  // with disconnect_info.reason == Transport::StateWatcher::kGoaway and the
  // correct HTTP/2 error code when a GOAWAY frame is received.
  ExecCtx ctx;

  // Step 1: Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Register a MockStateWatcher to observe transport disconnections.
  RefCountedPtr<MockStateWatcher> watcher =
      MakeRefCounted<StrictMock<MockStateWatcher>>();
  EXPECT_CALL(*watcher, OnDisconnect(::testing::_, ::testing::_))
      .WillOnce([](absl::Status status,
                   Transport::StateWatcher::DisconnectInfo disconnect_info) {
        EXPECT_EQ(status.code(), absl::StatusCode::kInternal);
        EXPECT_EQ(status.message(), "Client error");
        EXPECT_EQ(disconnect_info.reason, Transport::StateWatcher::kGoaway);
        EXPECT_TRUE(disconnect_info.http2_error_code.has_value());
        EXPECT_EQ(disconnect_info.http2_error_code.value(),
                  Http2ErrorCode::kInternalError);
      });
  server_transport()->StartWatch(watcher);

  // Step 3: Client sends a GOAWAY frame to the server indicating an error.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "Client error", /*last_stream_id=*/0u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kInternalError)),
  });
  step->Wait();

  // Step 4: Advance the event engine so the transport processes the GOAWAY
  // frame and notifies the state watcher.
  event_engine()->Tick();

  // Step 5: Verify that the transport closes cleanly.
  std::shared_ptr<EventSequenceEndpoint::Step> close_transport_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(close_transport_step.get(),
                                /*last_stream_id=*/0u);
  close_transport_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       ReadGoawayRejectsNewStreamAndClosesConnection) {
  // Purpose: Verifies that if a client sends a new HEADERS frame after
  // sending a GOAWAY frame, the server rejects it with
  // Http2ErrorCode::kProtocolError and immediately closes the connection.
  ExecCtx ctx;

  // Step 1: Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Client sends a GOAWAY frame followed by a HEADERS frame to start
  // a new stream (stream 1).
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenPerformRead({
      helper_.SerializedGoawayFrame(
          "Client stopping", /*last_stream_id=*/0u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)),
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });

  // Step 3: Server should respond with a GOAWAY frame indicating protocol
  // error because a client must not initiate new streams after sending GOAWAY,
  // and close the connection immediately.
  step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          std::string(RFC9113::kReceivedStreamAfterGoaway),
          /*last_stream_id=*/1u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kProtocolError)),
  });

  step->Wait();
  event_engine()->Tick();
}

// Verifies that when server application sends trailing metadata annotated with
// GrpcTarPit, the transport intercepts the trailers via TarpitManager and
// delays sending the response until tarpit duration expires, at which point
// trailing metadata headers and RST_STREAM frames are emitted to the peer.
TEST_F(Http2ServerTransportTest, ServerTrailingMetadataTarpitTest) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs());

  // Step 2: Set up call handler callback to pull client initial metadata and
  // push server trailing metadata annotated with GrpcTarPit.
  auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle /*metadata*/) mutable {
            Arena::PoolPtr<ServerMetadata> trailers =
                Arena::MakePooledForOverwrite<ServerMetadata>();
            trailers->Set(GrpcStatusMetadata(), GRPC_STATUS_CANCELLED);
            trailers->Set(GrpcTarPit(), Empty());
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(std::move(trailers));
            EXPECT_TRUE(push_status.ok());
          });
    };
  };
  AddStream(std::move(factory_factory));

  // Step 3: Start transport loops and exchange SETTINGS frames.
  SpawnTransportLoopsAndExchangeSettings();

  // Step 4: Simulate client sending initial HEADERS frame and expect server
  // write of trailing metadata HEADERS frame followed by RST_STREAM(NO_ERROR).
  const std::shared_ptr<EventSequenceEndpoint::Step> request_step =
      endpoint()->NewStep();
  request_step->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });

  request_step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(
           std::string(kGrpcStatusCancelledOnly.begin(),
                       kGrpcStatusCancelledOnly.end()),
           /*stream_id=*/1, /*end_headers=*/true,
           /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});

  request_step->Wait();

  // Step 5: Gracefully teardown the transport connection.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1);
  teardown_step->Wait();
}

// Verifies that OK server trailing metadata annotated with GrpcTarPit is still
// tarpitted: the original OK trailers are sent only after the tarpit duration.
TEST_F(Http2ServerTransportTest, OkServerTrailingMetadataIsTarpitted) {
  ExecCtx ctx;

  // Step 1: Use a long tarpit duration. A tarpitted response would only be
  // written after the simulated clock passes it. Disable keepalive, so that
  // advancing the clock that far does not also send keepalive PINGs.
  InitTransport(
      GetChannelArgs()
          .Set(GRPC_ARG_HTTP_ALLOW_TARPIT, true)
          .Set(GRPC_ARG_HTTP_TARPIT_MIN_DURATION_MS, kLongTarpitDurationMs)
          .Set(GRPC_ARG_HTTP_TARPIT_MAX_DURATION_MS, kLongTarpitDurationMs)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max()));

  // Step 2: The server application pushes OK trailing metadata annotated with
  // GrpcTarPit.
  auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle /*metadata*/) mutable {
            Arena::PoolPtr<ServerMetadata> trailers =
                Arena::MakePooledForOverwrite<ServerMetadata>();
            trailers->Set(GrpcStatusMetadata(), GRPC_STATUS_OK);
            trailers->Set(GrpcTarPit(), Empty());
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(std::move(trailers));
            EXPECT_TRUE(push_status.ok());
          });
    };
  };
  AddStream(std::move(factory_factory));
  SpawnTransportLoopsAndExchangeSettings();

  // Step 3: The trailing metadata HEADERS frame, still carrying grpc-status 0,
  // and RST_STREAM(NO_ERROR) are written only once the simulated clock reaches
  // the tarpit duration.
  const grpc_event_engine::experimental::FuzzingEventEngine::Time start_time =
      event_engine()->Now();
  const std::shared_ptr<EventSequenceEndpoint::Step> request_step =
      endpoint()->NewStep();
  request_step->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  request_step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(
           std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
           /*stream_id=*/1, /*end_headers=*/true,
           /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});
  request_step->Wait();
  const int64_t elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          event_engine()->Now() - start_time)
          .count();
  EXPECT_GE(elapsed_ms, kLongTarpitDurationMs);

  // Step 4: Gracefully teardown the transport connection.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1);
  teardown_step->Wait();
}

// RST_STREAM received from the client must close the stream immediately, so
// that the stream no longer counts towards MAX_CONCURRENT_STREAMS.
TEST_F(Http2ServerTransportTest,
       ClientRstStreamWithTarpitEnabledFreesConcurrentStreamCount) {
  ExecCtx ctx;

  // Step 1: Initialize the transport with MAX_CONCURRENT_STREAMS = 1 and
  // exchange settings, so that the server allows only one open stream.
  InitTransport(GetChannelArgs()
                    .Set(GRPC_ARG_HTTP_ALLOW_TARPIT, true)
                    .Set(GRPC_ARG_MAX_CONCURRENT_STREAMS, 1)
                    // Disable ping on RST_STREAM to avoid unexpected writes.
                    .Set("grpc.http2.ping_on_rst_stream_percent", 0));
  const std::vector<Http2SettingsFrame::Setting> server_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
      {Http2Settings::kInitialWindowSizeWireId, 65535u},
      {Http2Settings::kMaxHeaderListSizeWireId, DEFAULT_MAX_HEADER_LIST_SIZE},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
  };
  SpawnTransportLoopsAndExchangeSettings(server_settings);

  const auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](const ClientMetadataHandle metadata) mutable {
            const Slice* const path = metadata->get_pointer(HttpPathMetadata());
            if (path != nullptr &&
                path->as_string_view() == "/demo.Service/Step3") {
              call_handler.SpawnPushServerInitialMetadata(
                  ServerMetadataFromStatus(absl::OkStatus()));
            }
            return Map(call_handler.WasCancelled(),
                       [](const bool /*cancelled*/) -> absl::Status {
                         return absl::OkStatus();
                       });
          });
    };
  };
  AddStream(factory_factory);

  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kCancel)),
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep3.begin(),
                                                kPathDemoServiceStep3.end()),
                                    /*stream_id=*/3u, /*end_headers=*/true,
                                    /*end_stream=*/false),
  });

  step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step->Wait();

  // Teardown the transport.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

// RST_STREAM received from the client for a stream that is actively tarpitted
// must close the stream immediately, so that the stream no longer counts
// towards MAX_CONCURRENT_STREAMS. The pending tarpit entry must not write
// anything for the closed stream.
TEST_F(Http2ServerTransportTest,
       ClientRstStreamOnTarpittedStreamFreesConcurrentStreamCount) {
  ExecCtx ctx;

  // Step 1: Initialize the transport with MAX_CONCURRENT_STREAMS = 1 and a
  // long tarpit duration, so that the tarpit timer only expires once Step 4
  // advances the simulated clock past it. Disable keepalive, so that advancing
  // the clock does not also send keepalive PINGs.
  InitTransport(
      GetChannelArgs()
          .Set(GRPC_ARG_HTTP_ALLOW_TARPIT, true)
          .Set(GRPC_ARG_HTTP_TARPIT_MIN_DURATION_MS, kLongTarpitDurationMs)
          .Set(GRPC_ARG_HTTP_TARPIT_MAX_DURATION_MS, kLongTarpitDurationMs)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .Set(GRPC_ARG_MAX_CONCURRENT_STREAMS, 1));
  const std::vector<Http2SettingsFrame::Setting> server_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
      {Http2Settings::kInitialWindowSizeWireId, 65535u},
      {Http2Settings::kMaxHeaderListSizeWireId, DEFAULT_MAX_HEADER_LIST_SIZE},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
  };
  SpawnTransportLoopsAndExchangeSettings(server_settings);

  // Stream 1 (/demo.Service/Step) pushes tarpitted trailing metadata, which
  // tarpits the stream. Stream 3 (/demo.Service/Step3) pushes server initial
  // metadata and waits for cancellation.
  const auto factory_factory = [](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](const ClientMetadataHandle metadata) mutable {
            const Slice* const path = metadata->get_pointer(HttpPathMetadata());
            if (path != nullptr &&
                path->as_string_view() == "/demo.Service/Step3") {
              call_handler.SpawnPushServerInitialMetadata(
                  ServerMetadataFromStatus(absl::OkStatus()));
            } else {
              Arena::PoolPtr<ServerMetadata> trailers =
                  Arena::MakePooledForOverwrite<ServerMetadata>();
              trailers->Set(GrpcStatusMetadata(), GRPC_STATUS_CANCELLED);
              trailers->Set(GrpcTarPit(), Empty());
              call_handler.SpawnPushServerTrailingMetadata(std::move(trailers));
            }
            return Map(call_handler.WasCancelled(),
                       [](const bool /*cancelled*/) -> absl::Status {
                         return absl::OkStatus();
                       });
          });
    };
  };
  AddStream(factory_factory);

  // Step 2: Client opens stream 1. The server application tarpits it. Nothing
  // is written because the tarpit timer does not expire.
  const std::shared_ptr<EventSequenceEndpoint::Step> open_step =
      endpoint()->NewStep();
  open_step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  open_step->Wait();
  // Let the tarpit drain loop mark stream 1 as tarpitted.
  event_engine()->Tick();

  // Step 3: Client resets stream 1 and opens stream 3 in a single read. Stream
  // 1 must be closed immediately, so stream 3 must be accepted (server initial
  // metadata written) instead of refused with RST_STREAM(REFUSED_STREAM).
  const std::shared_ptr<EventSequenceEndpoint::Step> reset_step =
      endpoint()->NewStep();
  reset_step->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kCancel)),
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep3.begin(),
                                                kPathDemoServiceStep3.end()),
                                    /*stream_id=*/3u, /*end_headers=*/true,
                                    /*end_stream=*/false),
  });
  reset_step->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  reset_step->Wait();

  // Step 4: Advance the simulated clock past the tarpit duration, so that the
  // pending tarpit entry for the closed stream 1 expires. Nothing may be
  // written for it: any write here fails the test as unexpected.
  event_engine()->TickForDuration(
      std::chrono::milliseconds(kLongTarpitDurationMs) +
      std::chrono::seconds(1));

  // Step 5: Teardown the transport. Only stream 3 is reset. No frames are
  // written for stream 1, as it was already closed by the client.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest, TestServerStreamFlowControlWindowUpdate) {
  // Verifies that the server sends stream flow control tokens for a stream when
  // receiving DATA frames, even when keepalives, pings, and server application
  // writes are disabled or absent. With initial window size configured to 8192,
  // sending 8192 bytes fully depletes the stream flow control window to 0
  // tokens while keeping the transport flow control window above 50%, isolating
  // the stream window update mechanism.
  ExecCtx ctx;

  // Step 1: Initialize the transport with keepalives disabled and a reduced
  // initial window size of 8192 bytes.
  InitTransport(
      GetChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .Set(GRPC_ARG_HTTP2_BDP_PROBE, false)
          .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, 8192));

  // Step 2: Exchange settings, expecting the server to advertise
  // INITIAL_WINDOW_SIZE = 8192 in its SETTINGS frame.
  std::shared_ptr<EventSequenceEndpoint::Step> settings_step =
      endpoint()->NewStep();
  server_transport()->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  settings_step->ThenPerformRead({
      EventEngineSlice(
          grpc_slice_from_copied_string(GRPC_CHTTP2_CLIENT_CONNECT_STRING)),
      helper_.SerializedDefaultClientSettingsFrame(),
  });
  settings_step->ThenExpectWrite({
      helper_.SerializedSettingsFrame({
          {Http2Settings::kInitialWindowSizeWireId, 8192u},
          {Http2Settings::kMaxHeaderListSizeWireId,
           DEFAULT_MAX_HEADER_LIST_SIZE},
          {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
      }),
      helper_.SerializedSettingsFrameAck(),
  });
  settings_step->ThenPerformRead({
      helper_.SerializedSettingsFrameAck(),
  });
  settings_step->Wait();
  event_engine()->Tick();

  // Step 3: Register a silent server stream handler that pulls client initial
  // metadata and continuously consumes incoming messages via PullMessage()
  // without sending any server initial metadata, messages, or trailing
  // metadata.
  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle /*metadata*/) mutable {
            return Loop([call_handler]() mutable {
              return Map(
                  call_handler.PullMessage(),
                  [](ClientToServerNextMessage next_msg)
                      -> LoopCtl<absl::Status> {
                    if (!next_msg.ok()) {
                      return absl::InternalError("Failed to pull message");
                    }
                    LOG(INFO) << "next_msg: "
                              << (next_msg.has_value()
                                      ? next_msg.value().DebugString()
                                      : "no value");
                    if (!next_msg.has_value()) {
                      return absl::OkStatus();
                    }
                    return Continue{};
                  });
            });
          });
    };
  });

  // Step 4: Client initiates stream 1 with a HEADER frame, followed by a DATA
  // frame with 8,187 bytes payload + 5 bytes gRPC header (8,192 bytes total) to
  // fully consume the 8,192-byte stream flow control window to 0 tokens.
  const std::string chunk_8187(8187u, 'a');
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedDataFrame(chunk_8187, /*stream_id=*/1u,
                                  /*end_stream=*/false),
  });

  // Step 5: Expect the server to send a WINDOW_UPDATE frame replenishing the
  // stream flow control window.
  step->ThenExpectWrite({
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/1u,
                                          /*increment=*/8193u),
  });

  step->Wait();

  // Step 6: Add transport close expectations.
  std::shared_ptr<EventSequenceEndpoint::Step> close_transport_step =
      endpoint()->NewStep();
  close_transport_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  close_transport_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/1u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  close_transport_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportMonotonicStreamIdValidationFails) {
  // Based on CHTTP2's init_header_skip_frame_parser in parsing.cc:693-699:
  // Verifies that the server tracks increasing incoming stream IDs
  // and updates last_incoming_stream_id accordingly. Verifies
  // that a non-monotonically increasing stream ID (e.g. 1 after 3) is ignored
  // (headers parsed & discarded to keep HPACK in sync) rather than terminating
  // the connection with PROTOCOL_ERROR, leaving active stream 3 intact.
  ExecCtx ctx;

  // Step 1: Initialize transport and complete the initial settings handshake.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();
  EXPECT_EQ(server_transport()->TestOnlyLastIncomingStreamId(), 0u);

  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](const bool /*cancelled*/) -> absl::Status {
                                   return absl::OkStatus();
                                 });
                    });
    };
  });

  // Step 2: Client initiates stream 3.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();
  event_engine()->Tick();

  // Verify that last_incoming_stream_id is updated to 3.
  EXPECT_EQ(server_transport()->TestOnlyLastIncomingStreamId(), 3u);

  // Step 3: Client sends a HEADERS frame for stream 1 (out of order, 1 <= 3).
  // Following CHTTP2, the server parses & discards the headers to keep HPACK
  // in sync, but emits NO write frames (no GOAWAY, no RST_STREAM).
  // Active stream 3 and the connection remain intact.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step2->Wait();
  event_engine()->Tick();

  // Verify that the invalid out-of-order stream 1 did not overwrite
  // last_incoming_stream_id.
  EXPECT_EQ(server_transport()->TestOnlyLastIncomingStreamId(), 3u);

  // Step 4: Teardown the transport. Verify that active stream 3 remained intact
  // and is reset by the server upon transport closure.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/3u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportMaxConcurrentStreamsExceeded) {
  // Verifies that when the number of active streams reaches
  // MAX_CONCURRENT_STREAMS, the server rejects new incoming streams by sending
  // a RST_STREAM frame.
  ExecCtx ctx;

  // Step 1: Initialize transport with MAX_CONCURRENT_STREAMS = 1.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_MAX_CONCURRENT_STREAMS, 1));

  const std::vector<Http2SettingsFrame::Setting> server_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
      {Http2Settings::kInitialWindowSizeWireId, 65535u},
      {Http2Settings::kMaxHeaderListSizeWireId, DEFAULT_MAX_HEADER_LIST_SIZE},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
  };
  SpawnTransportLoopsAndExchangeSettings(server_settings);

  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](const bool /*cancelled*/) -> absl::Status {
                                   return absl::OkStatus();
                                 });
                    });
    };
  });

  // Step 2: Client initiates Stream 1, which becomes active.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();
  event_engine()->Tick();

  // Step 3: Client attempts to initiate Stream 3 while Stream 1 is still
  // active. Since active stream count (1) >= max_concurrent_streams (1), the
  // server must reject Stream 3 with a RST_STREAM frame with error code
  // REFUSED_STREAM.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step2->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kRefusedStream)),
  });
  step2->Wait();
  event_engine()->Tick();

  // Step 4: Teardown the transport
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/3u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportHighMemoryPressureRejectsStream) {
  // Verifies that under high memory pressure, incoming streams are
  // rejected with a stream error (RST_STREAM with ENHANCE_YOUR_CALM), leaving
  // the transport connection healthy and intact.
  ExecCtx ctx;

  // Step 1: Initialize transport with a resource quota configured for high
  // memory pressure.
  const ResourceQuotaRefPtr resource_quota =
      MakeResourceQuota("test_memory_pressure");
  resource_quota->memory_quota()->SetSize(0u);
  InitTransport(GetChannelArgs().SetObject(resource_quota));
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Client sends a HEADERS frame for stream 1.
  // The server rejects the stream due to high memory pressure and responds with
  // a RST_STREAM frame with error code ENHANCE_YOUR_CALM.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step1->Wait();
  event_engine()->Tick();

  // Step 3: Teardown the transport.
  // No active streams to reset, expects GOAWAY.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1u);
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportOverloadProtectionRejectsStream) {
  // Verifies that when overload protection is enabled (default), reducing the
  // server's local MAX_CONCURRENT_STREAMS setting causes new incoming streams
  // that exceed that local limit to be rejected with RST_STREAM.
  ExecCtx ctx;

  // Step 1: Initialize transport and complete the initial settings handshake.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](const bool /*cancelled*/) -> absl::Status {
                                   return absl::OkStatus();
                                 });
                    });
    };
  });

  // Step 2: Client initiates Stream 1, which is accepted and becomes active.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();
  event_engine()->Tick();

  // Step 3: Simulate server overload by reducing the local
  // MAX_CONCURRENT_STREAMS limit to 1. The acknowledged limit remains default
  // unlimited.
  server_transport()->TestOnlySetLocalMaxConcurrentStreams(1u);

  // Step 4: Client initiates Stream 3 while Stream 1 is still active.
  // Active stream count (1) >= local max_concurrent_streams (1). Overload
  // protection triggers and rejects Stream 3 with RST_STREAM (REFUSED_STREAM).
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  const std::vector<Http2SettingsFrame::Setting> updated_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
  };
  step2->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kRefusedStream)),
      helper_.SerializedSettingsFrame(updated_settings),
  });
  step2->Wait();
  event_engine()->Tick();

  // Step 5: Teardown the transport. Active stream 1 is reset and GOAWAY is
  // sent.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/3u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportOverloadProtectionDisabledAcceptsStream) {
  // Verifies that when overload protection is explicitly disabled via channel
  // args (GRPC_ARG_MAX_CONCURRENT_STREAMS_OVERLOAD_PROTECTION = false),
  // reducing the server's local MAX_CONCURRENT_STREAMS setting does not cause
  // new incoming streams exceeding that limit to be rejected, as long as the
  // peer's acknowledged limit has not been exceeded.
  ExecCtx ctx;

  // Step 1: Initialize transport with overload protection disabled and complete
  // the initial settings handshake.
  InitTransport(
      GetChannelArgs()
          .Set(GRPC_ARG_MAX_CONCURRENT_STREAMS_OVERLOAD_PROTECTION, false)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max()));
  SpawnTransportLoopsAndExchangeSettings();

  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](const bool /*cancelled*/) -> absl::Status {
                                   return absl::OkStatus();
                                 });
                    });
    };
  });

  // Step 2: Client initiates Stream 1, which is accepted and becomes active.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();
  event_engine()->Tick();

  // Step 3: Reduce the local MAX_CONCURRENT_STREAMS limit to 1 and flush the
  // updated settings frame to the peer. The acknowledged limit remains default
  // unlimited.
  server_transport()->TestOnlySetLocalMaxConcurrentStreams(1u);
  const std::shared_ptr<EventSequenceEndpoint::Step> settings_step =
      endpoint()->NewStep();
  const std::vector<Http2SettingsFrame::Setting> updated_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
  };
  settings_step->ThenExpectWrite({
      helper_.SerializedSettingsFrame(updated_settings),
  });
  EXPECT_TRUE(server_transport()->TestOnlyTriggerWriteCycle().ok());
  settings_step->Wait();
  event_engine()->Tick();

  // Step 4: Client initiates Stream 3 while Stream 1 is still active.
  // Although active stream count (1) >= local max_concurrent_streams (1),
  // overload protection is disabled, so Stream 3 is accepted without sending a
  // RST_STREAM frame.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step2->Wait();
  event_engine()->Tick();

  // Step 5: Cleanly close active streams (Stream 1 and Stream 3).
  const std::shared_ptr<EventSequenceEndpoint::Step> step3 =
      endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kCancel)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kCancel)),
  });
  step3->Wait();
  event_engine()->Tick();

  // Step 6: Teardown the transport.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/3u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportStreamRejectedBeforeSettingsAckReceived) {
  // Verifies that when the client has not acknowledged the server's
  // initial settings, the server limits the number of incoming streams.
  // Any stream received beyond that quota before the settings ACK is received
  // is rejected with RST_STREAM (ENHANCE_YOUR_CALM), leaving existing streams
  // and the connection intact.
  ExecCtx ctx;

  // Step 1: Initialize transport with MAX_CONCURRENT_STREAMS = 1.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_MAX_CONCURRENT_STREAMS, 1));

  const std::shared_ptr<EventSequenceEndpoint::Step> handshake_step =
      endpoint()->NewStep();
  server_transport()->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  handshake_step->ThenPerformRead({
      EventEngineSlice(
          grpc_slice_from_copied_string(GRPC_CHTTP2_CLIENT_CONNECT_STRING)),
      helper_.SerializedDefaultClientSettingsFrame(),
  });
  const std::vector<Http2SettingsFrame::Setting> server_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
      {Http2Settings::kInitialWindowSizeWireId, 65535u},
      {Http2Settings::kMaxHeaderListSizeWireId, DEFAULT_MAX_HEADER_LIST_SIZE},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
  };
  // Server sends its settings frame and ACKs client's settings frame.
  // Note: Client intentionally does NOT send a SETTINGS ACK in response.
  handshake_step->ThenExpectWrite({
      helper_.SerializedSettingsFrame(server_settings),
      helper_.SerializedSettingsFrameAck(),
  });
  handshake_step->Wait();
  event_engine()->Tick();

  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](const bool /*cancelled*/) -> absl::Status {
                                   return absl::OkStatus();
                                 });
                    });
    };
  });

  // Step 2: Client initiates Stream 1 before sending SETTINGS ACK.
  // Quota is 1, so Stream 1 is accepted, and
  // num_incoming_streams_before_settings_ack_ decrements to 0.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();
  event_engine()->Tick();

  // Step 3: Client attempts to initiate Stream 3 without having acknowledged
  // the server's settings frame. Since
  // num_incoming_streams_before_settings_ack_ is 0, the server rejects Stream 3
  // with a RST_STREAM frame with error code ENHANCE_YOUR_CALM.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step2->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step2->Wait();
  event_engine()->Tick();

  // Step 4: Teardown the transport. Active stream 1 is reset and GOAWAY is
  // sent.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/3u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest, StatsPluginGroupServerCallTracerInstallation) {
  // Verifies that when a StatsPluginGroup is configured, Http2ServerTransport
  // installs the plugin's ServerCallTracer (as CallSpan and CallTracer) on the
  // stream arena if and only if call_tracer_in_transport is enabled.
  ExecCtx ctx;

  const std::shared_ptr<FakeServerCallTracerFactory>
      server_call_tracer_factory =
          std::make_shared<FakeServerCallTracerFactory>();
  const std::shared_ptr<FakeStatsPlugin> stats_plugin =
      FakeStatsPluginBuilder()
          .SetServerCallTracerFactory(server_call_tracer_factory)
          .Build();
  const std::shared_ptr<GlobalStatsPluginRegistry::StatsPluginGroup>
      stats_plugin_group =
          std::make_shared<GlobalStatsPluginRegistry::StatsPluginGroup>();
  stats_plugin_group->AddStatsPlugin(stats_plugin, /*config=*/nullptr);

  RunSingleStreamAndVerifyArena(
      GetChannelArgs().SetObject(stats_plugin_group),
      [&server_call_tracer_factory](Arena* const arena) {
        if (IsCallTracerInTransportEnabled()) {
          const FakeServerCallTracer* const expected_tracer =
              server_call_tracer_factory->GetLastFakeServerCallTracer();
          EXPECT_NE(expected_tracer, nullptr);
          CallSpan* const call_span = arena->GetContext<CallSpan>();
          CallTracer* const call_tracer = arena->GetContext<CallTracer>();
          EXPECT_NE(call_span, nullptr);
          EXPECT_NE(call_tracer, nullptr);
          if (call_span != nullptr) {
            EXPECT_EQ(call_span->span_impl(), expected_tracer);
          }
          if (call_tracer != nullptr) {
            EXPECT_EQ(call_tracer->span_impl(), expected_tracer);
          }
        } else {
          EXPECT_EQ(arena->GetContext<CallSpan>(), nullptr);
          EXPECT_EQ(arena->GetContext<CallTracer>(), nullptr);
        }
      });

  if (IsCallTracerInTransportEnabled()) {
    EXPECT_NE(server_call_tracer_factory->GetLastFakeServerCallTracer(),
              nullptr);
  } else {
    EXPECT_EQ(server_call_tracer_factory->GetLastFakeServerCallTracer(),
              nullptr);
  }
}

TEST_F(Http2ServerTransportTest,
       NoStatsPluginGroupDoesNotInstallServerCallTracer) {
  // Verifies that incoming streams succeed without installing a
  // ServerCallTracer when no StatsPluginGroup is passed in ChannelArgs.
  ExecCtx ctx;

  RunSingleStreamAndVerifyArena(GetChannelArgs(), [](Arena* const arena) {
    EXPECT_EQ(arena->GetContext<CallSpan>(), nullptr);
    EXPECT_EQ(arena->GetContext<CallTracer>(), nullptr);
  });
}

class RecordingConnectivityWatcher final
    : public ConnectivityStateWatcherInterface {
 public:
  explicit RecordingConnectivityWatcher(
      std::vector<std::pair<grpc_connectivity_state, absl::Status>>* states)
      : states_(states) {}

  void Notify(grpc_connectivity_state new_state,
              const absl::Status& status) override {
    states_->emplace_back(new_state, status);
  }

 private:
  std::vector<std::pair<grpc_connectivity_state, absl::Status>>* states_;
};

TEST_F(Http2ServerTransportTest, PerformOpDisconnectBeforeSetCallDestination) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs());

  grpc_transport_op* disconnect_op = grpc_make_transport_op(nullptr);
  disconnect_op->disconnect_with_error =
      absl::UnavailableError("disconnect before SetCallDestination");
  server_transport()->PerformOp(disconnect_op);
  event_engine()->TickUntilIdle();

  // SetCallDestination() after CloseTransport() has cleared transport_party_
  // must be a safe no-op.
  server_transport()->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  event_engine()->TickUntilIdle();

  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  grpc_transport_op* watch_op = grpc_make_transport_op(nullptr);
  watch_op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
  watch_op->start_connectivity_watch =
      MakeOrphanable<RecordingConnectivityWatcher>(&states);
  server_transport()->PerformOp(watch_op);
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);
}

TEST_F(Http2ServerTransportTest, OrphanBeforeSetCallDestination) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  auto transport_ref =
      server_transport()->RefAsSubclass<Http2ServerTransport>();
  ResetServerTransport();  // Calls Orphan().
  event_engine()->TickUntilIdle();

  transport_ref->SetCallDestination(MakeRefCounted<TestCallDestination>(this));
  event_engine()->TickUntilIdle();

  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  grpc_transport_op* watch_op = grpc_make_transport_op(nullptr);
  watch_op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
  watch_op->start_connectivity_watch =
      MakeOrphanable<RecordingConnectivityWatcher>(&states);
  transport_ref->PerformOp(watch_op);
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);
}

TEST_F(Http2ServerTransportTest, PerformOpGoawayBeforeSetCallDestination) {
  ExecCtx ctx;
  InitTransport(GetChannelArgs());

  grpc_transport_op* goaway_op = grpc_make_transport_op(nullptr);
  goaway_op->goaway_error = absl::UnavailableError("early goaway");
  server_transport()->PerformOp(goaway_op);
  event_engine()->TickUntilIdle();

  // Start the transport after graceful GOAWAY was already requested.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  server_transport()->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  event_engine()->TickUntilIdle();

  grpc_transport_op* disconnect_op = grpc_make_transport_op(nullptr);
  disconnect_op->disconnect_with_error = absl::UnavailableError("done");
  server_transport()->PerformOp(disconnect_op);
  event_engine()->TickUntilIdle();
}

class Http2ServerHttpAnnotationTest
    : public Http2ServerTransportTest,
      public ::testing::WithParamInterface<bool> {};

// Verifies that a server RPC records [kStart, kHeadWritten, kEnd]
// HttpAnnotations with flow-control stats when sampled, and records zero
// annotations when unsampled.
TEST_P(Http2ServerHttpAnnotationTest, RecordsHttpAnnotationsBasedOnSampling) {
  const bool is_sampled = GetParam();
  TestServerCallTracer server_tracer(is_sampled);

  // Step 1: Initialize the server transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Register server handler that attaches the ServerCallTracer to the
  // call Arena, then sends initial metadata, a message, and trailers.
  AddStream([&server_tracer](CallHandler call_handler) {
    Arena* const call_arena = call_handler.arena();
    call_arena->SetContext<CallTracer>(
        WrapServerCallTracer(&server_tracer, call_arena));
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle /*metadata*/) mutable {
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            MessageHandle message = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString(kString1)), 0u);
            return call_handler.PushMessage(std::move(message));
          },
          [call_handler]() mutable {
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(
                    ServerMetadataFromStatus(absl::CancelledError()));
            EXPECT_TRUE(push_status.ok());
          });
    };
  });

  // Step 3: Client opens stream 1; expect server HEADERS, DATA, trailers, and
  // RST_STREAM(NO_ERROR).
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(
           std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
           /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
       helper_.SerializedDataFrame(
           std::string(kString1.begin(), kString1.end()),
           /*stream_id=*/1u, /*end_stream=*/false),
       helper_.SerializedHeaderFrame(std::string(kGrpcStatusCancelled.begin(),
                                                 kGrpcStatusCancelled.end()),
                                     /*stream_id=*/1u, /*end_headers=*/true,
                                     /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1u,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});
  step->Wait();

  // Step 4: Verify annotations match the sampling configuration.
  if (is_sampled) {
    ValidateHttpAnnotations(server_tracer.GetHttpAnnotations());
    // kEnd is recorded after DATA frame flow-control accounting, so
    // remote_window reflects the sent message payload.
    EXPECT_LT(
        server_tracer.GetHttpAnnotations()[2u].transport_stats()->remote_window,
        server_tracer.GetHttpAnnotations()[1u]
            .transport_stats()
            ->remote_window);
    EXPECT_LT(server_tracer.GetHttpAnnotations()[2u]
                  .stream_stats()
                  ->remote_window_delta,
              server_tracer.GetHttpAnnotations()[1u]
                  .stream_stats()
                  ->remote_window_delta);
  } else {
    EXPECT_EQ(server_tracer.GetTotalAnnotationsRecorded(), 0u);
    EXPECT_TRUE(server_tracer.GetHttpAnnotations().empty());
  }

  // Step 5: Teardown the transport cleanly before server_tracer goes out of
  // scope.
  std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1u);
  teardown_step->Wait();
}

INSTANTIATE_TEST_SUITE_P(SamplingModes, Http2ServerHttpAnnotationTest,
                         ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "Sampled" : "Unsampled";
                         });

// Verifies that a sampled server Trailers-Only response (skipping initial
// metadata) records kStart, kHeadWritten, and kEnd in order.
TEST_F(Http2ServerTransportTest,
       SampledTrailersOnlyCallRecordsHttpAnnotations) {
  TestServerCallTracer server_tracer(/*is_sampled=*/true);

  // Step 1: Initialize the server transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Register server handler that skips PushServerInitialMetadata and
  // immediately pushes trailing metadata (Trailers-Only).
  AddStream([&server_tracer](CallHandler call_handler) {
    Arena* const call_arena = call_handler.arena();
    call_arena->SetContext<CallTracer>(
        WrapServerCallTracer(&server_tracer, call_arena));
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      const StatusFlag push_status =
                          call_handler.PushServerTrailingMetadata(
                              ServerMetadataFromStatus(absl::CancelledError()));
                      EXPECT_TRUE(push_status.ok());
                    });
    };
  });

  // Step 3: Client opens stream 1; expect server Trailers-Only + RST_STREAM.
  std::shared_ptr<EventSequenceEndpoint::Step> step = endpoint()->NewStep();
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(std::string(kGrpcStatusCancelled.begin(),
                                                 kGrpcStatusCancelled.end()),
                                     /*stream_id=*/1u, /*end_headers=*/true,
                                     /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1u,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});
  step->Wait();

  // Step 4: Verify kStart, kHeadWritten, and kEnd were recorded in order with
  // flow-control stats, write_stats on kHeadWritten, and non-decreasing
  // timestamps.
  ValidateHttpAnnotations(server_tracer.GetHttpAnnotations());

  // Step 5: Teardown the transport cleanly.
  std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1u);
  teardown_step->Wait();
}

// Verifies that on a multi-step server call, kStart and kHeadWritten are
// recorded when initial metadata is dequeued without trailing metadata, while
// kEnd is deferred until trailing metadata is dequeued (and kStart is not
// duplicated on the second dequeue).
TEST_F(Http2ServerTransportTest,
       SampledStreamingCallRecordsEndOnlyOnTrailingMetadata) {
  TestServerCallTracer server_tracer(/*is_sampled=*/true);

  // Step 1: Initialize the server transport and exchange settings.
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Register a server handler that pushes initial metadata and a
  // message, then waits for a client message before pushing trailing metadata.
  AddStream([&server_tracer](CallHandler call_handler) {
    Arena* const call_arena = call_handler.arena();
    call_arena->SetContext<CallTracer>(
        WrapServerCallTracer(&server_tracer, call_arena));
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle /*metadata*/) mutable {
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            MessageHandle message = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString(kString1)), 0u);
            return call_handler.PushMessage(std::move(message));
          },
          [call_handler]() mutable {
            return Map(call_handler.PullMessage(),
                       [](ClientToServerNextMessage next_msg) -> StatusFlag {
                         EXPECT_TRUE(next_msg.ok());
                         EXPECT_FALSE(next_msg.has_value());
                         return Success{};
                       });
          },
          [call_handler]() mutable {
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(
                    ServerMetadataFromStatus(absl::CancelledError()));
            EXPECT_TRUE(push_status.ok());
          });
    };
  });

  // Step 3: Client sends initial HEADERS; expect server initial HEADERS and
  // DATA without trailing metadata yet.
  std::shared_ptr<EventSequenceEndpoint::Step> first_write_step =
      endpoint()->NewStep();
  first_write_step->ThenPerformRead({
      helper_.SerializedHeaderFrame(std::string(kPathDemoServiceStep.begin(),
                                                kPathDemoServiceStep.end())),
  });
  first_write_step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(
           std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
           /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
       helper_.SerializedDataFrame(
           std::string(kString1.begin(), kString1.end()),
           /*stream_id=*/1u, /*end_stream=*/false)});
  first_write_step->Wait();

  // Step 4: Verify only kStart and kHeadWritten have been recorded so far.
  ASSERT_EQ(server_tracer.GetHttpAnnotations().size(), 2u);
  EXPECT_EQ(server_tracer.GetHttpAnnotations()[0u].http_type(),
            HttpAnnotation::Type::kStart);
  EXPECT_EQ(server_tracer.GetHttpAnnotations()[1u].http_type(),
            HttpAnnotation::Type::kHeadWritten);
  ASSERT_TRUE(server_tracer.GetHttpAnnotations()[1u].write_stats().has_value());

  // Step 5: Client sends an empty DATA(end_stream=true) half-close to unblock
  // the server handler; expect server trailing metadata and
  // RST_STREAM(NO_ERROR).
  std::shared_ptr<EventSequenceEndpoint::Step> trailing_step =
      endpoint()->NewStep();
  trailing_step->ThenPerformRead({helper_.SerializedEmptyDataFrame(
      /*stream_id=*/1u, /*end_stream=*/true)});
  trailing_step->ThenExpectWrite(
      {helper_.SerializedHeaderFrame(std::string(kGrpcStatusCancelled.begin(),
                                                 kGrpcStatusCancelled.end()),
                                     /*stream_id=*/1u, /*end_headers=*/true,
                                     /*end_stream=*/true),
       helper_.SerializedResetStreamFrame(
           /*stream_id=*/1u,
           /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))});
  trailing_step->Wait();

  // Step 6: Verify kEnd is now recorded as the 3rd annotation (no duplicate
  // kStart).
  ValidateHttpAnnotations(server_tracer.GetHttpAnnotations());

  // Step 7: Teardown the transport cleanly.
  std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1u);
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportZeroLengthContinuationFlood) {
  // Verifies end-to-end zero-length CONTINUATION flood handling on the server.
  ExecCtx ctx;

  // Step 1: Initialize the transport and exchange settings.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Start stream 1 with an empty HEADERS frame and
  // kMaxNoopContinuationFrames - 1 empty CONTINUATION frames without
  // END_HEADERS. No GOAWAY should be written yet.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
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
  step1->Wait();
  event_engine()->Tick();
  EXPECT_EQ(server_transport()->TestOnlyLastIncomingStreamId(), 1u);

  // Step 3: Send the kMaxNoopContinuationFrames-th empty CONTINUATION frame
  // without END_HEADERS and verify the server sends GOAWAY(ENHANCE_YOUR_CALM).
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedContinuationFrame("", /*stream_id=*/1u,
                                          /*end_headers=*/false),
  });
  step2->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/GrpcErrors::kTooManyZeroLengthContinuationFrames,
          /*last_stream_id=*/1u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step2->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportStreamAcceptedAfterSettingsAck) {
  // Verifies that when the incoming streams quota before settings ACK is set
  // (e.g., to 2), the client can open up to 2 streams before acknowledging
  // settings. Once the client acknowledges the server's initial settings, the
  // quota restriction is lifted, allowing subsequent streams (the 3rd stream)
  // to be accepted.
  ExecCtx ctx;

  // Step 1: Initialize transport with MAX_CONCURRENT_STREAMS = 2.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_MAX_CONCURRENT_STREAMS, 2));

  const std::shared_ptr<EventSequenceEndpoint::Step> handshake_step =
      endpoint()->NewStep();
  server_transport()->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  handshake_step->ThenPerformRead({
      EventEngineSlice(
          grpc_slice_from_copied_string(GRPC_CHTTP2_CLIENT_CONNECT_STRING)),
      helper_.SerializedDefaultClientSettingsFrame(),
  });
  const std::vector<Http2SettingsFrame::Setting> server_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 2u},
      {Http2Settings::kInitialWindowSizeWireId, 65535u},
      {Http2Settings::kMaxHeaderListSizeWireId, DEFAULT_MAX_HEADER_LIST_SIZE},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
  };
  // Server sends its settings frame and ACKs client's settings frame.
  // Note: Client intentionally does NOT send a SETTINGS ACK in response yet.
  handshake_step->ThenExpectWrite({
      helper_.SerializedSettingsFrame(server_settings),
      helper_.SerializedSettingsFrameAck(),
  });
  handshake_step->Wait();
  event_engine()->Tick();

  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](const bool /*cancelled*/) -> absl::Status {
                                   return absl::OkStatus();
                                 });
                    });
    };
  });

  // Step 2: Client initiates Stream 1 (1st stream) before sending SETTINGS ACK.
  // Pre-settings-ACK quota is 2, so Stream 1 is accepted, and
  // num_incoming_streams_before_settings_ack_ decrements to 1.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();
  event_engine()->Tick();

  // Step 3: Client initiates Stream 3 (2nd stream) before sending SETTINGS ACK.
  // Pre-settings-ACK quota is 1, so Stream 3 is accepted, and
  // num_incoming_streams_before_settings_ack_ decrements to 0.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step2->Wait();
  event_engine()->Tick();

  // Step 4: Client resets Stream 1.
  // Active stream count drops from 2 to 1 (only Stream 3 remains active).
  // Note: Even though active stream count is 1 (< MAX_CONCURRENT_STREAMS = 2),
  // without SETTINGS ACK, any new stream would still be rejected with
  // ENHANCE_YOUR_CALM because the pre-settings-ACK quota is exhausted (0).
  const std::shared_ptr<EventSequenceEndpoint::Step> step3 =
      endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kCancel)),
  });
  step3->Wait();
  event_engine()->Tick();

  // Step 5: Client sends SETTINGS ACK for the server's initial settings.
  // Server calls OnSettingsAckReceived(), resetting
  // num_incoming_streams_before_settings_ack_ to max uint32_t.
  const std::shared_ptr<EventSequenceEndpoint::Step> step4 =
      endpoint()->NewStep();
  step4->ThenPerformRead({
      helper_.SerializedSettingsFrameAck(),
  });
  step4->Wait();
  event_engine()->Tick();

  // Step 6: Client initiates Stream 5 (3rd stream).
  // Since SETTINGS ACK was processed, the quota restriction is lifted and
  // active stream count (1) < MAX_CONCURRENT_STREAMS (2).
  // The server accepts Stream 5 without sending a RST_STREAM.
  const std::shared_ptr<EventSequenceEndpoint::Step> step5 =
      endpoint()->NewStep();
  step5->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/5u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step5->Wait();
  event_engine()->Tick();

  // Step 7: Cleanly close active streams (Stream 3 and Stream 5).
  const std::shared_ptr<EventSequenceEndpoint::Step> step6 =
      endpoint()->NewStep();
  step6->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kCancel)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/5u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kCancel)),
  });
  step6->Wait();
  event_engine()->Tick();

  // Step 8: Teardown the transport.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/5u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportStreamRejectionDoesNotBurnPreSettingsAckQuota) {
  // Verifies that when an incoming stream before the first SETTINGS ACK is
  // refused due to high memory pressure, it does not burn a unit of the
  // pre-SETTINGS-ACK stream quota. Once memory pressure is relieved, the client
  // can still open streams up to the configured pre-SETTINGS-ACK quota.
  ExecCtx ctx;

  // Step 1: Initialize transport with MAX_CONCURRENT_STREAMS = 1 and a resource
  // quota configured with 0 size (high memory pressure).
  const ResourceQuotaRefPtr resource_quota =
      MakeResourceQuota("test_memory_pressure");
  resource_quota->memory_quota()->SetSize(0u);
  InitTransport(GetChannelArgs()
                    .Set(GRPC_ARG_MAX_CONCURRENT_STREAMS, 1)
                    .SetObject(resource_quota));

  const std::shared_ptr<EventSequenceEndpoint::Step> handshake_step =
      endpoint()->NewStep();
  server_transport()->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  handshake_step->ThenPerformRead({
      EventEngineSlice(
          grpc_slice_from_copied_string(GRPC_CHTTP2_CLIENT_CONNECT_STRING)),
      helper_.SerializedDefaultClientSettingsFrame(),
  });
  const std::vector<Http2SettingsFrame::Setting> server_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
      {Http2Settings::kInitialWindowSizeWireId, 65535u},
      {Http2Settings::kMaxHeaderListSizeWireId, DEFAULT_MAX_HEADER_LIST_SIZE},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
  };
  // Server sends its settings frame and ACKs client's settings frame.
  // Note: Client intentionally does NOT send a SETTINGS ACK in response.
  handshake_step->ThenExpectWrite({
      helper_.SerializedSettingsFrame(server_settings),
      helper_.SerializedSettingsFrameAck(),
  });
  handshake_step->Wait();
  event_engine()->Tick();

  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](const bool /*cancelled*/) -> absl::Status {
                                   return absl::OkStatus();
                                 });
                    });
    };
  });

  // Step 2: Client sends a HEADERS frame for Stream 1 before SETTINGS ACK.
  // Due to high memory pressure, Stream 1 is rejected with RST_STREAM
  // (ENHANCE_YOUR_CALM). Because it was refused by memory pressure, it must NOT
  // decrement the pre-SETTINGS-ACK quota (which remains 1).
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step1->Wait();
  event_engine()->Tick();

  // Step 3: Relieve high memory pressure.
  resource_quota->memory_quota()->SetSize(1024u * 1024u * 1024u);

  // Step 4: Client initiates Stream 3 before sending SETTINGS ACK.
  // Since Stream 1 did not burn the pre-SETTINGS-ACK quota, the quota is still
  // 1. Stream 3 is accepted, decrementing the quota to 0.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step2->Wait();
  event_engine()->Tick();

  // Step 5: Client initiates Stream 5 before sending SETTINGS ACK.
  // Since the quota was consumed by Stream 3 and is now 0, Stream 5 is rejected
  // with RST_STREAM (ENHANCE_YOUR_CALM).
  const std::shared_ptr<EventSequenceEndpoint::Step> step3 =
      endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/5u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step3->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/5u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kEnhanceYourCalm)),
  });
  step3->Wait();
  event_engine()->Tick();

  // Step 6: Teardown the transport. Active Stream 3 is reset and GOAWAY is
  // sent.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/kConnectionClosed, /*last_stream_id=*/5u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          static_cast<uint32_t>(Http2ErrorCode::kInternalError)),
  });
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest,
       TestServerGracefulGoAwayRefusedStreamNotReportedInFinalGoaway) {
  // Verifies that when an incoming stream is refused (e.g. exceeds
  // MAX_CONCURRENT_STREAMS) while a graceful GOAWAY ping is pending, the
  // final GOAWAY frame reports last_accepted_stream_id (Stream 1) rather than
  // last_incoming_stream_id (Stream 3).
  ExecCtx ctx;

  // Step 1: Initialize transport with MAX_CONCURRENT_STREAMS = 1.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_MAX_CONCURRENT_STREAMS, 1));

  const std::vector<Http2SettingsFrame::Setting> server_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
      {Http2Settings::kInitialWindowSizeWireId, 65535u},
      {Http2Settings::kMaxHeaderListSizeWireId, DEFAULT_MAX_HEADER_LIST_SIZE},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
  };
  SpawnTransportLoopsAndExchangeSettings(server_settings);

  // Step 2: Client initiates Stream 1, which is accepted and becomes active.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle /*metadata*/) mutable {
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            return Map(call_handler.WasCancelled(),
                       [](bool) { return absl::OkStatus(); });
          });
    };
  });

  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });
  step1->ThenExpectWrite({
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();

  // Step 3: Trigger graceful GOAWAY. Server sends initial GOAWAY frame with
  // last_stream_id = 2^31 - 1 and initiates an RTT ping.
  uint64_t ping_opaque_id = 0u;
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenExpectWrite(
      [&, expected_goaway = helper_.SerializedGoawayFrame(
              /*debug_data=*/kGoawayDebugData,
              /*last_stream_id=*/RFC9113::kMaxStreamId31Bit,
              /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError))](
          SliceBuffer& buffer) mutable {
        Slice joined = buffer.JoinIntoSlice();
        const size_t goaway_len = expected_goaway.length();
        EXPECT_GE(joined.length(), goaway_len + 17u);
        EXPECT_EQ(absl::string_view(
                      reinterpret_cast<const char*>(joined.data()), goaway_len),
                  expected_goaway.as_string_view());

        Slice ping_slice =
            Slice::FromCopiedBuffer(joined.as_string_view().substr(goaway_len));
        SliceBuffer ping_buffer;
        ping_buffer.Append(std::move(ping_slice));
        ping_opaque_id =
            VerifyPingFrameAndReturnOpaqueId(ping_buffer, /*is_ack=*/false);
      });

  grpc_transport_op* const op = grpc_make_transport_op(nullptr);
  op->goaway_error = absl::UnavailableError(kGoawayDebugData);
  server_transport()->PerformOp(op);

  step2->Wait();
  event_engine()->Tick();

  // Step 4: Client attempts to initiate Stream 3 while RTT ping is pending.
  // Since active stream count (1) >= MAX_CONCURRENT_STREAMS (1), Stream 3 is
  // refused with RST_STREAM (REFUSED_STREAM).
  // Although last_incoming_stream_id becomes 3, last_accepted_stream_id remains
  // 1.
  const std::shared_ptr<EventSequenceEndpoint::Step> step3 =
      endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u,
          /*end_headers=*/true,
          /*end_stream=*/false),
  });
  step3->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/3u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kRefusedStream)),
  });
  step3->Wait();
  event_engine()->Tick();

  // Step 5: Client responds with PING ACK. Verify the server writes the final
  // GOAWAY frame with last_stream_id = 1 (last_accepted_stream_id), NOT 3.
  const std::shared_ptr<EventSequenceEndpoint::Step> step4 =
      endpoint()->NewStep();
  step4->ThenPerformRead({
      helper_.SerializedPingFrame(/*ack=*/true, /*opaque=*/ping_opaque_id),
  });
  step4->ThenExpectWrite({
      helper_.SerializedGoawayFrame(
          /*debug_data=*/"Server is stopping to serve requests.",
          /*last_stream_id=*/1u,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });
  step4->Wait();

  // Step 6: Close active Stream 1. Verify connection closes cleanly.
  const std::shared_ptr<EventSequenceEndpoint::Step> step5 =
      endpoint()->NewStep();
  step5->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kCancel)),
  });
  step5->Wait();
  event_engine()->Tick();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportOutOfOrderStreamIgnoredAndConnectionSurvives) {
  // Based on CHTTP2's init_header_skip_frame_parser in parsing.cc:693-699:
  // Verifies that when a HEADERS frame with stream_id <=
  // last_incoming_stream_id is received for a non-existent stream, the server
  // ignores the frame, parses and discards the headers to keep HPACK in sync,
  // and leaves the connection and active streams intact (no connection-level
  // PROTOCOL_ERROR).
  ExecCtx ctx;

  // Step 1: Initialize transport with MAX_CONCURRENT_STREAMS = 1.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_MAX_CONCURRENT_STREAMS, 1));

  const std::vector<Http2SettingsFrame::Setting> server_settings = {
      {Http2Settings::kMaxConcurrentStreamsWireId, 1u},
      {Http2Settings::kInitialWindowSizeWireId, 65535u},
      {Http2Settings::kMaxHeaderListSizeWireId, DEFAULT_MAX_HEADER_LIST_SIZE},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, true},
  };
  SpawnTransportLoopsAndExchangeSettings(server_settings);

  // Step 2: Client initiates Stream 1, which is accepted and becomes active.
  const std::shared_ptr<EventSequenceEndpoint::Step> step1 =
      endpoint()->NewStep();
  AddStream([](CallHandler call_handler) {
    return [call_handler]() mutable {
      return TrySeq(call_handler.PullClientInitialMetadata(),
                    [call_handler](ClientMetadataHandle /*metadata*/) mutable {
                      return Map(call_handler.WasCancelled(),
                                 [](const bool /*cancelled*/) -> absl::Status {
                                   return absl::OkStatus();
                                 });
                    });
    };
  });

  step1->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step1->Wait();
  event_engine()->Tick();

  EXPECT_EQ(server_transport()->TestOnlyLastIncomingStreamId(), 1u);

  // Step 3: Client attempts to open Stream 5. Saturated concurrency causes
  // Stream 5 to be refused with RST_STREAM (REFUSED_STREAM).
  // last_incoming_stream_id advances to 5.
  const std::shared_ptr<EventSequenceEndpoint::Step> step2 =
      endpoint()->NewStep();
  step2->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/5u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step2->ThenExpectWrite({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/5u,
          /*error_code=*/
          Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kRefusedStream)),
  });
  step2->Wait();
  event_engine()->Tick();

  EXPECT_EQ(server_transport()->TestOnlyLastIncomingStreamId(), 5u);

  // Step 4: Client sends a HEADERS frame for Stream 3 (3 <= 5).
  // Following CHTTP2, the server parses and discards the headers to maintain
  // HPACK dynamic table sync, but emits NO write frames (no GOAWAY, no
  // RST_STREAM). The connection and active Stream 1 remain intact.
  const std::shared_ptr<EventSequenceEndpoint::Step> step3 =
      endpoint()->NewStep();
  step3->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/3u, /*end_headers=*/true, /*end_stream=*/false),
  });
  step3->Wait();
  event_engine()->Tick();

  // last_incoming_stream_id remains 5.
  EXPECT_EQ(server_transport()->TestOnlyLastIncomingStreamId(), 5u);

  // Step 5: Cleanly reset active Stream 1 to confirm connection survived.
  const std::shared_ptr<EventSequenceEndpoint::Step> step4 =
      endpoint()->NewStep();
  step4->ThenPerformRead({
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kCancel)),
  });
  step4->Wait();
  event_engine()->Tick();

  // Step 6: Teardown the transport.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/5u);
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest, TestHttp2ServerTransportRecordsStats) {
  // Verifies that Http2ServerTransport records all Http2TransportStats metrics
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

  // Step 1: Initialize the server transport with BDP probe and keepalive
  // disabled, and exchange initial settings.
  InitTransport(
      GetChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Client sets INITIAL_WINDOW_SIZE = 0 and MAX_FRAME_SIZE = 65535.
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

  // Step 3: Server sends an outgoing PING and receives PING ACK.
  StrictMock<MockFunction<void()>> ping_ack_received;
  EXPECT_CALL(ping_ack_received, Call());
  uint64_t opaque_id = 0u;
  const std::shared_ptr<EventSequenceEndpoint::Step> ping_step =
      endpoint()->NewStep();
  ping_step->ThenExpectWrite([this, &opaque_id](SliceBuffer& buffer) {
    opaque_id = VerifyPingFrameAndReturnOpaqueId(buffer, /*is_ack=*/false);
  });
  server_transport()->TestOnlySpawnPromise("PingRequest", [this,
                                                           &ping_ack_received] {
    return Map(
        TrySeq(
            [this] { return server_transport()->TestOnlyTriggerWriteCycle(); },
            [this] { return server_transport()->TestOnlySendPing([] {}); }),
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

  // Step 4: Register a server stream handler that pulls client initial metadata
  // and request message, then pushes server initial metadata, two response
  // messages, and trailing metadata.
  const std::string large_server_message_payload(
      Http2Settings::kDefaultInitialWindowSize - kGrpcHeaderSizeInBytes, 'a');

  AddStream([large_server_message_payload](CallHandler call_handler) {
    return [call_handler, large_server_message_payload]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle /*metadata*/) mutable {
            return Map(call_handler.PullMessage(),
                       [](ClientToServerNextMessage next_msg) -> StatusFlag {
                         EXPECT_TRUE(next_msg.ok());
                         EXPECT_TRUE(next_msg.has_value());
                         return Success{};
                       });
          },
          [call_handler]() mutable {
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler, large_server_message_payload]() mutable {
            return call_handler.PushMessage(Arena::MakePooled<Message>(
                SliceBuffer(
                    Slice::FromCopiedString(large_server_message_payload)),
                0u));
          },
          [call_handler]() mutable {
            return call_handler.PushMessage(Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromCopiedString(kString1)), 0u));
          },
          [call_handler]() mutable {
            const StatusFlag push_status =
                call_handler.PushServerTrailingMetadata(
                    ServerMetadataFromStatus(absl::CancelledError()));
            EXPECT_TRUE(push_status.ok());
          });
    };
  });

  // Step 5: Client sends HEADERS, a request DATA frame, and an empty
  // end-of-stream DATA frame. Server writes transport WINDOW_UPDATE and initial
  // metadata HEADERS, recording a stream stall because the client's initial
  // stream window is 0 while the transport window is 65535.
  const size_t expected_read_data_frame_size =
      kString3.size() + kGrpcHeaderSizeInBytes;
  const std::shared_ptr<EventSequenceEndpoint::Step> headers_step =
      endpoint()->NewStep();
  headers_step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedDataFrame(kString3, /*stream_id=*/1u,
                                  /*end_stream=*/false),
      helper_.SerializedEmptyDataFrame(/*stream_id=*/1u, /*end_stream=*/true),
  });
  headers_step->ThenExpectWrite({
      helper_.SerializedWindowUpdateFrame(
          /*stream_id=*/0u,
          /*increment=*/static_cast<uint32_t>(expected_read_data_frame_size)),
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
  });
  headers_step->Wait();

  // Step 6: Client sends stream WINDOW_UPDATE(stream_id=1, increment=131070).
  // Sending the first DATA frame consumes the entire 65535 transport window
  // while the second message is still queued, recording a transport stall.
  const std::shared_ptr<EventSequenceEndpoint::Step> first_data_step =
      endpoint()->NewStep();
  first_data_step->ThenPerformRead({
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/1u,
                                          /*increment=*/131070u),
  });
  first_data_step->ThenExpectWrite({
      helper_.SerializedDataFrame(large_server_message_payload,
                                  /*stream_id=*/1u, /*end_stream=*/false),
  });
  first_data_step->Wait();

  // Step 7: Client sends transport WINDOW_UPDATE(stream_id=0, increment=65535).
  // Server writes the remaining DATA frame, trailing metadata HEADERS, and
  // RST_STREAM(NO_ERROR).
  const std::shared_ptr<EventSequenceEndpoint::Step> finish_step =
      endpoint()->NewStep();
  finish_step->ThenPerformRead({
      helper_.SerializedWindowUpdateFrame(/*stream_id=*/0u,
                                          /*increment=*/65535u),
  });
  finish_step->ThenExpectWrite({
      helper_.SerializedDataFrame(kString1, /*stream_id=*/1u,
                                  /*end_stream=*/false),
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusCancelled.begin(), kGrpcStatusCancelled.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/true),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });
  finish_step->Wait();

  // Step 8: Validate all recorded transport stats.
  constexpr int kInitialWriteTargetSize = 128 * 1024;
  stats_helper.ExpectWritesBegun(/*expected_count=*/6u);
  stats_helper.ExpectWriteTargetSize(/*value=*/kInitialWriteTargetSize,
                                     /*expected_count=*/6u);
  stats_helper.ExpectSettingsWrites(/*expected_count=*/1u);
  stats_helper.ExpectPingsSent(/*expected_count=*/1u);

  stats_helper.ExpectSendMessageSize(
      /*value=*/static_cast<int>(large_server_message_payload.size()),
      /*expected_count=*/1u);
  stats_helper.ExpectSendMessageSize(
      /*value=*/static_cast<int>(kString1.size()),
      /*expected_count=*/1u);

  stats_helper.ExpectWriteDataFrameSize(
      /*value=*/static_cast<int>(large_server_message_payload.size() +
                                 kGrpcHeaderSizeInBytes),
      /*expected_count=*/1u);
  stats_helper.ExpectWriteDataFrameSize(
      /*value=*/static_cast<int>(kString1.size() + kGrpcHeaderSizeInBytes),
      /*expected_count=*/1u);

  stats_helper.ExpectReadDataFrameSize(
      /*value=*/static_cast<int>(expected_read_data_frame_size),
      /*expected_count=*/1u);
  stats_helper.ExpectReadDataFrameSize(/*value=*/0, /*expected_count=*/1u);

  stats_helper.ExpectStreamStalls(/*expected_count=*/1u);
  stats_helper.ExpectTransportStalls(/*expected_count=*/1u);
  stats_helper.ExpectStreamRemoteWindowUpdate(/*value=*/131070,
                                              /*expected_count=*/1u);
  stats_helper.ExpectTransportRemoteWindowUpdate(/*value=*/65535,
                                                 /*expected_count=*/1u);

  // Step 9: Teardown the transport.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1u);
  teardown_step->Wait();
}

TEST_F(Http2ServerTransportTest, TestHandshakeRecordsInitialSettingsWriteStat) {
  // Verifies that constructing Http2ServerTransport from an
  // Http2SettingsHandshakeResult records the initial non-ACK SETTINGS frame
  // sent by the handshaker in http2_settings_writes, and that writing the
  // subsequent SETTINGS ACK does not double-count it.
  ExecCtx ctx;
  const Http2GlobalStatsTestHelper stats_helper;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/false);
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
  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});

  OrphanablePtr<Http2ServerTransport> server_transport =
      MakeOrphanable<Http2ServerTransport>(
          std::move(promise_endpoint), std::move(channel_args), event_engine(),
          /*on_receive_settings=*/nullptr, /*on_close_callback=*/nullptr);

  // The initial SETTINGS frame sent during handshake is recorded on
  // construction.
  stats_helper.ExpectSettingsWrites(/*expected_count=*/1u);

  server_transport->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  step->Wait();
  event_engine()->Tick();

  // Sending SETTINGS ACK must not increment http2_settings_writes.
  stats_helper.ExpectSettingsWrites(/*expected_count=*/1u);

  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get());
  teardown_step->Wait();
  server_transport.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ServerTransportTest,
       TestHttp2ServerTransportMaxSecurityFramesPerReadCycle) {
  // Verifies that up to kCurrentCycleMaxSecurityFrames SECURITY frames are
  // allowed per read cycle, completing a write cycle resets the counter, and
  // exceeding kCurrentCycleMaxSecurityFrames in a single cycle closes the
  // connection with GOAWAY(ENHANCE_YOUR_CALM).
  ExecCtx ctx;
  InitTransport(GetChannelArgs());
  SpawnTransportLoopsAndExchangeSettings();

  // Client sends kCurrentCycleMaxSecurityFrames SECURITY frames followed by a
  // SETTINGS frame. Server writes a SETTINGS ACK back, completing a write cycle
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

  // Verify that another kCurrentCycleMaxSecurityFrames frames from client will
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

class TestServerFramingEndpointExtension
    : public TransportFramingEndpointExtension {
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

class ServerFramingMockEndpoint
    : public grpc_event_engine::experimental::MockEndpoint {
 public:
  ServerFramingMockEndpoint(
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

TEST_F(Http2ServerTransportTest, TestHandshakePipelinedSecurityFramePreserved) {
  // Verifies that a peer-pipelined SECURITY frame buffered right after the
  // initial SETTINGS frame is delivered to TransportFramingEndpointExtension
  // rather than dropped before MultiplexerLoop runs.
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/false);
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

  // Release EventSequenceEndpoint's default PromiseEndpoint so its MockEndpoint
  // does not retain a shared_ptr cycle back to endpoint().
  endpoint()->promise_endpoint() = PromiseEndpoint();
  TestServerFramingEndpointExtension framing_ext;
  SliceBuffer initial_read_buffer;
  EventEngineSlice sec_frame =
      helper_.SerializedSecurityFrame("pipelined-server-psp-key");
  initial_read_buffer.Append(Slice(sec_frame.TakeCSlice()));
  EventEngineSlice ack = helper_.SerializedSettingsFrameAck();
  initial_read_buffer.Append(Slice(ack.TakeCSlice()));
  PromiseEndpoint promise_endpoint(
      std::make_unique<ServerFramingMockEndpoint>(endpoint(), &framing_ext),
      std::move(initial_read_buffer));
  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});

  OrphanablePtr<Http2ServerTransport> server_transport =
      MakeOrphanable<Http2ServerTransport>(
          std::move(promise_endpoint), std::move(channel_args), event_engine(),
          /*on_receive_settings=*/nullptr, /*on_close_callback=*/nullptr);
  server_transport->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  step->Wait();
  event_engine()->Tick();

  EXPECT_NE(framing_ext.send_frame_callback_, nullptr);
  EXPECT_THAT(framing_ext.received_payloads_,
              ::testing::ElementsAre("pipelined-server-psp-key"));

  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get());
  teardown_step->Wait();
  server_transport.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ServerTransportTest,
       TestHandshakeDoesNotSendDuplicateTransportWindowUpdate) {
  // Verifies that when Http2SettingsHandshakeResult records an initial
  // connection-level WINDOW_UPDATE(0) already sent by the handshaker,
  // Http2ServerTransport's first write emits only the SETTINGS ACK and no
  // duplicate WINDOW_UPDATE(0).
  ExecCtx ctx;
  constexpr uint32_t kInitialWindow = 4u * 1024 * 1024;
  constexpr uint32_t kWindowUpdateSent = kInitialWindow - 65535u;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/false);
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
  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  // Strict write expectation: fails if a duplicate WINDOW_UPDATE(0) is written.
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});

  OrphanablePtr<Http2ServerTransport> server_transport =
      MakeOrphanable<Http2ServerTransport>(
          std::move(promise_endpoint), std::move(channel_args), event_engine(),
          /*on_receive_settings=*/nullptr, /*on_close_callback=*/nullptr);
  server_transport->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  step->Wait();
  event_engine()->Tick();

  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get());
  teardown_step->Wait();
  server_transport.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ServerTransportTest, TestHandshakePipelinedHeadersThenSettingsAck) {
  // Verifies that when a client pipelines HEADERS frames below the ReadLoop
  // pause threshold before its SETTINGS ACK, WaitForSettingsTimeout does not
  // fire spuriously before the already-buffered SETTINGS ACK is processed—even
  // if settings_sent_time + settings_timeout has already elapsed.
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/false);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs()
          .Set(GRPC_ARG_SETTINGS_TIMEOUT, 100)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
              handshake_settings, Timestamp::Now() - Duration::Seconds(5)));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  SliceBuffer initial_read_buffer;
  constexpr uint32_t kNumPipelinedStreams = 16;
  for (uint32_t i = 0; i < kNumPipelinedStreams; ++i) {
    EventEngineSlice hdr = helper_.SerializedHeaderFrame(
        std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
        /*stream_id=*/2 * i + 1, /*end_headers=*/true, /*end_stream=*/false);
    initial_read_buffer.Append(Slice(hdr.TakeCSlice()));
  }
  EventEngineSlice ack = helper_.SerializedSettingsFrameAck();
  initial_read_buffer.Append(Slice(ack.TakeCSlice()));

  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          endpoint()),
      std::move(initial_read_buffer));
  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});

  class CountingCallDestination : public UnstartedCallDestination {
   public:
    void StartCall(UnstartedCallHandler unstarted_call_handler) override {
      calls_.push_back(unstarted_call_handler.StartCall());
    }
    void Orphaned() override {}
    size_t count() const { return calls_.size(); }
    void Clear() { calls_.clear(); }

   private:
    std::vector<CallHandler> calls_;
  };
  auto call_destination = MakeRefCounted<CountingCallDestination>();

  OrphanablePtr<Http2ServerTransport> server_transport =
      MakeOrphanable<Http2ServerTransport>(
          std::move(promise_endpoint), std::move(channel_args), event_engine(),
          /*on_receive_settings=*/nullptr, /*on_close_callback=*/nullptr);
  server_transport->SetCallDestination(call_destination);
  step->Wait();
  // Advance past the settings timeout and verify the connection stays open and
  // all pipelined streams were delivered.
  event_engine()->TickForDuration(std::chrono::seconds(1));
  event_engine()->TickUntilIdle();
  EXPECT_EQ(call_destination->count(), kNumPipelinedStreams);

  // Confirm steady-state ReadLoop took over by delivering an additional stream
  // over the endpoint after the handshake buffer drained.
  const std::shared_ptr<EventSequenceEndpoint::Step> next_stream_step =
      endpoint()->NewStep();
  next_stream_step->ThenPerformRead({helper_.SerializedHeaderFrame(
      std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
      /*stream_id=*/2 * kNumPipelinedStreams + 1, /*end_headers=*/true,
      /*end_stream=*/false)});
  next_stream_step->Wait();
  event_engine()->TickUntilIdle();
  EXPECT_EQ(call_destination->count(), kNumPipelinedStreams + 1);

  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite([](SliceBuffer& buf) {
    ASSERT_GE(buf.Length(), 17u);
    uint8_t header[9];
    buf.CopyFirstNBytesIntoBuffer(9, header);
    Http2FrameHeader hdr = Http2FrameHeader::Parse(header);
    EXPECT_EQ(hdr.type, 7u);  // GOAWAY
  });
  teardown_step->Wait();
  call_destination->Clear();
  server_transport.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ServerTransportTest, TestHandshakePausedReadLoopThenSettingsAck) {
  // Verifies that when a client pipelines enough HEADERS frames (32 = default
  // max_new_streams_per_read_cycle_) before its SETTINGS ACK to pause ReadLoop
  // mid-drain while the settings timeout has not yet elapsed, the timeout is
  // armed on pause, writes flush, steady-state ReadLoop processes the buffered
  // SETTINGS ACK, and the connection stays open past the timeout.
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/false);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs()
          .Set(GRPC_ARG_SETTINGS_TIMEOUT, 1000)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
              handshake_settings, Timestamp::Now()));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  SliceBuffer initial_read_buffer;
  constexpr uint32_t kNumPipelinedStreams = 32;
  for (uint32_t i = 0; i < kNumPipelinedStreams; ++i) {
    EventEngineSlice hdr = helper_.SerializedHeaderFrame(
        std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
        /*stream_id=*/2 * i + 1, /*end_headers=*/true, /*end_stream=*/false);
    initial_read_buffer.Append(Slice(hdr.TakeCSlice()));
  }
  EventEngineSlice ack = helper_.SerializedSettingsFrameAck();
  initial_read_buffer.Append(Slice(ack.TakeCSlice()));

  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          endpoint()),
      std::move(initial_read_buffer));
  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenExpectWrite({helper_.SerializedSettingsFrameAck()});

  class CountingCallDestination : public UnstartedCallDestination {
   public:
    void StartCall(UnstartedCallHandler unstarted_call_handler) override {
      calls_.push_back(unstarted_call_handler.StartCall());
    }
    void Orphaned() override {}
    size_t count() const { return calls_.size(); }
    void Clear() { calls_.clear(); }

   private:
    std::vector<CallHandler> calls_;
  };
  auto call_destination = MakeRefCounted<CountingCallDestination>();

  OrphanablePtr<Http2ServerTransport> server_transport =
      MakeOrphanable<Http2ServerTransport>(
          std::move(promise_endpoint), std::move(channel_args), event_engine(),
          /*on_receive_settings=*/nullptr, /*on_close_callback=*/nullptr);
  server_transport->SetCallDestination(call_destination);
  step->Wait();
  // Advance past the settings timeout and verify the connection stays open and
  // all 32 pipelined streams were delivered.
  event_engine()->TickForDuration(std::chrono::seconds(5));
  event_engine()->TickUntilIdle();
  EXPECT_EQ(call_destination->count(), kNumPipelinedStreams);

  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  teardown_step->ThenFailRead(absl::UnavailableError(kConnectionClosed));
  teardown_step->ThenExpectWrite([](SliceBuffer& buf) {
    ASSERT_GE(buf.Length(), 17u);
    uint8_t header[9];
    buf.CopyFirstNBytesIntoBuffer(9, header);
    Http2FrameHeader hdr = Http2FrameHeader::Parse(header);
    EXPECT_EQ(hdr.type, 7u);  // GOAWAY
  });
  teardown_step->Wait();
  call_destination->Clear();
  server_transport.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ServerTransportTest,
       TestHandshakePausedReadLoopWriteBackpressureTimesOut) {
  // Verifies that when a client omits SETTINGS ACK and pipelines enough
  // HEADERS frames to pause ReadLoop mid-drain while TCP write backpressure
  // stalls EndpointWrite(), WaitForSettingsTimeout is still armed and closes
  // the server transport after GRPC_ARG_SETTINGS_TIMEOUT.
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/false);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs()
          .Set(GRPC_ARG_SETTINGS_TIMEOUT, 100)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
              handshake_settings, Timestamp::Now()));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  SliceBuffer initial_read_buffer;
  // Buffer 33 pipelined HEADERS frames (32 triggers MaybePauseReadLoop() with
  // 1 frame still remaining) and no SETTINGS ACK.
  constexpr uint32_t kNumPipelinedStreams = 33;
  for (uint32_t i = 0; i < kNumPipelinedStreams; ++i) {
    EventEngineSlice hdr = helper_.SerializedHeaderFrame(
        std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
        /*stream_id=*/2 * i + 1, /*end_headers=*/true, /*end_stream=*/false);
    initial_read_buffer.Append(Slice(hdr.TakeCSlice()));
  }

  class StallingWriteController
      : public grpc_event_engine::experimental::BaseMockEndpointController {
   public:
    bool Read(absl::AnyInvocable<void(absl::Status)> on_read,
              grpc_event_engine::experimental::SliceBuffer* /*buffer*/,
              grpc_event_engine::experimental::EventEngine::Endpoint::ReadArgs
              /*args*/) override {
      pending_read_ = std::move(on_read);
      return false;
    }
    bool Write(absl::AnyInvocable<void(absl::Status)> on_writable,
               grpc_event_engine::experimental::SliceBuffer* /*data*/,
               grpc_event_engine::experimental::EventEngine::Endpoint::WriteArgs
               /*args*/) override {
      write_started_ = true;
      pending_write_ = std::move(on_writable);
      return false;
    }
    bool write_started() const { return write_started_; }
    void ClearPending() {
      pending_read_ = nullptr;
      pending_write_ = nullptr;
    }

   private:
    bool write_started_ = false;
    absl::AnyInvocable<void(absl::Status)> pending_read_;
    absl::AnyInvocable<void(absl::Status)> pending_write_;
  };
  auto controller = std::make_shared<StallingWriteController>();

  class CountingCallDestination : public UnstartedCallDestination {
   public:
    void StartCall(UnstartedCallHandler unstarted_call_handler) override {
      calls_.push_back(unstarted_call_handler.StartCall());
    }
    void Orphaned() override {}
    void Clear() { calls_.clear(); }

   private:
    std::vector<CallHandler> calls_;
  };
  auto call_destination = MakeRefCounted<CountingCallDestination>();

  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          controller),
      std::move(initial_read_buffer));
  Notification closed;
  OrphanablePtr<Http2ServerTransport> server_transport =
      MakeOrphanable<Http2ServerTransport>(
          std::move(promise_endpoint), std::move(channel_args), event_engine(),
          /*on_receive_settings=*/nullptr,
          /*on_close_callback=*/[&closed]() { closed.Notify(); });
  server_transport->SetCallDestination(call_destination);

  // Advance past both GRPC_ARG_SETTINGS_TIMEOUT (100ms) and
  // kGoawaySendTimeoutSeconds (5s) while the write remains stalled.
  event_engine()->TickForDuration(std::chrono::seconds(10));
  event_engine()->TickUntilIdle();
  EXPECT_TRUE(controller->write_started());
  EXPECT_TRUE(closed.HasBeenNotified());

  call_destination->Clear();
  server_transport.reset();
  controller->ClearPending();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ServerTransportTest,
       TestHandshakeBufferedPartialFrameStillTimesOut) {
  // Verifies that when the handshake read buffer ends in a partial frame
  // payload without a SETTINGS ACK and settings_sent_time + settings_timeout
  // has already elapsed, WaitForSettingsTimeout still fires instead of
  // blocking indefinitely on the network read.
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/false);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs()
          .Set(GRPC_ARG_SETTINGS_TIMEOUT, 100)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
              handshake_settings, Timestamp::Now() - Duration::Seconds(5)));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  SliceBuffer initial_read_buffer;
  // 9-byte SETTINGS frame header on stream 0 claiming length=12, followed by
  // only 6 bytes of payload (no SETTINGS ACK).
  std::string partial_frame("\x00\x00\x0c\x04\x00\x00\x00\x00\x00", 9);
  partial_frame.append(6, '\x00');
  initial_read_buffer.Append(Slice::FromCopiedString(partial_frame));

  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          endpoint()),
      std::move(initial_read_buffer));
  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  // Server sends initial SETTINGS ACK and GOAWAY(PROTOCOL_ERROR) for settings
  // timeout (either in separate writes or coalesced in one write depending on
  // party scheduling).
  bool saw_goaway = false;
  auto check_for_goaway = [&saw_goaway](SliceBuffer& buf) {
    if (absl::StrContains(buf.JoinIntoSlice().as_string_view(),
                          RFC9113::kSettingsTimeout)) {
      saw_goaway = true;
    }
  };
  step->ThenExpectWrite(check_for_goaway);
  Notification closed;

  OrphanablePtr<Http2ServerTransport> server_transport =
      MakeOrphanable<Http2ServerTransport>(
          std::move(promise_endpoint), std::move(channel_args), event_engine(),
          /*on_receive_settings=*/nullptr,
          /*on_close_callback=*/[&closed]() { closed.Notify(); });
  server_transport->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  step->Wait();
  if (!saw_goaway) {
    const std::shared_ptr<EventSequenceEndpoint::Step> goaway_step =
        endpoint()->NewStep();
    goaway_step->ThenExpectWrite(check_for_goaway);
    goaway_step->Wait();
  }
  EXPECT_TRUE(saw_goaway);
  event_engine()->TickUntilIdle();
  EXPECT_TRUE(closed.HasBeenNotified());
  server_transport.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ServerTransportTest,
       TestHandshakeBufferedPartialHeaderStillTimesOut) {
  // Verifies that when the handshake read buffer contains fewer than
  // kFrameHeaderSize bytes (< 9 bytes, so no SETTINGS ACK can be present),
  // WaitForSettingsTimeout still fires cleanly.
  ExecCtx ctx;
  Http2SettingsManager handshake_settings;
  InitLocalSettings(handshake_settings.mutable_local(), /*is_client=*/false);
  ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  ChannelArgs channel_args =
      GetChannelArgs()
          .Set(GRPC_ARG_SETTINGS_TIMEOUT, 100)
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, std::numeric_limits<int>::max())
          .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
              handshake_settings, Timestamp::Now() - Duration::Seconds(5)));

  endpoint()->promise_endpoint() = PromiseEndpoint();
  SliceBuffer initial_read_buffer;
  initial_read_buffer.Append(Slice::FromCopiedBuffer("\x00\x00\x00\x04", 4));

  PromiseEndpoint promise_endpoint(
      std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
          endpoint()),
      std::move(initial_read_buffer));
  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  bool saw_goaway = false;
  auto check_for_goaway = [&saw_goaway](SliceBuffer& buf) {
    if (absl::StrContains(buf.JoinIntoSlice().as_string_view(),
                          RFC9113::kSettingsTimeout)) {
      saw_goaway = true;
    }
  };
  step->ThenExpectWrite(check_for_goaway);
  Notification closed;

  OrphanablePtr<Http2ServerTransport> server_transport =
      MakeOrphanable<Http2ServerTransport>(
          std::move(promise_endpoint), std::move(channel_args), event_engine(),
          /*on_receive_settings=*/nullptr,
          /*on_close_callback=*/[&closed]() { closed.Notify(); });
  server_transport->SetCallDestination(
      MakeRefCounted<TestCallDestination>(this));
  step->Wait();
  if (!saw_goaway) {
    const std::shared_ptr<EventSequenceEndpoint::Step> goaway_step =
        endpoint()->NewStep();
    goaway_step->ThenExpectWrite(check_for_goaway);
    goaway_step->Wait();
  }
  EXPECT_TRUE(saw_goaway);
  event_engine()->TickUntilIdle();
  EXPECT_TRUE(closed.HasBeenNotified());
  server_transport.reset();
  event_engine()->TickUntilIdle();
}

TEST_F(Http2ServerTransportTest, PopulatesCallFinalInfoTransportStreamStats) {
  // Verifies that Http2ServerTransport populates SynchronizedCallFinalInfo's
  // transport_stream_stats (incoming bytes, outgoing bytes, and stream latency)
  // in the call Arena before CallSpine finalization runs on stream destruction.
  ExecCtx ctx;

  // Step 1: Initialize server transport with BDP disabled for deterministic
  // framing and exchange HTTP/2 settings.
  InitTransport(GetChannelArgs().Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  SpawnTransportLoopsAndExchangeSettings();

  // Step 2: Register a server stream handler that retains a reference to the
  // call's Arena, reads client initial metadata and one request message
  // (kString1), and replies with initial metadata, one response message
  // ("World!"), and trailing metadata.
  RefCountedPtr<Arena> call_arena;
  StrictMock<MockFunction<void()>> on_call_done;
  EXPECT_CALL(on_call_done, Call());

  AddStream([&call_arena, &on_call_done](CallHandler call_handler) {
    call_arena = call_handler.arena()->Ref();
    const bool registered = call_handler.OnDone(
        [&on_call_done](const bool /*cancelled*/) { on_call_done.Call(); });
    EXPECT_TRUE(registered);
    return [call_handler]() mutable {
      return TrySeq(
          call_handler.PullClientInitialMetadata(),
          [call_handler](ClientMetadataHandle /*metadata*/) mutable {
            return Map(call_handler.PullMessage(),
                       [](ClientToServerNextMessage message)
                           -> ValueOrFailure<MessageHandle> {
                         EXPECT_TRUE(message.ok());
                         EXPECT_TRUE(message.has_value());
                         if (!message.ok() || !message.has_value()) {
                           return Failure{};
                         }
                         EXPECT_EQ(message.value().payload()->JoinIntoString(),
                                   kString1);
                         return message.TakeValue();
                       });
          },
          [call_handler](MessageHandle /*request*/) mutable {
            return call_handler.PushServerInitialMetadata(
                ServerMetadataFromStatus(absl::OkStatus()));
          },
          [call_handler]() mutable {
            MessageHandle response = Arena::MakePooled<Message>(
                SliceBuffer(Slice::FromExternalString("World!")),
                /*flags=*/0u);
            return call_handler.PushMessage(std::move(response));
          },
          [call_handler]() mutable {
            return call_handler.PushServerTrailingMetadata(
                ServerMetadataFromStatus(absl::CancelledError()));
          });
    };
  });

  // Step 3: Client sends initial HEADERS and a half-closing DATA frame
  // containing kString1. Server responds with transport WINDOW_UPDATE
  // (stream_id=0), initial HEADERS, DATA ("World!"), trailing HEADERS, and
  // RST_STREAM(NO_ERROR).
  const std::shared_ptr<EventSequenceEndpoint::Step> step =
      endpoint()->NewStep();
  step->ThenPerformRead({
      helper_.SerializedHeaderFrame(
          std::string(kPathDemoServiceStep.begin(), kPathDemoServiceStep.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedDataFrame(std::string(kString1.begin(), kString1.end()),
                                  /*stream_id=*/1u, /*end_stream=*/true),
  });
  step->ThenExpectWrite({
      helper_.SerializedWindowUpdateFrame(
          /*stream_id=*/0u,
          /*increment=*/static_cast<uint32_t>(kGrpcHeaderSizeInBytes +
                                              kString1.size())),
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusOK.begin(), kGrpcStatusOK.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false),
      helper_.SerializedDataFrame("World!", /*stream_id=*/1u,
                                  /*end_stream=*/false),
      helper_.SerializedHeaderFrame(
          std::string(kGrpcStatusCancelled.begin(), kGrpcStatusCancelled.end()),
          /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/true),
      helper_.SerializedResetStreamFrame(
          /*stream_id=*/1u,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kNoError)),
  });
  step->Wait();

  // Step 4: Tear down the transport.
  const std::shared_ptr<EventSequenceEndpoint::Step> teardown_step =
      endpoint()->NewStep();
  AddTransportCloseExpectations(teardown_step.get(), /*last_stream_id=*/1u);
  teardown_step->Wait();

  // Step 5: Verify SynchronizedCallFinalInfo in the call Arena carries exact
  // incoming/outgoing data, framing, and header byte counts and finite latency
  // when ph2_server is enabled, and is not attached when disabled.
  ASSERT_NE(call_arena, nullptr);
  const SynchronizedCallFinalInfo* const final_info_ctx =
      call_arena->GetContext<SynchronizedCallFinalInfo>();
  if (IsPh2ServerEnabled() || IsPh2ClientServerEnabled()) {
    ASSERT_NE(final_info_ctx, nullptr);
    const grpc_call_final_info final_info = final_info_ctx->Snapshot();
    const grpc_transport_stream_stats& stream_stats =
        final_info.stats.transport_stream_stats;

    // Incoming: 1 HEADERS frame (9 framing + 26 header bytes) + 1 DATA frame
    // (9 frame header + 5 gRPC message prefix = 14 framing bytes, 16 data
    // bytes).
    EXPECT_EQ(stream_stats.incoming.data_bytes, kString1.size());
    EXPECT_EQ(stream_stats.incoming.framing_bytes,
              kFrameHeaderSize + kFrameHeaderSize + kGrpcHeaderSizeInBytes);
    EXPECT_EQ(stream_stats.incoming.header_bytes, kPathDemoServiceStep.size());

    // Outgoing: initial HEADERS (9 framing + 15 header bytes) + DATA (9 frame
    // header + 5 gRPC prefix = 14 framing bytes, 6 data bytes) + trailing
    // HEADERS (9 framing + 30 header bytes) + RST_STREAM (9 + 4 = 13 framing
    // bytes). Transport-level WINDOW_UPDATE (stream_id=0) is excluded from
    // stream stats.
    EXPECT_EQ(stream_stats.outgoing.data_bytes, 6u);
    EXPECT_EQ(
        stream_stats.outgoing.framing_bytes,
        (3u * kFrameHeaderSize) + kGrpcHeaderSizeInBytes + kRstStreamFrameSize);
    EXPECT_EQ(stream_stats.outgoing.header_bytes,
              kGrpcStatusOK.size() + kGrpcStatusCancelled.size());

    // Stream latency must be populated (not gpr_inf_future) and non-negative.
    EXPECT_NE(gpr_time_cmp(stream_stats.latency, gpr_inf_future(GPR_TIMESPAN)),
              0);
    EXPECT_GE(gpr_time_cmp(stream_stats.latency, gpr_time_0(GPR_TIMESPAN)), 0);

    // Final status and call latency must be populated from trailing metadata.
    EXPECT_EQ(final_info.final_status, GRPC_STATUS_CANCELLED);
    EXPECT_GE(gpr_time_cmp(final_info.stats.latency, gpr_time_0(GPR_TIMESPAN)),
              0);
  } else {
    EXPECT_EQ(final_info_ctx, nullptr);
  }
}

}  // namespace testing
}  // namespace http2
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  // Must call to create default EventEngine.
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

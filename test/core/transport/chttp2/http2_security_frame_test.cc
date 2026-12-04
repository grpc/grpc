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

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/slice.h>
#include <grpc/grpc.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/frame_security.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport_stats.h"
#include "src/core/ext/transport/chttp2/transport/security_frame.h"
#include "src/core/ext/transport/chttp2/transport/write_cycle.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/activity.h"
#include "src/core/lib/promise/context.h"
#include "src/core/lib/promise/inter_activity_latch.h"
#include "src/core/lib/promise/loop.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/party.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/seq.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/memory_quota.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/transport/transport_framing_endpoint_extension.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/notification.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "test/core/transport/util/mock_promise_endpoint.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace http2 {

namespace testing {

using ::grpc_event_engine::experimental::EventEngine;
using ::grpc_event_engine::experimental::GetDefaultEventEngine;

class MockTransportFramingEndpointExtension
    : public TransportFramingEndpointExtension {
 public:
  void SetSendFrameCallback(
      absl::AnyInvocable<void(SliceBuffer)> send_frame_callback) override {
    LOG(INFO) << "MockTransportFramingEndpointExtension::SetSendFrameCallback";
    send_frame_callback_ = std::move(send_frame_callback);
  }

  void TriggerSendFrameCallback(SliceBuffer data) {
    LOG(INFO)
        << "MockTransportFramingEndpointExtension::TriggerSendFrameCallback";
    GRPC_CHECK(send_frame_callback_ != nullptr);
    send_frame_callback_(std::move(data));
  }

  void ReceiveFrame(SliceBuffer payload) override {
    LOG(INFO) << "MockTransportFramingEndpointExtension::ReceiveFrame";
    last_received_payload_.Clear();
    last_received_payload_.Swap(&payload);
  }

  absl::AnyInvocable<void(SliceBuffer)> send_frame_callback_ = nullptr;
  SliceBuffer last_received_payload_;
};

class SimulatedTransport : public RefCounted<SimulatedTransport> {
 public:
  explicit SimulatedTransport(bool is_client)
      : security_frame_handler_(MakeRefCounted<SecurityFrameHandler>()),
        event_engine_(GetDefaultEventEngine()),
        transport_write_context_(is_client) {
    mock_extension_ =
        endpoint_.AddExtension<MockTransportFramingEndpointExtension>();
    EXPECT_TRUE(
        security_frame_handler_->Initialize(&endpoint_, event_engine_).is_set);
    transport_write_context_.StartWriteCycle();
    // Discard the connection preface
    MaybeFlushWriteBuffer();
  }
  void OnTransportClosed() {
    LOG(INFO) << "SimulatedTransport::OnTransportClosed";
    security_frame_handler_->OnTransportClosed();
  }

  ~SimulatedTransport() override {
    LOG(INFO) << "SimulatedTransport::~SimulatedTransport";
    OnTransportClosed();
  }

  auto SecurityFrameLoop() {
    return Loop([self = Ref()]() {
      LOG(INFO) << "SecurityFrameLoop: Loop";
      return Map(
          self->security_frame_handler_->WaitForSecurityFrameSending(),
          [self](Empty) -> LoopCtl<Empty> {
            if (self->security_frame_handler_->TriggerWriteSecurityFrame()
                    .terminate) {
              LOG(INFO) << "SecurityFrameLoop: No security frame to write, "
                           "ending loop.";
              return Empty{};
            }
            self->waker_.Wakeup();
            return Continue{};
          });
    });
  }

  absl::Status MaybeAppendSecurityFrame() {
    LOG(INFO) << "SimulatedTransport::MaybeAppendSecurityFrame";
    const uint32_t previous_length = output_buffer.Length();
    WriteCycle& write_cycle = transport_write_context_.GetWriteCycle();
    http2::FrameSender frame_sender = write_cycle.GetFrameSender();
    const absl::Status status =
        security_frame_handler_->MaybeAppendSecurityFrame(frame_sender);
    if (status.ok()) {
      if (write_cycle.CanSerializeRegularFrames()) {
        bool unused = false;
        SliceBuffer serialized = write_cycle.SerializeRegularFrames(
            {unused, http2_transport_stats_});
        output_buffer.Append(serialized);
      }
      EXPECT_GE(output_buffer.Length(), previous_length);
    } else {
      EXPECT_FALSE(write_cycle.CanSerializeRegularFrames());
    }
    return status;
  }

  void ProcessHttp2SecurityFrame(SliceBuffer&& payload) {
    LOG(INFO) << "SimulatedTransport::ProcessHttp2SecurityFrame";
    security_frame_handler_->ProcessPayload(std::move(payload));
  }

  void MaybeFlushWriteBuffer() {
    WriteCycle& write_cycle = transport_write_context_.GetWriteCycle();
    if (write_cycle.CanSerializeRegularFrames()) {
      bool unused = false;
      SliceBuffer serialized =
          write_cycle.SerializeRegularFrames({unused, http2_transport_stats_});
    }
  }

  SliceBuffer output_buffer;
  util::testing::MockEndpoint endpoint_;
  MockTransportFramingEndpointExtension* mock_extension_ = nullptr;
  RefCountedPtr<SecurityFrameHandler> security_frame_handler_;
  std::shared_ptr<EventEngine> event_engine_;
  Waker waker_;
  TransportWriteContext transport_write_context_;
  Http2TransportStats http2_transport_stats_{ChannelArgs()};
};

}  // namespace testing

class SecurityFrameHandlerTest : public ::testing::TestWithParam<bool> {
 public:
  SecurityFrameHandlerTest() {
    transport = MakeRefCounted<testing::SimulatedTransport>(
        /*is_client=*/GetParam());
  }

 protected:
  RefCountedPtr<testing::SimulatedTransport> transport;

  RefCountedPtr<Party> MakeParty(testing::SimulatedTransport* transport) {
    auto arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        transport->event_engine_.get());
    return Party::Make(std::move(arena));
  }

  WriteCycle& GetWriteCycle() {
    return transport->transport_write_context_.GetWriteCycle();
  }
};

TEST_P(SecurityFrameHandlerTest, SendFrameCallbackFactoryTest) {
  auto callback = transport->security_frame_handler_->SendFrameCallbackFactory(
      transport->event_engine_);

  Notification n;
  // Verify that it triggers the sending mechanism
  RefCountedPtr<Party> party = MakeParty(transport.get());
  party->Spawn(
      "VerifySending",
      Seq(transport->security_frame_handler_->WaitForSecurityFrameSending(),
          []() -> absl::Status { return absl::OkStatus(); }),
      [&n](absl::Status status) { n.Notify(); });

  SliceBuffer payload;
  payload.Append(Slice::FromCopiedString("test_data"));

  // Run the callback
  callback(std::move(payload));

  n.WaitForNotification();
  // Verify payload is received
  EXPECT_THAT(transport->security_frame_handler_->TestOnlyDebugString(),
              ::testing::HasSubstr("payload_length=9"));
}

TEST_P(SecurityFrameHandlerTest, ProcessPayloadTest) {
  ExecCtx exec_ctx;
  SliceBuffer payload1;
  payload1.Append(Slice::FromCopiedString("Hello"));
  transport->ProcessHttp2SecurityFrame(std::move(payload1));
  EXPECT_EQ(transport->mock_extension_->last_received_payload_.JoinIntoString(),
            "Hello");

  SliceBuffer payload2;
  payload2.Append(Slice::FromCopiedString("World"));
  transport->ProcessHttp2SecurityFrame(std::move(payload2));
  EXPECT_EQ(transport->mock_extension_->last_received_payload_.JoinIntoString(),
            "World");

  SliceBuffer payload3;
  payload3.Append(Slice::FromCopiedString("Hello"));
  transport->OnTransportClosed();
  transport->ProcessHttp2SecurityFrame(std::move(payload3));
  EXPECT_EQ(transport->mock_extension_->last_received_payload_.JoinIntoString(),
            "World");
}

TEST_P(SecurityFrameHandlerTest, OnTransportClosedPreventsSending) {
  ExecCtx exec_ctx;
  EXPECT_THAT(transport->security_frame_handler_->TestOnlyDebugString(),
              ::testing::HasSubstr("payload_length=0"));
  EXPECT_THAT(transport->security_frame_handler_->TestOnlyDebugString(),
              ::testing::HasSubstr("transport_closed_=false"));
  transport->OnTransportClosed();
  SliceBuffer payload;
  payload.Append(Slice::FromCopiedString("hello"));
  transport->mock_extension_->TriggerSendFrameCallback(std::move(payload));
  // Give event engine time to run
  absl::SleepFor(absl::Seconds(1));
  EXPECT_THAT(transport->security_frame_handler_->TestOnlyDebugString(),
              ::testing::HasSubstr("payload_length=0"));
  EXPECT_THAT(transport->security_frame_handler_->TestOnlyDebugString(),
              ::testing::HasSubstr("transport_closed_=true"));
}

TEST_P(SecurityFrameHandlerTest,
       MaybeAppendSecurityFrameDoesNothingIfNotScheduled) {
  ExecCtx exec_ctx;
  transport->output_buffer.Append(Slice::FromCopiedString("existing"));
  EXPECT_EQ(transport->security_frame_handler_->TestOnlySleepState(),
            SecurityFrameHandler::SleepState::kWaitingForFrame);
  // Must be a NOOP if in kWaitingForFrame state.
  EXPECT_TRUE(transport->MaybeAppendSecurityFrame().ok());
  EXPECT_EQ(transport->output_buffer.JoinIntoString(), "existing");
  EXPECT_EQ(transport->security_frame_handler_->TestOnlySleepState(),
            SecurityFrameHandler::SleepState::kWaitingForFrame);
  transport->OnTransportClosed();
  // Must be a NOOP if transport is closed.
  EXPECT_TRUE(transport->MaybeAppendSecurityFrame().ok());
  EXPECT_EQ(transport->output_buffer.JoinIntoString(), "existing");
  EXPECT_EQ(transport->security_frame_handler_->TestOnlySleepState(),
            SecurityFrameHandler::SleepState::kTransportClosed);
}

TEST_P(SecurityFrameHandlerTest, ExtensionNullTest) {
  // Check if member functions of SecurityFrameHandler are safe to call when
  // endpoint_extension_ is null.
  RefCountedPtr<SecurityFrameHandler> handler =
      MakeRefCounted<SecurityFrameHandler>();
  util::testing::MockEndpoint endpoint_without_extension;
  EXPECT_FALSE(
      handler->Initialize(&endpoint_without_extension, transport->event_engine_)
          .is_set);

  EXPECT_THAT(handler->TestOnlyDebugString(),
              ::testing::HasSubstr("endpoint_extension_=null"));
  EXPECT_EQ(handler->TestOnlySleepState(),
            SecurityFrameHandler::SleepState::kWaitingForFrame);

  SliceBuffer payload;
  payload.Append(Slice::FromCopiedString("test"));
  handler->ProcessPayload(std::move(payload));

  SliceBuffer outbuf;
  http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
  EXPECT_TRUE(handler->MaybeAppendSecurityFrame(frame_sender).ok());
  if (GetWriteCycle().CanSerializeRegularFrames()) {
    bool should_reset = false;
    outbuf.Append(GetWriteCycle().SerializeRegularFrames(
        {should_reset, transport->http2_transport_stats_}));
  }
  EXPECT_EQ(outbuf.Length(), 0);

  handler->OnTransportClosed();
}

TEST_P(SecurityFrameHandlerTest, MaybeAppendSecurityFrameWithPayload) {
  transport->output_buffer.Append(Slice::FromCopiedString("existing"));
  EXPECT_EQ(transport->security_frame_handler_->TestOnlySleepState(),
            SecurityFrameHandler::SleepState::kWaitingForFrame);

  RefCountedPtr<Party> party = MakeParty(transport.get());
  Notification n;
  party->Spawn(
      "AppendFrame",
      Seq(transport->security_frame_handler_->WaitForSecurityFrameSending(),
          [this]() {
            EXPECT_EQ(transport->security_frame_handler_->TestOnlySleepState(),
                      SecurityFrameHandler::SleepState::kWriteOneFrame);
            EXPECT_THAT(
                transport->security_frame_handler_->TestOnlyDebugString(),
                ::testing::HasSubstr("payload_length=5"));
            EXPECT_FALSE(
                transport->security_frame_handler_->TriggerWriteSecurityFrame()
                    .terminate);
            EXPECT_EQ(transport->security_frame_handler_->TestOnlySleepState(),
                      SecurityFrameHandler::SleepState::kScheduledWrite);
            EXPECT_THAT(
                transport->security_frame_handler_->TestOnlyDebugString(),
                ::testing::HasSubstr("payload_length=5"));
            EXPECT_TRUE(transport->MaybeAppendSecurityFrame().ok());
            EXPECT_EQ(transport->security_frame_handler_->TestOnlySleepState(),
                      SecurityFrameHandler::SleepState::kWaitingForFrame);
            EXPECT_THAT(
                transport->security_frame_handler_->TestOnlyDebugString(),
                ::testing::HasSubstr("payload_length=0"));

            // Check frame was appended.
            // A security frame has 9 bytes header:
            // 3 bytes length, 1 byte type (200), 1 byte flags (0), 4 bytes
            // stream_id (0) length should be 5 for "Hello".
            // 00 00 05 C8 00 00 00 00 00
            // The frame is serialized to output buffer.
            EXPECT_EQ(transport->output_buffer.Length(),
                      std::string("existing").length() + 9 + 5);
            SliceBuffer prefix;
            transport->output_buffer.MoveFirstNBytesIntoSliceBuffer(
                std::string("existing").length(), prefix);
            // Frame header: 5 bytes length, type=200, flags=0, stream=0
            uint8_t header_buf[9];
            transport->output_buffer.MoveFirstNBytesIntoBuffer(9, header_buf);
            Http2FrameHeader header = Http2FrameHeader::Parse(header_buf);
            EXPECT_EQ(header.length, 5);
            EXPECT_EQ(header.type, 200);
            EXPECT_EQ(header.flags, 0);
            EXPECT_EQ(header.stream_id, 0);
            EXPECT_EQ(transport->output_buffer.JoinIntoString(), "Hello");
            return Empty{};
          }),
      [&n](Empty) { n.Notify(); });

  // Send a frame to trigger payload.
  SliceBuffer payload;
  payload.Append(Slice::FromCopiedString("Hello"));
  transport->mock_extension_->TriggerSendFrameCallback(std::move(payload));

  n.WaitForNotification();
}

TEST_P(SecurityFrameHandlerTest, MaybeAppendSecurityFrameMaxSizeLimit) {
  // Verify outgoing SECURITY frames enforce GrpcErrors::kMaxSecurityFrameSize
  // (16 KB): an exact 16 KB payload is accepted and serialized, while a
  // 16 KB + 1 byte payload returns FailedPreconditionError, clears the pending
  // payload, resets state to kWaitingForFrame, and queues no frame.

  // Step 1: Verify an exact 16 KB payload is accepted and serialized.
  {
    const std::string max_payload(GrpcErrors::kMaxSecurityFrameSize, 'a');
    RefCountedPtr<Party> party = MakeParty(transport.get());
    Notification done;
    party->Spawn(
        "AppendMaxSizeFrame",
        Seq(transport->security_frame_handler_->WaitForSecurityFrameSending(),
            [this]() {
              EXPECT_FALSE(transport->security_frame_handler_
                               ->TriggerWriteSecurityFrame()
                               .terminate);
              EXPECT_TRUE(transport->MaybeAppendSecurityFrame().ok());
              EXPECT_EQ(
                  transport->security_frame_handler_->TestOnlySleepState(),
                  SecurityFrameHandler::SleepState::kWaitingForFrame);
              EXPECT_THAT(
                  transport->security_frame_handler_->TestOnlyDebugString(),
                  ::testing::HasSubstr("payload_length=0"));

              // Verify total serialized length and the 9-byte header's length
              // field (header fields and payload bytes are covered by
              // MaybeAppendSecurityFrameWithPayload).
              EXPECT_EQ(transport->output_buffer.Length(),
                        kFrameHeaderSize + GrpcErrors::kMaxSecurityFrameSize);
              uint8_t header_buf[kFrameHeaderSize];
              transport->output_buffer.MoveFirstNBytesIntoBuffer(
                  kFrameHeaderSize, header_buf);
              const Http2FrameHeader header =
                  Http2FrameHeader::Parse(header_buf);
              EXPECT_EQ(header.length, GrpcErrors::kMaxSecurityFrameSize);
              transport->output_buffer.Clear();
              return Empty{};
            }),
        [&done](Empty) { done.Notify(); });

    SliceBuffer payload;
    payload.Append(Slice::FromCopiedString(max_payload));
    transport->mock_extension_->TriggerSendFrameCallback(std::move(payload));
    done.WaitForNotification();
  }

  // Step 2: Verify a 16 KB + 1 byte payload is rejected without queuing a frame
  // and leaves the handler clean in kWaitingForFrame.
  {
    const std::string oversized_payload(GrpcErrors::kMaxSecurityFrameSize + 1u,
                                        'a');
    RefCountedPtr<Party> party = MakeParty(transport.get());
    Notification done;
    party->Spawn(
        "AppendOversizedFrame",
        Seq(transport->security_frame_handler_->WaitForSecurityFrameSending(),
            [this]() {
              EXPECT_FALSE(transport->security_frame_handler_
                               ->TriggerWriteSecurityFrame()
                               .terminate);
              const absl::Status status = transport->MaybeAppendSecurityFrame();
              EXPECT_EQ(status.code(), absl::StatusCode::kFailedPrecondition);
              EXPECT_EQ(
                  status.message(),
                  "gRPC Transport Error : Security frame is larger than the "
                  "maximum allowed size : 16384, Payload size : 16385");
              EXPECT_EQ(
                  transport->security_frame_handler_->TestOnlySleepState(),
                  SecurityFrameHandler::SleepState::kWaitingForFrame);
              EXPECT_THAT(
                  transport->security_frame_handler_->TestOnlyDebugString(),
                  ::testing::HasSubstr("payload_length=0"));
              EXPECT_EQ(transport->output_buffer.Length(), 0u);
              return Empty{};
            }),
        [&done](Empty) { done.Notify(); });

    SliceBuffer payload;
    payload.Append(Slice::FromCopiedString(oversized_payload));
    transport->mock_extension_->TriggerSendFrameCallback(std::move(payload));
    done.WaitForNotification();
  }
}

TEST_P(SecurityFrameHandlerTest, SimulatorTest) {
  EXPECT_EQ(transport->security_frame_handler_->TestOnlySleepState(),
            SecurityFrameHandler::SleepState::kWaitingForFrame);
  transport->output_buffer.Append(Slice::FromCopiedString("Init"));

  RefCountedPtr<Party> transport_party = MakeParty(transport.get());
  RefCountedPtr<Party> other_party = MakeParty(transport.get());
  InterActivityLatch<void> write_to_endpoint_key;
  Notification n1;

  LOG(INFO) << "SimulatorTest: Spawning SecurityFrameLoop";
  transport_party->Spawn("SecurityFrameLoop", transport->SecurityFrameLoop(),
                         [&n1](auto) {
                           LOG(INFO) << "SecurityFrameLoop: finished";
                           n1.Notify();
                         });

  LOG(INFO) << "SimulatorTest: Spawning TransportClose";
  transport_party->Spawn(
      "Transport",
      [&write_to_endpoint_key,
       self = transport->RefAsSubclass<testing::SimulatedTransport>()]() {
        EXPECT_EQ(self->security_frame_handler_->TestOnlySleepState(),
                  SecurityFrameHandler::SleepState::kWaitingForFrame);
        return TrySeq(
            [self]() -> Poll<Empty> {
              LOG(INFO) << "TransportClose: polling for kScheduledWrite";
              // Wait for SecurityFrameLoop
              if (self->security_frame_handler_->TestOnlySleepState() !=
                  SecurityFrameHandler::SleepState::kScheduledWrite) {
                LOG(INFO) << "TransportClose: waiting for kScheduledWrite";
                self->waker_ = GetContext<Activity>()->MakeNonOwningWaker();
                return Pending{};
              }
              LOG(INFO) << "TransportClose: got kScheduledWrite";
              return Empty{};
            },
            [&write_to_endpoint_key, self]() {
              LOG(INFO) << "Transport: MaybeAppendSecurityFrame";
              EXPECT_EQ(self->security_frame_handler_->TestOnlySleepState(),
                        SecurityFrameHandler::SleepState::kScheduledWrite);
              EXPECT_TRUE(self->MaybeAppendSecurityFrame().ok());
              EXPECT_EQ(self->security_frame_handler_->TestOnlySleepState(),
                        SecurityFrameHandler::SleepState::kWaitingForFrame);
              EXPECT_EQ(self->output_buffer.Length(), 4 + 9 + 5);
              self->output_buffer.Clear();
              write_to_endpoint_key.Set();
              LOG(INFO) << "Transport: MaybeAppendSecurityFrame Done";
            },
            [self]() -> Poll<Empty> {
              // Wait for SecurityFrameLoop
              if (self->security_frame_handler_->TestOnlySleepState() !=
                  SecurityFrameHandler::SleepState::kScheduledWrite) {
                self->waker_ = GetContext<Activity>()->MakeNonOwningWaker();
                return Pending{};
              }
              return Empty{};
            },
            [self]() {
              EXPECT_EQ(self->security_frame_handler_->TestOnlySleepState(),
                        SecurityFrameHandler::SleepState::kScheduledWrite);
              EXPECT_TRUE(self->MaybeAppendSecurityFrame().ok());
              EXPECT_EQ(self->security_frame_handler_->TestOnlySleepState(),
                        SecurityFrameHandler::SleepState::kWaitingForFrame);
              EXPECT_EQ(self->output_buffer.Length(), 9 + 5);
              self->output_buffer.Clear();
            },
            [self]() {
              LOG(INFO) << "Transport: Closing";
              self->OnTransportClosed();
              return Empty{};
            });
      },
      [](auto) { LOG(INFO) << "Transport: finished"; });
  LOG(INFO) << "SimulatorTest: Spawning SendSecurityFrame";
  other_party->Spawn(
      "SendSecurityFrame",
      [&write_to_endpoint_key,
       self = transport->RefAsSubclass<testing::SimulatedTransport>()]() {
        LOG(INFO) << "SendSecurityFrame: spawned";
        return TrySeq(
            [self]() -> Empty {
              SliceBuffer payload;
              payload.Append(Slice::FromCopiedString("Hello"));
              LOG(INFO) << "OtherParty: TriggerSendFrameCallback with 'Hello'";
              self->mock_extension_->TriggerSendFrameCallback(
                  std::move(payload));
              return Empty{};
            },
            [&write_to_endpoint_key]() {
              LOG(INFO) << "OtherParty: write_to_endpoint_key.Wait";
              return write_to_endpoint_key.Wait();
            },
            [self]() -> Empty {
              SliceBuffer payload;
              payload.Append(Slice::FromCopiedString("world"));
              LOG(INFO) << "OtherParty: TriggerSendFrameCallback with 'world'";
              self->mock_extension_->TriggerSendFrameCallback(
                  std::move(payload));
              return Empty{};
            });
      },
      [](auto) { LOG(INFO) << "SendSecurityFrame: finished"; });
  LOG(INFO) << "SimulatorTest: Waiting for SecurityFrameLoop to finish";
  n1.WaitForNotification();
  LOG(INFO) << "SimulatorTest: End";
}

INSTANTIATE_TEST_SUITE_P(IsClient, SecurityFrameHandlerTest, ::testing::Bool());

TEST(SecurityFrameParserTest, Chttp2SecurityFrame16KBLimits) {
  // Purpose: Verify that CHTTP2 security frame parser accepts frames up to
  // exactly 16KB and rejects frames exceeding 16KB.

  // Step 1: Verify exactly 16KB (16384 bytes) frame is accepted.
  grpc_chttp2_security_frame_parser parser_valid;
  const absl::Status status_valid =
      grpc_chttp2_security_frame_parser_begin_frame(&parser_valid, 16384u,
                                                    16384u);
  EXPECT_TRUE(status_valid.ok());

  // Step 2: Verify 16KB + 1 byte (16385 bytes) frame is rejected.
  grpc_chttp2_security_frame_parser parser_invalid;
  const absl::Status status_invalid =
      grpc_chttp2_security_frame_parser_begin_frame(&parser_invalid, 16385u,
                                                    16384u);
  EXPECT_FALSE(status_invalid.ok());
  EXPECT_THAT(status_invalid.message(),
              ::testing::HasSubstr(
                  "Security frame is larger than the maximum allowed size : "
                  "16384, Received size : 16385"));
}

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

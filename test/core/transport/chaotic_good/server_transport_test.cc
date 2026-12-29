// Copyright 2023 gRPC authors.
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

#include "src/core/ext/transport/chaotic_good/server_transport.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/memory_allocator.h>
#include <grpc/event_engine/slice.h>
#include <grpc/event_engine/slice_buffer.h>
#include <grpc/grpc.h>
#include <grpc/status.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "src/core/call/metadata_batch.h"
#include "src/core/ext/transport/chaotic_good/chaotic_good_frame.pb.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/iomgr/timer_manager.h"
#include "src/core/lib/promise/seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/memory_quota.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/slice/slice_internal.h"
#include "src/core/lib/transport/connectivity_state.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/tcp_tracer.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "test/core/event_engine/fuzzing_event_engine/fuzzing_event_engine.h"
#include "test/core/event_engine/fuzzing_event_engine/fuzzing_event_engine.pb.h"
#include "test/core/transport/chaotic_good/mock_frame_transport.h"
#include "test/core/transport/util/transport_test.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"

using testing::_;
using testing::MockFunction;
using testing::StrictMock;
using testing::WithArgs;

using EventEngineSlice = grpc_event_engine::experimental::Slice;
using grpc_core::util::testing::TransportTest;

namespace grpc_core {
namespace chaotic_good {
namespace testing {

ServerMetadataHandle TestInitialMetadata() {
  auto md = Arena::MakePooledForOverwrite<ServerMetadata>();
  md->Set(GrpcMessageMetadata(), Slice::FromStaticString("hello"));
  return md;
}

ServerMetadataHandle TestTrailingMetadata() {
  auto md = Arena::MakePooledForOverwrite<ServerMetadata>();
  md->Set(GrpcStatusMetadata(), GRPC_STATUS_OK);
  return md;
}

ChannelArgs MakeChannelArgs(
    std::shared_ptr<grpc_event_engine::experimental::EventEngine>
        event_engine) {
  return CoreConfiguration::Get()
      .channel_args_preconditioning()
      .PreconditionChannelArgs(nullptr)
      .SetObject<grpc_event_engine::experimental::EventEngine>(
          std::move(event_engine));
}

template <typename... PromiseEndpoints>
Config MakeConfig(const ChannelArgs& channel_args,
                  PromiseEndpoints... promise_endpoints) {
  Config config(channel_args);
  auto name_endpoint = [i = 0]() mutable { return absl::StrCat(++i); };
  std::vector<int> this_is_only_here_to_unpack_the_following_statement{
      (config.ServerAddPendingDataEndpoint(
           ImmediateConnection(name_endpoint(), std::move(promise_endpoints))),
       0)...};
  return config;
}

class MockCallDestination : public UnstartedCallDestination {
 public:
  MockCallDestination() : UnstartedCallDestination("MockCallDestination") {}
  ~MockCallDestination() override = default;
  MOCK_METHOD(void, Orphaned, (), (override));
  MOCK_METHOD(void, StartCall, (UnstartedCallHandler unstarted_call_handler),
              (override));
};

class MockServerConnectionFactory : public ServerConnectionFactory {
 public:
  MOCK_METHOD(PendingConnection, RequestDataConnection, (const ChannelArgs&),
              (override));
  void Orphaned() final {}
};

TEST_F(TransportTest, ReadAndWriteOneMessage) {
  auto owned_frame_transport =
      MakeOrphanable<MockFrameTransport>(event_engine());
  auto* frame_transport = owned_frame_transport.get();
  auto call_destination = MakeRefCounted<StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  auto channel_args = MakeChannelArgs(event_engine());
  auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
      channel_args, std::move(owned_frame_transport), MessageChunker(0, 1));
  StrictMock<MockFunction<void()>> on_done;
  EXPECT_CALL(*call_destination, StartCall(_))
      .WillOnce(WithArgs<0>([&on_done](
                                UnstartedCallHandler unstarted_call_handler) {
        EXPECT_EQ(unstarted_call_handler.UnprocessedClientInitialMetadata()
                      .get_pointer(HttpPathMetadata())
                      ->as_string_view(),
                  "/demo.Service/Step");
        auto handler = unstarted_call_handler.StartCall();
        handler.SpawnInfallible("test-io", [&on_done, handler]() mutable {
          return Seq(
              handler.PullClientInitialMetadata(),
              [](ValueOrFailure<ClientMetadataHandle> md) {
                EXPECT_TRUE(md.ok());
                EXPECT_EQ(md.value()
                              ->get_pointer(HttpPathMetadata())
                              ->as_string_view(),
                          "/demo.Service/Step");
              },
              [handler]() mutable { return handler.PullMessage(); },
              [](ClientToServerNextMessage msg) {
                EXPECT_TRUE(msg.ok());
                EXPECT_TRUE(msg.has_value());
                EXPECT_EQ(msg.value().payload()->JoinIntoString(), "12345678");
              },
              [handler]() mutable { return handler.PullMessage(); },
              [](ClientToServerNextMessage msg) {
                EXPECT_TRUE(msg.ok());
                EXPECT_FALSE(msg.has_value());
              },
              [handler]() mutable {
                return handler.PushServerInitialMetadata(TestInitialMetadata());
              },
              [handler]() mutable {
                return handler.PushMessage(Arena::MakePooled<Message>(
                    SliceBuffer(Slice::FromCopiedString("87654321")), 0));
              },
              [handler, &on_done]() mutable {
                handler.PushServerTrailingMetadata(TestTrailingMetadata());
                on_done.Call();
              });
        });
      }));
  transport->SetCallDestination(std::move(call_destination));
  frame_transport->ExpectWrite(
      MakeProtoFrame<ServerInitialMetadataFrame>(1, "message: \"hello\""));
  frame_transport->ExpectWrite(MakeMessageFrame(1, "87654321"));
  frame_transport->ExpectWrite(
      MakeProtoFrame<ServerTrailingMetadataFrame>(1, "status: 0"));
  EXPECT_CALL(on_done, Call());
  frame_transport->Read(MakeProtoFrame<ClientInitialMetadataFrame>(
      1, "path: '/demo.Service/Step'"));
  frame_transport->Read(MakeMessageFrame(1, "12345678"));
  frame_transport->Read(ClientEndOfStream(1));
  // Wait until ClientTransport's internal activities to finish.
  event_engine()->TickUntilIdle();
  transport.reset();
  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

class MockTcpCallTracer : public TcpCallTracer {
 public:
  MOCK_METHOD(void, RecordEvent,
              (grpc_event_engine::experimental::internal::WriteEvent,
               absl::Time, size_t, const std::vector<TcpEventMetric>&),
              (override));
};

class MockCallTracerInterface : public CallTracerInterface {
 public:
  MOCK_METHOD(void, RecordSendInitialMetadata, (grpc_metadata_batch*),
              (override));
  MOCK_METHOD(void, MutateSendInitialMetadata, (grpc_metadata_batch*),
              (override));
  MOCK_METHOD(void, RecordSendTrailingMetadata, (grpc_metadata_batch*),
              (override));
  MOCK_METHOD(void, MutateSendTrailingMetadata, (grpc_metadata_batch*),
              (override));
  MOCK_METHOD(void, RecordSendMessage, (const Message&), (override));
  MOCK_METHOD(void, RecordSendCompressedMessage, (const Message&), (override));
  MOCK_METHOD(void, RecordReceivedInitialMetadata, (grpc_metadata_batch*),
              (override));
  MOCK_METHOD(void, RecordReceivedMessage, (const Message&), (override));
  MOCK_METHOD(void, RecordReceivedDecompressedMessage, (const Message&),
              (override));
  MOCK_METHOD(void, RecordCancel, (grpc_error_handle), (override));
  MOCK_METHOD(void, RecordIncomingBytes, (const TransportByteSize&),
              (override));
  MOCK_METHOD(void, RecordOutgoingBytes, (const TransportByteSize&),
              (override));
  MOCK_METHOD(std::shared_ptr<TcpCallTracer>, StartNewTcpTrace, (), (override));
  MOCK_METHOD(void, RecordAnnotation, (absl::string_view), (override));
  MOCK_METHOD(void, RecordAnnotation, (const Annotation&), (override));
  MOCK_METHOD(std::string, TraceId, (), (override));
  MOCK_METHOD(std::string, SpanId, (), (override));
  MOCK_METHOD(bool, IsSampled, (), (override));
};

TEST_F(TransportTest, DeferTcpTracerInitialization) {
  auto owned_frame_transport =
      MakeOrphanable<MockFrameTransport>(event_engine());
  auto* frame_transport = owned_frame_transport.get();
  auto call_destination = MakeRefCounted<StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  auto channel_args = MakeChannelArgs(event_engine());
  auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
      channel_args, std::move(owned_frame_transport), MessageChunker(0, 1));

  std::optional<CallHandler> call_handler;
  EXPECT_CALL(*call_destination, StartCall(_))
      .WillOnce(WithArgs<0>(
          [&call_handler](UnstartedCallHandler unstarted_call_handler) {
            call_handler.emplace(unstarted_call_handler.StartCall());
          }));

  transport->SetCallDestination(std::move(call_destination));

  // Trigger call creation on server.
  frame_transport->Read(MakeProtoFrame<ClientInitialMetadataFrame>(
      1, "path: '/demo.Service/Step'"));

  // Now call_handler should be populated.
  ASSERT_TRUE(call_handler.has_value());

  auto mock_tracer_impl =
      std::make_unique<StrictMock<MockCallTracerInterface>>();
  auto mock_tcp_tracer = std::make_shared<StrictMock<MockTcpCallTracer>>();

  EXPECT_CALL(*mock_tracer_impl, IsSampled()).WillOnce(::testing::Return(true));
  EXPECT_CALL(*mock_tracer_impl, StartNewTcpTrace())
      .WillOnce(::testing::Return(mock_tcp_tracer));

  auto* call_tracer =
      call_handler->arena()->New<CallTracer>(mock_tracer_impl.get());

  // Expect writes.
  frame_transport->ExpectWrite(
      MakeProtoFrame<ServerInitialMetadataFrame>(1, "message: \"hello\""));
  frame_transport->ExpectWrite(
      MakeProtoFrame<ServerTrailingMetadataFrame>(1, "status: 0"));

  // Push server metadata to resolve the promise and trigger tracer usage.
  // Set the context immediately before pushing metadata, simulating the timing
  // of an inline filter that executes just prior to metadata transmission.
  call_handler->SpawnInfallible(
      "test-io", [handler = *call_handler, call_tracer]() mutable {
        handler.arena()->SetContext<CallTracer>(call_tracer);
        return Seq(
            [handler]() mutable {
              return handler.PushServerInitialMetadata(TestInitialMetadata());
            },
            [handler]() mutable {
              handler.PushServerTrailingMetadata(TestTrailingMetadata());
              return Empty{};
            });
      });

  event_engine()->TickUntilIdle();
  transport.reset();
  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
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

TEST_F(TransportTest, PerformOpDisconnectBeforeSetCallDestination) {
  auto owned_frame_transport =
      MakeOrphanable<MockFrameTransport>(event_engine());
  auto channel_args = MakeChannelArgs(event_engine());
  auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
      channel_args, std::move(owned_frame_transport), MessageChunker(0, 1));
  EXPECT_NE(transport->GetSocketNode(), nullptr);

  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->disconnect_with_error = absl::UnavailableError("early disconnect");
    transport->PerformOp(op);
  }
  EXPECT_EQ(transport->GetSocketNode(), nullptr);

  // SetCallDestination() after disconnect is a safe no-op and orphans the
  // destination.
  auto call_destination = MakeRefCounted<StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  transport->SetCallDestination(std::move(call_destination));

  // Starting a connectivity watch after disconnect notifies SHUTDOWN.
  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
    op->start_connectivity_watch =
        MakeOrphanable<RecordingConnectivityWatcher>(&states);
    transport->PerformOp(op);
  }
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);

  // Starting a watch with initial_state == SHUTDOWN does not notify.
  std::vector<std::pair<grpc_connectivity_state, absl::Status>> noop_states;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->start_connectivity_watch_state = GRPC_CHANNEL_SHUTDOWN;
    op->start_connectivity_watch =
        MakeOrphanable<RecordingConnectivityWatcher>(&noop_states);
    transport->PerformOp(op);
  }
  EXPECT_TRUE(noop_states.empty());

  transport.reset();
  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

TEST_F(TransportTest, PerformOpGoawayBeforeSetCallDestination) {
  auto owned_frame_transport =
      MakeOrphanable<MockFrameTransport>(event_engine());
  auto channel_args = MakeChannelArgs(event_engine());
  auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
      channel_args, std::move(owned_frame_transport), MessageChunker(0, 1));

  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->goaway_error = absl::UnavailableError("early goaway");
    transport->PerformOp(op);
  }

  auto call_destination = MakeRefCounted<StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  transport->SetCallDestination(std::move(call_destination));

  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
    op->start_connectivity_watch =
        MakeOrphanable<RecordingConnectivityWatcher>(&states);
    transport->PerformOp(op);
  }
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);

  transport.reset();
  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

TEST_F(TransportTest, ConnectivityWatchBeforeSetCallDestination) {
  // Case 1: pending watch notified on pre-start disconnect; stopped watch is
  // not notified.
  {
    auto owned_frame_transport =
        MakeOrphanable<MockFrameTransport>(event_engine());
    auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
        MakeChannelArgs(event_engine()), std::move(owned_frame_transport),
        MessageChunker(0, 1));
    std::vector<std::pair<grpc_connectivity_state, absl::Status>> kept_states;
    std::vector<std::pair<grpc_connectivity_state, absl::Status>>
        stopped_states;
    auto stopped_watcher =
        MakeOrphanable<RecordingConnectivityWatcher>(&stopped_states);
    auto* stopped_ptr = stopped_watcher.get();
    {
      ExecCtx exec_ctx;
      grpc_transport_op* op1 = grpc_make_transport_op(nullptr);
      op1->start_connectivity_watch_state = GRPC_CHANNEL_READY;
      op1->start_connectivity_watch =
          MakeOrphanable<RecordingConnectivityWatcher>(&kept_states);
      transport->PerformOp(op1);

      grpc_transport_op* op2 = grpc_make_transport_op(nullptr);
      op2->start_connectivity_watch_state = GRPC_CHANNEL_READY;
      op2->start_connectivity_watch = std::move(stopped_watcher);
      transport->PerformOp(op2);

      grpc_transport_op* op3 = grpc_make_transport_op(nullptr);
      op3->stop_connectivity_watch = stopped_ptr;
      transport->PerformOp(op3);
    }
    EXPECT_TRUE(kept_states.empty());
    EXPECT_TRUE(stopped_states.empty());
    {
      ExecCtx exec_ctx;
      transport.reset();
    }
    ASSERT_EQ(kept_states.size(), 1);
    EXPECT_EQ(kept_states[0].first, GRPC_CHANNEL_SHUTDOWN);
    EXPECT_TRUE(stopped_states.empty());
  }

  // Case 2: pending watch forwarded on SetCallDestination() and notified on
  // later Orphan().
  {
    auto owned_frame_transport =
        MakeOrphanable<MockFrameTransport>(event_engine());
    auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
        MakeChannelArgs(event_engine()), std::move(owned_frame_transport),
        MessageChunker(0, 1));
    std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
    {
      ExecCtx exec_ctx;
      grpc_transport_op* op = grpc_make_transport_op(nullptr);
      op->start_connectivity_watch_state = GRPC_CHANNEL_IDLE;
      op->start_connectivity_watch =
          MakeOrphanable<RecordingConnectivityWatcher>(&states);
      transport->PerformOp(op);
    }
    EXPECT_TRUE(states.empty());

    auto call_destination = MakeRefCounted<StrictMock<MockCallDestination>>();
    EXPECT_CALL(*call_destination, Orphaned()).Times(1);
    transport->SetCallDestination(std::move(call_destination));
    ASSERT_EQ(states.size(), 1);
    EXPECT_EQ(states[0].first, GRPC_CHANNEL_READY);

    transport.reset();
    event_engine()->TickUntilIdle();
    ASSERT_EQ(states.size(), 2);
    EXPECT_EQ(states[1].first, GRPC_CHANNEL_SHUTDOWN);
  }

  // Case 3: combined start_connectivity_watch + disconnect_with_error before
  // SetCallDestination().
  {
    auto owned_frame_transport =
        MakeOrphanable<MockFrameTransport>(event_engine());
    auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
        MakeChannelArgs(event_engine()), std::move(owned_frame_transport),
        MessageChunker(0, 1));
    std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
    {
      ExecCtx exec_ctx;
      grpc_transport_op* op = grpc_make_transport_op(nullptr);
      op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
      op->start_connectivity_watch =
          MakeOrphanable<RecordingConnectivityWatcher>(&states);
      op->disconnect_with_error = absl::UnavailableError("combined");
      transport->PerformOp(op);
    }
    ASSERT_EQ(states.size(), 1);
    EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);
    transport.reset();
  }

  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

TEST_F(TransportTest, ConnectivityWatchAfterOrphanNotifiesShutdown) {
  auto owned_frame_transport =
      MakeOrphanable<MockFrameTransport>(event_engine());
  auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
      MakeChannelArgs(event_engine()), std::move(owned_frame_transport),
      MessageChunker(0, 1));
  auto transport_ref = transport->RefAsSubclass<ChaoticGoodServerTransport>();
  transport.reset();  // Calls Orphan().

  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
    op->start_connectivity_watch =
        MakeOrphanable<RecordingConnectivityWatcher>(&states);
    transport_ref->PerformOp(op);
  }
  ASSERT_EQ(states.size(), 1);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);

  auto call_destination = MakeRefCounted<StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  transport_ref->SetCallDestination(std::move(call_destination));

  transport_ref.reset();
  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

TEST_F(TransportTest, PerformOpGoawaySkipsQueuedStartCall) {
  // Verifies that when two new streams are processed in one transport Party
  // turn (offloading stream 3's "server-write" onto EventEngine while running
  // stream 5 inline), if PerformOp(goaway_error) and Orphan() run before
  // EventEngine executes stream 3's queued closure, StartCall() is NOT invoked
  // for stream 3.
  auto owned_frame_transport =
      MakeOrphanable<MockFrameTransport>(event_engine());
  auto* frame_transport = owned_frame_transport.get();
  auto call_destination = MakeRefCounted<StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
      MakeChannelArgs(event_engine()), std::move(owned_frame_transport),
      MessageChunker(0, 1));
  transport->SetCallDestination(call_destination);

  std::vector<std::string> started_paths;
  frame_transport->ExpectWrite(
      MakeProtoFrame<ServerTrailingMetadataFrame>(1, "status: 0"));
  frame_transport->ExpectWrite(
      MakeProtoFrame<ServerTrailingMetadataFrame>(5, "status: 0"));
  EXPECT_CALL(*call_destination, StartCall(_))
      .Times(2)
      .WillRepeatedly([&](UnstartedCallHandler unstarted_call_handler) {
        auto path = std::string(
            unstarted_call_handler.UnprocessedClientInitialMetadata()
                .get_pointer(HttpPathMetadata())
                ->as_string_view());
        started_paths.push_back(path);
        auto handler = unstarted_call_handler.StartCall();
        handler.PushServerTrailingMetadata(TestTrailingMetadata());
        if (path == "/demo.Service/Stream1") {
          // Queue streams 3 and 5 while inside Stream1's Party turn so
          // StreamDispatch's Party processes both in one turn, offloading
          // stream 3's "server-write" onto EventEngine.
          frame_transport->Read(MakeProtoFrame<ClientInitialMetadataFrame>(
              3, "path: '/demo.Service/Stream3'"));
          frame_transport->Read(MakeProtoFrame<ClientInitialMetadataFrame>(
              5, "path: '/demo.Service/Stream5'"));
        }
      });

  {
    ExecCtx exec_ctx;
    frame_transport->Read(MakeProtoFrame<ClientInitialMetadataFrame>(
        1, "path: '/demo.Service/Stream1'"));
    grpc_transport_op* goaway_op = grpc_make_transport_op(nullptr);
    goaway_op->goaway_error = absl::UnavailableError("server shutdown");
    transport->PerformOp(goaway_op);
    transport.reset();
  }
  event_engine()->TickUntilIdle();
  EXPECT_THAT(started_paths, ::testing::ElementsAre("/demo.Service/Stream1",
                                                    "/demo.Service/Stream5"));
  event_engine()->UnsetGlobalHooks();
}

TEST_F(TransportTest,
       PerformOpGoawayDefersShutdownUntilInFlightStartCallReturns) {
  // Verifies that when PerformOp(goaway_error) runs while
  // call_destination_->StartCall() is in flight, GRPC_CHANNEL_SHUTDOWN is
  // deferred until StartCall() returns.
  auto owned_frame_transport =
      MakeOrphanable<MockFrameTransport>(event_engine());
  auto* frame_transport = owned_frame_transport.get();
  auto call_destination = MakeRefCounted<StrictMock<MockCallDestination>>();
  EXPECT_CALL(*call_destination, Orphaned()).Times(1);
  auto transport = MakeOrphanable<ChaoticGoodServerTransport>(
      MakeChannelArgs(event_engine()), std::move(owned_frame_transport),
      MessageChunker(0, 1));
  transport->SetCallDestination(call_destination);

  std::vector<std::pair<grpc_connectivity_state, absl::Status>> states;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* watch_op = grpc_make_transport_op(nullptr);
    watch_op->start_connectivity_watch_state = GRPC_CHANNEL_READY;
    watch_op->start_connectivity_watch =
        MakeOrphanable<RecordingConnectivityWatcher>(&states);
    transport->PerformOp(watch_op);
  }

  frame_transport->ExpectWrite(MakeProtoFrame<ServerTrailingMetadataFrame>(
      1, "status: 14 message: \"SERVER: server shutdown\""));
  bool start_call_ran = false;
  bool shutdown_during_start_call = false;
  std::optional<CallHandler> call_handler;
  EXPECT_CALL(*call_destination, StartCall(_))
      .WillOnce([&](UnstartedCallHandler unstarted_call_handler) {
        call_handler.emplace(unstarted_call_handler.StartCall());
        start_call_ran = true;
        grpc_transport_op* goaway_op = grpc_make_transport_op(nullptr);
        goaway_op->goaway_error = absl::UnavailableError("server shutdown");
        transport->PerformOp(goaway_op);
        shutdown_during_start_call = !states.empty();
      });

  {
    ExecCtx exec_ctx;
    frame_transport->Read(MakeProtoFrame<ClientInitialMetadataFrame>(
        1, "path: '/demo.Service/Step'"));
  }
  event_engine()->TickUntilIdle();

  EXPECT_TRUE(start_call_ran);
  EXPECT_FALSE(shutdown_during_start_call);
  ASSERT_EQ(states.size(), 1u);
  EXPECT_EQ(states[0].first, GRPC_CHANNEL_SHUTDOWN);

  call_handler.reset();
  {
    ExecCtx exec_ctx;
    transport.reset();
  }
  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

}  // namespace testing
}  // namespace chaotic_good
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  // Must call to create default EventEngine.
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

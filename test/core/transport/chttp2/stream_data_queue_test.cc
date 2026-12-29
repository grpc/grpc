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

#include "src/core/ext/transport/chttp2/transport/stream_data_queue.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/hpack_encoder.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport_stats.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/ext/transport/chttp2/transport/write_cycle.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/promise/if.h"
#include "src/core/lib/promise/latch.h"
#include "src/core/lib/promise/loop.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/party.h"
#include "src/core/lib/promise/sleep.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "test/core/transport/chttp2/http2_common_test_inputs.h"
#include "test/core/transport/util/transport_test.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/status.h"

namespace grpc_core {

namespace http2 {
namespace testing {

using ::testing::MockFunction;
using ::testing::StrictMock;
using util::testing::TransportTest;

namespace {
auto EnqueueAndCheckSuccess(http2::SimpleQueue<int>& queue, int data,
                            int tokens) {
  LOG(INFO) << "EnqueueAndCheckSuccess for data: " << data
            << " tokens: " << tokens;
  return Map(
      [&queue, data, tokens]() mutable { return queue.Enqueue(data, tokens); },
      [data, tokens](bool became_writable) {
        LOG(INFO) << "Enqueue done for data: " << data << " tokens: " << tokens
                  << " became_writable: " << became_writable;
      });
}

void DequeueAndCheckPending(http2::SimpleQueue<int>& queue,
                            bool allow_oversized_dequeue,
                            int allowed_dequeue_tokens) {
  LOG(INFO) << "DequeueAndCheckPending for allow_oversized_dequeue: "
            << allow_oversized_dequeue
            << " allowed_dequeue_tokens: " << allowed_dequeue_tokens;
  std::optional<int> result =
      queue.Dequeue(allowed_dequeue_tokens, allow_oversized_dequeue);
  EXPECT_FALSE(result.has_value());
}

void DequeueAndCheckSuccess(http2::SimpleQueue<int>& queue, int data,
                            bool allow_oversized_dequeue,
                            int allowed_dequeue_tokens) {
  LOG(INFO) << "DequeueAndCheckSuccess for data: " << data
            << " allow_oversized_dequeue: " << allow_oversized_dequeue
            << " allowed_dequeue_tokens: " << allowed_dequeue_tokens;
  std::optional<int> result =
      queue.Dequeue(allowed_dequeue_tokens, allow_oversized_dequeue);
  EXPECT_TRUE(result.has_value());

  LOG(INFO) << "Dequeue successful for data: " << data;
  EXPECT_EQ(result.value(), data);
}

bool DequeueAndCheck(http2::SimpleQueue<int>& queue, int data,
                     bool allow_oversized_dequeue, int allowed_dequeue_tokens) {
  LOG(INFO) << "DequeueAndCheck for data: " << data
            << " allow_oversized_dequeue: " << allow_oversized_dequeue
            << " allowed_dequeue_tokens: " << allowed_dequeue_tokens;
  std::optional<int> result =
      queue.Dequeue(allowed_dequeue_tokens, allow_oversized_dequeue);
  if (!result.has_value()) {
    LOG(INFO) << "Dequeue result is empty";
    return false;
  }

  LOG(INFO) << "Dequeue successful for data: " << data;
  EXPECT_EQ(result.value(), data);
  return true;
}
}  // namespace

class SimpleQueueTest : public TransportTest {
 protected:
  SimpleQueueTest() { InitParty(); }

  Party* GetParty() { return party_.get(); }
  Arena* GetArena() { return party_->arena(); }

  void InitParty() {
    auto party_arena = SimpleArenaAllocator(0)->MakeArena();
    party_arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine().get());
    party_ = Party::Make(std::move(party_arena));
  }

 private:
  RefCountedPtr<Party> party_;
};

////////////////////////////////////////////////////////////////////////////////
// Enqueue tests

TEST_F(SimpleQueueTest, EnqueueTest) {
  // Simple test that does a single enqueue.
  http2::SimpleQueue<int> queue(GetArena(), /*max_tokens=*/100);
  StrictMock<MockFunction<void(absl::Status)>> on_done;
  EXPECT_CALL(on_done, Call(absl::OkStatus()));

  GetParty()->Spawn("EnqueueTest",
                    EnqueueAndCheckSuccess(queue, /*data=*/1, /*tokens=*/10),
                    [&on_done](auto) {
                      LOG(INFO) << "Reached end of EnqueueTest";
                      on_done.Call(absl::OkStatus());
                    });

  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

TEST_F(SimpleQueueTest, EnqueueZeroTokensTest) {
  // Simple test that does a single enqueue with zero tokens.
  http2::SimpleQueue<int> queue(GetArena(), /*max_tokens=*/100);
  StrictMock<MockFunction<void(absl::Status)>> on_done;
  EXPECT_CALL(on_done, Call(absl::OkStatus()));

  GetParty()->Spawn("EnqueueTest",
                    EnqueueAndCheckSuccess(queue, /*data=*/1, /*tokens=*/0),
                    [&on_done](auto) {
                      LOG(INFO) << "Reached end of EnqueueTest";
                      on_done.Call(absl::OkStatus());
                    });

  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

TEST_F(SimpleQueueTest, MultipleEnqueueTest) {
  // Test multiple enqueues. All the enqueues for this test are immediate.
  http2::SimpleQueue<int> queue(GetArena(), /*max_tokens=*/100);
  StrictMock<MockFunction<void(absl::Status)>> on_done;
  EXPECT_CALL(on_done, Call(absl::OkStatus()));
  int count = 10;

  GetParty()->Spawn("EnqueueTest", Loop([&count, &queue, &on_done]() {
                      return If(
                          count > 0,
                          [&queue, &count] {
                            return Map(EnqueueAndCheckSuccess(queue, /*data=*/1,
                                                              /*tokens=*/10),
                                       [&count](auto) -> LoopCtl<StatusFlag> {
                                         count--;
                                         return Continue();
                                       });
                          },
                          [&on_done]() -> LoopCtl<StatusFlag> {
                            on_done.Call(absl::OkStatus());
                            return Success{};
                          });
                    }),
                    [](auto) { LOG(INFO) << "Reached end of EnqueueTest"; });

  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

////////////////////////////////////////////////////////////////////////////////
// Dequeue tests
TEST_F(SimpleQueueTest, DequeueEmptyQueueTest) {
  // Test to dequeue from an empty queue.
  http2::SimpleQueue<int> queue(GetArena(), /*max_tokens=*/100);

  std::optional<int> result = queue.Dequeue(/*allowed_dequeue_tokens=*/10,
                                            /*allow_oversized_dequeue=*/false);
  EXPECT_FALSE(result.has_value());
}

TEST_F(SimpleQueueTest, DequeueTest) {
  // Simple test to dequeue a single entry. This test waits for the enqueue to
  // complete before dequeuing. This test asserts the following:
  // 1. Both enqueue and dequeue are successful.
  // 2. The dequeue data is the same as the enqueue data.
  http2::SimpleQueue<int> queue(GetArena(), /*max_tokens=*/100);
  Latch<void> enqueue_done;
  StrictMock<MockFunction<void(absl::Status)>> on_enqueue_done;
  StrictMock<MockFunction<void(absl::Status)>> on_dequeue_done;
  EXPECT_CALL(on_enqueue_done, Call(absl::OkStatus()));
  EXPECT_CALL(on_dequeue_done, Call(absl::OkStatus()));

  GetParty()->Spawn("EnqueueTest",
                    EnqueueAndCheckSuccess(queue, /*data=*/1, /*tokens=*/10),
                    [&on_enqueue_done, &enqueue_done](auto) {
                      LOG(INFO) << "Reached end of EnqueueTest";
                      on_enqueue_done.Call(absl::OkStatus());
                      enqueue_done.Set();
                    });

  GetParty()->Spawn("DequeueTest",
                    Map(enqueue_done.Wait(),
                        [&queue, &on_dequeue_done](auto) {
                          DequeueAndCheckSuccess(
                              queue, /*data=*/1,
                              /*allow_oversized_dequeue=*/false,
                              /*allowed_dequeue_tokens=*/10);
                          on_dequeue_done.Call(absl::OkStatus());
                          EXPECT_TRUE(queue.IsEmpty());
                          return absl::OkStatus();
                        }),
                    [](auto) { LOG(INFO) << "Reached end of DequeueTest"; });

  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

TEST_F(SimpleQueueTest, DequeuePartialDequeueTest) {
  // Test to assert on different combinations of allow_oversized_dequeue.
  http2::SimpleQueue<int> queue(GetArena(), /*max_tokens=*/200);
  Latch<void> enqueue_done;
  StrictMock<MockFunction<void(absl::Status)>> on_enqueue_done;
  StrictMock<MockFunction<void(absl::Status)>> on_dequeue_done;
  EXPECT_CALL(on_enqueue_done, Call(absl::OkStatus()));
  EXPECT_CALL(on_dequeue_done, Call(absl::OkStatus()));

  GetParty()->Spawn(
      "EnqueueTest",
      TrySeq(EnqueueAndCheckSuccess(queue, /*data=*/1, /*tokens=*/99),
             EnqueueAndCheckSuccess(queue, /*data=*/2, /*tokens=*/100)),
      [&on_enqueue_done, &enqueue_done](auto) {
        LOG(INFO) << "Reached end of EnqueueTest";
        on_enqueue_done.Call(absl::OkStatus());
        enqueue_done.Set();
      });

  GetParty()->Spawn(
      "DequeueTest",
      TrySeq(enqueue_done.Wait(),
             [&queue] {
               DequeueAndCheckPending(queue,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/10);
               DequeueAndCheckSuccess(queue, /*data=*/1,
                                      /*allow_oversized_dequeue=*/true,
                                      /*allowed_dequeue_tokens=*/10);
               DequeueAndCheckSuccess(queue, /*data=*/2,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/100);
               // Empty Queue
               DequeueAndCheckPending(queue,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/10);
               DequeueAndCheckPending(queue,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/100);
               DequeueAndCheckPending(queue,
                                      /*allow_oversized_dequeue=*/true,
                                      /*allowed_dequeue_tokens=*/10);
               return absl::OkStatus();
             }),
      [&on_dequeue_done, &queue](auto) {
        LOG(INFO) << "Reached end of DequeueTest";
        on_dequeue_done.Call(absl::OkStatus());
        EXPECT_TRUE(queue.IsEmpty());
      });

  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

TEST_F(SimpleQueueTest, DequeueTokensTest) {
  // Test to assert different combinations of allowed_dequeue_tokens.
  http2::SimpleQueue<int> queue(GetArena(), /*max_tokens=*/200);
  Latch<void> enqueue_done;
  StrictMock<MockFunction<void(absl::Status)>> on_enqueue_done;
  StrictMock<MockFunction<void(absl::Status)>> on_dequeue_done;
  EXPECT_CALL(on_enqueue_done, Call(absl::OkStatus()));
  EXPECT_CALL(on_dequeue_done, Call(absl::OkStatus()));

  GetParty()->Spawn("EnqueueTest",
                    TrySeq(EnqueueAndCheckSuccess(queue, /*data=*/1,
                                                  /*tokens=*/100),
                           EnqueueAndCheckSuccess(queue, /*data=*/2,
                                                  /*tokens=*/99)),
                    [&on_enqueue_done, &enqueue_done](auto) {
                      LOG(INFO) << "Reached end of EnqueueTest";
                      on_enqueue_done.Call(absl::OkStatus());
                      enqueue_done.Set();
                    });

  GetParty()->Spawn(
      "DequeueTest",
      TrySeq(enqueue_done.Wait(),
             [&queue] {
               // 2 entries
               DequeueAndCheckPending(queue,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/10);
               DequeueAndCheckPending(queue,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/99);
               DequeueAndCheckSuccess(queue, /*data=*/1,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/100);

               // 1 entry
               DequeueAndCheckPending(queue,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/5);
               DequeueAndCheckSuccess(queue, /*data=*/2,
                                      /*allow_oversized_dequeue=*/false,
                                      /*allowed_dequeue_tokens=*/500);
               return absl::OkStatus();
             }),
      [&on_dequeue_done, &queue](auto) {
        LOG(INFO) << "Reached end of DequeueTest";
        on_dequeue_done.Call(absl::OkStatus());
        EXPECT_TRUE(queue.IsEmpty());
      });

  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
}

////////////////////////////////////////////////////////////////////////////////
// Enqueue and dequeue tests
TEST_F(SimpleQueueTest, BigMessageEnqueueDequeueTest) {
  // Tests that for a queue with current tokens consumed equal to 0, allows a
  // message to be enqueued even if the tokens are more than the max tokens.
  SimpleQueue<int> queue(GetArena(), /*max_tokens=*/100);
  StrictMock<MockFunction<void(absl::Status)>> on_done;
  StrictMock<MockFunction<void(absl::Status)>> on_dequeue_done;
  EXPECT_CALL(on_done, Call(absl::OkStatus()));
  EXPECT_CALL(on_dequeue_done, Call(absl::OkStatus()));
  int dequeue_count = 2;
  std::string execution_order;
  std::vector<int> expected_data = {1, 2};
  int expected_data_index = 0;

  GetParty()->Spawn("EnqueueTest",
                    TrySeq(
                        EnqueueAndCheckSuccess(queue, /*data=*/1, /*tokens=*/0),
                        [&queue, &execution_order] {
                          execution_order.push_back('1');
                          return EnqueueAndCheckSuccess(queue, /*data=*/2,
                                                        /*tokens=*/1000);
                        },
                        [&queue, &execution_order] {
                          execution_order.push_back('2');
                          return EnqueueAndCheckSuccess(queue, /*data=*/3,
                                                        /*tokens=*/10);
                        }),
                    [&on_done, &execution_order](auto) {
                      LOG(INFO) << "Reached end of EnqueueTest";
                      on_done.Call(absl::OkStatus());
                      execution_order.push_back('4');
                    });

  GetParty()->Spawn(
      "DequeueTest",
      Loop([&dequeue_count, &on_dequeue_done, &queue, &execution_order,
            &expected_data, &expected_data_index] {
        return If(
            DequeueAndCheck(queue, expected_data[expected_data_index++],
                            /*allow_oversized_dequeue=*/true,
                            /*allowed_dequeue_tokens=*/10),
            [&dequeue_count, &on_dequeue_done, &execution_order,
             &queue]() -> LoopCtl<absl::Status> {
              if (--dequeue_count == 0) {
                execution_order.push_back('3');
                on_dequeue_done.Call(absl::OkStatus());
                EXPECT_TRUE(queue.IsEmpty());
                return absl::OkStatus();
              } else {
                return Continue();
              }
            },
            [] {
              return Map(
                  Sleep(Duration::Seconds(1)),
                  [](auto) -> LoopCtl<absl::Status> { return Continue(); });
            });
      }),
      [](auto) { LOG(INFO) << "Reached end of DequeueTest"; });

  event_engine()->TickUntilIdle();
  event_engine()->UnsetGlobalHooks();
  EXPECT_STREQ(execution_order.c_str(), "1234");
}

////////////////////////////////////////////////////////////////////////////////
// Stream Data Queue Tests

namespace {
// Helper functions to create test data.
ClientMetadataHandle TestClientInitialMetadata() {
  ClientMetadataHandle md = Arena::MakePooledForOverwrite<ClientMetadata>();
  md->Set(HttpPathMetadata(), Slice::FromStaticString("/demo.Service/Step"));
  return md;
}

ServerMetadataHandle TestServerInitialMetadata() {
  ServerMetadataHandle md = Arena::MakePooledForOverwrite<ServerMetadata>();
  md->Set(HttpPathMetadata(), Slice::FromStaticString("/demo.Service/Step2"));
  return md;
}

ServerMetadataHandle TestServerTrailingMetadata() {
  ServerMetadataHandle md = Arena::MakePooledForOverwrite<ServerMetadata>();
  md->Set(HttpPathMetadata(), Slice::FromStaticString("/demo.Service/Step3"));
  return md;
}

MessageHandle TestMessage(SliceBuffer payload, const uint32_t flags) {
  return Arena::MakePooled<Message>(std::move(payload), flags);
}

class StreamDataQueueTest : public SimpleQueueTest,
                            public ::testing::WithParamInterface<bool> {
 public:
  StreamDataQueueTest() : transport_write_context_(GetParam()) {
    transport_write_context_.StartWriteCycle();
    // Discard the connection preface
    MaybeFlushWriteBuffer();
  }

 protected:
  template <typename MetadataHandle>
  void EnqueueInitialMetadataAndCheckSuccess(
      RefCountedPtr<StreamDataQueue<MetadataHandle>> queue,
      MetadataHandle&& metadata, const bool expected_writeable_state,
      const WritableStreamPriority expected_priority,
      DebugLocation whence = {}) {
    LOG(INFO) << "Enqueueing initial metadata from " << whence.file() << ":"
              << whence.line();
    auto result =
        queue->EnqueueInitialMetadata(std::forward<MetadataHandle>(metadata));

    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.value().became_writable, expected_writeable_state);
    EXPECT_EQ(result.value().priority, expected_priority);
    LOG(INFO) << "Enqueueing initial metadata success";
  }

  template <typename MetadataHandle>
  void EnqueueTrailingMetadataAndCheckSuccess(
      RefCountedPtr<StreamDataQueue<MetadataHandle>> queue,
      MetadataHandle&& metadata, const bool expected_writeable_state,
      const WritableStreamPriority expected_priority,
      DebugLocation whence = {}) {
    LOG(INFO) << "Enqueueing trailing metadata from " << whence.file() << ":"
              << whence.line();
    auto result =
        queue->EnqueueTrailingMetadata(std::forward<MetadataHandle>(metadata));

    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.value().became_writable, expected_writeable_state);
    EXPECT_EQ(result.value().priority, expected_priority);
    LOG(INFO) << "Enqueueing trailing metadata success";
  }

  template <typename MetadataHandle>
  void EnqueueMessageAndCheckSuccess(
      RefCountedPtr<StreamDataQueue<MetadataHandle>> queue,
      MessageHandle&& message, const bool expected_writeable_state,
      const WritableStreamPriority expected_priority,
      DebugLocation whence = {}) {
    LOG(INFO) << "Enqueueing message with tokens: "
              << message->payload()->Length()
              << " and flags: " << message->flags() << " from " << whence.file()
              << ":" << whence.line();
    auto promise = queue->EnqueueMessage(std::forward<MessageHandle>(message));
    auto result = promise();
    EXPECT_TRUE(result.ready());
    EXPECT_TRUE(result.value().ok());
    EXPECT_EQ(result.value().value().became_writable, expected_writeable_state);
    EXPECT_EQ(result.value().value().priority, expected_priority);
    LOG(INFO) << "Enqueueing message success";
  }

  template <typename MetadataHandle>
  void EnqueueResetStreamAndCheckSuccess(
      RefCountedPtr<StreamDataQueue<MetadataHandle>> queue,
      const bool expected_writeable_state,
      const WritableStreamPriority expected_priority,
      DebugLocation whence = {}) {
    LOG(INFO) << "Enqueueing reset stream from " << whence.file() << ":"
              << whence.line();
    auto result = queue->EnqueueResetStream(/*error_code=*/0);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.value().became_writable, expected_writeable_state);
    EXPECT_EQ(result.value().priority, expected_priority);
    LOG(INFO) << "Enqueueing reset stream success";
  }

  void EnqueueHalfClosedAndCheckSuccess(
      RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> queue,
      const bool expected_writeable_state,
      const WritableStreamPriority expected_priority,
      DebugLocation whence = {}) {
    LOG(INFO) << "Enqueueing half closed from " << whence.file() << ":"
              << whence.line();
    auto result = queue->EnqueueHalfClosed();

    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.value().became_writable, expected_writeable_state);
    EXPECT_EQ(result.value().priority, expected_priority);
    LOG(INFO) << "Enqueueing half closed success";
  }

  template <typename MetadataHandle>
  void DequeueAndCheckSuccess(
      RefCountedPtr<StreamDataQueue<MetadataHandle>> queue,
      std::vector<Http2Frame> expected_frames, HPackCompressor& encoder,
      const bool can_send_reset_stream, const uint8_t expected_flags,
      const uint32_t max_tokens, const uint32_t max_frame_length,
      const uint32_t flow_control_tokens_consumed, bool expected_writable_state,
      const uint32_t stream_fc_tokens = std::numeric_limits<uint32_t>::max(),
      const bool expected_is_next_frame_data = false,
      DebugLocation whence = {}) {
    LOG(INFO) << "Dequeuing from " << whence.file() << ":" << whence.line();
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    typename StreamDataQueue<MetadataHandle>::DequeueResult dequeue_result =
        queue->DequeueFrames(max_tokens, max_frame_length, stream_fc_tokens,
                             encoder, frame_sender, can_send_reset_stream);

    EXPECT_EQ(dequeue_result.flags, expected_flags);
    EXPECT_EQ(GetWriteCycle().GetRegularFrameCount(), expected_frames.size());
    EXPECT_EQ(dequeue_result.flow_control_tokens_consumed,
              flow_control_tokens_consumed);
    EXPECT_EQ(dequeue_result.is_writable, expected_writable_state);
    EXPECT_EQ(dequeue_result.is_next_frame_data, expected_is_next_frame_data);
    EXPECT_EQ(GetWriteCycle().GetUrgentFrameCount() +
                  GetWriteCycle().GetRegularFrameCount(),
              expected_frames.size());

    int count = 0;
    const auto& important_frames_vector =
        GetWriteCycle().TestOnlyUrgentFrames();
    for (; count < important_frames_vector.size(); ++count) {
      EXPECT_EQ((important_frames_vector[count]), (expected_frames[count]));
    }

    const auto& frames_vector = GetWriteCycle().TestOnlyRegularFrames();
    for (; count < frames_vector.size(); ++count) {
      EXPECT_EQ((frames_vector[count]), (expected_frames[count]));
    }
    MaybeFlushWriteBuffer();
  }

  template <typename MetadataHandle>
  void DequeueMessageAndCheckSuccess(
      RefCountedPtr<StreamDataQueue<MetadataHandle>> queue,
      std::vector<int> expected_frames_length, HPackCompressor& encoder,
      const uint8_t expected_flags, const bool expected_writable_state,
      const uint32_t max_tokens = 10u, const uint32_t max_frame_length = 10u,
      const bool can_send_reset_stream = true,
      const uint32_t flow_control_tokens_consumed = 0u,
      const uint32_t stream_fc_tokens = std::numeric_limits<uint32_t>::max(),
      const bool expected_is_next_frame_data = false,
      DebugLocation whence = {}) {
    LOG(INFO) << "Dequeuing message from " << whence.file() << ":"
              << whence.line();
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    typename StreamDataQueue<MetadataHandle>::DequeueResult frames =
        queue->DequeueFrames(max_tokens, max_frame_length, stream_fc_tokens,
                             encoder, frame_sender, can_send_reset_stream);

    EXPECT_EQ(frames.flags, expected_flags);
    EXPECT_EQ(GetWriteCycle().GetRegularFrameCount(),
              expected_frames_length.size());
    EXPECT_EQ(frames.flow_control_tokens_consumed,
              flow_control_tokens_consumed);
    EXPECT_EQ(frames.is_writable, expected_writable_state);
    EXPECT_EQ(frames.is_next_frame_data, expected_is_next_frame_data);
    EXPECT_EQ(GetWriteCycle().GetUrgentFrameCount() +
                  GetWriteCycle().GetRegularFrameCount(),
              expected_frames_length.size());
    int count = 0;

    const auto& frames_vector = GetWriteCycle().TestOnlyRegularFrames();
    for (; count < frames_vector.size(); ++count) {
      EXPECT_EQ(
          (std::get<Http2DataFrame>(frames_vector[count])).payload.Length(),
          (expected_frames_length[count]));
    }
    MaybeFlushWriteBuffer();
  }

 private:
  http2::WriteCycle& GetWriteCycle() {
    return transport_write_context_.GetWriteCycle();
  }
  void MaybeFlushWriteBuffer() {
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool unused;
      SliceBuffer discard = GetWriteCycle().SerializeRegularFrames(
          {unused, http2_transport_stats_});
    }
  }

  http2::TransportWriteContext transport_write_context_;
  http2::Http2TransportStats http2_transport_stats_{ChannelArgs()};
};

}  // namespace

constexpr bool kAllowTrueBinaryMetadataSetting = true;

////////////////////////////////////////////////////////////////////////////////
// Client Tests
TEST_P(StreamDataQueueTest, ClientEnqueueInitialMetadataTest) {
  // Simple test to enqueue initial metadata.
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
}

TEST_P(StreamDataQueueTest, ClientEnqueueMultipleMessagesTest) {
  // Test to enqueue multiple messages upto the queue size. This tests expects
  // that all the enqueue promises are resolved immediately.
  HPackCompressor encoder;
  constexpr int num_messages = 10;
  constexpr int message_size = 1;
  constexpr int queued_size =
      num_messages * (message_size + kGrpcHeaderSizeInBytes);
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(
          GetArena(),
          /*is_client=*/true, /*queue_size=*/queued_size);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  for (int count = 0; count < 10; ++count) {
    EnqueueMessageAndCheckSuccess(
        stream_data_queue,
        TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(message_size)),
                    0),
        /*expected_writeable_state=*/false,
        /*expected_priority=*/WritableStreamPriority::kDefault);
  }
}

TEST_P(StreamDataQueueTest, ClientEnqueueEndStreamTest) {
  // Test to enqueue initial Metadata, Message and Half Close. This asserts the
  // order of enqueue operations (initial metadata -> message -> half close).
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(1)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueHalfClosedAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);
}

TEST_P(StreamDataQueueTest, ClientEnqueueResetStreamTest) {
  // Test to assert that messages are optional and reset stream can be enqueued
  // after initial metadata.
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);
}

TEST_P(StreamDataQueueTest, ClientEnqueueAfterResetStreamTest) {
  // Test to assert that no more data can be enqueued after a reset stream.
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Enqueue message should fail.
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(1)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Enqueue half close should fail.
  EnqueueHalfClosedAndCheckSuccess(
      stream_data_queue, /*expected_writeable_state*/ false,
      /*expected_priority*/ WritableStreamPriority::kStreamClosed);

  // Enqueue reset stream should fail.
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Dequeue should return reset stream.
  const uint32_t max_frame_length = 50u;
  std::vector<Http2Frame> expected_frames;
  expected_frames.emplace_back(
      Http2RstStreamFrame{/*stream_id=*/1, /*error_code=*/0});
  DequeueAndCheckSuccess(stream_data_queue, std::move(expected_frames), encoder,
                         /*can_send_reset_stream=*/true,
                         /*expected_flags=*/
                         DequeueFlags::kResetStreamDequeued,
                         /*max_tokens=*/0u, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);

  DequeueAndCheckSuccess(stream_data_queue, std::vector<Http2Frame>(), encoder,
                         /*can_send_reset_stream=*/true, /*expected_flags=*/0,
                         /*max_tokens=*/0u, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientEmptyDequeueTest) {
  // Test to assert that dequeue returns empty frames when there is nothing to
  // dequeue.
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
  DequeueAndCheckSuccess(stream_data_queue,
                         /*expected_frames=*/std::vector<Http2Frame>(), encoder,
                         /*can_send_reset_stream=*/false,
                         /*expected_flags=*/0, /*max_tokens=*/10u,
                         /*max_frame_length=*/10u,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientDequeueMetadataSingleFrameTest) {
  // Test to enqueue and dequeue initial Metadata.
  HPackCompressor encoder;
  std::vector<Http2Frame> expected_frames;
  const uint32_t max_frame_length = kPathDemoServiceStep.size();
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  GetExpectedHeaderAndContinuationFrames(max_frame_length, expected_frames,
                                         kPathDemoServiceStep,
                                         /*end_stream=*/false);
  DequeueAndCheckSuccess(stream_data_queue, std::move(expected_frames), encoder,
                         /*can_send_reset_stream=*/false,
                         /*expected_flags=*/
                         DequeueFlags::kInitialMetadataDequeued,
                         /*max_tokens=*/10, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientDequeueFramesTest) {
  // Test to enqueue multiple messages and dequeue frames. This test also
  // asserts the following:
  // 1. Dequeue returns as much data as possible with max_tokens as the upper
  //    limit.
  // 2. max_frame_length is respected.
  HPackCompressor encoder;
  const uint32_t max_frame_length = 17u;
  std::vector<Http2Frame> expected_frames;
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  GetExpectedHeaderAndContinuationFrames(max_frame_length, expected_frames,
                                         kPathDemoServiceStep,
                                         /*end_stream=*/false);
  DequeueAndCheckSuccess(stream_data_queue, std::move(expected_frames), encoder,
                         /*can_send_reset_stream=*/false,
                         /*expected_flags=*/
                         DequeueFlags::kInitialMetadataDequeued,
                         /*max_tokens=*/10,
                         /*max_frame_length=*/max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);

  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(50)), 0),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  DequeueMessageAndCheckSuccess(
      stream_data_queue,
      /*expected_frames_length=*/{10, 10, 10, 10, 10}, encoder,
      /*expected_flags=*/
      DequeueFlags::kMessageDequeued,
      /*expected_writable_state=*/true,
      /*max_tokens=*/50,
      /*max_frame_length=*/10,
      /*can_send_reset_stream=*/true,
      /*flow_control_tokens_consumed=*/50u,
      /*stream_fc_tokens=*/std::numeric_limits<uint32_t>::max(),
      /*expected_is_next_frame_data=*/true);
  DequeueMessageAndCheckSuccess(stream_data_queue,
                                /*expected_frames_length=*/{5}, encoder,
                                /*expected_flags=*/
                                DequeueFlags::kMessageDequeued,
                                /*expected_writable_state=*/false,
                                /*max_tokens=*/50,
                                /*max_frame_length=*/10,
                                /*can_send_reset_stream=*/true,
                                /*flow_control_tokens_consumed=*/5u);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());

  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(50)), 0),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  DequeueMessageAndCheckSuccess(
      stream_data_queue,
      /*expected_frames_length=*/{15, 10}, encoder,
      /*expected_flags=*/
      DequeueFlags::kMessageDequeued,
      /*expected_writable_state=*/true,
      /*max_tokens=*/25,
      /*max_frame_length=*/15,
      /*can_send_reset_stream=*/true,
      /*flow_control_tokens_consumed=*/25u,
      /*stream_fc_tokens=*/std::numeric_limits<uint32_t>::max(),
      /*expected_is_next_frame_data=*/true);
  DequeueMessageAndCheckSuccess(
      stream_data_queue,
      /*expected_frames_length=*/{15, 10}, encoder,
      /*expected_flags=*/
      DequeueFlags::kMessageDequeued,
      /*expected_writable_state=*/true,
      /*max_tokens=*/25,
      /*max_frame_length=*/15,
      /*can_send_reset_stream=*/true,
      /*flow_control_tokens_consumed=*/25u,
      /*stream_fc_tokens=*/std::numeric_limits<uint32_t>::max(),
      /*expected_is_next_frame_data=*/true);
  DequeueMessageAndCheckSuccess(stream_data_queue,
                                /*expected_frames_length=*/{5}, encoder,
                                /*expected_flags=*/
                                DequeueFlags::kMessageDequeued,
                                /*expected_writable_state=*/false,
                                /*max_tokens=*/25,
                                /*max_frame_length=*/15,
                                /*can_send_reset_stream=*/true,
                                /*flow_control_tokens_consumed=*/5u);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientEnqueueDequeueFlowTest) {
  // Test to enqueue and dequeue all the valid frames for a client.
  HPackCompressor encoder;
  const uint32_t max_frame_length = 8u;
  std::vector<Http2Frame> expected_initial_metadata_frames;
  std::vector<int> expected_frames_length = {6};
  std::vector<Http2Frame> expected_close_frames;
  SliceBuffer expected_payload;
  AppendGrpcHeaderToSliceBuffer(expected_payload, /*flags=*/0, /*length=*/1);
  expected_payload.Append(Slice::ZeroContentsWithLength(1));
  expected_close_frames.emplace_back(
      Http2DataFrame{/*stream_id=*/1,
                     /*end_stream=*/true,
                     /*payload=*/std::move(expected_payload)});

  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(1)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueHalfClosedAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Dequeue Initial Metadata
  GetExpectedHeaderAndContinuationFrames(
      max_frame_length, expected_initial_metadata_frames, kPathDemoServiceStep,
      /*end_stream=*/false);
  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_initial_metadata_frames), encoder,
      /*can_send_reset_stream=*/false,
      /*expected_flags=*/
      DequeueFlags::kInitialMetadataDequeued,
      /*max_tokens=*/0u, max_frame_length,
      /*flow_control_tokens_consumed=*/0u, /*expected_writable_state=*/true,
      /*stream_fc_tokens=*/std::numeric_limits<uint32_t>::max(),
      /*expected_is_next_frame_data=*/true);

  // Dequeue Message and Half Close
  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_close_frames), encoder,
      /*can_send_reset_stream=*/true, /*expected_flags=*/
      (DequeueFlags::kHalfCloseDequeued | DequeueFlags::kMessageDequeued),
      /*max_tokens=*/6u, max_frame_length, /*flow_control_tokens_consumed=*/6u,
      /*expected_writable_state=*/false);

  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);
  expected_close_frames.clear();
  expected_close_frames.emplace_back(
      Http2RstStreamFrame{/*stream_id=*/1, /*error_code=*/0});
  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_close_frames), encoder,
      /*can_send_reset_stream=*/true, /*expected_flags=*/
      DequeueFlags::kResetStreamDequeued,
      /*max_tokens=*/6, max_frame_length, /*flow_control_tokens_consumed=*/0u,
      /*expected_writable_state=*/false);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientMergeEndOfStreamWithMessageTest) {
  // Test that half-closed merges with a Message in the same session.
  const uint32_t max_frame_length = 100u;
  HPackCompressor encoder;
  auto stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(
          GetArena(), /*is_client=*/true, /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);

  // Cycle 1: Dequeue Initial Metadata alone.
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  std::vector<Http2Frame> expected_frames;
  GetExpectedHeaderAndContinuationFrames(max_frame_length, expected_frames,
                                         kPathDemoServiceStep,
                                         /*end_stream=*/false);

  DequeueAndCheckSuccess(stream_data_queue, std::move(expected_frames), encoder,
                         /*can_send_reset_stream=*/true,
                         /*expected_flags=*/
                         DequeueFlags::kInitialMetadataDequeued,
                         /*max_tokens=*/100u, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);

  // Cycle 2: Enqueue Message and HalfClosed.
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::FromExternalString("Hello!")), 0),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  EnqueueHalfClosedAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  SliceBuffer expected_payload;
  AppendGrpcHeaderToSliceBuffer(expected_payload, /*flags=*/0, /*length=*/6);
  expected_payload.Append(Slice::FromExternalString("Hello!"));
  expected_frames.clear();
  expected_frames.emplace_back(
      Http2DataFrame{/*stream_id=*/1,
                     /*end_stream=*/true,
                     /*payload=*/std::move(expected_payload)});

  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_frames), encoder,
      /*can_send_reset_stream=*/true,
      /*expected_flags=*/
      DequeueFlags::kHalfCloseDequeued | DequeueFlags::kMessageDequeued,
      /*max_tokens=*/100u, max_frame_length,
      /*flow_control_tokens_consumed=*/11u,
      /*expected_writable_state=*/false);

  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientStandaloneEndOfStreamTest) {
  // Test that if no other frames are appended in the session, a standalone
  // Close frame is sent.
  const uint32_t max_frame_length = 100u;
  HPackCompressor encoder;
  auto stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);

  // Session 1: Dequeue Initial Metadata.
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  std::vector<Http2Frame> expected_frames;
  GetExpectedHeaderAndContinuationFrames(max_frame_length, expected_frames,
                                         kPathDemoServiceStep,
                                         /*end_stream=*/false);

  DequeueAndCheckSuccess(stream_data_queue, std::move(expected_frames), encoder,
                         /*can_send_reset_stream=*/true,
                         /*expected_flags=*/
                         DequeueFlags::kInitialMetadataDequeued,
                         /*max_tokens=*/100u, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);

  // Session 2: Dequeue HalfClosed. No other frames in this session.
  EnqueueHalfClosedAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  expected_frames.clear();
  expected_frames.emplace_back(Http2DataFrame{/*stream_id=*/1,
                                              /*end_stream=*/true,
                                              SliceBuffer()});

  DequeueAndCheckSuccess(stream_data_queue, std::move(expected_frames), encoder,
                         /*can_send_reset_stream=*/true,
                         /*expected_flags=*/
                         DequeueFlags::kHalfCloseDequeued,
                         /*max_tokens=*/100u, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);

  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientDequeueResetStreamTest) {
  // Test to enqueue and dequeue all the valid frames for a client.
  HPackCompressor encoder;
  const uint32_t max_frame_length = 8u;
  std::vector<Http2Frame> empty_frames;

  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(1)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueHalfClosedAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Empty dequeue call
  DequeueAndCheckSuccess(stream_data_queue, std::move(empty_frames), encoder,
                         /*can_send_reset_stream=*/false, /*expected_flags=*/0,
                         /*max_tokens=*/6, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientEnqueueBigMessageResetStreamTest) {
  HPackCompressor encoder;
  constexpr uint32_t max_frame_length = std::numeric_limits<uint32_t>::max();
  std::vector<Http2Frame> expected_initial_metadata_frames;
  std::vector<Http2Frame> expected_frames;
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);

  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  // Dequeue Initial Metadata
  GetExpectedHeaderAndContinuationFrames(
      max_frame_length, expected_initial_metadata_frames, kPathDemoServiceStep,
      /*end_stream=*/false);
  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_initial_metadata_frames), encoder,
      /*can_send_reset_stream=*/false,
      /*expected_flags=*/
      DequeueFlags::kInitialMetadataDequeued,
      /*max_tokens=*/0u, max_frame_length, /*flow_control_tokens_consumed=*/0u,
      /*expected_writable_state=*/false);

  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(10)), 0),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  DequeueMessageAndCheckSuccess(
      stream_data_queue,
      /*expected_frames_length=*/{6}, encoder,
      /*expected_flags=*/
      DequeueFlags::kMessageDequeued,
      /*expected_writable_state=*/true,
      /*max_tokens=*/6, max_frame_length,
      /*can_send_reset_stream=*/true,
      /*flow_control_tokens_consumed=*/6u,
      /*stream_fc_tokens=*/std::numeric_limits<uint32_t>::max(),
      /*expected_is_next_frame_data=*/true);
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  expected_frames.emplace_back(
      Http2RstStreamFrame{/*stream_id=*/1, /*error_code=*/0});
  DequeueAndCheckSuccess(stream_data_queue, std::move(expected_frames), encoder,
                         /*can_send_reset_stream=*/true, /*expected_flags=*/
                         DequeueFlags::kResetStreamDequeued,
                         /*max_tokens=*/6, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ClientWritableStateTest) {
  HPackCompressor encoder;
  constexpr uint32_t message_size = 10u;
  uint32_t available_stream_fc_tokens = message_size + /*GRPC_HEADER=*/5u;
  constexpr uint32_t dequeue_size_1 = 6u;
  constexpr uint32_t dequeue_size_2 = 9u;
  constexpr uint32_t max_frame_length = std::numeric_limits<uint32_t>::max();
  std::vector<Http2Frame> expected_initial_metadata_frames;
  std::vector<Http2Frame> expected_frames;
  RefCountedPtr<StreamDataQueue<ClientMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ClientMetadataHandle>>(GetArena(),
                                                            /*is_client=*/true,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);

  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestClientInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  // Dequeue Initial Metadata
  GetExpectedHeaderAndContinuationFrames(
      max_frame_length, expected_initial_metadata_frames, kPathDemoServiceStep,
      /*end_stream=*/false);
  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_initial_metadata_frames), encoder,
      /*can_send_reset_stream=*/false,
      /*expected_flags=*/
      DequeueFlags::kInitialMetadataDequeued,
      /*max_tokens=*/0u, max_frame_length, /*flow_control_tokens_consumed=*/0u,
      /*expected_writable_state=*/false);

  // Enqueue message and dequeue message in two cycles. Writable state should be
  // true after first cycle and false after second cycle.
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(message_size)), 0),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  DequeueMessageAndCheckSuccess(stream_data_queue,
                                /*expected_frames_length=*/{dequeue_size_1},
                                encoder,
                                /*expected_flags=*/
                                DequeueFlags::kMessageDequeued,
                                /*expected_writable_state=*/true,
                                /*max_tokens=*/dequeue_size_1, max_frame_length,
                                /*can_send_reset_stream=*/true,
                                /*flow_control_tokens_consumed=*/dequeue_size_1,
                                /*stream_fc_tokens=*/available_stream_fc_tokens,
                                /*expected_is_next_frame_data=*/true);
  available_stream_fc_tokens -= dequeue_size_1;
  DequeueMessageAndCheckSuccess(
      stream_data_queue,
      /*expected_frames_length=*/{dequeue_size_2}, encoder,
      /*expected_flags=*/
      DequeueFlags::kMessageDequeued,
      /*expected_writable_state=*/false,
      /*max_tokens=*/dequeue_size_2 + 1u, max_frame_length,
      /*can_send_reset_stream=*/true,
      /*flow_control_tokens_consumed=*/dequeue_size_2,
      /*stream_fc_tokens=*/available_stream_fc_tokens);
  available_stream_fc_tokens -= dequeue_size_2;

  // The following sequence is executed twice:
  // 1. Enqueue a message.
  // 2. Dequeue part of the message until stream flow control is exhausted.
  //    The stream should become non-writable.
  // 3. Signal a flow control update.
  // 4. Dequeue the rest of the message.
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(10)), 0),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  available_stream_fc_tokens = 6u;
  DequeueMessageAndCheckSuccess(stream_data_queue,
                                /*expected_frames_length=*/{dequeue_size_1},
                                encoder,
                                /*expected_flags=*/
                                DequeueFlags::kMessageDequeued,
                                /*expected_writable_state=*/false,
                                /*max_tokens=*/dequeue_size_1, max_frame_length,
                                /*can_send_reset_stream=*/true,
                                /*flow_control_tokens_consumed=*/dequeue_size_1,
                                /*stream_fc_tokens=*/available_stream_fc_tokens,
                                /*expected_is_next_frame_data=*/true);
  available_stream_fc_tokens -= dequeue_size_1;
  stream_data_queue->ReceivedFlowControlWindowUpdate(
      /*stream_fc_tokens=*/10u);
  available_stream_fc_tokens += 10;
  // Stream flow control tokens available but no more messages to dequeue.
  DequeueMessageAndCheckSuccess(
      stream_data_queue,
      /*expected_frames_length=*/{dequeue_size_2}, encoder,
      /*expected_flags=*/
      DequeueFlags::kMessageDequeued,
      /*expected_writable_state=*/false,
      /*max_tokens=*/dequeue_size_2, max_frame_length,
      /*can_send_reset_stream=*/true,
      /*flow_control_tokens_consumed=*/dequeue_size_2,
      /*stream_fc_tokens=*/available_stream_fc_tokens);
  available_stream_fc_tokens -= dequeue_size_2;
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(10)), 0),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  DequeueMessageAndCheckSuccess(stream_data_queue,
                                /*expected_frames_length=*/{1}, encoder,
                                /*expected_flags=*/
                                DequeueFlags::kMessageDequeued,
                                /*expected_writable_state=*/false,
                                /*max_tokens=*/1, max_frame_length,
                                /*can_send_reset_stream=*/true,
                                /*flow_control_tokens_consumed=*/1u,
                                /*stream_fc_tokens=*/available_stream_fc_tokens,
                                /*expected_is_next_frame_data=*/true);
  available_stream_fc_tokens -= 1;

  stream_data_queue->ReceivedFlowControlWindowUpdate(
      /*stream_fc_tokens=*/100u);
  available_stream_fc_tokens += 100;
  DequeueMessageAndCheckSuccess(
      stream_data_queue,
      /*expected_frames_length=*/{14}, encoder,
      /*expected_flags=*/
      DequeueFlags::kMessageDequeued,
      /*expected_writable_state=*/false,
      /*max_tokens=*/14, max_frame_length,
      /*can_send_reset_stream=*/true,
      /*flow_control_tokens_consumed=*/14u,
      /*stream_fc_tokens=*/available_stream_fc_tokens);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

////////////////////////////////////////////////////////////////////////////////
// Server Tests
TEST_P(StreamDataQueueTest, ServerEnqueueInitialMetadataTest) {
  // Simple test to enqueue initial metadata.
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(GetArena(),
                                                            /*is_client=*/false,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
}

TEST_P(StreamDataQueueTest, ServerEnqueueMultipleMessagesTest) {
  // Test to enqueue multiple messages upto the queue size. This tests expects
  // that all the enqueue promises are resolved immediately.
  HPackCompressor encoder;
  constexpr int num_messages = 10;
  constexpr int message_size = 1;
  constexpr int queued_size =
      num_messages * (message_size + kGrpcHeaderSizeInBytes);
  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(
          GetArena(),
          /*is_client=*/false, /*queue_size=*/queued_size);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  for (int count = 0; count < 10; ++count) {
    EnqueueMessageAndCheckSuccess(
        stream_data_queue,
        TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(message_size)),
                    0),
        /*expected_writeable_state=*/false,
        /*expected_priority=*/WritableStreamPriority::kDefault);
  }
}

TEST_P(StreamDataQueueTest, ServerEnqueueTrailingMetadataTest) {
  // Test to enqueue initial Metadata, Message and Trailing Metadata. This
  // asserts the order of enqueue operations (initial metadata -> message ->
  // trailing metadata).
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(GetArena(),
                                                            /*is_client=*/false,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(1)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueTrailingMetadataAndCheckSuccess(
      stream_data_queue, TestServerTrailingMetadata(),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);
}

TEST_P(StreamDataQueueTest, ServerResetStreamTest) {
  // Test to assert that messages are optional and reset stream can be enqueued
  // after initial metadata.
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(GetArena(),
                                                            /*is_client=*/false,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);
}

TEST_P(StreamDataQueueTest, ServerEnqueueAfterResetStreamTest) {
  // Test to assert that no more data can be enqueued after a reset stream.
  HPackCompressor encoder;
  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(GetArena(),
                                                            /*is_client=*/false,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Enqueue message should fail.
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(1)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Enqueue trailing metadata should fail.
  EnqueueTrailingMetadataAndCheckSuccess(
      stream_data_queue, TestServerTrailingMetadata(),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Enqueue reset stream should fail.
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue,
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Dequeue should return reset stream.
  const uint32_t max_frame_length = 50u;
  std::vector<Http2Frame> expected_frames;
  expected_frames.emplace_back(
      Http2RstStreamFrame{/*stream_id=*/1, /*error_code=*/0});
  DequeueAndCheckSuccess(stream_data_queue, std::move(expected_frames), encoder,
                         /*can_send_reset_stream=*/true,
                         /*expected_flags=*/
                         (DequeueFlags::kResetStreamDequeued),
                         /*max_tokens=*/0u, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);

  DequeueAndCheckSuccess(stream_data_queue, std::vector<Http2Frame>(), encoder,
                         /*can_send_reset_stream=*/true, /*expected_flags=*/0,
                         /*max_tokens=*/0u, max_frame_length,
                         /*flow_control_tokens_consumed=*/0u,
                         /*expected_writable_state=*/false);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest, ServerEnqueueDequeueFlowTest) {
  // Test to enqueue and dequeue all the valid frames for a server.
  HPackCompressor encoder;
  const uint32_t max_frame_length = 50u;
  std::vector<Http2Frame> expected_initial_metadata_frames;
  std::vector<int> expected_frames_length = {6};
  std::vector<Http2Frame> expected_close_frames;
  SliceBuffer expected_payload;
  AppendGrpcHeaderToSliceBuffer(expected_payload, /*flags=*/0, /*length=*/1);
  expected_payload.Append(Slice::ZeroContentsWithLength(1));
  expected_close_frames.emplace_back(
      Http2DataFrame{/*stream_id=*/1,
                     /*end_stream=*/false,
                     /*payload=*/std::move(expected_payload)});
  GetExpectedHeaderAndContinuationFrames(
      max_frame_length, expected_close_frames, kPathDemoServiceStep3,
      /*end_stream=*/true);
  expected_close_frames.emplace_back(
      Http2RstStreamFrame{/*stream_id=*/1, /*error_code=*/0});

  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(GetArena(),
                                                            /*is_client=*/false,
                                                            /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(1)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  EnqueueTrailingMetadataAndCheckSuccess(
      stream_data_queue, TestServerTrailingMetadata(),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Dequeue Initial Metadata
  GetExpectedHeaderAndContinuationFrames(
      max_frame_length, expected_initial_metadata_frames, kPathDemoServiceStep2,
      /*end_stream=*/false);
  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_initial_metadata_frames), encoder,
      /*can_send_reset_stream=*/false,
      /*expected_flags=*/
      DequeueFlags::kInitialMetadataDequeued,
      /*max_tokens=*/0u, max_frame_length, /*flow_control_tokens_consumed=*/0u,
      /*expected_writable_state=*/true,
      /*stream_fc_tokens=*/std::numeric_limits<uint32_t>::max(),
      /*expected_is_next_frame_data=*/true);

  // Dequeue Message and Trailing Metadata
  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_close_frames), encoder,
      /*can_send_reset_stream=*/true, /*expected_flags=*/
      (DequeueFlags::kTrailingMetadataDequeued |
       DequeueFlags::kMessageDequeued | DequeueFlags::kResetStreamDequeued),
      /*max_tokens=*/6, max_frame_length, /*flow_control_tokens_consumed=*/6u,
      /*expected_writable_state=*/false);

  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest,
       ServerAbortWithTrailingMetadataUnblocksFlowControlStall) {
  // Verifies that EnqueueResetWithTrailingMetadata discards a message stalled
  // on stream flow control (is_writable_ == false with non-empty queue_),
  // transitions the stream back to writable at kStreamClosed, ignores further
  // enqueues, and emits pure trailers (no :status/content-type because initial
  // metadata was already dequeued) plus RST_STREAM(NO_ERROR) with 0 FC tokens.
  HPackCompressor encoder;
  HPackCompressor expected_encoder;
  constexpr uint32_t kMaxFrameLength = 1024u;

  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(
          GetArena(), /*is_client=*/false, /*queue_size=*/100);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);

  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  // Checks `became_writable` (edge-triggered); false because initial metadata
  // above already transitioned the queue to writable.
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(10)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  std::vector<Http2Frame> expected_initial_frames;
  GetExpectedHeaderAndContinuationFrames(
      kMaxFrameLength, expected_initial_frames, kPathDemoServiceStep2,
      /*end_stream=*/false);
  SliceBuffer initial_encode_scratch;
  ASSERT_TRUE(expected_encoder.EncodeRawHeaders(*TestServerInitialMetadata(),
                                                initial_encode_scratch,
                                                kAllowTrueBinaryMetadataSetting));
  // Dequeue with max_tokens=0 and stream_fc_tokens=0: initial metadata (0
  // tokens) is popped, while the 10-byte message (15 tokens including the
  // 5-byte gRPC header) stays at the front of `queue_`. Unlike enqueue (which
  // optimistically assumes flow-control tokens exist), DequeueFrames() calls
  // UpdateWritableStateDequeueLocked(0), sees AreNextBytesDataLocked() is true
  // with 0 remaining stream FC tokens, and sets is_writable_ = false—putting
  // the queue into the stalled (non-empty, not-writable) state tested below.
  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_initial_frames), encoder,
      /*can_send_reset_stream=*/false,
      /*expected_flags=*/DequeueFlags::kInitialMetadataDequeued,
      /*max_tokens=*/0u, kMaxFrameLength, /*flow_control_tokens_consumed=*/0u,
      /*expected_writable_state=*/false, /*stream_fc_tokens=*/0u,
      /*expected_is_next_frame_data=*/true);

  ServerMetadataHandle abort_md = ServerMetadataFromStatus(
      absl::ResourceExhaustedError("SERVER: Received message larger than max"));
  auto abort_result = stream_data_queue->EnqueueResetWithTrailingMetadata(
      std::move(abort_md),
      Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kEnhanceYourCalm));
  EXPECT_TRUE(abort_result.enqueued);
  EXPECT_TRUE(abort_result.writability.became_writable);
  EXPECT_EQ(abort_result.writability.priority,
            WritableStreamPriority::kStreamClosed);

  // Subsequent enqueues (including duplicate abort/reset/trailers) are ignored
  // because IsEnqueueClosed() treats kQueuedWithTrailingMetadata as closed.
  auto dup_result = stream_data_queue->EnqueueResetWithTrailingMetadata(
      TestServerTrailingMetadata(), 0);
  EXPECT_FALSE(dup_result.enqueued);
  EXPECT_FALSE(dup_result.writability.became_writable);
  // Simulates CallOutboundLoop racing in with trailing metadata before dequeue:
  // must not trip the !is_trailing_metadata_or_half_close_queued_ DCHECK, must
  // return an ok() no-op (became_writable=false), and must not enqueue into
  // `queue_` (verified by dequeue below).
  EnqueueTrailingMetadataAndCheckSuccess(
      stream_data_queue, TestServerTrailingMetadata(),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);
  // Simulates another error path calling EnqueueResetStream before dequeue:
  // must return an ok() no-op (became_writable=false) without overwriting
  // kQueuedWithTrailingMetadata with kQueued (which would drop the synthetic
  // trailing HEADERS frame on dequeue below).
  EnqueueResetStreamAndCheckSuccess(
      stream_data_queue, /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kStreamClosed);

  // Dequeue emits only trailing HEADERS (no :status/content-type) + RST_STREAM.
  ServerMetadataHandle expected_md = ServerMetadataFromStatus(
      absl::ResourceExhaustedError("SERVER: Received message larger than max"));
  SliceBuffer expected_header_payload;
  ASSERT_TRUE(expected_encoder.EncodeRawHeaders(
      *expected_md, expected_header_payload, kAllowTrueBinaryMetadataSetting));
  std::vector<Http2Frame> expected_abort_frames;
  expected_abort_frames.emplace_back(
      Http2HeaderFrame{/*stream_id=*/1, /*end_headers=*/true,
                       /*end_stream=*/true,
                       std::move(expected_header_payload)});
  expected_abort_frames.emplace_back(Http2RstStreamFrame{
      /*stream_id=*/1,
      Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)});

  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_abort_frames), encoder,
      /*can_send_reset_stream=*/true,
      /*expected_flags=*/
      (DequeueFlags::kAbortTrailingMetadataDequeued |
       DequeueFlags::kResetStreamDequeued),
      /*max_tokens=*/0u, kMaxFrameLength, /*flow_control_tokens_consumed=*/0u,
      /*expected_writable_state=*/false, /*stream_fc_tokens=*/0u);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest,
       ServerAbortWithTrailingMetadataAddsTrailersOnlyHeaders) {
  // Verifies that when initial metadata was queued but never dequeued,
  // EnqueueResetWithTrailingMetadata discards it and emits a Trailers-Only
  // HEADERS frame with :status: 200 and content-type: application/grpc.
  HPackCompressor encoder;
  HPackCompressor expected_encoder;
  constexpr uint32_t kMaxFrameLength = 1024u;

  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(
          GetArena(), /*is_client=*/false, /*queue_size=*/100);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);

  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  auto abort_result = stream_data_queue->EnqueueResetWithTrailingMetadata(
      ServerMetadataFromStatus(absl::ResourceExhaustedError("too large")),
      Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kEnhanceYourCalm));
  EXPECT_TRUE(abort_result.enqueued);
  EXPECT_FALSE(abort_result.writability.became_writable);
  EXPECT_EQ(abort_result.writability.priority,
            WritableStreamPriority::kStreamClosed);

  ServerMetadataHandle expected_md =
      ServerMetadataFromStatus(absl::ResourceExhaustedError("too large"));
  expected_md->Set(HttpStatusMetadata(), 200);
  expected_md->Set(ContentTypeMetadata(),
                   ContentTypeMetadata::kApplicationGrpc);
  SliceBuffer expected_header_payload;
  ASSERT_TRUE(expected_encoder.EncodeRawHeaders(
      *expected_md, expected_header_payload, kAllowTrueBinaryMetadataSetting));
  std::vector<Http2Frame> expected_frames;
  expected_frames.emplace_back(
      Http2HeaderFrame{/*stream_id=*/1, /*end_headers=*/true,
                       /*end_stream=*/true,
                       std::move(expected_header_payload)});
  expected_frames.emplace_back(Http2RstStreamFrame{
      /*stream_id=*/1,
      Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError)});

  DequeueAndCheckSuccess(
      stream_data_queue, std::move(expected_frames), encoder,
      /*can_send_reset_stream=*/true,
      /*expected_flags=*/
      (DequeueFlags::kAbortTrailingMetadataDequeued |
       DequeueFlags::kResetStreamDequeued),
      /*max_tokens=*/0u, kMaxFrameLength, /*flow_control_tokens_consumed=*/0u,
      /*expected_writable_state=*/false);
  EXPECT_TRUE(stream_data_queue->TestOnlyIsEmpty());
}

TEST_P(StreamDataQueueTest,
       ServerAbortWithTrailingMetadataWakesBlockedEnqueueMessage) {
  // Verifies that clearing a full queue in EnqueueResetWithTrailingMetadata
  // wakes a producer suspended in EnqueueMessage so it exits cleanly.
  RefCountedPtr<StreamDataQueue<ServerMetadataHandle>> stream_data_queue =
      MakeRefCounted<StreamDataQueue<ServerMetadataHandle>>(
          GetArena(), /*is_client=*/false, /*queue_size=*/10);
  stream_data_queue->SetStreamId(/*stream_id=*/1,
                                 kAllowTrueBinaryMetadataSetting);
  EnqueueInitialMetadataAndCheckSuccess(
      stream_data_queue, TestServerInitialMetadata(),
      /*expected_writeable_state=*/true,
      /*expected_priority=*/WritableStreamPriority::kDefault);
  // First message (10 bytes + 5-byte gRPC header = 15 tokens) does NOT block
  // even though 15 > queue_size (10): SimpleQueue::PollEnqueue() always admits
  // an enqueue when tokens_consumed_ == 0 (initial metadata takes 0 tokens).
  // This fills the queue (tokens_consumed_ = 15) so the second enqueue blocks.
  // expected_writeable_state checks became_writable (false because initial
  // metadata already transitioned the queue to writable).
  EnqueueMessageAndCheckSuccess(
      stream_data_queue,
      TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(10)), 0),
      /*expected_writeable_state=*/false,
      /*expected_priority=*/WritableStreamPriority::kDefault);

  StrictMock<MockFunction<void(absl::Status)>> on_done;
  EXPECT_CALL(on_done, Call(absl::OkStatus()));
  // This second EnqueueMessage (15 tokens) is the one that blocks:
  // tokens_consumed_ is now 15 (non-zero) and exceeds queue_size (10), so
  // PollEnqueue() saves `waker_` and returns Pending{} until
  // EnqueueResetWithTrailingMetadata() clears the queue and wakes it (on
  // re-poll, IsEnqueueClosed() is true, so it resolves cleanly).
  GetParty()->Spawn(
      "BlockedEnqueue",
      [stream_data_queue]() {
        return Map(
            stream_data_queue->EnqueueMessage(
                TestMessage(SliceBuffer(Slice::ZeroContentsWithLength(10)), 0)),
            [](absl::StatusOr<
                StreamDataQueue<ServerMetadataHandle>::StreamWritabilityUpdate>
                   result) {
              EXPECT_TRUE(result.ok());
              EXPECT_FALSE(result->became_writable);
              EXPECT_EQ(result->priority,
                        WritableStreamPriority::kStreamClosed);
              return absl::OkStatus();
            });
      },
      [&on_done](absl::Status status) { on_done.Call(status); });

  event_engine()->TickUntilIdle();
  auto abort_result = stream_data_queue->EnqueueResetWithTrailingMetadata(
      ServerMetadataFromStatus(absl::ResourceExhaustedError("too large")),
      Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kEnhanceYourCalm));
  EXPECT_TRUE(abort_result.enqueued);
  event_engine()->TickUntilIdle();
}

INSTANTIATE_TEST_SUITE_P(StreamDataQueueTest, StreamDataQueueTest,
                         ::testing::Bool());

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

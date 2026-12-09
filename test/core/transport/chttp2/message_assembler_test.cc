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

#include "src/core/ext/transport/chttp2/transport/message_assembler.h"

#include <grpc/slice.h>
#include <grpc/slice_buffer.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/message.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "test/core/transport/chttp2/http2_common_test_inputs.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace http2 {
namespace testing {

constexpr bool kNotEndStream = false;
constexpr bool kEndStream = true;

///////////////////////////////////////////////////////////////////////////////
// Helper functions

void AppendEmptyMessage(SliceBuffer& payload) {
  AppendGrpcHeaderToSliceBuffer(payload, kFlags0, 0);
}

void AppendHeaderAndMessage(SliceBuffer& payload, absl::string_view str,
                            const uint32_t flags = kFlags0) {
  AppendGrpcHeaderToSliceBuffer(payload, flags, str.size());
  payload.Append(Slice::FromCopiedString(str));
}

void AppendHeaderAndPartialMessage(SliceBuffer& payload, const uint32_t flag,
                                   const uint32_t length,
                                   absl::string_view str) {
  AppendGrpcHeaderToSliceBuffer(payload, flag, length);
  payload.Append(Slice::FromCopiedString(str));
}

void AppendPartialMessage(SliceBuffer& payload, absl::string_view str) {
  payload.Append(Slice::FromCopiedString(str));
}

void ExpectMessageNull(ValueOrHttp2Status<MessageHandle>&& result) {
  EXPECT_TRUE(result.IsOk());
  MessageHandle message = TakeValue(std::move(result));
  EXPECT_EQ(message, nullptr);
}

void ExpectMessagePayload(ValueOrHttp2Status<MessageHandle>&& result,
                          const size_t expect_length, const uint32_t flags) {
  EXPECT_TRUE(result.IsOk());
  MessageHandle message = TakeValue(std::move(result));
  EXPECT_EQ(message->payload()->Length(), expect_length);
  EXPECT_EQ(message->flags(), flags);
}

MessageHandle ExpectMessagePayload(ValueOrHttp2Status<MessageHandle>&& result,
                                   const size_t expect_length,
                                   const uint32_t flags,
                                   absl::string_view str) {
  EXPECT_TRUE(result.IsOk());
  if (!result.IsOk()) {
    return nullptr;
  }
  MessageHandle message = TakeValue(std::move(result));
  EXPECT_NE(message, nullptr);
  if (message != nullptr) {
    EXPECT_EQ(message->payload()->Length(), expect_length);
    EXPECT_EQ(message->flags(), flags);
    EXPECT_EQ(message->payload()->JoinIntoString(), str);
  }
  return message;
}

void ExpectStreamError(const ValueOrHttp2Status<MessageHandle>& result,
                       const Http2ErrorCode expected_code,
                       absl::string_view expected_message) {
  ASSERT_FALSE(result.IsOk());
  ASSERT_EQ(result.GetErrorType(), Http2Status::Http2ErrorType::kStreamError);
  EXPECT_EQ(result.GetStreamErrorCode(), expected_code);
  EXPECT_EQ(result.GetAbslStreamError().message(), expected_message);
}

// Builds `frame_count` DATA payloads backed by one refcounted buffer with
// `kFrameHeaderSize`-byte gaps between payloads (simulating HTTP/2 headers
// split by PromiseEndpoint::Read via move_first_no_inline) so slices are
// refcounted and non-contiguous.
std::vector<SliceBuffer> MakeNonInlinedDataFrames(
    const size_t frame_count, const size_t payload_size_per_frame,
    std::string& expected_payload) {
  const size_t total_wire_bytes =
      frame_count * (kFrameHeaderSize + payload_size_per_frame);
  // Keep backing buffer > GRPC_SLICE_INLINED_SIZE so it is refcounted.
  const size_t buffer_size =
      std::max<size_t>(total_wire_bytes, GRPC_SLICE_INLINED_SIZE + 1u);
  std::string wire_bytes(buffer_size, '\0');
  expected_payload.clear();
  expected_payload.reserve(frame_count * payload_size_per_frame);

  for (size_t i = 0u; i < frame_count; ++i) {
    const size_t payload_offset =
        i * (kFrameHeaderSize + payload_size_per_frame) + kFrameHeaderSize;
    for (size_t j = 0u; j < payload_size_per_frame; ++j) {
      const char ch = static_cast<char>('a' + ((i + j) % 26u));
      wire_bytes[payload_offset + j] = ch;
      expected_payload.push_back(ch);
    }
  }

  SliceBuffer wire_buffer;
  wire_buffer.Append(Slice::FromCopiedString(wire_bytes));
  std::vector<SliceBuffer> frames;
  frames.reserve(frame_count);
  for (size_t i = 0u; i < frame_count; ++i) {
    SliceBuffer header_gap;
    grpc_slice_buffer_move_first_no_inline(wire_buffer.c_slice_buffer(),
                                           kFrameHeaderSize,
                                           header_gap.c_slice_buffer());
    SliceBuffer frame_payload;
    grpc_slice_buffer_move_first_no_inline(wire_buffer.c_slice_buffer(),
                                           payload_size_per_frame,
                                           frame_payload.c_slice_buffer());
    EXPECT_EQ(frame_payload.Count(), 1u);
    EXPECT_NE(frame_payload.c_slice_at(0u).refcount, nullptr);
    frames.push_back(std::move(frame_payload));
  }
  return frames;
}

// Appends a 5-byte gRPC header DATA frame followed by `frame_count` non-inlined
// payload DATA frames into `assembler`, polling ExtractMessage() after each
// incomplete frame (matching PH2 transport's read loop).
void AppendNonInlinedMessage(GrpcMessageAssembler& assembler,
                             const size_t frame_count,
                             const size_t payload_size_per_frame,
                             const bool is_end_stream,
                             std::string& expected_payload) {
  std::vector<SliceBuffer> payload_frames = MakeNonInlinedDataFrames(
      frame_count, payload_size_per_frame, expected_payload);
  SliceBuffer header_frame;
  AppendGrpcHeaderToSliceBuffer(header_frame, kFlags0,
                                static_cast<uint32_t>(expected_payload.size()));
  EXPECT_TRUE(assembler.AppendNewDataFrame(header_frame, kNotEndStream).IsOk());
  ExpectMessageNull(assembler.ExtractMessage());
  for (size_t i = 0u; i < frame_count; ++i) {
    const bool is_last_frame = (i + 1u == frame_count);
    EXPECT_TRUE(assembler
                    .AppendNewDataFrame(payload_frames[i],
                                        is_end_stream && is_last_frame)
                    .IsOk());
    EXPECT_EQ(payload_frames[i].Length(), 0u);
    if (!is_last_frame) {
      ExpectMessageNull(assembler.ExtractMessage());
    }
  }
}

// Expected slice count for a message sent as 1 header DATA frame followed by
// `num_payload_frames` 1-byte non-inlined DATA frames.
size_t ExpectedCoalescedSliceCount(const size_t num_payload_frames) {
  // Frame 1 is the stripped gRPC header; frames 2..(kMinFramesBeforeCoalescing
  // - 1) stay uncoalesced; the rest pack into inline slices.
  const size_t uncoalesced_frames =
      GrpcMessageAssembler::kMinFramesBeforeCoalescing - 2u;
  if (num_payload_frames <= uncoalesced_frames) {
    return num_payload_frames;
  }
  const size_t coalesced_frames = num_payload_frames - uncoalesced_frames;
  return uncoalesced_frames +
         ((coalesced_frames + GRPC_SLICE_INLINED_SIZE - 1u) /
          GRPC_SLICE_INLINED_SIZE);
}

///////////////////////////////////////////////////////////////////////////////
// GrpcMessageAssembler Tests

TEST(GrpcMessageAssemblerTest, MustMakeSliceBufferEmpty) {
  SliceBuffer frame1;
  AppendHeaderAndMessage(frame1, kStr1024);
  EXPECT_EQ(frame1.Length(), kGrpcHeaderSizeInBytes + kStr1024.size());

  GrpcMessageAssembler assembler;
  Http2Status result = assembler.AppendNewDataFrame(frame1, kEndStream);
  EXPECT_TRUE(result.IsOk());
  // AppendNewDataFrame must empty the original buffer
  EXPECT_EQ(frame1.Length(), 0);
}

TEST(GrpcMessageAssemblerTest, OneEmptyMessageInOneFrame) {
  SliceBuffer frame1;
  AppendEmptyMessage(frame1);
  // An empty message has the gRPC header
  EXPECT_EQ(frame1.Length(), kGrpcHeaderSizeInBytes);

  GrpcMessageAssembler assembler;
  Http2Status result = assembler.AppendNewDataFrame(frame1, kEndStream);
  EXPECT_TRUE(result.IsOk());

  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result1), 0, kFlags0);

  ValueOrHttp2Status<MessageHandle> result2 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result2));
}

TEST(GrpcMessageAssemblerTest, OneMessageInOneFrame) {
  SliceBuffer frame1;
  AppendHeaderAndMessage(frame1, kStr1024);
  EXPECT_EQ(frame1.Length(), kGrpcHeaderSizeInBytes + kStr1024.size());

  GrpcMessageAssembler assembler;
  Http2Status result = assembler.AppendNewDataFrame(frame1, kEndStream);
  EXPECT_TRUE(result.IsOk());

  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result1), kStr1024.size(), kFlags0, kStr1024);

  ValueOrHttp2Status<MessageHandle> result2 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result2));
}

TEST(GrpcMessageAssemblerTest, OneMessageInThreeFrames) {
  SliceBuffer frame1;
  const uint32_t length = kString1.size() + kString2.size() + kString3.size();
  AppendHeaderAndPartialMessage(frame1, kFlags0, length, kString1);
  EXPECT_EQ(frame1.Length(), kGrpcHeaderSizeInBytes + kString1.size());
  SliceBuffer frame2;
  AppendPartialMessage(frame2, kString2);
  SliceBuffer frame3;
  AppendPartialMessage(frame3, kString3);

  GrpcMessageAssembler assembler;
  Http2Status append1 = assembler.AppendNewDataFrame(frame1, kNotEndStream);
  EXPECT_TRUE(append1.IsOk());
  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result1));

  Http2Status append2 = assembler.AppendNewDataFrame(frame2, kNotEndStream);
  EXPECT_TRUE(append2.IsOk());
  ValueOrHttp2Status<MessageHandle> result2 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result2));

  Http2Status append3 = assembler.AppendNewDataFrame(frame3, kEndStream);
  EXPECT_TRUE(append3.IsOk());
  ValueOrHttp2Status<MessageHandle> result3 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result3), length, kFlags0,
                       absl::StrCat(kString1, kString2, kString3));

  ValueOrHttp2Status<MessageHandle> result4 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result4));
}

TEST(GrpcMessageAssemblerTest, ThreeMessageInOneFrame) {
  SliceBuffer frame1;
  const uint32_t length = kString1.size() + kString2.size() + kString3.size();
  AppendHeaderAndMessage(frame1, kString1);
  AppendHeaderAndMessage(frame1, kString2);
  AppendHeaderAndMessage(frame1, kString3);
  EXPECT_EQ(frame1.Length(), length + (3 * kGrpcHeaderSizeInBytes));

  GrpcMessageAssembler assembler;
  Http2Status result = assembler.AppendNewDataFrame(frame1, kEndStream);
  EXPECT_TRUE(result.IsOk());

  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result1), kString1.size(), kFlags0, kString1);

  ValueOrHttp2Status<MessageHandle> result2 = assembler.ExtractMessage();
  EXPECT_TRUE(result2.IsOk());
  ExpectMessagePayload(std::move(result2), kString2.size(), kFlags0, kString2);

  ValueOrHttp2Status<MessageHandle> result3 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result3), kString3.size(), kFlags0, kString3);

  ValueOrHttp2Status<MessageHandle> result4 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result4));
}

TEST(GrpcMessageAssemblerTest, ThreeEmptyMessagesInOneFrame) {
  SliceBuffer frame1;
  AppendEmptyMessage(frame1);
  AppendEmptyMessage(frame1);
  AppendEmptyMessage(frame1);
  EXPECT_EQ(frame1.Length(), 3 * kGrpcHeaderSizeInBytes);

  GrpcMessageAssembler assembler;
  Http2Status result = assembler.AppendNewDataFrame(frame1, kEndStream);
  EXPECT_TRUE(result.IsOk());

  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result1), 0, kFlags0);

  ValueOrHttp2Status<MessageHandle> result2 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result2), 0, kFlags0);

  ValueOrHttp2Status<MessageHandle> result3 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result3), 0, kFlags0);

  ValueOrHttp2Status<MessageHandle> result4 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result4));
}

TEST(GrpcMessageAssemblerTest, ThreeMessageInOneFrameMiddleMessageEmpty) {
  SliceBuffer frame1;
  const uint32_t length = kString1.size() + kString3.size();
  AppendHeaderAndMessage(frame1, kString1);
  AppendEmptyMessage(frame1);
  AppendHeaderAndMessage(frame1, kString3);
  EXPECT_EQ(frame1.Length(), length + (3 * kGrpcHeaderSizeInBytes));

  GrpcMessageAssembler assembler;
  Http2Status result = assembler.AppendNewDataFrame(frame1, kEndStream);
  EXPECT_TRUE(result.IsOk());

  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result1), kString1.size(), kFlags0, kString1);

  ValueOrHttp2Status<MessageHandle> result2 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result2), 0, kFlags0);

  ValueOrHttp2Status<MessageHandle> result3 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result3), kString3.size(), kFlags0, kString3);

  ValueOrHttp2Status<MessageHandle> result4 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result4));
}

TEST(GrpcMessageAssemblerTest, FourMessageInThreeFrames) {
  SliceBuffer frame1;
  AppendHeaderAndMessage(frame1, kStr1024);  // Message 1 complete
  AppendHeaderAndPartialMessage(frame1, kFlags0, (2 * kStr1024.size()),
                                kStr1024);

  SliceBuffer frame2;
  AppendPartialMessage(frame2, kStr1024);  // Message 2 complete
  AppendHeaderAndPartialMessage(frame2, kFlags5, (2 * kStr1024.size()),
                                kStr1024);

  SliceBuffer frame3;
  AppendPartialMessage(frame3, kStr1024);    // Message 3 complete
  AppendHeaderAndMessage(frame3, kStr1024);  // Message 4 complete

  GrpcMessageAssembler assembler;
  Http2Status append1 = assembler.AppendNewDataFrame(frame1, kNotEndStream);
  EXPECT_TRUE(append1.IsOk());

  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result1), kStr1024.size(), kFlags0, kStr1024);

  ValueOrHttp2Status<MessageHandle> result11 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result11));

  Http2Status append2 = assembler.AppendNewDataFrame(frame2, kNotEndStream);
  EXPECT_TRUE(append2.IsOk());

  ValueOrHttp2Status<MessageHandle> result2 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result2), 2 * kStr1024.size(), kFlags0);

  ValueOrHttp2Status<MessageHandle> result22 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result22));

  Http2Status append3 = assembler.AppendNewDataFrame(frame3, kEndStream);
  EXPECT_TRUE(append3.IsOk());

  ValueOrHttp2Status<MessageHandle> result3 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result3), 2 * kStr1024.size(), kFlags0);

  ValueOrHttp2Status<MessageHandle> result4 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result4), kStr1024.size(), kFlags0);

  ValueOrHttp2Status<MessageHandle> result5 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result5));
}

TEST(GrpcMessageAssemblerTest, IncompleteMessageHeader) {
  SliceBuffer frame1;
  AppendGrpcHeaderToSliceBuffer(frame1, kFlags0, kStr1024.size());
  frame1.RemoveLastNBytes(1);

  GrpcMessageAssembler assembler;
  Http2Status append1 = assembler.AppendNewDataFrame(frame1, kNotEndStream);
  EXPECT_TRUE(append1.IsOk());
  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result1));

  SliceBuffer frame2;
  AppendGrpcHeaderToSliceBuffer(frame2, kFlags0, kStr1024.size());
  SliceBuffer discard;
  frame2.MoveFirstNBytesIntoSliceBuffer(kGrpcHeaderSizeInBytes - 1, discard);
  discard.Clear();
  frame2.Append(Slice::FromCopiedString(kStr1024));

  Http2Status append2 = assembler.AppendNewDataFrame(frame2, kEndStream);
  EXPECT_TRUE(append2.IsOk());
  ValueOrHttp2Status<MessageHandle> result2 = assembler.ExtractMessage();
  ExpectMessagePayload(std::move(result2), kStr1024.size(), kFlags0, kStr1024);

  ValueOrHttp2Status<MessageHandle> result3 = assembler.ExtractMessage();
  ExpectMessageNull(std::move(result3));
}

TEST(GrpcMessageAssemblerTest, ErrorIncompleteMessageHeader) {
  SliceBuffer frame1;
  AppendGrpcHeaderToSliceBuffer(frame1, kFlags0, kStr1024.size());
  frame1.RemoveLastNBytes(1);

  GrpcMessageAssembler assembler;
  Http2Status result = assembler.AppendNewDataFrame(frame1, kEndStream);
  EXPECT_TRUE(result.IsOk());
  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectStreamError(result1, Http2ErrorCode::kInternalError,
                    "Incomplete gRPC frame received");
}

TEST(GrpcMessageAssemblerTest, ErrorIncompleteMessagePayload) {
  SliceBuffer frame1;
  const uint32_t length = kString1.size() + 1;
  AppendHeaderAndPartialMessage(frame1, kFlags0, length, kString1);
  EXPECT_EQ(frame1.Length(), kGrpcHeaderSizeInBytes + kString1.size());

  GrpcMessageAssembler assembler;
  Http2Status result = assembler.AppendNewDataFrame(frame1, kEndStream);
  EXPECT_TRUE(result.IsOk());
  ValueOrHttp2Status<MessageHandle> result1 = assembler.ExtractMessage();
  ExpectStreamError(result1, Http2ErrorCode::kInternalError,
                    "Incomplete gRPC frame received");
}

TEST(GrpcMessageAssemblerTest, ValidateGrpcMessageHeaderFlags) {
  GrpcMessageAssembler assembler;
  constexpr absl::string_view kPayload = "Hello!";

  // Default flags
  {
    SliceBuffer frame;
    AppendHeaderAndMessage(frame, /*str=*/kPayload, /*flags=*/kFlags0);
    Http2Status result = assembler.AppendNewDataFrame(frame, kNotEndStream);
    EXPECT_TRUE(result.IsOk());
    ExpectMessagePayload(assembler.ExtractMessage(), kPayload.size(),
                         /*flags=*/kFlags0, kPayload);
  }

  // GRPC_WRITE_INTERNAL_COMPRESS flag
  {
    SliceBuffer frame;
    // The flag will be converted to kWriteInternalCompress when sending on the
    // wire and re-converted to GRPC_WRITE_INTERNAL_COMPRESS when received.
    AppendHeaderAndMessage(frame, /*str=*/kPayload,
                           /*flags=*/
                           GRPC_WRITE_INTERNAL_COMPRESS);
    Http2Status result = assembler.AppendNewDataFrame(frame, kNotEndStream);
    EXPECT_TRUE(result.IsOk());
    ExpectMessagePayload(assembler.ExtractMessage(), kPayload.size(),
                         /*flags=*/GRPC_WRITE_INTERNAL_COMPRESS, kPayload);
  }

  // Invalid flags
  {
    SliceBuffer frame;
    AppendHeaderAndMessage(frame, /*str=*/kPayload, /*flags=*/kFlags5);
    Http2Status result = assembler.AppendNewDataFrame(frame, kNotEndStream);
    EXPECT_TRUE(result.IsOk());
    ExpectMessagePayload(assembler.ExtractMessage(), kPayload.size(),
                         /*flags=*/kFlags0, kPayload);
  }

  {
    SliceBuffer frame;
    uint8_t* header = frame.AddTiny(kGrpcHeaderSizeInBytes);
    header[0] = kFlags5;
    const uint32_t length = kPayload.size();
    header[1] = static_cast<uint8_t>(length >> 24);
    header[2] = static_cast<uint8_t>(length >> 16);
    header[3] = static_cast<uint8_t>(length >> 8);
    header[4] = static_cast<uint8_t>(length);
    frame.Append(Slice::FromCopiedString(kPayload));
    Http2Status result = assembler.AppendNewDataFrame(frame, kNotEndStream);
    EXPECT_TRUE(result.IsOk());

    ValueOrHttp2Status<MessageHandle> message = assembler.ExtractMessage();
    ExpectStreamError(message, Http2ErrorCode::kInternalError,
                      "Invalid gRPC header flags: 5");
  }
}

TEST(GrpcMessageAssemblerTest, CoalescesManySmallDataFrames) {
  // Verifies that after kMinFramesBeforeCoalescing frames with a small average
  // size, 1-byte non-inlined DATA frames coalesce into inline slices and
  // release backing buffer refs.
  constexpr size_t kNumPayloadFrames = 200u;
  GrpcMessageAssembler assembler;
  std::string expected_payload;
  AppendNonInlinedMessage(assembler, kNumPayloadFrames,
                          /*payload_size_per_frame=*/1u, kEndStream,
                          expected_payload);

  MessageHandle message = ExpectMessagePayload(
      assembler.ExtractMessage(), kNumPayloadFrames, kFlags0, expected_payload);
  ASSERT_NE(message, nullptr);

  const size_t uncoalesced_frames =
      GrpcMessageAssembler::kMinFramesBeforeCoalescing - 2u;
  EXPECT_EQ(message->payload()->Count(),
            ExpectedCoalescedSliceCount(kNumPayloadFrames));
  // Pre-threshold frames keep zero-copy refcounted slices; coalesced tail
  // slices are inlined (refcount == nullptr).
  for (size_t i = 0u; i < uncoalesced_frames; ++i) {
    EXPECT_NE(message->payload()->c_slice_at(i).refcount, nullptr);
  }
  for (size_t i = uncoalesced_frames; i < message->payload()->Count(); ++i) {
    EXPECT_EQ(message->payload()->c_slice_at(i).refcount, nullptr);
  }
  ExpectMessageNull(assembler.ExtractMessage());
}

TEST(GrpcMessageAssemblerTest,
     DoesNotCoalesceBelowMinFrameThresholdOrOnEmptyFrame) {
  // Verifies the exact frame-count boundary (1 header + 62 payload = 63 frames
  // < kMinFramesBeforeCoalescing) stays zero-copy, and that an empty frame 64
  // arriving once the threshold is reached does not append a 0-byte inline
  // slice.
  constexpr size_t kNumPayloadFrames =
      GrpcMessageAssembler::kMinFramesBeforeCoalescing - 2u;
  GrpcMessageAssembler assembler;
  std::string expected_payload;
  AppendNonInlinedMessage(assembler, kNumPayloadFrames,
                          /*payload_size_per_frame=*/1u, kNotEndStream,
                          expected_payload);
  // Frame 64 is empty; without the payload_length > 0u guard, AddTiny(0) after
  // a refcounted tail slice would allocate an extra 0-byte inline slice.
  SliceBuffer empty_end_frame;
  EXPECT_TRUE(assembler.AppendNewDataFrame(empty_end_frame, kEndStream).IsOk());

  MessageHandle message = ExpectMessagePayload(
      assembler.ExtractMessage(), kNumPayloadFrames, kFlags0, expected_payload);
  ASSERT_NE(message, nullptr);
  EXPECT_EQ(message->payload()->Count(), kNumPayloadFrames);
  for (size_t i = 0u; i < message->payload()->Count(); ++i) {
    EXPECT_NE(message->payload()->c_slice_at(i).refcount, nullptr);
  }
}

TEST(GrpcMessageAssemblerTest, DoesNotCoalesceFramesAtOrAboveInlinedSize) {
  // Verifies the exact payload-size boundary: frames of GRPC_SLICE_INLINED_SIZE
  // bytes stay zero-copy (refcounted) even though the 5-byte header keeps
  // average bytes/frame below GRPC_SLICE_INLINED_SIZE past frame 64.
  constexpr size_t kNumPayloadFrames = 100u;
  constexpr size_t kPayloadSizePerFrame = GRPC_SLICE_INLINED_SIZE;
  GrpcMessageAssembler assembler;
  std::string expected_payload;
  AppendNonInlinedMessage(assembler, kNumPayloadFrames, kPayloadSizePerFrame,
                          kEndStream, expected_payload);

  MessageHandle message = ExpectMessagePayload(
      assembler.ExtractMessage(), kNumPayloadFrames * kPayloadSizePerFrame,
      kFlags0, expected_payload);
  ASSERT_NE(message, nullptr);
  EXPECT_EQ(message->payload()->Count(), kNumPayloadFrames);
  // Checking refcount != nullptr is required here: inline copies of exact size
  // GRPC_SLICE_INLINED_SIZE would still yield Count() == kNumPayloadFrames.
  for (size_t i = 0u; i < message->payload()->Count(); ++i) {
    EXPECT_NE(message->payload()->c_slice_at(i).refcount, nullptr);
  }
}

TEST(GrpcMessageAssemblerTest, DoesNotCoalesceWhenAverageFrameSizeIsLarge) {
  // Verifies that small frames are not coalesced when average buffered bytes
  // per frame stays >= GRPC_SLICE_INLINED_SIZE.
  constexpr size_t kLargeChunkBytes = 4096u;
  constexpr size_t kNumSmallFrames = 80u;
  const std::string large_chunk(kLargeChunkBytes, 'x');
  std::string small_payload;
  std::vector<SliceBuffer> small_frames = MakeNonInlinedDataFrames(
      kNumSmallFrames, /*payload_size_per_frame=*/1u, small_payload);

  GrpcMessageAssembler assembler;
  // Frame 1 carries header + 4096 bytes so avg stays > 50 B/frame across all
  // 81 frames.
  SliceBuffer first_frame;
  AppendHeaderAndPartialMessage(
      first_frame, kFlags0,
      static_cast<uint32_t>(kLargeChunkBytes + kNumSmallFrames), large_chunk);
  EXPECT_TRUE(assembler.AppendNewDataFrame(first_frame, kNotEndStream).IsOk());
  for (size_t i = 0u; i < kNumSmallFrames; ++i) {
    const bool is_last = (i + 1u == kNumSmallFrames);
    EXPECT_TRUE(assembler.AppendNewDataFrame(small_frames[i], is_last).IsOk());
  }

  MessageHandle message = ExpectMessagePayload(
      assembler.ExtractMessage(), kLargeChunkBytes + kNumSmallFrames, kFlags0,
      absl::StrCat(large_chunk, small_payload));
  ASSERT_NE(message, nullptr);
  // 1 large slice + 80 uncoalesced 1-byte refcounted slices.
  EXPECT_EQ(message->payload()->Count(), 1u + kNumSmallFrames);
  for (size_t i = 0u; i < message->payload()->Count(); ++i) {
    EXPECT_NE(message->payload()->c_slice_at(i).refcount, nullptr);
  }
}

TEST(GrpcMessageAssemblerTest, ResetsFrameCountAfterExtractingMessage) {
  // Verifies that ExtractMessage() resets num_frames_ so subsequent messages
  // evaluate the coalescing threshold independently.
  GrpcMessageAssembler assembler;

  // Step 1: 100 1-byte frames trigger coalescing.
  {
    constexpr size_t kMsg1Frames = 100u;
    std::string expected_msg1;
    AppendNonInlinedMessage(assembler, kMsg1Frames,
                            /*payload_size_per_frame=*/1u, kNotEndStream,
                            expected_msg1);
    MessageHandle message = ExpectMessagePayload(
        assembler.ExtractMessage(), kMsg1Frames, kFlags0, expected_msg1);
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->payload()->Count(),
              ExpectedCoalescedSliceCount(kMsg1Frames));
  }

  // Step 2: 62 1-byte frames (63 total with header < 64) stay uncoalesced
  // because num_frames_ reset on extraction.
  {
    constexpr size_t kMsg2Frames =
        GrpcMessageAssembler::kMinFramesBeforeCoalescing - 2u;
    std::string expected_msg2;
    AppendNonInlinedMessage(assembler, kMsg2Frames,
                            /*payload_size_per_frame=*/1u, kEndStream,
                            expected_msg2);
    MessageHandle message = ExpectMessagePayload(
        assembler.ExtractMessage(), kMsg2Frames, kFlags0, expected_msg2);
    ASSERT_NE(message, nullptr);
    EXPECT_EQ(message->payload()->Count(), kMsg2Frames);
    EXPECT_NE(message->payload()->c_slice_at(kMsg2Frames - 1u).refcount,
              nullptr);
  }
}

TEST(GrpcMessageAssemblerTest, CoalescesMultiSliceSmallDataFrame) {
  // Verifies that when coalescing is active, a small DATA frame whose
  // SliceBuffer spans multiple non-contiguous slices is copied cleanly and
  // emptied.
  constexpr size_t kInitialSmallFrames =
      GrpcMessageAssembler::kMinFramesBeforeCoalescing - 1u;
  constexpr size_t kMultiSliceBytes = 2u;
  std::string expected_prefix;
  std::vector<SliceBuffer> prefix_frames = MakeNonInlinedDataFrames(
      kInitialSmallFrames, /*payload_size_per_frame=*/1u, expected_prefix);
  std::string expected_tail;
  std::vector<SliceBuffer> tail_parts = MakeNonInlinedDataFrames(
      kMultiSliceBytes, /*payload_size_per_frame=*/1u, expected_tail);

  // Build one 2-byte frame backed by two separate refcounted slices.
  SliceBuffer multi_slice_frame;
  tail_parts[0u].MoveFirstNBytesIntoSliceBuffer(1u, multi_slice_frame);
  tail_parts[1u].MoveFirstNBytesIntoSliceBuffer(1u, multi_slice_frame);
  ASSERT_EQ(multi_slice_frame.Count(), 2u);

  GrpcMessageAssembler assembler;
  SliceBuffer header_frame;
  AppendGrpcHeaderToSliceBuffer(
      header_frame, kFlags0,
      static_cast<uint32_t>(kInitialSmallFrames + kMultiSliceBytes));
  EXPECT_TRUE(assembler.AppendNewDataFrame(header_frame, kNotEndStream).IsOk());
  for (size_t i = 0u; i < kInitialSmallFrames; ++i) {
    EXPECT_TRUE(
        assembler.AppendNewDataFrame(prefix_frames[i], kNotEndStream).IsOk());
  }
  EXPECT_TRUE(
      assembler.AppendNewDataFrame(multi_slice_frame, kEndStream).IsOk());
  EXPECT_EQ(multi_slice_frame.Length(), 0u);

  MessageHandle message = ExpectMessagePayload(
      assembler.ExtractMessage(), kInitialSmallFrames + kMultiSliceBytes,
      kFlags0, absl::StrCat(expected_prefix, expected_tail));
  ASSERT_NE(message, nullptr);
  // Frame 64 (1B) + frame 65 (2B multi-slice) pack into one 3B inline slice
  // after the 62 uncoalesced slices.
  EXPECT_EQ(message->payload()->Count(),
            GrpcMessageAssembler::kMinFramesBeforeCoalescing - 2u + 1u);
  EXPECT_EQ(
      message->payload()->c_slice_at(message->payload()->Count() - 1u).refcount,
      nullptr);
}

///////////////////////////////////////////////////////////////////////////////
// GrpcMessageDisassembler Tests

MessageHandle MakeMessage(const uint32_t flags = kFlags0) {
  SliceBuffer payload;
  payload.Append(Slice::FromCopiedString(kStr1024));
  return Arena::MakePooled<Message>(std::move(payload), flags);
}

TEST(GrpcMessageDisassemblerTest, OneMessageToOneFrame) {
  const size_t expected_size = kGrpcHeaderSizeInBytes + kStr1024.size();
  auto message = MakeMessage();

  const uint32_t stream_id = 1;
  GrpcMessageDisassembler disassembler;
  EXPECT_EQ(disassembler.GetBufferedLength(), 0);
  disassembler.PrepareSingleMessageForSending(std::move(message));
  EXPECT_EQ(disassembler.GetBufferedLength(), expected_size);

  const uint32_t max_length = 1024 * 2;
  Http2DataFrame frame1 =
      disassembler.GenerateNextFrame(stream_id, max_length, kNotEndStream);
  EXPECT_EQ(frame1.stream_id, stream_id);
  EXPECT_EQ(frame1.end_stream, kNotEndStream);
  EXPECT_EQ(frame1.payload.Length(), expected_size);
  EXPECT_EQ(disassembler.GetBufferedLength(), 0);

  GrpcMessageAssembler assembler;
  EXPECT_TRUE(
      assembler.AppendNewDataFrame(frame1.payload, frame1.end_stream).IsOk());
  ExpectMessagePayload(assembler.ExtractMessage(), kStr1024.size(), kFlags0,
                       kStr1024);
  ExpectMessageNull(assembler.ExtractMessage());
}

TEST(GrpcMessageDisassemblerTest, TwoMessageOneFrame) {
  auto message1 = MakeMessage();
  MessageHandle message2 = MakeMessage(GRPC_WRITE_INTERNAL_COMPRESS);
  const size_t expected_size = kGrpcHeaderSizeInBytes + kStr1024.size();

  const uint32_t stream_id = 1;
  GrpcMessageDisassembler disassembler;
  EXPECT_EQ(disassembler.GetBufferedLength(), 0);
  disassembler.PrepareBatchedMessageForSending(std::move(message1));
  EXPECT_EQ(disassembler.GetBufferedLength(), expected_size);
  disassembler.PrepareBatchedMessageForSending(std::move(message2));
  EXPECT_EQ(disassembler.GetBufferedLength(), expected_size * 2);

  const uint32_t max_length = expected_size * 3;
  Http2DataFrame frame1 =
      disassembler.GenerateNextFrame(stream_id, max_length, kNotEndStream);
  EXPECT_EQ(frame1.stream_id, stream_id);
  EXPECT_EQ(frame1.end_stream, kNotEndStream);
  EXPECT_EQ(frame1.payload.Length(), expected_size * 2);
  EXPECT_EQ(disassembler.GetBufferedLength(), 0);

  GrpcMessageAssembler assembler;
  EXPECT_TRUE(
      assembler.AppendNewDataFrame(frame1.payload, frame1.end_stream).IsOk());
  ExpectMessagePayload(assembler.ExtractMessage(), kStr1024.size(), kFlags0,
                       kStr1024);
  ExpectMessagePayload(assembler.ExtractMessage(), kStr1024.size(),
                       GRPC_WRITE_INTERNAL_COMPRESS, kStr1024);
  ExpectMessageNull(assembler.ExtractMessage());
}

TEST(GrpcMessageDisassemblerTest, TwoMessageThreeFrames) {
  auto message1 = MakeMessage();
  auto message2 = MakeMessage();
  const size_t expected_size = kGrpcHeaderSizeInBytes + kStr1024.size();

  const uint32_t stream_id = 1;
  GrpcMessageDisassembler disassembler;
  EXPECT_EQ(disassembler.GetBufferedLength(), 0);
  disassembler.PrepareBatchedMessageForSending(std::move(message1));
  EXPECT_EQ(disassembler.GetBufferedLength(), expected_size);
  disassembler.PrepareBatchedMessageForSending(std::move(message2));
  EXPECT_EQ(disassembler.GetBufferedLength(), expected_size * 2);

  const uint32_t max_length = 1024;
  const uint8_t num_iterations = 3;
  uint32_t counter = 0;
  size_t total_bytes_counter = 0;
  GrpcMessageAssembler assembler;
  while (disassembler.GetBufferedLength() > 0) {
    ++counter;
    Http2DataFrame frame1 =
        disassembler.GenerateNextFrame(stream_id, max_length, kNotEndStream);
    EXPECT_EQ(frame1.stream_id, stream_id);
    EXPECT_EQ(frame1.end_stream, kNotEndStream);
    EXPECT_LE(frame1.payload.Length(), max_length);
    total_bytes_counter += frame1.payload.Length();
    EXPECT_TRUE(
        assembler.AppendNewDataFrame(frame1.payload, frame1.end_stream).IsOk());
  }
  EXPECT_EQ(counter, num_iterations);
  EXPECT_EQ(total_bytes_counter, expected_size * 2);
  ExpectMessagePayload(assembler.ExtractMessage(), kStr1024.size(), kFlags0,
                       kStr1024);
  ExpectMessagePayload(assembler.ExtractMessage(), kStr1024.size(), kFlags0,
                       kStr1024);
  ExpectMessageNull(assembler.ExtractMessage());
}

TEST(GrpcMessageDisassemblerTest, GenerateEmptyEndFrame) {
  const uint32_t stream_id = 1;
  GrpcMessageDisassembler disassembler;
  EXPECT_EQ(disassembler.GetBufferedLength(), 0);

  Http2DataFrame frame = disassembler.GenerateEmptyEndFrame(stream_id);
  EXPECT_EQ(frame.stream_id, stream_id);
  EXPECT_EQ(frame.end_stream, kEndStream);
  EXPECT_EQ(frame.payload.Length(), 0);
  EXPECT_EQ(disassembler.GetBufferedLength(), 0);
}

}  // namespace testing
}  // namespace http2
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

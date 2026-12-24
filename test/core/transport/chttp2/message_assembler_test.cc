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

// Builds non-inlined DATA frame payloads from `raw_payloads` backed by
// `backing_data` with `kFrameHeaderSize`-byte gaps
// between payloads, mirroring PromiseEndpoint::Read via move_first_no_inline.
// Callers must declare `backing_data` and `destroyed` before returned frames
// and assemblers so backing storage outlives all slice references.
std::vector<SliceBuffer> MakeTrackedNonInlinedDataFrames(
    const std::vector<std::string>& raw_payloads, std::string& backing_data,
    bool& destroyed) {
  const auto mark_destroyed = [](void* const user_data) {
    *static_cast<bool*>(user_data) = true;
  };
  size_t total_wire_bytes = 0u;
  for (const std::string& payload : raw_payloads) {
    total_wire_bytes += kFrameHeaderSize + payload.size();
  }
  backing_data.clear();
  backing_data.reserve(total_wire_bytes);
  for (const std::string& payload : raw_payloads) {
    backing_data.append(kFrameHeaderSize, '\0');
    backing_data.append(payload);
  }

  destroyed = false;
  SliceBuffer wire_buffer;
  wire_buffer.Append(Slice(grpc_slice_new_with_user_data(
      backing_data.data(), backing_data.size(), mark_destroyed, &destroyed)));

  std::vector<SliceBuffer> frames;
  frames.reserve(raw_payloads.size());
  for (const std::string& payload : raw_payloads) {
    SliceBuffer header_gap;
    grpc_slice_buffer_move_first_no_inline(wire_buffer.c_slice_buffer(),
                                           kFrameHeaderSize,
                                           header_gap.c_slice_buffer());
    SliceBuffer frame_payload;
    grpc_slice_buffer_move_first_no_inline(wire_buffer.c_slice_buffer(),
                                           payload.size(),
                                           frame_payload.c_slice_buffer());
    EXPECT_EQ(frame_payload.Count(), 1u);
    if (frame_payload.Count() == 1u) {
      EXPECT_NE(frame_payload.c_slice_at(0u).refcount, nullptr);
    }
    frames.push_back(std::move(frame_payload));
  }
  return frames;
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
  // Verifies that 1-byte non-inlined DATA frames coalesce into inline slices
  // from the first frame, eagerly releasing the backing wire buffer while the
  // message is still incomplete.
  constexpr size_t kNumPayloadFrames = 200u;

  // Step 1: Build a tracked backing buffer holding the 5-byte gRPC header plus
  // the first 199 1-byte payload frames, and a second tracked buffer for the
  // final 1-byte payload frame.
  SliceBuffer header_bytes_buf;
  AppendGrpcHeaderToSliceBuffer(header_bytes_buf, kFlags0,
                                static_cast<uint32_t>(kNumPayloadFrames));
  std::vector<std::string> chunk1_raw;
  chunk1_raw.reserve(kNumPayloadFrames);
  chunk1_raw.push_back(header_bytes_buf.JoinIntoString());

  std::string expected_payload;
  expected_payload.reserve(kNumPayloadFrames);
  for (size_t i = 0u; i < kNumPayloadFrames - 1u; ++i) {
    const char ch = static_cast<char>('a' + (i % 26u));
    expected_payload.push_back(ch);
    chunk1_raw.emplace_back(1u, ch);
  }
  const char last_ch =
      static_cast<char>('a' + ((kNumPayloadFrames - 1u) % 26u));
  expected_payload.push_back(last_ch);
  const std::vector<std::string> chunk2_raw = {std::string(1u, last_ch)};

  std::string chunk1_backing;
  bool chunk1_destroyed = false;
  std::string chunk2_backing;
  bool chunk2_destroyed = false;
  std::vector<SliceBuffer> chunk1_frames = MakeTrackedNonInlinedDataFrames(
      chunk1_raw, chunk1_backing, chunk1_destroyed);
  std::vector<SliceBuffer> chunk2_frames = MakeTrackedNonInlinedDataFrames(
      chunk2_raw, chunk2_backing, chunk2_destroyed);
  ASSERT_FALSE(chunk1_destroyed);
  ASSERT_FALSE(chunk2_destroyed);

  // Step 2: Feed all frames from chunk 1. The message is still incomplete, so
  // chunk 1's backing buffer must already be released before ExtractMessage().
  GrpcMessageAssembler assembler;
  for (size_t i = 0u; i < chunk1_frames.size(); ++i) {
    EXPECT_TRUE(
        assembler.AppendNewDataFrame(chunk1_frames[i], kNotEndStream).IsOk());
    EXPECT_EQ(chunk1_frames[i].Length(), 0u);
    ExpectMessageNull(assembler.ExtractMessage());
  }
  EXPECT_TRUE(chunk1_destroyed);

  // Step 3: Feed the final 1-byte frame, verify chunk 2 is released before
  // ExtractMessage(), and verify the exact coalesced slice layout.
  EXPECT_TRUE(
      assembler.AppendNewDataFrame(chunk2_frames[0u], kEndStream).IsOk());
  EXPECT_EQ(chunk2_frames[0u].Length(), 0u);
  EXPECT_TRUE(chunk2_destroyed);

  MessageHandle message = ExpectMessagePayload(
      assembler.ExtractMessage(), kNumPayloadFrames, kFlags0, expected_payload);
  ASSERT_NE(message, nullptr);

  // Frame 0 (5B header) and all 1B payload frames pack sequentially into
  // GRPC_SLICE_INLINED_SIZE inline slices; stripping the 5B header leaves the
  // remainder of the first inline slice plus all subsequent inline slices.
  constexpr size_t kExpectedSliceCount =
      (kGrpcHeaderSizeInBytes + kNumPayloadFrames + GRPC_SLICE_INLINED_SIZE -
       1u) /
      GRPC_SLICE_INLINED_SIZE;
  ASSERT_EQ(message->payload()->Count(), kExpectedSliceCount);
  for (size_t i = 0u; i < message->payload()->Count(); ++i) {
    EXPECT_EQ(message->payload()->c_slice_at(i).refcount, nullptr);
  }
  ExpectMessageNull(assembler.ExtractMessage());
}

TEST(GrpcMessageAssemblerTest, CoalescesSmallTailFramesAfterLargeFrame) {
  // Verifies that a large leading frame stays zero-copy (refcounted) while
  // subsequent small frames coalesce into new inline slices after it and
  // eagerly release their backing buffer before ExtractMessage().
  constexpr size_t kLargeChunkBytes = 4096u;
  constexpr size_t kNumSmallFrames = 30u;
  const std::string large_chunk(kLargeChunkBytes, 'x');
  std::vector<std::string> small_raw;
  small_raw.reserve(kNumSmallFrames);
  std::string small_payload;
  small_payload.reserve(kNumSmallFrames);
  for (size_t i = 0u; i < kNumSmallFrames; ++i) {
    const char ch = static_cast<char>('a' + (i % 26u));
    small_payload.push_back(ch);
    small_raw.emplace_back(1u, ch);
  }

  std::string small_backing;
  bool small_destroyed = false;
  std::vector<SliceBuffer> small_frames = MakeTrackedNonInlinedDataFrames(
      small_raw, small_backing, small_destroyed);
  ASSERT_FALSE(small_destroyed);

  GrpcMessageAssembler assembler;
  SliceBuffer first_frame;
  AppendHeaderAndPartialMessage(
      first_frame, kFlags0,
      static_cast<uint32_t>(kLargeChunkBytes + kNumSmallFrames), large_chunk);
  EXPECT_TRUE(assembler.AppendNewDataFrame(first_frame, kNotEndStream).IsOk());
  for (size_t i = 0u; i < kNumSmallFrames; ++i) {
    const bool is_last = (i + 1u == kNumSmallFrames);
    EXPECT_TRUE(assembler.AppendNewDataFrame(small_frames[i], is_last).IsOk());
    EXPECT_EQ(small_frames[i].Length(), 0u);
  }
  EXPECT_TRUE(small_destroyed);

  MessageHandle message = ExpectMessagePayload(
      assembler.ExtractMessage(), kLargeChunkBytes + kNumSmallFrames, kFlags0,
      absl::StrCat(large_chunk, small_payload));
  ASSERT_NE(message, nullptr);
  constexpr size_t kExpectedInlineTailSlices =
      (kNumSmallFrames + GRPC_SLICE_INLINED_SIZE - 1u) /
      GRPC_SLICE_INLINED_SIZE;
  ASSERT_EQ(message->payload()->Count(), 1u + kExpectedInlineTailSlices);
  EXPECT_NE(message->payload()->c_slice_at(0u).refcount, nullptr);
  for (size_t i = 1u; i < message->payload()->Count(); ++i) {
    EXPECT_EQ(message->payload()->c_slice_at(i).refcount, nullptr);
  }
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

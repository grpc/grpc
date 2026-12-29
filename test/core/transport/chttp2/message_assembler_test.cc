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

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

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

void ExpectMessagePayload(ValueOrHttp2Status<MessageHandle>&& result,
                          const size_t expect_length, const uint32_t flags,
                          absl::string_view str) {
  EXPECT_TRUE(result.IsOk());
  MessageHandle message = TakeValue(std::move(result));
  EXPECT_EQ(message->payload()->Length(), expect_length);
  EXPECT_EQ(message->flags(), flags);
  EXPECT_STREQ(message->payload()->JoinIntoString().c_str(),
               std::string(str).c_str());
}

void ExpectStreamError(const ValueOrHttp2Status<MessageHandle>& result,
                       const Http2ErrorCode expected_code,
                       absl::string_view expected_message) {
  ASSERT_FALSE(result.IsOk());
  ASSERT_EQ(result.GetErrorType(), Http2Status::Http2ErrorType::kStreamError);
  EXPECT_EQ(result.GetStreamErrorCode(), expected_code);
  EXPECT_EQ(result.GetAbslStreamError().message(), expected_message);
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

TEST(GrpcMessageAssemblerTest, RejectsOversizedMessageOnPartialFirstFrame) {
  // Verifies that ExtractMessage rejects a message whose declared length
  // exceeds max_recv_message_length as soon as the 5-byte header arrives,
  // without waiting for the remaining payload, and clears buffered bytes.
  {
    GrpcMessageAssembler assembler;
    SliceBuffer frame;
    AppendHeaderAndPartialMessage(frame, kFlags0, /*length=*/100, "ab");
    ASSERT_TRUE(assembler.AppendNewDataFrame(frame, kNotEndStream).IsOk());
    ValueOrHttp2Status<MessageHandle> result =
        assembler.ExtractMessage(/*max_recv_message_length=*/5,
                                 /*is_client=*/false);
    ExpectStreamError(result, Http2ErrorCode::kEnhanceYourCalm,
                      "SERVER: Received message larger than max (100 vs. 5)");
    EXPECT_EQ(result.GetAbslStreamError().code(),
              absl::StatusCode::kResourceExhausted);
    // Buffer was cleared, so a subsequent empty END_STREAM is not flagged as an
    // incomplete frame.
    SliceBuffer empty;
    ASSERT_TRUE(assembler.AppendNewDataFrame(empty, kEndStream).IsOk());
    ExpectMessageNull(assembler.ExtractMessage());
  }

  {
    GrpcMessageAssembler assembler;
    SliceBuffer frame;
    AppendHeaderAndPartialMessage(frame, kFlags0, /*length=*/100, "ab");
    ASSERT_TRUE(assembler.AppendNewDataFrame(frame, kNotEndStream).IsOk());
    ValueOrHttp2Status<MessageHandle> result =
        assembler.ExtractMessage(/*max_recv_message_length=*/5,
                                 /*is_client=*/true);
    ExpectStreamError(result, Http2ErrorCode::kEnhanceYourCalm,
                      "CLIENT: Received message larger than max (100 vs. 5)");
    EXPECT_EQ(result.GetAbslStreamError().code(),
              absl::StatusCode::kResourceExhausted);
  }
}

TEST(GrpcMessageAssemblerTest, RejectsOversizedMessageWithSplitHeader) {
  // Verifies that an oversized message whose 5-byte gRPC header is split across
  // two DATA frames is rejected once the 5th header byte arrives.
  SliceBuffer full_header;
  AppendGrpcHeaderToSliceBuffer(full_header, kFlags0, /*length=*/100);
  SliceBuffer frame1;
  full_header.MoveFirstNBytesIntoSliceBuffer(2, frame1);
  full_header.Append(Slice::FromCopiedString("xy"));

  GrpcMessageAssembler assembler;
  ASSERT_TRUE(assembler.AppendNewDataFrame(frame1, kNotEndStream).IsOk());
  ExpectMessageNull(assembler.ExtractMessage(/*max_recv_message_length=*/5,
                                             /*is_client=*/false));
  ASSERT_TRUE(assembler.AppendNewDataFrame(full_header, kNotEndStream).IsOk());
  ExpectStreamError(assembler.ExtractMessage(/*max_recv_message_length=*/5,
                                             /*is_client=*/false),
                    Http2ErrorCode::kEnhanceYourCalm,
                    "SERVER: Received message larger than max (100 vs. 5)");
}

TEST(GrpcMessageAssemblerTest, RejectsSecondOversizedMessageInSameFrame) {
  // Verifies that when a valid message and a partial oversized message share
  // one DATA frame, the first message is extracted and the second is rejected.
  SliceBuffer frame;
  AppendHeaderAndMessage(frame, "ok!!");
  AppendHeaderAndPartialMessage(frame, kFlags0, /*length=*/100, "ab");

  GrpcMessageAssembler assembler;
  ASSERT_TRUE(assembler.AppendNewDataFrame(frame, kNotEndStream).IsOk());
  ExpectMessagePayload(assembler.ExtractMessage(/*max_recv_message_length=*/10,
                                                /*is_client=*/false),
                       4, kFlags0, "ok!!");
  ExpectStreamError(assembler.ExtractMessage(/*max_recv_message_length=*/10,
                                             /*is_client=*/false),
                    Http2ErrorCode::kEnhanceYourCalm,
                    "SERVER: Received message larger than max (100 vs. 10)");
}

TEST(GrpcMessageAssemblerTest, AllowsExactLimitAndUnlimited) {
  // Verifies that messages equal to max_recv_message_length pass, and nullopt
  // imposes no limit.
  GrpcMessageAssembler assembler;
  SliceBuffer frame1;
  AppendHeaderAndMessage(frame1, "12345");
  ASSERT_TRUE(assembler.AppendNewDataFrame(frame1, kNotEndStream).IsOk());
  ExpectMessagePayload(assembler.ExtractMessage(/*max_recv_message_length=*/5,
                                                /*is_client=*/false),
                       5, kFlags0, "12345");

  SliceBuffer frame2;
  AppendHeaderAndMessage(frame2, kStr1024);
  ASSERT_TRUE(assembler.AppendNewDataFrame(frame2, kEndStream).IsOk());
  ExpectMessagePayload(
      assembler.ExtractMessage(/*max_recv_message_length=*/std::nullopt,
                               /*is_client=*/false),
      kStr1024.size(), kFlags0, kStr1024);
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

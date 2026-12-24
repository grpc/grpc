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

#include "src/core/ext/transport/chttp2/transport/header_assembler.h"

#include <grpc/grpc.h>
#include <grpc/slice.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "src/core/call/metadata_batch.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/hpack_encoder.h"
#include "src/core/ext/transport/chttp2/transport/hpack_parser.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/util/grpc_check.h"
#include "test/core/transport/chttp2/http2_common_test_inputs.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/random/random.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace http2 {
namespace testing {

using ::testing::Combine;
using ::testing::ValuesIn;

static_assert(
    !std::is_default_constructible_v<HeaderAssembler::ParseHeaderArgs>);
static_assert(std::is_trivially_copyable_v<HeaderAssembler::ParseHeaderArgs>);

//  headers: generated from simple_request.headers
constexpr absl::string_view kSimpleRequestEncoded =
    "\x10\x05:path\x08/foo/bar"
    "\x10\x07:scheme\x04http"
    "\x10\x07:method\x04POST"
    "\x10\x0a:authority\x09localhost"
    "\x10\x0c"
    "content-type\x10"
    "application/grpc"
    "\x10\x14grpc-accept-encoding\x15identity,deflate,gzip"
    "\x10\x02te\x08trailers"
    "\x10\x0auser-agent\x17grpc-c/0.12.0.0 (linux)";

constexpr size_t kSimpleRequestEncodedLen = 190;

constexpr absl::string_view kSimpleRequestEncodedPart1 =
    "\x10\x05:path\x08/foo/bar"
    "\x10\x07:scheme\x04http"
    "\x10\x07:method\x04POST";

constexpr size_t kSimpleRequestEncodedPart1Len = 44;

constexpr absl::string_view kSimpleRequestEncodedPart2 =
    "\x10\x0a:authority\x09localhost"
    "\x10\x0c"
    "content-type\x10"
    "application/grpc";

constexpr size_t kSimpleRequestEncodedPart2Len = 53;

constexpr absl::string_view kSimpleRequestEncodedPart3 =
    "\x10\x14grpc-accept-encoding\x15identity,deflate,gzip"
    "\x10\x02te\x08trailers"
    "\x10\x0auser-agent\x17grpc-c/0.12.0.0 (linux)";

constexpr size_t kSimpleRequestEncodedPart3Len = 93;

constexpr size_t kSimpleRequestDecodedLen = 224;

bool ValidateMetadataContents(grpc_metadata_batch* metadata) {
  if (metadata->DebugString().length() != kSimpleRequestDecodedLen) {
    return false;
  }
  auto* user_agent = metadata->get_pointer(UserAgentMetadata());
  if (!user_agent ||
      user_agent->as_string_view() != "grpc-c/0.12.0.0 (linux)") {
    return false;
  }
  auto* authority = metadata->get_pointer(HttpAuthorityMetadata());
  if (!authority || authority->as_string_view() != "localhost") {
    return false;
  }
  auto* path = metadata->get_pointer(HttpPathMetadata());
  if (!path || path->as_string_view() != "/foo/bar") {
    return false;
  }
  auto* accept_encoding = metadata->get_pointer(GrpcAcceptEncodingMetadata());
  if (!accept_encoding ||
      accept_encoding->ToString() != "identity, deflate, gzip") {
    return false;
  }
  auto* te = metadata->get_pointer(TeMetadata());
  if (!te || *te != TeMetadata::kTrailers) {
    return false;
  }
  auto* content_type = metadata->get_pointer(ContentTypeMetadata());
  if (!content_type || *content_type != ContentTypeMetadata::kApplicationGrpc) {
    return false;
  }
  auto* scheme = metadata->get_pointer(HttpSchemeMetadata());
  if (!scheme || *scheme != HttpSchemeMetadata::kHttp) {
    return false;
  }
  auto* method = metadata->get_pointer(HttpMethodMetadata());
  if (!method || *method != HttpMethodMetadata::kPost) {
    return false;
  }
  auto* status_from_wire = metadata->get_pointer(GrpcStatusFromWire());
  return status_from_wire && *status_from_wire;
}

class HeaderAssemblerDisassemblerTest
    : public ::testing::TestWithParam<std::tuple<bool, bool>> {
 public:
  bool test_param_allow_true_binary_metadata() const {
    return std::get<0>(GetParam());
  }
  bool test_param_is_client() const { return std::get<1>(GetParam()); }
};

TEST_P(HeaderAssemblerDisassemblerTest, TestTheTestData) {
  EXPECT_EQ(std::string(kSimpleRequestEncoded).size(),
            kSimpleRequestEncodedLen);
  EXPECT_EQ(std::string(kSimpleRequestEncodedPart1).size(),
            kSimpleRequestEncodedPart1Len);
  EXPECT_EQ(std::string(kSimpleRequestEncodedPart2).size(),
            kSimpleRequestEncodedPart2Len);
  EXPECT_EQ(std::string(kSimpleRequestEncodedPart3).size(),
            kSimpleRequestEncodedPart3Len);
  const size_t sum =
      (kSimpleRequestEncodedPart1Len + kSimpleRequestEncodedPart2Len +
       kSimpleRequestEncodedPart3Len);
  EXPECT_EQ(kSimpleRequestEncodedLen, sum);
}

///////////////////////////////////////////////////////////////////////////////
// HeaderAssembler - Test One Header Frame

void ValidateOneHeader(const uint32_t stream_id, HPackParser& parser,
                       HeaderAssembler& assembler, const bool end_headers) {
  EXPECT_EQ(assembler.GetBufferedHeadersLength(), 0u);
  EXPECT_EQ(assembler.IsReady(), false);

  Http2HeaderFrame header = GenerateHeaderFrame(
      kSimpleRequestEncoded, stream_id, /*end_headers=*/end_headers,
      /*end_stream=*/false);
  Http2Status status = assembler.AppendFrame(header);
  EXPECT_TRUE(status.IsOk());
  EXPECT_EQ(assembler.GetBufferedHeadersLength(), kSimpleRequestEncodedLen);

  if (end_headers) {
    EXPECT_EQ(assembler.IsReady(), true);
    Http2Settings default_settings;
    ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>> result =
        assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                               /*max_header_list_size_soft_limit=*/
                               default_settings.max_header_list_size(),
                               /*max_header_list_size_hard_limit=*/
                               default_settings.max_header_list_size(),
                               /*call_tracer=*/nullptr);
    EXPECT_TRUE(result.IsOk());
    Arena::PoolPtr<grpc_metadata_batch> metadata = TakeValue(std::move(result));
    EXPECT_TRUE(ValidateMetadataContents(metadata.get()));
  }
}

TEST_P(HeaderAssemblerDisassemblerTest, ValidOneHeaderFrame) {
  // 1. Correctly read a HTTP2 header that is sent in one HTTP2 HEADERS frame.
  // 2. Validate output of GetBufferedHeadersLength
  // 3. Validate the contents of the Metadata.
  const uint32_t stream_id = 0x7fffffff;
  HPackParser parser;
  HeaderAssembler assembler(test_param_is_client());
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(
      test_param_allow_true_binary_metadata());
  assembler.SetStreamId(stream_id);
  ValidateOneHeader(stream_id, parser, assembler, /*end_headers=*/true);
}

TEST_P(HeaderAssemblerDisassemblerTest, InvalidAssemblerNotReady1) {
  // Crash on invalid API usage.
  // If we try to read the Header before END_HEADERS is received.
  const uint32_t stream_id = 0x12345678;
  HPackParser parser;
  HeaderAssembler assembler(test_param_is_client());
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(
      test_param_allow_true_binary_metadata());
  assembler.SetStreamId(stream_id);
  Http2HeaderFrame header = GenerateHeaderFrame(
      kSimpleRequestEncoded, stream_id, /*end_headers=*/false,
      /*end_stream=*/false);
  EXPECT_EQ(assembler.GetBufferedHeadersLength(), 0u);
  EXPECT_EQ(assembler.IsReady(), false);

  Http2Status status = assembler.AppendFrame(header);
  EXPECT_TRUE(status.IsOk());

  EXPECT_EQ(assembler.GetBufferedHeadersLength(), kSimpleRequestEncodedLen);
  // MUST be false when end_headers is false.
  EXPECT_EQ(assembler.IsReady(), false);

#ifndef NDEBUG
  ASSERT_DEATH(
      {
        Http2Settings default_settings;
        GRPC_UNUSED ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>>
            result =
                assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                                       /*max_header_list_size_soft_limit=*/
                                       default_settings.max_header_list_size(),
                                       /*max_header_list_size_hard_limit=*/
                                       default_settings.max_header_list_size(),
                                       /*call_tracer=*/nullptr);
      },
      "");
#endif
}

///////////////////////////////////////////////////////////////////////////////
// HeaderAssembler - Test One Header Two Continuation Frames

void ValidateOneHeaderTwoContinuation(const uint32_t stream_id,
                                      HPackParser& parser,
                                      HeaderAssembler& assembler,
                                      const bool end_stream) {
  Http2HeaderFrame header = GenerateHeaderFrame(
      kSimpleRequestEncodedPart1, stream_id, /*end_headers=*/false, end_stream);
  Http2ContinuationFrame continuation1 = GenerateContinuationFrame(
      kSimpleRequestEncodedPart2, stream_id, /*end_headers=*/false);
  Http2ContinuationFrame continuation2 = GenerateContinuationFrame(
      kSimpleRequestEncodedPart3, stream_id, /*end_headers=*/true);

  EXPECT_EQ(assembler.GetBufferedHeadersLength(), 0u);
  EXPECT_EQ(assembler.IsReady(), false);

  size_t expected_size = kSimpleRequestEncodedPart1Len;
  Http2Status status = assembler.AppendFrame(header);
  EXPECT_TRUE(status.IsOk());
  EXPECT_EQ(assembler.GetBufferedHeadersLength(), expected_size);
  EXPECT_EQ(assembler.IsReady(), false);

  expected_size += kSimpleRequestEncodedPart2Len;
  Http2Status status1 = assembler.AppendFrame(continuation1);
  EXPECT_TRUE(status1.IsOk());
  EXPECT_EQ(assembler.GetBufferedHeadersLength(), expected_size);
  EXPECT_EQ(assembler.IsReady(), false);

  expected_size += kSimpleRequestEncodedPart3Len;
  Http2Status status2 = assembler.AppendFrame(continuation2);
  EXPECT_TRUE(status2.IsOk());
  EXPECT_EQ(assembler.GetBufferedHeadersLength(), expected_size);
  EXPECT_EQ(assembler.IsReady(), true);

  Http2Settings default_settings;
  ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>> result =
      assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                             /*max_header_list_size_soft_limit=*/
                             default_settings.max_header_list_size(),
                             /*max_header_list_size_hard_limit=*/
                             default_settings.max_header_list_size(),
                             /*call_tracer=*/nullptr);

  EXPECT_TRUE(result.IsOk());
  Arena::PoolPtr<grpc_metadata_batch> metadata = TakeValue(std::move(result));
  EXPECT_TRUE(ValidateMetadataContents(metadata.get()));
}

TEST_P(HeaderAssemblerDisassemblerTest, ValidOneHeaderTwoContinuationFrame) {
  // 1. Correctly read and parse one Header and two Continuation Frames.
  // 2. Validate output of GetBufferedHeadersLength after each frame.
  // 3. Validate the contents of the Metadata.
  const uint32_t stream_id = 0x78654321;
  HPackParser parser;
  HeaderAssembler assembler(test_param_is_client());
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(
      test_param_allow_true_binary_metadata());
  assembler.SetStreamId(stream_id);
  ValidateOneHeaderTwoContinuation(stream_id, parser, assembler,
                                   /*end_stream=*/false);
}

TEST_P(HeaderAssemblerDisassemblerTest, InvalidAssemblerNotReady2) {
  // Crash on invalid API usage.
  // If we try to read the Metadata before END_HEADERS is received.
  const uint32_t stream_id = 1111;
  HPackParser parser;
  HeaderAssembler assembler(test_param_is_client());
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(
      test_param_allow_true_binary_metadata());
  assembler.SetStreamId(stream_id);
  Http2HeaderFrame header =
      GenerateHeaderFrame(kSimpleRequestEncodedPart1, stream_id,
                          /*end_headers=*/false, /*end_stream=*/false);
  Http2ContinuationFrame continuation1 = GenerateContinuationFrame(
      kSimpleRequestEncodedPart2, stream_id, /*end_headers=*/false);

  EXPECT_EQ(assembler.GetBufferedHeadersLength(), 0u);
  EXPECT_EQ(assembler.IsReady(), false);

  Http2Status status = assembler.AppendFrame(header);
  EXPECT_TRUE(status.IsOk());
  EXPECT_EQ(assembler.GetBufferedHeadersLength(),
            kSimpleRequestEncodedPart1Len);
  EXPECT_EQ(assembler.IsReady(), false);

  Http2Status status1 = assembler.AppendFrame(continuation1);
  EXPECT_TRUE(status1.IsOk());
  EXPECT_EQ(assembler.GetBufferedHeadersLength(),
            kSimpleRequestEncodedPart1Len + kSimpleRequestEncodedPart2Len);
  EXPECT_EQ(assembler.IsReady(), false);
#ifndef NDEBUG
  ASSERT_DEATH(
      {
        Http2Settings default_settings;
        GRPC_UNUSED ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>>
            result =
                assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                                       /*max_header_list_size_soft_limit=*/
                                       default_settings.max_header_list_size(),
                                       /*max_header_list_size_hard_limit=*/
                                       default_settings.max_header_list_size(),
                                       /*call_tracer=*/nullptr);
      },
      "");
#endif
}

///////////////////////////////////////////////////////////////////////////////
// HeaderAssembler - Test Other Valid incoming frames

TEST_P(HeaderAssemblerDisassemblerTest, ValidTwoHeaderFrames) {
  // This scenario represents a case where the sender sends Initial Metadata and
  // Trailing Metadata after that. Without any messages.
  // 1. Correctly read a HTTP2 header that is sent in one HTTP2 HEADERS frame.
  // 2. Validate output of GetBufferedHeadersLength
  // 3. Validate the contents of the Metadata.
  // 4. Do all the above for the second HEADERS frame.
  const uint32_t stream_id = 1111;
  HPackParser parser;
  HeaderAssembler assembler(test_param_is_client());
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(
      test_param_allow_true_binary_metadata());
  assembler.SetStreamId(stream_id);
  ValidateOneHeader(stream_id, parser, assembler, /*end_headers=*/true);
  assembler.SetStreamId(stream_id);
  ValidateOneHeader(stream_id, parser, assembler, /*end_headers=*/true);
}

TEST_P(HeaderAssemblerDisassemblerTest, ValidMultipleHeadersAndContinuations) {
  // This scenario represents a case where the sender sends Initial Metadata and
  // Trailing Metadata after that. Without any messages.
  // 1. Correctly read all the Header and Continuation frames.
  // 2. Validate output of GetBufferedHeadersLength at each step.
  // 3. Validate the contents of the Metadata.
  // 4. Do all the above for the second set of Header and Continuation frames.
  const uint32_t stream_id = 1111;
  HPackParser parser;
  HeaderAssembler assembler(test_param_is_client());
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(
      test_param_allow_true_binary_metadata());
  assembler.SetStreamId(stream_id);
  ValidateOneHeaderTwoContinuation(stream_id, parser, assembler,
                                   /*end_stream=*/false);
  assembler.SetStreamId(stream_id);
  ValidateOneHeaderTwoContinuation(stream_id, parser, assembler,
                                   /*end_stream=*/true);
}

TEST_P(HeaderAssemblerDisassemblerTest, ReusableForDifferentStreams) {
  // Ensure that HeaderAssembler can be correctly re-used multiple times
  // for different streams.
  // 1. Correctly read and parse Header and Continuation frames for stream 1.
  // 2. Re-initialize the same assembler for stream 2.
  // 3. Correctly read and parse Header and Continuation frames for stream 2.
  const uint32_t stream_id_1 = 1112;
  const uint32_t stream_id_2 = 2222;
  HPackParser parser;
  HeaderAssembler assembler(test_param_is_client());
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(
      test_param_allow_true_binary_metadata());

  assembler.SetStreamId(stream_id_1);
  ValidateOneHeaderTwoContinuation(stream_id_1, parser, assembler,
                                   /*end_stream=*/false);

  // Initialize for a different stream
  assembler.SetStreamId(stream_id_2);
  ValidateOneHeaderTwoContinuation(stream_id_2, parser, assembler,
                                   /*end_stream=*/false);
}

///////////////////////////////////////////////////////////////////////////////
// HeaderDisassembler - Helpers

constexpr uint32_t kEncodedMetadataLen = 166;

Arena::PoolPtr<grpc_metadata_batch> GenerateMetadata(
    const uint32_t stream_id, bool is_trailing_metadata, HPackParser& parser,
    const bool allow_true_binary_metadata, const bool is_client) {
  HeaderAssembler assembler(is_client);
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(allow_true_binary_metadata);
  assembler.SetStreamId(stream_id);
  Http2HeaderFrame header = GenerateHeaderFrame(
      kSimpleRequestEncoded, stream_id, /*end_headers=*/true,
      /*end_stream=*/is_trailing_metadata);
  EXPECT_EQ(header.payload.Length(), kSimpleRequestEncodedLen);

  Http2Status status = assembler.AppendFrame(header);
  Http2Settings default_settings;
  ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>> result =
      assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                             /*max_header_list_size_soft_limit=*/
                             default_settings.max_header_list_size(),
                             /*max_header_list_size_hard_limit=*/
                             default_settings.max_header_list_size(),
                             /*call_tracer=*/nullptr);
  Arena::PoolPtr<grpc_metadata_batch> metadata = TakeValue(std::move(result));
  EXPECT_TRUE(ValidateMetadataContents(metadata.get()));
  return metadata;
}

void ExpectBufferLengths(HeaderDisassembler& disassembler,
                         const size_t expected_len) {
  EXPECT_EQ(disassembler.TestOnlyGetMainBufferLength(), expected_len);
  EXPECT_EQ(disassembler.GetBufferedLength(), expected_len);
}

void ValidateHeaderFrame(Http2Frame&& frame, const bool is_trailing_metadata,
                         const bool is_end_headers,
                         const size_t expected_length) {
  EXPECT_TRUE(std::holds_alternative<Http2HeaderFrame>(frame));
  Http2HeaderFrame& header = std::get<Http2HeaderFrame>(frame);
  EXPECT_EQ(header.end_headers, is_end_headers);
  EXPECT_EQ(header.end_stream, is_trailing_metadata);
  EXPECT_EQ(header.payload.Length(), expected_length);
}

void OneMetadataInOneFrame(const uint32_t stream_id,
                           HeaderDisassembler& disassembler,
                           const bool is_trailing_metadata, HPackParser& parser,
                           HPackCompressor& encoder,
                           const uint32_t expected_len1,
                           const bool allow_true_binary_metadata,
                           const bool is_client) {
  Arena::PoolPtr<grpc_metadata_batch> metadata =
      GenerateMetadata(stream_id, is_trailing_metadata, parser,
                       allow_true_binary_metadata, is_client);
  disassembler.PrepareForSending(std::move(metadata), encoder);
  ExpectBufferLengths(disassembler, expected_len1);

  uint8_t count = 0;
  while (disassembler.HasMoreData()) {
    ++count;
    bool is_end_headers = false;
    Http2Frame frame = disassembler.GetNextFrame(expected_len1, is_end_headers);
    EXPECT_EQ(is_end_headers, true);

    ValidateHeaderFrame(std::move(frame), is_trailing_metadata,
                        /*is_end_headers=*/true, expected_len1);
    ExpectBufferLengths(disassembler, 0u);

    EXPECT_EQ(count, 1);
  }
}

void OneMetadataInThreeFrames(const uint32_t stream_id,
                              HeaderDisassembler& disassembler,
                              const bool is_trailing_metadata,
                              HPackParser& parser, HPackCompressor& encoder,
                              bool allow_true_binary_metadata,
                              const bool is_client) {
  const uint8_t frame_length = (kEncodedMetadataLen / 2) - 1;
  const uint8_t last_frame_size = 2;
  Arena::PoolPtr<grpc_metadata_batch> metadata =
      GenerateMetadata(stream_id, is_trailing_metadata, parser,
                       allow_true_binary_metadata, is_client);
  disassembler.PrepareForSending(std::move(metadata), encoder);
  ExpectBufferLengths(disassembler, kEncodedMetadataLen);

  const uint8_t expected_number_of_frames = 3;
  int8_t remaining_length = kEncodedMetadataLen;
  uint8_t count = 0;
  bool is_end_headers = false;
  if (disassembler.HasMoreData()) {
    ++count;
    Http2Frame frame = disassembler.GetNextFrame(frame_length, is_end_headers);
    EXPECT_EQ(is_end_headers, false);

    ValidateHeaderFrame(std::move(frame), is_trailing_metadata,
                        /*is_end_headers=*/false, frame_length);

    remaining_length -= frame_length;
    ExpectBufferLengths(disassembler, remaining_length);
  }
  while (disassembler.HasMoreData()) {
    ++count;
    remaining_length = std::max(remaining_length - frame_length, 0);
    Http2Frame frame = disassembler.GetNextFrame(frame_length, is_end_headers);
    EXPECT_EQ(is_end_headers, (count == expected_number_of_frames));

    EXPECT_TRUE(std::holds_alternative<Http2ContinuationFrame>(frame));
    Http2ContinuationFrame& continuation =
        std::get<Http2ContinuationFrame>(frame);
    EXPECT_EQ(continuation.end_headers, (count == expected_number_of_frames));
    EXPECT_EQ(
        continuation.payload.Length(),
        (count == expected_number_of_frames ? last_frame_size : frame_length));

    ExpectBufferLengths(disassembler, remaining_length);
  }
  EXPECT_EQ(count, expected_number_of_frames);
}

///////////////////////////////////////////////////////////////////////////////
// HeaderDisassembler Tests Initial Metadata Only

TEST_P(HeaderAssemblerDisassemblerTest, OneInitialMetadataInOneFrame) {
  const uint32_t stream_id = 1;
  HeaderDisassembler disassembler(/*is_trailing_metadata=*/false);
  disassembler.Initialize(stream_id, test_param_allow_true_binary_metadata());
  HPackParser parser;
  HPackCompressor encoder;
  OneMetadataInOneFrame(
      stream_id, disassembler,
      /*is_trailing_metadata=*/false, parser, encoder, kEncodedMetadataLen,
      test_param_allow_true_binary_metadata(), test_param_is_client());
}

TEST_P(HeaderAssemblerDisassemblerTest, OneInitialMetadataInThreeFrames) {
  const uint32_t stream_id = 3;
  HeaderDisassembler disassembler(/*is_trailing_metadata=*/false);
  disassembler.Initialize(stream_id, test_param_allow_true_binary_metadata());
  HPackParser parser;
  HPackCompressor encoder;
  OneMetadataInThreeFrames(stream_id, disassembler,
                           /*is_trailing_metadata=*/false, parser, encoder,
                           test_param_allow_true_binary_metadata(),
                           test_param_is_client());
}

///////////////////////////////////////////////////////////////////////////////
// HeaderDisassembler Tests Trailing Metadata Only

TEST_P(HeaderAssemblerDisassemblerTest, OneTrailingMetadataInOneFrame) {
  const uint32_t stream_id = 0x7fffffff;
  HeaderDisassembler disassembler(/*is_trailing_metadata=*/true);
  disassembler.Initialize(stream_id, test_param_allow_true_binary_metadata());
  HPackParser parser;
  HPackCompressor encoder;
  OneMetadataInOneFrame(stream_id, disassembler, /*is_trailing_metadata=*/true,
                        parser, encoder, kEncodedMetadataLen,
                        test_param_allow_true_binary_metadata(),
                        test_param_is_client());
}

TEST_P(HeaderAssemblerDisassemblerTest, OneTrailingMetadataInThreeFrames) {
  const uint32_t stream_id = 0x0fffffff;
  HeaderDisassembler disassembler(/*is_trailing_metadata=*/true);
  disassembler.Initialize(stream_id, test_param_allow_true_binary_metadata());
  HPackParser parser;
  HPackCompressor encoder;
  OneMetadataInThreeFrames(stream_id, disassembler,
                           /*is_trailing_metadata=*/true, parser, encoder,
                           test_param_allow_true_binary_metadata(),
                           test_param_is_client());
}

///////////////////////////////////////////////////////////////////////////////
// HeaderDisassembler Tests Initial and Trailing Metadata

TEST_P(HeaderAssemblerDisassemblerTest, OneInitialAndOneTrailingMetadata) {
  const uint32_t stream_id = 0x1111;
  HeaderDisassembler disassembler_initial(/*is_trailing_metadata=*/false);
  disassembler_initial.Initialize(stream_id,
                                  test_param_allow_true_binary_metadata());
  HeaderDisassembler disassembler_trailing(/*is_trailing_metadata=*/true);
  disassembler_trailing.Initialize(stream_id,
                                   test_param_allow_true_binary_metadata());
  HPackParser parser;
  HPackCompressor encoder;
  OneMetadataInOneFrame(
      stream_id, disassembler_initial,
      /*is_trailing_metadata=*/false, parser, encoder, kEncodedMetadataLen,
      test_param_allow_true_binary_metadata(), test_param_is_client());
  // Because we are sending the same metadata payload 2 times, the encoder just
  // compresses it to a 8 byte header
  OneMetadataInOneFrame(stream_id, disassembler_trailing,
                        /*is_trailing_metadata=*/true, parser, encoder, 8,
                        test_param_allow_true_binary_metadata(),
                        test_param_is_client());
}

TEST_P(HeaderAssemblerDisassemblerTest,
       OneInitialAndOneTrailingMetadataInFourFrames) {
  const uint32_t stream_id = 0x1111;
  HeaderDisassembler disassembler_initial(/*is_trailing_metadata=*/false);
  disassembler_initial.Initialize(stream_id,
                                  test_param_allow_true_binary_metadata());
  HeaderDisassembler disassembler_trailing(/*is_trailing_metadata=*/true);
  disassembler_trailing.Initialize(stream_id,
                                   test_param_allow_true_binary_metadata());
  HPackParser parser;
  HPackCompressor encoder;
  OneMetadataInThreeFrames(stream_id, disassembler_initial,
                           /*is_trailing_metadata=*/false, parser, encoder,
                           test_param_allow_true_binary_metadata(),
                           test_param_is_client());
  // Because we are sending the same metadata payload 2 times, the encoder just
  // compresses it to a 8 byte header
  OneMetadataInOneFrame(stream_id, disassembler_trailing,
                        /*is_trailing_metadata=*/true, parser, encoder, 8,
                        test_param_allow_true_binary_metadata(),
                        test_param_is_client());
}

///////////////////////////////////////////////////////////////////////////////
// HeaderAassembler HeaderDisassembler Reversibility Test

TEST_P(HeaderAssemblerDisassemblerTest, Reversibility) {
  const uint32_t stream_id = 0x1111;
  HPackParser parser;
  // Generate a metadata object
  Arena::PoolPtr<grpc_metadata_batch> metadata = GenerateMetadata(
      stream_id,
      /*is_trailing_metadata=*/false, parser,
      test_param_allow_true_binary_metadata(), test_param_is_client());

  // Pass metadata to disassembler for frame generation
  HPackCompressor encoder;
  HeaderDisassembler disassembler(/*is_trailing_metadata=*/false);
  disassembler.Initialize(stream_id, test_param_allow_true_binary_metadata());
  disassembler.PrepareForSending(std::move(metadata), encoder);
  EXPECT_EQ(disassembler.TestOnlyGetMainBufferLength(), kEncodedMetadataLen);
  EXPECT_TRUE(disassembler.HasMoreData());
  if (disassembler.HasMoreData()) {
    // Generate Http2HeaderFrame from disassembler
    bool is_end_headers = false;
    Http2Frame frame =
        disassembler.GetNextFrame(kEncodedMetadataLen, is_end_headers);
    EXPECT_EQ(is_end_headers, true);

    // Give the frame back to the assembler
    HeaderAssembler assembler(test_param_is_client());
    assembler.MaybeSetAllowTrueBinaryMetadataAcked(
        test_param_allow_true_binary_metadata());
    assembler.SetStreamId(stream_id);
    Http2HeaderFrame& header = std::get<Http2HeaderFrame>(frame);
    Http2Status status = assembler.AppendFrame(header);
    Http2Settings default_settings;
    ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>> result =
        assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                               /*max_header_list_size_soft_limit=*/
                               default_settings.max_header_list_size(),
                               /*max_header_list_size_hard_limit=*/
                               default_settings.max_header_list_size(),
                               /*call_tracer=*/nullptr);
    EXPECT_TRUE(result.IsOk());
    Arena::PoolPtr<grpc_metadata_batch> metadata_new =
        TakeValue(std::move(result));
    EXPECT_TRUE(ValidateMetadataContents(metadata_new.get()));
  }
}

TEST(HeaderAssemblerTest, MaybeSetAllowTrueBinaryMetadataAcked) {
  HeaderAssembler assembler(/*is_client=*/false);
  EXPECT_FALSE(assembler.TestOnlyAllowTrueBinaryMetadataAcked().has_value());

  // First set should succeed.
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(true);
  EXPECT_TRUE(assembler.TestOnlyAllowTrueBinaryMetadataAcked().has_value());
  EXPECT_TRUE(*assembler.TestOnlyAllowTrueBinaryMetadataAcked());

  // Second set with SAME value should succeed (no-op).
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(true);
  EXPECT_TRUE(*assembler.TestOnlyAllowTrueBinaryMetadataAcked());

  // Third set with DIFFERENT value should also be ignored (value remains true).
  assembler.MaybeSetAllowTrueBinaryMetadataAcked(false);
  EXPECT_TRUE(*assembler.TestOnlyAllowTrueBinaryMetadataAcked());
}

namespace {

class TestCallSpan final : public CallSpan {
 public:
  TestCallSpan() = delete;
  explicit TestCallSpan(CallTracerAnnotationInterface* const interface)
      : CallSpan(interface) {}

  TestCallSpan(const TestCallSpan&) = delete;
  TestCallSpan& operator=(const TestCallSpan&) = delete;
  TestCallSpan(TestCallSpan&&) = delete;
  TestCallSpan& operator=(TestCallSpan&&) = delete;

  ~TestCallSpan() = default;
};

}  // namespace

// Verifies that ReadMetadata forwards CallSpan to HPackParser::Parse so
// MetadataSizesAnnotation is recorded for sampled calls and skipped for
// unsampled calls.
TEST(HeaderAssemblerTest, ReadMetadataRecordsMetadataSizesAnnotation) {
  const uint32_t stream_id = 1u;
  const Http2Settings default_settings;

  auto run_case = [&](const bool is_sampled, const size_t expected_count) {
    HPackParser parser;
    HeaderAssembler assembler(/*is_client=*/true);
    assembler.SetStreamId(stream_id);
    Http2HeaderFrame header = GenerateHeaderFrame(
        kSimpleRequestEncoded, stream_id, /*end_headers=*/true,
        /*end_stream=*/false);
    ASSERT_TRUE(assembler.AppendFrame(header).IsOk());

    TestClientCallAttemptTracer tracer(is_sampled);
    TestCallSpan call_span(&tracer);
    ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>> result =
        assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                               default_settings.max_header_list_size(),
                               default_settings.max_header_list_size(),
                               &call_span);
    ASSERT_TRUE(result.IsOk());
    EXPECT_EQ(tracer.GetMetadataSizesAnnotationCount(), expected_count);
  };

  // Step 1: Sampled CallSpan records MetadataSizesAnnotation on ReadMetadata.
  run_case(/*is_sampled=*/true, /*expected_count=*/1u);
  // Step 2: Unsampled CallSpan records zero MetadataSizesAnnotations.
  run_case(/*is_sampled=*/false, /*expected_count=*/0u);
}

TEST(HeaderAssemblerTest, CoalescesSmallHeaderAndContinuationFrames) {
  // Verifies that HeaderAssembler coalesces small non-inlined HEADERS and
  // CONTINUATION frames into inline slices while keeping large HEADERS and
  // CONTINUATION frames zero-copy.
  const auto mark_destroyed = [](void* const user_data) {
    *static_cast<bool*>(user_data) = true;
  };
  constexpr uint32_t kStreamId = 1u;
  const Http2Settings default_settings;

  // Step 1: Split kSimpleRequestEncoded (190B) into a 1-byte HEADERS frame and
  // 189 1-byte CONTINUATION frames separated by 9-byte HTTP/2 header gaps in
  // one refcounted wire buffer so slices are non-contiguous as on the wire.
  {
    std::string backing_data;
    backing_data.reserve(kSimpleRequestEncoded.size() *
                         (kFrameHeaderSize + 1u));
    for (const char ch : kSimpleRequestEncoded) {
      backing_data.append(kFrameHeaderSize, '\0');
      backing_data.push_back(ch);
    }
    bool destroyed = false;
    SliceBuffer wire_buf;
    wire_buf.Append(Slice(grpc_slice_new_with_user_data(
        backing_data.data(), backing_data.size(), mark_destroyed, &destroyed)));

    std::vector<SliceBuffer> frame_payloads;
    frame_payloads.reserve(kSimpleRequestEncoded.size());
    for (size_t i = 0u; i < kSimpleRequestEncoded.size(); ++i) {
      SliceBuffer header_gap;
      grpc_slice_buffer_move_first_no_inline(wire_buf.c_slice_buffer(),
                                             kFrameHeaderSize,
                                             header_gap.c_slice_buffer());
      SliceBuffer payload;
      grpc_slice_buffer_move_first_no_inline(wire_buf.c_slice_buffer(), 1u,
                                             payload.c_slice_buffer());
      ASSERT_EQ(payload.Count(), 1u);
      ASSERT_NE(payload.c_slice_at(0u).refcount, nullptr);
      frame_payloads.push_back(std::move(payload));
    }
    wire_buf.Clear();
    ASSERT_FALSE(destroyed);

    HeaderAssembler assembler(/*is_client=*/false);
    assembler.SetStreamId(kStreamId);
    Http2HeaderFrame header_frame{kStreamId, /*end_headers=*/false,
                                  /*end_stream=*/false,
                                  std::move(frame_payloads[0u])};
    EXPECT_TRUE(assembler.AppendFrame(header_frame).IsOk());
    EXPECT_EQ(header_frame.payload.Length(), 0u);
    for (size_t i = 1u; i < frame_payloads.size(); ++i) {
      const bool is_last = (i + 1u == frame_payloads.size());
      Http2ContinuationFrame continuation_frame{
          kStreamId, /*end_headers=*/is_last, std::move(frame_payloads[i])};
      EXPECT_TRUE(assembler.AppendFrame(continuation_frame).IsOk());
      EXPECT_EQ(continuation_frame.payload.Length(), 0u);
    }

    // All 1-byte frames must have been copied inline, freeing the backing
    // buffer before ReadMetadata() even runs.
    EXPECT_TRUE(destroyed);
    EXPECT_TRUE(assembler.IsReady());
    EXPECT_EQ(assembler.GetBufferedHeadersLength(), kSimpleRequestEncodedLen);

    HPackParser parser;
    ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>> result =
        assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                               default_settings.max_header_list_size(),
                               default_settings.max_header_list_size(),
                               /*call_tracer=*/nullptr);
    ASSERT_TRUE(result.IsOk());
    Arena::PoolPtr<grpc_metadata_batch> metadata = TakeValue(std::move(result));
    EXPECT_TRUE(ValidateMetadataContents(metadata.get()));
  }

  // Step 2: Large HEADERS and CONTINUATION frames (>= GRPC_SLICE_INLINED_SIZE)
  // backed by separate tracked buffers both stay zero-copy until ReadMetadata()
  // consumes and clears the buffer.
  {
    std::string headers_backing(kSimpleRequestEncodedPart1);
    bool headers_destroyed = false;
    std::string continuation_backing;
    continuation_backing.reserve(kSimpleRequestEncodedPart2.size() +
                                 kFrameHeaderSize +
                                 kSimpleRequestEncodedPart3.size());
    continuation_backing.append(kSimpleRequestEncodedPart2.data(),
                                kSimpleRequestEncodedPart2.size());
    continuation_backing.append(kFrameHeaderSize, '\0');
    continuation_backing.append(kSimpleRequestEncodedPart3.data(),
                                kSimpleRequestEncodedPart3.size());
    bool continuation_destroyed = false;

    SliceBuffer headers_payload;
    headers_payload.Append(Slice(grpc_slice_new_with_user_data(
        headers_backing.data(), headers_backing.size(), mark_destroyed,
        &headers_destroyed)));

    SliceBuffer continuation_wire_buf;
    continuation_wire_buf.Append(Slice(grpc_slice_new_with_user_data(
        continuation_backing.data(), continuation_backing.size(),
        mark_destroyed, &continuation_destroyed)));
    SliceBuffer part2_payload;
    SliceBuffer gap;
    SliceBuffer part3_payload;
    grpc_slice_buffer_move_first_no_inline(
        continuation_wire_buf.c_slice_buffer(),
        kSimpleRequestEncodedPart2.size(), part2_payload.c_slice_buffer());
    grpc_slice_buffer_move_first_no_inline(
        continuation_wire_buf.c_slice_buffer(), kFrameHeaderSize,
        gap.c_slice_buffer());
    grpc_slice_buffer_move_first_no_inline(
        continuation_wire_buf.c_slice_buffer(),
        kSimpleRequestEncodedPart3.size(), part3_payload.c_slice_buffer());
    continuation_wire_buf.Clear();
    gap.Clear();

    HeaderAssembler assembler(/*is_client=*/false);
    assembler.SetStreamId(kStreamId);
    Http2HeaderFrame header_frame{kStreamId, /*end_headers=*/false,
                                  /*end_stream=*/false,
                                  std::move(headers_payload)};
    EXPECT_TRUE(assembler.AppendFrame(header_frame).IsOk());
    EXPECT_EQ(header_frame.payload.Length(), 0u);

    Http2ContinuationFrame continuation_frame1{kStreamId, /*end_headers=*/false,
                                               std::move(part2_payload)};
    EXPECT_TRUE(assembler.AppendFrame(continuation_frame1).IsOk());
    EXPECT_EQ(continuation_frame1.payload.Length(), 0u);

    Http2ContinuationFrame continuation_frame2{kStreamId, /*end_headers=*/true,
                                               std::move(part3_payload)};
    EXPECT_TRUE(assembler.AppendFrame(continuation_frame2).IsOk());
    EXPECT_EQ(continuation_frame2.payload.Length(), 0u);

    EXPECT_FALSE(headers_destroyed);
    EXPECT_FALSE(continuation_destroyed);

    HPackParser parser;
    ValueOrHttp2Status<Arena::PoolPtr<grpc_metadata_batch>> result =
        assembler.ReadMetadata(parser, /*is_initial_metadata=*/true,
                               default_settings.max_header_list_size(),
                               default_settings.max_header_list_size(),
                               /*call_tracer=*/nullptr);
    ASSERT_TRUE(result.IsOk());
    EXPECT_EQ(assembler.GetBufferedHeadersLength(), 0u);
    // ReadMetadata() clears HeaderAssembler::buffer_ and HPackParser copies
    // decoded values out of the wire slices, releasing both backing buffers.
    EXPECT_TRUE(headers_destroyed);
    EXPECT_TRUE(continuation_destroyed);
    Arena::PoolPtr<grpc_metadata_batch> metadata = TakeValue(std::move(result));
    EXPECT_TRUE(ValidateMetadataContents(metadata.get()));
  }
}

INSTANTIATE_TEST_SUITE_P(HeaderAssemblerTest, HeaderAssemblerDisassemblerTest,
                         Combine(ValuesIn({false, true}),
                                 ValuesIn({false, true})));

}  // namespace testing
}  // namespace http2
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

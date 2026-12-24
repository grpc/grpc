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

#include "src/core/ext/transport/chttp2/transport/frame.h"

#include <grpc/slice.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "src/core/call/message.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace grpc_core {
namespace {

using http2::Http2ErrorCode;
using http2::Http2Status;
using http2::ValueOrHttp2Status;

MATCHER_P3(Http2StatusIs, error_type, code, message, "") {
  if (arg.GetType() != error_type) {
    return false;
  }
  if (error_type == Http2Status::Http2ErrorType::kStreamError) {
    return arg.GetStreamErrorCode() == code &&
           arg.GetAbslStreamError().message() == message;
  } else {
    return arg.GetConnectionErrorCode() == code &&
           arg.GetAbslConnectionError().message() == message;
  }
}

void DoTheseThings(std::initializer_list<int>) {}

template <typename... Frames>
std::vector<uint8_t> Serialize(Frames... f) {
  std::vector<Http2Frame> frames;
  DoTheseThings({(frames.emplace_back(std::move(f)), 1)...});
  SliceBuffer temp;
  Serialize(absl::Span<Http2Frame>(frames), temp);
  Slice slice = temp.JoinIntoSlice();
  return std::vector<uint8_t>(slice.begin(), slice.end());
}

template <typename... I>
std::vector<uint8_t> ByteVec(I... i) {
  return std::vector<uint8_t>{static_cast<uint8_t>(i)...};
}

SliceBuffer SliceBufferFromString(absl::string_view s) {
  SliceBuffer temp;
  temp.Append(Slice::FromCopiedString(s));
  return temp;
}

std::vector<uint8_t> Serialize(const Http2FrameHeader& header) {
  uint8_t temp[9];
  header.Serialize(temp);
  return std::vector<uint8_t>(temp, temp + 9);
}

Http2FrameHeader ParseHeader(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3,
                             uint8_t b4, uint8_t b5, uint8_t b6, uint8_t b7,
                             uint8_t b8) {
  uint8_t temp[9] = {b0, b1, b2, b3, b4, b5, b6, b7, b8};
  return Http2FrameHeader::Parse(temp);
}

template <typename... I>
Http2Frame ParseFrame(I... i) {
  SliceBuffer buffer;
  buffer.Append(Slice::FromCopiedBuffer(ByteVec(i...)));
  uint8_t hdr[9];
  buffer.MoveFirstNBytesIntoBuffer(9, hdr);
  Http2FrameHeader frame_hdr = Http2FrameHeader::Parse(hdr);
  EXPECT_EQ(frame_hdr.length, buffer.Length())
      << "frame_hdr=" << frame_hdr.ToString();
  ValueOrHttp2Status<Http2Frame> r =
      ParseFramePayload(frame_hdr, std::move(buffer));
  EXPECT_TRUE(r.IsOk()) << r.DebugString();
  return std::move(r.value());
}

template <typename... I>
Http2Status ValidateFrame(I... i) {
  SliceBuffer buffer;
  buffer.Append(Slice::FromCopiedBuffer(ByteVec(i...)));
  uint8_t hdr[9];
  buffer.MoveFirstNBytesIntoBuffer(9, hdr);
  Http2FrameHeader frame_hdr = Http2FrameHeader::Parse(hdr);
  EXPECT_EQ(frame_hdr.length, buffer.Length())
      << "frame_hdr=" << frame_hdr.ToString();

  ValueOrHttp2Status<Http2Frame> frame =
      ParseFramePayload(frame_hdr, std::move(buffer));
  return (frame.IsOk()
              ? Http2Status::Ok()
              : ValueOrHttp2Status<Http2Frame>::TakeStatus(std::move(frame)));
}

static_assert(!std::is_default_constructible_v<Http2FrameHeader>);
static_assert(std::is_trivially_copyable_v<Http2FrameHeader>);

TEST(Header, Serialization) {
  EXPECT_EQ(Serialize(Http2FrameHeader{0, 0, 0, 0}),
            ByteVec(0, 0, 0, 0, 0, 0, 0, 0, 0));
  EXPECT_EQ(Serialize(Http2FrameHeader{0x123456, 0x9a, 0xbc, 0x12345678}),
            ByteVec(0x12, 0x34, 0x56, 0x9a, 0xbc, 0x12, 0x34, 0x56, 0x78));
}

TEST(Header, Parse) {
  EXPECT_EQ(ParseHeader(0, 0, 0, 0, 0, 0, 0, 0, 0),
            (Http2FrameHeader{0, 0, 0, 0}));
  EXPECT_EQ(ParseHeader(0x12, 0x34, 0x56, 0x9a, 0xbc, 0x12, 0x34, 0x56, 0x78),
            (Http2FrameHeader{0x123456, 0x9a, 0xbc, 0x12345678}));
}

TEST(Header, ToString) {
  EXPECT_EQ((Http2FrameHeader{0, 0, 0, 0}).ToString(),
            "{DATA: flags=0, stream_id=0, length=0}");
  EXPECT_EQ((Http2FrameHeader{0x123456, 0x9a, 0xbc, 0x12345678}).ToString(),
            "{UNKNOWN(154): flags=188, stream_id=305419896, length=1193046}");
  // Verifies custom security frame header string formatting.
  EXPECT_EQ((Http2FrameHeader{0u, 200u, 0u, 0u}).ToString(),
            "{SECURITY: flags=0, stream_id=0, length=0}");
}

TEST(Frame, Http2DataFrameSerialization) {
  EXPECT_EQ(Serialize(Http2DataFrame{1, false, SliceBufferFromString("hello")}),
            ByteVec(0, 0, 5, 0, 0, 0, 0, 0, 1, 'h', 'e', 'l', 'l', 'o'));
  EXPECT_EQ(Serialize(Http2DataFrame{0x78381821, true,
                                     SliceBufferFromString("kids")}),
            ByteVec(0, 0, 4, 0, 1, 0x78, 0x38, 0x18, 0x21, 'k', 'i', 'd', 's'));
}

TEST(Frame, Http2HeaderFrameSerialization) {
  EXPECT_EQ(Serialize(Http2HeaderFrame{1, false, false,
                                       SliceBufferFromString("hello")}),
            ByteVec(0, 0, 5, 1, 0, 0, 0, 0, 1, 'h', 'e', 'l', 'l', 'o'));
  EXPECT_EQ(Serialize(Http2HeaderFrame{1, true, false,
                                       SliceBufferFromString("hello")}),
            ByteVec(0, 0, 5, 1, 4, 0, 0, 0, 1, 'h', 'e', 'l', 'l', 'o'));
  EXPECT_EQ(Serialize(Http2HeaderFrame{1, false, true,
                                       SliceBufferFromString("hello")}),
            ByteVec(0, 0, 5, 1, 1, 0, 0, 0, 1, 'h', 'e', 'l', 'l', 'o'));
  EXPECT_EQ(Serialize(Http2HeaderFrame{1, true, true,
                                       SliceBufferFromString("hello")}),
            ByteVec(0, 0, 5, 1, 5, 0, 0, 0, 1, 'h', 'e', 'l', 'l', 'o'));
}

TEST(Frame, Http2ContinuationFrameSerialization) {
  EXPECT_EQ(Serialize(Http2ContinuationFrame{1, false,
                                             SliceBufferFromString("hello")}),
            ByteVec(0, 0, 5, 9, 0, 0, 0, 0, 1, 'h', 'e', 'l', 'l', 'o'));
  EXPECT_EQ(Serialize(Http2ContinuationFrame{1, true,
                                             SliceBufferFromString("hello")}),
            ByteVec(0, 0, 5, 9, 4, 0, 0, 0, 1, 'h', 'e', 'l', 'l', 'o'));
}

TEST(Frame, Http2RstStreamFrameSerialization) {
  EXPECT_EQ(Serialize(Http2RstStreamFrame{
                1, static_cast<uint32_t>(Http2ErrorCode::kConnectError)}),
            ByteVec(0, 0, 4, 3, 0, 0, 0, 0, 1, 0, 0, 0, 0x0a));
}

TEST(Frame, Http2SettingsFrameSerialization) {
  EXPECT_EQ(Serialize(Http2SettingsFrame{}),
            ByteVec(0, 0, 0, 4, 0, 0, 0, 0, 0));
  EXPECT_EQ(
      Serialize(Http2SettingsFrame{false, {{0x1234, 0x9abcdef0}}}),
      ByteVec(0, 0, 6, 4, 0, 0, 0, 0, 0, 0x12, 0x34, 0x9a, 0xbc, 0xde, 0xf0));
  EXPECT_EQ(Serialize(Http2SettingsFrame{
                false, {{0x1234, 0x9abcdef0}, {0x4321, 0x12345678}}}),
            ByteVec(0, 0, 12, 4, 0, 0, 0, 0, 0, 0x12, 0x34, 0x9a, 0xbc, 0xde,
                    0xf0, 0x43, 0x21, 0x12, 0x34, 0x56, 0x78));
  EXPECT_EQ(Serialize(Http2SettingsFrame{true, {}}),
            ByteVec(0, 0, 0, 4, 1, 0, 0, 0, 0));
}

TEST(Frame, Http2PingFrameSerialization) {
  EXPECT_EQ(Serialize(Http2PingFrame{false, 0x123456789abcdef0}),
            ByteVec(0, 0, 8, 6, 0, 0, 0, 0, 0, 0x12, 0x34, 0x56, 0x78, 0x9a,
                    0xbc, 0xde, 0xf0));
  EXPECT_EQ(Serialize(Http2PingFrame{true, 0x123456789abcdef0}),
            ByteVec(0, 0, 8, 6, 1, 0, 0, 0, 0, 0x12, 0x34, 0x56, 0x78, 0x9a,
                    0xbc, 0xde, 0xf0));
}

TEST(Frame, Http2GoawayFrameSerialization) {
  EXPECT_EQ(
      Serialize(Http2GoawayFrame{
          0x12345678, static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm),
          Slice::FromCopiedString("hello")}),
      ByteVec(/* Length (24) */ 0, 0, 13,
              /* Type (8) */ 7,
              /* Unused Flags (8) */ 0,
              /* Reserved (1), Stream Identifier (31) */ 0, 0, 0, 0,
              /* Reserved (1), Last-Stream-ID (31) */ 0x12, 0x34, 0x56, 0x78,
              /* Error Code (32) */ 0, 0, 0, 0x0b,
              /* Additional Debug Data (..) */ 'h', 'e', 'l', 'l', 'o'));

  // Check if Reserved Bit is ignored
  EXPECT_EQ(
      Serialize(Http2GoawayFrame{0xffffffff, static_cast<uint32_t>(0xffffffff),
                                 Slice::FromCopiedString("hello")}),
      ByteVec(/* Length (24) */ 0, 0, 13,
              /* Type (8) */ 7,
              /* Unused Flags (8) */ 0,
              /* Reserved (1), Stream Identifier (31) */ 0, 0, 0, 0,
              /* Reserved (1), Last-Stream-ID (31) */ 0x7f, 0xff, 0xff, 0xff,
              /* Error Code (32) */ 0xff, 0xff, 0xff, 0xff,
              /* Additional Debug Data (..) */ 'h', 'e', 'l', 'l', 'o'));
}

void VerifyGoawayDebugDataSerialization(const size_t input_length,
                                        const size_t expected_length) {
  ASSERT_GT(expected_length, 0u);
  ASSERT_LE(expected_length, input_length);
  constexpr uint32_t kLastStreamId = 0x12345678u;
  constexpr uint32_t kErrorCode =
      static_cast<uint32_t>(Http2ErrorCode::kProtocolError);

  // Build debug data with distinct start, end, and overflow bytes.
  MutableSlice mutable_debug_data =
      MutableSlice::CreateUninitialized(input_length);
  std::fill(mutable_debug_data.begin(), mutable_debug_data.end(), 'a');
  mutable_debug_data[0u] = 'b';
  mutable_debug_data[expected_length - 1u] = 'c';
  if (input_length > expected_length) {
    mutable_debug_data[expected_length] = 'd';
  }
  Slice debug_data(std::move(mutable_debug_data));
  const Slice expected_debug_data = debug_data.RefSubSlice(0u, expected_length);

  // Serialize the GOAWAY frame.
  std::vector<Http2Frame> frames;
  frames.emplace_back(
      Http2GoawayFrame{kLastStreamId, kErrorCode, std::move(debug_data)});
  SliceBuffer out;
  Serialize(absl::Span<Http2Frame>(frames), out);

  // Verify serialized wire size and frame header fields.
  const size_t expected_payload_length = 8u + expected_length;
  ASSERT_EQ(out.Length(), kFrameHeaderSize + expected_payload_length);
  uint8_t header_bytes[kFrameHeaderSize];
  out.MoveFirstNBytesIntoBuffer(kFrameHeaderSize, header_bytes);
  const Http2FrameHeader header = Http2FrameHeader::Parse(header_bytes);
  EXPECT_EQ(header.length, expected_payload_length);
  EXPECT_EQ(header.type, 7u);
  EXPECT_EQ(header.flags, 0u);
  EXPECT_EQ(header.stream_id, 0u);

  // Parse the serialized payload and verify fields and debug data bytes.
  ValueOrHttp2Status<Http2Frame> parsed =
      ParseFramePayload(header, std::move(out));
  ASSERT_TRUE(parsed.IsOk()) << parsed.DebugString();
  ASSERT_TRUE(std::holds_alternative<Http2GoawayFrame>(parsed.value()));
  const Http2GoawayFrame& parsed_goaway =
      std::get<Http2GoawayFrame>(parsed.value());
  EXPECT_EQ(parsed_goaway.last_stream_id, kLastStreamId);
  EXPECT_EQ(parsed_goaway.error_code, kErrorCode);
  EXPECT_EQ(parsed_goaway.debug_data.length(), expected_length);
  EXPECT_TRUE(parsed_goaway.debug_data == expected_debug_data);
}

TEST(Frame, Http2GoawayFrameSerializationDebugDataLengthBounds) {
  // Verify no truncation below or at kMaxGoawayDebugDataLength.
  // Verify truncation occurs at kMaxGoawayDebugDataLength + 1.
  {
    SCOPED_TRACE("length < kMaxGoawayDebugDataLength");
    VerifyGoawayDebugDataSerialization(RFC9113::kMaxGoawayDebugDataLength - 1u,
                                       RFC9113::kMaxGoawayDebugDataLength - 1u);
  }
  {
    SCOPED_TRACE("length == kMaxGoawayDebugDataLength");
    VerifyGoawayDebugDataSerialization(RFC9113::kMaxGoawayDebugDataLength,
                                       RFC9113::kMaxGoawayDebugDataLength);
  }
  {
    SCOPED_TRACE("length == kMaxGoawayDebugDataLength + 1");
    VerifyGoawayDebugDataSerialization(RFC9113::kMaxGoawayDebugDataLength + 1u,
                                       RFC9113::kMaxGoawayDebugDataLength);
  }
}

TEST(Frame, Http2WindowUpdateFrameSerialization) {
  EXPECT_EQ(Serialize(Http2WindowUpdateFrame{1, 0x12345678}),
            ByteVec(/* Length (24) */ 0, 0, 4,
                    /* Type (8) */ 8,
                    /* Unused Flags (8) */ 0,
                    /* Reserved (1), Stream Identifier (31) */ 0, 0, 0, 1,
                    /* Reserved (1), Window Size Increment (31) */ 0x12, 0x34,
                    0x56, 0x78));

  // Check if Reserved Bit is ignored
  EXPECT_EQ(Serialize(Http2WindowUpdateFrame{1, 0xffffffff}),
            ByteVec(/* Length (24) */ 0, 0, 4,
                    /* Type (8) */ 8,
                    /* Unused Flags (8) */ 0,
                    /* Reserved (1), Stream Identifier (31) */ 0, 0, 0, 1,
                    /* Reserved (1), Window Size Increment (31) */ 0x7f, 0xff,
                    0xff, 0xff));
}

TEST(Frame, Http2SecurityFrameSerialization) {
  EXPECT_EQ(Serialize(Http2SecurityFrame{SliceBufferFromString("hello")}),
            ByteVec(0, 0, 5, 200, 0, 0, 0, 0, 0, 'h', 'e', 'l', 'l', 'o'));
}

TEST(Frame, Http2EmptyFrameSerialization) {
  // Verifies no-op serialization behavior of Http2EmptyFrame.
  std::vector<Http2Frame> frames;
  frames.emplace_back(Http2EmptyFrame{});
  SliceBuffer output;
  const SerializeReturn result =
      Serialize(absl::Span<Http2Frame>(frames), output);
  EXPECT_FALSE(result.should_reset_ping_clock);
  EXPECT_EQ(output.Length(), 0u);
}

constexpr uint8_t kFlagPadded = 8;
constexpr uint8_t kFlagPriority = 0x20;
constexpr uint8_t kAllOnes = 0xffu;

TEST(Frame, ParseHttp2DataFrame) {
  EXPECT_EQ(
      ParseFrame(/* Length (3 octets) */ 0, 0, 5,
                 /* Type (1 octet) */ 0,
                 /* Unused Flags (4), PADDED Flag (1), Unused Flags (2),
                    END_STREAM Flag (1)*/
                 0,
                 /* Reserved (1), Stream Identifier (31 bits) */ 0, 0, 0, 1,
                 /* Data */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(Http2DataFrame{1, false, SliceBufferFromString("hello")}));
  EXPECT_EQ(ParseFrame(/* Length (3 octets) = */ 0, 0, 4,
                       /* Type (1 octet) */ 0,
                       /* Unused Flags (4), PADDED Flag (1), Unused Flags (2),
                          END_STREAM Flag (1)*/
                       1,
                       /* Reserved (1), Stream Identifier (31 bits) */ 0x18,
                       0x38, 0x18, 0x21,
                       /* Data */ 'k', 'i', 'd', 's'),
            Http2Frame(Http2DataFrame{0x18381821, true,
                                      SliceBufferFromString("kids")}));
  // Check if Reserved Bit is ignored and unused flags are ignored
  EXPECT_EQ(ParseFrame(/* Length (3 octets) = */ 0, 0, 4,
                       /* Type (1 octet) */ 0,
                       /* Unused Flags (4), PADDED Flag (1), Unused Flags (2),
                          END_STREAM Flag (1)*/
                       (kAllOnes - kFlagPadded),
                       /* Reserved (1), Stream Identifier (31 bits) */
                       /* Should get truncated to 0x7f*/ 0xff, 0x38, 0x18, 0x21,
                       /* Data */ 'k', 'i', 'd', 's'),
            Http2Frame(Http2DataFrame{0x7f381821, true,
                                      SliceBufferFromString("kids")}));
}

TEST(Frame, ParseHttp2HeaderFrame) {
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) */ 0, 0, 5,
          /* Type (1 octet) */ 1,
          /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED Flag
             (1), END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
          0,
          /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
          /* Field Block Fragment */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(Http2HeaderFrame{1, /*end_headers=*/false,
                                  /*end_stream=*/false,
                                  SliceBufferFromString("hello")}));
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) = */ 0, 0, 4,
          /* Type (1 octet) */ 1,
          /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED Flag
             (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
          4,
          /* Stream Identifier (31 bits) */ 0x78, 0x38, 0x18, 0x21,
          /* Field Block Fragment */ 'k', 'i', 'd', 's'),
      Http2Frame(Http2HeaderFrame{0x78381821, /*end_headers=*/true,
                                  /*end_stream=*/false,
                                  SliceBufferFromString("kids")}));
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) = */ 0, 0, 4,
          /* Type (1 octet) */ 1,
          /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED Flag
             (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1) */
          1,
          /* Stream Identifier (31 bits) */ 0x78, 0x38, 0x18, 0x21,
          /* Field Block Fragment */ 'k', 'i', 'd', 's'),
      Http2Frame(Http2HeaderFrame{0x78381821, /*end_headers=*/false,
                                  /*end_stream=*/true,
                                  SliceBufferFromString("kids")}));
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) = */ 0, 0, 4,
          /* Type (1 octet) */ 1,
          /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED Flag
             (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
          5,
          /* Stream Identifier (31 bits) */ 0x78, 0x38, 0x18, 0x21,
          /* Field Block Fragment */ 'k', 'i', 'd', 's'),
      Http2Frame(Http2HeaderFrame{0x78381821, /*end_headers=*/true,
                                  /*end_stream=*/true,
                                  SliceBufferFromString("kids")}));

  // Check if Reserved Bit is ignored and unused flags are ignored
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) */ 0, 0, 5,
          /* Type (1 octet) */ 1,
          /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED Flag
             (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
          (kAllOnes - kFlagPriority - kFlagPadded),
          /* Reserved (1), Stream Identifier (31 bits) */ 0xff, 0xff, 0xff,
          0xff,
          /* Field Block Fragment */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(Http2HeaderFrame{0x7fffffff, /*end_headers=*/true,
                                  /*end_stream=*/true,
                                  SliceBufferFromString("hello")}));
}

TEST(Frame, ParseHttp2ContinuationFrame) {
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) */ 0, 0, 5,
          /* Type (1 octet) */ 9,
          /* Unused Flags (5), END_HEADERS Flag (1), Unused Flags (2) */ 0,
          /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
          /* Field Block Fragment */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(Http2ContinuationFrame{1, /*end_stream=*/false,
                                        SliceBufferFromString("hello")}));
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) */ 0, 0, 5,
          /* Type (1 octet) */ 9,
          /* Unused Flags (5), END_HEADERS Flag (1), Unused Flags (2) */ 4,
          /* Stream Identifier (31 bits) */ 0x78, 0x38, 0x18, 0x21,
          /* Field Block Fragment */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(Http2ContinuationFrame{0x78381821, /*end_stream=*/true,
                                        SliceBufferFromString("hello")}));

  // Check if Reserved Bit is ignored and unused flags are ignored
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) */ 0, 0, 5,
          /* Type (1 octet) */ 9,
          /* Unused Flags (5), END_HEADERS Flag (1), Unused Flags (2) */ 0xff,
          /* Stream Identifier (31 bits) */ 0xff, 0xff, 0xff, 0xff,
          /* Field Block Fragment */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(Http2ContinuationFrame{0x7fffffff, /*end_stream=*/true,
                                        SliceBufferFromString("hello")}));
}

TEST(Frame, ParseHttp2RstStreamFrame) {
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 4,
                       /* Type (1 octet) */ 3,
                       /* Unused Flags (1 octet) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                       /* Error Code (4 octets) */ 0, 0, 0, 0x0a),
            Http2Frame(Http2RstStreamFrame{
                1, static_cast<uint32_t>(Http2ErrorCode::kConnectError)}));

  // Check if Reserved Bit is ignored and unused flags are ignored
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 4,
                       /* Type (1 octet) */ 3,
                       /* Unused Flags (1 octet) */ 0xff,
                       /* Stream Identifier (31 bits) */ 0xff, 0xff, 0xff, 0xff,
                       /* Error Code (4 octets) */ 0xff, 0xff, 0xff, 0xff),
            Http2Frame(Http2RstStreamFrame{0x7fffffff, 0xffffffff}));
}

TEST(Frame, ParseHttp2SettingsFrame) {
  // This is a weird frame. Empty settings and no ack.
  // But RFC9113 does not say anything so we allow it.
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 0,
                       /* Type (1 octet) */ 4,
                       /* Unused Flags (7), ACK Flag (1) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 0),
            Http2Frame(Http2SettingsFrame{}));

  EXPECT_EQ(ParseFrame(
                /* Length (3 octets) */ 0, 0, 6,
                /* Type (1 octet) */ 4,
                /* Unused Flags (7), ACK Flag (1) */ 0,
                /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                /* Setting (6 octets each) */
                0xFE, 0x04, 0x9a, 0xbc, 0xde, 0xf0),
            Http2Frame(Http2SettingsFrame{
                false,
                {{/*kGrpcPreferredReceiveCryptoFrameSizeWireId*/ 0xFE04,
                  0x9abcdef0}}}));
  EXPECT_EQ(
      ParseFrame(/* Length (3 octets) */ 0, 0, 12,
                 /* Type (1 octet) */ 4,
                 /* Unused Flags (7), ACK Flag (1) */ 0,
                 /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                 /* Setting (6 octets each) */
                 0xFE, 0x04, 0x9a, 0xbc, 0xde, 0xf0,
                 /* Setting (6 octets each) */
                 0xFE, 0x05, 0x12, 0x34, 0x56, 0x78),
      Http2Frame(Http2SettingsFrame{
          false,
          {{/*kGrpcPreferredReceiveCryptoFrameSizeWireId*/ 0xFE04, 0x9abcdef0},
           {/*kGrpcAllowSecurityFrameWireId*/ 0xFE05, 0x12345678}}}));
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 0,
                       /* Type (1 octet) */ 4,
                       /* Unused Flags (7), ACK Flag (1) */ 1,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 0),
            Http2Frame(Http2SettingsFrame{true, {}}));

  // Check if Reserved Bit is ignored and unused flags are ignored
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 0,
                       /* Type (1 octet) */ 4,
                       /* Unused Flags (7), ACK Flag (1) */ 0xff,
                       /* Stream Identifier (31 bits) */ 0x80, 0, 0, 0),
            Http2Frame(Http2SettingsFrame{true}));
}

TEST(Frame, ParseHttp2SettingsFrameInvalidSettings) {
  // RFC9113 : An endpoint that receives a SETTINGS frame with any unknown
  // or unsupported identifier MUST ignore that setting.
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 6,
                       /* Type (1 octet) */ 4,
                       /* Unused Flags (7), ACK Flag (1) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                       /* Setting (6 octets each) */ /* Unknown Setting */ 0,
                       (Http2Settings::kHeaderTableSizeWireId - 1), 0, 0, 0, 0),
            Http2Frame(Http2SettingsFrame{}));

  EXPECT_EQ(
      ParseFrame(/* Length (3 octets) */ 0, 0, 6,
                 /* Type (1 octet) */ 4,
                 /* Unused Flags (7), ACK Flag (1) */ 0,
                 /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                 /* Setting (6 octets each) */ /* Unknown Setting */
                     (Http2Settings::kGrpcAllowSecurityFrameWireId + 1) >> 8,
                 (Http2Settings::kGrpcAllowSecurityFrameWireId + 1) & 0xff, 0,
                 0, 0, 0),
      Http2Frame(Http2SettingsFrame{}));

  EXPECT_EQ(
      ParseFrame(/* Length (3 octets) */ 0, 0, 6,
                 /* Type (1 octet) */ 4,
                 /* Unused Flags (7), ACK Flag (1) */ 0,
                 /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                 /* Setting (6 octets each) */ /* Unknown Setting */ 0,
                 (Http2Settings::kMaxHeaderListSizeWireId + 1), 0, 0, 0, 0),
      Http2Frame(Http2SettingsFrame{}));

  EXPECT_EQ(
      ParseFrame(/* Length (3 octets) */ 0, 0, 6,
                 /* Type (1 octet) */ 4,
                 /* Unused Flags (7), ACK Flag (1) */ 0,
                 /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                 /* Setting (6 octets each) */ /* Unknown Setting */
                     (Http2Settings::kGrpcAllowTrueBinaryMetadataWireId - 1) >>
                     8,
                 (Http2Settings::kGrpcAllowTrueBinaryMetadataWireId - 1) & 0xff,
                 0, 0, 0, 0),
      Http2Frame(Http2SettingsFrame{}));

  // One Valid and one Unknown Setting
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 12,
                       /* Type (1 octet) */ 4,
                       /* Unused Flags (7), ACK Flag (1) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                       /* Setting (6 octets each) */ /* Valid Setting */
                       0xFE, 0x04, 0x9a, 0xbc, 0xde, 0xf0,
                       /* Setting (6 octets each) */ /* Unknown Setting */ 0,
                       (Http2Settings::kHeaderTableSizeWireId - 1), 0, 0, 0, 0),
            Http2Frame(Http2SettingsFrame{
                false,
                {{/*kGrpcPreferredReceiveCryptoFrameSizeWireId*/ 0xFE04,
                  0x9abcdef0}}}));
}

TEST(Frame, ParseHttp2PingFrame) {
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 8,
                       /* Type (1 octet) */ 6,
                       /* Unused Flags (7), ACK Flag (1) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                       /* Opaque Data (8 octets) */ 0x12, 0x34, 0x56, 0x78,
                       0x9a, 0xbc, 0xde, 0xf0),
            Http2Frame(Http2PingFrame{false, 0x123456789abcdef0}));
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 8,
                       /* Type (1 octet) */ 6,
                       /* Unused Flags (7), ACK Flag (1) */ 1,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                       /* Opaque Data (8 octets) */ 0x12, 0x34, 0x56, 0x78,
                       0x9a, 0xbc, 0xde, 0xf0),
            Http2Frame(Http2PingFrame{true, 0x123456789abcdef0}));

  // Check if Reserved Bit is ignored and unused flags are ignored
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 8,
                       /* Type (1 octet) */ 6,
                       /* Unused Flags (7), ACK Flag (1) */ 0xff,
                       /* Stream Identifier (31 bits) */ 0x80, 0, 0, 0,
                       /* Opaque Data (8 octets) */ 0xff, 0xff, 0xff, 0xff,
                       0xff, 0xff, 0xff, 0xff),
            Http2Frame(Http2PingFrame{true, 0xffffffffffffffff}));
}

TEST(Frame, ParseHttp2GoawayFrame) {
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 8,
                       /* Type (1 octet) */ 7,
                       /* Unused Flags (1 octet) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                       /* Reserved (1 bit) Last-Stream-ID (31 bits) */
                       0x12, 0x34, 0x56, 0x78,
                       /* Error Code (4 octets) */ 0, 0, 0, 0x0b
                       /* Additional Debug Data */),
            Http2Frame(Http2GoawayFrame{
                0x12345678,
                static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm)}));
  EXPECT_EQ(
      ParseFrame(/* Length (3 octets) */ 0, 0, 13,
                 /* Type (1 octet) */ 7,
                 /* Unused Flags (1 octet) */ 0,
                 /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                 /* Reserved (1 bit) Last-Stream-ID (31 bits) */
                 0x12, 0x34, 0x56, 0x78,
                 /* Error Code (4 octets) */ 0, 0, 0, 0x0b,
                 /* Additional Debug Data */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(Http2GoawayFrame{
          0x12345678, static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm),
          Slice::FromCopiedString("hello")}));

  // Check if Reserved Bit is ignored and unused flags are ignored
  EXPECT_EQ(
      ParseFrame(/* Length (3 octets) */ 0, 0, 13,
                 /* Type (1 octet) */ 7,
                 /* Unused Flags (1 octet) */ 0xff,
                 /* Stream Identifier (31 bits) */ 0x80, 0, 0, 0,
                 /* Reserved (1 bit) Last-Stream-ID (31 bits) */
                 0xff, 0xff, 0xff, 0xff,
                 /* Error Code (4 octets) */ 0, 0, 0, 0x0b,
                 /* Additional Debug Data */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(Http2GoawayFrame{
          0x7fffffff, static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm),
          Slice::FromCopiedString("hello")}));
}

TEST(Frame, ParseHttp2WindowUpdateFrame) {
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 4,
                       /* Type (1 octet) */ 8,
                       /* Unused Flags (1 octet) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                       /* Reserved (1 bit) Window Size Increment (31 bits) */
                       0x12, 0x34, 0x56, 0x78),
            Http2Frame(Http2WindowUpdateFrame{1, 0x12345678}));

  // Check if Reserved Bit is ignored and unused flags are ignored
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 4,
                       /* Type (1 octet) */ 8,
                       /* Unused Flags (1 octet) */ 0xff,
                       /* Stream Identifier (31 bits) */ 0xff, 0xff, 0xff, 0xff,
                       /* Reserved (1 bit) Window Size Increment (31 bits) */
                       0xff, 0xff, 0xff, 0xff),
            Http2Frame(Http2WindowUpdateFrame{0x7fffffff, 0x7fffffff}));
}

TEST(Frame, ParseHttp2SecurityFrame) {
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 5,
                       /* Type (1 octet) */ 200,
                       /* Unused Flags (1 octet) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                       /* Payload */ 'h', 'e', 'l', 'l', 'o'),
            Http2Frame(Http2SecurityFrame{SliceBufferFromString("hello")}));
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 5,
                       /* Type (1 octet) */ 200,
                       /* Unused Flags (1 octet) */ 0xff,
                       /* Stream Identifier (31 bits) */ 0xff, 0xff, 0xff, 0xff,
                       /* Payload */ 'h', 'e', 'l', 'l', 'o'),
            Http2Frame(Http2SecurityFrame{SliceBufferFromString("hello")}));
}

TEST(Frame, ParseHttp2DataFramePadded) {
  EXPECT_EQ(
      ParseFrame(/* Length (3 octets) */ 0, 0, 9,
                 /* Type (1 octet) */ 0,
                 /* Unused Flags (4), PADDED Flag (1), Unused Flags (2),
                    END_STREAM Flag (1)*/
                 8,
                 /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                 /* Pad Length */ 3,
                 /* Data */ 'h', 'e', 'l', 'l', 'o',
                 /* Padding */ 0, 0, 0),
      Http2Frame(Http2DataFrame{1, false, SliceBufferFromString("hello")}));
}

TEST(Frame, ParseHttp2HeaderFramePadded) {
  // TODO(tjagtap) : [PH2][P4] : Look at permutations of flags and types of
  // frames we can have. HEADERS has multiple permutations that have not been
  // tested.
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) */ 0, 0, 8,
          /* Type (1 octet) */ 1,
          /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED Flag
             (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
          8,
          /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
          /* Pad Length (1 octet) */ 2,
          /* Field Block Fragment */ 'h', 'e', 'l', 'l', 'o',
          /* Padding*/ 0, 0),
      Http2Frame(
          Http2HeaderFrame{1, false, false, SliceBufferFromString("hello")}));
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) */ 0, 0, 10,
          /* Type (1 octet) */ 1,
          /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED Flag
             (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
          32,
          /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
          /* Not sure what this is but we discard */ 1, 2, 3, 4, 5,
          /* Field Block Fragment */ 'h', 'e', 'l', 'l', 'o'),
      Http2Frame(
          Http2HeaderFrame{1, false, false, SliceBufferFromString("hello")}));
  EXPECT_EQ(
      ParseFrame(
          /* Length (3 octets) */ 0, 0, 13,
          /* Type (1 octet) */ 1,
          /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED Flag
             (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
          40,
          /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
          /* Not sure what this is but we discard */ 2, 1, 2, 3, 4, 5,
          /* Field Block Fragment */ 'h', 'e', 'l', 'l', 'o',
          /* Padding*/ 1, 2),
      Http2Frame(
          Http2HeaderFrame{1, false, false, SliceBufferFromString("hello")}));
}

TEST(Frame, UnknownIgnored) {
  // 77 = some random undefined frame
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 10,
                       /* Type (1 octet) */ 77,
                       /* Unused Flags (1 octet) */ 0,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                       /* */ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10),
            Http2Frame(Http2UnknownFrame{}));

  // 2 = PRIORITY, we just ignore it
  EXPECT_EQ(ParseFrame(/* Length (3 octets) */ 0, 0, 10,
                       /* Type (1 octet) */ 2,
                       /* Unused Flags (1 octet) */ 0xff,
                       /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                       /* */ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10),
            Http2Frame(Http2UnknownFrame{}));
}

TEST(Frame, ParseRejectsPushPromise) {
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 10,
                    /* Type (1 octet) */ 5,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                    /* */ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kNoPushPromise,
                       "{PUSH_PROMISE: flags=0, stream_id=1, length=10}")));
}

TEST(Frame, ParseRejectsDataFrame) {
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                    /* Type (1 octet) */ 0,
                    /* Unused Flags (4), PADDED Flag (1), Unused Flags
(2), END_STREAM Flag (1)*/
                    0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kDataStreamIdMustBeNonZero,
                                 "{DATA: flags=0, stream_id=0, length=0}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                    /* Type (1 octet) */ 0,
                    /* Unused Flags (4), PADDED Flag (1), Unused Flags
(2), END_STREAM Flag (1)*/
                    0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 2),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kStreamIdMustBeOdd,
                                 "{DATA: flags=0, stream_id=2, length=0}")));

  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 9,
                    /* Type (1 octet) */ 0,
                    /* Unused Flags (4), PADDED Flag (1), Unused Flags
                       (2), END_STREAM Flag (1)*/
                    9,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                    /* Pad Length */ 0xff,
                    /* Data */ 'h', 'e', 'l', 'l', 'o',
                    /* Padding */ 0, 0, 0),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kPaddingLengthLargerThanFrameLength,
                                 "{DATA: flags=9, stream_id=1, length=9}")));
  // Verifies that a zero-length padded DATA frame fails padding extraction.
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                    /* Type (1 octet) */ 0,
                    /* Flags: PADDED */ kFlagPadded,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 1),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kFrameParserIncorrectPadding,
                                 "{DATA: flags=8, stream_id=1, length=0}")));
}

TEST(Frame, ParseRejectsHeaderFrame) {
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                    /* Type (1 octet) */ 1,
                    /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED
             Flag (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
                    0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kHeaderStreamIdMustBeNonZero,
                                 "{HEADER: flags=0, stream_id=0, length=0}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                    /* Type (1 octet) */ 1,
                    /* Unused Flags (2),PRIORITY Flag (1),Unused Flag (1),PADDED
             Flag (1),END_HEADERS Flag (1),Unused Flag (1),END_STREAM Flag (1)*/
                    0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 2),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kStreamIdMustBeOdd,
                                 "{HEADER: flags=0, stream_id=2, length=0}")));

  // Verifies that a padded HEADERS frame with excessive padding is rejected.
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 5,
                    /* Type (1 octet) */ 1,
                    /* Flags: PADDED */ kFlagPadded,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                    /* Pad Length */ 5,
                    /* Field Block Fragment */ 'k', 'i', 'd', 's'),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kPaddingLengthLargerThanFrameLength,
                                 "{HEADER: flags=8, stream_id=1, length=5}")));
  // Verifies that a priority HEADERS frame shorter than five bytes is rejected.
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 4,
                    /* Type (1 octet) */ 1,
                    /* Flags: PRIORITY */ kFlagPriority,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                    /* Truncated Priority Fields */ 1, 2, 3, 4),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kIncorrectFrame,
                                 "{HEADER: flags=32, stream_id=1, length=4}")));

  // TODO(tjagtap) : [PH2][P5] : Add more test cases. The parser has a lot of
  // cases.
}

TEST(Frame, ParseRejectsContinuationFrame) {
  EXPECT_THAT(
      ValidateFrame(
          /* Length (3 octets) */ 0, 0, 0,
          /* Type (1 octet) */ 9,
          /* Unused Flags (5), END_HEADERS Flag (1), Unused Flags (2) */ 0,
          /* Stream Identifier (31 bits) */ 0, 0, 0, 0),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kContinuationStreamIdMustBeNonZero,
                       "{CONTINUATION: flags=0, stream_id=0, length=0}")));
  EXPECT_THAT(
      ValidateFrame(
          /* Length (3 octets) */ 0, 0, 0,
          /* Type (1 octet) */ 9,
          /* Unused Flags (5), END_HEADERS Flag (1), Unused Flags (2) */ 0,
          /* Stream Identifier (31 bits) */ 0, 0, 0, 2),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kStreamIdMustBeOdd,
                       "{CONTINUATION: flags=0, stream_id=2, length=0}")));
}

TEST(Frame, ParseRejectsRstStreamFrame) {
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 3,
                    /* Type (1 octet) */ 3,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                    /* */ 100, 100, 100),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kFrameSizeError,
          absl::StrCat(RFC9113::kRstStreamLength4,
                       "{RST_STREAM: flags=0, stream_id=1, length=3}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 4,
                    /* Type (1 octet) */ 3,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* */ 100, 100, 100, 100),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kRstStreamStreamIdMustBeNonZero,
                       "{RST_STREAM: flags=0, stream_id=0, length=4}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 4,
                    /* Type (1 octet) */ 3,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 2,
                    /* */ 100, 100, 100, 100),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kStreamIdMustBeOdd,
                       "{RST_STREAM: flags=0, stream_id=2, length=4}")));
}

TEST(Frame, ParseRejectsSettingsFrame) {
  EXPECT_THAT(ValidateFrame(/* Length (3 octets) */ 0, 0, 1,
                            /* Type (1 octet) */ 4,
                            /* Unused Flags (7), ACK Flag (1) */ 1,
                            /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                            /* */ 1),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kFrameSizeError,
                  absl::StrCat(RFC9113::kSettingsLength0,
                               "{SETTINGS: flags=1, stream_id=0, length=1}")));
  EXPECT_THAT(ValidateFrame(/* Length (3 octets) */ 0, 0, 1,
                            /* Type (1 octet) */ 4,
                            /* Unused Flags (7), ACK Flag (1) */ 0,
                            /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                            /* */ 1),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kFrameSizeError,
                  absl::StrCat(RFC9113::kSettingsLength6x,
                               "{SETTINGS: flags=0, stream_id=0, length=1}")));
  EXPECT_THAT(ValidateFrame(/* Length (3 octets) */ 0, 0, 2,
                            /* Type (1 octet) */ 4,
                            /* Unused Flags (7), ACK Flag (1) */ 0,
                            /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                            /* Setting */ 1, 1),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kFrameSizeError,
                  absl::StrCat(RFC9113::kSettingsLength6x,
                               "{SETTINGS: flags=0, stream_id=0, length=2}")));
  EXPECT_THAT(ValidateFrame(/* Length (3 octets) */ 0, 0, 3,
                            /* Type (1 octet) */ 4,
                            /* Unused Flags (7), ACK Flag (1) */ 0,
                            /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                            /* Setting */ 1, 1, 1),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kFrameSizeError,
                  absl::StrCat(RFC9113::kSettingsLength6x,
                               "{SETTINGS: flags=0, stream_id=0, length=3}")));
  EXPECT_THAT(ValidateFrame(/* Length (3 octets) */ 0, 0, 4,
                            /* Type (1 octet) */ 4,
                            /* Unused Flags (7), ACK Flag (1) */ 0,
                            /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                            /* Setting */ 1, 1, 1, 1),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kFrameSizeError,
                  absl::StrCat(RFC9113::kSettingsLength6x,
                               "{SETTINGS: flags=0, stream_id=0, length=4}")));
  EXPECT_THAT(ValidateFrame(/* Length (3 octets) */ 0, 0, 5,
                            /* Type (1 octet) */ 4,
                            /* Unused Flags (7), ACK Flag (1) */ 0,
                            /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                            /* Setting */ 1, 1, 1, 1, 1),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kFrameSizeError,
                  absl::StrCat(RFC9113::kSettingsLength6x,
                               "{SETTINGS: flags=0, stream_id=0, length=5}")));
  EXPECT_THAT(ValidateFrame(/* Length (3 octets) */ 0, 0, 7,
                            /* Type (1 octet) */ 4,
                            /* Unused Flags (7), ACK Flag (1) */ 0,
                            /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                            /* Setting */ 1, 1, 1, 1, 1, 1, 1),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kFrameSizeError,
                  absl::StrCat(RFC9113::kSettingsLength6x,
                               "{SETTINGS: flags=0, stream_id=0, length=7}")));
  EXPECT_THAT(ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                            /* Type (1 octet) */ 4,
                            /* Unused Flags (7), ACK Flag (1) */ 0,
                            /* Stream Identifier (31 bits) */ 0, 0, 0, 1),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kProtocolError,
                  absl::StrCat(RFC9113::kSettingsStreamIdMustBeZero,
                               "{SETTINGS: flags=0, stream_id=1, length=0}")));
}

TEST(Frame, ParseRejectsPingFrame) {
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                    /* Type (1 octet) */ 6,
                    /* Unused Flags (7), ACK Flag (1) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kPingLength8,
                                 "{PING: flags=0, stream_id=0, length=0}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 8,
                    /* Type (1 octet) */ 6,
                    /* Unused Flags (7), ACK Flag (1) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                    /* */ 1, 2, 3, 4, 5, 6, 7, 8),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kPingStreamIdMustBeZero,
                                 "{PING: flags=0, stream_id=1, length=8}")));
}

TEST(Frame, ParseRejectsGoawayFrame) {
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kGoAwayLength8,
                                 "{GOAWAY: flags=0, stream_id=0, length=0}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 1,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* */ 1),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kGoAwayLength8,
                                 "{GOAWAY: flags=0, stream_id=0, length=1}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 2,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* */ 1, 1),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kGoAwayLength8,
                                 "{GOAWAY: flags=0, stream_id=0, length=2}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 3,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* */ 1, 1, 1),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kGoAwayLength8,
                                 "{GOAWAY: flags=0, stream_id=0, length=3}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 4,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* */ 1, 1, 1, 1),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kGoAwayLength8,
                                 "{GOAWAY: flags=0, stream_id=0, length=4}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 5,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* */ 1, 1, 1, 1, 1),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kGoAwayLength8,
                                 "{GOAWAY: flags=0, stream_id=0, length=5}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 6,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* */ 1, 1, 1, 1, 1, 1),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kGoAwayLength8,
                                 "{GOAWAY: flags=0, stream_id=0, length=6}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 7,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* */ 1, 1, 1, 1, 1, 1, 1),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kFrameSizeError,
                    absl::StrCat(RFC9113::kGoAwayLength8,
                                 "{GOAWAY: flags=0, stream_id=0, length=7}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 8,
                    /* Type (1 octet) */ 7,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 1,
                    /* */ 1, 2, 3, 4, 5, 6, 7, 8),
      Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                    Http2ErrorCode::kProtocolError,
                    absl::StrCat(RFC9113::kGoAwayStreamIdMustBeZero,
                                 "{GOAWAY: flags=0, stream_id=1, length=8}")));
}

TEST(Frame, ParseRejectsWindowUpdateFrame) {
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 0,
                    /* Type (1 octet) */ 8,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kFrameSizeError,
          absl::StrCat(RFC9113::kWindowUpdateLength4,
                       "{WINDOW_UPDATE: flags=0, stream_id=0, length=0}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 1,
                    /* Type (1 octet) */ 8,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* Window Size Increment (31 bits) */ 1),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kFrameSizeError,
          absl::StrCat(RFC9113::kWindowUpdateLength4,
                       "{WINDOW_UPDATE: flags=0, stream_id=0, length=1}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 2,
                    /* Type (1 octet) */ 8,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* Window Size Increment (31 bits) */ 1, 1),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kFrameSizeError,
          absl::StrCat(RFC9113::kWindowUpdateLength4,
                       "{WINDOW_UPDATE: flags=0, stream_id=0, length=2}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 3,
                    /* Type (1 octet) */ 8,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* Window Size Increment (31 bits) */ 1, 1, 1),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kFrameSizeError,
          absl::StrCat(RFC9113::kWindowUpdateLength4,
                       "{WINDOW_UPDATE: flags=0, stream_id=0, length=3}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 5,
                    /* Type (1 octet) */ 8,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* Window Size Increment (31 bits) */ 1, 1, 1, 1, 1),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kFrameSizeError,
          absl::StrCat(RFC9113::kWindowUpdateLength4,
                       "{WINDOW_UPDATE: flags=0, stream_id=0, length=5}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 4,
                    /* Type (1 octet) */ 8,
                    /* Unused Flags (1 octet) */ 1,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 4,
                    /* Window Size Increment (31 bits) */ 1, 1, 1, 1),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kStreamIdMustBeOdd,
                       "{WINDOW_UPDATE: flags=1, stream_id=4, length=4}")));
}

TEST(Frame, ParseRejectsWindowUpdateFrameZeroIncrement) {
  // Window Size Increment MUST be non zero
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 4,
                    /* Type (1 octet) */ 8,
                    /* Unused Flags (1 octet) */ 0xff,
                    /* Stream Identifier (31 bits) */ 0, 0, 0, 0,
                    /* Window Size Increment (31 bits) */ 0, 0, 0, 0),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kWindowSizeIncrement,
                       "{WINDOW_UPDATE: flags=255, stream_id=0, length=4}")));
  EXPECT_THAT(
      ValidateFrame(/* Length (3 octets) */ 0, 0, 4,
                    /* Type (1 octet) */ 8,
                    /* Unused Flags (1 octet) */ 0,
                    /* Stream Identifier (31 bits) */ 0x7f, 0xff, 0xff, 0xff,
                    /* Window Size Increment (31 bits) */ 0, 0, 0, 0),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(
              RFC9113::kWindowSizeIncrement,
              "{WINDOW_UPDATE: flags=0, stream_id=2147483647, length=4}")));
}

TEST(Frame, GrpcHeaderTest) {
  constexpr uint32_t kLength = 1111111;

  auto verify_header = [](const uint32_t flags, const uint32_t expected_flags,
                          const uint32_t length) {
    SliceBuffer payload;
    EXPECT_EQ(payload.Length(), 0);
    AppendGrpcHeaderToSliceBuffer(payload, flags, length);
    EXPECT_EQ(payload.Length(), kGrpcHeaderSizeInBytes);

    ValueOrHttp2Status<GrpcMessageHeader> header = ExtractGrpcHeader(payload);
    EXPECT_TRUE(header.IsOk());
    EXPECT_EQ(payload.Length(), kGrpcHeaderSizeInBytes);
    EXPECT_EQ(header.value().flags, expected_flags);
    EXPECT_EQ(header.value().length, length);
  };

  verify_header(/*flags=*/0, /*expected_flags=*/0, kLength);
  verify_header(/*flags=*/GRPC_WRITE_INTERNAL_COMPRESS,
                /*expected_flags=*/GRPC_WRITE_INTERNAL_COMPRESS, kLength);
  verify_header(/*flags=*/10, /*expected_flags=*/0, kLength);

  // Verifies that ExtractGrpcHeader rejects an unknown flags byte without
  // consuming the header.
  SliceBuffer invalid_payload;
  uint8_t* const header = invalid_payload.AddTiny(kGrpcHeaderSizeInBytes);
  header[0] = 2u;
  std::fill(header + 1, header + kGrpcHeaderSizeInBytes, 0u);
  ValueOrHttp2Status<GrpcMessageHeader> invalid_header =
      ExtractGrpcHeader(invalid_payload);
  ASSERT_FALSE(invalid_header.IsOk());
  EXPECT_EQ(invalid_payload.Length(), kGrpcHeaderSizeInBytes);
  EXPECT_THAT(ValueOrHttp2Status<GrpcMessageHeader>::TakeStatus(
                  std::move(invalid_header)),
              Http2StatusIs(Http2Status::Http2ErrorType::kStreamError,
                            Http2ErrorCode::kInternalError,
                            "Invalid gRPC header flags: 2"));
}

void MarkBufferDestroyed(void* const user_data) {
  *static_cast<bool*>(user_data) = true;
}

TEST(Frame, AppendFramePayloadToSliceBufferCoalescesSmallPayloads) {
  // Verifies that small non-inlined payloads (< GRPC_SLICE_INLINED_SIZE) with
  // distinct bytes across a 9-byte header gap coalesce into one inline slice
  // and release the backing buffer only once the last slice is moved.
  std::string backing_data =
      absl::StrCat("abc", std::string(kFrameHeaderSize, '.'), "defg");
  bool destroyed = false;
  SliceBuffer wire_buf;
  wire_buf.Append(Slice(
      grpc_slice_new_with_user_data(backing_data.data(), backing_data.size(),
                                    MarkBufferDestroyed, &destroyed)));

  SliceBuffer small_frame1;
  SliceBuffer small_frame2;
  SliceBuffer gap;
  grpc_slice_buffer_move_first_no_inline(wire_buf.c_slice_buffer(), 3u,
                                         small_frame1.c_slice_buffer());
  grpc_slice_buffer_move_first_no_inline(
      wire_buf.c_slice_buffer(), kFrameHeaderSize, gap.c_slice_buffer());
  grpc_slice_buffer_move_first_no_inline(wire_buf.c_slice_buffer(), 4u,
                                         small_frame2.c_slice_buffer());
  wire_buf.Clear();
  gap.Clear();
  ASSERT_FALSE(destroyed);

  SliceBuffer dst;
  AppendFramePayloadToSliceBuffer(dst, small_frame1);
  EXPECT_EQ(small_frame1.Length(), 0u);
  EXPECT_FALSE(destroyed);

  AppendFramePayloadToSliceBuffer(dst, small_frame2);
  EXPECT_EQ(small_frame2.Length(), 0u);
  EXPECT_TRUE(destroyed);
  EXPECT_EQ(dst.Length(), 7u);
  ASSERT_EQ(dst.Count(), 1u);
  EXPECT_EQ(dst.c_slice_at(0u).refcount, nullptr);
  EXPECT_EQ(dst.JoinIntoString(), "abcdefg");
}

TEST(Frame, AppendFramePayloadToSliceBufferRollsOverAtInlinedSizeBoundary) {
  // Verifies that the upper small-payload boundary (GRPC_SLICE_INLINED_SIZE -
  // 1) copies inline and a subsequent 2-byte payload rolls over into a second
  // inline slice, releasing the backing buffer.
  constexpr size_t kMaxSmallPayloadSize = GRPC_SLICE_INLINED_SIZE - 1u;
  const std::string first_bytes(kMaxSmallPayloadSize, 'm');
  const std::string second_bytes = "xy";
  std::string backing_data = absl::StrCat(
      first_bytes, std::string(kFrameHeaderSize, '.'), second_bytes);
  bool destroyed = false;
  SliceBuffer wire_buf;
  wire_buf.Append(Slice(
      grpc_slice_new_with_user_data(backing_data.data(), backing_data.size(),
                                    MarkBufferDestroyed, &destroyed)));

  SliceBuffer frame1;
  SliceBuffer frame2;
  SliceBuffer gap;
  grpc_slice_buffer_move_first_no_inline(
      wire_buf.c_slice_buffer(), kMaxSmallPayloadSize, frame1.c_slice_buffer());
  grpc_slice_buffer_move_first_no_inline(
      wire_buf.c_slice_buffer(), kFrameHeaderSize, gap.c_slice_buffer());
  grpc_slice_buffer_move_first_no_inline(
      wire_buf.c_slice_buffer(), second_bytes.size(), frame2.c_slice_buffer());
  wire_buf.Clear();
  gap.Clear();
  ASSERT_FALSE(destroyed);

  SliceBuffer dst;
  AppendFramePayloadToSliceBuffer(dst, frame1);
  AppendFramePayloadToSliceBuffer(dst, frame2);
  EXPECT_EQ(frame1.Length(), 0u);
  EXPECT_EQ(frame2.Length(), 0u);
  EXPECT_TRUE(destroyed);
  ASSERT_EQ(dst.Count(), 2u);
  EXPECT_EQ(dst.c_slice_at(0u).refcount, nullptr);
  EXPECT_EQ(dst.c_slice_at(1u).refcount, nullptr);
  EXPECT_EQ(dst.JoinIntoString(), absl::StrCat(first_bytes, second_bytes));
}

TEST(Frame, AppendFramePayloadToSliceBufferCoalescesMultiSliceSmallPayload) {
  // Verifies that a small payload spanning two separate backing buffers copies
  // into one inline slice and releases both backing buffers.
  std::string backing1 = "pq";
  bool destroyed1 = false;
  std::string backing2 = "rs";
  bool destroyed2 = false;
  SliceBuffer multi_slice_frame;
  multi_slice_frame.Append(Slice(grpc_slice_new_with_user_data(
      backing1.data(), backing1.size(), MarkBufferDestroyed, &destroyed1)));
  multi_slice_frame.Append(Slice(grpc_slice_new_with_user_data(
      backing2.data(), backing2.size(), MarkBufferDestroyed, &destroyed2)));
  ASSERT_EQ(multi_slice_frame.Count(), 2u);
  ASSERT_FALSE(destroyed1);
  ASSERT_FALSE(destroyed2);

  SliceBuffer dst;
  AppendFramePayloadToSliceBuffer(dst, multi_slice_frame);
  EXPECT_EQ(multi_slice_frame.Length(), 0u);
  EXPECT_TRUE(destroyed1);
  EXPECT_TRUE(destroyed2);
  ASSERT_EQ(dst.Count(), 1u);
  EXPECT_EQ(dst.c_slice_at(0u).refcount, nullptr);
  EXPECT_EQ(dst.JoinIntoString(), "pqrs");
}

TEST(Frame, AppendFramePayloadToSliceBufferLargeZeroCopyAndEmpty) {
  // Verifies that:
  // 1) Appending an empty payload into an empty dst is a no-op.
  // 2) A payload at GRPC_SLICE_INLINED_SIZE stays zero-copy (refcounted).
  // 3) A trailing empty payload after a refcounted slice does not allocate a
  //    0-byte inline slice.
  std::string backing_data(GRPC_SLICE_INLINED_SIZE, 'b');
  bool destroyed = false;
  SliceBuffer dst;

  SliceBuffer empty_initial;
  AppendFramePayloadToSliceBuffer(dst, empty_initial);
  EXPECT_EQ(dst.Length(), 0u);
  EXPECT_EQ(dst.Count(), 0u);

  SliceBuffer large_frame;
  large_frame.Append(Slice(
      grpc_slice_new_with_user_data(backing_data.data(), backing_data.size(),
                                    MarkBufferDestroyed, &destroyed)));
  AppendFramePayloadToSliceBuffer(dst, large_frame);
  EXPECT_EQ(large_frame.Length(), 0u);
  EXPECT_FALSE(destroyed);
  ASSERT_EQ(dst.Count(), 1u);
  EXPECT_NE(dst.c_slice_at(0u).refcount, nullptr);

  SliceBuffer empty_trailing;
  AppendFramePayloadToSliceBuffer(dst, empty_trailing);
  EXPECT_EQ(dst.Count(), 1u);
  EXPECT_EQ(dst.JoinIntoString(), backing_data);

  dst.Clear();
  EXPECT_TRUE(destroyed);
}

TEST(Frame, ErrorCodeConversions) {
  // Verifies round-trip error code conversions for valid HTTP/2 error codes.
  EXPECT_EQ(FrameErrorCodeToHttp2ErrorCode(0u), Http2ErrorCode::kNoError);
  EXPECT_EQ(Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kNoError), 0u);
  // 0xd is HTTP_1_1_REQUIRED, the highest RFC 9113 error code.
  EXPECT_EQ(FrameErrorCodeToHttp2ErrorCode(0xdu),
            Http2ErrorCode::kHTTP11Required);
  EXPECT_EQ(Http2ErrorCodeToFrameErrorCode(Http2ErrorCode::kHTTP11Required),
            0xdu);

  // Verifies that out-of-range wire error codes map to kInternalError.
  EXPECT_EQ(FrameErrorCodeToHttp2ErrorCode(0xeu),
            Http2ErrorCode::kInternalError);
  EXPECT_EQ(FrameErrorCodeToHttp2ErrorCode(0x100u),
            Http2ErrorCode::kInternalError);
  EXPECT_EQ(FrameErrorCodeToHttp2ErrorCode(0xffffffffu),
            Http2ErrorCode::kInternalError);
}

TEST(Frame, ValidateSettingsValuesInvalidInitialWindowSize) {
  std::vector<Http2SettingsFrame::Setting> settings;
  settings.push_back(
      {Http2Settings::kInitialWindowSizeWireId, RFC9113::kMaxSize31Bit + 1});
  EXPECT_THAT(
      ValidateSettingsValues(settings),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kFlowControlError,
          absl::StrCat(RFC9113::kIncorrectWindowSizeSetting,
                       "Invalid Setting:{setting.id:kInitialWindowSizeWireId, "
                       "setting.value: ",
                       RFC9113::kMaxSize31Bit + 1)));
}

TEST(Frame, ValidateSettingsValuesInvalidMaxFrameSize) {
  std::vector<Http2SettingsFrame::Setting> settings;
  settings.push_back(
      {Http2Settings::kMaxFrameSizeWireId, RFC9113::kMinimumFrameSize - 1});
  EXPECT_THAT(
      ValidateSettingsValues(settings),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kIncorrectFrameSizeSetting,
                       "Invalid Setting:{setting.id:kMaxFrameSizeWireId, "
                       "setting.value: ",
                       RFC9113::kMinimumFrameSize - 1)));

  settings.clear();
  settings.push_back(
      {Http2Settings::kMaxFrameSizeWireId, RFC9113::kMaximumFrameSize + 1});
  EXPECT_THAT(
      ValidateSettingsValues(settings),
      Http2StatusIs(
          Http2Status::Http2ErrorType::kConnectionError,
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kIncorrectFrameSizeSetting,
                       "Invalid Setting:{setting.id:kMaxFrameSizeWireId, "
                       "setting.value: ",
                       RFC9113::kMaximumFrameSize + 1)));
}

TEST(Frame, ValidateSettingsValuesValidSettings) {
  std::vector<Http2SettingsFrame::Setting> settings;
  settings.push_back(
      {Http2Settings::kInitialWindowSizeWireId, RFC9113::kMaxSize31Bit});
  settings.push_back(
      {Http2Settings::kMaxFrameSizeWireId, RFC9113::kMinimumFrameSize});
  settings.push_back(
      {Http2Settings::kMaxFrameSizeWireId, RFC9113::kMaximumFrameSize});
  EXPECT_TRUE(ValidateSettingsValues(settings).IsOk());
}

class ValidateFrameHeaderTest : public ::testing::TestWithParam<bool> {};

TEST_P(ValidateFrameHeaderTest, ValidateFrameHeader) {
  const bool is_client = GetParam();
  constexpr uint32_t kLastStreamId = 1;
  Http2FrameCountTracker tracker;

  // Valid frame header
  Http2FrameHeader header{/*length=*/10, /*type=kData */ 0, /*flags=*/0,
                          /*stream_id=*/1};
  EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize)
                  .IsOk());

  // Frame size larger than max frame size setting
  header = {/*length=*/101, /*type=kData */ 0, /*flags=*/0, /*stream_id=*/1};
  EXPECT_THAT(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize),
              Http2StatusIs(
                  Http2Status::Http2ErrorType::kConnectionError,
                  Http2ErrorCode::kFrameSizeError,
                  absl::StrCat(RFC9113::kFrameSizeLargerThanMaxFrameSizeSetting,
                               ", Current Size = 101, Max Size = 100")));

  // Step: Test frame size exactly equal to max frame size setting.
  // Expected outcome: Validation should succeed because it's within the limit.
  header = {/*length=*/100u, /*type=kData*/ 0u, /*flags=*/0u, /*stream_id=*/1u};
  EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100u,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0u, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize)
                  .IsOk());

  // Step: Test frame size exactly one less than max frame size setting.
  // Expected outcome: Validation should succeed because it's within the limit.
  header = {/*length=*/99u, /*type=kData*/ 0u, /*flags=*/0u, /*stream_id=*/1u};
  EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100u,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0u, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize)
                  .IsOk());

  // Header in progress, but current frame is not continuation
  header = {/*length=*/10, /*type=kData */ 0, /*flags=*/0, /*stream_id=*/1};
  EXPECT_THAT(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                  /*incoming_header_in_progress=*/true,
                                  /*incoming_header_stream_id=*/1, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize),
              Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                            Http2ErrorCode::kProtocolError,
                            RFC9113::kAssemblerContiguousSequenceError));

  // Header in progress, current frame is continuation, but stream id mismatch
  header = {/*length=*/10, /*type=kContinuation */ 9, /*flags=*/0,
            /*stream_id=*/3};
  EXPECT_THAT(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                  /*incoming_header_in_progress=*/true,
                                  /*incoming_header_stream_id=*/1, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize),
              Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                            Http2ErrorCode::kProtocolError,
                            RFC9113::kAssemblerContiguousSequenceError));

  // Header in progress, current frame is continuation, stream id matches
  header = {/*length=*/100, /*type=kContinuation */ 9, /*flags=*/0,
            /*stream_id=*/1};
  EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                  /*incoming_header_in_progress=*/true,
                                  /*incoming_header_stream_id=*/1, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize)
                  .IsOk());

  if (is_client) {
    // Received a data frame with a stream id larger than the last stream id
    // sent
    header = {/*length=*/10, /*type=kData*/ 0, /*flags=*/0, /*stream_id=*/5};
    EXPECT_THAT(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                    /*incoming_header_in_progress=*/false,
                                    /*incoming_header_stream_id=*/0, header,
                                    kLastStreamId, is_client,
                                    /*is_first_settings_processed=*/true,
                                    tracker, GrpcErrors::kMaxSecurityFrameSize),
                Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                              Http2ErrorCode::kProtocolError,
                              RFC9113::kUnknownStreamId));

    // Step: Received a data frame to client with stream id exactly equal to the
    // last stream id. Expected outcome: Validation should succeed because it's
    // not larger than the last stream id.
    header = {/*length=*/10u, /*type=kData*/ 0u, /*flags=*/0u,
              /*stream_id=*/1u};
    EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100u,
                                    /*incoming_header_in_progress=*/false,
                                    /*incoming_header_stream_id=*/0u, header,
                                    kLastStreamId, is_client,
                                    /*is_first_settings_processed=*/true,
                                    tracker, GrpcErrors::kMaxSecurityFrameSize)
                    .IsOk());

    // Step: Received a data frame to client with stream id less than the last
    // stream id. Expected outcome: Validation should succeed because it's not
    // larger than the last stream id.
    header = {/*length=*/10u, /*type=kData*/ 0u, /*flags=*/0u,
              /*stream_id=*/1u};
    EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100u,
                                    /*incoming_header_in_progress=*/false,
                                    /*incoming_header_stream_id=*/0u, header,
                                    /*last_stream_id=*/3u, is_client,
                                    /*is_first_settings_processed=*/true,
                                    tracker, GrpcErrors::kMaxSecurityFrameSize)
                    .IsOk());
  } else {
    // Verifies that a server rejects non-metadata frames on an idle stream.
    header = {/*length=*/10u, /*type=kData*/ 0u, /*flags=*/0u,
              /*stream_id=*/5u};
    EXPECT_THAT(ValidateFrameHeader(/*max_frame_size_setting=*/100u,
                                    /*incoming_header_in_progress=*/false,
                                    /*incoming_header_stream_id=*/0u, header,
                                    kLastStreamId, is_client,
                                    /*is_first_settings_processed=*/true,
                                    tracker, GrpcErrors::kMaxSecurityFrameSize),
                Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                              Http2ErrorCode::kProtocolError,
                              RFC9113::kIdleStreamError));

    // Verifies that a server accepts a HEADERS frame initiating a new stream.
    header = {/*length=*/10u, /*type=kHeader*/ 1u, /*flags=*/4u,
              /*stream_id=*/5u};
    EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100u,
                                    /*incoming_header_in_progress=*/false,
                                    /*incoming_header_stream_id=*/0u, header,
                                    kLastStreamId, is_client,
                                    /*is_first_settings_processed=*/true,
                                    tracker, GrpcErrors::kMaxSecurityFrameSize)
                    .IsOk());
  }

  // If first settings frame is not received, and we receive a data frame,
  // it is a protocol error.
  header = {/*length=*/10, /*type=kData*/ 0, /*flags=*/0, /*stream_id=*/1};
  EXPECT_THAT(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/false,
                                  tracker, GrpcErrors::kMaxSecurityFrameSize),
              Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                            Http2ErrorCode::kProtocolError,
                            is_client ? RFC9113::kFirstSettingsFrameClient
                                      : RFC9113::kFirstSettingsFrameServer));

  // If first settings frame is not processed, and we receive a SETTINGS frame,
  // it is valid.
  header = {/*length=*/0, /*type=kSettings*/ 4, /*flags=*/0, /*stream_id=*/0};
  EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/false,
                                  tracker, GrpcErrors::kMaxSecurityFrameSize)
                  .IsOk());
  // If first settings frame is not processed, and we receive a SETTINGS ACK
  // frame, it is NOT valid.
  header = {/*length=*/0, /*type=kSettings*/ 4, /*flags=*/1, /*stream_id=*/0};
  EXPECT_THAT(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/false,
                                  tracker, GrpcErrors::kMaxSecurityFrameSize),
              Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                            Http2ErrorCode::kProtocolError,
                            is_client ? RFC9113::kFirstSettingsFrameClient
                                      : RFC9113::kFirstSettingsFrameServer));

  // Step: Test security frame size exactly equal to 16KB maximum limit.
  // Also test that all flags are set to 1. These flags should be ignored.
  // Expected outcome: Validation should succeed because it is within the limit.
  header = {/*length=*/16384u, /*type=kCustomSecurity*/ 200u, /*flags=*/0xffu,
            /*stream_id=*/0u};
  EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/65535u,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0u, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize)
                  .IsOk());

  // Step: Test security frame size exceeding 16KB by 1 byte.
  // Expected outcome: Validation should fail with kFrameSizeError.
  header = {/*length=*/16385u, /*type=kCustomSecurity*/ 200u, /*flags=*/0u,
            /*stream_id=*/0u};
  EXPECT_THAT(ValidateFrameHeader(/*max_frame_size_setting=*/65535u,
                                  /*incoming_header_in_progress=*/false,
                                  /*incoming_header_stream_id=*/0u, header,
                                  kLastStreamId, is_client,
                                  /*is_first_settings_processed=*/true, tracker,
                                  GrpcErrors::kMaxSecurityFrameSize),
              Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                            Http2ErrorCode::kFrameSizeError,
                            absl::StrCat(GrpcErrors::kSecurityFrameTooLarge,
                                         GrpcErrors::kMaxSecurityFrameSize,
                                         ", Received size : 16385")));
}

// Validates that exceeding maximum limits for empty DATA frames and empty
// CONTINUATION frames correctly returns an EnhanceYourCalm error.
TEST_P(ValidateFrameHeaderTest, Http2FrameCountTrackerLimits) {
  const bool is_client = GetParam();
  constexpr uint32_t kLastStreamId = 1;

  // Step 1: Test zero-length DATA frame limit and non-counted cases.
  {
    Http2FrameCountTracker data_tracker;
    data_tracker.noop_data_frames = kMaxNoopDataFrames - 5;
    Http2FrameHeader data_header{/*length=*/0, /*type=kData*/ 0, /*flags=*/0,
                                 /*stream_id=*/1};
    const Http2FrameHeader non_empty_data_header{
        /*length=*/10u, /*type=kData*/ 0u, /*flags=*/0u, /*stream_id=*/1u};
    const Http2FrameHeader end_stream_data_header{
        /*length=*/0u, /*type=kData*/ 0u, /*flags=END_STREAM*/ 1u,
        /*stream_id=*/1u};

    // Non-empty and END_STREAM DATA frames must not increment count.
    EXPECT_TRUE(
        ValidateFrameHeader(/*max_frame_size_setting=*/100u,
                            /*incoming_header_in_progress=*/false,
                            /*incoming_header_stream_id=*/0u,
                            non_empty_data_header, kLastStreamId, is_client,
                            /*is_first_settings_processed=*/true, data_tracker,
                            GrpcErrors::kMaxSecurityFrameSize)
            .IsOk());
    EXPECT_EQ(data_tracker.noop_data_frames, kMaxNoopDataFrames - 5u);
    EXPECT_TRUE(
        ValidateFrameHeader(/*max_frame_size_setting=*/100u,
                            /*incoming_header_in_progress=*/false,
                            /*incoming_header_stream_id=*/0u,
                            end_stream_data_header, kLastStreamId, is_client,
                            /*is_first_settings_processed=*/true, data_tracker,
                            GrpcErrors::kMaxSecurityFrameSize)
            .IsOk());
    EXPECT_EQ(data_tracker.noop_data_frames, kMaxNoopDataFrames - 5u);

    // Empty DATA frames without END_STREAM must increment the count.
    for (int i = data_tracker.noop_data_frames;
         i < static_cast<int>(kMaxNoopDataFrames) - 1; ++i) {
      EXPECT_TRUE(ValidateFrameHeader(/*max_frame_size_setting=*/100,
                                      /*incoming_header_in_progress=*/false,
                                      /*incoming_header_stream_id=*/0,
                                      data_header, kLastStreamId, is_client,
                                      /*is_first_settings_processed=*/true,
                                      data_tracker,
                                      GrpcErrors::kMaxSecurityFrameSize)
                      .IsOk());
    }
    EXPECT_EQ(data_tracker.noop_data_frames, kMaxNoopDataFrames - 1u);

    // The kMaxNoopDataFrames-th empty DATA frame without END_STREAM triggers
    // an ENHANCE_YOUR_CALM connection error.
    Http2Status status = ValidateFrameHeader(
        /*max_frame_size_setting=*/100,
        /*incoming_header_in_progress=*/false,
        /*incoming_header_stream_id=*/0, data_header, kLastStreamId, is_client,
        /*is_first_settings_processed=*/true, data_tracker,
        GrpcErrors::kMaxSecurityFrameSize);
    EXPECT_THAT(status,
                Http2StatusIs(Http2Status::Http2ErrorType::kConnectionError,
                              Http2ErrorCode::kEnhanceYourCalm,
                              GrpcErrors::kTooManyZeroLengthDataFrames));
  }

  // Step 2: Test zero-length CONTINUATION frame limit and non-counted cases.
  {
    constexpr uint8_t kContinuationFrameType = 9u;
    constexpr uint8_t kEndHeadersFlag = 4u;
    Http2FrameCountTracker continuation_tracker;
    const Http2FrameHeader empty_continuation_header{
        /*length=*/0u, kContinuationFrameType, /*flags=*/0u, /*stream_id=*/1u};
    const Http2FrameHeader non_empty_continuation_header{
        /*length=*/10u, kContinuationFrameType, /*flags=*/0u, /*stream_id=*/1u};
    const Http2FrameHeader end_headers_continuation_header{
        /*length=*/0u, kContinuationFrameType, /*flags=*/kEndHeadersFlag,
        /*stream_id=*/1u};

    // Non-empty and END_HEADERS CONTINUATION frames must not increment count.
    EXPECT_TRUE(ValidateFrameHeader(
                    /*max_frame_size_setting=*/100u,
                    /*incoming_header_in_progress=*/true,
                    /*incoming_header_stream_id=*/1u,
                    non_empty_continuation_header, kLastStreamId, is_client,
                    /*is_first_settings_processed=*/true, continuation_tracker,
                    GrpcErrors::kMaxSecurityFrameSize)
                    .IsOk());
    EXPECT_EQ(continuation_tracker.noop_continuation_frames, 0u);
    EXPECT_TRUE(ValidateFrameHeader(
                    /*max_frame_size_setting=*/100u,
                    /*incoming_header_in_progress=*/true,
                    /*incoming_header_stream_id=*/1u,
                    end_headers_continuation_header, kLastStreamId, is_client,
                    /*is_first_settings_processed=*/true, continuation_tracker,
                    GrpcErrors::kMaxSecurityFrameSize)
                    .IsOk());
    EXPECT_EQ(continuation_tracker.noop_continuation_frames, 0u);

    // Empty CONTINUATION frames without END_HEADERS must increment the count.
    for (uint16_t i = 0u; i < kMaxNoopContinuationFrames - 1u; ++i) {
      EXPECT_TRUE(ValidateFrameHeader(
                      /*max_frame_size_setting=*/100u,
                      /*incoming_header_in_progress=*/true,
                      /*incoming_header_stream_id=*/1u,
                      empty_continuation_header, kLastStreamId, is_client,
                      /*is_first_settings_processed=*/true,
                      continuation_tracker, GrpcErrors::kMaxSecurityFrameSize)
                      .IsOk());
    }
    EXPECT_EQ(continuation_tracker.noop_continuation_frames,
              kMaxNoopContinuationFrames - 1u);

    // The kMaxNoopContinuationFrames-th empty CONTINUATION frame without
    // END_HEADERS triggers an ENHANCE_YOUR_CALM connection error.
    const Http2Status status = ValidateFrameHeader(
        /*max_frame_size_setting=*/100u,
        /*incoming_header_in_progress=*/true,
        /*incoming_header_stream_id=*/1u, empty_continuation_header,
        kLastStreamId, is_client,
        /*is_first_settings_processed=*/true, continuation_tracker,
        GrpcErrors::kMaxSecurityFrameSize);
    EXPECT_THAT(status, Http2StatusIs(
                            Http2Status::Http2ErrorType::kConnectionError,
                            Http2ErrorCode::kEnhanceYourCalm,
                            GrpcErrors::kTooManyZeroLengthContinuationFrames));
  }
}

INSTANTIATE_TEST_SUITE_P(ValidateFrameHeader, ValidateFrameHeaderTest,
                         ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "Client" : "Server";
                         });

TEST(FrameSize, Http2FrameSizeTest) {
  constexpr absl::string_view kPayload = "hello";
  constexpr size_t kPayloadSize = kPayload.size();
  EXPECT_EQ(GetFrameMemoryUsage(
                Http2DataFrame{/*stream_id=*/1, /*end_stream=*/false,
                               /*payload=*/SliceBufferFromString(kPayload)}),
            sizeof(Http2DataFrame) + kPayloadSize);
  EXPECT_EQ(GetFrameMemoryUsage(Http2HeaderFrame{
                /*stream_id=*/1, /*end_headers=*/false, /*end_stream=*/false,
                /*payload=*/SliceBufferFromString(kPayload)}),
            sizeof(Http2HeaderFrame) + kPayloadSize);
  EXPECT_EQ(GetFrameMemoryUsage(Http2ContinuationFrame{
                /*stream_id=*/1, /*end_headers=*/false,
                /*payload=*/SliceBufferFromString(kPayload)}),
            sizeof(Http2ContinuationFrame) + kPayloadSize);
  EXPECT_EQ(
      GetFrameMemoryUsage(Http2RstStreamFrame{
          /*stream_id=*/1,
          /*error_code=*/static_cast<uint32_t>(Http2ErrorCode::kConnectError)}),
      sizeof(Http2RstStreamFrame));
  EXPECT_EQ(GetFrameMemoryUsage(Http2SettingsFrame{}),
            sizeof(Http2SettingsFrame));
  EXPECT_EQ(
      GetFrameMemoryUsage(Http2SettingsFrame{
          /*ack=*/false,
          /*settings=*/{{/*id=*/0x1234, /*value=*/0x9abcdef0},
                        {/*id=*/0x5678, /*value=*/0x12345678}}}),
      sizeof(Http2SettingsFrame) + (2 * sizeof(Http2SettingsFrame::Setting)));
  EXPECT_EQ(GetFrameMemoryUsage(
                Http2PingFrame{/*ack=*/false, /*opaque=*/0x123456789abcdef0}),
            sizeof(Http2PingFrame));
  EXPECT_EQ(GetFrameMemoryUsage(Http2GoawayFrame{
                /*last_stream_id=*/0x12345678,
                /*error_code=*/
                static_cast<uint32_t>(Http2ErrorCode::kEnhanceYourCalm),
                /*debug_data=*/Slice::FromCopiedString(kPayload)}),
            sizeof(Http2GoawayFrame) + kPayloadSize);
  EXPECT_EQ(GetFrameMemoryUsage(Http2WindowUpdateFrame{/*stream_id=*/1,
                                                       /*increment=*/12345678}),
            sizeof(Http2WindowUpdateFrame));
  EXPECT_EQ(GetFrameMemoryUsage(Http2SecurityFrame{
                /*payload=*/SliceBufferFromString(kPayload)}),
            sizeof(Http2SecurityFrame) + kPayloadSize);
  EXPECT_EQ(GetFrameMemoryUsage(Http2EmptyFrame{}), sizeof(Http2EmptyFrame));
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

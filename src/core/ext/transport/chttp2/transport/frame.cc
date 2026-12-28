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

#include <grpc/support/port_platform.h>
#include <stddef.h>

#include <cstdint>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "src/core/call/message.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/lib/debug/trace_impl.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/util/crash.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/memory_usage.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

using grpc_core::http2::Http2ErrorCode;
using grpc_core::http2::Http2Status;
using grpc_core::http2::ValueOrHttp2Status;

namespace grpc_core {

#define GRPC_HTTP2_FRAME_DLOG \
  DLOG_IF(INFO, GRPC_TRACE_FLAG_ENABLED(http2_ph2_transport))

///////////////////////////////////////////////////////////////////////////////
// Settings Frame Validations

bool IsUnknownSetting(const uint16_t setting_id) {
  // RFC9113 : An endpoint that receives a SETTINGS frame with any unknown
  // or unsupported identifier MUST ignore that setting.
  return setting_id < Http2Settings::kHeaderTableSizeWireId ||
         setting_id > Http2Settings::kGrpcAllowSecurityFrameWireId ||
         (setting_id > Http2Settings::kMaxHeaderListSizeWireId &&
          setting_id < Http2Settings::kGrpcAllowTrueBinaryMetadataWireId);
}

Http2Status ValidateSettingsValues(
    std::vector<Http2SettingsFrame::Setting>& list) {
  for (const Http2SettingsFrame::Setting& setting : list) {
    if (GPR_UNLIKELY(setting.id == Http2Settings::kInitialWindowSizeWireId &&
                     setting.value > RFC9113::kMaxSize31Bit)) {
      LOG(ERROR)
          << "ValidateSettingsValues Invalid "
             "Setting:{setting.id:kInitialWindowSizeWireId, setting.value: "
          << setting.value << "}";
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kFlowControlError,
          absl::StrCat(RFC9113::kIncorrectWindowSizeSetting,
                       "Invalid Setting:{setting.id:kInitialWindowSizeWireId, "
                       "setting.value: ",
                       setting.value));
    } else if (GPR_UNLIKELY(setting.id == Http2Settings::kMaxFrameSizeWireId &&
                            (setting.value < RFC9113::kMinimumFrameSize ||
                             setting.value > RFC9113::kMaximumFrameSize))) {
      LOG(ERROR) << "ValidateSettingsValues Invalid "
                    "Setting:{setting.id:kMaxFrameSizeWireId, setting.value: "
                 << setting.value << "}";
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kIncorrectFrameSizeSetting,
                       "Invalid Setting:{setting.id:kMaxFrameSizeWireId, "
                       "setting.value: ",
                       setting.value));
    }
  }
  DVLOG(2) << "Http2Transport ValidateSettingsValues Valid";
  return Http2Status::Ok();
}

namespace {

///////////////////////////////////////////////////////////////////////////////
// HTTP2 Framing Code

// HTTP2 Frame Types
enum class FrameType : uint8_t {
  kData = 0,
  kHeader = 1,
  // type 2 was Priority which has been deprecated.
  kRstStream = 3,
  kSettings = 4,
  kPushPromise = 5,
  kPing = 6,
  kGoaway = 7,
  kWindowUpdate = 8,
  kContinuation = 9,
  kCustomSecurity = 200,  // Custom Frame Type
};

constexpr uint8_t kFlagEndStream = 1;
constexpr uint8_t kFlagAck = 1;
constexpr uint8_t kFlagEndHeaders = 4;
constexpr uint8_t kFlagPadded = 8;
constexpr uint8_t kFlagPriority = 0x20;

void Write2b(uint16_t x, uint8_t* output) {
  output[0] = static_cast<uint8_t>(x >> 8);
  output[1] = static_cast<uint8_t>(x);
}

uint16_t Read2b(const uint8_t* input) {
  return static_cast<uint16_t>(input[0]) << 8 | static_cast<uint16_t>(input[1]);
}

void Write3b(uint32_t x, uint8_t* output) {
  GRPC_CHECK_LT(x, 16777216u);
  output[0] = static_cast<uint8_t>(x >> 16);
  output[1] = static_cast<uint8_t>(x >> 8);
  output[2] = static_cast<uint8_t>(x);
}

uint32_t Read3b(const uint8_t* input) {
  return static_cast<uint32_t>(input[0]) << 16 |
         static_cast<uint32_t>(input[1]) << 8 | static_cast<uint32_t>(input[2]);
}

constexpr uint32_t k8BitMask = 0x7f;

void Write31bits(uint32_t x, uint8_t* output) {
  output[0] = static_cast<uint8_t>(k8BitMask & (x >> 24));
  output[1] = static_cast<uint8_t>(x >> 16);
  output[2] = static_cast<uint8_t>(x >> 8);
  output[3] = static_cast<uint8_t>(x);
}

uint32_t Read31bits(const uint8_t* input) {
  return (k8BitMask & static_cast<uint32_t>(input[0])) << 24 |
         static_cast<uint32_t>(input[1]) << 16 |
         static_cast<uint32_t>(input[2]) << 8 | static_cast<uint32_t>(input[3]);
}

void Write4b(uint32_t x, uint8_t* output) {
  output[0] = static_cast<uint8_t>(x >> 24);
  output[1] = static_cast<uint8_t>(x >> 16);
  output[2] = static_cast<uint8_t>(x >> 8);
  output[3] = static_cast<uint8_t>(x);
}

uint32_t Read4b(const uint8_t* input) {
  return static_cast<uint32_t>(input[0]) << 24 |
         static_cast<uint32_t>(input[1]) << 16 |
         static_cast<uint32_t>(input[2]) << 8 | static_cast<uint32_t>(input[3]);
}

void Write8b(uint64_t x, uint8_t* output) {
  output[0] = static_cast<uint8_t>(x >> 56);
  output[1] = static_cast<uint8_t>(x >> 48);
  output[2] = static_cast<uint8_t>(x >> 40);
  output[3] = static_cast<uint8_t>(x >> 32);
  output[4] = static_cast<uint8_t>(x >> 24);
  output[5] = static_cast<uint8_t>(x >> 16);
  output[6] = static_cast<uint8_t>(x >> 8);
  output[7] = static_cast<uint8_t>(x);
}

uint64_t Read8b(const uint8_t* input) {
  return static_cast<uint64_t>(input[0]) << 56 |
         static_cast<uint64_t>(input[1]) << 48 |
         static_cast<uint64_t>(input[2]) << 40 |
         static_cast<uint64_t>(input[3]) << 32 |
         static_cast<uint64_t>(input[4]) << 24 |
         static_cast<uint64_t>(input[5]) << 16 |
         static_cast<uint64_t>(input[6]) << 8 | static_cast<uint64_t>(input[7]);
}

uint8_t MaybeFlag(bool condition, uint8_t flag_mask) {
  return condition ? flag_mask : 0;
}

bool ExtractFlag(uint8_t flags, uint8_t flag_mask) {
  return (flags & flag_mask) != 0;
}

class SerializeExtraBytesRequired {
 public:
  size_t operator()(const Http2DataFrame&) { return 0; }
  size_t operator()(const Http2HeaderFrame&) { return 0; }
  size_t operator()(const Http2ContinuationFrame&) { return 0; }
  size_t operator()(const Http2RstStreamFrame&) { return 4; }
  size_t operator()(const Http2SettingsFrame& f) {
    return 6 * f.settings.size();
  }
  size_t operator()(const Http2PingFrame&) { return 8; }
  size_t operator()(const Http2GoawayFrame&) { return 8; }
  size_t operator()(const Http2WindowUpdateFrame&) { return 4; }
  size_t operator()(const Http2SecurityFrame&) { return 0; }
  size_t operator()(const Http2UnknownFrame&) { Crash("unreachable"); }
  size_t operator()(const Http2EmptyFrame&) { return 0; }
};

class SerializeHeaderAndPayload {
  // TODO(tjagtap) [PH2][P2] : Plumb this with settings.peer().max_frame_size()
  // to make sure that we never send a bad frame.
 public:
  SerializeHeaderAndPayload(size_t extra_bytes, SliceBuffer& out,
                            SerializeReturn& serialize_return)
      : out_(out),
        extra_bytes_(MutableSlice::CreateUninitialized(extra_bytes)),
        serialize_return_(serialize_return) {}

  void operator()(Http2DataFrame& frame) {
    GRPC_HTTP2_FRAME_DLOG
        << "SerializeHeaderAndPayload Http2DataFrame Type:0 { stream_id:"
        << frame.stream_id << ", end_stream:" << frame.end_stream
        << ", payload_length:" << frame.payload.Length() << "}";
    MutableSlice hdr = extra_bytes_.TakeFirst(kFrameHeaderSize);
    Http2FrameHeader{static_cast<uint32_t>(frame.payload.Length()),
                     static_cast<uint8_t>(FrameType::kData),
                     MaybeFlag(frame.end_stream, kFlagEndStream),
                     frame.stream_id}
        .Serialize(hdr.begin());
    out_.AppendIndexed(Slice(std::move(hdr)));
    out_.TakeAndAppend(frame.payload);
    serialize_return_.should_reset_ping_clock = true;
  }

  void operator()(Http2HeaderFrame& frame) {
    GRPC_HTTP2_FRAME_DLOG
        << "SerializeHeaderAndPayload Http2HeaderFrame Type:1 { stream_id:"
        << frame.stream_id << ", end_headers:" << frame.end_headers
        << ", end_stream:" << frame.end_stream
        << ", payload_length:" << frame.payload.Length() << "}";
    MutableSlice hdr = extra_bytes_.TakeFirst(kFrameHeaderSize);
    Http2FrameHeader{
        static_cast<uint32_t>(frame.payload.Length()),
        static_cast<uint8_t>(FrameType::kHeader),
        static_cast<uint8_t>(MaybeFlag(frame.end_headers, kFlagEndHeaders) |
                             MaybeFlag(frame.end_stream, kFlagEndStream)),
        frame.stream_id}
        .Serialize(hdr.begin());
    out_.AppendIndexed(Slice(std::move(hdr)));
    out_.TakeAndAppend(frame.payload);
    serialize_return_.should_reset_ping_clock = true;
  }

  void operator()(Http2ContinuationFrame& frame) {
    GRPC_HTTP2_FRAME_DLOG << "SerializeHeaderAndPayload Http2ContinuationFrame "
                             "Type:9 { stream_id:"
                          << frame.stream_id
                          << ", end_headers:" << frame.end_headers
                          << ", payload_length:" << frame.payload.Length()
                          << "}";
    MutableSlice hdr = extra_bytes_.TakeFirst(kFrameHeaderSize);
    Http2FrameHeader{
        static_cast<uint32_t>(frame.payload.Length()),
        static_cast<uint8_t>(FrameType::kContinuation),
        static_cast<uint8_t>(MaybeFlag(frame.end_headers, kFlagEndHeaders)),
        frame.stream_id}
        .Serialize(hdr.begin());
    out_.AppendIndexed(Slice(std::move(hdr)));
    out_.TakeAndAppend(frame.payload);
    serialize_return_.should_reset_ping_clock = true;
  }

  void operator()(Http2RstStreamFrame& frame) {
    GRPC_HTTP2_FRAME_DLOG
        << "SerializeHeaderAndPayload Http2RstStreamFrame Type:3 { stream_id:"
        << frame.stream_id << ", error_code:" << frame.error_code << "}";
    MutableSlice hdr_and_payload = extra_bytes_.TakeFirst(kFrameHeaderSize + 4);
    Http2FrameHeader{4, static_cast<uint8_t>(FrameType::kRstStream), 0,
                     frame.stream_id}
        .Serialize(hdr_and_payload.begin());
    Write4b(frame.error_code, hdr_and_payload.begin() + kFrameHeaderSize);
    out_.AppendIndexed(Slice(std::move(hdr_and_payload)));
  }

  void operator()(Http2SettingsFrame& frame) {
    GRPC_HTTP2_FRAME_DLOG
        << "SerializeHeaderAndPayload Http2SettingsFrame Type:4 { ack:"
        << frame.ack << ", length:" << frame.settings.size() << ", settings:["
        << DebugStringSettings(frame.settings) << "] }";
    // Six bytes per setting (u16 id, u32 value)
    const size_t payload_size = 6 * frame.settings.size();
    MutableSlice hdr_and_payload =
        extra_bytes_.TakeFirst(kFrameHeaderSize + payload_size);
    Http2FrameHeader{static_cast<uint32_t>(payload_size),
                     static_cast<uint8_t>(FrameType::kSettings),
                     MaybeFlag(frame.ack, kFlagAck), 0}
        .Serialize(hdr_and_payload.begin());
    size_t offset = kFrameHeaderSize;
    for (const Http2SettingsFrame::Setting& setting : frame.settings) {
      Write2b(setting.id, hdr_and_payload.begin() + offset);
      Write4b(setting.value, hdr_and_payload.begin() + offset + 2);
      offset += 6;
    }
    out_.AppendIndexed(Slice(std::move(hdr_and_payload)));
  }

  void operator()(Http2PingFrame& frame) {
    GRPC_HTTP2_FRAME_DLOG
        << "SerializeHeaderAndPayload Http2PingFrame Type:6 { ack:" << frame.ack
        << ", opaque:" << frame.opaque << "}";
    MutableSlice hdr_and_payload = extra_bytes_.TakeFirst(kFrameHeaderSize + 8);
    Http2FrameHeader{8, static_cast<uint8_t>(FrameType::kPing),
                     MaybeFlag(frame.ack, kFlagAck), 0}
        .Serialize(hdr_and_payload.begin());
    Write8b(frame.opaque, hdr_and_payload.begin() + kFrameHeaderSize);
    out_.AppendIndexed(Slice(std::move(hdr_and_payload)));
  }

  void operator()(Http2GoawayFrame& frame) {
    // Cap debug data so the serialized GOAWAY payload fits in 24 bits.
    if (GPR_UNLIKELY(frame.debug_data.length() >
                     RFC9113::kMaxGoawayDebugDataLength)) {
      LOG(ERROR) << "Http2GoawayFrame debug_data length ("
                 << frame.debug_data.length() << ") exceeds max ("
                 << RFC9113::kMaxGoawayDebugDataLength << "). Truncating.";
      frame.debug_data =
          frame.debug_data.TakeSubSlice(0u, RFC9113::kMaxGoawayDebugDataLength);
    }
    GRPC_HTTP2_FRAME_DLOG
        << "SerializeHeaderAndPayload Http2GoawayFrame Type:7 { last_stream_id:"
        << frame.last_stream_id << ", error_code:" << frame.error_code
        << ", debug_data:" << frame.debug_data.as_string_view() << "}";
    MutableSlice hdr_and_fixed_payload =
        extra_bytes_.TakeFirst(kFrameHeaderSize + 8);
    Http2FrameHeader{static_cast<uint32_t>(8u + frame.debug_data.length()),
                     static_cast<uint8_t>(FrameType::kGoaway), 0, 0}
        .Serialize(hdr_and_fixed_payload.begin());
    if (GPR_UNLIKELY(frame.last_stream_id > RFC9113::kMaxStreamId31Bit)) {
      LOG(ERROR) << "Stream ID will be truncated. The MSB will be set to 0 "
                 << frame.last_stream_id;
    }
    Write31bits(frame.last_stream_id,
                hdr_and_fixed_payload.begin() + kFrameHeaderSize);
    Write4b(frame.error_code,
            hdr_and_fixed_payload.begin() + kFrameHeaderSize + 4);
    out_.AppendIndexed(Slice(std::move(hdr_and_fixed_payload)));
    out_.AppendIndexed(std::move(frame.debug_data));
  }

  void operator()(Http2WindowUpdateFrame& frame) {
    GRPC_HTTP2_FRAME_DLOG << "SerializeHeaderAndPayload Http2WindowUpdateFrame "
                             "Type:8 { stream_id:"
                          << frame.stream_id
                          << ", increment:" << frame.increment << "}";
    MutableSlice hdr_and_payload = extra_bytes_.TakeFirst(kFrameHeaderSize + 4);
    Http2FrameHeader{4, static_cast<uint8_t>(FrameType::kWindowUpdate), 0,
                     frame.stream_id}
        .Serialize(hdr_and_payload.begin());
    if (GPR_UNLIKELY(frame.increment > RFC9113::kMaxStreamId31Bit)) {
      LOG(ERROR) << "Http2WindowUpdateFrame increment will be truncated to 31 "
                    "bits. The MSB will be set to 0 "
                 << frame.increment;
    }
    Write31bits(frame.increment, hdr_and_payload.begin() + kFrameHeaderSize);
    out_.AppendIndexed(Slice(std::move(hdr_and_payload)));
    serialize_return_.should_reset_ping_clock = true;
  }

  void operator()(Http2SecurityFrame& frame) {
    GRPC_HTTP2_FRAME_DLOG << "SerializeHeaderAndPayload Http2SecurityFrame "
                             "Type:200 { payload_length:"
                          << frame.payload.Length() << ", payload: redacted}";
    MutableSlice hdr = extra_bytes_.TakeFirst(kFrameHeaderSize);
    Http2FrameHeader{static_cast<uint32_t>(frame.payload.Length()),
                     static_cast<uint8_t>(FrameType::kCustomSecurity), 0, 0}
        .Serialize(hdr.begin());
    out_.AppendIndexed(Slice(std::move(hdr)));
    out_.TakeAndAppend(frame.payload);
  }

  void operator()(Http2UnknownFrame&) { Crash("unreachable"); }

  void operator()(Http2EmptyFrame&) {
    GRPC_HTTP2_FRAME_DLOG << "SerializeHeaderAndPayload Http2EmptyFrame {}";
  }

 private:
  std::string DebugStringSettings(
      const std::vector<Http2SettingsFrame::Setting>& settings) {
    std::string settings_str;
    for (const Http2SettingsFrame::Setting& setting : settings) {
      absl::StrAppend(&settings_str, " {id:", setting.id,
                      ", value:", setting.value, "}");
    }
    return settings_str;
  }

  SliceBuffer& out_;
  MutableSlice extra_bytes_;
  SerializeReturn& serialize_return_;
};

Http2Status StripPadding(const Http2FrameHeader& hdr, SliceBuffer& payload) {
  if (GPR_UNLIKELY(payload.Length() < 1)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kProtocolError,
        absl::StrCat(RFC9113::kFrameParserIncorrectPadding, hdr.ToString()));
  }
  const size_t payload_size = payload.Length();
  uint8_t padding_bytes;
  payload.MoveFirstNBytesIntoBuffer(1, &padding_bytes);

  if (GPR_UNLIKELY(payload_size <= padding_bytes)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kProtocolError,
        absl::StrCat(RFC9113::kPaddingLengthLargerThanFrameLength,
                     hdr.ToString()));
  }

  // We dont check for padding being zero.
  // No point checking bytes that will be discarded.
  // RFC9113 : A receiver is not obligated to verify padding but MAY treat
  // non-zero padding as a connection error of type PROTOCOL_ERROR.
  payload.RemoveLastNBytes(padding_bytes);
  return Http2Status::Ok();
}

ValueOrHttp2Status<Http2Frame> ParseDataFrame(const Http2FrameHeader& hdr,
                                              SliceBuffer& payload) {
  if (GPR_UNLIKELY((hdr.stream_id % 2) == 0)) {
    if ((hdr.stream_id == 0)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kDataStreamIdMustBeNonZero, hdr.ToString()));
    } else {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kStreamIdMustBeOdd, hdr.ToString()));
    }
  }

  if (hdr.flags & kFlagPadded) {
    Http2Status s = StripPadding(hdr, payload);
    if (GPR_UNLIKELY(!s.IsOk())) {
      return ValueOrHttp2Status<Http2Frame>(std::move(s));
    }
  }

  return ValueOrHttp2Status<Http2Frame>(
      Http2DataFrame{hdr.stream_id, ExtractFlag(hdr.flags, kFlagEndStream),
                     std::move(payload)});
}

// This function MUST NOT return a Http2StreamError. Doing this will cause the
// HPACK state to be corrupted.
ValueOrHttp2Status<Http2Frame> ParseHeaderFrame(const Http2FrameHeader& hdr,
                                                SliceBuffer& payload) {
  if (GPR_UNLIKELY((hdr.stream_id % 2) == 0)) {
    if (hdr.stream_id == 0) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kHeaderStreamIdMustBeNonZero, hdr.ToString()));
    } else {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kStreamIdMustBeOdd, hdr.ToString()));
    }
  }

  if (hdr.flags & kFlagPadded) {
    Http2Status s = StripPadding(hdr, payload);
    if (GPR_UNLIKELY(!s.IsOk())) {
      return ValueOrHttp2Status<Http2Frame>(std::move(s));
    }
  }

  if (GPR_UNLIKELY(hdr.flags & kFlagPriority)) {
    if (GPR_UNLIKELY(payload.Length() < 5)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kIncorrectFrame, hdr.ToString()));
    }
    uint8_t trash[5];
    payload.MoveFirstNBytesIntoBuffer(5, trash);
  }

  return ValueOrHttp2Status<Http2Frame>(Http2HeaderFrame{
      hdr.stream_id, ExtractFlag(hdr.flags, kFlagEndHeaders),
      ExtractFlag(hdr.flags, kFlagEndStream), std::move(payload)});
}

// This function MUST NOT return a Http2StreamError. Doing this will cause the
// HPACK state to be corrupted.
ValueOrHttp2Status<Http2Frame> ParseContinuationFrame(
    const Http2FrameHeader& hdr, SliceBuffer& payload) {
  if (GPR_UNLIKELY((hdr.stream_id % 2) == 0)) {
    if (hdr.stream_id == 0) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kContinuationStreamIdMustBeNonZero,
                       hdr.ToString()));
    } else {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kStreamIdMustBeOdd, hdr.ToString()));
    }
  }

  return ValueOrHttp2Status<Http2Frame>(Http2ContinuationFrame{
      hdr.stream_id, ExtractFlag(hdr.flags, kFlagEndHeaders),
      std::move(payload)});
}

ValueOrHttp2Status<Http2Frame> ParseRstStreamFrame(const Http2FrameHeader& hdr,
                                                   SliceBuffer& payload) {
  if (GPR_UNLIKELY(payload.Length() != 4)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kFrameSizeError,
        absl::StrCat(RFC9113::kRstStreamLength4, hdr.ToString()));
  }

  if (GPR_UNLIKELY((hdr.stream_id % 2) == 0)) {
    if ((hdr.stream_id == 0)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kRstStreamStreamIdMustBeNonZero,
                       hdr.ToString()));
    } else {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kStreamIdMustBeOdd, hdr.ToString()));
    }
  }

  uint8_t buffer[4];
  payload.CopyToBuffer(buffer);

  return ValueOrHttp2Status<Http2Frame>(
      Http2RstStreamFrame{hdr.stream_id, Read4b(buffer)});
}

ValueOrHttp2Status<Http2Frame> ParseSettingsFrame(const Http2FrameHeader& hdr,
                                                  SliceBuffer& payload) {
  if (GPR_UNLIKELY(hdr.stream_id != 0)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kProtocolError,
        absl::StrCat(RFC9113::kSettingsStreamIdMustBeZero, hdr.ToString()));
  }

  if (hdr.flags & kFlagAck) {
    if (GPR_UNLIKELY(payload.Length() != 0)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kFrameSizeError,
          absl::StrCat(RFC9113::kSettingsLength0, hdr.ToString()));
    }
    return ValueOrHttp2Status<Http2Frame>(
        Http2SettingsFrame{/*ack=*/true, /*settings=*/{}});
  }

  if (GPR_UNLIKELY(payload.Length() % 6 != 0)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kFrameSizeError,
        absl::StrCat(RFC9113::kSettingsLength6x, hdr.ToString()));
  }

  Http2SettingsFrame frame{/*ack=*/false, /*settings=*/{}};
  while (payload.Length() != 0) {
    uint8_t buffer[6];
    payload.MoveFirstNBytesIntoBuffer(6, buffer);
    uint16_t setting_id = Read2b(buffer);
    uint32_t setting_value = Read4b(buffer + 2);
    if (GPR_UNLIKELY(IsUnknownSetting(setting_id))) {
      continue;
    }
    frame.settings.push_back({
        setting_id,
        setting_value,
    });
  }
  return ValueOrHttp2Status<Http2Frame>(std::move(frame));
}

ValueOrHttp2Status<Http2Frame> ParsePingFrame(const Http2FrameHeader& hdr,
                                              SliceBuffer& payload) {
  if (GPR_UNLIKELY(payload.Length() != 8)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kFrameSizeError,
        absl::StrCat(RFC9113::kPingLength8, hdr.ToString()));
  }

  if (GPR_UNLIKELY(hdr.stream_id != 0)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kProtocolError,
        absl::StrCat(RFC9113::kPingStreamIdMustBeZero, hdr.ToString()));
  }

  // RFC9113 : Unused flags MUST be ignored on receipt and MUST be left unset
  // (0x00) when sending.
  bool ack = ((hdr.flags & kFlagAck) == kFlagAck);

  uint8_t buffer[8];
  payload.CopyToBuffer(buffer);

  return ValueOrHttp2Status<Http2Frame>(Http2PingFrame{ack, Read8b(buffer)});
}

ValueOrHttp2Status<Http2Frame> ParseGoawayFrame(const Http2FrameHeader& hdr,
                                                SliceBuffer& payload) {
  if (GPR_UNLIKELY(payload.Length() < 8)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kFrameSizeError,
        absl::StrCat(RFC9113::kGoAwayLength8, hdr.ToString()));
  }

  if (GPR_UNLIKELY(hdr.stream_id != 0)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kProtocolError,
        absl::StrCat(RFC9113::kGoAwayStreamIdMustBeZero, hdr.ToString()));
  }

  uint8_t buffer[8];
  payload.MoveFirstNBytesIntoBuffer(8, buffer);
  return ValueOrHttp2Status<Http2Frame>(Http2GoawayFrame{
      /*Last-Stream-ID (31)*/ Read31bits(buffer),
      /*Error Code (32)*/ Read4b(buffer + 4),
      /*Additional Debug Data(variable)*/ payload.JoinIntoSlice()});
}

ValueOrHttp2Status<Http2Frame> ParseWindowUpdateFrame(
    const Http2FrameHeader& hdr, SliceBuffer& payload) {
  if (GPR_UNLIKELY(payload.Length() != 4)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kFrameSizeError,
        absl::StrCat(RFC9113::kWindowUpdateLength4, hdr.ToString()));
  }
  if (GPR_UNLIKELY(hdr.stream_id > 0u && (hdr.stream_id % 2) == 0)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kProtocolError,
        absl::StrCat(RFC9113::kStreamIdMustBeOdd, hdr.ToString()));
  }
  uint8_t buffer[4];
  payload.CopyToBuffer(buffer);
  const uint32_t window_size_increment = Read31bits(buffer);
  if (GPR_UNLIKELY(window_size_increment == 0)) {
    // According to RFC9113, if window_size_increment == 0, and (stream id != 0)
    // the receiver MUST treat this as a stream error of type PROTOCOL_ERROR.
    // However we will be treating this too as a connection error
    // 1. To be consistent with CHTTP2 transport
    // 2. To be less lenient as compared to the RFC9113 for security reasons.
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kProtocolError,
        absl::StrCat(RFC9113::kWindowSizeIncrement, hdr.ToString()));
  }
  return ValueOrHttp2Status<Http2Frame>(
      Http2WindowUpdateFrame{hdr.stream_id, window_size_increment});
}

ValueOrHttp2Status<Http2Frame> ParseSecurityFrame(
    const Http2FrameHeader& /*hdr*/, SliceBuffer& payload) {
  return ValueOrHttp2Status<Http2Frame>(Http2SecurityFrame{std::move(payload)});
}

}  // namespace

void Http2FrameHeader::Serialize(uint8_t* output) const {
  Write3b(length, output);
  output[3] = type;
  output[4] = flags;
  Write4b(stream_id, output + 5);
}

Http2FrameHeader Http2FrameHeader::Parse(const uint8_t* input) {
  return Http2FrameHeader{
      /* Length(24) */ Read3b(input),
      /* Type(8) */ input[3],
      /* Flags(8) */ input[4],
      /* Reserved(1), Stream Identifier(31) */ Read31bits(input + 5)};
}

namespace {

std::string Http2FrameTypeString(FrameType frame_type) {
  switch (frame_type) {
    case FrameType::kData:
      return "DATA";
    case FrameType::kHeader:
      return "HEADER";
    case FrameType::kRstStream:
      return "RST_STREAM";
    case FrameType::kSettings:
      return "SETTINGS";
    case FrameType::kPushPromise:
      return "PUSH_PROMISE";
    case FrameType::kPing:
      return "PING";
    case FrameType::kGoaway:
      return "GOAWAY";
    case FrameType::kWindowUpdate:
      return "WINDOW_UPDATE";
    case FrameType::kContinuation:
      return "CONTINUATION";
    case FrameType::kCustomSecurity:
      return "SECURITY";
  }
  return absl::StrCat("UNKNOWN(", static_cast<uint8_t>(frame_type), ")");
}

}  // namespace

std::string Http2FrameHeader::ToString() const {
  return absl::StrCat("{", Http2FrameTypeString(static_cast<FrameType>(type)),
                      ": flags=", flags, ", stream_id=", stream_id,
                      ", length=", length, "}");
}

SerializeReturn Serialize(absl::Span<Http2Frame> frames, SliceBuffer& out) {
  size_t buffer_needed = 0;
  SerializeReturn serialize_return{/*should_reset_ping_clock=*/false};
  for (const Http2Frame& frame : frames) {
    // Bytes needed for framing
    buffer_needed += kFrameHeaderSize;
    // Bytes needed for frame payload
    buffer_needed += std::visit(SerializeExtraBytesRequired(), frame);
  }
  SerializeHeaderAndPayload serialize(buffer_needed, out, serialize_return);
  for (Http2Frame& frame : frames) {
    std::visit(serialize, frame);
  }

  return serialize_return;
}

http2::ValueOrHttp2Status<Http2Frame> ParseFramePayload(
    const Http2FrameHeader& hdr, SliceBuffer&& payload) {
  GRPC_CHECK(payload.Length() == hdr.length);

  switch (static_cast<FrameType>(hdr.type)) {
    case FrameType::kData:
      return ParseDataFrame(hdr, payload);
    case FrameType::kHeader:
      return ParseHeaderFrame(hdr, payload);
    case FrameType::kContinuation:
      return ParseContinuationFrame(hdr, payload);
    case FrameType::kRstStream:
      return ParseRstStreamFrame(hdr, payload);
    case FrameType::kSettings:
      return ParseSettingsFrame(hdr, payload);
    case FrameType::kPing:
      return ParsePingFrame(hdr, payload);
    case FrameType::kGoaway:
      return ParseGoawayFrame(hdr, payload);
    case FrameType::kWindowUpdate:
      return ParseWindowUpdateFrame(hdr, payload);
    case FrameType::kPushPromise:
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          absl::StrCat(RFC9113::kNoPushPromise, hdr.ToString()));
    case FrameType::kCustomSecurity:
      return ParseSecurityFrame(hdr, payload);
    default:
      return ValueOrHttp2Status<Http2Frame>(Http2UnknownFrame{});
  }
}

http2::Http2ErrorCode FrameErrorCodeToHttp2ErrorCode(
    const uint32_t error_code) {
  if (GPR_UNLIKELY(error_code > http2::GetMaxHttp2ErrorCode())) {
    LOG(ERROR) << "FrameErrorCodeToHttp2ErrorCode: Invalid error code "
                  "received from RST_STREAM frame: "
               << error_code;
    return http2::Http2ErrorCode::kInternalError;
  }
  return static_cast<http2::Http2ErrorCode>(error_code);
}

uint32_t Http2ErrorCodeToFrameErrorCode(
    const http2::Http2ErrorCode error_code) {
  GRPC_DCHECK_LE(static_cast<uint8_t>(error_code),
                 http2::GetMaxHttp2ErrorCode());
  return static_cast<uint32_t>(error_code);
}

size_t GetFrameMemoryUsage(const Http2Frame& frame) {
  return MemoryUsageOf(frame);
}

namespace {
class FrameWireSizeVisitor {
 public:
  size_t operator()(const Http2DataFrame& frame) const {
    return kFrameHeaderSize + frame.payload.Length();
  }
  size_t operator()(const Http2HeaderFrame& frame) const {
    return kFrameHeaderSize + frame.payload.Length();
  }
  size_t operator()(const Http2ContinuationFrame& frame) const {
    return kFrameHeaderSize + frame.payload.Length();
  }
  size_t operator()(const Http2RstStreamFrame&) const {
    return kFrameHeaderSize + 4u;
  }
  size_t operator()(const Http2SettingsFrame& frame) const {
    return kFrameHeaderSize + (6u * frame.settings.size());
  }
  size_t operator()(const Http2PingFrame&) const {
    return kFrameHeaderSize + 8u;
  }
  size_t operator()(const Http2GoawayFrame& frame) const {
    return kFrameHeaderSize + 8u + frame.debug_data.length();
  }
  size_t operator()(const Http2WindowUpdateFrame&) const {
    return kFrameHeaderSize + 4u;
  }
  size_t operator()(const Http2SecurityFrame& frame) const {
    return kFrameHeaderSize + frame.payload.Length();
  }
  size_t operator()(const Http2UnknownFrame&) const { return 0u; }
  size_t operator()(const Http2EmptyFrame&) const { return 0u; }
};
}  // namespace

size_t GetFrameWireSize(const Http2Frame& frame) {
  return std::visit(FrameWireSizeVisitor{}, frame);
}

///////////////////////////////////////////////////////////////////////////////
// GRPC Header
namespace {
ValueOrHttp2Status<uint32_t> ParseGrpcMessageFlags(const uint8_t flags) {
  switch (flags) {
    case kGrpcMessageHeaderNoFlags:
      return 0u;
    case kGrpcMessageHeaderWriteInternalCompress:
      return GRPC_WRITE_INTERNAL_COMPRESS;
    default:
      LOG(ERROR) << "Invalid gRPC header flags: "
                 << static_cast<uint32_t>(flags);
      return Http2Status::Http2StreamError(
          Http2ErrorCode::kInternalError,
          absl::StrCat("Invalid gRPC header flags: ", flags));
  }
}

uint8_t SerializeGrpcMessageFlags(const uint32_t flags) {
  return (flags & GRPC_WRITE_INTERNAL_COMPRESS)
             ? kGrpcMessageHeaderWriteInternalCompress
             : kGrpcMessageHeaderNoFlags;
}
}  // namespace

ValueOrHttp2Status<GrpcMessageHeader> ExtractGrpcHeader(SliceBuffer& payload) {
  GRPC_CHECK_GE(payload.Length(), kGrpcHeaderSizeInBytes);
  uint8_t buffer[kGrpcHeaderSizeInBytes];
  payload.CopyFirstNBytesIntoBuffer(kGrpcHeaderSizeInBytes, buffer);
  GrpcMessageHeader header;
  ValueOrHttp2Status<uint32_t> message_flags = ParseGrpcMessageFlags(buffer[0]);
  if (!message_flags.IsOk()) {
    return message_flags.TakeStatus(std::move(message_flags));
  }

  header.flags = message_flags.value();
  header.length = Read4b(buffer + 1);
  return header;
}

void AppendGrpcHeaderToSliceBuffer(SliceBuffer& payload, const uint32_t flags,
                                   const uint32_t length) {
  uint8_t* frame_hdr = payload.AddTiny(kGrpcHeaderSizeInBytes);
  frame_hdr[0] = SerializeGrpcMessageFlags(flags);
  Write4b(length, frame_hdr + 1);
}

Http2Status ValidateFrameHeader(const uint32_t max_frame_size_setting,
                                const bool incoming_header_in_progress,
                                const uint32_t incoming_header_stream_id,
                                const Http2FrameHeader& current_frame_header,
                                const uint32_t last_stream_id,
                                const bool is_client,
                                const bool is_first_settings_processed,
                                Http2FrameCountTracker& tracker,
                                const uint32_t max_security_frame_size) {
  const bool is_data_frame =
      current_frame_header.type == static_cast<uint8_t>(FrameType::kData);
  const bool is_continuation_frame =
      current_frame_header.type ==
      static_cast<uint8_t>(FrameType::kContinuation);

  if (GPR_UNLIKELY(!is_first_settings_processed)) {
    // This check works only because we pause the read loop after reading the
    // first SETTINGS frame.
    const bool is_settings_frame =
        (current_frame_header.type ==
             static_cast<uint8_t>(FrameType::kSettings) &&
         !ExtractFlag(current_frame_header.flags, kFlagAck));
    if (GPR_UNLIKELY(!is_settings_frame)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          std::string(is_client ? RFC9113::kFirstSettingsFrameClient
                                : RFC9113::kFirstSettingsFrameServer));
    }
  }

  if (GPR_UNLIKELY(current_frame_header.length > max_frame_size_setting)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kFrameSizeError,
        absl::StrCat(RFC9113::kFrameSizeLargerThanMaxFrameSizeSetting,
                     ", Current Size = ", current_frame_header.length,
                     ", Max Size = ", max_frame_size_setting));
  }

  if (GPR_UNLIKELY(current_frame_header.type ==
                       static_cast<uint8_t>(FrameType::kCustomSecurity) &&
                   current_frame_header.length > max_security_frame_size)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kFrameSizeError,
        absl::StrCat(GrpcErrors::kSecurityFrameTooLarge,
                     max_security_frame_size,
                     ", Received size : ", current_frame_header.length));
  }

  // RFC 9113 (Section 6.10) requires that if a HEADERS frame does not have
  // END_HEADERS set, it must be followed by a contiguous sequence of
  // CONTINUATION frames for the same stream, ending with END_HEADERS. No other
  // frame types or frames for other streams may be interleaved during this
  // sequence.
  const bool did_frame_violate_header_block_sequence =
      (incoming_header_in_progress &&
       (!is_continuation_frame ||
        current_frame_header.stream_id != incoming_header_stream_id));
  const bool did_receive_unexpected_continuation_frame =
      (!incoming_header_in_progress && is_continuation_frame);
  if (GPR_UNLIKELY(did_frame_violate_header_block_sequence ||
                   did_receive_unexpected_continuation_frame)) {
    return Http2Status::Http2ConnectionError(
        Http2ErrorCode::kProtocolError,
        std::string(RFC9113::kAssemblerContiguousSequenceError));
  }
  // If a frame is received with a stream id larger than the last stream id sent
  // by the transport, it is a protocol error. This condition holds for clients
  // as in gRPC only clients can initiate a stream. last_stream_id is the stream
  // id of the last stream created by the transport. If no streams were created
  // by the transport, last_stream_id is 0.
  if (GPR_UNLIKELY(current_frame_header.stream_id > last_stream_id)) {
    const bool is_metadata_frame =
        current_frame_header.type == static_cast<uint8_t>(FrameType::kHeader) ||
        is_continuation_frame;
    if (GPR_UNLIKELY(is_client)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          std::string(RFC9113::kUnknownStreamId));
    } else if (GPR_UNLIKELY(!is_metadata_frame)) {
      // For servers, if the stream id is not known, it means the Headers have
      // not been received for this stream yet. This means that the stream is
      // still in idle state. A stream in idle state cannot receive any frames
      // other than HEADERS or PRIORITY.
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kProtocolError,
          std::string(RFC9113::kIdleStreamError));
    }
  }

  if (GPR_UNLIKELY(is_continuation_frame && current_frame_header.length == 0u &&
                   (current_frame_header.flags & kFlagEndHeaders) == 0u)) {
    tracker.noop_continuation_frames++;
    if (GPR_UNLIKELY(tracker.noop_continuation_frames >=
                     kMaxNoopContinuationFrames)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kEnhanceYourCalm,
          std::string(GrpcErrors::kTooManyZeroLengthContinuationFrames));
    }
  }

  if (GPR_UNLIKELY(is_data_frame && current_frame_header.length == 0u &&
                   (current_frame_header.flags & kFlagEndStream) == 0u)) {
    tracker.noop_data_frames++;
    if (GPR_UNLIKELY(tracker.noop_data_frames >= kMaxNoopDataFrames)) {
      return Http2Status::Http2ConnectionError(
          Http2ErrorCode::kEnhanceYourCalm,
          std::string(GrpcErrors::kTooManyZeroLengthDataFrames));
    }
  }

  return Http2Status::Ok();
}
}  // namespace grpc_core

/*
A note on Security Frames

Security Frame is a custom frame defined by gRPC.

SECURITY Frame

   The SECURITY frame (type=200) is used to transmit out-of-band security and
   transport-level privacy information between peers.

   Both peers MUST agree to allow SECURITY frames.

    +------------------------+
    |     Payload Length     |
    |          (24)          |
    +--------+--------+------+
    |  Type  | Flags  |
    |  (200) |  (8)   |
    +-+------+--------+---------------+
    |R|       Stream Identifier       |
    | |             (31)              |
    +=+===============================+
    |      Security Payload (*)     ...
    +---------------------------------+

   The SECURITY frame payload contains opaque data intended for the registered
   transport framing endpoint extension.

   The SECURITY frame does not define flags.

Payload Size Limits and Chunking

   The current implementation of the SECURITY frame has a HARD limit of 16,384
   bytes (16 KB) for its payload.

   This strict 16 KB limit is enforced because 16,384 bytes is the minimum
   valid value for SETTINGS_MAX_FRAME_SIZE (the smallest maximum frame size an
   HTTP/2 peer is allowed to advertise). Currently, the SECURITY frame does not
   support chunking. Therefore, if a peer attempts to send a SECURITY payload
   larger than the receiver's advertised SETTINGS_MAX_FRAME_SIZE, the endpoint
   MUST treat this as a CONNECTION ERROR of type FRAME_SIZE_ERROR. By enforcing
a hard 16 KB upper bound, we guarantee that the frame will safely fit within any
compliant peer's single-frame receive buffer without requiring payload chunking.

Frame Count Limits

   The current implementation enforces a limit of 64 incoming SECURITY frames
   per read cycle (kCurrentCycleMaxSecurityFrames) because SECURITY frames are
   intended for infrequent transport-level security updates (e.g., periodic key
   rotation). If a peer exceeds this limit, the endpoint MUST treat this as a
   CONNECTION ERROR of type ENHANCE_YOUR_CALM.

*/

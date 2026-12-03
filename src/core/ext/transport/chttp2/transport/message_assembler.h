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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_MESSAGE_ASSEMBLER_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_MESSAGE_ASSEMBLER_H

#include <grpc/support/port_platform.h>

#include <cstdint>
#include <optional>
#include <utility>

#include "src/core/call/message.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/ref_counted_ptr.h"
#include "absl/log/log.h"

namespace grpc_core {
namespace http2 {

#define GRPC_MESSAGE_ASSEMBLER_DEBUG VLOG(2)

// TODO(akshitpatel): [PH2][P4] : Write micro benchmarks for
// assembler and disassembler code

constexpr uint32_t kOneGb = (1024u * 1024u * 1024u);

// For the mapping of gRPC Messages to Http2DataFrame, we can have
// 1. One gRPC Message in one Http2DataFrame
// 2. Many gRPC Messages in one Http2DataFrame
// 3. One gRPC Message spread across multiple consecutive Http2DataFrames
// 4. An Http2DataFrame could also hold multiple gRPC Messages with the first
//    and last gRPC Messages being partial messages.
// This class helps to assemble gRPC Messages from a series of Http2DataFrame
// payloads by processing the payloads one at a time.
class GrpcMessageAssembler {
 public:
  // Input : The input must contain the payload from the Http2DataFrame.
  // This function will move the payload into an internal buffer.
  Http2Status AppendNewDataFrame(SliceBuffer& payload,
                                 const bool is_end_stream) {
    GRPC_DCHECK(!is_end_stream_)
        << "Calling this function when a previous frame was marked as the last "
           "frame does not make sense.";
    is_end_stream_ = is_end_stream;
    if constexpr (sizeof(size_t) == 4) {
      if (GPR_UNLIKELY(message_buffer_.Length() >=
                       UINT32_MAX - payload.Length())) {
        return Http2Status::Http2StreamError(
            Http2ErrorCode::kInternalError,
            "Stream Error: SliceBuffer overflow for 32 bit platforms.");
      }
    }
    payload.MoveFirstNBytesIntoSliceBuffer(payload.Length(), message_buffer_);
    GRPC_DCHECK_EQ(payload.Length(), 0u);
    return Http2Status::Ok();
  }

  // Sets the maximum inbound message length enforced by ExtractMessage().
  // A nullopt value disables enforcement. The transport sets this from the
  // channel's max_recv_message_length argument when a stream is created.
  void SetMaxRecvMessageLength(
      const std::optional<uint32_t> max_recv_message_length) {
    max_recv_message_length_ = max_recv_message_length;
  }

  // Returns a valid MessageHandle if it has a complete message.
  // Returns a nullptr if it does not have a complete message.
  // Returns an error if an incomplete message is received and the stream ends.
  ValueOrHttp2Status<MessageHandle> ExtractMessage() {
    const size_t current_len = message_buffer_.Length();
    if (current_len < kGrpcHeaderSizeInBytes) {
      return ReturnNullOrError();
    }
    ValueOrHttp2Status<GrpcMessageHeader> header =
        ExtractGrpcHeader(message_buffer_);
    if (!header.IsOk()) {
      return header.TakeStatus(std::move(header));
    }
    const uint32_t header_length = header.value().length;

    if constexpr (sizeof(size_t) == 4) {
      if (GPR_UNLIKELY(header_length > kOneGb)) {
        return Http2Status::Http2StreamError(
            Http2ErrorCode::kInternalError,
            "Stream Error: SliceBuffer overflow for 32 bit platforms.");
      }
    }
    // Enforce the channel's max_recv_message_length on the 5-byte header,
    // before any payload is buffered: without this, a peer can stream an
    // arbitrarily large incomplete message and have every byte buffered
    // (up to 4 GiB per stream). At most one 16 KiB frame of payload can
    // arrive before the length is known.
    if (max_recv_message_length_.has_value() &&
        GPR_UNLIKELY(header_length > *max_recv_message_length_)) {
      return Http2Status::Http2StreamError(
          Http2ErrorCode::kInternalError,
          "Stream Error: message length exceeds max_recv_message_length.");
    }
    if (GPR_LIKELY(current_len - kGrpcHeaderSizeInBytes >= header_length)) {
      SliceBuffer discard;
      message_buffer_.MoveFirstNBytesIntoSliceBuffer(kGrpcHeaderSizeInBytes,
                                                     discard);
      discard.Clear();
      // If gRPC header has length 0, we return an empty message.
      // Bounds: Max len of a valid gRPC message is 4 GB in gRPC C++. 2GB for
      // other stacks. Since 4 bytes can hold length of 4GB, we dont check
      // bounds.
      MessageHandle grpc_message = Arena::MakePooled<Message>();
      message_buffer_.MoveFirstNBytesIntoSliceBuffer(
          header_length, *(grpc_message->payload()));
      grpc_message->mutable_flags() = header.value().flags;
      return std::move(grpc_message);
    }
    return ReturnNullOrError();
  }

 private:
  ValueOrHttp2Status<MessageHandle> ReturnNullOrError() {
    if (GPR_UNLIKELY(is_end_stream_ && message_buffer_.Length() > 0)) {
      return Http2Status::Http2StreamError(Http2ErrorCode::kInternalError,
                                           "Incomplete gRPC frame received");
    }
    GRPC_MESSAGE_ASSEMBLER_DEBUG
        << "Incomplete gRPC message received. Return nullptr";
    return ValueOrHttp2Status<MessageHandle>(nullptr);
  }

  bool is_end_stream_ = false;
  // Maximum inbound message length enforced by ExtractMessage(). nullopt
  // (the default) disables enforcement.
  std::optional<uint32_t> max_recv_message_length_;
  SliceBuffer message_buffer_;
};

// This class is meant to convert gRPC Messages into Http2DataFrame ensuring
// that the payload size of the data frame is configurable.
// This class is not responsible for queueing or backpressure.
class GrpcMessageDisassembler {
 public:
  // One GrpcMessageDisassembler instance MUST be associated with one stream
  // for its lifetime.
  GrpcMessageDisassembler() = default;

  // GrpcMessageDisassembler object will take ownership of the message.
  void PrepareSingleMessageForSending(MessageHandle message) {
    GRPC_DCHECK_EQ(GetBufferedLength(), 0u);
    PrepareMessageForSending(std::move(message));
  }

  // GrpcMessageDisassembler object will take ownership of the message.
  void PrepareBatchedMessageForSending(MessageHandle message) {
    // The size of the message is controlled by the application (and by using
    // GRPC_ARG_MAX_SEND_MESSAGE_LENGTH). PH2 ensures that if the the message
    // size is larger than the default stream queue size kStreamQueueSize, at
    // max one message will be buffered in the disassembler.
    PrepareMessageForSending(std::move(message));
  }

  size_t GetBufferedLength() const { return message_.Length(); }

  // Gets the next Http2DataFrame with a payload of size max_length or lesser.
  Http2DataFrame GenerateNextFrame(const uint32_t stream_id,
                                   const uint32_t max_length,
                                   const bool is_end_stream = false) {
    GRPC_DCHECK_GT(max_length, 0u);
    GRPC_DCHECK_GT(GetBufferedLength(), 0u);
    SliceBuffer temp;
    const uint32_t current_length =
        message_.Length() >= max_length ? max_length : message_.Length();
    message_.MoveFirstNBytesIntoSliceBuffer(current_length, temp);
    return Http2DataFrame{stream_id, is_end_stream, std::move(temp)};
  }

  Http2DataFrame GenerateEmptyEndFrame(const uint32_t stream_id) {
    // RFC9113 : Frames with zero length with the END_STREAM flag set (that is,
    // an empty DATA frame) MAY be sent if there is no available space in either
    // flow-control window.
    SliceBuffer temp;
    return Http2DataFrame{stream_id, /*end_stream=*/true, std::move(temp)};
  }

 private:
  void PrepareMessageForSending(MessageHandle message) {
    AppendGrpcHeaderToSliceBuffer(message_, message->flags(),
                                  message->payload()->Length());
    message_.Append(*(message->payload()));
  }

  SliceBuffer message_;
};

}  // namespace http2
}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_MESSAGE_ASSEMBLER_H

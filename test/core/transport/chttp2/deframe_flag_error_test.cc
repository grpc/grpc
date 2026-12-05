// Copyright 2026 gRPC authors.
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

// Regression test for L712-C1: a gRPC message-flag byte other than 0x00
// (uncompressed) or 0x01 (compressed) is a deframe error, but the client
// chttp2 transport used to swallow it: the stream was completed normally
// with the trailers' status, so a streaming call returned success with a
// truncated prefix of the messages (and a unary call returned a silent null
// response). The test drives a client chttp2 transport over an endpoint pair
// with a scripted fake server that sends a bad-flag message, and asserts the
// call fails instead of returning OK with a truncated stream.

#include <grpc/byte_buffer.h>
#include <grpc/grpc.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/impl/propagation_bits.h>
#include <grpc/slice.h>
#include <grpc/status.h>
#include <grpc/support/time.h>

#include <string.h>
#include <sys/socket.h>

#include <string>

#include "src/core/ext/transport/chttp2/transport/chttp2_transport.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/endpoint.h"
#include "src/core/lib/iomgr/endpoint_pair.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/iomgr/port.h"
#include "src/core/lib/surface/channel.h"
#include "src/core/lib/surface/channel_create.h"
#include "src/core/lib/surface/channel_stack_type.h"
#include "src/core/lib/surface/completion_queue.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

// This test drives the server side of the connection with raw socket I/O on
// the endpoint pair's server fd, so it only runs where POSIX sockets exist.
#ifdef GRPC_POSIX_SOCKET_TCP

namespace grpc_core {
namespace {

void* Tag(intptr_t t) { return reinterpret_cast<void*>(t); }

// --- Scripted HTTP/2 frames (mirrors the fake server from the L712 live
// legs, which verified these exact bytes against the released client). ---

// Serializes one HTTP/2 frame.
std::string Http2Frame(uint8_t type, uint8_t flags, uint32_t stream_id,
                       const std::string& payload) {
  std::string frame;
  frame.push_back(static_cast<char>((payload.size() >> 16) & 0xff));
  frame.push_back(static_cast<char>((payload.size() >> 8) & 0xff));
  frame.push_back(static_cast<char>(payload.size() & 0xff));
  frame.push_back(static_cast<char>(type));
  frame.push_back(static_cast<char>(flags));
  frame.push_back(static_cast<char>((stream_id >> 24) & 0xff));
  frame.push_back(static_cast<char>((stream_id >> 16) & 0xff));
  frame.push_back(static_cast<char>((stream_id >> 8) & 0xff));
  frame.push_back(static_cast<char>(stream_id & 0xff));
  frame.append(payload);
  return frame;
}

// Serializes one gRPC message (5-byte header + payload) with the given flag
// byte. Valid flags are 0x00 (uncompressed) and 0x01 (compressed); anything
// else is a deframe error.
std::string GrpcMessage(uint8_t flag, const std::string& data) {
  std::string msg;
  msg.push_back(static_cast<char>(flag));
  msg.push_back(static_cast<char>((data.size() >> 24) & 0xff));
  msg.push_back(static_cast<char>((data.size() >> 16) & 0xff));
  msg.push_back(static_cast<char>((data.size() >> 8) & 0xff));
  msg.push_back(static_cast<char>(data.size() & 0xff));
  msg.append(data);
  return msg;
}

// Response HEADERS block: `:status: 200` (HPACK indexed field 8) plus
// `content-type: application/grpc` (literal header field without indexing,
// new name).
std::string ResponseHeadersBlock() {
  std::string block;
  block.push_back(static_cast<char>(0x88));  // :status: 200
  block.push_back(static_cast<char>(0x00));  // literal, no indexing, new name
  block.push_back(static_cast<char>(0x0c));  // name length 12
  block.append("content-type");
  block.push_back(static_cast<char>(0x10));  // value length 16
  block.append("application/grpc");
  return block;
}

// Trailers HEADERS block: `grpc-status: 0` (literal header field without
// indexing, new name).
std::string TrailersBlock() {
  std::string block;
  block.push_back(static_cast<char>(0x00));  // literal, no indexing, new name
  block.push_back(static_cast<char>(0x0b));  // name length 11
  block.append("grpc-status");
  block.push_back(static_cast<char>(0x01));  // value length 1
  block.push_back(static_cast<char>('0'));
  return block;
}

std::string ReadMessagePayload(grpc_byte_buffer* bb) {
  grpc_byte_buffer_reader reader;
  GRPC_CHECK_EQ(grpc_byte_buffer_reader_init(&reader, bb), 1);
  grpc_slice slice = grpc_byte_buffer_reader_readall(&reader);
  std::string payload(
      reinterpret_cast<const char*>(GRPC_SLICE_START_PTR(slice)),
      GRPC_SLICE_LENGTH(slice));
  grpc_slice_unref(slice);
  grpc_byte_buffer_reader_destroy(&reader);
  return payload;
}

class DeframeFlagErrorTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ExecCtx exec_ctx;
    cq_ = grpc_completion_queue_create_for_next(nullptr);
    ep_ = grpc_iomgr_create_endpoint_pair("deframe-flag-error-test", nullptr);
    grpc_endpoint_add_to_pollset(ep_.client, grpc_cq_pollset(cq_));
    grpc_arg authority_arg = grpc_channel_arg_string_create(
        const_cast<char*>(GRPC_ARG_DEFAULT_AUTHORITY),
        const_cast<char*>("test-authority"));
    grpc_channel_args* c_args =
        grpc_channel_args_copy_and_add(nullptr, &authority_arg, 1);
    auto* transport = grpc_create_chttp2_transport(
        ChannelArgs(), OrphanablePtr<grpc_endpoint>(ep_.client),
        /*is_client=*/true);
    auto channel_status =
        ChannelCreate("deframe-flag-error-test", ChannelArgs::FromC(c_args),
                      GRPC_CLIENT_DIRECT_CHANNEL, transport);
    GRPC_CHECK(channel_status.ok());
    channel_ = channel_status->release()->c_ptr();
    grpc_channel_args_destroy(c_args);
    grpc_chttp2_transport_start_reading(transport, nullptr, nullptr, nullptr,
                                        nullptr);
    server_fd_ = ep_.server->vtable->get_fd(ep_.server);
    GRPC_CHECK_GE(server_fd_, 0);
  }

  void TearDown() override {
    if (call_ != nullptr) {
      grpc_call_unref(call_);
      call_ = nullptr;
    }
    if (channel_ != nullptr) {
      grpc_channel_destroy(channel_);
      channel_ = nullptr;
    }
    grpc_endpoint_destroy(ep_.server);
    grpc_completion_queue_shutdown(cq_);
    grpc_event ev;
    do {
      ev = grpc_completion_queue_next(
          cq_, grpc_timeout_milliseconds_to_deadline(100), nullptr);
    } while (ev.type != GRPC_QUEUE_SHUTDOWN);
    grpc_completion_queue_destroy(cq_);
  }

  // Drain any bytes the client has written into client_bytes_.
  void DrainClientBytes() {
    char buf[8192];
    while (true) {
      ssize_t n = recv(server_fd_, buf, sizeof(buf), MSG_DONTWAIT);
      if (n > 0) {
        client_bytes_.append(buf, static_cast<size_t>(n));
      } else {
        break;
      }
    }
  }

  // True once a complete HEADERS frame for stream 1 has been seen in
  // client_bytes_ (skipping the 24-byte connection preface).
  bool HasClientHeaders() {
    if (client_bytes_.size() < 24 + 9) return false;
    size_t pos = 24;
    while (pos + 9 <= client_bytes_.size()) {
      uint32_t length = (static_cast<uint8_t>(client_bytes_[pos]) << 16) |
                        (static_cast<uint8_t>(client_bytes_[pos + 1]) << 8) |
                        static_cast<uint8_t>(client_bytes_[pos + 2]);
      uint8_t type = static_cast<uint8_t>(client_bytes_[pos + 3]);
      uint32_t stream_id =
          (static_cast<uint8_t>(client_bytes_[pos + 5]) << 24) |
          (static_cast<uint8_t>(client_bytes_[pos + 6]) << 16) |
          (static_cast<uint8_t>(client_bytes_[pos + 7]) << 8) |
          static_cast<uint8_t>(client_bytes_[pos + 8]);
      if (pos + 9 + length > client_bytes_.size()) return false;  // partial
      if (type == 0x01 && stream_id == 1) return true;
      pos += 9 + length;
    }
    return false;
  }

  // True once the client has sent RST_STREAM for stream 1 (i.e. the
  // transport cancelled the stream after the deframe error).
  bool HasRstStream() {
    static const std::string kRstStreamHeader("\x00\x00\x04\x03\x00\x00\x00"
                                              "\x00\x01",
                                              9);
    return client_bytes_.find(kRstStreamHeader) != std::string::npos;
  }

  // Builds the scripted response for this test case: server SETTINGS, an ACK
  // for the client's SETTINGS, response HEADERS, then the message frames and
  // trailers with grpc-status 0.
  void BuildResponse() {
    const std::string good1 = GrpcMessage(0x00, std::string(50, 'A'));
    const std::string badflag = GrpcMessage(0x02, std::string(50, 'B'));
    const std::string good3 = GrpcMessage(0x00, std::string(50, 'C'));
    response_.append(Http2Frame(0x04, 0x00, 0, ""));       // server SETTINGS
    response_.append(Http2Frame(0x04, 0x01, 0, ""));       // SETTINGS ACK
    response_.append(
        Http2Frame(0x01, 0x04, 1, ResponseHeadersBlock()));  // HEADERS
    if (!bad_flag_first_) {
      response_.append(Http2Frame(0x00, 0x00, 1, good1));  // DATA msg1
    }
    response_.append(Http2Frame(0x00, 0x00, 1, badflag));  // DATA bad flag
    response_.append(Http2Frame(0x00, 0x00, 1, good3));    // DATA msg3
    response_.append(
        Http2Frame(0x01, 0x05, 1, TrailersBlock()));  // trailers, status 0
  }

  // Sends the scripted response (or the remainder of it) once the client's
  // HEADERS have been seen. Safe to call on every pump step.
  void MaybeSendResponse() {
    if (response_sent_ || !HasClientHeaders()) return;
    if (response_.empty()) BuildResponse();
    while (response_offset_ < response_.size()) {
      ssize_t n = send(server_fd_, response_.data() + response_offset_,
                       response_.size() - response_offset_, MSG_NOSIGNAL);
      if (n > 0) {
        response_offset_ += static_cast<size_t>(n);
      } else {
        break;  // EAGAIN: retry on the next pump.
      }
    }
    if (response_offset_ == response_.size()) response_sent_ = true;
  }

  // One pump step: move bytes in both directions and poll the CQ briefly so
  // transport I/O progresses. Returns any completion-queue event observed.
  grpc_event PumpOnce() {
    DrainClientBytes();
    MaybeSendResponse();
    grpc_event ev = grpc_completion_queue_next(
        cq_, grpc_timeout_milliseconds_to_deadline(10), nullptr);
    DrainClientBytes();
    MaybeSendResponse();
    return ev;
  }

  // Pump until the batch with the given tag completes; returns its success
  // flag, or false on timeout (which also records a test failure).
  bool WaitForBatch(intptr_t tag) {
    const absl::Time deadline = absl::Now() + absl::Seconds(60);
    while (true) {
      grpc_event ev = PumpOnce();
      if (ev.type == GRPC_OP_COMPLETE) {
        if (ev.tag != Tag(tag)) {
          ADD_FAILURE() << "unexpected batch completed (tag " << ev.tag
                        << ", expected " << tag << ")";
          return false;
        }
        return ev.success != 0;
      }
      if (ev.type == GRPC_QUEUE_SHUTDOWN) {
        ADD_FAILURE() << "completion queue shut down waiting for batch "
                      << tag;
        return false;
      }
      if (absl::Now() > deadline) {
        ADD_FAILURE() << "timed out waiting for batch " << tag;
        return false;
      }
    }
  }

  // Pump until the client sends RST_STREAM for stream 1 (bounded wait).
  void WaitForRstStream() {
    const absl::Time deadline = absl::Now() + absl::Seconds(30);
    while (!HasRstStream()) {
      if (absl::Now() > deadline) {
        ADD_FAILURE() << "timed out waiting for RST_STREAM on stream 1";
        return;
      }
      PumpOnce();
    }
  }

  // Starts a unary-shaped call against the scripted fake server and asserts
  // it fails instead of returning OK with a truncated stream.
  // `bad_flag_first` selects the scripted response: bad flag on the first
  // message (true) or on the second message, after one good message (false).
  void RunBadFlagCall(bool bad_flag_first) {
    bad_flag_first_ = bad_flag_first;
    ExecCtx exec_ctx;
    grpc_metadata_array initial_metadata_recv;
    grpc_metadata_array trailing_metadata_recv;
    grpc_metadata_array_init(&initial_metadata_recv);
    grpc_metadata_array_init(&trailing_metadata_recv);
    grpc_slice request_payload_slice =
        grpc_slice_from_copied_string("hello");
    grpc_byte_buffer* request_payload =
        grpc_raw_byte_buffer_create(&request_payload_slice, 1);
    grpc_slice_unref(request_payload_slice);
    grpc_byte_buffer* msg = nullptr;
    grpc_status_code status = GRPC_STATUS__DO_NOT_USE;
    grpc_slice details;

    gpr_timespec deadline = grpc_timeout_seconds_to_deadline(30);
    call_ = grpc_channel_create_call(channel_, nullptr,
                                     GRPC_PROPAGATE_DEFAULTS, cq_,
                                     grpc_slice_from_static_string("/foo"),
                                     nullptr, deadline, nullptr);
    ASSERT_NE(call_, nullptr);

    // Batch 1: send the request and start receiving initial metadata.
    grpc_op ops[4];
    memset(ops, 0, sizeof(ops));
    grpc_op* op = ops;
    op->op = GRPC_OP_SEND_INITIAL_METADATA;
    op->data.send_initial_metadata.count = 0;
    op->flags = 0;
    op->reserved = nullptr;
    op++;
    op->op = GRPC_OP_SEND_MESSAGE;
    op->data.send_message.send_message = request_payload;
    op->flags = 0;
    op->reserved = nullptr;
    op++;
    op->op = GRPC_OP_SEND_CLOSE_FROM_CLIENT;
    op->flags = 0;
    op->reserved = nullptr;
    op++;
    op->op = GRPC_OP_RECV_INITIAL_METADATA;
    op->data.recv_initial_metadata.recv_initial_metadata =
        &initial_metadata_recv;
    op->flags = 0;
    op->reserved = nullptr;
    op++;
    ASSERT_EQ(grpc_call_start_batch(call_, ops, static_cast<size_t>(op - ops),
                                    Tag(1), nullptr),
              GRPC_CALL_OK);
    ASSERT_TRUE(WaitForBatch(1));

    // Batch 2: receive the first message. With a bad flag on the first
    // message this must already fail with no message delivered.
    memset(ops, 0, sizeof(ops));
    op = ops;
    op->op = GRPC_OP_RECV_MESSAGE;
    op->data.recv_message.recv_message = &msg;
    op->flags = 0;
    op->reserved = nullptr;
    op++;
    ASSERT_EQ(grpc_call_start_batch(call_, ops, static_cast<size_t>(op - ops),
                                    Tag(2), nullptr),
              GRPC_CALL_OK);
    bool ok = WaitForBatch(2);
    if (bad_flag_first_) {
      // The deframe error must fail the receive: no message is delivered.
      EXPECT_FALSE(ok);
      EXPECT_EQ(msg, nullptr);
    } else {
      // The first message arrives intact.
      EXPECT_TRUE(ok);
      ASSERT_NE(msg, nullptr);
      EXPECT_EQ(ReadMessagePayload(msg), std::string(50, 'A'));
      grpc_byte_buffer_destroy(msg);
      msg = nullptr;

      // Batch 3: receive the second message. The bad-flag frame must fail
      // this receive instead of delivering the phantom empty message the
      // old code produced (or silently ending the stream).
      memset(ops, 0, sizeof(ops));
      op = ops;
      op->op = GRPC_OP_RECV_MESSAGE;
      op->data.recv_message.recv_message = &msg;
      op->flags = 0;
      op->reserved = nullptr;
      op++;
      ASSERT_EQ(grpc_call_start_batch(call_, ops,
                                      static_cast<size_t>(op - ops), Tag(3),
                                      nullptr),
                GRPC_CALL_OK);
      ok = WaitForBatch(3);
      EXPECT_FALSE(ok);
      EXPECT_EQ(msg, nullptr);
    }
    if (msg != nullptr) grpc_byte_buffer_destroy(msg);

    // Batch 4: the call must fail. Before the fix it returned OK here (the
    // trailers' grpc-status 0) with the stream silently truncated.
    memset(ops, 0, sizeof(ops));
    op = ops;
    op->op = GRPC_OP_RECV_STATUS_ON_CLIENT;
    op->data.recv_status_on_client.trailing_metadata = &trailing_metadata_recv;
    op->data.recv_status_on_client.status = &status;
    op->data.recv_status_on_client.status_details = &details;
    op->flags = 0;
    op->reserved = nullptr;
    op++;
    ASSERT_EQ(grpc_call_start_batch(call_, ops, static_cast<size_t>(op - ops),
                                    Tag(4), nullptr),
              GRPC_CALL_OK);
    bool status_batch_ok = WaitForBatch(4);
    EXPECT_TRUE(status_batch_ok);
    if (status_batch_ok) {
      EXPECT_NE(status, GRPC_STATUS_OK);
      grpc_slice_unref(details);
    }

    // The transport must have cancelled the stream (RST_STREAM on stream 1)
    // rather than letting it run to a clean end.
    WaitForRstStream();

    grpc_metadata_array_destroy(&initial_metadata_recv);
    grpc_metadata_array_destroy(&trailing_metadata_recv);
    grpc_byte_buffer_destroy(request_payload);
  }

  grpc_completion_queue* cq_ = nullptr;
  grpc_endpoint_pair ep_;
  grpc_channel* channel_ = nullptr;
  grpc_call* call_ = nullptr;
  int server_fd_ = -1;
  std::string client_bytes_;
  std::string response_;
  size_t response_offset_ = 0;
  bool response_sent_ = false;
  bool bad_flag_first_ = false;
};

// Bad flag on the second message: the call returns the first message, then
// must fail instead of returning OK with the stream truncated (and, usually,
// a phantom empty message) while the good third message is never delivered.
TEST_F(DeframeFlagErrorTest, BadFlagOnSecondMessageFailsCall) {
  RunBadFlagCall(/*bad_flag_first=*/false);
}

// Bad flag on the first message: the call must fail with zero messages
// instead of returning an OK stream that is silently empty.
TEST_F(DeframeFlagErrorTest, BadFlagOnFirstMessageFailsCall) {
  RunBadFlagCall(/*bad_flag_first=*/true);
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int result = RUN_ALL_TESTS();
  grpc_shutdown();
  return result;
}

#else  // GRPC_POSIX_SOCKET_TCP

int main(int argc, char** argv) { return 1; }

#endif  // GRPC_POSIX_SOCKET_TCP

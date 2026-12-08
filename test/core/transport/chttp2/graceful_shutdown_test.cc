//
//
// Copyright 2022 gRPC authors.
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

#include <grpc/grpc.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/slice.h>
#include <grpc/slice_buffer.h>
#include <grpc/status.h>
#include <grpc/support/alloc.h>
#include <grpc/support/port_platform.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>

#include "src/core/channelz/channelz.h"
#include "src/core/ext/transport/chttp2/transport/chttp2_transport.h"
#include "src/core/ext/transport/chttp2/transport/frame_goaway.h"
#include "src/core/ext/transport/chttp2/transport/frame_ping.h"
#include "src/core/ext/transport/chttp2/transport/internal_channel_arg_names.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/endpoint.h"
#include "src/core/lib/iomgr/endpoint_pair.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_internal.h"
#include "src/core/lib/slice/slice_string_helpers.h"
#include "src/core/lib/surface/completion_queue.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/server/server.h"
#include "src/core/util/crash.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/notification.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/sync.h"
#include "src/core/util/useful.h"
#include "test/core/end2end/cq_verifier.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace {

void* Tag(intptr_t t) { return reinterpret_cast<void*>(t); }

class GracefulShutdownTest : public ::testing::Test {
 protected:
  GracefulShutdownTest() { SetupAndStart(); }

  ~GracefulShutdownTest() override { ShutdownAndDestroy(); }

  // Sets up the client and server
  void SetupAndStart() {
    ExecCtx exec_ctx;
    cq_ = grpc_completion_queue_create_for_next(nullptr);
    cqv_ = std::make_unique<CqVerifier>(cq_);
    grpc_arg server_args[] = {
        grpc_channel_arg_integer_create(
            const_cast<char*>(GRPC_ARG_HTTP2_BDP_PROBE), 0),
        grpc_channel_arg_integer_create(
            const_cast<char*>(GRPC_ARG_KEEPALIVE_TIME_MS), INT_MAX),
        grpc_channel_arg_integer_create(
            const_cast<char*>(GRPC_ARG_PING_TIMEOUT_MS), 2000)};
    grpc_channel_args server_channel_args = {GPR_ARRAY_SIZE(server_args),
                                             server_args};
    // Create server
    server_ = grpc_server_create(&server_channel_args, nullptr);
    auto* core_server = Server::FromC(server_);
    grpc_server_register_completion_queue(server_, cq_, nullptr);
    grpc_server_start(server_);
    fds_ = grpc_iomgr_create_endpoint_pair("fixture", nullptr);
    auto* transport = grpc_create_chttp2_transport(
        core_server->channel_args(), OrphanablePtr<grpc_endpoint>(fds_.server),
        false);
    grpc_endpoint_add_to_pollset(fds_.server, grpc_cq_pollset(cq_));
    GRPC_CHECK(core_server->SetupTransport(transport, nullptr,
                                           core_server->channel_args()) ==
               absl::OkStatus());
    grpc_chttp2_transport_start_reading(transport, nullptr, nullptr, nullptr,
                                        nullptr);
    // Start polling on the client
    Notification client_poller_thread_started_notification;
    client_poll_thread_ = std::make_unique<std::thread>(
        [this, &client_poller_thread_started_notification]() {
          grpc_completion_queue* client_cq =
              grpc_completion_queue_create_for_next(nullptr);
          {
            ExecCtx exec_ctx;
            grpc_endpoint_add_to_pollset(fds_.client,
                                         grpc_cq_pollset(client_cq));
            grpc_endpoint_add_to_pollset(fds_.server,
                                         grpc_cq_pollset(client_cq));
          }
          client_poller_thread_started_notification.Notify();
          while (!shutdown_) {
            GRPC_CHECK(grpc_completion_queue_next(
                           client_cq, grpc_timeout_milliseconds_to_deadline(10),
                           nullptr)
                           .type == GRPC_QUEUE_TIMEOUT);
          }
          grpc_completion_queue_destroy(client_cq);
        });
    client_poller_thread_started_notification.WaitForNotification();
    // Write connection prefix and settings frame
    constexpr char kPrefix[] =
        "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n\x00\x00\x00\x04\x00\x00\x00\x00\x00";
    Write(absl::string_view(kPrefix, sizeof(kPrefix) - 1));
    // Start reading on the client
    grpc_slice_buffer_init(&read_buffer_);
    GRPC_CLOSURE_INIT(&on_read_done_, OnReadDone, this, nullptr);
    GRPC_CLOSURE_INIT(&on_read_done_scheduler_, OnReadDoneScheduler, this,
                      nullptr);
    grpc_endpoint_read(fds_.client, &read_buffer_, &on_read_done_, false,
                       /*min_progress_size=*/1);
  }

  // Shuts down and destroys the client and server.
  void ShutdownAndDestroy() {
    shutdown_ = true;
    ExecCtx exec_ctx;
    {
      MutexLock lock(ep_destroy_mu_);
      grpc_endpoint_destroy(fds_.client);
      fds_.client = nullptr;
    }
    ExecCtx::Get()->Flush();
    client_poll_thread_->join();
    GRPC_CHECK(read_end_notification_.WaitForNotificationWithTimeout(
        absl::Seconds(5)));
    // Shutdown and destroy server
    grpc_server_shutdown_and_notify(server_, cq_, Tag(1000));
    cqv_->Expect(Tag(1000), true);
    cqv_->Verify();
    grpc_server_destroy(server_);
    cqv_.reset();
    grpc_completion_queue_destroy(cq_);
  }

  static void OnReadDone(void* arg, grpc_error_handle error) {
    GracefulShutdownTest* self = static_cast<GracefulShutdownTest*>(arg);
    if (error.ok()) {
      {
        MutexLock lock(self->mu_);
        for (size_t i = 0; i < self->read_buffer_.count; ++i) {
          char* dump = grpc_dump_slice(self->read_buffer_.slices[i],
                                       GPR_DUMP_HEX | GPR_DUMP_ASCII);
          LOG(INFO) << "Read: " << dump;
          gpr_free(dump);
          absl::StrAppend(&self->read_bytes_,
                          StringViewFromSlice(self->read_buffer_.slices[i]));
        }
        self->read_cv_.SignalAll();
      }
      MutexLock lock(self->ep_destroy_mu_);
      if (self->fds_.client != nullptr) {
        grpc_slice_buffer_reset_and_unref(&self->read_buffer_);
        grpc_endpoint_read(self->fds_.client, &self->read_buffer_,
                           &self->on_read_done_scheduler_, false,
                           /*min_progress_size=*/1);
        return;
      }
    }
    grpc_slice_buffer_destroy(&self->read_buffer_);
    self->read_end_notification_.Notify();
  }

  // Do async hop for OnReadDone() in case grpc_endpoint_read() invokes
  // us synchronously while we're holding the lock.
  static void OnReadDoneScheduler(void* arg, grpc_error_handle error) {
    GracefulShutdownTest* self = static_cast<GracefulShutdownTest*>(arg);
    ExecCtx::Run(DEBUG_LOCATION, &self->on_read_done_, std::move(error));
  }

  // Waits for \a bytes to show up in read_bytes_
  void WaitForReadBytes(absl::string_view bytes) {
    auto start_time = absl::Now();
    MutexLock lock(mu_);
    while (true) {
      auto where = read_bytes_.find(std::string(bytes));
      if (where != std::string::npos) {
        read_bytes_ = read_bytes_.substr(where + bytes.size());
        break;
      }
      ASSERT_LT(absl::Now() - start_time, absl::Seconds(60))
          << "Timeout reading bytes";
      read_cv_.WaitWithTimeout(&mu_, absl::Seconds(5));
    }
  }

  std::string WaitForNBytes(size_t bytes) {
    auto start_time = absl::Now();
    MutexLock lock(mu_);
    while (read_bytes_.size() < bytes) {
      EXPECT_LT(absl::Now() - start_time, absl::Seconds(60));
      read_cv_.WaitWithTimeout(&mu_, absl::Seconds(5));
    }
    std::string result = read_bytes_.substr(0, bytes);
    read_bytes_ = read_bytes_.substr(bytes);
    return result;
  }

  void WaitForClose() {
    ASSERT_TRUE(read_end_notification_.WaitForNotificationWithTimeout(
        absl::Minutes(1)));
  }

  void WaitForGoaway(uint32_t last_stream_id, uint32_t error_code,
                     grpc_slice message) {
    grpc_slice_buffer buffer;
    grpc_slice_buffer_init(&buffer);
    grpc_chttp2_goaway_append(last_stream_id, error_code, message, &buffer,
                              &http2_ztrace_collector_);
    std::string expected_bytes;
    for (size_t i = 0; i < buffer.count; ++i) {
      absl::StrAppend(&expected_bytes, StringViewFromSlice(buffer.slices[i]));
    }
    grpc_slice_buffer_destroy(&buffer);
    WaitForReadBytes(expected_bytes);
  }

  uint64_t WaitForPing() {
    grpc_slice ping_slice = grpc_chttp2_ping_create(0, 0);
    auto whole_ping = StringViewFromSlice(ping_slice);
    GRPC_CHECK(whole_ping.size() == 9 + 8);
    WaitForReadBytes(whole_ping.substr(0, 9));
    std::string ping = WaitForNBytes(8);
    return (static_cast<uint64_t>(static_cast<uint8_t>(ping[0])) << 56) |
           (static_cast<uint64_t>(static_cast<uint8_t>(ping[1])) << 48) |
           (static_cast<uint64_t>(static_cast<uint8_t>(ping[2])) << 40) |
           (static_cast<uint64_t>(static_cast<uint8_t>(ping[3])) << 32) |
           (static_cast<uint64_t>(static_cast<uint8_t>(ping[4])) << 24) |
           (static_cast<uint64_t>(static_cast<uint8_t>(ping[5])) << 16) |
           (static_cast<uint64_t>(static_cast<uint8_t>(ping[6])) << 8) |
           (static_cast<uint64_t>(static_cast<uint8_t>(ping[7])));
  }

  void SendPingAck(uint64_t opaque_data) {
    grpc_slice ping_slice = grpc_chttp2_ping_create(1, opaque_data);
    Write(StringViewFromSlice(ping_slice));
  }

  // This is a blocking call. It waits for the write callback to be invoked
  // before returning. (In other words, do not call this from a thread that
  // should not be blocked, for example, a polling thread.)
  void Write(absl::string_view bytes) {
    ExecCtx exec_ctx;
    grpc_slice slice =
        StaticSlice::FromStaticBuffer(bytes.data(), bytes.size()).TakeCSlice();
    grpc_slice_buffer buffer;
    grpc_slice_buffer_init(&buffer);
    grpc_slice_buffer_add(&buffer, slice);
    WriteBuffer(&buffer);
    grpc_slice_buffer_destroy(&buffer);
  }

  void WriteBuffer(grpc_slice_buffer* buffer) {
    Notification on_write_done_notification_;
    GRPC_CLOSURE_INIT(&on_write_done_, OnWriteDone,
                      &on_write_done_notification_, nullptr);
    grpc_endpoint_write(
        fds_.client, buffer, &on_write_done_,
        grpc_event_engine::experimental::EventEngine::Endpoint::WriteArgs());
    ExecCtx::Get()->Flush();
    GRPC_CHECK(on_write_done_notification_.WaitForNotificationWithTimeout(
        absl::Seconds(5)));
  }

  static void OnWriteDone(void* arg, grpc_error_handle error) {
    if (!error.ok()) {
      Crash(absl::StrCat("Write failed: ", error.ToString()));
    }
    Notification* on_write_done_notification_ = static_cast<Notification*>(arg);
    on_write_done_notification_->Notify();
  }

  // Held when destroying fds_.client so we know not to start another read.
  Mutex ep_destroy_mu_;

  grpc_endpoint_pair fds_;
  grpc_server* server_ = nullptr;
  grpc_completion_queue* cq_ = nullptr;
  std::unique_ptr<CqVerifier> cqv_;
  std::unique_ptr<std::thread> client_poll_thread_;
  std::atomic<bool> shutdown_{false};
  grpc_closure on_read_done_;
  grpc_closure on_read_done_scheduler_;
  Mutex mu_;
  CondVar read_cv_;
  Notification read_end_notification_;
  grpc_slice_buffer read_buffer_;
  std::string read_bytes_ ABSL_GUARDED_BY(mu_);
  grpc_closure on_write_done_;
  Http2ZTraceCollector http2_ztrace_collector_;
};

TEST_F(GracefulShutdownTest, GracefulGoaway) {
  // Initiate shutdown on the server
  grpc_server_shutdown_and_notify(server_, cq_, Tag(1));
  // Wait for first goaway
  WaitForGoaway((1u << 31) - 1, /*error_code=*/0,
                /*message=*/
                Slice::FromStaticString("Server shutdown").TakeCSlice());
  // Wait for the ping
  uint64_t ping_id = WaitForPing();
  // Reply to the ping
  SendPingAck(ping_id);
  // Wait for final goaway
  WaitForGoaway(0, /*error_code=*/0,
                /*message=*/
                Slice::FromStaticString("Server shutdown").TakeCSlice());
  // The shutdown should successfully complete.
  cqv_->Expect(Tag(1), true);
  cqv_->Verify();
}

TEST_F(GracefulShutdownTest, RequestStartedBeforeFinalGoaway) {
  grpc_call_error error;
  grpc_call* s;
  grpc_call_details call_details;
  grpc_metadata_array request_metadata_recv;
  grpc_call_details_init(&call_details);
  grpc_metadata_array_init(&request_metadata_recv);
  error = grpc_server_request_call(server_, &s, &call_details,
                                   &request_metadata_recv, cq_, cq_, Tag(100));
  GRPC_CHECK_EQ(error, GRPC_CALL_OK);
  // Initiate shutdown on the server
  grpc_server_shutdown_and_notify(server_, cq_, Tag(1));
  // Wait for first goaway
  WaitForGoaway((1u << 31) - 1, /*error_code=*/0,
                /*message=*/
                Slice::FromStaticString("Server shutdown").TakeCSlice());
  // Wait for the ping
  uint64_t ping_id = WaitForPing();
  // Start a request
  constexpr char kRequestFrame[] =
      "\x00\x00\xbe\x01\x05\x00\x00\x00\x01"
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
  Write(absl::string_view(kRequestFrame, sizeof(kRequestFrame) - 1));
  // Reply to the ping
  SendPingAck(ping_id);
  // Wait for final goaway with last stream ID 1 to show that the HTTP2
  // transport accepted the stream.
  WaitForGoaway(1, /*error_code=*/0,
                /*message=*/
                Slice::FromStaticString("Server shutdown").TakeCSlice());
  // TODO(yashykt): The surface layer automatically cancels calls received after
  // shutdown has been called. Once that is fixed, this should be a success.
  cqv_->Expect(Tag(100), false);
  // The shutdown should successfully complete.
  cqv_->Expect(Tag(1), true);
  cqv_->Verify();
  grpc_metadata_array_destroy(&request_metadata_recv);
  grpc_call_details_destroy(&call_details);
}

TEST_F(GracefulShutdownTest, RequestStartedAfterFinalGoawayIsIgnored) {
  // Start a request before shutdown to make sure that the connection stays
  // alive.
  grpc_call_error error;
  grpc_call* s;
  grpc_call_details call_details;
  grpc_metadata_array request_metadata_recv;
  grpc_call_details_init(&call_details);
  grpc_metadata_array_init(&request_metadata_recv);
  error = grpc_server_request_call(server_, &s, &call_details,
                                   &request_metadata_recv, cq_, cq_, Tag(100));
  GRPC_CHECK_EQ(error, GRPC_CALL_OK);
  // Send the request from the client.
  constexpr char kRequestFrame[] =
      "\x00\x00\xbe\x01\x05\x00\x00\x00\x01"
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
  Write(absl::string_view(kRequestFrame, sizeof(kRequestFrame) - 1));
  cqv_->Expect(Tag(100), true);
  cqv_->Verify();

  // Initiate shutdown on the server
  grpc_server_shutdown_and_notify(server_, cq_, Tag(1));
  // Wait for first goaway
  WaitForGoaway((1u << 31) - 1, /*error_code=*/0,
                /*message=*/
                Slice::FromStaticString("Server shutdown").TakeCSlice());
  // Wait for the ping
  uint64_t ping_id = WaitForPing();
  // Reply to the ping
  SendPingAck(ping_id);
  // Wait for final goaway
  WaitForGoaway(1, /*error_code=*/0,
                /*message=*/
                Slice::FromStaticString("Server shutdown").TakeCSlice());

  // Send another request from the client which should be ignored.
  constexpr char kNewRequestFrame[] =
      "\x00\x00\xbe\x01\x05\x00\x00\x00\x03"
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
  Write(absl::string_view(kNewRequestFrame, sizeof(kNewRequestFrame) - 1));

  // Finish the accepted request.
  grpc_op ops[3];
  grpc_op* op;
  memset(ops, 0, sizeof(ops));
  op = ops;
  op->op = GRPC_OP_SEND_INITIAL_METADATA;
  op->data.send_initial_metadata.count = 0;
  op->flags = 0;
  op->reserved = nullptr;
  op++;
  op->op = GRPC_OP_SEND_STATUS_FROM_SERVER;
  op->data.send_status_from_server.trailing_metadata_count = 0;
  op->data.send_status_from_server.status = GRPC_STATUS_UNIMPLEMENTED;
  grpc_slice status_details = grpc_slice_from_static_string("xyz");
  op->data.send_status_from_server.status_details = &status_details;
  op->flags = 0;
  op->reserved = nullptr;
  op++;
  op->op = GRPC_OP_RECV_CLOSE_ON_SERVER;
  int was_cancelled = 2;
  op->data.recv_close_on_server.cancelled = &was_cancelled;
  op->flags = 0;
  op->reserved = nullptr;
  op++;
  error = grpc_call_start_batch(s, ops, static_cast<size_t>(op - ops), Tag(101),
                                nullptr);
  GRPC_CHECK_EQ(error, GRPC_CALL_OK);
  cqv_->Expect(Tag(101), true);
  // The shutdown should successfully complete.
  cqv_->Expect(Tag(1), true);
  cqv_->Verify();
  grpc_call_unref(s);
  grpc_metadata_array_destroy(&request_metadata_recv);
  grpc_call_details_destroy(&call_details);
}

// Make sure that the graceful goaway eventually makes progress even if a client
// does not respond to the ping.
TEST_F(GracefulShutdownTest, UnresponsiveClient) {
  absl::Time initial_time = absl::Now();
  // Initiate shutdown on the server
  grpc_server_shutdown_and_notify(server_, cq_, Tag(1));
  // Wait for first goaway
  WaitForGoaway((1u << 31) - 1, /*error_code=*/0,
                /*message=*/
                Slice::FromStaticString("Server shutdown").TakeCSlice());
  // Wait for the ping
  std::ignore = WaitForPing();
  // Wait for final goaway without sending a ping ACK.
  WaitForClose();
  EXPECT_GE(absl::Now() - initial_time,
            absl::Seconds(2) -
                absl::Seconds(
                    1) /* clock skew between threads due to time caching */);
  // The shutdown should successfully complete.
  cqv_->Expect(Tag(1), true);
  cqv_->Verify();
}

// Test that servers send a GOAWAY with the last stream ID even when the
// transport is disconnected without letting Graceful GOAWAY complete
// successfully.
TEST_F(GracefulShutdownTest, GoawayReceivedOnServerDisconnect) {
  // Initiate shutdown on the server and immediately disconnect.
  grpc_server_shutdown_and_notify(server_, cq_, Tag(1));
  grpc_server_cancel_all_calls(server_);
  // Wait for final goaway.
  WaitForGoaway(/*last_stream_id=*/0, /*error_code=*/2,
                grpc_slice_from_static_string("Cancelling all calls"));
  // The shutdown should successfully complete.
  cqv_->Expect(Tag(1), true);
  cqv_->Verify();
}

// Controllable grpc_endpoint for deterministic stalled-write close tests.
class StallableEndpointState {
 public:
  void SetStallWrites(bool stall) {
    MutexLock lock(mu_);
    stall_writes_ = stall;
  }

  void Read(grpc_slice_buffer* slices, grpc_closure* cb) {
    {
      MutexLock lock(mu_);
      if (!destroyed_) {
        pending_read_buf_ = slices;
        pending_read_cb_ = cb;
        cv_.SignalAll();
        return;
      }
    }
    ExecCtx::Run(DEBUG_LOCATION, cb,
                 absl::CancelledError("endpoint destroyed"));
  }

  void Write(grpc_slice_buffer* slices, grpc_closure* cb) {
    bool complete_now = false;
    {
      MutexLock lock(mu_);
      if (!destroyed_) {
        for (size_t i = 0; i < slices->count; ++i) {
          absl::StrAppend(&written_bytes_,
                          StringViewFromSlice(slices->slices[i]));
        }
        ++write_count_;
        if (stall_writes_) {
          pending_write_cb_ = cb;
        } else {
          complete_now = true;
        }
        cv_.SignalAll();
        if (!complete_now) return;
      }
    }
    ExecCtx::Run(DEBUG_LOCATION, cb,
                 complete_now ? absl::OkStatus()
                              : absl::CancelledError("endpoint destroyed"));
  }

  void Destroy() {
    grpc_closure* read_cb = nullptr;
    grpc_closure* write_cb = nullptr;
    {
      MutexLock lock(mu_);
      destroyed_ = true;
      read_cb = std::exchange(pending_read_cb_, nullptr);
      pending_read_buf_ = nullptr;
      write_cb = std::exchange(pending_write_cb_, nullptr);
      cv_.SignalAll();
    }
    auto err = absl::CancelledError("endpoint destroyed");
    if (read_cb != nullptr) ExecCtx::Run(DEBUG_LOCATION, read_cb, err);
    if (write_cb != nullptr) ExecCtx::Run(DEBUG_LOCATION, write_cb, err);
  }

  bool WaitForPendingRead(absl::Duration timeout = absl::Seconds(10)) {
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + timeout;
    while (pending_read_cb_ == nullptr && !destroyed_ &&
           !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    return pending_read_cb_ != nullptr;
  }

  bool WaitForPendingWrite(absl::Duration timeout = absl::Seconds(10)) {
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + timeout;
    while (pending_write_cb_ == nullptr && !destroyed_ &&
           !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    return pending_write_cb_ != nullptr;
  }

  bool WaitForWriteCount(int count,
                         absl::Duration timeout = absl::Seconds(10)) {
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + timeout;
    while (write_count_ < count && !destroyed_ &&
           !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    return write_count_ >= count;
  }

  bool WaitForWritten(absl::string_view needle,
                      absl::Duration timeout = absl::Seconds(10)) {
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + timeout;
    while (written_bytes_.find(needle) == std::string::npos && !destroyed_ &&
           !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    return written_bytes_.find(needle) != std::string::npos;
  }

  bool WaitForDestroyed(absl::Duration timeout = absl::Seconds(10)) {
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + timeout;
    while (!destroyed_ && !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    return destroyed_;
  }

  bool IsDestroyed() {
    MutexLock lock(mu_);
    return destroyed_;
  }

  std::string WrittenBytes() {
    MutexLock lock(mu_);
    return written_bytes_;
  }

  void CompleteRead(absl::string_view bytes, absl::Status status) {
    grpc_closure* cb = nullptr;
    {
      MutexLock lock(mu_);
      const absl::Time deadline = absl::Now() + absl::Seconds(10);
      while (pending_read_cb_ == nullptr && !destroyed_ &&
             !cv_.WaitWithDeadline(&mu_, deadline)) {
      }
      ASSERT_NE(pending_read_cb_, nullptr);
      if (!bytes.empty()) {
        grpc_slice_buffer_add(pending_read_buf_,
                              Slice::FromCopiedBuffer(bytes).TakeCSlice());
      }
      cb = std::exchange(pending_read_cb_, nullptr);
      pending_read_buf_ = nullptr;
    }
    ExecCtx exec_ctx;
    ExecCtx::Run(DEBUG_LOCATION, cb, std::move(status));
  }

  void ReleaseWrite(absl::Status status = absl::OkStatus()) {
    grpc_closure* cb = nullptr;
    {
      MutexLock lock(mu_);
      const absl::Time deadline = absl::Now() + absl::Seconds(10);
      while (pending_write_cb_ == nullptr && !destroyed_ &&
             !cv_.WaitWithDeadline(&mu_, deadline)) {
      }
      ASSERT_NE(pending_write_cb_, nullptr);
      cb = std::exchange(pending_write_cb_, nullptr);
    }
    ExecCtx exec_ctx;
    ExecCtx::Run(DEBUG_LOCATION, cb, std::move(status));
  }

 private:
  Mutex mu_;
  CondVar cv_;
  bool destroyed_ ABSL_GUARDED_BY(mu_) = false;
  bool stall_writes_ ABSL_GUARDED_BY(mu_) = false;
  int write_count_ ABSL_GUARDED_BY(mu_) = 0;
  std::string written_bytes_ ABSL_GUARDED_BY(mu_);
  grpc_closure* pending_read_cb_ ABSL_GUARDED_BY(mu_) = nullptr;
  grpc_slice_buffer* pending_read_buf_ ABSL_GUARDED_BY(mu_) = nullptr;
  grpc_closure* pending_write_cb_ ABSL_GUARDED_BY(mu_) = nullptr;
};

struct StallableEndpoint {
  grpc_endpoint base;
  std::shared_ptr<StallableEndpointState> state;
};

const grpc_endpoint_vtable kStallableEndpointVtable = {
    [](grpc_endpoint* ep, grpc_slice_buffer* slices, grpc_closure* cb, bool,
       int) {
      reinterpret_cast<StallableEndpoint*>(ep)->state->Read(slices, cb);
    },
    [](grpc_endpoint* ep, grpc_slice_buffer* slices, grpc_closure* cb,
       grpc_event_engine::experimental::EventEngine::Endpoint::WriteArgs) {
      reinterpret_cast<StallableEndpoint*>(ep)->state->Write(slices, cb);
    },
    [](grpc_endpoint*, grpc_pollset*) {},
    [](grpc_endpoint*, grpc_pollset_set*) {},
    [](grpc_endpoint*, grpc_pollset_set*) {},
    [](grpc_endpoint* ep) {
      auto* self = reinterpret_cast<StallableEndpoint*>(ep);
      self->state->Destroy();
      delete self;
    },
    [](grpc_endpoint*) -> absl::string_view { return "ipv4:127.0.0.1:12345"; },
    [](grpc_endpoint*) -> absl::string_view { return "ipv4:127.0.0.1:23456"; },
    [](grpc_endpoint*) -> int { return -1; },
    [](grpc_endpoint*) -> bool { return false; },
};

OrphanablePtr<grpc_endpoint> MakeStallableEndpoint(
    std::shared_ptr<StallableEndpointState> state) {
  auto* ep =
      new StallableEndpoint{{&kStallableEndpointVtable}, std::move(state)};
  return OrphanablePtr<grpc_endpoint>(&ep->base);
}

class TestTransportStateWatcher final : public Transport::StateWatcher {
 public:
  void OnDisconnect(absl::Status status, DisconnectInfo) override {
    MutexLock lock(mu_);
    status_ = std::move(status);
    disconnected_.Notify();
  }
  void OnPeerMaxConcurrentStreamsUpdate(
      uint32_t,
      std::unique_ptr<MaxConcurrentStreamsUpdateDoneHandle>) override {}
  grpc_pollset_set* interested_parties() const override { return nullptr; }

  bool WaitForDisconnect(absl::Duration timeout = absl::Seconds(10)) {
    return disconnected_.WaitForNotificationWithTimeout(timeout);
  }
  bool HasDisconnected() { return disconnected_.HasBeenNotified(); }
  absl::Status status() {
    MutexLock lock(mu_);
    return status_;
  }

 private:
  Mutex mu_;
  absl::Status status_ ABSL_GUARDED_BY(mu_);
  Notification disconnected_;
};

struct PendingClosure {
  PendingClosure() {
    GRPC_CLOSURE_INIT(
        &closure,
        [](void* arg, grpc_error_handle err) {
          auto* self = static_cast<PendingClosure*>(arg);
          self->status = err;
          self->done.Notify();
        },
        this, nullptr);
  }
  grpc_closure closure;
  Notification done;
  absl::Status status;
};

void FlushCombiner(Transport* transport) {
  PendingClosure consumed;
  {
    ExecCtx exec_ctx;
    transport->PerformOp(grpc_make_transport_op(&consumed.closure));
  }
  ASSERT_TRUE(consumed.done.WaitForNotificationWithTimeout(absl::Seconds(10)));
}

std::string MakeGoawayBytes(uint32_t last_stream_id, uint32_t error_code,
                            absl::string_view message) {
  Http2ZTraceCollector ztrace;
  grpc_slice_buffer buf;
  grpc_slice_buffer_init(&buf);
  grpc_chttp2_goaway_append(last_stream_id, error_code,
                            Slice::FromCopiedString(message).TakeCSlice(), &buf,
                            &ztrace);
  std::string out;
  for (size_t i = 0; i < buf.count; ++i) {
    absl::StrAppend(&out, StringViewFromSlice(buf.slices[i]));
  }
  grpc_slice_buffer_destroy(&buf);
  return out;
}

uint64_t WaitAndReadServerPingId(StallableEndpointState* state) {
  const std::string ping_header("\x00\x00\x08\x06\x00\x00\x00\x00\x00", 9);
  GRPC_CHECK(state->WaitForWritten(ping_header));
  std::string written = state->WrittenBytes();
  size_t pos = written.find(ping_header);
  GRPC_CHECK(pos != std::string::npos && written.size() >= pos + 17);
  uint64_t ping_id = 0;
  for (int i = 0; i < 8; ++i) {
    ping_id = (ping_id << 8) | static_cast<uint8_t>(written[pos + 9 + i]);
  }
  return ping_id;
}

constexpr char kClientPreface[] =
    "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n\x00\x00\x00\x04\x00\x00\x00\x00\x00";
constexpr char kStream1Headers[] =
    "\x00\x00\xbe\x01\x05\x00\x00\x00\x01"
    "\x10\x05:path\x08/foo/bar\x10\x07:scheme\x04http"
    "\x10\x07:method\x04POST\x10\x0a:authority\x09localhost"
    "\x10\x0c"
    "content-type\x10"
    "application/grpc"
    "\x10\x14grpc-accept-encoding\x15identity,deflate,gzip"
    "\x10\x02te\x08trailers\x10\x0auser-agent\x17grpc-c/0.12.0.0 (linux)";

struct ClientCloseHarness {
  std::shared_ptr<StallableEndpointState> state =
      std::make_shared<StallableEndpointState>();
  RefCountedPtr<TestTransportStateWatcher> watcher =
      MakeRefCounted<TestTransportStateWatcher>();
  std::shared_ptr<Notification> on_close = std::make_shared<Notification>();
  Transport* transport = nullptr;

  explicit ClientCloseHarness(bool stall_writes,
                              const ChannelArgs& extra = ChannelArgs()) {
    state->SetStallWrites(stall_writes);
    grpc_server* tmp = grpc_server_create(nullptr, nullptr);
    ChannelArgs args = Server::FromC(tmp)
                           ->channel_args()
                           .Set(GRPC_ARG_HTTP2_BDP_PROBE, 0)
                           .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX)
                           .UnionWith(extra);
    grpc_server_destroy(tmp);

    ExecCtx exec_ctx;
    transport = grpc_create_chttp2_transport(args, MakeStallableEndpoint(state),
                                             /*is_client=*/true);
    transport->StartWatch(watcher);
    grpc_chttp2_transport_start_reading(
        transport, nullptr, nullptr, nullptr,
        [on_close = on_close]() { on_close->Notify(); });
  }

  void Orphan() {
    if (transport == nullptr) return;
    ExecCtx exec_ctx;
    std::exchange(transport, nullptr)->Orphan();
  }

  ~ClientCloseHarness() { Orphan(); }
};

struct ServerCloseHarness {
  std::shared_ptr<StallableEndpointState> state =
      std::make_shared<StallableEndpointState>();
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  CqVerifier cqv{cq};
  grpc_server* server = nullptr;
  Transport* transport = nullptr;

  explicit ServerCloseHarness(bool stall_writes) {
    state->SetStallWrites(stall_writes);
    grpc_arg server_args[] = {
        grpc_channel_arg_integer_create(
            const_cast<char*>(GRPC_ARG_HTTP2_BDP_PROBE), 0),
        grpc_channel_arg_integer_create(
            const_cast<char*>(GRPC_ARG_KEEPALIVE_TIME_MS), INT_MAX),
        grpc_channel_arg_integer_create(
            const_cast<char*>(GRPC_ARG_PING_TIMEOUT_MS), 5000)};
    grpc_channel_args args = {GPR_ARRAY_SIZE(server_args), server_args};
    server = grpc_server_create(&args, nullptr);
    auto* core_server = Server::FromC(server);
    grpc_server_register_completion_queue(server, cq, nullptr);
    grpc_server_start(server);

    ExecCtx exec_ctx;
    transport = grpc_create_chttp2_transport(core_server->channel_args(),
                                             MakeStallableEndpoint(state),
                                             /*is_client=*/false);
    GRPC_CHECK(core_server->SetupTransport(transport, nullptr,
                                           core_server->channel_args()) ==
               absl::OkStatus());
    grpc_chttp2_transport_start_reading(transport, nullptr, nullptr, nullptr,
                                        nullptr);
  }

  ~ServerCloseHarness() {
    grpc_server_destroy(server);
    grpc_completion_queue_destroy(cq);
  }
};

// Behaviour 1: Read EOF while a write is stalled notifies disconnect, resets
// the endpoint, and rejects new work immediately.
TEST(Chttp2CloseTransportTest,
     ReadEofDuringStalledWriteNotifiesDisconnectAndResetsEndpoint) {
  ClientCloseHarness h(/*stall_writes=*/true);
  ASSERT_TRUE(h.state->WaitForPendingWrite());
  ASSERT_TRUE(h.state->WaitForPendingRead());
  EXPECT_FALSE(h.watcher->HasDisconnected());
  EXPECT_FALSE(h.state->IsDestroyed());

  // Deliver TCP EOF while the initial write is still stalled.
  h.state->CompleteRead("", absl::UnavailableError("Socket closed"));

  // Disconnect, endpoint reset, and close callback must fire without releasing
  // the stalled write.
  EXPECT_TRUE(h.watcher->WaitForDisconnect(absl::Seconds(5)));
  EXPECT_EQ(h.watcher->status().code(), absl::StatusCode::kUnavailable);
  EXPECT_TRUE(h.state->WaitForDestroyed(absl::Seconds(5)));
  EXPECT_TRUE(h.on_close->WaitForNotificationWithTimeout(absl::Seconds(5)));

  // Subsequent operations on the dead transport must fail immediately.
  PendingClosure ping_init;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->send_ping.on_initiate = &ping_init.closure;
    h.transport->PerformOp(op);
  }
  ASSERT_TRUE(ping_init.done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_FALSE(ping_init.status.ok());
}

// Behaviour 2 (Catch race 1 + Constraint b): Closing with a queued server
// GOAWAY while an earlier write is in flight must not destroy the socket before
// the follow-up GOAWAY write finishes.
TEST(Chttp2CloseTransportTest,
     CloseDuringFollowUpGoawayWriteFlushesGoawayBeforeDestroy) {
  ServerCloseHarness h(/*stall_writes=*/true);

  // Write #1 (initial SETTINGS) is stalled; deliver client preface.
  ASSERT_TRUE(h.state->WaitForPendingWrite());
  ASSERT_TRUE(h.state->WaitForPendingRead());
  h.state->CompleteRead(
      absl::string_view(kClientPreface, sizeof(kClientPreface) - 1),
      absl::OkStatus());

  // Queue server disconnect_with_error (GOAWAY) while Write #1 is in flight so
  // write_state transitions to WRITING_WITH_MORE.
  grpc_server_shutdown_and_notify(h.server, h.cq, Tag(1));
  grpc_server_cancel_all_calls(h.server);
  FlushCombiner(h.transport);

  // Server::ChannelData must not orphan the transport before GOAWAY flushes.
  EXPECT_FALSE(h.state->IsDestroyed());

  // Finish Write #1: endpoint must stay alive for follow-up Write #2 (GOAWAY).
  h.state->ReleaseWrite();
  ASSERT_TRUE(h.state->WaitForWriteCount(2));
  ASSERT_TRUE(h.state->WaitForPendingWrite());
  EXPECT_FALSE(h.state->IsDestroyed());
  EXPECT_NE(
      h.state->WrittenBytes().find(MakeGoawayBytes(
          /*last_stream_id=*/0, /*error_code=*/2, "Cancelling all calls")),
      std::string::npos);

  // Finish Write #2 (the GOAWAY): transport now closes cleanly.
  h.state->ReleaseWrite();
  EXPECT_TRUE(h.state->WaitForDestroyed(absl::Seconds(5)));
  h.cqv.Expect(Tag(1), true);
  h.cqv.Verify();
}

// Behaviour 3 (Catch race 2 + Constraint a): A clean read arriving while the
// last stream's final response is flushing after FINAL_GOAWAY_SENT must not
// reset the socket early.
TEST(Chttp2CloseTransportTest,
     CleanReadDuringLastStreamFinalResponseDoesNotResetSocketEarly) {
  ServerCloseHarness h(/*stall_writes=*/false);

  // Accept one incoming stream before starting graceful shutdown.
  grpc_call* call = nullptr;
  grpc_call_details call_details;
  grpc_metadata_array request_metadata;
  grpc_call_details_init(&call_details);
  grpc_metadata_array_init(&request_metadata);
  ASSERT_EQ(grpc_server_request_call(h.server, &call, &call_details,
                                     &request_metadata, h.cq, h.cq, Tag(100)),
            GRPC_CALL_OK);
  h.state->CompleteRead(
      absl::StrCat(
          absl::string_view(kClientPreface, sizeof(kClientPreface) - 1),
          absl::string_view(kStream1Headers, sizeof(kStream1Headers) - 1)),
      absl::OkStatus());
  h.cqv.Expect(Tag(100), true);
  h.cqv.Verify();

  // Trigger graceful shutdown, ACK its PING, and wait for FINAL_GOAWAY_SENT.
  grpc_server_shutdown_and_notify(h.server, h.cq, Tag(1));
  grpc_slice ping_ack =
      grpc_chttp2_ping_create(1, WaitAndReadServerPingId(h.state.get()));
  h.state->CompleteRead(StringViewFromSlice(ping_ack), absl::OkStatus());
  CSliceUnref(ping_ack);
  ASSERT_TRUE(
      h.state->WaitForWritten(MakeGoawayBytes(1, 0, "Server shutdown")));
  FlushCombiner(h.transport);

  // Stall writes and send the last stream's final response. SentLastFrame()
  // calls remove_stream() -> close_transport_locked() inside begin_write().
  h.state->SetStallWrites(true);
  grpc_op ops[3] = {};
  ops[0].op = GRPC_OP_SEND_INITIAL_METADATA;
  ops[1].op = GRPC_OP_SEND_STATUS_FROM_SERVER;
  ops[1].data.send_status_from_server.status = GRPC_STATUS_UNIMPLEMENTED;
  grpc_slice status_details = grpc_slice_from_static_string("xyz");
  ops[1].data.send_status_from_server.status_details = &status_details;
  ops[2].op = GRPC_OP_RECV_CLOSE_ON_SERVER;
  int was_cancelled = 2;
  ops[2].data.recv_close_on_server.cancelled = &was_cancelled;
  ASSERT_EQ(grpc_call_start_batch(call, ops, 3, Tag(101), nullptr),
            GRPC_CALL_OK);
  ASSERT_TRUE(h.state->WaitForPendingWrite());
  EXPECT_FALSE(h.state->IsDestroyed());

  // Deliver a clean WINDOW_UPDATE read while the final response is in flight.
  constexpr char kWindowUpdate[] =
      "\x00\x00\x04\x08\x00\x00\x00\x00\x00\x00\x00\x00\x01";
  h.state->CompleteRead(
      absl::string_view(kWindowUpdate, sizeof(kWindowUpdate) - 1),
      absl::OkStatus());
  FlushCombiner(h.transport);
  EXPECT_FALSE(h.state->IsDestroyed());

  // Release the final response write: transport now finishes closing cleanly.
  h.state->ReleaseWrite();
  EXPECT_TRUE(h.state->WaitForDestroyed(absl::Seconds(5)));
  h.cqv.Expect(Tag(101), true);
  h.cqv.Expect(Tag(1), true);
  h.cqv.Verify();

  grpc_call_unref(call);
  grpc_metadata_array_destroy(&request_metadata);
  grpc_call_details_destroy(&call_details);
}

// Behaviour 4: Orphan/destroy during a pending write (including
// WRITING_WITH_MORE and an in-flight ping) resets the endpoint and destroys the
// transport without arming post-close ping timeout timers.
TEST(Chttp2CloseTransportTest, OrphanDuringPendingWriteIsSafe) {
  static Notification* g_destructed = nullptr;
  Notification destructed;
  g_destructed = &destructed;
  TestOnlySetGlobalHttp2TransportDestructCallback([]() {
    if (g_destructed != nullptr && !g_destructed->HasBeenNotified()) {
      g_destructed->Notify();
    }
  });

  ClientCloseHarness h(
      /*stall_writes=*/false, ChannelArgs()
                                  .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 10000)
                                  .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 5000)
                                  .Set(GRPC_ARG_PING_TIMEOUT_MS, 5000));
  ASSERT_TRUE(h.state->WaitForWriteCount(1));
  ASSERT_TRUE(h.state->WaitForPendingRead());
  h.state->SetStallWrites(true);

  // First ping stalls the write (setting
  // started_new_ping_without_setting_timeout); second ping moves write_state to
  // WRITING_WITH_MORE.
  PendingClosure ping1_ack;
  PendingClosure ping2_ack;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->send_ping.on_ack = &ping1_ack.closure;
    h.transport->PerformOp(op);
  }
  ASSERT_TRUE(h.state->WaitForPendingWrite());
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->send_ping.on_ack = &ping2_ack.closure;
    h.transport->PerformOp(op);
  }
  FlushCombiner(h.transport);

  // Orphan while stalled in WRITING_WITH_MORE.
  h.Orphan();
  EXPECT_TRUE(h.state->WaitForDestroyed(absl::Seconds(5)));
  EXPECT_TRUE(ping1_ack.done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(ping2_ack.done.WaitForNotificationWithTimeout(absl::Seconds(5)));
  EXPECT_TRUE(destructed.WaitForNotificationWithTimeout(absl::Seconds(5)));

  TestOnlySetGlobalHttp2TransportDestructCallback(nullptr);
  g_destructed = nullptr;
}

// Behaviour 5: A graceful close waiting on a stalled write is bounded by the
// 5-second timeout and still terminates cleanly.
TEST(Chttp2CloseTransportTest,
     StalledGracefulCloseCompletesAfterBoundedTimeout) {
  ClientCloseHarness h(/*stall_writes=*/true);
  ASSERT_TRUE(h.state->WaitForPendingWrite());
  ASSERT_TRUE(h.state->WaitForPendingRead());

  // Initiate a graceful close (disconnect_with_error queues GOAWAY and waits).
  const absl::Time start = absl::Now();
  {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->disconnect_with_error = absl::UnavailableError("graceful disconnect");
    h.transport->PerformOp(op);
  }
  FlushCombiner(h.transport);

  // Must wait initially instead of tearing down immediately.
  EXPECT_FALSE(h.state->IsDestroyed());
  EXPECT_FALSE(h.watcher->HasDisconnected());

  // Without releasing the write, the bounded 5s timer must complete the close.
  EXPECT_TRUE(h.watcher->WaitForDisconnect(absl::Seconds(10)));
  EXPECT_TRUE(h.state->WaitForDestroyed(absl::Seconds(10)));
  EXPECT_TRUE(h.on_close->WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_GE(absl::Now() - start, absl::Seconds(4));
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestEnvironment env(&argc, argv);
  grpc_init();
  int result = RUN_ALL_TESTS();
  grpc_shutdown();
  return result;
}

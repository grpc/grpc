//
//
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

// When a client transport fails while a write is in progress, the transport
// fails its existing streams right away but delays closing until the write
// finishes. This test checks that a call started during that window is not
// lost along with the pending write.

#include <arpa/inet.h>
#include <grpc/credentials.h>
#include <grpc/grpc.h>
#include <grpc/impl/propagation_bits.h>
#include <grpc/slice.h>
#include <grpc/status.h>
#include <grpc/support/time.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "src/core/lib/experiments/experiments.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/host_port.h"
#include "src/core/util/sync.h"
#include "src/core/util/time.h"
#include "test/core/end2end/cq_verifier.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace {

void* Tag(intptr_t t) { return reinterpret_cast<void*>(t); }

constexpr size_t kClientPrefaceSize = 24;
constexpr size_t kFrameHeaderSize = 9;
constexpr uint8_t kFrameTypeHeaders = 0x1;
constexpr uint8_t kFrameTypeSettings = 0x4;

// The server's initial SETTINGS frame, with no settings: a frame header with
// length 0, type SETTINGS, no flags and stream ID 0.
constexpr char kEmptySettingsFrame[kFrameHeaderSize] = {
    0, 0, 0, kFrameTypeSettings, 0, 0, 0, 0, 0};

void Write(int fd, absl::string_view bytes) {
  while (!bytes.empty()) {
    ssize_t n = send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (n <= 0) return;
    bytes.remove_prefix(n);
  }
}

// A minimal HTTP/2 server on raw sockets.
//
// Never reads from the first connection, so once the socket buffers fill,
// the client's writes on it get blocked. The test then half-closes that
// connection which makes the client's reads fail while the write is pending.
class FakeHttp2Server {
 public:
  FakeHttp2Server() {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    GRPC_CHECK_GE(listen_fd_, 0);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    GRPC_CHECK_EQ(
        bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    GRPC_CHECK_EQ(listen(listen_fd_, /*backlog=*/8), 0);
    socklen_t addr_len = sizeof(addr);
    GRPC_CHECK_EQ(
        getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &addr_len),
        0);
    port_ = ntohs(addr.sin_port);
    accept_thread_ = std::thread([this]() { AcceptLoop(); });
  }

  ~FakeHttp2Server() {
    shutdown_.store(true);
    accept_thread_.join();
    close(listen_fd_);
    MutexLock lock(mu_);
    for (std::thread& thread : threads_) thread.join();
    for (int fd : fds_) close(fd);
  }

  int port() const { return port_; }

  size_t num_connections() {
    MutexLock lock(mu_);
    return fds_.size();
  }

  // Returns the number of requests received after the first connection.
  int num_requests() const { return num_requests_.load(); }

  // Returns the number of bytes the client has sent on the first connection,
  // without reading them.
  int UnreadBytesOnFirstConnection() {
    int unread = 0;
    GRPC_CHECK_EQ(ioctl(FirstConnection(), FIONREAD, &unread), 0);
    return unread;
  }

  // Shuts down the sending direction of the first connection. The client then
  // reads end-of-stream, but its writes stay blocked because the server keeps
  // the connection open without reading.
  void HalfCloseFirstConnection() {
    GRPC_CHECK_EQ(shutdown(FirstConnection(), SHUT_WR), 0);
  }

 private:
  int FirstConnection() {
    MutexLock lock(mu_);
    GRPC_CHECK(!fds_.empty());
    return fds_.front();
  }

  void AcceptLoop() {
    while (!shutdown_.load()) {
      pollfd poll_fd = {listen_fd_, POLLIN, 0};
      if (poll(&poll_fd, 1, /*timeout=*/10) <= 0) continue;
      int fd = accept(listen_fd_, nullptr, nullptr);
      if (fd < 0) continue;
      MutexLock lock(mu_);
      fds_.push_back(fd);
      Write(fd, absl::string_view(kEmptySettingsFrame,
                                  sizeof(kEmptySettingsFrame)));
      if (fds_.size() > 1) {
        threads_.emplace_back([this, fd]() { CountRequests(fd); });
      }
    }
  }

  // Counts the requests, i.e. HEADERS frames, received on \a fd.
  void CountRequests(int fd) {
    std::string buffer;
    while (!shutdown_.load()) {
      pollfd poll_fd = {fd, POLLIN, 0};
      if (poll(&poll_fd, 1, /*timeout=*/10) <= 0) continue;
      char chunk[16384];
      ssize_t n = read(fd, chunk, sizeof(chunk));
      if (n <= 0) return;
      buffer.append(chunk, n);
      // Consume complete frames, which follow the client preface.
      while (buffer.size() >= kClientPrefaceSize + kFrameHeaderSize) {
        auto byte = [&](size_t i) -> uint32_t {
          return static_cast<uint8_t>(buffer[kClientPrefaceSize + i]);
        };
        const uint32_t length = (byte(0) << 16) | (byte(1) << 8) | byte(2);
        const size_t frame_size = kFrameHeaderSize + length;
        if (buffer.size() < kClientPrefaceSize + frame_size) break;
        if (byte(3) == kFrameTypeHeaders) num_requests_.fetch_add(1);
        buffer.erase(kClientPrefaceSize, frame_size);
      }
    }
  }

  int listen_fd_ = -1;
  int port_ = 0;
  std::atomic<bool> shutdown_{false};
  std::atomic<int> num_requests_{0};
  std::thread accept_thread_;
  Mutex mu_;
  std::vector<int> fds_ ABSL_GUARDED_BY(mu_);
  std::vector<std::thread> threads_ ABSL_GUARDED_BY(mu_);
};

// A unary call whose initial metadata is padded to \a padding_size bytes.
class TestCall {
 public:
  TestCall(grpc_channel* channel, grpc_completion_queue* cq,
           size_t padding_size) {
    call_ = grpc_channel_create_call(
        channel, nullptr, GRPC_PROPAGATE_DEFAULTS, cq,
        grpc_slice_from_static_string("/test/Method"), nullptr,
        grpc_timeout_seconds_to_deadline(30), nullptr);
    GRPC_CHECK_NE(call_, nullptr);
    const std::string padding(padding_size, 'x');
    padding_.key = grpc_slice_from_static_string("x-padding");
    padding_.value =
        grpc_slice_from_copied_buffer(padding.data(), padding.size());
    grpc_metadata_array_init(&trailing_metadata_);
  }

  ~TestCall() {
    grpc_slice_unref(padding_.value);
    grpc_slice_unref(details_);
    grpc_metadata_array_destroy(&trailing_metadata_);
    grpc_call_unref(call_);
  }

  void Start(void* send_tag, void* recv_tag) {
    grpc_op send_ops[2] = {};
    send_ops[0].op = GRPC_OP_SEND_INITIAL_METADATA;
    send_ops[0].data.send_initial_metadata.count = 1;
    send_ops[0].data.send_initial_metadata.metadata = &padding_;
    send_ops[1].op = GRPC_OP_SEND_CLOSE_FROM_CLIENT;
    GRPC_CHECK_EQ(grpc_call_start_batch(call_, send_ops, std::size(send_ops),
                                        send_tag, nullptr),
                  GRPC_CALL_OK);
    grpc_op recv_ops[1] = {};
    recv_ops[0].op = GRPC_OP_RECV_STATUS_ON_CLIENT;
    recv_ops[0].data.recv_status_on_client.trailing_metadata =
        &trailing_metadata_;
    recv_ops[0].data.recv_status_on_client.status = &status_;
    recv_ops[0].data.recv_status_on_client.status_details = &details_;
    GRPC_CHECK_EQ(grpc_call_start_batch(call_, recv_ops, std::size(recv_ops),
                                        recv_tag, nullptr),
                  GRPC_CALL_OK);
  }

  grpc_status_code status() const { return status_; }

 private:
  grpc_call* call_ = nullptr;
  grpc_metadata padding_ = {};
  grpc_metadata_array trailing_metadata_;
  grpc_status_code status_ = GRPC_STATUS_UNKNOWN;
  grpc_slice details_ = grpc_empty_slice();
};

// Makes \a channel connect, and waits until it is ready.
void WaitForReady(grpc_channel* channel, CqVerifier& cqv,
                  grpc_completion_queue* cq) {
  grpc_connectivity_state state =
      grpc_channel_check_connectivity_state(channel, /*try_to_connect=*/1);
  while (state != GRPC_CHANNEL_READY) {
    grpc_channel_watch_connectivity_state(
        channel, state, grpc_timeout_seconds_to_deadline(1), cq, Tag(1));
    cqv.Expect(Tag(1), true);
    cqv.Verify(Duration::Seconds(5));
    state =
        grpc_channel_check_connectivity_state(channel, /*try_to_connect=*/0);
  }
}

// When a transport fails while a write is in progress, it delays closing until
// the write finishes. A call started during that delay should be sent on a new
// connection instead of being lost.
TEST(DelayedCloseTest, CallStartedDuringDelayedCloseUsesNewConnection) {
  if (IsPh2ClientEnabled()) {
    GTEST_SKIP() << "This test covers the CHTTP2 client transport.";
  }
  // Far more metadata than fits in the socket buffers. HEADERS frames are not
  // subject to HTTP/2 flow control, so the client keeps writing until the
  // socket blocks.
  constexpr size_t kStallingPaddingSize = 32 * 1024 * 1024;

  auto server = std::make_unique<FakeHttp2Server>();
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  auto cqv = std::make_unique<CqVerifier>(cq);
  grpc_channel_credentials* creds = grpc_insecure_credentials_create();
  grpc_channel* channel = grpc_channel_create(
      JoinHostPort("127.0.0.1", server->port()).c_str(), creds, nullptr);
  grpc_channel_credentials_release(creds);

  // Step 1: Connect to the server.
  WaitForReady(channel, *cqv, cq);
  EXPECT_EQ(server->num_connections(), 1);

  // Step 2: Stall the client's writes with a call whose metadata does not fit
  // in the socket buffers of the connection, which the server does not read.
  auto stalled_call =
      std::make_unique<TestCall>(channel, cq, kStallingPaddingSize);
  stalled_call->Start(Tag(101), Tag(102));
  // Wait until part of the metadata has arrived. The rest cannot fit in the
  // socket buffers, so the client's write stays blocked.
  absl::Time deadline = absl::Now() + absl::Seconds(30);
  while (server->UnreadBytesOnFirstConnection() < 16 * 1024) {
    ASSERT_LT(absl::Now(), deadline)
        << "The client did not start writing the metadata";
    absl::SleepFor(absl::Milliseconds(10));
  }
  // The stalled call's send batch completes only when the stalled write does,
  // i.e. once the server closes the connection in step 5. If it completes in
  // step 3, Verify() fails with an unexpected event: the write did not stall,
  // and the test would not test anything.

  // Step 3: Make the client's reads fail. The transport fails the stalled call
  // immediately but delays closing until its write finishes, which does not
  // happen while the server keeps the connection open.
  server->HalfCloseFirstConnection();
  cqv->Expect(Tag(102), true);
  cqv->Verify(Duration::Seconds(30));
  EXPECT_EQ(stalled_call->status(), GRPC_STATUS_UNAVAILABLE);

  // Step 4: Start a call during the delayed close. It should be sent on a new
  // connection. Without the fix, it is queued on the closing transport and is
  // not sent while the write is stalled.
  auto call = std::make_unique<TestCall>(channel, cq, /*padding_size=*/0);
  call->Start(Tag(201), Tag(202));
  deadline = absl::Now() + absl::Seconds(30);
  while (server->num_requests() == 0) {
    ASSERT_LT(absl::Now(), deadline)
        << "The call was not sent on a new connection";
    absl::SleepFor(absl::Milliseconds(10));
  }
  EXPECT_EQ(server->num_connections(), 2);

  // Step 5: Clean up. Closing the server's connections fails the stalled write
  // and the unanswered call, which completes their remaining batches.
  server.reset();
  cqv->Expect(Tag(101), CqVerifier::AnyStatus());
  cqv->Expect(Tag(201), CqVerifier::AnyStatus());
  cqv->Expect(Tag(202), CqVerifier::AnyStatus());
  cqv->Verify(Duration::Seconds(30));
  call.reset();
  stalled_call.reset();
  grpc_channel_destroy(channel);
  cqv.reset();
  grpc_completion_queue_shutdown(cq);
  while (grpc_completion_queue_next(cq, gpr_inf_future(GPR_CLOCK_REALTIME),
                                    nullptr)
             .type != GRPC_QUEUE_SHUTDOWN) {
  }
  grpc_completion_queue_destroy(cq);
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

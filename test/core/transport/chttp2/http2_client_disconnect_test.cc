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

#include <grpc/credentials.h>
#include <grpc/grpc.h>
#include <grpc/support/time.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>

#include "test/core/test_util/fake_udp_and_tcp_server.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"

namespace grpc_core {
namespace {

using testing::FakeUdpAndTcpServer;

void* Tag(intptr_t t) { return reinterpret_cast<void*>(t); }

class Http2ClientDisconnectTest : public ::testing::TestWithParam<uint32_t> {
 protected:
  // Waits for the channel to transition away from \a from and returns the
  // resulting connectivity state.
  grpc_connectivity_state WaitForStateChange(grpc_channel* channel,
                                             grpc_completion_queue* cq,
                                             grpc_connectivity_state from) {
    grpc_channel_watch_connectivity_state(
        channel, from, grpc_timeout_seconds_to_deadline(30), cq, Tag(1));
    grpc_event ev = grpc_completion_queue_next(
        cq, gpr_inf_future(GPR_CLOCK_REALTIME), nullptr);
    EXPECT_EQ(ev.type, GRPC_OP_COMPLETE);
    EXPECT_EQ(ev.tag, Tag(1));
    EXPECT_TRUE(ev.success) << "timed out waiting to leave state " << from;
    return grpc_channel_check_connectivity_state(channel,
                                                 /*try_to_connect=*/false);
  }
};

// Verifies that a client channel transitions cleanly out of READY when its
// peer initiates disconnect via a GOAWAY frame.
TEST_P(Http2ClientDisconnectTest, DisconnectsCleanly) {
  const uint32_t code = GetParam();
  std::atomic<bool> send_frame{false};
  FakeUdpAndTcpServer server(
      FakeUdpAndTcpServer::AcceptMode::kEagerlySendSettings,
      [&send_frame, code](int bytes_received_size, int read_error, int fd) {
        if (send_frame.exchange(false)) {
          const uint8_t frame[] = {
              0x00,
              0x00,
              0x08,  // length
              0x07,  // GOAWAY
              0x00,  // flags
              0x00,
              0x00,
              0x00,
              0x00,  // stream identifier
              0x00,
              0x00,
              0x00,
              0x00,  // last stream id
              static_cast<uint8_t>(code >> 24),
              static_cast<uint8_t>(code >> 16),
              static_cast<uint8_t>(code >> 8),
              static_cast<uint8_t>(code),
          };
          EXPECT_EQ(send(fd, frame, sizeof(frame), 0),
                    static_cast<ssize_t>(sizeof(frame)));
        }
        return FakeUdpAndTcpServer::CloseSocketUponCloseFromPeer(
            bytes_received_size, read_error, fd);
      });
  grpc_completion_queue* cq = grpc_completion_queue_create_for_next(nullptr);
  grpc_channel_credentials* creds = grpc_insecure_credentials_create();
  grpc_channel* channel = grpc_channel_create(server.address(), creds, nullptr);
  grpc_channel_credentials_release(creds);

  grpc_connectivity_state state =
      grpc_channel_check_connectivity_state(channel, /*try_to_connect=*/true);
  while (state != GRPC_CHANNEL_READY) {
    ASSERT_NE(state, GRPC_CHANNEL_SHUTDOWN);
    state = WaitForStateChange(channel, cq, state);
    ASSERT_FALSE(HasFailure());
  }

  send_frame.store(true);
  state = WaitForStateChange(channel, cq, GRPC_CHANNEL_READY);
  EXPECT_NE(state, GRPC_CHANNEL_READY);
  EXPECT_NE(state, GRPC_CHANNEL_SHUTDOWN);

  grpc_channel_destroy(channel);
  grpc_completion_queue_shutdown(cq);
  while (grpc_completion_queue_next(cq, gpr_inf_future(GPR_CLOCK_REALTIME),
                                    nullptr)
             .type != GRPC_QUEUE_SHUTDOWN) {
  }
  grpc_completion_queue_destroy(cq);
}

INSTANTIATE_TEST_SUITE_P(PeerDisconnectCodes, Http2ClientDisconnectTest,
                         ::testing::Values(0x0u, 0x1u, 0x2u, 0xbu, 0xdu, 0xeu,
                                           0xffu, 0x100u, 0x10du, 0xffffffffu));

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

// Copyright 2024 gRPC authors.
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

#include "src/core/ext/transport/chaotic_good/control_endpoint.h"

#include <grpc/grpc.h>

#include <string>

#include "src/core/ext/transport/chaotic_good/tcp_frame_header.h"
#include "test/core/call/yodel/yodel_test.h"
#include "test/core/transport/util/mock_promise_endpoint.h"
#include "gmock/gmock.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"

namespace grpc_core {

class ControlEndpointTest : public YodelTest {
 protected:
  using YodelTest::YodelTest;
};

#define CONTROL_ENDPOINT_TEST(name) YODEL_TEST(ControlEndpointTest, name)

namespace {
grpc_event_engine::experimental::Slice TcpFrameHeader(
    chaotic_good::FrameType type, uint32_t stream_id, uint32_t payload_length,
    uint64_t payload_tag) {
  std::vector<uint8_t> buffer(chaotic_good::TcpFrameHeader::kFrameHeaderSize);
  chaotic_good::TcpFrameHeader{{type, stream_id, payload_length}, payload_tag}
      .Serialize(buffer.data());
  return grpc_event_engine::experimental::Slice::FromCopiedBuffer(
      buffer.data(), buffer.size());
}

}  // namespace

CONTROL_ENDPOINT_TEST(CanWrite) {
  util::testing::MockPromiseEndpoint ep(1234);
  chaotic_good::ControlEndpoint control_endpoint(
      std::move(ep.promise_endpoint),
      MakeRefCounted<chaotic_good::TransportContext>(event_engine(), nullptr),
      std::make_shared<chaotic_good::TcpZTraceCollector>());
  ep.ExpectWrite(
      {grpc_event_engine::experimental::Slice::FromCopiedString("hello")},
      nullptr);
  SpawnTestSeqWithoutContext(
      "write",
      control_endpoint.Write(SliceBuffer(Slice::FromCopiedString("hello"))));
  WaitForAllPendingWork();
}

CONTROL_ENDPOINT_TEST(CanWriteSecurityFrame) {
  util::testing::MockPromiseEndpoint ep(1234);
  chaotic_good::ControlEndpoint control_endpoint(
      std::move(ep.promise_endpoint),
      MakeRefCounted<chaotic_good::TransportContext>(event_engine(), nullptr),
      std::make_shared<chaotic_good::TcpZTraceCollector>());
  ep.ExpectWrite({TcpFrameHeader(chaotic_good::FrameType::kTcpSecurityFrame, 0,
                                 strlen("security_frame_bytes"), 0),
                  grpc_event_engine::experimental::Slice::FromCopiedString(
                      "security_frame_bytes")},
                 nullptr);
  SliceBuffer security_frame_bytes(
      Slice::FromCopiedString("security_frame_bytes"));
  control_endpoint.SecureFrameWriterCallback()(std::move(security_frame_bytes));
  WaitForAllPendingWork();
}

// Why: a failed write to the control channel used to be dropped silently. The
// flush loop stopped, reads carried on, and every later frame waited in the
// buffer until it hit the 1 MiB cap, after which writers blocked forever.
// What: a write error must resolve AwaitClosed() with that error, and later
// writes, even past the cap, must resolve instead of blocking.
CONTROL_ENDPOINT_TEST(WriteErrorClosesEndpoint) {
  // Setup: the first write to the wire fails.
  util::testing::MockPromiseEndpoint ep(1234);
  EXPECT_CALL(*ep.endpoint, Write)
      .WillOnce(::testing::WithArgs<0>(
          [this](absl::AnyInvocable<void(absl::Status)> on_writable) {
            event_engine()->Run(
                [on_writable = std::move(on_writable)]() mutable {
                  on_writable(absl::UnavailableError("sendmsg: Broken pipe"));
                });
            return false;
          }));
  chaotic_good::ControlEndpoint control_endpoint(
      std::move(ep.promise_endpoint),
      MakeRefCounted<chaotic_good::TransportContext>(event_engine(), nullptr),
      std::make_shared<chaotic_good::TcpZTraceCollector>());

  // Execution: write once, and wait for the endpoint to report the failure.
  bool closed = false;
  SpawnTestSeqWithoutContext(
      "write",
      control_endpoint.Write(SliceBuffer(Slice::FromCopiedString("hello"))));
  SpawnTestSeqWithoutContext(
      "await-closed", control_endpoint.AwaitClosed(),
      [&closed](absl::Status status) {
        EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
        EXPECT_THAT(status.message(),
                    ::testing::HasSubstr("CONTROL_CHANNEL: "));
        EXPECT_THAT(status.message(), ::testing::HasSubstr("Broken pipe"));
        closed = true;
      });
  WaitForAllPendingWork();

  // Verification: the failure was reported.
  EXPECT_TRUE(closed);

  // Verification: two 1 MiB writes would block on the cap without the fix.
  // The mock fails the test if either reaches the wire.
  const std::string one_mib(1024 * 1024, 'a');
  bool writes_done = false;
  SpawnTestSeqWithoutContext(
      "write-after-close",
      [&control_endpoint, &one_mib]() {
        return control_endpoint.Write(
            SliceBuffer(Slice::FromCopiedString(one_mib)));
      },
      [&control_endpoint, &one_mib](Empty) {
        return control_endpoint.Write(
            SliceBuffer(Slice::FromCopiedString(one_mib)));
      },
      [&writes_done](Empty) { writes_done = true; });
  WaitForAllPendingWork();
  EXPECT_TRUE(writes_done);

  // Verification: a closed endpoint reports the same error to late waiters.
  bool late_waiter_done = false;
  SpawnTestSeqWithoutContext(
      "await-closed-again", control_endpoint.AwaitClosed(),
      [&late_waiter_done](absl::Status status) {
        EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
        late_waiter_done = true;
      });
  WaitForAllPendingWork();
  EXPECT_TRUE(late_waiter_done);
}

}  // namespace grpc_core

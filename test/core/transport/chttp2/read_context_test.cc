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

#include "src/core/ext/transport/chttp2/transport/read_context.h"

#include <grpc/event_engine/event_engine.h>

#include <cstdint>
#include <optional>
#include <utility>

#include "src/core/call/metadata_info.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/hpack_parser.h"
#include "src/core/ext/transport/chttp2/transport/hpack_parser_table.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport_stats.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/transport/call_final_info.h"
#include "test/core/transport/chttp2/http2_common_test_inputs.h"
#include "test/core/transport/util/mock_promise_endpoint.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"

namespace grpc_core {
namespace http2 {
namespace testing {

///////////////////////////////////////////////////////////////////////////////
// ReadContextTest

// Note: Once any read-path operation returns a connection error, the transport
// terminates the read loop and stops reading or processing further frames.
// Tests should not continue feeding frames into `readContext` after a
// connection error.
class ReadContextTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    mock_endpoint.emplace(1234);
    readContext.emplace(
        /*max_new_streams_per_read_cycle=*/32u, mock_endpoint->promise_endpoint,
        /*is_client=*/GetParam(), GrpcErrors::kMaxSecurityFrameSize,
        /*ping_on_rst_stream_percent=*/0u, Http2TransportStats(ChannelArgs()));
  }

  std::optional<util::testing::MockPromiseEndpoint> mock_endpoint;
  std::optional<ReadContext> readContext;
};

TEST_P(ReadContextTest, InitialState) {
  // Verifies that a newly created readContext is not waiting for continuation
  // frames.
  EXPECT_FALSE(readContext->IsWaitingForContinuationFrame());
  EXPECT_EQ(readContext->max_new_streams_per_read_cycle(), 32u);
  EXPECT_FALSE(readContext->IsDiscardingIncomingStream());
  EXPECT_EQ(readContext->soft_limit(),
            static_cast<uint32_t>(DEFAULT_MAX_HEADER_LIST_SIZE_SOFT_LIMIT));
  EXPECT_FALSE(readContext->HasReceivedSettingsAck());
}

TEST_P(ReadContextTest, MaxNewStreamsZeroIsInvalid) {
  // Verifies that creating a ReadContext with 0 max streams crashes
  // with the expected message.
  EXPECT_DEBUG_DEATH(
      ReadContext(/*max_new_streams_per_read_cycle=*/0u,
                  mock_endpoint->promise_endpoint,
                  /*is_client=*/GetParam(), GrpcErrors::kMaxSecurityFrameSize,
                  /*ping_on_rst_stream_percent=*/0u,
                  Http2TransportStats(ChannelArgs())),
      "0 is invalid");
}

TEST_P(ReadContextTest, HeaderWithEndHeaders) {
  // Verifies state after receiving a HEADERS frame with END_HEADERS=true.
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);
  EXPECT_FALSE(readContext->IsWaitingForContinuationFrame());
  EXPECT_FALSE(readContext->HeaderHasEndStream());
  EXPECT_EQ(readContext->GetStreamId(), 1u);
}

TEST_P(ReadContextTest, HeaderWithEndHeadersAndEndStream) {
  // Verifies state after receiving a HEADERS frame with END_HEADERS=true and
  // END_STREAM=true.
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/true);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);
  EXPECT_FALSE(readContext->IsWaitingForContinuationFrame());
  EXPECT_TRUE(readContext->HeaderHasEndStream());
  EXPECT_EQ(readContext->GetStreamId(), 1u);
}

TEST_P(ReadContextTest, HeaderWithoutEndHeaders) {
  // Verifies state after receiving a HEADERS frame with END_HEADERS=false.
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/3u, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());
  EXPECT_FALSE(readContext->HeaderHasEndStream());
  EXPECT_EQ(readContext->GetStreamId(), 3u);
}

TEST_P(ReadContextTest, HeaderWithoutEndHeadersWithEndStream) {
  // Verifies state after receiving a HEADERS frame with END_HEADERS=false and
  // END_STREAM=true.
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/3u, /*end_headers=*/false, /*end_stream=*/true);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());
  EXPECT_TRUE(readContext->HeaderHasEndStream());
  EXPECT_EQ(readContext->GetStreamId(), 3u);
}

TEST_P(ReadContextTest, HeaderThenContinuationWithEndHeaders) {
  // Verifies state transition from HEADERS(END_HEADERS=false) to
  // CONTINUATION(END_HEADERS=true).
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/5u, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());
  EXPECT_FALSE(readContext->HeaderHasEndStream());
  EXPECT_EQ(readContext->GetStreamId(), 5u);

  const Http2ContinuationFrame continuation_frame =
      GenerateContinuationFrame("", /*stream_id=*/5u, /*end_headers=*/true);
  readContext->UpdateState(continuation_frame, /*is_existing_stream=*/true);
  EXPECT_FALSE(readContext->IsWaitingForContinuationFrame());
}

TEST_P(ReadContextTest, HeaderThenContinuationWithoutEndHeaders) {
  // Verifies state remains in-progress when CONTINUATION has END_HEADERS=false.
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/7u, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());
  EXPECT_EQ(readContext->GetStreamId(), 7u);

  const Http2ContinuationFrame continuation_frame =
      GenerateContinuationFrame("", /*stream_id=*/7u, /*end_headers=*/false);
  readContext->UpdateState(continuation_frame, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());
}

TEST_P(ReadContextTest, HeaderThenTwoContinuationsWithEndHeadersAtEnd) {
  // Verifies state transition over HEADERS -> CONTINUATION ->
  // CONTINUATION(END_HEADERS=true).
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/9u, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());
  EXPECT_EQ(readContext->GetStreamId(), 9u);

  const Http2ContinuationFrame continuation_frame1 =
      GenerateContinuationFrame("", /*stream_id=*/9u, /*end_headers=*/false);
  readContext->UpdateState(continuation_frame1, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());

  const Http2ContinuationFrame continuation_frame2 =
      GenerateContinuationFrame("", /*stream_id=*/9u, /*end_headers=*/true);
  readContext->UpdateState(continuation_frame2, /*is_existing_stream=*/true);
  EXPECT_FALSE(readContext->IsWaitingForContinuationFrame());
}

TEST_P(ReadContextTest, NewHeaderFrameAfterContinuationSequence) {
  // Verifies that after a sequence of HEADERS and CONTINUATION frames,
  // processing of a new HEADERS frame resets the readContext state.
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/9u, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());
  EXPECT_EQ(readContext->GetStreamId(), 9u);

  const Http2ContinuationFrame continuation_frame1 =
      GenerateContinuationFrame("", /*stream_id=*/9u, /*end_headers=*/false);
  readContext->UpdateState(continuation_frame1, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());

  const Http2ContinuationFrame continuation_frame2 =
      GenerateContinuationFrame("", /*stream_id=*/9u, /*end_headers=*/true);
  readContext->UpdateState(continuation_frame2, /*is_existing_stream=*/true);
  EXPECT_FALSE(readContext->IsWaitingForContinuationFrame());

  const Http2HeaderFrame header_frame2 = GenerateHeaderFrame(
      "", /*stream_id=*/11u, /*end_headers=*/true, /*end_stream=*/true);
  readContext->UpdateState(header_frame2, /*is_existing_stream=*/true);
  EXPECT_FALSE(readContext->IsWaitingForContinuationFrame());
  EXPECT_EQ(readContext->GetStreamId(), 11u);
}

TEST_P(ReadContextTest, IncomingMetadataStatsSingleHeaderAndResetOnTake) {
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      kString1, /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);

  const grpc_transport_one_way_stats stats =
      readContext->TakeIncomingMetadataStats();
  EXPECT_EQ(stats.framing_bytes, kFrameHeaderSize);
  EXPECT_EQ(stats.data_bytes, 0u);
  EXPECT_EQ(stats.header_bytes, kString1.size());

  const grpc_transport_one_way_stats empty_stats =
      readContext->TakeIncomingMetadataStats();
  EXPECT_EQ(empty_stats.framing_bytes, 0u);
  EXPECT_EQ(empty_stats.data_bytes, 0u);
  EXPECT_EQ(empty_stats.header_bytes, 0u);
}

TEST_P(ReadContextTest, IncomingMetadataStatsAccumulatesContinuations) {
  const Http2HeaderFrame header_frame = GenerateHeaderFrame(
      kString1, /*stream_id=*/3u, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(header_frame, /*is_existing_stream=*/true);

  const Http2ContinuationFrame continuation_frame1 = GenerateContinuationFrame(
      kString2, /*stream_id=*/3u, /*end_headers=*/false);
  readContext->UpdateState(continuation_frame1, /*is_existing_stream=*/true);

  const Http2ContinuationFrame continuation_frame2 = GenerateContinuationFrame(
      kString3, /*stream_id=*/3u, /*end_headers=*/true);
  readContext->UpdateState(continuation_frame2, /*is_existing_stream=*/true);

  const grpc_transport_one_way_stats stats =
      readContext->TakeIncomingMetadataStats();
  EXPECT_EQ(stats.framing_bytes, 3u * kFrameHeaderSize);
  EXPECT_EQ(stats.data_bytes, 0u);
  EXPECT_EQ(stats.header_bytes,
            kString1.size() + kString2.size() + kString3.size());
}

TEST_P(ReadContextTest, IncomingMetadataStatsResetOnNewHeaderFrame) {
  const Http2HeaderFrame first_header = GenerateHeaderFrame(
      kString1, /*stream_id=*/5u, /*end_headers=*/true, /*end_stream=*/false);
  readContext->UpdateState(first_header, /*is_existing_stream=*/true);

  const Http2HeaderFrame second_header = GenerateHeaderFrame(
      kString3, /*stream_id=*/7u, /*end_headers=*/true, /*end_stream=*/false);
  readContext->UpdateState(second_header, /*is_existing_stream=*/true);

  const grpc_transport_one_way_stats stats =
      readContext->TakeIncomingMetadataStats();
  EXPECT_EQ(stats.framing_bytes, kFrameHeaderSize);
  EXPECT_EQ(stats.data_bytes, 0u);
  EXPECT_EQ(stats.header_bytes, kString3.size());
}

TEST_P(ReadContextTest, DidReceiveDuplicateMetadataChecks) {
  // Scenario 1: Initial metadata frame (end_stream=false)
  const Http2HeaderFrame header_initial = GenerateHeaderFrame(
      "", /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/false);
  readContext->UpdateState(header_initial, /*is_existing_stream=*/true);
  // If we haven't pushed initial metadata, it's not a duplicate.
  EXPECT_FALSE(readContext->DidReceiveDuplicateMetadata(
      /*did_receive_initial_metadata=*/false,
      /*did_receive_trailing_metadata=*/false));
  // If we have pushed initial metadata, it's a duplicate.
  EXPECT_TRUE(readContext->DidReceiveDuplicateMetadata(
      /*did_receive_initial_metadata=*/true,
      /*did_receive_trailing_metadata=*/false));

  // Scenario 2: Trailing metadata frame (end_stream=true)
  const Http2HeaderFrame header_trailing = GenerateHeaderFrame(
      "", /*stream_id=*/1u, /*end_headers=*/true, /*end_stream=*/true);
  readContext->UpdateState(header_trailing, /*is_existing_stream=*/true);
  // If we haven't pushed trailing metadata, it's not a duplicate.
  EXPECT_FALSE(readContext->DidReceiveDuplicateMetadata(
      /*did_receive_initial_metadata=*/true,
      /*did_receive_trailing_metadata=*/false));
  // If we have pushed trailing metadata, it's a duplicate.
  EXPECT_TRUE(readContext->DidReceiveDuplicateMetadata(
      /*did_receive_initial_metadata=*/true,
      /*did_receive_trailing_metadata=*/true));
}

TEST(GetPeerStringTest, GetPeerString) {
  util::testing::MockPromiseEndpoint mock_endpoint(1234);
  ReadContext readContext(
      /*max_new_streams_per_read_cycle=*/32u, mock_endpoint.promise_endpoint,
      /*is_client=*/true, GrpcErrors::kMaxSecurityFrameSize,
      /*ping_on_rst_stream_percent=*/0u, Http2TransportStats(ChannelArgs()));
  EXPECT_EQ(readContext.peer_string(),
            Slice::FromCopiedString("ipv4:127.0.0.1:1234"));

  // Default-constructed ResolvedAddress is empty and fails URI conversion.
  const grpc_event_engine::experimental::EventEngine::ResolvedAddress
      invalid_address;
  EXPECT_CALL(*mock_endpoint.endpoint, GetPeerAddress())
      .WillRepeatedly(::testing::ReturnRef(invalid_address));
  const ReadContext unknown_peer_context(
      /*max_new_streams_per_read_cycle=*/32u, mock_endpoint.promise_endpoint,
      /*is_client=*/true, GrpcErrors::kMaxSecurityFrameSize,
      /*ping_on_rst_stream_percent=*/0u, Http2TransportStats(ChannelArgs()));
  EXPECT_EQ(unknown_peer_context.peer_string(),
            Slice::FromCopiedString("unknown"));
}

TEST(GetLocalAddressStringTest, GetLocalAddressString) {
  util::testing::MockPromiseEndpoint mock_endpoint(1234, 5678);
  ReadContext readContext(
      /*max_new_streams_per_read_cycle=*/32u, mock_endpoint.promise_endpoint,
      /*is_client=*/true, GrpcErrors::kMaxSecurityFrameSize,
      /*ping_on_rst_stream_percent=*/0u, Http2TransportStats(ChannelArgs()));
  EXPECT_EQ(readContext.local_address_string(),
            Slice::FromCopiedString("ipv4:127.0.0.1:5678"));

  // Default-constructed ResolvedAddress is empty and fails URI conversion.
  const grpc_event_engine::experimental::EventEngine::ResolvedAddress
      invalid_address;
  EXPECT_CALL(*mock_endpoint.endpoint, GetLocalAddress())
      .WillRepeatedly(::testing::ReturnRef(invalid_address));
  const ReadContext unknown_local_context(
      /*max_new_streams_per_read_cycle=*/32u, mock_endpoint.promise_endpoint,
      /*is_client=*/true, GrpcErrors::kMaxSecurityFrameSize,
      /*ping_on_rst_stream_percent=*/0u, Http2TransportStats(ChannelArgs()));
  EXPECT_EQ(unknown_local_context.local_address_string(),
            Slice::FromCopiedString("unknown"));
}

TEST_P(ReadContextTest, PeerString) {
  EXPECT_EQ(readContext->peer_string(),
            Slice::FromCopiedString("ipv4:127.0.0.1:1234"));
}

TEST_P(ReadContextTest, LocalAddressString) {
  EXPECT_EQ(readContext->local_address_string(),
            Slice::FromCopiedString("ipv4:127.0.0.1:6148"));
}

TEST(ShouldSendPingOnRstStreamTest, AdequateRangeAndRandomness) {
  // Test 0% rate gives 0% true results.
  const uint32_t kNumTrials = 1000u;
  uint32_t true_count_0 = 0u;
  for (uint32_t i = 0u; i < kNumTrials; ++i) {
    if (ShouldSendPingOnRstStream(0u)) {
      true_count_0++;
    }
  }
  EXPECT_EQ(true_count_0, 0u);

  // Test 100% rate gives 100% true results.
  uint32_t true_count_100 = 0u;
  for (uint32_t i = 0u; i < kNumTrials; ++i) {
    if (ShouldSendPingOnRstStream(100u)) {
      true_count_100++;
    }
  }
  EXPECT_EQ(true_count_100, kNumTrials);

  // Test 50% rate gives approximately 50% true results.
  uint32_t true_count_50 = 0u;
  for (uint32_t i = 0u; i < kNumTrials; ++i) {
    if (ShouldSendPingOnRstStream(50u)) {
      true_count_50++;
    }
  }
  // This is a binomial distribution. Mean is 500.
  // One standard deviations is 15.8.
  // So this range is (200/15.8 = 12.7) standard deviations.
  // The probability of this failing is in the order of (10^-35)
  EXPECT_GE(true_count_50, 300u);
  EXPECT_LE(true_count_50, 700u);
}

TEST_P(ReadContextTest, MaxNewStreamsPausesReadLoop) {
  if (GetParam()) {
    // In gRPC, only a Client can initiate a Stream.
    // Only a gRPC server can receive a new incoming stream.
    // Hence this check is only for Servers.
    return;
  }
  Http2FrameHeader frame_header{
      /*length=*/0u,
      /*type=*/1u,  // HEADERS frame
      /*flags=*/4u,
      /*stream_id=*/0u,
  };

  // We send one less than the max number of streams per read cycle
  // Streams initiated by a client MUST use odd-numbered stream identifiers.
  for (uint32_t i = 1u; i < readContext->max_new_streams_per_read_cycle();
       ++i) {
    const uint32_t stream_id = (i * 2u) - 1u;
    const Http2HeaderFrame header_frame =
        GenerateHeaderFrame("",
                            /*stream_id=*/stream_id,
                            /*end_headers=*/true,
                            /*end_stream=*/false);
    frame_header.stream_id = stream_id;
    readContext->SetCurrentFrameHeader(frame_header);
    readContext->UpdateState(header_frame, /*is_existing_stream=*/false);
  }
  const uint32_t expected_bytes_per_frame =
      kFrameHeaderSize + frame_header.length;
  const uint32_t expected_total_frames =
      readContext->max_new_streams_per_read_cycle() - 1u;
  const uint32_t expected_total_bytes =
      expected_bytes_per_frame * expected_total_frames;

  // Verify that it is not paused yet along with the counters.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_total_bytes,
      /*expected_read_count=*/expected_total_frames,
      /*should_pause=*/false));

  // This new stream should trigger the pause.
  const uint32_t final_stream_id =
      (2u * readContext->max_new_streams_per_read_cycle()) - 1u;
  const Http2HeaderFrame final_header_frame =
      GenerateHeaderFrame("",
                          /*stream_id=*/final_stream_id,
                          /*end_headers=*/true,
                          /*end_stream=*/false);
  frame_header.stream_id = final_stream_id;
  readContext->SetCurrentFrameHeader(frame_header);
  readContext->UpdateState(final_header_frame, /*is_existing_stream=*/false);

  // SetPauseReadLoop() resets the counters and sets should_pause to true.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u,
      /*expected_read_count=*/0u,
      /*should_pause=*/true));
}

TEST_P(ReadContextTest, MaxInducedFramesPausesReadLoop) {
  // OnSettingsFrameReceived() increments induced frames independently of frame
  // type. Solely used to populate read counters for reset verification.
  Http2FrameHeader frame_header{
      /*length=*/0u,
      /*type=*/4u,  // Settings frame
      /*flags=*/0u,
      /*stream_id=*/0u,
  };

  // Pump the counter up to one less than the maximum limit.
  for (uint32_t i = 0u; i < GrpcErrors::kDefaultMaxPendingInducedFrames - 1u;
       ++i) {
    readContext->SetCurrentFrameHeader(frame_header);
    readContext->OnSettingsFrameReceived();
  }
  const uint32_t expected_bytes_per_frame =
      kFrameHeaderSize + frame_header.length;
  const uint32_t expected_total_frames =
      GrpcErrors::kDefaultMaxPendingInducedFrames - 1u;
  const uint32_t expected_total_bytes =
      expected_bytes_per_frame * expected_total_frames;

  // Verify the read loop is NOT paused yet along with the counters.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_total_bytes,
      /*expected_read_count=*/expected_total_frames,
      /*should_pause=*/false));

  // Receiving one more induced frame pushes the counter to the limit.
  // Use a PING frame here to verify that both SETTINGS and PING frames
  // increment the shared induced-frames counter and trigger the pause limit.
  frame_header.length = 8u;
  frame_header.type = 6u;  // PING frame
  readContext->SetCurrentFrameHeader(frame_header);
  readContext->OnPingFrameReceived();

  // The counts should reset upon entering the pause state.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u,
      /*expected_read_count=*/0u,
      /*should_pause=*/true));  //  Read loop is paused.
}

TEST_P(ReadContextTest, MaxResetStreamsPausesReadLoop) {
  Http2FrameHeader frame_header{
      /*length=*/4u,
      /*type=*/3u,  // RST_STREAM frame
      /*flags=*/0u,
      /*stream_id=*/0u,
  };

  // Pump the counter up to one less than the maximum limit.
  // Streams initiated by a client MUST use odd-numbered stream identifiers.
  for (uint32_t i = 1u; i < kCurrentCycleMaxResetStreams; ++i) {
    frame_header.stream_id = (i * 2u) - 1u;
    readContext->SetCurrentFrameHeader(frame_header);
    readContext->OnResetFrameReceived();
  }

  const uint32_t expected_bytes_per_frame =
      frame_header.length + kFrameHeaderSize;
  const uint32_t expected_total_frames = kCurrentCycleMaxResetStreams - 1u;
  const uint32_t expected_total_bytes =
      expected_bytes_per_frame * expected_total_frames;

  // Verify the read loop is NOT paused yet along with the counters.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_total_bytes,
      /*expected_read_count=*/expected_total_frames,
      /*should_pause=*/false));

  // Receiving one more RST_STREAM frame pushes the counter to the limit.
  frame_header.stream_id = (2u * kCurrentCycleMaxResetStreams) - 1u;
  readContext->SetCurrentFrameHeader(frame_header);
  readContext->OnResetFrameReceived();

  // Verify the read loop is paused and the counts are reset.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u,
      /*expected_read_count=*/0u,
      /*should_pause=*/true));
}

TEST_P(ReadContextTest, MaxFramesPerReadCyclePausesReadLoop) {
  const Http2FrameHeader frame_header{
      /*length=*/10u,  // Arbitrary payload length
      /*type=*/0u,     // DATA frame
      /*flags=*/0u,
      /*stream_id=*/1u,
  };

  // Pump the counter up to exactly one frame below the limit.
  for (uint32_t i = 0u; i < kMaxFramesReadPerReadCycle - 1u; ++i) {
    readContext->SetCurrentFrameHeader(frame_header);
  }

  const uint32_t expected_bytes_per_frame =
      kFrameHeaderSize + frame_header.length;
  const uint32_t expected_total_frames = kMaxFramesReadPerReadCycle - 1u;
  const uint32_t expected_total_bytes =
      expected_bytes_per_frame * expected_total_frames;

  // Verify the byte/frame counters are as expected, and the read loop is not
  // paused.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_total_bytes,
      /*expected_read_count=*/expected_total_frames,
      /*should_pause=*/false));
  EXPECT_EQ(readContext->GetCurrentFrameHeader(), frame_header);
  EXPECT_TRUE(readContext->MaybePauseReadLoop().ready());

  // Sending one more frame hits the limit and triggers SetPauseReadLoop()
  readContext->SetCurrentFrameHeader(frame_header);

  // The loop is paused, and counts are reset.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u,
      /*expected_read_count=*/0u,
      /*should_pause=*/true));
  // Resuming the read loop does not change the counters.
  readContext->ResumeReadLoopIfPaused();
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u,
      /*expected_read_count=*/0u,
      /*should_pause=*/false));
}

TEST_P(ReadContextTest, OnResetFrameEnqueuedIncrementsInducedFrames) {
  // 1. error_code == 0 should NOT increment the induced frames counter.
  for (uint32_t i = 0u; i < GrpcErrors::kDefaultMaxPendingInducedFrames + 10u;
       ++i) {
    readContext->OnResetFrameEnqueued(0u);
  }

  // Even though we enqueued more than the limit, the loop is not paused.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u,
      /*expected_read_count=*/0u,
      /*should_pause=*/false));

  // 2. error_code != 0 should increment the counter.
  // Pump the counter up to one less than the maximum limit.
  const Http2FrameHeader frame_header{
      /*length=*/0u,
      /*type=*/4u,  // Settings frame
      /*flags=*/0u,
      /*stream_id=*/0u,
  };
  for (uint32_t i = 0u; i < GrpcErrors::kDefaultMaxPendingInducedFrames - 1u;
       ++i) {
    readContext->SetCurrentFrameHeader(frame_header);
    readContext->OnResetFrameEnqueued(1u);
  }
  const uint32_t expected_bytes_per_frame =
      kFrameHeaderSize + frame_header.length;
  const uint32_t expected_total_frames =
      GrpcErrors::kDefaultMaxPendingInducedFrames - 1u;
  const uint32_t expected_total_bytes =
      expected_bytes_per_frame * expected_total_frames;

  // Verify the read loop is NOT paused yet along with the counters.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_total_bytes,
      /*expected_read_count=*/expected_total_frames,
      /*should_pause=*/false));

  // Enqueuing one more RST_STREAM frame pushes the counter to the limit and
  // triggers SetPauseReadLoop().
  readContext->OnResetFrameEnqueued(1u);

  // The limit is hit, the loop should pause and counts are reset.
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u,
      /*expected_read_count=*/0u,
      /*should_pause=*/true));
}

// If we try to test the increment of induced frames by testing the should_pause
// flag, we will hit the max reset frames in one cycle limit first.
// Hence checking the should_send_ping_on_rst_stream flag which proves the
// induced frames counter was incremented is a better way to test this.
TEST_P(ReadContextTest, ResetFrameTriggersPingBasedOnPercent) {
  // Ping on RST_STREAM DoS mitigation is only supported in servers.
  if (GetParam()) return;

  // Scenario 1: 100% chance to ping
  ReadContext context_100(
      /*max_new_streams_per_read_cycle=*/32u, mock_endpoint->promise_endpoint,
      /*is_client=*/false, GrpcErrors::kMaxSecurityFrameSize,
      /*ping_on_rst_stream_percent=*/100u, Http2TransportStats(ChannelArgs()));

  const Http2FrameHeader frame_header{
      /*length=*/0u,
      /*type=*/3u,  // RST_STREAM frame
      /*flags=*/0u,
      /*stream_id=*/1u,
  };
  context_100.SetCurrentFrameHeader(frame_header);

  // It MUST return true, meaning the ping is triggered and Induced Frames
  // increased
  EXPECT_TRUE(
      context_100.OnResetFrameReceived().should_send_ping_on_rst_stream);
  // While the ping is in flight, additional RST_STREAM frames must not trigger
  // another ping until the in-flight ping completes.
  context_100.SetPingOnRstStreamInProgress(true);
  EXPECT_FALSE(
      context_100.OnResetFrameReceived().should_send_ping_on_rst_stream);
  context_100.SetPingOnRstStreamInProgress(false);
  EXPECT_TRUE(
      context_100.OnResetFrameReceived().should_send_ping_on_rst_stream);

  // Scenario 2: 0% chance to ping
  ReadContext context_0(
      /*max_new_streams_per_read_cycle=*/32u, mock_endpoint->promise_endpoint,
      /*is_client=*/false, GrpcErrors::kMaxSecurityFrameSize,
      /*ping_on_rst_stream_percent=*/0u, Http2TransportStats(ChannelArgs()));

  context_0.SetCurrentFrameHeader(frame_header);

  // It MUST return false, meaning no ping is triggered and Induced Frames did
  // NOT increase
  EXPECT_FALSE(context_0.OnResetFrameReceived().should_send_ping_on_rst_stream);
}

// When corrupted buffered fragments are encountered, a connection error is
// returned, overriding the original status.
TEST_P(ReadContextTest, ParseAndDiscardHeadersCorruptedBufferedFragments) {
  // Generate a garbage header frame.
  // We set end_headers = false so the assembler keeps it buffered
  // and waits for a continuation frame.
  Http2HeaderFrame bad_header_frame =
      GenerateHeaderFrame("invalid_garbage_hpack_bytes", /*stream_id=*/5u,
                          /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(bad_header_frame, /*is_existing_stream=*/true);

  // Inject the garbage into the HeaderAssembler's internal state.
  // We set the stream ID first to satisfy the internal GRPC_DCHECK.
  readContext->header_assembler().SetStreamId(5u);
  Http2Status append_status =
      readContext->header_assembler().AppendFrame(bad_header_frame);

  EXPECT_TRUE(append_status.IsOk());

  // Append a mock continuation frame with end_headers = true to mark the
  // buffered fragments sequence complete.
  Http2ContinuationFrame continuation_frame =
      GenerateContinuationFrame("", 5u, /*end_headers=*/true);
  const Http2Status continuation_status =
      readContext->header_assembler().AppendFrame(continuation_frame);
  EXPECT_TRUE(continuation_status.IsOk());

  // By passing an empty buffer and is_end_headers = true
  SliceBuffer empty_buffer;
  Http2Status original_status = Http2Status::Ok();

  // Header Assembler will try to parse the corrupted buffered fragments first.
  Http2Status result = readContext->ParseAndDiscardHeaders(
      std::move(empty_buffer),
      /*is_end_headers=*/true, std::move(original_status),
      /*max_header_list_size_hard_limit=*/1024);

  // The result should be a connection error.
  EXPECT_FALSE(result.IsOk());
  EXPECT_EQ(result.GetType(), Http2Status::Http2ErrorType::kConnectionError);
}

TEST_P(ReadContextTest, ParseAndDiscardHeadersValidData) {
  readContext->set_soft_limit(12345u);
  EXPECT_EQ(readContext->soft_limit(), 12345u);
  readContext->SetMaxHeaderTableSize(1024u);
  EXPECT_EQ(readContext->parser().hpack_table()->max_bytes(), 1024u);

  SliceBuffer valid_hpack_buffer;
  // 0x82 is the HPACK indexed representation for ":method: GET"
  valid_hpack_buffer.Append(Slice::FromCopiedString("\x82"));

  Http2Status original_status = Http2Status::Ok();

  Http2Status result = readContext->ParseAndDiscardHeaders(
      std::move(valid_hpack_buffer),
      /*is_end_headers=*/true, std::move(original_status),
      /*max_header_list_size_hard_limit=*/1024);

  // It should parse successfully and return our original OK status.
  EXPECT_TRUE(result.IsOk());
}

TEST_P(ReadContextTest, ParseAndDiscardHeadersEmptyBuffer) {
  SliceBuffer empty_buffer;
  Http2Status original_status = Http2Status::Ok();

  Http2Status result = readContext->ParseAndDiscardHeaders(
      std::move(empty_buffer),
      /*is_end_headers=*/true, std::move(original_status),
      /*max_header_list_size_hard_limit=*/1024);

  // It should bypass parsing entirely and return the original OK status.
  EXPECT_TRUE(result.IsOk());
}

// Garbage HPACK data gives connection error.
TEST_P(ReadContextTest, ParseAndDiscardHeadersInvalidData) {
  SliceBuffer bad_buffer;
  bad_buffer.Append(Slice::FromCopiedString("invalid_garbage_hpack_bytes"));

  Http2Status original_status = Http2Status::Http2StreamError(
      Http2ErrorCode::kCancel, "Stream cancelled");

  Http2Status result = readContext->ParseAndDiscardHeaders(
      std::move(bad_buffer),
      /*is_end_headers=*/true, std::move(original_status),
      /*max_header_list_size_hard_limit=*/1024);

  // The parser failure MUST escalate to a fatal Connection Error,
  // overriding whatever the original_status was.
  EXPECT_FALSE(result.IsOk());
  EXPECT_EQ(result.GetType(), Http2Status::Http2ErrorType::kConnectionError);
}

TEST_P(ReadContextTest, ValidateHeaderSuccess) {
  const Http2FrameHeader frame_header{
      /*length=*/100u,
      /*type=*/1u,  // HEADERS frame
      /*flags=*/0u,
      /*stream_id=*/5u,
  };

  // Clients only receive frames on existing streams (<= last_stream_id),
  // whereas servers can accept new stream initiations (> last_stream_id) only
  // for HEADERS. Non-HEADERS (e.g., DATA) on an idle stream (> last_stream_id)
  // are protocol errors.
  uint32_t last_stream_id = GetParam() ? 5 : 0;

  // This frame is within limits and has a valid stream ID.
  Http2Status result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/16384, frame_header,
      /*last_stream_id=*/last_stream_id,
      /*is_first_settings_processed=*/true);

  EXPECT_TRUE(result.IsOk());
}

TEST_P(ReadContextTest, ValidateHeaderOversizedFrame) {
  const Http2FrameHeader frame_header{
      /*length=*/20000u,
      /*type=*/0u,  // DATA frame
      /*flags=*/0u,
      /*stream_id=*/5u,
  };

  Http2Status result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/16384, frame_header,
      /*last_stream_id=*/5u,
      /*is_first_settings_processed=*/true);

  // The validator should reject this with a Frame Size Error
  EXPECT_FALSE(result.IsOk());
  EXPECT_EQ(result.GetConnectionErrorCode(), Http2ErrorCode::kFrameSizeError);
}

TEST_P(ReadContextTest, ValidateHeaderExpectingContinuation) {
  // Put the ReadContext into a state where it is expecting
  // a CONTINUATION frame i.e. end_headers = false.
  Http2HeaderFrame initial_header_frame = GenerateHeaderFrame(
      "", /*stream_id=*/5, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(initial_header_frame, /*is_existing_stream=*/false);

  // Now try to validate a NEW HEADERS frame on stream 7.
  const Http2FrameHeader new_header{
      /*length=*/100u,
      /*type=*/1u,  // HEADERS frame
      /*flags=*/0u,
      /*stream_id=*/7u,
  };

  Http2Status result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/16384, new_header,
      /*last_stream_id=*/GetParam() ? 7 : 0,
      /*is_first_settings_processed=*/true);

  // It MUST fail because we are in the middle of a header block for stream 5.
  EXPECT_FALSE(result.IsOk());
  EXPECT_EQ(result.GetConnectionErrorCode(), Http2ErrorCode::kProtocolError);
}

TEST_P(ReadContextTest, ValidateHeaderUnexpectedContinuation) {
  const Http2FrameHeader header{
      /*length=*/100u,
      /*type=*/9u,  // CONTINUATION frame
      /*flags=*/0u,
      /*stream_id=*/5u,
  };

  // Notice we did NOT call UpdateState() first.
  // ReadContext is NOT expecting a continuation frame.
  Http2Status result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/16384, header,
      /*last_stream_id=*/GetParam() ? 5 : 0,
      /*is_first_settings_processed=*/true);

  // The validator must reject this because no header block was started.
  EXPECT_FALSE(result.IsOk());
  EXPECT_EQ(result.GetConnectionErrorCode(), Http2ErrorCode::kProtocolError);
}

TEST_P(ReadContextTest, ValidateHeaderContinuationForWrongStream) {
  // Put the context into a state expecting a CONTINUATION for Stream 5.
  Http2HeaderFrame initial_header_frame =
      GenerateHeaderFrame("",
                          /*stream_id=*/5,
                          /*end_headers=*/false,
                          /*end_stream=*/false);
  readContext->UpdateState(initial_header_frame, /*is_existing_stream=*/false);

  // The peer now sends a CONTINUATION frame, but for Stream 7.
  const Http2FrameHeader new_header{
      /*length=*/100u,
      /*type=*/9u,  // CONTINUATION frame
      /*flags=*/0u,
      /*stream_id=*/7u,
  };

  Http2Status result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/16384, new_header,
      // Simulates stream 7 started for client; so that it doesn't reject based
      // on stream ID > last_stream_id. For server stream ID can be more than
      // last_stream_id.
      /*last_stream_id=*/GetParam() ? 7u : 0u,
      /*is_first_settings_processed=*/true);

  // The validator must reject this because the stream IDs don't match.
  EXPECT_FALSE(result.IsOk());
  EXPECT_EQ(result.GetConnectionErrorCode(), Http2ErrorCode::kProtocolError);
}

TEST_P(ReadContextTest, DiscardingIncomingStream) {
  // Verifies that incoming stream discarding defaults to false and reflects
  // updates via SetIsDiscardingIncomingStream.
  EXPECT_FALSE(readContext->IsDiscardingIncomingStream());
  readContext->SetIsDiscardingIncomingStream(true);
  EXPECT_TRUE(readContext->IsDiscardingIncomingStream());
  readContext->SetIsDiscardingIncomingStream(false);
  EXPECT_FALSE(readContext->IsDiscardingIncomingStream());
}

TEST_P(ReadContextTest, IncomingStreamLimitBeforeSettingsAck) {
  // Verifies that before the first SETTINGS ACK is received, only the
  // configured number of incoming streams is accepted, further streams are
  // rejected with ENHANCE_YOUR_CALM, and receiving SETTINGS ACK lifts the
  // limit. Applies only to servers.
  if (GetParam()) return;
  readContext->SetNumIncomingStreamsBeforeSettingsAck(/*limit=*/1u);

  // One incoming stream fits within the limit.
  EXPECT_TRUE(
      readContext->ValidateIncomingStreamBeforeSettingsAck(/*stream_id=*/1u)
          .IsOk());
  readContext->ConsumeIncomingStreamBeforeSettingsAck();

  // The second incoming stream exceeds the limit and is rejected.
  const Http2Status status =
      readContext->ValidateIncomingStreamBeforeSettingsAck(/*stream_id=*/3u);
  EXPECT_EQ(status.GetType(), Http2Status::Http2ErrorType::kStreamError);
  EXPECT_EQ(status.GetStreamErrorCode(), Http2ErrorCode::kEnhanceYourCalm);
  EXPECT_EQ(status.GetAbslStreamError().message(),
            GrpcErrors::kRejectStreamBeforeSettingsAck);
  readContext->ConsumeIncomingStreamBeforeSettingsAck();
  EXPECT_FALSE(
      readContext->ValidateIncomingStreamBeforeSettingsAck(/*stream_id=*/3u)
          .IsOk());

  // Receiving the first SETTINGS ACK removes the limit permanently.
  readContext->OnSettingsAckReceived();
  EXPECT_TRUE(readContext->HasReceivedSettingsAck());
  readContext->ConsumeIncomingStreamBeforeSettingsAck();
  readContext->SetNumIncomingStreamsBeforeSettingsAck(/*limit=*/0u);
  EXPECT_TRUE(
      readContext->ValidateIncomingStreamBeforeSettingsAck(/*stream_id=*/5u)
          .IsOk());
}

TEST_P(ReadContextTest, ZeroLengthContinuationFrameLimit) {
  // Verifies ReadContext tracks zero-length CONTINUATION frames across
  // ValidateHeader calls and rejects the kMaxNoopContinuationFrames-th
  // zero-length CONTINUATION frame without END_HEADERS with ENHANCE_YOUR_CALM.
  constexpr uint32_t kMaxFrameSize = 16384u;
  constexpr uint8_t kContinuationFrameType = 9u;
  constexpr uint8_t kEndHeadersFlag = 4u;

  // Step 1: Start a header block on stream 1 and send the maximum allowed
  // zero-length CONTINUATION frames without END_HEADERS plus one non-empty
  // CONTINUATION frame.
  const Http2HeaderFrame stream1_headers = GenerateHeaderFrame(
      "", /*stream_id=*/1u, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(stream1_headers, /*is_existing_stream=*/false);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());

  const Http2FrameHeader stream1_empty_cont{
      /*length=*/0u, kContinuationFrameType, /*flags=*/0u, /*stream_id=*/1u};
  const Http2FrameHeader stream1_non_empty_cont{
      /*length=*/10u, kContinuationFrameType, /*flags=*/0u, /*stream_id=*/1u};
  const Http2ContinuationFrame stream1_cont_frame =
      GenerateContinuationFrame("", /*stream_id=*/1u, /*end_headers=*/false);
  for (uint16_t i = 0u; i < kMaxNoopContinuationFrames - 1u; ++i) {
    EXPECT_TRUE(readContext
                    ->ValidateHeader(kMaxFrameSize, stream1_empty_cont,
                                     /*last_stream_id=*/1u,
                                     /*is_first_settings_processed=*/true)
                    .IsOk());
    readContext->UpdateState(stream1_cont_frame, /*is_existing_stream=*/true);
  }
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());
  EXPECT_TRUE(readContext
                  ->ValidateHeader(kMaxFrameSize, stream1_non_empty_cont,
                                   /*last_stream_id=*/1u,
                                   /*is_first_settings_processed=*/true)
                  .IsOk());
  readContext->UpdateState(stream1_cont_frame, /*is_existing_stream=*/true);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());

  // Step 2: End stream 1's header block with a zero-length CONTINUATION frame
  // with END_HEADERS set. ValidateHeader must accept it, and UpdateState must
  // reset the zero-length CONTINUATION counter.
  const Http2FrameHeader stream1_end_cont{/*length=*/0u, kContinuationFrameType,
                                          /*flags=*/kEndHeadersFlag,
                                          /*stream_id=*/1u};
  EXPECT_TRUE(readContext
                  ->ValidateHeader(kMaxFrameSize, stream1_end_cont,
                                   /*last_stream_id=*/1u,
                                   /*is_first_settings_processed=*/true)
                  .IsOk());
  const Http2ContinuationFrame stream1_final_frame =
      GenerateContinuationFrame("", /*stream_id=*/1u, /*end_headers=*/true);
  readContext->UpdateState(stream1_final_frame, /*is_existing_stream=*/true);
  EXPECT_FALSE(readContext->IsWaitingForContinuationFrame());

  // Step 3: Start a second header block on stream 3. Because the counter was
  // reset in Step 2, kMaxNoopContinuationFrames - 1 zero-length CONTINUATION
  // frames without END_HEADERS must succeed again.
  const Http2HeaderFrame stream3_headers = GenerateHeaderFrame(
      "", /*stream_id=*/3u, /*end_headers=*/false, /*end_stream=*/false);
  readContext->UpdateState(stream3_headers, /*is_existing_stream=*/false);
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());

  const Http2FrameHeader stream3_empty_cont{
      /*length=*/0u, kContinuationFrameType, /*flags=*/0u, /*stream_id=*/3u};
  const Http2ContinuationFrame stream3_cont_frame =
      GenerateContinuationFrame("", /*stream_id=*/3u, /*end_headers=*/false);
  for (uint16_t i = 0u; i < kMaxNoopContinuationFrames - 1u; ++i) {
    EXPECT_TRUE(readContext
                    ->ValidateHeader(kMaxFrameSize, stream3_empty_cont,
                                     /*last_stream_id=*/3u,
                                     /*is_first_settings_processed=*/true)
                    .IsOk());
    readContext->UpdateState(stream3_cont_frame, /*is_existing_stream=*/true);
  }
  EXPECT_TRUE(readContext->IsWaitingForContinuationFrame());

  // Step 4: A read cycle boundary (e.g. a completed write cycle resuming the
  // read loop) resets the per-read-cycle counters but must not reset the
  // zero-length CONTINUATION counter.
  readContext->ResumeReadLoopIfPaused();

  // Step 5: The kMaxNoopContinuationFrames-th zero-length CONTINUATION frame
  // without END_HEADERS must fail with ENHANCE_YOUR_CALM.
  const Http2Status status = readContext->ValidateHeader(
      kMaxFrameSize, stream3_empty_cont, /*last_stream_id=*/3u,
      /*is_first_settings_processed=*/true);
  EXPECT_EQ(status.GetType(), Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(status.GetConnectionErrorCode(), Http2ErrorCode::kEnhanceYourCalm);
  EXPECT_EQ(status.GetAbslConnectionError().message(),
            GrpcErrors::kTooManyZeroLengthContinuationFrames);
}

///////////////////////////////////////////////////////////////////////////////
// Security Frames Limit Testing.

TEST_P(ReadContextTest, ValidateHeaderMaxSecurityFramesPerReadCycle) {
  // Up to kCurrentCycleMaxSecurityFrames SECURITY frames (mixing empty and
  // non-empty payloads) are allowed in a single read cycle.
  Http2FrameHeader security_header{
      /*length=*/0u,
      /*type=*/kSecurityFrameType,
      /*flags=*/0u,
      /*stream_id=*/0u,
  };

  uint64_t expected_bytes_read = 0u;
  for (uint32_t i = 0u; i < kCurrentCycleMaxSecurityFrames; ++i) {
    security_header.length = (i % 2u == 0u) ? 0u : 32u;
    const Http2Status result = readContext->ValidateHeader(
        /*max_frame_size_setting=*/16384u, security_header,
        /*last_stream_id=*/0u, /*is_first_settings_processed=*/true);
    EXPECT_TRUE(result.IsOk());
    readContext->SetCurrentFrameHeader(security_header);
    expected_bytes_read += kFrameHeaderSize + security_header.length;
  }
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_bytes_read,
      /*expected_read_count=*/kCurrentCycleMaxSecurityFrames,
      /*should_pause=*/false,
      /*expected_security_frames=*/kCurrentCycleMaxSecurityFrames));

  // The next SECURITY frame in the same read cycle must trigger an
  // ENHANCE_YOUR_CALM connection error.
  security_header.length = 0u;
  const Http2Status overflow_result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/16384u, security_header,
      /*last_stream_id=*/0u, /*is_first_settings_processed=*/true);
  EXPECT_FALSE(overflow_result.IsOk());
  EXPECT_EQ(overflow_result.GetType(),
            Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(overflow_result.GetConnectionErrorCode(),
            Http2ErrorCode::kEnhanceYourCalm);
  EXPECT_EQ(overflow_result.GetAbslConnectionError().message(),
            GrpcErrors::kTooManySecurityFrames);
}

TEST_P(ReadContextTest, ValidateHeaderSecurityFramesResetAcrossReadCycles) {
  // Verifies that both SetPauseReadLoop() and ResumeReadLoopIfPaused() reset
  // the per-read-cycle SECURITY frame counter, allowing full quotas in
  // subsequent cycles until a single cycle exceeds the limit.
  const Http2FrameHeader security_header{
      /*length=*/16u,
      /*type=*/kSecurityFrameType,
      /*flags=*/0u,
      /*stream_id=*/0u,
  };
  const uint64_t expected_cycle_bytes =
      (kFrameHeaderSize + security_header.length) *
      kCurrentCycleMaxSecurityFrames;

  // Consume the full security frame quota.
  for (uint32_t i = 0u; i < kCurrentCycleMaxSecurityFrames; ++i) {
    EXPECT_TRUE(readContext
                    ->ValidateHeader(/*max_frame_size_setting=*/16384u,
                                     security_header, /*last_stream_id=*/0u,
                                     /*is_first_settings_processed=*/true)
                    .IsOk());
    readContext->SetCurrentFrameHeader(security_header);
  }
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_cycle_bytes,
      /*expected_read_count=*/kCurrentCycleMaxSecurityFrames,
      /*should_pause=*/false,
      /*expected_security_frames=*/kCurrentCycleMaxSecurityFrames));

  // Resuming the read loop (e.g., when a write cycle completes) resets the
  // counter so another full quota succeeds.
  readContext->ResumeReadLoopIfPaused();
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u, /*expected_read_count=*/0u,
      /*should_pause=*/false, /*expected_security_frames=*/0u));
  for (uint32_t i = 0u; i < kCurrentCycleMaxSecurityFrames; ++i) {
    EXPECT_TRUE(readContext
                    ->ValidateHeader(/*max_frame_size_setting=*/16384u,
                                     security_header, /*last_stream_id=*/0u,
                                     /*is_first_settings_processed=*/true)
                    .IsOk());
    readContext->SetCurrentFrameHeader(security_header);
  }
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_cycle_bytes,
      /*expected_read_count=*/kCurrentCycleMaxSecurityFrames,
      /*should_pause=*/false,
      /*expected_security_frames=*/kCurrentCycleMaxSecurityFrames));

  // Pausing the read loop (e.g., due to other read-cycle thresholds)
  // resets the counter so another full quota succeeds once resumed.
  for (uint32_t i = 0u; i < GrpcErrors::kDefaultMaxPendingInducedFrames; ++i) {
    readContext->OnPingFrameReceived();
  }
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u, /*expected_read_count=*/0u,
      /*should_pause=*/true, /*expected_security_frames=*/0u));
  readContext->ResumeReadLoopIfPaused();
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/0u, /*expected_read_count=*/0u,
      /*should_pause=*/false, /*expected_security_frames=*/0u));
  for (uint32_t i = 0u; i < kCurrentCycleMaxSecurityFrames; ++i) {
    EXPECT_TRUE(readContext
                    ->ValidateHeader(/*max_frame_size_setting=*/16384u,
                                     security_header, /*last_stream_id=*/0u,
                                     /*is_first_settings_processed=*/true)
                    .IsOk());
    readContext->SetCurrentFrameHeader(security_header);
  }
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_cycle_bytes,
      /*expected_read_count=*/kCurrentCycleMaxSecurityFrames,
      /*should_pause=*/false,
      /*expected_security_frames=*/kCurrentCycleMaxSecurityFrames));

  // The next SECURITY frame in the same read cycle must trigger an
  // ENHANCE_YOUR_CALM connection error.
  const Http2Status overflow_result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/16384u, security_header,
      /*last_stream_id=*/0u, /*is_first_settings_processed=*/true);
  EXPECT_FALSE(overflow_result.IsOk());
  EXPECT_EQ(overflow_result.GetType(),
            Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(overflow_result.GetConnectionErrorCode(),
            Http2ErrorCode::kEnhanceYourCalm);
  EXPECT_EQ(overflow_result.GetAbslConnectionError().message(),
            GrpcErrors::kTooManySecurityFrames);
}

TEST_P(ReadContextTest, ValidateHeaderSecurityFrameBeforeFirstSettings) {
  // Receiving a SECURITY frame before the first SETTINGS frame is processed
  // must fail with a PROTOCOL_ERROR connection error.
  const Http2FrameHeader security_header{
      /*length=*/0u,
      /*type=*/kSecurityFrameType,
      /*flags=*/0u,
      /*stream_id=*/0u,
  };

  const Http2Status pre_settings_result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/16384u, security_header,
      /*last_stream_id=*/0u, /*is_first_settings_processed=*/false);
  EXPECT_FALSE(pre_settings_result.IsOk());
  EXPECT_EQ(pre_settings_result.GetType(),
            Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(pre_settings_result.GetConnectionErrorCode(),
            Http2ErrorCode::kProtocolError);
}

TEST_P(ReadContextTest, ValidateHeaderOversizedSecurityFrameAtLimit) {
  // Verifies that size validation runs before the count limit on security
  // frames. After consuming the full per-read-cycle SECURITY frame quota,
  // an oversized next SECURITY frame must fail with FRAME_SIZE_ERROR
  // rather than ENHANCE_YOUR_CALM.
  const Http2FrameHeader security_header{
      /*length=*/0u,
      /*type=*/kSecurityFrameType,
      /*flags=*/0u,
      /*stream_id=*/0u,
  };
  const uint64_t expected_cycle_bytes =
      (kFrameHeaderSize + security_header.length) *
      kCurrentCycleMaxSecurityFrames;

  for (uint32_t i = 0u; i < kCurrentCycleMaxSecurityFrames; ++i) {
    EXPECT_TRUE(readContext
                    ->ValidateHeader(/*max_frame_size_setting=*/65535u,
                                     security_header, /*last_stream_id=*/0u,
                                     /*is_first_settings_processed=*/true)
                    .IsOk());
    readContext->SetCurrentFrameHeader(security_header);
  }
  EXPECT_TRUE(readContext->TestOnlyCheckCounters(
      /*expected_bytes_read=*/expected_cycle_bytes,
      /*expected_read_count=*/kCurrentCycleMaxSecurityFrames,
      /*should_pause=*/false,
      /*expected_security_frames=*/kCurrentCycleMaxSecurityFrames));

  const Http2FrameHeader oversized_security_header{
      /*length=*/GrpcErrors::kMaxSecurityFrameSize + 1u,
      /*type=*/kSecurityFrameType,
      /*flags=*/0u,
      /*stream_id=*/0u,
  };
  const Http2Status oversized_result = readContext->ValidateHeader(
      /*max_frame_size_setting=*/65535u, oversized_security_header,
      /*last_stream_id=*/0u, /*is_first_settings_processed=*/true);
  EXPECT_FALSE(oversized_result.IsOk());
  EXPECT_EQ(oversized_result.GetType(),
            Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(oversized_result.GetConnectionErrorCode(),
            Http2ErrorCode::kFrameSizeError);
}

INSTANTIATE_TEST_SUITE_P(ReadContext, ReadContextTest, ::testing::Bool());

}  // namespace testing
}  // namespace http2
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

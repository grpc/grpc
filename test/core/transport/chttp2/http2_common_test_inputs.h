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

#ifndef GRPC_TEST_CORE_TRANSPORT_CHTTP2_HTTP2_COMMON_TEST_INPUTS_H
#define GRPC_TEST_CORE_TRANSPORT_CHTTP2_HTTP2_COMMON_TEST_INPUTS_H

#include <grpc/grpc.h>
#include <grpc/slice.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/time.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/message.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/transport/call_final_info.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/histogram_view.h"
#include "src/core/telemetry/stats_data.h"
#include "src/core/telemetry/tcp_tracer.h"
#include "src/core/util/ref_counted_string.h"
#include "test/core/test_util/postmortem.h"
#include "test/core/transport/chttp2/http2_frame_test_helper.h"
#include "test/core/transport/util/transport_test.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace http2 {
namespace testing {

constexpr absl::string_view kStr1024 =
    "1000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "2000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "3000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "4000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "5000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "6000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "7000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "8000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "1000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "2000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "3000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "4000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "5000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "6000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "7000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 "
    "8000001 0000002 0000003 0000004 0000005 0000006 0000007 0000008 ";

// Encoded string of header ":path: /demo.Service/Step".
const std::vector<uint8_t> kPathDemoServiceStep = {
    0x40, 0x05, 0x3a, 0x70, 0x61, 0x74, 0x68, 0x12, 0x2f,
    0x64, 0x65, 0x6d, 0x6f, 0x2e, 0x53, 0x65, 0x72, 0x76,
    0x69, 0x63, 0x65, 0x2f, 0x53, 0x74, 0x65, 0x70};

// Encoded string of header ":path: /demo.Service/Step2".
const std::vector<uint8_t> kPathDemoServiceStep2 = {
    0x40, 0x05, 0x3a, 0x70, 0x61, 0x74, 0x68, 0x13, 0x2f,
    0x64, 0x65, 0x6d, 0x6f, 0x2e, 0x53, 0x65, 0x72, 0x76,
    0x69, 0x63, 0x65, 0x2f, 0x53, 0x74, 0x65, 0x70, 0x32};

// Encoded string of header ":path: /demo.Service/Step3".
const std::vector<uint8_t> kPathDemoServiceStep3 = {
    0x40, 0x05, 0x3a, 0x70, 0x61, 0x74, 0x68, 0x13, 0x2f,
    0x64, 0x65, 0x6d, 0x6f, 0x2e, 0x53, 0x65, 0x72, 0x76,
    0x69, 0x63, 0x65, 0x2f, 0x53, 0x74, 0x65, 0x70, 0x33};

constexpr absl::string_view kString1 = "One Hello World!";
constexpr absl::string_view kString2 = "Two Hello World!";
constexpr absl::string_view kString3 = "Three Hello World!";

constexpr uint8_t kFlags0 = 0;
constexpr uint8_t kFlags5 = 5;

// Returns all Http2ErrorCode values EXCEPT kNoError
// This is because we want to test only invalid cases.
inline std::vector<Http2ErrorCode> GetErrorCodes() {
  std::vector<Http2ErrorCode> codes;
  // codes.push_back(Http2ErrorCode::kNoError);
  codes.push_back(Http2ErrorCode::kProtocolError);
  codes.push_back(Http2ErrorCode::kInternalError);
  codes.push_back(Http2ErrorCode::kFlowControlError);
  codes.push_back(Http2ErrorCode::kSettingsTimeout);
  codes.push_back(Http2ErrorCode::kStreamClosed);
  codes.push_back(Http2ErrorCode::kFrameSizeError);
  codes.push_back(Http2ErrorCode::kRefusedStream);
  codes.push_back(Http2ErrorCode::kCancel);
  codes.push_back(Http2ErrorCode::kCompressionError);
  codes.push_back(Http2ErrorCode::kConnectError);
  codes.push_back(Http2ErrorCode::kEnhanceYourCalm);
  codes.push_back(Http2ErrorCode::kInadequateSecurity);
  return codes;
}

// Returns a small subset of available absl::StatusCode values.
// These are the values that we expect to use in the HTTP2 transport.
inline std::vector<absl::StatusCode> FewAbslErrorCodes() {
  std::vector<absl::StatusCode> codes;
  codes.push_back(absl::StatusCode::kCancelled);
  codes.push_back(absl::StatusCode::kInvalidArgument);
  codes.push_back(absl::StatusCode::kInternal);
  return codes;
}

// Helper function to append Header and Continuation frames to the expected
// frames vector based on max_frame_length. The encoded_data is the byte array
// representation of the encoded metadata.
inline void GetExpectedHeaderAndContinuationFrames(
    const uint32_t max_frame_length, std::vector<Http2Frame>& expected_frames,
    const std::vector<uint8_t>& encoded_data, const bool end_stream) {
  DCHECK_LE(encoded_data.size(), std::numeric_limits<uint32_t>::max());
  SliceBuffer encoded_metadata(
      Slice::FromCopiedBuffer(encoded_data.data(), encoded_data.size()));

  if (encoded_metadata.Length() > 0) {
    uint32_t frame_length = std::min(
        static_cast<uint32_t>(encoded_metadata.Length()), max_frame_length);
    SliceBuffer payload;
    encoded_metadata.MoveFirstNBytesIntoSliceBuffer(frame_length, payload);
    bool end_headers = (encoded_metadata.Length() == 0);

    expected_frames.emplace_back(Http2HeaderFrame{/*stream_id=*/1, end_headers,
                                                  /*end_stream=*/end_stream,
                                                  /*payload=*/
                                                  std::move(payload)});

    while (encoded_metadata.Length() > 0) {
      uint32_t frame_length = std::min(
          static_cast<uint32_t>(encoded_metadata.Length()), max_frame_length);
      SliceBuffer payload;
      encoded_metadata.MoveFirstNBytesIntoSliceBuffer(frame_length, payload);
      bool end_headers = (encoded_metadata.Length() == 0);
      expected_frames.emplace_back(Http2ContinuationFrame{/*stream_id=*/1,
                                                          end_headers,
                                                          /*payload=*/
                                                          std::move(payload)});
    }
  }
}

inline Http2HeaderFrame GenerateHeaderFrame(absl::string_view str,
                                            const uint32_t stream_id,
                                            const bool end_headers,
                                            const bool end_stream) {
  SliceBuffer buffer;
  buffer.Append(Slice::FromCopiedString(str));
  return Http2HeaderFrame{stream_id, end_headers, end_stream,
                          std::move(buffer)};
}

inline Http2ContinuationFrame GenerateContinuationFrame(
    absl::string_view str, const uint32_t stream_id, const bool end_headers) {
  SliceBuffer buffer;
  buffer.Append(Slice::FromCopiedString(str));
  return Http2ContinuationFrame{stream_id, end_headers, std::move(buffer)};
}

///////////////////////////////////////////////////////////////////////////////
// Frame level assertions
//
// Parses `buffer` into the sequence of HTTP/2 frames that it holds.
//
// `buffer` is consumed. This is intended for use inside a ThenExpectWrite or
// ThenPerformRead callback, where the framework discards the buffer once the
// callback returns.
//
// On a malformed or truncated buffer this reports a test failure and returns
// the frames parsed so far, so that EXPECT_THAT still produces a useful diff.
inline std::vector<Http2Frame> ParseFrames(SliceBuffer& buffer) {
  std::vector<Http2Frame> frames;
  while (buffer.Length() > 0) {
    if (buffer.Length() < kFrameHeaderSize) {
      ADD_FAILURE() << "Truncated HTTP/2 frame header. Expected at least "
                    << static_cast<int>(kFrameHeaderSize) << " bytes, found "
                    << buffer.Length();
      break;
    }
    uint8_t header_bytes[kFrameHeaderSize];
    buffer.MoveFirstNBytesIntoBuffer(kFrameHeaderSize, header_bytes);
    const Http2FrameHeader header = Http2FrameHeader::Parse(header_bytes);
    if (buffer.Length() < header.length) {
      ADD_FAILURE() << "Truncated HTTP/2 frame payload for "
                    << header.ToString() << ". Found only " << buffer.Length()
                    << " bytes";
      break;
    }
    SliceBuffer payload;
    buffer.MoveFirstNBytesIntoSliceBuffer(header.length, payload);
    http2::ValueOrHttp2Status<Http2Frame> frame =
        ParseFramePayload(header, std::move(payload));
    if (!frame.IsOk()) {
      ADD_FAILURE() << "Failed to parse " << header.ToString() << " : "
                    << frame.DebugString();
      break;
    }
    frames.emplace_back(std::move(frame.value()));
  }
  return frames;
}

// Matchers over the Http2Frame variant.
//
// Only add a matcher for a frame type that has a field a test cannot
// reasonably predict. WINDOW_UPDATE has one (the increment is a flow control
// accounting artifact) and PING has one (the opaque id is generated by the
// transport). Every other frame type is fully determined by the test, so
// assert on it with the frame's own operator==, for example
// ::testing::VariantWith<Http2RstStreamFrame>(expected_frame).

inline ::testing::Matcher<const Http2Frame&> IsWindowUpdateFrame(
    ::testing::Matcher<uint32_t> stream_id,
    ::testing::Matcher<uint32_t> increment = ::testing::_) {
  return ::testing::VariantWith<Http2WindowUpdateFrame>(::testing::AllOf(
      ::testing::Field("stream_id", &Http2WindowUpdateFrame::stream_id,
                       stream_id),
      ::testing::Field("increment", &Http2WindowUpdateFrame::increment,
                       increment)));
}

inline ::testing::Matcher<const Http2Frame&> IsPingFrame(
    ::testing::Matcher<bool> ack,
    ::testing::Matcher<uint64_t> opaque = ::testing::_) {
  return ::testing::VariantWith<Http2PingFrame>(::testing::AllOf(
      ::testing::Field("ack", &Http2PingFrame::ack, ack),
      ::testing::Field("opaque", &Http2PingFrame::opaque, opaque)));
}

// Helper class to capture snapshots of Http2GlobalStats, calculate diffs, and
// validate counter and histogram bucket/total counts across tests.
class Http2GlobalStatsTestHelper {
 public:
  Http2GlobalStatsTestHelper() : before_(http2_global_stats().Collect()) {}

  Http2GlobalStatsTestHelper(const Http2GlobalStatsTestHelper&) = delete;
  Http2GlobalStatsTestHelper& operator=(const Http2GlobalStatsTestHelper&) =
      delete;
  Http2GlobalStatsTestHelper(Http2GlobalStatsTestHelper&&) = delete;
  Http2GlobalStatsTestHelper& operator=(Http2GlobalStatsTestHelper&&) = delete;

  // Counter validation methods.
  void ExpectWritesBegun(const uint64_t expected_count) const {
    ExpectCounterDiff(Http2GlobalStats::Counter::kHttp2WritesBegun,
                      expected_count);
  }

  void ExpectSettingsWrites(const uint64_t expected_count) const {
    ExpectCounterDiff(Http2GlobalStats::Counter::kHttp2SettingsWrites,
                      expected_count);
  }

  void ExpectPingsSent(const uint64_t expected_count) const {
    ExpectCounterDiff(Http2GlobalStats::Counter::kHttp2PingsSent,
                      expected_count);
  }

  void ExpectTransportStalls(const uint64_t expected_count) const {
    ExpectCounterDiff(Http2GlobalStats::Counter::kHttp2TransportStalls,
                      expected_count);
  }

  void ExpectStreamStalls(const uint64_t expected_count) const {
    ExpectCounterDiff(Http2GlobalStats::Counter::kHttp2StreamStalls,
                      expected_count);
  }

  // Histogram bucket count validation methods.
  void ExpectReadDataFrameSize(const int value,
                               const uint64_t expected_count) const {
    ExpectHistogramBucketCountDiff(
        Http2GlobalStats::Histogram::kHttp2ReadDataFrameSize, value,
        expected_count);
  }

  void ExpectSendMessageSize(const int value,
                             const uint64_t expected_count) const {
    ExpectHistogramBucketCountDiff(
        Http2GlobalStats::Histogram::kHttp2SendMessageSize, value,
        expected_count);
  }

  void ExpectWriteDataFrameSize(const int value,
                                const uint64_t expected_count) const {
    ExpectHistogramBucketCountDiff(
        Http2GlobalStats::Histogram::kHttp2WriteDataFrameSize, value,
        expected_count);
  }

  void ExpectWriteTargetSize(const int value,
                             const uint64_t expected_count) const {
    ExpectHistogramBucketCountDiff(
        Http2GlobalStats::Histogram::kHttp2WriteTargetSize, value,
        expected_count);
  }

  void ExpectTransportRemoteWindowUpdate(const int value,
                                         const uint64_t expected_count) const {
    ExpectHistogramBucketCountDiff(
        Http2GlobalStats::Histogram::kHttp2TransportRemoteWindowUpdate, value,
        expected_count);
  }

  void ExpectStreamRemoteWindowUpdate(const int value,
                                      const uint64_t expected_count) const {
    ExpectHistogramBucketCountDiff(
        Http2GlobalStats::Histogram::kHttp2StreamRemoteWindowUpdate, value,
        expected_count);
  }

  // Histogram total sample count validation methods.
  void ExpectWriteDataFrameSizeTotalCount(const double expected_count) const {
    ExpectHistogramTotalCountDiff(
        Http2GlobalStats::Histogram::kHttp2WriteDataFrameSize, expected_count);
  }

  void ExpectTransportWindowUpdatePeriodTotalCount(
      const double expected_count) const {
    ExpectHistogramTotalCountDiff(
        Http2GlobalStats::Histogram::kHttp2TransportWindowUpdatePeriod,
        expected_count);
  }

  void ExpectStreamRemoteWindowUpdateTotalCount(
      const double expected_count) const {
    ExpectHistogramTotalCountDiff(
        Http2GlobalStats::Histogram::kHttp2StreamRemoteWindowUpdate,
        expected_count);
  }

  void ExpectStreamWindowUpdatePeriodTotalCount(
      const double expected_count) const {
    ExpectHistogramTotalCountDiff(
        Http2GlobalStats::Histogram::kHttp2StreamWindowUpdatePeriod,
        expected_count);
  }

 private:
  std::unique_ptr<Http2GlobalStats> GetDiff() const {
    return http2_global_stats().Collect()->Diff(*before_);
  }

  uint64_t GetCounterDiff(const Http2GlobalStats::Counter counter) const {
    const std::unique_ptr<Http2GlobalStats> diff = GetDiff();
    return diff->counters[static_cast<int>(counter)];
  }

  uint64_t GetHistogramBucketCountDiff(
      const Http2GlobalStats::Histogram histogram, const int value) const {
    const std::unique_ptr<Http2GlobalStats> diff = GetDiff();
    const HistogramView view = diff->histogram(histogram);
    const int bucket_index = view.bucket_for(value);
    return view.buckets[bucket_index];
  }

  double GetHistogramTotalCountDiff(
      const Http2GlobalStats::Histogram histogram) const {
    const std::unique_ptr<Http2GlobalStats> diff = GetDiff();
    return diff->histogram(histogram).Count();
  }

  void ExpectCounterDiff(const Http2GlobalStats::Counter counter,
                         const uint64_t expected_count) const {
    EXPECT_EQ(GetCounterDiff(counter), expected_count)
        << "Counter mismatch for "
        << Http2GlobalStats::counter_name[static_cast<int>(counter)];
  }

  void ExpectHistogramBucketCountDiff(
      const Http2GlobalStats::Histogram histogram, const int value,
      const uint64_t expected_count) const {
    EXPECT_EQ(GetHistogramBucketCountDiff(histogram, value), expected_count)
        << "Histogram bucket count mismatch for "
        << Http2GlobalStats::histogram_name[static_cast<int>(histogram)]
        << " at value=" << value;
  }

  void ExpectHistogramTotalCountDiff(
      const Http2GlobalStats::Histogram histogram,
      const double expected_count) const {
    EXPECT_EQ(GetHistogramTotalCountDiff(histogram), expected_count)
        << "Histogram total count mismatch for "
        << Http2GlobalStats::histogram_name[static_cast<int>(histogram)];
  }

  std::unique_ptr<Http2GlobalStats> before_;
};

class Http2TransportTest : public util::testing::TransportTest {
 public:
  explicit Http2TransportTest() {
    grpc_tracer_set_enabled("http2_ph2_transport", true);
  }

  void SetUp() override {
    endpoint_ = util::testing::EventSequenceEndpoint::Create(event_engine());
  }
  void TearDown() override {
    endpoint_.reset();
    event_engine()->TickUntilIdle();
    event_engine()->UnsetGlobalHooks();
  }

 protected:
  std::shared_ptr<util::testing::EventSequenceEndpoint> endpoint() const {
    return endpoint_;
  }

  uint64_t VerifyPingFrameAndReturnOpaqueId(SliceBuffer& buffer,
                                            const bool is_ack) const {
    char out_buffer[kFrameHeaderSize + 1] = {};
    // Extract the header (first 9 bytes)
    buffer.CopyFirstNBytesIntoBuffer(kFrameHeaderSize, out_buffer);

    // Verify it looks like a PING frame.
    // Construct a PING frame with opaque=0 and compare the frame header.
    transport::testing::EventEngineSlice expect_slice =
        helper_.SerializedPingFrame(/*ack=*/is_ack, /*opaque=*/0);
    char expect_buffer[kFrameHeaderSize + 1] = {};
    SliceBuffer sb;
    sb.Append(Slice(grpc_slice_copy(expect_slice.c_slice())));
    sb.CopyFirstNBytesIntoBuffer(kFrameHeaderSize, expect_buffer);
    EXPECT_EQ(absl::string_view(out_buffer, kFrameHeaderSize),
              absl::string_view(expect_buffer, kFrameHeaderSize));

    // Extract Opaque ID from payload
    MutableSlice mutable_slice = buffer.JoinIntoSlice().TakeMutable();
    uint8_t* opaque_id_ptr = mutable_slice.data();
    return Read8b(opaque_id_ptr + kFrameHeaderSize);
  }

  ClientMetadataHandle TestInitialMetadata() {
    ClientMetadataHandle md = Arena::MakePooledForOverwrite<ClientMetadata>();
    md->Set(HttpPathMetadata(), Slice::FromStaticString("/demo.Service/Step"));
    return md;
  }

  // Serializes initial HEADERS, a 5-byte gRPC header DATA frame,
  // `num_payload_frames` 1-byte DATA frames, and (when
  // `include_trailing_headers` is true) trailing HEADERS into a single
  // contiguous slice simulating one socket read chunk.
  transport::testing::EventEngineSlice SerializedSmallDataFramesStream(
      const uint32_t stream_id, const size_t num_payload_frames,
      const bool include_trailing_headers,
      std::string& expected_payload) const {
    std::vector<Http2Frame> frames;
    frames.reserve(num_payload_frames + (include_trailing_headers ? 3u : 2u));
    const absl::string_view encoded_headers(
        reinterpret_cast<const char*>(kPathDemoServiceStep.data()),
        kPathDemoServiceStep.size());
    frames.emplace_back(GenerateHeaderFrame(encoded_headers, stream_id,
                                            /*end_headers=*/true,
                                            /*end_stream=*/false));

    SliceBuffer grpc_header;
    AppendGrpcHeaderToSliceBuffer(grpc_header, kFlags0,
                                  static_cast<uint32_t>(num_payload_frames));
    frames.emplace_back(Http2DataFrame{stream_id, /*end_stream=*/false,
                                       std::move(grpc_header)});

    expected_payload.clear();
    expected_payload.reserve(num_payload_frames);
    for (size_t i = 0u; i < num_payload_frames; ++i) {
      const char ch = static_cast<char>('a' + (i % 26u));
      expected_payload.push_back(ch);
      SliceBuffer payload;
      payload.Append(Slice::FromCopiedBuffer(&ch, 1u));
      const bool end_stream =
          !include_trailing_headers && (i + 1u == num_payload_frames);
      frames.emplace_back(
          Http2DataFrame{stream_id, end_stream, std::move(payload)});
    }

    if (include_trailing_headers) {
      frames.emplace_back(GenerateHeaderFrame(encoded_headers, stream_id,
                                              /*end_headers=*/true,
                                              /*end_stream=*/true));
    }

    return helper_.SerializedFrames(std::move(frames));
  }

  // Verifies that a message reconstructed from 1-byte DATA frames matches
  // `expected_payload` and is stored in compact inline slices.
  static void ExpectCoalescedSmallDataPayload(
      SliceBuffer& payload, const absl::string_view expected_payload) {
    EXPECT_EQ(payload.Length(), expected_payload.size());
    EXPECT_EQ(payload.JoinIntoString(), expected_payload);
    // The 5-byte gRPC header and all 1-byte payload frames pack sequentially
    // into GRPC_SLICE_INLINED_SIZE inline slices; stripping the 5-byte header
    // leaves at most this many inline slices.
    const size_t max_expected_slices =
        (kGrpcHeaderSizeInBytes + expected_payload.size() +
         GRPC_SLICE_INLINED_SIZE - 1u) /
        GRPC_SLICE_INLINED_SIZE;
    EXPECT_LE(payload.Count(), max_expected_slices);
    for (size_t i = 0u; i < payload.Count(); ++i) {
      EXPECT_EQ(payload.c_slice_at(i).refcount, nullptr);
    }
  }

  transport::testing::Http2FrameTestHelper helper_;
  std::shared_ptr<util::testing::EventSequenceEndpoint> endpoint_;
  PostMortem postmortem_;

 private:
  uint64_t Read8b(const uint8_t* input) const {
    return static_cast<uint64_t>(input[0]) << 56 |
           static_cast<uint64_t>(input[1]) << 48 |
           static_cast<uint64_t>(input[2]) << 40 |
           static_cast<uint64_t>(input[3]) << 32 |
           static_cast<uint64_t>(input[4]) << 24 |
           static_cast<uint64_t>(input[5]) << 16 |
           static_cast<uint64_t>(input[6]) << 8 |
           static_cast<uint64_t>(input[7]);
  }
};

// Test ClientCallTracerInterface::CallAttemptTracer capturing structured
// HttpAnnotations recorded by Http2ClientTransport during outbound writes.
class TestClientCallAttemptTracer final
    : public ClientCallTracerInterface::CallAttemptTracer {
 public:
  TestClientCallAttemptTracer() = delete;
  explicit TestClientCallAttemptTracer(const bool is_sampled)
      : is_sampled_(is_sampled) {}

  TestClientCallAttemptTracer(const TestClientCallAttemptTracer&) = delete;
  TestClientCallAttemptTracer& operator=(const TestClientCallAttemptTracer&) =
      delete;
  TestClientCallAttemptTracer(TestClientCallAttemptTracer&&) = delete;
  TestClientCallAttemptTracer& operator=(TestClientCallAttemptTracer&&) =
      delete;

  ~TestClientCallAttemptTracer() override = default;

  std::string TraceId() override { return "test_trace_id"; }
  std::string SpanId() override { return "test_span_id"; }
  bool IsSampled() override { return is_sampled_; }

  void RecordSendInitialMetadata(
      grpc_metadata_batch* /*send_initial_metadata*/) override {}
  void MutateSendInitialMetadata(
      grpc_metadata_batch* /*send_initial_metadata*/) override {}
  void RecordSendTrailingMetadata(
      grpc_metadata_batch* /*send_trailing_metadata*/) override {}
  void MutateSendTrailingMetadata(
      grpc_metadata_batch* /*send_trailing_metadata*/) override {}
  void RecordSendMessage(const Message& /*send_message*/) override {}
  void RecordSendCompressedMessage(
      const Message& /*send_compressed_message*/) override {}
  void RecordReceivedInitialMetadata(
      grpc_metadata_batch* /*recv_initial_metadata*/) override {}
  void RecordReceivedMessage(const Message& /*recv_message*/) override {}
  void RecordReceivedDecompressedMessage(
      const Message& /*recv_decompressed_message*/) override {}
  void RecordCancel(grpc_error_handle /*cancel_error*/) override {}
  void RecordReceivedTrailingMetadata(
      absl::Status /*status*/, grpc_metadata_batch* /*recv_trailing_metadata*/,
      const grpc_transport_stream_stats* /*transport_stream_stats*/) override {}
  void RecordEnd() override {}
  void RecordIncomingBytes(
      const TransportByteSize& /*transport_byte_size*/) override {}
  void RecordOutgoingBytes(
      const TransportByteSize& /*transport_byte_size*/) override {}
  std::shared_ptr<TcpCallTracer> StartNewTcpTrace() override { return nullptr; }
  void SetOptionalLabel(OptionalLabelKey /*key*/,
                        RefCountedStringValue /*value*/) override {}

  void RecordAnnotation(absl::string_view /*annotation*/) override {
    ++total_annotations_recorded_;
  }

  void RecordAnnotation(const Annotation& annotation) override {
    ++total_annotations_recorded_;
    if (annotation.type() ==
        CallTracerAnnotationInterface::AnnotationType::kHttpTransport) {
      http_annotations_.push_back(
          dynamic_cast<const HttpAnnotation&>(annotation));
    } else if (annotation.type() ==
               CallTracerAnnotationInterface::AnnotationType::kMetadataSizes) {
      ++metadata_sizes_annotation_count_;
    }
  }

  const std::vector<HttpAnnotation>& GetHttpAnnotations() const {
    return http_annotations_;
  }
  size_t GetMetadataSizesAnnotationCount() const {
    return metadata_sizes_annotation_count_;
  }
  size_t GetTotalAnnotationsRecorded() const {
    return total_annotations_recorded_;
  }

 private:
  const bool is_sampled_;
  size_t total_annotations_recorded_ = 0u;
  size_t metadata_sizes_annotation_count_ = 0u;
  std::vector<HttpAnnotation> http_annotations_;
};

// Test ServerCallTracerInterface capturing structured HttpAnnotations recorded
// by Http2ServerTransport during outbound writes.
class TestServerCallTracer final : public ServerCallTracerInterface {
 public:
  TestServerCallTracer() = delete;
  explicit TestServerCallTracer(const bool is_sampled)
      : is_sampled_(is_sampled) {}

  TestServerCallTracer(const TestServerCallTracer&) = delete;
  TestServerCallTracer& operator=(const TestServerCallTracer&) = delete;
  TestServerCallTracer(TestServerCallTracer&&) = delete;
  TestServerCallTracer& operator=(TestServerCallTracer&&) = delete;

  ~TestServerCallTracer() override = default;

  std::string TraceId() override { return "test_server_trace_id"; }
  std::string SpanId() override { return "test_server_span_id"; }
  bool IsSampled() override { return is_sampled_; }

  void RecordSendInitialMetadata(
      grpc_metadata_batch* /*send_initial_metadata*/) override {}
  void MutateSendInitialMetadata(
      grpc_metadata_batch* /*send_initial_metadata*/) override {}
  void RecordSendTrailingMetadata(
      grpc_metadata_batch* /*send_trailing_metadata*/) override {}
  void MutateSendTrailingMetadata(
      grpc_metadata_batch* /*send_trailing_metadata*/) override {}
  void RecordSendMessage(const Message& /*send_message*/) override {}
  void RecordSendCompressedMessage(
      const Message& /*send_compressed_message*/) override {}
  void RecordReceivedInitialMetadata(
      grpc_metadata_batch* /*recv_initial_metadata*/) override {}
  void RecordReceivedMessage(const Message& /*recv_message*/) override {}
  void RecordReceivedDecompressedMessage(
      const Message& /*recv_decompressed_message*/) override {}
  void RecordCancel(grpc_error_handle /*cancel_error*/) override {}
  void RecordReceivedTrailingMetadata(
      grpc_metadata_batch* /*recv_trailing_metadata*/) override {}
  void RecordEnd(const grpc_call_final_info* /*final_info*/) override {}
  void RecordIncomingBytes(
      const TransportByteSize& /*transport_byte_size*/) override {}
  void RecordOutgoingBytes(
      const TransportByteSize& /*transport_byte_size*/) override {}
  std::shared_ptr<TcpCallTracer> StartNewTcpTrace() override { return nullptr; }

  void RecordAnnotation(absl::string_view /*annotation*/) override {
    ++total_annotations_recorded_;
  }

  void RecordAnnotation(const Annotation& annotation) override {
    ++total_annotations_recorded_;
    if (annotation.type() ==
        CallTracerAnnotationInterface::AnnotationType::kHttpTransport) {
      http_annotations_.push_back(
          dynamic_cast<const HttpAnnotation&>(annotation));
    }
  }

  const std::vector<HttpAnnotation>& GetHttpAnnotations() const {
    return http_annotations_;
  }
  size_t GetTotalAnnotationsRecorded() const {
    return total_annotations_recorded_;
  }

 private:
  const bool is_sampled_;
  size_t total_annotations_recorded_ = 0u;
  std::vector<HttpAnnotation> http_annotations_;
};

// Validates the [kStart, kHeadWritten, kEnd] HttpAnnotation sequence,
// flow-control stats, write_stats, and monotonic timestamps.
inline void ValidateHttpAnnotations(
    const std::vector<HttpAnnotation>& annotations) {
  ASSERT_EQ(annotations.size(), 3u);

  const HttpAnnotation& start_ann = annotations[0u];
  EXPECT_EQ(start_ann.type(),
            CallTracerAnnotationInterface::AnnotationType::kHttpTransport);
  EXPECT_EQ(start_ann.http_type(), HttpAnnotation::Type::kStart);
  ASSERT_TRUE(start_ann.transport_stats().has_value());
  ASSERT_TRUE(start_ann.stream_stats().has_value());
  EXPECT_FALSE(start_ann.write_stats().has_value());
  EXPECT_EQ(start_ann.transport_stats()->remote_window,
            RFC9113::kHttp2InitialWindowSize);

  const HttpAnnotation& head_ann = annotations[1u];
  EXPECT_EQ(head_ann.http_type(), HttpAnnotation::Type::kHeadWritten);
  ASSERT_TRUE(head_ann.transport_stats().has_value());
  ASSERT_TRUE(head_ann.stream_stats().has_value());
  ASSERT_TRUE(head_ann.write_stats().has_value());
  EXPECT_GT(head_ann.write_stats()->target_write_size, 0u);
  EXPECT_LE(gpr_time_cmp(start_ann.time(), head_ann.time()), 0);

  const HttpAnnotation& end_ann = annotations[2u];
  EXPECT_EQ(end_ann.http_type(), HttpAnnotation::Type::kEnd);
  ASSERT_TRUE(end_ann.transport_stats().has_value());
  ASSERT_TRUE(end_ann.stream_stats().has_value());
  EXPECT_FALSE(end_ann.write_stats().has_value());
  EXPECT_LE(gpr_time_cmp(head_ann.time(), end_ann.time()), 0);
}

}  // namespace testing
}  // namespace http2
}  // namespace grpc_core

#endif  // GRPC_TEST_CORE_TRANSPORT_CHTTP2_HTTP2_COMMON_TEST_INPUTS_H

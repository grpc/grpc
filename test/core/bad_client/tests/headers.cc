//
//
// Copyright 2015 gRPC authors.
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
#include <grpc/slice.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "src/core/server/server.h"
#include "src/core/util/grpc_check.h"
#include "test/core/bad_client/bad_client.h"
#include "test/core/end2end/cq_verifier.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

#define PFX_STR                      \
  "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" \
  "\x00\x00\x00\x04\x00\x00\x00\x00\x00"

static void verifier(grpc_server* server, grpc_completion_queue* cq,
                     void* /*registered_method*/) {
  while (grpc_core::Server::FromC(server)->HasOpenConnections()) {
    GRPC_CHECK(grpc_completion_queue_next(
                   cq, grpc_timeout_milliseconds_to_deadline(20), nullptr)
                   .type == GRPC_QUEUE_TIMEOUT);
  }
}

TEST(HeadersTest, PartialHttp2HeaderPrefixes) {
  // partial http2 header prefixes
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr, PFX_STR "\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, DisconnectTest) {
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr, PFX_STR "\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr, PFX_STR "\x00\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr, PFX_STR "\x00\x00\x00\x01",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr, PFX_STR "\x00\x00\x00\x01\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr, PFX_STR "\x00\x00\x00\x01\x04",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr, PFX_STR "\x00\x00\x00\x01\x05",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR "\x00\x00\x00\x01\x04\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR "\x00\x00\x00\x01\x04\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR "\x00\x00\x00\x01\x04\x00\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR "\x00\x00\x00\x01\x04\x00\x00\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR "\x00\x00\x00\x01\x04\x00\x00\x00\x01",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, TestAddingPrioritizationData) {
  // test adding prioritization data
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x01\x01\x24\x00\x00\x00\x01"
                           "\x00",
                           0);
}

TEST(HeadersTest, Test) {
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x02\x01\x24\x00\x00\x00\x01"
                           "\x00\x00",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x03\x01\x24\x00\x00\x00\x01"
                           "\x00\x00\x00",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x04\x01\x24\x00\x00\x00\x01"
                           "\x00\x00\x00\x00",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x05\x01\x24\x00\x00\x00\x01"
                           "",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x05\x01\x24\x00\x00\x00\x01"
                           "\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x05\x01\x24\x00\x00\x00\x01"
                           "\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x05\x01\x24\x00\x00\x00\x01"
                           "\x00\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x05\x01\x24\x00\x00\x00\x01"
                           "\x00\x00\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x05\x01\x24\x00\x00\x00\x01"
                           "\x00\x00\x00\x00\x00",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, TestLookingUpAnInvalidIndex) {
  // test looking up an invalid index
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x01\x01\x04\x00\x00\x00\x01"
                           "\xfe",
                           0);
}

TEST(HeadersTest, Test2) {
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x04\x01\x04\x00\x00\x00\x01"
                           "\x7f\x7f\x01"
                           "a",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x04\x01\x04\x00\x00\x00\x01"
                           "\x0f\x7f\x01"
                           "a",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x04\x01\x04\x00\x00\x00\x01"
                           "\x1f\x7f\x01"
                           "a",
                           0);
}

TEST(HeadersTest, TestNvrNotIndexedInStaticTable) {
  // test nvr, not indexed in static table
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x03\x01\x04\x00\x00\x00\x01"
                           "\x01\x01"
                           "a",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, Test3) {
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x03\x01\x04\x00\x00\x00\x01"
                           "\x11\x01"
                           "a",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, IllegalOpCode) {
  // illegal op code
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x01\x01\x04\x00\x00\x00\x01"
                           "\x80",
                           0);
}

TEST(HeadersTest, ParseSomeLongIndices) {
  // parse some long indices
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x02\x01\x04\x00\x00\x00\x01"
                           "\xff\x00",
                           0);
}

TEST(HeadersTest, Test4) {
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x03\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x00",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x04\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x00",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x05\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x00",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x06\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x80\x00",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x07\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x80\x80\x00",
                           0);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff\x80",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x80",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x80\x80",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x80\x80\x80",
                           GRPC_BAD_CLIENT_DISCONNECT);
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x80\x80\x80\x00",
                           0);
}

TEST(HeadersTest, OverflowOnByte4) {
  // overflow on byte 4
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x06\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x80\x7f",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, Test5) {
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x06\x01\x04\x00\x00\x00\x01"
                           "\xff\xff\xff\xff\xff\x0f",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, OverflowAfterByte4) {
  // overflow after byte 4
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x08\x01\x04\x00\x00\x00\x01"
                           "\xff\x80\x80\x80\x80\x80\x80\x02",
                           0);
}

TEST(HeadersTest, EndOfHeadersMidOpcode) {
  // end of headers mid-opcode
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x01\x01\x04\x00\x00\x00\x01"
                           "\x01",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, DynamicTableSizeUpdateSetToDefault) {
  // dynamic table size update: set to default
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x03\x01\x04\x00\x00\x00\x01"
                           "\x3f\xe1\x1f",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, DynamicTableSizeUpdateSetTooLarge) {
  // dynamic table size update: set too large
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x03\x01\x04\x00\x00\x00\x01"
                           "\x3f\xf1\x1f",
                           0);
}

TEST(HeadersTest, DynamicTableSizeUpdateSetTwice) {
  // dynamic table size update: set twice
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x04\x01\x04\x00\x00\x00\x01"
                           "\x20\x3f\xe1\x1f",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, DynamicTableSizeUpdateSetThrice) {
  // dynamic table size update: set thrice
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x03\x01\x04\x00\x00\x00\x01"
                           "\x20\x20\x20",
                           0);
}

TEST(HeadersTest, NonEndingHeaderFollowedByContinuationFrame) {
  // non-ending header followed by continuation frame
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x00\x01\x00\x00\x00\x00\x01"
                           "\x00\x00\x00\x09\x04\x00\x00\x00\x01",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, NonEndingHeaderFollowedByNonContinuationFrame) {
  // non-ending header followed by non-continuation frame
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x00\x01\x00\x00\x00\x00\x01"
                           "\x00\x00\x00\x00\x04\x00\x00\x00\x01",
                           0);
}

TEST(HeadersTest,
     NonEndingHeaderFollowedByAContinuationFrameForADifferentStream) {
  // non-ending header followed by a continuation frame for a different stream
  //
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x00\x01\x04\x00\x00\x00\x01"
                           "\x00\x00\x00\x01\x00\x00\x00\x00\x03"
                           "\x00\x00\x00\x09\x04\x00\x00\x00\x01",
                           0);
}

TEST(HeadersTest, OpeningWithAContinuationFrame) {
  // opening with a continuation frame
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR "\x00\x00\x00\x09\x04\x00\x00\x00\x01", 0);
}

TEST(HeadersTest, ThreeHeaderFrames) {
  // three header frames
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x00\x01\x04\x00\x00\x00\x01"
                           "\x00\x00\x00\x01\x04\x00\x00\x00\x01"
                           "\x00\x00\x00\x01\x04\x00\x00\x00\x01",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, AnInvalidHeaderFoundWithFuzzing) {
  // an invalid header found with fuzzing
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR "\x00\x00\x00\x01\x39\x67\xed\x1d\x64",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, ABadlyEncodedTimeoutValue) {
  // a badly encoded timeout value
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x19\x01\x04\x00\x00\x00\x01"
                           "\x10\x0cgrpc-timeout\x0a"
                           "15 seconds",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

TEST(HeadersTest, ABadlyEncodedTimeoutValueTwiceCatchesCaching) {
  // a badly encoded timeout value: twice (catches caching)
  GRPC_RUN_BAD_CLIENT_TEST(verifier, nullptr,
                           PFX_STR
                           "\x00\x00\x19\x01\x04\x00\x00\x00\x01"
                           "\x10\x0cgrpc-timeout\x0a"
                           "15 seconds"
                           "\x00\x00\x19\x01\x04\x00\x00\x00\x03"
                           "\x10\x0cgrpc-timeout\x0a"
                           "15 seconds",
                           GRPC_BAD_CLIENT_DISCONNECT);
}

namespace {

constexpr uint8_t kFrameHeaders = 0x01;
constexpr uint8_t kFrameContinuation = 0x09;
constexpr uint8_t kFlagEndStream = 0x01;
constexpr uint8_t kFlagEndHeaders = 0x04;
constexpr uint8_t kFlagPadded = 0x08;
constexpr uint8_t kFlagPriority = 0x20;
constexpr absl::string_view kPfx(PFX_STR, sizeof(PFX_STR) - 1);

std::string MakeFrame(uint8_t type, uint8_t flags, uint32_t stream_id,
                      absl::string_view payload) {
  const uint32_t len = static_cast<uint32_t>(payload.size());
  const char hdr[9] = {
      static_cast<char>((len >> 16) & 0xff),
      static_cast<char>((len >> 8) & 0xff),
      static_cast<char>(len & 0xff),
      static_cast<char>(type),
      static_cast<char>(flags),
      static_cast<char>((stream_id >> 24) & 0x7f),
      static_cast<char>((stream_id >> 16) & 0xff),
      static_cast<char>((stream_id >> 8) & 0xff),
      static_cast<char>(stream_id & 0xff),
  };
  return absl::StrCat(absl::string_view(hdr, 9), payload);
}

std::string HpackLiteral(absl::string_view key, absl::string_view val,
                         bool index = false) {
  return absl::StrCat(index ? "\x40" : "\x10",
                      std::string(1, static_cast<char>(key.size())), key,
                      std::string(1, static_cast<char>(val.size())), val);
}

std::string RequestHeaders(absl::string_view path) {
  return absl::StrCat(absl::string_view("\x83\x86\x01\x09localhost\x04", 14),
                      std::string(1, static_cast<char>(path.size())), path,
                      HpackLiteral("content-type", "application/grpc"),
                      HpackLiteral("te", "trailers"));
}

// Padding containing valid HPACK literals (:path override and x-extra) so any
// failure to strip padding shows up in decoded call metadata.
std::string TrailingPadding() {
  return absl::StrCat(absl::string_view("\x04\x0d/other/Method", 15),
                      HpackLiteral("x-extra", "from-padding"));
}

std::string PadPayload(absl::string_view body, absl::string_view padding) {
  return absl::StrCat(std::string(1, static_cast<char>(padding.size())), body,
                      padding);
}

void ExpectCall(grpc_server* server, grpc_completion_queue* cq, intptr_t tag,
                const char* method, const char* cached_val = nullptr) {
  grpc_call* call = nullptr;
  grpc_call_details details;
  grpc_metadata_array md;
  grpc_call_details_init(&details);
  grpc_metadata_array_init(&md);
  grpc_core::CqVerifier cqv(cq);
  EXPECT_EQ(grpc_server_request_call(server, &call, &details, &md, cq, cq,
                                     grpc_core::CqVerifier::tag(tag)),
            GRPC_CALL_OK);
  cqv.Expect(grpc_core::CqVerifier::tag(tag), true);
  cqv.Verify();
  EXPECT_EQ(grpc_slice_str_cmp(details.host, "localhost"), 0);
  EXPECT_EQ(grpc_slice_str_cmp(details.method, method), 0);
  bool saw_cached = false;
  for (size_t i = 0; i < md.count; ++i) {
    // x-extra only appears inside TrailingPadding() and must not be decoded.
    EXPECT_NE(grpc_slice_str_cmp(md.metadata[i].key, "x-extra"), 0);
    if (cached_val != nullptr &&
        grpc_slice_str_cmp(md.metadata[i].key, "x-cached") == 0) {
      saw_cached = true;
      EXPECT_EQ(grpc_slice_str_cmp(md.metadata[i].value, cached_val), 0);
    }
  }
  if (cached_val != nullptr) EXPECT_TRUE(saw_cached);
  grpc_metadata_array_destroy(&md);
  grpc_call_details_destroy(&details);
  grpc_call_unref(call);
}

void RunWire(grpc_bad_client_server_side_validator fn, absl::string_view wire,
             bool also_one_byte_slices = false) {
  grpc_bad_client_arg arg = {nullptr, nullptr, wire.data(), wire.size()};
  grpc_run_bad_client_test(fn, &arg, 1, 0);
  if (!also_one_byte_slices) return;
  std::vector<grpc_bad_client_arg> slices;
  slices.reserve(wire.size());
  for (size_t i = 0; i < wire.size(); ++i) {
    slices.push_back({nullptr, nullptr, wire.data() + i, 1});
  }
  grpc_run_bad_client_test(fn, slices.data(), static_cast<int>(slices.size()),
                           GRPC_BAD_CLIENT_PREBUFFER_SLICES);
}

}  // namespace

TEST(HeadersTest, PaddedHeadersStripsTrailingPadding) {
  const auto expect_one = [](grpc_server* s, grpc_completion_queue* cq, void*) {
    ExpectCall(s, cq, 101, "/service/Method");
  };
  const std::string hdrs = RequestHeaders("/service/Method");
  const std::string pad = TrailingPadding();
  const std::string frame =
      MakeFrame(kFrameHeaders, kFlagPadded | kFlagEndHeaders | kFlagEndStream,
                1, PadPayload(hdrs, pad));
  // Single-slice and 1-byte-per-slice delivery.
  RunWire(expect_one, absl::StrCat(kPfx, frame), /*also_one_byte_slices=*/true);

  // Explicit split: pad length alone in slice 1, trailing padding split across
  // slices 2 and 3.
  const size_t pad_split = 10 + hdrs.size() + (pad.size() / 2);
  const std::string s0 = absl::StrCat(kPfx, frame.substr(0, 9));
  const std::string s1 = frame.substr(9, 1);
  const std::string s2 = frame.substr(10, pad_split - 10);
  const std::string s3 = frame.substr(pad_split);
  grpc_bad_client_arg args[] = {
      {nullptr, nullptr, s0.data(), s0.size()},
      {nullptr, nullptr, s1.data(), s1.size()},
      {nullptr, nullptr, s2.data(), s2.size()},
      {nullptr, nullptr, s3.data(), s3.size()},
  };
  grpc_run_bad_client_test(expect_one, args, 4,
                           GRPC_BAD_CLIENT_PREBUFFER_SLICES);

  // pad_length == 0 with PADDED and PADDED | PRIORITY.
  RunWire(expect_one,
          absl::StrCat(
              kPfx, MakeFrame(kFrameHeaders,
                              kFlagPadded | kFlagEndHeaders | kFlagEndStream, 1,
                              PadPayload(hdrs, ""))));
  RunWire(
      expect_one,
      absl::StrCat(
          kPfx,
          MakeFrame(
              kFrameHeaders,
              kFlagPadded | kFlagPriority | kFlagEndHeaders | kFlagEndStream, 1,
              absl::StrCat(absl::string_view("\x00\x00\x00\x00\x00"
                                             "\x20",
                                             6),
                           hdrs))));
}

TEST(HeadersTest, PaddedHeadersWithPriorityPreservesHpackDynamicTable) {
  const auto expect_two_cached = [](grpc_server* s, grpc_completion_queue* cq,
                                    void*) {
    ExpectCall(s, cq, 101, "/service/Method", "val1");
    ExpectCall(s, cq, 102, "/second/Method", "val1");
  };
  // Stream 1 inserts `x-cached: val1` into the HPACK dynamic table (index 62,
  // encoded as 0xbe). Stream 3 sends a PADDED | PRIORITY frame whose 6-byte
  // prefix is [1B pad length][4B stream dep][1B weight=0x20]. If the leading
  // pad-length byte were not stripped before skipping the 5-byte priority
  // block, weight byte 0x20 would be parsed as an HPACK "dynamic table size
  // update to 0" opcode, wiping the table and breaking the 0xbe lookup.
  const std::string s1 = absl::StrCat(RequestHeaders("/service/Method"),
                                      HpackLiteral("x-cached", "val1", true));
  const std::string s3_body = absl::StrCat(
      absl::string_view("\x00\x00\x00\x00\x20", 5),
      RequestHeaders("/second/Method"), absl::string_view("\xbe", 1));
  const std::string wire = absl::StrCat(
      kPfx, MakeFrame(kFrameHeaders, kFlagEndHeaders | kFlagEndStream, 1, s1),
      MakeFrame(kFrameHeaders,
                kFlagPadded | kFlagPriority | kFlagEndHeaders | kFlagEndStream,
                3, PadPayload(s3_body, TrailingPadding())));
  RunWire(expect_two_cached, wire, /*also_one_byte_slices=*/true);
}

TEST(HeadersTest, PaddedHeadersBoundaryAndContinuation) {
  const auto expect_one = [](grpc_server* s, grpc_completion_queue* cq, void*) {
    ExpectCall(s, cq, 101, "/service/Method");
  };
  const std::string hdrs = RequestHeaders("/service/Method");
  const std::string pad = TrailingPadding();

  // Empty header block (1 + pad == size and 1 + 5 + pad == size) +
  // CONTINUATION.
  RunWire(
      expect_one,
      absl::StrCat(kPfx,
                   MakeFrame(kFrameHeaders, kFlagPadded | kFlagEndStream, 1,
                             PadPayload("", pad)),
                   MakeFrame(kFrameContinuation, kFlagEndHeaders, 1, hdrs)));
  RunWire(
      expect_one,
      absl::StrCat(
          kPfx,
          MakeFrame(
              kFrameHeaders, kFlagPadded | kFlagPriority | kFlagEndStream, 1,
              PadPayload(absl::string_view("\x00\x00\x00\x00\x20", 5), pad)),
          MakeFrame(kFrameContinuation, kFlagEndHeaders, 1, hdrs)));

  // CONTINUATION ignores PADDED bit (0x08); part2 starts with 0x04 (:path).
  const std::string part1 =
      absl::StrCat(absl::string_view("\x83\x86\x01\x09localhost", 13),
                   HpackLiteral("content-type", "application/grpc"));
  const std::string part2 =
      absl::StrCat(absl::string_view("\x04\x0f/service/Method", 17),
                   HpackLiteral("te", "trailers"));
  RunWire(expect_one,
          absl::StrCat(kPfx,
                       MakeFrame(kFrameHeaders, kFlagPadded | kFlagEndStream, 1,
                                 PadPayload(part1, pad)),
                       MakeFrame(kFrameContinuation,
                                 kFlagEndHeaders | kFlagPadded, 1, part2)));

  // Padded HEADERS (pad=37) followed by shorter unpadded HEADERS (21B < 37B).
  const std::string s1 = absl::StrCat(
      absl::string_view("\x83\x86\x04\x0f/service/Method\x41\x09localhost", 30),
      HpackLiteral("content-type", "application/grpc", true),
      HpackLiteral("te", "trailers", true));
  const absl::string_view s3("\x83\x86\xbe\xbf\xc0\x04\x0e/second/Method", 21);
  EXPECT_LT(s3.size(), pad.size());
  RunWire(
      [](grpc_server* s, grpc_completion_queue* cq, void*) {
        ExpectCall(s, cq, 101, "/service/Method");
        ExpectCall(s, cq, 102, "/second/Method");
      },
      absl::StrCat(
          kPfx,
          MakeFrame(kFrameHeaders,
                    kFlagPadded | kFlagEndHeaders | kFlagEndStream, 1,
                    PadPayload(s1, pad)),
          MakeFrame(kFrameHeaders, kFlagEndHeaders | kFlagEndStream, 3, s3)));
}

TEST(HeadersTest, SkippedPaddedHeadersDoesNotCorruptHpackState) {
  const auto expect_two_cached = [](grpc_server* s, grpc_completion_queue* cq,
                                    void*) {
    ExpectCall(s, cq, 101, "/service/Method", "val1");
    ExpectCall(s, cq, 102, "/second/Method", "val1");
  };
  const std::string s1 = absl::StrCat(RequestHeaders("/service/Method"),
                                      HpackLiteral("x-cached", "val1", true));
  const std::string skipped = PadPayload(absl::string_view("\x83", 1),
                                         HpackLiteral("x-extra", "pad", true));
  const std::string s3 = absl::StrCat(RequestHeaders("/second/Method"),
                                      absl::string_view("\xbe", 1));
  // Test both invalid even stream ID (s == nullptr) and read-closed stream 1.
  for (uint32_t skipped_id : {2u, 1u}) {
    RunWire(
        expect_two_cached,
        absl::StrCat(
            kPfx,
            MakeFrame(kFrameHeaders, kFlagEndHeaders | kFlagEndStream, 1, s1),
            MakeFrame(kFrameHeaders,
                      kFlagPadded | kFlagEndHeaders | kFlagEndStream,
                      skipped_id, skipped),
            MakeFrame(kFrameHeaders, kFlagEndHeaders | kFlagEndStream, 3, s3)));
  }
}

TEST(HeadersTest, PaddedHeadersIncompleteHpackBeforePaddingRejected) {
  // Incomplete literal (0x01) + 4B padding (single-slice and 1B-per-slice so
  // final is_last slice is pure padding), and incomplete varint (0xff) + 3B.
  RunWire(verifier,
          absl::StrCat(
              kPfx, MakeFrame(kFrameHeaders,
                              kFlagPadded | kFlagEndHeaders | kFlagEndStream, 1,
                              absl::string_view("\x04\x01\x03"
                                                "abc",
                                                6))),
          /*also_one_byte_slices=*/true);
  RunWire(verifier,
          absl::StrCat(
              kPfx, MakeFrame(kFrameHeaders,
                              kFlagPadded | kFlagEndHeaders | kFlagEndStream, 1,
                              absl::string_view("\x03\xff\x00\x83\x00", 5))));
}

TEST(HeadersTest, PaddedHeadersInvalidPadLength) {
  const uint8_t kPadEoh = kFlagPadded | kFlagEndHeaders;
  // 1. 0-byte payload; 2. pad == size (also 1B-per-slice); 3. pad > size;
  // 4. PADDED|PRIORITY size < 6; 5. PADDED|PRIORITY 1+5+pad > size;
  // 6. skipped even stream with invalid pad.
  RunWire(verifier,
          absl::StrCat(kPfx, MakeFrame(kFrameHeaders, kPadEoh, 1, "")));
  RunWire(verifier,
          absl::StrCat(kPfx, MakeFrame(kFrameHeaders, kPadEoh, 1,
                                       absl::string_view("\x05\x03"
                                                         "foo",
                                                         5))),
          /*also_one_byte_slices=*/true);
  RunWire(verifier, absl::StrCat(kPfx, MakeFrame(kFrameHeaders, kPadEoh, 1,
                                                 absl::string_view("\x06\x03"
                                                                   "foo",
                                                                   5))));
  RunWire(verifier,
          absl::StrCat(
              kPfx, MakeFrame(kFrameHeaders, kPadEoh | kFlagPriority, 1,
                              absl::string_view("\x00\x00\x00\x00\x00", 5))));
  RunWire(verifier,
          absl::StrCat(
              kPfx,
              MakeFrame(kFrameHeaders, kPadEoh | kFlagPriority, 1,
                        absl::string_view(
                            "\x05\x00\x00\x00\x00\x83\x86\x83\x86\x83", 10))));
  RunWire(verifier, absl::StrCat(kPfx, MakeFrame(kFrameHeaders, kPadEoh, 2,
                                                 absl::string_view("\x05\x03"
                                                                   "foo",
                                                                   5))));
}

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int result = RUN_ALL_TESTS();
  grpc_shutdown();
  return result;
}

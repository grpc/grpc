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

#include "src/core/ext/transport/chttp2/transport/hpack_parser.h"

#include <grpc/event_engine/memory_allocator.h>
#include <grpc/grpc.h>
#include <grpc/slice.h>
#include <grpc/status.h>
#include <grpc/support/alloc.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "src/core/lib/debug/trace.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/memory_quota.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/transport/error_utils.h"
#include "src/core/mitigation_engine/mitigation_engine.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/status_helper.h"
#include "src/core/util/time.h"
#include "test/core/test_util/parse_hexstring.h"
#include "test/core/test_util/slice_splitter.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/log_entry.h"
#include "absl/log/log_sink.h"
#include "absl/log/log_sink_registry.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/random.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"

namespace grpc_core {
namespace {

using ::testing::Contains;
using ::testing::HasSubstr;

const uint32_t kFailureIsConnectionError = 1;
const uint32_t kWithPriority = 2;
const uint32_t kEndOfStream = 4;
const uint32_t kEndOfHeaders = 8;

struct TestInput {
  std::string input;
  absl::StatusOr<std::string> expected_parse;
  uint32_t flags;
};

struct Test {
  std::string name;
  std::optional<size_t> table_size;
  std::optional<size_t> max_metadata_size;
  std::vector<TestInput> inputs;
};

// Produce a nice name to print next to each test case for gtest.
inline const char* NameFromConfig(
    const ::testing::TestParamInfo<Test>& config) {
  return config.param.name.c_str();
}

class ParseTest : public ::testing::TestWithParam<Test> {
 public:
  ParseTest() { grpc_init(); }

  ~ParseTest() override {
    {
      ExecCtx exec_ctx;
      parser_.reset();
    }

    grpc_shutdown();
  }

  void SetUp() override {
    parser_ = std::make_unique<HPackParser>();
    if (GetParam().table_size.has_value()) {
      parser_->hpack_table()->SetMaxBytes(GetParam().table_size.value());
      EXPECT_TRUE(parser_->hpack_table()->SetCurrentTableSize(
          GetParam().table_size.value()));
    }
  }

  static bool IsStreamError(const absl::Status& status) {
    intptr_t stream_id;
    return grpc_error_get_int(status, StatusIntProperty::kStreamId, &stream_id);
  }

  void TestVector(grpc_slice_split_mode mode,
                  std::optional<size_t> max_metadata_size,
                  std::string hexstring, absl::StatusOr<std::string> expect,
                  uint32_t flags) {
    ExecCtx exec_ctx;
    auto input = ParseHexstring(hexstring);
    grpc_slice* slices;
    size_t nslices;
    size_t i;
    absl::BitGen bitgen;

    grpc_metadata_batch b;

    parser_->BeginFrame(
        &b, max_metadata_size.value_or(4096), max_metadata_size.value_or(4096),
        (flags & kEndOfStream)
            ? HPackParser::Boundary::EndOfStream
            : ((flags & kEndOfHeaders) ? HPackParser::Boundary::EndOfHeaders
                                       : HPackParser::Boundary::None),
        flags & kWithPriority ? HPackParser::Priority::Included
                              : HPackParser::Priority::None,
        HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
        nullptr);

    grpc_split_slices(mode, const_cast<grpc_slice*>(&input.c_slice()), 1,
                      &slices, &nslices);
    auto cleanup_slices = absl::MakeCleanup([slices, nslices] {
      for (size_t i = 0; i < nslices; i++) {
        grpc_slice_unref(slices[i]);
      }
      gpr_free(slices);
    });

    bool saw_error = false;
    for (i = 0; i < nslices; i++) {
      ExecCtx exec_ctx;
      auto err =
          parser_->Parse(slices[i], i == nslices - 1, absl::BitGenRef(bitgen),
                         /*call_tracer=*/nullptr);
      if (!err.ok() && (flags & kFailureIsConnectionError) == 0) {
        EXPECT_TRUE(IsStreamError(err)) << err;
      }
      if (!saw_error && !err.ok()) {
        // one byte at a time mode might fail with a stream error early
        if (mode == GRPC_SLICE_SPLIT_ONE_BYTE &&
            (flags & kFailureIsConnectionError) && IsStreamError(err)) {
          continue;
        }
        grpc_status_code code;
        std::string message;
        grpc_error_get_status(err, Timestamp::InfFuture(), &code, &message,
                              nullptr, nullptr);
        EXPECT_EQ(code, static_cast<grpc_status_code>(expect.status().code()))
            << err << " slice[" << i << "]; input: " << hexstring
            << "\nTABLE:\n"
            << parser_->hpack_table()->TestOnlyDynamicTableAsString();
        EXPECT_THAT(message, ::testing::HasSubstr(expect.status().message()))
            << err << " slice[" << i << "]; input: " << hexstring
            << "\nTABLE:\n"
            << parser_->hpack_table()->TestOnlyDynamicTableAsString();
        saw_error = true;
        if (flags & kFailureIsConnectionError) return;
      }
    }

    if (!saw_error) {
      EXPECT_TRUE(expect.ok()) << expect.status();
    }

    if (expect.ok()) {
      TestEncoder encoder;
      b.Encode(&encoder);
      EXPECT_EQ(encoder.result(), *expect) << "Input: " << hexstring;
    }
  }

 private:
  class TestEncoder {
   public:
    std::string result() { return out_; }

    void Encode(const Slice& key, const Slice& value) {
      out_.append(absl::StrCat(key.as_string_view(), ": ",
                               value.as_string_view(), "\n"));
    }

    template <typename T, typename V>
    void Encode(T, const V& v) {
      out_.append(
          absl::StrCat(T::key(), ": ", T::Encode(v).as_string_view(), "\n"));
    }

   private:
    std::string out_;
  };

  std::unique_ptr<HPackParser> parser_;
};

TEST_P(ParseTest, WholeSlices) {
  for (const auto& input : GetParam().inputs) {
    TestVector(GRPC_SLICE_SPLIT_MERGE_ALL, GetParam().max_metadata_size,
               input.input, input.expected_parse, input.flags);
  }
}

TEST_P(ParseTest, OneByteAtATime) {
  for (const auto& input : GetParam().inputs) {
    TestVector(GRPC_SLICE_SPLIT_ONE_BYTE, GetParam().max_metadata_size,
               input.input, input.expected_parse, input.flags);
  }
}

INSTANTIATE_TEST_SUITE_P(
    ParseTest, ParseTest,
    ::testing::Values(
        Test{"RfcTestD2",
             {},
             {},
             {
                 // D.2.1
                 {"400a 6375 7374 6f6d 2d6b 6579 0d63 7573"
                  "746f 6d2d 6865 6164 6572",
                  "custom-key: custom-header\n", 0},
                 // D.2.2
                 {"040c 2f73 616d 706c 652f 7061 7468", ":path: /sample/path\n",
                  0},
                 // D.2.3
                 {"1008 7061 7373 776f 7264 0673 6563 7265"
                  "74",
                  "password: secret\n", 0},
                 // D.2.4
                 {"82", ":method: GET\n", 0},
             }},
        Test{"RfcTestD3",
             {},
             {},
             {
                 // D.3.1
                 {"8286 8441 0f77 7777 2e65 7861 6d70 6c65"
                  "2e63 6f6d",
                  ":path: /\n"
                  ":authority: www.example.com\n"
                  ":method: GET\n"
                  ":scheme: http\n",
                  0},
                 // D.3.2
                 {"8286 84be 5808 6e6f 2d63 6163 6865",
                  ":path: /\n"
                  ":authority: www.example.com\n"
                  ":method: GET\n"
                  ":scheme: http\n"
                  "cache-control: no-cache\n",
                  0},
                 // D.3.3
                 {"8287 85bf 400a 6375 7374 6f6d 2d6b 6579"
                  "0c63 7573 746f 6d2d 7661 6c75 65",
                  ":path: /index.html\n"
                  ":authority: www.example.com\n"
                  ":method: GET\n"
                  ":scheme: https\n"
                  "custom-key: custom-value\n",
                  0},
             }},
        Test{"RfcTestD4",
             {},
             {},
             {
                 // D.4.1
                 {"8286 8441 8cf1 e3c2 e5f2 3a6b a0ab 90f4"
                  "ff",
                  ":path: /\n"
                  ":authority: www.example.com\n"
                  ":method: GET\n"
                  ":scheme: http\n",
                  0},
                 // D.4.2
                 {"8286 84be 5886 a8eb 1064 9cbf",
                  ":path: /\n"
                  ":authority: www.example.com\n"
                  ":method: GET\n"
                  ":scheme: http\n"
                  "cache-control: no-cache\n",
                  0},
                 // D.4.3
                 {"8287 85bf 4088 25a8 49e9 5ba9 7d7f 8925"
                  "a849 e95b b8e8 b4bf",
                  ":path: /index.html\n"
                  ":authority: www.example.com\n"
                  ":method: GET\n"
                  ":scheme: https\n"
                  "custom-key: custom-value\n",
                  0},
             }},
        Test{"RfcTestD5",
             {256},
             {},
             {
                 // D.5.1
                 {"4803 3330 3258 0770 7269 7661 7465 611d"
                  "4d6f 6e2c 2032 3120 4f63 7420 3230 3133"
                  "2032 303a 3133 3a32 3120 474d 546e 1768"
                  "7474 7073 3a2f 2f77 7777 2e65 7861 6d70"
                  "6c65 2e63 6f6d",
                  ":status: 302\n"
                  "cache-control: private\n"
                  "date: Mon, 21 Oct 2013 20:13:21 GMT\n"
                  "location: https://www.example.com\n",
                  0},
                 // D.5.2
                 {"4803 3330 37c1 c0bf",
                  ":status: 307\n"
                  "cache-control: private\n"
                  "date: Mon, 21 Oct 2013 20:13:21 GMT\n"
                  "location: https://www.example.com\n",
                  0},
                 // D.5.3
                 {"88c1 611d 4d6f 6e2c 2032 3120 4f63 7420"
                  "3230 3133 2032 303a 3133 3a32 3220 474d"
                  "54c0 5a04 677a 6970 7738 666f 6f3d 4153"
                  "444a 4b48 514b 425a 584f 5157 454f 5049"
                  "5541 5851 5745 4f49 553b 206d 6178 2d61"
                  "6765 3d33 3630 303b 2076 6572 7369 6f6e"
                  "3d31",
                  ":status: 200\n"
                  "cache-control: private\n"
                  "date: Mon, 21 Oct 2013 20:13:22 GMT\n"
                  "location: https://www.example.com\n"
                  "content-encoding: gzip\n"
                  "set-cookie: foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; "
                  "version=1\n",
                  0},
             }},
        Test{"RfcTestD6",
             {256},
             {},
             {
                 // D.6.1
                 {"4882 6402 5885 aec3 771a 4b61 96d0 7abe"
                  "9410 54d4 44a8 2005 9504 0b81 66e0 82a6"
                  "2d1b ff6e 919d 29ad 1718 63c7 8f0b 97c8"
                  "e9ae 82ae 43d3",
                  ":status: 302\n"
                  "cache-control: private\n"
                  "date: Mon, 21 Oct 2013 20:13:21 GMT\n"
                  "location: https://www.example.com\n",
                  0},
                 // D.6.2
                 {"4883 640e ffc1 c0bf",
                  ":status: 307\n"
                  "cache-control: private\n"
                  "date: Mon, 21 Oct 2013 20:13:21 GMT\n"
                  "location: https://www.example.com\n",
                  0},
                 // D.6.3
                 {"88c1 6196 d07a be94 1054 d444 a820 0595"
                  "040b 8166 e084 a62d 1bff c05a 839b d9ab"
                  "77ad 94e7 821d d7f2 e6c7 b335 dfdf cd5b"
                  "3960 d5af 2708 7f36 72c1 ab27 0fb5 291f"
                  "9587 3160 65c0 03ed 4ee5 b106 3d50 07",
                  ":status: 200\n"
                  "cache-control: private\n"
                  "date: Mon, 21 Oct 2013 20:13:22 GMT\n"
                  "location: https://www.example.com\n"
                  "content-encoding: gzip\n"
                  "set-cookie: foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; "
                  "version=1\n",
                  0},
             }},
        Test{"IllegalHpackTableGrowth",
             {},
             {1024},
             {{"3fc43fc4", absl::InternalError("Attempt to make hpack table"),
               kFailureIsConnectionError}}},
        Test{"FuzzerFoundInvalidHpackIndexFuzzerFound1",
             {},
             {},
             {{"3ba4a41007f0a40f2d62696e8b632a5b29a40fa4a4281007f0",
               absl::InternalError("Invalid HPACK index received"),
               kFailureIsConnectionError}}},
        Test{"FuzzerFoundMultipleTableSizeChanges1",
             {},
             {},
             {{"2aa41007f0a40f2d62696e8163a41f1f00275bf0692862a4dbf0f00963",
               absl::InternalError(
                   "More than two max table size changes in a single frame"),
               kFailureIsConnectionError}}},
        Test{"FuzzerFoundIllegalHeaderKey1",
             {},
             {},
             {{"2aa41007f0a40f2d62696e8363271f00275bf06928626e2d213fa40fdbf0212"
               "8215cf00963",
               absl::InternalError("Illegal header key"), 0}}},
        Test{"FuzzerFoundMultipleTableSizeChanges2",
             {},
             {},
             {{"a4a41007f0a40f2d62696e8b635b29282d2762696e3b0921213fa41fdbf0211"
               "007f07b282d62696ef009215c0921e51fe91b3b3f47ed5b282821215cf0",
               absl::InternalError(
                   "More than two max table size changes in a single frame"),
               kFailureIsConnectionError}}},
        Test{
            "FuzzerFoundInterOverflow1",
            {},
            {},
            {{"696969696969696969696969696969696969696969696969696969696969696"
              "969696969696969696969696969696969696969696969696969696969696969"
              "6969696969696969696969696969bababababababababababababababababab"
              "abababababababababababababababababababababababababababababababa"
              "bababababababababababababababababababababababababababababababab"
              "abababababaa4a41007f0a40f2d62696e8bffffffffffffffffffffffffffff"
              "ffffffffffff632a5b29a428a42d0fdbf027f0628363696e092121",
              absl::InternalError("integer overflow in hpack integer decoding"),
              kEndOfHeaders | kFailureIsConnectionError}}},
        Test{"StatusIsAnInteger",
             {},
             {},
             {{"0e 00 00 df",
               absl::InternalError("Error parsing ':status' metadata"), 0}}},
        Test{"BinaryMetadataFromBase64",
             {},
             {},
             {
                 // Binary metadata: created using:
                 // tools/codegen/core/gen_header_frame.py
                 //    --compression inc --no_framing --output hexstr
                 //    < test/core/transport/chttp2/binary-metadata.headers
                 {"40 09 61 2e 62 2e 63 2d 62 69 6e 0c 62 32 31 6e 4d 6a 41 79 "
                  "4d 51 3d 3d",
                  "a.b.c-bin: omg2021\n", 0},
             }},
        Test{"Base64LegalEncoding",
             {},
             {},
             {
                 // Binary metadata: created using:
                 // tools/codegen/core/gen_header_frame.py
                 //    --compression inc --no_framing --output hexstr
                 //    < test/core/transport/chttp2/bad-base64.headers
                 {"4009612e622e632d62696e1c6c75636b696c7920666f722075732c206974"
                  "27732074756573646179",
                  absl::InternalError("Error parsing 'a.b.c-bin' metadata: "
                                      "illegal base64 encoding"),
                  0},
                 {"be",
                  absl::InternalError("Error parsing 'a.b.c-bin' metadata: "
                                      "illegal base64 encoding"),
                  kEndOfHeaders},
                 {"82", ":method: GET\n", 0},
             }},
        Test{"Base64LegalEncodingWorksAfterFailure",
             {},
             {},
             {
                 // Binary metadata: created using:
                 // tools/codegen/core/gen_header_frame.py
                 //    --compression inc --no_framing --output hexstr
                 //    < test/core/transport/chttp2/bad-base64.headers
                 {"4009612e622e632d62696e1c6c75636b696c7920666f722075732c206974"
                  "27732074756573646179",
                  absl::InternalError("Error parsing 'a.b.c-bin' metadata: "
                                      "illegal base64 encoding"),
                  0},
                 {"be",
                  absl::InternalError("Error parsing 'a.b.c-bin' metadata: "
                                      "illegal base64 encoding"),
                  0},
                 {"400e636f6e74656e742d6c656e6774680135",
                  absl::InternalError("Error parsing 'a.b.c-bin' metadata: "
                                      "illegal base64 encoding"),
                  kEndOfHeaders},
                 {"be", "content-length: 5\n", 0},
             }},
        Test{"Base64LegalEncodingWorksAfterFailure2",
             {},
             {},
             {
                 {// Generated with: tools/codegen/core/gen_header_frame.py
                  // --compression inc --output hexstr --no_framing <
                  // test/core/transport/chttp2/MiXeD-CaSe.headers
                  "400a4d695865442d436153651073686f756c64206e6f74207061727365",
                  absl::InternalError("Illegal header key: MiXeD-CaSe"), 0},
                 // Binary metadata: created using:
                 // tools/codegen/core/gen_header_frame.py
                 //    --compression inc --no_framing --output hexstr
                 //    < test/core/transport/chttp2/bad-base64.headers
                 {"4009612e622e632d62696e1c6c75636b696c7920666f722075732c206974"
                  "27732074756573646179",
                  absl::InternalError("Illegal header key: MiXeD-CaSe"), 0},
                 {"be", absl::InternalError("Illegal header key: MiXeD-CaSe"),
                  0},
                 {"400e636f6e74656e742d6c656e6774680135",
                  absl::InternalError("Illegal header key: MiXeD-CaSe"),
                  kEndOfHeaders},
                 {"be", "content-length: 5\n", 0},
                 {"bf",
                  absl::InternalError("Error parsing 'a.b.c-bin' metadata: "
                                      "illegal base64 encoding"),
                  0},
                 // Only the first error in each frame is reported, so we should
                 // still see the same error here...
                 {"c0",
                  absl::InternalError("Error parsing 'a.b.c-bin' metadata: "
                                      "illegal base64 encoding"),
                  kEndOfHeaders},
                 // ... but if we look at the next frame we should see the
                 // stored error
                 {"c0", absl::InternalError("Illegal header key: MiXeD-CaSe"),
                  kEndOfHeaders},
             }},
        Test{"TeIsTrailers",
             {},
             {},
             {// created using:
              // tools/codegen/core/gen_header_frame.py
              //    --compression inc --no_framing --output hexstr
              //    < test/core/transport/chttp2/bad-te.headers
              {"400274650767617262616765",
               absl::InternalError("Error parsing 'te' metadata"), 0},
              {"be", absl::InternalError("Error parsing 'te' metadata"), 0}}},
        Test{"MetadataSizeLimitCheck",
             {},
             128,
             {
                 {// Generated with: tools/codegen/core/gen_header_frame.py
                  // --compression inc --output hexstr --no_framing <
                  // test/core/transport/chttp2/large-metadata.headers
                  "40096164616c64726964610a6272616e64796275636b40086164616c6772"
                  "696d04746f6f6b4008616d6172616e74680a6272616e64796275636b4008"
                  "616e67656c6963610762616767696e73",
                  absl::ResourceExhaustedError(
                      "received metadata size exceeds hard limit"),
                  kEndOfHeaders},
                 // Should be able to look up the added elements individually
                 // (do not corrupt the hpack table test!)
                 {"be", "angelica: baggins\n", kEndOfHeaders},
                 {"bf", "amaranth: brandybuck\n", kEndOfHeaders},
                 {"c0", "adalgrim: took\n", kEndOfHeaders},
                 {"c1", "adaldrida: brandybuck\n", kEndOfHeaders},
                 // But not as a whole - that exceeds metadata limits for one
                 // request again
                 {"bebfc0c1",
                  absl::ResourceExhaustedError(
                      "received metadata size exceeds hard limit"),
                  0},
             }},
        Test{"HuffmanTrueBinaryMetadataSizeLimit",
             {},
             38,
             {{"0005782d62696e82ffc7",
               absl::ResourceExhaustedError(
                   "received metadata size exceeds hard limit"),
               kEndOfHeaders}}},
        Test{
            "SingleByteBE",
            {},
            {},
            {{"be", absl::InternalError("Invalid HPACK index received"),
              kFailureIsConnectionError}},
        },
        Test{
            "SingleByte80",
            {},
            {},
            {{"80", absl::InternalError("Illegal hpack op code"),
              kFailureIsConnectionError}},
        },
        Test{
            "SingleByte29",
            {},
            {},
            {{"29", "", kFailureIsConnectionError}},
        },
        Test{
            "EmptyWithPriority",
            {},
            {},
            {{"", "", kWithPriority}},
        },
        Test{
            "SingleByteF5",
            {},
            {},
            {{"f5", absl::InternalError("Invalid HPACK index received"),
              kFailureIsConnectionError}},
        },
        Test{
            "SingleByte0f",
            {},
            {},
            {{"0f", "", 0}},
        },
        Test{
            "SingleByte7f",
            {},
            {},
            {{"7f", "", 0}},
        },
        Test{
            "FuzzerCoverage1bffffff7c1b",
            {},
            {},
            {{"1bffffff7c1b",
              absl::ResourceExhaustedError(
                  "received metadata size exceeds hard limit"),
              0}},
        },
        Test{
            "FuzzerCoverageffffffffff00ff",
            {},
            {},
            {{"ffffffffff00ff",
              absl::InternalError("Invalid HPACK index received"),
              kFailureIsConnectionError}},
        },
        Test{
            "FuzzerCoverageIntegerOverflow2",
            {},
            {},
            {{"ff8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8"
              "d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d"
              "8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8d8"
              "d8d8d8d8d8d8d8d",
              absl::InternalError("integer overflow in hpack integer decoding"),
              kFailureIsConnectionError}}},
        Test{
            "FuzzerCoverageMetadataLimits",
            {},
            {9},
            {{"3f66726161616161616161616161616161616161616161616161616161616161"
              "6161616161616161616161616161616161616161616161616161616161616161"
              "6161616161616161616161616161616161616161616161616161616161616161"
              "616161616161616161616161616161616161616161305c3030305c3030305c30"
              "30305c3030305c3030305c3030305c3030305c3030305c3030305c3030305c30"
              "30305c3030305c3030305c3030305c3030305c3030305c3030305c3030305c",
              absl::ResourceExhaustedError(
                  "received metadata size exceeds hard limit"),
              kWithPriority}}},
        Test{
            "FuzzerCoverageMetadataLimits_InvalidValues",
            {},
            {9},
            {{"3f6672616d6573207ba2020656e645f6f665f686561646572733a2074727565a"
              "2020656e645f6f665f73747265616d3a2074727565a202073746f705f6275666"
              "66572696e675f61667465725f7365676d656e74733a2039a202070617273653a"
              "20225c3030305c3030305c3030305c3030305c3030305c3030305c3030305c30"
              "30305c3030305c3030305c3030305c3030305c3030305c3030305c3030305c30"
              "30305c3030305c3030305c3030305c3030305c3030305c3030305c3030305c",
              absl::InternalError("Illegal header value: from"),
              kWithPriority}}},
        Test{"FuzzerCoverage52046772706300073a737461747573033230300e7f",
             {},
             {},
             {{"52046772706300073a737461747573033230300e7f",
               ":status: 200\naccept-ranges: grpc\n", 0}}},
        Test{"FuzzerCoveragea4a41007f0a40f2d62696e8beda42d5b63272129a410626907",
             {},
             {},
             {{"a4a41007f0a40f2d62696e8beda42d5b63272129a410626907",
               absl::InternalError("Illegal header key"), 0}}},
        Test{
            "HpackTableSizeWithBase64",
            // haiku segment: 149bytes*2, a:a segment: 34 bytes
            // So we arrange for one less than the total so we force a hpack
            // table overflow
            {149 * 2 + 34 - 1},
            {},
            {
                {// Generated with: tools/codegen/core/gen_header_frame.py
                 // --compression inc --output hexstr --no_framing <
                 // test/core/transport/chttp2/long-base64.headers
                 "4005782d62696e70516d467a5a545930494756755932396b6157356e4f67"
                 "704a644342305957746c6379426961573568636e6b675a47463059534268"
                 "626d5167625746725a584d6761585167644756346443344b56584e6c5a6e5"
                 "67349475a766369427a644739796157356e49475a706247567a4c673d3d",
                 // Haiku by Bard.
                 "x-bin: Base64 encoding:\nIt takes binary data and makes it "
                 "text.\nUseful for storing files.\n",
                 0},
                // Should go into the hpack table (x-bin: ... is 149 bytes long
                // by hpack rules)
                {"be",
                 "x-bin: Base64 encoding:\nIt takes binary data and "
                 "makes it text.\nUseful for storing files.\n",
                 0},
                // Add another copy
                {"4005782d62696e70516d467a5a545930494756755932396b6157356e4f67"
                 "704a644342305957746c6379426961573568636e6b675a47463059534268"
                 "626d5167625746725a584d6761585167644756346443344b56584e6c5a6e5"
                 "67349475a766369427a644739796157356e49475a706247567a4c673d3d",
                 "x-bin: Base64 encoding:\nIt takes binary data and makes it "
                 "text.\nUseful for storing files.\n",
                 0},
                // 149*2 == 298, so we should have two copies in the hpack table
                {"bebf",
                 "x-bin: Base64 encoding:\nIt takes binary data and makes it "
                 "text.\nUseful for storing files.\n"
                 "x-bin: Base64 encoding:\nIt takes binary data and makes it "
                 "text.\nUseful for storing files.\n",
                 0},
                // Add some very short headers (should push the first long thing
                // out)
                // Generated with: tools/codegen/core/gen_header_frame.py
                // --compression inc --output hexstr --no_framing <
                // test/core/transport/chttp2/short.headers
                {"4001610161", "a: a\n", 0},
                // First two entries should be what was just pushed and then one
                // long entry
                {"bebf",
                 "a: a\nx-bin: Base64 encoding:\nIt takes binary data and "
                 "makes "
                 "it text.\nUseful for storing files.\n",
                 0},
                // Third entry should be improbable (it's no longer in the
                // table!)
                {"c0", absl::InternalError("Invalid HPACK index received"),
                 kFailureIsConnectionError},
            }},
        Test{
            "HpackTableSizeWithBase64AndHuffman",
            // haiku segment: 149bytes*2, a:a segment: 34 bytes
            // So we arrange for one less than the total so we force a hpack
            // table overflow
            {149 * 2 + 34 - 1},
            {},
            {
                {// Generated with: tools/codegen/core/gen_header_frame.py
                 // --compression inc --output hexstr --no_framing --huff <
                 // test/core/transport/chttp2/long-base64.headers
                 "4005782d62696edbd94e1f7fbbf983262e36f313fd47c9bab54d5e592f5d0"
                 "73e49a09eae987c9b9c95759bf7161073dd7678e9d9347cb0d9fbf9a261fe"
                 "6c9a4c5c5a92f359b8fe69a3f6ae28c98bf7b90d77dc989ff43e4dd59317e"
                 "d71e2e3ef3cd041",
                 // Haiku by Bard.
                 "x-bin: Base64 encoding:\nIt takes binary data and makes it "
                 "text.\nUseful for storing files.\n",
                 0},
                // Should go into the hpack table (x-bin: ... is 149 bytes long
                // by hpack rules)
                {"be",
                 "x-bin: Base64 encoding:\nIt takes binary data and "
                 "makes it text.\nUseful for storing files.\n",
                 0},
                // Add another copy
                {"4005782d62696edbd94e1f7fbbf983262e36f313fd47c9bab54d5e592f5d0"
                 "73e49a09eae987c9b9c95759bf7161073dd7678e9d9347cb0d9fbf9a261fe"
                 "6c9a4c5c5a92f359b8fe69a3f6ae28c98bf7b90d77dc989ff43e4dd59317e"
                 "d71e2e3ef3cd041",
                 "x-bin: Base64 encoding:\nIt takes binary data and makes it "
                 "text.\nUseful for storing files.\n",
                 0},
                // 149*2 == 298, so we should have two copies in the hpack table
                {"bebf",
                 "x-bin: Base64 encoding:\nIt takes binary data and makes it "
                 "text.\nUseful for storing files.\n"
                 "x-bin: Base64 encoding:\nIt takes binary data and makes it "
                 "text.\nUseful for storing files.\n",
                 0},
                // Add some very short headers (should push the first long thing
                // out)
                // Generated with: tools/codegen/core/gen_header_frame.py
                // --compression inc --output hexstr --no_framing <
                // test/core/transport/chttp2/short.headers
                {"4001610161", "a: a\n", 0},
                // First two entries should be what was just pushed and then one
                // long entry
                {"bebf",
                 "a: a\nx-bin: Base64 encoding:\nIt takes binary data and "
                 "makes "
                 "it text.\nUseful for storing files.\n",
                 0},
                // Third entry should be improbable (it's no longer in the
                // table!)
                {"c0", absl::InternalError("Invalid HPACK index received"),
                 kFailureIsConnectionError},
            }},
        Test{"SingleByte7a", {}, {}, {{"7a", "", 0}}},
        Test{"SingleByte60",
             {},
             {},
             {{"60",
               absl::InternalError("Incomplete header at the end of a "
                                   "header/continuation sequence"),
               kEndOfStream | kFailureIsConnectionError}}},
        Test{"FuzzerFoundMultipleTableSizeChanges3",
             {},
             {},
             {{"89", ":status: 204\n", 0},
              {"89", ":status: 204\n", 0},
              {"393939393939393939393939393939393939393939",
               absl::InternalError(
                   "More than two max table size changes in a single frame"),
               kFailureIsConnectionError}}},
        Test{"FuzzerCoverage4005782d62696edbd94e1f7etc",
             {},
             {},
             {{"4005782d62696edbd94e1f7fbbf983267e36a313fd47c9bab54d5e592f5d",
               "", 0}}},
        Test{"FuzzerCoverage72656672657368",
             {},
             {},
             {{"72656672657368", "", 0}}},
        Test{"FuzzerCoverage66e6645f74Then66645f74",
             {},
             {},
             {{"66e6645f74", "", 0}, {"66645f74", "", 0}}},
        Test{
            "MixedCaseHeadersAreStreamErrors",
            {},
            {},
            {{// Generated with: tools/codegen/core/gen_header_frame.py
              // --compression inc --output hexstr --no_framing <
              // test/core/transport/chttp2/MiXeD-CaSe.headers
              "400a4d695865442d436153651073686f756c64206e6f74207061727365",
              absl::InternalError("Illegal header key: MiXeD-CaSe"), 0},
             {// Looking up with hpack indices should work, but also return
              // error
              "be", absl::InternalError("Illegal header key: MiXeD-CaSe"), 0}}},
        Test{
            "FuzzerCoverageIntegerOverflow3",
            {},
            {},
            {{"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
              absl::InternalError("integer overflow in hpack integer decoding"),
              kFailureIsConnectionError}}},
        Test{"Dadadadadada",
             {},
             {},
             {{"dadadadadadadadadadadadadadadadadadadadadadadadadadadadadadadad"
               "adadadadadadadadadadadadadadadadadadadadadadadadadadadadadadada"
               "dadadadadadadadadadadadadadadadadadadadadadadadadadadadadadadad"
               "adadadadadadadadadadadadadadadadadadada",
               absl::InternalError("Invalid HPACK index received"),
               kWithPriority | kFailureIsConnectionError}}},
        Test{"MaliciousVarintEncoding",
             {},
             {},
             {{"1f80808080808080808080808080808080808080808080808080808080",
               absl::InternalError(
                   "Malicious varint encoding detected in HPACK stream"),
               kFailureIsConnectionError}}},
        Test{"InvalidHeaderValueWithCRLF",
             {},
             {},
             {{"00017804610d0a62",
               absl::InternalError("Illegal header value: x"), 0}}}),
    NameFromConfig);

class MockMitigationEngine : public MitigationEngine {
 public:
  enum class Behavior {
    kNone,
    kRejectRpc,
    kCloseConnection,
    kDiscardMetadata,
    kDiscardBadValueOnly,
    kDiscardValueOnly,
    kDiscardTeHeader,
  };
  explicit MockMitigationEngine(Behavior behavior = Behavior::kNone)
      : behavior_(behavior) {}

  std::optional<Action> EvaluateIncomingConnection(
      const EvaluateArgs& /*args*/) override {
    return std::nullopt;
  }

  std::optional<Action> EvaluateIncomingMetadata(
      absl::string_view key, absl::string_view value,
      const EvaluateArgs& args) override {
    last_incoming_peer_address_ = std::string(args.peer_address);
    if (behavior_ == Behavior::kRejectRpc && key == "custom-key") {
      return Action::kRejectRpc;
    }
    if (behavior_ == Behavior::kDiscardMetadata && key == "custom-key") {
      return Action::kDiscardMetadata;
    }
    if (behavior_ == Behavior::kDiscardBadValueOnly && key == "custom-key" &&
        (value == "bad-val" || value == "a\r\nb")) {
      return Action::kDiscardMetadata;
    }
    if (behavior_ == Behavior::kDiscardValueOnly && value == "bad-val") {
      return Action::kDiscardMetadata;
    }
    if (behavior_ == Behavior::kDiscardTeHeader && key == "te") {
      return Action::kDiscardMetadata;
    }
    return std::nullopt;
  }

  std::optional<Action> EvaluateAllIncomingMetadata(
      const grpc_metadata_batch& metadata, const EvaluateArgs& args) override {
    last_all_incoming_peer_address_ = std::string(args.peer_address);
    std::string buffer;
    saw_custom_key_in_all_metadata_ =
        metadata.GetStringValue("custom-key", &buffer).has_value();
    saw_path_in_all_metadata_ =
        metadata.GetStringValue(":path", &buffer).has_value();
    if (behavior_ == Behavior::kCloseConnection) {
      return Action::kCloseConnection;
    }
    return std::nullopt;
  }

  absl::string_view last_incoming_peer_address() const {
    return last_incoming_peer_address_;
  }
  absl::string_view last_all_incoming_peer_address() const {
    return last_all_incoming_peer_address_;
  }
  bool saw_custom_key_in_all_metadata() const {
    return saw_custom_key_in_all_metadata_;
  }
  bool saw_path_in_all_metadata() const { return saw_path_in_all_metadata_; }

 private:
  Behavior behavior_;
  std::string last_incoming_peer_address_;
  std::string last_all_incoming_peer_address_;
  bool saw_custom_key_in_all_metadata_ = false;
  bool saw_path_in_all_metadata_ = false;
};

class MitigationEngineParseTest : public ::testing::Test {
 protected:
  void SetUp() override {
    grpc_init();
    parser_ = std::make_unique<HPackParser>();
  }
  void TearDown() override {
    ExecCtx exec_ctx;
    parser_.reset();
    grpc_shutdown();
  }
  std::unique_ptr<HPackParser> parser_;
};

TEST_F(MitigationEngineParseTest, RejectRpc) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kRejectRpc);
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::None, HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());

  auto input =
      ParseHexstring("400a637573746f6d2d6b65790d637573746f6d2d686561646572");

  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);

  EXPECT_FALSE(err.ok());
  intptr_t stream_id;
  EXPECT_TRUE(
      grpc_error_get_int(err, StatusIntProperty::kStreamId, &stream_id));

  grpc_status_code code;
  std::string message;
  grpc_error_get_status(err, Timestamp::InfFuture(), &code, &message, nullptr,
                        nullptr);
  EXPECT_EQ(code, GRPC_STATUS_INTERNAL);
  EXPECT_THAT(message, ::testing::HasSubstr(
                           "Mitigation engine triggered action Reject RPC for "
                           "key: custom-key"));
}

TEST_F(MitigationEngineParseTest, CloseConnection) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kCloseConnection);
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());

  auto input =
      ParseHexstring("400a637573746f6d2d6b65790d637573746f6d2d686561646572");

  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);

  EXPECT_FALSE(err.ok());
  intptr_t stream_id;
  EXPECT_FALSE(
      grpc_error_get_int(err, StatusIntProperty::kStreamId, &stream_id));

  grpc_status_code code;
  std::string message;
  grpc_error_get_status(err, Timestamp::InfFuture(), &code, &message, nullptr,
                        nullptr);
  EXPECT_EQ(code, GRPC_STATUS_INTERNAL);
  EXPECT_THAT(message,
              ::testing::HasSubstr(
                  "Mitigation engine triggered action Close Connection"));
}

TEST_F(MitigationEngineParseTest, DiscardMetadata) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardMetadata);
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  // Input contains:
  // 1. custom-key: custom-header (Should be discarded)
  // 2. :path: /sample/path (Should be kept)
  Slice input = ParseHexstring(
      "400a637573746f6d2d6b65790d637573746f6d2d686561646572"
      "040c2f73616d706c652f70617468");
  absl::BitGen bitgen;
  grpc_error_handle err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  // Parsing should succeed because we continue parsing after dropping the
  // header
  EXPECT_TRUE(err.ok()) << err;
  // Verify that custom-key is discarded and :path: is kept.
  bool custom_key_found = false;
  bool path_found = false;
  std::string path_value;

  b.Log([&](absl::string_view key, absl::string_view value) {
    if (key == "custom-key") {
      custom_key_found = true;
    }
    if (key == ":path") {
      path_found = true;
      path_value = std::string(value);
    }
  });

  EXPECT_FALSE(custom_key_found) << "custom-key should have been discarded!";
  EXPECT_TRUE(path_found) << ":path should have been kept!";
  EXPECT_EQ(path_value, "/sample/path");
}

TEST_F(MitigationEngineParseTest, DiscardMetadataPersistsAcrossIndexedLookups) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardMetadata);
  absl::BitGen bitgen;

  // Frame 1: Incrementally index both headers:
  // - custom-key: custom-header (discarded, pushed to index 63 after kept-key)
  // - kept-key: kept-val (kept, at newest dynamic index 62)
  grpc_metadata_batch b1;
  parser_->BeginFrame(
      &b1, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame1 = ParseHexstring(
      "400a637573746f6d2d6b65790d637573746f6d2d686561646572"
      "40086b6570742d6b6579086b6570742d76616c");
  EXPECT_TRUE(
      parser_->Parse(frame1.c_slice(), true, absl::BitGenRef(bitgen), nullptr)
          .ok());
  parser_->FinishFrame();

  // Frame 2: Reference index 63 (0xbf -> custom-key) and index 62 (0xbe ->
  // kept-key) via HPACK Indexed Header Field representations.
  grpc_metadata_batch b2;
  parser_->BeginFrame(
      &b2, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{3, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame2 = ParseHexstring("bfbe");
  grpc_error_handle err2 =
      parser_->Parse(frame2.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err2.ok()) << err2;

  std::string buffer;
  EXPECT_EQ(b2.GetStringValue("custom-key", &buffer), std::nullopt);
  EXPECT_EQ(b2.GetStringValue("kept-key", &buffer), "kept-val");
}

TEST_F(MitigationEngineParseTest,
       DiscardMetadataIndexedKeyWithNewAllowedValueIsKept) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardBadValueOnly);
  absl::BitGen bitgen;

  // Frame 1: custom-key: bad-val (incrementally indexed at dynamic index 62,
  // discarded).
  grpc_metadata_batch b1;
  parser_->BeginFrame(
      &b1, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame1 = ParseHexstring("400a637573746f6d2d6b6579076261642d76616c");
  EXPECT_TRUE(
      parser_->Parse(frame1.c_slice(), true, absl::BitGenRef(bitgen), nullptr)
          .ok());
  parser_->FinishFrame();
  std::string buffer;
  EXPECT_EQ(b1.GetStringValue("custom-key", &buffer), std::nullopt);

  // Frame 2: Literal Header with Incremental Indexing using Indexed Name 62
  // (0x7e = 0x40 | 62 -> custom-key) and new value "good-val".
  grpc_metadata_batch b2;
  parser_->BeginFrame(
      &b2, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{3, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame2 = ParseHexstring("7e08676f6f642d76616c");
  grpc_error_handle err2 =
      parser_->Parse(frame2.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err2.ok()) << err2;
  EXPECT_EQ(b2.GetStringValue("custom-key", &buffer), "good-val");
}

TEST_F(MitigationEngineParseTest, DiscardMetadataSkipsTraitValueParse) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardTeHeader);
  absl::BitGen bitgen;

  // "te: garbage" normally triggers MetadataParseError in
  // grpc_metadata_batch::Parse; discarding it should skip trait parsing and let
  // the request succeed.
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice input = ParseHexstring(
      "400274650767617262616765"
      "040c2f73616d706c652f70617468");
  grpc_error_handle err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok()) << err;

  std::string buffer;
  EXPECT_EQ(b.GetStringValue("te", &buffer), std::nullopt);
  EXPECT_EQ(b.GetStringValue(":path", &buffer), "/sample/path");
}

TEST_F(MitigationEngineParseTest,
       DiscardMetadataSkipsIllegalNonBinaryValueValidation) {
  ASSERT_TRUE(IsOptimization05Enabled());
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardBadValueOnly);
  absl::BitGen bitgen;

  // Frame 1: Incrementally index "custom-key: a\r\nb" (illegal CRLF in
  // non-binary header value under optimization_05, matched and discarded)
  // followed by ":path: /sample/path".
  grpc_metadata_batch b1;
  parser_->BeginFrame(
      &b1, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame1 = ParseHexstring(
      "400a637573746f6d2d6b657904610d0a62"
      "040c2f73616d706c652f70617468");
  grpc_error_handle err1 =
      parser_->Parse(frame1.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err1.ok()) << err1;
  parser_->FinishFrame();

  std::string buffer;
  EXPECT_EQ(b1.GetStringValue("custom-key", &buffer), std::nullopt);
  EXPECT_EQ(b1.GetStringValue(":path", &buffer), "/sample/path");

  // Frame 2: Reference dynamic index 62 (0xbe -> discarded "custom-key") via
  // HPACK Indexed Header Field representation; should remain discarded without
  // replaying an InvalidMetadataError.
  grpc_metadata_batch b2;
  parser_->BeginFrame(
      &b2, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{3, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame2 = ParseHexstring("be");
  grpc_error_handle err2 =
      parser_->Parse(frame2.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err2.ok()) << err2;
  parser_->FinishFrame();
  EXPECT_EQ(b2.GetStringValue("custom-key", &buffer), std::nullopt);

  // Frame 3: Reuse dynamic index 62's key (0x7e -> "custom-key") with a new
  // legal value "good-val"; should succeed and be kept.
  grpc_metadata_batch b3;
  parser_->BeginFrame(
      &b3, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{5, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame3 = ParseHexstring("7e08676f6f642d76616c");
  grpc_error_handle err3 =
      parser_->Parse(frame3.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err3.ok()) << err3;
  parser_->FinishFrame();
  EXPECT_EQ(b3.GetStringValue("custom-key", &buffer), "good-val");

  // Frame 4: A non-discarded illegal value "c\r\nd" for "custom-key" must still
  // fail ValidateNonBinaryHeaderValueIsLegal.
  grpc_metadata_batch b4;
  parser_->BeginFrame(
      &b4, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{7, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame4 = ParseHexstring("000a637573746f6d2d6b657904630d0a64");
  grpc_error_handle err4 =
      parser_->Parse(frame4.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_FALSE(err4.ok());
  grpc_status_code code;
  std::string message;
  grpc_error_get_status(err4, Timestamp::InfFuture(), &code, &message, nullptr,
                        nullptr);
  EXPECT_EQ(code, GRPC_STATUS_INTERNAL);
  EXPECT_THAT(message, HasSubstr("Illegal header value: custom-key"));
}

TEST_F(MitigationEngineParseTest,
       DiscardMetadataIndexedIllegalKeyWithAllowedValueStillRejected) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardValueOnly);
  absl::BitGen bitgen;

  // Frame 1: Incrementally index "BAD-KEY: bad-val" at dynamic index 62.
  // ValidateKey rejects the uppercase key on this stream, while the value-only
  // mitigation rule discards the metadata entry.
  grpc_metadata_batch b1;
  parser_->BeginFrame(
      &b1, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame1 = ParseHexstring("40074241442d4b4559076261642d76616c");
  grpc_error_handle err1 =
      parser_->Parse(frame1.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_FALSE(err1.ok());
  parser_->FinishFrame();

  std::string buffer;
  EXPECT_EQ(b1.GetStringValue("BAD-KEY", &buffer), std::nullopt);

  // Frame 2: Reference dynamic index 62 (0xbe) via HPACK Indexed Header Field
  // representation; the discarded entry remains discarded.
  grpc_metadata_batch b2;
  parser_->BeginFrame(
      &b2, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{3, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame2 = ParseHexstring("be");
  grpc_error_handle err2 =
      parser_->Parse(frame2.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err2.ok()) << err2;
  parser_->FinishFrame();
  EXPECT_EQ(b2.GetStringValue("BAD-KEY", &buffer), std::nullopt);

  // Frame 3: Reuse dynamic index 62's key (0x7e -> "BAD-KEY") with a
  // non-discarded value "good-val"; the illegal key must still be rejected.
  grpc_metadata_batch b3;
  parser_->BeginFrame(
      &b3, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{5, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice frame3 = ParseHexstring("7e08676f6f642d76616c");
  grpc_error_handle err3 =
      parser_->Parse(frame3.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_FALSE(err3.ok());
  intptr_t stream_id;
  EXPECT_TRUE(
      grpc_error_get_int(err3, StatusIntProperty::kStreamId, &stream_id));
  grpc_status_code code;
  std::string message;
  grpc_error_get_status(err3, Timestamp::InfFuture(), &code, &message, nullptr,
                        nullptr);
  EXPECT_EQ(code, GRPC_STATUS_INTERNAL);
  EXPECT_THAT(message, HasSubstr("Illegal header key: BAD-KEY"));
}

TEST_F(MitigationEngineParseTest, DiscardMetadataWithoutIndexing) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardMetadata);
  absl::BitGen bitgen;

  class TestLogSink : public absl::LogSink {
   public:
    void Send(const absl::LogEntry& entry) override {
      messages.emplace_back(entry.text_message());
    }
    std::vector<std::string> messages;
  } log_sink;
  absl::AddLogSink(&log_sink);
  grpc_tracer_set_enabled("chttp2_hpack_parser", 1);
  auto cleanup = absl::MakeCleanup([&log_sink] {
    grpc_tracer_set_enabled("chttp2_hpack_parser", 0);
    absl::RemoveLogSink(&log_sink);
  });

  // Opcode 0x00: Literal Header Field without Indexing (add_to_table == false)
  // for "custom-key: custom-header", followed by ":path: /sample/path".
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice input = ParseHexstring(
      "000a637573746f6d2d6b65790d637573746f6d2d686561646572"
      "040c2f73616d706c652f70617468");
  grpc_error_handle err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok()) << err;

  std::string buffer;
  EXPECT_EQ(b.GetStringValue("custom-key", &buffer), std::nullopt);
  EXPECT_EQ(b.GetStringValue(":path", &buffer), "/sample/path");
  EXPECT_EQ(parser_->hpack_table()->num_entries(), 0u);
  EXPECT_THAT(log_sink.messages,
              Contains(HasSubstr("HTTP:1:HDR:SVR: custom-key:  (discarded)")));
}

TEST_F(MitigationEngineParseTest,
       DiscardMetadataStillCountsTowardHardSizeLimit) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardMetadata);
  absl::BitGen bitgen;

  // "custom-key: custom-header" has transport_size = 10 + 13 + 32 = 55 bytes,
  // exceeding hard_limit = 40 even when discarded without indexing.
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, /*metadata_size_soft_limit=*/40, /*metadata_size_hard_limit=*/40,
      HPackParser::Boundary::EndOfHeaders, HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice input =
      ParseHexstring("000a637573746f6d2d6b65790d637573746f6d2d686561646572");
  grpc_error_handle err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_FALSE(err.ok());
  grpc_status_code code;
  std::string message;
  grpc_error_get_status(err, Timestamp::InfFuture(), &code, &message, nullptr,
                        nullptr);
  // NOLINTNEXTLINE(misc-include-cleaner)
  EXPECT_EQ(code, GRPC_STATUS_RESOURCE_EXHAUSTED);
  EXPECT_THAT(message, HasSubstr("received metadata size exceeds hard limit"));
}

TEST_F(MitigationEngineParseTest,
       DiscardMetadataExcludedFromEvaluateAllIncomingMetadata) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>(
      MockMitigationEngine::Behavior::kDiscardMetadata);
  absl::BitGen bitgen;

  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get());
  Slice input = ParseHexstring(
      "400a637573746f6d2d6b65790d637573746f6d2d686561646572"
      "040c2f73616d706c652f70617468");
  grpc_error_handle err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok()) << err;
  EXPECT_FALSE(engine->saw_custom_key_in_all_metadata());
  EXPECT_TRUE(engine->saw_path_in_all_metadata());
}

TEST_F(MitigationEngineParseTest, PeerAddressPassedCorrectly) {
  ExecCtx exec_ctx;
  auto engine = MakeRefCounted<MockMitigationEngine>();
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false},
      engine.get(), "ipv4:127.0.0.1:12345");

  auto input =
      ParseHexstring("400a637573746f6d2d6b65790d637573746f6d2d686561646572");

  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);

  EXPECT_TRUE(err.ok());
  EXPECT_EQ(engine->last_incoming_peer_address(), "ipv4:127.0.0.1:12345");
  EXPECT_EQ(engine->last_all_incoming_peer_address(), "ipv4:127.0.0.1:12345");
}

class HostAuthorityParseTest : public ::testing::Test {
 public:
  HostAuthorityParseTest() { grpc_init(); }
  ~HostAuthorityParseTest() override {
    {
      ExecCtx exec_ctx;
      parser_.reset();
    }
    grpc_shutdown();
  }

  void SetUp() override { parser_ = std::make_unique<HPackParser>(); }

 protected:
  std::unique_ptr<HPackParser> parser_;
};

TEST_F(HostAuthorityParseTest, AuthorityOnly) {
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // :authority: foo
  auto input = ParseHexstring("4103666f6f");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata())->as_string_view(), "foo");
  EXPECT_EQ(b.get_pointer(HostMetadata()), nullptr);
}

TEST_F(HostAuthorityParseTest, HostOnlyCopiedToAuthority) {
  if (!IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority experiment";
  }
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // host: bar
  auto input = ParseHexstring("6603626172");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata())->as_string_view(), "bar");
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "bar");
}

TEST_F(HostAuthorityParseTest, AuthorityThenHostPreservesBoth) {
  if (!IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority experiment";
  }
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // :authority: foo, host: bar
  auto input = ParseHexstring("4103666f6f6603626172");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata())->as_string_view(), "foo");
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "bar");
}

TEST_F(HostAuthorityParseTest, HostThenAuthorityPreservesBoth) {
  if (!IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority experiment";
  }
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // host: bar, :authority: foo
  auto input = ParseHexstring("66036261724103666f6f");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata())->as_string_view(), "foo");
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "bar");
}

TEST_F(HostAuthorityParseTest, DuplicateAuthorityRejected) {
  if (!IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority experiment";
  }
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // :authority: foo, :authority: baz
  auto input = ParseHexstring("4103666f6f410362617a");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_FALSE(err.ok());
  intptr_t stream_id;
  EXPECT_TRUE(
      grpc_error_get_int(err, StatusIntProperty::kStreamId, &stream_id));
  grpc_status_code code;
  std::string message;
  grpc_error_get_status(err, Timestamp::InfFuture(), &code, &message, nullptr,
                        nullptr);
  EXPECT_EQ(code, GRPC_STATUS_INTERNAL);
  EXPECT_THAT(message,
              ::testing::HasSubstr("Duplicate ':authority' header received"));
}

TEST_F(HostAuthorityParseTest, DuplicateHostRejected) {
  if (!IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority experiment";
  }
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // host: bar, host: baz
  auto input = ParseHexstring("6603626172660362617a");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_FALSE(err.ok());
  intptr_t stream_id;
  EXPECT_TRUE(
      grpc_error_get_int(err, StatusIntProperty::kStreamId, &stream_id));
  grpc_status_code code;
  std::string message;
  grpc_error_get_status(err, Timestamp::InfFuture(), &code, &message, nullptr,
                        nullptr);
  EXPECT_EQ(code, GRPC_STATUS_INTERNAL);
  EXPECT_THAT(message,
              ::testing::HasSubstr("Duplicate 'host' header received"));
}

TEST_F(HostAuthorityParseTest, DynamicTableHostPreservedAcrossStreams) {
  if (!IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority experiment";
  }
  ExecCtx exec_ctx;
  absl::BitGen bitgen;
  // Stream 1: sends literal with indexing "host: bar" (added to dynamic table
  // at index 62)
  grpc_metadata_batch b1;
  parser_->BeginFrame(
      &b1, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  auto input1 = ParseHexstring("6603626172");
  auto err1 =
      parser_->Parse(input1.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err1.ok());
  ASSERT_NE(b1.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b1.get_pointer(HttpAuthorityMetadata())->as_string_view(), "bar");
  ASSERT_NE(b1.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b1.get_pointer(HostMetadata())->as_string_view(), "bar");
  // Stream 2: references dynamic table index 62 (0xbe)
  grpc_metadata_batch b2;
  parser_->BeginFrame(
      &b2, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{3, HPackParser::LogInfo::kHeaders, false});
  auto input2 = ParseHexstring("be");
  auto err2 =
      parser_->Parse(input2.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err2.ok());
  ASSERT_NE(b2.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b2.get_pointer(HttpAuthorityMetadata())->as_string_view(), "bar");
  ASSERT_NE(b2.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b2.get_pointer(HostMetadata())->as_string_view(), "bar");
}

// "host" arrives in the HEADERS frame and ":authority" in the CONTINUATION
// frame. Canonicalization runs only once the whole header block is parsed, so
// ":authority" is not overwritten by "host", and both are preserved.
TEST_F(HostAuthorityParseTest, HostAndAuthorityAcrossContinuation) {
  if (!IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority experiment";
  }
  ExecCtx exec_ctx;
  absl::BitGen bitgen;
  grpc_metadata_batch b;
  // HEADERS: host: bar
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::None, HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  auto input1 = ParseHexstring("6603626172");
  EXPECT_TRUE(
      parser_->Parse(input1.c_slice(), true, absl::BitGenRef(bitgen), nullptr)
          .ok());
  // CONTINUATION: :authority: foo
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  auto input2 = ParseHexstring("4103666f6f");
  EXPECT_TRUE(
      parser_->Parse(input2.c_slice(), true, absl::BitGenRef(bitgen), nullptr)
          .ok());
  ASSERT_NE(b.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata())->as_string_view(), "foo");
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "bar");
}

// "host" arrives in both the HEADERS and CONTINUATION frames of one header
// block, which is rejected as a duplicate.
TEST_F(HostAuthorityParseTest, DuplicateHostAcrossContinuationRejected) {
  if (!IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority experiment";
  }
  ExecCtx exec_ctx;
  absl::BitGen bitgen;
  grpc_metadata_batch b;
  // HEADERS: host: bar
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::None, HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  auto input1 = ParseHexstring("6603626172");
  EXPECT_TRUE(
      parser_->Parse(input1.c_slice(), true, absl::BitGenRef(bitgen), nullptr)
          .ok());
  // CONTINUATION: host: baz
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  auto input2 = ParseHexstring("660362617a");
  auto err =
      parser_->Parse(input2.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_FALSE(err.ok());
  grpc_status_code code;
  std::string message;
  grpc_error_get_status(err, Timestamp::InfFuture(), &code, &message, nullptr,
                        nullptr);
  EXPECT_EQ(code, GRPC_STATUS_INTERNAL);
  EXPECT_THAT(message,
              ::testing::HasSubstr("Duplicate 'host' header received"));
}

TEST_F(HostAuthorityParseTest, HostOnlyNotRenamedOnClient) {
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, true});
  // host: bar
  auto input = ParseHexstring("6603626172");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "bar");
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata()), nullptr);
}

TEST_F(HostAuthorityParseTest, HostOnlyNotRenamedInTrailers) {
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kTrailers, false});
  // host: bar
  auto input = ParseHexstring("6603626172");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "bar");
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata()), nullptr);
}

// With the experiment disabled, the parser keeps both ":authority" and "host"
// as received.
TEST_F(HostAuthorityParseTest, ExperimentDisabledAuthorityAndHostPreserved) {
  if (IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority to be disabled";
  }
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // :authority: foo, host: bar
  auto input = ParseHexstring("4103666f6f6603626172");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata())->as_string_view(), "foo");
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "bar");
}

// With the experiment disabled, the parser does not rename "host" to
// ":authority" (the HTTP server filter does that later).
TEST_F(HostAuthorityParseTest, ExperimentDisabledHostOnlyNotRenamed) {
  if (IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority to be disabled";
  }
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // host: bar
  auto input = ParseHexstring("6603626172");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "bar");
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata()), nullptr);
}

// With the experiment disabled, duplicate ":authority" and "host" headers are
// accepted and the last value wins.
TEST_F(HostAuthorityParseTest, ExperimentDisabledDuplicatesAccepted) {
  if (IsMapHostHeaderToAuthorityEnabled()) {
    GTEST_SKIP() << "Requires map_host_header_to_authority to be disabled";
  }
  ExecCtx exec_ctx;
  grpc_metadata_batch b;
  parser_->BeginFrame(
      &b, 4096, 4096, HPackParser::Boundary::EndOfHeaders,
      HPackParser::Priority::None,
      HPackParser::LogInfo{1, HPackParser::LogInfo::kHeaders, false});
  // :authority: foo, :authority: baz, host: bar, host: baz
  auto input = ParseHexstring("4103666f6f410362617a6603626172660362617a");
  absl::BitGen bitgen;
  auto err =
      parser_->Parse(input.c_slice(), true, absl::BitGenRef(bitgen), nullptr);
  EXPECT_TRUE(err.ok());
  ASSERT_NE(b.get_pointer(HttpAuthorityMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HttpAuthorityMetadata())->as_string_view(), "baz");
  ASSERT_NE(b.get_pointer(HostMetadata()), nullptr);
  EXPECT_EQ(b.get_pointer(HostMetadata())->as_string_view(), "baz");
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  grpc_core::ForceEnableExperiment("optimization_05", true);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

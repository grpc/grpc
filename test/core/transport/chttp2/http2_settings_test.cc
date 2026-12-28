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

#include "src/core/ext/transport/chttp2/transport/http2_settings.h"

#include <grpc/grpc.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/slice.h>
#include <grpc/slice_buffer.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_handshaker.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_manager.h"
#include "src/core/filter/filter_args.h"
#include "src/core/handshaker/handshaker.h"
#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/endpoint.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/util/notification.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

using grpc_core::http2::Http2ErrorCode;

namespace grpc_core {

TEST(Http2SettingsTest, CanSetAndRetrieveSettings) {
  Http2Settings settings;
  settings.SetHeaderTableSize(1);
  settings.SetEnablePush(true);
  settings.SetMaxConcurrentStreams(3);
  settings.SetInitialWindowSize(4);
  settings.SetMaxFrameSize(50000);
  settings.SetMaxHeaderListSize(6);
  settings.SetAllowTrueBinaryMetadata(true);
  settings.SetPreferredReceiveCryptoMessageSize(77777);
  settings.SetAllowSecurityFrame(true);
  EXPECT_EQ(settings.header_table_size(), 1u);
  EXPECT_EQ(settings.enable_push(), true);
  EXPECT_EQ(settings.max_concurrent_streams(), 3u);
  EXPECT_EQ(settings.initial_window_size(), 4u);
  EXPECT_EQ(settings.max_frame_size(), 50000u);
  EXPECT_EQ(settings.max_header_list_size(), 6u);
  EXPECT_EQ(settings.allow_true_binary_metadata(), true);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 77777u);
  EXPECT_EQ(settings.allow_security_frame(), true);
  settings.SetHeaderTableSize(10);
  settings.SetEnablePush(false);
  settings.SetMaxConcurrentStreams(30);
  settings.SetInitialWindowSize(40);
  settings.SetMaxFrameSize(5000000);
  settings.SetMaxHeaderListSize(60);
  settings.SetAllowTrueBinaryMetadata(false);
  settings.SetPreferredReceiveCryptoMessageSize(70000);
  settings.SetAllowSecurityFrame(false);
  EXPECT_EQ(settings.header_table_size(), 10u);
  EXPECT_EQ(settings.enable_push(), false);
  EXPECT_EQ(settings.max_concurrent_streams(), 30u);
  EXPECT_EQ(settings.initial_window_size(), 40u);
  EXPECT_EQ(settings.max_frame_size(), 5000000u);
  EXPECT_EQ(settings.max_header_list_size(), 60u);
  EXPECT_EQ(settings.allow_true_binary_metadata(), false);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 70000u);
  EXPECT_EQ(settings.allow_security_frame(), false);
}

TEST(Http2SettingsTest, InitialWindowSizeLimits) {
  Http2Settings settings;
  settings.SetInitialWindowSize(0);
  EXPECT_EQ(settings.initial_window_size(), 0u);
  settings.SetInitialWindowSize(0x7fffffff);
  EXPECT_EQ(settings.initial_window_size(), 0x7fffffffu);
  settings.SetInitialWindowSize(0x80000000);
  EXPECT_EQ(settings.initial_window_size(), 0x7fffffffu);
  settings.SetInitialWindowSize(0xffffffff);
  EXPECT_EQ(settings.initial_window_size(), 0x7fffffffu);
}

TEST(Http2SettingsTest, MaxFrameSizeLimits) {
  Http2Settings settings;
  settings.SetMaxFrameSize(0);
  EXPECT_EQ(settings.max_frame_size(), 16384u);
  settings.SetMaxFrameSize(16384);
  EXPECT_EQ(settings.max_frame_size(), 16384u);
  settings.SetMaxFrameSize(16385);
  EXPECT_EQ(settings.max_frame_size(), 16385u);
  settings.SetMaxFrameSize(16777215);
  EXPECT_EQ(settings.max_frame_size(), 16777215u);
  settings.SetMaxFrameSize(16777216);
  EXPECT_EQ(settings.max_frame_size(), 16777215u);
  settings.SetMaxFrameSize(16777217);
  EXPECT_EQ(settings.max_frame_size(), 16777215u);
  settings.SetMaxFrameSize(0xffffffff);
  EXPECT_EQ(settings.max_frame_size(), 16777215u);
}

TEST(Http2SettingsTest, PreferredReceiveCryptoMessageSize) {
  Http2Settings settings;
  settings.SetPreferredReceiveCryptoMessageSize(0);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 16384u);
  settings.SetPreferredReceiveCryptoMessageSize(16384);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 16384u);
  settings.SetPreferredReceiveCryptoMessageSize(16385);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 16385u);
  settings.SetPreferredReceiveCryptoMessageSize(16777215);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 16777215u);
  settings.SetPreferredReceiveCryptoMessageSize(16777216);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 16777216u);
  settings.SetPreferredReceiveCryptoMessageSize(16777217);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 16777217u);
  settings.SetPreferredReceiveCryptoMessageSize(0x7fffffff);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 0x7fffffffu);
  settings.SetPreferredReceiveCryptoMessageSize(0x80000000);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 0x7fffffffu);
  settings.SetPreferredReceiveCryptoMessageSize(0xffffffff);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 0x7fffffffu);
}

namespace {
using KeyValue = std::pair<uint16_t, uint32_t>;
using KeyValueVec = std::vector<KeyValue>;

KeyValueVec Diff(const Http2Settings& a, const Http2Settings& b,
                 bool is_first_send) {
  KeyValueVec diffs;
  a.Diff(is_first_send, b, [&diffs](uint16_t key, uint32_t value) {
    diffs.emplace_back(key, value);
  });
  return diffs;
}

bool operator==(const KeyValue& a, const Http2SettingsFrame::Setting& b) {
  return a.first == b.id && a.second == b.value;
}

}  // namespace

TEST(Http2SettingsTest, DiffOnFreshlyInitializedSettings) {
  const Http2Settings settings1;
  const Http2Settings settings2;
  EXPECT_THAT(Diff(settings1, settings2, false), ::testing::IsEmpty());
  EXPECT_THAT(Diff(settings1, settings2, true),
              ::testing::UnorderedElementsAre(KeyValue{4, 65535}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithOneValueSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  EXPECT_THAT(Diff(settings1, settings2, false),
              ::testing::UnorderedElementsAre(KeyValue{1, 1}));
  EXPECT_THAT(
      Diff(settings1, settings2, true),
      ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{4, 65535}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithTwoValuesSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  settings1.SetEnablePush(false);
  EXPECT_THAT(Diff(settings1, settings2, false),
              ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{2, 0}));
  EXPECT_THAT(Diff(settings1, settings2, true),
              ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{2, 0},
                                              KeyValue{4, 65535}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithThreeValuesSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  settings1.SetEnablePush(false);
  settings1.SetMaxConcurrentStreams(3);
  EXPECT_THAT(Diff(settings1, settings2, false),
              ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{2, 0},
                                              KeyValue{3, 3}));
  EXPECT_THAT(
      Diff(settings1, settings2, true),
      ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{2, 0},
                                      KeyValue{3, 3}, KeyValue{4, 65535}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithFourValuesSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  settings1.SetEnablePush(false);
  settings1.SetMaxConcurrentStreams(3);
  settings1.SetInitialWindowSize(4);
  EXPECT_THAT(Diff(settings1, settings2, false),
              ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{2, 0},
                                              KeyValue{3, 3}, KeyValue{4, 4}));
  EXPECT_THAT(Diff(settings1, settings2, true),
              ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{2, 0},
                                              KeyValue{3, 3}, KeyValue{4, 4}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithFiveValuesSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  settings1.SetEnablePush(false);
  settings1.SetMaxConcurrentStreams(3);
  settings1.SetInitialWindowSize(4);
  settings1.SetMaxFrameSize(50000);
  EXPECT_THAT(Diff(settings1, settings2, false),
              ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{2, 0},
                                              KeyValue{3, 3}, KeyValue{4, 4},
                                              KeyValue{5, 50000}));
  EXPECT_THAT(Diff(settings1, settings2, true),
              ::testing::UnorderedElementsAre(KeyValue{1, 1}, KeyValue{2, 0},
                                              KeyValue{3, 3}, KeyValue{4, 4},
                                              KeyValue{5, 50000}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithSixValuesSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  settings1.SetEnablePush(false);
  settings1.SetMaxConcurrentStreams(3);
  settings1.SetInitialWindowSize(4);
  settings1.SetMaxFrameSize(50000);
  settings1.SetMaxHeaderListSize(6);
  EXPECT_THAT(Diff(settings1, settings2, false),
              ::testing::UnorderedElementsAre(
                  KeyValue{1, 1}, KeyValue{2, 0}, KeyValue{3, 3},
                  KeyValue{4, 4}, KeyValue{5, 50000}, KeyValue{6, 6}));
  EXPECT_THAT(Diff(settings1, settings2, true),
              ::testing::UnorderedElementsAre(
                  KeyValue{1, 1}, KeyValue{2, 0}, KeyValue{3, 3},
                  KeyValue{4, 4}, KeyValue{5, 50000}, KeyValue{6, 6}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithSevenValuesSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  settings1.SetEnablePush(false);
  settings1.SetMaxConcurrentStreams(3);
  settings1.SetInitialWindowSize(4);
  settings1.SetMaxFrameSize(50000);
  settings1.SetMaxHeaderListSize(6);
  settings1.SetAllowTrueBinaryMetadata(true);
  EXPECT_THAT(
      Diff(settings1, settings2, false),
      ::testing::UnorderedElementsAre(
          KeyValue{1, 1}, KeyValue{2, 0}, KeyValue{3, 3}, KeyValue{4, 4},
          KeyValue{5, 50000}, KeyValue{6, 6}, KeyValue{65027, 1}));
  EXPECT_THAT(
      Diff(settings1, settings2, true),
      ::testing::UnorderedElementsAre(
          KeyValue{1, 1}, KeyValue{2, 0}, KeyValue{3, 3}, KeyValue{4, 4},
          KeyValue{5, 50000}, KeyValue{6, 6}, KeyValue{65027, 1}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithEightValuesSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  settings1.SetEnablePush(false);
  settings1.SetMaxConcurrentStreams(3);
  settings1.SetInitialWindowSize(4);
  settings1.SetMaxFrameSize(50000);
  settings1.SetMaxHeaderListSize(6);
  settings1.SetAllowTrueBinaryMetadata(true);
  settings1.SetPreferredReceiveCryptoMessageSize(77777);
  EXPECT_THAT(Diff(settings1, settings2, false),
              ::testing::UnorderedElementsAre(
                  KeyValue{1, 1}, KeyValue{2, 0}, KeyValue{3, 3},
                  KeyValue{4, 4}, KeyValue{5, 50000}, KeyValue{6, 6},
                  KeyValue{65027, 1}, KeyValue{65028, 77777}));
  EXPECT_THAT(Diff(settings1, settings2, true),
              ::testing::UnorderedElementsAre(
                  KeyValue{1, 1}, KeyValue{2, 0}, KeyValue{3, 3},
                  KeyValue{4, 4}, KeyValue{5, 50000}, KeyValue{6, 6},
                  KeyValue{65027, 1}, KeyValue{65028, 77777}));
}

TEST(Http2SettingsTest, DiffOnSettingsWithNineValuesSet) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  settings1.SetEnablePush(false);
  settings1.SetMaxConcurrentStreams(3);
  settings1.SetInitialWindowSize(4);
  settings1.SetMaxFrameSize(50000);
  settings1.SetMaxHeaderListSize(6);
  settings1.SetAllowTrueBinaryMetadata(true);
  settings1.SetPreferredReceiveCryptoMessageSize(77777);
  settings1.SetAllowSecurityFrame(true);
  EXPECT_THAT(
      Diff(settings1, settings2, false),
      ::testing::UnorderedElementsAre(
          KeyValue{1, 1}, KeyValue{2, 0}, KeyValue{3, 3}, KeyValue{4, 4},
          KeyValue{5, 50000}, KeyValue{6, 6}, KeyValue{65027, 1},
          KeyValue{65028, 77777}, KeyValue{65029, 1}));
  EXPECT_THAT(
      Diff(settings1, settings2, true),
      ::testing::UnorderedElementsAre(
          KeyValue{1, 1}, KeyValue{2, 0}, KeyValue{3, 3}, KeyValue{4, 4},
          KeyValue{5, 50000}, KeyValue{6, 6}, KeyValue{65027, 1},
          KeyValue{65028, 77777}, KeyValue{65029, 1}));
}

TEST(Http2SettingsTest, ChangingHeaderTableSizeChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetHeaderTableSize(1);
  EXPECT_NE(settings1, settings2);
  settings2.SetHeaderTableSize(1);
  EXPECT_EQ(settings1, settings2);
  settings2.SetHeaderTableSize(2);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest, ChangingEnablePushChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetEnablePush(false);
  EXPECT_NE(settings1, settings2);
  settings2.SetEnablePush(false);
  EXPECT_EQ(settings1, settings2);
  settings2.SetEnablePush(true);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest, ChangingMaxConcurrentStreamsChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetMaxConcurrentStreams(1);
  EXPECT_NE(settings1, settings2);
  settings2.SetMaxConcurrentStreams(1);
  EXPECT_EQ(settings1, settings2);
  settings2.SetMaxConcurrentStreams(2);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest, ChangingInitialWindowSizeChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetInitialWindowSize(1);
  EXPECT_NE(settings1, settings2);
  settings2.SetInitialWindowSize(1);
  EXPECT_EQ(settings1, settings2);
  settings2.SetInitialWindowSize(2);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest, ChangingMaxFrameSizeChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetMaxFrameSize(100000);
  EXPECT_NE(settings1, settings2);
  settings2.SetMaxFrameSize(100000);
  EXPECT_EQ(settings1, settings2);
  settings2.SetMaxFrameSize(200000);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest, ChangingMaxHeaderListSizeChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetMaxHeaderListSize(1);
  EXPECT_NE(settings1, settings2);
  settings2.SetMaxHeaderListSize(1);
  EXPECT_EQ(settings1, settings2);
  settings2.SetMaxHeaderListSize(2);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest, ChangingAllowTrueBinaryMetadataChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetAllowTrueBinaryMetadata(true);
  EXPECT_NE(settings1, settings2);
  settings2.SetAllowTrueBinaryMetadata(true);
  EXPECT_EQ(settings1, settings2);
  settings2.SetAllowTrueBinaryMetadata(false);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest,
     ChangingPreferredReceiveCryptoMessageSizeChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetPreferredReceiveCryptoMessageSize(100000);
  EXPECT_NE(settings1, settings2);
  settings2.SetPreferredReceiveCryptoMessageSize(100000);
  EXPECT_EQ(settings1, settings2);
  settings2.SetPreferredReceiveCryptoMessageSize(200000);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest, ChangingAllowSecurityFrameChangesEquality) {
  Http2Settings settings1;
  Http2Settings settings2;
  settings1.SetAllowSecurityFrame(true);
  EXPECT_NE(settings1, settings2);
  settings2.SetAllowSecurityFrame(true);
  EXPECT_EQ(settings1, settings2);
  settings2.SetAllowSecurityFrame(false);
  EXPECT_NE(settings1, settings2);
}

TEST(Http2SettingsTest, WireIdToNameWorks) {
  EXPECT_EQ(Http2Settings::WireIdToName(1), "HEADER_TABLE_SIZE");
  EXPECT_EQ(Http2Settings::WireIdToName(2), "ENABLE_PUSH");
  EXPECT_EQ(Http2Settings::WireIdToName(3), "MAX_CONCURRENT_STREAMS");
  EXPECT_EQ(Http2Settings::WireIdToName(4), "INITIAL_WINDOW_SIZE");
  EXPECT_EQ(Http2Settings::WireIdToName(5), "MAX_FRAME_SIZE");
  EXPECT_EQ(Http2Settings::WireIdToName(6), "MAX_HEADER_LIST_SIZE");
  EXPECT_EQ(Http2Settings::WireIdToName(65027),
            "GRPC_ALLOW_TRUE_BINARY_METADATA");
  EXPECT_EQ(Http2Settings::WireIdToName(65028),
            "GRPC_PREFERRED_RECEIVE_MESSAGE_SIZE");
  EXPECT_EQ(Http2Settings::WireIdToName(65029), "GRPC_ALLOW_SECURITY_FRAME");
  EXPECT_EQ(Http2Settings::WireIdToName(65030), "UNKNOWN (65030)");
}

TEST(Http2SettingsTest, IsKnownSettingIdWorks) {
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(1));
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(2));
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(3));
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(4));
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(5));
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(6));
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(65027));
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(65028));
  EXPECT_TRUE(Http2Settings::IsKnownSettingId(65029));

  EXPECT_FALSE(Http2Settings::IsKnownSettingId(0));
  EXPECT_FALSE(Http2Settings::IsKnownSettingId(7));
  EXPECT_FALSE(Http2Settings::IsKnownSettingId(65026));
  EXPECT_FALSE(Http2Settings::IsKnownSettingId(65030));
}

TEST(Http2SettingsTest, ApplyHeaderTableSizeWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(1, 1), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.header_table_size(), 1u);
  EXPECT_EQ(settings.Apply(1, 0x7fffffff), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.header_table_size(), 0x7fffffffu);
}

TEST(Http2SettingsTest, ApplyEnablePushWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(2, 0), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.enable_push(), false);
  EXPECT_EQ(settings.Apply(2, 1), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.enable_push(), true);
  EXPECT_EQ(settings.Apply(2, 2), Http2ErrorCode::kProtocolError);
}

TEST(Http2SettingsTest, ApplyMaxConcurrentStreamsWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(3, 1), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.max_concurrent_streams(), 1u);
  EXPECT_EQ(settings.Apply(3, 0x7fffffff), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.max_concurrent_streams(), 0x7fffffffu);
}

TEST(Http2SettingsTest, ApplyInitialWindowSizeWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(4, 1), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.initial_window_size(), 1u);
  EXPECT_EQ(settings.Apply(4, 0x7fffffff), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.initial_window_size(), 0x7fffffffu);
}

TEST(Http2SettingsTest, ApplyMaxFrameSizeWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(5, 16384), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.max_frame_size(), 16384u);
  EXPECT_EQ(settings.Apply(5, 16777215), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.max_frame_size(), 16777215);
  EXPECT_EQ(settings.Apply(5, 16383), Http2ErrorCode::kProtocolError);
  EXPECT_EQ(settings.Apply(5, 16777216), Http2ErrorCode::kProtocolError);
}

TEST(Http2SettingsTest, ApplyMaxHeaderListSizeWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(6, 1), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.max_header_list_size(), 1u);
  EXPECT_EQ(settings.Apply(6, 0x7fffffff), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.max_header_list_size(), 16777216);
}

TEST(Http2SettingsTest, ApplyAllowTrueBinaryMetadataWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(65027, 0), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.allow_true_binary_metadata(), false);
  EXPECT_EQ(settings.Apply(65027, 1), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.allow_true_binary_metadata(), true);
  EXPECT_EQ(settings.Apply(65027, 2), Http2ErrorCode::kProtocolError);
}

TEST(Http2SettingsTest, ApplyPreferredReceiveCryptoMessageSizeWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(65028, 1), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 16384u);
  EXPECT_EQ(settings.Apply(65028, 0x7fffffff), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 0x7fffffffu);
  EXPECT_EQ(settings.Apply(65028, 0x80000000), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), 0x7fffffffu);
}

TEST(Http2SettingsTest, ApplyAllowSecurityFrameWorks) {
  Http2Settings settings;
  EXPECT_EQ(settings.Apply(65029, 0), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.allow_security_frame(), false);
  EXPECT_EQ(settings.Apply(65029, 1), Http2ErrorCode::kNoError);
  EXPECT_EQ(settings.allow_security_frame(), true);
  EXPECT_EQ(settings.Apply(65029, 2), Http2ErrorCode::kProtocolError);
}

namespace {
MATCHER_P(SettingsFrame, settings, "") {
  if (!arg.has_value()) {
    *result_listener << "Expected a settings frame, got nothing";
    return false;
  }
  if (arg->ack) {
    *result_listener << "Expected a settings frame, got an ack";
    return false;
  }
  if (arg->settings.size() != settings.size()) {
    *result_listener << "Expected settings frame with " << settings.size()
                     << " settings, got " << arg->settings.size();
    return false;
  }
  for (size_t i = 0; i < settings.size(); i++) {
    bool found = false;
    for (size_t j = 0; j < arg->settings.size(); j++) {
      if (settings[i] == arg->settings[j]) {
        found = true;
        break;
      }
    }
    if (!found) {
      *result_listener << "Expected settings frame with setting "
                       << settings[i].first << " = " << settings[i].second
                       << ", but it was not found";
      return false;
    }
  }
  return true;
}
}  // namespace

TEST(Http2SettingsManagerTest, ImmediatelyNeedsToSend) {
  Http2SettingsManager settings_manager;
  EXPECT_THAT(settings_manager.MaybeSendUpdate(),
              SettingsFrame(KeyValueVec{{4, 65535}}));
}

TEST(Http2SettingsManagerTest, SendAckWorks) {
  Http2SettingsManager settings_manager;
  settings_manager.mutable_local().SetInitialWindowSize(100000);
  EXPECT_EQ(settings_manager.acked().initial_window_size(), 65535u);
  EXPECT_THAT(settings_manager.MaybeSendUpdate(),
              SettingsFrame(KeyValueVec{{4, 100000}}));
  EXPECT_TRUE(settings_manager.AckLastSend());
  EXPECT_EQ(settings_manager.acked().initial_window_size(), 100000u);
}

TEST(Http2SettingsManagerTest, AckWithoutSendFails) {
  Http2SettingsManager settings_manager;
  EXPECT_FALSE(settings_manager.AckLastSend());
}

TEST(Http2SettingsManagerTest, AckAfterAckFails) {
  Http2SettingsManager settings_manager;
  settings_manager.mutable_local().SetInitialWindowSize(100000);
  EXPECT_THAT(settings_manager.MaybeSendUpdate(),
              SettingsFrame(KeyValueVec{{4, 100000}}));
  EXPECT_TRUE(settings_manager.AckLastSend());
  EXPECT_FALSE(settings_manager.AckLastSend());
}

TEST(Http2SettingsManagerTest, ApplyIncomingSettingsEmpty) {
  Http2SettingsManager settings_manager;
  std::vector<Http2SettingsFrame::Setting> settings;
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings),
            Http2ErrorCode::kNoError);
}

TEST(Http2SettingsManagerTest, ApplyIncomingSettingsValid) {
  Http2SettingsManager settings_manager;
  std::vector<Http2SettingsFrame::Setting> settings = {
      {Http2Settings::kHeaderTableSizeWireId, 1000},
      {Http2Settings::kMaxConcurrentStreamsWireId, 200}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings),
            Http2ErrorCode::kNoError);
  EXPECT_EQ(settings_manager.peer().header_table_size(), 1000u);
  EXPECT_EQ(settings_manager.peer().max_concurrent_streams(), 200u);
}

TEST(Http2SettingsManagerTest, ApplyIncomingSettingsInvalidValue) {
  Http2SettingsManager settings_manager;
  // MaxFrameSize must be between 16384 and 16777215
  std::vector<Http2SettingsFrame::Setting> settings = {
      {Http2Settings::kMaxFrameSizeWireId, 16383}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings),
            Http2ErrorCode::kProtocolError);
  std::vector<Http2SettingsFrame::Setting> settings1 = {
      {Http2Settings::kMaxFrameSizeWireId, 16777216}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings1),
            Http2ErrorCode::kProtocolError);
}

TEST(Http2SettingsManagerTest,
     ApplyIncomingSettingsAllowTrueBinaryMetadataTwice) {
  Http2SettingsManager settings_manager;
  std::vector<Http2SettingsFrame::Setting> settings = {
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings),
            Http2ErrorCode::kNoError);
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings),
            Http2ErrorCode::kNoError);
}

TEST(Http2SettingsManagerTest,
     ApplyIncomingSettingsAllowTrueBinaryMetadataTwiceDifferentValue) {
  Http2SettingsManager settings_manager;
  std::vector<Http2SettingsFrame::Setting> settings1 = {
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings1),
            Http2ErrorCode::kNoError);
  std::vector<Http2SettingsFrame::Setting> settings2 = {
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings2),
            Http2ErrorCode::kConnectError);
}

TEST(Http2SettingsManagerTest, ApplyIncomingSettingsAllowSecurityFrameTwice) {
  Http2SettingsManager settings_manager;
  std::vector<Http2SettingsFrame::Setting> settings = {
      {Http2Settings::kGrpcAllowSecurityFrameWireId, 1}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings),
            Http2ErrorCode::kNoError);
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings),
            Http2ErrorCode::kNoError);
}

TEST(Http2SettingsManagerTest,
     ApplyIncomingSettingsAllowSecurityFrameTwiceDifferentValue) {
  Http2SettingsManager settings_manager;
  std::vector<Http2SettingsFrame::Setting> settings1 = {
      {Http2Settings::kGrpcAllowSecurityFrameWireId, 1}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings1),
            Http2ErrorCode::kNoError);
  std::vector<Http2SettingsFrame::Setting> settings2 = {
      {Http2Settings::kGrpcAllowSecurityFrameWireId, 0}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings2),
            Http2ErrorCode::kConnectError);
}

TEST(Http2SettingsManagerTest,
     ApplyIncomingSettingsDuplicateCustomSettingsInSingleFrame) {
  Http2SettingsManager settings_manager;
  std::vector<Http2SettingsFrame::Setting> settings = {
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0},
      {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1},
      {Http2Settings::kGrpcAllowSecurityFrameWireId, 0},
      {Http2Settings::kGrpcAllowSecurityFrameWireId, 1}};
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(settings),
            Http2ErrorCode::kNoError);
  EXPECT_TRUE(settings_manager.peer().allow_true_binary_metadata());
  EXPECT_TRUE(settings_manager.peer().allow_security_frame());

  // Changing either setting in a subsequent frame is still rejected.
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0}}),
            Http2ErrorCode::kConnectError);
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowSecurityFrameWireId, 0}}),
            Http2ErrorCode::kConnectError);
  // Repeating the same final value (even with an intermediate toggle in the
  // same frame) is allowed.
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0},
                 {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}}),
            Http2ErrorCode::kNoError);
}

TEST(Http2SettingsManagerTest,
     ApplyIncomingSettingsDuplicateCustomSettingInvalidIntermediateValue) {
  Http2SettingsManager settings_manager;
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 2},
                 {Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}}),
            Http2ErrorCode::kProtocolError);
}

TEST(Http2SettingsManagerTest,
     ApplyIncomingSettingsLocksCustomSettingsAfterEmptyFirstFrame) {
  Http2SettingsManager settings_manager;
  EXPECT_EQ(settings_manager.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  EXPECT_FALSE(settings_manager.peer().allow_true_binary_metadata());
  EXPECT_FALSE(settings_manager.peer().allow_security_frame());

  // Changing either setting from its default (false) after the first frame is
  // rejected.
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}}),
            Http2ErrorCode::kConnectError);
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}}),
            Http2ErrorCode::kConnectError);
  // Repeating the locked default value (0) is allowed.
  EXPECT_EQ(settings_manager.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0},
                 {Http2Settings::kGrpcAllowSecurityFrameWireId, 0}}),
            Http2ErrorCode::kNoError);
}

TEST(Http2SettingsManagerTest,
     HandshakeResultPreservesStateAndLocksCustomSettings) {
  // Initial SETTINGS frame omits 65027 and 65029.
  Http2SettingsManager handshaker_settings;
  handshaker_settings.mutable_local().SetInitialWindowSize(100000);
  handshaker_settings.mutable_local().SetMaxFrameSize(32768);
  EXPECT_FALSE(handshaker_settings.IsAwaitingAck());
  EXPECT_TRUE(handshaker_settings.MaybeSendUpdate().has_value());
  EXPECT_EQ(handshaker_settings.ApplyIncomingSettings(
                {{Http2Settings::kMaxConcurrentStreamsWireId, 50}}),
            Http2ErrorCode::kNoError);

  auto result = MakeRefCounted<Http2SettingsHandshakeResult>(
      handshaker_settings, Timestamp::FromMillisecondsAfterProcessEpoch(1000));

  Http2SettingsManager transport_settings = result->settings();
  EXPECT_TRUE(transport_settings.IsAwaitingAck());
  EXPECT_EQ(transport_settings.local().initial_window_size(), 100000u);
  EXPECT_EQ(transport_settings.local().max_frame_size(), 32768u);
  EXPECT_EQ(transport_settings.acked().initial_window_size(), 65535u);
  EXPECT_EQ(transport_settings.peer().max_concurrent_streams(), 50u);
  EXPECT_EQ(transport_settings.MaybeSendUpdate(), std::nullopt);
  // Subsequent local mutation waits for handshake SETTINGS ACK before sending.
  transport_settings.mutable_local().SetMaxHeaderListSize(16384);
  EXPECT_EQ(transport_settings.MaybeSendUpdate(), std::nullopt);
  EXPECT_TRUE(transport_settings.AckLastSend());
  EXPECT_FALSE(transport_settings.IsAwaitingAck());
  EXPECT_EQ(transport_settings.acked().initial_window_size(), 100000u);
  EXPECT_FALSE(transport_settings.AckLastSend());
  EXPECT_THAT(transport_settings.MaybeSendUpdate(),
              SettingsFrame(KeyValueVec{{6, 16384}}));

  // 65027 and 65029 are locked after the initial SETTINGS frame even when
  // omitted, so enabling them in a subsequent frame is rejected.
  EXPECT_EQ(transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}}),
            Http2ErrorCode::kConnectError);
  EXPECT_EQ(transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}}),
            Http2ErrorCode::kConnectError);
  // Repeating the locked default value (0) is allowed.
  EXPECT_EQ(transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0},
                 {Http2Settings::kGrpcAllowSecurityFrameWireId, 0}}),
            Http2ErrorCode::kNoError);
}

TEST(Http2SettingsManagerTest,
     HandshakeResultPreservesExplicitZeroCustomSettings) {
  Http2SettingsManager handshaker_settings;
  EXPECT_TRUE(handshaker_settings.MaybeSendUpdate().has_value());
  EXPECT_EQ(handshaker_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0},
                 {Http2Settings::kGrpcAllowSecurityFrameWireId, 0}}),
            Http2ErrorCode::kNoError);

  auto result = MakeRefCounted<Http2SettingsHandshakeResult>(
      handshaker_settings, Timestamp::FromMillisecondsAfterProcessEpoch(1000));
  Http2SettingsManager transport_settings = result->settings();

  // Explicitly sent 0 during handshake cannot be flipped to 1 later.
  EXPECT_EQ(transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}}),
            Http2ErrorCode::kConnectError);
  EXPECT_EQ(transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}}),
            Http2ErrorCode::kConnectError);
  // Repeating 0 is still allowed.
  EXPECT_EQ(transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0},
                 {Http2Settings::kGrpcAllowSecurityFrameWireId, 0}}),
            Http2ErrorCode::kNoError);
}

namespace {

struct FakeEndpoint {
  grpc_endpoint base;
  std::string* written_bytes = nullptr;

  static void Read(grpc_endpoint*, grpc_slice_buffer*, grpc_closure* cb, bool,
                   int) {
    ExecCtx::Run(DEBUG_LOCATION, cb, absl::UnavailableError("EOF"));
  }
  static void Write(
      grpc_endpoint* ep, grpc_slice_buffer* slices, grpc_closure* cb,
      grpc_event_engine::experimental::EventEngine::Endpoint::WriteArgs) {
    auto* self = reinterpret_cast<FakeEndpoint*>(ep);
    if (self->written_bytes != nullptr) {
      for (size_t i = 0; i < slices->count; ++i) {
        self->written_bytes->append(
            reinterpret_cast<const char*>(
                GRPC_SLICE_START_PTR(slices->slices[i])),
            GRPC_SLICE_LENGTH(slices->slices[i]));
      }
    }
    ExecCtx::Run(DEBUG_LOCATION, cb, absl::OkStatus());
  }
  static void AddToPollset(grpc_endpoint*, grpc_pollset*) {}
  static void AddToPollsetSet(grpc_endpoint*, grpc_pollset_set*) {}
  static void DeleteFromPollsetSet(grpc_endpoint*, grpc_pollset_set*) {}
  static void Destroy(grpc_endpoint* ep) {
    delete reinterpret_cast<FakeEndpoint*>(ep);
  }
  static absl::string_view GetPeer(grpc_endpoint*) { return "fake:peer"; }
  static absl::string_view GetLocalAddress(grpc_endpoint*) {
    return "fake:local";
  }
  static int GetFd(grpc_endpoint*) { return -1; }
  static bool CanTrackErr(grpc_endpoint*) { return false; }

  static OrphanablePtr<grpc_endpoint> Create(
      std::string* written_bytes = nullptr) {
    static const grpc_endpoint_vtable kVtable = {Read,
                                                 Write,
                                                 AddToPollset,
                                                 AddToPollsetSet,
                                                 DeleteFromPollsetSet,
                                                 Destroy,
                                                 GetPeer,
                                                 GetLocalAddress,
                                                 GetFd,
                                                 CanTrackErr};
    auto* ep = new FakeEndpoint();
    ep->base.vtable = &kVtable;
    ep->written_bytes = written_bytes;
    return OrphanablePtr<grpc_endpoint>(&ep->base);
  }
};

constexpr absl::string_view kClientPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

absl::Status RunSettingsHandshaker(bool is_client, absl::string_view peer_bytes,
                                   ChannelArgs* out_args = nullptr,
                                   ChannelArgs in_args = ChannelArgs(),
                                   std::string* written_bytes = nullptr) {
  auto handshaker = MakeHttp2SettingsHandshaker(is_client);
  HandshakerArgs args;
  args.endpoint = FakeEndpoint::Create(written_bytes);
  args.args = std::move(in_args);
  auto event_engine = grpc_event_engine::experimental::GetDefaultEventEngine();
  args.event_engine = event_engine.get();
  args.read_buffer.Append(Slice::FromCopiedString(peer_bytes));
  Notification done;
  absl::Status result;
  {
    ExecCtx exec_ctx;
    handshaker->DoHandshake(&args, [&](absl::Status status) {
      result = std::move(status);
      done.Notify();
    });
  }
  done.WaitForNotification();
  if (out_args != nullptr) {
    *out_args = args.args;
  }
  ExecCtx exec_ctx;
  args.endpoint.reset();
  return result;
}

class Http2SettingsHandshakerTest : public ::testing::TestWithParam<bool> {
 protected:
  std::string MakeIncoming(absl::string_view frame) const {
    return GetParam() ? std::string(frame)
                      : absl::StrCat(kClientPreface, frame);
  }
};

TEST_P(Http2SettingsHandshakerTest, IgnoresUndefinedFlagsOnInitialSettings) {
  ChannelArgs out_args;
  // SETTINGS frame with reserved flag 0x10 (non-ACK).
  absl::Status status =
      RunSettingsHandshaker(GetParam(),
                            MakeIncoming(absl::string_view(
                                "\x00\x00\x00\x04\x10\x00\x00\x00\x00", 9)),
                            &out_args);
  EXPECT_TRUE(status.ok()) << status;
  EXPECT_NE(out_args.GetObject<Http2SettingsHandshakeResult>(), nullptr);
}

TEST_P(Http2SettingsHandshakerTest, RejectsAckFlagOnInitialSettings) {
  // SETTINGS frame with ACK flag (0x01) as first frame.
  EXPECT_FALSE(RunSettingsHandshaker(
                   GetParam(), MakeIncoming(absl::string_view(
                                   "\x00\x00\x00\x04\x01\x00\x00\x00\x00", 9)))
                   .ok());
  // SETTINGS frame with ACK | reserved flag (0x11) as first frame.
  EXPECT_FALSE(RunSettingsHandshaker(
                   GetParam(), MakeIncoming(absl::string_view(
                                   "\x00\x00\x00\x04\x11\x00\x00\x00\x00", 9)))
                   .ok());
}

TEST_P(Http2SettingsHandshakerTest,
       AcceptsDuplicateCustomSettingsLastWinsAndLocksAfterInitialFrame) {
  // Duplicate 65027 (0xfe03) and 65029 (0xfe05) entries: [(0), (1)] -> true.
  constexpr char kDupSettings[] =
      "\x00\x00\x18\x04\x00\x00\x00\x00\x00"
      "\xfe\x03\x00\x00\x00\x00"
      "\xfe\x03\x00\x00\x00\x01"
      "\xfe\x05\x00\x00\x00\x00"
      "\xfe\x05\x00\x00\x00\x01";
  ChannelArgs out_args;
  absl::Status status = RunSettingsHandshaker(
      GetParam(),
      MakeIncoming(absl::string_view(kDupSettings, sizeof(kDupSettings) - 1)),
      &out_args);
  ASSERT_TRUE(status.ok()) << status;
  const auto* result = out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(result, nullptr);
  Http2SettingsManager transport_settings = result->settings();
  EXPECT_TRUE(transport_settings.peer().allow_true_binary_metadata());
  EXPECT_TRUE(transport_settings.peer().allow_security_frame());
  // Subsequent flip is rejected.
  EXPECT_EQ(transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0}}),
            Http2ErrorCode::kConnectError);

  // Empty initial SETTINGS locks 65027/65029 at false.
  ChannelArgs empty_out_args;
  status =
      RunSettingsHandshaker(GetParam(),
                            MakeIncoming(absl::string_view(
                                "\x00\x00\x00\x04\x00\x00\x00\x00\x00", 9)),
                            &empty_out_args);
  ASSERT_TRUE(status.ok()) << status;
  const auto* empty_result =
      empty_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(empty_result, nullptr);
  Http2SettingsManager empty_transport_settings = empty_result->settings();
  EXPECT_EQ(empty_transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}}),
            Http2ErrorCode::kConnectError);
  EXPECT_EQ(empty_transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}}),
            Http2ErrorCode::kConnectError);
  EXPECT_EQ(empty_transport_settings.ApplyIncomingSettings(
                {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0},
                 {Http2Settings::kGrpcAllowSecurityFrameWireId, 0}}),
            Http2ErrorCode::kNoError);
}

TEST_P(Http2SettingsHandshakerTest, AppliesInitialFlowControlSettings) {
  const std::string incoming = MakeIncoming(
      absl::string_view("\x00\x00\x00\x04\x00\x00\x00\x00\x00", 9));

  // Under low memory pressure (default), initial SETTINGS advertises 4 MiB
  // initial window size and max frame size.
  auto low_pressure_quota = MakeResourceQuota("handshaker_low_pressure");
  ChannelArgs low_out_args;
  absl::Status status =
      RunSettingsHandshaker(GetParam(), incoming, &low_out_args,
                            ChannelArgs().SetObject(low_pressure_quota));
  ASSERT_TRUE(status.ok()) << status;
  const auto* low_result =
      low_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(low_result, nullptr);
  EXPECT_EQ(low_result->settings().local().initial_window_size(),
            4u * 1024 * 1024);
  EXPECT_EQ(low_result->settings().local().max_frame_size(), 4u * 1024 * 1024);

  // Under high memory pressure, initial SETTINGS throttles initial window size
  // to 0 and keeps max frame size at 16 KiB.
  auto high_pressure_quota = MakeResourceQuota("handshaker_high_pressure");
  high_pressure_quota->memory_quota()->SetSize(0);
  ChannelArgs high_out_args;
  status = RunSettingsHandshaker(GetParam(), incoming, &high_out_args,
                                 ChannelArgs().SetObject(high_pressure_quota));
  ASSERT_TRUE(status.ok()) << status;
  const auto* high_result =
      high_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(high_result, nullptr);
  EXPECT_EQ(high_result->settings().local().initial_window_size(), 0u);
  EXPECT_EQ(high_result->settings().local().max_frame_size(), 16384u);

  // With BDP probing disabled, initial SETTINGS keeps static defaults.
  ChannelArgs no_bdp_out_args;
  status = RunSettingsHandshaker(GetParam(), incoming, &no_bdp_out_args,
                                 ChannelArgs()
                                     .SetObject(low_pressure_quota)
                                     .Set(GRPC_ARG_HTTP2_BDP_PROBE, false));
  ASSERT_TRUE(status.ok()) << status;
  const auto* no_bdp_result =
      no_bdp_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(no_bdp_result, nullptr);
  EXPECT_EQ(no_bdp_result->settings().local().initial_window_size(), 65535u);
  EXPECT_EQ(no_bdp_result->settings().local().max_frame_size(), 16384u);
}

TEST_P(Http2SettingsHandshakerTest, SkipsInitialFlowControlSettingsForV3Stack) {
  const std::string incoming = MakeIncoming(
      absl::string_view("\x00\x00\x00\x04\x00\x00\x00\x00\x00", 9));

  // Under low memory pressure, v3 keeps static defaults instead of jumping to
  // 4 MiB, matching non-handshake PH2 behavior.
  auto low_pressure_quota = MakeResourceQuota("handshaker_v3_low_pressure");
  ChannelArgs low_out_args;
  absl::Status status =
      RunSettingsHandshaker(GetParam(), incoming, &low_out_args,
                            ChannelArgs()
                                .SetObject(low_pressure_quota)
                                .Set(GRPC_ARG_USE_V3_STACK, true));
  ASSERT_TRUE(status.ok()) << status;
  const auto* low_result =
      low_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(low_result, nullptr);
  EXPECT_EQ(low_result->settings().local().initial_window_size(), 65535u);
  EXPECT_EQ(low_result->settings().local().max_frame_size(), 16384u);

  // Under high memory pressure, v3 does not throttle initial window size to 0.
  auto high_pressure_quota = MakeResourceQuota("handshaker_v3_high_pressure");
  high_pressure_quota->memory_quota()->SetSize(0);
  ChannelArgs high_out_args;
  status = RunSettingsHandshaker(GetParam(), incoming, &high_out_args,
                                 ChannelArgs()
                                     .SetObject(high_pressure_quota)
                                     .Set(GRPC_ARG_USE_V3_STACK, true));
  ASSERT_TRUE(status.ok()) << status;
  const auto* high_result =
      high_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(high_result, nullptr);
  EXPECT_EQ(high_result->settings().local().initial_window_size(), 65535u);
  EXPECT_EQ(high_result->settings().local().max_frame_size(), 16384u);

  // Explicit lookahead channel arg is still respected on v3.
  ChannelArgs lookahead_out_args;
  status = RunSettingsHandshaker(
      GetParam(), incoming, &lookahead_out_args,
      ChannelArgs()
          .SetObject(high_pressure_quota)
          .Set(GRPC_ARG_USE_V3_STACK, true)
          .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, 131072));
  ASSERT_TRUE(status.ok()) << status;
  const auto* lookahead_result =
      lookahead_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(lookahead_result, nullptr);
  EXPECT_EQ(lookahead_result->settings().local().initial_window_size(),
            131072u);
  EXPECT_EQ(lookahead_result->settings().local().max_frame_size(), 16384u);
}

std::vector<Http2Frame> ParseWrittenFrames(bool is_client,
                                           absl::string_view written_bytes) {
  if (is_client) {
    EXPECT_GE(written_bytes.size(), kClientPreface.size());
    EXPECT_EQ(written_bytes.substr(0, kClientPreface.size()), kClientPreface);
    written_bytes.remove_prefix(kClientPreface.size());
  }
  std::vector<Http2Frame> frames;
  while (!written_bytes.empty()) {
    EXPECT_GE(written_bytes.size(), kFrameHeaderSize);
    Http2FrameHeader hdr = Http2FrameHeader::Parse(
        reinterpret_cast<const uint8_t*>(written_bytes.data()));
    written_bytes.remove_prefix(kFrameHeaderSize);
    EXPECT_GE(written_bytes.size(), hdr.length);
    SliceBuffer payload;
    payload.Append(Slice::FromCopiedBuffer(written_bytes.data(), hdr.length));
    written_bytes.remove_prefix(hdr.length);
    auto parsed = ParseFramePayload(hdr, std::move(payload));
    EXPECT_TRUE(parsed.IsOk()) << parsed.DebugString();
    if (parsed.IsOk()) {
      frames.push_back(std::move(parsed.value()));
    }
  }
  return frames;
}

TEST_P(Http2SettingsHandshakerTest, CoalescesInitialTransportWindowUpdate) {
  const std::string incoming = MakeIncoming(
      absl::string_view("\x00\x00\x00\x04\x00\x00\x00\x00\x00", 9));

  // Under low memory pressure (default), initial window is 4 MiB, so a
  // connection-level WINDOW_UPDATE(0, 4 MiB - 65535) is coalesced after
  // SETTINGS in the initial handshake write.
  auto low_pressure_quota = MakeResourceQuota("handshaker_wu_low_pressure");
  ChannelArgs low_out_args;
  std::string low_written;
  ASSERT_TRUE(RunSettingsHandshaker(GetParam(), incoming, &low_out_args,
                                    ChannelArgs().SetObject(low_pressure_quota),
                                    &low_written)
                  .ok());
  const auto* low_result =
      low_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(low_result, nullptr);
  const uint32_t expected_low_increment = 4u * 1024 * 1024 - 65535u;
  EXPECT_EQ(low_result->initial_window_update_sent(), expected_low_increment);
  std::vector<Http2Frame> low_frames =
      ParseWrittenFrames(GetParam(), low_written);
  ASSERT_EQ(low_frames.size(), 2u);
  EXPECT_TRUE(std::holds_alternative<Http2SettingsFrame>(low_frames[0]));
  ASSERT_TRUE(std::holds_alternative<Http2WindowUpdateFrame>(low_frames[1]));
  EXPECT_EQ(std::get<Http2WindowUpdateFrame>(low_frames[1]),
            (Http2WindowUpdateFrame{/*stream_id=*/0, expected_low_increment}));

  // Under high memory pressure (initial window 0), no WINDOW_UPDATE is sent.
  auto high_pressure_quota = MakeResourceQuota("handshaker_wu_high_pressure");
  high_pressure_quota->memory_quota()->SetSize(0);
  ChannelArgs high_out_args;
  std::string high_written;
  ASSERT_TRUE(RunSettingsHandshaker(
                  GetParam(), incoming, &high_out_args,
                  ChannelArgs().SetObject(high_pressure_quota), &high_written)
                  .ok());
  const auto* high_result =
      high_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(high_result, nullptr);
  EXPECT_EQ(high_result->initial_window_update_sent(), 0u);
  std::vector<Http2Frame> high_frames =
      ParseWrittenFrames(GetParam(), high_written);
  ASSERT_EQ(high_frames.size(), 1u);
  EXPECT_TRUE(std::holds_alternative<Http2SettingsFrame>(high_frames[0]));

  // With BDP probing disabled and default 65535 window, no WINDOW_UPDATE is
  // sent.
  ChannelArgs no_bdp_out_args;
  std::string no_bdp_written;
  ASSERT_TRUE(RunSettingsHandshaker(GetParam(), incoming, &no_bdp_out_args,
                                    ChannelArgs()
                                        .SetObject(low_pressure_quota)
                                        .Set(GRPC_ARG_HTTP2_BDP_PROBE, false),
                                    &no_bdp_written)
                  .ok());
  const auto* no_bdp_result =
      no_bdp_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(no_bdp_result, nullptr);
  EXPECT_EQ(no_bdp_result->initial_window_update_sent(), 0u);
  std::vector<Http2Frame> no_bdp_frames =
      ParseWrittenFrames(GetParam(), no_bdp_written);
  ASSERT_EQ(no_bdp_frames.size(), 1u);
  EXPECT_TRUE(std::holds_alternative<Http2SettingsFrame>(no_bdp_frames[0]));

  // With BDP probing disabled and explicit lookahead > 65535, a matching
  // WINDOW_UPDATE(0) is coalesced after SETTINGS.
  constexpr uint32_t kExplicitLookahead = 1024u * 1024;
  ChannelArgs lookahead_out_args;
  std::string lookahead_written;
  ASSERT_TRUE(
      RunSettingsHandshaker(
          GetParam(), incoming, &lookahead_out_args,
          ChannelArgs()
              .SetObject(low_pressure_quota)
              .Set(GRPC_ARG_HTTP2_BDP_PROBE, false)
              .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, kExplicitLookahead),
          &lookahead_written)
          .ok());
  const auto* lookahead_result =
      lookahead_out_args.GetObject<Http2SettingsHandshakeResult>();
  ASSERT_NE(lookahead_result, nullptr);
  const uint32_t expected_lookahead_increment = kExplicitLookahead - 65535u;
  EXPECT_EQ(lookahead_result->initial_window_update_sent(),
            expected_lookahead_increment);
  std::vector<Http2Frame> lookahead_frames =
      ParseWrittenFrames(GetParam(), lookahead_written);
  ASSERT_EQ(lookahead_frames.size(), 2u);
  EXPECT_TRUE(std::holds_alternative<Http2SettingsFrame>(lookahead_frames[0]));
  ASSERT_TRUE(
      std::holds_alternative<Http2WindowUpdateFrame>(lookahead_frames[1]));
  EXPECT_EQ(
      std::get<Http2WindowUpdateFrame>(lookahead_frames[1]),
      (Http2WindowUpdateFrame{/*stream_id=*/0, expected_lookahead_increment}));
}

struct PendingEndpointState {
  std::mutex mu;
  bool hold_read = false;
  bool hold_write = false;
  bool complete_on_destroy = true;
  bool destroyed = false;
  grpc_closure* read_cb = nullptr;
  grpc_closure* write_cb = nullptr;
  Notification read_started;
  Notification write_started;

  void ReleaseHeldWrite(absl::Status status) {
    grpc_closure* cb = nullptr;
    {
      std::lock_guard<std::mutex> lock(mu);
      cb = std::exchange(write_cb, nullptr);
    }
    if (cb != nullptr) {
      ExecCtx exec_ctx;
      ExecCtx::Run(DEBUG_LOCATION, cb, std::move(status));
    }
  }
};

struct PendingFakeEndpoint {
  grpc_endpoint base;
  std::shared_ptr<PendingEndpointState> state;

  static void Read(grpc_endpoint* ep, grpc_slice_buffer*, grpc_closure* cb,
                   bool, int) {
    auto* self = reinterpret_cast<PendingFakeEndpoint*>(ep);
    bool hold = false;
    bool destroyed = false;
    {
      std::lock_guard<std::mutex> lock(self->state->mu);
      destroyed = self->state->destroyed;
      if (!destroyed && self->state->hold_read) {
        self->state->read_cb = cb;
        hold = true;
        self->state->read_started.Notify();
      }
    }
    if (!hold) {
      ExecCtx::Run(DEBUG_LOCATION, cb,
                   destroyed ? absl::InternalError("Endpoint closing")
                             : absl::UnavailableError("EOF"));
    }
  }

  static void Write(
      grpc_endpoint* ep, grpc_slice_buffer*, grpc_closure* cb,
      grpc_event_engine::experimental::EventEngine::Endpoint::WriteArgs) {
    auto* self = reinterpret_cast<PendingFakeEndpoint*>(ep);
    bool hold = false;
    bool destroyed = false;
    {
      std::lock_guard<std::mutex> lock(self->state->mu);
      destroyed = self->state->destroyed;
      if (!destroyed && self->state->hold_write) {
        self->state->write_cb = cb;
        hold = true;
        self->state->write_started.Notify();
      }
    }
    if (!hold) {
      ExecCtx::Run(DEBUG_LOCATION, cb,
                   destroyed ? absl::InternalError("Endpoint closing")
                             : absl::OkStatus());
    }
  }

  static void AddToPollset(grpc_endpoint*, grpc_pollset*) {}
  static void AddToPollsetSet(grpc_endpoint*, grpc_pollset_set*) {}
  static void DeleteFromPollsetSet(grpc_endpoint*, grpc_pollset_set*) {}

  static void Destroy(grpc_endpoint* ep) {
    auto* self = reinterpret_cast<PendingFakeEndpoint*>(ep);
    grpc_closure* read_cb = nullptr;
    grpc_closure* write_cb = nullptr;
    {
      std::lock_guard<std::mutex> lock(self->state->mu);
      self->state->destroyed = true;
      if (self->state->complete_on_destroy) {
        read_cb = std::exchange(self->state->read_cb, nullptr);
        write_cb = std::exchange(self->state->write_cb, nullptr);
      }
    }
    if (read_cb != nullptr) {
      ExecCtx::Run(DEBUG_LOCATION, read_cb,
                   absl::InternalError("Endpoint closing"));
    }
    if (write_cb != nullptr) {
      ExecCtx::Run(DEBUG_LOCATION, write_cb,
                   absl::InternalError("Endpoint closing"));
    }
    delete self;
  }

  static absl::string_view GetPeer(grpc_endpoint*) { return "fake:peer"; }
  static absl::string_view GetLocalAddress(grpc_endpoint*) {
    return "fake:local";
  }
  static int GetFd(grpc_endpoint*) { return -1; }
  static bool CanTrackErr(grpc_endpoint*) { return false; }

  static OrphanablePtr<grpc_endpoint> Create(
      std::shared_ptr<PendingEndpointState> state) {
    static const grpc_endpoint_vtable kVtable = {Read,
                                                 Write,
                                                 AddToPollset,
                                                 AddToPollsetSet,
                                                 DeleteFromPollsetSet,
                                                 Destroy,
                                                 GetPeer,
                                                 GetLocalAddress,
                                                 GetFd,
                                                 CanTrackErr};
    auto* ep = new PendingFakeEndpoint();
    ep->base.vtable = &kVtable;
    ep->state = std::move(state);
    return OrphanablePtr<grpc_endpoint>(&ep->base);
  }
};

TEST_P(Http2SettingsHandshakerTest, ShutdownPreservesError) {
  auto event_engine = grpc_event_engine::experimental::GetDefaultEventEngine();

  // Shutdown while read is pending preserves the caller's error instead of the
  // endpoint teardown error.
  {
    auto ep_state = std::make_shared<PendingEndpointState>();
    ep_state->hold_read = true;
    auto handshaker = MakeHttp2SettingsHandshaker(GetParam());
    HandshakerArgs args;
    args.endpoint = PendingFakeEndpoint::Create(ep_state);
    args.event_engine = event_engine.get();
    Notification done;
    absl::Status result;
    {
      ExecCtx exec_ctx;
      handshaker->DoHandshake(&args, [&](absl::Status status) {
        result = std::move(status);
        done.Notify();
      });
    }
    ep_state->read_started.WaitForNotification();
    {
      ExecCtx exec_ctx;
      handshaker->Shutdown(absl::DeadlineExceededError("Handshake timed out"));
    }
    done.WaitForNotification();
    EXPECT_EQ(result, absl::DeadlineExceededError("Handshake timed out"));
  }

  // Shutdown with partial bytes already buffered (e.g., an incomplete HTTP/1
  // prefix on the client) preserves the shutdown error without wrapping it in
  // HTTP/1 parse diagnostics.
  {
    auto ep_state = std::make_shared<PendingEndpointState>();
    ep_state->hold_read = true;
    auto handshaker = MakeHttp2SettingsHandshaker(GetParam());
    HandshakerArgs args;
    args.endpoint = PendingFakeEndpoint::Create(ep_state);
    args.event_engine = event_engine.get();
    args.read_buffer.Append(
        Slice::FromCopiedString(GetParam() ? "HTTP/1.1" : "PRI * "));
    Notification done;
    absl::Status result;
    {
      ExecCtx exec_ctx;
      handshaker->DoHandshake(&args, [&](absl::Status status) {
        result = std::move(status);
        done.Notify();
      });
    }
    ep_state->read_started.WaitForNotification();
    {
      ExecCtx exec_ctx;
      handshaker->Shutdown(absl::DeadlineExceededError("Handshake timed out"));
    }
    done.WaitForNotification();
    EXPECT_EQ(result, absl::DeadlineExceededError("Handshake timed out"));
  }

  // Shutdown with an OK status produces a "Handshaker shutdown" error rather
  // than the endpoint teardown error.
  {
    auto ep_state = std::make_shared<PendingEndpointState>();
    ep_state->hold_read = true;
    auto handshaker = MakeHttp2SettingsHandshaker(GetParam());
    HandshakerArgs args;
    args.endpoint = PendingFakeEndpoint::Create(ep_state);
    args.event_engine = event_engine.get();
    Notification done;
    absl::Status result;
    {
      ExecCtx exec_ctx;
      handshaker->DoHandshake(&args, [&](absl::Status status) {
        result = std::move(status);
        done.Notify();
      });
    }
    ep_state->read_started.WaitForNotification();
    {
      ExecCtx exec_ctx;
      handshaker->Shutdown(absl::OkStatus());
    }
    done.WaitForNotification();
    EXPECT_FALSE(result.ok());
    EXPECT_THAT(result.message(), ::testing::HasSubstr("Handshaker shutdown"));
    EXPECT_THAT(result.ToString(),
                ::testing::Not(::testing::HasSubstr("Endpoint closing")));
  }

  // Shutdown while both write and read are pending preserves the shutdown
  // error.
  {
    auto ep_state = std::make_shared<PendingEndpointState>();
    ep_state->hold_read = true;
    ep_state->hold_write = true;
    auto handshaker = MakeHttp2SettingsHandshaker(GetParam());
    HandshakerArgs args;
    args.endpoint = PendingFakeEndpoint::Create(ep_state);
    args.event_engine = event_engine.get();
    Notification done;
    absl::Status result;
    {
      ExecCtx exec_ctx;
      handshaker->DoHandshake(&args, [&](absl::Status status) {
        result = std::move(status);
        done.Notify();
      });
    }
    ep_state->write_started.WaitForNotification();
    ep_state->read_started.WaitForNotification();
    {
      ExecCtx exec_ctx;
      handshaker->Shutdown(absl::CancelledError("shutdown during write"));
    }
    done.WaitForNotification();
    EXPECT_EQ(result, absl::CancelledError("shutdown during write"));
  }
}

TEST_P(Http2SettingsHandshakerTest,
       ShutdownAfterPriorFailurePreservesOriginalError) {
  auto event_engine = grpc_event_engine::experimental::GetDefaultEventEngine();
  auto ep_state = std::make_shared<PendingEndpointState>();
  ep_state->hold_write = true;
  ep_state->complete_on_destroy = false;
  auto handshaker = MakeHttp2SettingsHandshaker(GetParam());
  HandshakerArgs args;
  args.endpoint = PendingFakeEndpoint::Create(ep_state);
  args.event_engine = event_engine.get();
  // Invalid initial SETTINGS frame (ACK flag set) triggers synchronous
  // HandshakeFailedLocked() inside DoHandshake() while the write is still in
  // flight.
  args.read_buffer.Append(Slice::FromCopiedString(MakeIncoming(
      absl::string_view("\x00\x00\x00\x04\x01\x00\x00\x00\x00", 9))));
  Notification done;
  absl::Status result;
  {
    ExecCtx exec_ctx;
    handshaker->DoHandshake(&args, [&](absl::Status status) {
      result = std::move(status);
      done.Notify();
    });
  }
  ep_state->write_started.WaitForNotification();
  {
    ExecCtx exec_ctx;
    handshaker->Shutdown(absl::CancelledError("late shutdown"));
  }
  ep_state->ReleaseHeldWrite(absl::InternalError("Endpoint closing"));
  done.WaitForNotification();
  EXPECT_FALSE(result.ok());
  EXPECT_NE(result, absl::CancelledError("late shutdown"));
  EXPECT_THAT(result.ToString(),
              ::testing::Not(::testing::HasSubstr("Endpoint closing")));
}

INSTANTIATE_TEST_SUITE_P(IsClient, Http2SettingsHandshakerTest,
                         ::testing::Bool());

}  // namespace

}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

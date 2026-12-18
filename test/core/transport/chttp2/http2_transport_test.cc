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

#include "src/core/ext/transport/chttp2/transport/http2_transport.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/slice.h>
#include <grpc/grpc.h>
#include <grpc/support/time.h>

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/call_spine.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/channelz/property_list.h"
#include "src/core/ext/transport/chttp2/transport/flow_control.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_promises.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport_stats.h"
#include "src/core/ext/transport/chttp2/transport/internal_channel_arg_names.h"
#include "src/core/ext/transport/chttp2/transport/read_context.h"
#include "src/core/ext/transport/chttp2/transport/stream.h"
#include "src/core/ext/transport/chttp2/transport/transport_common.h"
#include "src/core/ext/transport/chttp2/transport/write_cycle.h"
#include "src/core/ext/transport/chttp2/transport/write_size_policy.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/loop.h"
#include "src/core/lib/promise/party.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/promise.h"
#include "src/core/lib/promise/sleep.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/tcp_tracer.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/notification.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "test/core/transport/chttp2/http2_common_test_inputs.h"
#include "test/core/transport/util/mock_promise_endpoint.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/cleanup/cleanup.h"
#include "absl/functional/function_ref.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace http2 {
namespace testing {

class TestsNeedingStreamObjects : public ::testing::TestWithParam<bool> {
 protected:
  TestsNeedingStreamObjects()
      : transport_flow_control_(
            /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
            /*memory_owner=*/nullptr),
        is_client_(GetParam()) {}

  void SetUp() override {}

  bool is_client() const { return is_client_; }

  RefCountedPtr<Stream> CreateMinimalTestStream(const uint32_t stream_id) {
    RefCountedPtr<Arena> arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        grpc_event_engine::experimental::GetDefaultEventEngine().get());
    Arena::PoolPtr<ClientMetadata> client_initial_metadata =
        Arena::MakePooledForOverwrite<ClientMetadata>();
    client_initial_metadata->Set(HttpPathMetadata(),
                                 Slice::FromCopiedString("/foo/bar"));
    const std::unique_ptr<CallInitiatorAndHandler> call_pair =
        std::make_unique<CallInitiatorAndHandler>(
            MakeCallPair(std::move(client_initial_metadata), std::move(arena)));
    RefCountedPtr<Stream> stream =
        is_client_ ? MakeRefCounted<Stream>(call_pair->handler.StartCall(),
                                            transport_flow_control_)
                   : MakeRefCounted<Stream>(
                         call_pair->initiator, transport_flow_control_,
                         stream_id, /*allow_true_binary_metadata_peer=*/true);
    if (is_client_) {
      stream->InitializeClientStream(stream_id,
                                     /*allow_true_binary_metadata_peer=*/true);
    }
    GRPC_CHECK_EQ(stream->GetStreamId(), stream_id);
    stream_set_.push_back(std::move(stream));
    return stream_set_.back();
  }
  chttp2::TransportFlowControl transport_flow_control_;

 private:
  std::vector<RefCountedPtr<Stream>> stream_set_;
  const bool is_client_;
};

INSTANTIATE_TEST_SUITE_P(TestsNeedingStreamObjects, TestsNeedingStreamObjects,
                         ::testing::Bool());

///////////////////////////////////////////////////////////////////////////////
// Connection Preface Validation Tests

class ConnectionPrefaceValidationTest : public ::testing::Test {
 protected:
  void VerifyProtocolError(absl::StatusOr<Slice> input) {
    Http2Status result = ValidateIncomingConnectionPreface(input);
    EXPECT_FALSE(result.IsOk());
    EXPECT_EQ(result.GetType(), Http2Status::Http2ErrorType::kConnectionError);
    EXPECT_EQ(result.GetConnectionErrorCode(), Http2ErrorCode::kProtocolError);
    EXPECT_EQ(result.GetAbslConnectionError().message(),
              RFC9113::kFirstSettingsFrameServer);
  }
};

TEST_F(ConnectionPrefaceValidationTest,
       ValidateIncomingConnectionPrefaceSuccess) {
  absl::StatusOr<Slice> status =
      Slice::FromStaticString(GRPC_CHTTP2_CLIENT_CONNECT_STRING);
  Http2Status result = ValidateIncomingConnectionPreface(status);
  EXPECT_TRUE(result.IsOk());
}

TEST_F(ConnectionPrefaceValidationTest,
       ValidateIncomingConnectionPrefaceErrorStatus) {
  absl::Status error = absl::InternalError("some error");
  absl::StatusOr<Slice> status = error;
  Http2Status result = ValidateIncomingConnectionPreface(status);
  EXPECT_FALSE(result.IsOk());
  EXPECT_EQ(result.GetType(), Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(result.GetAbslConnectionError().code(),
            absl::StatusCode::kInternal);
  EXPECT_EQ(result.GetAbslConnectionError().message(), "some error");
}

TEST_F(ConnectionPrefaceValidationTest,
       ValidateIncomingConnectionPrefaceWrongString) {
  // Case 1: Random wrong string
  VerifyProtocolError(Slice::FromStaticString("WRONG STRING"));

  std::string correct_preface = GRPC_CHTTP2_CLIENT_CONNECT_STRING;

  // Case 2: One character different
  std::string wrong_preface = correct_preface;
  wrong_preface.back() = 'a';
  VerifyProtocolError(Slice::FromCopiedString(wrong_preface));

  // Case 3: One character less
  std::string short_preface =
      correct_preface.substr(0, correct_preface.length() - 1);
  VerifyProtocolError(Slice::FromCopiedString(short_preface));
}

///////////////////////////////////////////////////////////////////////////////
// Settings and ChannelArgs helpers tests

TEST(Http2CommonTransportTest, TestReadChannelArgs) {
  // Test to validate that ReadChannelArgs reads all the channel args
  // correctly.
  Http2Settings settings;
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  ChannelArgs channel_args =
      ChannelArgs()
          .Set(GRPC_ARG_HTTP2_HPACK_TABLE_SIZE_DECODER, 2048)
          .Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES, 1024)
          .Set(GRPC_ARG_HTTP2_MAX_FRAME_SIZE, 16384)
          .Set(GRPC_ARG_EXPERIMENTAL_HTTP2_PREFERRED_CRYPTO_FRAME_SIZE, true)
          .Set(GRPC_ARG_HTTP2_ENABLE_TRUE_BINARY, 1)
          .Set(GRPC_ARG_SECURITY_FRAME_ALLOWED, true);
  ReadSettingsFromChannelArgs(channel_args, settings, transport_flow_control,
                              /*is_client=*/true);
  // Settings read from ChannelArgs.
  EXPECT_EQ(settings.header_table_size(), 2048u);
  EXPECT_EQ(settings.initial_window_size(), 1024u);
  EXPECT_EQ(settings.max_frame_size(), 16384u);
  EXPECT_EQ(settings.preferred_receive_crypto_message_size(), INT_MAX);
  EXPECT_EQ(settings.allow_true_binary_metadata(), true);
  EXPECT_EQ(settings.allow_security_frame(), true);
  // Default settings
  EXPECT_EQ(settings.max_concurrent_streams(), 4294967295u);
  EXPECT_EQ(settings.max_header_list_size(), 16384u);
  EXPECT_EQ(settings.enable_push(), true);

  // If ChannelArgs don't have a value for the setting, the default must be
  // loaded into the Settings object
  Http2Settings settings2;
  EXPECT_EQ(settings2.header_table_size(), 4096u);
  EXPECT_EQ(settings2.max_concurrent_streams(), 4294967295u);
  EXPECT_EQ(settings2.initial_window_size(), 65535u);
  EXPECT_EQ(settings2.max_frame_size(), 16384u);
  // TODO(tjagtap) : [PH2][P4] : Investigate why we change it in
  // ReadSettingsFromChannelArgs . Right now ReadSettingsFromChannelArgs is
  // functinally similar to the legacy read_channel_args.
  EXPECT_EQ(settings2.max_header_list_size(), 16777216u);
  EXPECT_EQ(settings2.preferred_receive_crypto_message_size(), 0u);
  EXPECT_EQ(settings2.enable_push(), true);
  EXPECT_EQ(settings2.allow_true_binary_metadata(), false);
  EXPECT_EQ(settings2.allow_security_frame(), false);

  ReadSettingsFromChannelArgs(ChannelArgs(), settings2, transport_flow_control,
                              /*is_client=*/true);
  EXPECT_EQ(settings2.header_table_size(), 4096u);
  EXPECT_EQ(settings2.max_concurrent_streams(), 4294967295u);
  EXPECT_EQ(settings2.initial_window_size(), 65535u);
  EXPECT_EQ(settings2.max_frame_size(), 16384u);
  // TODO(tjagtap) : [PH2][P4] : Investigate why we change it in
  // ReadSettingsFromChannelArgs . Right now ReadSettingsFromChannelArgs is
  // functinally similar to the legacy read_channel_args.
  EXPECT_EQ(settings2.max_header_list_size(), 16384u);
  EXPECT_EQ(settings2.preferred_receive_crypto_message_size(), 0u);
  EXPECT_EQ(settings2.enable_push(), true);
  EXPECT_EQ(settings2.allow_true_binary_metadata(), false);
  EXPECT_EQ(settings2.allow_security_frame(), false);
}

TEST(Http2CommonTransportTest, TestReadTransportChannelArgs) {
  // Test to validate that ReadChannelArgs reads all the channel args
  // correctly into TransportChannelArgs.
  Http2Settings settings;
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);

  {
    TransportChannelArgs args;
    // 1. Test Client Defaults
    ReadChannelArgs(ChannelArgs(), args, settings, transport_flow_control,
                    /*is_client=*/true);

    EXPECT_EQ(args.keepalive_time, Duration::Infinity());
    EXPECT_EQ(args.keepalive_timeout, Duration::Infinity());
    EXPECT_EQ(args.ping_timeout, Duration::Infinity());
    EXPECT_EQ(args.settings_timeout, Duration::Infinity());
    EXPECT_EQ(args.keepalive_permit_without_calls, false);
    EXPECT_EQ(transport_flow_control.ph2_enable_rx_crypto(), false);
    EXPECT_EQ(args.max_usable_hpack_table_size, -1);
    EXPECT_GE(args.max_header_list_size_soft_limit, 8192u);
  }

  {
    // 2. Test Server Defaults
    const Http2KeepaliveDefaults server_defaults =
        GetHttp2KeepaliveDefaults(/*is_client=*/false);
    TransportChannelArgs args;
    ReadChannelArgs(ChannelArgs(), args, settings, transport_flow_control,
                    /*is_client=*/false);

    EXPECT_EQ(args.keepalive_time, server_defaults.keepalive_time);
    EXPECT_EQ(args.keepalive_timeout,
              server_defaults.keepalive_time == Duration::Infinity()
                  ? Duration::Infinity()
                  : server_defaults.keepalive_timeout);
    EXPECT_EQ(args.ping_timeout, Duration::Minutes(1));
    EXPECT_EQ(args.settings_timeout, Duration::Minutes(2));
    EXPECT_EQ(args.keepalive_permit_without_calls,
              server_defaults.keepalive_permit_without_calls);
    EXPECT_EQ(transport_flow_control.ph2_enable_rx_crypto(), false);
    EXPECT_EQ(args.max_usable_hpack_table_size, -1);
    EXPECT_GE(args.max_header_list_size_soft_limit, 8192u);
  }

  {
    // 3. Test Overrides
    TransportChannelArgs args;
    ChannelArgs channel_args =
        ChannelArgs()
            .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 10000)    // 10s
            .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 5000)  // 5s
            .Set(GRPC_ARG_PING_TIMEOUT_MS, 3000)       // 3s
            .Set(GRPC_ARG_SETTINGS_TIMEOUT, 15000)     // 15s
            .Set(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, true)
            .Set(GRPC_ARG_EXPERIMENTAL_HTTP2_PREFERRED_CRYPTO_FRAME_SIZE, true)
            .Set(GRPC_ARG_HTTP2_HPACK_TABLE_SIZE_ENCODER, 1024)
            .Set(GRPC_ARG_MAX_METADATA_SIZE, 12345);

    ReadChannelArgs(channel_args, args, settings, transport_flow_control,
                    /*is_client=*/true);

    EXPECT_EQ(args.keepalive_time, Duration::Seconds(10));
    EXPECT_EQ(args.keepalive_timeout, Duration::Seconds(5));
    EXPECT_EQ(args.ping_timeout, Duration::Seconds(3));
    EXPECT_EQ(args.settings_timeout, Duration::Seconds(15));
    EXPECT_EQ(args.keepalive_permit_without_calls, true);
    EXPECT_EQ(transport_flow_control.ph2_enable_rx_crypto(), true);
    EXPECT_EQ(args.max_usable_hpack_table_size, 1024);
    EXPECT_EQ(args.max_header_list_size_soft_limit, 12345u);
  }

  {
    // 4. Test Settings Timeout logic derived from keepalive_timeout
    TransportChannelArgs args;
    ChannelArgs channel_args_2 =
        ChannelArgs()
            .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 100000)  // 100s, just to be finite
            .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 70000);  // 70s

    ReadChannelArgs(channel_args_2, args, settings, transport_flow_control,
                    /*is_client=*/true);

    EXPECT_EQ(args.settings_timeout, Duration::Seconds(140));
  }
}

TransportChannelArgs ReadTransportChannelArgs(const ChannelArgs& channel_args,
                                              const bool is_client) {
  Http2Settings settings;
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  TransportChannelArgs args;
  ReadChannelArgs(channel_args, args, settings, transport_flow_control,
                  is_client);
  return args;
}

// Verifies that ReadChannelArgs() resolves the keepalive settings of a client
// or server transport with no keepalive channel args to `expected`.
void VerifyKeepaliveDefaults(const Http2KeepaliveDefaults& expected,
                             const bool is_client) {
  SCOPED_TRACE(is_client ? "client" : "server");
  const TransportChannelArgs args =
      ReadTransportChannelArgs(ChannelArgs(), is_client);

  EXPECT_EQ(args.keepalive_time, expected.keepalive_time);
  EXPECT_EQ(args.keepalive_permit_without_calls,
            expected.keepalive_permit_without_calls);
  if (expected.keepalive_time == Duration::Infinity()) {
    // Keepalive is disabled, so no keepalive, ping or settings timeout applies.
    EXPECT_EQ(args.keepalive_timeout, Duration::Infinity());
    EXPECT_EQ(args.ping_timeout, Duration::Infinity());
    EXPECT_EQ(args.settings_timeout, Duration::Infinity());
    return;
  }
  EXPECT_EQ(args.keepalive_timeout, expected.keepalive_timeout);
  EXPECT_EQ(args.ping_timeout, Duration::Minutes(1));
  EXPECT_EQ(args.settings_timeout,
            std::max(expected.keepalive_timeout * 2, Duration::Minutes(2)));
}

// Tests configuring default keepalive settings via
// SetHttp2KeepaliveDefaultsFromChannelArgs() and verifies how
// ReadChannelArgs() resolves them against channel args.
TEST(Http2CommonTransportTest, TestReadTransportChannelArgsKeepaliveDefaults) {
  // Save the current keepalive defaults and restore them when the test
  // finishes.
  const Http2KeepaliveDefaults saved_client_defaults =
      GetHttp2KeepaliveDefaults(/*is_client=*/true);
  const Http2KeepaliveDefaults saved_server_defaults =
      GetHttp2KeepaliveDefaults(/*is_client=*/false);
  const absl::Cleanup restore_keepalive_defaults = [saved_client_defaults,
                                                    saved_server_defaults] {
    TestOnlySetHttp2KeepaliveDefaults(saved_client_defaults,
                                      /*is_client=*/true);
    TestOnlySetHttp2KeepaliveDefaults(saved_server_defaults,
                                      /*is_client=*/false);
  };

  // 1. Override the server keepalive defaults and verify that a server
  // transport with empty channel args uses them.
  SetHttp2KeepaliveDefaultsFromChannelArgs(
      ChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 600000)    // 10min
          .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 15000)  // 15s
          .Set(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, true),
      /*is_client=*/false);
  const Http2KeepaliveDefaults overridden_server_defaults = {
      /*keepalive_time=*/Duration::Minutes(10),
      /*keepalive_timeout=*/Duration::Seconds(15),
      /*keepalive_permit_without_calls=*/true};
  VerifyKeepaliveDefaults(overridden_server_defaults, /*is_client=*/false);

  // 2. Verify that the client defaults are unaffected by the server override.
  VerifyKeepaliveDefaults(saved_client_defaults, /*is_client=*/true);

  // 3. Override the client keepalive defaults and verify that the server
  // defaults are unaffected by the client override.
  SetHttp2KeepaliveDefaultsFromChannelArgs(
      ChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 45000)     // 45s
          .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 10000)  // 10s
          .Set(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, true),
      /*is_client=*/true);
  const Http2KeepaliveDefaults overridden_client_defaults = {
      /*keepalive_time=*/Duration::Seconds(45),
      /*keepalive_timeout=*/Duration::Seconds(10),
      /*keepalive_permit_without_calls=*/true};
  VerifyKeepaliveDefaults(overridden_client_defaults, /*is_client=*/true);
  VerifyKeepaliveDefaults(overridden_server_defaults, /*is_client=*/false);

  // 4. Verify that explicit channel args take precedence over the defaults.
  const TransportChannelArgs explicit_args = ReadTransportChannelArgs(
      ChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 30000)    // 30s
          .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 5000)  // 5s
          .Set(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, false),
      /*is_client=*/false);
  EXPECT_EQ(explicit_args.keepalive_time, Duration::Seconds(30));
  EXPECT_EQ(explicit_args.keepalive_timeout, Duration::Seconds(5));
  EXPECT_EQ(explicit_args.keepalive_permit_without_calls, false);

  // 5. Verify that updating a subset of keepalive args leaves the other
  // defaults unchanged.
  SetHttp2KeepaliveDefaultsFromChannelArgs(
      ChannelArgs().Set(GRPC_ARG_KEEPALIVE_TIME_MS, 300000),  // 5min
      /*is_client=*/false);
  const Http2KeepaliveDefaults partially_updated_server_defaults = {
      /*keepalive_time=*/Duration::Minutes(5),
      /*keepalive_timeout=*/Duration::Seconds(15),
      /*keepalive_permit_without_calls=*/true};
  VerifyKeepaliveDefaults(partially_updated_server_defaults,
                          /*is_client=*/false);

  // 6. Verify that empty channel args leave the defaults of both sides
  // unchanged.
  SetHttp2KeepaliveDefaultsFromChannelArgs(ChannelArgs(), /*is_client=*/true);
  SetHttp2KeepaliveDefaultsFromChannelArgs(ChannelArgs(), /*is_client=*/false);
  VerifyKeepaliveDefaults(overridden_client_defaults, /*is_client=*/true);
  VerifyKeepaliveDefaults(partially_updated_server_defaults,
                          /*is_client=*/false);
}

// Tests edge case handling for keepalive defaults and channel args.
TEST(Http2CommonTransportTest,
     TestReadTransportChannelArgsKeepaliveDefaultsEdgeValues) {
  // Save the current keepalive defaults and restore them when the test
  // finishes.
  const Http2KeepaliveDefaults saved_client_defaults =
      GetHttp2KeepaliveDefaults(/*is_client=*/true);
  const Http2KeepaliveDefaults saved_server_defaults =
      GetHttp2KeepaliveDefaults(/*is_client=*/false);
  const absl::Cleanup restore_keepalive_defaults = [saved_client_defaults,
                                                    saved_server_defaults] {
    TestOnlySetHttp2KeepaliveDefaults(saved_client_defaults,
                                      /*is_client=*/true);
    TestOnlySetHttp2KeepaliveDefaults(saved_server_defaults,
                                      /*is_client=*/false);
  };

  // 1. The setter clamps a non-positive keepalive time to 1ms and a negative
  // keepalive timeout to zero.
  SetHttp2KeepaliveDefaultsFromChannelArgs(
      ChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 0)
          .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, -1)
          .Set(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, false),
      /*is_client=*/false);
  const Http2KeepaliveDefaults clamped_server_defaults = {
      /*keepalive_time=*/Duration::Milliseconds(1),
      /*keepalive_timeout=*/Duration::Zero(),
      /*keepalive_permit_without_calls=*/false};
  VerifyKeepaliveDefaults(clamped_server_defaults, /*is_client=*/false);

  // 2. INT_MAX maps to an infinite keepalive time and timeout, which disables
  // keepalive by default.
  SetHttp2KeepaliveDefaultsFromChannelArgs(
      ChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX)
          .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, INT_MAX),
      /*is_client=*/false);
  const Http2KeepaliveDefaults infinite_server_defaults = {
      /*keepalive_time=*/Duration::Infinity(),
      /*keepalive_timeout=*/Duration::Infinity(),
      /*keepalive_permit_without_calls=*/false};
  EXPECT_EQ(GetHttp2KeepaliveDefaults(/*is_client=*/false).keepalive_timeout,
            Duration::Infinity());
  VerifyKeepaliveDefaults(infinite_server_defaults, /*is_client=*/false);

  // 3. INT_MIN maps to a negative infinite duration, which the setter clamps
  // like any other non-positive value.
  SetHttp2KeepaliveDefaultsFromChannelArgs(
      ChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MIN)
          .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, INT_MIN),
      /*is_client=*/false);
  VerifyKeepaliveDefaults(clamped_server_defaults, /*is_client=*/false);

  // 4. ReadChannelArgs() applies the same clamping to explicit keepalive
  // channel args.
  const TransportChannelArgs clamped_args =
      ReadTransportChannelArgs(ChannelArgs()
                                   .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 0)
                                   .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, -1),
                               /*is_client=*/true);
  EXPECT_EQ(clamped_args.keepalive_time, Duration::Milliseconds(1));
  EXPECT_EQ(clamped_args.keepalive_timeout, Duration::Zero());
  const TransportChannelArgs negative_infinite_args =
      ReadTransportChannelArgs(ChannelArgs()
                                   .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MIN)
                                   .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, INT_MIN),
                               /*is_client=*/true);
  EXPECT_EQ(negative_infinite_args.keepalive_time, Duration::Milliseconds(1));
  EXPECT_EQ(negative_infinite_args.keepalive_timeout, Duration::Zero());

  // 5. An explicit infinite keepalive time disables the keepalive, ping and
  // settings timeouts even when the defaults are finite.
  SetHttp2KeepaliveDefaultsFromChannelArgs(
      ChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, 600000)     // 10min
          .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 15000),  // 15s
      /*is_client=*/false);
  const TransportChannelArgs infinite_time_args = ReadTransportChannelArgs(
      ChannelArgs().Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX),
      /*is_client=*/false);
  EXPECT_EQ(infinite_time_args.keepalive_time, Duration::Infinity());
  EXPECT_EQ(infinite_time_args.keepalive_timeout, Duration::Infinity());
  EXPECT_EQ(infinite_time_args.ping_timeout, Duration::Infinity());
  EXPECT_EQ(infinite_time_args.settings_timeout, Duration::Infinity());

  // 6. An explicit keepalive timeout is still honoured when the keepalive time
  // is infinite.
  const TransportChannelArgs explicit_timeout_args = ReadTransportChannelArgs(
      ChannelArgs()
          .Set(GRPC_ARG_KEEPALIVE_TIME_MS, INT_MAX)
          .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 5000),  // 5s
      /*is_client=*/false);
  EXPECT_EQ(explicit_timeout_args.keepalive_time, Duration::Infinity());
  EXPECT_EQ(explicit_timeout_args.keepalive_timeout, Duration::Seconds(5));
  EXPECT_EQ(explicit_timeout_args.ping_timeout, Duration::Infinity());
  EXPECT_EQ(explicit_timeout_args.settings_timeout, Duration::Minutes(2));
}

///////////////////////////////////////////////////////////////////////////////
// Flow control helpers tests

TEST(Http2CommonTransportTest, ProcessOutgoingDataFrameFlowControlTest) {
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  chttp2::StreamFlowControl stream_flow_control(&transport_flow_control);
  EXPECT_EQ(transport_flow_control.remote_window(), chttp2::kDefaultWindow);
  EXPECT_EQ(stream_flow_control.remote_window_delta(), 0);

  ProcessOutgoingDataFrameFlowControl(stream_flow_control, 1000);
  EXPECT_EQ(transport_flow_control.remote_window(),
            chttp2::kDefaultWindow - 1000);
  EXPECT_EQ(stream_flow_control.remote_window_delta(), -1000);

  // Test with 0 tokens consumed
  for (int i = 0; i < 3; ++i) {
    ProcessOutgoingDataFrameFlowControl(stream_flow_control, 0);
    EXPECT_EQ(transport_flow_control.remote_window(),
              chttp2::kDefaultWindow - 1000);
    EXPECT_EQ(stream_flow_control.remote_window_delta(), -1000);
  }
}

TEST(Http2CommonTransportTest, ProcessIncomingDataFrameFlowControlNullStream) {
  const uint32_t frame_payload_size = 20000;
  chttp2::TransportFlowControl flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  const Http2FrameHeader frame_header{
      /*length=*/frame_payload_size,
      /*type=*/0u,  // DATA Frame
      /*flags=*/0u,
      /*stream_id=*/1u,
  };

  EXPECT_EQ(flow_control.test_only_announced_window(), chttp2::kDefaultWindow);

  // First DATA frame of size frame_payload_size
  ValueOrHttp2Status<chttp2::FlowControlAction> action1 =
      ProcessIncomingDataFrameFlowControl(frame_header, flow_control,
                                          /*stream=*/nullptr);
  EXPECT_TRUE(action1.IsOk());
  EXPECT_EQ(flow_control.test_only_announced_window(),
            chttp2::kDefaultWindow - frame_payload_size);

  // 2nd DATA frame of size frame_payload_size
  ValueOrHttp2Status<chttp2::FlowControlAction> action2 =
      ProcessIncomingDataFrameFlowControl(frame_header, flow_control,
                                          /*stream=*/nullptr);
  EXPECT_TRUE(action2.IsOk());
  EXPECT_EQ(flow_control.test_only_announced_window(),
            chttp2::kDefaultWindow - 2 * frame_payload_size);

  // 3rd DATA frame of size frame_payload_size
  ValueOrHttp2Status<chttp2::FlowControlAction> action3 =
      ProcessIncomingDataFrameFlowControl(frame_header, flow_control,
                                          /*stream=*/nullptr);
  EXPECT_TRUE(action3.IsOk());
  EXPECT_EQ(flow_control.test_only_announced_window(),
            chttp2::kDefaultWindow - 3 * frame_payload_size);

  // 4th DATA frame of size frame_payload_size.
  // This will fail because the flow control window is exhausted.
  ValueOrHttp2Status<chttp2::FlowControlAction> action4 =
      ProcessIncomingDataFrameFlowControl(frame_header, flow_control,
                                          /*stream=*/nullptr);
  // Invalid operation because flow control window was exceeded.
  EXPECT_FALSE(action4.IsOk());
  EXPECT_EQ(action4.GetErrorType(),
            Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(action4.GetConnectionErrorCode(),
            Http2ErrorCode::kFlowControlError);
  EXPECT_EQ(action4.DebugString(),
            "Connection Error: {Error Code:FLOW_CONTROL_ERROR, Message:frame "
            "of size 20000 overflows local window of 5535}");
}

TEST(Http2CommonTransportTest, ProcessIncomingDataFrameFlowControlNullStream1) {
  const uint32_t frame_payload_size = 60000;
  chttp2::TransportFlowControl flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  Http2FrameHeader frame_header{
      /*length=*/frame_payload_size,
      /*type=*/0u,  // DATA Frame
      /*flags=*/0u,
      /*stream_id=*/1u,
  };

  EXPECT_EQ(flow_control.test_only_announced_window(), chttp2::kDefaultWindow);

  // Receive first large DATA frame.
  ValueOrHttp2Status<chttp2::FlowControlAction> action1 =
      ProcessIncomingDataFrameFlowControl(frame_header, flow_control,
                                          /*stream=*/nullptr);
  EXPECT_TRUE(action1.IsOk());
  EXPECT_EQ(flow_control.test_only_announced_window(),
            chttp2::kDefaultWindow - frame_payload_size);

  // Send the flow control update to peer
  uint32_t increment = flow_control.MaybeSendUpdate(/*writing_anyway=*/true);

  // Receive 2nd large DATA frame.
  // This should be accepted because we sent fresh flow control tokens.
  ValueOrHttp2Status<chttp2::FlowControlAction> action2 =
      ProcessIncomingDataFrameFlowControl(frame_header, flow_control,
                                          /*stream=*/nullptr);
  EXPECT_TRUE(action2.IsOk());
  EXPECT_EQ(flow_control.test_only_announced_window(),
            (chttp2::kDefaultWindow + increment) - 2 * frame_payload_size);

  // For an empty DATA frame the flow control window must not change.
  // All empty DATA frames should be accepted by flow control.
  frame_header.length = 0;
  for (int i = 0; i < 3; ++i) {
    ValueOrHttp2Status<chttp2::FlowControlAction> action3 =
        ProcessIncomingDataFrameFlowControl(frame_header, flow_control,
                                            /*stream=*/nullptr);
    EXPECT_TRUE(action3.IsOk());
    EXPECT_EQ(flow_control.test_only_announced_window(),
              (chttp2::kDefaultWindow + increment) - 2 * frame_payload_size);
  }
}

TEST_P(TestsNeedingStreamObjects,
       ProcessIncomingDataFrameFlowControlWithStream) {
  const uint32_t frame_payload_size = 20000;
  RefCountedPtr<Stream> stream = CreateMinimalTestStream(1);
  const Http2FrameHeader frame_header{
      /*length=*/frame_payload_size,
      /*type=*/0u,  // DATA Frame
      /*flags=*/0u,
      /*stream_id=*/1u,
  };

  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            chttp2::kDefaultWindow);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            0);

  // First DATA frame of size frame_payload_size
  ValueOrHttp2Status<chttp2::FlowControlAction> action1 =
      ProcessIncomingDataFrameFlowControl(frame_header, transport_flow_control_,
                                          stream.get());
  EXPECT_TRUE(action1.IsOk());
  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            chttp2::kDefaultWindow - frame_payload_size);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            -static_cast<int64_t>(frame_payload_size));

  // 2nd DATA frame of size frame_payload_size
  ValueOrHttp2Status<chttp2::FlowControlAction> action2 =
      ProcessIncomingDataFrameFlowControl(frame_header, transport_flow_control_,
                                          stream.get());
  EXPECT_TRUE(action2.IsOk());
  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            chttp2::kDefaultWindow - 2 * frame_payload_size);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            -2 * static_cast<int64_t>(frame_payload_size));

  // 3rd DATA frame of size frame_payload_size
  ValueOrHttp2Status<chttp2::FlowControlAction> action3 =
      ProcessIncomingDataFrameFlowControl(frame_header, transport_flow_control_,
                                          stream.get());
  EXPECT_TRUE(action3.IsOk());
  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            chttp2::kDefaultWindow - 3 * frame_payload_size);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            -3 * static_cast<int64_t>(frame_payload_size));

  // 4th DATA frame of size frame_payload_size.
  // This will fail because the flow control window is exhausted.
  ValueOrHttp2Status<chttp2::FlowControlAction> action4 =
      ProcessIncomingDataFrameFlowControl(frame_header, transport_flow_control_,
                                          stream.get());
  // Invalid operation because flow control window was exceeded.
  EXPECT_FALSE(action4.IsOk());
  EXPECT_EQ(action4.GetErrorType(),
            Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(action4.GetConnectionErrorCode(),
            Http2ErrorCode::kFlowControlError);
  EXPECT_EQ(action4.DebugString(),
            "Connection Error: {Error Code:FLOW_CONTROL_ERROR, Message:frame "
            "of size 20000 overflows local window of 5535}");
}

TEST_P(TestsNeedingStreamObjects,
       ProcessIncomingDataFrameTransportWindowUpdate) {
  const uint32_t frame_payload_size = 60000;
  RefCountedPtr<Stream> stream = CreateMinimalTestStream(1);
  const Http2FrameHeader frame_header{
      /*length=*/frame_payload_size,
      /*type=*/0u,  // DATA Frame
      /*flags=*/0u,
      /*stream_id=*/1u,
  };

  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            chttp2::kDefaultWindow);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            0);

  // Receive first large DATA frame.
  ValueOrHttp2Status<chttp2::FlowControlAction> action1 =
      ProcessIncomingDataFrameFlowControl(frame_header, transport_flow_control_,
                                          stream.get());
  EXPECT_TRUE(action1.IsOk());
  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            chttp2::kDefaultWindow - frame_payload_size);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            -static_cast<int64_t>(frame_payload_size));

  // Send the flow control update to peer for transport
  uint32_t increment =
      transport_flow_control_.MaybeSendUpdate(/*writing_anyway=*/true);
  EXPECT_GT(increment, 0);
  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            chttp2::kDefaultWindow - frame_payload_size + increment);

  // Receive 2nd large DATA frame.
  // This should be fail because stream window is not updated.
  ValueOrHttp2Status<chttp2::FlowControlAction> action2 =
      ProcessIncomingDataFrameFlowControl(frame_header, transport_flow_control_,
                                          stream.get());
  EXPECT_FALSE(action2.IsOk());
  EXPECT_EQ(action2.GetErrorType(),
            Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(action2.GetConnectionErrorCode(),
            Http2ErrorCode::kFlowControlError);
  EXPECT_EQ(
      action2.DebugString(),
      "Connection Error: {Error Code:FLOW_CONTROL_ERROR, Message:frame of "
      "size 60000 overflows local window of 5535}");
}

TEST_P(TestsNeedingStreamObjects,
       ProcessIncomingDataFrameTransportAndStreamWindowUpdate) {
  const uint32_t frame_payload_size = 60000;
  RefCountedPtr<Stream> stream = CreateMinimalTestStream(1);
  const Http2FrameHeader frame_header{
      /*length=*/frame_payload_size,
      /*type=*/0u,  // DATA Frame
      /*flags=*/0u,
      /*stream_id=*/1u,
  };
  int64_t expected_announced_window = chttp2::kDefaultWindow;
  int64_t expected_announced_window_delta = 0;

  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            expected_announced_window);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            expected_announced_window_delta);

  // Receive first large DATA frame.
  ValueOrHttp2Status<chttp2::FlowControlAction> action1 =
      ProcessIncomingDataFrameFlowControl(frame_header, transport_flow_control_,
                                          stream.get());
  expected_announced_window -= frame_payload_size;
  expected_announced_window_delta -= frame_payload_size;
  EXPECT_TRUE(action1.IsOk());
  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            expected_announced_window);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            expected_announced_window_delta);

  chttp2::StreamFlowControl::IncomingUpdateContext stream_flow_control_context(
      &stream->GetStreamFlowControl());
  stream_flow_control_context.SetMinProgressSize(frame_payload_size);
  chttp2::FlowControlAction action = stream_flow_control_context.MakeAction();
  EXPECT_EQ(action.send_stream_update(),
            chttp2::FlowControlAction::Urgency::UPDATE_IMMEDIATELY);

  // Send the flow control update to peer for stream
  uint32_t transport_increment =
      transport_flow_control_.MaybeSendUpdate(/*writing_anyway=*/true);
  uint32_t stream_increment = stream->GetStreamFlowControl().MaybeSendUpdate();
  EXPECT_GT(transport_increment, 0);
  EXPECT_GT(stream_increment, 0);
  expected_announced_window += transport_increment;
  expected_announced_window_delta += stream_increment;
  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            expected_announced_window);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            expected_announced_window_delta);

  // Receive 2nd large DATA frame.
  ValueOrHttp2Status<chttp2::FlowControlAction> action2 =
      ProcessIncomingDataFrameFlowControl(frame_header, transport_flow_control_,
                                          stream.get());
  EXPECT_TRUE(action2.IsOk());
  expected_announced_window -= frame_payload_size;
  expected_announced_window_delta -= frame_payload_size;
  EXPECT_EQ(transport_flow_control_.test_only_announced_window(),
            expected_announced_window);
  EXPECT_EQ(stream->GetStreamFlowControl().test_only_announced_window_delta(),
            expected_announced_window_delta);
}

TEST(Http2CommonTransportTest,
     ProcessIncomingWindowUpdateFrameFlowControlNullStream) {
  chttp2::TransportFlowControl flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  Http2TransportStats http2_transport_stats((ChannelArgs()));
  EXPECT_EQ(flow_control.remote_window(), chttp2::kDefaultWindow);

  Http2WindowUpdateFrame frame;
  frame.increment = 1000;

  // If stream_id != 0 and stream is null, no change in flow control window.
  frame.stream_id = 1;
  ProcessIncomingWindowUpdateFrameFlowControl(frame, flow_control,
                                              /*stream=*/nullptr,
                                              http2_transport_stats);
  EXPECT_EQ(flow_control.remote_window(), chttp2::kDefaultWindow);

  // If stream_id == 0, transport flow control window should increase.
  frame.stream_id = 0;
  ProcessIncomingWindowUpdateFrameFlowControl(frame, flow_control,
                                              /*stream=*/nullptr,
                                              http2_transport_stats);
  EXPECT_EQ(flow_control.remote_window(), chttp2::kDefaultWindow + 1000);

  // If increment is 0, no change in flow control window.
  // Although 0 increment would be a connection layer at the frame parsing
  // layer, we should be graceful with it at this layer.
  frame.increment = 0;
  frame.stream_id = 0;
  ProcessIncomingWindowUpdateFrameFlowControl(frame, flow_control,
                                              /*stream=*/nullptr,
                                              http2_transport_stats);
  EXPECT_EQ(flow_control.remote_window(), chttp2::kDefaultWindow + 1000);
  frame.stream_id = 1;
  ProcessIncomingWindowUpdateFrameFlowControl(frame, flow_control,
                                              /*stream=*/nullptr,
                                              http2_transport_stats);
  EXPECT_EQ(flow_control.remote_window(), chttp2::kDefaultWindow + 1000);

  // Large increment
  frame.increment = 10000;
  frame.stream_id = 0;
  ProcessIncomingWindowUpdateFrameFlowControl(frame, flow_control,
                                              /*stream=*/nullptr,
                                              http2_transport_stats);
  EXPECT_EQ(flow_control.remote_window(),
            chttp2::kDefaultWindow + 1000 + 10000);
}

TEST_P(TestsNeedingStreamObjects,
       ProcessIncomingWindowUpdateFrameFlowControlWithStream) {
  RefCountedPtr<Stream> stream = CreateMinimalTestStream(1);
  Http2TransportStats http2_transport_stats((ChannelArgs()));
  EXPECT_EQ(transport_flow_control_.remote_window(), chttp2::kDefaultWindow);
  EXPECT_EQ(stream->GetStreamFlowControl().remote_window_delta(), 0);

  Http2WindowUpdateFrame frame;
  frame.increment = 1000;

  // If stream_id != 0 and stream is not null, stream flow control window
  // should increase.
  frame.stream_id = 1;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);
  EXPECT_EQ(transport_flow_control_.remote_window(), chttp2::kDefaultWindow);
  EXPECT_EQ(stream->GetStreamFlowControl().remote_window_delta(), 1000);

  // If stream_id == 0, transport flow control window should increase.
  frame.stream_id = 0;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);
  EXPECT_EQ(transport_flow_control_.remote_window(),
            chttp2::kDefaultWindow + 1000);
  EXPECT_EQ(stream->GetStreamFlowControl().remote_window_delta(), 1000);

  // If increment is 0, no change in flow control window.
  // Although 0 increment would be a connection layer at the frame parsing
  // layer, we should be graceful with it at this layer.
  frame.increment = 0;
  frame.stream_id = 0;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);
  EXPECT_EQ(transport_flow_control_.remote_window(),
            chttp2::kDefaultWindow + 1000);
  EXPECT_EQ(stream->GetStreamFlowControl().remote_window_delta(), 1000);
  frame.stream_id = 1;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);
  EXPECT_EQ(transport_flow_control_.remote_window(),
            chttp2::kDefaultWindow + 1000);
  EXPECT_EQ(stream->GetStreamFlowControl().remote_window_delta(), 1000);

  // Large increment
  frame.increment = 10000;
  frame.stream_id = 1;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);
  EXPECT_EQ(transport_flow_control_.remote_window(),
            chttp2::kDefaultWindow + 1000);
  EXPECT_EQ(stream->GetStreamFlowControl().remote_window_delta(), 1000 + 10000);
}

TEST_P(TestsNeedingStreamObjects,
       ProcessIncomingWindowUpdateFrameFlowControlRecordsStats) {
  // Purpose: Verify that ProcessIncomingWindowUpdateFrameFlowControl records
  // stream and transport remote window update sizes and periods via
  // Http2TransportStats.
  // Assertions:
  // - Stream WINDOW_UPDATE with nullptr stream is ignored and records no stats.
  // - First stream/transport WINDOW_UPDATE records remote window update size,
  //   but does not record period (since initial timestamp is InfPast).
  // - Second stream/transport WINDOW_UPDATE records both remote window update
  //   size and window update period.
  RefCountedPtr<Stream> stream = CreateMinimalTestStream(1u);
  Http2TransportStats http2_transport_stats((ChannelArgs()));
  const Http2GlobalStatsTestHelper stats_helper;

  Http2WindowUpdateFrame frame;

  // Step 1: Stream WINDOW_UPDATE with nullptr stream (closed/unknown stream)
  // should be ignored and record no stats.
  frame.stream_id = 1u;
  frame.increment = 500u;
  ProcessIncomingWindowUpdateFrameFlowControl(frame, transport_flow_control_,
                                              /*stream=*/nullptr,
                                              http2_transport_stats);

  stats_helper.ExpectStreamRemoteWindowUpdateTotalCount(
      /*expected_count=*/0.0);
  stats_helper.ExpectStreamWindowUpdatePeriodTotalCount(
      /*expected_count=*/0.0);

  // Step 2: First stream WINDOW_UPDATE (stream_id = 1, increment = 1000).
  // Should record remote window update size, but NOT period.
  frame.stream_id = 1u;
  frame.increment = 1000u;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);

  stats_helper.ExpectStreamRemoteWindowUpdate(/*value=*/1000,
                                              /*expected_count=*/1u);
  stats_helper.ExpectStreamWindowUpdatePeriodTotalCount(
      /*expected_count=*/0.0);

  // Step 3: Second stream WINDOW_UPDATE (stream_id = 1, increment = 10000).
  // Should record both remote window update size and period.
  frame.stream_id = 1u;
  frame.increment = 10000u;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);

  stats_helper.ExpectStreamRemoteWindowUpdate(/*value=*/1000,
                                              /*expected_count=*/1u);
  stats_helper.ExpectStreamRemoteWindowUpdate(/*value=*/10000,
                                              /*expected_count=*/1u);
  stats_helper.ExpectStreamWindowUpdatePeriodTotalCount(
      /*expected_count=*/1.0);

  // Step 4: First transport WINDOW_UPDATE (stream_id = 0, increment = 1000).
  // Should record remote window update size, but NOT period.
  frame.stream_id = 0u;
  frame.increment = 1000u;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);

  stats_helper.ExpectTransportRemoteWindowUpdate(/*value=*/1000,
                                                 /*expected_count=*/1u);
  stats_helper.ExpectTransportWindowUpdatePeriodTotalCount(
      /*expected_count=*/0.0);

  // Step 5: Second transport WINDOW_UPDATE (stream_id = 0, increment = 10000).
  // Should record both remote window update size and period.
  frame.stream_id = 0u;
  frame.increment = 10000u;
  ProcessIncomingWindowUpdateFrameFlowControl(
      frame, transport_flow_control_, stream.get(), http2_transport_stats);

  stats_helper.ExpectTransportRemoteWindowUpdate(/*value=*/1000,
                                                 /*expected_count=*/1u);
  stats_helper.ExpectTransportRemoteWindowUpdate(/*value=*/10000,
                                                 /*expected_count=*/1u);
  stats_helper.ExpectTransportWindowUpdatePeriodTotalCount(
      /*expected_count=*/1.0);
}

///////////////////////////////////////////////////////////////////////////////
// Read and Write helper tests

class Http2ReadContextTest : public ::testing::Test {
 protected:
  RefCountedPtr<Party> MakeParty() {
    RefCountedPtr<Arena> arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine_.get());
    return Party::Make(std::move(arena));
  }

 private:
  std::shared_ptr<grpc_event_engine::experimental::EventEngine> event_engine_ =
      grpc_event_engine::experimental::GetDefaultEventEngine();
};

TEST_F(Http2ReadContextTest, WakeWithoutPause) {
  // Test that calling ResumeReadLoopIfPaused before MaybePauseReadLoop has
  // no effect and does not crash.
  ReadLoopPauseRestart read_loop_manager;
  read_loop_manager.ResumeReadLoopIfPaused();
  read_loop_manager.ResumeReadLoopIfPaused();
  read_loop_manager.ResumeReadLoopIfPaused();
  read_loop_manager.MaybePauseReadLoop();
  read_loop_manager.SetPauseReadLoop();
}

class SimulatedTransport : public RefCounted<SimulatedTransport> {
 public:
  auto SimulatedReadAndProcessOneFrame() {
    return [self = this->Ref()]() -> Poll<absl::Status> {
      ++(self->i);
      if (self->i % 2 == 0) {
        // Doing this alternate times to make sure that SetPauseReadLoop is
        // idempotent
        absl::StrAppend(&self->execution_order, "Pause ");
        return self->read_loop_manager.MaybePauseReadLoop();
      }
      absl::StrAppend(&self->execution_order, ". ");
      return absl::OkStatus();
    };
  }
  auto SimulatedReadLoop() {
    return AssertResultType<absl::Status>(Loop([self = this->Ref()]() {
      return TrySeq(self->SimulatedReadAndProcessOneFrame(),
                    [self]() -> LoopCtl<absl::Status> {
                      if (self->i < 10) {
                        absl::StrAppend(&self->execution_order, "SetPause ");
                        self->read_loop_manager.SetPauseReadLoop();
                        return Continue();
                      }
                      absl::StrAppend(&self->execution_order, "EndRead ");
                      self->did_end_read = true;
                      return absl::OkStatus();
                    });
    }));
  }
  auto SimulatedOneWrite() {
    return [self = this->Ref()]() -> Poll<absl::Status> {
      absl::StrAppend(&self->execution_order, "Wake ");
      self->read_loop_manager.ResumeReadLoopIfPaused();
      return absl::OkStatus();
    };
  }

  auto SimulatedWriteLoop() {
    return AssertResultType<absl::Status>(Loop([self = this->Ref()]() {
      return TrySeq(Sleep(Duration::Milliseconds(100)),
                    self->SimulatedOneWrite(),
                    [self]() -> LoopCtl<absl::Status> {
                      if (self->did_end_read) {
                        absl::StrAppend(&self->execution_order, "EndWrite ");
                        return absl::OkStatus();
                      }
                      absl::StrAppend(&self->execution_order, "_ ");
                      return Continue();
                    });
    }));
  }

  std::string execution_order;

 private:
  ReadLoopPauseRestart read_loop_manager;
  int i = 0;
  bool did_end_read = false;
};

TEST_F(Http2ReadContextTest, PauseAndWake) {
  RefCountedPtr<SimulatedTransport> transport =
      MakeRefCounted<SimulatedTransport>();
  ExecCtx ctx;
  RefCountedPtr<Party> party = MakeParty();
  Notification n1;
  Notification n2;
  party->Spawn("Read", transport->SimulatedReadLoop(),
               [&n1](absl::Status status) { n1.Notify(); });
  party->Spawn("Write", transport->SimulatedWriteLoop(),
               [&n2](absl::Status status) { n2.Notify(); });
  n1.WaitForNotification();
  n2.WaitForNotification();
  EXPECT_STREQ(transport->execution_order.c_str(),
               ". SetPause Pause Wake _ . SetPause Pause Wake _ . "
               "SetPause Pause Wake _ . SetPause Pause Wake _ . "
               "SetPause Pause Wake _ . EndRead Wake EndWrite ");
}

TEST_F(Http2ReadContextTest, SetAndGetFrameHeader) {
  // Purpose: Verify that SetCurrentFrameHeader stores header attributes
  // correctly. Assertions: GetCurrentFrameHeader returns the exact frame header
  // that was set.
  util::testing::MockPromiseEndpoint mock_endpoint(1234);
  ReadContext context(
      /*max_new_streams_per_read_cycle=*/32u, mock_endpoint.promise_endpoint,
      true, GrpcErrors::kMaxSecurityFrameSize,
      /*ping_on_rst_stream_percent=*/1u, Http2TransportStats(ChannelArgs()));
  const Http2FrameHeader header{/*length=*/100u, /*type=*/1u, /*flags=*/2u,
                                /*stream_id=*/3u};

  context.SetCurrentFrameHeader(header);
  const Http2FrameHeader& retrieved_header = context.GetCurrentFrameHeader();
  EXPECT_EQ(retrieved_header.length, 100u);
  EXPECT_EQ(retrieved_header.type, 1u);
  EXPECT_EQ(retrieved_header.flags, 2u);
  EXPECT_EQ(retrieved_header.stream_id, 3u);
}

TEST_F(Http2ReadContextTest, ReadCycleFramesLimits) {
  // Verify that MaybePauseReadLoop only pauses when frame limit is reached.
  // Assertions: MaybePauseReadLoop does not pause under limit, but pauses at
  // limit.
  ExecCtx ctx;
  const RefCountedPtr<Party> party = MakeParty();
  bool was_pending_under_limit = false;
  bool was_pending_at_limit = false;
  Notification notification;

  party->Spawn(
      "TestFramesLimits",
      [&was_pending_under_limit,
       &was_pending_at_limit]() -> Poll<absl::Status> {
        util::testing::MockPromiseEndpoint mock_endpoint(1234);
        ReadContext read_context(/*max_new_streams_per_read_cycle=*/32u,
                                 mock_endpoint.promise_endpoint, true,
                                 GrpcErrors::kMaxSecurityFrameSize,
                                 /*ping_on_rst_stream_percent=*/1u,
                                 Http2TransportStats(ChannelArgs()));
        const Http2FrameHeader header = {
            0u,  // length
            0u,  // type
            0u,  // flags
            1u   // stream_id
        };

        // Step 1: Set frames strictly under the limit.
        for (uint32_t i = 0u; i < kMaxFramesReadPerReadCycle - 1u; ++i) {
          read_context.SetCurrentFrameHeader(header);
          // Step 2: Verify read loop does not pause under the limit.
          const Poll<absl::Status> poll_under =
              read_context.MaybePauseReadLoop();
          if (poll_under.pending()) {
            was_pending_under_limit = true;
            read_context.ResumeReadLoopIfPaused();
          }
        }

        // Step 3: Set one more frame to hit the limit.
        read_context.SetCurrentFrameHeader(header);
        // Step 4: Verify read loop pauses at the limit.
        const Poll<absl::Status> poll_at = read_context.MaybePauseReadLoop();
        if (poll_at.pending()) {
          was_pending_at_limit = true;
          read_context.ResumeReadLoopIfPaused();
          EXPECT_TRUE(read_context.TestOnlyCheckCounters(0u, 0u, false));
        }
        return absl::OkStatus();
      },
      [&notification](absl::Status status) { notification.Notify(); });

  notification.WaitForNotification();
  EXPECT_FALSE(was_pending_under_limit);
  EXPECT_TRUE(was_pending_at_limit);
}

TEST(Http2CommonTransportTest, TestTarpitDuration) {
  // Verify that TarpitDuration generates random values within bounds across
  // many runs.
  const int min_duration_ms = 10;
  const int max_duration_ms = 30;
  for (int i = 0; i < 1000; ++i) {
    const Duration current_duration =
        TarpitDuration(min_duration_ms, max_duration_ms);
    EXPECT_GE(current_duration, Duration::Milliseconds(min_duration_ms));
    EXPECT_LE(current_duration, Duration::Milliseconds(max_duration_ms));
  }

  // Verify that TarpitDuration returns exactly min when bounds are equal.
  const int exact_duration_ms = 15;
  for (int i = 0; i < 50; ++i) {
    const Duration duration =
        TarpitDuration(exact_duration_ms, exact_duration_ms);
    EXPECT_EQ(duration, Duration::Milliseconds(exact_duration_ms));
  }
}

///////////////////////////////////////////////////////////////////////////////
// TarpitManager Unit Tests

class TarpitManagerTest : public TestsNeedingStreamObjects {
 protected:
  TarpitManagerTest()
      : event_engine_(
            grpc_event_engine::experimental::GetDefaultEventEngine()) {}

  void SetUp() override {
    if (is_client()) {
      GTEST_SKIP() << "Tarpitting is only supported on server-side streams.";
    }
    Init();
  }

  // Initializes the TarpitManager with the provided channel arguments and
  // instantiates the test Party. This should be called at the beginning of each
  // test that interacts with TarpitManager.
  void Init(const ChannelArgs& channel_args = ChannelArgs{}) {
    party_ = MakeParty(event_engine_);
    tarpit_manager_ = std::make_unique<TarpitManager>(channel_args);
  }

  TarpitManager& GetTarpitManager() {
    GRPC_CHECK(tarpit_manager_ != nullptr);
    return *tarpit_manager_;
  }

  const TarpitManager& GetTarpitManager() const {
    GRPC_CHECK(tarpit_manager_ != nullptr);
    return *tarpit_manager_;
  }

  const RefCountedPtr<Party>& GetParty() const {
    GRPC_CHECK(party_ != nullptr);
    return party_;
  }

  // This helper function does the following:
  // 1. Spawns a promise to receive the next message from the TarpitManager.
  // 2. Marks the stream as tarpitted.
  // 3. Verifies the stream's state transitions are as expected.
  // 4. Executes the provided callback to verify the TarpitEntry payload.
  // 5. Marks the stream as tarpit completed.
  // Note: This function mimics transport-level handling of a TarpitEntry.
  void ReceiveAndProcessTarpitEntry(
      const RefCountedPtr<Stream>& stream,
      const absl::FunctionRef<void(TarpitEntry&)> verify) {
    ExecCtx exec_ctx;
    Notification done;
    party_->Spawn("receive_and_process_tarpit_entry",
                  GetTarpitManager().NextMessage(),
                  [this, &stream, &verify, &done](auto result) {
                    EXPECT_TRUE(result.ok());
                    if (result.ok()) {
                      TarpitEntry entry = std::move(*result.value());
                      EXPECT_EQ(entry.GetStreamId(), stream->GetStreamId());

                      const absl::Status status = entry.GetCancellationStatus();
                      const StreamStateChange change =
                          GetTarpitManager().OnTarpit(*stream, status);
                      ExpectTarpitActive(stream);
                      EXPECT_TRUE(change.reads_became_closed);
                      EXPECT_TRUE(stream->IsClosedForReads());

                      verify(entry);

                      stream->SetTarpitCompleted();
                      ExpectTarpitCompleted(stream);
                    }
                    done.Notify();
                  });
    done.WaitForNotification();
  }

  // Creates an OutgoingReset entry with a placeholder non-OK status for tests
  // that only depend on the stream id and expiration time.
  static TarpitEntry CreateOutgoingResetEntry(const uint32_t stream_id,
                                              const Timestamp expire_time) {
    return TarpitEntry::CreateOutgoingReset(
        stream_id, /*http2_error_code=*/0,
        /*trailing_metadata_status=*/absl::CancelledError("test reset"),
        expire_time);
  }

  void AddToQueueOnParty(TarpitEntry entry) {
    ExecCtx exec_ctx;
    Notification done;
    party_->Spawn(
        "add_to_queue",
        [this, entry = std::move(entry)]() mutable {
          GetTarpitManager().AddToQueue(std::move(entry));
          return Empty{};
        },
        [&done](Empty) { done.Notify(); });
    done.WaitForNotification();
  }

  void ShutdownOnParty() {
    ExecCtx exec_ctx;
    Notification done;
    party_->Spawn(
        "shutdown",
        [this]() {
          GetTarpitManager().Shutdown();
          return Empty{};
        },
        [&done](Empty) { done.Notify(); });
    done.WaitForNotification();
  }

  void ExpectNeverTarpitted(const RefCountedPtr<Stream>& stream) const {
    EXPECT_EQ(stream->GetTarpitState(), TarpitState::kNone);
    EXPECT_TRUE(stream->WasNeverTarpitted());
    EXPECT_FALSE(stream->IsTarpitted());
    EXPECT_FALSE(stream->IsTarpitTimerActive());
    EXPECT_FALSE(stream->IsTarpitCompleted());
  }

  void ExpectTarpitActive(const RefCountedPtr<Stream>& stream) const {
    EXPECT_EQ(stream->GetTarpitState(), TarpitState::kActive);
    EXPECT_FALSE(stream->WasNeverTarpitted());
    EXPECT_TRUE(stream->IsTarpitted());
    EXPECT_TRUE(stream->IsTarpitTimerActive());
    EXPECT_FALSE(stream->IsTarpitCompleted());
  }

  void ExpectTarpitCompleted(const RefCountedPtr<Stream>& stream) const {
    EXPECT_EQ(stream->GetTarpitState(), TarpitState::kCompleted);
    EXPECT_FALSE(stream->WasNeverTarpitted());
    EXPECT_TRUE(stream->IsTarpitted());
    EXPECT_FALSE(stream->IsTarpitTimerActive());
    EXPECT_TRUE(stream->IsTarpitCompleted());
  }

  const std::shared_ptr<grpc_event_engine::experimental::EventEngine>
      event_engine_;
  RefCountedPtr<Party> party_;
  std::unique_ptr<TarpitManager> tarpit_manager_;

 private:
  static RefCountedPtr<Party> MakeParty(
      const std::shared_ptr<grpc_event_engine::experimental::EventEngine>&
          event_engine) {
    RefCountedPtr<Arena> arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine.get());
    return Party::Make(std::move(arena));
  }
};

// Verifies that tarpit is enabled by default and can be disabled via
// GRPC_ARG_HTTP_ALLOW_TARPIT channel argument.
TEST_P(TarpitManagerTest, TarpitManagerEnabledDisabledTest) {
  {
    const ChannelArgs default_args;
    const TarpitManager enabled_manager(default_args);
    EXPECT_TRUE(enabled_manager.allow_tarpit());
  }

  {
    const ChannelArgs disabled_args =
        ChannelArgs().Set(GRPC_ARG_HTTP_ALLOW_TARPIT, false);
    const TarpitManager disabled_manager(disabled_args);
    EXPECT_FALSE(disabled_manager.allow_tarpit());
  }
}

TEST_P(TarpitManagerTest, TarpitManagerRequestCloseStreamTest) {
  std::optional<TarpitEntry::OutgoingResetPayload> outgoing_reset;
  const RefCountedPtr<Stream> stream = CreateMinimalTestStream(1u);
  ExpectNeverTarpitted(stream);

  const StatusFlag status = GetTarpitManager().RequestCloseStream(
      stream->GetStreamId(),
      /*reset_stream_error_code=*/
      static_cast<uint32_t>(Http2ErrorCode::kCancel),
      absl::CancelledError("test status"));
  EXPECT_TRUE(status.ok());

  ReceiveAndProcessTarpitEntry(stream, [&](TarpitEntry& entry) {
    EXPECT_TRUE(entry.IsOutgoingReset());
    EXPECT_FALSE(entry.IsOutgoingTrailingMetadata());

    outgoing_reset = entry.TakeOutgoingResetPayload();
    ASSERT_TRUE(outgoing_reset.has_value());
    EXPECT_EQ(outgoing_reset->http2_error_code,
              static_cast<uint32_t>(Http2ErrorCode::kCancel));
    EXPECT_EQ(outgoing_reset->trailing_metadata_status,
              absl::CancelledError("test status"));
  });

  // Post-tarpit: OnInitiateReset cancels the call and initiates the stream
  // reset.
  const StreamStateChange reset_change = stream->OnInitiateReset(
      std::move(outgoing_reset->trailing_metadata_status));
  EXPECT_FALSE(reset_change.reads_became_closed);
  EXPECT_FALSE(reset_change.stream_became_closed);
  EXPECT_TRUE(stream->IsClosedForReads());
}

TEST_P(TarpitManagerTest, TarpitManagerStartTarpitTrailersTest) {
  std::optional<TarpitEntry::OutgoingTrailingMetadataPayload> outgoing_trailers;
  const RefCountedPtr<Stream> stream = CreateMinimalTestStream(3u);
  ExpectNeverTarpitted(stream);

  Arena::PoolPtr<ServerMetadata> trailers =
      Arena::MakePooledForOverwrite<ServerMetadata>();
  trailers->Set(GrpcTarPit());
  trailers->Set(GrpcStatusMetadata(), GRPC_STATUS_PERMISSION_DENIED);

  const StatusFlag status = GetTarpitManager().StartTarpitTrailers(
      stream->GetStreamId(), std::move(trailers));
  EXPECT_TRUE(status.ok());

  ReceiveAndProcessTarpitEntry(stream, [&](TarpitEntry& entry) {
    EXPECT_TRUE(entry.IsOutgoingTrailingMetadata());
    EXPECT_FALSE(entry.IsOutgoingReset());

    outgoing_trailers = entry.TakeOutgoingTrailingMetadataPayload();
    ASSERT_TRUE(outgoing_trailers.has_value());
    EXPECT_NE(outgoing_trailers->metadata, nullptr);
    EXPECT_EQ(outgoing_trailers->metadata->get(GrpcStatusMetadata()),
              GRPC_STATUS_PERMISSION_DENIED);
  });

  // Post-tarpit: EnqueueTrailingMetadata enqueues delayed server trailing
  // metadata on the server.
  const absl::StatusOr<
      StreamDataQueue<ServerMetadataHandle>::StreamWritabilityUpdate>
      enqueue_result = stream->EnqueueTrailingMetadata(
          std::move(outgoing_trailers->metadata));
  EXPECT_TRUE(enqueue_result.ok());
  EXPECT_TRUE(stream->IsClosedForReads());
}

TEST_P(TarpitManagerTest, TarpitEntryCancellationStatusTest) {
  const Timestamp now = Timestamp::Now();

  // OutgoingResetPayload: returns the trailing_metadata_status.
  const TarpitEntry outgoing_reset = TarpitEntry::CreateOutgoingReset(
      /*stream_id=*/1u, /*http2_error_code=*/0,
      absl::ResourceExhaustedError("Resource exhausted"), now);
  EXPECT_EQ(outgoing_reset.GetCancellationStatus(),
            absl::ResourceExhaustedError("Resource exhausted"));

  // OutgoingTrailingMetadataPayload: extracts GrpcStatusMetadata and message.
  Arena::PoolPtr<ServerMetadata> trailers =
      Arena::MakePooledForOverwrite<ServerMetadata>();
  trailers->Set(GrpcStatusMetadata(), GRPC_STATUS_PERMISSION_DENIED);
  trailers->Set(GrpcMessageMetadata(),
                Slice::FromStaticString("Access denied"));
  const TarpitEntry outgoing_trailers =
      TarpitEntry::CreateOutgoingTrailingMetadata(/*stream_id=*/5u,
                                                  std::move(trailers), now);
  EXPECT_EQ(outgoing_trailers.GetCancellationStatus(),
            absl::PermissionDeniedError("Access denied"));

  // OutgoingTrailingMetadataPayload with OK status falls back to
  // CancelledError so OnInitiateReset always receives a non-OK status.
  Arena::PoolPtr<ServerMetadata> ok_trailers =
      Arena::MakePooledForOverwrite<ServerMetadata>();
  ok_trailers->Set(GrpcStatusMetadata(), GRPC_STATUS_OK);
  const TarpitEntry outgoing_ok_trailers =
      TarpitEntry::CreateOutgoingTrailingMetadata(/*stream_id=*/7u,
                                                  std::move(ok_trailers), now);
  EXPECT_EQ(outgoing_ok_trailers.GetCancellationStatus(),
            absl::CancelledError("Stream closed with trailing metadata"));
}

// Verifies ordering and strict expiration (expire_time <= now) behavior of
// TarpitManager queue. Entries configured with future durations remain in the
// queue, and entries whose expiration time has arrived are drained in the order
// of expiration time.
TEST_P(TarpitManagerTest, TarpitManagerOrderingAndDrainTest) {
  const Timestamp future_time = Timestamp::Now() + Duration::Hours(1);
  TarpitEntry entry_future1 =
      CreateOutgoingResetEntry(/*stream_id=*/1u, future_time);
  TarpitEntry entry_future2 =
      CreateOutgoingResetEntry(/*stream_id=*/3u, future_time);

  GetTarpitManager().AddToQueue(std::move(entry_future1));
  GetTarpitManager().AddToQueue(std::move(entry_future2));

  // Entries have not reached expiration time (expire_time > now).
  const std::vector<TarpitEntry> future_expired =
      GetTarpitManager().OnTimerExpired();
  EXPECT_TRUE(future_expired.empty());

  // Entries with past expiration times.
  const Timestamp now = Timestamp::Now();
  const Timestamp t1 = now - Duration::Seconds(30);
  const Timestamp t2 = now - Duration::Seconds(20);
  const Timestamp t3 = now - Duration::Seconds(10);

  // Add entries out of chronological order (t2, t3, t1).
  GetTarpitManager().AddToQueue(
      CreateOutgoingResetEntry(/*stream_id=*/20u, t2));
  GetTarpitManager().AddToQueue(
      CreateOutgoingResetEntry(/*stream_id=*/30u, t3));
  GetTarpitManager().AddToQueue(
      CreateOutgoingResetEntry(/*stream_id=*/10u, t1));

  // Verify expiration order: t1, t2, t3.
  const std::vector<TarpitEntry> ordered_batch =
      GetTarpitManager().OnTimerExpired();
  ASSERT_EQ(ordered_batch.size(), 3u);
  EXPECT_EQ(ordered_batch[0].GetExpireTime(), t1);
  EXPECT_EQ(ordered_batch[0].GetStreamId(), 10u);
  EXPECT_EQ(ordered_batch[1].GetExpireTime(), t2);
  EXPECT_EQ(ordered_batch[1].GetStreamId(), 20u);
  EXPECT_EQ(ordered_batch[2].GetExpireTime(), t3);
  EXPECT_EQ(ordered_batch[2].GetStreamId(), 30u);

  // Enqueuing and draining multiple expired entries.
  for (uint32_t i = 1u; i <= 150u; ++i) {
    GetTarpitManager().AddToQueue(
        CreateOutgoingResetEntry(i, Timestamp::Now()));
  }

  // All expired entries are drained in a single batch.
  const std::vector<TarpitEntry> batch1 = GetTarpitManager().OnTimerExpired();
  EXPECT_EQ(batch1.size(), 150u);

  // No more expired entries remain.
  const std::vector<TarpitEntry> batch2 = GetTarpitManager().OnTimerExpired();
  EXPECT_TRUE(batch2.empty());
}

// Verifies that Shutdown() sets the shutdown flag and closes the receiver.
// Enqueuing new tarpit entries across both producer methods after
// Shutdown() fails and returns a non-OK status.
TEST_P(TarpitManagerTest, TarpitManagerShutdownTest) {
  const RefCountedPtr<Stream> stream = CreateMinimalTestStream(1u);

  GetTarpitManager().Shutdown();

  EXPECT_FALSE(
      GetTarpitManager()
          .RequestCloseStream(stream->GetStreamId(), 0u, absl::CancelledError())
          .ok());

  Arena::PoolPtr<ServerMetadata> trailers =
      Arena::MakePooledForOverwrite<ServerMetadata>();
  trailers->Set(GrpcStatusMetadata(), GRPC_STATUS_PERMISSION_DENIED);
  EXPECT_FALSE(
      GetTarpitManager()
          .StartTarpitTrailers(stream->GetStreamId(), std::move(trailers))
          .ok());
}

// Verifies that WaitForTimerExpire() suspends when queue is empty, resumes when
// an entry is added to the queue via AddToQueue, resolves after the timer sleep
// duration, and cancels with CancelledError when the manager is shut down.
TEST_P(TarpitManagerTest, TarpitManagerWaitForTimerExpireTest) {
  const ChannelArgs short_delay_args =
      ChannelArgs()
          .Set(GRPC_ARG_HTTP_TARPIT_MIN_DURATION_MS, 10)
          .Set(GRPC_ARG_HTTP_TARPIT_MAX_DURATION_MS, 10);
  Init(short_delay_args);

  ExecCtx exec_ctx;

  Notification timer_done;
  GetParty()->Spawn("wait_timer_expire",
                    GetTarpitManager().WaitForTimerExpire(),
                    [&timer_done](const absl::Status status) {
                      EXPECT_TRUE(status.ok());
                      timer_done.Notify();
                    });

  // Enqueue an entry to wake up WaitForTimerExpire.
  const RefCountedPtr<Stream> stream = CreateMinimalTestStream(1u);
  AddToQueueOnParty(
      CreateOutgoingResetEntry(stream->GetStreamId(), Timestamp::Now()));

  timer_done.WaitForNotification();

  // Verify WaitForTimerExpire returns CancelledError after Shutdown.
  ShutdownOnParty();
  Notification shutdown_done;
  GetParty()->Spawn("wait_shutdown", GetTarpitManager().WaitForTimerExpire(),
                    [&shutdown_done](const absl::Status status) {
                      EXPECT_EQ(status,
                                absl::CancelledError("TarpitManager shutdown"));
                      shutdown_done.Notify();
                    });
  shutdown_done.WaitForNotification();
}

// Verifies TarpitState forward transitions (kNone -> kActive ->
// kCompleted) and state query accessors.
TEST_P(TarpitManagerTest, StreamTarpitStateTransitionsTest) {
  const RefCountedPtr<Stream> stream = CreateMinimalTestStream(1u);
  ExpectNeverTarpitted(stream);

  stream->SetTarpitActive();
  ExpectTarpitActive(stream);

  stream->SetTarpitCompleted();
  ExpectTarpitCompleted(stream);
}

// Verifies that TarpitManager::ChannelzProperties exports snapshot metrics.
TEST_P(TarpitManagerTest, TarpitManagerChannelzPropertiesTest) {
  const auto GetProp = [](const channelz::PropertyList& props,
                          const absl::string_view key)
      -> std::optional<channelz::PropertyValue> {
    for (const auto& [k, v] : props.property_list()) {
      if (k == key) return v;
    }
    return std::nullopt;
  };

  // Verify ChannelZ properties for an enabled manager with an empty queue.
  const ChannelArgs default_args;
  TarpitManager enabled_manager(default_args);

  const channelz::PropertyList initial_props =
      enabled_manager.ChannelzProperties();
  EXPECT_EQ(std::get<bool>(*GetProp(initial_props, "allow_tarpit")), true);
  EXPECT_EQ(std::get<Duration>(*GetProp(initial_props, "min_tarpit_duration")),
            Duration::Milliseconds(100));
  EXPECT_EQ(std::get<Duration>(*GetProp(initial_props, "max_tarpit_duration")),
            Duration::Seconds(1));
  EXPECT_EQ(std::get<bool>(*GetProp(initial_props, "is_shutdown")), false);
  EXPECT_EQ(std::get<uint64_t>(
                *GetProp(initial_props, "current_tarpitted_streams_count")),
            0u);
  EXPECT_EQ(std::get<bool>(*GetProp(initial_props, "is_queue_empty")), true);
  EXPECT_EQ(GetProp(initial_props, "earliest_expiration_time"), std::nullopt);

  // Also verify ChannelZ properties when tarpitting is disabled via channel
  // args.
  const ChannelArgs disabled_args =
      ChannelArgs().Set(GRPC_ARG_HTTP_ALLOW_TARPIT, false);
  const TarpitManager disabled_manager(disabled_args);
  const channelz::PropertyList disabled_props =
      disabled_manager.ChannelzProperties();
  EXPECT_EQ(std::get<bool>(*GetProp(disabled_props, "allow_tarpit")), false);
  EXPECT_EQ(GetProp(disabled_props, "min_tarpit_duration"), std::nullopt);
  EXPECT_EQ(GetProp(disabled_props, "max_tarpit_duration"), std::nullopt);
  EXPECT_EQ(std::get<uint64_t>(
                *GetProp(disabled_props, "current_tarpitted_streams_count")),
            0u);
  EXPECT_EQ(std::get<bool>(*GetProp(disabled_props, "is_queue_empty")), true);
  EXPECT_EQ(std::get<bool>(*GetProp(disabled_props, "is_shutdown")), false);
  EXPECT_EQ(GetProp(disabled_props, "earliest_expiration_time"), std::nullopt);

  // Step 2: Add entries to the queue and verify updated
  // current_tarpitted_streams_count, is_queue_empty: false, and
  // earliest_expiration_time.
  const Timestamp expire_time1 = Timestamp::Now() + Duration::Seconds(20);
  const Timestamp expire_time2 = Timestamp::Now() + Duration::Seconds(50);
  enabled_manager.AddToQueue(
      CreateOutgoingResetEntry(/*stream_id=*/1u, expire_time1));
  enabled_manager.AddToQueue(
      CreateOutgoingResetEntry(/*stream_id=*/3u, expire_time2));

  const channelz::PropertyList queued_props =
      enabled_manager.ChannelzProperties();
  EXPECT_EQ(std::get<bool>(*GetProp(queued_props, "allow_tarpit")), true);
  EXPECT_EQ(std::get<bool>(*GetProp(queued_props, "is_shutdown")), false);
  EXPECT_EQ(std::get<uint64_t>(
                *GetProp(queued_props, "current_tarpitted_streams_count")),
            2u);
  EXPECT_EQ(std::get<bool>(*GetProp(queued_props, "is_queue_empty")), false);
  ASSERT_NE(GetProp(queued_props, "earliest_expiration_time"), std::nullopt);
  EXPECT_EQ(
      std::get<Timestamp>(*GetProp(queued_props, "earliest_expiration_time")),
      expire_time1);

  // Step 3: Verify post-shutdown properties
  enabled_manager.Shutdown();
  const channelz::PropertyList shutdown_props =
      enabled_manager.ChannelzProperties();
  EXPECT_EQ(std::get<bool>(*GetProp(shutdown_props, "allow_tarpit")), true);
  EXPECT_EQ(std::get<bool>(*GetProp(shutdown_props, "is_shutdown")), true);
  EXPECT_EQ(std::get<uint64_t>(
                *GetProp(shutdown_props, "current_tarpitted_streams_count")),
            0u);
  EXPECT_EQ(std::get<bool>(*GetProp(shutdown_props, "is_queue_empty")), true);
  EXPECT_EQ(GetProp(shutdown_props, "earliest_expiration_time"), std::nullopt);
}

INSTANTIATE_TEST_SUITE_P(TarpitManagerTest, TarpitManagerTest,
                         ::testing::Bool());

// Tests HttpAnnotation stats and key-value output for each annotation type.
TEST(HttpAnnotationTest, PopulatesStatsAndExportsKeyValues) {
  const gpr_timespec ts = {1700000000, 123456789, GPR_CLOCK_REALTIME};
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"test_peer", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  chttp2::StreamFlowControl stream_flow_control(&transport_flow_control);
  const chttp2::TransportFlowControl::Stats expected_transport_stats =
      transport_flow_control.stats();
  const chttp2::StreamFlowControl::Stats expected_stream_stats =
      stream_flow_control.stats();

  const auto verify_annotation =
      [&ts](const HttpAnnotation& annotation,
            const HttpAnnotation::Type expected_type,
            const std::optional<chttp2::TransportFlowControl::Stats>&
                expected_transport,
            const std::optional<chttp2::StreamFlowControl::Stats>&
                expected_stream,
            const std::optional<HttpAnnotation::WriteStats>& expected_write) {
        EXPECT_EQ(
            annotation.type(),
            CallTracerAnnotationInterface::AnnotationType::kHttpTransport);
        EXPECT_EQ(annotation.http_type(), expected_type);
        EXPECT_EQ(annotation.time().tv_sec, ts.tv_sec);
        EXPECT_EQ(annotation.time().tv_nsec, ts.tv_nsec);

        EXPECT_EQ(annotation.transport_stats().has_value(),
                  expected_transport.has_value());
        if (expected_transport.has_value() &&
            annotation.transport_stats().has_value()) {
          EXPECT_EQ(annotation.transport_stats()->remote_window,
                    expected_transport->remote_window);
          EXPECT_EQ(annotation.transport_stats()->announced_window,
                    expected_transport->announced_window);
          EXPECT_EQ(annotation.transport_stats()->target_window,
                    expected_transport->target_window);
        }

        EXPECT_EQ(annotation.stream_stats().has_value(),
                  expected_stream.has_value());
        if (expected_stream.has_value() &&
            annotation.stream_stats().has_value()) {
          EXPECT_EQ(annotation.stream_stats()->remote_window_delta,
                    expected_stream->remote_window_delta);
          EXPECT_EQ(annotation.stream_stats()->min_progress_size,
                    expected_stream->min_progress_size);
        }

        EXPECT_EQ(annotation.write_stats().has_value(),
                  expected_write.has_value());
        if (expected_write.has_value() &&
            annotation.write_stats().has_value()) {
          EXPECT_EQ(annotation.write_stats()->target_write_size,
                    expected_write->target_write_size);
        }

        std::vector<std::pair<std::string, int64_t>> kvs;
        annotation.ForEachKeyValue(
            [&kvs](absl::string_view key,
                   CallTracerAnnotationInterface::Annotation::ValueType val) {
              kvs.emplace_back(std::string(key), std::get<int64_t>(val));
            });
        const size_t expected_kv_count = expected_write.has_value() ? 4u : 3u;
        ASSERT_EQ(kvs.size(), expected_kv_count);
        EXPECT_EQ(kvs[0u], std::make_pair(std::string("type"),
                                          static_cast<int64_t>(expected_type)));
        EXPECT_EQ(kvs[1u],
                  std::make_pair(std::string("time_sec"), int64_t{ts.tv_sec}));
        EXPECT_EQ(kvs[2u], std::make_pair(std::string("time_nsec"),
                                          int64_t{ts.tv_nsec}));
        if (expected_write.has_value()) {
          EXPECT_EQ(kvs[3u],
                    std::make_pair(std::string("target_write_size"),
                                   static_cast<int64_t>(
                                       expected_write->target_write_size)));
        }
      };

  // Step 1: Verify kStart without WriteStats omits target_write_size.
  const HttpAnnotation start_annotation =
      HttpAnnotation(HttpAnnotation::Type::kStart, ts)
          .Add(expected_transport_stats)
          .Add(expected_stream_stats);
  verify_annotation(start_annotation, HttpAnnotation::Type::kStart,
                    expected_transport_stats, expected_stream_stats,
                    std::nullopt);

  // Step 2: Verify kHeadWritten includes WriteStats and target_write_size.
  chttp2::TransportFlowControl::Stats head_written_transport_stats =
      expected_transport_stats;
  head_written_transport_stats.remote_window -= 1024;
  head_written_transport_stats.announced_window -= 2048;
  head_written_transport_stats.target_window += 4096;
  const HttpAnnotation::WriteStats write_stats{32768u};
  const HttpAnnotation head_written_annotation =
      HttpAnnotation(HttpAnnotation::Type::kHeadWritten, ts)
          .Add(head_written_transport_stats)
          .Add(expected_stream_stats)
          .Add(write_stats);
  verify_annotation(head_written_annotation, HttpAnnotation::Type::kHeadWritten,
                    head_written_transport_stats, expected_stream_stats,
                    write_stats);

  // Step 3: Verify kEnd without optional stats.
  const HttpAnnotation end_annotation(HttpAnnotation::Type::kEnd, ts);
  verify_annotation(end_annotation, HttpAnnotation::Type::kEnd, std::nullopt,
                    std::nullopt, std::nullopt);

  // Step 4: Verify kUnknown without optional stats.
  const HttpAnnotation unknown_annotation(HttpAnnotation::Type::kUnknown, ts);
  verify_annotation(unknown_annotation, HttpAnnotation::Type::kUnknown,
                    std::nullopt, std::nullopt, std::nullopt);
}

// Verifies that when RPCs share a write, each of them gets the TCP events of
// that write, with the number of bytes sent for that RPC.
TEST_P(TestsNeedingStreamObjects, RpcsInOneWriteGetTheirOwnTcpEvents) {
  using Endpoint = grpc_event_engine::experimental::EventEngine::Endpoint;
  Chttp2WriteSizePolicy write_size_policy;
  bool is_first_write = false;
  WriteCycle write_cycle(&write_size_policy, is_first_write, is_client(),
                         /*rst_streams=*/{});
  std::vector<TracedStream> traced_streams;
  const auto create_stream = [this](const uint32_t stream_id,
                                    TestClientCallAttemptTracer& call_tracer) {
    RefCountedPtr<Stream> stream = CreateMinimalTestStream(stream_id);
    Arena* const arena = is_client() ? stream->GetCallHandler().arena()
                                     : stream->GetCallInitiator().arena();
    arena->SetContext<CallTracer>(WrapCallAttemptTracer(&call_tracer, arena));
    return stream;
  };
  constexpr size_t kWindowUpdateFrameWireSize = kFrameHeaderSize + 4u;
  const auto add_window_update_frame =
      [&write_cycle, &traced_streams](const RefCountedPtr<Stream>& stream) {
        const size_t start_frame_index = write_cycle.GetRegularFrameCount();
        write_cycle.GetFrameSender().AddRegularFrame(
            Http2WindowUpdateFrame{stream->GetStreamId(), /*increment=*/1u});
        RecordStreamWrite(stream, write_cycle, start_frame_index,
                          traced_streams);
      };
  TestClientCallAttemptTracer call_tracer1(/*is_sampled=*/true);
  TestClientCallAttemptTracer call_tracer3(/*is_sampled=*/true);
  const RefCountedPtr<Stream> stream1 =
      create_stream(/*stream_id=*/1u, call_tracer1);
  const RefCountedPtr<Stream> stream3 =
      create_stream(/*stream_id=*/3u, call_tracer3);

  // Step 1: RPC 1 adds a frame. On the server, it is not traced until its
  // response starts.
  add_window_update_frame(stream1);
  EXPECT_EQ(call_tracer1.GetTcpCallTracers().size(), is_client() ? 1u : 0u);

  // Step 2: Both responses start; interleave RPC 3 before RPC 1's second frame.
  stream1->MarkHttpStartRecorded();
  stream3->MarkHttpStartRecorded();
  add_window_update_frame(stream3);
  add_window_update_frame(stream1);
  ASSERT_EQ(call_tracer1.GetTcpCallTracers().size(), 1u);
  ASSERT_EQ(call_tracer3.GetTcpCallTracers().size(), 1u);

  // Step 3: The endpoint reports that the write was acked. RPC 1 sent 26 bytes
  // and RPC 3 sent 13 bytes.
  const std::shared_ptr<util::testing::MockTelemetryInfo> telemetry_info =
      std::make_shared<util::testing::MockTelemetryInfo>();
  EXPECT_CALL(*telemetry_info, GetMetricName(/*key=*/1u))
      .WillOnce(::testing::Return("srtt"));
  const util::testing::MockPromiseEndpoint mock_endpoint(
      /*port=*/1000, /*local_port=*/6148, telemetry_info);
  Endpoint::WriteArgs args = TransportWriteContext::GetWriteArgs(
      Http2Settings(), mock_endpoint.endpoint,
      TakeTcpCallTracers(traced_streams));
  std::optional<Endpoint::WriteEventSink> sink = args.TakeMetricsSink();
  ASSERT_TRUE(sink.has_value());
  const absl::Time ack_time = absl::FromUnixSeconds(1234);
  const ::testing::Matcher<const std::vector<TcpCallTracer::TcpEventMetric>&>
      has_srtt = ::testing::ElementsAre(::testing::AllOf(
          ::testing::Field(&TcpCallTracer::TcpEventMetric::key, "srtt"),
          ::testing::Field(&TcpCallTracer::TcpEventMetric::value, 100)));
  EXPECT_CALL(
      *call_tracer1.GetTcpCallTracers()[0u],
      RecordEvent(Endpoint::WriteEvent::kAcked, ack_time,
                  /*byte_offset=*/2u * kWindowUpdateFrameWireSize, has_srtt));
  EXPECT_CALL(
      *call_tracer3.GetTcpCallTracers()[0u],
      RecordEvent(Endpoint::WriteEvent::kAcked, ack_time,
                  /*byte_offset=*/kWindowUpdateFrameWireSize, has_srtt));
  sink->TakeEventCallback()(Endpoint::WriteEvent::kAcked, ack_time,
                            {Endpoint::WriteMetric{/*key=*/1u, /*value=*/100}});
}

}  // namespace testing
}  // namespace http2
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  // Must call to create default EventEngine.
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

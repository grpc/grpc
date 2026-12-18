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

#include "src/core/ext/transport/chttp2/transport/flow_control.h"

#include <grpc/impl/channel_arg_names.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/time.h>

#include <climits>
#include <cstdint>
#include <memory>
#include <tuple>
#include <utility>

#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/transport/bdp_estimator.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "src/core/util/useful.h"
#include "gtest/gtest.h"

extern gpr_timespec (*gpr_now_impl)(gpr_clock_type clock_type);

namespace grpc_core {
namespace chttp2 {

namespace {

constexpr uint64_t kMaxAdvanceTimeMillis = 24ull * 365 * 3600 * 1000;

gpr_timespec g_now;
gpr_timespec now_impl(gpr_clock_type clock_type) {
  GRPC_CHECK(clock_type != GPR_TIMESPAN);
  gpr_timespec ts = g_now;
  ts.clock_type = clock_type;
  return ts;
}

void InitGlobals() {
  g_now = {1, 0, GPR_CLOCK_MONOTONIC};
  TestOnlySetProcessEpoch(g_now);
  gpr_now_impl = now_impl;
}

void AdvanceClockMillis(uint64_t millis) {
  ExecCtx exec_ctx;
  g_now = gpr_time_add(g_now, gpr_time_from_millis(Clamp(millis, uint64_t{1},
                                                         kMaxAdvanceTimeMillis),
                                                   GPR_TIMESPAN));
  exec_ctx.InvalidateNow();
}

class TransportTargetWindowEstimatesMocker
    : public chttp2::TestOnlyTransportTargetWindowEstimatesMocker {
 public:
  explicit TransportTargetWindowEstimatesMocker() {}

  double ComputeNextTargetInitialWindowSizeFromPeriodicUpdate(
      double current_target) override {
    const double kSmallWindow = 16384;
    const double kBigWindow = 1024 * 1024;
    // Bounce back and forth between small and big initial windows.
    if (current_target > kSmallWindow) {
      return kSmallWindow;
    } else {
      return kBigWindow;
    }
  }
};

}  // namespace

class FlowControlTest : public ::testing::Test {
 protected:
  void VerifyStallState(const TransportFlowControl& tfc,
                        const StreamFlowControl& sfc,
                        const Http2Settings& peer_settings,
                        const bool is_client,
                        const int64_t expected_stream_remote_window,
                        const int64_t expected_transport_remote_window,
                        const StallType expected_stall_type) const {
    EXPECT_EQ(sfc.remote_window_delta() + peer_settings.initial_window_size(),
              expected_stream_remote_window);
    EXPECT_EQ(tfc.remote_window(), expected_transport_remote_window);
    EXPECT_EQ(sfc.ReportIfStalled(is_client, /*stream_id=*/1u, peer_settings),
              expected_stall_type);
  }

  MemoryOwner memory_owner_ = MemoryOwner(
      ResourceQuota::Default()->memory_quota()->CreateMemoryOwner());
};

TEST_F(FlowControlTest, NoOp) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  StreamFlowControl sfc(&tfc);
  // Check initial values are per http2 spec
  EXPECT_EQ(tfc.test_only_acked_init_window(), 65535);
  EXPECT_EQ(tfc.remote_window(), 65535);
  EXPECT_EQ(tfc.test_only_target_frame_size(), 16384);
  EXPECT_EQ(tfc.test_only_target_preferred_rx_crypto_frame_size(), INT_MAX);
  EXPECT_EQ(sfc.remote_window_delta(), 0);
  EXPECT_EQ(sfc.test_only_min_progress_size(), 0);
  EXPECT_EQ(sfc.test_only_announced_window_delta(), 0);
}

TEST_F(FlowControlTest, SendData) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  StreamFlowControl sfc(&tfc);
  int64_t prev_preferred_rx_frame_size =
      tfc.test_only_target_preferred_rx_crypto_frame_size();
  {
    StreamFlowControl::OutgoingUpdateContext sfc_upd(&sfc);
    sfc_upd.SentData(1024);
  }
  EXPECT_EQ(sfc.remote_window_delta(), -1024);
  EXPECT_EQ(tfc.remote_window(), 65535 - 1024);
  EXPECT_EQ(tfc.test_only_target_preferred_rx_crypto_frame_size(),
            prev_preferred_rx_frame_size);
}

TEST_F(FlowControlTest, InitialTransportUpdate) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  EXPECT_EQ(TransportFlowControl::IncomingUpdateContext(&tfc).MakeAction(),
            FlowControlAction());
}

TEST_F(FlowControlTest, InitialStreamUpdate) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  StreamFlowControl sfc(&tfc);
  EXPECT_EQ(StreamFlowControl::IncomingUpdateContext(&sfc).MakeAction(),
            FlowControlAction());
}

TEST_F(FlowControlTest, PeriodicUpdate) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  constexpr int kNumPeriodicUpdates = 100;
  Timestamp next_ping = Timestamp::Now() + Duration::Milliseconds(1000);
  uint32_t prev_max_frame_size = tfc.test_only_target_frame_size();
  for (int i = 0; i < kNumPeriodicUpdates; i++) {
    BdpEstimator* bdp = tfc.bdp_estimator();
    bdp->AddIncomingBytes(1024 + (i * 100));
    // Advance clock till the timestamp of the next ping.
    AdvanceClockMillis((next_ping - Timestamp::Now()).millis());
    bdp->SchedulePing();
    bdp->StartPing();
    AdvanceClockMillis(10);
    next_ping = bdp->CompletePing();
    FlowControlAction action = tfc.PeriodicUpdate();
    if (IsTcpFrameSizeTuningEnabled()) {
      if (action.send_max_frame_size_update() !=
          FlowControlAction::Urgency::NO_ACTION_NEEDED) {
        prev_max_frame_size = action.max_frame_size();
      }
      EXPECT_EQ(action.preferred_rx_crypto_frame_size(),
                Clamp(2 * prev_max_frame_size, 16384u, 0x7fffffffu));
      EXPECT_TRUE(action.preferred_rx_crypto_frame_size_update() !=
                  FlowControlAction::Urgency::NO_ACTION_NEEDED);
    } else {
      EXPECT_EQ(action.preferred_rx_crypto_frame_size(), 0);
      EXPECT_TRUE(action.preferred_rx_crypto_frame_size_update() ==
                  FlowControlAction::Urgency::NO_ACTION_NEEDED);
    }
  }
}

TEST_F(FlowControlTest, RecvData) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  StreamFlowControl sfc(&tfc);
  StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
  int64_t prev_preferred_rx_frame_size =
      tfc.test_only_target_preferred_rx_crypto_frame_size();
  EXPECT_EQ(absl::OkStatus(), sfc_upd.RecvData(1024));
  std::ignore = sfc_upd.MakeAction();
  EXPECT_EQ(tfc.test_only_announced_window(), 65535 - 1024);
  EXPECT_EQ(sfc.test_only_announced_window_delta(), -1024);
  EXPECT_EQ(tfc.test_only_target_preferred_rx_crypto_frame_size(),
            prev_preferred_rx_frame_size);
}

TEST_F(FlowControlTest, TrackMinProgressSize) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  StreamFlowControl sfc(&tfc);
  {
    StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
    sfc_upd.SetMinProgressSize(5);
    std::ignore = sfc_upd.MakeAction();
  }
  EXPECT_EQ(sfc.test_only_min_progress_size(), 5);
  {
    StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
    sfc_upd.SetMinProgressSize(10);
    std::ignore = sfc_upd.MakeAction();
  }
  EXPECT_EQ(sfc.test_only_min_progress_size(), 10);
  {
    StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
    EXPECT_EQ(absl::OkStatus(), sfc_upd.RecvData(5));
    std::ignore = sfc_upd.MakeAction();
  }
  EXPECT_EQ(sfc.test_only_min_progress_size(), 5);
  {
    StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
    EXPECT_EQ(absl::OkStatus(), sfc_upd.RecvData(5));
    std::ignore = sfc_upd.MakeAction();
  }
  EXPECT_EQ(sfc.test_only_min_progress_size(), 0);
  {
    StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
    EXPECT_EQ(absl::OkStatus(), sfc_upd.RecvData(5));
    std::ignore = sfc_upd.MakeAction();
  }
  EXPECT_EQ(sfc.test_only_min_progress_size(), 0);
}

TEST_F(FlowControlTest, NoUpdateWithoutReader) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  StreamFlowControl sfc(&tfc);
  for (int i = 0; i < 65535; i++) {
    StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
    EXPECT_EQ(sfc_upd.RecvData(1), absl::OkStatus());
    EXPECT_EQ(sfc_upd.MakeAction().send_stream_update(),
              FlowControlAction::Urgency::NO_ACTION_NEEDED);
  }
  // Empty window needing 1 byte to progress should trigger an immediate read.
  {
    StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
    sfc_upd.SetMinProgressSize(1);
    EXPECT_EQ(sfc.test_only_min_progress_size(), 1);
    EXPECT_EQ(sfc_upd.MakeAction().send_stream_update(),
              FlowControlAction::Urgency::UPDATE_IMMEDIATELY);
  }
  EXPECT_GT(tfc.MaybeSendUpdate(false), 0);
  EXPECT_GT(sfc.MaybeSendUpdate(), 0);
}

TEST_F(FlowControlTest, GradualReadsUpdate) {
  ExecCtx exec_ctx;
  TransportFlowControl tfc("test", true, &memory_owner_);
  StreamFlowControl sfc(&tfc);
  int immediate_updates = 0;
  int queued_updates = 0;
  for (int i = 0; i < 65535; i++) {
    StreamFlowControl::IncomingUpdateContext sfc_upd(&sfc);
    EXPECT_EQ(sfc_upd.RecvData(1), absl::OkStatus());
    sfc_upd.SetPendingSize(0);
    switch (sfc_upd.MakeAction().send_stream_update()) {
      case FlowControlAction::Urgency::UPDATE_IMMEDIATELY:
        immediate_updates++;
        break;
      case FlowControlAction::Urgency::QUEUE_UPDATE:
        queued_updates++;
        break;
      case FlowControlAction::Urgency::NO_ACTION_NEEDED:
        break;
    }
  }
  EXPECT_GE(immediate_updates, 0);
  EXPECT_GT(queued_updates, 0);
  EXPECT_EQ(immediate_updates + queued_updates, 65535);
}

// Tests that OnStreamClosed() decreases the transport's aggregate stream window
// total by the exact delta of the closed stream and resets the stream's delta
// to 0.
TEST_F(FlowControlTest, OnStreamClosedDecreasesAnnouncedDeltaFromTransport) {
  TransportFlowControl tfc(/*peer_name=*/"test",
                           /*enable_bdp_probe=*/true, &memory_owner_);
  StreamFlowControl sfc1(&tfc);
  StreamFlowControl sfc2(&tfc);

  // Increase window delta on stream 1 (1024 bytes).
  {
    StreamFlowControl::IncomingUpdateContext sfc1_update(&sfc1);
    sfc1_update.SetMinProgressSize(1024u);
    GRPC_UNUSED const FlowControlAction action = sfc1_update.MakeAction();
  }
  const uint32_t announced1 = sfc1.MaybeSendUpdate();
  EXPECT_EQ(announced1, 1024u);

  // Increase window delta on stream 2 (2048 bytes).
  {
    StreamFlowControl::IncomingUpdateContext sfc2_update(&sfc2);
    sfc2_update.SetMinProgressSize(2048u);
    GRPC_UNUSED const FlowControlAction action = sfc2_update.MakeAction();
  }
  const uint32_t announced2 = sfc2.MaybeSendUpdate();
  EXPECT_EQ(announced2, 2048u);

  // Verify aggregate transport total equals sum of both stream deltas.
  const int64_t total_expected =
      static_cast<int64_t>(announced1) + static_cast<int64_t>(announced2);
  EXPECT_EQ(tfc.test_only_announced_stream_total_over_incoming_window(),
            total_expected);

  // Close stream 1 only.
  sfc1.OnStreamClosed();

  // Verify transport total MUST decrease by stream 1's delta,
  // leaving stream 2's delta intact.
  EXPECT_EQ(sfc1.test_only_announced_window_delta(), 0);
  EXPECT_EQ(sfc2.test_only_announced_window_delta(),
            static_cast<int64_t>(announced2));
  EXPECT_EQ(tfc.test_only_announced_stream_total_over_incoming_window(),
            static_cast<int64_t>(announced2));

  // Close stream 2.
  sfc2.OnStreamClosed();

  // Transport total MUST now be 0.
  EXPECT_EQ(sfc2.test_only_announced_window_delta(), 0);
  EXPECT_EQ(tfc.test_only_announced_stream_total_over_incoming_window(), 0);

  // Verify idempotency check - calling OnStreamClosed() again is a safe no-op.
  sfc2.OnStreamClosed();
  EXPECT_EQ(tfc.test_only_announced_stream_total_over_incoming_window(), 0);
  EXPECT_EQ(sfc2.test_only_announced_window_delta(), 0);
}

// Tests that StreamFlowControl::ReportIfStalled accurately reports stream and
// transport flow control stalls across all window states.
// Assertions:
// - When both transport and stream remote windows are > 0, returns
//   StallType::kNone.
// - When transport remote window is > 0 and stream remote window is <= 0
//   (both == 0 and < 0), returns StallType::kStreamStalled.
// - When both transport remote window and stream remote window are <= 0,
//   transport stall takes precedence and returns StallType::kTransportStalled.
// - When transport remote window is <= 0 and stream remote window is > 0,
//   returns StallType::kTransportStalled.
TEST_F(FlowControlTest, ReportIfStalledReturnsExpectedStallType) {
  TransportFlowControl tfc(/*peer_name=*/"test",
                           /*enable_bdp_probe=*/true, &memory_owner_);
  StreamFlowControl sfc(&tfc);
  Http2Settings peer_settings;

  // Step 1: Both transport_remote_window (65535) and stream_remote_window
  // (0 + 65535 = 65535) are > 0. No stall should be reported.
  VerifyStallState(tfc, sfc, peer_settings, /*is_client=*/true,
                   /*expected_stream_remote_window=*/65535,
                   /*expected_transport_remote_window=*/65535,
                   StallType::kNone);

  // Step 2: Set peer initial_window_size to 0 so stream_remote_window is 0
  // (0 + 0 = 0), while transport_remote_window remains 65535 (> 0).
  // Should report kStreamStalled.
  peer_settings.SetInitialWindowSize(0u);
  VerifyStallState(tfc, sfc, peer_settings, /*is_client=*/true,
                   /*expected_stream_remote_window=*/0,
                   /*expected_transport_remote_window=*/65535,
                   StallType::kStreamStalled);

  // Step 3: Send 1000 bytes (remote_window_delta = -1000,
  // transport_remote_window = 64535) while initial_window_size remains 0,
  // making stream_remote_window negative (-1000 + 0 = -1000 < 0) while
  // transport_remote_window is 64535 (> 0).
  // Should report kStreamStalled.
  {
    StreamFlowControl::OutgoingUpdateContext sfc_upd(&sfc);
    sfc_upd.SentData(1000u);
  }
  VerifyStallState(tfc, sfc, peer_settings, /*is_client=*/false,
                   /*expected_stream_remote_window=*/-1000,
                   /*expected_transport_remote_window=*/64535,
                   StallType::kStreamStalled);

  // Step 4: Send the remaining 64535 bytes and restore peer initial_window_size
  // to 65535, so BOTH transport_remote_window (0) and stream_remote_window
  // (-65535 + 65535 = 0) are <= 0 simultaneously.
  // Transport stall takes precedence: should report kTransportStalled.
  {
    StreamFlowControl::OutgoingUpdateContext sfc_upd(&sfc);
    sfc_upd.SentData(64535u);
  }
  peer_settings.SetInitialWindowSize(65535u);
  VerifyStallState(tfc, sfc, peer_settings, /*is_client=*/true,
                   /*expected_stream_remote_window=*/0,
                   /*expected_transport_remote_window=*/0,
                   StallType::kTransportStalled);

  // Step 5: Receive a stream-level WINDOW_UPDATE of 65535 so
  // stream_remote_window is 65535 (> 0) while transport_remote_window is still
  // 0. Should report kTransportStalled.
  {
    StreamFlowControl::OutgoingUpdateContext sfc_upd(&sfc);
    sfc_upd.RecvUpdate(65535u);
  }
  VerifyStallState(tfc, sfc, peer_settings, /*is_client=*/false,
                   /*expected_stream_remote_window=*/65535,
                   /*expected_transport_remote_window=*/0,
                   StallType::kTransportStalled);
}

TEST_F(FlowControlTest, ApplyInitialFlowControlSettingsLowMemoryPressure) {
  auto* saved_mocker = std::exchange(
      g_test_only_transport_target_window_estimates_mocker, nullptr);
  auto quota = MakeResourceQuota("low_pressure_test");
  ChannelArgs args = ChannelArgs().SetObject(quota);
  Http2Settings local_settings;
  ApplyInitialFlowControlSettings(args, local_settings);
  EXPECT_EQ(local_settings.initial_window_size(), 4u * 1024 * 1024);
  EXPECT_EQ(local_settings.max_frame_size(), 4u * 1024 * 1024);
  EXPECT_EQ(local_settings.preferred_receive_crypto_message_size(), 0u);

  TransportFlowControl tfc("test", /*enable_bdp_probe=*/true, &memory_owner_);
  tfc.InitFromHandshake(local_settings);
  EXPECT_EQ(tfc.test_only_target_window(), 4 * 1024 * 1024);
  EXPECT_EQ(tfc.test_only_sent_init_window(), 4u * 1024 * 1024);
  EXPECT_EQ(tfc.test_only_acked_init_window(), 65535u);
  EXPECT_EQ(tfc.test_only_target_frame_size(), 4 * 1024 * 1024);
  EXPECT_EQ(tfc.test_only_target_preferred_rx_crypto_frame_size(), INT_MAX);
  EXPECT_EQ(tfc.DesiredAnnounceSize(/*writing_anyway=*/true),
            4u * 1024 * 1024 - 65535u);
  // Once the handshake SETTINGS ACK arrives, no second SETTINGS is needed.
  EXPECT_EQ(tfc.SetAckedInitialWindow(local_settings.initial_window_size())
                .send_initial_window_update(),
            FlowControlAction::Urgency::NO_ACTION_NEEDED);

  // When preferred rx crypto frame advertisement is enabled alongside TCP
  // frame size tuning, preferred_receive_crypto_message_size is also updated.
  ChannelArgs crypto_args =
      args.Set(GRPC_ARG_EXPERIMENTAL_HTTP2_PREFERRED_CRYPTO_FRAME_SIZE, true);
  Http2Settings crypto_settings;
  crypto_settings.SetPreferredReceiveCryptoMessageSize(INT_MAX);
  ApplyInitialFlowControlSettings(crypto_args, crypto_settings);
  if (IsTcpFrameSizeTuningEnabled()) {
    EXPECT_EQ(crypto_settings.preferred_receive_crypto_message_size(),
              8u * 1024 * 1024);
    TransportFlowControl crypto_tfc("test", /*enable_bdp_probe=*/true,
                                    &memory_owner_);
    crypto_tfc.InitFromHandshake(crypto_settings);
    EXPECT_EQ(crypto_tfc.test_only_target_preferred_rx_crypto_frame_size(),
              8 * 1024 * 1024);
  } else {
    EXPECT_EQ(crypto_settings.preferred_receive_crypto_message_size(),
              static_cast<uint32_t>(INT_MAX));
  }
  g_test_only_transport_target_window_estimates_mocker = saved_mocker;
}

TEST_F(FlowControlTest, ApplyInitialFlowControlSettingsHighMemoryPressure) {
  auto* saved_mocker = std::exchange(
      g_test_only_transport_target_window_estimates_mocker, nullptr);
  auto quota = MakeResourceQuota("high_pressure_test");
  quota->memory_quota()->SetSize(0);
  ChannelArgs args = ChannelArgs().SetObject(quota);
  Http2Settings local_settings;
  ApplyInitialFlowControlSettings(args, local_settings);
  EXPECT_EQ(local_settings.initial_window_size(), 0u);
  EXPECT_EQ(local_settings.max_frame_size(), 16384u);

  TransportFlowControl tfc("test", /*enable_bdp_probe=*/true, &memory_owner_);
  tfc.InitFromHandshake(local_settings);
  EXPECT_EQ(tfc.test_only_sent_init_window(), 0u);
  EXPECT_EQ(tfc.test_only_target_frame_size(), 16384);
  EXPECT_EQ(tfc.DesiredAnnounceSize(/*writing_anyway=*/true), 0u);
  g_test_only_transport_target_window_estimates_mocker = saved_mocker;
}

TEST_F(FlowControlTest, ApplyInitialFlowControlSettingsBdpDisabled) {
  auto* saved_mocker = std::exchange(
      g_test_only_transport_target_window_estimates_mocker, nullptr);
  auto quota = MakeResourceQuota("bdp_disabled_test");
  ChannelArgs args =
      ChannelArgs().SetObject(quota).Set(GRPC_ARG_HTTP2_BDP_PROBE, false);
  Http2Settings local_settings;
  local_settings.SetInitialWindowSize(100000);
  ApplyInitialFlowControlSettings(args, local_settings);
  EXPECT_EQ(local_settings.initial_window_size(), 100000u);
  EXPECT_EQ(local_settings.max_frame_size(), 16384u);
  g_test_only_transport_target_window_estimates_mocker = saved_mocker;
}

TEST_F(FlowControlTest, ApplyInitialFlowControlSettingsUsesTestMocker) {
  // Uses the global TransportTargetWindowEstimatesMocker installed in main(),
  // which returns 16384 whenever current_target > 16384 and 1 MiB otherwise.
  auto quota = MakeResourceQuota("mocker_test");
  Http2Settings local_settings;
  ApplyInitialFlowControlSettings(ChannelArgs().SetObject(quota),
                                  local_settings);
  EXPECT_EQ(local_settings.initial_window_size(), 16384u);
  EXPECT_EQ(local_settings.max_frame_size(), 16384u);

  // With GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES <= 16384, mocker sees
  // current_target == 16384 and returns 1 MiB.
  Http2Settings local_settings_small;
  ApplyInitialFlowControlSettings(
      ChannelArgs().SetObject(quota).Set(GRPC_ARG_HTTP2_STREAM_LOOKAHEAD_BYTES,
                                         16384),
      local_settings_small);
  EXPECT_EQ(local_settings_small.initial_window_size(), 1024u * 1024);
  EXPECT_EQ(local_settings_small.max_frame_size(), 1024u * 1024);
}

TEST_F(FlowControlTest, InitFromHandshakeWithInitialWindowUpdateSent) {
  Http2Settings local_settings;
  constexpr uint32_t kInitialWindow = 4u * 1024 * 1024;
  constexpr uint32_t kWindowUpdateSent = kInitialWindow - 65535u;
  local_settings.SetInitialWindowSize(kInitialWindow);
  local_settings.SetMaxFrameSize(kInitialWindow);

  TransportFlowControl tfc("test", /*enable_bdp_probe=*/true, &memory_owner_);
  tfc.InitFromHandshake(local_settings, kWindowUpdateSent);
  EXPECT_EQ(tfc.test_only_target_window(), kInitialWindow);
  EXPECT_EQ(tfc.test_only_announced_window(), kInitialWindow);
  EXPECT_EQ(tfc.DesiredAnnounceSize(/*writing_anyway=*/true), 0u);
  EXPECT_EQ(tfc.MaybeSendUpdate(/*writing_anyway=*/true), 0u);
}
}  // namespace chttp2
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  grpc_core::chttp2::g_test_only_transport_target_window_estimates_mocker =
      new grpc_core::chttp2::TransportTargetWindowEstimatesMocker();
  grpc_core::chttp2::InitGlobals();
  return RUN_ALL_TESTS();
}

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

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/slice.h>
#include <grpc/grpc.h>

#include <cstdint>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

#include "src/core/ext/transport/chttp2/transport/flow_control.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_promises.h"
#include "src/core/ext/transport/chttp2/transport/http2_transport_stats.h"
#include "src/core/ext/transport/chttp2/transport/write_cycle.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/party.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/sleep.h"
#include "src/core/lib/promise/try_join.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/util/notification.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace grpc_core {
namespace http2 {
namespace testing {

using EventEngineSlice = grpc_event_engine::experimental::Slice;

class SettingsPromiseManagerTest : public ::testing::TestWithParam<bool> {
 public:
  SettingsPromiseManagerTest()
      : transport_write_context_(/*is_client=*/GetParam()) {
    transport_write_context_.StartWriteCycle();
    // Discard the connection preface
    MaybeFlushWriteBuffer();
  }

 protected:
  RefCountedPtr<Party> MakeParty() {
    auto arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine_.get());
    return Party::Make(std::move(arena));
  }

  http2::WriteCycle& GetWriteCycle() {
    return transport_write_context_.GetWriteCycle();
  }

  SettingsPromiseManager MakeManager() {
    return SettingsPromiseManager(/*is_client=*/GetParam(),
                                  /*on_receive_settings=*/nullptr);
  }

  RefCountedPtr<SettingsPromiseManager> MakeRefCountedManager() {
    return MakeRefCounted<SettingsPromiseManager>(
        /*is_client=*/GetParam(), /*on_receive_settings=*/nullptr);
  }

  Http2TransportStats http2_transport_stats_{ChannelArgs()};

 private:
  void MaybeFlushWriteBuffer() {
    if (transport_write_context_.GetWriteCycle().CanSerializeRegularFrames()) {
      bool unused;
      SliceBuffer discard =
          transport_write_context_.GetWriteCycle().SerializeRegularFrames(
              {unused, http2_transport_stats_});
    }
  }

  std::shared_ptr<grpc_event_engine::experimental::EventEngine> event_engine_ =
      grpc_event_engine::experimental::GetDefaultEventEngine();
  http2::TransportWriteContext transport_write_context_;
};

constexpr uint32_t kSettingsShortTimeout = 500;
constexpr uint32_t kSettingsLongTimeoutTest = 2000;

auto MockStartSettingsTimeout(SettingsPromiseManager& manager) {
  LOG(INFO) << "MockStartSettingsTimeout Factory";
  return manager.WaitForSettingsTimeout();
}

auto MockSettingsAckReceived(SettingsPromiseManager& manager) {
  LOG(INFO) << "MockSettingsAckReceived Factory";
  return [&manager]() -> Poll<absl::Status> {
    LOG(INFO) << "MockSettingsAckReceived OnSettingsAckReceived";
    manager.TestOnlyRecordReceivedAck();
    return absl::OkStatus();
  };
}

auto MockSettingsAckReceivedDelayed(SettingsPromiseManager& manager) {
  LOG(INFO) << "MockSettingsAckReceivedDelayed Factory";
  return TrySeq(Sleep(Duration::Milliseconds(kSettingsShortTimeout * 0.4)),
                [&manager]() -> Poll<absl::Status> {
                  LOG(INFO)
                      << "MockSettingsAckReceivedDelayed OnSettingsAckReceived";
                  manager.TestOnlyRecordReceivedAck();
                  return absl::OkStatus();
                });
}

void AppendSettingsAckFrame(SliceBuffer& buf) {
  Http2SettingsFrame settings;
  settings.ack = true;
  Http2Frame frame(settings);
  Serialize(absl::Span<Http2Frame>(&frame, 1), buf);
}

void AppendSettingsFrame(SliceBuffer& buf,
                         std::vector<Http2SettingsFrame::Setting> settings) {
  Http2SettingsFrame frame_struct;
  frame_struct.ack = false;
  frame_struct.settings = std::move(settings);
  Http2Frame frame(std::move(frame_struct));
  Serialize(absl::Span<Http2Frame>(&frame, 1), buf);
}

TEST_P(SettingsPromiseManagerTest, NoTimeoutOneSetting) {
  // First start the timer and then immediately send the ACK
  // Check that the status must always be OK.
  auto party = MakeParty();
  SettingsPromiseManager manager = MakeManager();
  ExecCtx exec_ctx;
  manager.SetSettingsTimeout(Duration::Milliseconds(kSettingsShortTimeout));
  Notification notification;
  party->Spawn(
      "SettingsPromiseManagerTest",
      TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                              MockSettingsAckReceived(manager)),
      [&notification](absl::StatusOr<std::tuple<Empty, Empty>> status) {
        EXPECT_TRUE(status.ok());
        if (!status.ok()) {
          LOG(ERROR) << "Status " << status.status().message();
        }
        notification.Notify();
      });
  notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest, NoTimeoutThreeSettings) {
  // Starting the timer and sending the ACK immediately three times in a row.
  // Check that the status must always be OK.
  auto party = MakeParty();
  SettingsPromiseManager manager = MakeManager();
  ExecCtx exec_ctx;
  manager.SetSettingsTimeout(Duration::Milliseconds(kSettingsShortTimeout));
  Notification notification;
  party->Spawn(
      "SettingsPromiseManagerTest",
      TrySeq(TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                                     MockSettingsAckReceived(manager)),
             TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                                     MockSettingsAckReceived(manager)),
             TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                                     MockSettingsAckReceived(manager))),
      [&notification](absl::StatusOr<std::tuple<Empty, Empty>> status) {
        EXPECT_TRUE(status.ok());
        if (!status.ok()) {
          LOG(ERROR) << "Status " << status.status().message();
        }
        notification.Notify();
      });
  notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest, NoTimeoutThreeSettingsDelayed) {
  // Starting the timer and sending the ACK immediately three times in a row.
  // Check that the status must always be OK.
  auto party = MakeParty();
  SettingsPromiseManager manager = MakeManager();
  ExecCtx exec_ctx;
  manager.SetSettingsTimeout(Duration::Milliseconds(kSettingsShortTimeout));
  Notification notification;
  party->Spawn(
      "SettingsPromiseManagerTest",
      TrySeq(TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                                     MockSettingsAckReceivedDelayed(manager)),
             TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                                     MockSettingsAckReceivedDelayed(manager)),
             TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                                     MockSettingsAckReceivedDelayed(manager))),
      [&notification](absl::StatusOr<std::tuple<Empty, Empty>> status) {
        EXPECT_TRUE(status.ok());
        if (!status.ok()) {
          LOG(ERROR) << "Status " << status.status().message();
        }
        notification.Notify();
      });
  notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest, NoTimeoutOneSettingRareOrder) {
  // Emulating the case where we receive the ACK before we even spawn the timer.
  // This could happen if our write promise gets blocked on a very large write
  // and the RTT is low and peer responsiveness is high.
  //
  // Check that the status must always be OK.
  auto party = MakeParty();
  SettingsPromiseManager manager = MakeManager();
  ExecCtx exec_ctx;
  manager.SetSettingsTimeout(Duration::Milliseconds(kSettingsShortTimeout));
  Notification notification;
  party->Spawn(
      "SettingsPromiseManagerTest",
      TryJoin<absl::StatusOr>(MockSettingsAckReceived(manager),
                              MockStartSettingsTimeout(manager)),
      [&notification](absl::StatusOr<std::tuple<Empty, Empty>> status) {
        EXPECT_TRUE(status.ok());
        if (!status.ok()) {
          LOG(ERROR) << "Status " << status.status().message();
        }
        notification.Notify();
      });
  notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest, NoTimeoutThreeSettingsRareOrder) {
  // Emulating the case where we receive the ACK before we even spawn the timer.
  // This could happen if our write promise gets blocked on a very large write
  // and the RTT is low and peer responsiveness is high.
  //
  // Check that the status must always be OK.
  auto party = MakeParty();
  SettingsPromiseManager manager = MakeManager();
  ExecCtx exec_ctx;
  manager.SetSettingsTimeout(Duration::Milliseconds(kSettingsShortTimeout));
  Notification notification;
  party->Spawn(
      "SettingsPromiseManagerTest",
      TrySeq(TryJoin<absl::StatusOr>(MockSettingsAckReceived(manager),
                                     MockStartSettingsTimeout(manager)),
             TryJoin<absl::StatusOr>(MockSettingsAckReceived(manager),
                                     MockStartSettingsTimeout(manager)),
             TryJoin<absl::StatusOr>(MockSettingsAckReceived(manager),
                                     MockStartSettingsTimeout(manager))),
      [&notification](absl::StatusOr<std::tuple<Empty, Empty>> status) {
        EXPECT_TRUE(status.ok());
        if (!status.ok()) {
          LOG(ERROR) << "Status " << status.status().message();
        }
        notification.Notify();
      });
  notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest, NoTimeoutThreeSettingsMixedOrder) {
  auto party = MakeParty();
  SettingsPromiseManager manager = MakeManager();
  ExecCtx exec_ctx;
  manager.SetSettingsTimeout(Duration::Milliseconds(kSettingsShortTimeout));
  Notification notification;
  party->Spawn(
      "SettingsPromiseManagerTest",
      TrySeq(TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                                     MockSettingsAckReceived(manager)),
             TryJoin<absl::StatusOr>(MockSettingsAckReceived(manager),
                                     MockStartSettingsTimeout(manager)),
             TryJoin<absl::StatusOr>(MockSettingsAckReceived(manager),
                                     MockStartSettingsTimeout(manager)),
             TryJoin<absl::StatusOr>(MockStartSettingsTimeout(manager),
                                     MockSettingsAckReceived(manager))),
      [&notification](absl::StatusOr<std::tuple<Empty, Empty>> status) {
        EXPECT_TRUE(status.ok());
        if (!status.ok()) {
          LOG(ERROR) << "Status " << status.status().message();
        }
        notification.Notify();
      });
  notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest, TimeoutOneSetting) {
  // Testing one timeout test
  // Also ensuring that receiving the ACK after the timeout does not crash or
  // leak memory.
  auto party = MakeParty();
  SettingsPromiseManager manager = MakeManager();
  ExecCtx exec_ctx;
  manager.SetSettingsTimeout(Duration::Milliseconds(kSettingsShortTimeout));
  Notification notification1;
  Notification notification2;
  party->Spawn("SettingsPromiseManagerTestStart",
               MockStartSettingsTimeout(manager),
               [&notification1](absl::Status status) {
                 EXPECT_TRUE(absl::IsCancelled(status));
                 EXPECT_THAT(status.message(),
                             ::testing::StartsWith(RFC9113::kSettingsTimeout));
                 notification1.Notify();
               });
  party->Spawn(
      "SettingsPromiseManagerTestAck",
      TrySeq(Sleep(Duration::Milliseconds(kSettingsLongTimeoutTest)),
             MockSettingsAckReceived(manager)),
      [&notification2](absl::Status status) { notification2.Notify(); });
  notification1.WaitForNotification();
  notification2.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest, MaybeGetSettingsAndSettingsAckFramesIdle) {
  // Tests that in idle state, first call to
  // MaybeGetSettingsAndSettingsAckFrames sends initial settings, and second
  // call does nothing.
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  RefCountedPtr<SettingsPromiseManager> timeout_manager =
      MakeRefCountedManager();
  SliceBuffer output_buf;
  // We add "hello" to output_buf to ensure that
  // MaybeGetSettingsAndSettingsAckFrames appends to it and does not overwrite
  // it, i.e. the original contents of output_buf are not erased.
  output_buf.Append(Slice::FromCopiedString("hello"));
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }
  EXPECT_TRUE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());
  timeout_manager->TestOnlyTimeoutWaiterSpawned();
  ASSERT_THAT(output_buf.JoinIntoString(), ::testing::StartsWith("hello"));
  EXPECT_GT(output_buf.Length(), 5);
  output_buf.Clear();
  output_buf.Append(Slice::FromCopiedString("hello"));
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }
  EXPECT_FALSE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());
  EXPECT_EQ(output_buf.Length(), 5);
  EXPECT_EQ(output_buf.JoinIntoString(), "hello");
}

TEST_P(SettingsPromiseManagerTest,
       MaybeGetSettingsAndSettingsAckFramesMultipleAcks) {
  // If multiple settings frames are received then multiple ACKs should be sent.
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  RefCountedPtr<SettingsPromiseManager> timeout_manager =
      MakeRefCountedManager();
  SliceBuffer output_buf;
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }
  EXPECT_TRUE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());
  timeout_manager->TestOnlyTimeoutWaiterSpawned();
  output_buf.Clear();
  for (int i = 0; i < 5; ++i) {
    EXPECT_TRUE(timeout_manager
                    ->BufferPeerSettings(
                        {{Http2Settings::kMaxConcurrentStreamsWireId, 100}})
                    .IsOk());
  }

  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }

  EXPECT_FALSE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());

  SliceBuffer expected_buf;
  for (int i = 0; i < 5; ++i) {
    AppendSettingsAckFrame(expected_buf);
  }
  EXPECT_EQ(output_buf.Length(), expected_buf.Length());
  EXPECT_EQ(output_buf.JoinIntoString(), expected_buf.JoinIntoString());
}

TEST_P(SettingsPromiseManagerTest,
       MaybeGetSettingsAndSettingsAckFramesAfterAckAndChange) {
  // Tests that after initial settings are sent and ACKed, no frame is sent. If
  // settings are changed, a new SETTINGS frame with diff is sent.
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  RefCountedPtr<SettingsPromiseManager> timeout_manager =
      MakeRefCountedManager();
  const uint32_t kSetMaxFrameSize = 16385;
  SliceBuffer output_buf;

  // Initial settings
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }
  EXPECT_TRUE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());
  timeout_manager->TestOnlyTimeoutWaiterSpawned();
  EXPECT_GT(output_buf.Length(), 0);
  // Buffer peer settings that need to be ACKed. Because the first frame sent by
  // the peer will be a SETTINGS frame.
  EXPECT_TRUE(timeout_manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kMaxConcurrentStreamsWireId, 100}})
                  .IsOk());
  ApplySettingsResult apply_settings_result;
  timeout_manager->MaybeReportAndApplyBufferedPeerSettings(
      nullptr, apply_settings_result);

  // Section 2: Settings ACK received from peer
  EXPECT_TRUE(timeout_manager->OnSettingsAckReceived().IsOk());
  output_buf.Clear();

  // No changes to local settings, but expecting a peer settings ACK frame.
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }
  EXPECT_FALSE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());
  EXPECT_EQ(output_buf.Length(), 9);
  SliceBuffer expected_buf;
  AppendSettingsAckFrame(expected_buf);
  EXPECT_EQ(output_buf.JoinIntoString(), expected_buf.JoinIntoString());

  // Section 3: Local settings changed
  // If local settings are changed, MaybeGetSettingsAndSettingsAckFrames should
  // send a new SETTINGS frame with the diff.
  output_buf.Clear();
  expected_buf.Clear();
  // Change settings
  timeout_manager->mutable_local().SetMaxFrameSize(kSetMaxFrameSize);
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }
  EXPECT_TRUE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());
  timeout_manager->TestOnlyTimeoutWaiterSpawned();
  // Check settings frame
  AppendSettingsFrame(expected_buf,
                      {{Http2Settings::kMaxFrameSizeWireId, kSetMaxFrameSize}});
  EXPECT_EQ(output_buf.Length(), expected_buf.Length());
  EXPECT_EQ(output_buf.JoinIntoString(), expected_buf.JoinIntoString());

  // Section 4: Local settings set to same value
  // We set SetMaxFrameSize to the same value as previous value.
  // The Diff will be zero, in this case a new SETTINGS frame must not be sent.
  timeout_manager->mutable_local().SetMaxFrameSize(kSetMaxFrameSize);
  output_buf.Clear();
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }
  EXPECT_FALSE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());
  EXPECT_EQ(output_buf.Length(), 0);
}

TEST_P(SettingsPromiseManagerTest,
       MaybeGetSettingsAndSettingsAckFramesWithAck) {
  // Tests that if we need to send initial settings and also ACK received
  // settings, both frames are sent.
  chttp2::TransportFlowControl transport_flow_control(
      /*peer_name=*/"TestFlowControl", /*enable_bdp_probe=*/false,
      /*memory_owner=*/nullptr);
  RefCountedPtr<SettingsPromiseManager> timeout_manager =
      MakeRefCountedManager();
  SliceBuffer output_buf;
  // We add "hello" to output_buf to ensure that
  // MaybeGetSettingsAndSettingsAckFrames appends to it and does not overwrite
  // it, i.e. the original contents of output_buf are not erased.
  output_buf.Append(Slice::FromCopiedString("hello"));
  EXPECT_TRUE(timeout_manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kMaxConcurrentStreamsWireId, 100}})
                  .IsOk());
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    timeout_manager->MaybeGetSettingsAndSettingsAckFrames(
        transport_flow_control, frame_sender);
    if (GetWriteCycle().CanSerializeRegularFrames()) {
      bool should_reset = false;
      output_buf.Append(GetWriteCycle().SerializeRegularFrames(
          {should_reset, http2_transport_stats_}));
    }
  }
  EXPECT_TRUE(timeout_manager->ShouldSpawnWaitForSettingsTimeout());
  timeout_manager->TestOnlyTimeoutWaiterSpawned();
  Http2SettingsFrame expected_settings;
  timeout_manager->mutable_local().Diff(
      true, Http2Settings(), [&](uint16_t key, uint32_t value) {
        expected_settings.settings.push_back({key, value});
      });
  SliceBuffer expected_buf;
  expected_buf.Append(Slice::FromCopiedString("hello"));
  AppendSettingsFrame(expected_buf, std::move(expected_settings.settings));
  AppendSettingsAckFrame(expected_buf);
  EXPECT_EQ(output_buf.Length(), expected_buf.Length());
  EXPECT_EQ(output_buf.JoinIntoString(), expected_buf.JoinIntoString());
}

TEST_P(SettingsPromiseManagerTest, OnReceiveSettingsCalled) {
  ExecCtx exec_ctx;
  Notification notification;
  std::shared_ptr<grpc_event_engine::experimental::EventEngine> event_engine =
      grpc_event_engine::experimental::GetDefaultEventEngine();
  SettingsPromiseManager manager(
      /*is_client=*/GetParam(), /*on_receive_settings=*/
      [&notification](absl::StatusOr<uint32_t> status) {
        ASSERT_TRUE(status.ok());
        EXPECT_EQ(status.value(), 100u);
        notification.Notify();
      });
  EXPECT_TRUE(manager
                  .BufferPeerSettings(
                      {{Http2Settings::kMaxConcurrentStreamsWireId, 100u}})
                  .IsOk());
  ApplySettingsResult apply_settings_result;
  manager.MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                  apply_settings_result);
  notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest, IsFirstPeerSettingsAppliedTest) {
  SettingsPromiseManager manager = MakeManager();
  EXPECT_FALSE(manager.IsFirstPeerSettingsApplied());

  EXPECT_TRUE(manager
                  .BufferPeerSettings(
                      {{Http2Settings::kMaxConcurrentStreamsWireId, 100}})
                  .IsOk());
  ApplySettingsResult apply_settings_result;
  EXPECT_EQ(manager.MaybeReportAndApplyBufferedPeerSettings(
                nullptr, apply_settings_result),
            Http2ErrorCode::kNoError);
  EXPECT_TRUE(manager.IsFirstPeerSettingsApplied());
}

TEST_P(SettingsPromiseManagerTest, IsSecurityFrameExpectedTest) {
  SettingsPromiseManager manager = MakeManager();

  // Make IsFirstPeerSettingsApplied true.
  EXPECT_TRUE(manager.BufferPeerSettings({}).IsOk());
  ApplySettingsResult apply_settings_result;
  manager.MaybeReportAndApplyBufferedPeerSettings(nullptr,
                                                  apply_settings_result);
  EXPECT_TRUE(manager.IsFirstPeerSettingsApplied());

  // Defaults: peer allow = false.
  EXPECT_FALSE(manager.IsSecurityFrameExpected());

  // Set peer allow = true.
  manager.mutable_peer().SetAllowSecurityFrame(true);
  // local allow = false
  EXPECT_FALSE(manager.IsSecurityFrameExpected());

  // Set local allow = true.
  manager.mutable_local().SetAllowSecurityFrame(true);
  EXPECT_TRUE(manager.IsSecurityFrameExpected());

  // Reset local allow = false.
  manager.mutable_local().SetAllowSecurityFrame(false);
  EXPECT_FALSE(manager.IsSecurityFrameExpected());
}

TEST_P(SettingsPromiseManagerTest, ShouldSpawnSecurityFrameLoopTest) {
  SettingsPromiseManager manager = MakeManager();

  // Case 1: Default (false)
  EXPECT_TRUE(manager.BufferPeerSettings({}).IsOk());
  ApplySettingsResult apply_settings_result;
  EXPECT_EQ(manager.MaybeReportAndApplyBufferedPeerSettings(
                nullptr, apply_settings_result),
            Http2ErrorCode::kNoError);
  EXPECT_FALSE(apply_settings_result.should_spawn_security_frame_loop);
}

TEST_P(SettingsPromiseManagerTest, ShouldSpawnSecurityFrameLoopTrueTest) {
  SettingsPromiseManager manager = MakeManager();

  // Case 2: Both True
  manager.mutable_local().SetAllowSecurityFrame(true);
  EXPECT_TRUE(manager
                  .BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}})
                  .IsOk());
  ApplySettingsResult apply_settings_result;
  EXPECT_EQ(manager.MaybeReportAndApplyBufferedPeerSettings(
                nullptr, apply_settings_result),
            Http2ErrorCode::kNoError);
  EXPECT_TRUE(apply_settings_result.should_spawn_security_frame_loop);
}

TEST_P(SettingsPromiseManagerTest, ShouldSpawnSecurityFrameLoopFalseTest) {
  SettingsPromiseManager manager = MakeManager();

  // Case 3: Only Peer True
  EXPECT_TRUE(manager
                  .BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}})
                  .IsOk());
  ApplySettingsResult apply_settings_result;
  EXPECT_EQ(manager.MaybeReportAndApplyBufferedPeerSettings(
                nullptr, apply_settings_result),
            Http2ErrorCode::kNoError);
  EXPECT_FALSE(apply_settings_result.should_spawn_security_frame_loop);
}

TEST_P(SettingsPromiseManagerTest, ShouldSpawnSecurityFrameLoopOnlyOnceTest) {
  SettingsPromiseManager manager = MakeManager();

  // First time: Both True -> Spawn
  manager.mutable_local().SetAllowSecurityFrame(true);
  EXPECT_TRUE(manager
                  .BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}})
                  .IsOk());
  ApplySettingsResult apply_settings_result;
  EXPECT_EQ(manager.MaybeReportAndApplyBufferedPeerSettings(
                nullptr, apply_settings_result),
            Http2ErrorCode::kNoError);
  EXPECT_TRUE(apply_settings_result.should_spawn_security_frame_loop);

  // Second time: Still True -> But logic only runs once -> Should be False
  // (untouched)
  EXPECT_TRUE(manager.BufferPeerSettings({}).IsOk());
  ApplySettingsResult apply_settings_result_2;
  EXPECT_EQ(manager.MaybeReportAndApplyBufferedPeerSettings(
                nullptr, apply_settings_result_2),
            Http2ErrorCode::kNoError);
  EXPECT_FALSE(apply_settings_result_2.should_spawn_security_frame_loop);
}

TEST_P(SettingsPromiseManagerTest, OnSettingsAckReceivedNonOkStatusTest) {
  // Purpose: Verify OnSettingsAckReceived returns a non-Ok status for
  // unsolicited SETTINGS ACK.
  SettingsPromiseManager manager = MakeManager();
  const Http2Status status = manager.OnSettingsAckReceived();
  EXPECT_FALSE(status.IsOk());
  EXPECT_EQ(status.GetType(), Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(status.GetConnectionErrorCode(), Http2ErrorCode::kInternalError);
  const absl::Status absl_status = status.GetAbslConnectionError();
  EXPECT_FALSE(absl_status.ok());
  EXPECT_EQ(absl_status.message(), GrpcErrors::kUnsolicitedSettingsAck);
}

TEST_P(SettingsPromiseManagerTest,
       BufferPeerSettingsInitialWindowSizeNonOkStatusTest) {
  // Purpose: Verify BufferPeerSettings returns a non-Ok status for invalid
  // initial window size.
  SettingsPromiseManager manager = MakeManager();
  const Http2Status status = manager.BufferPeerSettings(
      {{Http2Settings::kInitialWindowSizeWireId, RFC9113::kMaxSize31Bit + 1u}});
  EXPECT_FALSE(status.IsOk());
  EXPECT_EQ(status.GetType(), Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(status.GetConnectionErrorCode(), Http2ErrorCode::kFlowControlError);
  const absl::Status absl_status = status.GetAbslConnectionError();
  EXPECT_FALSE(absl_status.ok());
  EXPECT_THAT(absl_status.message(),
              ::testing::StartsWith(RFC9113::kIncorrectWindowSizeSetting));
}

TEST_P(SettingsPromiseManagerTest,
       BufferPeerSettingsMaxFrameSizeNonOkStatusTest) {
  // Purpose: Verify BufferPeerSettings returns a non-Ok status for invalid
  // max frame size.
  SettingsPromiseManager manager = MakeManager();
  const Http2Status status = manager.BufferPeerSettings(
      {{Http2Settings::kMaxFrameSizeWireId, RFC9113::kMinimumFrameSize - 1u}});
  EXPECT_FALSE(status.IsOk());
  EXPECT_EQ(status.GetType(), Http2Status::Http2ErrorType::kConnectionError);
  EXPECT_EQ(status.GetConnectionErrorCode(), Http2ErrorCode::kProtocolError);
  const absl::Status absl_status = status.GetAbslConnectionError();
  EXPECT_FALSE(absl_status.ok());
  EXPECT_THAT(absl_status.message(),
              ::testing::StartsWith(RFC9113::kIncorrectFrameSizeSetting));
}

TEST_P(SettingsPromiseManagerTest, InitFromHandshakeExpiredTimeout) {
  auto party = MakeParty();
  auto manager = MakeRefCountedManager();
  ExecCtx exec_ctx;
  manager->SetSettingsTimeout(Duration::Seconds(60));
  Http2SettingsManager handshake_settings;
  EXPECT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  manager->InitFromHandshake(handshake_settings,
                             Timestamp::Now() - Duration::Seconds(61));
  EXPECT_TRUE(manager->ShouldSpawnWaitForSettingsTimeout());
  Notification notification;
  party->Spawn("InitFromHandshakeExpiredTimeout",
               manager->WaitForSettingsTimeout(),
               [&notification](absl::Status status) {
                 EXPECT_EQ(status.code(), absl::StatusCode::kCancelled);
                 notification.Notify();
               });
  notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest,
       InitFromHandshakeBufferedAckAlreadyReceived) {
  auto party = MakeParty();
  auto manager = MakeRefCountedManager();
  ExecCtx exec_ctx;
  manager->SetSettingsTimeout(Duration::Milliseconds(100));
  Http2SettingsManager handshake_settings;
  EXPECT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  manager->InitFromHandshake(handshake_settings,
                             Timestamp::Now() - Duration::Seconds(5));
  EXPECT_TRUE(manager->OnSettingsAckReceived().IsOk());
  EXPECT_TRUE(manager->ShouldSpawnWaitForSettingsTimeout());
  Notification notification;
  party->Spawn("InitFromHandshakeBufferedAckAlreadyReceived",
               manager->WaitForSettingsTimeout(),
               [&notification](absl::Status status) {
                 EXPECT_TRUE(status.ok()) << status;
                 notification.Notify();
               });
  notification.WaitForNotification();
  EXPECT_FALSE(manager->ShouldSpawnWaitForSettingsTimeout());

  // Verify a subsequent SETTINGS frame uses Timestamp::Now() rather than the
  // stale handshake send time.
  Notification second_notification;
  party->Spawn(
      "SubsequentSettingsAfterHandshake",
      TryJoin<absl::StatusOr>(manager->WaitForSettingsTimeout(),
                              MockSettingsAckReceived(*manager)),
      [&second_notification](absl::StatusOr<std::tuple<Empty, Empty>> status) {
        EXPECT_TRUE(status.ok()) << status.status();
        second_notification.Notify();
      });
  second_notification.WaitForNotification();
}

TEST_P(SettingsPromiseManagerTest,
       InitFromHandshakeLocksCustomSettingsAfterEmptyInitialFrame) {
  auto manager = MakeRefCountedManager();
  ExecCtx exec_ctx;
  Http2SettingsManager handshake_settings;
  EXPECT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  // Peer's initial SETTINGS frame omitted 65027 and 65029.
  EXPECT_EQ(handshake_settings.ApplyIncomingSettings({}),
            Http2ErrorCode::kNoError);
  manager->InitFromHandshake(handshake_settings, Timestamp::Now());

  auto event_engine = grpc_event_engine::experimental::GetDefaultEventEngine();
  ApplySettingsResult apply_result;
  // Enabling 65027 or 65029 in a subsequent SETTINGS frame should fail.
  EXPECT_TRUE(manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}})
                  .IsOk());
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kConnectError);

  EXPECT_TRUE(manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}})
                  .IsOk());
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kConnectError);

  // Repeating the locked default value (0) should succeed.
  EXPECT_TRUE(manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0},
                       {Http2Settings::kGrpcAllowSecurityFrameWireId, 0}})
                  .IsOk());
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kNoError);
}

TEST_P(SettingsPromiseManagerTest,
       MaybeReportBeforeFirstPeerSettingsDoesNotLockCustomSettings) {
  auto manager = MakeRefCountedManager();
  ExecCtx exec_ctx;
  auto event_engine = grpc_event_engine::experimental::GetDefaultEventEngine();
  ApplySettingsResult apply_result;

  // Write cycle #1 may call MaybeReportAndApplyBufferedPeerSettings() before
  // any peer SETTINGS frame arrives; this must not lock 65027/65029.
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kNoError);
  EXPECT_FALSE(manager->IsFirstPeerSettingsApplied());

  // Peer's actual first SETTINGS frame enabling 65027 and 65029 must succeed.
  EXPECT_TRUE(manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1},
                       {Http2Settings::kGrpcAllowSecurityFrameWireId, 1}})
                  .IsOk());
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kNoError);
  EXPECT_TRUE(manager->IsFirstPeerSettingsApplied());
  EXPECT_TRUE(manager->peer().allow_true_binary_metadata());
  EXPECT_TRUE(manager->peer().allow_security_frame());

  // Changing them in a subsequent SETTINGS frame must be rejected.
  EXPECT_TRUE(manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 0}})
                  .IsOk());
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kConnectError);
}

TEST_P(SettingsPromiseManagerTest,
       LocksCustomSettingsAfterEmptyFirstPeerSettingsFrame) {
  auto manager = MakeRefCountedManager();
  ExecCtx exec_ctx;
  auto event_engine = grpc_event_engine::experimental::GetDefaultEventEngine();
  ApplySettingsResult apply_result;

  // Empty first peer SETTINGS frame locks 65027 and 65029 at false.
  EXPECT_TRUE(manager->BufferPeerSettings({}).IsOk());
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kNoError);
  EXPECT_TRUE(manager->IsFirstPeerSettingsApplied());

  EXPECT_TRUE(manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowTrueBinaryMetadataWireId, 1}})
                  .IsOk());
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kConnectError);

  EXPECT_TRUE(manager
                  ->BufferPeerSettings(
                      {{Http2Settings::kGrpcAllowSecurityFrameWireId, 1}})
                  .IsOk());
  EXPECT_EQ(manager->MaybeReportAndApplyBufferedPeerSettings(event_engine.get(),
                                                             apply_result),
            Http2ErrorCode::kConnectError);
}

TEST_P(SettingsPromiseManagerTest,
       InitFromHandshakeDefersTimeoutWhileHandshakeBufferPending) {
  auto party = MakeParty();
  auto manager = MakeRefCountedManager();
  ExecCtx exec_ctx;
  manager->SetSettingsTimeout(Duration::Milliseconds(100));
  Http2SettingsManager handshake_settings;
  EXPECT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  manager->InitFromHandshake(handshake_settings,
                             Timestamp::Now() - Duration::Seconds(5));
  manager->SetHandshakeReadBufferPending();
  EXPECT_FALSE(manager->IsHandshakeReadBufferDrained());
  EXPECT_FALSE(manager->ShouldSpawnWaitForSettingsTimeout());

  // Even while deferred, our SETTINGS ACK for the peer's initial SETTINGS is
  // emitted, and no second local SETTINGS frame is sent.
  chttp2::TransportFlowControl tfc("TestFlowControl", false, nullptr);
  manager->mutable_local().SetInitialWindowSize(123456);
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    manager->MaybeGetSettingsAndSettingsAckFrames(tfc, frame_sender);
    EXPECT_EQ(GetWriteCycle().GetRegularFrameCount(), 1u);
    bool should_reset = false;
    SliceBuffer serialized = GetWriteCycle().SerializeRegularFrames(
        {should_reset, http2_transport_stats_});
    // Single 9-byte SETTINGS ACK frame.
    EXPECT_EQ(serialized.Length(), 9u);
  }
  EXPECT_FALSE(manager->ShouldSpawnWaitForSettingsTimeout());

  // Once the handshake buffer drains without an ACK, timeout is armed and
  // expires immediately using the handshake sent time.
  EXPECT_TRUE(manager->NotifyHandshakeReadBufferDrained());
  EXPECT_TRUE(manager->IsHandshakeReadBufferDrained());
  EXPECT_TRUE(manager->ShouldSpawnWaitForSettingsTimeout());
  Notification notification;
  party->Spawn("InitFromHandshakeDeferredExpiredTimeout",
               manager->WaitForSettingsTimeout(),
               [&notification](absl::Status status) {
                 EXPECT_EQ(status.code(), absl::StatusCode::kCancelled);
                 notification.Notify();
               });
  notification.WaitForNotification();
  // Subsequent notifications after the handshake timeout was armed are no-ops.
  EXPECT_FALSE(manager->NotifyHandshakeReadBufferDrained());
}

TEST_P(SettingsPromiseManagerTest,
       InitFromHandshakeBufferedAckUnblocksBeforeDrain) {
  auto party = MakeParty();
  auto manager = MakeRefCountedManager();
  ExecCtx exec_ctx;
  manager->SetSettingsTimeout(Duration::Milliseconds(100));
  Http2SettingsManager handshake_settings;
  EXPECT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
  manager->InitFromHandshake(handshake_settings,
                             Timestamp::Now() - Duration::Seconds(5));
  manager->SetHandshakeReadBufferPending();
  EXPECT_FALSE(manager->IsHandshakeReadBufferDrained());
  EXPECT_FALSE(manager->ShouldSpawnWaitForSettingsTimeout());

  // Receiving the handshake SETTINGS ACK before WaitForSettingsTimeout spawns
  // unblocks spawning without allowing a second local SETTINGS frame to race
  // ahead of WaitForSettingsTimeout().
  EXPECT_TRUE(manager->OnSettingsAckReceived().IsOk());
  EXPECT_TRUE(manager->IsHandshakeReadBufferDrained());
  EXPECT_TRUE(manager->ShouldSpawnWaitForSettingsTimeout());
  EXPECT_TRUE(manager->NotifyHandshakeReadBufferDrained());

  chttp2::TransportFlowControl tfc("TestFlowControl", false, nullptr);
  manager->mutable_local().SetInitialWindowSize(123456);
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    manager->MaybeGetSettingsAndSettingsAckFrames(tfc, frame_sender);
    // Only the peer SETTINGS ACK (9 bytes) is emitted; local SETTINGS waits
    // until WaitForSettingsTimeout() resolves.
    EXPECT_EQ(GetWriteCycle().GetRegularFrameCount(), 1u);
    bool should_reset = false;
    SliceBuffer serialized = GetWriteCycle().SerializeRegularFrames(
        {should_reset, http2_transport_stats_});
    EXPECT_EQ(serialized.Length(), 9u);
  }

  Notification notification;
  party->Spawn("InitFromHandshakeBufferedAck",
               manager->WaitForSettingsTimeout(),
               [&notification](absl::Status status) {
                 EXPECT_TRUE(status.ok()) << status;
                 notification.Notify();
               });
  notification.WaitForNotification();
  EXPECT_FALSE(manager->ShouldSpawnWaitForSettingsTimeout());

  // After WaitForSettingsTimeout() resolves, pending local SETTINGS can send.
  {
    http2::FrameSender frame_sender = GetWriteCycle().GetFrameSender();
    manager->MaybeGetSettingsAndSettingsAckFrames(tfc, frame_sender);
    EXPECT_EQ(GetWriteCycle().GetRegularFrameCount(), 1u);
    bool should_reset = false;
    SliceBuffer serialized = GetWriteCycle().SerializeRegularFrames(
        {should_reset, http2_transport_stats_});
    EXPECT_GT(serialized.Length(), 9u);
  }
  EXPECT_TRUE(manager->ShouldSpawnWaitForSettingsTimeout());
  // Re-calling NotifyHandshakeReadBufferDrained() while a post-handshake
  // SETTINGS #2 write is in flight must return false so
  // DrainHandshakeReadBuffer does not arm SETTINGS #2's timeout before
  // EndpointWrite() completes.
  EXPECT_FALSE(manager->NotifyHandshakeReadBufferDrained());
  EXPECT_TRUE(manager->ShouldSpawnWaitForSettingsTimeout());
}

INSTANTIATE_TEST_SUITE_P(IsClient, SettingsPromiseManagerTest,
                         ::testing::Bool());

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

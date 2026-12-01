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

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/slice.h>
#include <grpc/event_engine/slice_buffer.h>
#include <grpc/grpc.h>
#include <grpc/impl/channel_arg_names.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/core/ext/transport/chttp2/transport/chttp2_transport.h"
#include "src/core/ext/transport/chttp2/transport/internal.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/endpoint.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/event_engine_shims/endpoint.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/sync.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace {

using ::grpc_event_engine::experimental::EventEngine;
using ::grpc_event_engine::experimental::GetDefaultEventEngine;
using ::grpc_event_engine::experimental::URIToResolvedAddress;

constexpr absl::Duration kTimeout = absl::Seconds(10);
constexpr absl::string_view kEmptySettings(
    "\x00\x00\x00\x04\x00\x00\x00\x00\x00", 9);
constexpr absl::string_view kSettingsAck("\x00\x00\x00\x04\x01\x00\x00\x00\x00",
                                         9);

class TestDisconnectWatcher : public Transport::StateWatcher {
 public:
  void OnDisconnect(absl::Status s, DisconnectInfo /*info*/) override {
    status = std::move(s);
    notified.Notify();
  }
  void OnPeerMaxConcurrentStreamsUpdate(
      uint32_t /*max*/,
      std::unique_ptr<MaxConcurrentStreamsUpdateDoneHandle> /*on_done*/)
      override {}
  grpc_pollset_set* interested_parties() const override { return nullptr; }

  absl::Notification notified;
  absl::Status status;
};

class FakeEndpointState {
 public:
  void StallWrites(bool hold_on_destroy = true) {
    MutexLock lock(mu_);
    stall_writes_ = true;
    hold_write_on_destroy_ = hold_on_destroy;
  }

  bool Read(absl::AnyInvocable<void(absl::Status)> on_read,
            grpc_event_engine::experimental::SliceBuffer* buffer) {
    MutexLock lock(mu_);
    on_read_ = std::move(on_read);
    read_buffer_ = buffer;
    cv_.SignalAll();
    return false;
  }

  bool Write(absl::AnyInvocable<void(absl::Status)> on_writable,
             grpc_event_engine::experimental::SliceBuffer* data) {
    MutexLock lock(mu_);
    for (size_t i = 0; i < data->Count(); ++i) {
      written_.append((*data)[i].as_string_view());
    }
    data->Clear();
    if (stall_writes_) {
      pending_write_cb_ = std::move(on_writable);
      cv_.SignalAll();
      return false;
    }
    cv_.SignalAll();
    return true;
  }

  void FailRead(absl::Status status) {
    auto on_read = TakePendingRead();
    RunAsync(std::move(on_read), std::move(status));
  }

  void DeliverRead(const std::vector<absl::string_view>& slices) {
    absl::AnyInvocable<void(absl::Status)> on_read;
    {
      MutexLock lock(mu_);
      const absl::Time deadline = absl::Now() + kTimeout;
      while (on_read_ == nullptr && !cv_.WaitWithDeadline(&mu_, deadline)) {
      }
      ASSERT_NE(on_read_, nullptr);
      for (absl::string_view slice : slices) {
        read_buffer_->Append(
            grpc_event_engine::experimental::Slice::FromCopiedString(slice));
      }
      on_read = std::exchange(on_read_, nullptr);
      read_buffer_ = nullptr;
    }
    on_read(absl::OkStatus());
  }

  bool WaitForPendingWrite() {
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + kTimeout;
    while (pending_write_cb_ == nullptr &&
           !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    return pending_write_cb_ != nullptr;
  }

  void CompletePendingWrite(absl::Status status) {
    absl::AnyInvocable<void(absl::Status)> cb;
    {
      MutexLock lock(mu_);
      const absl::Time deadline = absl::Now() + kTimeout;
      while (pending_write_cb_ == nullptr &&
             !cv_.WaitWithDeadline(&mu_, deadline)) {
      }
      ASSERT_NE(pending_write_cb_, nullptr);
      cb = std::exchange(pending_write_cb_, nullptr);
    }
    RunAsync(std::move(cb), std::move(status));
  }

  void OnEndpointDestroyed() {
    absl::AnyInvocable<void(absl::Status)> on_read;
    absl::AnyInvocable<void(absl::Status)> pending_write;
    {
      MutexLock lock(mu_);
      on_read = std::exchange(on_read_, nullptr);
      read_buffer_ = nullptr;
      if (!hold_write_on_destroy_) {
        pending_write = std::exchange(pending_write_cb_, nullptr);
      }
      endpoint_destroyed_ = true;
      cv_.SignalAll();
    }
    if (on_read != nullptr) {
      RunAsync(std::move(on_read), absl::CancelledError("endpoint destroyed"));
    }
    if (pending_write != nullptr) {
      RunAsync(std::move(pending_write),
               absl::CancelledError("endpoint destroyed"));
    }
  }

  bool WaitForEndpointDestroyed(absl::Duration timeout = kTimeout) {
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + timeout;
    while (!endpoint_destroyed_ && !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    return endpoint_destroyed_;
  }

  bool is_endpoint_destroyed() {
    MutexLock lock(mu_);
    return endpoint_destroyed_;
  }

  bool WaitForWritten(absl::string_view needle, size_t min_count = 1) {
    auto has_matches = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
      size_t count = 0;
      size_t pos = 0;
      while ((pos = written_.find(needle, pos)) != std::string::npos) {
        if (++count >= min_count) return true;
        pos += needle.size();
      }
      return false;
    };
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + kTimeout;
    while (!has_matches() && !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    return has_matches();
  }

  std::string WaitForPingPayload() {
    constexpr absl::string_view kPingHeader(
        "\x00\x00\x08\x06\x00\x00\x00\x00\x00", 9);
    auto ping_pos = [&]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) -> size_t {
      size_t pos = written_.find(kPingHeader);
      if (pos == std::string::npos || pos + 17 > written_.size()) {
        return std::string::npos;
      }
      return pos;
    };
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + kTimeout;
    size_t pos = ping_pos();
    while (pos == std::string::npos && !cv_.WaitWithDeadline(&mu_, deadline)) {
      pos = ping_pos();
    }
    if (pos == std::string::npos) return {};
    return written_.substr(pos + 9, 8);
  }

  std::string written() {
    MutexLock lock(mu_);
    return written_;
  }

 private:
  absl::AnyInvocable<void(absl::Status)> TakePendingRead() {
    MutexLock lock(mu_);
    const absl::Time deadline = absl::Now() + kTimeout;
    while (on_read_ == nullptr && !cv_.WaitWithDeadline(&mu_, deadline)) {
    }
    EXPECT_NE(on_read_, nullptr);
    read_buffer_ = nullptr;
    return std::exchange(on_read_, nullptr);
  }

  static void RunAsync(absl::AnyInvocable<void(absl::Status)> cb,
                       absl::Status status) {
    GetDefaultEventEngine()->Run(
        [cb = std::move(cb), status = std::move(status)]() mutable {
          cb(std::move(status));
        });
  }

  Mutex mu_;
  CondVar cv_;
  bool stall_writes_ ABSL_GUARDED_BY(mu_) = false;
  bool hold_write_on_destroy_ ABSL_GUARDED_BY(mu_) = false;
  absl::AnyInvocable<void(absl::Status)> on_read_ ABSL_GUARDED_BY(mu_);
  grpc_event_engine::experimental::SliceBuffer* read_buffer_
      ABSL_GUARDED_BY(mu_) = nullptr;
  absl::AnyInvocable<void(absl::Status)> pending_write_cb_ ABSL_GUARDED_BY(mu_);
  std::string written_ ABSL_GUARDED_BY(mu_);
  bool endpoint_destroyed_ ABSL_GUARDED_BY(mu_) = false;
};

class FakeEndpoint final : public EventEngine::Endpoint {
 public:
  explicit FakeEndpoint(std::shared_ptr<FakeEndpointState> state)
      : state_(std::move(state)),
        addr_(URIToResolvedAddress("ipv4:127.0.0.1:12345").value()) {}
  ~FakeEndpoint() override { state_->OnEndpointDestroyed(); }

  bool Read(absl::AnyInvocable<void(absl::Status)> on_read,
            grpc_event_engine::experimental::SliceBuffer* buffer,
            ReadArgs /*args*/) override {
    return state_->Read(std::move(on_read), buffer);
  }
  bool Write(absl::AnyInvocable<void(absl::Status)> on_writable,
             grpc_event_engine::experimental::SliceBuffer* data,
             WriteArgs /*args*/) override {
    return state_->Write(std::move(on_writable), data);
  }
  const EventEngine::ResolvedAddress& GetPeerAddress() const override {
    return addr_;
  }
  const EventEngine::ResolvedAddress& GetLocalAddress() const override {
    return addr_;
  }
  std::shared_ptr<TelemetryInfo> GetTelemetryInfo() const override {
    return nullptr;
  }

 private:
  std::shared_ptr<FakeEndpointState> state_;
  EventEngine::ResolvedAddress addr_;
};

class Chttp2CloseTransportTest : public ::testing::Test {
 protected:
  void CreateTransport(const ChannelArgs& extra_args = ChannelArgs(),
                       bool is_client = true) {
    ExecCtx exec_ctx;
    ChannelArgs args = extra_args.SetObject(ResourceQuota::Default());
    if (args.GetObject<EventEngine>() == nullptr) {
      args = args.SetObject(GetDefaultEventEngine());
    }
    grpc_endpoint* ep =
        grpc_event_engine::experimental::grpc_event_engine_endpoint_create(
            std::make_unique<FakeEndpoint>(state_));
    transport_ = grpc_create_chttp2_transport(
        args, OrphanablePtr<grpc_endpoint>(ep), is_client);
  }

  void StartReading() {
    started_reading_ = true;
    ExecCtx exec_ctx;
    grpc_chttp2_transport_start_reading(
        transport_, nullptr,
        [this](absl::StatusOr<uint32_t> status) {
          recv_settings_status_ = status.status();
          recv_settings_notification_.Notify();
        },
        nullptr, [this]() { close_notification_.Notify(); });
  }

  void StartStalledClient(const ChannelArgs& args = ChannelArgs(),
                          bool hold_on_destroy = true) {
    state_->StallWrites(hold_on_destroy);
    CreateTransport(args);
    StartReading();
    ASSERT_TRUE(state_->WaitForPendingWrite());
  }

  RefCountedPtr<TestDisconnectWatcher> WatchDisconnect() {
    auto watcher = MakeRefCounted<TestDisconnectWatcher>();
    ExecCtx exec_ctx;
    transport_->StartWatch(watcher);
    return watcher;
  }

  struct PingResult {
    absl::Notification init_done;
    absl::Notification ack_done;
    absl::Status init_status;
    absl::Status ack_status;
  };

  void SendPing(PingResult* out) {
    ExecCtx exec_ctx;
    grpc_transport_op* op = grpc_make_transport_op(nullptr);
    op->send_ping.on_initiate = NewClosure([out](grpc_error_handle err) {
      out->init_status = std::move(err);
      out->init_done.Notify();
    });
    op->send_ping.on_ack = NewClosure([out](grpc_error_handle err) {
      out->ack_status = std::move(err);
      out->ack_done.Notify();
    });
    transport_->PerformOp(op);
  }

  void StartServerWithAcceptStream(void (*accept_fn)(void* user_data,
                                                     Transport* transport,
                                                     const void* server_data),
                                   void* user_data) {
    CreateTransport(ChannelArgs(), /*is_client=*/false);
    absl::Notification accept_configured;
    grpc_transport_op* op = grpc_make_transport_op(
        NewClosure([&accept_configured](grpc_error_handle) {
          accept_configured.Notify();
        }));
    op->set_accept_stream = true;
    op->set_accept_stream_user_data = user_data;
    op->set_accept_stream_fn = accept_fn;
    {
      ExecCtx exec_ctx;
      transport_->PerformOp(op);
    }
    ASSERT_TRUE(accept_configured.WaitForNotificationWithTimeout(kTimeout));

    StartReading();
    state_->DeliverRead(
        {absl::StrCat("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", kEmptySettings)});
    ASSERT_TRUE(
        recv_settings_notification_.WaitForNotificationWithTimeout(kTimeout));
    ASSERT_TRUE(recv_settings_status_.ok());
    state_->DeliverRead({kSettingsAck});
  }

  void Disconnect(absl::string_view message) {
    ExecCtx exec_ctx;
    transport_->DisconnectWithError(absl::UnavailableError(message));
  }

  void OrphanTransport() {
    if (transport_ != nullptr) {
      ExecCtx exec_ctx;
      std::exchange(transport_, nullptr)->Orphan();
    }
  }

  ~Chttp2CloseTransportTest() override {
    OrphanTransport();
    EXPECT_TRUE(state_->WaitForEndpointDestroyed());
    if (started_reading_) {
      EXPECT_TRUE(
          recv_settings_notification_.WaitForNotificationWithTimeout(kTimeout));
      EXPECT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));
    }
  }

  std::shared_ptr<FakeEndpointState> state_ =
      std::make_shared<FakeEndpointState>();
  Transport* transport_ = nullptr;
  bool started_reading_ = false;
  absl::Notification recv_settings_notification_;
  absl::Status recv_settings_status_;
  absl::Notification close_notification_;
};

TEST_F(Chttp2CloseTransportTest,
       ReadEofWhileWriteStallsResetsEndpointAndNotifiesDisconnectImmediately) {
  StartStalledClient();
  auto watcher = WatchDisconnect();

  state_->FailRead(absl::UnavailableError("Socket closed"));

  ASSERT_TRUE(state_->WaitForEndpointDestroyed());
  ASSERT_TRUE(watcher->notified.WaitForNotificationWithTimeout(kTimeout));
  EXPECT_EQ(watcher->status.code(), absl::StatusCode::kUnavailable);
  EXPECT_TRUE(absl::StrContains(watcher->status.ToString(), "Socket closed"));
  ASSERT_TRUE(
      recv_settings_notification_.WaitForNotificationWithTimeout(kTimeout));
  EXPECT_FALSE(recv_settings_status_.ok());
  EXPECT_FALSE(close_notification_.HasBeenNotified());

  // Late watchers and pings attached during Phase 1 settle immediately while
  // Phase 2 waits for the cancelled write to unwind.
  auto late_watcher = WatchDisconnect();
  ASSERT_TRUE(late_watcher->notified.WaitForNotificationWithTimeout(kTimeout));
  EXPECT_FALSE(late_watcher->status.ok());

  PingResult ping;
  SendPing(&ping);
  ASSERT_TRUE(ping.init_done.WaitForNotificationWithTimeout(kTimeout));
  ASSERT_TRUE(ping.ack_done.WaitForNotificationWithTimeout(kTimeout));
  EXPECT_FALSE(ping.init_status.ok());
  EXPECT_FALSE(ping.ack_status.ok());
  EXPECT_FALSE(close_notification_.HasBeenNotified());

  state_->CompletePendingWrite(absl::CancelledError("endpoint destroyed"));
  EXPECT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));
}

TEST_F(Chttp2CloseTransportTest,
       OrphanWhileWriteStallsDestroysEndpointDespiteScheduledGoaway) {
  StartStalledClient(ChannelArgs(), /*hold_on_destroy=*/false);
  Disconnect("closing");
  EXPECT_FALSE(state_->is_endpoint_destroyed());

  OrphanTransport();
  EXPECT_TRUE(state_->WaitForEndpointDestroyed());
  EXPECT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));
}

TEST_F(Chttp2CloseTransportTest,
       DisconnectWithGoawayWhileWritingFlushesGoawayBeforeEndpointReset) {
  StartStalledClient(ChannelArgs(), /*hold_on_destroy=*/false);
  Disconnect("graceful goaway msg");
  EXPECT_FALSE(state_->is_endpoint_destroyed());

  state_->CompletePendingWrite(absl::OkStatus());
  ASSERT_TRUE(state_->WaitForPendingWrite());
  EXPECT_TRUE(state_->WaitForWritten("graceful goaway msg"));
  EXPECT_NE(state_->written().find('\x07'), std::string::npos);

  state_->CompletePendingWrite(absl::OkStatus());
  EXPECT_TRUE(state_->WaitForEndpointDestroyed());
  EXPECT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));
}

TEST_F(Chttp2CloseTransportTest,
       DisconnectDuringFollowUpGoawayWriteKeepsEndpointUntilGoawayCompletes) {
  StartStalledClient(ChannelArgs().Set(GRPC_ARG_PING_TIMEOUT_MS, 60000),
                     /*hold_on_destroy=*/false);
  auto watcher = WatchDisconnect();

  absl::Notification goaway_consumed;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* goaway_op = grpc_make_transport_op(NewClosure(
        [&goaway_consumed](grpc_error_handle) { goaway_consumed.Notify(); }));
    goaway_op->goaway_error = absl::UnavailableError("follow-up goaway msg");
    transport_->PerformOp(goaway_op);
  }
  ASSERT_TRUE(goaway_consumed.WaitForNotificationWithTimeout(kTimeout));

  // Complete the initial write so GOAWAY moves from qbuf into the follow-up
  // in-flight write (outbuf), emptying qbuf while GOAWAY is still writing.
  state_->CompletePendingWrite(absl::OkStatus());
  ASSERT_TRUE(state_->WaitForPendingWrite());
  EXPECT_TRUE(state_->WaitForWritten("follow-up goaway msg"));

  absl::Notification disconnect_consumed;
  {
    ExecCtx exec_ctx;
    grpc_transport_op* disconnect_op = grpc_make_transport_op(
        NewClosure([&disconnect_consumed](grpc_error_handle) {
          disconnect_consumed.Notify();
        }));
    disconnect_op->disconnect_with_error =
        absl::UnavailableError("follow-up disconnect");
    transport_->PerformOp(disconnect_op);
  }
  ASSERT_TRUE(disconnect_consumed.WaitForNotificationWithTimeout(kTimeout));
  EXPECT_FALSE(state_->is_endpoint_destroyed());
  EXPECT_FALSE(watcher->notified.HasBeenNotified());

  state_->CompletePendingWrite(absl::OkStatus());
  EXPECT_TRUE(state_->WaitForEndpointDestroyed());
  ASSERT_TRUE(watcher->notified.WaitForNotificationWithTimeout(kTimeout));
  EXPECT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));
}

TEST_F(Chttp2CloseTransportTest,
       ReadErrorAfterScheduledGoawayDuringStalledWriteResetsEndpoint) {
  StartStalledClient(ChannelArgs().Set(GRPC_ARG_PING_TIMEOUT_MS, 60000));
  auto watcher = WatchDisconnect();
  Disconnect("graceful goaway msg");
  EXPECT_FALSE(state_->is_endpoint_destroyed());
  EXPECT_FALSE(watcher->notified.HasBeenNotified());

  // Must bypass the 5s GOAWAY flush cap immediately on read error.
  state_->FailRead(absl::UnavailableError("Socket closed"));
  ASSERT_TRUE(state_->WaitForEndpointDestroyed(absl::Seconds(2)));
  ASSERT_TRUE(watcher->notified.WaitForNotificationWithTimeout(kTimeout));

  state_->CompletePendingWrite(absl::CancelledError("endpoint destroyed"));
  EXPECT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));
}

TEST_F(Chttp2CloseTransportTest, StalledGoawayFlushResetsEndpointAfterTimeout) {
  StartStalledClient(ChannelArgs().Set(GRPC_ARG_PING_TIMEOUT_MS, 100));
  auto watcher = WatchDisconnect();
  Disconnect("graceful goaway msg");
  EXPECT_FALSE(state_->is_endpoint_destroyed());

  ASSERT_TRUE(state_->WaitForEndpointDestroyed());
  ASSERT_TRUE(watcher->notified.WaitForNotificationWithTimeout(kTimeout));

  state_->CompletePendingWrite(absl::CancelledError("endpoint destroyed"));
  EXPECT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));
}

TEST_F(Chttp2CloseTransportTest,
       FailedWriteWithScheduledGoawayResetsEndpointImmediately) {
  StartStalledClient(ChannelArgs().Set(GRPC_ARG_PING_TIMEOUT_MS, 60000));
  auto watcher = WatchDisconnect();
  Disconnect("graceful goaway msg");
  EXPECT_FALSE(state_->is_endpoint_destroyed());

  state_->CompletePendingWrite(absl::UnavailableError("write failed"));
  ASSERT_TRUE(state_->WaitForEndpointDestroyed(absl::Seconds(2)));
  ASSERT_TRUE(watcher->notified.WaitForNotificationWithTimeout(kTimeout));
}

TEST_F(Chttp2CloseTransportTest,
       MidBufferCloseStopsParsingSubsequentHeadersFrame) {
  grpc_tracer_set_enabled("http", true);
  int accept_count = 0;
  StartServerWithAcceptStream(
      [](void* user_data, Transport* transport, const void* /*server_data*/) {
        ++(*static_cast<int*>(user_data));
        grpc_chttp2_close_transport_locked(
            static_cast<grpc_chttp2_transport*>(transport),
            absl::UnavailableError("closed mid-read"));
      },
      &accept_count);

  state_->StallWrites();
  PingResult ping;
  SendPing(&ping);
  ASSERT_TRUE(ping.init_done.WaitForNotificationWithTimeout(kTimeout));
  ASSERT_TRUE(state_->WaitForPendingWrite());

  constexpr absl::string_view kHeaders1("\x00\x00\x00\x01\x05\x00\x00\x00\x01",
                                        9);
  constexpr absl::string_view kHeaders3("\x00\x00\x00\x01\x05\x00\x00\x00\x03",
                                        9);
  constexpr absl::string_view kHeaders5("\x00\x00\x00\x01\x05\x00\x00\x00\x05",
                                        9);
  state_->DeliverRead({absl::StrCat(kHeaders1, kHeaders3), kHeaders5});

  ASSERT_TRUE(state_->WaitForEndpointDestroyed());
  EXPECT_EQ(accept_count, 1);

  state_->CompletePendingWrite(absl::CancelledError("endpoint destroyed"));
  EXPECT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));
  grpc_tracer_set_enabled("http", false);
}

TEST_F(Chttp2CloseTransportTest,
       DisconnectAfterGracefulGoawayFlushesLastStreamTrailers) {
  struct StreamState {
    Transport* transport = nullptr;
    std::vector<std::max_align_t> storage;
    RefCountedPtr<Arena> arena = SimpleArenaAllocator(0)->MakeArena();
    grpc_stream_refcount refcount{};
    grpc_closure destroy_done_closure{};
    absl::Notification accepted;
    absl::Notification destroyed;
  } stream_state;

  StartServerWithAcceptStream(
      [](void* user_data, Transport* transport, const void* server_data) {
        auto* state = static_cast<StreamState*>(user_data);
        auto* fst = transport->filter_stack_transport();
        state->transport = transport;
        state->storage.resize(
            (fst->SizeOfStream() + sizeof(std::max_align_t) - 1) /
            sizeof(std::max_align_t));
        GRPC_STREAM_REF_INIT(
            &state->refcount, 1,
            [](void* arg, grpc_error_handle) {
              auto* st = static_cast<StreamState*>(arg);
              st->transport->filter_stack_transport()->DestroyStream(
                  reinterpret_cast<grpc_stream*>(st->storage.data()),
                  GRPC_CLOSURE_INIT(
                      &st->destroy_done_closure,
                      [](void* done_arg, grpc_error_handle) {
                        static_cast<absl::Notification*>(done_arg)->Notify();
                      },
                      &st->destroyed, nullptr));
            },
            state, "test_stream");
        fst->InitStream(reinterpret_cast<grpc_stream*>(state->storage.data()),
                        &state->refcount, server_data, state->arena.get());
        state->accepted.Notify();
      },
      &stream_state);

  // Open stream 1 without END_STREAM so it remains active in stream_map.
  constexpr absl::string_view kHeaders1("\x00\x00\x00\x01\x04\x00\x00\x00\x01",
                                        9);
  state_->DeliverRead({kHeaders1});
  ASSERT_TRUE(stream_state.accepted.WaitForNotificationWithTimeout(kTimeout));

  // Complete a graceful GOAWAY handshake so sent_goaway_state reaches FINAL.
  {
    ExecCtx exec_ctx;
    grpc_transport_op* goaway_op = grpc_make_transport_op(nullptr);
    goaway_op->goaway_error = absl::UnavailableError("max_age");
    transport_->PerformOp(goaway_op);
  }
  const std::string ping_payload = state_->WaitForPingPayload();
  ASSERT_EQ(ping_payload.size(), 8u);
  state_->DeliverRead({absl::StrCat(
      absl::string_view("\x00\x00\x08\x06\x01\x00\x00\x00\x00", 9),
      ping_payload)});
  ASSERT_TRUE(state_->WaitForWritten("max_age", 2));

  // Forcible disconnect must flush the status trailers before endpoint reset.
  Disconnect("max connection age");
  EXPECT_TRUE(state_->WaitForWritten("max connection age"));
  ASSERT_TRUE(state_->WaitForEndpointDestroyed());
  ASSERT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));

  {
    ExecCtx exec_ctx;
#ifndef NDEBUG
    grpc_stream_unref(&stream_state.refcount, "test_stream");
#else
    grpc_stream_unref(&stream_state.refcount);
#endif
  }
  ASSERT_TRUE(stream_state.destroyed.WaitForNotificationWithTimeout(kTimeout));
}

TEST_F(Chttp2CloseTransportTest,
       UnwindingStalledPingWriteAfterCloseDoesNotPinTransport) {
  auto custom_ee = grpc_event_engine::experimental::CreateEventEngine();
  std::weak_ptr<EventEngine> weak_ee = custom_ee;
  CreateTransport(ChannelArgs()
                      .Set(GRPC_ARG_PING_TIMEOUT_MS, 60000)
                      .SetObject(std::move(custom_ee)));
  StartReading();
  state_->DeliverRead({kEmptySettings});
  ASSERT_TRUE(
      recv_settings_notification_.WaitForNotificationWithTimeout(kTimeout));
  ASSERT_TRUE(recv_settings_status_.ok());
  ASSERT_TRUE(state_->WaitForWritten(kSettingsAck));

  state_->StallWrites();
  PingResult ping;
  SendPing(&ping);
  ASSERT_TRUE(ping.init_done.WaitForNotificationWithTimeout(kTimeout));
  ASSERT_TRUE(ping.init_status.ok());
  ASSERT_TRUE(state_->WaitForPendingWrite());

  state_->FailRead(absl::UnavailableError("Socket closed"));
  ASSERT_TRUE(state_->WaitForEndpointDestroyed());
  ASSERT_TRUE(ping.ack_done.WaitForNotificationWithTimeout(kTimeout));
  EXPECT_FALSE(ping.ack_status.ok());

  OrphanTransport();
  state_->CompletePendingWrite(absl::CancelledError("endpoint destroyed"));
  ASSERT_TRUE(close_notification_.WaitForNotificationWithTimeout(kTimeout));

  const absl::Time deadline = absl::Now() + kTimeout;
  while (!weak_ee.expired() && absl::Now() < deadline) {
    absl::SleepFor(absl::Milliseconds(10));
  }
  EXPECT_TRUE(weak_ee.expired());
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}

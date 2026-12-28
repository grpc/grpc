//
//
// Copyright 2017 gRPC authors.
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

#include <grpc/credentials.h>
#include <grpc/grpc.h>
#include <grpc/grpc_security.h>
#include <grpc/impl/channel_arg_names.h>
#include <grpc/slice.h>
#include <grpc/slice_buffer.h>
#include <grpc/support/alloc.h>
#include <grpc/support/atm.h>
#include <grpc/support/sync.h>
#include <grpc/support/time.h>
#include <inttypes.h>

#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "src/core/config/core_configuration.h"
#include "src/core/ext/transport/chttp2/transport/chttp2_transport.h"
#include "src/core/ext/transport/chttp2/transport/frame_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings_manager.h"
#include "src/core/ext/transport/chttp2/transport/internal.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/channel/channel_args_preconditioning.h"
#include "src/core/lib/event_engine/channel_args_endpoint_config.h"
#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/event_engine/resolved_address_internal.h"
#include "src/core/lib/event_engine/shim.h"
#include "src/core/lib/event_engine/utils.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/combiner.h"
#include "src/core/lib/iomgr/endpoint.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/iomgr/iomgr_fwd.h"
#include "src/core/lib/iomgr/pollset.h"
#include "src/core/lib/iomgr/pollset_set.h"
#include "src/core/lib/iomgr/tcp_client.h"
#include "src/core/lib/resource_quota/api.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/notification.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/status_helper.h"
#include "src/core/util/sync.h"
#include "src/core/util/time.h"
#include "test/core/test_util/port.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace test {
namespace {

// A gRPC server, running in its own thread.
class ServerThread {
 public:
  explicit ServerThread(const char* address) : address_(address) {}

  void Start() {
    // Start server with 1-second handshake timeout.
    grpc_arg a[2];
    a[0].type = GRPC_ARG_INTEGER;
    a[0].key = const_cast<char*>(GRPC_ARG_SERVER_HANDSHAKE_TIMEOUT_MS);
    a[0].value.integer = 1000;
    a[1].key = const_cast<char*>(GRPC_ARG_RESOURCE_QUOTA);
    a[1].type = GRPC_ARG_POINTER;
    a[1].value.pointer.p = grpc_resource_quota_create("test");
    a[1].value.pointer.vtable = grpc_resource_quota_arg_vtable();
    grpc_channel_args args = {2, a};
    server_ = grpc_server_create(&args, nullptr);
    grpc_server_credentials* server_creds =
        grpc_insecure_server_credentials_create();
    ASSERT_TRUE(grpc_server_add_http2_port(server_, address_, server_creds));
    grpc_server_credentials_release(server_creds);
    cq_ = grpc_completion_queue_create_for_next(nullptr);
    grpc_server_register_completion_queue(server_, cq_, nullptr);
    grpc_server_start(server_);
    thread_ =
        std::make_unique<std::thread>(std::bind(&ServerThread::Serve, this));
    grpc_resource_quota_unref(
        static_cast<grpc_resource_quota*>(a[1].value.pointer.p));
  }

  void Shutdown() {
    grpc_completion_queue* shutdown_cq =
        grpc_completion_queue_create_for_pluck(nullptr);
    grpc_server_shutdown_and_notify(server_, shutdown_cq, nullptr);
    GRPC_CHECK(grpc_completion_queue_pluck(shutdown_cq, nullptr,
                                           grpc_timeout_seconds_to_deadline(1),
                                           nullptr)
                   .type == GRPC_OP_COMPLETE);
    grpc_completion_queue_destroy(shutdown_cq);
    grpc_server_destroy(server_);
    grpc_completion_queue_destroy(cq_);
    thread_->join();
  }

 private:
  void Serve() {
    // The completion queue should not return anything other than shutdown.
    grpc_event ev = grpc_completion_queue_next(
        cq_, gpr_inf_future(GPR_CLOCK_MONOTONIC), nullptr);
    ASSERT_EQ(GRPC_QUEUE_SHUTDOWN, ev.type);
  }

  const char* address_;  // Do not own.
  grpc_server* server_ = nullptr;
  grpc_completion_queue* cq_ = nullptr;
  std::unique_ptr<std::thread> thread_;
};

// A TCP client that connects to the server, reads data until the server
// closes, and then terminates.
class Client {
 public:
  explicit Client(const char* server_address)
      : server_address_(server_address) {}

  void Connect() {
    ExecCtx exec_ctx;
    grpc_resolved_address addr;
    auto resolver =
        grpc_event_engine::experimental::GetDefaultEventEngine()
            ->GetDNSResolver(grpc_event_engine::experimental::EventEngine::
                                 DNSResolver::ResolverOptions());
    ASSERT_TRUE(resolver.ok())
        << "Could not create resolver: " << resolver.status();
    auto addresses = grpc_event_engine::experimental::LookupHostnameBlocking(
        resolver->get(), server_address_, "80");
    ASSERT_TRUE(addresses.ok())
        << "Hostname lookup failed: " << addresses.status();
    ASSERT_GE(addresses->size(), 1)
        << "Found zero hostnames for " << server_address_ << ":80";
    addr = grpc_event_engine::experimental::CreateGRPCResolvedAddress(
        addresses->at(0));
    pollset_ = static_cast<grpc_pollset*>(gpr_zalloc(grpc_pollset_size()));
    grpc_pollset_init(pollset_, &mu_);
    grpc_pollset_set* pollset_set = grpc_pollset_set_create();
    grpc_pollset_set_add_pollset(pollset_set, pollset_);
    EventState state;
    auto args = CoreConfiguration::Get()
                    .channel_args_preconditioning()
                    .PreconditionChannelArgs(nullptr);
    grpc_tcp_client_connect(
        state.closure(), &endpoint_, pollset_set,
        grpc_event_engine::experimental::ChannelArgsEndpointConfig(args), &addr,
        Timestamp::Now() + Duration::Seconds(1));
    ASSERT_TRUE(PollUntilDone(&state, Timestamp::InfFuture()));
    ASSERT_EQ(absl::OkStatus(), state.error());
    grpc_pollset_set_destroy(pollset_set);
    grpc_endpoint_add_to_pollset(endpoint_, pollset_);
  }

  // Reads until an error is returned.
  // Returns true if an error was encountered before the deadline.
  bool ReadUntilError() {
    ExecCtx exec_ctx;
    grpc_slice_buffer read_buffer;
    grpc_slice_buffer_init(&read_buffer);
    bool retval = true;
    // Use a deadline of 3 seconds, which is a lot more than we should
    // need for a 1-second timeout, but this helps avoid flakes.
    Timestamp deadline = Timestamp::Now() + Duration::Seconds(3);
    while (true) {
      EventState state;
      grpc_endpoint_read(endpoint_, &read_buffer, state.closure(),
                         /*urgent=*/true, /*min_progress_size=*/1);
      if (!PollUntilDone(&state, deadline)) {
        retval = false;
        break;
      }
      if (state.error() != absl::OkStatus()) break;
      LOG(INFO) << "client read " << read_buffer.length << " bytes";
      grpc_slice_buffer_reset_and_unref(&read_buffer);
    }
    grpc_endpoint_destroy(endpoint_);
    endpoint_ = nullptr;
    grpc_slice_buffer_destroy(&read_buffer);
    return retval;
  }

  void Shutdown() {
    ExecCtx exec_ctx;
    if (endpoint_ != nullptr) grpc_endpoint_destroy(endpoint_);
    grpc_pollset_shutdown(pollset_,
                          GRPC_CLOSURE_CREATE(&Client::PollsetDestroy, pollset_,
                                              grpc_schedule_on_exec_ctx));
  }

 private:
  // State used to wait for an I/O event.
  class EventState {
   public:
    EventState() {
      GRPC_CLOSURE_INIT(&closure_, &EventState::OnEventDone, this,
                        grpc_schedule_on_exec_ctx);
    }

    ~EventState() {}

    grpc_closure* closure() { return &closure_; }

    bool done() const { return gpr_atm_acq_load(&done_atm_) != 0; }

    // Caller does NOT take ownership of the error.
    grpc_error_handle error() const { return error_; }

   private:
    static void OnEventDone(void* arg, grpc_error_handle error) {
      LOG(INFO) << "OnEventDone(): " << StatusToString(error);
      EventState* state = static_cast<EventState*>(arg);
      state->error_ = error;
      gpr_atm_rel_store(&state->done_atm_, 1);
    }

    grpc_closure closure_;
    gpr_atm done_atm_ = 0;
    grpc_error_handle error_;
  };

  // Returns true if done, or false if deadline exceeded.
  bool PollUntilDone(EventState* state, Timestamp deadline) {
    while (true) {
      grpc_pollset_worker* worker = nullptr;
      gpr_mu_lock(mu_);
      GRPC_LOG_IF_ERROR(
          "grpc_pollset_work",
          grpc_pollset_work(pollset_, &worker,
                            Timestamp::Now() + Duration::Milliseconds(100)));
      // Flushes any work scheduled before or during polling.
      ExecCtx::Get()->Flush();
      gpr_mu_unlock(mu_);
      if (state != nullptr && state->done()) return true;
      if (Timestamp::Now() >= deadline) return false;
    }
  }

  static void PollsetDestroy(void* arg, grpc_error_handle /*error*/) {
    grpc_pollset* pollset = static_cast<grpc_pollset*>(arg);
    grpc_pollset_destroy(pollset);
    gpr_free(pollset);
  }

  const char* server_address_;  // Do not own.
  grpc_endpoint* endpoint_;
  gpr_mu* mu_;
  grpc_pollset* pollset_;
};

TEST(SettingsTimeout, Basic) {
  // Construct server address string.
  const int server_port = grpc_pick_unused_port_or_die();
  std::string server_address_string = absl::StrCat("localhost:", server_port);
  // Start server.
  LOG(INFO) << "starting server on " << server_address_string;
  ServerThread server_thread(server_address_string.c_str());
  server_thread.Start();
  // Create client and connect to server.
  LOG(INFO) << "starting client connect";
  Client client(server_address_string.c_str());
  client.Connect();
  // Client read.  Should fail due to server dropping connection.
  LOG(INFO) << "starting client read";
  EXPECT_TRUE(client.ReadUntilError());
  // Shut down client.
  LOG(INFO) << "shutting down client";
  client.Shutdown();
  // Shut down server.
  LOG(INFO) << "shutting down server";
  server_thread.Shutdown();
  // Clean up.
}

struct FakeEndpointState {
  Mutex mu;
  bool hold_first_write = false;
  bool write_held = false;
  bool read_notified = false;
  bool destroyed = false;
  grpc_closure* held_write_cb = nullptr;
  grpc_closure* pending_read_cb = nullptr;
  std::string written_bytes;
  Notification read_started;
  Notification write_started;

  void ReleaseHeldWrite() {
    grpc_closure* cb = nullptr;
    {
      MutexLock lock(mu);
      cb = std::exchange(held_write_cb, nullptr);
    }
    if (cb != nullptr) {
      ExecCtx exec_ctx;
      ExecCtx::Run(DEBUG_LOCATION, cb, absl::OkStatus());
    }
  }

  std::string GetWrittenBytes() {
    MutexLock lock(mu);
    return written_bytes;
  }
};

struct FakeEndpoint {
  grpc_endpoint base;
  std::shared_ptr<FakeEndpointState> state;

  static void Read(grpc_endpoint* ep, grpc_slice_buffer* /*slices*/,
                   grpc_closure* cb, bool /*urgent*/,
                   int /*min_progress_size*/) {
    auto* self = reinterpret_cast<FakeEndpoint*>(ep);
    bool destroyed = false;
    {
      MutexLock lock(self->state->mu);
      destroyed = self->state->destroyed;
      if (!destroyed) {
        self->state->pending_read_cb = cb;
        if (!self->state->read_notified) {
          self->state->read_notified = true;
          self->state->read_started.Notify();
        }
      }
    }
    if (destroyed) {
      ExecCtx::Run(DEBUG_LOCATION, cb, absl::UnavailableError("destroyed"));
    }
  }

  static void Write(
      grpc_endpoint* ep, grpc_slice_buffer* slices, grpc_closure* cb,
      grpc_event_engine::experimental::EventEngine::Endpoint::WriteArgs) {
    auto* self = reinterpret_cast<FakeEndpoint*>(ep);
    bool hold = false;
    bool destroyed = false;
    {
      MutexLock lock(self->state->mu);
      for (size_t i = 0; i < slices->count; ++i) {
        self->state->written_bytes.append(
            reinterpret_cast<const char*>(
                GRPC_SLICE_START_PTR(slices->slices[i])),
            GRPC_SLICE_LENGTH(slices->slices[i]));
      }
      destroyed = self->state->destroyed;
      if (!destroyed && self->state->hold_first_write &&
          !self->state->write_held) {
        self->state->write_held = true;
        self->state->held_write_cb = cb;
        hold = true;
        self->state->write_started.Notify();
      }
    }
    if (!hold) {
      ExecCtx::Run(
          DEBUG_LOCATION, cb,
          destroyed ? absl::UnavailableError("destroyed") : absl::OkStatus());
    }
  }

  static void AddToPollset(grpc_endpoint*, grpc_pollset*) {}
  static void AddToPollsetSet(grpc_endpoint*, grpc_pollset_set*) {}
  static void DeleteFromPollsetSet(grpc_endpoint*, grpc_pollset_set*) {}

  static void Destroy(grpc_endpoint* ep) {
    auto* self = reinterpret_cast<FakeEndpoint*>(ep);
    grpc_closure* read_cb = nullptr;
    grpc_closure* write_cb = nullptr;
    {
      MutexLock lock(self->state->mu);
      self->state->destroyed = true;
      read_cb = std::exchange(self->state->pending_read_cb, nullptr);
      write_cb = std::exchange(self->state->held_write_cb, nullptr);
    }
    if (read_cb != nullptr) {
      ExecCtx::Run(DEBUG_LOCATION, read_cb,
                   absl::UnavailableError("destroyed"));
    }
    if (write_cb != nullptr) {
      ExecCtx::Run(DEBUG_LOCATION, write_cb,
                   absl::UnavailableError("destroyed"));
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
      std::shared_ptr<FakeEndpointState> state) {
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
    ep->state = std::move(state);
    return OrphanablePtr<grpc_endpoint>(&ep->base);
  }
};

class DisconnectWatcher : public Transport::StateWatcher {
 public:
  void OnDisconnect(absl::Status status, DisconnectInfo) override {
    {
      MutexLock lock(mu_);
      disconnect_status_ = std::move(status);
    }
    disconnected_.Notify();
  }
  void OnPeerMaxConcurrentStreamsUpdate(
      uint32_t,
      std::unique_ptr<MaxConcurrentStreamsUpdateDoneHandle>) override {}
  grpc_pollset_set* interested_parties() const override { return nullptr; }

  absl::Status WaitForDisconnect() {
    disconnected_.WaitForNotification();
    MutexLock lock(mu_);
    return disconnect_status_;
  }

 private:
  Mutex mu_;
  absl::Status disconnect_status_;
  Notification disconnected_;
};

ChannelArgs MakeHandshakeTransportArgs(Timestamp sent_time,
                                       int settings_timeout_ms = 100) {
  Http2SettingsManager handshake_settings;
  GRPC_CHECK(handshake_settings.MaybeSendUpdate().has_value());
  return ChannelArgs()
      .SetObject(ResourceQuota::Default())
      .SetObject(grpc_event_engine::experimental::GetDefaultEventEngine())
      .Set(GRPC_ARG_HTTP2_BDP_PROBE, false)
      .Set(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 1000)
      .Set("grpc.http2.settings_timeout", settings_timeout_ms)
      .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
          handshake_settings, sent_time));
}

TEST(SettingsTimeout, HandshakeBufferedSettingsAckAfterForceOffload) {
  // Verifies that when read_action_parse_loop_locked returns early via
  // ForceOffload (e.g., RST_STREAM followed by SETTINGS ACK in read_buffer)
  // and remaining <= 0 at start_reading, settings_timeout_locked does not fire
  // before the buffered SETTINGS ACK is parsed.
  auto ep_state = std::make_shared<FakeEndpointState>();
  const Timestamp expired_sent_time = Timestamp::Now() - Duration::Seconds(5);
  OrphanablePtr<Transport> transport;
  Notification closed;
  {
    ExecCtx exec_ctx;
    transport = OrphanablePtr<Transport>(grpc_create_chttp2_transport(
        MakeHandshakeTransportArgs(expired_sent_time),
        FakeEndpoint::Create(ep_state), /*is_client=*/false));
    grpc_slice_buffer read_buf;
    grpc_slice_buffer_init(&read_buf);
    // RST_STREAM on stream 1 triggers ForceOffload before the next frame,
    // followed immediately by SETTINGS ACK in the same read_buffer slice.
    constexpr char kRstThenSettingsAck[] =
        "\x00\x00\x04\x03\x00\x00\x00\x00\x01\x00\x00\x00\x00"
        "\x00\x00\x00\x04\x01\x00\x00\x00\x00";
    grpc_slice_buffer_add(
        &read_buf, grpc_slice_from_copied_buffer(
                       kRstThenSettingsAck, sizeof(kRstThenSettingsAck) - 1));
    grpc_chttp2_transport_start_reading(
        transport.get(), &read_buf,
        /*notify_on_receive_settings=*/nullptr,
        /*interested_parties_until_recv_settings=*/nullptr,
        /*notify_on_close=*/[&closed]() { closed.Notify(); },
        expired_sent_time);
    grpc_slice_buffer_destroy(&read_buf);
  }
  // Endpoint::Read is only called after all buffered slices (including the
  // SETTINGS ACK after ForceOffload) have been parsed without timing out.
  ep_state->read_started.WaitForNotification();
  EXPECT_FALSE(closed.HasBeenNotified());
  EXPECT_THAT(ep_state->GetWrittenBytes(),
              ::testing::Not(::testing::HasSubstr("settings_timeout")));

  // Clean up by orphaning the transport.
  {
    ExecCtx exec_ctx;
    transport.reset();
  }
  closed.WaitForNotification();
}

TEST(SettingsTimeout, HandshakeBufferedInvalidFrameDuringDelayedClose) {
  // Verifies that when a buffered invalid frame triggers delayed close while
  // write_state != IDLE (leaving closed_with_error OK until writes finish) and
  // remaining <= 0, start_reading does not fire a spurious settings timeout or
  // send a second GOAWAY(SETTINGS_TIMEOUT).
  auto ep_state = std::make_shared<FakeEndpointState>();
  ep_state->hold_first_write = true;
  const Timestamp expired_sent_time = Timestamp::Now() - Duration::Seconds(5);
  auto watcher = MakeRefCounted<DisconnectWatcher>();
  OrphanablePtr<Transport> transport;
  Notification closed;
  {
    ExecCtx exec_ctx;
    transport = OrphanablePtr<Transport>(grpc_create_chttp2_transport(
        MakeHandshakeTransportArgs(expired_sent_time),
        FakeEndpoint::Create(ep_state), /*is_client=*/false));
    transport->StartWatch(watcher);
  }
  // Wait for constructor INITIAL_WRITE to be in flight so write_state != IDLE.
  ep_state->write_started.WaitForNotification();
  {
    ExecCtx exec_ctx;
    grpc_slice_buffer read_buf;
    grpc_slice_buffer_init(&read_buf);
    // Invalid SETTINGS frame (MAX_FRAME_SIZE = 0 -> PROTOCOL_ERROR) triggers
    // delayed close while the initial write is in flight.
    constexpr char kInvalidSettings[] =
        "\x00\x00\x06\x04\x00\x00\x00\x00\x00\x00\x05\x00\x00\x00\x00";
    grpc_slice_buffer_add(
        &read_buf, grpc_slice_from_copied_buffer(kInvalidSettings,
                                                 sizeof(kInvalidSettings) - 1));
    grpc_chttp2_transport_start_reading(
        transport.get(), &read_buf,
        /*notify_on_receive_settings=*/nullptr,
        /*interested_parties_until_recv_settings=*/nullptr,
        /*notify_on_close=*/[&closed]() { closed.Notify(); },
        expired_sent_time);
    grpc_slice_buffer_destroy(&read_buf);
  }
  // Release the held write so delayed close completes.
  ep_state->ReleaseHeldWrite();
  absl::Status disconnect_status = watcher->WaitForDisconnect();
  closed.WaitForNotification();
  EXPECT_THAT(disconnect_status.ToString(),
              ::testing::Not(::testing::HasSubstr("settings timeout")));
  EXPECT_THAT(ep_state->GetWrittenBytes(),
              ::testing::Not(::testing::HasSubstr("settings_timeout")));
  {
    ExecCtx exec_ctx;
    transport.reset();
  }
}

TEST(SettingsTimeout, HandshakeExpiredTimeoutWithoutBufferedAck) {
  // Verifies that when remaining <= 0 and no SETTINGS ACK was buffered, the
  // transport still closes with settings_timeout after parsing completes.
  auto ep_state = std::make_shared<FakeEndpointState>();
  const Timestamp expired_sent_time = Timestamp::Now() - Duration::Seconds(5);
  auto watcher = MakeRefCounted<DisconnectWatcher>();
  OrphanablePtr<Transport> transport;
  Notification closed;
  {
    ExecCtx exec_ctx;
    transport = OrphanablePtr<Transport>(grpc_create_chttp2_transport(
        MakeHandshakeTransportArgs(expired_sent_time),
        FakeEndpoint::Create(ep_state), /*is_client=*/false));
    transport->StartWatch(watcher);
    grpc_chttp2_transport_start_reading(
        transport.get(), nullptr,
        /*notify_on_receive_settings=*/nullptr,
        /*interested_parties_until_recv_settings=*/nullptr,
        /*notify_on_close=*/[&closed]() { closed.Notify(); },
        expired_sent_time);
  }
  absl::Status disconnect_status = watcher->WaitForDisconnect();
  closed.WaitForNotification();
  EXPECT_THAT(disconnect_status.ToString(),
              ::testing::HasSubstr("settings timeout"));
  EXPECT_THAT(ep_state->GetWrittenBytes(),
              ::testing::HasSubstr("settings_timeout"));
  {
    ExecCtx exec_ctx;
    transport.reset();
  }
}

// Must match DEFAULT_MAX_PENDING_INDUCED_FRAMES in chttp2_transport.cc.
constexpr size_t kDefaultMaxPendingInducedFrames = 10000;

std::string MakeRepeatedEmptySettingsFrames(size_t count) {
  constexpr absl::string_view kEmptySettings(
      "\x00\x00\x00\x04\x00\x00\x00\x00\x00", 9);
  std::string out;
  out.reserve(count * kEmptySettings.size());
  for (size_t i = 0; i < count; ++i) {
    out.append(kEmptySettings.data(), kEmptySettings.size());
  }
  return out;
}

TEST(SettingsTimeout,
     HandshakeBufferedSettingsAckAfterMemoryOptimization02EarlyBreak) {
  // Verifies that when memory_optimization_02 breaks out of the parse loop
  // early after hitting DEFAULT_MAX_PENDING_INDUCED_FRAMES on slice 0 with a
  // non-expired handshake settings timeout, settings_ack_watchdog is armed
  // cleanly and then cancelled once writes drain and slice 1's buffered
  // SETTINGS ACK is parsed.
  if (!IsMemoryOptimization02Enabled()) {
    GTEST_SKIP() << "memory_optimization_02 cannot be enabled in this build";
  }
  auto ep_state = std::make_shared<FakeEndpointState>();
  const Timestamp sent_time = Timestamp::Now();
  OrphanablePtr<Transport> transport;
  Notification closed;
  {
    ExecCtx exec_ctx;
    transport = OrphanablePtr<Transport>(grpc_create_chttp2_transport(
        MakeHandshakeTransportArgs(
            sent_time,
            /*settings_timeout_ms=*/5000 * grpc_test_slowdown_factor()),
        FakeEndpoint::Create(ep_state), /*is_client=*/false));
    grpc_slice_buffer read_buf;
    grpc_slice_buffer_init(&read_buf);
    std::string burst =
        MakeRepeatedEmptySettingsFrames(kDefaultMaxPendingInducedFrames);
    grpc_slice_buffer_add(
        &read_buf, grpc_slice_from_copied_buffer(burst.data(), burst.size()));
    constexpr char kSettingsAck[] = "\x00\x00\x00\x04\x01\x00\x00\x00\x00";
    grpc_slice_buffer_add(
        &read_buf,
        grpc_slice_from_copied_buffer(kSettingsAck, sizeof(kSettingsAck) - 1));
    grpc_chttp2_transport_start_reading(
        transport.get(), &read_buf,
        /*notify_on_receive_settings=*/nullptr,
        /*interested_parties_until_recv_settings=*/nullptr,
        /*notify_on_close=*/[&closed]() { closed.Notify(); }, sent_time);
    grpc_slice_buffer_destroy(&read_buf);
  }
  ep_state->read_started.WaitForNotification();
  EXPECT_FALSE(closed.HasBeenNotified());
  EXPECT_THAT(ep_state->GetWrittenBytes(),
              ::testing::Not(::testing::HasSubstr("settings_timeout")));
  {
    ExecCtx exec_ctx;
    transport.reset();
  }
  closed.WaitForNotification();
}

TEST(SettingsTimeout,
     HandshakeTimeoutFiresDuringWriteStallAfterMemoryOptimization02EarlyBreak) {
  // Verifies that when memory_optimization_02 breaks out of the parse loop
  // early on slice 0 while a write is stalled (leaving reading paused with
  // unparsed slices still in read_buffer), settings_ack_watchdog is still
  // armed and closes the transport with settings_timeout even while writes
  // remain stalled.
  if (!IsMemoryOptimization02Enabled()) {
    GTEST_SKIP() << "memory_optimization_02 cannot be enabled in this build";
  }
  for (bool is_client : {false, true}) {
    SCOPED_TRACE(is_client ? "client" : "server");
    auto ep_state = std::make_shared<FakeEndpointState>();
    ep_state->hold_first_write = true;
    auto watcher = MakeRefCounted<DisconnectWatcher>();
    OrphanablePtr<Transport> transport;
    Notification closed;
    {
      ExecCtx exec_ctx;
      transport = OrphanablePtr<Transport>(grpc_create_chttp2_transport(
          MakeHandshakeTransportArgs(Timestamp::Now(),
                                     /*settings_timeout_ms=*/100),
          FakeEndpoint::Create(ep_state), is_client));
      transport->StartWatch(watcher);
    }
    // Wait for constructor INITIAL_WRITE to be in flight so write_state != IDLE
    // and reading stays paused after the early break.
    ep_state->write_started.WaitForNotification();
    {
      ExecCtx exec_ctx;
      const Timestamp sent_time = Timestamp::Now();
      grpc_slice_buffer read_buf;
      grpc_slice_buffer_init(&read_buf);
      std::string burst =
          MakeRepeatedEmptySettingsFrames(kDefaultMaxPendingInducedFrames);
      grpc_slice_buffer_add(
          &read_buf, grpc_slice_from_copied_buffer(burst.data(), burst.size()));
      std::string trailing = MakeRepeatedEmptySettingsFrames(1);
      grpc_slice_buffer_add(&read_buf, grpc_slice_from_copied_buffer(
                                           trailing.data(), trailing.size()));
      grpc_chttp2_transport_start_reading(
          transport.get(), &read_buf,
          /*notify_on_receive_settings=*/nullptr,
          /*interested_parties_until_recv_settings=*/nullptr,
          /*notify_on_close=*/[&closed]() { closed.Notify(); }, sent_time);
      grpc_slice_buffer_destroy(&read_buf);
    }

    auto* t = reinterpret_cast<grpc_chttp2_transport*>(transport.get());
    bool checked_initial_pause = false;
    bool closing = false;
    const Timestamp deadline =
        Timestamp::Now() + Duration::Seconds(5) * grpc_test_slowdown_factor();
    while (!closing && Timestamp::Now() < deadline) {
      Notification checked;
      bool paused = false;
      size_t remaining_slices = 0;
      {
        ExecCtx exec_ctx;
        t->combiner->Run(
            NewClosure([t, &checked, &closing, &paused,
                        &remaining_slices](grpc_error_handle) {
              closing = !t->close_transport_on_writes_finished.ok() ||
                        !t->closed_with_error.ok();
              paused = t->reading_paused_on_pending_induced_frames;
              remaining_slices = t->read_buffer.count;
              checked.Notify();
            }),
            absl::OkStatus());
      }
      checked.WaitForNotification();
      if (!checked_initial_pause) {
        checked_initial_pause = true;
        EXPECT_EQ(remaining_slices, 1u);
        if (!closing) EXPECT_TRUE(paused);
      }
      if (!closing) {
        gpr_sleep_until(grpc_timeout_milliseconds_to_deadline(10));
      }
    }
    ASSERT_TRUE(closing)
        << "settings_ack_watchdog did not fire during write stall";

    // Release the held write so delayed close completes.
    ep_state->ReleaseHeldWrite();
    absl::Status disconnect_status = watcher->WaitForDisconnect();
    closed.WaitForNotification();
    EXPECT_THAT(disconnect_status.ToString(),
                ::testing::HasSubstr("settings timeout"));
    EXPECT_THAT(ep_state->GetWrittenBytes(),
                ::testing::HasSubstr("settings_timeout"));
    {
      ExecCtx exec_ctx;
      transport.reset();
    }
  }
}

TEST(SettingsTimeout,
     HandshakeExpiredTimeoutAfterMemoryOptimization02EarlyBreakWithoutAck) {
  // Verifies that when memory_optimization_02 breaks early on slice 0 and no
  // SETTINGS ACK was parsed in slice 0, an already-expired handshake settings
  // timeout fires immediately without waiting for remaining buffered slices.
  if (!IsMemoryOptimization02Enabled()) {
    GTEST_SKIP() << "memory_optimization_02 cannot be enabled in this build";
  }
  auto ep_state = std::make_shared<FakeEndpointState>();
  const Timestamp expired_sent_time = Timestamp::Now() - Duration::Seconds(5);
  auto watcher = MakeRefCounted<DisconnectWatcher>();
  OrphanablePtr<Transport> transport;
  Notification closed;
  {
    ExecCtx exec_ctx;
    transport = OrphanablePtr<Transport>(grpc_create_chttp2_transport(
        MakeHandshakeTransportArgs(expired_sent_time),
        FakeEndpoint::Create(ep_state), /*is_client=*/false));
    transport->StartWatch(watcher);
    grpc_slice_buffer read_buf;
    grpc_slice_buffer_init(&read_buf);
    std::string burst =
        MakeRepeatedEmptySettingsFrames(kDefaultMaxPendingInducedFrames);
    grpc_slice_buffer_add(
        &read_buf, grpc_slice_from_copied_buffer(burst.data(), burst.size()));
    std::string trailing = MakeRepeatedEmptySettingsFrames(1);
    grpc_slice_buffer_add(&read_buf, grpc_slice_from_copied_buffer(
                                         trailing.data(), trailing.size()));
    grpc_chttp2_transport_start_reading(
        transport.get(), &read_buf,
        /*notify_on_receive_settings=*/nullptr,
        /*interested_parties_until_recv_settings=*/nullptr,
        /*notify_on_close=*/[&closed]() { closed.Notify(); },
        expired_sent_time);
    grpc_slice_buffer_destroy(&read_buf);
  }
  absl::Status disconnect_status = watcher->WaitForDisconnect();
  closed.WaitForNotification();
  EXPECT_THAT(disconnect_status.ToString(),
              ::testing::HasSubstr("settings timeout"));
  EXPECT_THAT(ep_state->GetWrittenBytes(),
              ::testing::HasSubstr("settings_timeout"));
  {
    ExecCtx exec_ctx;
    transport.reset();
  }
}

TEST(SettingsTimeout,
     HandshakeAckInFirstSliceBeforeMemoryOptimization02EarlyBreak) {
  // Verifies that when slice 0 contains the handshake SETTINGS ACK followed by
  // DEFAULT_MAX_PENDING_INDUCED_FRAMES induced frames (triggering early break),
  // parsing clears handshake_settings_sent_time so draining slice 1 does not
  // fire a spurious settings timeout.
  if (!IsMemoryOptimization02Enabled()) {
    GTEST_SKIP() << "memory_optimization_02 cannot be enabled in this build";
  }
  auto ep_state = std::make_shared<FakeEndpointState>();
  const Timestamp expired_sent_time = Timestamp::Now() - Duration::Seconds(5);
  OrphanablePtr<Transport> transport;
  Notification closed;
  {
    ExecCtx exec_ctx;
    transport = OrphanablePtr<Transport>(grpc_create_chttp2_transport(
        MakeHandshakeTransportArgs(expired_sent_time),
        FakeEndpoint::Create(ep_state), /*is_client=*/false));
    grpc_slice_buffer read_buf;
    grpc_slice_buffer_init(&read_buf);
    std::string first_slice("\x00\x00\x00\x04\x01\x00\x00\x00\x00", 9);
    first_slice.append(
        MakeRepeatedEmptySettingsFrames(kDefaultMaxPendingInducedFrames));
    grpc_slice_buffer_add(
        &read_buf,
        grpc_slice_from_copied_buffer(first_slice.data(), first_slice.size()));
    std::string trailing = MakeRepeatedEmptySettingsFrames(1);
    grpc_slice_buffer_add(&read_buf, grpc_slice_from_copied_buffer(
                                         trailing.data(), trailing.size()));
    grpc_chttp2_transport_start_reading(
        transport.get(), &read_buf,
        /*notify_on_receive_settings=*/nullptr,
        /*interested_parties_until_recv_settings=*/nullptr,
        /*notify_on_close=*/[&closed]() { closed.Notify(); },
        expired_sent_time);
    grpc_slice_buffer_destroy(&read_buf);
  }
  ep_state->read_started.WaitForNotification();
  EXPECT_FALSE(closed.HasBeenNotified());
  EXPECT_THAT(ep_state->GetWrittenBytes(),
              ::testing::Not(::testing::HasSubstr("settings_timeout")));
  {
    ExecCtx exec_ctx;
    transport.reset();
  }
  closed.WaitForNotification();
}

TEST(SettingsTimeout,
     HandshakeInitialWindowSizeZeroDoesNotPolluteInitialWindowUpdate) {
  // Verifies that applying peer handshake settings with INITIAL_WINDOW_SIZE=0
  // leaves t->initial_window_update at 0 so a subsequent peer SETTINGS frame
  // raising INITIAL_WINDOW_SIZE (e.g. to 16384) produces a positive delta.
  for (bool is_client : {false, true}) {
    SCOPED_TRACE(is_client ? "client" : "server");
    Http2SettingsManager handshake_settings;
    ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
    ASSERT_EQ(handshake_settings.ApplyIncomingSettings(
                  {{Http2Settings::kInitialWindowSizeWireId, 0}}),
              http2::Http2ErrorCode::kNoError);

    ChannelArgs args =
        ChannelArgs()
            .SetObject(ResourceQuota::Default())
            .SetObject(grpc_event_engine::experimental::GetDefaultEventEngine())
            .Set(GRPC_ARG_HTTP2_BDP_PROBE, false)
            .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
                handshake_settings, Timestamp::Now()));

    auto ep_state = std::make_shared<FakeEndpointState>();
    grpc_chttp2_transport* t = nullptr;
    {
      ExecCtx exec_ctx;
      t = reinterpret_cast<grpc_chttp2_transport*>(grpc_create_chttp2_transport(
          args, FakeEndpoint::Create(ep_state), is_client));
    }
    ASSERT_NE(t, nullptr);

    Notification checked;
    {
      ExecCtx exec_ctx;
      t->combiner->Run(
          NewClosure([t, &checked](grpc_error_handle) {
            EXPECT_EQ(t->settings.peer().initial_window_size(), 0u);
            EXPECT_EQ(t->initial_window_update, 0);

            // Parse a subsequent peer SETTINGS frame raising
            // INITIAL_WINDOW_SIZE from 0 to 16384 (0x00004000).
            grpc_chttp2_settings_parser parser;
            EXPECT_EQ(grpc_chttp2_settings_parser_begin_frame(
                          &parser, /*length=*/6, /*flags=*/0,
                          t->settings.mutable_peer()),
                      absl::OkStatus());
            grpc_slice payload =
                grpc_slice_from_copied_buffer("\x00\x04\x00\x00\x40\x00", 6);
            EXPECT_EQ(grpc_chttp2_settings_parser_parse(&parser, t,
                                                        /*s=*/nullptr, payload,
                                                        /*is_last=*/1),
                      absl::OkStatus());
            grpc_slice_unref(payload);
            parser.incoming_settings.Destroy();

            EXPECT_EQ(t->settings.peer().initial_window_size(), 16384u);
            EXPECT_EQ(t->initial_window_update, 16384);
            checked.Notify();
          }),
          absl::OkStatus());
    }
    checked.WaitForNotification();

    {
      ExecCtx exec_ctx;
      t->Orphan();
    }
  }
}

TEST(SettingsTimeout, HandshakeDoesNotSendDuplicateTransportWindowUpdate) {
  // Verifies that when Http2SettingsHandshaker already sent an initial
  // connection-level WINDOW_UPDATE(0) and recorded it in
  // Http2SettingsHandshakeResult, grpc_chttp2_transport does not send a
  // duplicate WINDOW_UPDATE(0) on its initial write.
  constexpr uint32_t kInitialWindow = 4u * 1024 * 1024;
  constexpr uint32_t kWindowUpdateSent = kInitialWindow - 65535u;
  constexpr absl::string_view kSettingsAck(
      "\x00\x00\x00\x04\x01\x00\x00\x00\x00", 9);
  for (bool is_client : {false, true}) {
    SCOPED_TRACE(is_client ? "client" : "server");
    Http2SettingsManager handshake_settings;
    handshake_settings.mutable_local().SetInitialWindowSize(kInitialWindow);
    handshake_settings.mutable_local().SetMaxFrameSize(kInitialWindow);
    ASSERT_TRUE(handshake_settings.MaybeSendUpdate().has_value());
    ASSERT_EQ(handshake_settings.ApplyIncomingSettings({}),
              http2::Http2ErrorCode::kNoError);

    ChannelArgs args =
        ChannelArgs()
            .SetObject(ResourceQuota::Default())
            .SetObject(grpc_event_engine::experimental::GetDefaultEventEngine())
            .SetObject(MakeRefCounted<Http2SettingsHandshakeResult>(
                handshake_settings, Timestamp::Now(), kWindowUpdateSent));

    auto ep_state = std::make_shared<FakeEndpointState>();
    ep_state->hold_first_write = true;
    OrphanablePtr<Transport> transport;
    Notification closed;
    {
      ExecCtx exec_ctx;
      transport = OrphanablePtr<Transport>(grpc_create_chttp2_transport(
          args, FakeEndpoint::Create(ep_state), is_client));
    }
    // Wait for INITIAL_WRITE to start, then release it and start reading with
    // a buffered SETTINGS ACK so the transport reaches steady state.
    ep_state->write_started.WaitForNotification();
    ep_state->ReleaseHeldWrite();
    {
      ExecCtx exec_ctx;
      grpc_slice_buffer read_buf;
      grpc_slice_buffer_init(&read_buf);
      grpc_slice_buffer_add(&read_buf,
                            grpc_slice_from_copied_buffer(kSettingsAck.data(),
                                                          kSettingsAck.size()));
      grpc_chttp2_transport_start_reading(
          transport.get(), &read_buf,
          /*notify_on_receive_settings=*/nullptr,
          /*interested_parties_until_recv_settings=*/nullptr,
          /*notify_on_close=*/[&closed]() { closed.Notify(); });
      grpc_slice_buffer_destroy(&read_buf);
    }
    ep_state->read_started.WaitForNotification();
    // Only the 9-byte SETTINGS ACK should have been written (no 13-byte
    // WINDOW_UPDATE(0)).
    EXPECT_EQ(ep_state->GetWrittenBytes(), kSettingsAck);

    {
      ExecCtx exec_ctx;
      transport.reset();
    }
    closed.WaitForNotification();
  }
}

}  // namespace
}  // namespace test
}  // namespace grpc_core

int main(int argc, char** argv) {
#ifndef GRPC_EXPERIMENTS_ARE_FINAL
  grpc_core::ForceEnableExperiment("memory_optimization_02", true);
#endif
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestEnvironment env(&argc, argv);
  grpc_init();
  int result = RUN_ALL_TESTS();
  grpc_shutdown();
  return result;
}

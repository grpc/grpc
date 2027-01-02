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

#include "src/core/client_channel/subchannel.h"

#include <grpc/grpc.h>

#include <atomic>
#include <memory>
#include <optional>

#include "src/core/client_channel/client_channel.h"
#include "src/core/client_channel/local_subchannel_pool.h"
#include "src/core/config/core_configuration.h"
#include "src/core/lib/address_utils/parse_address.h"
#include "test/core/call/yodel/yodel_test.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

using EventEngine = grpc_event_engine::experimental::EventEngine;

namespace {
const absl::string_view kTestPath = "/test_method";
const absl::string_view kTestAddress = "ipv4:127.0.0.1:1234";
const absl::string_view kDefaultAuthority = "test-authority";
}  // namespace

class SubchannelTest : public YodelTest {
 protected:
  using YodelTest::YodelTest;

  // Creates a subchannel without starting a connection attempt.
  RefCountedPtr<Subchannel> CreateSubchannel(const ChannelArgs& args) {
    grpc_resolved_address addr;
    CHECK(grpc_parse_uri(URI::Parse(kTestAddress).value(), &addr));
    return Subchannel::Create(MakeOrphanable<TestConnector>(this), addr,
                              CompleteArgs(args));
  }

  RefCountedPtr<Subchannel> InitChannel(const ChannelArgs& args) {
    return ConnectSubchannel(CreateSubchannel(args));
  }

  // Requests a connection and ticks until the subchannel reports READY.
  RefCountedPtr<Subchannel> ConnectSubchannel(
      RefCountedPtr<Subchannel> subchannel) {
    auto watcher = MakeRefCounted<Watcher>();
    {
      ExecCtx exec_ctx;
      subchannel->WatchConnectivityState(watcher);
      subchannel->RequestConnection();
    }
    return TickUntil<RefCountedPtr<Subchannel>>(
        [subchannel, watcher]() -> Poll<RefCountedPtr<Subchannel>> {
          if (watcher->state() == GRPC_CHANNEL_READY) return subchannel;
          return Pending();
        });
  }

  ClientMetadataHandle MakeClientInitialMetadata() {
    auto client_initial_metadata =
        Arena::MakePooledForOverwrite<ClientMetadata>();
    client_initial_metadata->Set(HttpPathMetadata(),
                                 Slice::FromCopiedString(kTestPath));
    return client_initial_metadata;
  }

  CallInitiatorAndHandler MakeCall(
      ClientMetadataHandle client_initial_metadata) {
    auto arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine().get());
    return MakeCallPair(std::move(client_initial_metadata), std::move(arena));
  }

  // Returns the keepalive time passed to the connector for the most recent
  // connection attempt, if any.
  std::optional<int> last_connect_keepalive_time_ms() const {
    return last_connect_keepalive_time_ms_;
  }

  CallHandler TickUntilCallStarted() {
    return TickUntil<CallHandler>([this]() -> Poll<CallHandler> {
      auto handler = PopHandler();
      if (handler.has_value()) return std::move(*handler);
      return Pending();
    });
  }

 private:
  class Watcher final : public Subchannel::ConnectivityStateWatcherInterface {
   public:
    void OnConnectivityStateChange(grpc_connectivity_state state,
                                   const absl::Status&) override {
      state_ = state;
    }

    void OnKeepaliveUpdate(Duration) override {}

    uint32_t max_connections_per_subchannel() const override { return 1; }

    grpc_pollset_set* interested_parties() override { return nullptr; }

    grpc_connectivity_state state() const { return state_; }

   private:
    grpc_connectivity_state state_ = GRPC_CHANNEL_IDLE;
  };

  class TestTransport final : public ClientTransport {
   public:
    explicit TestTransport(SubchannelTest* test) : test_(test) {}

    void Orphan() override {
      state_tracker_.SetState(GRPC_CHANNEL_SHUTDOWN, absl::OkStatus(),
                              "transport-orphaned");
      Unref();
    }

    FilterStackTransport* filter_stack_transport() override { return nullptr; }
    ClientTransport* client_transport() override { return this; }
    ServerTransport* server_transport() override { return nullptr; }
    absl::string_view GetTransportName() const override { return "test"; }
    void SetPollset(grpc_stream*, grpc_pollset*) override {}
    void SetPollsetSet(grpc_stream*, grpc_pollset_set*) override {}
    void PerformOp(grpc_transport_op* op) override {
      LOG(INFO) << "PerformOp: " << grpc_transport_op_string(op);
      if (op->start_connectivity_watch != nullptr) {
        state_tracker_.AddWatcher(op->start_connectivity_watch_state,
                                  std::move(op->start_connectivity_watch));
      }
      ExecCtx::Run(DEBUG_LOCATION, op->on_consumed, absl::OkStatus());
    }
    void StartWatch(RefCountedPtr<StateWatcher> watcher) override {
      GRPC_CHECK(watcher_ == nullptr);
      watcher_ = std::move(watcher);
    }
    void StopWatch(RefCountedPtr<StateWatcher> watcher) override {
      if (watcher_ == watcher) watcher_.reset();
    }

    void StartCall(CallHandler call_handler) override {
      test_->handlers_.push(std::move(call_handler));
    }

    RefCountedPtr<channelz::SocketNode> GetSocketNode() const override {
      return nullptr;
    }

   private:
    SubchannelTest* const test_;
    ConnectivityStateTracker state_tracker_{"test-transport"};
    RefCountedPtr<StateWatcher> watcher_;
  };

  class TestConnector final : public SubchannelConnector {
   public:
    explicit TestConnector(SubchannelTest* test) : test_(test) {}

    void Connect(const Args& args, Result* result,
                 grpc_closure* notify) override {
      test_->last_connect_keepalive_time_ms_ =
          args.channel_args.GetInt(GRPC_ARG_KEEPALIVE_TIME_MS);
      result->channel_args = args.channel_args;
      result->transport = MakeOrphanable<TestTransport>(test_).release();
      result->max_concurrent_streams = std::numeric_limits<uint32_t>::max();
      ExecCtx::Run(DEBUG_LOCATION, notify, absl::OkStatus());
    }

    void Shutdown(grpc_error_handle) override {}

   private:
    SubchannelTest* const test_;
  };

  ChannelArgs CompleteArgs(const ChannelArgs& args) {
    return args.SetObject(ResourceQuota::Default())
        .SetObject(std::static_pointer_cast<EventEngine>(event_engine()))
        .SetObject(MakeRefCounted<LocalSubchannelPool>())
        .Set(GRPC_ARG_DEFAULT_AUTHORITY, kDefaultAuthority);
  }

  void InitCoreConfiguration() override {}

  void Shutdown() override {}

  std::optional<CallHandler> PopHandler() {
    if (handlers_.empty()) return std::nullopt;
    auto handler = std::move(handlers_.front());
    handlers_.pop();
    return handler;
  }

  std::queue<CallHandler> handlers_;
  std::optional<int> last_connect_keepalive_time_ms_;
};

#define SUBCHANNEL_CHANNEL_TEST(name) YODEL_TEST(SubchannelTest, name)

SUBCHANNEL_CHANNEL_TEST(NoOp) { InitChannel(ChannelArgs()); }

SUBCHANNEL_CHANNEL_TEST(StartCall) {
  auto channel = InitChannel(ChannelArgs());
  auto call = MakeCall(MakeClientInitialMetadata());
  SpawnTestSeq(call.handler, "start-call",
               [channel, handler = call.handler]() mutable {
                 channel->call_destination()->StartCall(std::move(handler));
               });
  auto handler = TickUntilCallStarted();
  WaitForAllPendingWork();
}

SUBCHANNEL_CHANNEL_TEST(ThrottledKeepaliveTimeUsedForNewConnection) {
  auto subchannel =
      CreateSubchannel(ChannelArgs().Set(GRPC_ARG_KEEPALIVE_TIME_MS, 20000));
  subchannel->ThrottleKeepaliveTime(Duration::Seconds(100));
  // A smaller value must not lower the keepalive time.
  subchannel->ThrottleKeepaliveTime(Duration::Seconds(50));
  ConnectSubchannel(subchannel);
  EXPECT_EQ(last_connect_keepalive_time_ms(), 100000);
}

SUBCHANNEL_CHANNEL_TEST(InitialKeepaliveTimePreservedWithoutThrottling) {
  InitChannel(ChannelArgs().Set(GRPC_ARG_KEEPALIVE_TIME_MS, 20000));
  EXPECT_EQ(last_connect_keepalive_time_ms(), 20000);
}

SUBCHANNEL_CHANNEL_TEST(KeepaliveTimeNotSetForNewConnectionByDefault) {
  InitChannel(ChannelArgs());
  EXPECT_EQ(last_connect_keepalive_time_ms(), std::nullopt);
}

SUBCHANNEL_CHANNEL_TEST(ArgsUnchangedByKeepaliveThrottling) {
  auto subchannel = CreateSubchannel(ChannelArgs());
  const ChannelArgs args_before = subchannel->args();
  subchannel->ThrottleKeepaliveTime(Duration::Seconds(100));
  EXPECT_EQ(subchannel->args(), args_before);
}

}  // namespace grpc_core

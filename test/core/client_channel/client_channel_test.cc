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

#include "src/core/client_channel/client_channel.h"

#include <grpc/grpc.h>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "src/core/config/core_configuration.h"
#include "src/core/lib/address_utils/parse_address.h"
#include "src/core/lib/channel/promise_based_filter.h"
#include "src/core/service_config/service_config_impl.h"
#include "src/core/telemetry/call_tracer.h"
#include "test/core/call/yodel/yodel_test.h"
#include "test/core/test_util/fake_stats_plugin.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

using EventEngine = grpc_event_engine::experimental::EventEngine;

namespace {
const absl::string_view kTestScheme = "test";
const absl::string_view kTestTarget = "/target";
const absl::string_view kTestPath = "/test_method";
std::string TestTarget() {
  return absl::StrCat(kTestScheme, "://", kTestTarget);
}
}  // namespace

class ClientChannelTest : public YodelTest {
 protected:
  using YodelTest::YodelTest;

  ClientChannel& InitChannel(const ChannelArgs& args) {
    auto channel = ClientChannel::Create(TestTarget(), CompleteArgs(args));
    CHECK_OK(channel);
    channel_ = RefCountedPtr<ClientChannel>(
        DownCast<ClientChannel*>(channel->release()));
    return *channel_;
  }

  ClientChannel& channel() { return *channel_; }

  ClientMetadataHandle MakeClientInitialMetadata() {
    auto client_initial_metadata =
        Arena::MakePooledForOverwrite<ClientMetadata>();
    client_initial_metadata->Set(HttpPathMetadata(),
                                 Slice::FromCopiedString(kTestPath));
    return client_initial_metadata;
  }

  CallHandler TickUntilCallStarted() {
    return TickUntil<CallHandler>([this]() -> Poll<CallHandler> {
      auto handler = call_destination_->PopHandler();
      if (handler.has_value()) return std::move(*handler);
      return Pending();
    });
  }

  // Like TickUntilCallStarted(), but gives up after `timeout`.
  std::optional<CallHandler> TryTickUntilCallStarted(
      EventEngine::Duration timeout) {
    return TryTickUntil<CallHandler>(timeout, [this]() -> Poll<CallHandler> {
      auto handler = call_destination_->PopHandler();
      if (handler.has_value()) return std::move(*handler);
      return Pending();
    });
  }

  void QueueNameResolutionResult(Resolver::Result result) {
    if (resolver_ != nullptr) {
      resolver_->QueueNameResolutionResult(std::move(result));
    } else {
      early_resolver_results_.push(std::move(result));
    }
  }

  Resolver::Result MakeSuccessfulResolutionResult(
      absl::string_view endpoint_address,
      absl::StatusOr<RefCountedPtr<ServiceConfig>> service_config = nullptr,
      RefCountedPtr<ConfigSelector> config_selector = nullptr) {
    Resolver::Result result;
    grpc_resolved_address address;
    CHECK(grpc_parse_uri(URI::Parse(endpoint_address).value(), &address));
    result.addresses = EndpointAddressesList({EndpointAddresses{address, {}}});
    result.service_config = std::move(service_config);
    if (config_selector != nullptr) {
      CHECK(result.service_config.ok())
          << "channel does not use ConfigSelector without service config";
      CHECK(*result.service_config != nullptr)
          << "channel does not use ConfigSelector without service config";
      result.args = ChannelArgs().SetObject(std::move(config_selector));
    }
    return result;
  }

 private:
  class TestConnector final : public SubchannelConnector {
   public:
    void Connect(const Args&, Result*, grpc_closure* notify) override {
      CHECK_EQ(notify_, nullptr);
      notify_ = notify;
    }

    void Shutdown(grpc_error_handle error) override {
      if (notify_ != nullptr) ExecCtx::Run(DEBUG_LOCATION, notify_, error);
    }

   private:
    grpc_closure* notify_ = nullptr;
  };

  class TestClientChannelFactory final : public ClientChannelFactory {
   public:
    RefCountedPtr<Subchannel> CreateSubchannel(
        const grpc_resolved_address& address,
        const ChannelArgs& args) override {
      LOG(INFO) << "CreateSubchannel: args=" << args.ToString();
      return Subchannel::Create(MakeOrphanable<TestConnector>(), address, args);
    }
  };

  class TestCallDestination final : public UnstartedCallDestination {
   public:
    void StartCall(UnstartedCallHandler unstarted_call_handler) override {
      handlers_.push(unstarted_call_handler.StartCall());
    }

    std::optional<CallHandler> PopHandler() {
      if (handlers_.empty()) return std::nullopt;
      auto handler = std::move(handlers_.front());
      handlers_.pop();
      return handler;
    }

    void Orphaned() override {}

   private:
    std::queue<CallHandler> handlers_;
  };

  class TestCallDestinationFactory final
      : public ClientChannel::CallDestinationFactory {
   public:
    explicit TestCallDestinationFactory(ClientChannelTest* test)
        : test_(test) {}

    RefCountedPtr<UnstartedCallDestination> CreateCallDestination(
        ClientChannel::PickerObservable picker) override {
      CHECK(!test_->picker_.has_value());
      test_->picker_ = std::move(picker);
      return test_->call_destination_;
    }

   private:
    ClientChannelTest* const test_;
  };

  class TestResolver final : public Resolver {
   public:
    explicit TestResolver(
        ClientChannelTest* test, ChannelArgs args,
        std::unique_ptr<Resolver::ResultHandler> result_handler,
        std::shared_ptr<WorkSerializer> work_serializer)
        : test_(test),
          args_(std::move(args)),
          result_handler_(std::move(result_handler)),
          work_serializer_(std::move(work_serializer)) {
      CHECK(test_->resolver_ == nullptr);
      test_->resolver_ = this;
    }

    ~TestResolver() override {
      CHECK_EQ(test_->resolver_, this);
      test_->resolver_ = nullptr;
    }

    void StartLocked() override {
      while (!test_->early_resolver_results_.empty()) {
        QueueNameResolutionResult(
            std::move(test_->early_resolver_results_.front()));
        test_->early_resolver_results_.pop();
      }
    }
    void ShutdownLocked() override {}

    void QueueNameResolutionResult(Resolver::Result result) {
      result.args = result.args.UnionWith(args_);
      work_serializer_->Run([self = RefAsSubclass<TestResolver>(),
                             result = std::move(result)]() mutable {
        self->result_handler_->ReportResult(std::move(result));
      });
    }

   private:
    ClientChannelTest* const test_;
    const ChannelArgs args_;
    const std::unique_ptr<Resolver::ResultHandler> result_handler_;
    const std::shared_ptr<WorkSerializer> work_serializer_;
  };

  class TestResolverFactory final : public ResolverFactory {
   public:
    explicit TestResolverFactory(ClientChannelTest* test) : test_(test) {}

    OrphanablePtr<Resolver> CreateResolver(ResolverArgs args) const override {
      CHECK_EQ(args.uri.scheme(), kTestScheme);
      CHECK_EQ(args.uri.path(), kTestTarget);
      return MakeOrphanable<TestResolver>(test_, std::move(args.args),
                                          std::move(args.result_handler),
                                          std::move(args.work_serializer));
    }

    absl::string_view scheme() const override { return "test"; }
    bool IsValidUri(const URI&) const override { return true; }

   private:
    ClientChannelTest* const test_;
  };

  ChannelArgs CompleteArgs(const ChannelArgs& args) {
    return args.SetObject(&call_destination_factory_)
        .SetObject(&client_channel_factory_)
        .SetObject(ResourceQuota::Default())
        .SetObject(std::static_pointer_cast<EventEngine>(event_engine()))
        .SetIfUnset(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, true)
        // TODO(ctiller): remove once v3 supports retries?
        .SetIfUnset(GRPC_ARG_ENABLE_RETRIES, 0);
  }

  void InitCoreConfiguration() override {
    CoreConfiguration::RegisterEphemeralBuilder(
        [this](CoreConfiguration::Builder* builder) {
          builder->resolver_registry()->RegisterResolverFactory(
              std::make_unique<TestResolverFactory>(this));
        });
  }

  void Shutdown() override {
    ExecCtx exec_ctx;
    channel_.reset();
    picker_.reset();
    call_destination_.reset();
  }

  RefCountedPtr<ClientChannel> channel_;
  std::optional<ClientChannel::PickerObservable> picker_;
  TestCallDestinationFactory call_destination_factory_{this};
  TestClientChannelFactory client_channel_factory_;
  RefCountedPtr<TestCallDestination> call_destination_ =
      MakeRefCounted<TestCallDestination>();
  // Resolver results that have been reported before the resolver has been
  // instantiated.
  std::queue<Resolver::Result> early_resolver_results_;
  TestResolver* resolver_ = nullptr;
};

#define CLIENT_CHANNEL_TEST(name) YODEL_TEST(ClientChannelTest, name)

CLIENT_CHANNEL_TEST(NoOp) { InitChannel(ChannelArgs()); }

CLIENT_CHANNEL_TEST(StartCall) {
  auto& channel = InitChannel(ChannelArgs());
  auto arena = channel.call_arena_allocator()->MakeArena();
  arena->SetContext<EventEngine>(channel.event_engine());
  auto call = MakeCallPair(MakeClientInitialMetadata(), std::move(arena));
  channel.StartCall(std::move(call.handler));
  QueueNameResolutionResult(
      MakeSuccessfulResolutionResult("ipv4:127.0.0.1:1234"));
  auto call_handler = TickUntilCallStarted();
  SpawnTestSeq(
      call.initiator, "cancel",
      [call_initiator = call.initiator]() mutable { call_initiator.Cancel(); });
  WaitForAllPendingWork();
}

// A filter that adds metadata foo=bar.
class TestFilter : public ImplementChannelFilter<TestFilter> {
 public:
  class Call {
   public:
    void OnClientInitialMetadata(ClientMetadata& md) {
      md.Append("foo", Slice::FromStaticString("bar"),
                [](absl::string_view error, const Slice&) {
                  FAIL() << "error encoding metadata: " << error;
                });
    }

    static const NoInterceptor OnClientToServerMessage;
    static const NoInterceptor OnClientToServerHalfClose;
    static const NoInterceptor OnServerInitialMetadata;
    static const NoInterceptor OnServerToClientMessage;
    static const NoInterceptor OnServerTrailingMetadata;
    static const NoInterceptor OnFinalize;
    channelz::PropertyList ChannelzProperties() {
      return channelz::PropertyList();
    }
  };

  static const grpc_channel_filter kFilterVtable;

  static absl::string_view TypeName() { return "test_filter"; }

  static absl::StatusOr<std::unique_ptr<TestFilter>> Create(
      const ChannelArgs& /*args*/, ChannelFilter::Args /*filter_args*/) {
    return std::make_unique<TestFilter>();
  }
};

const NoInterceptor TestFilter::Call::OnClientToServerMessage;
const NoInterceptor TestFilter::Call::OnClientToServerHalfClose;
const NoInterceptor TestFilter::Call::OnServerInitialMetadata;
const NoInterceptor TestFilter::Call::OnServerToClientMessage;
const NoInterceptor TestFilter::Call::OnServerTrailingMetadata;
const NoInterceptor TestFilter::Call::OnFinalize;

const grpc_channel_filter TestFilter::kFilterVtable =
    MakePromiseBasedFilter<TestFilter, FilterEndpoint::kClient, 0>();

// A config selector that adds TestFilter as a dynamic filter.
class TestConfigSelector : public ConfigSelector {
 public:
  UniqueTypeName name() const override {
    static UniqueTypeName::Factory kFactory("test");
    return kFactory.Create();
  }

  void BuildFilterChains(FilterChainBuilder& builder) override {
    builder.AddFilter<TestFilter>(nullptr);
    filter_chain_ = builder.Build();
  }

  absl::StatusOr<RefCountedPtr<const FilterChain>> GetCallConfig(
      GetCallConfigArgs /*args*/) override {
    return filter_chain_;
  }

  // Any instance of this class will behave the same, so all comparisons
  // are true.
  bool Equals(const ConfigSelector* /*other*/) const override { return true; }

 private:
  absl::StatusOr<RefCountedPtr<const FilterChain>> filter_chain_;
};

CLIENT_CHANNEL_TEST(ConfigSelectorWithDynamicFilters) {
  auto& channel = InitChannel(ChannelArgs());
  auto arena = channel.call_arena_allocator()->MakeArena();
  arena->SetContext<EventEngine>(channel.event_engine());
  auto call = MakeCallPair(MakeClientInitialMetadata(), std::move(arena));
  channel.StartCall(std::move(call.handler));
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), "{}");
  ASSERT_TRUE(service_config.ok());
  QueueNameResolutionResult(MakeSuccessfulResolutionResult(
      "ipv4:127.0.0.1:1234", std::move(service_config),
      MakeRefCounted<TestConfigSelector>()));
  auto call_handler = TickUntilCallStarted();
  SpawnTestSeq(
      call_handler, "check_initial_metadata",
      [call_handler]() mutable {
        return call_handler.PullClientInitialMetadata();
      },
      [](ValueOrFailure<ClientMetadataHandle> md) {
        EXPECT_TRUE(md.ok());
        if (md.ok()) {
          std::string buffer;
          auto value = (*md)->GetStringValue("foo", &buffer);
          EXPECT_TRUE(value.has_value());
          if (value.has_value()) EXPECT_EQ(*value, "bar");
        }
      });
  SpawnTestSeq(
      call.initiator, "cancel",
      [call_initiator = call.initiator]() mutable { call_initiator.Cancel(); });
  WaitForAllPendingWork();
}

CLIENT_CHANNEL_TEST(ResolverFailedThenValid) {
  auto& channel = InitChannel(ChannelArgs());
  auto arena = channel.call_arena_allocator()->MakeArena();
  arena->SetContext<EventEngine>(channel.event_engine());
  std::vector<std::string> annotation_logger;
  FakeClientCallTracer call_tracer(&annotation_logger);
  SetClientCallTracer(arena.get(), {&call_tracer});
  auto md = MakeClientInitialMetadata();
  md->GetOrCreatePointer(WaitForReady())->value = true;
  auto call = MakeCallPair(std::move(md), std::move(arena));
  channel.StartCall(std::move(call.handler));
  Resolver::Result error_result;
  error_result.addresses = absl::UnavailableError("DNS lookup failed");
  error_result.service_config = absl::UnavailableError("DNS lookup failed");
  QueueNameResolutionResult(std::move(error_result));
  TickUntilTrue(
      [&annotation_logger]() { return annotation_logger.size() >= 2; });
  QueueNameResolutionResult(
      MakeSuccessfulResolutionResult("ipv4:127.0.0.1:1234"));
  auto call_handler = TickUntilCallStarted();
  EXPECT_THAT(
      annotation_logger,
      ::testing::ElementsAre(
          "RecordDelayStart: type=resolving reason=waiting for initial "
          "resolver result",
          "RecordDelayReasonChanged: type=resolving reason=UNAVAILABLE: DNS "
          "lookup failed",
          "RecordDelayEnd: type=resolving reason=UNAVAILABLE: DNS lookup "
          "failed",
          "Delayed name resolution complete."));
  SpawnTestSeq(
      call.initiator, "cancel",
      [call_initiator = call.initiator]() mutable { call_initiator.Cancel(); });
  WaitForAllPendingWork();
}

// A config selector without filters that runs a callback when destroyed.
class OnDestroyConfigSelector final : public ConfigSelector {
 public:
  explicit OnDestroyConfigSelector(std::function<void()> on_destroy)
      : on_destroy_(std::move(on_destroy)) {}
  ~OnDestroyConfigSelector() override { on_destroy_(); }

  UniqueTypeName name() const override {
    static UniqueTypeName::Factory kFactory("on_destroy");
    return kFactory.Create();
  }

  void BuildFilterChains(FilterChainBuilder& builder) override {
    filter_chain_ = builder.Build();
  }

  absl::StatusOr<RefCountedPtr<const FilterChain>> GetCallConfig(
      GetCallConfigArgs /*args*/) override {
    return filter_chain_;
  }

  bool Equals(const ConfigSelector* /*other*/) const override { return true; }

 private:
  const std::function<void()> on_destroy_;
  absl::StatusOr<RefCountedPtr<const FilterChain>> filter_chain_;
};

// Why: when the channel enters IDLE, it clears its resolver result before it
// reports IDLE.  A call that starts in between sees the old state, so it does
// not ask to reconnect, and used to wait for a resolver result forever.  The
// channel drops its last ref to the config selector in exactly that window, so
// the selector's destructor starts the call there.
// What: the channel reconnects for the call, and the call starts.
CLIENT_CHANNEL_TEST(CallStartedWhileEnteringIdleIsNotStranded) {
  // Setup: a channel with a short idle timeout.  Call B is started by the
  // config selector's destructor, together with a resolver result for the
  // resolver that the reconnect will create (the current one is gone by then).
  auto& channel =
      InitChannel(ChannelArgs().Set(GRPC_ARG_CLIENT_IDLE_TIMEOUT_MS, 1000));
  auto make_call = [&channel, this]() {
    auto arena = channel.call_arena_allocator()->MakeArena();
    arena->SetContext<EventEngine>(channel.event_engine());
    return MakeCallPair(MakeClientInitialMetadata(), std::move(arena));
  };
  auto call_b = make_call();
  auto call_b_started = std::make_shared<bool>(false);
  auto on_destroy = [this, weak_channel = channel.WeakRef(), call_b_started,
                     handler = call_b.handler]() mutable {
    RefCountedPtr<UnstartedCallDestination> strong =
        weak_channel->RefIfNonZero();
    if (strong == nullptr) return;  // Channel is being destroyed.
    *call_b_started = true;
    QueueNameResolutionResult(
        MakeSuccessfulResolutionResult("ipv4:127.0.0.1:1234"));
    strong->StartCall(std::move(handler));
  };
  auto service_config = ServiceConfigImpl::Create(ChannelArgs(), "{}");
  ASSERT_TRUE(service_config.ok());
  QueueNameResolutionResult(MakeSuccessfulResolutionResult(
      "ipv4:127.0.0.1:1234", std::move(service_config),
      MakeRefCounted<OnDestroyConfigSelector>(std::move(on_destroy))));
  // Call A completes, which starts the idle timer.
  auto call_a = make_call();
  channel.StartCall(std::move(call_a.handler));
  CallHandler handler_a = TickUntilCallStarted();
  handler_a.SpawnPushServerTrailingMetadata(
      ServerMetadataFromStatus(absl::OkStatus()));
  SpawnTestSeq(
      call_a.initiator, "pull_trailing_metadata_a",
      [initiator = call_a.initiator]() mutable {
        return initiator.PullServerTrailingMetadata();
      },
      [](ServerMetadataHandle) {});
  WaitForAllPendingWork();
  // Execution: the idle timer fires and the channel enters IDLE.
  ASSERT_TRUE(TryTickUntilTrue(std::chrono::seconds(10),
                               [&]() { return *call_b_started; }));
  // Verification.
  std::optional<CallHandler> handler_b =
      TryTickUntilCallStarted(std::chrono::minutes(10));
  EXPECT_TRUE(handler_b.has_value()) << "call B was stranded";
  SpawnTestSeq(
      call_b.initiator, "cancel_b",
      [initiator = call_b.initiator]() mutable { initiator.Cancel(); });
  WaitForAllPendingWork();
}

// TODO(ctiller, roth): MANY more test cases
// - Resolver returns a service config (various permutations).

}  // namespace grpc_core

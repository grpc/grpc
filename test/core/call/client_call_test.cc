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

#include "src/core/call/client_call.h"

#include <grpc/compression.h>
#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/impl/propagation_bits.h>
#include <grpc/slice.h>
#include <grpc/status.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/call_destination.h"
#include "src/core/call/call_spine.h"
#include "src/core/call/metadata.h"
#include "src/core/call/server_call.h"
#include "src/core/channelz/channelz.h"
#include "src/core/config/config_vars.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/promise/context.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/promise.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/surface/call.h"
#include "src/core/server/server_interface.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "test/core/call/batch_builder.h"
#include "test/core/call/yodel/yodel_test.h"
#include "test/core/test_util/fake_stats_plugin.h"
#include "test/core/test_util/proto_bit_gen.h"
#include "gtest/gtest.h"
#include "absl/functional/function_ref.h"
#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"

namespace grpc_core {

namespace {
const absl::string_view kDefaultPath = "/foo/bar";

class RecordingClientCallTracer : public ClientCallTracerInterface {
 public:
  void RecordAnnotation(absl::string_view) override {}
  void RecordAnnotation(const Annotation&) override {}
  std::string TraceId() override { return ""; }
  std::string SpanId() override { return ""; }
  bool IsSampled() override { return false; }
  CallAttemptTracer* StartNewAttempt(bool) override { return nullptr; }
  void RecordEnd(const absl::Status& status) override {
    record_end_count_++;
    last_status_ = status;
  }

  int record_end_count() const { return record_end_count_; }
  const absl::Status& last_status() const { return last_status_; }

 private:
  int record_end_count_ = 0;
  absl::Status last_status_;
};

struct ArenaDestroyFlag {
  explicit ArenaDestroyFlag(std::atomic<bool>* flag) : flag(flag) {}
  ~ArenaDestroyFlag() { flag->store(true, std::memory_order_release); }
  std::atomic<bool>* const flag;
};

struct CallDeleter {
  void operator()(grpc_call* call) const {
    if (call != nullptr) grpc_call_unref(call);
  }
};
using CallPtr = std::unique_ptr<grpc_call, CallDeleter>;

class SinkDestination final : public UnstartedCallDestination {
 public:
  void Orphaned() override {}
  void StartCall(UnstartedCallHandler h) override {
    handlers_.emplace_back(h.StartCall());
  }
  std::vector<CallHandler> handlers_;
};

class MinimalServer final : public ServerInterface {
 public:
  const ChannelArgs& channel_args() const override { return channel_args_; }
  channelz::ServerNode* channelz_node() const override { return nullptr; }
  ServerCallTracerFactory* server_call_tracer_factory() const override {
    return nullptr;
  }
  grpc_compression_options compression_options() const override {
    return {1, {0, GRPC_COMPRESS_LEVEL_NONE}, {0, GRPC_COMPRESS_NONE}};
  }

 private:
  ChannelArgs channel_args_;
};

class ContextCapturingStatsPlugin final : public FakeStatsPlugin {
 public:
  ContextCapturingStatsPlugin(census_context** observed_census, bool* called)
      : observed_census_(observed_census), called_(called) {}

  ClientCallTracerInterface* GetClientCallTracer(
      const Slice&, bool, std::shared_ptr<ScopeConfig>) override {
    *called_ = true;
    *observed_census_ = GetContext<Arena>()->GetContext<census_context>();
    return nullptr;
  }

 private:
  census_context** const observed_census_;
  bool* const called_;
};
}  // namespace

class ClientCallTest : public YodelTest {
 protected:
  using YodelTest::YodelTest;

  class CallOptions {
   public:
    Slice GetPath() const { return path_.Copy(); }
    std::optional<Slice> GetAuthority() const {
      return authority_.has_value() ? std::optional<Slice>(authority_->Copy())
                                    : std::nullopt;
    }
    bool GetRegisteredMethod() const { return registered_method_; }
    Duration GetTimeout() const { return timeout_; }
    grpc_compression_options GetCompressionOptions() const {
      return compression_options_;
    }
    bool enable_call_tracer() const { return enable_call_tracer_; }
    GlobalStatsPluginRegistry::StatsPluginGroup* GetStatsPluginGroup() const {
      return stats_plugin_group_;
    }
    grpc_call* GetParentCall() const { return parent_call_; }
    uint32_t GetPropagationMask() const { return propagation_mask_; }

    CallOptions& SetTimeout(Duration timeout) {
      timeout_ = timeout;
      return *this;
    }
    CallOptions& EnableCallTracer() {
      enable_call_tracer_ = true;
      return *this;
    }

    CallOptions& SetRegisteredMethod(bool registered_method) {
      registered_method_ = registered_method;
      return *this;
    }

    CallOptions& SetPath(Slice path) {
      path_ = std::move(path);
      return *this;
    }

    CallOptions& SetStatsPluginGroup(
        GlobalStatsPluginRegistry::StatsPluginGroup* stats_plugin_group) {
      stats_plugin_group_ = stats_plugin_group;
      return *this;
    }

    CallOptions& SetParentCall(grpc_call* parent_call,
                               uint32_t propagation_mask) {
      parent_call_ = parent_call;
      propagation_mask_ = propagation_mask;
      return *this;
    }

   private:
    Slice path_ = Slice::FromCopiedString(kDefaultPath);
    std::optional<Slice> authority_;
    bool registered_method_ = false;
    Duration timeout_ = Duration::Infinity();
    grpc_compression_options compression_options_ = {
        1,
        {0, GRPC_COMPRESS_LEVEL_NONE},
        {0, GRPC_COMPRESS_NONE},
    };
    bool enable_call_tracer_ = false;
    GlobalStatsPluginRegistry::StatsPluginGroup* stats_plugin_group_ = nullptr;
    grpc_call* parent_call_ = nullptr;
    uint32_t propagation_mask_ = 0u;
  };

  CallPtr MakeParentCall(Timestamp deadline = Timestamp::InfFuture(),
                         std::atomic<bool>* arena_destroyed = nullptr) {
    RefCountedPtr<Arena> arena = SimpleArenaAllocator()->MakeArena();
    if (arena_destroyed != nullptr) {
      arena->ManagedNew<ArenaDestroyFlag>(arena_destroyed);
    }
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine().get());
    auto md = Arena::MakePooledForOverwrite<ClientMetadata>();
    md->Set(HttpPathMetadata(), Slice::FromCopiedString(kDefaultPath));
    if (deadline != Timestamp::InfFuture()) {
      md->Set(GrpcTimeoutMetadata(), deadline);
    }
    auto pair = MakeCallPair(std::move(md), std::move(arena));
    auto server_handler = pair.handler.StartCall();
    grpc_metadata_array publish_initial_metadata;
    grpc_metadata_array_init(&publish_initial_metadata);
    std::atomic<grpc_call*> server_call{nullptr};
    SpawnTestSeq(
        server_handler, "make-server-call",
        [server_handler]() mutable {
          return server_handler.PullClientInitialMetadata();
        },
        [this, server_handler, &publish_initial_metadata,
         &server_call](ValueOrFailure<ClientMetadataHandle> pulled) mutable {
          CHECK(pulled.ok());
          server_call.store(
              MakeServerCall(std::move(server_handler), std::move(*pulled),
                             &server_, cq_, &publish_initial_metadata),
              std::memory_order_release);
          return Immediate(Empty{});
        });
    TickUntilTrue([&]() {
      return server_call.load(std::memory_order_acquire) != nullptr;
    });
    WaitForAllPendingWork();
    grpc_metadata_array_destroy(&publish_initial_metadata);
    return CallPtr(server_call.load(std::memory_order_acquire));
  }

  void CompleteParent(grpc_call* parent, int tag = 100) {
    IncomingCloseOnServer close;
    NewBatch(parent, tag).RecvCloseOnServer(close);
    CHECK_EQ(grpc_call_cancel(parent, nullptr), GRPC_CALL_OK);
    Expect(tag, true);
    TickThroughCqExpectations();
    EXPECT_TRUE(close.was_cancelled());
  }

  grpc_call* CreateStandaloneCall(
      const CallOptions& options,
      RefCountedPtr<UnstartedCallDestination> dest,
      std::optional<grpc_completion_queue*> cq = std::nullopt) {
    RefCountedPtr<Arena> arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine().get());
    if (options.enable_call_tracer()) {
      call_tracer_ = std::make_unique<RecordingClientCallTracer>();
      SetClientCallTracer(arena.get(), {call_tracer_.get()});
    }
    return MakeClientCall(options.GetParentCall(), options.GetPropagationMask(),
                          cq.value_or(cq_), options.GetPath(),
                          options.GetAuthority(), options.GetRegisteredMethod(),
                          options.GetTimeout() + Timestamp::Now(),
                          options.GetCompressionOptions(), std::move(arena),
                          std::move(dest), options.GetStatsPluginGroup());
  }

  grpc_call* InitCall(const CallOptions& options) {
    CHECK_EQ(call_, nullptr);
    call_ = CreateStandaloneCall(options, destination_);
    return call_;
  }

  void UnrefCall() { grpc_call_unref(std::exchange(call_, nullptr)); }

  void ResetHandler() { handler_.reset(); }

  int CountRunAfterDuring(absl::FunctionRef<void()> fn) {
    int calls = 0;
    event_engine()->SetRunAfterDurationCallback(
        [&calls](grpc_event_engine::experimental::EventEngine::Duration) {
          ++calls;
        });
    fn();
    event_engine()->SetRunAfterDurationCallback(nullptr);
    return calls;
  }

  void ExpectOutgoingTimeout(
      std::optional<Timestamp> expected_timeout,
      std::initializer_list<std::pair<absl::string_view, absl::string_view>>
          initial_metadata = {}) {
    IncomingStatusOnClient status;
    NewBatch(1)
        .SendInitialMetadata(initial_metadata)
        .RecvStatusOnClient(status);
    ASSERT_TRUE(has_handler());
    SpawnTestSeq(
        handler(), "pull-initial-metadata",
        [this]() { return handler().PullClientInitialMetadata(); },
        [this, expected_timeout](ValueOrFailure<ClientMetadataHandle> md) {
          CHECK(md.ok());
          if (expected_timeout.has_value()) {
            EXPECT_EQ((*md)->get(GrpcTimeoutMetadata()), *expected_timeout);
          } else {
            EXPECT_EQ((*md)->get_pointer(GrpcTimeoutMetadata()), nullptr);
          }
          handler().PushServerTrailingMetadata(
              ServerMetadataFromStatus(absl::OkStatus()));
          return Immediate(Empty{});
        });
    Expect(1, true);
    TickThroughCqExpectations();
    EXPECT_EQ(status.status(), GRPC_STATUS_OK);
    WaitForAllPendingWork();
  }

  void ExpectTerminalStatus(
      grpc_status_code expected_status,
      std::optional<absl::string_view> expected_message = std::nullopt,
      bool send_initial_metadata = true) {
    IncomingStatusOnClient status;
    if (send_initial_metadata) {
      NewBatch(1).SendInitialMetadata({}).RecvStatusOnClient(status);
    } else {
      NewBatch(1).RecvStatusOnClient(status);
    }
    Expect(1, true);
    TickThroughCqExpectations();
    EXPECT_EQ(status.status(), expected_status);
    if (expected_message.has_value()) {
      EXPECT_EQ(status.message(), *expected_message);
    }
    WaitForAllPendingWork();
  }

  const RecordingClientCallTracer& call_tracer() const {
    CHECK_NE(call_tracer_, nullptr);
    return *call_tracer_;
  }

  BatchBuilder NewBatch(int tag) {
    return BatchBuilder(call_, cq_verifier_.get(), tag);
  }

  BatchBuilder NewBatch(grpc_call* call, int tag) {
    return BatchBuilder(call, cq_verifier_.get(), tag);
  }

  // Pull in CqVerifier types for ergonomics
  using ExpectedResult = CqVerifier::ExpectedResult;
  using Maybe = CqVerifier::Maybe;
  using PerformAction = CqVerifier::PerformAction;
  using MaybePerformAction = CqVerifier::MaybePerformAction;
  using AnyStatus = CqVerifier::AnyStatus;
  void Expect(int tag, ExpectedResult result, SourceLocation whence = {}) {
    expectations_++;
    cq_verifier_->Expect(CqVerifier::tag(tag), std::move(result), whence);
  }

  void TickThroughCqExpectations(std::optional<Duration> timeout = std::nullopt,
                                 SourceLocation whence = {}) {
    if (expectations_ == 0) {
      cq_verifier_->VerifyEmpty(timeout.value_or(Duration::Seconds(1)), whence);
      return;
    }
    expectations_ = 0;
    cq_verifier_->Verify(timeout.value_or(Duration::Minutes(5)), whence);
  }

  bool has_handler() const { return handler_.has_value(); }

  CallHandler& handler() {
    CHECK(handler_.has_value());
    return *handler_;
  }

  const std::shared_ptr<FakeClientCallTracerFactory>&
  GetClientCallTracerFactory() const {
    return client_call_tracer_factory_;
  }

 private:
  class TestCallDestination final : public UnstartedCallDestination {
   public:
    explicit TestCallDestination(ClientCallTest* test) : test_(test) {}

    void Orphaned() override {}
    void StartCall(UnstartedCallHandler handler) override {
      CHECK(!test_->handler_.has_value());
      test_->handler_.emplace(handler.StartCall());
    }

   private:
    ClientCallTest* const test_;
  };

  void InitTest() override {
    cq_ = grpc_completion_queue_create_for_next(nullptr);
    cq_verifier_ = absl::make_unique<CqVerifier>(
        cq_, CqVerifier::FailUsingGprCrash,
        [this](
            grpc_event_engine::experimental::EventEngine::Duration max_step) {
          event_engine()->Tick(max_step);
        });
  }

  void Shutdown() override {
    if (call_ != nullptr) {
      grpc_call_unref(call_);
    }
    handler_.reset();
    grpc_completion_queue_shutdown(cq_);
    auto ev = grpc_completion_queue_next(
        cq_, gpr_inf_future(GPR_CLOCK_REALTIME), nullptr);
    CHECK_EQ(ev.type, GRPC_QUEUE_SHUTDOWN);
    grpc_completion_queue_destroy(cq_);
  }

  // Declared before call_ so created tracers outlive the call during teardown.
  const std::shared_ptr<FakeClientCallTracerFactory>
      client_call_tracer_factory_ =
          std::make_shared<FakeClientCallTracerFactory>();
  MinimalServer server_;
  grpc_completion_queue* cq_ = nullptr;
  grpc_call* call_ = nullptr;
  RefCountedPtr<TestCallDestination> destination_ =
      MakeRefCounted<TestCallDestination>(this);
  std::optional<CallHandler> handler_;
  std::unique_ptr<CqVerifier> cq_verifier_;
  int expectations_ = 0;
  std::unique_ptr<RecordingClientCallTracer> call_tracer_;
};

#define CLIENT_CALL_TEST(name) YODEL_TEST(ClientCallTest, name)

CLIENT_CALL_TEST(NoOp) { InitCall(CallOptions()); }

CLIENT_CALL_TEST(SendInitialMetadata) {
  InitCall(CallOptions());
  NewBatch(1).SendInitialMetadata({
      {"foo", "bar"},
  });
  Expect(1, true);
  TickThroughCqExpectations();
  SpawnTestSeq(
      handler(), "pull-initial-metadata",
      [this]() { return handler().PullClientInitialMetadata(); },
      [](ValueOrFailure<ClientMetadataHandle> md) {
        CHECK(md.ok());
        CHECK_NE((*md)->get_pointer(HttpPathMetadata()), nullptr);
        EXPECT_EQ((*md)->get_pointer(HttpPathMetadata())->as_string_view(),
                  kDefaultPath);
        std::string buffer;
        auto r = (*md)->GetStringValue("foo", &buffer);
        EXPECT_EQ(r, "bar");
        return Immediate(Empty{});
      });
  WaitForAllPendingWork();
}

CLIENT_CALL_TEST(SendInitialMetadataAndReceiveStatusAfterCancellation) {
  InitCall(CallOptions());
  IncomingStatusOnClient status;
  NewBatch(1).SendInitialMetadata({}).RecvStatusOnClient(status);
  SpawnTestSeq(
      handler(), "pull-initial-metadata",
      [this]() { return handler().PullClientInitialMetadata(); },
      [this](ValueOrFailure<ClientMetadataHandle> md) {
        CHECK(md.ok());
        EXPECT_EQ((*md)->get_pointer(HttpPathMetadata())->as_string_view(),
                  kDefaultPath);
        handler().PushServerTrailingMetadata(
            ServerMetadataFromStatus(GRPC_STATUS_INTERNAL, "test error"));
        return Immediate(Empty{});
      });
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_INTERNAL);
  EXPECT_EQ(status.message(), "test error");
  WaitForAllPendingWork();
}

// Test to assert unordered pending batches are executed.
CLIENT_CALL_TEST(UnorderedStart) {
  InitCall(CallOptions());
  NewBatch(1).SendMessage("hello");
  // SendMessage op is not expected to finish until the initial metadata is sent
  // and pulled.
  TickThroughCqExpectations(Duration::Seconds(1));
  NewBatch(101).SendInitialMetadata({});
  Expect(101, true);
  TickThroughCqExpectations();
  SpawnTestSeq(
      handler(), "pull-initial-metadata-then-message",
      [this]() { return handler().PullClientInitialMetadata(); },
      [](ValueOrFailure<ClientMetadataHandle> md) {
        CHECK(md.ok());
        EXPECT_EQ((*md)->get_pointer(HttpPathMetadata())->as_string_view(),
                  kDefaultPath);
        return Immediate(Empty{});
      },
      [this]() { return handler().PullMessage(); },
      [](auto msg) {
        CHECK(msg.ok());
        CHECK(msg.has_value());
        EXPECT_EQ(msg.value().payload()->JoinIntoString(), "hello");
        return Immediate(Empty{});
      });
  Expect(1, true);
  TickThroughCqExpectations();
  WaitForAllPendingWork();
}

CLIENT_CALL_TEST(SendInitialMetadataAndReceiveStatusAfterTimeout) {
  auto start = Timestamp::Now();
  InitCall(CallOptions().SetTimeout(Duration::Seconds(1)));
  IncomingStatusOnClient status;
  NewBatch(1).SendInitialMetadata({}).RecvStatusOnClient(status);
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_DEADLINE_EXCEEDED);
  ExecCtx::Get()->InvalidateNow();
  auto now = Timestamp::Now();
  EXPECT_GE(now - start, Duration::Seconds(1)) << GRPC_DUMP_ARGS(now, start);
  EXPECT_LE(now - start, Duration::Minutes(10)) << GRPC_DUMP_ARGS(now, start);
  WaitForAllPendingWork();
}

CLIENT_CALL_TEST(CancelBeforeInvoke1) {
  grpc_call_cancel(InitCall(CallOptions()), nullptr);
  IncomingStatusOnClient status;
  NewBatch(1).RecvStatusOnClient(status);
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_CANCELLED);
}

CLIENT_CALL_TEST(CancelBeforeInvoke2) {
  grpc_call_cancel(InitCall(CallOptions()), nullptr);
  IncomingStatusOnClient status;
  NewBatch(1).RecvStatusOnClient(status).SendInitialMetadata({});
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_CANCELLED);
}

CLIENT_CALL_TEST(NegativeDeadline) {
  auto start = Timestamp::Now();
  InitCall(CallOptions().SetTimeout(Duration::Seconds(-1)));
  IncomingStatusOnClient status;
  NewBatch(1).SendInitialMetadata({}).RecvStatusOnClient(status);
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_DEADLINE_EXCEEDED);
  auto now = Timestamp::Now();
  EXPECT_LE(now - start, Duration::Milliseconds(100))
      << GRPC_DUMP_ARGS(now, start);
  WaitForAllPendingWork();
}

CLIENT_CALL_TEST(RecordEndOnReceivedOkStatus) {
  InitCall(CallOptions().EnableCallTracer());
  IncomingStatusOnClient status;
  NewBatch(1).SendInitialMetadata({}).RecvStatusOnClient(status);
  SpawnTestSeq(
      handler(), "pull-initial-metadata",
      [this]() { return handler().PullClientInitialMetadata(); },
      [this](ValueOrFailure<ClientMetadataHandle> md) {
        CHECK(md.ok());
        handler().PushServerTrailingMetadata(
            ServerMetadataFromStatus(absl::OkStatus()));
        return Immediate(Empty{});
      });
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_OK);
  EXPECT_EQ(call_tracer().record_end_count(), 1);
  EXPECT_EQ(call_tracer().last_status(), absl::OkStatus());
  WaitForAllPendingWork();
}

CLIENT_CALL_TEST(RecordEndOnReceivedErrorStatus) {
  InitCall(CallOptions().EnableCallTracer());
  IncomingStatusOnClient status;
  NewBatch(1).SendInitialMetadata({}).RecvStatusOnClient(status);
  SpawnTestSeq(
      handler(), "pull-initial-metadata",
      [this]() { return handler().PullClientInitialMetadata(); },
      [this](ValueOrFailure<ClientMetadataHandle> md) {
        CHECK(md.ok());
        handler().PushServerTrailingMetadata(
            ServerMetadataFromStatus(GRPC_STATUS_INTERNAL, "test error"));
        return Immediate(Empty{});
      });
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_INTERNAL);
  EXPECT_EQ(call_tracer().record_end_count(), 1);
  EXPECT_EQ(call_tracer().last_status(), absl::InternalError("test error"));
  WaitForAllPendingWork();
}

CLIENT_CALL_TEST(RecordEndOnCancelBeforeInvoke) {
  grpc_call_cancel(InitCall(CallOptions().EnableCallTracer()), nullptr);
  IncomingStatusOnClient status;
  NewBatch(1).RecvStatusOnClient(status);
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_CANCELLED);
  EXPECT_EQ(call_tracer().record_end_count(), 1);
  EXPECT_EQ(call_tracer().last_status(), absl::CancelledError("CANCELLED"));
}

CLIENT_CALL_TEST(RecordEndOnCancelWithStatusBeforeInvoke) {
  grpc_call_cancel_with_status(InitCall(CallOptions().EnableCallTracer()),
                               GRPC_STATUS_PERMISSION_DENIED, "denied",
                               nullptr);
  IncomingStatusOnClient status;
  NewBatch(1).RecvStatusOnClient(status).SendInitialMetadata({});
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_PERMISSION_DENIED);
  EXPECT_EQ(call_tracer().record_end_count(), 1);
  EXPECT_EQ(call_tracer().last_status(), absl::PermissionDeniedError("denied"));
}

// Verifies that when a StatsPluginGroup is passed to MakeClientCall(),
// ClientCall requests a client call tracer from its stats plugins and installs
// the resulting CallSpan on the call's arena.
CLIENT_CALL_TEST(StatsPluginGroupAddsClientCallTracer) {
  // 1. Build a FakeStatsPlugin backed by GetClientCallTracerFactory() and add
  // it to a local StatsPluginGroup.
  const std::shared_ptr<FakeStatsPlugin> plugin =
      FakeStatsPluginBuilder()
          .SetClientCallTracerFactory(GetClientCallTracerFactory())
          .Build();
  GlobalStatsPluginRegistry::StatsPluginGroup stats_plugin_group;
  stats_plugin_group.AddStatsPlugin(plugin, nullptr);

  // 2. Create the ClientCall and pass it the StatsPluginGroup.
  grpc_call* const call =
      InitCall(CallOptions()
                   .SetPath(Slice::FromCopiedString("/test/service/method"))
                   .SetRegisteredMethod(true)
                   .SetStatsPluginGroup(&stats_plugin_group));

  // 3. Assert that ClientCall created a tracer with the correct method path
  // and registration and installed it on the call's arena.
  const FakeClientCallTracer* const tracer =
      GetClientCallTracerFactory()->GetLastFakeClientCallTracer();
  ASSERT_NE(tracer, nullptr);
  EXPECT_EQ(tracer->GetPath(), "/test/service/method");
  EXPECT_TRUE(tracer->GetRegisteredMethod());
  EXPECT_NE(grpc_call_get_arena(call)->GetContext<CallSpan>(), nullptr);
}

// Verifies that when no StatsPluginGroup is passed (as for DirectChannel and
// LameChannel), ClientCall is created cleanly without creating or installing a
// client call tracer.
CLIENT_CALL_TEST(NoStatsPluginGroup) {
  // 1. Create the ClientCall without a StatsPluginGroup.
  grpc_call* const call =
      InitCall(CallOptions()
                   .SetPath(Slice::FromCopiedString("/test/service/method"))
                   .SetRegisteredMethod(false));

  // 2. Assert that no call tracer was created or installed on the call's arena.
  EXPECT_EQ(GetClientCallTracerFactory()->GetLastFakeClientCallTracer(),
            nullptr);
  EXPECT_EQ(grpc_call_get_arena(call)->GetContext<CallSpan>(), nullptr);
}

TEST(ClientCallTest, NoOpRegression1) {
  NoOp(ParseTestProto(
      R"pb(event_engine_actions {
             assign_ports: 4294967285
             connections { write_size: 1 write_size: 0 write_size: 2147483647 }
           }
      )pb"));
}

// Verifies deadline propagation when the parent deadline is tighter than an
// infinite or finite child deadline, when caller-supplied grpc-timeout metadata
// is present, and when GRPC_PROPAGATE_DEADLINE is cleared: outgoing
// GrpcTimeoutMetadata carries the effective send_deadline() without being
// overwritten by caller metadata, while local timers arm only for the caller's
// own finite deadline (matching FilterStackCall).
CLIENT_CALL_TEST(DeadlinePropagation) {
  struct Case {
    const char* name;
    Duration parent_timeout;
    std::optional<Duration> child_timeout;
    uint32_t mask;
    std::optional<absl::string_view> caller_timeout_header;
    std::optional<int> expected_run_after;
    bool expect_child_local_deadline;
    bool expect_parent_wire_timeout;
  };
  const std::vector<Case> cases = {
      {"parent_tighter_than_infinite_own", Duration::Seconds(5), std::nullopt,
       GRPC_PROPAGATE_DEFAULTS, std::nullopt, 0, false, true},
      {"parent_tighter_than_finite_own", Duration::Hours(12),
       Duration::Hours(24), GRPC_PROPAGATE_DEFAULTS, std::nullopt, std::nullopt,
       true, true},
      {"caller_longer_grpc_timeout_header", Duration::Seconds(5), std::nullopt,
       GRPC_PROPAGATE_DEFAULTS, "100S", 0, false, true},
      {"caller_invalid_grpc_timeout_header", Duration::Seconds(5), std::nullopt,
       GRPC_PROPAGATE_DEFAULTS, "not-a-timeout", 0, false, true},
      {"deadline_bit_cleared", Duration::Seconds(5), std::nullopt,
       GRPC_PROPAGATE_DEFAULTS & ~GRPC_PROPAGATE_DEADLINE, std::nullopt, 0,
       false, false},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    const Timestamp parent_deadline = Timestamp::Now() + c.parent_timeout;
    auto parent = MakeParentCall(parent_deadline);
    const Timestamp child_start = Timestamp::Now();
    CallOptions opts;
    opts.SetParentCall(parent.get(), c.mask);
    if (c.child_timeout.has_value()) {
      opts.SetTimeout(*c.child_timeout);
    }
    grpc_call* child = nullptr;
    const int run_after_calls =
        CountRunAfterDuring([&]() { child = InitCall(opts); });
    if (c.expected_run_after.has_value()) {
      EXPECT_EQ(run_after_calls, *c.expected_run_after);
    }
    EXPECT_EQ(Call::FromC(child)->deadline(),
              c.expect_child_local_deadline ? child_start + *c.child_timeout
                                            : Timestamp::InfFuture());
    const std::optional<Timestamp> expected_wire =
        c.expect_parent_wire_timeout ? std::optional<Timestamp>(parent_deadline)
                                     : std::nullopt;
    if (c.caller_timeout_header.has_value()) {
      ExpectOutgoingTimeout(expected_wire,
                            {{"grpc-timeout", *c.caller_timeout_header}});
    } else {
      ExpectOutgoingTimeout(expected_wire);
    }
    UnrefCall();
    ResetHandler();
  }
}

// Verifies that cancelling a started child without RECV_STATUS_ON_CLIENT
// resets its deadline both eagerly and again inside the queued CancelWithError
// lambda (covering a concurrent UpdateDeadline() on the call Party, such as
// ApplyServiceConfigToCall(), before the queued cancel runs) so the child
// arena is not pinned until expiry.
CLIENT_CALL_TEST(StartedChildCancelResetsDeadlineArmedOnPartyBeforeCancelRuns) {
#ifndef GRPC_MAXIMIZE_THREADYNESS
  const Timestamp start = Timestamp::Now();
#endif
  std::atomic<bool> child_arena_destroyed{false};
  grpc_call* child = InitCall(CallOptions().SetTimeout(Duration::Hours(1)));
  grpc_call_get_arena(child)->ManagedNew<ArenaDestroyFlag>(
      &child_arena_destroyed);
  NewBatch(1).SendInitialMetadata({});
  Expect(1, true);
  TickThroughCqExpectations();
  ASSERT_TRUE(has_handler());
  // Run inside the call's Party lock so grpc_call_cancel() runs its eager
  // ResetDeadline() and queues SpawnInfallible("CancelWithError") behind this
  // active Party poll; arming a deadline immediately afterward simulates a
  // concurrent ApplyServiceConfigToCall() before the queued cancel executes.
  SpawnTestSeq(
      handler(), "race-update-deadline-before-queued-cancel",
      [child]() {
        EXPECT_NE(Call::FromC(child)->deadline(), Timestamp::InfFuture());
        EXPECT_EQ(grpc_call_cancel(child, nullptr), GRPC_CALL_OK);
        EXPECT_EQ(Call::FromC(child)->deadline(), Timestamp::InfFuture());
        Call::FromC(child)
            ->UpdateDeadline(Timestamp::Now() + Duration::Hours(1))
            .IgnoreError();
        return Immediate(Empty{});
      },
      [this]() { return handler().WasCancelled(); },
      [](bool was_cancelled) {
        EXPECT_TRUE(was_cancelled);
        return Immediate(Empty{});
      });
  WaitForAllPendingWork();
  EXPECT_EQ(Call::FromC(child)->deadline(), Timestamp::InfFuture());
  UnrefCall();
  ResetHandler();
  TickUntilTrue(
      [&]() { return child_arena_destroyed.load(std::memory_order_acquire); });
#ifndef GRPC_MAXIMIZE_THREADYNESS
  ExecCtx::Get()->InvalidateNow();
  EXPECT_LT(Timestamp::Now() - start, Duration::Minutes(30));
#endif
}

// Verifies that a child of an already-completed parent is cancelled immediately
// without arming a deadline timer, both with a past own deadline under
// GRPC_PROPAGATE_DEFAULTS (testing the !parent->Completed() guard) and with
// both a past deadline and an unpaired census bit.
CLIENT_CALL_TEST(AlreadyCompletedParentCancelsChild) {
  struct Case {
    const char* name;
    std::optional<Duration> parent_timeout;
    uint32_t mask;
  };
  for (const auto& c : std::vector<Case>{
           {"defaults_past_own_deadline", std::nullopt,
            GRPC_PROPAGATE_DEFAULTS},
           {"past_deadlines_and_unpaired_census_bit", Duration::Seconds(-1),
            GRPC_PROPAGATE_DEADLINE | GRPC_PROPAGATE_CENSUS_STATS_CONTEXT},
       }) {
    SCOPED_TRACE(c.name);
    const Timestamp parent_deadline =
        c.parent_timeout.has_value() ? Timestamp::Now() + *c.parent_timeout
                                     : Timestamp::InfFuture();
    auto parent = MakeParentCall(parent_deadline);
    CompleteParent(parent.get());
    EXPECT_EQ(CountRunAfterDuring([&]() {
                InitCall(CallOptions()
                             .SetTimeout(Duration::Seconds(-1))
                             .SetParentCall(parent.get(), c.mask));
              }),
              0);
    ExpectTerminalStatus(GRPC_STATUS_CANCELLED, "CANCELLED",
                         /*send_initial_metadata=*/false);
    EXPECT_FALSE(has_handler());
    UnrefCall();
  }
}

// Verifies that setting a census propagation bit without its pair fails the
// call with wrapped UNKNOWN ("Call creation failed"), beats an expired caller
// deadline, does not copy census_context, and arms no deadline timer.
CLIENT_CALL_TEST(UnpairedCensusBitFailsWithUnknown) {
  int dummy_census = 0;
  auto parent = MakeParentCall();
  grpc_call_get_arena(parent.get())
      ->SetContext<census_context>(
          reinterpret_cast<census_context*>(&dummy_census));
  grpc_call* child = nullptr;
  EXPECT_EQ(CountRunAfterDuring([&]() {
              child = InitCall(
                  CallOptions()
                      .SetTimeout(Duration::Seconds(-1))
                      .SetParentCall(parent.get(),
                                     GRPC_PROPAGATE_DEADLINE |
                                         GRPC_PROPAGATE_CENSUS_STATS_CONTEXT)
                      .EnableCallTracer());
            }),
            0);
  EXPECT_EQ(grpc_call_get_arena(child)->GetContext<census_context>(), nullptr);
  ExpectTerminalStatus(
      GRPC_STATUS_UNKNOWN,
      "Call creation failed (Census context propagation requested without "
      "Census tracing propagation)");
  EXPECT_FALSE(has_handler());
  EXPECT_EQ(call_tracer().record_end_count(), 1);
  EXPECT_EQ(call_tracer().last_status().code(), absl::StatusCode::kUnknown);
  UnrefCall();
}

// Verifies that InitParent() runs before AddClientCallTracers() when both
// census bits are set, and that the child arena retains parent->arena() until
// the child arena itself is destroyed after both calls are unreffed.
CLIENT_CALL_TEST(PropagatesCensusContextBeforeAddClientCallTracers) {
  int dummy_census = 0;
  auto* expected_census = reinterpret_cast<census_context*>(&dummy_census);
  std::atomic<bool> parent_arena_destroyed{false};
  std::atomic<bool> child_arena_destroyed{false};
  auto parent = MakeParentCall(Timestamp::InfFuture(), &parent_arena_destroyed);
  grpc_call_get_arena(parent.get())
      ->SetContext<census_context>(expected_census);

  census_context* observed_census = nullptr;
  bool called = false;
  auto plugin =
      std::make_shared<ContextCapturingStatsPlugin>(&observed_census, &called);
  GlobalStatsPluginRegistry::StatsPluginGroup stats_plugin_group;
  stats_plugin_group.AddStatsPlugin(plugin, nullptr);

  grpc_call* child =
      InitCall(CallOptions()
                   .SetParentCall(parent.get(),
                                  GRPC_PROPAGATE_CENSUS_STATS_CONTEXT |
                                      GRPC_PROPAGATE_CENSUS_TRACING_CONTEXT)
                   .SetStatsPluginGroup(&stats_plugin_group));
  EXPECT_TRUE(called);
  EXPECT_EQ(observed_census, expected_census);

  grpc_call_get_arena(child)->ManagedNew<ArenaDestroyFlag>(
      &child_arena_destroyed);
  NewBatch(1).SendInitialMetadata({});
  Expect(1, true);
  TickThroughCqExpectations();
  ASSERT_TRUE(has_handler());
  UnrefCall();
  parent.reset();
  WaitForAllPendingWork();
  EXPECT_FALSE(parent_arena_destroyed.load(std::memory_order_acquire));
  EXPECT_EQ(handler().arena()->GetContext<census_context>(), expected_census);
  ResetHandler();
  TickUntilTrue([&]() {
    return child_arena_destroyed.load(std::memory_order_acquire) &&
           parent_arena_destroyed.load(std::memory_order_acquire);
  });
  WaitForAllPendingWork();
}

// Verifies end-to-end parent propagation between a real Call-V3 ServerCall and
// Call-V3 ClientCall children: deadline inheritance, cancellation propagation
// from inside ServerCall's Party to kStarted and UnorderedStart* children
// while leaving a non-inheriting sibling alive, immediate cancellation of a
// child created after ServerCall completes, parent lifetime until the last
// child unrefs, and no parent-arena retention when census_context is null.
CLIENT_CALL_TEST(RealServerCallParentPropagatesDeadlineAndCancellation) {
  std::atomic<bool> parent_arena_destroyed{false};
  const Timestamp parent_deadline = Timestamp::Now() + Duration::Hours(1);
  auto parent = MakeParentCall(parent_deadline, &parent_arena_destroyed);
  auto dest = MakeRefCounted<SinkDestination>();

  auto make_child = [&](uint32_t mask = GRPC_PROPAGATE_DEFAULTS) {
    return CreateStandaloneCall(CallOptions().SetParentCall(parent.get(), mask),
                                dest);
  };

  IncomingCloseOnServer close;
  NewBatch(parent.get(), 1).RecvCloseOnServer(close);

  // Child 1: kStarted (SEND_INITIAL_METADATA + RECV_STATUS_ON_CLIENT).
  grpc_call* started_child = make_child();
  IncomingStatusOnClient started_status;
  NewBatch(started_child, 2)
      .SendInitialMetadata({})
      .RecvStatusOnClient(started_status);
  ASSERT_EQ(dest->handlers_.size(), 1u);
  std::atomic<bool> md_checked{false};
  SpawnTestSeq(
      dest->handlers_[0], "check-propagated-deadline",
      [&dest]() { return dest->handlers_[0].PullClientInitialMetadata(); },
      [parent_deadline, &md_checked](ValueOrFailure<ClientMetadataHandle> md) {
        CHECK(md.ok());
        EXPECT_EQ((*md)->get(GrpcTimeoutMetadata()), parent_deadline);
        md_checked.store(true, std::memory_order_release);
        return Immediate(Empty{});
      });
  TickUntilTrue([&]() { return md_checked.load(std::memory_order_acquire); });
  WaitForAllPendingWork();

  // Child 2: UnorderedStart* (RECV_STATUS_ON_CLIENT only, not yet started).
  grpc_call* unordered_child = make_child();
  IncomingStatusOnClient unordered_status;
  NewBatch(unordered_child, 3).RecvStatusOnClient(unordered_status);
  EXPECT_EQ(dest->handlers_.size(), 1u);

  // Child 3: cancellation propagation cleared; must survive parent cancel.
  grpc_call* no_cancel_child =
      make_child(GRPC_PROPAGATE_DEFAULTS & ~GRPC_PROPAGATE_CANCELLATION);
  IncomingStatusOnClient no_cancel_status;
  NewBatch(no_cancel_child, 4)
      .SendInitialMetadata({})
      .RecvStatusOnClient(no_cancel_status);
  ASSERT_EQ(dest->handlers_.size(), 2u);

  // Cancelling parent runs RECV_CLOSE_ON_SERVER ->
  // PropagateCancellationToChildren() inside ServerCall's Party, cancelling
  // both kStarted (nested Party wakeup) and UnorderedStart* (inline delete).
  EXPECT_EQ(grpc_call_cancel(parent.get(), nullptr), GRPC_CALL_OK);
  Expect(1, true);
  Expect(2, true);
  Expect(3, true);
  TickThroughCqExpectations();
  EXPECT_TRUE(close.was_cancelled());
  EXPECT_EQ(started_status.status(), GRPC_STATUS_CANCELLED);
  EXPECT_EQ(started_status.message(), "CANCELLED");
  EXPECT_EQ(unordered_status.status(), GRPC_STATUS_CANCELLED);
  EXPECT_EQ(unordered_status.message(), "CANCELLED");

  // Child 4: created after ServerCall::Completed() is true.
  grpc_call* post_complete_child = make_child();
  IncomingStatusOnClient post_complete_status;
  NewBatch(post_complete_child, 5).RecvStatusOnClient(post_complete_status);
  Expect(5, true);
  TickThroughCqExpectations();
  EXPECT_EQ(post_complete_status.status(), GRPC_STATUS_CANCELLED);

  // Drop parent's external ref early; remaining children keep it alive.
  parent.reset();
  WaitForAllPendingWork();
  EXPECT_FALSE(parent_arena_destroyed.load(std::memory_order_acquire));

  SpawnTestSeq(dest->handlers_[1], "finish-non-inheriting", [&dest]() {
    dest->handlers_[1].PushServerTrailingMetadata(
        ServerMetadataFromStatus(absl::OkStatus()));
    return Immediate(Empty{});
  });
  Expect(4, true);
  TickThroughCqExpectations();
  EXPECT_EQ(no_cancel_status.status(), GRPC_STATUS_OK);

  grpc_call_unref(unordered_child);
  grpc_call_unref(post_complete_child);
  grpc_call_unref(started_child);
  WaitForAllPendingWork();
  EXPECT_FALSE(parent_arena_destroyed.load(std::memory_order_acquire));
  grpc_call_unref(no_cancel_child);
  // With null census_context, parent's arena drops once all children unref,
  // even while dest->handlers_ still keeps the child arenas alive.
  WaitForAllPendingWork();
  TickUntilTrue([&]() {
    return parent_arena_destroyed.load(std::memory_order_acquire);
  });
  dest->handlers_.clear();
  WaitForAllPendingWork();
}

// Verifies that Call::PropagateCancellationToChildren() does not self-deadlock
// on child_list_mu when inline callback-CQ delivery unrefs the child, unrefs a
// not-yet-cancelled sibling, and drops the parent's external ref during
// ClientCall::CancelWithError() (both started and unordered-start states).
TEST(ClientCallTest, CallbackCqInlineUnrefDoesNotDeadlock) {
  if (!IsEventEngineClientEnabled()) GTEST_SKIP();
  class Runner final : public ClientCallTest {
   public:
    Runner(bool start_call, const fuzzing_event_engine::Actions& actions,
           absl::BitGenRef rng)
        : ClientCallTest(actions, rng), start_call_(start_call) {}

   private:
    void TestImpl() override {
      struct OpFunctor : public grpc_completion_queue_functor {
        OpFunctor() { grpc_metadata_array_init(&trailing_md); }
        ~OpFunctor() {
          grpc_slice_unref(status_details);
          grpc_metadata_array_destroy(&trailing_md);
        }
        grpc_metadata_array trailing_md{};
        grpc_slice status_details = grpc_empty_slice();
        grpc_call* child = nullptr;
        grpc_call* sibling = nullptr;
        CallPtr* parent = nullptr;
        std::atomic<bool> done{false};
        grpc_status_code status = GRPC_STATUS_OK;
      };
      struct ShutdownFunctor : public grpc_completion_queue_functor {
        absl::Notification done;
      };
      ShutdownFunctor shutdown_functor;
      shutdown_functor.functor_run = [](grpc_completion_queue_functor* f, int) {
        static_cast<ShutdownFunctor*>(f)->done.Notify();
      };
      shutdown_functor.inlineable = true;
      grpc_completion_queue* cb_cq =
          grpc_completion_queue_create_for_callback(&shutdown_functor, nullptr);

      auto dest = MakeRefCounted<SinkDestination>();
      std::atomic<bool> parent_arena_destroyed{false};
      auto parent =
          MakeParentCall(Timestamp::InfFuture(), &parent_arena_destroyed);
      grpc_call* raw_parent = parent.get();
      auto make_child = [&]() {
        return CreateStandaloneCall(
            CallOptions().SetParentCall(raw_parent, GRPC_PROPAGATE_DEFAULTS),
            dest, cb_cq);
      };
      grpc_call* child1 = make_child();
      grpc_call* child2 = make_child();

      {
        OpFunctor op1;
        op1.child = child1;
        op1.sibling = child2;
        op1.parent = &parent;
        op1.functor_run = [](grpc_completion_queue_functor* f, int) {
          auto* self = static_cast<OpFunctor*>(f);
          // Unref child1 inline inside callback-CQ completion to catch any
          // self-deadlock on child_list_mu, also unref not-yet-cancelled
          // sibling child2 (exercising InternalRef("propagate_cancel")) and
          // drop parent's external ref (confirming
          // PropagateCancellationToChildren does not touch parent after
          // releasing child_list_mu).
          grpc_call_unref(std::exchange(self->child, nullptr));
          grpc_call_unref(std::exchange(self->sibling, nullptr));
          self->parent->reset();
          self->done.store(true, std::memory_order_release);
        };
        op1.inlineable = false;

        OpFunctor op2;
        op2.functor_run = [](grpc_completion_queue_functor* f, int) {
          static_cast<OpFunctor*>(f)->done.store(true,
                                                 std::memory_order_release);
        };
        op2.inlineable = false;

        auto start_recv = [&](grpc_call* c, OpFunctor* op) {
          grpc_op ops[2] = {};
          size_t nops = 0;
          if (start_call_) {
            ops[nops++].op = GRPC_OP_SEND_INITIAL_METADATA;
          }
          ops[nops].op = GRPC_OP_RECV_STATUS_ON_CLIENT;
          ops[nops].data.recv_status_on_client.trailing_metadata =
              &op->trailing_md;
          ops[nops].data.recv_status_on_client.status = &op->status;
          ops[nops].data.recv_status_on_client.status_details =
              &op->status_details;
          ++nops;
          CHECK_EQ(grpc_call_start_batch(c, ops, nops, op, nullptr),
                   GRPC_CALL_OK);
        };
        start_recv(child1, &op1);
        start_recv(child2, &op2);

        IncomingCloseOnServer close;
        NewBatch(raw_parent, 1).RecvCloseOnServer(close);
        EXPECT_EQ(grpc_call_cancel(raw_parent, nullptr), GRPC_CALL_OK);
#ifndef GRPC_MAXIMIZE_THREADYNESS
        if (!start_call_) {
          // Unordered-start children bypass Party scheduling and invoke
          // op1/op2 synchronously inside PropagateCancellationToChildren()
          // (whereas started children are queued behind ServerCall's active
          // Party and drained below).
          EXPECT_TRUE(op1.done.load(std::memory_order_acquire));
          EXPECT_TRUE(op2.done.load(std::memory_order_acquire));
        }
#endif
        Expect(1, true);
        TickThroughCqExpectations();
        EXPECT_TRUE(close.was_cancelled());
        TickUntilTrue([&]() {
          return op1.done.load(std::memory_order_acquire) &&
                 op2.done.load(std::memory_order_acquire);
        });
        EXPECT_EQ(op1.status, GRPC_STATUS_CANCELLED);
        EXPECT_EQ(op2.status, GRPC_STATUS_CANCELLED);
      }
      WaitForAllPendingWork();
      TickUntilTrue([&]() {
        return parent_arena_destroyed.load(std::memory_order_acquire);
      });
      dest->handlers_.clear();
      grpc_completion_queue_shutdown(cb_cq);
      ASSERT_TRUE(shutdown_functor.done.WaitForNotificationWithTimeout(
          absl::Seconds(30)));
      grpc_completion_queue_destroy(cb_cq);
    }

    bool start_call_;
  };
#ifndef GRPC_EXPERIMENTS_ARE_FINAL
  struct ScopedExperiment {
    ScopedExperiment() {
      // Clear any stale ConfigVars::Overrides left by preceding YODEL_TEST
      // fuzz iterations while preserving real CLI/env experiment settings.
      ConfigVars::SetOverrides(ConfigVars::Overrides{});
      ConfigVars::Overrides overrides;
      const absl::string_view existing = ConfigVars::Get().Experiments();
      overrides.experiments =
          existing.empty()
              ? "use_call_event_engine_in_completion_queue"
              : absl::StrCat(existing,
                             ",use_call_event_engine_in_completion_queue");
      ConfigVars::SetOverrides(overrides);
      TestOnlyReloadExperimentsFromConfigVariables();
    }
    ~ScopedExperiment() {
      ConfigVars::SetOverrides(ConfigVars::Overrides{});
      TestOnlyReloadExperimentsFromConfigVariables();
    }
  } scoped_experiment;
  ASSERT_TRUE(IsUseCallEventEngineInCompletionQueueEnabled());
#else
  if (!IsUseCallEventEngineInCompletionQueueEnabled()) GTEST_SKIP();
#endif
  for (bool start_call : {false, true}) {
    SCOPED_TRACE(start_call ? "started" : "unordered");
    yodel::Msg msg;
    ProtoBitGen bitgen(msg.rng());
    Runner runner(start_call, msg.event_engine_actions(), bitgen);
    runner.RunTest();
  }
}

}  // namespace grpc_core

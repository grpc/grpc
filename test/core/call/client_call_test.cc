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
#include <grpc/grpc.h>
#include <grpc/status.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "src/core/call/metadata.h"
#include "src/core/channelz/channelz.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/surface/call.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "test/core/call/batch_builder.h"
#include "test/core/call/yodel/yodel_test.h"
#include "test/core/test_util/fake_stats_plugin.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/status/status.h"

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
    channelz::ChannelNode* GetChannelzChannel() const {
      return channelz_channel_;
    }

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

    CallOptions& SetChannelzChannel(
        channelz::ChannelNode* const channelz_channel) {
      channelz_channel_ = channelz_channel;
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
    channelz::ChannelNode* channelz_channel_ = nullptr;
  };

  grpc_call* InitCall(const CallOptions& options) {
    CHECK_EQ(call_, nullptr);
    RefCountedPtr<Arena> arena = SimpleArenaAllocator()->MakeArena();
    arena->SetContext<grpc_event_engine::experimental::EventEngine>(
        event_engine().get());
    if (options.enable_call_tracer()) {
      call_tracer_ = std::make_unique<RecordingClientCallTracer>();
      SetClientCallTracer(arena.get(), {call_tracer_.get()});
    }
    call_ = MakeClientCall(
        nullptr, 0u, cq_, options.GetPath(), options.GetAuthority(),
        options.GetRegisteredMethod(), options.GetTimeout() + Timestamp::Now(),
        options.GetCompressionOptions(), std::move(arena), destination_,
        options.GetStatsPluginGroup(), options.GetChannelzChannel());
    return call_;
  }

  const RecordingClientCallTracer& call_tracer() const {
    CHECK_NE(call_tracer_, nullptr);
    return *call_tracer_;
  }

  BatchBuilder NewBatch(int tag) {
    return BatchBuilder(call_, cq_verifier_.get(), tag);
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

// Verifies that ClientCall records calls_started on creation and
// calls_succeeded when the call completes with GRPC_STATUS_OK.
CLIENT_CALL_TEST(ChannelzRecordsCallSucceeded) {
  RefCountedPtr<channelz::ChannelNode> channelz_node =
      MakeRefCounted<channelz::ChannelNode>("test_target", 0u,
                                            /*is_internal_channel=*/false);
  InitCall(CallOptions().SetChannelzChannel(channelz_node.get()));
  const channelz::CallCounts counts_after_start =
      channelz_node->GetCallCounts();
  EXPECT_EQ(counts_after_start.calls_started, 1);
  EXPECT_EQ(counts_after_start.calls_succeeded, 0);
  EXPECT_EQ(counts_after_start.calls_failed, 0);

  IncomingStatusOnClient status;
  NewBatch(1).SendInitialMetadata({}).RecvStatusOnClient(status);
  SpawnTestSeq(
      handler(), "pull-initial-metadata",
      [this]() { return handler().PullClientInitialMetadata(); },
      [this](ValueOrFailure<ClientMetadataHandle> md) {
        EXPECT_TRUE(md.ok());
        handler().PushServerTrailingMetadata(
            ServerMetadataFromStatus(absl::OkStatus()));
        return Immediate(Empty{});
      });
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_OK);

  const channelz::CallCounts counts_after_end = channelz_node->GetCallCounts();
  EXPECT_EQ(counts_after_end.calls_started, 1);
  EXPECT_EQ(counts_after_end.calls_succeeded, 1);
  EXPECT_EQ(counts_after_end.calls_failed, 0);
  WaitForAllPendingWork();
}

// Verifies that ClientCall records calls_failed when the call completes with a
// non-OK status from the server.
CLIENT_CALL_TEST(ChannelzRecordsCallFailedOnErrorStatus) {
  RefCountedPtr<channelz::ChannelNode> channelz_node =
      MakeRefCounted<channelz::ChannelNode>("test_target", 0u,
                                            /*is_internal_channel=*/false);
  InitCall(CallOptions().SetChannelzChannel(channelz_node.get()));

  IncomingStatusOnClient status;
  NewBatch(1).SendInitialMetadata({}).RecvStatusOnClient(status);
  SpawnTestSeq(
      handler(), "pull-initial-metadata",
      [this]() { return handler().PullClientInitialMetadata(); },
      [this](ValueOrFailure<ClientMetadataHandle> md) {
        EXPECT_TRUE(md.ok());
        handler().PushServerTrailingMetadata(
            ServerMetadataFromStatus(GRPC_STATUS_INTERNAL, "test error"));
        return Immediate(Empty{});
      });
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_INTERNAL);

  const channelz::CallCounts counts = channelz_node->GetCallCounts();
  EXPECT_EQ(counts.calls_started, 1);
  EXPECT_EQ(counts.calls_succeeded, 0);
  EXPECT_EQ(counts.calls_failed, 1);
  WaitForAllPendingWork();
}

// Verifies that ClientCall records calls_failed when the call is cancelled
// before SendInitialMetadata (exercising the OnCancelFactory path).
CLIENT_CALL_TEST(ChannelzRecordsCallFailedOnCancelBeforeInvoke) {
  RefCountedPtr<channelz::ChannelNode> channelz_node =
      MakeRefCounted<channelz::ChannelNode>("test_target", 0u,
                                            /*is_internal_channel=*/false);
  grpc_call* const call =
      InitCall(CallOptions().SetChannelzChannel(channelz_node.get()));
  grpc_call_cancel(call, nullptr);

  IncomingStatusOnClient status;
  NewBatch(1).RecvStatusOnClient(status);
  Expect(1, true);
  TickThroughCqExpectations();
  EXPECT_EQ(status.status(), GRPC_STATUS_CANCELLED);

  const channelz::CallCounts counts = channelz_node->GetCallCounts();
  EXPECT_EQ(counts.calls_started, 1);
  EXPECT_EQ(counts.calls_succeeded, 0);
  EXPECT_EQ(counts.calls_failed, 1);
}

TEST(ClientCallTest, NoOpRegression1) {
  NoOp(ParseTestProto(
      R"pb(event_engine_actions {
             assign_ports: 4294967285
             connections { write_size: 1 write_size: 0 write_size: 2147483647 }
           }
      )pb"));
}

}  // namespace grpc_core

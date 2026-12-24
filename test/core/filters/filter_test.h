// Copyright 2023 gRPC authors.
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

#ifndef GRPC_TEST_CORE_FILTERS_FILTER_TEST_H
#define GRPC_TEST_CORE_FILTERS_FILTER_TEST_H

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/memory_allocator.h>
#include <stddef.h>
#include <stdint.h>

#include <initializer_list>
#include <memory>
#include <optional>
#include <utility>

#include "src/core/call/call_destination.h"
#include "src/core/call/call_spine.h"
#include "src/core/call/interception_chain.h"
#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/filter/filter_args.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/service_config/service_config.h"
#include "src/core/util/ref_counted_ptr.h"
#include "test/core/call/yodel/yodel_test.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

// FilterTest: the test harness for filters and interceptors written against
// the v3 filter API.
//
// A stack is built with `InterceptionChainBuilder` -- the same builder
// production code uses -- so the harness can host both v3 filters (a class with
// a nested `Call`) and v3 interceptors (a subclass of `Interceptor`). The chain
// bottoms out in a destination owned by the harness that queues up every call
// started through it, which is what lets us test interceptors that create more
// than one child call.
//
// Because it is built on the yodel harness, every test is also a fuzz target:
// the FuzzingEventEngine perturbs scheduling and event interleaving across
// runs.
//
// A test suite is a class deriving from FilterTest; individual tests are
// declared with FILTER_TEST(suite, name), which reads like TEST_F():
//
//   class MyFilterTest : public FilterTest {
//    protected:
//     using FilterTest::FilterTest;  // required: FILTER_TEST() constructs this
//
//     absl::Status Init() { return CreateFilterChain<MyFilter>(MyArgs()); }
//   };
//
//   FILTER_TEST(MyFilterTest, UnaryRpc) {
//     ASSERT_TRUE(Init().ok());
//     StartCallForFilter(NewClientMetadata());
//     PushClientMessage(NewMessage("hello"));
//     PushClientHalfClose();
//     EXPECT_THAT(PullClientMessage().value(), HasMessagePayload("hello"));
//     PushServerTrailingMetadata(ServerMetadataFromStatus(...));
//     EXPECT_THAT(**PullServerTrailingMetadata(), HasMetadataResult(...));
//     WaitForAllPendingWork();
//   }
//
// Interceptors may create more than one child call: use StartCall() plus
// GetNextHandler() and pass each handler to the explicit-handler overloads.
class FilterTest : public YodelTest {
 protected:
  using YodelTest::YodelTest;

  // Building the stack under test

  // Build a stack containing exactly the one filter or interceptor under test.
  // Returns the build status so tests can assert on construction failures.
  // Must be called exactly once, before starting a call.
  template <typename Filter>
  absl::Status CreateFilterChain(
      const ChannelArgs& args = ChannelArgs(),
      RefCountedPtr<const FilterConfig> config = nullptr) {
    is_client_ = !args.GetBool(GRPC_ARG_IS_SERVER_FILTER_STACK).value_or(false);
    InterceptionChainBuilder builder(WithTestChannelArgs(args));
    builder.Add<Filter>(std::move(config));
    return FinishInitChannel(builder);
  }

  // Starting calls

  // Start a call through the stack under test and return the client end of it.
  // Only the initiator is returned: an interceptor may start any number of
  // child calls (or none), so handlers are collected separately by
  // GetNextHandler(). Does not affect the implicit initiator/handler, so it
  // may be called more than once to run multiple concurrent calls through the
  // stack under test.
  CallInitiator StartCall(ClientMetadataHandle client_initial_metadata);

  // Return the handler for the next call started against the bottom of the
  // stack, or std::nullopt if none shows up.
  std::optional<CallHandler> GetNextHandler(
      grpc_event_engine::experimental::EventEngine::Duration timeout =
          std::chrono::seconds(30));

  // Convenience for the filter case, where a call always creates exactly one
  // child call: StartCall() followed by one GetNextHandler(). Sets the
  // implicit initiator and handler. May be called only once per test.
  void StartCallForFilter(ClientMetadataHandle client_initial_metadata);

  void CloseCallHandles() {
    initiator_.reset();
    handler_.reset();
  }

  void CancelCall() {
    if (initiator_.has_value()) {
      initiator_->SpawnCancel();
    }
  }

  // Driving the six call operations.
  //
  // Push*() is asynchronous and serializes operations onto the call's party in
  // FIFO order.
  //
  // Pull*() is synchronous and ticks the event engine until the value arrives.
  //
  // Every method comes in two forms: one that takes the initiator or handler
  // explicitly (needed when there is more than one child call, e.g. testing an
  // interceptor that retries) and one that acts on the implicit initiator or
  // handler set by StartCall()/StartCallForFilter()/GetNextHandler().

  // Initiator operations: push the client's request, pull the server's
  // response.
  void PushClientMessage(CallInitiator initiator, MessageHandle message);
  void PushClientMessage(MessageHandle message) {
    PushClientMessage(*initiator_, std::move(message));
  }
  void PushClientHalfClose(CallInitiator initiator);
  void PushClientHalfClose() { PushClientHalfClose(*initiator_); }
  // nullopt for the trailers-only case (no separate initial metadata).
  ValueOrFailure<std::optional<ServerMetadataHandle>> PullServerInitialMetadata(
      CallInitiator initiator);
  ValueOrFailure<std::optional<ServerMetadataHandle>>
  PullServerInitialMetadata() {
    return PullServerInitialMetadata(*initiator_);
  }
  ServerToClientNextMessage PullServerMessage(CallInitiator initiator);
  ServerToClientNextMessage PullServerMessage() {
    return PullServerMessage(*initiator_);
  }
  ValueOrFailure<ServerMetadataHandle> PullServerTrailingMetadata(
      CallInitiator initiator);
  ValueOrFailure<ServerMetadataHandle> PullServerTrailingMetadata() {
    return PullServerTrailingMetadata(*initiator_);
  }
  // As above, but returns the call's status, for tests that only care about it.
  absl::Status PullServerTrailingStatus(CallInitiator initiator);
  absl::Status PullServerTrailingStatus() {
    return PullServerTrailingStatus(*initiator_);
  }

  // Handler operations: pull the client's request, push the server's
  // response.
  ValueOrFailure<ClientMetadataHandle> PullClientInitialMetadata(
      CallHandler handler);
  ValueOrFailure<ClientMetadataHandle> PullClientInitialMetadata() {
    return PullClientInitialMetadata(*handler_);
  }
  // As PullClientInitialMetadata(), but only starts the pull. For filters whose
  // OnClientInitialMetadata() hook, which the pull triggers, waits for
  // something that the test has to do first. Returns a promise for the result,
  // to be passed to TickUntil().
  absl::AnyInvocable<Poll<ValueOrFailure<ClientMetadataHandle>>()>
  StartPullClientInitialMetadata(CallHandler handler);
  ClientToServerNextMessage PullClientMessage(CallHandler handler);
  ClientToServerNextMessage PullClientMessage() {
    return PullClientMessage(*handler_);
  }
  // As PullClientMessage(), but only starts the pull. For tests that check that
  // the filter holds the message until the test does something else. Returns a
  // promise for the result, to be passed to TickUntil().
  absl::AnyInvocable<Poll<ClientToServerNextMessage>()> StartPullClientMessage(
      CallHandler handler);
  void PushServerInitialMetadata(CallHandler handler, ServerMetadataHandle md);
  void PushServerInitialMetadata(ServerMetadataHandle md) {
    PushServerInitialMetadata(*handler_, std::move(md));
  }
  void PushServerMessage(CallHandler handler, MessageHandle message);
  void PushServerMessage(MessageHandle message) {
    PushServerMessage(*handler_, std::move(message));
  }
  void PushServerTrailingMetadata(CallHandler handler, ServerMetadataHandle md);
  void PushServerTrailingMetadata(ServerMetadataHandle md) {
    PushServerTrailingMetadata(*handler_, std::move(md));
  }

  // Constructing the things that flow through a call

  ClientMetadataHandle NewClientMetadata(
      std::initializer_list<std::pair<absl::string_view, absl::string_view>>
          init = {},
      absl::string_view path = kTestPath);
  ServerMetadataHandle NewServerMetadata(
      std::initializer_list<std::pair<absl::string_view, absl::string_view>>
          init = {});
  MessageHandle NewMessage(absl::string_view payload = "", uint32_t flags = 0);

  // Called with the call's arena immediately after the call is created and
  // before it is started. Installs the SetServiceConfig() config, if any;
  // override (chaining to the base) to install other call context objects.
  virtual void InitAfterCallArena(Arena* arena);

  // Gives every call started with NewClientMetadata() a service
  // config with `method_config_fields` merged into its method config, e.g.
  // R"("maxRequestMessageBytes": 4)". Call before StartCall().
  void SetServiceConfig(absl::string_view method_config_fields);

  // Called at teardown, after the call under test has been cancelled and the
  // stack under test torn down, but before the event engine goes away.
  // Subclasses that own objects holding a reference to event_engine() must
  // override this to release them.
  virtual void Cleanup() {}

  using YodelTest::TickUntil;
  // Tick the event engine until `promise` resolves, and return its result.
  // `promise` is polled outside of any activity, so it must not need one: use
  // StartRun() for promises that have to run on a call's party.
  template <typename Promise>
  auto TickUntil(Promise promise) {
    using Result = typename PollTraits<decltype(promise())>::Type;
    return YodelTest::TickUntil<Result>([&promise]() { return promise(); });
  }

  // Start running `factory` on `half`'s party, without waiting for it to
  // resolve. Returns a promise for what it resolves to, to be passed to
  // TickUntil().
  template <typename CallHalf, typename PromiseFactory>
  auto StartRun(CallHalf half, absl::string_view name, PromiseFactory factory) {
    using Result = typename promise_detail::OncePromiseFactory<
        void, PromiseFactory>::Promise::Result;
    std::shared_ptr<std::optional<Result>> result =
        std::make_shared<std::optional<Result>>();
    half.SpawnInfallible(name,
                         [factory = std::move(factory), result]() mutable {
                           return Map(factory(), [result](Result r) {
                             *result = std::move(r);
                             return Empty{};
                           });
                         });
    return [result]() -> Poll<Result> {
      if (!result->has_value()) return Pending{};
      return std::move(**result);
    };
  }

  // Run `factory` to completion on `half`'s party, ticking the event engine
  // until it resolves, and return what it resolved to.
  template <typename CallHalf, typename PromiseFactory>
  auto BlockingRun(CallHalf half, absl::string_view name,
                   PromiseFactory factory) {
    return TickUntil(StartRun(std::move(half), name, std::move(factory)));
  }

 private:
  static constexpr absl::string_view kTestPath = "/test_method";

  // Tears down the stack under test, then calls Cleanup().
  void Shutdown() override;

  // The bottom of the chain under test: stands in for the transport (or for
  // whatever the next interceptor down would be), and records the handler for
  // every call started through it so that GetNextHandler() can hand them out.
  //
  // This is the same construct other yodel-based fixtures already use to
  // collect started calls -- `ServerCallDestination` in
  // test/core/transport/test_suite/transport_test.h
  class TestCallDestination final : public UnstartedCallDestination {
   public:
    void StartCall(UnstartedCallHandler unstarted_call_handler) override;
    void Orphaned() override {}

    std::optional<CallHandler> PopHandler();

   private:
    std::queue<CallHandler> handlers_;
  };

  ChannelArgs WithTestChannelArgs(const ChannelArgs& args);
  absl::Status FinishInitChannel(InterceptionChainBuilder& builder);

  RefCountedPtr<TestCallDestination> destination_ =
      MakeRefCounted<TestCallDestination>();
  RefCountedPtr<UnstartedCallDestination> chain_;
  // Whether the stack under test is a client stack, per
  // GRPC_ARG_IS_SERVER_FILTER_STACK.
  bool is_client_ = true;
  std::optional<CallInitiator> initiator_;
  std::optional<CallHandler> handler_;

  // Set by SetServiceConfig(), installed by the default InitAfterCallArena().
  RefCountedPtr<ServiceConfig> service_config_;
};

}  // namespace grpc_core

// Declare one test in a FilterTest-derived suite. Reads like TEST_F(), and
// like all yodel tests each one doubles as a fuzz target.
#define FILTER_TEST(suite, name) YODEL_TEST(suite, name)

#endif  // GRPC_TEST_CORE_FILTERS_FILTER_TEST_H

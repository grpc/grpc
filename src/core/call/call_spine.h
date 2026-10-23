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

#ifndef GRPC_SRC_CORE_CALL_CALL_SPINE_H
#define GRPC_SRC_CORE_CALL_CALL_SPINE_H

#include <grpc/support/port_platform.h>

#include <type_traits>
#include <utility>

#include "src/core/call/call_arena_allocator.h"
#include "src/core/call/call_filters.h"
#include "src/core/call/channelz_context.h"
#include "src/core/call/message.h"
#include "src/core/call/metadata.h"
#include "src/core/channelz/channelz.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/promise/context.h"
#include "src/core/lib/promise/detail/status.h"
#include "src/core/lib/promise/if.h"
#include "src/core/lib/promise/latch.h"
#include "src/core/lib/promise/party.h"
#include "src/core/lib/promise/pipe.h"
#include "src/core/lib/promise/prioritized_race.h"
#include "src/core/lib/promise/promise.h"
#include "src/core/lib/promise/race.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/transport/call_final_info.h"
#include "src/core/util/dual_ref_counted.h"
#include "src/core/util/grpc_check.h"

namespace grpc_core {

// The common middle part of a call - a reference is held by each of
// CallInitiator and CallHandler - which provide interfaces that are appropriate
// for each side of a call.
// Hosts context, call filters, and the arena.
class CallSpine final : public Party, public channelz::DataSource {
 public:
  static RefCountedPtr<CallSpine> Create(
      ClientMetadataHandle client_initial_metadata,
      RefCountedPtr<Arena> arena) {
    Arena* const arena_ptr = arena.get();
    return RefCountedPtr<CallSpine>(arena_ptr->New<CallSpine>(
        std::move(client_initial_metadata), std::move(arena)));
  }

  // CallSpine is neither copyable nor movable.
  CallSpine(const CallSpine&) = delete;
  CallSpine& operator=(const CallSpine&) = delete;
  CallSpine(CallSpine&&) = delete;
  CallSpine& operator=(CallSpine&&) = delete;

  ~CallSpine() override {
    CallOnDone(true);
    SourceDestructing();
  }

  CallFilters& call_filters() { return call_filters_; }

  // Add a callback to be called when server trailing metadata is received and
  // return true.
  // If CallOnDone has already been invoked, does nothing and returns false.
  GRPC_MUST_USE_RESULT bool OnDone(absl::AnyInvocable<void(bool)>&& fn) {
    if (call_filters().WasServerTrailingMetadataPulled()) {
      return false;
    }
    if (on_done_ == nullptr) {
      on_done_ = std::forward<absl::AnyInvocable<void(bool)>>(fn);
      return true;
    }
    on_done_ = [first = std::forward<absl::AnyInvocable<void(bool)>>(fn),
                next = std::move(on_done_)](bool cancelled) mutable {
      first(cancelled);
      next(cancelled);
    };
    return true;
  }
  void CallOnDone(bool cancelled) {
    if (on_done_ != nullptr) std::exchange(on_done_, nullptr)(cancelled);
  }

  auto PullServerInitialMetadata() {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this << "]: PullServerInitialMetadata()";
    return call_filters().PullServerInitialMetadata();
  }

  auto PullServerTrailingMetadata() {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this << "]: PullServerTrailingMetadata()";
    return Map(
        call_filters().PullServerTrailingMetadata(),
        [this](ServerMetadataHandle result) {
          if (IsPh2ClientEnabled() || IsPh2ServerEnabled() ||
              IsPh2ClientServerEnabled()) {
            SynchronizedCallFinalInfo* const final_info_ctx =
                MaybeGetContext<SynchronizedCallFinalInfo>();
            if (final_info_ctx != nullptr && result != nullptr) {
              const grpc_status_code status =
                  result->get(GrpcStatusMetadata())
                      .value_or(GRPC_STATUS_UNKNOWN);
              const Slice* const error_slice =
                  result->get_pointer(GrpcMessageMetadata());
              final_info_ctx->SetFinalStatus(
                  status, (status != GRPC_STATUS_OK && error_slice != nullptr)
                              ? error_slice->as_string_view()
                              : absl::string_view());
            }
          }
          CallOnDone(result->get(GrpcCallWasCancelled()).value_or(false));
          return result;
        });
  }

  auto PushClientToServerMessage(MessageHandle message) {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this
        << "]: PushClientToServerMessage(): " << message->DebugString();
    return call_filters().PushClientToServerMessage(std::move(message));
  }

  auto PullClientToServerMessage() {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this << "]: PullClientToServerMessage()";
    return call_filters().PullClientToServerMessage();
  }

  auto PushServerToClientMessage(MessageHandle message) {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this
        << "]: PushServerToClientMessage(): " << message->DebugString();
    return call_filters().PushServerToClientMessage(std::move(message));
  }

  auto PullServerToClientMessage() {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this << "]: PullServerToClientMessage()";
    return call_filters().PullServerToClientMessage();
  }

  // Returns Failure if server trailing metadata had already been pushed (e.g.
  // the call was already cancelled), in which case `md` is dropped.
  StatusFlag PushServerTrailingMetadata(ServerMetadataHandle md) {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this
        << "]: PushServerTrailingMetadata(): " << md->DebugString();
    return call_filters().PushServerTrailingMetadata(std::move(md));
  }

  void FinishSends() {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this << "]: FinishSends()";
    call_filters().FinishClientToServerSends();
  }

  auto PullClientInitialMetadata() {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this << "]: PullClientInitialMetadata()";
    return call_filters().PullClientInitialMetadata();
  }

  StatusFlag PushServerInitialMetadata(ServerMetadataHandle md) {
    GRPC_TRACE_LOG(call_state, INFO)
        << "[CallSpine " << this
        << "]: PushServerInitialMetadata(): " << md->DebugString();
    return call_filters().PushServerInitialMetadata(std::move(md));
  }

  auto WasCancelled() { return call_filters().WasCancelled(); }

  ClientMetadata& UnprocessedClientInitialMetadata() {
    return *call_filters().unprocessed_client_initial_metadata();
  }

  // Wrap a promise so that if it returns failure it automatically cancels
  // the rest of the call.
  // The resulting (returned) promise will resolve to Empty.
  template <typename Promise>
  auto CancelIfFails(Promise&& promise) {
    GRPC_DCHECK(GetContext<Activity>() == this);
    using P = promise_detail::PromiseLike<std::decay_t<Promise>>;
    using ResultType = typename P::Result;
    return Map(std::forward<Promise>(promise),
               [self = RefAsSubclass<CallSpine>()](ResultType r) {
                 self->CancelIfFailed(r);
               });
  }

  template <typename StatusType>
  void CancelIfFailed(const StatusType& r) {
    if (!IsStatusOk(r)) {
      GRPC_TRACE_LOG(call_state, INFO)
          << "[CallSpine " << this << "]: fails: " << r;
      Cancel();
    }
  }

  void Cancel() { call_filters().Cancel(); }

  // Spawn a promise that returns Empty{} and save some boilerplate handling
  // that detail.
  template <typename PromiseFactory>
  void SpawnInfallible(absl::string_view name,
                       PromiseFactory&& promise_factory) {
    Spawn(name, std::forward<PromiseFactory>(promise_factory), [](Empty) {});
  }

  // Spawn a promise that returns some status-like type; if the status
  // represents failure automatically cancel the rest of the call.
  template <typename PromiseFactory>
  void SpawnGuarded(absl::string_view name, PromiseFactory&& promise_factory,
                    DebugLocation whence = {}) {
    using FactoryType =
        promise_detail::OncePromiseFactory<void, std::decay_t<PromiseFactory>>;
    using PromiseType = typename FactoryType::Promise;
    using ResultType = typename PromiseType::Result;
    static_assert(
        std::is_same<bool,
                     decltype(IsStatusOk(std::declval<ResultType>()))>::value,
        "SpawnGuarded promise must return a status-like object");
    Spawn(name, std::forward<PromiseFactory>(promise_factory),
          [this, whence](ResultType&& r) {
            if (!IsStatusOk(r)) {
              GRPC_TRACE_LOG(promise_primitives, INFO)
                  << "SpawnGuarded sees failure: " << r
                  << " (source: " << whence.file() << ":" << whence.line()
                  << ")";
              auto status =
                  StatusCast<ServerMetadataHandle>(std::forward<ResultType>(r));
              status->Set(GrpcCallWasCancelled(), true);
              PushServerTrailingMetadata(std::move(status));
            }
          });
  }

  // Wrap a promise so that if the call completes that promise is cancelled.
  template <typename Promise>
  auto UntilCallCompletes(Promise&& promise) {
    using Result = PromiseResult<std::decay_t<Promise>>;
    return Race(Map(WasCancelled(),
                    [](bool) { return FailureStatusCast<Result>(Failure{}); }),
                std::forward<Promise>(promise));
  }

  template <typename PromiseFactory>
  void SpawnGuardedUntilCallCompletes(absl::string_view name,
                                      PromiseFactory&& promise_factory) {
    SpawnGuarded(name, [this, promise_factory = std::forward<PromiseFactory>(
                                  promise_factory)]() mutable {
      return UntilCallCompletes(promise_factory());
    });
  }

  // Spawned operations: these are callable from /outside/ the call; they spawn
  // an operation into the call and execute that operation.
  //
  // Server -> client operations are serialized in the order they are spawned.
  // Client -> server operations are serialized in the order they are spawned.
  //
  // It's required that at most one thread call a server->client operation at a
  // time, and likewise for client->server operations. There is no requirement
  // that there be synchronization between the two directionalities.
  //
  // No ordering is given between the `Spawn` and the basic operations.

  void SpawnPushServerInitialMetadata(ServerMetadataHandle md) {
    server_to_client_serializer()->Spawn(
        [md = std::move(md), self = RefAsSubclass<CallSpine>()]() mutable {
          self->CancelIfFailed(self->PushServerInitialMetadata(std::move(md)));
        });
  }

  void SpawnPushServerToClientMessage(MessageHandle msg) {
    server_to_client_serializer()->Spawn(
        [msg = std::move(msg), self = RefAsSubclass<CallSpine>()]() mutable {
          return self->CancelIfFails(
              self->PushServerToClientMessage(std::move(msg)));
        });
  }

  void SpawnPushClientToServerMessage(MessageHandle msg) {
    client_to_server_serializer()->Spawn(
        [msg = std::move(msg), self = RefAsSubclass<CallSpine>()]() mutable {
          return self->CancelIfFails(
              self->PushClientToServerMessage(std::move(msg)));
        });
  }

  // As SpawnPushServerToClientMessage, but returns a promise that resolves to a
  // StatusFlag once the push has completed on this call's party, providing
  // flow control feedback to the caller. If the push fails, the call is
  // cancelled.
  // Must be called from within an activity, and the returned promise must be
  // polled by that same activity.
  GRPC_MUST_USE_RESULT auto SpawnPushServerToClientMessageWithWaiting(
      MessageHandle msg) {
    return server_to_client_serializer()->SpawnWaitable(
        [msg = std::move(msg), self = RefAsSubclass<CallSpine>()]() mutable {
          return Map(self->PushServerToClientMessage(std::move(msg)),
                     [self](StatusFlag r) {
                       self->CancelIfFailed(r);
                       return r;
                     });
        });
  }

  // As above, but for the client->server direction.
  GRPC_MUST_USE_RESULT auto SpawnPushClientToServerMessageWithWaiting(
      MessageHandle msg) {
    return client_to_server_serializer()->SpawnWaitable(
        [msg = std::move(msg), self = RefAsSubclass<CallSpine>()]() mutable {
          return Map(self->PushClientToServerMessage(std::move(msg)),
                     [self](StatusFlag r) {
                       self->CancelIfFailed(r);
                       return r;
                     });
        });
  }

  void SpawnFinishSends() {
    client_to_server_serializer()->Spawn([self = RefAsSubclass<CallSpine>()]() {
      self->FinishSends();
      return Empty{};
    });
  }

  void SpawnPushServerTrailingMetadata(ServerMetadataHandle md) {
    if (md->get(GrpcCallWasCancelled()).value_or(false)) {
      // Cancellation doesn't serialize with the rest of ops
      SpawnInfallible(
          "push-server-trailing-metadata",
          [md = std::move(md), self = RefAsSubclass<CallSpine>()]() mutable {
            self->PushServerTrailingMetadata(std::move(md));
            return Empty{};
          });
    } else {
      server_to_client_serializer()->Spawn(
          [md = std::move(md), self = RefAsSubclass<CallSpine>()]() mutable {
            self->PushServerTrailingMetadata(std::move(md));
            return Empty{};
          });
    }
  }

  void SpawnCancel() {
    SpawnInfallible("cancel", [self = RefAsSubclass<CallSpine>()]() {
      self->call_filters().Cancel();
    });
  }

  void AddChildCall(RefCountedPtr<CallSpine> child_call) {
    child_calls_.push_back(std::move(child_call));
    if (child_calls_.size() == 1) {
      SpawnInfallible(
          "check_cancellation", [self = RefAsSubclass<CallSpine>()]() mutable {
            auto was_completed =
                self->call_filters().ServerTrailingMetadataWasPushed();
            return Map(std::move(was_completed),
                       [self = std::move(self)](Empty) {
                         for (auto& child : self->child_calls_) {
                           child->SpawnCancel();
                         }
                         return Empty{};
                       });
          });
    }
  }

  void AddData(channelz::DataSink sink) override {
    this->ExportToChannelz(
        "call_spine", sink, [self = RefAsSubclass<CallSpine>()]() {
          return channelz::PropertyList()
              .Set("filters", self->call_filters_.ChannelzProperties())
              .Set("child_calls", self->child_calls_.size())
              .Set("has_on_done", self->on_done_ != nullptr);
        });
  }

 private:
  friend class Arena;
  CallSpine(ClientMetadataHandle client_initial_metadata,
            RefCountedPtr<Arena> a)
      : Party(std::move(a)),
        channelz::DataSource([this]() -> RefCountedPtr<channelz::BaseNode> {
          auto* p = arena()->GetContext<channelz::CallNode>();
          if (p == nullptr) return nullptr;
          return p->Ref();
        }()),
        call_filters_(std::move(client_initial_metadata)) {
    GRPC_TRACE_LOG(call_state, INFO) << "[CallSpine " << this << "]: created";
    SourceConstructed();
  }

  // Invokes the OnFinalize hook of the registered filters when PH2 is enabled
  // and SynchronizedCallFinalInfo is present on the Arena (installed by PH2
  // client/server entry points). Invokes CallOnDone before filter finalization
  // so that any registered OnDone callbacks run prior to filter Finalize()
  // hooks.
  // TODO(akshitpatel): [PH2][P1] : Remove this once we have a good long term
  // solution.
  void OnPartyOver() override {
    if (IsPh2ClientEnabled() || IsPh2ServerEnabled() ||
        IsPh2ClientServerEnabled()) {
      const SynchronizedCallFinalInfo* const final_info_ctx =
          MaybeGetContext<SynchronizedCallFinalInfo>();
      if (final_info_ctx != nullptr) {
        CallOnDone(/*cancelled=*/true);
        const grpc_call_final_info final_info = final_info_ctx->Snapshot();
        call_filters().Finalize(final_info);
      }
    }
  }

  SpawnSerializer* client_to_server_serializer() {
    if (client_to_server_serializer_ == nullptr) {
      client_to_server_serializer_ = MakeSpawnSerializer();
    }
    return client_to_server_serializer_;
  }

  SpawnSerializer* server_to_client_serializer() {
    if (server_to_client_serializer_ == nullptr) {
      server_to_client_serializer_ = MakeSpawnSerializer();
    }
    return server_to_client_serializer_;
  }

  // Call filters/pipes part of the spine
  CallFilters call_filters_;
  absl::AnyInvocable<void(bool)> on_done_{nullptr};
  // Call spines that should be cancelled if this spine is cancelled
  absl::InlinedVector<RefCountedPtr<CallSpine>, 3> child_calls_;
  SpawnSerializer* client_to_server_serializer_ = nullptr;
  SpawnSerializer* server_to_client_serializer_ = nullptr;
};

class CallHandler;

class CallInitiator {
 public:
  using NextMessage = ServerToClientNextMessage;

  CallInitiator() = default;
  explicit CallInitiator(RefCountedPtr<CallSpine> spine)
      : spine_(std::move(spine)) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
  }

  // Wrap a promise so that if it returns failure it automatically cancels
  // the rest of the call.
  // The resulting (returned) promise will resolve to Empty.
  template <typename Promise>
  auto CancelIfFails(Promise&& promise) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->CancelIfFails(std::forward<Promise>(promise));
  }

  auto PullServerInitialMetadata() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->PullServerInitialMetadata();
  }

  auto PushMessage(MessageHandle message) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->PushClientToServerMessage(std::move(message));
  }

  void SpawnPushMessage(MessageHandle message) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    spine_->SpawnPushClientToServerMessage(std::move(message));
  }

  // As SpawnPushMessage, but returns a promise that resolves to a StatusFlag
  // once the push completes, providing flow control feedback to the caller.
  // Must be called from within an activity, and the returned promise must be
  // polled by that same activity.
  GRPC_MUST_USE_RESULT auto SpawnPushMessageWithWaiting(MessageHandle message) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->SpawnPushClientToServerMessageWithWaiting(
        std::move(message));
  }

  void FinishSends() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    spine_->FinishSends();
  }

  void SpawnFinishSends() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    spine_->SpawnFinishSends();
  }

  auto PullMessage() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->PullServerToClientMessage();
  }

  auto PullServerTrailingMetadata() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->PullServerTrailingMetadata();
  }

  void Cancel(absl::Status error) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    GRPC_CHECK(!error.ok());
    auto status = ServerMetadataFromStatus(error);
    status->Set(GrpcCallWasCancelled(), true);
    spine_->PushServerTrailingMetadata(std::move(status));
  }

  void SpawnCancel(absl::Status error) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    GRPC_CHECK(!error.ok());
    auto status = ServerMetadataFromStatus(error);
    status->Set(GrpcCallWasCancelled(), true);
    spine_->SpawnPushServerTrailingMetadata(std::move(status));
  }

  void Cancel() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    spine_->Cancel();
  }

  void SpawnCancel() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    spine_->SpawnCancel();
  }

  GRPC_MUST_USE_RESULT bool OnDone(absl::AnyInvocable<void(bool)>&& fn) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->OnDone(std::forward<absl::AnyInvocable<void(bool)>>(fn));
  }

  template <typename Promise>
  auto UntilCallCompletes(Promise&& promise) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->UntilCallCompletes(std::forward<Promise>(promise));
  }

  template <typename PromiseFactory>
  void SpawnGuarded(absl::string_view name, PromiseFactory&& promise_factory) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    spine_->SpawnGuarded(name, std::forward<PromiseFactory>(promise_factory));
  }

  template <typename PromiseFactory>
  void SpawnGuardedUntilCallCompletes(absl::string_view name,
                                      PromiseFactory&& promise_factory) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    spine_->SpawnGuardedUntilCallCompletes(
        name, std::forward<PromiseFactory>(promise_factory));
  }

  template <typename PromiseFactory>
  void SpawnInfallible(absl::string_view name,
                       PromiseFactory&& promise_factory) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    spine_->SpawnInfallible(name,
                            std::forward<PromiseFactory>(promise_factory));
  }

  template <typename PromiseFactory>
  auto SpawnWaitable(absl::string_view name, PromiseFactory&& promise_factory) {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->SpawnWaitable(name,
                                 std::forward<PromiseFactory>(promise_factory));
  }

  bool WasCancelledPushed() const {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->call_filters().WasCancelledPushed();
  }

  Arena* arena() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_->arena();
  }
  Party* party() {
    GRPC_DCHECK_NE(spine_.get(), nullptr);
    return spine_.get();
  }

 private:
  friend class CallHandler;
  RefCountedPtr<CallSpine> spine_;
};

class CallHandler {
 public:
  using NextMessage = ClientToServerNextMessage;

  explicit CallHandler(RefCountedPtr<CallSpine> spine)
      : spine_(std::move(spine)) {}

  auto PullClientInitialMetadata() {
    return spine_->PullClientInitialMetadata();
  }

  auto PushServerInitialMetadata(ServerMetadataHandle md) {
    return spine_->PushServerInitialMetadata(std::move(md));
  }

  void SpawnPushServerInitialMetadata(ServerMetadataHandle md) {
    return spine_->SpawnPushServerInitialMetadata(std::move(md));
  }

  // Returns Failure if server trailing metadata had already been pushed (e.g.
  // the call was already cancelled), in which case `status` is dropped.
  StatusFlag PushServerTrailingMetadata(ServerMetadataHandle status) {
    return spine_->PushServerTrailingMetadata(std::move(status));
  }

  void SpawnPushServerTrailingMetadata(ServerMetadataHandle status) {
    spine_->SpawnPushServerTrailingMetadata(std::move(status));
  }

  GRPC_MUST_USE_RESULT bool OnDone(absl::AnyInvocable<void(bool)>&& fn) {
    return spine_->OnDone(std::forward<absl::AnyInvocable<void(bool)>>(fn));
  }

  // Wrap a promise so that if it returns failure it automatically cancels
  // the rest of the call.
  // The resulting (returned) promise will resolve to Empty.
  template <typename Promise>
  auto CancelIfFails(Promise&& promise) {
    return spine_->CancelIfFails(std::forward<Promise>(promise));
  }

  auto PushMessage(MessageHandle message) {
    return spine_->PushServerToClientMessage(std::move(message));
  }

  void SpawnPushMessage(MessageHandle message) {
    spine_->SpawnPushServerToClientMessage(std::move(message));
  }

  // As SpawnPushMessage, but returns a promise that resolves to a StatusFlag
  // once the push completes, providing flow control feedback to the caller.
  // Must be called from within an activity, and the returned promise must be
  // polled by that same activity.
  GRPC_MUST_USE_RESULT auto SpawnPushMessageWithWaiting(MessageHandle message) {
    return spine_->SpawnPushServerToClientMessageWithWaiting(
        std::move(message));
  }

  auto PullMessage() { return spine_->PullClientToServerMessage(); }

  auto WasCancelled() { return spine_->WasCancelled(); }

  bool WasCancelledPushed() const {
    return spine_->call_filters().WasCancelledPushed();
  }

  template <typename Promise>
  auto UntilCallCompletes(Promise&& promise) {
    return spine_->UntilCallCompletes(std::forward<Promise>(promise));
  }

  template <typename PromiseFactory>
  void SpawnGuarded(absl::string_view name, PromiseFactory&& promise_factory,
                    DebugLocation whence = {}) {
    spine_->SpawnGuarded(name, std::forward<PromiseFactory>(promise_factory),
                         whence);
  }

  template <typename PromiseFactory>
  void SpawnGuardedUntilCallCompletes(absl::string_view name,
                                      PromiseFactory&& promise_factory) {
    spine_->SpawnGuardedUntilCallCompletes(
        name, std::forward<PromiseFactory>(promise_factory));
  }

  template <typename PromiseFactory>
  void SpawnInfallible(absl::string_view name,
                       PromiseFactory&& promise_factory) {
    spine_->SpawnInfallible(name,
                            std::forward<PromiseFactory>(promise_factory));
  }

  template <typename PromiseFactory>
  auto SpawnWaitable(absl::string_view name, PromiseFactory&& promise_factory) {
    return spine_->SpawnWaitable(name,
                                 std::forward<PromiseFactory>(promise_factory));
  }

  void AddChildCall(const CallInitiator& initiator) {
    GRPC_CHECK(initiator.spine_ != nullptr);
    spine_->AddChildCall(initiator.spine_);
  }

  Arena* arena() { return spine_->arena(); }
  Party* party() { return spine_.get(); }

 private:
  RefCountedPtr<CallSpine> spine_;
};

class UnstartedCallHandler {
 public:
  explicit UnstartedCallHandler(RefCountedPtr<CallSpine> spine)
      : spine_(std::move(spine)) {}

  // Returns Failure if server trailing metadata had already been pushed (e.g.
  // the call was already cancelled), in which case `status` is dropped.
  StatusFlag PushServerTrailingMetadata(ServerMetadataHandle status) {
    return spine_->PushServerTrailingMetadata(std::move(status));
  }

  GRPC_MUST_USE_RESULT bool OnDone(absl::AnyInvocable<void(bool)>&& fn) {
    return spine_->OnDone(std::forward<absl::AnyInvocable<void(bool)>>(fn));
  }

  template <typename Promise>
  auto CancelIfFails(Promise&& promise) {
    return spine_->CancelIfFails(std::forward<Promise>(promise));
  }

  template <typename PromiseFactory>
  void SpawnGuarded(absl::string_view name, PromiseFactory&& promise_factory,
                    DebugLocation whence = {}) {
    spine_->SpawnGuarded(name, std::forward<PromiseFactory>(promise_factory),
                         whence);
  }

  template <typename PromiseFactory>
  void SpawnGuardedUntilCallCompletes(absl::string_view name,
                                      PromiseFactory&& promise_factory) {
    spine_->SpawnGuardedUntilCallCompletes(
        name, std::forward<PromiseFactory>(promise_factory));
  }

  template <typename PromiseFactory>
  void SpawnInfallible(absl::string_view name,
                       PromiseFactory&& promise_factory) {
    spine_->SpawnInfallible(name,
                            std::forward<PromiseFactory>(promise_factory));
  }

  template <typename PromiseFactory>
  auto SpawnWaitable(absl::string_view name, PromiseFactory&& promise_factory) {
    return spine_->SpawnWaitable(name,
                                 std::forward<PromiseFactory>(promise_factory));
  }

  ClientMetadata& UnprocessedClientInitialMetadata() {
    return spine_->UnprocessedClientInitialMetadata();
  }

  void AddCallStack(RefCountedPtr<CallFilters::Stack> call_filters) {
    spine_->call_filters().AddStack(std::move(call_filters));
  }

  CallHandler StartCall() {
    spine_->call_filters().Start();
    return CallHandler(std::move(spine_));
  }

  Arena* arena() { return spine_->arena(); }

 private:
  RefCountedPtr<CallSpine> spine_;
};

struct CallInitiatorAndHandler {
  CallInitiator initiator;
  UnstartedCallHandler handler;
};

CallInitiatorAndHandler MakeCallPair(
    ClientMetadataHandle client_initial_metadata, RefCountedPtr<Arena> arena);

template <typename CallHalf>
auto MessagesFrom(CallHalf&& h) {
  struct Wrapper {
    std::decay_t<CallHalf> h;
    auto Next() { return h.PullMessage(); }
  };
  return Wrapper{std::forward<CallHalf>(h)};
}

template <typename CallHalf>
auto MessagesFrom(CallHalf* h) {
  struct Wrapper {
    CallHalf* h;
    auto Next() { return h->PullMessage(); }
  };
  return Wrapper{h};
}

// Forward a call from `call_handler` to `call_initiator`.
// `on_server_trailing_metadata_from_initiator` is a callback that will be
// called with the server trailing metadata received by the initiator, and can
// be used to mutate that metadata if desired.
void ForwardCall(
    CallHandler call_handler, CallInitiator call_initiator,
    absl::AnyInvocable<void(ServerMetadata&)>
        on_server_trailing_metadata_from_initiator = [](ServerMetadata&) {});

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_CALL_CALL_SPINE_H

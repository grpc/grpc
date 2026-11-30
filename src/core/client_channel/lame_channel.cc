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

#include "src/core/client_channel/lame_channel.h"

#include <utility>

#include "src/core/call/client_call.h"
#include "src/core/client_channel/client_channel_utils.h"
#include "src/core/lib/event_engine/event_engine_context.h"
#include "src/core/lib/surface/lame_client.h"

namespace grpc_core {

RefCountedPtr<LameChannel> LameChannel::Create(std::string target,
                                               ChannelArgs args) {
  absl::Status* status =
      args.GetPointer<absl::Status>(GRPC_ARG_LAME_FILTER_ERROR);
  GRPC_CHECK_NE(status, nullptr) << "Lame status not in ChannelArgs";
  auto event_engine =
      args.GetObjectRef<grpc_event_engine::experimental::EventEngine>();
  GRPC_CHECK_NE(event_engine.get(), nullptr)
      << "EventEngine not set in ChannelArgs";
  return MakeRefCounted<LameChannel>(
      std::move(target), args, std::move(event_engine), std::move(*status));
}

LameChannel::LameChannel(
    std::string target, const ChannelArgs& args,
    std::shared_ptr<grpc_event_engine::experimental::EventEngine> event_engine,
    absl::Status status)
    : Channel(std::move(target), args),
      stats_plugin_group_(GetStatsPluginGroupFromChannelArgs(
          args, this->target(),
          GetDefaultAuthorityFromChannelArgs(args, this->target()))),
      event_engine_(std::move(event_engine)),
      status_(std::move(status)) {}

void LameChannel::StartCall(UnstartedCallHandler unstarted_handler) {
  auto handler = unstarted_handler.StartCall();
  handler.SpawnPushServerTrailingMetadata(
      CancelledServerMetadataFromStatus(status_));
}

grpc_call* LameChannel::CreateCall(
    grpc_call* parent_call, uint32_t propagation_mask,
    grpc_completion_queue* cq, grpc_pollset_set* /*pollset_set_alternative*/,
    Slice path, std::optional<Slice> authority, Timestamp deadline,
    bool registered_method,
    std::optional<absl::FunctionRef<void(Arena*)>> arena_init_function) {
  auto arena = call_arena_allocator()->MakeArena();
  arena->SetContext<grpc_event_engine::experimental::EventEngine>(
      event_engine_.get());
  if (arena_init_function.has_value()) {
    (*arena_init_function)(arena.get());
  }
  return MakeClientCall(parent_call, propagation_mask, cq, std::move(path),
                        std::move(authority), registered_method, deadline,
                        compression_options(), std::move(arena), Ref(),
                        stats_plugin_group_.get(), channelz_node());
}

namespace {

// Tracks state to complete a connectivity watch on a CQ.
// This is a fire-and-forget object: it cleans itself up once the
// completion has been reported.
class ExternalWatcher final {
 public:
  ExternalWatcher(grpc_event_engine::experimental::EventEngine& event_engine,
                  grpc_connectivity_state initial_state, Timestamp deadline,
                  grpc_completion_queue* cq, void* tag)
      : cq_(cq), tag_(tag) {
    grpc_cq_begin_op(cq_, tag_);
    // Lame channels never report any state other than TRANSIENT_FAILURE.
    // If the initial state is anything else, report a "change" immediately.
    if (initial_state != GRPC_CHANNEL_TRANSIENT_FAILURE) {
      Complete(absl::OkStatus());
      return;
    }
    // Otherwise, wait until the deadline expires, because the state will
    // never change.
    const Duration timeout = deadline - Timestamp::Now();
    event_engine.RunAfter(timeout, [this]() mutable {
      ExecCtx exec_ctx;
      Complete(absl::DeadlineExceededError(
          "Timed out waiting for connection state change"));
    });
  }

 private:
  static void FinishedCompletion(void* arg, grpc_cq_completion*) {
    auto* self = static_cast<ExternalWatcher*>(arg);
    delete self;
  }

  void Complete(absl::Status status) {
    grpc_cq_end_op(cq_, tag_, status, FinishedCompletion, this,
                   &completion_storage_);
  }

  grpc_completion_queue* cq_;
  void* tag_;
  grpc_cq_completion completion_storage_;
};

}  // namespace

void LameChannel::WatchConnectivityState(grpc_connectivity_state initial_state,
                                         Timestamp deadline,
                                         grpc_completion_queue* cq, void* tag) {
  new ExternalWatcher(*event_engine_, initial_state, deadline, cq, tag);
}

void LameChannel::AddConnectivityWatcher(
    grpc_connectivity_state initial_state,
    OrphanablePtr<AsyncConnectivityStateWatcherInterface> watcher) {
  // Lame channels never report any state other than TRANSIENT_FAILURE.
  // If the initial state is anything else, report a "change" immediately.
  // Otherwise, don't bother reporting anything or even retaining
  // ownership of the watcher, because the state will never change.
  if (initial_state != GRPC_CHANNEL_TRANSIENT_FAILURE) {
    watcher->Notify(GRPC_CHANNEL_TRANSIENT_FAILURE, status_);
  }
}

}  // namespace grpc_core

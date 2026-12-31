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

#include <grpc/byte_buffer.h>
#include <grpc/compression.h>
#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/impl/call.h>
#include <grpc/impl/propagation_bits.h>
#include <grpc/slice.h>
#include <grpc/slice_buffer.h>
#include <grpc/status.h>
#include <grpc/support/alloc.h>
#include <grpc/support/atm.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/string_util.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "src/core/call/call_destination.h"
#include "src/core/call/metadata.h"
#include "src/core/lib/event_engine/event_engine_context.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/promise/all_ok.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/slice/slice_buffer.h"
#include "src/core/lib/surface/call_utils.h"
#include "src/core/lib/surface/completion_queue.h"
#include "src/core/lib/transport/call_final_info.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/telemetry/stats.h"
#include "src/core/telemetry/stats_data.h"
#include "src/core/util/bitset.h"
#include "src/core/util/crash.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/latent_see.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/time.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

namespace {

grpc_call_error ValidateClientBatch(
    const grpc_op* ops, size_t nops,
    CallOpInvariantsValidator& call_op_invariants_validator) {
  BitSet<8> got_ops;
  for (size_t op_idx = 0; op_idx < nops; op_idx++) {
    const grpc_op& op = ops[op_idx];
    switch (op.op) {
      case GRPC_OP_SEND_INITIAL_METADATA:
        if (!AreInitialMetadataFlagsValid(op.flags)) {
          return GRPC_CALL_ERROR_INVALID_FLAGS;
        }
        if (!ValidateMetadata(op.data.send_initial_metadata.count,
                              op.data.send_initial_metadata.metadata)) {
          return GRPC_CALL_ERROR_INVALID_METADATA;
        }
        break;
      case GRPC_OP_SEND_MESSAGE:
        if (!AreWriteFlagsValid(op.flags)) {
          return GRPC_CALL_ERROR_INVALID_FLAGS;
        }
        break;
      case GRPC_OP_SEND_CLOSE_FROM_CLIENT:
      case GRPC_OP_RECV_INITIAL_METADATA:
      case GRPC_OP_RECV_MESSAGE:
      case GRPC_OP_RECV_STATUS_ON_CLIENT:
        if (op.flags != 0) return GRPC_CALL_ERROR_INVALID_FLAGS;
        break;
      case GRPC_OP_RECV_CLOSE_ON_SERVER:
      case GRPC_OP_SEND_STATUS_FROM_SERVER:
        return GRPC_CALL_ERROR_NOT_ON_CLIENT;
    }
    if (got_ops.is_set(op.op)) return GRPC_CALL_ERROR_TOO_MANY_OPERATIONS;
    got_ops.set(op.op);
  }
  return call_op_invariants_validator.ValidateAndCommit(ops, nops);
}

}  // namespace

ClientCall::ClientCall(
    grpc_call* parent_call, uint32_t propagation_mask,
    grpc_completion_queue* cq, Slice path, std::optional<Slice> authority,
    bool registered_method, Timestamp deadline,
    grpc_compression_options compression_options, RefCountedPtr<Arena> arena,
    RefCountedPtr<UnstartedCallDestination> destination,
    GlobalStatsPluginRegistry::StatsPluginGroup* const stats_plugin_group)
    : Call(/*is_client=*/true, deadline, std::move(arena)),
      DualRefCounted("ClientCall"),
      cq_(cq),
      call_destination_(std::move(destination)),
      compression_options_(compression_options) {
  global_stats().IncrementClientCallsCreated();
  Call* parent = Call::FromC(parent_call);
  absl::Status init_error;
  if (parent != nullptr) {
    init_error = InitParent(parent, propagation_mask);
  }
  // Create tracers after InitParent() populates the arena with the parent's
  // census_context, because tracer constructors (such as OpenTelemetry) read
  // that context synchronously to link the child span before overwriting it.
  if (stats_plugin_group != nullptr) {
    stats_plugin_group->AddClientCallTracers(path, registered_method,
                                             this->arena());
  }

  send_initial_metadata_->Set(HttpPathMetadata(), std::move(path));
  if (authority.has_value()) {
    send_initial_metadata_->Set(HttpAuthorityMetadata(), std::move(*authority));
  }
  send_initial_metadata_->Set(
      GrpcRegisteredMethod(),
      reinterpret_cast<void*>(static_cast<uintptr_t>(registered_method)));
  SourceConstructed();
  // Arm the local timer only for the caller's own deadline, not an inherited
  // parent deadline; inherited deadlines are sent on the wire and rely on the
  // parent enforcing its own deadline and propagating cancellation to children.
  // Skip when init_error is non-OK or the parent already completed so
  // UNKNOWN/CANCELLED takes precedence over an expired deadline without arming
  // a timer. Run before PublishToParent() so a concurrent parent cancellation
  // cannot cancel the call first and leave the newly armed timer dangling.
  if (init_error.ok() && deadline != Timestamp::InfFuture() &&
      (parent == nullptr || !parent->Completed())) {
    UpdateDeadline(deadline).IgnoreError();
  }
  // Always publish when parent is non-null, even if init_error is non-OK, so
  // MaybeUnpublishFromParent() in Orphaned() safely unlinks and drops the
  // parent ref taken by InitParent().
  if (parent != nullptr) {
    PublishToParent(parent);
  }
  if (!init_error.ok()) {
    init_error = grpc_error_add_child(GRPC_ERROR_CREATE("Call creation failed"),
                                      std::move(init_error));
    GRPC_LOG_IF_ERROR("call_create", init_error);
    CancelWithError(std::move(init_error));
  }
}

void ClientCall::AddData(channelz::DataSink sink) {
  Call::AddData(sink);
  sink.AddData(
      "client_call",
      channelz::PropertyList()
          .Set("call_state",
               [this]() {
                 switch (call_state_.load(std::memory_order_relaxed)) {
                   case kUnstarted:
                     return "Unstarted";
                   case kStarted:
                     return "Started";
                   case kCancelled:
                     return "Cancelled";
                   default:
                     return "StartedWithoutInitialMetadata";
                 }
               }())
          .Set("cancel_status",
               [this]() -> std::string {
                 auto* p = cancel_status_.Get();
                 if (p == nullptr) return "not cancelled";
                 return p->ToString();
               }())
          .Set("saw_trailing_metadata",
               saw_trailing_metadata_.load(std::memory_order_relaxed)));
}

grpc_call_error ClientCall::StartBatch(const grpc_op* ops, size_t nops,
                                       void* notify_tag,
                                       bool is_notify_tag_closure) {
  GRPC_LATENT_SEE_SCOPE("ClientCall::StartBatch");
  if (nops == 0) {
    EndOpImmediately(cq_, notify_tag, is_notify_tag_closure);
    return GRPC_CALL_OK;
  }
  const grpc_call_error validation_result =
      ValidateClientBatch(ops, nops, call_op_invariants_validator_);
  if (validation_result != GRPC_CALL_OK) {
    return validation_result;
  }
  CommitBatch(ops, nops, notify_tag, is_notify_tag_closure);
  return GRPC_CALL_OK;
}

void ClientCall::CancelWithError(grpc_error_handle error) {
  cancel_status_.Set(new absl::Status(error));
  auto cur_state = call_state_.load(std::memory_order_acquire);
  while (true) {
    GRPC_TRACE_LOG(call, INFO)
        << DebugTag() << "CancelWithError " << GRPC_DUMP_ARGS(cur_state, error);
    switch (cur_state) {
      case kCancelled:
        return;
      case kUnstarted:
        if (call_state_.compare_exchange_strong(cur_state, kCancelled,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
          ResetDeadline();
          return;
        }
        break;
      case kStarted:
        ResetDeadline();
        started_call_initiator_.SpawnInfallible(
            "CancelWithError", [self = WeakRefAsSubclass<ClientCall>(),
                                error = std::move(error)]() mutable {
              self->started_call_initiator_.Cancel(std::move(error));
              self->ResetDeadline();
            });
        return;
      default:
        if (call_state_.compare_exchange_strong(cur_state, kCancelled,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
          ResetDeadline();
          auto* unordered_start = reinterpret_cast<UnorderedStart*>(cur_state);
          while (unordered_start != nullptr) {
            auto next = unordered_start->next;
            delete unordered_start;
            unordered_start = next;
          }
          return;
        }
    }
  }
}

template <typename Batch>
void ClientCall::ScheduleCommittedBatch(Batch&& batch) {
  GRPC_LATENT_SEE_SCOPE("ClientCall::ScheduleCommittedBatch");
  auto cur_state = call_state_.load(std::memory_order_acquire);
  while (true) {
    switch (cur_state) {
      case kUnstarted:
      default: {  // UnorderedStart
        auto pending = std::make_unique<UnorderedStart>();
        pending->start_pending_batch =
            [this, batch = std::forward<Batch>(batch)]() mutable {
              started_call_initiator_.SpawnInfallible(
                  "batch", GRPC_LATENT_SEE_PROMISE("ClientCallBatch",
                                                   std::forward<Batch>(batch)));
            };
        while (true) {
          pending->next = reinterpret_cast<UnorderedStart*>(cur_state);
          if (call_state_.compare_exchange_strong(
                  cur_state, reinterpret_cast<uintptr_t>(pending.get()),
                  std::memory_order_acq_rel, std::memory_order_acquire)) {
            std::ignore = pending.release();
            return;
          }
          if (cur_state == kStarted) {
            pending->start_pending_batch();
            return;
          }
          if (cur_state == kCancelled) {
            return;
          }
        }
      }
      case kStarted:
        started_call_initiator_.SpawnInfallible(
            "batch", GRPC_LATENT_SEE_PROMISE("ClientCallBatch",
                                             std::forward<Batch>(batch)));
        return;
      case kCancelled:
        return;
    }
  }
}

Party::WakeupHold ClientCall::StartCall(
    const grpc_op& send_initial_metadata_op) {
  GRPC_LATENT_SEE_SCOPE("ClientCall::StartCall");
  auto cur_state = call_state_.load(std::memory_order_acquire);
  // TODO(akshitpatel): [PH2][P2][Client]: Might need to invoke
  // PrepareApplicationMetadata here.
  CToMetadata(send_initial_metadata_op.data.send_initial_metadata.metadata,
              send_initial_metadata_op.data.send_initial_metadata.count,
              send_initial_metadata_.get());
  PrepareOutgoingInitialMetadata(send_initial_metadata_op,
                                 *send_initial_metadata_);
  if (send_deadline() != Timestamp::InfFuture()) {
    send_initial_metadata_->Set(GrpcTimeoutMetadata(), send_deadline());
  }
  send_initial_metadata_->Set(
      WaitForReady(),
      WaitForReady::ValueType{
          (send_initial_metadata_op.flags &
           GRPC_INITIAL_METADATA_WAIT_FOR_READY) != 0,
          (send_initial_metadata_op.flags &
           GRPC_INITIAL_METADATA_WAIT_FOR_READY_EXPLICITLY_SET) != 0});
  auto call = MakeCallPair(std::move(send_initial_metadata_), arena()->Ref());
  started_call_initiator_ = std::move(call.initiator);
  Party::WakeupHold wakeup_hold{started_call_initiator_.party()};
  while (!StartCallMaybeUpdateState(cur_state, call.handler)) {
  }
  return wakeup_hold;
}

bool ClientCall::StartCallMaybeUpdateState(uintptr_t& cur_state,
                                           UnstartedCallHandler& handler) {
  GRPC_TRACE_LOG(call, INFO)
      << DebugTag() << "StartCall " << GRPC_DUMP_ARGS(cur_state);
  switch (cur_state) {
    case kUnstarted:
      if (call_state_.compare_exchange_strong(cur_state, kStarted,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
        call_destination_->StartCall(std::move(handler));
        return true;
      }
      return false;
    case kStarted:
      Crash("StartCall called twice");  // probably we crash earlier...
    case kCancelled:
      return true;
    default: {  // UnorderedStart
      if (call_state_.compare_exchange_strong(cur_state, kStarted,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
        call_destination_->StartCall(std::move(handler));
        auto unordered_start = reinterpret_cast<UnorderedStart*>(cur_state);
        while (unordered_start != nullptr) {
          unordered_start->start_pending_batch();
          auto next = unordered_start->next;
          delete unordered_start;
          unordered_start = next;
        }
        return true;
      }
      return false;
    }
  }
}

void ClientCall::CommitBatch(const grpc_op* ops, size_t nops, void* notify_tag,
                             bool is_notify_tag_closure) {
  GRPC_LATENT_SEE_SCOPE("ClientCall::CommitBatch");
  if (nops == 1 && ops[0].op == GRPC_OP_SEND_INITIAL_METADATA) {
    StartCall(ops[0]);
    EndOpImmediately(cq_, notify_tag, is_notify_tag_closure);
    return;
  }
  if (!is_notify_tag_closure) grpc_cq_begin_op(cq_, notify_tag);
  BatchOpIndex op_index(ops, nops);
  uint8_t concurrent_ops_to_reset = 0;

  auto send_message = op_index.OpHandler<GRPC_OP_SEND_MESSAGE>(
      [this, &concurrent_ops_to_reset](const grpc_op& op) {
        concurrent_ops_to_reset |=
            CallOpInvariantsValidator::OpBit(GRPC_OP_SEND_MESSAGE);
        SliceBuffer send;
        grpc_slice_buffer_swap(
            &op.data.send_message.send_message->data.raw.slice_buffer,
            send.c_slice_buffer());
        auto msg = arena()->MakePooled<Message>(std::move(send), op.flags);
        return [this, msg = std::move(msg)]() mutable {
          return started_call_initiator_.PushMessage(std::move(msg));
        };
      });
  auto send_close_from_client =
      op_index.OpHandler<GRPC_OP_SEND_CLOSE_FROM_CLIENT>(
          [this](const grpc_op&) {
            return [this]() {
              started_call_initiator_.FinishSends();
              return Success{};
            };
          });
  auto recv_message = op_index.OpHandler<GRPC_OP_RECV_MESSAGE>(
      [this, &concurrent_ops_to_reset](const grpc_op& op) {
        concurrent_ops_to_reset |=
            CallOpInvariantsValidator::OpBit(GRPC_OP_RECV_MESSAGE);
        return message_receiver_.MakeBatchOp(op, &started_call_initiator_);
      });
  auto recv_initial_metadata =
      op_index.OpHandler<GRPC_OP_RECV_INITIAL_METADATA>([this](
                                                            const grpc_op& op) {
        return [this,
                array = op.data.recv_initial_metadata.recv_initial_metadata]() {
          return Map(
              started_call_initiator_.PullServerInitialMetadata(),
              [this,
               array](ValueOrFailure<std::optional<ServerMetadataHandle>> md) {
                ServerMetadataHandle metadata;
                if (!md.ok() || !md->has_value()) {
                  is_trailers_only_ = true;
                  metadata = Arena::MakePooledForOverwrite<ServerMetadata>();
                } else {
                  metadata = std::move(md->value());
                  is_trailers_only_ =
                      metadata->get(GrpcTrailersOnly()).value_or(false);
                }
                ProcessIncomingInitialMetadata(*metadata);
                PublishMetadataArray(metadata.get(), array, true);
                received_initial_metadata_ = std::move(metadata);
                return Success{};
              });
        };
      });
  // We capture 'this' in the op handlers, but the call may be destroyed before
  // the party owned by CallInitiator/CallHandler is destroyed -- meaning that
  // op callbacks may happen after call destruction if we don't hold a ref.
  // We do that via an implicitly captured one in a Map() here so that we don't
  // need a ref held per batch operation -- they have the same lifetime always.
  auto primary_ops = Map(
      AllOk<StatusFlag>(
          TrySeq(std::move(send_message), std::move(send_close_from_client)),
          TrySeq(std::move(recv_initial_metadata), std::move(recv_message))),
      [guard = PrimaryOpsCleanup<ClientCall>(WeakRefAsSubclass<ClientCall>(),
                                             concurrent_ops_to_reset)](
          StatusFlag x) { return x; });
  Party::WakeupHold wakeup_hold;
  if (const grpc_op* op = op_index.op(GRPC_OP_SEND_INITIAL_METADATA)) {
    wakeup_hold = StartCall(*op);
  }
  if (const grpc_op* op = op_index.op(GRPC_OP_RECV_STATUS_ON_CLIENT)) {
    auto out_status = op->data.recv_status_on_client.status;
    auto out_status_details = op->data.recv_status_on_client.status_details;
    auto out_error_string = op->data.recv_status_on_client.error_string;
    auto out_trailing_metadata =
        op->data.recv_status_on_client.trailing_metadata;
    auto make_read_trailing_metadata = [self = WeakRef(), out_status,
                                        out_status_details, out_error_string,
                                        out_trailing_metadata]() {
      return Map(self->started_call_initiator_.PullServerTrailingMetadata(),
                 [self, out_status, out_status_details, out_error_string,
                  out_trailing_metadata](
                     ServerMetadataHandle server_trailing_metadata) {
                   self->OnReceivedStatus(std::move(server_trailing_metadata),
                                          out_status, out_status_details,
                                          out_error_string,
                                          out_trailing_metadata);
                   return Success{};
                 });
    };
    ScheduleCommittedBatch(InfallibleBatch(
        std::move(primary_ops),
        OpHandler<GRPC_OP_RECV_STATUS_ON_CLIENT>(OnCancelFactory(
            std::move(make_read_trailing_metadata),
            [this, out_status, out_status_details, out_error_string,
             out_trailing_metadata]() {
              auto* status = cancel_status_.Get();
              GRPC_CHECK_NE(status, nullptr);
              *out_status = static_cast<grpc_status_code>(status->code());
              *out_status_details =
                  Slice::FromCopiedString(status->message()).TakeCSlice();
              if (out_error_string != nullptr) {
                *out_error_string = nullptr;
              }
              out_trailing_metadata->count = 0;
              auto* call_tracer = arena()->GetContext<ClientCallTracer>();
              if (call_tracer != nullptr) {
                call_tracer->RecordEnd(*status);
              }
              SynchronizedCallFinalInfo* const final_info =
                  arena()->GetContext<SynchronizedCallFinalInfo>();
              if (final_info != nullptr) {
                final_info->SetFinalStatus(
                    static_cast<grpc_status_code>(status->code()),
                    status->message());
              }
            })),
        is_notify_tag_closure, notify_tag, cq_));
  } else {
    ScheduleCommittedBatch(FallibleBatch(
        std::move(primary_ops), is_notify_tag_closure, notify_tag, cq_));
  }
}

void ClientCall::OnReceivedStatus(ServerMetadataHandle server_trailing_metadata,
                                  grpc_status_code* out_status,
                                  grpc_slice* out_status_details,
                                  const char** out_error_string,
                                  grpc_metadata_array* out_trailing_metadata) {
  saw_trailing_metadata_.store(true, std::memory_order_relaxed);
  ResetDeadline();
  GRPC_TRACE_LOG(call, INFO) << DebugTag() << "RecvStatusOnClient "
                             << server_trailing_metadata->DebugString();
  const auto status = server_trailing_metadata->get(GrpcStatusMetadata())
                          .value_or(GRPC_STATUS_UNKNOWN);
  *out_status = status;
  Slice message_slice;
  if (status != GRPC_STATUS_OK) {
    if (Slice* message =
            server_trailing_metadata->get_pointer(GrpcMessageMetadata())) {
      message_slice = message->Ref();
    }
  }
  SynchronizedCallFinalInfo* const final_info =
      arena()->GetContext<SynchronizedCallFinalInfo>();
  if (final_info != nullptr) {
    final_info->SetFinalStatus(status, message_slice.as_string_view());
  }
  *out_status_details = message_slice.TakeCSlice();
  if (out_error_string != nullptr) {
    if (status != GRPC_STATUS_OK) {
      *out_error_string =
          gpr_strdup(MakeErrorString(server_trailing_metadata.get()).c_str());
    } else {
      *out_error_string = nullptr;
    }
  }
  auto* call_tracer = arena()->GetContext<ClientCallTracer>();
  if (call_tracer != nullptr) {
    call_tracer->RecordEnd(ServerMetadataToStatus(*server_trailing_metadata));
  }
  PublishMetadataArray(server_trailing_metadata.get(), out_trailing_metadata,
                       true);
  received_trailing_metadata_ = std::move(server_trailing_metadata);
}

char* ClientCall::GetPeer() {
  Slice peer_slice = GetPeerString();
  if (!peer_slice.empty()) {
    absl::string_view peer_string_view = peer_slice.as_string_view();
    char* peer_string =
        static_cast<char*>(gpr_malloc(peer_string_view.size() + 1));
    memcpy(peer_string, peer_string_view.data(), peer_string_view.size());
    peer_string[peer_string_view.size()] = '\0';
    return peer_string;
  }
  return gpr_strdup("unknown");
}

// TODO(b/568493863): Plumb the local address through to the client side.
char* ClientCall::GetLocalAddress() { return gpr_strdup("unknown"); }

grpc_call* MakeClientCall(
    grpc_call* parent_call, uint32_t propagation_mask,
    grpc_completion_queue* cq, Slice path, std::optional<Slice> authority,
    bool registered_method, Timestamp deadline,
    grpc_compression_options compression_options, RefCountedPtr<Arena> arena,
    RefCountedPtr<UnstartedCallDestination> destination,
    GlobalStatsPluginRegistry::StatsPluginGroup* const stats_plugin_group) {
  GRPC_DCHECK_NE(arena.get(), nullptr);
  GRPC_DCHECK_NE(
      arena->GetContext<grpc_event_engine::experimental::EventEngine>(),
      nullptr);
  return arena
      ->New<ClientCall>(parent_call, propagation_mask, cq, std::move(path),
                        std::move(authority), registered_method, deadline,
                        compression_options, arena, destination,
                        stats_plugin_group)
      ->c_ptr();
}

}  // namespace grpc_core

// Copyright 2022 gRPC authors.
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

#include "src/core/ext/transport/chaotic_good/server_transport.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

#include "src/core/channelz/property_list.h"
#include "src/core/ext/transport/chaotic_good/frame.h"
#include "src/core/ext/transport/chaotic_good/frame_header.h"
#include "src/core/ext/transport/chaotic_good/frame_transport.h"
#include "src/core/ext/transport/chaotic_good/message_chunker.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/promise/for_each.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/promise.h"
#include "src/core/lib/promise/switch.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/ref_counted_ptr.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"

namespace grpc_core {
namespace chaotic_good {

auto ChaoticGoodServerTransport::StreamDispatch::PushFrameIntoCall(
    RefCountedPtr<Stream> stream, MessageFrame frame) {
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD: PushFrameIntoCall: frame=" << frame.ToString();
  return stream->message_reassembly.PushFrameInto(std::move(frame),
                                                  stream->call);
}

auto ChaoticGoodServerTransport::StreamDispatch::PushFrameIntoCall(
    RefCountedPtr<Stream> stream, BeginMessageFrame frame) {
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD: PushFrameIntoCall: frame=" << frame.ToString();
  return stream->message_reassembly.PushFrameInto(std::move(frame),
                                                  stream->call);
}

auto ChaoticGoodServerTransport::StreamDispatch::PushFrameIntoCall(
    RefCountedPtr<Stream> stream, MessageChunkFrame frame) {
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD: PushFrameIntoCall: frame=" << frame.ToString();
  return stream->message_reassembly.PushFrameInto(std::move(frame),
                                                  stream->call);
}

auto ChaoticGoodServerTransport::StreamDispatch::PushFrameIntoCall(
    RefCountedPtr<Stream> stream, ClientEndOfStream) {
  if (stream->message_reassembly.in_message_boundary()) {
    stream->call.FinishSends();
    // Note that we cannot remove from the stream map yet, as we
    // may yet receive a cancellation.
    return Immediate(StatusFlag{Success{}});
  } else {
    stream->message_reassembly.FailCall(
        stream->call, "Received end of stream before end of chunked message");
    return Immediate(StatusFlag{Failure{}});
  }
}

template <typename T>
void ChaoticGoodServerTransport::StreamDispatch::DispatchFrame(
    IncomingFrame frame) {
  auto stream = LookupStream(frame.header().stream_id);
  if (stream == nullptr) return;
  if (stream->client_half_closed) {
    stream->call.SpawnCancel(
        absl::InternalError("Received frame after half-close"));
    return;
  }
  if constexpr (std::is_same_v<T, ClientEndOfStream>) {
    stream->client_half_closed = true;
  }
  stream->spawn_serializer->Spawn(
      [this, stream, frame = std::move(frame)]() mutable {
        GRPC_DCHECK_NE(stream.get(), nullptr);
        auto& call = stream->call;
        return call.CancelIfFails(call.UntilCallCompletes(TrySeq(
            frame.Payload(),
            [stream = std::move(stream), this](Frame frame) mutable {
              return PushFrameIntoCall(std::move(stream),
                                       std::move(std::get<T>(frame)));
            },
            []() { return absl::OkStatus(); })));
      });
}

auto ChaoticGoodServerTransport::StreamDispatch::SendCallBody(
    uint32_t stream_id, CallInitiator call_initiator,
    std::shared_ptr<TcpCallTracer> call_tracer) {
  // Continuously send client frame with client to server messages.
  return ForEach(MessagesFrom(call_initiator),
                 [this, stream_id, call_tracer = std::move(call_tracer)](
                     MessageHandle message) mutable {
                   return message_chunker_.Send(std::move(message), stream_id,
                                                call_tracer, outgoing_frames_);
                 });
}

auto ChaoticGoodServerTransport::StreamDispatch::SendCallInitialMetadataAndBody(
    uint32_t stream_id, CallInitiator call_initiator,
    std::shared_ptr<TcpCallTracer> call_tracer,
    std::optional<ServerMetadataHandle> md) {
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD: SendCallInitialMetadataAndBody: md="
      << (md.has_value() ? (*md)->DebugString() : "null");
  const bool has_metadata = md.has_value();
  ServerMetadataHandle metadata = has_metadata ? std::move(*md) : nullptr;
  return TrySeq(
      If(
          has_metadata,
          [this, metadata = std::move(metadata), stream_id,
           call_tracer]() mutable {
            ServerInitialMetadataFrame frame;
            frame.body = ServerMetadataProtoFromGrpc(*metadata);
            frame.stream_id = stream_id;
            return outgoing_frames_.Send(
                OutgoingFrame{std::move(frame), call_tracer}, 1u);
          },
          []() { return StatusFlag(true); }),
      SendCallBody(stream_id, call_initiator, std::move(call_tracer)));
}

auto ChaoticGoodServerTransport::StreamDispatch::CallOutboundLoop(
    uint32_t stream_id, CallInitiator call_initiator) {
  return GRPC_LATENT_SEE_PROMISE(
      "CallOutboundLoop",
      Seq(call_initiator.PullServerInitialMetadata(),
          [this, stream_id,
           call_initiator](std::optional<ServerMetadataHandle> md) mutable {
            CallTracer* const tracer =
                call_initiator.arena()->GetContext<CallTracer>();
            std::shared_ptr<TcpCallTracer> call_tracer =
                (tracer != nullptr && tracer->IsSampled())
                    ? tracer->StartNewTcpTrace()
                    : nullptr;
            return Seq(
                Map(SendCallInitialMetadataAndBody(stream_id, call_initiator,
                                                   call_tracer, std::move(md)),
                    [stream_id](StatusFlag main_body_result) {
                      GRPC_TRACE_VLOG(chaotic_good, 2)
                          << "CHAOTIC_GOOD: CallOutboundLoop: stream_id="
                          << stream_id
                          << " main_body_result=" << main_body_result;
                      return Empty{};
                    }),
                call_initiator.PullServerTrailingMetadata(),
                // call_initiator's OnDone callback holds the only ref to the
                // StreamDispatch, so if we want to access StreamDispatch
                // members (outgoing_frames) after PullServerTrailingMetadata
                // completes, we need to take a ref to it.
                [outgoing_frames = outgoing_frames_, stream_id,
                 call_tracer =
                     std::move(call_tracer)](ServerMetadataHandle md) mutable {
                  ServerTrailingMetadataFrame frame;
                  frame.body = ServerMetadataProtoFromGrpc(*md);
                  frame.stream_id = stream_id;
                  return outgoing_frames.Send(
                      OutgoingFrame{std::move(frame), std::move(call_tracer)},
                      1);
                });
          }));
}

absl::Status ChaoticGoodServerTransport::StreamDispatch::NewStream(
    uint32_t stream_id,
    ClientInitialMetadataFrame client_initial_metadata_frame) {
  auto md = ClientMetadataGrpcFromProto(client_initial_metadata_frame.body);
  if (!md.ok()) {
    return md.status();
  }
  RefCountedPtr<Arena> arena(call_arena_allocator_->MakeArena());
  arena->SetContext<grpc_event_engine::experimental::EventEngine>(
      ctx_->event_engine.get());
  std::optional<CallInitiator> call_initiator;
  auto call = MakeCallPair(std::move(*md), std::move(arena));
  call_initiator.emplace(std::move(call.initiator));
  auto add_result = AddStream(stream_id, *call_initiator);
  if (!add_result.ok()) {
    call_initiator.reset();
    return add_result;
  }
  call_initiator->SpawnGuarded(
      "server-write", [self = RefAsSubclass<StreamDispatch>(), stream_id,
                       call_initiator = *call_initiator,
                       call_handler = std::move(call.handler)]() mutable {
        bool start_call = false;
        {
          MutexLock lock(self->mu_);
          if (!self->closed_) {
            ++self->in_flight_start_calls_;
            start_call = true;
          }
        }
        if (start_call) {
          self->call_destination_->StartCall(std::move(call_handler));
          MutexLock lock(self->mu_);
          GRPC_CHECK_GT(self->in_flight_start_calls_, 0u);
          --self->in_flight_start_calls_;
          self->MaybeSetShutdownStateLocked();
        }
        return If(
            start_call,
            [self = std::move(self), stream_id,
             call_initiator = std::move(call_initiator)]() mutable {
              return self->CallOutboundLoop(stream_id,
                                            std::move(call_initiator));
            },
            []() { return StatusFlag(Failure{}); });
      });
  return absl::OkStatus();
}

auto ChaoticGoodServerTransport::StreamDispatch::ProcessNextFrame(
    IncomingFrame incoming_frame) {
  return Switch(
      incoming_frame.header().type,
      Case<FrameType::kClientInitialMetadata>([&, this]() {
        return Map(
            TrySeq(
                incoming_frame.Payload(),
                [this, header = incoming_frame.header()](Frame frame) mutable {
                  return NewStream(
                      header.stream_id,
                      std::move(std::get<ClientInitialMetadataFrame>(frame)));
                }),
            [](absl::Status status) {
              if (!status.ok()) {
                LOG(ERROR) << "Failed to process client initial metadata: "
                           << status;
              }
            });
      }),
      Case<FrameType::kMessage>([&, this]() mutable {
        DispatchFrame<MessageFrame>(std::move(incoming_frame));
      }),
      Case<FrameType::kBeginMessage>([&, this]() mutable {
        DispatchFrame<BeginMessageFrame>(std::move(incoming_frame));
      }),
      Case<FrameType::kMessageChunk>([&, this]() mutable {
        DispatchFrame<MessageChunkFrame>(std::move(incoming_frame));
      }),
      Case<FrameType::kClientEndOfStream>([&, this]() mutable {
        DispatchFrame<ClientEndOfStream>(std::move(incoming_frame));
      }),
      Case<FrameType::kCancel>([&, this]() {
        auto stream = ExtractStream(incoming_frame.header().stream_id);
        GRPC_TRACE_LOG(chaotic_good, INFO)
            << "Cancel stream " << incoming_frame.header().stream_id
            << (stream != nullptr ? " (active)" : " (not found)");
        if (stream == nullptr) return;
        auto& c = stream->call;
        c.SpawnInfallible("cancel", [c]() mutable { c.Cancel(); });
      }),
      Default([&]() {
        LOG_EVERY_N_SEC(INFO, 10)
            << "Bad frame type: " << incoming_frame.header().ToString();
      }));
}

void ChaoticGoodServerTransport::StreamDispatch::OnIncomingFrame(
    IncomingFrame incoming_frame) {
  incoming_frame_spawner_->Spawn(
      [self = RefAsSubclass<StreamDispatch>(),
       incoming_frame = std::move(incoming_frame)]() mutable {
        return self->ProcessNextFrame(std::move(incoming_frame));
      });
}

ChaoticGoodServerTransport::ChaoticGoodServerTransport(
    const ChannelArgs& args, OrphanablePtr<FrameTransport> frame_transport,
    MessageChunker message_chunker)
    : state_{std::make_unique<ConstructionParameters>(args, message_chunker)},
      frame_transport_(std::move(frame_transport)) {}

ChaoticGoodServerTransport::StreamDispatch::StreamDispatch(
    const ChannelArgs& args, FrameTransport* frame_transport,
    MessageChunker message_chunker,
    RefCountedPtr<UnstartedCallDestination> call_destination)
    : channelz::DataSource(frame_transport->ctx()->socket_node),
      ctx_(frame_transport->ctx()),
      call_arena_allocator_(MakeRefCounted<CallArenaAllocator>(
          args.GetObject<ResourceQuota>()
              ->memory_quota()
              ->CreateMemoryAllocator("chaotic-good"),
          1024)),
      call_destination_(std::move(call_destination)),
      message_chunker_(message_chunker) {
  GRPC_CHECK(ctx_ != nullptr);
  auto party_arena = SimpleArenaAllocator(0)->MakeArena();
  party_arena->SetContext<grpc_event_engine::experimental::EventEngine>(
      ctx_->event_engine.get());
  party_ = Party::Make(std::move(party_arena));
  incoming_frame_spawner_ = party_->MakeSpawnSerializer();
  MpscReceiver<OutgoingFrame> outgoing_pipe(256 * 1024 * 1024);
  outgoing_frames_ = outgoing_pipe.MakeSender();
  frame_transport->Start(party_.get(), std::move(outgoing_pipe), Ref());
  SourceConstructed();
}

void ChaoticGoodServerTransport::StreamDispatch::AddData(
    channelz::DataSink sink) {
  party_->ExportToChannelz("transport_party", sink);
  MutexLock lock(mu_);
  message_chunker_.AddData(sink);
  sink.AddData("transport_state",
               channelz::PropertyList()
                   .Set("stream_map_size", stream_map_.size())
                   .Set("last_seen_new_stream_id", last_seen_new_stream_id_));
}

void ChaoticGoodServerTransport::SetCallDestination(
    RefCountedPtr<UnstartedCallDestination> call_destination) {
  MutexLock lock(mu_);
  auto* params = std::get_if<std::unique_ptr<ConstructionParameters>>(&state_);
  if (params == nullptr) return;
  auto construction_parameters = std::move(*params);
  auto dispatch = MakeRefCounted<StreamDispatch>(
      construction_parameters->args, frame_transport_.get(),
      construction_parameters->message_chunker, std::move(call_destination));
  for (auto& pending : construction_parameters->pending_watchers) {
    dispatch->StartConnectivityWatch(pending.initial_state,
                                     std::move(pending.watcher));
  }
  state_ = std::move(dispatch);
}

void ChaoticGoodServerTransport::CloseTransport(absl::Status status) {
  OrphanablePtr<FrameTransport> frame_transport;
  RefCountedPtr<StreamDispatch> dispatch;
  std::unique_ptr<ConstructionParameters> construction_parameters;
  {
    MutexLock lock(mu_);
    if (std::holds_alternative<Orphaned>(state_)) return;
    if (auto* p = std::get_if<RefCountedPtr<StreamDispatch>>(&state_);
        p != nullptr) {
      dispatch = std::move(*p);
    } else if (auto* p = std::get_if<std::unique_ptr<ConstructionParameters>>(
                   &state_);
               p != nullptr) {
      construction_parameters = std::move(*p);
    }
    state_ = Orphaned{status};
    frame_transport = std::move(frame_transport_);
  }
  if (dispatch != nullptr) {
    dispatch->OnFrameTransportClosed(status);
  }
  if (construction_parameters != nullptr) {
    for (auto& pending : construction_parameters->pending_watchers) {
      if (pending.initial_state != GRPC_CHANNEL_SHUTDOWN) {
        pending.watcher->Notify(GRPC_CHANNEL_SHUTDOWN, status);
      }
    }
  }
}

void ChaoticGoodServerTransport::Orphan() {
  CloseTransport(absl::UnavailableError("Transport closed"));
  Unref();
}

void ChaoticGoodServerTransport::StreamDispatch::MaybeSetShutdownStateLocked() {
  if (closed_ && in_flight_start_calls_ == 0 &&
      state_tracker_.state() != GRPC_CHANNEL_SHUTDOWN) {
    state_tracker_.SetState(GRPC_CHANNEL_SHUTDOWN,
                            absl::UnavailableError("transport closed"),
                            "transport closed");
  }
}

void ChaoticGoodServerTransport::StreamDispatch::OnFrameTransportClosed(
    absl::Status status) {
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD: OnFrameTransportClosed: " << status;
  // Mark transport as unavailable when the endpoint write/read failed.
  // Close all the available pipes.
  ReleasableMutexLock lock(mu_);
  closed_ = true;
  last_seen_new_stream_id_ = std::numeric_limits<uint32_t>::max();
  StreamMap stream_map = std::move(stream_map_);
  stream_map_.clear();
  MaybeSetShutdownStateLocked();
  lock.Release();

  if (!status.ok()) {
    status =
        absl::Status(status.code(), absl::StrCat("SERVER: ", status.message()));
  }
  for (auto& pair : stream_map) {
    auto stream = std::move(pair.second);
    auto& call = stream->call;
    call.SpawnInfallible("cancel",
                         [stream = std::move(stream), status]() mutable {
                           stream->call.Cancel(status);
                         });
  }
}

RefCountedPtr<ChaoticGoodServerTransport::Stream>
ChaoticGoodServerTransport::StreamDispatch::LookupStream(uint32_t stream_id) {
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD " << this << " LookupStream " << stream_id;
  MutexLock lock(mu_);
  auto it = stream_map_.find(stream_id);
  if (it == stream_map_.end()) return nullptr;
  return it->second;
}

RefCountedPtr<ChaoticGoodServerTransport::Stream>
ChaoticGoodServerTransport::StreamDispatch::ExtractStream(uint32_t stream_id) {
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD " << this << " ExtractStream " << stream_id;
  MutexLock lock(mu_);
  auto it = stream_map_.find(stream_id);
  if (it == stream_map_.end()) return nullptr;
  auto r = std::move(it->second);
  stream_map_.erase(it);
  return r;
}

absl::Status ChaoticGoodServerTransport::StreamDispatch::AddStream(
    uint32_t stream_id, CallInitiator call_initiator) {
  MutexLock lock(mu_);
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD " << this << " NewStream " << stream_id
      << " last_seen_new_stream_id_=" << last_seen_new_stream_id_;
  auto it = stream_map_.find(stream_id);
  if (closed_) {
    return absl::InternalError("Transport closed");
  }
  if (stream_id <= 0) {
    return absl::InternalError("Invalid stream id");
  } else {
    // TODO(vigneshbabu): Create an experiment that enforces that stream ids
    // are always increasing.
    last_seen_new_stream_id_ = stream_id;
  }
  if (it != stream_map_.end()) {
    return absl::InternalError("Stream already exists");
  }
  const bool on_done_added = call_initiator.OnDone(
      [self = RefAsSubclass<StreamDispatch>(), stream_id](bool) {
        GRPC_TRACE_LOG(chaotic_good, INFO)
            << "CHAOTIC_GOOD " << self.get() << " OnDone " << stream_id;
        auto stream = self->ExtractStream(stream_id);
        if (stream != nullptr) {
          auto& call = stream->call;
          call.SpawnInfallible("cancel",
                               [stream = std::move(stream)]() mutable {
                                 stream->call.Cancel();
                               });
        }
      });
  if (!on_done_added) {
    return absl::CancelledError();
  }
  stream_map_.emplace(stream_id,
                      MakeRefCounted<Stream>(std::move(call_initiator)));
  return absl::OkStatus();
}

void ChaoticGoodServerTransport::StreamDispatch::StartConnectivityWatch(
    grpc_connectivity_state state,
    OrphanablePtr<ConnectivityStateWatcherInterface> watcher) {
  MutexLock lock(mu_);
  state_tracker_.AddWatcher(state, std::move(watcher));
}

void ChaoticGoodServerTransport::StreamDispatch::StopConnectivityWatch(
    ConnectivityStateWatcherInterface* watcher) {
  MutexLock lock(mu_);
  state_tracker_.RemoveWatcher(watcher);
}

void ChaoticGoodServerTransport::PerformOp(grpc_transport_op* op) {
  bool did_stuff = false;
  const absl::Status close_status =
      !op->goaway_error.ok() ? op->goaway_error : op->disconnect_with_error;
  OrphanablePtr<FrameTransport> frame_transport;
  RefCountedPtr<StreamDispatch> dispatch;
  std::unique_ptr<ConstructionParameters> construction_parameters;
  std::optional<PendingWatcher> start_watch_for_dispatch;
  ConnectivityStateWatcherInterface* stop_watch_for_dispatch = nullptr;
  std::optional<PendingWatcher> immediate_shutdown_watcher;
  absl::Status shutdown_notify_status;
  {
    MutexLock lock(mu_);
    if (op->start_connectivity_watch != nullptr) {
      did_stuff = true;
      if (auto* p = std::get_if<RefCountedPtr<StreamDispatch>>(&state_);
          p != nullptr) {
        dispatch = *p;
        start_watch_for_dispatch = PendingWatcher{
            op->start_connectivity_watch_state,
            std::move(op->start_connectivity_watch),
        };
      } else if (auto* p = std::get_if<std::unique_ptr<ConstructionParameters>>(
                     &state_);
                 p != nullptr) {
        (*p)->pending_watchers.push_back(PendingWatcher{
            op->start_connectivity_watch_state,
            std::move(op->start_connectivity_watch),
        });
      } else if (auto* p = std::get_if<Orphaned>(&state_); p != nullptr) {
        immediate_shutdown_watcher = PendingWatcher{
            op->start_connectivity_watch_state,
            std::move(op->start_connectivity_watch),
        };
        shutdown_notify_status = p->status;
      }
    }
    if (op->stop_connectivity_watch != nullptr) {
      did_stuff = true;
      if (auto* p = std::get_if<RefCountedPtr<StreamDispatch>>(&state_);
          p != nullptr) {
        dispatch = *p;
        stop_watch_for_dispatch = op->stop_connectivity_watch;
      } else if (auto* p = std::get_if<std::unique_ptr<ConstructionParameters>>(
                     &state_);
                 p != nullptr) {
        auto& watchers = (*p)->pending_watchers;
        for (auto it = watchers.begin(); it != watchers.end(); ++it) {
          if (it->watcher.get() == op->stop_connectivity_watch) {
            watchers.erase(it);
            break;
          }
        }
      }
    }
    if (op->set_accept_stream) {
      if (op->set_accept_stream_fn != nullptr) {
        Crash(absl::StrCat(
            "set_accept_stream not supported on chaotic good transports: ",
            grpc_transport_op_string(op)));
      }
      did_stuff = true;
    }
    if (!close_status.ok()) {
      did_stuff = true;
      if (auto* p = std::get_if<RefCountedPtr<StreamDispatch>>(&state_);
          p != nullptr) {
        dispatch = *p;
      } else if (auto* p = std::get_if<std::unique_ptr<ConstructionParameters>>(
                     &state_);
                 p != nullptr) {
        construction_parameters = std::move(*p);
        state_ = Orphaned{close_status};
        frame_transport = std::move(frame_transport_);
      }
    }
    if (!did_stuff) {
      Crash(absl::StrCat("unimplemented transport perform op: ",
                         grpc_transport_op_string(op)));
    }
  }
  if (dispatch != nullptr) {
    if (start_watch_for_dispatch.has_value()) {
      dispatch->StartConnectivityWatch(
          start_watch_for_dispatch->initial_state,
          std::move(start_watch_for_dispatch->watcher));
    }
    if (stop_watch_for_dispatch != nullptr) {
      dispatch->StopConnectivityWatch(stop_watch_for_dispatch);
    }
    if (!close_status.ok()) {
      dispatch->OnFrameTransportClosed(close_status);
    }
  }
  if (immediate_shutdown_watcher.has_value() &&
      immediate_shutdown_watcher->initial_state != GRPC_CHANNEL_SHUTDOWN) {
    immediate_shutdown_watcher->watcher->Notify(GRPC_CHANNEL_SHUTDOWN,
                                                shutdown_notify_status);
  }
  if (construction_parameters != nullptr) {
    for (auto& pending : construction_parameters->pending_watchers) {
      if (pending.initial_state != GRPC_CHANNEL_SHUTDOWN) {
        pending.watcher->Notify(GRPC_CHANNEL_SHUTDOWN, close_status);
      }
    }
  }
  ExecCtx::Run(DEBUG_LOCATION, op->on_consumed, absl::OkStatus());
}

}  // namespace chaotic_good
}  // namespace grpc_core

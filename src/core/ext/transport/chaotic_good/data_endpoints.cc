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

#include "src/core/ext/transport/chaotic_good/data_endpoints.h"

#include <grpc/event_engine/event_engine.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include "src/core/channelz/property_list.h"
#include "src/core/config/config_vars.h"
#include "src/core/ext/transport/chaotic_good/tcp_frame_header.h"
#include "src/core/ext/transport/chaotic_good/tcp_ztrace_collector.h"
#include "src/core/ext/transport/chaotic_good/transport_context.h"
#include "src/core/lib/event_engine/extensions/channelz.h"
#include "src/core/lib/event_engine/extensions/tcp_trace.h"
#include "src/core/lib/event_engine/query_extensions.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/lib/promise/loop.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/race.h"
#include "src/core/lib/promise/sleep.h"
#include "src/core/lib/promise/try_seq.h"
#include "src/core/lib/transport/transport_framing_endpoint_extension.h"
#include "src/core/telemetry/default_tcp_tracer.h"
#include "src/core/telemetry/tcp_tracer.h"
#include "src/core/util/dump_args.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/latent_see.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/shared_bit_gen.h"
#include "src/core/util/string.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/inlined_vector.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace chaotic_good {

namespace data_endpoints_detail {

namespace {
const uint64_t kSecurityFramePayloadTag = 0;
}  // namespace

///////////////////////////////////////////////////////////////////////////////
// OutputBuffers

void OutputBuffers::Reader::EndReadNext() {
  mu_.lock();
  reading_ = false;
  if (GPR_UNLIKELY(!frames_.empty())) {
    // Cancellation -- we need to return the frames to the output buffer.
    // This probably messes up ordering, which messes up fairness (ordering has
    // no semantic meaning here), but this edge puts us far from
    // critical path anyway.
    auto frames = std::move(frames_);
    frames_.clear();
    send_rate_.DequeueFromReader(output_buffers_->clock_->Now());
    mu_.unlock();
    for (auto& frame : frames) {
      output_buffers_->Write(frame.payload_tag, std::move(frame.frame));
    }
  } else {
    mu_.unlock();
  }
}

Poll<std::vector<OutputBuffers::QueuedFrame>>
OutputBuffers::Reader::PollReadNext() {
  GRPC_LATENT_SEE_SCOPE("OutputBuffers::PollReadNext");
  mu_.lock();
  while (true) {
    GRPC_LATENT_SEE_SCOPE("OutputBuffers::PollReadNext::loop");
    if (frames_.empty()) {
      bool call_wakeup = false;
      if (!reading_) {
        reading_ = true;
        call_wakeup = true;
      }
      waker_ = GetContext<Activity>()->MakeNonOwningWaker();
      mu_.unlock();
      if (call_wakeup) {
        output_buffers_->WakeupScheduler();
      }
      return Pending{};
    }
    DCHECK(!reading_);
    auto frames = std::move(frames_);
    frames_.clear();
    send_rate_.DequeueFromReader(output_buffers_->clock_->Now());
    mu_.unlock();
    output_buffers_->WakeupScheduler(/*async=*/true);
    return std::move(frames);
  }
}

void OutputBuffers::Reader::SetNetworkMetrics(
    const std::optional<SendRate::NetworkSend>& network_send,
    const SendRate::NetworkMetrics& metrics) {
  mu_.lock();
  send_rate_.SetNetworkMetrics(network_send, metrics);
  mu_.unlock();
  output_buffers_->WakeupScheduler();
}

channelz::PropertyList OutputBuffers::Reader::ChannelzProperties() {
  MutexLock lock(mu_);
  return channelz::PropertyList()
      .Set("reading", reading_)
      .Merge(send_rate_.ChannelzProperties())
      .Set("queued_frames", [this]() -> std::optional<channelz::PropertyTable> {
        mu_.AssertHeld();
        if (frames_.empty()) return std::nullopt;
        channelz::PropertyTable frames;
        for (auto& frame : frames_) {
          frames.AppendRow(
              channelz::PropertyList()
                  .Set("payload_tag", frame.payload_tag)
                  .Set("header", absl::ConvertVariantTo<FrameInterface&>(
                                     frame.frame->payload)
                                     .ToString())
                  .Set("mpsc_tokens", frame.frame.tokens()));
        }
        return frames;
      }());
}

void OutputBuffers::AddData(channelz::DataSink sink) {
  sink.AddData(
      "output_buffers",
      channelz::PropertyList()
          .Set("num_readers", num_readers_.load(std::memory_order_relaxed))
          .Set("encode_alignment", encode_alignment_)
          .Set("scheduling_state",
               scheduling_state_.load(std::memory_order_relaxed))
          .Set("scheduler", scheduler_->Config()));
  scheduling_party_->ExportToChannelz("scheduling_party", sink);
}

RefCountedPtr<OutputBuffers::Reader> OutputBuffers::MakeReader(uint32_t id) {
  MutexLock lock(mu_reader_data_);
  if (readers_.size() <= id) {
    readers_.resize(id + 1);
  }
  RefCountedPtr<Reader>& reader = readers_[id];
  GRPC_DCHECK_EQ(reader.get(), nullptr);
  reader = MakeRefCounted<Reader>(Ref(), id);
  num_readers_.fetch_add(1, std::memory_order_release);
  return reader;
}

void OutputBuffers::DestroyReader(uint32_t id) {
  RefCountedPtr<Reader> reader;
  {
    MutexLock lock(mu_reader_data_);
    reader = std::move(readers_[id]);
    GRPC_DCHECK_NE(reader.get(), nullptr);
    num_readers_.fetch_sub(1, std::memory_order_release);
  }
  // Mark the reader dropped and take its unsent frames. The wakeup and the
  // requeue of those frames happen after the lock is released.
  std::vector<QueuedFrame> frames;
  Waker waker;
  {
    MutexLock lock(reader->mu_);
    GRPC_CHECK(!reader->dropped_);
    reader->dropped_ = true;
    reader->reading_ = false;
    frames = std::move(reader->frames_);
    reader->frames_.clear();
    waker = std::move(reader->waker_);
  }
  waker.Wakeup();
  for (auto& frame : frames) {
    Write(frame.payload_tag, std::move(frame.frame));
  }
}

void OutputBuffers::WakeupScheduler(bool async) {
  GRPC_LATENT_SEE_SCOPE("OutputBuffers::WakeupScheduler");
  // Every state transitions to kSchedulingWorkAvailable, so a single
  // unconditional exchange suffices. It must be an acq_rel RMW, never a plain
  // load:
  // - release: publishes our frames_queue_ Push to the scheduler.
  // - RMW: totally orders us against the scheduler's WorkAvailable->Processing
  //   transition. With a plain load (store-buffering) we may observe
  //   WorkAvailable while the scheduler's Peek misses our Push, and the
  //   scheduler goes idle with a frame queued.
  // - acquire: synchronizes with the scheduler publishing a Waker pointer.
  const uintptr_t prev_state = scheduling_state_.exchange(
      kSchedulingWorkAvailable, std::memory_order_acq_rel);
  switch (prev_state) {
    case kSchedulingProcessing:
    case kSchedulingWorkAvailable:
      return;
    default: {
      // Idle: value is a pointer to a waker. The exchange made us its sole
      // owner.
      Waker* waker = reinterpret_cast<Waker*>(prev_state);
      if (async) {
        waker->WakeupAsync();
      } else {
        waker->Wakeup();
      }
      delete waker;
      return;
    }
  }
}

Poll<Empty> OutputBuffers::SchedulerPollForWork() {
  GRPC_LATENT_SEE_SCOPE("OutputBuffers::SchedulerPollForWork");
  auto state = scheduling_state_.load(std::memory_order_acquire);
  while (true) {
    switch (state) {
      case kSchedulingProcessing: {
        // We were processing, now we're done.
        Waker* waker = new Waker(GetContext<Activity>()->MakeNonOwningWaker());
        // CAS acq rel to make sure we acquire waker pointers on failure.
        if (!scheduling_state_.compare_exchange_weak(
                state, reinterpret_cast<uintptr_t>(waker),
                std::memory_order_acq_rel)) {
          delete waker;
          continue;
        }
        return Pending{};
      }
      case kSchedulingWorkAvailable: {
        // Must be an acq_rel RMW (pairs with the RMW in WakeupScheduler): a
        // relaxed store here can be reordered after the Peek in Schedule().
        if (!scheduling_state_.compare_exchange_weak(
                state, kSchedulingProcessing, std::memory_order_acq_rel)) {
          continue;
        }
        return Empty{};
      }
      default:
        return Pending{};
    }
    LOG(FATAL) << "Unreachable state: " << state;
  }
}

void OutputBuffers::Schedule() {
  GRPC_LATENT_SEE_SCOPE("OutputBuffers::Schedule");
  auto* first_message = frames_queue_.Peek();
  if (first_message == nullptr) return;
  std::vector<SchedulingData> scheduling_data;
  uint64_t queued_tokens = 0;
  {
    GRPC_LATENT_SEE_SCOPE("OutputBuffers::Schedule::CollectData1");
    MutexLock lock(mu_reader_data_);
    scheduling_data.reserve(readers_.size());
    for (const auto& reader : readers_) {
      scheduling_data.emplace_back(reader);
    }
    queued_tokens = mpsc_probe_.QueuedTokens();
  }
  // Note that we use the number of queued tokens as the scheduling metric,
  // not number of bytes on the wire.
  // When we enqueue to the mpsc we don't know the wire size, since we don't
  // know that the bytes are going out over a TCP collective, or whether they'll
  // hit data endpoints or be inlined on a control channel.
  scheduler_->NewStep(queued_tokens, first_message->frame.tokens());
  const auto now = clock_->Now();
  {
    GRPC_LATENT_SEE_SCOPE("OutputBuffers::Schedule::CollectData2");
    for (size_t i = 0; i < scheduling_data.size(); ++i) {
      SchedulingData& scheduling = scheduling_data[i];
      if (scheduling.reader == nullptr) continue;
      scheduling.reader->mu_.lock();
      auto delivery_data = scheduling.reader->send_rate_.GetDeliveryData(now);
      bool reading = scheduling.reader->reading_;
      scheduling.reader->mu_.unlock();
      scheduler_->AddChannel(i, reading, delivery_data);
    }
  }
  {
    GRPC_LATENT_SEE_SCOPE("OutputBuffers::Schedule::MakePlan");
    scheduler_->MakePlan(*ztrace_collector_);
  }
  {
    GRPC_LATENT_SEE_SCOPE("OutputBuffers::Schedule::PlaceMessages");
    while (true) {
      auto* message = frames_queue_.Peek();
      if (message == nullptr) break;
      auto selected_reader =
          scheduler_->AllocateMessage(message->frame.tokens());
      if (!selected_reader.has_value()) {
        // No reader is ready to read this frame.
        // We'll try again later.
        break;
      }
      ztrace_collector_->Append([this, message, selected_reader]() {
        auto& frame =
            absl::ConvertVariantTo<FrameInterface&>(message->frame->payload);
        return WriteLargeFrameHeaderTrace{
            message->payload_tag, WriteSizeForFrame(*message), *selected_reader,
            frame.MakeHeader().stream_id};
      });
      SchedulingData& scheduling = scheduling_data[*selected_reader];
      scheduling.queued_bytes += WriteSizeForFrame(*message);
      scheduling.frames.emplace_back(std::move(*message));
      frames_queue_.Pop();
    }
  }
  {
    GRPC_LATENT_SEE_SCOPE("OutputBuffers::Schedule::PublishSchedule");
    for (auto& scheduling : scheduling_data) {
      if (scheduling.frames.empty()) continue;
      auto& reader = scheduling.reader;
      DCHECK_NE(reader.get(), nullptr);
      reader->mu_.lock();
      if (reader->dropped_) {
        // Frames were assigned to this reader, but it's not allocated anymore.
        auto frames = std::move(scheduling.frames);
        scheduling.frames.clear();
        reader->mu_.unlock();
        for (auto& frame : frames) {
          Write(frame.payload_tag, std::move(frame.frame));
        }
        continue;
      }
      reader->send_rate_.EnqueueToReader(scheduling.queued_bytes, now);
      for (auto& frame : scheduling.frames) {
        reader->frames_.push_back(std::move(frame));
      }
      reader->reading_ = false;
      auto waker = std::move(reader->waker_);
      reader->mu_.unlock();
      waker.WakeupAsync();
    }
  }
}

void OutputBuffers::Write(uint64_t payload_tag,
                          MpscQueued<OutgoingFrame> output_buffer) {
  GRPC_LATENT_SEE_SCOPE("OutputBuffers::Write");
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD: " << this
      << " Queue data frame write, payload_tag=" << payload_tag;
  mu_write_.lock();
  frames_queue_.Push(QueuedFrame{payload_tag, std::move(output_buffer)});
  mu_write_.unlock();
  WakeupScheduler();
}

///////////////////////////////////////////////////////////////////////////////
// SecureFrameQueue

void SecureFrameQueue::Write(SliceBuffer buffer) {
  ReleasableMutexLock lock(mu_);
  // The frame header only carries a 32 bit payload length: assert instead
  // of silently truncating, like the other frame serialization sites do.
  DCHECK_LE(buffer.Length(), std::numeric_limits<uint32_t>::max());
  uint32_t frame_length = static_cast<uint32_t>(buffer.Length());
  uint32_t frame_padding =
      DataConnectionPadding(frame_length, encode_alignment_);
  // Mirror the check in Endpoint::ReadLoop: a payload whose length
  // overflows once alignment padding is added can never be read back.
  DCHECK_LE(frame_length, std::numeric_limits<uint32_t>::max() - frame_padding);
  uint32_t header_padding = DataConnectionPadding(
      TcpDataFrameHeader::kFrameHeaderSize, encode_alignment_);
  auto slice = MutableSlice::CreateUninitialized(
      TcpDataFrameHeader::kFrameHeaderSize + header_padding);
  TcpDataFrameHeader{0, 0, frame_length}.Serialize(slice.data());
  if (header_padding != 0) {
    memset(slice.data() + TcpDataFrameHeader::kFrameHeaderSize, 0,
           header_padding);
  }
  all_frames_.Append(Slice(std::move(slice)));
  all_frames_.TakeAndAppend(buffer);
  if (frame_padding != 0) {
    auto padding = MutableSlice::CreateUninitialized(frame_padding);
    memset(padding.data(), 0, frame_padding);
    all_frames_.Append(Slice(std::move(padding)));
  }
  auto waker = std::move(read_waker_);
  lock.Release();
  waker.Wakeup();
}

///////////////////////////////////////////////////////////////////////////////
// InputQueues

InputQueue::ReadTicket InputQueue::Read(uint64_t payload_tag) {
  MutexLock lock(mu_);
  if (!closed_error_.ok()) {
    return ReadTicket(MakeRefCounted<Completion>(payload_tag, closed_error_),
                      nullptr);
  }
  if (read_requested_.Set(payload_tag)) {
    return ReadTicket(
        MakeRefCounted<Completion>(
            payload_tag, absl::UnavailableError("Duplicate read requested")),
        Ref());
  }
  auto it = completions_.find(payload_tag);
  if (it != completions_.end()) {
    return ReadTicket(it->second, Ref());
  }
  auto completion = MakeRefCounted<Completion>(payload_tag);
  completions_.emplace(payload_tag, completion);
  return ReadTicket(std::move(completion), Ref());
}

void InputQueue::CompleteRead(uint64_t payload_tag, SliceBuffer buffer) {
  GRPC_LATENT_SEE_SCOPE("InputQueue::CompleteRead");
  if (payload_tag == 0) return;
  mu_.lock();
  if (!closed_error_.ok()) {
    mu_.unlock();
    return;
  }
  if (read_completed_.Set(payload_tag)) {
    mu_.unlock();
    return;
  }
  auto c = completions_.extract(payload_tag);
  if (!c.empty()) {
    auto& completion = c.mapped();
    mu_.unlock();
    completion->mu.lock();
    completion->result.emplace(std::move(buffer));
    completion->ready = true;
    auto waker = std::move(completion->waker);
    completion->mu.unlock();
    waker.Wakeup();
    return;
  }
  completions_.emplace(
      payload_tag, MakeRefCounted<Completion>(payload_tag, std::move(buffer)));
  mu_.unlock();
}

void InputQueue::Cancel(Completion* completion) {
  mu_.lock();
  GRPC_TRACE_LOG(chaotic_good, INFO)
      << "CHAOTIC_GOOD: Cancel payload_tag #" << completion->payload_tag;
  read_completed_.Set(completion->payload_tag);
  auto c = completions_.extract(completion->payload_tag);
  if (!c.empty()) {
    auto& completion = c.mapped();
    mu_.unlock();
    completion->mu.lock();
    auto waker = std::move(completion->waker);
    completion->mu.unlock();
    waker.Wakeup();
  } else {
    mu_.unlock();
  }
}

void InputQueue::AddData(channelz::DataSink sink) {
  MutexLock lock(mu_);
  sink.AddData("input_queue",
               channelz::PropertyList()
                   .Set("read_requested", absl::StrCat(read_requested_))
                   .Set("read_completed", absl::StrCat(read_completed_))
                   .Set("closed_error", closed_error_));
}

void InputQueue::SetClosed(absl::Status status) {
  mu_.lock();
  if (!closed_error_.ok()) {
    mu_.unlock();
    return;
  }
  if (status.ok()) status = absl::UnavailableError("transport closed");
  closed_error_ = std::move(status);
  absl::Status error_to_propagate = closed_error_;
  auto completions = std::move(completions_);
  completions_.clear();
  Waker await_closed = std::move(await_closed_);
  mu_.unlock();
  await_closed.Wakeup();
  for (auto& [tag, completion] : completions) {
    completion->mu.lock();
    if (!completion->ready) {
      completion->result = error_to_propagate;
      completion->ready = true;
      auto waker = std::move(completion->waker);
      completion->mu.unlock();
      waker.Wakeup();
    } else {
      completion->mu.unlock();
    }
  }
}

///////////////////////////////////////////////////////////////////////////////
// Endpoint

namespace {
RefCountedPtr<channelz::SocketNode> MakeSocketNode(
    const TransportContextPtr& ctx, const PromiseEndpoint& endpoint) {
  std::string peer_string =
      grpc_event_engine::experimental::ResolvedAddressToString(
          endpoint.GetPeerAddress())
          .value_or("unknown");
  return MakeRefCounted<channelz::SocketNode>(
      grpc_event_engine::experimental::ResolvedAddressToString(
          endpoint.GetLocalAddress())
          .value_or("unknown"),
      peer_string, absl::StrCat("chaotic-good ", peer_string),
      ctx->socket_node->security());
}

TransportFramingEndpointExtension* GetTransportFramingEndpointExtension(
    PromiseEndpoint& endpoint) {
  return grpc_event_engine::experimental::QueryExtension<
      TransportFramingEndpointExtension>(
      endpoint.GetEventEngineEndpoint().get());
}

class MetricsCollector
    : public RefCounted<MetricsCollector, NonPolymorphicRefCount> {
 public:
  explicit MetricsCollector(
      Clock* clock,
      grpc_event_engine::experimental::EventEngine::Endpoint& endpoint)
      : clock_(clock), telemetry_info_(endpoint.GetTelemetryInfo()) {
    if (telemetry_info_ == nullptr) return;
    delivery_rate_ = telemetry_info_->GetMetricKey("delivery_rate");
    rtt_ = telemetry_info_->GetMetricKey("net_rtt_usec");
    if (!rtt_.has_value()) rtt_ = telemetry_info_->GetMetricKey("srtt");
    min_rtt_ = telemetry_info_->GetMetricKey("min_rtt");
    data_notsent_ = telemetry_info_->GetMetricKey("data_notsent");
    byte_offset_ = telemetry_info_->GetMetricKey("byte_offset");
    congestion_window_ = telemetry_info_->GetMetricKey("congestion_window");
    snd_ssthresh_ = telemetry_info_->GetMetricKey("snd_ssthresh");
    packet_retx_ = telemetry_info_->GetMetricKey("packet_retx");
    packet_spurious_retx_ =
        telemetry_info_->GetMetricKey("packet_spurious_retx");
    packet_sent_ = telemetry_info_->GetMetricKey("packet_sent");
    packet_delivered_ = telemetry_info_->GetMetricKey("packet_delivered");
    packet_delivered_ce_ = telemetry_info_->GetMetricKey("packet_delivered_ce");
    data_retx_ = telemetry_info_->GetMetricKey("data_retx");
    data_sent_ = telemetry_info_->GetMetricKey("data_sent");
    pacing_rate_ = telemetry_info_->GetMetricKey("pacing_rate");
    reordering_ = telemetry_info_->GetMetricKey("reordering");
    recurring_retrans_ = telemetry_info_->GetMetricKey("recurring_retrans");
    busy_usec_ = telemetry_info_->GetMetricKey("busy_usec");
    rwnd_limited_usec_ = telemetry_info_->GetMetricKey("rwnd_limited_usec");
    sndbuf_limited_usec_ = telemetry_info_->GetMetricKey("sndbuf_limited_usec");
    is_delivery_rate_app_limited_ =
        telemetry_info_->GetMetricKey("is_delivery_rate_app_limited");

    absl::InlinedVector<size_t, 24> keys;
    if (delivery_rate_.has_value()) keys.push_back(*delivery_rate_);
    if (byte_offset_.has_value()) keys.push_back(*byte_offset_);
    if (rtt_.has_value()) keys.push_back(*rtt_);
    if (min_rtt_.has_value()) keys.push_back(*min_rtt_);
    if (data_notsent_.has_value()) keys.push_back(*data_notsent_);
    if (congestion_window_.has_value()) keys.push_back(*congestion_window_);
    if (snd_ssthresh_.has_value()) keys.push_back(*snd_ssthresh_);
    if (packet_retx_.has_value()) keys.push_back(*packet_retx_);
    if (packet_spurious_retx_.has_value()) {
      keys.push_back(*packet_spurious_retx_);
    }
    if (packet_sent_.has_value()) keys.push_back(*packet_sent_);
    if (packet_delivered_.has_value()) keys.push_back(*packet_delivered_);
    if (packet_delivered_ce_.has_value()) keys.push_back(*packet_delivered_ce_);
    if (data_retx_.has_value()) keys.push_back(*data_retx_);
    if (data_sent_.has_value()) keys.push_back(*data_sent_);
    if (pacing_rate_.has_value()) keys.push_back(*pacing_rate_);
    if (reordering_.has_value()) keys.push_back(*reordering_);
    if (recurring_retrans_.has_value()) keys.push_back(*recurring_retrans_);
    if (busy_usec_.has_value()) keys.push_back(*busy_usec_);
    if (rwnd_limited_usec_.has_value()) keys.push_back(*rwnd_limited_usec_);
    if (sndbuf_limited_usec_.has_value()) keys.push_back(*sndbuf_limited_usec_);
    if (is_delivery_rate_app_limited_.has_value()) {
      keys.push_back(*is_delivery_rate_app_limited_);
    }
    requested_metrics_ = telemetry_info_->GetMetricsSet(keys);
  }

  bool HasAnyMetrics() const {
    // Checking this subset of metrics is sufficient to determine if it has
    // any metrics
    return delivery_rate_.has_value() || rtt_.has_value() ||
           min_rtt_.has_value() || data_notsent_.has_value() ||
           byte_offset_.has_value() || congestion_window_.has_value() ||
           snd_ssthresh_.has_value() || packet_retx_.has_value();
  }

  std::shared_ptr<
      grpc_event_engine::experimental::EventEngine::Endpoint::MetricsSet>
  requested_metrics() const {
    return requested_metrics_;
  }

  std::tuple<SendRate::NetworkMetrics, std::optional<uint64_t>>
  GetNetworkMetrics(
      grpc_event_engine::experimental::EventEngine::Endpoint::WriteEvent event,
      absl::Span<const grpc_event_engine::experimental::EventEngine::Endpoint::
                     WriteMetric>
          metrics,
      uint64_t message_size) const {
    SendRate::NetworkMetrics net_metrics;
    std::optional<int64_t> data_notsent;
    std::optional<int64_t> byte_offset;
    for (const auto& metric : metrics) {
      if (metric.key == delivery_rate_) {
        net_metrics.bytes_per_nanosecond = metric.value * 1e-9;
      }
      if (metric.key == rtt_ && metric.value > 0) {
        net_metrics.rtt_usec = metric.value;
      }
      if (metric.key == data_notsent_) {
        data_notsent = metric.value;
      }
      if (metric.key == byte_offset_) {
        byte_offset = metric.value;
      }
    }
    if (event != grpc_event_engine::experimental::EventEngine::Endpoint::
                     WriteEvent::kSendMsg) {
      byte_offset = std::nullopt;
      data_notsent = std::nullopt;
    }
    std::optional<uint64_t> bytes_outstanding;
    if (byte_offset.has_value() && data_notsent.has_value()) {
      bytes_outstanding = *data_notsent + message_size - *byte_offset;
    }
    return {net_metrics, bytes_outstanding};
  }

  grpc_event_engine::experimental::EventEngine::Endpoint::WriteEventSink
  MakeWriteEventSink(size_t write_size,
                     RefCountedPtr<OutputBuffers::Reader> reader,
                     std::vector<std::shared_ptr<TcpCallTracer>> tracers,
                     std::shared_ptr<TcpZTraceCollector> ztrace_collector) {
    using grpc_event_engine::experimental::EventEngine;
    return EventEngine::Endpoint::WriteEventSink(
        requested_metrics(),
        {EventEngine::Endpoint::WriteEvent::kSendMsg,
         EventEngine::Endpoint::WriteEvent::kScheduled,
         EventEngine::Endpoint::WriteEvent::kSent,
         EventEngine::Endpoint::WriteEvent::kAcked},
        [reader, ztrace_collector, write_size, tracers = std::move(tracers),
         self = Ref()](
            EventEngine::Endpoint::WriteEvent event, absl::Time timestamp,
            std::vector<EventEngine::Endpoint::WriteMetric> metrics) {
          GRPC_LATENT_SEE_SCOPE("MetricsCollector::WriteEventSink");
          std::vector<std::pair<absl::string_view, int64_t>> ztrace_metrics;
          std::vector<TcpCallTracer::TcpEventMetric> tcp_tracer_metrics;
          ztrace_metrics.reserve(metrics.size());
          if (!tracers.empty()) tcp_tracer_metrics.reserve(metrics.size());

          for (const auto [id, value] : metrics) {
            if (auto name = self->telemetry_info_->GetMetricName(id);
                name.has_value()) {
              ztrace_metrics.push_back({*name, value});
              if (!tracers.empty()) {
                tcp_tracer_metrics.push_back({*name, value});
              }
            }
          }

          if (!tracers.empty()) {
            for (const auto& tracer : tracers) {
              tracer->RecordEvent(event, timestamp, 0, tcp_tracer_metrics);
            }
          }

          ztrace_collector->Append([event, timestamp,
                                    ztrace_metrics = std::move(ztrace_metrics),
                                    reader_id = reader->id()]() mutable {
            return EndpointWriteMetricsTrace{
                timestamp, event, std::move(ztrace_metrics), reader_id};
          });
          auto [net_metrics, data_notsent] =
              self->GetNetworkMetrics(event, metrics, write_size);
          std::optional<SendRate::NetworkSend> network_send;
          if (event == EventEngine::Endpoint::WriteEvent::kSent ||
              data_notsent.has_value()) {
            network_send = SendRate::NetworkSend{
                self->clock_->Now() +
                    absl::ToInt64Nanoseconds(timestamp - absl::Now()),
                static_cast<uint64_t>(data_notsent.value_or(write_size))};
          }
          reader->SetNetworkMetrics(network_send, net_metrics);
        });
  }

 private:
  Clock* const clock_;
  std::optional<size_t> delivery_rate_;
  std::optional<size_t> rtt_;
  std::optional<size_t> min_rtt_;
  std::optional<size_t> data_notsent_;
  std::optional<size_t> byte_offset_;
  std::optional<size_t> congestion_window_;
  std::optional<size_t> snd_ssthresh_;
  std::optional<size_t> packet_retx_;
  std::optional<size_t> packet_spurious_retx_;
  std::optional<size_t> packet_sent_;
  std::optional<size_t> packet_delivered_;
  std::optional<size_t> packet_delivered_ce_;
  std::optional<size_t> data_retx_;
  std::optional<size_t> data_sent_;
  std::optional<size_t> pacing_rate_;
  std::optional<size_t> reordering_;
  std::optional<size_t> recurring_retrans_;
  std::optional<size_t> busy_usec_;
  std::optional<size_t> rwnd_limited_usec_;
  std::optional<size_t> sndbuf_limited_usec_;
  std::optional<size_t> is_delivery_rate_app_limited_;
  std::shared_ptr<
      grpc_event_engine::experimental::EventEngine::Endpoint::MetricsSet>
      requested_metrics_;
  std::shared_ptr<
      grpc_event_engine::experimental::EventEngine::Endpoint::TelemetryInfo>
      telemetry_info_;
};
}  // namespace

auto Endpoint::PullDataPayload(RefCountedPtr<EndpointContext> ctx) {
  return Map(
      ctx->reader->Next(),
      [ctx](
          ValueOrFailure<std::vector<OutputBuffers::QueuedFrame>> queued_frames)
          -> ValueOrFailure<std::pair<
              SliceBuffer, std::vector<std::shared_ptr<TcpCallTracer>>>> {
        if (!queued_frames.ok()) return Failure{};
        GRPC_TRACE_LOG(chaotic_good, INFO)
            << "CHAOTIC_GOOD: " << ctx->reader.Get() << " "
            << ResolvedAddressToString(ctx->endpoint->GetPeerAddress())
                   .value_or("peer-unknown")
            << " Write " << queued_frames->size()
            << " frames to data endpoint #" << ctx->id;
        using grpc_event_engine::experimental::EventEngine;

        GRPC_LATENT_SEE_SCOPE("SerializePayload");
        // Frame everything into a slice buffer.
        SliceBuffer buffer;
        std::vector<std::shared_ptr<TcpCallTracer>> tracers;
        tracers.reserve(queued_frames->size());
        const size_t header_padding = DataConnectionPadding(
            TcpDataFrameHeader::kFrameHeaderSize, ctx->encode_alignment);
        const size_t header_size =
            TcpDataFrameHeader::kFrameHeaderSize + header_padding;
        auto header_frames = MutableSlice::CreateUninitialized(
            header_size * queued_frames->size() + ctx->encode_alignment);
        auto padding_mut =
            header_frames.TakeFirstNoInline(ctx->encode_alignment);
        memset(padding_mut.data(), 0, ctx->encode_alignment);
        auto padding = Slice(std::move(padding_mut));
        for (size_t i = 0; i < queued_frames->size(); ++i) {
          auto& queued_frame = (*queued_frames)[i];
          if (queued_frame.frame->call_tracer != nullptr) {
            queued_frame.frame->call_tracer->RecordConnectionTuple(
                ctx->local_addr, ctx->peer_addr);
            tracers.push_back(queued_frame.frame->call_tracer);
          }
          auto& frame = absl::ConvertVariantTo<FrameInterface&>(
              queued_frame.frame->payload);
          auto hdr = header_frames.TakeFirstNoInline(header_size);
          const uint32_t payload_length = frame.MakeHeader().payload_length;
          TcpDataFrameHeader{queued_frame.payload_tag, ctx->clock->Now(),
                             payload_length}
              .Serialize(hdr.data());
          memset(hdr.data() + TcpDataFrameHeader::kFrameHeaderSize, 0,
                 header_padding);
          buffer.AppendIndexed(Slice(std::move(hdr)));
          frame.SerializePayload(buffer);
          const size_t frame_padding =
              DataConnectionPadding(payload_length, ctx->encode_alignment);
          if (frame_padding != 0) {
            buffer.AppendIndexed(padding.RefSubSlice(0, frame_padding));
          }
        }
        return std::pair{std::move(buffer), std::move(tracers)};
      });
}

auto Endpoint::WriteLoop(RefCountedPtr<EndpointContext> ctx) {
  auto metrics_collector = MakeRefCounted<MetricsCollector>(
      ctx->clock, *ctx->endpoint->GetEventEngineEndpoint());
  return Loop([ctx = std::move(ctx),
               metrics_collector = std::move(metrics_collector)]() {
    return TrySeq(
        GRPC_LATENT_SEE_PROMISE(
            "DataEndpointPullPayload",
            Race(PullDataPayload(ctx),
                 Map(ctx->secure_frame_queue->Next(),
                     [](SliceBuffer x)
                         -> ValueOrFailure<std::pair<
                             SliceBuffer,
                             std::vector<std::shared_ptr<TcpCallTracer>>>> {
                       return std::pair{
                           std::move(x),
                           std::vector<std::shared_ptr<TcpCallTracer>>{}};
                     }))),
        [ctx, metrics_collector](
            std::pair<SliceBuffer, std::vector<std::shared_ptr<TcpCallTracer>>>
                result) {
          SliceBuffer& buffer = result.first;
          std::vector<std::shared_ptr<TcpCallTracer>> tracers =
              std::move(result.second);
          ctx->ztrace_collector->Append(
              WriteBytesToEndpointTrace{buffer.Length(), ctx->id});
          PromiseEndpoint::WriteArgs write_args;
          auto now = Timestamp::Now();
          static const Duration kMetricsUpdateInterval = Duration::Milliseconds(
              ConfigVars::Get().ChaoticGoodMetricsUpdateIntervalMs());
          if (metrics_collector != nullptr &&
              (!tracers.empty() ||
               now - ctx->last_metrics_update > kMetricsUpdateInterval)) {
            ctx->last_metrics_update = now;
            write_args.set_metrics_sink(metrics_collector->MakeWriteEventSink(
                buffer.Length(), ctx->reader->Ref(), std::move(tracers),
                ctx->ztrace_collector));
          }
          auto write_promise = Map(
              AddGeneratedErrorPrefix(
                  [ctx]() {
                    return absl::StrCat(
                        "DATA_CHANNEL: ",
                        ResolvedAddressToString(ctx->endpoint->GetPeerAddress())
                            .value_or("peer-unknown"),
                        "#", ctx->id);
                  },
                  GRPC_LATENT_SEE_PROMISE(
                      "DataEndpointWrite",
                      ctx->endpoint->Write(std::move(buffer),
                                           std::move(write_args)))),
              [ctx](absl::Status status) {
                ctx->ztrace_collector->Append([id = ctx->id, &status]() {
                  return FinishWriteBytesToEndpointTrace{id, status};
                });
                GRPC_TRACE_LOG(chaotic_good, INFO)
                    << "CHAOTIC_GOOD: " << ctx->reader.Get() << " "
                    << "Write done to data endpoint #" << ctx->id
                    << " status: " << status;
                // This acquires the reader lock, but we don't expect too much
                // contention here. In most cases, only one thread will be
                // accessing the lock.
                ctx->reader->FinishEndpointWrite();
                return status;
              });

          Duration actual_delay = Duration::Zero();
          if (ctx->delay_percent > 0 &&
              ctx->delay_duration > Duration::Zero()) {
            if (absl::Uniform(SharedBitGen(), 0, 100) < ctx->delay_percent) {
              actual_delay = ctx->delay_duration;
            }
          }

          return Seq(Sleep(actual_delay),
                     [write_promise = std::move(write_promise)](
                         absl::Status status) mutable {
                       return std::move(write_promise);
                     });
        },
        [id = ctx->id, reader = ctx->reader->Ref()]() -> LoopCtl<absl::Status> {
          GRPC_TRACE_LOG(chaotic_good, INFO)
              << "CHAOTIC_GOOD: " << reader.get() << " "
              << "Write done to data endpoint #" << id;
          return Continue{};
        });
  });
}

auto Endpoint::ReadLoop(RefCountedPtr<EndpointContext> ctx) {
  return Loop([ctx = std::move(ctx)]() {
    return TrySeq(
        GRPC_LATENT_SEE_PROMISE(
            "DataEndpointReadHdr",
            ctx->endpoint->ReadSlice(
                TcpDataFrameHeader::kFrameHeaderSize +
                DataConnectionPadding(TcpDataFrameHeader::kFrameHeaderSize,
                                      ctx->decode_alignment))),
        [id = ctx->id,
         ctx](Slice frame_header) -> absl::StatusOr<TcpDataFrameHeader> {
          auto hdr = TcpDataFrameHeader::Parse(frame_header.data());
          if (!hdr.ok()) return hdr.status();
          if (hdr->payload_length > ctx->max_receive_message_length) {
            return absl::ResourceExhaustedError(absl::StrCat(
                "Received message larger than max (", hdr->payload_length,
                " vs. ", ctx->max_receive_message_length, ")"));
          }
          uint32_t padding =
              DataConnectionPadding(hdr->payload_length, ctx->decode_alignment);
          if (hdr->payload_length >
              std::numeric_limits<uint32_t>::max() - padding) {
            return absl::InvalidArgumentError(
                "Integer overflow in payload length plus padding");
          }
          GRPC_TRACE_LOG(chaotic_good, INFO)
              << "CHAOTIC_GOOD: Read " << *hdr << " on data connection #" << id;
          return hdr;
        },
        [ctx](TcpDataFrameHeader frame_header) {
          ctx->ztrace_collector->Append(ReadDataHeaderTrace{frame_header});
          return Map(
              TryStaple(GRPC_LATENT_SEE_PROMISE(
                            "DataEndpointRead",
                            ctx->endpoint->Read(frame_header.payload_length +
                                                DataConnectionPadding(
                                                    frame_header.payload_length,
                                                    ctx->decode_alignment))),
                        frame_header),
              [id = ctx->id, frame_header](auto x) {
                GRPC_TRACE_LOG(chaotic_good, INFO)
                    << "CHAOTIC_GOOD: Complete read " << frame_header
                    << " on data connection #" << id
                    << " status: " << x.status();
                return x;
              });
        },
        [ctx](std::tuple<SliceBuffer, TcpDataFrameHeader> buffer_frame)
            -> LoopCtl<absl::Status> {
          auto& [buffer, frame_header] = buffer_frame;
          GRPC_TRACE_LOG(chaotic_good, INFO)
              << "CHAOTIC_GOOD: Complete read " << frame_header
              << " on data connection #" << ctx->id;
          buffer.RemoveLastNBytesNoInline(DataConnectionPadding(
              frame_header.payload_length, ctx->decode_alignment));
          if (GPR_UNLIKELY(frame_header.payload_tag ==
                           kSecurityFramePayloadTag)) {
            ReceiveSecurityFrame(*ctx->endpoint, std::move(buffer));
          } else {
            ctx->input_queues->CompleteRead(frame_header.payload_tag,
                                            std::move(buffer));
          }
          return Continue{};
        });
  });
}

void Endpoint::ReceiveSecurityFrame(PromiseEndpoint& endpoint,
                                    SliceBuffer buffer) {
  auto* transport_framing_endpoint_extension =
      GetTransportFramingEndpointExtension(endpoint);
  if (transport_framing_endpoint_extension == nullptr) return;
  transport_framing_endpoint_extension->ReceiveFrame(std::move(buffer));
}

void Endpoint::AddData(channelz::DataSink sink) {
  auto properties =
      channelz::PropertyList()
          .Set("now", ctx_->clock->Now())
          .Set("encode_alignment", ctx_->encode_alignment)
          .Set("decode_alignment", ctx_->decode_alignment)
          .Set("secure_frame_bytes_queued",
               [this]() -> std::optional<uint64_t> {
                 if (ctx_->secure_frame_queue.Get() == nullptr) {
                   return std::nullopt;
                 }
                 return ctx_->secure_frame_queue->InstantaneousQueuedBytes();
               }())
          .Set("enable_tracing", ctx_->enable_tracing);
  if (auto* reader = ctx_->reader.Get(); reader != nullptr) {
    properties.Merge(reader->ChannelzProperties());
  }
  sink.AddData(absl::StrCat("endpoint", ctx_->id), std::move(properties));
  party_->ExportToChannelz(absl::StrCat("endpoint_party", ctx_->id), sink);
}

Endpoint::Endpoint(uint32_t id, uint32_t encode_alignment,
                   uint32_t decode_alignment,
                   uint32_t max_receive_message_length, Clock* clock,
                   RefCountedPtr<OutputBuffers> output_buffers,
                   RefCountedPtr<InputQueue> input_queues,
                   PendingConnection pending_connection, bool enable_tracing,
                   TransportContextPtr ctx,
                   std::shared_ptr<TcpZTraceCollector> ztrace_collector) {
  auto ep_ctx = MakeRefCounted<EndpointContext>();
  ctx_ = ep_ctx;
  ep_ctx->id = id;
  ep_ctx->encode_alignment = encode_alignment;
  ep_ctx->decode_alignment = decode_alignment;
  ep_ctx->max_receive_message_length = max_receive_message_length;
  ep_ctx->enable_tracing = enable_tracing;
  ep_ctx->output_buffers = std::move(output_buffers);
  ep_ctx->input_queues = std::move(input_queues);
  ep_ctx->ztrace_collector = std::move(ztrace_collector);
  ep_ctx->arena = SimpleArenaAllocator(0)->MakeArena();
  ep_ctx->arena->SetContext(ctx->event_engine.get());
  ep_ctx->clock = clock;
  ep_ctx->delay_duration = Duration::Milliseconds(
      ctx->args.GetInt("grpc.experimental.chaotic_good.endpoint_delay_ms")
          .value_or(0));
  ep_ctx->delay_percent =
      ctx->args.GetInt("grpc.experimental.chaotic_good.endpoint_delay_percent")
          .value_or(0);
  ep_ctx->transport_ctx = std::move(ctx);
  party_ = Party::Make(ep_ctx->arena);
  party_->Spawn(
      "write",
      [ep_ctx, pending_connection = std::move(pending_connection)]() mutable {
        return TrySeq(
            pending_connection.Await(),
            [ep_ctx = std::move(ep_ctx)](PromiseEndpoint ep) mutable {
              ep_ctx->local_addr =
                  TcpCallTracer::ExtractResolvedAddress(ep.GetLocalAddress());
              ep_ctx->peer_addr =
                  TcpCallTracer::ExtractResolvedAddress(ep.GetPeerAddress());

              GRPC_TRACE_LOG(chaotic_good, INFO)
                  << "CHAOTIC_GOOD: data endpoint " << ep_ctx->id << " to "
                  << grpc_event_engine::experimental::ResolvedAddressToString(
                         ep.GetPeerAddress())
                         .value_or("<<unknown peer address>>")
                  << " ready";
              RefCountedPtr<channelz::SocketNode> socket_node;
              if (ep_ctx->transport_ctx->socket_node != nullptr) {
                auto* channelz_endpoint =
                    grpc_event_engine::experimental::QueryExtension<
                        grpc_event_engine::experimental::ChannelzExtension>(
                        ep.GetEventEngineEndpoint().get());
                socket_node = MakeSocketNode(ep_ctx->transport_ctx, ep);
                socket_node->AddParent(
                    ep_ctx->transport_ctx->socket_node.get());
                if (channelz_endpoint != nullptr) {
                  channelz_endpoint->SetSocketNode(socket_node);
                }
              }
              auto endpoint = std::make_shared<PromiseEndpoint>(std::move(ep));
              ep_ctx->endpoint = endpoint;
              // Enable RPC receive coalescing after the transport setup is
              // complete. At this point all the settings frames should have
              // been read.
              if (ep_ctx->decode_alignment != 1) {
                endpoint->EnableRpcReceiveCoalescing();
              }
              if (ep_ctx->enable_tracing) {
                auto* epte = grpc_event_engine::experimental::QueryExtension<
                    grpc_event_engine::experimental::TcpTraceExtension>(
                    endpoint->GetEventEngineEndpoint().get());
                if (epte != nullptr &&
                    ep_ctx->transport_ctx->stats_plugin_group != nullptr) {
                  epte->EnableTcpTelemetry(
                      ep_ctx->transport_ctx->stats_plugin_group
                          ->GetCollectionScope(),
                      /*is_control_endpoint=*/false,
                      ep_ctx->transport_ctx->trace_full_buffer);
                  epte->SetTcpTracer(std::make_shared<DefaultTcpTracer>(
                      ep_ctx->transport_ctx->stats_plugin_group));
                }
              }
              ep_ctx->secure_frame_queue.Set(
                  MakeRefCounted<SecureFrameQueue>(ep_ctx->encode_alignment));
              auto* transport_framing_endpoint_extension =
                  GetTransportFramingEndpointExtension(*endpoint);
              if (transport_framing_endpoint_extension != nullptr) {
                transport_framing_endpoint_extension->SetSendFrameCallback(
                    [ep_ctx](SliceBuffer data) {
                      ep_ctx->secure_frame_queue->Write(std::move(data));
                    });
              }
              auto read_party = Party::Make(ep_ctx->arena);
              read_party->Spawn(
                  "read",
                  [ep_ctx]() mutable { return ReadLoop(std::move(ep_ctx)); },
                  [ep_ctx](absl::Status status) {
                    GRPC_TRACE_LOG(chaotic_good, INFO)
                        << "CHAOTIC_GOOD: read party done: " << status;
                    ep_ctx->input_queues->SetClosed(std::move(status));
                  });
              // Register reader only after the data connection is established.
              auto reader = ep_ctx->output_buffers->MakeReader(ep_ctx->id);
              ep_ctx->reader.Set(reader);
              // Drop the reader on WriteLoop exit or cancellation.
              struct ScopedReader {
                RefCountedPtr<OutputBuffers::Reader> reader;
                ScopedReader() = delete;
                explicit ScopedReader(RefCountedPtr<OutputBuffers::Reader> r)
                    : reader(std::move(r)) {}
                ScopedReader(const ScopedReader&) = delete;
                ScopedReader& operator=(const ScopedReader&) = delete;
                ScopedReader(ScopedReader&&) = default;
                ScopedReader& operator=(ScopedReader&&) = default;
                ~ScopedReader() {
                  if (reader != nullptr) reader->Drop();
                }
              };
              return Map(GRPC_LATENT_SEE_PROMISE("DataEndpointWrite",
                                                 WriteLoop(std::move(ep_ctx))),
                         [read_party, socket_node = std::move(socket_node),
                          scoped_reader = ScopedReader(std::move(reader))](
                             auto x) { return x; });
            });
      },
      [ep_ctx](absl::Status status) {
        GRPC_TRACE_LOG(chaotic_good, INFO)
            << "CHAOTIC_GOOD: write party done: " << status;
        ep_ctx->input_queues->SetClosed(std::move(status));
      });
}

}  // namespace data_endpoints_detail

///////////////////////////////////////////////////////////////////////////////
// DataEndpoints

DataEndpoints::DataEndpoints(
    std::vector<PendingConnection> endpoints_vec, TransportContextPtr ctx,
    uint32_t encode_alignment, uint32_t decode_alignment,
    uint32_t max_receive_message_length,
    std::shared_ptr<TcpZTraceCollector> ztrace_collector, bool enable_tracing,
    std::string scheduler_config, data_endpoints_detail::Clock* clock)
    : channelz::DataSource(ctx->socket_node),
      output_buffers_(MakeRefCounted<data_endpoints_detail::OutputBuffers>(
          clock, encode_alignment, ztrace_collector,
          std::move(scheduler_config), ctx)),
      input_queues_(MakeRefCounted<data_endpoints_detail::InputQueue>()) {
  for (size_t i = 0; i < endpoints_vec.size(); ++i) {
    endpoints_.emplace_back(std::make_unique<data_endpoints_detail::Endpoint>(
        i, encode_alignment, decode_alignment, max_receive_message_length,
        clock, output_buffers_, input_queues_, std::move(endpoints_vec[i]),
        enable_tracing, ctx, ztrace_collector));
  }
  SourceConstructed();
}

void DataEndpoints::AddData(channelz::DataSink sink) {
  output_buffers_->AddData(sink);
  input_queues_->AddData(sink);
  struct EndpointInfoCollector {
    explicit EndpointInfoCollector(int remaining)
        : remaining(remaining), endpoints(remaining) {}
    Mutex mu;
    int remaining ABSL_GUARDED_BY(mu) = 0;
    Json::Array endpoints ABSL_GUARDED_BY(mu);
  };
  MutexLock lock(mu_);
  for (size_t i = 0; i < endpoints_.size(); ++i) {
    endpoints_[i]->AddData(sink);
  }
}

}  // namespace chaotic_good
}  // namespace grpc_core

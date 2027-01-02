//
// Copyright 2018 gRPC authors.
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
//
//

#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/support/sync.h>
#include <grpc/support/time.h>
#include <grpcpp/alarm.h>
#include <grpcpp/completion_queue.h>
#include <grpcpp/impl/completion_queue_tag.h>

#include <functional>
#include <memory>
#include <utility>

#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/surface/completion_queue.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/sync.h"
#include "src/core/util/time.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"

namespace grpc {

namespace internal {

namespace {
using grpc_event_engine::experimental::EventEngine;
}  // namespace

class AlarmImpl : public grpc::internal::CompletionQueueTag {
 public:
  AlarmImpl()
      : event_engine_(grpc_event_engine::experimental::GetDefaultEventEngine()),
        cq_(nullptr),
        tag_(nullptr) {
    gpr_ref_init(&refs_, 1);
  }
  ~AlarmImpl() override {}
  bool FinalizeResult(void** tag, bool* /*status*/) override {
    {
      grpc_core::MutexLock lock(mu_);
      *tag = tag_;
    }
    Unref();
    return true;
  }
  void Set(grpc::CompletionQueue* cq, gpr_timespec deadline, void* tag) {
    grpc_core::ExecCtx exec_ctx;
    GRPC_CQ_INTERNAL_REF(cq->cq(), "alarm");
    Ref();
    {
      grpc_core::MutexLock lock(mu_);
      GRPC_CHECK(!cq_armed_);
      GRPC_CHECK(!callback_armed_);
      cq_ = cq->cq();
      tag_ = tag;
      GRPC_CHECK(grpc_cq_begin_op(cq_, this));
      Ref();
      cq_armed_ = true;
      cq_timer_handle_ = event_engine_->RunAfter(
          grpc_core::Timestamp::FromTimespecRoundUp(deadline) -
              grpc_core::ExecCtx::Get()->Now(),
          [this] { OnCQAlarm(absl::OkStatus()); });
    }
    Unref();
  }
  void Set(gpr_timespec deadline, std::function<void(bool)> f) {
    grpc_core::ExecCtx exec_ctx;
    // Don't use any CQ at all. Instead just use the timer to fire the function
    Ref();
    {
      grpc_core::MutexLock lock(mu_);
      GRPC_CHECK(!callback_armed_);
      GRPC_CHECK(!cq_armed_);
      callback_ = std::move(f);
      Ref();
      callback_armed_ = true;
      callback_timer_handle_ = event_engine_->RunAfter(
          grpc_core::Timestamp::FromTimespecRoundUp(deadline) -
              grpc_core::ExecCtx::Get()->Now(),
          [this] { OnCallbackAlarm(true); });
    }
    Unref();
  }
  void Cancel() {
    grpc_core::ExecCtx exec_ctx;
    Ref();
    bool cancel_callback = false;
    bool cancel_cq = false;
    {
      grpc_core::MutexLock lock(mu_);
      if (callback_armed_ &&
          callback_timer_handle_ != EventEngine::TaskHandle::kInvalid) {
        const EventEngine::TaskHandle handle = std::exchange(
            callback_timer_handle_, EventEngine::TaskHandle::kInvalid);
        cancel_callback = event_engine_->Cancel(handle);
      }
      if (cq_armed_ && cq_timer_handle_ != EventEngine::TaskHandle::kInvalid) {
        const EventEngine::TaskHandle handle =
            std::exchange(cq_timer_handle_, EventEngine::TaskHandle::kInvalid);
        cancel_cq = event_engine_->Cancel(handle);
      }
    }
    if (cancel_callback) {
      event_engine_->Run([this] { OnCallbackAlarm(/*is_ok=*/false); });
    }
    if (cancel_cq) {
      event_engine_->Run(
          [this] { OnCQAlarm(absl::CancelledError("cancelled")); });
    }
    Unref();
  }
  void Destroy() {
    Cancel();
    Unref();
  }

 private:
  void OnCQAlarm(grpc_error_handle error) {
    grpc_core::ExecCtx exec_ctx;
    grpc_completion_queue* cq = nullptr;
    {
      grpc_core::MutexLock lock(mu_);
      cq_armed_ = false;
      cq_timer_handle_ = EventEngine::TaskHandle::kInvalid;
      // Preserve the cq and reset the cq_ so that the alarm
      // can be reset when the alarm tag is delivered.
      cq = cq_;
      cq_ = nullptr;
    }
    grpc_cq_end_op(
        cq, this, error,
        [](void* /*arg*/, grpc_cq_completion* /*completion*/) {}, nullptr,
        &completion_);
    GRPC_CQ_INTERNAL_UNREF(cq, "alarm");
  }

  void OnCallbackAlarm(bool is_ok) {
    grpc_core::ExecCtx exec_ctx;
    std::function<void(bool)> callback;
    {
      grpc_core::MutexLock lock(mu_);
      callback_armed_ = false;
      callback_timer_handle_ = EventEngine::TaskHandle::kInvalid;
      callback = std::exchange(callback_, nullptr);
    }
    callback(is_ok);
    Unref();
  }

  void Ref() { gpr_ref(&refs_); }
  void Unref() {
    if (gpr_unref(&refs_)) {
      delete this;
    }
  }

  grpc_core::Mutex mu_;
  std::shared_ptr<grpc_event_engine::experimental::EventEngine> event_engine_;
  bool cq_armed_ ABSL_GUARDED_BY(mu_) = false;
  EventEngine::TaskHandle cq_timer_handle_ ABSL_GUARDED_BY(mu_) =
      EventEngine::TaskHandle::kInvalid;
  bool callback_armed_ ABSL_GUARDED_BY(mu_) = false;
  EventEngine::TaskHandle callback_timer_handle_ ABSL_GUARDED_BY(mu_) =
      EventEngine::TaskHandle::kInvalid;
  gpr_refcount refs_;
  grpc_cq_completion completion_;
  // completion queue where events about this alarm will be posted
  grpc_completion_queue* cq_ ABSL_GUARDED_BY(mu_);
  void* tag_ ABSL_GUARDED_BY(mu_);
  std::function<void(bool)> callback_ ABSL_GUARDED_BY(mu_);
};
}  // namespace internal

Alarm::Alarm() : alarm_(new internal::AlarmImpl()) {}

void Alarm::SetInternal(grpc::CompletionQueue* cq, gpr_timespec deadline,
                        void* tag) {
  // Note that we know that alarm_ is actually an internal::AlarmImpl
  // but we declared it as the base pointer to avoid a forward declaration
  // or exposing core data structures in the C++ public headers.
  // Thus it is safe to use a static_cast to the subclass here, and the
  // C++ style guide allows us to do so in this case
  static_cast<internal::AlarmImpl*>(alarm_)->Set(cq, deadline, tag);
}

void Alarm::SetInternal(gpr_timespec deadline, std::function<void(bool)> f) {
  // Note that we know that alarm_ is actually an internal::AlarmImpl
  // but we declared it as the base pointer to avoid a forward declaration
  // or exposing core data structures in the C++ public headers.
  // Thus it is safe to use a static_cast to the subclass here, and the
  // C++ style guide allows us to do so in this case
  static_cast<internal::AlarmImpl*>(alarm_)->Set(deadline, std::move(f));
}

Alarm::~Alarm() {
  if (alarm_ != nullptr) {
    static_cast<internal::AlarmImpl*>(alarm_)->Destroy();
  }
}

void Alarm::Cancel() { static_cast<internal::AlarmImpl*>(alarm_)->Cancel(); }
}  // namespace grpc

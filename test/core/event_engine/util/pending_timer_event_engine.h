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

#ifndef GRPC_TEST_CORE_EVENT_ENGINE_UTIL_PENDING_TIMER_EVENT_ENGINE_H
#define GRPC_TEST_CORE_EVENT_ENGINE_UTIL_PENDING_TIMER_EVENT_ENGINE_H

#include <grpc/event_engine/event_engine.h>
#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <utility>

#include "src/core/util/grpc_check.h"
#include "src/core/util/sync.h"
#include "test/core/event_engine/util/delegating_event_engine.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/any_invocable.h"

namespace grpc_event_engine::experimental {

// DelegatingEventEngine wrapper that can capture a single RunAfter() callback
// and return false from Cancel() for that handle, exercising the documented
// EventEngine::Cancel() contract when a callback has already begun
// dispatching.
//
// Note: If the captured callback holds a transitive reference back to this
// EventEngine, callers must invoke ClearCapturedTimer() (or RunCapturedTimer())
// during teardown to break the cycle.
class PendingTimerEventEngine final : public DelegatingEventEngine {
 public:
  explicit PendingTimerEventEngine(std::shared_ptr<EventEngine> engine)
      : DelegatingEventEngine(std::move(engine)) {}

  TaskHandle RunAfter(Duration when, Closure* closure) override {
    GRPC_CHECK(closure != nullptr);
    return RunAfter(when, [closure]() { closure->Run(); });
  }

  TaskHandle RunAfter(Duration when,
                      absl::AnyInvocable<void()> closure) override {
    {
      grpc_core::MutexLock lock(mu_);
      if (capture_next_) {
        GRPC_CHECK(captured_closure_ == nullptr);
        capture_next_ = false;
        captured_handle_ = {++next_handle_id_, kSyntheticHandleSalt};
        captured_closure_ = std::move(closure);
        return captured_handle_;
      }
    }
    return DelegatingEventEngine::RunAfter(when, std::move(closure));
  }

  bool Cancel(TaskHandle handle) override {
    if (handle.keys[1] == kSyntheticHandleSalt) {
      grpc_core::MutexLock lock(mu_);
      if (handle == captured_handle_ && captured_closure_ != nullptr) {
        ++cancel_attempted_count_;
      }
      return false;
    }
    return DelegatingEventEngine::Cancel(handle);
  }

  void ArmCaptureNextTimer() {
    grpc_core::MutexLock lock(mu_);
    capture_next_ = true;
  }

  bool HasCapturedTimer() {
    grpc_core::MutexLock lock(mu_);
    return captured_closure_ != nullptr;
  }

  size_t CancelAttemptedCount() {
    grpc_core::MutexLock lock(mu_);
    return cancel_attempted_count_;
  }

  void RunCapturedTimer() {
    absl::AnyInvocable<void()> cb;
    {
      grpc_core::MutexLock lock(mu_);
      cb = std::move(captured_closure_);
      captured_handle_ = TaskHandle::kInvalid;
    }
    GRPC_CHECK(cb != nullptr);
    cb();
  }

  void ClearCapturedTimer() {
    absl::AnyInvocable<void()> cb;
    {
      grpc_core::MutexLock lock(mu_);
      cb = std::move(captured_closure_);
      captured_handle_ = TaskHandle::kInvalid;
    }
  }

 private:
  static constexpr intptr_t kSyntheticHandleSalt = -1;
  grpc_core::Mutex mu_;
  bool capture_next_ ABSL_GUARDED_BY(mu_) = false;
  intptr_t next_handle_id_ ABSL_GUARDED_BY(mu_) = 0;
  TaskHandle captured_handle_ ABSL_GUARDED_BY(mu_) = TaskHandle::kInvalid;
  absl::AnyInvocable<void()> captured_closure_ ABSL_GUARDED_BY(mu_);
  size_t cancel_attempted_count_ ABSL_GUARDED_BY(mu_) = 0;
};

}  // namespace grpc_event_engine::experimental

#endif  // GRPC_TEST_CORE_EVENT_ENGINE_UTIL_PENDING_TIMER_EVENT_ENGINE_H

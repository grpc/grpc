//
//
// Copyright 2015 gRPC authors.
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
#include <grpc/support/time.h>
#include <grpcpp/alarm.h>
#include <grpcpp/completion_queue.h>

#include <atomic>
#include <chrono>  // NOLINT(build/c++11)
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "src/core/util/notification.h"
#include "src/core/util/sync.h"
#include "test/core/event_engine/util/delegating_event_engine.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/time/time.h"

namespace grpc {
namespace {

TEST(AlarmTest, RegularExpiry) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm;
  alarm.Set(&cq, grpc_timeout_seconds_to_deadline(1), junk);

  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, RegularExpiryMultiSet) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm;

  for (int i = 0; i < 3; i++) {
    alarm.Set(&cq, grpc_timeout_seconds_to_deadline(1), junk);

    void* output_tag;
    bool ok;
    const CompletionQueue::NextStatus status =
        cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));

    EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
    EXPECT_TRUE(ok);
    EXPECT_EQ(junk, output_tag);
  }
}

TEST(AlarmTest, RegularExpiryMultiSetMultiCQ) {
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm;

  for (int i = 0; i < 3; i++) {
    CompletionQueue cq;
    alarm.Set(&cq, grpc_timeout_seconds_to_deadline(1), junk);

    void* output_tag;
    bool ok;
    const CompletionQueue::NextStatus status =
        cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));

    EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
    EXPECT_TRUE(ok);
    EXPECT_EQ(junk, output_tag);
  }
}

struct Completion {
  bool completed = false;
  std::mutex mu;
  std::condition_variable cv;
};

TEST(AlarmTest, CallbackRegularExpiry) {
  Alarm alarm;

  auto c = std::make_shared<Completion>();
  alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(1),
            [c](bool ok) {
              EXPECT_TRUE(ok);
              std::lock_guard<std::mutex> l(c->mu);
              c->completed = true;
              c->cv.notify_one();
            });

  std::unique_lock<std::mutex> l(c->mu);
  EXPECT_TRUE(c->cv.wait_until(
      l, std::chrono::system_clock::now() + std::chrono::seconds(10),
      [c] { return c->completed; }));
}

TEST(AlarmTest, CallbackZeroExpiry) {
  Alarm alarm;

  auto c = std::make_shared<Completion>();
  alarm.Set(grpc_timeout_seconds_to_deadline(0), [c](bool ok) {
    EXPECT_TRUE(ok);
    std::lock_guard<std::mutex> l(c->mu);
    c->completed = true;
    c->cv.notify_one();
  });

  std::unique_lock<std::mutex> l(c->mu);
  EXPECT_TRUE(c->cv.wait_until(
      l, std::chrono::system_clock::now() + std::chrono::seconds(10),
      [c] { return c->completed; }));
}

TEST(AlarmTest, CallbackNegativeExpiry) {
  Alarm alarm;

  auto c = std::make_shared<Completion>();
  alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(-1),
            [c](bool ok) {
              EXPECT_TRUE(ok);
              std::lock_guard<std::mutex> l(c->mu);
              c->completed = true;
              c->cv.notify_one();
            });

  std::unique_lock<std::mutex> l(c->mu);
  EXPECT_TRUE(c->cv.wait_until(
      l, std::chrono::system_clock::now() + std::chrono::seconds(10),
      [c] { return c->completed; }));
}

TEST(AlarmTest, MultithreadedRegularExpiry) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  void* output_tag;
  bool ok;
  CompletionQueue::NextStatus status;
  Alarm alarm;

  std::thread t1([&alarm, &cq, &junk] {
    alarm.Set(&cq, grpc_timeout_seconds_to_deadline(1), junk);
  });

  std::thread t2([&cq, &ok, &output_tag, &status] {
    status =
        cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));
  });

  t1.join();
  t2.join();
  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, DeprecatedRegularExpiry) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm(&cq, grpc_timeout_seconds_to_deadline(1), junk);

  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, MoveConstructor) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm first;
  first.Set(&cq, grpc_timeout_seconds_to_deadline(1), junk);
  Alarm second(std::move(first));
  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));
  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, MoveAssignment) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm first;
  first.Set(&cq, grpc_timeout_seconds_to_deadline(1), junk);
  Alarm second(std::move(first));
  first = std::move(second);

  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, RegularExpiryChrono) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  std::chrono::system_clock::time_point one_sec_deadline =
      std::chrono::system_clock::now() + std::chrono::seconds(1);
  Alarm alarm;
  alarm.Set(&cq, one_sec_deadline, junk);

  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, ZeroExpiry) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm;
  alarm.Set(&cq, grpc_timeout_seconds_to_deadline(0), junk);

  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(1));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, NegativeExpiry) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm;
  alarm.Set(&cq, grpc_timeout_seconds_to_deadline(-1), junk);

  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(1));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

// Infinite past or unix epoch should fire immediately.
TEST(AlarmTest, InfPastExpiry) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm;
  alarm.Set(&cq, gpr_inf_past(GPR_CLOCK_REALTIME), junk);

  void* output_tag;
  bool ok;
  CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);

  alarm.Set(&cq, std::chrono::system_clock::time_point(), junk);
  status = cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_TRUE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, Cancellation) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm;
  alarm.Set(&cq, grpc_timeout_seconds_to_deadline(10), junk);
  alarm.Cancel();

  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(1));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_FALSE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, CancellationMultiSet) {
  // Tests the cancellation and re-Set paths together.
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  Alarm alarm;
  // First iteration
  alarm.Set(&cq, grpc_timeout_seconds_to_deadline(5), junk);
  alarm.Cancel();
  void* output_tag;
  bool ok;
  CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));
  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_FALSE(ok);
  EXPECT_EQ(junk, output_tag);
  // Second iteration
  alarm.Set(&cq, grpc_timeout_seconds_to_deadline(5), junk);
  alarm.Cancel();
  status = cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(10));
  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_FALSE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, CallbackCancellation) {
  Alarm alarm;

  auto c = std::make_shared<Completion>();
  alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(10),
            [c](bool ok) {
              EXPECT_FALSE(ok);
              std::lock_guard<std::mutex> l(c->mu);
              c->completed = true;
              c->cv.notify_one();
            });
  alarm.Cancel();

  std::unique_lock<std::mutex> l(c->mu);
  EXPECT_TRUE(c->cv.wait_until(
      l, std::chrono::system_clock::now() + std::chrono::seconds(1),
      [c] { return c->completed; }));
}

TEST(AlarmTest, CallbackCancellationMultiSet) {
  // Tests the cancellation and re-Set paths.
  Alarm alarm;
  // First iteration
  {
    grpc_core::Notification notification;
    alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(10),
              [&notification](bool ok) {
                EXPECT_FALSE(ok);
                notification.Notify();
              });
    alarm.Cancel();
    notification.WaitForNotification();
  }
  // First iteration
  {
    grpc_core::Notification notification;
    alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(10),
              [&notification](bool ok) {
                EXPECT_FALSE(ok);
                notification.Notify();
              });
    alarm.Cancel();
    notification.WaitForNotification();
  }
}

TEST(AlarmTest, CallbackCancellationLocked) {
  Alarm alarm;

  auto c = std::make_shared<Completion>();
  alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(10),
            [c](bool ok) {
              EXPECT_FALSE(ok);
              std::lock_guard<std::mutex> l(c->mu);
              c->completed = true;
              c->cv.notify_one();
            });
  std::unique_lock<std::mutex> l(c->mu);
  alarm.Cancel();

  EXPECT_TRUE(c->cv.wait_until(
      l, std::chrono::system_clock::now() + std::chrono::seconds(1),
      [c] { return c->completed; }));
}

TEST(AlarmTest, SetDestruction) {
  CompletionQueue cq;
  void* junk = reinterpret_cast<void*>(1618033);
  {
    Alarm alarm;
    alarm.Set(&cq, grpc_timeout_seconds_to_deadline(10), junk);
  }

  void* output_tag;
  bool ok;
  const CompletionQueue::NextStatus status =
      cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(1));

  EXPECT_EQ(status, CompletionQueue::GOT_EVENT);
  EXPECT_FALSE(ok);
  EXPECT_EQ(junk, output_tag);
}

TEST(AlarmTest, CallbackSetDestruction) {
  auto c = std::make_shared<Completion>();
  {
    Alarm alarm;
    alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(10),
              [c](bool ok) {
                EXPECT_FALSE(ok);
                std::lock_guard<std::mutex> l(c->mu);
                c->completed = true;
                c->cv.notify_one();
              });
  }

  std::unique_lock<std::mutex> l(c->mu);
  EXPECT_TRUE(c->cv.wait_until(
      l, std::chrono::system_clock::now() + std::chrono::seconds(1),
      [c] { return c->completed; }));
}

TEST(AlarmTest, UnsetDestruction) {
  CompletionQueue cq;
  Alarm alarm;
}

TEST(AlarmTest, CallbackSetInCallback) {
  Completion c;
  std::mutex alarm_mu;
  Alarm alarm;
  {
    std::lock_guard<std::mutex> l(alarm_mu);
    alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(1),
              [&](bool ok) {
                EXPECT_TRUE(ok);
                std::lock_guard<std::mutex> l(alarm_mu);
                alarm.Set(
                    std::chrono::system_clock::now() + std::chrono::seconds(1),
                    [&](bool ok) {
                      EXPECT_TRUE(ok);
                      std::lock_guard<std::mutex> l(c.mu);
                      c.completed = true;
                      c.cv.notify_one();
                    });
              });
  }
  std::unique_lock<std::mutex> l(c.mu);
  c.cv.wait(l, [&] { return c.completed; });
}

TEST(AlarmTest, CallbackSetInCallbackPreservesActiveCaptures) {
  grpc_core::Notification outer_done;
  grpc_core::Notification done;
  Alarm alarm;
  auto captured_state = std::make_shared<int>(42);
  alarm.Set(
      std::chrono::system_clock::now(),
      [&alarm, &outer_done, &done, state = std::move(captured_state)](bool ok) {
        EXPECT_TRUE(ok);
        ASSERT_NE(state, nullptr);
        EXPECT_EQ(*state, 42);
        alarm.Set(std::chrono::system_clock::now(), [&done](bool ok) {
          EXPECT_TRUE(ok);
          done.Notify();
        });
        // `state` belongs to the outer lambda closure and must remain alive
        // after re-arming `alarm.Set(...)` inside the callback.
        ASSERT_NE(state, nullptr);
        EXPECT_EQ(*state, 42);
        outer_done.Notify();
      });
  outer_done.WaitForNotification();
  done.WaitForNotification();
}

using grpc_event_engine::experimental::DelegatingEventEngine;
using grpc_event_engine::experimental::EventEngine;
using grpc_event_engine::experimental::SetDefaultEventEngine;
using grpc_event_engine::experimental::ShutdownDefaultEventEngine;

class ControlledAlarmEventEngine final : public DelegatingEventEngine {
 public:
  using DelegatingEventEngine::Run;
  using DelegatingEventEngine::RunAfter;

  // If set, RunAfter runs the first scheduled timer on a worker thread and
  // waits up to `run_after_wait` for `external_done` (or closure completion
  // if external_done == nullptr) before returning the TaskHandle.
  void SetFireFirstTimerInRunAfter(
      absl::Duration run_after_wait,
      grpc_core::Notification* external_done = nullptr) {
    fire_first_in_run_after_ = true;
    run_after_wait_ = run_after_wait;
    external_done_ = external_done;
  }

  // If set, Run() executes the closure on a separate worker thread and joins
  // it before returning (safe because Cancel() drops mu_ before Run()).
  void SetJoinInRun(bool join) { join_in_run_ = join; }

  bool finished_inside_run_after() const {
    return finished_inside_run_after_.load();
  }
  TaskHandle last_cancelled_handle() {
    grpc_core::MutexLock lock(mu_);
    return last_cancelled_handle_;
  }
  int cancel_calls() const { return cancel_calls_.load(); }

  absl::AnyInvocable<void()> TakePending(intptr_t id) {
    grpc_core::MutexLock lock(mu_);
    auto it = pending_.find(id);
    if (it == pending_.end()) return nullptr;
    auto closure = std::move(it->second);
    pending_.erase(it);
    return closure;
  }

  TaskHandle RunAfter(Duration /*when*/,
                      absl::AnyInvocable<void()> closure) override {
    const intptr_t id = next_id_.fetch_add(1);
    const TaskHandle handle{id, 1};
    if (fire_first_in_run_after_ && id == 1) {
      grpc_core::Notification started;
      auto* done_to_wait = external_done_;
      auto closure_done = std::make_shared<grpc_core::Notification>();
      if (done_to_wait == nullptr) done_to_wait = closure_done.get();
      {
        grpc_core::MutexLock lock(mu_);
        workers_.emplace_back(
            [cb = std::move(closure), &started, closure_done]() mutable {
              started.Notify();
              cb();  // Includes trailing Unref() -> delete AlarmImpl.
              closure_done->Notify();
            });
      }
      started.WaitForNotification();
      // Without AlarmImpl::mu_ holding across RunAfter, cb() runs to
      // completion and deletes AlarmImpl before RunAfter returns.
      finished_inside_run_after_.store(
          done_to_wait->WaitForNotificationWithTimeout(run_after_wait_));
      return handle;
    }
    grpc_core::MutexLock lock(mu_);
    pending_.emplace(id, std::move(closure));
    return handle;
  }

  bool Cancel(TaskHandle handle) override {
    EXPECT_NE(handle, TaskHandle::kInvalid);
    cancel_calls_.fetch_add(1);
    absl::AnyInvocable<void()> dropped;
    {
      grpc_core::MutexLock lock(mu_);
      last_cancelled_handle_ = handle;
      auto it = pending_.find(handle.keys[0]);
      if (it == pending_.end()) return false;
      dropped = std::move(it->second);
      pending_.erase(it);
    }
    return true;
  }

  void Run(absl::AnyInvocable<void()> closure) override {
    if (join_in_run_) {
      std::thread worker([cb = std::move(closure)]() mutable { cb(); });
      worker.join();
      return;
    }
    grpc_core::MutexLock lock(mu_);
    workers_.emplace_back([cb = std::move(closure)]() mutable { cb(); });
  }

  void JoinWorkers() {
    std::vector<std::thread> to_join;
    {
      grpc_core::MutexLock lock(mu_);
      to_join.swap(workers_);
    }
    for (auto& t : to_join) {
      if (t.joinable()) t.join();
    }
  }

  ~ControlledAlarmEventEngine() override { JoinWorkers(); }

 private:
  std::atomic<intptr_t> next_id_{1};
  bool fire_first_in_run_after_ = false;
  absl::Duration run_after_wait_ = absl::ZeroDuration();
  grpc_core::Notification* external_done_ = nullptr;
  bool join_in_run_ = false;
  std::atomic<bool> finished_inside_run_after_{false};
  std::atomic<int> cancel_calls_{0};
  grpc_core::Mutex mu_;
  std::map<intptr_t, absl::AnyInvocable<void()>> pending_;
  TaskHandle last_cancelled_handle_ = TaskHandle::kInvalid;
  std::vector<std::thread> workers_;
};

TEST(AlarmTest, CallbackInfPastDestroysAlarmInCallback) {
  // Keep gRPC initialized across delete raw_alarm on the worker thread,
  // without holding a reference to `engine`.
  Alarm keep_grpc_init;
  auto engine = std::make_shared<ControlledAlarmEventEngine>();
  engine->SetFireFirstTimerInRunAfter(absl::Milliseconds(200));
  SetDefaultEventEngine(engine);

  grpc_core::Notification done;
  Alarm* raw_alarm = new Alarm();
  raw_alarm->Set(gpr_inf_past(GPR_CLOCK_REALTIME), [raw_alarm, &done](bool ok) {
    EXPECT_TRUE(ok);
    delete raw_alarm;
    done.Notify();
  });
  EXPECT_FALSE(engine->finished_inside_run_after());
  done.WaitForNotification();

  engine->JoinWorkers();
  engine.reset();
  ShutdownDefaultEventEngine();
}

TEST(AlarmTest, CallbackInfPastReArmPreservesNewHandle) {
  Alarm keep_grpc_init;
  auto engine = std::make_shared<ControlledAlarmEventEngine>();
  engine->SetFireFirstTimerInRunAfter(absl::Milliseconds(200));
  SetDefaultEventEngine(engine);

  {
    grpc_core::Notification first_done;
    grpc_core::Notification second_done;
    Alarm alarm;
    alarm.Set(gpr_inf_past(GPR_CLOCK_REALTIME), [&alarm, &first_done,
                                                 &second_done](bool ok) {
      EXPECT_TRUE(ok);
      alarm.Set(std::chrono::system_clock::now() + std::chrono::seconds(60),
                [&second_done](bool ok2) {
                  EXPECT_FALSE(ok2);
                  second_done.Notify();
                });
      first_done.Notify();
    });
    EXPECT_FALSE(engine->finished_inside_run_after());
    first_done.WaitForNotification();
    alarm.Cancel();
    EXPECT_EQ(engine->last_cancelled_handle(), (EventEngine::TaskHandle{2, 1}));
    second_done.WaitForNotification();
  }

  engine->JoinWorkers();
  engine.reset();
  ShutdownDefaultEventEngine();
}

TEST(AlarmTest, CqInfPastDestroysAlarmImmediately) {
  // Construct `cq` before SetDefaultEventEngine so `cq` keeps gRPC initialized
  // without holding a reference to `engine`.
  CompletionQueue cq;
  grpc_core::Notification poller_done;
  auto engine = std::make_shared<ControlledAlarmEventEngine>();
  engine->SetFireFirstTimerInRunAfter(absl::Milliseconds(200), &poller_done);
  SetDefaultEventEngine(engine);

  Alarm* raw_alarm = new Alarm();
  void* expected_tag = reinterpret_cast<void*>(0x1234);
  std::thread poller([&cq, raw_alarm, expected_tag, &poller_done] {
    void* output_tag = nullptr;
    bool ok = false;
    ASSERT_TRUE(cq.Next(&output_tag, &ok));
    EXPECT_TRUE(ok);
    EXPECT_EQ(output_tag, expected_tag);
    delete raw_alarm;
    poller_done.Notify();
  });
  raw_alarm->Set(&cq, gpr_inf_past(GPR_CLOCK_REALTIME), expected_tag);
  EXPECT_FALSE(engine->finished_inside_run_after());
  poller.join();

  engine->JoinWorkers();
  engine.reset();
  ShutdownDefaultEventEngine();

  cq.Shutdown();
  void* drain_tag = nullptr;
  bool drain_ok = false;
  while (cq.Next(&drain_tag, &drain_ok)) {
  }
}

TEST(AlarmTest, CancelRacesCallbackDestroyingAlarm) {
  Alarm keep_grpc_init;
  auto engine = std::make_shared<ControlledAlarmEventEngine>();
  engine->SetJoinInRun(true);
  SetDefaultEventEngine(engine);

  grpc_core::Notification done;
  Alarm* raw_alarm = new Alarm();
  raw_alarm->Set(std::chrono::system_clock::now() + std::chrono::seconds(60),
                 [raw_alarm, &done](bool ok) {
                   EXPECT_FALSE(ok);
                   delete raw_alarm;
                   done.Notify();
                 });
  raw_alarm->Cancel();
  EXPECT_TRUE(done.HasBeenNotified());

  engine->JoinWorkers();
  engine.reset();
  ShutdownDefaultEventEngine();
}

TEST(AlarmTest, DoubleCancelAndDestroy) {
  Alarm keep_grpc_init;
  CompletionQueue cq;
  auto engine = std::make_shared<ControlledAlarmEventEngine>();
  SetDefaultEventEngine(engine);

  {
    Alarm unset_alarm;
    unset_alarm.Cancel();
    unset_alarm.Cancel();
  }
  EXPECT_EQ(engine->cancel_calls(), 0);

  {
    grpc_core::Notification done;
    Alarm callback_alarm;
    callback_alarm.Set(
        std::chrono::system_clock::now() + std::chrono::seconds(60),
        [&done](bool ok) {
          EXPECT_FALSE(ok);
          done.Notify();
        });
    callback_alarm.Cancel();
    callback_alarm.Cancel();
    done.WaitForNotification();
  }
  EXPECT_EQ(engine->cancel_calls(), 1);

  {
    // When EventEngine::Cancel() returns false (timer already in flight),
    // AlarmImpl still clears the stored handle so subsequent Cancel() calls do
    // not pass the stale handle (or kInvalid) again.
    grpc_core::Notification done;
    Alarm in_flight_alarm;
    in_flight_alarm.Set(
        std::chrono::system_clock::now() + std::chrono::seconds(60),
        [&done](bool ok) {
          EXPECT_TRUE(ok);
          done.Notify();
        });
    auto in_flight_closure = engine->TakePending(/*id=*/2);
    ASSERT_TRUE(in_flight_closure != nullptr);
    in_flight_alarm.Cancel();
    in_flight_alarm.Cancel();
    EXPECT_EQ(engine->cancel_calls(), 2);
    engine->Run(std::move(in_flight_closure));
    done.WaitForNotification();
  }
  EXPECT_EQ(engine->cancel_calls(), 2);

  {
    void* expected_tag = reinterpret_cast<void*>(0x5678);
    {
      Alarm cq_alarm;
      cq_alarm.Set(&cq, grpc_timeout_seconds_to_deadline(60), expected_tag);
      cq_alarm.Cancel();
      cq_alarm.Cancel();
    }
    void* output_tag = nullptr;
    bool ok = true;
    EXPECT_EQ(
        cq.AsyncNext(&output_tag, &ok, grpc_timeout_seconds_to_deadline(5)),
        CompletionQueue::GOT_EVENT);
    EXPECT_FALSE(ok);
    EXPECT_EQ(output_tag, expected_tag);
  }
  EXPECT_EQ(engine->cancel_calls(), 3);

  engine->JoinWorkers();
  engine.reset();
  ShutdownDefaultEventEngine();
}

}  // namespace
}  // namespace grpc

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

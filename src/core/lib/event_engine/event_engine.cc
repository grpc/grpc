// Copyright 2023 The gRPC Authors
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
#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/support/port_platform.h>

#include <memory>
#include <vector>

#include "src/core/lib/channel/channel_args.h"
#include "src/core/telemetry/context_list_entry.h"
#include "src/core/util/sync.h"
#include "absl/base/no_destructor.h"
#include "absl/strings/str_cat.h"

namespace grpc_event_engine::experimental {

namespace {

absl::NoDestructor<grpc_core::Mutex> g_fork_handlers_mu;
absl::NoDestructor<std::vector<detail::EventEngineForkHandlers>> g_fork_handlers
    ABSL_GUARDED_BY(g_fork_handlers_mu.get());

std::vector<detail::EventEngineForkHandlers> SnapshotForkHandlers() {
  grpc_core::MutexLock lock(g_fork_handlers_mu.get());
  return *g_fork_handlers;
}

}  // namespace

namespace detail {

void RegisterEventEngineForkHandlers(EventEngineForkHandlers handlers) {
  grpc_core::MutexLock lock(g_fork_handlers_mu.get());
  for (const auto& existing : *g_fork_handlers) {
    if (existing.prefork == handlers.prefork &&
        existing.postfork_parent == handlers.postfork_parent &&
        existing.postfork_child == handlers.postfork_child) {
      return;
    }
  }
  g_fork_handlers->push_back(handlers);
}

}  // namespace detail

void EventEngine::Prefork() {
  auto handlers = SnapshotForkHandlers();
  for (auto it = handlers.rbegin(); it != handlers.rend(); ++it) {
    if (it->prefork != nullptr) {
      it->prefork();
    }
  }
}

void EventEngine::PostforkParent() {
  for (const auto& handler : SnapshotForkHandlers()) {
    if (handler.postfork_parent != nullptr) {
      handler.postfork_parent();
    }
  }
}

void EventEngine::PostforkChild() {
  for (const auto& handler : SnapshotForkHandlers()) {
    if (handler.postfork_child != nullptr) {
      handler.postfork_child();
    }
  }
}

EventEngine::Endpoint::WriteArgs::~WriteArgs() {
  if (google_specific_ != nullptr) {
    delete reinterpret_cast<grpc_core::ContextList*>(google_specific_);
  }
}

const EventEngine::TaskHandle EventEngine::TaskHandle::kInvalid = {-1, -1};
const EventEngine::ConnectionHandle EventEngine::ConnectionHandle::kInvalid = {
    -1, -1};

namespace detail {
std::string FormatHandleString(uint64_t key1, uint64_t key2) {
  return absl::StrCat("{", absl::Hex(key1, absl::kZeroPad16), ",",
                      absl::Hex(key2, absl::kZeroPad16), "}");
}
}  // namespace detail

namespace {
template <typename T>
bool eq(const T& lhs, const T& rhs) {
  return lhs.keys[0] == rhs.keys[0] && lhs.keys[1] == rhs.keys[1];
}
template <typename T>
std::ostream& printout(std::ostream& out, const T& handle) {
  out << detail::FormatHandleString(handle.keys[0], handle.keys[1]);
  return out;
}
}  // namespace

bool operator==(const EventEngine::TaskHandle& lhs,
                const EventEngine::TaskHandle& rhs) {
  return eq(lhs, rhs);
}

bool operator!=(const EventEngine::TaskHandle& lhs,
                const EventEngine::TaskHandle& rhs) {
  return !eq(lhs, rhs);
}

std::ostream& operator<<(std::ostream& out,
                         const EventEngine::TaskHandle& handle) {
  return printout(out, handle);
}

bool operator==(const EventEngine::ConnectionHandle& lhs,
                const EventEngine::ConnectionHandle& rhs) {
  return eq(lhs, rhs);
}

bool operator!=(const EventEngine::ConnectionHandle& lhs,
                const EventEngine::ConnectionHandle& rhs) {
  return !eq(lhs, rhs);
}

std::ostream& operator<<(std::ostream& out,
                         const EventEngine::ConnectionHandle& handle) {
  return printout(out, handle);
}

const grpc_arg_pointer_vtable* grpc_event_engine_arg_vtable() {
  return grpc_core::ChannelArgTypeTraits<
      std::shared_ptr<grpc_event_engine::experimental::EventEngine>>::VTable();
}

}  // namespace grpc_event_engine::experimental

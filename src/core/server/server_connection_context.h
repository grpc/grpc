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

#ifndef GRPC_SRC_CORE_SERVER_SERVER_CONNECTION_CONTEXT_H
#define GRPC_SRC_CORE_SERVER_SERVER_CONNECTION_CONTEXT_H

#include <grpc/server_connection.h>
#include <grpc/support/port_platform.h>

#include <memory>
#include <utility>

#include "src/core/lib/resource_quota/arena.h"

namespace grpc_core {

struct ServerConnectionContext {
  explicit ServerConnectionContext(
      std::shared_ptr<experimental::ServerConnection> conn)
      : connection(std::move(conn)) {}

  std::shared_ptr<experimental::ServerConnection> connection;
};

template <>
struct ArenaContextType<ServerConnectionContext> {
  static void Destroy(ServerConnectionContext* p) {
    p->~ServerConnectionContext();
  }
};

inline void MaybeSetServerConnectionContext(
    Arena* arena,
    const std::shared_ptr<experimental::ServerConnection>& connection) {
  if (connection != nullptr) {
    arena->SetContext(arena->New<ServerConnectionContext>(connection));
  }
}

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_SERVER_SERVER_CONNECTION_CONTEXT_H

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

#include <grpcpp/server_connection.h>
#include <grpcpp/server_context.h>

#include <memory>

#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/surface/call.h"
#include "src/core/server/server_connection_context.h"

namespace grpc {
namespace experimental {

std::shared_ptr<ServerConnection> GetConnection(
    const ServerContextBase& context) {
  grpc_call* call = context.c_call();
  if (call == nullptr) return nullptr;
  auto* ctx = grpc_call_get_arena(call)
                  ->GetContext<grpc_core::ServerConnectionContext>();
  return ctx != nullptr ? ctx->connection : nullptr;
}

}  // namespace experimental
}  // namespace grpc

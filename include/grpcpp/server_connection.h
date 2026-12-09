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

#ifndef GRPCPP_SERVER_CONNECTION_H
#define GRPCPP_SERVER_CONNECTION_H

#include <grpc/server_connection.h>
#include <grpcpp/server_context.h>

#include <memory>

namespace grpc {
namespace experimental {

using grpc_core::experimental::ServerConnection;

/// -- EXPERIMENTAL API --
/// Returns the ServerConnection on which this RPC was received, or nullptr if
/// no call is bound or the server_connection_management experiment is disabled.
///
/// For Virtual RPCs, returns the connection representing the outer stream
/// rather than the underlying TCP connection.
std::shared_ptr<ServerConnection> GetConnection(
    const ServerContextBase& context);

}  // namespace experimental
}  // namespace grpc

#endif  // GRPCPP_SERVER_CONNECTION_H

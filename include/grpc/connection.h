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

#ifndef GRPC_CONNECTION_H
#define GRPC_CONNECTION_H

#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace experimental {

/// -- EXPERIMENTAL API --
/// Base class representing an established client or server connection.
/// Holding a std::shared_ptr<Connection> does NOT keep the underlying
/// network connection, transport, channel, listener, or server alive.
/// All methods are thread-safe.
class Connection {
 public:
  virtual ~Connection() = default;

  /// Returns the peer address as a URI string (or empty string if unavailable,
  /// e.g., for non-endpoint transports such as inproc).
  /// The returned string_view remains valid for the lifetime of this
  /// Connection object (even after the connection has closed).
  virtual absl::string_view peer_address() const = 0;
};

/// -- EXPERIMENTAL API --
/// Represents an established incoming connection on a gRPC server.
/// Holding a std::shared_ptr<ServerConnection> does NOT keep the underlying
/// network connection, transport, listener, or server alive.
/// All methods are thread-safe.
class ServerConnection : public Connection {
 public:
  /// Initiates graceful shutdown of the connection.
  ///
  /// The server immediately sends GOAWAYs (with `reason` as debug data) to
  /// signal that no new RPCs may be started, then waits up to `grace_period`
  /// for in-flight RPCs to complete before forcefully terminating the
  /// connection. Negative durations are clamped to zero;
  /// `absl::InfiniteDuration()` disables the forced-disconnect timer (global
  /// server shutdown still takes precedence).
  ///
  /// Idempotent: calling Shutdown() on a connection that is already draining
  /// or closed is a no-op.
  virtual void Shutdown(absl::string_view reason,
                        absl::Duration grace_period) = 0;
};

}  // namespace experimental
}  // namespace grpc_core

#endif /* GRPC_CONNECTION_H */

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

#ifndef GRPCPP_GOOGLE_C2P_H
#define GRPCPP_GOOGLE_C2P_H

#include <string>

#include "absl/status/status.h"

namespace grpc {

/// Inform the gRPC library of the universe domain in which the process is
/// running (it is the caller's responsibility to ensure that this is correct).
/// This setting is used by the "google-c2p" resolver (the resolver used for
/// URIs with "google-c2p" schemes) to configure its dependencies. If a gRPC
/// channel is created with the "google-c2p" URI scheme and this API has not
/// yet been invoked, then gRPC configures the universe domain as
/// "googleapis.com".
///
/// \param universe_domain DNS domain for Google APIs in the current universe
/// (for example, "googleapis.com").
/// \return absl::OkStatus() if the universe domain has not yet been configured
/// or was already configured to the same value; otherwise returns a non-OK
/// status.
absl::Status GoogleC2PSetUniverseDomain(std::string universe_domain);

}  // namespace grpc

#endif  // GRPCPP_GOOGLE_C2P_H

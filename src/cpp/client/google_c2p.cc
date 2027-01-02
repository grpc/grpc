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

#include <grpc/grpc.h>
#include <grpc/status.h>
#include <grpc/support/alloc.h>
#include <grpcpp/google_c2p.h>

#include <string>

#include "absl/status/status.h"

namespace grpc {

absl::Status GoogleC2PSetUniverseDomain(std::string universe_domain) {
  char* message = nullptr;
  grpc_status_code code =
      grpc_google_c2p_set_universe_domain(universe_domain.c_str(), &message);
  absl::Status status;
  if (code != GRPC_STATUS_OK) {
    status = absl::Status(static_cast<absl::StatusCode>(code), message);
  }
  gpr_free(message);
  return status;
}

}  // namespace grpc

//
//
// Copyright 2017 gRPC authors.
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

#include <grpc/support/port_platform.h>

#include "src/core/lib/iomgr/port.h"
#include "src/core/util/gethostname.h"

#ifdef GRPC_POSIX_HOST_NAME_MAX

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace grpc_core {

std::optional<std::string> GetHostname() {
  static_assert(HOST_NAME_MAX > 0, "HOST_NAME_MAX must be positive");
  static_assert(
      static_cast<uint64_t>(HOST_NAME_MAX) < std::numeric_limits<size_t>::max(),
      "HOST_NAME_MAX + 1 must fit in size_t");
  std::string hostname(static_cast<size_t>(HOST_NAME_MAX) + 1, '\0');
  if (gethostname(hostname.data(), hostname.size()) != 0) {
    return std::nullopt;
  }
  hostname.resize(strlen(hostname.c_str()));
  return std::move(hostname);
}

}  // namespace grpc_core

#endif  // GRPC_POSIX_HOST_NAME_MAX

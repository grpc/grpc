//
//
// Copyright 2018 gRPC authors.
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

#ifndef GRPC_SRC_CORE_UTIL_ALLOC_H
#define GRPC_SRC_CORE_UTIL_ALLOC_H

#include <grpc/support/port_platform.h>
#include <stddef.h>

// Checked array allocation helpers (internal; not public API).
// Like gpr_malloc/gpr_zalloc/gpr_realloc, these never return NULL for a
// non-zero request: on size overflow (num * size wrapping size_t) they
// abort, consistent with the existing out-of-memory behavior, instead of
// returning an undersized buffer. Use these where the element count is
// influenced by remote input or configuration rather than a compile-time
// constant (see doc/security_audit.md GRP-01-003).
void* gpr_malloc_array(size_t num, size_t size);
void* gpr_zalloc_array(size_t num, size_t size);
void* gpr_realloc_array(void* p, size_t num, size_t size);

/// Given a size, round up to the next multiple of sizeof(void*).
#define GPR_ROUND_UP_TO_ALIGNMENT_SIZE(x) \
  (((x) + GPR_MAX_ALIGNMENT - 1u) & ~(GPR_MAX_ALIGNMENT - 1u))

#endif  // GRPC_SRC_CORE_UTIL_ALLOC_H

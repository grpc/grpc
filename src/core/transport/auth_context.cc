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

#include "src/core/transport/auth_context.h"

#include <grpc/credentials.h>
#include <grpc/grpc_security.h>
#include <grpc/grpc_security_constants.h>
#include <grpc/support/alloc.h>
#include <grpc/support/port_platform.h>
#include <grpc/support/string_util.h>
#include <string.h>

#include "src/core/config/core_configuration.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/debug/trace.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/ref_counted_ptr.h"
#include "absl/log/log.h"

constexpr size_t kInitialChunkCapacity = 8;

void grpc_auth_context_release(grpc_auth_context* context) {
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_context_release(context=" << context << ")";
  if (context == nullptr) return;
  context->Unref(DEBUG_LOCATION, "grpc_auth_context_unref");
}

static grpc_auth_property_iterator empty_iterator = {nullptr, 0, nullptr};

const char* grpc_auth_context_peer_identity_property_name(
    const grpc_auth_context* ctx) {
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_context_peer_identity_property_name(ctx=" << ctx << ")";
  return ctx->peer_identity_property_name();
}

int grpc_auth_context_set_peer_identity_property_name(grpc_auth_context* ctx,
                                                      const char* name) {
  grpc_auth_property_iterator it =
      grpc_auth_context_find_properties_by_name(ctx, name);
  const grpc_auth_property* prop = grpc_auth_property_iterator_next(&it);
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_context_set_peer_identity_property_name(ctx=" << ctx
      << ", name=" << name << ")";
  if (prop == nullptr) {
    LOG(ERROR) << "Property name " << (name != nullptr ? name : "NULL")
               << " not found in auth context.";
    return 0;
  }
  ctx->set_peer_identity_property_name(prop->name);
  return 1;
}

int grpc_auth_context_peer_is_authenticated(const grpc_auth_context* ctx) {
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_context_peer_is_authenticated(ctx=" << ctx << ")";
  return ctx->is_authenticated();
}

grpc_auth_property_iterator grpc_auth_context_property_iterator(
    const grpc_auth_context* ctx) {
  grpc_auth_property_iterator it = empty_iterator;
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_context_property_iterator(ctx=" << ctx << ")";
  if (ctx == nullptr) return it;
  it.ctx = ctx;
  return it;
}

const grpc_auth_property* grpc_auth_property_iterator_next(
    grpc_auth_property_iterator* it) {
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_property_iterator_next(it=" << it << ")";
  if (it == nullptr || it->ctx == nullptr) return nullptr;
  while (it->ctx != nullptr) {
    const grpc_auth_property* prop =
        it->ctx->next_property(&it->index, it->name);
    if (prop != nullptr) return prop;
    it->ctx = it->ctx->chained();
    it->index = 0;
  }
  return nullptr;
}

grpc_auth_property_iterator grpc_auth_context_find_properties_by_name(
    const grpc_auth_context* ctx, const char* name) {
  grpc_auth_property_iterator it = empty_iterator;
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_context_find_properties_by_name(ctx=" << ctx
      << ", name=" << name << ")";
  if (ctx == nullptr || name == nullptr) return empty_iterator;
  it.ctx = ctx;
  it.name = name;
  return it;
}

grpc_auth_property_iterator grpc_auth_context_peer_identity(
    const grpc_auth_context* ctx) {
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_context_peer_identity(ctx=" << ctx << ")";
  if (ctx == nullptr) return empty_iterator;
  return grpc_auth_context_find_properties_by_name(
      ctx, ctx->peer_identity_property_name());
}

// Properties are stored in an append-only list of chunks with doubling
// capacities. Chunks never move or shrink, so property pointers remain valid
// for the lifetime of the context. Writers (under mu_) fill a slot before the
// release store of `count`, and fill a new chunk's first slot and `count`
// before the release store of `head_` or `next`. A chunk only gets a successor
// once it is full, so a property's position across chunks never changes;
// next_property() uses that position as the iterator index.
struct grpc_auth_context::PropertyChunk {
  explicit PropertyChunk(size_t cap)
      : capacity(cap),
        properties(std::make_unique<grpc_auth_property[]>(cap)) {}
  ~PropertyChunk() {
    const size_t n = count.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; ++i) {
      grpc_auth_property_reset(&properties[i]);
    }
  }

  const size_t capacity;
  std::unique_ptr<grpc_auth_property[]> properties;
  std::atomic<size_t> count{0};
  std::atomic<PropertyChunk*> next{nullptr};
};

grpc_auth_context::~grpc_auth_context() {
  chained_.reset(DEBUG_LOCATION, "chained");
  PropertyChunk* chunk = head_.load(std::memory_order_relaxed);
  while (chunk != nullptr) {
    PropertyChunk* next = chunk->next.load(std::memory_order_relaxed);
    delete chunk;
    chunk = next;
  }
}

const grpc_auth_property* grpc_auth_context::next_property(
    size_t* index, const char* name) const {
  size_t offset = *index;
  PropertyChunk* chunk = head_.load(std::memory_order_acquire);
  while (chunk != nullptr) {
    if (offset >= chunk->capacity) {
      offset -= chunk->capacity;
      chunk = chunk->next.load(std::memory_order_acquire);
      continue;
    }
    const size_t count = chunk->count.load(std::memory_order_acquire);
    while (offset < count) {
      const grpc_auth_property* prop = &chunk->properties[offset++];
      (*index)++;
      GRPC_CHECK_NE(prop->name, nullptr);
      if (name == nullptr || strcmp(name, prop->name) == 0) {
        return prop;
      }
    }
    if (count < chunk->capacity) {
      return nullptr;
    }
    offset -= chunk->capacity;
    chunk = chunk->next.load(std::memory_order_acquire);
  }
  return nullptr;
}

void grpc_auth_context::add_property(const char* name, const char* value,
                                     size_t value_length) {
  GRPC_CHECK_NE(name, nullptr);
  grpc_auth_property property;
  property.name = gpr_strdup(name);
  property.value = static_cast<char*>(gpr_malloc(value_length + 1));
  if (value != nullptr) {
    memcpy(property.value, value, value_length);
  }
  property.value[value_length] = '\0';
  property.value_length = value_length;
  grpc_core::MutexLock lock(mu_);
  if (tail_ == nullptr) {
    auto* chunk = new PropertyChunk(kInitialChunkCapacity);
    chunk->properties[0] = property;
    chunk->count.store(1, std::memory_order_relaxed);
    tail_ = chunk;
    head_.store(chunk, std::memory_order_release);
    return;
  }
  const size_t count = tail_->count.load(std::memory_order_relaxed);
  if (count == tail_->capacity) {
    auto* chunk = new PropertyChunk(tail_->capacity * 2);
    chunk->properties[0] = property;
    chunk->count.store(1, std::memory_order_relaxed);
    tail_->next.store(chunk, std::memory_order_release);
    tail_ = chunk;
    return;
  }
  tail_->properties[count] = property;
  tail_->count.store(count + 1, std::memory_order_release);
}

void grpc_auth_context::set_protocol(absl::string_view protocol) {
  protocol_ = protocol;
}

void grpc_auth_context_add_property(grpc_auth_context* ctx, const char* name,
                                    const char* value, size_t value_length) {
  // Exported keying material is a secret, so don't log its value.
  if (name != nullptr &&
      strcmp(name, GRPC_SSL_EXPORTED_KEYING_MATERIAL_PROPERTY_NAME) == 0) {
    GRPC_TRACE_LOG(api, INFO) << absl::StrFormat(
        "grpc_auth_context_add_property(ctx=%p, name=%s, value=<redacted>, "
        "value_length=%lu)",
        ctx, name, (unsigned long)value_length);
  } else {
    GRPC_TRACE_LOG(api, INFO) << absl::StrFormat(
        "grpc_auth_context_add_property(ctx=%p, name=%s, value=%*.*s, "
        "value_length=%lu)",
        ctx, name, (int)value_length, (int)value_length, value,
        (unsigned long)value_length);
  }
  ctx->add_property(name, value, value_length);
}

void grpc_auth_context::add_cstring_property(const char* name,
                                             const char* value) {
  add_property(name, value, strlen(value));
}

void grpc_auth_context_add_cstring_property(grpc_auth_context* ctx,
                                            const char* name,
                                            const char* value) {
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_auth_context_add_cstring_property(ctx=" << ctx
      << ", name=" << name << ", value=" << value << ")";
  ctx->add_cstring_property(name, value);
}

void grpc_auth_property_reset(grpc_auth_property* property) {
  gpr_free(property->name);
  gpr_free(property->value);
  memset(property, 0, sizeof(grpc_auth_property));
}

static void auth_context_pointer_arg_destroy(void* p) {
  if (p != nullptr) {
    static_cast<grpc_auth_context*>(p)->Unref(DEBUG_LOCATION,
                                              "auth_context_pointer_arg");
  }
}

static void* auth_context_pointer_arg_copy(void* p) {
  auto* ctx = static_cast<grpc_auth_context*>(p);
  return ctx == nullptr
             ? nullptr
             : ctx->Ref(DEBUG_LOCATION, "auth_context_pointer_arg").release();
}

static int auth_context_pointer_cmp(void* a, void* b) {
  return grpc_core::QsortCompare(a, b);
}

static const grpc_arg_pointer_vtable auth_context_pointer_vtable = {
    auth_context_pointer_arg_copy, auth_context_pointer_arg_destroy,
    auth_context_pointer_cmp};

grpc_arg grpc_auth_context_to_arg(grpc_auth_context* c) {
  return grpc_channel_arg_pointer_create(
      const_cast<char*>(GRPC_AUTH_CONTEXT_ARG), c,
      &auth_context_pointer_vtable);
}

grpc_auth_context* grpc_auth_context_from_arg(const grpc_arg* arg) {
  if (strcmp(arg->key, GRPC_AUTH_CONTEXT_ARG) != 0) return nullptr;
  if (arg->type != GRPC_ARG_POINTER) {
    LOG(ERROR) << "Invalid type " << arg->type << " for arg "
               << GRPC_AUTH_CONTEXT_ARG;
    return nullptr;
  }
  return static_cast<grpc_auth_context*>(arg->value.pointer.p);
}

grpc_auth_context* grpc_find_auth_context_in_args(
    const grpc_channel_args* args) {
  size_t i;
  if (args == nullptr) return nullptr;
  for (i = 0; i < args->num_args; i++) {
    grpc_auth_context* p = grpc_auth_context_from_arg(&args->args[i]);
    if (p != nullptr) return p;
  }
  return nullptr;
}

std::optional<bool> grpc_auth_context::CompareAuthContext(
    const grpc_auth_context* other) {
  if (protocol_.empty() || other->protocol_.empty() ||
      protocol_ != other->protocol_) {
    return std::nullopt;
  }
  auto* comparator = grpc_core::CoreConfiguration::Get()
                         .auth_context_comparator_registry()
                         .GetComparator(protocol_);
  if (comparator == nullptr) {
    return std::nullopt;
  }
  return (*comparator)(this, other);
}

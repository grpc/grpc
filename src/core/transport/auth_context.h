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

#ifndef GRPC_SRC_CORE_TRANSPORT_AUTH_CONTEXT_H
#define GRPC_SRC_CORE_TRANSPORT_AUTH_CONTEXT_H

#include <grpc/credentials.h>
#include <grpc/grpc.h>
#include <grpc/grpc_security.h>
#include <grpc/support/port_platform.h>
#include <stddef.h>

#include <atomic>
#include <memory>
#include <utility>

#include "src/core/lib/debug/trace.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/surface/connection_context.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/sync.h"
#include "src/core/util/useful.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"

// --- grpc_auth_context ---

// High level authentication context object. Can optionally be chained.

// Property names are always NULL terminated.

void grpc_auth_property_reset(grpc_auth_property* property);

#define GRPC_AUTH_CONTEXT_ARG "grpc.auth_context"

// Principal of the certificate that the local (server) endpoint presented on a
// TLS connection: its first URI SAN, else its first DNS SAN, else its subject.
// Set on the server side only.  Internal; not part of the public API.
#define GRPC_X509_LOCAL_PRINCIPAL_PROPERTY_NAME "x509_local_principal"

// This type is forward declared as a C struct and we cannot define it as a
// class. Otherwise, compiler will complain about type mismatch due to
// -Wmismatched-tags.
// TODO(roth): Consider renaming to something like ConnectionSecurityContext
// to reflect the fact that it stores connection-level security properties.
struct grpc_auth_context
    : public grpc_core::RefCounted<grpc_auth_context,
                                   grpc_core::NonPolymorphicRefCount> {
 public:
  // Base class for all extensions to inherit from.
  class Extension {
   public:
    virtual ~Extension() = default;
  };
  explicit grpc_auth_context(
      grpc_core::RefCountedPtr<grpc_auth_context> chained)
      : grpc_core::RefCounted<grpc_auth_context,
                              grpc_core::NonPolymorphicRefCount>(
            GRPC_TRACE_FLAG_ENABLED(auth_context_refcount)
                ? "auth_context_refcount"
                : nullptr),
        chained_(std::move(chained)) {
    if (chained_ != nullptr) {
      peer_identity_property_name_.store(
          chained_->peer_identity_property_name(), std::memory_order_relaxed);
    }
    connection_context_ = grpc_core::ConnectionContext::Create();
  }

  ~grpc_auth_context();

  static absl::string_view ChannelArgName() { return GRPC_AUTH_CONTEXT_ARG; }
  static int ChannelArgsCompare(const grpc_auth_context* a,
                                const grpc_auth_context* b) {
    return QsortCompare(a, b);
  }

  const grpc_auth_context* chained() const { return chained_.get(); }

  grpc_core::ConnectionContext* connection_context() const {
    return connection_context_.get();
  }

  bool is_authenticated() const {
    return peer_identity_property_name() != nullptr;
  }
  const char* peer_identity_property_name() const {
    return peer_identity_property_name_.load(std::memory_order_acquire);
  }
  void set_peer_identity_property_name(const char* name) {
    peer_identity_property_name_.store(name, std::memory_order_release);
  }
  void set_extension(std::unique_ptr<Extension> extension) {
    extension_ = std::move(extension);
  }

  // Returns the next property at or after global position `*index` (filtering
  // by `name` if non-null), advancing `*index` past every examined property
  // whether or not it matches.
  const grpc_auth_property* next_property(size_t* index,
                                          const char* name) const;
  void add_property(const char* name, const char* value, size_t value_length);
  void add_cstring_property(const char* name, const char* value);
  absl::string_view protocol() const { return protocol_; }
  void set_protocol(absl::string_view protocol);
  // Returns std::nullopt if auth context comparison is not supported.
  std::optional<bool> CompareAuthContext(const grpc_auth_context* other);

 private:
  struct PropertyChunk;

  grpc_core::RefCountedPtr<grpc_auth_context> chained_;
  // Serializes add_property() writers; readers traverse head_ lock-free.
  grpc_core::Mutex mu_;
  std::atomic<PropertyChunk*> head_{nullptr};
  PropertyChunk* tail_ ABSL_GUARDED_BY(mu_) = nullptr;
  std::atomic<const char*> peer_identity_property_name_{nullptr};
  std::unique_ptr<Extension> extension_;
  grpc_core::OrphanablePtr<grpc_core::ConnectionContext> connection_context_;
  std::string protocol_;
};

// --- Channel args for auth context ---

grpc_arg grpc_auth_context_to_arg(grpc_auth_context* c);
grpc_auth_context* grpc_auth_context_from_arg(const grpc_arg* arg);
grpc_auth_context* grpc_find_auth_context_in_args(
    const grpc_channel_args* args);

#endif  // GRPC_SRC_CORE_TRANSPORT_AUTH_CONTEXT_H

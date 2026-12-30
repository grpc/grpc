//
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
//

#ifndef GRPC_SRC_CORE_CREDENTIALS_TRANSPORT_TLS_TLS_HANDSHAKER_FACTORY_MANAGER_H
#define GRPC_SRC_CORE_CREDENTIALS_TRANSPORT_TLS_TLS_HANDSHAKER_FACTORY_MANAGER_H

#include <grpc/grpc_security_constants.h>

#include <memory>
#include <optional>
#include <string>

#include "src/core/credentials/transport/tls/grpc_tls_certificate_distributor.h"
#include "src/core/credentials/transport/tls/grpc_tls_credentials_options.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/tsi/ssl/key_logging/ssl_key_logging.h"
#include "src/core/tsi/ssl/session_cache/ssl_session_cache.h"
#include "src/core/tsi/ssl_transport_security.h"
#include "src/core/tsi/transport_security_interface.h"
#include "src/core/util/dual_ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/sync.h"
#include "absl/base/thread_annotations.h"

class TlsCredentials;
class TlsServerCredentials;

namespace grpc_core {

// Manages certificate watching and TSI SSL client handshaker factory rotation
// for a TlsCredentials instance (or for a single security connector when using
// the temporary GRPC_SSL_SESSION_CACHE_ARG fallback).
class TlsClientHandshakerFactoryManager final
    : public DualRefCounted<TlsClientHandshakerFactoryManager> {
 public:
  // |creds| is non-null for the shared manager registered on TlsCredentials and
  // null for per-connector fallback managers.
  TlsClientHandshakerFactoryManager(
      RefCountedPtr<TlsCredentials> creds,
      RefCountedPtr<grpc_tls_credentials_options> options,
      RefCountedPtr<tsi::SslSessionLRUCache> ssl_session_cache);
  ~TlsClientHandshakerFactoryManager() override;

  void Orphaned() override;

  tsi_handshaker* CreateHandshaker(
      const char* server_name_indication,
      std::optional<std::string> alpn_preferred_protocol_list,
      RefCountedPtr<CollectionScope> collection_scope, std::string target,
      std::string locality, std::string backend_service);

  tsi_ssl_client_handshaker_factory* ClientHandshakerFactoryForTesting();
  std::optional<PemKeyCertPairList> KeyCertPairListForTesting();
  std::shared_ptr<tsi::RootCertInfo> RootCertInfoForTesting();

 private:
  class CertificateWatcher;

  grpc_security_status UpdateHandshakerFactoryLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  RefCountedPtr<TlsCredentials> creds_;
  RefCountedPtr<grpc_tls_credentials_options> options_;
  RefCountedPtr<tsi::SslSessionLRUCache> ssl_session_cache_;
  RefCountedPtr<tsi::TlsSessionKeyLoggerCache::TlsSessionKeyLogger>
      tls_session_key_logger_;
  grpc_tls_certificate_distributor::TlsCertificatesWatcherInterface*
      root_certificate_watcher_ = nullptr;
  grpc_tls_certificate_distributor::TlsCertificatesWatcherInterface*
      identity_certificate_watcher_ = nullptr;
  Mutex mu_;
  bool orphaned_ ABSL_GUARDED_BY(mu_) = false;
  tsi_ssl_client_handshaker_factory* client_handshaker_factory_
      ABSL_GUARDED_BY(mu_) = nullptr;
  std::optional<KeyCertPairsOrSelector> key_cert_pairs_or_selector_
      ABSL_GUARDED_BY(mu_);
  std::shared_ptr<tsi::RootCertInfo> root_cert_info_ ABSL_GUARDED_BY(mu_);
};

// Manages certificate watching and TSI SSL server handshaker factory rotation
// for a TlsServerCredentials instance.
class TlsServerHandshakerFactoryManager final
    : public DualRefCounted<TlsServerHandshakerFactoryManager> {
 public:
  TlsServerHandshakerFactoryManager(
      RefCountedPtr<TlsServerCredentials> creds,
      RefCountedPtr<grpc_tls_credentials_options> options);
  ~TlsServerHandshakerFactoryManager() override;

  void Orphaned() override;

  tsi_handshaker* CreateHandshaker(
      RefCountedPtr<CollectionScope> collection_scope);

  tsi_ssl_server_handshaker_factory* ServerHandshakerFactoryForTesting();
  std::optional<PemKeyCertPairList> KeyCertPairListForTesting();
  std::shared_ptr<tsi::RootCertInfo> RootCertInfoForTesting();

 private:
  class CertificateWatcher;

  grpc_security_status UpdateHandshakerFactoryLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  RefCountedPtr<TlsServerCredentials> creds_;
  RefCountedPtr<grpc_tls_credentials_options> options_;
  RefCountedPtr<tsi::TlsSessionKeyLoggerCache::TlsSessionKeyLogger>
      tls_session_key_logger_;
  grpc_tls_certificate_distributor::TlsCertificatesWatcherInterface*
      root_certificate_watcher_ = nullptr;
  grpc_tls_certificate_distributor::TlsCertificatesWatcherInterface*
      identity_certificate_watcher_ = nullptr;
  Mutex mu_;
  bool orphaned_ ABSL_GUARDED_BY(mu_) = false;
  tsi_ssl_server_handshaker_factory* server_handshaker_factory_
      ABSL_GUARDED_BY(mu_) = nullptr;
  std::optional<KeyCertPairsOrSelector> key_cert_pairs_or_selector_
      ABSL_GUARDED_BY(mu_);
  std::shared_ptr<tsi::RootCertInfo> root_cert_info_ ABSL_GUARDED_BY(mu_);
};

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_CREDENTIALS_TRANSPORT_TLS_TLS_HANDSHAKER_FACTORY_MANAGER_H

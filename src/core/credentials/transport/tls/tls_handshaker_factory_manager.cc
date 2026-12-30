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

#include "src/core/credentials/transport/tls/tls_handshaker_factory_manager.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "src/core/credentials/transport/tls/grpc_tls_certificate_selector.h"
#include "src/core/credentials/transport/tls/ssl_utils.h"
#include "src/core/credentials/transport/tls/tls_credentials.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/match.h"
#include "src/core/util/status_helper.h"
#include "absl/log/log.h"

namespace grpc_core {

// -------------------TlsClientHandshakerFactoryManager-------------------

class TlsClientHandshakerFactoryManager::CertificateWatcher final
    : public grpc_tls_certificate_distributor::TlsCertificatesWatcherInterface {
 public:
  explicit CertificateWatcher(
      WeakRefCountedPtr<TlsClientHandshakerFactoryManager> manager)
      : manager_(std::move(manager)) {}

  void OnCertificatesChanged(std::shared_ptr<tsi::RootCertInfo> root_certs,
                             std::optional<KeyCertPairsOrSelector>
                                 key_cert_pairs_or_selector) override {
    MutexLock lock(manager_->mu_);
    if (manager_->orphaned_) return;
    if (root_certs != nullptr) {
      manager_->root_cert_info_ = std::move(root_certs);
    }
    if (key_cert_pairs_or_selector.has_value()) {
      manager_->key_cert_pairs_or_selector_ =
          std::move(key_cert_pairs_or_selector);
    }
    const bool root_ready =
        manager_->options_->root_certificate_distributor() == nullptr ||
        manager_->root_cert_info_ != nullptr;
    const bool identity_ready =
        manager_->options_->identity_certificate_distributor() == nullptr ||
        manager_->key_cert_pairs_or_selector_.has_value();
    if (root_ready && identity_ready) {
      if (manager_->UpdateHandshakerFactoryLocked() != GRPC_SECURITY_OK) {
        LOG(ERROR) << "Update handshaker factory failed.";
      }
    }
  }

  void OnError(grpc_error_handle root_cert_error,
               grpc_error_handle identity_cert_error) override {
    if (!root_cert_error.ok()) {
      LOG(ERROR) << "TlsClientHandshakerFactoryManager getting "
                    "root_cert_error: "
                 << StatusToString(root_cert_error);
    }
    if (!identity_cert_error.ok()) {
      LOG(ERROR) << "TlsClientHandshakerFactoryManager getting "
                    "identity_cert_error: "
                 << StatusToString(identity_cert_error);
    }
  }

 private:
  WeakRefCountedPtr<TlsClientHandshakerFactoryManager> manager_;
};

TlsClientHandshakerFactoryManager::TlsClientHandshakerFactoryManager(
    RefCountedPtr<TlsCredentials> creds,
    RefCountedPtr<grpc_tls_credentials_options> options,
    RefCountedPtr<tsi::SslSessionLRUCache> ssl_session_cache)
    : creds_(std::move(creds)),
      options_(std::move(options)),
      ssl_session_cache_(std::move(ssl_session_cache)) {
  const std::string& tls_session_key_log_file_path =
      options_->tls_session_key_log_file_path();
  if (!tls_session_key_log_file_path.empty()) {
    tls_session_key_logger_ =
        tsi::TlsSessionKeyLoggerCache::Get(tls_session_key_log_file_path);
  }
  grpc_tls_certificate_distributor* root_distributor =
      options_->root_certificate_distributor();
  grpc_tls_certificate_distributor* identity_distributor =
      options_->identity_certificate_distributor();
  if (root_distributor == nullptr && identity_distributor == nullptr) {
    // Use the root certs stored in system default locations without watching
    // any certificate distributor.
    MutexLock lock(mu_);
    if (UpdateHandshakerFactoryLocked() != GRPC_SECURITY_OK) {
      LOG(ERROR) << "Update handshaker factory failed.";
    }
  } else if (root_distributor == identity_distributor) {
    auto watcher = std::make_unique<CertificateWatcher>(WeakRef());
    root_certificate_watcher_ = watcher.get();
    root_distributor->WatchTlsCertificates(std::move(watcher),
                                           options_->root_cert_name(),
                                           options_->identity_cert_name());
  } else {
    if (root_distributor != nullptr) {
      auto watcher = std::make_unique<CertificateWatcher>(WeakRef());
      root_certificate_watcher_ = watcher.get();
      root_distributor->WatchTlsCertificates(
          std::move(watcher), options_->root_cert_name(), std::nullopt);
    }
    if (identity_distributor != nullptr) {
      auto watcher = std::make_unique<CertificateWatcher>(WeakRef());
      identity_certificate_watcher_ = watcher.get();
      identity_distributor->WatchTlsCertificates(
          std::move(watcher), std::nullopt, options_->identity_cert_name());
    }
  }
}

TlsClientHandshakerFactoryManager::~TlsClientHandshakerFactoryManager() {
  GRPC_DCHECK(client_handshaker_factory_ == nullptr);
}

void TlsClientHandshakerFactoryManager::Orphaned() {
  if (creds_ != nullptr) {
    creds_->UnregisterHandshakerFactoryManager(this);
  }
  tsi_ssl_client_handshaker_factory* factory = nullptr;
  {
    MutexLock lock(mu_);
    orphaned_ = true;
    factory = std::exchange(client_handshaker_factory_, nullptr);
  }
  if (factory != nullptr) {
    tsi_ssl_client_handshaker_factory_unref(factory);
  }
  if (root_certificate_watcher_ != nullptr) {
    options_->root_certificate_distributor()->CancelTlsCertificatesWatch(
        root_certificate_watcher_);
    root_certificate_watcher_ = nullptr;
  }
  if (identity_certificate_watcher_ != nullptr) {
    options_->identity_certificate_distributor()->CancelTlsCertificatesWatch(
        identity_certificate_watcher_);
    identity_certificate_watcher_ = nullptr;
  }
  creds_.reset();
}

tsi_handshaker* TlsClientHandshakerFactoryManager::CreateHandshaker(
    const char* server_name_indication,
    std::optional<std::string> alpn_preferred_protocol_list,
    RefCountedPtr<CollectionScope> collection_scope, std::string target,
    std::string locality, std::string backend_service) {
  tsi_ssl_client_handshaker_factory* factory = nullptr;
  {
    MutexLock lock(mu_);
    factory = tsi_ssl_client_handshaker_factory_ref(client_handshaker_factory_);
  }
  if (factory == nullptr) return nullptr;
  tsi_handshaker* tsi_hs = nullptr;
  tsi_result result = tsi_ssl_client_handshaker_factory_create_handshaker(
      factory, server_name_indication, /*network_bio_buf_size=*/0,
      /*ssl_bio_buf_size=*/0, std::move(alpn_preferred_protocol_list),
      std::move(collection_scope), std::move(target), std::move(locality),
      std::move(backend_service), &tsi_hs);
  tsi_ssl_client_handshaker_factory_unref(factory);
  if (result != TSI_OK) {
    LOG(ERROR) << "Handshaker creation failed with error "
               << tsi_result_to_string(result);
    return nullptr;
  }
  return tsi_hs;
}

tsi_ssl_client_handshaker_factory*
TlsClientHandshakerFactoryManager::ClientHandshakerFactoryForTesting() {
  MutexLock lock(mu_);
  return client_handshaker_factory_;
}

std::optional<PemKeyCertPairList>
TlsClientHandshakerFactoryManager::KeyCertPairListForTesting() {
  MutexLock lock(mu_);
  std::optional<PemKeyCertPairList> pem_key_cert_pairs;
  if (key_cert_pairs_or_selector_.has_value()) {
    Match(
        *key_cert_pairs_or_selector_,
        [&pem_key_cert_pairs](const PemKeyCertPairList& key_cert_pairs) {
          pem_key_cert_pairs = key_cert_pairs;
        },
        [](const std::shared_ptr<CertificateSelector>&) {});
  }
  return pem_key_cert_pairs;
}

std::shared_ptr<tsi::RootCertInfo>
TlsClientHandshakerFactoryManager::RootCertInfoForTesting() {
  MutexLock lock(mu_);
  return root_cert_info_;
}

grpc_security_status
TlsClientHandshakerFactoryManager::UpdateHandshakerFactoryLocked() {
  bool skip_server_certificate_verification = !options_->verify_server_cert();
  const PemKeyCertPair* pem_key_cert_pair = nullptr;
  if (key_cert_pairs_or_selector_.has_value()) {
    Match(
        *key_cert_pairs_or_selector_,
        [&pem_key_cert_pair](const PemKeyCertPairList& pem_key_cert_pairs) {
          pem_key_cert_pair =
              pem_key_cert_pairs.empty() ? nullptr : &pem_key_cert_pairs[0];
        },
        // This is not expected to happen and we do nothing here.
        [](const std::shared_ptr<CertificateSelector>&) {});
  }
  bool use_default_roots = options_->root_certificate_distributor() == nullptr;
  tsi_ssl_client_handshaker_factory* new_factory = nullptr;
  grpc_security_status status = grpc_ssl_tsi_client_handshaker_factory_init(
      pem_key_cert_pair, use_default_roots ? nullptr : root_cert_info_,
      skip_server_certificate_verification,
      grpc_get_tsi_tls_version(options_->min_tls_version()),
      grpc_get_tsi_tls_version(options_->max_tls_version()),
      ssl_session_cache_ != nullptr ? ssl_session_cache_->c_ptr() : nullptr,
      tls_session_key_logger_.get(), options_->crl_directory().c_str(),
      options_->crl_provider(), options_->key_exchange_groups(),
      options_->signature_algorithms(),
      options_->exported_keying_material_label(),
      options_->exported_keying_material_length(), &new_factory);
  if (status == GRPC_SECURITY_OK) {
    if (client_handshaker_factory_ != nullptr) {
      tsi_ssl_client_handshaker_factory_unref(client_handshaker_factory_);
    }
    client_handshaker_factory_ = new_factory;
  }
  return status;
}

// -------------------TlsServerHandshakerFactoryManager-------------------

class TlsServerHandshakerFactoryManager::CertificateWatcher final
    : public grpc_tls_certificate_distributor::TlsCertificatesWatcherInterface {
 public:
  explicit CertificateWatcher(
      WeakRefCountedPtr<TlsServerHandshakerFactoryManager> manager)
      : manager_(std::move(manager)) {}

  void OnCertificatesChanged(std::shared_ptr<tsi::RootCertInfo> roots,
                             std::optional<KeyCertPairsOrSelector>
                                 key_cert_pairs_or_selector) override {
    MutexLock lock(manager_->mu_);
    if (manager_->orphaned_) return;
    if (roots != nullptr) {
      manager_->root_cert_info_ = std::move(roots);
    }
    if (key_cert_pairs_or_selector.has_value()) {
      manager_->key_cert_pairs_or_selector_ =
          std::move(key_cert_pairs_or_selector);
    }
    bool root_being_watched =
        manager_->options_->root_certificate_distributor() != nullptr;
    bool root_has_value = manager_->root_cert_info_ != nullptr;
    bool identity_being_watched =
        manager_->options_->identity_certificate_distributor() != nullptr;
    bool identity_has_value = manager_->key_cert_pairs_or_selector_.has_value();
    if ((root_being_watched && root_has_value && identity_being_watched &&
         identity_has_value) ||
        (root_being_watched && root_has_value && !identity_being_watched) ||
        (!root_being_watched && identity_being_watched && identity_has_value)) {
      if (manager_->UpdateHandshakerFactoryLocked() != GRPC_SECURITY_OK) {
        LOG(ERROR) << "Update handshaker factory failed.";
      }
    }
  }

  void OnError(grpc_error_handle root_cert_error,
               grpc_error_handle identity_cert_error) override {
    if (!root_cert_error.ok()) {
      LOG(ERROR) << "TlsServerHandshakerFactoryManager getting "
                    "root_cert_error: "
                 << StatusToString(root_cert_error);
    }
    if (!identity_cert_error.ok()) {
      LOG(ERROR) << "TlsServerHandshakerFactoryManager getting "
                    "identity_cert_error: "
                 << StatusToString(identity_cert_error);
    }
  }

 private:
  WeakRefCountedPtr<TlsServerHandshakerFactoryManager> manager_;
};

TlsServerHandshakerFactoryManager::TlsServerHandshakerFactoryManager(
    RefCountedPtr<TlsServerCredentials> creds,
    RefCountedPtr<grpc_tls_credentials_options> options)
    : creds_(std::move(creds)), options_(std::move(options)) {
  const std::string& tls_session_key_log_file_path =
      options_->tls_session_key_log_file_path();
  if (!tls_session_key_log_file_path.empty()) {
    tls_session_key_logger_ =
        tsi::TlsSessionKeyLoggerCache::Get(tls_session_key_log_file_path);
  }
  grpc_tls_certificate_distributor* root_distributor =
      options_->root_certificate_distributor();
  grpc_tls_certificate_distributor* identity_distributor =
      options_->identity_certificate_distributor();
  if (root_distributor != nullptr && root_distributor == identity_distributor) {
    auto watcher = std::make_unique<CertificateWatcher>(WeakRef());
    root_certificate_watcher_ = watcher.get();
    root_distributor->WatchTlsCertificates(std::move(watcher),
                                           options_->root_cert_name(),
                                           options_->identity_cert_name());
  } else {
    if (root_distributor != nullptr) {
      auto watcher = std::make_unique<CertificateWatcher>(WeakRef());
      root_certificate_watcher_ = watcher.get();
      root_distributor->WatchTlsCertificates(
          std::move(watcher), options_->root_cert_name(), std::nullopt);
    }
    if (identity_distributor != nullptr) {
      auto watcher = std::make_unique<CertificateWatcher>(WeakRef());
      identity_certificate_watcher_ = watcher.get();
      identity_distributor->WatchTlsCertificates(
          std::move(watcher), std::nullopt, options_->identity_cert_name());
    }
  }
}

TlsServerHandshakerFactoryManager::~TlsServerHandshakerFactoryManager() {
  GRPC_DCHECK(server_handshaker_factory_ == nullptr);
}

void TlsServerHandshakerFactoryManager::Orphaned() {
  if (creds_ != nullptr) {
    creds_->UnregisterHandshakerFactoryManager(this);
  }
  tsi_ssl_server_handshaker_factory* factory = nullptr;
  {
    MutexLock lock(mu_);
    orphaned_ = true;
    factory = std::exchange(server_handshaker_factory_, nullptr);
  }
  if (factory != nullptr) {
    tsi_ssl_server_handshaker_factory_unref(factory);
  }
  if (root_certificate_watcher_ != nullptr) {
    options_->root_certificate_distributor()->CancelTlsCertificatesWatch(
        root_certificate_watcher_);
    root_certificate_watcher_ = nullptr;
  }
  if (identity_certificate_watcher_ != nullptr) {
    options_->identity_certificate_distributor()->CancelTlsCertificatesWatch(
        identity_certificate_watcher_);
    identity_certificate_watcher_ = nullptr;
  }
  creds_.reset();
}

tsi_handshaker* TlsServerHandshakerFactoryManager::CreateHandshaker(
    RefCountedPtr<CollectionScope> collection_scope) {
  tsi_ssl_server_handshaker_factory* factory = nullptr;
  {
    MutexLock lock(mu_);
    factory = tsi_ssl_server_handshaker_factory_ref(server_handshaker_factory_);
  }
  if (factory == nullptr) return nullptr;
  tsi_handshaker* tsi_hs = nullptr;
  tsi_result result = tsi_ssl_server_handshaker_factory_create_handshaker(
      factory, /*network_bio_buf_size=*/0, /*ssl_bio_buf_size=*/0,
      std::move(collection_scope), &tsi_hs);
  tsi_ssl_server_handshaker_factory_unref(factory);
  if (result != TSI_OK) {
    LOG(ERROR) << "Handshaker creation failed with error "
               << tsi_result_to_string(result);
    return nullptr;
  }
  return tsi_hs;
}

tsi_ssl_server_handshaker_factory*
TlsServerHandshakerFactoryManager::ServerHandshakerFactoryForTesting() {
  MutexLock lock(mu_);
  return server_handshaker_factory_;
}

std::optional<PemKeyCertPairList>
TlsServerHandshakerFactoryManager::KeyCertPairListForTesting() {
  MutexLock lock(mu_);
  std::optional<PemKeyCertPairList> pem_key_cert_pairs;
  if (key_cert_pairs_or_selector_.has_value()) {
    Match(
        *key_cert_pairs_or_selector_,
        [&pem_key_cert_pairs](const PemKeyCertPairList& key_cert_pairs) {
          pem_key_cert_pairs = key_cert_pairs;
        },
        [](const std::shared_ptr<CertificateSelector>&) {});
  }
  return pem_key_cert_pairs;
}

std::shared_ptr<tsi::RootCertInfo>
TlsServerHandshakerFactoryManager::RootCertInfoForTesting() {
  MutexLock lock(mu_);
  return root_cert_info_;
}

grpc_security_status
TlsServerHandshakerFactoryManager::UpdateHandshakerFactoryLocked() {
  // The identity certs on the server side shouldn't be empty.
  GRPC_CHECK(key_cert_pairs_or_selector_.has_value());
  GRPC_CHECK(!IsKeyCertPairsOrSelectorEmpty(*key_cert_pairs_or_selector_));
  tsi_ssl_server_handshaker_factory* new_factory = nullptr;
  grpc_security_status status = grpc_ssl_tsi_server_handshaker_factory_init(
      *key_cert_pairs_or_selector_, root_cert_info_,
      options_->cert_request_type(),
      grpc_get_tsi_tls_version(options_->min_tls_version()),
      grpc_get_tsi_tls_version(options_->max_tls_version()),
      tls_session_key_logger_.get(), options_->crl_directory().c_str(),
      options_->send_client_ca_list(), options_->crl_provider(),
      options_->key_exchange_groups(), options_->signature_algorithms(),
      options_->exported_keying_material_label(),
      options_->exported_keying_material_length(), &new_factory);
  if (status == GRPC_SECURITY_OK) {
    if (server_handshaker_factory_ != nullptr) {
      tsi_ssl_server_handshaker_factory_unref(server_handshaker_factory_);
    }
    server_handshaker_factory_ = new_factory;
  }
  return status;
}

}  // namespace grpc_core

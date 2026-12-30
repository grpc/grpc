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

#include "src/core/credentials/transport/tls/grpc_tls_credentials_options.h"

#include <grpc/grpc_crl_provider.h>
#include <grpc/support/port_platform.h>

#include <cstring>
#include <memory>

#include "src/core/lib/debug/trace.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/tsi/ssl/session_cache/ssl_session_cache.h"
#include "src/core/tsi/ssl_transport_security.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/grpc_check.h"
#include "absl/log/log.h"

/// -- Wrapper APIs declared in credentials.h -- *

grpc_tls_credentials_options* grpc_tls_credentials_options_create() {
  grpc_core::ExecCtx exec_ctx;
  return new grpc_tls_credentials_options();
}

grpc_tls_credentials_options* grpc_tls_credentials_options_copy(
    grpc_tls_credentials_options* options) {
  GRPC_CHECK_NE(options, nullptr);
  return new grpc_tls_credentials_options(*options);
}

void grpc_tls_credentials_options_destroy(
    grpc_tls_credentials_options* options) {
  delete options;
}

void grpc_tls_credentials_options_set_cert_request_type(
    grpc_tls_credentials_options* options,
    grpc_ssl_client_certificate_request_type type) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_cert_request_type(type);
}

void grpc_tls_credentials_options_set_verify_server_cert(
    grpc_tls_credentials_options* options, int verify_server_cert) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_verify_server_cert(verify_server_cert);
}

void grpc_tls_credentials_options_set_root_cert_name(
    grpc_tls_credentials_options* options, const char* root_cert_name) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_root_cert_name(root_cert_name);
}

void grpc_tls_credentials_options_set_identity_cert_name(
    grpc_tls_credentials_options* options, const char* identity_cert_name) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_identity_cert_name(identity_cert_name);
}

void grpc_tls_credentials_options_set_certificate_verifier(
    grpc_tls_credentials_options* options,
    grpc_tls_certificate_verifier* verifier) {
  GRPC_CHECK_NE(options, nullptr);
  GRPC_CHECK_NE(verifier, nullptr);
  options->set_certificate_verifier(verifier->Ref());
}

void grpc_tls_credentials_options_set_crl_directory(
    grpc_tls_credentials_options* options, const char* crl_directory) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_crl_directory(crl_directory);
}

void grpc_tls_credentials_options_set_check_call_host(
    grpc_tls_credentials_options* options, int check_call_host) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_check_call_host(check_call_host);
}

void grpc_tls_credentials_options_set_tls_session_key_log_file_path(
    grpc_tls_credentials_options* options, const char* path) {
  if (!tsi_tls_session_key_logging_supported() || options == nullptr) {
    return;
  }
  GRPC_TRACE_LOG(api, INFO)
      << "grpc_tls_credentials_options_set_tls_session_key_log_config(options="
      << options << ")";
  // Tls session key logging is assumed to be enabled if the specified log
  // file is non-empty.
  if (path != nullptr) {
    VLOG(2) << "Enabling TLS session key logging with keys stored at: " << path;
  } else {
    VLOG(2) << "Disabling TLS session key logging";
  }
  options->set_tls_session_key_log_file_path(path != nullptr ? path : "");
}

void grpc_tls_credentials_options_set_send_client_ca_list(
    grpc_tls_credentials_options* options, bool send_client_ca_list) {
  if (options == nullptr) {
    return;
  }
  options->set_send_client_ca_list(send_client_ca_list);
}

void grpc_tls_credentials_options_set_crl_provider(
    grpc_tls_credentials_options* options,
    std::shared_ptr<grpc_core::experimental::CrlProvider> provider) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_crl_provider(provider);
}

void grpc_tls_credentials_options_set_min_tls_version(
    grpc_tls_credentials_options* options, grpc_tls_version min_tls_version) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_min_tls_version(min_tls_version);
}

void grpc_tls_credentials_options_set_max_tls_version(
    grpc_tls_credentials_options* options, grpc_tls_version max_tls_version) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_max_tls_version(max_tls_version);
}

void grpc_tls_credentials_options_set_identity_certificate_provider(
    grpc_tls_credentials_options* options,
    grpc_tls_certificate_provider* provider) {
  GRPC_CHECK_NE(options, nullptr);
  GRPC_CHECK_NE(provider, nullptr);
  grpc_core::ExecCtx exec_ctx;
  options->set_identity_certificate_provider(
      provider->Ref(DEBUG_LOCATION, "set_identity_certificate_provider"));
}

void grpc_tls_credentials_options_set_root_certificate_provider(
    grpc_tls_credentials_options* options,
    grpc_tls_certificate_provider* provider) {
  GRPC_CHECK_NE(options, nullptr);
  GRPC_CHECK_NE(provider, nullptr);
  grpc_core::ExecCtx exec_ctx;
  options->set_root_certificate_provider(
      provider->Ref(DEBUG_LOCATION, "set_root_certificate_provider"));
}

GRPCAPI void grpc_tls_credentials_options_set_sni_override(
    grpc_tls_credentials_options* options,
    std::optional<std::string> sni_override) {
  GRPC_CHECK_NE(options, nullptr);
  options->set_sni_override(sni_override);
}

void grpc_tls_credentials_options_set_key_exchange_groups(
    grpc_tls_credentials_options* options,
    const grpc_tls_key_exchange_group* groups, size_t num_groups) {
  GRPC_CHECK_NE(options, nullptr);
  if (num_groups > 0) {
    GRPC_CHECK_NE(groups, nullptr);
    options->set_key_exchange_groups(
        std::vector<grpc_tls_key_exchange_group>(groups, groups + num_groups));
  } else {
    options->set_key_exchange_groups({});
  }
}

void grpc_tls_credentials_options_set_signature_algorithms(
    grpc_tls_credentials_options* options,
    const grpc_tls_signature_algorithm* algorithms, size_t num_algorithms) {
  GRPC_CHECK_NE(options, nullptr);
  if (num_algorithms > 0) {
    GRPC_CHECK_NE(algorithms, nullptr);
    options->set_signature_algorithms(std::vector<grpc_tls_signature_algorithm>(
        algorithms, algorithms + num_algorithms));
  } else {
    options->set_signature_algorithms({});
  }
}

void grpc_tls_credentials_options_set_exported_keying_material_options(
    grpc_tls_credentials_options* options, const char* label, size_t length) {
  GRPC_CHECK_NE(options, nullptr);
  // The label is the input used to derive the exported keying material, and the
  // length is the size of the derived exported keying material. Both must be
  // valid.
  GRPC_CHECK_NE(label, nullptr);
  GRPC_CHECK_GT(strlen(label), 0u);
  GRPC_CHECK_GT(length, 0u);
  options->set_exported_keying_material_label(label);
  options->set_exported_keying_material_length(length);
}

void grpc_tls_credentials_options_set_ssl_session_cache(
    grpc_tls_credentials_options* options, grpc_ssl_session_cache* cache) {
  GRPC_CHECK_NE(options, nullptr);
  if (cache == nullptr) {
    options->set_ssl_session_cache(nullptr);
    return;
  }
  options->set_ssl_session_cache(
      tsi::SslSessionLRUCache::FromC(
          reinterpret_cast<tsi_ssl_session_cache*>(cache))
          ->Ref());
}

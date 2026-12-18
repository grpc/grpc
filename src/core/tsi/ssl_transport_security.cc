//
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
//

#include "src/core/tsi/ssl_transport_security.h"

#include <grpc/event_engine/event_engine.h>
#include <grpc/private_key_signer.h>
#include <grpc/support/port_platform.h>
#include <limits.h>
#include <string.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <variant>
#include <vector>

// TODO(jboeuf): refactor inet_ntop into a portability header.
// Note: for whomever reads this and tries to refactor this, this
// can't be in grpc, it has to be in gpr.
#ifdef GPR_WINDOWS
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#endif

#include <grpc/grpc_crl_provider.h>
#include <grpc/grpc_security.h>
#include <grpc/support/alloc.h>
#include <grpc/support/string_util.h>
#include <grpc/support/sync.h>
#include <grpc/support/thd_id.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>  // For OPENSSL_free
#if !defined(OPENSSL_NO_ENGINE)
#include <openssl/engine.h>
#endif
#include <openssl/err.h>
#include <openssl/pem.h>
#if defined(OPENSSL_IS_BORINGSSL)
#include <openssl/pool.h>
#endif
#include <openssl/ssl.h>
#include <openssl/tls1.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <memory>
#include <optional>
#include <string>

#include "src/core/credentials/transport/tls/grpc_tls_certificate_selector.h"
#include "src/core/credentials/transport/tls/grpc_tls_crl_provider.h"
#include "src/core/credentials/transport/tls/spiffe_utils.h"
#include "src/core/credentials/transport/tls/ssl_utils.h"
#include "src/core/lib/debug/trace_impl.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/surface/init.h"
#include "src/core/tsi/ssl/key_logging/ssl_key_logging.h"
#include "src/core/tsi/ssl/session_cache/ssl_session.h"
#include "src/core/tsi/ssl/session_cache/ssl_session_cache.h"
#include "src/core/tsi/ssl_telemetry_utils.h"
#include "src/core/tsi/ssl_transport_security_utils.h"
#include "src/core/tsi/ssl_types.h"
#include "src/core/tsi/tls_telemetry.h"
#include "src/core/tsi/transport_security.h"
#include "src/core/tsi/transport_security_interface.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/match.h"
#include "src/core/util/memory.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/status_helper.h"
#include "src/core/util/sync.h"
#include "src/core/util/useful.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/bind_front.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"

// --- Constants. ---

#define TSI_SSL_MAX_BIO_WRITE_ATTEMPTS 100
#define TSI_SSL_MAX_PROTECTED_FRAME_SIZE_UPPER_BOUND 16384
#define TSI_SSL_MAX_PROTECTED_FRAME_SIZE_LOWER_BOUND 1024
#define TSI_SSL_HANDSHAKER_OUTGOING_BUFFER_INITIAL_SIZE 1024
const size_t kMaxChainLength = 100;
const char kDefaultBoringSSLKeyExchangeGroups[] =
    "X25519MLKEM768:X25519:P-256:P-384:P-521";
// Matches the BoringSSL default verify signature algorithms list (plus ML-DSA
// when supported by BoringSSL or OpenSSL >= 3.5):
// https://github.com/google/boringssl/blob/fbb876dcee91c83a78d930dc9fab79db0c12053e/ssl/extensions.cc#L286-L302
// Uses standard TLS 1.3 IANA signature scheme names accepted by
// SSL_CTX_set1_sigalgs_list in both BoringSSL and OpenSSL >= 1.1.1.
[[maybe_unused]] const char kDefaultSignatureAlgorithms[] =
#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30500000L
    "mldsa87:mldsa65:mldsa44:"
#endif
    "ecdsa_secp256r1_sha256:rsa_pss_rsae_sha256:rsa_pkcs1_sha256:"
    "ecdsa_secp384r1_sha384:rsa_pss_rsae_sha384:rsa_pkcs1_sha384:"
    "rsa_pss_rsae_sha512:rsa_pkcs1_sha512:"
    "rsa_pkcs1_sha1";
[[maybe_unused]] const char kDefaultOpenSSL1_1_1KeyExchangeGroups[] =
    "X25519:P-256:P-384:P-521";
[[maybe_unused]] const char kDefaultOpenSSL1_0_2KeyExchangeGroups[] =
    "P-256:P-384:P-521";

// Putting a macro like this and littering the source file with #if is really
// bad practice.
// TODO(jboeuf): refactor all the #if / #endif in a separate module.
#ifndef TSI_OPENSSL_ALPN_SUPPORT
#define TSI_OPENSSL_ALPN_SUPPORT 1
#endif

// TODO(jboeuf): I have not found a way to get this number dynamically from the
// SSL structure. This is what we would ultimately want though...
#define TSI_SSL_MAX_PROTECTION_OVERHEAD 100

using TlsSessionKeyLogger = tsi::TlsSessionKeyLoggerCache::TlsSessionKeyLogger;
#if defined(OPENSSL_IS_BORINGSSL)
using SelectCertificateInfo =
    grpc_core::CertificateSelector::SelectCertificateInfo;
using SelectCertificateResult =
    grpc_core::CertificateSelector::SelectCertificateResult;
using AsyncCertificateSelectionHandle =
    grpc_core::CertificateSelector::AsyncCertificateSelectionHandle;
#endif
using grpc_core::PrivateKey;
using tsi::RootCertInfo;

// --- Structure definitions. ---

struct tsi_ssl_root_certs_store {
  X509_STORE* store;
};

struct tsi_ssl_handshaker_factory {
  const tsi_ssl_handshaker_factory_vtable* vtable;
  gpr_refcount refcount;
};

static void tsi_ssl_handshaker_factory_unref(
    tsi_ssl_handshaker_factory* factory);

// State owned by an SSL_CTX via its ex_data (g_ssl_ctx_ex_data_index) rather
// than by a handshaker factory.
//
// This must live on the SSL_CTX rather than the factory (or storing the factory
// on the SSL_CTX) because an SSL_CTX has a different, potentially longer
// lifetime than the tsi_ssl_{client,server}_handshaker_factory that created it:
// every SSL object holds a reference to its SSL_CTX, and once the handshake
// completes, the SSL moves into tsi_ssl_frame_protector while
// tsi_ssl_handshaker is destroyed (dropping its reference to the factory). When
// certificates rotate (e.g., via TlsChannelSecurityConnector or
// TlsServerSecurityConnector), the old factory is unref'd and freed while
// existing connections -- and therefore their SSL_CTX -- remain alive.
//
// Storing a raw factory pointer in SSL_CTX ex_data causes a use-after-free in
// callbacks that can run after the handshake (such as the TLS 1.3 client
// NewSessionTicket callback or OpenSSL's TLS 1.3 KeyUpdate keylog callback),
// and the SSL_CTX cannot hold a reference back to the factory without creating
// a reference cycle. Consolidating all SSL_CTX ex_data callback state here uses
// a single ex_data index whose free callback (ssl_ctx_ex_data_free) destroys
// this struct when the last reference to the SSL_CTX is released.
//
// Note: the SNI, ALPN, and NPN callbacks still receive a raw factory pointer as
// their `void* arg`; those callbacks only run during the initial handshake
// (renegotiation is disabled via SSL_OP_NO_RENEGOTIATION), while
// tsi_ssl_handshaker keeps the factory alive.
//
// Populated exclusively during SSL_CTX creation and read-only thereafter.
struct SslCtxExData {
  grpc_core::RefCountedPtr<tsi::SslSessionLRUCache> session_cache;
  grpc_core::RefCountedPtr<TlsSessionKeyLogger> key_logger;
  std::shared_ptr<grpc_core::experimental::CrlProvider> crl_provider;
  // Shares ownership of the enclosing tsi::RootCertInfo variant via
  // std::shared_ptr's aliasing constructor.
  std::shared_ptr<grpc_core::SpiffeBundleMap> spiffe_bundle_map;

  bool IsEmpty() const {
    return session_cache == nullptr && key_logger == nullptr &&
           crl_provider == nullptr && spiffe_bundle_map == nullptr;
  }
};

struct tsi_ssl_client_handshaker_factory {
  tsi_ssl_handshaker_factory base;
  SSL_CTX* ssl_context;
  unsigned char* alpn_protocol_list;
  size_t alpn_protocol_list_length;
#if defined(OPENSSL_IS_BORINGSSL)
  std::shared_ptr<grpc_core::PrivateKeySigner> key_signer;
#endif
  std::string exported_keying_material_label;
  size_t exported_keying_material_length;
};

// Wrapper of the SSL_CTX for use on the server side. In addition to the
// SSL_CTX, it carries extra state that is needed for the server side SSL
// handshake, e.g. the server name for checking whether this SSL_CTX
// corresponds to a particular SNI.
struct SslContext {
  SSL_CTX* ssl_ctx = nullptr;
  std::vector<std::string> subject_names;
#if defined(OPENSSL_IS_BORINGSSL)
  std::shared_ptr<grpc_core::PrivateKeySigner> key_signer;
#endif

  ~SslContext() {
    if (ssl_ctx != nullptr) {
      SSL_CTX_free(ssl_ctx);
    }
  }
};

struct tsi_ssl_server_handshaker_factory {
  // Several contexts to support SNI.
  // The tsi_peer array contains the subject names of the server certificates
  // associated with the contexts at the same index.
  tsi_ssl_handshaker_factory base;
  std::vector<SslContext> ssl_contexts;
  unsigned char* alpn_protocol_list;
  size_t alpn_protocol_list_length;
#if defined(OPENSSL_IS_BORINGSSL)
  std::shared_ptr<grpc_core::CertificateSelector> certificate_selector;
#endif  // defined(OPENSSL_IS_BORINGSSL)
  std::vector<grpc_tls_signature_algorithm> signature_algorithms;
  std::string exported_keying_material_label;
  size_t exported_keying_material_length;
};

// Tracks the arguments for a pending call to tsi_handshaker_next().
struct HandshakerNextArgs {
  // Input args.
  std::vector<uint8_t> received_bytes;
  size_t original_received_bytes_size = 0;
  tsi_handshaker_on_next_done_cb cb;
  void* user_data;
  std::string* error_ptr = nullptr;

  // Output args.
  const unsigned char* bytes_to_send = nullptr;
  size_t bytes_to_send_size = 0;
  tsi_handshaker_result* handshaker_result = nullptr;
};

struct tsi_ssl_handshaker_result : public tsi_handshaker_result {
  SSL* ssl = nullptr;
  BIO* network_io = nullptr;
  unsigned char* unused_bytes = nullptr;
  size_t unused_bytes_size = 0;
  std::string exported_keying_material_label;
  size_t exported_keying_material_length = 0;
};

struct SslHandshakeResult {
  tsi_result tsi_handshake_result;
  int ssl_error = SSL_ERROR_NONE;
  unsigned long err_code = 0;
};

struct tsi_ssl_handshaker : public tsi_handshaker,
                            public grpc_core::RefCounted<tsi_ssl_handshaker> {
  tsi_ssl_handshaker(
      const tsi_handshaker_vtable* handshaker_vtable, SSL* ssl, BIO* network_io,
      tsi_ssl_handshaker_factory* factory_ref,
      grpc_core::RefCountedPtr<grpc_core::CollectionScope> collection_scope,
      bool is_client, std::shared_ptr<grpc_core::PrivateKeySigner> signer,
      std::string target, std::string locality, std::string backend_service,
      std::string exported_keying_material_label,
      size_t exported_keying_material_length)
      : tsi_handshaker(handshaker_vtable),
        ssl(ssl),
        network_io(network_io),
        result(TSI_HANDSHAKE_IN_PROGRESS),
        outgoing_bytes_buffer_size(
            TSI_SSL_HANDSHAKER_OUTGOING_BUFFER_INITIAL_SIZE),
        outgoing_bytes_buffer(static_cast<unsigned char*>(
            gpr_zalloc(outgoing_bytes_buffer_size))),
        factory_ref(factory_ref),
        collection_scope(std::move(collection_scope)),
        is_client(is_client),
        target(std::move(target)),
        locality(std::move(locality)),
        backend_service(std::move(backend_service)),
        exported_keying_material_label(
            std::move(exported_keying_material_label)),
        exported_keying_material_length(exported_keying_material_length) {
#if defined(OPENSSL_IS_BORINGSSL)
    key_signer = std::move(signer);
#endif
  }

  ~tsi_ssl_handshaker() override {
    SSL_free(ssl);
    BIO_free(network_io);
    gpr_free(outgoing_bytes_buffer);
    tsi_ssl_handshaker_factory_unref(factory_ref);
  }

  SSL* ssl;
  BIO* network_io;
  tsi_result result;
  size_t outgoing_bytes_buffer_size;
  unsigned char* outgoing_bytes_buffer;
  tsi_ssl_handshaker_factory* factory_ref;
  grpc_core::RefCountedPtr<grpc_core::CollectionScope> collection_scope;
  grpc_core::Mutex mu;
  bool is_shutdown ABSL_GUARDED_BY(mu) = false;

  // Will be set if there is a pending call to tsi_handshaker_next(),
  // or nullopt if not.
  std::optional<HandshakerNextArgs> handshaker_next_args ABSL_GUARDED_BY(mu);
  void MaybeSetError(std::string error) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(&mu) {
    if (!handshaker_next_args.has_value()) return;
    if (handshaker_next_args->error_ptr == nullptr) return;
    *handshaker_next_args->error_ptr = std::move(error);
  }
  bool is_client = false;
  std::string target;
  std::string locality;
  std::string backend_service;
  std::string exported_keying_material_label;
  size_t exported_keying_material_length;
  bool metric_recorded ABSL_GUARDED_BY(mu) = false;

  void MaybeRecordTelemetry(const SslHandshakeResult& handshake_result)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(&mu);

#if defined(OPENSSL_IS_BORINGSSL)
  std::shared_ptr<AsyncCertificateSelectionHandle> cert_selection_handle
      ABSL_GUARDED_BY(mu);
  // Will be set if the certificate selector is used and the asynchronous cert
  // selection is done.
  std::optional<absl::Status> cert_selection_status ABSL_GUARDED_BY(mu);
  // This may be from the factory, or from the certificate selection result when
  // the certificate selector is used.
  std::shared_ptr<grpc_core::PrivateKeySigner> key_signer ABSL_GUARDED_BY(mu);
  // The signed_bytes are populated when the signature process is completed if
  // the Private Key offload was successful. If there was an error during the
  // signature, the status will be returned.
  absl::StatusOr<std::string> signed_bytes ABSL_GUARDED_BY(mu) = "";
  // The handle for an in-flight async signing operation.
  std::shared_ptr<grpc_core::PrivateKeySigner::AsyncSigningHandle>
      signing_handle ABSL_GUARDED_BY(mu);
#endif
};

void tsi_ssl_handshaker::MaybeRecordTelemetry(
    const SslHandshakeResult& handshake_result) {
  // If there's no collection scope, don't do anything regarding telemetry
  if (collection_scope == nullptr) return;
  if (handshake_result.tsi_handshake_result == TSI_INCOMPLETE_DATA ||
      handshake_result.tsi_handshake_result == TSI_DRAIN_BUFFER) {
    return;
  }
  // The handshaker can return TSI_OK as an intermediate state, only keep going
  // if a result has been created
  if (handshake_result.tsi_handshake_result == TSI_OK &&
      !handshaker_result_created) {
    return;
  }
  if (metric_recorded) return;
  metric_recorded = true;
  SSL* active_ssl = ssl;
  if (active_ssl == nullptr && handshaker_next_args.has_value() &&
      handshaker_next_args->handshaker_result != nullptr) {
    auto* res = static_cast<tsi_ssl_handshaker_result*>(
        handshaker_next_args->handshaker_result);
    active_ssl = res->ssl;
  }
  absl::string_view resumed = active_ssl == nullptr            ? "unknown"
                              : SSL_session_reused(active_ssl) ? "true"
                                                               : "false";
  grpc_core::TlsTelemetryHandshakeResult result =
      grpc_core::TlsTelemetryHandshakeResult::kSuccess;
  if (handshake_result.tsi_handshake_result != TSI_OK) {
    // If TSI reports non-ok, get more details from the SSL stack
    long verify_res =
        active_ssl != nullptr ? SSL_get_verify_result(active_ssl) : X509_V_OK;
    result = grpc_core::MapSslErrorToTlsTelemetryHandshakeResult(
        handshake_result.tsi_handshake_result, handshake_result.ssl_error,
        handshake_result.err_code, verify_res);
  }
  absl::string_view status_str =
      grpc_core::TlsTelemetryHandshakeResultToString(result);
  if (is_client) {
    auto storage = grpc_core::TlsClientHandshakeTelemetryDomain::GetStorage(
        collection_scope, status_str, target, resumed, locality,
        backend_service);
    storage->Increment(
        grpc_core::TlsClientHandshakeTelemetryDomain::kHandshakes);
  } else {
    auto storage = grpc_core::TlsServerHandshakeTelemetryDomain::GetStorage(
        collection_scope, status_str, resumed);
    storage->Increment(
        grpc_core::TlsServerHandshakeTelemetryDomain::kHandshakes);
  }
}

static std::pair<tsi_result, std::optional<HandshakerNextArgs>>
ssl_handshaker_next_async(tsi_ssl_handshaker* self)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu);

struct tsi_ssl_frame_protector {
  tsi_frame_protector base;
  SSL* ssl;
  BIO* network_io;
  unsigned char* buffer;
  size_t buffer_size;
  size_t buffer_offset;
  // Ensures that protect, protect_flush, and unprotect are not called
  // concurrently.
  gpr_mu mu;
};

namespace {

// --- Library Initialization. ---

#if defined(OPENSSL_IS_BORINGSSL)

absl::StatusOr<grpc_core::PrivateKeySigner::SignatureAlgorithm>
ToSignatureAlgorithmClass(uint16_t algorithm) {
  switch (algorithm) {
    case SSL_SIGN_RSA_PKCS1_SHA256:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kRsaPkcs1Sha256;
    case SSL_SIGN_RSA_PKCS1_SHA384:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kRsaPkcs1Sha384;
    case SSL_SIGN_RSA_PKCS1_SHA512:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kRsaPkcs1Sha512;
    case SSL_SIGN_ECDSA_SECP256R1_SHA256:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::
          kEcdsaSecp256r1Sha256;
    case SSL_SIGN_ECDSA_SECP384R1_SHA384:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::
          kEcdsaSecp384r1Sha384;
    case SSL_SIGN_ECDSA_SECP521R1_SHA512:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::
          kEcdsaSecp521r1Sha512;
    case SSL_SIGN_RSA_PSS_RSAE_SHA256:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kRsaPssRsaeSha256;
    case SSL_SIGN_RSA_PSS_RSAE_SHA384:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kRsaPssRsaeSha384;
    case SSL_SIGN_RSA_PSS_RSAE_SHA512:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kRsaPssRsaeSha512;
    case SSL_SIGN_ML_DSA_44:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kMlDsa44;
    case SSL_SIGN_ML_DSA_65:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kMlDsa65;
    case SSL_SIGN_ML_DSA_87:
      return grpc_core::PrivateKeySigner::SignatureAlgorithm::kMlDsa87;
  }
  return absl::InvalidArgumentError("Unknown signature algorithm.");
}

#endif  // OPENSSL_IS_BORINGSSL

// Builds the alpn protocol name list according to rfc 7301.
// OpenSSL requires <const char**> for the input to the alpn methods.
tsi_result BuildAlpnProtocolNameList(const char** alpn_protocols,
                                     uint16_t num_alpn_protocols,
                                     unsigned char** protocol_name_list,
                                     size_t* protocol_name_list_length) {
  uint16_t i;
  unsigned char* current;
  *protocol_name_list = nullptr;
  *protocol_name_list_length = 0;
  if (num_alpn_protocols == 0) return TSI_INVALID_ARGUMENT;
  for (i = 0; i < num_alpn_protocols; i++) {
    size_t length =
        alpn_protocols[i] == nullptr ? 0 : strlen(alpn_protocols[i]);
    if (length == 0 || length > 255) {
      LOG(ERROR) << "Invalid protocol name length: " << length;
      return TSI_INVALID_ARGUMENT;
    }
    *protocol_name_list_length += length + 1;
  }
  *protocol_name_list =
      static_cast<unsigned char*>(gpr_malloc(*protocol_name_list_length));
  if (*protocol_name_list == nullptr) return TSI_OUT_OF_RESOURCES;
  current = *protocol_name_list;
  for (i = 0; i < num_alpn_protocols; i++) {
    size_t length = strlen(alpn_protocols[i]);
    *(current++) = static_cast<uint8_t>(length);  // max checked above.
    memcpy(current, alpn_protocols[i], length);
    current += length;
  }
  // Safety check.
  if ((current < *protocol_name_list) ||
      (static_cast<uintptr_t>(current - *protocol_name_list) !=
       *protocol_name_list_length)) {
    return TSI_INTERNAL_ERROR;
  }
  return TSI_OK;
}

// Helper method to negotiate the protocol between a client and a server. With
// this callback, the server is given preference when selecting a protocol to
// negotiate. The input of this function are in accordance to OpenSSL methods.
int SelectProtocolListServerSideFirst(const unsigned char** negotiated_protocol,
                                      unsigned char* negotiated_protocol_len,
                                      const unsigned char* client_list,
                                      size_t client_list_len,
                                      const unsigned char* server_list,
                                      size_t server_list_len) {
  const unsigned char* server_current = server_list;
  while (static_cast<unsigned int>(server_current - server_list) <
         server_list_len) {
    unsigned char server_current_len = *(server_current++);
    const unsigned char* client_current = client_list;
    while ((client_current >= client_list) &&
           static_cast<uintptr_t>(client_current - client_list) <
               client_list_len) {
      unsigned char client_current_len = *(client_current++);
      if ((server_current_len == client_current_len) &&
          !memcmp(server_current, client_current, client_current_len)) {
        *negotiated_protocol = client_current;
        *negotiated_protocol_len = client_current_len;
        return SSL_TLSEXT_ERR_OK;
      }
      client_current += client_current_len;
    }
    server_current += server_current_len;
  }
  return SSL_TLSEXT_ERR_NOACK;
}

#if TSI_OPENSSL_ALPN_SUPPORT
int ServerHandshakerFactoryAlpnCallback(SSL* /*ssl*/, const unsigned char** out,
                                        unsigned char* outlen,
                                        const unsigned char* in,
                                        unsigned int inlen, void* arg) {
  tsi_ssl_server_handshaker_factory* factory =
      static_cast<tsi_ssl_server_handshaker_factory*>(arg);
  return SelectProtocolListServerSideFirst(out, outlen, in, inlen,
                                           factory->alpn_protocol_list,
                                           factory->alpn_protocol_list_length);
}
#endif  // TSI_OPENSSL_ALPN_SUPPORT

// Populates the key exchange groups.
// Prefers the key exchange groups (input argument) configured by the user,
// otherwise uses the following defaults:
//   - BoringSSL: {X25519MLKEM768, X25519, P-256, P-384, P-521}
//   - OpenSSL < 3.0: {X25519, P-256, P-384, P-521}
//   - OpenSSL >= 3: OpenSSL Defaults (prefers X25519MLKEM768 in OpenSSL 3.5+)
tsi_result SetKeyExchangeGroups(
    SSL_CTX* context,
    const std::vector<grpc_tls_key_exchange_group>& key_exchange_groups) {
  // Explicitly set the key exchange groups based on user-provided preferences.
  if (!key_exchange_groups.empty()) {
    std::vector<absl::string_view> group_names;
    group_names.reserve(key_exchange_groups.size());
    for (const auto& group : key_exchange_groups) {
      auto group_name = tsi::ConvertKeyExchangeGroupToString(group);
      if (!group_name.ok()) {
        LOG(ERROR) << "Could not convert key exchange group to string: "
                   << group;
        return TSI_INVALID_ARGUMENT;
      }
      group_names.push_back(*group_name);
    }
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
    std::string group_list_str = absl::StrJoin(group_names, ":");
    if (!SSL_CTX_set1_groups_list(context, group_list_str.c_str())) {
      LOG(ERROR) << "Could not set key exchange groups: " << group_list_str;
      return TSI_INTERNAL_ERROR;
    }
    SSL_CTX_set_options(context, SSL_OP_SINGLE_ECDH_USE);
#else

    LOG(ERROR) << "Setting TLS key exchange groups is not supported when "
                  "building against OpenSSL versions < 1.1.1.";
    return TSI_FAILED_PRECONDITION;
#endif  // OPENSSL_VERSION_NUMBER >= 0x10100000
  } else {
// Use defaults
#if defined(OPENSSL_IS_BORINGSSL)
    if (!SSL_CTX_set1_groups_list(context,
                                  kDefaultBoringSSLKeyExchangeGroups)) {
      LOG(ERROR) << "Could not set default key exchange groups for BoringSSL.";
      return TSI_INTERNAL_ERROR;
    }
#elif OPENSSL_VERSION_NUMBER < 0x30000000L && \
    OPENSSL_VERSION_NUMBER >= 0x10101000L
    if (!SSL_CTX_set1_groups_list(context,
                                  kDefaultOpenSSL1_1_1KeyExchangeGroups)) {
      LOG(ERROR)
          << "Could not set default key exchange groups for OpenSSL 1.1.1.";
      return TSI_INTERNAL_ERROR;
    }
#elif OPENSSL_VERSION_NUMBER < 0x10101000L
    if (!SSL_CTX_set1_curves_list(context,
                                  kDefaultOpenSSL1_0_2KeyExchangeGroups)) {
      LOG(ERROR)
          << "Could not set default key exchange groups for OpenSSL 1.0.2.";
      return TSI_INTERNAL_ERROR;
    }
    if (!SSL_CTX_set_ecdh_auto(context, /*onoff=*/1)) {
      LOG(ERROR) << "Could not set ecdh auto for OpenSSL 1.0.2.";
      return TSI_INTERNAL_ERROR;
    }
#endif
  }
  return TSI_OK;
}

// Populates the signature algorithms.
// Prefers the signature algorithms (input argument) configured by the user,
// otherwise uses our defaults.
tsi_result SetSignatureAlgorithms(
    [[maybe_unused]] SSL_CTX* context,
    const std::vector<grpc_tls_signature_algorithm>& signature_algorithms) {
  if (!signature_algorithms.empty()) {
    std::vector<absl::string_view> algorithm_names;
    algorithm_names.reserve(signature_algorithms.size());
    for (const grpc_tls_signature_algorithm algorithm : signature_algorithms) {
      absl::StatusOr<absl::string_view> algorithm_name =
          tsi::ConvertSignatureAlgorithmToString(algorithm);
      if (!algorithm_name.ok()) {
        LOG(ERROR) << "Could not convert signature algorithm to string: "
                   << algorithm;
        return TSI_INVALID_ARGUMENT;
      }
      if (std::find(algorithm_names.begin(), algorithm_names.end(),
                    *algorithm_name) != algorithm_names.end()) {
        LOG(ERROR) << "Duplicate signature algorithm: " << *algorithm_name;
        return TSI_INVALID_ARGUMENT;
      }
      algorithm_names.push_back(*algorithm_name);
    }
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
    std::string sigalg_list_str = absl::StrJoin(algorithm_names, ":");
    if (!SSL_CTX_set1_sigalgs_list(context, sigalg_list_str.c_str())) {
      LOG(ERROR) << "Could not set signature algorithms: " << sigalg_list_str;
      return TSI_INVALID_ARGUMENT;
    }
#else
    LOG(ERROR) << "Setting TLS signature algorithms is not supported when "
                  "building against OpenSSL versions < 1.1.1.";
    return TSI_FAILED_PRECONDITION;
#endif  // OPENSSL_VERSION_NUMBER >= 0x10101000
  } else {
// Use defaults
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
    if (!SSL_CTX_set1_sigalgs_list(context, kDefaultSignatureAlgorithms)) {
      LOG(ERROR) << "Could not set default signature algorithms.";
      return TSI_INTERNAL_ERROR;
    }
#endif
  }
  return TSI_OK;
}
}  // namespace

static gpr_once g_init_openssl_once = GPR_ONCE_INIT;
// Single SSL_CTX ex_data index owning an SslCtxExData instance (see comment on
// SslCtxExData for why this state is tied to SSL_CTX rather than the factory).
static int g_ssl_ctx_ex_data_index = -1;
static const unsigned char kSslSessionIdContext[] = {'g', 'r', 'p', 'c'};
static int g_ssl_ex_verified_root_cert_index = -1;
static int g_ssl_ex_handshaker_index = -1;
#if defined(OPENSSL_IS_BORINGSSL)
static int g_ssl_cred_ex_local_principal_index = -1;
static int g_ssl_ex_local_principal_index = -1;

static void local_principal_free(void* /*parent*/, void* ptr,
                                 CRYPTO_EX_DATA* /*ad*/, int /*index*/,
                                 long /*argl*/, void* /*argp*/) {
  delete static_cast<std::string*>(ptr);
}
#endif

static const SslCtxExData* GetSslCtxExData(const SSL_CTX* ssl_ctx) {
  if (ssl_ctx == nullptr) return nullptr;
  GRPC_CHECK_NE(g_ssl_ctx_ex_data_index, -1);
  return static_cast<const SslCtxExData*>(
      SSL_CTX_get_ex_data(ssl_ctx, g_ssl_ctx_ex_data_index));
}

static tsi_result AttachSslCtxExData(SSL_CTX* ssl_ctx,
                                     SslCtxExData ctx_ex_data) {
  GRPC_CHECK_NE(ssl_ctx, nullptr);
  GRPC_CHECK_NE(g_ssl_ctx_ex_data_index, -1);
  GRPC_CHECK_EQ(SSL_CTX_get_ex_data(ssl_ctx, g_ssl_ctx_ex_data_index), nullptr);
  if (ctx_ex_data.IsEmpty()) return TSI_OK;
  auto* ex_data_ptr = new SslCtxExData(std::move(ctx_ex_data));
  if (!SSL_CTX_set_ex_data(ssl_ctx, g_ssl_ctx_ex_data_index, ex_data_ptr)) {
    delete ex_data_ptr;
    LOG(ERROR) << "Could not attach ex_data to ssl context.";
    return TSI_INTERNAL_ERROR;
  }
  return TSI_OK;
}

#if defined(OPENSSL_IS_BORINGSSL)
static tsi_ssl_handshaker* GetHandshaker(const SSL* ssl) {
  if (ssl == nullptr) return nullptr;
  GRPC_CHECK_NE(g_ssl_ex_handshaker_index, -1);
  return static_cast<tsi_ssl_handshaker*>(
      SSL_get_ex_data(ssl, g_ssl_ex_handshaker_index));
}

// Invoked by the private key signer when it runs asynchronously.
void TlsOffloadSignDoneCallback(
    grpc_core::RefCountedPtr<tsi_ssl_handshaker> handshaker,
    absl::StatusOr<std::string> signed_data) {
  grpc_core::ExecCtx exec_ctx;
  std::optional<HandshakerNextArgs> next_args;
  tsi_result result = TSI_INTERNAL_ERROR;
  {
    grpc_core::MutexLock lock(handshaker->mu);
    if (handshaker->is_shutdown) return;
    handshaker->signed_bytes = std::move(signed_data);
    handshaker->signing_handle.reset();
    // Once the signed bytes are obtained, tell everything to resume the
    // pending async operation.
    auto async_result = ssl_handshaker_next_async(handshaker.get());
    result = async_result.first;
    next_args = std::move(async_result.second);
  }
  if (next_args.has_value() && next_args->cb != nullptr) {
    next_args->cb(result, next_args->user_data, next_args->bytes_to_send,
                  next_args->bytes_to_send_size, next_args->handshaker_result);
  }
}

// Invoked by BoringSSL to get the result of the private key signing.
enum ssl_private_key_result_t TlsPrivateKeyOffloadComplete(SSL* ssl,
                                                           uint8_t* out,
                                                           size_t* out_len,
                                                           size_t max_out)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  auto* handshaker = GetHandshaker(ssl);
  if (handshaker == nullptr) return ssl_private_key_failure;
  if (!handshaker->signed_bytes.ok() || handshaker->signed_bytes->empty()) {
    if (!handshaker->signed_bytes.ok()) {
      handshaker->MaybeSetError(handshaker->signed_bytes.status().ToString());
    }
    return ssl_private_key_failure;
  }
  // Important bit is moving the signed data where it needs to go
  const std::string& signed_data = *handshaker->signed_bytes;
  if (signed_data.length() > max_out) {
    // Result is too large.
    handshaker->MaybeSetError("Result exceeds output limit");
    return ssl_private_key_failure;
  }
  memcpy(out, signed_data.data(), signed_data.length());
  *out_len = signed_data.length();
  // Tell BoringSSL we're done
  return ssl_private_key_success;
}

// Invoked by BoringSSL during the handshake to do private key signing.
enum ssl_private_key_result_t TlsPrivateKeySignWrapper(
    SSL* ssl, uint8_t* out, size_t* out_len, size_t max_out,
    uint16_t signature_algorithm, const uint8_t* in, size_t in_len)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  tsi_ssl_handshaker* handshaker = GetHandshaker(ssl);
  if (handshaker == nullptr) {
    return ssl_private_key_failure;
  }
  if (handshaker->is_shutdown) {
    handshaker->MaybeSetError("Handshaker is shutting down");
    return ssl_private_key_failure;
  }
  // Create the completion callback by binding the current context.
  auto done_callback =
      absl::bind_front(TlsOffloadSignDoneCallback, handshaker->Ref());
  // Call the user's sign function. It can be sync or async.
  // When the user's sign function is async, the contract is that they MUST
  // invoke the callback when complete in their implementation, and their impl
  // MUST not block.
  auto algorithm = ToSignatureAlgorithmClass(signature_algorithm);
  if (!algorithm.ok()) {
    handshaker->MaybeSetError(algorithm.status().ToString());
    return ssl_private_key_failure;
  }
  if (handshaker->key_signer == nullptr) {
    handshaker->MaybeSetError("PrivateKeySigner is null");
    return ssl_private_key_failure;
  }
  auto result = handshaker->key_signer->Sign(
      absl::string_view(reinterpret_cast<const char*>(in), in_len), *algorithm,
      done_callback);
  // Handle synchronous return.
  return grpc_core::MatchMutable(
      &result,
      [&](absl::StatusOr<std::string>* status_or_string)
          ABSL_NO_THREAD_SAFETY_ANALYSIS {
            handshaker->signed_bytes = std::move(*status_or_string);
            return TlsPrivateKeyOffloadComplete(ssl, out, out_len, max_out);
          },
      [&](std::shared_ptr<grpc_core::PrivateKeySigner::AsyncSigningHandle>*
              async_handler) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        handshaker->signing_handle = std::move(*async_handler);
        return ssl_private_key_retry;
      });
}

const SSL_PRIVATE_KEY_METHOD TlsOffloadPrivateKeyMethod = {
    TlsPrivateKeySignWrapper,
    nullptr,  // decrypt not implemented for this use case
    TlsPrivateKeyOffloadComplete};

absl::StatusOr<std::vector<uint16_t>> GetVerifySignatureAlgorithmIds(
    const std::vector<grpc_tls_signature_algorithm>& signature_algorithms) {
  std::vector<absl::string_view> algorithm_names;
  if (!signature_algorithms.empty()) {
    algorithm_names.reserve(signature_algorithms.size());
    for (const grpc_tls_signature_algorithm algorithm : signature_algorithms) {
      absl::StatusOr<absl::string_view> algorithm_name =
          tsi::ConvertSignatureAlgorithmToString(algorithm);
      if (!algorithm_name.ok()) {
        return algorithm_name.status();
      }
      algorithm_names.push_back(*algorithm_name);
    }
  } else {
    algorithm_names = absl::StrSplit(kDefaultSignatureAlgorithms, ':');
  }
  std::vector<uint16_t> sigalgs;
  sigalgs.reserve(algorithm_names.size());
  for (absl::string_view algorithm_name : algorithm_names) {
    absl::StatusOr<uint16_t> algorithm_id =
        tsi::ConvertSignatureAlgorithmNameToBoringSslId(algorithm_name);
    if (!algorithm_id.ok()) {
      return algorithm_id.status();
    }
    sigalgs.push_back(*algorithm_id);
  }
  return sigalgs;
}

SelectCertificateInfo PrepareSelectCertificateInfo(
    const SSL_CLIENT_HELLO* client_hello,
    const std::vector<grpc_tls_signature_algorithm>& signature_algorithms) {
  SelectCertificateInfo select_cert_info;
  const char* sni =
      SSL_get_servername(client_hello->ssl, TLSEXT_NAMETYPE_host_name);
  if (sni != nullptr) {
    select_cert_info.sni = sni;
  } else {
    VLOG(2) << "Client did not provide SNI for cert selection.";
  }
  size_t capabilities_len = 0;
  uint8_t* buffer;
  bssl::ScopedCBB cbb;
  if (CBB_init(cbb.get(), 128) &&
      SSL_serialize_capabilities(client_hello->ssl, cbb.get()) &&
      CBB_finish(cbb.get(), &buffer, &capabilities_len)) {
    select_cert_info.handshake_hints_info.ssl_capabilities =
        std::string(reinterpret_cast<const char*>(buffer), capabilities_len);
    OPENSSL_free(buffer);
  } else {
    VLOG(2) << "Failed to generate SSL capabilities";
  }
  select_cert_info.handshake_hints_info.client_hello =
      std::string(reinterpret_cast<const char*>(client_hello->client_hello),
                  client_hello->client_hello_len);
  absl::StatusOr<std::vector<uint16_t>> verify_algorithms =
      GetVerifySignatureAlgorithmIds(signature_algorithms);
  if (verify_algorithms.ok()) {
    select_cert_info.handshake_hints_info.verify_algorithms =
        *std::move(verify_algorithms);
  } else {
    LOG(ERROR) << "Failed to convert signature algorithms to BoringSSL IDs: "
               << verify_algorithms.status();
  }
  return select_cert_info;
}

absl::Status ProcessSelectCertResultForHandshakeHints(
    tsi_ssl_handshaker* handshaker, const SelectCertificateResult& result) {
  // If no handshake hints are provided, return early. This doesn't mean the
  // handshake will fail. The private key operation will happen later.
  if (result.handshake_hints_result.handshake_hints.empty()) {
    return absl::OkStatus();
  }
  if (!SSL_set_min_proto_version(
          handshaker->ssl, result.handshake_hints_result.min_tls_version)) {
    return absl::InvalidArgumentError("Failed to set min TLS version.");
  }
  if (!SSL_set_max_proto_version(
          handshaker->ssl, result.handshake_hints_result.max_tls_version)) {
    return absl::InvalidArgumentError("Failed to set max TLS version.");
  }
  if (!result.handshake_hints_result.cipher_list.empty() &&
      !SSL_set_strict_cipher_list(
          handshaker->ssl, result.handshake_hints_result.cipher_list.c_str())) {
    return absl::InvalidArgumentError("Failed to set cipher list.");
  }
  if (!result.handshake_hints_result.key_exchange_groups.empty() &&
      !SSL_set1_group_ids(
          handshaker->ssl,
          result.handshake_hints_result.key_exchange_groups.data(),
          result.handshake_hints_result.key_exchange_groups.size())) {
    return absl::InvalidArgumentError("Failed to set key exchange groups.");
  }
  // No session resumption.
  SSL_set_options(handshaker->ssl,
                  SSL_OP_CIPHER_SERVER_PREFERENCE | SSL_OP_NO_TICKET);
  if (!SSL_set_handshake_hints(
          handshaker->ssl,
          reinterpret_cast<const uint8_t*>(
              result.handshake_hints_result.handshake_hints.data()),
          result.handshake_hints_result.handshake_hints.size())) {
    return absl::InternalError("Failed to set handshake hints.");
  }
  return absl::OkStatus();
}

absl::Status ProcessSelectCertificateResult(tsi_ssl_handshaker* handshaker,
                                            SelectCertificateResult result)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  if (result.certificate_chain.empty()) {
    return absl::InvalidArgumentError("The cert chain is empty.");
  }
  std::vector<CRYPTO_BUFFER*> cert_chain;
  cert_chain.reserve(result.certificate_chain.size());
  for (auto& raw_cert : result.certificate_chain) {
    cert_chain.push_back(raw_cert.get());
  }
  absl::Status pkey_status = grpc_core::MatchMutable(
      &result.private_key,
      [&](bssl::UniquePtr<EVP_PKEY>* key) {
        VLOG(2) << "Select cert result returned a static private key.";
        if (!SSL_set_chain_and_key(handshaker->ssl, cert_chain.data(),
                                   cert_chain.size(), key->get(),
                                   /*privkey_method=*/nullptr)) {
          return absl::InternalError(
              absl::StrFormat("Failed to set chain and key: %s",
                              tsi::SslErrorString(SSL_get_error(
                                  handshaker->ssl, /*ret_code=*/0))));
        }
        return absl::OkStatus();
      },
      [&](std::shared_ptr<grpc_core::PrivateKeySigner>* signer)
          ABSL_NO_THREAD_SAFETY_ANALYSIS {
            VLOG(2) << "Select cert result returned a private key signer.";
            handshaker->key_signer = std::move(*signer);
            if (!SSL_set_chain_and_key(
                    handshaker->ssl, cert_chain.data(), cert_chain.size(),
                    /*privkey=*/nullptr, &TlsOffloadPrivateKeyMethod)) {
              return absl::InternalError(
                  absl::StrFormat("Failed to set chain and key: %s",
                                  tsi::SslErrorString(SSL_get_error(
                                      handshaker->ssl, /*ret_code=*/0))));
            }
            return absl::OkStatus();
          });
  GRPC_RETURN_IF_ERROR(pkey_status);
  return ProcessSelectCertResultForHandshakeHints(handshaker, result);
}

// Invoked by the cert selector when it runs asynchronously.
void OnSelectCertificateDone(
    grpc_core::RefCountedPtr<tsi_ssl_handshaker> handshaker,
    absl::StatusOr<SelectCertificateResult> result) {
  grpc_core::ExecCtx exec_ctx;
  tsi_result next_result;
  std::optional<HandshakerNextArgs> next_args;
  {
    grpc_core::MutexLock lock(handshaker->mu);
    if (handshaker->is_shutdown) return;
    if (!result.ok()) {
      VLOG(2) << "SelectCertificate failed " << result.status();
      handshaker->cert_selection_status = std::move(result).status();
    } else {
      handshaker->cert_selection_status =
          ProcessSelectCertificateResult(handshaker.get(), *std::move(result));
    }
    handshaker->cert_selection_handle.reset();
    auto async_result = ssl_handshaker_next_async(handshaker.get());
    next_result = async_result.first;
    next_args = std::move(async_result.second);
  }
  // If result is not TSI_ASYNC and there are args, we are ready to flush.
  if (next_result != TSI_ASYNC && next_args.has_value() &&
      next_args->cb != nullptr) {
    next_args->cb(next_result, next_args->user_data, next_args->bytes_to_send,
                  next_args->bytes_to_send_size, next_args->handshaker_result);
  }
}

tsi_ssl_server_handshaker_factory* GetServerHandshakerFactory(
    tsi_ssl_handshaker* handshaker) {
  if (handshaker->is_client) {
    return nullptr;
  }
  return reinterpret_cast<tsi_ssl_server_handshaker_factory*>(
      handshaker->factory_ref);
}

grpc_core::CertificateSelector* GetCertificateSelector(
    tsi_ssl_handshaker* handshaker) {
  tsi_ssl_server_handshaker_factory* server_factory =
      GetServerHandshakerFactory(handshaker);
  return server_factory != nullptr ? server_factory->certificate_selector.get()
                                   : nullptr;
}

// Invoked by BoringSSL to get the result of cert selection.
ssl_select_cert_result_t SelectCertificateCallback(
    const SSL_CLIENT_HELLO* client_hello)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  tsi_ssl_handshaker* handshaker = GetHandshaker(client_hello->ssl);
  // Sanity check. Should never happen.
  if (handshaker == nullptr || client_hello == nullptr) {
    handshaker->MaybeSetError(
        "SelectCertificateCallback failed because handshaker or client_hello "
        "is nullptr; this should never happen.");
    return ssl_select_cert_error;
  }
  tsi_ssl_server_handshaker_factory* server_factory =
      GetServerHandshakerFactory(handshaker);
  grpc_core::CertificateSelector* cert_selector =
      server_factory != nullptr ? server_factory->certificate_selector.get()
                                : nullptr;
  if (cert_selector == nullptr) {
    handshaker->MaybeSetError(
        "SelectCertificateCallback failed because certificate selector "
        "is nullptr; this should never happen.");
    return ssl_select_cert_error;
  }
  // The async cert selection is finished.
  if (handshaker->cert_selection_status.has_value()) {
    if (!handshaker->cert_selection_status->ok()) {
      VLOG(2) << "Async cert selection failed: "
              << *handshaker->cert_selection_status;
      handshaker->MaybeSetError(handshaker->cert_selection_status->ToString());
      return ssl_select_cert_error;
    }
    // The cert selection is done.
    return ssl_select_cert_success;
  }
  // The callback holds a ref to the handshaker to ensure it's not destroyed
  // when the callback is invoked asynchronously.
  std::variant<absl::StatusOr<SelectCertificateResult>,
               std::shared_ptr<AsyncCertificateSelectionHandle>>
      result = cert_selector->SelectCertificate(
          PrepareSelectCertificateInfo(client_hello,
                                       server_factory->signature_algorithms),
          absl::bind_front(OnSelectCertificateDone, handshaker->Ref()));
  // The outer function guarantees the mutex lock, and we have to disable the
  // absl thread safety analysis because the use of MatchMutable.
  return grpc_core::MatchMutable(
      &result,
      [&](absl::StatusOr<SelectCertificateResult>* select_cert_result)
          ABSL_NO_THREAD_SAFETY_ANALYSIS {
            if (!select_cert_result->ok()) {
              VLOG(2) << "Sync select cert failed: "
                      << select_cert_result->status();
              handshaker->MaybeSetError(
                  select_cert_result->status().ToString());
              return ssl_select_cert_error;
            }
            absl::Status status = ProcessSelectCertificateResult(
                handshaker, *std::move(*select_cert_result));
            if (!status.ok()) {
              LOG(INFO) << "Sync select cert failed: " << status;
              handshaker->MaybeSetError(status.ToString());
              return ssl_select_cert_error;
            }
            return ssl_select_cert_success;
          },
      [&](std::shared_ptr<AsyncCertificateSelectionHandle>* async_handle)
          ABSL_NO_THREAD_SAFETY_ANALYSIS {
            handshaker->cert_selection_handle = std::move(*async_handle);
            return ssl_select_cert_retry;
          });
}
#endif  // defined(OPENSSL_IS_BORINGSSL)

#if !defined(OPENSSL_IS_BORINGSSL) && !defined(OPENSSL_NO_ENGINE)
static const char kSslEnginePrefix[] = "engine:";
#endif

#if OPENSSL_VERSION_NUMBER < 0x10101000L
static gpr_mu* g_openssl_mutexes = nullptr;
static void openssl_locking_cb(int mode, int type, const char* file,
                               int line) GRPC_UNUSED;
static unsigned long openssl_thread_id_cb(void) GRPC_UNUSED;

static void openssl_locking_cb(int mode, int type, const char* file, int line) {
  if (mode & CRYPTO_LOCK) {
    gpr_mu_lock(&g_openssl_mutexes[type]);
  } else {
    gpr_mu_unlock(&g_openssl_mutexes[type]);
  }
}

static unsigned long openssl_thread_id_cb(void) {
  return static_cast<unsigned long>(gpr_thd_currentid());
}
#endif

static void verified_root_cert_free(void* /*parent*/, void* ptr,
                                    CRYPTO_EX_DATA* /*ad*/, int /*index*/,
                                    long /*argl*/, void* /*argp*/) {
  X509_free(static_cast<X509*>(ptr));
}

static void ssl_ctx_ex_data_free(void* /*parent*/, void* ptr,
                                 CRYPTO_EX_DATA* /*ad*/, int /*index*/,
                                 long /*argl*/, void* /*argp*/) {
  delete static_cast<SslCtxExData*>(ptr);
}

static void init_openssl(void) {
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
  OPENSSL_init_ssl(OPENSSL_INIT_NO_ATEXIT, nullptr);
#else
  SSL_library_init();
  SSL_load_error_strings();
  OpenSSL_add_all_algorithms();
#endif
#if OPENSSL_VERSION_NUMBER < 0x10101000L
  if (!CRYPTO_get_locking_callback()) {
    int num_locks = CRYPTO_num_locks();
    GRPC_CHECK_GT(num_locks, 0);
    g_openssl_mutexes = static_cast<gpr_mu*>(
        gpr_malloc(static_cast<size_t>(num_locks) * sizeof(gpr_mu)));
    for (int i = 0; i < num_locks; i++) {
      gpr_mu_init(&g_openssl_mutexes[i]);
    }
    CRYPTO_set_locking_callback(openssl_locking_cb);
    CRYPTO_set_id_callback(openssl_thread_id_cb);
  } else {
    GRPC_TRACE_LOG(tsi, INFO) << "OpenSSL callback has already been set.";
  }
#endif
  g_ssl_ctx_ex_data_index = SSL_CTX_get_ex_new_index(
      0, nullptr, nullptr, nullptr, ssl_ctx_ex_data_free);
  GRPC_CHECK_NE(g_ssl_ctx_ex_data_index, -1);

  g_ssl_ex_verified_root_cert_index = SSL_get_ex_new_index(
      0, nullptr, nullptr, nullptr, verified_root_cert_free);
  GRPC_CHECK_NE(g_ssl_ex_verified_root_cert_index, -1);

  g_ssl_ex_handshaker_index =
      SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
  GRPC_CHECK_NE(g_ssl_ex_handshaker_index, -1);
#if defined(OPENSSL_IS_BORINGSSL)
  g_ssl_cred_ex_local_principal_index = SSL_CREDENTIAL_get_ex_new_index(
      0, nullptr, nullptr, nullptr, local_principal_free);
  GRPC_CHECK_NE(g_ssl_cred_ex_local_principal_index, -1);

  g_ssl_ex_local_principal_index =
      SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, local_principal_free);
  GRPC_CHECK_NE(g_ssl_ex_local_principal_index, -1);
#endif
}
// --- Ssl utils. ---

// TODO(jboeuf): Remove when we are past the debugging phase with this code.
static void ssl_log_where_info(const SSL* ssl, int where, int flag,
                               const char* msg) {
  if ((where & flag) && GRPC_TRACE_FLAG_ENABLED(tsi)) {
    LOG(INFO) << absl::StrFormat("%20.20s - %s  - %s", msg,
                                 SSL_state_string_long(ssl),
                                 SSL_state_string(ssl));
  }
}

// Used for debugging. TODO(jboeuf): Remove when code is mature enough.
static void ssl_info_callback(const SSL* ssl, int where, int ret) {
  if (ret == 0) {
    LOG(ERROR) << "ssl_info_callback: error occurred.\n";
    return;
  }

#if defined(OPENSSL_IS_BORINGSSL)
  // BoringSSL's SSL_get_certificate() only inspects the legacy credential and
  // returns nullptr when credentials are installed via SSL_CTX_add1_credential.
  // Capture the selected credential's precomputed principal before BoringSSL
  // frees the handshake state.
  if ((where & SSL_CB_HANDSHAKE_DONE) && SSL_is_server(ssl)) {
    const SSL_CREDENTIAL* cred = SSL_get0_selected_credential(ssl);
    if (cred != nullptr) {
      const auto* principal =
          static_cast<const std::string*>(SSL_CREDENTIAL_get_ex_data(
              cred, g_ssl_cred_ex_local_principal_index));
      if (principal != nullptr && !principal->empty()) {
        auto* prev = static_cast<std::string*>(
            SSL_get_ex_data(ssl, g_ssl_ex_local_principal_index));
        delete prev;
        SSL_set_ex_data(const_cast<SSL*>(ssl), g_ssl_ex_local_principal_index,
                        nullptr);
        auto copy = std::make_unique<std::string>(*principal);
        if (SSL_set_ex_data(const_cast<SSL*>(ssl),
                            g_ssl_ex_local_principal_index, copy.get())) {
          static_cast<void>(copy.release());
        }
      }
    }
  }
#endif

  ssl_log_where_info(ssl, where, SSL_CB_LOOP, "LOOP");
  ssl_log_where_info(ssl, where, SSL_CB_HANDSHAKE_START, "HANDSHAKE START");
  ssl_log_where_info(ssl, where, SSL_CB_HANDSHAKE_DONE, "HANDSHAKE DONE");
}

// Returns 1 if name looks like an IP address, 0 otherwise.
// This is a very rough heuristic, and only handles IPv6 in hexadecimal form.
static int looks_like_ip_address(absl::string_view name) {
  size_t dot_count = 0;
  size_t num_size = 0;
  for (size_t i = 0; i < name.size(); ++i) {
    if (name[i] == ':') {
      // IPv6 Address in hexadecimal form, : is not allowed in DNS names.
      return 1;
    }
    if (name[i] >= '0' && name[i] <= '9') {
      if (num_size > 3) return 0;
      num_size++;
    } else if (name[i] == '.') {
      if (dot_count > 3 || num_size == 0) return 0;
      dot_count++;
      num_size = 0;
    } else {
      return 0;
    }
  }
  if (dot_count < 3 || num_size == 0) return 0;
  return 1;
}

// Gets the subject CN from an X509 cert.
static tsi_result ssl_get_x509_common_name(X509* cert, unsigned char** utf8,
                                           size_t* utf8_size) {
  int common_name_index = -1;
  auto* subject_name = X509_get_subject_name(cert);
  int utf8_returned_size = 0;
  if (subject_name == nullptr) {
    VLOG(2) << "Could not get subject name from certificate.";
    return TSI_NOT_FOUND;
  }
  common_name_index =
      X509_NAME_get_index_by_NID(subject_name, NID_commonName, -1);
  if (common_name_index == -1) {
    VLOG(2) << "Could not get common name of subject from certificate.";
    return TSI_NOT_FOUND;
  }
  auto* common_name_entry =
      X509_NAME_get_entry(subject_name, common_name_index);
  if (common_name_entry == nullptr) {
    LOG(ERROR) << "Could not get common name entry from certificate.";
    return TSI_INTERNAL_ERROR;
  }
  auto* common_name_asn1 = X509_NAME_ENTRY_get_data(common_name_entry);
  if (common_name_asn1 == nullptr) {
    LOG(ERROR) << "Could not get common name entry asn1 from certificate.";
    return TSI_INTERNAL_ERROR;
  }
  utf8_returned_size = ASN1_STRING_to_UTF8(utf8, common_name_asn1);
  if (utf8_returned_size < 0) {
    LOG(ERROR) << "Could not extract utf8 from asn1 string.";
    return TSI_OUT_OF_RESOURCES;
  }
  *utf8_size = static_cast<size_t>(utf8_returned_size);
  return TSI_OK;
}

// Gets the subject CN of an X509 cert as a tsi_peer_property.
static tsi_result peer_property_from_x509_common_name(
    X509* cert, tsi_peer_property* property) {
  unsigned char* common_name;
  size_t common_name_size;
  tsi_result result =
      ssl_get_x509_common_name(cert, &common_name, &common_name_size);
  if (result != TSI_OK) {
    if (result == TSI_NOT_FOUND) {
      common_name = nullptr;
      common_name_size = 0;
    } else {
      return result;
    }
  }
  result = tsi_construct_string_peer_property(
      TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY,
      common_name == nullptr ? "" : reinterpret_cast<const char*>(common_name),
      common_name_size, property);
  OPENSSL_free(common_name);
  return result;
}

// Gets the subject of an X509 cert as a tsi_peer_property.
static tsi_result peer_property_from_x509_subject(X509* cert,
                                                  tsi_peer_property* property,
                                                  bool is_verified_root_cert) {
  absl::StatusOr<std::string> subject = tsi::X509SubjectRfc2253(cert);
  if (!subject.ok()) {
    LOG(ERROR) << "Could not get subject from certificate: "
               << subject.status();
    return TSI_INTERNAL_ERROR;
  }
  return tsi_construct_string_peer_property(
      is_verified_root_cert ? TSI_X509_VERIFIED_ROOT_CERT_SUBECT_PEER_PROPERTY
                            : TSI_X509_SUBJECT_PEER_PROPERTY,
      subject->data(), subject->size(), property);
}

// Gets the X509 cert in PEM format as a tsi_peer_property.
static tsi_result add_pem_certificate(X509* cert, tsi_peer_property* property) {
  BIO* bio = BIO_new(BIO_s_mem());
  if (!PEM_write_bio_X509(bio, cert)) {
    BIO_free(bio);
    return TSI_INTERNAL_ERROR;
  }
  char* contents;
  long len = BIO_get_mem_data(bio, &contents);
  if (len <= 0) {
    BIO_free(bio);
    return TSI_INTERNAL_ERROR;
  }
  tsi_result result = tsi_construct_string_peer_property(
      TSI_X509_PEM_CERT_PROPERTY, contents, static_cast<size_t>(len), property);
  BIO_free(bio);
  return result;
}

// Gets the subject SANs from an X509 cert as a tsi_peer_property.
static tsi_result add_subject_alt_names_properties_to_peer(
    tsi_peer* peer, GENERAL_NAMES* subject_alt_names,
    size_t subject_alt_name_count, int* current_insert_index) {
  size_t i;
  tsi_result result = TSI_OK;

  for (i = 0; i < subject_alt_name_count; i++) {
    GENERAL_NAME* subject_alt_name =
        sk_GENERAL_NAME_value(subject_alt_names, TSI_SIZE_AS_SIZE(i));
    if (subject_alt_name->type == GEN_DNS ||
        subject_alt_name->type == GEN_EMAIL ||
        subject_alt_name->type == GEN_URI) {
      unsigned char* name = nullptr;
      int name_size;
      std::string property_name;
      if (subject_alt_name->type == GEN_DNS) {
        name_size = ASN1_STRING_to_UTF8(&name, subject_alt_name->d.dNSName);
        property_name = TSI_X509_DNS_PEER_PROPERTY;
      } else if (subject_alt_name->type == GEN_EMAIL) {
        name_size = ASN1_STRING_to_UTF8(&name, subject_alt_name->d.rfc822Name);
        property_name = TSI_X509_EMAIL_PEER_PROPERTY;
      } else {
        name_size = ASN1_STRING_to_UTF8(
            &name, subject_alt_name->d.uniformResourceIdentifier);
        property_name = TSI_X509_URI_PEER_PROPERTY;
      }
      if (name_size < 0) {
        LOG(ERROR) << "Could not get utf8 from asn1 string.";
        result = TSI_INTERNAL_ERROR;
        break;
      }
      result = tsi_construct_string_peer_property(
          TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY,
          reinterpret_cast<const char*>(name), static_cast<size_t>(name_size),
          &peer->properties[(*current_insert_index)++]);
      if (result != TSI_OK) {
        OPENSSL_free(name);
        break;
      }
      result = tsi_construct_string_peer_property(
          property_name.c_str(), reinterpret_cast<const char*>(name),
          static_cast<size_t>(name_size),
          &peer->properties[(*current_insert_index)++]);
      OPENSSL_free(name);
    } else if (subject_alt_name->type == GEN_IPADD) {
      char ntop_buf[INET6_ADDRSTRLEN];
      int af;

#if OPENSSL_VERSION_NUMBER >= 0x10100000L
      if (ASN1_STRING_length(subject_alt_name->d.iPAddress) == 4) {
        af = AF_INET;
      } else if (ASN1_STRING_length(subject_alt_name->d.iPAddress) == 16) {
        af = AF_INET6;
#else
      if (subject_alt_name->d.iPAddress->length == 4) {
        af = AF_INET;
      } else if (subject_alt_name->d.iPAddress->length == 16) {
        af = AF_INET6;
#endif
      } else {
        LOG(ERROR) << "SAN IP Address contained invalid IP";
        result = TSI_INTERNAL_ERROR;
        break;
      }
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
      const char* name =
          inet_ntop(af, ASN1_STRING_get0_data(subject_alt_name->d.iPAddress),
                    ntop_buf, INET6_ADDRSTRLEN);
#else
      const char* name = inet_ntop(af, subject_alt_name->d.iPAddress->data,
                                   ntop_buf, INET6_ADDRSTRLEN);
#endif
      if (name == nullptr) {
        LOG(ERROR) << "Could not get IP string from asn1 octet.";
        result = TSI_INTERNAL_ERROR;
        break;
      }

      result = tsi_construct_string_peer_property_from_cstring(
          TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY, name,
          &peer->properties[(*current_insert_index)++]);
      if (result != TSI_OK) break;
      result = tsi_construct_string_peer_property_from_cstring(
          TSI_X509_IP_PEER_PROPERTY, name,
          &peer->properties[(*current_insert_index)++]);
    } else {
      result = tsi_construct_string_peer_property_from_cstring(
          TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY, "other types of SAN",
          &peer->properties[(*current_insert_index)++]);
    }
    if (result != TSI_OK) break;
  }
  return result;
}

// Gets information about the peer's X509 cert as a tsi_peer object.
static tsi_result peer_from_x509(X509* cert, int include_certificate_type,
                                 tsi_peer* peer) {
  // TODO(jboeuf): Maybe add more properties.
  GENERAL_NAMES* subject_alt_names = static_cast<GENERAL_NAMES*>(
      X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr));
  int subject_alt_name_count =
      (subject_alt_names != nullptr)
          ? static_cast<int>(sk_GENERAL_NAME_num(subject_alt_names))
          : 0;
  size_t property_count;
  tsi_result result;
  GRPC_CHECK_GE(subject_alt_name_count, 0);
  property_count = (include_certificate_type ? size_t{1} : 0) +
                   3 /* subject, common name, certificate */ +
                   static_cast<size_t>(subject_alt_name_count);
  for (int i = 0; i < subject_alt_name_count; i++) {
    GENERAL_NAME* subject_alt_name =
        sk_GENERAL_NAME_value(subject_alt_names, TSI_SIZE_AS_SIZE(i));
    // TODO(zhenlian): Clean up tsi_peer to avoid duplicate entries.
    // URI, DNS, email and ip address SAN fields are plumbed to tsi_peer, in
    // addition to all SAN fields (results in duplicate values). This code
    // snippet updates property_count accordingly.
    if (subject_alt_name->type == GEN_URI ||
        subject_alt_name->type == GEN_DNS ||
        subject_alt_name->type == GEN_EMAIL ||
        subject_alt_name->type == GEN_IPADD) {
      property_count += 1;
    }
  }
  result = tsi_construct_peer(property_count, peer);
  if (result != TSI_OK) return result;
  int current_insert_index = 0;
  do {
    if (include_certificate_type) {
      result = tsi_construct_string_peer_property_from_cstring(
          TSI_CERTIFICATE_TYPE_PEER_PROPERTY, TSI_X509_CERTIFICATE_TYPE,
          &peer->properties[current_insert_index++]);
      if (result != TSI_OK) break;
    }

    result = peer_property_from_x509_subject(
        cert, &peer->properties[current_insert_index++],
        /*is_verified_root_cert=*/false);
    if (result != TSI_OK) break;

    result = peer_property_from_x509_common_name(
        cert, &peer->properties[current_insert_index++]);
    if (result != TSI_OK) break;

    result =
        add_pem_certificate(cert, &peer->properties[current_insert_index++]);
    if (result != TSI_OK) break;

    if (subject_alt_name_count != 0) {
      result = add_subject_alt_names_properties_to_peer(
          peer, subject_alt_names, static_cast<size_t>(subject_alt_name_count),
          &current_insert_index);
      if (result != TSI_OK) break;
    }
  } while (false);

  if (subject_alt_names != nullptr) {
    sk_GENERAL_NAME_pop_free(subject_alt_names, GENERAL_NAME_free);
  }
  if (result != TSI_OK) {
    tsi_peer_destruct(peer);
  } else {
    GRPC_CHECK((int)peer->property_count == current_insert_index);
  }
  return result;
}

#if defined(OPENSSL_IS_BORINGSSL)
static tsi_result ssl_ctx_add_boringssl_credential(
    SSL_CTX* context, const grpc_core::PemKeyCertPair* key_cert_pair,
    const std::vector<grpc_tls_signature_algorithm>& signature_algorithms) {
  if (key_cert_pair->cert_chain().empty()) {
    LOG(ERROR) << "The cert chain is empty.";
    return TSI_INVALID_ARGUMENT;
  }
  GRPC_CHECK_LE(key_cert_pair->cert_chain().size(),
                static_cast<size_t>(INT_MAX));
  bssl::UniquePtr<BIO> pem(
      BIO_new_mem_buf(key_cert_pair->cert_chain().data(),
                      static_cast<int>(key_cert_pair->cert_chain().size())));
  if (pem == nullptr) return TSI_OUT_OF_RESOURCES;
  std::vector<bssl::UniquePtr<CRYPTO_BUFFER>> raw_cert_chain;
  uint8_t* cert_data = nullptr;
  long cert_len = 0;
  while (PEM_bytes_read_bio(&cert_data, &cert_len, nullptr, PEM_STRING_X509,
                            pem.get(), nullptr, nullptr)) {
    raw_cert_chain.push_back(bssl::UniquePtr<CRYPTO_BUFFER>(
        CRYPTO_BUFFER_new(cert_data, cert_len, nullptr)));
    OPENSSL_free(cert_data);
  }
  if (raw_cert_chain.empty()) {
    LOG(ERROR) << "Invalid cert chain file.";
    return TSI_INVALID_ARGUMENT;
  }
  std::vector<CRYPTO_BUFFER*> cert_chain;
  cert_chain.reserve(raw_cert_chain.size());
  for (const auto& raw_cert : raw_cert_chain) {
    cert_chain.push_back(raw_cert.get());
  }

  bssl::UniquePtr<SSL_CREDENTIAL> cred(SSL_CREDENTIAL_new_x509());
  if (cred == nullptr) return TSI_OUT_OF_RESOURCES;
  if (!SSL_CREDENTIAL_set1_cert_chain(cred.get(), cert_chain.data(),
                                      cert_chain.size())) {
    LOG(ERROR) << "Failed to set cert chain on credential.";
    return TSI_INVALID_ARGUMENT;
  }

  tsi_result result = grpc_core::Match(
      key_cert_pair->private_key(),
      [&](const std::string& pem_key) {
        GRPC_CHECK_LE(pem_key.size(), static_cast<size_t>(INT_MAX));
        bssl::UniquePtr<BIO> bio_key(
            BIO_new_mem_buf(pem_key.data(), static_cast<int>(pem_key.size())));
        if (bio_key == nullptr) return TSI_OUT_OF_RESOURCES;
        bssl::UniquePtr<EVP_PKEY> pkey(PEM_read_bio_PrivateKey(
            bio_key.get(), nullptr, nullptr, const_cast<char*>("")));
        if (pkey == nullptr) {
          LOG(ERROR) << "Invalid private key.";
          return TSI_INVALID_ARGUMENT;
        }
        if (!SSL_CREDENTIAL_set1_private_key(cred.get(), pkey.get())) {
          LOG(ERROR) << "Failed to set private key on credential.";
          return TSI_INVALID_ARGUMENT;
        }
        return TSI_OK;
      },
      [&](const std::shared_ptr<grpc_core::PrivateKeySigner>& key_signer) {
        if (key_signer != nullptr) {
          if (!SSL_CREDENTIAL_set_private_key_method(
                  cred.get(), &TlsOffloadPrivateKeyMethod)) {
            LOG(ERROR) << "Failed to set private key method on credential.";
            return TSI_INVALID_ARGUMENT;
          }
        }
        return TSI_OK;
      });
  if (result != TSI_OK) return result;

  absl::StatusOr<std::vector<uint16_t>> sigalgs =
      GetVerifySignatureAlgorithmIds(signature_algorithms);
  if (!sigalgs.ok()) {
    LOG(ERROR) << "Failed to convert signature algorithms to BoringSSL IDs: "
               << sigalgs.status();
    return TSI_INVALID_ARGUMENT;
  }
  if (!SSL_CREDENTIAL_set1_signing_algorithm_prefs(cred.get(), sigalgs->data(),
                                                   sigalgs->size())) {
    LOG(ERROR) << "Failed to set signing algorithm preferences on credential.";
    return TSI_INVALID_ARGUMENT;
  }

  bssl::UniquePtr<X509> leaf_cert(
      X509_parse_from_buffer(raw_cert_chain[0].get()));
  if (leaf_cert != nullptr) {
    absl::StatusOr<std::string> principal = tsi::X509Principal(leaf_cert.get());
    if (principal.ok() && !principal->empty()) {
      auto principal_ptr = std::make_unique<std::string>(*std::move(principal));
      if (SSL_CREDENTIAL_set_ex_data(cred.get(),
                                     g_ssl_cred_ex_local_principal_index,
                                     principal_ptr.get())) {
        static_cast<void>(principal_ptr.release());
      }
    } else if (!principal.ok()) {
      LOG(ERROR) << "Could not get principal of local certificate: "
                 << principal.status();
    }
  }

  if (!SSL_CTX_add1_credential(context, cred.get())) {
    LOG(ERROR) << "Failed to add credential to SSL_CTX.";
    return TSI_INVALID_ARGUMENT;
  }
  return TSI_OK;
}
#else  // !defined(OPENSSL_IS_BORINGSSL)

#if !defined(OPENSSL_NO_ENGINE)
static tsi_result parse_engine_private_key(const char* pem_key,
                                           EVP_PKEY** out_key) {
  tsi_result result = TSI_OK;
  EVP_PKEY* private_key = nullptr;
  ENGINE* engine = nullptr;
  char* engine_name = nullptr;
  // Parse key which is in following format engine:<engine_id>:<key_id>
  do {
    char* engine_start = (char*)pem_key + strlen(kSslEnginePrefix);
    char* engine_end = (char*)strchr(engine_start, ':');
    if (engine_end == nullptr) {
      result = TSI_INVALID_ARGUMENT;
      break;
    }
    char* key_id = engine_end + 1;
    int engine_name_length = engine_end - engine_start;
    if (engine_name_length == 0) {
      result = TSI_INVALID_ARGUMENT;
      break;
    }
    engine_name = static_cast<char*>(gpr_zalloc(engine_name_length + 1));
    memcpy(engine_name, engine_start, engine_name_length);
    VLOG(2) << "ENGINE key: " << engine_name;
    ENGINE_load_dynamic();
    engine = ENGINE_by_id(engine_name);
    if (engine == nullptr) {
      // If not available at ENGINE_DIR, use dynamic to load from
      // current working directory.
      engine = ENGINE_by_id("dynamic");
      if (engine == nullptr) {
        LOG(ERROR) << "Cannot load dynamic engine";
        result = TSI_INVALID_ARGUMENT;
        break;
      }
      if (!ENGINE_ctrl_cmd_string(engine, "ID", engine_name, 0) ||
          !ENGINE_ctrl_cmd_string(engine, "DIR_LOAD", "2", 0) ||
          !ENGINE_ctrl_cmd_string(engine, "DIR_ADD", ".", 0) ||
          !ENGINE_ctrl_cmd_string(engine, "LIST_ADD", "1", 0) ||
          !ENGINE_ctrl_cmd_string(engine, "LOAD", NULL, 0)) {
        LOG(ERROR) << "Cannot find engine";
        result = TSI_INVALID_ARGUMENT;
        break;
      }
    }
    if (!ENGINE_set_default(engine, ENGINE_METHOD_ALL)) {
      LOG(ERROR) << "ENGINE_set_default with ENGINE_METHOD_ALL failed";
      result = TSI_INVALID_ARGUMENT;
      break;
    }
    if (!ENGINE_init(engine)) {
      LOG(ERROR) << "ENGINE_init failed";
      result = TSI_INVALID_ARGUMENT;
      break;
    }
    private_key = ENGINE_load_private_key(engine, key_id, 0, 0);
    if (private_key == nullptr) {
      LOG(ERROR) << "ENGINE_load_private_key failed";
      result = TSI_INVALID_ARGUMENT;
      break;
    }
    *out_key = private_key;
  } while (0);
  if (engine != nullptr) ENGINE_free(engine);
  if (engine_name != nullptr) gpr_free(engine_name);
  return result;
}
#endif  // !defined(OPENSSL_NO_ENGINE)

static tsi_result parse_private_key(const char* pem_key, size_t pem_key_size,
                                    EVP_PKEY** out_key) {
#if !defined(OPENSSL_NO_ENGINE)
  if (strncmp(pem_key, kSslEnginePrefix, strlen(kSslEnginePrefix)) == 0) {
    return parse_engine_private_key(pem_key, out_key);
  }
#endif  // !defined(OPENSSL_NO_ENGINE)
  GRPC_CHECK_LE(pem_key_size, static_cast<size_t>(INT_MAX));
  BIO* pem = BIO_new_mem_buf(pem_key, static_cast<int>(pem_key_size));
  if (pem == nullptr) return TSI_OUT_OF_RESOURCES;
  EVP_PKEY* private_key =
      PEM_read_bio_PrivateKey(pem, nullptr, nullptr, const_cast<char*>(""));
  BIO_free(pem);
  if (private_key == nullptr) {
    return TSI_INVALID_ARGUMENT;
  }
  *out_key = private_key;
  return TSI_OK;
}

static tsi_result ssl_ctx_add_openssl_key_cert_pair(
    SSL_CTX* context, const grpc_core::PemKeyCertPair* key_cert_pair) {
  if (key_cert_pair->cert_chain().empty()) {
    LOG(ERROR) << "The cert chain is empty.";
    return TSI_INVALID_ARGUMENT;
  }
  GRPC_CHECK_LE(key_cert_pair->cert_chain().size(),
                static_cast<size_t>(INT_MAX));
  BIO* pem =
      BIO_new_mem_buf(key_cert_pair->cert_chain().data(),
                      static_cast<int>(key_cert_pair->cert_chain().size()));
  if (pem == nullptr) return TSI_OUT_OF_RESOURCES;

  X509* certificate =
      PEM_read_bio_X509_AUX(pem, nullptr, nullptr, const_cast<char*>(""));
  if (certificate == nullptr) {
    BIO_free(pem);
    LOG(ERROR) << "Invalid cert chain file.";
    return TSI_INVALID_ARGUMENT;
  }

  STACK_OF(X509)* intermediate_chain = sk_X509_new_null();
  if (intermediate_chain == nullptr) {
    X509_free(certificate);
    BIO_free(pem);
    return TSI_OUT_OF_RESOURCES;
  }
  while (true) {
    X509* ca_cert =
        PEM_read_bio_X509(pem, nullptr, nullptr, const_cast<char*>(""));
    if (ca_cert == nullptr) {
      ERR_clear_error();
      break;
    }
    sk_X509_push(intermediate_chain, ca_cert);
  }
  BIO_free(pem);

  EVP_PKEY* pkey = nullptr;
  tsi_result result = grpc_core::Match(
      key_cert_pair->private_key(),
      [&](const std::string& pem_key) {
        return parse_private_key(pem_key.data(), pem_key.length(), &pkey);
      },
      [&](const std::shared_ptr<grpc_core::PrivateKeySigner>&) {
        return TSI_UNIMPLEMENTED;
      });
  if (result != TSI_OK || pkey == nullptr) {
    X509_free(certificate);
    sk_X509_pop_free(intermediate_chain, X509_free);
    if (pkey != nullptr) EVP_PKEY_free(pkey);
    LOG(ERROR) << "Invalid private key.";
    return result != TSI_OK ? result : TSI_INVALID_ARGUMENT;
  }

  // If the override argument is 0, the function fails if a certificate of the
  // same public key type has already been set. If override is non-0, any
  // previously set certificate, private key, and chain of the same type are
  // replaced.
  // So, this will store multiple certs and keys on the same SSL_CTX as long as
  // they have different public key types.
  int ok = SSL_CTX_use_cert_and_key(context, certificate, pkey,
                                    intermediate_chain, /*override=*/0);
  X509_free(certificate);
  sk_X509_pop_free(intermediate_chain, X509_free);
  EVP_PKEY_free(pkey);
  if (!ok) {
    unsigned long err = ERR_peek_last_error();
    if (ERR_GET_LIB(err) == ERR_LIB_SSL &&
        ERR_GET_REASON(err) == SSL_R_NOT_REPLACING_CERTIFICATE) {
      // OpenSSL holds at most one certificate per public key type. Keep the
      // first configured certificate of this type (which BoringSSL would also
      // select, since it evaluates credentials in configuration order) and
      // ignore the rest rather than failing the whole configuration.
      ERR_clear_error();
      LOG(ERROR) << "Ignoring identity certificate: a certificate with the "
                    "same public key type is already configured. OpenSSL "
                    "supports only one certificate per public key type.";
      return TSI_OK;
    }
    LOG(ERROR) << "SSL_CTX_use_cert_and_key failed.";
    return TSI_INVALID_ARGUMENT;
  }
  return TSI_OK;
}
#endif  // !defined(OPENSSL_IS_BORINGSSL)

static tsi_result ssl_ctx_add_key_cert_pair(
    SSL_CTX* context, const grpc_core::PemKeyCertPair* key_cert_pair,
    [[maybe_unused]] const std::vector<grpc_tls_signature_algorithm>&
        signature_algorithms) {
#if defined(OPENSSL_IS_BORINGSSL)
  return ssl_ctx_add_boringssl_credential(context, key_cert_pair,
                                          signature_algorithms);
#else
  return ssl_ctx_add_openssl_key_cert_pair(context, key_cert_pair);
#endif
}

// Loads in-memory PEM verification certs into the SSL context and optionally
// returns the verification cert names (root_names can be NULL).
static tsi_result x509_store_load_certs(X509_STORE* cert_store,
                                        const char* pem_roots,
                                        size_t pem_roots_size,
                                        STACK_OF(X509_NAME) * *root_names) {
  tsi_result result = TSI_OK;
  size_t num_roots = 0;
  X509* root = nullptr;
  X509_NAME* root_name = nullptr;
  BIO* pem;
  GRPC_CHECK_LE(pem_roots_size, static_cast<size_t>(INT_MAX));
  pem = BIO_new_mem_buf(pem_roots, static_cast<int>(pem_roots_size));
  if (cert_store == nullptr) return TSI_INVALID_ARGUMENT;
  if (pem == nullptr) return TSI_OUT_OF_RESOURCES;
  if (root_names != nullptr) {
    *root_names = sk_X509_NAME_new_null();
    if (*root_names == nullptr) return TSI_OUT_OF_RESOURCES;
  }

  while (true) {
    root = PEM_read_bio_X509_AUX(pem, nullptr, nullptr, const_cast<char*>(""));
    if (root == nullptr) {
      ERR_clear_error();
      break;  // We're at the end of stream.
    }
    if (root_names != nullptr) {
      auto* root_subject = X509_get_subject_name(root);
      if (root_subject == nullptr) {
        LOG(ERROR) << "Could not get name from root certificate.";
        result = TSI_INVALID_ARGUMENT;
        break;
      }
      root_name = X509_NAME_dup(const_cast<X509_NAME*>(root_subject));
      if (root_name == nullptr) {
        result = TSI_OUT_OF_RESOURCES;
        break;
      }
      sk_X509_NAME_push(*root_names, root_name);
      root_name = nullptr;
    }
    ERR_clear_error();
    if (!X509_STORE_add_cert(cert_store, root)) {
      unsigned long error = ERR_get_error();
      if (ERR_GET_LIB(error) != ERR_LIB_X509 ||
          ERR_GET_REASON(error) != X509_R_CERT_ALREADY_IN_HASH_TABLE) {
        LOG(ERROR) << "Could not add root certificate to ssl context.";
        result = TSI_INTERNAL_ERROR;
        break;
      }
    }
    X509_free(root);
    num_roots++;
  }
  if (num_roots == 0) {
    LOG(ERROR) << "Could not load any root certificate.";
    result = TSI_INVALID_ARGUMENT;
  }

  if (result != TSI_OK) {
    if (root != nullptr) X509_free(root);
    if (root_names != nullptr) {
      sk_X509_NAME_pop_free(*root_names, X509_NAME_free);
      *root_names = nullptr;
      if (root_name != nullptr) X509_NAME_free(root_name);
    }
  }
  BIO_free(pem);
  return result;
}

static tsi_result ssl_ctx_load_verification_certs(SSL_CTX* context,
                                                  const char* pem_roots,
                                                  size_t pem_roots_size,
                                                  STACK_OF(X509_NAME) *
                                                      *root_name) {
  X509_STORE* cert_store = SSL_CTX_get_cert_store(context);
  X509_STORE_set_flags(cert_store,
                       X509_V_FLAG_PARTIAL_CHAIN | X509_V_FLAG_TRUSTED_FIRST);
  return x509_store_load_certs(cert_store, pem_roots, pem_roots_size,
                               root_name);
}

// Populates the SSL context with a private key and a cert chain, and sets the
// cipher list, the ephemeral ECDH key, and the signature algorithms.
static tsi_result populate_ssl_context(
    SSL_CTX* context, const grpc_core::PemKeyCertPair* key_cert_pair,
    const char* cipher_list,
    const std::vector<grpc_tls_key_exchange_group>& key_exchange_groups,
    const std::vector<grpc_tls_signature_algorithm>& signature_algorithms) {
  tsi_result result = TSI_OK;
  if (key_cert_pair != nullptr) {
    result =
        ssl_ctx_add_key_cert_pair(context, key_cert_pair, signature_algorithms);
    if (result != TSI_OK) {
      return result;
    }
  }
  if ((cipher_list != nullptr) &&
      !SSL_CTX_set_cipher_list(context, cipher_list)) {
    LOG(ERROR) << "Invalid cipher list: " << cipher_list;
    return TSI_INVALID_ARGUMENT;
  }
  result = SetKeyExchangeGroups(context, key_exchange_groups);
  if (result != TSI_OK) {
    return result;
  }
  result = SetSignatureAlgorithms(context, signature_algorithms);
  if (result != TSI_OK) {
    return result;
  }
  return TSI_OK;
}

// Extracts the CN and the SANs from an X509 cert as a peer object.
tsi_result tsi_ssl_extract_x509_subject_names_from_pem_cert(
    const char* pem_cert, tsi_peer* peer) {
  tsi_result result = TSI_OK;
  X509* cert = nullptr;
  BIO* pem;
  pem = BIO_new_mem_buf(pem_cert, static_cast<int>(strlen(pem_cert)));
  if (pem == nullptr) return TSI_OUT_OF_RESOURCES;

  cert = PEM_read_bio_X509(pem, nullptr, nullptr, const_cast<char*>(""));
  if (cert == nullptr) {
    LOG(ERROR) << "Invalid certificate";
    result = TSI_INVALID_ARGUMENT;
  } else {
    result = peer_from_x509(cert, 0, peer);
  }
  if (cert != nullptr) X509_free(cert);
  BIO_free(pem);
  return result;
}

// This callback is invoked when the CRL has been verified and will soft-fail
// errors in verification depending on certain error types.
static int verify_cb(int ok, X509_STORE_CTX* ctx) {
  int cert_error = X509_STORE_CTX_get_error(ctx);
  if (cert_error == X509_V_ERR_UNABLE_TO_GET_CRL) {
    GRPC_TRACE_LOG(tsi, INFO)
        << "Certificate verification failed to find relevant CRL file. "
           "Ignoring error.";
    return 1;
  }
  if (cert_error != 0) {
    LOG(ERROR) << "Certificate verify failed with code " << cert_error;
  }
  return ok;
}

// The verification callback is used for clients that don't really care about
// the server's certificate, but we need to pull it anyway, in case a higher
// layer wants to look at it. In this case the verification may fail, but
// we don't really care.
static int NullVerifyCallback(X509_STORE_CTX* /*ctx*/, void* /*arg*/) {
  return 1;
}

static int RootCertExtractCallback(X509_STORE_CTX* ctx, void* /*arg*/) {
  int ret = 1;
  // Verification was successful. Get the verified chain from the X509_STORE_CTX
  // and put the root on the SSL object so that we have access to it when
  // populating the tsi_peer. On error extracting the root, we return success
  // anyway and proceed with the connection, to preserve the behavior of an
  // older version of this code.
#if OPENSSL_VERSION_NUMBER >= 0x10100000
  STACK_OF(X509)* chain = X509_STORE_CTX_get0_chain(ctx);
#else
  STACK_OF(X509)* chain = X509_STORE_CTX_get_chain(ctx);
#endif
  if (chain == nullptr) {
    return ret;
  }

  // The root cert is the last in the chain
  size_t chain_length = sk_X509_num(chain);
  if (chain_length == 0) {
    return ret;
  }
  X509* root_cert = sk_X509_value(chain, chain_length - 1);
  if (root_cert == nullptr) {
    return ret;
  }

  ERR_clear_error();
  int ssl_index = SSL_get_ex_data_X509_STORE_CTX_idx();
  if (ssl_index < 0) {
    char err_str[256];
    ERR_error_string_n(ERR_get_error(), err_str, sizeof(err_str));
    LOG(ERROR) << "error getting the SSL index from the X509_STORE_CTX: "
               << err_str;
    return ret;
  }
  SSL* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(ctx, ssl_index));
  if (ssl == nullptr) {
    return ret;
  }

  // Free the old root and save the new one. There should not be an old root,
  // but if renegotiation is not disabled (required by RFC9113, Section
  // 9.2.1), it is possible that this callback run multiple times for a single
  // connection. gRPC does not always disable renegotiation. See
  // https://github.com/grpc/grpc/issues/35368
  X509_free(static_cast<X509*>(
      SSL_get_ex_data(ssl, g_ssl_ex_verified_root_cert_index)));
  int success =
      SSL_set_ex_data(ssl, g_ssl_ex_verified_root_cert_index, root_cert);
  if (success == 0) {
    GRPC_TRACE_LOG(tsi, INFO)
        << "Could not set verified root cert in SSL's ex_data";
  } else {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    X509_up_ref(root_cert);
#else
    CRYPTO_add(&root_cert->references, 1, CRYPTO_LOCK_X509);
#endif
  }
  return ret;
}

static grpc_core::experimental::CrlProvider* GetCrlProvider(
    X509_STORE_CTX* ctx) {
  ERR_clear_error();
  int ssl_index = SSL_get_ex_data_X509_STORE_CTX_idx();
  if (ssl_index < 0) {
    char err_str[256];
    ERR_error_string_n(ERR_get_error(), err_str, sizeof(err_str));
    GRPC_TRACE_LOG(tsi, INFO)
        << "error getting the SSL index from the X509_STORE_CTX while looking "
           "up Crl: "
        << err_str;
    return nullptr;
  }
  SSL* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(ctx, ssl_index));
  if (ssl == nullptr) {
    GRPC_TRACE_LOG(tsi, INFO)
        << "error while fetching from CrlProvider. SSL object is null";
    return nullptr;
  }
  const SslCtxExData* ex_data = GetSslCtxExData(SSL_get_SSL_CTX(ssl));
  return ex_data == nullptr ? nullptr : ex_data->crl_provider.get();
}

// If a CRL is returned, the caller is the owner of the CRL and must make sure
// it is freed.
static absl::StatusOr<X509_CRL*> GetCrlFromProvider(
    grpc_core::experimental::CrlProvider* provider, X509* cert) {
  if (provider == nullptr) {
    return absl::InvalidArgumentError("CrlProvider is null.");
  }
  absl::StatusOr<std::string> issuer_name = tsi::IssuerFromCert(cert);
  if (!issuer_name.ok()) {
    GRPC_TRACE_LOG(tsi, INFO) << "Could not get certificate issuer name";
    return absl::InvalidArgumentError(issuer_name.status().message());
  }
  absl::StatusOr<std::string> akid = tsi::AkidFromCertificate(cert);
  std::string akid_to_use;
  if (!akid.ok()) {
    GRPC_TRACE_LOG(tsi, INFO)
        << "Could not get certificate authority key identifier.";
  } else {
    akid_to_use = *akid;
  }

  grpc_core::experimental::CertificateInfoImpl cert_impl(*issuer_name,
                                                         akid_to_use);
  std::shared_ptr<grpc_core::experimental::Crl> internal_crl =
      provider->GetCrl(cert_impl);
  // There wasn't a CRL found in the provider. Returning 0 will end up causing
  // OpenSSL to return X509_V_ERR_UNABLE_TO_GET_CRL. We then catch that error
  // and behave how we want for a missing CRL.
  // It is important to treat missing CRLs and empty CRLs differently.
  if (internal_crl == nullptr) {
    return absl::NotFoundError("Could not find Crl related to certificate.");
  }
  X509_CRL* crl =
      std::static_pointer_cast<grpc_core::experimental::CrlImpl>(internal_crl)
          ->crl();

  return X509_CRL_dup(crl);
}

// Perform the validation checks in RFC5280 6.3.3 to ensure the given CRL is
// valid
// returns true if the Crl is valid, false otherwise
static bool ValidateCrl(X509* cert, X509* issuer, X509_CRL* crl) {
  bool valid = true;
  // RFC5280 6.3.3
  // 6.3.3a we do not support distribution points
  // 6.3.3b verify issuer and scope
  valid = tsi::VerifyCrlCertIssuerNamesMatch(crl, cert);
  if (!valid) {
    VLOG(2) << "CRL and cert issuer names mismatched.";
    return valid;
  }
  valid = tsi::HasCrlSignBit(issuer);
  if (!valid) {
    VLOG(2) << "CRL issuer not allowed to sign CRLs.";
    return valid;
  }
  // 6.3.3c Not supporting deltas
  // 6.3.3d Not supporting reasons masks
  // 6.3.3e Not supporting reasons masks
  // 6.3.3f We only support direct CRLs so these paths are by definition the
  // same.
  // 6.3.3g Verify CRL Signature
  valid = tsi::VerifyCrlSignature(crl, issuer);
  if (!valid) {
    VLOG(2) << "Crl signature check failed.";
  }
  return valid;
}

// Check if a given certificate is revoked
// Returns 1 if the certificate is not revoked, 0 if the certificate is revoked
static int CheckCertRevocation(grpc_core::experimental::CrlProvider* provider,
                               X509* cert, X509* issuer) {
  auto crl = GetCrlFromProvider(provider, cert);
  // Not finding a CRL is a specific behavior. Per RFC5280, not having a CRL to
  // check for a given certificate means that we cannot know for certain if the
  // status is Revoked or Unrevoked and instead is Undetermined. How a user
  // handles an Undetermined CRL is up to them. We use absl::IsNotFound as an
  // analogue for not finding the Crl from the provider, thus the certificate in
  // question is Undetermined.
  if (absl::IsNotFound(crl.status())) {
    // TODO(gtcooke94) knob for undetermined being revoked or unrevoked. By
    // default, unrevoked.
    return 1;
  } else if (!crl.ok()) {
    // This is an unexpected error, return false
    return 0;
  }
  // Validate the crl
  // RFC5280 6.3.3(a-i)
  if (!ValidateCrl(cert, issuer, *crl)) {
    X509_CRL_free(*crl);
    return 0;
  }

  // RFC5280 6.3.3j Actually check revocation
  // Look for serial number of certificate in CRL  X509_REVOKED* rev =
  // nullptr;
  X509_REVOKED* rev;
  if (X509_CRL_get0_by_cert(*crl, &rev, cert)) {
    // cert is revoked
    X509_CRL_free(*crl);
    return 0;
  }
  // The certificate is not revoked
  // RFC5280k - Not supported
  // RFC5280l - Not supported
  X509_CRL_free(*crl);
  return 1;
}

// Checks each certificate in the chain for revocation
// returns 0 if any cert in the chain is revoked, 1 otherwise.
static int CheckChainRevocation(
    X509_STORE_CTX* ctx, grpc_core::experimental::CrlProvider* provider) {
#if OPENSSL_VERSION_NUMBER >= 0x10100000
  STACK_OF(X509)* chain = X509_STORE_CTX_get0_chain(ctx);
#else
  STACK_OF(X509)* chain = X509_STORE_CTX_get_chain(ctx);
#endif
  if (chain == nullptr) {
    return 0;
  }
  // BoringSSL returns a size_t (unsigned), while OpenSSL returns an int
  // (signed). In OpenSSL, a -1 can indicate a problem. By forcing it into a
  // size_t, a -1 return will result in the chain_length being a very large
  // number, so it will still fail this check because that very large number
  // will be >= kMaxChainLength
  size_t chain_length = sk_X509_num(chain);
  if (chain_length > kMaxChainLength || chain_length == 0) {
    return 0;
  }
  // Loop to < chain_length - 1 because the last cert is the trust anchor/root
  // which cannot be revoked
  for (size_t i = 0; i < chain_length - 1; i++) {
    X509* cert = sk_X509_value(chain, i);
    X509* issuer = sk_X509_value(chain, i + 1);
    int ret = CheckCertRevocation(provider, cert, issuer);
    if (ret != 1) {
      return ret;
    }
  }
  return 1;
}

static grpc_core::SpiffeBundleMap* GetSpiffeBundleMap(X509_STORE_CTX* ctx) {
  GRPC_CHECK(ctx != nullptr);
  ERR_clear_error();
  int ssl_index = SSL_get_ex_data_X509_STORE_CTX_idx();
  if (ssl_index < 0) {
    char err_str[256];
    ERR_error_string_n(ERR_get_error(), err_str, sizeof(err_str));
    GRPC_TRACE_LOG(tsi, INFO)
        << "error getting the SSL index from the X509_STORE_CTX while getting "
           "the SPIFFE Bundle Map: "
        << err_str;
    return nullptr;
  }
  SSL* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(ctx, ssl_index));
  if (ssl == nullptr) {
    GRPC_TRACE_LOG(tsi, INFO)
        << "error while fetching SPIFFE Bundle Map. SSL object is null";
    return nullptr;
  }
  const SslCtxExData* ex_data = GetSslCtxExData(SSL_get_SSL_CTX(ssl));
  return ex_data == nullptr ? nullptr : ex_data->spiffe_bundle_map.get();
}

static absl::StatusOr<std::string> GetSpiffeUriFromCert(X509* cert) {
  GRPC_CHECK(cert != nullptr);
  GENERAL_NAMES* subject_alt_names = static_cast<GENERAL_NAMES*>(
      X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr));
  int uri_count = 0;
  absl::StatusOr<std::string> spiffe_uri = absl::InvalidArgumentError(
      "spiffe: no SPIFFE ID found in leaf certificate.");
  if (subject_alt_names != nullptr) {
    size_t subject_alt_name_count = sk_GENERAL_NAME_num(subject_alt_names);
    for (size_t i = 0; i < subject_alt_name_count; i++) {
      GENERAL_NAME* subject_alt_name =
          sk_GENERAL_NAME_value(subject_alt_names, TSI_SIZE_AS_SIZE(i));
      if (subject_alt_name == nullptr) {
        continue;
      }
      if (subject_alt_name->type == GEN_URI) {
        uri_count++;
        if (uri_count > 1) {
          sk_GENERAL_NAME_pop_free(subject_alt_names, GENERAL_NAME_free);
          return absl::InvalidArgumentError(
              "spiffe: more than one SAN URI found while doing SPIFFE "
              "validation. Must "
              "have exactly one URI SAN that is the SPIFFE ID.");
        }
        spiffe_uri = tsi::ParseUriString(subject_alt_name);
      }
    }
  }
  sk_GENERAL_NAME_pop_free(subject_alt_names, GENERAL_NAME_free);
  GRPC_RETURN_IF_ERROR(spiffe_uri.status());
  if (spiffe_uri->empty()) {
    return absl::InvalidArgumentError(
        "spiffe: no URI SAN found in leaf certificate");
  }
  return spiffe_uri;
}

static absl::StatusOr<std::string> SpiffeTrustDomainFromCert(X509* cert) {
  GRPC_CHECK(cert != nullptr);
  auto subject_name = GetSpiffeUriFromCert(cert);
  GRPC_RETURN_IF_ERROR(subject_name.status());
  auto spiffe_id = grpc_core::SpiffeId::FromString(*subject_name);
  GRPC_RETURN_IF_ERROR(spiffe_id.status());
  return std::string(spiffe_id->trust_domain());
}

// Fills ctx's trusted roots with the roots in the SPIFFE Bundle Map that
// are associated with the to-be-verified leaf certificate's trust domain.
// For more detail see
// https://github.com/grpc/proposal/blob/master/A87-mtls-spiffe-support.md
absl::Status ConfigureSpiffeRoots(
    X509_STORE_CTX* ctx, grpc_core::SpiffeBundleMap* spiffe_bundle_map) {
  GRPC_CHECK(ctx != nullptr);
  if (spiffe_bundle_map == nullptr) {
    return absl::InvalidArgumentError(
        "cannot configure spiffe roots with a nullptr spiffe_bundle_map.");
  }
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
  X509* leaf_cert = X509_STORE_CTX_get0_cert(ctx);
#else
  X509* leaf_cert = ctx->cert;
#endif
  if (leaf_cert == nullptr) {
    return absl::InvalidArgumentError(
        "A SPIFFE bundle map was configured but the leaf cert is null");
  }
  absl::StatusOr<std::string> trust_domain =
      SpiffeTrustDomainFromCert(leaf_cert);
  GRPC_RETURN_IF_ERROR(trust_domain.status());
  auto root_stack = spiffe_bundle_map->GetRootStack(*trust_domain);
  GRPC_RETURN_IF_ERROR(root_stack.status());
  if (*root_stack == nullptr) {
    return absl::InvalidArgumentError(
        "spiffe: root stack in the SPIFFE Bundle Map is nullptr.");
  }
// the boringSSL library objective-C used did not have this function defined
#if OPENSSL_VERSION_NUMBER >= 0x10100000L && !defined(OPENSSL_APPLE)
  X509_STORE_CTX_set0_trusted_stack(ctx, *root_stack);
#else
  X509_STORE_CTX_trusted_stack(ctx, *root_stack);
#endif
  return absl::OkStatus();
}

// The custom verification function to set in OpenSSL using
// X509_set_cert_verify_callback. This calls the standard OpenSSL procedure
// (X509_verify_cert), then also extracts the root certificate in the built
// chain and does revocation checks when a user has configured CrlProviders.
// returns 1 on success, indicating a trusted chain to a root of trust was
// found, 0 if a trusted chain could not be built.
static int CustomVerificationFunction(X509_STORE_CTX* ctx, void* arg) {
  GRPC_CHECK(ctx != nullptr);
  grpc_core::SpiffeBundleMap* spiffe_bundle_map = GetSpiffeBundleMap(ctx);
  if (spiffe_bundle_map != nullptr) {
    // If a SPIFFE Bundle Map is configured, we'll use
    // X509_STORE_CTX_set0_trusted_stack to then configure these as the roots
    // for verification.
    absl::Status status = ConfigureSpiffeRoots(ctx, spiffe_bundle_map);
    if (!status.ok()) {
      VLOG(2) << "Failed to configure SPIFFE roots: " << status;
      return -1;
    }
  }
  int ret = X509_verify_cert(ctx);
  if (ret <= 0) {
    VLOG(2) << "Failed to verify cert chain.";
    // Verification failed. We shouldn't expect to have a verified chain, so
    // there is no need to attempt to extract the root cert from it, check
    // for revocation, or check anything else.
    return ret;
  }
  grpc_core::experimental::CrlProvider* provider = GetCrlProvider(ctx);
  if (provider != nullptr) {
    ret = CheckChainRevocation(ctx, provider);
    if (ret <= 0) {
      VLOG(2) << "The chain failed revocation checks.";
      return ret;
    }
  }
  return RootCertExtractCallback(ctx, arg);
}

// Sets the min and max TLS version of |ssl_context| to |min_tls_version|
// and |max_tls_version|, respectively. Calling this method is a no-op when
// using OpenSSL versions < 1.1.
static tsi_result tsi_set_min_and_max_tls_versions(
    SSL_CTX* ssl_context, tsi_tls_version min_tls_version,
    tsi_tls_version max_tls_version) {
  if (ssl_context == nullptr) {
    GRPC_TRACE_LOG(tsi, INFO) << "Invalid nullptr argument to "
                                 "|tsi_set_min_and_max_tls_versions|.";
    return TSI_INVALID_ARGUMENT;
  }
#if OPENSSL_VERSION_NUMBER >= 0x10100000
  // Set the min TLS version of the SSL context if using OpenSSL version
  // >= 1.1.0. This OpenSSL version is required because the
  // |SSL_CTX_set_min_proto_version| and |SSL_CTX_set_max_proto_version| APIs
  // only exist in this version range.
  switch (min_tls_version) {
    case tsi_tls_version::TSI_TLS1_2:
      SSL_CTX_set_min_proto_version(ssl_context, TLS1_2_VERSION);
      break;
#if defined(TLS1_3_VERSION)
    // If the library does not support TLS 1.3 and the caller requests a
    // minimum of TLS 1.3, then return an error because the caller's request
    // cannot be satisfied.
    case tsi_tls_version::TSI_TLS1_3:
      SSL_CTX_set_min_proto_version(ssl_context, TLS1_3_VERSION);
      break;
#endif
    default:
      GRPC_TRACE_LOG(tsi, INFO) << "TLS version is not supported.";
      return TSI_FAILED_PRECONDITION;
  }

  // Set the max TLS version of the SSL context.
  switch (max_tls_version) {
    case tsi_tls_version::TSI_TLS1_2:
      SSL_CTX_set_max_proto_version(ssl_context, TLS1_2_VERSION);
      break;
    case tsi_tls_version::TSI_TLS1_3:
#if defined(TLS1_3_VERSION)
      SSL_CTX_set_max_proto_version(ssl_context, TLS1_3_VERSION);
#else
      // If the library does not support TLS 1.3, then set the max TLS version
      // to TLS 1.2 instead.
      SSL_CTX_set_max_proto_version(ssl_context, TLS1_2_VERSION);
#endif
      break;
    default:
      GRPC_TRACE_LOG(tsi, INFO) << "TLS version is not supported.";
      return TSI_FAILED_PRECONDITION;
  }
#endif
  return TSI_OK;
}

// --- tsi_ssl_root_certs_store methods implementation. ---

tsi_ssl_root_certs_store* tsi_ssl_root_certs_store_create(
    absl::string_view pem_roots) {
  if (pem_roots.empty()) {
    LOG(ERROR) << "The root certificates are empty.";
    return nullptr;
  }
  tsi_ssl_root_certs_store* root_store = static_cast<tsi_ssl_root_certs_store*>(
      gpr_zalloc(sizeof(tsi_ssl_root_certs_store)));
  if (root_store == nullptr) {
    LOG(ERROR) << "Could not allocate buffer for ssl_root_certs_store.";
    return nullptr;
  }
  root_store->store = X509_STORE_new();
  if (root_store->store == nullptr) {
    LOG(ERROR) << "Could not allocate buffer for X509_STORE.";
    gpr_free(root_store);
    return nullptr;
  }
  tsi_result result = x509_store_load_certs(root_store->store, pem_roots.data(),
                                            pem_roots.size(), nullptr);
  if (result != TSI_OK) {
    LOG(ERROR) << "Could not load root certificates.";
    X509_STORE_free(root_store->store);
    gpr_free(root_store);
    return nullptr;
  }
#if OPENSSL_VERSION_NUMBER >= 0x10100000
  X509_VERIFY_PARAM* param = X509_STORE_get0_param(root_store->store);
#else
  X509_VERIFY_PARAM* param = root_store->store->param;
#endif
  X509_VERIFY_PARAM_set_depth(param, kMaxChainLength);
  return root_store;
}

void tsi_ssl_root_certs_store_destroy(tsi_ssl_root_certs_store* self) {
  if (self == nullptr) return;
  X509_STORE_free(self->store);
  gpr_free(self);
}

// --- tsi_ssl_session_cache methods implementation. ---

tsi_ssl_session_cache* tsi_ssl_session_cache_create_lru(size_t capacity) {
  // Pointer will be dereferenced by unref call.
  return tsi::SslSessionLRUCache::Create(capacity).release()->c_ptr();
}

void tsi_ssl_session_cache_ref(tsi_ssl_session_cache* cache) {
  // Pointer will be dereferenced by unref call.
  tsi::SslSessionLRUCache::FromC(cache)->Ref().release();
}

void tsi_ssl_session_cache_unref(tsi_ssl_session_cache* cache) {
  tsi::SslSessionLRUCache::FromC(cache)->Unref();
}

// --- tsi_frame_protector methods implementation. ---

static tsi_result ssl_protector_protect(tsi_frame_protector* self,
                                        const unsigned char* unprotected_bytes,
                                        size_t* unprotected_bytes_size,
                                        unsigned char* protected_output_frames,
                                        size_t* protected_output_frames_size) {
  tsi_ssl_frame_protector* impl =
      reinterpret_cast<tsi_ssl_frame_protector*>(self);
  gpr_mu_lock(&impl->mu);
  tsi_result result = tsi::SslProtectorProtect(
      unprotected_bytes, impl->buffer_size, impl->buffer_offset, impl->buffer,
      impl->ssl, impl->network_io, unprotected_bytes_size,
      protected_output_frames, protected_output_frames_size);
  gpr_mu_unlock(&impl->mu);
  return result;
}

static tsi_result ssl_protector_protect_flush(
    tsi_frame_protector* self, unsigned char* protected_output_frames,
    size_t* protected_output_frames_size, size_t* still_pending_size) {
  tsi_ssl_frame_protector* impl =
      reinterpret_cast<tsi_ssl_frame_protector*>(self);
  gpr_mu_lock(&impl->mu);
  tsi_result result = tsi::SslProtectorProtectFlush(
      impl->buffer_offset, impl->buffer, impl->ssl, impl->network_io,
      protected_output_frames, protected_output_frames_size,
      still_pending_size);
  gpr_mu_unlock(&impl->mu);
  return result;
}

static tsi_result ssl_protector_unprotect(
    tsi_frame_protector* self, const unsigned char* protected_frames_bytes,
    size_t* protected_frames_bytes_size, unsigned char* unprotected_bytes,
    size_t* unprotected_bytes_size) {
  tsi_ssl_frame_protector* impl =
      reinterpret_cast<tsi_ssl_frame_protector*>(self);
  gpr_mu_lock(&impl->mu);
  tsi_result result = tsi::SslProtectorUnprotect(
      protected_frames_bytes, impl->ssl, impl->network_io,
      protected_frames_bytes_size, unprotected_bytes, unprotected_bytes_size);
  gpr_mu_unlock(&impl->mu);
  return result;
}

static void ssl_protector_destroy(tsi_frame_protector* self) {
  tsi_ssl_frame_protector* impl =
      reinterpret_cast<tsi_ssl_frame_protector*>(self);
  if (impl->buffer != nullptr) gpr_free(impl->buffer);
  if (impl->ssl != nullptr) SSL_free(impl->ssl);
  if (impl->network_io != nullptr) BIO_free(impl->network_io);
  gpr_mu_destroy(&impl->mu);
  gpr_free(self);
}

static const tsi_frame_protector_vtable frame_protector_vtable = {
    ssl_protector_protect,
    ssl_protector_protect_flush,
    ssl_protector_unprotect,
    ssl_protector_destroy,
};

// --- tsi_server_handshaker_factory methods implementation. ---

static void tsi_ssl_handshaker_factory_destroy(
    tsi_ssl_handshaker_factory* factory) {
  if (factory == nullptr) return;

  if (factory->vtable != nullptr && factory->vtable->destroy != nullptr) {
    factory->vtable->destroy(factory);
  }
  // Note, we don't free(self) here because this object is always directly
  // embedded in another object. If tsi_ssl_handshaker_factory_init allocates
  // any memory, it should be free'd here.
}

static tsi_ssl_handshaker_factory* tsi_ssl_handshaker_factory_ref(
    tsi_ssl_handshaker_factory* factory) {
  if (factory == nullptr) return nullptr;
  gpr_refn(&factory->refcount, 1);
  return factory;
}

static void tsi_ssl_handshaker_factory_unref(
    tsi_ssl_handshaker_factory* factory) {
  if (factory == nullptr) return;

  if (gpr_unref(&factory->refcount)) {
    tsi_ssl_handshaker_factory_destroy(factory);
  }
}

static tsi_ssl_handshaker_factory_vtable handshaker_factory_vtable = {nullptr};

// Initializes a tsi_ssl_handshaker_factory object. Caller is responsible for
// allocating memory for the factory.
static void tsi_ssl_handshaker_factory_init(
    tsi_ssl_handshaker_factory* factory) {
  GRPC_CHECK_NE(factory, nullptr);

  factory->vtable = &handshaker_factory_vtable;
  gpr_ref_init(&factory->refcount, 1);
}

// Gets the X509 cert chain in PEM format as a tsi_peer_property.
tsi_result tsi_ssl_get_cert_chain_contents(STACK_OF(X509) * peer_chain,
                                           tsi_peer_property* property) {
  BIO* bio = BIO_new(BIO_s_mem());
  const auto peer_chain_len = sk_X509_num(peer_chain);
  for (auto i = decltype(peer_chain_len){0}; i < peer_chain_len; i++) {
    if (!PEM_write_bio_X509(bio, sk_X509_value(peer_chain, i))) {
      BIO_free(bio);
      return TSI_INTERNAL_ERROR;
    }
  }
  char* contents;
  long len = BIO_get_mem_data(bio, &contents);
  if (len <= 0) {
    BIO_free(bio);
    return TSI_INTERNAL_ERROR;
  }
  tsi_result result = tsi_construct_string_peer_property(
      TSI_X509_PEM_CERT_CHAIN_PROPERTY, contents, static_cast<size_t>(len),
      property);
  BIO_free(bio);
  return result;
}

// --- tsi_handshaker_result methods implementation. ---
static tsi_result ssl_handshaker_result_extract_peer(
    const tsi_handshaker_result* self, tsi_peer* peer) {
  tsi_result result = TSI_OK;
  const unsigned char* alpn_selected = nullptr;
  unsigned int alpn_selected_len;
  const tsi_ssl_handshaker_result* impl =
      static_cast<const tsi_ssl_handshaker_result*>(self);
  X509* peer_cert = SSL_get_peer_certificate(impl->ssl);
  if (peer_cert != nullptr) {
    result = peer_from_x509(peer_cert, 1, peer);
    X509_free(peer_cert);
    if (result != TSI_OK) return result;
  }
#if TSI_OPENSSL_ALPN_SUPPORT
  SSL_get0_alpn_selected(impl->ssl, &alpn_selected, &alpn_selected_len);
#endif  // TSI_OPENSSL_ALPN_SUPPORT
  if (alpn_selected == nullptr) {
    // Try npn.
    SSL_get0_next_proto_negotiated(impl->ssl, &alpn_selected,
                                   &alpn_selected_len);
  }
  // When called on the client side, the stack also contains the
  // peer's certificate; When called on the server side,
  // the peer's certificate is not present in the stack
  STACK_OF(X509)* peer_chain = SSL_get_peer_cert_chain(impl->ssl);

  const char* server_name =
      SSL_get_servername(impl->ssl, TLSEXT_NAMETYPE_host_name);
  const char* tls_version = SSL_get_version(impl->ssl);
  X509* verified_root_cert = static_cast<X509*>(
      SSL_get_ex_data(impl->ssl, g_ssl_ex_verified_root_cert_index));
  // Only servers report the principal of their own certificate: it backs
  // AttributeContext.destination.principal in the ext_authz filter, which is
  // populated only for incoming calls.  SSL_get_certificate() returns the leaf
  // actually used on this connection, taking SNI and certificate selection
  // into account; it is owned by the SSL object.
  std::optional<std::string> local_principal;
  if (SSL_is_server(impl->ssl)) {
#if defined(OPENSSL_IS_BORINGSSL)
    const auto* cred_principal = static_cast<const std::string*>(
        SSL_get_ex_data(impl->ssl, g_ssl_ex_local_principal_index));
    if (cred_principal != nullptr && !cred_principal->empty()) {
      local_principal = *cred_principal;
    }
#endif
    if (!local_principal.has_value()) {
      X509* local_cert = SSL_get_certificate(impl->ssl);
      if (local_cert != nullptr) {
        absl::StatusOr<std::string> principal = tsi::X509Principal(local_cert);
        if (principal.ok()) {
          if (!principal->empty()) local_principal = *std::move(principal);
        } else {
          // Not fatal: the handshake has already succeeded, and this property
          // is informational only.
          LOG(ERROR) << "Could not get principal of local certificate: "
                     << principal.status();
        }
      }
    }
  }
  // 1 is for session reused property.
  size_t new_property_count = peer->property_count + 3;
  if (alpn_selected != nullptr) new_property_count++;
  if (peer_chain != nullptr) new_property_count++;
  if (verified_root_cert != nullptr) new_property_count++;
  if (server_name != nullptr) new_property_count++;
  if (tls_version != nullptr) new_property_count++;
  if (local_principal.has_value()) new_property_count++;
  if (!impl->exported_keying_material_label.empty()) new_property_count++;
#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30000000L
  int nid = SSL_get_negotiated_group(impl->ssl);
  const char* negotiated_group_name =
      (nid != NID_undef && nid != 0) ? OBJ_nid2sn(nid) : nullptr;
  if (negotiated_group_name != nullptr) new_property_count++;
#endif
  tsi_peer_property* new_properties = static_cast<tsi_peer_property*>(
      gpr_zalloc(sizeof(*new_properties) * new_property_count));
  for (size_t i = 0; i < peer->property_count; i++) {
    new_properties[i] = peer->properties[i];
  }
  if (peer->properties != nullptr) gpr_free(peer->properties);
  peer->properties = new_properties;
  // Add peer chain if available
  if (peer_chain != nullptr) {
    result = tsi_ssl_get_cert_chain_contents(
        peer_chain, &peer->properties[peer->property_count]);
    if (result == TSI_OK) peer->property_count++;
  }
  if (alpn_selected != nullptr) {
    result = tsi_construct_string_peer_property(
        TSI_SSL_ALPN_SELECTED_PROTOCOL,
        reinterpret_cast<const char*>(alpn_selected), alpn_selected_len,
        &peer->properties[peer->property_count]);
    if (result != TSI_OK) return result;
    peer->property_count++;
  }
  // Add security_level peer property.
  result = tsi_construct_string_peer_property_from_cstring(
      TSI_SECURITY_LEVEL_PEER_PROPERTY,
      tsi_security_level_to_string(TSI_PRIVACY_AND_INTEGRITY),
      &peer->properties[peer->property_count]);
  if (result != TSI_OK) return result;
  peer->property_count++;

  const char* session_reused = SSL_session_reused(impl->ssl) ? "true" : "false";
  result = tsi_construct_string_peer_property_from_cstring(
      TSI_SSL_SESSION_REUSED_PEER_PROPERTY, session_reused,
      &peer->properties[peer->property_count]);
  if (result != TSI_OK) return result;
  peer->property_count++;

  if (server_name != nullptr) {
    result = tsi_construct_string_peer_property_from_cstring(
        TSI_SSL_REQUESTED_SERVER_NAME_PEER_PROPERTY, server_name,
        &peer->properties[peer->property_count]);
    if (result != TSI_OK) return result;
    peer->property_count++;
  }
  if (tls_version != nullptr) {
    result = tsi_construct_string_peer_property_from_cstring(
        TSI_SSL_TLS_VERSION_PEER_PROPERTY, tls_version,
        &peer->properties[peer->property_count]);
    if (result != TSI_OK) return result;
    peer->property_count++;
  }
  if (verified_root_cert != nullptr) {
    result = peer_property_from_x509_subject(
        verified_root_cert, &peer->properties[peer->property_count], true);
    if (result == TSI_OK) {
      peer->property_count++;
    } else {
      // Not fatal: the handshake has already succeeded, and this property is
      // informational only.  Leave the slot unpopulated and carry on.
      VLOG(2) << "Problem extracting subject from verified_root_cert. result: "
              << result;
      result = TSI_OK;
    }
  }
  if (local_principal.has_value()) {
    result = tsi_construct_string_peer_property(
        TSI_X509_LOCAL_PRINCIPAL_PEER_PROPERTY, local_principal->data(),
        local_principal->size(), &peer->properties[peer->property_count]);
    if (result != TSI_OK) return result;
    peer->property_count++;
  }

#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30000000L
  if (negotiated_group_name != nullptr) {
    result = tsi_construct_string_peer_property_from_cstring(
        TSI_SSL_NEGOTIATED_KEY_EXCHANGE_GROUP, negotiated_group_name,
        &peer->properties[peer->property_count]);
    if (result != TSI_OK) return result;
    peer->property_count++;
  }
#endif

  if (!impl->exported_keying_material_label.empty()) {
    size_t ekm_len = impl->exported_keying_material_length;
    result = tsi_construct_allocated_string_peer_property(
        TSI_SSL_EXPORTED_KEYING_MATERIAL, ekm_len,
        &peer->properties[peer->property_count]);
    if (result != TSI_OK) {
      tsi_peer_destruct(peer);
      return result;
    }
    // The exporter context is not part of the public API, so the keying
    // material is derived without one.
    if (SSL_export_keying_material(
            impl->ssl,
            reinterpret_cast<unsigned char*>(
                peer->properties[peer->property_count].value.data),
            ekm_len, impl->exported_keying_material_label.data(),
            impl->exported_keying_material_label.size(), /*context=*/nullptr,
            /*context_len=*/0, /*use_context=*/0) != 1) {
      LOG(ERROR) << "Failed to export keying material.";
      tsi_peer_property_destruct(&peer->properties[peer->property_count]);
      // Callers don't destruct the peer when extraction fails.
      tsi_peer_destruct(peer);
      return TSI_INTERNAL_ERROR;
    }
    peer->property_count++;
  }

  return result;
}

static tsi_result ssl_handshaker_result_get_frame_protector_type(
    const tsi_handshaker_result* /*self*/,
    tsi_frame_protector_type* frame_protector_type) {
  *frame_protector_type = TSI_FRAME_PROTECTOR_NORMAL;
  return TSI_OK;
}

static tsi_result ssl_handshaker_result_create_frame_protector(
    const tsi_handshaker_result* self, size_t* max_output_protected_frame_size,
    tsi_frame_protector** protector) {
  size_t actual_max_output_protected_frame_size =
      TSI_SSL_MAX_PROTECTED_FRAME_SIZE_UPPER_BOUND;
  tsi_ssl_handshaker_result* impl = static_cast<tsi_ssl_handshaker_result*>(
      const_cast<tsi_handshaker_result*>(self));
  tsi_ssl_frame_protector* protector_impl =
      static_cast<tsi_ssl_frame_protector*>(
          gpr_zalloc(sizeof(*protector_impl)));

  if (max_output_protected_frame_size != nullptr) {
    if (*max_output_protected_frame_size >
        TSI_SSL_MAX_PROTECTED_FRAME_SIZE_UPPER_BOUND) {
      *max_output_protected_frame_size =
          TSI_SSL_MAX_PROTECTED_FRAME_SIZE_UPPER_BOUND;
    } else if (*max_output_protected_frame_size <
               TSI_SSL_MAX_PROTECTED_FRAME_SIZE_LOWER_BOUND) {
      *max_output_protected_frame_size =
          TSI_SSL_MAX_PROTECTED_FRAME_SIZE_LOWER_BOUND;
    }
    actual_max_output_protected_frame_size = *max_output_protected_frame_size;
  }
  protector_impl->buffer_size =
      actual_max_output_protected_frame_size - TSI_SSL_MAX_PROTECTION_OVERHEAD;
  protector_impl->buffer =
      static_cast<unsigned char*>(gpr_malloc(protector_impl->buffer_size));
  if (protector_impl->buffer == nullptr) {
    LOG(ERROR) << "Could not allocate buffer for tsi_ssl_frame_protector.";
    gpr_free(protector_impl);
    return TSI_INTERNAL_ERROR;
  }

  // Transfer ownership of ssl and network_io to the frame protector.
  protector_impl->ssl = impl->ssl;
  impl->ssl = nullptr;
  protector_impl->network_io = impl->network_io;
  impl->network_io = nullptr;
  gpr_mu_init(&protector_impl->mu);
  protector_impl->base.vtable = &frame_protector_vtable;
  *protector = &protector_impl->base;
  return TSI_OK;
}

static tsi_result ssl_handshaker_result_get_unused_bytes(
    const tsi_handshaker_result* self, const unsigned char** bytes,
    size_t* bytes_size) {
  const tsi_ssl_handshaker_result* impl =
      static_cast<const tsi_ssl_handshaker_result*>(self);
  *bytes_size = impl->unused_bytes_size;
  *bytes = impl->unused_bytes;
  return TSI_OK;
}

static void ssl_handshaker_result_destroy(tsi_handshaker_result* self) {
  tsi_ssl_handshaker_result* impl =
      static_cast<tsi_ssl_handshaker_result*>(self);
  SSL_free(impl->ssl);
  BIO_free(impl->network_io);
  gpr_free(impl->unused_bytes);
  delete impl;
}

static const tsi_handshaker_result_vtable handshaker_result_vtable = {
    ssl_handshaker_result_extract_peer,
    ssl_handshaker_result_get_frame_protector_type,
    nullptr,  // create_zero_copy_grpc_protector
    ssl_handshaker_result_create_frame_protector,
    ssl_handshaker_result_get_unused_bytes,
    ssl_handshaker_result_destroy,
};

static tsi_result ssl_handshaker_result_create(tsi_ssl_handshaker* handshaker,
                                               unsigned char* unused_bytes,
                                               size_t unused_bytes_size)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  if (handshaker == nullptr) return TSI_INVALID_ARGUMENT;
  if (unused_bytes_size > 0 && unused_bytes == nullptr) {
    handshaker->MaybeSetError("invalid argument");
    return TSI_INVALID_ARGUMENT;
  }
  auto* result = new tsi_ssl_handshaker_result();
  result->vtable = &handshaker_result_vtable;
  result->exported_keying_material_label =
      handshaker->exported_keying_material_label;
  result->exported_keying_material_length =
      handshaker->exported_keying_material_length;

  // Transfer ownership of ssl and network_io to the handshaker result.
  result->ssl = handshaker->ssl;
  handshaker->ssl = nullptr;
  // The SSL may now outlive the handshaker: do not leave it pointing to it.
  SSL_set_ex_data(result->ssl, g_ssl_ex_handshaker_index, nullptr);
  result->network_io = handshaker->network_io;
  handshaker->network_io = nullptr;
  // Transfer ownership of |unused_bytes| to the handshaker result.
  result->unused_bytes = unused_bytes;
  result->unused_bytes_size = unused_bytes_size;
  handshaker->handshaker_next_args->handshaker_result = result;
  return TSI_OK;
}

// --- tsi_handshaker methods implementation. ---

static tsi_result ssl_handshaker_get_bytes_to_send_to_peer(
    tsi_ssl_handshaker* impl, unsigned char* bytes, size_t* bytes_size)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  int bytes_read_from_ssl = 0;
  if (bytes == nullptr || bytes_size == nullptr || *bytes_size > INT_MAX) {
    impl->MaybeSetError("invalid argument");
    return TSI_INVALID_ARGUMENT;
  }
  GRPC_CHECK_LE(*bytes_size, static_cast<size_t>(INT_MAX));
  bytes_read_from_ssl =
      BIO_read(impl->network_io, bytes, static_cast<int>(*bytes_size));
  if (bytes_read_from_ssl < 0) {
    *bytes_size = 0;
    if (!BIO_should_retry(impl->network_io)) {
      impl->MaybeSetError("error reading from BIO");
      impl->result = TSI_INTERNAL_ERROR;
      return impl->result;
    } else {
      return TSI_OK;
    }
  }
  *bytes_size = static_cast<size_t>(bytes_read_from_ssl);
  return BIO_pending(impl->network_io) == 0 ? TSI_OK : TSI_INCOMPLETE_DATA;
}

static tsi_result ssl_handshaker_get_result(tsi_ssl_handshaker* impl) {
  if ((impl->result == TSI_HANDSHAKE_IN_PROGRESS) &&
      SSL_is_init_finished(impl->ssl)) {
    impl->result = TSI_OK;
  }
  return impl->result;
}

static SslHandshakeResult ssl_handshaker_do_handshake(tsi_ssl_handshaker* impl)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  if (ssl_handshaker_get_result(impl) != TSI_HANDSHAKE_IN_PROGRESS) {
    impl->result = TSI_OK;
    return {impl->result, SSL_ERROR_NONE, 0};
  } else {
    ERR_clear_error();
    // Get ready to get some bytes from SSL.
    int ssl_result = SSL_do_handshake(impl->ssl);
    ssl_result = SSL_get_error(impl->ssl, ssl_result);
    switch (ssl_result) {
      case SSL_ERROR_WANT_READ:
        if (BIO_pending(impl->network_io) == 0) {
          // We need more data.
          return {TSI_INCOMPLETE_DATA, SSL_ERROR_NONE, 0};
        } else {
          return {TSI_OK, SSL_ERROR_NONE, 0};
        }
      case SSL_ERROR_NONE:
        return {TSI_OK, SSL_ERROR_NONE, 0};
      case SSL_ERROR_WANT_WRITE:
        return {TSI_DRAIN_BUFFER, SSL_ERROR_NONE, 0};
#if defined(OPENSSL_IS_BORINGSSL)
      case SSL_ERROR_WANT_PRIVATE_KEY_OPERATION:
        return {TSI_ASYNC, SSL_ERROR_NONE, 0};
      case SSL_ERROR_PENDING_CERTIFICATE:
        return {TSI_ASYNC, SSL_ERROR_NONE, 0};
#endif
      default: {
        char err_str[512];
        unsigned long err_code = ERR_get_error();
        ERR_error_string_n(err_code, err_str, sizeof(err_str));
        long verify_result = SSL_get_verify_result(impl->ssl);
        std::string verify_result_str;
        // X509_V_ERR_INVALID_CALL will be returned by SSL_get_verify_result if
        // the handshake fails for a reason unrelated to peer certificate
        // verification. To avoid misleading users in this case, we do not
        // append the verify result to the error message. In all of the cases
        // where X509_V_ERR_INVALID_CALL is set during peer certificate
        // verification, a more precise error will be added to the error queue.
        if (verify_result != X509_V_OK &&
            verify_result != X509_V_ERR_INVALID_CALL) {
          const char* verify_err = X509_verify_cert_error_string(verify_result);
          verify_result_str = absl::StrCat(": ", verify_err);
        }
        LOG(INFO) << "Handshake failed with error "
                  << tsi::SslErrorString(ssl_result) << ": " << err_str
                  << verify_result_str;
        std::string signer_error;
#if defined(OPENSSL_IS_BORINGSSL)
        signer_error =
            absl::StrCat(": ", impl->signed_bytes.status().ToString());
#endif
        impl->MaybeSetError(absl::StrCat(tsi::SslErrorString(ssl_result), ": ",
                                         err_str, verify_result_str,
                                         signer_error));
        impl->result = TSI_PROTOCOL_FAILURE;
        return {impl->result, ssl_result, err_code};
      }
    }
  }
}

static SslHandshakeResult ssl_handshaker_process_bytes_from_peer(
    tsi_ssl_handshaker* impl, const unsigned char* bytes, size_t* bytes_size)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  int bytes_written_into_ssl_size = 0;
  if (bytes == nullptr || bytes_size == nullptr || *bytes_size > INT_MAX) {
    impl->MaybeSetError("invalid argument");
    return {TSI_INVALID_ARGUMENT, SSL_ERROR_NONE, 0};
  }
  GRPC_CHECK_LE(*bytes_size, static_cast<size_t>(INT_MAX));
  bytes_written_into_ssl_size =
      BIO_write(impl->network_io, bytes, static_cast<int>(*bytes_size));
  if (bytes_written_into_ssl_size < 0) {
    LOG(ERROR) << "Could not write to memory BIO.";
    impl->MaybeSetError("could not write to memory BIO");
    impl->result = TSI_INTERNAL_ERROR;
    return {impl->result, SSL_ERROR_NONE, 0};
  }
  *bytes_size = static_cast<size_t>(bytes_written_into_ssl_size);
  return ssl_handshaker_do_handshake(impl);
}

static void ssl_handshaker_destroy(tsi_handshaker* self) {
  tsi_ssl_handshaker* impl = static_cast<tsi_ssl_handshaker*>(self);
  impl->Unref();
}

// Removes the bytes remaining in |impl->SSL|'s read BIO and writes them to
// |bytes_remaining|.
static tsi_result ssl_bytes_remaining(tsi_ssl_handshaker* impl,
                                      unsigned char** bytes_remaining,
                                      size_t* bytes_remaining_size)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  if (impl == nullptr) return TSI_INVALID_ARGUMENT;
  if (bytes_remaining == nullptr || bytes_remaining_size == nullptr) {
    impl->MaybeSetError("invalid argument");
    return TSI_INVALID_ARGUMENT;
  }
  // Attempt to read all of the bytes in SSL's read BIO. These bytes should
  // contain application data records that were appended to a handshake record
  // containing the ClientFinished or ServerFinished message.
  size_t bytes_in_ssl = BIO_pending(SSL_get_rbio(impl->ssl));
  if (bytes_in_ssl == 0) return TSI_OK;
  *bytes_remaining = static_cast<uint8_t*>(gpr_malloc(bytes_in_ssl));
  int bytes_read = BIO_read(SSL_get_rbio(impl->ssl), *bytes_remaining,
                            static_cast<int>(bytes_in_ssl));
  // If an unexpected number of bytes were read, return an error status and
  // free all of the bytes that were read.
  if (bytes_read < 0 || static_cast<size_t>(bytes_read) != bytes_in_ssl) {
    LOG(ERROR)
        << "Failed to read the expected number of bytes from SSL object.";
    gpr_free(*bytes_remaining);
    *bytes_remaining = nullptr;
    impl->MaybeSetError(
        "Failed to read the expected number of bytes from SSL object.");
    return TSI_INTERNAL_ERROR;
  }
  *bytes_remaining_size = static_cast<size_t>(bytes_read);
  return TSI_OK;
}

// Write handshake data received from SSL to an unbound output buffer.
// By doing that, we drain SSL bio buffer used to hold handshake data.
// This API needs to be repeatedly called until all handshake data are
// received from SSL.
static tsi_result ssl_handshaker_write_output_buffer(tsi_ssl_handshaker* impl,
                                                     size_t* bytes_written)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  tsi_result status = TSI_OK;
  size_t offset = *bytes_written;
  do {
    size_t to_send_size = impl->outgoing_bytes_buffer_size - offset;
    status = ssl_handshaker_get_bytes_to_send_to_peer(
        impl, impl->outgoing_bytes_buffer + offset, &to_send_size);
    offset += to_send_size;
    if (status == TSI_INCOMPLETE_DATA) {
      impl->outgoing_bytes_buffer_size *= 2;
      impl->outgoing_bytes_buffer = static_cast<unsigned char*>(gpr_realloc(
          impl->outgoing_bytes_buffer, impl->outgoing_bytes_buffer_size));
    }
  } while (status == TSI_INCOMPLETE_DATA);
  *bytes_written = offset;
  return status;
}

static SslHandshakeResult ssl_handshaker_next_impl(tsi_ssl_handshaker* self)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  // If there are received bytes, process them first.
  SslHandshakeResult handshake_result = {TSI_OK, SSL_ERROR_NONE, 0};
  size_t bytes_written = 0;
  if (!self->handshaker_next_args->received_bytes.empty()) {
    size_t received_bytes_size =
        self->handshaker_next_args->received_bytes.size();
    unsigned char* received_bytes =
        self->handshaker_next_args->received_bytes.data();
    unsigned char* remaining_bytes_to_write_to_openssl = received_bytes;
    size_t remaining_bytes_to_write_to_openssl_size = received_bytes_size;
    size_t number_bio_write_attempts = 0;
    while (remaining_bytes_to_write_to_openssl_size > 0 &&
           (handshake_result.tsi_handshake_result == TSI_OK ||
            handshake_result.tsi_handshake_result == TSI_INCOMPLETE_DATA) &&
           number_bio_write_attempts < TSI_SSL_MAX_BIO_WRITE_ATTEMPTS) {
      ++number_bio_write_attempts;
      // Try to write all of the remaining bytes to the BIO.
      size_t bytes_written_to_openssl =
          remaining_bytes_to_write_to_openssl_size;
      handshake_result = ssl_handshaker_process_bytes_from_peer(
          self, remaining_bytes_to_write_to_openssl, &bytes_written_to_openssl);
      // As long as the BIO is full, drive the SSL handshake to consume bytes
      // from the BIO. If the SSL handshake returns any bytes, write them to
      // the peer.
      while (handshake_result.tsi_handshake_result == TSI_DRAIN_BUFFER) {
        tsi_result status =
            ssl_handshaker_write_output_buffer(self, &bytes_written);
        if (status != TSI_OK) {
          return {status, SSL_ERROR_NONE, 0};
        }
        handshake_result = ssl_handshaker_do_handshake(self);
      }
      // Move the pointer to the first byte not yet successfully written to
      // the BIO.
      remaining_bytes_to_write_to_openssl_size -= bytes_written_to_openssl;
      remaining_bytes_to_write_to_openssl += bytes_written_to_openssl;
    }
    // Update the received_bytes in handshaker_next_args.
    if (remaining_bytes_to_write_to_openssl_size > 0) {
      size_t bytes_to_remove =
          self->handshaker_next_args->received_bytes.size() -
          remaining_bytes_to_write_to_openssl_size;
      self->handshaker_next_args->received_bytes.erase(
          self->handshaker_next_args->received_bytes.begin(),
          self->handshaker_next_args->received_bytes.begin() + bytes_to_remove);
    } else {
      self->handshaker_next_args->received_bytes.clear();
    }
#if defined(OPENSSL_IS_BORINGSSL)
  } else if (self->key_signer != nullptr ||
             GetCertificateSelector(self) != nullptr) {
    // After an asynchronous certificate selection offload or private key
    // offload, another call to ssl_handshaker_do_handshake needs to be
    // triggered to continue the SSL handshake.
    handshake_result = ssl_handshaker_do_handshake(self);
#endif
  }

  if (handshake_result.tsi_handshake_result != TSI_OK) {
    return handshake_result;
  }
  // Get bytes to send to the peer, if available.
  tsi_result status = ssl_handshaker_write_output_buffer(self, &bytes_written);
  if (status != TSI_OK) {
    return {status, SSL_ERROR_NONE, 0};
  }
  self->handshaker_next_args->bytes_to_send = self->outgoing_bytes_buffer;
  self->handshaker_next_args->bytes_to_send_size = bytes_written;
  // If handshake completes, create tsi_handshaker_result.
  if (ssl_handshaker_get_result(self) == TSI_HANDSHAKE_IN_PROGRESS) {
    self->handshaker_next_args->handshaker_result = nullptr;
  } else {
    // Any bytes that remain in |impl->ssl|'s read BIO after the handshake is
    // complete must be extracted and set to the unused bytes of the
    // handshaker result. This indicates to the gRPC stack that there are
    // bytes from the peer that must be processed.
    unsigned char* unused_bytes = nullptr;
    size_t unused_bytes_size = 0;
    status = ssl_bytes_remaining(self, &unused_bytes, &unused_bytes_size);
    if (status != TSI_OK) {
      return {status, SSL_ERROR_NONE, 0};
    }
    if (unused_bytes_size >
        self->handshaker_next_args->original_received_bytes_size) {
      LOG(ERROR) << "More unused bytes than received bytes.";
      gpr_free(unused_bytes);
      self->MaybeSetError("More unused bytes than received bytes.");
      return {TSI_INTERNAL_ERROR, SSL_ERROR_NONE, 0};
    }
    status =
        ssl_handshaker_result_create(self, unused_bytes, unused_bytes_size);
    if (status == TSI_OK) {
      // Indicates that the handshake has completed and that a
      // handshaker_result has been created.
      self->handshaker_result_created = true;
      // Output Cipher information
      if (GRPC_TRACE_FLAG_ENABLED(tsi)) {
        tsi_ssl_handshaker_result* result =
            static_cast<tsi_ssl_handshaker_result*>(
                self->handshaker_next_args->handshaker_result);
        auto cipher = SSL_get_current_cipher(result->ssl);
        if (cipher != nullptr) {
          GRPC_TRACE_LOG(tsi, INFO) << absl::StrFormat(
              "SSL Cipher Version: %s Name: %s", SSL_CIPHER_get_version(cipher),
              SSL_CIPHER_get_name(cipher));
        }
      }
    }
    return {status, SSL_ERROR_NONE, 0};
  }
  return {status, SSL_ERROR_NONE, 0};
}

// Wrapper for ssl_handshaker_next_impl() when called from an async callback.
// For example, this would be called from the key signer's callback.
static std::pair<tsi_result, std::optional<HandshakerNextArgs>>
ssl_handshaker_next_async(tsi_ssl_handshaker* self)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  if (self->is_shutdown || !self->handshaker_next_args.has_value()) {
    return {TSI_HANDSHAKE_SHUTDOWN, std::nullopt};
  }
  SslHandshakeResult handshake_result = ssl_handshaker_next_impl(self);
  if (handshake_result.tsi_handshake_result != TSI_ASYNC) {
    self->MaybeRecordTelemetry(handshake_result);
    // We now have a result to return to the caller via the callback.
    std::optional<HandshakerNextArgs> args =
        std::move(self->handshaker_next_args);
    self->handshaker_next_args.reset();
    return {handshake_result.tsi_handshake_result, std::move(args)};
  }
  return {TSI_ASYNC, std::nullopt};
}

// Entry point when the security handshaker calls tsi_handshaker_next().
static tsi_result ssl_handshaker_next(
    tsi_handshaker* self, const unsigned char* received_bytes,
    size_t received_bytes_size, const unsigned char** bytes_to_send,
    size_t* bytes_to_send_size, tsi_handshaker_result** handshaker_result,
    tsi_handshaker_on_next_done_cb cb, void* user_data, std::string* error) {
  // Input sanity check.
  if ((received_bytes_size > 0 && received_bytes == nullptr) ||
      bytes_to_send == nullptr || bytes_to_send_size == nullptr ||
      handshaker_result == nullptr) {
    if (error != nullptr) *error = "invalid argument";
    return TSI_INVALID_ARGUMENT;
  }
  tsi_ssl_handshaker* impl = static_cast<tsi_ssl_handshaker*>(self);
  grpc_core::MutexLock lock(impl->mu);
  if (impl->is_shutdown) {
    if (error != nullptr) *error = "Handshaker shutdown";
    return TSI_HANDSHAKE_SHUTDOWN;
  }
  // Store args in impl->handshaker_next_args.
  impl->handshaker_next_args.emplace();
  if (received_bytes_size > 0) {
    impl->handshaker_next_args->received_bytes.assign(
        received_bytes, received_bytes + received_bytes_size);
  }
  impl->handshaker_next_args->original_received_bytes_size =
      received_bytes_size;
  impl->handshaker_next_args->cb = cb;
  impl->handshaker_next_args->user_data = user_data;
  impl->handshaker_next_args->error_ptr = error;
  // Now do the actual work.
  SslHandshakeResult handshake_result = ssl_handshaker_next_impl(impl);
  // If returning synchronously, propagate output and clear args.
  if (handshake_result.tsi_handshake_result != TSI_ASYNC) {
    *bytes_to_send = impl->handshaker_next_args->bytes_to_send;
    *bytes_to_send_size = impl->handshaker_next_args->bytes_to_send_size;
    *handshaker_result = impl->handshaker_next_args->handshaker_result;
    impl->MaybeRecordTelemetry(handshake_result);
    impl->handshaker_next_args.reset();
  }
  return handshake_result.tsi_handshake_result;
}

static void ssl_handshaker_shutdown(tsi_handshaker* self, bool peer_closed) {
  tsi_ssl_handshaker* impl = static_cast<tsi_ssl_handshaker*>(self);
#if defined(OPENSSL_IS_BORINGSSL)
  std::shared_ptr<grpc_core::PrivateKeySigner> key_signer;
  std::shared_ptr<grpc_core::PrivateKeySigner::AsyncSigningHandle>
      signing_handle;
  std::shared_ptr<AsyncCertificateSelectionHandle> cert_selection_handle;
  std::optional<HandshakerNextArgs> next_args;
#endif  // defined(OPENSSL_IS_BORINGSSL)
  {
    grpc_core::MutexLock lock(impl->mu);
    // Should never happen, if so something is very wrong
    if (impl->ssl == nullptr) return;
    impl->is_shutdown = true;
    impl->MaybeRecordTelemetry({
        /*tsi_result=*/peer_closed ? TSI_CLOSE_NOTIFY : TSI_HANDSHAKE_SHUTDOWN,
        /*ssl_error=*/SSL_ERROR_NONE,
        /*err_code=*/0,
    });
#if defined(OPENSSL_IS_BORINGSSL)
    if (impl->key_signer != nullptr && impl->signing_handle != nullptr) {
      key_signer = std::move(impl->key_signer);
      signing_handle = std::move(impl->signing_handle);
    }
    if (GetCertificateSelector(impl) != nullptr &&
        impl->cert_selection_handle != nullptr) {
      cert_selection_handle = std::move(impl->cert_selection_handle);
    }
    if (impl->handshaker_next_args.has_value()) {
      next_args = std::move(*impl->handshaker_next_args);
      impl->handshaker_next_args.reset();
    }
  }
  // We must not invoke these Cancel functions while holding the mutex because
  // this could lead to a deadlock due to mutexes being acquired in reverse
  // order in different threads. In one thread, the key signer or cert selector
  // plugin may be holding its own mutex while it invokes the on_complete
  // callback, which will then acquire the mutex here.  So we can't also be
  // holding the mutex here while calling the plugin's Cancel method, which may
  // need to acquire its own mutex.
  if (key_signer != nullptr) {
    key_signer->Cancel(signing_handle);
  }
  if (cert_selection_handle != nullptr) {
    reinterpret_cast<tsi_ssl_server_handshaker_factory*>(impl->factory_ref)
        ->certificate_selector->Cancel(cert_selection_handle);
  }
  if (next_args.has_value()) {
    grpc_event_engine::experimental::GetDefaultEventEngine()->Run(
        [args = std::move(*next_args)]() mutable {
          if (args.error_ptr != nullptr) {
            *args.error_ptr = "Handshaker shutdown";
          }
          if (args.cb != nullptr) {
            args.cb(TSI_HANDSHAKE_SHUTDOWN, args.user_data, nullptr, 0,
                    args.handshaker_result);
          }
        });
#endif  // defined(OPENSSL_IS_BORINGSSL)
  }
}

static const tsi_handshaker_vtable handshaker_vtable = {
    nullptr,  // get_bytes_to_send_to_peer -- deprecated
    nullptr,  // process_bytes_from_peer   -- deprecated
    nullptr,  // get_result                -- deprecated
    nullptr,  // extract_peer              -- deprecated
    nullptr,  // create_frame_protector    -- deprecated
    ssl_handshaker_destroy,
    ssl_handshaker_next,
    ssl_handshaker_shutdown,
};

// --- tsi_ssl_handshaker_factory common methods. ---

static void tsi_ssl_handshaker_resume_session(
    SSL* ssl, tsi::SslSessionLRUCache* session_cache) {
  const char* server_name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  if (server_name == nullptr) {
    return;
  }
  tsi::SslSessionPtr session = session_cache->Get(server_name);
  if (session != nullptr) {
    // SSL_set_session internally increments reference counter.
    SSL_set_session(ssl, session.get());
  }
}

static tsi_result create_tsi_ssl_handshaker(
    SSL_CTX* ctx, bool is_client, const char* server_name_indication,
    size_t network_bio_buf_size, size_t ssl_bio_buf_size,
    std::optional<std::string> alpn_preferred_protocol_raw_list,
    std::shared_ptr<grpc_core::PrivateKeySigner> key_signer,
    tsi_ssl_handshaker_factory* factory,
    grpc_core::RefCountedPtr<grpc_core::CollectionScope> collection_scope,
    std::string target, std::string locality, std::string backend_service,
    std::string exported_keying_material_label,
    size_t exported_keying_material_length, tsi_handshaker** handshaker) {
  SSL* ssl = SSL_new(ctx);
  BIO* network_io = nullptr;
  BIO* ssl_io = nullptr;
  *handshaker = nullptr;
  if (ctx == nullptr) {
    LOG(ERROR) << "SSL Context is null. Should never happen.";
    return TSI_INTERNAL_ERROR;
  }
  if (ssl == nullptr) {
    return TSI_OUT_OF_RESOURCES;
  }
  SSL_set_info_callback(ssl, ssl_info_callback);

  if (!BIO_new_bio_pair(&network_io, network_bio_buf_size, &ssl_io,
                        ssl_bio_buf_size)) {
    LOG(ERROR) << "BIO_new_bio_pair failed.";
    SSL_free(ssl);
    return TSI_OUT_OF_RESOURCES;
  }
  SSL_set_bio(ssl, ssl_io, ssl_io);
#if TSI_OPENSSL_ALPN_SUPPORT
  if (alpn_preferred_protocol_raw_list.has_value()) {
    size_t num_preferred_protocols = 0;
    const char** preferred_protocols = ParseAlpnStringIntoArray(
        alpn_preferred_protocol_raw_list.value(), &num_preferred_protocols);
    if (preferred_protocols != nullptr) {
      unsigned char* preferred_protocol_byte_list = nullptr;
      size_t preferred_protocol_byte_list_length = 0;
      tsi_result result = BuildAlpnProtocolNameList(
          preferred_protocols, num_preferred_protocols,
          &preferred_protocol_byte_list, &preferred_protocol_byte_list_length);
      for (size_t i = 0; i < num_preferred_protocols; i++) {
        gpr_free(const_cast<char*>(preferred_protocols[i]));
      }
      gpr_free(preferred_protocols);
      if (result != TSI_OK) {
        LOG(ERROR) << "Building alpn list failed with error "
                   << tsi_result_to_string(result);
        if (preferred_protocol_byte_list != nullptr) {
          gpr_free(preferred_protocol_byte_list);
        }
        return TSI_INTERNAL_ERROR;
      }
      if (is_client) {
        if (SSL_set_alpn_protos(ssl, preferred_protocol_byte_list,
                                static_cast<unsigned int>(
                                    preferred_protocol_byte_list_length))) {
          LOG(ERROR) << "Could not set alpn protocol list to session.";
          gpr_free(preferred_protocol_byte_list);
          return TSI_INTERNAL_ERROR;
        }
        gpr_free(preferred_protocol_byte_list);
      }
    }
  }
#endif  // TSI_OPENSSL_ALPN_SUPPORT
  if (is_client) {
    int ssl_result;
    SSL_set_connect_state(ssl);
    // Skip if the SNI looks like an IP address because IP addressed are not
    // allowed as host names.
    if (server_name_indication != nullptr &&
        !looks_like_ip_address(server_name_indication)) {
      if (!SSL_set_tlsext_host_name(ssl, server_name_indication)) {
        LOG(ERROR) << "Invalid server name indication "
                   << server_name_indication;
        SSL_free(ssl);
        BIO_free(network_io);
        return TSI_INTERNAL_ERROR;
      }
    }
    const SslCtxExData* ex_data = GetSslCtxExData(ctx);
    if (ex_data != nullptr && ex_data->session_cache != nullptr) {
      tsi_ssl_handshaker_resume_session(ssl, ex_data->session_cache.get());
    }
    ERR_clear_error();
    ssl_result = SSL_do_handshake(ssl);
    ssl_result = SSL_get_error(ssl, ssl_result);
    if (ssl_result != SSL_ERROR_WANT_READ) {
      LOG(ERROR)
          << "Unexpected error received from first SSL_do_handshake call: "
          << tsi::SslErrorString(ssl_result);
      SSL_free(ssl);
      BIO_free(network_io);
      return TSI_INTERNAL_ERROR;
    }
  } else {
    SSL_set_accept_state(ssl);
  }

  tsi_ssl_handshaker* impl = new tsi_ssl_handshaker(
      &handshaker_vtable, ssl, network_io,
      tsi_ssl_handshaker_factory_ref(factory), std::move(collection_scope),
      is_client, std::move(key_signer), std::move(target), std::move(locality),
      std::move(backend_service), std::move(exported_keying_material_label),
      exported_keying_material_length);
  *handshaker = impl;

  if (!SSL_set_ex_data(ssl, g_ssl_ex_handshaker_index, impl)) {
    return TSI_INTERNAL_ERROR;
  }

  return TSI_OK;
}

static int select_protocol_list(const unsigned char** out,
                                unsigned char* outlen,
                                const unsigned char* client_list,
                                size_t client_list_len,
                                const unsigned char* server_list,
                                size_t server_list_len) {
  const unsigned char* client_current = client_list;
  while (static_cast<unsigned int>(client_current - client_list) <
         client_list_len) {
    unsigned char client_current_len = *(client_current++);
    const unsigned char* server_current = server_list;
    while ((server_current >= server_list) &&
           static_cast<uintptr_t>(server_current - server_list) <
               server_list_len) {
      unsigned char server_current_len = *(server_current++);
      if ((client_current_len == server_current_len) &&
          !memcmp(client_current, server_current, server_current_len)) {
        *out = server_current;
        *outlen = server_current_len;
        return SSL_TLSEXT_ERR_OK;
      }
      server_current += server_current_len;
    }
    client_current += client_current_len;
  }
  return SSL_TLSEXT_ERR_NOACK;
}

// --- tsi_ssl_client_handshaker_factory methods implementation. ---

tsi_result tsi_ssl_client_handshaker_factory_create_handshaker(
    tsi_ssl_client_handshaker_factory* factory,
    const char* server_name_indication, size_t network_bio_buf_size,
    size_t ssl_bio_buf_size,
    std::optional<std::string> alpn_preferred_protocol_list,
    grpc_core::RefCountedPtr<grpc_core::CollectionScope> collection_scope,
    std::string target, std::string locality, std::string backend_service,
    tsi_handshaker** handshaker) {
  GRPC_TRACE_LOG(tsi, INFO)
      << "Creating SSL handshaker with SNI " << server_name_indication;
  std::shared_ptr<grpc_core::PrivateKeySigner> key_signer;
#if defined(OPENSSL_IS_BORINGSSL)
  key_signer = factory->key_signer;
#endif
  return create_tsi_ssl_handshaker(
      factory->ssl_context, /*is_client=*/true, server_name_indication,
      network_bio_buf_size, ssl_bio_buf_size, alpn_preferred_protocol_list,
      std::move(key_signer), &factory->base, std::move(collection_scope),
      std::move(target), std::move(locality), std::move(backend_service),
      factory->exported_keying_material_label,
      factory->exported_keying_material_length, handshaker);
}

void tsi_ssl_client_handshaker_factory_unref(
    tsi_ssl_client_handshaker_factory* factory) {
  if (factory == nullptr) return;
  tsi_ssl_handshaker_factory_unref(&factory->base);
}

tsi_ssl_client_handshaker_factory* tsi_ssl_client_handshaker_factory_ref(
    tsi_ssl_client_handshaker_factory* client_factory) {
  if (client_factory == nullptr) return nullptr;
  return reinterpret_cast<tsi_ssl_client_handshaker_factory*>(
      tsi_ssl_handshaker_factory_ref(&client_factory->base));
}

static void tsi_ssl_client_handshaker_factory_destroy(
    tsi_ssl_handshaker_factory* factory) {
  if (factory == nullptr) return;
  tsi_ssl_client_handshaker_factory* self =
      reinterpret_cast<tsi_ssl_client_handshaker_factory*>(factory);
  if (self->ssl_context != nullptr) SSL_CTX_free(self->ssl_context);
  if (self->alpn_protocol_list != nullptr) gpr_free(self->alpn_protocol_list);
  delete self;
}

static int client_handshaker_factory_npn_callback(
    SSL* /*ssl*/, unsigned char** out, unsigned char* outlen,
    const unsigned char* in, unsigned int inlen, void* arg) {
  tsi_ssl_client_handshaker_factory* factory =
      static_cast<tsi_ssl_client_handshaker_factory*>(arg);
  return select_protocol_list(const_cast<const unsigned char**>(out), outlen,
                              factory->alpn_protocol_list,
                              factory->alpn_protocol_list_length, in, inlen);
}

// --- tsi_ssl_server_handshaker_factory methods implementation. ---

tsi_result tsi_ssl_server_handshaker_factory_create_handshaker(
    tsi_ssl_server_handshaker_factory* factory, size_t network_bio_buf_size,
    size_t ssl_bio_buf_size,
    grpc_core::RefCountedPtr<grpc_core::CollectionScope> collection_scope,
    tsi_handshaker** handshaker) {
  if (factory->ssl_contexts.empty()) return TSI_INVALID_ARGUMENT;
  // Create the handshaker with the first context. We will switch if needed
  // because of SNI in ssl_server_handshaker_factory_servername_callback.
  // Likewise, we pass the private key signer corresponding to the first
  // context.
  std::shared_ptr<grpc_core::PrivateKeySigner> key_signer;
#if defined(OPENSSL_IS_BORINGSSL)
  key_signer = factory->ssl_contexts[0].key_signer;
#endif
  return create_tsi_ssl_handshaker(
      factory->ssl_contexts[0].ssl_ctx, /*is_client=*/false,
      /*server_name_indication=*/nullptr, network_bio_buf_size,
      ssl_bio_buf_size, std::nullopt, std::move(key_signer), &factory->base,
      std::move(collection_scope), /*target=*/"",
      /*locality=*/"", /*backend_service=*/"",
      factory->exported_keying_material_label,
      factory->exported_keying_material_length, handshaker);
}

void tsi_ssl_server_handshaker_factory_unref(
    tsi_ssl_server_handshaker_factory* factory) {
  if (factory == nullptr) return;
  tsi_ssl_handshaker_factory_unref(&factory->base);
}

static void tsi_ssl_server_handshaker_factory_destroy(
    tsi_ssl_handshaker_factory* factory) {
  if (factory == nullptr) return;
  tsi_ssl_server_handshaker_factory* self =
      reinterpret_cast<tsi_ssl_server_handshaker_factory*>(factory);
  if (self->alpn_protocol_list != nullptr) gpr_free(self->alpn_protocol_list);
  delete self;
}

static int does_entry_match_name(absl::string_view entry,
                                 absl::string_view name) {
  if (entry.empty()) return 0;

  // Take care of '.' terminations.
  if (name.back() == '.') {
    name.remove_suffix(1);
  }
  if (entry.back() == '.') {
    entry.remove_suffix(1);
    if (entry.empty()) return 0;
  }

  if (absl::EqualsIgnoreCase(name, entry)) {
    return 1;  // Perfect match.
  }
  if (entry.front() != '*') return 0;

  // Wildchar subdomain matching.
  if (entry.size() < 3 || entry[1] != '.') {  // At least *.x
    LOG(ERROR) << "Invalid wildchar entry.";
    return 0;
  }
  size_t name_subdomain_pos = name.find('.');
  if (name_subdomain_pos == absl::string_view::npos) return 0;
  if (name_subdomain_pos >= name.size() - 2) return 0;
  absl::string_view name_subdomain =
      name.substr(name_subdomain_pos + 1);  // Starts after the dot.
  entry.remove_prefix(2);                   // Remove *.
  size_t dot = name_subdomain.find('.');
  if (dot == absl::string_view::npos || dot == name_subdomain.size() - 1) {
    LOG(ERROR) << "Invalid toplevel subdomain: " << name_subdomain;
    return 0;
  }
  if (name_subdomain.back() == '.') {
    name_subdomain.remove_suffix(1);
  }
  return !entry.empty() && absl::EqualsIgnoreCase(name_subdomain, entry);
}

static bool ssl_context_matches_servername(const SslContext& ssl_context,
                                           absl::string_view servername) {
  int like_ip = looks_like_ip_address(servername);
  for (const auto& name : ssl_context.subject_names) {
    if (!like_ip && does_entry_match_name(name, servername)) {
      return true;
    } else if (like_ip && servername == name) {
      return true;
    }
  }
  return false;
}

static int ssl_server_handshaker_factory_servername_callback(SSL* ssl,
                                                             int* /*ap*/,
                                                             void* arg)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(&tsi_ssl_handshaker::mu) {
  tsi_ssl_server_handshaker_factory* impl =
      static_cast<tsi_ssl_server_handshaker_factory*>(arg);
  const char* servername = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  if (servername == nullptr || strlen(servername) == 0) {
    return SSL_TLSEXT_ERR_NOACK;
  }
#if defined(OPENSSL_IS_BORINGSSL)
  // The cert selector will handle SNI.
  if (impl->certificate_selector != nullptr) {
    return SSL_TLSEXT_ERR_OK;
  }
#endif

  for (const auto& ssl_context : impl->ssl_contexts) {
    if (ssl_context_matches_servername(ssl_context, servername)) {
      SSL_set_SSL_CTX(ssl, ssl_context.ssl_ctx);
#if defined(OPENSSL_IS_BORINGSSL)
      if (ssl_context.key_signer != nullptr) {
        GetHandshaker(ssl)->key_signer = ssl_context.key_signer;
      }
#endif
      return SSL_TLSEXT_ERR_OK;
    }
  }
  LOG(ERROR) << "No match found for server name: " << servername;
  return SSL_TLSEXT_ERR_NOACK;
}

static int server_handshaker_factory_npn_advertised_callback(
    SSL* /*ssl*/, const unsigned char** out, unsigned int* outlen, void* arg) {
  tsi_ssl_server_handshaker_factory* factory =
      static_cast<tsi_ssl_server_handshaker_factory*>(arg);
  *out = factory->alpn_protocol_list;
  GRPC_CHECK(factory->alpn_protocol_list_length <= UINT_MAX);
  *outlen = static_cast<unsigned int>(factory->alpn_protocol_list_length);
  return SSL_TLSEXT_ERR_OK;
}

/// This callback is called when new \a session is established and ready to
/// be cached. This session can be reused for new connections to similar
/// servers at later point of time.
/// It's intended to be used with SSL_CTX_sess_set_new_cb function.
///
/// It returns 1 if callback takes ownership over \a session and 0
/// otherwise.
static int server_handshaker_factory_new_session_callback(
    SSL* ssl, SSL_SESSION* session) {
  SSL_CTX* ssl_context = SSL_get_SSL_CTX(ssl);
  const SslCtxExData* ex_data = GetSslCtxExData(ssl_context);
  if (ex_data == nullptr || ex_data->session_cache == nullptr) {
    return 0;
  }
  const char* server_name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  if (server_name == nullptr) {
    return 0;
  }
  ex_data->session_cache->Put(server_name, tsi::SslSessionPtr(session));
  // Return 1 to indicate transferred ownership over the given session.
  return 1;
}

#if OPENSSL_VERSION_NUMBER >= 0x10101000 && !defined(LIBRESSL_VERSION_NUMBER)
/// This callback is invoked at client or server when ssl/tls handshakes
/// complete and keylogging is enabled.
static void ssl_keylogging_callback(const SSL* ssl, const char* info) {
  SSL_CTX* ssl_context = SSL_get_SSL_CTX(ssl);
  GRPC_CHECK_NE(ssl_context, nullptr);
  const SslCtxExData* ex_data = GetSslCtxExData(ssl_context);
  if (ex_data == nullptr || ex_data->key_logger == nullptr) return;
  ex_data->key_logger->LogSessionKeys(ssl_context, info);
}
#endif

// --- tsi_ssl_handshaker_factory constructors. ---

static tsi_ssl_handshaker_factory_vtable client_handshaker_factory_vtable = {
    tsi_ssl_client_handshaker_factory_destroy};

tsi_result tsi_create_ssl_client_handshaker_factory(
    const grpc_core::PemKeyCertPair* pem_key_cert_pair,
    const char* pem_root_certs, const char* cipher_suites,
    const char** alpn_protocols, uint16_t num_alpn_protocols,
    tsi_ssl_client_handshaker_factory** factory) {
  tsi_ssl_client_handshaker_options options;
  if (pem_key_cert_pair != nullptr) {
    options.pem_key_cert_pairs =
        grpc_core::PemKeyCertPairList{*pem_key_cert_pair};
  }
  if (pem_root_certs != nullptr) {
    options.root_cert_info =
        std::make_shared<tsi::RootCertInfo>(pem_root_certs);
  }
  options.cipher_suites = cipher_suites;
  options.alpn_protocols = alpn_protocols;
  options.num_alpn_protocols = num_alpn_protocols;
  return tsi_create_ssl_client_handshaker_factory_with_options(&options,
                                                               factory);
}

// Exported keying material is an opt-in feature, so leaving both the label and
// the length unset is valid. If it's requested, then both values must be valid.
static bool exported_keying_material_options_are_valid(const std::string& label,
                                                       size_t length) {
  if (label.empty() && length == 0) return true;
  if (label.empty()) {
    LOG(ERROR) << "Exported keying material label must not be empty.";
    return false;
  }
  if (length == 0) {
    LOG(ERROR) << "Exported keying material length must be greater than 0.";
    return false;
  }
  return true;
}

tsi_result tsi_create_ssl_client_handshaker_factory_with_options(
    const tsi_ssl_client_handshaker_options* options,
    tsi_ssl_client_handshaker_factory** factory) {
  SSL_CTX* ssl_context = nullptr;
  tsi_ssl_client_handshaker_factory* impl = nullptr;
  tsi_result result = TSI_OK;

  gpr_once_init(&g_init_openssl_once, init_openssl);

  if (factory == nullptr) return TSI_INVALID_ARGUMENT;
  *factory = nullptr;
  if (options->root_store == nullptr && options->root_cert_info == nullptr &&
      !options->skip_server_certificate_verification) {
    return TSI_INVALID_ARGUMENT;
  }
  if (!exported_keying_material_options_are_valid(
          options->exported_keying_material_label,
          options->exported_keying_material_length)) {
    return TSI_INVALID_ARGUMENT;
  }

#if OPENSSL_VERSION_NUMBER >= 0x10100000
  ssl_context = SSL_CTX_new(TLS_method());
#else
  ssl_context = SSL_CTX_new(TLSv1_2_method());
#endif
#if OPENSSL_VERSION_NUMBER >= 0x10101000 && !defined(LIBRESSL_VERSION_NUMBER)
  SSL_CTX_set_options(ssl_context, SSL_OP_NO_RENEGOTIATION);
#endif
  if (ssl_context == nullptr) {
    tsi::LogSslErrorStack();
    LOG(ERROR) << "Could not create ssl context.";
    return TSI_INVALID_ARGUMENT;
  }

  result = tsi_set_min_and_max_tls_versions(
      ssl_context, options->min_tls_version, options->max_tls_version);
  if (result != TSI_OK) return result;

  impl = new tsi_ssl_client_handshaker_factory();
  tsi_ssl_handshaker_factory_init(&impl->base);
  impl->base.vtable = &client_handshaker_factory_vtable;
  impl->exported_keying_material_label =
      options->exported_keying_material_label;
  impl->exported_keying_material_length =
      options->exported_keying_material_length;
  impl->ssl_context = ssl_context;
  SslCtxExData ctx_ex_data;
  if (options->session_cache != nullptr) {
    ctx_ex_data.session_cache =
        tsi::SslSessionLRUCache::FromC(options->session_cache)->Ref();
    SSL_CTX_sess_set_new_cb(ssl_context,
                            server_handshaker_factory_new_session_callback);
    SSL_CTX_set_session_cache_mode(ssl_context, SSL_SESS_CACHE_CLIENT);
  }

#if OPENSSL_VERSION_NUMBER >= 0x10101000 && !defined(LIBRESSL_VERSION_NUMBER)
  if (options->key_logger != nullptr) {
    ctx_ex_data.key_logger = options->key_logger->Ref();
    // SSL_CTX_set_keylog_callback is set here to register callback
    // when ssl/tls handshakes complete.
    SSL_CTX_set_keylog_callback(ssl_context, ssl_keylogging_callback);
  }
#endif

  do {
    if (options->pem_key_cert_pairs.empty()) {
      result = populate_ssl_context(
          ssl_context, nullptr, options->cipher_suites,
          options->key_exchange_groups, options->signature_algorithms);
    } else {
      for (const auto& pair : options->pem_key_cert_pairs) {
        result = populate_ssl_context(
            ssl_context, &pair, options->cipher_suites,
            options->key_exchange_groups, options->signature_algorithms);
        if (result != TSI_OK) break;
#if defined(OPENSSL_IS_BORINGSSL)
        grpc_core::Match(
            pair.private_key(), [](const std::string&) {},
            [&](const std::shared_ptr<grpc_core::PrivateKeySigner>&
                    key_signer) {
              // The Handshaker Factory will own a shared copy of the reference
              // passed through the options.
              impl->key_signer = key_signer;
            });
#endif
      }
    }
    if (result != TSI_OK) break;

#if OPENSSL_VERSION_NUMBER >= 0x10100000
    // X509_STORE_up_ref is only available since OpenSSL 1.1.
    if (options->root_store != nullptr) {
      X509_STORE_up_ref(options->root_store->store);
      SSL_CTX_set_cert_store(ssl_context, options->root_store->store);
    }
#endif
    if (options->root_cert_info != nullptr &&
        (OPENSSL_VERSION_NUMBER < 0x10100000 ||
         options->root_store == nullptr)) {
      Match(
          *options->root_cert_info,
          [&](const std::string& pem_root_certs) {
            result = ssl_ctx_load_verification_certs(
                ssl_context, pem_root_certs.c_str(), pem_root_certs.size(),
                nullptr);
          },
          [&](const grpc_core::SpiffeBundleMap& spiffe_bundle_map) {
            X509_STORE* cert_store = SSL_CTX_get_cert_store(ssl_context);
            X509_STORE_set_flags(cert_store, X509_V_FLAG_PARTIAL_CHAIN |
                                                 X509_V_FLAG_TRUSTED_FIRST);
            // Shares ownership of root_cert_info, which holds the map.
            ctx_ex_data.spiffe_bundle_map =
                std::shared_ptr<grpc_core::SpiffeBundleMap>(
                    options->root_cert_info,
                    const_cast<grpc_core::SpiffeBundleMap*>(
                        &spiffe_bundle_map));
          });
      X509_STORE* cert_store = SSL_CTX_get_cert_store(ssl_context);
#if OPENSSL_VERSION_NUMBER >= 0x10100000
      X509_VERIFY_PARAM* param = X509_STORE_get0_param(cert_store);

#else
      X509_VERIFY_PARAM* param = cert_store->param;
#endif

      X509_VERIFY_PARAM_set_depth(param, kMaxChainLength);
      if (result != TSI_OK) {
        LOG(ERROR) << "Cannot load server root certificates.";
        break;
      }
    }

    if (options->num_alpn_protocols != 0) {
      result = BuildAlpnProtocolNameList(
          options->alpn_protocols, options->num_alpn_protocols,
          &impl->alpn_protocol_list, &impl->alpn_protocol_list_length);
      if (result != TSI_OK) {
        LOG(ERROR) << "Building alpn list failed with error "
                   << tsi_result_to_string(result);
        break;
      }
#if TSI_OPENSSL_ALPN_SUPPORT
      GRPC_CHECK(impl->alpn_protocol_list_length < UINT_MAX);
      if (SSL_CTX_set_alpn_protos(
              ssl_context, impl->alpn_protocol_list,
              static_cast<unsigned int>(impl->alpn_protocol_list_length))) {
        LOG(ERROR) << "Could not set alpn protocol list to context.";
        result = TSI_INVALID_ARGUMENT;
        break;
      }
#endif  // TSI_OPENSSL_ALPN_SUPPORT
      SSL_CTX_set_next_proto_select_cb(
          ssl_context, client_handshaker_factory_npn_callback, impl);
    }
  } while (false);
  if (result != TSI_OK) {
    tsi_ssl_handshaker_factory_unref(&impl->base);
    return result;
  }
  SSL_CTX_set_verify(ssl_context, SSL_VERIFY_PEER, nullptr);
  if (options->skip_server_certificate_verification) {
    SSL_CTX_set_cert_verify_callback(ssl_context, NullVerifyCallback, nullptr);
  } else {
    SSL_CTX_set_cert_verify_callback(ssl_context, CustomVerificationFunction,
                                     nullptr);
  }
#if OPENSSL_VERSION_NUMBER >= 0x10100000 && !defined(LIBRESSL_VERSION_NUMBER)
  if (options->crl_provider != nullptr) {
    ctx_ex_data.crl_provider = options->crl_provider;
  } else if (options->crl_directory != nullptr &&
             strcmp(options->crl_directory, "") != 0) {
    X509_STORE* cert_store = SSL_CTX_get_cert_store(ssl_context);
    X509_STORE_set_verify_cb(cert_store, verify_cb);
    if (!X509_STORE_load_locations(cert_store, nullptr,
                                   options->crl_directory)) {
      LOG(ERROR) << "Failed to load CRL File from directory.";
    } else {
      X509_VERIFY_PARAM* param = X509_STORE_get0_param(cert_store);
      X509_VERIFY_PARAM_set_flags(
          param, X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
    }
  }
#endif

  result = AttachSslCtxExData(ssl_context, std::move(ctx_ex_data));
  if (result != TSI_OK) {
    tsi_ssl_handshaker_factory_unref(&impl->base);
    return result;
  }

  *factory = impl;
  return TSI_OK;
}

static tsi_ssl_handshaker_factory_vtable server_handshaker_factory_vtable = {
    tsi_ssl_server_handshaker_factory_destroy};

tsi_result tsi_create_ssl_server_handshaker_factory(
    grpc_core::KeyCertPairsOrSelector key_cert_pairs_or_selector,
    const char* pem_client_root_certs, int force_client_auth,
    const char* cipher_suites, const char** alpn_protocols,
    uint16_t num_alpn_protocols, tsi_ssl_server_handshaker_factory** factory) {
  return tsi_create_ssl_server_handshaker_factory_ex(
      std::move(key_cert_pairs_or_selector), pem_client_root_certs,
      force_client_auth ? TSI_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY
                        : TSI_DONT_REQUEST_CLIENT_CERTIFICATE,
      cipher_suites, alpn_protocols, num_alpn_protocols, factory);
}

tsi_result tsi_create_ssl_server_handshaker_factory_ex(
    grpc_core::KeyCertPairsOrSelector key_cert_pairs_or_selector,
    const char* pem_client_root_certs,
    tsi_client_certificate_request_type client_certificate_request,
    const char* cipher_suites, const char** alpn_protocols,
    uint16_t num_alpn_protocols, tsi_ssl_server_handshaker_factory** factory) {
  tsi_ssl_server_handshaker_options options;
  options.key_cert_pairs_or_selector = std::move(key_cert_pairs_or_selector);
  if (pem_client_root_certs != nullptr) {
    options.root_cert_info =
        std::make_shared<tsi::RootCertInfo>(pem_client_root_certs);
  }
  options.client_certificate_request = client_certificate_request;
  options.cipher_suites = cipher_suites;
  options.alpn_protocols = alpn_protocols;
  options.num_alpn_protocols = num_alpn_protocols;
  return tsi_create_ssl_server_handshaker_factory_with_options(&options,
                                                               factory);
}

static std::string normalize_subject_name(absl::string_view name) {
  if (name.empty()) return "";
  if (name.back() == '.') {
    name.remove_suffix(1);
  }
  return absl::AsciiStrToLower(name);
}

static std::vector<std::string> extract_subject_alt_names_or_cn(
    const tsi_peer& peer) {
  std::vector<std::string> names;
  const tsi_peer_property* cn_property = nullptr;
  for (size_t i = 0; i < peer.property_count; ++i) {
    const tsi_peer_property* prop = &peer.properties[i];
    if (prop->name == nullptr) continue;
    if (strcmp(prop->name, TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY) ==
        0) {
      names.push_back(normalize_subject_name(
          absl::string_view(prop->value.data, prop->value.length)));
    } else if (strcmp(prop->name, TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY) ==
               0) {
      cn_property = prop;
    }
  }
  if (names.empty() && cn_property != nullptr) {
    names.push_back(normalize_subject_name(
        absl::string_view(cn_property->value.data, cn_property->value.length)));
  }
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  return names;
}

static tsi_result tsi_configure_server_ssl_context(
    const tsi_ssl_server_handshaker_options* options,
    const std::vector<const grpc_core::PemKeyCertPair*>& pem_key_cert_pairs,
    tsi_ssl_server_handshaker_factory* impl, SslContext& ssl_context) {
#if OPENSSL_VERSION_NUMBER >= 0x10100000
  ssl_context.ssl_ctx = SSL_CTX_new(TLS_method());
#else
  ssl_context.ssl_ctx = SSL_CTX_new(TLSv1_2_method());
#endif
#if OPENSSL_VERSION_NUMBER >= 0x10101000 && !defined(LIBRESSL_VERSION_NUMBER)
  SSL_CTX_set_options(ssl_context.ssl_ctx, SSL_OP_NO_RENEGOTIATION);
#endif
  if (ssl_context.ssl_ctx == nullptr) {
    tsi::LogSslErrorStack();
    LOG(ERROR) << "Could not create ssl context.";
    return TSI_OUT_OF_RESOURCES;
  }

  tsi_result result = tsi_set_min_and_max_tls_versions(
      ssl_context.ssl_ctx, options->min_tls_version, options->max_tls_version);
  if (result != TSI_OK) return result;

  if (pem_key_cert_pairs.empty()) {
    result = populate_ssl_context(
        ssl_context.ssl_ctx, nullptr, options->cipher_suites,
        options->key_exchange_groups, options->signature_algorithms);
    if (result != TSI_OK) return result;
  } else {
    for (const auto* pair : pem_key_cert_pairs) {
      result = populate_ssl_context(
          ssl_context.ssl_ctx, pair, options->cipher_suites,
          options->key_exchange_groups, options->signature_algorithms);
      if (result != TSI_OK) return result;
#if defined(OPENSSL_IS_BORINGSSL)
      if (pair != nullptr) {
        grpc_core::Match(
            pair->private_key(), [](const std::string&) {},
            [&](const std::shared_ptr<grpc_core::PrivateKeySigner>&
                    key_signer) { ssl_context.key_signer = key_signer; });
      }
#endif
    }
  }

  // TODO(elessar): Provide ability to disable session ticket keys.

  // Allow client cache sessions (it's needed for OpenSSL only).
  int set_sid_ctx_result =
      SSL_CTX_set_session_id_context(ssl_context.ssl_ctx, kSslSessionIdContext,
                                     GPR_ARRAY_SIZE(kSslSessionIdContext));
  if (set_sid_ctx_result == 0) {
    LOG(ERROR) << "Failed to set session id context.";
    return TSI_INTERNAL_ERROR;
  }

  if (options->session_ticket_key != nullptr) {
    if (SSL_CTX_set_tlsext_ticket_keys(
            ssl_context.ssl_ctx, const_cast<char*>(options->session_ticket_key),
            options->session_ticket_key_size) == 0) {
      LOG(ERROR) << "Invalid STEK size.";
      return TSI_INVALID_ARGUMENT;
    }
  }
  SslCtxExData ctx_ex_data;
  if (options->root_cert_info != nullptr) {
    grpc_core::Match(
        *options->root_cert_info,
        [&](const std::string& pem_root_certs) {
          STACK_OF(X509_NAME)* root_names = nullptr;
          result = ssl_ctx_load_verification_certs(
              ssl_context.ssl_ctx, pem_root_certs.c_str(),
              pem_root_certs.size(),
              options->send_client_ca_list ? &root_names : nullptr);
          if (result != TSI_OK) {
            LOG(ERROR) << "Invalid verification certs.";
          }
          if (options->send_client_ca_list) {
            SSL_CTX_set_client_CA_list(ssl_context.ssl_ctx, root_names);
          }
        },
        [&](const grpc_core::SpiffeBundleMap& spiffe_bundle_map) {
          X509_STORE* cert_store = SSL_CTX_get_cert_store(ssl_context.ssl_ctx);
          X509_STORE_set_flags(cert_store, X509_V_FLAG_PARTIAL_CHAIN |
                                               X509_V_FLAG_TRUSTED_FIRST);
          // Shares ownership of root_cert_info, which holds the map.
          ctx_ex_data.spiffe_bundle_map =
              std::shared_ptr<grpc_core::SpiffeBundleMap>(
                  options->root_cert_info,
                  const_cast<grpc_core::SpiffeBundleMap*>(&spiffe_bundle_map));
        });
    if (result != TSI_OK) {
      return result;
    }
  }
  switch (options->client_certificate_request) {
    case TSI_DONT_REQUEST_CLIENT_CERTIFICATE:
      SSL_CTX_set_verify(ssl_context.ssl_ctx, SSL_VERIFY_NONE, nullptr);
      break;
    case TSI_REQUEST_CLIENT_CERTIFICATE_BUT_DONT_VERIFY:
      SSL_CTX_set_verify(ssl_context.ssl_ctx, SSL_VERIFY_PEER, nullptr);
      SSL_CTX_set_cert_verify_callback(ssl_context.ssl_ctx, NullVerifyCallback,
                                       nullptr);
      break;
    case TSI_REQUEST_CLIENT_CERTIFICATE_AND_VERIFY:
      SSL_CTX_set_verify(ssl_context.ssl_ctx, SSL_VERIFY_PEER, nullptr);
      SSL_CTX_set_cert_verify_callback(ssl_context.ssl_ctx,
                                       CustomVerificationFunction, nullptr);
      break;
    case TSI_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_BUT_DONT_VERIFY:
      SSL_CTX_set_verify(ssl_context.ssl_ctx,
                         SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                         nullptr);
      SSL_CTX_set_cert_verify_callback(ssl_context.ssl_ctx, NullVerifyCallback,
                                       nullptr);
      break;
    case TSI_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY:
      SSL_CTX_set_verify(ssl_context.ssl_ctx,
                         SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                         nullptr);
      SSL_CTX_set_cert_verify_callback(ssl_context.ssl_ctx,
                                       CustomVerificationFunction, nullptr);
      break;
  }

#if OPENSSL_VERSION_NUMBER >= 0x10100000 && !defined(LIBRESSL_VERSION_NUMBER)
  if (options->crl_provider != nullptr) {
    ctx_ex_data.crl_provider = options->crl_provider;
  } else if (options->crl_directory != nullptr &&
             strcmp(options->crl_directory, "") != 0) {
    X509_STORE* cert_store = SSL_CTX_get_cert_store(ssl_context.ssl_ctx);
    X509_STORE_set_verify_cb(cert_store, verify_cb);
    if (!X509_STORE_load_locations(cert_store, nullptr,
                                   options->crl_directory)) {
      LOG(ERROR) << "Failed to load CRL File from directory.";
    } else {
      X509_VERIFY_PARAM* param = X509_STORE_get0_param(cert_store);
      X509_VERIFY_PARAM_set_flags(
          param, X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
    }
  }
#endif

  // Always configure the callback because responding to SNI is required for
  // ClientHello in TLS 1.3, and we need to respond to that.
  SSL_CTX_set_tlsext_servername_callback(
      ssl_context.ssl_ctx, ssl_server_handshaker_factory_servername_callback);
  SSL_CTX_set_tlsext_servername_arg(ssl_context.ssl_ctx, impl);
#if TSI_OPENSSL_ALPN_SUPPORT
  SSL_CTX_set_alpn_select_cb(ssl_context.ssl_ctx,
                             ServerHandshakerFactoryAlpnCallback, impl);
#endif  // TSI_OPENSSL_ALPN_SUPPORT
  SSL_CTX_set_next_protos_advertised_cb(
      ssl_context.ssl_ctx, server_handshaker_factory_npn_advertised_callback,
      impl);

#if OPENSSL_VERSION_NUMBER >= 0x10101000 && !defined(LIBRESSL_VERSION_NUMBER)
  if (options->key_logger != nullptr) {
    ctx_ex_data.key_logger = options->key_logger->Ref();
    // SSL_CTX_set_keylog_callback is set here to register callback
    // when ssl/tls handshakes complete.
    SSL_CTX_set_keylog_callback(ssl_context.ssl_ctx, ssl_keylogging_callback);
  }
#endif

  return AttachSslCtxExData(ssl_context.ssl_ctx, std::move(ctx_ex_data));
}

tsi_result tsi_create_ssl_server_handshaker_factory_with_options(
    const tsi_ssl_server_handshaker_options* options,
    tsi_ssl_server_handshaker_factory** factory) {
  tsi_ssl_server_handshaker_factory* impl = nullptr;

  gpr_once_init(&g_init_openssl_once, init_openssl);

  if (factory == nullptr) return TSI_INVALID_ARGUMENT;
  *factory = nullptr;
  if (!exported_keying_material_options_are_valid(
          options->exported_keying_material_label,
          options->exported_keying_material_length)) {
    return TSI_INVALID_ARGUMENT;
  }

  impl = new tsi_ssl_server_handshaker_factory();
  tsi_ssl_handshaker_factory_init(&impl->base);
  impl->base.vtable = &server_handshaker_factory_vtable;
  impl->exported_keying_material_label =
      options->exported_keying_material_label;
  impl->exported_keying_material_length =
      options->exported_keying_material_length;
  impl->signature_algorithms = options->signature_algorithms;

  tsi_result result = grpc_core::Match(
      options->key_cert_pairs_or_selector,
      [&](const grpc_core::PemKeyCertPairList& pem_key_cert_pairs) {
        if (pem_key_cert_pairs.empty()) {
          return TSI_INVALID_ARGUMENT;
        }
        // Group certificate pairs by subject names (SANs / CN).
        struct CertGroup {
          std::vector<std::string> names;
          std::vector<const grpc_core::PemKeyCertPair*> pairs;
        };
        std::vector<CertGroup> groups;
        for (const auto& pair : pem_key_cert_pairs) {
          tsi_peer peer;
          tsi_result result = tsi_ssl_extract_x509_subject_names_from_pem_cert(
              pair.cert_chain().c_str(), &peer);
          if (result != TSI_OK) {
            return result;
          }
          std::vector<std::string> names =
              extract_subject_alt_names_or_cn(peer);
          tsi_peer_destruct(&peer);

          bool found = false;
          for (auto& group : groups) {
            if (group.names == names) {
              group.pairs.push_back(&pair);
              found = true;
              break;
            }
          }
          if (!found) {
            groups.push_back({std::move(names), {&pair}});
          }
        }
        impl->ssl_contexts.reserve(groups.size());
        for (auto& group : groups) {
          SslContext& ssl_context = impl->ssl_contexts.emplace_back();
          ssl_context.subject_names = std::move(group.names);
          tsi_result result = tsi_configure_server_ssl_context(
              options, group.pairs, impl, ssl_context);
          if (result != TSI_OK) {
            return result;
          }
        }
        return TSI_OK;
      },
      [&](const std::shared_ptr<grpc_core::CertificateSelector>&
              cert_selector) {
#if defined(OPENSSL_IS_BORINGSSL)
        if (cert_selector == nullptr) {
          return TSI_INVALID_ARGUMENT;
        }
        SslContext& ssl_context = impl->ssl_contexts.emplace_back();
        tsi_result result = tsi_configure_server_ssl_context(
            options, /*pem_key_cert_pairs=*/{}, impl, ssl_context);
        if (result != TSI_OK) {
          return result;
        }
        impl->certificate_selector = cert_selector;
        SSL_CTX_set_select_certificate_cb(ssl_context.ssl_ctx,
                                          SelectCertificateCallback);
        return TSI_OK;
#else
        VLOG(2) << "CertificateSelector is not supported with this SSL "
                   "implementation.";
        return TSI_UNIMPLEMENTED;
#endif
      });
  if (result != TSI_OK) {
    tsi_ssl_handshaker_factory_unref(&impl->base);
    return result;
  }

  if (options->num_alpn_protocols > 0) {
    result = BuildAlpnProtocolNameList(
        options->alpn_protocols, options->num_alpn_protocols,
        &impl->alpn_protocol_list, &impl->alpn_protocol_list_length);
    if (result != TSI_OK) {
      tsi_ssl_handshaker_factory_unref(&impl->base);
      return result;
    }
  }

  *factory = impl;
  return TSI_OK;
}

// --- tsi_ssl utils. ---

int tsi_ssl_peer_matches_name(const tsi_peer* peer, absl::string_view name) {
  size_t i = 0;
  size_t san_count = 0;
  const tsi_peer_property* cn_property = nullptr;
  int like_ip = looks_like_ip_address(name);

  // Check the SAN first.
  for (i = 0; i < peer->property_count; i++) {
    const tsi_peer_property* property = &peer->properties[i];
    if (property->name == nullptr) continue;
    if (strcmp(property->name,
               TSI_X509_SUBJECT_ALTERNATIVE_NAME_PEER_PROPERTY) == 0) {
      san_count++;

      absl::string_view entry(property->value.data, property->value.length);
      if (!like_ip && does_entry_match_name(entry, name)) {
        return 1;
      } else if (like_ip && name == entry) {
        // IP Addresses are exact matches only.
        return 1;
      }
    } else if (strcmp(property->name,
                      TSI_X509_SUBJECT_COMMON_NAME_PEER_PROPERTY) == 0) {
      cn_property = property;
    }
  }

  // If there's no SAN, try the CN, but only if its not like an IP Address
  if (san_count == 0 && cn_property != nullptr && !like_ip) {
    if (does_entry_match_name(absl::string_view(cn_property->value.data,
                                                cn_property->value.length),
                              name)) {
      return 1;
    }
  }

  return 0;  // Not found.
}

namespace tsi {
bool IsRootCertInfoEmpty(const tsi::RootCertInfo* root_cert_info) {
  if (root_cert_info == nullptr) return true;
  return grpc_core::Match(
      *root_cert_info,
      [&](const std::string& pem_root_certs) { return pem_root_certs.empty(); },
      [&](const grpc_core::SpiffeBundleMap& spiffe_bundle_map) {
        return spiffe_bundle_map.size() == 0;
      });
}
}  // namespace tsi

// --- Testing support. ---
const tsi_ssl_handshaker_factory_vtable* tsi_ssl_handshaker_factory_swap_vtable(
    tsi_ssl_handshaker_factory* factory,
    tsi_ssl_handshaker_factory_vtable* new_vtable) {
  GRPC_CHECK_NE(factory, nullptr);
  GRPC_CHECK_NE(factory->vtable, nullptr);

  const tsi_ssl_handshaker_factory_vtable* orig_vtable = factory->vtable;
  factory->vtable = new_vtable;
  return orig_vtable;
}

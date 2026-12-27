//
//
// Copyright 2022 gRPC authors.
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

#include "src/core/tsi/ssl_transport_security_utils.h"

#include <grpc/support/port_platform.h>
#include <limits.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "src/core/tsi/ssl_types.h"
#include "src/core/tsi/transport_security_interface.h"
#include "src/core/util/grpc_check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

namespace tsi {

const char* SslErrorString(int error) {
  switch (error) {
    case SSL_ERROR_NONE:
      return "SSL_ERROR_NONE";
    case SSL_ERROR_ZERO_RETURN:
      return "SSL_ERROR_ZERO_RETURN";
    case SSL_ERROR_WANT_READ:
      return "SSL_ERROR_WANT_READ";
    case SSL_ERROR_WANT_WRITE:
      return "SSL_ERROR_WANT_WRITE";
    case SSL_ERROR_WANT_CONNECT:
      return "SSL_ERROR_WANT_CONNECT";
    case SSL_ERROR_WANT_ACCEPT:
      return "SSL_ERROR_WANT_ACCEPT";
    case SSL_ERROR_WANT_X509_LOOKUP:
      return "SSL_ERROR_WANT_X509_LOOKUP";
    case SSL_ERROR_SYSCALL:
      return "SSL_ERROR_SYSCALL";
    case SSL_ERROR_SSL:
      return "SSL_ERROR_SSL";
    default:
      return "Unknown error";
  }
}

void LogSslErrorStack(void) {
  unsigned long err;
  while ((err = ERR_get_error()) != 0) {
    char details[256];
    ERR_error_string_n(static_cast<uint32_t>(err), details, sizeof(details));
    LOG(ERROR) << details;
  }
}

tsi_result DoSslWrite(SSL* ssl, unsigned char* unprotected_bytes,
                      size_t unprotected_bytes_size) {
  GRPC_CHECK_LE(unprotected_bytes_size, static_cast<size_t>(INT_MAX));
  ERR_clear_error();
  int ssl_write_result = SSL_write(ssl, unprotected_bytes,
                                   static_cast<int>(unprotected_bytes_size));
  if (ssl_write_result < 0) {
    ssl_write_result = SSL_get_error(ssl, ssl_write_result);
    if (ssl_write_result == SSL_ERROR_WANT_READ) {
      LOG(ERROR)
          << "Peer tried to renegotiate SSL connection. This is unsupported.";
      return TSI_UNIMPLEMENTED;
    } else if (ssl_write_result == SSL_ERROR_WANT_WRITE) {
      // The underlying BIO write buffer is full (for example, when TLS 1.3
      // flushes deferred post-handshake NewSessionTicket messages containing a
      // large post-quantum client certificate chain that exceeds the 17 KB
      // default BIO ring buffer). Signal the caller to drain network_io and
      // retry SSL_write.
      return TSI_DRAIN_BUFFER;
    } else {
      LOG(ERROR) << "SSL_write failed with error "
                 << SslErrorString(ssl_write_result);
      return TSI_INTERNAL_ERROR;
    }
  }
  return TSI_OK;
}

tsi_result DoSslRead(SSL* ssl, unsigned char* unprotected_bytes,
                     size_t* unprotected_bytes_size) {
  GRPC_CHECK_LE(*unprotected_bytes_size, static_cast<size_t>(INT_MAX));
  ERR_clear_error();
  int read_from_ssl = SSL_read(ssl, unprotected_bytes,
                               static_cast<int>(*unprotected_bytes_size));
  if (read_from_ssl <= 0) {
    read_from_ssl = SSL_get_error(ssl, read_from_ssl);
    switch (read_from_ssl) {
      case SSL_ERROR_ZERO_RETURN:  // Received a close_notify alert.
      case SSL_ERROR_WANT_READ:    // We need more data to finish the frame.
        *unprotected_bytes_size = 0;
        return TSI_OK;
      case SSL_ERROR_WANT_WRITE:
        LOG(ERROR)
            << "Peer tried to renegotiate SSL connection. This is unsupported.";
        return TSI_UNIMPLEMENTED;
      case SSL_ERROR_SSL:
        LOG(ERROR) << "Corruption detected.";
        LogSslErrorStack();
        return TSI_DATA_CORRUPTED;
      default:
        LOG(ERROR) << "SSL_read failed with error "
                   << SslErrorString(read_from_ssl);
        return TSI_PROTOCOL_FAILURE;
    }
  }
  *unprotected_bytes_size = static_cast<size_t>(read_from_ssl);
  return TSI_OK;
}

// --- tsi_frame_protector util methods implementation. ---
tsi_result SslProtectorProtect(const unsigned char* unprotected_bytes,
                               const size_t buffer_size, size_t& buffer_offset,
                               unsigned char* buffer, SSL* ssl, BIO* network_io,
                               size_t* unprotected_bytes_size,
                               unsigned char* protected_output_frames,
                               size_t* protected_output_frames_size) {
  int read_from_ssl;
  size_t available;
  tsi_result result = TSI_OK;

  // First see if we have some pending data in the SSL BIO.
  int pending_in_ssl = static_cast<int>(BIO_pending(network_io));
  if (pending_in_ssl > 0) {
    *unprotected_bytes_size = 0;
    GRPC_CHECK_LE(*protected_output_frames_size, static_cast<size_t>(INT_MAX));
    read_from_ssl = BIO_read(network_io, protected_output_frames,
                             static_cast<int>(*protected_output_frames_size));
    if (read_from_ssl < 0) {
      LOG(ERROR) << "Could not read from BIO even though some data is pending";
      return TSI_INTERNAL_ERROR;
    }
    *protected_output_frames_size = static_cast<size_t>(read_from_ssl);
    return TSI_OK;
  }

  // Now see if we can send a complete frame.
  available = buffer_size - buffer_offset;
  if (available > *unprotected_bytes_size) {
    // If we cannot, just copy the data in our internal buffer.
    memcpy(buffer + buffer_offset, unprotected_bytes, *unprotected_bytes_size);
    buffer_offset += *unprotected_bytes_size;
    *protected_output_frames_size = 0;
    return TSI_OK;
  }

  // If we can, prepare the buffer, send it to SSL_write and read.
  // When retrying after a previous TSI_DRAIN_BUFFER, buffer_offset ==
  // buffer_size (so available == 0) and buffer already holds the frame to be
  // written.
  if (available > 0) {
    memcpy(buffer + buffer_offset, unprotected_bytes, available);
  }
  result = DoSslWrite(ssl, buffer, buffer_size);
  if (result != TSI_OK && result != TSI_DRAIN_BUFFER) return result;

  GRPC_CHECK_LE(*protected_output_frames_size, static_cast<size_t>(INT_MAX));
  read_from_ssl = BIO_read(network_io, protected_output_frames,
                           static_cast<int>(*protected_output_frames_size));
  if (read_from_ssl < 0) {
    LOG(ERROR) << "Could not read from BIO after SSL_write.";
    return TSI_INTERNAL_ERROR;
  }
  *protected_output_frames_size = static_cast<size_t>(read_from_ssl);
  *unprotected_bytes_size = available;
  // If DoSslWrite returned TSI_DRAIN_BUFFER, keep buffer_offset at buffer_size
  // so subsequent Protect/ProtectFlush calls retry DoSslWrite after draining
  // network_io.
  buffer_offset = (result == TSI_DRAIN_BUFFER) ? buffer_size : 0;
  return TSI_OK;
}

tsi_result SslProtectorProtectFlush(size_t& buffer_offset,
                                    unsigned char* buffer, SSL* ssl,
                                    BIO* network_io,
                                    unsigned char* protected_output_frames,
                                    size_t* protected_output_frames_size,
                                    size_t* still_pending_size) {
  tsi_result result = TSI_OK;
  int read_from_ssl = 0;
  int pending;

  if (buffer_offset != 0) {
    result = DoSslWrite(ssl, buffer, buffer_offset);
    if (result == TSI_OK) {
      buffer_offset = 0;
    } else if (result != TSI_DRAIN_BUFFER) {
      return result;
    }
    // On TSI_DRAIN_BUFFER, retain buffer_offset so we retry DoSslWrite on the
    // next flush iteration after draining network_io below.
  }

  pending = static_cast<int>(BIO_pending(network_io));
  GRPC_CHECK_GE(pending, 0);
  // Include any unwritten bytes remaining in buffer_offset in
  // still_pending_size so the caller continues flushing until both the BIO and
  // the internal buffer are completely drained.
  *still_pending_size = static_cast<size_t>(pending) + buffer_offset;
  if (*still_pending_size == 0) return TSI_OK;

  GRPC_CHECK_LE(*protected_output_frames_size, static_cast<size_t>(INT_MAX));
  read_from_ssl = BIO_read(network_io, protected_output_frames,
                           static_cast<int>(*protected_output_frames_size));
  if (read_from_ssl <= 0) {
    LOG(ERROR) << "Could not read from BIO after SSL_write.";
    return TSI_INTERNAL_ERROR;
  }
  *protected_output_frames_size = static_cast<size_t>(read_from_ssl);
  pending = static_cast<int>(BIO_pending(network_io));
  GRPC_CHECK_GE(pending, 0);
  *still_pending_size = static_cast<size_t>(pending) + buffer_offset;
  return TSI_OK;
}

tsi_result SslProtectorUnprotect(const unsigned char* protected_frames_bytes,
                                 SSL* ssl, BIO* network_io,
                                 size_t* protected_frames_bytes_size,
                                 unsigned char* unprotected_bytes,
                                 size_t* unprotected_bytes_size) {
  tsi_result result = TSI_OK;
  int written_into_ssl = 0;
  size_t output_bytes_size = *unprotected_bytes_size;
  size_t output_bytes_offset = 0;

  // First, try to read remaining data from ssl.
  result = DoSslRead(ssl, unprotected_bytes, unprotected_bytes_size);
  if (result != TSI_OK) return result;
  if (*unprotected_bytes_size == output_bytes_size) {
    // We have read everything we could and cannot process any more input.
    *protected_frames_bytes_size = 0;
    return TSI_OK;
  }
  output_bytes_offset = *unprotected_bytes_size;
  unprotected_bytes += output_bytes_offset;
  *unprotected_bytes_size = output_bytes_size - output_bytes_offset;

  // Then, try to write some data to ssl.
  GRPC_CHECK_LE(*protected_frames_bytes_size, static_cast<size_t>(INT_MAX));
  written_into_ssl = BIO_write(network_io, protected_frames_bytes,
                               static_cast<int>(*protected_frames_bytes_size));
  if (written_into_ssl < 0) {
    LOG(ERROR) << "Sending protected frame to ssl failed with "
               << written_into_ssl;
    return TSI_INTERNAL_ERROR;
  }
  *protected_frames_bytes_size = static_cast<size_t>(written_into_ssl);

  // Now try to read some data again.
  result = DoSslRead(ssl, unprotected_bytes, unprotected_bytes_size);
  if (result == TSI_OK) {
    // Don't forget to output the total number of bytes read.
    *unprotected_bytes_size += output_bytes_offset;
  }
  return result;
}

bool VerifyCrlSignature(X509_CRL* crl, X509* issuer) {
  if (issuer == nullptr || crl == nullptr) {
    return false;
  }
  EVP_PKEY* ikey = X509_get_pubkey(issuer);
  if (ikey == nullptr) {
    // Can't verify signature because we couldn't get the pubkey, fail the
    // check.
    VLOG(2) << "Could not get public key from certificate.";
    EVP_PKEY_free(ikey);
    return false;
  }
  int ret = X509_CRL_verify(crl, ikey);
  if (ret < 0) {
    VLOG(2) << "There was an unexpected problem checking the CRL signature.";
  } else if (ret == 0) {
    VLOG(2) << "CRL failed verification.";
  }
  EVP_PKEY_free(ikey);
  return ret == 1;
}

bool VerifyCrlCertIssuerNamesMatch(X509_CRL* crl, X509* cert) {
  if (cert == nullptr || crl == nullptr) {
    return false;
  }
  auto* cert_issuer_name = X509_get_issuer_name(cert);
  if (cert_issuer_name == nullptr) {
    return false;
  }
  auto* crl_issuer_name = X509_CRL_get_issuer(crl);
  if (crl_issuer_name == nullptr) {
    return false;
  }
  return X509_NAME_cmp(cert_issuer_name, crl_issuer_name) == 0;
}

bool HasCrlSignBit(X509* cert) {
  if (cert == nullptr) {
    return false;
  }
  // X509_get_key_usage was introduced in 1.1.1
  // A missing key usage extension means all key usages are valid.
#if OPENSSL_VERSION_NUMBER < 0x10100000
  // X509_check_ca sets cert->ex_flags. We dont use the return value, but those
  // flags being set is important.
  // https://github.com/openssl/openssl/blob/e818b74be2170fbe957a07b0da4401c2b694b3b8/crypto/x509v3/v3_purp.c#L585
  X509_check_ca(cert);
  if (!(cert->ex_flags & EXFLAG_KUSAGE)) {
    return true;
  }
  return (cert->ex_kusage & KU_CRL_SIGN) != 0;
#else
  return (X509_get_key_usage(cert) & KU_CRL_SIGN) != 0;
#endif  // OPENSSL_VERSION_NUMBER < 0x10100000
}

absl::StatusOr<std::string> IssuerFromCert(X509* cert) {
  if (cert == nullptr) {
    return absl::InvalidArgumentError("cert cannot be null");
  }
  auto* issuer = X509_get_issuer_name(cert);
  unsigned char* buf = nullptr;
  int len = i2d_X509_NAME(const_cast<X509_NAME*>(issuer), &buf);
  if (len < 0 || buf == nullptr) {
    return absl::InvalidArgumentError("could not read issuer name from cert");
  }
  std::string ret(reinterpret_cast<char const*>(buf), len);
  OPENSSL_free(buf);
  return ret;
}

absl::StatusOr<std::string> AkidFromCertificate(X509* cert) {
  if (cert == nullptr) {
    return absl::InvalidArgumentError("cert cannot be null.");
  }
  ASN1_OCTET_STRING* akid = nullptr;
  int j = X509_get_ext_by_NID(cert, NID_authority_key_identifier, -1);
  // Can't have multiple occurrences
  if (j >= 0) {
    if (X509_get_ext_by_NID(cert, NID_authority_key_identifier, j) != -1) {
      return absl::InvalidArgumentError("Could not get AKID from certificate.");
    }
    akid = const_cast<ASN1_OCTET_STRING*>(
        X509_EXTENSION_get_data(X509_get_ext(cert, j)));
  } else {
    return absl::InvalidArgumentError("Could not get AKID from certificate.");
  }
  unsigned char* buf = nullptr;
  int len = i2d_ASN1_OCTET_STRING(akid, &buf);
  if (len <= 0) {
    return absl::InvalidArgumentError("Could not get AKID from certificate.");
  }
  std::string ret(reinterpret_cast<char const*>(buf), len);
  OPENSSL_free(buf);
  return ret;
}

absl::StatusOr<std::string> AkidFromCrl(X509_CRL* crl) {
  if (crl == nullptr) {
    return absl::InvalidArgumentError("Could not get AKID from crl.");
  }
  ASN1_OCTET_STRING* akid = nullptr;
  int j = X509_CRL_get_ext_by_NID(crl, NID_authority_key_identifier, -1);
  // Can't have multiple occurrences
  if (j >= 0) {
    if (X509_CRL_get_ext_by_NID(crl, NID_authority_key_identifier, j) != -1) {
      return absl::InvalidArgumentError("Could not get AKID from crl.");
    }
    akid = const_cast<ASN1_OCTET_STRING*>(
        X509_EXTENSION_get_data(X509_CRL_get_ext(crl, j)));
  } else {
    return absl::InvalidArgumentError("Could not get AKID from crl.");
  }
  unsigned char* buf = nullptr;
  int len = i2d_ASN1_OCTET_STRING(akid, &buf);
  if (len <= 0) {
    return absl::InvalidArgumentError("Could not get AKID from crl.");
  }
  std::string ret(reinterpret_cast<char const*>(buf), len);
  OPENSSL_free(buf);
  return ret;
}

absl::StatusOr<int> PemLengthToBioInt(size_t size, absl::string_view label) {
  if (size > static_cast<size_t>(INT_MAX)) {
    return absl::InvalidArgumentError(absl::StrCat(label, " is too large."));
  }
  return static_cast<int>(size);
}

absl::StatusOr<std::vector<X509*>> ParsePemCertificateChain(
    absl::string_view cert_chain_pem) {
  if (cert_chain_pem.empty()) {
    return absl::InvalidArgumentError("Cert chain PEM is empty.");
  }
  absl::StatusOr<int> pem_size =
      PemLengthToBioInt(cert_chain_pem.size(), "Cert chain PEM");
  if (!pem_size.ok()) {
    return pem_size.status();
  }
  BIO* in = BIO_new_mem_buf(cert_chain_pem.data(), *pem_size);
  if (in == nullptr) {
    return absl::InternalError("BIO_new_mem_buf failed.");
  }
  std::vector<X509*> certs;
  while (X509* cert = PEM_read_bio_X509(in, /*x=*/nullptr, /*cb=*/nullptr,
                                        /*u=*/nullptr)) {
    certs.push_back(cert);
  }

  // We always have errors at this point because in the above loop we read until
  // we reach the end of |cert_chain_pem|, which generates a "no start line"
  // error. Therefore, this error is OK if we have successfully parsed some
  // certificate data previously.
  const int last_error = ERR_peek_last_error();
  if (ERR_GET_LIB(last_error) != ERR_LIB_PEM ||
      ERR_GET_REASON(last_error) != PEM_R_NO_START_LINE) {
    for (X509* cert : certs) {
      X509_free(cert);
    }
    BIO_free(in);
    return absl::FailedPreconditionError("Invalid PEM.");
  }
  ERR_clear_error();
  BIO_free(in);
  if (certs.empty()) {
    return absl::NotFoundError("No certificates found.");
  }
  return certs;
}

absl::StatusOr<EVP_PKEY*> ParsePemPrivateKey(
    absl::string_view private_key_pem) {
  absl::StatusOr<int> pem_size =
      PemLengthToBioInt(private_key_pem.size(), "Private key PEM");
  if (!pem_size.ok()) {
    return pem_size.status();
  }
  BIO* in = BIO_new_mem_buf(private_key_pem.data(), *pem_size);
  if (in == nullptr) {
    return absl::InvalidArgumentError("Private key PEM is empty.");
  }
  EVP_PKEY* pkey =
      PEM_read_bio_PrivateKey(in, /*x=*/nullptr, /*cb=*/nullptr, /*u=*/nullptr);
  BIO_free(in);
  if (pkey == nullptr) {
    return absl::NotFoundError("No private key found.");
  }
  return pkey;
}

namespace {

// Converts \a value to a UTF-8 string.  An empty \a value yields an empty
// string.
absl::StatusOr<std::string> Asn1StringToUtf8(ASN1_STRING* value) {
  if (value == nullptr) {
    return absl::InvalidArgumentError("Could not parse ASN1 string to UTF8");
  }
  unsigned char* name = nullptr;
  const int name_size = ASN1_STRING_to_UTF8(&name, value);
  // Don't rely on version-specific guarantees about whether `name` is
  // allocated on failure or for an empty string: free it on every path
  // (OPENSSL_free is a no-op on nullptr) and never read from a null buffer.
  if (name_size < 0 || (name_size > 0 && name == nullptr)) {
    OPENSSL_free(name);
    return absl::InvalidArgumentError("Could not parse ASN1 string to UTF8");
  }
  std::string ret;
  if (name_size > 0) {
    ret.assign(reinterpret_cast<char const*>(name), name_size);
  }
  OPENSSL_free(name);
  return ret;
}

}  // namespace

absl::StatusOr<std::string> ParseUriString(GENERAL_NAME* subject_alt_name) {
  if (subject_alt_name == nullptr || subject_alt_name->type != GEN_URI) {
    return absl::InternalError(
        "Tried to convert subject alternative name to a URI but it is not a "
        "URI.");
  }
  return Asn1StringToUtf8(subject_alt_name->d.uniformResourceIdentifier);
}

absl::StatusOr<std::string> ParseDnsString(GENERAL_NAME* subject_alt_name) {
  if (subject_alt_name == nullptr || subject_alt_name->type != GEN_DNS) {
    return absl::InternalError(
        "Tried to convert subject alternative name to a DNS name but it is not "
        "a DNS name.");
  }
  return Asn1StringToUtf8(subject_alt_name->d.dNSName);
}

absl::StatusOr<std::string> X509SubjectRfc2253(X509* cert) {
  if (cert == nullptr) {
    return absl::InvalidArgumentError("cert is null");
  }
  auto* subject_name = X509_get_subject_name(cert);
  if (subject_name == nullptr) {
    return absl::NotFoundError("Could not get subject name from certificate.");
  }
  BIO* bio = BIO_new(BIO_s_mem());
  if (bio == nullptr) {
    return absl::ResourceExhaustedError("Could not allocate BIO.");
  }
  int status = X509_NAME_print_ex(bio, subject_name, 0, XN_FLAG_RFC2253);
  char* contents = nullptr;
  long len = BIO_get_mem_data(bio, &contents);
  if (status < 0 || len < 0 || (len > 0 && contents == nullptr)) {
    BIO_free(bio);
    return absl::InternalError("Could not get subject entry from certificate.");
  }
  std::string subject;
  if (len > 0) {
    subject.assign(contents, static_cast<size_t>(len));
  }
  // Otherwise len == 0: the certificate has a well-formed but empty subject (an
  // X509_NAME with no RDNs), so X509_NAME_print_ex wrote nothing to the BIO.
  // RFC 5280 section 4.1.2.6 permits this when the subject identity is instead
  // carried in a critical subjectAltName extension. In this case `contents` may
  // be nullptr or point to an empty buffer, so it must not be dereferenced;
  // report an empty subject instead.
  BIO_free(bio);
  return subject;
}

namespace {

// Returns \a parsed, the result of parsing a SAN, if it can be used as a
// principal: it parsed successfully, is non-empty and contains no embedded
// null byte.
std::optional<std::string> SanAsPrincipal(absl::StatusOr<std::string> parsed) {
  if (!parsed.ok()) {
    LOG(ERROR) << "Could not parse SAN: " << parsed.status();
    return std::nullopt;
  }
  if (parsed->empty()) return std::nullopt;
  if (absl::StrContains(*parsed, '\0')) {
    LOG(ERROR) << "SAN contains embedded null byte.";
    return std::nullopt;
  }
  return *std::move(parsed);
}

}  // namespace

absl::StatusOr<std::string> X509Principal(X509* cert) {
  GRPC_DCHECK_NE(cert, nullptr);
  GENERAL_NAMES* subject_alt_names = static_cast<GENERAL_NAMES*>(
      X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr));
  if (subject_alt_names != nullptr) {
    // A single pass finds both the first usable URI SAN and the first usable
    // DNS SAN; a URI SAN wins wherever it appears in the list.
    std::optional<std::string> uri_san;
    std::optional<std::string> dns_san;
    const size_t subject_alt_name_count =
        sk_GENERAL_NAME_num(subject_alt_names);
    for (size_t i = 0; i < subject_alt_name_count; ++i) {
      GENERAL_NAME* subject_alt_name =
          sk_GENERAL_NAME_value(subject_alt_names, TSI_SIZE_AS_SIZE(i));
      if (subject_alt_name == nullptr) continue;
      if (subject_alt_name->type == GEN_URI) {
        uri_san = SanAsPrincipal(ParseUriString(subject_alt_name));
        if (uri_san.has_value()) break;
      } else if (subject_alt_name->type == GEN_DNS && !dns_san.has_value()) {
        dns_san = SanAsPrincipal(ParseDnsString(subject_alt_name));
      }
    }
    sk_GENERAL_NAME_pop_free(subject_alt_names, GENERAL_NAME_free);
    if (uri_san.has_value()) return *std::move(uri_san);
    if (dns_san.has_value()) return *std::move(dns_san);
  }
  return X509SubjectRfc2253(cert);
}

absl::StatusOr<absl::string_view> ConvertKeyExchangeGroupToString(
    grpc_tls_key_exchange_group group) {
  switch (group) {
    case GRPC_TLS_GROUP_SECP256R1:
      return "P-256";
    case GRPC_TLS_GROUP_SECP384R1:
      return "P-384";
    case GRPC_TLS_GROUP_X25519:
      return "X25519";
    case GRPC_TLS_GROUP_X25519_MLKEM768:
#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30500000L
      return "X25519MLKEM768";
#else
      return absl::InvalidArgumentError(
          "X25519_MLKEM768 is not supported in this OpenSSL version with "
          "SSL_CTX_set1_groups_list.");
#endif
    case GRPC_TLS_GROUP_MLKEM1024:
#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30500000L
      return "MLKEM1024";
#else
      return absl::InvalidArgumentError(
          "MLKEM1024 is not supported in this OpenSSL version with "
          "SSL_CTX_set1_groups_list.");
#endif
    case GRPC_TLS_GROUP_UNSPECIFIED:
      return absl::InvalidArgumentError("Unspecified key exchange group.");
    default:
      return absl::InvalidArgumentError("Unknown key exchange group.");
  }
}

absl::StatusOr<absl::string_view> ConvertSignatureAlgorithmToString(
    grpc_tls_signature_algorithm algorithm) {
  switch (algorithm) {
    case GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PKCS1_SHA256:
      return "rsa_pkcs1_sha256";
    case GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PKCS1_SHA384:
      return "rsa_pkcs1_sha384";
    case GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PKCS1_SHA512:
      return "rsa_pkcs1_sha512";
    case GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP256R1_SHA256:
      return "ecdsa_secp256r1_sha256";
    case GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP384R1_SHA384:
      return "ecdsa_secp384r1_sha384";
    case GRPC_TLS_SIGNATURE_ALGORITHM_ECDSA_SECP521R1_SHA512:
      return "ecdsa_secp521r1_sha512";
    case GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA256:
      return "rsa_pss_rsae_sha256";
    case GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA384:
      return "rsa_pss_rsae_sha384";
    case GRPC_TLS_SIGNATURE_ALGORITHM_RSA_PSS_RSAE_SHA512:
      return "rsa_pss_rsae_sha512";
    case GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_44:
#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30500000L
      return "mldsa44";
#else
      return absl::InvalidArgumentError(
          "ML_DSA_44 is not supported in this OpenSSL version with "
          "SSL_CTX_set1_sigalgs_list.");
#endif
    case GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_65:
#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30500000L
      return "mldsa65";
#else
      return absl::InvalidArgumentError(
          "ML_DSA_65 is not supported in this OpenSSL version with "
          "SSL_CTX_set1_sigalgs_list.");
#endif
    case GRPC_TLS_SIGNATURE_ALGORITHM_ML_DSA_87:
#if defined(OPENSSL_IS_BORINGSSL) || OPENSSL_VERSION_NUMBER >= 0x30500000L
      return "mldsa87";
#else
      return absl::InvalidArgumentError(
          "ML_DSA_87 is not supported in this OpenSSL version with "
          "SSL_CTX_set1_sigalgs_list.");
#endif
    case GRPC_TLS_SIGNATURE_ALGORITHM_UNSPECIFIED:
      return absl::InvalidArgumentError("Unspecified signature algorithm.");
    default:
      return absl::InvalidArgumentError("Unknown signature algorithm.");
  }
}

#if defined(OPENSSL_IS_BORINGSSL)
absl::StatusOr<uint16_t> ConvertSignatureAlgorithmNameToBoringSslId(
    absl::string_view algorithm_name) {
  struct NameToBoringSslId {
    absl::string_view name;
    uint16_t id;
  };
  static constexpr NameToBoringSslId kNameToId[] = {
      {"rsa_pkcs1_sha1", SSL_SIGN_RSA_PKCS1_SHA1},
      {"rsa_pkcs1_sha256", SSL_SIGN_RSA_PKCS1_SHA256},
      {"rsa_pkcs1_sha384", SSL_SIGN_RSA_PKCS1_SHA384},
      {"rsa_pkcs1_sha512", SSL_SIGN_RSA_PKCS1_SHA512},
      {"ecdsa_secp256r1_sha256", SSL_SIGN_ECDSA_SECP256R1_SHA256},
      {"ecdsa_secp384r1_sha384", SSL_SIGN_ECDSA_SECP384R1_SHA384},
      {"ecdsa_secp521r1_sha512", SSL_SIGN_ECDSA_SECP521R1_SHA512},
      {"rsa_pss_rsae_sha256", SSL_SIGN_RSA_PSS_RSAE_SHA256},
      {"rsa_pss_rsae_sha384", SSL_SIGN_RSA_PSS_RSAE_SHA384},
      {"rsa_pss_rsae_sha512", SSL_SIGN_RSA_PSS_RSAE_SHA512},
      {"mldsa44", SSL_SIGN_ML_DSA_44},
      {"mldsa65", SSL_SIGN_ML_DSA_65},
      {"mldsa87", SSL_SIGN_ML_DSA_87},
  };
  for (const NameToBoringSslId& entry : kNameToId) {
    if (entry.name == algorithm_name) {
      return entry.id;
    }
  }
  return absl::InvalidArgumentError("Unknown signature algorithm.");
}
#endif  // defined(OPENSSL_IS_BORINGSSL)

}  // namespace tsi

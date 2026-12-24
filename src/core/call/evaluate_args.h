// Copyright 2021 gRPC authors.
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

#ifndef GRPC_SRC_CORE_CALL_EVALUATE_ARGS_H
#define GRPC_SRC_CORE_CALL_EVALUATE_ARGS_H

#include <grpc/grpc_security.h>
#include <grpc/support/port_platform.h>

#include <optional>
#include <string>
#include <vector>

#include "src/core/call/metadata_batch.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/iomgr/resolved_address.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

class EvaluateArgs final {
 public:
  // Caller is responsible for ensuring auth_context outlives PerChannelArgs
  // struct.
  struct PerChannelArgs {
    struct Address {
      // The address in sockaddr form.  Zero-initialized (i.e., len == 0) if
      // the endpoint address is unknown or is not an IPv4/IPv6 address.
      grpc_resolved_address address = {};
      // The same address with only the host part.
      std::string address_str;
      int port = 0;
    };

    PerChannelArgs(grpc_auth_context* auth_context, const ChannelArgs& args);

    absl::string_view transport_security_type;
    absl::string_view spiffe_id;
    std::vector<absl::string_view> uri_sans;
    std::vector<absl::string_view> dns_sans;
    absl::string_view common_name;
    absl::string_view subject;
    absl::string_view requested_server_name;
    absl::string_view tls_version;
    // NOTE: unlike every other field in this struct, local_principal
    // describes the LOCAL endpoint -- i.e., the certificate that this endpoint
    // presented on this connection -- rather than the peer: its first URI SAN,
    // else its first DNS SAN, else its subject in RFC 2253 form.  It is empty
    // unless this is the server side of a TLS connection on which this
    // endpoint presented a certificate.
    absl::string_view local_principal;
    Address local_address;
    Address peer_address;
  };

  EvaluateArgs(grpc_metadata_batch* metadata,
               const PerChannelArgs* channel_args)
      : metadata_(metadata), channel_args_(channel_args) {}

  absl::string_view GetPath() const;
  // Returns the value of the :authority header, falling back to the legacy
  // host header if :authority is not present.
  absl::string_view GetAuthority() const;
  absl::string_view GetMethod() const;
  // Returns metadata value(s) for the specified key.
  // If the key is not present in the batch, returns std::nullopt.
  // If the key is present exactly once in the batch, returns a string_view of
  // that value.
  // If the key is present more than once in the batch, constructs a
  // comma-concatenated string of all values in concatenated_value and returns a
  // string_view of that string.
  std::optional<absl::string_view> GetHeaderValue(
      absl::string_view key, std::string* concatenated_value) const;

  grpc_resolved_address GetLocalAddress() const;
  absl::string_view GetLocalAddressString() const;
  int GetLocalPort() const;
  grpc_resolved_address GetPeerAddress() const;
  absl::string_view GetPeerAddressString() const;
  int GetPeerPort() const;
  absl::string_view GetTransportSecurityType() const;
  absl::string_view GetSpiffeId() const;
  std::vector<absl::string_view> GetUriSans() const;
  std::vector<absl::string_view> GetDnsSans() const;
  absl::string_view GetCommonName() const;
  absl::string_view GetSubject() const;
  absl::string_view GetRequestedServerName() const;
  absl::string_view GetTlsVersion() const;
  // Describes the LOCAL endpoint's certificate, not the peer's; see
  // PerChannelArgs::local_principal.
  absl::string_view GetLocalPrincipal() const;
  // Returns the identity asserted by the peer's certificate: its first
  // non-empty URI SAN if set, otherwise its first non-empty DNS SAN if set,
  // otherwise its subject in RFC 2253 format. This is the same precedence rule
  // that the TLS layer uses for PerChannelArgs::local_principal. Returns an
  // empty string_view if none of those are available (e.g., TLS is not used or
  // the peer presented no certificate).
  absl::string_view GetPeerPrincipal() const;
  // Returns the metadata batch that this was constructed with, which may be
  // null.
  const grpc_metadata_batch* metadata() const { return metadata_; }
  // Iterates over all metadata entries, invoking encoder->Encode() for each
  // one.  See grpc_metadata_batch::Encode() for details.
  template <typename Encoder>
  void EncodeHeaders(Encoder* encoder) const {
    if (metadata_ != nullptr) metadata_->Encode(encoder);
  }

 private:
  grpc_metadata_batch* metadata_;
  const PerChannelArgs* channel_args_;
};

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_CALL_EVALUATE_ARGS_H

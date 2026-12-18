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

#include "src/core/filter/ext_authz/ext_authz_messages.h"

#include <grpc/grpc_security_constants.h>
#include <grpc/status.h>
#include <grpc/support/time.h>

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/core/v3/address.upb.h"
#include "envoy/config/core/v3/base.upb.h"
#include "envoy/service/auth/v3/attribute_context.upb.h"
#include "envoy/service/auth/v3/external_auth.upb.h"
#include "envoy/type/v3/http_status.upb.h"
#include "google/rpc/status.upb.h"
#include "src/core/call/evaluate_args.h"
#include "src/core/call/status_util.h"
#include "src/core/credentials/transport/tls/tls_utils.h"
#include "src/core/lib/iomgr/resolved_address.h"
#include "src/core/lib/slice/percent_encoding.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/lib/surface/validate_metadata.h"
#include "src/core/lib/transport/status_conversion.h"
#include "src/core/util/time.h"
#include "src/core/util/upb_utils.h"
#include "src/core/util/validation_errors.h"
#include "src/core/xds/grpc/xds_common_types.h"
#include "src/core/xds/grpc/xds_common_types_parser.h"
#include "upb/mem/arena.h"
#include "upb/mem/arena.hpp"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

namespace {

// Returns an envoy.config.core.v3.Address message for an endpoint, given the
// host and port that EvaluateArgs::PerChannelArgs parsed once for the
// connection. Returns nullptr if the endpoint is not an IPv4/IPv6 address.
//
// Only the SocketAddress case is implemented, because that is the only thing
// EvaluateArgs can produce: ParseEndpointUri() in evaluate_args.cc fills in
// EvaluateArgs::PerChannelArgs::Address::address via
// StringToSockaddr(), which accepts only IPv4 and IPv6 host:port
// strings.  For any other endpoint -- a unix domain socket in particular --
// StringToSockaddr() fails and EvaluateArgs reports a zero-length sockaddr,
// so we leave AttributeContext.Peer.address unset.  (Note that the host
// string alone is not enough to tell: SplitHostPort() succeeds on a
// colon-free socket path, treating the whole thing as a bare host name with
// no port.)  An envoy.config.core.v3.Pipe branch here would therefore be dead
// code.
// TODO(rishesh): Teach EvaluateArgs to expose unix domain socket addresses
// (i.e., make ParseEndpointUri() in evaluate_args.cc handle the "unix" and
// "unix-abstract" URI schemes), and then populate Address.pipe here for those
// connections.
envoy_config_core_v3_Address* CreateAddress(upb_Arena* arena,
                                            bool is_ip_address,
                                            absl::string_view host, int port) {
  if (!is_ip_address || host.empty()) return nullptr;
  auto* socket_address = envoy_config_core_v3_SocketAddress_new(arena);
  envoy_config_core_v3_SocketAddress_set_protocol(
      socket_address, envoy_config_core_v3_SocketAddress_TCP);
  envoy_config_core_v3_SocketAddress_set_address(socket_address,
                                                 StdStringToUpbString(host));
  envoy_config_core_v3_SocketAddress_set_port_value(socket_address, port);
  auto* address = envoy_config_core_v3_Address_new(arena);
  envoy_config_core_v3_Address_set_socket_address(address, socket_address);
  return address;
}

envoy_service_auth_v3_AttributeContext_Peer* CreateSource(
    upb_Arena* arena, const ExtAuthzCheckRequestParams& params) {
  const EvaluateArgs& args = *params.args;
  auto* source = envoy_service_auth_v3_AttributeContext_Peer_new(arena);
  auto* address =
      CreateAddress(arena, /*is_ip_address=*/args.GetPeerAddress().len != 0,
                    args.GetPeerAddressString(), args.GetPeerPort());
  if (address != nullptr) {
    envoy_service_auth_v3_AttributeContext_Peer_set_address(source, address);
  }
  absl::string_view principal = args.GetPeerPrincipal();
  if (!principal.empty()) {
    envoy_service_auth_v3_AttributeContext_Peer_set_principal(
        source, StdStringToUpbString(principal));
  }
  // The caller populates this only if the ext_authz config sets
  // include_peer_certificate.
  if (!params.peer_certificate.empty()) {
    envoy_service_auth_v3_AttributeContext_Peer_set_certificate(
        source, StdStringToUpbString(params.peer_certificate));
  }
  return source;
}

envoy_service_auth_v3_AttributeContext_Peer* CreateDestination(
    upb_Arena* arena, const ExtAuthzCheckRequestParams& params) {
  const EvaluateArgs& args = *params.args;
  auto* destination = envoy_service_auth_v3_AttributeContext_Peer_new(arena);
  auto* address =
      CreateAddress(arena, /*is_ip_address=*/args.GetLocalAddress().len != 0,
                    args.GetLocalAddressString(), args.GetLocalPort());
  if (address != nullptr) {
    envoy_service_auth_v3_AttributeContext_Peer_set_address(destination,
                                                            address);
  }
  // destination.principal is the identity asserted by the certificate that
  // this server presented on this connection.  The TLS layer derives it with
  // exactly the same precedence rule as source.principal (which grpc-java and
  // Envoy also share): first URI SAN, else first DNS SAN, else subject.  It is
  // left unset when TLS is not in use or this server presented no
  // certificate.
  absl::string_view principal = args.GetLocalPrincipal();
  if (!principal.empty()) {
    envoy_service_auth_v3_AttributeContext_Peer_set_principal(
        destination, StdStringToUpbString(principal));
  }
  return destination;
}

envoy_service_auth_v3_AttributeContext_Request* CreateRequest(
    upb_Arena* arena, const ExtAuthzCheckRequestParams& params) {
  auto* envoy_request =
      envoy_service_auth_v3_AttributeContext_Request_new(arena);
  // time
  auto* timestamp = envoy_service_auth_v3_AttributeContext_Request_mutable_time(
      envoy_request, arena);
  gpr_timespec ts = params.start_time.value_or(Timestamp::Now())
                        .as_timespec(GPR_CLOCK_REALTIME);
  TimestampToUpb(ts, timestamp);
  // http_request
  auto* http_request =
      envoy_service_auth_v3_AttributeContext_Request_mutable_http(envoy_request,
                                                                  arena);
  // method
  envoy_service_auth_v3_AttributeContext_HttpRequest_set_method(
      http_request, StdStringToUpbString("POST"));
  // size
  envoy_service_auth_v3_AttributeContext_HttpRequest_set_size(http_request, -1);
  // protocol
  envoy_service_auth_v3_AttributeContext_HttpRequest_set_protocol(
      http_request, StdStringToUpbString("HTTP/2"));
  // path
  envoy_service_auth_v3_AttributeContext_HttpRequest_set_path(
      http_request, StdStringToUpbString(params.args->GetPath()));
  // header_map
  auto* header_map = envoy_config_core_v3_HeaderMap_new(arena);
  PopulateHeaderMap(*params.args->metadata(), params.allowed_headers,
                    params.disallowed_headers, arena, header_map);
  envoy_service_auth_v3_AttributeContext_HttpRequest_set_header_map(
      http_request, header_map);
  return envoy_request;
}

envoy_service_auth_v3_AttributeContext* CreateAttributeContext(
    upb_Arena* arena, const ExtAuthzCheckRequestParams& params) {
  auto* attribute_context = envoy_service_auth_v3_AttributeContext_new(arena);
  if (!params.is_client_call) {
    envoy_service_auth_v3_AttributeContext_set_source(
        attribute_context, CreateSource(arena, params));
    envoy_service_auth_v3_AttributeContext_set_destination(
        attribute_context, CreateDestination(arena, params));
  }
  envoy_service_auth_v3_AttributeContext_set_request(
      attribute_context, CreateRequest(arena, params));
  return attribute_context;
}

}  // namespace

//
// GetUrlEncodedPemPeerCertificate()
//

// TODO(rishesh): Computing this in the ext_authz filter is sub-optimal,
// because we will wind up computing it once for each filter chain. We should
// eventually fix that by creating a common connection context object, and this
// should be storable as one of the elements of that context.
std::string GetUrlEncodedPemPeerCertificate(grpc_auth_context* auth_context) {
  if (auth_context == nullptr) return "";
  absl::string_view pem_cert =
      GetAuthPropertyValue(auth_context, GRPC_X509_PEM_CERT_PROPERTY_NAME);
  if (pem_cert.empty()) return "";
  // AttributeContext.Peer.certificate is documented as the peer certificate
  // "encoded in URL and PEM format". Percent-encode every character other
  // than the RFC 3986 unreserved characters (ALPHA, DIGIT, '-', '.', '_' and
  // '~') as %XX using uppercase hexadecimal digits. Envoy's
  // Http::Utility::PercentEncoding::urlEncode() differs only in leaving '*'
  // unencoded and encoding '~', neither of which can appear in a PEM
  // certificate, so ext_authz servers see the same value regardless of
  // whether the client is gRPC or Envoy.
  Slice encoded = PercentEncodeSlice(Slice::FromCopiedString(pem_cert),
                                     PercentEncodingType::URL);
  return std::string(encoded.as_string_view());
}

//
// CreateExtAuthzRequest()
//

absl::StatusOr<std::string> CreateExtAuthzRequest(
    const ExtAuthzCheckRequestParams& params) {
  upb::Arena arena;
  // The request is serialized before this function returns, while all of the
  // data that params refers to is still alive, so strings are not copied onto
  // the arena.
  auto* check_request = envoy_service_auth_v3_CheckRequest_new(arena.ptr());
  auto* attribute_context = CreateAttributeContext(arena.ptr(), params);
  envoy_service_auth_v3_CheckRequest_set_attributes(check_request,
                                                    attribute_context);
  size_t output_length = 0;
  char* output = envoy_service_auth_v3_CheckRequest_serialize(
      check_request, arena.ptr(), &output_length);
  if (output == nullptr) {
    return absl::InternalError("Failed to serialize CheckRequest");
  }
  return std::string(output, output_length);
}

namespace {

absl::StatusOr<std::vector<XdsHeaderValueOption>> ParseExtAuthzHeaderOptions(
    const envoy_config_core_v3_HeaderValueOption* const* headers, size_t size) {
  std::vector<XdsHeaderValueOption> result;
  result.reserve(size);
  for (size_t i = 0; i < size; ++i) {
    ValidationErrors errors;
    auto parsed = ParseXdsHeaderValueOption(headers[i], &errors);
    if (!errors.ok()) {
      return errors.status(absl::StatusCode::kInternal,
                           "Failed to parse XdsHeaderValueOption");
    }
    result.push_back(std::move(parsed));
  }
  return result;
}

}  // namespace

absl::StatusOr<ExtAuthzResponse> ExtAuthzResponse::Parse(
    absl::string_view serialized_response) {
  upb::Arena arena;
  const auto* response = envoy_service_auth_v3_CheckResponse_parse(
      serialized_response.data(), serialized_response.size(), arena.ptr());
  if (response == nullptr) {
    return absl::InternalError("Failed to parse CheckResponse");
  }
  // status
  // Per gRFC A92, this field alone determines whether the data plane RPC is
  // allowed: OK allows it and anything else denies it. As in Envoy, an unset
  // status is treated as a google.rpc.Status with its default code, which is
  // OK, and a code that is not a valid gRPC status code denies the RPC.
  // The message is not used directly: it is only included in the status with
  // which a denied RPC is failed.
  grpc_status_code status_code = GRPC_STATUS_OK;
  absl::string_view status_message;
  if (const auto* status = envoy_service_auth_v3_CheckResponse_status(response);
      status != nullptr) {
    if (!grpc_status_code_from_int(google_rpc_Status_code(status),
                                   &status_code)) {
      status_code = GRPC_STATUS_UNKNOWN;
    }
    status_message = UpbStringToAbsl(google_rpc_Status_message(status));
  }
  // ok_response or denied_response
  ExtAuthzResponse ext_authz_response;
  if (status_code == GRPC_STATUS_OK) {
    OkResponse& ok_response = ext_authz_response.response.emplace<OkResponse>();
    if (const auto* ok_resp =
            envoy_service_auth_v3_CheckResponse_ok_response(response);
        ok_resp != nullptr) {
      size_t size = 0;
      // headers
      const auto* upb_headers =
          envoy_service_auth_v3_OkHttpResponse_headers(ok_resp, &size);
      auto headers = ParseExtAuthzHeaderOptions(upb_headers, size);
      if (!headers.ok()) return headers.status();
      ok_response.header_mutation.add_headers = std::move(*headers);
      // headers_to_remove
      auto headers_to_remove =
          envoy_service_auth_v3_OkHttpResponse_headers_to_remove(ok_resp,
                                                                 &size);
      for (size_t i = 0; i < size; ++i) {
        absl::string_view key = UpbStringToAbsl(headers_to_remove[i]);
        if (ValidateHeaderKeyIsLegal(key) != ValidateMetadataResult::kOk) {
          return absl::InvalidArgumentError(
              absl::StrCat("Invalid header name to remove: ", key));
        }
        ok_response.header_mutation.remove_headers.push_back(std::string(key));
      }
      // response_headers_to_add
      const auto* upb_response_headers_to_add =
          envoy_service_auth_v3_OkHttpResponse_response_headers_to_add(ok_resp,
                                                                       &size);
      auto response_headers_to_add =
          ParseExtAuthzHeaderOptions(upb_response_headers_to_add, size);
      if (!response_headers_to_add.ok()) {
        return response_headers_to_add.status();
      }
      ok_response.response_headers_to_add = std::move(*response_headers_to_add);
    }
  } else {
    DeniedResponse& denied_response =
        ext_authz_response.response.emplace<DeniedResponse>();
    // Per Envoy's default HTTP 403 Forbidden.
    grpc_status_code denied_code = GRPC_STATUS_PERMISSION_DENIED;
    if (const auto* denied =
            envoy_service_auth_v3_CheckResponse_denied_response(response);
        denied != nullptr) {
      // status
      if (const auto* http_status =
              envoy_service_auth_v3_DeniedHttpResponse_status(denied);
          http_status != nullptr) {
        denied_code = grpc_http2_status_to_grpc_status(
            envoy_type_v3_HttpStatus_code(http_status));
        // HTTP 200 is not in the HTTP-to-gRPC status mapping, and a denied RPC
        // must never be failed with OK, which would let it through instead.
        if (denied_code == GRPC_STATUS_OK) denied_code = GRPC_STATUS_UNKNOWN;
      }
      // headers
      size_t size = 0;
      const auto* upb_headers =
          envoy_service_auth_v3_DeniedHttpResponse_headers(denied, &size);
      auto headers = ParseExtAuthzHeaderOptions(upb_headers, size);
      if (!headers.ok()) return headers.status();
      denied_response.headers = std::move(*headers);
    }
    std::string denied_message = "ExtAuthz request is denied";
    if (!status_message.empty()) {
      absl::StrAppend(&denied_message, ", error message: ", status_message);
    }
    denied_response.status = absl::Status(
        static_cast<absl::StatusCode>(denied_code), denied_message);
  }
  return ext_authz_response;
}

}  // namespace grpc_core

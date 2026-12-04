//
//
// Copyright 2016 gRPC authors.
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

#include "src/core/handshaker/http_connect/http_proxy_mapper.h"

#include <grpc/impl/channel_arg_names.h>
#include <grpc/support/alloc.h>
#include <grpc/support/port_platform.h>
#include <stdint.h>
#include <string.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "src/core/handshaker/http_connect/http_connect_client_handshaker.h"
#include "src/core/lib/address_utils/parse_address.h"
#include "src/core/lib/address_utils/sockaddr_utils.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/util/env.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/host_port.h"
#include "src/core/util/memory.h"
#include "src/core/util/string.h"
#include "src/core/util/uri.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"

namespace grpc_core {
namespace {

constexpr int kDefaultSecurePortInt = 443;

bool ServerInCIDRRange(const grpc_resolved_address& server_address,
                       absl::string_view cidr_range) {
  std::pair<absl::string_view, absl::string_view> possible_cidr =
      absl::StrSplit(cidr_range, absl::MaxSplits('/', 1), absl::SkipEmpty());
  if (possible_cidr.first.empty() || possible_cidr.second.empty()) {
    return false;
  }
  auto proxy_address = StringToSockaddr(possible_cidr.first, 0);
  if (!proxy_address.ok()) {
    return false;
  }
  uint32_t mask_bits = 0;
  if (!absl::SimpleAtoi(possible_cidr.second, &mask_bits)) {
    return false;
  }
  // Normalise both sides: a v4-mapped entry/target compares as its v4 form,
  // so a mapped address matches a v4 CIDR and vice versa.
  grpc_resolved_address entry = *proxy_address;
  grpc_resolved_address target = server_address;
  grpc_resolved_address entry4, target4;
  const bool entry_mapped =
      grpc_sockaddr_is_v4mapped(&entry, &entry4) != 0;
  if (grpc_sockaddr_is_v4mapped(&target, &target4) != 0) target = target4;
  if (entry_mapped) {
    if (mask_bits > 96) {
      // The range contains only mapped addresses: ::ffff:a.b.c.d/p is the
      // v4 range a.b.c.d/(p-96).
      const uint32_t v4_bits = mask_bits - 96;
      grpc_sockaddr_mask_bits(&entry4, v4_bits);
      return grpc_sockaddr_match_subnet(&target, &entry4, v4_bits);
    }
    // The range covers all mapped addresses: any IPv4 target is inside
    // it. Keep the original v6 rule for genuine IPv6 targets.
    if (grpc_sockaddr_get_family(&target) == GRPC_AF_INET) {
      LOG(WARNING) << "no_proxy CIDR entry \"" << cidr_range
                   << "\" covers all IPv4-mapped addresses; treating it as "
                      "0.0.0.0/0 for IPv4 targets (original IPv6 range kept "
                      "for IPv6 targets)";
      return true;
    }
  }
  grpc_sockaddr_mask_bits(&entry, mask_bits);
  return grpc_sockaddr_match_subnet(&target, &entry, mask_bits);
}

bool ExactMatchOrSubdomain(absl::string_view host_name,
                           absl::string_view no_proxy_entry) {
  // Remove surrounding whitespace.
  no_proxy_entry = absl::StripAsciiWhitespace(no_proxy_entry);

  // Strip a leading dot if present (e.g. ".example.com" -> "example.com").
  // A leading dot is optional notation; both "example.com" and
  // ".example.com" match the domain itself and all of its subdomains.
  if (!no_proxy_entry.empty() && no_proxy_entry[0] == '.') {
    no_proxy_entry = no_proxy_entry.substr(1);
  }

  if (no_proxy_entry.empty()) return false;

  // Exact match (case-insensitive).
  if (absl::EqualsIgnoreCase(host_name, no_proxy_entry)) {
    return true;
  }

  // Boundary-aware subdomain match: host_name must end with
  // ".<no_proxy_entry>". Prevents "notexample.com" from matching
  // "example.com", while "test.example.com" still matches.
  if (host_name.size() > no_proxy_entry.size() &&
      absl::EndsWithIgnoreCase(host_name, no_proxy_entry) &&
      host_name[host_name.size() - no_proxy_entry.size() - 1] == '.') {
    return true;
  }

  return false;
}

// Parses the list of host names, addresses or subnet masks and returns true if
// the target address or host matches any value.
bool AddressIncluded(const std::optional<grpc_resolved_address>& target_address,
                     absl::string_view host_name,
                     absl::string_view addresses_and_subnets) {
  for (absl::string_view entry :
       absl::StrSplit(addresses_and_subnets, ',', absl::SkipEmpty())) {
    absl::string_view sanitized_entry = absl::StripAsciiWhitespace(entry);
    if (ExactMatchOrSubdomain(host_name, sanitized_entry)) {
      return true;
    }
    if (!target_address.has_value()) continue;
    // CIDR leg: the entry must contain '/'; ServerInCIDRRange rejects the
    // rest.
    if (ServerInCIDRRange(*target_address, sanitized_entry)) {
      return true;
    }
    // Bare-IP exact leg: the entry must parse as a strict IP literal (this
    // rejects hostnames, ported entries and legacy spellings). Compare the
    // normalised bytes, ignoring scope like the CIDR leg, so a mapped
    // spelling of an address matches its v4 spelling and vice versa.
    auto entry_addr = StringToSockaddr(sanitized_entry, 0);
    if (entry_addr.ok()) {
      grpc_resolved_address entry_norm = *entry_addr;
      grpc_resolved_address target_norm = *target_address;
      grpc_resolved_address entry4, target4;
      if (grpc_sockaddr_is_v4mapped(&entry_norm, &entry4) != 0) {
        entry_norm = entry4;
      }
      if (grpc_sockaddr_is_v4mapped(&target_norm, &target4) != 0) {
        target_norm = target4;
      }
      if (grpc_sockaddr_get_family(&entry_norm) ==
          grpc_sockaddr_get_family(&target_norm)) {
        const uint32_t bits =
            grpc_sockaddr_get_family(&entry_norm) == GRPC_AF_INET ? 32 : 128;
        if (grpc_sockaddr_match_subnet(&target_norm, &entry_norm, bits)) {
          return true;
        }
      }
    }
  }
  return false;
}

///
/// Parses the 'https_proxy' env var (fallback on 'http_proxy') and returns the
/// proxy hostname to resolve or nullopt on error. Also sets 'user_cred' to user
/// credentials if present in the 'http_proxy' env var, otherwise leaves it
/// unchanged.
///
std::optional<std::string> GetHttpProxyServer(
    const ChannelArgs& args, std::optional<std::string>* user_cred) {
  GRPC_CHECK_NE(user_cred, nullptr);
  absl::StatusOr<URI> uri;
  // We check the following places to determine the HTTP proxy to use, stopping
  // at the first one that is set:
  // 1. GRPC_ARG_HTTP_PROXY channel arg
  // 2. grpc_proxy environment variable
  // 3. https_proxy environment variable
  // 4. http_proxy environment variable
  // If none of the above are set, then no HTTP proxy will be used.
  //
  std::optional<std::string> uri_str = args.GetOwnedString(GRPC_ARG_HTTP_PROXY);
  if (!uri_str.has_value()) uri_str = GetEnv("grpc_proxy");
  if (!uri_str.has_value()) uri_str = GetEnv("https_proxy");
  if (!uri_str.has_value()) uri_str = GetEnv("http_proxy");
  if (!uri_str.has_value()) return std::nullopt;
  // an empty value means "don't use proxy"
  if (uri_str->empty()) return std::nullopt;
  uri = URI::Parse(*uri_str);
  if (!uri.ok() || uri->authority().empty()) {
    LOG(ERROR) << "cannot parse value of 'http_proxy' env var. Error: "
               << uri.status();
    return std::nullopt;
  }
  if (uri->scheme() != "http") {
    LOG(ERROR) << "'" << uri->scheme() << "' scheme not supported in proxy URI";
    return std::nullopt;
  }
  if (uri->host_port().empty()) {
    LOG(ERROR) << "host is not present in proxy URI";
    return std::nullopt;
  }
  if (!uri->user_info().empty()) {
    VLOG(2) << "userinfo found in proxy URI";
    *user_cred = uri->user_info();
  }
  return uri->host_port();
}

// Adds the default port if target does not contain a port.
std::string MaybeAddDefaultPort(absl::string_view target) {
  absl::string_view host;
  absl::string_view port;
  SplitHostPort(target, &host, &port);
  if (port.empty()) {
    return JoinHostPort(host, kDefaultSecurePortInt);
  }
  return std::string(target);
}

std::optional<std::string> GetChannelArgOrEnvVarValue(
    const ChannelArgs& args, absl::string_view channel_arg,
    const char* env_var) {
  auto arg_value = args.GetOwnedString(channel_arg);
  if (arg_value.has_value()) {
    return arg_value;
  }
  return GetEnv(env_var);
}

std::optional<grpc_resolved_address> GetAddressProxyServer(
    const ChannelArgs& args) {
  auto address_value = GetChannelArgOrEnvVarValue(
      args, GRPC_ARG_ADDRESS_HTTP_PROXY, HttpProxyMapper::kAddressProxyEnvVar);
  if (!address_value.has_value()) {
    return std::nullopt;
  }
  auto address = StringToSockaddr(*address_value);
  if (!address.ok()) {
    LOG(ERROR) << "cannot parse value of '"
               << std::string(HttpProxyMapper::kAddressProxyEnvVar)
               << "' env var. Error: " << address.status().ToString();
    return std::nullopt;
  }
  return *address;
}

}  // namespace

std::optional<std::string> HttpProxyMapper::MapName(
    absl::string_view server_uri, ChannelArgs* args) {
  if (!args->GetBool(GRPC_ARG_ENABLE_HTTP_PROXY).value_or(true)) {
    return std::nullopt;
  }
  std::optional<std::string> user_cred;
  auto name_to_resolve = GetHttpProxyServer(*args, &user_cred);
  if (!name_to_resolve.has_value()) return name_to_resolve;
  absl::StatusOr<URI> uri = URI::Parse(server_uri);
  if (!uri.ok() || uri->path().empty()) {
    LOG(ERROR) << "'http_proxy' environment variable set, but cannot "
                  "parse server URI '"
               << server_uri << "' -- not using proxy. Error: " << uri.status();
    return std::nullopt;
  }
  if (uri->scheme() == "unix") {
    VLOG(2) << "not using proxy for Unix domain socket '" << server_uri << "'";
    return std::nullopt;
  }
  if (uri->scheme() == "vsock") {
    VLOG(2) << "not using proxy for VSock '" << server_uri << "'";
    return std::nullopt;
  }
  // Prefer using 'no_grpc_proxy'. Fallback on 'no_proxy' if it is not set.
  auto no_proxy_str = GetEnv("no_grpc_proxy");
  if (!no_proxy_str.has_value()) {
    no_proxy_str = GetEnv("no_proxy");
  }
  if (no_proxy_str.has_value()) {
    std::string server_host;
    std::string server_port;
    if (!SplitHostPort(absl::StripPrefix(uri->path(), "/"), &server_host,
                       &server_port)) {
      VLOG(2) << "unable to split host and port, not checking no_proxy list "
                 "for host '"
              << server_uri << "'";
    } else {
      auto address = StringToSockaddr(server_host, 0);
      if (!address.ok()) {
        // The target may be a legacy inet_aton-style literal
        // (e.g. "2130706433") that the proxy would resolve to an internal
        // address. Parse it with the legacy-tolerant parser so the
        // no_proxy check sees the address the proxy will dial. This is
        // proxy-check-path only; StringToSockaddr stays strict everywhere
        // else.
        grpc_resolved_address legacy_address;
        if (ParseNonCanonicalIpLiteral(server_host, &legacy_address)) {
          address = legacy_address;
        }
      }
      if (AddressIncluded(address.ok()
                              ? std::optional<grpc_resolved_address>(*address)
                              : std::nullopt,
                          server_host, *no_proxy_str)) {
        VLOG(2) << "not using proxy for host in no_proxy list '" << server_uri
                << "'";
        return std::nullopt;
      }
    }
  }
  *args = args->Set(GRPC_ARG_HTTP_CONNECT_SERVER,
                    MaybeAddDefaultPort(absl::StripPrefix(uri->path(), "/")));
  if (user_cred.has_value()) {
    // Use base64 encoding for user credentials as stated in RFC 7617
    std::string encoded_user_cred = absl::Base64Escape(*user_cred);
    *args = args->Set(
        GRPC_ARG_HTTP_CONNECT_HEADERS,
        absl::StrCat("Proxy-Authorization:Basic ", encoded_user_cred));
  }
  return name_to_resolve;
}

std::optional<grpc_resolved_address> HttpProxyMapper::MapAddress(
    const grpc_resolved_address& address, ChannelArgs* args) {
  auto proxy_address = GetAddressProxyServer(*args);
  if (!proxy_address.has_value()) {
    return std::nullopt;
  }
  auto address_string = grpc_sockaddr_to_string(&address, true);
  if (!address_string.ok()) {
    LOG(ERROR) << "Unable to convert address to string: "
               << address_string.status();
    return std::nullopt;
  }
  std::string host_name, port;
  if (!SplitHostPort(*address_string, &host_name, &port)) {
    LOG(ERROR) << "Address " << *address_string
               << " cannot be split in host and port";
    return std::nullopt;
  }
  auto enabled_addresses = GetChannelArgOrEnvVarValue(
      *args, GRPC_ARG_ADDRESS_HTTP_PROXY_ENABLED_ADDRESSES,
      kAddressProxyEnabledAddressesEnvVar);
  if (!enabled_addresses.has_value() ||
      !AddressIncluded(address, host_name, *enabled_addresses)) {
    return std::nullopt;
  }
  *args = args->Set(GRPC_ARG_HTTP_CONNECT_SERVER, *address_string);
  return proxy_address;
}

void RegisterHttpProxyMapper(CoreConfiguration::Builder* builder) {
  builder->proxy_mapper_registry()->Register(
      true /* at_start */,
      std::unique_ptr<ProxyMapperInterface>(new HttpProxyMapper()));
}

}  // namespace grpc_core

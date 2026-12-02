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

#ifndef GRPC_SRC_CORE_FILTER_EXT_AUTHZ_EXT_AUTHZ_FILTER_H
#define GRPC_SRC_CORE_FILTER_EXT_AUTHZ_EXT_AUTHZ_FILTER_H

#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "src/core/call/evaluate_args.h"
#include "src/core/filter/ext_authz/ext_authz_messages.h"
#include "src/core/filter/filter_args.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/channel/channel_fwd.h"
#include "src/core/lib/channel/promise_based_filter.h"
#include "src/core/lib/promise/arena_promise.h"
#include "src/core/telemetry/instrument.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/util/matchers.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/unique_type_name.h"
#include "src/core/xds/grpc/blackboard.h"
#include "src/core/xds/grpc/xds_common_types.h"
#include "src/core/xds/grpc/xds_server_grpc.h"
#include "src/core/xds/xds_client/xds_transport.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

// xDS External Authentication filter.
class ExtAuthzFilter : public ImplementChannelFilter<ExtAuthzFilter> {
 public:
  class ExtAuthzChannel final : public Blackboard::Entry {
   public:
    static UniqueTypeName Type() {
      return GRPC_UNIQUE_TYPE_NAME_HERE("ext_authz_channel");
    }
    ExtAuthzChannel(GrpcXdsServerTarget server,
                    RefCountedPtr<XdsTransport> transport);
    ~ExtAuthzChannel() override;
    const GrpcXdsServerTarget& server() const { return server_; }

    RefCountedPtr<XdsTransport> transport() const { return transport_; }

   private:
    GrpcXdsServerTarget server_;
    RefCountedPtr<XdsTransport> transport_;
  };

  struct Config : public FilterConfig {
    static UniqueTypeName Type() {
      return GRPC_UNIQUE_TYPE_NAME_HERE("ext_authz_config");
    }
    UniqueTypeName type() const override { return Type(); }

    bool Equals(const FilterConfig& other) const override;
    std::string ToString() const override;

    // The gRPC service configuration (target URI, credentials, timeout)
    // used to establish the side-channel connection to the external authz
    // server as described in gRFC A102, as parsed from the filter config.
    // MergeConfigs() replaces it with a ref-counted handle to the persistent
    // gRPC side-channel (ExtAuthzChannel) used to communicate with the
    // external authz server across multiple data plane RPCs, so the filter
    // always sees the channel.
    std::variant<RefCountedPtr<ExtAuthzChannel>, GrpcXdsServerTarget>
        channel_info;
    // 100% in parts per million.
    static constexpr uint32_t kFilterEnabledMax = 1000000;
    // Fractional percent of requests for which the filter is enabled, in parts
    // per million (capped at 100%). Defaults to 100%.
    uint32_t filter_enabled = kFilterEnabledMax;
    // Optional; if unset (false), requests are allowed when the filter is
    // disabled. If true, then when the filter is disabled, the request will be
    // failed with a status based on status_on_error.
    bool deny_at_disable = false;
    // When set to true, requests will be allowed even if communication with the
    // authorization service has failed, or if the authorization service has
    // returned an HTTP 5xx error. Defaults to false.
    bool failure_mode_allow = false;
    // When failure_mode_allow and failure_mode_allow_header_add are both set to
    // true, 'x-envoy-auth-failure-mode-allowed: true' will be added to request
    // headers if communication with the authorization service has failed, or
    // if the authorization service has returned an HTTP 5xx error.
    bool failure_mode_allow_header_add = false;
    // Status to return when the authorization service returns an error or when
    // communication fails (if failure_mode_allow is false) or when the filter
    // is disabled and deny_at_disable is true. Note that the proto specifies an
    // HTTP status code, not a gRPC status code; this field stores the gRPC
    // status code determined using the normal HTTP-to-gRPC status conversion
    // rules, except that HTTP 200 (which is not in that mapping) is converted
    // to UNKNOWN, so it is never OK.
    absl::StatusCode status_on_error = absl::StatusCode::kPermissionDenied;
    // Matchers for client request headers that are allowed to be forwarded to
    // the authorization server. An empty list is treated the same as unset.
    std::vector<StringMatcher> allowed_headers;
    // Matchers for client request headers that are disallowed from being
    // forwarded to the authorization server. An empty list is treated the same
    // as unset. Takes precedence over allowed_headers.
    std::vector<StringMatcher> disallowed_headers;
    // Rules governing header mutations that the authorization service is
    // allowed to perform, validated as described in gRFC A102. The default
    // rules allow every mutation except those that gRPC never allows.
    HeaderMutationRules decoder_header_mutation_rules;
    // Whether to send the client certificate to the authorization service in
    // the CheckRequest.
    bool include_peer_certificate = false;

    RefCountedPtr<ExtAuthzChannel> channel() const {
      auto* channel =
          std::get_if<RefCountedPtr<ExtAuthzChannel>>(&channel_info);
      if (channel == nullptr) return nullptr;
      return *channel;
    }
  };

  static const grpc_channel_filter kFilterVtable;

  static absl::string_view TypeName() { return "ext_authz_filter"; }

  static absl::StatusOr<std::unique_ptr<ExtAuthzFilter>> Create(
      const ChannelArgs& args, ChannelFilter::Args filter_args);

  ~ExtAuthzFilter() override;

  class Call {
   public:
    // Sends a CheckRequest to the authorization service and resolves once its
    // CheckResponse has been applied, without blocking the calling thread.
    ArenaPromise<absl::Status> OnClientInitialMetadata(ClientMetadata& md,
                                                       ExtAuthzFilter* filter);
    void OnServerInitialMetadata(ServerMetadata& md);
    void OnServerTrailingMetadata(ServerMetadata& md);
    static inline const NoInterceptor OnServerToClientMessage;
    static inline const NoInterceptor OnClientToServerMessage;
    static inline const NoInterceptor OnClientToServerHalfClose;
    static inline const NoInterceptor OnFinalize;
    channelz::PropertyList ChannelzProperties() {
      return channelz::PropertyList();
    }

   private:
    std::string DebugTag(const ExtAuthzFilter* filter) const;

    // Returns the status for an RPC on which the filter is disabled by the
    // filter_enabled sampling.
    absl::Status OnFilterDisabled(const ExtAuthzFilter* filter) const;

    // Sends a CheckRequest for the RPC to the authorization service, and
    // returns a promise for the status resulting from applying its response.
    auto Authorize(ClientMetadata& md, ExtAuthzFilter* filter);

    // Returns a promise that runs the side-channel call to the authorization
    // service with the serialized CheckRequest \a payload and then applies the
    // response.
    auto SendCheckRequest(std::string payload, ClientMetadata& md,
                          ExtAuthzFilter* filter);

    // Handles the completion of the side-channel call with \a status, applying
    // the serialized CheckResponse \a check_response if the call succeeded.
    absl::Status OnCheckCallComplete(
        absl::Status status, const std::optional<std::string>& check_response,
        ClientMetadata& md, const ExtAuthzFilter* filter);

    // Applies an OK or denied response from the authorization service.
    absl::Status OnOkResponse(ExtAuthzResponse::OkResponse& response,
                              ClientMetadata& md, const ExtAuthzFilter* filter);
    absl::Status OnDeniedResponse(ExtAuthzResponse::DeniedResponse& response,
                                  ClientMetadata& md,
                                  const ExtAuthzFilter* filter);

    // Handles failure to talk to the authorization service based on the
    // failure_mode_allow and failure_mode_allow_header_add configurations.
    static absl::Status HandleFailure(const ExtAuthzFilter& filter,
                                      const Config& config, ClientMetadata& md,
                                      absl::string_view error_message);

    // OkResponse.response_headers_to_add, to be applied to the server initial
    // metadata, or to the trailing metadata if the RPC is Trailers-Only.
    std::vector<XdsHeaderValueOption> response_headers_to_add_;
    // DeniedResponse.headers, to be applied to the trailing metadata.
    std::vector<XdsHeaderValueOption> response_trailers_to_add_;
  };

 private:
  class ClientTelemetryDomain final
      : public InstrumentDomain<ClientTelemetryDomain> {
   public:
    using Backend = HighContentionBackend;
    static constexpr absl::string_view kName = "client_ext_authz";
    GRPC_INSTRUMENT_DOMAIN_LABELS(kMetricLabelTarget);

    static CounterHandle kAllowedRpcs;
    static CounterHandle kDeniedRpcs;
    static CounterHandle kFilterDisabledRpcs;
    static CounterHandle kFailedRpcs;
  };

  class ServerTelemetryDomain final
      : public InstrumentDomain<ServerTelemetryDomain> {
   public:
    using Backend = HighContentionBackend;
    static constexpr absl::string_view kName = "server_ext_authz";
    GRPC_EMPTY_INSTRUMENT_DOMAIN_LABELS();

    static CounterHandle kAllowedRpcs;
    static CounterHandle kDeniedRpcs;
    static CounterHandle kFilterDisabledRpcs;
    static CounterHandle kFailedRpcs;
  };

  using TelemetryStorage =
      std::variant<std::monostate,
                   InstrumentStorageRefPtr<ClientTelemetryDomain>,
                   InstrumentStorageRefPtr<ServerTelemetryDomain>>;

  ExtAuthzFilter(const ChannelArgs& args, RefCountedPtr<const Config> config);

  // Metrics, as described in gRFC A92.
  void RecordAllowedRpc() const;
  void RecordDeniedRpc() const;
  void RecordFilterDisabledRpc() const;
  void RecordFailedRpc() const;

  void IncrementCounter(
      ClientTelemetryDomain::CounterHandle client_counter,
      ServerTelemetryDomain::CounterHandle server_counter) const;

  const RefCountedPtr<const Config> config_;
  const bool is_client_;
  // Connection-scoped state, populated only on the server side.
  //
  // Declaration order matters: per_channel_args_ holds non-owning string_views
  // into auth_context_'s property storage, so auth_context_ must outlive it.
  // auth_context_ may be null (a connection need not have one), which
  // PerChannelArgs handles by leaving the credential fields empty.
  const RefCountedPtr<grpc_auth_context> auth_context_;
  const std::optional<EvaluateArgs::PerChannelArgs> per_channel_args_;
  // Value for AttributeContext.source.certificate. Empty unless this is the
  // server side and the config sets include_peer_certificate. Computed once
  // here rather than per RPC, since it requires encoding the whole cert.
  const std::string peer_certificate_;
  // Unset if there are no stats plugins.
  const TelemetryStorage telemetry_storage_;
};

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_FILTER_EXT_AUTHZ_EXT_AUTHZ_FILTER_H

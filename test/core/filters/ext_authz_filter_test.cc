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

// Behaviour tests for the ext_authz filter.
//
// ExtAuthzFilter runs in a v3 interception chain built by FilterTest. The test
// plays all three remote parties:
// - the client, via the call started by StartCall() (PullServer*);
// - the backend, via the child call collected by GetNextHandler()
//   (PullClient*/PushServer*);
// - the authorization service, via a FakeXdsTransportFactory standing in for
//   the side-channel transport.
//
// The filter starts its Check call only when the backend pulls the client
// initial metadata, and that pull resolves only once the authorization service
// has responded. So tests start the pull with StartPullClientInitialMetadata(),
// play the authorization service, and then get the pull's result with
// FinishPullClientInitialMetadata(). All of this happens on the test thread,
// so that the FuzzingEventEngine alone decides how events interleave.
//
// xDS config parsing is covered by test/core/xds/xds_http_filters_test.cc,
// CheckRequest/CheckResponse conversion by ext_authz_message_test.cc, and
// end-to-end wiring by test/cpp/end2end/xds/xds_ext_authz_end2end_test.cc.

#include "src/core/filter/ext_authz/ext_authz_filter.h"

#include <grpc/grpc_security_constants.h>
#include <grpc/status.h>
#include <grpc/support/metrics.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/service/auth/v3/attribute_context.pb.h"
#include "envoy/service/auth/v3/external_auth.pb.h"
#include "envoy/type/v3/http_status.pb.h"
#include "src/core/call/call_spine.h"
#include "src/core/call/metadata.h"
#include "src/core/call/metadata_batch.h"
#include "src/core/client_channel/client_channel_args.h"
#include "src/core/filter/filter_args.h"
#include "src/core/handshaker/endpoint_info/endpoint_info_handshaker.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/channel_args_endpoint_config.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/telemetry/metrics.h"
#include "src/core/transport/auth_context.h"
#include "src/core/util/matchers.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/xds/grpc/xds_common_types.h"
#include "src/core/xds/grpc/xds_server_grpc.h"
#include "src/core/xds/grpc/xds_side_channel.h"
#include "test/core/filters/filter_matchers.h"
#include "test/core/filters/filter_test.h"
#include "test/core/test_util/fake_stats_plugin.h"
#include "test/core/xds/xds_transport_fake.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace {

using ::envoy::config::core::v3::HeaderValue;
using ::envoy::config::core::v3::HeaderValueOption;
using ::envoy::service::auth::v3::CheckRequest;
using ::envoy::service::auth::v3::CheckResponse;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Pointee;
using ::testing::Property;

//
// Constants
//

// Target of the data plane channel; also the "grpc.target" label on the
// client-side metrics.
constexpr char kServerUri[] = "dns:///server.example.com";
constexpr char kPath[] = "/package.Service/Method";

// Headers.
constexpr char kFailureModeAllowedHeaderKey[] =
    "x-envoy-auth-failure-mode-allowed";
constexpr char kFailureModeAllowedHeaderValue[] = "true";
constexpr char kCustomHeaderKey[] = "x-custom-header";
constexpr char kCustomHeaderValue[] = "custom-value";
constexpr char kCustomHeaderKey2[] = "x-custom-header-2";
constexpr char kCustomHeaderValue2[] = "custom-value-2";

// A CheckResponse that does not parse: field 1 (status) with a length of 255
// but no payload.
constexpr char kMalformedCheckResponse[] = "\x0a\xff";

// Status messages.
// The status message of a denied CheckResponse, and the message of the status
// the filter fails the RPC with when it gets that response.
constexpr char kDeniedMessage[] = "token expired";
constexpr char kDeniedErrorMessage[] =
    "ExtAuthz request is denied, error message: token expired";
constexpr char kDisabledErrorMessage[] = "ExtAuthz filter is not enabled";
constexpr char kForbiddenHeaderMutationErrorMessage[] =
    "Forbidden header mutation: x-custom-header";
constexpr char kTransportErrorMessage[] = "transport failure";

// Connection attributes used by the server-side tests.
constexpr char kUriSan[] = "spiffe://foo.com/bar/baz";
constexpr char kLocalPrincipal[] = "spiffe://foo.com/server";
constexpr char kPeerAddressUri[] = "ipv4:1.2.3.4:1234";
constexpr char kPeerAddressHost[] = "1.2.3.4";
constexpr char kLocalAddressUri[] = "ipv4:5.6.7.8:5678";
constexpr char kLocalAddressHost[] = "5.6.7.8";
constexpr char kPemCert[] =
    "-----BEGIN CERTIFICATE-----\n"
    "abc=\n"
    "-----END CERTIFICATE-----\n";

// `target` is the "grpc.target" label of the client-side metrics.
MATCHER_P2(HasClientMetrics, target, expected, "") {
  return ::testing::ExplainMatchResult(::testing::NotNull(), arg,
                                       result_listener) &&
         ::testing::ExplainMatchResult(
             Optional(::testing::Eq(expected.allowed)),
             arg->GetUInt64MetricValueByName(
                 "grpc.client_ext_authz.allowed_rpcs", {target}),
             result_listener) &&
         ::testing::ExplainMatchResult(
             Optional(::testing::Eq(expected.denied)),
             arg->GetUInt64MetricValueByName(
                 "grpc.client_ext_authz.denied_rpcs", {target}),
             result_listener) &&
         ::testing::ExplainMatchResult(
             Optional(::testing::Eq(expected.failed)),
             arg->GetUInt64MetricValueByName(
                 "grpc.client_ext_authz.failed_rpcs", {target}),
             result_listener) &&
         ::testing::ExplainMatchResult(
             Optional(::testing::Eq(expected.filter_disabled)),
             arg->GetUInt64MetricValueByName(
                 "grpc.client_ext_authz.filter_disabled_rpcs", {target}),
             result_listener);
}

MATCHER_P(HasServerMetrics, expected, "") {
  return ::testing::ExplainMatchResult(::testing::NotNull(), arg,
                                       result_listener) &&
         ::testing::ExplainMatchResult(
             Optional(::testing::Eq(expected.allowed)),
             arg->GetUInt64MetricValueByName(
                 "grpc.server_ext_authz.allowed_rpcs"),
             result_listener) &&
         ::testing::ExplainMatchResult(Optional(::testing::Eq(expected.denied)),
                                       arg->GetUInt64MetricValueByName(
                                           "grpc.server_ext_authz.denied_rpcs"),
                                       result_listener) &&
         ::testing::ExplainMatchResult(Optional(::testing::Eq(expected.failed)),
                                       arg->GetUInt64MetricValueByName(
                                           "grpc.server_ext_authz.failed_rpcs"),
                                       result_listener) &&
         ::testing::ExplainMatchResult(
             Optional(::testing::Eq(expected.filter_disabled)),
             arg->GetUInt64MetricValueByName(
                 "grpc.server_ext_authz.filter_disabled_rpcs"),
             result_listener);
}

//
// Test fixture
//

class ExtAuthzFilterTest : public FilterTest {
 protected:
  using FilterTest::FilterTest;

  struct ExtAuthzMetrics {
    uint64_t allowed = 0;
    uint64_t denied = 0;
    uint64_t failed = 0;
    uint64_t filter_disabled = 0;
  };

  // Builds an ExtAuthzFilter::Config directly, bypassing xDS parsing. Unset
  // fields keep the Config defaults. The config gets a channel to the fake
  // authorization service.
  class ConfigBuilder {
   public:
    ConfigBuilder() : config_(MakeRefCounted<ExtAuthzFilter::Config>()) {}

    ConfigBuilder& SetFilterEnabled(uint32_t parts_per_million) {
      config_->filter_enabled = parts_per_million;
      return *this;
    }
    ConfigBuilder& SetDenyAtDisable(bool deny) {
      config_->deny_at_disable = deny;
      return *this;
    }
    ConfigBuilder& SetFailureModeAllow(bool allow) {
      config_->failure_mode_allow = allow;
      return *this;
    }
    ConfigBuilder& SetFailureModeAllowHeaderAdd(bool header_add) {
      config_->failure_mode_allow_header_add = header_add;
      return *this;
    }
    ConfigBuilder& SetStatusOnError(absl::StatusCode status) {
      config_->status_on_error = status;
      return *this;
    }
    ConfigBuilder& AddAllowedHeader(absl::string_view name) {
      config_->allowed_headers.push_back(
          StringMatcher::Create(StringMatcher::Type::kExact, name).value());
      return *this;
    }
    ConfigBuilder& AddDisallowedHeader(absl::string_view name) {
      config_->disallowed_headers.push_back(
          StringMatcher::Create(StringMatcher::Type::kExact, name).value());
      return *this;
    }
    ConfigBuilder& SetHeaderMutationRules(HeaderMutationRules rules) {
      config_->decoder_header_mutation_rules = std::move(rules);
      return *this;
    }
    ConfigBuilder& SetIncludePeerCertificate(bool include) {
      config_->include_peer_certificate = include;
      return *this;
    }
    RefCountedPtr<ExtAuthzFilter::Config> Build(
        RefCountedPtr<XdsSideChannel> channel) {
      config_->channel_info = std::move(channel);
      return std::move(config_);
    }

   private:
    RefCountedPtr<ExtAuthzFilter::Config> config_;
  };

  // A pull of the client initial metadata started by
  // StartPullClientInitialMetadata(). Holds the pull's result once it
  // resolves.
  using PendingClientInitialMetadata =
      std::shared_ptr<std::optional<ValueOrFailure<ClientMetadataHandle>>>;

  // Builds the chain [ExtAuthzFilter] -> backend, with the filter's Check
  // calls going to the fake transport.
  void Init(ConfigBuilder builder, const ChannelArgs& args = ChannelArgs()) {
    transport_factory_ = MakeRefCounted<FakeXdsTransportFactory>(
        [] {
          ADD_FAILURE() << "too many pending reads on ext_authz Check call";
        },
        event_engine());
    absl::Status status;
    auto transport = transport_factory_->GetTransport(target_, &status);
    ASSERT_TRUE(status.ok()) << status;
    auto channel =
        MakeRefCounted<XdsSideChannel>(target_, std::move(transport));
    absl::Status chain_status = CreateFilterChain<ExtAuthzFilter>(
        args, builder.Build(std::move(channel)));
    ASSERT_TRUE(chain_status.ok()) << chain_status;
  }

  // Registers stats_plugin() for the data plane channel whose target is
  // GRPC_ARG_SERVER_URI in `args` (or for the server, if `args` sets
  // GRPC_ARG_IS_SERVER_FILTER_STACK) and returns `args` with its stats plugin
  // group added, to be passed to Init().
  ChannelArgs AddStatsPlugin(ChannelArgs args = ChannelArgs()) {
    stats_plugin_ = FakeStatsPluginBuilder()
                        .UseDisabledByDefaultMetrics(true)
                        .BuildAndRegister();
    if (args.GetBool(GRPC_ARG_IS_SERVER_FILTER_STACK).value_or(false)) {
      stats_plugin_group_ =
          GlobalStatsPluginRegistry::GetStatsPluginsForServer(args);
    } else {
      stats_plugin_group_ =
          GlobalStatsPluginRegistry::GetStatsPluginsForChannel(
              experimental::StatsPluginChannelScope(
                  args.GetString(GRPC_ARG_SERVER_URI).value_or(""),
                  /*default_authority=*/"",
                  grpc_event_engine::experimental::ChannelArgsEndpointConfig(
                      args)));
    }
    return args.SetObject(stats_plugin_group_);
  }

  // The stats plugin registered by AddStatsPlugin().
  const std::shared_ptr<FakeStatsPlugin>& stats_plugin() const {
    return stats_plugin_;
  }

  // Builds an auth context with the peer and local X.509 properties that
  // AttributeContext.source.principal and .destination.principal are derived
  // from.
  RefCountedPtr<grpc_auth_context> MakeAuthContext(
      const char* peer_uri_san, const char* local_principal) {
    auto auth_context = MakeRefCounted<grpc_auth_context>(nullptr);
    auth_context->add_cstring_property(GRPC_PEER_URI_PROPERTY_NAME,
                                       peer_uri_san);
    auth_context->add_cstring_property(GRPC_X509_LOCAL_PRINCIPAL_PROPERTY_NAME,
                                       local_principal);
    return auth_context;
  }

  // Channel args as seen by a filter instantiated on a server filter chain.
  // A null auth_context models a connection that has none.
  ChannelArgs ServerArgs(absl::string_view peer_address,
                         absl::string_view local_address,
                         RefCountedPtr<grpc_auth_context> auth_context) {
    ChannelArgs args = ChannelArgs()
                           .Set(GRPC_ARG_IS_SERVER_FILTER_STACK, true)
                           .Set(GRPC_ARG_ENDPOINT_PEER_ADDRESS, peer_address)
                           .Set(GRPC_ARG_ENDPOINT_LOCAL_ADDRESS, local_address);
    if (auth_context != nullptr) {
      args = args.SetObject(std::move(auth_context));
    }
    return args;
  }

  //
  // Backend
  //

  // Starts the backend's pull of the client initial metadata, which runs the
  // filter's OnClientInitialMetadata(), without waiting for it to resolve:
  // the filter may first need a response from the authorization service.
  PendingClientInitialMetadata StartPullClientInitialMetadata(
      CallHandler backend) {
    auto result =
        std::make_shared<std::optional<ValueOrFailure<ClientMetadataHandle>>>();
    backend.SpawnInfallible(
        "pull-client-initial-metadata",
        [backend = std::optional<CallHandler>(backend), result]() mutable {
          auto pull = backend->PullClientInitialMetadata();
          // Drop the ref to the call: holding it until the pull resolves
          // would keep the call alive, and so stop the pull from being
          // cancelled, for as long as the filter is waiting.
          backend.reset();
          return Map(std::move(pull),
                     [result](ValueOrFailure<ClientMetadataHandle> md) {
                       *result = std::move(md);
                       return Empty{};
                     });
        });
    return result;
  }

  // Ticks the event engine until `pull` resolves, and returns its result: a
  // failure if the filter failed the call.
  ValueOrFailure<ClientMetadataHandle> FinishPullClientInitialMetadata(
      const PendingClientInitialMetadata& pull) {
    auto poll = [pull]() -> Poll<ValueOrFailure<ClientMetadataHandle>> {
      if (!pull->has_value()) return Pending{};
      return std::move(**pull);
    };
    return TickUntil(
        absl::FunctionRef<Poll<ValueOrFailure<ClientMetadataHandle>>()>(poll));
  }

  //
  // CheckResponse builders
  //

  static void AddHeader(HeaderValueOption* option, absl::string_view key,
                        absl::string_view value) {
    option->mutable_header()->set_key(std::string(key));
    option->mutable_header()->set_value(std::string(value));
  }

  // A CheckResponse that allows the RPC.
  static CheckResponse MakeOkCheckResponse() {
    CheckResponse response;
    response.mutable_status()->set_code(GRPC_STATUS_OK);
    response.mutable_ok_response();
    return response;
  }

  // A CheckResponse that denies the RPC, with status message `message` and
  // HTTP status `http_status`.
  static CheckResponse MakeDeniedCheckResponse(
      absl::string_view message, envoy::type::v3::StatusCode http_status) {
    CheckResponse response;
    response.mutable_status()->set_code(GRPC_STATUS_PERMISSION_DENIED);
    response.mutable_status()->set_message(std::string(message));
    response.mutable_denied_response()->mutable_status()->set_code(http_status);
    return response;
  }

  // Header mutation rules that disallow every mutation.
  static HeaderMutationRules MakeDisallowAllRules(bool disallow_is_error) {
    HeaderMutationRules rules;
    rules.disallow_all = true;
    rules.disallow_is_error = disallow_is_error;
    return rules;
  }

  //
  // Check call (fake authorization service)
  //

  // Waits for the Check call opened on the fake authorization service, or
  // returns null if the filter doesn't open one.
  RefCountedPtr<FakeXdsTransportFactory::FakeStreamingCall> WaitForCheckCall() {
    return transport_factory_->WaitForStream(
        target_, "/envoy.service.auth.v3.Authorization/Check");
  }

  // A Check call on the fake authorization service, together with the
  // CheckRequest that the filter sent on it, which lets a test handle the
  // call as the unary call that it is.
  class ExtAuthzRequest {
   public:
    ExtAuthzRequest(
        RefCountedPtr<FakeXdsTransportFactory::FakeStreamingCall> call,
        CheckRequest request)
        : call_(std::move(call)), request_(std::move(request)) {}

    const CheckRequest& request() const { return request_; }

    // Ends the call, with the CheckResponse and an OK status if `response` is
    // OK, or else with just the non-OK status.
    void SendResponse(absl::StatusOr<CheckResponse> response) {
      if (response.ok()) {
        call_->SendMessageToClient(response->SerializeAsString());
      }
      call_->MaybeSendStatusToClient(response.status());
    }

    // For the tests that need to end the call in ways that a unary call
    // can't (e.g., with no response message or a malformed one).
    FakeXdsTransportFactory::FakeStreamingCall& call() { return *call_; }

   private:
    RefCountedPtr<FakeXdsTransportFactory::FakeStreamingCall> call_;
    CheckRequest request_;
  };

  // Waits for the filter to open a Check call and send its CheckRequest.
  // Returns nullopt (and fails the test) if it doesn't.
  std::optional<ExtAuthzRequest> WaitForExtAuthzRequest() {
    auto call = WaitForCheckCall();
    if (call == nullptr) {
      ADD_FAILURE() << "no Check call started";
      return std::nullopt;
    }
    std::optional<std::string> payload = call->WaitForMessageFromClient();
    if (!payload.has_value()) {
      ADD_FAILURE() << "no request message received on ext_authz stream";
      return std::nullopt;
    }
    CheckRequest request;
    if (!request.ParseFromString(*payload)) {
      ADD_FAILURE() << "failed to parse CheckRequest from Check call";
      return std::nullopt;
    }
    return ExtAuthzRequest(std::move(call), std::move(request));
  }

 private:
  // Drops everything holding a ref to event_engine() before YodelTest waits
  // for it to have a single owner. Runs after FilterTest has torn down the
  // stack under test.
  void Cleanup() override {
    if (transport_factory_ != nullptr) {
      // A test that stops early may leave the filter waiting on its Check
      // call. Finish that call, so that the filter drops it: it holds
      // references to the fake transport and, through it, to event_engine().
      // WaitForStream() does not wait for a new call: it returns the Check
      // call, if the filter still holds it, or null if it does not.
      auto check_call = WaitForCheckCall();
      if (check_call != nullptr) {
        check_call->MaybeSendStatusToClient(absl::CancelledError());
      }
    }
    transport_factory_.reset();
    if (stats_plugin_group_ != nullptr) {
      stats_plugin_group_.reset();
      stats_plugin_.reset();
      GlobalStatsPluginRegistryTestPeer::ResetGlobalStatsPluginRegistry();
    }
  }

  // The Check calls (fake authorization service) are opened on this
  // transport factory.
  const GrpcXdsServerTarget target_{"dns:///ext_authz.example.com",
                                    /*channel_creds_config=*/nullptr,
                                    /*call_creds_configs=*/{}};
  RefCountedPtr<FakeXdsTransportFactory> transport_factory_;
  // Set by AddStatsPlugin().
  std::shared_ptr<FakeStatsPlugin> stats_plugin_;
  // Set by AddStatsPlugin(). Held for the whole test, as a channel holds it via
  // its args: the filter's metrics are only visible to the stats plugin while
  // the group's collection scope is alive.
  std::shared_ptr<GlobalStatsPluginRegistry::StatsPluginGroup>
      stats_plugin_group_;
};

//
// Filter creation tests
//

FILTER_TEST(ExtAuthzFilterTest, CreateFailsWithoutConfig) {
  EXPECT_EQ(CreateFilterChain<ExtAuthzFilter>(ChannelArgs(), nullptr),
            absl::InvalidArgumentError("ext_authz filter config is missing"));
}

//
// Filter enablement tests (filter_enabled / deny_at_disable)
//

// When the filter is disabled, the RPC goes through without a Check call and
// counts as allowed and filter-disabled.
FILTER_TEST(ExtAuthzFilterTest, FilterDisabledAllows) {
  Init(ConfigBuilder().SetFilterEnabled(/*parts_per_million=*/0),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  EXPECT_EQ(WaitForCheckCall(), nullptr);
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/1, /*denied=*/0,
                                                   /*failed=*/0,
                                                   /*filter_disabled=*/1}));
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest, FilterDisabledWithDenyAtDisableFails) {
  Init(ConfigBuilder()
           .SetFilterEnabled(/*parts_per_million=*/0)
           .SetDenyAtDisable(true)
           .SetStatusOnError(absl::StatusCode::kUnavailable),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  EXPECT_FALSE(PullClientInitialMetadata(*backend).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError(kDisabledErrorMessage));
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/0, /*denied=*/1,
                                                   /*failed=*/0,
                                                   /*filter_disabled=*/1}));
  WaitForAllPendingWork();
}

// failure_mode_allow only covers failures to get a decision, so it does not
// stop deny_at_disable from failing the RPC.
FILTER_TEST(ExtAuthzFilterTest,
            FilterDisabledWithDenyAtDisableIgnoresFailureModeAllow) {
  Init(ConfigBuilder()
           .SetFilterEnabled(/*parts_per_million=*/0)
           .SetDenyAtDisable(true)
           .SetFailureModeAllow(true)
           .SetFailureModeAllowHeaderAdd(true)
           .SetStatusOnError(absl::StatusCode::kUnavailable));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  EXPECT_FALSE(PullClientInitialMetadata(*backend).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError(kDisabledErrorMessage));
  WaitForAllPendingWork();
}

//
// Check call failure tests (failure_mode_allow)
//

// The status of a failed Check call is not propagated: the RPC fails with
// status_on_error and counts as both failed and denied.
FILTER_TEST(ExtAuthzFilterTest, TransportFailureWithFailureModeDeny) {
  Init(ConfigBuilder().SetStatusOnError(absl::StatusCode::kUnavailable),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->SendResponse(absl::InternalError(kTransportErrorMessage));
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError(
                absl::StrCat("INTERNAL: ", kTransportErrorMessage)));
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/0, /*denied=*/1,
                                                   /*failed=*/1,
                                                   /*filter_disabled=*/0}));
  WaitForAllPendingWork();
}

// failure_mode_allow lets the RPC through (counting as both failed and
// allowed) but, without failure_mode_allow_header_add, does not tell the
// backend.
FILTER_TEST(ExtAuthzFilterTest, TransportFailureWithFailureModeAllow) {
  Init(ConfigBuilder().SetFailureModeAllow(true),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->SendResponse(absl::InternalError(kTransportErrorMessage));
  EXPECT_THAT(
      FinishPullClientInitialMetadata(pull),
      IsOkAndHolds(Pointee(LacksMetadataKey(kFailureModeAllowedHeaderKey))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/1, /*denied=*/0,
                                                   /*failed=*/1,
                                                   /*filter_disabled=*/0}));
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest,
            TransportFailureWithFailureModeAllowInjectsHeader) {
  Init(ConfigBuilder().SetFailureModeAllow(true).SetFailureModeAllowHeaderAdd(
      true));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->SendResponse(absl::InternalError(kTransportErrorMessage));
  EXPECT_THAT(
      FinishPullClientInitialMetadata(pull),
      IsOkAndHolds(Pointee(HasMetadataKeyValue(
          kFailureModeAllowedHeaderKey, kFailureModeAllowedHeaderValue))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// The authorization service ends the Check call with OK but never sends a
// CheckResponse.
FILTER_TEST(ExtAuthzFilterTest, NoResponseMessageWithFailureModeDeny) {
  Init(ConfigBuilder().SetStatusOnError(absl::StatusCode::kUnavailable));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->call().MaybeSendStatusToClient(absl::OkStatus());
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError("INTERNAL: No response message received"));
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest, NoResponseMessageWithFailureModeAllow) {
  Init(ConfigBuilder().SetFailureModeAllow(true).SetFailureModeAllowHeaderAdd(
      true));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->call().MaybeSendStatusToClient(absl::OkStatus());
  EXPECT_THAT(
      FinishPullClientInitialMetadata(pull),
      IsOkAndHolds(Pointee(HasMetadataKeyValue(
          kFailureModeAllowedHeaderKey, kFailureModeAllowedHeaderValue))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// A valid CheckResponse does not count if the Check call then fails: the
// call's status is checked before the response is used.
FILTER_TEST(ExtAuthzFilterTest, OkResponseThenCallFailureWithFailureModeDeny) {
  Init(ConfigBuilder().SetStatusOnError(absl::StatusCode::kUnavailable));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->call().SendMessageToClient(
      MakeOkCheckResponse().SerializeAsString());
  check_call->call().MaybeSendStatusToClient(
      absl::InternalError(kTransportErrorMessage));
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError(
                absl::StrCat("INTERNAL: ", kTransportErrorMessage)));
  WaitForAllPendingWork();
}

// As above, with failure_mode_allow: the RPC goes through as for any other
// failure, without the header mutations of the discarded CheckResponse.
FILTER_TEST(ExtAuthzFilterTest, OkResponseThenCallFailureWithFailureModeAllow) {
  Init(ConfigBuilder().SetFailureModeAllow(true).SetFailureModeAllowHeaderAdd(
      true));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  AddHeader(response.mutable_ok_response()->add_headers(), kCustomHeaderKey,
            kCustomHeaderValue);
  check_call->call().SendMessageToClient(response.SerializeAsString());
  check_call->call().MaybeSendStatusToClient(
      absl::InternalError(kTransportErrorMessage));
  EXPECT_THAT(FinishPullClientInitialMetadata(pull),
              IsOkAndHolds(Pointee(
                  AllOf(HasMetadataKeyValue(kFailureModeAllowedHeaderKey,
                                            kFailureModeAllowedHeaderValue),
                        LacksMetadataKey(kCustomHeaderKey)))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest, MalformedResponseWithFailureModeDeny) {
  Init(ConfigBuilder().SetStatusOnError(absl::StatusCode::kUnavailable));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->call().SendMessageToClient(kMalformedCheckResponse);
  check_call->call().MaybeSendStatusToClient(absl::OkStatus());
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError("INTERNAL: Failed to parse CheckResponse"));
  WaitForAllPendingWork();
}

// A CheckResponse that fails to parse is a failure, not a deny, so
// failure_mode_allow lets the call through.
FILTER_TEST(ExtAuthzFilterTest, MalformedResponseWithFailureModeAllow) {
  Init(ConfigBuilder().SetFailureModeAllow(true).SetFailureModeAllowHeaderAdd(
      true));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->call().SendMessageToClient(kMalformedCheckResponse);
  check_call->call().MaybeSendStatusToClient(absl::OkStatus());
  EXPECT_THAT(
      FinishPullClientInitialMetadata(pull),
      IsOkAndHolds(Pointee(HasMetadataKeyValue(
          kFailureModeAllowedHeaderKey, kFailureModeAllowedHeaderValue))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// Cancelling the RPC while the Check call is pending cancels the Check call
// once the RPC is destroyed: that drops the filter's pending
// OnClientInitialMetadata() promise, which holds the last ref to the Check
// call.
FILTER_TEST(ExtAuthzFilterTest, CancelWhileCheckPendingOrphansCheckCall) {
  Init(ConfigBuilder());
  std::optional<CallInitiator> client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  client->SpawnCancel();
  EXPECT_EQ(PullServerTrailingStatus(*client), absl::CancelledError());
  client.reset();
  backend.reset();
  event_engine()->TickUntilIdle();
  EXPECT_TRUE(check_call->call().IsOrphaned());
  WaitForAllPendingWork();
}

//
// OK response tests
//

FILTER_TEST(ExtAuthzFilterTest, OkResponseAllows) {
  Init(ConfigBuilder(),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/1, /*denied=*/0,
                                                   /*failed=*/0,
                                                   /*filter_disabled=*/0}));
  WaitForAllPendingWork();
}

// Per gRFC A92, CheckResponse.status alone decides whether the RPC is allowed,
// so a non-OK status denies the RPC even if ok_response is set. Without a
// denied_response, the RPC fails with the default denied status
// (PERMISSION_DENIED), and without a status message, the error has no
// ", error message: ..." suffix.
FILTER_TEST(ExtAuthzFilterTest, NonOkStatusWithOkResponseDenies) {
  Init(ConfigBuilder().SetStatusOnError(absl::StatusCode::kUnavailable));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response;
  response.mutable_status()->set_code(GRPC_STATUS_PERMISSION_DENIED);
  response.mutable_ok_response();
  check_call->SendResponse(response);
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::PermissionDeniedError("ExtAuthz request is denied"));
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest, OkResponseAdditionsBeforeRemovals) {
  Init(ConfigBuilder());
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  auto* ok = response.mutable_ok_response();
  AddHeader(ok->add_headers(), kCustomHeaderKey, kCustomHeaderValue);
  AddHeader(ok->add_headers(), kCustomHeaderKey2, kCustomHeaderValue2);
  ok->add_headers_to_remove(kCustomHeaderKey);
  check_call->SendResponse(response);
  EXPECT_THAT(FinishPullClientInitialMetadata(pull),
              IsOkAndHolds(Pointee(AllOf(
                  HasMetadataKeyValue(kCustomHeaderKey2, kCustomHeaderValue2),
                  LacksMetadataKey(kCustomHeaderKey)))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest, OkResponseModifyResponseHeaders) {
  Init(ConfigBuilder());
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  auto* ok = response.mutable_ok_response();
  AddHeader(ok->add_response_headers_to_add(), kCustomHeaderKey,
            kCustomHeaderValue);
  AddHeader(ok->add_response_headers_to_add(), kCustomHeaderKey2,
            kCustomHeaderValue2);
  check_call->SendResponse(response);
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerInitialMetadata(*backend, NewServerMetadata());
  EXPECT_THAT(
      PullServerInitialMetadata(client),
      IsOkAndHolds(Optional(Pointee(AllOf(
          HasMetadataKeyValue(kCustomHeaderKey, kCustomHeaderValue),
          HasMetadataKeyValue(kCustomHeaderKey2, kCustomHeaderValue2))))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_THAT(
      PullServerTrailingMetadata(client),
      IsOkAndHolds(Pointee(AllOf(HasMetadataResult(absl::OkStatus()),
                                 LacksMetadataKey(kCustomHeaderKey),
                                 LacksMetadataKey(kCustomHeaderKey2)))));
  WaitForAllPendingWork();
}

// response_headers_to_add is applied to the trailing metadata when the server
// replies with trailers-only.
FILTER_TEST(ExtAuthzFilterTest, TrailersOnlyAddsResponseHeadersToTrailers) {
  Init(ConfigBuilder());
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  AddHeader(response.mutable_ok_response()->add_response_headers_to_add(),
            kCustomHeaderKey, kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  ServerMetadataHandle trailers_only_md = NewServerMetadata();
  trailers_only_md->Set(GrpcTrailersOnly(), true);
  PushServerInitialMetadata(*backend, std::move(trailers_only_md));
  EXPECT_THAT(
      PullServerInitialMetadata(client),
      IsOkAndHolds(Optional(Pointee(LacksMetadataKey(kCustomHeaderKey)))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_THAT(PullServerTrailingMetadata(client),
              IsOkAndHolds(Pointee(AllOf(
                  HasMetadataResult(absl::OkStatus()),
                  HasMetadataKeyValue(kCustomHeaderKey, kCustomHeaderValue)))));
  WaitForAllPendingWork();
}

// response_headers_to_add is applied to the trailing metadata when the server
// sends trailing metadata without any initial metadata.
FILTER_TEST(ExtAuthzFilterTest,
            NoServerInitialMetadataAddsResponseHeadersToTrailers) {
  Init(ConfigBuilder());
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  AddHeader(response.mutable_ok_response()->add_response_headers_to_add(),
            kCustomHeaderKey, kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_THAT(PullServerTrailingMetadata(client),
              IsOkAndHolds(Pointee(AllOf(
                  HasMetadataResult(absl::OkStatus()),
                  HasMetadataKeyValue(kCustomHeaderKey, kCustomHeaderValue)))));
  WaitForAllPendingWork();
}

//
// Denied response tests
//

// The RPC fails with the denied response's status (not status_on_error), and
// the denied response's headers are added to the trailing metadata.
FILTER_TEST(ExtAuthzFilterTest, DeniedResponseFails) {
  Init(ConfigBuilder().SetStatusOnError(absl::StatusCode::kUnavailable),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeDeniedCheckResponse(
      kDeniedMessage, envoy::type::v3::StatusCode::Unauthorized);
  auto* denied = response.mutable_denied_response();
  AddHeader(denied->add_headers(), kCustomHeaderKey, kCustomHeaderValue);
  AddHeader(denied->add_headers(), kCustomHeaderKey2, kCustomHeaderValue2);
  check_call->SendResponse(response);
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_THAT(
      PullServerTrailingMetadata(client),
      IsOkAndHolds(Pointee(AllOf(
          HasMetadataResult(absl::UnauthenticatedError(kDeniedErrorMessage)),
          HasMetadataKeyValue(kCustomHeaderKey, kCustomHeaderValue),
          HasMetadataKeyValue(kCustomHeaderKey2, kCustomHeaderValue2)))));
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/0, /*denied=*/1,
                                                   /*failed=*/0,
                                                   /*filter_disabled=*/0}));
  WaitForAllPendingWork();
}

// failure_mode_allow only covers failures to get a decision. A real deny from
// the authorization service must still fail the call.
FILTER_TEST(ExtAuthzFilterTest, DeniedResponseWithFailureModeAllowStillDenies) {
  Init(ConfigBuilder()
           .SetFailureModeAllow(true)
           .SetFailureModeAllowHeaderAdd(true)
           .SetStatusOnError(absl::StatusCode::kUnavailable));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->SendResponse(MakeDeniedCheckResponse(
      kDeniedMessage, envoy::type::v3::StatusCode::Unauthorized));
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnauthenticatedError(kDeniedErrorMessage));
  WaitForAllPendingWork();
}

//
// Header mutation rules tests
//

FILTER_TEST(ExtAuthzFilterTest,
            DisallowedRequestHeaderMutationFailureModeDeny) {
  Init(ConfigBuilder()
           .SetStatusOnError(absl::StatusCode::kUnavailable)
           .SetHeaderMutationRules(MakeDisallowAllRules(
               /*disallow_is_error=*/true)),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  AddHeader(response.mutable_ok_response()->add_headers(), kCustomHeaderKey,
            kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError(absl::StrCat(
                "INTERNAL: ", kForbiddenHeaderMutationErrorMessage)));
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/0, /*denied=*/1,
                                                   /*failed=*/1,
                                                   /*filter_disabled=*/0}));
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest,
            DisallowedRequestHeaderMutationFailureModeAllow) {
  Init(ConfigBuilder()
           .SetFailureModeAllow(true)
           .SetFailureModeAllowHeaderAdd(true)
           .SetHeaderMutationRules(MakeDisallowAllRules(
               /*disallow_is_error=*/true)),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  AddHeader(response.mutable_ok_response()->add_headers(), kCustomHeaderKey,
            kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_THAT(FinishPullClientInitialMetadata(pull),
              IsOkAndHolds(Pointee(
                  AllOf(HasMetadataKeyValue(kFailureModeAllowedHeaderKey,
                                            kFailureModeAllowedHeaderValue),
                        LacksMetadataKey(kCustomHeaderKey)))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/1, /*denied=*/0,
                                                   /*failed=*/1,
                                                   /*filter_disabled=*/0}));
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest, DisallowedRequestHeaderRemovalFailureModeDeny) {
  Init(ConfigBuilder()
           .SetStatusOnError(absl::StatusCode::kUnavailable)
           .SetHeaderMutationRules(
               MakeDisallowAllRules(/*disallow_is_error=*/true)));
  CallInitiator client = StartCall(
      NewClientMetadata({{kCustomHeaderKey, kCustomHeaderValue}}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  response.mutable_ok_response()->add_headers_to_remove(kCustomHeaderKey);
  check_call->SendResponse(response);
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError(
                "INTERNAL: Forbidden header removal: x-custom-header"));
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest,
            DisallowedRequestHeaderRemovalFailureModeAllow) {
  Init(ConfigBuilder()
           .SetFailureModeAllow(true)
           .SetFailureModeAllowHeaderAdd(true)
           .SetHeaderMutationRules(
               MakeDisallowAllRules(/*disallow_is_error=*/true)));
  CallInitiator client = StartCall(
      NewClientMetadata({{kCustomHeaderKey, kCustomHeaderValue}}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  response.mutable_ok_response()->add_headers_to_remove(kCustomHeaderKey);
  check_call->SendResponse(response);
  EXPECT_THAT(FinishPullClientInitialMetadata(pull),
              IsOkAndHolds(Pointee(AllOf(
                  HasMetadataKeyValue(kFailureModeAllowedHeaderKey,
                                      kFailureModeAllowedHeaderValue),
                  HasMetadataKeyValue(kCustomHeaderKey, kCustomHeaderValue)))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest,
            DisallowedResponseHeaderMutationFailureModeDeny) {
  Init(ConfigBuilder()
           .SetStatusOnError(absl::StatusCode::kUnavailable)
           .SetHeaderMutationRules(
               MakeDisallowAllRules(/*disallow_is_error=*/true)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  AddHeader(response.mutable_ok_response()->add_response_headers_to_add(),
            kCustomHeaderKey, kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError(absl::StrCat(
                "INTERNAL: ", kForbiddenHeaderMutationErrorMessage)));
  WaitForAllPendingWork();
}

// Like any other failure to get a valid decision, a disallowed response header
// mutation allows the call when failure_mode_allow is set. The response
// header is not added.
FILTER_TEST(ExtAuthzFilterTest,
            DisallowedResponseHeaderMutationFailureModeAllow) {
  Init(ConfigBuilder()
           .SetFailureModeAllow(true)
           .SetFailureModeAllowHeaderAdd(true)
           .SetHeaderMutationRules(
               MakeDisallowAllRules(/*disallow_is_error=*/true)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  AddHeader(response.mutable_ok_response()->add_response_headers_to_add(),
            kCustomHeaderKey, kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_THAT(
      FinishPullClientInitialMetadata(pull),
      IsOkAndHolds(Pointee(HasMetadataKeyValue(
          kFailureModeAllowedHeaderKey, kFailureModeAllowedHeaderValue))));
  PushServerInitialMetadata(*backend, NewServerMetadata());
  EXPECT_THAT(
      PullServerInitialMetadata(client),
      IsOkAndHolds(Optional(Pointee(LacksMetadataKey(kCustomHeaderKey)))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest,
            DisallowedDeniedResponseHeaderMutationFailureModeDeny) {
  Init(ConfigBuilder()
           .SetStatusOnError(absl::StatusCode::kUnavailable)
           .SetHeaderMutationRules(MakeDisallowAllRules(
               /*disallow_is_error=*/true)),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeDeniedCheckResponse(
      kDeniedMessage, envoy::type::v3::StatusCode::Unauthorized);
  AddHeader(response.mutable_denied_response()->add_headers(), kCustomHeaderKey,
            kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_EQ(PullServerTrailingStatus(client),
            absl::UnavailableError(absl::StrCat(
                "INTERNAL: ", kForbiddenHeaderMutationErrorMessage)));
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/0, /*denied=*/1,
                                                   /*failed=*/1,
                                                   /*filter_disabled=*/0}));
  WaitForAllPendingWork();
}

// A disallowed trailer mutation on a denied response counts as a failure to
// get a valid decision, so failure_mode_allow allows the call.
FILTER_TEST(ExtAuthzFilterTest,
            DisallowedDeniedResponseHeaderMutationFailureModeAllow) {
  Init(ConfigBuilder()
           .SetFailureModeAllow(true)
           .SetFailureModeAllowHeaderAdd(true)
           .SetHeaderMutationRules(MakeDisallowAllRules(
               /*disallow_is_error=*/true)),
       AddStatsPlugin(ChannelArgs().Set(GRPC_ARG_SERVER_URI, kServerUri)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeDeniedCheckResponse(
      kDeniedMessage, envoy::type::v3::StatusCode::Unauthorized);
  AddHeader(response.mutable_denied_response()->add_headers(), kCustomHeaderKey,
            kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_THAT(
      FinishPullClientInitialMetadata(pull),
      IsOkAndHolds(Pointee(HasMetadataKeyValue(
          kFailureModeAllowedHeaderKey, kFailureModeAllowedHeaderValue))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_THAT(PullServerTrailingMetadata(client),
              IsOkAndHolds(Pointee(AllOf(HasMetadataResult(absl::OkStatus()),
                                         LacksMetadataKey(kCustomHeaderKey)))));
  EXPECT_THAT(
      stats_plugin(),
      HasClientMetrics(kServerUri, ExtAuthzMetrics{/*allowed=*/1, /*denied=*/0,
                                                   /*failed=*/1,
                                                   /*filter_disabled=*/0}));
  WaitForAllPendingWork();
}

// All mutations are checked before any are applied, so when one of them is
// disallowed, the allowed ones are not applied either.
FILTER_TEST(ExtAuthzFilterTest,
            DisallowedMutationPreventsAllMutationsWithFailureModeAllow) {
  // With only disallow_is_error set, the rules allow every mutation except
  // those that gRPC never allows, such as removing "host", and fail on those.
  HeaderMutationRules rules;
  rules.disallow_is_error = true;
  Init(ConfigBuilder()
           .SetFailureModeAllow(true)
           .SetFailureModeAllowHeaderAdd(true)
           .SetHeaderMutationRules(std::move(rules)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  auto* ok = response.mutable_ok_response();
  AddHeader(ok->add_headers(), kCustomHeaderKey, kCustomHeaderValue);
  ok->add_headers_to_remove("host");
  AddHeader(ok->add_response_headers_to_add(), kCustomHeaderKey2,
            kCustomHeaderValue2);
  check_call->SendResponse(response);
  EXPECT_THAT(FinishPullClientInitialMetadata(pull),
              IsOkAndHolds(Pointee(
                  AllOf(HasMetadataKeyValue(kFailureModeAllowedHeaderKey,
                                            kFailureModeAllowedHeaderValue),
                        LacksMetadataKey(kCustomHeaderKey)))));
  PushServerInitialMetadata(*backend, NewServerMetadata());
  EXPECT_THAT(
      PullServerInitialMetadata(client),
      IsOkAndHolds(Optional(Pointee(LacksMetadataKey(kCustomHeaderKey2)))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// With disallow_is_error=false, disallowed mutations on an OK response are
// skipped, and are not treated as a failure: even with failure_mode_allow,
// the failure header is not added.
FILTER_TEST(ExtAuthzFilterTest, DisallowedMutationsIgnoredOnOkResponse) {
  Init(ConfigBuilder()
           .SetFailureModeAllow(true)
           .SetFailureModeAllowHeaderAdd(true)
           .SetHeaderMutationRules(
               MakeDisallowAllRules(/*disallow_is_error=*/false)));
  CallInitiator client = StartCall(
      NewClientMetadata({{kCustomHeaderKey2, kCustomHeaderValue2}}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeOkCheckResponse();
  auto* ok = response.mutable_ok_response();
  AddHeader(ok->add_headers(), kCustomHeaderKey, kCustomHeaderValue);
  ok->add_headers_to_remove(kCustomHeaderKey2);
  AddHeader(ok->add_response_headers_to_add(), kCustomHeaderKey,
            kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_THAT(FinishPullClientInitialMetadata(pull),
              IsOkAndHolds(Pointee(AllOf(
                  LacksMetadataKey(kCustomHeaderKey),
                  HasMetadataKeyValue(kCustomHeaderKey2, kCustomHeaderValue2),
                  LacksMetadataKey(kFailureModeAllowedHeaderKey)))));
  PushServerInitialMetadata(*backend, NewServerMetadata());
  EXPECT_THAT(
      PullServerInitialMetadata(client),
      IsOkAndHolds(Optional(Pointee(LacksMetadataKey(kCustomHeaderKey)))));
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// With disallow_is_error=false, disallowed headers on a denied response are
// skipped and the deny status is kept.
FILTER_TEST(ExtAuthzFilterTest, DisallowedMutationsIgnoredOnDeniedResponse) {
  Init(ConfigBuilder()
           .SetStatusOnError(absl::StatusCode::kUnavailable)
           .SetHeaderMutationRules(
               MakeDisallowAllRules(/*disallow_is_error=*/false)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  CheckResponse response = MakeDeniedCheckResponse(
      kDeniedMessage, envoy::type::v3::StatusCode::Unauthorized);
  AddHeader(response.mutable_denied_response()->add_headers(), kCustomHeaderKey,
            kCustomHeaderValue);
  check_call->SendResponse(response);
  EXPECT_FALSE(FinishPullClientInitialMetadata(pull).ok());
  EXPECT_THAT(
      PullServerTrailingMetadata(client),
      IsOkAndHolds(Pointee(AllOf(
          HasMetadataResult(absl::UnauthenticatedError(kDeniedErrorMessage)),
          LacksMetadataKey(kCustomHeaderKey)))));
  WaitForAllPendingWork();
}

//
// CheckRequest tests
//

FILTER_TEST(ExtAuthzFilterTest, CheckRequestHasCallPath) {
  Init(ConfigBuilder());
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  const CheckRequest& request = check_call->request();
  EXPECT_EQ(request.attributes().request().http().path(), kPath);
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// Only the headers matching allowed_headers are sent to the authorization
// service.
FILTER_TEST(ExtAuthzFilterTest, HeaderMapContainsOnlyAllowedHeaders) {
  Init(ConfigBuilder().AddAllowedHeader(kCustomHeaderKey));
  CallInitiator client =
      StartCall(NewClientMetadata({{kCustomHeaderKey, kCustomHeaderValue},
                                   {kCustomHeaderKey2, kCustomHeaderValue2}},
                                  kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  const CheckRequest& request = check_call->request();
  EXPECT_THAT(request.attributes().request().http().header_map().headers(),
              ElementsAre(AllOf(
                  Property(&HeaderValue::key, kCustomHeaderKey),
                  Property(&HeaderValue::raw_value, kCustomHeaderValue))));
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// Headers matching disallowed_headers are not sent to the authorization
// service.
FILTER_TEST(ExtAuthzFilterTest, HeaderMapOmitsDisallowedHeaders) {
  Init(ConfigBuilder().AddDisallowedHeader(kCustomHeaderKey2));
  CallInitiator client =
      StartCall(NewClientMetadata({{kCustomHeaderKey, kCustomHeaderValue},
                                   {kCustomHeaderKey2, kCustomHeaderValue2}},
                                  kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  const CheckRequest& request = check_call->request();
  const auto& headers =
      request.attributes().request().http().header_map().headers();
  EXPECT_THAT(headers, Contains(Property(&HeaderValue::key, kCustomHeaderKey)));
  EXPECT_THAT(headers,
              Not(Contains(Property(&HeaderValue::key, kCustomHeaderKey2))));
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// The same connection information is present in the channel args on the
// client side, but per gRFC A92 it must not be reported there.
FILTER_TEST(ExtAuthzFilterTest, ClientCallOmitsSourceAndDestination) {
  Init(ConfigBuilder(),
       ChannelArgs()
           .Set(GRPC_ARG_ENDPOINT_PEER_ADDRESS, kPeerAddressUri)
           .Set(GRPC_ARG_ENDPOINT_LOCAL_ADDRESS, kLocalAddressUri)
           .SetObject(MakeAuthContext(kUriSan, kLocalPrincipal)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  const CheckRequest& request = check_call->request();
  EXPECT_TRUE(request.has_attributes());
  const auto& attr = request.attributes();
  EXPECT_TRUE(attr.has_request());
  EXPECT_FALSE(attr.has_source());
  EXPECT_FALSE(attr.has_destination());
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

//
// Server-side tests
//
// The filter behaves the same on the client and server, except that on the
// server it records metrics in the server telemetry domain and populates
// AttributeContext.source and .destination from the connection.
//

FILTER_TEST(ExtAuthzFilterTest, ServerSideMetrics) {
  Init(ConfigBuilder(), AddStatsPlugin(ChannelArgs().Set(
                            GRPC_ARG_IS_SERVER_FILTER_STACK, true)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  // The server metrics have no labels. Only allowed_rpcs was incremented.
  EXPECT_THAT(stats_plugin(),
              HasServerMetrics(ExtAuthzMetrics{/*allowed=*/1, /*denied=*/0,
                                               /*failed=*/0,
                                               /*filter_disabled=*/0}));
  EXPECT_EQ(stats_plugin()->GetUInt64MetricValueByName(
                "grpc.client_ext_authz.allowed_rpcs", {kServerUri}),
            std::nullopt);
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest, ServerSidePopulatesSourceAndDestination) {
  Init(ConfigBuilder(), ServerArgs(kPeerAddressUri, kLocalAddressUri,
                                   MakeAuthContext(kUriSan, kLocalPrincipal)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  const CheckRequest& request = check_call->request();
  const auto& attr = request.attributes();
  EXPECT_EQ(attr.source().principal(), kUriSan);
  EXPECT_EQ(attr.source().address().socket_address().address(),
            kPeerAddressHost);
  EXPECT_EQ(attr.source().address().socket_address().port_value(), 1234);
  // The destination principal comes from this endpoint's own certificate.
  EXPECT_EQ(attr.destination().principal(), kLocalPrincipal);
  EXPECT_EQ(attr.destination().address().socket_address().address(),
            kLocalAddressHost);
  EXPECT_EQ(attr.destination().address().socket_address().port_value(), 5678);
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

FILTER_TEST(ExtAuthzFilterTest,
            ServerSideIncludesPeerCertificateWhenConfigured) {
  auto auth_context = MakeAuthContext(kUriSan, kLocalPrincipal);
  auth_context->add_cstring_property(GRPC_X509_PEM_CERT_PROPERTY_NAME,
                                     kPemCert);
  Init(ConfigBuilder().SetIncludePeerCertificate(true),
       ServerArgs(kPeerAddressUri, kLocalAddressUri, std::move(auth_context)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  const CheckRequest& request = check_call->request();
  EXPECT_EQ(request.attributes().source().certificate(),
            "-----BEGIN%20CERTIFICATE-----%0A"
            "abc%3D%0A"
            "-----END%20CERTIFICATE-----%0A");
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// The peer certificate is sent only when the config asks for it, even if the
// connection has one.
FILTER_TEST(ExtAuthzFilterTest, ServerSideOmitsPeerCertificateByDefault) {
  auto auth_context = MakeAuthContext(kUriSan, kLocalPrincipal);
  auth_context->add_cstring_property(GRPC_X509_PEM_CERT_PROPERTY_NAME,
                                     kPemCert);
  Init(ConfigBuilder(),
       ServerArgs(kPeerAddressUri, kLocalAddressUri, std::move(auth_context)));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  const CheckRequest& request = check_call->request();
  EXPECT_TRUE(request.attributes().has_source());
  EXPECT_THAT(request.attributes().source().certificate(), IsEmpty());
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

// A connection need not have an auth context; addresses are still reported.
FILTER_TEST(ExtAuthzFilterTest, ServerSideWithoutAuthContext) {
  Init(ConfigBuilder().SetIncludePeerCertificate(true),
       ServerArgs(kPeerAddressUri, kLocalAddressUri, /*auth_context=*/nullptr));
  CallInitiator client = StartCall(NewClientMetadata({}, kPath));
  std::optional<CallHandler> backend = GetNextHandler();
  ASSERT_TRUE(backend.has_value());
  auto pull = StartPullClientInitialMetadata(*backend);
  auto check_call = WaitForExtAuthzRequest();
  ASSERT_TRUE(check_call.has_value());
  const CheckRequest& request = check_call->request();
  const auto& attr = request.attributes();
  EXPECT_THAT(attr.source().principal(), IsEmpty());
  EXPECT_THAT(attr.source().certificate(), IsEmpty());
  EXPECT_THAT(attr.destination().principal(), IsEmpty());
  EXPECT_EQ(attr.source().address().socket_address().address(),
            kPeerAddressHost);
  EXPECT_EQ(attr.destination().address().socket_address().address(),
            kLocalAddressHost);
  check_call->SendResponse(MakeOkCheckResponse());
  EXPECT_TRUE(FinishPullClientInitialMetadata(pull).ok());
  PushServerTrailingMetadata(*backend,
                             ServerMetadataFromStatus(GRPC_STATUS_OK));
  EXPECT_EQ(PullServerTrailingStatus(client), absl::OkStatus());
  WaitForAllPendingWork();
}

}  // namespace
}  // namespace grpc_core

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

#include "src/core/ext/filters/rbac/rbac_filter.h"

#include <grpc/grpc_security_constants.h>

#include <map>
#include <optional>
#include <string>
#include <utility>

#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/channel/promise_based_filter.h"
#include "src/core/lib/security/authorization/rbac_policy.h"
#include "src/core/lib/surface/connection_context.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/transport/auth_context.h"
#include "src/core/util/matchers.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/unique_type_name.h"
#include "test/core/filters/filter_matchers.h"
#include "test/core/filters/filter_test_v2.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace {

class FakeTransport final : public Transport {
 public:
  FilterStackTransport* filter_stack_transport() override { return nullptr; }
  ClientTransport* client_transport() override { return nullptr; }
  ServerTransport* server_transport() override { return nullptr; }
  absl::string_view GetTransportName() const override { return "fake"; }
  void SetPollset(grpc_stream*, grpc_pollset*) override {}
  void SetPollsetSet(grpc_stream*, grpc_pollset_set*) override {}
  void PerformOp(grpc_transport_op*) override {}
  void Orphan() override {}
  RefCountedPtr<channelz::SocketNode> GetSocketNode() const override {
    return nullptr;
  }
  void StartWatch(RefCountedPtr<StateWatcher>) override {}
  void StopWatch(RefCountedPtr<StateWatcher>) override {}
};

class LifetimeTracker {
 public:
  explicit LifetimeTracker(bool* destroyed) : destroyed_(destroyed) {}
  ~LifetimeTracker() { *destroyed_ = true; }

 private:
  bool* destroyed_;
};

}  // namespace

template <>
struct ConnectionContextProperty<LifetimeTracker> {};

namespace {

class WrongFilterConfig final : public FilterConfig {
 public:
  static UniqueTypeName Type() {
    return GRPC_UNIQUE_TYPE_NAME_HERE("wrong_filter_config");
  }
  UniqueTypeName type() const override { return Type(); }
  bool Equals(const FilterConfig& other) const override {
    return type() == other.type();
  }
  std::string ToString() const override { return "wrong_filter_config"; }
};

class RbacFilterTest : public FilterTestV2<RbacFilter> {
 protected:
  static RefCountedPtr<const FilterConfig> MakeAllowPrincipalConfig(
      absl::string_view expected_principal) {
    auto matcher =
        StringMatcher::Create(StringMatcher::Type::kExact, expected_principal);
    auto config = MakeRefCounted<RbacFilter::Config>();
    std::map<std::string, Rbac::Policy> policies;
    policies.emplace("allow_principal",
                     Rbac::Policy(Rbac::Permission::MakeAnyPermission(),
                                  Rbac::Principal::MakeAuthenticatedPrincipal(
                                      std::move(*matcher))));
    config->rbac = Rbac("test_rbac", Rbac::Action::kAllow, std::move(policies));
    return config;
  }

  static RefCountedPtr<grpc_auth_context> MakeAuthContext(
      absl::string_view peer_uri, bool* destroyed) {
    auto auth_context = MakeRefCounted<grpc_auth_context>(nullptr);
    EXPECT_TRUE(
        auth_context->connection_context()->EmplaceIfUnset<LifetimeTracker>(
            destroyed));
    absl::string_view transport_security_type =
        GRPC_SSL_TRANSPORT_SECURITY_TYPE;
    auth_context->add_property(GRPC_TRANSPORT_SECURITY_TYPE_PROPERTY_NAME,
                               transport_security_type.data(),
                               transport_security_type.size());
    auth_context->add_property(GRPC_PEER_URI_PROPERTY_NAME, peer_uri.data(),
                               peer_uri.size());
    return auth_context;
  }

  FakeTransport transport_;
};

TEST_F(RbacFilterTest, CreateFailsWithoutAuthContext) {
  auto config = MakeAllowPrincipalConfig("spiffe://example.com/client");
  auto channel =
      MakeChannel(ChannelArgs().SetObject(&transport_), std::move(config));
  EXPECT_FALSE(channel.ok());
}

TEST_F(RbacFilterTest, CreateFailsWithoutTransport) {
  bool auth_context_destroyed = false;
  auto config = MakeAllowPrincipalConfig("spiffe://example.com/client");
  auto channel =
      MakeChannel(ChannelArgs().SetObject(MakeAuthContext(
                      "spiffe://example.com/client", &auth_context_destroyed)),
                  std::move(config));
  EXPECT_FALSE(channel.ok());
  EXPECT_TRUE(auth_context_destroyed);
}

TEST_F(RbacFilterTest, CreateFailsWithoutConfig) {
  bool auth_context_destroyed = false;
  auto channel =
      MakeChannel(ChannelArgs()
                      .SetObject(&transport_)
                      .SetObject(MakeAuthContext("spiffe://example.com/client",
                                                 &auth_context_destroyed)),
                  nullptr);
  EXPECT_FALSE(channel.ok());
  EXPECT_TRUE(auth_context_destroyed);
}

TEST_F(RbacFilterTest, CreateFailsWithWrongConfigType) {
  bool auth_context_destroyed = false;
  auto channel =
      MakeChannel(ChannelArgs()
                      .SetObject(&transport_)
                      .SetObject(MakeAuthContext("spiffe://example.com/client",
                                                 &auth_context_destroyed)),
                  MakeRefCounted<WrongFilterConfig>());
  EXPECT_FALSE(channel.ok());
  EXPECT_TRUE(auth_context_destroyed);
}

TEST_F(RbacFilterTest, AllowsMatchingPrincipalAfterChannelArgsReleased) {
  constexpr absl::string_view kPeerUri = "spiffe://example.com/allowed";
  bool auth_context_destroyed = false;
  std::optional<Channel> channel;
  {
    auto config = MakeAllowPrincipalConfig(kPeerUri);
    ChannelArgs args =
        ChannelArgs()
            .SetObject(&transport_)
            .SetObject(MakeAuthContext(kPeerUri, &auth_context_destroyed));
    absl::StatusOr<Channel> created = MakeChannel(args, std::move(config));
    ASSERT_TRUE(created.ok()) << created.status();
    channel.emplace(std::move(*created));
  }

  {
    Call call(*channel);
    EXPECT_EVENT(Started(&call, ::testing::_));
    call.Start(call.NewClientMetadata());
    call.FinishNextFilter(call.NewServerMetadata({{"grpc-status", "0"}}));
    EXPECT_EVENT(Finished(&call, HasMetadataResult(absl::OkStatus())));
    Step();
  }

  EXPECT_FALSE(auth_context_destroyed);
  channel.reset();
  EXPECT_TRUE(auth_context_destroyed);
}

TEST_F(RbacFilterTest, DeniesNonMatchingPrincipalAfterChannelArgsReleased) {
  bool auth_context_destroyed = false;
  std::optional<Channel> channel;
  {
    auto config = MakeAllowPrincipalConfig("spiffe://example.com/allowed");
    ChannelArgs args =
        ChannelArgs()
            .SetObject(&transport_)
            .SetObject(MakeAuthContext("spiffe://example.com/other",
                                       &auth_context_destroyed));
    absl::StatusOr<Channel> created = MakeChannel(args, std::move(config));
    ASSERT_TRUE(created.ok()) << created.status();
    channel.emplace(std::move(*created));
  }

  {
    Call call(*channel);
    call.Start(call.NewClientMetadata());
    EXPECT_EVENT(Finished(&call, HasMetadataResult(absl::PermissionDeniedError(
                                     "Unauthorized RPC rejected"))));
    Step();
  }

  EXPECT_FALSE(auth_context_destroyed);
  channel.reset();
  EXPECT_TRUE(auth_context_destroyed);
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

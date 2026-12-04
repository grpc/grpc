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

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <grpc/event_engine/event_engine.h>
#include <grpc/impl/channel_arg_names.h>

#include "src/core/config/config_vars.h"
#include "src/core/config/core_configuration.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/default_event_engine.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/load_balancing/grpclb/grpclb_balancer_addresses.h"
#include "src/core/resolver/resolver.h"
#include "src/core/resolver/resolver_factory.h"
#include "src/core/resolver/resolver_registry.h"
#include "src/core/util/orphanable.h"
#include "src/core/util/sync.h"
#include "src/core/util/uri.h"
#include "src/core/util/work_serializer.h"
#include "test/core/event_engine/mock_event_engine.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"

using ::grpc_event_engine::experimental::EventEngine;
using ::grpc_event_engine::experimental::GetDefaultEventEngine;
using ::grpc_event_engine::experimental::MockEventEngine;
using ::grpc_event_engine::experimental::URIToResolvedAddress;

static std::shared_ptr<grpc_core::WorkSerializer>* g_work_serializer;

class TestResultHandler : public grpc_core::Resolver::ResultHandler {
  void ReportResult(grpc_core::Resolver::Result /*result*/) override {}
};

static void test_succeeds(grpc_core::ResolverFactory* factory,
                          const char* string) {
  VLOG(2) << "test: '" << string << "' should be valid for '"
          << factory->scheme() << "'";
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri = grpc_core::URI::Parse(string);
  if (!uri.ok()) {
    FAIL() << "Error: " << uri.status().ToString();
  }
  grpc_core::ResolverArgs args;
  args.uri = std::move(*uri);
  args.work_serializer = *g_work_serializer;
  args.result_handler = std::make_unique<TestResultHandler>();
  args.args = args.args.SetObject(GetDefaultEventEngine());
  grpc_core::OrphanablePtr<grpc_core::Resolver> resolver =
      factory->CreateResolver(std::move(args));
  ASSERT_NE(resolver, nullptr);
}

static void test_fails(grpc_core::ResolverFactory* factory,
                       const char* string) {
  VLOG(2) << "test: '" << string << "' should be invalid for '"
          << factory->scheme() << "'";
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri = grpc_core::URI::Parse(string);
  if (!uri.ok()) {
    FAIL() << "Error: " << uri.status().ToString();
  }
  grpc_core::ResolverArgs args;
  args.uri = std::move(*uri);
  args.work_serializer = *g_work_serializer;
  args.result_handler = std::make_unique<TestResultHandler>();
  args.args = args.args.SetObject(GetDefaultEventEngine());
  grpc_core::OrphanablePtr<grpc_core::Resolver> resolver =
      factory->CreateResolver(std::move(args));
  ASSERT_EQ(resolver, nullptr);
}

TEST(DnsResolverTest, MainTest) {
  auto work_serializer = std::make_shared<grpc_core::WorkSerializer>(
      grpc_event_engine::experimental::GetDefaultEventEngine());
  g_work_serializer = &work_serializer;

  grpc_core::ResolverFactory* dns = grpc_core::CoreConfiguration::Get()
                                        .resolver_registry()
                                        .LookupResolverFactory("dns");

  test_succeeds(dns, "dns:10.2.1.1");
  test_succeeds(dns, "dns:10.2.1.1:1234");
  test_succeeds(dns, "dns:www.google.com");
  test_succeeds(dns, "dns:///www.google.com");
  if (grpc_core::ConfigVars::Get().DnsResolver() == "native") {
    test_fails(dns, "dns://8.8.8.8/8.8.8.8:8888");
  } else {
    test_succeeds(dns, "dns://8.8.8.8/8.8.8.8:8888");
  }
}

namespace {

// A fake EventEngine::DNSResolver that returns canned answers only when the
// test drives it. Invoking a lookup callback synchronously from inside a
// Lookup* call would complete the request before the SRV lookup is issued,
// so callbacks are stored and run explicitly by the test.
class FakeDnsResolver : public EventEngine::DNSResolver {
 public:
  void LookupHostname(LookupHostnameCallback on_resolve,
                      absl::string_view name,
                      absl::string_view /*default_port*/) override {
    grpc_core::MutexLock lock(mu_);
    hostname_names_.push_back(std::string(name));
    hostname_callbacks_.push_back(std::move(on_resolve));
  }

  void LookupSRV(LookupSRVCallback on_resolve,
                 absl::string_view name) override {
    grpc_core::MutexLock lock(mu_);
    srv_names_.push_back(std::string(name));
    srv_callbacks_.push_back(std::move(on_resolve));
  }

  void LookupTXT(LookupTXTCallback on_resolve,
                 absl::string_view /*name*/) override {
    grpc_core::MutexLock lock(mu_);
    txt_callbacks_.push_back(std::move(on_resolve));
  }

  std::vector<std::string> hostname_names() {
    grpc_core::MutexLock lock(mu_);
    return hostname_names_;
  }

  std::vector<std::string> srv_names() {
    grpc_core::MutexLock lock(mu_);
    return srv_names_;
  }

  // Runs the next stored hostname callback with the given addresses.
  void ResolveHostname(
      absl::StatusOr<std::vector<EventEngine::ResolvedAddress>> addresses) {
    LookupHostnameCallback callback;
    {
      grpc_core::MutexLock lock(mu_);
      EXPECT_FALSE(hostname_callbacks_.empty());
      if (hostname_callbacks_.empty()) return;
      callback = std::move(hostname_callbacks_.front());
      hostname_callbacks_.erase(hostname_callbacks_.begin());
    }
    callback(std::move(addresses));
  }

  // Runs the next stored SRV callback with the given records.
  void ResolveSRV(
      absl::StatusOr<std::vector<EventEngine::DNSResolver::SRVRecord>>
          records) {
    LookupSRVCallback callback;
    {
      grpc_core::MutexLock lock(mu_);
      EXPECT_FALSE(srv_callbacks_.empty());
      if (srv_callbacks_.empty()) return;
      callback = std::move(srv_callbacks_.front());
      srv_callbacks_.erase(srv_callbacks_.begin());
    }
    callback(std::move(records));
  }

 private:
  grpc_core::Mutex mu_;
  std::vector<LookupHostnameCallback> hostname_callbacks_
      ABSL_GUARDED_BY(mu_);
  std::vector<std::string> hostname_names_ ABSL_GUARDED_BY(mu_);
  std::vector<LookupSRVCallback> srv_callbacks_ ABSL_GUARDED_BY(mu_);
  std::vector<std::string> srv_names_ ABSL_GUARDED_BY(mu_);
  std::vector<LookupTXTCallback> txt_callbacks_ ABSL_GUARDED_BY(mu_);
};

class CapturingResultHandler : public grpc_core::Resolver::ResultHandler {
 public:
  void ReportResult(grpc_core::Resolver::Result result) override {
    grpc_core::MutexLock lock(mu_);
    result_ = std::move(result);
    notification_.Notify();
  }

  grpc_core::Resolver::Result WaitForResult() {
    EXPECT_TRUE(notification_.WaitForNotificationWithTimeout(
        absl::Seconds(5 * grpc_test_slowdown_factor())));
    grpc_core::MutexLock lock(mu_);
    return std::move(result_);
  }

 private:
  grpc_core::Mutex mu_;
  grpc_core::Resolver::Result result_ ABSL_GUARDED_BY(mu_);
  absl::Notification notification_;
};

}  // namespace

TEST(DnsResolverTest, SrvBalancerAuthorityPinnedToTarget) {
  // SRV answers for test.invalid point at a foreign balancer host. The
  // balancer channel must still verify against the original target: the
  // SRV host is the balancer to dial, never the TLS identity.
  auto mock_engine =
      std::make_shared<testing::NiceMock<MockEventEngine>>();
  auto fake_dns = std::make_unique<FakeDnsResolver>();
  FakeDnsResolver* fake_dns_ptr = fake_dns.get();
  EXPECT_CALL(*mock_engine, GetDNSResolver(testing::_))
      .WillOnce(testing::Return(testing::ByMove(
          absl::StatusOr<std::unique_ptr<EventEngine::DNSResolver>>(
              std::move(fake_dns)))));
  auto work_serializer = std::make_shared<grpc_core::WorkSerializer>(
      grpc_event_engine::experimental::GetDefaultEventEngine());
  auto* result_handler = new CapturingResultHandler();
  grpc_core::ResolverFactory* dns =
      grpc_core::CoreConfiguration::Get()
          .resolver_registry()
          .LookupResolverFactory("dns");
  ASSERT_NE(dns, nullptr);
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri =
      grpc_core::URI::Parse("dns:///test.invalid");
  ASSERT_TRUE(uri.ok());
  grpc_core::ResolverArgs args;
  args.uri = std::move(*uri);
  args.work_serializer = work_serializer;
  args.result_handler =
      std::unique_ptr<grpc_core::Resolver::ResultHandler>(result_handler);
  args.args = grpc_core::ChannelArgs()
                  .SetObject(std::shared_ptr<EventEngine>(mock_engine))
                  .Set(GRPC_ARG_DNS_ENABLE_SRV_QUERIES, 1);
  grpc_core::OrphanablePtr<grpc_core::Resolver> resolver =
      dns->CreateResolver(std::move(args));
  ASSERT_NE(resolver, nullptr);
  // Start resolution on the WorkSerializer and wait for the lookups to be
  // issued before driving the fake DNS answers.
  absl::Notification started;
  work_serializer->Run([resolver = resolver.get(), &started]() {
    resolver->StartLocked();
    started.Notify();
  });
  ASSERT_TRUE(started.WaitForNotificationWithTimeout(
      absl::Seconds(5 * grpc_test_slowdown_factor())));
  EXPECT_THAT(fake_dns_ptr->hostname_names(),
              testing::ElementsAre("test.invalid"));
  EXPECT_THAT(fake_dns_ptr->srv_names(),
              testing::ElementsAre("_grpclb._tcp.test.invalid"));
  // Answer the target hostname lookup.
  fake_dns_ptr->ResolveHostname(
      std::vector<EventEngine::ResolvedAddress>{
          *URIToResolvedAddress("ipv4:127.0.0.1:443")});
  // Answer the SRV lookup with a foreign balancer host.
  fake_dns_ptr->ResolveSRV(
      std::vector<EventEngine::DNSResolver::SRVRecord>{
          {"lb.test.invalid", 51301, 0, 0}});
  EXPECT_THAT(fake_dns_ptr->hostname_names(),
              testing::ElementsAre("test.invalid", "lb.test.invalid"));
  // Answer the balancer hostname lookup.
  fake_dns_ptr->ResolveHostname(
      std::vector<EventEngine::ResolvedAddress>{
          *URIToResolvedAddress("ipv4:127.0.0.1:51301")});
  // The resolver result carries the balancer addresses; their authority
  // must be the original target, not the SRV host.
  grpc_core::Resolver::Result result = result_handler->WaitForResult();
  ASSERT_TRUE(result.addresses.ok());
  const grpc_core::EndpointAddressesList* balancer_addresses =
      grpc_core::FindGrpclbBalancerAddressesInChannelArgs(result.args);
  ASSERT_NE(balancer_addresses, nullptr);
  ASSERT_EQ(balancer_addresses->size(), 1u);
  ASSERT_EQ((*balancer_addresses)[0].addresses().size(), 1u);
  std::optional<absl::string_view> authority =
      (*balancer_addresses)[0].args().GetString(GRPC_ARG_DEFAULT_AUTHORITY);
  ASSERT_TRUE(authority.has_value());
  EXPECT_EQ(*authority, absl::string_view("test.invalid"));
}

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestGrpcScope grpc_scope;
  return RUN_ALL_TESTS();
}

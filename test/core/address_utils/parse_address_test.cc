//
//
// Copyright 2017 gRPC authors.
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

#include "src/core/lib/address_utils/parse_address.h"
#include "src/core/lib/address_utils/sockaddr_utils.h"
#ifdef GRPC_HAVE_UNIX_SOCKET
#ifdef GPR_WINDOWS
// clang-format off
#include <ws2def.h>
#include <afunix.h>
// clang-format on
#else
#include <sys/un.h>
#endif  // GPR_WINDOWS
#endif  // GRPC_HAVE_UNIX_SOCKET

#ifdef GRPC_HAVE_VSOCK
#include <linux/vm_sockets.h>
#endif

#include <grpc/grpc.h>

#include <string>

#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/iomgr/port.h"
#include "src/core/lib/iomgr/sockaddr.h"
#include "src/core/lib/iomgr/socket_utils.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"

#ifdef GRPC_HAVE_UNIX_SOCKET

static void test_grpc_parse_unix(const char* uri_text, const char* pathname) {
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri = grpc_core::URI::Parse(uri_text);
  if (!uri.ok()) {
    LOG(ERROR) << uri.status();
    ASSERT_TRUE(uri.ok());
  }
  grpc_resolved_address addr;

  ASSERT_TRUE(grpc_parse_uri(*uri, &addr));
  struct sockaddr_un* addr_un =
      reinterpret_cast<struct sockaddr_un*>(addr.addr);
  ASSERT_EQ(AF_UNIX, addr_un->sun_family);
  ASSERT_STREQ(addr_un->sun_path, pathname);
}

static void test_grpc_parse_unix_abstract(const char* uri_text,
                                          const char* pathname) {
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri = grpc_core::URI::Parse(uri_text);
  if (!uri.ok()) {
    LOG(ERROR) << uri.status();
    ASSERT_TRUE(uri.ok());
  }
  grpc_resolved_address addr;

  ASSERT_TRUE(grpc_parse_uri(*uri, &addr));
  struct sockaddr_un* addr_un =
      reinterpret_cast<struct sockaddr_un*>(addr.addr);
  ASSERT_EQ(AF_UNIX, addr_un->sun_family);
  ASSERT_EQ('\0', addr_un->sun_path[0]);
  ASSERT_TRUE(absl::StartsWith(addr_un->sun_path + 1, pathname));
}

#else  // GRPC_HAVE_UNIX_SOCKET

static void test_grpc_parse_unix(const char* uri_text, const char* pathname) {}
static void test_grpc_parse_unix_abstract(const char* uri_text,
                                          const char* pathname) {}

#endif  // GRPC_HAVE_UNIX_SOCKET

#ifdef GRPC_HAVE_VSOCK

static void test_grpc_parse_vsock(const char* uri_text, uint32_t cid,
                                  uint32_t port) {
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri = grpc_core::URI::Parse(uri_text);
  if (!uri.ok()) {
    LOG(ERROR) << uri.status();
    ASSERT_TRUE(uri.ok());
  }
  grpc_resolved_address addr;

  ASSERT_TRUE(grpc_parse_uri(*uri, &addr));
  struct sockaddr_vm* addr_vm =
      reinterpret_cast<struct sockaddr_vm*>(addr.addr);
  ASSERT_EQ(AF_VSOCK, addr_vm->svm_family);
  ASSERT_EQ(grpc_ntohl(addr_vm->svm_cid), cid);
  ASSERT_EQ(addr_vm->svm_port, port);
}

#else  // GRPC_HAVE_VSOCK

static void test_grpc_parse_vsock(const char* /* uri_text */, ...) {}

#endif  // GRPC_HAVE_VSOCK

static void test_grpc_parse_ipv4(const char* uri_text, const char* host,
                                 unsigned short port) {
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri = grpc_core::URI::Parse(uri_text);
  if (!uri.ok()) {
    LOG(ERROR) << uri.status();
    ASSERT_TRUE(uri.ok());
  }
  grpc_resolved_address addr;
  char ntop_buf[GRPC_INET_ADDRSTRLEN];

  ASSERT_TRUE(grpc_parse_ipv4(*uri, &addr));
  grpc_sockaddr_in* addr_in = reinterpret_cast<grpc_sockaddr_in*>(addr.addr);
  ASSERT_EQ(GRPC_AF_INET, addr_in->sin_family);
  ASSERT_NE(nullptr, grpc_inet_ntop(GRPC_AF_INET, &addr_in->sin_addr, ntop_buf,
                                    sizeof(ntop_buf)));
  ASSERT_STREQ(ntop_buf, host);
  ASSERT_EQ(grpc_ntohs(addr_in->sin_port), port);
}

static void test_grpc_parse_ipv6(const char* uri_text, const char* host,
                                 unsigned short port, uint32_t scope_id) {
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri = grpc_core::URI::Parse(uri_text);
  if (!uri.ok()) {
    LOG(ERROR) << uri.status();
    ASSERT_TRUE(uri.ok());
  }
  grpc_resolved_address addr;
  char ntop_buf[GRPC_INET6_ADDRSTRLEN];
  ASSERT_TRUE(grpc_parse_ipv6(*uri, &addr));
  grpc_sockaddr_in6* addr_in6 = reinterpret_cast<grpc_sockaddr_in6*>(addr.addr);
  ASSERT_EQ(GRPC_AF_INET6, addr_in6->sin6_family);
  ASSERT_NE(nullptr, grpc_inet_ntop(GRPC_AF_INET6, &addr_in6->sin6_addr,
                                    ntop_buf, sizeof(ntop_buf)));
  ASSERT_STREQ(ntop_buf, host);
  ASSERT_EQ(grpc_ntohs(addr_in6->sin6_port), port);
  ASSERT_EQ(addr_in6->sin6_scope_id, scope_id);
}

// Test parsing invalid ipv6 addresses (valid uri_text but invalid ipv6 addr)
static void test_grpc_parse_ipv6_invalid(const char* uri_text) {
  grpc_core::ExecCtx exec_ctx;
  absl::StatusOr<grpc_core::URI> uri = grpc_core::URI::Parse(uri_text);
  if (!uri.ok()) {
    LOG(ERROR) << uri.status();
    ASSERT_TRUE(uri.ok());
  }
  grpc_resolved_address addr;
  ASSERT_FALSE(grpc_parse_ipv6(*uri, &addr));
}

TEST(ParseAddressTest, MainTest) {
  grpc_init();

  test_grpc_parse_unix("unix:/path/name", "/path/name");
  test_grpc_parse_unix_abstract("unix-abstract:foobar", "foobar");
  test_grpc_parse_vsock("vsock:-1:12345", -1, 12345);
  test_grpc_parse_ipv4("ipv4:192.0.2.1:12345", "192.0.2.1", 12345);
  test_grpc_parse_ipv6("ipv6:[2001:db8::1]:12345", "2001:db8::1", 12345, 0);
  test_grpc_parse_ipv6("ipv6:[2001:db8::1%252]:12345", "2001:db8::1", 12345, 2);

  // Address length greater than GRPC_INET6_ADDRSTRLEN
  test_grpc_parse_ipv6_invalid(
      "ipv6:WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW45%"
      "25v6:45%25x$1*");

  grpc_shutdown();
}

TEST(ParseAddressTest, NonCanonicalIpLiteral) {
  // Non-canonical spellings an inet_aton or c-ares decimal-lenient parser
  // reads as an address, but which are not the canonical dotted-quad or
  // IPv6 form. All must be recognised (and rejected by the resolvers).
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("2130706433"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("127.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("127.0.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("0x7f.0.0.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("0x7f000001"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("0X7f000001"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("0177.0.0.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("127.000.0.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("0127.0.0.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("127.0.0.01"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("0"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("0x0"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("1.2.3"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("09.0.0.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("::ffff:127.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("::ffff:127.000.0.1"));
  EXPECT_TRUE(grpc_core::IsNonCanonicalIpLiteral("::ffff:0177.0.0.1"));
  // Canonical literals, hostnames and trailing-dot numerics are not
  // non-canonical and must keep resolving normally.
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("127.0.0.1"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("::1"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("::ffff:127.0.0.1"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("localhost"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("example.com"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("127.0.0.1."));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("0.0.0.0"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("::ffff:7f00:1"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("2001:db8::1"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("fe80::1%eth0"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("256.0.0.1"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("1.2.3.4.5"));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral(""));
  EXPECT_FALSE(grpc_core::IsNonCanonicalIpLiteral("0x100000000"));
  // The parsed address is the one the legacy parser would dial.
  grpc_resolved_address addr;
  ASSERT_TRUE(grpc_core::ParseNonCanonicalIpLiteral("2130706433", &addr));
  auto addr_str = grpc_sockaddr_to_string(&addr, false);
  ASSERT_TRUE(addr_str.ok());
  EXPECT_EQ(*addr_str, "127.0.0.1");
  ASSERT_TRUE(grpc_core::ParseNonCanonicalIpLiteral("::ffff:127.1", &addr));
  addr_str = grpc_sockaddr_to_string(&addr, false);
  ASSERT_TRUE(addr_str.ok());
  EXPECT_EQ(*addr_str, "::ffff:127.0.0.1");
  ASSERT_TRUE(grpc_core::ParseNonCanonicalIpLiteral("0177.0.0.1", &addr));
  addr_str = grpc_sockaddr_to_string(&addr, false);
  ASSERT_TRUE(addr_str.ok());
  EXPECT_EQ(*addr_str, "127.0.0.1");
  ASSERT_FALSE(grpc_core::ParseNonCanonicalIpLiteral("127.0.0.1", &addr));
  ASSERT_FALSE(grpc_core::ParseNonCanonicalIpLiteral("example.com", &addr));
}

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

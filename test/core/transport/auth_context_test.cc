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

#include "src/core/transport/auth_context.h"

#include <string.h>

#include <atomic>
#include <thread>
#include <vector>

#include "src/core/config/core_configuration.h"
#include "src/core/util/crash.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/string.h"
#include "test/core/test_util/test_config.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"

constexpr absl::string_view kProtocol = "baz";

void AdvanceAndAssertProperty(grpc_auth_property_iterator* it, const char* name,
                              const char* value) {
  const grpc_auth_property* property = grpc_auth_property_iterator_next(it);
  ASSERT_NE(property, nullptr);
  ASSERT_STREQ(property->name, name);
  ASSERT_STREQ(property->value, value);
}

TEST(AuthContextTest, EmptyContext) {
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  grpc_auth_property_iterator it;

  LOG(INFO) << "test_empty_context";
  ASSERT_NE(ctx, nullptr);
  ASSERT_EQ(grpc_auth_context_peer_identity_property_name(ctx.get()), nullptr);
  it = grpc_auth_context_peer_identity(ctx.get());
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);
  it = grpc_auth_context_property_iterator(ctx.get());
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);
  it = grpc_auth_context_find_properties_by_name(ctx.get(), "foo");
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);
  ASSERT_EQ(grpc_auth_context_set_peer_identity_property_name(ctx.get(), "bar"),
            0);
  ASSERT_EQ(grpc_auth_context_peer_identity_property_name(ctx.get()), nullptr);
  ctx.reset(DEBUG_LOCATION, "test");
}

TEST(AuthContextTest, SimpleContext) {
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  grpc_auth_property_iterator it;

  LOG(INFO) << "test_simple_context";
  ASSERT_NE(ctx, nullptr);
  grpc_auth_context_add_cstring_property(ctx.get(), "name", "chapi");
  grpc_auth_context_add_cstring_property(ctx.get(), "name", "chapo");
  grpc_auth_context_add_cstring_property(ctx.get(), "foo", "bar");
  ASSERT_EQ(
      grpc_auth_context_set_peer_identity_property_name(ctx.get(), "name"), 1);

  ASSERT_STREQ(grpc_auth_context_peer_identity_property_name(ctx.get()),
               "name");
  it = grpc_auth_context_property_iterator(ctx.get());
  AdvanceAndAssertProperty(&it, "name", "chapi");
  AdvanceAndAssertProperty(&it, "name", "chapo");
  AdvanceAndAssertProperty(&it, "foo", "bar");
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  it = grpc_auth_context_find_properties_by_name(ctx.get(), "foo");
  AdvanceAndAssertProperty(&it, "foo", "bar");
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  it = grpc_auth_context_peer_identity(ctx.get());
  AdvanceAndAssertProperty(&it, "name", "chapi");
  AdvanceAndAssertProperty(&it, "name", "chapo");
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  ctx.reset(DEBUG_LOCATION, "test");
}

TEST(AuthContextTest, ChainedContext) {
  grpc_core::RefCountedPtr<grpc_auth_context> chained =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  grpc_auth_context* chained_ptr = chained.get();
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(std::move(chained));

  grpc_auth_property_iterator it;

  LOG(INFO) << "test_chained_context";
  grpc_auth_context_add_cstring_property(chained_ptr, "name", "padapo");
  grpc_auth_context_add_cstring_property(chained_ptr, "foo", "baz");
  grpc_auth_context_add_cstring_property(ctx.get(), "name", "chapi");
  grpc_auth_context_add_cstring_property(ctx.get(), "name", "chap0");
  grpc_auth_context_add_cstring_property(ctx.get(), "foo", "bar");
  ASSERT_EQ(
      grpc_auth_context_set_peer_identity_property_name(ctx.get(), "name"), 1);

  ASSERT_STREQ(grpc_auth_context_peer_identity_property_name(ctx.get()),
               "name");
  it = grpc_auth_context_property_iterator(ctx.get());
  AdvanceAndAssertProperty(&it, "name", "chapi");
  AdvanceAndAssertProperty(&it, "name", "chap0");
  AdvanceAndAssertProperty(&it, "foo", "bar");
  AdvanceAndAssertProperty(&it, "name", "padapo");
  AdvanceAndAssertProperty(&it, "foo", "baz");
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  it = grpc_auth_context_find_properties_by_name(ctx.get(), "foo");
  AdvanceAndAssertProperty(&it, "foo", "bar");
  AdvanceAndAssertProperty(&it, "foo", "baz");
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  it = grpc_auth_context_peer_identity(ctx.get());
  AdvanceAndAssertProperty(&it, "name", "chapi");
  AdvanceAndAssertProperty(&it, "name", "chap0");
  AdvanceAndAssertProperty(&it, "name", "padapo");
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  ctx.reset(DEBUG_LOCATION, "test");
}

TEST(AuthContextTest, ConcurrentMutationAndIteration) {
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  grpc_auth_context_add_cstring_property(ctx.get(), "name", "seed");
  ASSERT_EQ(
      grpc_auth_context_set_peer_identity_property_name(ctx.get(), "name"), 1);
  grpc_auth_property_iterator first_it =
      grpc_auth_context_property_iterator(ctx.get());
  const grpc_auth_property* first = grpc_auth_property_iterator_next(&first_it);
  ASSERT_NE(first, nullptr);

  constexpr int kWriterCount = 8;
  constexpr int kReaderCount = 4;
  constexpr int kPropertiesPerWriter = 1000;
  constexpr int kReaderPasses = 100;
  std::atomic<bool> start{false};
  std::atomic<bool> valid{true};
  std::vector<std::thread> threads;
  for (int i = 0; i < kWriterCount; ++i) {
    threads.emplace_back([&] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int j = 0; j < kPropertiesPerWriter; ++j) {
        grpc_auth_context_add_cstring_property(ctx.get(), "name", "value");
        if (j % 100 == 0) {
          grpc_auth_context_set_peer_identity_property_name(ctx.get(), "name");
        }
      }
    });
  }
  for (int i = 0; i < kReaderCount; ++i) {
    threads.emplace_back([&] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int pass = 0; pass < kReaderPasses; ++pass) {
        if (strcmp(first->name, "name") != 0 ||
            strcmp(first->value, "seed") != 0) {
          valid.store(false, std::memory_order_relaxed);
        }
        const char* peer_id_name =
            grpc_auth_context_peer_identity_property_name(ctx.get());
        if (peer_id_name == nullptr || strcmp(peer_id_name, "name") != 0 ||
            !grpc_auth_context_peer_is_authenticated(ctx.get())) {
          valid.store(false, std::memory_order_relaxed);
        }
        grpc_auth_property_iterator it =
            grpc_auth_context_property_iterator(ctx.get());
        const grpc_auth_property* property;
        while ((property = grpc_auth_property_iterator_next(&it)) != nullptr) {
          if (strcmp(property->name, "name") != 0 ||
              (strcmp(property->value, "seed") != 0 &&
               strcmp(property->value, "value") != 0)) {
            valid.store(false, std::memory_order_relaxed);
          }
        }
      }
    });
  }
  start.store(true, std::memory_order_release);
  for (auto& thread : threads) {
    thread.join();
  }

  EXPECT_TRUE(valid.load(std::memory_order_relaxed));
  EXPECT_STREQ(first->name, "name");
  EXPECT_STREQ(first->value, "seed");
  size_t property_count = 0;
  grpc_auth_property_iterator it =
      grpc_auth_context_property_iterator(ctx.get());
  while (grpc_auth_property_iterator_next(&it) != nullptr) {
    ++property_count;
  }
  EXPECT_EQ(property_count, 1 + kWriterCount * kPropertiesPerWriter);
}

TEST(AuthContextTest, ContextWithExtension) {
  class SampleExtension : public grpc_auth_context::Extension {};
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  // Just set the extension, the goal of this test is to catch any memory
  // leaks when context goes out of scope.
  ctx->set_extension(std::make_unique<SampleExtension>());
}

TEST(AuthContextTest, CompareAuthContextEqualProps) {
  // Setup two auth contexts with the same protocol and equal foo props
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  ASSERT_NE(ctx, nullptr);
  grpc_auth_context_add_cstring_property(ctx.get(), "foo", "bar");
  grpc_core::RefCountedPtr<grpc_auth_context> ctx2 =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  ASSERT_NE(ctx2, nullptr);
  grpc_auth_context_add_cstring_property(ctx2.get(), "foo", "bar");
  ctx->set_protocol(kProtocol);
  ctx2->set_protocol(kProtocol);
  EXPECT_THAT(ctx->CompareAuthContext(ctx2.get()), ::testing::Optional(true));
  ctx.reset(DEBUG_LOCATION, "test");
  ctx2.reset(DEBUG_LOCATION, "test");
}

TEST(AuthContextTest, CompareAuthContextUnequalProps) {
  // Setup two auth contexts with  unequal foo props
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  ASSERT_NE(ctx, nullptr);
  grpc_auth_context_add_cstring_property(ctx.get(), "foo", "bar");
  grpc_core::RefCountedPtr<grpc_auth_context> ctx2 =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  ASSERT_NE(ctx2, nullptr);
  grpc_auth_context_add_cstring_property(ctx2.get(), "foo", "baz");
  ctx->set_protocol(kProtocol);
  ctx2->set_protocol(kProtocol);
  EXPECT_THAT(ctx->CompareAuthContext(ctx2.get()), ::testing::Optional(false));
  ctx.reset(DEBUG_LOCATION, "test");
  ctx2.reset(DEBUG_LOCATION, "test");
}

TEST(AuthContextTest, CompareAuthContextNoProtocolReturnsOptional) {
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  ASSERT_NE(ctx, nullptr);
  grpc_core::RefCountedPtr<grpc_auth_context> ctx2 =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  ASSERT_NE(ctx2, nullptr);
  EXPECT_THAT(ctx->CompareAuthContext(ctx2.get()), std::nullopt);
  ctx.reset(DEBUG_LOCATION, "test");
  ctx2.reset(DEBUG_LOCATION, "test");
}

TEST(AuthContextTest, CompareAuthContextUnsetReturnsOptional) {
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  ASSERT_NE(ctx, nullptr);
  grpc_core::RefCountedPtr<grpc_auth_context> ctx2 =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  ASSERT_NE(ctx2, nullptr);
  constexpr absl::string_view kMissingProtocol = "NO_COMPARATOR_SET";
  ctx->set_protocol(kMissingProtocol);
  ctx2->set_protocol(kMissingProtocol);
  EXPECT_THAT(ctx->CompareAuthContext(ctx2.get()), std::nullopt);
  ctx.reset(DEBUG_LOCATION, "test");
  ctx2.reset(DEBUG_LOCATION, "test");
}

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  // Set a custom comparison function
  grpc_core::CoreConfiguration::RegisterEphemeralBuilder(
      [&](grpc_core::CoreConfiguration::Builder* builder) {
        builder->auth_context_comparator_registry()->RegisterComparator(
            std::string(kProtocol),
            std::make_unique<absl::AnyInvocable<bool(
                const grpc_auth_context*, const grpc_auth_context*)>>(
                [&](const grpc_auth_context* one,
                    const grpc_auth_context* two) -> bool {
                  auto it1 =
                      grpc_auth_context_find_properties_by_name(one, "foo");
                  auto it2 =
                      grpc_auth_context_find_properties_by_name(two, "foo");
                  return strcmp(
                             grpc_auth_property_iterator_next(&it1)->value,
                             grpc_auth_property_iterator_next(&it2)->value) ==
                         0;
                }));
      });
  return RUN_ALL_TESTS();
}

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
#include <functional>
#include <string>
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
constexpr int kMultiChunkPropertyCount = 25;
constexpr int kConcurrentWriterCount = 4;
constexpr int kConcurrentReaderCount = 4;
constexpr int kConcurrentPropertiesPerWriter = 1000;
constexpr int kConcurrentIterationsPerWriter = 300;
constexpr int kConcurrentReaderPasses = 100;
constexpr int kChainedIterationsPerWriter = 200;
constexpr int kChainedReaderPasses = 50;
constexpr int kConcurrentPerNameAdded =
    kConcurrentWriterCount * kConcurrentIterationsPerWriter;

using PropertyPredicate = std::function<bool(const grpc_auth_property*)>;

// Drains `it`, checking `predicate` on every property, and returns the count of
// visited properties or -1 if `predicate` returns false.
static int CountAndVerifyProperties(grpc_auth_property_iterator it,
                                    const PropertyPredicate& predicate) {
  int count = 0;
  const grpc_auth_property* property;
  while ((property = grpc_auth_property_iterator_next(&it)) != nullptr) {
    if (!predicate(property)) return -1;
    ++count;
  }
  return count;
}

static int CountProperties(grpc_auth_property_iterator it) {
  return CountAndVerifyProperties(
      it, [](const grpc_auth_property*) { return true; });
}

using WriterStep = std::function<void(int writer_idx, int iter)>;
using ReaderStep = std::function<bool(int reader_idx, int pass)>;

// Runs writer and reader threads concurrently behind a start barrier.
// `writer_step` runs `writer_iterations` times per writer; `reader_step` runs
// `reader_passes` times per reader and returns false if any invariant is
// violated.
static bool RunConcurrentReadersAndWriters(int writer_iterations,
                                           int reader_passes,
                                           const WriterStep& writer_step,
                                           const ReaderStep& reader_step) {
  std::atomic<bool> start{false};
  std::atomic<bool> valid{true};
  std::vector<std::thread> threads;
  threads.reserve(kConcurrentWriterCount + kConcurrentReaderCount);
  for (int i = 0; i < kConcurrentWriterCount; ++i) {
    threads.emplace_back([&, i] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int j = 0; j < writer_iterations; ++j) {
        writer_step(i, j);
      }
    });
  }
  for (int i = 0; i < kConcurrentReaderCount; ++i) {
    threads.emplace_back([&, i] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int pass = 0; pass < reader_passes; ++pass) {
        if (!reader_step(i, pass)) {
          valid.store(false, std::memory_order_relaxed);
        }
      }
    });
  }
  start.store(true, std::memory_order_release);
  for (auto& thread : threads) {
    thread.join();
  }
  return valid.load(std::memory_order_relaxed);
}

static ::testing::AssertionResult AdvanceAndAssertProperty(
    grpc_auth_property_iterator* it, const char* name, const char* value) {
  const grpc_auth_property* property = grpc_auth_property_iterator_next(it);
  if (property == nullptr) {
    return ::testing::AssertionFailure() << "expected property (" << name
                                         << ", " << value << "), got nullptr";
  }
  if (strcmp(property->name, name) != 0) {
    return ::testing::AssertionFailure()
           << "expected property name \"" << name << "\", got \""
           << property->name << "\"";
  }
  if (strcmp(property->value, value) != 0) {
    return ::testing::AssertionFailure()
           << "expected property value \"" << value << "\", got \""
           << property->value << "\"";
  }
  return ::testing::AssertionSuccess();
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
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "chapi"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "chapo"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "foo", "bar"));
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  it = grpc_auth_context_find_properties_by_name(ctx.get(), "foo");
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "foo", "bar"));
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  it = grpc_auth_context_peer_identity(ctx.get());
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "chapi"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "chapo"));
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
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "chapi"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "chap0"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "foo", "bar"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "padapo"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "foo", "baz"));
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  it = grpc_auth_context_find_properties_by_name(ctx.get(), "foo");
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "foo", "bar"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "foo", "baz"));
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  it = grpc_auth_context_peer_identity(ctx.get());
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "chapi"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "chap0"));
  ASSERT_TRUE(AdvanceAndAssertProperty(&it, "name", "padapo"));
  ASSERT_EQ(grpc_auth_property_iterator_next(&it), nullptr);

  ctx.reset(DEBUG_LOCATION, "test");
}

TEST(AuthContextTest, MultiChunkIterationAndFind) {
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  for (int i = 0; i < kMultiChunkPropertyCount; ++i) {
    const char* name = (i % 2 == 0) ? "even" : "odd";
    std::string value = "val_" + std::to_string(i);
    grpc_auth_context_add_cstring_property(ctx.get(), name, value.c_str());
  }

  // Full iteration crosses the 8 and 24 (8 + 16) chunk boundaries.
  grpc_auth_property_iterator all_it =
      grpc_auth_context_property_iterator(ctx.get());
  for (int i = 0; i < kMultiChunkPropertyCount; ++i) {
    const char* expected_name = (i % 2 == 0) ? "even" : "odd";
    std::string expected_value = "val_" + std::to_string(i);
    ASSERT_TRUE(AdvanceAndAssertProperty(&all_it, expected_name,
                                         expected_value.c_str()));
  }
  ASSERT_EQ(grpc_auth_property_iterator_next(&all_it), nullptr);

  // Filtered iteration resumes across chunk boundaries while skipping
  // non-matching slots.
  grpc_auth_property_iterator even_it =
      grpc_auth_context_find_properties_by_name(ctx.get(), "even");
  for (int i = 0; i < kMultiChunkPropertyCount; i += 2) {
    std::string expected_value = "val_" + std::to_string(i);
    ASSERT_TRUE(
        AdvanceAndAssertProperty(&even_it, "even", expected_value.c_str()));
  }
  ASSERT_EQ(grpc_auth_property_iterator_next(&even_it), nullptr);

  grpc_auth_property_iterator odd_it =
      grpc_auth_context_find_properties_by_name(ctx.get(), "odd");
  for (int i = 1; i < kMultiChunkPropertyCount; i += 2) {
    std::string expected_value = "val_" + std::to_string(i);
    ASSERT_TRUE(
        AdvanceAndAssertProperty(&odd_it, "odd", expected_value.c_str()));
  }
  ASSERT_EQ(grpc_auth_property_iterator_next(&odd_it), nullptr);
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

  EXPECT_TRUE(RunConcurrentReadersAndWriters(
      kConcurrentPropertiesPerWriter, kConcurrentReaderPasses,
      [&](int /*writer*/, int /*iter*/) {
        grpc_auth_context_add_cstring_property(ctx.get(), "name", "value");
      },
      [&](int /*reader*/, int /*pass*/) {
        if (strcmp(first->name, "name") != 0 ||
            strcmp(first->value, "seed") != 0) {
          return false;
        }
        return CountAndVerifyProperties(
                   grpc_auth_context_property_iterator(ctx.get()),
                   [](const grpc_auth_property* p) {
                     return strcmp(p->name, "name") == 0 &&
                            (strcmp(p->value, "seed") == 0 ||
                             strcmp(p->value, "value") == 0);
                   }) > 0;
      }));

  EXPECT_STREQ(first->name, "name");
  EXPECT_STREQ(first->value, "seed");
  EXPECT_EQ(CountProperties(grpc_auth_context_property_iterator(ctx.get())),
            1 + kConcurrentWriterCount * kConcurrentPropertiesPerWriter);
}

TEST(AuthContextTest, ConcurrentFindPropertiesByName) {
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  grpc_auth_context_add_cstring_property(ctx.get(), "name_a", "seed_a");
  grpc_auth_context_add_cstring_property(ctx.get(), "name_b", "seed_b");

  EXPECT_TRUE(RunConcurrentReadersAndWriters(
      kConcurrentIterationsPerWriter, kConcurrentReaderPasses,
      [&](int /*writer*/, int /*iter*/) {
        grpc_auth_context_add_cstring_property(ctx.get(), "name_a", "val_a");
        grpc_auth_context_add_cstring_property(ctx.get(), "name_b", "val_b");
        grpc_auth_context_add_cstring_property(ctx.get(), "other", "val_other");
      },
      [&](int reader, int pass) {
        const char* target = ((reader + pass) % 2 == 0) ? "name_a" : "name_b";
        return CountAndVerifyProperties(
                   grpc_auth_context_find_properties_by_name(ctx.get(), target),
                   [target](const grpc_auth_property* p) {
                     return strcmp(p->name, target) == 0;
                   }) > 0;
      }));

  EXPECT_EQ(CountProperties(
                grpc_auth_context_find_properties_by_name(ctx.get(), "name_a")),
            1 + kConcurrentPerNameAdded);
  EXPECT_EQ(CountProperties(
                grpc_auth_context_find_properties_by_name(ctx.get(), "name_b")),
            1 + kConcurrentPerNameAdded);
  EXPECT_EQ(CountProperties(
                grpc_auth_context_find_properties_by_name(ctx.get(), "other")),
            kConcurrentPerNameAdded);
}

TEST(AuthContextTest, ConcurrentPeerIdentitySwitching) {
  grpc_core::RefCountedPtr<grpc_auth_context> ctx =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  grpc_auth_context_add_cstring_property(ctx.get(), "name_a", "seed_a");
  grpc_auth_context_add_cstring_property(ctx.get(), "name_b", "seed_b");
  ASSERT_EQ(
      grpc_auth_context_set_peer_identity_property_name(ctx.get(), "name_a"),
      1);

  EXPECT_TRUE(RunConcurrentReadersAndWriters(
      kConcurrentIterationsPerWriter, kConcurrentReaderPasses,
      [&](int writer, int iter) {
        grpc_auth_context_add_cstring_property(ctx.get(), "name_a", "val_a");
        grpc_auth_context_add_cstring_property(ctx.get(), "name_b", "val_b");
        const char* peer_name =
            ((writer + iter) % 2 == 0) ? "name_a" : "name_b";
        grpc_auth_context_set_peer_identity_property_name(ctx.get(), peer_name);
      },
      [&](int /*reader*/, int /*pass*/) {
        const char* peer_id_name =
            grpc_auth_context_peer_identity_property_name(ctx.get());
        if (peer_id_name == nullptr ||
            (strcmp(peer_id_name, "name_a") != 0 &&
             strcmp(peer_id_name, "name_b") != 0) ||
            !grpc_auth_context_peer_is_authenticated(ctx.get())) {
          return false;
        }
        return CountAndVerifyProperties(
                   grpc_auth_context_peer_identity(ctx.get()),
                   [](const grpc_auth_property* p) {
                     return strcmp(p->name, "name_a") == 0 ||
                            strcmp(p->name, "name_b") == 0;
                   }) > 0;
      }));
}

TEST(AuthContextTest, ConcurrentChainedContext) {
  grpc_core::RefCountedPtr<grpc_auth_context> chained =
      grpc_core::MakeRefCounted<grpc_auth_context>(nullptr);
  grpc_auth_context_add_cstring_property(chained.get(), "name_a", "seed_a");
  grpc_auth_context_add_cstring_property(chained.get(), "name_b", "seed_b");
  ASSERT_EQ(grpc_auth_context_set_peer_identity_property_name(chained.get(),
                                                              "name_a"),
            1);

  EXPECT_TRUE(RunConcurrentReadersAndWriters(
      kChainedIterationsPerWriter, kChainedReaderPasses,
      [&](int writer, int iter) {
        grpc_auth_context_add_cstring_property(chained.get(), "name_a",
                                               "val_a");
        grpc_auth_context_add_cstring_property(chained.get(), "name_b",
                                               "val_b");
        if (iter % 20 == 0) {
          const char* peer_name =
              ((writer + iter) % 2 == 0) ? "name_a" : "name_b";
          grpc_auth_context_set_peer_identity_property_name(chained.get(),
                                                            peer_name);
        }
      },
      [&](int /*reader*/, int /*pass*/) {
        // Construct child concurrently while chained is mutated.
        grpc_core::RefCountedPtr<grpc_auth_context> child =
            grpc_core::MakeRefCounted<grpc_auth_context>(chained);
        grpc_auth_context_add_cstring_property(child.get(), "child_prop",
                                               "child_val");
        const char* peer_id_name =
            grpc_auth_context_peer_identity_property_name(child.get());
        if (peer_id_name == nullptr ||
            (strcmp(peer_id_name, "name_a") != 0 &&
             strcmp(peer_id_name, "name_b") != 0) ||
            !grpc_auth_context_peer_is_authenticated(child.get())) {
          return false;
        }
        // Iterate across child and concurrently mutated chained context.
        bool saw_child_prop = false;
        if (CountAndVerifyProperties(
                grpc_auth_context_property_iterator(child.get()),
                [&](const grpc_auth_property* p) {
                  if (strcmp(p->name, "child_prop") == 0 &&
                      strcmp(p->value, "child_val") == 0) {
                    saw_child_prop = true;
                    return true;
                  }
                  return strcmp(p->name, "name_a") == 0 ||
                         strcmp(p->name, "name_b") == 0;
                }) < 0 ||
            !saw_child_prop) {
          return false;
        }
        // Find properties by name across the chain.
        if (CountAndVerifyProperties(grpc_auth_context_find_properties_by_name(
                                         child.get(), "name_a"),
                                     [](const grpc_auth_property* p) {
                                       return strcmp(p->name, "name_a") == 0;
                                     }) <= 0) {
          return false;
        }
        // Peer identity across the chain.
        return CountAndVerifyProperties(
                   grpc_auth_context_peer_identity(child.get()),
                   [peer_id_name](const grpc_auth_property* p) {
                     return strcmp(p->name, peer_id_name) == 0;
                   }) > 0;
      }));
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

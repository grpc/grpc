// Copyright 2025 gRPC authors.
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

#include "src/core/xds/grpc/xds_matcher.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "src/core/call/metadata_batch.h"
#include "src/core/lib/slice/slice.h"
#include "src/core/util/down_cast.h"
#include "src/core/util/matchers.h"
#include "src/core/xds/grpc/xds_matcher_context.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace testing {
namespace {

// A concrete implementation of MatchContext for testing purposes.
class TestMatchContext : public XdsMatcher::MatchContext {
 public:
  explicit TestMatchContext(absl::string_view path) : path_(path) {}

  UniqueTypeName type() const override {
    return GRPC_UNIQUE_TYPE_NAME_HERE("TestMatchContext");
  }

  absl::string_view path() const { return path_; }

 private:
  absl::string_view path_;
};

// A concrete implementation of InputValue for testing.
class TestPathInput : public XdsMatcher::InputValue<absl::string_view> {
 public:
  std::optional<absl::string_view> GetValue(
      const XdsMatcher::MatchContext& context) const override {
    const auto& test_context = DownCast<const TestMatchContext&>(context);
    return test_context.path();
  }
  static UniqueTypeName Type() {
    return GRPC_UNIQUE_TYPE_NAME_HERE("TestPathInput");
  }
  UniqueTypeName type() const override { return Type(); }
  bool Equals(const XdsMatcher::InputValue<absl::string_view>&) const override {
    return true;
  }
  std::string ToString() const override { return "TestPathInput"; }
};

// An input that is never present (e.g. a missing header).
class TestAbsentInput : public XdsMatcher::InputValue<absl::string_view> {
 public:
  std::optional<absl::string_view> GetValue(
      const XdsMatcher::MatchContext& /*context*/) const override {
    return std::nullopt;
  }
  static UniqueTypeName Type() {
    return GRPC_UNIQUE_TYPE_NAME_HERE("TestAbsentInput");
  }
  UniqueTypeName type() const override { return Type(); }
  bool Equals(const XdsMatcher::InputValue<absl::string_view>&) const override {
    return true;
  }
  std::string ToString() const override { return "TestAbsentInput"; }
};

// A concrete implementation of Action for testing.
class TestAction : public XdsMatcher::Action {
 public:
  explicit TestAction(absl::string_view name) : name_(name) {}
  static UniqueTypeName Type() {
    return GRPC_UNIQUE_TYPE_NAME_HERE("test.TestAction");
  }
  UniqueTypeName type() const override { return Type(); }
  absl::string_view name() const { return name_; }
  bool Equals(const XdsMatcher::Action& other) const override {
    if (other.type() != type()) return false;
    return name_ == DownCast<const TestAction&>(other).name_;
  }
  std::string ToString() const override {
    return absl::StrCat("TestAction{name=", name(), "}");
  }

 private:
  std::string name_;
};

MATCHER_P(IsTestAction, expected, "") {
  return ::testing::ExplainMatchResult(
      ::testing::WhenDynamicCastTo<const TestAction*>(
          ::testing::Property(&TestAction::name, expected)),
      arg, result_listener);
}

// A mock predicate for testing complex predicate structures.
class MockPredicate : public XdsMatcherList::Predicate {
 public:
  MOCK_METHOD(bool, Match, (const XdsMatcher::MatchContext& context),
              (const, override));
  MOCK_METHOD(UniqueTypeName, type, (), (const, override));
  MOCK_METHOD(bool, Equals, (const XdsMatcherList::Predicate& other),
              (const, override));
  MOCK_METHOD(std::string, ToString, (), (const, override));
};

TEST(XdsMatcherTest, OnMatchWithAction) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  auto action = std::make_unique<TestAction>("test_action");
  XdsMatcher::OnMatch on_match(std::move(action), false);
  EXPECT_TRUE(on_match.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("test_action")));
}

TEST(XdsMatcherListTest, BasicMatch) {
  TestMatchContext context("/foo/bar");
  XdsMatcher::Result result;
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("match"), false));
  XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
  EXPECT_TRUE(matcher_list.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("match")));
}

TEST(XdsMatcherListTest, BasicMatchWithKeepMatching) {
  TestMatchContext context("/foo/bar");
  XdsMatcher::Result result;
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("match"), true));
  XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
  EXPECT_FALSE(matcher_list.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("match")));
}

TEST(XdsMatcherListTest, BasicMatchNestedMatcher) {
  TestMatchContext context("/foo/bar");
  XdsMatcher::Result result;
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  std::vector<XdsMatcherList::FieldMatcher> nested_matchers;
  nested_matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("match"), false));
  matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<XdsMatcherList>(
                              std::move(nested_matchers), std::nullopt),
                          false));
  XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
  EXPECT_TRUE(matcher_list.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("match")));
}

TEST(XdsMatcherListTest, MatchIgnoredIfNestedMatcherDoesNotMatch) {
  TestMatchContext context("/foo/bar");
  XdsMatcher::Result result;
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  std::vector<XdsMatcherList::FieldMatcher> nested_matchers;
  nested_matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/other")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("nested"), false));
  matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<XdsMatcherList>(
                              std::move(nested_matchers), std::nullopt),
                          false));
  matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("second"), false));
  XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
  EXPECT_TRUE(matcher_list.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("second")));
}

TEST(XdsMatcherListTest, NoMatch) {
  TestMatchContext context("/baz");
  XdsMatcher::Result result;
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("match"), false));
  XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
  EXPECT_FALSE(matcher_list.FindMatches(context, result));
  EXPECT_TRUE(result.empty());
}

TEST(XdsMatcherListTest, OnNoMatch) {
  TestMatchContext context("/baz");
  XdsMatcher::Result result;
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("match"), false));
  auto on_no_match =
      XdsMatcher::OnMatch(std::make_unique<TestAction>("no_match"), false);
  XdsMatcherList matcher_list(std::move(matchers), std::move(on_no_match));
  EXPECT_TRUE(matcher_list.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("no_match")));
}

TEST(XdsMatcherListTest, OnNoMatchWithKeepMatching) {
  TestMatchContext context("/foo/bar");
  XdsMatcher::Result result;
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("match"), true));
  auto on_no_match =
      XdsMatcher::OnMatch(std::make_unique<TestAction>("no_match"), false);
  XdsMatcherList matcher_list(std::move(matchers), std::move(on_no_match));
  EXPECT_TRUE(matcher_list.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("match"),
                                             IsTestAction("no_match")));
}

TEST(XdsMatcherListTest, KeepMatchingFalseStopMatching) {
  // Setup: Create a matcher list where two consecutive predicates would match.
  // The first one has keep_matching=false.
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  // Matcher 1: Will match, keep_matching is false.
  auto predicate1 = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate1, Match(::testing::_))
      .WillOnce(::testing::Return(true));
  matchers.emplace_back(
      std::move(predicate1),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("Action1"), false));
  // Matcher 2: Would also match, but should never be evaluated.
  auto predicate2 = std::make_unique<MockPredicate>();
  matchers.emplace_back(
      std::move(predicate2),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("Action2"), false));
  XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
  TestMatchContext context("/qux");
  XdsMatcher::Result result;
  // Execute
  bool match_found = matcher_list.FindMatches(context, result);
  // Checks
  EXPECT_TRUE(match_found);
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("Action1")));
}

TEST(XdsMatcherListTest, KeepMatchingTrueContinueMatching) {
  // Verifies that when keep_matching is true, matching continues and
  // actions are accumulated until a final match (with keep_matching=false) is
  // found.
  std::vector<XdsMatcherList::FieldMatcher> matchers;
  // Matcher 1: Will match, keep_matching = true
  auto predicate1 = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate1, Match(::testing::_))
      .WillOnce(::testing::Return(true));
  matchers.emplace_back(
      std::move(predicate1),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("Action1"), true));
  // Matcher 2: Would not match.
  auto predicate2 = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate2, Match(::testing::_))
      .WillOnce(::testing::Return(false));
  matchers.emplace_back(
      std::move(predicate2),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("Action2"), false));
  // Matcher 3: Would also match Terminal match, with keep matching as false
  auto predicate3 = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate3, Match(::testing::_))
      .WillOnce(::testing::Return(true));
  matchers.emplace_back(
      std::move(predicate3),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("Action3"), false));
  XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
  TestMatchContext context("/qux");
  XdsMatcher::Result result;
  // Execute
  bool match_found = matcher_list.FindMatches(context, result);
  // Assert
  EXPECT_TRUE(match_found);
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("Action1"),
                                             IsTestAction("Action3")));
}

TEST(XdsMatcherTest, NullOnMatchHandledSafely) {
  XdsMatcher::OnMatch null_action(std::unique_ptr<XdsMatcher::Action>(nullptr),
                                  false);
  XdsMatcher::OnMatch null_matcher(std::unique_ptr<XdsMatcher>(nullptr), false);
  XdsMatcher::OnMatch valid_action(std::make_unique<TestAction>("a"), false);
  std::vector<XdsMatcherList::FieldMatcher> nested_matchers;
  nested_matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("nested"), false));
  XdsMatcher::OnMatch valid_matcher(
      std::make_unique<XdsMatcherList>(std::move(nested_matchers),
                                       std::nullopt),
      false);

  // ToString handles null and non-null Action / XdsMatcher variants.
  EXPECT_EQ(null_action.ToString(), "{action=null, keep_matching=false}");
  EXPECT_EQ(null_matcher.ToString(), "{matcher=null, keep_matching=false}");
  EXPECT_EQ(valid_action.ToString(),
            "{action=TestAction{name=a}, keep_matching=false}");
  EXPECT_THAT(valid_matcher.ToString(),
              ::testing::StartsWith("{matcher=XdsMatcherList{"));

  // FindMatches ignores null Action / XdsMatcher without pushing nullptr.
  TestMatchContext context("/foo");
  {
    XdsMatcher::Result result;
    EXPECT_FALSE(null_action.FindMatches(context, result));
    EXPECT_TRUE(result.empty());
  }
  {
    XdsMatcher::Result result;
    EXPECT_FALSE(null_matcher.FindMatches(context, result));
    EXPECT_TRUE(result.empty());
  }
  {
    XdsMatcher::Result result;
    EXPECT_TRUE(valid_matcher.FindMatches(context, result));
    EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("nested")));
  }

  // ForEachAction skips null Action / XdsMatcher and visits valid ones.
  size_t count = 0;
  null_action.ForEachAction([&](const XdsMatcher::Action&) { ++count; });
  null_matcher.ForEachAction([&](const XdsMatcher::Action&) { ++count; });
  EXPECT_EQ(count, 0u);
  valid_action.ForEachAction([&](const XdsMatcher::Action&) { ++count; });
  valid_matcher.ForEachAction([&](const XdsMatcher::Action&) { ++count; });
  EXPECT_EQ(count, 2u);
}

TEST(XdsMatcherListTest, NullPredicateHandledSafely) {
  auto make_valid_predicate = []() {
    return XdsMatcherList::CreateSinglePredicate(
        std::make_unique<TestPathInput>(),
        std::make_unique<XdsMatcherList::StringInputMatcher>(
            StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                .value()));
  };

  // CreateSinglePredicate rejects null input or null matcher.
  EXPECT_EQ(
      XdsMatcherList::CreateSinglePredicate(
          std::unique_ptr<TestPathInput>(nullptr),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo/bar")
                  .value())),
      nullptr);
  EXPECT_EQ(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::unique_ptr<XdsMatcherList::StringInputMatcher>(nullptr)),
      nullptr);

  XdsMatcherList::FieldMatcher null_a(
      nullptr, XdsMatcher::OnMatch(std::make_unique<TestAction>("a"), false));
  XdsMatcherList::FieldMatcher null_a2(
      nullptr, XdsMatcher::OnMatch(std::make_unique<TestAction>("a"), false));
  XdsMatcherList::FieldMatcher null_b(
      nullptr, XdsMatcher::OnMatch(std::make_unique<TestAction>("b"), false));
  XdsMatcherList::FieldMatcher valid_a(
      make_valid_predicate(),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("a"), false));
  XdsMatcherList::FieldMatcher valid_a2(
      make_valid_predicate(),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("a"), false));

  // ToString handles null and non-null predicates.
  EXPECT_EQ(null_a.ToString(),
            "{predicate=null, on_match={action=TestAction{name=a}, "
            "keep_matching=false}}");
  EXPECT_EQ(valid_a.ToString(),
            "{predicate=SinglePredicate{input=TestPathInput, "
            "matcher=StringMatcher{exact=/foo/bar}}, "
            "on_match={action=TestAction{name=a}, keep_matching=false}}");

  // operator== / operator!= cover all four nullability combinations.
  EXPECT_EQ(null_a, null_a2);
  EXPECT_NE(null_a, null_b);
  EXPECT_NE(null_a, valid_a);
  EXPECT_NE(valid_a, null_a);
  EXPECT_EQ(valid_a, valid_a2);
  XdsMatcherList::FieldMatcher valid_other(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/other")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("a"), false));
  EXPECT_NE(valid_a, valid_other);

  // FindMatches ignores null predicates without crashing.
  {
    std::vector<XdsMatcherList::FieldMatcher> matchers;
    matchers.emplace_back(
        nullptr,
        XdsMatcher::OnMatch(std::make_unique<TestAction>("skipped"), false));
    XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
    TestMatchContext context("/foo/bar");
    XdsMatcher::Result result;
    EXPECT_FALSE(matcher_list.FindMatches(context, result));
    EXPECT_TRUE(result.empty());
  }
  {
    std::vector<XdsMatcherList::FieldMatcher> matchers;
    matchers.emplace_back(
        nullptr,
        XdsMatcher::OnMatch(std::make_unique<TestAction>("skipped"), false));
    matchers.emplace_back(
        make_valid_predicate(),
        XdsMatcher::OnMatch(std::make_unique<TestAction>("matched"), false));
    XdsMatcherList matcher_list(std::move(matchers), std::nullopt);
    TestMatchContext context("/foo/bar");
    XdsMatcher::Result result;
    EXPECT_TRUE(matcher_list.FindMatches(context, result));
    EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("matched")));
  }
}

TEST(XdsMatcherExactMapTest, NullInputHandledSafely) {
  class NamedInput : public XdsMatcher::InputValue<absl::string_view> {
   public:
    explicit NamedInput(std::string name) : name_(std::move(name)) {}
    std::optional<absl::string_view> GetValue(
        const XdsMatcher::MatchContext& context) const override {
      return DownCast<const TestMatchContext&>(context).path();
    }
    static UniqueTypeName Type() {
      return GRPC_UNIQUE_TYPE_NAME_HERE("NamedInputExact");
    }
    UniqueTypeName type() const override { return Type(); }
    bool Equals(
        const XdsMatcher::InputValue<absl::string_view>& other) const override {
      if (other.type() != type()) return false;
      return name_ == DownCast<const NamedInput&>(other).name_;
    }
    std::string ToString() const override { return name_; }

   private:
    std::string name_;
  };
  auto make_map = []() {
    absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
    map.emplace("/foo", XdsMatcher::OnMatch(
                            std::make_unique<TestAction>("foo_action"), false));
    return map;
  };
  XdsMatcherExactMap null_a(nullptr, make_map(), std::nullopt);
  XdsMatcherExactMap null_b(nullptr, make_map(), std::nullopt);
  XdsMatcherExactMap valid_a(std::make_unique<NamedInput>("a"), make_map(),
                             std::nullopt);
  XdsMatcherExactMap valid_a2(std::make_unique<NamedInput>("a"), make_map(),
                              std::nullopt);
  XdsMatcherExactMap valid_b(std::make_unique<NamedInput>("b"), make_map(),
                             std::nullopt);

  EXPECT_EQ(null_a.ToString(),
            "XdsMatcherExactMap{input=null, map={{\"/foo\": "
            "{action=TestAction{name=foo_action}, keep_matching=false}}}}");
  EXPECT_EQ(valid_a.ToString(),
            "XdsMatcherExactMap{input=a, map={{\"/foo\": "
            "{action=TestAction{name=foo_action}, keep_matching=false}}}}");

  EXPECT_TRUE(null_a.Equals(null_b));
  EXPECT_FALSE(null_a.Equals(valid_a));
  EXPECT_FALSE(valid_a.Equals(null_a));
  EXPECT_TRUE(valid_a.Equals(valid_a2));
  EXPECT_FALSE(valid_a.Equals(valid_b));

  TestMatchContext context("/foo");
  {
    XdsMatcher::Result result;
    EXPECT_FALSE(null_a.FindMatches(context, result));
    EXPECT_TRUE(result.empty());
  }
  {
    XdsMatcherExactMap null_with_fallback(
        nullptr, make_map(),
        XdsMatcher::OnMatch(std::make_unique<TestAction>("fallback"), false));
    XdsMatcher::Result result;
    EXPECT_TRUE(null_with_fallback.FindMatches(context, result));
    EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("fallback")));
  }
}

TEST(XdsMatcherPrefixMapTest, NullInputHandledSafely) {
  class NamedInput : public XdsMatcher::InputValue<absl::string_view> {
   public:
    explicit NamedInput(std::string name) : name_(std::move(name)) {}
    std::optional<absl::string_view> GetValue(
        const XdsMatcher::MatchContext& context) const override {
      return DownCast<const TestMatchContext&>(context).path();
    }
    static UniqueTypeName Type() {
      return GRPC_UNIQUE_TYPE_NAME_HERE("NamedInputPrefix");
    }
    UniqueTypeName type() const override { return Type(); }
    bool Equals(
        const XdsMatcher::InputValue<absl::string_view>& other) const override {
      if (other.type() != type()) return false;
      return name_ == DownCast<const NamedInput&>(other).name_;
    }
    std::string ToString() const override { return name_; }

   private:
    std::string name_;
  };
  auto make_map = []() {
    absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
    map.emplace("/foo", XdsMatcher::OnMatch(
                            std::make_unique<TestAction>("foo_action"), false));
    return map;
  };
  XdsMatcherPrefixMap null_a(nullptr, make_map(), std::nullopt);
  XdsMatcherPrefixMap null_b(nullptr, make_map(), std::nullopt);
  XdsMatcherPrefixMap valid_a(std::make_unique<NamedInput>("a"), make_map(),
                              std::nullopt);
  XdsMatcherPrefixMap valid_a2(std::make_unique<NamedInput>("a"), make_map(),
                               std::nullopt);
  XdsMatcherPrefixMap valid_b(std::make_unique<NamedInput>("b"), make_map(),
                              std::nullopt);

  EXPECT_EQ(null_a.ToString(),
            "XdsMatcherPrefixMap{input=null, map={{\"/foo\": "
            "{action=TestAction{name=foo_action}, keep_matching=false}}}}");
  EXPECT_EQ(valid_a.ToString(),
            "XdsMatcherPrefixMap{input=a, map={{\"/foo\": "
            "{action=TestAction{name=foo_action}, keep_matching=false}}}}");

  EXPECT_TRUE(null_a.Equals(null_b));
  EXPECT_FALSE(null_a.Equals(valid_a));
  EXPECT_FALSE(valid_a.Equals(null_a));
  EXPECT_TRUE(valid_a.Equals(valid_a2));
  EXPECT_FALSE(valid_a.Equals(valid_b));

  TestMatchContext context("/foo/bar");
  {
    XdsMatcher::Result result;
    EXPECT_FALSE(null_a.FindMatches(context, result));
    EXPECT_TRUE(result.empty());
  }
  {
    XdsMatcherPrefixMap null_with_fallback(
        nullptr, make_map(),
        XdsMatcher::OnMatch(std::make_unique<TestAction>("fallback"), false));
    XdsMatcher::Result result;
    EXPECT_TRUE(null_with_fallback.FindMatches(context, result));
    EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("fallback")));
  }
}

TEST(PredicateTest, AndPredicate) {
  TestMatchContext context("/foo");
  auto predicate1 = std::make_unique<MockPredicate>();
  auto predicate2 = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate1, Match(::testing::_))
      .WillOnce(::testing::Return(true));
  EXPECT_CALL(*predicate2, Match(::testing::_))
      .WillOnce(::testing::Return(true));
  std::vector<std::unique_ptr<XdsMatcherList::Predicate>> predicates;
  predicates.push_back(std::move(predicate1));
  predicates.push_back(std::move(predicate2));
  auto and_predicate =
      XdsMatcherList::AndPredicate::Create(std::move(predicates));
  EXPECT_TRUE(and_predicate->Match(context));
}

TEST(PredicateTest, AndPredicateFail) {
  TestMatchContext context("/foo");
  auto predicate1 = std::make_unique<MockPredicate>();
  auto predicate2 = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate1, Match(::testing::_))
      .WillOnce(::testing::Return(true));
  EXPECT_CALL(*predicate2, Match(::testing::_))
      .WillOnce(::testing::Return(false));
  std::vector<std::unique_ptr<XdsMatcherList::Predicate>> predicates;
  predicates.push_back(std::move(predicate1));
  predicates.push_back(std::move(predicate2));
  auto and_predicate =
      XdsMatcherList::AndPredicate::Create(std::move(predicates));
  EXPECT_FALSE(and_predicate->Match(context));
}

TEST(PredicateTest, OrPredicate) {
  TestMatchContext context("/foo");
  auto predicate1 = std::make_unique<MockPredicate>();
  auto predicate2 = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate1, Match(::testing::_))
      .WillOnce(::testing::Return(false));
  EXPECT_CALL(*predicate2, Match(::testing::_))
      .WillOnce(::testing::Return(true));
  std::vector<std::unique_ptr<XdsMatcherList::Predicate>> predicates;
  predicates.push_back(std::move(predicate1));
  predicates.push_back(std::move(predicate2));
  auto or_predicate =
      XdsMatcherList::OrPredicate::Create(std::move(predicates));
  EXPECT_TRUE(or_predicate->Match(context));
}

TEST(PredicateTest, OrPredicateFail) {
  TestMatchContext context("/foo");
  auto predicate1 = std::make_unique<MockPredicate>();
  auto predicate2 = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate1, Match(::testing::_))
      .WillOnce(::testing::Return(false));
  EXPECT_CALL(*predicate2, Match(::testing::_))
      .WillOnce(::testing::Return(false));
  std::vector<std::unique_ptr<XdsMatcherList::Predicate>> predicates;
  predicates.push_back(std::move(predicate1));
  predicates.push_back(std::move(predicate2));
  auto or_predicate =
      XdsMatcherList::OrPredicate::Create(std::move(predicates));
  EXPECT_FALSE(or_predicate->Match(context));
}

TEST(PredicateTest, NotPredicate) {
  TestMatchContext context("/foo");
  auto predicate = std::make_unique<MockPredicate>();
  EXPECT_CALL(*predicate, Match(::testing::_))
      .WillOnce(::testing::Return(false));
  auto not_predicate =
      XdsMatcherList::NotPredicate::Create(std::move(predicate));
  EXPECT_TRUE(not_predicate->Match(context));
}

TEST(PredicateTest, NotPredicateMatchesAbsentInput) {
  TestMatchContext context("");
  auto not_predicate = XdsMatcherList::NotPredicate::Create(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestAbsentInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "").value())));
  EXPECT_TRUE(not_predicate->Match(context));
}

TEST(StringInputMatcherTest, AbsentInputDoesNotMatchEmptyExact) {
  XdsMatcherList::StringInputMatcher matcher(
      StringMatcher::Create(StringMatcher::Type::kExact, "").value());
  EXPECT_FALSE(matcher.Match(std::nullopt));
}

TEST(StringInputMatcherTest, AbsentInputDoesNotMatchMatchAllRegex) {
  XdsMatcherList::StringInputMatcher matcher(
      StringMatcher::Create(StringMatcher::Type::kSafeRegex, ".*").value());
  EXPECT_FALSE(matcher.Match(std::nullopt));
}

TEST(XdsMatcherExactMapTest, BasicMatch) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo", XdsMatcher::OnMatch(
                          std::make_unique<TestAction>("foo_action"), false));
  XdsMatcherExactMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                             std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("foo_action")));
}

TEST(XdsMatcherExactMapTest, MatchWithKeepMatching) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo", XdsMatcher::OnMatch(
                          std::make_unique<TestAction>("foo_action"), true));
  XdsMatcherExactMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                             std::nullopt);
  EXPECT_FALSE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("foo_action")));
}

TEST(XdsMatcherExactMapTest, BasicMatchNestedMatcher) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  std::vector<XdsMatcherList::FieldMatcher> nested_matchers;
  nested_matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("foo_action"), false));
  map.emplace("/foo",
              XdsMatcher::OnMatch(std::make_unique<XdsMatcherList>(
                                      std::move(nested_matchers), std::nullopt),
                                  false));
  XdsMatcherExactMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                             std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("foo_action")));
}

TEST(XdsMatcherExactMapTest, NoMatch) {
  TestMatchContext context("/bar");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo", XdsMatcher::OnMatch(
                          std::make_unique<TestAction>("foo_action"), false));
  XdsMatcherExactMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                             std::nullopt);
  EXPECT_FALSE(matcher.FindMatches(context, result));
  EXPECT_TRUE(result.empty());
}

TEST(XdsMatcherExactMapTest, OnNoMatch) {
  TestMatchContext context("/bar");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo", XdsMatcher::OnMatch(
                          std::make_unique<TestAction>("foo_action"), false));
  auto on_no_match = XdsMatcher::OnMatch(
      std::make_unique<TestAction>("no_match_action"), false);
  XdsMatcherExactMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                             std::move(on_no_match));
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("no_match_action")));
}

TEST(XdsMatcherExactMapTest, OnNoMatchWithKeepMatching) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo", XdsMatcher::OnMatch(
                          std::make_unique<TestAction>("foo_action"), true));
  auto on_no_match = XdsMatcher::OnMatch(
      std::make_unique<TestAction>("no_match_action"), false);
  XdsMatcherExactMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                             std::move(on_no_match));
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("foo_action"),
                                             IsTestAction("no_match_action")));
}

TEST(XdsMatcherExactMapTest, AbsentInputDoesNotMatchEmptyKey) {
  TestMatchContext context("");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("", XdsMatcher::OnMatch(std::make_unique<TestAction>("empty_key"),
                                      false));
  XdsMatcherExactMap matcher(std::make_unique<TestAbsentInput>(),
                             std::move(map), std::nullopt);
  EXPECT_FALSE(matcher.FindMatches(context, result));
  EXPECT_TRUE(result.empty());
}

TEST(XdsMatcherPrefixMapTest, ExactMatch) {
  TestMatchContext context("/foo/bar");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo/bar",
              XdsMatcher::OnMatch(
                  std::make_unique<TestAction>("exact_match_action"), false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result,
              ::testing::ElementsAre(IsTestAction("exact_match_action")));
}

TEST(XdsMatcherPrefixMapTest, PrefixMatch) {
  TestMatchContext context("/foo/bar/baz");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo/",
              XdsMatcher::OnMatch(
                  std::make_unique<TestAction>("prefix_match_action"), false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result,
              ::testing::ElementsAre(IsTestAction("prefix_match_action")));
}

TEST(XdsMatcherPrefixMapTest, BasicMatchNestedMatcher) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  std::vector<XdsMatcherList::FieldMatcher> nested_matchers;
  nested_matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("foo_action"), false));
  map.emplace("/foo",
              XdsMatcher::OnMatch(std::make_unique<XdsMatcherList>(
                                      std::move(nested_matchers), std::nullopt),
                                  false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("foo_action")));
}

TEST(XdsMatcherPrefixMapTest, PrefixMatchWithKeepMatching) {
  TestMatchContext context("/foo/bar/baz");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo/",
              XdsMatcher::OnMatch(
                  std::make_unique<TestAction>("prefix_match_action"), true));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_FALSE(matcher.FindMatches(context, result));
  EXPECT_THAT(result,
              ::testing::ElementsAre(IsTestAction("prefix_match_action")));
}

TEST(XdsMatcherPrefixMapTest, ChoosesLongestMatchingPrefix) {
  TestMatchContext context("/foo/bar/baz");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo/",
              XdsMatcher::OnMatch(
                  std::make_unique<TestAction>("shorter_prefix"), false));
  map.emplace("/foo/bar/",
              XdsMatcher::OnMatch(std::make_unique<TestAction>("longer_prefix"),
                                  false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("longer_prefix")));
}

TEST(XdsMatcherPrefixMapTest, PrefixMatchKeepMatchingMultipleMatch) {
  TestMatchContext context("/foo/bar/baz");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo", XdsMatcher::OnMatch(std::make_unique<TestAction>("first"),
                                          false));
  map.emplace("/foo/bar", XdsMatcher::OnMatch(
                              std::make_unique<TestAction>("second"), false));
  map.emplace("/foo/bar/baz",
              XdsMatcher::OnMatch(std::make_unique<TestAction>("third"), true));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("third"),
                                             IsTestAction("second")));
}

TEST(XdsMatcherPrefixMapTest, MatchIgnoredIfNestedMatcherDoesNotMatch) {
  TestMatchContext context("/foo/bar/baz");
  XdsMatcher::Result result;
  std::vector<XdsMatcherList::FieldMatcher> nested_matchers;
  nested_matchers.emplace_back(
      XdsMatcherList::CreateSinglePredicate(
          std::make_unique<TestPathInput>(),
          std::make_unique<XdsMatcherList::StringInputMatcher>(
              StringMatcher::Create(StringMatcher::Type::kExact, "/foo")
                  .value())),
      XdsMatcher::OnMatch(std::make_unique<TestAction>("nested"), false));
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo/bar",
              XdsMatcher::OnMatch(
                  std::make_unique<TestAction>("shorter_prefix"), false));
  map.emplace("/foo/bar/baz",
              XdsMatcher::OnMatch(std::make_unique<XdsMatcherList>(
                                      std::move(nested_matchers), std::nullopt),
                                  false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("shorter_prefix")));
}

TEST(XdsMatcherPrefixMapTest, NoMatch) {
  TestMatchContext context("/qux");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo/", XdsMatcher::OnMatch(
                           std::make_unique<TestAction>("foo_action"), false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_FALSE(matcher.FindMatches(context, result));
  EXPECT_TRUE(result.empty());
}

TEST(XdsMatcherPrefixMapTest, OnNoMatch) {
  TestMatchContext context("/qux");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo/", XdsMatcher::OnMatch(
                           std::make_unique<TestAction>("foo_action"), false));
  auto on_no_match = XdsMatcher::OnMatch(
      std::make_unique<TestAction>("no_match_action"), false);
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::move(on_no_match));
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("no_match_action")));
}

TEST(XdsMatcherPrefixMapTest, OnNoMatchWithKeepMatching) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("/foo", XdsMatcher::OnMatch(
                          std::make_unique<TestAction>("foo_action"), true));
  auto on_no_match = XdsMatcher::OnMatch(
      std::make_unique<TestAction>("no_match_action"), false);
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::move(on_no_match));
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("foo_action"),
                                             IsTestAction("no_match_action")));
}

TEST(XdsMatcherPrefixMapTest, EmptyPrefixMatchesAnyInput) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("", XdsMatcher::OnMatch(
                      std::make_unique<TestAction>("empty_prefix"), false));
  auto on_no_match = XdsMatcher::OnMatch(
      std::make_unique<TestAction>("no_match_action"), false);
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::move(on_no_match));
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("empty_prefix")));
}

TEST(XdsMatcherPrefixMapTest, EmptyPrefixMatchesEmptyInput) {
  TestMatchContext context("");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("", XdsMatcher::OnMatch(
                      std::make_unique<TestAction>("empty_prefix"), false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("empty_prefix")));
}

TEST(XdsMatcherPrefixMapTest, LongerPrefixPreferredOverEmptyPrefix) {
  TestMatchContext context("/foo/bar");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("", XdsMatcher::OnMatch(
                      std::make_unique<TestAction>("empty_prefix"), false));
  map.emplace("/foo", XdsMatcher::OnMatch(
                          std::make_unique<TestAction>("foo_prefix"), false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("foo_prefix")));
}

TEST(XdsMatcherPrefixMapTest, EmptyPrefixMatchedLastWithKeepMatching) {
  TestMatchContext context("/foo/bar");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("", XdsMatcher::OnMatch(
                      std::make_unique<TestAction>("empty_prefix"), false));
  map.emplace("/foo", XdsMatcher::OnMatch(
                          std::make_unique<TestAction>("foo_prefix"), true));
  XdsMatcherPrefixMap matcher(std::make_unique<TestPathInput>(), std::move(map),
                              std::nullopt);
  EXPECT_TRUE(matcher.FindMatches(context, result));
  EXPECT_THAT(result, ::testing::ElementsAre(IsTestAction("foo_prefix"),
                                             IsTestAction("empty_prefix")));
}

TEST(XdsMatcherPrefixMapTest, AbsentInputDoesNotMatchEmptyPrefix) {
  TestMatchContext context("/foo");
  XdsMatcher::Result result;
  absl::flat_hash_map<std::string, XdsMatcher::OnMatch> map;
  map.emplace("", XdsMatcher::OnMatch(
                      std::make_unique<TestAction>("empty_prefix"), false));
  XdsMatcherPrefixMap matcher(std::make_unique<TestAbsentInput>(),
                              std::move(map), std::nullopt);
  EXPECT_FALSE(matcher.FindMatches(context, result));
  EXPECT_TRUE(result.empty());
}

//
// RpcMatchContext tests
//

// The composite filter's matcher must resolve the authority the same way as
// routing and RBAC.
TEST(RpcMatchContextGetHeaderValueTest, MismatchedHeadersUseAuthority) {
  grpc_metadata_batch md;
  md.Set(HttpAuthorityMetadata(), Slice::FromStaticString("authority"));
  md.Set(HostMetadata(), Slice::FromStaticString("host"));
  RpcMatchContext context(&md);
  EXPECT_EQ(context.GetHeaderValue("host"), "authority");
  EXPECT_EQ(context.GetHeaderValue(":authority"), "authority");
}

TEST(RpcMatchContextGetHeaderValueTest, HostOnlyUsesHost) {
  grpc_metadata_batch md;
  md.Set(HostMetadata(), Slice::FromStaticString("host"));
  RpcMatchContext context(&md);
  EXPECT_EQ(context.GetHeaderValue("host"), "host");
  EXPECT_EQ(context.GetHeaderValue(":authority"), "host");
}

TEST(RpcMatchContextGetHeaderValueTest, TeIsHidden) {
  grpc_metadata_batch md;
  md.Set(TeMetadata(), TeMetadata::kTrailers);
  md.Append("x-foo", Slice::FromStaticString("bar"),
            [](absl::string_view, const Slice&) { FAIL(); });
  RpcMatchContext context(&md);
  EXPECT_EQ(context.GetHeaderValue("te"), std::nullopt);
  EXPECT_EQ(context.GetHeaderValue("x-foo"), "bar");
}

}  // namespace
}  // namespace testing
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

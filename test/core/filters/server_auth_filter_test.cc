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

#include <grpc/credentials.h>
#include <grpc/grpc.h>
#include <grpc/grpc_security.h>
#include <grpc/slice.h>
#include <grpc/status.h>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/call/call_spine.h"
#include "src/core/call/metadata.h"
#include "src/core/credentials/transport/fake/fake_credentials.h"
#include "src/core/filter/auth/auth_filters.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/promise/map.h"
#include "src/core/lib/promise/poll.h"
#include "src/core/lib/promise/status_flag.h"
#include "src/core/transport/auth_context.h"
#include "src/core/util/ref_counted_ptr.h"
#include "test/core/call/yodel/yodel_test.h"
#include "test/core/filters/filter_matchers.h"
#include "test/core/filters/filter_test.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace {

constexpr char kCustomAuthKey[] = "x-custom-auth";
constexpr char kKnownTraitKey[] = "user-agent";
constexpr char kPreservedKey[] = "x-preserved";

struct TestMetadataProcessor {
  bool complete_inline = false;
  grpc_status_code inline_status = GRPC_STATUS_OK;
  const char* inline_error_details = nullptr;
  std::vector<std::string> inline_consumed_keys;

  grpc_process_auth_metadata_done_cb cb = nullptr;
  void* user_data = nullptr;

  static void Process(void* state, grpc_auth_context* /*context*/,
                      const grpc_metadata* /*md*/, size_t /*num_md*/,
                      grpc_process_auth_metadata_done_cb cb, void* user_data) {
    auto* self = static_cast<TestMetadataProcessor*>(state);
    self->cb = cb;
    self->user_data = user_data;
    if (self->complete_inline) {
      self->Complete(self->inline_status, self->inline_consumed_keys,
                     self->inline_error_details);
    }
  }

  bool started() const { return cb != nullptr; }

  void Complete(grpc_status_code status,
                const std::vector<std::string>& consumed_keys,
                const char* error_details = nullptr) {
    std::vector<grpc_metadata> consumed;
    consumed.reserve(consumed_keys.size());
    for (const std::string& key : consumed_keys) {
      grpc_metadata entry;
      entry.key = grpc_slice_from_static_buffer(key.data(), key.size());
      entry.value = grpc_slice_from_static_string("");
      consumed.push_back(entry);
    }
    auto cb_to_run = std::exchange(cb, nullptr);
    cb_to_run(user_data, consumed.empty() ? nullptr : consumed.data(),
              consumed.size(), nullptr, 0, status, error_details);
  }
};

class ServerAuthFilterTest : public FilterTest {
 protected:
  using FilterTest::FilterTest;

  absl::Status Init(bool attach_processor = true) {
    RefCountedPtr<grpc_server_credentials> creds(
        grpc_fake_transport_security_server_credentials_create());
    if (attach_processor) {
      grpc_server_credentials_set_auth_metadata_processor(
          creds.get(), {TestMetadataProcessor::Process, nullptr, &processor_});
    }
    auto auth_context = MakeRefCounted<grpc_auth_context>(nullptr);
    return CreateFilterChain<ServerAuthFilter>(
        ChannelArgs().SetObject(std::move(creds)).SetObject(auth_context));
  }

  void StartCallAndPullInitialMetadata(bool wait_for_processor = true) {
    call_initiator_.emplace(
        StartCall(NewClientMetadata({{kCustomAuthKey, "token-val"},
                                     {kKnownTraitKey, "test-agent/1.0"},
                                     {kPreservedKey, "keep-val"}})));
    call_handler_ = GetNextHandler();
    ASSERT_TRUE(call_handler_.has_value());
    call_handler_->SpawnInfallible(
        "pull-client-initial-metadata",
        [handler = *call_handler_, result = pulled_]() mutable {
          return Map(
              handler.UntilCallCompletes(handler.PullClientInitialMetadata()),
              [result](ValueOrFailure<ClientMetadataHandle> md) {
                *result = std::move(md);
                return Empty{};
              });
        });
    if (wait_for_processor) {
      TickUntilTrue([this]() { return processor_.started(); });
    }
  }

  void Cleanup() override {
    call_initiator_.reset();
    call_handler_.reset();
  }

  TestMetadataProcessor processor_;
  std::optional<CallInitiator> call_initiator_;
  std::optional<CallHandler> call_handler_;
  std::shared_ptr<std::optional<ValueOrFailure<ClientMetadataHandle>>> pulled_ =
      std::make_shared<std::optional<ValueOrFailure<ClientMetadataHandle>>>();
};

FILTER_TEST(ServerAuthFilterTest, PassThroughWithoutProcessor) {
  ASSERT_TRUE(Init(/*attach_processor=*/false).ok());
  StartCallAndPullInitialMetadata(/*wait_for_processor=*/false);
  TickUntilTrue([this]() { return pulled_->has_value(); });
  ASSERT_TRUE((*pulled_)->ok());
  const ClientMetadata& md = ****pulled_;
  EXPECT_THAT(md, HasMetadataKeyValue(kCustomAuthKey, "token-val"));
  EXPECT_THAT(md, HasMetadataKeyValue(kKnownTraitKey, "test-agent/1.0"));
  EXPECT_THAT(md, HasMetadataKeyValue(kPreservedKey, "keep-val"));
  pulled_->reset();
  call_handler_->SpawnPushServerTrailingMetadata(
      ServerMetadataFromStatus(absl::OkStatus()));
  EXPECT_TRUE(PullServerTrailingStatus(*call_initiator_).ok());
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest, RemovesConsumedMetadataOnSuccess) {
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata();
  processor_.Complete(GRPC_STATUS_OK, {kCustomAuthKey, kKnownTraitKey});
  TickUntilTrue([this]() { return pulled_->has_value(); });
  ASSERT_TRUE((*pulled_)->ok());
  const ClientMetadata& md = ****pulled_;
  EXPECT_THAT(md, HasMetadataKeyValue(kPreservedKey, "keep-val"));
  std::string buffer;
  EXPECT_FALSE(md.GetStringValue(kCustomAuthKey, &buffer).has_value());
  EXPECT_FALSE(md.GetStringValue(kKnownTraitKey, &buffer).has_value());
  pulled_->reset();
  call_handler_->SpawnPushServerTrailingMetadata(
      ServerMetadataFromStatus(absl::OkStatus()));
  EXPECT_TRUE(PullServerTrailingStatus(*call_initiator_).ok());
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest, SynchronousProcessorRemovesConsumedMetadata) {
  processor_.complete_inline = true;
  processor_.inline_status = GRPC_STATUS_OK;
  processor_.inline_consumed_keys = {kCustomAuthKey, kKnownTraitKey};
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata(/*wait_for_processor=*/false);
  TickUntilTrue([this]() { return pulled_->has_value(); });
  ASSERT_TRUE((*pulled_)->ok());
  const ClientMetadata& md = ****pulled_;
  EXPECT_THAT(md, HasMetadataKeyValue(kPreservedKey, "keep-val"));
  std::string buffer;
  EXPECT_FALSE(md.GetStringValue(kCustomAuthKey, &buffer).has_value());
  EXPECT_FALSE(md.GetStringValue(kKnownTraitKey, &buffer).has_value());
  pulled_->reset();
  call_handler_->SpawnPushServerTrailingMetadata(
      ServerMetadataFromStatus(absl::OkStatus()));
  EXPECT_TRUE(PullServerTrailingStatus(*call_initiator_).ok());
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest,
            SuccessWithoutConsumedMetadataPreservesHeaders) {
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata();
  processor_.Complete(GRPC_STATUS_OK, {});
  TickUntilTrue([this]() { return pulled_->has_value(); });
  ASSERT_TRUE((*pulled_)->ok());
  const ClientMetadata& md = ****pulled_;
  EXPECT_THAT(md, HasMetadataKeyValue(kCustomAuthKey, "token-val"));
  EXPECT_THAT(md, HasMetadataKeyValue(kKnownTraitKey, "test-agent/1.0"));
  EXPECT_THAT(md, HasMetadataKeyValue(kPreservedKey, "keep-val"));
  pulled_->reset();
  call_handler_->SpawnPushServerTrailingMetadata(
      ServerMetadataFromStatus(absl::OkStatus()));
  EXPECT_TRUE(PullServerTrailingStatus(*call_initiator_).ok());
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest, ErrorStatusFailsCall) {
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata();
  processor_.Complete(GRPC_STATUS_UNAUTHENTICATED, {kCustomAuthKey},
                      "access denied");
  TickUntilTrue([this]() { return pulled_->has_value(); });
  EXPECT_FALSE((*pulled_)->ok());
  pulled_->reset();
  absl::Status status = PullServerTrailingStatus(*call_initiator_);
  EXPECT_EQ(status.code(), absl::StatusCode::kUnauthenticated);
  EXPECT_EQ(status.message(), "access denied");
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest,
            ErrorStatusWithNullDetailsUsesDefaultMessage) {
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata();
  processor_.Complete(GRPC_STATUS_PERMISSION_DENIED, {}, nullptr);
  TickUntilTrue([this]() { return pulled_->has_value(); });
  EXPECT_FALSE((*pulled_)->ok());
  pulled_->reset();
  absl::Status status = PullServerTrailingStatus(*call_initiator_);
  EXPECT_EQ(status.code(), absl::StatusCode::kPermissionDenied);
  EXPECT_EQ(status.message(), "Authentication metadata processing failed.");
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest,
            DeferredSuccessWithConsumedMetadataOnCancelledCall) {
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata();
  call_initiator_->SpawnCancel();
  TickUntilTrue([this]() { return pulled_->has_value(); });
  EXPECT_FALSE((*pulled_)->ok());
  pulled_->reset();
  processor_.Complete(GRPC_STATUS_OK, {kCustomAuthKey});
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest,
            DeferredSuccessWithKnownTraitConsumedOnCancelledCall) {
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata();
  call_initiator_->SpawnCancel();
  TickUntilTrue([this]() { return pulled_->has_value(); });
  EXPECT_FALSE((*pulled_)->ok());
  pulled_->reset();
  processor_.Complete(GRPC_STATUS_OK, {kKnownTraitKey});
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest,
            DeferredSuccessWithNullConsumedMetadataOnCancelledCall) {
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata();
  call_initiator_->SpawnCancel();
  TickUntilTrue([this]() { return pulled_->has_value(); });
  EXPECT_FALSE((*pulled_)->ok());
  pulled_->reset();
  processor_.Complete(GRPC_STATUS_OK, {});
  WaitForAllPendingWork();
}

FILTER_TEST(ServerAuthFilterTest, DeferredErrorOnCancelledCall) {
  ASSERT_TRUE(Init().ok());
  StartCallAndPullInitialMetadata();
  call_initiator_->SpawnCancel();
  TickUntilTrue([this]() { return pulled_->has_value(); });
  EXPECT_FALSE((*pulled_)->ok());
  pulled_->reset();
  processor_.Complete(GRPC_STATUS_UNAUTHENTICATED, {kCustomAuthKey},
                      "access denied");
  WaitForAllPendingWork();
}

}  // namespace
}  // namespace grpc_core

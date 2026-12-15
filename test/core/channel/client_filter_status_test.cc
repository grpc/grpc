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

#include <grpc/grpc.h>
#include <grpc/slice.h>
#include <grpc/status.h>
#include <grpc/support/time.h>

#include <cstring>
#include <memory>

#include "src/core/call/metadata_batch.h"
#include "src/core/channelz/property_list.h"
#include "src/core/config/core_configuration.h"
#include "src/core/ext/transport/inproc/inproc_transport.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/channel/channel_fwd.h"
#include "src/core/lib/channel/promise_based_filter.h"
#include "src/core/lib/surface/channel_init.h"
#include "src/core/lib/surface/channel_stack_type.h"
#include "src/core/util/notification.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace {

// A client filter that fails the call when server initial metadata arrives.
class FailOnServerInitialMetadataFilter
    : public ImplementChannelFilter<FailOnServerInitialMetadataFilter> {
 public:
  static const grpc_channel_filter kFilter;
  static absl::string_view TypeName() {
    return "fail_on_server_initial_metadata";
  }
  static absl::StatusOr<std::unique_ptr<FailOnServerInitialMetadataFilter>>
  Create(const ChannelArgs&, ChannelFilter::Args) {
    return std::make_unique<FailOnServerInitialMetadataFilter>();
  }

  class Call {
   public:
    static const NoInterceptor OnClientInitialMetadata;
    absl::Status OnServerInitialMetadata(ServerMetadata&) {
      return absl::PermissionDeniedError("failed by filter");
    }
    static const NoInterceptor OnServerTrailingMetadata;
    static const NoInterceptor OnClientToServerMessage;
    static const NoInterceptor OnClientToServerHalfClose;
    static const NoInterceptor OnServerToClientMessage;
    static const NoInterceptor OnFinalize;
    channelz::PropertyList ChannelzProperties() {
      return channelz::PropertyList();
    }
  };
};

const NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnClientInitialMetadata;
const NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnServerTrailingMetadata;
const NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnClientToServerMessage;
const NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnClientToServerHalfClose;
const NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnServerToClientMessage;
const NoInterceptor FailOnServerInitialMetadataFilter::Call::OnFinalize;

const grpc_channel_filter FailOnServerInitialMetadataFilter::kFilter =
    MakePromiseBasedFilter<FailOnServerInitialMetadataFilter,
                           FilterEndpoint::kClient,
                           kFilterExaminesServerInitialMetadata>();

struct NotifyFunctor : public grpc_completion_queue_functor {
  NotifyFunctor() {
    functor_run = &Run;
    inlineable = 1;
  }
  static void Run(grpc_completion_queue_functor* f, int /*ok*/) {
    static_cast<NotifyFunctor*>(f)->done.Notify();
  }
  Notification done;
};

// Completion of the client's receive batch. Releases the application's
// reference to the call from inside the completion callback.
struct ReleaseCallFunctor : public grpc_completion_queue_functor {
  ReleaseCallFunctor() {
    functor_run = &Run;
    inlineable = 1;
  }
  static void Run(grpc_completion_queue_functor* f, int /*ok*/) {
    auto* self = static_cast<ReleaseCallFunctor*>(f);
    self->status_seen = self->status;
    grpc_call_unref(self->call);
    self->call = nullptr;
    self->done.Notify();
  }
  grpc_call* call = nullptr;
  grpc_metadata_array initial_metadata;
  grpc_metadata_array trailing_metadata;
  grpc_status_code status = GRPC_STATUS_OK;
  grpc_status_code status_seen = GRPC_STATUS_OK;
  grpc_slice details = grpc_empty_slice();
  Notification done;
};

TEST(ClientFilterStatusTest, ErrorFromServerInitialMetadata) {
  CoreConfiguration::Reset();
  CoreConfiguration::RegisterEphemeralBuilder(
      [](CoreConfiguration::Builder* builder) {
        builder->channel_init()
            ->RegisterFilter<FailOnServerInitialMetadataFilter>(
                GRPC_CLIENT_DIRECT_CHANNEL)
            .FloatToTop();
      });
  grpc_init();

  // Pin the legacy filter-stack inproc transport so this test exercises the
  // promise-based filter adaptor even if promise_based_inproc_transport is on.
  const ChannelArgs args = ChannelArgs().Set(
      "grpc.experimental.promise_based_inproc_transport", false);

  grpc_completion_queue* server_cq =
      grpc_completion_queue_create_for_next(nullptr);
  grpc_server* server = grpc_server_create(args.ToC().get(), nullptr);
  grpc_server_register_completion_queue(server, server_cq, nullptr);
  grpc_server_start(server);
  grpc_channel* channel =
      grpc_inproc_channel_create(server, args.ToC().get(), nullptr);

  NotifyFunctor shutdown_functor;
  grpc_completion_queue* client_cq =
      grpc_completion_queue_create_for_callback(&shutdown_functor, nullptr);

  grpc_call* server_call = nullptr;
  grpc_call_details call_details;
  grpc_metadata_array request_metadata;
  grpc_call_details_init(&call_details);
  grpc_metadata_array_init(&request_metadata);
  ASSERT_EQ(grpc_server_request_call(server, &server_call, &call_details,
                                     &request_metadata, server_cq, server_cq,
                                     reinterpret_cast<void*>(1)),
            GRPC_CALL_OK);

  NotifyFunctor send_functor;
  ReleaseCallFunctor recv_functor;
  grpc_metadata_array_init(&recv_functor.initial_metadata);
  grpc_metadata_array_init(&recv_functor.trailing_metadata);
  gpr_timespec deadline = grpc_timeout_seconds_to_deadline(10);
  grpc_slice method = grpc_slice_from_static_string("/test.Svc/Method");
  recv_functor.call =
      grpc_channel_create_call(channel, nullptr, GRPC_PROPAGATE_DEFAULTS,
                               client_cq, method, nullptr, deadline, nullptr);
  grpc_slice_unref(method);

  grpc_op send_ops[2];
  std::memset(send_ops, 0, sizeof(send_ops));
  send_ops[0].op = GRPC_OP_SEND_INITIAL_METADATA;
  send_ops[1].op = GRPC_OP_SEND_CLOSE_FROM_CLIENT;
  ASSERT_EQ(grpc_call_start_batch(recv_functor.call, send_ops, 2, &send_functor,
                                  nullptr),
            GRPC_CALL_OK);
  ASSERT_TRUE(
      send_functor.done.WaitForNotificationWithTimeout(absl::Seconds(10)));

  grpc_event ev = grpc_completion_queue_next(
      server_cq, grpc_timeout_seconds_to_deadline(10), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  ASSERT_EQ(ev.success, 1);

  grpc_op recv_ops[2];
  std::memset(recv_ops, 0, sizeof(recv_ops));
  recv_ops[0].op = GRPC_OP_RECV_INITIAL_METADATA;
  recv_ops[0].data.recv_initial_metadata.recv_initial_metadata =
      &recv_functor.initial_metadata;
  recv_ops[1].op = GRPC_OP_RECV_STATUS_ON_CLIENT;
  recv_ops[1].data.recv_status_on_client.trailing_metadata =
      &recv_functor.trailing_metadata;
  recv_ops[1].data.recv_status_on_client.status = &recv_functor.status;
  recv_ops[1].data.recv_status_on_client.status_details = &recv_functor.details;
  ASSERT_EQ(grpc_call_start_batch(recv_functor.call, recv_ops, 2, &recv_functor,
                                  nullptr),
            GRPC_CALL_OK);

  int was_cancelled = 0;
  grpc_op server_ops[2];
  std::memset(server_ops, 0, sizeof(server_ops));
  server_ops[0].op = GRPC_OP_SEND_INITIAL_METADATA;
  server_ops[1].op = GRPC_OP_RECV_CLOSE_ON_SERVER;
  server_ops[1].data.recv_close_on_server.cancelled = &was_cancelled;
  ASSERT_EQ(grpc_call_start_batch(server_call, server_ops, 2,
                                  reinterpret_cast<void*>(2), nullptr),
            GRPC_CALL_OK);

  ASSERT_TRUE(
      recv_functor.done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  EXPECT_EQ(recv_functor.status_seen, GRPC_STATUS_PERMISSION_DENIED);

  ev = grpc_completion_queue_next(
      server_cq, grpc_timeout_seconds_to_deadline(10), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);

  grpc_call_unref(server_call);
  grpc_call_details_destroy(&call_details);
  grpc_metadata_array_destroy(&request_metadata);
  grpc_metadata_array_destroy(&recv_functor.initial_metadata);
  grpc_metadata_array_destroy(&recv_functor.trailing_metadata);
  grpc_slice_unref(recv_functor.details);
  grpc_channel_destroy(channel);
  grpc_server_shutdown_and_notify(server, server_cq,
                                  reinterpret_cast<void*>(3));
  ev = grpc_completion_queue_next(
      server_cq, grpc_timeout_seconds_to_deadline(10), nullptr);
  ASSERT_EQ(ev.type, GRPC_OP_COMPLETE);
  grpc_server_destroy(server);
  grpc_completion_queue_shutdown(server_cq);
  while (true) {
    ev = grpc_completion_queue_next(
        server_cq, grpc_timeout_seconds_to_deadline(10), nullptr);
    ASSERT_NE(ev.type, GRPC_QUEUE_TIMEOUT);
    if (ev.type == GRPC_QUEUE_SHUTDOWN) break;
  }
  grpc_completion_queue_destroy(server_cq);
  grpc_completion_queue_shutdown(client_cq);
  ASSERT_TRUE(
      shutdown_functor.done.WaitForNotificationWithTimeout(absl::Seconds(10)));
  grpc_completion_queue_destroy(client_cq);
  grpc_shutdown();
  CoreConfiguration::Reset();
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

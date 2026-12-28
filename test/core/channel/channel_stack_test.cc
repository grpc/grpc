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

#include "src/core/lib/channel/channel_stack.h"

#include <grpc/status.h>
#include <grpc/support/alloc.h>

#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "src/core/call/metadata_batch.h"
#include "src/core/channelz/property_list.h"
#include "src/core/config/core_configuration.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/channel/channel_args_preconditioning.h"
#include "src/core/lib/channel/promise_based_filter.h"
#include "src/core/lib/iomgr/call_combiner.h"
#include "src/core/lib/iomgr/closure.h"
#include "src/core/lib/iomgr/error.h"
#include "src/core/lib/iomgr/exec_ctx.h"
#include "src/core/lib/resource_quota/arena.h"
#include "src/core/lib/transport/transport.h"
#include "src/core/util/debug_location.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/status_helper.h"
#include "src/core/util/time.h"
#include "src/core/util/unique_type_name.h"
#include "test/core/test_util/test_config.h"
#include "gtest/gtest.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

static grpc_error_handle channel_init_func(grpc_channel_element* elem,
                                           grpc_channel_element_args* args) {
  int test_value = args->channel_args.GetInt("test_key").value_or(-1);
  EXPECT_EQ(test_value, 42);
  auto* ee = args->channel_args
                 .GetObject<grpc_event_engine::experimental::EventEngine>();
  EXPECT_NE(ee, nullptr);
  EXPECT_TRUE(args->is_first);
  EXPECT_TRUE(args->is_last);
  *static_cast<int*>(elem->channel_data) = 0;
  return absl::OkStatus();
}

static grpc_error_handle call_init_func(
    grpc_call_element* elem, const grpc_call_element_args* /*args*/) {
  ++*static_cast<int*>(elem->channel_data);
  *static_cast<int*>(elem->call_data) = 0;
  return absl::OkStatus();
}

static void channel_destroy_func(grpc_channel_element* /*elem*/) {}

static void call_destroy_func(grpc_call_element* elem,
                              const grpc_call_final_info* /*final_info*/,
                              grpc_closure* /*ignored*/) {
  ++*static_cast<int*>(elem->channel_data);
}

static void call_func(grpc_call_element* elem,
                      grpc_transport_stream_op_batch* /*op*/) {
  ++*static_cast<int*>(elem->call_data);
}

static void channel_func(grpc_channel_element* elem,
                         grpc_transport_op* /*op*/) {
  ++*static_cast<int*>(elem->channel_data);
}

static void free_channel(void* arg, grpc_error_handle /*error*/) {
  grpc_channel_stack_destroy(static_cast<grpc_channel_stack*>(arg));
  gpr_free(arg);
}

static void free_call(void* arg, grpc_error_handle /*error*/) {
  grpc_call_stack_destroy(static_cast<grpc_call_stack*>(arg), nullptr, nullptr);
  gpr_free(arg);
}

TEST(ChannelStackTest, CreateChannelStack) {
  const grpc_channel_filter filter = {
      call_func,
      channel_func,
      sizeof(int),
      call_init_func,
      grpc_call_stack_ignore_set_pollset_or_pollset_set,
      call_destroy_func,
      sizeof(int),
      channel_init_func,
      grpc_channel_stack_no_post_init,
      channel_destroy_func,
      grpc_channel_next_get_info,
      GRPC_UNIQUE_TYPE_NAME_HERE("some_test_filter")};
  std::vector<grpc_core::FilterAndConfig> filters = {{&filter, nullptr}};
  grpc_channel_stack* channel_stack;
  grpc_call_stack* call_stack;
  grpc_channel_element* channel_elem;
  grpc_call_element* call_elem;
  int* channel_data;
  int* call_data;
  grpc_core::ExecCtx exec_ctx;

  channel_stack = static_cast<grpc_channel_stack*>(
      gpr_malloc(grpc_channel_stack_size(filters)));
  auto channel_args = grpc_core::CoreConfiguration::Get()
                          .channel_args_preconditioning()
                          .PreconditionChannelArgs(nullptr)
                          .Set("test_key", 42);
  ASSERT_TRUE(GRPC_LOG_IF_ERROR(
      "grpc_channel_stack_init",
      grpc_channel_stack_init(1, free_channel, channel_stack, filters,
                              channel_args, "test", channel_stack)));
  EXPECT_EQ(channel_stack->count, 1);
  channel_elem = grpc_channel_stack_element(channel_stack, 0);
  channel_data = static_cast<int*>(channel_elem->channel_data);
  EXPECT_EQ(*channel_data, 0);

  call_stack =
      static_cast<grpc_call_stack*>(gpr_malloc(channel_stack->call_stack_size));
  const grpc_call_element_args args = {
      call_stack,                         // call_stack
      nullptr,                            // server_transport_data
      gpr_get_cycle_counter(),            // start_time
      grpc_core::Timestamp::InfFuture(),  // deadline
      nullptr,                            // arena
      nullptr,                            // call_combiner
  };
  grpc_error_handle error =
      grpc_call_stack_init(channel_stack, 1, free_call, call_stack, &args);
  ASSERT_TRUE(error.ok()) << grpc_core::StatusToString(error);
  EXPECT_EQ(call_stack->count, 1);
  call_elem = grpc_call_stack_element(call_stack, 0);
  EXPECT_EQ(call_elem->filter, channel_elem->filter);
  EXPECT_EQ(call_elem->channel_data, channel_elem->channel_data);
  call_data = static_cast<int*>(call_elem->call_data);
  EXPECT_EQ(*call_data, 0);
  EXPECT_EQ(*channel_data, 1);

  GRPC_CALL_STACK_UNREF(call_stack, "done");
  grpc_core::ExecCtx::Get()->Flush();
  EXPECT_EQ(*channel_data, 2);

  GRPC_CHANNEL_STACK_UNREF(channel_stack, "done");
}

namespace {

// A client filter that fails the call when server initial metadata arrives.
class FailOnServerInitialMetadataFilter
    : public grpc_core::ImplementChannelFilter<
          FailOnServerInitialMetadataFilter> {
 public:
  static const grpc_channel_filter kFilter;
  static absl::string_view TypeName() {
    return "fail_on_server_initial_metadata";
  }
  static absl::StatusOr<std::unique_ptr<FailOnServerInitialMetadataFilter>>
  Create(const grpc_core::ChannelArgs&, grpc_core::ChannelFilter::Args) {
    return std::make_unique<FailOnServerInitialMetadataFilter>();
  }

  class Call {
   public:
    static const grpc_core::NoInterceptor OnClientInitialMetadata;
    absl::Status OnServerInitialMetadata(grpc_core::ServerMetadata&) {
      return absl::PermissionDeniedError("failed by filter");
    }
    static const grpc_core::NoInterceptor OnServerTrailingMetadata;
    static const grpc_core::NoInterceptor OnClientToServerMessage;
    static const grpc_core::NoInterceptor OnClientToServerHalfClose;
    static const grpc_core::NoInterceptor OnServerToClientMessage;
    static const grpc_core::NoInterceptor OnFinalize;
    grpc_core::channelz::PropertyList ChannelzProperties() {
      return grpc_core::channelz::PropertyList();
    }
  };
};

const grpc_core::NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnClientInitialMetadata;
const grpc_core::NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnServerTrailingMetadata;
const grpc_core::NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnClientToServerMessage;
const grpc_core::NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnClientToServerHalfClose;
const grpc_core::NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnServerToClientMessage;
const grpc_core::NoInterceptor
    FailOnServerInitialMetadataFilter::Call::OnFinalize;

const grpc_channel_filter FailOnServerInitialMetadataFilter::kFilter =
    grpc_core::MakePromiseBasedFilter<
        FailOnServerInitialMetadataFilter, grpc_core::FilterEndpoint::kClient,
        grpc_core::kFilterExaminesServerInitialMetadata>();

// A terminal filter that captures recv_* callbacks and holds cancel_stream's
// on_complete closure until the test explicitly runs it.
class HoldCancelTerminalFilter {
 public:
  struct State {
    struct RawPointerChannelArgTag {};
    static absl::string_view ChannelArgName() {
      return "grpc.test.hold_cancel_terminal";
    }
    grpc_core::CallCombiner* call_combiner = nullptr;
    grpc_metadata_batch* recv_initial_metadata = nullptr;
    grpc_closure* recv_initial_metadata_ready = nullptr;
    grpc_metadata_batch* recv_trailing_metadata = nullptr;
    grpc_closure* recv_trailing_metadata_ready = nullptr;
    grpc_closure* pending_cancel_on_complete = nullptr;
    absl::Status cancel_error;
  };

  static const grpc_channel_filter kFilter;

 private:
  static void StartBatch(grpc_call_element* elem,
                         grpc_transport_stream_op_batch* op) {
    auto* state = *static_cast<State**>(elem->channel_data);
    if (op->recv_initial_metadata) {
      state->recv_initial_metadata =
          op->payload->recv_initial_metadata.recv_initial_metadata;
      state->recv_initial_metadata_ready =
          op->payload->recv_initial_metadata.recv_initial_metadata_ready;
    }
    if (op->recv_trailing_metadata) {
      state->recv_trailing_metadata =
          op->payload->recv_trailing_metadata.recv_trailing_metadata;
      state->recv_trailing_metadata_ready =
          op->payload->recv_trailing_metadata.recv_trailing_metadata_ready;
    }
    if (op->cancel_stream) {
      state->cancel_error = op->payload->cancel_stream.cancel_error;
      state->pending_cancel_on_complete = op->on_complete;
    } else if (op->on_complete != nullptr) {
      GRPC_CALL_COMBINER_START(state->call_combiner, op->on_complete,
                               absl::OkStatus(), "mock_on_complete");
    }
    GRPC_CALL_COMBINER_STOP(state->call_combiner, "hold_cancel_terminal");
  }

  static void StartTransportOp(grpc_channel_element*, grpc_transport_op* op) {
    if (op->on_consumed != nullptr) {
      grpc_core::ExecCtx::Run(DEBUG_LOCATION, op->on_consumed,
                              absl::OkStatus());
    }
  }

  static grpc_error_handle InitCallElem(grpc_call_element*,
                                        const grpc_call_element_args*) {
    return absl::OkStatus();
  }

  static void DestroyCallElem(grpc_call_element*, const grpc_call_final_info*,
                              grpc_closure*) {}

  static grpc_error_handle InitChannelElem(grpc_channel_element* elem,
                                           grpc_channel_element_args* args) {
    *static_cast<State**>(elem->channel_data) =
        args->channel_args.GetObject<State>();
    return absl::OkStatus();
  }

  static void DestroyChannelElem(grpc_channel_element*) {}
};

const grpc_channel_filter HoldCancelTerminalFilter::kFilter = {
    HoldCancelTerminalFilter::StartBatch,
    HoldCancelTerminalFilter::StartTransportOp,
    0,
    HoldCancelTerminalFilter::InitCallElem,
    grpc_call_stack_ignore_set_pollset_or_pollset_set,
    HoldCancelTerminalFilter::DestroyCallElem,
    sizeof(HoldCancelTerminalFilter::State*),
    HoldCancelTerminalFilter::InitChannelElem,
    grpc_channel_stack_no_post_init,
    HoldCancelTerminalFilter::DestroyChannelElem,
    grpc_channel_next_get_info,
    GRPC_UNIQUE_TYPE_NAME_HERE("hold_cancel_terminal"),
};

struct CallDestroyTracker {
  grpc_call_stack* call_stack = nullptr;
  bool destroyed = false;
};

void FreeTrackedCall(void* arg, grpc_error_handle /*error*/) {
  auto* tracker = static_cast<CallDestroyTracker*>(arg);
  grpc_call_stack_destroy(tracker->call_stack, nullptr, nullptr);
  gpr_free(tracker->call_stack);
  tracker->destroyed = true;
}

TEST(ChannelStackTest, ClientFilterCancelBatchHoldsCallStackRef) {
  grpc_core::ExecCtx exec_ctx;
  grpc_core::CallCombiner call_combiner;
  HoldCancelTerminalFilter::State state;
  state.call_combiner = &call_combiner;

  std::vector<grpc_core::FilterAndConfig> filters = {
      {&FailOnServerInitialMetadataFilter::kFilter, nullptr},
      {&HoldCancelTerminalFilter::kFilter, nullptr},
  };
  auto channel_args = grpc_core::CoreConfiguration::Get()
                          .channel_args_preconditioning()
                          .PreconditionChannelArgs(nullptr)
                          .SetObject(&state);
  grpc_channel_stack* channel_stack = static_cast<grpc_channel_stack*>(
      gpr_malloc(grpc_channel_stack_size(filters)));
  ASSERT_TRUE(GRPC_LOG_IF_ERROR(
      "grpc_channel_stack_init",
      grpc_channel_stack_init(1, free_channel, channel_stack, filters,
                              channel_args, "test", channel_stack)));

  auto arena = grpc_core::SimpleArenaAllocator()->MakeArena();
  grpc_call_stack* call_stack =
      static_cast<grpc_call_stack*>(gpr_malloc(channel_stack->call_stack_size));
  CallDestroyTracker tracker{call_stack, false};
  const grpc_call_element_args call_args = {
      call_stack,
      nullptr,
      gpr_get_cycle_counter(),
      grpc_core::Timestamp::InfFuture(),
      arena.get(),
      &call_combiner,
  };
  grpc_error_handle error = grpc_call_stack_init(
      channel_stack, 1, FreeTrackedCall, &tracker, &call_args);
  ASSERT_TRUE(error.ok()) << grpc_core::StatusToString(error);

  struct CallbackState {
    grpc_core::CallCombiner* call_combiner;
    bool done = false;
    absl::Status status;
  };
  CallbackState send_state{&call_combiner};
  CallbackState initial_state{&call_combiner};
  CallbackState trailing_state{&call_combiner};
  auto stop_and_record = [](void* arg, grpc_error_handle err) {
    auto* cb = static_cast<CallbackState*>(arg);
    cb->status = err;
    cb->done = true;
    GRPC_CALL_COMBINER_STOP(cb->call_combiner, "test_callback");
  };

  grpc_closure on_complete;
  grpc_closure recv_initial_ready;
  grpc_closure recv_trailing_ready;
  GRPC_CLOSURE_INIT(&on_complete, stop_and_record, &send_state, nullptr);
  GRPC_CLOSURE_INIT(&recv_initial_ready, stop_and_record, &initial_state,
                    nullptr);
  GRPC_CLOSURE_INIT(&recv_trailing_ready, stop_and_record, &trailing_state,
                    nullptr);

  grpc_metadata_batch client_initial_metadata;
  grpc_metadata_batch server_initial_metadata;
  grpc_metadata_batch server_trailing_metadata;
  grpc_transport_stream_op_batch_payload payload{};
  payload.send_initial_metadata.send_initial_metadata =
      &client_initial_metadata;
  payload.recv_initial_metadata.recv_initial_metadata =
      &server_initial_metadata;
  payload.recv_initial_metadata.recv_initial_metadata_ready =
      &recv_initial_ready;
  payload.recv_trailing_metadata.recv_trailing_metadata =
      &server_trailing_metadata;
  payload.recv_trailing_metadata.recv_trailing_metadata_ready =
      &recv_trailing_ready;

  grpc_transport_stream_op_batch op{};
  op.payload = &payload;
  op.on_complete = &on_complete;
  op.send_initial_metadata = true;
  op.recv_initial_metadata = true;
  op.recv_trailing_metadata = true;

  struct StartBatchArgs {
    grpc_call_element* elem;
    grpc_transport_stream_op_batch* op;
  };
  StartBatchArgs start_args{grpc_call_stack_element(call_stack, 0), &op};
  grpc_closure start_batch;
  GRPC_CLOSURE_INIT(
      &start_batch,
      [](void* arg, grpc_error_handle) {
        auto* s = static_cast<StartBatchArgs*>(arg);
        s->elem->filter->start_transport_stream_op_batch(s->elem, s->op);
      },
      &start_args, nullptr);

  GRPC_CALL_COMBINER_START(&call_combiner, &start_batch, absl::OkStatus(),
                           "start_batch");
  grpc_core::ExecCtx::Get()->Flush();
  EXPECT_TRUE(send_state.done);
  ASSERT_NE(state.recv_initial_metadata_ready, nullptr);
  ASSERT_NE(state.recv_trailing_metadata_ready, nullptr);

  GRPC_CALL_COMBINER_START(&call_combiner, state.recv_initial_metadata_ready,
                           absl::OkStatus(), "server_initial_metadata");
  grpc_core::ExecCtx::Get()->Flush();
  ASSERT_NE(state.pending_cancel_on_complete, nullptr);
  EXPECT_EQ(state.cancel_error.code(), absl::StatusCode::kPermissionDenied);
  EXPECT_TRUE(initial_state.done);
  EXPECT_FALSE(trailing_state.done);

  state.recv_trailing_metadata->Set(grpc_core::GrpcStatusMetadata(),
                                    GRPC_STATUS_CANCELLED);
  GRPC_CALL_COMBINER_START(&call_combiner, state.recv_trailing_metadata_ready,
                           absl::OkStatus(), "server_trailing_metadata");
  grpc_core::ExecCtx::Get()->Flush();
  EXPECT_TRUE(trailing_state.done);
  EXPECT_EQ(server_trailing_metadata.get(grpc_core::GrpcStatusMetadata()),
            GRPC_STATUS_PERMISSION_DENIED);

  GRPC_CALL_STACK_UNREF(call_stack, "done");
  grpc_core::ExecCtx::Get()->Flush();
  EXPECT_FALSE(tracker.destroyed);
  if (!tracker.destroyed) {
    grpc_closure* cancel_on_complete =
        std::exchange(state.pending_cancel_on_complete, nullptr);
    GRPC_CALL_COMBINER_START(&call_combiner, cancel_on_complete,
                             absl::OkStatus(), "complete_cancel");
    grpc_core::ExecCtx::Get()->Flush();
    EXPECT_TRUE(tracker.destroyed);
  }

  GRPC_CHANNEL_STACK_UNREF(channel_stack, "done");
  grpc_core::ExecCtx::Get()->Flush();
}

}  // namespace

int main(int argc, char** argv) {
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc::testing::TestGrpcScope grpc_scope;
  return RUN_ALL_TESTS();
}

# Copyright 2016 gRPC authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

load("//bazel:grpc_build_system.bzl", "grpc_cc_test", "grpc_package")
load("//test/core/test_util:grpc_fuzzer.bzl", "grpc_fuzz_test")

grpc_package(
    name = "test/core/channel",
    features = [
        "layering_check",
        "parse_headers",
    ],
)

licenses(["notice"])

grpc_cc_test(
    name = "channel_args_test",
    srcs = ["channel_args_test.cc"],
    external_deps = [
        "absl/log:check",
        "absl/log:log",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:channel_arg_names",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_core_credentials_header",
        "//:ref_counted_ptr",
        "//src/core:channel_args",
        "//src/core:grpc_check",
        "//src/core:notification",
        "//src/core:ref_counted",
        "//src/core:useful",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "channel_stack_test",
    srcs = ["channel_stack_test.cc"],
    external_deps = [
        "absl/status",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:config",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//src/core:channel_args",
        "//src/core:channel_args_preconditioning",
        "//src/core:status_helper",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "channel_stack_builder_test",
    srcs = ["channel_stack_builder_test.cc"],
    external_deps = [
        "absl/status",
        "gtest",
    ],
    deps = [
        "//:channel_stack_builder",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//src/core:closure",
        "//src/core:error",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "minimal_stack_is_minimal_test",
    srcs = ["minimal_stack_is_minimal_test.cc"],
    external_deps = [
        "absl/log:check",
        "absl/memory",
        "absl/strings",
        "gtest",
    ],
    tags = [
        # channel stacks are allowed to be different internally
        "grpc:no-internal-poller",
        "minimal_stack_test",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:channel_arg_names",
        "//:config",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//:iomgr",
        "//src/core:channel_args",
        "//src/core:channel_init",
        "//src/core:channel_stack_type",
        "//src/core:experiments",
        "//src/core:grpc_check",
        "//src/core:iomgr_fwd",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "server_call_tracer_factory_test",
    srcs = ["server_call_tracer_factory_test.cc"],
    external_deps = [
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:call_tracer",
        "//:gpr",
        "//:grpc",
        "//src/core:arena",
        "//src/core:channel_args",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "v3_bridge_test",
    srcs = ["v3_bridge_test.cc"],
    external_deps = [
        "absl/log:check",
        "absl/log:log",
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/synchronization",
        "absl/time",
        "gtest",
    ],
    deps = [
        "//:call_combiner",
        "//:config",
        "//:debug_location",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc_base",
        "//src/core:arena",
        "//src/core:call_spine",
        "//src/core:channel_args",
        "//src/core:channel_args_preconditioning",
        "//src/core:closure",
        "//src/core:experiments",
        "//src/core:for_each",
        "//src/core:grpc_check",
        "//src/core:map",
        "//src/core:memory_quota",
        "//src/core:message",
        "//src/core:metadata",
        "//src/core:metadata_batch",
        "//src/core:pipe",
        "//src/core:poll",
        "//src/core:resource_quota",
        "//src/core:seq",
        "//src/core:slice",
        "//src/core:slice_buffer",
        "//src/core:time",
        "//src/core:time_precise",
        "//src/core:try_seq",
        "//src/core:wait_for_single_owner",
        "//test/core/event_engine/fuzzing_event_engine",
        "//test/core/event_engine/fuzzing_event_engine:fuzzing_event_engine_cc_proto",
        "//test/core/promise:poll_matcher",
        "//test/core/test_util:mock_transport_filter",
    ],
)

grpc_fuzz_test(
    name = "union_with_test",
    srcs = ["union_with_test.cc"],
    external_deps = [
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    deps = ["//src/core:channel_args"],
)

grpc_cc_test(
    name = "client_filter_status_test",
    srcs = ["client_filter_status_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/time",
        "gtest",
    ],
    deps = [
        "//:config",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//src/core:channel_args",
        "//src/core:channel_fwd",
        "//src/core:channel_init",
        "//src/core:channel_stack_type",
        "//src/core:channelz_property_list",
        "//src/core:grpc_transport_inproc",
        "//src/core:metadata_batch",
        "//src/core:notification",
        "//test/core/test_util:grpc_test_util",
    ],
)

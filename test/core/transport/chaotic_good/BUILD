# Copyright 2021 gRPC authors.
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

load("//bazel:grpc_build_system.bzl", "grpc_cc_library", "grpc_cc_proto_library", "grpc_cc_test", "grpc_internal_proto_library", "grpc_package")
load("//test/core/test_util:grpc_fuzzer.bzl", "grpc_fuzz_test")

licenses(["notice"])

grpc_package(
    name = "test/core/transport/chaotic_good",
    features = [
        "layering_check",
        "parse_headers",
    ],
    visibility = "tests",
)

grpc_cc_library(
    name = "transport_test_helper",
    testonly = 1,
    srcs = ["transport_test_helper.cc"],
    hdrs = ["transport_test_helper.h"],
    external_deps = [
        "gtest",
    ],
    deps = [
        "//:iomgr_timer",
        "//src/core:call_arena_allocator",
        "//src/core:call_spine",
        "//src/core:chaotic_good_frame",
        "//src/core:event_engine_context",
        "//src/core:memory_quota",
        "//src/core:resource_quota",
        "//test/core/event_engine/fuzzing_event_engine",
        "//test/core/event_engine/fuzzing_event_engine:fuzzing_event_engine_cc_proto",
        "@com_google_protobuf//:protobuf",
    ],
)

grpc_cc_test(
    name = "tcp_frame_header_test",
    srcs = ["tcp_frame_header_test.cc"],
    external_deps = [
        "absl/status",
        "gtest",
    ],
    deps = ["//src/core:chaotic_good_tcp_frame_transport"],
)

grpc_fuzz_test(
    name = "tcp_frame_header_fuzzer",
    srcs = ["tcp_frame_header_fuzzer.cc"],
    external_deps = [
        "absl/status:statusor",
        "absl/strings",
        "gtest",
        "fuzztest",
        "fuzztest_main",
    ],
    tags = ["no_windows"],
    deps = [
        "//:grpc",
        "//src/core:chaotic_good_tcp_frame_transport",
    ],
)

grpc_fuzz_test(
    name = "serialize_little_endian_test",
    srcs = ["serialize_little_endian_test.cc"],
    external_deps = [
        "gtest",
        "fuzztest",
        "fuzztest_main",
        "absl/status:statusor",
        "absl/strings",
    ],
    tags = ["no_windows"],
    deps = [
        "//:grpc",
        "//src/core:chaotic_good_serialize_little_endian",
    ],
)

grpc_fuzz_test(
    name = "tcp_frame_transport_test",
    srcs = ["tcp_frame_transport_test.cc"],
    external_deps = [
        "absl/functional:any_invocable",
        "absl/status",
        "absl/strings:str_format",
        "gtest",
        "fuzztest",
        "fuzztest_main",
    ],
    tags = ["no_windows"],
    deps = [
        ":test_frame",
        ":test_frame_cc_proto",
        "//:ref_counted_ptr",
        "//src/core:chaotic_good_frame_transport",
        "//src/core:chaotic_good_tcp_frame_transport",
        "//src/core:inter_activity_latch",
        "//src/core:postmortem",
        "//src/core:seq",
        "//test/core/event_engine/fuzzing_event_engine",
        "//test/core/event_engine/fuzzing_event_engine:fuzzing_event_engine_cc_proto",
        "//test/core/test_util:postmortem",
        "//test/core/transport/util:mock_promise_endpoint",
        "@com_google_protobuf//:protobuf",
    ],
)

grpc_fuzz_test(
    name = "frame_test",
    srcs = ["frame_test.cc"],
    external_deps = [
        "absl/log:check",
        "absl/random",
        "absl/status",
        "absl/status:statusor",
        "gtest",
        "fuzztest",
        "fuzztest_main",
    ],
    deps = [
        ":test_frame",
        "//:channel_create",
        "//src/core:chaotic_good_frame",
        "//src/core:grpc_check",
        "//src/core:memory_quota",
        "//src/core:resource_quota",
    ],
)

grpc_cc_library(
    name = "mock_frame_transport",
    testonly = 1,
    srcs = [
        "mock_frame_transport.cc",
    ],
    hdrs = [
        "mock_frame_transport.h",
    ],
    external_deps = [
        "gtest",
        "protobuf_headers",
    ],
    deps = [
        "//src/core:chaotic_good_frame_transport",
        "//src/core:inter_activity_latch",
        "//src/core:loop",
        "//src/core:race",
        "//src/core:try_seq",
        "//test/core/promise:poll_matcher",
    ],
)

grpc_cc_test(
    name = "client_transport_test",
    srcs = ["client_transport_test.cc"],
    external_deps = [
        "absl/functional:any_invocable",
        "absl/status:statusor",
        "absl/strings:str_format",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "mock_frame_transport",
        "transport_test_helper",
        "//:call_tracer",
        "//:config",
        "//:grpc",
        "//:grpc_public_hdrs",
        "//src/core:arena",
        "//src/core:chaotic_good_client_transport",
        "//src/core:chaotic_good_frame",
        "//src/core:chaotic_good_frame_cc_proto",
        "//src/core:if",
        "//src/core:loop",
        "//src/core:metadata_batch",
        "//src/core:seq",
        "//src/core:slice_buffer",
        "//src/core:tcp_tracer",
        "//test/core/transport/util:mock_promise_endpoint",
        "//test/core/transport/util:transport_test",
    ],
)

grpc_cc_test(
    name = "server_transport_test",
    srcs = ["server_transport_test.cc"],
    external_deps = [
        "absl/functional:any_invocable",
        "absl/status",
        "absl/status:statusor",
        "absl/strings:str_format",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "mock_frame_transport",
        "transport_test_helper",
        "//:call_tracer",
        "//:exec_ctx",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_public_hdrs",
        "//:iomgr_timer",
        "//:orphanable",
        "//:ref_counted_ptr",
        "//src/core:arena",
        "//src/core:chaotic_good_frame_cc_proto",
        "//src/core:chaotic_good_server_transport",
        "//src/core:connectivity_state",
        "//src/core:memory_quota",
        "//src/core:metadata_batch",
        "//src/core:resource_quota",
        "//src/core:seq",
        "//src/core:slice",
        "//src/core:slice_buffer",
        "//src/core:tcp_tracer",
        "//test/core/event_engine/fuzzing_event_engine",
        "//test/core/event_engine/fuzzing_event_engine:fuzzing_event_engine_cc_proto",
        "//test/core/transport/util:mock_promise_endpoint",
        "//test/core/transport/util:transport_test",
    ],
)

grpc_cc_test(
    name = "chaotic_good_server_test",
    srcs = ["chaotic_good_server_test.cc"],
    external_deps = [
        "absl/functional:any_invocable",
        "absl/log:check",
        "absl/log:log",
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/time",
        "gtest",
    ],
    tags = [
        "no_windows",
    ],
    uses_event_engine = True,
    uses_polling = False,
    deps = [
        "//:grpc",
        "//:grpc++",
        "//:grpc_public_hdrs",
        "//:grpc_security_base",
        "//:parse_address",
        "//:server",
        "//:uri",
        "//src/core:channel_args",
        "//src/core:chaotic_good",
        "//src/core:chaotic_good_connector",
        "//src/core:chaotic_good_legacy_server",
        "//src/core:chaotic_good_server",
        "//src/core:default_event_engine",
        "//src/core:endpoint_transport",
        "//src/core:event_engine_tcp_socket_utils",
        "//src/core:experiments",
        "//src/core:grpc_check",
        "//src/core:grpc_fake_credentials",
        "//src/core:notification",
        "//src/core:resource_quota",
        "//src/core:time",
        "//test/core/event_engine:delegating_event_engine",
        "//test/core/event_engine:event_engine_test_utils",
        "//test/core/test_util:build",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_fuzz_test(
    name = "control_endpoint_test",
    srcs = ["control_endpoint_test.cc"],
    external_deps = [
        "absl/functional:any_invocable",
        "absl/status",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    tags = [
        "no_windows",
    ],
    deps = [
        "//:grpc_base",
        "//src/core:chaotic_good_control_endpoint",
        "//src/core:chaotic_good_tcp_frame_header",
        "//test/core/call/yodel:yodel_test",
        "//test/core/transport/util:mock_promise_endpoint",
    ],
)

grpc_fuzz_test(
    name = "data_endpoints_test",
    srcs = ["data_endpoints_test.cc"],
    external_deps = [
        "absl/functional:any_invocable",
        "absl/log:check",
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/time",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    tags = [
        "no_windows",
    ],
    deps = [
        "//:channelz",
        "//:grpc_base",
        "//:ref_counted_ptr",
        "//src/core:arena",
        "//src/core:chaotic_good_data_endpoints",
        "//src/core:chaotic_good_frame",
        "//src/core:chaotic_good_frame_transport",
        "//src/core:chaotic_good_pending_connection",
        "//src/core:chaotic_good_send_rate",
        "//src/core:chaotic_good_tcp_frame_header",
        "//src/core:chaotic_good_tcp_ztrace_collector",
        "//src/core:chaotic_good_transport_context",
        "//src/core:map",
        "//src/core:match",
        "//src/core:message",
        "//src/core:mpsc",
        "//src/core:poll",
        "//src/core:race",
        "//src/core:sleep",
        "//src/core:slice",
        "//src/core:slice_buffer",
        "//src/core:sync",
        "//src/core:tcp_tracer",
        "//src/core:time",
        "//test/core/call/yodel:yodel_test",
        "//test/core/transport/util:mock_promise_endpoint",
        "@com_google_protobuf//:protobuf",
    ],
)

grpc_fuzz_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    external_deps = [
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    deps = [
        "//src/core:chaotic_good_config",
        "//src/core:chaotic_good_frame_cc_proto",
        "//src/core:experiments",
    ],
)

grpc_fuzz_test(
    name = "message_chunker_test",
    srcs = ["message_chunker_test.cc"],
    external_deps = [
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    deps = [
        "//src/core:chaotic_good_frame_cc_proto",
        "//src/core:chaotic_good_message_chunker",
        "//src/core:status_flag",
        "//test/core/promise:poll_matcher",
    ],
)

grpc_internal_proto_library(
    name = "test_frame_proto",
    srcs = ["test_frame.proto"],
    deps = [
        "//src/core:chaotic_good_frame_proto",
    ],
)

grpc_cc_proto_library(
    name = "test_frame_cc_proto",
    deps = [
        ":test_frame_proto",
    ],
)

grpc_cc_library(
    name = "test_frame",
    testonly = 1,
    srcs = ["test_frame.cc"],
    hdrs = ["test_frame.h"],
    external_deps = [
        "fuzztest",
    ],
    deps = [
        "test_frame_cc_proto",
        "//src/core:chaotic_good_frame",
    ],
)

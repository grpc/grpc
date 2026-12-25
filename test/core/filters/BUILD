# Copyright 2022 gRPC authors.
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

load("//bazel:grpc_build_system.bzl", "grpc_cc_library", "grpc_cc_test", "grpc_package")
load("//test/core/test_util:grpc_fuzzer.bzl", "grpc_fuzz_test")
load("//test/cpp/microbenchmarks:grpc_benchmark_config.bzl", "HISTORY", "grpc_cc_benchmark")

licenses(["notice"])

grpc_package(
    name = "test/core/filters",
    features = [
        "layering_check",
        "parse_headers",
    ],
)

grpc_cc_library(
    name = "filter_matchers",
    testonly = 1,
    hdrs = ["filter_matchers.h"],
    external_deps = [
        "absl/strings",
        "gtest",
    ],
    visibility = ["//test:__subpackages__"],
    deps = [
        "//src/core:message",
        "//src/core:metadata",
        "//src/core:metadata_batch",
    ],
)

grpc_cc_library(
    name = "ext_proc_test_util",
    testonly = 1,
    hdrs = ["ext_proc_test_util.h"],
    external_deps = [
        "absl/strings",
        "gtest",
    ],
    visibility = ["//test:__subpackages__"],
    deps = [
        "//:grpc_status",
        "//src/proto/grpc/testing:echo_messages_cc_proto",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/ext_proc/v3:pkg_cc_proto",
    ],
)

grpc_cc_library(
    name = "filter_test",
    testonly = 1,
    srcs = ["filter_test.cc"],
    hdrs = ["filter_test.h"],
    external_deps = [
        "absl/functional:any_invocable",
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/strings:str_format",
        "fuzztest",
        "gtest",
    ],
    tags = ["nofixdeps"],  # until event engine tests are under fixbuilddeps
    visibility = ["//test:__subpackages__"],
    deps = [
        ":filter_matchers",
        "//:event_engine_base_hdrs",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_service_config_impl",
        "//:iomgr_timer",
        "//:ref_counted_ptr",
        "//src/core:activity",
        "//src/core:arena",
        "//src/core:arena_promise",
        "//src/core:call_destination",
        "//src/core:call_finalization",
        "//src/core:call_spine",
        "//src/core:channel_args",
        "//src/core:context",
        "//src/core:default_event_engine",
        "//src/core:filter_args",
        "//src/core:grpc_check",
        "//src/core:grpc_service_config",
        "//src/core:interception_chain",
        "//src/core:map",
        "//src/core:memory_quota",
        "//src/core:message",
        "//src/core:metadata",
        "//src/core:metadata_batch",
        "//src/core:pipe",
        "//src/core:poll",
        "//src/core:promise_factory",
        "//src/core:resource_quota",
        "//src/core:seq",
        "//src/core:slice",
        "//src/core:slice_buffer",
        "//src/core:status_flag",
        "//test/core/call/yodel:yodel_test",
        "//test/core/event_engine/fuzzing_event_engine",
        "//test/core/event_engine/fuzzing_event_engine:fuzzing_event_engine_cc_proto",
    ],
)

grpc_cc_library(
    name = "filter_test_v2",
    testonly = 1,
    srcs = ["filter_test_v2.cc"],
    hdrs = ["filter_test_v2.h"],
    external_deps = [
        "absl/functional:function_ref",
        "absl/memory",
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/strings:str_format",
        "gtest",
    ],
    tags = ["nofixdeps"],  # until event engine tests are under fixbuilddeps
    deps = [
        ":filter_matchers",
        "//:event_engine_base_hdrs",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//:iomgr_timer",
        "//:ref_counted_ptr",
        "//src/core:activity",
        "//src/core:arena",
        "//src/core:arena_promise",
        "//src/core:call_finalization",
        "//src/core:channel_args",
        "//src/core:context",
        "//src/core:default_event_engine",
        "//src/core:filter_args",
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
        "//test/core/event_engine/fuzzing_event_engine",
        "//test/core/event_engine/fuzzing_event_engine:fuzzing_event_engine_cc_proto",
    ],
)

grpc_fuzz_test(
    name = "filter_test_test",
    srcs = ["filter_test_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    deps = [
        ":filter_matchers",
        ":filter_test",
        "//:event_engine_base_hdrs",
        "//:gpr",
        "//:grpc_base",
        "//:grpc_unsecure",
        "//:ref_counted_ptr",
        "//src/core:activity",
        "//src/core:arena_promise",
        "//src/core:call_spine",
        "//src/core:channel_args",
        "//src/core:channelz_property_list",
        "//src/core:context",
        "//src/core:filter_args",
        "//src/core:interception_chain",
        "//src/core:map",
        "//src/core:message",
        "//src/core:metadata",
        "//src/core:metadata_batch",
        "//src/core:pipe",
        "//src/core:poll",
        "//src/core:race",
        "//src/core:ref_counted",
        "//src/core:seq",
        "//src/core:slice",
        "//src/core:status_flag",
        "//src/core:try_seq",
        "//src/core:useful",
    ],
)

grpc_fuzz_test(
    name = "finalization_filter_test",
    srcs = ["finalization_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    tags = ["finalization_filter_test"],
    deps = [
        ":filter_matchers",
        ":filter_test",
        "//:gpr",
        "//:grpc_base",
        "//:grpc_status",
        "//:ref_counted_ptr",
        "//src/core:arena",
        "//src/core:call_filters",
        "//src/core:call_final_info",
        "//src/core:call_spine",
        "//src/core:channel_args",
        "//src/core:channelz_property_list",
        "//src/core:context",
        "//src/core:experiments",
        "//src/core:filter_args",
        "//src/core:metadata",
        "//src/core:status_flag",
        "//test/core/call/yodel:yodel_test",
    ],
)

grpc_cc_test(
    name = "filter_test_v2_test",
    srcs = ["filter_test_v2_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "gtest",
        "gtest_main",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        ":filter_matchers",
        ":filter_test_v2",
        "//:event_engine_base_hdrs",
        "//:gpr",
        "//:grpc_base",
        "//:grpc_unsecure",
        "//:ref_counted_ptr",
        "//src/core:activity",
        "//src/core:arena_promise",
        "//src/core:channel_args",
        "//src/core:context",
        "//src/core:filter_args",
        "//src/core:map",
        "//src/core:message",
        "//src/core:metadata",
        "//src/core:metadata_batch",
        "//src/core:pipe",
        "//src/core:poll",
        "//src/core:seq",
        "//src/core:slice",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "client_auth_filter_test",
    srcs = ["client_auth_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        ":filter_matchers",
        ":filter_test_v2",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_core_credentials_header",
        "//:grpc_security_base",
        "//:promise",
        "//:ref_counted_ptr",
        "//:transport_auth_context",
        "//src/core:arena_promise",
        "//src/core:channel_args",
        "//src/core:grpc_fake_credentials",
        "//src/core:metadata_batch",
        "//src/core:unique_type_name",
        "//src/core:useful",
    ],
)

grpc_fuzz_test(
    name = "server_call_hook_filter_test",
    srcs = ["server_call_hook_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/strings",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    deps = [
        ":filter_matchers",
        ":filter_test",
        "//:grpc_public_hdrs",
        "//src/core:channel_args",
        "//src/core:server_call_tracer_filter",
    ],
)

grpc_fuzz_test(
    name = "client_authority_filter_test",
    srcs = ["client_authority_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/strings",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    deps = [
        ":filter_matchers",
        ":filter_test",
        "//:channel_arg_names",
        "//:grpc_status",
        "//src/core:channel_args",
        "//src/core:grpc_client_authority_filter",
        "//src/core:metadata",
    ],
)

grpc_fuzz_test(
    name = "message_size_filter_test",
    srcs = ["message_size_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/strings",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    deps = [
        ":filter_matchers",
        ":filter_test",
        "//:channel_arg_names",
        "//:gpr",
        "//:grpc_status",
        "//src/core:channel_args",
        "//src/core:grpc_message_size_filter",
    ],
)

grpc_fuzz_test(
    name = "compression_filter_test",
    srcs = ["compression_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/strings",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    deps = [
        ":filter_matchers",
        ":filter_test",
        "//:channel_arg_names",
        "//:gpr",
        "//:grpc_base",
        "//:grpc_http_filters",
        "//src/core:arena",
        "//src/core:channel_args",
        "//src/core:grpc_check",
        "//src/core:resource_quota",
        "//src/core:slice",
        "//src/core:slice_buffer",
    ],
)

grpc_cc_test(
    name = "gcp_authentication_filter_test",
    srcs = ["gcp_authentication_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "gtest",
    ],
    tags = ["xds_test"],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        ":filter_matchers",
        ":filter_test_v2",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_security_base",
        "//:grpc_service_config_impl",
        "//:ref_counted_ptr",
        "//src/core:channel_args",
        "//src/core:gcp_authentication_filter",
        "//src/core:gcp_service_account_identity_credentials",
        "//src/core:grpc_resolver_xds_attributes",
        "//src/core:grpc_service_config",
        "//src/core:unique_type_name",
        "//src/core:xds_config",
    ],
)

grpc_cc_test(
    name = "recv_message_filter_bypass_test",
    srcs = ["recv_message_filter_bypass_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "gtest",
    ],
    deps = [
        "//:call_combiner",
        "//:config",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_unsecure",
        "//:ref_counted_ptr",
        "//src/core:activity",
        "//src/core:arena",
        "//src/core:arena_promise",
        "//src/core:channel_args",
        "//src/core:channel_args_preconditioning",
        "//src/core:closure",
        "//src/core:context",
        "//src/core:experiments",
        "//src/core:message",
        "//src/core:metadata_batch",
        "//src/core:poll",
        "//src/core:slice",
        "//src/core:slice_buffer",
        "//src/core:status_helper",
        "//test/core/test_util:grpc_test_util",
        "//test/core/test_util:mock_transport_filter",
    ],
)

grpc_cc_benchmark(
    name = "bm_http_client_filter",
    srcs = ["bm_http_client_filter.cc"],
    external_deps = [
        "absl/strings",
    ],
    monitoring = HISTORY,
    deps = [
        "//:grpc",
        "//:grpc_base",
        "//:grpc_http_filters",
        "//src/core:connectivity_state",
        "//src/core:default_event_engine",
        "//src/core:metadata",
        "//test/core/call:call_spine_benchmarks",
    ],
)

grpc_fuzz_test(
    name = "ext_proc_filter_test",
    srcs = ["ext_proc_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/strings",
        "fuzztest",
        "fuzztest_main",
        "gtest",
    ],
    shard_count = 50,
    deps = [
        ":ext_proc_test_util",
        ":filter_matchers",
        ":filter_test",
        "//:gpr",
        "//:grpc",
        "//:ref_counted_ptr",
        "//:xds_client",
        "//src/core:call_spine",
        "//src/core:channel_args",
        "//src/core:channel_args_endpoint_config",
        "//src/core:client_channel_args",
        "//src/core:endpoint_info_handshaker",
        "//src/core:ext_proc_messages",
        "//src/core:filter_args",
        "//src/core:grpc_ext_proc_filter",
        "//src/core:message",
        "//src/core:metadata",
        "//src/core:metrics",
        "//src/core:time",
        "//src/core:xds_server_grpc",
        "//src/core:xds_side_channel",
        "//test/core/test_util:fake_stats_plugin",
        "//test/core/xds:xds_transport_fake",
        "@com_google_protobuf//:struct_cc_proto",
        "@envoy_api//envoy/service/ext_proc/v3:pkg_cc_proto",
    ],
)

grpc_cc_test(
    name = "ext_proc_message_test",
    srcs = ["ext_proc_message_test.cc"],
    data = [
        "//src/core/tsi/test_creds:multi-domain.pem",
    ],
    external_deps = [
        "@com_google_protobuf//upb/mem",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:envoy_config_core_upb",
        "//:envoy_service_ext_proc_upb",
        "//:grpc",
        "//:grpc++",
        "//:grpc_credentials_util",
        "//:transport_auth_context",
        "//src/core:channel_args",
        "//src/core:endpoint_info_handshaker",
        "//src/core:evaluate_args",
        "//src/core:ext_proc_messages",
        "//src/core:upb_utils",
        "//test/core/test_util:grpc_test_util",
        "@envoy_api//envoy/config/core/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ext_proc/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/ext_proc/v3:pkg_cc_proto",
    ],
)

grpc_cc_test(
    name = "rbac_filter_test",
    srcs = ["rbac_filter_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        ":filter_matchers",
        ":filter_test_v2",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_security_base",
        "//:ref_counted_ptr",
        "//:transport_auth_context",
        "//src/core:channel_args",
        "//src/core:connection_context",
        "//src/core:grpc_matchers",
        "//src/core:grpc_rbac_engine",
        "//src/core:grpc_rbac_filter",
        "//src/core:unique_type_name",
    ],
)

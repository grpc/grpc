# Copyright 2017 gRPC authors.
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

load("//bazel:grpc_build_system.bzl", "grpc_cc_proto_library", "grpc_cc_test", "grpc_internal_proto_library", "grpc_package")
load("//test/core/test_util:grpc_fuzzer.bzl", "grpc_fuzz_test")

grpc_package(
    name = "test/core/resolver",
    features = [
        "layering_check",
        "parse_headers",
    ],
)

licenses(["notice"])

grpc_cc_test(
    name = "endpoint_addresses_test",
    srcs = ["endpoint_addresses_test.cc"],
    external_deps = [
        "absl/log:check",
        "gtest",
        "absl/status:statusor",
        "absl/strings:string_view",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:endpoint_addresses",
        "//:gpr_platform",
        "//:parse_address",
        "//:sockaddr_utils",
        "//:uri",
        "//src/core:grpc_check",
        "//src/core:resolved_address",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "dns_resolver_test",
    srcs = ["dns_resolver_test.cc"],
    external_deps = [
        "absl/log:log",
        "gtest",
    ],
    tags = [
        # authority based dns uri's not supported
        "grpc:fails-internally",
    ],
    deps = [
        "//:gpr",
        "//:grpc",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "sockaddr_resolver_test",
    srcs = ["sockaddr_resolver_test.cc"],
    external_deps = [
        "absl/log:log",
        "gtest",
        "absl/status",
        "absl/status:statusor",
    ],
    deps = [
        "//:config",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_resolver",
        "//:orphanable",
        "//:uri",
        "//:work_serializer",
        "//src/core:default_event_engine",
        "//src/core:iomgr_port",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "fake_resolver_test",
    srcs = ["fake_resolver_test.cc"],
    external_deps = [
        "gtest",
        "absl/container:inlined_vector",
        "absl/status:statusor",
        "absl/strings:str_format",
        "absl/synchronization",
    ],
    deps = [
        "//:config",
        "//:debug_location",
        "//:endpoint_addresses",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_resolver",
        "//:grpc_resolver_fake",
        "//:orphanable",
        "//:parse_address",
        "//:ref_counted_ptr",
        "//:uri",
        "//:work_serializer",
        "//src/core:channel_args",
        "//src/core:default_event_engine",
        "//src/core:resolved_address",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "google_c2p_resolver_test",
    srcs = ["google_c2p_resolver_test.cc"],
    external_deps = [
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/strings:str_format",
        "gtest",
    ],
    deps = [
        "//:alts_util",
        "//:config",
        "//:debug_location",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc++",
        "//:grpc_resolver",
        "//:httpcli",
        "//:orphanable",
        "//:ref_counted_ptr",
        "//:uri",
        "//:work_serializer",
        "//:xds_client",
        "//src/core:channel_args",
        "//src/core:default_event_engine",
        "//src/core:env",
        "//src/core:grpc_xds_client",
        "//src/core:json",
        "//src/core:notification",
        "//src/core:resource_quota",
        "//src/core:xds_bootstrap_grpc",
        "//src/core:xds_server_grpc",
        "//test/core/test_util:fake_udp_and_tcp_server",
        "//test/core/test_util:grpc_test_util",
        "//test/core/test_util:scoped_env_var",
        "//test/cpp/util:test_util",
    ],
)

grpc_internal_proto_library(
    name = "dns_resolver_fuzzer_proto",
    srcs = ["dns_resolver_fuzzer.proto"],
    deps = [
        "//test/core/test_util:fuzz_config_vars_proto",
        "//test/core/test_util:fuzzing_channel_args_proto",
    ],
)

grpc_cc_proto_library(
    name = "dns_resolver_fuzzer_cc_proto",
    deps = ["dns_resolver_fuzzer_proto"],
)

grpc_fuzz_test(
    name = "dns_resolver_fuzzer",
    srcs = ["dns_resolver_fuzzer.cc"],
    external_deps = [
        "absl/base:core_headers",
        "absl/functional:any_invocable",
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/log:check",
        "gtest",
        "fuzztest",
        "fuzztest_main",
    ],
    tags = [
        "no_mac",
        "no_windows",
    ],
    deps = [
        "dns_resolver_fuzzer_cc_proto",
        "//:debug_location",
        "//:event_engine_base_hdrs",
        "//:gpr",
        "//:grpc",
        "//:grpc_resolver",
        "//:orphanable",
        "//:uri",
        "//:work_serializer",
        "//src/core:channel_args",
        "//src/core:default_event_engine",
        "//src/core:event_engine_tcp_socket_utils",
        "//src/core:experiments",
        "//src/core:grpc_check",
        "//src/core:grpc_resolver_dns",
        "//test/core/event_engine:aborting_event_engine",
        "//test/core/event_engine/fuzzing_event_engine",
        "//test/core/event_engine/fuzzing_event_engine:fuzzing_event_engine_cc_proto",
        "//test/core/test_util:fuzz_config_vars",
        "//test/core/test_util:fuzz_config_vars_helpers",
        "//test/core/test_util:fuzzing_channel_args",
        "//test/core/test_util:grpc_test_util",
        "//test/core/test_util:grpc_test_util_base",
    ],
)

grpc_cc_test(
    name = "xds_dependency_manager_test",
    srcs = ["xds_dependency_manager_test.cc"],
    external_deps = [
        "absl/functional:any_invocable",
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/time",
        "absl/types:span",
        "gtest",
    ],
    tags = ["xds_test"],
    uses_event_engine = True,
    uses_polling = False,
    deps = [
        "//:config",
        "//:debug_location",
        "//:endpoint_addresses",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_resolver",
        "//:grpc_resolver_fake",
        "//:iomgr_timer",
        "//:orphanable",
        "//:parse_address",
        "//:ref_counted_ptr",
        "//:sockaddr_utils",
        "//:uri",
        "//:work_serializer",
        "//:xds_client",
        "//src/core:channel_args",
        "//src/core:grpc_check",
        "//src/core:grpc_lb_xds_channel_args",
        "//src/core:resolved_address",
        "//src/core:time",
        "//src/core:wait_for_single_owner",
        "//src/core:xds_cluster",
        "//src/core:xds_cluster_parser",
        "//src/core:xds_config",
        "//src/core:xds_dependency_manager",
        "//src/core:xds_endpoint",
        "//src/core:xds_endpoint_parser",
        "//src/core:xds_listener",
        "//src/core:xds_listener_parser",
        "//src/core:xds_route_config",
        "//src/core:xds_route_config_parser",
        "//test/core/event_engine/fuzzing_event_engine",
        "//test/core/event_engine/fuzzing_event_engine:fuzzing_event_engine_cc_proto",
        "//test/core/test_util:grpc_test_util",
        "//test/core/xds:fake_xds_client",
    ],
)

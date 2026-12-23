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

load("//bazel:grpc_build_system.bzl", "grpc_cc_test", "grpc_package")
load("//test/cpp/microbenchmarks:grpc_benchmark_config.bzl", "HISTORY", "grpc_cc_benchmark")

licenses(["notice"])

grpc_package(
    name = "test/core/transport",
    features = [
        "layering_check",
        "parse_headers",
    ],
)

grpc_cc_test(
    name = "bdp_estimator_test",
    srcs = ["bdp_estimator_test.cc"],
    external_deps = [
        "gtest",
    ],
    tags = [
        # Since BdpEstimator is a core utility that has absolutely nothing to do with EventEngine or
        # Poller, we don't need to run it in the event manager suite.
        "grpc:no-internal-poller",
        "no_windows",  # TODO(jtattermusch): investigate the timeout on windows
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:iomgr_timer",
        "//src/core:bdp_estimator",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "connectivity_state_test",
    srcs = ["connectivity_state_test.cc"],
    external_deps = [
        "gtest",
    ],
    deps = [
        "//:gpr",
        "//:grpc",
        "//src/core:connectivity_state",
        "//test/core/test_util:grpc_test_util",
        "//test/core/test_util:grpc_test_util_base",
    ],
)

grpc_cc_test(
    name = "error_utils_test",
    srcs = ["error_utils_test.cc"],
    external_deps = [
        "gtest",
        "absl/status",
    ],
    tags = ["error_tests"],
    deps = [
        "//:gpr",
        "//:grpc",
        "//src/core:error",
        "//src/core:error_utils",
        "//src/core:experiments",
        "//src/core:status_helper",
        "//test/core/test_util:grpc_test_util",
        "//test/core/test_util:grpc_test_util_base",
    ],
)

grpc_cc_test(
    name = "promise_endpoint_test",
    srcs = ["promise_endpoint_test.cc"],
    external_deps = [
        "gtest",
        "absl/functional:any_invocable",
    ],
    deps = [
        "//:event_engine_base_hdrs",
        "//:grpc",
        "//src/core:activity",
        "//src/core:grpc_promise_endpoint",
        "//src/core:join",
        "//src/core:seq",
        "//src/core:slice",
        "//src/core:slice_buffer",
        "//test/core/promise:test_wakeup_schedulers",
    ],
)

grpc_cc_test(
    name = "status_conversion_test",
    srcs = ["status_conversion_test.cc"],
    external_deps = ["gtest"],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//src/core:status_conversion",
        "//test/core/test_util:grpc_test_util",
        "//test/core/test_util:grpc_test_util_base",
    ],
)

grpc_cc_test(
    name = "timeout_encoding_test",
    srcs = ["timeout_encoding_test.cc"],
    external_deps = [
        "gtest",
        "absl/strings:str_format",
        "absl/strings:string_view",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:gpr",
        "//:grpc",
        "//src/core:time",
        "//src/core:timeout_encoding",
        "//src/core:useful",
        "//test/core/test_util:grpc_test_util",
        "//test/core/test_util:grpc_test_util_base",
    ],
)

grpc_cc_benchmark(
    name = "bm_metadata",
    srcs = ["bm_metadata.cc"],
    monitoring = HISTORY,
    deps = [
        "//:grpc",
        "//src/core:default_event_engine",
        "//src/core:metadata",
        "//test/core/call:call_spine_benchmarks",
    ],
)

grpc_cc_test(
    name = "auth_context_test",
    srcs = ["auth_context_test.cc"],
    external_deps = [
        "absl/log:log",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:config",
        "//:gpr",
        "//:grpc",
        "//:ref_counted_ptr",
        "//:transport_auth_context",
        "//test/core/test_util:grpc_test_util",
        "//test/core/test_util:grpc_test_util_base",
    ],
)

grpc_cc_test(
    name = "client_initial_metadata_outstanding_token_test",
    srcs = ["client_initial_metadata_outstanding_token_test.cc"],
    external_deps = [
        "gtest",
        "absl/status",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//src/core:activity",
        "//src/core:arena",
        "//src/core:experiments",
        "//src/core:join",
        "//src/core:resource_quota",
        "//src/core:seq",
        "//test/core/promise:test_wakeup_schedulers",
    ],
)

grpc_cc_test(
    name = "inproc_transport_test",
    srcs = ["inproc_transport_test.cc"],
    external_deps = [
        "absl/status",
        "absl/synchronization",
        "absl/time",
        "gtest",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:channel",
        "//:config",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_public_hdrs",
        "//:iomgr",
        "//:orphanable",
        "//:ref_counted_ptr",
        "//:server",
        "//src/core:arena",
        "//src/core:call_destination",
        "//src/core:call_spine",
        "//src/core:channel_args",
        "//src/core:channel_stack_type",
        "//src/core:closure",
        "//src/core:connectivity_state",
        "//src/core:error",
        "//src/core:experiments",
        "//src/core:grpc_check",
        "//src/core:grpc_transport_inproc",
        "//src/core:metadata_batch",
    ],
)

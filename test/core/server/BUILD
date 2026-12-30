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

load("//bazel:grpc_build_system.bzl", "grpc_cc_test", "grpc_package")

licenses(["notice"])

grpc_package(
    name = "test/core/server",
    features = [
        "layering_check",
        "parse_headers",
    ],
)

grpc_cc_test(
    name = "server_config_selector_test",
    srcs = ["server_config_selector_test.cc"],
    external_deps = [
        "gtest",
        "absl/status",
    ],
    uses_event_engine = False,
    uses_polling = False,
    deps = [
        "//:gpr",
        "//:grpc",
        "//src/core:channel_args",
        "//src/core:grpc_server_config_selector",
        "//test/core/test_util:grpc_test_util",
    ],
)

grpc_cc_test(
    name = "server_connection_management_test",
    srcs = ["server_connection_management_test.cc"],
    external_deps = [
        "absl/base:core_headers",
        "absl/container:flat_hash_set",
        "absl/functional:any_invocable",
        "absl/status",
        "absl/status:statusor",
        "absl/strings",
        "absl/time",
        "gtest",
    ],
    deps = [
        "//:channelz",
        "//:config",
        "//:connection_hdrs",
        "//:debug_location",
        "//:event_engine_base_hdrs",
        "//:exec_ctx",
        "//:gpr",
        "//:grpc",
        "//:grpc_base",
        "//:grpc_public_hdrs",
        "//:grpc_security_base",
        "//:iomgr",
        "//:orphanable",
        "//:ref_counted_ptr",
        "//:server",
        "//src/core:arena",
        "//src/core:call_connection_context",
        "//src/core:call_destination",
        "//src/core:call_spine",
        "//src/core:channel_args",
        "//src/core:closure",
        "//src/core:connection_quota",
        "//src/core:connectivity_state",
        "//src/core:endpoint_info_handshaker",
        "//src/core:error",
        "//src/core:experiments",
        "//src/core:grpc_server_config_selector",
        "//src/core:http2_status",
        "//src/core:json",
        "//src/core:metadata",
        "//src/core:poll",
        "//src/core:resolved_address",
        "//src/core:status_helper",
        "//src/core:sync",
        "//src/core:time",
        "//test/core/event_engine:mock_event_engine",
        "//test/core/test_util:grpc_test_util",
    ],
)

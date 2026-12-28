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
"""Tests of channel arguments on client/server side."""

from concurrent import futures
import logging
import unittest

import grpc


class TestPointerWrapper:
    def __int__(self):
        return 123456


TEST_CHANNEL_ARGS = (
    ("arg1", b"bytes_val"),
    ("arg2", "str_val"),
    ("arg3", 1),
    (b"arg4", "str_val"),
    ("arg6", TestPointerWrapper()),
)

INVALID_TEST_CHANNEL_ARGS = [
    {"foo": "bar"},
    (("key",),),
    "str",
]


class ChannelArgsTest(unittest.TestCase):
    def test_client(self):
        grpc.insecure_channel("localhost:8080", options=TEST_CHANNEL_ARGS)

    def test_server(self):
        grpc.server(
            futures.ThreadPoolExecutor(max_workers=1), options=TEST_CHANNEL_ARGS
        )

    def test_invalid_client_args(self):
        for invalid_arg in INVALID_TEST_CHANNEL_ARGS:
            self.assertRaises(
                ValueError,
                grpc.insecure_channel,
                "localhost:8080",
                options=invalid_arg,
            )

    def test_stats_plugins_pointer_rejected(self):
        # A raw __int__ value for grpc.experimental.stats_plugins used to
        # be taken as a C pointer and dereferenced by core, crashing the
        # process (SIGSEGV) at channel creation.
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[("grpc.experimental.stats_plugins", TestPointerWrapper())],
            )

    def test_stats_plugins_pointer_rejected_server(self):
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("grpc.experimental.stats_plugins", TestPointerWrapper())],
            )

    def test_socket_mutator_pointer_rejected(self):
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[("grpc.socket_mutator", TestPointerWrapper())],
            )

    def test_server_call_tracer_factory_pointer_rejected_server(self):
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[
                    (
                        "grpc.experimental.server_call_tracer_factory",
                        TestPointerWrapper(),
                    )
                ],
            )

    def test_mitigation_engine_provider_pointer_rejected(self):
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    ("grpc.mitigation_engine_provider", TestPointerWrapper())
                ],
            )

    def test_authorization_policy_provider_pointer_rejected_server(self):
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[
                    (
                        "grpc.authorization_policy_provider",
                        TestPointerWrapper(),
                    )
                ],
            )

    def test_external_fd_handler_pointer_rejected_server(self):
        # Server options [('external:l715x', <__int__ value>)] plus
        # add_insecure_port('external:l715x') used to crash the server
        # (SIGSEGV, write through the hostile pointer at
        # chttp2_server.cc:551). The guard rejects the option at server
        # creation, before add_insecure_port runs.
        with self.assertRaises(TypeError):
            server = grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("external:l715x", TestPointerWrapper())],
            )
            server.add_insecure_port("external:l715x")

    def test_xds_client_channel_args_pointer_rejected(self):
        # The guard fires at channel creation, so no bootstrap config is
        # needed for the rejection (the crash itself happened at xDS
        # call time, with a bootstrap).
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    ("grpc.xds_client_channel_args", TestPointerWrapper())
                ],
            )

    def test_ssl_session_cache_pointer_rejected(self):
        with self.assertRaises(TypeError):
            grpc.secure_channel(
                "localhost:8080",
                grpc.ssl_channel_credentials(),
                options=[("grpc.ssl_session_cache", TestPointerWrapper())],
            )

    def test_ssl_session_cache_lru_accepted(self):
        # Positive control: a genuine SSLSessionCache must still construct
        # a secure channel (its pointer is real, created by
        # ssl_session_cache_lru).
        from grpc.experimental.session_cache import ssl_session_cache_lru

        grpc.secure_channel(
            "localhost:8080",
            grpc.ssl_channel_credentials(),
            options=[("grpc.ssl_session_cache", ssl_session_cache_lru(10))],
        )

    def test_fake_resolver_response_generator_pointer_rejected(self):
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    (
                        "grpc.fake_resolver.response_generator",
                        TestPointerWrapper(),
                    )
                ],
            )

    def test_resource_quota_pointer_rejected(self):
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[("grpc.resource_quota", TestPointerWrapper())],
            )

    def test_resource_quota_pointer_rejected_server(self):
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("grpc.resource_quota", TestPointerWrapper())],
            )

    def test_grpclb_channel_args_pointer_rejected(self):
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    (
                        "grpc.experimental.grpclb_channel_args",
                        TestPointerWrapper(),
                    )
                ],
            )

    def test_child_channel_args_pointer_rejected(self):
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[("grpc.child_channel.args", TestPointerWrapper())],
            )


if __name__ == "__main__":
    logging.basicConfig()
    unittest.main(verbosity=2)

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

    def test_nul_suffixed_channel_arg_keys_rejected(self):
        # A NUL byte in a channel-arg key is truncated by core
        # (ChannelArgs::FromC -> absl::string_view(const char*)), so a
        # NUL-suffixed key used to miss the exact-match guards in
        # #44115/#44110 while core read it as the real key and
        # dereferenced the hostile __int__ value (SIGSEGV). Every
        # NUL-containing key is now rejected at channel creation,
        # whichever key it truncates to.
        nul_keys = (
            b"grpc.experimental.stats_plugins\x00junk",
            b"grpc.socket_mutator\x00junk",
            b"grpc.resource_quota\x00junk",
            b"grpc.experimental.event_engine\x00junk",
            b"grpc.experimental.grpclb_channel_args\x00junk",
            # Extension forms (L800/L805/L812/L828/L839): same bypass,
            # more keys and the server path.
            b"grpc.xds_client_channel_args\x00junk",
            b"grpc.fake_resolver.response_generator\x00junk",
            b"grpc.experimental.server_call_tracer_factory\x00junk",
            b"grpc.ssl_session_cache\x00junk",
            b"grpc.xds_resource_name_generator\x00junk",
            b"grpc.event_engine_use_memory_allocator_factory\x00junk",
            b"grpc.server_config_fetcher\x00junk",
        )
        for nul_key in nul_keys:
            with self.assertRaises(TypeError):
                grpc.insecure_channel(
                    "localhost:8080",
                    options=[(nul_key, TestPointerWrapper())],
                )

    def test_nul_suffixed_str_channel_arg_key_rejected(self):
        # The str-key form is encoded to bytes with the NUL preserved,
        # so it must be rejected the same way.
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    (
                        "grpc.experimental.stats_plugins\x00junk",
                        TestPointerWrapper(),
                    )
                ],
            )

    def test_nul_suffixed_unguarded_key_rejected(self):
        # The rejection is key-independent: even a NUL-suffixed key
        # for an unguarded key must raise TypeError (a mid-NUL key
        # truncating to an unknown key used to pass through silently).
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[(b"grpc.server\x00_config_fetcher", TestPointerWrapper())],
            )


if __name__ == "__main__":
    logging.basicConfig()
    unittest.main(verbosity=2)

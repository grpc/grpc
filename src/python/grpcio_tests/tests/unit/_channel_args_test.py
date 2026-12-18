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

    def test_xds_resource_name_generator_pointer_rejected_server(self):
        # A hostile __int__ value for grpc.xds_resource_name_generator
        # used to crash the server process with SIGSEGV at
        # grpc.server(xds=True) creation (XdsResourceNameGenerator::Ref()
        # in grpc_server_config_fetcher_xds_create). The guard rejects
        # the option at server creation, before any xDS traffic. The
        # bootstrap option mirrors the crash trigger (A13): without it
        # the fetcher is never created.
        bootstrap = (
            '{"xds_servers":[{"server_uri":"127.0.0.1:15999",'
            '"channel_creds":[{"type":"insecure"}]}],'
            '"node":{"id":"l777","cluster":"l777"}}'
        )
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[
                    (
                        "grpc.TEST_ONLY_DO_NOT_USE_IN_PROD.xds_bootstrap_config",
                        bootstrap,
                    ),
                    ("grpc.xds_resource_name_generator", TestPointerWrapper()),
                ],
                xds=True,
            )


if __name__ == "__main__":
    logging.basicConfig()
    unittest.main(verbosity=2)

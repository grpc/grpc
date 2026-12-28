# Copyright 2019 The gRPC Authors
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
"""Test of RPCs made using local credentials."""

from concurrent.futures import ThreadPoolExecutor
import os
import tempfile
import unittest

import grpc

from tests.unit import test_common

_SERVICE_NAME = "test"
_METHOD = "method"
_METHOD_HANDLERS = {
    _METHOD: grpc.unary_unary_rpc_method_handler(
        lambda request, unused_context: request,
    )
}

_PLUGIN_METADATA = (
    (b"a", b"1"),
    (b"b", b"2"),
    (b"c", b"3"),
    (b"d", b"4"),
    (b"e", b"5"),
)
_EXPECTED_PLUGIN_METADATA = (
    ("a", "1"),
    ("b", "2"),
    ("c", "3"),
    ("d", "4"),
    ("e", "5"),
)


class _UnderReportedLengthMetadata:
    """Metadata sequence whose len() under-reports what it yields.

    len() claims 1 entry but the iterator yields 5 pairs. Before the
    fix, _store_c_metadata sized its gpr_malloc for 1 entry and wrote
    5, corrupting the heap (malloc(): corrupted top size, SIGABRT).
    """

    def __len__(self):
        return 1

    def __iter__(self):
        return iter(_PLUGIN_METADATA)


class _LyingLengthMetadataPlugin:
    """AuthMetadataPlugin returning a len()/iterator-lying sequence."""

    def __call__(self, context, callback):
        callback(_UnderReportedLengthMetadata(), None)


class LocalCredentialsTest(unittest.TestCase):
    def _create_server(self):
        server = grpc.server(ThreadPoolExecutor())
        server.add_registered_method_handlers(_SERVICE_NAME, _METHOD_HANDLERS)
        return server

    @unittest.skipIf(
        os.name == "nt", "TODO(https://github.com/grpc/grpc/issues/20078)"
    )
    def test_local_tcp(self):
        server_addr = "localhost:{}"
        channel_creds = grpc.local_channel_credentials(
            grpc.LocalConnectionType.LOCAL_TCP
        )
        server_creds = grpc.local_server_credentials(
            grpc.LocalConnectionType.LOCAL_TCP
        )

        server = self._create_server()
        port = server.add_secure_port(server_addr.format(0), server_creds)
        server.start()
        with grpc.secure_channel(
            server_addr.format(port), channel_creds
        ) as channel:
            self.assertEqual(
                b"abc",
                channel.unary_unary(
                    grpc._common.fully_qualified_method(_SERVICE_NAME, _METHOD),
                    _registered_method=True,
                )(b"abc", wait_for_ready=True),
            )
        server.stop(None)

    @unittest.skipIf(
        os.name == "nt", "Unix Domain Socket is not supported on Windows"
    )
    def test_uds(self):
        server_addr = "unix:/tmp/grpc_fullstack_test"
        channel_creds = grpc.local_channel_credentials(
            grpc.LocalConnectionType.UDS
        )
        server_creds = grpc.local_server_credentials(
            grpc.LocalConnectionType.UDS
        )

        server = self._create_server()
        server.add_secure_port(server_addr, server_creds)
        server.start()
        with grpc.secure_channel(server_addr, channel_creds) as channel:
            self.assertEqual(
                b"abc",
                channel.unary_unary(
                    grpc._common.fully_qualified_method(_SERVICE_NAME, _METHOD),
                    _registered_method=True,
                )(b"abc", wait_for_ready=True),
            )
        server.stop(None)

    @unittest.skipIf(
        os.name == "nt", "Unix Domain Socket is not supported on Windows"
    )
    def test_uds_metadata_plugin_length_mismatch(self):
        # Regression test for L947-C6: a metadata plugin returning a
        # sequence whose len() under-reports (1) what its iterator
        # yields (5 pairs) must not abort the process; the call
        # completes and the server receives exactly the 5 pairs.
        recorded_metadata = []

        def _handler(request, context):
            recorded_metadata.append(context.invocation_metadata())
            return request

        server = grpc.server(ThreadPoolExecutor())
        server.add_registered_method_handlers(
            _SERVICE_NAME,
            {
                _METHOD: grpc.unary_unary_rpc_method_handler(_handler),
            },
        )
        channel_creds = grpc.composite_channel_credentials(
            grpc.local_channel_credentials(grpc.LocalConnectionType.UDS),
            grpc.metadata_call_credentials(_LyingLengthMetadataPlugin()),
        )
        server_creds = grpc.local_server_credentials(
            grpc.LocalConnectionType.UDS
        )
        with tempfile.TemporaryDirectory() as tmpdir:
            server_addr = "unix:" + os.path.join(tmpdir, "test.sock")
            server.add_secure_port(server_addr, server_creds)
            server.start()
            with grpc.secure_channel(server_addr, channel_creds) as channel:
                self.assertEqual(
                    b"abc",
                    channel.unary_unary(
                        grpc._common.fully_qualified_method(
                            _SERVICE_NAME, _METHOD
                        ),
                        _registered_method=True,
                    )(b"abc", wait_for_ready=True, timeout=10),
                )
            server.stop(None)
        self.assertEqual(1, len(recorded_metadata))
        self.assertTrue(
            test_common.metadata_transmitted(
                _EXPECTED_PLUGIN_METADATA, recorded_metadata[0]
            )
        )


if __name__ == "__main__":
    unittest.main()

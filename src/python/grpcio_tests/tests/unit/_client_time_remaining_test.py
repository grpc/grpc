# Copyright 2026 gRPC authors.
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
"""Tests client-side grpc.Call.time_remaining() for unary-response RPCs."""

import logging
import unittest

import grpc

from tests.unit import test_common
from tests.unit.framework.common import test_constants

_REQUEST = b"\x00\x00\x00"
_RESPONSE = b"\x00\x00\x00"

_SERVICE_NAME = "test"
_UNARY_UNARY = "UnaryUnary"
_STREAM_UNARY = "StreamUnary"

_TIMEOUT = test_constants.LONG_TIMEOUT


def _handle_unary_unary(request, servicer_context):
    del request, servicer_context
    return _RESPONSE


def _handle_stream_unary(request_iterator, servicer_context):
    del servicer_context
    for _ in request_iterator:
        pass
    return _RESPONSE


_METHOD_HANDLERS = {
    _UNARY_UNARY: grpc.unary_unary_rpc_method_handler(_handle_unary_unary),
    _STREAM_UNARY: grpc.stream_unary_rpc_method_handler(_handle_stream_unary),
}


class _PassThroughInterceptor(
    grpc.UnaryUnaryClientInterceptor, grpc.StreamUnaryClientInterceptor
):
    def intercept_unary_unary(self, continuation, client_call_details, request):
        return continuation(client_call_details, request)

    def intercept_stream_unary(
        self, continuation, client_call_details, request_iterator
    ):
        return continuation(client_call_details, request_iterator)


def _stream_requests():
    return iter([_REQUEST] * test_constants.STREAM_LENGTH)


class ClientTimeRemainingTest(unittest.TestCase):
    def setUp(self):
        self._server = test_common.test_server()
        self._server.add_registered_method_handlers(
            _SERVICE_NAME, _METHOD_HANDLERS
        )
        port = self._server.add_insecure_port("[::]:0")
        self._server.start()
        self._channel = grpc.insecure_channel("localhost:%d" % port)
        self._intercepted_channel = grpc.intercept_channel(
            self._channel, _PassThroughInterceptor()
        )

    def tearDown(self):
        self._channel.close()
        self._server.stop(None)

    def _unary_unary(self, channel):
        return channel.unary_unary(
            grpc._common.fully_qualified_method(_SERVICE_NAME, _UNARY_UNARY),
            _registered_method=True,
        )

    def _stream_unary(self, channel):
        return channel.stream_unary(
            grpc._common.fully_qualified_method(_SERVICE_NAME, _STREAM_UNARY),
            _registered_method=True,
        )

    def _assert_time_remaining_within_timeout(self, call):
        time_remaining = call.time_remaining()
        self.assertIsNotNone(time_remaining)
        self.assertGreater(time_remaining, 0)
        self.assertLessEqual(time_remaining, _TIMEOUT)

    def testUnaryUnaryWithCall(self):
        _, call = self._unary_unary(self._channel).with_call(
            _REQUEST, timeout=_TIMEOUT
        )
        self._assert_time_remaining_within_timeout(call)

    def testUnaryUnaryWithCallWithoutTimeout(self):
        _, call = self._unary_unary(self._channel).with_call(_REQUEST)
        self.assertIsNone(call.time_remaining())

    def testUnaryUnaryFuture(self):
        response_future = self._unary_unary(self._channel).future(
            _REQUEST, timeout=_TIMEOUT
        )
        response_future.result()
        self._assert_time_remaining_within_timeout(response_future)

    def testStreamUnaryWithCall(self):
        _, call = self._stream_unary(self._channel).with_call(
            _stream_requests(), timeout=_TIMEOUT
        )
        self._assert_time_remaining_within_timeout(call)

    def testStreamUnaryFuture(self):
        response_future = self._stream_unary(self._channel).future(
            _stream_requests(), timeout=_TIMEOUT
        )
        response_future.result()
        self._assert_time_remaining_within_timeout(response_future)

    def testInterceptedUnaryUnaryWithCall(self):
        _, call = self._unary_unary(self._intercepted_channel).with_call(
            _REQUEST, timeout=_TIMEOUT
        )
        self._assert_time_remaining_within_timeout(call)

    def testInterceptedStreamUnaryWithCall(self):
        _, call = self._stream_unary(self._intercepted_channel).with_call(
            _stream_requests(), timeout=_TIMEOUT
        )
        self._assert_time_remaining_within_timeout(call)


if __name__ == "__main__":
    logging.basicConfig()
    unittest.main(verbosity=2)

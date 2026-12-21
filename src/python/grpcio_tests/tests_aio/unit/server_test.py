# Copyright 2019 The gRPC Authors.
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

import asyncio
import gc
import logging
import time
import unittest

import grpc
from grpc._cython import cygrpc
from grpc.experimental import aio

from tests.unit import resources
from tests.unit.framework.common import test_constants
from tests_aio.unit._test_base import AioTestBase

_SIMPLE_UNARY_UNARY = "/test/SimpleUnaryUnary"
_SIMPLE_UNARY_UNARY_REGISTERED = "/test/SimpleUnaryUnaryRegistered"
_BLOCK_FOREVER = "/test/BlockForever"
_BLOCK_BRIEFLY = "/test/BlockBriefly"
_UNARY_STREAM_ASYNC_GEN = "/test/UnaryStreamAsyncGen"
_UNARY_STREAM_READER_WRITER = "/test/UnaryStreamReaderWriter"
_UNARY_STREAM_EVILLY_MIXED = "/test/UnaryStreamEvillyMixed"
_STREAM_UNARY_ASYNC_GEN = "/test/StreamUnaryAsyncGen"
_STREAM_UNARY_READER_WRITER = "/test/StreamUnaryReaderWriter"
_STREAM_UNARY_EVILLY_MIXED = "/test/StreamUnaryEvillyMixed"
_STREAM_STREAM_ASYNC_GEN = "/test/StreamStreamAsyncGen"
_STREAM_STREAM_READER_WRITER = "/test/StreamStreamReaderWriter"
_STREAM_STREAM_EVILLY_MIXED = "/test/StreamStreamEvillyMixed"
_UNIMPLEMENTED_METHOD = "/test/UnimplementedMethod"
_ERROR_IN_STREAM_STREAM = "/test/ErrorInStreamStream"
_ERROR_IN_STREAM_UNARY = "/test/ErrorInStreamUnary"
_ERROR_WITHOUT_RAISE_IN_UNARY_UNARY = "/test/ErrorWithoutRaiseInUnaryUnary"
_ERROR_WITHOUT_RAISE_IN_STREAM_STREAM = "/test/ErrorWithoutRaiseInStreamStream"
_INVALID_TRAILING_METADATA = "/test/InvalidTrailingMetadata"

_REQUEST = b"\x00\x00\x00"
_RESPONSE = b"\x01\x01\x01"
_REGISTERED_RESPONSE = b"\x02\x02\x02"
_NUM_STREAM_REQUESTS = 3
_NUM_STREAM_RESPONSES = 5
_MAXIMUM_CONCURRENT_RPCS = 5


class _GenericHandler(grpc.GenericRpcHandler):
    def __init__(self):
        self._called = asyncio.get_event_loop().create_future()
        self._routing_table = {
            _SIMPLE_UNARY_UNARY: grpc.unary_unary_rpc_method_handler(
                self._unary_unary
            ),
            _SIMPLE_UNARY_UNARY_REGISTERED: grpc.unary_unary_rpc_method_handler(
                self._unary_unary
            ),
            _BLOCK_FOREVER: grpc.unary_unary_rpc_method_handler(
                self._block_forever
            ),
            _BLOCK_BRIEFLY: grpc.unary_unary_rpc_method_handler(
                self._block_briefly
            ),
            _UNARY_STREAM_ASYNC_GEN: grpc.unary_stream_rpc_method_handler(
                self._unary_stream_async_gen
            ),
            _UNARY_STREAM_READER_WRITER: grpc.unary_stream_rpc_method_handler(
                self._unary_stream_reader_writer
            ),
            _UNARY_STREAM_EVILLY_MIXED: grpc.unary_stream_rpc_method_handler(
                self._unary_stream_evilly_mixed
            ),
            _STREAM_UNARY_ASYNC_GEN: grpc.stream_unary_rpc_method_handler(
                self._stream_unary_async_gen
            ),
            _STREAM_UNARY_READER_WRITER: grpc.stream_unary_rpc_method_handler(
                self._stream_unary_reader_writer
            ),
            _STREAM_UNARY_EVILLY_MIXED: grpc.stream_unary_rpc_method_handler(
                self._stream_unary_evilly_mixed
            ),
            _STREAM_STREAM_ASYNC_GEN: grpc.stream_stream_rpc_method_handler(
                self._stream_stream_async_gen
            ),
            _STREAM_STREAM_READER_WRITER: grpc.stream_stream_rpc_method_handler(
                self._stream_stream_reader_writer
            ),
            _STREAM_STREAM_EVILLY_MIXED: grpc.stream_stream_rpc_method_handler(
                self._stream_stream_evilly_mixed
            ),
            _ERROR_IN_STREAM_STREAM: grpc.stream_stream_rpc_method_handler(
                self._error_in_stream_stream
            ),
            _ERROR_IN_STREAM_UNARY: grpc.stream_unary_rpc_method_handler(
                self._value_error_in_stream_unary
            ),
            _ERROR_WITHOUT_RAISE_IN_UNARY_UNARY: grpc.unary_unary_rpc_method_handler(
                self._error_without_raise_in_unary_unary
            ),
            _ERROR_WITHOUT_RAISE_IN_STREAM_STREAM: grpc.stream_stream_rpc_method_handler(
                self._error_without_raise_in_stream_stream
            ),
            _INVALID_TRAILING_METADATA: grpc.unary_unary_rpc_method_handler(
                self._invalid_trailing_metadata
            ),
        }

    @staticmethod
    async def _unary_unary(unused_request, unused_context):
        return _RESPONSE

    async def _block_forever(self, unused_request, unused_context):
        await asyncio.get_event_loop().create_future()

    async def _block_briefly(self, unused_request, unused_context):
        await asyncio.sleep(test_constants.SHORT_TIMEOUT / 2)
        return _RESPONSE

    async def _unary_stream_async_gen(self, unused_request, unused_context):
        for _ in range(_NUM_STREAM_RESPONSES):
            yield _RESPONSE

    async def _unary_stream_reader_writer(self, unused_request, context):
        for _ in range(_NUM_STREAM_RESPONSES):
            await context.write(_RESPONSE)

    async def _unary_stream_evilly_mixed(self, unused_request, context):
        yield _RESPONSE
        for _ in range(_NUM_STREAM_RESPONSES - 1):
            await context.write(_RESPONSE)

    async def _stream_unary_async_gen(self, request_iterator, unused_context):
        request_count = 0
        async for request in request_iterator:
            assert _REQUEST == request
            request_count += 1
        assert _NUM_STREAM_REQUESTS == request_count
        return _RESPONSE

    async def _stream_unary_reader_writer(self, unused_request, context):
        for _ in range(_NUM_STREAM_REQUESTS):
            assert _REQUEST == await context.read()
        return _RESPONSE

    async def _stream_unary_evilly_mixed(self, request_iterator, context):
        assert _REQUEST == await context.read()
        request_count = 0
        async for request in request_iterator:
            assert _REQUEST == request
            request_count += 1
        assert _NUM_STREAM_REQUESTS - 1 == request_count
        return _RESPONSE

    async def _stream_stream_async_gen(self, request_iterator, unused_context):
        request_count = 0
        async for request in request_iterator:
            assert _REQUEST == request
            request_count += 1
        assert _NUM_STREAM_REQUESTS == request_count

        for _ in range(_NUM_STREAM_RESPONSES):
            yield _RESPONSE

    async def _stream_stream_reader_writer(self, unused_request, context):
        for _ in range(_NUM_STREAM_REQUESTS):
            assert _REQUEST == await context.read()
        for _ in range(_NUM_STREAM_RESPONSES):
            await context.write(_RESPONSE)

    async def _stream_stream_evilly_mixed(self, request_iterator, context):
        assert _REQUEST == await context.read()
        request_count = 0
        async for request in request_iterator:
            assert _REQUEST == request
            request_count += 1
        assert _NUM_STREAM_REQUESTS - 1 == request_count

        yield _RESPONSE
        for _ in range(_NUM_STREAM_RESPONSES - 1):
            await context.write(_RESPONSE)

    async def _error_in_stream_stream(self, request_iterator, unused_context):
        async for request in request_iterator:
            assert _REQUEST == request
            raise RuntimeError("A testing RuntimeError!")
        yield _RESPONSE

    async def _value_error_in_stream_unary(self, request_iterator, context):
        request_count = 0
        async for request in request_iterator:
            assert _REQUEST == request
            request_count += 1
            if request_count >= 1:
                raise ValueError("A testing RuntimeError!")

    async def _error_without_raise_in_unary_unary(self, request, context):
        assert _REQUEST == request
        context.set_code(grpc.StatusCode.INTERNAL)

    async def _error_without_raise_in_stream_stream(
        self, request_iterator, context
    ):
        async for request in request_iterator:
            assert _REQUEST == request
        context.set_code(grpc.StatusCode.INTERNAL)

    async def _invalid_trailing_metadata(self, request, context):
        assert _REQUEST == request
        for invalid_metadata in [
            42,
            {},
            {"error": "error"},
            [{"error": "error"}],
        ]:
            try:
                context.set_trailing_metadata(invalid_metadata)
            except TypeError:
                pass
            else:
                raise ValueError(
                    "No TypeError raised for invalid metadata:"
                    f" {invalid_metadata}"
                )

        await context.abort(
            grpc.StatusCode.DATA_LOSS,
            details="invalid abort",
            trailing_metadata=({"error": ("error1", "error2")}),
        )

    def service(self, handler_details):
        if not self._called.done():
            self._called.set_result(None)
        return self._routing_table.get(handler_details.method)

    async def wait_for_call(self):
        await self._called


async def _start_test_server():
    server = aio.server()
    port = server.add_insecure_port("[::]:0")
    generic_handler = _GenericHandler()
    server.add_generic_rpc_handlers((generic_handler,))

    async def registered_unary_unary_handler(
        unused_request_iter, unused_context
    ):
        return _REGISTERED_RESPONSE

    registered_handlers = {
        "SimpleUnaryUnaryRegistered": grpc.unary_unary_rpc_method_handler(
            registered_unary_unary_handler
        ),
    }
    server.add_registered_method_handlers("test", registered_handlers)

    await server.start()
    return "localhost:%d" % port, server, generic_handler


class TestServer(AioTestBase):
    async def setUp(self):
        addr, self._server, self._generic_handler = await _start_test_server()
        self._channel = aio.insecure_channel(addr)

    async def tearDown(self):
        await self._channel.close()
        await self._server.stop(None)

    async def test_unary_unary(self):
        unary_unary_call = self._channel.unary_unary(_SIMPLE_UNARY_UNARY)
        response = await unary_unary_call(_REQUEST)
        self.assertEqual(response, _RESPONSE)

    async def test_unary_stream_async_generator(self):
        unary_stream_call = self._channel.unary_stream(_UNARY_STREAM_ASYNC_GEN)
        call = unary_stream_call(_REQUEST)

        response_cnt = 0
        async for response in call:
            response_cnt += 1
            self.assertEqual(_RESPONSE, response)

        self.assertEqual(_NUM_STREAM_RESPONSES, response_cnt)
        self.assertEqual(await call.code(), grpc.StatusCode.OK)

    async def test_unary_stream_reader_writer(self):
        unary_stream_call = self._channel.unary_stream(
            _UNARY_STREAM_READER_WRITER
        )
        call = unary_stream_call(_REQUEST)

        for _ in range(_NUM_STREAM_RESPONSES):
            response = await call.read()
            self.assertEqual(_RESPONSE, response)

        self.assertEqual(await call.code(), grpc.StatusCode.OK)

    async def test_unary_stream_evilly_mixed(self):
        unary_stream_call = self._channel.unary_stream(
            _UNARY_STREAM_EVILLY_MIXED
        )
        call = unary_stream_call(_REQUEST)

        # Uses reader API
        self.assertEqual(_RESPONSE, await call.read())

        # Uses async generator API, mixed!
        with self.assertRaises(aio.UsageError):
            async for response in call:
                self.assertEqual(_RESPONSE, response)

    async def test_stream_unary_async_generator(self):
        stream_unary_call = self._channel.stream_unary(_STREAM_UNARY_ASYNC_GEN)
        call = stream_unary_call()

        for _ in range(_NUM_STREAM_REQUESTS):
            await call.write(_REQUEST)
        await call.done_writing()

        response = await call
        self.assertEqual(_RESPONSE, response)
        self.assertEqual(await call.code(), grpc.StatusCode.OK)

    async def test_stream_unary_async_generator_with_request_iter(self):
        stream_unary_call = self._channel.stream_unary(_STREAM_UNARY_ASYNC_GEN)

        finished = False

        def request_gen():
            for _ in range(_NUM_STREAM_REQUESTS):
                yield _REQUEST
            nonlocal finished
            finished = True

        call = stream_unary_call(request_gen())

        response = await call
        self.assertEqual(_RESPONSE, response)
        self.assertEqual(await call.code(), grpc.StatusCode.OK)
        self.assertEqual(finished, True)

    async def test_stream_unary_reader_writer(self):
        stream_unary_call = self._channel.stream_unary(
            _STREAM_UNARY_READER_WRITER
        )
        call = stream_unary_call()

        for _ in range(_NUM_STREAM_REQUESTS):
            await call.write(_REQUEST)
        await call.done_writing()

        response = await call
        self.assertEqual(_RESPONSE, response)
        self.assertEqual(await call.code(), grpc.StatusCode.OK)

    async def test_stream_unary_evilly_mixed(self):
        stream_unary_call = self._channel.stream_unary(
            _STREAM_UNARY_EVILLY_MIXED
        )
        call = stream_unary_call()

        for _ in range(_NUM_STREAM_REQUESTS):
            await call.write(_REQUEST)
        await call.done_writing()

        response = await call
        self.assertEqual(_RESPONSE, response)
        self.assertEqual(await call.code(), grpc.StatusCode.OK)

    async def test_stream_stream_async_generator(self):
        stream_stream_call = self._channel.stream_stream(
            _STREAM_STREAM_ASYNC_GEN
        )
        call = stream_stream_call()

        for _ in range(_NUM_STREAM_REQUESTS):
            await call.write(_REQUEST)
        await call.done_writing()

        for _ in range(_NUM_STREAM_RESPONSES):
            response = await call.read()
            self.assertEqual(_RESPONSE, response)

        self.assertEqual(await call.code(), grpc.StatusCode.OK)

    async def test_stream_stream_reader_writer(self):
        stream_stream_call = self._channel.stream_stream(
            _STREAM_STREAM_READER_WRITER
        )
        call = stream_stream_call()

        for _ in range(_NUM_STREAM_REQUESTS):
            await call.write(_REQUEST)
        await call.done_writing()

        for _ in range(_NUM_STREAM_RESPONSES):
            response = await call.read()
            self.assertEqual(_RESPONSE, response)

        self.assertEqual(await call.code(), grpc.StatusCode.OK)

    async def test_stream_stream_evilly_mixed(self):
        stream_stream_call = self._channel.stream_stream(
            _STREAM_STREAM_EVILLY_MIXED
        )
        call = stream_stream_call()

        for _ in range(_NUM_STREAM_REQUESTS):
            await call.write(_REQUEST)
        await call.done_writing()

        for _ in range(_NUM_STREAM_RESPONSES):
            response = await call.read()
            self.assertEqual(_RESPONSE, response)

        self.assertEqual(await call.code(), grpc.StatusCode.OK)

    async def test_shutdown(self):
        await self._server.stop(None)
        # Ensures no SIGSEGV triggered, and ends within timeout.

    async def test_shutdown_after_call(self):
        await self._channel.unary_unary(_SIMPLE_UNARY_UNARY)(_REQUEST)

        await self._server.stop(None)

    async def test_graceful_shutdown_success(self):
        call = self._channel.unary_unary(_BLOCK_BRIEFLY)(_REQUEST)
        await self._generic_handler.wait_for_call()

        shutdown_start_time = time.time()
        await self._server.stop(test_constants.SHORT_TIMEOUT)
        grace_period_length = time.time() - shutdown_start_time
        self.assertGreater(
            grace_period_length, test_constants.SHORT_TIMEOUT / 3
        )

        # Validates the states.
        self.assertEqual(_RESPONSE, await call)
        self.assertTrue(call.done())

    async def test_graceful_shutdown_failed(self):
        call = self._channel.unary_unary(_BLOCK_FOREVER)(_REQUEST)
        await self._generic_handler.wait_for_call()

        await self._server.stop(test_constants.SHORT_TIMEOUT)

        with self.assertRaises(aio.AioRpcError) as exception_context:
            await call
        self.assertEqual(
            grpc.StatusCode.UNAVAILABLE, exception_context.exception.code()
        )

    async def test_concurrent_graceful_shutdown(self):
        call = self._channel.unary_unary(_BLOCK_BRIEFLY)(_REQUEST)
        await self._generic_handler.wait_for_call()

        # Expects the shortest grace period to be effective.
        shutdown_start_time = time.time()
        await asyncio.gather(
            self._server.stop(test_constants.LONG_TIMEOUT),
            self._server.stop(test_constants.SHORT_TIMEOUT),
            self._server.stop(test_constants.LONG_TIMEOUT),
        )
        grace_period_length = time.time() - shutdown_start_time
        self.assertGreater(
            grace_period_length, test_constants.SHORT_TIMEOUT / 3
        )

        self.assertEqual(_RESPONSE, await call)
        self.assertTrue(call.done())

    async def test_concurrent_graceful_shutdown_immediate(self):
        call = self._channel.unary_unary(_BLOCK_FOREVER)(_REQUEST)
        await self._generic_handler.wait_for_call()

        # Expects no grace period, due to the "server.stop(None)".
        await asyncio.gather(
            self._server.stop(test_constants.LONG_TIMEOUT),
            self._server.stop(None),
            self._server.stop(test_constants.SHORT_TIMEOUT),
            self._server.stop(test_constants.LONG_TIMEOUT),
        )

        with self.assertRaises(aio.AioRpcError) as exception_context:
            await call
        self.assertEqual(
            grpc.StatusCode.UNAVAILABLE, exception_context.exception.code()
        )

    async def test_shutdown_before_call(self):
        await self._server.stop(None)

        # Ensures the server is cleaned up at this point.
        # Some proper exception should be raised.
        with self.assertRaises(aio.AioRpcError):
            await self._channel.unary_unary(_SIMPLE_UNARY_UNARY)(_REQUEST)

    async def test_unimplemented(self):
        call = self._channel.unary_unary(_UNIMPLEMENTED_METHOD)
        with self.assertRaises(aio.AioRpcError) as exception_context:
            await call(_REQUEST)
        rpc_error = exception_context.exception
        self.assertEqual(grpc.StatusCode.UNIMPLEMENTED, rpc_error.code())

    async def test_shutdown_during_stream_stream(self):
        stream_stream_call = self._channel.stream_stream(
            _STREAM_STREAM_ASYNC_GEN
        )
        call = stream_stream_call()

        # Don't half close the RPC yet, keep it alive.
        await call.write(_REQUEST)
        # wait until the RPC has slot assigned on a server side; else test is
        # not deterministic (e.g. server shutdown might happen before RPC
        # is established)
        await self._generic_handler.wait_for_call()
        await self._server.stop(None)

        self.assertEqual(grpc.StatusCode.UNAVAILABLE, await call.code())
        # No segfault

    async def test_error_in_stream_stream(self):
        stream_stream_call = self._channel.stream_stream(
            _ERROR_IN_STREAM_STREAM
        )
        call = stream_stream_call()

        # Don't half close the RPC yet, keep it alive.
        await call.write(_REQUEST)

        # Don't segfault here
        self.assertEqual(grpc.StatusCode.UNKNOWN, await call.code())

    async def test_error_without_raise_in_unary_unary(self):
        call = self._channel.unary_unary(_ERROR_WITHOUT_RAISE_IN_UNARY_UNARY)(
            _REQUEST
        )

        with self.assertRaises(aio.AioRpcError) as exception_context:
            await call

        rpc_error = exception_context.exception
        self.assertEqual(grpc.StatusCode.INTERNAL, rpc_error.code())

    async def test_error_without_raise_in_stream_stream(self):
        call = self._channel.stream_stream(
            _ERROR_WITHOUT_RAISE_IN_STREAM_STREAM
        )()

        for _ in range(_NUM_STREAM_REQUESTS):
            await call.write(_REQUEST)
        await call.done_writing()

        self.assertEqual(grpc.StatusCode.INTERNAL, await call.code())

    async def test_error_in_stream_unary(self):
        stream_unary_call = self._channel.stream_unary(_ERROR_IN_STREAM_UNARY)

        async def request_gen():
            for _ in range(_NUM_STREAM_REQUESTS):
                yield _REQUEST

        call = stream_unary_call(request_gen())

        with self.assertRaises(aio.AioRpcError) as exception_context:
            await call
        rpc_error = exception_context.exception
        self.assertEqual(grpc.StatusCode.UNKNOWN, rpc_error.code())

    async def test_port_binding_exception(self):
        server = aio.server(options=(("grpc.so_reuseport", 0),))
        port = server.add_insecure_port("localhost:0")
        bind_address = "localhost:%d" % port

        with self.assertRaises(RuntimeError):
            server.add_insecure_port(bind_address)

        server_credentials = grpc.ssl_server_credentials(
            [(resources.private_key(), resources.certificate_chain())]
        )
        with self.assertRaises(RuntimeError):
            server.add_secure_port(bind_address, server_credentials)

    async def test_maximum_concurrent_rpcs(self):
        async def coro_wrapper(awaitable):
            return await awaitable

        # Build the server with concurrent rpc argument
        server = aio.server(maximum_concurrent_rpcs=_MAXIMUM_CONCURRENT_RPCS)
        port = server.add_insecure_port("localhost:0")
        bind_address = "localhost:%d" % port
        server.add_generic_rpc_handlers((_GenericHandler(),))
        await server.start()
        # Build the channel
        channel = aio.insecure_channel(bind_address)
        # Deplete the concurrent quota with 3 times of max RPCs
        rpc_tasks = []
        for _ in range(3 * _MAXIMUM_CONCURRENT_RPCS):
            task = asyncio.create_task(
                coro_wrapper(channel.unary_unary(_BLOCK_BRIEFLY)(_REQUEST))
            )
            rpc_tasks.append(task)
        await_tasks = asyncio.wait(rpc_tasks, return_when=asyncio.ALL_COMPLETED)

        done, _ = await await_tasks
        exceptions = []
        for task in done:
            exception = task.exception()
            if exception:
                exceptions.append(exception)

        # Check whether the number of tasks raised RESOURCE_EXHAUSTED is roughly
        # 2 * _MAXIMUM_CONCURRENT_RPCS.
        self.assertAlmostEqual(
            len(exceptions),
            2 * _MAXIMUM_CONCURRENT_RPCS,
            delta=_MAXIMUM_CONCURRENT_RPCS,
        )
        for exception in exceptions:
            self.assertTrue(isinstance(exception, aio.AioRpcError))
            self.assertEqual(
                grpc.StatusCode.RESOURCE_EXHAUSTED, exception.code()
            )
            self.assertIn("Concurrent RPC limit exceeded", exception.details())

        # Clean-up
        await channel.close()
        await server.stop(0)

    async def test_maximum_concurrent_rpcs_not_underflow(self):
        """Test that the concurrent RPC counter doesn't underflow.

        This is a regression test for a bug where rejected requests would
        still decrement the counter when they finished, causing the counter
        to go negative and effectively disabling the limit for subsequent
        requests.
        """

        async def coro_wrapper(awaitable):
            return await awaitable

        # Use a limit of 1 to make the test deterministic
        max_concurrent = 1
        server = aio.server(maximum_concurrent_rpcs=max_concurrent)
        port = server.add_insecure_port("[::]:0")
        bind_address = f"localhost:{port}"
        server.add_generic_rpc_handlers((_GenericHandler(),))
        await server.start()
        channel = aio.insecure_channel(bind_address)

        async def send_requests(num_requests):
            """Send concurrent requests and return (successes, exhausted)."""
            tasks = []
            for _ in range(num_requests):
                task = asyncio.create_task(
                    coro_wrapper(channel.unary_unary(_BLOCK_BRIEFLY)(_REQUEST))
                )
                tasks.append(task)
            await asyncio.wait(tasks, return_when=asyncio.ALL_COMPLETED)

            successes = 0
            exhausted = 0
            for task in tasks:
                try:
                    task.result()
                    successes += 1
                except aio.AioRpcError as e:
                    if e.code() == grpc.StatusCode.RESOURCE_EXHAUSTED:
                        exhausted += 1
                    else:
                        raise
            return successes, exhausted

        # Wave 1: Send 3 requests with limit=1
        # Expected: 1 success, 2 RESOURCE_EXHAUSTED
        wave1_success, wave1_exhausted = await send_requests(3)
        self.assertEqual(wave1_success, max_concurrent)
        self.assertEqual(wave1_exhausted, 2)

        # Wait for all requests to fully complete
        # Give other pending tasks chance to complete.
        await asyncio.sleep(0)

        # Wave 2: If the counter underflowed, more than 1 request would succeed
        # Expected: 1 success, 2 RESOURCE_EXHAUSTED (same as wave 1)
        wave2_success, wave2_exhausted = await send_requests(3)
        self.assertEqual(
            wave2_success,
            max_concurrent,
            "Counter underflow: wave 2 had more successes than the limit",
        )
        self.assertEqual(wave2_exhausted, 2)

        # Clean-up
        await channel.close()
        await server.stop(0)

    async def test_invalid_trailing_metadata(self):
        call = self._channel.unary_unary(_INVALID_TRAILING_METADATA)(_REQUEST)

        with self.assertRaises(aio.AioRpcError) as exception_context:
            await call

        rpc_error = exception_context.exception
        self.assertEqual(grpc.StatusCode.UNKNOWN, rpc_error.code())
        self.assertIn("trailing", rpc_error.details())

    async def test_registered_handler_takes_precedence(self):
        # Generic handler returns _RESPONSE for this method
        # Registered handler return _REGISTERED_RESPONSE for this method
        unary_unary_call = self._channel.unary_unary(
            _SIMPLE_UNARY_UNARY_REGISTERED, _registered_method=True
        )
        response = await unary_unary_call(_REQUEST)
        self.assertEqual(response, _REGISTERED_RESPONSE)

    async def test_add_registered_handler_after_server_start(self):
        async def registered_unary_unary_handler(
            unused_request, unused_context
        ):
            return _RESPONSE

        registered_handlers = {
            "AddedAfterServerStart": grpc.unary_unary_rpc_method_handler(
                registered_unary_unary_handler
            ),
        }
        with self.assertLogs(level="WARNING") as cm:
            self._server.add_registered_method_handlers(
                "test", registered_handlers
            )
        self.assertTrue(
            any(
                "Cannot register method handlers" in output
                for output in cm.output
            )
        )

        call = self._channel.unary_unary(
            "/test/AddedAfterServerStart",
            _registered_method=True,
        )(_REQUEST)
        with self.assertRaises(grpc.RpcError) as exception_ctx:
            await call

        self.assertIn(
            "Method not found",
            str(exception_ctx.exception.details()),
        )

    async def test_invalid_utf8_method_name_does_not_crash_server(self):
        # using directly an invalid UTF-8 string in unary_unary() call would
        # fail the bazel typeguard hook
        call = self._channel.unary_unary("/test/InvalidUtf8")
        call._method = b"/test/InvalidUtf8\xff\xfe"

        with self.assertRaises(aio.AioRpcError) as exception_ctx:
            await call(_REQUEST, timeout=test_constants.SHORT_TIMEOUT)
        self.assertEqual(
            grpc.StatusCode.UNIMPLEMENTED, exception_ctx.exception.code()
        )

        # Verify both registered and generic handlers remain healthy afterwards.
        registered_call = self._channel.unary_unary(
            _SIMPLE_UNARY_UNARY_REGISTERED, _registered_method=True
        )
        self.assertEqual(
            _REGISTERED_RESPONSE,
            await registered_call(
                _REQUEST, timeout=test_constants.SHORT_TIMEOUT
            ),
        )

        generic_call = self._channel.unary_unary(_SIMPLE_UNARY_UNARY)
        self.assertEqual(
            _RESPONSE,
            await generic_call(_REQUEST, timeout=test_constants.SHORT_TIMEOUT),
        )

    async def test_cancelled_request_call_keeps_rpc_state_alive(self):
        def count_rpc_states():
            gc.collect()
            return sum(type(obj) is cygrpc.RPCState for obj in gc.get_objects())

        # Let self._server's accept loop park its request-call tasks, so they're
        # counted in the baseline.
        await asyncio.sleep(0)
        baseline = count_rpc_states()

        server = aio.server()
        server.add_insecure_port("[::]:0")
        await server.start()

        # Let the new server's accept loop park its own request-call tasks.
        await asyncio.sleep(0)
        parked = count_rpc_states()

        request_task = asyncio.create_task(server._server._request_call())
        await asyncio.sleep(0)
        self.assertEqual(parked + 1, count_rpc_states())

        request_task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await request_task

        # Core still holds pointers into RPCState until the request completes.
        self.assertEqual(parked + 1, count_rpc_states())

        # Stopping the server fails all pending request-calls in Core.
        await server.stop(None)
        self.assertEqual(baseline, count_rpc_states())

    async def test_serving_task_crash_cancels_pending_accepts_and_shuts_down(
        self,
    ):
        async def reg_handler(unused_request, unused_context):
            return _REGISTERED_RESPONSE

        generic_handler = _GenericHandler()
        server = aio.server()
        port = server.add_insecure_port("[::]:0")
        server.add_generic_rpc_handlers((generic_handler,))
        server.add_registered_method_handlers(
            "test",
            {
                "RegOne": grpc.unary_unary_rpc_method_handler(reg_handler),
                "RegTwo": grpc.unary_unary_rpc_method_handler(reg_handler),
            },
        )
        await server.start()

        loop = asyncio.get_running_loop()
        original_create_task = loop.create_task
        injected_error = RuntimeError("injected _server_main_loop failure")

        def failing_create_task(coro, *args, **kwargs):
            if kwargs.get("name") == "rpc_task":
                coro.close()
                raise injected_error
            return original_create_task(coro, *args, **kwargs)

        async with aio.insecure_channel("localhost:%d" % port) as channel:
            # Keep an open in-flight RPC across the serving loop crash so
            # shutdown(None) must run past _start_shutting_down() and call
            # grpc_server_cancel_all_calls().
            in_flight_call = channel.unary_unary(_BLOCK_FOREVER)(_REQUEST)
            await asyncio.wait_for(
                generic_handler.wait_for_call(), test_constants.SHORT_TIMEOUT
            )

            loop.create_task = failing_create_task
            try:
                with self.assertRaises(aio.AioRpcError):
                    await asyncio.wait_for(
                        channel.unary_unary(
                            "/test/RegOne", _registered_method=True
                        )(_REQUEST),
                        test_constants.SHORT_TIMEOUT,
                    )
            finally:
                loop.create_task = original_create_task

            with self.assertRaises(RuntimeError) as exception_ctx:
                await asyncio.wait_for(
                    server.wait_for_termination(),
                    test_constants.SHORT_TIMEOUT,
                )
            self.assertIs(injected_error, exception_ctx.exception)

            with self.assertRaises(aio.AioRpcError):
                await asyncio.wait_for(
                    in_flight_call,
                    test_constants.SHORT_TIMEOUT,
                )

    async def test_dealloc_log_record_does_not_reference_server(self):
        # Regression test for https://github.com/grpc/grpc/issues/44211:
        # AioServer.__dealloc__ used to pass the server itself as an
        # argument to _LOGGER.debug. The logging module stores the
        # argument in LogRecord.args, which keeps a reference to an
        # object that Cython has already freed; a handler that keeps the
        # record (pytest's caplog handler, MemoryHandler, ...) then holds
        # a dangling pointer, and dropping the record later runs
        # tp_dealloc a second time on the freed memory.
        from grpc._cython.cygrpc import AioServer

        class _KeepRecords(logging.Handler):
            """Keeps every record, noting any that carry an AioServer."""

            def __init__(self):
                super().__init__(level=logging.DEBUG)
                self.records = []
                self.record_args_carry_server = []

            def emit(self, record):
                self.records.append(record)
                # Checked here, while __dealloc__ is still running and
                # the server is still a valid object.
                args = record.args if isinstance(record.args, tuple) else ()
                self.record_args_carry_server.append(
                    any(isinstance(arg, AioServer) for arg in args)
                )

        cygrpc_logger = logging.getLogger("grpc._cython.cygrpc")
        handler = _KeepRecords()
        old_level = cygrpc_logger.level
        cygrpc_logger.setLevel(logging.DEBUG)
        cygrpc_logger.addHandler(handler)
        try:
            server = aio.server()  # Never started, never stopped.
            del server
            gc.collect()
        finally:
            cygrpc_logger.removeHandler(handler)
            cygrpc_logger.setLevel(old_level)

        self.assertTrue(handler.records)
        self.assertFalse(
            any(handler.record_args_carry_server),
            "a log record emitted while an AioServer is deallocated "
            "must not reference the server being deallocated",
        )
        # Dropping the kept records must not touch the freed server.
        handler.records.clear()
        gc.collect()


if __name__ == "__main__":
    logging.basicConfig(level=logging.DEBUG)
    unittest.main(verbosity=2)

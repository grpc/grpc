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
"""Tests behavior of the connectivity state."""

import asyncio
from concurrent.futures import ThreadPoolExecutor
import gc
import logging
import platform
import threading
import time
import unittest

import grpc
from grpc.experimental import aio

from tests.unit.framework.common import test_constants
from tests_aio.unit import _common
from tests_aio.unit._constants import UNREACHABLE_TARGET
from tests_aio.unit._test_base import AioTestBase
from tests_aio.unit._test_server import start_test_server

_EMPTY_CALL_METHOD = "/grpc.testing.TestService/EmptyCall"
_STREAMING_OUTPUT_CALL_METHOD = "/grpc.testing.TestService/StreamingOutputCall"
_ECHO_SERVICE = "grpc.testing.EchoService"
_ECHO_PING_METHOD = f"/{_ECHO_SERVICE}/Ping"
_LOOP_STRESS_ITERATIONS = 5


class TestConnectivityState(AioTestBase):
    async def setUp(self):
        self._server_address, self._server = await start_test_server()

    async def tearDown(self):
        await self._server.stop(None)

    @unittest.skipIf(
        "aarch64" in platform.machine(),
        "The transient failure propagation is slower on aarch64",
    )
    async def test_unavailable_backend(self):
        async with aio.insecure_channel(UNREACHABLE_TARGET) as channel:
            self.assertEqual(
                grpc.ChannelConnectivity.IDLE, channel.get_state(False)
            )
            self.assertEqual(
                grpc.ChannelConnectivity.IDLE, channel.get_state(True)
            )

            # Should not time out
            await asyncio.wait_for(
                _common.block_until_certain_state(
                    channel, grpc.ChannelConnectivity.TRANSIENT_FAILURE
                ),
                test_constants.SHORT_TIMEOUT * 2,
            )

    async def test_normal_backend(self):
        async with aio.insecure_channel(self._server_address) as channel:
            current_state = channel.get_state(True)
            self.assertEqual(grpc.ChannelConnectivity.IDLE, current_state)

            # Should not time out
            await asyncio.wait_for(
                _common.block_until_certain_state(
                    channel, grpc.ChannelConnectivity.READY
                ),
                test_constants.SHORT_TIMEOUT,
            )

    async def test_timeout(self):
        async with aio.insecure_channel(self._server_address) as channel:
            self.assertEqual(
                grpc.ChannelConnectivity.IDLE, channel.get_state(False)
            )

            # If timed out, the function should return None.
            with self.assertRaises(asyncio.TimeoutError):
                await asyncio.wait_for(
                    _common.block_until_certain_state(
                        channel, grpc.ChannelConnectivity.READY
                    ),
                    test_constants.SHORT_TIMEOUT,
                )

    async def test_shutdown(self):
        channel = aio.insecure_channel(self._server_address)

        self.assertEqual(
            grpc.ChannelConnectivity.IDLE, channel.get_state(False)
        )

        # Waiting for changes in a separate coroutine
        wait_started = asyncio.Event()

        async def a_pending_wait():
            wait_started.set()
            await channel.wait_for_state_change(grpc.ChannelConnectivity.IDLE)

        pending_task = self.loop.create_task(a_pending_wait())
        await wait_started.wait()

        await channel.close()

        self.assertEqual(
            grpc.ChannelConnectivity.SHUTDOWN, channel.get_state(True)
        )

        self.assertEqual(
            grpc.ChannelConnectivity.SHUTDOWN, channel.get_state(False)
        )

        # Make sure there isn't any exception in the task
        await pending_task

        # It can raise exceptions since it is a usage error, but it should not
        # segfault or abort.
        with self.assertRaises(aio.UsageError):
            await channel.wait_for_state_change(
                grpc.ChannelConnectivity.SHUTDOWN
            )

    async def test_shutdown_with_retained_completed_call(self):
        channel = aio.insecure_channel(self._server_address)
        await channel.channel_ready()

        call = channel.unary_unary(_EMPTY_CALL_METHOD)(b"")
        self.assertEqual(b"", await call)
        self.assertTrue(call.done())

        state = channel.get_state()
        self.assertEqual(grpc.ChannelConnectivity.READY, state)

        wait_started = asyncio.Event()

        async def a_pending_wait():
            wait_started.set()
            await channel.wait_for_state_change(state)

        pending_task = self.loop.create_task(a_pending_wait())
        await wait_started.wait()
        await asyncio.sleep(0)

        await channel.close()
        self.assertEqual(
            grpc.ChannelConnectivity.SHUTDOWN, channel.get_state(False)
        )

        # Pending watch must complete promptly after channel close even while
        # the completed call object is retained.
        await asyncio.wait_for(pending_task, test_constants.SHORT_TIMEOUT)

        # Releasing the call later on the same loop must not fail when Core
        # completes the underlying watcher.
        del call
        gc.collect()
        await asyncio.sleep(0.05)

    async def test_graceful_shutdown_with_retained_completed_call(self):
        channel = aio.insecure_channel(self._server_address)
        await channel.channel_ready()

        call = channel.unary_unary(_EMPTY_CALL_METHOD)(b"")
        self.assertEqual(b"", await call)
        self.assertTrue(call.done())

        state = channel.get_state()
        self.assertEqual(grpc.ChannelConnectivity.READY, state)

        pending_tasks = [
            self.loop.create_task(channel.wait_for_state_change(state))
            for _ in range(2)
        ]
        await asyncio.sleep(0)

        await channel.close(grace=0.1)
        self.assertEqual(
            grpc.ChannelConnectivity.SHUTDOWN, channel.get_state(False)
        )

        await asyncio.wait_for(
            asyncio.gather(*pending_tasks), test_constants.SHORT_TIMEOUT
        )
        del call
        gc.collect()
        await asyncio.sleep(0.05)

    async def test_shutdown_with_retained_streaming_call(self):
        channel = aio.insecure_channel(self._server_address)
        await channel.channel_ready()

        call = channel.unary_stream(_STREAMING_OUTPUT_CALL_METHOD)(b"")
        responses = [response async for response in call]
        self.assertEqual([], responses)
        self.assertEqual(grpc.StatusCode.OK, await call.code())

        state = channel.get_state()
        self.assertEqual(grpc.ChannelConnectivity.READY, state)

        pending_task = self.loop.create_task(
            channel.wait_for_state_change(state)
        )
        await asyncio.sleep(0)

        await channel.close()
        self.assertEqual(
            grpc.ChannelConnectivity.SHUTDOWN, channel.get_state(False)
        )

        await asyncio.wait_for(pending_task, test_constants.SHORT_TIMEOUT)
        del call
        gc.collect()
        await asyncio.sleep(0.05)


class TestConnectivityStateClosedLoop(unittest.TestCase):
    def setUp(self):
        self._pool = ThreadPoolExecutor(max_workers=1)
        self._server = grpc.server(self._pool)
        self._server.add_generic_rpc_handlers(
            [
                grpc.method_handlers_generic_handler(
                    _ECHO_SERVICE,
                    {
                        "Ping": grpc.unary_unary_rpc_method_handler(
                            lambda data, ctx: data
                        )
                    },
                )
            ]
        )
        port = self._server.add_insecure_port("127.0.0.1:0")
        self._target = f"127.0.0.1:{port}"
        self._server.start()

    def tearDown(self):
        self._server.stop(None).wait()
        self._pool.shutdown(wait=True)

    def _run_with_exception_capture(self, coro, loop_errors):
        async def runner():
            loop = asyncio.get_running_loop()
            loop.set_exception_handler(
                lambda _loop, ctx: loop_errors.append(ctx)
            )
            return await coro

        return asyncio.run(runner())

    def test_retained_call_released_after_loop_closed(self):
        thread_errors = []
        loop_errors = []
        orig_excepthook = threading.excepthook

        def capture_thread_error(args):
            thread_errors.append(args.exc_value)

        threading.excepthook = capture_thread_error
        try:
            async def watch():
                ch = aio.insecure_channel(self._target)
                await ch.channel_ready()
                call = ch.unary_unary(_ECHO_PING_METHOD)(b"ok")
                self.assertEqual(b"ok", await call)
                self.assertTrue(call.done())
                state = ch.get_state()
                self.assertEqual(grpc.ChannelConnectivity.READY, state)
                task = asyncio.create_task(ch.wait_for_state_change(state))
                await asyncio.sleep(0)
                await ch.close()
                self.assertEqual(
                    grpc.ChannelConnectivity.SHUTDOWN, ch.get_state(False)
                )
                await asyncio.wait_for(task, test_constants.SHORT_TIMEOUT)
                return [call]

            async def release(held):
                other = aio.insecure_channel(self._target)
                await other.channel_ready()
                held.clear()
                gc.collect()
                await asyncio.sleep(0.2)
                # Ensure the completion queue poller thread is still alive.
                self.assertEqual(
                    b"still-ok",
                    await other.unary_unary(_ECHO_PING_METHOD)(b"still-ok"),
                )
                await other.close()

            held = self._run_with_exception_capture(watch(), loop_errors)
            self._run_with_exception_capture(release(held), loop_errors)
        finally:
            threading.excepthook = orig_excepthook

        self.assertEqual([], thread_errors)
        self.assertEqual([], loop_errors)

    def test_cancelled_watch_and_retained_call_across_loops_repeated(self):
        thread_errors = []
        loop_errors = []
        orig_excepthook = threading.excepthook

        def capture_thread_error(args):
            thread_errors.append(args.exc_value)

        threading.excepthook = capture_thread_error
        try:
            for _ in range(_LOOP_STRESS_ITERATIONS):
                async def start_and_cancel_watch():
                    ch = aio.insecure_channel(self._target)
                    await ch.channel_ready()
                    call = ch.unary_unary(_ECHO_PING_METHOD)(b"ok")
                    self.assertEqual(b"ok", await call)
                    state = ch.get_state()
                    task = asyncio.create_task(ch.wait_for_state_change(state))
                    await asyncio.sleep(0)
                    task.cancel()
                    with self.assertRaises(asyncio.CancelledError):
                        await task
                    await ch.close()
                    return [call]

                async def release_and_verify(held):
                    other = aio.insecure_channel(self._target)
                    await other.channel_ready()
                    held.clear()
                    gc.collect()
                    await asyncio.sleep(0.05)
                    self.assertEqual(
                        b"ok",
                        await other.unary_unary(_ECHO_PING_METHOD)(b"ok"),
                    )
                    await other.close()

                held = self._run_with_exception_capture(
                    start_and_cancel_watch(), loop_errors
                )
                self._run_with_exception_capture(
                    release_and_verify(held), loop_errors
                )
        finally:
            threading.excepthook = orig_excepthook

        self.assertEqual([], thread_errors)
        self.assertEqual([], loop_errors)

    def test_channel_gc_after_loop_closed(self):
        loop = asyncio.new_event_loop()
        task = None

        async def setup_channel():
            nonlocal task
            ch = aio.insecure_channel(self._target)
            await ch.channel_ready()
            task = loop.create_task(
                ch.wait_for_state_change(grpc.ChannelConnectivity.READY)
            )
            await asyncio.sleep(0)
            return ch

        ch = loop.run_until_complete(setup_channel())
        task.cancel()
        try:
            loop.run_until_complete(task)
        except asyncio.CancelledError:
            pass
        loop.close()

        # Channel.__del__ -> AioChannel.close() must not fail on a closed loop.
        del ch
        gc.collect()


if __name__ == "__main__":
    logging.basicConfig(level=logging.DEBUG)
    unittest.main(verbosity=2)

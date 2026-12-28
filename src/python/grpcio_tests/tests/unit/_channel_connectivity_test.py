# Copyright 2015 gRPC authors.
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
"""Tests of grpc._channel.Channel connectivity."""

import logging
import subprocess
import sys
import threading
import time
import unittest

import grpc

from tests.unit import thread_pool
from tests.unit.framework.common import test_constants


def _ready_in_connectivities(connectivities):
    return grpc.ChannelConnectivity.READY in connectivities


def _last_connectivity_is_not_ready(connectivities):
    return connectivities[-1] is not grpc.ChannelConnectivity.READY


class _Callback:
    def __init__(self):
        self._condition = threading.Condition()
        self._connectivities = []

    def update(self, connectivity):
        with self._condition:
            self._connectivities.append(connectivity)
            self._condition.notify()

    def connectivities(self):
        with self._condition:
            return tuple(self._connectivities)

    def block_until_connectivities_satisfy(self, predicate):
        with self._condition:
            while True:
                connectivities = tuple(self._connectivities)
                if predicate(connectivities):
                    return connectivities
                else:
                    self._condition.wait()


class ChannelConnectivityTest(unittest.TestCase):
    def test_lonely_channel_connectivity(self):
        callback = _Callback()

        channel = grpc.insecure_channel("localhost:12345")
        channel.subscribe(callback.update, try_to_connect=False)
        first_connectivities = callback.block_until_connectivities_satisfy(bool)
        channel.subscribe(callback.update, try_to_connect=True)
        second_connectivities = callback.block_until_connectivities_satisfy(
            lambda connectivities: 2 <= len(connectivities)
        )
        # Wait for a connection that will never happen.
        time.sleep(test_constants.SHORT_TIMEOUT)
        third_connectivities = callback.connectivities()
        channel.unsubscribe(callback.update)
        fourth_connectivities = callback.connectivities()
        channel.unsubscribe(callback.update)
        fifth_connectivities = callback.connectivities()

        channel.close()

        self.assertSequenceEqual(
            (grpc.ChannelConnectivity.IDLE,), first_connectivities
        )
        self.assertNotIn(grpc.ChannelConnectivity.READY, second_connectivities)
        self.assertNotIn(grpc.ChannelConnectivity.READY, third_connectivities)
        self.assertNotIn(grpc.ChannelConnectivity.READY, fourth_connectivities)
        self.assertNotIn(grpc.ChannelConnectivity.READY, fifth_connectivities)

    def test_immediately_connectable_channel_connectivity(self):
        recording_thread_pool = thread_pool.RecordingThreadPool(
            max_workers=None
        )
        server = grpc.server(
            recording_thread_pool, options=(("grpc.so_reuseport", 0),)
        )
        port = server.add_insecure_port("[::]:0")
        server.start()
        first_callback = _Callback()
        second_callback = _Callback()

        channel = grpc.insecure_channel("localhost:{}".format(port))
        channel.subscribe(first_callback.update, try_to_connect=False)
        first_connectivities = (
            first_callback.block_until_connectivities_satisfy(bool)
        )
        # Wait for a connection that will never happen because try_to_connect=True
        # has not yet been passed.
        time.sleep(test_constants.SHORT_TIMEOUT)
        second_connectivities = first_callback.connectivities()
        channel.subscribe(second_callback.update, try_to_connect=True)
        third_connectivities = (
            first_callback.block_until_connectivities_satisfy(
                lambda connectivities: 2 <= len(connectivities)
            )
        )
        fourth_connectivities = (
            second_callback.block_until_connectivities_satisfy(bool)
        )
        # Wait for a connection that will happen (or may already have happened).
        first_callback.block_until_connectivities_satisfy(
            _ready_in_connectivities
        )
        second_callback.block_until_connectivities_satisfy(
            _ready_in_connectivities
        )
        channel.close()
        server.stop(None)

        self.assertSequenceEqual(
            (grpc.ChannelConnectivity.IDLE,), first_connectivities
        )
        self.assertSequenceEqual(
            (grpc.ChannelConnectivity.IDLE,), second_connectivities
        )
        self.assertNotIn(
            grpc.ChannelConnectivity.TRANSIENT_FAILURE, third_connectivities
        )
        self.assertNotIn(
            grpc.ChannelConnectivity.SHUTDOWN, third_connectivities
        )
        self.assertNotIn(
            grpc.ChannelConnectivity.TRANSIENT_FAILURE, fourth_connectivities
        )
        self.assertNotIn(
            grpc.ChannelConnectivity.SHUTDOWN, fourth_connectivities
        )
        self.assertFalse(recording_thread_pool.was_used())

    def test_reachable_then_unreachable_channel_connectivity(self):
        recording_thread_pool = thread_pool.RecordingThreadPool(
            max_workers=None
        )
        server = grpc.server(
            recording_thread_pool, options=(("grpc.so_reuseport", 0),)
        )
        port = server.add_insecure_port("[::]:0")
        server.start()
        callback = _Callback()

        channel = grpc.insecure_channel("localhost:{}".format(port))
        channel.subscribe(callback.update, try_to_connect=True)
        callback.block_until_connectivities_satisfy(_ready_in_connectivities)
        # Now take down the server and confirm that channel readiness is repudiated.
        server.stop(None)
        callback.block_until_connectivities_satisfy(
            _last_connectivity_is_not_ready
        )
        channel.unsubscribe(callback.update)
        channel.close()
        self.assertFalse(recording_thread_pool.was_used())


# Subprocess snippets for the subscribe() -> close() exit-hang regression
# test. The hang is probabilistic (~65-90% per run on affected builds),
# so each scenario is repeated; a single clean run proves nothing.
# NOTE: no sleep is inserted between close() and exit on purpose: a sleep
# there closes the race window and suppresses the hang.
_SUBSCRIBE_CLOSE_EXIT = (
    "import grpc\n"
    "def _callback(connectivity):\n"
    "    pass\n"
    "channel = grpc.insecure_channel('localhost:1')\n"
    "channel.subscribe(_callback, try_to_connect=True)\n"
    "channel.close()\n"
    "channel.unsubscribe(_callback)\n"
)

_SUBSCRIBE_CLOSE_EXIT_NO_UNSUBSCRIBE = (
    "import grpc\n"
    "def _callback(connectivity):\n"
    "    pass\n"
    "channel = grpc.insecure_channel('localhost:1')\n"
    "channel.subscribe(_callback, try_to_connect=True)\n"
    "channel.close()\n"
)


class ChannelSubscribeCloseExitTest(unittest.TestCase):
    """Regression tests for the subscribe() -> close() shutdown hang.

    A channel that had subscribe() called on it used to hang the process
    at interpreter shutdown when closed before exit: the connectivity
    polling thread died with an uncaught ValueError ("Channel closed!")
    and Channel.__del__ never returned. The polling thread now exits
    cleanly when the channel is closed, so the process exits normally.
    """

    def _assert_clean_exit(self, code, runs, timeout=15):
        for _ in range(runs):
            process = subprocess.Popen(
                [sys.executable, "-c", code],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            try:
                _, stderr = process.communicate(timeout=timeout)
            except subprocess.TimeoutExpired:
                process.kill()
                _, stderr = process.communicate()
                self.fail(
                    "subprocess did not exit within %ss (hang):\n%s"
                    % (
                        timeout,
                        stderr.decode("utf-8", errors="replace"),
                    )
                )
            self.assertEqual(
                0,
                process.returncode,
                "subprocess exited with %s:\n%s"
                % (
                    process.returncode,
                    stderr.decode("utf-8", errors="replace"),
                ),
            )
            # The polling thread must not die with an uncaught exception.
            self.assertNotIn(b"Exception in thread", stderr)

    def test_subscribe_close_unsubscribe_exit(self):
        # subscribe -> close -> unsubscribe -> exit; ~75% hang per run
        # on affected builds, so repeat 20 times.
        self._assert_clean_exit(_SUBSCRIBE_CLOSE_EXIT, runs=20)

    def test_subscribe_close_exit_no_unsubscribe(self):
        # subscribe -> close -> exit (no unsubscribe); ~90% hang per run
        # on affected builds, so repeat 10 times.
        self._assert_clean_exit(
            _SUBSCRIBE_CLOSE_EXIT_NO_UNSUBSCRIBE, runs=10
        )


if __name__ == "__main__":
    logging.basicConfig()
    unittest.main(verbosity=2)

# Copyright 2026 The gRPC Authors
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
"""Tests that CallbackWrapper objects do not outlive their Core operations."""

import gc
import logging
import unittest

from grpc._cython import cygrpc
from grpc.experimental import aio

from tests_aio.unit._test_base import AioTestBase

_EMPTY_FLAGS = 0

_NUM_ATTEMPTS = 10


def _count_live_callback_wrappers() -> int:
    gc.collect()
    # Compares types directly, as isinstance() may access __class__ of
    # arbitrary objects (e.g. raising ReferenceError for dead weakproxies).
    return sum(
        1 for obj in gc.get_objects() if type(obj) is cygrpc.CallbackWrapper
    )


class TestCallbackWrapperLeak(AioTestBase):
    def _assert_no_callback_wrapper_leaked(self, baseline: int):
        live = _count_live_callback_wrappers()
        self.assertLessEqual(
            live, baseline, f"{live - baseline} CallbackWrapper(s) leaked"
        )

    async def test_batch_rejected_by_core(self):
        baseline = _count_live_callback_wrappers()

        server = aio.server()
        port = server.add_insecure_port("[::]:0")
        await server.start()
        async with aio.insecure_channel(f"localhost:{port}") as channel:
            await channel.channel_ready()

            # Sanity check: a serving server keeps a CallbackWrapper registered
            # in Core, waiting for the next incoming call.
            self.assertGreater(_count_live_callback_wrappers(), baseline)
        await server.stop(None)

        for _ in range(_NUM_ATTEMPTS):
            # Without an underlying `grpc_call`, Core refuses every batch
            # synchronously (`GRPC_CALL_ERROR`).
            with self.assertRaisesRegex(
                cygrpc.ExecuteBatchError, "grpc_call_start_batch"
            ):
                await cygrpc.execute_batch(
                    cygrpc.GrpcCallWrapper(),
                    (cygrpc.ReceiveInitialMetadataOperation(_EMPTY_FLAGS),),
                    self.loop,
                )

        self._assert_no_callback_wrapper_leaked(baseline)


if __name__ == "__main__":
    logging.basicConfig(level=logging.DEBUG)
    unittest.main(verbosity=2)

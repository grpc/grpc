# Copyright 2018 gRPC authors.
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

import os
import subprocess
import sys
import threading
import unittest

from grpc._cython import cygrpc

# Hermetic test environments may have no interpreter (sys.executable is None or
# empty) to run the subprocesses that some of these tests need.
_skip_without_interpreter = unittest.skipIf(
    not sys.executable, "No interpreter to run a subprocess with"
)


def _get_number_active_threads():
    return cygrpc._fork_state.active_thread_count._num_active_threads


def _run_fork_support_probe(env_value):
    env = os.environ.copy()
    if env_value is None:
        env.pop("GRPC_ENABLE_FORK_SUPPORT", None)
    else:
        env["GRPC_ENABLE_FORK_SUPPORT"] = env_value
    script = (
        "from grpc._cython import cygrpc; "
        "print(int(cygrpc.is_fork_support_enabled()), "
        "int(cygrpc._core_enable_fork_support()))"
    )
    output = subprocess.check_output(
        [sys.executable, "-c", script], env=env, text=True
    ).strip()
    py_enabled, core_enabled = output.split()
    return bool(int(py_enabled)), bool(int(core_enabled))


@unittest.skipIf(os.name == "nt", "Posix-specific tests")
class ForkPosixTester(unittest.TestCase):
    def setUp(self):
        self._saved_fork_support_flag = cygrpc._GRPC_ENABLE_FORK_SUPPORT
        cygrpc._GRPC_ENABLE_FORK_SUPPORT = True

    def testForkManagedThread(self):
        def cb():
            self.assertEqual(1, _get_number_active_threads())

        thread = cygrpc.ForkManagedThread(cb)
        thread.start()
        thread.join()
        self.assertEqual(0, _get_number_active_threads())

    def testForkManagedThreadThrowsException(self):
        def cb():
            self.assertEqual(1, _get_number_active_threads())
            raise Exception("expected exception")

        thread = cygrpc.ForkManagedThread(cb)
        thread.start()
        thread.join()
        self.assertEqual(0, _get_number_active_threads())

    @_skip_without_interpreter
    def testDefaultMatchesCore(self):
        py_enabled, core_enabled = _run_fork_support_probe(None)
        self.assertEqual(py_enabled, core_enabled)

    @_skip_without_interpreter
    def testEnvOverride(self):
        self.assertFalse(_run_fork_support_probe("0")[0])
        self.assertTrue(_run_fork_support_probe("1")[0])

    @_skip_without_interpreter
    def testImportDoesNotCacheConfigVars(self):
        env = os.environ.copy()
        env.pop("GRPC_ENABLE_FORK_SUPPORT", None)
        script = (
            "import os; "
            "from grpc._cython import cygrpc; "
            "initial = cygrpc.is_fork_support_enabled(); "
            "os.environ['GRPC_ENABLE_FORK_SUPPORT'] = '0' if initial else '1'; "
            "assert cygrpc._core_enable_fork_support() is (not initial)"
        )
        subprocess.check_call([sys.executable, "-c", script], env=env)

    def tearDown(self):
        cygrpc._GRPC_ENABLE_FORK_SUPPORT = self._saved_fork_support_flag


@unittest.skipUnless(os.name == "nt", "Windows-specific tests")
class ForkWindowsTester(unittest.TestCase):
    def testForkManagedThreadIsNoOp(self):
        def cb():
            pass

        thread = cygrpc.ForkManagedThread(cb)
        thread.start()
        thread.join()

    @_skip_without_interpreter
    def testForkSupportDisabledOnWindows(self):
        self.assertFalse(_run_fork_support_probe(None)[0])
        self.assertFalse(_run_fork_support_probe("1")[0])


if __name__ == "__main__":
    unittest.main(verbosity=2)

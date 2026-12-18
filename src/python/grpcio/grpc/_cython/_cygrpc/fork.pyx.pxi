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
import sys
import weakref

_AWAIT_THREADS_TIMEOUT_SECONDS = 5

_TRUE_VALUES = ['yes',  'Yes',  'YES', 'true', 'True', 'TRUE', '1']

# This flag enables experimental support within gRPC Python for applications
# that will fork() without exec(). When enabled, gRPC Python will attempt to
# pause all of its internally created threads before the fork syscall proceeds.
#
# For this to be successful, the application must not have multiple threads of
# its own calling into gRPC when fork is invoked. Any callbacks from gRPC
# Python-spawned threads into user code (e.g., callbacks for asynchronous RPCs)
# must  not block and should execute quickly.
#
# Defaults to C-core's compile-time fork support setting (matching
# GRPC_ENABLE_FORK_SUPPORT_DEFAULT in src/core/config/config_vars.cc) without
# calling ConfigVars::Get() at import time, so ConfigVars is not cached before
# user code sets environment variables or parses flags.
#
# This flag is not supported on Windows.
# This flag is also not supported for non-native IO manager.
_DEFAULT_ENABLE_FORK_SUPPORT = (
    '1' if _grpc_enable_fork_support_default() else '0')
_GRPC_ENABLE_FORK_SUPPORT = (
    os.environ.get('GRPC_ENABLE_FORK_SUPPORT', _DEFAULT_ENABLE_FORK_SUPPORT)
        .lower() in _TRUE_VALUES)

if sys.platform == "win32":
    _GRPC_ENABLE_FORK_SUPPORT = False

_fork_handler_failed = False

# These cdef functions are always compiled, even on Windows, to satisfy the
# declarations in fork.pxd.pxi. On Windows they are effectively unused
# because _GRPC_ENABLE_FORK_SUPPORT is forced to False.
# In simple terms, they are not run on Windows because
# we don't register them on fork.

cdef void __prefork() noexcept nogil:
    with gil:
        global _fork_handler_failed
        _fork_handler_failed = False
        with _fork_state.fork_in_progress_condition:
            _fork_state.fork_in_progress = True
        if not _fork_state.active_thread_count.await_zero_threads(
                _AWAIT_THREADS_TIMEOUT_SECONDS):
            _LOGGER.error(
                'Failed to shutdown gRPC Python threads prior to fork. '
                'Behavior after fork will be undefined.')
            _fork_handler_failed = True


cdef void __postfork_parent() noexcept nogil:
    with gil:
        with _fork_state.fork_in_progress_condition:
            _fork_state.fork_in_progress = False
            _fork_state.fork_in_progress_condition.notify_all()


cdef void __postfork_child() noexcept nogil:
    with gil:
        try:
            if _fork_handler_failed:
                return
            # Thread could be holding the fork_in_progress_condition inside of
            # block_if_fork_in_progress() when fork occurs. Reset the lock here.
            _fork_state.fork_in_progress_condition = threading.Condition()
            # A thread in return_from_user_request_generator() may hold this lock
            # when fork occurs.
            _fork_state.active_thread_count = _ActiveThreadCount()
            for state_to_reset in _fork_state.postfork_states_to_reset:
                state_to_reset.reset_postfork_child()
            _fork_state.postfork_states_to_reset = []
            _fork_state.fork_epoch += 1
            # Another thread may have held these process-wide locks at fork()
            # time. Replace them once, before the channel cleanup below can
            # take them.
            for rpc_state in tuple(_fork_state.rpc_states):
                rpc_state.reset_postfork_child()
            _observability.reset_postfork_child()
            channels = tuple(_fork_state.channels)
            for channel in channels:
                channel._postfork_child()
            with _fork_state.fork_in_progress_condition:
                _fork_state.fork_in_progress = False
            # Start background threads only after every channel is cleaned up,
            # so that they (and the callbacks they run) never see a channel or
            # lock mid-cleanup, or wait on a fork that is still in progress.
            for channel in channels:
                channel._postfork_child_start_threads()
        except:
            _LOGGER.error('Exiting child due to raised exception')
            _LOGGER.error(sys.exc_info()[0])
            os._exit(os.EX_USAGE)


def fork_handlers_and_grpc_init():
    grpc_init()
    if _GRPC_ENABLE_FORK_SUPPORT:
        with _fork_state.fork_handler_registered_lock:
            if not _fork_state.fork_handler_registered:
                if hasattr(os, 'register_at_fork'):
                    os.register_at_fork(before=__prefork,
                                        after_in_parent=__postfork_parent,
                                        after_in_child=__postfork_child)
                    _fork_state.fork_handler_registered = True


class ForkManagedThread:
    def __init__(self, target, args=()):
        if _GRPC_ENABLE_FORK_SUPPORT:
            def managed_target(*args):
                try:
                    target(*args)
                finally:
                    _fork_state.active_thread_count.decrement()
            self._thread = threading.Thread(target=_run_with_context(managed_target), args=args)
        else:
            self._thread = threading.Thread(target=_run_with_context(target), args=args)

    def setDaemon(self, daemonic):
        self._thread.daemon = daemonic

    def start(self):
        if _GRPC_ENABLE_FORK_SUPPORT:
            _fork_state.active_thread_count.increment()
        self._thread.start()

    def join(self):
        self._thread.join()


def block_if_fork_in_progress(postfork_state_to_reset=None):
    if _GRPC_ENABLE_FORK_SUPPORT:
        with _fork_state.fork_in_progress_condition:
            if not _fork_state.fork_in_progress:
                return
            if postfork_state_to_reset is not None:
                _fork_state.postfork_states_to_reset.append(postfork_state_to_reset)
            _fork_state.active_thread_count.decrement()
            _fork_state.fork_in_progress_condition.wait()
            _fork_state.active_thread_count.increment()


def enter_user_request_generator():
    if _GRPC_ENABLE_FORK_SUPPORT:
        _fork_state.active_thread_count.decrement()


def return_from_user_request_generator():
    if _GRPC_ENABLE_FORK_SUPPORT:
        _fork_state.active_thread_count.increment()
        block_if_fork_in_progress()


def get_fork_epoch():
    if _GRPC_ENABLE_FORK_SUPPORT:
        return _fork_state.fork_epoch
    return 0


def is_fork_support_enabled():
    return _GRPC_ENABLE_FORK_SUPPORT


# Exposed for tests verifying Python's default matches C-core's ConfigVars.
def _core_enable_fork_support():
    return ConfigVars.Get().EnableForkSupport()


# Tracks an open channel so that a fork child can clean it up: the child calls
# _postfork_child() on every tracked channel, and then
# _postfork_child_start_threads() on each once all of them are cleaned up.
def fork_register_channel(channel_state):
    if _GRPC_ENABLE_FORK_SUPPORT:
        _fork_state.channels.add(channel_state)


def fork_unregister_channel(channel_state):
    if _GRPC_ENABLE_FORK_SUPPORT:
        _fork_state.channels.discard(channel_state)


# Tracks an RPC so that a fork child calls its reset_postfork_child() before
# cleaning up any channel.
def fork_register_rpc_state(rpc_state):
    if _GRPC_ENABLE_FORK_SUPPORT:
        _fork_state.rpc_states.add(rpc_state)


class _ActiveThreadCount:
    def __init__(self):
        self._num_active_threads = 0
        self._condition = threading.Condition()

    def increment(self):
        with self._condition:
            self._num_active_threads += 1

    def decrement(self):
        with self._condition:
            self._num_active_threads -= 1
            if self._num_active_threads == 0:
                self._condition.notify_all()

    def await_zero_threads(self, timeout_secs):
        end_time = time.time() + timeout_secs
        wait_time = timeout_secs
        with self._condition:
            while True:
                if self._num_active_threads > 0:
                    self._condition.wait(wait_time)
                if self._num_active_threads == 0:
                    return True
                # Thread count may have increased before this re-obtains the
                # lock after a notify(). Wait again until timeout_secs has
                # elapsed.
                wait_time = end_time - time.time()
                if wait_time <= 0:
                    return False


class _ForkState:
    def __init__(self):
        self.fork_in_progress_condition = threading.Condition()
        self.fork_in_progress = False
        self.postfork_states_to_reset = []
        self.fork_handler_registered_lock = threading.Lock()
        self.fork_handler_registered = False
        self.active_thread_count = _ActiveThreadCount()
        self.fork_epoch = 0
        # Weak, so that tracking doesn't keep anything alive: an unclosed
        # channel must still be closed when garbage collected.
        self.channels = weakref.WeakSet()
        self.rpc_states = weakref.WeakSet()


_fork_state = _ForkState()

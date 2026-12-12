# Copyright 2019 gRPC authors.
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

import enum
import sys

cdef str _GRPC_ASYNCIO_ENGINE = os.environ.get('GRPC_ASYNCIO_ENGINE', 'poller').upper()
cdef _AioState _global_aio_state = _AioState()


class AsyncIOEngine(enum.Enum):
    # NOTE(lidiz) the support for custom_io_manager is removed in favor of the
    # EventEngine project, which will be the only IO platform in Core.
    CUSTOM_IO_MANAGER = 'custom_io_manager'
    POLLER = 'poller'


cdef _default_asyncio_engine():
    return AsyncIOEngine.POLLER


cdef grpc_completion_queue *global_completion_queue() except NULL:
    cdef BaseCompletionQueue cq = _global_aio_state.cq
    if cq is None:
        raise RuntimeError('gRPC AsyncIO is not initialized: unbalanced '
                           'init_grpc_aio()/shutdown_grpc_aio() calls?')
    return cq.c_ptr()


cdef class _AioState:

    def __cinit__(self):
        self.lock = threading.RLock()
        self.refcount = 0
        self.engine = None
        self.cq = None


cdef _initialize_poller():
    # Initializes gRPC Core, must be called before other Core API
    grpc_init()

    # Creates the only completion queue
    _global_aio_state.cq = PollerCompletionQueue()


cdef _actual_aio_initialization():
    # Picks the engine for gRPC AsyncIO Stack
    _global_aio_state.engine = AsyncIOEngine.__members__.get(
        _GRPC_ASYNCIO_ENGINE,
        _default_asyncio_engine(),
    )

    # Initializes the process-level state accordingly
    if _global_aio_state.engine is AsyncIOEngine.POLLER:
        _initialize_poller()
    else:
        raise ValueError('Unsupported engine type [%s]' % _global_aio_state.engine)


def _grpc_shutdown_wrapper(_):
    """A thin Python wrapper of Core's shutdown function.

    Define functions are not allowed in "cdef" functions, and Cython complains
    about a simple lambda with a C function.
    """
    grpc_shutdown()


cdef _actual_aio_shutdown(object engine, BaseCompletionQueue cq):
    if engine is AsyncIOEngine.POLLER:
        try:
            (<PollerCompletionQueue>cq).shutdown()
        finally:
            # Core's init count must stay balanced whatever happened above
            grpc_shutdown()
    else:
        raise ValueError('Unsupported engine type [%s]' % engine)


cdef _initialize_per_loop():
    cdef object loop = get_working_loop()
    if _global_aio_state.engine is AsyncIOEngine.POLLER:
        _global_aio_state.cq.bind_loop(loop)


cpdef init_grpc_aio():
    """Initializes the gRPC AsyncIO module.

    Expected to be invoked on critical class constructors.
    E.g., AioChannel, AioServer.
    """
    # NOTE: Do not add _LOGGER.debug in any of the functions below while holding
    # the lock as it leads to deadlocks.
    # See issue https://github.com/grpc/grpc/issues/43421
    with _global_aio_state.lock:
        _global_aio_state.refcount += 1
        if _global_aio_state.refcount == 1:
            _actual_aio_initialization()
        _initialize_per_loop()


cpdef shutdown_grpc_aio():
    """Shuts down the gRPC AsyncIO module.

    Expected to be invoked on critical class destructors.
    E.g., AioChannel, AioServer.
    """
    cdef BaseCompletionQueue cq = None
    cdef object engine = None
    # NOTE: Do not add _LOGGER.debug in any of the functions below while holding
    # the lock as it leads to deadlocks.
    # See issue https://github.com/grpc/grpc/issues/43421
    with _global_aio_state.lock:
        assert _global_aio_state.refcount > 0
        _global_aio_state.refcount -= 1

        # Only call the shutdown when refcount down to 0.
        # Note that we expose `init_grpc_aio` which, will result in an incorrect
        # positive refcount when called manually.
        # Before the finalization check was added, init_grpc_aio's
        # side-effect was sometimes misused to avoid deadlock on finalization.
        # a positive refcount when called manually. See #22365, #38679, #33342.
        # TODO(sergiitk): consider deprecating init_grpc_aio from public APIs.
        if not _global_aio_state.refcount:
            # Do not manually shutdown when python interpreter already being
            # finalized (cleaning up resources, destroying objects, preparing
            # for program exit, etc). Context:
            # 1. Some of the resources we'll try to access may already be
            #    freed, and the order is not deterministic.
            #    Examples: #38679, #33342, #36655.
            # 2. PollerCompletionQueue.shutdown() will try to wait on its poller
            #    thread to finish gracefully. Since Python 3.14, joining non-daemon
            #    threads during finalization results in PythonFinalizationError.
            #    Details in https://github.com/python/cpython/pull/130402.
            #
            # Why `sys is None` check:
            # Python interpreter in some cases unloads top-level symbols (sys,
            # _LOGGER), earlier than AioChannel.__dealloc__ triggers shutdown.
            # If sys is unloaded, we assume the interpreter is finalizing, otherwise
            # we check sys.is_finalizing().
            if sys is None or sys.is_finalizing():
                return

            # detach this generation under the lock and tear it down outside
            # of it. A concurrent init_grpc_aio() then starts a fresh generation
            # right away instead of blocking behind the teardown
            cq = _global_aio_state.cq
            engine = _global_aio_state.engine
            _global_aio_state.cq = None

    if cq is not None:
        _actual_aio_shutdown(engine, cq)

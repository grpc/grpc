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


import inspect
import traceback
import functools
import weakref


cdef int _EMPTY_FLAG = 0
cdef str _RPC_FINISHED_DETAILS = 'RPC already finished.'
cdef str _SERVER_STOPPED_DETAILS = 'Server already stopped.'
cdef str _COMPRESSION_TOO_LATE_DETAILS = 'Compression setting must be specified before sending initial metadata'
cdef str _METADATA_ALREADY_SENT_DETAILS = 'Send initial metadata failed: already sent'
cdef int _SYNC_CALLBACK_POOL_MAX_WORKERS = 10
# How long server shutdown waits for cancelled RPC tasks to unwind (their
# `finally:` blocks and sync callbacks) after Core has shut down.
_RPC_TASKS_UNWIND_TIMEOUT_S = 1.0

cdef _augment_metadata(tuple metadata, object compression):
    if compression is None:
        return metadata
    else:
        return ((
            GRPC_COMPRESSION_REQUEST_ALGORITHM_MD_KEY,
            _COMPRESSION_METADATA_STRING_MAPPING[compression]
        ),) + metadata


cdef class _HandlerCallDetails:
    def __cinit__(self, str method, tuple invocation_metadata):
        self.method = method
        self.invocation_metadata = invocation_metadata


class _ServerStoppedError(BaseError):
    """Raised if the server is stopped."""


cdef class RPCState:

    def __cinit__(self, AioServer server):
        init_grpc_aio()
        self.call = NULL
        self.server = server
        grpc_metadata_array_init(&self.request_metadata)
        grpc_call_details_init(&self.details)
        self.client_closed = False
        self.abort_exception = None
        self.metadata_sent = False
        self.status_sent = False
        self.status_code = StatusCode.ok
        self.py_status_code = None
        self.status_details = ''
        self.trailing_metadata = _IMMUTABLE_EMPTY_METADATA
        self.compression_algorithm = None
        self.disable_next_compression = False
        self.callbacks = []

    cdef bytes method(self):
        return _slice_bytes(self.details.method)

    cdef tuple invocation_metadata(self):
        return _metadata(&self.request_metadata)

    cdef void raise_for_termination(self) except *:
        """Raise exceptions if RPC is not running.

        Server method handlers may suppress the abort exception. We need to halt
        the RPC execution in that case. This function needs to be called after
        running application code.

        Also, the server may stop unexpected. We need to check before calling
        into Core functions, otherwise, segfault.
        """
        if self.abort_exception is not None:
            raise self.abort_exception
        if self.status_sent:
            raise UsageError(_RPC_FINISHED_DETAILS)
        if self.server._status == AIO_SERVER_STATUS_STOPPED:
            raise _ServerStoppedError(_SERVER_STOPPED_DETAILS)

    cdef int get_write_flag(self):
        if self.disable_next_compression:
            self.disable_next_compression = False
            return WriteFlag.no_compress
        else:
            return _EMPTY_FLAG

    cdef Operation create_send_initial_metadata_op_if_not_sent(self):
        cdef SendInitialMetadataOperation op
        if self.metadata_sent:
            return None
        else:
            op = SendInitialMetadataOperation(
                _augment_metadata(_IMMUTABLE_EMPTY_METADATA, self.compression_algorithm),
                _EMPTY_FLAG
            )
            return op

    def __dealloc__(self):
        """Cleans the Core objects.

        This is the only place where the Core call is unref'ed. The unref
        completes the server call tracer (per-RPC metrics and the trace
        span), so the call is released first.

        The release happens when this object is freed, not at a fixed point
        of the RPC. Normally that is right when the RPC ends. Anything that
        keeps the servicer context alive longer (an async handler storing it,
        or a retained traceback of a handler error) delays the unref and the
        tracer completion with it.
        """
        cdef grpc_call* call = self.call
        self.call = NULL
        with nogil:
            if call != NULL:
                grpc_call_unref(call)
            grpc_call_details_destroy(&self.details)
            grpc_metadata_array_destroy(&self.request_metadata)
        shutdown_grpc_aio()


cdef class _ServicerContext:

    def __cinit__(self,
                  RPCState rpc_state,
                  object request_deserializer,
                  object response_serializer,
                  object loop):
        self._rpc_state = rpc_state
        self._request_deserializer = request_deserializer
        self._response_serializer = response_serializer
        self._loop = loop

    async def read(self):
        cdef bytes raw_message
        self._rpc_state.raise_for_termination()

        raw_message = await _receive_message(self._rpc_state, self._loop)
        self._rpc_state.raise_for_termination()

        if raw_message is None:
            return EOF
        else:
            return deserialize(self._request_deserializer,
                            raw_message)

    async def write(self, object message):
        self._rpc_state.raise_for_termination()

        serialized_message = serialize(self._response_serializer, message)
        send_initial_metadata_op = (
            self._rpc_state.create_send_initial_metadata_op_if_not_sent()
        )
        write_flag = self._rpc_state.get_write_flag()
        self._rpc_state.metadata_sent = True

        await _send_message(self._rpc_state,
                            serialized_message,
                            send_initial_metadata_op,
                            write_flag,
                            self._loop)

    async def send_initial_metadata(self, object metadata):
        self._rpc_state.raise_for_termination()

        if self._rpc_state.metadata_sent:
            raise UsageError(_METADATA_ALREADY_SENT_DETAILS)
        else:
            augmented_metadata = _augment_metadata(
                tuple(metadata), self._rpc_state.compression_algorithm
            )
            self._rpc_state.metadata_sent = True
            try:
                await _send_initial_metadata(
                    self._rpc_state,
                    augmented_metadata,
                    _EMPTY_FLAG,
                    self._loop
                )
            except ExecuteBatchError:
                # an ExecuteBatchError may happen after Core accepted
                # the SendInitialMetadataOperation.
                raise
            except Exception:
                # The batch did not reach Core. A later attempt is still ok.
                self._rpc_state.metadata_sent = False
                raise

    async def abort(self,
              object code,
              str details='',
              tuple trailing_metadata=_IMMUTABLE_EMPTY_METADATA):
        if self._rpc_state.abort_exception is not None:
            raise UsageError('Abort already called!')
        elif self._rpc_state.status_sent or self._rpc_state.client_closed:
            # The final status already went out (the handler returned, or the
            # RPC was aborted or cancelled). A late abort must not start another
            # batch on the finished call.
            raise UsageError(_RPC_FINISHED_DETAILS)
        else:
            # Keeps track of the exception object. After abort happen, the RPC
            # should stop execution. However, if users decided to suppress it, it
            # could lead to undefined behavior.
            abort_exception = AbortError('Locally aborted.')
            self._rpc_state.abort_exception = abort_exception

            if trailing_metadata == _IMMUTABLE_EMPTY_METADATA and self._rpc_state.trailing_metadata:
                trailing_metadata = self._rpc_state.trailing_metadata
            else:
                raise_if_not_valid_trailing_metadata(trailing_metadata)
                self._rpc_state.trailing_metadata = trailing_metadata

            if details == '' and self._rpc_state.status_details:
                details = self._rpc_state.status_details
            else:
                self._rpc_state.status_details = details

            actual_code = get_status_code(code)
            self._rpc_state.py_status_code = code
            self._rpc_state.status_code = actual_code

            self._rpc_state.status_sent = True
            await _send_error_status_from_server(
                self._rpc_state,
                actual_code,
                details,
                trailing_metadata,
                self._rpc_state.create_send_initial_metadata_op_if_not_sent(),
                self._loop
            )

            raise abort_exception

    async def abort_with_status(self, object status):
        await self.abort(status.code, status.details, status.trailing_metadata)

    def set_trailing_metadata(self, object metadata):
        raise_if_not_valid_trailing_metadata(metadata)
        self._rpc_state.trailing_metadata = tuple(metadata)

    def trailing_metadata(self):
        return self._rpc_state.trailing_metadata

    def invocation_metadata(self):
        return self._rpc_state.invocation_metadata()

    def set_code(self, object code):
        self._rpc_state.status_code = get_status_code(code)
        self._rpc_state.py_status_code = code

    def code(self):
        return self._rpc_state.py_status_code

    def set_details(self, str details):
        self._rpc_state.status_details = details

    def details(self):
        return self._rpc_state.status_details

    def set_compression(self, object compression):
        if self._rpc_state.metadata_sent:
            raise RuntimeError(_COMPRESSION_TOO_LATE_DETAILS)
        else:
            self._rpc_state.compression_algorithm = compression

    def disable_next_message_compression(self):
        self._rpc_state.disable_next_compression = True

    def peer(self):
        cdef char *c_peer = NULL
        if self._rpc_state.call == NULL:
            # A fresh RPCState has a NULL call until the RPC is
            # actually started. Passing NULL to grpc_call_get_peer
            # dereferences it in core and crashes the process
            # (SIGSEGV). Refuse instead, mirroring the is_valid guard
            # the sync Call.cancel() and Call._start_batch() use for
            # an invalid call (sync Call.peer() itself has no guard).
            raise ValueError(
                "peer() called on a ServicerContext with no active RPC")
        c_peer = grpc_call_get_peer(self._rpc_state.call)
        peer = (<bytes>c_peer).decode('utf-8', 'replace')
        gpr_free(c_peer)
        return peer

    def peer_identities(self):
        cdef Call query_call = Call()
        query_call.c_call = self._rpc_state.call
        identities = peer_identities(query_call)
        query_call.c_call = NULL
        return identities

    def peer_identity_key(self):
        cdef Call query_call = Call()
        query_call.c_call = self._rpc_state.call
        identity_key = peer_identity_key(query_call)
        query_call.c_call = NULL
        if identity_key:
            return identity_key.decode('utf-8', 'replace')
        else:
            return None

    def auth_context(self):
        cdef Call query_call = Call()
        query_call.c_call = self._rpc_state.call
        bytes_ctx = auth_context(query_call)
        query_call.c_call = NULL
        if bytes_ctx:
            ctx = {}
            for key in bytes_ctx:
                ctx[key.decode('utf-8', 'replace')] = bytes_ctx[key]
            return ctx
        else:
            return {}

    def time_remaining(self):
        if self._rpc_state.details.deadline.seconds == _GPR_INF_FUTURE.seconds:
            return None
        else:
            return max(_time_from_timespec(self._rpc_state.details.deadline) - time.time(), 0)

    def add_done_callback(self, callback):
        if self._rpc_state.callbacks is None:
            # The RPC already finished and its callbacks have run. Keeping
            # this one would tie `RPCState` and the context into a cycle.
            return
        cb = functools.partial(callback, self)
        self._rpc_state.callbacks.append(cb)

    def done(self):
        return self._rpc_state.status_sent

    def cancelled(self):
        return self._rpc_state.status_code == StatusCode.cancelled


cdef class _SyncServicerContext:
    """Sync servicer context for sync handler compatibility.

    Created on the loop's owning thread. Its methods run on the handler's
    threads. The setters only record their calls, postponing real execution
    until the loop's owning thread takes over.
    """

    def __cinit__(self,
                  _ServicerContext context):
        self._context_ref = weakref.ref(context)
        self._state_lock = threading.Lock()
        self._callbacks = []
        self._setters = []
        self._pending_setter_batches = []
        self._metadata_sent = False
        self._loop = context._loop

    def abort(self,
              object code,
              str details='',
              tuple trailing_metadata=_IMMUTABLE_EMPTY_METADATA):
        with self._state_lock:
            if self._is_finished_locked():
                raise UsageError(_RPC_FINISHED_DETAILS)
        # Raises an AbortError
        _run_coro_threadsafe_and_wait(
            _abort_after_settings(self, code, details, trailing_metadata),
            self._loop)

    def send_initial_metadata(self, object metadata):
        with self._state_lock:
            if self._is_finished_locked():
                raise UsageError(_RPC_FINISHED_DETAILS)
            if self._metadata_sent:
                raise UsageError(_METADATA_ALREADY_SENT_DETAILS)
            self._metadata_sent = True
        _run_coro_threadsafe_and_wait(
            _send_initial_metadata_after_settings(self, metadata),
            self._loop)

    def set_trailing_metadata(self, object metadata):
        raise_if_not_valid_trailing_metadata(metadata)
        self._record_setting(
            _ServicerContext.set_trailing_metadata, (tuple(metadata),)
        )

    def invocation_metadata(self):
        return self._attached().invocation_metadata()

    def set_code(self, object code):
        # Convert on the worker thread so that an error raised while reading
        # `code.value` surfaces in the handler. Unknown codes do not raise:
        # `get_status_code()` maps them to `StatusCode.unknown`.
        get_status_code(code)
        self._record_setting(_ServicerContext.set_code, (code,))

    def set_details(self, str details):
        self._record_setting(_ServicerContext.set_details, (details,))

    def set_compression(self, object compression):
        with self._state_lock:
            if self._is_finished_locked() or self._metadata_sent:
                raise RuntimeError(_COMPRESSION_TOO_LATE_DETAILS)
            self._setters.append(
                (_ServicerContext.set_compression, (compression,))
            )

    def disable_next_message_compression(self):
        self._record_setting(
            _ServicerContext.disable_next_message_compression, ()
        )

    cdef _ServicerContext _attached(self):
        cdef _ServicerContext context = self._context_ref()
        if context is None:
            raise UsageError(_RPC_FINISHED_DETAILS)
        return context

    cdef bint _is_finished_locked(self):
        # Caller must hold the state lock. The callbacks list is replaced with
        # `None` once the RPC is finished.
        return self._callbacks is None

    cdef _record_setting(self, object setter, tuple args):
        # Runs on a worker thread. `setter` is a function of `_ServicerContext`,
        # not a method bound to the context of this RPC. This prevents keeping
        # `RPCState` alive on free-threading builds.
        with self._state_lock:
            if self._is_finished_locked():
                return
            self._setters.append((setter, args))

    cdef list _take_callbacks(self):
        # Runs on the loop owning thread. Hands over the registered callbacks
        # and marks the RPC finished: later callbacks and settings are no
        # longer accepted.
        with self._state_lock:
            callbacks = self._callbacks
            self._callbacks = None
        return callbacks

    def add_callback(self, object callback):
        # Runs on a worker thread
        with self._state_lock:
            if self._is_finished_locked():
                # The RPC already finished
                return False
            self._callbacks.append(callback)
            return True

    cdef list _take_settings(self):
        # Runs on a worker thread, when the handler has yielded a response.
        with self._state_lock:
            self._metadata_sent = True
            if self._setters:
                batch = [self._setters]
                self._setters = []
                self._pending_setter_batches.append(batch)
            else:
                batch = []
        return batch

    cdef _apply_settings(self, list batch=None):
        # Runs on the loop owning thread.
        cdef list setters = []
        with self._state_lock:
            if batch is not None:
                if batch:
                    setters = batch[0]
                    try:
                        self._pending_setter_batches.remove(batch)
                    except ValueError:
                        pass
                    batch.clear()
            else:
                for pending in self._pending_setter_batches:
                    if pending:
                        setters.extend(pending[0])
                        pending.clear()
                self._pending_setter_batches = []
                if self._setters:
                    setters.extend(self._setters)
                    self._setters = []
        if not setters:
            return
        context = self._attached()
        for func, args in setters:
            try:
                func(context, *args)
            except Exception:  # pylint: disable=broad-except
                _LOGGER.exception('Error in sync-stack setters')

    def peer(self):
        return self._attached().peer()

    def peer_identities(self):
        return self._attached().peer_identities()

    def peer_identity_key(self):
        return self._attached().peer_identity_key()

    def auth_context(self):
        return self._attached().auth_context()

    def time_remaining(self):
        return self._attached().time_remaining()


cdef class _SyncResponsesWithSettings:
    def __cinit__(
        self,
        object handler,
        object request,
        _SyncServicerContext sync_servicer_context,
    ):
        self._handler = handler
        self._request = request
        self._iterator = None
        self._sync_servicer_context = sync_servicer_context
        self._context = None

    def __iter__(self):
        # Runs on a worker thread, which calls the handler and starts to
        # iterate its responses. They never get to the loop owning thread.
        # Keeps the RPC until the handler is done with its responses.
        try:
            self._context = self._sync_servicer_context._attached()
            self._iterator = iter(
                self._handler(self._request, self._sync_servicer_context)
            )
        except BaseException:
            self._context = None
            raise
        finally:
            self._handler = None
            self._request = None
        return self

    def __next__(self):
        try:
            response = next(self._iterator)
        except BaseException:
            # The handler is done: it has returned, or raised
            self._context = None
            raise
        return self._sync_servicer_context._take_settings(), response

    def close(self):
        try:
            close = getattr(self._iterator, 'close', None)
            if close is not None:
                close()
        finally:
            self._context = None


# this free function exists to prevent exposing new coroutine to the users as a
# part of `_SyncServicerContext` API
async def _abort_after_settings(_SyncServicerContext sync_context,
                                object code,
                                str details,
                                tuple trailing_metadata):
    with sync_context._state_lock:
        if sync_context._is_finished_locked():
            raise UsageError(_RPC_FINISHED_DETAILS)
    sync_context._apply_settings()
    await sync_context._attached().abort(code, details, trailing_metadata)


# this free function exists to prevent exposing new coroutine to the users as a
# part of `_SyncServicerContext` API
async def _send_initial_metadata_after_settings(
        _SyncServicerContext sync_context, object metadata):
    with sync_context._state_lock:
        if sync_context._is_finished_locked():
            raise UsageError(_RPC_FINISHED_DETAILS)
    sync_context._apply_settings()
    cdef _ServicerContext context = sync_context._attached()
    try:
        await context.send_initial_metadata(metadata)
    finally:
        if not context._rpc_state.metadata_sent:
            with sync_context._state_lock:
                sync_context._metadata_sent = False


async def _run_interceptor(object interceptors, object query_handler,
                           object handler_call_details):
    interceptor = next(interceptors, None)
    if interceptor:
        continuation = functools.partial(_run_interceptor, interceptors,
                                         query_handler)
        return await interceptor.intercept_service(continuation, handler_call_details)
    else:
        return query_handler(handler_call_details)


def _is_async_handler(object handler):
    """Inspect if a method handler is async or sync."""
    return inspect.isawaitable(handler) or inspect.iscoroutinefunction(handler) or inspect.isasyncgenfunction(handler)


cdef class _MethodResolver:
    def __cinit__(self, list generic_handlers, dict registered_method_handlers):
        self._generic_handlers = generic_handlers
        self._registered_method_handlers = registered_method_handlers

    cpdef resolve_handler(self, _HandlerCallDetails handler_call_details):
        # Check registered handlers first
        method_handler = self._registered_method_handlers.get(
            handler_call_details.method, None
        )
        if method_handler is not None:
            return method_handler

        # Fall back to generic handlers
        for generic_handler in self._generic_handlers:
            method_handler = generic_handler.service(handler_call_details)
            if method_handler is not None:
                return method_handler
        return None


async def _find_method_handler(str method, tuple metadata,
                               object method_resolver,
                               tuple interceptors):
    def query_handlers(handler_call_details):
        return method_resolver.resolve_handler(handler_call_details)

    cdef _HandlerCallDetails handler_call_details = _HandlerCallDetails(method,
                                                                        metadata)
    # interceptor
    if interceptors:
        return await _run_interceptor(iter(interceptors), query_handlers,
                                      handler_call_details)
    else:
        return query_handlers(handler_call_details)


def _call_sync_handler(object handler,
                       object request,
                       _SyncServicerContext sync_servicer_context):
    # Runs on a worker thread.
    cdef _ServicerContext context = sync_servicer_context._attached()
    try:
        return handler(request, sync_servicer_context)
    finally:
        context = None


def _invoke_sync_callbacks(list callbacks):
    # Runs on a thread of the callback pool.
    for callback in callbacks:
        try:
            callback()
        except Exception:  # pylint: disable=broad-except
            _LOGGER.exception('Error in sync-stack callback')


async def _finish_handler_with_unary_response(RPCState rpc_state,
                                              object unary_handler,
                                              object request,
                                              _ServicerContext servicer_context,
                                              object response_serializer,
                                              object loop):
    """Finishes server method handler with a single response.

    This function executes the application handler, and handles response
    sending, as well as errors. It is shared between unary-unary and
    stream-unary handlers.
    """
    # Executes application logic
    cdef object response_message
    cdef _SyncServicerContext sync_servicer_context
    install_context_from_request_call_event_aio(rpc_state)

    if _is_async_handler(unary_handler):
        # Run async method handlers in this coroutine
        response_message = await unary_handler(
            request,
            servicer_context,
        )
    else:
        # Run sync method handlers in the thread pool
        sync_servicer_context = _SyncServicerContext(servicer_context)
        try:
            response_message = await loop.run_in_executor(
                rpc_state.server.thread_pool(),
                _call_sync_handler,
                unary_handler,
                request,
                sync_servicer_context,
            )
        finally:
            callbacks = sync_servicer_context._take_callbacks()
            sync_servicer_context._apply_settings()
            await rpc_state.server.run_sync_callbacks(callbacks)

    # Raises exception if aborted
    rpc_state.raise_for_termination()

    # Serializes the response message
    cdef bytes response_raw
    if rpc_state.status_code == StatusCode.ok:
        response_raw = serialize(
            response_serializer,
            response_message,
        )
    else:
        # Discards the response message if the status code is non-OK.
        response_raw = b''

    # Assembles the batch operations
    cdef tuple finish_ops
    finish_ops = (
        SendMessageOperation(response_raw, rpc_state.get_write_flag()),
        SendStatusFromServerOperation(
            rpc_state.trailing_metadata,
            rpc_state.status_code,
            rpc_state.status_details,
            _EMPTY_FLAGS,
        ),
    )
    if not rpc_state.metadata_sent:
        finish_ops = prepend_send_initial_metadata_op(
            finish_ops,
            None)
    rpc_state.metadata_sent = True
    rpc_state.status_sent = True
    await execute_batch(rpc_state, finish_ops, loop)
    uninstall_context()


async def _send_stream_responses(RPCState rpc_state,
                                 _ServicerContext servicer_context,
                                 object async_response_generator,
                                 _SyncServicerContext sync_servicer_context):
    # Consumes messages from the generator
    try:
        async for item in async_response_generator:
            if sync_servicer_context is None:
                response_message = item
            else:
                settings, response_message = item
                sync_servicer_context._apply_settings(settings)
            # Raises exception if aborted
            rpc_state.raise_for_termination()

            await servicer_context.write(response_message)
    finally:
        # Close the generator now. An aborted or cancelled RPC releases
        # the thread pool worker and the generator immediately
        try:
            await async_response_generator.aclose()
        except Exception:  # pylint: disable=broad-except
            _LOGGER.exception('Error closing the response generator')


async def _finish_handler_with_stream_responses(RPCState rpc_state,
                                                object stream_handler,
                                                object request,
                                                _ServicerContext servicer_context,
                                                object loop):
    """Finishes server method handler with multiple responses.

    This function executes the application handler, and handles response
    sending, as well as errors. It is shared between unary-stream and
    stream-stream handlers.
    """
    cdef object async_response_generator
    cdef _SyncServicerContext sync_servicer_context
    install_context_from_request_call_event_aio(rpc_state)

    if inspect.iscoroutinefunction(stream_handler):
        # Case 1: Coroutine async handler - using reader-writer API
        # The handler uses reader / writer API, returns None.
        await stream_handler(
            request,
            servicer_context,
        )
    elif inspect.isasyncgenfunction(stream_handler):
        # Case 2: Async handler - async generator
        # The handler uses async generator API
        async_response_generator = stream_handler(
            request,
            servicer_context,
        )
        await _send_stream_responses(
            rpc_state, servicer_context, async_response_generator, None
        )
    else:
        # Case 3: Sync handler - normal generator
        # NOTE(lidiz) Streaming handler in sync stack is either a generator
        # function or a function that returns a generator. Either way a worker
        # thread calls it, iterates its responses and closes them.
        sync_servicer_context = _SyncServicerContext(servicer_context)
        try:
            async_response_generator = generator_to_async_generator(
                _SyncResponsesWithSettings(
                    stream_handler, request, sync_servicer_context
                ),
                loop,
                rpc_state.server.thread_pool()
            )
            await _send_stream_responses(
                rpc_state,
                servicer_context,
                async_response_generator,
                sync_servicer_context,
            )
        finally:
            callbacks = sync_servicer_context._take_callbacks()
            sync_servicer_context._apply_settings()
            await rpc_state.server.run_sync_callbacks(callbacks)

    # Raises exception if aborted
    rpc_state.raise_for_termination()

    # Sends the final status of this RPC
    cdef SendStatusFromServerOperation op = SendStatusFromServerOperation(
        rpc_state.trailing_metadata,
        rpc_state.status_code,
        rpc_state.status_details,
        _EMPTY_FLAGS,
    )

    cdef tuple finish_ops = (op,)
    if not rpc_state.metadata_sent:
        finish_ops = prepend_send_initial_metadata_op(
            finish_ops,
            None
        )
    rpc_state.metadata_sent = True
    rpc_state.status_sent = True
    await execute_batch(rpc_state, finish_ops, loop)
    uninstall_context()


async def _handle_unary_unary_rpc(object method_handler,
                                  RPCState rpc_state,
                                  object loop):
    # Receives request message
    cdef bytes request_raw = await _receive_message(rpc_state, loop)
    if request_raw is None:
        # The RPC was cancelled immediately after start on client side.
        return

    # Deserializes the request message
    cdef object request_message = deserialize(
        method_handler.request_deserializer,
        request_raw,
    )

    # Creates a dedicated ServicerContext
    cdef _ServicerContext servicer_context = _ServicerContext(
        rpc_state,
        None,
        None,
        loop,
    )

    # Finishes the application handler
    await _finish_handler_with_unary_response(
        rpc_state,
        method_handler.unary_unary,
        request_message,
        servicer_context,
        method_handler.response_serializer,
        loop
    )


async def _handle_unary_stream_rpc(object method_handler,
                                   RPCState rpc_state,
                                   object loop):
    # Receives request message
    cdef bytes request_raw = await _receive_message(rpc_state, loop)
    if request_raw is None:
        return

    # Deserializes the request message
    cdef object request_message = deserialize(
        method_handler.request_deserializer,
        request_raw,
    )

    # Creates a dedicated ServicerContext
    cdef _ServicerContext servicer_context = _ServicerContext(
        rpc_state,
        method_handler.request_deserializer,
        method_handler.response_serializer,
        loop,
    )

    # Finishes the application handler
    await _finish_handler_with_stream_responses(
        rpc_state,
        method_handler.unary_stream,
        request_message,
        servicer_context,
        loop,
    )


async def _receive_messages(_ServicerContext servicer_context):
    """An async generator that receives messages."""
    cdef object message
    while True:
        message = await servicer_context.read()
        if message is not EOF:
            yield message
        else:
            break

cdef class _MessageReceiver:
    """Bridge between the async generator API and the reader-writer API."""

    def __cinit__(self, _ServicerContext servicer_context):
        self._servicer_context = servicer_context
        self._agen = None


    def __aiter__(self):
        # Prevents never awaited warning if application never used the async generator
        if self._agen is None:
            self._agen = _receive_messages(self._servicer_context)
        return self._agen

    async def __anext__(self):
        return await self.__aiter__().__anext__()


cdef class _WeakMessageReceiver:
    def __cinit__(self, _ServicerContext servicer_context):
        self._context_ref = weakref.ref(servicer_context)

    async def __anext__(self):
        cdef _ServicerContext context = self._context_ref()
        if context is None:
            return EOF
        return await context.read()


async def _handle_stream_unary_rpc(object method_handler,
                                   RPCState rpc_state,
                                   object loop):
    # Creates a dedicated ServicerContext
    cdef _ServicerContext servicer_context = _ServicerContext(
        rpc_state,
        method_handler.request_deserializer,
        None,
        loop,
    )

    # Prepares the request generator
    cdef object request_iterator
    if _is_async_handler(method_handler.stream_unary):
        request_iterator = _MessageReceiver(servicer_context)
    else:
        request_iterator = async_generator_to_generator(
            _WeakMessageReceiver(servicer_context),
            loop,
        )

    # Finishes the application handler
    await _finish_handler_with_unary_response(
        rpc_state,
        method_handler.stream_unary,
        request_iterator,
        servicer_context,
        method_handler.response_serializer,
        loop
    )


async def _handle_stream_stream_rpc(object method_handler,
                                    RPCState rpc_state,
                                    object loop):
    # Creates a dedicated ServicerContext
    cdef _ServicerContext servicer_context = _ServicerContext(
        rpc_state,
        method_handler.request_deserializer,
        method_handler.response_serializer,
        loop,
    )

    # Prepares the request generator
    cdef object request_iterator
    if _is_async_handler(method_handler.stream_stream):
        request_iterator = _MessageReceiver(servicer_context)
    else:
        request_iterator = async_generator_to_generator(
            _WeakMessageReceiver(servicer_context),
            loop,
        )

    # Finishes the application handler
    await _finish_handler_with_stream_responses(
        rpc_state,
        method_handler.stream_stream,
        request_iterator,
        servicer_context,
        loop,
    )


async def _handle_exceptions(RPCState rpc_state,
                             object rpc_coro,
                             object loop,
                             str method_name):
    try:
        try:
            await rpc_coro
        except AbortError as e:
            # Caught AbortError check if it is the same one
            assert rpc_state.abort_exception is e, 'Abort error has been replaced!'
            return
        else:
            # Check if the abort exception got suppressed
            if rpc_state.abort_exception is not None:
                _LOGGER.error(
                    'Abort error unexpectedly suppressed: %s',
                    traceback.format_exception(rpc_state.abort_exception)
                )
    except (KeyboardInterrupt, SystemExit):
        raise
    except asyncio.CancelledError:
        _LOGGER.debug('RPC cancelled for servicer method [%s]', method_name)
    except _ServerStoppedError:
        _LOGGER.warning('Aborting method [%s] due to server stop.', method_name)
    except ExecuteBatchError:
        # If client closed (aka. cancelled), ignore the failed batch operations.
        if rpc_state.client_closed:
            return
        else:
            _LOGGER.exception('ExecuteBatchError raised in core by servicer method [%s]' % (
                method_name))
            return
    except Exception as e:
        if (rpc_state.client_closed and not rpc_state.status_sent
                and isinstance(e, UsageError)):
            # The handler used its context after the client was gone
            _LOGGER.debug('RPC cancelled for servicer method [%s]', method_name)
            return
        _LOGGER.exception('Unexpected [%s] raised by servicer method [%s]' % (
            type(e).__name__,
            method_name,
        ))
        if (not rpc_state.status_sent and not rpc_state.client_closed
                and rpc_state.server._status != AIO_SERVER_STATUS_STOPPED):
            # Allows users to raise other types of exception with specified status code
            if rpc_state.status_code == StatusCode.ok:
                status_code = StatusCode.unknown
            else:
                status_code = rpc_state.status_code

            rpc_state.status_sent = True
            try:
                await _send_error_status_from_server(
                    rpc_state,
                    status_code,
                    'Unexpected %s: %s' % (type(e), e),
                    rpc_state.trailing_metadata,
                    rpc_state.create_send_initial_metadata_op_if_not_sent(),
                    loop
                )
            except ExecuteBatchError:
                _LOGGER.exception('Failed sending error status from server')
                traceback.print_exc()


cdef _add_callback_handler(object rpc_task,
                           RPCState rpc_state,
                           str method_name):

    def handle_callbacks(object unused_task):
        try:
            for callback in rpc_state.callbacks:
                # The _ServicerContext object is bound in add_done_callback.
                callback()
        except:
            _LOGGER.exception('Error in callback for method [%s]', method_name)
        finally:
            rpc_state.callbacks = None

    rpc_task.add_done_callback(handle_callbacks)


async def _handle_cancellation_from_core(object rpc_task,
                                         RPCState rpc_state,
                                         object loop):
    cdef ReceiveCloseOnServerOperation op = ReceiveCloseOnServerOperation(_EMPTY_FLAG)
    cdef tuple ops = (op,)

    # Awaits cancellation from peer.
    await execute_batch(rpc_state, ops, loop)
    rpc_state.client_closed = True
    # If 1) received cancel signal; 2) the Task is not finished; 3) the server
    # wasn't replying final status. For condition 3, it might cause inaccurate
    # log that an RPC is both aborted and cancelled.
    if op.cancelled() and not rpc_task.done() and not rpc_state.status_sent:
        # Injects `CancelledError` to halt the RPC coroutine
        rpc_task.cancel()


async def _schedule_rpc_coro(object rpc_coro,
                             RPCState rpc_state,
                             object loop,
                             str method_name):
    # Schedules the RPC coroutine.
    cdef object rpc_task = loop.create_task(_handle_exceptions(
        rpc_state,
        rpc_coro,
        loop,
        method_name,
    ), name="HandleExceptions[%s]" % method_name)
    _add_callback_handler(rpc_task, rpc_state, method_name)
    await _handle_cancellation_from_core(rpc_task, rpc_state, loop)
    try:
        # Propagate any errors not handled by _handle_exceptions. If not awaited
        # there will be logs of the form "Task exception was never retrieved".
        # Catching it here we can provide traceback and debugging logs.
        await rpc_task
    except:
        _LOGGER.exception('Exception not handled by _handle_exceptions in servicer method [%s]' % (
            method_name,
        ))
        traceback.print_exc()
    finally:
        # All batches (both OK and NOK paths) are complete at this point.
        # The `abort_exception` keeps a traceback whose frames hold the
        # `_ServicerContext`, which holds `RPCState`. Break the cycle here.
        rpc_state.abort_exception = None


async def _handle_rpc(str method_name,
                      object method_resolver,
                      tuple interceptors,
                      RPCState rpc_state, object loop, bint concurrency_exceeded):
    cdef object method_handler
    # Finds the method handler (application logic)
    method_handler = await _find_method_handler(
        method_name,
        rpc_state.invocation_metadata(),
        method_resolver,
        interceptors,
    )
    if method_handler is None:
        rpc_state.status_sent = True
        await _send_error_status_from_server(
            rpc_state,
            StatusCode.unimplemented,
            'Method not found!',
            _IMMUTABLE_EMPTY_METADATA,
            rpc_state.create_send_initial_metadata_op_if_not_sent(),
            loop
        )
        return

    if concurrency_exceeded:
        rpc_state.status_sent = True
        await _send_error_status_from_server(
            rpc_state,
            StatusCode.resource_exhausted,
            'Concurrent RPC limit exceeded!',
            _IMMUTABLE_EMPTY_METADATA,
            rpc_state.create_send_initial_metadata_op_if_not_sent(),
            loop
        )
        return

    # Handles unary-unary case
    if not method_handler.request_streaming and not method_handler.response_streaming:
        await _handle_unary_unary_rpc(method_handler,
                                      rpc_state,
                                      loop)
        return

    # Handles unary-stream case
    if not method_handler.request_streaming and method_handler.response_streaming:
        await _handle_unary_stream_rpc(method_handler,
                                       rpc_state,
                                       loop)
        return

    # Handles stream-unary case
    if method_handler.request_streaming and not method_handler.response_streaming:
        await _handle_stream_unary_rpc(method_handler,
                                       rpc_state,
                                       loop)
        return

    # Handles stream-stream case
    if method_handler.request_streaming and method_handler.response_streaming:
        await _handle_stream_stream_rpc(method_handler,
                                        rpc_state,
                                        loop)
        return


class _RequestCallError(Exception): pass


cdef CallbackFailureHandler REQUEST_REGISTERED_CALL_FAILURE_HANDLER = CallbackFailureHandler(
    'grpc_server_request_registered_call', None, _RequestCallError)


cdef CallbackFailureHandler REQUEST_CALL_FAILURE_HANDLER = CallbackFailureHandler(
    'grpc_server_request_call', None, _RequestCallError)


cdef CallbackFailureHandler SERVER_SHUTDOWN_FAILURE_HANDLER = CallbackFailureHandler(
    'grpc_server_shutdown_and_notify',
    None,
    InternalError)


cdef class _ConcurrentRpcLimiter:

    def __cinit__(self, int maximum_concurrent_rpcs):
        if maximum_concurrent_rpcs <= 0:
            raise ValueError("maximum_concurrent_rpcs should be a positive integer")
        self._maximum_concurrent_rpcs = maximum_concurrent_rpcs
        self._active_rpcs = 0
        self.limiter_concurrency_exceeded = False

    def check_before_request_call(self):
        if self._active_rpcs >= self._maximum_concurrent_rpcs:
            self.limiter_concurrency_exceeded = True
        else:
            self._active_rpcs += 1

    def _decrease_active_rpcs_count(self, unused_future):
        self._active_rpcs -= 1
        if self._active_rpcs < self._maximum_concurrent_rpcs:
            self.limiter_concurrency_exceeded = False

    def decrease_once_finished(self, object rpc_task):
        rpc_task.add_done_callback(self._decrease_active_rpcs_count)


cdef class AioServer:

    def __init__(self, loop, thread_pool, generic_handlers, interceptors,
                 options, maximum_concurrent_rpcs):
        init_grpc_aio()
        # NOTE(lidiz) Core objects won't be deallocated automatically.
        # If AioServer.shutdown is not called, those objects will leak.
        # TODO(rbellevi): Support xDS in aio server.
        self._server = Server(options, False)
        grpc_server_register_completion_queue(
            self._server.c_server,
            global_completion_queue(),
            NULL
        )

        self._loop = loop
        self._status = AIO_SERVER_STATUS_READY
        self._generic_handlers = []
        self._registered_method_handlers = {}
        self.add_generic_rpc_handlers(generic_handlers)
        self._serving_task = None

        self._shutdown_lock = asyncio.Lock()
        self._shutdown_completed = self._loop.create_future()
        self._shutdown_callback_wrapper = CallbackWrapper(
            self._shutdown_completed,
            self._loop,
            SERVER_SHUTDOWN_FAILURE_HANDLER,
            None,
        )
        self._crash_exception = None

        if interceptors:
            self._interceptors = tuple(interceptors)
        else:
            self._interceptors = ()

        self._thread_pool = thread_pool
        self._rpc_tasks = set()
        self._callback_pool = None
        if maximum_concurrent_rpcs is not None:
            self._limiter = _ConcurrentRpcLimiter(maximum_concurrent_rpcs)

    def add_generic_rpc_handlers(self, object generic_rpc_handlers):
        self._generic_handlers.extend(generic_rpc_handlers)

    def add_registered_method_handlers(self, dict method_handlers):
        # Cannot register method once server started.
        if self._status != AIO_SERVER_STATUS_READY:
            _LOGGER.warning(
                'Cannot register method handlers once server has started'
            )
            return

        for fully_qualified_method in method_handlers:
            self._server.register_method(fully_qualified_method)

        self._registered_method_handlers.update(method_handlers)

    def add_insecure_port(self, address):
        return self._server.add_http2_port(address)

    def add_secure_port(self, address, server_credentials):
        return self._server.add_http2_port(address,
                                           server_credentials._credentials)

    async def _request_registered_call(self, bytes method):
        cdef grpc_call_error error
        cdef RPCState rpc_state = RPCState(self)
        cdef object future = self._loop.create_future()
        cdef CallbackWrapper wrapper = CallbackWrapper(
            future,
            self._loop,
            REQUEST_REGISTERED_CALL_FAILURE_HANDLER,
            rpc_state)
        cdef RegisteredMethod registered_method = self._server.registered_methods[method]
        error = grpc_server_request_registered_call(
            self._server.c_server, 
            registered_method.c_registered_method,
            &rpc_state.call,
            &rpc_state.details.deadline,
            &rpc_state.request_metadata,
            NULL,
            global_completion_queue(),
            global_completion_queue(),
            wrapper.c_functor()
        )
        if error != GRPC_CALL_OK:
            raise InternalError("Error in grpc_server_request_registered_call: %s" % error)

        await future
        return rpc_state

    async def _request_call(self):
        cdef grpc_call_error error
        cdef RPCState rpc_state = RPCState(self)
        cdef object future = self._loop.create_future()
        cdef CallbackWrapper wrapper = CallbackWrapper(
            future,
            self._loop,
            REQUEST_CALL_FAILURE_HANDLER,
            rpc_state)
        error = grpc_server_request_call(
            self._server.c_server, &rpc_state.call, &rpc_state.details,
            &rpc_state.request_metadata,
            global_completion_queue(), global_completion_queue(),
            wrapper.c_functor()
        )
        if error != GRPC_CALL_OK:
            raise InternalError("Error in grpc_server_request_call: %s" % error)

        await future
        return rpc_state

    def _make_request_call_future(self, object method_bytes):
        """ Create a future that resolves with the next incoming call.

        When `method_bytes` is provided creates a future for the associated
        registered method. Otherwise creates a future for generic
        (unregistered) method.
        """
        if method_bytes is not None:
            return self._loop.create_task(
                self._request_registered_call(method_bytes)
            )
        else:
            return self._loop.create_task(self._request_call())

    async def _process_events(self,
                              object pending_futures,
                              object rpc_tasks,
                              _MethodResolver method_resolver):
        cdef RPCState rpc_state
        cdef str method_name

        done, _ = await asyncio.wait(
            pending_futures.keys(),
            return_when=asyncio.FIRST_COMPLETED,
        )

        for completed in done:
            method_bytes = pending_futures.pop(completed)
            try:
                rpc_state = completed.result()
            except _RequestCallError:
                # Only _RequestCallError (the async failure) is caught
                # here. A synchronous error from re-issuing the call
                # (InternalError / KeyError) is persistent - re-arming
                # it would busy-loop. So it is left to propagate to the
                # serving task's crash handler (fail loud) instead.
                if self._status == AIO_SERVER_STATUS_RUNNING:
                    new_fut = self._make_request_call_future(method_bytes)
                    pending_futures[new_fut] = method_bytes
                continue

            concurrency_exceeded = False
            if self._limiter is not None:
                self._limiter.check_before_request_call()
                concurrency_exceeded = self._limiter.limiter_concurrency_exceeded

            if method_bytes is not None:
                method_name = method_bytes.decode('utf-8', 'replace')
            else:
                method_name = rpc_state.method().decode('utf-8', 'replace')

            # Creates the dedicated RPC coroutine. If we schedule it right now,
            # there is no guarantee if the cancellation listening coroutine is
            # ready or not. So, we should control the ordering by scheduling
            # the coroutine onto event loop inside of the cancellation
            # coroutine.
            rpc_coro = _handle_rpc(method_name,
                                    method_resolver,
                                    self._interceptors,
                                    rpc_state,
                                    self._loop,
                                    concurrency_exceeded)

            # Fires off a task that listens on the cancellation from client.
            rpc_task = self._loop.create_task(
                _schedule_rpc_coro(
                    rpc_coro,
                    rpc_state,
                    self._loop,
                    method_name,
                ),
                name="rpc_task",
            )

            # loop.create_task only holds a weakref to the task.
            # Maintain reference to tasks to avoid garbage collection.
            rpc_tasks.add(rpc_task)
            rpc_task.add_done_callback(rpc_tasks.discard)

            if self._limiter is not None and not concurrency_exceeded:
                self._limiter.decrease_once_finished(rpc_task)

            if self._status == AIO_SERVER_STATUS_RUNNING:
                # Unconditionally re-arm the call request future even when concurrency_exceeded
                # is True. This enables application-layer load shedding (fast RESOURCE_EXHAUSTED
                # rejection in _handle_rpc) without blocking Core completion queues.
                new_fut = self._make_request_call_future(method_bytes)
                pending_futures[new_fut] = method_bytes

    async def _server_main_loop(self,
                                object server_started):
        self._server.start(backup_queue=False)
        server_started.set_result(True)
        rpc_tasks = self._rpc_tasks

        method_resolver = _MethodResolver(
            self._generic_handlers,
            self._registered_method_handlers
        )

        pending_futures = {}

        for method in self._registered_method_handlers:
            method_bytes = str_to_bytes(method)
            pending_futures[self._make_request_call_future(method_bytes)] = method_bytes

        pending_futures[self._make_request_call_future(None)] = None

        try:
            # When shutdown begins, no more new connections.
            while self._status == AIO_SERVER_STATUS_RUNNING:
                await self._process_events(
                    pending_futures,
                    rpc_tasks,
                    method_resolver,
                )
        finally:
            for fut in pending_futures:
                if not fut.done():
                    fut.cancel()
            if pending_futures:
                await asyncio.gather(
                    *pending_futures.keys(), return_exceptions=True
                )


    def _serving_task_crash_handler(self, object task):
        """Shutdown the server immediately if unexpectedly exited."""
        if task.cancelled():
            return
        if task.exception() is None:
            return
        if self._status != AIO_SERVER_STATUS_STOPPING:
            self._crash_exception = task.exception()
            _LOGGER.exception(self._crash_exception)
            self._loop.create_task(self.shutdown(None))

    async def start(self):
        if self._status == AIO_SERVER_STATUS_RUNNING:
            return
        elif self._status != AIO_SERVER_STATUS_READY:
            raise UsageError('Server not in ready state')

        self._status = AIO_SERVER_STATUS_RUNNING
        cdef object server_started = self._loop.create_future()
        self._serving_task = self._loop.create_task(self._server_main_loop(server_started))
        self._serving_task.add_done_callback(self._serving_task_crash_handler)
        # Needs to explicitly wait for the server to start up.
        # Otherwise, the actual start time of the server is un-controllable.
        await server_started

    async def _start_shutting_down(self):
        """Prepares the server to shutting down.

        This coroutine function is NOT coroutine-safe.
        """
        # The shutdown callback won't be called until there is no live RPC.
        grpc_server_shutdown_and_notify(
            self._server.c_server,
            global_completion_queue(),
            self._shutdown_callback_wrapper.c_functor())

        # Ensures the serving task (coroutine) exits.
        try:
            await self._serving_task
        except Exception:
            # Crashes were already recorded and logged by
            # _serving_task_crash_handler.
            if self._crash_exception is None:
                _LOGGER.exception('Serving task failed during shutdown')

    async def shutdown(self, grace):
        """Gracefully shutdown the Core server.

        Application should only call shutdown once.

        Args:
          grace: An optional float indicating the length of grace period in
            seconds.
        """
        if self._status == AIO_SERVER_STATUS_READY or self._status == AIO_SERVER_STATUS_STOPPED:
            return

        async with self._shutdown_lock:
            if self._status == AIO_SERVER_STATUS_RUNNING:
                self._server.is_shutting_down = True
                self._status = AIO_SERVER_STATUS_STOPPING
                await self._start_shutting_down()

        if grace is None:
            # Directly cancels all calls
            grpc_server_cancel_all_calls(self._server.c_server)
            await self._shutdown_completed
        else:
            try:
                await asyncio.wait_for(
                    asyncio.shield(self._shutdown_completed),
                    grace,
                )
            except asyncio.TimeoutError:
                # Cancels all ongoing calls by the end of grace period.
                grpc_server_cancel_all_calls(self._server.c_server)
                await self._shutdown_completed

        if self._rpc_tasks:
            # Let cancelled RPC tasks unwind `finally:` and submit/complete
            # sync callbacks while the callback thread pool is still alive.
            await asyncio.wait(
                list(self._rpc_tasks), timeout=_RPC_TASKS_UNWIND_TIMEOUT_S
            )

        async with self._shutdown_lock:
            if self._status == AIO_SERVER_STATUS_STOPPING:
                grpc_server_destroy(self._server.c_server)
                self._server.c_server = NULL
                self._server.is_shutdown = True
                self._status = AIO_SERVER_STATUS_STOPPED
                if self._callback_pool is not None:
                    self._callback_pool.shutdown(wait=False)
                    self._callback_pool = None

    async def wait_for_termination(self, object timeout):
        if timeout is None:
            await self._shutdown_completed
        else:
            try:
                await asyncio.wait_for(
                    asyncio.shield(self._shutdown_completed),
                    timeout,
                )
            except asyncio.TimeoutError:
                if self._crash_exception is not None:
                    raise self._crash_exception
                return True
        if self._crash_exception is not None:
            raise self._crash_exception
        return False

    def __del__(self):
        """Finalizes Python resources safely before `tp_clear` / `tp_dealloc`."""
        try:
            if self._status != AIO_SERVER_STATUS_STOPPED:
                _LOGGER.debug(
                    '__del__ called on running server 0x%x with status %d',
                    id(self),
                    self._status
                )
        except Exception:  # pylint: disable=broad-except
            pass
        try:
            if self._callback_pool is not None:
                self._callback_pool.shutdown(wait=False)
                self._callback_pool = None
        except Exception:  # pylint: disable=broad-except
            pass

    def __dealloc__(self):
        """Deallocation of Core objects are ensured by Python layer."""
        # TODO(lidiz) if users create server, and then dealloc it immediately.
        # There is a potential memory leak of created Core server.
        shutdown_grpc_aio()

    cdef thread_pool(self):
        """Access the thread pool instance."""
        return self._thread_pool

    async def run_sync_callbacks(self, list callbacks):
        """Calls the callbacks of a sync handler on a thread of their own.

        They are user code: on the event loop they could block every RPC, and
        the threads of the handlers may all be waiting for a callback.
        """
        if not callbacks:
            return
        if self._callback_pool is None:
            if self._status == AIO_SERVER_STATUS_STOPPED:
                _LOGGER.warning('Sync-stack callbacks were not called')
                return
            self._callback_pool = concurrent.futures.ThreadPoolExecutor(
                max_workers=_SYNC_CALLBACK_POOL_MAX_WORKERS,
                thread_name_prefix='grpc-aio-sync-callback',
            )
        try:
            future = self._loop.run_in_executor(
                self._callback_pool, _invoke_sync_callbacks, callbacks
            )
        except RuntimeError:
            # No thread takes them: the loop is closed or the interpreter is
            # shutting down
            _LOGGER.warning('Sync-stack callbacks were not called')
            return
        cancelled = None
        while not future.done():
            try:
                await asyncio.shield(future)
            except asyncio.CancelledError as exc:
                # A cancelled RPC is over when its callbacks are done, too
                cancelled = exc
        if cancelled is not None:
            raise cancelled

    def is_running(self):
        return self._status == AIO_SERVER_STATUS_RUNNING

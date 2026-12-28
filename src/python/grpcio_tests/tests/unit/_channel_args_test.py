# Copyright 2016 gRPC authors.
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
"""Tests of channel arguments on client/server side."""

from concurrent import futures
import logging
import unittest

import grpc
from grpc._cython import cygrpc


class TestPointerWrapper:
    def __int__(self):
        return 123456


def _bare_wrapper():
    # A bare cygrpc._GrpcArgWrapper(): never passed through
    # _wrap_grpc_arg, so its arg.key is NULL and its type is 0.
    return cygrpc._GrpcArgWrapper()


def _magic_bare_wrapper():
    # The magic-tuple form: ("grpc.python._cygrpc._GrpcArgWrapper",
    # <bare wrapper>). _unwrap_grpc_arg returns the bare wrapper's
    # never-initialized arg (NULL key).
    return ("grpc.python._cygrpc._GrpcArgWrapper", cygrpc._GrpcArgWrapper())


class _BareWrapperSubclass(cygrpc._GrpcArgWrapper):
    """A bare subclass: isinstance(value, _GrpcArgWrapper) catches
    it, but its C struct is still all-zero."""


class _BareWrapperSubclassInitArg(cygrpc._GrpcArgWrapper):
    """__init__ tries self.arg = 1, which only sets a Python
    __dict__ entry; the C struct stays all-zero."""

    def __init__(self):
        self.arg = 1


class _BareWrapperSubclassInt(cygrpc._GrpcArgWrapper):
    """An __int__ override must not divert the wrapper branch:
    isinstance is checked before __int__."""

    def __int__(self):
        return 123456


TEST_CHANNEL_ARGS = (
    ("arg1", b"bytes_val"),
    ("arg2", "str_val"),
    ("arg3", 1),
    (b"arg4", "str_val"),
    ("arg6", TestPointerWrapper()),
)

INVALID_TEST_CHANNEL_ARGS = [
    {"foo": "bar"},
    (("key",),),
    "str",
]


class ChannelArgsTest(unittest.TestCase):
    def test_client(self):
        grpc.insecure_channel("localhost:8080", options=TEST_CHANNEL_ARGS)

    def test_server(self):
        grpc.server(
            futures.ThreadPoolExecutor(max_workers=1), options=TEST_CHANNEL_ARGS
        )

    def test_invalid_client_args(self):
        for invalid_arg in INVALID_TEST_CHANNEL_ARGS:
            self.assertRaises(
                ValueError,
                grpc.insecure_channel,
                "localhost:8080",
                options=invalid_arg,
            )

    def test_bare_wrapper_rejected_client(self):
        # A bare cygrpc._GrpcArgWrapper() (never initialized through
        # _wrap_grpc_arg) carries arg.key == NULL; _ChannelArg.c used
        # to copy the whole struct, discarding the encoded key, and
        # core crashed in strlen(NULL) (SIGSEGV) at channel creation.
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[("grpc.experimental.stats_plugins", _bare_wrapper())],
            )

    def test_bare_wrapper_rejected_unknown_key(self):
        # Key-independent: even an unknown key crashed.
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080", options=[("arg6", _bare_wrapper())]
            )

    def test_bare_wrapper_rejected_server(self):
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("grpc.experimental.stats_plugins", _bare_wrapper())],
            )

    def test_magic_tuple_bare_wrapper_rejected_client(self):
        # The magic-tuple form reaches the same NULL-key crash
        # through _unwrap_grpc_arg.
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    ("grpc.experimental.stats_plugins", _magic_bare_wrapper())
                ],
            )

    def test_magic_tuple_bare_wrapper_rejected_server_keys(self):
        # K1-K6: the magic-tuple form crashes on every guarded server
        # key; the crash is key-independent (same encoder site).
        for key in (
            "grpc.socket_mutator",
            "grpc.experimental.server_call_tracer_factory",
            "grpc.ssl_session_cache",
            "grpc.xds_resource_name_generator",
            "grpc.event_engine_use_memory_allocator_factory",
            "grpc.fake_resolver.response_generator",
        ):
            with self.assertRaises(TypeError):
                grpc.server(
                    futures.ThreadPoolExecutor(max_workers=1),
                    options=[(key, _magic_bare_wrapper())],
                )

    def test_magic_tuple_bare_wrapper_rejected_call_path_keys(self):
        # L4-L7 + K7 + N28/N29: the call-path legs crash at the same
        # encoder site during channel/server creation, so a
        # creation-time rejection covers them (no live call needed).
        for key in (
            "grpc.experimental.server_call_tracer_factory",
            "grpc.ssl_session_cache",
        ):
            with self.assertRaises(TypeError):
                grpc.insecure_channel(
                    "localhost:8080", options=[(key, _magic_bare_wrapper())]
                )
            with self.assertRaises(TypeError):
                grpc.server(
                    futures.ThreadPoolExecutor(max_workers=1),
                    options=[(key, _magic_bare_wrapper())],
                )

    def test_magic_tuple_bare_wrapper_rejected_credentials(self):
        # O5 (TLS client) and O7 (composite credentials): the magic
        # form is rejected when the secure channel is created.
        with self.assertRaises(TypeError):
            grpc.secure_channel(
                "localhost:8080",
                grpc.ssl_channel_credentials(),
                options=[
                    ("grpc.experimental.stats_plugins", _magic_bare_wrapper())
                ],
            )
        with self.assertRaises(TypeError):
            grpc.secure_channel(
                "localhost:8080",
                grpc.composite_channel_credentials(
                    grpc.ssl_channel_credentials(),
                    grpc.access_token_call_credentials("token"),
                ),
                options=[
                    ("grpc.experimental.stats_plugins", _magic_bare_wrapper())
                ],
            )

    def test_magic_tuple_bare_wrapper_rejected_server_tls(self):
        # O6/O17: TLS server-side legs crash at the same encoder site
        # during server creation; no credentials are needed for the
        # rejection to fire.
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[
                    ("grpc.experimental.stats_plugins", _magic_bare_wrapper())
                ],
            )

    def test_bare_wrapper_subclass_rejected(self):
        # N23: isinstance catches subclasses too.
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    ("grpc.experimental.stats_plugins", _BareWrapperSubclass())
                ],
            )

    def test_bare_wrapper_subclass_init_rejected(self):
        # O18: __init__ trying self.arg = 1 only sets a Python
        # __dict__ entry; the C struct stays all-zero.
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    (
                        "grpc.experimental.stats_plugins",
                        _BareWrapperSubclassInitArg(),
                    )
                ],
            )

    def test_bare_wrapper_subclass_int_override_rejected(self):
        # O20/O22: an __int__ override must not divert the wrapper
        # branch (isinstance is checked before __int__).
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    (
                        "grpc.experimental.stats_plugins",
                        _BareWrapperSubclassInt(),
                    )
                ],
            )

    def test_magic_tuple_bare_wrapper_rejected_nul_key(self):
        # L8-L12 / O12-O15: a NUL-suffixed key plus the magic form
        # still crashes with the magic pin (value encoding fires
        # before key truncation), so the same rejection covers it.
        # O15: NUL key + bare subclass wrapper, client create.
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[("grpc.socket_mutator\x00junk", _magic_bare_wrapper())],
            )
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("grpc.socket_mutator\x00junk", _magic_bare_wrapper())],
            )
        with self.assertRaises(TypeError):
            grpc.insecure_channel(
                "localhost:8080",
                options=[
                    ("grpc.socket_mutator\x00junk", _BareWrapperSubclass())
                ],
            )

    def test_bare_wrapper_rejected_external_key(self):
        # M15: bare wrapper as an external: option value; the guard
        # rejects at server creation, before add_insecure_port runs.
        with self.assertRaises(TypeError):
            server = grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("external:l777c3", _bare_wrapper())],
            )
            server.add_insecure_port("external:l777c3")

    def test_magic_tuple_bare_wrapper_rejected_external_key(self):
        # M17: same, magic-tuple form.
        with self.assertRaises(TypeError):
            server = grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("external:l777c3", _magic_bare_wrapper())],
            )
            server.add_insecure_port("external:l777c3")

    def test_magic_tuple_bare_wrapper_rejected_xds_server_keys(self):
        # O1-O4 + O16: magic tuple on the xds-server path. The
        # rejection fires while the options are encoded (in
        # _ChannelArgs, before any xDS machinery runs), so no
        # bootstrap config is needed.
        for key in (
            "grpc.experimental.stats_plugins",
            "grpc.server_config_fetcher",
            "grpc.auth_context",
            "grpc.resource_quota",
            "grpc.experimental.server_call_tracer_factory",
        ):
            with self.assertRaises(TypeError):
                grpc.server(
                    futures.ThreadPoolExecutor(max_workers=1),
                    options=[(key, _magic_bare_wrapper())],
                    xds=True,
                )

    def test_bare_wrapper_rejected_xds_server(self):
        # N37: bare wrapper as a plain option value on the xds-server
        # path (socket_mutator key).
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("grpc.socket_mutator", _bare_wrapper())],
                xds=True,
            )

    def test_bare_wrapper_rejected_xds_server_external(self):
        # N33/N34: bare wrapper / magic tuple as an external: option
        # value on the xds-server path.
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("external:l777c3", _bare_wrapper())],
                xds=True,
            )
        with self.assertRaises(TypeError):
            grpc.server(
                futures.ThreadPoolExecutor(max_workers=1),
                options=[("external:l777c3", _magic_bare_wrapper())],
                xds=True,
            )


if __name__ == "__main__":
    logging.basicConfig()
    unittest.main(verbosity=2)

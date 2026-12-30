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
"""Tests experimental TLS Session Resumption API"""

import logging
import pickle
import unittest
import warnings

import grpc
from grpc import _channel
import grpc.experimental
from grpc.experimental import session_cache

from tests.unit import resources
from tests.unit import test_common

_REQUEST = b"\x00\x00\x00"
_RESPONSE = b"\x00\x00\x00"

_SERVICE_NAME = "test"
_UNARY_UNARY = "UnaryUnary"

_SERVER_HOST_OVERRIDE = "foo.test.google.fr"
_ID = "id"
_ID_KEY = "id_key"
_AUTH_CTX = "auth_ctx"

_PRIVATE_KEY = resources.private_key()
_CERTIFICATE_CHAIN = resources.certificate_chain()
_TEST_ROOT_CERTIFICATES = resources.test_root_certificates()
_SERVER_CERTS = ((_PRIVATE_KEY, _CERTIFICATE_CHAIN),)
_PROPERTY_OPTIONS = (
    (
        "grpc.ssl_target_name_override",
        _SERVER_HOST_OVERRIDE,
    ),
)


def handle_unary_unary(request, servicer_context):
    return pickle.dumps(
        {
            _ID: servicer_context.peer_identities(),
            _ID_KEY: servicer_context.peer_identity_key(),
            _AUTH_CTX: servicer_context.auth_context(),
        }
    )


_METHOD_HANDLERS = {
    _UNARY_UNARY: grpc.unary_unary_rpc_method_handler(handle_unary_unary)
}


def start_secure_server():
    server = test_common.test_server()
    server.add_registered_method_handlers(_SERVICE_NAME, _METHOD_HANDLERS)
    server_cred = grpc.ssl_server_credentials(_SERVER_CERTS)
    port = server.add_secure_port("[::]:0", server_cred)
    server.start()

    return server, port


class SSLSessionCacheTest(unittest.TestCase):
    def _do_one_shot_client_rpc(
        self, channel_creds, channel_options, port, expect_ssl_session_reused
    ):
        channel = grpc.secure_channel(
            "localhost:{}".format(port), channel_creds, options=channel_options
        )
        response = channel.unary_unary(
            grpc._common.fully_qualified_method(_SERVICE_NAME, _UNARY_UNARY),
            _registered_method=True,
        )(_REQUEST)
        auth_data = pickle.loads(response)
        self.assertEqual(
            expect_ssl_session_reused,
            auth_data[_AUTH_CTX]["ssl_session_reused"],
        )
        channel.close()

    def _verify_session_cache_lru(self, make_creds_and_options):
        server_1, port_1 = start_secure_server()

        cache = session_cache.ssl_session_cache_lru(1)
        channel_creds, channel_options = make_creds_and_options(cache)

        # Initial connection has no session to resume
        self._do_one_shot_client_rpc(
            channel_creds,
            channel_options,
            port_1,
            expect_ssl_session_reused=[b"false"],
        )

        # Connection to server_1 resumes from initial session
        self._do_one_shot_client_rpc(
            channel_creds,
            channel_options,
            port_1,
            expect_ssl_session_reused=[b"true"],
        )

        # Connection to a different server with the same name overwrites the cache entry
        server_2, port_2 = start_secure_server()
        self._do_one_shot_client_rpc(
            channel_creds,
            channel_options,
            port_2,
            expect_ssl_session_reused=[b"false"],
        )
        self._do_one_shot_client_rpc(
            channel_creds,
            channel_options,
            port_2,
            expect_ssl_session_reused=[b"true"],
        )
        server_2.stop(None)

        # Connection to server_1 now falls back to full TLS handshake
        self._do_one_shot_client_rpc(
            channel_creds,
            channel_options,
            port_1,
            expect_ssl_session_reused=[b"false"],
        )

        # Re-creating server_1 causes old sessions to become invalid
        server_1.stop(None)
        server_1, port_1 = start_secure_server()

        # Old sessions should no longer be valid
        self._do_one_shot_client_rpc(
            channel_creds,
            channel_options,
            port_1,
            expect_ssl_session_reused=[b"false"],
        )

        # Resumption should work for subsequent connections
        self._do_one_shot_client_rpc(
            channel_creds,
            channel_options,
            port_1,
            expect_ssl_session_reused=[b"true"],
        )
        server_1.stop(None)

    def testSSLSessionCacheLRUOnCredentials(self):
        self._verify_session_cache_lru(
            lambda cache: (
                grpc.experimental.ssl_channel_credentials(
                    root_certificates=_TEST_ROOT_CERTIFICATES,
                    session_cache=cache,
                ),
                _PROPERTY_OPTIONS,
            )
        )

    def testSSLSessionCacheLRUWithCustomSigner(self):
        def dummy_signer(data, algorithm, on_complete):
            raise AssertionError("signer should not be called without mTLS")

        self._verify_session_cache_lru(
            lambda cache: (
                grpc.experimental.ssl_channel_credentials_with_custom_signer(
                    private_key_sign_fn=dummy_signer,
                    root_certificates=_TEST_ROOT_CERTIFICATES,
                    certificate_chain=_CERTIFICATE_CHAIN,
                    session_cache=cache,
                ),
                _PROPERTY_OPTIONS,
            )
        )

    def testSSLSessionCacheLRUChannelOptionDeprecated(self):
        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter("always", FutureWarning)
            self._verify_session_cache_lru(
                lambda cache: (
                    grpc.ssl_channel_credentials(
                        root_certificates=_TEST_ROOT_CERTIFICATES
                    ),
                    _PROPERTY_OPTIONS + (("grpc.ssl_session_cache", cache),),
                )
            )
        session_cache_warnings = [
            w
            for w in caught
            if issubclass(w.category, FutureWarning)
            and "grpc.ssl_session_cache" in str(w.message)
        ]
        self.assertTrue(
            session_cache_warnings,
            f"Expected FutureWarning for grpc.ssl_session_cache, got {caught}",
        )
        for warning in session_cache_warnings:
            self.assertEqual(warning.filename, __file__)

    def testSSLSessionCacheCredentialsPrecedenceOverChannelOption(self):
        server, port = start_secure_server()
        working_cache = session_cache.ssl_session_cache_lru(16)
        zero_cap_cache = session_cache.ssl_session_cache_lru(0)

        # Working credentials cache overrides zero-capacity channel option.
        creds_working = grpc.experimental.ssl_channel_credentials(
            root_certificates=_TEST_ROOT_CERTIFICATES,
            session_cache=working_cache,
        )
        opts_zero = _PROPERTY_OPTIONS + (
            ("grpc.ssl_session_cache", zero_cap_cache),
        )
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", FutureWarning)
            self._do_one_shot_client_rpc(
                creds_working,
                opts_zero,
                port,
                expect_ssl_session_reused=[b"false"],
            )
            self._do_one_shot_client_rpc(
                creds_working,
                opts_zero,
                port,
                expect_ssl_session_reused=[b"true"],
            )

        # Zero-capacity credentials cache overrides working channel option.
        creds_zero = grpc.experimental.ssl_channel_credentials(
            root_certificates=_TEST_ROOT_CERTIFICATES,
            session_cache=zero_cap_cache,
        )
        opts_working = _PROPERTY_OPTIONS + (
            ("grpc.ssl_session_cache", working_cache),
        )
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", FutureWarning)
            self._do_one_shot_client_rpc(
                creds_zero,
                opts_working,
                port,
                expect_ssl_session_reused=[b"false"],
            )
            self._do_one_shot_client_rpc(
                creds_zero,
                opts_working,
                port,
                expect_ssl_session_reused=[b"false"],
            )
        server.stop(None)

    def testSSLSessionCacheInvalidType(self):
        with self.assertRaises(TypeError):
            grpc.experimental.ssl_channel_credentials(
                root_certificates=_TEST_ROOT_CERTIFICATES,
                session_cache="not_a_cache",
            )
        with self.assertRaises(TypeError):
            grpc.experimental.ssl_channel_credentials_with_custom_signer(
                private_key_sign_fn=lambda data, alg, cb: b"",
                root_certificates=_TEST_ROOT_CERTIFICATES,
                certificate_chain=_CERTIFICATE_CHAIN,
                session_cache="not_a_cache",
            )


if __name__ == "__main__":
    logging.basicConfig()
    unittest.main(verbosity=2)

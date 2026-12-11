# CHTTP2 and PH2 Transports

*   This directory contains the implementations of two HTTP/2 transports:
    *   The legacy CHTTP2 transport.
    *   The newer WIP promise-based HTTP/2 transport (PH2).

See also: [gRPC Transports overview](../../../transport/AGENTS.md)

## Keep This Document Current

**Keep this document in sync with the code it describes. This is mandatory.**

*   **Trigger:** Your CL adds, renames, moves, or deletes a file, BUILD target,
    class, function, experiment, or date that this document references.
*   **Action:** Search this document for the old name and fix every hit, in
    the same CL. Add new items to the relevant table or list. Remove deleted
    ones.
*   **Verify:** Before finishing, re-check every table, list, and count you
    touched against the source. Do not leave stale references behind.

## Overarching Purpose

This directory houses the C++ implementations of gRPC's HTTP/2 transports.
These transports manage the low-level details of the HTTP/2 protocol,
serving as the bridge between gRPC's high-level abstractions (channels, calls)
and the underlying endpoint.

**Core Responsibilities:**

*   **HTTP/2 Framing:** Parsing and serializing HTTP/2 frames (HEADERS, DATA, SETTINGS, PING, GOAWAY, WINDOW_UPDATE, RST_STREAM, CONTINUATION).
*   **Stream Multiplexing:** Managing multiple concurrent gRPC calls over a single TCP connection using HTTP/2 streams.
*   **Flow Control:** Implementing HTTP/2 flow control mechanisms (both stream and connection level) to prevent overload.
*   **Header Compression:** Utilizing HPACK to compress and decompress header fields, reducing bandwidth usage.
*   **Error Handling:** Detecting and reporting HTTP/2 protocol errors and stream errors.

**Implemented RFCs:**

*   [RFC 9113: HTTP/2](https://www.rfc-editor.org/rfc/rfc9113.html)
*   [RFC 7541: HPACK - Header Compression for HTTP/2](https://www.rfc-editor.org/rfc/rfc7541.html)

## Subdirectories

*   **`alpn`**: Contains code for ALPN (Application-Layer Protocol Negotiation), which is used to select the HTTP/2 protocol during the TLS handshake. Consumed by TLS credentials code (`ssl_utils.cc`), not by the transports.
*   **`client`**: Contains the shared client-side connector for CHTTP2 and PH2.
*   **`server`**: Contains the shared server-side listener for CHTTP2 and PH2.
*   **`transport`**: Contains the core implementation of the CHTTP2 and PH2 transports.
*   Code in directories [`alpn`](./alpn), [`client`](./client) and [`server`](./server) is shared by PH2 and CHTTP2.

## 1. CHTTP2 (Legacy)

*   CHTTP2 is compatible with the Call V1 Stack.
*   Uses [`combiner`](../../../lib/iomgr/combiner.h) for concurrency.
*   CHTTP2 was the original default transport.
*   **Status:** Active and default, but planned for deprecation and removal after PH2 is fully rolled out and stable.

### CHTTP2 File Structure

<!--
TODO(tjagtap) [PH2][P5][CHTTP2] Edit this doc when CHTTP2 is getting deleted.
-->

*   General Transport Files:
    *   `call_tracer_wrapper.{h,cc}`: Wraps call tracer byte accounting for CHTTP2.
    *   `chttp2_transport.{h,cc}`: Core transport logic for both client and server.
    *   `internal.h`: Internal declarations for CHTTP2.
    *   `parsing.cc`: HTTP/2 incoming frame parsing and processing.
    *   `stream_lists.{h,cc}`: Manages stream lists.
    *   `writing.cc`: Handles writing data to the wire.
*   Frame Specific Files: `frame_*.h`, `frame_*.cc`
    *   `frame_data.{h,cc}`
    *   `frame_goaway.{h,cc}`
    *   `frame_ping.{h,cc}`
    *   `frame_rst_stream.{h,cc}`
    *   `frame_security.{h,cc}`
    *   `frame_settings.{h,cc}`
    *   `frame_window_update.{h,cc}`
    *   `legacy_frame.h`

## 2. PH2 (Promise-Based HTTP/2)

*   PH2 is compatible with the Call V3 Stack.
*   PH2 utilizes the gRPC promise framework (`src/core/lib/promise`) for asynchronous operations.
*   **Status:** Under Development.
*   **Server Rollout:** Expected to begin in June 2027.
*   **Client Rollout:** Expected to begin in August 2027.
*   **Experiments:**
    *   Enable Client: `IsPh2ClientEnabled()`.
    *   Enable Server: `IsPh2ServerEnabled()`.
    *   Enable both PH2 Client and PH2 Server : `IsPh2ClientServerEnabled()`.
        *   This is for testing only. This experiment will NEVER be rolled out.

### PH2 Goals

*   **Compatibility:** Compatibility with the new efficient Call V3 stack.
*   **Modernization:** Leverage the gRPC Promise API for cleaner and more maintainable asynchronous code.
*   **Performance:** Aim for equal or better performance compared to CHTTP2.
*   **Compliance:** Adhere to HTTP/2 RFC [RFC 9113](https://www.rfc-editor.org/rfc/rfc9113.html).
*   **Feature Parity:** Support all necessary features currently provided by CHTTP2.

### PH2 Development Guidelines

*   **Reference CHTTP2:** When implementing features in PH2, always first check the CHTTP2 implementation in this directory for reference. Use the mapping in the "Key classes in CHTTP2 and their PH2 equivalents" section below to find the PH2 counterparts.
*   **Asynchronous Operations:** All asynchronous operations *must* use the gRPC Promise library (`src/core/lib/promise`), particularly leveraging `Party` for concurrency. See the `Dependencies for PH2` section.
*   **Testing:** Any changes to PH2 code should be accompanied by relevant tests. Ensure that existing tests in `test/core/transport/chttp2/http2_client_transport_test.cc` and `test/core/transport/chttp2/http2_server_transport_test.cc` pass. Add new tests as needed to cover new functionality.
*   **Test Comments:** When writing new tests, include comments within each test explaining its purpose and assertions. For large tests, add comments for each step.

### PH2 TODO Tags

All PH2 TODOs carry the tag `[PH2][Pn]` right after the owner ldap, where
n = 0 to 5. The priority tag is mandatory. This helps to maintain the
uniformity for quick lookup and fixing.

*   Priority tags:
    *   `[PH2][P0]` MUST be fixed before the current PR is submitted.
    *   `[PH2][P1]` MUST be fixed before the current sub-project is considered
        complete.
    *   `[PH2][P2]` MUST be fixed before the current Milestone is considered
        complete.
    *   `[PH2][P3]` MUST be fixed before Milestone 3 is considered complete.
    *   `[PH2][P4]` Can be fixed after roll out begins. Evaluate these during
        Milestone 4. Either do the TODOs or delete them.
    *   `[PH2][P5]` Can be fixed after roll out begins. Evaluate these during
        Milestone 4. Either do the TODOs or delete them.
*   Optional category tags follow the priority tag:
    *   `[PH2][Pn][Client]` Affects only the PH2 client.
    *   `[PH2][Pn][Server]` Affects only the PH2 server.
    *   `[PH2][Pn][EXT]` A TODO related to a project unrelated to PH2 but
        happening in parallel.
    *   `[PH2][Pn][CHTTP2]` A TODO that is a part of CHTTP2 deletion.
    *   `[PH2][Pn][FCV3]` A TODO related to Flow Control plumbing with the
        Application and the Call V3 stack.
    *   `[PH2][Pn][Retry]` A TODO related to Retry support for PH2. Retry is a
        separate feature that lands after the PH2 roll out.
*   Skipped tests use fixed priorities:
    *   `SKIP_TEST_FOR_PH2_SERVER` messages are currently `[PH2][P1]`.
    *   `SKIP_TEST_FOR_PH2_CLIENT` messages are currently `[PH2][P3]`.
    *   `SKIP_RETRY_TEST_FOR_PH2_CLIENT` messages are currently
        `[PH2][P5][Retry]`.

### Pragmatic Issue and Nit Guidelines

*   **Surface real issues and helpful nits:** Always flag genuine bugs, data
    races, memory or lifetime issues, protocol violations, and clean nits that
    improve readability, consistency, or maintainability.
*   **Weigh complexity against benefit:** Software can never be completely
    bug-free. Fixing minor, low-impact, or legacy issues can sometimes introduce
    new regressions and make the system more complex.
*   **Avoid net-negative fixes:** When proposing a fix or nit, evaluate whether
    extra branching, new state, concurrency complexity, or churn in working code
    outweighs the problem being solved.
*   **Call out trade-offs:** If an edge case or minor issue only has a complex
    or invasive fix, still mention the observation, but explicitly note the
    complexity trade-off (or suggest a comment or `GRPC_DCHECK` instead) rather
    than insisting on a change that may be a long-term net negative.

### Known Issues, Bugs, TODOs, and WIP CLs

Before reporting bugs or nits, or filing new issues, check whether the issue is
already known or in progress:

*   **Check in-code `TODO`s:** Inspect nearby `TODO` comments (such as `[PH2]`
    tags) in the relevant source and test files.
*   **Check Existing Bugs:** Search open and recently closed issues in
    component ID: 2228830.
*   **Check pending WIP CLs:** Check pending CLs authored by `tjagtap`,
    `akshitpatel`, `roth`, `vidhikpatel`, and `ritulb` for work-in-progress
    fixes.
*   **Mention existing bugs briefly:** If a matching bug already exists, just
    mention its bug link instead of re-reporting the full issue.
*   **Avoid duplicate bugs:** Never create a new bug if a matching issue already
    exists.
*   **Mention WIP fixes briefly:** If a pending CL or `TODO` covers the issue,
    note it instead of re-flagging it.

### Key Differences from CHTTP2

*   **Concurrency Model:** Uses `Party` promises instead of `combiner`.
*   **Frame Handling:** New frame parsing and serialization logic in `frame.{h,cc}`.
*   **Stream Management:** Different data structures and mechanisms.

### PH2 File Structure

*   PH2 Client Code:
    *   `http2_client_transport.{h,cc}`
*   PH2 Server Code:
    *   `http2_server_transport.{h,cc}`
*   Code common to PH2 Client and PH2 Server:
    *   `http2_transport.{h,cc}`: Common logic.
*   Frame Parsers and Validators for PH2:
    *   `frame.{h,cc}`: Newer frame parsing/serialization.
*   Assemblers:
    *   `header_assembler.h`: Converts gRPC Initial and Trailing Metadata into HTTP2 HEADER and CONTINUATION Frames and back.
    *   `message_assembler.h`: Converts gRPC Messages into HTTP2 DATA Frames and back.
*   Error Handling Classes:
    *   `http2_status.h`: Custom HTTP/2 error types (Stream vs Connection). `Http2ErrorCode` and `GetMaxHttp2ErrorCode()` are also shared with CHTTP2.
*   Ping and Keep Alive Helpers:
    *   `ping_promise.{h,cc}`
    *   `keepalive.{h,cc}`
*   Helper classes for PH2 writes:
    *   `stream_data_queue.h` Stores gRPC messages and Metadata from the CallV3 stack for each stream in a queue.
    *   `writable_streams.h` Track streams that have some data to send to the peer and have available flow control tokens.
    *   `write_cycle.{h,cc}` tracks frames and quota for each write cycle.
*   Settings Helper : `http2_settings_promises.h`
*   Flow Control Helper : `flow_control_manager.h`
*   Stream : `stream.h` representation of each HTTP2 stream in the HTTP2 transport.
*   GoAway : `goaway.{h,cc}` for implementation of HTTP2 GOAWAY
*   Read State : `read_context.h`
    *   Owns the header assembler, and read-cycle limits.
*   Security Frame : `security_frame.h`
*   Resource Quota Reclaimer : `reclaimer.{h,cc}`
    *   Defines `ReclaimerInterface` for PH2 memory quota reclamation (implementation WIP).
    *   Shared by PH2 Client and PH2 Server.
*   Transport Stats : `http2_transport_stats.h`
    *   Collects HTTP/2 transport telemetry and metrics for PH2.
    *   Shared by PH2 Client and PH2 Server.

## 3. Common Files (Shared by CHTTP2 and PH2)

*   **`chttp2_plugin.cc`**: Registers the `"h2"` endpoint transport for both CHTTP2 and PH2.
*   **`alpn`**: Contains code for ALPN (Application-Layer Protocol Negotiation), which is used to select the HTTP/2 protocol during the TLS handshake. Consumed by TLS credentials code (`ssl_utils.cc`), not by the transports.
*   **`client/chttp2_connector.h`, `client/chttp2_connector.cc`**:
    *   These files define the client-side connector, which is responsible for creating a new HTTP2 transport.
    *   This connector creates either a PH2 or a CHTTP2 transport.
*   **`server/chttp2_server.h`, `server/chttp2_server.cc`**:
    *   These files define the server-side listener, which is responsible for accepting new connections and creating new HTTP2 transports.
    *   This listener creates either a PH2 or a CHTTP2 transport.
*   Files in `transport/`:
    *   HPACK implementation:
        *   `hpack_constants.h`
        *   `hpack_encoder.{h,cc}`
        *   `hpack_encoder_table.{h,cc}`
        *   `hpack_parse_result.{h,cc}`
        *   `hpack_parser.{h,cc}`
        *   `hpack_parser_table.{h,cc}`
    *   Flow Control: `flow_control.{h,cc}`
    *   Settings: `http2_settings.{h,cc}`, `http2_settings_handshaker.{h,cc}`, `http2_settings_manager.{h,cc}`
    *   Ping policies: `ping_abuse_policy.{h,cc}`, `ping_callbacks.{h,cc}`, `ping_rate_policy.{h,cc}`
    *   Other utilities: `bin_encoder.{h,cc}`, `decode_huff.{h,cc}`, `huffsyms.{h,cc}`, `varint.{h,cc}`
    *   `transport_common.{h,cc}`
    *   `internal_channel_arg_names.h`
    *   `http2_stats_collector.{h,cc}`: Creates the HTTP/2 stats collector for CHTTP2 and PH2.
    *   `http2_ztrace_collector.h`: Collects events for z-trace debugging.
    *   `write_size_policy.{h,cc}`

## Key classes in CHTTP2 and their PH2 equivalents

This section maps the core functionalities and classes from the legacy CHTTP2
transport to their counterparts in the newer Promise-based PH2 transport.

*   **Transport Object**:
    *   CHTTP2: `grpc_chttp2_transport` struct defined in `internal.h`. Methods are implemented in `chttp2_transport.cc`.
    *   PH2: `Http2ClientTransport` class in `http2_client_transport.h` for clients, and `Http2ServerTransport` class in `http2_server_transport.h` for servers.

*   **Stream Object**:
    *   CHTTP2: `grpc_chttp2_stream` struct defined in `internal.h`. Methods are implemented in `chttp2_transport.cc`.
    *   PH2: `Stream` class in `stream.h` (namespace `grpc_core::http2`). Shared by client and server.

*   **Transport Creation**:
    *   CHTTP2: `grpc_create_chttp2_transport()` in `chttp2_transport.cc`.
    *   PH2: Constructors of `Http2ClientTransport` and `Http2ServerTransport`.

*   **Stream Initiation/Handling**:
    *   CHTTP2: Functions like `InitStream`, `PerformStreamOp`, `perform_stream_op_locked`, etc., in `chttp2_transport.cc`.
    *   PH2: Handled within `Http2ClientTransport::StartCall` for clients, and
        `Http2ServerTransport::IncomingStream` for servers.

*   **Error Handling**:
    *   CHTTP2: Error handling with `grpc_error_handle` throughout the code.
    *   PH2: `http2_status.h` for custom error types, with `HandleError` methods in the transport classes to process stream/connection errors.

## Test Files

The full test inventory lives in
[test/core/transport/chttp2/AGENTS.md](../../../../../test/core/transport/chttp2/AGENTS.md).

*   **Must-Run PH2 Tests:** Run these after any PH2 code change.
    *   `test/core/transport/chttp2/http2_client_transport_test.cc`: Main test suite for the PH2 client transport.
    *   `test/core/transport/chttp2/http2_server_transport_test.cc`: Main test suite for the PH2 server transport.

*   **PH2 End-to-end Tests:**
    *   `test/core/end2end/end2end_ph2_config.cc`: This file defines the test
    configuration for running end-to-end tests with PH2 transport.
    It enables/disables specific tests. It tests :
        1. PH2 client vs CHTTP2 server. (Done)
        1. CHTTP2 client vs PH2 server. (Done. 16 configs: insecure, secure, local, and retry.)
        1. PH2 client vs PH2 server. (Done. Insecure fixture only.)

## Dependencies for PH2

*   **gRPC Promise Library:**
    *   PH2 heavily relies on the gRPC Promise framework [`src/core/lib/promise/`](../../../lib/promise/AGENTS.md)
    *   Key components like [`party.h`](../../../lib/promise/party.h) are fundamental to PH2's async model.
*   **Call Spine:** PH2 interacts with the V3 Call Spine components located in [`src/core/call/`](../../../call/AGENTS.md).

## Similarities of PH2 and Chaotic Good

PH2 shares several architectural similarities with the [Chaotic Good transport](../chaotic_good/AGENTS.md) :

*   **Promise-Based:** Both transports are built upon the gRPC Promise library for managing asynchronous operations. This is a departure from the callback-based system in CHTTP2.
*   **Call V3 Stack:** Both are designed to work with the newer Call V3 stack.
*   **Client Transport Implementation:** The client transport implementations in PH2 (`http2_client_transport.h`) and Chaotic Good (`client_transport.h`) show conceptual similarities in how they handle stream creation, frame sending/receiving, and interaction with the promise-based event loop.
*   **Framing Concepts:** While the specific frame types and serialization differ (HTTP/2 vs. custom proto-based for Chaotic Good), the underlying concepts of defining frame structures (e.g., `frame.h` in both transports) and managing their serialization/deserialization are present in both.
*   **Endpoint Interaction:** Both transports use the `PromiseEndpoint` abstraction for reading from and writing to the network, making the core transport logic independent of the underlying I/O mechanism.
*   **Stream Initiation:** In PH2, `Http2ClientTransport::StartCall` initiates a new stream. It acquires a lock, creates a `Stream` object, and spawns the `CallOutboundLoop` to handle the stream's outgoing messages. The stream ID is assigned later by `MultiplexerLoop` via `InitializeStream` and `NextStreamId`. Chaotic Good follows a similar pattern in `ChaoticGoodClientTransport::StartCall`, where it calls `StreamDispatch::MakeStream` to allocate a stream ID and create a `Stream` object, and then spawns `CallOutboundLoop` for the stream's lifecycle.

# Thread Safety in PH2

*   **Same Party:** Promises spawned on the same Party never run in parallel.
    *   State and variables accessed only from a single Party need no extra locking.
*   **Different Parties:** Promises on different Parties can run in parallel.
    *   Example: The transport Party vs. a call's Party (e.g. `StartCall`).
    *   State shared across Parties MUST be explicitly synchronized.
    *   Use `Mutex` with `ABSL_GUARDED_BY`, atomics, or the inter-activity
        primitives in [`src/core/lib/promise/`](../../../lib/promise/AGENTS.md).
*   Before adding new transport state, identify every Party that touches it.

# PH2 Transport Party Slots

The HTTP2 transport uses Promise Party internally to manage scheduling of jobs.
Since the number of slots in a Party is 16, we need to account for all the slots
that we use in the transport.
We need to ensure that our slots do not exceed 16.

## PH2 Common Party Slots Usage

<!--
TODO(tjagtap) [PH2][P2] Validate this before roll out begins.
Last checked on 24-September-2026
-->

| Name | Category | Description | Max Spawns at a time | When is it spawned | Max Duration | Resolution |
|---|---|---|---|---|---|---|
| SecurityFrameLoop | Loop | Security Frame | 1 | After receiving peer SETTINGS | Lifetime of the transport | Transport Close |
| ReadLoop | Loop | | 1 | Transport start | Lifetime of the transport | Transport Close |
| BdpLoop | Loop | BDP Loop | Default - 1 (0 if GRPC_ARG_HTTP2_BDP_PROBE is explicitly set to false) | Transport start | Lifetime of the transport | Transport Close |
| MultiplexerLoop | Loop | | 1 | Transport start | Lifetime of the transport | Transport Close |
| AddData | Misc | ChannelZ AddData | 1 | On demand | Immediate | Immediate |
| CloseTransport | Misc | Close transport | 1 | While closing transport. Only once in the life of a transport | As long as it takes to close the transport | Transport Close |
| WaitForSettingsTimeout | Timeout | Settings Timeout | 1 | When we write SETTINGS | Settings timeout | Settings Ack Received or Settings Timeout |
| KeepaliveLoop | Loop | Keepalive Loop | 1 |  If Keepalive is enabled, Transport start | Lifetime of the transport | Transport Close |
| Ping | Timeout + Misc | | 4 | Sending a ping request | Timeout or a specific duration | |
| ReclamationLoop | Loop | Resource Quota Reclamation Loop | 1 | Transport start | Lifetime of transport | Transport Close |
| | | **Total** | 13 | | | |

## PH2 Client Party Slots Usage

<!--
TODO(tjagtap) [PH2][P3][Client] Validate this before roll out begins.
Last checked on 24-September-2026
-->

| Name | Category | Description | Max Spawns at a time | When is it spawned | Max Duration | Resolution |
|---|---|---|---|---|---|---|

## PH2 Server Party Slots Usage

<!--
TODO(tjagtap) [PH2][P2][Server] Validate this before roll out begins.
Last checked on 24-September-2026
-->

| Name | Category | Description | Max Spawns at a time | When is it spawned | Max Duration | Resolution |
|---|---|---|---|---|---|---|
| GracefulGoaway | Misc | | 1 | Sending a graceful Goaway | As long as it takes to complete the graceful goaway process | |
| TarpitDrainLoop | Loop | Tarpit Drain Loop | Default - 1 (0 if GRPC_ARG_HTTP_ALLOW_TARPIT is explicitly set to false) | Transport start | Lifetime of transport | Transport Close |
| PingOnResetStream | Misc | Ping On Reset Stream | 1 | When receiving RST_STREAM | Till ping ack/ping timeout | Till ping ack/ping timeout |
| | | **Total** | 3 | | | |

Note: Startup briefly spawns `SpawnTransportLoops` during preface read.

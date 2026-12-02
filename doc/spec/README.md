# gRPC Specification

gRPC is a high-performance, open-source remote procedure call (RPC) framework.
This specification defines the behavior that every gRPC implementation
provides, independent of programming language: the RPC model that
applications program against, how calls are carried on the network, and how
clients and servers find each other, connect, and exchange calls securely and
reliably.

## Table of Contents

### 1. Architecture Overview *(coming)*<!-- pending: architecture/README.md -->

The major components of a gRPC client and server and how they work together to
carry a call. It is a map for the detailed sections that follow.

### 2. Core RPC Semantics *(coming)*<!-- pending: rpc-semantics/README.md -->

The abstract RPC model that applications program against: what a call is, how
it starts and ends, and the guarantees gRPC provides regardless of the
transport.

### 3. Wire Protocol *(coming)*<!-- pending: wire-protocol/README.md -->

How calls are encoded on the network, so that independent implementations
interoperate.

- 3.1 gRPC over HTTP/2 *(coming)*<!-- pending: wire-protocol/http2.md -->
- 3.2 gRPC over HTTP/3 *(coming)*<!-- pending: wire-protocol/http3.md -->
- 3.3 Protocol Buffers Mapping *(coming)*<!-- pending: wire-protocol/protobuf.md -->

### 4. Client Channel *(coming)*<!-- pending: client-channel/README.md -->

The client-side machinery that turns a target name into connections to servers
and sends each call to one of them, from configuration through load balancing,
connection management, and retries.

- 4.1 Client Channel Architecture *(coming)*<!-- pending: client-channel/architecture.md -->
- 4.2 Channel *(coming)*<!-- pending: client-channel/channel.md -->
- 4.3 Name Resolution *(coming)*<!-- pending: client-channel/name-resolution.md -->
- 4.4 Service Config *(coming)*<!-- pending: client-channel/service-config.md -->
- 4.5 Per-call Configuration and Call Flow *(coming)*<!-- pending: client-channel/call-dispatch.md -->
- 4.6 Load Balancing *(coming)*<!-- pending: client-channel/load-balancing.md -->
- 4.7 Subchannels and Connections *(coming)*<!-- pending: client-channel/subchannels.md -->
- 4.8 Client Transports *(coming)*<!-- pending: client-channel/transports.md -->
- 4.9 HTTP CONNECT Proxy Support *(coming)*<!-- pending: client-channel/proxy.md -->
- 4.10 Client-Side Health Checking *(coming)*<!-- pending: client-channel/health-checking.md -->
- 4.11 Client-Side Backend Metrics (ORCA) *(coming)*<!-- pending: client-channel/backend-metrics.md -->
- 4.12 Retries and Hedging *(coming)*<!-- pending: client-channel/retries.md -->

### 5. Server *(coming)*<!-- pending: server/README.md -->

How a server accepts connections, dispatches incoming calls to application
handlers, and manages its connections over their lifetime.

- 5.1 Server Behavior *(coming)*<!-- pending: server/server.md -->
- 5.2 Server Transports *(coming)*<!-- pending: server/transports.md -->

### 6. Security *(coming)*<!-- pending: security/README.md -->

How gRPC authenticates peers, protects data in transit, attaches per-call
credentials, and authorizes calls.

- 6.1 Security Model *(coming)*<!-- pending: security/security-model.md -->
- 6.2 Transport Security *(coming)*<!-- pending: security/transport-security.md -->
- 6.3 Call Credentials *(coming)*<!-- pending: security/call-credentials.md -->
- 6.4 Authorization *(coming)*<!-- pending: security/authorization.md -->

### 7. Standard gRPC-Provided Services *(coming)*<!-- pending: services/README.md -->

Services that gRPC implementations provide alongside application services, so
that common operational needs such as health reporting are handled the same way
everywhere.

- 7.1 Health Service *(coming)*<!-- pending: services/health.md -->
- 7.2 Server Reflection *(coming)*<!-- pending: services/reflection.md -->
- 7.3 Backend Metrics (ORCA) *(coming)*<!-- pending: services/orca.md -->
- 7.4 Admin Interface *(coming)*<!-- pending: services/admin.md -->

### 8. Observability *(coming)*<!-- pending: observability/README.md -->

How gRPC makes its behavior visible to operators, so that deployments can be
monitored and problems diagnosed.

- 8.1 Overview and Common Principles *(coming)*<!-- pending: observability/overview.md -->
- 8.2 Instrumentation Architecture *(coming)*<!-- pending: observability/instrumentation.md -->
- 8.3 Metrics Framework and OpenTelemetry Plugin *(coming)*<!-- pending: observability/metrics-framework.md -->
- 8.4 Metric Catalog *(coming)*<!-- pending: observability/metrics.md -->
- 8.5 Tracing *(coming)*<!-- pending: observability/tracing.md -->
- 8.6 Channelz *(coming)*<!-- pending: observability/channelz.md -->
- 8.7 Binary Logging *(coming)*<!-- pending: observability/binary-logging.md -->

### 9. xDS / Proxyless Service Mesh Support *(coming)*<!-- pending: xds/README.md -->

How gRPC clients and servers obtain configuration from an xDS control plane and
apply it themselves, providing service mesh features without a sidecar proxy.

- 9.1 Architecture and Design Principles *(coming)*<!-- pending: xds/architecture.md -->
- 9.2 Bootstrap *(coming)*<!-- pending: xds/bootstrap.md -->
- 9.3 XdsClient *(coming)*<!-- pending: xds/xds-client.md -->
- 9.4 Resources and Validation *(coming)*<!-- pending: xds/resources.md -->
- 9.5 Client Data Plane *(coming)*<!-- pending: xds/client.md -->
- 9.6 xDS LB Policies *(coming)*<!-- pending: xds/lb-policies.md -->
- 9.7 xDS HTTP Filters *(coming)*<!-- pending: xds/http-filters.md -->
- 9.8 xDS-Enabled Servers *(coming)*<!-- pending: xds/server.md -->
- 9.9 xDS Security *(coming)*<!-- pending: xds/security.md -->
- 9.10 Load Reporting (LRS) *(coming)*<!-- pending: xds/load-reporting.md -->
- 9.11 Client Status Discovery Service (CSDS) *(coming)*<!-- pending: xds/csds.md -->

### 10. Vendor-Specific Features *(coming)*<!-- pending: vendor-specific/README.md -->

Features tied to a particular platform or vendor that gRPC implementations
commonly provide.

- 10.1 Google Default Credentials *(coming)*<!-- pending: vendor-specific/google-default-credentials.md -->
- 10.2 Google Cloud-to-Prod (`google-c2p`) Resolver *(coming)*<!-- pending: vendor-specific/google-c2p-resolver.md -->
- 10.3 GCP Service Account Identity Credentials *(coming)*<!-- pending: vendor-specific/gcp-service-account-identity-credentials.md -->
- 10.4 GCP Authentication Filter *(coming)*<!-- pending: vendor-specific/gcp-authentication-filter.md -->
- 10.5 Google Call Credentials *(coming)*<!-- pending: vendor-specific/google-call-credentials.md -->

### Appendices

Reference material that supports the main sections, such as conventions,
indexes, cross-references, and definitions of terms.

- [A. Spec Conventions](appendices/spec-conventions.md)
- B. Reserved and Well-Known Metadata Keys *(coming)*<!-- pending: appendices/metadata-keys.md -->
- C. Environment Variables *(coming)*<!-- pending: appendices/environment-variables.md -->
- D. Protocol Buffer and JSON Schema Index *(coming)*<!-- pending: appendices/schemas.md -->
- E. gRFC Traceability Matrix *(coming)*<!-- pending: appendices/traceability.md -->
- F. Conformance and Interoperability Tests *(coming)*<!-- pending: appendices/conformance.md -->
- G. Glossary *(coming)*<!-- pending: appendices/glossary.md -->
- H. Historical and Superseded Behavior *(coming)*<!-- pending: appendices/historical.md -->
- [I. Style Guide](appendices/style-guide.md)

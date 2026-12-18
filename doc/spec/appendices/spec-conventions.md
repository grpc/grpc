# Appendix A. Spec Conventions

<!-- Sources: RFC 2119, RFC 8174, RFC 5234 -->

## A.1 Requirements Language

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD",
"SHOULD NOT", "RECOMMENDED", "NOT RECOMMENDED", "MAY", and "OPTIONAL" in this
specification are to be interpreted as described in
[BCP 14](https://www.rfc-editor.org/info/bcp14)
([RFC 2119](https://www.rfc-editor.org/rfc/rfc2119),
[RFC 8174](https://www.rfc-editor.org/rfc/rfc8174)) when, and only when, they
appear in all capitals, as shown here.

In this specification, the "implementation" or "gRPC library" is the gRPC
runtime. The "application" is code that uses gRPC's public API: client code
that sends RPCs and server code (handlers) that serves them. A "plugin" is a
component that implements one of gRPC's extension interfaces (for example, a
name resolver or LB policy) and may be supplied by either the library or the
application.

## A.2 Experimental Features

Some features in this specification are **experimental**. An experimental
feature is fully specified, but its configuration, API, metric names, or wire
details MAY change incompatibly in a future revision of this specification.
Applications and control planes that depend on experimental features should
expect such changes.

Each experimental feature is marked with a line of the following form, placed
at the beginning of the section or next to the item it applies to:

> **Experimental:** \<what is experimental\>

For example, an LB policy whose registered name ends in `_experimental`, or a
metric marked experimental in the metric catalog, carries this marker. Material
that has no such marker is stable.

## A.3 Notational Conventions

- **ABNF.** Grammars use Augmented Backus-Naur Form as defined in
  [RFC 5234](https://www.rfc-editor.org/rfc/rfc5234), including its core rules
  (`ALPHA`, `DIGIT`, `VCHAR`, `SP`, `OCTET`, and so on).
- **Status codes** are written by name in `UPPER_SNAKE_CASE` (for example,
  `UNAVAILABLE`). Their numeric values are defined in
  Core RPC Semantics<!-- pending: ../rpc-semantics/README.md#101-status-codes -->.
- **Metadata keys and header names** are written in lowercase code font (for
  example, `grpc-timeout`). All reserved keys are listed in
  Appendix B<!-- pending: metadata-keys.md -->.
- **Configuration.** gRPC consumes configuration (service config, LB policy
  configs, xDS bootstrap, authorization policies, and SPIFFE trust bundle maps)
  in JSON. Fields are named by their JSON field names, for example
  `maxRequestMessageBytes`. In JSON schemas, a `Duration` is a JSON string
  holding a decimal number of seconds with up to 9 fractional digits and an `s`
  suffix (for example, `"1.5s"` or `"0.000340012s"`), and 64-bit integer fields
  (`int64`, `uint64`) are encoded as base-10 JSON strings, with JSON numbers
  also accepted (see
  Service Config: Format<!-- pending: ../client-channel/service-config.md#1-format -->).
  An index of all protocol buffer and JSON schemas is in
  Appendix D<!-- pending: schemas.md -->.
- **xDS resources** are identified by their Envoy API type names (for example,
  `envoy.config.cluster.v3.Cluster`) and fields by their proto field names.
- **Sizes** use binary prefixes: 1 KiB = 1024 bytes, 1 MiB = 1024 KiB.
- **Durations** in prose use units explicitly (for example, "20 seconds").
- **Environment variables** are written in code font. Only permanent
  configuration variables are part of the specification; they are listed in
  Appendix C<!-- pending: environment-variables.md -->.

## A.4 Relationship to gRFCs

gRPC's behavior changes through design proposals called gRFCs. A gRFC describes
a change against the behavior at the time it was written, so the gRFC series
reads as a change log. This specification consolidates the result. When a gRFC
is accepted, the affected sections of this specification are updated to
match. Appendix E<!-- pending: traceability.md -->
maps each gRFC to the sections that reflect it.

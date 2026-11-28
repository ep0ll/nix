# Experimental Nix gRPC Store API

This branch adds an initial, optional gRPC transport for the existing Nix Store
abstraction. It is intentionally not a second build engine.

## Design

The frontend owns syntax and intent. It may parse/evaluate Nix expressions,
parse a flake, or translate another language. It sends one of:

* a Nix derivation serialized in the canonical ATerm format; or
* a native Nix `DerivedPath` string.

The server converts ATerm to `Derivation` with `parseDerivation`, writes it
through `Store::writeDerivation`, and realizes the resulting outputs through
`Store::buildPathsWithResults`. The existing libstore worker, substitution,
sandbox, scheduling, realization, and cache implementations remain the only
execution engine.

## Build and run

The endpoint is optional. When `grpc++`, `protobuf`, `protoc`, and
`grpc_cpp_plugin` are available at configure time, Meson generates the C++
bindings from `src/nix/proto/nix_daemon.proto` and builds the server. Without
those dependencies, the ordinary Nix build remains available and
`nix grpc-daemon` reports that the feature was not built.

Run:

```sh
nix grpc-daemon --socket-path /run/user/$UID/nix-grpc.sock
```

The socket is owner-only (0600) in this first implementation. This is a
deliberate security boundary: the experimental endpoint does not yet reuse the
legacy daemon's peer-credential authorization and `allowed-users` /
`trusted-users` policy. Do not change the socket permissions to make it
multi-user until peer credentials and the Nix trust model are integrated.

## Initial RPC surface

| RPC | libstore / fetcher operation |
| --- | --- |
| `WriteDerivation` | `parseDerivation` + `Store::writeDerivation` |
| `ReadDerivation` | `Store::readDerivation` + `Derivation::unparse` |
| `Solve` | ATerm materialization + `Store::buildPathsWithResults` |
| `Build` | `DerivedPath::parse` + `Store::buildPathsWithResults` |
| `IsValidPath` | `Store::isValidPath` |
| `QueryPathInfo` | `Store::queryPathInfo` |
| `QueryMissing` | `Store::queryMissing` |
| `EnsurePath` | `Store::ensurePath` |
| `AddTempRoot` | `Store::addTempRoot` |
| `FetchInput` | `fetchers::Input::fromURL` + `Input::fetchToStore` |

The protocol intentionally uses Nix concepts and wire values. In particular,
a derivation is not converted to an artificial generic action graph.

## Frontend architecture and remaining work

BuildKit separates the daemon Control API, the frontend gateway, and the LLB
definition format. The analogous Nix layers should remain separate:

1. **Store Control API** (this proto): derivation materialization, building,
   path metadata, missing-path queries, roots, and fetcher access.
2. **Frontend client**: a typed client wrapper that owns the gRPC connection,
   request context, progress streams, and frontend/session data.
3. **Expression frontend**: an evaluator using the Nix evaluator semantics.
   It must account for the fact that `EvalState` and primops call Store APIs
   during evaluation (for example derivation writing, store-path realization,
   fetch-tree, imports, and string-context realization). A single final
   ATerm upload is therefore not a complete transparent replacement for the
   evaluator's Store dependency.
4. **Flake frontend**: flake parsing, registry lookup, lockfile resolution,
   follows/overrides, and `callFlake` must preserve the semantics in
   `libflake`. The relevant server-side building blocks are
   `FlakeRef`, `lockFlake`, `LockedFlake`, and `callFlake`; this first
   RPC slice exposes fetcher input access but does not yet expose a complete
   remote flake-lock/evaluation session.
5. **Store adapter and parity**: a remote `Store` implementation (or a
   narrower frontend service interface) must cover the operations used by
   `EvalState`, `libexpr`, and `libflake`, including NAR streaming,
   path import/export, realisations, source accessors, and evaluation-store
   semantics. The legacy WorkerProto daemon already implements much of this
   method surface; the gRPC API should map onto those same Store methods,
   not duplicate them.

The service currently exposes unary RPCs and synchronous build results. Status
streaming, cancellation propagation into build goals, client sessions, NAR
streaming, remote Store adaptation, flake lock/evaluate RPCs, and peer-credential
authorization are explicit follow-up areas.

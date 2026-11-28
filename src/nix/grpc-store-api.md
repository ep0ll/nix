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

## Frontend architecture and API mapping

BuildKit has three distinct pieces that should not be conflated:

* `api/services/control/control.proto` is the daemon control plane. Its
  `Solve` accepts a serialized LLB `pb.Definition`; status and session are
  separate streaming APIs.
* `client/llb` is the frontend-side graph builder/marshaller. It turns the
  language-specific frontend result into `pb.Definition`.
* `frontend/gateway/client.Client` is the frontend capability interface:
  it exposes `Solve`, `ResolveImageConfig`, `BuildOpts`, `Inputs`,
  `NewContainer`, and `Warn`; references also expose `Evaluate`,
  `ReadFile`, `StatFile`, and `ReadDir`.

The Nix equivalent should be a Nix-specific control plane rather than a copy
of LLB. The initial proto has the following direct mappings:

| BuildKit concept | Nix analogue |
| --- | --- |
| `Control.Solve(Definition)` | `NixDaemon.Solve(Derivation{aterm})` or `Build(DerivedPath)` |
| LLB output reference / vertex | `StorePath`, `DerivedPath`, and `DrvOutput` |
| source resolver / image metadata | `libfetchers::Input` resolution and locked input attributes |
| frontend inputs | flake input graph and locked source roots |
| worker/build status | `KeyedBuildResult` plus future activity/event stream |
| gateway `Reference.ReadFile/StatFile/ReadDir` | future `SourceAccessor` / NAR-backed store filesystem RPCs |
| gateway `NewContainer` | deliberately not a frontend primitive in Nix; worker and builder setup stay inside libstore |

The `NewContainer` difference matters: a Nix frontend should submit a
derivation and let the daemon's worker schedule the builder, prepare the
sandbox, execute it, collect outputs, and register realizations. Giving the
frontend a container API would bypass the intended Store/worker boundary.

### Nix expression frontend

The evaluator is not just an ATerm serializer. `libexpr`'s `EvalState`
holds Store and fetcher dependencies, and `primops.cc` performs store
operations while evaluating expressions. In particular:

* `builtins.derivation` flows through `derivationStrictInternal`, constructs
  a `Derivation`, computes/fills output paths, and writes it with
  `Store::writeDerivation` (except read-only evaluation).
* string-context realization walks opaque and built derivation contexts,
  checks/realizes paths, and uses `buildStore` / derived-path resolution.
* `builtins.storePath`, imports, and path realization depend on validity,
  path metadata, and filesystem accessors.
* `builtins.fetchTree`, `fetchGit`, `fetchTarball`, and `fetchurl` go
  through `libfetchers`, the input cache, store mounting, and download code.
  `Input::fromURL`, `Input::fromAttrs`, `Input::fetchToStore`, and
  `InputCache::getAccessor` are the key reusable interfaces.

Therefore an expression frontend running outside the daemon needs more than
`Solve`: it needs a remote Store adapter (or an equivalent typed RPC client)
for the Store methods that `EvalState` calls during evaluation. The first
slice includes derivation I/O, build, validity/metadata queries, missing-path
planning, temp roots, ensure-path, and URL fetches; it is not yet a complete
transparent `Store` implementation.

### Flake frontend

Flakes are not merely a URL fetch. `libflake` has a separate semantic layer:

* `FlakeRef` wraps a `libfetchers::Input` and preserves original, resolved,
  and locked references.
* `getFlake` fetches and reads `flake.nix`; `parseFlakeInputs` parses input
  declarations and `self` attributes.
* `lockFlake` performs registry resolution, follows/overrides handling,
  old-lock reuse, input recursion, and lockfile updates.
* `LockedFlake` and `LockFile` retain the lock graph and fingerprints.
* `callFlake` evaluates the locked flake outputs in an `EvalState`.

A full remote flake frontend therefore needs explicit RPCs for resolving and
locking a flake graph, transporting the lockfile/locked source identities,
and then evaluating or handing off outputs. The current `FetchInput` RPC is
only the underlying fetcher primitive; it does not claim to implement flake
registry or lockfile semantics.

### Next parity steps

The next layers should be added in this order:

1. A typed frontend client/gateway wrapper with cancellation, structured
   errors, Nix activity events, and build status streaming.
2. NAR upload/download streaming and a source-accessor RPC surface
   (`readFile`, `readDir`, `stat`, symlinks, file types), so a remote Store
   adapter can support evaluator path access without copying every file
   eagerly.
3. Remaining Store operations used by `libexpr` and `libflake`, including
   realisation queries/registration, derivation output maps, path imports,
   signatures/CA metadata, and eval-store interactions.
4. Flake resolve/lock/evaluate RPCs that reuse `FlakeRef`, `lockFlake`,
   `LockedFlake`, and `callFlake` rather than reimplementing their rules.
5. Peer-credential authorization and an explicit mapping to Nix's
   `allowed-users` / `trusted-users` policy before enabling multi-user
   socket access.

The service currently exposes unary RPCs and synchronous build results.
Streaming progress, cancellation propagation into build goals, client
sessions, NAR streaming, a remote Store adapter, flake lock/evaluate RPCs,
and peer-credential authorization remain follow-up work.

# Standalone FlatBuffers service generator

For runtime enablement and a complete client/server check, see the
[English guide](../../docs/en/flatbuffers.md) or
[中文指南](../../docs/cn/flatbuffers.md).

`brpc_flatc` generates bRPC service bindings. The separate `fb_rpc` transport
implements their channel interface in `brpc::Channel`. The generator uses the installed, official
`flatbuffers/idl.h` Parser and `libflatbuffers`; it does not download or modify a
FlatBuffers fork. The official `flatc --cpp` remains responsible for table types.

## Build and generate

The tool needs CMake, a C++11 or newer compiler and official FlatBuffers
**2.0.0 or later**. On startup, `brpc_flatc` checks that its compile-time
headers match the linked `libflatbuffers` version. Run `brpc_flatc --version`
to print that version. Use the matching official `flatc` with default `--cpp`
generation. To build just the generator and generate the example bindings,
run these commands from the bRPC source tree.

```sh
cmake -S tools/flatbuffers -B /tmp/brpc-codegen-build -DBUILD_TESTING=OFF
cmake --build /tmp/brpc-codegen-build -j2
/tmp/brpc-codegen-build/brpc_flatc --version
flatc --version
mkdir -p /tmp/brpc-generated
flatc --cpp -o /tmp/brpc-generated test/flatbuffers_codegen/echo.fbs
/tmp/brpc-codegen-build/brpc_flatc -o /tmp/brpc-generated test/flatbuffers_codegen/echo.fbs
```

For a non-default installation, add `-DCMAKE_PREFIX_PATH=/path/to/flatbuffers`
and/or explicit `FLATBUFFERS_INCLUDE_DIR` and `FLATBUFFERS_LIBRARY` values.
Use the same installation to build the runtime and applications. CMake checks
`FLATC_EXECUTABLE` against the version in `flatbuffers/base.h` when building
the FlatBuffers-enabled runtime or configuring the generator tests. The runtime
build uses `flatc` to generate FRPC metadata. Only the service generator links
`libflatbuffers`.

The output directory must already exist. The command line is:

```text
brpc_flatc [-I include_dir]... [-o existing_output_dir] schema.fbs
```

For `echo.fbs`, the two tools produce:

- Official `flatc`: `echo_generated.h`.
- `brpc_flatc`: `echo.brpc.fb.h` and `echo.brpc.fb.cpp`, both Apache-licensed.

Compile the generated `.cpp` into the application with C++17 or newer and bRPC
configured with FlatBuffers support. When the detected `Protobuf_VERSION` is
greater than 4.21, also use the matching Protobuf/Abseil dependency set. Keep the generated header, official table header, and bRPC
headers on the include path. The generated service files do not pin a
FlatBuffers version; use an official `flatc` matching your installed table
headers, as required by official generated code.

Schema includes are resolved relative to the input file and through repeated
`-I` options (`-Idir` also works). Run official `flatc --cpp` for each included
schema to obtain its table header. Run `brpc_flatc` separately for each schema
that declares services; imported services are not emitted again. Pass the same
include directories to both tools. This tool processes one `.fbs` per invocation
and follows the official default `*_generated.h` naming convention.

## Explicit, stable IDs

```fbs
namespace example.api;

table Request { text:string; }
table Response { text:string; }

rpc_service Echo {
    Repeat(Request):Response (id: 41);
    Inspect(Request):Response (id: 7);
}
```

Every RPC method must have an explicit integer `(id: N)` in `[0, 2147483647]`.
IDs must be unique **within a service**. Missing, negative, duplicate, quoted,
or out-of-range IDs fail generation with a diagnostic and nonzero exit status.
Reordering declarations never changes their wire IDs. This does not require
explicit IDs on FlatBuffers table fields.

The generated names are `example::api::Echo`,
`example::api::Echo_Stub`, and the alias `example::api::Echo::Stub`.
They are **not** the old `EchoStub` spelling. Methods take protobuf
`RpcController`/`Closure` and `brpc::flatbuffers::Message` parameters. Derive from
`Echo` and override the schema methods; pass a `brpc::Channel` initialized with
`ChannelOptions::protocol = "fb_rpc"` to a stub, or any other implementation of
`brpc::flatbuffers::RpcChannel`. Register the implementation with
`Server::AddFlatBuffersService`. See [FlatBuffers RPC](../../docs/en/flatbuffers.md)
for ownership, protocol limitations, and response verification. Channel ownership
defaults to borrowed; `Service::STUB_OWNS_CHANNEL` transfers ownership to the stub.

This intentionally bounded generator supports unary table RPCs, multiple
services/methods, namespaces, included request/response tables, and absent
optional strings. It rejects streaming and C++ keywords in service, method,
request/response type and namespace names, including `module`, `import` and
`synchronized`. It also rejects method names that collide with generated
service APIs. Services cannot be named
`Stub`, `descriptor`, `GetDescriptor`, or `FBCallMethod`, because these names
are also members of the generated service class. Generated service and stub
class names must be distinct from other services, schema types and namespace
prefixes, including those in imported schemas. The generator does not predict
the C++ helpers emitted by each `flatc` release. Compile the outputs together
to catch collisions with table builders, enum values or root helpers. C++ reserved
identifiers are rejected in the scopes where they are reserved. A service name
ending in `_` is also rejected because its `_Stub` suffix would produce `__`.
Global service names also cannot shadow
namespaces introduced by the generated header (`brpc`, `butil`, `flatbuffers`,
`google`, or `std`). Schema file basenames may contain ASCII letters, digits,
underscores, dots, and hyphens. The header and source are staged under an
output-directory lock before publication. A failure restores the previous pair
when possible; if rollback also fails, the generator
attempts to remove both final outputs and reports that manual cleanup is needed
when the filesystem refuses. The standalone generator currently requires POSIX
file-locking semantics, including on Linux and macOS.
Service header guards preserve the exact filename and first exported service's
fully-qualified identity. They distinguish punctuation/case and same basenames
in different namespaces without depending on checkout or output paths. Schemas
included together must still define distinct fully-qualified C++ services.

## Descriptor and completion contracts

- `Echo::descriptor()` owns a `ServiceDescriptor` in a function-local static
  RAII holder. C++11 initialization is thread-safe; the holder and its owned
  method descriptors are destroyed normally at process exit. There is no
  leaked singleton allocation or unsynchronized lazy initialization.
- The descriptor table contains the namespace prefix, service name, ordered
  method names, and explicit IDs. Stubs use `method(position)`; service dispatch
  switches on the stable `method->index()`.
- Service dispatch checks descriptor ownership and identity, non-null request
  and response, and `request->Verify<RequestType>()` before calling user code.
- Invalid calls, null stub channels, and default unimplemented methods call
  `controller->SetFailed()` when a controller exists, then run non-null `done`
  exactly once. Null controllers and callbacks are tolerated on failure.
- Successful dispatch transfers completion responsibility to the user method.
  The generated dispatcher does not run `done` again, so asynchronous service
  implementations remain possible. User methods and channel implementations
  must themselves honor the exactly-once completion contract.

## Using another FlatBuffers version

To verify a different release, install it in a private prefix. The example
below uses 23.5.26. Set `CMAKE_INSTALL_LIBDIR=lib` so `verify.sh` can find
`lib/libflatbuffers.a`. Bazel uses the separate 25.2.10 archive declared in
`MODULE.bazel` and `WORKSPACE`.

```sh
git clone --depth 1 --branch v23.5.26 https://github.com/google/flatbuffers.git /tmp/flatbuffers-23.5.26
cmake -S /tmp/flatbuffers-23.5.26 -B /tmp/flatbuffers-23.5.26/build \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/tmp/flatbuffers-23.5.26-install \
  -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DFLATBUFFERS_BUILD_TESTS=OFF
cmake --build /tmp/flatbuffers-23.5.26/build --target install -j4
```

From the bRPC source tree, run verification with the new prefix and a fresh
build directory. The build generates the FRPC metadata header automatically.

```sh
FLATBUFFERS_PREFIX=/tmp/flatbuffers-23.5.26-install \
  bash tools/flatbuffers/verify.sh /tmp/brpc-fb23-verify
```

After switching versions, regenerate application bindings and rebuild the
application against the same FlatBuffers installation.

## Pre-submit verification

For self-contained local codegen verification, run:

```sh
CXX=clang++ bash tools/flatbuffers/verify.sh /tmp/brpc-codegen-verify
```

Install CMake, a C++ compiler, protobuf, gflags, LevelDB, OpenSSL, zlib, and
Gperftools first. The root unit-test configuration requires Gperftools even
when only the FlatBuffers target is built.
Use `CMAKE_PREFIX_PATH` for non-system dependencies (on macOS, select the desired
Homebrew protobuf prefix). The script fetches SHA-256-pinned official FlatBuffers
25.2.10 and GTest 1.12.0 archives (URLs and hashes are in `verify.sh`). It enables
`BUILD_UNIT_TESTS`, selects the matching `flatc`, and supplies GTest source through
`BRPC_SYSTEM_GTEST_SOURCE_DIR` with `DOWNLOAD_GTEST=OFF`; no system GTest package
is needed. It builds and runs `brpc_flatbuffers_unittest`, rejecting zero-case,
disabled, or skipped runs, then builds the generator and runs both codegen
acceptance and runtime tests. Missing tests or failures stop the script.
`FLATBUFFERS_PREFIX` may reuse an existing matching installation.
The default `CODEGEN_RUNTIME=ON` includes the core and runtime tests.
`CODEGEN_RUNTIME=OFF` only builds the generator and runs compile-only acceptance;
it skips GTest, the core bRPC build/unit tests, and runtime tests, even when reusing
a build directory.

The [FlatBuffers ON workflow](../../.github/workflows/flatbuffers-on.yml)
tests 2.0.0, 23.5.26 and 25.2.10 on Ubuntu with CMake and GCC. On macOS it
tests 25.2.10 with both `protobuf@29` and `protobuf@21`. CI uses GTest 1.14.0
and also runs `brpc_flatbuffers_protocol_unittest`, ON/OFF layout probes,
Make/Bazel checks and the `example/benchmark_fb` smoke test.
The [runner](../../.github/scripts/flatbuffers-on.py) saves commands, logs,
XML reports and `summary.json` under `evidence/` in the work directory.
For local runs with `--flatbuffers-version` or `--flatbuffers-prefix`, see the
[ON gate instructions](../../docs/en/flatbuffers.md#additional-tests-and-the-on-gate)
([中文](../../docs/cn/flatbuffers.md#库单测与-on-gate)).

For generator changes, add both rejected and accepted schemas, compile the
actual output of both generators, and demonstrate that a new regression fails
before the fix. Check generated symbol families and global/nested/imported
scopes rather than only the reported spelling. Record compiler, dependency,
SDK, flags, and source hashes; the script prints tool versions, build directories,
archive hashes, verbose CTest results, and the core GTest XML report path.
The same script does not make different runner/compiler versions equivalent.
Ordinary FlatBuffers-OFF jobs are not codegen evidence.

## Independent acceptance tests

No root build file needs modification. The default standalone build enables
CTest and additionally needs matching official `flatc`, protobuf, and gflags
development headers. The commands below use CMake/CTest 3.17+ for
`--no-tests=error` (the standalone generator itself has a CMake 3.10 minimum):

```sh
cmake -S tools/flatbuffers -B /tmp/brpc-codegen-build -DBUILD_TESTING=ON
cmake --build /tmp/brpc-codegen-build -j2
(cd /tmp/brpc-codegen-build && ctest --no-tests=error --output-on-failure)
```

The build compiles the generated service against the real bRPC headers. CTest
rejects missing/duplicate/negative/overflow/string IDs, streaming RPCs, C++20
keywords, and service/stub names that collide with schema types, namespace
prefixes or other service/stub names.
Test-only fault injection covers staging, backup, publication, and rollback
failures; concurrent publishers must also leave a consistent pair. The suite
then compiles the generated service and self-contained header for C++17-or-newer
compatibility, sparse IDs, reordered methods, global/nested
namespaces, zero/max IDs, and included table types. Test configuration headers
and generated artifacts stay in the standalone build directory, not in the
source tree. The name-shadowing cases are compile-only by default; pass
`RUNTIME_LIBRARIES` when invoking `acceptance.cmake` directly to exercise their
runtime checks as well.

Expect **one** CTest named `flatbuffers_codegen_acceptance` in this mode. Its
inner checks also compile colliding-basename headers alone and together in both
orders, and compare regenerated bytes after relocating the schema. An empty
CTest selection is not acceptance.

To enable additional behavior tests against an **already built**
FlatBuffers-enabled bRPC library, use matching runtime headers/dependencies and
an existing library. A shared library avoids having to reconstruct all static
platform link dependencies. Build it with root `BUILD_SHARED_LIBS=ON` and target
`brpc-shared` first; use `.dylib` on macOS instead of `.so`:

```sh
BRPC_LIBRARY=/absolute/path/to/FB-on/output/lib/libbrpc.so
cmake -S tools/flatbuffers -B /tmp/brpc-codegen-build \
  -DBUILD_TESTING=ON \
  -DBRPC_CODEGEN_BRPC_LIBRARY="$BRPC_LIBRARY"
cmake --build /tmp/brpc-codegen-build -j2
(cd /tmp/brpc-codegen-build && ctest --no-tests=error --output-on-failure)
```

Expect **two** CTests in this mode: `flatbuffers_codegen_acceptance` and
`flatbuffers_codegen_runtime`. For non-default dependency installations, pass
their prefixes through `CMAKE_PREFIX_PATH`; modern Protobuf needs its CMake
config package and Abseil. A static `libbrpc.a` is also accepted, but the caller
must supply its complete transitive/platform link requirements (including macOS
frameworks where needed) via `BRPC_CODEGEN_EXTRA_LIBRARIES`.

The runtime test covers concurrent first descriptor access, sparse
stub/dispatch mapping, absent and present strings, invalid/foreign/forged
methods, failed request verification, null arguments, unimplemented methods,
exactly-once error callbacks (including self-deleting closures), deferred
completion, and channel ownership. It uses a local abstract channel; no network
RPC compatibility is claimed.

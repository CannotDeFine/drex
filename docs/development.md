# Development Guide

## Toolchain

DReX requires Git, CMake 3.22 or newer, Python 3, ripgrep, clang-format, and a
C++17 compiler. The dependency bootstrap installs pinned Protobuf, bRPC, and
Abseil artifacts under `3rdparty/install`; OpenSSL, gflags, and LevelDB are
system dependencies.

Optional developer tools:

- clang-tidy 14 or newer;
- ShellCheck for shell diagnostics;
- actionlint for GitHub Actions workflow diagnostics;
- Ruby for YAML syntax validation;
- AddressSanitizer and UndefinedBehaviorSanitizer support in the compiler;
- ThreadSanitizer support in the compiler when changing concurrent code;
- a CUDA Toolkit when changing CUDA applications.

The NVIDIA resource provider is compiled with NVML when `nvml.h` and
`libnvidia-ml` are discoverable. The CUDA Driver API is also optional and adds
streaming-multiprocessor counts when available. Missing GPU dependencies do not
break CPU-only builds; the runtime provider reports that it is unavailable and
the hardware test is skipped.

## CMake presets

`standard` builds the normal release configuration and enables tests.

```sh
cmake --preset standard
cmake --build --preset standard
ctest --preset standard
```

`sanitizer` builds a debug configuration with AddressSanitizer and
UndefinedBehaviorSanitizer. LeakSanitizer is disabled in the shared preset
because it cannot run under ptrace-based managed environments; enable
`detect_leaks=1` explicitly on a compatible release-validation host.
When investigating server shutdown reports, check the full allocation
stack. In the pinned bRPC source, `Server::StartInternal` allocates a
`bthread_keytable_pool_t` and `Server::Join` destroys its contents but
intentionally keeps the descriptor alive for late bthreads. An uninstrumented
bRPC dependency can report that allocation once per server start under
LeakSanitizer. Compare runs with different batch counts and inspect other
stacks independently; this is not a blanket exemption for server leaks.

```sh
cmake --preset sanitizer
cmake --build --preset sanitizer
ctest --preset sanitizer
```

`lint` attaches the repository clang-tidy configuration to first-party
targets. Every enabled clang-tidy diagnostic is an error. The CMake integration
anchors its header filter to the repository's first-party source directories,
so generated protobuf and third-party headers are not mistaken for DReX source.
The preset requires `clang-tidy` to be installed.

```sh
cmake --preset lint
cmake --build --preset lint
```

`thread-sanitizer` is a separate debug configuration for races in first-party
concurrent code. It is intentionally incompatible with the ASan/UBSan preset.
Run it for Controller coordination, Agent command delivery, task execution, or
resource-accounting changes on a host where ThreadSanitizer is supported. The
preset runs the explicitly labelled `tsan` suite: deterministic first-party
tests that do not start the bRPC runtime. bRPC integration tests remain outside
this suite because the pinned external bRPC/Protobuf binaries are not validated
as ThreadSanitizer-clean.

On this WSL setup GCC's ThreadSanitizer can fail before main with
`unexpected memory mapping`. To use an independent build with Clang 18
and GCC-built Abseil, the following preserves the older C++ symbol mangling
for Abseil's constrained log operators. It does not disable race checks.

```sh
cmake --preset thread-sanitizer -B build/tsan-clang18 -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18 -DCMAKE_CXX_FLAGS=-fclang-abi-compat=17
cmake --build build/tsan-clang18 -j 3
ctest --test-dir build/tsan-clang18 -L tsan --output-on-failure
```

Keep the compute executor's value types independent of the bRPC transport.
Pulling the bRPC worker into the unit test links its pthread hooks, which
can interfere with ThreadSanitizer's own synchronization instrumentation.

```sh
cmake --preset thread-sanitizer
cmake --build --preset thread-sanitizer
ctest --preset thread-sanitizer
```

Use `CMakeUserPresets.json` for local-only overrides; it is intentionally
ignored by Git.

## Formatting

`scripts/format.sh` operates on changed managed source files by default,
including independent experiments. `--all` covers the complete core and experiment
source set; the complete experiment CUDA baseline is additionally enforced by
`scripts/check_cuda.sh`.

```sh
./scripts/format.sh
./scripts/format.sh --check
./scripts/format.sh --all --check
```

The unified `scripts/check.sh` entrypoint always checks the complete core source
formatting baseline, every changed managed source file, and the complete CUDA
experiment baseline. CI, Git hooks, and local validation call this entrypoint
so the check policy has one implementation.

When `DREX_FORMAT_BASE` is set, changed committed files are selected from that
base while staged, unstaged, and untracked local source files are still included.
An invalid base is an error rather than a reason to silently reduce coverage.

## Unified checks

`scripts/check.sh` is the only supported check orchestrator. Its default mode
runs:

1. whitespace, conflict-marker, generated-artifact, and unmanaged-source policy;
2. CMake preset, CI YAML, actionlint when installed, documentation, and source-text validation;
3. commit-message validation when `DREX_COMMIT_BASE` is set;
4. Bash syntax and ShellCheck when available;
5. complete core and experiment source formatting and all changed managed sources;
6. standard build and unit tests;
7. ASan/UBSan build and unit tests;
8. ThreadSanitizer build and tests when `DREX_RUN_THREAD_SANITIZER=1`;
9. clang-tidy when available;
10. formatting and warning-clean compilation of standalone CUDA sources when
   `nvcc` is available.

`--repository-only` runs items 1–5 for fast CI policy feedback.
`--commit-message-file <path>` is used by the managed Git hook.
An optional RDMA build selected with `DREX_RDMA_BUILD_DIR` is also configured,
built, and tested. This gate enables tests and rejects an empty test suite;
it does not validate physical RDMA negotiation. See [RDMA transport](rdma.md).

The CI workflow installs a checksum-pinned actionlint binary, so workflow
syntax errors are never skipped there. Local actionlint, ShellCheck, Ruby,
clang-tidy, and CUDA checks report a visible skip when their tool is absent.

## Hardware acceptance

TCP is the default RPC transport and has no RDMA toolchain requirement. Optional
RDMA builds use `scripts/build_deps.sh --with-rdma` and
`-DDREX_ENABLE_RDMA=ON`; see [RDMA transport](rdma.md). The standard development
gate tests configuration and preserves TCP integration, not physical RDMA
negotiation or performance.

CTest labels distinguish deterministic tests from physical hardware checks.
The labelled hardware wrapper fails when no matching test exists or any test is
skipped, so it is suitable for an acceptance record on a real device node:

```sh
./scripts/run_hardware_tests.sh --build-dir build/standard
```

Run this on each GPU Agent. A successful provider check is necessary but not
sufficient for GPU execution; use [GPU Acceptance](gpu-acceptance.md) to
exercise remote task submission and a runtime XSched UP share update.

## Installation

CMake installs the Controller, Agent, Client, and operator documentation. It
does not bundle bRPC, Protobuf, or system shared libraries. Build the pinned
third-party prefix for the target host, configure DReX with that same absolute
prefix, and then install DReX:

```sh
DREX_DEPS_PREFIX="$(pwd -P)/3rdparty/install"
DREX_INSTALL_PREFIX="$(pwd -P)/build/install"
RPC_THIRD_PARTY_PREFIX="$DREX_DEPS_PREFIX" ./scripts/build_deps.sh
cmake --preset standard -DRPC_THIRD_PARTY_PREFIX="$DREX_DEPS_PREFIX"
cmake --build --preset standard
cmake --install build/standard --prefix "$DREX_INSTALL_PREFIX"
export PATH="$DREX_INSTALL_PREFIX/bin:$PATH"
```

The Client is installed as both `drex` and the compatible `drex-client`.
See [Client CLI](client.md) to configure a default Controller and use the compact
status tables.

The installed executables retain the configured third-party runtime-library
path. Use a stable absolute prefix and install the target host's system
dependencies before starting any DReX process. Service management remains an
operator deployment choice; DReX does not install a system service.

GPU nodes can opt into a pinned XSched build with
`./scripts/build_deps.sh --with-xsched=cuda`, bundle that runtime using
`-DDREX_BUNDLE_XSCHED=ON`, and launch it together with the Agent through
`drex-node --config=node.json`. CPU-only installations do not need XSched.
See [Node Deployment](node-deployment.md) for configuration, prerequisites,
ownership, and shutdown behavior. The launcher requires Python 3.10 or newer.

## Path conventions

Do not commit developer-specific absolute paths or assume a checkout or
deployment location. Use repository-relative documentation links and paths,
configuration-relative paths in node JSON, and explicit variables for paths on
remote devices. Resolve paths from the actual checkout or configuration at
runtime when an API requires absolute paths. Client task paths belong to the
selected Agent's filesystem, so never resolve them from the Client's checkout.

Linux interfaces such as `/proc`, `/sys`, and `/dev`, standard tool-discovery
locations, and synthetic test paths are not developer-specific deployment
paths. Preserve those interfaces and the absolute-path validation required by
execution policy. Temporary files must be uniquely created; new scripts should
honor the system temporary-directory setting rather than fix a local path.

## Source text and comments

First-party comments, Python docstrings, and operator-facing messages must be
written in English. Do not embed literal emoji or localized text in source.
Use Unicode escapes in string fixtures when testing non-ASCII identifiers,
combining marks, terminal injection, or wide-glyph alignment; retain the actual
runtime bytes and coverage. Table borders and punctuation used by the terminal
presentation are not emoji and remain supported. Third-party implementations
and generated artifacts are outside this source policy.

`scripts/check_source_text.py`, called by `scripts/check.sh`, checks tracked and
untracked managed sources for literal CJK text and emoji, including test code,
scripts, protocol definitions, and configuration. It fails on unreadable or
invalid UTF-8 sources and on repository-enumeration errors. This deterministic
text scan is not a natural-language detector or a measure of comment quality.

Document public API contracts in headers and non-obvious implementation logic
near the relevant code. Explain ownership and dependency lifetimes, concurrency
requirements, input constraints, failure/retry behavior, side effects, and units
where they matter. In particular, describe lease-generation fencing, deferred
capacity release, at-least-once command delivery, and backend isolation limits.
Keep Python entrypoints and reusable helpers documented with focused docstrings.

Comments must describe verified behavior, not desired behavior. Put shared
contracts on the interface rather than repeating them on every override; simple
accessors do not need redundant prose. Update comments when behavior changes,
and review their accuracy alongside tests. Do not mechanically add empty
function templates or explain every statement.

## Script conventions

Executable scripts use lower `snake_case` names, with action-oriented names for
entrypoints and a `_test.sh` suffix for shell tests. Functions and local
variables use lower `snake_case`; script-level constants and DReX environment
controls use upper `DREX_*` names. External names that intentionally mirror
another interface, such as the CMake cache variable `RPC_THIRD_PARTY_PREFIX`,
retain that interface's spelling. Long command-line options use `kebab-case`.

User-facing shell entrypoints share `scripts/lib/console.sh`. It provides the
DReX banner, numbered phases, pass/skip/fail status, and elapsed-time summary.
Decoration and color are enabled only on an interactive terminal; redirected
output, CI logs, and `NO_COLOR` mode remain plain text.

## Testing policy

- Unit tests must not require a network service, accelerator, or root access.
- Integration tests may start loopback services but must use isolated temporary
  workspaces and deterministic timeouts.
- Accelerator tests must declare their hardware and driver prerequisites and
  report a skip when the environment does not satisfy them.
- Bug fixes require a regression test whenever the behavior can be reproduced
  deterministically.

## Generated and experimental artifacts

Generated protobuf sources belong in the build tree. Models, engine files,
benchmark results, logs, and compiled experiment outputs are local artifacts
and must not be added to source control.

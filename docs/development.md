# Development Guide

## Toolchain

DReX requires CMake 3.22 or newer and a C++17 compiler. The dependency
bootstrap installs pinned Protobuf, bRPC, and Abseil artifacts under
`3rdparty/install`; OpenSSL, gflags, and LevelDB are system dependencies.

Optional developer tools:

- clang-format 14 or newer;
- clang-tidy 14 or newer;
- AddressSanitizer and UndefinedBehaviorSanitizer support in the compiler;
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

Use `CMakeUserPresets.json` for local-only overrides; it is intentionally
ignored by Git.

## Formatting

`scripts/format.sh` operates on changed managed source files by default,
including standalone applications. `--all` covers the complete core system
source set; the complete CUDA application baseline is additionally enforced by
`scripts/check_cuda.sh`.

```sh
./scripts/format.sh
./scripts/format.sh --check
./scripts/format.sh --all --check
```

The unified `scripts/check.sh` entrypoint always checks the complete core source
formatting baseline, every changed managed source file, and the complete CUDA
application baseline. CI, Git hooks, and local validation call this entrypoint
so the check policy has one implementation.

When `DREX_FORMAT_BASE` is set, changed committed files are selected from that
base while staged, unstaged, and untracked local source files are still included.
An invalid base is an error rather than a reason to silently reduce coverage.

## Unified checks

`scripts/check.sh` is the only supported check orchestrator. Its default mode
runs:

1. whitespace, conflict-marker, and generated-artifact policy;
2. CMake preset, CI YAML, and documentation validation;
3. commit-message validation when `DREX_COMMIT_BASE` is set;
4. Bash syntax and ShellCheck when available;
5. complete core source formatting and all changed application sources;
6. standard build and unit tests;
7. ASan/UBSan build and unit tests;
8. clang-tidy when available;
9. formatting and warning-clean compilation of standalone CUDA sources when
   `nvcc` is available.

`--repository-only` runs items 1–5 for fast CI policy feedback.
`--commit-message-file <path>` is used by the managed Git hook.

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
benchmark results, logs, and compiled application outputs are local artifacts
and must not be added to source control.

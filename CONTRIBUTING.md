# Contributing to DReX

DReX accepts focused changes that keep the `master` branch buildable, testable, and
reviewable. This repository is building its own resource controller and agent;
external projects may inform requirements but must not be copied without a
compatible license and an explicit project decision.

## Before making a change

1. Follow the [development workflow](docs/workflow.md), including its
   Definition of Done.
2. Read the [architecture](docs/architecture.md) and preserve its controller,
   agent, client, and adapter boundaries.
3. Keep the change limited to one logical outcome.
4. Add or update tests for behavior changes.
5. Update user-facing documentation when an interface or workflow changes.
6. Write documentation, source comments, docstrings, and operator messages in
   English. Document public interface contracts and non-obvious invariants;
   follow the [source conventions](docs/development.md#source-text-and-comments).

## Configure and build

Initialize and build the pinned dependencies once:

```sh
git submodule update --init 3rdparty/protobuf 3rdparty/brpc
./scripts/build_deps.sh
```

Use a CMake preset for day-to-day development:

```sh
cmake --preset standard
cmake --build --preset standard
ctest --preset standard
```

Available presets are documented in [development.md](docs/development.md).

## Format and validate

Format changed first-party C, C++, and CUDA files:

```sh
./scripts/format.sh
```

Run all locally available checks before requesting review:

```sh
./scripts/check.sh
```

The check entrypoint validates repository policy, configuration, documentation,
source text, commit messages when a base revision is provided, shell scripts,
and all core source formatting. It then builds and tests the standard and
sanitizer configurations, runs clang-tidy when installed, and compiles all
standalone CUDA sources when `nvcc` is available. Optional toolchain skips are
reported.

## Review expectations

- Explain the behavior and motivation, not just the edited files.
- Call out compatibility, security, scheduling, and resource-accounting risks.
- Include the commands and environment used for validation.
- Do not hide unrelated cleanup inside a feature or fix.

See [Git Guidelines](docs/git-guidelines.md) for commit structure and message
format.

Install the repository-managed commit-message and pre-push hooks if you commit
locally:

```sh
./scripts/install_hooks.sh
```

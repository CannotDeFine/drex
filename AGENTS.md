# DReX Repository Rules

These instructions apply to the entire repository.

## Project direction

- DReX is an independently implemented heterogeneous resource management and
  remote execution system.
- Use bRPC as the only RPC transport in DReX first-party code. Do not introduce
  a second RPC runtime or code-generation toolchain.
- Keep the runtime split into a global controller, per-node agents, and clients.
- Treat XSched as an optional external scheduling backend behind a DReX-owned
  adapter. Do not vendor or modify XSched as part of ordinary DReX changes.
- Do not copy code from Heterogenous-ResourcePool. It is a behavioral reference
  only and is not a DReX source or build dependency.

## Change discipline

- Preserve unrelated user changes and dirty-worktree files.
- Keep changes atomic and scoped to one logical behavior.
- Do not combine formatting-only changes with behavioral changes.
- Do not commit build trees, generated protobuf sources, models, experiment
  results, credentials, logs, or machine-specific configuration.
- Do not hard-code checkout or deployment paths. Prefer relative configuration
  paths or runtime-resolved variables; required Linux interfaces and synthetic
  test paths are exceptions. Preserve device-side absolute-path validation.
- Public protocol changes require compatibility analysis and documentation.

## C++ and API rules

- Write first-party comments, docstrings, and operator messages in English.
  Do not embed literal emoji or localized text in source; use escaped Unicode
  fixtures when testing text handling. Terminal borders are presentation.
- Document public interfaces and non-obvious logic in English, including
  ownership, concurrency, preconditions, side effects, errors, and units where
  relevant. Keep comments synchronized with behavior; avoid boilerplate that
  merely repeats identifiers or simple accessors.
- Use the repository `.clang-format` and `.clang-tidy` configurations.
- Prefer RAII, value semantics, explicit ownership, and narrow interfaces.
- Avoid new global mutable state, raw owning pointers, shell command assembly,
  and hard-coded machine paths.
- Keep `main` functions limited to configuration and composition.
- Place reusable behavior in libraries with unit tests.
- New protobuf APIs belong in a versioned DReX package. Never reuse a removed
  protobuf field number.
- New external integrations must be expressed through DReX-owned interfaces so
  that they can be disabled or replaced.

## Required validation

Run the repository check entrypoint before handing off a change:

```sh
./scripts/check.sh
```

When a required toolchain is unavailable, report the skipped check. Changes to
CUDA code require a CUDA-capable environment before release.

Follow `CONTRIBUTING.md` and `docs/git-guidelines.md` for review and commit
requirements.

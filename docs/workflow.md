# Development Workflow

## Purpose

DReX uses a small, executable development process. Documentation explains the
rules, while Git hooks, `scripts/check.sh`, and CI enforce the same rules. The
shared `master` branch must remain buildable after every commit.

## Change lifecycle

Every change follows this sequence:

1. Define one observable outcome and its acceptance criteria. Update
   `docs/requirements.md` when the project capability changes.
2. Inspect the worktree before editing. Identify unrelated user changes,
   generated artifacts, experiments, and external source directories.
3. Record design decisions that affect component boundaries, public protocols,
   persistence, security, scheduling, or compatibility.
4. Implement one logical behavior with its tests, build wiring, and necessary
   documentation.
5. Run the unified validation entrypoint.
6. Review the complete diff for scope, ownership, generated files, machine
   paths, credentials, and compatibility.
7. Create one atomic commit using the format in `git-guidelines.md`.
8. Push only after the pre-push checks pass. CI repeats repository, build,
   sanitizer, lint, and test checks in a clean environment.

Do not place work-in-progress commits on the shared branch. When a correction
is needed after a commit has been shared, add a new atomic commit instead of
rewriting history.

## Local commands

Install the managed hooks once per clone:

```sh
./scripts/install_hooks.sh
```

The commit-message hook validates the message format. The pre-push hook runs
the complete project check:

```sh
./scripts/check.sh
```

During development, the repository-only mode provides faster feedback without
replacing the required full check:

```sh
./scripts/check.sh --repository-only
```

Optional tools may be skipped during local iteration when the script reports
the skip. A release or related hardware/toolchain change must run with its
required tools available.

## Worktree ownership

Uncommitted files are not assumed to belong to the current task. Preserve and
separate changes whose intent is not known. In particular:

- experiment scripts and results are separate from production features;
- formatting-only cleanup is separate from behavior changes;
- generated protobuf sources and build outputs are never committed;
- `xsched/` and `Heterogenous-ResourcePool/` are external reference trees and
  are never staged as DReX source;
- a feature commit may include implementation, headers, tests, CMake wiring,
  protocol changes, and documentation when they form one behavior.

Use `git status --short` and `git diff --check` before staging. Review the exact
staged set with `git diff --cached` before committing.

## Definition of Done

A change is done only when all applicable statements are true:

- the behavior and acceptance criteria are explicit;
- the implementation respects controller, agent, client, and adapter
  boundaries;
- deterministic tests cover normal behavior, rejection, cleanup, and relevant
  failure paths;
- public protobuf changes include compatibility analysis and never reuse field
  numbers;
- resource accounting remains atomic and capacity cannot be silently
  overcommitted;
- hardware-support claims identify simulated, provider-integration, or
  physical-hardware evidence; physical claims include the matching labelled
  hardware suite and, for GPU execution, the GPU acceptance result;
- user-facing interfaces and operational workflows are documented;
- no unrelated edit, generated artifact, local path, credential, or external
  source tree is included;
- `./scripts/check.sh` passes with any skips understood and reported;
- the commit is independently buildable, reviewable, and revertible.

## Review and merge

Reviewers evaluate behavior and risk rather than file count. Pull requests use
the repository template to record validation, compatibility, resource
accounting, security, and hardware-evidence considerations. Required CI checks
must pass before merging to `master`.

Branch protection is configured in the Git hosting service rather than in the
repository. It should require the `commit-policy` and `build-test-lint` jobs and
prevent force pushes to the shared branch.

#!/usr/bin/env bash
set -euo pipefail

if (($# != 1)); then
    echo "Usage: $0 <repository-root>" >&2
    exit 2
fi

repository_root="$(cd "$1" && pwd)"
test_directory="$(mktemp -d /tmp/drex-repository-policy.XXXXXX)"
worktree="$test_directory/worktree"

cleanup() {
    if [[ "$test_directory" == /tmp/drex-repository-policy.* &&
        -d "$test_directory" ]]; then
        rm -rf -- "$test_directory"
    fi
}
trap cleanup EXIT

git clone --no-hardlinks --quiet "$repository_root" "$worktree"
cp "$repository_root/scripts/check.sh" "$worktree/scripts/check.sh"
cp "$repository_root/scripts/lib/rdma_checks.sh" "$worktree/scripts/lib/rdma_checks.sh"
cp "$repository_root/scripts/check_source_text.py" "$worktree/scripts/check_source_text.py"
git -C "$worktree" config user.email "drex-policy-test@example.invalid"
git -C "$worktree" config user.name "DReX repository policy test"

printf 'generated object fixture\n' >"$worktree/repository-policy-fixture.o"
git -C "$worktree" add --force repository-policy-fixture.o
git -C "$worktree" commit -m "[test]: add repository policy fixture" \
    >/dev/null

base="$(git -C "$worktree" rev-parse HEAD^)"
set +e
output="$(
    cd "$worktree"
    DREX_COMMIT_BASE="$base" DREX_FORMAT_BASE="$base" \
        ./scripts/check.sh --repository-only 2>&1
)"
status=$?
set -e

if ((status == 0)); then
    echo "repository policy accepted a committed generated artifact" >&2
    exit 1
fi
if [[ "$output" != *"generated or local artifact must not be committed"* ]]; then
    echo "repository policy failed for an unexpected reason" >&2
    printf '%s\n' "$output" >&2
    exit 1
fi

#!/usr/bin/env bash
set -euo pipefail

if (($# != 1)); then
    echo "Usage: $0 <documentation-checker>" >&2
    exit 2
fi

readonly documentation_checker="$1"
test_directory="$(mktemp -d /tmp/drex-documentation-check.XXXXXX)"
readonly test_directory

cleanup() {
    if [[ "$test_directory" == /tmp/drex-documentation-check.* &&
        -d "$test_directory" ]]; then
        rm -rf -- "$test_directory"
    fi
}
trap cleanup EXIT

mkdir -p "$test_directory/scripts" "$test_directory/docs" "$test_directory/experiments/01-example"
cp -- "$documentation_checker" "$test_directory/scripts/check_docs.py"
git -C "$test_directory" init --quiet

expect_broken_link() {
    local expected_document="$1"
    local output=""
    local status=0

    set +e
    output="$(python3 "$test_directory/scripts/check_docs.py" 2>&1)"
    status=$?
    set -e

    if ((status == 0)); then
        echo "documentation checker accepted a broken link in $expected_document" >&2
        exit 1
    fi
    if [[ "$output" != *"$expected_document: broken local link"* ]]; then
        echo "documentation checker did not report $expected_document" >&2
        printf '%s\n' "$output" >&2
        exit 1
    fi
}

printf '[missing](missing-root.md)\n' >"$test_directory/README.md"
printf '# Guide\n' >"$test_directory/docs/guide.md"
expect_broken_link "README.md"

printf '# Repository\n' >"$test_directory/README.md"
printf '![missing](missing-image.png)\n' >"$test_directory/docs/guide.md"
expect_broken_link "docs/guide.md"

printf '# Guide\n' >"$test_directory/docs/guide.md"
printf '[missing](missing-experiment.md)\n' >"$test_directory/experiments/01-example/README.md"
expect_broken_link "experiments/01-example/README.md"

printf '# Experiment\n' >"$test_directory/experiments/01-example/README.md"
python3 "$test_directory/scripts/check_docs.py" >/dev/null

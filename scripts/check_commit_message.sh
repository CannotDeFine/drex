#!/usr/bin/env bash
set -euo pipefail

if (($# != 1)); then
    echo "Usage: $0 <commit-message-file>" >&2
    exit 2
fi

readonly message_file="$1"
if [[ ! -r "$message_file" ]]; then
    echo "ERROR: commit message is not readable: $message_file" >&2
    exit 2
fi

subject="$(sed -n '1p' "$message_file")"
readonly allowed_types='feat|fix|refactor|perf|test|docs|build|ci|style|chore'
readonly subject_pattern="^\[(${allowed_types})\]: [a-z0-9].+"

if ((${#subject} > 72)); then
    echo "ERROR: commit subject exceeds 72 characters." >&2
    exit 1
fi

if [[ ! "$subject" =~ $subject_pattern ]]; then
    echo "ERROR: expected '[<type>]: <lowercase imperative summary>'." >&2
    echo "Allowed types: ${allowed_types//|/, }" >&2
    exit 1
fi

if [[ "$subject" == *. ]]; then
    echo "ERROR: commit subject must not end with a period." >&2
    exit 1
fi

if grep -Eq '^\[wip\]:|fixup!|squash!' "$message_file"; then
    echo "ERROR: work-in-progress, fixup, and squash commits are not accepted." >&2
    exit 1
fi

if ! awk '
    /^#/ { next }
    length($0) > 72 {
        printf "ERROR: commit message line %d exceeds 72 characters.\n", NR > "/dev/stderr"
        failed = 1
    }
    END { exit failed }
' "$message_file"; then
    exit 1
fi

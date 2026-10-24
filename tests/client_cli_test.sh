#!/usr/bin/env bash
set -euo pipefail

if (($# != 2)); then
    echo "Usage: $0 <drex> <drex-client>" >&2
    exit 2
fi

test_root="$(mktemp -d -t drex-client-cli.XXXXXX)"
trap 'rm -rf -- "$test_root"' EXIT
export XDG_CONFIG_HOME="$test_root/config"
unset DREX_CONTROLLER_ADDRESS

for binary in "$@"; do
    output="$("$binary" config set controller example.test:8070 --output=json)"
    [[ "$output" == '{"controller_address": "example.test:8070"}' ]]
    output="$("$binary" config get controller --output=json)"
    [[ "$output" == '{"controller_address": "example.test:8070"}' ]]
    output="$(DREX_CONTROLLER_ADDRESS=environment.test:8071 \
        "$binary" config get controller --output=json)"
    [[ "$output" == '{"controller_address": "environment.test:8071"}' ]]
    output="$(DREX_CONTROLLER_ADDRESS=environment.test:8071 \
        "$binary" config get controller --controller_address=explicit.test:8072 \
        --output=table)"
    [[ "$output" == 'Controller: explicit.test:8072' ]]
    if "$binary" config set controller changed.test:8070 --output=yaml \
        >"$test_root/output" 2>"$test_root/error"; then
        echo "invalid output format unexpectedly succeeded" >&2
        exit 1
    fi
    output="$("$binary" config get controller --output=json)"
    [[ "$output" == '{"controller_address": "example.test:8070"}' ]]
    if "$binary" get positional --task_id=different \
        >"$test_root/output" 2>"$test_root/error"; then
        echo "conflicting task IDs unexpectedly succeeded" >&2
        exit 1
    fi
    [[ ! -s "$test_root/output" ]]
done
echo "client_cli_test: PASS"

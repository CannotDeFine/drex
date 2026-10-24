#!/usr/bin/env bash
set -euo pipefail

controller="$1"
agent="$2"
client="$3"
rdma_compiled="$4"
temporary_directory="$(mktemp -d -t drex-rpc-options.XXXXXX)"
trap 'rm -rf -- "$temporary_directory"' EXIT

reject() {
    local diagnostic="$1"
    shift
    if "$@" >"$temporary_directory/stdout" 2>"$temporary_directory/stderr"; then
        echo 'invalid transport unexpectedly succeeded' >&2
        exit 1
    fi
    if ! grep -Fq "$diagnostic" "$temporary_directory/stderr"; then
        cat "$temporary_directory/stderr" >&2
        exit 1
    fi
}

reject 'transport must be tcp or rdma' "$controller" --rpc_transport=invalid
reject 'transport must be tcp or rdma' "$agent" --node_id=transport-test --advertise_address=127.0.0.1:8063 --rpc_transport=invalid
reject 'transport must be tcp or rdma' "$agent" --node_id=transport-test --advertise_address=127.0.0.1:8063 --listen_transport=invalid
reject 'transport must be tcp or rdma' "$client" nodes --controller_address=127.0.0.1:1 --rpc_transport=invalid

if [[ "$rdma_compiled" == 0 ]]; then
    reject 'RDMA transport was not compiled' "$controller" --rpc_transport=rdma
    reject 'RDMA transport was not compiled' "$agent" --node_id=transport-test --advertise_address=127.0.0.1:8063 --rpc_transport=rdma
    reject 'RDMA transport was not compiled' "$agent" --node_id=transport-test --advertise_address=127.0.0.1:8063 --listen_transport=rdma
    reject 'RDMA transport was not compiled' "$client" nodes --controller_address=127.0.0.1:1 --rpc_transport=rdma
fi

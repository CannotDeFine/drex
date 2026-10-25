#!/usr/bin/env bash
set -euo pipefail
experiment_directory="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 -B "$experiment_directory/../topology.py" cpu-e2e "$@"

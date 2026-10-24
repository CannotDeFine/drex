#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
exec python3 "$DREX_ROOT/scripts/lib/node_runtime.py" "$@"

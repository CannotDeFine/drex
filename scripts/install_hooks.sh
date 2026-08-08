#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT

git -C "$DREX_ROOT" config core.hooksPath .githooks
echo "Installed DReX Git hooks from .githooks/"

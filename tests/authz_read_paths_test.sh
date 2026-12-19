#!/usr/bin/env bash
# authorize() on every read path (review 2026-12 #7). authz_read_paths_test.sh <cellar-binary>
set -euo pipefail
BIN="${1:?usage: authz_read_paths_test.sh <cellar-binary>}"
DIR="$(cd "$(dirname "$0")/.." && pwd)"
export CEL_HOOKS_FILE="$DIR/tests/hooks_authz_read.lua"
exec python3 "$DIR/tests/run_with_server.py" "$BIN" "$DIR/tests/authz_read_paths_test.py"

#!/usr/bin/env bash
# LuaJIT re-entry regression: bulk rpc + rt_emit with a live subscriber. rt_bulk_test.sh <cellar-binary>
set -euo pipefail
BIN="${1:?usage: rt_bulk_test.sh <cellar-binary>}"
DIR="$(cd "$(dirname "$0")/.." && pwd)"
export CEL_HOOKS_FILE="$DIR/tests/hooks_rt_bulk.lua"
exec python3 "$DIR/tests/run_with_server.py" "$BIN" "$DIR/tests/rt_bulk_test.py"

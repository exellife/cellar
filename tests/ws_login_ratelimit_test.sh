#!/usr/bin/env bash
# WS LOGIN rate limit, direct and behind-proxy modes. ws_login_ratelimit_test.sh <cellar-binary>
set -euo pipefail
BIN="${1:?usage: ws_login_ratelimit_test.sh <cellar-binary>}"
DIR="$(cd "$(dirname "$0")/.." && pwd)"
export CEL_AUTH_RATELIMIT=3/60
WS_RL_MODE=direct python3 "$DIR/tests/run_with_server.py" "$BIN" "$DIR/tests/ws_login_ratelimit.py"
WS_RL_MODE=proxy CEL_TRUST_PROXY=1 python3 "$DIR/tests/run_with_server.py" "$BIN" "$DIR/tests/ws_login_ratelimit.py"

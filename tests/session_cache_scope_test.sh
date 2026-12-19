#!/usr/bin/env bash
# Session cache must be app-scoped (review 2026-12 #1): with CEL_SESSION_CACHE_TTL on,
# a token cached on a.example must NOT authenticate on b.example.
# session_cache_scope_test.sh <cellar-binary>
set -euo pipefail

BIN="${1:?usage: session_cache_scope_test.sh <cellar-binary>}"
APPS="$(mktemp -d)"
trap 'kill "${SRV:-0}" 2>/dev/null || true; rm -rf "$APPS"' EXIT

fail=0
chk() { if [ "$2" = "$3" ]; then echo "  ok    $1 ($2)"; else echo "  FAIL  $1: got '$2' want '$3'"; fail=1; fi; }

CEL_APPS_DIR="$APPS" CEL_LOG_LEVEL=error "$BIN" provision a.example admin@a secret123 >/dev/null 2>&1
CEL_APPS_DIR="$APPS" CEL_LOG_LEVEL=error "$BIN" provision b.example admin@b secret123 >/dev/null 2>&1

PORT=$(python3 -c "import socket;s=socket.socket();s.bind(('127.0.0.1',0));print(s.getsockname()[1]);s.close()")
CEL_PORT=$PORT CEL_APPS_DIR="$APPS" CEL_LOG_LEVEL=error CEL_AUTH_RATELIMIT=0 \
  CEL_SESSION_CACHE_TTL=60 "$BIN" >/dev/null 2>&1 &
SRV=$!
for _ in $(seq 1 50); do curl -s -o /dev/null "http://127.0.0.1:$PORT/health" && break; sleep 0.1; done
U="http://127.0.0.1:$PORT"

TOK=$(curl -s -H 'Host: a.example' -H 'Content-Type: application/json' \
      -d '{"email":"admin@a","password":"secret123"}' "$U/auth/login" |
      python3 -c 'import sys,json;print(json.load(sys.stdin).get("token",""))')
chk "login on a.example" "$([ -n "$TOK" ] && echo yes || echo no)" "yes"

me() { curl -s -o /dev/null -w '%{http_code}' -H "Host: $1" -H "Authorization: Bearer $TOK" "$U/schema"; }
chk "a.example /schema (fills cache)" "$(me a.example)" "200"
chk "a.example /schema (cache hit)"   "$(me a.example)" "200"
chk "b.example rejects a.example's token" "$(me b.example)" "401"
chk "a.example still accepts it"          "$(me a.example)" "200"

[ "$fail" = 0 ] && echo "SESSION CACHE SCOPE PASS" || { echo "SESSION CACHE SCOPE FAIL"; exit 1; }

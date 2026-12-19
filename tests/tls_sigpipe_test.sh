#!/usr/bin/env bash
# TLS SIGPIPE regression: boot with a self-signed cert and reset clients mid-write.
# tls_sigpipe_test.sh <cellar-binary>
set -euo pipefail
BIN="${1:?usage: tls_sigpipe_test.sh <cellar-binary>}"
DIR="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=127.0.0.1 \
    -keyout "$TMP/key.pem" -out "$TMP/cert.pem" >/dev/null 2>&1
export CEL_TLS_CERT="$TMP/cert.pem" CEL_TLS_KEY="$TMP/key.pem"
python3 "$DIR/tests/run_with_server.py" "$BIN" "$DIR/tests/tls_sigpipe_test.py"

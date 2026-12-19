#!/usr/bin/env bash
# `cellar create-app` — the provisioner contract (FEEDBACK: automated provisioning).
# One idempotent step: strict host check, bundle from a template (copied or
# symlinked), migrations, owner seeded as admin, on_provision(args, who) seeding,
# registration last. Failures leave nothing behind; a hand-made bundle is refused.
# create_app_test.sh <cellar-binary>
set -euo pipefail

BIN="${1:?usage: create_app_test.sh <cellar-binary>}"
W="$(mktemp -d)"
trap 'kill "${SRV:-0}" 2>/dev/null || true; rm -rf "$W"' EXIT
APPS="$W/apps"; T="$W/release"; CDB="$W/control.db"
export CEL_APPS_DIR="$APPS" CEL_CONTROL_DB="$CDB" CEL_PROVISION_DOMAIN="example.test" CEL_LOG_LEVEL=error

fail=0
chk() { if [ "$2" = "$3" ]; then echo "  ok    $1 ($2)"; else echo "  FAIL  $1: got '$2' want '$3'"; fail=1; fi; }
js()  { python3 -c "import json,sys; d=json.loads(sys.argv[1]); print(d.get('$1'))" "$2"; }

# --- the shared release (one copy of the code for every business) ---
mkdir -p "$T/public" "$T/migrations"
echo "RELEASE-1" > "$T/public/index.html"
cat > "$T/migrations/0001_init.sql" <<'SQL'
CREATE TABLE settings (id INTEGER PRIMARY KEY, key TEXT NOT NULL, value TEXT);
SQL
cat > "$T/policies.json" <<'JSON'
{ "_default": "allow" }
JSON
cat > "$T/hooks.lua" <<'LUA'
function on_provision(args, who)
  if args.fail then return false, "seed rejected" end
  if args.boom then error("kaboom") end
  cellar.exec('INSERT INTO settings (key, value) VALUES (?1, ?2)', { 'business', args.business })
  cellar.exec('INSERT INTO settings (key, value) VALUES (?1, ?2)', { 'seeded_by', who.role })
  for i = 1, cellar.len(args.locations) do
    cellar.exec('INSERT INTO settings (key, value) VALUES (?1, ?2)', { 'location', args.locations[i] })
  end
end
LUA
echo '{"business":"Shop One","locations":["Main St","Airport"]}' > "$W/seed.json"

ca() { "$BIN" create-app "$@"; }   # prints one JSON line; exit code = result

# --- create: linked release, password from env, seed from a file ---
set +e
OUT="$(CEL_ADMIN_PASSWORD=owner-pw-1 ca shop1.example.test --admin owner@shop1 --template "$T" --link --seed "$W/seed.json")"; RC=$?
set -e
chk "create shop1 -> exit 0" "$RC" "0"
chk "create shop1 -> created" "$(js created "$OUT")" "True"
chk "hooks.lua is a symlink to the release" "$(readlink "$APPS/shop1.example.test/hooks.lua")" "$(realpath "$T")/hooks.lua"
chk "public/ is a symlink to the release" "$(readlink "$APPS/shop1.example.test/public")" "$(realpath "$T")/public"
chk "data.db is a real file" "$([ -f "$APPS/shop1.example.test/data.db" ] && [ ! -L "$APPS/shop1.example.test/data.db" ] && echo yes)" "yes"
chk "no staging leftovers" "$(ls -A "$APPS/.staging" 2>/dev/null | wc -l)" "0"

# --- idempotent re-run ---
set +e; OUT="$(ca shop1.example.test --admin owner@shop1 --template "$T" --link)"; RC=$?; set -e
chk "re-run -> exit 0" "$RC" "0"
chk "re-run -> created=false" "$(js created "$OUT")" "False"

# --- a copied (not linked) app, and a passwordless owner, from stdin seed ---
set +e
OUT="$(echo '{"business":"Shop Two","locations":[]}' | ca shop2.example.test --admin owner@shop2 --template "$T" --seed - --email-verified)"; RC=$?
set -e
chk "create shop2 (copied, no password) -> exit 0" "$RC" "0"
chk "shop2 hooks.lua is a copy" "$([ -f "$APPS/shop2.example.test/hooks.lua" ] && [ ! -L "$APPS/shop2.example.test/hooks.lua" ] && echo yes)" "yes"

# --- host validation ---
for h in www.example.test a.b.example.test Shop.example.test evil.com shop_1.example.test x-.example.test "shop.example.test:8080" example.test; do
    set +e; ca "$h" --admin o@x --template "$T" >/dev/null; RC=$?; set -e
    chk "bad host '$h' -> exit 3" "$RC" "3"
done
set +e; ca -x.example.test --admin o@x 2>/dev/null >/dev/null; RC=$?; set -e
chk "host starting with '-' -> usage (exit 2)" "$RC" "2"
set +e; CEL_PROVISION_RESERVED="acme, beta" ca beta.example.test --admin o@x --template "$T" >/dev/null; RC=$?; set -e
chk "extra reserved label -> exit 3" "$RC" "3"

# --- a hand-made bundle is refused, untouched ---
CEL_CONTROL_DB= "$BIN" provision legacy.example.test admin@legacy legacy-pw >/dev/null 2>&1
BEFORE="$(cat "$APPS/legacy.example.test/hooks.lua" | md5sum)"
set +e; OUT="$(ca legacy.example.test --admin o@x --template "$T")"; RC=$?; set -e
chk "existing non-create-app bundle -> exit 4" "$RC" "4"
chk "...and it is untouched" "$(cat "$APPS/legacy.example.test/hooks.lua" | md5sum)" "$BEFORE"

# --- failures leave nothing behind (and are never registered) ---
for case in fail boom; do
    set +e; OUT="$(echo "{\"$case\":true}" | ca bad-$case.example.test --admin o@x --template "$T" --seed -)"; RC=$?; set -e
    chk "on_provision $case -> exit 1" "$RC" "1"
    chk "on_provision $case -> no app dir" "$([ -e "$APPS/bad-$case.example.test" ] && echo exists || echo gone)" "gone"
done
chk "on_provision false -> message" "$(echo '{"fail":true}' | ca bad-x.example.test --admin o@x --template "$T" --seed - | python3 -c 'import json,sys;print("seed rejected" in json.load(sys.stdin)["message"])')" "True"
cp -R "$T" "$W/broken"; echo "THIS IS NOT SQL;" > "$W/broken/migrations/0002_bad.sql"
set +e; ca badmig.example.test --admin o@x --template "$W/broken" >/dev/null; RC=$?; set -e
chk "bad migration -> exit 1" "$RC" "1"
chk "bad migration -> no app dir" "$([ -e "$APPS/badmig.example.test" ] && echo exists || echo gone)" "gone"
printf '{ "_default": ' > "$W/broken/policies.json"; rm "$W/broken/migrations/0002_bad.sql"
set +e; ca badpol.example.test --admin o@x --template "$W/broken" >/dev/null; RC=$?; set -e
chk "unloadable policies.json -> exit 1" "$RC" "1"
set +e; echo 'not json' | ca badseed.example.test --admin o@x --template "$T" --seed - >/dev/null; RC=$?; set -e
chk "invalid seed JSON -> exit 1" "$RC" "1"
chk "no staging leftovers after failures" "$(ls -A "$APPS/.staging" 2>/dev/null | wc -l)" "0"
LIST="$("$BIN" apps)"
chk "registry has shop1 + shop2 only" "$(echo "$LIST" | grep -c 'example.test')" "2"

# --- export of a linked app carries the files, not links to this machine ---
"$BIN" export shop1.example.test "$W/shop1.tgz" >/dev/null 2>&1
chk "export: public/index.html is a file" "$(tar -tvzf "$W/shop1.tgz" | grep -E ' \./public/index\.html$' | cut -c1)" "-"
chk "export: hooks.lua is a file" "$(tar -tvzf "$W/shop1.tgz" | grep -E ' \./hooks\.lua$' | cut -c1)" "-"

# --- served by a running server (routing gated by the control DB) ---
PORT=$(python3 -c "import socket;s=socket.socket();s.bind(('127.0.0.1',0));print(s.getsockname()[1]);s.close()")
CEL_PORT=$PORT CEL_AUTH_RATELIMIT=0 "$BIN" >/dev/null 2>&1 &
SRV=$!
for _ in $(seq 1 50); do curl -s -o /dev/null "http://127.0.0.1:$PORT/health" && break; sleep 0.1; done
U="http://127.0.0.1:$PORT"
login() { curl -s -H "Host: $1" -X POST -H 'Content-Type: application/json' -d "{\"email\":\"$2\",\"password\":\"$3\"}" "$U/auth/login"; }

TOK="$(login shop1.example.test owner@shop1 owner-pw-1 | python3 -c 'import json,sys;print(json.load(sys.stdin).get("token",""))')"
chk "owner logs in to shop1" "$([ -n "$TOK" ] && echo yes || echo no)" "yes"
ROWS="$(curl -s -H 'Host: shop1.example.test' -H "Authorization: Bearer $TOK" "$U/api/settings" \
        | python3 -c 'import json,sys;d=json.load(sys.stdin);r=d.get("data",d.get("rows",d)) if isinstance(d,dict) else d;print(sorted(x["key"]+"="+str(x["value"]) for x in r))')"
chk "on_provision seeded the settings" "$ROWS" "['business=Shop One', 'location=Airport', 'location=Main St', 'seeded_by=admin']"
chk "shop1 serves the linked release" "$(curl -s -H 'Host: shop1.example.test' "$U/")" "RELEASE-1"
echo "RELEASE-2" > "$T/public/index.html"
chk "a release update reaches linked shop1" "$(curl -s -H 'Host: shop1.example.test' "$U/")" "RELEASE-2"
chk "...but not copied shop2" "$(curl -s -H 'Host: shop2.example.test' "$U/")" "RELEASE-1"
chk "passwordless owner can't log in with a password" \
    "$(curl -s -o /dev/null -w '%{http_code}' -H 'Host: shop2.example.test' -X POST -H 'Content-Type: application/json' -d '{"email":"owner@shop2","password":""}' "$U/auth/login")" "401"
chk "a failed app is not served" \
    "$(curl -s -o /dev/null -w '%{http_code}' -H 'Host: bad-fail.example.test' "$U/health/app" )" "404"

# --- a new app goes live on the running server without a restart ---
set +e; OUT="$(CEL_ADMIN_PASSWORD=pw-three ca shop3.example.test --admin owner@shop3 --template "$T" --link)"; RC=$?; set -e
chk "create shop3 while serving -> exit 0" "$RC" "0"
chk "shop3 is live at once" "$(curl -s -H 'Host: shop3.example.test' "$U/")" "RELEASE-2"

[ "$fail" = 0 ] && echo "PASS" || { echo "FAILED"; exit 1; }

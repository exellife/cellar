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

FIRST_ID="$(CEL_ADMIN_PASSWORD=x ca shop1.example.test --admin owner@shop1 --template "$T" --link | python3 -c 'import json,sys;print(json.load(sys.stdin).get("admin_id"))')"
chk "re-run reports the owner's admin_id" "$([ -n "$FIRST_ID" ] && [ "$FIRST_ID" != None ] && echo yes)" "yes"
set +e; OUT="$(ca shop1.example.test --admin someone-else@x --template "$T" --link)"; RC=$?; set -e
chk "same name, another owner -> exit 4 (taken)" "$RC" "4"

# --- crashed runs' staging leftovers are cleared under the lock ---
mkdir -p "$APPS/.staging/99999/ghost.example.test"; echo secret > "$APPS/.staging/99999/ghost.example.test/data.db"

# --- a copied (not linked) app, and a passwordless owner, from stdin seed ---
set +e
OUT="$(echo '{"business":"Shop Two","locations":[]}' | ca shop2.example.test --admin owner@shop2 --template "$T" --seed - --email-verified)"; RC=$?
set -e
chk "create shop2 (copied, no password) -> exit 0" "$RC" "0"
chk "shop2 hooks.lua is a copy" "$([ -f "$APPS/shop2.example.test/hooks.lua" ] && [ ! -L "$APPS/shop2.example.test/hooks.lua" ] && echo yes)" "yes"

chk "stale staging dir removed" "$([ -e "$APPS/.staging/99999" ] && echo exists || echo gone)" "gone"

# --- host validation ---
set +e; CEL_PROVISION_DOMAIN= ca shop9.example.test --admin o@x --template "$T" >/dev/null; RC=$?; set -e
chk "no CEL_PROVISION_DOMAIN and no --any-domain -> exit 1" "$RC" "1"
chk "...and nothing created" "$([ -e "$APPS/shop9.example.test" ] && echo exists || echo gone)" "gone"
set +e; CEL_PROVISION_DOMAIN= CEL_CONTROL_DB= ca other.test --admin o@other --template "$T" --any-domain >/dev/null; RC=$?; set -e
chk "--any-domain accepts another domain" "$RC" "0"
rm -rf "$APPS/other.test"
for h in xn--pypal-4ve.example.test www.example.test a.b.example.test Shop.example.test evil.com shop_1.example.test x-.example.test "shop.example.test:8080" example.test; do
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
mkdir -p "$W/pubonly/public"; echo hi > "$W/pubonly/public/index.html"
set +e; echo '{"a":1}' | ca nohooks.example.test --admin o@x --template "$W/pubonly" --seed - >/dev/null; RC=$?; set -e
chk "seed but no hooks.lua -> exit 1" "$RC" "1"
set +e; CEL_CONTROL_DB="$W/no/such/dir/control.db" ca noreg.example.test --admin o@x --template "$T" >/dev/null 2>&1; RC=$?; set -e
chk "unwritable control DB -> exit 1" "$RC" "1"
chk "...and no app dir left" "$([ -e "$APPS/noreg.example.test" ] && echo exists || echo gone)" "gone"
set +e; echo 'not json' | ca badseed.example.test --admin o@x --template "$T" --seed - >/dev/null; RC=$?; set -e
chk "invalid seed JSON -> exit 1" "$RC" "1"
chk "no staging leftovers after failures" "$(ls -A "$APPS/.staging" 2>/dev/null | wc -l)" "0"
LIST="$("$BIN" apps)"
chk "registry has shop1 + shop2 only" "$(echo "$LIST" | grep -c 'example.test')" "2"
chk "...all active" "$(echo "$LIST" | grep 'example.test' | grep -vc active || true)" "0"

# --- copy mode resolves a top-level symlink in the release ---
mkdir -p "$W/rel2/src"; cp "$T/hooks.lua" "$W/rel2/src/hooks.lua"; cp -R "$T/migrations" "$W/rel2/"
ln -s src/hooks.lua "$W/rel2/hooks.lua"
set +e; echo '{"business":"Four","locations":[]}' | ca shop4.example.test --admin owner@shop4 --template "$W/rel2" --seed - >/dev/null; RC=$?; set -e
chk "copy of a release with a relative hooks.lua link -> exit 0" "$RC" "0"
chk "...hooks.lua is a real file" "$([ -f "$APPS/shop4.example.test/hooks.lua" ] && [ ! -L "$APPS/shop4.example.test/hooks.lua" ] && echo yes)" "yes"

# --- export refuses a public/ link that leaves the bundle and its release ---
ln -s / "$APPS/legacy.example.test/public.evil"; rm -rf "$APPS/legacy.example.test/public"; mv "$APPS/legacy.example.test/public.evil" "$APPS/legacy.example.test/public"
set +e; "$BIN" export legacy.example.test "$W/legacy.tgz" >/dev/null 2>&1; RC=$?; set -e
chk "export with public -> / refused" "$([ "$RC" != 0 ] && echo refused || echo exported)" "refused"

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

# --- one-time sign-in codes: the hand-off into the new app (ask 4) ---
redeem() { curl -s -o "$W/redeem.json" -w '%{http_code}' -H "Host: $1" -X POST -H 'Content-Type: application/json' -d "{\"code\":\"$2\"}" "$U/auth/login-code"; }
set +e; OUT="$(ca shop5.example.test --admin owner@shop5 --template "$T" --link --login-code)"; RC=$?; set -e
CODE="$(js login_code "$OUT")"
chk "create-app --login-code -> exit 0" "$RC" "0"
chk "...returns a 64-hex code" "$(echo -n "$CODE" | grep -cE '^[0-9a-f]{64}$')" "1"
chk "...valid 300 s" "$(js login_code_expires_in "$OUT")" "300"
chk "code on another app -> 401" "$(redeem shop1.example.test "$CODE")" "401"
chk "code on its app -> 200" "$(redeem shop5.example.test "$CODE")" "200"
STOK="$(python3 -c 'import json;print(json.load(open("'"$W"'/redeem.json"))["token"])')"
chk "...the session works" "$(curl -s -o /dev/null -w '%{http_code}' -H 'Host: shop5.example.test' -H "Authorization: Bearer $STOK" "$U/schema")" "200"
chk "...as the owner" "$(python3 -c 'import json;print(json.load(open("'"$W"'/redeem.json"))["user"]["email"])')" "owner@shop5"
chk "code reused -> 401" "$(redeem shop5.example.test "$CODE")" "401"
chk "garbage code -> 401" "$(redeem shop5.example.test nope)" "401"
set +e; OUT="$(ca shop5.example.test --admin owner@shop5 --template "$T" --link --login-code)"; RC=$?; set -e
chk "same-owner re-run --login-code -> fresh code works" "$(redeem shop5.example.test "$(js login_code "$OUT")")" "200"
set +e; "$BIN" login-code shop1.example.test owner@shop1 >/dev/null; RC=$?; set -e
chk "login-code for an unverified owner without --verified -> exit 4" "$RC" "4"
OUT="$("$BIN" login-code shop1.example.test OWNER@shop1 --verified)"
chk "cellar login-code --verified (any email case) on a running server -> 200" "$(redeem shop1.example.test "$(js code "$OUT")")" "200"
chk "--ttl is capped at 900" "$(js expires_in "$("$BIN" login-code shop1.example.test owner@shop1 --ttl 9999)")" "900"
for bad in abc -5 0 10x; do
    set +e; "$BIN" login-code shop1.example.test owner@shop1 --ttl "$bad" >/dev/null 2>&1; RC=$?; set -e
    chk "--ttl '$bad' -> usage (exit 2)" "$RC" "2"
done
set +e; ca shop6.example.test --admin o@six --template "$T" --login-code-ttl nope >/dev/null 2>&1; RC=$?; set -e
chk "create-app --login-code-ttl nope -> exit 2" "$RC" "2"
OUT="$("$BIN" login-code shop1.example.test owner@shop1 --ttl 1)"; sleep 2.1
chk "expired code -> 401" "$(redeem shop1.example.test "$(js code "$OUT")")" "401"
set +e; "$BIN" login-code shop1.example.test nobody@x >/dev/null; RC=$?; set -e
chk "login-code for an unknown user -> exit 4" "$RC" "4"
set +e; "$BIN" login-code nosuch.example.test owner@shop1 >/dev/null; RC=$?; set -e
chk "login-code for an unknown app -> exit 4" "$RC" "4"
set +e; "$BIN" login-code ../etc owner@shop1 >/dev/null; RC=$?; set -e
chk "login-code with a path host -> exit 3" "$RC" "3"

[ "$fail" = 0 ] && echo "PASS" || { echo "FAILED"; exit 1; }

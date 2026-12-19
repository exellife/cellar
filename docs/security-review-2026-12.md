# cellar review — security, auth, performance (2026-12)

Read-only review of cellar at `aab9614` (portico at `78e6c2c`). Three passes: auth,
non-auth engine security, performance. Builds on `SECURITY_AUDIT.md`,
`SECURITY_REVIEW_phase{1,2}.md`, `docs/security-audit-2026-08.md`,
`docs/auth-otp-review-2026-12.md` and `FEEDBACK.md`; items already fixed there are not
repeated.

**Status legend:** **VERIFIED** = code path re-checked by hand after the review;
**CONFIRMED** = traced by the reviewing pass, not re-checked; **PLAUSIBLE** = likely, not
fully traced. Line numbers are at `aab9614`.

Each item has a checkbox; tick it and add the fixing commit when done.

---

> **Status 2026-12-19 (branch `fixes-2026-12`):** P0 and P1 items fixed, each with a ctest
> except #11 (needs an exhausted pool to trigger). #12 is only the short-term step; the
> deferred-response handoff in portico is still open. Still open from #11: `after()` / rpc
> hooks and `render_email` run holding a connection without the write lock, so a nested
> `cellar.create_user` / `set_password` / `set_user_active` / `delete_user` takes the lock and
> a second connection, and the VIA re-check in `rt_emit` takes a second connection; the pool
> cap (now 64) makes these unlikely but not impossible. P2 items below are untouched.

## P0: fix now

### [x] 1. Session cache is not app-scoped: a token from app A works on app B — VERIFIED, critical when enabled — FIXED `77ed4b7`
- **Where:** `src/core/session_cache.c:17-99` (one process-wide table keyed by raw token);
  `src/core/auth.c:446-448` returns on a cache hit before the current app's DB is consulted.
- **When:** multi-app mode with `CEL_SESSION_CACHE_TTL > 0` (bench/README recommends enabling it).
  `MULTI_APP.md:116` says the cache must be per-app; the code never did that.
- **Attack:** be `admin` in app A (e.g. own it), make one request to A so the token is
  cached, then within the TTL send the same token with `Host: B` → resolved as A's
  `{user_id, role}`; `admin` is a built-in superuser → full access to B.
- **Fix:** key on (app id, sha256(token)), or per-app cache; store the hash, not the raw token.
  ctest: two apps, cache on, token from A must be 401 on B.
- **Mitigation until fixed:** `CEL_SESSION_CACHE_TTL=0` in multi-app deployments.

### [x] 2. Login over WebSocket has no rate limit — VERIFIED, high — FIXED `eba4386, 684ed3d`
- **Where:** `src/main.c:145` (`OP_LOGIN` → `cel_handle_login`) → `src/handlers/auth_handlers.c:18`
  → `cel_api_login`. `g_auth_rl` is only checked in `src/handlers/http_routes.c`.
  Per-account lockout is off by default (`src/core/auth.c:44`).
- **Attack:** unlimited password guessing over one socket; each attempt is a 64 MiB
  Argon2id, so a flood also starves the shared DB pool for every app.
- **Fix:** apply `g_auth_rl` (peer IP) inside `cel_handle_login`, or drop the WS login
  opcode. Consider lockout on by default.

### [x] 3. LuaJIT segfault kills every app (FEEDBACK.md open item) — root cause VERIFIED in part — FIXED `1ee7dad`
- **Root cause (best analysis):** `cellar.rt_emit` re-enters the *same* `lua_State` from
  inside an FFI call: `C.cel_hook_rt_emit` (`src/engine/cel_hooks.c:255,488`) →
  `cel_realtime_publish` → `cel_api_rt_filter` → `cel_hooks_on_realtime` → `lua_pcall`
  (`cel_hooks.c:258-270`, `api.c:2020-2038`). LuaJIT does not support C-API callbacks
  into a state from an FFI call made by compiled trace code; the nested call can
  reallocate `L->stack` and the trace resumes on a stale pointer. The re-entry is already
  known in the code (comment at `cel_hooks.c:651`, hot-reload deferral), but not this hazard.
- **Fits the symptoms:** `jit.off()` cures it; 5 items OK / ~50 crash matches the
  hot-loop compile threshold; only when someone is subscribed to the table.
- **Not verified:** the carparts bundle is not in this repo, so it's unconfirmed that
  `import_products` calls `rt_emit`. If it doesn't: suspect a LuaJIT trace bug around the
  lazy JSON proxy (cdata in table + `__index` + FFI + allocation sinking). Bisect with
  `jit.dump`, `jit.opt.start('-sink')`, and a build with
  `-DLUA_USE_ASSERT -DLUA_USE_APICHECK`. (Not a missing `lua_checkstack`: JSON→Lua is lazy,
  Lua→JSON is depth-capped at 32, LuaJIT pushes grow the stack.)
- **Fix:** queue `rt_emit` events and publish after the outer pcall returns (or make
  `rt_emit` a plain `lua_CFunction`, which traces don't compile through).
  Safety net: JIT off per state by default (`luaJIT_setmode`, opt-in per app),
  `lua_atpanic`, a capped allocator, an instruction-count/deadline hook.
  ctest: large args array + live subscriber.
- Related: `#args.arr` always returns 0 on the proxy; expose `cellar.len()` or build with
  `LUAJIT_ENABLE_LUA52COMPAT`.

### [x] 4. TOTP brute force on `/auth/mfa/disable` and `/auth/mfa/recovery-codes` — CONFIRMED, medium-high — FIXED `4513b8a, 3451ec2`
- **Where:** `src/handlers/http_routes.c:314,325`; `src/core/mfa.c:181-228`.
- **Issue:** no rate limit, no per-user failure count/lockout, no replay check
  (`last_used_step`), no password re-check.
- **Attack:** with a stolen bearer token, ~333k guesses on average → disable MFA, or mint
  attacker-held recovery codes (a permanent second factor).
- **Fix:** throttle both; reuse `verify_login`'s per-user lockout + `last_used_step`;
  require the current password; on disable, revoke the user's other sessions.

### [x] 5. Malformed per-app `policies.json` fails open — VERIFIED (load site), medium — FIXED `7aadf7a`
- **Where:** `src/engine/cel_apps.c:154` stores `cel_policy_load(pj)` without a NULL
  check; `src/engine/policy.c:358` returns NULL on parse error.
- **Issue:** the app silently falls back to the process default / built-in roles (no owner
  scoping, `editor` everything but delete, `viewer` read on all tables). The process-level
  policy refuses to boot on a parse error; the per-app one doesn't.
- **Fix:** refuse to open the app (503) or deny-all if its policy file exists but fails to parse.

### [x] 6. `/sync/pull` has no single snapshot: changes can be lost for good — CONFIRMED, correctness — FIXED `3895836`
- **Where:** `src/engine/api.c:1055-1085`: each table read via its own `run_rows` →
  separate connection, separate snapshot.
- **Failure:** a write to table A then a later one to table B (higher rev) both commit
  between the two reads → the response misses A's change, but the cursor advances past it.
  The client never pulls A's change.
- **Fix:** one connection + deferred `BEGIN` for the whole pull (also saves N pool acquires).

---

### [x] 13. With TLS on, any client can kill the server (SIGPIPE) — VERIFIED, critical when TLS is on — FIXED `a99c508`
- **Where:** portico's TLS write path (`ws_tls_write` → `SSL_write` on an `SSL_set_fd`
  socket BIO, which uses plain `write(2)`); cellar's `src/main.c` never ignores SIGPIPE.
  Found 2026-12-11, after the rest of this review.
- **When:** `CEL_TLS_CERT` + `CEL_TLS_KEY` set (cellar serving HTTPS/WSS itself).
- **Attack:** none needed: a client that disconnects while the server is writing makes
  `write` raise SIGPIPE and the process exits (status 141). Reproduced: 16 HTTPS
  connections with `oha` for 3 s, cellar dead.
- **Fix:** `signal(SIGPIPE, SIG_IGN);` at the start of `main` now; the library fix
  (a `MSG_NOSIGNAL` BIO) is tracked in portico `docs/bug-tls-sigpipe.md`.
- **Mitigation until fixed:** terminate TLS in a proxy in front of cellar.

## P1: next

### [x] 7. `authorize()` hook skipped on embeds, sync pull, realtime subscribe — CONFIRMED, medium — FIXED `402b5c4`
- **Where:** embeds `api.c:652-758`; `/sync/pull` `api.c:1031-1080`; subscribe `api.c:2040`.
  Only `cel_api_list` calls `hook_denies_read`.
- **Also:** list calls `authorize` with `row=nil`, so a per-row deny written for `get`
  leaks through list.
- **Fix:** run table-level `authorize("list", X, nil)` in all three paths; document that
  list needs table-level logic.

### [x] 8. Realtime subscriptions never re-checked — CONFIRMED, medium — FIXED `b992547`
- **Where:** `src/engine/realtime.c:140-166`, `api.c:2040`. Identity captured at subscribe;
  only VIA membership re-checked at publish (M-5 fix).
- **Failure:** logout, deactivation, password change, role downgrade → socket keeps
  receiving CHANGE rows while open.
- **Fix:** keep the session hash and re-resolve at publish, or drop the user's
  subscriptions on revocation.

### [x] 9. Emails not normalized → OAuth link takeover (new form of F1) — CONFIRMED, medium — FIXED `f9fb7da, 3451ec2`
- **Where:** `cel_users.email` unique but case-sensitive (`src/core/auth_schema.c:13`);
  register doesn't lowercase (`api.c:2138`); OAuth link matches
  `NOCASE … ORDER BY id LIMIT 1` (`src/core/auth.c:250`).
- **Attack:** attacker registers `Victim@gmail.com` beside the victim's verified
  `victim@gmail.com`; on the victim's first Google sign-in (with trusted domains) the link
  can land on the attacker's row and mark it verified; the attacker's password opens it.
- **Fix:** lowercase + trim on register/login/forgot/seed; NOCASE unique index (migrate
  existing duplicates). Fix F1: never link to an unverified account, or strip its password
  identity and sessions on link.

### [x] 10. OAuth nonce optional; ID tokens replayable across apps — CONFIRMED, medium — FIXED `7037e64 (opt-in require_nonce)`
- **Where:** `api.c:1898-1900`, `src/core/oauth.c:395,459`. Nonce is client-supplied and
  may be omitted; client id falls back to one process-wide value.
- **Attack:** an ID token posted to app A (visible to A's operator/frontend) replayed at
  app B within its exp (~1 h) logs in as the victim.
- **Fix:** server-minted, hashed, per-app, single-use nonce, required. Per-app client id
  in multi-app mode. With G1, check `azp` against the client-id list. Ship with the mobile
  OAuth audience fix (FEEDBACK.md).

### [x] 11. Lock-order inversion in job worker and `/jobs/run` — CONFIRMED/PLAUSIBLE, deadlock — FIXED `0b29b95 (worker, /jobs/run, notify fan-out; see note)`
- **Where:** `src/engine/cel_worker.c:33-35`, `http_routes.c:562-563` take connection →
  write lock; `run_write` and the sync device upsert take write lock → connection.
- **Failure:** deadlock under pool pressure (e.g. an `/rpc` holding two connections).
- **Fix:** one order everywhere (write lock, then connection).

### [x] 12. HTTP handlers run on portico's event threads (breaks the design contract) — CONFIRMED — FIXED `ce1255f (short-term: CEL_HTTP_THREADS)`
- **Where:** `cel_http_router` runs inline from `portico/src/http/connection.c:1090`;
  threads hardcoded to 4 (`src/main.c:1153`). `docs/cellar-design.md:39,152` says SQLite
  and hooks never run on the loop. `POOL_DB` workers only serve WS opcodes.
- **Failure:** write-lock wait (up to 5 s busy_timeout), Argon2 (~100 ms), Lua hooks and
  realtime fan-out stall every HTTP/WS connection on that thread, including keepalive pings.
- **Fix:** short term, make `thread_count` configurable, default = cores. Proper: a
  deferred-response API in portico + handoff to the DB pool / per-app queue (or the Rust
  edge + async engine).

---

## P2: low

- [ ] **Hook errors leak to clients.** CONFIRMED. `cel_hooks.c:705-707,828-830` via
  `api.c:463,1406`: raw Lua errors, including SQLite messages from `cellar.query/exec`
  (table/column/constraint names) and a `[string "<first line of hooks.lua>"]:N` prefix.
  Fix: generic client message, detail to log; load with `luaL_loadbuffer(..., "=hooks.lua")`.
- [ ] **Schema/version disclosure.** CONFIRMED. `/schema` (`api.c:1423`) and
  `/openapi.json` (`http_routes.c:243-247`) show every table to any logged-in user;
  OpenAPI includes the build version (removed from `/metrics` by L-3). Fix: filter to
  LIST-able tables, drop version.
- [ ] **PATCH can change a non-`id` primary key.** CONFIRMED. `api.c:422` only strips
  `values.id`. Fix: strip `t->cols[t->pk_index].name`.
- [ ] **Seed admin re-applied on every boot.** CONFIRMED. `main.c:1122-1123`,
  `auth.c:1153-1166`: resets password, reactivates, restores role, no session revocation.
  Fix: insert only if absent (explicit force flag), length check, warn if env still set.
- [ ] **Forgot-password timing reveals which emails exist.** CONFIRMED. `api.c:1662-1688`:
  synchronous libcurl SMTP only for existing accounts. Fix: job queue or respond first.
- [ ] **JWKS keys never expire.** CONFIRMED. `oauth.c:319-331` refetch only on unknown
  kid. Fix: refresh on Cache-Control max-age or 24 h TTL.
- [ ] **`X-Real-IP` trusted first under `trust_proxy`, no trusted-proxy address check.**
  CONFIRMED, still open (2026-08 #13). `portico/src/http/connection.c:250-256`.
  (portico-rs edge will own this.)
- [ ] **Disabled users get 500 from OAuth/MFA login.** CONFIRMED. `auth.c:303-311`,
  `mfa.c:354-356`: session row written, then verify fails on `is_active`. Fix: check
  `is_active` before issuing; return 401.
- [ ] **MFA check fails open on DB error.** CONFIRMED. `mfa.c:37-44`
  `cel_mfa_required_for` returns false on error. Fix: three-state result, refuse login on error.
- [ ] **fd reuse can misroute realtime events / async responses.** PLAUSIBLE.
  `realtime.c:150-166` sends by raw fd after unlocking (Lua/SQL in between);
  `main.c:163-176` `async_completion`. Fix: per-connection generation id checked before send.
- [ ] **Secret handling.** CONFIRMED. `cellar passwd` takes the password in argv
  (`main.c:363`, visible in `ps`/history, no length check); raw tokens in the session cache;
  no `sodium_memzero` on password/hash buffers and bodies; reset link puts the token in
  the query string (`api.c:1668`; use a fragment); TOTP secrets plaintext in `cel_mfa.secret`.
- [ ] **Lua sandbox is wide open (by design: first-party only).** `src/engine/cel_lua.c:20`
  `luaL_openlibs`: `io`, `os`, `debug`, `package`, `ffi`, `jit`, `load`, `string.dump`.
  Any `hooks.lua` can read another app's `data.db` (`ATTACH` via `cellar.query`,
  `io.open`, `ffi.C`). No memory cap, no time limit: one endless loop in a `job()` hook
  stalls the single job worker for all apps while holding that app's write lock.
  Must change before any third-party apps (see "Hook isolation" below).

---

## Performance

Stale fact: `CEL_APP_CONNS_PER_APP` is 8 (`src/core/app_db.h:45`), not 4 as TODO.md says.

### Quick wins (hours)
- [ ] **Control-plane + app lookup per request.** `src/engine/cel_control.c:79-93` from
  `cel_apps.c:176`: global mutex + `prepare_v2`/step on one shared control DB, then
  `g.mtx` + linear `strcmp` over all apps (`cel_apps.c:69,178`). Likely part of the
  ~39k/s multi-app plateau. Fix: in-memory host→status hash refreshed on
  `PRAGMA data_version` or 1 s TTL; hashed app table behind an rwlock.
  `cel_apps_resolve` also takes `g.mtx` in single-app mode.
- [ ] **Hook state `stat()` on every call.** `cel_hook_state.c` `current_generation`:
  syscall under a per-app mutex several times per request and per realtime subscriber,
  even without `hooks.lua`. Fix: check at most once a second (atomic timestamp) or dev-only.
  `hook_denies_read` (`api.c:53-66`) borrows a connection and builds `identity_to_json`
  even when no `authorize` exists: record defined hooks at load and skip.
- [ ] **Statement cache.** Uncached: `cel_sync_next_rev`, `_applied_get/_put`
  (`cel_sync.c:90,128,144`), cascade queries (`api.c:355,369`), hook `cellar.query/exec`
  (`cel_hooks.c:84,102`). The cache (`app_db.c:269-291`) is a linear `strcmp` over 64 SQL
  strings with FIFO eviction; variable-length `IN` lists (`query_builder.c:139`, embeds)
  churn it. Fix: hash + LRU; `IN (SELECT value FROM json_each(?))` for constant SQL text.
- [ ] **PRAGMAs** (`app_db.c:98`): WAL + `synchronous=NORMAL` set; add `mmap_size`,
  `cache_size`, `temp_store=MEMORY`, `journal_size_limit`. Auto-checkpoint runs inside
  COMMIT under the write lock (p99): raise/disable `wal_autocheckpoint` and run a
  background PASSIVE/TRUNCATE checkpoint.
- [ ] **Row→JSON is O(rows·cols²).** `src/engine/result_json.c` `cel_stmt_rows_to_json`:
  `sqlite3_column_name` + linear `cel_table_column` per cell; key strdup per cell. Fix:
  column→type array once per statement.
- [ ] **Response double copy.** `send_api` (`http_routes.c:68-73`) prints, then
  `portico_res_body` (`portico/src/http/response.c:25`) mallocs+memcpys. Add
  `portico_res_body_take` (ownership transfer).
- [ ] **Small:** latency histogram global mutex (`metrics.c:48`) → atomics;
  `sync_pull` takes the write lock on every pull for `device_seen` (`api.c:1105-1112`) →
  write only when the cursor advances, or debounce.

### Bigger changes
- [ ] **A. HTTP off the event loop** (see #12). Required before B.
- [ ] **B. Group commit:** per-app writer queue drains N requests into one
  `BEGIN IMMEDIATE`/COMMIT, SAVEPOINT per request; realtime + `after()` post-commit.
  Before-hooks would see batch-mates' uncommitted writes (document).
- [ ] **C. Realtime fan-out** (`realtime.c` `cel_realtime_publish`): one global list for
  all apps under a global lock; mallocs `total_subs × ~2.9 KB` and copies per write
  (~28 MB at 10k subs); VIA check = pool acquire + prepare per subscriber (`api.c` ~1985);
  Lua filter per subscriber; `rt_push` (`main.c:98`) mallocs a frame per subscriber; all
  synchronous in the writing request. Fix: per-(app, table) index, refcounts not copies,
  batched membership checks, one shared frame, async fan-out thread.
- [ ] **D. Streaming JSON** straight from `sqlite3_stmt` into the response buffer (after
  profiling the read path; ~40–60k/s, never profiled).
- [ ] **E. Compile policy** (`policy.c:140` re-walks cJSON per call) into per-table role
  bitmasks; cache per-app session policy instead of rebuilding in `cel_apps_enter`.

Suggested order: #1, #6, #11 → quick wins 1–3 → configurable `thread_count` → profile
read path → A, B, C.

---

## Auth features worth adding
- REST `POST /auth/logout`, `/auth/logout-all`, `GET`/`DELETE /auth/sessions` (record
  UA, IP, created per session).
- Device-token rotation with reuse detection (revoke the family on reuse).
- Passkeys / WebAuthn (OTP review §5); passkey login satisfies MFA.
- `crypto_pwhash_str_needs_rehash` at login so Argon2 cost can be raised later.
- TOTP secrets encrypted at rest; keyed HMAC for OTP / recovery-code hashes (F5).
- Per-app MFA policy (e.g. required for `admin`); today `CEL_MFA` is global and optional.
- Server-minted OAuth nonce endpoint (with #10 and G1–G3).
- Account-event emails (password changed, new device, MFA disabled) + auth audit log.

## Hook isolation (longer term)
1. Short term: Lua 5.4 via a safe binding (no FFI/`io`/`os`/`debug`, memory cap,
   instruction-count deadline) or at least JIT off + `lua_atpanic` + capped allocator.
2. Per-app hook worker subprocess: a crash kills only that app's worker, which restarts.
3. WASM (wasmtime) per the design doc: in-process isolation, safe for third-party apps.

## Checked and clean
- `query_builder` / `api.c`: every identifier checked against the catalog and quoted,
  values bound, limit/offset clamped, aggregates whitelisted, `where` nesting capped at 32.
- Catalog excludes `cel_*`, `_*`, `sqlite_*` (embeds can't reach `cel_users`).
- Prior fixes in place: OR/VIA update freeze, embed cap, CORS wildcard handling.
- Host normalisation; static `public/` containment (realpath); WS length check; cursor
  base64 decoding; statement cache bound.
- Media: 32-hex ids, key validation, magic-byte sniffing, size/pixel caps before decode,
  stb limited to JPEG/PNG, always re-encoded and served as `image/jpeg`.
- Auth basics: 256-bit libsodium tokens stored as sha256; reset tokens 1 h single-use
  (`UPDATE … RETURNING`); constant-time compares (TOTP, metrics token); Argon2id
  INTERACTIVE (64 MiB, ops=2); ID tokens RS256 verified before claims, keys ≥ 2048 bits,
  iss/aud/azp/exp/iat checked.
- Fixed since 2026-08: #4 (password change revokes), #5 (TOTP replay, login path only),
  #8, #9, #10, #15. Still open from earlier docs: F1–F5, G1–G3, 2026-08 #13, no REST logout.

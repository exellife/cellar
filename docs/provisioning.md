# Automated provisioning — `cellar create-app`

The step from "a business signed up" to "its app is live at `<name>.<domain>`" as **one
command** that a trusted outside process (the provisioner) runs. No hand-run shell
steps and no restart. For a single hand-made app, `cellar provision` (see
[`app-bundle.md`](app-bundle.md) §2) still works.

```sh
CEL_APPS_DIR=/srv/cellar/apps \
CEL_CONTROL_DB=/srv/cellar/control.db \
CEL_PROVISION_DOMAIN=example.com \
CEL_ADMIN_PASSWORD="$OWNER_PW" \
  cellar create-app acme.example.com --admin owner@acme.test \
    --template /srv/releases/inventory-2026-12 --link \
    --seed answers.json --email-verified
# → {"status":"ok","host":"acme.example.com","created":true,"admin_id":"…"}
```

## What it does, in order

1. **Checks the host** (stricter than routing): lowercase DNS labels (`a-z 0-9 -`,
   1–63 chars, no leading or trailing `-`), at most 253 chars, no port. The host
   must be exactly `<name>.<domain>` for `CEL_PROVISION_DOMAIN`. Without that
   variable the command refuses to run unless you pass `--any-domain`. `<name>` must
   not be a reserved label or a punycode (`xn--`) look-alike. The built-in list covers `www`, `api`, `admin`,
   `auth`, `login`, `mail`, `billing`, `status` and similar; `CEL_PROVISION_RESERVED=a,b`
   adds more.
2. **Builds the bundle in staging** (`<apps_dir>/.staging/…`, never routable):
   - code from `--template`: whichever of `hooks.lua`, `policies.json`, `public/`
     and `migrations/` it has, **copied**, or **symlinked** with `--link`. With no
     template you get a starter `hooks.lua` and `public/`;
   - a new `data.db` with the auth schema, then the bundle's `migrations/`;
   - the owner (`--admin`) as role `admin`. Their password comes from
     `CEL_ADMIN_PASSWORD`, never from argv, where `ps` would show it. Without one
     the account has no password and the owner claims it another way (OAuth, a
     password reset, or a one-time sign-in code, see below). `--email-verified`
     marks the address verified when the provisioner already proved it at sign-up;
   - opens the app exactly as the server would. A `policies.json` that won't
     load fails here, not later in production;
   - runs the bundle's **`on_provision(args, who)`** hook once (see below).
3. **Moves the finished bundle into place** with one atomic `rename`, marked by
   `<host>/.provisioned`.
   Before the move, the host gets a control-DB row with status `provisioning`
   (not served). That also proves the control DB is writable while everything
   can still be discarded.
4. **Activates it**: `provisioning` → `active`. With a control DB the app is served
   from this point on, and an existing status is never overwritten, so a suspended
   app stays suspended. Without a control DB the app is served as soon as step 3
   lands.

A running server picks the new app up on its first request: apps open lazily.

## Guarantees

- **All or nothing.** Any failure (a bad template, a migration error,
  `on_provision` raising or returning `false`, invalid seed JSON, a seed with no
  `hooks.lua` to run it, an unwritable control DB) deletes the staging dir. No app
  dir is left and nothing is served. One exception: if activation fails after the
  move, the app is on disk but not served, and a re-run with the same owner
  finishes it. Leftovers from a crashed run in `.staging/` are cleared by the next run.
- **Idempotent, per owner.** The marker records the owner. Re-running with the
  **same** `--admin` returns `created:false` plus the original `admin_id`, exit 0,
  and changes nothing except finishing a run that stopped before activation. With
  a **different** `--admin` the name is taken: exit 4. It does not re-run migrations
  (`cellar migrate <host>` does) or `on_provision`.
- **Never touches a bundle it didn't make.** A `<host>` dir without the marker (from
  `cellar provision`, or copied by hand) gives exit 4, and so does one that appears
  during the run (the move never replaces anything).
- **Serialized.** Concurrent runs queue on `<apps_dir>/.provision.lock`.

## Output and exit codes

One JSON line on stdout: `{"status":"ok","host":…,"created":true|false,"admin_id":…}`
or `{"status":"error","host":…,"message":…}`. Logs go to stderr, warnings and up by
default (`CEL_LOG_LEVEL`).

| exit | meaning |
|---|---|
| 0 | created, or already existed for this owner (`created:false`, same `admin_id`) |
| 1 | failed (template, migration, hook, seed, I/O). Nothing was left behind |
| 2 | usage (bad or missing options) |
| 3 | invalid or reserved host |
| 4 | the name is taken: another owner's app, or a bundle create-app didn't make. Ask for another name |

## `on_provision(args, who)`

Runs once, as the new app's admin, before the app is reachable. Use it to seed
the initial data from the sign-up answers.

```lua
function on_provision(args, who)          -- args = the --seed JSON ({} without one)
  if not args.business then return false, "business name required" end   -- aborts create-app
  cellar.exec('INSERT INTO settings (key, value) VALUES (?1, ?2)', { 'business', args.business })
  for i = 1, cellar.len(args.locations) do
    cellar.exec('INSERT INTO locations (name) VALUES (?1)', { args.locations[i] })
  end
end
```

- `who` = `{authenticated=true, user_id=<owner id>, role="admin", provisioning=true}`.
- `cellar.query`, `cellar.exec` and `cellar.create_user` all work. Writes are not in
  one transaction, but a failure throws the whole new app away, so a partial seed
  never survives.
- `error(...)` or `return false, "why"` aborts. Any other return counts as success.
- Pass `--seed -` to read the seed from stdin (keeps answers out of argv and temp
  files). The seed is capped at 16 MiB.

## Shared code across apps (`--link`)

`--link` symlinks `hooks.lua`, `policies.json`, `public/` and `migrations/` to the
release dir, so N same-code apps share one copy. `data.db` is always the app's own.
To release, point new apps at a new release dir. For existing apps:

- `public/` is read per request: an update in the release dir is live at once.
  Files inside it that link outside the release are refused (portico's realpath check).
- `hooks.lua` and `policies.json` are read when the app opens: **restart** cellar
  to pick up a change.
- migrations stay per app: after updating `migrations/` in the release, run
  `cellar migrate <host>` for each app.
- `cellar export` writes the files themselves, not the links, so an archive
  restores on another machine. It follows a `public/` link only into the bundle or
  the release recorded in `.provisioned`, and `cellar import` refuses archives whose
  `public/` or `migrations/` is a link.
- In copy mode, top-level links in the release (`hooks.lua -> src/hooks.lua`) are
  resolved, so the copy holds the real file.

## Writing a provisioner

A bundle's hooks can't create apps; that stays a trusted, outside step. One way to
drive it: the platform app's `rpc` validates the sign-up and enqueues a job or a row.
A small daemon running as the cellar user picks it up, calls `cellar create-app`
with the seed on stdin, and records the JSON result back. Exit 0 is safe to
retry; on 1 fix the input and retry; on 3 or 4 ask the user for another name. Keep the
daemon's environment (`CEL_ADMIN_PASSWORD`, the seed) out of logs.

## Signing the owner in: one-time sign-in codes

Users are per app, so the person who signed up on the platform app has no session in
the new one. Hand them over with a code:

```sh
cellar create-app acme.example.com --admin owner@acme.test … --login-code
# → {…, "login_code":"<64 hex>", "login_code_expires_in":300}
cellar login-code acme.example.com owner@acme.test [--ttl 600] [--verified]   # any time later
# → {"status":"ok","code":"<64 hex>","expires_in":600}
```

The platform app then redirects the person to `https://acme.example.com/#login_code=<code>`.
The code goes in the fragment so it never reaches a server log or a `Referer` header.
The new app's front-end posts it to `POST /auth/login-code {code}` and gets a session
(see [`frontend-guide.md`](frontend-guide.md)). The owner can then sign in without a
password, so `CEL_ADMIN_PASSWORD` becomes optional.

- **Single use**, 5 min by default (`--ttl`, `--login-code-ttl`), 15 min at most.
  Stored hashed in the app's own `data.db`.
- **Bound to its app**: a code from app A is unknown on app B.
- **Only for an active user**. Minting refuses an unknown or deactivated account
  (exit 4), and a deactivated account can't redeem.
- **Only for a verified email**, unless you vouch for it. `cellar login-code`
  refuses an account whose email isn't verified (exit 4) unless you pass
  `--verified`, which also marks it verified. Pass that only when your sign-up flow
  proved the address. Otherwise someone who pre-registered `owner@…` in an app
  with open registration would receive the real owner's hand-off. `create-app
  --login-code` needs no flag: it mints for the account it created itself, and a
  re-run mints for the `admin_id` in the marker, not for whoever holds the address
  now.
- **The exact address**: an email that matches more than one account ignoring case
  (possible in old databases) is refused unless one matches exactly.
- **Revoked with the other credentials**: a password change or reset, "revoke
  sessions", and deactivation each delete outstanding codes, and reactivating the
  account doesn't bring them back.
- **Doesn't skip MFA**: a user with TOTP gets `mfa_required` and finishes at
  `/auth/mfa/verify`. The password-login lockout doesn't apply. A code is 256 random
  bits that a trusted caller issued, so there is nothing to guess, and the endpoint
  is rate-limited per IP like login.
- A same-owner `create-app` re-run with `--login-code` mints a fresh code, so a
  provisioner that lost the first answer can retry.
- Treat the code like a password until it's used: don't log the JSON line.
- `cellar login-code` exits 0 ok, 2 usage, 3 bad host, 4 no such app or active user,
  1 other failure. A malformed `--ttl` is exit 2. If a same-owner `create-app`
  re-run can't mint (the owner was deactivated, say), it exits 1, never 4.

**Not yet:** TLS is one static cert, so use a wildcard cert for `*.<domain>`.

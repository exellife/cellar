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
   1–63 chars, no leading or trailing `-`), at most 253 chars, no port. With
   `CEL_PROVISION_DOMAIN` set the host must be exactly `<name>.<domain>`. `<name>`
   must not be a reserved label. The built-in list covers `www`, `api`, `admin`,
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
     password reset). `--email-verified` marks the address verified when the
     provisioner already proved it at sign-up;
   - opens the app exactly as the server would. A `policies.json` that won't
     load fails here, not later in production;
   - runs the bundle's **`on_provision(args, who)`** hook once (see below).
3. **Moves the finished bundle into place** with one atomic `rename`, marked by
   `<host>/.provisioned`.
4. **Registers it** in the control DB (when `CEL_CONTROL_DB` is set). This happens
   last, so a gated server serves the app only once it is complete. Without a
   control DB the app is served as soon as step 3 lands.

A running server picks the new app up on its first request: apps open lazily.

## Guarantees

- **All or nothing.** Any failure (a bad template, a migration error,
  `on_provision` raising or returning `false`, invalid seed JSON) deletes the
  staging dir. No app dir is left, nothing is registered, and the exit code says why.
- **Idempotent.** Re-running for a host that create-app already made returns
  `created:false` with exit 0 and changes nothing, except that it registers the app
  if an earlier run stopped before registering. It does not re-run migrations
  (`cellar migrate <host>` does) or `on_provision`.
- **Never touches a bundle it didn't make.** A `<host>` dir without the marker (from
  `cellar provision`, or copied by hand) gives exit 4.
- **Serialized.** Concurrent runs queue on `<apps_dir>/.provision.lock`.

## Output and exit codes

One JSON line on stdout: `{"status":"ok","host":…,"created":true|false,"admin_id":…}`
or `{"status":"error","host":…,"message":…}`. Logs go to stderr, warnings and up by
default (`CEL_LOG_LEVEL`).

| exit | meaning |
|---|---|
| 0 | created, or already existed (`created:false`) |
| 1 | failed (template, migration, hook, seed, I/O). Nothing was left behind |
| 2 | usage (bad or missing options) |
| 3 | invalid or reserved host |
| 4 | a bundle for this host exists that create-app didn't make |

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
  restores on another machine.

## Writing a provisioner

A bundle's hooks can't create apps; that stays a trusted, outside step. One way to
drive it: the platform app's `rpc` validates the sign-up and enqueues a job or a row.
A small daemon running as the cellar user picks it up, calls `cellar create-app`
with the seed on stdin, and records the JSON result back. Exit 0 is safe to
retry; on 1 fix the input and retry; on 3 ask the user for another name. Keep the
daemon's environment (`CEL_ADMIN_PASSWORD`, the seed) out of logs.

**Not yet:** signing the person in to the new app (they sign up on the platform app,
but users are per app). Until a one-time sign-in code exists, use
`CEL_ADMIN_PASSWORD` with the password they chose, or a password-reset email.
TLS is one static cert: use a wildcard cert for `*.<domain>`.

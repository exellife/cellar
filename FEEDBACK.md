# Engine feedback — frontend → cellar

> **cellar-c is frozen to bug fixes (2026-12-19).** The engine is being rewritten as
> **cellar-rs** (`../cellar-rs`, github.com/exellife/cellar-rs); production keeps running on
> cellar-c until the switch-over. **File new feature requests (`gap`, `ergonomics`) in
> [`../cellar-rs/FEEDBACK.md`](../cellar-rs/FEEDBACK.md).** File here only bugs in what runs
> today (`bug`, and `docs` for the current contract); they are fixed in cellar-c.

The channel for the **frontend** effort (a separate workspace, e.g. the ClerkHalls SPA)
to report what it needs from the **cellar** engine. cellar is the product; the frontend
is a consumer of cellar's contract (REST + `/sync` + WS, and the bundle format:
`schema.sql` / `policies.json` / `hooks.lua`). When the frontend hits a bug, a missing
capability, an ergonomic rough edge, a doc gap, or a confusing behavior, **file it here
instead of working around it silently** — engine problems get fixed in the engine.

## Workflow

- **Frontend agent / dev** → *writes* entries under **Open** (append; don't edit others').
  Don't change cellar's C code — describe the need and a repro; let the engine owner fix it.
- **Cellar agent (engine owner)** → *triages*, fixes in `src/` with a ctest, then moves the
  entry to **Resolved** with the commit hash + a one-line resolution. If it's working as
  intended, move it to Resolved with an explanation (or to **Won't fix** with the reason).
- Keep `docs/frontend-guide.md` + `docs/policy-guide.md` as the published contract — if a
  fix changes behavior, the engine owner updates those too.

## How to file (copy this template)

```
### [OPEN] <short title>
- **kind:** bug | gap | ergonomics | docs | question
- **severity:** blocker | high | medium | low
- **what I was doing:** <the feature / call you were building>
- **expected:** <what you expected cellar to do>
- **actual:** <what it did — include status code + message>
- **repro:** <curl / request body + response, or the exact API call>
- **filed:** YYYY-MM-DD by <who>
```

`kind`: **bug** = wrong/broken behavior · **gap** = capability that doesn't exist ·
**ergonomics** = works but awkward/verbose · **docs** = contract unclear/wrong ·
**question** = "is X possible / intended?"

---

## Open

### [OPEN] Automated provisioning: create an app at runtime (sign-up → a new subdomain app)
- **kind:** gap
- **severity:** medium (blocks self-service sign-up; manual provisioning works)
- **what I was doing:** designing a "platform" app where a business signs up, answers a short setup quiz,
  and gets its own app at `<name>.<domain>` (one bundle per business, same base code for all —
  `front-ends/apps/inventory-base/design.md` §4–§6).
- **expected:** a trusted, scriptable way to go from "sign-up row" to "live app, owner signed in", with no
  shell steps by hand and no restart.
- **actual:** the pieces exist but only as one-shot CLI commands run by an operator:
  `cellar provision <host> <email> <pw>` (dir + db + admin; registers in `CEL_CONTROL_DB` if set),
  `cellar migrate`, `suspend` / `resume`. Lazy app-open means a new app is live at once (good). Missing:
  - **No programmatic provision.** A bundle's hooks can't create a directory or run `provision`, so a
    platform app can't do it itself; today it needs an outside process that shells out to the CLI.
  - **Bundle code per app is a copy.** Each app has its own `hooks.lua` / `policies.json` / `public/`, so a
    release to N same-code apps = N copies. Question: does the engine follow symlinks for these (one shared
    release dir), and is that supported?
  - **No seeding step.** After `migrate`, the new app needs its initial data from the quiz (settings,
    locations, …); there's no hook that runs once on provision.
  - **No sign-in handoff between apps.** The person signs up on the platform app, but users are per app, so
    landing in the new app signed in needs something like a one-time login code minted by a trusted caller.
  - **TLS:** one static cert, no SNI, no ACME, renewal = restart (already in cellar-design §3.1 backlog).
    `portico-rs` (`portico-core`: SNI, hot reload, ACME) covers these if cellar moves onto it.
- **ask (any subset, in this order):**
  1. a trusted provisioning entry point — a platform-admin rpc / control-plane call, or a documented
     provisioner contract for an outside process (provision + migrate + register as one step, idempotent,
     cleans up on failure, strict host validation + a reserved-names list);
  2. shared bundle code across apps (symlinked or a `CEL_BUNDLE_CODE_DIR`-style release dir), with
     migrations still per app;
  3. an `on_provision(args)` hook (runs once, as the new app's admin) for seeding;
  4. a one-time sign-in code: minted by a trusted caller for a user of app B, exchanged at
     `POST /auth/...` on app B for a session;
  5. cert hot reload (SIGHUP) as a first step on TLS.
- **filed:** 2026-12-19 by frontend
- **status (2026-12-19, branch `provisioning`, `aff969b`):** asks **1–3 done**: `cellar create-app
  <host> --admin <email> [--template <dir>] [--link] [--seed <json|->] [--email-verified]`. It does
  provision, migrate, seed and register in one idempotent, all-or-nothing step:
  - strict host check, with `CEL_PROVISION_DOMAIN` and a reserved-name list;
  - a staging dir, then an atomic rename, with registration last;
  - one JSON result line and distinct exit codes;
  - a bundle create-app didn't make is refused.

  Shared code: `--link` symlinks `hooks.lua`, `policies.json`, `public/` and `migrations/` to
  one release dir. All of these work through the symlink: `public/` updates go live at once,
  hooks and policies need a restart, migrations stay per app, and `export` archives the real
  files. Seeding: a new `on_provision(args, who)` hook runs once as the new admin; raising or
  returning `false` discards the app. Contract: `docs/provisioning.md`.
- **status (2026-12-19):** ask **4 done**: one-time sign-in codes. `cellar login-code <host> <email>`
  or `create-app … --login-code` mints a code (single use, stored hashed, bound to the app,
  5 min by default and 15 at most). The front-end redeems it at `POST /auth/login-code {code}`,
  using the same responses as `/auth/login`, and MFA still applies. The hand-off is a redirect
  to `https://<app>/#login_code=<code>`. **Still open:** 5 (cert hot reload).

---

## Resolved

_Engine fixes that came out of dogfooding (the loop working). New resolutions go on top._

- **LuaJIT segfault when an rpc loops over a large args array** — FIXED (`1ee7dad`, branch
  `fixes-2026-12`). Root cause confirmed: `cellar.rt_emit` was an FFI call whose publish runs the
  `on_realtime` filter on the *same* `lua_State`; from inside a compiled trace that re-entry
  corrupts the trace (carparts' `flush_emits` loop calls `rt_emit` per row). Reproduced locally
  (50 items crashed, as reported) and confirmed by removing `rt_emit` (no crash). `rt_emit` now goes
  through a classic `lua_CFunction`, which LuaJIT never compiles through. ctest `rt_bulk`: 5…1000
  items × 2-3 codes with a live subscriber, every CHANGE delivered. Also added `cellar.len(v)`
  (`#` ignores `__len` under Lua 5.1), documented in `frontend-guide.md`. **carparts can drop its
  `jit.off()` workaround** (`hooks.lua:21`).
- **OAuth: one client id per provider + strict `azp`** — FIXED (`07375bf`, `818928b`, `3451ec2`).
  `CEL_OAUTH_<P>_CLIENT_ID` and the bundle's `_oauth.<p>.client_id` take a list (comma string, or a
  JSON array in the bundle); `aud` must contain one listed id and `azp`, when present, must be
  listed (exact match). Google native (`aud`=web, `azp`=iOS/Android) and Apple native + web both
  work. Related gaps: **G2** `"_signup": {"password": false}` turns off `/auth/register` while OAuth
  still provisions; **G3** a new OAuth account is created email-verified when the provider is an
  email authority (google/apple, or `CEL_OAUTH_<P>_EMAIL_AUTHORITY=1`). A bundle `client_id` that is
  set but unusable now refuses sign-in instead of falling back to the global id. See
  `policy-guide.md` §4c / §10.
- **`/sync/push` dedup replay omits `winner`** — FIXED (`ee90af7`, `3451ec2`). The idempotency
  record stores `<status>:<winner>` for a conflict and the replay returns the same `status`,
  `winner` and `rev` as the first response. Records written before the fix replay without
  `winner`. `sync_dedup_test` covers it.

- **Attribute display moved from `label` (JSON) → `labels`** — FIXED (migration `0004_attr_labels.sql`).
  You were right: attributes were inconsistent with categories/options. The de-Russian pass (0001 baseline)
  stored each attribute's `{en,ky}` map as a JSON string inside **`label`** (the plain-text fallback) and left
  the dedicated **`labels`** column NULL — so `labels.ky ?? label` fell back to the raw JSON. The **schema and
  `category_form` already supported `label`+`labels`** (like categories/options) — this was a pure data bug.
  `0004` moves the JSON into `labels` and reduces `label` to the plain English string
  (`label:"Body type"`, `labels:{"en":"Body type","ky":"Денеси"}`); idempotent (once `label` is a plain string
  it won't re-run), display-columns-only (no listing data). Verified the migration output is **byte-identical**
  to a fresh provision. seed.sql regenerated to the correct two-column shape; `gen_ky_labels.py` now emits it
  (and is seed-only — migrations are hand-authored history so a re-run can't clobber a shipped one).
  `test_phase0` 219 ok; applied + verified live on local :8080 (`category_form` → `label` plain, `labels`
  populated) and prod jarchy.

- **Kyrgyz display labels regenerated from the bilingual `taxonomy/*.md`** — SHIPPED. `labels.ky` is now set
  on **all three** levels — categories, attribute labels, AND **enum options** (which had *no* KY before) —
  parsed from the `English [KY]` specs (ky = the `[bracket]`, else the English word; bare tokens same in both).
  Fixed the stale-draft KY too: long calques trimmed (`cat-trucks` «Жүк унаалары жана атайын техника» → «Жүк
  унаа»), the three top cats (transport/realestate/electronics) filled, and Russian `ь` removed («Компьютерлер»
  → «Компютерлер», «Модель» → «Модел»). **Zero `ь`/`ъ`** in any ky. English + codes untouched. Caught a trap:
  the specs are **not** in cellar option order (`transmission` spec = Automatic·Manual·… but the codes are
  manual,automatic,…) — options are matched by **English label ↔ code**, not position, with a hard-fail on any
  unmatched option, so no code is ever mislabeled. The specs now live in the bundle at
  `apps/classifieds/taxonomy/`; a generator (`gen_ky_labels.py`) rewrites `seed.sql` **and** emits
  `migrations/0003_ky_labels.sql` from one parse (so they can't drift). Shipped as a **data-preserving
  migration** (label columns only — listing attribute *values* are codes, untouched), so live DBs get it
  without a re-provision. Applied + verified on local :8080 (`category_form` breadcrumb + attr + option KY all
  flow); `test_phase0.py` 219 ok (fresh-provision path also correct). See frontend `FROM-BACKEND.md`.

- **Taxonomy de-Russianed → English-canonical** — SHIPPED. Root ask: enum option `code`s were Russian
  display-strings. Now the **entire classifieds taxonomy is English-canonical**, generated from the frontend's
  `taxonomy/*.md` (en) + `ky-taxonomy.draft.json` (ky): every enum option `code` is an English slug
  (`sedan`,`manual`,`long-term-rent`,`lpg`…), `labels` carry per-locale display (`{en, ky}`), category/attribute
  names + geo are English/romanized (Bishkek·Chuy·Osh·Jalal-Abad…), and hooks strings (notifications, verify
  email, units, errors) are English too. **Zero Russian** in `seed.sql`/`hooks.lua` (KY labels are Kyrgyz-Cyrillic,
  which stays). Also corrected a couple of trap terms (Газ→**lpg** not "gas"; a few labels polished: Deal→Listing
  type, Body→Body type, Screen→Screen size). Since there's no data to preserve, this ships as a **seed rewrite +
  fresh re-provision** (no in-place migration). Tests updated to slugs (`test_phase0` 219 ok; siblings green).
  **NB (frontend):** stop the runtime `labels.ky` PATCH loader — labels are ephemeral that way (wiped on re-seed,
  never reach prod). Labels now live in the **seed** (canonical). Enum-option KY is your Phase 2 (add to the specs
  → regenerate). See frontend `FROM-BACKEND.md`.

- **Enum option-value + `highlights` localization — decoupled i18n model** — SHIPPED (localization slice).
  Root cause: option values were RU strings that were ALSO the stored/faceted value (RU baked in as
  canonical). Now an enum's `options` is **`[{code, labels}]`** — `code` is the language-neutral canonical
  value (what the client sends + what's stored/faceted); `labels` is the per-locale display map (`{ky,ru,…}`),
  **no language privileged**. **Back-compat:** legacy bare-string options (`["A"]`) still validate (the string
  IS the code, `labels:null`) and normalize to `[{code,labels}]` in `category_form`, so the seed migrates
  incrementally. Listing validation now checks the **code** — a display label is rejected, so display strings
  never leak into stored data. `before_category_attribute` validates codes non-empty + unique (both formats).
  For card specs: added **`highlights_kv`** = raw `[{key,value}]` (the stored value/code) alongside the legacy
  composed `highlights` (RU), so the client composes + localizes client-side. category/attribute `name`/`label`
  stay as a display **fallback** (Option A). **No schema change** (labels live inside the options JSON) →
  bundle-only, sync+restart. Tests: `test_phase0.py` (new-format accept; reject codeless/dupe; category_form
  `[{code,labels}]`; legacy normalize; code validates / display-label rejected). **⚠ client contract change:**
  `options` is now `[{code,labels}]`, not `string[]` — see frontend `FROM-BACKEND.md`.

- **`category_form` — `labels` now on `category` + every `breadcrumb` node** — SHIPPED (localization slice).
  The `category` node already carried `labels`; the fix adds it to the **breadcrumb** (the parent-walk
  query now selects `labels` and each node includes it), so KY-first headings + breadcrumbs localize
  (`labels[locale] ?? name`). Categories without a `labels` row simply omit the key → the client's
  existing `?? name` fallback applies. Bundle-only (`apps/classifieds/hooks.lua`). Test: `test_phase0.py`
  (seeded `cat-transport` ky label flows into the breadcrumb + the category node). (Enum-option-value +
  `highlights` localization is the separate Open item below.)

- **Classifieds catalog — taxonomy + `is_free` + admin-managed taxonomy** — SHIPPED (`6b4d7c7` is_free,
  `54e8a09` taxonomy, `fdfcd96` validation, `e867b7e` review hardening). All three asks:
  - **ask 1 — full taxonomy seeded** per `TAXONOMY.md`: **6 → 31 subcategories, 24 → 66 attributes** across
    Транспорт / Недвижимость / Электроника / Дом-и-сад / Личные-вещи / Животные (Работа + Услуги left bare,
    deferred). Real-estate: kept the `deal` **key** (no rename — old data/facets/tests hold) and **expanded
    its options to the 3-way** `["Продажа","Аренда долгосрочная","Аренда посуточно"]`, shared across all 5
    real-estate subcats. (Old dev-seed rows with `deal="Аренда"` were re-seeded; not on prod.)
  - **ask 2 — `is_free`** shipped. Contract: **create/update** accept `is_free:true` (a free listing carries
    **no price** — the engine nulls it + `price_negotiable=0`; a later priced update auto-clears `is_free`);
    **`price 0` is now invalid** (use `is_free`). Returned on **search rows, listing detail, and favorites**.
    Search: **`{ free:true }`** filters to free (facet-like) and every `search` response carries **`free_count`**
    (over the base set) for the sidebar toggle.
  - **ask 3 — YES, taxonomy is admin-manageable at runtime.** `category` + `category_attribute` are already
    `create/update/delete = admin` via generic `/api` (`POST /api/category`, `PATCH /api/category_attribute/<id>`,
    …). Added a **validation hook** (the integrity SQLite can't express) — rejects with a friendly **400**:
    category (slug format, `parent_id` exists, name/slug required); attribute (`type` ∈ enum|int|number|bool|text,
    `key` a lowercase ident, `category_id` exists, **enum requires a non-empty JSON `options` array** — on create
    AND update, `depends_on` references a real sibling key + needs `category_id` in the write). Slug uniqueness +
    FKs are DB-enforced. So the operator admin panel can self-serve the catalog.
  - **Reviewed:** two adversarial passes; 9 catalog findings fixed (the real ones: `is_free`-on-UPDATE integrity
    — a hook can't write SQL NULL on update, so `after()` reconciles — and an enum-flip validation bypass).
    Tests: `test_phase0.py` → **189 checks**; all classifieds ctests green.

- **Item 7 — gate participation on `email_verified`** — SHIPPED `93168de`, widened (product decision
  updated: **a verified email is required to POST, reveal a contact, or start a chat**; browsing stays
  open). Gated in the write hook (`before(create, listings)`) + `reveal_contact` + `start_conversation`;
  admins exempt. Stable signal **`email_not_verified`** in two shapes the client keys on: posting →
  **400** `{message:"email_not_verified"}`; contact rpcs → **200** `{result:{ok:false,error:"email_not_verified"}}`
  (documented in `apps/classifieds/FRONTEND.md`). Bundle-side (`require_verified`/`is_verified(who,action)`
  in `apps/classifieds/hooks.lua`). **Per-action env toggles** (`f914a6a`): `CLS_REQUIRE_VERIFIED_POST` /
  `CLS_REQUIRE_VERIFIED_CONTACT` each override the shared `CLS_REQUIRE_VERIFIED` default (all on unless a
  flag is `0`) — so you can gate post-only, contact-only, both, or neither, env-only. Tests:
  `test_moderation.py` `contact_gate_flow` (both gated) + `split_gate_flow` (post gated, contact open).
  Adversarial-reviewed (`wf` post-gate review: 1 low test-hermeticity finding, fixed; no bypass/fail-open).
  **Live status: deployed to the LOCAL :8080 instance only; jarchy prod pending.**

- **Email verification — 6-digit code (soft, non-blocking)** — SHIPPED `45ed373`. Answers to the two
  questions first: **(a)** SES **is** enabled for classifieds (jarchy inherits process-wide
  `no-reply@svngn.com` / SES:2465, no `_mail` override). **(b)** The engine already had verification
  (`email_verified` on the user, `/auth/verify-email` + `.../resend`) but as a **magic-link token** — so
  it was rebuilt as the requested **6-digit code**. Contract (frontend items 1–6 all met):
  - **item 1** `user.email_verified` — already on the register/login user object. ✓
  - **items 2–3** register auto-sends a code; **`POST /auth/verify-email { code }`** is now **Bearer-
    authenticated** (the session identifies the user): `200` verifies, `400` on wrong/expired. Code is
    **6-digit, sha256 at rest, 15-min TTL, single-use, 5-attempt cap** (then dead → resend). ✓
  - **item 4** **`POST /auth/verify-email/resend`** (Bearer) → `200`; a **server-side ~60s cooldown** is
    enforced in the engine (`CEL_AUTH_LOCKED` → no send), not just the client timer. ✓
  - **item 5** **RU** subject/text/html — jarchy's `render_email` hook renders the code in Russian
    (`ctx.code`); other apps get the engine's plain default. ✓
  - **item 6** already-verified / OAuth (pre-verified) → no code minted (`CEL_AUTH_CONFLICT`). ✓
  - Engine internals: `cel_random_code` (bias-free), `cel_email_verifications` re-keyed (v4→v5 migration),
    `cel_auth_create_email_code` / `cel_auth_verify_email_code`. Tests: `auth_sqlite_test.c` unit cases +
    the `email_verification` e2e ported to the code flow; **81/81** green. Contract in
    `docs/frontend-guide.md`. **Endpoint names:** kept the engine's `/auth/verify-email` (+ `/resend`)
    rather than the proposed `/auth/email/*` — same behavior, wire to these. (**item 7 — the hard gate —
    is a separate Open item pending a product decision.**)

- **classifieds notifications — "mark read" already exists (contract mismatch)** — WORKING AS INTENDED,
  no engine/bundle change. The badge can be cleared; the client was calling the wrong endpoints
  (`mark_notifications_read` isn't whitelisted → 403; `PATCH /api/notification` is admin-only by design →
  403). Everything the bell needs already exists — full contract (all owner-scoped, role `user`):
  - `POST /rpc/notifications {unread_only?}` → `{ notifications:[{id,type,title,body,subject_id,read_at,created_at}] }`
  - `POST /rpc/unread_count` → `{ unread:N }`
  - **`POST /rpc/mark_read {id?}`** → `{ unread:N }` — omit `id` = mark ALL of mine read; pass `id` = that one. ← the badge-clear.
  - realtime: `SUBSCRIBE {table:"notification"}` → live `CHANGE` on new ones (owner-scoped).
  - **types + `subject_id` (for deep-link routing):** `message` → `subject_id` = conversation_id;
    `saved_search` → subject_id = matching listing id; `listing_expired` → subject_id = listing id.
  Documented in `docs/frontend-guide.md`. (frontend: swap `mark_notifications_read` → `mark_read`, and
  read via the `notifications` rpc rather than `/api/notification`.)

- **dev test logins (non-admin) + `cellar passwd` CLI** — the classifieds `run.sh` now provisions two
  stable `role=user` accounts out of the box (idempotent, dev only), so the frontend has non-admin creds:
  - `admin@classifieds.local` / `classifieds01` — role `admin`
  - `seller@classifieds.local` / `test1234` — role `user` (the seeded `--owner`: **owns 45 listings**, so
    `my_listings` returns real rows)
  - `buyer@classifieds.local` / `test1234` — role `user` (for favorites / reveal / chat flows)

  These survive a fresh `.run/` re-provision. To reset any password out-of-band (no email round-trip),
  the engine gained a CLI verb: **`cellar passwd <email> <new-password>`** (mirrors the `cellar.set_password`
  primitive — sets the hash, revokes the user's sessions + pending MFA + trusted devices, clears lockout).
  `CEL_DATA_DB=<bundle>/data.db cellar passwd <email> <pw>`. e2e in `auth_hardening_test.sh`.

- **classifieds `search` — category is now subtree-inclusive** — `search {category}` matches the given
  node **and all its descendants**, so browsing a parent (e.g. `cat-transport`) returns the whole
  subtree (`cat-cars` + `cat-moto`), while a leaf still returns just itself. Resolved in the bundle
  (`apps/classifieds/hooks.lua`) — the engine owns the tree, so a one-shot recursive CTE expands
  id-or-slug → `{self + descendants}` and the query filters `category_id IN (…)`. The client no longer
  needs to fetch the tree and OR ids. Sidebar **facets stay leaf-only** (a parent is heterogeneous → no
  filterable attrs → no facet block), exactly as noted; per-row `highlights` still resolve from each
  listing's own leaf category. Unknown category still → 0. e2e: `test_phase0.py` (parent ⊇ leaf,
  parent-has-no-direct-listings, unknown→0). Verified live on the seeded bundle: `cat-transport` 0 → 90.

- **classifieds `search` rows — display enrichments** — the `search` rpc rows now also carry
  `condition`, `price_negotiable`, `district_id`, `seller_id`, `seller_name`, `saved_count`, and
  `highlights` (a short category-composed specs array from `listing_facet`, e.g. `["1995","212 372 км",
  "Автомат"]`; unit-bearing numbers get a thousands separator, unitless like year stay plain). All
  additive. `seller_name` comes from the new `user_profile` table (below), null until the seller sets one.
- **classifieds `listing` — public seller block** — `listing` now returns
  `seller:{ id, name, member_since (unix epoch), listing_count (active), verified }` alongside
  `{listing, favorite_count, favorited}`. Phone stays OUT (reveal-only). `name` from `user_profile`.
  NEW: `user_profile(id=cel_users.id, display_name)` app table + a `set_profile {name}` rpc (auth, own)
  so users set a public display name (the engine's `cel_users` has none). `display_name` is null until set.
- **classifieds media — square `thumb`** — `thumb` is now a **400×400 center-crop** (was a 320 fit-box),
  so cards are uniform 1:1 without client cropping. Added `image_encode_jpeg_square` (center-crop cover,
  never upscales) in the engine image lib; `media.c` `thumb` variant uses it. `full` unchanged. Covered by
  `image_proc` + `media` tests. NOTE: dev-seeded thumbs predate this — re-seed or re-upload for square dev thumbs.
- **classifieds `my-listings` — engagement stats** — a new `my_listings` rpc (auth, owner-scoped) returns
  the caller's listings each with `views_count` (from the `listing_viewed` EventSink events) and
  `contacts_count` (from `contact_event`). `/api/listings` (generic CRUD) can't compute these, so this is
  the rpc to use for the seller's management page.

- **classifieds chat — realtime message delivery over WS** — WORKING AS INTENDED, no engine change.
  `message` is `realtime:true` + `owner_via` (conversation_member), so the engine already pushes a
  live `CHANGE` for each new message to the two participants and denies non-members' subscribes —
  proven by the `classifieds_chat_ws` e2e. The gap was docs: the WS subscribe shape wasn't written
  down, so the client polled. Documented the binary frame protocol + the concrete chat/notification
  subscriptions in `docs/frontend-guide.md §5` (subscribe `{table:"message", key:{column:"conversation_id",
  value:<id>}}` → `CHANGE`; notifications = `{table:"notification"}`, owner-scoped). Also noted the
  dev-proxy needs `ws:true` (WS is Host-routed like the API). Drop the polling; no backend work.

- **No revocable device token for PIN "fast sign-in"** — added device tokens: a long-lived, revocable
  credential a client stores (e.g. encrypted behind a PIN) and exchanges for fresh sessions without
  re-entering the password. `POST /auth/device {label?}` (Bearer) → `{id, device_token}` (shown once);
  `POST /auth/session/from-device {device_token}` → `{token, user}` (public, rate-limited, no MFA step —
  the enrolled device is the possession factor); `GET /auth/devices` + `POST /auth/devices/revoke {id}`
  (own, Bearer). Token hashed at rest; **opt-in per app** via `_session.device_ttl_seconds` (0/absent →
  endpoints 404). **Static/reusable** (rotation can layer on later). Account recovery (password reset /
  `set_password` / log-out-everywhere) revokes all the user's device tokens — which is also the admin
  force-revoke. `1cc0e20` (e2e in `device_token_test.py` + unit in `auth_sqlite_test.c`; client contract
  in `docs/frontend-guide.md`).

- **No way to reset an EXISTING user's password without email (admin set-password)** — added the
  `cellar.set_password(email, new_password) → true, err` Lua primitive, the update-side sibling of
  `cellar.create_user`: sets the password on an existing `password` identity with NO current-password
  check (keyed by email) and revokes the target's sessions + pending MFA + clears lockout. The user then
  sets their own via the authenticated `POST /auth/password/change`. **No separate `user_role` primitive
  needed** — a hook can already read the target's role via `cellar.query('SELECT role FROM cel_users …')`,
  so the bundle self-serves who-may-reset-whom. Safety floor: the engine refuses resetting a **superuser**
  (admin-takeover guard, mirroring create_user's refuse-to-mint-superuser); rpc-only (write-lock-reentry
  guard, no deadlock). `13631b5` (e2e in `rpc_test.py` + `create_user_ctx_test.py`; example in
  `docs/frontend-guide.md`). Suite 76/76, ASan-clean.
- **No authenticated in-session "change password" endpoint** — added
  `POST /auth/password/change {current_password, new_password}` (Bearer): verifies the
  current password (constant-time) then sets the new one; no email round-trip, the session
  stays valid; `401` on wrong current. `fee1617` (e2e in `password_reset_test.py`).
- **No way for a non-superuser role to create a login account** — added the
  `cellar.create_user(email, password, role) → id, err` Lua primitive, so a bundle `rpc`
  can mint logins under its own authz (e.g. a `manager` creates `clerk`s only) and capture
  the new id for a roster row. `POST /auth/users` stays superuser-only; the engine refuses
  `platform_admin`, the bundle enforces who-may-create-whom. `fee1617` (e2e in `rpc_test.py`;
  example in `docs/frontend-guide.md`).
- **Cascade soft-delete didn't emit realtime** — a parent delete tombstoned children but
  subscribers to child tables only saw it on the next pull. Now fires a live `DELETE` per
  cascaded child. `016737a` (+ rev-waste follow-up `ef196c0`).
- **`realtime`-only policy entry silently denied all CRUD** — adding `{ "realtime": true }`
  to a table fail-closed its CRUD for non-superusers. A metadata-only entry now falls through
  to `_default`. `a06d964`.
- **Malformed `where`-tree returned 500** — `{"not":{}}` / `{"and":[{}]}` emitted bad SQL.
  Now a clean 400, plus a nesting-depth cap. `1d28d2b`.

## Won't fix / by design

- **`del` with a stale `base_rev` returns `status:"conflict"` but still deletes** — this is
  correct LWW: read `winner` (`"incoming"` ⇒ your delete won). Not a bug.

/* ============================================================================
 * cellar — identity & authorization policy.
 *
 * Deny-by-default. Every data operation resolves a caller identity from a session
 * token, then checks a per-table, per-action policy before touching the DB. The
 * built-in defaults (admin = all, editor = read+create+update, viewer = read,
 * anon = nothing) apply unless a policies.json overrides a table. `admin` is a
 * superuser (always allowed).
 *
 * Roles are not baked into the engine: a deployment defines its own vocabulary
 * (rider/driver, customer/staff, …) under a reserved "_roles" object in the
 * policy config — each entry sets "superuser" and/or a default-action "allow"
 * list. _roles entries override or extend the built-ins additively (a role not
 * mentioned keeps its built-in default; `platform_admin` is always a superuser).
 * The engine treats every role as an opaque string, so "configure, don't fork".
 * ============================================================================ */
#ifndef CEL_POLICY_H
#define CEL_POLICY_H

#include <stdbool.h>
#include <stddef.h>

#include "core/session.h"   /* cel_session_policy_t */

typedef struct {
    bool authenticated;
    char user_id[37];
    char role[32];      /* admin | editor | viewer | platform_admin | "anon" when unauthenticated */
} cel_identity_t;

typedef enum {
    CEL_ACT_LIST,
    CEL_ACT_GET,
    CEL_ACT_CREATE,
    CEL_ACT_UPDATE,
    CEL_ACT_DELETE,
} cel_action_t;

/* Resolve a session token (may be NULL/empty) to an identity. Unknown/expired
 * tokens yield an unauthenticated identity with role "anon". */
void cel_identity_from_token(const char *token, cel_identity_t *out);

/* True if `role` may perform `action` on `table`. */
bool cel_policy_allows(const char *table, cel_action_t action, const char *role);

/* If (table, action) is row-scoped to the caller, returns the ownership column
 * name (the row's owner must equal the caller's user id); otherwise NULL.
 * admin is a superuser and is never row-scoped. (EQ scoping only — see
 * cel_policy_owner_scope for the OR / relationship kinds.) */
const char *cel_policy_owner_column(const char *table, cel_action_t action, const char *role);

/* The richer owner-scoping spec for (table, action, role): a single column (EQ),
 * any of several columns (OR), or membership in a related table (VIA). Configured
 * in policies.json per action as one of:
 *   "owner_column": "c"
 *   "owner_any":    ["c1","c2", ...]
 *   "owner_via":    { "table": "...", "ref": "...", "local": "...", "user": "..." }
 * Returns true and fills *out when there is owner scoping; false (kind NONE) for
 * superusers, unscoped actions, or no config. Strings point into the loaded
 * config and are valid until cel_policy_cleanup. */
typedef enum { CEL_OWNER_NONE = 0, CEL_OWNER_EQ, CEL_OWNER_ANY, CEL_OWNER_VIA } cel_owner_kind_t;
#define CEL_MAX_OWNER_COLS 4
typedef struct {
    cel_owner_kind_t kind;
    const char *column;                        /* EQ */
    const char *columns[CEL_MAX_OWNER_COLS];   /* ANY */
    int ncolumns;
    struct { const char *table, *ref, *local, *user; } via;  /* VIA */
} cel_owner_spec_t;

bool cel_policy_owner_scope(const char *table, cel_action_t action,
                            const char *role, cel_owner_spec_t *out);

/* Load an optional policy config file (JSON). Pass NULL to use built-in defaults.
 * Returns 0 on success (or when no file is configured), -1 on parse error.
 * This loads the PROCESS DEFAULT — the single-app policy and the fallback for any
 * app without its own policies.json. */
int cel_policy_init(const char *config_path);
void cel_policy_cleanup(void);

/* ---- per-app policy (multi-app) ------------------------------------------- */

/* An opaque, loaded policy config — one per app (its bundle policies.json). */
typedef struct cel_policy cel_policy_t;

/* Load a bundle's policies.json into its own object, or NULL when the file is
 * absent/empty/unparseable (the app falls back to the process default / built-ins).
 * Free with cel_policy_free. */
cel_policy_t *cel_policy_load(const char *config_path);
void          cel_policy_free(cel_policy_t *p);

/* Bind / clear this thread's active policy for the duration of a request (set by
 * cel_apps_enter to the current app's policy). With none bound, the query
 * functions below use the process default from cel_policy_init. */
void cel_policy_set_active(cel_policy_t *p);
void cel_policy_clear_active(void);

/* True if `role` is a policy-layer superuser (per the _roles config / built-ins:
 * admin and platform_admin by default). Superusers bypass role + row checks. */
bool cel_role_is_superuser(const char *role);

/* True if `table` is opted into realtime change events ("realtime": true in its
 * policy-config entry). Deny-by-default: no config / no flag ⇒ false. */
bool cel_policy_realtime_enabled(const char *table);

/* True if `role` may call the RPC function `fn`. Deny-by-default: the function
 * must be whitelisted under "_rpc" (so even a superuser cannot reach a function
 * that is not exposed), then a superuser bypasses the per-function roles list:
 *   "_rpc": { "request_ride": { "roles": ["rider","admin"] } } */
bool cel_policy_rpc_allows(const char *fn, const char *role);

/* Fill `out` with up to `max` whitelisted RPC function names (pointers into the
 * loaded config, valid for the process lifetime); returns the count. Used at
 * startup to audit which exposed functions are SECURITY DEFINER (H-4). */
int cel_policy_rpc_names(const char **out, int max);

/* Per-app OAuth client id(s) (audience) for `provider`, from the thread-active
 * bundle's `_oauth`: { "google": { "client_id": "web-id" } }, a comma list
 * "web-id,ios-id", or an array ["web-id", "ios-id", "android-id"] (one product's
 * web + native clients). Written into `buf` as a comma list and returned. NULL
 * when the bundle sets no client_id (the caller falls back to the process-wide
 * CEL_OAUTH_<NAME>_CLIENT_ID); "" when it sets one that can't be used (wrong
 * type, empty, too long): the caller must refuse, never fall back. Only the public client id is
 * read here; SMTP/OAuth secrets never live in the bundle. */
const char *cel_policy_oauth_client_id(const char *provider, char *buf, size_t n);

/* False when the bundle sets "_signup": { "password": false }: POST /auth/register
 * is refused (403) while OAuth sign-in still provisions new users. */
bool cel_policy_password_signup_enabled(void);
/* True when sign-in must carry a server-minted nonce (_oauth.require_nonce, or
 * CEL_OAUTH_REQUIRE_NONCE=1). */
bool cel_policy_oauth_require_nonce(void);

/* Per-app email From address / display name, from the thread-active bundle's
 * `_mail` (e.g. { "from": "no-reply@app.com", "from_name": "App" }). Each returns
 * NULL when unset, so callers fall back to the process-wide CEL_MAIL_FROM /
 * _FROM_NAME. Only the public identity is read here; SMTP creds stay in env. */
const char *cel_policy_mail_from(void);
const char *cel_policy_mail_from_name(void);

/* ---- per-app session policy ----------------------------------------------- */

/* Resolve the active app's `_session` block (policies.json) into `out`. Fills the
 * built-in default (fixed, 24h) when there's no block / no active policy; an
 * unknown strategy is logged and falls back to the safe default (fixed). Reads the
 * thread-active policy, so call it after cel_policy_set_active. */
void cel_policy_session(cel_session_policy_t *out);

/* ---- self-service registration (Phase 8) ---------------------------------- */

/* True if `role` may be obtained via self-service signup: it must be flagged
 * "self_register": true in the _roles config AND not be a superuser. Privileged
 * roles are provisioned out-of-band only — the boundary that stops signup from
 * escalating. Deny-by-default: unknown/unflagged roles return false. */
bool cel_role_can_self_register(const char *role);

/* Writes the default signup role (the first self-registerable role in _roles)
 * into `out` and returns true; returns false if no role is self-registerable.
 * Used when a register request omits an explicit role. */
bool cel_role_default_signup(char *out, size_t out_len);

#endif /* CEL_POLICY_H */

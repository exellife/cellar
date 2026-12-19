/* ============================================================================
 * cellar — transport-neutral engine API.
 *
 * The data/auth operations as plain functions over JSON, independent of how the
 * request arrived. Both the WebSocket opcode handlers and the REST routes are
 * thin adapters over these: they parse a request into a cJSON, call here, then
 * serialize the returned body for their transport. `http_status` doubles as the
 * success/error signal (>= 400 means error) for both.
 * ============================================================================ */
#ifndef CEL_API_H
#define CEL_API_H

#include <cjson/cJSON.h>
#include "policy.h"
#include "realtime.h"
#include "core/app_db.h"   /* app_db_t — the per-app SQLite handle the data ops run against */

typedef struct {
    cJSON *body;        /* response object (caller owns / cJSON_Delete) */
    int    http_status; /* 200 ok; >=400 error (401/403/404/400/500/...) */
} cel_api_result_t;

/* All data ops take the caller identity and are authorization-checked (deny by
 * default): unauthenticated -> 401, insufficient role -> 403.
 *   list  : { table, select?, where?, order?, limit?, offset? }
 *   get   : { table, id }                                                   */
cel_api_result_t cel_api_list(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_get(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_schema(const cel_identity_t *who);

/* Offline-first sync — delta pull (design: cellar-sync-design.md). Returns the
 * caller's owner-scoped rows (INCLUDING tombstones) across syncable tables with
 * rev > since: { changes: { table: [rows] }, cursor, more }. Req: { since, tables?,
 * limit? }. Engine built-in (not a hooks.lua rpc). */
cel_api_result_t cel_api_sync_pull(const cel_identity_t *who, const cJSON *req);

/* Offline-first sync — delta push (design: cellar-sync-design.md). Applies a batch
 * of client mutations all-or-nothing: { mutations: [{ op:"put"|"del", table, id,
 * base_rev?, values? }] } -> { results: [{ id, status:"applied"|"conflict",
 * winner?, rev }], cursor }. Conflicts (base_rev != current rev) resolve LWW by
 * default, overridable by a resolve() hook. Goes through authorize/before per row. */
cel_api_result_t cel_api_sync_push(const cel_identity_t *who, const cJSON *req);

/* login is public (no identity required). With TOTP 2FA enabled, a user who has a
 * confirmed enrollment gets 200 + {status:"mfa_required", challenge} instead of a
 * token; the client completes login by POSTing the challenge + code to mfa_verify. */
/* POST /auth/login-code: redeem a one-time sign-in code for a session. */
cel_api_result_t cel_api_login_code(const cJSON *req);
cel_api_result_t cel_api_login(const cJSON *req);

/* TOTP two-factor (PLAN §7e). enroll/confirm/disable act on the authenticated
 * caller's own account; verify is public (it's the second login step, gated by the
 * challenge + code, not a session).
 *   enroll  : {}                       -> 200 {secret, otpauth_uri} / 403 (off) / 409 (already)
 *   confirm : { code }                 -> 200 {status:"confirmed"} / 401 / 400
 *   disable : { code }                 -> 200 / 401 / 400
 *   verify  : { challenge, code }      -> 200 {token, user} / 401                          */
cel_api_result_t cel_api_mfa_enroll(const cel_identity_t *who);
cel_api_result_t cel_api_mfa_confirm(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_mfa_disable(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_mfa_verify(const cJSON *req);
/* Regenerate one-time recovery codes (needs a current TOTP code). confirm also
 * returns the initial set. verify accepts a recovery code in place of a TOTP code.
 *   recovery-codes : { code }  -> 200 {recovery_codes:[...]} / 401                 */
cel_api_result_t cel_api_mfa_recovery(const cel_identity_t *who, const cJSON *req);

/* Federated sign-in (OIDC, "Option B"): the client passes an ID token it obtained
 * from the provider; cellar verifies it and find-or-links the identity.
 *   oauth : { provider, id_token }  -> 200 {token, user} / 401 (bad token) / 403   */
/* POST /auth/oauth/nonce: a server-minted, single-use, per-app nonce (10 min) for
 * the client to put in its provider sign-in request and send back to /auth/oauth. */
cel_api_result_t cel_api_oauth_nonce(void);
cel_api_result_t cel_api_oauth(const cJSON *req);

/* Password reset (emailed, single-use token; builds on the mailer). forgot always
 * returns 200 (anti-enumeration); reset redeems the token, sets the new password,
 * and revokes the user's sessions.
 *   forgot : { email }            -> 200 (always)
 *   reset  : { token, password }  -> 200 / 400 (bad/expired token, weak password)  */
cel_api_result_t cel_api_password_forgot(const cJSON *req);
cel_api_result_t cel_api_password_reset(const cJSON *req);

/* Authenticated in-session password change (Bearer): { current_password,
 * new_password } -> 200 / 401 (unauthenticated, or current password wrong) /
 * 400 (weak new password). Sessions are left intact. */
cel_api_result_t cel_api_password_change(const cel_identity_t *who, const cJSON *req);

/* Device tokens (PIN fast-login; opt-in via _session.device_ttl_seconds, else 404).
 *   device         (Bearer): { label? } -> 201 { id, device_token }  (token shown once)
 *   session/from-device     : { device_token } -> 200 { token, user } (public; throttled)
 *   devices        (Bearer): -> 200 { devices: [...] }   (caller's own, no token values)
 *   devices/revoke (Bearer): { id } -> 200 / 404 (no such device) */
cel_api_result_t cel_api_device_create(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_device_exchange(const cJSON *req);
cel_api_result_t cel_api_device_list(const cel_identity_t *who);
cel_api_result_t cel_api_device_revoke(const cel_identity_t *who, const cJSON *req);

/* Web-push subscriptions (NotifChannel off-site delivery; all Bearer):
 *   push/subscribe   : { endpoint, keys:{p256dh, auth}, ua? } -> 201 { id } (upsert)
 *   push/unsubscribe : { endpoint | id } -> 200 / 404
 *   push/subscriptions -> 200 { subscriptions: [...] } (caller's own) */
cel_api_result_t cel_api_push_subscribe(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_push_unsubscribe(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_push_list(const cel_identity_t *who);

/* Email verification (emailed single-use token; sent on register). verify redeems
 * the token; resend re-sends to the authenticated caller (idempotent).
 *   verify-email        : { token }  -> 200 / 400
 *   verify-email/resend : (Bearer)   -> 200 (always)                              */
cel_api_result_t cel_api_verify_email(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_verify_email_resend(const cel_identity_t *who);

/* register is public self-service signup. Gated by the role config: only roles
 * flagged self-registerable (and never superusers) can be created this way; see
 * cel_role_can_self_register. On success auto-logs-in (returns a session token).
 *   register : { email, password, role? }  -> 201 + {token, user} / 403 / 409   */
cel_api_result_t cel_api_register(const cJSON *req);

/* Admin-provisioned account creation (authenticated, superuser-only). Cannot
 * create platform_admin (out-of-band/CLI only — keeps the platform tier
 * unreachable in-band).
 *   create user : { email, password, role } -> 201 + {user} / 403 / 409 */
cel_api_result_t cel_api_create_user(const cel_identity_t *who, const cJSON *req);

/*   create : { table, values: {col: v, ...} }       -> 201 + inserted row
 *   update : { table, id, values: {col: v, ...} }    -> 200 + updated row / 404
 *   delete : { table, id }                            -> 200 + deleted row / 404  */
cel_api_result_t cel_api_create(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_update(const cel_identity_t *who, const cJSON *req);
cel_api_result_t cel_api_delete(const cel_identity_t *who, const cJSON *req);

/* Call a whitelisted RPC as an authz'd operation. Deny-by-default via the "_rpc"
 * config. DEFERRED on the SQLite backend: there is no Postgres-style SQL-function
 * RPC, so a whitelisted call currently resolves but returns 501; RPC returns in
 * the hook layer (design §8) in Phase 2.
 *   rpc : { fn, args? }  -> 501 (not yet) / 403 / 400 */
cel_api_result_t cel_api_rpc(const cel_identity_t *who, const cJSON *req);

/* No-op on SQLite (kept for the startup call site): the SECURITY DEFINER audit
 * was Postgres-specific. RPC authorization moves to the hook layer in Phase 2. */
void cel_rpc_audit_security_definer(void);

/* Authorize a realtime subscription request { table, key?:{column,value} } for
 * `who`, reusing the LIST access rules: the table must be readable by the role
 * and realtime-enabled; the caller's scope becomes the delivery predicates in
 * *sub. A VIA-scoped (membership) table requires a `key` naming its local column;
 * membership is verified by one query and collapses to an equality predicate.
 * Returns an HTTP status (200 ok) and, on failure, a reason in errbuf. */
int cel_api_authorize_subscription(const cel_identity_t *who, const cJSON *req,
                                   cel_subscription_t *sub, char *errbuf, size_t errlen);

/* Publish-time re-authorization for a VIA (membership) subscription: re-verifies
 * the subscriber is still a member (M-5). Register with cel_realtime_init. */
bool cel_api_rt_recheck_member(const cel_subscription_t *sub);

/* The on_realtime() per-subscriber delivery filter. Register with
 * cel_realtime_set_filter. Returns true to deliver this change to this subscriber. */
/* Realtime session re-check (cel_realtime_set_session_check): the subscription's
 * session is still valid for its user + role. */
bool cel_api_rt_session_valid(const cel_subscription_t *sub);
bool cel_api_rt_filter(const cel_subscription_t *sub, const char *table,
                       const char *op, const cJSON *row);

#endif /* CEL_API_H */

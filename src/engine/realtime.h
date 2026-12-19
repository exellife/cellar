/* ============================================================================
 * cellar — realtime change events (subscription registry + authz fan-out).
 *
 * A WebSocket client SUBSCRIBEs to a realtime-enabled table; thereafter every
 * create/update/delete that it is ALLOWED TO SEE is pushed to it as a CHANGE.
 * "Allowed to see" reuses the same access rules as LIST (see api.c): the engine
 * resolves the caller's scope, binds it to concrete values, and hands this module
 * a set of delivery PREDICATES. Delivery is then a pure in-memory match of each
 * change row against every subscriber's predicates — no per-event DB query.
 *
 * Source-agnostic: this module only exposes cel_realtime_publish(), called today
 * by an in-process emit from the write path. A LISTEN/NOTIFY (or WAL) source can
 * feed the SAME entry point later without touching the registry or the protocol.
 * ============================================================================ */
#ifndef CEL_REALTIME_H
#define CEL_REALTIME_H

#include <cjson/cJSON.h>
#include <stdbool.h>
#include <stddef.h>

#define CEL_RT_MAX_OR     4
#define CEL_RT_MAX_PREDS  4    /* tenant + owner (+headroom) — mirrors CEL_MAX_SCOPE */
#define CEL_RT_IDENT     64
#define CEL_RT_VALUE    128

/* A delivery predicate. The subscriber receives a change only if the row matches
 * EVERY predicate (an empty set matches everything — a superuser sees all rows).
 *   EQ : row[column] == value
 *   OR : row[cols[i]] == value for some i
 * `value` is concrete — the subscriber's user/tenant id, or a key value they were
 * authorized for at subscribe time (a VIA membership collapses to EQ once proven). */
typedef struct {
    bool is_or;
    char column[CEL_RT_IDENT];               /* EQ */
    char cols[CEL_RT_MAX_OR][CEL_RT_IDENT];  /* OR */
    int  ncols;
    char value[CEL_RT_VALUE];
} cel_rt_pred_t;

/* A registered subscription: a table plus the predicates that gate delivery. */
typedef struct {
    /* The app this subscription belongs to (the stable per-app handle it was
     * created under). Delivery requires the publishing app to match — isolation
     * is the file boundary, and many apps have identically-named tables, so a
     * write in one app must never reach another app's subscriber. */
    const void *app;
    char table[CEL_RT_IDENT];
    cel_rt_pred_t preds[CEL_RT_MAX_PREDS];
    int  npreds;
    /* VIA (membership) gating (M-5): the flat predicate above pins the row to the
     * subscribed key (e.g. conversation_id), but membership can be revoked AFTER
     * subscribe — so a VIA subscription is re-authorized against the membership
     * table on every publish. These fields carry what that re-check needs; `via`
     * is false for EQ/OR subscriptions (no per-publish DB query). */
    bool via;
    char via_table[CEL_RT_IDENT];
    char via_ref[CEL_RT_IDENT];
    char via_user[CEL_RT_IDENT];
    char via_key[CEL_RT_VALUE];   /* the ref value subscribed to (e.g. conversation id) */
    char user_id[CEL_RT_VALUE];   /* the subscriber's user id (set for every sub) */
    char role[CEL_RT_IDENT];      /* the subscriber's role (passed to on_realtime) */
    /* Session re-check (review 2026-12 #8): the hash of the session token that
     * subscribed, the revocation generation it was last verified at, and when.
     * Publish re-verifies the session when the generation moved (a logout,
     * deactivation, password change, ... happened somewhere) or the check is
     * older than CEL_RT_RECHECK_SECS, and drops the subscription if it's gone.
     * Empty session_hash = not checked (internal/tests). */
    char          session_hash[65];
    unsigned long auth_gen;
    long          auth_checked;
} cel_subscription_t;

#define CEL_RT_RECHECK_SECS 300

/* The transport push: deliver a framed CHANGE carrying `json` to connection fd. */
typedef void (*cel_rt_send_fn)(int fd, const char *json, size_t len);
/* Re-authorize a VIA subscription at publish time: true iff the subscriber is
 * STILL a member (a fresh membership query). NULL => VIA subs never deliver. */
typedef bool (*cel_rt_member_fn)(const cel_subscription_t *sub);
/* Optional per-subscriber delivery filter (the on_realtime hook): true to deliver
 * this change to this subscriber, false to drop it. NULL => deliver all. Runs
 * outside the registry lock. */
typedef bool (*cel_rt_filter_fn)(const cel_subscription_t *sub, const char *table,
                                 const char *op, const cJSON *row);

/* Session re-check: true iff the subscriber's session (sub->session_hash) is still
 * valid for sub->user_id / sub->role. `gen` returns the current revocation
 * generation. Runs on the publishing thread with the app bound, outside the lock. */
typedef bool (*cel_rt_session_fn)(const cel_subscription_t *sub);
typedef unsigned long (*cel_rt_gen_fn)(void);

void cel_realtime_init(cel_rt_send_fn send, cel_rt_member_fn member);
/* Install the session re-check (NULL disables it). */
void cel_realtime_set_session_check(cel_rt_session_fn check, cel_rt_gen_fn gen);
/* Install (or clear, with NULL) the delivery filter applied to every matched
 * subscriber after the predicate + membership checks. */
void cel_realtime_set_filter(cel_rt_filter_fn filter);
void cel_realtime_cleanup(void);

/* Register (or replace) the subscription for (fd, sub->table). Returns 0 on ok. */
int  cel_realtime_subscribe(int fd, const cel_subscription_t *sub);
/* Remove the (fd, table) subscription, if any. */
void cel_realtime_unsubscribe(int fd, const char *table);
/* Remove every subscription for fd (call on disconnect). */
void cel_realtime_drop_conn(int fd);

/* True if any subscription exists anywhere — the demand gate that keeps the write
 * path free of realtime cost when nobody is listening. */
bool cel_realtime_active(void);

/* Current number of active subscriptions (for metrics). */
long cel_realtime_count(void);

/* Deliver a change for `table` (op = "INSERT" | "UPDATE" | "DELETE") to every
 * matching subscriber OF THE PUBLISHING APP `app` (the per-app handle the write
 * ran under). Subscribers of other apps never see it. `row` is borrowed. */
void cel_realtime_publish(const void *app, const char *table, const char *op, const cJSON *row);

/* Exposed for unit testing: does `row` satisfy all of `preds`? */
bool cel_rt_row_matches(const cel_rt_pred_t *preds, int npreds, const cJSON *row);

#endif /* CEL_REALTIME_H */

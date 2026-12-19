#include "session_cache.h"
#include "metrics.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Chained hash, single mutex. The critical section is a short chain walk + a
 * struct copy, so one lock is fine for v1; shard by bucket if it ever shows up
 * in a profile. Memory is bounded by MAX_ENTRIES with a lazy sweep of expired
 * entries when full. */
#define NBUCKETS    4096
#define MAX_ENTRIES 100000

typedef struct sc_node {
    char *scope;              /* owning app (db path): a hit needs scope AND hash */
    char thash[65];           /* hex sha256 of the token; the raw token is never kept */
    cel_user_t user;
    time_t revalidate_at;     /* served only while now < revalidate_at */
    struct sc_node *next;
} sc_node_t;

static sc_node_t      *g_buckets[NBUCKETS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_ttl  = 0;     /* <=0 => disabled */
static long            g_count = 0;
static atomic_ulong    g_revocations = 0;   /* bumped on every evict/clear, even when disabled */

unsigned long cel_session_revocation_gen(void) { return atomic_load(&g_revocations); }

static unsigned bucket_of(const char *scope, const char *t) {
    unsigned h = 2166136261u;          /* FNV-1a over scope '\0' hash */
    for (const char *p = scope; *p; p++) { h ^= (unsigned char)*p; h *= 16777619u; }
    h *= 16777619u;
    for (const char *p = t; *p; p++) { h ^= (unsigned char)*p; h *= 16777619u; }
    return h & (NBUCKETS - 1);
}

static bool node_is(const sc_node_t *n, const char *scope, const char *thash) {
    return !strcmp(n->thash, thash) && !strcmp(n->scope, scope);
}

static bool key_ok(const char *scope, const char *thash) {
    return scope && *scope && thash && *thash && strlen(thash) < sizeof ((sc_node_t *)0)->thash;
}

static void free_node(sc_node_t *n) { free(n->scope); free(n); }

void cel_session_cache_init(int ttl_seconds) { g_ttl = ttl_seconds; }

static void free_chain(sc_node_t *n) { while (n) { sc_node_t *nx = n->next; free_node(n); n = nx; } }

void cel_session_cache_cleanup(void) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < NBUCKETS; i++) { free_chain(g_buckets[i]); g_buckets[i] = NULL; }
    g_count = 0;
    pthread_mutex_unlock(&g_lock);
}

void cel_session_cache_clear(void) { atomic_fetch_add(&g_revocations, 1); cel_session_cache_cleanup(); }

bool cel_session_cache_get(const char *scope, const char *thash, cel_user_t *user) {
    if (g_ttl <= 0 || !key_ok(scope, thash)) return false;
    time_t now = time(NULL);
    bool hit = false;
    unsigned b = bucket_of(scope, thash);
    pthread_mutex_lock(&g_lock);
    for (sc_node_t *n = g_buckets[b]; n; n = n->next) {
        if (node_is(n, scope, thash)) {
            if (now < n->revalidate_at) { *user = n->user; hit = true; }   /* else: stale -> miss */
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    cel_metric_inc(hit ? CEL_M_SCACHE_HIT : CEL_M_SCACHE_MISS);
    return hit;
}

/* Drop expired nodes from a chain; returns the new head. Caller holds the lock. */
static sc_node_t *sweep_chain(sc_node_t *n, time_t now) {
    sc_node_t *head = NULL, **pp = &head;
    while (n) {
        sc_node_t *nx = n->next;
        if (now < n->revalidate_at) { *pp = n; pp = &n->next; n->next = NULL; }
        else { free_node(n); g_count--; }
        n = nx;
    }
    return head;
}

void cel_session_cache_put(const char *scope, const char *thash, const cel_user_t *user) {
    if (g_ttl <= 0 || !key_ok(scope, thash) || !user) return;
    time_t now = time(NULL);
    unsigned b = bucket_of(scope, thash);
    pthread_mutex_lock(&g_lock);

    for (sc_node_t *n = g_buckets[b]; n; n = n->next) {           /* refresh existing */
        if (node_is(n, scope, thash)) {
            n->user = *user; n->revalidate_at = now + g_ttl;
            pthread_mutex_unlock(&g_lock);
            return;
        }
    }
    if (g_count >= MAX_ENTRIES) {                                 /* bound memory */
        for (int i = 0; i < NBUCKETS; i++) g_buckets[i] = sweep_chain(g_buckets[i], now);
        if (g_count >= MAX_ENTRIES) { pthread_mutex_unlock(&g_lock); return; }  /* skip caching */
    }
    sc_node_t *n = malloc(sizeof *n);
    if (n && !(n->scope = strdup(scope))) { free(n); n = NULL; }
    if (n) {
        snprintf(n->thash, sizeof n->thash, "%s", thash);
        n->user = *user; n->revalidate_at = now + g_ttl;
        n->next = g_buckets[b]; g_buckets[b] = n; g_count++;
    }
    pthread_mutex_unlock(&g_lock);
}

void cel_session_cache_evict(const char *scope, const char *thash) {
    atomic_fetch_add(&g_revocations, 1);
    if (!key_ok(scope, thash)) return;
    unsigned b = bucket_of(scope, thash);
    pthread_mutex_lock(&g_lock);
    sc_node_t **pp = &g_buckets[b];
    while (*pp) {
        sc_node_t *n = *pp;
        if (node_is(n, scope, thash)) { *pp = n->next; free_node(n); g_count--; break; }
        pp = &n->next;
    }
    pthread_mutex_unlock(&g_lock);
}

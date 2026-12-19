#include "rate_limit.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Chained hash of per-key token buckets + a mutex, per limiter instance (the
 * critical section is a short chain walk + a few flops). Memory is bounded with a
 * lazy sweep of idle (full) buckets when full — an idle key has refilled to
 * capacity, so dropping it loses no state. Mirrors session_cache.c's structure. */
#define NBUCKETS    1024
#define MAX_ENTRIES 100000

/* key is heap-owned and holds the FULL key: callers pass variable-length keys
 * (a short client IP, but also a canonical email recipient up to ~339 bytes for
 * the mail limiter). A fixed inline buffer truncated the stored key while
 * bucket_of()/strcmp compared the full one, so any over-long key never matched
 * an existing bucket and got a fresh full-token bucket every call — silently
 * defeating the throttle (audit 2026-08 #8). Store the whole key, no truncation. */
typedef struct rl_node {
    char  *key;
    double tokens;
    time_t last;          /* last refill (seconds) */
    struct rl_node *next;
} rl_node_t;

struct cel_ratelimit {
    rl_node_t      *buckets[NBUCKETS];
    pthread_mutex_t lock;
    int             limit;    /* burst size */
    double          rate;     /* tokens per second = limit/window */
    long            count;    /* live bucket count (for the sweep bound) */
    time_t          last_sweep; /* full-table sweeps run at most once a second */
};

static unsigned bucket_of(const char *k) {
    unsigned h = 2166136261u;             /* FNV-1a */
    for (const char *p = k; *p; p++) { h ^= (unsigned char)*p; h *= 16777619u; }
    return h & (NBUCKETS - 1);
}

cel_ratelimit_t *cel_ratelimit_create(int limit, int window_seconds) {
    if (limit <= 0 || window_seconds <= 0) return NULL;     /* disabled */
    cel_ratelimit_t *rl = calloc(1, sizeof *rl);
    if (!rl) return NULL;                                   /* fail open */
    rl->limit = limit;
    rl->rate  = (double)limit / (double)window_seconds;
    pthread_mutex_init(&rl->lock, NULL);
    return rl;
}

static void free_chain(rl_node_t *n) { while (n) { rl_node_t *nx = n->next; free(n->key); free(n); n = nx; } }

void cel_ratelimit_destroy(cel_ratelimit_t *rl) {
    if (!rl) return;
    pthread_mutex_lock(&rl->lock);
    for (int i = 0; i < NBUCKETS; i++) { free_chain(rl->buckets[i]); rl->buckets[i] = NULL; }
    pthread_mutex_unlock(&rl->lock);
    pthread_mutex_destroy(&rl->lock);
    free(rl);
}

/* Drop idle buckets from a chain: refill each by the time elapsed since its last
 * use first (a key seen once and never again would otherwise sit at limit-1
 * forever and never be swept), then drop those back at capacity — dropping them
 * loses no state. Caller holds the lock. */
static rl_node_t *sweep_chain(cel_ratelimit_t *rl, rl_node_t *n, time_t now) {
    rl_node_t *head = NULL, **pp = &head;
    while (n) {
        rl_node_t *nx = n->next;
        double tokens = n->tokens + (double)(now - n->last) * rl->rate;
        if (tokens >= (double)rl->limit) { free(n->key); free(n); rl->count--; }   /* full == idle */
        else { *pp = n; pp = &n->next; n->next = NULL; }
        n = nx;
    }
    return head;
}

bool cel_ratelimit_allow(cel_ratelimit_t *rl, const char *key) {
    if (!rl || !key || !*key) return true;                /* disabled / no key */
    time_t now = time(NULL);
    unsigned b = bucket_of(key);
    bool allow;

    pthread_mutex_lock(&rl->lock);
    rl_node_t *n = rl->buckets[b];
    while (n && strcmp(n->key, key) != 0) n = n->next;

    if (!n) {                                     /* new key: full bucket */
        if (rl->count >= MAX_ENTRIES && now != rl->last_sweep) {
            /* O(entries) under the lock: at most once a second, or a flood of new
             * keys would turn every call into a full scan. */
            rl->last_sweep = now;
            for (int i = 0; i < NBUCKETS; i++) rl->buckets[i] = sweep_chain(rl, rl->buckets[i], now);
        }
        if (rl->count >= MAX_ENTRIES) {
            /* Still full: every tracked key was used within its window. Neither grow
             * past the bound nor let new keys through untracked (that let a flood of
             * fresh keys switch the limiter off). Evict the least-recently-used bucket
             * from this key's chain (or the next non-empty one): a key being hammered
             * right now is recent, so it keeps its bucket. */
            for (unsigned k = 0; k < NBUCKETS; k++) {
                rl_node_t **chain = &rl->buckets[(b + k) & (NBUCKETS - 1)];
                if (!*chain) continue;
                rl_node_t **victim = chain;
                for (rl_node_t **pp = chain; *pp; pp = &(*pp)->next)
                    if ((*pp)->last < (*victim)->last) victim = pp;
                rl_node_t *v = *victim;
                *victim = v->next;
                free(v->key); free(v); rl->count--;
                break;
            }
        }
        n = malloc(sizeof *n);
        if (!n) { pthread_mutex_unlock(&rl->lock); return true; }  /* fail open */
        n->key = strdup(key);
        if (!n->key) { free(n); pthread_mutex_unlock(&rl->lock); return true; }  /* fail open */
        n->tokens = (double)rl->limit;
        n->last = now;
        n->next = rl->buckets[b]; rl->buckets[b] = n; rl->count++;
    } else {                                      /* refill by elapsed time */
        double refill = (double)(now - n->last) * rl->rate;
        if (refill > 0) {
            n->tokens += refill;
            if (n->tokens > (double)rl->limit) n->tokens = (double)rl->limit;
            n->last = now;
        }
    }

    allow = n->tokens >= 1.0;
    if (allow) n->tokens -= 1.0;
    pthread_mutex_unlock(&rl->lock);
    return allow;
}

long cel_ratelimit_size(cel_ratelimit_t *rl) {
    if (!rl) return 0;
    pthread_mutex_lock(&rl->lock);
    long n = rl->count;
    pthread_mutex_unlock(&rl->lock);
    return n;
}

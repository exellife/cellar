/* cellar — token-bucket rate limiter unit test (no DB). */
#include "rate_limit.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;
static void chk(const char *label, int cond) {
    printf("  %-4s %s\n", cond ? "ok" : "FAIL", label);
    if (!cond) failures++;
}

int main(void) {
    printf("rate limiter\n");

    /* ---- burst of `limit`, then deny ---- */
    cel_ratelimit_t *rl = cel_ratelimit_create(3, 60);
    chk("created", rl != NULL);
    chk("1st allowed", cel_ratelimit_allow(rl, "1.2.3.4"));
    chk("2nd allowed", cel_ratelimit_allow(rl, "1.2.3.4"));
    chk("3rd allowed", cel_ratelimit_allow(rl, "1.2.3.4"));
    chk("4th denied", !cel_ratelimit_allow(rl, "1.2.3.4"));
    chk("5th denied", !cel_ratelimit_allow(rl, "1.2.3.4"));

    /* ---- a different key has its own bucket ---- */
    chk("other key allowed", cel_ratelimit_allow(rl, "9.9.9.9"));

    /* ---- empty / NULL key always allowed ---- */
    chk("empty key allowed", cel_ratelimit_allow(rl, ""));
    chk("null key allowed", cel_ratelimit_allow(rl, NULL));
    cel_ratelimit_destroy(rl);

    /* ---- disabled: create returns NULL, a NULL limiter always allows ---- */
    cel_ratelimit_t *off = cel_ratelimit_create(0, 60);
    chk("disabled -> NULL limiter", off == NULL);
    int all = 1;
    for (int i = 0; i < 100; i++) all &= cel_ratelimit_allow(off, "x");
    chk("disabled -> always allow", all);

    /* ---- two independent limiters don't share buckets ---- */
    cel_ratelimit_t *a = cel_ratelimit_create(1, 60);
    cel_ratelimit_t *b = cel_ratelimit_create(1, 60);
    chk("limiter A: 1 ok",  cel_ratelimit_allow(a, "same-key"));
    chk("limiter A: 2 deny", !cel_ratelimit_allow(a, "same-key"));
    chk("limiter B independent", cel_ratelimit_allow(b, "same-key"));   /* B's bucket is separate */
    cel_ratelimit_destroy(a); cel_ratelimit_destroy(b);

    /* ---- refill over time: 2 per 1s ---- */
    cel_ratelimit_t *rf = cel_ratelimit_create(2, 1);
    chk("refill: 1 ok", cel_ratelimit_allow(rf, "k"));
    chk("refill: 2 ok", cel_ratelimit_allow(rf, "k"));
    chk("refill: 3 denied", !cel_ratelimit_allow(rf, "k"));
    sleep(2);                                   /* > window: bucket refills */
    chk("refill: allowed again", cel_ratelimit_allow(rf, "k"));
    cel_ratelimit_destroy(rf);

    /* ---- long keys (> the old 64-byte inline buffer) must still throttle and
     *      stay distinct. Regression for the truncation bug (audit #8): the mail
     *      limiter keys on a canonical recipient up to ~339 bytes; a truncated
     *      stored key never matched the full incoming key, so an over-long key
     *      got a fresh full bucket every call and was never denied. ---- */
    cel_ratelimit_t *lk = cel_ratelimit_create(2, 60);
    char k1[300], k2[300];
    memset(k1, 'a', sizeof k1 - 1); k1[sizeof k1 - 1] = '\0';
    memcpy(k2, k1, sizeof k2);
    k2[sizeof k2 - 2] = 'b';   /* differs only at the last byte — far past 64 */
    chk("long key: 1 ok",  cel_ratelimit_allow(lk, k1));
    chk("long key: 2 ok",  cel_ratelimit_allow(lk, k1));
    chk("long key: 3 denied (was allowed under truncation bug)", !cel_ratelimit_allow(lk, k1));
    chk("long key differing past byte 64 -> separate bucket", cel_ratelimit_allow(lk, k2));
    chk("long key k2: 2 ok",     cel_ratelimit_allow(lk, k2));
    chk("long key k2: 3 denied", !cel_ratelimit_allow(lk, k2));
    cel_ratelimit_destroy(lk);

    /* ---- memory stays bounded under a flood of one-shot keys (review follow-up):
     * keys used once sit at limit-1 and were never swept, so the cap did nothing ---- */
    {
        cel_ratelimit_t *fl = cel_ratelimit_create(3, 60);
        chk("flood: a tracked key is throttled", cel_ratelimit_allow(fl, "victim") &&
            cel_ratelimit_allow(fl, "victim") && cel_ratelimit_allow(fl, "victim") &&
            !cel_ratelimit_allow(fl, "victim"));
        char k[64];
        for (int i = 0; i < 250000; i++) { snprintf(k, sizeof k, "acct:x|u%d@x", i); cel_ratelimit_allow(fl, k); }
        long n = cel_ratelimit_size(fl);
        chk("flood: size capped at 100000", n <= 100000);
        chk("flood: the throttled key keeps its bucket", !cel_ratelimit_allow(fl, "victim"));
        /* new keys arriving at the cap are still TRACKED (not waved through) */
        chk("flood: a new key at the cap is limited too",
            cel_ratelimit_allow(fl, "newcomer") && cel_ratelimit_allow(fl, "newcomer") &&
            cel_ratelimit_allow(fl, "newcomer") && !cel_ratelimit_allow(fl, "newcomer"));
        cel_ratelimit_destroy(fl);

        /* idle one-shot keys are reclaimed once their window has refilled them */
        cel_ratelimit_t *sw = cel_ratelimit_create(3, 1);
        for (int i = 0; i < 100000; i++) { snprintf(k, sizeof k, "k%d", i); cel_ratelimit_allow(sw, k); }
        sleep(2);
        cel_ratelimit_allow(sw, "fresh");          /* full -> sweep reclaims the idle ones */
        chk("idle one-shot keys swept", cel_ratelimit_size(sw) < 1000);
        cel_ratelimit_destroy(sw);
    }

    printf(failures ? "\nFAILED (%d)\n" : "\nALL PASS\n", failures);
    return failures ? 1 : 0;
}

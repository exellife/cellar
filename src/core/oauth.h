/* ============================================================================
 * cellar — OIDC sign-in (Google / Apple / generic), the verify half.
 *
 * "Option B" (PLAN §7e): the client obtains an ID token from the provider and
 * POSTs it here; cellar verifies the token's RS256 signature against the
 * provider's published JWKS (fetched + cached via libcurl), checks iss/aud/exp,
 * and returns the verified subject + email. The DB half (find-or-link an identity
 * and mint a session) is cel_auth_oauth_login in auth.c. We never run the
 * interactive OAuth redirect/code dance — only token verification.
 * ============================================================================ */
#ifndef CEL_OAUTH_H
#define CEL_OAUTH_H

#include <stdbool.h>
#include <stddef.h>

/* Verified claims from an OIDC ID token. */
typedef struct {
    char sub[256];        /* the provider's stable subject id (-> identity provider_uid) */
    char email[256];      /* may be empty */
    bool email_verified;
} cel_oauth_claims_t;

/* Configure providers from the environment: CEL_OAUTH_PROVIDERS=name[,name...] and
 * per-provider CEL_OAUTH_<NAME>_CLIENT_ID (audience), _ISSUER, _JWKS. "google" and
 * "apple" supply built-in issuer + JWKS, so only the client id is required. Call
 * once at startup (after curl_global_init). */
void cel_oauth_init(void);
void cel_oauth_cleanup(void);

/* True if at least one provider is configured. */
bool cel_oauth_enabled(void);

/* Verify an ID token for `provider`: RS256 signature (>= 2048-bit key) against the
 * provider's JWKS, plus iss / aud / azp / exp / iat. `expected_audience` is the
 * client id, or a comma list of client ids (one product's web/iOS/Android
 * clients), that the token's `aud` must contain one of; `azp`, when present,
 * must also be in the list. Pass a per-app list (from the bundle's `_oauth`) to
 * override, or NULL to use the provider's process-wide CEL_OAUTH_<NAME>_CLIENT_ID
 * (also a comma list). If neither is set, verification fails closed. If
 * `expected_nonce` is non-NULL and non-empty, the token's nonce claim must match
 * it (front-channel replay defense; pass NULL to skip). Fills `out` and returns 0
 * on success; -1 on any failure, with a short reason in `errbuf` (log it, don't
 * return it — see L-2). */
int cel_oauth_verify(const char *provider, const char *id_token,
                     const char *expected_audience, const char *expected_nonce,
                     cel_oauth_claims_t *out, char *errbuf, size_t errlen);

/* True iff `provider` may auto-link a federated identity to an existing local
 * account with this `email` — i.e. the email's domain is in the provider's
 * CEL_OAUTH_<NAME>_TRUSTED_DOMAINS allow-list. Fails closed (no allow-list =>
 * never link). Prevents cross-provider account takeover by email (H-3). */
bool cel_oauth_email_link_allowed(const char *provider, const char *email);

/* True iff `provider`'s email_verified=true may mark a freshly provisioned account
 * verified (G3): google and apple by default; others opt in with
 * CEL_OAUTH_<NAME>_EMAIL_AUTHORITY=1. */
bool cel_oauth_email_authority(const char *provider);

#endif /* CEL_OAUTH_H */

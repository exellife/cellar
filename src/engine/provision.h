/* ============================================================================
 * cellar — automated provisioning (`cellar create-app`).
 *
 * One idempotent step from "a sign-up row" to "a live app": validate the host,
 * build the bundle in a staging dir (code from a template, copied or symlinked),
 * create data.db, apply the auth schema + the bundle's migrations, seed the owner
 * as admin, run the bundle's on_provision(args, who) hook once, then rename the
 * finished dir into place and register it in the control DB (when configured).
 *
 * Any failure deletes the staging dir: the server never sees a half-built app.
 * A finished app carries a `.provisioned` marker; re-running for it returns
 * created=false (and repairs a missing registration). A bundle dir WITHOUT the
 * marker (hand-made, or `cellar provision`) is refused, never touched.
 * Provisioners are serialized by a lock file in the apps dir.
 * ============================================================================ */
#ifndef CEL_PROVISION_H
#define CEL_PROVISION_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *apps_dir;        /* CEL_APPS_DIR (required) */
    const char *host;            /* the new app's host, validated strictly */
    const char *admin_email;     /* the owner, seeded as role admin (required) */
    const char *admin_password;  /* NULL: no password identity (owner claims later) */
    bool        email_verified;  /* the provisioner already proved the owner's email */
    const char *template_dir;    /* NULL: starter hooks.lua + public/ */
    bool        link;            /* symlink the template's code instead of copying */
    const char *seed_json;       /* args for on_provision (NULL → {}) */
    const char *control_db;      /* CEL_CONTROL_DB, or NULL */
    const char *domain;          /* CEL_PROVISION_DOMAIN: host must be <label>.<domain> */
    bool        any_domain;      /* no domain: accept any valid host (explicit opt-out) */
    const char *reserved_extra;  /* CEL_PROVISION_RESERVED: extra reserved labels (CSV) */
    bool        login_code;      /* also mint a one-time sign-in code for the owner */
    int         login_code_ttl;  /* seconds (<= 0: default) */
} cel_provision_opts_t;

enum {
    CEL_PROV_OK        = 0,
    CEL_PROV_ERROR     = 1,   /* anything else (I/O, db, migration, hook) */
    CEL_PROV_BAD_HOST  = 3,   /* invalid or reserved host */
    CEL_PROV_CONFLICT  = 4,   /* a bundle dir exists that create-app didn't make */
};

typedef struct {
    bool created;              /* false: it already existed (idempotent re-run) */
    char admin_id[37];         /* set when created */
    char login_code[65];       /* set with opts.login_code */
    int  login_code_ttl;       /* its lifetime in seconds */
    char message[256];         /* the reason, on failure */
} cel_provision_result_t;

/* Validate a host for provisioning (stricter than routing): lowercase DNS labels
 * (1-63 chars, [a-z0-9-], no leading/trailing '-'), <= 253 chars, no port; under
 * `domain` (when set) exactly one label more; the first label not reserved.
 * Returns 0, or CEL_PROV_BAD_HOST with the reason in msg. */
int cel_provision_check_host(const char *host, const char *domain, const char *reserved_extra,
                             char *msg, size_t msglen);

/* Run the whole pipeline. Returns a CEL_PROV_* code; *out has details. */
int cel_provision_create(const cel_provision_opts_t *o, cel_provision_result_t *out);

/* Mint a one-time sign-in code for `email` in the existing app `host` (opens its
 * data.db directly; works while the server runs). An unverified account needs
 * `verified` (the caller vouches; it is then marked verified). Returns CEL_PROV_OK,
 * BAD_HOST, CEL_PROV_CONFLICT (no such app / active user, ambiguous or unverified
 * email), or ERROR. */
int cel_provision_login_code(const char *apps_dir, const char *host, const char *email, int ttl,
                             bool verified, char *out_code, size_t n, char *msg, size_t msglen);

#endif /* CEL_PROVISION_H */

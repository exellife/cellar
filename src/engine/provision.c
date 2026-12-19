#define _GNU_SOURCE
#include "provision.h"
#include "cel_apps.h"
#include "cel_control.h"
#include "cel_hooks.h"
#include "cel_hook_state.h"
#include "core/app_db.h"
#include "core/auth.h"
#include "core/auth_schema.h"
#include "core/migrate.h"
#include "logger.h"

#include <cjson/cJSON.h>
#include <sqlite3.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MARKER ".provisioned"

/* Labels nobody may sign up as: infrastructure names and ones a phishing page would
 * want. CEL_PROVISION_RESERVED adds more. */
static const char *const RESERVED[] = {
    "www", "api", "app", "apps", "admin", "administrator", "root", "platform", "system",
    "auth", "login", "signin", "signup", "register", "account", "accounts", "billing",
    "pay", "payment", "payments", "dashboard", "console", "control", "mail", "email",
    "smtp", "imap", "pop", "mx", "ns", "ns1", "ns2", "dns", "ftp", "sftp", "ssh", "vpn",
    "static", "assets", "cdn", "media", "img", "files", "status", "health", "metrics",
    "help", "support", "docs", "blog", "news", "dev", "staging", "test", "demo",
    "localhost", "internal", "security", "abuse", "postmaster", "hostmaster", "webmaster",
    NULL
};

static void set_msg(char *msg, size_t n, const char *fmt, const char *a) {
    if (msg && n) snprintf(msg, n, fmt, a ? a : "");
}

static bool in_csv(const char *csv, const char *word) {
    if (!csv || !*csv) return false;
    size_t wl = strlen(word);
    for (const char *p = csv; *p; ) {
        while (*p == ' ' || *p == ',') p++;
        const char *e = p;
        while (*e && *e != ',') e++;
        const char *t = e;
        while (t > p && t[-1] == ' ') t--;
        if ((size_t)(t - p) == wl && !strncasecmp(p, word, wl)) return true;
        p = e;
    }
    return false;
}

int cel_provision_check_host(const char *host, const char *domain, const char *reserved_extra,
                             char *msg, size_t msglen) {
    if (!host || !*host) { set_msg(msg, msglen, "host required%s", NULL); return CEL_PROV_BAD_HOST; }
    size_t n = strlen(host);
    if (n > 253) { set_msg(msg, msglen, "host too long%s", NULL); return CEL_PROV_BAD_HOST; }
    /* labels: [a-z0-9-]{1,63}, no leading/trailing '-' (uppercase, ':port', '_' refused
     * outright rather than normalized: the caller must pass the canonical name) */
    size_t lab = 0;
    for (size_t i = 0; i <= n; i++) {
        char ch = host[i];
        if (ch == '.' || ch == '\0') {
            if (lab == 0 || lab > 63 || host[i - 1] == '-') {
                set_msg(msg, msglen, "invalid host '%s' (each label 1-63 of a-z 0-9 -, no leading/trailing -)", host);
                return CEL_PROV_BAD_HOST;
            }
            lab = 0;
            continue;
        }
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-') ||
            (ch == '-' && lab == 0)) {
            set_msg(msg, msglen, "invalid host '%s' (lowercase a-z 0-9 - and . only)", host);
            return CEL_PROV_BAD_HOST;
        }
        lab++;
    }

    const char *dot = strchr(host, '.');
    size_t first = dot ? (size_t)(dot - host) : n;
    if (domain && *domain) {
        size_t dl = strlen(domain);
        if (!dot || strcmp(dot + 1, domain) != 0 || n != first + 1 + dl) {
            char d[300]; snprintf(d, sizeof d, "host must be <name>.%s", domain);
            set_msg(msg, msglen, "%s", d);
            return CEL_PROV_BAD_HOST;
        }
    }
    char label[64];
    snprintf(label, sizeof label, "%.*s", (int)first, host);
    if (!strncmp(label, "xn--", 4)) {   /* punycode: look-alikes of real names */
        set_msg(msg, msglen, "'%s': internationalized (xn--) names are not accepted", label);
        return CEL_PROV_BAD_HOST;
    }
    bool reserved = in_csv(reserved_extra, label);
    for (int i = 0; !reserved && RESERVED[i]; i++) reserved = !strcmp(RESERVED[i], label);
    if (reserved) { set_msg(msg, msglen, "'%s' is a reserved name", label); return CEL_PROV_BAD_HOST; }
    return CEL_PROV_OK;
}

/* ---- filesystem helpers --------------------------------------------------- */

static int rm_entry(const char *path, const struct stat *st, int flag, struct FTW *f) {
    (void)st; (void)f;
    return (flag == FTW_DP ? rmdir(path) : unlink(path)) == 0 || errno == ENOENT ? 0 : -1;
}
/* rm -rf without following symlinks (FTW_PHYS): a --link bundle's shared code is safe. */
static void rm_tree(const char *path) {
    if (path && *path) nftw(path, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static int run_cp(const char *src, const char *dst) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        execlp("cp", "cp", "-R", "-P", "--", src, dst, (char *)NULL);
        _exit(127);
    }
    int st;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int write_file(const char *path, const char *content) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return -1;
    size_t n = strlen(content);
    int rc = write(fd, content, n) == (ssize_t)n ? 0 : -1;
    if (close(fd) != 0) rc = -1;
    return rc;
}

static const char *STARTER_HOOKS =
    "-- hooks.lua — this app's behavior (the cellar hook contract).\n"
    "-- on_provision(args, who) runs once, when `cellar create-app` creates the app.\n"
    "-- function on_provision(args, who) end\n";
static const char *STARTER_INDEX =
    "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\"><title>cellar app</title></head>\n"
    "<body><h1>It works.</h1></body></html>\n";

/* The bundle's code from the template: each of these that exists is copied (or, with
 * link, symlinked to its absolute path, so N apps share one release). data.db and
 * dot-files are never taken from a template. */
static const char *const CODE[] = { "hooks.lua", "policies.json", "public", "migrations", NULL };

static int place_code(const cel_provision_opts_t *o, const char *dir, char *msg, size_t ml) {
    if (!o->template_dir) {
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s/hooks.lua", dir);
        if (write_file(p, STARTER_HOOKS) != 0) goto io;
        snprintf(p, sizeof p, "%s/public", dir);
        if (mkdir(p, 0755) != 0) goto io;
        snprintf(p, sizeof p, "%s/public/index.html", dir);
        if (write_file(p, STARTER_INDEX) != 0) goto io;
        return 0;
    }
    char troot[PATH_MAX];
    if (!realpath(o->template_dir, troot)) {
        set_msg(msg, ml, "template '%s' not found", o->template_dir);
        return -1;
    }
    int placed = 0;
    for (int i = 0; CODE[i]; i++) {
        char src[PATH_MAX], dst[PATH_MAX];
        snprintf(src, sizeof src, "%s/%s", troot, CODE[i]);
        snprintf(dst, sizeof dst, "%s/%s", dir, CODE[i]);
        struct stat st;
        if (stat(src, &st) != 0) continue;
        /* a top-level link in the release (hooks.lua -> src/hooks.lua) is resolved:
         * copying the link itself would leave it dangling in the new bundle */
        char real[PATH_MAX];
        if (!realpath(src, real)) { set_msg(msg, ml, "could not resolve template file '%s'", CODE[i]); return -1; }
        if (o->link ? symlink(real, dst) != 0 : run_cp(real, dst) != 0) {
            set_msg(msg, ml, "could not place template file '%s'", CODE[i]);
            return -1;
        }
        placed++;
    }
    if (!placed) { set_msg(msg, ml, "template '%s' has no hooks.lua, policies.json, public/ or migrations/", troot); return -1; }
    return 0;
io:
    set_msg(msg, ml, "could not write the starter bundle: %s", strerror(errno));
    return -1;
}

/* ---- control registry ------------------------------------------------------ */

/* Before the rename: make sure the host has a registry row, as 'provisioning' (not
 * served) when it's new. This also proves the control DB is writable while a
 * failure can still discard everything. */
static int registry_reserve(const char *control_db, const char *host) {
    if (!control_db || !*control_db) return 0;
    if (cel_control_open(control_db) != 0) return -1;
    int rc = cel_control_register_status(host, "provisioning");
    cel_control_close();
    return rc == 0 ? 0 : -1;
}

/* After the rename: 'provisioning' -> 'active'. Leaves any other status alone (a
 * re-run never un-suspends an app). */
static int registry_activate(const char *control_db, const char *host) {
    if (!control_db || !*control_db) return 0;
    if (cel_control_open(control_db) != 0) return -1;
    int rc = cel_control_register_status(host, "active");   /* a row lost meanwhile: re-add */
    if (rc == 0) rc = cel_control_transition(host, "provisioning", "active") < 0 ? -1 : 0;
    cel_control_close();
    return rc;
}

/* The marker of a finished bundle: who owns it (the idempotency key) and where its
 * code came from (export follows a linked public/ only into that release). */
static cJSON *read_marker(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 65536) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char buf[65537];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    return cJSON_Parse(buf);
}

/* Mint in an open bundle db at `db_path` (caller holds app_db_global_init). */
static int mint_in(const char *db_path, const char *user_id, const char *email, int ttl,
                   int flags, char *out, size_t n, char *msg, size_t ml) {
    app_db_t *db = app_db_get(db_path);
    if (!db) { set_msg(msg, ml, "could not open %s", db_path); return CEL_PROV_ERROR; }
    sqlite3 *c = app_db_conn_acquire(db);
    if (c) { cel_auth_schema_apply(c); app_db_conn_release(db, c); }   /* pre-v8 bundles */
    app_db_set_current(db);
    int rc = cel_auth_mint_login_code(user_id, email, ttl, flags, out, n);
    app_db_set_current(NULL);
    const char *who = email ? email : user_id;
    switch (rc) {
    case CEL_AUTH_OK:         return CEL_PROV_OK;
    case CEL_AUTH_INVALID:    set_msg(msg, ml, "no active user '%s' in this app", who); return CEL_PROV_CONFLICT;
    case CEL_AUTH_CONFLICT:   set_msg(msg, ml, "'%s' matches more than one account (case variants) — use the exact address", who); return CEL_PROV_CONFLICT;
    case CEL_AUTH_UNVERIFIED: set_msg(msg, ml, "'%s' has not verified the email — pass --verified if you have", who); return CEL_PROV_CONFLICT;
    default:                  set_msg(msg, ml, "could not mint a sign-in code%s", NULL); return CEL_PROV_ERROR;
    }
}

int cel_provision_login_code(const char *apps_dir, const char *host, const char *email, int ttl,
                             bool verified, char *out_code, size_t n, char *msg, size_t msglen) {
    if (!apps_dir || !*apps_dir) { set_msg(msg, msglen, "CEL_APPS_DIR is required%s", NULL); return CEL_PROV_ERROR; }
    char h[256];
    if (cel_apps_norm_host(host, h, sizeof h) != 0 || strcmp(h, host) != 0) {
        set_msg(msg, msglen, "invalid host '%s'", host);
        return CEL_PROV_BAD_HOST;
    }
    char db_path[PATH_MAX];
    snprintf(db_path, sizeof db_path, "%s/%s/data.db", apps_dir, host);
    struct stat st;
    if (lstat(db_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        set_msg(msg, msglen, "no app '%s'", host);
        return CEL_PROV_CONFLICT;
    }
    app_db_global_init();
    int rc = mint_in(db_path, NULL, email, ttl, verified ? CEL_LOGIN_CODE_ASSERT_VERIFIED : 0,
                     out_code, n, msg, msglen);
    app_db_global_shutdown();
    return rc;
}

/* ---- the pipeline ------------------------------------------------------------ */

/* Build everything inside `stage_parent/host`. Returns 0 or -1 + msg. */
static int build(const cel_provision_opts_t *o, const cJSON *seed, const char *stage_parent,
                 const char *dir, cel_provision_result_t *out) {
    char *msg = out->message; size_t ml = sizeof out->message;
    if (place_code(o, dir, msg, ml) != 0) return -1;

    /* data.db: auth schema + the bundle's migrations, BEFORE the app is opened (the
     * catalog is built from the schema at open). */
    char db_path[PATH_MAX], mig[PATH_MAX];
    snprintf(db_path, sizeof db_path, "%s/data.db", dir);
    snprintf(mig, sizeof mig, "%s/migrations", dir);
    app_db_t *db = app_db_get(db_path);
    if (!db) { set_msg(msg, ml, "could not create %s", db_path); return -1; }
    sqlite3 *c = app_db_conn_acquire(db);
    if (!c) { set_msg(msg, ml, "no connection%s", NULL); return -1; }
    cel_auth_schema_apply(c);
    cel_migrate_result_t mr;
    int mrc = cel_migrate_run(c, mig, &mr);
    app_db_conn_release(db, c);
    if (mrc != 0) { set_msg(msg, ml, "migration failed: %s", mr.err); return -1; }

    app_db_set_current(db);
    int src = cel_auth_seed_user_ex(o->admin_email, o->admin_password, "admin",
                                    o->email_verified, out->admin_id, sizeof out->admin_id);
    app_db_set_current(NULL);
    if (src != 0) { set_msg(msg, ml, "could not create the admin '%s'", o->admin_email); return -1; }
    if (o->login_code) {
        if (mint_in(db_path, out->admin_id, NULL, o->login_code_ttl, CEL_LOGIN_CODE_OWN_ACCOUNT,
                    out->login_code, sizeof out->login_code, msg, ml) != CEL_PROV_OK) return -1;
    }

    /* Open it exactly as the server would (catalog, policy, hooks): a bundle the
     * server would refuse (e.g. a policies.json that won't load) fails here. */
    cel_apps_init(stage_parent, NULL);
    cel_app_t *app = cel_apps_resolve(o->host);
    if (!app) { set_msg(msg, ml, "the new bundle does not open (see the log: policies.json?)%s", NULL); return -1; }

    int rc = 0;
    cel_apps_enter(app);
    cel_lua_t *L = cel_hook_app_state(cel_apps_current_hooks());
    if (L) {
        cJSON *args = seed ? cJSON_Duplicate(seed, 1) : cJSON_CreateObject();
        cJSON *who = cJSON_CreateObject();
        cJSON_AddBoolToObject(who, "authenticated", 1);
        cJSON_AddStringToObject(who, "user_id", out->admin_id);
        cJSON_AddStringToObject(who, "role", "admin");
        cJSON_AddBoolToObject(who, "provisioning", 1);
        sqlite3 *hc = app_db_conn_acquire(app->db);
        cel_hooks_set_db(hc);
        char err[200];
        if (!args || cel_hooks_on_provision(L, (const cel_val_t *)args, (const cel_val_t *)who,
                                            err, sizeof err) != 0) {
            set_msg(msg, ml, "on_provision failed: %s", args ? err : "out of memory");
            rc = -1;
        }
        hc = cel_hooks_get_db();
        cel_hooks_set_db(NULL);
        if (hc) app_db_conn_release(app->db, hc);
        cJSON_Delete(who);
        cJSON_Delete(args);
    } else if (seed) {
        /* a seed with nothing to run it would be silently dropped */
        char hp[PATH_MAX]; snprintf(hp, sizeof hp, "%s/hooks.lua", dir);
        struct stat st;
        set_msg(msg, ml, stat(hp, &st) == 0 ? "hooks.lua failed to load (see the log)%s"
                                            : "--seed given but the bundle has no hooks.lua to run on_provision%s", NULL);
        rc = -1;
    }
    cel_apps_leave();
    return rc;
}

int cel_provision_create(const cel_provision_opts_t *o, cel_provision_result_t *out) {
    memset(out, 0, sizeof *out);
    if (o && o->login_code) {
        int t = o->login_code_ttl <= 0 ? CEL_LOGIN_CODE_TTL : o->login_code_ttl;
        out->login_code_ttl = t > CEL_LOGIN_CODE_TTL_MAX ? CEL_LOGIN_CODE_TTL_MAX : t;
    }
    char *msg = out->message; size_t ml = sizeof out->message;
    if (!o || !o->apps_dir || !*o->apps_dir) { set_msg(msg, ml, "CEL_APPS_DIR is required%s", NULL); return CEL_PROV_ERROR; }
    if (!o->admin_email || !strchr(o->admin_email, '@')) { set_msg(msg, ml, "an admin email is required%s", NULL); return CEL_PROV_ERROR; }
    if ((!o->domain || !*o->domain) && !o->any_domain) {
        /* without a domain any valid name passes (paypal.com, a bare apex): opt in */
        set_msg(msg, ml, "set CEL_PROVISION_DOMAIN (or pass --any-domain)%s", NULL);
        return CEL_PROV_ERROR;
    }
    int hrc = cel_provision_check_host(o->host, o->domain, o->reserved_extra, msg, ml);
    if (hrc != CEL_PROV_OK) return hrc;

    mkdir(o->apps_dir, 0755);
    char lockp[PATH_MAX];
    snprintf(lockp, sizeof lockp, "%s/.provision.lock", o->apps_dir);
    int lfd = open(lockp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lfd < 0 || flock(lfd, LOCK_EX) != 0) {
        set_msg(msg, ml, "could not lock %s", lockp);
        if (lfd >= 0) close(lfd);
        return CEL_PROV_ERROR;
    }

    int rc = CEL_PROV_ERROR;
    cJSON *seed = NULL;
    char final[PATH_MAX], marker[PATH_MAX], stage_parent[PATH_MAX] = {0}, stage[PATH_MAX];
    char stage_root[PATH_MAX];
    snprintf(final, sizeof final, "%s/%s", o->apps_dir, o->host);
    snprintf(marker, sizeof marker, "%s/" MARKER, final);
    snprintf(stage_root, sizeof stage_root, "%s/.staging", o->apps_dir);

    /* We hold the lock, so nothing under .staging is in use: anything there is a
     * crashed run's leftover (a full data.db, maybe a password hash). Clear it. */
    rm_tree(stage_root);

    struct stat st;
    if (lstat(final, &st) == 0) {
        cJSON *m = S_ISDIR(st.st_mode) ? read_marker(marker) : NULL;
        const cJSON *me = m ? cJSON_GetObjectItemCaseSensitive(m, "admin_email") : NULL;
        const cJSON *mi = m ? cJSON_GetObjectItemCaseSensitive(m, "admin_id") : NULL;
        if (!m) {
            set_msg(msg, ml, "'%s' already exists and was not made by create-app — refusing to touch it", o->host);
            rc = CEL_PROV_CONFLICT;
        } else if (!cJSON_IsString(me) || strcasecmp(me->valuestring, o->admin_email) != 0) {
            /* the same name for another owner is a taken name, not a retry */
            set_msg(msg, ml, "'%s' is taken (it belongs to another owner)", o->host);
            rc = CEL_PROV_CONFLICT;
        } else if (registry_activate(o->control_db, o->host) != 0) {
            /* idempotent re-run (also finishes a run that stopped before activating) */
            set_msg(msg, ml, "could not register in the control DB — re-run to retry%s", NULL);
        } else {
            out->created = false;
            if (cJSON_IsString(mi)) snprintf(out->admin_id, sizeof out->admin_id, "%s", mi->valuestring);
            rc = CEL_PROV_OK;
            if (o->login_code) {   /* a retry that lost the first answer needs a new code */
                /* for the account this marker says create-app made (not whoever holds
                 * the address now); a failure is an error, never "name taken" (4) */
                char db_path[PATH_MAX];
                snprintf(db_path, sizeof db_path, "%s/data.db", final);
                if (!out->admin_id[0]) { set_msg(msg, ml, "the marker has no admin_id%s", NULL); rc = CEL_PROV_ERROR; }
                else {
                    app_db_global_init();
                    if (mint_in(db_path, out->admin_id, NULL, o->login_code_ttl, CEL_LOGIN_CODE_OWN_ACCOUNT,
                                out->login_code, sizeof out->login_code, msg, ml) != CEL_PROV_OK)
                        rc = CEL_PROV_ERROR;
                    app_db_global_shutdown();
                }
            }
        }
        cJSON_Delete(m);
        goto done;
    }

    /* the seed is checked before any work, whatever the bundle turns out to hold */
    if (o->seed_json && !(seed = cJSON_Parse(o->seed_json))) {
        set_msg(msg, ml, "the seed is not valid JSON%s", NULL);
        goto done;
    }

    /* Staging: <apps_dir>/.staging/<pid>/<host>. A leading '.' is never a routable
     * host, and the same filesystem makes the final rename atomic. */
    snprintf(stage_parent, sizeof stage_parent, "%s/%d", stage_root, (int)getpid());
    snprintf(stage, sizeof stage, "%s/%s", stage_parent, o->host);
    if (mkdir(stage_root, 0700) != 0 || mkdir(stage_parent, 0700) != 0 || mkdir(stage, 0755) != 0) {
        set_msg(msg, ml, "could not create the staging dir: %s", strerror(errno));
        goto done;
    }

    app_db_global_init();
    int brc = build(o, seed, stage_parent, stage, out);
    cel_apps_shutdown();          /* closes the app's db handles + hook states */
    cel_hook_state_thread_cleanup();
    app_db_global_shutdown();
    if (brc != 0) goto done;

    char mk[PATH_MAX], troot[PATH_MAX];
    snprintf(mk, sizeof mk, "%s/" MARKER, stage);
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "host", o->host);
    cJSON_AddStringToObject(m, "admin_email", o->admin_email);
    cJSON_AddStringToObject(m, "admin_id", out->admin_id);
    cJSON_AddNumberToObject(m, "created_at", (double)time(NULL));
    if (o->template_dir && realpath(o->template_dir, troot)) cJSON_AddStringToObject(m, "template", troot);
    else                                                     cJSON_AddNullToObject(m, "template");
    cJSON_AddBoolToObject(m, "linked", o->link);
    char *body = cJSON_Print(m);
    cJSON_Delete(m);
    int wrc = body ? write_file(mk, body) : -1;
    free(body);
    if (wrc != 0) { set_msg(msg, ml, "could not write the marker%s", NULL); goto done; }

    /* Reserve the registry row (not served yet) BEFORE the rename: a control DB we
     * can't write fails here, while everything can still be discarded. */
    if (registry_reserve(o->control_db, o->host) != 0) {
        set_msg(msg, ml, "could not write the control DB%s", NULL);
        goto done;
    }
    /* NOREPLACE: rename(2) would silently replace an EMPTY dir someone just made
     * (e.g. a concurrent `cellar import` between mkdir and extract). */
    if (renameat2(AT_FDCWD, stage, AT_FDCWD, final, RENAME_NOREPLACE) != 0) {
        if (errno == EEXIST) {
            set_msg(msg, ml, "'%s' appeared while provisioning — refusing to touch it", o->host);
            rc = CEL_PROV_CONFLICT;
        } else {
            set_msg(msg, ml, "could not move the app into place: %s", strerror(errno));
        }
        goto done;
    }
    /* Served only from here on (with a control DB). If this fails the app is on
     * disk but not served; a re-run with the same owner finishes it. */
    if (registry_activate(o->control_db, o->host) != 0) {
        set_msg(msg, ml, "created but not yet activated in the control DB — re-run to finish%s", NULL);
        goto done;
    }
    out->created = true;
    rc = CEL_PROV_OK;
    LOG_INFO("create-app: '%s' created (admin %s)", o->host, o->admin_email);

done:
    if (stage_parent[0]) rm_tree(stage_parent);   /* empty after a successful rename */
    cJSON_Delete(seed);
    flock(lfd, LOCK_UN);
    close(lfd);
    return rc;
}

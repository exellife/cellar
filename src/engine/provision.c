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
        if (o->link ? symlink(src, dst) != 0 : run_cp(src, dst) != 0) {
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

static int ensure_registered(const char *control_db, const char *host) {
    if (!control_db || !*control_db) return 0;
    if (cel_control_open(control_db) != 0) return -1;
    int rc = cel_control_register(host);
    cel_control_close();
    return rc == 0 ? 0 : -1;
}

/* ---- the pipeline ------------------------------------------------------------ */

/* Build everything inside `stage_parent/host`. Returns 0 or -1 + msg. */
static int build(const cel_provision_opts_t *o, const char *stage_parent, const char *dir,
                 cel_provision_result_t *out) {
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

    /* Open it exactly as the server would (catalog, policy, hooks): a bundle the
     * server would refuse (e.g. a policies.json that won't load) fails here. */
    cel_apps_init(stage_parent, NULL);
    cel_app_t *app = cel_apps_resolve(o->host);
    if (!app) { set_msg(msg, ml, "the new bundle does not open (see the log: policies.json?)%s", NULL); return -1; }

    int rc = 0;
    cel_apps_enter(app);
    cel_lua_t *L = cel_hook_app_state(cel_apps_current_hooks());
    if (L) {
        cJSON *args = o->seed_json ? cJSON_Parse(o->seed_json) : cJSON_CreateObject();
        if (!args) { set_msg(msg, ml, "seed is not valid JSON%s", NULL); rc = -1; }
        else {
            cJSON *who = cJSON_CreateObject();
            cJSON_AddBoolToObject(who, "authenticated", 1);
            cJSON_AddStringToObject(who, "user_id", out->admin_id);
            cJSON_AddStringToObject(who, "role", "admin");
            cJSON_AddBoolToObject(who, "provisioning", 1);
            sqlite3 *hc = app_db_conn_acquire(app->db);
            cel_hooks_set_db(hc);
            char err[200];
            if (cel_hooks_on_provision(L, (const cel_val_t *)args, (const cel_val_t *)who,
                                       err, sizeof err) != 0) {
                set_msg(msg, ml, "on_provision failed: %s", err);
                rc = -1;
            }
            hc = cel_hooks_get_db();
            cel_hooks_set_db(NULL);
            if (hc) app_db_conn_release(app->db, hc);
            cJSON_Delete(who);
            cJSON_Delete(args);
        }
    } else if (o->seed_json) {
        /* a seed with nothing to run it would be silently dropped */
        char hp[PATH_MAX]; snprintf(hp, sizeof hp, "%s/hooks.lua", dir);
        struct stat st;
        if (stat(hp, &st) == 0) { set_msg(msg, ml, "hooks.lua failed to load (see the log)%s", NULL); rc = -1; }
    }
    cel_apps_leave();
    return rc;
}

int cel_provision_create(const cel_provision_opts_t *o, cel_provision_result_t *out) {
    memset(out, 0, sizeof *out);
    char *msg = out->message; size_t ml = sizeof out->message;
    if (!o || !o->apps_dir || !*o->apps_dir) { set_msg(msg, ml, "CEL_APPS_DIR is required%s", NULL); return CEL_PROV_ERROR; }
    if (!o->admin_email || !strchr(o->admin_email, '@')) { set_msg(msg, ml, "an admin email is required%s", NULL); return CEL_PROV_ERROR; }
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
    char final[PATH_MAX], marker[PATH_MAX], stage_parent[PATH_MAX] = {0}, stage[PATH_MAX];
    snprintf(final, sizeof final, "%s/%s", o->apps_dir, o->host);
    snprintf(marker, sizeof marker, "%s/" MARKER, final);

    struct stat st;
    if (lstat(final, &st) == 0) {
        if (S_ISDIR(st.st_mode) && stat(marker, &st) == 0) {
            /* idempotent re-run: done before; just make sure it's registered */
            if (ensure_registered(o->control_db, o->host) != 0) { set_msg(msg, ml, "could not register in the control DB%s", NULL); goto done; }
            out->created = false;
            rc = CEL_PROV_OK;
        } else {
            set_msg(msg, ml, "'%s' already exists and was not made by create-app — refusing to touch it", o->host);
            rc = CEL_PROV_CONFLICT;
        }
        goto done;
    }

    /* Staging: <apps_dir>/.staging/<pid>-<time>/<host>. A leading '.' is never a
     * routable host, and the same filesystem makes the final rename atomic. */
    char stage_root[PATH_MAX];
    snprintf(stage_root, sizeof stage_root, "%s/.staging", o->apps_dir);
    mkdir(stage_root, 0700);
    snprintf(stage_parent, sizeof stage_parent, "%s/%d-%lld", stage_root, (int)getpid(), (long long)time(NULL));
    rm_tree(stage_parent);   /* a leftover from a crashed run with a recycled pid */
    snprintf(stage, sizeof stage, "%s/%s", stage_parent, o->host);
    if (mkdir(stage_parent, 0700) != 0 || mkdir(stage, 0755) != 0) {
        set_msg(msg, ml, "could not create the staging dir: %s", strerror(errno));
        goto done;
    }

    app_db_global_init();
    int brc = build(o, stage_parent, stage, out);
    cel_apps_shutdown();          /* closes the app's db handles + hook states */
    cel_hook_state_thread_cleanup();
    app_db_global_shutdown();
    if (brc != 0) goto done;

    char mk[PATH_MAX];
    snprintf(mk, sizeof mk, "%s/" MARKER, stage);
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "host", o->host);
    cJSON_AddNumberToObject(m, "created_at", (double)time(NULL));
    if (o->template_dir) cJSON_AddStringToObject(m, "template", o->template_dir);
    else                 cJSON_AddNullToObject(m, "template");
    cJSON_AddBoolToObject(m, "linked", o->link);
    char *body = cJSON_Print(m);
    cJSON_Delete(m);
    int wrc = body ? write_file(mk, body) : -1;
    free(body);
    if (wrc != 0) { set_msg(msg, ml, "could not write the marker%s", NULL); goto done; }

    if (rename(stage, final) != 0) {
        set_msg(msg, ml, "could not move the app into place: %s", strerror(errno));
        goto done;
    }
    /* Registered LAST: with a control DB, routing serves it only from here on. */
    if (ensure_registered(o->control_db, o->host) != 0) {
        set_msg(msg, ml, "created, but could not register in the control DB — re-run to retry%s", NULL);
        goto done;
    }
    out->created = true;
    rc = CEL_PROV_OK;
    LOG_INFO("create-app: '%s' created (admin %s)", o->host, o->admin_email);

done:
    if (stage_parent[0]) rm_tree(stage_parent);   /* empty after a successful rename */
    flock(lfd, LOCK_UN);
    close(lfd);
    return rc;
}

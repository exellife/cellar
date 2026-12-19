/* ============================================================================
 * cellar — server entry point (Phase 0: boot + ping/echo)
 *
 * Boots the platform that the schema-driven engine will plug into:
 *   logger -> opcode dispatcher (thread pools) -> WebSocket listener (wslib).
 *
 * Incoming binary frames are parsed into the cel_message_t header, wrapped in an
 * opcode_context, and dispatched by opcode. Generic data-layer handlers (DB_*)
 * land here in later phases; for now only the system ops are registered.
 * ============================================================================ */
#include "wslib.h"
#include "opcode_dispatcher.h"
#include "logger.h"
#include "core/protocol.h"
#include "core/password.h"
#include "core/auth.h"
#include "core/auth_schema.h"
#include "core/session_cache.h"
#include "core/rate_limit.h"
#include "core/metrics.h"
#include "core/mfa.h"
#include "core/oauth.h"
#include "core/mailer.h"
#include "core/notif_channel.h"
#include "core/cors.h"
#include "core/migrate.h"

#include <curl/curl.h>
#include "engine/schema_catalog.h"
#include "engine/policy.h"
#include "engine/api.h"   /* cel_rpc_audit_security_definer, cel_api_rt_recheck_member */
#include "engine/cel_apps.h"
#include "engine/cel_hooks.h"
#include "engine/cel_control.h"
#include "engine/provision.h"
#include "engine/cel_sync.h"
#include <sqlite3.h>
#include <time.h>
#include "handlers/auth_handlers.h"
#include "handlers/schema_handlers.h"
#include "handlers/data_handlers.h"
#include "handlers/realtime_handlers.h"
#include "handlers/http_routes.h"
#include "handlers/media.h"
#include "engine/cel_worker.h"
#include "engine/realtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#define CEL_VERSION "0.1.0"
#define CEL_POOL_DB_THREADS 4   /* WS opcode DB workers (see CEL_APP_CONNS_PER_APP) */
#include <unistd.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stdbool.h>
#include <arpa/inet.h>   /* htons/htonl/ntohs/ntohl */
#include <sys/socket.h>  /* getpeername (WS login throttle) */
#include <ctype.h>
#include <cjson/cJSON.h>

/* ---- global state ---------------------------------------------------------- */
static ws_server_t         *g_server     = NULL;
static opcode_dispatcher_t *g_dispatcher = NULL;
static volatile sig_atomic_t g_running   = 1;
static cel_ratelimit_t     *g_auth_rl    = NULL;   /* auth-endpoint throttle */
static cel_ratelimit_t     *g_api_rl     = NULL;   /* data-API throttle */
static cel_ratelimit_t     *g_mail_rl    = NULL;   /* per-recipient outbound-mail throttle (auth mail) */
static cel_ratelimit_t     *g_notif_rl   = NULL;   /* per-recipient notification-mail throttle (own bucket) */
static bool                 g_trust_proxy = false; /* CEL_TRUST_PROXY: the WS peer is our proxy */

/* ---- response helpers ------------------------------------------------------ */

/* Frame `payload` with the 8-byte header (response bit set) and send it. */
static void cel_send(int fd, uint8_t opcode, uint8_t flags, uint16_t message_id,
                     const void *payload, size_t payload_size) {
    size_t total = CEL_HEADER_SIZE + payload_size;
    uint8_t *buf = malloc(total);
    if (!buf) return;

    cel_message_t *msg = (cel_message_t *)buf;
    msg->opcode         = opcode | CEL_FLAG_RESPONSE;
    msg->flags          = flags;
    msg->message_id     = htons(message_id);
    msg->payload_length = htonl((uint32_t)payload_size);
    if (payload_size) memcpy(msg->payload, payload, payload_size);

    ws_send_binary(g_server, fd, buf, total);
    free(buf);
}

static void cel_send_error(int fd, uint8_t opcode, uint16_t message_id,
                           const char *why) {
    cel_send(fd, opcode, CEL_FLAG_ERROR, message_id, why, strlen(why));
}

/* Realtime push: frame a CHANGE as a server-initiated message (no RESPONSE flag,
 * message_id 0) and send it. Registered with the realtime module at startup. */
static void rt_push(int fd, const char *json, size_t len) {
    size_t total = CEL_HEADER_SIZE + len;
    uint8_t *buf = malloc(total);
    if (!buf) return;
    cel_message_t *msg = (cel_message_t *)buf;
    msg->opcode         = OP_CHANGE;
    msg->flags          = 0;
    msg->message_id     = htons(0);
    msg->payload_length = htonl((uint32_t)len);
    if (len) memcpy(msg->payload, json, len);
    ws_send_binary(g_server, fd, buf, total);
    free(buf);
}

/* ---- opcode handlers ------------------------------------------------------- */
/* INLINE handlers run synchronously on the caller thread and set ctx->response_* */

static handler_result_t set_response(opcode_context_t *ctx,
                                     const void *data, size_t size) {
    void *copy = malloc(size ? size : 1);
    if (!copy) return RESULT_ERROR;
    if (size) memcpy(copy, data, size);
    ctx->response_data = copy;
    ctx->response_size = size;
    ctx->owns_data     = true;
    return RESULT_SUCCESS;
}

static handler_result_t handle_ping(opcode_context_t *ctx) {
    return set_response(ctx, "PONG", 4);
}

static handler_result_t handle_echo(opcode_context_t *ctx) {
    return set_response(ctx, ctx->data, ctx->data_size);
}

static handler_result_t handle_server_info(opcode_context_t *ctx) {
    static const char info[] = "{\"name\":\"cellar\",\"version\":\"" CEL_VERSION "\"}";
    return set_response(ctx, info, sizeof(info) - 1);
}

static const opcode_handler_descriptor_t HANDLERS[] = {
    /* system (synchronous) */
    {OP_PING,           handle_ping,                POOL_INLINE, "ping"},
    {OP_ECHO,           handle_echo,                POOL_INLINE, "echo"},
    {OP_SERVER_INFO,    handle_server_info,         POOL_INLINE, "server_info"},
    /* auth (DB-backed, run on the DB pool) */
    {OP_LOGIN,          cel_handle_login,           POOL_DB,     "login"},
    {OP_VERIFY_SESSION, cel_handle_verify_session,  POOL_DB,     "verify_session"},
    {OP_LOGOUT,         cel_handle_logout,          POOL_DB,     "logout"},
    /* realtime: subscribe verifies token + access rules (DB); unsubscribe is local */
    {OP_SUBSCRIBE,      cel_handle_subscribe,       POOL_DB,     "subscribe"},
    {OP_UNSUBSCRIBE,    cel_handle_unsubscribe,     POOL_INLINE, "unsubscribe"},
    /* schema-driven data layer (schema now verifies a token -> DB pool) */
    {OP_DB_SCHEMA,      cel_handle_db_schema,       POOL_DB,     "db_schema"},
    {OP_DB_LIST,        cel_handle_db_list,         POOL_DB,     "db_list"},
    {OP_DB_GET,         cel_handle_db_get,          POOL_DB,     "db_get"},
    {OP_DB_CREATE,      cel_handle_db_create,       POOL_DB,     "db_create"},
    {OP_DB_UPDATE,      cel_handle_db_update,       POOL_DB,     "db_update"},
    {OP_DB_DELETE,      cel_handle_db_delete,       POOL_DB,     "db_delete"},
    {OP_DB_RPC,         cel_handle_db_rpc,          POOL_DB,     "db_rpc"},
    {OP_DB_QUERY,       cel_handle_db_query,        POOL_DB,     "db_query"},
};
#define HANDLER_COUNT (sizeof(HANDLERS) / sizeof(HANDLERS[0]))

/* ---- async completion (for POOL_CPU / POOL_DB handlers, used later) -------- */
static void async_completion(opcode_context_t *ctx, const void *data,
                             size_t size, void *user_data) {
    (void)data; (void)user_data;
    int fd = (int)(intptr_t)ctx->user_data;
    if (ctx->response_data && ctx->response_size > 0) {
        uint8_t flags = (ctx->flags & CEL_FLAG_ERROR);
        cel_send(fd, (uint8_t)ctx->opcode, flags, (uint16_t)ctx->message_id,
                 ctx->response_data, ctx->response_size);
    } else {
        cel_send_error(fd, (uint8_t)ctx->opcode, (uint16_t)ctx->message_id,
                       "handler produced no response");
    }
    opcode_context_destroy(ctx);
}

/* ---- wslib callbacks ------------------------------------------------------- */
static int on_connect(int fd, void *user_data) {
    (void)user_data;
    LOG_DEBUG("connection established: fd=%d", fd);
    return 0;
}

static void on_disconnect(int fd, void *user_data) {
    (void)user_data;
    cel_realtime_drop_conn(fd);   /* tear down this connection's subscriptions */
    LOG_DEBUG("connection closed: fd=%d", fd);
}

/* Sampled at /metrics scrape time: pull live gauges from the subsystems that own
 * them (keeps core/metrics a dependency-free leaf). Active connections come from
 * portico (mechanism); the rest from our own subsystems. */
static void metrics_gauges(cel_gauges_t *g) {
    g->db_pool_size = 0; g->db_pool_in_use = 0;   /* no shared pool — one SQLite file per app */
    g->realtime_subscriptions = cel_realtime_count();
    g->active_connections     = portico_active_connections(g_server);
}

/* WS LOGIN throttle (review 2026-12 #2): the same g_auth_rl budget the HTTP auth
 * routes spend, so a socket can't be used for unlimited password guessing (each
 * attempt is a 64 MiB Argon2id). Two keys, both must allow:
 *   - the peer IP, only when connections come straight from clients (behind a
 *     proxy the peer is the proxy, and one shared bucket would lock everyone out;
 *     portico doesn't carry the handshake's X-Real-IP to the WS layer);
 *   - the target account (app host + lowercased email), always: caps guessing
 *     against one account even behind a proxy or from many IPs. */
static bool ws_login_allowed(int fd, const cel_app_t *app, const void *payload, size_t len) {
    if (!g_auth_rl) return true;
    if (!g_trust_proxy) {
        struct sockaddr_storage ss; socklen_t sl = sizeof ss;
        char ip[INET6_ADDRSTRLEN] = "";
        if (getpeername(fd, (struct sockaddr *)&ss, &sl) == 0) {
            if (ss.ss_family == AF_INET)
                inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, ip, sizeof ip);
            else if (ss.ss_family == AF_INET6)
                inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&ss)->sin6_addr, ip, sizeof ip);
        }
        if (ip[0] && !cel_ratelimit_allow(g_auth_rl, ip)) return false;
    }
    bool ok = true;
    cJSON *req = cJSON_ParseWithLength((const char *)payload, len);
    const cJSON *em = req ? cJSON_GetObjectItemCaseSensitive(req, "email") : NULL;
    if (app && cJSON_IsString(em) && em->valuestring[0]) {
        /* Key on the app the Host RESOLVED to (registry entries live for the process),
         * not the raw Host: case / ":port" variants (or any Host in single-app mode)
         * reach the same app and must share its bucket. No app → the login fails
         * anyway ("unknown app"); the IP key above still applies. */
        char key[512];
        int n = snprintf(key, sizeof key, "acct:%p|", (const void *)app);
        for (const char *p = em->valuestring; *p && n < (int)sizeof key - 1; p++)
            key[n++] = (char)tolower((unsigned char)*p);
        key[n < (int)sizeof key ? n : (int)sizeof key - 1] = '\0';
        ok = cel_ratelimit_allow(g_auth_rl, key);
    }
    cJSON_Delete(req);
    return ok;
}

static int on_binary_message(int fd, const void *data, size_t len, void *user_data) {
    /* user_data is the connection's Host header (set by portico at handshake). */

    if (len < CEL_HEADER_SIZE) {
        LOG_WARN("short frame (%zu bytes) from fd=%d", len, fd);
        return -1;
    }
    const cel_message_t *msg = (const cel_message_t *)data;
    uint32_t payload_len = ntohl(msg->payload_length);
    if (len != CEL_HEADER_SIZE + payload_len) {
        LOG_WARN("length mismatch (got %zu, expected %u) from fd=%d",
                 len, CEL_HEADER_SIZE + payload_len, fd);
        return -1;
    }
    uint16_t message_id = ntohs(msg->message_id);

    /* Route by the connection's Host (portico delivers it as the WS user_data).
     * Resolve the app here, on the connection thread, and carry it on the ctx
     * (callback_data) so the handler — which may run on a DB worker thread — can
     * bind it. NULL in multi-app mode for an unknown Host (the op then errors). */
    cel_app_t *app = cel_apps_resolve((const char *)user_data);

    if (msg->opcode == OP_LOGIN && !ws_login_allowed(fd, app, msg->payload, payload_len)) {
        static const char tmr[] = "{\"status\":\"error\",\"message\":\"too many requests\"}";
        cel_send(fd, msg->opcode, CEL_FLAG_ERROR, message_id, tmr, sizeof tmr - 1);
        return 0;
    }

    opcode_context_t *ctx =
        opcode_context_create(msg->opcode, message_id, msg->payload, payload_len);
    if (!ctx) {
        LOG_ERROR("failed to create context for fd=%d", fd);
        return -1;
    }
    ctx->user_data = (void *)(intptr_t)fd;
    opcode_context_set_callback(ctx, async_completion, app);

    handler_result_t r = opcode_dispatcher_dispatch(g_dispatcher, ctx);
    if (r == RESULT_SUCCESS && ctx->response_data) {
        cel_send(fd, msg->opcode, 0, message_id,
                 ctx->response_data, ctx->response_size);
        opcode_context_destroy(ctx);
    } else if (r == RESULT_ASYNC) {
        /* thread pool owns ctx; async_completion will fire */
    } else {
        LOG_ERROR("dispatch error for opcode 0x%02X from fd=%d", msg->opcode, fd);
        cel_send_error(fd, msg->opcode, message_id, "no handler / error");
        opcode_context_destroy(ctx);
    }
    return 0;
}

/* ---- lifecycle ------------------------------------------------------------- */
static void on_signal(int sig) { (void)sig; g_running = 0; }

static int env_int(const char *name, int fallback) {
    const char *v = getenv(name);
    return (v && *v) ? atoi(v) : fallback;
}

static const char *env_str(const char *name, const char *fallback) {
    const char *v = getenv(name);
    return (v && *v) ? v : fallback;
}

/* Optional first-run seeding: CEL_SEED_ADMIN="email:password". */
static void maybe_seed_admin(void) {
    const char *spec = getenv("CEL_SEED_ADMIN");
    if (!spec || !*spec) return;
    const char *colon = strchr(spec, ':');
    if (!colon || colon == spec || !colon[1]) {
        LOG_WARN("CEL_SEED_ADMIN must be 'email:password' — skipping");
        return;
    }
    char email[256];
    size_t elen = (size_t)(colon - spec);
    if (elen >= sizeof email) { LOG_WARN("CEL_SEED_ADMIN email too long"); return; }
    memcpy(email, spec, elen);
    email[elen] = '\0';
    if (cel_auth_seed_admin(email, colon + 1) == 0)
        LOG_INFO("seeded admin user '%s'", email);
    else
        LOG_ERROR("failed to seed admin user '%s'", email);
}

/* Optional multi-user seeding: CEL_SEED_USERS="email:pass:role;email:pass:role". */
static void maybe_seed_users(void) {
    const char *spec = getenv("CEL_SEED_USERS");
    if (!spec || !*spec) return;
    char *dup = strdup(spec);
    if (!dup) return;
    char *save = NULL;
    for (char *rec = strtok_r(dup, ";", &save); rec; rec = strtok_r(NULL, ";", &save)) {
        char *c1 = strchr(rec, ':');
        char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c1 || !c2) { LOG_WARN("CEL_SEED_USERS entry must be email:pass:role"); continue; }
        *c1 = '\0'; *c2 = '\0';
        const char *em = rec, *pw = c1 + 1, *role = c2 + 1;
        if (cel_auth_seed_user(em, pw, role) == 0) LOG_INFO("seeded user '%s' (%s)", em, role);
        else                                       LOG_ERROR("failed to seed user '%s'", em);
    }
    free(dup);
}

/* Open the app's SQLite database for a one-shot admin CLI: init the registry,
 * open CEL_DATA_DB, apply the auth schema, and make it the current app so the
 * cel_auth_* / cel_mfa_* helpers below operate on it. Returns 0 when ready. */
static int cli_open_app(void) {
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_INFO, NULL, 1);
    app_db_global_init();
    app_db_t *app = app_db_get(env_str("CEL_DATA_DB", "cellar.db"));
    if (!app) { LOG_ERROR("could not open app database"); logger_shutdown(); return 1; }
    sqlite3 *c = app_db_conn_acquire(app);
    if (c) { cel_auth_schema_apply(c); app_db_conn_release(app, c); }
    app_db_set_current(app);
    return 0;
}
static int cli_done(int ok) {
    app_db_global_shutdown();
    logger_shutdown();
    return ok ? 0 : 1;
}

/* `cellar revoke-sessions <email>` — force-logout: delete every session for a
 * user (e.g. after a credential compromise). NOTE: a CLI run deletes the rows;
 * a running server re-validates within its session-cache TTL (0 = immediate). */
static int run_revoke_sessions(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: cellar revoke-sessions <email>\n"); return 2; }
    if (cli_open_app() != 0) return 1;
    int n = cel_auth_revoke_user_sessions(argv[2]);
    if (n >= 0) {
        LOG_INFO("revoked %d session(s) for '%s'", n, argv[2]);
        int sct = env_int("CEL_SESSION_CACHE_TTL", 0);   /* M-1: warn about cache latency */
        if (sct > 0)
            LOG_WARN("a running server with the session cache enabled may still honor these "
                     "tokens for up to %ds (CEL_SESSION_CACHE_TTL)", sct);
    } else        LOG_ERROR("revoke failed for '%s'", argv[2]);
    return cli_done(n >= 0);
}

/* `cellar mfa-reset <email>` — admin lockout recovery: remove a user's TOTP
 * enrollment so they can log in with just their password (and re-enroll). */
static int run_mfa_reset(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: cellar mfa-reset <email>\n"); return 2; }
    if (cli_open_app() != 0) return 1;
    int n = cel_mfa_reset(argv[2]);
    if (n >= 0) LOG_INFO("reset 2FA for '%s' (%d enrollment(s) removed)", argv[2], n);
    else        LOG_ERROR("mfa-reset failed for '%s'", argv[2]);
    return cli_done(n >= 0);
}

/* `cellar unlock <email>` — clear an account lockout / reset its failure count
 * (admin recovery when a user is locked out). */
static int run_unlock(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: cellar unlock <email>\n"); return 2; }
    if (cli_open_app() != 0) return 1;
    int n = cel_auth_unlock(argv[2]);
    if (n > 0)       LOG_INFO("unlocked '%s'", argv[2]);
    else if (n == 0) LOG_WARN("no such user '%s'", argv[2]);
    else             LOG_ERROR("unlock failed for '%s'", argv[2]);
    return cli_done(n >= 0);
}

/* `cellar passwd <email> <new-password>` — out-of-band password reset from the box:
 * set a new password on an existing password identity (no current-password check,
 * keyed by email), revoking the user's sessions + pending MFA + trusted devices and
 * clearing any lockout. The trusted CLI path (like provision); mirrors the in-band
 * cellar.set_password primitive. INVALID if the email has no password account. */
static int run_passwd(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: cellar passwd <email> <new-password>\n"); return 2; }
    if (cli_open_app() != 0) return 1;
    int rc = cel_auth_set_password(argv[2], argv[3]);
    if (rc == CEL_AUTH_OK)           LOG_INFO("password set for '%s'", argv[2]);
    else if (rc == CEL_AUTH_INVALID) LOG_WARN("no password account for '%s'", argv[2]);
    else                             LOG_ERROR("passwd failed for '%s'", argv[2]);
    return cli_done(rc == CEL_AUTH_OK);
}

/* `cellar send-test-mail <to>` — verify the SMTP configuration by sending a test
 * message. No DB needed; reads CEL_SMTP_* / CEL_MAIL_* from the environment. */
static int run_send_test_mail(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: cellar send-test-mail <to-address> [--html]\n"); return 2; }
    int html = (argc >= 4 && strcmp(argv[3], "--html") == 0);   /* exercise the multipart HTML path */
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_INFO, NULL, 1);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    cel_mailer_init();
    int rc = 1;
    const char *text = "This is a test message from cellar. "
                       "If you received it, your SMTP configuration works.\n";
    static const char *HTML =
        "<!doctype html><html><body style=\"margin:0;background:#0b0d12;"
        "font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;color:#e6e9ef;padding:32px\">"
        "<div style=\"max-width:480px;margin:0 auto;background:#12151c;border:1px solid #232838;"
        "border-radius:14px;padding:32px;text-align:center\">"
        "<h1 style=\"margin:0 0 8px;font-size:26px;letter-spacing:-.02em\">cellar "
        "<span style=\"color:#5b8cff\">&#10003;</span></h1>"
        "<p style=\"opacity:.6;margin:0 0 24px\">styled HTML email test</p>"
        "<p style=\"opacity:.85;line-height:1.55;margin:0 0 24px;text-align:left\">If this renders as a dark "
        "card with a blue accent and a button below, the <code>multipart/alternative</code> path (and the "
        "per-app <code>render_email</code> hook that feeds it) is working end-to-end.</p>"
        "<a href=\"https://svngn.com\" style=\"display:inline-block;background:#5b8cff;color:#fff;"
        "text-decoration:none;padding:12px 24px;border-radius:8px;font-weight:600\">Open svngn.com</a>"
        "</div></body></html>";
    if (!cel_mail_enabled()) {
        LOG_ERROR("send-test-mail: SMTP not configured (set CEL_SMTP_URL and CEL_MAIL_FROM)");
    } else if ((html ? cel_mail_send_html(argv[2], "cellar - styled HTML test", text, HTML, NULL, NULL)
                     : cel_mail_send(argv[2], "cellar test email", text)) == 0) {
        LOG_INFO("send-test-mail: sent %s to %s", html ? "(html)" : "(plain)", argv[2]);
        rc = 0;
    } else {
        LOG_ERROR("send-test-mail: failed to send to %s", argv[2]);
    }
    curl_global_cleanup();
    logger_shutdown();
    return rc;
}

/* Write `content` to `path` only if it doesn't already exist (so re-provisioning
 * never clobbers a hand-edited bundle file). Returns 1 if written, 0 if it existed. */
static int write_if_absent(const char *path, const char *content) {
    /* O_CREAT|O_EXCL is atomic and refuses to follow a symlink (EEXIST/ELOOP):
     * no stat()->fopen() TOCTOU window where a planted symlink redirects the write. */
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return 0;   /* already exists (or error) — keep existing, never follow a link */
    FILE *f = fdopen(fd, "wb");
    if (!f) { close(fd); LOG_WARN("provision: could not write %s: %s", path, strerror(errno)); return 0; }
    fwrite(content, 1, strlen(content), f);
    fclose(f);
    return 1;
}

static const char *STARTER_INDEX =
    "<!doctype html>\n"
    "<html lang=\"en\">\n"
    "<head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
    "<title>cellar app</title></head>\n"
    "<body>\n"
    "  <h1>It works.</h1>\n"
    "  <p>This is your app's <code>public/</code> root. Put your front-end here\n"
    "     (HTML/CSS/JS/images/fonts). It talks to the backend over\n"
    "     <code>/auth</code>, <code>/api</code>, <code>/rpc</code> and the realtime WebSocket.</p>\n"
    "</body>\n"
    "</html>\n";

static const char *STARTER_HOOKS =
    "-- hooks.lua — this app's behavior (the cellar hook contract, design §8).\n"
    "-- Every hook is optional; an absent hook is a no-op. The `cellar` table gives\n"
    "-- you cellar.query/exec (parameterized SQL on this app's db) and cellar.log.\n"
    "--\n"
    "-- function authorize(op, table, row, who)   return true end   -- extra allow gate\n"
    "-- function before(op, table, input, who)    return true end   -- validate / transform input\n"
    "-- function after(op, table, row, who)        end               -- post-commit side effects\n"
    "-- function rpc(name, args, who)             return { ok = true } end  -- POST /rpc/<name>\n"
    "-- function on_realtime(change, subscriber)  return true end   -- realtime delivery filter\n";

/* `cellar provision <host> [<admin-email> <admin-password>]` — scaffold a new app
 * bundle under CEL_APPS_DIR: create <dir>/<host>/, initialize data.db with the
 * identity schema, seed an admin (from args or CEL_SEED_ADMIN), and drop a starter
 * hooks.lua. Idempotent: re-running keeps existing data.db rows and bundle files. */
static int run_provision(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: cellar provision <host> [<admin-email> <admin-password>]\n");
        return 2;
    }
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_INFO, NULL, 1);

    const char *apps_dir = env_str("CEL_APPS_DIR", "");
    if (!*apps_dir) {
        LOG_ERROR("provision needs CEL_APPS_DIR (the multi-app bundles directory)");
        logger_shutdown(); return 1;
    }
    char host[256];
    if (cel_apps_norm_host(argv[2], host, sizeof host) != 0) {
        LOG_ERROR("invalid host '%s' (use lowercase letters, digits, '.' and '-')", argv[2]);
        logger_shutdown(); return 1;
    }

    char dir[1300];
    snprintf(dir, sizeof dir, "%s/%s", apps_dir, host);
    mkdir(apps_dir, 0755);   /* ensure the parent exists (ignore EEXIST) */
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        LOG_ERROR("provision: mkdir %s: %s", dir, strerror(errno));
        logger_shutdown(); return 1;
    }

    if (cel_crypto_init() != 0) { LOG_ERROR("provision: crypto init failed"); logger_shutdown(); return 1; }
    app_db_global_init();
    char db[1400];
    snprintf(db, sizeof db, "%s/data.db", dir);
    app_db_t *app = app_db_get(db);
    if (!app) { LOG_ERROR("provision: could not open %s", db); app_db_global_shutdown(); logger_shutdown(); return 1; }
    sqlite3 *c = app_db_conn_acquire(app);
    if (c) { cel_auth_schema_apply(c); app_db_conn_release(app, c); }
    app_db_set_current(app);   /* so cel_auth_seed_admin writes into this bundle */

    /* Seed an admin: explicit args win, else CEL_SEED_ADMIN ("email:password"). */
    if (argc >= 5) {
        if (cel_auth_seed_admin(argv[3], argv[4]) == 0) LOG_INFO("seeded admin '%s'", argv[3]);
        else { LOG_ERROR("provision: failed to seed admin '%s'", argv[3]);
               app_db_global_shutdown(); logger_shutdown(); return 1; }
    } else if (getenv("CEL_SEED_ADMIN")) {
        maybe_seed_admin();
    } else {
        LOG_WARN("no admin seeded (pass <admin-email> <admin-password> or set CEL_SEED_ADMIN); "
                 "the app has no way to log in yet");
    }

    char hooks_path[1400];
    snprintf(hooks_path, sizeof hooks_path, "%s/hooks.lua", dir);
    if (write_if_absent(hooks_path, STARTER_HOOKS)) LOG_INFO("wrote starter %s", hooks_path);

    /* public/ — the bundle's front-end root (HTML/CSS/JS/images/fonts). Part of the
     * bundle layout (design §4); per-app static serving from here is the next
     * wiring step (cel_http_router → portico_res_static with an SPA fallback). */
    char pub_dir[1400];
    snprintf(pub_dir, sizeof pub_dir, "%s/public", dir);
    mkdir(pub_dir, 0755);   /* ignore EEXIST */
    char index_path[1500];
    snprintf(index_path, sizeof index_path, "%s/index.html", pub_dir);
    if (write_if_absent(index_path, STARTER_INDEX)) LOG_INFO("wrote starter %s", index_path);

    LOG_INFO("provisioned app '%s' at %s", host, dir);
    app_db_global_shutdown();

    /* If a control-plane registry is configured, register the new app (active). */
    const char *cdb = getenv("CEL_CONTROL_DB");
    if (cdb && *cdb && cel_control_open(cdb) == 0) {
        cel_control_register(host);
        cel_control_close();
        LOG_INFO("registered '%s' in the control-plane registry", host);
    }

    logger_shutdown();
    return 0;
}

static int parse_pos_int(const char *v);
/* hook → auth adapters, defined with the server wiring below */
static int hook_create_user_adapter(const char *, const char *, const char *, char *, int, char *, int);
static int hook_set_password_adapter(const char *, const char *, char *, int);
static int hook_set_active_adapter(const char *, int, char *, int);
static int hook_delete_user_adapter(const char *, char *, int);

/* Read a whole file (or stdin for "-") into a malloc'd NUL-terminated string. */
static char *slurp(const char *path) {
    FILE *f = strcmp(path, "-") ? fopen(path, "rb") : stdin;
    if (!f) return NULL;
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap);
    for (size_t r; buf && (r = fread(buf + n, 1, cap - n - 1, f)) > 0; ) {
        n += r;
        if (n + 1 >= cap) {
            if (cap >= (16u << 20)) { free(buf); buf = NULL; break; }   /* 16 MiB seed cap */
            char *nb = realloc(buf, cap *= 2);
            if (!nb) { free(buf); buf = NULL; }
            buf = nb;
        }
    }
    if (f != stdin) fclose(f);
    if (buf) buf[n] = '\0';
    return buf;
}

/* `cellar create-app <host> --admin <email> [--template <dir>] [--link]
 *                    [--seed <file.json|->] [--email-verified]`
 * The provisioner contract (docs/provisioning.md): one idempotent step that
 * provisions + migrates + seeds + registers. The admin password, if any, comes from
 * CEL_ADMIN_PASSWORD (never argv: it would show in `ps`). Prints ONE JSON line on
 * stdout; exit 0 ok, 2 usage, 3 bad/reserved host, 4 conflict, 1 other failure. */
static int run_create_app(int argc, char **argv) {
    const char *usage = "usage: cellar create-app <host> --admin <email> [--template <dir>] [--link] "
                        "[--seed <file.json|->] [--email-verified] [--any-domain] [--login-code [--login-code-ttl <s>]]\n";
    if (argc < 3 || argv[2][0] == '-') { fputs(usage, stderr); return 2; }
    cel_provision_opts_t o = { .host = argv[2] };
    const char *seed_path = NULL;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--admin") && i + 1 < argc)         o.admin_email = argv[++i];
        else if (!strcmp(argv[i], "--template") && i + 1 < argc) o.template_dir = argv[++i];
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)     seed_path = argv[++i];
        else if (!strcmp(argv[i], "--link"))                      o.link = true;
        else if (!strcmp(argv[i], "--email-verified"))            o.email_verified = true;
        else if (!strcmp(argv[i], "--any-domain"))                o.any_domain = true;
        else if (!strcmp(argv[i], "--login-code"))                o.login_code = true;
        else if (!strcmp(argv[i], "--login-code-ttl") && i + 1 < argc) {
            o.login_code = true;
            if ((o.login_code_ttl = parse_pos_int(argv[++i])) < 0) {
                fputs("create-app: --login-code-ttl needs a positive number of seconds\n", stderr); return 2;
            }
        }
        else { fprintf(stderr, "create-app: unknown option '%s'\n", argv[i]); fputs(usage, stderr); return 2; }
    }
    if (!o.admin_email) { fputs(usage, stderr); return 2; }
    if (o.link && !o.template_dir) { fputs("create-app: --link needs --template\n", stderr); return 2; }

    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_WARN, NULL, 1);   /* stdout is the JSON result */
    o.apps_dir       = env_str("CEL_APPS_DIR", "");
    o.domain         = getenv("CEL_PROVISION_DOMAIN");
    o.reserved_extra = getenv("CEL_PROVISION_RESERVED");
    const char *pw   = getenv("CEL_ADMIN_PASSWORD");
    o.admin_password = (pw && *pw) ? pw : NULL;
    /* The registry is written by the provisioner itself, last; the app is opened
     * from staging with routing ungated. */
    static char cdb[1024];
    const char *ce = getenv("CEL_CONTROL_DB");
    snprintf(cdb, sizeof cdb, "%s", ce ? ce : "");
    o.control_db = cdb[0] ? cdb : NULL;
    unsetenv("CEL_CONTROL_DB");

    char *seed = NULL;
    int rc;
    cel_provision_result_t res = {0};
    if (seed_path && !(seed = slurp(seed_path))) {
        snprintf(res.message, sizeof res.message, "could not read the seed '%s'", seed_path);
        rc = CEL_PROV_ERROR;
    } else if (o.admin_password && strlen(o.admin_password) > 128 /* api.c MAX_PASSWORD_LEN */) {
        snprintf(res.message, sizeof res.message, "CEL_ADMIN_PASSWORD is too long");
        rc = CEL_PROV_ERROR;
    } else if (cel_crypto_init() != 0) {
        snprintf(res.message, sizeof res.message, "crypto init failed");
        rc = CEL_PROV_ERROR;
    } else {
        o.seed_json = seed;
        cel_hooks_set_user_creator(hook_create_user_adapter);   /* on_provision may create staff */
        cel_hooks_set_password_setter(hook_set_password_adapter);
        cel_hooks_set_user_activator(hook_set_active_adapter);
        cel_hooks_set_user_deleter(hook_delete_user_adapter);
        rc = cel_provision_create(&o, &res);
    }
    free(seed);

    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "status", rc == CEL_PROV_OK ? "ok" : "error");
    cJSON_AddStringToObject(out, "host", argv[2]);
    if (rc == CEL_PROV_OK) {
        cJSON_AddBoolToObject(out, "created", res.created);
        if (res.admin_id[0]) cJSON_AddStringToObject(out, "admin_id", res.admin_id);
        if (res.login_code[0]) {
            cJSON_AddStringToObject(out, "login_code", res.login_code);
            cJSON_AddNumberToObject(out, "login_code_expires_in", res.login_code_ttl);
        }
    } else {
        cJSON_AddStringToObject(out, "message", res.message);
    }
    char *line = cJSON_PrintUnformatted(out);
    if (line) { puts(line); free(line); }
    cJSON_Delete(out);
    fflush(stdout);
    logger_shutdown();
    return rc;
}

/* A positive integer option value, or -1 (caller exits 2). */
static int parse_pos_int(const char *v) {
    if (!v || !*v) return -1;
    char *end = NULL;
    errno = 0;
    long n = strtol(v, &end, 10);
    if (errno || *end || n <= 0 || n > 86400) return -1;
    return (int)n;
}

/* `cellar login-code <host> <email> [--ttl <s>]` — mint a one-time sign-in code for
 * an active user of <host>, redeemed once at POST /auth/login-code on that app (the
 * hand-off after sign-up on another app). Prints one JSON line. Exit 0 ok, 2 usage,
 * 3 bad host, 4 no such app or active user, 1 other failure. */
static int run_login_code(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: cellar login-code <host> <email> [--ttl <seconds>] [--verified]\n"); return 2; }
    int ttl = 0;
    bool verified = false;
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--ttl") && i + 1 < argc) {
            if ((ttl = parse_pos_int(argv[++i])) < 0) { fprintf(stderr, "login-code: --ttl needs a positive number of seconds\n"); return 2; }
        } else if (!strcmp(argv[i], "--verified")) verified = true;
        else { fprintf(stderr, "login-code: unknown option '%s'\n", argv[i]); return 2; }
    }
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_WARN, NULL, 1);
    char code[65] = {0}, msg[256] = {0};
    int rc = cel_crypto_init() != 0 ? CEL_PROV_ERROR
           : cel_provision_login_code(env_str("CEL_APPS_DIR", ""), argv[2], argv[3], ttl, verified,
                                      code, sizeof code, msg, sizeof msg);
    if (ttl <= 0) ttl = CEL_LOGIN_CODE_TTL;
    if (ttl > CEL_LOGIN_CODE_TTL_MAX) ttl = CEL_LOGIN_CODE_TTL_MAX;
    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "status", rc == CEL_PROV_OK ? "ok" : "error");
    if (rc == CEL_PROV_OK) {
        cJSON_AddStringToObject(out, "code", code);
        cJSON_AddNumberToObject(out, "expires_in", ttl);
    } else {
        cJSON_AddStringToObject(out, "message", msg);
    }
    char *line = cJSON_PrintUnformatted(out);
    if (line) { puts(line); free(line); }
    cJSON_Delete(out);
    fflush(stdout);
    logger_shutdown();
    return rc;
}

/* `cellar migrate <host>` — apply pending app-schema migrations from the bundle's
 * migrations/ dir to its data.db, after a consistent VACUUM-INTO backup. Idempotent;
 * see docs/app-bundle.md §4. Forward-only; restore from the backup (or `cellar
 * import`) if a migration was wrong-but-committed. */
static int run_migrate(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: cellar migrate <host>\n"); return 2; }
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_INFO, NULL, 1);

    const char *apps_dir = env_str("CEL_APPS_DIR", "");
    if (!*apps_dir) { LOG_ERROR("migrate needs CEL_APPS_DIR"); logger_shutdown(); return 1; }
    char host[256];
    if (cel_apps_norm_host(argv[2], host, sizeof host) != 0) {
        LOG_ERROR("invalid host '%s'", argv[2]); logger_shutdown(); return 1;
    }

    char bundle[1300], db_path[1400], mig_dir[1400];
    snprintf(bundle,  sizeof bundle,  "%s/%s", apps_dir, host);
    snprintf(db_path, sizeof db_path, "%s/data.db", bundle);
    snprintf(mig_dir, sizeof mig_dir, "%s/migrations", bundle);

    struct stat sst;
    if (lstat(db_path, &sst) != 0 || !S_ISREG(sst.st_mode)) {
        LOG_ERROR("migrate: '%s' missing — provision the app first", db_path);
        logger_shutdown(); return 1;
    }

    app_db_global_init();
    app_db_t *app = app_db_get(db_path);
    if (!app) { LOG_ERROR("migrate: could not open %s", db_path); app_db_global_shutdown(); logger_shutdown(); return 1; }

    /* 1) consistent backup BEFORE touching the schema (a wrong-but-committed
     *    migration is only recoverable from here — the txn only protects failures). */
    char bdir[1500], bpath[1700], sql[1800], *err = NULL;
    snprintf(bdir, sizeof bdir, "%s/.backups", bundle);
    mkdir(bdir, 0755);   /* ignore EEXIST */
    /* time + pid so two migrate invocations in the same second don't collide
     * (VACUUM INTO hard-fails on an existing target). */
    snprintf(bpath, sizeof bpath, "%s/pre-migrate-%lld-%d.db", bdir, (long long)time(NULL), (int)getpid());
    snprintf(sql, sizeof sql, "VACUUM INTO '%s'", bpath);
    if (app_db_exec(app, sql, &err) != 0) {
        LOG_ERROR("migrate: backup failed: %s — refusing to migrate", err ? err : "?");
        if (err) sqlite3_free(err);
        app_db_global_shutdown(); logger_shutdown(); return 1;
    }
    LOG_INFO("migrate: backed up -> %s", bpath);

    /* 2) apply pending migrations on one connection. */
    sqlite3 *c = app_db_conn_acquire(app);
    if (!c) { LOG_ERROR("migrate: no connection"); app_db_global_shutdown(); logger_shutdown(); return 1; }
    cel_migrate_result_t res;
    int rc = cel_migrate_run(c, mig_dir, &res);
    app_db_conn_release(app, c);
    app_db_global_shutdown();

    if (rc != 0) {
        LOG_ERROR("migrate '%s' FAILED: %s (restore from %s)", host, res.err, bpath);
        logger_shutdown(); return 1;
    }
    LOG_INFO("migrate '%s': %d applied, %d already current (%d total)",
             host, res.applied, res.skipped, res.total);
    logger_shutdown();
    return 0;
}

/* Run argv[0] with execvp (no shell → no injection from paths); return its exit
 * code, or -1 if it couldn't run. */
static int run_argv(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) { signal(SIGPIPE, SIG_DFL); execvp(argv[0], argv); _exit(127); }   /* children get default SIGPIPE */
    int st;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int path_exists(const char *p) { struct stat s; return stat(p, &s) == 0; }

static int copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb"); if (!in) return -1;
    FILE *out = fopen(dst, "wb"); if (!out) { fclose(in); return -1; }
    char buf[8192]; size_t n; int rc = 0;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { rc = -1; break; }
    fclose(in); if (fclose(out) != 0) rc = -1;
    return rc;
}

/* May export follow `pub` (a bundle's public/)? A real dir, yes. A symlink only if it
 * resolves inside the bundle, or to the public/ of the release that create-app
 * recorded in .provisioned (--link): never to an arbitrary path such as "/". */
static int export_public_ok(const char *bundle, const char *pub) {
    struct stat st;
    if (lstat(pub, &st) != 0) return 1;
    if (!S_ISLNK(st.st_mode)) return S_ISDIR(st.st_mode);
    char real[PATH_MAX], broot[PATH_MAX];
    if (!realpath(pub, real) || !realpath(bundle, broot)) return 0;
    size_t bl = strlen(broot);
    if (!strncmp(real, broot, bl) && real[bl] == '/') return 1;
    char mp[PATH_MAX];
    snprintf(mp, sizeof mp, "%s/.provisioned", bundle);
    FILE *f = fopen(mp, "rb");
    if (!f) return 0;
    char buf[8192]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = '\0';
    cJSON *m = cJSON_Parse(buf);
    const cJSON *t = m ? cJSON_GetObjectItemCaseSensitive(m, "template") : NULL;
    int ok = 0;
    if (cJSON_IsString(t)) {
        char want[PATH_MAX], wreal[PATH_MAX];
        snprintf(want, sizeof want, "%s/public", t->valuestring);
        ok = realpath(want, wreal) && !strcmp(wreal, real);
    }
    cJSON_Delete(m);
    return ok;
}

/* `cellar export <host> <out.tar.gz>` — package an app bundle into one portable
 * archive: a CONSISTENT, single-file snapshot of data.db (VACUUM INTO, safe even
 * while the app is being served), with live sessions stripped, plus hooks.lua,
 * policies.json and public/. */
static int run_export(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: cellar export <host> <out.tar.gz>\n"); return 2; }
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_INFO, NULL, 1);

    const char *apps_dir = env_str("CEL_APPS_DIR", "");
    if (!*apps_dir) { LOG_ERROR("export needs CEL_APPS_DIR"); logger_shutdown(); return 1; }
    char host[256];
    if (cel_apps_norm_host(argv[2], host, sizeof host) != 0) { LOG_ERROR("invalid host '%s'", argv[2]); logger_shutdown(); return 1; }
    char bundle[1300];
    snprintf(bundle, sizeof bundle, "%s/%s", apps_dir, host);
    char src_db[1400];
    snprintf(src_db, sizeof src_db, "%s/data.db", bundle);
    /* lstat (not stat): the source data.db must be a real file in the bundle — a
     * symlink there would make VACUUM snapshot another app's DB / an arbitrary file. */
    struct stat sst;
    if (lstat(src_db, &sst) != 0 || !S_ISREG(sst.st_mode)) {
        LOG_ERROR("export: '%s' is not a regular file (missing, or a symlink — refusing)", src_db);
        logger_shutdown(); return 1;
    }

    char staging[] = "/tmp/cellar-export-XXXXXX";
    if (!mkdtemp(staging)) { LOG_ERROR("export: mkdtemp: %s", strerror(errno)); logger_shutdown(); return 1; }

    int ok = 0;
    app_db_global_init();
    app_db_t *src = app_db_get(src_db);
    if (src) {
        char sql[1600], *err = NULL;
        snprintf(sql, sizeof sql, "VACUUM INTO '%s/data.db'", staging);   /* consistent snapshot */
        if (app_db_exec(src, sql, &err) == 0) {
            char snap[1400];
            snprintf(snap, sizeof snap, "%s/data.db", staging);
            /* Strip live sessions from the copy — and only call the export OK if that
             * actually happened. The old code set ok=1 unconditionally, so a NULL open
             * or a failed DELETE shipped an archive still containing cel_sessions,
             * contradicting the stated guarantee (audit). */
            app_db_t *s = app_db_get(snap);
            if (s && app_db_exec(s, "DELETE FROM cel_sessions", NULL) == 0) ok = 1;
            else LOG_ERROR("export: could not strip live sessions from the snapshot — refusing to ship it");
        } else { LOG_ERROR("export: snapshot failed: %s", err ? err : "?"); }
        if (err) sqlite3_free(err);
    }
    app_db_global_shutdown();

    if (ok) {
        char from[1500], to[1500];
        for (const char *f = "hooks.lua"; f; f = (f[0] == 'h') ? "policies.json" : NULL) {
            snprintf(from, sizeof from, "%s/%s", bundle, f);
            snprintf(to,   sizeof to,   "%s/%s", staging, f);
            if (path_exists(from)) copy_file(from, to);
        }
        char pub_from[1500], pub_to[1500];
        snprintf(pub_from, sizeof pub_from, "%s/public", bundle);
        snprintf(pub_to,   sizeof pub_to,   "%s/public", staging);
        /* "<public>/." copies the CONTENTS of public/ — through a top-level symlink
         * (a create-app --link bundle shares its release), so the archive holds the
         * files, not a link to a path on this machine. Links inside stay links. */
        if (path_exists(pub_from) && !export_public_ok(bundle, pub_from)) {
            LOG_ERROR("export: %s points outside the bundle and its recorded release — refusing", pub_from);
            ok = 0;
        } else if (path_exists(pub_from)) {
            char pub_src[1510];
            snprintf(pub_src, sizeof pub_src, "%s/.", pub_from);
            mkdir(pub_to, 0755);
            char *cp[] = { "cp", "-a", pub_src, pub_to, NULL };
            run_argv(cp);
        }

        char *tar[] = { "tar", "-czf", argv[3], "-C", staging, ".", NULL };
        if (run_argv(tar) != 0) { LOG_ERROR("export: tar failed"); ok = 0; }
    }

    char *rm[] = { "rm", "-rf", staging, NULL };
    run_argv(rm);
    if (ok) LOG_INFO("exported '%s' -> %s", host, argv[3]);
    logger_shutdown();
    return ok ? 0 : 1;
}

/* `cellar import <host> <in.tar.gz>` — unpack an exported archive into a new app
 * bundle under CEL_APPS_DIR (rehost by choosing a different <host>). Refuses to
 * overwrite an existing app. */
static int run_import(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: cellar import <host> <in.tar.gz>\n"); return 2; }
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_INFO, NULL, 1);

    const char *apps_dir = env_str("CEL_APPS_DIR", "");
    if (!*apps_dir) { LOG_ERROR("import needs CEL_APPS_DIR"); logger_shutdown(); return 1; }
    char host[256];
    if (cel_apps_norm_host(argv[2], host, sizeof host) != 0) { LOG_ERROR("invalid host '%s'", argv[2]); logger_shutdown(); return 1; }
    if (!path_exists(argv[3])) { LOG_ERROR("no such archive: %s", argv[3]); logger_shutdown(); return 1; }

    char target[1300];
    snprintf(target, sizeof target, "%s/%s", apps_dir, host);
    char tdb[1400];
    snprintf(tdb, sizeof tdb, "%s/data.db", target);
    if (path_exists(tdb)) { LOG_ERROR("app '%s' already exists (remove %s first)", host, target); logger_shutdown(); return 1; }

    mkdir(apps_dir, 0755);
    if (mkdir(target, 0755) != 0 && errno != EEXIST) { LOG_ERROR("import: mkdir %s: %s", target, strerror(errno)); logger_shutdown(); return 1; }
    /* The target must be a real directory, not a symlink: mkdir() returns EEXIST
     * for a pre-existing symlink, and `tar -C` would then extract THROUGH it to an
     * arbitrary location (CRITICAL: arbitrary file write under cellar's privileges). */
    struct stat tst;
    if (lstat(target, &tst) != 0 || !S_ISDIR(tst.st_mode)) {
        LOG_ERROR("import: '%s' is not a directory (a symlink? refusing to extract)", target);
        logger_shutdown(); return 1;
    }

    char *tar[] = { "tar", "-xzf", argv[3], "-C", target, NULL };
    if (run_argv(tar) != 0) { LOG_ERROR("import: tar extract failed"); logger_shutdown(); return 1; }

    /* Validate the extracted members, not just the target dir: a crafted archive can
     * make data.db / hooks.lua / policies.json a SYMLINK to another app's file or an
     * arbitrary path, which cellar would then open/read THROUGH — a cross-tenant DB
     * bind (data.db is opened AND written below) or arbitrary-file read as hooks/
     * policies. path_exists() uses stat(), which follows the link and passes; use
     * lstat() and require a regular file (audit). Clean up the extraction on refusal. */
    {
        struct stat mst;
        int bad = 0;
        if (lstat(tdb, &mst) != 0 || !S_ISREG(mst.st_mode)) {
            LOG_ERROR("import: data.db is missing or not a regular file (a symlink? refusing)");
            bad = 1;
        }
        for (const char *f = "hooks.lua"; !bad && f; f = (f[0] == 'h') ? "policies.json" : NULL) {
            char m[1500]; snprintf(m, sizeof m, "%s/%s", target, f);
            if (lstat(m, &mst) == 0 && !S_ISREG(mst.st_mode)) {   /* present but not a regular file */
                LOG_ERROR("import: %s is not a regular file (a symlink? refusing)", f);
                bad = 1;
            }
        }
        {   /* public/ (and migrations/) must be real dirs too: a link would be served
             * from, or exported through, an arbitrary path */
            static const char *const dirs[] = { "public", "migrations", NULL };
            for (int k = 0; !bad && dirs[k]; k++) {
                char m[1500]; snprintf(m, sizeof m, "%s/%s", target, dirs[k]);
                if (lstat(m, &mst) == 0 && !S_ISDIR(mst.st_mode)) {
                    LOG_ERROR("import: %s/ is not a directory (a symlink? refusing)", dirs[k]);
                    bad = 1;
                }
            }
        }
        if (bad) { char *rmc[] = { "rm", "-rf", target, NULL }; run_argv(rmc); logger_shutdown(); return 1; }
    }

    /* ensure the identity schema is current (idempotent; bumps PRAGMA user_version
     * if the imported app predates a schema change). */
    app_db_global_init();
    app_db_t *app = app_db_get(tdb);
    if (app) { sqlite3 *c = app_db_conn_acquire(app); if (c) { cel_auth_schema_apply(c); app_db_conn_release(app, c); } }
    app_db_global_shutdown();

    LOG_INFO("imported '%s' from %s", host, argv[3]);

    const char *cdb = getenv("CEL_CONTROL_DB");
    if (cdb && *cdb && cel_control_open(cdb) == 0) {
        cel_control_register(host);
        cel_control_close();
        LOG_INFO("registered '%s' in the control-plane registry", host);
    }

    logger_shutdown();
    return 0;
}

/* Open the control-plane registry from CEL_CONTROL_DB for a one-shot CLI. */
static int cli_control_open(void) {
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_ERROR, NULL, 1);
    const char *cdb = getenv("CEL_CONTROL_DB");
    if (!cdb || !*cdb) { fprintf(stderr, "set CEL_CONTROL_DB (the control-plane registry path)\n"); return -1; }
    if (cel_control_open(cdb) != 0) return -1;
    return 0;
}

/* `cellar suspend|resume <host>` — take a registered app offline / back online
 * (the running server re-reads status per request). */
static int run_set_status(int argc, char **argv, const char *status) {
    if (argc < 3) { fprintf(stderr, "usage: cellar %s <host>\n", argv[1]); return 2; }
    char host[256];
    if (cel_apps_norm_host(argv[2], host, sizeof host) != 0) { fprintf(stderr, "invalid host '%s'\n", argv[2]); return 1; }
    if (cli_control_open() != 0) { logger_shutdown(); return 1; }
    int n = cel_control_set_status(host, status);
    cel_control_close();
    if (n == 1)      LOG_INFO("'%s' -> %s", host, status);
    else if (n == 0) LOG_WARN("'%s' is not registered", host);
    else             LOG_ERROR("failed to update '%s'", host);
    logger_shutdown();
    return n == 1 ? 0 : 1;
}

static void apps_row(const char *host, const char *status, long long created, void *ud) {
    (void)created; (void)ud;
    printf("  %-44s %s\n", host, status ? status : "?");
}

/* `cellar apps` — list the registered apps and their status. */
static int run_apps(void) {
    if (cli_control_open() != 0) { logger_shutdown(); return 1; }
    printf("  %-44s %s\n", "HOST", "STATUS");
    cel_control_list(apps_row, NULL);
    cel_control_close();
    logger_shutdown();
    return 0;
}

/* `cellar sync-gc [host]` — tombstone garbage collection (offline-first sync). Purge
 * tombstones (deleted=1) that every registered device has pulled past (rev <= the min
 * device cursor) from each syncable table, and age-prune the _sync_applied idempotency
 * keys. No host → the CEL_DATA_DB app; a host → CEL_APPS_DIR/<host>/data.db. Safe to
 * run against a live server (SQLite serializes via the file lock + busy_timeout). */
#define CEL_SYNC_APPLIED_TTL_SECS  (7 * 24 * 3600)
#define CEL_SYNC_DEVICE_STALE_SECS (30 * 24 * 3600)   /* devices idle past this stop gating GC */
static int run_sync_gc(int argc, char **argv) {
    const char *lvl = getenv("CEL_LOG_LEVEL");
    logger_init(lvl ? logger_string_to_level(lvl) : LOG_LEVEL_INFO, NULL, 1);

    char path[1200];
    if (argc >= 3) {
        const char *dir = env_str("CEL_APPS_DIR", "");
        char host[256];
        if (!dir[0]) { LOG_ERROR("sync-gc <host> needs CEL_APPS_DIR"); logger_shutdown(); return 2; }
        if (cel_apps_norm_host(argv[2], host, sizeof host) != 0) { LOG_ERROR("invalid host '%s'", argv[2]); logger_shutdown(); return 2; }
        snprintf(path, sizeof path, "%s/%s/data.db", dir, host);
    } else {
        snprintf(path, sizeof path, "%s", env_str("CEL_DATA_DB", "cellar.db"));
    }

    sqlite3 *c = NULL;
    if (sqlite3_open_v2(path, &c, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        LOG_ERROR("sync-gc: cannot open %s: %s", path, c ? sqlite3_errmsg(c) : "?");
        sqlite3_close(c); logger_shutdown(); return 1;
    }
    sqlite3_busy_timeout(c, 5000);

    cel_catalog_t *cat = cel_catalog_build_sqlite(c);
    long long now = (long long)time(NULL);
    long long mincur = cel_sync_min_device_cursor(c, now - CEL_SYNC_DEVICE_STALE_SECS);
    int tombs = 0, ntables = 0;
    if (cat) for (int i = 0; i < cat->ntables; i++) {
        if (!cat->tables[i].syncable) continue;
        int n = cel_sync_gc_table(c, cat->tables[i].name, mincur);
        if (n > 0) { tombs += n; ntables++; }
    }
    int pruned = cel_sync_prune_applied(c, now - CEL_SYNC_APPLIED_TTL_SECS);
    cel_catalog_free(cat);
    sqlite3_close(c);

    if (mincur < 0)
        LOG_INFO("sync-gc %s: no devices registered — kept all tombstones; pruned %d idempotency key(s)",
                 path, pruned < 0 ? 0 : pruned);
    else
        LOG_INFO("sync-gc %s: min device cursor=%lld; purged %d tombstone(s) across %d table(s); pruned %d key(s)",
                 path, mincur, tombs, ntables, pruned < 0 ? 0 : pruned);
    logger_shutdown();
    return 0;
}

/* Adapter wiring the hook primitive cellar.create_user to the auth layer — kept
 * here (not in cel_hooks.c) so the hook dispatcher stays free of the auth/crypto
 * deps. Maps CEL_AUTH_* to the hook contract (0 / -1 + err). */
static int hook_create_user_adapter(const char *email, const char *password, const char *role,
                                    char *out_id, int out_id_size, char *err, int errlen) {
    int rc = cel_auth_create_user(email, password, role, out_id, (size_t)out_id_size);
    if (rc == CEL_AUTH_CONFLICT) { if (err && errlen) snprintf(err, (size_t)errlen, "email already registered"); return -1; }
    if (rc != CEL_AUTH_OK)       { if (err && errlen) snprintf(err, (size_t)errlen, "could not create user");    return -1; }
    return 0;
}

/* Adapter wiring cellar.set_password → the auth layer. The policy floor lives here
 * (this layer sees both auth + policy): refuse resetting a SUPERUSER's password, so
 * a bundle rpc can't take over the admin account — mirroring create_user's refusal
 * to MINT a superuser. (Benign TOCTOU between the role read and the set: cellar has
 * no change-role API, so the role can't change underneath us.) The bundle still
 * enforces who-may-reset-whom among non-superusers. */
static int hook_set_password_adapter(const char *email, const char *new_password, char *err, int errlen) {
    char role[64] = {0};
    int rc = cel_auth_user_role(email, role, sizeof role);
    if (rc == CEL_AUTH_INVALID) { if (err && errlen) snprintf(err, (size_t)errlen, "no account with a password for that email"); return -1; }
    if (rc != CEL_AUTH_OK)      { if (err && errlen) snprintf(err, (size_t)errlen, "could not look up the user");                return -1; }
    if (cel_role_is_superuser(role)) {
        if (err && errlen) snprintf(err, (size_t)errlen, "cannot reset a superuser's password ('%s') from a hook", role);
        return -1;
    }
    rc = cel_auth_set_password(email, new_password);
    if (rc == CEL_AUTH_INVALID) { if (err && errlen) snprintf(err, (size_t)errlen, "no account with a password for that email"); return -1; }
    if (rc != CEL_AUTH_OK)      { if (err && errlen) snprintf(err, (size_t)errlen, "could not set the password");                return -1; }
    return 0;
}

/* Adapter wiring cellar.set_user_active → the auth layer. Superuser floor (mirrors
 * set_password): a bundle rpc must not be able to disable/re-enable the admin. The
 * bundle rpc still enforces who-may-disable-whom among non-superusers. */
static int hook_set_active_adapter(const char *email, int active, char *err, int errlen) {
    char role[64] = {0};
    int rc = cel_auth_role_of(email, role, sizeof role);
    if (rc == CEL_AUTH_INVALID) { if (err && errlen) snprintf(err, (size_t)errlen, "no such user"); return -1; }
    if (rc != CEL_AUTH_OK)      { if (err && errlen) snprintf(err, (size_t)errlen, "could not look up the user"); return -1; }
    if (cel_role_is_superuser(role)) {
        if (err && errlen) snprintf(err, (size_t)errlen, "cannot change a superuser account ('%s') from a hook", role);
        return -1;
    }
    rc = cel_auth_set_active(email, active != 0);
    if (rc == CEL_AUTH_INVALID) { if (err && errlen) snprintf(err, (size_t)errlen, "no such user"); return -1; }
    if (rc != CEL_AUTH_OK)      { if (err && errlen) snprintf(err, (size_t)errlen, "could not update the account"); return -1; }
    return 0;
}

/* Adapter wiring cellar.delete_user → the auth layer. Same superuser floor. FK
 * cascade removes the cel_* children; the bundle deletes its own roster row. */
static int hook_delete_user_adapter(const char *email, char *err, int errlen) {
    char role[64] = {0};
    int rc = cel_auth_role_of(email, role, sizeof role);
    if (rc == CEL_AUTH_INVALID) { if (err && errlen) snprintf(err, (size_t)errlen, "no such user"); return -1; }
    if (rc != CEL_AUTH_OK)      { if (err && errlen) snprintf(err, (size_t)errlen, "could not look up the user"); return -1; }
    if (cel_role_is_superuser(role)) {
        if (err && errlen) snprintf(err, (size_t)errlen, "cannot delete a superuser account ('%s') from a hook", role);
        return -1;
    }
    rc = cel_auth_delete_user(email);
    if (rc == CEL_AUTH_INVALID) { if (err && errlen) snprintf(err, (size_t)errlen, "no such user"); return -1; }
    if (rc != CEL_AUTH_OK)      { if (err && errlen) snprintf(err, (size_t)errlen, "could not delete the account"); return -1; }
    return 0;
}

/* NotifChannel email adapter — routes to the SMTP transport (mailer.c) behind the
 * notification port. recipient = email address; subject = title, body = body. A no-op
 * (success) when mail is unconfigured, so the fan-out isn't broken by missing SMTP. */
static int notif_email_send(const char *recipient, const cel_notif_msg_t *msg, char *err, int errlen) {
    if (!cel_mail_enabled()) return 0;   /* ops hasn't configured SMTP — skip, not fail */
    /* Per-recipient anti-mail-bomb throttle (audit): a hook that loops cellar.notify
     * must not get an ungated path to unlimited email. Uses a SEPARATE bucket from
     * auth mail so notification volume can't starve verification/reset delivery
     * (re-verify). Over the cap → drop (return success so the job isn't retried into
     * the wall), but LOG it so a throttled/lost notification is diagnosable. */
    if (!cel_mail_notif_allowed(recipient)) {
        LOG_WARN("notify: mail to %s dropped — over the per-recipient notification rate limit "
                 "(CEL_NOTIF_RATELIMIT)", recipient);
        return 0;
    }
    const char *subject = (msg && msg->title) ? msg->title : "Notification";
    const char *body    = (msg && msg->body)  ? msg->body  : "";
    /* per-app From (bundle _mail) — the notif job runs with the app's policy bound
     * (via the Host-routed /jobs/run); NULL falls back to the process-wide From.
     * msg->html (from render_email) → multipart; NULL → plain text. */
    if (cel_mail_send_html(recipient, subject, body, msg ? msg->html : NULL,
                           cel_policy_mail_from(), cel_policy_mail_from_name()) != 0) {
        if (err && errlen) snprintf(err, (size_t)errlen, "mail send failed");
        return -1;
    }
    return 0;
}
static const cel_notif_channel_t NOTIF_EMAIL = { "email", notif_email_send };

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);   /* line-buffer logs even when redirected */
    /* A peer that disconnects mid-write must cost us EPIPE on that one socket, not
     * the process: portico's TLS path writes via SSL_write on a plain-fd BIO (no
     * MSG_NOSIGNAL), and libcurl/SMTP sockets can do the same. Set before anything
     * opens a socket (review 2026-12 #13). */
    signal(SIGPIPE, SIG_IGN);

    if (argc >= 2 && strcmp(argv[1], "revoke-sessions") == 0)
        return run_revoke_sessions(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "mfa-reset") == 0)
        return run_mfa_reset(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "unlock") == 0)
        return run_unlock(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "passwd") == 0)
        return run_passwd(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "send-test-mail") == 0)
        return run_send_test_mail(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "provision") == 0)
        return run_provision(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "login-code") == 0)
        return run_login_code(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "create-app") == 0)
        return run_create_app(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "migrate") == 0)
        return run_migrate(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "export") == 0)
        return run_export(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "import") == 0)
        return run_import(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "suspend") == 0)
        return run_set_status(argc, argv, "suspended");
    if (argc >= 2 && strcmp(argv[1], "resume") == 0)
        return run_set_status(argc, argv, "active");
    if (argc >= 2 && strcmp(argv[1], "apps") == 0)
        return run_apps();
    if (argc >= 2 && strcmp(argv[1], "sync-gc") == 0)
        return run_sync_gc(argc, argv);

    int port = env_int("CEL_PORT", 8080);
    const char *lvl = getenv("CEL_LOG_LEVEL");
    log_level_t log_level = lvl ? logger_string_to_level(lvl) : LOG_LEVEL_INFO;

    if (logger_init(log_level, NULL, 1) != 0) {
        fprintf(stderr, "failed to init logger\n");
        return 1;
    }
    LOG_INFO("=== cellar " CEL_VERSION " ===");
    LOG_INFO("log level: %s", logger_level_to_string(log_level));

    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    if (cel_crypto_init() != 0) {
        LOG_ERROR("failed to init libsodium");
        logger_shutdown();
        return 1;
    }
    if (cel_auth_init() != 0) {   /* precompute the login decoy hash — must succeed (L-1) */
        LOG_ERROR("failed to precompute the login decoy hash — refusing to start "
                  "(without it, login latency would reveal which emails exist)");
        logger_shutdown();
        return 1;
    }
    cel_hooks_set_user_creator(hook_create_user_adapter);   /* wire cellar.create_user → auth */
    cel_hooks_set_password_setter(hook_set_password_adapter); /* wire cellar.set_password → auth */
    cel_hooks_set_user_activator(hook_set_active_adapter);  /* wire cellar.set_user_active → auth */
    cel_hooks_set_user_deleter(hook_delete_user_adapter);   /* wire cellar.delete_user → auth */
    cel_metrics_init(CEL_VERSION);            /* /metrics registry: start time + version */
    cel_metrics_set_gauges(metrics_gauges);   /* live gauges sampled at scrape time */
    /* Opt-in session cache: CEL_SESSION_CACHE_TTL>0 skips the per-request auth DB
     * hit for up to TTL seconds (logout still evicts immediately). 0 = always DB. */
    int sc_ttl = env_int("CEL_SESSION_CACHE_TTL", 0);
    cel_session_cache_init(sc_ttl);
    if (sc_ttl > 0) {
        LOG_INFO("session cache: %ds TTL", sc_ttl);
        /* M-1/M-2: the cache is per-process. This instance evicts on its own
         * logout/reset/revoke, but an out-of-band change (revoke-sessions CLI, a
         * role change, tenant suspend/reassign run elsewhere) is only seen here
         * after the entry's TTL expires. So token revocation, role, active-state
         * and tenant changes have a propagation latency of up to this TTL across
         * the fleet — keep it short if you need prompt revocation. */
        LOG_WARN("session cache enabled (%ds): out-of-band revocation / role / tenant "
                 "changes take effect within %ds on this instance", sc_ttl, sc_ttl);
    }
    /* Two independent throttles. CEL_AUTH_RATELIMIT="N/W" (default 10/60) guards the
     * expensive auth endpoints per IP. CEL_API_RATELIMIT="N/W" (default off) throttles
     * the data API + RPC, keyed by user id when authenticated, else IP. "0" disables. */
    {
        int rl_n = 10, rl_w = 60;
        sscanf(env_str("CEL_AUTH_RATELIMIT", "10/60"), "%d/%d", &rl_n, &rl_w);
        g_auth_rl = cel_ratelimit_create(rl_n, rl_w);
        if (g_auth_rl) LOG_INFO("auth rate limit: %d req / %ds per IP", rl_n, rl_w);

        int api_n = 0, api_w = 60;
        sscanf(env_str("CEL_API_RATELIMIT", "0/60"), "%d/%d", &api_n, &api_w);
        g_api_rl = cel_ratelimit_create(api_n, api_w);
        if (g_api_rl) LOG_INFO("api rate limit: %d req / %ds per caller", api_n, api_w);

        cel_http_set_rate_limiters(g_auth_rl, g_api_rl);

        /* Per-recipient outbound-mail throttle (anti mail-bomb via register/resend).
         * CEL_MAIL_RATELIMIT="N/W" caps verification/reset emails per canonical
         * recipient (default 3/3600 = 3 per hour). "0" disables. */
        int mail_n = 3, mail_w = 3600;
        sscanf(env_str("CEL_MAIL_RATELIMIT", "3/3600"), "%d/%d", &mail_n, &mail_w);
        g_mail_rl = cel_ratelimit_create(mail_n, mail_w);
        if (g_mail_rl) LOG_INFO("mail rate limit: %d emails / %ds per recipient", mail_n, mail_w);
        cel_mail_set_ratelimit(g_mail_rl);

        /* Notifications get their OWN, more generous per-recipient budget so app
         * notification volume can't starve the small auth-mail bucket above
         * (re-verify). CEL_NOTIF_RATELIMIT="N/W" (default 60/3600); "0" disables. */
        int notif_n = 60, notif_w = 3600;
        sscanf(env_str("CEL_NOTIF_RATELIMIT", "60/3600"), "%d/%d", &notif_n, &notif_w);
        g_notif_rl = cel_ratelimit_create(notif_n, notif_w);
        if (g_notif_rl) LOG_INFO("notification mail rate limit: %d emails / %ds per recipient", notif_n, notif_w);
        cel_mail_set_notif_ratelimit(g_notif_rl);
    }
    /* Per-account login lockout (opt-in). CEL_AUTH_LOCKOUT="N/W": after N failed
     * password logins within W seconds, lock the account for W seconds. Unset/"0"
     * disables it (the per-IP rate limit is the primary defense). */
    {
        int lk_n = 0, lk_w = 0;
        sscanf(env_str("CEL_AUTH_LOCKOUT", "0"), "%d/%d", &lk_n, &lk_w);
        cel_auth_set_lockout(lk_n, lk_w);
        if (lk_n > 0 && lk_w > 0) LOG_INFO("account lockout: %d fails / %ds per account", lk_n, lk_w);
    }
    /* TOTP 2FA: CEL_MFA=optional enables it (default off = fully inert). Per-user:
     * only users with a confirmed enrollment ever see the second step. */
    {
        const char *m = env_str("CEL_MFA", "off");
        int mode = !strcmp(m, "optional") ? CEL_MFA_MODE_OPTIONAL : CEL_MFA_MODE_OFF;
        cel_mfa_set_mode(mode);
        if (mode != CEL_MFA_MODE_OFF) LOG_INFO("two-factor auth (TOTP): %s", m);
    }
    /* OIDC sign-in: CEL_OAUTH_PROVIDERS=google,apple,... (+ per-provider client id).
     * Off when unset. libcurl is initialised once here for the JWKS fetches. */
    curl_global_init(CURL_GLOBAL_DEFAULT);
    cel_oauth_init();
    /* Outbound email (SMTP via libcurl): inert unless CEL_SMTP_URL + CEL_MAIL_FROM
     * are set. Enables password reset / verification once those land. */
    cel_mailer_init();
    /* NotifChannel: register the email adapter (the SMTP transport above, behind the
     * notification port). The web-push adapter joins it in slice 2. */
    cel_notif_register(&NOTIF_EMAIL);
    /* CORS: CEL_CORS_ORIGINS=<comma list>|* lets browser SPAs on other origins call
     * the API. Off (no CORS headers) when unset. */
    cel_cors_init();
    if (cel_cors_enabled()) LOG_INFO("CORS enabled for %s", env_str("CEL_CORS_ORIGINS", ""));
    /* Cap request bodies before the JSON parser sees them (CPU/memory DoS guard). */
    cel_http_set_max_body((size_t)env_int("CEL_MAX_BODY", 1024 * 1024));
    /* Media uploads carry image bytes and are exempt from the JSON cap; they
     * enforce this larger cap in the handler (stays under portico's 16 MiB). */
    cel_media_set_max((size_t)env_int("CEL_MEDIA_MAX", 8 * 1024 * 1024));

    cel_policy_init(getenv("CEL_POLICY_FILE"));   /* NULL -> built-in role defaults */

    /* App registry + routing (design §4-5). CEL_APPS_DIR set → multi-app: each
     * request's Host resolves to <dir>/<host>/data.db, opened lazily and bound per
     * request (HTTP). Otherwise single-app from CEL_DATA_DB, which becomes the
     * process default (the WS path and boot-time seeding bind it). */
    app_db_global_init();
    cel_apps_init(env_str("CEL_APPS_DIR", ""), env_str("CEL_DATA_DB", "cellar.db"));

    cel_app_t *def = cel_apps_default();   /* the single app (single-app mode) */
    if (def) {
        app_db_set_default(def->db);
        cel_catalog_set_default(def->catalog);
        LOG_INFO("default app: %d table(s)", def->catalog ? def->catalog->ntables : 0);
        /* Seed admin / dev users into the default app's identity tables. */
        cel_apps_enter(def);
        maybe_seed_admin();
        maybe_seed_users();
        cel_apps_leave();
    } else {
        LOG_INFO("multi-app mode — apps open per request by Host; no boot seeding");
    }
    cel_rpc_audit_security_definer();   /* no-op on SQLite; kept for the call site */

    /* Dispatcher with CPU + DB worker pools (DB pool is used once the engine lands). */
    opcode_pool_config_t pools[] = {
        {POOL_CPU, 2, 1000, "cpu"},
        /* POOL_DB thread count is coupled to CEL_APP_CONNS_PER_APP (app_db.h): the
         * pool MUST exceed this, since an /rpc handler holds one conn across its hook
         * while a nested auth primitive acquires a second — see the invariant there. */
        {POOL_DB,  CEL_POOL_DB_THREADS, 1000, "db"},
    };
    g_dispatcher = opcode_dispatcher_create(pools, 2);
    if (!g_dispatcher) {
        LOG_ERROR("failed to create dispatcher");
        logger_shutdown();
        return 1;
    }
    uint32_t reg = opcode_dispatcher_register_bulk(g_dispatcher, HANDLERS, HANDLER_COUNT);
    LOG_INFO("registered %u/%zu handlers", reg, HANDLER_COUNT);

    cel_realtime_init(rt_push, cel_api_rt_recheck_member);   /* push framer + VIA re-authz (M-5) */
    cel_realtime_set_filter(cel_api_rt_filter);              /* the on_realtime() delivery hook */
    cel_realtime_set_session_check(cel_api_rt_session_valid, cel_session_revocation_gen);  /* drop revoked subs (#8) */

    /* WebSocket listener. */
    ws_config_t cfg = {0};
    cfg.port                = (uint16_t)port;
    /* Event threads (review 2026-12 #12): HTTP handlers — SQLite, Argon2, Lua hooks —
     * currently run inline on these, so a slow request stalls its thread's other
     * connections. More threads spread that; default = cores. Clamped so every
     * thread can hold two pool connections (see CEL_APP_CONNS_PER_APP). The real fix,
     * handing HTTP work to a worker pool, needs a deferred-response API in portico. */
    {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        int def = ncpu > 0 ? (int)ncpu : 4;
        int max_threads = CEL_APP_CONNS_PER_APP / 2 - CEL_POOL_DB_THREADS - 1;
        if (def > 16) def = 16;
        int n = env_int("CEL_HTTP_THREADS", def);
        if (n < 1) n = 1;
        if (n > max_threads) {
            LOG_WARN("CEL_HTTP_THREADS=%d exceeds %d (connection pool bound) — clamped", n, max_threads);
            n = max_threads;
        }
        cfg.thread_count = n;
        LOG_INFO("event threads: %d", n);
    }
    cfg.max_connections     = 10000;
    cfg.max_message_size    = CEL_MAX_PAYLOAD;
    cfg.small_buffer_count  = 1024;
    cfg.medium_buffer_count = 512;
    cfg.large_buffer_count  = 128;
    cfg.enable_keepalive    = true;
    cfg.enable_nodelay      = true;
    cfg.backlog             = 512;
    /* Slowloris guard: portico reaps connections still mid-handshake / mid-headers
     * after this many seconds (CEL_HEADER_TIMEOUT, default 15). */
    cfg.handshake_timeout   = (uint32_t)env_int("CEL_HEADER_TIMEOUT", 15);
    /* WebSocket keepalive: once a connection has been idle for ping_interval seconds,
     * portico sends a PING; if no PONG (or any frame) arrives within pong_timeout it
     * reaps the connection. Keeps idle realtime sockets warm through proxies/NAT and,
     * more importantly, detects half-open/dead peers (a slept/backgrounded browser)
     * instead of leaking zombie connections — and surfaces the close so the client
     * reconnects. Browsers auto-reply to PINGs, so healthy clients are never reaped.
     * Set CEL_WS_PING_INTERVAL=0 to disable. */
    cfg.ping_interval       = (uint32_t)env_int("CEL_WS_PING_INTERVAL", 30);
    cfg.pong_timeout        = (uint32_t)env_int("CEL_WS_PONG_TIMEOUT", 10);

    /* TLS: set CEL_TLS_CERT + CEL_TLS_KEY (PEM paths) to serve HTTPS/WSS directly
     * — no nginx needed. Both must be set; portico fails closed otherwise. */
    cfg.tls_cert_file = getenv("CEL_TLS_CERT");
    cfg.tls_key_file  = getenv("CEL_TLS_KEY");
    /* Behind a reverse proxy you control, set CEL_TRUST_PROXY=1 so the client IP
     * (for rate limiting / audit) comes from X-Real-IP / X-Forwarded-For. */
    cfg.trust_proxy   = env_int("CEL_TRUST_PROXY", 0) != 0;
    g_trust_proxy     = cfg.trust_proxy;
    bool tls_on       = cfg.tls_cert_file && cfg.tls_key_file;

    g_server = ws_server_create(&cfg);
    if (!g_server) {
        LOG_ERROR("failed to create WebSocket server");
        opcode_dispatcher_destroy(g_dispatcher);
        logger_shutdown();
        return 1;
    }

    ws_callbacks_t cb = {0};
    cb.on_connect        = on_connect;
    cb.on_disconnect     = on_disconnect;
    cb.on_binary_message = on_binary_message;
    cb.on_http_request   = cel_http_router;   /* REST front door (same engine) */

    if (ws_server_start(g_server, &cb) != 0) {
        LOG_ERROR("failed to start WebSocket server");
        ws_server_destroy(g_server);
        opcode_dispatcher_destroy(g_dispatcher);
        logger_shutdown();
        return 1;
    }

    LOG_INFO("%s + %s on %s://0.0.0.0:%d/  (admin UI at /, REST under /api)",
             tls_on ? "HTTPS" : "HTTP", tls_on ? "WSS" : "WS",
             tls_on ? "https" : "http", port);
    LOG_INFO("ready. ctrl-c to stop.");

    /* Background job worker: runs each app's due jobs on a timer (expiry sweep,
     * alerts, rollups). CEL_JOBS_INTERVAL=0 disables it. */
    cel_worker_start((int)env_int("CEL_JOBS_INTERVAL", 30));

    while (g_running) pause();

    LOG_INFO("shutting down...");
    cel_worker_stop();            /* stop the worker before tearing down apps */
    ws_server_destroy(g_server);
    cel_realtime_cleanup();
    opcode_dispatcher_destroy(g_dispatcher);
    cel_apps_shutdown();          /* frees the per-app catalogs */
    cel_session_cache_cleanup();
    cel_ratelimit_destroy(g_mail_rl);
    cel_ratelimit_destroy(g_notif_rl);
    cel_ratelimit_destroy(g_auth_rl);
    cel_ratelimit_destroy(g_api_rl);
    cel_oauth_cleanup();
    curl_global_cleanup();
    cel_policy_cleanup();
    app_db_global_shutdown();
    logger_shutdown();
    return 0;
}

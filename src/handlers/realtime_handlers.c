#include "realtime_handlers.h"
#include "respond.h"
#include "engine/api.h"
#include "engine/policy.h"
#include "engine/realtime.h"
#include "engine/cel_apps.h"

#include <stdint.h>
#include <cjson/cJSON.h>
#include <time.h>
#include "core/password.h"        /* cel_token_hash */
#include "core/session_cache.h"   /* cel_session_revocation_gen */

/* The connection fd is stashed in ctx->user_data by the frame dispatcher. */
static int ctx_fd(const opcode_context_t *ctx) { return (int)(intptr_t)ctx->user_data; }

handler_result_t cel_handle_subscribe(opcode_context_t *ctx) {
    cJSON *req = cJSON_ParseWithLength((const char *)ctx->data, ctx->data_size);
    if (!req) return cel_respond_error(ctx, "invalid JSON");

    cel_apps_enter((cel_app_t *)ctx->callback_data);   /* the request's app (resolved by Host) */
    const cJSON *tk = cJSON_GetObjectItemCaseSensitive(req, "token");
    /* Read the revocation generation BEFORE verifying the token, so a revocation
     * racing this subscribe is seen by the first publish's re-check (#8). */
    unsigned long gen = cel_session_revocation_gen();
    cel_identity_t who;
    cel_identity_from_token(cJSON_IsString(tk) ? tk->valuestring : NULL, &who);

    cel_subscription_t sub;
    char err[256] = {0};
    int status = cel_api_authorize_subscription(&who, req, &sub, err, sizeof err);
    if (status == 200) {
        if (cel_token_hash(tk->valuestring, sub.session_hash, sizeof sub.session_hash) != 0)
            sub.session_hash[0] = '\0';
        sub.auth_gen = gen;
        sub.auth_checked = (long)time(NULL);
    }
    cJSON_Delete(req);
    cel_apps_leave();
    if (status != 200) return cel_respond_error(ctx, err[0] ? err : "subscribe denied");

    if (cel_realtime_subscribe(ctx_fd(ctx), &sub) != 0)
        return cel_respond_error(ctx, "subscribe failed");

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "status", "ok");
    cJSON_AddStringToObject(o, "subscribed", sub.table);
    return cel_respond_json(ctx, o, false);
}

handler_result_t cel_handle_unsubscribe(opcode_context_t *ctx) {
    cJSON *req = cJSON_ParseWithLength((const char *)ctx->data, ctx->data_size);
    if (!req) return cel_respond_error(ctx, "invalid JSON");
    const cJSON *tbl = cJSON_GetObjectItemCaseSensitive(req, "table");
    if (!cJSON_IsString(tbl)) { cJSON_Delete(req); return cel_respond_error(ctx, "table required"); }

    cel_realtime_unsubscribe(ctx_fd(ctx), tbl->valuestring);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "status", "ok");
    cJSON_AddStringToObject(o, "unsubscribed", tbl->valuestring);
    cJSON_Delete(req);
    return cel_respond_json(ctx, o, false);
}

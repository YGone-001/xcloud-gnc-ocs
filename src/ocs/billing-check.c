/*
 * Copyright (C) 2026 by YGone
 *
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * Billing-check JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/billing-check
 * query: ?imsi=417010000000003  (optional, single subscriber check)
 *
 * curl -s "http://127.0.0.17:9090/billing-check" | jq .
 * curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq .
 */

#include <string.h>
#include <stdbool.h>
#include <time.h>

#include "ogs-core.h"
#include "ocs-context.h"
#include "ocs-db.h"
#include "billing-check.h"

#include "sbi/openapi/external/cJSON.h"

#include <mongoc/mongoc.h>
#include <microhttpd.h>

/* Max error items to include per check */
#define MAX_ERROR_ITEMS 20

/* Max balances/subscribers to check */
#define MAX_CHECK_RECORDS 1024

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

/* Get current UTC time as ISO 8601 string */
static void get_iso_now(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* Helper: read int64 from bson doc (handles both int32 and int64) */
static int64_t bson_get_int64(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field)) {
        if (BSON_ITER_HOLDS_INT64(&iter))
            return bson_iter_int64(&iter);
        if (BSON_ITER_HOLDS_INT32(&iter))
            return bson_iter_int32(&iter);
    }
    return 0;
}

/* Helper: read string from bson doc, return empty string if missing */
static const char *bson_get_utf8(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_UTF8(&iter))
        return bson_iter_utf8(&iter, NULL);
    return "";
}

/* Helper: read bool from bson doc */
static bool bson_get_bool(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_BOOL(&iter))
        return bson_iter_bool(&iter);
    return false;
}

/*
 * Check result tracking
 */
typedef struct {
    int errors;
    int warnings;
    cJSON *items;  /* error detail array, may be NULL */
} check_result_t;

static void check_init(check_result_t *r)
{
    r->errors = 0;
    r->warnings = 0;
    r->items = NULL;
}

static void check_add_error(check_result_t *r, cJSON *item)
{
    r->errors++;
    if (!r->items)
        r->items = cJSON_CreateArray();
    if (r->items && cJSON_GetArraySize(r->items) < MAX_ERROR_ITEMS)
        cJSON_AddItemToArray(r->items, item);
    else
        cJSON_Delete(item);
}

static void check_add_warning(check_result_t *r, cJSON *item)
{
    r->warnings++;
    if (!r->items)
        r->items = cJSON_CreateArray();
    if (r->items && cJSON_GetArraySize(r->items) < MAX_ERROR_ITEMS)
        cJSON_AddItemToArray(r->items, item);
    else
        cJSON_Delete(item);
}

/*
 * Check 1: Balance invariant
 * data_total == data_used + data_reserved + data_available
 */
static void check_balance_invariant(const char *imsi_filter, check_result_t *r)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    int checked = 0;

    if (imsi_filter && *imsi_filter)
        query = BCON_NEW("imsi", BCON_UTF8(imsi_filter));
    else
        query = bson_new();

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_balance_coll(), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        checked++;
        int64_t total = bson_get_int64(doc, "data_total");
        int64_t used = bson_get_int64(doc, "data_used");
        int64_t reserved = bson_get_int64(doc, "data_reserved");
        int64_t available = bson_get_int64(doc, "data_available");
        int64_t sum = used + reserved + available;
        const char *doc_imsi = bson_get_utf8(doc, "imsi");

        /* Voice balance fields (may not exist on old records) */
        int64_t vtotal = bson_get_int64(doc, "voice_total");
        int64_t vused = bson_get_int64(doc, "voice_used");
        int64_t vreserved = bson_get_int64(doc, "voice_reserved");
        int64_t vavailable = bson_get_int64(doc, "voice_available");
        int64_t vsum = vused + vreserved + vavailable;

        /* Data balance invariant */
        if (total != sum) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddNumberToObject(item, "data_total", (double)total);
            cJSON_AddNumberToObject(item, "data_used", (double)used);
            cJSON_AddNumberToObject(item, "data_reserved", (double)reserved);
            cJSON_AddNumberToObject(item, "data_available", (double)available);
            cJSON_AddNumberToObject(item, "delta", (double)(total - sum));
            check_add_error(r, item);
        }
        if (used < 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "data_used < 0");
            cJSON_AddNumberToObject(item, "value", (double)used);
            check_add_error(r, item);
        }
        if (reserved < 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "data_reserved < 0");
            cJSON_AddNumberToObject(item, "value", (double)reserved);
            check_add_error(r, item);
        }
        if (available < 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "data_available < 0");
            cJSON_AddNumberToObject(item, "value", (double)available);
            check_add_error(r, item);
        }

        /* Voice balance invariant (only check if voice_total > 0) */
        if (vtotal > 0 && vtotal != vsum) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddNumberToObject(item, "voice_total", (double)vtotal);
            cJSON_AddNumberToObject(item, "voice_used", (double)vused);
            cJSON_AddNumberToObject(item, "voice_reserved", (double)vreserved);
            cJSON_AddNumberToObject(item, "voice_available", (double)vavailable);
            cJSON_AddNumberToObject(item, "delta", (double)(vtotal - vsum));
            check_add_error(r, item);
        }
        if (vtotal > 0 && vused < 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "voice_used < 0");
            cJSON_AddNumberToObject(item, "value", (double)vused);
            check_add_error(r, item);
        }
        if (vtotal > 0 && vreserved < 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "voice_reserved < 0");
            cJSON_AddNumberToObject(item, "value", (double)vreserved);
            check_add_error(r, item);
        }
        if (vtotal > 0 && vavailable < 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "voice_available < 0");
            cJSON_AddNumberToObject(item, "value", (double)vavailable);
            check_add_error(r, item);
        }

        /* SMS balance fields (may not exist on old records) */
        int64_t stotal = bson_get_int64(doc, "sms_total");
        int64_t sused = bson_get_int64(doc, "sms_used");
        int64_t savailable = bson_get_int64(doc, "sms_available");
        int64_t ssum = sused + savailable;

        /* SMS balance invariant (only check if sms_total > 0) */
        if (stotal > 0 && stotal != ssum) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddNumberToObject(item, "sms_total", (double)stotal);
            cJSON_AddNumberToObject(item, "sms_used", (double)sused);
            cJSON_AddNumberToObject(item, "sms_available", (double)savailable);
            cJSON_AddNumberToObject(item, "delta", (double)(stotal - ssum));
            check_add_error(r, item);
        }
        if (stotal > 0 && sused < 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "sms_used < 0");
            cJSON_AddNumberToObject(item, "value", (double)sused);
            check_add_error(r, item);
        }
        if (stotal > 0 && savailable < 0) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "sms_available < 0");
            cJSON_AddNumberToObject(item, "value", (double)savailable);
            check_add_error(r, item);
        }
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);

    if (r->errors == 0) {
        char detail[64];
        snprintf(detail, sizeof(detail), "%d balances checked", checked);
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "detail", detail);
        /* just informational, no error */
        cJSON_Delete(item);
    }
}

/*
 * Check 2: Subscriber / balance correspondence
 */
static void check_subscriber_balance(const char *imsi_filter, check_result_t *r)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *sub_query = NULL;
    bson_t *bal_query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    int sub_count = 0, bal_count = 0;

    /* Check: active subscriber has balance */
    if (imsi_filter && *imsi_filter) {
        sub_query = BCON_NEW("imsi", BCON_UTF8(imsi_filter),
                             "status", BCON_UTF8("active"));
        bal_query = BCON_NEW("imsi", BCON_UTF8(imsi_filter));
    } else {
        sub_query = BCON_NEW("status", BCON_UTF8("active"));
        bal_query = bson_new();
    }

    ogs_thread_mutex_lock(&ctx->db_lock);

    /* Collect all active subscriber IMSIs and check against balances */
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_subscriber_coll(), sub_query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        sub_count++;
        const char *doc_imsi = bson_get_utf8(doc, "imsi");

        /* Check if balance exists for this IMSI */
        bson_t *bal_check = BCON_NEW("imsi", BCON_UTF8(doc_imsi));
        mongoc_cursor_t *bal_cur = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)ocs_db_get_balance_coll(), bal_check, NULL, NULL);
        const bson_t *bal_doc = NULL;
        bool found = mongoc_cursor_next(bal_cur, &bal_doc);
        mongoc_cursor_destroy(bal_cur);
        bson_destroy(bal_check);

        if (!found) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "active subscriber has no balance");
            check_add_error(r, item);
        }
    }
    mongoc_cursor_destroy(cursor);

    /* Check: balance has active subscriber */
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_balance_coll(), bal_query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        bal_count++;
        const char *doc_imsi = bson_get_utf8(doc, "imsi");

        bson_t *sub_check = BCON_NEW("imsi", BCON_UTF8(doc_imsi),
                                      "status", BCON_UTF8("active"));
        mongoc_cursor_t *sub_cur = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)ocs_db_get_subscriber_coll(), sub_check, NULL, NULL);
        const bson_t *sub_doc = NULL;
        bool found = mongoc_cursor_next(sub_cur, &sub_doc);
        mongoc_cursor_destroy(sub_cur);
        bson_destroy(sub_check);

        if (!found) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddStringToObject(item, "issue", "balance has no active subscriber");
            check_add_warning(r, item);
        }
    }
    mongoc_cursor_destroy(cursor);

    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(sub_query);
    bson_destroy(bal_query);
}

/*
 * Check 3: Active reservation has active session
 */
static void check_active_reservation_session(const char *imsi_filter, check_result_t *r)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    int checked = 0;

    if (imsi_filter && *imsi_filter)
        query = BCON_NEW("state", BCON_UTF8("active"),
                         "imsi", BCON_UTF8(imsi_filter));
    else
        query = BCON_NEW("state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_reservation_coll(), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        checked++;
        const char *sid = bson_get_utf8(doc, "session_id");
        const char *apn = bson_get_utf8(doc, "apn");

        bson_t *sess_check = BCON_NEW("session_id", BCON_UTF8(sid),
                                       "state", BCON_UTF8("active"));
        mongoc_cursor_t *sess_cur = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)ocs_db_get_session_coll(), sess_check, NULL, NULL);
        const bson_t *sess_doc = NULL;
        bool found = mongoc_cursor_next(sess_cur, &sess_doc);
        mongoc_cursor_destroy(sess_cur);
        bson_destroy(sess_check);

        if (!found) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "session_id", sid);
            cJSON_AddStringToObject(item, "apn", apn);
            cJSON_AddStringToObject(item, "issue", "active reservation but session not active");
            check_add_error(r, item);
        }
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
}

/*
 * Check 4: Closed session has no active reservation
 */
static void check_closed_session_reservation(const char *imsi_filter, check_result_t *r)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    int checked = 0;

    if (imsi_filter && *imsi_filter)
        query = BCON_NEW("state", BCON_UTF8("closed"),
                         "imsi", BCON_UTF8(imsi_filter));
    else
        query = BCON_NEW("state", BCON_UTF8("closed"));

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_session_coll(), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        checked++;
        const char *sid = bson_get_utf8(doc, "session_id");

        bson_t *res_check = BCON_NEW("session_id", BCON_UTF8(sid),
                                      "state", BCON_UTF8("active"));
        mongoc_cursor_t *res_cur = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)ocs_db_get_reservation_coll(), res_check, NULL, NULL);
        const bson_t *res_doc = NULL;
        bool found = mongoc_cursor_next(res_cur, &res_doc);
        const char *res_apn = found ? bson_get_utf8(res_doc, "apn") : "";
        mongoc_cursor_destroy(res_cur);
        bson_destroy(res_check);

        if (found) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "session_id", sid);
            cJSON_AddStringToObject(item, "apn", res_apn);
            cJSON_AddStringToObject(item, "issue", "closed session has active reservation");
            check_add_error(r, item);
        }
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
}

/*
 * Check 5: Reservation sum matches balance.data_reserved
 */
static void check_reservation_sum(const char *imsi_filter, check_result_t *r)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    int checked = 0;

    if (imsi_filter && *imsi_filter)
        query = BCON_NEW("imsi", BCON_UTF8(imsi_filter));
    else
        query = bson_new();

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_balance_coll(), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        checked++;
        const char *doc_imsi = bson_get_utf8(doc, "imsi");
        int64_t balance_reserved = bson_get_int64(doc, "data_reserved");

        /* Aggregate sum of reserved_octets for active reservations */
        bson_t *match = BCON_NEW("$match",
                "{", "imsi", BCON_UTF8(doc_imsi),
                     "state", BCON_UTF8("active"), "}");
        bson_t *group = BCON_NEW("$group",
                "{", "_id", BCON_NULL,
                     "total", "{", "$sum", BCON_UTF8("$reserved_octets"), "}", "}");
        bson_t *pipeline = BCON_NEW("pipeline", "[",
                BCON_DOCUMENT(match), BCON_DOCUMENT(group), "]");

        int64_t active_sum = 0;
        mongoc_cursor_t *agg_cur = mongoc_collection_aggregate(
                (mongoc_collection_t *)ocs_db_get_reservation_coll(),
                MONGOC_QUERY_NONE, pipeline, NULL, NULL);
        const bson_t *agg_doc = NULL;
        if (mongoc_cursor_next(agg_cur, &agg_doc)) {
            bson_iter_t iter;
            if (bson_iter_init_find(&iter, agg_doc, "total") &&
                BSON_ITER_HOLDS_INT64(&iter))
                active_sum = bson_iter_int64(&iter);
        }
        mongoc_cursor_destroy(agg_cur);

        bson_destroy(pipeline);
        bson_destroy(group);
        bson_destroy(match);

        if (active_sum != balance_reserved) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "imsi", doc_imsi);
            cJSON_AddNumberToObject(item, "balance_reserved", (double)balance_reserved);
            cJSON_AddNumberToObject(item, "active_reserved_sum", (double)active_sum);
            cJSON_AddNumberToObject(item, "delta", (double)(balance_reserved - active_sum));
            check_add_error(r, item);
        }
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
}

/*
 * Check 6: Usage records idempotency uniqueness
 */
static void check_usage_idempotency(const char *imsi_filter, check_result_t *r)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *match_stage = NULL;
    bson_t *group_stage = NULL;
    bson_t *match2_stage = NULL;
    bson_t *pipeline = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int dupes = 0;

    if (imsi_filter && *imsi_filter)
        match_stage = BCON_NEW("$match", "{", "imsi", BCON_UTF8(imsi_filter), "}");
    else
        match_stage = BCON_NEW("$match", "{", "}");

    group_stage = BCON_NEW("$group",
            "{", "_id", "{",
                     "session_id", "$session_id",
                     "cc_request_type", "$cc_request_type",
                     "cc_request_number", "$cc_request_number",
                 "}",
                 "count", "{", "$sum", BCON_INT32(1), "}",
            "}");
    match2_stage = BCON_NEW("$match", "{", "count", "{", "$gt", BCON_INT32(1), "}", "}");

    pipeline = BCON_NEW("pipeline", "[",
            BCON_DOCUMENT(match_stage),
            BCON_DOCUMENT(group_stage),
            BCON_DOCUMENT(match2_stage),
            "]");

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_aggregate(
            (mongoc_collection_t *)ocs_db_get_usage_coll(),
            MONGOC_QUERY_NONE, pipeline, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        dupes++;
        bson_iter_t id_iter;
        const char *sid = "";
        const char *ccrt = "";
        int ccrn = 0;

        if (bson_iter_init_find(&iter, doc, "_id") &&
            BSON_ITER_HOLDS_DOCUMENT(&iter) &&
            bson_iter_recurse(&iter, &id_iter)) {
            while (bson_iter_next(&id_iter)) {
                const char *key = bson_iter_key(&id_iter);
                if (strcmp(key, "session_id") == 0 && BSON_ITER_HOLDS_UTF8(&id_iter))
                    sid = bson_iter_utf8(&id_iter, NULL);
                else if (strcmp(key, "cc_request_type") == 0 && BSON_ITER_HOLDS_UTF8(&id_iter))
                    ccrt = bson_iter_utf8(&id_iter, NULL);
                else if (strcmp(key, "cc_request_number") == 0 && BSON_ITER_HOLDS_INT32(&id_iter))
                    ccrn = bson_iter_int32(&id_iter);
            }
        }

        int64_t count = 0;
        if (bson_iter_init_find(&iter, doc, "count") && BSON_ITER_HOLDS_INT64(&iter))
            count = bson_iter_int64(&iter);

        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "session_id", sid);
        cJSON_AddStringToObject(item, "cc_request_type", ccrt);
        cJSON_AddNumberToObject(item, "cc_request_number", (double)ccrn);
        cJSON_AddNumberToObject(item, "count", (double)count);
        check_add_error(r, item);
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(match_stage);
    bson_destroy(group_stage);
    bson_destroy(match2_stage);
    bson_destroy(pipeline);
}

/*
 * Check 7: Reservation idempotency uniqueness
 */
static void check_reservation_idempotency(const char *imsi_filter, check_result_t *r)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *match_stage = NULL;
    bson_t *group_stage = NULL;
    bson_t *match2_stage = NULL;
    bson_t *pipeline = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int dupes = 0;

    if (imsi_filter && *imsi_filter)
        match_stage = BCON_NEW("$match", "{", "imsi", BCON_UTF8(imsi_filter), "}");
    else
        match_stage = BCON_NEW("$match", "{", "}");

    group_stage = BCON_NEW("$group",
            "{", "_id", "{",
                     "session_id", "$session_id",
                     "apn", "$apn",
                     "grant_cc_request_type", "$grant_cc_request_type",
                     "grant_cc_request_number", "$grant_cc_request_number",
                 "}",
                 "count", "{", "$sum", BCON_INT32(1), "}",
            "}");
    match2_stage = BCON_NEW("$match", "{", "count", "{", "$gt", BCON_INT32(1), "}", "}");

    pipeline = BCON_NEW("pipeline", "[",
            BCON_DOCUMENT(match_stage),
            BCON_DOCUMENT(group_stage),
            BCON_DOCUMENT(match2_stage),
            "]");

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_aggregate(
            (mongoc_collection_t *)ocs_db_get_reservation_coll(),
            MONGOC_QUERY_NONE, pipeline, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        dupes++;
        bson_iter_t id_iter;
        const char *sid = "";
        const char *apn = "";
        const char *gcrt = "";
        int gcrn = 0;

        if (bson_iter_init_find(&iter, doc, "_id") &&
            BSON_ITER_HOLDS_DOCUMENT(&iter) &&
            bson_iter_recurse(&iter, &id_iter)) {
            while (bson_iter_next(&id_iter)) {
                const char *key = bson_iter_key(&id_iter);
                if (strcmp(key, "session_id") == 0 && BSON_ITER_HOLDS_UTF8(&id_iter))
                    sid = bson_iter_utf8(&id_iter, NULL);
                else if (strcmp(key, "apn") == 0 && BSON_ITER_HOLDS_UTF8(&id_iter))
                    apn = bson_iter_utf8(&id_iter, NULL);
                else if (strcmp(key, "grant_cc_request_type") == 0 && BSON_ITER_HOLDS_UTF8(&id_iter))
                    gcrt = bson_iter_utf8(&id_iter, NULL);
                else if (strcmp(key, "grant_cc_request_number") == 0 && BSON_ITER_HOLDS_INT32(&id_iter))
                    gcrn = bson_iter_int32(&id_iter);
            }
        }

        int64_t count = 0;
        if (bson_iter_init_find(&iter, doc, "count") && BSON_ITER_HOLDS_INT64(&iter))
            count = bson_iter_int64(&iter);

        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "session_id", sid);
        cJSON_AddStringToObject(item, "apn", apn);
        cJSON_AddStringToObject(item, "grant_cc_request_type", gcrt);
        cJSON_AddNumberToObject(item, "grant_cc_request_number", (double)gcrn);
        cJSON_AddNumberToObject(item, "count", (double)count);
        check_add_error(r, item);
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(match_stage);
    bson_destroy(group_stage);
    bson_destroy(match2_stage);
    bson_destroy(pipeline);
}

/*
 * Check 8: IMS APN charged check
 */
static void check_ims_apn_free(const char *imsi_filter, check_result_t *r)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    int usage_ok = 0, usage_err = 0;

    /* Check IMS usage records */
    if (imsi_filter && *imsi_filter)
        query = BCON_NEW("apn", BCON_UTF8("ims"), "imsi", BCON_UTF8(imsi_filter));
    else
        query = BCON_NEW("apn", BCON_UTF8("ims"));

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_usage_coll(), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        const char *ct = bson_get_utf8(doc, "charging_type");
        bool charged = bson_get_bool(doc, "charged");

        if (strcmp(ct, "free") == 0 && charged) {
            usage_err++;
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "session_id", bson_get_utf8(doc, "session_id"));
            bson_iter_t ccn_iter;
            int ccn = 0;
            if (bson_iter_init_find(&ccn_iter, doc, "cc_request_number") &&
                BSON_ITER_HOLDS_INT32(&ccn_iter))
                ccn = bson_iter_int32(&ccn_iter);
            cJSON_AddNumberToObject(item, "cc_request_number", (double)ccn);
            cJSON_AddStringToObject(item, "issue", "apn=ims charging_type=free but charged=true");
            check_add_error(r, item);
        } else {
            usage_ok++;
        }
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);

    /* Check IMS reservations (should not exist) */
    if (imsi_filter && *imsi_filter)
        query = BCON_NEW("apn", BCON_UTF8("ims"), "imsi", BCON_UTF8(imsi_filter));
    else
        query = BCON_NEW("apn", BCON_UTF8("ims"));

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)ocs_db_get_reservation_coll(), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "session_id", bson_get_utf8(doc, "session_id"));
        cJSON_AddStringToObject(item, "issue", "apn=ims reservation should not exist");
        check_add_error(r, item);
    }
    mongoc_cursor_destroy(cursor);

    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
}

/*
 * Main billing-check endpoint
 */
size_t ocs_dump_billing_check(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Read optional IMSI filter */
    const char *imsi = NULL;
    if (connection)
        imsi = get_query_param(connection, "imsi");
    if (imsi && !*imsi) imsi = NULL;

    /* Build response */
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    cJSON *check_obj = cJSON_CreateObject();
    if (!check_obj) { cJSON_Delete(root); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    /* Scope */
    cJSON *scope = cJSON_CreateObject();
    if (scope) {
        if (imsi)
            cJSON_AddStringToObject(scope, "imsi", imsi);
        else
            cJSON_AddStringToObject(scope, "imsi", "all");
        cJSON_AddItemToObjectCS(check_obj, "scope", scope);
    }

    cJSON *checks = cJSON_CreateArray();
    if (!checks) { cJSON_Delete(check_obj); cJSON_Delete(root); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    int total_errors = 0;
    int total_warnings = 0;

    /* Run each check */
    struct {
        const char *name;
        void (*fn)(const char *, check_result_t *);
    } check_list[] = {
        { "balance_invariant", check_balance_invariant },
        { "subscriber_balance", check_subscriber_balance },
        { "active_reservation_session", check_active_reservation_session },
        { "closed_session_no_active_reservation", check_closed_session_reservation },
        { "reservation_sum", check_reservation_sum },
        { "usage_idempotency", check_usage_idempotency },
        { "reservation_idempotency", check_reservation_idempotency },
        { "ims_apn_free", check_ims_apn_free },
    };
    int num_checks = sizeof(check_list) / sizeof(check_list[0]);

    for (int i = 0; i < num_checks; i++) {
        check_result_t cr;
        check_init(&cr);

        check_list[i].fn(imsi, &cr);

        total_errors += cr.errors;
        total_warnings += cr.warnings;

        cJSON *check_entry = cJSON_CreateObject();
        if (check_entry) {
            cJSON_AddStringToObject(check_entry, "name", check_list[i].name);
            cJSON_AddStringToObject(check_entry, "status",
                    cr.errors > 0 ? "error" : "ok");
            cJSON_AddNumberToObject(check_entry, "errors", (double)cr.errors);
            cJSON_AddNumberToObject(check_entry, "warnings", (double)cr.warnings);

            if (cr.items && cJSON_GetArraySize(cr.items) > 0) {
                cJSON_AddItemToObjectCS(check_entry, "items", cr.items);
            } else if (cr.items) {
                cJSON_Delete(cr.items);
            }

            cJSON_AddItemToArray(checks, check_entry);
        }
    }

    char now[32];
    get_iso_now(now, sizeof(now));

    cJSON_AddBoolToObject(check_obj, "ok", total_errors == 0);
    cJSON_AddNumberToObject(check_obj, "errors", (double)total_errors);
    cJSON_AddNumberToObject(check_obj, "warnings", (double)total_warnings);
    cJSON_AddItemToObjectCS(check_obj, "checks", checks);
    cJSON_AddStringToObject(check_obj, "generated_at", now);

    cJSON_AddItemToObjectCS(root, "billing_check", check_obj);

    /* Finalize to buffer */
    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (!json_str) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t len = strlen(json_str);
    if (len >= buflen) {
        len = buflen - 1;
        memcpy(buf, json_str, len);
        buf[len] = '\0';
    } else {
        memcpy(buf, json_str, len + 1);
    }
    ogs_free(json_str);

    return len;
}

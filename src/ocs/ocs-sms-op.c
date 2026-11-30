/*
 * Copyright (C) 2026 by YGone
 *
 * SMS event charging operation ledger — see ocs-sms-op.h.
 */

#include "ogs-core.h"
#include "ogs-dbi.h"

#include "ocs-context.h"
#include "ocs-db.h"
#include "ocs-sms-op.h"

#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

#define SMS_OP_COLLECTION       "ocs_charging_operations"
#define SMS_PENDING_FIELD       "sms_pending_debits"

/* Record the decision for the caller (optional out-parameter). */
#define SET_HOW(v) do { if (how) *how = (v); } while (0)

static void iso8601_now(char *buf, size_t len)
{
    time_t now;
    struct tm tm;

    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

const char *ocs_sms_op_state_name(ocs_sms_op_state_t state)
{
    switch (state) {
    case OCS_SMS_OP_REGISTERED:         return "REGISTERED";
    case OCS_SMS_OP_DEBITED:            return "DEBITED";
    case OCS_SMS_OP_COMPLETE:           return "COMPLETE";
    case OCS_SMS_OP_COMPENSATING:       return "COMPENSATING";
    case OCS_SMS_OP_COMPENSATED:        return "COMPENSATED";
    case OCS_SMS_OP_REJECTED:           return "REJECTED";
    case OCS_SMS_OP_RECOVERY_REQUIRED:  return "RECOVERY_REQUIRED";
    default:                            return "UNKNOWN";
    }
}

static ocs_sms_op_state_t state_from_name(const char *name)
{
    if (!name) return OCS_SMS_OP_REGISTERED;

    if (!strcmp(name, "DEBITED"))            return OCS_SMS_OP_DEBITED;
    if (!strcmp(name, "COMPLETE"))           return OCS_SMS_OP_COMPLETE;
    if (!strcmp(name, "COMPENSATING"))       return OCS_SMS_OP_COMPENSATING;
    if (!strcmp(name, "COMPENSATED"))        return OCS_SMS_OP_COMPENSATED;
    if (!strcmp(name, "REJECTED"))           return OCS_SMS_OP_REJECTED;
    if (!strcmp(name, "RECOVERY_REQUIRED"))  return OCS_SMS_OP_RECOVERY_REQUIRED;
    return OCS_SMS_OP_REGISTERED;
}

static mongoc_collection_t *op_coll(void)
{
    static mongoc_collection_t *coll = NULL;

    if (coll) return coll;

    coll = mongoc_client_get_collection(
            (mongoc_client_t *)ogs_mongoc()->client,
            ogs_mongoc()->name, SMS_OP_COLLECTION);
    return coll;
}

void ocs_sms_op_make_id(const char *imsi, const char *session_id,
        int cc_request_type, int cc_request_number,
        char out[OCS_SMS_OP_ID_LEN])
{
    ogs_sha256_ctx ctx;
    uint8_t digest[OGS_SHA256_DIGEST_SIZE];
    char key[1024];
    int i;

    snprintf(key, sizeof(key), "sms|%s|%s|%d|%d",
            imsi ? imsi : "", session_id ? session_id : "",
            cc_request_type, cc_request_number);

    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)key, (uint32_t)strlen(key));
    ogs_sha256_final(&ctx, digest);

    for (i = 0; i < OGS_SHA256_DIGEST_SIZE; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
}

static int read_op_state(const char *id, bson_t *doc_out, bool *found)
{
    mongoc_collection_t *coll = op_coll();
    mongoc_cursor_t *cursor;
    bson_t *query;
    const bson_t *doc;
    bson_error_t error;

    *found = false;

    query = BCON_NEW("_id", BCON_UTF8(id));
    cursor = mongoc_collection_find_with_opts(coll, query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        if (doc_out) bson_copy_to(doc, doc_out);
        *found = true;
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[sms-op] read failed id=%s error=%s", id, error.message);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        return OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return OGS_OK;
}

static ocs_sms_op_state_t op_doc_state(const bson_t *doc)
{
    bson_iter_t iter;

    if (bson_iter_init_find(&iter, doc, "state") && BSON_ITER_HOLDS_UTF8(&iter))
        return state_from_name(bson_iter_utf8(&iter, NULL));
    return OCS_SMS_OP_REGISTERED;
}

static int64_t op_doc_attempts(const bson_t *doc)
{
    bson_iter_t iter;

    if (bson_iter_init_find(&iter, doc, "attempts") &&
        BSON_ITER_HOLDS_NUMBER(&iter))
        return bson_iter_as_int64(&iter);
    return 0;
}

/* Refresh op->state/attempts from the ledger document. */
static int op_refresh(ocs_sms_op_t *op)
{
    bson_t doc = BSON_INITIALIZER;
    bool found = false;
    int rc;

    rc = read_op_state(op->id, &doc, &found);
    if (rc != OGS_OK) return OGS_ERROR;

    if (found) {
        op->state = op_doc_state(&doc);
        op->attempts = op_doc_attempts(&doc);
    }
    bson_destroy(&doc);
    return found ? OGS_OK : OGS_ERROR;
}

int ocs_sms_op_begin(ocs_sms_op_t *op, ocs_sms_op_begin_t *how)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll = op_coll();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];
    const char *type_str;

    if (!op) return OGS_ERROR;

    if (!op->imsi[0] || !op->count)
        return OGS_ERROR;

    ocs_sms_op_make_id(op->imsi, op->session_id, op->cc_request_type,
            op->cc_request_number, op->id);

    switch (op->cc_request_type) {
    case 1: type_str = "INITIAL"; break;
    case 2: type_str = "UPDATE"; break;
    case 3: type_str = "TERMINATION"; break;
    case 4: type_str = "EVENT"; break;
    default: type_str = "UNKNOWN"; break;
    }

    iso8601_now(timestamp, sizeof(timestamp));

    doc = BCON_NEW(
            "_id", BCON_UTF8(op->id),
            "op_type", BCON_UTF8("sms_event"),
            "imsi", BCON_UTF8(op->imsi),
            "session_id", BCON_UTF8(op->session_id),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32(op->cc_request_number),
            "count", BCON_INT64(op->count),
            "state", BCON_UTF8("REGISTERED"),
            "attempts", BCON_INT64(1),
            "created_at", BCON_UTF8(timestamp),
            "updated_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (mongoc_collection_insert(coll, MONGOC_INSERT_NONE, doc, NULL, &error)) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(doc);
        op->state = OCS_SMS_OP_REGISTERED;
        op->attempts = 1;
        SET_HOW(OCS_SMS_OP_BEGIN_NEW);
        ogs_info("[sms-op] registered id=%s imsi=%s session=%s req=%d",
                op->id, op->imsi, op->session_id, op->cc_request_number);
        return OGS_OK;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(doc);

    if (error.domain != MONGOC_ERROR_SERVER || error.code != 11000) {
        ogs_error("[sms-op] register failed id=%s error=%s",
                op->id, error.message);
        return OGS_ERROR;
    }

    /* The operation already exists: decide from its durable state. */
    if (op_refresh(op) != OGS_OK) {
        ogs_error("[sms-op] cannot read existing operation id=%s", op->id);
        return OGS_ERROR;
    }

    switch (op->state) {
    case OCS_SMS_OP_COMPLETE:
        SET_HOW(OCS_SMS_OP_BEGIN_CHARGED);
        return OGS_OK;

    case OCS_SMS_OP_RECOVERY_REQUIRED:
        ogs_error("[sms-op] operation needs manual review id=%s imsi=%s "
                  "state=%s", op->id, op->imsi,
                  ocs_sms_op_state_name(op->state));
        SET_HOW(OCS_SMS_OP_BEGIN_BLOCKED);
        return OGS_OK;

    case OCS_SMS_OP_COMPENSATED:
    case OCS_SMS_OP_REJECTED: {
        /*
         * The previous attempt ended without a charge (either refunded or
         * refused before debiting). The client is retrying the same event, so
         * a new attempt is legitimate.
         */
        bson_t *query = BCON_NEW(
                "_id", BCON_UTF8(op->id),
                "state", BCON_UTF8(ocs_sms_op_state_name(op->state)));
        bson_t *update = BCON_NEW(
                "$set", "{",
                    "state", BCON_UTF8("REGISTERED"),
                    "updated_at", BCON_UTF8(timestamp),
                "}",
                "$inc", "{",
                    "attempts", BCON_INT64(1),
                "}");
        mongoc_collection_t *c = coll;
        int matched;

        ogs_thread_mutex_lock(&ctx->db_lock);
        matched = ocs_db_update_one_count(c, query, update, &error);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);

        if (matched == 1) {
            op->state = OCS_SMS_OP_REGISTERED;
            op->attempts++;
            SET_HOW(OCS_SMS_OP_BEGIN_RETRY);
            ogs_info("[sms-op] retrying id=%s attempt=%ld",
                    op->id, (long)op->attempts);
            return OGS_OK;
        }
        if (matched < 0) {
            ogs_error("[sms-op] retry transition failed id=%s error=%s",
                    op->id, error.message);
            return OGS_ERROR;
        }
        /* Someone moved the operation first: resume from its current state. */
        if (op_refresh(op) != OGS_OK)
            return OGS_ERROR;
        SET_HOW((op->state == OCS_SMS_OP_COMPLETE) ?
                OCS_SMS_OP_BEGIN_CHARGED : OCS_SMS_OP_BEGIN_RESUME);
        return OGS_OK;
    }

    default:
        /* REGISTERED / DEBITED / COMPENSATING: another attempt is in flight
         * or the process died mid-way. All following steps are idempotent. */
        SET_HOW(OCS_SMS_OP_BEGIN_RESUME);
        ogs_warn("[sms-op] resuming id=%s state=%s attempts=%ld",
                op->id, ocs_sms_op_state_name(op->state),
                (long)op->attempts);
        return OGS_OK;
    }
}

static int balance_marker_present(const char *imsi, const char *op_id,
        bool *present)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    mongoc_cursor_t *cursor;
    bson_t *query;
    const bson_t *doc;
    bson_iter_t iter;
    bson_error_t error;
    bool found = false;

    *present = false;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(coll, query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = true;
        if (bson_iter_init_find(&iter, doc, SMS_PENDING_FIELD) &&
            BSON_ITER_HOLDS_ARRAY(&iter)) {
            const uint8_t *buf = NULL;
            uint32_t len = 0;
            bson_t array;
            bson_iter_t elem;

            bson_iter_array(&iter, &len, &buf);
            bson_init_static(&array, buf, len);
            bson_iter_init(&elem, &array);
            while (bson_iter_next(&elem)) {
                if (BSON_ITER_HOLDS_UTF8(&elem) &&
                    !strcmp(bson_iter_utf8(&elem, NULL), op_id))
                    *present = true;
            }
            bson_destroy(&array);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[sms-op] balance read failed imsi=%s error=%s",
                imsi, error.message);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    return found ? OGS_OK : OGS_ERROR;
}

static int mark_state(ocs_sms_op_t *op, ocs_sms_op_state_t from,
        ocs_sms_op_state_t to, const char *result, const char *reason)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = BCON_NEW(
            "_id", BCON_UTF8(op->id),
            "state", BCON_UTF8(ocs_sms_op_state_name(from)));
    bson_t *update;
    bson_error_t error;
    char timestamp[32];
    int matched;

    iso8601_now(timestamp, sizeof(timestamp));

    update = BCON_NEW(
            "$set", "{",
                "state", BCON_UTF8(ocs_sms_op_state_name(to)),
                "last_result", BCON_UTF8(result ? result : ""),
                "last_reason", BCON_UTF8(reason ? reason : ""),
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(op_coll(), query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[sms-op] state transition %s->%s failed id=%s error=%s",
                ocs_sms_op_state_name(from), ocs_sms_op_state_name(to),
                op->id, error.message);
        return OGS_ERROR;
    }
    if (matched == 0) {
        ogs_warn("[sms-op] state transition %s->%s not applied id=%s",
                ocs_sms_op_state_name(from), ocs_sms_op_state_name(to), op->id);
        return OGS_ERROR;
    }
    op->state = to;
    return OGS_OK;
}

int ocs_sms_op_apply_debit(ocs_sms_op_t *op)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    bool present = false;
    int matched;
    int rc;

    if (!op || !op->id[0]) return OGS_ERROR;

    iso8601_now(timestamp, sizeof(timestamp));

    /*
     * Exactly-once debit: the marker makes a retry a no-op, and the quota
     * predicate makes MongoDB itself refuse an overdraw across sessions and
     * across OCS processes.
     */
    query = BCON_NEW(
            "imsi", BCON_UTF8(op->imsi),
            "sms_available", "{", "$gte", BCON_INT64(op->count), "}",
            SMS_PENDING_FIELD, "{", "$ne", BCON_UTF8(op->id), "}");
    update = BCON_NEW(
            "$inc", "{",
                "sms_used", BCON_INT64(op->count),
                "sms_available", BCON_INT64(-op->count),
            "}",
            "$set", "{",
                "updated_at", BCON_UTF8(timestamp),
            "}",
            "$push", "{",
                SMS_PENDING_FIELD, BCON_UTF8(op->id),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[sms-op] debit failed id=%s imsi=%s error=%s",
                op->id, op->imsi, error.message);
        return OGS_ERROR;
    }

    if (matched == 0) {
        /*
         * Either the marker is already present (this debit is applied) or the
         * quota predicate failed. The marker is authoritative, so never guess.
         */
        rc = balance_marker_present(op->imsi, op->id, &present);
        if (rc != OGS_OK) {
            ogs_error("[sms-op] debit outcome unknown id=%s imsi=%s",
                    op->id, op->imsi);
            return OGS_ERROR;
        }
        if (!present) {
            ogs_warn("[sms-op] insufficient quota id=%s imsi=%s count=%ld",
                    op->id, op->imsi, (long)op->count);
            return OCS_DB_DEBIT_INSUFFICIENT;
        }
        ogs_info("[sms-op] debit already applied id=%s", op->id);
    }

    /* Record progress; a failure here does not invalidate the debit. */
    if (op->state != OCS_SMS_OP_DEBITED) {
        if (mark_state(op, OCS_SMS_OP_REGISTERED, OCS_SMS_OP_DEBITED,
                    "2001", "") != OGS_OK)
            mark_state(op, OCS_SMS_OP_DEBITED, OCS_SMS_OP_DEBITED,
                    "2001", "");
    }

    return OGS_OK;
}

int ocs_sms_op_complete_with_usage(ocs_sms_op_t *op,
        const char *tariff_rule_id, int rating_group, int service_identifier,
        const char *calling_party, const char *called_party,
        int role_of_node, const char *charging_party,
        const char *imsi_source)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    int rc;
    int matched;

    if (!op || !op->id[0]) return OGS_ERROR;

    rc = ocs_db_insert_sms_usage(op->session_id, op->imsi,
            op->cc_request_type, op->cc_request_number,
            op->count, op->count, "sms_event",
            tariff_rule_id, rating_group, service_identifier,
            calling_party, called_party, role_of_node, charging_party,
            imsi_source);

    if (rc != OGS_OK && rc != OGS_DUPLICATE) {
        ogs_error("[sms-op] usage insert failed id=%s imsi=%s rc=%d",
                op->id, op->imsi, rc);
        return OGS_ERROR;
    }

    if (rc == OGS_DUPLICATE)
        ogs_info("[sms-op] usage already persisted id=%s", op->id);

    if (op->state != OCS_SMS_OP_COMPLETE) {
        if (mark_state(op, OCS_SMS_OP_DEBITED, OCS_SMS_OP_COMPLETE,
                    "2001", "") != OGS_OK &&
            mark_state(op, OCS_SMS_OP_COMPLETE, OCS_SMS_OP_COMPLETE,
                    "2001", "") != OGS_OK) {
            ogs_warn("[sms-op] complete transition not applied id=%s",
                    op->id);
        }
    }

    /*
     * The charge is closed: the balance marker is no longer needed. A crash
     * before this write only leaves an inert marker behind (the operation is
     * already terminal, so no path consults it again).
     */
    iso8601_now(timestamp, sizeof(timestamp));
    query = BCON_NEW("imsi", BCON_UTF8(op->imsi));
    update = BCON_NEW(
            "$pull", "{",
                SMS_PENDING_FIELD, BCON_UTF8(op->id),
            "}");
    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0)
        ogs_warn("[sms-op] marker cleanup failed id=%s error=%s",
                op->id, error.message);

    return OGS_OK;
}

int ocs_sms_op_compensate(ocs_sms_op_t *op, const char *reason)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    bool present = false;
    int matched;
    int rc;

    if (!op || !op->id[0]) return OGS_ERROR;

    /* Already refunded: this is a duplicate compensation, not a new one. */
    if (op->state == OCS_SMS_OP_COMPENSATED) {
        ogs_info("[sms-op] compensation already applied id=%s", op->id);
        return OGS_OK;
    }

    if (op->state != OCS_SMS_OP_COMPENSATING) {
        if (mark_state(op, OCS_SMS_OP_DEBITED, OCS_SMS_OP_COMPENSATING,
                    "compensation_pending", reason) != OGS_OK &&
            mark_state(op, OCS_SMS_OP_REGISTERED, OCS_SMS_OP_COMPENSATING,
                    "compensation_pending", reason) != OGS_OK) {
            /* Re-read: the operation may already be compensating. */
            if (op_refresh(op) != OGS_OK ||
                op->state != OCS_SMS_OP_COMPENSATING) {
                ogs_error("[sms-op] cannot enter COMPENSATING id=%s state=%s",
                        op->id, ocs_sms_op_state_name(op->state));
                return OGS_ERROR;
            }
        }
    }

    /*
     * Refund guarded by the marker of *this* operation: the update matches
     * only while our debit is outstanding, and $pull consumes the marker, so
     * a repeated refund can never touch another SMS charge.
     */
    iso8601_now(timestamp, sizeof(timestamp));
    query = BCON_NEW(
            "imsi", BCON_UTF8(op->imsi),
            SMS_PENDING_FIELD, BCON_UTF8(op->id));
    update = BCON_NEW(
            "$inc", "{",
                "sms_used", BCON_INT64(-op->count),
                "sms_available", BCON_INT64(op->count),
            "}",
            "$set", "{",
                "updated_at", BCON_UTF8(timestamp),
            "}",
            "$pull", "{",
                SMS_PENDING_FIELD, BCON_UTF8(op->id),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[sms-op] refund failed id=%s imsi=%s error=%s",
                op->id, op->imsi, error.message);
        return OGS_ERROR;
    }

    if (matched == 0) {
        /*
         * Nothing outstanding: either the debit was never applied or it was
         * already refunded. Both are "nothing to refund", but the state must
         * only be called COMPENSATED when the marker is provably gone.
         */
        rc = balance_marker_present(op->imsi, op->id, &present);
        if (rc != OGS_OK) {
            ogs_error("[sms-op] refund outcome unknown id=%s", op->id);
            return OGS_ERROR;
        }
        if (present) {
            ogs_error("[sms-op] refund not applied but marker present id=%s",
                    op->id);
            return OGS_ERROR;
        }
        ogs_info("[sms-op] nothing to refund id=%s", op->id);
    } else {
        ogs_info("[sms-op] refunded id=%s imsi=%s count=%ld reason=%s",
                op->id, op->imsi, (long)op->count,
                reason ? reason : "-");
    }

    if (mark_state(op, OCS_SMS_OP_COMPENSATING, OCS_SMS_OP_COMPENSATED,
                "compensated", reason) != OGS_OK) {
        ogs_error("[sms-op] cannot finalise compensation id=%s", op->id);
        return OGS_ERROR;
    }

    return OGS_OK;
}

int ocs_sms_op_reject(ocs_sms_op_t *op, const char *reason)
{
    bool present = false;
    int rc;

    if (!op || !op->id[0]) return OGS_ERROR;

    rc = balance_marker_present(op->imsi, op->id, &present);
    if (rc != OGS_OK)
        return OGS_ERROR;

    if (present) {
        /* The debit happened after all: a rejection would orphan it. */
        ogs_warn("[sms-op] reject requested but debit applied id=%s: "
                 "compensating instead", op->id);
        return ocs_sms_op_compensate(op, reason);
    }

    if (mark_state(op, OCS_SMS_OP_REGISTERED, OCS_SMS_OP_REJECTED,
                "no_charge", reason) != OGS_OK) {
        return OGS_ERROR;
    }

    return OGS_OK;
}

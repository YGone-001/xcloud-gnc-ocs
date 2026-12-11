/*
 * Copyright (C) 2026 by YGone
 *
 * SMS event charging operation ledger — see ocs-sms-op.h.
 *
 * Ownership model
 * ---------------
 * The only path that mutates the balance is entered through
 *   CAS { _id, state:"REGISTERED", attempts:g } -> { state:"DEBITING" }
 * so a worker whose snapshot no longer matches the durable generation cannot
 * mutate anything, however long it was paused. The balance marker
 * "<op_id>:<generation>" is the durable evidence that the delta was applied,
 * and it is consumed by the refund, so a refund can only ever reverse its own
 * generation.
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
#define SMS_APPLIED_FIELD       "sms_applied_debits"
#define SMS_CLAIMS_FIELD        "sms_claims"
#define SMS_RECEIPT_FIELD       "sms_receipts"

#define SET_HOW(v) do { if (how) *how = (v); } while (0)

static mongoc_collection_t *op_coll_handle = NULL;
static pthread_once_t op_coll_once = PTHREAD_ONCE_INIT;

/* Harness-only synchronization hook; NULL in every production path. */
static ocs_sms_test_hook_t sms_test_hook = NULL;

static void sms_retire_markers(ocs_sms_op_t *op);

void ocs_sms_op_set_test_hook(ocs_sms_test_hook_t hook)
{
    sms_test_hook = hook;
}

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
    case OCS_SMS_OP_DEBITING:           return "DEBITING";
    case OCS_SMS_OP_DEBITED:            return "DEBITED";
    case OCS_SMS_OP_COMPLETING:         return "COMPLETING";
    case OCS_SMS_OP_COMPLETE:           return "COMPLETE";
    case OCS_SMS_OP_COMPENSATING:       return "COMPENSATING";
    case OCS_SMS_OP_COMPENSATED:        return "COMPENSATED";
    case OCS_SMS_OP_REJECTED:           return "REJECTED";
    case OCS_SMS_OP_RECOVERY_REQUIRED:  return "RECOVERY_REQUIRED";
    default:                            return "UNKNOWN";
    }
}

/*
 * Never map an unrecognised value onto a working state: an unknown persisted
 * state must stop processing instead of being treated as REGISTERED.
 */
static ocs_sms_op_state_t state_from_name(const char *name)
{
    if (!name) return OCS_SMS_OP_UNKNOWN;

    if (!strcmp(name, "REGISTERED"))         return OCS_SMS_OP_REGISTERED;
    if (!strcmp(name, "DEBITING"))           return OCS_SMS_OP_DEBITING;
    if (!strcmp(name, "DEBITED"))            return OCS_SMS_OP_DEBITED;
    if (!strcmp(name, "COMPLETING"))         return OCS_SMS_OP_COMPLETING;
    if (!strcmp(name, "COMPLETE"))           return OCS_SMS_OP_COMPLETE;
    if (!strcmp(name, "COMPENSATING"))       return OCS_SMS_OP_COMPENSATING;
    if (!strcmp(name, "COMPENSATED"))        return OCS_SMS_OP_COMPENSATED;
    if (!strcmp(name, "REJECTED"))           return OCS_SMS_OP_REJECTED;
    if (!strcmp(name, "RECOVERY_REQUIRED"))  return OCS_SMS_OP_RECOVERY_REQUIRED;
    return OCS_SMS_OP_UNKNOWN;
}

/*
 * The ledger collection handle is created exactly once. Several charging
 * threads reach it concurrently, so the lazy creation must be thread-safe:
 * an unsynchronised initialisation here handed partially built handles to
 * racing threads.
 */
static void op_coll_create(void)
{
    op_coll_handle = mongoc_client_get_collection(
            (mongoc_client_t *)ogs_mongoc()->client,
            ogs_mongoc()->name, SMS_OP_COLLECTION);
}

static mongoc_collection_t *op_coll(void)
{
    pthread_once(&op_coll_once, op_coll_create);
    return op_coll_handle;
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

void ocs_sms_op_make_marker(const ocs_sms_op_t *op,
        char out[OCS_SMS_OP_MARKER_LEN])
{
    snprintf(out, OCS_SMS_OP_MARKER_LEN, "%s:%ld",
            op->id, (long)op->attempts);
}

/*
 * The operation identity covers the Diameter request identity only. Two
 * requests with the same identity but a different charging payload (rating
 * group / service identifier) must not be accepted as an ordinary replay, so
 * the ledger stores a hash of the payload that was actually charged.
 */
static void sms_payload_hash(const ocs_sms_op_t *op, char out[65])
{
    ogs_sha256_ctx ctx;
    uint8_t digest[OGS_SHA256_DIGEST_SIZE];
    char key[1024];
    int i;

    snprintf(key, sizeof(key), "sms-payload|%s|%s|%d|%d|%ld|%d|%d",
            op->imsi, op->session_id, op->cc_request_type,
            op->cc_request_number, (long)op->count,
            op->rating_group, op->service_identifier);
    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)key, (uint32_t)strlen(key));
    ogs_sha256_final(&ctx, digest);
    for (i = 0; i < OGS_SHA256_DIGEST_SIZE; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
}

/* Read the payload hash of an existing ledger document, if it has one. */
static int op_payload_hash_read(const char *id, char out[65], int *present)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t it;
    bson_error_t error;
    int rc = OGS_OK;

    out[0] = '\0';
    *present = 0;
    ogs_thread_mutex_lock(&ctx->db_lock);
    query = BCON_NEW("_id", BCON_UTF8(id));
    cursor = mongoc_collection_find_with_opts(op_coll(), query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc) &&
        bson_iter_init_find(&it, doc, "payload_hash") &&
        BSON_ITER_HOLDS_UTF8(&it)) {
        ogs_cpystrn(out, bson_iter_utf8(&it, NULL), 65);
        *present = 1;
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[sms-op] payload hash read failed id=%s error=%s",
                id, error.message);
        rc = OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Ledger document helpers                                             */
/* ------------------------------------------------------------------ */

static bool op_read(const char *id, ocs_sms_op_state_t *state,
        int64_t *attempts, char *debit_started_at, size_t ts_len)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll = op_coll();
    mongoc_cursor_t *cursor;
    bson_t *query;
    const bson_t *doc;
    bson_iter_t iter;
    bson_error_t error;
    bool found = false;

    if (state) *state = OCS_SMS_OP_UNKNOWN;
    if (attempts) *attempts = 0;
    if (debit_started_at && ts_len) debit_started_at[0] = '\0';

    /*
     * All MongoDB access in this module is serialised by the context lock, as
     * everywhere else in OCS. An unlocked find raced with other threads'
     * commands on the shared client and produced "Invalid reply to find
     * command" plus corrupted field values.
     */
    ogs_thread_mutex_lock(&ctx->db_lock);
    query = BCON_NEW("_id", BCON_UTF8(id));
    cursor = mongoc_collection_find_with_opts(coll, query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = true;
        if (state) {
            const char *name = "";
            if (bson_iter_init_find(&iter, doc, "state") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                name = bson_iter_utf8(&iter, NULL);
            *state = state_from_name(name);
        }
        if (attempts && bson_iter_init_find(&iter, doc, "attempts") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            *attempts = bson_iter_as_int64(&iter);
        if (debit_started_at && ts_len &&
            bson_iter_init_find(&iter, doc, "debit_started_at") &&
            BSON_ITER_HOLDS_UTF8(&iter)) {
            ogs_cpystrn(debit_started_at, bson_iter_utf8(&iter, NULL),
                    ts_len);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[sms-op] ledger read failed id=%s error=%s",
                id, error.message);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return false;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    return found;
}

static int op_refresh(ocs_sms_op_t *op)
{
    ocs_sms_op_state_t state;
    int64_t attempts;

    if (!op_read(op->id, &state, &attempts, NULL, 0))
        return OGS_ERROR;

    op->state = state;
    op->attempts = attempts;
    return OGS_OK;
}

/*
 * Compare-and-set on the ledger document that always includes the generation.
 * Returns 1 applied, 0 not applied, -1 error.
 */
static int op_cas(const char *id, const char *from_state, int64_t from_gen,
        const char *to_state, int64_t to_gen, int touch_debit_start,
        const char *result, const char *reason)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll = op_coll();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t set;
    bson_error_t error;
    char timestamp[32];
    int matched;

    if (from_state) {
        query = BCON_NEW("_id", BCON_UTF8(id),
                "state", BCON_UTF8(from_state),
                "attempts", BCON_INT64(from_gen));
    } else {
        query = BCON_NEW("_id", BCON_UTF8(id),
                "attempts", BCON_INT64(from_gen));
    }

    iso8601_now(timestamp, sizeof(timestamp));

    bson_init(&set);
    BSON_APPEND_UTF8(&set, "state", to_state);
    BSON_APPEND_UTF8(&set, "last_result", result ? result : "");
    BSON_APPEND_UTF8(&set, "last_reason", reason ? reason : "");
    BSON_APPEND_UTF8(&set, "updated_at", timestamp);
    if (touch_debit_start)
        BSON_APPEND_UTF8(&set, "debit_started_at", timestamp);

    update = bson_new();
    BSON_APPEND_DOCUMENT(update, "$set", &set);
    bson_destroy(&set);

    if (to_gen != from_gen) {
        bson_t inc_doc;

        bson_init(&inc_doc);
        BSON_APPEND_INT64(&inc_doc, "attempts", 1);
        BSON_APPEND_DOCUMENT(update, "$inc", &inc_doc);
        bson_destroy(&inc_doc);
    }

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[sms-op] transition %s->%s failed id=%s error=%s",
                from_state ? from_state : "*", to_state, id, error.message);
        return -1;
    }
    return matched;
}

/* Is an exact marker string present in one of the balance token arrays? */
static int marker_in(const char *imsi, const char *field, const char *marker,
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
        if (bson_iter_init_find(&iter, doc, field) &&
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
                    !strcmp(bson_iter_utf8(&elem, NULL), marker))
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

/* ------------------------------------------------------------------ */
/* State machine                                                       */
/* ------------------------------------------------------------------ */

int ocs_sms_op_mark_recovery_required(ocs_sms_op_t *op, const char *reason)
{
    int matched;

    if (!op || !op->id[0]) return OGS_ERROR;

    matched = op_cas(op->id, ocs_sms_op_state_name(op->state), op->attempts,
            "RECOVERY_REQUIRED", op->attempts, 0,
            "recovery_required", reason);

    if (matched != 1) {
        ogs_error("[sms-op] cannot mark recovery_required id=%s state=%s",
                op->id, ocs_sms_op_state_name(op->state));
        return OGS_ERROR;
    }

    op->state = OCS_SMS_OP_RECOVERY_REQUIRED;
    ogs_error("[sms-op] RECOVERY_REQUIRED id=%s imsi=%s gen=%ld reason=%s",
            op->id, op->imsi, (long)op->attempts, reason ? reason : "-");
    return OGS_OK;
}

int ocs_sms_op_begin(ocs_sms_op_t *op, ocs_sms_op_begin_t *how)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll = op_coll();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];
    const char *type_str;
    int usage_state;

    if (!op) return OGS_ERROR;

    if (!op->imsi[0] || !op->count)
        return OGS_ERROR;

    ocs_sms_op_make_id(op->imsi, op->session_id, op->cc_request_type,
            op->cc_request_number, op->id);
    sms_payload_hash(op, op->payload_hash);

    switch (op->cc_request_type) {
    case 1: type_str = "INITIAL"; break;
    case 2: type_str = "UPDATE"; break;
    case 3: type_str = "TERMINATION"; break;
    case 4: type_str = "EVENT"; break;
    default: type_str = "UNKNOWN"; break;
    }

    iso8601_now(timestamp, sizeof(timestamp));

    /*
     * Legacy compatibility: a usage record may exist from a version without a
     * ledger. Adopt it as an already completed operation instead of charging
     * the subscriber a second time.
     */
    usage_state = ocs_db_check_sms_usage(op->session_id, op->imsi,
            op->cc_request_type, op->cc_request_number, op->count);
    if (usage_state == -2) {
        ogs_error("[sms-op] conflicting legacy usage id=%s imsi=%s",
                op->id, op->imsi);
        SET_HOW(OCS_SMS_OP_BEGIN_BLOCKED);
        return OGS_OK;
    }
    if (usage_state == 1) {
        doc = BCON_NEW(
                "_id", BCON_UTF8(op->id),
                "op_type", BCON_UTF8("sms_event"),
                "imsi", BCON_UTF8(op->imsi),
                "session_id", BCON_UTF8(op->session_id),
                "cc_request_type", BCON_UTF8(type_str),
                "cc_request_number", BCON_INT32(op->cc_request_number),
                "count", BCON_INT64(op->count),
                "payload_hash", BCON_UTF8(op->payload_hash),
                "state", BCON_UTF8("COMPLETE"),
                "attempts", BCON_INT64(1),
                "last_result", BCON_UTF8("adopted_legacy_usage"),
                "created_at", BCON_UTF8(timestamp),
                "updated_at", BCON_UTF8(timestamp));
    } else {
        doc = BCON_NEW(
                "_id", BCON_UTF8(op->id),
                "op_type", BCON_UTF8("sms_event"),
                "imsi", BCON_UTF8(op->imsi),
                "session_id", BCON_UTF8(op->session_id),
                "cc_request_type", BCON_UTF8(type_str),
                "cc_request_number", BCON_INT32(op->cc_request_number),
                "count", BCON_INT64(op->count),
                "payload_hash", BCON_UTF8(op->payload_hash),
                "state", BCON_UTF8("REGISTERED"),
                "attempts", BCON_INT64(1),
                "created_at", BCON_UTF8(timestamp),
                "updated_at", BCON_UTF8(timestamp));
    }

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (mongoc_collection_insert(coll, MONGOC_INSERT_NONE, doc, NULL, &error)) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(doc);
        op->state = usage_state == 1 ? OCS_SMS_OP_COMPLETE :
                OCS_SMS_OP_REGISTERED;
        op->attempts = 1;
        if (usage_state == 1)
            sms_retire_markers(op);
        SET_HOW(usage_state == 1 ? OCS_SMS_OP_BEGIN_CHARGED :
                OCS_SMS_OP_BEGIN_NEW);
        ogs_info("[sms-op] %s id=%s imsi=%s session=%s req=%d",
                usage_state == 1 ? "adopted" : "registered",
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

    {
        char stored[65];
        int present = 0;

        if (op_payload_hash_read(op->id, stored, &present) != OGS_OK)
            return OGS_ERROR;
        if (present && strcmp(stored, op->payload_hash) != 0) {
            ogs_error("[sms-op] payload conflict id=%s imsi=%s "
                      "session=%s req=%d — same event identity with a "
                      "different charging payload",
                    op->id, op->imsi, op->session_id,
                    op->cc_request_number);
            SET_HOW(OCS_SMS_OP_BEGIN_BLOCKED);
            return OGS_OK;
        }
    }

    if (op_refresh(op) != OGS_OK) {
        ogs_error("[sms-op] cannot read existing operation id=%s", op->id);
        return OGS_ERROR;
    }

    switch (op->state) {
    case OCS_SMS_OP_COMPLETE:
        /* A crash after COMPLETE but before marker cleanup leaves durable
         * tokens behind. Retire them now; the operation stays terminal. */
        sms_retire_markers(op);
        SET_HOW(OCS_SMS_OP_BEGIN_CHARGED);
        return OGS_OK;

    case OCS_SMS_OP_UNKNOWN:
    case OCS_SMS_OP_RECOVERY_REQUIRED:
        ogs_error("[sms-op] operation needs manual review id=%s imsi=%s "
                  "state=%s", op->id, op->imsi,
                  ocs_sms_op_state_name(op->state));
        SET_HOW(OCS_SMS_OP_BEGIN_BLOCKED);
        return OGS_OK;

    case OCS_SMS_OP_COMPENSATED:
    case OCS_SMS_OP_REJECTED: {
        int matched = op_cas(op->id,
                ocs_sms_op_state_name(op->state), op->attempts,
                "REGISTERED", op->attempts + 1, 0,
                "retry", "new_attempt");

        if (matched == 1) {
            op->state = OCS_SMS_OP_REGISTERED;
            op->attempts++;
            SET_HOW(OCS_SMS_OP_BEGIN_RETRY);
            ogs_info("[sms-op] retrying id=%s attempt=%ld",
                    op->id, (long)op->attempts);
            return OGS_OK;
        }
        if (matched < 0) {
            ogs_error("[sms-op] retry transition failed id=%s", op->id);
            return OGS_ERROR;
        }
        if (op_refresh(op) != OGS_OK)
            return OGS_ERROR;
        if (op->state == OCS_SMS_OP_COMPLETE) {
            SET_HOW(OCS_SMS_OP_BEGIN_CHARGED);
            return OGS_OK;
        }
        if (op->state == OCS_SMS_OP_REGISTERED) {
            SET_HOW(OCS_SMS_OP_BEGIN_RESUME);
            return OGS_OK;
        }
        SET_HOW(OCS_SMS_OP_BEGIN_BLOCKED);
        return OGS_OK;
    }

    default:
        SET_HOW(OCS_SMS_OP_BEGIN_RESUME);
        ogs_warn("[sms-op] resuming id=%s state=%s gen=%ld",
                op->id, ocs_sms_op_state_name(op->state),
                (long)op->attempts);
        return OGS_OK;
    }
}

/*
 * Claim the balance for exactly one owner.
 *
 * The claim lives in a single object inside the balance document, keyed by the
 * operation id:
 *
 *     sms_claims.<op_id> = { token, lease_until, claimed_at }
 *
 * A $set on that key is an atomic replacement, so a newer generation taking
 * over after lease expiry overwrites the previous token. An older owner that
 * resumes later still requires its own token at the financial write and can no
 * longer match. This is the property the previous array-of-markers model could
 * not provide: two generations shared one token, so a resumed worker could
 * consume the claim a newer worker had just recreated.
 *
 * Legacy operations may still carry a marker in sms_pending_debits; the debit
 * selector accepts either form so an operation started by an older build stays
 * completable.
 */
static void claim_object_path(const char *op_id, char *out, size_t len)
{
    snprintf(out, len, SMS_CLAIMS_FIELD ".%s", op_id);
}

/*
 * Does the balance document still hold any durable token for this operation?
 * A COMPLETE operation whose worker died before cleanup leaves one or more of
 * these behind; a clean replay must not rewrite them on every retransmission.
 */
static int sms_markers_present(const char *imsi, const char *op_id,
        const char *marker, int *present)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t it;
    bson_error_t error;
    int rc = OGS_OK;

    *present = 0;
    ogs_thread_mutex_lock(&ctx->db_lock);
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(coll, query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t child;
        const uint8_t *buf = NULL;
        uint32_t len = 0;
        bson_t sub;

        if (bson_iter_init_find(&it, doc, SMS_CLAIMS_FIELD) &&
            BSON_ITER_HOLDS_DOCUMENT(&it)) {
            bson_iter_document(&it, &len, &buf);
            bson_init_static(&sub, buf, len);
            if (bson_iter_init_find(&child, &sub, op_id))
                *present = 1;
            bson_destroy(&sub);
        }
        if (!*present &&
            bson_iter_init_find(&it, doc, SMS_RECEIPT_FIELD) &&
            BSON_ITER_HOLDS_DOCUMENT(&it)) {
            bson_iter_document(&it, &len, &buf);
            bson_init_static(&sub, buf, len);
            if (bson_iter_init_find(&child, &sub, op_id))
                *present = 1;
            bson_destroy(&sub);
        }
        if (!*present) {
            const char *fields[2] = {
                SMS_PENDING_FIELD, SMS_APPLIED_FIELD
            };
            int f;
            for (f = 0; f < 2 && !*present; f++) {
                if (!bson_iter_init_find(&it, doc, fields[f]) ||
                    !BSON_ITER_HOLDS_ARRAY(&it))
                    continue;
                bson_iter_array(&it, &len, &buf);
                bson_init_static(&sub, buf, len);
                bson_iter_init(&child, &sub);
                while (bson_iter_next(&child)) {
                    if (BSON_ITER_HOLDS_UTF8(&child) &&
                        strcmp(bson_iter_utf8(&child, NULL), marker) == 0) {
                        *present = 1;
                        break;
                    }
                }
                bson_destroy(&sub);
            }
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[sms-op] marker presence read failed imsi=%s id=%s "
                  "error=%s", imsi, op_id, error.message);
        rc = OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return rc;
}

/*
 * Remove every durable token that belongs to this completed generation.
 * Called after COMPLETE is durable and again on replay, so a crash between the
 * terminal transition and cleanup cannot leak hot financial evidence.
 */
static void sms_retire_markers(ocs_sms_op_t *op)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    char marker[OCS_SMS_OP_MARKER_LEN];
    char path[128];
    char receipt_path[160];
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    int present = 0;
    int matched;

    if (!op || !op->id[0] || !op->imsi[0])
        return;

    ocs_sms_op_make_marker(op, marker);
    if (sms_markers_present(op->imsi, op->id, marker, &present) != OGS_OK)
        return;
    if (!present)
        return;

    claim_object_path(op->id, path, sizeof(path));
    query = BCON_NEW("imsi", BCON_UTF8(op->imsi));
    update = BCON_NEW("$pull", "{", SMS_PENDING_FIELD, BCON_UTF8(marker),
            SMS_APPLIED_FIELD, BCON_UTF8(marker), "}",
            "$unset", "{", path, "", "}");
    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0)
        ogs_warn("[sms-op] marker cleanup failed id=%s error=%s",
                op->id, error.message);

    snprintf(path, sizeof(path), SMS_RECEIPT_FIELD ".%s", op->id);
    snprintf(receipt_path, sizeof(receipt_path), "%s", path);
    query = BCON_NEW("imsi", BCON_UTF8(op->imsi),
            receipt_path, BCON_UTF8(marker));
    update = BCON_NEW("$unset", "{", path, "", "}");
    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0)
        ogs_warn("[sms-op] receipt cleanup failed id=%s error=%s",
                op->id, error.message);
}

/* Read sms_claims.<op_id>.token without interpreting any other field. */
static int balance_claim_token(const char *imsi, const char *op_id,
        char *token, size_t len, bool *present)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    bool found = false;

    token[0] = '\0';
    *present = false;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(coll, query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = true;
        if (bson_iter_init_find(&iter, doc, SMS_CLAIMS_FIELD) &&
            BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            const uint8_t *buf = NULL;
            uint32_t blen = 0;
            bson_t claims;

            bson_iter_document(&iter, &blen, &buf);
            bson_init_static(&claims, buf, blen);
            if (bson_iter_init_find(&iter, &claims, op_id) &&
                BSON_ITER_HOLDS_DOCUMENT(&iter)) {
                const uint8_t *cbuf = NULL;
                uint32_t clen = 0;
                bson_t claim;

                bson_iter_document(&iter, &clen, &cbuf);
                bson_init_static(&claim, cbuf, clen);
                if (bson_iter_init_find(&iter, &claim, "token") &&
                    BSON_ITER_HOLDS_UTF8(&iter)) {
                    ogs_cpystrn(token, bson_iter_utf8(&iter, NULL), len);
                    *present = true;
                }
                bson_destroy(&claim);
            }
            bson_destroy(&claims);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[sms-op] claim read failed imsi=%s error=%s",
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

/* Read sms_receipts.<op_id>: the token of the applied financial mutation. */
static int balance_receipt_token(const char *imsi, const char *op_id,
        char *token, size_t len, bool *present)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    bool found = false;

    token[0] = '\0';
    *present = false;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(coll, query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = true;
        if (bson_iter_init_find(&iter, doc, SMS_RECEIPT_FIELD) &&
            BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            const uint8_t *buf = NULL;
            uint32_t blen = 0;
            bson_t receipts;

            bson_iter_document(&iter, &blen, &buf);
            bson_init_static(&receipts, buf, blen);
            if (bson_iter_init_find(&iter, &receipts, op_id) &&
                BSON_ITER_HOLDS_UTF8(&iter)) {
                ogs_cpystrn(token, bson_iter_utf8(&iter, NULL), len);
                *present = true;
            }
            bson_destroy(&receipts);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[sms-op] receipt read failed imsi=%s error=%s",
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

static int claim_balance_debit(ocs_sms_op_t *op, const char *marker,
        int takeover)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    char lease_until[32];
    char path[128];
    char token_path[160];
    char lease_path[160];
    char receipt_path[160];
    time_t deadline;
    struct tm tm;
    int matched;
    char held[OCS_SMS_OP_MARKER_LEN];
    bool present = false;

    iso8601_now(timestamp, sizeof(timestamp));
    deadline = time(NULL) + OCS_SMS_DEBIT_LEASE_SEC;
    gmtime_r(&deadline, &tm);
    strftime(lease_until, sizeof(lease_until), "%Y-%m-%dT%H:%M:%SZ", &tm);

    claim_object_path(op->id, path, sizeof(path));
    snprintf(token_path, sizeof(token_path), "%s.token", path);
    snprintf(lease_path, sizeof(lease_path), "%s.lease_until", path);
    snprintf(receipt_path, sizeof(receipt_path), SMS_RECEIPT_FIELD ".%s",
            op->id);

    /*
     * Acquire only when no claim exists, the held lease has expired, or the
     * claim is already ours. The applied check stops a completed operation
     * from creating a fresh executable claim.
     */
    if (takeover) {
        /*
         * The caller just won the ledger takeover, so the previous owner's
         * claim is revoked immediately instead of waiting for its balance
         * lease. Only the receipt of an already-applied charge still blocks.
         */
        query = BCON_NEW(
                "imsi", BCON_UTF8(op->imsi),
                receipt_path, "{", "$exists", BCON_BOOL(false), "}");
    } else {
        query = BCON_NEW(
                "imsi", BCON_UTF8(op->imsi),
                "$or", "[",
                    "{", path, "{", "$exists", BCON_BOOL(false), "}", "}",
                    "{", lease_path, "{", "$lt", BCON_UTF8(timestamp), "}", "}",
                    "{", token_path, BCON_UTF8(marker), "}",
                "]",
                SMS_APPLIED_FIELD, "{", "$ne", BCON_UTF8(marker), "}",
                receipt_path, "{", "$exists", BCON_BOOL(false), "}");
    }
    update = BCON_NEW(
            "$set", "{",
                path, "{",
                    "token", BCON_UTF8(marker),
                    "lease_until", BCON_UTF8(lease_until),
                    "claimed_at", BCON_UTF8(timestamp),
                "}",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[sms-op] claim failed id=%s marker=%s error=%s",
                op->id, marker, error.message);
        return OGS_ERROR;
    }
    if (matched == 1)
        return OGS_OK;

    /*
     * The claim belongs to another owner (newer generation or a legacy
     * marker). Never replace or delete it: report the loss instead.
     */
    if (balance_claim_token(op->imsi, op->id, held, sizeof(held),
                &present) != OGS_OK)
        return OGS_ERROR;
    if (present && !strcmp(held, marker))
        return OGS_OK;
    if (present) {
        ogs_warn("[sms-op] claim held by a newer owner id=%s held=%s ours=%s",
                op->id, held, marker);
        return OCS_DB_DEBIT_OWNERSHIP_LOST;
    }
    {
        char receipt[OCS_SMS_OP_MARKER_LEN];
        bool charged = false;

        if (balance_receipt_token(op->imsi, op->id, receipt,
                    sizeof(receipt), &charged) != OGS_OK)
            return OGS_ERROR;
        if (charged) {
            /*
             * The operation already has an applied charge, possibly from an
             * older generation. Let the caller finish (usage + terminal
             * state) instead of failing the request forever.
             */
            ogs_info("[sms-op] operation already charged id=%s receipt=%s "
                     "ours=%s", op->id, receipt, marker);
            return OGS_OK;
        }
    }
    ogs_error("[sms-op] claim not applied and absent id=%s marker=%s",
            op->id, marker);
    return OGS_ERROR;
}

/* Withdraw only our own claim; never touch a newer owner's token. */
static void withdraw_claim(const char *imsi, const char *op_id,
        const char *marker)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    char path[128];
    char token_path[160];
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    claim_object_path(op_id, path, sizeof(path));
    snprintf(token_path, sizeof(token_path), "%s.token", path);

    query = BCON_NEW("imsi", BCON_UTF8(imsi),
            token_path, BCON_UTF8(marker));
    update = BCON_NEW(
            "$unset", "{", path, "" , "}",
            "$pull", "{", SMS_PENDING_FIELD, BCON_UTF8(marker), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    (void)ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);
}

/* Apply the balance delta; only ever called by the ownership winner. */
static int apply_balance_debit(ocs_sms_op_t *op, const char *marker)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    char path[128];
    char token_path[160];
    char receipt_path[160];
    int matched;
    bool pending = false;
    bool applied = false;
    char held[OCS_SMS_OP_MARKER_LEN];

    iso8601_now(timestamp, sizeof(timestamp));
    claim_object_path(op->id, path, sizeof(path));
    snprintf(token_path, sizeof(token_path), "%s.token", path);
    snprintf(receipt_path, sizeof(receipt_path), SMS_RECEIPT_FIELD ".%s",
            op->id);

    /*
     * The financial write requires the exact authorization token. A newer
     * owner's claim has a different token, so a resumed older worker matches
     * nothing. The legacy pending array is accepted for operations that were
     * already in flight before the keyed claim existed.
     */
    query = BCON_NEW(
            "imsi", BCON_UTF8(op->imsi),
            "sms_available", "{", "$gte", BCON_INT64(op->count), "}",
            SMS_APPLIED_FIELD, "{", "$ne", BCON_UTF8(marker), "}",
            receipt_path, "{", "$exists", BCON_BOOL(false), "}",
            "$or", "[",
                "{", token_path, BCON_UTF8(marker), "}",
                "{", SMS_PENDING_FIELD, BCON_UTF8(marker), "}",
            "]");
    update = BCON_NEW(
            "$inc", "{",
                "sms_used", BCON_INT64(op->count),
                "sms_available", BCON_INT64(-op->count),
            "}",
            "$set", "{",
                receipt_path, BCON_UTF8(marker),
                "updated_at", BCON_UTF8(timestamp),
            "}",
            "$unset", "{",
                path, "",
            "}",
            "$pull", "{",
                SMS_PENDING_FIELD, BCON_UTF8(marker),
            "}",
            "$push", "{",
                SMS_APPLIED_FIELD, BCON_UTF8(marker),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[sms-op] debit failed id=%s marker=%s error=%s",
                op->id, marker, error.message);
        return OGS_ERROR;
    }

    if (matched == 0) {
        {
            char receipt[OCS_SMS_OP_MARKER_LEN];
            bool charged = false;

            if (balance_receipt_token(op->imsi, op->id, receipt,
                        sizeof(receipt), &charged) != OGS_OK)
                return OGS_ERROR;
            if (charged) {
                ogs_info("[sms-op] operation already charged id=%s "
                         "receipt=%s ours=%s", op->id, receipt, marker);
                op->state = OCS_SMS_OP_DEBITED;
                return OGS_OK;
            }
        }

        if (marker_in(op->imsi, SMS_APPLIED_FIELD, marker, &applied) != OGS_OK)
            return OGS_ERROR;
        if (applied) {
            ogs_info("[sms-op] debit already applied id=%s marker=%s",
                    op->id, marker);
            return OGS_OK;
        }

        /*
         * Still our claim but the quota precondition failed: a real
         * insufficient-balance outcome, not an ownership loss.
         */
        held[0] = '\0';
        pending = false;
        if (balance_claim_token(op->imsi, op->id, held, sizeof(held),
                    &pending) != OGS_OK)
            return OGS_ERROR;
        if (pending && !strcmp(held, marker)) {
            ogs_warn("[sms-op] insufficient quota id=%s imsi=%s count=%ld",
                    op->id, op->imsi, (long)op->count);
            return OCS_DB_DEBIT_INSUFFICIENT;
        }
        if (marker_in(op->imsi, SMS_PENDING_FIELD, marker, &pending) != OGS_OK)
            return OGS_ERROR;
        if (pending) {
            ogs_warn("[sms-op] insufficient quota id=%s imsi=%s count=%ld",
                    op->id, op->imsi, (long)op->count);
            return OCS_DB_DEBIT_INSUFFICIENT;
        }

        /* The token is gone: another owner completed this operation. */
        ocs_sms_op_state_t state = OCS_SMS_OP_UNKNOWN;
        int64_t attempts = 0;
        if (op_read(op->id, &state, &attempts, NULL, 0) &&
            state == OCS_SMS_OP_COMPLETE) {
            op->state = state;
            return OCS_DB_DEBIT_ALREADY_COMPLETE;
        }
        ogs_error("[sms-op] debit ownership lost id=%s marker=%s",
                op->id, marker);
        return OGS_ERROR;
    }

    return OGS_OK;
}

int ocs_sms_op_apply_debit(ocs_sms_op_t *op)
{
    char marker[OCS_SMS_OP_MARKER_LEN];
    ocs_sms_op_state_t state = OCS_SMS_OP_UNKNOWN;
    int64_t attempts = 0;
    char started_at[32] = "";
    int matched;
    int rc;
    int takeover = 0;

    if (!op || !op->id[0]) return OGS_ERROR;

    ocs_sms_op_make_marker(op, marker);

    /*
     * Ownership fence. The selector carries the caller's snapshot of state and
     * generation, so a worker that was paused while another worker completed
     * the operation can never reach the balance write.
     */
    matched = op_cas(op->id, "REGISTERED", op->attempts, "DEBITING",
            op->attempts, 1, "debiting", "");
    if (matched < 0) return OGS_ERROR;

    if (matched == 0) {
        if (!op_read(op->id, &state, &attempts, started_at,
                    sizeof(started_at))) {
            ogs_error("[sms-op] cannot resolve ownership id=%s", op->id);
            return OGS_ERROR;
        }

        if (state == OCS_SMS_OP_COMPLETE) {
            op->state = state;
            return OCS_DB_DEBIT_ALREADY_COMPLETE;
        }
        if (state == OCS_SMS_OP_DEBITED) {
            if (attempts != op->attempts) {
                ogs_error("[sms-op] debit superseded id=%s gen=%ld/%ld",
                        op->id, (long)attempts, (long)op->attempts);
                return OGS_ERROR;
            }
            op->state = state;
            return OGS_OK;
        }
        if (state == OCS_SMS_OP_COMPLETING && attempts == op->attempts) {
            /* The debit is applied and another worker owns the usage write. */
            op->state = state;
            return OGS_OK;
        }
        if (state == OCS_SMS_OP_DEBITING && attempts == op->attempts) {
            /* A previous owner died after taking the fence. Steal the lease
             * and re-check the marker, which stays authoritative. */
            time_t started = 0;
            struct tm tm;
            time_t now = time(NULL);

            memset(&tm, 0, sizeof(tm));
            if (started_at[0] &&
                strptime(started_at, "%Y-%m-%dT%H:%M:%SZ", &tm) != NULL)
                started = timegm(&tm);

            if (started > 0 && (now - started) >= OCS_SMS_DEBIT_LEASE_SEC) {
                /*
                 * Advance the generation while taking the lease over. Each
                 * acquisition therefore owns a distinct token; the keyed
                 * balance claim is replaced atomically when the new owner
                 * claims, which revokes the previous owner's authorization.
                 */
                matched = op_cas(op->id, "DEBITING", op->attempts,
                        "DEBITING", op->attempts + 1, 1,
                        "debiting", "lease_stolen");
                if (matched < 0) return OGS_ERROR;
                if (matched == 0) {
                    ogs_error("[sms-op] lease steal lost id=%s", op->id);
                    return OGS_ERROR;
                }
                op->attempts++;
                takeover = 1;
                ocs_sms_op_make_marker(op, marker);
                ogs_warn("[sms-op] stole expired debit lease id=%s gen=%ld",
                        op->id, (long)op->attempts);
                goto owner;
            }
            ogs_error("[sms-op] debit already in progress id=%s gen=%ld",
                    op->id, (long)attempts);
            return OGS_ERROR;
        }

        ogs_error("[sms-op] debit not owned id=%s state=%s gen=%ld/%ld",
                op->id, ocs_sms_op_state_name(state),
                (long)attempts, (long)op->attempts);
        return OGS_ERROR;
    }

owner:
    if (sms_test_hook)
        sms_test_hook("before-claim");

    rc = claim_balance_debit(op, marker, takeover);
    if (rc != OGS_OK)
        return rc;

    if (sms_test_hook)
        sms_test_hook("after-claim");

    /*
     * Revalidate after the claim is durable. A terminal operation must not
     * keep an executable claim; the claim is withdrawn before returning.
     */
    {
        ocs_sms_op_state_t st = OCS_SMS_OP_UNKNOWN;
        int64_t gen = 0;

        if (!op_read(op->id, &st, &gen, NULL, 0)) {
            withdraw_claim(op->imsi, op->id, marker);
            return OGS_ERROR;
        }
        if (st == OCS_SMS_OP_COMPLETE) {
            withdraw_claim(op->imsi, op->id, marker);
            op->state = st;
            ogs_info("[sms-op] claim withdrawn, operation complete id=%s",
                    op->id);
            return OCS_DB_DEBIT_ALREADY_COMPLETE;
        }
        if (st != OCS_SMS_OP_DEBITING || gen != op->attempts) {
            withdraw_claim(op->imsi, op->id, marker);
            ogs_error("[sms-op] claim withdrawn id=%s state=%s gen=%ld/%ld",
                    op->id, ocs_sms_op_state_name(st), (long)gen,
                    (long)op->attempts);
            return OGS_ERROR;
        }
    }

    if (sms_test_hook)
        sms_test_hook("after-revalidate");

    rc = apply_balance_debit(op, marker);
    if (rc != OGS_OK) {
        /* An insufficient-quota claim was never applied: drop it so the
         * operation can be rejected or retried without a stale token. */
        if (rc == OCS_DB_DEBIT_INSUFFICIENT)
            withdraw_claim(op->imsi, op->id, marker);
        /* Release the fence so a later retry can own the debit again. */
        (void)op_cas(op->id, "DEBITING", op->attempts, "REGISTERED",
                op->attempts, 0, "no_charge",
                rc == OCS_DB_DEBIT_INSUFFICIENT ? "insufficient_quota" :
                "debit_failed");
        op->state = OCS_SMS_OP_REGISTERED;
        return rc;
    }

    matched = op_cas(op->id, "DEBITING", op->attempts, "DEBITED",
            op->attempts, 0, "2001", "");
    if (matched < 0) return OGS_ERROR;
    if (matched == 0) {
        /* Someone moved the operation; accept only a state that already owns
         * the debit. */
        if (!op_read(op->id, &state, &attempts, NULL, 0))
            return OGS_ERROR;
        if (state != OCS_SMS_OP_DEBITED && state != OCS_SMS_OP_COMPLETE) {
            ogs_error("[sms-op] debit recorded but state=%s id=%s",
                    ocs_sms_op_state_name(state), op->id);
            return OGS_ERROR;
        }
    }

    op->state = OCS_SMS_OP_DEBITED;
    if (sms_test_hook)
        sms_test_hook("after-sms-debit");
    return OGS_OK;
}

/*
 * Resolve what the usage insert actually left in the database.
 *   1 matching record, 0 none, -2 conflicting identity, -1 unreadable.
 */
static int usage_outcome(ocs_sms_op_t *op)
{
    return ocs_db_check_sms_usage(op->session_id, op->imsi,
            op->cc_request_type, op->cc_request_number, op->count);
}

static int finish_complete(ocs_sms_op_t *op)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    ocs_sms_op_state_t state = OCS_SMS_OP_UNKNOWN;
    int64_t attempts = 0;
    int matched;

    /* Terminal transition, fenced by generation. */
    query = BCON_NEW(
            "_id", BCON_UTF8(op->id),
            "attempts", BCON_INT64(op->attempts),
            "state", "{", "$in", "[",
                BCON_UTF8("DEBITED"), BCON_UTF8("DEBITING"),
                BCON_UTF8("COMPLETING"), BCON_UTF8("REGISTERED"), "]",
            "}");
    {
        char timestamp[32];
        iso8601_now(timestamp, sizeof(timestamp));
        update = BCON_NEW(
                "$set", "{",
                    "state", BCON_UTF8("COMPLETE"),
                    "last_result", BCON_UTF8("2001"),
                    "completed_at", BCON_UTF8(timestamp),
                    "updated_at", BCON_UTF8(timestamp),
                "}");
    }

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(op_coll(), query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[sms-op] complete transition failed id=%s error=%s",
                op->id, error.message);
        return OGS_ERROR;
    }
    if (matched == 0) {
        if (!op_read(op->id, &state, &attempts, NULL, 0) ||
            state != OCS_SMS_OP_COMPLETE) {
            ogs_error("[sms-op] COMPLETE not confirmed id=%s state=%s",
                    op->id, ocs_sms_op_state_name(state));
            return OGS_ERROR;
        }
    }
    op->state = OCS_SMS_OP_COMPLETE;

    if (sms_test_hook)
        sms_test_hook("after-sms-complete-state");

    /* Only now is it safe to retire the markers. */
    sms_retire_markers(op);

    if (sms_test_hook)
        sms_test_hook("after-sms-complete");

    return OGS_OK;
}

int ocs_sms_op_complete_with_usage(ocs_sms_op_t *op,
        const char *tariff_rule_id, int rating_group, int service_identifier,
        const char *calling_party, const char *called_party,
        int role_of_node, const char *charging_party,
        const char *imsi_source)
{
    ocs_sms_op_state_t state = OCS_SMS_OP_UNKNOWN;
    int64_t attempts = 0;
    int matched;
    int rc;
    int outcome;

    if (!op || !op->id[0]) return OGS_ERROR;

    /*
     * Ownership fence for the usage write. Taking COMPLETING first means a
     * concurrent compensation can no longer win the operation, so a usage
     * record can never coexist with a refund.
     */
    matched = op_cas(op->id, "DEBITED", op->attempts, "COMPLETING",
            op->attempts, 0, "completing", "");
    if (matched == 0)
        matched = op_cas(op->id, "DEBITING", op->attempts, "COMPLETING",
                op->attempts, 0, "completing", "");
    if (matched < 0) return OGS_ERROR;

    if (matched == 0) {
        if (!op_read(op->id, &state, &attempts, NULL, 0))
            return OCS_DB_COMPLETE_IN_PROGRESS;

        if (state == OCS_SMS_OP_COMPLETE && attempts == op->attempts) {
            outcome = usage_outcome(op);
            if (outcome == 1) {
                op->state = OCS_SMS_OP_COMPLETE;
                return OGS_OK;
            }
            ogs_error("[sms-op] COMPLETE without authoritative usage id=%s",
                    op->id);
            (void)ocs_sms_op_mark_recovery_required(op, "complete_without_usage");
            return OCS_DB_COMPLETE_IN_PROGRESS;
        }

        if ((state == OCS_SMS_OP_COMPLETING ||
             state == OCS_SMS_OP_COMPLETE) && attempts != op->attempts) {
            ogs_error("[sms-op] usage write superseded id=%s gen=%ld/%ld",
                    op->id, (long)attempts, (long)op->attempts);
            return OCS_DB_COMPLETE_IN_PROGRESS;
        }

        if (state == OCS_SMS_OP_COMPLETING) {
            /* Another worker owns the write; confirm what is durable. */
            outcome = usage_outcome(op);
            if (outcome == 1)
                return finish_complete(op);
            return OCS_DB_COMPLETE_IN_PROGRESS;
        }

        ogs_error("[sms-op] usage write not owned id=%s state=%s",
                op->id, ocs_sms_op_state_name(state));
        return OCS_DB_COMPLETE_IN_PROGRESS;
    }

    rc = ocs_db_insert_sms_usage(op->session_id, op->imsi,
            op->cc_request_type, op->cc_request_number,
            op->count, op->count, "sms_event",
            tariff_rule_id, rating_group, service_identifier,
            calling_party, called_party, role_of_node, charging_party,
            imsi_source);

    if (rc == OGS_OK || rc == OGS_DUPLICATE) {
        /* Confirm the authoritative record instead of trusting the return. */
        outcome = usage_outcome(op);
        if (outcome == 1) {
            if (sms_test_hook)
                sms_test_hook("after-sms-usage");
            return finish_complete(op);
        }
        if (outcome == -2) {
            ogs_error("[sms-op] usage identity conflict id=%s", op->id);
            (void)ocs_sms_op_mark_recovery_required(op, "usage_identity_conflict");
            return OCS_DB_COMPLETE_IN_PROGRESS;
        }
        if (outcome == -1) {
            ogs_error("[sms-op] usage unreadable after insert id=%s", op->id);
            (void)ocs_sms_op_mark_recovery_required(op, "usage_unreadable");
            return OCS_DB_COMPLETE_IN_PROGRESS;
        }
        ogs_error("[sms-op] usage missing after insert id=%s", op->id);
        (void)ocs_sms_op_mark_recovery_required(op, "usage_missing_after_insert");
        return OCS_DB_COMPLETE_IN_PROGRESS;
    }

    /*
     * Ambiguous outcome: the write may have committed even though the reply
     * was lost. Never compensate before checking the durable state.
     */
    outcome = usage_outcome(op);
    if (outcome == 1) {
        ogs_warn("[sms-op] usage committed despite error, completing id=%s",
                op->id);
        return finish_complete(op);
    }
    if (outcome == 0) {
        ogs_info("[sms-op] usage confirmed absent id=%s", op->id);
        /* Confirmed rejected: release the usage fence and allow a refund. */
        (void)op_cas(op->id, "COMPLETING", op->attempts, "DEBITED",
                op->attempts, 0, "usage_failed", "usage_insert_failed");
        op->state = OCS_SMS_OP_DEBITED;
        return OGS_ERROR;
    }
    if (outcome == -2) {
        ogs_error("[sms-op] conflicting usage after ambiguous write id=%s",
                op->id);
        (void)ocs_sms_op_mark_recovery_required(op, "usage_identity_conflict");
        return OCS_DB_COMPLETE_IN_PROGRESS;
    }

    ogs_error("[sms-op] usage outcome unknown id=%s: no compensation",
            op->id);
    (void)ocs_sms_op_mark_recovery_required(op, "usage_outcome_unknown");
    return OCS_DB_COMPLETE_IN_PROGRESS;
}

int ocs_sms_op_compensate(ocs_sms_op_t *op, const char *reason)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)ocs_db_get_balance_coll();
    char marker[OCS_SMS_OP_MARKER_LEN];
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    ocs_sms_op_state_t state = OCS_SMS_OP_UNKNOWN;
    int64_t attempts = 0;
    int matched;
    bool present = false;

    if (!op || !op->id[0]) return OGS_ERROR;

    if (op->state == OCS_SMS_OP_COMPLETE) {
        ogs_error("[sms-op] refusing compensation of a COMPLETE charge id=%s",
                op->id);
        return OGS_ERROR;
    }
    if (op->state == OCS_SMS_OP_COMPENSATED) {
        ogs_info("[sms-op] compensation already applied id=%s", op->id);
        return OGS_OK;
    }

    ocs_sms_op_make_marker(op, marker);

    /* Fence: only this generation may enter COMPENSATING. */
    matched = op_cas(op->id, "DEBITED", op->attempts, "COMPENSATING",
            op->attempts, 0, "compensation_pending", reason);
    if (matched == 0)
        matched = op_cas(op->id, "DEBITING", op->attempts, "COMPENSATING",
                op->attempts, 0, "compensation_pending", reason);
    if (matched == 0)
        matched = op_cas(op->id, "REGISTERED", op->attempts, "COMPENSATING",
                op->attempts, 0, "compensation_pending", reason);
    if (matched < 0) return OGS_ERROR;

    if (matched == 0) {
        if (!op_read(op->id, &state, &attempts, NULL, 0))
            return OGS_ERROR;
        if (state == OCS_SMS_OP_COMPENSATED && attempts == op->attempts) {
            op->state = state;
            return OGS_OK;
        }
        if (state != OCS_SMS_OP_COMPENSATING || attempts != op->attempts) {
            ogs_error("[sms-op] compensation not owned id=%s state=%s gen=%ld",
                    op->id, ocs_sms_op_state_name(state), (long)attempts);
            return OGS_ERROR;
        }
    }
    op->state = OCS_SMS_OP_COMPENSATING;

    /*
     * Remove our own pending claim before the refund. The cash delta needs an
     * applied/legacy marker, so this only cleans the authorization token; a
     * newer owner's token is left untouched.
     */
    withdraw_claim(op->imsi, op->id, marker);

    /*
     * Refund bound to this generation's marker: a stale generation cannot
     * match, and $pull consumes the evidence so a repeat cannot refund twice.
     */
    {
        char receipt_path[160];

        snprintf(receipt_path, sizeof(receipt_path), SMS_RECEIPT_FIELD ".%s",
                op->id);
        query = BCON_NEW(
                "imsi", BCON_UTF8(op->imsi),
                "$or", "[",
                    "{", SMS_APPLIED_FIELD, BCON_UTF8(marker), "}",
                    "{", SMS_PENDING_FIELD, BCON_UTF8(marker), "}",
                    "{", receipt_path, BCON_UTF8(marker), "}",
                "]");
    }
    update = BCON_NEW(
            "$inc", "{",
                "sms_used", BCON_INT64(-op->count),
                "sms_available", BCON_INT64(op->count),
            "}",
            "$pull", "{",
                SMS_APPLIED_FIELD, BCON_UTF8(marker),
                SMS_PENDING_FIELD, BCON_UTF8(marker),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(coll, query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[sms-op] refund failed id=%s marker=%s error=%s",
                op->id, marker, error.message);
        return OGS_ERROR;
    }

    if (matched == 0) {
        bool applied = false;
        if (marker_in(op->imsi, SMS_APPLIED_FIELD, marker, &applied) != OGS_OK)
            return OGS_ERROR;
        if (marker_in(op->imsi, SMS_PENDING_FIELD, marker, &present) != OGS_OK)
            return OGS_ERROR;
        if (applied || present) {
            ogs_error("[sms-op] refund not applied but marker present id=%s",
                    op->id);
            return OGS_ERROR;
        }
        ogs_info("[sms-op] nothing to refund id=%s marker=%s", op->id, marker);
    } else {
        ogs_info("[sms-op] refunded id=%s marker=%s count=%ld reason=%s",
                op->id, marker, (long)op->count, reason ? reason : "-");
    }

    {
        char path[128];

        snprintf(path, sizeof(path), SMS_RECEIPT_FIELD ".%s", op->id);
        query = BCON_NEW("imsi", BCON_UTF8(op->imsi),
                path, BCON_UTF8(marker));
        update = BCON_NEW("$unset", "{", path, "", "}");
        ogs_thread_mutex_lock(&ctx->db_lock);
        (void)ocs_db_update_one_count(coll, query, update, &error);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
    }

    matched = op_cas(op->id, "COMPENSATING", op->attempts, "COMPENSATED",
            op->attempts, 0, "compensated", reason);
    if (matched < 0) return OGS_ERROR;
    if (matched == 0) {
        if (!op_read(op->id, &state, &attempts, NULL, 0) ||
            state != OCS_SMS_OP_COMPENSATED) {
            ogs_error("[sms-op] compensation not finalised id=%s state=%s",
                    op->id, ocs_sms_op_state_name(state));
            return OGS_ERROR;
        }
    }

    op->state = OCS_SMS_OP_COMPENSATED;
    return OGS_OK;
}

int ocs_sms_op_reject(ocs_sms_op_t *op, const char *reason)
{
    char marker[OCS_SMS_OP_MARKER_LEN];
    bool present = false;
    int matched;

    if (!op || !op->id[0]) return OGS_ERROR;

    ocs_sms_op_make_marker(op, marker);
    {
        bool applied = false;
        if (marker_in(op->imsi, SMS_APPLIED_FIELD, marker, &applied) != OGS_OK)
            return OGS_ERROR;
        if (marker_in(op->imsi, SMS_PENDING_FIELD, marker, &present) != OGS_OK)
            return OGS_ERROR;
        present = present || applied;
    }
    if (present) {
        ogs_warn("[sms-op] reject requested but debit applied id=%s: "
                 "compensating instead", op->id);
        return ocs_sms_op_compensate(op, reason);
    }

    matched = op_cas(op->id, "REGISTERED", op->attempts, "REJECTED",
            op->attempts, 0, "no_charge", reason);
    if (matched < 0) return OGS_ERROR;
    if (matched == 0) {
        ocs_sms_op_state_t state = OCS_SMS_OP_UNKNOWN;
        int64_t attempts = 0;

        if (!op_read(op->id, &state, &attempts, NULL, 0))
            return OGS_ERROR;
        if (state != OCS_SMS_OP_REJECTED) {
            ogs_error("[sms-op] reject not applied id=%s state=%s",
                    op->id, ocs_sms_op_state_name(state));
            return OGS_ERROR;
        }
    }

    op->state = OCS_SMS_OP_REJECTED;
    return OGS_OK;
}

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
 * CAS-Safe Reconciliation Repair Engine
 *
 * Minimal, provably-safe repair infrastructure.
 *
 * Application mode: CAS_SINGLE_DOCUMENT only.
 * Production apply: DISABLED by default.
 *
 * ocs_repair_operations collection:
 *   - repair_operation_id: unique (MongoDB unique index)
 *   - state machine: PLANNED → APPLYING → APPLIED → VERIFIED
 *   - crash recovery: CAS on target detects ALREADY_APPLIED
 */

#include "repair-engine.h"
#include "ocs-context.h"
#include "ocs-db.h"

#include "ogs-dbi.h"
#include <mongoc/mongoc.h>
#include <openssl/sha.h>

/*
 * Format current time as ISO-8601 string.
 */
static void iso8601_now(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    ogs_localtime(now, &tm);
    ogs_strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* Internal context */
static struct {
    bool initialized;
    bool production_disabled;
    char test_db[64];
    mongoc_collection_t *ops_coll;
} repair_ctx = {
    .initialized = false,
    .production_disabled = true,
    .test_db = "",
    .ops_coll = NULL,
};

/*
 * Production guard: check if apply is allowed.
 *
 * Apply is ALLOWED only when:
 *   - actual MongoDB database name == explicitly configured test_db
 *   - OR production_disabled is false (explicit override, not for production)
 *
 * Apply is BLOCKED when:
 *   - actual DB != configured test_db (production or mismatched DB)
 *   - test_db not configured (default production)
 *   - any error condition
 */
static bool is_apply_allowed(void)
{
    /* If production_disabled is false, allow apply (explicit override) */
    if (!repair_ctx.production_disabled)
        return true;

    /* If test_db is not configured, block (default production) */
    if (repair_ctx.test_db[0] == '\0')
        return false;

    /* Get actual MongoDB database name */
    const char *actual_db = ogs_mongoc()->name;
    if (!actual_db)
        return false;  /* No DB connection, block */

    /* Allow only if actual DB matches configured test_db */
    return strcmp(actual_db, repair_ctx.test_db) == 0;
}

bool ocs_repair_is_apply_allowed(void)
{
    return is_apply_allowed();
}

/*
 * Get the repair operations collection.
 */
static mongoc_collection_t *get_ops_coll(void)
{
    if (repair_ctx.ops_coll)
        return repair_ctx.ops_coll;

    const char *db_name = repair_ctx.test_db[0] ?
        repair_ctx.test_db : "xcloud";

    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    if (!client) return NULL;

    repair_ctx.ops_coll = mongoc_client_get_collection(
            client, db_name, "ocs_repair_operations");

    return repair_ctx.ops_coll;
}

/*
 * Verify that the live operation collection carries the unique index the claim
 * fence depends on. Reads listIndexes and checks both the key and the option.
 */
static bool ops_index_ok(void)
{
    mongoc_collection_t *coll = get_ops_coll();
    if (!coll) return false;

    bson_t *cmd = BCON_NEW("listIndexes", BCON_UTF8("ocs_repair_operations"));
    bson_t reply;
    bson_error_t error;
    bool ok = mongoc_collection_command_simple(coll, cmd, NULL, &reply, &error);
    bson_destroy(cmd);
    if (!ok) {
        bson_destroy(&reply);
        return false;
    }

    bool found = false;
    bson_iter_t it;
    if (bson_iter_init_find(&it, &reply, "cursor") &&
        BSON_ITER_HOLDS_DOCUMENT(&it)) {
        const uint8_t *buf;
        uint32_t len;
        bson_iter_document(&it, &len, &buf);
        bson_t cursor;
        bson_init_static(&cursor, buf, len);

        bson_iter_t batch;
        if (bson_iter_init_find(&batch, &cursor, "firstBatch") &&
            BSON_ITER_HOLDS_ARRAY(&batch)) {
            const uint8_t *abuf;
            uint32_t alen;
            bson_iter_array(&batch, &alen, &abuf);
            bson_t arr;
            bson_init_static(&arr, abuf, alen);

            bson_iter_t ai;
            bson_iter_init(&ai, &arr);
            bson_iter_t idx;
            while (bson_iter_next(&ai)) {
                if (!BSON_ITER_HOLDS_DOCUMENT(&ai)) continue;
                const uint8_t *dbuf;
                uint32_t dlen;
                bson_iter_document(&ai, &dlen, &dbuf);
                bson_t idxdoc;
                bson_init_static(&idxdoc, dbuf, dlen);

                bool key_ok = false;
                if (bson_iter_init_find(&idx, &idxdoc, "key") &&
                    BSON_ITER_HOLDS_DOCUMENT(&idx)) {
                    const uint8_t *kbuf;
                    uint32_t klen;
                    bson_iter_document(&idx, &klen, &kbuf);
                    bson_t keydoc;
                    bson_init_static(&keydoc, kbuf, klen);
                    bson_iter_t ki;
                    int fields = 0;
                    bool one = false;
                    bson_iter_init(&ki, &keydoc);
                    while (bson_iter_next(&ki)) {
                        fields++;
                        if (!strcmp(bson_iter_key(&ki), "repair_operation_id"))
                            one = bson_iter_as_int64(&ki) == 1;
                    }
                    key_ok = (fields == 1 && one);
                }

                bool unique_ok = false;
                if (bson_iter_init_find(&idx, &idxdoc, "unique") &&
                    BSON_ITER_HOLDS_BOOL(&idx))
                    unique_ok = bson_iter_bool(&idx);

                if (key_ok && unique_ok) {
                    found = true;
                    break;
                }
            }
        }
    }

    bson_destroy(&reply);
    return found;
}

/*
 * Create the unique operation index and confirm it. Returns false when the
 * index is missing, has the wrong specification, or cannot be created because
 * historical documents collide; the caller must not enable apply in that case.
 */
static bool ensure_ops_indexes(void)
{
    mongoc_collection_t *coll = get_ops_coll();
    if (!coll) return false;

    if (ops_index_ok())
        return true;

    bson_t *keys = BCON_NEW("repair_operation_id", BCON_INT32(1));
    /* The claim relies on this index rejecting a second insert of the same
     * operation id; without the unique option the insert succeeds and two
     * workers can both pass the claim fence. */
    bson_t *opts = BCON_NEW("unique", BCON_BOOL(true));
    mongoc_index_model_t *model = mongoc_index_model_new(keys, opts);

    bson_error_t error;
    bool ok = mongoc_collection_create_indexes_with_opts(
            coll, &model, 1, NULL, NULL, &error);
    if (!ok) {
        ogs_error("[repair] Cannot create the unique operation index: %s",
                error.message);
    }

    bson_destroy(opts);
    bson_destroy(keys);
    mongoc_index_model_destroy(model);

    return ops_index_ok();
}

int ocs_repair_engine_init(bool production_disabled, const char *test_db)
{
    if (repair_ctx.initialized) {
        ogs_warn("[repair] Engine already initialized");
        return OGS_OK;
    }

    repair_ctx.production_disabled = production_disabled;
    if (test_db) {
        strncpy(repair_ctx.test_db, test_db, sizeof(repair_ctx.test_db) - 1);
    }

    if (!ensure_ops_indexes()) {
        ogs_error("[repair] Engine init failed: unique operation index "
                "is not available");
        repair_ctx.test_db[0] = '\0';
        return OGS_ERROR;
    }

    repair_ctx.initialized = true;
    ogs_info("[repair] Engine initialized: production_disabled=%s, test_db=%s",
            production_disabled ? "true" : "false",
            test_db ? test_db : "(default)");

    return OGS_OK;
}

void ocs_repair_engine_term(void)
{
    if (repair_ctx.ops_coll) {
        mongoc_collection_destroy(repair_ctx.ops_coll);
        repair_ctx.ops_coll = NULL;
    }
    repair_ctx.initialized = false;
}

/*
 * SHA-256 hex digest.
 */
static void sha256_hex(const char *input, char *output, size_t output_len)
{
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)input, strlen(input), hash);

    for (int i = 0; i < SHA256_DIGEST_LENGTH && (size_t)(i * 2 + 2) < output_len; i++) {
        snprintf(output + i * 2, 3, "%02x", hash[i]);
    }
    output[64] = '\0';
}

int ocs_repair_compute_operation_id(const ocs_repair_plan_t *plan,
        char *out_id, size_t out_id_len)
{
    if (!plan || !out_id || out_id_len < 65)
        return OGS_ERROR;

    /* Build canonical input string */
    char buf[16384];
    snprintf(buf, sizeof(buf),
            "%s|%d|%s|%s|%s|%s",
            plan->anomaly_id,
            (int)plan->action_type,
            plan->target.collection,
            plan->target.document_id,
            plan->expected_before,
            plan->desired_after);

    sha256_hex(buf, out_id, out_id_len);
    return OGS_OK;
}

/*
 * Determine action type from anomaly type.
 */
static ocs_repair_action_type_t action_from_anomaly(
        ocs_recon_anomaly_type_t type)
{
    switch (type) {
    case OCS_ANOMALY_GY_ACTIVE_SESSION_WITHOUT_RESERVATION:
    case OCS_ANOMALY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION:
    case OCS_ANOMALY_GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION:
        return OCS_REPAIR_ACTION_RESERVATION_STATE;
    case OCS_ANOMALY_RO_VOICE_RESERVATION_WITHOUT_SESSION:
        return OCS_REPAIR_ACTION_RESERVATION_STATE;
    case OCS_ANOMALY_RO_VOICE_NEGATIVE_USAGE:
    case OCS_ANOMALY_DUPLICATE_SMS_CHARGE_EVENT:
    case OCS_ANOMALY_ORPHAN_SMS_USAGE:
    case OCS_ANOMALY_RO_SMS_BALANCE_USAGE_MISMATCH:
    case OCS_ANOMALY_RO_VOICE_RESERVED_AGGREGATE_MISMATCH:
    case OCS_ANOMALY_RO_VOICE_BALANCE_USAGE_MISMATCH:
    case OCS_ANOMALY_RO_VOICE_SESSION_USAGE_MISMATCH:
    case OCS_ANOMALY_RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE:
    case OCS_ANOMALY_RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION:
        return OCS_REPAIR_ACTION_NO_SAFE_REPAIR;
    default:
        return OCS_REPAIR_ACTION_NO_SAFE_REPAIR;
    }
}

int ocs_repair_generate_plan(const ocs_recon_anomaly_history_t *anomaly,
        ocs_repair_plan_t *plan)
{
    if (!anomaly || !plan)
        return OGS_ERROR;

    memset(plan, 0, sizeof(*plan));

    /* Copy identity */
    ogs_cpystrn(plan->anomaly_id, anomaly->anomaly_id,
            sizeof(plan->anomaly_id));
    ogs_cpystrn(plan->imsi, anomaly->imsi, sizeof(plan->imsi));
    plan->anomaly_type = anomaly->type;

    /* Determine action */
    plan->action_type = action_from_anomaly(anomaly->type);
    if (plan->action_type == OCS_REPAIR_ACTION_NO_SAFE_REPAIR) {
        ogs_debug("[repair] No safe repair for anomaly type %d", anomaly->type);
        return OGS_ERROR;
    }

    /* Default: not allowed */
    plan->confidence = OCS_REPAIR_CONFIDENCE_AMBIGUOUS;
    plan->exec_safety = OCS_REPAIR_EXEC_NOT_SAFE;
    plan->automatic_allowed = false;
    plan->manual_allowed = false;
    plan->app_mode = OCS_REPAIR_APP_CAS_SINGLE;

    /* Target is NOT filled — caller must set target.collection,
       target.document_id, expected_before, desired_after.
       Without those, this plan cannot be applied. */

    /* Timestamp */
    iso8601_now(plan->created_at, sizeof(plan->created_at));

    /* Compute operation ID */
    ocs_repair_compute_operation_id(plan,
            plan->repair_operation_id, sizeof(plan->repair_operation_id));

    return OGS_OK;
}

/*
 * Eligibility guard: check all automatic repair criteria.
 */
static bool check_eligibility(const ocs_repair_plan_t *plan,
        ocs_repair_apply_result_t *result)
{
    if (plan->confidence != OCS_REPAIR_CONFIDENCE_PROVEN) {
        *result = OCS_REPAIR_APPLY_NOT_ALLOWED;
        ogs_warn("[repair] Eligibility failed: confidence=%s (need PROVEN)",
                ocs_repair_confidence_name(plan->confidence));
        return false;
    }

    if (plan->exec_safety != OCS_REPAIR_EXEC_SAFE_AUTO) {
        *result = OCS_REPAIR_APPLY_NOT_ALLOWED;
        ogs_warn("[repair] Eligibility failed: exec_safety=%s (need SAFE_AUTO)",
                ocs_repair_exec_safety_name(plan->exec_safety));
        return false;
    }

    if (!plan->automatic_allowed) {
        *result = OCS_REPAIR_APPLY_NOT_ALLOWED;
        ogs_warn("[repair] Eligibility failed: automatic_allowed=false");
        return false;
    }

    if (plan->app_mode != OCS_REPAIR_APP_CAS_SINGLE) {
        *result = OCS_REPAIR_APPLY_MODE_NOT_SUPPORTED;
        ogs_warn("[repair] Eligibility failed: app_mode=%s (need CAS_SINGLE)",
                ocs_repair_app_mode_name(plan->app_mode));
        return false;
    }

    if (strlen(plan->expected_before) == 0) {
        *result = OCS_REPAIR_APPLY_NOT_ALLOWED;
        ogs_warn("[repair] Eligibility failed: expected_before empty");
        return false;
    }

    if (strlen(plan->desired_after) == 0) {
        *result = OCS_REPAIR_APPLY_NOT_ALLOWED;
        ogs_warn("[repair] Eligibility failed: desired_after empty");
        return false;
    }

    if (strlen(plan->target.collection) == 0 ||
        strlen(plan->target.document_id) == 0) {
        *result = OCS_REPAIR_APPLY_NOT_ALLOWED;
        ogs_warn("[repair] Eligibility failed: target incomplete");
        return false;
    }

    return true;
}

/*
 * Claim operation: insert with unique index.
 * Returns:
 *   OGS_OK    — claimed successfully
 *   OGS_DUPLICATE — already claimed by another worker
 *   OGS_ERROR — DB error
 */
static int claim_operation(const ocs_repair_plan_t *plan,
        const char *now)
{
    mongoc_collection_t *coll = get_ops_coll();
    if (!coll) return OGS_ERROR;

    bson_t *doc = BCON_NEW(
        "repair_operation_id", BCON_UTF8(plan->repair_operation_id),
        "anomaly_id", BCON_UTF8(plan->anomaly_id),
        "imsi", BCON_UTF8(plan->imsi),
        "anomaly_type", BCON_INT32((int)plan->anomaly_type),
        "action_type", BCON_INT32((int)plan->action_type),
        "app_mode", BCON_INT32((int)plan->app_mode),
        "target_collection", BCON_UTF8(plan->target.collection),
        "target_document_id", BCON_UTF8(plan->target.document_id),
        "confidence", BCON_INT32((int)plan->confidence),
        "exec_safety", BCON_INT32((int)plan->exec_safety),
        "automatic_allowed", BCON_BOOL(plan->automatic_allowed),
        "manual_allowed", BCON_BOOL(plan->manual_allowed),
        "state", BCON_INT32((int)OCS_REPAIR_OP_APPLYING),
        "expected_before", BCON_UTF8(plan->expected_before),
        "desired_after", BCON_UTF8(plan->desired_after),
        "created_at", BCON_UTF8(now),
        "updated_at", BCON_UTF8(now),
        "attempt_count", BCON_INT32(1)
    );

    bson_error_t error;
    bool ok = mongoc_collection_insert_one(coll, doc, NULL, NULL, &error);
    bson_destroy(doc);

    if (ok) return OGS_OK;

    if (error.code == 11000) {
        /* E11000 — duplicate key */
        return OGS_DUPLICATE;
    }

    ogs_error("[repair] Failed to claim operation: %s", error.message);
    return OGS_ERROR;
}

/*
 * Update operation state.
 */
static int update_op_state(const char *op_id, ocs_repair_op_state_t state,
        const char *now, const char *error_msg)
{
    mongoc_collection_t *coll = get_ops_coll();
    if (!coll) return OGS_ERROR;

    bson_t *query = BCON_NEW("repair_operation_id", BCON_UTF8(op_id));

    /* Add optional fields */
    bson_t *set_doc = bson_new();
    bson_append_int32(set_doc, "state", -1, (int)state);
    bson_append_utf8(set_doc, "updated_at", -1, now, -1);

    if (state == OCS_REPAIR_OP_APPLIED) {
        bson_append_utf8(set_doc, "applied_at", -1, now, -1);
    }
    if (state == OCS_REPAIR_OP_VERIFIED) {
        bson_append_utf8(set_doc, "verified_at", -1, now, -1);
    }
    if (error_msg && strlen(error_msg) > 0) {
        bson_append_utf8(set_doc, "last_error", -1, error_msg, -1);
    }

    bson_t *update = BCON_NEW("$set", BCON_DOCUMENT(set_doc));

    bson_error_t db_error;
    bool ok = mongoc_collection_update_one(coll, query, update,
            NULL, NULL, &db_error);

    bson_destroy(query);
    bson_destroy(set_doc);
    bson_destroy(update);

    if (!ok) {
        ogs_error("[repair] Failed to update op state: %s", db_error.message);
        return OGS_ERROR;
    }

    return OGS_OK;
}

/*
 * Read current state of target document.
 * Returns JSON string in out_buf.
 */
static int read_target_state(const ocs_repair_plan_t *plan,
        char *out_buf, size_t out_buf_len)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    mongoc_collection_t *coll = mongoc_client_get_collection(
            client,
            repair_ctx.test_db[0] ? repair_ctx.test_db : "xcloud",
            plan->target.collection);
    if (!coll) return OGS_ERROR;

    /* Query by _id or by a unique key field */
    bson_t *query = BCON_NEW("_id", BCON_UTF8(plan->target.document_id));

    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
            coll, query, NULL, NULL);

    const bson_t *doc;
    bool found = mongoc_cursor_next(cursor, &doc);

    if (!found) {
        /* Try alternative: search by imsi if _id not found */
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);

        query = BCON_NEW("imsi", BCON_UTF8(plan->target.document_id));
        cursor = mongoc_collection_find_with_opts(coll, query, NULL, NULL);
        found = mongoc_cursor_next(cursor, &doc);
    }

    int ret = OGS_ERROR;
    if (found && doc) {
        char *json = bson_as_canonical_extended_json(doc, NULL);
        if (json) {
            strncpy(out_buf, json, out_buf_len - 1);
            out_buf[out_buf_len - 1] = '\0';
            bson_free(json);
            ret = OGS_OK;
        }
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    mongoc_collection_destroy(coll);

    return ret;
}

/*
 * CAS apply: update target WHERE current == expected_before.
 * Returns:
 *   OCS_REPAIR_APPLY_OK — matched=1, updated
 *   OCS_REPAIR_APPLY_ALREADY_APPLIED — current == desired_after
 *   OCS_REPAIR_APPLY_PRECONDITION_CHANGED — current != expected and != desired
 */
static ocs_repair_apply_result_t cas_apply(const ocs_repair_plan_t *plan)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    mongoc_collection_t *coll = mongoc_client_get_collection(
            client,
            repair_ctx.test_db[0] ? repair_ctx.test_db : "xcloud",
            plan->target.collection);
    if (!coll) return OCS_REPAIR_APPLY_ERROR;

    /* Parse expected_before as filter */
    bson_error_t error;
    bson_t *filter = bson_new_from_json(
            (const uint8_t *)plan->expected_before, -1, &error);
    if (!filter) {
        ogs_error("[repair] Failed to parse expected_before: %s", error.message);
        mongoc_collection_destroy(coll);
        return OCS_REPAIR_APPLY_ERROR;
    }

    /* Parse desired_after as update */
    bson_t *update = bson_new_from_json(
            (const uint8_t *)plan->desired_after, -1, &error);
    if (!update) {
        ogs_error("[repair] Failed to parse desired_after: %s", error.message);
        bson_destroy(filter);
        mongoc_collection_destroy(coll);
        return OCS_REPAIR_APPLY_ERROR;
    }

    /* Wrap in $set if not already an update operator */
    bson_t *final_update;
    bson_iter_t iter;
    if (bson_iter_init(&iter, update) && bson_iter_next(&iter) &&
        bson_iter_key(&iter)[0] == '$') {
        final_update = bson_copy(update);
    } else {
        final_update = BCON_NEW("$set", BCON_DOCUMENT(update));
    }

    /* CAS update */
    bson_t reply;
    bool ok = mongoc_collection_update_one(coll, filter, final_update,
            NULL, &reply, &error);

    if (!ok) {
        ogs_error("[repair] CAS update failed: %s", error.message);
        bson_destroy(filter);
        bson_destroy(update);
        bson_destroy(final_update);
        bson_destroy(&reply);
        mongoc_collection_destroy(coll);
        return OCS_REPAIR_APPLY_ERROR;
    }

    /* Check matched count */
    int64_t matched = 0;
    bson_iter_t reply_iter;
    if (bson_iter_init_find(&reply_iter, &reply, "matchedCount")) {
        matched = bson_iter_as_int64(&reply_iter);
    }

    bson_destroy(filter);
    bson_destroy(update);
    bson_destroy(final_update);
    bson_destroy(&reply);
    mongoc_collection_destroy(coll);

    if (matched == 1) {
        return OCS_REPAIR_APPLY_OK;
    }

    /* matched=0: read current to determine why */
    char current_state[4096] = {0};
    if (read_target_state(plan, current_state, sizeof(current_state)) != OGS_OK) {
        ogs_warn("[repair] matched=0 and cannot read target state");
        return OCS_REPAIR_APPLY_PRECONDITION_CHANGED;
    }

    /* Compare current with desired_after */
    if (strcmp(current_state, plan->desired_after) == 0) {
        return OCS_REPAIR_APPLY_ALREADY_APPLIED;
    }

    return OCS_REPAIR_APPLY_PRECONDITION_CHANGED;
}

/*
 * Write audit event to ocs_events.
 */
static int write_audit_event(const ocs_repair_plan_t *plan,
        ocs_repair_apply_result_t result,
        const char *before_state,
        const char *after_state)
{
    mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
    mongoc_collection_t *coll = mongoc_client_get_collection(
            client,
            repair_ctx.test_db[0] ? repair_ctx.test_db : "xcloud",
            "ocs_events");
    if (!coll) return OGS_ERROR;

    char now[32];
    iso8601_now(now, sizeof(now));

    bson_t *doc = BCON_NEW(
        "imsi", BCON_UTF8(plan->imsi),
        "event_type", BCON_UTF8("repair_apply"),
        "action", BCON_UTF8(ocs_repair_action_type_name(plan->action_type)),
        "source", BCON_UTF8("repair_engine"),
        "reason", BCON_UTF8(ocs_repair_apply_result_name(result)),
        "created_at", BCON_UTF8(now)
    );

    /* Add optional fields */
    if (strlen(plan->repair_operation_id) > 0) {
        bson_append_utf8(doc, "repair_operation_id", -1,
                plan->repair_operation_id, -1);
    }
    if (strlen(plan->anomaly_id) > 0) {
        bson_append_utf8(doc, "anomaly_id", -1, plan->anomaly_id, -1);
    }
    if (strlen(plan->target.collection) > 0) {
        bson_append_utf8(doc, "target_collection", -1,
                plan->target.collection, -1);
    }

    bson_error_t error;
    bool ok = mongoc_collection_insert_one(coll, doc, NULL, NULL, &error);
    bson_destroy(doc);
    mongoc_collection_destroy(coll);

    if (!ok) {
        ogs_warn("[repair] Audit event write failed: %s (non-fatal)",
                error.message);
        return OGS_ERROR;
    }

    return OGS_OK;
}

int ocs_repair_dry_run(const ocs_repair_plan_t *plan,
        ocs_repair_apply_result_t *out_result)
{
    if (!plan || !out_result)
        return OGS_ERROR;

    /* Check eligibility */
    if (!check_eligibility(plan, out_result)) {
        return OGS_OK; /* Result already set */
    }

    /* Check production guard — dry-run is read-only, but still guard */
    if (!is_apply_allowed()) {
        *out_result = OCS_REPAIR_APPLY_PRODUCTION_BLOCKED;
        ogs_warn("[repair] Dry-run blocked: production environment");
        return OGS_OK;
    }

    /* Read current target state */
    char current_state[4096] = {0};
    int rc = read_target_state(plan, current_state, sizeof(current_state));
    if (rc != OGS_OK) {
        *out_result = OCS_REPAIR_APPLY_ERROR;
        return OGS_ERROR;
    }

    /* Check precondition */
    if (strcmp(current_state, plan->expected_before) == 0) {
        *out_result = OCS_REPAIR_APPLY_OK;
    } else if (strcmp(current_state, plan->desired_after) == 0) {
        *out_result = OCS_REPAIR_APPLY_ALREADY_APPLIED;
    } else {
        *out_result = OCS_REPAIR_APPLY_PRECONDITION_CHANGED;
    }

    return OGS_OK;
}

int ocs_repair_apply(const ocs_repair_plan_t *plan,
        ocs_repair_apply_result_t *result)
{
    if (!plan || !result)
        return OGS_ERROR;

    *result = OCS_REPAIR_APPLY_ERROR;

    /* 1. Eligibility guard */
    if (!check_eligibility(plan, result)) {
        return OGS_OK;
    }

    /* 2. Production guard */
    if (!is_apply_allowed()) {
        *result = OCS_REPAIR_APPLY_PRODUCTION_BLOCKED;
        ogs_warn("[repair] Apply blocked: production environment");
        return OGS_OK;
    }

    /* 2b. Claim-fence contract: without the unique index a duplicate attempt
     * would be inserted twice, so refuse to execute. */
    if (!ops_index_ok()) {
        *result = OCS_REPAIR_APPLY_NOT_ALLOWED;
        ogs_error("[repair] Apply refused: unique operation index missing");
        return OGS_OK;
    }

    /* 3. Claim operation */
    char now[32];
    iso8601_now(now, sizeof(now));

    int claim_rc = claim_operation(plan, now);
    if (claim_rc == OGS_DUPLICATE) {
        /* Already claimed — check state */
        ocs_repair_operation_t existing;
        if (ocs_repair_get_operation(plan->repair_operation_id, &existing)
                == OGS_OK) {
            if (existing.state == OCS_REPAIR_OP_APPLIED ||
                existing.state == OCS_REPAIR_OP_VERIFIED) {
                *result = OCS_REPAIR_APPLY_ALREADY_APPLIED;
                return OGS_OK;
            }
        }
        *result = OCS_REPAIR_APPLY_CLAIMED_BY_OTHER;
        return OGS_OK;
    }
    if (claim_rc != OGS_OK) {
        *result = OCS_REPAIR_APPLY_ERROR;
        return OGS_ERROR;
    }

    /* 4. Read before state for audit */
    char before_state[4096] = {0};
    read_target_state(plan, before_state, sizeof(before_state));

    /* 5. CAS apply */
    ocs_repair_apply_result_t cas_result = cas_apply(plan);

    /* 6. Update operation state */
    iso8601_now(now, sizeof(now));

    if (cas_result == OCS_REPAIR_APPLY_OK) {
        update_op_state(plan->repair_operation_id,
                OCS_REPAIR_OP_APPLIED, now, NULL);

        /* Read after state for audit */
        char after_state[4096] = {0};
        read_target_state(plan, after_state, sizeof(after_state));

        /* 7. Write audit (non-fatal if fails) */
        write_audit_event(plan, cas_result, before_state, after_state);

    } else if (cas_result == OCS_REPAIR_APPLY_ALREADY_APPLIED) {
        update_op_state(plan->repair_operation_id,
                OCS_REPAIR_OP_APPLIED, now, "ALREADY_APPLIED");

    } else if (cas_result == OCS_REPAIR_APPLY_PRECONDITION_CHANGED) {
        update_op_state(plan->repair_operation_id,
                OCS_REPAIR_OP_PRECONDITION_FAILED, now,
                "PRECONDITION_CHANGED");

    } else {
        update_op_state(plan->repair_operation_id,
                OCS_REPAIR_OP_FAILED, now, "CAS_ERROR");
    }

    *result = cas_result;
    return OGS_OK;
}

int ocs_repair_verify(const ocs_repair_plan_t *plan,
        ocs_repair_verify_result_t *result)
{
    if (!plan || !result)
        return OGS_ERROR;

    *result = OCS_REPAIR_VERIFY_ERROR;

    /* Read current target state */
    char current_state[4096] = {0};
    int rc = read_target_state(plan, current_state, sizeof(current_state));
    if (rc != OGS_OK) {
        return OGS_ERROR;
    }

    /* Compare with desired_after */
    if (strcmp(current_state, plan->desired_after) == 0) {
        *result = OCS_REPAIR_VERIFY_OK;

        /* Update operation to VERIFIED */
        char now[32];
        iso8601_now(now, sizeof(now));
        update_op_state(plan->repair_operation_id,
                OCS_REPAIR_OP_VERIFIED, now, NULL);

        return OGS_OK;
    }

    *result = OCS_REPAIR_VERIFY_MISMATCH;
    return OGS_OK;
}

int ocs_repair_get_operation(const char *repair_operation_id,
        ocs_repair_operation_t *op)
{
    if (!repair_operation_id || !op)
        return OGS_ERROR;

    mongoc_collection_t *coll = get_ops_coll();
    if (!coll) return OGS_ERROR;

    bson_t *query = BCON_NEW("repair_operation_id",
            BCON_UTF8(repair_operation_id));

    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
            coll, query, NULL, NULL);

    const bson_t *doc;
    bool found = mongoc_cursor_next(cursor, &doc);

    int ret = OGS_ERROR;
    if (found && doc) {
        memset(op, 0, sizeof(*op));

        bson_iter_t iter;
        if (bson_iter_init_find(&iter, doc, "repair_operation_id"))
            strncpy(op->repair_operation_id, bson_iter_utf8(&iter, NULL), 64);
        if (bson_iter_init_find(&iter, doc, "anomaly_id"))
            strncpy(op->anomaly_id, bson_iter_utf8(&iter, NULL), 64);
        if (bson_iter_init_find(&iter, doc, "imsi"))
            strncpy(op->imsi, bson_iter_utf8(&iter, NULL), 15);
        if (bson_iter_init_find(&iter, doc, "anomaly_type"))
            op->anomaly_type = (ocs_recon_anomaly_type_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "action_type"))
            op->action_type = (ocs_repair_action_type_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "app_mode"))
            op->app_mode = (ocs_repair_app_mode_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "target_collection"))
            strncpy(op->target.collection, bson_iter_utf8(&iter, NULL), 63);
        if (bson_iter_init_find(&iter, doc, "target_document_id"))
            strncpy(op->target.document_id, bson_iter_utf8(&iter, NULL), 255);
        if (bson_iter_init_find(&iter, doc, "confidence"))
            op->confidence = (ocs_repair_confidence_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "exec_safety"))
            op->exec_safety = (ocs_repair_exec_safety_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "automatic_allowed"))
            op->automatic_allowed = bson_iter_as_bool(&iter);
        if (bson_iter_init_find(&iter, doc, "manual_allowed"))
            op->manual_allowed = bson_iter_as_bool(&iter);
        if (bson_iter_init_find(&iter, doc, "state"))
            op->state = (ocs_repair_op_state_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "expected_before"))
            strncpy(op->expected_before, bson_iter_utf8(&iter, NULL), 4095);
        if (bson_iter_init_find(&iter, doc, "desired_after"))
            strncpy(op->desired_after, bson_iter_utf8(&iter, NULL), 4095);
        if (bson_iter_init_find(&iter, doc, "created_at"))
            strncpy(op->created_at, bson_iter_utf8(&iter, NULL), 31);
        if (bson_iter_init_find(&iter, doc, "updated_at"))
            strncpy(op->updated_at, bson_iter_utf8(&iter, NULL), 31);
        if (bson_iter_init_find(&iter, doc, "applied_at"))
            strncpy(op->applied_at, bson_iter_utf8(&iter, NULL), 31);
        if (bson_iter_init_find(&iter, doc, "verified_at"))
            strncpy(op->verified_at, bson_iter_utf8(&iter, NULL), 31);
        if (bson_iter_init_find(&iter, doc, "attempt_count"))
            op->attempt_count = bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "last_error"))
            strncpy(op->last_error, bson_iter_utf8(&iter, NULL), 255);
        if (bson_iter_init_find(&iter, doc, "before_evidence"))
            strncpy(op->before_evidence, bson_iter_utf8(&iter, NULL), 4095);
        if (bson_iter_init_find(&iter, doc, "after_evidence"))
            strncpy(op->after_evidence, bson_iter_utf8(&iter, NULL), 4095);

        ret = OGS_OK;
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);

    return ret;
}

int ocs_repair_list_operations(const char *imsi,
        ocs_repair_op_state_t state_filter, bool filter_by_state,
        ocs_repair_operation_t *out, size_t max_out, size_t *total_count)
{
    if (!out || !total_count)
        return OGS_ERROR;

    *total_count = 0;

    mongoc_collection_t *coll = get_ops_coll();
    if (!coll) return OGS_ERROR;

    bson_t *query = bson_new();
    if (imsi && strlen(imsi) > 0) {
        bson_append_utf8(query, "imsi", -1, imsi, -1);
    }
    if (filter_by_state) {
        bson_append_int32(query, "state", -1, (int)state_filter);
    }

    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
            coll, query, NULL, NULL);

    const bson_t *doc;
    size_t count = 0;
    while (mongoc_cursor_next(cursor, &doc) && count < max_out) {
        /* Parse doc into out[count] — simplified */
        memset(&out[count], 0, sizeof(out[0]));

        bson_iter_t iter;
        if (bson_iter_init_find(&iter, doc, "repair_operation_id"))
            strncpy(out[count].repair_operation_id,
                    bson_iter_utf8(&iter, NULL), 64);
        if (bson_iter_init_find(&iter, doc, "imsi"))
            strncpy(out[count].imsi, bson_iter_utf8(&iter, NULL), 15);
        if (bson_iter_init_find(&iter, doc, "state"))
            out[count].state =
                    (ocs_repair_op_state_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "anomaly_type"))
            out[count].anomaly_type =
                    (ocs_recon_anomaly_type_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "action_type"))
            out[count].action_type =
                    (ocs_repair_action_type_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "target_collection"))
            strncpy(out[count].target.collection,
                    bson_iter_utf8(&iter, NULL), 63);
        if (bson_iter_init_find(&iter, doc, "created_at"))
            strncpy(out[count].created_at, bson_iter_utf8(&iter, NULL), 31);

        count++;
    }

    /* Count total (may be more than max_out) */
    bson_t *count_query = bson_copy(query);
    int64_t total = mongoc_collection_count_documents(coll, count_query,
            NULL, NULL, NULL, NULL);
    *total_count = (size_t)(total > 0 ? total : (int64_t)count);

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(count_query);

    return OGS_OK;
}

const char *ocs_repair_confidence_name(ocs_repair_confidence_t c)
{
    switch (c) {
    case OCS_REPAIR_CONFIDENCE_PROVEN:   return "PROVEN";
    case OCS_REPAIR_CONFIDENCE_HIGH:     return "HIGH_CONFIDENCE";
    case OCS_REPAIR_CONFIDENCE_AMBIGUOUS: return "AMBIGUOUS";
    case OCS_REPAIR_CONFIDENCE_UNSAFE:   return "UNSAFE";
    default: return "UNKNOWN";
    }
}

const char *ocs_repair_exec_safety_name(ocs_repair_exec_safety_t s)
{
    switch (s) {
    case OCS_REPAIR_EXEC_SAFE_AUTO:  return "SAFE_AUTOMATIC";
    case OCS_REPAIR_EXEC_SAFE_MANUAL: return "SAFE_MANUAL";
    case OCS_REPAIR_EXEC_NOT_SAFE:   return "NOT_SAFE";
    default: return "UNKNOWN";
    }
}

const char *ocs_repair_app_mode_name(ocs_repair_app_mode_t m)
{
    switch (m) {
    case OCS_REPAIR_APP_CAS_SINGLE:       return "CAS_SINGLE_DOCUMENT";
    case OCS_REPAIR_APP_TRANSACTION:       return "TRANSACTION";
    case OCS_REPAIR_APP_RESUMABLE_MULTI:   return "RESUMABLE_STATE_MACHINE";
    case OCS_REPAIR_APP_USAGE_RECONSTRUCT: return "USAGE_RECONSTRUCTION";
    default: return "UNKNOWN";
    }
}

const char *ocs_repair_action_type_name(ocs_repair_action_type_t a)
{
    switch (a) {
    case OCS_REPAIR_ACTION_BALANCE_DELTA:      return "REPAIR_BALANCE_DELTA";
    case OCS_REPAIR_ACTION_SESSION_STATE:      return "REPAIR_SESSION_STATE";
    case OCS_REPAIR_ACTION_RESERVATION_STATE:  return "REPAIR_RESERVATION_STATE";
    case OCS_REPAIR_ACTION_METADATA_ONLY:      return "REPAIR_METADATA_ONLY";
    case OCS_REPAIR_ACTION_USAGE_RECONSTRUCT:  return "REPAIR_USAGE_RECONSTRUCTION";
    case OCS_REPAIR_ACTION_NO_SAFE_REPAIR:     return "NO_SAFE_REPAIR";
    default: return "UNKNOWN";
    }
}

const char *ocs_repair_op_state_name(ocs_repair_op_state_t s)
{
    switch (s) {
    case OCS_REPAIR_OP_PLANNED:            return "PLANNED";
    case OCS_REPAIR_OP_APPLYING:           return "APPLYING";
    case OCS_REPAIR_OP_APPLIED:            return "APPLIED";
    case OCS_REPAIR_OP_VERIFIED:           return "VERIFIED";
    case OCS_REPAIR_OP_FAILED:             return "FAILED";
    case OCS_REPAIR_OP_PRECONDITION_FAILED: return "PRECONDITION_FAILED";
    default: return "UNKNOWN";
    }
}

const char *ocs_repair_apply_result_name(ocs_repair_apply_result_t r)
{
    switch (r) {
    case OCS_REPAIR_APPLY_OK:                  return "APPLIED";
    case OCS_REPAIR_APPLY_ALREADY_APPLIED:     return "ALREADY_APPLIED";
    case OCS_REPAIR_APPLY_PRECONDITION_CHANGED: return "PRECONDITION_CHANGED";
    case OCS_REPAIR_APPLY_NOT_ALLOWED:         return "NOT_ALLOWED";
    case OCS_REPAIR_APPLY_MODE_NOT_SUPPORTED:  return "MODE_NOT_SUPPORTED";
    case OCS_REPAIR_APPLY_PRODUCTION_BLOCKED:  return "PRODUCTION_BLOCKED";
    case OCS_REPAIR_APPLY_CLAIMED_BY_OTHER:    return "CLAIMED_BY_OTHER";
    case OCS_REPAIR_APPLY_ERROR:               return "ERROR";
    default: return "UNKNOWN";
    }
}

const char *ocs_repair_verify_result_name(ocs_repair_verify_result_t r)
{
    switch (r) {
    case OCS_REPAIR_VERIFY_OK:       return "VERIFIED";
    case OCS_REPAIR_VERIFY_MISMATCH: return "MISMATCH";
    case OCS_REPAIR_VERIFY_ERROR:    return "ERROR";
    default: return "UNKNOWN";
    }
}


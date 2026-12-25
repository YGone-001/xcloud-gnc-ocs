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

#include "ogs-core.h"
#include "ogs-dbi.h"
#include "ocs-context.h"
#include "ocs-db.h"
#include "ocs-fault.h"
#include "ocs-gy-service.h"

static struct {
    bool initialized;
    struct {
        void *session;      /* mongoc_collection_t* for ocs_sessions */
        void *usage;        /* mongoc_collection_t* for ocs_usage_records */
        void *subscriber;   /* mongoc_collection_t* for ocs_subscribers */
        void *balance;      /* mongoc_collection_t* for ocs_balances */
        void *tariff_plan;  /* mongoc_collection_t* for ocs_tariff_plans */
        void *reservation;  /* mongoc_collection_t* for ocs_reservations */
        void *outcome;      /* mongoc_collection_t* for ocs_gy_request_outcomes */
        void *archive;      /* mongoc_collection_t* for ocs_gy_operation_archive */
        void *ro_archive;   /* mongoc_collection_t* for ocs_ro_voice_operation_archive */
        void *allocation;   /* mongoc_collection_t* for ocs_gy_allocations */
        void *event;        /* mongoc_collection_t* for ocs_events */
        void *config;       /* mongoc_collection_t* for ocs_config */
        void *recon_anomaly; /* mongoc_collection_t* for ocs_reconciliation_anomalies */
    } collection;
    int usage_schema;   /* 0 none, 1 legacy, 2 service-aware, 3 both, 4 unsafe */
    /* Identifies this daemon incarnation; used to tell a live admission from
     * one left behind by a previous process. */
    char instance_id[80];
} db_state;

/* ── usage identity schema ────────────────────────────────────────── */
/*
 * The legacy unique index is {session_id, cc_request_type,
 * cc_request_number}; it can only hold one Usage row per request, so a
 * multi-service request cannot persist one row per service. A service-aware
 * index adds service_key to the key set. The runtime refuses multi-service
 * financial mutations unless the service-aware index is present.
 */
int ocs_db_usage_schema_state(void)
{
    return db_state.usage_schema;
}

int ocs_db_usage_multi_ready(void)
{
    /*
     * Only the verified service-aware unique index authorizes a new
     * multi-service financial operation. A database with no unique index has
     * no durable identity contract, and a legacy or dual index set rejects the
     * second Usage row of one request; in both cases new multi-service
     * admission is refused. Single-service requests remain admissible.
     */
    return db_state.usage_schema == 2;
}

typedef struct {
    const char *names[8];
    int count;
} gy_usage_index_keys_t;

static int gy_usage_index_key_names(const bson_t *idx,
        gy_usage_index_keys_t *keys)
{
    bson_iter_t it, key_it;

    keys->count = 0;
    if (!bson_iter_init_find(&it, idx, "key") || !BSON_ITER_HOLDS_DOCUMENT(&it))
        return -1;
    bson_iter_recurse(&it, &key_it);
    while (bson_iter_next(&key_it)) {
        if (keys->count >= (int)(sizeof(keys->names) / sizeof(keys->names[0])))
            return -1;
        keys->names[keys->count++] = bson_iter_key(&key_it);
    }
    return 0;
}

static int gy_usage_index_flag(const bson_t *idx, const char *field, int def)
{
    bson_iter_t it;

    if (bson_iter_init_find(&it, idx, field) && BSON_ITER_HOLDS_BOOL(&it))
        return bson_iter_bool(&it);
    return def;
}

/*
 * A usable uniqueness contract is a plain, ready, non-sparse, non-partial,
 * default-collation unique index. Partial filters and sparse indexes leave
 * documents outside the constraint, so they cannot protect the identity.
 */
static int gy_usage_index_usable(const bson_t *idx)
{
    bson_iter_t it;

    if (!bson_iter_init_find(&it, idx, "unique") || !BSON_ITER_HOLDS_BOOL(&it) ||
        !bson_iter_bool(&it))
        return 0;
    if (gy_usage_index_flag(idx, "sparse", 0))
        return 0;
    if (gy_usage_index_flag(idx, "hidden", 0))
        return 0;
    if (bson_iter_init_find(&it, idx, "partialFilterExpression"))
        return 0;
    if (bson_iter_init_find(&it, idx, "collation"))
        return 0;
    if (bson_iter_init_find(&it, idx, "valid") && BSON_ITER_HOLDS_BOOL(&it) &&
        !bson_iter_bool(&it))
        return 0;
    if (gy_usage_index_flag(idx, "buildInProgress", 0))
        return 0;
    return 1;
}

static int gy_usage_keys_match(const gy_usage_index_keys_t *keys,
        const char *const *want, int count)
{
    int i;

    if (keys->count != count)
        return 0;
    for (i = 0; i < count; i++) {
        if (strcmp(keys->names[i], want[i]) != 0)
            return 0;
    }
    return 1;
}

static void gy_usage_schema_scan(void)
{
    bson_t cmd = BSON_INITIALIZER;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    mongoc_client_t *client;
    int legacy_exact = 0;
    int service_exact = 0;
    int unsafe_unique = 0;

    if (!db_state.collection.usage)
        return;
    client = (mongoc_client_t *)ogs_mongoc()->client;
    if (!client)
        return;

    BSON_APPEND_UTF8(&cmd, "listIndexes", "ocs_usage_records");
    /* listIndexes must run on the database that owns the collection. */
    cursor = mongoc_client_command(client,
            ogs_mongoc()->name ? ogs_mongoc()->name : "xcloud",
            MONGOC_QUERY_NONE, 0, 0, 0, &cmd, NULL, NULL);
    bson_destroy(&cmd);
    if (!cursor)
        return;

    /* The reply is {cursor:{firstBatch:[...]}}; the batch holds the indexes. */
    if (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t outer, cursor_it, batch;

        if (bson_iter_init_find(&outer, doc, "cursor") &&
            BSON_ITER_HOLDS_DOCUMENT(&outer)) {
            bson_iter_recurse(&outer, &cursor_it);
            while (bson_iter_next(&cursor_it)) {
                if (strcmp(bson_iter_key(&cursor_it), "firstBatch") ||
                    !BSON_ITER_HOLDS_ARRAY(&cursor_it))
                    continue;
                bson_iter_recurse(&cursor_it, &batch);
                while (bson_iter_next(&batch)) {
                    static const char *const legacy_keys[] = {
                        "session_id", "cc_request_type", "cc_request_number"
                    };
                    static const char *const service_keys[] = {
                        "session_id", "cc_request_type", "cc_request_number",
                        "service_key"
                    };
                    bson_t idx_doc;
                    bson_iter_t name_it;
                    gy_usage_index_keys_t keys;
                    const uint8_t *idx_buf = NULL;
                    uint32_t idx_len = 0;
                    const char *index_name = "";

                    if (!BSON_ITER_HOLDS_DOCUMENT(&batch))
                        continue;
                    bson_iter_document(&batch, &idx_len, &idx_buf);
                    if (!idx_buf || idx_len == 0)
                        continue;
                    bson_init_static(&idx_doc, idx_buf, idx_len);
                    if (bson_iter_init_find(&name_it, &idx_doc, "name") &&
                        BSON_ITER_HOLDS_UTF8(&name_it))
                        index_name = bson_iter_utf8(&name_it, NULL);
                    if (!strcmp(index_name, "_id_")) {
                        bson_destroy(&idx_doc);
                        continue;
                    }
                    /* Only unique indexes constrain Usage identity. */
                    if (!bson_iter_init_find(&name_it, &idx_doc, "unique") ||
                        !BSON_ITER_HOLDS_BOOL(&name_it) ||
                        !bson_iter_bool(&name_it)) {
                        bson_destroy(&idx_doc);
                        continue;
                    }
                    if (gy_usage_index_key_names(&idx_doc, &keys) != 0) {
                        unsafe_unique = 1;
                        bson_destroy(&idx_doc);
                        continue;
                    }
                    /*
                     * Anything other than the two exact, usable contracts is
                     * an ambiguous uniqueness constraint: it may silently
                     * reject a legitimate per-service row, so it disqualifies
                     * new multi-service admission.
                     */
                    if (!gy_usage_index_usable(&idx_doc)) {
                        unsafe_unique = 1;
                        bson_destroy(&idx_doc);
                        continue;
                    }
                    if (gy_usage_keys_match(&keys, service_keys, 4))
                        service_exact = 1;
                    else if (gy_usage_keys_match(&keys, legacy_keys, 3))
                        legacy_exact = 1;
                    else
                        unsafe_unique = 1;
                    bson_destroy(&idx_doc);
                }
            }
        }
    }
    mongoc_cursor_destroy(cursor);

    if (unsafe_unique)
        db_state.usage_schema = 4;
    else if (service_exact && legacy_exact)
        db_state.usage_schema = 3;
    else if (service_exact)
        db_state.usage_schema = 2;
    else if (legacy_exact)
        db_state.usage_schema = 1;
    else
        db_state.usage_schema = 0;

    if (db_state.usage_schema == 1)
        ogs_warn("[ocs] usage schema: legacy request-level unique index only — "
                 "multi-service requests will be refused");
    else if (db_state.usage_schema == 2)
        ogs_info("[ocs] usage schema: verified service-aware unique index");
    else if (db_state.usage_schema == 3)
        ogs_warn("[ocs] usage schema: both legacy and service-aware unique "
                 "indexes present — legacy still blocks multi-service Usage");
    else if (db_state.usage_schema == 4)
        ogs_warn("[ocs] usage schema: unrecognized, partial, sparse, collated "
                 "or non-ready unique index — multi-service admission refused");
    else
        ogs_warn("[ocs] usage schema: no verified unique index — multi-service "
                 "admission refused");
}

void ocs_db_refresh_usage_schema(void)
{
    if (db_state.initialized)
        gy_usage_schema_scan();
}

static void get_iso8601(char *buf, size_t len)
{
    time_t now;
    struct tm tm;

    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/*
 * Single-document update helper that reports how many documents matched.
 *
 * mongoc_collection_update() only signals transport/server errors: an update
 * whose selector matched nothing is still reported as success. Charging paths
 * must distinguish "applied" from "nothing changed", so they use this helper
 * and treat a zero match as a failed conditional operation.
 *
 * Returns the matched document count (0 or 1 for a single-document update),
 * or -1 when the driver/server reported an error.
 */
int ocs_db_update_one_count(mongoc_collection_t *collection,
        const bson_t *query, const bson_t *update, bson_error_t *error)
{
    bson_t reply;
    bson_iter_t iter;
    int64_t matched = -1;
    bool ok;

    bson_init(&reply);

    ok = mongoc_collection_update_one(
            collection, query, update, NULL, &reply, error);
    if (!ok) {
        bson_destroy(&reply);
        return -1;
    }

    /*
     * libmongoc reports the write outcome as a result document
     * (matchedCount), with nMatched / n used by older servers and drivers.
     */
    if (bson_iter_init_find(&iter, &reply, "matchedCount") &&
        BSON_ITER_HOLDS_NUMBER(&iter)) {
        matched = bson_iter_as_int64(&iter);
    } else if (bson_iter_init_find(&iter, &reply, "nMatched") &&
        BSON_ITER_HOLDS_NUMBER(&iter)) {
        matched = bson_iter_as_int64(&iter);
    } else if (bson_iter_init_find(&iter, &reply, "n") &&
        BSON_ITER_HOLDS_NUMBER(&iter)) {
        matched = bson_iter_as_int64(&iter);
    } else {
        ogs_error("[ocs] update reply has no matched count");
        if (error) {
            error->domain = MONGOC_ERROR_COMMAND;
            error->code = MONGOC_ERROR_COMMAND_INVALID_ARG;
            strncpy(error->message,
                    "update reply has no matched count",
                    sizeof(error->message) - 1);
            error->message[sizeof(error->message) - 1] = '\0';
        }
        bson_destroy(&reply);
        return -1;
    }

    bson_destroy(&reply);

    return (int)matched;
}

int ocs_db_init(void)
{
    mongoc_client_t *client = NULL;

    if (!ogs_mongoc()->client) {
        ogs_error("MongoDB client not initialized");
        return OGS_ERROR;
    }

    client = (mongoc_client_t *)ogs_mongoc()->client;

    db_state.collection.session =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_sessions");
    if (!db_state.collection.session) {
        ogs_error("Failed to open ocs_sessions collection");
        return OGS_ERROR;
    }

    db_state.collection.usage =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_usage_records");
    if (!db_state.collection.usage) {
        ogs_error("Failed to open ocs_usage_records collection");
        return OGS_ERROR;
    }

    db_state.collection.subscriber =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_subscribers");
    if (!db_state.collection.subscriber) {
        ogs_error("Failed to open ocs_subscribers collection");
        return OGS_ERROR;
    }

    db_state.collection.balance =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_balances");
    if (!db_state.collection.balance) {
        ogs_error("Failed to open ocs_balances collection");
        return OGS_ERROR;
    }

    db_state.collection.tariff_plan =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_tariff_plans");
    if (!db_state.collection.tariff_plan) {
        ogs_error("Failed to open ocs_tariff_plans collection");
        return OGS_ERROR;
    }

    db_state.collection.outcome =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_gy_request_outcomes");
    if (!db_state.collection.outcome) {
        ogs_error("Failed to open ocs_gy_request_outcomes collection");
        return OGS_ERROR;
    }

    db_state.collection.allocation =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_gy_allocations");
    if (!db_state.collection.allocation) {
        ogs_error("Failed to open ocs_gy_allocations collection");
        return OGS_ERROR;
    }

    db_state.collection.archive =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_gy_operation_archive");
    if (!db_state.collection.archive) {
        ogs_error("Failed to open ocs_gy_operation_archive collection");
        return OGS_ERROR;
    }

    db_state.collection.ro_archive =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_ro_voice_operation_archive");
    if (!db_state.collection.ro_archive) {
        ogs_error("Failed to open ocs_ro_voice_operation_archive collection");
        return OGS_ERROR;
    }

    db_state.collection.reservation =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_reservations");
    if (!db_state.collection.reservation) {
        ogs_error("Failed to open ocs_reservations collection");
        return OGS_ERROR;
    }

    db_state.collection.event =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_events");
    if (!db_state.collection.event) {
        ogs_error("Failed to open ocs_events collection");
        return OGS_ERROR;
    }

    db_state.collection.config =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_config");
    if (!db_state.collection.config) {
        ogs_error("Failed to open ocs_config collection");
        return OGS_ERROR;
    }

    db_state.collection.recon_anomaly =
        mongoc_client_get_collection(client, ogs_mongoc()->name,
                "ocs_reconciliation_anomalies");
    if (!db_state.collection.recon_anomaly) {
        ogs_error("Failed to open ocs_reconciliation_anomalies collection");
        return OGS_ERROR;
    }

    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        snprintf(db_state.instance_id, sizeof(db_state.instance_id),
                "%ld.%09ld-%p", (long)ts.tv_sec, (long)ts.tv_nsec,
                (void *)&db_state);
    }
    db_state.initialized = true;
    gy_usage_schema_scan();

    ogs_info("[ocs] MongoDB collections initialized: "
             "ocs_sessions, ocs_usage_records, "
             "ocs_subscribers, ocs_balances, ocs_tariff_plans, "
             "ocs_reservations, ocs_events, ocs_config, "
             "ocs_reconciliation_anomalies");

    return OGS_OK;
}

void ocs_db_final(void)
{
    if (db_state.collection.session)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.session);
    if (db_state.collection.usage)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.usage);
    if (db_state.collection.subscriber)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.subscriber);
    if (db_state.collection.balance)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.balance);
    if (db_state.collection.tariff_plan)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.tariff_plan);
    if (db_state.collection.reservation)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.reservation);
    if (db_state.collection.event)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.event);
    if (db_state.collection.config)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.config);
    if (db_state.collection.recon_anomaly)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.recon_anomaly);
    if (db_state.collection.archive)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.archive);
    if (db_state.collection.ro_archive)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.ro_archive);
    if (db_state.collection.allocation)
        mongoc_collection_destroy(
                (mongoc_collection_t *)db_state.collection.allocation);

    db_state.initialized = false;
}

bool ocs_db_subscriber_is_active(const ocs_db_subscriber_t *sub)
{
    if (!sub) return false;
    return strcmp(sub->status, "active") == 0;
}

int ocs_db_find_subscriber_by_imsi(const char *imsi,
        ocs_db_subscriber_t *sub)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !sub) return OGS_ERROR;

    memset(sub, 0, sizeof(ocs_db_subscriber_t));

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.subscriber,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(sub->imsi, bson_iter_utf8(&iter, NULL),
                    sizeof(sub->imsi));
        if (bson_iter_init_find(&iter, doc, "msisdn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(sub->msisdn, bson_iter_utf8(&iter, NULL),
                    sizeof(sub->msisdn));
        if (bson_iter_init_find(&iter, doc, "status") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(sub->status, bson_iter_utf8(&iter, NULL),
                    sizeof(sub->status));
        if (bson_iter_init_find(&iter, doc, "plan_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(sub->plan_id, bson_iter_utf8(&iter, NULL),
                    sizeof(sub->plan_id));
        found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

/*
 * Find subscriber by MSISDN (phone number).
 * Used by Ro interface where S-CSCF sends SIP URI as Subscription-Id
 * instead of IMSI. The SIP URI user part is the MSISDN.
 * Returns OGS_OK if found, OGS_ERROR if not found or on failure.
 */
int ocs_db_find_subscriber_by_msisdn(const char *msisdn,
        ocs_db_subscriber_t *sub)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!msisdn || !sub) return OGS_ERROR;

    memset(sub, 0, sizeof(ocs_db_subscriber_t));

    query = BCON_NEW("msisdn", BCON_UTF8(msisdn));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.subscriber,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(sub->imsi, bson_iter_utf8(&iter, NULL),
                    sizeof(sub->imsi));
        if (bson_iter_init_find(&iter, doc, "msisdn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(sub->msisdn, bson_iter_utf8(&iter, NULL),
                    sizeof(sub->msisdn));
        if (bson_iter_init_find(&iter, doc, "status") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(sub->status, bson_iter_utf8(&iter, NULL),
                    sizeof(sub->status));
        if (bson_iter_init_find(&iter, doc, "plan_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(sub->plan_id, bson_iter_utf8(&iter, NULL),
                    sizeof(sub->plan_id));
        found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

int ocs_db_find_balance_by_imsi(const char *imsi,
        ocs_db_balance_t *bal)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !bal) return OGS_ERROR;

    memset(bal, 0, sizeof(ocs_db_balance_t));

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(bal->imsi, bson_iter_utf8(&iter, NULL),
                    sizeof(bal->imsi));
        if (bson_iter_init_find(&iter, doc, "data_total") &&
            BSON_ITER_HOLDS_INT64(&iter))
            bal->data_total = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_used") &&
            BSON_ITER_HOLDS_INT64(&iter))
            bal->data_used = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_reserved") &&
            BSON_ITER_HOLDS_INT64(&iter))
            bal->data_reserved = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_available") &&
            BSON_ITER_HOLDS_INT64(&iter))
            bal->data_available = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_total") &&
            BSON_ITER_HOLDS_INT64(&iter))
            bal->voice_total = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_used") &&
            BSON_ITER_HOLDS_INT64(&iter))
            bal->voice_used = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_reserved") &&
            BSON_ITER_HOLDS_INT64(&iter))
            bal->voice_reserved = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_available") &&
            BSON_ITER_HOLDS_INT64(&iter))
            bal->voice_available = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "sms_total")) {
            if (BSON_ITER_HOLDS_INT64(&iter))
                bal->sms_total = bson_iter_int64(&iter);
            else if (BSON_ITER_HOLDS_INT32(&iter))
                bal->sms_total = bson_iter_int32(&iter);
        }
        if (bson_iter_init_find(&iter, doc, "sms_used")) {
            if (BSON_ITER_HOLDS_INT64(&iter))
                bal->sms_used = bson_iter_int64(&iter);
            else if (BSON_ITER_HOLDS_INT32(&iter))
                bal->sms_used = bson_iter_int32(&iter);
        }
        if (bson_iter_init_find(&iter, doc, "sms_available")) {
            if (BSON_ITER_HOLDS_INT64(&iter))
                bal->sms_available = bson_iter_int64(&iter);
            else if (BSON_ITER_HOLDS_INT32(&iter))
                bal->sms_available = bson_iter_int32(&iter);
        }
        found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

/* Collection handle accessors for billing-check */
void *ocs_db_get_session_coll(void) { return db_state.collection.session; }
void *ocs_db_get_usage_coll(void) { return db_state.collection.usage; }
void *ocs_db_get_subscriber_coll(void) { return db_state.collection.subscriber; }
void *ocs_db_get_balance_coll(void) { return db_state.collection.balance; }
void *ocs_db_get_reservation_coll(void) { return db_state.collection.reservation; }
void *ocs_db_get_event_coll(void) { return db_state.collection.event; }
void *ocs_db_get_tariff_plan_coll(void) { return db_state.collection.tariff_plan; }
void *ocs_db_get_recon_anomaly_coll(void) { return db_state.collection.recon_anomaly; }

int ocs_db_list_subscribers(const char *imsi,
        ocs_db_subscriber_t *out, size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    size_t count = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    *total_count = 0;

    if (imsi && *imsi)
        query = BCON_NEW("imsi", BCON_UTF8(imsi));
    else
        query = bson_new();

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.subscriber,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        (*total_count)++;
        if (count >= max_out) continue; /* keep counting for total */

        ocs_db_subscriber_t *s = &out[count];
        memset(s, 0, sizeof(*s));

        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->imsi, bson_iter_utf8(&iter, NULL), sizeof(s->imsi));
        if (bson_iter_init_find(&iter, doc, "msisdn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->msisdn, bson_iter_utf8(&iter, NULL), sizeof(s->msisdn));
        if (bson_iter_init_find(&iter, doc, "status") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->status, bson_iter_utf8(&iter, NULL), sizeof(s->status));
        if (bson_iter_init_find(&iter, doc, "plan_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->plan_id, bson_iter_utf8(&iter, NULL), sizeof(s->plan_id));
        count++;
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    return OGS_OK;
}

int ocs_db_list_balances(const char *imsi,
        ocs_db_balance_t *out, size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    size_t count = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    *total_count = 0;

    if (imsi && *imsi)
        query = BCON_NEW("imsi", BCON_UTF8(imsi));
    else
        query = bson_new();

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        (*total_count)++;
        if (count >= max_out) continue;

        ocs_db_balance_t *b = &out[count];
        memset(b, 0, sizeof(*b));

        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(b->imsi, bson_iter_utf8(&iter, NULL), sizeof(b->imsi));
        if (bson_iter_init_find(&iter, doc, "data_total") &&
            BSON_ITER_HOLDS_INT64(&iter))
            b->data_total = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_used") &&
            BSON_ITER_HOLDS_INT64(&iter))
            b->data_used = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_reserved") &&
            BSON_ITER_HOLDS_INT64(&iter))
            b->data_reserved = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_available") &&
            BSON_ITER_HOLDS_INT64(&iter))
            b->data_available = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_total") &&
            BSON_ITER_HOLDS_INT64(&iter))
            b->voice_total = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_used") &&
            BSON_ITER_HOLDS_INT64(&iter))
            b->voice_used = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_reserved") &&
            BSON_ITER_HOLDS_INT64(&iter))
            b->voice_reserved = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_available") &&
            BSON_ITER_HOLDS_INT64(&iter))
            b->voice_available = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "sms_total")) {
            if (BSON_ITER_HOLDS_INT64(&iter))
                b->sms_total = bson_iter_int64(&iter);
            else if (BSON_ITER_HOLDS_INT32(&iter))
                b->sms_total = bson_iter_int32(&iter);
        }
        if (bson_iter_init_find(&iter, doc, "sms_used")) {
            if (BSON_ITER_HOLDS_INT64(&iter))
                b->sms_used = bson_iter_int64(&iter);
            else if (BSON_ITER_HOLDS_INT32(&iter))
                b->sms_used = bson_iter_int32(&iter);
        }
        if (bson_iter_init_find(&iter, doc, "sms_available")) {
            if (BSON_ITER_HOLDS_INT64(&iter))
                b->sms_available = bson_iter_int64(&iter);
            else if (BSON_ITER_HOLDS_INT32(&iter))
                b->sms_available = bson_iter_int32(&iter);
        }
        count++;
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    return OGS_OK;
}

int ocs_db_find_tariff_plan(const char *plan_id,
        ocs_db_tariff_plan_t *plan)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!plan_id || !plan) return OGS_ERROR;

    memset(plan, 0, sizeof(ocs_db_tariff_plan_t));

    query = BCON_NEW("plan_id", BCON_UTF8(plan_id));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.tariff_plan,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "plan_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(plan->plan_id, bson_iter_utf8(&iter, NULL),
                    sizeof(plan->plan_id));
        if (bson_iter_init_find(&iter, doc, "quota_per_grant")) {
            if (BSON_ITER_HOLDS_INT64(&iter))
                plan->quota_per_grant = bson_iter_int64(&iter);
            else if (BSON_ITER_HOLDS_INT32(&iter))
                plan->quota_per_grant = bson_iter_int32(&iter);
        }
        if (bson_iter_init_find(&iter, doc, "validity_time") &&
            BSON_ITER_HOLDS_INT32(&iter))
            plan->validity_time = bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "volume_threshold")) {
            if (BSON_ITER_HOLDS_INT64(&iter))
                plan->volume_threshold = bson_iter_int64(&iter);
            else if (BSON_ITER_HOLDS_INT32(&iter))
                plan->volume_threshold = bson_iter_int32(&iter);
        }
        found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

int ocs_db_find_tariff_rule_by_apn(const char *plan_id, const char *apn,
        ocs_db_tariff_rule_t *rule)
{
    /*
     * Legacy helper: resolve an APN-generic rule through the same deterministic
     * selector so it cannot depend on the rules-array order.
     */
    return ocs_db_select_tariff_rule(plan_id, apn, 0, 0, rule, NULL) ==
            OCS_TARIFF_SELECT_OK ? OGS_OK : OGS_ERROR;
}

/*
 * Deterministic tariff rule selection (see ocs-db.h for the contract).
 *
 * The rules array is scanned completely: no early exit, no dependence on the
 * physical order, and priority participates in the ranking. Equal specificity
 * and priority with different charging behaviour is reported as ambiguous
 * instead of silently picking one.
 */

typedef struct {
    ocs_db_tariff_rule_t rule;
    char order_key[80];   /* rule_id, or "#<index>" when the id is missing */
    int rg_exact;
    int si_exact;
    int level;
    int quota_present;
    int validity_present;
} ocs_tariff_candidate_t;

static int ocs_tariff_rule_int(bson_iter_t *it, int64_t *out)
{
    if (BSON_ITER_HOLDS_INT64(it)) {
        *out = bson_iter_int64(it);
        return 1;
    }
    if (BSON_ITER_HOLDS_INT32(it)) {
        *out = bson_iter_int32(it);
        return 1;
    }
    return 0;
}

static void ocs_tariff_parse_rule(bson_iter_t *rules_iter, int index,
        ocs_tariff_candidate_t *cand, int *flags)
{
    bson_iter_t child;
    int have_id = 0;

    memset(cand, 0, sizeof(*cand));
    snprintf(cand->order_key, sizeof(cand->order_key), "#%d", index);

    if (!bson_iter_recurse(rules_iter, &child))
        return;

    while (bson_iter_next(&child)) {
        const char *key = bson_iter_key(&child);

        if (!strcmp(key, "rule_id") && BSON_ITER_HOLDS_UTF8(&child)) {
            ogs_cpystrn(cand->rule.rule_id, bson_iter_utf8(&child, NULL),
                    sizeof(cand->rule.rule_id));
            have_id = cand->rule.rule_id[0] != '\0';
        } else if (!strcmp(key, "apn") && BSON_ITER_HOLDS_UTF8(&child)) {
            ogs_cpystrn(cand->rule.apn, bson_iter_utf8(&child, NULL),
                    sizeof(cand->rule.apn));
        } else if (!strcmp(key, "rating_group")) {
            if (!ocs_tariff_rule_int(&child, &cand->rule.rating_group))
                *flags |= OCS_TARIFF_FLAG_INVALID_FIELD_TYPE;
        } else if (!strcmp(key, "service_identifier")) {
            if (!ocs_tariff_rule_int(&child,
                        &cand->rule.service_identifier))
                *flags |= OCS_TARIFF_FLAG_INVALID_FIELD_TYPE;
        } else if (!strcmp(key, "unit") && BSON_ITER_HOLDS_UTF8(&child)) {
            ogs_cpystrn(cand->rule.unit, bson_iter_utf8(&child, NULL),
                    sizeof(cand->rule.unit));
        } else if (!strcmp(key, "charging_type") &&
                   BSON_ITER_HOLDS_UTF8(&child)) {
            ogs_cpystrn(cand->rule.charging_type,
                    bson_iter_utf8(&child, NULL),
                    sizeof(cand->rule.charging_type));
        } else if (!strcmp(key, "quota_per_grant")) {
            if (!ocs_tariff_rule_int(&child, &cand->rule.quota_per_grant))
                *flags |= OCS_TARIFF_FLAG_INVALID_FIELD_TYPE;
            else
                cand->quota_present = 1;
        } else if (!strcmp(key, "validity_time")) {
            if (!ocs_tariff_rule_int(&child, &cand->rule.validity_time))
                *flags |= OCS_TARIFF_FLAG_INVALID_FIELD_TYPE;
            else
                cand->validity_present = 1;
        } else if (!strcmp(key, "volume_threshold")) {
            if (!ocs_tariff_rule_int(&child,
                        &cand->rule.volume_threshold))
                *flags |= OCS_TARIFF_FLAG_INVALID_FIELD_TYPE;
        } else if (!strcmp(key, "priority")) {
            int64_t priority = 0;

            if (!ocs_tariff_rule_int(&child, &priority)) {
                *flags |= OCS_TARIFF_FLAG_INVALID_PRIORITY;
            } else if (priority > INT32_MAX) {
                cand->rule.priority = INT32_MAX;
                *flags |= OCS_TARIFF_FLAG_INVALID_PRIORITY;
            } else if (priority < INT32_MIN) {
                cand->rule.priority = INT32_MIN;
                *flags |= OCS_TARIFF_FLAG_INVALID_PRIORITY;
            } else {
                cand->rule.priority = (int)priority;
            }
        }
    }

    if (!have_id) {
        *flags |= OCS_TARIFF_FLAG_MISSING_RULE_ID;
        cand->rule.rule_id[0] = '\0';
    } else {
        ogs_cpystrn(cand->order_key, cand->rule.rule_id,
                sizeof(cand->order_key));
    }
}

/*
 * Eligibility and specificity. Returns 0 when the rule cannot charge this
 * request. level = 2 * (rating-group exact) + (service-identifier exact).
 */
/*
 * Identifiers are Unsigned32 on the wire. A persisted value outside that range
 * cannot represent a protocol identifier: it is flagged as invalid and never
 * becomes a generic default.
 */
static int ocs_tariff_rule_id_valid(int64_t value)
{
    return value >= 0 && value <= (int64_t)UINT32_MAX;
}

static int ocs_tariff_eligible(ocs_tariff_candidate_t *cand,
        int64_t rating_group, int rg_present,
        int64_t service_identifier, int si_present)
{
    if (rg_present) {
        if (!ocs_tariff_rule_id_valid(cand->rule.rating_group))
            return 0;
        if (cand->rule.rating_group == rating_group)
            cand->rg_exact = 1;
        else if (cand->rule.rating_group == 0 && rating_group != 0)
            cand->rg_exact = 0;
        else
            return 0;
    } else {
        if (cand->rule.rating_group != 0)
            return 0;
    }

    if (si_present) {
        if (!ocs_tariff_rule_id_valid(cand->rule.service_identifier))
            return 0;
        if (cand->rule.service_identifier == service_identifier)
            cand->si_exact = 1;
        else if (cand->rule.service_identifier == 0 &&
                 service_identifier != 0)
            cand->si_exact = 0;
        else
            return 0;
    } else {
        if (cand->rule.service_identifier != 0)
            return 0;
    }

    cand->level = cand->rg_exact * 2 + cand->si_exact;
    return 1;
}

/* Equivalent charging behaviour: same unit, type and quantitative policy. */
static int ocs_tariff_same_decision(const ocs_db_tariff_rule_t *a,
        const ocs_db_tariff_rule_t *b)
{
    return !strcmp(a->charging_type, b->charging_type) &&
           !strcmp(a->unit, b->unit) &&
           a->quota_per_grant == b->quota_per_grant &&
           a->validity_time == b->validity_time &&
           a->volume_threshold == b->volume_threshold;
}

static ocs_tariff_select_status_t ocs_tariff_select(
        const char *plan_id, const char *apn,
        int64_t rating_group, int rg_present,
        int64_t service_identifier, int si_present,
        ocs_db_tariff_rule_t *rule,
        ocs_db_tariff_decision_t *decision)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter, rules_iter;
    ocs_tariff_candidate_t best;
    int have_best = 0;
    int ambiguous = 0;
    int flags = 0;
    int total = 0;
    int eligible = 0;
    int best_priority = 0;
    char conflict_id[64] = "";
    char seen_ids[64][64];
    int seen_count = 0;
    int index = 0;
    ocs_tariff_select_status_t status = OCS_TARIFF_SELECT_ERROR;

    if (decision)
        memset(decision, 0, sizeof(*decision));

    if (!db_state.initialized) return OCS_TARIFF_SELECT_ERROR;
    if (!plan_id || !apn || !rule) return OCS_TARIFF_SELECT_ERROR;

    memset(rule, 0, sizeof(*rule));
    memset(&best, 0, sizeof(best));

    if (decision) {
        ogs_cpystrn(decision->plan_id, plan_id, sizeof(decision->plan_id));
        ogs_cpystrn(decision->apn, apn, sizeof(decision->apn));
        decision->rating_group = rating_group;
        decision->service_identifier = service_identifier;
        decision->rg_present = rg_present;
        decision->si_present = si_present;
    }

    query = BCON_NEW("plan_id", BCON_UTF8(plan_id));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.tariff_plan,
            query, opts, NULL);

    if (!mongoc_cursor_next(cursor, &doc)) {
        if (decision)
            ogs_cpystrn(decision->reason, "plan_not_found",
                    sizeof(decision->reason));
        status = OCS_TARIFF_SELECT_NO_MATCH;
        goto done;
    }

    if (!bson_iter_init_find(&iter, doc, "rules") ||
        !BSON_ITER_HOLDS_ARRAY(&iter) ||
        !bson_iter_recurse(&iter, &rules_iter)) {
        if (decision)
            ogs_cpystrn(decision->reason, "plan_without_rules",
                    sizeof(decision->reason));
        status = OCS_TARIFF_SELECT_NO_MATCH;
        goto done;
    }

    while (bson_iter_next(&rules_iter)) {
        ocs_tariff_candidate_t cand;

        if (!BSON_ITER_HOLDS_DOCUMENT(&rules_iter))
            continue;

        ocs_tariff_parse_rule(&rules_iter, index, &cand, &flags);
        index++;
        total++;

        if (cand.rule.rule_id[0] && seen_count < 64) {
            int i;
            for (i = 0; i < seen_count; i++) {
                if (!strcmp(seen_ids[i], cand.rule.rule_id)) {
                    flags |= OCS_TARIFF_FLAG_DUPLICATE_RULE_ID;
                    break;
                }
            }
            if (i == seen_count)
                ogs_cpystrn(seen_ids[seen_count++],
                        cand.rule.rule_id, 64);
        }

        if (cand.rule.apn[0] && strcmp(cand.rule.apn, apn) != 0)
            continue;
        if (!cand.rule.apn[0])
            continue;
        if (!ocs_tariff_eligible(&cand, rating_group, rg_present,
                    service_identifier, si_present))
            continue;

        eligible++;

        if (!have_best || cand.level > best.level) {
            best = cand;
            have_best = 1;
            best_priority = cand.rule.priority;
            ambiguous = 0;
            conflict_id[0] = '\0';
            continue;
        }
        if (cand.level < best.level)
            continue;

        /* Same specificity: priority decides. */
        if (cand.rule.priority > best_priority) {
            best = cand;
            best_priority = cand.rule.priority;
            ambiguous = 0;
            conflict_id[0] = '\0';
            continue;
        }
        if (cand.rule.priority < best_priority)
            continue;

        /*
         * Equal specificity and priority. Equivalent decisions resolve to a
         * stable identity; different decisions are ambiguous configuration.
         */
        if (!ocs_tariff_same_decision(&best.rule, &cand.rule)) {
            ambiguous = 1;
            if (!conflict_id[0])
                ogs_cpystrn(conflict_id, cand.order_key,
                        sizeof(conflict_id));
            continue;
        }
        flags |= OCS_TARIFF_FLAG_EQUIVALENT_DUPLICATES;
        if (strcmp(cand.order_key, best.order_key) < 0)
            best = cand;
    }

    if (decision) {
        decision->candidates_total = total;
        decision->candidates_eligible = eligible;
        decision->flags = flags;
        ogs_cpystrn(decision->conflict_rule_id, conflict_id,
                sizeof(decision->conflict_rule_id));
    }

    if (!have_best) {
        if (decision)
            ogs_cpystrn(decision->reason, "no_eligible_rule",
                    sizeof(decision->reason));
        status = OCS_TARIFF_SELECT_NO_MATCH;
        goto done;
    }

    if (ambiguous) {
        if (decision) {
            ogs_cpystrn(decision->reason, "ambiguous_rules",
                    sizeof(decision->reason));
            decision->specificity = best.level;
            decision->priority = best.rule.priority;
        }
        status = OCS_TARIFF_SELECT_AMBIGUOUS;
        goto done;
    }

    *rule = best.rule;

    if (decision) {
        ogs_cpystrn(decision->rule_id, best.rule.rule_id,
                sizeof(decision->rule_id));
        decision->specificity = best.level;
        decision->priority = best.rule.priority;
        ogs_cpystrn(decision->charging_type, best.rule.charging_type,
                sizeof(decision->charging_type));
        ogs_cpystrn(decision->unit, best.rule.unit,
                sizeof(decision->unit));
        decision->quota_per_grant = best.rule.quota_per_grant;
        decision->rule_quota_present = best.quota_present;
        decision->rule_validity_present = best.validity_present;
        ogs_cpystrn(decision->reason,
                (flags & (OCS_TARIFF_FLAG_MISSING_RULE_ID |
                          OCS_TARIFF_FLAG_DUPLICATE_RULE_ID |
                          OCS_TARIFF_FLAG_INVALID_PRIORITY |
                          OCS_TARIFF_FLAG_INVALID_FIELD_TYPE))
                    ? "selected_invalid_config"
                    : (best.level == 3 ? "exact_match" :
                       best.level == 2 ? "rg_specific" :
                       best.level == 1 ? "si_specific" : "generic_apn"),
                sizeof(decision->reason));
    }
    status = OCS_TARIFF_SELECT_OK;

done:
    if (cursor) mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return status;
}

ocs_tariff_select_status_t ocs_db_select_tariff_rule(
        const char *plan_id, const char *apn,
        int rating_group, int service_identifier,
        ocs_db_tariff_rule_t *rule,
        ocs_db_tariff_decision_t *decision)
{
    return ocs_tariff_select(plan_id, apn,
            (int64_t)rating_group, rating_group > 0,
            (int64_t)service_identifier, service_identifier > 0,
            rule, decision);
}

ocs_tariff_select_status_t ocs_db_select_tariff_rule_u32(
        const char *plan_id, const char *apn,
        uint32_t rating_group, bool rating_group_present,
        uint32_t service_identifier, bool service_identifier_present,
        ocs_db_tariff_rule_t *rule,
        ocs_db_tariff_decision_t *decision)
{
    return ocs_tariff_select(plan_id, apn,
            (int64_t)rating_group, rating_group_present ? 1 : 0,
            (int64_t)service_identifier, service_identifier_present ? 1 : 0,
            rule, decision);
}

int ocs_db_find_tariff_rule(const char *plan_id, const char *apn,
        int rating_group, int service_identifier,
        ocs_db_tariff_rule_t *rule)
{
    return ocs_db_select_tariff_rule(plan_id, apn, rating_group,
            service_identifier, rule, NULL) == OCS_TARIFF_SELECT_OK
            ? OGS_OK : OGS_ERROR;
}

/*
 * List flattened tariff rules (plan + rule fields) with optional filters.
 * Iterates all matching plans and their embedded rules[] array.
 */
int ocs_db_list_tariff_rules(const char *plan_id, const char *rule_id,
        const char *apn, const char *charging_type,
        const int64_t *rating_group, const int64_t *service_identifier,
        ocs_db_tariff_rule_full_t *out, size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter, rules_iter, child_iter;
    size_t count = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    *total_count = 0;

    query = bson_new();

    if (plan_id && *plan_id)
        BSON_APPEND_UTF8(query, "plan_id", plan_id);

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.tariff_plan,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        /* Extract plan-level fields */
        char p_plan_id[64] = {0};
        char p_status[32] = {0};
        char p_created_at[64] = {0};
        char p_updated_at[64] = {0};

        if (bson_iter_init_find(&iter, doc, "plan_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(p_plan_id, bson_iter_utf8(&iter, NULL),
                    sizeof(p_plan_id));

        if (bson_iter_init_find(&iter, doc, "status") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(p_status, bson_iter_utf8(&iter, NULL),
                    sizeof(p_status));
        else
            ogs_cpystrn(p_status, "active", sizeof(p_status));

        /* created_at: could be ISODate or string */
        if (bson_iter_init_find(&iter, doc, "created_at")) {
            if (BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(p_created_at, bson_iter_utf8(&iter, NULL),
                        sizeof(p_created_at));
            else if (BSON_ITER_HOLDS_DATE_TIME(&iter)) {
                int64_t ms = bson_iter_date_time(&iter);
                time_t secs = (time_t)(ms / 1000);
                struct tm tm_val;
                gmtime_r(&secs, &tm_val);
                snprintf(p_created_at, sizeof(p_created_at),
                        "%04d-%02d-%02dT%02d:%02d:%02dZ",
                        (int)(tm_val.tm_year + 1900),
                        (int)(tm_val.tm_mon + 1),
                        (int)tm_val.tm_mday, (int)tm_val.tm_hour,
                        (int)tm_val.tm_min, (int)tm_val.tm_sec);
            }
        }

        if (bson_iter_init_find(&iter, doc, "updated_at")) {
            if (BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(p_updated_at, bson_iter_utf8(&iter, NULL),
                        sizeof(p_updated_at));
            else if (BSON_ITER_HOLDS_DATE_TIME(&iter)) {
                int64_t ms = bson_iter_date_time(&iter);
                time_t secs = (time_t)(ms / 1000);
                struct tm tm_val;
                gmtime_r(&secs, &tm_val);
                snprintf(p_updated_at, sizeof(p_updated_at),
                        "%04d-%02d-%02dT%02d:%02d:%02dZ",
                        (int)(tm_val.tm_year + 1900),
                        (int)(tm_val.tm_mon + 1),
                        (int)tm_val.tm_mday, (int)tm_val.tm_hour,
                        (int)tm_val.tm_min, (int)tm_val.tm_sec);
            }
        }

        /* Iterate embedded rules[] array */
        if (!bson_iter_init_find(&iter, doc, "rules") ||
            !BSON_ITER_HOLDS_ARRAY(&iter) ||
            !bson_iter_recurse(&iter, &rules_iter))
            continue;

        while (bson_iter_next(&rules_iter)) {
            if (!BSON_ITER_HOLDS_DOCUMENT(&rules_iter) ||
                !bson_iter_recurse(&rules_iter, &child_iter))
                continue;

            /* First pass: extract filter-relevant fields */
            const char *r_rule_id = NULL;
            const char *r_apn = NULL;
            const char *r_charging_type = NULL;
            int64_t r_rg = 0;
            int64_t r_si = 0;

            while (bson_iter_next(&child_iter)) {
                const char *key = bson_iter_key(&child_iter);
                if (!strcmp(key, "rule_id") &&
                    BSON_ITER_HOLDS_UTF8(&child_iter))
                    r_rule_id = bson_iter_utf8(&child_iter, NULL);
                else if (!strcmp(key, "apn") &&
                    BSON_ITER_HOLDS_UTF8(&child_iter))
                    r_apn = bson_iter_utf8(&child_iter, NULL);
                else if (!strcmp(key, "charging_type") &&
                    BSON_ITER_HOLDS_UTF8(&child_iter))
                    r_charging_type = bson_iter_utf8(&child_iter, NULL);
                else if (!strcmp(key, "rating_group") &&
                    BSON_ITER_HOLDS_INT64(&child_iter))
                    r_rg = bson_iter_int64(&child_iter);
                else if (!strcmp(key, "rating_group") &&
                    BSON_ITER_HOLDS_INT32(&child_iter))
                    r_rg = bson_iter_int32(&child_iter);
                else if (!strcmp(key, "service_identifier") &&
                    BSON_ITER_HOLDS_INT64(&child_iter))
                    r_si = bson_iter_int64(&child_iter);
                else if (!strcmp(key, "service_identifier") &&
                    BSON_ITER_HOLDS_INT32(&child_iter))
                    r_si = bson_iter_int32(&child_iter);
            }

            /* Apply rule-level filters */
            if (rule_id && *rule_id &&
                (!r_rule_id || strcmp(r_rule_id, rule_id) != 0))
                continue;
            if (apn && *apn &&
                (!r_apn || strcmp(r_apn, apn) != 0))
                continue;
            if (charging_type && *charging_type &&
                (!r_charging_type || strcmp(r_charging_type, charging_type) != 0))
                continue;
            if (rating_group && r_rg != *rating_group)
                continue;
            if (service_identifier && r_si != *service_identifier)
                continue;

            /* Matched — count it */
            (*total_count)++;
            if (count >= max_out) continue;

            /* Second pass: extract all fields into output struct */
            ocs_db_tariff_rule_full_t *r = &out[count];
            memset(r, 0, sizeof(*r));

            ogs_cpystrn(r->plan_id, p_plan_id, sizeof(r->plan_id));
            ogs_cpystrn(r->plan_status, p_status, sizeof(r->plan_status));
            ogs_cpystrn(r->created_at, p_created_at, sizeof(r->created_at));
            ogs_cpystrn(r->updated_at, p_updated_at, sizeof(r->updated_at));
            ogs_cpystrn(r->unit, "octets", sizeof(r->unit));

            r->rating_group = r_rg;
            r->service_identifier = r_si;
            if (r_apn)
                ogs_cpystrn(r->apn, r_apn, sizeof(r->apn));
            if (r_charging_type)
                ogs_cpystrn(r->charging_type, r_charging_type,
                        sizeof(r->charging_type));
            if (r_rule_id)
                ogs_cpystrn(r->rule_id, r_rule_id, sizeof(r->rule_id));

            /* Parse remaining fields from the rule document */
            bson_iter_recurse(&rules_iter, &child_iter);
            while (bson_iter_next(&child_iter)) {
                const char *key = bson_iter_key(&child_iter);
                if (!strcmp(key, "quota_per_grant") &&
                    BSON_ITER_HOLDS_INT64(&child_iter))
                    r->quota_per_grant = bson_iter_int64(&child_iter);
                else if (!strcmp(key, "quota_per_grant") &&
                    BSON_ITER_HOLDS_INT32(&child_iter))
                    r->quota_per_grant = bson_iter_int32(&child_iter);
                else if (!strcmp(key, "validity_time") &&
                    BSON_ITER_HOLDS_INT32(&child_iter))
                    r->validity_time = bson_iter_int32(&child_iter);
                else if (!strcmp(key, "validity_time") &&
                    BSON_ITER_HOLDS_INT64(&child_iter))
                    r->validity_time = bson_iter_int64(&child_iter);
                else if (!strcmp(key, "volume_threshold") &&
                    BSON_ITER_HOLDS_INT64(&child_iter))
                    r->volume_threshold = bson_iter_int64(&child_iter);
                else if (!strcmp(key, "volume_threshold") &&
                    BSON_ITER_HOLDS_INT32(&child_iter))
                    r->volume_threshold = bson_iter_int32(&child_iter);
                else if (!strcmp(key, "priority") &&
                    BSON_ITER_HOLDS_INT32(&child_iter))
                    r->priority = bson_iter_int32(&child_iter);
                else if (!strcmp(key, "priority") &&
                    BSON_ITER_HOLDS_INT64(&child_iter))
                    r->priority = (int)bson_iter_int64(&child_iter);
                else if (!strcmp(key, "unit") &&
                    BSON_ITER_HOLDS_UTF8(&child_iter)) {
                    ogs_cpystrn(r->unit,
                            bson_iter_utf8(&child_iter, NULL),
                            sizeof(r->unit));
                }
            }

            /* rule_status: check if rule has explicit status field */
            bson_iter_recurse(&rules_iter, &child_iter);
            while (bson_iter_next(&child_iter)) {
                if (!strcmp(bson_iter_key(&child_iter), "status") &&
                    BSON_ITER_HOLDS_UTF8(&child_iter)) {
                    ogs_cpystrn(r->rule_status,
                            bson_iter_utf8(&child_iter, NULL),
                            sizeof(r->rule_status));
                    break;
                }
            }
            if (!r->rule_status[0])
                ogs_cpystrn(r->rule_status, "active",
                        sizeof(r->rule_status));

            count++;
        }
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    return OGS_OK;
}

int ocs_db_insert_session(const char *session_id, const char *imsi,
        const char *apn, int cc_request_number, uint64_t granted_octets,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *tariff_rule_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    doc = BCON_NEW(
            "session_id", BCON_UTF8(session_id ? session_id : ""),
            "imsi", BCON_UTF8(imsi ? imsi : ""),
            "apn", BCON_UTF8(apn ? apn : ""),
            "state", BCON_UTF8("active"),
            "cc_request_number", BCON_INT32(cc_request_number),
            "granted_total", BCON_INT64((int64_t)granted_octets),
            "used_total", BCON_INT64(0),
            "rating_group", BCON_INT64((int64_t)rating_group),
            "service_identifier", BCON_INT64((int64_t)service_identifier),
            "rating_group_present", BCON_BOOL(rating_group_present ? true : false),
            "service_identifier_present",
                BCON_BOOL(service_identifier_present ? true : false),
            "tariff_rule_id", BCON_UTF8(tariff_rule_id ? tariff_rule_id : ""),
            "started_at", BCON_UTF8(timestamp),
            "last_update_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_INSERT_NONE, doc, NULL, &error)) {
        ogs_error("[ocs] MongoDB insert session failed: %s", error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(doc);
    return OGS_OK;
}

int ocs_db_update_session(const char *session_id, int cc_request_number,
        uint64_t used_octets)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("session_id", BCON_UTF8(session_id ? session_id : ""));
    update = BCON_NEW(
            "$set",
            "{",
                "cc_request_number", BCON_INT32(cc_request_number),
                "last_update_at", BCON_UTF8(timestamp),
            "}",
            "$inc",
            "{",
                "used_total", BCON_INT64((int64_t)used_octets),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB update session failed: %s", error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Get current state of a session by session_id.
 * Fills state_buf with "active", "closing", "closed", etc.
 * Returns OGS_OK if found, OGS_ERROR if not found or error.
 */
int ocs_db_session_owner_conflict(const char *session_id, const char *imsi)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    int conflict = 0;

    if (!db_state.initialized || !session_id || !session_id[0] ||
            !imsi || !imsi[0])
        return 0;
    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    opts = BCON_NEW("projection", "{", "imsi", BCON_INT32(1), "}");
    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, opts, NULL);
    while (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t iter;
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter)) {
            const char *owner = bson_iter_utf8(&iter, NULL);
            if (owner && owner[0] && strcmp(owner, imsi) != 0) {
                conflict = 1;
                break;
            }
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] session owner check failed: %s", error.message);
        conflict = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return conflict;
}

int ocs_db_get_session_state(const char *session_id,
        char *state_buf, size_t state_buf_len)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !state_buf || state_buf_len == 0) return OGS_ERROR;

    state_buf[0] = '\0';

    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    opts = BCON_NEW(
            "limit", BCON_INT64(1),
            "projection", "{", "state", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&iter)) {
            const char *s = bson_iter_utf8(&iter, NULL);
            if (s) ogs_cpystrn(state_buf, s, state_buf_len);
        }
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return state_buf[0] ? OGS_OK : OGS_ERROR;
}

static int gy_session_has_admission(const bson_t *doc, const char *id)
{
    bson_iter_t it, sub;

    if (!bson_iter_init_find(&it, doc, "admissions") ||
        !BSON_ITER_HOLDS_DOCUMENT(&it))
        return 0;
    bson_iter_recurse(&it, &sub);
    while (bson_iter_next(&sub)) {
        if (!strcmp(bson_iter_key(&sub), id))
            return 1;
    }
    return 0;
}

int ocs_db_session_admit_owned(const char *session_id,
        const char *admission_id, const char *owner_request_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    char path[96];
    char at_path[128];
    char instance_path[128];
    char timestamp[32];
    bson_error_t error;
    int matched;
    int has_owner = owner_request_id && owner_request_id[0];
    size_t oi;

    if (!db_state.initialized || !session_id || !admission_id)
        return OGS_ERROR;
    if (has_owner) {
        if (strlen(owner_request_id) != 64)
            return OGS_ERROR;
        for (oi = 0; oi < 64; oi++) {
            char ch = owner_request_id[oi];

            if (!((ch >= '0' && ch <= '9') ||
                  (ch >= 'a' && ch <= 'f')))
                return OGS_ERROR;
        }
    }
    if (strlen(admission_id) > 63)
        return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));
    snprintf(path, sizeof(path), "admissions.%s", admission_id);
    snprintf(at_path, sizeof(at_path), "%s.at", path);
    snprintf(instance_path, sizeof(instance_path), "%s.instance", path);

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("active"),
            path, "{", "$exists", BCON_BOOL(false), "}");
    if (has_owner) {
        update = BCON_NEW(
                "$inc", "{", "admission_count", BCON_INT32(1), "}",
                "$set", "{",
                    path, "{",
                        "at", BCON_INT64((int64_t)time(NULL)),
                        "instance", BCON_UTF8(db_state.instance_id),
                        "request_id", BCON_UTF8(owner_request_id),
                    "}",
                    "updated_at", BCON_UTF8(timestamp),
                "}");
    } else {
        update = BCON_NEW(
                "$inc", "{", "admission_count", BCON_INT32(1), "}",
                "$set", "{",
                    path, "{",
                        "at", BCON_INT64((int64_t)time(NULL)),
                        "instance", BCON_UTF8(db_state.instance_id),
                    "}",
                    "updated_at", BCON_UTF8(timestamp),
                "}");
    }

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.session,
            query, update, &error);
    if (matched == 0) {
        /*
         * The CAS can miss for two reasons: the session is no longer active,
         * or this exact admission is already installed (retry). Only the
         * latter is success; a closing/closed session never admits a grant.
         */
        bson_t *read_q = BCON_NEW("session_id", BCON_UTF8(session_id));
        mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.session,
                read_q, NULL, NULL);
        const bson_t *doc = NULL;
        int admitted = 0;

        if (mongoc_cursor_next(cursor, &doc)) {
            bson_iter_t it;
            if (bson_iter_init_find(&it, doc, "state") &&
                BSON_ITER_HOLDS_UTF8(&it) &&
                !strcmp(bson_iter_utf8(&it, NULL), "active") &&
                gy_session_has_admission(doc, admission_id))
                admitted = 1;
        }
        mongoc_cursor_destroy(cursor);
        bson_destroy(read_q);
        if (!admitted) {
            ogs_warn("[ocs] session admission refused: session=%s "
                     "admission=%s (session not active or already closing)",
                    session_id, admission_id);
            matched = -1;
        } else {
            /*
             * A retry (possibly after a restart) adopts the existing token but
             * refreshes its volatile owner fields, so the stale-admission
             * sweep cannot mistake the live worker for a leftover.  The
             * additive owner locator (request_id) is immutable: it is only
             * written when the token is first installed, never added to a
             * legacy token or overwritten by a later retry.
             */
            bson_t *refresh_q = BCON_NEW("session_id", BCON_UTF8(session_id));
            bson_t *refresh_u;
            bson_error_t refresh_error;

            refresh_u = BCON_NEW(
                    "$set", "{",
                        at_path, BCON_INT64((int64_t)time(NULL)),
                        instance_path, BCON_UTF8(db_state.instance_id),
                    "}");
            (void)ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.session,
                    refresh_q, refresh_u, &refresh_error);
            bson_destroy(refresh_q);
            bson_destroy(refresh_u);
            matched = 1;
        }
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        if (error.message[0])
            ogs_error("[ocs] session admission failed: %s", error.message);
        return OGS_ERROR;
    }
    return OGS_OK;
}

int ocs_db_session_admit(const char *session_id, const char *admission_id)
{
    return ocs_db_session_admit_owned(session_id, admission_id, NULL);
}

int ocs_db_session_release_admission(const char *session_id,
        const char *admission_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    char path[96];
    char timestamp[32];
    bson_error_t error;
    int matched;

    if (!db_state.initialized || !session_id || !admission_id)
        return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));
    snprintf(path, sizeof(path), "admissions.%s", admission_id);

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            path, "{", "$exists", BCON_BOOL(true), "}");
    update = BCON_NEW(
            "$unset", "{", path, BCON_UTF8(""), "}",
            "$inc", "{", "admission_count", BCON_INT32(-1), "}",
            "$set", "{", "updated_at", BCON_UTF8(timestamp), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.session,
            query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    /* Already released, or the session was removed: nothing to undo. */
    if (matched < 0) {
        ogs_error("[ocs] session admission release failed: %s", error.message);
        return OGS_ERROR;
    }
    return OGS_OK;
}

int ocs_db_close_session(const char *session_id, uint64_t final_octets)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OCS_DB_CLOSE_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("session_id", BCON_UTF8(session_id ? session_id : ""));
    update = BCON_NEW(
            "$set",
            "{",
                "state", BCON_UTF8("closed"),
                "closed_at", BCON_UTF8(timestamp),
            "}",
            "$inc",
            "{",
                "used_total", BCON_INT64((int64_t)final_octets),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB close session failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OCS_DB_CLOSE_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OCS_DB_CLOSE_OK;
}

/*
 * Write lifecycle config marker to MongoDB (ocs_config collection).
 * Upserts a single document with key="session_lifecycle".
 * CLI tools read this to verify allow_manual_cleanup state.
 */
int ocs_db_write_lifecycle_config(bool enabled, bool dry_run,
        bool periodic_scan, bool allow_manual_cleanup,
        bool allow_orphan_reconciliation)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("key", BCON_UTF8("session_lifecycle"));
    update = BCON_NEW(
            "$set",
            "{",
                "schema_version", BCON_INT32(1),
                "config_source", BCON_UTF8("v1_legacy"),
                "enabled", BCON_BOOL(enabled),
                "dry_run", BCON_BOOL(dry_run),
                "periodic_scan", BCON_BOOL(periodic_scan),
                "allow_manual_cleanup", BCON_BOOL(allow_manual_cleanup),
                "allow_orphan_reconciliation", BCON_BOOL(allow_orphan_reconciliation),
                "updated_at", BCON_UTF8(timestamp),
            "}",
            "$setOnInsert",
            "{",
                "key", BCON_UTF8("session_lifecycle"),
                "created_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.config,
            MONGOC_UPDATE_UPSERT, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB write lifecycle config failed: %s",
                error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    ogs_info("[ocs] lifecycle config written to MongoDB: "
             "enabled=%d dry_run=%d periodic_scan=%d allow_manual_cleanup=%d",
            enabled, dry_run, periodic_scan, allow_manual_cleanup);

    return OGS_OK;
}

/*
 * Write lifecycle config marker with APN allowlist to MongoDB.
 * Extends ocs_db_write_lifecycle_config with cleanup_apn_allowlist array.
 */
int ocs_db_write_lifecycle_config_with_apn(bool enabled, bool dry_run,
        bool periodic_scan, bool allow_manual_cleanup,
        bool allow_orphan_reconciliation,
        const char apn_allowlist[][100], int apn_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *apn_array = NULL;
    bson_error_t error;
    char timestamp[32];
    int i;

    if (!db_state.initialized) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    /* Build APN allowlist BSON array */
    apn_array = bson_new();
    for (i = 0; i < apn_count; i++) {
        char key[16];
        snprintf(key, sizeof(key), "%d", i);
        bson_append_utf8(apn_array, key, -1,
                apn_allowlist[i], -1);
    }

    query = BCON_NEW("key", BCON_UTF8("session_lifecycle"));
    update = BCON_NEW(
            "$set",
            "{",
                "schema_version", BCON_INT32(1),
                "config_source", BCON_UTF8("v1_legacy"),
                "enabled", BCON_BOOL(enabled),
                "dry_run", BCON_BOOL(dry_run),
                "periodic_scan", BCON_BOOL(periodic_scan),
                "allow_manual_cleanup", BCON_BOOL(allow_manual_cleanup),
                "allow_orphan_reconciliation", BCON_BOOL(allow_orphan_reconciliation),
                "cleanup_apn_allowlist", BCON_ARRAY(apn_array),
                "updated_at", BCON_UTF8(timestamp),
            "}",
            "$setOnInsert",
            "{",
                "key", BCON_UTF8("session_lifecycle"),
                "created_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.config,
            MONGOC_UPDATE_UPSERT, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB write lifecycle config with APN failed: %s",
                error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    bson_destroy(apn_array);

    ogs_info("[ocs] lifecycle config written to MongoDB: "
             "enabled=%d dry_run=%d periodic_scan=%d "
             "allow_manual_cleanup=%d apn_allowlist_count=%d",
            enabled, dry_run, periodic_scan, allow_manual_cleanup, apn_count);

    return OGS_OK;
}

/*
 * Helper to build a BSON array from a 2D char array.
 */
static bson_t *build_apn_bson_array(const char apn_list[][100], int count)
{
    bson_t *arr = bson_new();
    int i;
    for (i = 0; i < count; i++) {
        char key[16];
        snprintf(key, sizeof(key), "%d", i);
        bson_append_utf8(arr, key, -1, apn_list[i], -1);
    }
    return arr;
}

int ocs_db_write_lifecycle_config_v2(bool enabled, bool dry_run,
        bool periodic_scan, bool allow_manual_cleanup,
        bool allow_orphan_reconciliation,
        const char legacy_apn_allowlist[][100], int legacy_count,
        const char session_only_apn[][100], int session_only_count,
        bool session_only_set,
        const char safe_apn[][100], int safe_count, bool safe_set,
        const char orphan_apn[][100], int orphan_count, bool orphan_set,
        int apn_policy_version, int scan_interval,
        int schema_version, const char *config_source,
        const char *config_schema, int legacy_fields_mapped)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *legacy_arr = NULL;
    bson_t *session_only_arr = NULL;
    bson_t *safe_arr = NULL;
    bson_t *orphan_arr = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    legacy_arr = build_apn_bson_array(legacy_apn_allowlist, legacy_count);
    session_only_arr = build_apn_bson_array(session_only_apn, session_only_count);
    safe_arr = build_apn_bson_array(safe_apn, safe_count);
    orphan_arr = build_apn_bson_array(orphan_apn, orphan_count);

    query = BCON_NEW("key", BCON_UTF8("session_lifecycle"));
    update = BCON_NEW(
            "$set",
            "{",
                "schema_version", BCON_INT32(schema_version),
                "config_source", BCON_UTF8(config_source ? config_source : "unknown"),
                "config_schema", BCON_UTF8(config_schema ? config_schema : "unified"),
                "legacy_fields_mapped", BCON_INT32(legacy_fields_mapped),
                "enabled", BCON_BOOL(enabled),
                "dry_run", BCON_BOOL(dry_run),
                "periodic_scan", BCON_BOOL(periodic_scan),
                "allow_manual_cleanup", BCON_BOOL(allow_manual_cleanup),
                "allow_orphan_reconciliation", BCON_BOOL(allow_orphan_reconciliation),
                "cleanup_apn_allowlist", BCON_ARRAY(legacy_arr),
                "session_only_apn_allowlist", BCON_ARRAY(session_only_arr),
                "session_only_apn_allowlist_set", BCON_BOOL(session_only_set),
                "safe_cleanup_apn_allowlist", BCON_ARRAY(safe_arr),
                "safe_cleanup_apn_allowlist_set", BCON_BOOL(safe_set),
                "orphan_reconcile_apn_allowlist", BCON_ARRAY(orphan_arr),
                "orphan_reconcile_apn_allowlist_set", BCON_BOOL(orphan_set),
                "apn_policy_version", BCON_INT32(apn_policy_version),
                "scan_interval", BCON_INT32(scan_interval),
                "updated_at", BCON_UTF8(timestamp),
            "}",
            "$setOnInsert",
            "{",
                "key", BCON_UTF8("session_lifecycle"),
                "created_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.config,
            MONGOC_UPDATE_UPSERT, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB write lifecycle config v2 failed: %s",
                error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    bson_destroy(legacy_arr);
    bson_destroy(session_only_arr);
    bson_destroy(safe_arr);
    bson_destroy(orphan_arr);

    ogs_info("[ocs] lifecycle config v2 written to MongoDB: "
             "schema=%d source=%s enabled=%d dry_run=%d policy_version=%d",
            schema_version,
            config_source ? config_source : "unknown",
            enabled, dry_run, apn_policy_version);

    return OGS_OK;
}

/*
 * Update lifecycle marker with IMSI scope mode and allowlist.
 */
int ocs_db_update_lifecycle_marker_imsi_scope(const char *mode,
        const char allowlist[][16], int allowlist_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *imsi_arr = NULL;
    bson_error_t error;
    char timestamp[32];
    int i;

    if (!db_state.initialized) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    imsi_arr = bson_new();
    for (i = 0; i < allowlist_count; i++) {
        char idx[16];
        snprintf(idx, sizeof(idx), "%d", i);
        bson_append_utf8(imsi_arr, idx, -1, allowlist[i], -1);
    }

    query = BCON_NEW("key", BCON_UTF8("session_lifecycle"));
    update = BCON_NEW(
            "$set",
            "{",
                "automatic_imsi_mode", BCON_UTF8(mode ? mode : "deny_all"),
                "automatic_imsi_allowlist", BCON_ARRAY(imsi_arr),
                "automatic_imsi_scope_count", BCON_INT32(allowlist_count),
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.config,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB update lifecycle marker imsi scope failed: %s",
                error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    bson_destroy(imsi_arr);

    return OGS_OK;
}

/*
 * Update lifecycle marker with activation budget config.
 */
int ocs_db_update_lifecycle_marker_activation_budget(int mode,
        int max_cleanup_attempts)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("key", BCON_UTF8("session_lifecycle"));
    update = BCON_NEW(
            "$set",
            "{",
                "activation_budget_mode", BCON_UTF8(mode == 0 ? "limited" : "unlimited"),
                "activation_max_cleanup_attempts", BCON_INT32(max_cleanup_attempts),
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.config,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB update lifecycle marker activation budget failed: %s",
                error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    return OGS_OK;
}

/*
 * Ro-specific DB functions (Phase 27.1).
 */

static const char *ocs_db_ro_role_name(int role_of_node)
{
    switch (role_of_node) {
    case 0:
        return "originating";
    case 1:
        return "terminating";
    default:
        return "unknown";
    }
}

int ocs_db_insert_ro_session(const char *session_id, const char *imsi,
        const char *calling_party, const char *called_party,
        const char *service_context_id,
        int cc_request_number, uint64_t granted_seconds,
        int rating_group, int service_identifier,
        int role_of_node, const char *charging_party,
        const char *imsi_source)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    doc = BCON_NEW(
            "session_id", BCON_UTF8(session_id ? session_id : ""),
            "imsi", BCON_UTF8(imsi ? imsi : ""),
            "apn", BCON_UTF8(""),
            "state", BCON_UTF8("active"),
            "interface_type", BCON_UTF8("ro"),
            "cc_request_number", BCON_INT32(cc_request_number),
            "granted_total", BCON_INT64(0),
            "used_total", BCON_INT64(0),
            "granted_seconds", BCON_INT64((int64_t)granted_seconds),
            "used_seconds", BCON_INT64(0),
            "current_reservation", BCON_INT64((int64_t)granted_seconds),
            "calling_party", BCON_UTF8(calling_party ? calling_party : ""),
            "called_party", BCON_UTF8(called_party ? called_party : ""),
            "service_context_id", BCON_UTF8(service_context_id ? service_context_id : ""),
            "role_of_node", BCON_UTF8(ocs_db_ro_role_name(role_of_node)),
            "charging_party", BCON_UTF8(charging_party ? charging_party : "calling"),
            "imsi_source", BCON_UTF8(imsi_source ? imsi_source : ""),
            "charging_type", BCON_UTF8("voice_time"),
            "rating_group", BCON_INT64(rating_group),
            "service_identifier", BCON_INT64(service_identifier),
            "tariff_rule_id", BCON_UTF8(""),
            "started_at", BCON_UTF8(timestamp),
            "last_update_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_INSERT_NONE, doc, NULL, &error)) {
        ogs_error("[ocs] MongoDB insert ro session failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(doc);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(doc);
    return OGS_OK;
}

int ocs_db_close_ro_session(const char *session_id, uint64_t used_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("session_id", BCON_UTF8(session_id ? session_id : ""));
    update = BCON_NEW(
            "$set",
            "{",
                "state", BCON_UTF8("closed"),
                "closed_at", BCON_UTF8(timestamp),
                "last_update_at", BCON_UTF8(timestamp),
            "}",
            "$inc",
            "{",
                "used_seconds", BCON_INT64((int64_t)used_seconds),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB close ro session failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Update Ro session used_seconds (for CCR-U).
 * Increments used_seconds by add_used_seconds.
 * Also updates last_update_at timestamp.
 */
int ocs_db_update_ro_session_used(const char *session_id,
        uint64_t add_used_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;
    if (!session_id) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    update = BCON_NEW(
            "$set",
            "{",
                "last_update_at", BCON_UTF8(timestamp),
            "}",
            "$inc",
            "{",
                "used_seconds", BCON_INT64((int64_t)add_used_seconds),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB update ro session used_seconds failed: %s",
                error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Update Ro session granted_seconds and current_reservation (for CCR-U).
 * Called after swap_voice_reservation to persist the current grant
 * so CCR-T can compute per-session remaining reservation.
 * - granted_seconds: the current outstanding grant (for reference)
 * - current_reservation: the actual voice_reserved contribution of
 *   this session (used by CCR-T to release exactly this session's share)
 */
int ocs_db_update_ro_session_granted(const char *session_id,
        int64_t granted_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;
    if (!session_id) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    update = BCON_NEW(
            "$set",
            "{",
                "granted_seconds", BCON_INT64(granted_seconds),
                "current_reservation", BCON_INT64(granted_seconds),
                "last_update_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB update ro session granted_seconds failed: %s",
                error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Check if a Ro usage record already exists for the given
 * session_id + cc_request_type + cc_request_number.
 * Used for idempotency: if a duplicate CCR-U arrives,
 * skip the used_seconds accumulation.
 */
bool ocs_db_find_ro_usage_exists(const char *session_id,
        const char *cc_request_type, int cc_request_number)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bool found = false;

    if (!db_state.initialized) return false;
    if (!session_id || !cc_request_type) return false;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cc_request_type", BCON_UTF8(cc_request_type),
            "cc_request_number", BCON_INT32(cc_request_number),
            "interface_type", BCON_UTF8("ro"));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, opts, NULL);
    found = mongoc_cursor_next(cursor, &doc);
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);
    return found;
}

int ocs_db_insert_ro_usage(const char *session_id, const char *imsi,
        const char *calling_party, const char *called_party,
        const char *service_context_id,
        int cc_request_type, int cc_request_number,
        uint64_t used_seconds, uint64_t granted_seconds,
        uint64_t settled_reservation_seconds, uint64_t released_seconds,
        int charged, const char *charging_type,
        int rating_group, int service_identifier,
        int role_of_node, const char *charging_party,
        const char *imsi_source)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];
    const char *type_str;

    if (!db_state.initialized) return OGS_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    switch (cc_request_type) {
    case 1: type_str = "INITIAL"; break;
    case 2: type_str = "UPDATE"; break;
    case 3: type_str = "TERMINATION"; break;
    default: type_str = "UNKNOWN"; break;
    }

    doc = BCON_NEW(
            "session_id", BCON_UTF8(session_id ? session_id : ""),
            "imsi", BCON_UTF8(imsi ? imsi : ""),
            "apn", BCON_UTF8(""),
            "interface_type", BCON_UTF8("ro"),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32(cc_request_number),
            "input_octets", BCON_INT64(0),
            "output_octets", BCON_INT64(0),
            "total_octets", BCON_INT64(0),
            "charging_type", BCON_UTF8(charging_type ? charging_type : "voice_time"),
            "charged", BCON_BOOL(charged ? true : false),
            "result_code", BCON_INT32(2001),
            "granted_octets", BCON_INT64(0),
            "validity_time", BCON_INT32(0),
            "final_unit", BCON_BOOL(false),
            "final_unit_action", BCON_INT32(0),
            "granted_seconds", BCON_INT64((int64_t)granted_seconds),
            "used_seconds", BCON_INT64((int64_t)used_seconds),
            "settled_reservation_seconds",
                BCON_INT64((int64_t)settled_reservation_seconds),
            "released_seconds", BCON_INT64((int64_t)released_seconds),
            "overuse_seconds", BCON_INT64(
                used_seconds > settled_reservation_seconds ?
                (int64_t)(used_seconds - settled_reservation_seconds) : 0),
            "calling_party", BCON_UTF8(calling_party ? calling_party : ""),
            "called_party", BCON_UTF8(called_party ? called_party : ""),
            "role_of_node", BCON_UTF8(ocs_db_ro_role_name(role_of_node)),
            "charging_party", BCON_UTF8(charging_party ? charging_party : "calling"),
            "imsi_source", BCON_UTF8(imsi_source ? imsi_source : ""),
            "service_context_id", BCON_UTF8(service_context_id ? service_context_id : ""),
            "rating_group", BCON_INT64(rating_group),
            "service_identifier", BCON_INT64(service_identifier),
            "tariff_rule_id", BCON_UTF8(""),
            "created_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.usage,
            MONGOC_INSERT_NONE, doc, NULL, &error)) {
        if (error.code == 11000) {
            ogs_info("[ocs] MongoDB insert ro usage duplicate: "
                     "session=%s type=%s cc_request_number=%d",
                    session_id ? session_id : "",
                    type_str, cc_request_number);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(doc);
            return OCS_DB_INSERT_DUPLICATE;
        }
        ogs_error("[ocs] MongoDB insert ro usage failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(doc);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(doc);
    return OCS_DB_INSERT_OK;
}

/*
 * Voice balance operations for Ro charging (Phase 27.3).
 */

/*
 * Reserve voice quota: moves voice_available → voice_reserved.
 * Used by CCR-I and CCR-U to reserve granted_seconds.
 * Returns the voice_available before and after the reservation.
 */
int ocs_db_reserve_voice(const char *session_id, const char *imsi,
        const char *cc_request_type, int cc_request_number,
        int64_t grant_seconds, int32_t result_code,
        int32_t validity_time,
        int64_t *before_available, int64_t *after_available)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char timestamp[32];
    int64_t cur_available = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !session_id) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    /* Read current voice_available */
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "voice_available") &&
            BSON_ITER_HOLDS_INT64(&iter))
            cur_available = bson_iter_int64(&iter);
    }
    mongoc_cursor_destroy(cursor);

    if (before_available) *before_available = cur_available;

    /* Check if enough voice_available */
    if (cur_available < grant_seconds) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(opts);
        return OGS_ERROR;
    }

    /* Update balance: voice_available -= grant, voice_reserved += grant */
    bson_destroy(query);
    bson_destroy(opts);

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_available", BCON_INT64(-grant_seconds),
                "voice_reserved", BCON_INT64(grant_seconds),
            "}",
            "$set",
            "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB reserve voice failed: %s", error.message);
    }

    if (after_available) *after_available = cur_available - grant_seconds;

    ogs_thread_mutex_unlock(&ctx->db_lock);

    /* Insert reservation record */
    {
        bson_t *res_doc = NULL;
        res_doc = BCON_NEW(
                "session_id", BCON_UTF8(session_id),
                "imsi", BCON_UTF8(imsi),
                "apn", BCON_UTF8(""),
                "state", BCON_UTF8("active"),
                "interface_type", BCON_UTF8("ro"),
                "cc_request_type", BCON_UTF8(cc_request_type ? cc_request_type : ""),
                "cc_request_number", BCON_INT32(cc_request_number),
                "rating_group", BCON_INT64(100),
                "service_identifier", BCON_INT64(1000),
                "tariff_rule_id", BCON_UTF8("voice_rg3001_si1"),
                "granted", BCON_INT64(grant_seconds),
                "used", BCON_INT64(0),
                "result_code", BCON_INT32(result_code),
                "validity_time", BCON_INT32(validity_time),
                "final_unit", BCON_BOOL(false),
                "final_unit_action", BCON_INT32(0),
                "created_at", BCON_UTF8(timestamp),
                "updated_at", BCON_UTF8(timestamp));

        ogs_thread_mutex_lock(&ctx->db_lock);
        if (!mongoc_collection_insert(
                (mongoc_collection_t *)db_state.collection.reservation,
                MONGOC_INSERT_NONE, res_doc, NULL, &error)) {
            ogs_error("[ocs] MongoDB insert voice reservation failed: %s",
                    error.message);
        }
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(res_doc);
    }

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Reserve voice quota without inserting a reservation record.
 * Used by CCR-U to avoid duplicate key errors on ocs_reservations.
 * Just moves voice_available → voice_reserved in the balance.
 */
int ocs_db_reserve_voice_no_record(const char *imsi,
        int64_t grant_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_available", BCON_INT64(-grant_seconds),
                "voice_reserved", BCON_INT64(grant_seconds),
            "}",
            "$set",
            "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB reserve voice (no record) failed: %s",
                error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Ro voice operation markers live in the balance document:
 *   ro_voice_ops.<op> = { old_reservation, used, used_after, swap_grant, released }
 * A marker field is written in the same update as the balance change it
 * represents, so its presence is proof the change was applied.
 */
static void ro_voice_field(char *out, size_t len, const char *op_id,
        const char *suffix)
{
    snprintf(out, len, "ro_voice_%s_%s", op_id, suffix);
}

static int ro_voice_op_read_locked(const char *imsi, const char *op_id,
        int64_t *old_reservation, int64_t *used, int64_t *used_after,
        int64_t *swap_grant, int64_t *released, int *found)
{
    bson_t *query = BCON_NEW("imsi", BCON_UTF8(imsi));
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    char field[96];
    bson_iter_t it;
    int rc = 0;

    *found = 0;
    if (old_reservation) *old_reservation = 0;
    if (used) *used = 0;
    if (used_after) *used_after = 0;
    if (swap_grant) *swap_grant = 0;
    if (released) *released = 0;

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        *found = 1;
        if (old_reservation) {
            ro_voice_field(field, sizeof(field), op_id, "old");
            if (bson_iter_init_find(&it, doc, field) &&
                BSON_ITER_HOLDS_NUMBER(&it))
                *old_reservation = bson_iter_as_int64(&it);
        }
        if (used) {
            ro_voice_field(field, sizeof(field), op_id, "used");
            if (bson_iter_init_find(&it, doc, field) &&
                BSON_ITER_HOLDS_NUMBER(&it))
                *used = bson_iter_as_int64(&it);
        }
        if (used_after) {
            ro_voice_field(field, sizeof(field), op_id, "after");
            if (bson_iter_init_find(&it, doc, field) &&
                BSON_ITER_HOLDS_NUMBER(&it))
                *used_after = bson_iter_as_int64(&it);
        }
        if (swap_grant) {
            ro_voice_field(field, sizeof(field), op_id, "swap");
            if (bson_iter_init_find(&it, doc, field) &&
                BSON_ITER_HOLDS_NUMBER(&it))
                *swap_grant = bson_iter_as_int64(&it);
        }
        if (released) {
            ro_voice_field(field, sizeof(field), op_id, "release");
            if (bson_iter_init_find(&it, doc, field) &&
                BSON_ITER_HOLDS_NUMBER(&it))
                *released = bson_iter_as_int64(&it);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] Ro voice op read failed imsi=%s op=%s error=%s",
                imsi, op_id, error.message);
        rc = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return rc;
}

int ocs_db_voice_op_begin(const char *imsi, const char *op_id,
        int64_t old_reservation, int64_t used,
        int64_t *stored_old_reservation, int64_t *stored_used)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char f_old[96], f_used[96];
    int64_t got_old = 0, got_used = 0;
    int found = 0;

    if (!db_state.initialized || !imsi || !op_id)
        return OGS_ERROR;
    ro_voice_field(f_old, sizeof(f_old), op_id, "old");
    ro_voice_field(f_used, sizeof(f_used), op_id, "used");

    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            f_old, "{", "$exists", BCON_BOOL(false), "}");
    update = BCON_NEW(
            "$set", "{",
                f_old, BCON_INT64(old_reservation),
                f_used, BCON_INT64(used),
            "}");
    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] Ro voice op begin failed imsi=%s op=%s error=%s",
                imsi, op_id, error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    if (ro_voice_op_read_locked(imsi, op_id, &got_old, &got_used,
                NULL, NULL, NULL, &found) != 0 || !found) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);
    if (stored_old_reservation) *stored_old_reservation = got_old;
    if (stored_used) *stored_used = got_used;
    return OGS_OK;
}

int ocs_db_voice_op_debit_done(const char *imsi, const char *op_id)
{
    ocs_context_t *ctx = ocs_self();
    int64_t after = 0;
    int found = 0;

    if (!db_state.initialized || !imsi || !op_id)
        return 0;
    ogs_thread_mutex_lock(&ctx->db_lock);
    if (ro_voice_op_read_locked(imsi, op_id, NULL, NULL, &after,
                NULL, NULL, &found) != 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return 0;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return found && after > 0;
}

int ocs_db_voice_debit_op(const char *imsi, const char *op_id,
        int64_t used, int64_t *used_after)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char f_after[96];
    int64_t stored_used = 0, after = 0, voice_used = 0;
    int found = 0, matched;

    if (!db_state.initialized || !imsi || !op_id)
        return OGS_ERROR;
    if (used_after) *used_after = 0;
    if (used <= 0)
        return OGS_OK;
    ro_voice_field(f_after, sizeof(f_after), op_id, "after");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (ro_voice_op_read_locked(imsi, op_id, NULL, &stored_used, &after,
                NULL, NULL, &found) != 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    if (found && after > 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        if (stored_used != used) {
            ogs_error("[ocs] Ro voice op used mismatch imsi=%s op=%s "
                      "stored=%ld request=%ld", imsi, op_id,
                    (long)stored_used, (long)used);
            return OGS_ERROR;
        }
        if (used_after) *used_after = after;
        return OGS_OK;
    }

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    {
        mongoc_cursor_t *c = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.balance,
                query, NULL, NULL);
        const bson_t *doc = NULL;
        if (mongoc_cursor_next(c, &doc)) {
            bson_iter_t it;
            if (bson_iter_init_find(&it, doc, "voice_used") &&
                BSON_ITER_HOLDS_NUMBER(&it))
                voice_used = bson_iter_as_int64(&it);
        }
        mongoc_cursor_destroy(c);
    }
    bson_destroy(query);
    after = voice_used + used;

    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            f_after, "{", "$exists", BCON_BOOL(false), "}");
    update = BCON_NEW(
            "$inc", "{",
                "voice_used", BCON_INT64(used),
                "voice_reserved", BCON_INT64(-used),
            "}",
            "$set", "{", f_after, BCON_INT64(after), "}");
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);
    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0) {
        ogs_error("[ocs] Ro voice debit op failed imsi=%s op=%s error=%s",
                imsi, op_id, error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    if (matched == 0) {
        int64_t got = 0;
        if (ro_voice_op_read_locked(imsi, op_id, NULL, NULL, &got,
                    NULL, NULL, &found) != 0 || !found || got <= 0) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        }
        after = got;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);
    if (used_after) *used_after = after;
    return OGS_OK;
}

int ocs_db_voice_swap_op(const char *imsi, const char *op_id,
        int64_t old_remaining, int64_t new_grant, int64_t *actual_grant)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char f_swap[96];
    int64_t voice_available = 0;
    int64_t actual = 0, delta = 0, stored = 0;
    int found = 0, matched;

    if (!db_state.initialized || !imsi || !op_id)
        return OGS_ERROR;
    if (actual_grant) *actual_grant = 0;
    ro_voice_field(f_swap, sizeof(f_swap), op_id, "swap");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (ro_voice_op_read_locked(imsi, op_id, NULL, NULL, NULL,
                &stored, NULL, &found) != 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    if (found && stored > 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        if (actual_grant) *actual_grant = stored;
        return OGS_OK;
    }

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    {
        mongoc_cursor_t *c = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.balance,
                query, NULL, NULL);
        const bson_t *doc = NULL;
        if (mongoc_cursor_next(c, &doc)) {
            bson_iter_t it;
            if (bson_iter_init_find(&it, doc, "voice_available") &&
                BSON_ITER_HOLDS_NUMBER(&it))
                voice_available = bson_iter_as_int64(&it);
        }
        mongoc_cursor_destroy(c);
    }
    bson_destroy(query);

    actual = new_grant;
    if (actual > voice_available + old_remaining)
        actual = voice_available + old_remaining;
    if (actual < 0)
        actual = 0;
    delta = actual - old_remaining;

    if (delta > 0) {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "voice_available", "{", "$gte", BCON_INT64(delta), "}",
                f_swap, "{", "$exists", BCON_BOOL(false), "}");
    } else {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                f_swap, "{", "$exists", BCON_BOOL(false), "}");
    }
    update = BCON_NEW(
            "$inc", "{",
                "voice_reserved", BCON_INT64(delta),
                "voice_available", BCON_INT64(-delta),
            "}",
            "$set", "{", f_swap, BCON_INT64(actual), "}");
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);
    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0) {
        ogs_error("[ocs] Ro voice swap op failed imsi=%s op=%s error=%s",
                imsi, op_id, error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    if (matched == 0) {
        int64_t got = 0;
        if (ro_voice_op_read_locked(imsi, op_id, NULL, NULL, NULL,
                    &got, NULL, &found) != 0 || !found || got <= 0) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        }
        actual = got;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);
    if (actual_grant) *actual_grant = actual;
    return OGS_OK;
}

int ocs_db_voice_release_op(const char *imsi, const char *op_id,
        int64_t remaining)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char f_release[96];
    int64_t stored = 0;
    int found = 0, matched;

    if (!db_state.initialized || !imsi || !op_id)
        return OGS_ERROR;
    if (remaining <= 0)
        return OGS_OK;
    ro_voice_field(f_release, sizeof(f_release), op_id, "release");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (ro_voice_op_read_locked(imsi, op_id, NULL, NULL, NULL, NULL,
                &stored, &found) != 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    if (found && stored > 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_OK;
    }

    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            f_release, "{", "$exists", BCON_BOOL(false), "}");
    update = BCON_NEW(
            "$inc", "{",
                "voice_reserved", BCON_INT64(-remaining),
                "voice_available", BCON_INT64(remaining),
            "}",
            "$set", "{", f_release, BCON_INT64(remaining), "}");
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);
    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0) {
        ogs_error("[ocs] Ro voice release op failed imsi=%s op=%s error=%s",
                imsi, op_id, error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    if (matched == 0) {
        int64_t got = 0;
        if (ro_voice_op_read_locked(imsi, op_id, NULL, NULL, NULL, NULL,
                    &got, &found) != 0 || !found || got <= 0) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        }
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return OGS_OK;
}

/*
 * Retire a completed Ro voice operation's hot markers.
 *
 * Markers exist so a retry can tell which financial steps already happened.
 * Once the Usage row is durable the operation is complete and replay is
 * answered from that row, so the markers are no longer needed for recovery.
 * They are moved into ocs_ro_voice_operation_archive (the lossless historical
 * evidence) before the balance document fields are removed. A crash between
 * the two writes leaves the markers in place and the next retirement retries
 * idempotently; the archive is never overwritten by a later retirement.
 */
int ocs_db_ro_voice_retire_op(const char *imsi, const char *op_id)
{
    static const char *suffixes[5] = {
        "old", "used", "after", "swap", "release"
    };
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *archive = NULL;
    bson_t child;
    bson_error_t error;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    char fields[5][96];
    int64_t values[5] = { 0 };
    int present[5] = { 0 };
    int any = 0;
    int i;
    int matched;
    char timestamp[32];

    if (!db_state.initialized || !imsi || !op_id)
        return OGS_ERROR;

    for (i = 0; i < 5; i++)
        ro_voice_field(fields[i], sizeof(fields[i]), op_id, suffixes[i]);

    ogs_thread_mutex_lock(&ctx->db_lock);

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);
    if (!mongoc_cursor_next(cursor, &doc)) {
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] Ro retire read failed imsi=%s op=%s error=%s",
                    imsi, op_id, error.message);
            mongoc_cursor_destroy(cursor);
            bson_destroy(query);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        }
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_OK;
    }
    for (i = 0; i < 5; i++) {
        bson_iter_t it;
        if (bson_iter_init_find(&it, doc, fields[i]) &&
            BSON_ITER_HOLDS_NUMBER(&it)) {
            present[i] = 1;
            values[i] = bson_iter_as_int64(&it);
            any = 1;
        }
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);

    if (!any) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_OK;
    }

    get_iso8601(timestamp, sizeof(timestamp));

    archive = bson_new();
    bson_append_utf8(archive, "_id", -1, op_id, -1);
    bson_append_utf8(archive, "imsi", -1, imsi, -1);
    bson_append_utf8(archive, "interface_type", -1, "ro", -1);
    for (i = 0; i < 5; i++) {
        if (present[i])
            bson_append_int64(archive, suffixes[i], -1, values[i]);
    }

    query = BCON_NEW("_id", BCON_UTF8(op_id));
    update = bson_new();
    bson_append_document_begin(update, "$setOnInsert", -1, &child);
    bson_append_utf8(&child, "imsi", -1, imsi, -1);
    bson_append_utf8(&child, "interface_type", -1, "ro", -1);
    for (i = 0; i < 5; i++) {
        if (present[i])
            bson_append_int64(&child, suffixes[i], -1, values[i]);
    }
    bson_append_document_end(update, &child);
    bson_append_document_begin(update, "$set", -1, &child);
    bson_append_utf8(&child, "last_retired_at", -1, timestamp, -1);
    bson_append_document_end(update, &child);

    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.ro_archive,
            MONGOC_UPDATE_UPSERT, query, update, NULL, &error)) {
        ogs_error("[ocs] Ro archive write failed imsi=%s op=%s error=%s",
                imsi, op_id, error.message);
        bson_destroy(archive);
        bson_destroy(update);
        bson_destroy(query);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    bson_destroy(archive);
    bson_destroy(update);
    bson_destroy(query);

    /* The archive is durable; a crash here must leave the hot markers for a
     * retry to remove, never remove them without the archive. */
    ocs_db_test_point("after-ro-archive");

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = bson_new();
    bson_append_document_begin(update, "$unset", -1, &child);
    for (i = 0; i < 5; i++) {
        if (present[i])
            bson_append_utf8(&child, fields[i], -1, "", -1);
    }
    bson_append_document_end(update, &child);
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);
    bson_destroy(update);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (matched < 0) {
        ogs_error("[ocs] Ro marker retire failed imsi=%s op=%s error=%s",
                imsi, op_id, error.message);
        return OGS_ERROR;
    }
    return OGS_OK;
}

/*
 * Read the durable Usage evidence for one Ro request. Used to validate a
 * retransmission before it is treated as an idempotent replay and to replay
 * the original grant instead of advertising a fresh default quota.
 */
int ocs_db_ro_usage_units(const char *session_id, const char *cc_request_type,
        int cc_request_number, int64_t *used_seconds,
        int64_t *granted_seconds, int *found)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    int rc = OGS_OK;

    if (found) *found = 0;
    if (used_seconds) *used_seconds = 0;
    if (granted_seconds) *granted_seconds = 0;
    if (!db_state.initialized || !session_id || !cc_request_type)
        return OGS_ERROR;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cc_request_type", BCON_UTF8(cc_request_type),
            "cc_request_number", BCON_INT32(cc_request_number),
            "interface_type", BCON_UTF8("ro"));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t it;
        if (found) *found = 1;
        if (used_seconds &&
            bson_iter_init_find(&it, doc, "used_seconds") &&
            BSON_ITER_HOLDS_NUMBER(&it))
            *used_seconds = bson_iter_as_int64(&it);
        if (granted_seconds &&
            bson_iter_init_find(&it, doc, "granted_seconds") &&
            BSON_ITER_HOLDS_NUMBER(&it))
            *granted_seconds = bson_iter_as_int64(&it);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] Ro usage evidence read failed session=%s error=%s",
                session_id, error.message);
        rc = OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(opts);
    return rc;
}

int ocs_db_set_ro_session_used(const char *session_id, int64_t absolute_used)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    int matched;

    if (!db_state.initialized || !session_id)
        return OGS_ERROR;
    get_iso8601(timestamp, sizeof(timestamp));
    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    update = BCON_NEW(
            "$set", "{",
                "used_seconds", BCON_INT64(absolute_used),
                "last_update_at", BCON_UTF8(timestamp),
            "}");
    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.session,
            query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);
    if (matched != 1) {
        ogs_error("[ocs] set Ro session used failed session=%s matched=%d "
                  "error=%s", session_id, matched,
                matched < 0 ? error.message : "not found");
        return OGS_ERROR;
    }
    return OGS_OK;
}

/*
 * Debit voice: used_seconds += add_used, voice_reserved -= add_used,
 * voice_used += add_used.
 * Used by CCR-U and CCR-T to debit consumed seconds.
 */
int ocs_db_debit_voice(const char *imsi, int64_t add_used_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_used", BCON_INT64(add_used_seconds),
                "voice_reserved", BCON_INT64(-add_used_seconds),
            "}",
            "$set",
            "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB debit voice failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Release voice reservation: voice_reserved -= seconds,
 * voice_available += seconds.
 * Used by CCR-T to release unused reservation.
 */
int ocs_db_release_voice_reservation(const char *imsi,
        int64_t release_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_reserved", BCON_INT64(-release_seconds),
                "voice_available", BCON_INT64(release_seconds),
            "}",
            "$set",
            "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB release voice reservation failed: %s",
                error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Close voice reservation by session_id: set state=closed.
 */
int ocs_db_close_voice_reservation(const char *session_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;
    if (!session_id) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "interface_type", BCON_UTF8("ro"));
    update = BCON_NEW(
            "$set",
            "{",
                "state", BCON_UTF8("closed"),
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.reservation,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB close voice reservation failed: %s",
                error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Atomically swap voice reservation: release old, reserve new.
 * Reads current voice_reserved and voice_available, computes the
 * actual grant (capped to available + old_reserved), and applies
 * a single $inc to voice_reserved and voice_available.
 * Returns the actual granted seconds in *out_granted.
 */
int ocs_db_swap_voice_reservation(const char *imsi,
        int64_t new_grant_seconds, int64_t *out_granted)
{
    ocs_context_t *ctx = ocs_self();
    ocs_db_balance_t bal;
    int64_t actual_grant;
    int64_t net_change;
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;
    if (out_granted) *out_granted = 0;

    /* Read current balance */
    if (ocs_db_find_balance_by_imsi(imsi, &bal) != OGS_OK) {
        ogs_error("[ocs] swap_voice_reservation: balance not found imsi=%s",
                imsi);
        return OGS_ERROR;
    }

    /* Calculate actual grant: capped to voice_available + voice_reserved
     * (the reserved portion will be released, so it's available for re-use) */
    actual_grant = bal.voice_available + bal.voice_reserved;
    if (actual_grant < 0) actual_grant = 0;
    if (actual_grant > new_grant_seconds)
        actual_grant = new_grant_seconds;

    /* Net change to voice_reserved: actual_grant - current_reserved
     * Net change to voice_available: -(actual_grant - current_reserved)
     * i.e. voice_available += (current_reserved - actual_grant) */
    net_change = actual_grant - bal.voice_reserved;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_reserved", BCON_INT64(net_change),
                "voice_available", BCON_INT64(-net_change),
            "}",
            "$set",
            "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB swap voice reservation failed: %s",
                error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    if (out_granted) *out_granted = actual_grant;

    ogs_info("[ocs] swap_voice_reservation imsi=%s "
             "old_reserved=%ld new_grant=%ld actual_grant=%ld net=%ld",
            imsi, (long)bal.voice_reserved, (long)new_grant_seconds,
            (long)actual_grant, (long)net_change);

    return OGS_OK;
}

int ocs_db_reserve_voice_delta(const char *imsi,
        int64_t requested_seconds, int64_t *out_granted)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    bson_t *update = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char timestamp[32];
    int64_t voice_available = 0;
    int64_t voice_reserved = 0;
    int64_t actual_grant;
    int found = 0;
    int matched;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi) return OGS_ERROR;
    if (out_granted) *out_granted = 0;

    /*
     * ATOMIC read→calculate→update under db_lock.
     *
     * CCR-I: delta = min(requested, voice_available)
     *   The entire read + calculate + $inc is serialized by db_lock,
     *   preventing concurrent CCR-I for the same subscriber from
     *   over-granting from the same voice_available pool.
     */

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);

    /* READ balance */
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, opts, NULL);
    if (cursor && mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "voice_available") &&
            BSON_ITER_HOLDS_INT64(&iter))
            voice_available = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_reserved") &&
            BSON_ITER_HOLDS_INT64(&iter))
            voice_reserved = bson_iter_int64(&iter);
        found = 1;
    }
    if (cursor) mongoc_cursor_destroy(cursor);
    bson_destroy(opts);
    bson_destroy(query);

    if (!found) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        ogs_error("[ocs] reserve_voice_delta: balance not found imsi=%s",
                imsi);
        return OGS_ERROR;
    }

    /* CALCULATE grant */
    actual_grant = requested_seconds;
    if (actual_grant > voice_available)
        actual_grant = voice_available;
    if (actual_grant <= 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        ogs_warn("[ocs] reserve_voice_delta: no voice quota: imsi=%s "
                 "requested=%ld available=%ld",
                imsi, (long)requested_seconds, (long)voice_available);
        if (out_granted) *out_granted = 0;
        return OGS_OK;
    }

    /*
     * UPDATE: $inc voice_reserved += actual_grant, voice_available -= actual_grant
     *
     * Conditional on the quota that was just read: another process (or a
     * writer outside db_lock) must not let voice_available go negative.
     * A zero match means the reservation was NOT persisted, so no grant may
     * be reported.
     */
    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "voice_available", "{", "$gte", BCON_INT64(actual_grant), "}");
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_reserved", BCON_INT64(actual_grant),
                "voice_available", BCON_INT64(-actual_grant),
            "}",
            "$set",
            "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[ocs] reserve_voice_delta: MongoDB update failed: "
                  "imsi=%s requested=%ld error=%s",
                imsi, (long)requested_seconds, error.message);
        if (out_granted) *out_granted = 0;
        return OGS_ERROR;
    }

    if (matched == 0) {
        ogs_error("[ocs] reserve_voice_delta: conditional update matched no "
                  "balance document (concurrent modification?) imsi=%s "
                  "requested=%ld available=%ld",
                imsi, (long)requested_seconds, (long)voice_available);
        if (out_granted) *out_granted = 0;
        return OGS_ERROR;
    }

    if (out_granted) *out_granted = actual_grant;

    ogs_info("[ocs] reserve_voice_delta imsi=%s "
             "old_available=%ld requested=%ld actual_grant=%ld "
             "new_reserved=%ld new_available=%ld",
            imsi, (long)voice_available, (long)requested_seconds,
            (long)actual_grant,
            (long)(voice_reserved + actual_grant),
            (long)(voice_available - actual_grant));

    return OGS_OK;
}

int ocs_db_reserve_voice_swap_session(const char *imsi,
        int64_t old_remaining, int64_t new_grant_seconds,
        int64_t *out_granted)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    bson_t *update = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char timestamp[32];
    int64_t voice_available = 0;
    int64_t voice_reserved = 0;
    int64_t actual_grant, delta, session_available;
    int found = 0;
    int matched;

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;
    if (out_granted) *out_granted = 0;

    /*
     * ATOMIC read→calculate→update under db_lock.
     *
     * CCR-U: old_remaining = max(old_current - used, 0)
     *        session_available = voice_available + old_remaining
     *        new_current = min(new_grant, session_available)
     *        delta = new_current - old_remaining
     *
     * The entire read + calculate + $inc is serialized by db_lock,
     * preventing concurrent CCR-U/CCR-I for the same subscriber from
     * over-granting from the same voice_available pool.
     */

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);

    /* READ balance */
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, opts, NULL);
    if (cursor && mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "voice_available") &&
            BSON_ITER_HOLDS_INT64(&iter))
            voice_available = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "voice_reserved") &&
            BSON_ITER_HOLDS_INT64(&iter))
            voice_reserved = bson_iter_int64(&iter);
        found = 1;
    }
    if (cursor) mongoc_cursor_destroy(cursor);
    bson_destroy(opts);
    bson_destroy(query);

    if (!found) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        ogs_error("[ocs] reserve_voice_swap_session: balance not found imsi=%s",
                imsi);
        return OGS_ERROR;
    }

    /* CALCULATE: session_available = voice_available + old_remaining */
    session_available = voice_available + old_remaining;

    actual_grant = new_grant_seconds;
    if (actual_grant > session_available)
        actual_grant = session_available;

    /* delta = actual_grant - old_remaining */
    delta = actual_grant - old_remaining;

    if (delta == 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        ogs_info("[ocs] reserve_voice_swap_session imsi=%s "
                 "old_remaining=%ld new_grant=%ld delta=0 (no change)",
                imsi, (long)old_remaining, (long)new_grant_seconds);
        if (out_granted) *out_granted = actual_grant;
        return OGS_OK;
    }

    /*
     * UPDATE: $inc voice_reserved += delta, voice_available -= delta
     *
     * When the swap grows the reservation, the extra seconds must still be
     * available; a zero match means the swap was not persisted and no grant
     * may be reported for it.
     */
    if (delta > 0) {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "voice_available", "{", "$gte", BCON_INT64(delta), "}");
    } else {
        query = BCON_NEW("imsi", BCON_UTF8(imsi));
    }
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_reserved", BCON_INT64(delta),
                "voice_available", BCON_INT64(-delta),
            "}",
            "$set",
            "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[ocs] MongoDB reserve voice swap session failed: "
                  "imsi=%s old_remaining=%ld new_grant=%ld delta=%ld error=%s",
                imsi, (long)old_remaining, (long)new_grant_seconds,
                (long)delta, error.message);
        if (out_granted) *out_granted = 0;
        return OGS_ERROR;
    }

    if (matched == 0) {
        ogs_error("[ocs] reserve voice swap session matched no balance: "
                  "imsi=%s old_remaining=%ld new_grant=%ld delta=%ld",
                imsi, (long)old_remaining, (long)new_grant_seconds,
                (long)delta);
        if (out_granted) *out_granted = 0;
        return OGS_ERROR;
    }

    if (out_granted) *out_granted = actual_grant;

    ogs_info("[ocs] reserve_voice_swap_session imsi=%s "
             "old_remaining=%ld new_grant=%ld actual_grant=%ld delta=%ld "
             "new_reserved=%ld new_available=%ld",
            imsi, (long)old_remaining, (long)new_grant_seconds,
            (long)actual_grant, (long)delta,
            (long)(voice_reserved + delta),
            (long)(voice_available - delta));

    return OGS_OK;
}

/*
 * Rollback helpers for CCR-U compensation.
 * These reverse the exact delta produced by a successful forward step.
 * They use $inc with the negated delta, NOT absolute value overwrite,
 * so concurrent sessions are not affected.
 */

/* Reverse ocs_db_update_ro_session_used: $inc used_seconds -= add_used_seconds */
int ocs_db_rollback_ro_session_used(const char *session_id,
        uint64_t add_used_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_OK;
    if (!session_id) return OGS_ERROR;

    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    update = BCON_NEW(
            "$inc",
            "{",
                "used_seconds", BCON_INT64(-(int64_t)add_used_seconds),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] rollback ro session used failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/* Reverse ocs_db_debit_voice: $inc voice_used -= used, voice_reserved += used */
int ocs_db_rollback_voice_debit(const char *imsi, int64_t used_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_used", BCON_INT64(-used_seconds),
                "voice_reserved", BCON_INT64(used_seconds),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] rollback voice debit failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/* Reverse ocs_db_reserve_voice_swap_session:
 * $inc voice_reserved -= delta, voice_available += delta
 * Uses the IMSI from the request context. */
int ocs_db_rollback_voice_reservation_delta_imsi(const char *imsi,
        int64_t delta)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;
    if (delta == 0) return OGS_OK;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_reserved", BCON_INT64(-delta),
                "voice_available", BCON_INT64(delta),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] rollback voice reservation delta failed: %s",
                error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/* Restore ocs_db_update_ro_session_granted to previous values.
 * Sets granted_seconds and current_reservation back to old_granted. */
int ocs_db_restore_ro_session_granted(const char *session_id,
        int64_t old_granted)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_OK;
    if (!session_id) return OGS_ERROR;

    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    update = BCON_NEW(
            "$set",
            "{",
                "granted_seconds", BCON_INT64(old_granted),
                "current_reservation", BCON_INT64(old_granted),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] restore ro session granted failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * CCR-T compensation helpers.
 * Reverse the exact delta from a successful forward step.
 * Safe for multi-session: use $inc with negated delta, not absolute overwrite.
 */

/* Reverse ocs_db_debit_voice: $inc voice_used -= used, voice_reserved += used */
int ocs_db_rollback_voice_debit_ct(const char *imsi, int64_t used_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;
    if (used_seconds == 0) return OGS_OK;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_used", BCON_INT64(-used_seconds),
                "voice_reserved", BCON_INT64(used_seconds),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] rollback voice debit CT failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/* Reverse ocs_db_release_voice_reservation:
 * $inc voice_reserved += released, voice_available -= released */
int ocs_db_rollback_voice_release(const char *imsi, int64_t released_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_OK;
    if (!imsi) return OGS_ERROR;
    if (released_seconds == 0) return OGS_OK;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$inc",
            "{",
                "voice_reserved", BCON_INT64(released_seconds),
                "voice_available", BCON_INT64(-released_seconds),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] rollback voice release failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/* Reopen a voice reservation: set state=active (CAS: only if currently closed) */
int ocs_db_reopen_voice_reservation(const char *session_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_OK;
    if (!session_id) return OGS_ERROR;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "interface_type", BCON_UTF8("ro"),
            "state", BCON_UTF8("closed"));
    update = BCON_NEW(
            "$set",
            "{",
                "state", BCON_UTF8("active"),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.reservation,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] reopen voice reservation failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

int ocs_db_insert_usage(const char *session_id, const char *imsi,
        const char *apn, int cc_request_type, int cc_request_number,
        uint64_t input_octets, uint64_t output_octets, uint64_t total_octets,
        const char *charging_type)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];
    const char *type_str;
    int charged;

    if (!db_state.initialized) return OGS_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    type_str = (cc_request_type == 3) ? "TERMINATION" : "UPDATE";
    charged = (charging_type && !strcmp(charging_type, "data_volume")) ? 1 : 0;

    doc = BCON_NEW(
            "session_id", BCON_UTF8(session_id ? session_id : ""),
            "imsi", BCON_UTF8(imsi ? imsi : ""),
            "apn", BCON_UTF8(apn ? apn : ""),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32(cc_request_number),
            "input_octets", BCON_INT64((int64_t)input_octets),
            "output_octets", BCON_INT64((int64_t)output_octets),
            "total_octets", BCON_INT64((int64_t)total_octets),
            "charging_type", BCON_UTF8(charging_type ? charging_type : ""),
            "charged", BCON_BOOL(charged),
            "created_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.usage,
            MONGOC_INSERT_NONE, doc, NULL, &error)) {
        ogs_error("[ocs] MongoDB insert usage failed: %s", error.message);
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(doc);
    return OGS_OK;
}

int ocs_db_usage_exists(const char *session_id, int cc_request_type,
        int cc_request_number)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    const char *type_str;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id) return OGS_ERROR;

    type_str = (cc_request_type == 3) ? "TERMINATION" : "UPDATE";

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32(cc_request_number));
    opts = BCON_NEW("limit", BCON_INT64(1),
            "projection", "{", "_id", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc))
        found = 1;

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

int ocs_db_find_cached_cca(const char *session_id, int cc_request_type,
        int cc_request_number, ocs_db_cached_cca_t *cached)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    const char *type_str;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !cached) return OGS_ERROR;

    memset(cached, 0, sizeof(ocs_db_cached_cca_t));

    type_str = (cc_request_type == 3) ? "TERMINATION" : "UPDATE";

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32(cc_request_number));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "result_code") &&
            BSON_ITER_HOLDS_INT32(&iter))
            cached->result_code = bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "granted_octets") &&
            BSON_ITER_HOLDS_INT64(&iter))
            cached->granted_octets = (uint64_t)bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "validity_time") &&
            BSON_ITER_HOLDS_INT32(&iter))
            cached->validity_time = (uint32_t)bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "charging_type") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(cached->charging_type,
                    bson_iter_utf8(&iter, NULL),
                    sizeof(cached->charging_type));
        if (bson_iter_init_find(&iter, doc, "charged") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            cached->charged = bson_iter_bool(&iter) ? 1 : 0;
        if (bson_iter_init_find(&iter, doc, "final_unit") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            cached->final_unit = bson_iter_bool(&iter) ? 1 : 0;
        if (bson_iter_init_find(&iter, doc, "final_unit_action") &&
            BSON_ITER_HOLDS_INT32(&iter))
            cached->final_unit_action = bson_iter_int32(&iter);

        /* Consider found only if result_code was saved */
        if (cached->result_code > 0)
            found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

int ocs_db_insert_usage_with_cca(const char *session_id, const char *imsi,
        const char *apn, int cc_request_type, int cc_request_number,
        uint64_t input_octets, uint64_t output_octets, uint64_t total_octets,
        const char *charging_type,
        int result_code, uint64_t granted_octets, uint32_t validity_time,
        int final_unit, int final_unit_action,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *tariff_rule_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];
    char service_key[OCS_GY_SERVICE_KEY_LEN];
    ocs_gy_service_id_t sid_desc;
    const char *type_str;
    int charged;

    if (!db_state.initialized) return OGS_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    /*
     * Canonical service identity of this Usage row. With the service-aware
     * unique index two services of one CCR can persist independently; with the
     * legacy request-level index the second insert is a genuine conflict, not
     * an idempotent replay.
     */
    ocs_gy_service_id_set(&sid_desc, apn ? apn : "", rating_group,
            rating_group_present ? true : false, service_identifier,
            service_identifier_present ? true : false);
    if (ocs_gy_service_id_key(&sid_desc, service_key,
                sizeof(service_key)) != 0)
        service_key[0] = '\0';

    type_str = (cc_request_type == 3) ? "TERMINATION" : "UPDATE";
    charged = (charging_type && !strcmp(charging_type, "data_volume")) ? 1 : 0;

    doc = BCON_NEW(
            "session_id", BCON_UTF8(session_id ? session_id : ""),
            "imsi", BCON_UTF8(imsi ? imsi : ""),
            "apn", BCON_UTF8(apn ? apn : ""),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32(cc_request_number),
            "input_octets", BCON_INT64((int64_t)input_octets),
            "output_octets", BCON_INT64((int64_t)output_octets),
            "total_octets", BCON_INT64((int64_t)total_octets),
            "charging_type", BCON_UTF8(charging_type ? charging_type : ""),
            "charged", BCON_BOOL(charged),
            "result_code", BCON_INT32(result_code),
            "granted_octets", BCON_INT64((int64_t)granted_octets),
            "validity_time", BCON_INT32((int32_t)validity_time),
            "final_unit", BCON_BOOL(final_unit ? true : false),
            "final_unit_action", BCON_INT32(final_unit_action),
            "rating_group", BCON_INT64((int64_t)rating_group),
            "service_identifier", BCON_INT64((int64_t)service_identifier),
            "rating_group_present", BCON_BOOL(rating_group_present ? true : false),
            "service_identifier_present",
                BCON_BOOL(service_identifier_present ? true : false),
            "tariff_rule_id", BCON_UTF8(tariff_rule_id ? tariff_rule_id : ""),
            "service_key", BCON_UTF8(service_key),
            "created_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    /*
     * Check the canonical usage identity before insert so recovery without
     * the unique index (isolated schema=none) still resumes idempotently.
     * With the production unique index the insert remains the final fence.
     */
    {
        bson_t *eq = BCON_NEW(
                "session_id", BCON_UTF8(session_id ? session_id : ""),
                "cc_request_type", BCON_UTF8(type_str),
                "cc_request_number", BCON_INT32(cc_request_number),
                "service_key", BCON_UTF8(service_key));
        bson_t *eo = BCON_NEW("limit", BCON_INT64(1));
        mongoc_cursor_t *ec = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.usage,
                eq, eo, NULL);
        const bson_t *existing = NULL;
        int duplicate = 0;
        int conflict = 0;

        if (mongoc_cursor_next(ec, &existing)) {
            bson_iter_t it;
            int64_t t = -1, g = -1;

            if (bson_iter_init_find(&it, existing, "total_octets") &&
                BSON_ITER_HOLDS_NUMBER(&it))
                t = bson_iter_as_int64(&it);
            if (bson_iter_init_find(&it, existing, "granted_octets") &&
                BSON_ITER_HOLDS_NUMBER(&it))
                g = bson_iter_as_int64(&it);
            if (t == (int64_t)total_octets && g == (int64_t)granted_octets)
                duplicate = 1;
            else
                conflict = 1;
        }
        if (mongoc_cursor_error(ec, &error)) {
            mongoc_cursor_destroy(ec);
            bson_destroy(eq);
            bson_destroy(eo);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(doc);
            ogs_error("[ocs] Usage identity precheck failed: %s",
                    error.message);
            return OCS_DB_INSERT_ERROR;
        }
        mongoc_cursor_destroy(ec);
        bson_destroy(eq);
        bson_destroy(eo);
        if (duplicate) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(doc);
            return OCS_DB_INSERT_DUPLICATE;
        }
        if (conflict) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(doc);
            ogs_error("[ocs] Usage identity conflict: session=%s type=%s "
                      "req_num=%d service=%s",
                    session_id, type_str, cc_request_number,
                    service_key[0] ? service_key : "-");
            return OCS_DB_INSERT_ERROR;
        }
    }
    if (!mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.usage,
            MONGOC_INSERT_NONE, doc, NULL, &error)) {
        if (error.code == MONGOC_ERROR_DUPLICATE_KEY) {
            /*
             * A duplicate key is only idempotent when the row that already
             * exists describes the same service. Under the legacy request-level
             * index the second service of one CCR collides with a different
             * service row; that is an identity conflict, not a replay, and must
             * not be reported as success.
             */
            bson_t *q = BCON_NEW(
                    "session_id", BCON_UTF8(session_id ? session_id : ""),
                    "cc_request_type", BCON_UTF8(type_str),
                    "cc_request_number", BCON_INT32(cc_request_number),
                    "service_key", BCON_UTF8(service_key));
            bson_t *o = BCON_NEW("limit", BCON_INT64(1));
            mongoc_cursor_t *c = mongoc_collection_find_with_opts(
                    (mongoc_collection_t *)db_state.collection.usage,
                    q, o, NULL);
            const bson_t *existing = NULL;
            int same = 0;

            if (mongoc_cursor_next(c, &existing)) {
                bson_iter_t it;
                int64_t t = -1, g = -1;

                if (bson_iter_init_find(&it, existing, "total_octets") &&
                    BSON_ITER_HOLDS_NUMBER(&it))
                    t = bson_iter_as_int64(&it);
                if (bson_iter_init_find(&it, existing, "granted_octets") &&
                    BSON_ITER_HOLDS_NUMBER(&it))
                    g = bson_iter_as_int64(&it);
                same = (t == (int64_t)total_octets &&
                        g == (int64_t)granted_octets);
            }
            mongoc_cursor_destroy(c);
            bson_destroy(q);
            bson_destroy(o);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(doc);

            if (same) {
                ogs_debug("[ocs] insert_usage_with_cca duplicate: "
                         "session=%s type=%s req_num=%d service=%s",
                        session_id, type_str, cc_request_number, service_key);
                return OCS_DB_INSERT_DUPLICATE;
            }
            ogs_error("[ocs] Usage identity conflict: session=%s type=%s "
                      "req_num=%d service=%s (existing row belongs to another "
                      "service or a different amount; legacy unique index)",
                    session_id, type_str, cc_request_number,
                    service_key[0] ? service_key : "-");
            return OCS_DB_INSERT_ERROR;
        }
        ogs_error("[ocs] MongoDB insert usage with CCA failed: %s",
                error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(doc);
        return OCS_DB_INSERT_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(doc);
    return OCS_DB_INSERT_OK;
}

int ocs_db_debit_balance_by_imsi(const char *imsi, uint64_t used_octets,
        int64_t *new_available, int *exhausted)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char timestamp[32];

    int64_t current_available = 0;
    int64_t current_used = 0;
    int64_t actual_debit = 0;
    int64_t after_available = 0;
    int64_t after_used = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !new_available || !exhausted) return OGS_ERROR;

    *new_available = 0;
    *exhausted = 0;

    get_iso8601(timestamp, sizeof(timestamp));

    /* Step 1: Read current balance */
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "data_available") &&
            BSON_ITER_HOLDS_INT64(&iter))
            current_available = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_used") &&
            BSON_ITER_HOLDS_INT64(&iter))
            current_used = bson_iter_int64(&iter);
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    /* Step 2: Calculate actual deduction */
    if (current_available <= 0) {
        actual_debit = 0;
    } else if ((int64_t)used_octets <= current_available) {
        actual_debit = (int64_t)used_octets;
    } else {
        actual_debit = current_available;
    }

    after_used = current_used + actual_debit;
    after_available = current_available - actual_debit;
    if (after_available < 0) after_available = 0;

    /* Step 3: Update balance in MongoDB */
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$set",
            "{",
                "data_used", BCON_INT64(after_used),
                "data_available", BCON_INT64(after_available),
                "updated_at", BCON_UTF8(timestamp),
            "}",
            "$inc",
            "{",
                "version", BCON_INT64(1),
            "}");

    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.balance,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] MongoDB debit balance failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    *new_available = after_available;
    *exhausted = (after_available <= 0) ? 1 : 0;

    ogs_info("[ocs] debit imsi=%s used_octets=%lu "
             "before_available=%ld after_available=%ld exhausted=%d",
            imsi, (unsigned long)used_octets,
            (long)current_available, (long)after_available, *exhausted);

    return OGS_OK;
}

/*
 * Find an existing reservation for the given grant request key.
 * Used for CCR-I idempotency check.
 */
int ocs_db_find_reservation_by_grant_request(
        const char *session_id, const char *apn,
        const char *grant_cc_request_type, int grant_cc_request_number,
        int64_t *granted_octets, int *final_unit, int *final_unit_action,
        uint32_t *validity_time)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !apn || !grant_cc_request_type) return OGS_ERROR;
    if (!granted_octets || !final_unit || !final_unit_action || !validity_time)
        return OGS_ERROR;

    *granted_octets = 0;
    *final_unit = 0;
    *final_unit_action = 0;
    *validity_time = 0;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "apn", BCON_UTF8(apn),
            "grant_cc_request_type", BCON_UTF8(grant_cc_request_type),
            "grant_cc_request_number", BCON_INT32(grant_cc_request_number));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "granted_octets") &&
            BSON_ITER_HOLDS_INT64(&iter))
            *granted_octets = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "final_unit") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            *final_unit = bson_iter_bool(&iter) ? 1 : 0;
        if (bson_iter_init_find(&iter, doc, "final_unit_action") &&
            BSON_ITER_HOLDS_INT32(&iter))
            *final_unit_action = bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "validity_time") &&
            BSON_ITER_HOLDS_INT32(&iter))
            *validity_time = (uint32_t)bson_iter_int32(&iter);
        found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

/*
 * Find Ro session by session_id.
 * Returns OGS_OK if found, OGS_ERROR if not.
 */
int ocs_db_find_ro_session(const char *session_id,
        ocs_db_session_t *out)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !out) return OGS_ERROR;

    memset(out, 0, sizeof(*out));

    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(out->state, bson_iter_utf8(&iter, NULL),
                    sizeof(out->state));
        if (bson_iter_init_find(&iter, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(out->session_id, bson_iter_utf8(&iter, NULL),
                    sizeof(out->session_id));
        if (bson_iter_init_find(&iter, doc, "interface_type") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(out->interface_type, bson_iter_utf8(&iter, NULL),
                    sizeof(out->interface_type));
        if (bson_iter_init_find(&iter, doc, "granted_seconds") &&
            BSON_ITER_HOLDS_INT64(&iter))
            out->granted_seconds = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "used_seconds") &&
            BSON_ITER_HOLDS_INT64(&iter))
            out->used_seconds = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "current_reservation") &&
            BSON_ITER_HOLDS_INT64(&iter))
            out->current_reservation = bson_iter_int64(&iter);
        found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

/*
 * Find Ro voice reservation by session_id + cc_request_type + cc_request_number.
 * Ro reservations use cc_request_type/cc_request_number (not grant_ prefix).
 * Returns OGS_OK if found, OGS_ERROR if not.
 */
int ocs_db_find_ro_reservation(const char *session_id,
        const char *cc_request_type, int cc_request_number,
        int64_t *granted_seconds, int *final_unit, int *final_unit_action,
        uint32_t *validity_time)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !cc_request_type) return OGS_ERROR;
    if (!granted_seconds || !final_unit || !final_unit_action || !validity_time)
        return OGS_ERROR;

    *granted_seconds = 0;
    *final_unit = 0;
    *final_unit_action = 0;
    *validity_time = 0;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "interface_type", BCON_UTF8("ro"),
            "cc_request_type", BCON_UTF8(cc_request_type),
            "cc_request_number", BCON_INT32(cc_request_number));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "granted") &&
            BSON_ITER_HOLDS_INT64(&iter))
            *granted_seconds = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "final_unit") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            *final_unit = bson_iter_bool(&iter) ? 1 : 0;
        if (bson_iter_init_find(&iter, doc, "final_unit_action") &&
            BSON_ITER_HOLDS_INT32(&iter))
            *final_unit_action = bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "validity_time") &&
            BSON_ITER_HOLDS_INT32(&iter))
            *validity_time = (uint32_t)bson_iter_int32(&iter);
        found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

/*
 * Reserve quota: move grant_octets from data_available to data_reserved.
 * Creates a new reservation document with state=active.
 */

/* ------------------------------------------------------------------ */
/* Durable Gy allocation intent                                       */
/* ------------------------------------------------------------------ */

/*
 * A quota grant is two durable operations: the balance moves quota from
 * data_available to data_reserved, and the reservation document records which
 * service owns it. Standalone MongoDB cannot make them one transaction, so the
 * pair is made recoverable instead of pretending to be atomic:
 *
 *   intent            ocs_gy_allocations document, written before any money moves
 *   pending_allocation  reservation exists, no balance change yet
 *   allocating        one worker owns the attempt (CAS from pending)
 *   active            balance delta applied AND reservation carries the grant
 *
 * The balance-side marker gy_alloc_receipts.<id> is written in the same
 * single-document update that moves the quota, so "was the delta applied?" is
 * answerable even when the reservation document is missing. The reservation
 * state machine ("allocating" is a one-way CAS) makes the delta apply at most
 * once even if a stale worker resumes after the marker was removed.
 */

#define GY_MUTATION_PROTOCOL_RENEW 5
#define GY_ALLOC_STATE_INTENT      "intent"
#define GY_ALLOC_STATE_PENDING     "pending_allocation"
#define GY_ALLOC_STATE_ALLOCATING  "allocating"
#define GY_ALLOC_STATE_ACTIVE      "active"
#define GY_ALLOC_STATE_ABANDONED   "abandoned"
#define GY_ALLOC_STATE_COMMITTED   "committed"
#define GY_ALLOC_STATE_REQUIRED    "recovery_required"

typedef struct gy_alloc_params_s {
    const char *imsi;
    const char *session_id;
    const char *apn;
    const char *service_key;
    const char *grant_type;
    int grant_number;
    int result_code;
    int32_t validity_time;
    int final_unit;
    int final_unit_action;
    uint32_t rating_group;
    int rating_group_present;
    uint32_t service_identifier;
    int service_identifier_present;
    const char *tariff_rule_id;
    const char *timestamp;
} gy_alloc_params_t;

static void gy_alloc_hook(const char *point);

static int gy_alloc_identity(const gy_alloc_params_t *p, char id[25],
        bson_oid_t *oid)
{
    char canonical[768];
    uint8_t digest[OGS_SHA256_DIGEST_SIZE];
    ogs_sha256_ctx ctx;
    int i;

    snprintf(canonical, sizeof(canonical), "gy-alloc|%s|%s|%s|%s|%d",
            p->imsi, p->session_id, p->service_key, p->grant_type,
            p->grant_number);
    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)canonical,
            (uint32_t)strlen(canonical));
    ogs_sha256_final(&ctx, digest);

    memcpy(oid->bytes, digest, 12);
    for (i = 0; i < 12; i++) {
        snprintf(id + i * 2, 3, "%02x", digest[i]);
    }
    id[24] = '\0';
    return 0;
}

static int gy_alloc_intent_upsert_locked(const char *id,
        const gy_alloc_params_t *p, int64_t requested)
{
    bson_t *query = BCON_NEW("_id", BCON_UTF8(id));
    bson_t *update = BCON_NEW(
            "$setOnInsert", "{",
                "imsi", BCON_UTF8(p->imsi),
                "session_id", BCON_UTF8(p->session_id),
                "apn", BCON_UTF8(p->apn),
                "service_key", BCON_UTF8(p->service_key),
                "grant_cc_request_type", BCON_UTF8(p->grant_type),
                "grant_cc_request_number", BCON_INT32(p->grant_number),
                "requested_octets", BCON_INT64(requested),
                "result_code", BCON_INT32(p->result_code),
                "validity_time", BCON_INT32(p->validity_time),
                "final_unit", BCON_BOOL(p->final_unit ? true : false),
                "final_unit_action", BCON_INT32(p->final_unit_action),
                "rating_group", BCON_INT64((int64_t)p->rating_group),
                "service_identifier",
                    BCON_INT64((int64_t)p->service_identifier),
                "rating_group_present",
                    BCON_BOOL(p->rating_group_present ? true : false),
                "service_identifier_present",
                    BCON_BOOL(p->service_identifier_present ? true : false),
                "tariff_rule_id",
                    BCON_UTF8(p->tariff_rule_id ? p->tariff_rule_id : ""),
                "state", BCON_UTF8(GY_ALLOC_STATE_INTENT),
                "actual_octets", BCON_INT64(0),
                "created_at", BCON_UTF8(p->timestamp),
            "}",
            "$set", "{", "updated_at", BCON_UTF8(p->timestamp), "}");
    bson_t reply;
    bson_error_t error;
    bool ok;

    bson_init(&reply);
    ok = mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.allocation,
            MONGOC_UPDATE_UPSERT, query, update, NULL, &error);
    bson_destroy(&reply);
    bson_destroy(query);
    bson_destroy(update);
    if (!ok) {
        ogs_error("[ocs] allocation intent write failed id=%s error=%s",
                id, error.message);
        return OGS_ERROR;
    }
    return OGS_OK;
}

static int gy_alloc_set_intent_state_locked(const char *id, const char *state,
        int64_t actual, const char *timestamp)
{
    bson_t *query = BCON_NEW("_id", BCON_UTF8(id));
    bson_t *update = BCON_NEW(
            "$set", "{",
                "state", BCON_UTF8(state),
                "actual_octets", BCON_INT64(actual),
                "updated_at", BCON_UTF8(timestamp),
            "}");
    bson_error_t error;
    int matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.allocation,
            query, update, &error);

    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0) {
        ogs_error("[ocs] allocation intent state update failed id=%s "
                  "state=%s error=%s", id, state, error.message);
        return OGS_ERROR;
    }
    return OGS_OK;
}

/* Balance-side marker: present means the delta was applied. Lock held. */
static int gy_alloc_marker_locked(const char *imsi, const char *id,
        int *present, int64_t *amount)
{
    bson_t *query = BCON_NEW("imsi", BCON_UTF8(imsi));
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_iter_t map;
    bson_t nested;
    bson_error_t error;
    int found = 0;

    *present = 0;
    *amount = 0;

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (bson_iter_init_find(&iter, doc, "gy_alloc_receipts") &&
            BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            const uint8_t *buf = NULL;
            uint32_t len = 0;

            bson_iter_document(&iter, &len, &buf);
            bson_init_static(&nested, buf, len);
            if (bson_iter_init(&map, &nested)) {
                while (bson_iter_next(&map)) {
                    if (!strcmp(bson_iter_key(&map), id)) {
                        *present = 1;
                        if (BSON_ITER_HOLDS_NUMBER(&map))
                            *amount = bson_iter_as_int64(&map);
                        break;
                    }
                }
            }
            bson_destroy(&nested);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] allocation marker read failed imsi=%s id=%s "
                  "error=%s", imsi, id, error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return found < 0 ? OGS_ERROR : OGS_OK;
}

static int gy_alloc_marker_remove_locked(const char *imsi, const char *id)
{
    char path[64];
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    int matched;

    snprintf(path, sizeof(path), "gy_alloc_receipts.%s", id);
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    update = BCON_NEW("$unset", "{", path, "", "}");
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);
    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0) {
        ogs_error("[ocs] allocation marker remove failed imsi=%s id=%s "
                  "error=%s", imsi, id, error.message);
        return OGS_ERROR;
    }
    return OGS_OK;
}

/* Read a reservation by the deterministic _id. 1 found, 0 absent, -1 error. */
static int gy_alloc_read_reservation_locked(const bson_oid_t *oid,
        char *state, size_t state_len, int64_t *reserved)
{
    bson_t *query = BCON_NEW("_id", BCON_OID(oid));
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int found = 0;

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (state && state_len) {
            state[0] = '\0';
            if (bson_iter_init_find(&iter, doc, "state") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(state, bson_iter_utf8(&iter, NULL), state_len);
        }
        if (reserved) {
            *reserved = 0;
            if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
                *reserved = bson_iter_as_int64(&iter);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] allocation reservation read failed: %s",
                error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return found;
}

static int gy_alloc_reservation_doc(const bson_oid_t *oid,
        const gy_alloc_params_t *p, const char *state, int64_t reserved,
        bson_t **out)
{

    *out = BCON_NEW(
            "_id", BCON_OID(oid),
            "session_id", BCON_UTF8(p->session_id),
            "imsi", BCON_UTF8(p->imsi),
            "apn", BCON_UTF8(p->apn),
            "service_key", BCON_UTF8(p->service_key),
            "charging_type", BCON_UTF8("data_volume"),
            "grant_cc_request_type", BCON_UTF8(p->grant_type),
            "grant_cc_request_number", BCON_INT32(p->grant_number),
            "reserved_octets", BCON_INT64(reserved),
            "used_octets", BCON_INT64(0),
            "released_octets", BCON_INT64(0),
            "overuse_octets", BCON_INT64(0),
            "result_code", BCON_INT32(p->result_code),
            "granted_octets", BCON_INT64(reserved),
            "validity_time", BCON_INT32(p->validity_time),
            "final_unit", BCON_BOOL(p->final_unit ? true : false),
            "final_unit_action", BCON_INT32(p->final_unit_action),
            "rating_group", BCON_INT64((int64_t)p->rating_group),
            "service_identifier", BCON_INT64((int64_t)p->service_identifier),
            "rating_group_present",
                BCON_BOOL(p->rating_group_present ? true : false),
            "service_identifier_present",
                BCON_BOOL(p->service_identifier_present ? true : false),
            "tariff_rule_id",
                BCON_UTF8(p->tariff_rule_id ? p->tariff_rule_id : ""),
            "state", BCON_UTF8(state),
            "created_at", BCON_UTF8(p->timestamp),
            "updated_at", BCON_UTF8(p->timestamp),
            "settled_at", BCON_NULL,
            "closed_at", BCON_NULL);
    return OGS_OK;
}

static int gy_alloc_insert_reservation_locked(const bson_oid_t *oid,
        const gy_alloc_params_t *p, const char *state, int64_t reserved)
{
    bson_t *doc = NULL;
    bson_error_t error;
    bool ok;

    if (gy_alloc_reservation_doc(oid, p, state, reserved, &doc) != OGS_OK)
        return OGS_ERROR;
    ok = mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.reservation,
            MONGOC_INSERT_NONE, doc, NULL, &error);
    bson_destroy(doc);
    if (!ok) {
        if (error.code == MONGOC_ERROR_DUPLICATE_KEY)
            return OCS_DB_INSERT_DUPLICATE;
        ogs_error("[ocs] allocation reservation insert failed: %s",
                error.message);
        return OGS_ERROR;
    }
    return OGS_OK;
}

static int gy_alloc_cas_reservation_state_locked(const bson_oid_t *oid,
        const char *from, const char *to)
{
    bson_t *query = BCON_NEW("_id", BCON_OID(oid), "state", BCON_UTF8(from));
    bson_t *update = BCON_NEW("$set", "{", "state", BCON_UTF8(to), "}");
    bson_error_t error;
    int matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, update, &error);

    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0) {
        ogs_error("[ocs] allocation reservation state CAS failed: %s",
                error.message);
        return -1;
    }
    return matched;
}

static int gy_alloc_activate_locked(const bson_oid_t *oid, int64_t actual,
        const char *timestamp)
{
    bson_t *query = BCON_NEW("_id", BCON_OID(oid),
            "state", BCON_UTF8(GY_ALLOC_STATE_ALLOCATING));
    bson_t *update = BCON_NEW(
            "$set", "{",
                "state", BCON_UTF8(GY_ALLOC_STATE_ACTIVE),
                "reserved_octets", BCON_INT64(actual),
                "granted_octets", BCON_INT64(actual),
                "allocated_at", BCON_UTF8(timestamp),
                "updated_at", BCON_UTF8(timestamp),
            "}");
    bson_error_t error;
    int matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, update, &error);

    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0) {
        ogs_error("[ocs] allocation activation failed: %s", error.message);
        return -1;
    }
    return matched;
}

/*
 * Drive one allocation to a terminal state. Every step is idempotent and the
 * balance delta is guarded by the marker predicate, so running this from the
 * request path, a retry or the recovery sweep converges on the same result.
 *
 * Returns OCS_DB_INSERT_OK with *actual set, OCS_DB_INSERT_ERROR when the
 * allocation cannot be backed (insufficient quota), or OGS_ERROR on a write
 * failure. It never reverses an already applied delta.
 */
/* Read data_available under the db lock. 0 on success, -1 on error. */
static int gy_alloc_available_locked(const char *imsi, int64_t *available)
{
    bson_t *query = BCON_NEW("imsi", BCON_UTF8(imsi));
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int found = 0;

    *available = 0;
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (bson_iter_init_find(&iter, doc, "data_available") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            *available = bson_iter_as_int64(&iter);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] allocation balance read failed imsi=%s error=%s",
                imsi, error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return found < 0 ? -1 : 0;
}

static int gy_alloc_drive_locked(const char *id, const bson_oid_t *oid,
        const gy_alloc_params_t *p, int64_t requested, int64_t *actual)
{
    int i;

    for (i = 0; i < 16; i++) {
        char state[32] = "";
        int64_t reserved = 0;
        int have = gy_alloc_read_reservation_locked(oid, state, sizeof(state),
                &reserved);
        int marker = 0;
        int64_t marker_amount = 0;

        if (have < 0)
            return OGS_ERROR;

        if (have > 0) {
            if (!strcmp(state, GY_ALLOC_STATE_ACTIVE) ||
                !strcmp(state, "settled") || !strcmp(state, "released") ||
                !strcmp(state, "closed")) {
                (void)gy_alloc_marker_remove_locked(p->imsi, id);
                (void)gy_alloc_set_intent_state_locked(id,
                        GY_ALLOC_STATE_COMMITTED, reserved, p->timestamp);
                *actual = reserved;
                /*
                 * Same identity with a different amount is a conflicting
                 * grant, not a retry: report it instead of silently handing
                 * back the older quota.
                 */
                if (!strcmp(state, GY_ALLOC_STATE_ACTIVE) &&
                    reserved != requested) {
                    ogs_warn("[ocs] allocation identity reused with a "
                             "different grant id=%s existing=%ld requested=%ld",
                            id, (long)reserved, (long)requested);
                    return OCS_DB_INSERT_DUPLICATE;
                }
                return OCS_DB_INSERT_OK;
            }
            if (!strcmp(state, GY_ALLOC_STATE_ABANDONED)) {
                (void)gy_alloc_set_intent_state_locked(id,
                        GY_ALLOC_STATE_ABANDONED, 0, p->timestamp);
                return OCS_DB_INSERT_ERROR;
            }
            if (!strcmp(state, GY_ALLOC_STATE_REQUIRED)) {
                return OGS_ERROR;
            }
            if (!strcmp(state, GY_ALLOC_STATE_PENDING)) {
                int m = gy_alloc_cas_reservation_state_locked(oid,
                        GY_ALLOC_STATE_PENDING, GY_ALLOC_STATE_ALLOCATING);

                if (m < 0)
                    return OGS_ERROR;
                if (m == 0)
                    continue;   /* another worker moved it */
                gy_alloc_hook("after-alloc-claim");
            }
            /* state == allocating: finish it. */
            if (gy_alloc_marker_locked(p->imsi, id, &marker,
                        &marker_amount) != OGS_OK)
                return OGS_ERROR;

            if (!marker) {
                bson_t *bq = BCON_NEW("imsi", BCON_UTF8(p->imsi));
                mongoc_cursor_t *cursor = NULL;
                const bson_t *bdoc = NULL;
                bson_iter_t iter;
                bson_error_t error;
                int64_t available = 0;
                int64_t amount;
                char path[64];
                bson_t *query = NULL;
                bson_t *update = NULL;
                int matched;

                cursor = mongoc_collection_find_with_opts(
                        (mongoc_collection_t *)db_state.collection.balance,
                        bq, NULL, NULL);
                if (mongoc_cursor_next(cursor, &bdoc) &&
                    bson_iter_init_find(&iter, bdoc, "data_available") &&
                    BSON_ITER_HOLDS_NUMBER(&iter))
                    available = bson_iter_as_int64(&iter);
                if (mongoc_cursor_error(cursor, &error)) {
                    mongoc_cursor_destroy(cursor);
                    bson_destroy(bq);
                    return OGS_ERROR;
                }
                mongoc_cursor_destroy(cursor);
                bson_destroy(bq);

                if (available <= 0) {
                    (void)gy_alloc_cas_reservation_state_locked(oid,
                            GY_ALLOC_STATE_ALLOCATING,
                            GY_ALLOC_STATE_ABANDONED);
                    (void)gy_alloc_set_intent_state_locked(id,
                            GY_ALLOC_STATE_ABANDONED, 0, p->timestamp);
                    ogs_warn("[ocs] allocation abandoned, no available quota "
                             "imsi=%s id=%s", p->imsi, id);
                    return OCS_DB_INSERT_ERROR;
                }

                amount = requested > available ? available : requested;
                if (amount <= 0)
                    return OCS_DB_INSERT_ERROR;

                snprintf(path, sizeof(path), "gy_alloc_receipts.%s", id);
                query = BCON_NEW(
                        "imsi", BCON_UTF8(p->imsi),
                        "data_available", "{", "$gte", BCON_INT64(amount), "}",
                        path, "{", "$exists", BCON_BOOL(false), "}");
                update = BCON_NEW(
                        "$inc", "{",
                            "data_reserved", BCON_INT64(amount),
                            "data_available", BCON_INT64(-amount),
                            "version", BCON_INT64(1),
                        "}",
                        "$set", "{",
                            path, BCON_INT64(amount),
                            "updated_at", BCON_UTF8(p->timestamp),
                        "}");
                matched = ocs_db_update_one_count(
                        (mongoc_collection_t *)db_state.collection.balance,
                        query, update, &error);
                bson_destroy(query);
                bson_destroy(update);
                if (matched < 0)
                    return OGS_ERROR;
                if (matched == 0)
                    continue;   /* raced: re-read marker/available */
                marker_amount = amount;
                gy_alloc_hook("after-alloc-balance");
            }

            gy_alloc_hook("before-alloc-activate");
            {
                int m = gy_alloc_activate_locked(oid, marker_amount,
                        p->timestamp);

                if (m < 0)
                    return OGS_ERROR;
                if (m == 0)
                    continue;
            }
            gy_alloc_hook("after-alloc-activate");

            (void)gy_alloc_marker_remove_locked(p->imsi, id);
            /*
             * Receipt retirement and intent completion are separate durable
             * writes. This point exposes the intermediate state: the
             * reservation is active and the balance delta is applied, but the
             * intent still says allocating and the marker is gone. Recovery
             * observes the active reservation and only completes the intent,
             * so it cannot reapply the delta.
             */
            gy_alloc_hook("after-alloc-receipt-retire");
            (void)gy_alloc_set_intent_state_locked(id,
                    GY_ALLOC_STATE_COMMITTED, marker_amount, p->timestamp);
            gy_alloc_hook("after-alloc-commit");
            *actual = marker_amount;
            ogs_info("[ocs] allocation committed id=%s imsi=%s session=%s "
                     "granted=%ld requested=%ld", id, p->imsi, p->session_id,
                    (long)marker_amount, (long)requested);
            return OCS_DB_INSERT_OK;
        }

        /* No reservation document. */
        if (gy_alloc_marker_locked(p->imsi, id, &marker, &marker_amount)
                != OGS_OK)
            return OGS_ERROR;
        if (marker) {
            /* Delta applied, reservation missing: recreate it from the intent
             * and finish. The amount comes from the balance marker, never from
             * a recomputation. */
            int rc = gy_alloc_insert_reservation_locked(oid, p,
                    GY_ALLOC_STATE_ACTIVE, marker_amount);

            if (rc == OCS_DB_INSERT_DUPLICATE)
                continue;
            if (rc != OCS_DB_INSERT_OK)
                return OGS_ERROR;
            (void)gy_alloc_marker_remove_locked(p->imsi, id);
            (void)gy_alloc_set_intent_state_locked(id,
                    GY_ALLOC_STATE_COMMITTED, marker_amount, p->timestamp);
            ogs_warn("[ocs] allocation recovered without reservation: id=%s "
                     "imsi=%s granted=%ld", id, p->imsi,
                    (long)marker_amount);
            *actual = marker_amount;
            return OCS_DB_INSERT_OK;
        }

        {
            int rc = gy_alloc_insert_reservation_locked(oid, p,
                    GY_ALLOC_STATE_PENDING, 0);

            if (rc == OCS_DB_INSERT_DUPLICATE)
                continue;
            if (rc != OCS_DB_INSERT_OK)
                return OGS_ERROR;
        }
    }

    ogs_error("[ocs] allocation did not converge id=%s imsi=%s",
            id, p->imsi);
    (void)gy_alloc_set_intent_state_locked(id, GY_ALLOC_STATE_REQUIRED, 0,
            p->timestamp);
    return OGS_ERROR;
}

/*
 * Read one string/int field from an intent document.
 */
static void gy_intent_str(const bson_t *doc, const char *field,
        char *out, size_t len)
{
    bson_iter_t iter;

    if (!out || !len)
        return;
    out[0] = '\0';
    if (bson_iter_init_find(&iter, doc, field) && BSON_ITER_HOLDS_UTF8(&iter))
        ogs_cpystrn(out, bson_iter_utf8(&iter, NULL), len);
}

static int64_t gy_intent_i64(const bson_t *doc, const char *field)
{
    bson_iter_t iter;

    if (bson_iter_init_find(&iter, doc, field) && BSON_ITER_HOLDS_NUMBER(&iter))
        return bson_iter_as_int64(&iter);
    return 0;
}

static int gy_intent_bool(const bson_t *doc, const char *field)
{
    bson_iter_t iter;

    if (bson_iter_init_find(&iter, doc, field) && BSON_ITER_HOLDS_BOOL(&iter))
        return bson_iter_bool(&iter) ? 1 : 0;
    return 0;
}

/*
 * Recovery sweep. Drives every intent that has not reached a terminal state
 * for one subscriber (or all subscribers when imsi is NULL). The intent
 * document carries everything needed to finish or abandon the allocation, so
 * recovery never depends on adopting an existing reservation.
 *
 * Returns the number of driven intents, or -1 on a read error.
 */
int ocs_db_gy_recover_allocations(const char *imsi)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    char ids[32][25];
    int n = 0;
    int i;
    int driven = 0;

    if (!db_state.initialized)
        return -1;

    if (imsi && imsi[0]) {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "state", "{", "$nin", "[",
                    BCON_UTF8(GY_ALLOC_STATE_COMMITTED),
                    BCON_UTF8(GY_ALLOC_STATE_ABANDONED),
                    BCON_UTF8(GY_ALLOC_STATE_REQUIRED), "]", "}");
    } else {
        query = BCON_NEW(
                "state", "{", "$nin", "[",
                    BCON_UTF8(GY_ALLOC_STATE_COMMITTED),
                    BCON_UTF8(GY_ALLOC_STATE_ABANDONED),
                    BCON_UTF8(GY_ALLOC_STATE_REQUIRED), "]", "}");
    }
    opts = BCON_NEW("limit", BCON_INT64(32));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.allocation,
            query, opts, NULL);
    while (mongoc_cursor_next(cursor, &doc) && n < 32) {
        bson_iter_t iter;

        if (bson_iter_init_find(&iter, doc, "_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(ids[n++], bson_iter_utf8(&iter, NULL),
                    sizeof(ids[n]));
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] allocation recovery scan failed: %s", error.message);
        n = 0;
        driven = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    for (i = 0; i < n; i++) {
        bson_t *q = BCON_NEW("_id", BCON_UTF8(ids[i]));
        char imsi_buf[16] = "";
        char sess_buf[256] = "";
        char apn_buf[101] = "";
        char sk_buf[201] = "";
        char gt_buf[16] = "";
        char tr_buf[65] = "";
        char state_buf[32] = "";
        gy_alloc_params_t p;
        bson_oid_t oid;
        int64_t requested = 0;
        int64_t actual = 0;

        mongoc_cursor_t *one = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.allocation,
                q, NULL, NULL);

        if (!mongoc_cursor_next(one, &doc)) {
            if (mongoc_cursor_error(one, &error)) {
                ogs_error("[ocs] allocation recovery read failed id=%s "
                          "error=%s", ids[i], error.message);
            }
            mongoc_cursor_destroy(one);
            bson_destroy(q);
            continue;
        }

        gy_intent_str(doc, "imsi", imsi_buf, sizeof(imsi_buf));
        gy_intent_str(doc, "session_id", sess_buf, sizeof(sess_buf));
        gy_intent_str(doc, "apn", apn_buf, sizeof(apn_buf));
        gy_intent_str(doc, "service_key", sk_buf, sizeof(sk_buf));
        gy_intent_str(doc, "grant_cc_request_type", gt_buf, sizeof(gt_buf));
        gy_intent_str(doc, "tariff_rule_id", tr_buf, sizeof(tr_buf));
        gy_intent_str(doc, "state", state_buf, sizeof(state_buf));
        requested = gy_intent_i64(doc, "requested_octets");

        memset(&p, 0, sizeof(p));
        p.imsi = imsi_buf;
        p.session_id = sess_buf;
        p.apn = apn_buf;
        p.service_key = sk_buf;
        p.grant_type = gt_buf;
        p.grant_number = (int)gy_intent_i64(doc, "grant_cc_request_number");
        p.result_code = (int)gy_intent_i64(doc, "result_code");
        p.validity_time = (int32_t)gy_intent_i64(doc, "validity_time");
        p.final_unit = gy_intent_bool(doc, "final_unit");
        p.final_unit_action = (int)gy_intent_i64(doc, "final_unit_action");
        p.rating_group = (uint32_t)gy_intent_i64(doc, "rating_group");
        p.rating_group_present = gy_intent_bool(doc, "rating_group_present");
        p.service_identifier =
                (uint32_t)gy_intent_i64(doc, "service_identifier");
        p.service_identifier_present =
                gy_intent_bool(doc, "service_identifier_present");
        p.tariff_rule_id = tr_buf;
        p.timestamp = "recovery";
        mongoc_cursor_destroy(one);
        bson_destroy(q);

        if (!imsi_buf[0] || !sess_buf[0] || !apn_buf[0]) {
            ogs_error("[ocs] allocation recovery: intent %s is missing its "
                      "identity, quarantining", ids[i]);
            (void)gy_alloc_set_intent_state_locked(ids[i],
                    GY_ALLOC_STATE_REQUIRED, 0, "recovery");
            continue;
        }
        if (strcmp(state_buf, GY_ALLOC_STATE_ALLOCATING) != 0 &&
            strcmp(state_buf, GY_ALLOC_STATE_PENDING) != 0 &&
            strcmp(state_buf, GY_ALLOC_STATE_INTENT) != 0) {
            (void)gy_alloc_set_intent_state_locked(ids[i],
                    GY_ALLOC_STATE_REQUIRED, 0, "recovery");
            continue;
        }

        if (bson_oid_is_valid(ids[i], 24))
            bson_oid_init_from_string(&oid, ids[i]);
        else
            continue;

        if (gy_alloc_drive_locked(ids[i], &oid, &p, requested, &actual)
                == OCS_DB_INSERT_OK) {
            driven++;
            ogs_info("[ocs] allocation recovery completed id=%s imsi=%s "
                     "granted=%ld", ids[i], imsi_buf, (long)actual);
        } else {
            /* Not backed and abandoned, or a write failure: leave the intent
             * visible for the next sweep instead of claiming success. */
            ogs_warn("[ocs] allocation recovery incomplete id=%s imsi=%s",
                    ids[i], imsi_buf);
        }
    }

    ogs_thread_mutex_unlock(&ctx->db_lock);
    return driven;
}

#define GY_ADMISSION_ORPHAN_GRACE 30

/* 1 found, 0 absent, -1 error. Lock held. */
static int gy_alloc_state_locked(const char *id, char *state, size_t state_len)
{
    bson_t *query = BCON_NEW("_id", BCON_UTF8(id));
    mongoc_cursor_t *cursor;
    const bson_t *doc = NULL;
    bson_error_t error;
    int found = 0;

    state[0] = '\0';
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.allocation,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t it;
        found = 1;
        if (bson_iter_init_find(&it, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&it))
            ogs_cpystrn(state, bson_iter_utf8(&it, NULL), state_len);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] admission sweep: allocation read failed id=%s "
                  "error=%s", id, error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return found;
}

/* Lock held. */
static int gy_session_release_admission_locked(const char *session_id,
        const char *admission_id)
{
    bson_t *query = NULL;
    bson_t *update = NULL;
    char path[96];
    bson_error_t error;
    int matched;

    snprintf(path, sizeof(path), "admissions.%s", admission_id);
    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            path, "{", "$exists", BCON_BOOL(true), "}");
    update = BCON_NEW(
            "$unset", "{", path, BCON_UTF8(""), "}",
            "$inc", "{", "admission_count", BCON_INT32(-1), "}");
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.session,
            query, update, &error);
    bson_destroy(query);
    bson_destroy(update);
    if (matched < 0) {
        ogs_error("[ocs] admission sweep release failed session=%s id=%s "
                  "error=%s", session_id, admission_id, error.message);
        return OGS_ERROR;
    }
    return matched > 0 ? OGS_OK : OGS_ERROR;
}

/*
 * Remove admissions whose allocation is already terminal, or whose allocation
 * never became durable. A live allocation is never released: its state is
 * intent/pending/allocating, and only the explicit commit/abandon path (or the
 * allocation recovery sweep) ends it.
 *
 * A completely missing allocation document is ambiguous only for the short
 * interval between admission and intent write. The grace period keeps that
 * live window out of the sweep; an age beyond it means the writer died before
 * writing the intent, so there is no financial effect to preserve.
 */
int ocs_db_gy_release_stale_admissions(void)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    int released = 0;
    time_t now = time(NULL);

    if (!db_state.initialized)
        return 0;

    query = BCON_NEW("admission_count", "{", "$gt", BCON_INT32(0), "}");
    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, NULL, NULL);
    while (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t it, adm;
        char session_id[256] = "";
        char imsi[64] = "";
        char admission_ids[16][25];
        char admission_owner[16][80];
        int64_t admitted_at[16];
        int count = 0;
        int i;

        if (bson_iter_init_find(&it, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&it))
            ogs_cpystrn(session_id, bson_iter_utf8(&it, NULL),
                    sizeof(session_id));
        if (bson_iter_init_find(&it, doc, "imsi") && BSON_ITER_HOLDS_UTF8(&it))
            ogs_cpystrn(imsi, bson_iter_utf8(&it, NULL), sizeof(imsi));
        if (!session_id[0])
            continue;
        if (!bson_iter_init_find(&it, doc, "admissions") ||
            !BSON_ITER_HOLDS_DOCUMENT(&it))
            continue;
        bson_iter_recurse(&it, &adm);
        while (bson_iter_next(&adm) && count < 16) {
            const char *key = bson_iter_key(&adm);
            if (!key || strlen(key) != 24)
                continue;
            ogs_cpystrn(admission_ids[count], key, 25);
            admitted_at[count] = 0;
            admission_owner[count][0] = '\0';
            if (BSON_ITER_HOLDS_DOCUMENT(&adm)) {
                bson_iter_t val;
                bson_iter_recurse(&adm, &val);
                while (bson_iter_next(&val)) {
                    if (!strcmp(bson_iter_key(&val), "at") &&
                        BSON_ITER_HOLDS_NUMBER(&val))
                        admitted_at[count] = bson_iter_as_int64(&val);
                    else if (!strcmp(bson_iter_key(&val), "instance") &&
                             BSON_ITER_HOLDS_UTF8(&val))
                        ogs_cpystrn(admission_owner[count],
                                bson_iter_utf8(&val, NULL),
                                sizeof(admission_owner[count]));
                }
            }
            count++;
        }

        for (i = 0; i < count; i++) {
            char state[32] = "";
            int have = gy_alloc_state_locked(admission_ids[i], state,
                    sizeof(state));
            int release = 0;

            if (have < 0)
                continue;
            if (have > 0) {
                if (!strcmp(state, GY_ALLOC_STATE_COMMITTED) ||
                    !strcmp(state, GY_ALLOC_STATE_ABANDONED))
                    release = 1;
            } else {
                bson_oid_t oid;
                int marker = 0;
                int64_t marker_amount = 0;
                int64_t reserved = 0;
                char resv_state[32] = "";
                int have_resv = 0;

                if (bson_oid_is_valid(admission_ids[i], 24)) {
                    bson_oid_init_from_string(&oid, admission_ids[i]);
                    have_resv = gy_alloc_read_reservation_locked(&oid,
                            resv_state, sizeof(resv_state), &reserved);
                }
                if (have_resv > 0) {
                    release = 1;
                } else if (imsi[0] &&
                           gy_alloc_marker_locked(imsi, admission_ids[i],
                               &marker, &marker_amount) == OGS_OK && marker) {
                    /* The balance delta exists: allocation recovery owns it. */
                    release = 0;
                } else if (strcmp(admission_owner[i],
                           db_state.instance_id) != 0 &&
                           now - admitted_at[i] >=
                           GY_ADMISSION_ORPHAN_GRACE) {
                    /*
                     * A token from another incarnation with no allocation
                     * document cannot have reached the balance: the intent is
                     * written only after admission, and a crash before it
                     * leaves no financial effect. A token of this same
                     * incarnation belongs to a live worker and is never
                     * reclaimed, however long that worker is held.
                     */
                    release = 1;
                }
            }

            if (release &&
                gy_session_release_admission_locked(session_id,
                    admission_ids[i]) == OGS_OK) {
                released++;
                ogs_info("[ocs] stale admission released: session=%s "
                         "allocation=%s allocation_state=%s",
                        session_id, admission_ids[i],
                        have > 0 ? state : "missing");
            }
        }
    }
    if (mongoc_cursor_error(cursor, &error))
        ogs_error("[ocs] admission sweep failed: %s", error.message);
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    return released;
}

int ocs_db_reserve_quota_service(const char *session_id, const char *imsi,
        const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *grant_cc_request_type, int grant_cc_request_number,
        int64_t grant_octets, int result_code, int32_t validity_time,
        int final_unit, int final_unit_action,
        int64_t *before_available, int64_t *after_available,
        const char *tariff_rule_id, int64_t *reserved_out)
{
    ocs_context_t *ctx = ocs_self();
    ocs_gy_service_id_t service;
    gy_alloc_params_t p;
    char service_key[OCS_GY_SERVICE_KEY_LEN];
    char alloc_id[25];
    char timestamp[32];
    bson_oid_t oid;
    int64_t before = 0;
    int64_t after = 0;
    int64_t actual = 0;
    int admitted = 0;
    int rc;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !imsi || !apn || !grant_cc_request_type)
        return OGS_ERROR;
    if (before_available) *before_available = 0;
    if (after_available) *after_available = 0;
    if (reserved_out) *reserved_out = 0;

    if (grant_octets <= 0) return OGS_OK;

    ocs_gy_service_id_set(&service, apn, rating_group,
            rating_group_present ? true : false, service_identifier,
            service_identifier_present ? true : false);
    if (ocs_gy_service_id_key(&service, service_key,
                sizeof(service_key)) != 0) {
        ogs_error("[ocs] reserve_quota: service identity too long "
                  "session=%s", session_id);
        return OGS_ERROR;
    }

    get_iso8601(timestamp, sizeof(timestamp));

    memset(&p, 0, sizeof(p));
    p.imsi = imsi;
    p.session_id = session_id;
    p.apn = apn;
    p.service_key = service_key;
    p.grant_type = grant_cc_request_type;
    p.grant_number = grant_cc_request_number;
    p.result_code = result_code;
    p.validity_time = validity_time;
    p.final_unit = final_unit;
    p.final_unit_action = final_unit_action;
    p.rating_group = rating_group;
    p.rating_group_present = rating_group_present;
    p.service_identifier = service_identifier;
    p.service_identifier_present = service_identifier_present;
    p.tariff_rule_id = tariff_rule_id;
    p.timestamp = timestamp;

    if (gy_alloc_identity(&p, alloc_id, &oid) != 0)
        return OGS_ERROR;

    /*
     * Durable allocation: the intent is written first, the balance delta is
     * guarded by a marker written in the same update, and the reservation is
     * driven to an active state under its own CAS. A crash between any two
     * steps is completed by ocs_db_gy_recover_allocations() from the intent,
     * never by guessing from the balance alone.
     */
    /*
     * A new UPDATE grant needs a durable admission on the live session. The
     * CAS is the linearization point: after cleanup claims the session, no
     * admission can be installed; while this token exists, cleanup cannot
     * claim. The token is keyed by the deterministic allocation id, so it is
     * recoverable without a second identity.
     */
    if (!strcmp(grant_cc_request_type, "UPDATE")) {
        if (ocs_db_session_admit(session_id, alloc_id) != OGS_OK) {
            ogs_warn("[ocs] reserve_quota not admitted: session=%s "
                     "allocation=%s", session_id, alloc_id);
            return OCS_DB_INSERT_NOT_ADMITTED;
        }
        admitted = 1;
        gy_alloc_hook("after-session-admit");
    }

    ogs_thread_mutex_lock(&ctx->db_lock);

    if (gy_alloc_available_locked(imsi, &before) != 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        if (admitted)
            (void)ocs_db_session_release_admission(session_id, alloc_id);
        return OGS_ERROR;
    }

    rc = gy_alloc_intent_upsert_locked(alloc_id, &p, grant_octets);
    if (rc == OGS_OK) {
        int64_t available_after = 0;

        gy_alloc_hook("after-alloc-intent");
        rc = gy_alloc_drive_locked(alloc_id, &oid, &p, grant_octets, &actual);
        if (rc == OCS_DB_INSERT_OK &&
            gy_alloc_available_locked(imsi, &available_after) == 0)
            after = available_after;
        else
            after = before - actual;
    }

    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (admitted &&
        ocs_db_session_release_admission(session_id, alloc_id) != OGS_OK) {
        /*
         * The allocation itself is decided; a stranded admission is reclaimed
         * by the stale-admission sweep, so this must not turn a committed grant
         * into a failure answer.
         */
        ogs_error("[ocs] admission release deferred: session=%s allocation=%s",
                session_id, alloc_id);
    }

    if (rc != OCS_DB_INSERT_OK) {
        ogs_error("[ocs] reserve_quota failed imsi=%s session=%s apn=%s "
                  "requested=%ld rc=%d", imsi, session_id, apn,
                (long)grant_octets, rc);
        return OGS_ERROR;
    }

    if (before_available) *before_available = before;
    if (after_available) *after_available = after;
    if (reserved_out) *reserved_out = actual;

    ogs_info("[ocs] reserve_quota imsi=%s session=%s apn=%s "
             "grant=%ld before_available=%ld after_available=%ld "
             "final_unit=%s allocation=%s",
            imsi, session_id, apn,
            (long)actual,
            (long)before, (long)after,
            final_unit ? "true" : "false", alloc_id);

    return OCS_DB_INSERT_OK;
}

/*
 * Compatibility wrapper: the legacy signature has no presence flags, so a
 * non-zero identifier is treated as present.
 */
int ocs_db_reserve_quota(const char *session_id, const char *imsi,
        const char *apn, const char *grant_cc_request_type,
        int grant_cc_request_number,
        int64_t grant_octets, int result_code, int32_t validity_time,
        int final_unit, int final_unit_action,
        int64_t *before_available, int64_t *after_available,
        int rating_group, int service_identifier, const char *tariff_rule_id,
        int64_t *reserved_out)
{
    return ocs_db_reserve_quota_service(session_id, imsi, apn,
            rating_group > 0 ? (uint32_t)rating_group : 0,
            rating_group > 0,
            service_identifier > 0 ? (uint32_t)service_identifier : 0,
            service_identifier > 0,
            grant_cc_request_type, grant_cc_request_number,
            grant_octets, result_code, validity_time,
            final_unit, final_unit_action,
            before_available, after_available, tariff_rule_id, reserved_out);
}

/* ------------------------------------------------------------------ */
/* Durable whole-request Gy outcome                                   */
/* ------------------------------------------------------------------ */

static void gy_group_append(bson_t *parent, const char *key,
        const ocs_db_gy_group_t *g)
{
    bson_t d;

    BSON_APPEND_DOCUMENT_BEGIN(parent, key, &d);
    BSON_APPEND_UTF8(&d, "service_key", g->service_key);
    BSON_APPEND_INT64(&d, "rating_group", (int64_t)g->rating_group);
    BSON_APPEND_INT64(&d, "service_identifier",
            (int64_t)g->service_identifier);
    BSON_APPEND_BOOL(&d, "rg_present", g->rating_group_present ? true : false);
    BSON_APPEND_BOOL(&d, "si_present", g->service_identifier_present ? true : false);
    BSON_APPEND_UTF8(&d, "rule_id", g->rule_id);
    BSON_APPEND_UTF8(&d, "charging_type", g->charging_type);
    BSON_APPEND_UTF8(&d, "unit", g->unit);
    BSON_APPEND_UTF8(&d, "mutation_id", g->mutation_id);
    BSON_APPEND_UTF8(&d, "usage_id", g->usage_id);
    BSON_APPEND_UTF8(&d, "usage_fingerprint", g->usage_fingerprint);
    BSON_APPEND_UTF8(&d, "outcome_note", g->outcome_note);
    BSON_APPEND_INT64(&d, "requested_octets", g->requested_octets);
    BSON_APPEND_BOOL(&d, "requested_present", g->requested_present ? true : false);
    BSON_APPEND_INT64(&d, "used_octets", g->used_octets);
    BSON_APPEND_BOOL(&d, "used_present", g->used_present ? true : false);
    BSON_APPEND_INT64(&d, "granted_octets", g->granted_octets);
    BSON_APPEND_INT32(&d, "validity_time", (int32_t)g->validity_time);
    BSON_APPEND_INT32(&d, "final_unit", g->final_unit);
    BSON_APPEND_INT32(&d, "final_unit_action", g->final_unit_action);
    BSON_APPEND_INT32(&d, "result_code", (int32_t)g->result_code);
    BSON_APPEND_INT64(&d, "settled_used", g->settled_used);
    BSON_APPEND_INT64(&d, "settled_debit", g->settled_debit);
    BSON_APPEND_INT64(&d, "held_octets", g->held_octets);
    BSON_APPEND_UTF8(&d, "hold_target_reservation_id",
            g->hold_target_reservation_id);
    BSON_APPEND_INT64(&d, "settled_overuse", g->settled_overuse);
    BSON_APPEND_INT32(&d, "service_state", g->service_state);
    bson_append_document_end(parent, &d);
}

static void gy_str(const bson_t *doc, const char *key, char *out, size_t len)
{
    bson_iter_t found;

    out[0] = '\0';
    if (bson_iter_init_find(&found, doc, key) && BSON_ITER_HOLDS_UTF8(&found))
        ogs_cpystrn(out, bson_iter_utf8(&found, NULL), len);
}

static int64_t gy_int(const bson_t *doc, const char *key, int64_t def)
{
    bson_iter_t found;

    if (bson_iter_init_find(&found, doc, key) && BSON_ITER_HOLDS_NUMBER(&found))
        return bson_iter_as_int64(&found);
    return def;
}

static int gy_bool(const bson_t *doc, const char *key)
{
    bson_iter_t found;

    if (bson_iter_init_find(&found, doc, key) && BSON_ITER_HOLDS_BOOL(&found))
        return bson_iter_bool(&found) ? 1 : 0;
    return 0;
}

static void gy_group_read(const bson_t *doc, ocs_db_gy_group_t *g)
{
    memset(g, 0, sizeof(*g));

    gy_str(doc, "service_key", g->service_key, sizeof(g->service_key));
    g->rating_group = (uint32_t)gy_int(doc, "rating_group", 0);
    g->service_identifier = (uint32_t)gy_int(doc, "service_identifier", 0);
    g->rating_group_present = gy_bool(doc, "rg_present");
    g->service_identifier_present = gy_bool(doc, "si_present");
    gy_str(doc, "rule_id", g->rule_id, sizeof(g->rule_id));
    gy_str(doc, "charging_type", g->charging_type, sizeof(g->charging_type));
    gy_str(doc, "unit", g->unit, sizeof(g->unit));
    gy_str(doc, "mutation_id", g->mutation_id, sizeof(g->mutation_id));
    gy_str(doc, "usage_id", g->usage_id, sizeof(g->usage_id));
    gy_str(doc, "usage_fingerprint", g->usage_fingerprint,
            sizeof(g->usage_fingerprint));
    gy_str(doc, "outcome_note", g->outcome_note, sizeof(g->outcome_note));
    g->requested_octets = gy_int(doc, "requested_octets", 0);
    g->requested_present = gy_bool(doc, "requested_present");
    g->used_octets = gy_int(doc, "used_octets", 0);
    g->used_present = gy_bool(doc, "used_present");
    g->granted_octets = gy_int(doc, "granted_octets", 0);
    g->validity_time = (uint32_t)gy_int(doc, "validity_time", 0);
    g->final_unit = (int)gy_int(doc, "final_unit", 0);
    g->final_unit_action = (int)gy_int(doc, "final_unit_action", 0);
    g->result_code = (uint32_t)gy_int(doc, "result_code", 0);
    g->settled_used = gy_int(doc, "settled_used", 0);
    g->settled_debit = gy_int(doc, "settled_debit", 0);
    g->held_octets = gy_int(doc, "held_octets", 0);
    gy_str(doc, "hold_target_reservation_id",
            g->hold_target_reservation_id,
            sizeof(g->hold_target_reservation_id));
    g->settled_overuse = gy_int(doc, "settled_overuse", 0);
    g->service_state = (int)gy_int(doc, "service_state", 0);
}

static void gy_outcome_fill(const bson_t *doc, ocs_db_gy_outcome_t *o)
{
    bson_iter_t it;
    bson_iter_t groups;
    bson_t child;
    int n = 0;

    memset(o, 0, sizeof(*o));
    bson_iter_init(&it, doc);

    gy_str(doc, "_id", o->request_id, sizeof(o->request_id));
    gy_str(doc, "fingerprint", o->fingerprint, sizeof(o->fingerprint));
    gy_str(doc, "session_id", o->session_id, sizeof(o->session_id));
    gy_str(doc, "imsi", o->imsi, sizeof(o->imsi));
    gy_str(doc, "apn", o->apn, sizeof(o->apn));
    o->cc_request_type = (uint32_t)gy_int(doc, "cc_request_type", 0);
    o->cc_request_number = (uint32_t)gy_int(doc, "cc_request_number", 0);
    o->cca_result = (uint32_t)gy_int(doc, "cca_result", 0);
    o->state = (int)gy_int(doc, "state", 0);

    if (!bson_iter_init_find(&it, doc, "groups") ||
        !BSON_ITER_HOLDS_ARRAY(&it) ||
        !bson_iter_recurse(&it, &groups))
        return;

    while (bson_iter_next(&groups) && n < OCS_GY_OUTCOME_MAX_GROUPS) {
        const uint8_t *buf = NULL;
        uint32_t len = 0;

        if (!BSON_ITER_HOLDS_DOCUMENT(&groups))
            continue;
        bson_iter_document(&groups, &len, &buf);
        bson_init_static(&child, buf, len);
        gy_group_read(&child, &o->groups[n]);
        bson_destroy(&child);
        n++;
    }
    o->group_count = n;
}

ocs_db_outcome_rc_t ocs_db_gy_outcome_begin(const ocs_db_gy_outcome_t *o)
{
    bson_t *doc = NULL;
    bson_t groups_arr;
    bson_error_t error;
    char timestamp[32];
    int i;

    if (!db_state.initialized || !o) return OCS_DB_OUTCOME_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));
    doc = BCON_NEW(
            "_id", BCON_UTF8(o->request_id),
            "fingerprint", BCON_UTF8(o->fingerprint),
            "session_id", BCON_UTF8(o->session_id),
            "imsi", BCON_UTF8(o->imsi),
            "apn", BCON_UTF8(o->apn),
            "cc_request_type", BCON_INT32((int32_t)o->cc_request_type),
            "cc_request_number", BCON_INT32((int32_t)o->cc_request_number),
            "cca_result", BCON_INT32(0),
            "state", BCON_INT32(0),
            "created_at", BCON_UTF8(timestamp),
            "updated_at", BCON_UTF8(timestamp));

    BSON_APPEND_ARRAY_BEGIN(doc, "groups", &groups_arr);
    for (i = 0; i < o->group_count; i++) {
        char key[16];

        snprintf(key, sizeof(key), "%d", i);
        gy_group_append(&groups_arr, key, &o->groups[i]);
    }
    bson_append_array_end(doc, &groups_arr);

    ogs_thread_mutex_lock(&ocs_self()->db_lock);
    if (!mongoc_collection_insert(
                (mongoc_collection_t *)db_state.collection.outcome,
                MONGOC_INSERT_NONE, doc, NULL, &error)) {
        ogs_thread_mutex_unlock(&ocs_self()->db_lock);
        bson_destroy(doc);
        if (error.code == MONGOC_ERROR_DUPLICATE_KEY)
            return OCS_DB_OUTCOME_EXISTS;
        ogs_error("[ocs] outcome insert failed: %s", error.message);
        return OCS_DB_OUTCOME_ERROR;
    }
    ogs_thread_mutex_unlock(&ocs_self()->db_lock);
    bson_destroy(doc);
    return OCS_DB_OUTCOME_OK;
}

ocs_db_outcome_rc_t ocs_db_gy_outcome_load(const char *request_id,
        ocs_db_gy_outcome_t *o)
{
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    int found = 0;

    if (!db_state.initialized || !request_id || !o)
        return OCS_DB_OUTCOME_ERROR;

    memset(o, 0, sizeof(*o));
    query = BCON_NEW("_id", BCON_UTF8(request_id));

    ogs_thread_mutex_lock(&ocs_self()->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.outcome,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        gy_outcome_fill(doc, o);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] outcome read failed: %s", error.message);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        ogs_thread_mutex_unlock(&ocs_self()->db_lock);
        return OCS_DB_OUTCOME_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ocs_self()->db_lock);
    return found ? OCS_DB_OUTCOME_EXISTS : OCS_DB_OUTCOME_OK;
}

/*
 * Highest invocation sequence already recorded for a charging session.
 * CHF Update/Release use it to reject a stale invocation that would otherwise
 * settle the reservation created by a newer request.
 */
int ocs_db_gy_outcome_max_number(const char *session_id, uint32_t *max_number)
{
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    int result = OGS_OK;

    if (!db_state.initialized || !session_id || !max_number)
        return OGS_ERROR;

    *max_number = 0;
    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    opts = BCON_NEW(
            "sort", "{", "cc_request_number", BCON_INT32(-1), "}",
            "limit", BCON_INT64(1),
            "projection", "{", "cc_request_number", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ocs_self()->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.outcome,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t it;

        if (bson_iter_init_find(&it, doc, "cc_request_number")) {
            int64_t value = bson_iter_as_int64(&it);

            if (value < 0 || value > (int64_t)UINT32_MAX)
                result = OGS_ERROR;
            else
                *max_number = (uint32_t)value;
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] outcome sequence read failed: %s", error.message);
        result = OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    ogs_thread_mutex_unlock(&ocs_self()->db_lock);

    return result;
}

int ocs_db_gy_outcome_store_group(const char *request_id, int index,
        const ocs_db_gy_group_t *group)
{
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t set;
    char path[32];
    char timestamp[32];
    bson_error_t error;
    int matched;

    if (!db_state.initialized || !request_id || !group ||
        index < 0 || index >= OCS_GY_OUTCOME_MAX_GROUPS)
        return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));
    snprintf(path, sizeof(path), "groups.%d", index);

    query = BCON_NEW("_id", BCON_UTF8(request_id));
    update = bson_new();
    BSON_APPEND_DOCUMENT_BEGIN(update, "$set", &set);
    gy_group_append(&set, path, group);
    BSON_APPEND_UTF8(&set, "updated_at", timestamp);
    bson_append_document_end(update, &set);

    ogs_thread_mutex_lock(&ocs_self()->db_lock);
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.outcome,
            query, update, &error);
    ogs_thread_mutex_unlock(&ocs_self()->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[ocs] outcome group update failed: %s", error.message);
        return OGS_ERROR;
    }
    return matched == 1 ? OGS_OK : OGS_ERROR;
}

int ocs_db_gy_outcome_finish(const char *request_id, uint32_t cca_result,
        int state)
{
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    int matched;

    if (!db_state.initialized || !request_id) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));
    query = BCON_NEW("_id", BCON_UTF8(request_id));
    update = BCON_NEW(
            "$set", "{",
                "cca_result", BCON_INT32((int32_t)cca_result),
                "state", BCON_INT32(state),
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ocs_self()->db_lock);
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.outcome,
            query, update, &error);
    ogs_thread_mutex_unlock(&ocs_self()->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[ocs] outcome finish failed: %s", error.message);
        return OGS_ERROR;
    }
    return matched == 1 ? OGS_OK : OGS_ERROR;
}

static int ocs_settle_active_reservation(const char *imsi,
        const char *session_id, const char *apn, const char *service_key,
        const bson_oid_t *resv_id, uint64_t used_octets,
        const char *operation_id, const char *usage_fingerprint,
        int hold_mode, int strict_identity,
        int64_t *new_available, int *exhausted,
        int64_t *held_octets_out, char *hold_target_out,
        size_t hold_target_len,
        const ocs_db_renew_request_t *renew_req,
        ocs_db_renew_result_t *renew_out);

int ocs_db_settle_active_reservation(const char *imsi,
        const char *session_id, const char *apn,
        uint64_t used_octets,
        int64_t *new_available, int *exhausted)
{
    return ocs_settle_active_reservation(imsi, session_id, apn, NULL, NULL,
            used_octets, NULL, NULL, 0, 0,
            new_available, exhausted, NULL, NULL, 0, NULL, NULL);
}

/*
 * Locate an active reservation written before service_key existed, matching
 * the service identity recorded on the document. Returns the number of
 * matches; *oid receives the single match when count == 1.
 */
static int ocs_find_legacy_reservation(const char *imsi,
        const char *session_id, const char *apn, int64_t rating_group,
        int rg_present, int64_t service_identifier, int si_present,
        bson_oid_t *oid)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int count = 0;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "apn", BCON_UTF8(apn),
            "state", BCON_UTF8("active"),
            "service_key", "{", "$exists", BCON_BOOL(false), "}",
            "rating_group", BCON_INT64(rg_present ? rating_group : 0),
            "service_identifier",
                BCON_INT64(si_present ? service_identifier : 0));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, NULL, NULL);
    while (mongoc_cursor_next(cursor, &doc)) {
        count++;
        if (count == 1 && oid &&
            bson_iter_init_find(&iter, doc, "_id") &&
            BSON_ITER_HOLDS_OID(&iter))
            bson_oid_copy(bson_iter_oid(&iter), oid);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] legacy reservation lookup failed: %s",
                error.message);
        count = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return count;
}

int ocs_db_settle_active_reservation_by_service(const char *imsi,
        const char *session_id, const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        uint64_t used_octets,
        int64_t *new_available, int *exhausted)
{
    ocs_gy_service_id_t service;
    char service_key[OCS_GY_SERVICE_KEY_LEN];

    if (!imsi || !session_id || !apn) return OCS_DB_SETTLE_ERROR;
    ocs_gy_service_id_set(&service, apn, rating_group,
            rating_group_present ? true : false, service_identifier,
            service_identifier_present ? true : false);
    if (ocs_gy_service_id_key(&service, service_key,
                sizeof(service_key)) != 0)
        return OCS_DB_SETTLE_ERROR;

    {
        int rc = ocs_settle_active_reservation(imsi, session_id, apn,
                service_key, NULL, used_octets, NULL, NULL, 0, 0,
                new_available, exhausted, NULL, NULL, 0, NULL, NULL);

        if (rc != OCS_DB_SETTLE_ALREADY_SETTLED)
            return rc;

        /*
         * Legacy compatibility: reservations created before service_key
         * existed have no identity key. Settle one only when exactly one
         * active reservation remains for the session and APN; with several
         * candidates the match is ambiguous and must not be guessed.
         */
        {
            bson_oid_t legacy_oid;
            int matches = ocs_find_legacy_reservation(imsi, session_id, apn,
                    (int64_t)rating_group, rating_group_present,
                    (int64_t)service_identifier,
                    service_identifier_present, &legacy_oid);

            if (matches < 0)
                return OCS_DB_SETTLE_ERROR;
            if (matches == 0)
                return OCS_DB_SETTLE_ALREADY_SETTLED;
            if (matches > 1) {
                ogs_error("[ocs] ambiguous legacy reservations: "
                          "imsi=%s session=%s apn=%s rg=%u si=%u matches=%d",
                        imsi, session_id, apn, rating_group,
                        service_identifier, matches);
                return OCS_DB_SETTLE_ERROR;
            }
            ogs_warn("[ocs] settling legacy reservation without "
                     "service_key: imsi=%s session=%s apn=%s",
                    imsi, session_id, apn);
            return ocs_settle_active_reservation(imsi, session_id, apn,
                    NULL, &legacy_oid, used_octets, NULL, NULL, 0, 0,
                    new_available, exhausted, NULL, NULL, 0, NULL, NULL);
        }
    }
}

int ocs_db_settle_active_reservation_by_service_identified(const char *imsi,
        const char *session_id, const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        uint64_t used_octets,
        const char *operation_id, const char *usage_fingerprint,
        int hold_mode,
        int64_t *new_available, int *exhausted,
        int64_t *held_octets, char *hold_target_id, size_t hold_target_len)
{
    ocs_gy_service_id_t service;
    char service_key[OCS_GY_SERVICE_KEY_LEN];

    if (held_octets) *held_octets = 0;
    if (hold_target_id && hold_target_len) hold_target_id[0] = '\0';
    if (!imsi || !session_id || !apn) return OCS_DB_SETTLE_ERROR;
    ocs_gy_service_id_set(&service, apn, rating_group,
            rating_group_present ? true : false, service_identifier,
            service_identifier_present ? true : false);
    if (ocs_gy_service_id_key(&service, service_key,
                sizeof(service_key)) != 0)
        return OCS_DB_SETTLE_ERROR;

    {
        int rc = ocs_settle_active_reservation(imsi, session_id, apn,
                service_key, NULL, used_octets,
                operation_id, usage_fingerprint, hold_mode, 1,
                new_available, exhausted, held_octets,
                hold_target_id, hold_target_len, NULL, NULL);

        if (rc != OCS_DB_SETTLE_ALREADY_SETTLED)
            return rc;

        {
            bson_oid_t legacy_oid;
            int matches = ocs_find_legacy_reservation(imsi, session_id, apn,
                    (int64_t)rating_group, rating_group_present,
                    (int64_t)service_identifier,
                    service_identifier_present, &legacy_oid);

            if (matches < 0)
                return OCS_DB_SETTLE_ERROR;
            if (matches == 0)
                return rc;
            if (matches > 1) {
                ogs_error("[ocs] ambiguous legacy reservations: "
                          "imsi=%s session=%s apn=%s rg=%u si=%u matches=%d",
                        imsi, session_id, apn, rating_group,
                        service_identifier, matches);
                return OCS_DB_SETTLE_ERROR;
            }
            ogs_warn("[ocs] settling legacy reservation without "
                     "service_key: imsi=%s session=%s apn=%s",
                    imsi, session_id, apn);
            return ocs_settle_active_reservation(imsi, session_id, apn,
                    NULL, &legacy_oid, used_octets,
                    operation_id, usage_fingerprint, hold_mode, 1,
                    new_available, exhausted, held_octets,
                    hold_target_id, hold_target_len, NULL, NULL);
        }
    }
}

static int gy_hash_token24(const char *canonical, char out[25]);
static void gy_renew_notify_test_point(const char *point);
static void gy_renew_admission_id(const char *session_id,
        const char *service_key, const char *operation_id,
        const char *usage_fingerprint, char out[25]);
static int gy_renew_replay_release(const char *imsi, const char *session_id,
        const char *apn, const char *service_key,
        const char *operation_id, const char *usage_fingerprint,
        const char *source_token, int64_t rec_granted, int64_t rec_carried,
        int64_t rec_reserved, const char *rec_target);

static int gy_renew_finish_admission(const char *session_id,
        const char *admission_id, int rc)
{
    if (ocs_db_session_release_admission(session_id, admission_id) != OGS_OK) {
        ogs_error("[ocs] renew admission release deferred: session=%s "
                  "admission=%s", session_id, admission_id);
        return OCS_DB_SETTLE_RECOVERY_PENDING;
    }
    return rc;
}

/*
 * Identity-aware renewal with remaining-entitlement carry.
 *
 * A retry of the same Update first looks for its own source reservation
 * (active with a pending plan or already settled with the renew protocol).
 * That avoids confusing the source with the renewed reservation created by
 * the same operation.  Other Updates select the single active reservation of
 * the service as usual.
 */
int ocs_db_renew_active_reservation_by_service_identified(
        const char *imsi, const char *session_id, const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        uint64_t used_octets,
        const char *operation_id, const char *usage_fingerprint,
        const ocs_db_renew_request_t *request, int strict_identity,
        int64_t *new_available, int *exhausted,
        ocs_db_renew_result_t *result)
{
    ocs_context_t *ctx = ocs_self();
    ocs_gy_service_id_t service;
    char service_key[OCS_GY_SERVICE_KEY_LEN];
    bson_oid_t source_oid;
    int have_source = 0;
    char source_state[24] = "";
    int64_t rec_granted = 0, rec_carried = 0, rec_reserved = 0;
    char rec_target[25] = "";
    char admit_id[25] = "";
    int rc;

    if (result)
        memset(result, 0, sizeof(*result));
    if (new_available) *new_available = 0;
    if (exhausted) *exhausted = 0;
    if (!imsi || !session_id || !apn || !request || !result)
        return OCS_DB_SETTLE_ERROR;
    if (!operation_id || !operation_id[0] ||
            !usage_fingerprint || !usage_fingerprint[0])
        return OCS_DB_SETTLE_ERROR;
    ocs_gy_service_id_set(&service, apn, rating_group,
            rating_group_present ? true : false, service_identifier,
            service_identifier_present ? true : false);
    if (ocs_gy_service_id_key(&service, service_key,
                sizeof(service_key)) != 0)
        return OCS_DB_SETTLE_ERROR;

    /* Look for this exact operation on a reservation first. */
    if (db_state.initialized) {
        bson_t *query = BCON_NEW(
                "session_id", BCON_UTF8(session_id),
                "imsi", BCON_UTF8(imsi),
                "apn", BCON_UTF8(apn),
                "service_key", BCON_UTF8(service_key),
                "settle_protocol", BCON_INT32(GY_MUTATION_PROTOCOL_RENEW),
                "settle_operation_id", BCON_UTF8(operation_id),
                "settle_usage_fingerprint", BCON_UTF8(usage_fingerprint));
        bson_t *opts = BCON_NEW("limit", BCON_INT64(1),
                "sort", "{", "created_at", BCON_INT32(-1), "}");
        mongoc_cursor_t *cursor;
        const bson_t *doc = NULL;
        bson_iter_t iter;
        bson_error_t error;

        ogs_thread_mutex_lock(&ctx->db_lock);
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, opts, NULL);
        if (mongoc_cursor_next(cursor, &doc)) {
            if (bson_iter_init_find(&iter, doc, "_id") &&
                BSON_ITER_HOLDS_OID(&iter)) {
                bson_oid_copy(bson_iter_oid(&iter), &source_oid);
                have_source = 1;
            }
            if (bson_iter_init_find(&iter, doc, "state") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(source_state,
                        bson_iter_utf8(&iter, NULL),
                        sizeof(source_state));
            if (bson_iter_init_find(&iter, doc, "renew_granted_octets") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
                rec_granted = bson_iter_as_int64(&iter);
            if (bson_iter_init_find(&iter, doc, "renew_carried_octets") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
                rec_carried = bson_iter_as_int64(&iter);
            if (bson_iter_init_find(&iter, doc,
                        "renew_target_reserved_octets") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
                rec_reserved = bson_iter_as_int64(&iter);
            if (bson_iter_init_find(&iter, doc,
                        "renew_target_reservation_id") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(rec_target,
                        bson_iter_utf8(&iter, NULL), sizeof(rec_target));
        }
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] renew source lookup failed: %s",
                    error.message);
            have_source = -1;
        }
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);
        ogs_thread_mutex_unlock(&ctx->db_lock);

        if (have_source < 0)
            return OCS_DB_SETTLE_ERROR;
        if (have_source && !strcmp(source_state, "settled")) {
            ocs_db_balance_t balance;
            char source_token[25] = "";
            int vrc;

            bson_oid_to_string(&source_oid, source_token);
            vrc = gy_renew_replay_release(imsi, session_id, apn,
                    service_key, operation_id, usage_fingerprint,
                    source_token, rec_granted, rec_carried,
                    rec_reserved, rec_target);
            if (vrc != OGS_OK)
                return vrc;
            result->granted_octets = rec_granted;
            result->carried_octets = rec_carried;
            result->target_reserved_octets = rec_reserved;
            ogs_cpystrn(result->target_reservation_id, rec_target,
                    sizeof(result->target_reservation_id));
            result->replayed = 1;
            if (ocs_db_find_balance_by_imsi(imsi, &balance) == OGS_OK) {
                if (new_available) *new_available = balance.data_available;
                if (exhausted)
                    *exhausted = balance.data_available <= 0 ? 1 : 0;
            }
            ogs_info("[ocs] renew_reservation replay imsi=%s session=%s "
                     "granted=%ld carried=%ld reserved=%ld target=%s op=%s",
                    imsi, session_id, (long)rec_granted,
                    (long)rec_carried, (long)rec_reserved, rec_target,
                    operation_id);
            return OCS_DB_SETTLE_OK;
        }
        if (have_source && strcmp(source_state, "active") != 0) {
            ogs_error("[ocs] renew source reservation in unexpected state "
                      "%s imsi=%s session=%s op=%s",
                    source_state, imsi, session_id, operation_id);
            return OCS_DB_SETTLE_ERROR;
        }
    }

    /*
     * Protocol-5 renewal shares the session admission barrier with cleanup
     * and termination.  Installing the durable token before any source/target
     * mutation makes cleanup and termination CAS fail while the renewal is in
     * flight; if cleanup or termination already claimed the session, the CAS
     * here fails and the caller must not create a new grant.
     */
    {
        char canonical[512];
        char renew_admit_id[25];
        char owner_request_id[OCS_GY_OUTCOME_ID_LEN] = "";
        int owner_rc = -1;

        snprintf(canonical, sizeof(canonical),
                "gy.renew-admit|%s|%s|%s|%s",
                session_id, service_key,
                operation_id ? operation_id : "",
                usage_fingerprint ? usage_fingerprint : "");
        if (gy_hash_token24(canonical, renew_admit_id) != 0)
            return OCS_DB_SETTLE_ERROR;
        if (request && request->grant_number > 0)
            owner_rc = ocs_gy_request_id(imsi, session_id, 2,
                    (uint32_t)request->grant_number, owner_request_id);
        if (owner_rc == 0 && owner_request_id[0])
            owner_rc = ocs_db_session_admit_owned(session_id,
                    renew_admit_id, owner_request_id);
        else
            owner_rc = ocs_db_session_admit(session_id, renew_admit_id);
        if (owner_rc != OGS_OK) {
            ogs_warn("[ocs] renewal not admitted: session=%s service=%s "
                     "op=%s (session not active or closing)",
                    session_id, service_key,
                    operation_id ? operation_id : "");
            return OCS_DB_SETTLE_NOT_ADMITTED;
        }
        gy_renew_notify_test_point("after-renew-admit");
        ogs_cpystrn(admit_id, renew_admit_id, sizeof(admit_id));
    }

    if (have_source) {
        rc = ocs_settle_active_reservation(imsi, session_id, apn,
                NULL, &source_oid, used_octets,
                operation_id, usage_fingerprint, 0, strict_identity,
                new_available, exhausted, NULL, NULL, 0,
                request, result);
        return gy_renew_finish_admission(session_id, admit_id, rc);
    }

    rc = ocs_settle_active_reservation(imsi, session_id, apn,
            service_key, NULL, used_octets,
            operation_id, usage_fingerprint, 0, strict_identity,
            new_available, exhausted, NULL, NULL, 0,
            request, result);
    if (rc != OCS_DB_SETTLE_ALREADY_SETTLED)
        return gy_renew_finish_admission(session_id, admit_id, rc);

    {
        bson_oid_t legacy_oid;
        int matches = ocs_find_legacy_reservation(imsi, session_id, apn,
                (int64_t)rating_group, rating_group_present,
                (int64_t)service_identifier,
                service_identifier_present, &legacy_oid);

        if (matches < 0)
            return gy_renew_finish_admission(session_id, admit_id,
                    OCS_DB_SETTLE_ERROR);
        if (matches == 0)
            return gy_renew_finish_admission(session_id, admit_id, rc);
        if (matches > 1) {
            ogs_error("[ocs] ambiguous legacy reservations: "
                      "imsi=%s session=%s apn=%s rg=%u si=%u matches=%d",
                    imsi, session_id, apn, rating_group,
                    service_identifier, matches);
            return gy_renew_finish_admission(session_id, admit_id,
                    OCS_DB_SETTLE_ERROR);
        }
        ogs_warn("[ocs] renewing legacy reservation without service_key: "
                 "imsi=%s session=%s apn=%s", imsi, session_id, apn);
        rc = ocs_settle_active_reservation(imsi, session_id, apn,
                NULL, &legacy_oid, used_octets,
                operation_id, usage_fingerprint, 0, strict_identity,
                new_available, exhausted, NULL, NULL, 0,
                request, result);
        return gy_renew_finish_admission(session_id, admit_id, rc);
    }
}


/* Returns 1 when this operation already owns a protocol-5 source or target
 * renewal record, 0 otherwise, -1 on database error. Used by resumable
 * execution to resume the source settlement instead of adopting the target
 * reservation created by an interrupted renewal. */
int ocs_db_gy_renew_operation_present(const char *imsi,
        const char *session_id, const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *operation_id, const char *usage_fingerprint)
{
    ocs_context_t *ctx = ocs_self();
    ocs_gy_service_id_t service;
    char service_key[OCS_GY_SERVICE_KEY_LEN];
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    int found;

    if (!db_state.initialized || !imsi || !session_id || !apn)
        return -1;
    if (!operation_id || !operation_id[0] ||
            !usage_fingerprint || !usage_fingerprint[0])
        return 0;
    ocs_gy_service_id_set(&service, apn, rating_group,
            rating_group_present ? true : false, service_identifier,
            service_identifier_present ? true : false);
    if (ocs_gy_service_id_key(&service, service_key,
                sizeof(service_key)) != 0)
        return -1;

    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "session_id", BCON_UTF8(session_id),
            "apn", BCON_UTF8(apn),
            "service_key", BCON_UTF8(service_key),
            "settle_protocol", BCON_INT32(GY_MUTATION_PROTOCOL_RENEW),
            "settle_operation_id", BCON_UTF8(operation_id),
            "settle_usage_fingerprint", BCON_UTF8(usage_fingerprint));
    opts = BCON_NEW("limit", BCON_INT64(1),
            "projection", "{\"_id\":1}");
    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    found = 0;
    if (mongoc_cursor_next(cursor, &doc))
        found = 1;
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] renew operation lookup failed: %s", error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return found;
}

/*
 * Settle every active reservation of a session with zero usage, then leave the
 * rows closed by the caller.
 *
 * Abnormal cleanup used to release only the newest reservation (one APN) and
 * then close the remaining rows, which stranded reserved quota for every other
 * service of the session. Each reservation is addressed by its own _id, so
 * multi-service and multi-APN sessions are handled identically and historical
 * documents (no service_key) are covered too.
 *
 * Returns OGS_OK when no active reservation remains. Any settlement failure is
 * reported: closing financially significant rows without settling them would
 * hide the loss instead of recovering it.
 */
int ocs_db_settle_all_session_reservations(const char *imsi,
        const char *session_id, int *settled, int *failed)
{
    ocs_context_t *ctx = ocs_self();
    int done = 0;
    int bad = 0;
    int i;

    if (!db_state.initialized || !imsi || !session_id)
        return OGS_ERROR;
    if (settled) *settled = 0;
    if (failed) *failed = 0;

    for (i = 0; i < 128; i++) {
        bson_t *query = NULL;
        bson_t *opts = NULL;
        mongoc_cursor_t *cursor = NULL;
        const bson_t *doc = NULL;
        bson_iter_t iter;
        bson_error_t error;
        bson_oid_t oid;
        char apn[101] = "";
        int found = 0;
        int rc;

        query = BCON_NEW(
                "session_id", BCON_UTF8(session_id),
                "imsi", BCON_UTF8(imsi),
                "state", BCON_UTF8("active"));
        opts = BCON_NEW("limit", BCON_INT64(1),
                "projection", "{", "_id", BCON_INT32(1),
                    "apn", BCON_INT32(1), "}");

        ogs_thread_mutex_lock(&ctx->db_lock);
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, opts, NULL);
        if (mongoc_cursor_next(cursor, &doc)) {
            found = 1;
            if (bson_iter_init_find(&iter, doc, "_id") &&
                BSON_ITER_HOLDS_OID(&iter))
                bson_oid_copy(bson_iter_oid(&iter), &oid);
            else
                found = -1;
            if (bson_iter_init_find(&iter, doc, "apn") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(apn, bson_iter_utf8(&iter, NULL), sizeof(apn));
        }
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] settlement sweep read failed: session=%s error=%s",
                    session_id, error.message);
            found = -1;
        }
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);
        ogs_thread_mutex_unlock(&ctx->db_lock);

        if (found < 0) {
            bad++;
            break;
        }
        if (found == 0)
            break;
        if (!apn[0]) {
            ogs_error("[ocs] settlement sweep: reservation without apn "
                    "session=%s", session_id);
            bad++;
            break;
        }

        gy_alloc_hook("session-cleanup");
        rc = ocs_settle_active_reservation(imsi, session_id, apn, NULL, &oid,
                0, NULL, NULL, 0, 0, NULL, NULL, NULL, NULL, 0, NULL, NULL);
        if (rc == OCS_DB_SETTLE_ALREADY_SETTLED)
            continue;   /* raced with another settlement; re-read */
        if (rc != OCS_DB_SETTLE_OK) {
            ogs_error("[ocs] settlement sweep failed: imsi=%s session=%s "
                    "apn=%s rc=%d", imsi, session_id, apn, rc);
            bad++;
            break;
        }
        done++;
    }

    if (settled) *settled = done;
    if (failed) *failed = bad;

    if (bad)
        return OGS_ERROR;
    if (i == 128) {
        ogs_error("[ocs] settlement sweep did not converge: session=%s",
                session_id);
        return OGS_ERROR;
    }
    return OGS_OK;
}

/*
 * Settle every remaining active reservation of a session with zero usage.
 *
 * The reservation is addressed by its own _id, so historical documents and
 * documents with any service identity are handled identically. Settlement
 * returns reserved quota to availability under the durable fence/receipt
 * protocol; a failure is reported, never silently skipped, because a closed
 * reservation that was not settled would keep its quota reserved forever.
 */
int ocs_db_settle_remaining_session_reservations(const char *imsi,
        const char *session_id)
{
    ocs_context_t *ctx = ocs_self();
    int i;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !session_id) return OGS_ERROR;

    for (i = 0; i < 64; i++) {
        bson_t *query = NULL;
        bson_t *opts = NULL;
        mongoc_cursor_t *cursor = NULL;
        const bson_t *doc = NULL;
        bson_iter_t iter;
        bson_error_t error;
        bson_oid_t oid;
        char apn[101] = "";
        int found = 0;
        int rc;

        query = BCON_NEW(
                "session_id", BCON_UTF8(session_id),
                "imsi", BCON_UTF8(imsi),
                "state", BCON_UTF8("active"));
        opts = BCON_NEW(
                "limit", BCON_INT64(1),
                "sort", "{", "created_at", BCON_INT32(1), "}");

        ogs_thread_mutex_lock(&ctx->db_lock);
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, opts, NULL);
        if (mongoc_cursor_next(cursor, &doc)) {
            found = 1;
            if (bson_iter_init_find(&iter, doc, "_id") &&
                BSON_ITER_HOLDS_OID(&iter))
                bson_oid_copy(bson_iter_oid(&iter), &oid);
            else
                found = -1;
            if (bson_iter_init_find(&iter, doc, "apn") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(apn, bson_iter_utf8(&iter, NULL), sizeof(apn));
        }
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] remaining settlement read failed: %s",
                    error.message);
            found = -1;
        }
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);
        ogs_thread_mutex_unlock(&ctx->db_lock);

        if (found < 0)
            return OGS_ERROR;
        if (found == 0)
            return OGS_OK;
        if (!apn[0]) {
            ogs_error("[ocs] remaining settlement: reservation without apn "
                      "session=%s", session_id);
            return OGS_ERROR;
        }

        gy_alloc_hook("session-cleanup-remaining");
        rc = ocs_settle_active_reservation(imsi, session_id, apn, NULL, &oid,
                0, NULL, NULL, 0, 0, NULL, NULL, NULL, NULL, 0, NULL, NULL);
        if (rc == OCS_DB_SETTLE_ERROR) {
            ogs_error("[ocs] remaining settlement failed: imsi=%s "
                      "session=%s", imsi, session_id);
            return OGS_ERROR;
        }
    }

    ogs_error("[ocs] remaining settlement did not converge: imsi=%s "
              "session=%s", imsi, session_id);
    return OGS_ERROR;
}

int ocs_db_find_active_reservation_by_service(const char *session_id,
        const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        int64_t *reserved_octets, int64_t *used_octets)
{
    ocs_context_t *ctx = ocs_self();
    ocs_gy_service_id_t service;
    char service_key[OCS_GY_SERVICE_KEY_LEN];
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !apn) return OGS_ERROR;

    ocs_gy_service_id_set(&service, apn, rating_group,
            rating_group_present ? true : false, service_identifier,
            service_identifier_present ? true : false);
    if (ocs_gy_service_id_key(&service, service_key,
                sizeof(service_key)) != 0)
        return OGS_ERROR;

    if (reserved_octets) *reserved_octets = 0;
    if (used_octets) *used_octets = 0;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "service_key", BCON_UTF8(service_key),
            "state", BCON_UTF8("active"));
    opts = BCON_NEW(
            "limit", BCON_INT64(1),
            "sort", "{", "created_at", BCON_INT32(-1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_NUMBER(&iter) && reserved_octets)
            *reserved_octets = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "used_octets") &&
            BSON_ITER_HOLDS_NUMBER(&iter) && used_octets)
            *used_octets = bson_iter_as_int64(&iter);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] service reservation read failed: %s",
                error.message);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return found ? OGS_OK : OGS_ERROR;
}

int ocs_db_active_reservation_granted_by(const char *session_id,
        const char *apn,
        uint32_t rating_group, int rating_group_present,
        uint32_t service_identifier, int service_identifier_present,
        const char *grant_cc_request_type, int grant_cc_request_number,
        int64_t *reserved_octets, int *is_this_grant)
{
    ocs_context_t *ctx = ocs_self();
    ocs_gy_service_id_t service;
    char service_key[OCS_GY_SERVICE_KEY_LEN];
    char stored_type[24] = "";
    int stored_number = -1;
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !apn || !grant_cc_request_type) return OGS_ERROR;

    if (reserved_octets) *reserved_octets = 0;
    if (is_this_grant) *is_this_grant = 0;

    ocs_gy_service_id_set(&service, apn, rating_group,
            rating_group_present ? true : false, service_identifier,
            service_identifier_present ? true : false);
    if (ocs_gy_service_id_key(&service, service_key,
                sizeof(service_key)) != 0)
        return OGS_ERROR;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "service_key", BCON_UTF8(service_key),
            "state", BCON_UTF8("active"));
    opts = BCON_NEW(
            "limit", BCON_INT64(1),
            "sort", "{", "created_at", BCON_INT32(-1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_NUMBER(&iter) && reserved_octets)
            *reserved_octets = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "grant_cc_request_type") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(stored_type, bson_iter_utf8(&iter, NULL),
                    sizeof(stored_type));
        if (bson_iter_init_find(&iter, doc, "grant_cc_request_number") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            stored_number = (int)bson_iter_as_int64(&iter);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] grant identity read failed: %s", error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (found < 0)
        return OGS_ERROR;
    if (is_this_grant && found == 1)
        *is_this_grant = (stored_number == grant_cc_request_number &&
                strcmp(stored_type, grant_cc_request_type) == 0);
    return OGS_OK;
}

/*
 * Legacy replay guard: report whether a usage record already exists for a
 * request identity that has no whole-request outcome.
 */
int ocs_db_gy_request_usage_exists(const char *session_id,
        uint32_t cc_request_type, uint32_t cc_request_number)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    const char *type_str;
    int found = 0;

    if (!db_state.initialized || !session_id)
        return -1;

    type_str = (cc_request_type == 3) ? "TERMINATION" : "UPDATE";
    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32((int32_t)cc_request_number));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc))
        found = 1;
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] request usage lookup failed: %s", error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    return found;
}

/*
 * Read the active reservation identities of one session.
 *
 * A session-level request names no service, so the only safe attribution is a
 * session that holds exactly one active reservation: that reservation's own
 * recorded identity is returned and used for settlement. Presence flags are
 * read from the document; documents written before they existed report an
 * identifier only when the stored value is non-zero.
 */
int ocs_db_session_active_reservation_identity(const char *session_id,
        int *count, uint32_t *rating_group, int *rating_group_present,
        uint32_t *service_identifier, int *service_identifier_present,
        char *apn, size_t apn_len)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int found = 0;

    if (!db_state.initialized || !session_id || !count)
        return OGS_ERROR;

    *count = 0;
    if (rating_group)
        *rating_group = 0;
    if (rating_group_present)
        *rating_group_present = 0;
    if (service_identifier)
        *service_identifier = 0;
    if (service_identifier_present)
        *service_identifier_present = 0;
    if (apn && apn_len)
        apn[0] = '\0';

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        int64_t rg = 0;
        int64_t si = 0;
        int rg_present = 0;
        int si_present = 0;

        found++;
        if (found > 1)
            continue;   /* only the single-match case is attributable */

        if (bson_iter_init_find(&iter, doc, "rating_group") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            rg = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "service_identifier") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            si = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "rating_group_present") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            rg_present = bson_iter_bool(&iter) ? 1 : 0;
        else
            rg_present = rg != 0;
        if (bson_iter_init_find(&iter, doc, "service_identifier_present") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            si_present = bson_iter_bool(&iter) ? 1 : 0;
        else
            si_present = si != 0;

        if (apn && apn_len && bson_iter_init_find(&iter, doc, "apn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(apn, bson_iter_utf8(&iter, NULL), apn_len);

        if (rating_group)
            *rating_group = (uint32_t)rg;
        if (rating_group_present)
            *rating_group_present = rg_present;
        if (service_identifier)
            *service_identifier = (uint32_t)si;
        if (service_identifier_present)
            *service_identifier_present = si_present;
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] session reservation identity read failed: %s",
                error.message);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    *count = found;
    return OGS_OK;
}

/*
 * Get the active reservation for a session + apn.
 */
int ocs_db_get_active_reservation(const char *session_id, const char *apn,
        int64_t *reserved_octets, int64_t *used_octets)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !apn) return OGS_ERROR;
    if (reserved_octets) *reserved_octets = 0;
    if (used_octets) *used_octets = 0;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "apn", BCON_UTF8(apn),
            "state", BCON_UTF8("active"));
    opts = BCON_NEW(
            "limit", BCON_INT64(1),
            "sort", "{", "created_at", BCON_INT32(-1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_INT64(&iter)) {
            if (reserved_octets) *reserved_octets = bson_iter_int64(&iter);
        }
        if (bson_iter_init_find(&iter, doc, "used_octets") &&
            BSON_ITER_HOLDS_INT64(&iter)) {
            if (used_octets) *used_octets = bson_iter_int64(&iter);
        }
        found = 1;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}


/*
 * Settle the active reservation for a session + apn.
 * Calculates actual debit, updates balance, marks reservation as settled.
 */
/*
 * Is a settlement/release token currently recorded on the subscriber balance?
 */
static int balance_token_present(const char *imsi, const char *token,
        bool *present)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_collection_t *coll =
            (mongoc_collection_t *)db_state.collection.balance;
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;

    *present = false;

    /* Caller holds ctx->db_lock (settlement runs under it end to end). */
    (void)ctx;
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(coll, query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc) &&
        bson_iter_init_find(&iter, doc, "settle_tokens") &&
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
                !strcmp(bson_iter_utf8(&elem, NULL), token))
                *present = true;
        }
        bson_destroy(&array);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        return OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return OGS_OK;
}

/*
 * Gy durable mutation fence.
 *
 * The financial mutation identity is the reservation _id. Each reservation
 * receives a fence number drawn from the balance-local monotonic counter
 * mutation_seq; the number is installed together with the reservation claim,
 * recorded in the plan, and required exactly at the atomic delta. Numbers are
 * issued monotonically per balance and are never reused, so a fence recorded
 * by a worker that later resumes cannot match after any newer claim --
 * including after the applied receipt and the fence entry are retired.
 *
 * gy_receipts.<resv> is the durable applied evidence. It is written in the
 * same single-document update as the delta and retired only after the
 * reservation is terminal. Both maps hold one entry per reservation that is
 * in flight or whose finalisation crashed, so their size is bounded by
 * concurrent sessions plus the recovery backlog. The claim path refuses to
 * add an entry beyond GY_LEDGER_LIMIT and fails closed instead of evicting
 * evidence.
 */
#define GY_FENCE_FIELD        "gy_fence"
#define GY_RECEIPT_FIELD      "gy_receipts"
#define GY_RECEIPT_LIMIT      1024
#define GY_FENCE_LIMIT        65536
/*
 * Effective admission capacity. A claim is the only way a receipt can appear
 * and receipts are a subset of fence entries, so reserving the receipt capacity
 * at admission guarantees an admitted operation can always persist its receipt.
 * GY_FENCE_LIMIT remains the hard document ceiling.
 */
#define GY_ADMISSION_LIMIT    GY_RECEIPT_LIMIT
#define GY_MUTATION_PROTOCOL  3
#define GY_MUTATION_PROTOCOL_HOLD 4

static int gy_count_ledger_keys(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    bson_iter_t sub;
    const uint8_t *buf = NULL;
    uint32_t len = 0;
    bson_t nested;
    int count = 0;

    if (!bson_iter_init_find(&iter, doc, field) ||
        !BSON_ITER_HOLDS_DOCUMENT(&iter))
        return 0;

    bson_iter_document(&iter, &len, &buf);
    bson_init_static(&nested, buf, len);
    if (bson_iter_init(&sub, &nested)) {
        while (bson_iter_next(&sub))
            count++;
    }
    bson_destroy(&nested);
    return count;
}

/* Diagnostic counts of the durable ledger maps (never used for admission). */
static int gy_ledger_counts(const char *imsi, int *fences, int *receipts)
{
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    int found = 0;

    if (fences)
        *fences = -1;
    if (receipts)
        *receipts = -1;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (fences)
            *fences = gy_count_ledger_keys(doc, GY_FENCE_FIELD);
        if (receipts)
            *receipts = gy_count_ledger_keys(doc, GY_RECEIPT_FIELD);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] ledger count read failed imsi=%s error=%s",
                imsi, error.message);
        found = 0;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return found ? OGS_OK : OGS_ERROR;
}

/* Read gy_fence.<resv> and gy_receipts.<resv>. Lock must be held. */
static int balance_read_ledger_locked(const char *imsi, const char *resv_hex,
        int64_t *fence, bool *fence_present,
        char *receipt_token, size_t receipt_len, bool *receipt_present)
{
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int found = 0;

    if (fence)
        *fence = 0;
    if (fence_present)
        *fence_present = false;
    if (receipt_token && receipt_len)
        receipt_token[0] = '\0';
    if (receipt_present)
        *receipt_present = false;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (bson_iter_init_find(&iter, doc, GY_FENCE_FIELD) &&
            BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            const uint8_t *buf = NULL;
            uint32_t len = 0;
            bson_t nested;

            bson_iter_document(&iter, &len, &buf);
            bson_init_static(&nested, buf, len);
            if (bson_iter_init_find(&iter, &nested, resv_hex) &&
                BSON_ITER_HOLDS_NUMBER(&iter)) {
                if (fence)
                    *fence = bson_iter_as_int64(&iter);
                if (fence_present)
                    *fence_present = true;
            }
            bson_destroy(&nested);
        }
        if (receipt_present &&
            bson_iter_init_find(&iter, doc, GY_RECEIPT_FIELD) &&
            BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            const uint8_t *buf = NULL;
            uint32_t len = 0;
            bson_t nested;

            bson_iter_document(&iter, &len, &buf);
            bson_init_static(&nested, buf, len);
            if (bson_iter_init_find(&iter, &nested, resv_hex) &&
                BSON_ITER_HOLDS_DOCUMENT(&iter)) {
                const uint8_t *rbuf = NULL;
                uint32_t rlen = 0;
                bson_t receipt;

                if (receipt_present)
                    *receipt_present = true;
                bson_iter_document(&iter, &rlen, &rbuf);
                bson_init_static(&receipt, rbuf, rlen);
                if (receipt_token && receipt_len &&
                    bson_iter_init_find(&iter, &receipt, "token") &&
                    BSON_ITER_HOLDS_UTF8(&iter))
                    ogs_cpystrn(receipt_token,
                            bson_iter_utf8(&iter, NULL), receipt_len);
                bson_destroy(&receipt);
            }
            bson_destroy(&nested);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] balance ledger read failed imsi=%s error=%s",
                imsi, error.message);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        return OGS_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return found ? OGS_OK : OGS_ERROR;
}

/* Issue the next fence number. Monotonic, never reused. Lock must be held. */
static int balance_next_fence_locked(const char *imsi, int64_t *fence)
{
    bson_t *query = BCON_NEW("imsi", BCON_UTF8(imsi));
    bson_t *update = BCON_NEW("$inc", "{", "mutation_seq", BCON_INT64(1), "}");
    mongoc_find_and_modify_opts_t *opts =
            mongoc_find_and_modify_opts_new();
    bson_t reply;
    bson_iter_t iter;
    bson_error_t error;
    int rc = OGS_ERROR;

    bson_init(&reply);
    if (!mongoc_find_and_modify_opts_set_update(opts, update) ||
        !mongoc_find_and_modify_opts_set_flags(opts,
            MONGOC_FIND_AND_MODIFY_RETURN_NEW)) {
        ogs_error("[ocs] fence issue: cannot build update options");
        goto done;
    }
    if (!mongoc_collection_find_and_modify_with_opts(
                (mongoc_collection_t *)db_state.collection.balance,
                query, opts, &reply, &error)) {
        ogs_error("[ocs] fence issue failed imsi=%s error=%s",
                imsi, error.message);
        goto done;
    }
    if (bson_iter_init_find(&iter, &reply, "value") &&
        BSON_ITER_HOLDS_DOCUMENT(&iter)) {
        const uint8_t *buf = NULL;
        uint32_t len = 0;
        bson_t value;

        bson_iter_document(&iter, &len, &buf);
        bson_init_static(&value, buf, len);
        if (bson_iter_init_find(&iter, &value, "mutation_seq") &&
            BSON_ITER_HOLDS_NUMBER(&iter)) {
            *fence = bson_iter_as_int64(&iter);
            rc = OGS_OK;
        }
        bson_destroy(&value);
    }
    if (rc != OGS_OK)
        ogs_error("[ocs] fence issue returned no sequence imsi=%s", imsi);

done:
    mongoc_find_and_modify_opts_destroy(opts);
    bson_destroy(&reply);
    bson_destroy(query);
    bson_destroy(update);
    return rc;
}

/*
 * Install (or re-use) the reservation claim and return its fence.
 *
 * installed=1 means this call pushed the token and assigned the fence;
 * installed=0 means another claim (possibly our own from a crashed attempt)
 * already owns the token and its fence was adopted. A claim is never installed
 * while an applied receipt exists, so a finished mutation cannot be re-armed.
 */
static int gy_archive_exists_locked(const char *imsi, const char *token);
static int gy_retire_locked(const char *imsi, const char *token);
static int gy_retire_backlog_locked(const char *imsi, int max_retire);

static int balance_claim_token_locked(const char *imsi, const char *token,
        int64_t *fence, int *installed)
{
    bson_t *query = NULL;
    bson_t *update = NULL;
    char fence_path[160];
    char receipt_path[160];
    bson_error_t error;
    int attempt;
    int64_t seq = 0;
    bool fence_present = false;
    bool receipt_present = false;

    *installed = 0;
    *fence = 0;

    for (attempt = 0; attempt < 8; attempt++) {
        if (balance_read_ledger_locked(imsi, token, fence, &fence_present,
                    NULL, 0, &receipt_present) != OGS_OK)
            return OGS_ERROR;

        if (receipt_present) {
            /* Applied already: recovery, not a new claim. */
            return OCS_DB_SETTLE_ALREADY_SETTLED;
        }
        if (fence_present) {
            /* Someone (possibly a crashed attempt of ours) holds the claim. */
            *installed = 0;
            /* A terminal operation must not keep adopted hot state either. */
            if (gy_retire_locked(imsi, token) > 0)
                return OCS_DB_SETTLE_ALREADY_SETTLED;
            return OGS_OK;
        }

        /*
         * A retired operation keeps its exact identity in the archive. It is
         * historical evidence, not a new operation: admitting it again would
         * resurrect hot state for a mutation that already reached its terminal
         * state, so the request is answered as already applied.
         */
        {
            int archived = gy_archive_exists_locked(imsi, token);

            if (archived < 0)
                return OGS_ERROR;
            if (archived > 0) {
                ogs_info("[ocs] claim for retired operation imsi=%s token=%s",
                        imsi, token);
                return OCS_DB_SETTLE_ALREADY_SETTLED;
            }
        }

        /*
         * Atomic admission.
         *
         * Capacity is evaluated against the authoritative ledger maps inside
         * the same conditional update that installs the fence entry, so the
         * capacity check and the acquisition share one linearization point.
         * The maps are the counter: no separate field can drift from them, no
         * eviction is possible, and an interrupted attempt leaves at most an
         * unused monotonic sequence number.
         *
         * Outstanding entries exist only for in-flight and crashed
         * reservations; refusing to grow further is fail-closed backpressure,
         * never eviction. Recovery of an existing claim never admits anything
         * new (the fence is adopted above), so exhaustion cannot block it.
         */
        if (balance_next_fence_locked(imsi, &seq) != OGS_OK)
            return OGS_ERROR;

        snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s", token);
        snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s",
                token);

        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                fence_path, "{", "$exists", BCON_BOOL(false), "}",
                receipt_path, "{", "$exists", BCON_BOOL(false), "}",
                "$expr", "{", "$and", "[",
                    "{", "$lt", "[",
                        "{", "$size", "{", "$objectToArray", "{",
                            "$ifNull", "[", "$" GY_FENCE_FIELD,
                                "{", "}", "]",
                        "}", "}", "}",
                        BCON_INT64(GY_ADMISSION_LIMIT),
                    "]", "}",
                    "{", "$lt", "[",
                        "{", "$size", "{", "$objectToArray", "{",
                            "$ifNull", "[", "$" GY_RECEIPT_FIELD,
                                "{", "}", "]",
                        "}", "}", "}",
                        BCON_INT64(GY_RECEIPT_LIMIT),
                    "]", "}",
                "]", "}");
        update = BCON_NEW(
                "$addToSet", "{", "settle_tokens", BCON_UTF8(token), "}",
                "$set", "{", fence_path, BCON_INT64(seq), "}");

        {
            int matched = ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.balance,
                    query, update, &error);

            bson_destroy(query);
            bson_destroy(update);
            if (matched < 0) {
                ogs_error("[ocs] fence claim failed imsi=%s token=%s "
                          "error=%s", imsi, token, error.message);
                return OGS_ERROR;
            }
            if (matched == 1) {
                *fence = seq;
                *installed = 1;
                /*
                 * Close the claim/retirement race. Another worker may have
                 * retired this operation after the archive lookup above; the
                 * reservation is then terminal and an installed fence must
                 * not outlive it. Retirement is idempotent and financial-
                 * neutral, and the caller still learns the operation is
                 * already applied.
                 */
                if (gy_retire_locked(imsi, token) > 0) {
                    *installed = 0;
                    return OCS_DB_SETTLE_ALREADY_SETTLED;
                }
                return OGS_OK;
            }
        }

        /*
         * The conditional update matched nothing: another claimant installed
         * the fence first, an applied receipt exists, or the ledger is full.
         * A fresh read decides; when neither entry exists the capacity check
         * is what rejected us.
         */
        if (balance_read_ledger_locked(imsi, token, fence, &fence_present,
                    NULL, 0, &receipt_present) != OGS_OK)
            return OGS_ERROR;
        if (receipt_present)
            return OCS_DB_SETTLE_ALREADY_SETTLED;
        if (fence_present) {
            *installed = 0;
            return OGS_OK;
        }
        /*
         * Capacity pressure. A full hot state is often made of terminal
         * operations whose retirement crashed, so compact before refusing:
         * retiring them frees the slots their receipts reserved without
         * touching unresolved evidence.
         */
        {
            int retired = gy_retire_backlog_locked(imsi, 16);

            if (retired > 0) {
                ogs_warn("[ocs] retiring %d completed operations freed fence "
                         "capacity imsi=%s", retired, imsi);
                continue;
            }
        }
        {
            int fences = -1;
            int receipts = -1;

            (void)gy_ledger_counts(imsi, &fences, &receipts);
            ogs_error("[ocs] fence ledger full imsi=%s fences=%d receipts=%d "
                      "admission_limit=%d receipt_limit=%d, refusing claim",
                    imsi, fences, receipts, GY_ADMISSION_LIMIT,
                    GY_RECEIPT_LIMIT);
        }
        return OCS_DB_SETTLE_ERROR;
    }

    ogs_error("[ocs] fence claim did not converge imsi=%s token=%s",
            imsi, token);
    return OCS_DB_SETTLE_ERROR;
}

/* ------------------------------------------------------------------ */
/* Durable operation retirement (hot fence -> lossless archive)        */
/* ------------------------------------------------------------------ */

/* 1 when a retired operation is archived for this identity. Lock held. */
static int gy_archive_exists_locked(const char *imsi, const char *token)
{
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_error_t error;
    int found = 0;

    query = BCON_NEW("_id", BCON_UTF8(token), "imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.archive,
            query, NULL, NULL);
    if (mongoc_cursor_next(cursor, &doc))
        found = 1;
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] archive lookup failed imsi=%s token=%s error=%s",
                imsi, token, error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return found;
}

/*
 * Retire one terminal operation's hot fence entry into the archive.
 *
 * Returns 1 when the operation is retired (or was already retired), 0 when it
 * is not eligible (still active, or its applied receipt still exists) and -1
 * on a read failure. The archive document is written before the fence entry is
 * removed, so a crash between the two steps leaves a resumable state: the
 * fence is still there and the next retirement attempt is idempotent.
 *
 * Removing the fence cannot re-arm the operation: every financial application
 * requires the reservation to still be "active", and retirement is only
 * allowed once the reservation is terminal (irreversibly). The archive is the
 * permanent idempotency evidence consulted by admission.
 */
static int gy_retire_locked(const char *imsi, const char *token)
{
    bson_t *query = NULL;
    bson_t *opts = NULL;
    bson_t *update = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    bson_oid_t oid;
    char fence_path[160];
    char receipt_path[160];
    char state[24] = "";
    char settle_state[24] = "";
    char release_state[24] = "";
    char session_id[256] = "";
    char apn[101] = "";
    char service_key[161] = "";
    char timestamp[32];
    int64_t fence = 0;
    int64_t debit = 0;
    int64_t released = 0;
    int64_t used = 0;
    int fence_present = 0;
    int receipt_present = 0;
    int archived = 0;

    if (!bson_oid_is_valid((const char *)token, (uint32_t)strlen(token)))
        return -1;
    bson_oid_init_from_string(&oid, token);

    query = BCON_NEW("_id", BCON_OID(&oid));
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    if (!mongoc_cursor_next(cursor, &doc)) {
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);
        return 0;   /* unknown operation: retain, never guess */
    }
    if (bson_iter_init_find(&iter, doc, "state") && BSON_ITER_HOLDS_UTF8(&iter))
        ogs_cpystrn(state, bson_iter_utf8(&iter, NULL), sizeof(state));
    if (bson_iter_init_find(&iter, doc, "settle_state") &&
        BSON_ITER_HOLDS_UTF8(&iter))
        ogs_cpystrn(settle_state, bson_iter_utf8(&iter, NULL),
                sizeof(settle_state));
    if (bson_iter_init_find(&iter, doc, "release_state") &&
        BSON_ITER_HOLDS_UTF8(&iter))
        ogs_cpystrn(release_state, bson_iter_utf8(&iter, NULL),
                sizeof(release_state));
    if (bson_iter_init_find(&iter, doc, "session_id") &&
        BSON_ITER_HOLDS_UTF8(&iter))
        ogs_cpystrn(session_id, bson_iter_utf8(&iter, NULL),
                sizeof(session_id));
    if (bson_iter_init_find(&iter, doc, "apn") && BSON_ITER_HOLDS_UTF8(&iter))
        ogs_cpystrn(apn, bson_iter_utf8(&iter, NULL), sizeof(apn));
    if (bson_iter_init_find(&iter, doc, "service_key") &&
        BSON_ITER_HOLDS_UTF8(&iter))
        ogs_cpystrn(service_key, bson_iter_utf8(&iter, NULL),
                sizeof(service_key));
    if (bson_iter_init_find(&iter, doc, "used_octets") &&
        BSON_ITER_HOLDS_NUMBER(&iter))
        used = bson_iter_as_int64(&iter);
    if (bson_iter_init_find(&iter, doc, "settle_debit") &&
        BSON_ITER_HOLDS_NUMBER(&iter))
        debit = bson_iter_as_int64(&iter);
    if (bson_iter_init_find(&iter, doc, "settled_used_octets") &&
        BSON_ITER_HOLDS_NUMBER(&iter))
        debit = bson_iter_as_int64(&iter);
    if (bson_iter_init_find(&iter, doc, "released_octets") &&
        BSON_ITER_HOLDS_NUMBER(&iter))
        released = bson_iter_as_int64(&iter);
    if (bson_iter_init_find(&iter, doc, "settle_fence") &&
        BSON_ITER_HOLDS_NUMBER(&iter))
        fence = bson_iter_as_int64(&iter);
    else if (bson_iter_init_find(&iter, doc, "release_fence") &&
             BSON_ITER_HOLDS_NUMBER(&iter))
        fence = bson_iter_as_int64(&iter);
    if (mongoc_cursor_error(cursor, &error)) {
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);
        ogs_error("[ocs] retirement reservation read failed: %s",
                error.message);
        return -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    /* Only a terminal operation may leave the hot state. */
    if (strcmp(state, "settled") != 0 && strcmp(state, "released") != 0 &&
        strcmp(state, "closed") != 0)
        return 0;
    if (strcmp(state, "settled") == 0 && strcmp(settle_state, "settled") != 0 &&
        settle_state[0])
        return 0;
    if (strcmp(state, "released") == 0 &&
        strcmp(release_state, "released") != 0 && release_state[0])
        return 0;

    {
        bool fp = false;
        bool rp = false;

        if (balance_read_ledger_locked(imsi, token, NULL, &fp, NULL, 0,
                    &rp) != OGS_OK)
            return -1;
        fence_present = fp ? 1 : 0;
        receipt_present = rp ? 1 : 0;
    }

    /* An applied receipt still in the ledger means the finalisation is not
     * durable yet; the fence must stay until the receipt is retired. */
    if (receipt_present)
        return 0;

    snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s", token);
    snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s", token);

    if (!fence_present)
        return 0;   /* nothing left in hot state: no capacity was freed */

    /* Lossless historical evidence first. */
    get_iso8601(timestamp, sizeof(timestamp));
    query = BCON_NEW("_id", BCON_UTF8(token), "imsi", BCON_UTF8(imsi));
    update = BCON_NEW(
            "$setOnInsert", "{",
                "operation_id", BCON_UTF8(token),
                "reservation_id", BCON_UTF8(token),
                "session_id", BCON_UTF8(session_id),
                "apn", BCON_UTF8(apn),
                "service_key", BCON_UTF8(service_key),
                "kind", BCON_UTF8(strcmp(state, "released") == 0 ?
                        "release" : "settle"),
                "fence", BCON_INT64(fence),
                "terminal_state", BCON_UTF8(state),
                "used_octets", BCON_INT64(used),
                "debit_octets", BCON_INT64(debit),
                "released_octets", BCON_INT64(released),
                "protocol", BCON_INT32(GY_MUTATION_PROTOCOL),
                "archived_at", BCON_UTF8(timestamp),
            "}",
            "$set", "{", "last_retire_attempt_at", BCON_UTF8(timestamp), "}");

    {
        bson_t reply;
        bson_error_t aerror;

        bson_init(&reply);
        if (!mongoc_collection_update(
                    (mongoc_collection_t *)db_state.collection.archive,
                    MONGOC_UPDATE_UPSERT, query, update, NULL, &aerror)) {
            ogs_error("[ocs] archive write failed imsi=%s token=%s error=%s",
                    imsi, token, aerror.message);
            bson_destroy(&reply);
            bson_destroy(query);
            bson_destroy(update);
            return -1;
        }
        bson_destroy(&reply);
    }
    bson_destroy(query);
    bson_destroy(update);
    archived = 1;
    gy_alloc_hook("after-archive");

    /* Then remove the hot entry, requiring no receipt appeared meanwhile. */
    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            fence_path, "{", "$exists", BCON_BOOL(true), "}",
            receipt_path, "{", "$exists", BCON_BOOL(false), "}");
    update = BCON_NEW("$unset", "{", fence_path, "", "}");
    {
        int matched = ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.balance,
                query, update, &error);

        bson_destroy(query);
        bson_destroy(update);
        if (matched < 0) {
            ogs_error("[ocs] fence retirement failed imsi=%s token=%s "
                      "error=%s", imsi, token, error.message);
            return -1;
        }
        if (matched == 0) {
            /* A receipt reappeared or another worker retired it; the archive
             * is already durable, so either outcome is final. */
            ogs_warn("[ocs] fence retirement raced imsi=%s token=%s "
                     "archived=%d", imsi, token, archived);
        }
    }

    ogs_info("[ocs] operation retired imsi=%s token=%s state=%s fence=%ld "
             "debit=%ld released=%ld", imsi, token, state, (long)fence,
            (long)debit, (long)released);
    (void)token;
    return 1;
}

/*
 * Retire eligible terminal fences of one balance (capacity backpressure path).
 *
 * Candidates are found through the authoritative terminal reservation
 * documents, not through map key order: a crashed retirement can leave a fence
 * anywhere in the map, and unresolved claims (no terminal reservation) are
 * never candidates.
 */
static int gy_retire_backlog_locked(const char *imsi, int max_retire)
{
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char tokens[64][25];
    int n = 0;
    int retired = 0;
    int i;

    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "state", "{", "$in", "[", BCON_UTF8("settled"),
                BCON_UTF8("released"), BCON_UTF8("closed"), "]", "}");
    opts = BCON_NEW("limit", BCON_INT64(64));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    while (mongoc_cursor_next(cursor, &doc) && n < 64) {
        if (bson_iter_init_find(&iter, doc, "_id") &&
            BSON_ITER_HOLDS_OID(&iter)) {
            bson_oid_to_string(bson_iter_oid(&iter), tokens[n]);
            n++;
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] retire backlog read failed imsi=%s error=%s",
                imsi, error.message);
        n = 0;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    for (i = 0; i < n && retired < max_retire; i++) {
        int rc = gy_retire_locked(imsi, tokens[i]);

        if (rc > 0)
            retired++;
    }
    return retired;
}

/*
 * Fence admission primitive.
 *
 * The entry point used by qualification to drive the same admission path as
 * settlement and release. OGS_OK means the claim is installed (installed=1)
 * or adopted (installed=0); OCS_DB_SETTLE_ALREADY_SETTLED means an applied
 * receipt already owns the mutation; OGS_ERROR means admission was refused or
 * failed and the ledger was not modified.
 */
int ocs_db_gy_fence_admit(const char *imsi, const char *token,
        int64_t *fence, int *installed)
{
    ocs_context_t *ctx = ocs_self();
    int rc;

    if (!db_state.initialized || !imsi || !token || !fence || !installed)
        return OGS_ERROR;

    ogs_thread_mutex_lock(&ctx->db_lock);
    rc = balance_claim_token_locked(imsi, token, fence, installed);
    ogs_thread_mutex_unlock(&ctx->db_lock);
    return rc;
}

static ocs_db_test_hook_t db_test_hook = NULL;

static void gy_renew_notify_test_point(const char *point)
{
    if (db_test_hook)
        db_test_hook(point);
}

void ocs_db_set_test_hook(ocs_db_test_hook_t hook)
{
    db_test_hook = hook;
}

/* Allocation test points are installed only through the C API above. */
static void gy_alloc_hook(const char *point)
{
    if (db_test_hook)
        db_test_hook(point);
}

void ocs_db_test_point(const char *point)
{
    gy_alloc_hook(point);
}

static int gy_hash_token24(const char *canonical, char out[25])
{
    ogs_sha256_ctx ctx;
    uint8_t digest[OGS_SHA256_DIGEST_SIZE];
    int i;

    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)canonical,
            (uint32_t)strlen(canonical));
    ogs_sha256_final(&ctx, digest);
    for (i = 0; i < 12; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[24] = '\0';
    return 0;
}


static void gy_renew_admission_id(const char *session_id,
        const char *service_key, const char *operation_id,
        const char *usage_fingerprint, char out[25])
{
    char canonical[512];

    snprintf(canonical, sizeof(canonical),
            "gy.renew-admit|%s|%s|%s|%s",
            session_id ? session_id : "",
            service_key ? service_key : "",
            operation_id ? operation_id : "",
            usage_fingerprint ? usage_fingerprint : "");
    (void)gy_hash_token24(canonical, out);
}

/*
 * Release only the exact renewal admission owned by an already durable
 * protocol-5 source settlement.
 *
 * The replay of a settled renewal source must not simply return its stored
 * answer: if the process died after the source archive was written but before
 * the renewal admission was released, that token would keep blocking CCR-T
 * (and cleanup).  Release is allowed only after re-reading the exact durable
 * source/target/outcome/receipt evidence and completing any pending receipt or
 * fence retirement; any mismatch leaves the token and session untouched.
 */
static int gy_renew_replay_release(const char *imsi, const char *session_id,
        const char *apn, const char *service_key,
        const char *operation_id, const char *usage_fingerprint,
        const char *source_token, int64_t rec_granted, int64_t rec_carried,
        int64_t rec_reserved, const char *rec_target)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    bson_t *update = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    bson_oid_t source_oid;
    bson_oid_t target_oid;
    char source_op[65] = "";
    char source_fp[65] = "";
    char source_target[25] = "";
    char source_state[24] = "";
    char source_settle_state[24] = "";
    char target_state[24] = "";
    int64_t source_granted = 0, source_carried = 0, source_reserved = 0;
    int found = 0;
    int have_target = 0;
    int outcome_ok = 0;
    int have_balance = 0;
    int receipt_ok = 0;
    bool receipt_present = false;
    char receipt_token[64] = "";
    char receipt_path[160];
    char fence_path[160];
    char receipt_token_path[192];
    char admit_id[25];
    int64_t used = 0, reserved = 0, available = 0, total = 0;
    int matched;
    int rc;

    if (!imsi || !session_id || !apn || !service_key || !operation_id ||
            !operation_id[0] || !usage_fingerprint ||
            !usage_fingerprint[0] || !source_token ||
            strlen(source_token) != 24 ||
            !bson_oid_is_valid(source_token, 24))
        return OCS_DB_SETTLE_CONFLICT;
    bson_oid_init_from_string(&source_oid, source_token);
    snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s",
            source_token);
    snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s",
            source_token);

    ogs_thread_mutex_lock(&ctx->db_lock);

    /* 1. Exact settled source evidence. */
    query = BCON_NEW(
            "_id", BCON_OID(&source_oid),
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "apn", BCON_UTF8(apn),
            "service_key", BCON_UTF8(service_key),
            "settle_protocol", BCON_INT32(GY_MUTATION_PROTOCOL_RENEW),
            "settle_operation_id", BCON_UTF8(operation_id),
            "settle_usage_fingerprint", BCON_UTF8(usage_fingerprint));
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (bson_iter_init_find(&iter, doc, "state") &&
                BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(source_state, bson_iter_utf8(&iter, NULL),
                    sizeof(source_state));
        if (bson_iter_init_find(&iter, doc, "settle_state") &&
                BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(source_settle_state, bson_iter_utf8(&iter, NULL),
                    sizeof(source_settle_state));
        if (bson_iter_init_find(&iter, doc, "settle_operation_id") &&
                BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(source_op, bson_iter_utf8(&iter, NULL),
                    sizeof(source_op));
        if (bson_iter_init_find(&iter, doc, "settle_usage_fingerprint") &&
                BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(source_fp, bson_iter_utf8(&iter, NULL),
                    sizeof(source_fp));
        if (bson_iter_init_find(&iter, doc, "renew_granted_octets") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
            source_granted = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "renew_carried_octets") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
            source_carried = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "renew_target_reserved_octets") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
            source_reserved = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "renew_target_reservation_id") &&
                BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(source_target, bson_iter_utf8(&iter, NULL),
                    sizeof(source_target));
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] renew replay source read failed: %s",
                error.message);
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done_locked;
    }
    mongoc_cursor_destroy(cursor);
    cursor = NULL;
    bson_destroy(query);
    query = NULL;
    bson_destroy(opts);
    opts = NULL;

    if (!found || strcmp(source_state, "settled") != 0 ||
            strcmp(source_settle_state, "settled") != 0 ||
            strcmp(source_op, operation_id) != 0 ||
            strcmp(source_fp, usage_fingerprint) != 0 ||
            source_granted != rec_granted ||
            source_carried != rec_carried ||
            source_reserved != rec_reserved ||
            strcmp(source_target, rec_target ? rec_target : "") != 0) {
        ogs_warn("[ocs] renew replay evidence mismatch source=%s session=%s "
                 "op=%s", source_token, session_id, operation_id);
        rc = OCS_DB_SETTLE_CONFLICT;
        goto done_locked;
    }

    /* 2. Correct durable renewal target, when the renewal reserved quota. */
    if (rec_reserved > 0) {
        if (!rec_target || strlen(rec_target) != 24 ||
                !bson_oid_is_valid(rec_target, 24)) {
            rc = OCS_DB_SETTLE_CONFLICT;
            goto done_locked;
        }
        bson_oid_init_from_string(&target_oid, rec_target);
        query = BCON_NEW(
                "_id", BCON_OID(&target_oid),
                "session_id", BCON_UTF8(session_id),
                "imsi", BCON_UTF8(imsi),
                "apn", BCON_UTF8(apn),
                "service_key", BCON_UTF8(service_key),
                "renew_source_reservation_id", BCON_UTF8(source_token),
                "renew_operation_id", BCON_UTF8(operation_id),
                "renew_usage_fingerprint", BCON_UTF8(usage_fingerprint),
                "reserved_octets", BCON_INT64(rec_reserved),
                "granted_octets", BCON_INT64(rec_granted),
                "carried_octets", BCON_INT64(rec_carried));
        opts = BCON_NEW("limit", BCON_INT64(1));
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, opts, NULL);
        if (mongoc_cursor_next(cursor, &doc)) {
            have_target = 1;
            if (bson_iter_init_find(&iter, doc, "state") &&
                    BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(target_state, bson_iter_utf8(&iter, NULL),
                        sizeof(target_state));
        }
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] renew replay target read failed: %s",
                    error.message);
            rc = OCS_DB_SETTLE_RECOVERY_PENDING;
            goto done_locked;
        }
        mongoc_cursor_destroy(cursor);
        cursor = NULL;
        bson_destroy(query);
        query = NULL;
        bson_destroy(opts);
        opts = NULL;
        if (!have_target ||
                (strcmp(target_state, "active") != 0 &&
                 strcmp(target_state, "settled") != 0 &&
                 strcmp(target_state, "closed") != 0)) {
            ogs_warn("[ocs] renew replay target evidence missing/mismatch "
                     "source=%s target=%s state=%s session=%s op=%s",
                    source_token, rec_target ? rec_target : "",
                    target_state, session_id, operation_id);
            rc = OCS_DB_SETTLE_CONFLICT;
            goto done_locked;
        }
    } else if (rec_target && rec_target[0]) {
        rc = OCS_DB_SETTLE_CONFLICT;
        goto done_locked;
    }

    /* 3. Durable request outcome carrying this exact operation group. */
    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "session_id", BCON_UTF8(session_id),
            "apn", BCON_UTF8(apn),
            "cc_request_type", BCON_INT32(2),
            "groups", "{", "$elemMatch", "{",
                "mutation_id", BCON_UTF8(operation_id),
                "usage_fingerprint", BCON_UTF8(usage_fingerprint),
            "}", "}");
    opts = BCON_NEW("limit", BCON_INT64(1),
            "projection", "{\"state\":1}");
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.outcome,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "state") &&
                BSON_ITER_HOLDS_NUMBER(&iter)) {
            int64_t ostate = bson_iter_as_int64(&iter);

            if (ostate == 0 || ostate == 1 || ostate == 3)
                outcome_ok = 1;
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] renew replay outcome read failed: %s",
                error.message);
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done_locked;
    }
    mongoc_cursor_destroy(cursor);
    cursor = NULL;
    bson_destroy(query);
    query = NULL;
    bson_destroy(opts);
    opts = NULL;
    if (!outcome_ok) {
        ogs_warn("[ocs] renew replay outcome evidence missing/mismatch "
                 "session=%s op=%s", session_id, operation_id);
        rc = OCS_DB_SETTLE_CONFLICT;
        goto done_locked;
    }

    /* 4. Balance conservation and exact receipt evidence. */
    if (balance_read_ledger_locked(imsi, source_token, NULL, NULL,
                receipt_token, sizeof(receipt_token),
                &receipt_present) != OGS_OK) {
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done_locked;
    }
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        have_balance = 1;
        if (bson_iter_init_find(&iter, doc, "data_used") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
            used = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_reserved") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
            reserved = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_available") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
            available = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "data_total") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
            total = bson_iter_as_int64(&iter);
        if (receipt_present) {
            if (!strcmp(receipt_token, source_token) &&
                    bson_iter_init_find(&iter, doc, GY_RECEIPT_FIELD) &&
                    BSON_ITER_HOLDS_DOCUMENT(&iter)) {
                const uint8_t *buf = NULL;
                uint32_t len = 0;
                bson_t receipts;

                bson_iter_document(&iter, &len, &buf);
                bson_init_static(&receipts, buf, len);
                if (bson_iter_init_find(&iter, &receipts, source_token) &&
                        BSON_ITER_HOLDS_DOCUMENT(&iter)) {
                    const uint8_t *rbuf = NULL;
                    uint32_t rlen = 0;
                    bson_t receipt;
                    int64_t proto = 0, renew_reserved = -1;
                    char rtoken[64] = "", rop[65] = "", rfp[65] = "";
                    char rtarget[25] = "";

                    bson_iter_document(&iter, &rlen, &rbuf);
                    bson_init_static(&receipt, rbuf, rlen);
                    if (bson_iter_init_find(&iter, &receipt, "protocol") &&
                            BSON_ITER_HOLDS_NUMBER(&iter))
                        proto = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, &receipt, "token") &&
                            BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(rtoken, bson_iter_utf8(&iter, NULL),
                                sizeof(rtoken));
                    if (bson_iter_init_find(&iter, &receipt,
                                "operation_id") &&
                            BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(rop, bson_iter_utf8(&iter, NULL),
                                sizeof(rop));
                    if (bson_iter_init_find(&iter, &receipt,
                                "usage_fingerprint") &&
                            BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(rfp, bson_iter_utf8(&iter, NULL),
                                sizeof(rfp));
                    if (bson_iter_init_find(&iter, &receipt,
                                "renew_target") &&
                            BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(rtarget, bson_iter_utf8(&iter, NULL),
                                sizeof(rtarget));
                    if (bson_iter_init_find(&iter, &receipt,
                                "renew_reserved") &&
                            BSON_ITER_HOLDS_NUMBER(&iter))
                        renew_reserved = bson_iter_as_int64(&iter);
                    if (proto == GY_MUTATION_PROTOCOL_RENEW &&
                            !strcmp(rtoken, source_token) &&
                            !strcmp(rop, operation_id) &&
                            !strcmp(rfp, usage_fingerprint) &&
                            !strcmp(rtarget, rec_target ? rec_target : "") &&
                            renew_reserved == rec_reserved)
                        receipt_ok = 1;
                    bson_destroy(&receipt);
                }
                bson_destroy(&receipts);
            }
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] renew replay balance read failed: %s",
                error.message);
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done_locked;
    }
    mongoc_cursor_destroy(cursor);
    cursor = NULL;
    bson_destroy(query);
    query = NULL;
    bson_destroy(opts);
    opts = NULL;

    if (!have_balance || used + reserved + available != total ||
            (have_target && !strcmp(target_state, "active") &&
             reserved < rec_reserved) ||
            (receipt_present && !receipt_ok)) {
        ogs_warn("[ocs] renew replay balance/receipt evidence mismatch "
                 "source=%s session=%s reserved=%ld/%ld receipt=%d ok=%d",
                source_token, session_id, (long)reserved,
                (long)rec_reserved, receipt_present ? 1 : 0, receipt_ok);
        rc = OCS_DB_SETTLE_CONFLICT;
        goto done_locked;
    }

    if (receipt_present) {
        snprintf(receipt_token_path, sizeof(receipt_token_path),
                "%s.token", receipt_path);
        query = BCON_NEW("imsi", BCON_UTF8(imsi),
                receipt_token_path, BCON_UTF8(source_token));
        update = BCON_NEW(
                "$unset", "{", receipt_path, "", "}",
                "$pull", "{", "settle_tokens", BCON_UTF8(source_token),
                    "}");
        matched = ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.balance,
                query, update, &error);
        bson_destroy(query);
        query = NULL;
        bson_destroy(update);
        update = NULL;
        if (matched < 0) {
            ogs_error("[ocs] renew replay receipt retirement failed: %s",
                    error.message);
            rc = OCS_DB_SETTLE_RECOVERY_PENDING;
            goto done_locked;
        }
        if (matched == 0) {
            bool still_receipt = false;
            if (balance_read_ledger_locked(imsi, source_token, NULL, NULL,
                        NULL, 0, &still_receipt) != OGS_OK ||
                    still_receipt) {
                ogs_warn("[ocs] renew replay receipt retirement raced or "
                         "still present source=%s session=%s",
                        source_token, session_id);
                rc = OCS_DB_SETTLE_RECOVERY_PENDING;
                goto done_locked;
            }
        }
    }

    rc = gy_retire_locked(imsi, source_token);
    if (rc < 0) {
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done_locked;
    }
    if (rc == 0) {
        bool fence_left = false;
        bool receipt_left = false;
        if (balance_read_ledger_locked(imsi, source_token, NULL,
                    &fence_left, NULL, 0, &receipt_left) != OGS_OK ||
                fence_left || receipt_left) {
            ogs_warn("[ocs] renew replay cleanup incomplete source=%s "
                     "session=%s fence=%d receipt=%d",
                    source_token, session_id,
                    fence_left ? 1 : 0, receipt_left ? 1 : 0);
            rc = OCS_DB_SETTLE_RECOVERY_PENDING;
            goto done_locked;
        }
    }

    ogs_thread_mutex_unlock(&ctx->db_lock);
    ctx = NULL;

    gy_renew_admission_id(session_id, service_key, operation_id,
            usage_fingerprint, admit_id);
    if (ocs_fault_test_point("renew-replay-before-admission-release")) {
        ogs_warn("[ocs] renew replay admission release fault injected: "
                 "session=%s admission=%s source=%s op=%s",
                session_id, admit_id, source_token, operation_id);
        return OCS_DB_SETTLE_RECOVERY_PENDING;
    }
    if (ocs_db_session_release_admission(session_id, admit_id) != OGS_OK) {
        ogs_error("[ocs] renew replay admission release deferred: "
                  "session=%s admission=%s source=%s op=%s",
                session_id, admit_id, source_token, operation_id);
        return OCS_DB_SETTLE_RECOVERY_PENDING;
    }
    if (ocs_fault_test_point("renew-replay-after-admission-release")) {
        ogs_warn("[ocs] renew replay post-release fault injected: "
                 "session=%s admission=%s source=%s op=%s",
                session_id, admit_id, source_token, operation_id);
        return OCS_DB_SETTLE_RECOVERY_PENDING;
    }
    ogs_info("[ocs] renew replay retired completed admission: "
             "session=%s admission=%s source=%s target=%s op=%s",
            session_id, admit_id, source_token,
            rec_target ? rec_target : "", operation_id);
    return OGS_OK;

done_locked:
    if (cursor) mongoc_cursor_destroy(cursor);
    if (query) bson_destroy(query);
    if (opts) bson_destroy(opts);
    if (update) bson_destroy(update);
    if (ctx) ogs_thread_mutex_unlock(&ctx->db_lock);
    return rc;
}


/*
 * Evidence-gated recovery of a residual renewal admission token whose exact
 * owning UPDATE already reached a durable successful COMPLETE outcome.
 *
 * This path exists because the completed-outcome replay fast path does not
 * enter the settled-source renewal path, so a token left by that path (for
 * example an older daemon replaying a crashed after-archive operation) would
 * otherwise block the ordinary CCR-T close-claim forever.  It is strictly
 * financial-neutral: it verifies exact durable evidence and retires only the
 * exact canonical admission token plus already-retirable receipt/fence state.
 */
#define GY_COMPLETED_RENEW_MAX_TOKENS   64
#define GY_COMPLETED_RENEW_LEGACY_PAGE  64
#define GY_COMPLETED_RENEW_LEGACY_BUDGET 128
#define GY_COMPLETED_RENEW_LEGACY_CAP   4096

typedef struct gy_completed_renew_candidate_s {
    char token[25];
    int have_candidate;
    int ambiguous;
    int has_locator;
    int locator_bad;
    char locator_request_id[OCS_GY_OUTCOME_ID_LEN];
    char request_id[OCS_GY_OUTCOME_ID_LEN];
    char service_key[OCS_GY_SERVICE_KEY_LEN];
    char operation_id[OCS_GY_OUTCOME_ID_LEN];
    char usage_fingerprint[OCS_GY_OUTCOME_ID_LEN];
    uint32_t cc_request_number;
    uint32_t rating_group;
    uint32_t service_identifier;
    int rating_group_present;
    int service_identifier_present;
    uint64_t used_octets;
    int used_present;
    uint64_t requested_octets;
    int requested_present;
    uint64_t granted_octets;
} gy_completed_renew_candidate_t;

static int gy_hex_string_valid(const char *s, size_t expected)
{
    size_t i;

    if (!s || strlen(s) != expected)
        return 0;
    for (i = 0; i < expected; i++) {
        char ch = s[i];

        if (!((ch >= '0' && ch <= '9') ||
              (ch >= 'a' && ch <= 'f')))
            return 0;
    }
    return 1;
}

/*
 * Verify the exact durable proof of one completed renewal operation and
 * retire only already-retirable receipt/fence state (never funds, outcome or
 * Usage).  The caller must hold db_lock.  On success source_token_out carries
 * the source reservation id whose canonical admission token may be released.
 */
static int gy_completed_renew_proof_locked(const char *imsi,
        const char *session_id, const char *apn,
        const gy_completed_renew_candidate_t *c,
        char source_token_out[25])
{
    bson_t *query = NULL;
    bson_t *opts = NULL;
    bson_t *update = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char source_token[25] = "";
    char source_state[24] = "";
    char source_settle_state[24] = "";
    char source_op[65] = "";
    char source_fp[65] = "";
    char source_renew_op[65] = "";
    char source_renew_fp[65] = "";
    char source_target[25] = "";
    int64_t source_used = -1, source_settle_used = -1;
    int64_t source_settle_debit = -1, source_settle_reserved = -1;
    int64_t source_reserved = -1, source_released = -1;
    int64_t source_overuse = -1;
    int64_t source_granted = -1, source_carried = -1;
    int64_t source_target_reserved = -1;
    int64_t source_settle_fence = -1;
    int have_source_settle_fence = 0;
    int64_t source_settle_released = 0;
    int have_source_settle_released = 0;
    int found = 0;
    bson_oid_t target_oid;
    char target_state[24] = "";
    int have_target = 0;
    int64_t used = 0, reserved = 0, available = 0, total = 0;
    int have_balance = 0;
    bool fence_present = false;
    bool receipt_present = false;
    int64_t fence_value = 0;
    char receipt_token[64] = "";
    int receipt_ok = 0;
    char receipt_path[160];
    char receipt_token_path[192];
    char fence_path[160];
    int matched;
    int rc = OCS_DB_SETTLE_CONFLICT;
    int n;

    if (!imsi || !session_id || !apn || !c ||
            !gy_hex_string_valid(c->operation_id, 64) ||
            !gy_hex_string_valid(c->usage_fingerprint, 64) ||
            !c->service_key[0])
        return OCS_DB_SETTLE_CONFLICT;

    /* 1. Exact settled protocol-5 renewal source. */
    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "apn", BCON_UTF8(apn),
            "service_key", BCON_UTF8(c->service_key),
            "settle_protocol", BCON_INT32(GY_MUTATION_PROTOCOL_RENEW),
            "settle_operation_id", BCON_UTF8(c->operation_id),
            "settle_usage_fingerprint", BCON_UTF8(c->usage_fingerprint));
    opts = BCON_NEW("limit", BCON_INT64(2));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    while (mongoc_cursor_next(cursor, &doc)) {
        found++;
        if (found > 1)
            continue;
        if (bson_iter_init_find(&iter, doc, "_id") &&
                BSON_ITER_HOLDS_OID(&iter))
            bson_oid_to_string(bson_iter_oid(&iter), source_token);
        gy_str(doc, "state", source_state, sizeof(source_state));
        gy_str(doc, "settle_state", source_settle_state,
                sizeof(source_settle_state));
        gy_str(doc, "settle_operation_id", source_op, sizeof(source_op));
        gy_str(doc, "settle_usage_fingerprint", source_fp,
                sizeof(source_fp));
        gy_str(doc, "renew_operation_id", source_renew_op,
                sizeof(source_renew_op));
        gy_str(doc, "renew_usage_fingerprint", source_renew_fp,
                sizeof(source_renew_fp));
        gy_str(doc, "renew_target_reservation_id", source_target,
                sizeof(source_target));
        source_used = gy_int(doc, "used_octets", -1);
        source_settle_used = gy_int(doc, "settle_used", -1);
        source_settle_debit = gy_int(doc, "settle_debit", -1);
        source_settle_reserved = gy_int(doc, "settle_reserved", -1);
        if (bson_iter_init_find(&iter, doc, "settle_released") &&
                BSON_ITER_HOLDS_NUMBER(&iter)) {
            source_settle_released = bson_iter_as_int64(&iter);
            have_source_settle_released = 1;
        }
        source_reserved = gy_int(doc, "reserved_octets", -1);
        source_released = gy_int(doc, "released_octets", -1);
        source_overuse = gy_int(doc, "settle_overuse", -1);
        source_granted = gy_int(doc, "renew_granted_octets", -1);
        source_carried = gy_int(doc, "renew_carried_octets", -1);
        source_target_reserved = gy_int(doc, "renew_target_reserved_octets",
                -1);
        if (bson_iter_init_find(&iter, doc, "settle_fence") &&
                BSON_ITER_HOLDS_NUMBER(&iter)) {
            source_settle_fence = bson_iter_as_int64(&iter);
            have_source_settle_fence = 1;
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] completed renew proof source read failed: %s",
                error.message);
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done;
    }
    mongoc_cursor_destroy(cursor);
    cursor = NULL;
    bson_destroy(query);
    query = NULL;
    bson_destroy(opts);
    opts = NULL;

    if (found != 1 || !gy_hex_string_valid(source_token, 24) ||
            strcmp(source_state, "settled") != 0 ||
            strcmp(source_settle_state, "settled") != 0 ||
            strcmp(source_op, c->operation_id) != 0 ||
            strcmp(source_fp, c->usage_fingerprint) != 0 ||
            strcmp(source_renew_op, c->operation_id) != 0 ||
            strcmp(source_renew_fp, c->usage_fingerprint) != 0 ||
            source_used != (int64_t)c->used_octets ||
            source_settle_used != (int64_t)c->used_octets ||
            source_settle_debit != (int64_t)c->used_octets ||
            source_overuse != 0 ||
            source_granted != (int64_t)c->granted_octets ||
            source_carried < 0 ||
            source_target_reserved < 0 ||
            source_reserved != source_settle_reserved ||
            !have_source_settle_released ||
            !have_source_settle_fence || source_settle_fence <= 0) {
        ogs_warn("[ocs] completed renew proof source mismatch "
                 "session=%s token=%s found=%d op=%s used=%ld/%ld/%ld "
                 "granted=%ld/%ld target_res=%ld fence=%ld/%d",
                session_id, source_token, found, c->operation_id,
                (long)source_used, (long)source_settle_used,
                (long)source_settle_debit, (long)source_granted,
                (long)c->granted_octets, (long)source_target_reserved,
                (long)source_settle_fence, have_source_settle_fence);
        rc = OCS_DB_SETTLE_CONFLICT;
        goto done;
    }

    /* 2. Exact renewal target carrying this operation's continuation. */
    if (source_target_reserved > 0) {
        if (!gy_hex_string_valid(source_target, 24) ||
                !gy_hex_string_valid(source_token, 24)) {
            rc = OCS_DB_SETTLE_CONFLICT;
            goto done;
        }
        bson_oid_init_from_string(&target_oid, source_target);
        /*
         * Target-side identity fields are immutable, but renew_operation_id
         * and renew_usage_fingerprint on an intermediate target are
         * legitimately overwritten when that target later becomes a source
         * for the next renewal.  Attribution therefore comes from the
         * source's durable settlement link (already checked above) plus
         * the target's immutable back-link and amounts, never from the
         * mutable renewal-linkage fields.
         */
        query = BCON_NEW(
                "_id", BCON_OID(&target_oid),
                "session_id", BCON_UTF8(session_id),
                "imsi", BCON_UTF8(imsi),
                "apn", BCON_UTF8(apn),
                "service_key", BCON_UTF8(c->service_key),
                "grant_cc_request_type", BCON_UTF8("UPDATE"),
                "grant_cc_request_number",
                    BCON_INT32((int)c->cc_request_number),
                "renew_source_reservation_id", BCON_UTF8(source_token),
                "reserved_octets", BCON_INT64(source_target_reserved),
                "granted_octets", BCON_INT64(source_granted),
                "carried_octets", BCON_INT64(source_carried),
                "renew_source_used_octets", BCON_INT64(source_used),
                "renew_source_reserved_octets",
                    BCON_INT64(source_settle_reserved));
        opts = BCON_NEW("limit", BCON_INT64(2));
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, opts, NULL);
        n = 0;
        while (mongoc_cursor_next(cursor, &doc)) {
            n++;
            if (n == 1)
                gy_str(doc, "state", target_state, sizeof(target_state));
        }
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] completed renew proof target read failed: %s",
                    error.message);
            rc = OCS_DB_SETTLE_RECOVERY_PENDING;
            goto done;
        }
        mongoc_cursor_destroy(cursor);
        cursor = NULL;
        bson_destroy(query);
        query = NULL;
        bson_destroy(opts);
        opts = NULL;
        if (n != 1 ||
                (strcmp(target_state, "active") != 0 &&
                 strcmp(target_state, "settled") != 0 &&
                 strcmp(target_state, "closed") != 0)) {
            ogs_warn("[ocs] completed renew proof target mismatch "
                     "session=%s source=%s target=%s state=%s n=%d",
                    session_id, source_token, source_target, target_state, n);
            rc = OCS_DB_SETTLE_CONFLICT;
            goto done;
        }
        have_target = 1;
    } else if (source_target[0]) {
        rc = OCS_DB_SETTLE_CONFLICT;
        goto done;
    }

    /* 3. Exactly one durable Usage row for this settled update service. */
    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "apn", BCON_UTF8(apn),
            "cc_request_type", BCON_UTF8("UPDATE"),
            "cc_request_number", BCON_INT32((int)c->cc_request_number),
            "service_key", BCON_UTF8(c->service_key));
    opts = BCON_NEW("limit", BCON_INT64(2));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, opts, NULL);
    n = 0;
    {
        int64_t u_total = -1, u_granted = -1, u_result = -1;

        while (mongoc_cursor_next(cursor, &doc)) {
            n++;
            if (n == 1) {
                u_total = gy_int(doc, "total_octets", -1);
                u_granted = gy_int(doc, "granted_octets", -1);
                u_result = gy_int(doc, "result_code", -1);
            }
        }
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] completed renew proof usage read failed: %s",
                    error.message);
            rc = OCS_DB_SETTLE_RECOVERY_PENDING;
            goto done;
        }
        mongoc_cursor_destroy(cursor);
        cursor = NULL;
        bson_destroy(query);
        query = NULL;
        bson_destroy(opts);
        opts = NULL;
        if (n != 1 || u_total != (int64_t)c->used_octets ||
                u_granted != (int64_t)c->granted_octets ||
                u_result != 2001) {
            ogs_warn("[ocs] completed renew proof usage mismatch "
                     "session=%s n=%d total=%ld/%lu granted=%ld/%lu rc=%ld",
                    session_id, n, (long)u_total,
                    (unsigned long)c->used_octets, (long)u_granted,
                    (unsigned long)c->granted_octets, (long)u_result);
            rc = OCS_DB_SETTLE_CONFLICT;
            goto done;
        }
    }

    /* 4. Ledger conservation and receipt/fence evidence. */
    if (balance_read_ledger_locked(imsi, source_token, &fence_value,
                &fence_present, receipt_token, sizeof(receipt_token),
                &receipt_present) != OGS_OK) {
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done;
    }
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        have_balance = 1;
        used = gy_int(doc, "data_used", 0);
        reserved = gy_int(doc, "data_reserved", 0);
        available = gy_int(doc, "data_available", 0);
        total = gy_int(doc, "data_total", 0);
        if (receipt_present) {
            if (!strcmp(receipt_token, source_token) &&
                    bson_iter_init_find(&iter, doc, GY_RECEIPT_FIELD) &&
                    BSON_ITER_HOLDS_DOCUMENT(&iter)) {
                const uint8_t *buf = NULL;
                uint32_t len = 0;
                bson_t receipts;

                bson_iter_document(&iter, &len, &buf);
                bson_init_static(&receipts, buf, len);
                if (bson_iter_init_find(&iter, &receipts, source_token) &&
                        BSON_ITER_HOLDS_DOCUMENT(&iter)) {
                    const uint8_t *rbuf = NULL;
                    uint32_t rlen = 0;
                    bson_t receipt;
                    bson_iter_t rit;
                    int64_t proto = 0;
                    int64_t r_fence = 0, r_debit = 0, r_reserved = 0;
                    int64_t r_released = 0, r_used = 0;
                    int64_t r_granted = 0, r_carried = 0, r_held = 0;
                    int64_t r_renew_reserved = 0;
                    int have_r_fence = 0, have_r_debit = 0;
                    int have_r_reserved = 0, have_r_released = 0;
                    int have_r_renew_reserved = 0;
                    int have_r_used = 0, have_r_granted = 0;
                    int have_r_carried = 0, have_r_held = 0;
                    int have_r_hold_target = 0;
                    int proto_present = 0;
                    char rtoken[64] = "", rop[65] = "", rfp[65] = "";
                    char rtarget[25] = "", rhold_target[25] = "";

                    bson_iter_document(&iter, &rlen, &rbuf);
                    bson_init_static(&receipt, rbuf, rlen);
                    if (bson_iter_init_find(&rit, &receipt, "protocol") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        proto = bson_iter_as_int64(&rit);
                        proto_present = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt, "token") &&
                            BSON_ITER_HOLDS_UTF8(&rit))
                        ogs_cpystrn(rtoken, bson_iter_utf8(&rit, NULL),
                                sizeof(rtoken));
                    if (bson_iter_init_find(&rit, &receipt,
                                "operation_id") &&
                            BSON_ITER_HOLDS_UTF8(&rit))
                        ogs_cpystrn(rop, bson_iter_utf8(&rit, NULL),
                                sizeof(rop));
                    if (bson_iter_init_find(&rit, &receipt,
                                "usage_fingerprint") &&
                            BSON_ITER_HOLDS_UTF8(&rit))
                        ogs_cpystrn(rfp, bson_iter_utf8(&rit, NULL),
                                sizeof(rfp));
                    if (bson_iter_init_find(&rit, &receipt,
                                "renew_target") &&
                            BSON_ITER_HOLDS_UTF8(&rit))
                        ogs_cpystrn(rtarget, bson_iter_utf8(&rit, NULL),
                                sizeof(rtarget));
                    if (bson_iter_init_find(&rit, &receipt, "fence") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_fence = bson_iter_as_int64(&rit);
                        have_r_fence = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt, "debit") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_debit = bson_iter_as_int64(&rit);
                        have_r_debit = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt, "reserved") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_reserved = bson_iter_as_int64(&rit);
                        have_r_reserved = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt, "released") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_released = bson_iter_as_int64(&rit);
                        have_r_released = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt, "used") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_used = bson_iter_as_int64(&rit);
                        have_r_used = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt,
                                "renew_reserved") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_renew_reserved = bson_iter_as_int64(&rit);
                        have_r_renew_reserved = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt,
                                "renew_granted") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_granted = bson_iter_as_int64(&rit);
                        have_r_granted = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt,
                                "renew_carried") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_carried = bson_iter_as_int64(&rit);
                        have_r_carried = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt, "held") &&
                            BSON_ITER_HOLDS_NUMBER(&rit)) {
                        r_held = bson_iter_as_int64(&rit);
                        have_r_held = 1;
                    }
                    if (bson_iter_init_find(&rit, &receipt,
                                "hold_target") &&
                            BSON_ITER_HOLDS_UTF8(&rit)) {
                        ogs_cpystrn(rhold_target,
                                bson_iter_utf8(&rit, NULL),
                                sizeof(rhold_target));
                        have_r_hold_target = 1;
                    }
                    if (proto_present &&
                            proto == GY_MUTATION_PROTOCOL_RENEW &&
                            !strcmp(rtoken, source_token) &&
                            !strcmp(rop, c->operation_id) &&
                            !strcmp(rfp, c->usage_fingerprint) &&
                            !strcmp(rtarget, source_target) &&
                            have_r_fence &&
                            have_r_debit && have_r_reserved &&
                            have_r_released && have_r_used &&
                            have_r_granted && have_r_carried &&
                            have_r_renew_reserved &&
                            r_fence == source_settle_fence &&
                            r_debit == source_settle_debit &&
                            r_reserved == source_settle_reserved &&
                            r_renew_reserved == source_target_reserved &&
                            r_released == source_settle_released &&
                            r_used == (int64_t)c->used_octets &&
                            r_granted == source_granted &&
                            r_carried == source_carried &&
                            (!have_r_held || r_held == 0) &&
                            (!have_r_hold_target ||
                             rhold_target[0] == '\0'))
                        receipt_ok = 1;
                    bson_destroy(&receipt);
                }
                bson_destroy(&receipts);
            }
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] completed renew proof balance read failed: %s",
                error.message);
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done;
    }
    mongoc_cursor_destroy(cursor);
    cursor = NULL;
    bson_destroy(query);
    query = NULL;
    bson_destroy(opts);
    opts = NULL;

    if (!have_balance || used + reserved + available != total ||
            (have_target && !strcmp(target_state, "active") &&
             reserved < source_target_reserved) ||
            (receipt_present && !receipt_ok) ||
            (receipt_present && !fence_present) ||
            (receipt_present && fence_value != source_settle_fence)) {
        ogs_warn("[ocs] completed renew proof balance/receipt mismatch "
                 "session=%s source=%s used=%ld reserved=%ld avail=%ld "
                 "total=%ld target=%s receipt=%d ok=%d fence=%d",
                session_id, source_token, (long)used, (long)reserved,
                (long)available, (long)total, target_state,
                receipt_present ? 1 : 0, receipt_ok,
                fence_present ? 1 : 0);
        rc = OCS_DB_SETTLE_CONFLICT;
        goto done;
    }

    /*
     * If the applied receipt is already legitimately retired (the normal
     * after-archive state), require the independent terminal archive record
     * and exact fence identity instead of treating a missing receipt as proof.
     * When a receipt is still present, an archive that already exists must
     * also agree with the same terminal facts: a conflicting archive is never
     * ignored just because a receipt is present.
     */
    {
        int64_t a_used = -1, a_debit = -1, a_released = -1, a_fence = -1;
        char a_session[256] = "", a_apn[101] = "", a_service[161] = "";
        char a_op[65] = "", a_resv[65] = "", a_kind[32] = "";
        char a_terminal[32] = "";
        int archive_ok = 0;

        query = BCON_NEW("_id", BCON_UTF8(source_token),
                "imsi", BCON_UTF8(imsi));
        opts = BCON_NEW("limit", BCON_INT64(2));
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.archive,
                query, opts, NULL);
        n = 0;
        while (mongoc_cursor_next(cursor, &doc)) {
            n++;
            if (n != 1)
                continue;
            gy_str(doc, "session_id", a_session, sizeof(a_session));
            gy_str(doc, "apn", a_apn, sizeof(a_apn));
            gy_str(doc, "service_key", a_service, sizeof(a_service));
            gy_str(doc, "operation_id", a_op, sizeof(a_op));
            gy_str(doc, "reservation_id", a_resv, sizeof(a_resv));
            gy_str(doc, "kind", a_kind, sizeof(a_kind));
            gy_str(doc, "terminal_state", a_terminal, sizeof(a_terminal));
            a_used = gy_int(doc, "used_octets", -1);
            a_debit = gy_int(doc, "debit_octets", -1);
            a_released = gy_int(doc, "released_octets", -1);
            a_fence = gy_int(doc, "fence", -1);
        }
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] completed renew proof archive read failed: %s",
                    error.message);
            rc = OCS_DB_SETTLE_RECOVERY_PENDING;
            goto done;
        }
        mongoc_cursor_destroy(cursor);
        cursor = NULL;
        bson_destroy(query);
        query = NULL;
        bson_destroy(opts);
        opts = NULL;
        if (n == 1 && strcmp(a_session, session_id) == 0 &&
                strcmp(a_apn, apn) == 0 &&
                strcmp(a_service, c->service_key) == 0 &&
                strcmp(a_op, source_token) == 0 &&
                strcmp(a_resv, source_token) == 0 &&
                strcmp(a_kind, "settle") == 0 &&
                strcmp(a_terminal, "settled") == 0 &&
                a_used == (int64_t)c->used_octets &&
                a_debit == source_settle_debit &&
                a_released == source_released &&
                a_fence == source_settle_fence)
            archive_ok = 1;
        if (n > 1 || (!receipt_present && n != 1) ||
                (n == 1 && !archive_ok) ||
                (fence_present && fence_value != source_settle_fence)) {
            ogs_warn("[ocs] completed renew proof archive/fence mismatch "
                     "session=%s source=%s n=%d ok=%d receipt=%d "
                     "used=%ld/%lu debit=%ld/%ld released=%ld/%ld "
                     "fence=%ld/%ld/%ld",
                    session_id, source_token, n, archive_ok,
                    receipt_present ? 1 : 0, (long)a_used,
                    (unsigned long)c->used_octets, (long)a_debit,
                    (long)source_settle_debit, (long)a_released,
                    (long)source_released, (long)a_fence,
                    (long)source_settle_fence, (long)fence_value);
            rc = OCS_DB_SETTLE_CONFLICT;
            goto done;
        }
    }

    /* 5. Retire only an already-matching receipt and terminal hot fence. */
    if (receipt_present) {
        snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s",
                source_token);
        snprintf(receipt_token_path, sizeof(receipt_token_path),
                "%s.token", receipt_path);
        snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s",
                source_token);
        query = bson_new();
        BSON_APPEND_UTF8(query, "imsi", imsi);
        BSON_APPEND_UTF8(query, receipt_token_path, source_token);
        BSON_APPEND_INT64(query, fence_path, source_settle_fence);
        update = bson_new();
        {
            bson_t unset_doc;
            bson_t pull_doc;

            BSON_APPEND_DOCUMENT_BEGIN(update, "$unset", &unset_doc);
            BSON_APPEND_UTF8(&unset_doc, receipt_path, "");
            bson_append_document_end(update, &unset_doc);
            BSON_APPEND_DOCUMENT_BEGIN(update, "$pull", &pull_doc);
            BSON_APPEND_UTF8(&pull_doc, "settle_tokens", source_token);
            bson_append_document_end(update, &pull_doc);
        }
        matched = ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.balance,
                query, update, &error);
        bson_destroy(query);
        query = NULL;
        bson_destroy(update);
        update = NULL;
        if (matched < 0) {
            ogs_error("[ocs] completed renew receipt retirement failed: %s",
                    error.message);
            rc = OCS_DB_SETTLE_RECOVERY_PENDING;
            goto done;
        }
        if (matched == 0) {
            bool still_receipt = false;

            if (balance_read_ledger_locked(imsi, source_token, NULL, NULL,
                        NULL, 0, &still_receipt) != OGS_OK ||
                    still_receipt) {
                ogs_warn("[ocs] completed renew receipt retirement raced "
                         "or still present session=%s source=%s",
                        session_id, source_token);
                rc = OCS_DB_SETTLE_RECOVERY_PENDING;
                goto done;
            }
        }
    }

    rc = gy_retire_locked(imsi, source_token);
    if (rc < 0) {
        rc = OCS_DB_SETTLE_RECOVERY_PENDING;
        goto done;
    }
    {
        bool fence_left = false;
        bool receipt_left = false;

        if (balance_read_ledger_locked(imsi, source_token, NULL,
                    &fence_left, NULL, 0, &receipt_left) != OGS_OK ||
                fence_left || receipt_left) {
            ogs_warn("[ocs] completed renew cleanup incomplete "
                     "session=%s source=%s fence=%d receipt=%d",
                    session_id, source_token,
                    fence_left ? 1 : 0, receipt_left ? 1 : 0);
            rc = OCS_DB_SETTLE_RECOVERY_PENDING;
            goto done;
        }
    }

    ogs_cpystrn(source_token_out, source_token, 25);
    rc = OGS_OK;

done:
    if (cursor) mongoc_cursor_destroy(cursor);
    if (query) bson_destroy(query);
    if (opts) bson_destroy(opts);
    if (update) bson_destroy(update);
    return rc;
}


/*
 * Apply one already-loaded outcome document to the exact canonical admission
 * token(s) of this session.  Discovery only proposes candidates: this function
 * still checks every identity field and recomputes the canonical request /
 * mutation / usage / admission identities from the stored group.
 */
static void gy_completed_renew_apply_outcome(const bson_t *doc,
        const char *imsi, const char *session_id, const char *apn,
        int token_count, char tokens[][25],
        gy_completed_renew_candidate_t *cands, int legacy_only)
{
    ocs_db_gy_outcome_t o;
    char reqid[OCS_GY_OUTCOME_ID_LEN];
    int j;

    gy_outcome_fill(doc, &o);
    if (strcmp(o.session_id, session_id) != 0 ||
            strcmp(o.imsi, imsi) != 0 ||
            strcmp(o.apn, apn) != 0 ||
            o.cc_request_type != 2 || o.state != 1 ||
            o.cca_result != 2001 ||
            !gy_hex_string_valid(o.fingerprint, 64))
        return;
    if (ocs_gy_request_id(imsi, session_id, 2, o.cc_request_number,
                reqid) != 0 || strcmp(reqid, o.request_id) != 0)
        return;
    for (j = 0; j < o.group_count; j++) {
        ocs_db_gy_group_t *g = &o.groups[j];
        ocs_gy_service_id_t svc;
        char skey[OCS_GY_SERVICE_KEY_LEN];
        char mcheck[OCS_GY_OUTCOME_ID_LEN];
        char ucheck[OCS_GY_OUTCOME_ID_LEN];
        char fcheck[OCS_GY_OUTCOME_ID_LEN];
        char admit[25];
        int k;

        if (g->result_code != 2001 || g->service_state != 2 ||
                !g->mutation_id[0] || !g->usage_fingerprint[0])
            continue;
        ocs_gy_service_id_set(&svc, apn, g->rating_group,
                g->rating_group_present ? true : false,
                g->service_identifier,
                g->service_identifier_present ? true : false);
        if (ocs_gy_service_id_key(&svc, skey, sizeof(skey)) != 0 ||
                strcmp(skey, g->service_key) != 0)
            continue;
        ocs_gy_mutation_id(imsi, session_id, &svc, "settle",
                2, o.cc_request_number, mcheck);
        ocs_gy_usage_id(imsi, session_id, &svc, 2,
                o.cc_request_number, ucheck);
        (void)ocs_gy_usage_fingerprint(imsi, session_id, &svc, 2,
                o.cc_request_number, g->used_octets,
                g->used_present ? 1 : 0, g->requested_octets,
                g->requested_present ? 1 : 0, fcheck);
        if (strcmp(mcheck, g->mutation_id) != 0 ||
                strcmp(ucheck, g->usage_id) != 0 ||
                strcmp(fcheck, g->usage_fingerprint) != 0)
            continue;
        gy_renew_admission_id(session_id, g->service_key,
                g->mutation_id, g->usage_fingerprint, admit);
        for (k = 0; k < token_count; k++) {
            if (legacy_only &&
                    (cands[k].has_locator || cands[k].locator_bad))
                continue;
            if (strcmp(tokens[k], admit) != 0)
                continue;
            if (cands[k].have_candidate) {
                /* Re-reading the same outcome from a later token's page or
                 * a controlled recheck is idempotent; only a different exact
                 * request identity for one token is ambiguous. */
                if (strcmp(cands[k].request_id, o.request_id) != 0)
                    cands[k].ambiguous = 1;
                continue;
            }
            cands[k].have_candidate = 1;
            ogs_cpystrn(cands[k].request_id, o.request_id,
                    sizeof(cands[k].request_id));
            ogs_cpystrn(cands[k].service_key, g->service_key,
                    sizeof(cands[k].service_key));
            ogs_cpystrn(cands[k].operation_id, g->mutation_id,
                    sizeof(cands[k].operation_id));
            ogs_cpystrn(cands[k].usage_fingerprint,
                    g->usage_fingerprint,
                    sizeof(cands[k].usage_fingerprint));
            cands[k].cc_request_number = o.cc_request_number;
            cands[k].rating_group = g->rating_group;
            cands[k].service_identifier = g->service_identifier;
            cands[k].rating_group_present = g->rating_group_present;
            cands[k].service_identifier_present =
                g->service_identifier_present;
            cands[k].used_octets = g->used_octets;
            cands[k].used_present = g->used_present;
            cands[k].requested_octets = g->requested_octets;
            cands[k].requested_present = g->requested_present;
            cands[k].granted_octets = g->granted_octets;
        }
    }
}

/* Durable per-legacy-token discovery progress (schema v2).  The map key is
 * the exact canonical admission token, so token-set changes neither reset an
 * old owner's cumulative budget nor let a new owner inherit an old cursor.
 * A pending_request_id is a discovered exact owner identity: later calls
 * re-read that outcome by _id even if a release/proof seam fails. */
#define GY_COMPLETED_RENEW_PROGRESS_VERSION 2
#define GY_COMPLETED_RENEW_LEGACY_RECHECKS 1

typedef struct gy_completed_renew_progress_s {
    int valid;
    int64_t after_number;
    int64_t scanned_total;
    int64_t returned_total;
    int exhausted;
    int rechecks;
    char pending_request_id[OCS_GY_OUTCOME_ID_LEN];
} gy_completed_renew_progress_t;

static int gy_completed_renew_read_outcome_id(const char *imsi,
        const char *session_id, const char *apn, const char *request_id,
        int token_count, char tokens[][25],
        gy_completed_renew_candidate_t *cands, int legacy_only)
{
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *oc = NULL;
    const bson_t *odoc = NULL;
    bson_error_t error;
    int out_n = 0;

    if (!gy_hex_string_valid(request_id, 64))
        return -1;
    query = BCON_NEW(
            "_id", BCON_UTF8(request_id),
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "apn", BCON_UTF8(apn));
    opts = BCON_NEW("limit", BCON_INT64(2));
    oc = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.outcome,
            query, opts, NULL);
    while (mongoc_cursor_next(oc, &odoc)) {
        out_n++;
        if (out_n == 1)
            gy_completed_renew_apply_outcome(odoc, imsi, session_id,
                    apn, token_count, tokens, cands, legacy_only);
    }
    if (mongoc_cursor_error(oc, &error)) {
        mongoc_cursor_destroy(oc);
        bson_destroy(query);
        bson_destroy(opts);
        return -1;
    }
    mongoc_cursor_destroy(oc);
    bson_destroy(query);
    bson_destroy(opts);
    return out_n;
}

static int gy_persist_completed_renew_progress_locked(const char *session_id,
        const char *anchor_token, int progress_mode, int64_t expected_rev,
        int token_count, char tokens[][25],
        const gy_completed_renew_candidate_t *cands,
        const gy_completed_renew_progress_t *prog,
        int64_t *rev_io, const char *timestamp)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t pdoc;
    bson_t setdoc;
    bson_error_t error;
    char admit_path[96];
    int64_t new_rev;
    int matched;
    int i;

    if (!session_id || !anchor_token || !gy_hex_string_valid(anchor_token, 24))
        return OCS_DB_SETTLE_CONFLICT;
    snprintf(admit_path, sizeof(admit_path), "admissions.%s", anchor_token);
    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("active"),
            admit_path, "{", "$exists", BCON_BOOL(true), "}");
    if (progress_mode == 2) {
        BSON_APPEND_INT32(query, "renew_discovery.v",
                GY_COMPLETED_RENEW_PROGRESS_VERSION);
        BSON_APPEND_INT64(query, "renew_discovery.rev", expected_rev);
    } else if (progress_mode == 1) {
        /* Legacy v1 has no top-level v; require the old doc still
         * present and unconverted so we never overwrite a v2 write. */
        BSON_APPEND_DOCUMENT_BEGIN(query, "renew_discovery.v", &setdoc);
        BSON_APPEND_BOOL(&setdoc, "$exists", false);
        bson_append_document_end(query, &setdoc);
        BSON_APPEND_DOCUMENT_BEGIN(query, "renew_discovery", &setdoc);
        BSON_APPEND_BOOL(&setdoc, "$exists", true);
        bson_append_document_end(query, &setdoc);
    } else {
        BSON_APPEND_DOCUMENT_BEGIN(query, "renew_discovery", &setdoc);
        BSON_APPEND_BOOL(&setdoc, "$exists", false);
        bson_append_document_end(query, &setdoc);
    }

    bson_init(&pdoc);
    BSON_APPEND_INT32(&pdoc, "v", GY_COMPLETED_RENEW_PROGRESS_VERSION);
    new_rev = progress_mode == 2 ? expected_rev + 1 : 1;
    if (progress_mode == 2 && new_rev <= 0)
        new_rev = 1;
    BSON_APPEND_INT64(&pdoc, "rev", new_rev);
    BSON_APPEND_DOCUMENT_BEGIN(&pdoc, "legacy", &setdoc);
    for (i = 0; i < token_count; i++) {
        bson_t tdoc;

        if (cands[i].has_locator || cands[i].locator_bad)
            continue;
        BSON_APPEND_DOCUMENT_BEGIN(&setdoc, tokens[i], &tdoc);
        BSON_APPEND_INT64(&tdoc, "after_number",
                prog[i].after_number);
        BSON_APPEND_INT64(&tdoc, "scanned_total",
                prog[i].scanned_total);
        BSON_APPEND_INT64(&tdoc, "returned_total",
                prog[i].returned_total);
        BSON_APPEND_BOOL(&tdoc, "exhausted",
                prog[i].exhausted ? true : false);
        BSON_APPEND_INT64(&tdoc, "rechecks", prog[i].rechecks);
        if (prog[i].pending_request_id[0])
            BSON_APPEND_UTF8(&tdoc, "pending_request_id",
                    prog[i].pending_request_id);
        bson_append_document_end(&setdoc, &tdoc);
    }
    bson_append_document_end(&pdoc, &setdoc);
    BSON_APPEND_UTF8(&pdoc, "updated_at", timestamp);

    update = bson_new();
    bson_append_document_begin(update, "$set", -1, &setdoc);
    BSON_APPEND_DOCUMENT(&setdoc, "renew_discovery", &pdoc);
    BSON_APPEND_UTF8(&setdoc, "updated_at", timestamp);
    bson_append_document_end(update, &setdoc);
    bson_destroy(&pdoc);

    (void)ctx;
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.session,
            query, update, &error);
    if (matched < 0) {
        ogs_error("[ocs] completed renew progress write failed: "
                "session=%s error=%s", session_id, error.message);
        bson_destroy(query);
        bson_destroy(update);
        return OCS_DB_SETTLE_RECOVERY_PENDING;
    }
    bson_destroy(query);
    bson_destroy(update);
    if (matched != 1)
        return OCS_DB_SETTLE_CONFLICT;
    if (rev_io)
        *rev_io = new_rev;
    return OGS_OK;
}

int ocs_db_recover_completed_renew_admissions(
        const char *imsi, const char *session_id, const char *apn,
        const char *only_request_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    bson_t *update = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char state[24] = "";
    char s_imsi[32] = "";
    char s_apn[101] = "";
    char tokens[GY_COMPLETED_RENEW_MAX_TOKENS][25];
    gy_completed_renew_candidate_t cands[GY_COMPLETED_RENEW_MAX_TOKENS];
    gy_completed_renew_progress_t prog[GY_COMPLETED_RENEW_MAX_TOKENS];
    char verified[GY_COMPLETED_RENEW_MAX_TOKENS][25];
    int verified_n = 0;
    int token_count = 0;
    int map_count = 0;
    int admission_count = 0;
    int count_present = 0;
    int overflow = 0;
    int pending = 0;
    int found_session = 0;
    int legacy_count = 0;
    int legacy_progress_present = 0;
    int legacy_progress_bad = 0;
    int legacy_progress_mode = 0; /* 0 absent, 1 old v1, 2 v2 */
    int64_t legacy_progress_rev = 0;
    int64_t legacy_after = 0;
    int64_t legacy_total = 0;
    int legacy_exhausted = 0;
    int legacy_budget_hit = 0;
    int legacy_scan_cap = 0;
    int legacy_recheck_stalled = 0;
    int legacy_failed = 0;
    int legacy_progress_failed = 0;
    const char *legacy_fail_reason = NULL;
    char timestamp[32];
    int i;
    int rc;

    if (!db_state.initialized || !imsi || !session_id || !apn ||
            !session_id[0] || !imsi[0] || !apn[0])
        return OCS_DB_SETTLE_ERROR;
    if (only_request_id && !gy_hex_string_valid(only_request_id, 64))
        return OCS_DB_SETTLE_CONFLICT;

    memset(tokens, 0, sizeof(tokens));
    memset(cands, 0, sizeof(cands));
    memset(prog, 0, sizeof(prog));
    for (i = 0; i < GY_COMPLETED_RENEW_MAX_TOKENS; i++)
        prog[i].valid = 1;
    memset(verified, 0, sizeof(verified));
    get_iso8601(timestamp, sizeof(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);

    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found_session = 1;
        gy_str(doc, "state", state, sizeof(state));
        gy_str(doc, "imsi", s_imsi, sizeof(s_imsi));
        gy_str(doc, "apn", s_apn, sizeof(s_apn));
        if (bson_iter_init_find(&iter, doc, "admission_count") &&
                BSON_ITER_HOLDS_NUMBER(&iter)) {
            admission_count = (int)bson_iter_as_int64(&iter);
            count_present = 1;
        }
        if (bson_iter_init_find(&iter, doc, "admissions") &&
                BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            bson_iter_t sub;

            bson_iter_recurse(&iter, &sub);
            while (bson_iter_next(&sub)) {
                const char *key = bson_iter_key(&sub);

                map_count++;
                if (token_count < GY_COMPLETED_RENEW_MAX_TOKENS &&
                        gy_hex_string_valid(key, 24)) {
                    ogs_cpystrn(tokens[token_count], key, 25);
                    ogs_cpystrn(cands[token_count].token, key, 25);
                    if (BSON_ITER_HOLDS_DOCUMENT(&sub)) {
                        const uint8_t *vbuf = NULL;
                        uint32_t vlen = 0;
                        bson_t value;
                        bson_iter_t viter;

                        bson_iter_document(&sub, &vlen, &vbuf);
                        bson_init_static(&value, vbuf, vlen);
                        if (bson_iter_init_find(&viter, &value,
                                    "request_id")) {
                            if (BSON_ITER_HOLDS_UTF8(&viter)) {
                                const char *rid =
                                        bson_iter_utf8(&viter, NULL);
                                if (gy_hex_string_valid(rid, 64)) {
                                    cands[token_count].has_locator = 1;
                                    ogs_cpystrn(cands[token_count]
                                            .locator_request_id, rid,
                                            sizeof(cands[token_count]
                                                .locator_request_id));
                                } else {
                                    cands[token_count].locator_bad = 1;
                                }
                            } else {
                                cands[token_count].locator_bad = 1;
                            }
                        }
                        bson_destroy(&value);
                    }
                    token_count++;
                } else {
                    overflow = 1;
                }
            }
        }
        if (bson_iter_init_find(&iter, doc, "renew_discovery")) {
            if (BSON_ITER_HOLDS_DOCUMENT(&iter)) {
                const uint8_t *pbuf = NULL;
                uint32_t plen = 0;
                bson_t pdoc;
                bson_iter_t piter;
                legacy_progress_present = 1;
                bson_iter_document(&iter, &plen, &pbuf);
                bson_init_static(&pdoc, pbuf, plen);
                if (bson_iter_init_find(&piter, &pdoc, "v")) {
                    if (BSON_ITER_HOLDS_NUMBER(&piter) &&
                            bson_iter_as_int64(&piter) ==
                                GY_COMPLETED_RENEW_PROGRESS_VERSION) {
                        int v2ok = 1;
                        int64_t rev = -1;

                        if (bson_iter_init_find(&piter, &pdoc, "rev") &&
                                BSON_ITER_HOLDS_NUMBER(&piter) &&
                                (rev = bson_iter_as_int64(&piter)) >= 0) {
                            /* rev is valid */
                        } else {
                            v2ok = 0;
                        }
                        if (v2ok &&
                                bson_iter_init_find(&piter, &pdoc,
                                    "legacy") &&
                                BSON_ITER_HOLDS_DOCUMENT(&piter)) {
                            bson_iter_t liter;

                            bson_iter_recurse(&piter, &liter);
                            while (bson_iter_next(&liter)) {
                                const char *key = bson_iter_key(&liter);
                                int idx = -1;
                                bson_iter_t titer;
                                bson_t tdoc;
                                const uint8_t *tb = NULL;
                                uint32_t tl = 0;
                                gy_completed_renew_progress_t np;

                                for (i = 0; i < token_count; i++) {
                                    if (strcmp(tokens[i], key) == 0) {
                                        idx = i;
                                        break;
                                    }
                                }
                                if (idx < 0)
                                    continue;
                                if (!BSON_ITER_HOLDS_DOCUMENT(&liter)) {
                                    v2ok = 0;
                                    break;
                                }
                                bson_iter_document(&liter, &tl, &tb);
                                bson_init_static(&tdoc, tb, tl);
                                memset(&np, 0, sizeof(np));
                                np.valid = 1;
                                if (bson_iter_init_find(&titer, &tdoc,
                                            "after_number") &&
                                        BSON_ITER_HOLDS_NUMBER(&titer)) {
                                    np.after_number =
                                            bson_iter_as_int64(&titer);
                                } else v2ok = 0;
                                if (bson_iter_init_find(&titer, &tdoc,
                                            "scanned_total") &&
                                        BSON_ITER_HOLDS_NUMBER(&titer)) {
                                    np.scanned_total =
                                            bson_iter_as_int64(&titer);
                                } else v2ok = 0;
                                if (bson_iter_init_find(&titer, &tdoc,
                                            "returned_total")) {
                                    if (BSON_ITER_HOLDS_NUMBER(&titer))
                                        np.returned_total =
                                            bson_iter_as_int64(&titer);
                                    else
                                        v2ok = 0;
                                }
                                if (bson_iter_init_find(&titer, &tdoc,
                                            "exhausted") &&
                                        BSON_ITER_HOLDS_BOOL(&titer)) {
                                    np.exhausted =
                                        bson_iter_bool(&titer) ? 1 : 0;
                                } else v2ok = 0;
                                if (bson_iter_init_find(&titer, &tdoc,
                                            "rechecks") &&
                                        BSON_ITER_HOLDS_NUMBER(&titer)) {
                                    int64_t rv = bson_iter_as_int64(&titer);
                                    if (rv >= 0 && rv <=
                                            GY_COMPLETED_RENEW_LEGACY_RECHECKS)
                                        np.rechecks = (int)rv;
                                    else
                                        v2ok = 0;
                                } else v2ok = 0;
                                if (bson_iter_init_find(&titer, &tdoc,
                                            "pending_request_id")) {
                                    if (BSON_ITER_HOLDS_UTF8(&titer)) {
                                        const char *rid = bson_iter_utf8(
                                                &titer, NULL);
                                        if (rid[0] &&
                                                !gy_hex_string_valid(rid, 64))
                                            v2ok = 0;
                                        else
                                            ogs_cpystrn(np.pending_request_id,
                                                    rid,
                                                    sizeof(np.pending_request_id));
                                    } else v2ok = 0;
                                }
                                if (np.after_number < 0 || np.after_number >
                                        (int64_t)UINT32_MAX ||
                                        np.scanned_total < 0 ||
                                        np.scanned_total > (int64_t)
                                            GY_COMPLETED_RENEW_LEGACY_CAP ||
                                        np.returned_total < 0 ||
                                        np.returned_total > (int64_t)
                                            GY_COMPLETED_RENEW_LEGACY_CAP)
                                    v2ok = 0;
                                bson_destroy(&tdoc);
                                if (!v2ok)
                                    break;
                                prog[idx] = np;
                            }
                            if (v2ok) {
                                legacy_progress_mode = 2;
                                legacy_progress_rev = rev;
                            } else {
                                legacy_progress_bad = 1;
                            }
                        } else {
                            legacy_progress_bad = 1;
                        }
                    } else {
                        legacy_progress_bad = 1;
                    }
                } else {
                    int have_after = 0, have_total = 0, have_exh = 0;
                    int64_t old_after = 0, old_total = 0;

                    if (bson_iter_init_find(&piter, &pdoc,
                                "after_number") &&
                            BSON_ITER_HOLDS_NUMBER(&piter)) {
                        old_after = bson_iter_as_int64(&piter);
                        if (old_after >= 0 &&
                                old_after <= (int64_t)UINT32_MAX)
                            have_after = 1;
                    }
                    if (bson_iter_init_find(&piter, &pdoc,
                                "scanned_total") &&
                            BSON_ITER_HOLDS_NUMBER(&piter)) {
                        old_total = bson_iter_as_int64(&piter);
                        if (old_total >= 0 && old_total <= (int64_t)
                                GY_COMPLETED_RENEW_LEGACY_CAP +
                                GY_COMPLETED_RENEW_LEGACY_PAGE)
                            have_total = 1;
                    }
                    if (bson_iter_init_find(&piter, &pdoc, "exhausted") &&
                            BSON_ITER_HOLDS_BOOL(&piter)) {
                        have_exh = 1;
                    }
                    if (!have_after || !have_total || !have_exh) {
                        legacy_progress_bad = 1;
                    } else {
                        /* Conservative v1 compatibility: do not trust its
                         * unscoped after cursor, and charge its already spent
                         * budget against every current legacy token.  Resume
                         * from row zero within the remaining v2 cap. */
                        int64_t charge = old_total;
                        if (charge > GY_COMPLETED_RENEW_LEGACY_CAP)
                            charge = GY_COMPLETED_RENEW_LEGACY_CAP;
                        legacy_progress_mode = 1;
                        for (i = 0; i < token_count; i++) {
                            if (cands[i].has_locator ||
                                    cands[i].locator_bad)
                                continue;
                            memset(&prog[i], 0, sizeof(prog[i]));
                            prog[i].valid = 1;
                            prog[i].after_number = 0;
                            prog[i].scanned_total = charge;
                            prog[i].returned_total = charge;
                            prog[i].exhausted = 0;
                            prog[i].rechecks = 0;
                        }
                    }
                }
                bson_destroy(&pdoc);
            } else {
                legacy_progress_bad = 1;
            }
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] completed renew recovery session read failed: %s",
                error.message);
        pending = 1;
        goto unlock_done;
    }
    mongoc_cursor_destroy(cursor);
    cursor = NULL;
    bson_destroy(query);
    query = NULL;
    bson_destroy(opts);
    opts = NULL;

    if (!found_session) {
        pending = 1;
        goto unlock_done;
    }
    if (strcmp(s_imsi, imsi) != 0 || strcmp(s_apn, apn) != 0) {
        ogs_warn("[ocs] completed renew recovery session identity mismatch "
                 "session=%s imsi=%s/%s apn=%s/%s",
                session_id, s_imsi, imsi, s_apn, apn);
        pending = 1;
        goto unlock_done;
    }
    if (map_count == 0 && admission_count == 0) {
        ogs_info("[ocs] completed renew recovery: no-op "
                 "reason=no-residual-admission session=%s", session_id);
        rc = OGS_OK;
        goto unlock_done_rc;
    }
    if (!count_present || admission_count != map_count || overflow ||
            strcmp(state, "active") != 0) {
        ogs_warn("[ocs] completed renew recovery unsafe session state "
                 "session=%s state=%s count=%d/%d overflow=%d",
                session_id, state[0] ? state : "missing",
                admission_count, map_count, overflow);
        pending = 1;
        goto unlock_done;
    }

    for (i = 0; i < token_count; i++) {
        if (!cands[i].has_locator && !cands[i].locator_bad)
            legacy_count++;
    }

    if (only_request_id) {
        /* Exact completed-update replay: one point read by request id. */
        for (i = 0; i < token_count; i++) {
            if (cands[i].has_locator &&
                    strcmp(cands[i].locator_request_id,
                        only_request_id) != 0)
                cands[i].locator_bad = 1;
        }
        query = BCON_NEW("_id", BCON_UTF8(only_request_id),
                "session_id", BCON_UTF8(session_id),
                "imsi", BCON_UTF8(imsi),
                "apn", BCON_UTF8(apn));
        opts = BCON_NEW("limit", BCON_INT64(2));
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.outcome,
                query, opts, NULL);
        while (mongoc_cursor_next(cursor, &doc))
            gy_completed_renew_apply_outcome(doc,
                    imsi, session_id, apn,
                    token_count, tokens, cands, 0);
        if (mongoc_cursor_error(cursor, &error)) {
            ogs_error("[ocs] completed renew recovery outcome read failed: "
                    "%s", error.message);
            pending = 1;
            goto unlock_done;
        }
        mongoc_cursor_destroy(cursor);
        cursor = NULL;
        bson_destroy(query);
        query = NULL;
        bson_destroy(opts);
        opts = NULL;
    } else {
        /*
         * New tokens carry an immutable owner request_id: one exact _id read
         * per token, independent of the number of historical outcomes.  A
         * malformed or inconsistent locator is a conflict, never a fallback.
         */
        for (i = 0; i < token_count; i++) {
            int found_outcome = 0;

            if (!cands[i].has_locator)
                continue;
            if (cands[i].locator_bad) {
                ogs_warn("[ocs] completed renew recovery: locator-mismatch "
                         "session=%s admission=%s reason=malformed",
                        session_id, tokens[i]);
                continue;
            }
            query = BCON_NEW("_id", BCON_UTF8(cands[i].locator_request_id),
                    "session_id", BCON_UTF8(session_id),
                    "imsi", BCON_UTF8(imsi),
                    "apn", BCON_UTF8(apn));
            opts = BCON_NEW("limit", BCON_INT64(2));
            cursor = mongoc_collection_find_with_opts(
                    (mongoc_collection_t *)db_state.collection.outcome,
                    query, opts, NULL);
            while (mongoc_cursor_next(cursor, &doc)) {
                found_outcome++;
                if (found_outcome == 1)
                    gy_completed_renew_apply_outcome(doc,
                            imsi, session_id, apn,
                            token_count, tokens, cands, 0);
            }
            if (mongoc_cursor_error(cursor, &error)) {
                ogs_error("[ocs] completed renew recovery: db-outcome-"
                        "uncertain session=%s admission=%s error=%s",
                        session_id, tokens[i], error.message);
                pending = 1;
                goto unlock_done;
            }
            mongoc_cursor_destroy(cursor);
            cursor = NULL;
            bson_destroy(query);
            query = NULL;
            bson_destroy(opts);
            opts = NULL;
            if (found_outcome != 1 || !cands[i].have_candidate) {
                cands[i].locator_bad = 1;
                ogs_warn("[ocs] completed renew recovery: locator-mismatch "
                         "session=%s admission=%s request=%s found=%d",
                        session_id, tokens[i],
                        cands[i].locator_request_id, found_outcome);
            } else {
                ogs_info("[ocs] completed renew recovery: locator-exact "
                         "session=%s admission=%s request=%s",
                        session_id, tokens[i],
                        cands[i].locator_request_id);
            }
        }

        /*
         * Legacy tokens (at/instance only) own independent bounded cursors,
         * keyed by the exact canonical admission token.  Discovered exact
         * owners are persisted as pending_request_id hints before proof or
         * release so a subsequent retry never skips an unretired row.  A
         * request shares 128 reserved row reads across all legacy tokens;
         * each token has a cumulative cap of 4096 reserved reads.
         */
        if (legacy_count > 0) {
            int request_reserved = 0;
            int request_returned = 0;
            int request_pages = 0;
            int token_i;

            if (legacy_progress_bad) {
                legacy_failed = 1;
                legacy_fail_reason = "state-conflict";
            }
            if (!legacy_failed) {
                /* First recheck already discovered exact hints; a point read
                 * is charge-free but bounded by the token count. */
                for (token_i = 0; token_i < token_count; token_i++) {
                    if (cands[token_i].has_locator ||
                            cands[token_i].locator_bad ||
                            !prog[token_i].pending_request_id[0])
                        continue;
                    {
                        int on = gy_completed_renew_read_outcome_id(
                                imsi, session_id, apn,
                                prog[token_i].pending_request_id,
                                token_count, tokens, cands, 1);
                        if (on < 0) {
                            legacy_failed = 1;
                            legacy_fail_reason = "db-outcome-uncertain";
                            break;
                        }
                    }
                }
            }
            if (!legacy_failed) {
                for (token_i = 0;
                        token_i < token_count && !legacy_failed;
                        token_i++) {
                    if (cands[token_i].has_locator ||
                            cands[token_i].locator_bad ||
                            cands[token_i].have_candidate ||
                            prog[token_i].pending_request_id[0])
                        continue;

                    if (prog[token_i].exhausted) {
                        if (prog[token_i].rechecks <
                                GY_COMPLETED_RENEW_LEGACY_RECHECKS &&
                                prog[token_i].scanned_total <
                                GY_COMPLETED_RENEW_LEGACY_CAP) {
                            /* One controlled recheck pass from row zero for
                             * late-arriving evidence behind an exhausted
                             * cursor.  The cumulative scan budget is not
                             * reset: the recheck charges the same token. */
                            prog[token_i].after_number = 0;
                            prog[token_i].exhausted = 0;
                            prog[token_i].rechecks++;
                        } else {
                            if (prog[token_i].scanned_total >=
                                    GY_COMPLETED_RENEW_LEGACY_CAP)
                                legacy_scan_cap = 1;
                            else
                                legacy_recheck_stalled = 1;
                            continue;
                        }
                    }
                    if (prog[token_i].scanned_total >=
                            GY_COMPLETED_RENEW_LEGACY_CAP) {
                        legacy_scan_cap = 1;
                        continue;
                    }

                    while (!legacy_failed &&
                            request_reserved <
                                GY_COMPLETED_RENEW_LEGACY_BUDGET &&
                            !prog[token_i].exhausted &&
                            !cands[token_i].have_candidate) {
                        int64_t allowed_i;
                        int allowed;
                        int page_n = 0;
                        int64_t max_num;
                        int j;

                        allowed_i = GY_COMPLETED_RENEW_LEGACY_PAGE;
                        if (GY_COMPLETED_RENEW_LEGACY_BUDGET -
                                request_reserved < allowed_i)
                            allowed_i = GY_COMPLETED_RENEW_LEGACY_BUDGET -
                                request_reserved;
                        if (GY_COMPLETED_RENEW_LEGACY_CAP -
                                prog[token_i].scanned_total < allowed_i)
                            allowed_i = GY_COMPLETED_RENEW_LEGACY_CAP -
                                prog[token_i].scanned_total;
                        if (allowed_i <= 0)
                            break;
                        allowed = (int)allowed_i;

                        /* Charge the complete query limit durably before
                         * issuing the page read.  A crash or lost response
                         * can only consume more budget, never refund it. */
                        prog[token_i].scanned_total += allowed;
                        if (gy_persist_completed_renew_progress_locked(
                                    session_id, tokens[token_i],
                                    legacy_progress_mode,
                                    legacy_progress_rev, token_count,
                                    tokens, cands, prog,
                                    &legacy_progress_rev,
                                    timestamp) != OGS_OK) {
                            legacy_failed = 1;
                            legacy_progress_failed = 1;
                            legacy_fail_reason = "progress-write-uncertain";
                            break;
                        }
                        legacy_progress_mode = 2;

                        max_num = prog[token_i].after_number;
                        query = BCON_NEW(
                                "session_id", BCON_UTF8(session_id),
                                "apn", BCON_UTF8(apn),
                                "grant_cc_request_type",
                                    BCON_UTF8("UPDATE"),
                                "grant_cc_request_number", "{", "$gt",
                                    BCON_INT64(prog[token_i].after_number),
                                    "}",
                                "imsi", BCON_UTF8(imsi));
                        opts = BCON_NEW(
                                "sort", "{", "grant_cc_request_number",
                                    BCON_INT32(1), "}",
                                "limit", BCON_INT64(allowed),
                                "hint", "{",
                                    "session_id", BCON_INT32(1),
                                    "apn", BCON_INT32(1),
                                    "grant_cc_request_type", BCON_INT32(1),
                                    "grant_cc_request_number", BCON_INT32(1),
                                "}");
                        cursor = mongoc_collection_find_with_opts(
                                (mongoc_collection_t *)
                                    db_state.collection.reservation,
                                query, opts, NULL);
                        while (mongoc_cursor_next(cursor, &doc)) {
                            int64_t num = gy_int(doc,
                                    "grant_cc_request_number", -1);
                            int row_valid = 1;
                            char r_imsi[32] = "";
                            char r_session[256] = "";
                            char r_apn[101] = "";

                            page_n++;
                            if (num >= 1 && num <= UINT32_MAX &&
                                    num > max_num)
                                max_num = num;
                            if (num < 1 || num > UINT32_MAX)
                                row_valid = 0;
                            gy_str(doc, "imsi", r_imsi, sizeof(r_imsi));
                            gy_str(doc, "session_id", r_session,
                                    sizeof(r_session));
                            gy_str(doc, "apn", r_apn, sizeof(r_apn));
                            if (strcmp(r_imsi, imsi) != 0 ||
                                    strcmp(r_session, session_id) != 0 ||
                                    strcmp(r_apn, apn) != 0)
                                row_valid = 0;
                            if (!row_valid)
                                continue;
                            {
                                char reqid[OCS_GY_OUTCOME_ID_LEN];
                                int on;

                                if (ocs_gy_request_id(imsi, session_id,
                                            2, (uint32_t)num, reqid) != 0)
                                    continue;
                                on = gy_completed_renew_read_outcome_id(
                                        imsi, session_id, apn, reqid,
                                        token_count, tokens, cands, 1);
                                if (on < 0) {
                                    legacy_failed = 1;
                                    legacy_fail_reason =
                                        "db-outcome-uncertain";
                                    ogs_error("[ocs] completed renew "
                                            "recovery: legacy outcome "
                                            "read failed session=%s "
                                            "error=db-outcome-uncertain",
                                            session_id);
                                    break;
                                }
                            }
                        }
                        if (mongoc_cursor_error(cursor, &error) &&
                                !legacy_failed) {
                            legacy_failed = 1;
                            legacy_fail_reason = "index-unavailable";
                            ogs_warn("[ocs] completed renew recovery: "
                                    "legacy-discovery-pending "
                                    "reason=index-unavailable session=%s "
                                    "error=%s", session_id,
                                    error.message);
                        }
                        mongoc_cursor_destroy(cursor);
                        cursor = NULL;
                        bson_destroy(query);
                        query = NULL;
                        bson_destroy(opts);
                        opts = NULL;
                        request_reserved += allowed;
                        request_returned += page_n;
                        request_pages++;
                        if (legacy_failed)
                            break;

                        prog[token_i].returned_total += page_n;
                        prog[token_i].after_number = max_num;
                        if (page_n < allowed)
                            prog[token_i].exhausted = 1;
                        /* Persist every discovered owner hint together with
                         * the advanced cursor before proof/retirement. */
                        for (j = 0; j < token_count; j++) {
                            if (cands[j].has_locator ||
                                    cands[j].locator_bad)
                                continue;
                            if (cands[j].have_candidate &&
                                    !prog[j].pending_request_id[0])
                                ogs_cpystrn(prog[j].pending_request_id,
                                        cands[j].request_id,
                                        sizeof(prog[j].pending_request_id));
                        }
                        if (gy_persist_completed_renew_progress_locked(
                                    session_id, tokens[token_i],
                                    legacy_progress_mode,
                                    legacy_progress_rev, token_count,
                                    tokens, cands, prog,
                                    &legacy_progress_rev,
                                    timestamp) != OGS_OK) {
                            legacy_failed = 1;
                            legacy_progress_failed = 1;
                            legacy_fail_reason = "progress-write-uncertain";
                            break;
                        }
                        if (allowed < GY_COMPLETED_RENEW_LEGACY_PAGE)
                            break;
                    }
                }
            }

            legacy_after = 0;
            legacy_total = 0;
            legacy_exhausted = 0;
            {
                int remaining = 0;
                int cap_or_stall = 0;

                for (i = 0; i < token_count; i++) {
                    int has_more;

                    if (cands[i].has_locator || cands[i].locator_bad)
                        continue;
                    if (prog[i].after_number > legacy_after)
                        legacy_after = prog[i].after_number;
                    legacy_total += prog[i].scanned_total;
                    if (prog[i].scanned_total >=
                            GY_COMPLETED_RENEW_LEGACY_CAP) {
                        legacy_scan_cap = 1;
                        cap_or_stall = 1;
                    }
                    if (prog[i].exhausted) {
                        if (prog[i].rechecks >=
                                GY_COMPLETED_RENEW_LEGACY_RECHECKS)
                            legacy_recheck_stalled = 1;
                        else
                            legacy_exhausted = 1;
                    }
                    if (cands[i].have_candidate)
                        continue;
                    remaining++;
                    has_more = prog[i].scanned_total <
                            GY_COMPLETED_RENEW_LEGACY_CAP &&
                        prog[i].pending_request_id[0] == 0 &&
                        !prog[i].exhausted;
                    if (has_more && !legacy_failed)
                        legacy_budget_hit = 1;
                    if (!has_more && !legacy_progress_failed) {
                        /* no extra query is issued for terminal progress */
                        cap_or_stall = 1;
                    }
                    (void)has_more;
                }
                if (remaining > 0 && legacy_progress_failed)
                    legacy_budget_hit = 0;
                if (remaining == 0)
                    legacy_budget_hit = 0;
                if (legacy_recheck_stalled)
                    cap_or_stall = 1;
                (void)cap_or_stall;
                if (legacy_failed) {
                    ogs_warn("[ocs] completed renew recovery: legacy-"
                            "discovery-pending reason=%s session=%s "
                            "after=%lld scanned=%lld",
                            legacy_fail_reason ? legacy_fail_reason :
                                "unknown", session_id,
                            (long long)legacy_after,
                            (long long)legacy_total);
                } else {
                    ogs_info("[ocs] completed renew recovery: legacy-"
                            "discovery session=%s after=%lld scanned=%lld "
                            "rows=%d reserved=%d exhausted=%d budget=%d "
                            "cap=%d rechecks-stalled=%d pages=%d "
                            "remaining=%d",
                            session_id, (long long)legacy_after,
                            (long long)legacy_total, request_returned,
                            request_reserved,
                            legacy_exhausted ? 1 : 0,
                            legacy_budget_hit ? 1 : 0,
                            legacy_scan_cap ? 1 : 0,
                            legacy_recheck_stalled ? 1 : 0,
                            request_pages, remaining);
                    if (legacy_budget_hit)
                        ogs_warn("[ocs] completed renew recovery: legacy-"
                                "discovery-pending reason=budget-exhausted "
                                "session=%s after=%lld scanned=%lld",
                                session_id, (long long)legacy_after,
                                (long long)legacy_total);
                    if (legacy_scan_cap)
                        ogs_warn("[ocs] completed renew recovery: legacy-"
                                "discovery-pending reason=cap-exhausted "
                                "session=%s after=%lld scanned=%lld",
                                session_id, (long long)legacy_after,
                                (long long)legacy_total);
                    if ((legacy_exhausted ||
                            legacy_recheck_stalled) && remaining > 0)
                        ogs_info("[ocs] completed renew recovery: legacy-"
                                "discovery-pending reason=exhausted-no-owner "
                                "session=%s after=%lld scanned=%lld",
                                session_id, (long long)legacy_after,
                                (long long)legacy_total);
                }
                for (i = 0; i < token_count; i++) {
                    if (cands[i].has_locator || cands[i].locator_bad)
                        continue;
                    ogs_info("[ocs] completed renew recovery: "
                            "legacy-token-progress session=%s admission=%s "
                            "after=%lld scanned=%lld returned=%lld "
                            "exhausted=%d rechecks=%d pending-hint=%d",
                            session_id, tokens[i],
                            (long long)prog[i].after_number,
                            (long long)prog[i].scanned_total,
                            (long long)prog[i].returned_total,
                            prog[i].exhausted ? 1 : 0,
                            prog[i].rechecks,
                            prog[i].pending_request_id[0] ? 1 : 0);
                }
            }
            if (legacy_failed && !legacy_progress_failed) {
                /* Other tokens with durable candidates may still be
                 * proven below; a legacy token without one stays pending. */
                pending = 1;
            }
        }
    }

    for (i = 0; i < token_count; i++) {
        char source_token[25] = "";
        int vrc;

        if (cands[i].locator_bad) {
            ogs_warn("[ocs] completed renew recovery: locator-mismatch "
                     "pending session=%s admission=%s request=%s",
                    session_id, tokens[i],
                    cands[i].locator_request_id);
            pending = 1;
            continue;
        }
        if (!cands[i].have_candidate) {
            if (!cands[i].has_locator) {
                if (legacy_failed)
                    ogs_warn("[ocs] completed renew recovery: legacy-"
                            "discovery-pending reason=%s session=%s "
                            "admission=%s (left untouched)",
                            legacy_fail_reason ? legacy_fail_reason :
                                "unknown", session_id, tokens[i]);
                else if (legacy_budget_hit || legacy_scan_cap ||
                        legacy_exhausted)
                    ogs_info("[ocs] completed renew recovery: legacy-"
                            "discovery-pending reason=%s session=%s "
                            "admission=%s (left untouched)",
                            legacy_scan_cap ? "scan-cap-exhausted" :
                            legacy_budget_hit ? "budget-exhausted" :
                                "exhausted-no-owner",
                            session_id, tokens[i]);
                else
                    ogs_info("[ocs] completed renew recovery: other-owner/"
                            "missing-proof session=%s admission=%s "
                            "(left untouched)", session_id, tokens[i]);
            } else {
                ogs_info("[ocs] completed renew recovery: other-owner/"
                        "missing-proof session=%s admission=%s "
                        "(left untouched)", session_id, tokens[i]);
            }
            pending = 1;
            continue;
        }
        if (cands[i].ambiguous) {
            ogs_warn("[ocs] completed renew recovery: mismatch ambiguous "
                     "completed owner session=%s admission=%s",
                    session_id, tokens[i]);
            pending = 1;
            continue;
        }
        if (!cands[i].has_locator && legacy_progress_failed) {
            ogs_warn("[ocs] completed renew recovery: legacy-progress-"
                     "uncertain pending session=%s admission=%s",
                    session_id, tokens[i]);
            pending = 1;
            continue;
        }
        if (ocs_fault_test_point("completed-renew-before-proof")) {
            ogs_warn("[ocs] completed renew recovery: fault before proof "
                     "pending session=%s admission=%s",
                    session_id, tokens[i]);
            pending = 1;
            continue;
        }
        vrc = gy_completed_renew_proof_locked(imsi, session_id, apn,
                &cands[i], source_token);
        if (vrc != OGS_OK) {
            ogs_warn("[ocs] completed renew recovery: pending/mismatch "
                     "session=%s admission=%s request=%s rc=%d",
                    session_id, tokens[i], cands[i].request_id, vrc);
            pending = 1;
            continue;
        }
        ogs_cpystrn(verified[verified_n], tokens[i], 25);
        verified_n++;
        ogs_info("[ocs] completed renew recovery: proof-verified "
                 "session=%s admission=%s request=%s source=%s op=%s",
                session_id, tokens[i], cands[i].request_id, source_token,
                cands[i].operation_id);
    }
    if (pending)
        ogs_info("[ocs] completed renew recovery: partial session=%s "
                 "tokens=%d verified=%d", session_id, token_count,
                verified_n);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    for (i = 0; i < verified_n; i++) {
        if (ocs_fault_test_point(
                    "completed-renew-before-admission-release")) {
            ogs_warn("[ocs] completed renew recovery: fault before "
                    "admission release session=%s admission=%s",
                    session_id, verified[i]);
            pending = 1;
            continue;
        }
        if (ocs_db_session_release_admission(session_id, verified[i]) !=
                OGS_OK) {
            ogs_error("[ocs] completed renew recovery: admission release "
                      "failed session=%s admission=%s",
                    session_id, verified[i]);
            pending = 1;
            continue;
        }
        if (ocs_fault_test_point(
                    "completed-renew-after-admission-release")) {
            ogs_warn("[ocs] completed renew recovery: fault after "
                    "admission release session=%s admission=%s",
                    session_id, verified[i]);
            pending = 1;
            continue;
        }
        ogs_info("[ocs] completed renew recovery: retired "
                 "session=%s admission=%s",
                session_id, verified[i]);
    }

    /* Re-read the exact residual admission state after any retirement. */
    ogs_thread_mutex_lock(&ctx->db_lock);
    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, opts, NULL);
    map_count = 0;
    admission_count = 0;
    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "admission_count") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
            admission_count = (int)bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "admissions") &&
                BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            bson_iter_t sub;

            bson_iter_recurse(&iter, &sub);
            while (bson_iter_next(&sub))
                map_count++;
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        pending = 1;
    }
    mongoc_cursor_destroy(cursor);
    cursor = NULL;
    bson_destroy(query);
    query = NULL;
    bson_destroy(opts);
    opts = NULL;
    if (admission_count != 0 || map_count != 0)
        pending = 1;
    rc = pending ? OCS_DB_SETTLE_RECOVERY_PENDING : OGS_OK;
    if (rc == OGS_OK) {
        if (legacy_progress_present || legacy_progress_mode != 0) {
            query = BCON_NEW("session_id", BCON_UTF8(session_id));
            update = BCON_NEW("$unset", "{", "renew_discovery", "", "}");
            (void)ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.session,
                    query, update, &error);
            bson_destroy(query);
            query = NULL;
            bson_destroy(update);
            update = NULL;
        }
        ogs_info("[ocs] completed renew recovery: no residual admission "
                 "token session=%s", session_id);
    }
    goto unlock_done_rc;

unlock_done:
    rc = pending ? OCS_DB_SETTLE_RECOVERY_PENDING : OGS_OK;
unlock_done_rc:
    if (cursor) mongoc_cursor_destroy(cursor);
    if (query) bson_destroy(query);
    if (opts) bson_destroy(opts);
    if (update) bson_destroy(update);
    if (ctx) ogs_thread_mutex_unlock(&ctx->db_lock);
    return rc;
}

/* Find a terminal reservation settlement carrying this exact operation id. */
static int gy_find_settled_operation_locked(const char *imsi,
        const char *session_id, const char *apn, const char *service_key,
        const char *operation_id, const char *usage_fingerprint,
        char out_token[25], char out_state[24])
{
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char found_id[65] = "";
    char found_fp[65] = "";
    char found_state[24] = "";
    char state[24] = "";
    int rc = 0;

    if (out_token) out_token[0] = '\0';
    if (out_state) out_state[0] = '\0';
    if (!operation_id || !operation_id[0])
        return 0;

    if (service_key && service_key[0]) {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "session_id", BCON_UTF8(session_id),
                "apn", BCON_UTF8(apn),
                "service_key", BCON_UTF8(service_key),
                "settle_operation_id", BCON_UTF8(operation_id),
                "state", "{", "$in", "[",
                    BCON_UTF8("settled"), BCON_UTF8("released"),
                    BCON_UTF8("closed"), "]", "}");
    } else {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "session_id", BCON_UTF8(session_id),
                "apn", BCON_UTF8(apn),
                "settle_operation_id", BCON_UTF8(operation_id),
                "state", "{", "$in", "[",
                    BCON_UTF8("settled"), BCON_UTF8("released"),
                    BCON_UTF8("closed"), "]", "}");
    }
    opts = BCON_NEW("limit", BCON_INT64(1),
            "sort", "{", "settled_at", BCON_INT32(-1), "}");
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "settle_usage_fingerprint") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(found_fp, bson_iter_utf8(&iter, NULL),
                    sizeof(found_fp));
        if (bson_iter_init_find(&iter, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(found_state, bson_iter_utf8(&iter, NULL),
                    sizeof(found_state));
        if (bson_iter_init_find(&iter, doc, "settle_state") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(state, bson_iter_utf8(&iter, NULL), sizeof(state));
        found_id[0] = '1';
        if (usage_fingerprint && usage_fingerprint[0] &&
            strcmp(found_fp, usage_fingerprint) != 0)
            rc = -2;
        else if (strcmp(state, "settled") != 0)
            rc = 0;
        else
            rc = 1;
        if (rc == 1) {
            if (bson_iter_init_find(&iter, doc, "_id") &&
                BSON_ITER_HOLDS_OID(&iter)) {
                char tmp[25];
                bson_oid_to_string(bson_iter_oid(&iter), tmp);
                if (out_token) ogs_cpystrn(out_token, tmp, 25);
            }
            if (out_state) ogs_cpystrn(out_state, found_state, 24);
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] settle identity lookup failed: %s", error.message);
        rc = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    (void)found_id;
    return rc;
}

/* Find a settled termination hold source carrying this operation id. */
static int gy_find_hold_source_locked(const char *imsi, const char *session_id,
        const char *apn, const char *service_key,
        const char *operation_id, const char *usage_fingerprint,
        int64_t *held, char out_target[25])
{
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char found_fp[65] = "";
    int rc = 0;

    if (held) *held = 0;
    if (out_target) out_target[0] = '\0';
    if (!operation_id || !operation_id[0])
        return 0;
    if (service_key && service_key[0]) {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "session_id", BCON_UTF8(session_id),
                "apn", BCON_UTF8(apn),
                "service_key", BCON_UTF8(service_key),
                "hold_operation_id", BCON_UTF8(operation_id),
                "state", BCON_UTF8("settled"));
    } else {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "session_id", BCON_UTF8(session_id),
                "apn", BCON_UTF8(apn),
                "hold_operation_id", BCON_UTF8(operation_id),
                "state", BCON_UTF8("settled"));
    }
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "hold_usage_fingerprint") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(found_fp, bson_iter_utf8(&iter, NULL),
                    sizeof(found_fp));
        if (usage_fingerprint && usage_fingerprint[0] &&
            strcmp(found_fp, usage_fingerprint) != 0) {
            rc = -2;
        } else {
            if (held && bson_iter_init_find(&iter, doc, "held_octets") &&
                BSON_ITER_HOLDS_NUMBER(&iter))
                *held = bson_iter_as_int64(&iter);
            if (out_target &&
                bson_iter_init_find(&iter, doc,
                    "hold_target_reservation_id") &&
                BSON_ITER_HOLDS_UTF8(&iter))
                ogs_cpystrn(out_target, bson_iter_utf8(&iter, NULL), 25);
            rc = 1;
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] hold identity lookup failed: %s", error.message);
        rc = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    return rc;
}

/* Create (idempotently) the HOLD reservation for remaining entitlement. */
static int gy_ensure_hold_reservation_locked(const char *imsi,
        const char *source_token, const char *hold_target_hex, int64_t held,
        const char *operation_id, const char *usage_fingerprint,
        int64_t source_used, int64_t source_reserved,
        const char *timestamp)
{
    bson_oid_t oid;
    bson_oid_t source_oid;
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int found = 0;

    if (held <= 0 || !hold_target_hex || !hold_target_hex[0])
        return OGS_OK;
    if (!bson_oid_is_valid(hold_target_hex, (uint32_t)strlen(hold_target_hex)) ||
        !bson_oid_is_valid(source_token, (uint32_t)strlen(source_token))) {
        ogs_error("[ocs] hold target identity invalid source=%s target=%s",
                source_token ? source_token : "",
                hold_target_hex ? hold_target_hex : "");
        return OGS_ERROR;
    }
    bson_oid_init_from_string(&oid, hold_target_hex);
    bson_oid_init_from_string(&source_oid, source_token);

    query = BCON_NEW("_id", BCON_OID(&oid));
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        char src[25] = "";
        char op[65] = "";
        int64_t reserved = 0;
        found = 1;
        if (bson_iter_init_find(&iter, doc, "hold_source_reservation_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(src, bson_iter_utf8(&iter, NULL), sizeof(src));
        if (bson_iter_init_find(&iter, doc, "hold_operation_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(op, bson_iter_utf8(&iter, NULL), sizeof(op));
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            reserved = bson_iter_as_int64(&iter);
        if (reserved != held || strcmp(src, source_token) != 0 ||
            strcmp(op, operation_id ? operation_id : "") != 0) {
            ogs_error("[ocs] hold reservation mismatch target=%s "
                      "reserved=%ld/%ld source=%s/%s op=%s/%s",
                    hold_target_hex, (long)reserved, (long)held,
                    src, source_token, op, operation_id ? operation_id : "");
            found = -1;
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] hold reservation read failed: %s", error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    if (found == 1)
        return OGS_OK;
    if (found < 0)
        return OGS_ERROR;

    /* Re-read the source reservation for service metadata. */
    {
        char session_id[256] = "";
        char apn[101] = "";
        char service_key[161] = "";
        char charging_type[32] = "data_volume";
        char tariff_rule_id[65] = "";
        int64_t rating_group = 0;
        int64_t service_identifier = 0;
        int rg_present = 0;
        int si_present = 0;
        int validity_time = 0;

        query = BCON_NEW("_id", BCON_OID(&source_oid));
        opts = BCON_NEW("limit", BCON_INT64(1));
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, opts, NULL);
        if (!mongoc_cursor_next(cursor, &doc)) {
            mongoc_cursor_destroy(cursor);
            bson_destroy(query);
            bson_destroy(opts);
            ogs_error("[ocs] hold source reservation missing source=%s",
                    source_token);
            return OGS_ERROR;
        }
        if (bson_iter_init_find(&iter, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(session_id, bson_iter_utf8(&iter, NULL),
                    sizeof(session_id));
        if (bson_iter_init_find(&iter, doc, "apn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(apn, bson_iter_utf8(&iter, NULL), sizeof(apn));
        if (bson_iter_init_find(&iter, doc, "service_key") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(service_key, bson_iter_utf8(&iter, NULL),
                    sizeof(service_key));
        if (bson_iter_init_find(&iter, doc, "charging_type") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(charging_type, bson_iter_utf8(&iter, NULL),
                    sizeof(charging_type));
        if (bson_iter_init_find(&iter, doc, "tariff_rule_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(tariff_rule_id, bson_iter_utf8(&iter, NULL),
                    sizeof(tariff_rule_id));
        if (bson_iter_init_find(&iter, doc, "rating_group") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            rating_group = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "service_identifier") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            service_identifier = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "rating_group_present") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            rg_present = bson_iter_bool(&iter) ? 1 : 0;
        else if (bson_iter_init_find(&iter, doc, "rating_group_present") &&
                 BSON_ITER_HOLDS_NUMBER(&iter))
            rg_present = (int)bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "service_identifier_present") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            si_present = bson_iter_bool(&iter) ? 1 : 0;
        else if (bson_iter_init_find(&iter, doc, "service_identifier_present") &&
                 BSON_ITER_HOLDS_NUMBER(&iter))
            si_present = (int)bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "validity_time") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            validity_time = (int)bson_iter_as_int64(&iter);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);

        {
            bson_t *h = BCON_NEW(
                    "_id", BCON_OID(&oid),
                    "session_id", BCON_UTF8(session_id),
                    "imsi", BCON_UTF8(imsi),
                    "apn", BCON_UTF8(apn),
                    "service_key", BCON_UTF8(service_key),
                    "charging_type", BCON_UTF8(charging_type[0] ?
                        charging_type : "data_volume"),
                    "grant_cc_request_type", BCON_UTF8("HOLD"),
                    "grant_cc_request_number", BCON_INT32(0),
                    "reserved_octets", BCON_INT64(held),
                    "used_octets", BCON_INT64(0),
                    "released_octets", BCON_INT64(0),
                    "overuse_octets", BCON_INT64(0),
                    "result_code", BCON_INT32(2001),
                    "granted_octets", BCON_INT64(held),
                    "validity_time", BCON_INT32(validity_time),
                    "final_unit", BCON_BOOL(true),
                    "final_unit_action", BCON_INT32(0),
                    "rating_group", BCON_INT64(rating_group),
                    "service_identifier", BCON_INT64(service_identifier),
                    "rating_group_present",
                        BCON_BOOL(rg_present ? true : false),
                    "service_identifier_present",
                        BCON_BOOL(si_present ? true : false),
                    "tariff_rule_id", BCON_UTF8(tariff_rule_id),
                    "state", BCON_UTF8("active"),
                    "created_at", BCON_UTF8(timestamp),
                    "updated_at", BCON_UTF8(timestamp),
                    "settled_at", BCON_NULL,
                    "closed_at", BCON_NULL,
                    "hold_state", BCON_UTF8("awaiting_final_usage"),
                    "hold_source_reservation_id", BCON_UTF8(source_token),
                    "hold_operation_id",
                        BCON_UTF8(operation_id ? operation_id : ""),
                    "hold_usage_fingerprint",
                        BCON_UTF8(usage_fingerprint ? usage_fingerprint : ""),
                    "hold_source_used_octets", BCON_INT64(source_used),
                    "hold_source_reserved_octets",
                        BCON_INT64(source_reserved),
                    "hold_remaining_octets", BCON_INT64(held));

            if (!mongoc_collection_insert(
                        (mongoc_collection_t *)db_state.collection.reservation,
                        MONGOC_INSERT_NONE, h, NULL, &error)) {
                bson_destroy(h);
                if (error.code == MONGOC_ERROR_DUPLICATE_KEY)
                    return gy_ensure_hold_reservation_locked(imsi,
                            source_token, hold_target_hex, held,
                            operation_id, usage_fingerprint,
                            source_used, source_reserved, timestamp);
                ogs_error("[ocs] hold reservation insert failed: %s",
                        error.message);
                return OGS_ERROR;
            }
            bson_destroy(h);
        }
        ogs_info("[ocs] hold reservation created source=%s target=%s "
                 "held=%ld source_used=%ld source_reserved=%ld op=%s",
                source_token, hold_target_hex, (long)held,
                (long)source_used, (long)source_reserved,
                operation_id ? operation_id : "");
    }
    return OGS_OK;
}

/* Create (idempotently) the active renewal reservation carrying the old
 * remainder plus any genuinely available new grant. */
static int gy_ensure_renew_reservation_locked(const char *imsi,
        const char *source_token, const char *target_hex,
        int64_t target_reserved, int64_t granted, int64_t carried,
        const char *operation_id, const char *usage_fingerprint,
        const ocs_db_renew_request_t *req,
        int64_t source_used, int64_t source_reserved,
        const char *timestamp)
{
    bson_oid_t oid;
    bson_oid_t source_oid;
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    int found = 0;

    if (target_reserved <= 0 || !target_hex || !target_hex[0])
        return OGS_OK;
    if (!bson_oid_is_valid(target_hex, (uint32_t)strlen(target_hex)) ||
        !bson_oid_is_valid(source_token, (uint32_t)strlen(source_token))) {
        ogs_error("[ocs] renew target identity invalid source=%s target=%s",
                source_token ? source_token : "",
                target_hex ? target_hex : "");
        return OGS_ERROR;
    }
    bson_oid_init_from_string(&oid, target_hex);
    bson_oid_init_from_string(&source_oid, source_token);

    query = BCON_NEW("_id", BCON_OID(&oid));
    opts = BCON_NEW("limit", BCON_INT64(1));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        char src[25] = "";
        char op[65] = "";
        int64_t reserved = 0;
        int64_t doc_granted = 0;
        int64_t doc_carried = 0;
        found = 1;
        if (bson_iter_init_find(&iter, doc, "renew_source_reservation_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(src, bson_iter_utf8(&iter, NULL), sizeof(src));
        if (bson_iter_init_find(&iter, doc, "renew_operation_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(op, bson_iter_utf8(&iter, NULL), sizeof(op));
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            reserved = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "granted_octets") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            doc_granted = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "carried_octets") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            doc_carried = bson_iter_as_int64(&iter);
        if (reserved != target_reserved || doc_granted != granted ||
            doc_carried != carried || strcmp(src, source_token) != 0 ||
            strcmp(op, operation_id ? operation_id : "") != 0) {
            ogs_error("[ocs] renew reservation mismatch target=%s "
                      "reserved=%ld/%ld granted=%ld/%ld carried=%ld/%ld "
                      "source=%s/%s op=%s/%s",
                    target_hex, (long)reserved, (long)target_reserved,
                    (long)doc_granted, (long)granted,
                    (long)doc_carried, (long)carried,
                    src, source_token, op, operation_id ? operation_id : "");
            found = -1;
        }
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] renew reservation read failed: %s", error.message);
        found = -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);
    if (found == 1)
        return OGS_OK;
    if (found < 0)
        return OGS_ERROR;

    /* Re-read the source reservation for service metadata. */
    {
        char session_id[256] = "";
        char apn[101] = "";
        char service_key[161] = "";
        char charging_type[32] = "data_volume";
        char tariff_rule_id[65] = "";
        int64_t rating_group = 0;
        int64_t service_identifier = 0;
        int rg_present = 0;
        int si_present = 0;
        int validity_time = 0;
        int result_code = 2001;
        int final_unit = 0;
        int final_unit_action = 0;

        query = BCON_NEW("_id", BCON_OID(&source_oid));
        opts = BCON_NEW("limit", BCON_INT64(1));
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, opts, NULL);
        if (!mongoc_cursor_next(cursor, &doc)) {
            mongoc_cursor_destroy(cursor);
            bson_destroy(query);
            bson_destroy(opts);
            ogs_error("[ocs] renew source reservation missing source=%s",
                    source_token);
            return OGS_ERROR;
        }
        if (bson_iter_init_find(&iter, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(session_id, bson_iter_utf8(&iter, NULL),
                    sizeof(session_id));
        if (bson_iter_init_find(&iter, doc, "apn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(apn, bson_iter_utf8(&iter, NULL), sizeof(apn));
        if (bson_iter_init_find(&iter, doc, "service_key") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(service_key, bson_iter_utf8(&iter, NULL),
                    sizeof(service_key));
        if (bson_iter_init_find(&iter, doc, "charging_type") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(charging_type, bson_iter_utf8(&iter, NULL),
                    sizeof(charging_type));
        if (bson_iter_init_find(&iter, doc, "tariff_rule_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(tariff_rule_id, bson_iter_utf8(&iter, NULL),
                    sizeof(tariff_rule_id));
        if (bson_iter_init_find(&iter, doc, "rating_group") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            rating_group = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "service_identifier") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            service_identifier = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "rating_group_present") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            rg_present = bson_iter_bool(&iter) ? 1 : 0;
        else if (bson_iter_init_find(&iter, doc, "rating_group_present") &&
                 BSON_ITER_HOLDS_NUMBER(&iter))
            rg_present = (int)bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "service_identifier_present") &&
            BSON_ITER_HOLDS_BOOL(&iter))
            si_present = bson_iter_bool(&iter) ? 1 : 0;
        else if (bson_iter_init_find(&iter, doc, "service_identifier_present") &&
                 BSON_ITER_HOLDS_NUMBER(&iter))
            si_present = (int)bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "validity_time") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            validity_time = (int)bson_iter_as_int64(&iter);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);

        if (req) {
            if (req->rule_id && req->rule_id[0])
                ogs_cpystrn(tariff_rule_id, req->rule_id,
                        sizeof(tariff_rule_id));
            if (req->charging_type && req->charging_type[0])
                ogs_cpystrn(charging_type, req->charging_type,
                        sizeof(charging_type));
            if (req->validity_time > 0)
                validity_time = req->validity_time;
            if (req->result_code)
                result_code = req->result_code;
            final_unit = req->final_unit;
            final_unit_action = req->final_unit_action;
        }

        {
            gy_alloc_params_t ap;
            char alloc_id[25];
            bson_oid_t alloc_oid;

            memset(&ap, 0, sizeof(ap));
            ap.imsi = imsi;
            ap.session_id = session_id;
            ap.apn = apn;
            ap.service_key = service_key;
            ap.grant_type = (req && req->grant_type && req->grant_type[0]) ?
                    req->grant_type : "UPDATE";
            ap.grant_number = req ? req->grant_number : 0;
            ap.result_code = result_code;
            ap.validity_time = validity_time;
            ap.final_unit = final_unit;
            ap.final_unit_action = final_unit_action;
            ap.rating_group = (uint32_t)rating_group;
            ap.rating_group_present = rg_present;
            ap.service_identifier = (uint32_t)service_identifier;
            ap.service_identifier_present = si_present;
            ap.tariff_rule_id = tariff_rule_id;
            ap.timestamp = timestamp;
            if (gy_alloc_identity(&ap, alloc_id, &alloc_oid) == 0) {
                if (gy_alloc_intent_upsert_locked(alloc_id, &ap,
                            req ? req->desired_grant : granted) != OGS_OK)
                    return OGS_ERROR;
                (void)gy_alloc_set_intent_state_locked(alloc_id,
                        GY_ALLOC_STATE_COMMITTED, granted, timestamp);
            }
        }

        {
            bson_t *r = BCON_NEW(
                    "_id", BCON_OID(&oid),
                    "session_id", BCON_UTF8(session_id),
                    "imsi", BCON_UTF8(imsi),
                    "apn", BCON_UTF8(apn),
                    "service_key", BCON_UTF8(service_key),
                    "charging_type", BCON_UTF8(charging_type[0] ?
                        charging_type : "data_volume"),
                    "grant_cc_request_type", BCON_UTF8(
                        req && req->grant_type && req->grant_type[0] ?
                        req->grant_type : "UPDATE"),
                    "grant_cc_request_number", BCON_INT32(
                        req ? req->grant_number : 0),
                    "reserved_octets", BCON_INT64(target_reserved),
                    "granted_octets", BCON_INT64(granted),
                    "carried_octets", BCON_INT64(carried),
                    "used_octets", BCON_INT64(0),
                    "released_octets", BCON_INT64(0),
                    "overuse_octets", BCON_INT64(0),
                    "result_code", BCON_INT32(result_code),
                    "validity_time", BCON_INT32(validity_time),
                    "final_unit", BCON_BOOL(final_unit ? true : false),
                    "final_unit_action", BCON_INT32(final_unit_action),
                    "rating_group", BCON_INT64(rating_group),
                    "service_identifier", BCON_INT64(service_identifier),
                    "rating_group_present",
                        BCON_BOOL(rg_present ? true : false),
                    "service_identifier_present",
                        BCON_BOOL(si_present ? true : false),
                    "tariff_rule_id", BCON_UTF8(tariff_rule_id),
                    "state", BCON_UTF8("active"),
                    "created_at", BCON_UTF8(timestamp),
                    "updated_at", BCON_UTF8(timestamp),
                    "settled_at", BCON_NULL,
                    "closed_at", BCON_NULL,
                    "hold_state", BCON_UTF8(""),
                    "renew_source_reservation_id", BCON_UTF8(source_token),
                    "renew_operation_id",
                        BCON_UTF8(operation_id ? operation_id : ""),
                    "renew_usage_fingerprint",
                        BCON_UTF8(usage_fingerprint ? usage_fingerprint : ""),
                    "renew_source_used_octets", BCON_INT64(source_used),
                    "renew_source_reserved_octets",
                        BCON_INT64(source_reserved));

            if (!mongoc_collection_insert(
                        (mongoc_collection_t *)db_state.collection.reservation,
                        MONGOC_INSERT_NONE, r, NULL, &error)) {
                bson_destroy(r);
                if (error.code == MONGOC_ERROR_DUPLICATE_KEY)
                    return gy_ensure_renew_reservation_locked(imsi,
                            source_token, target_hex, target_reserved,
                            granted, carried, operation_id,
                            usage_fingerprint, req, source_used,
                            source_reserved, timestamp);
                ogs_error("[ocs] renew reservation insert failed: %s",
                        error.message);
                return OGS_ERROR;
            }
            bson_destroy(r);
        }
        ogs_info("[ocs] renewal reservation created source=%s target=%s "
                 "reserved=%ld granted=%ld carried=%ld source_used=%ld "
                 "source_reserved=%ld op=%s",
                source_token, target_hex, (long)target_reserved,
                (long)granted, (long)carried, (long)source_used,
                (long)source_reserved, operation_id ? operation_id : "");
    }
    return OGS_OK;
}

static int ocs_settle_active_reservation(const char *imsi,
        const char *session_id, const char *apn, const char *service_key,
        const bson_oid_t *resv_id, uint64_t used_octets,
        const char *operation_id, const char *usage_fingerprint,
        int hold_mode, int strict_identity,
        int64_t *new_available, int *exhausted,
        int64_t *held_octets_out, char *hold_target_out,
        size_t hold_target_len,
        const ocs_db_renew_request_t *renew_req,
        ocs_db_renew_result_t *renew_out)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char timestamp[32];

    int64_t reserved = 0;
    int64_t current_available = 0;
    int64_t current_reserved = 0;
    int64_t actual_debit = 0;
    int64_t released = 0;
    int64_t overuse = 0;
    int64_t new_avail = 0;
    int64_t settle_used = 0;
    bson_oid_t resv_oid;
    char token[25];
    char receipt_path[128];
    char fence_path[160];
    char plan_token[25] = "";
    char plan_state[24] = "";
    int plan_protocol = 0;
    int64_t plan_debit = 0;
    int64_t plan_reserved = 0;
    int64_t plan_released = 0;
    int64_t plan_overuse = 0;
    int64_t plan_held = 0;
    char plan_hold_target[25] = "";
    char plan_hold_operation[65] = "";
    char plan_hold_fingerprint[65] = "";
    char plan_operation[65] = "";
    char plan_fingerprint[65] = "";
    char resv_grant_type[24] = "";
    char operation_hold_target[25] = "";
    char source_resv_token[25] = "";
    int64_t held = 0;
    int protocol_hold = 0;
    int protocol_renew = 0;
    int is_hold_reservation = 0;
    int64_t renew_carried = 0;
    int64_t renew_granted = 0;
    int64_t renew_target_reserved = 0;
    char plan_renew_target[25] = "";
    int resumed = 0;
    int have_token = 0;
    int matched;
    int64_t fence = 0;
    int fence_installed = 0;
    int64_t plan_fence = 0;
    bool fence_present = false;
    bool plan_fence_present = false;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !session_id || !apn) return OGS_ERROR;
    if (new_available) *new_available = 0;
    if (exhausted) *exhausted = 0;
    if (held_octets_out) *held_octets_out = 0;
    if (hold_target_out && hold_target_len) hold_target_out[0] = '\0';

    get_iso8601(timestamp, sizeof(timestamp));

    if (strict_identity && hold_mode && operation_id && operation_id[0]) {
        int hr = gy_find_hold_source_locked(imsi, session_id, apn,
                service_key, operation_id, usage_fingerprint,
                &held, operation_hold_target);

        if (hr == -2) {
            ogs_error("[ocs] hold operation identity conflict imsi=%s session=%s op=%s",
                    imsi, session_id, operation_id);
            return OCS_DB_SETTLE_CONFLICT;
        }
        if (hr < 0)
            return OCS_DB_SETTLE_ERROR;
        if (hr == 1) {
            if (held_octets_out) *held_octets_out = held;
            if (hold_target_out && hold_target_len)
                ogs_cpystrn(hold_target_out, operation_hold_target,
                        hold_target_len);
            if (new_available) {
                ocs_db_balance_t b;
                if (ocs_db_find_balance_by_imsi(imsi, &b) == OGS_OK)
                    *new_available = b.data_available;
            }
            if (exhausted && new_available)
                *exhausted = (*new_available <= 0) ? 1 : 0;
            ogs_info("[ocs] hold settlement replay imsi=%s session=%s "
                     "op=%s target=%s held=%ld",
                    imsi, session_id, operation_id,
                    operation_hold_target, (long)held);
            return OCS_DB_SETTLE_OK;
        }
    }


    /* Step 1: Read active reservation, scoped to one service when given. */
    if (resv_id) {
        query = BCON_NEW(
                "_id", BCON_OID(resv_id),
                "imsi", BCON_UTF8(imsi),
                "state", BCON_UTF8("active"));
    } else if (service_key && service_key[0]) {
        if (strict_identity && hold_mode) {
            /* A retried termination Update must resume the source
             * reservation, not the HOLD reservation created by its
             * interrupted settlement plan. */
            query = BCON_NEW(
                    "session_id", BCON_UTF8(session_id),
                    "imsi", BCON_UTF8(imsi),
                    "apn", BCON_UTF8(apn),
                    "service_key", BCON_UTF8(service_key),
                    "state", BCON_UTF8("active"),
                    "grant_cc_request_type", "{", "$ne",
                        BCON_UTF8("HOLD"), "}");
        } else {
            query = BCON_NEW(
                    "session_id", BCON_UTF8(session_id),
                    "imsi", BCON_UTF8(imsi),
                    "apn", BCON_UTF8(apn),
                    "service_key", BCON_UTF8(service_key),
                    "state", BCON_UTF8("active"));
        }
    } else {
        query = BCON_NEW(
                "session_id", BCON_UTF8(session_id),
                "imsi", BCON_UTF8(imsi),
                "apn", BCON_UTF8(apn),
                "state", BCON_UTF8("active"));
    }
    opts = BCON_NEW(
            "limit", BCON_INT64(1),
            "sort", "{", "created_at", BCON_INT32(-1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_INT64(&iter))
            reserved = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "_id") &&
            BSON_ITER_HOLDS_OID(&iter)) {
            bson_oid_copy(bson_iter_oid(&iter), &resv_oid);
            bson_oid_to_string(&resv_oid, token);
            have_token = 1;
        }
        if (bson_iter_init_find(&iter, doc, "settle_token") &&
            BSON_ITER_HOLDS_UTF8(&iter)) {
            ogs_cpystrn(plan_token, bson_iter_utf8(&iter, NULL),
                    sizeof(plan_token));
        }
        if (bson_iter_init_find(&iter, doc, "settle_state") &&
            BSON_ITER_HOLDS_UTF8(&iter)) {
            ogs_cpystrn(plan_state, bson_iter_utf8(&iter, NULL),
                    sizeof(plan_state));
        }
        if (bson_iter_init_find(&iter, doc, "settle_protocol") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            plan_protocol = (int)bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_fence") &&
            BSON_ITER_HOLDS_NUMBER(&iter)) {
            plan_fence = bson_iter_as_int64(&iter);
            plan_fence_present = true;
        }
        if (bson_iter_init_find(&iter, doc, "settle_used") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            settle_used = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_debit") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            plan_debit = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_reserved") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            plan_reserved = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_released") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            plan_released = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_overuse") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            plan_overuse = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_held") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            plan_held = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_hold_target") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(plan_hold_target, bson_iter_utf8(&iter, NULL),
                    sizeof(plan_hold_target));
        if (bson_iter_init_find(&iter, doc, "settle_hold_operation_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(plan_hold_operation, bson_iter_utf8(&iter, NULL),
                    sizeof(plan_hold_operation));
        if (bson_iter_init_find(&iter, doc, "settle_hold_usage_fingerprint") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(plan_hold_fingerprint, bson_iter_utf8(&iter, NULL),
                    sizeof(plan_hold_fingerprint));
        if (bson_iter_init_find(&iter, doc, "settle_renew_granted") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            renew_granted = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_renew_carried") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            renew_carried = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_renew_reserved") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            renew_target_reserved = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "settle_renew_target") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(plan_renew_target,
                    bson_iter_utf8(&iter, NULL), sizeof(plan_renew_target));
        if (bson_iter_init_find(&iter, doc, "settle_operation_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(plan_operation, bson_iter_utf8(&iter, NULL),
                    sizeof(plan_operation));
        if (bson_iter_init_find(&iter, doc, "settle_usage_fingerprint") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(plan_fingerprint, bson_iter_utf8(&iter, NULL),
                    sizeof(plan_fingerprint));
        if (bson_iter_init_find(&iter, doc, "grant_cc_request_type") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(resv_grant_type, bson_iter_utf8(&iter, NULL),
                    sizeof(resv_grant_type));
    }
    if (resv_grant_type[0])
        is_hold_reservation = !strcmp(resv_grant_type, "HOLD");

    /*
     * A read error must not be mistaken for "no active reservation":
     * that would report a successful settlement while nothing is known
     * about the durable state.
     */
    if (mongoc_cursor_error(cursor, &error)) {
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);
        ogs_error("[ocs] settle_reservation reservation read failed: "
                  "imsi=%s session=%s error=%s",
                imsi, session_id, error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OCS_DB_SETTLE_ERROR;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    if (reserved <= 0) {
        if (strict_identity && used_octets > 0) {
            char match_token[25] = "";
            char match_state[24] = "";
            int fr = gy_find_settled_operation_locked(imsi, session_id, apn,
                    service_key, operation_id, usage_fingerprint,
                    match_token, match_state);

            if (fr == -2) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                ogs_error("[ocs] settlement operation identity conflict "
                          "imsi=%s session=%s op=%s", imsi, session_id,
                        operation_id ? operation_id : "");
                return OCS_DB_SETTLE_CONFLICT;
            }
            if (fr < 0) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
            if (fr == 1) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                ogs_info("[ocs] settle_reservation replay by receipt "
                         "imsi=%s session=%s token=%s op=%s state=%s",
                        imsi, session_id, match_token,
                        operation_id ? operation_id : "", match_state);
                return OCS_DB_SETTLE_ALREADY_SETTLED;
            }
            ogs_thread_mutex_unlock(&ctx->db_lock);
            ogs_error("[ocs] settle_reservation unmatched positive tail "
                      "imsi=%s session=%s used=%lu op=%s",
                    imsi, session_id, (unsigned long)used_octets,
                    operation_id ? operation_id : "");
            return OCS_DB_SETTLE_UNMATCHED_TAIL;
        }
        ogs_warn("[ocs] settle_reservation imsi=%s session=%s "
                 "no active reservation found",
                imsi, session_id);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OCS_DB_SETTLE_ALREADY_SETTLED;
    }

    if (!have_token) {
        ogs_error("[ocs] settle_reservation imsi=%s session=%s "
                  "active reservation has no _id, cannot settle safely",
                imsi, session_id);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OCS_DB_SETTLE_ERROR;
    }
    ogs_cpystrn(source_resv_token, token, sizeof(source_resv_token));

    snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s", token);
    snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s", token);

    /*
     * Applied evidence outranks every other signal: if a receipt exists the
     * financial delta already ran, whatever the token or plan says. Finalise
     * only; the terminal step retires the receipt.
     */
    {
        bool receipt_present = false;
        char receipt_token[64];

        if (balance_read_ledger_locked(imsi, token, &fence, &fence_present,
                    receipt_token, sizeof(receipt_token),
                    &receipt_present) != OGS_OK) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OCS_DB_SETTLE_ERROR;
        }
        if (receipt_present) {
            if (strict_identity && operation_id && operation_id[0] &&
                plan_operation[0] && strcmp(plan_operation, operation_id) != 0) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                ogs_error("[ocs] settle_reservation plan operation mismatch "
                          "imsi=%s session=%s plan=%s request=%s",
                        imsi, session_id, plan_operation, operation_id);
                return OCS_DB_SETTLE_CONFLICT;
            }
            /*
             * A receipt without a versioned plan cannot be finalised: the
             * deltas it records are only interpretable through the plan, and
             * guessing them would mutate the balance twice or not at all.
             */
            if (!plan_token[0] ||
                (plan_protocol != GY_MUTATION_PROTOCOL &&
                 plan_protocol != GY_MUTATION_PROTOCOL_HOLD &&
                 plan_protocol != GY_MUTATION_PROTOCOL_RENEW) ||
                strcmp(receipt_token, token) != 0) {
                query = BCON_NEW("_id", BCON_OID(&resv_oid),
                        "state", BCON_UTF8("active"));
                update = BCON_NEW("$set", "{",
                        "settle_state", BCON_UTF8("recovery_required"),
                        "updated_at", BCON_UTF8(timestamp), "}");
                (void)ocs_db_update_one_count(
                        (mongoc_collection_t *)db_state.collection.reservation,
                        query, update, &error);
                bson_destroy(query);
                bson_destroy(update);
                ogs_error("[ocs] settle_reservation: receipt without a "
                          "matching protocol plan, RECOVERY_REQUIRED "
                          "imsi=%s session=%s receipt=%s plan=%d",
                        imsi, session_id, receipt_token, plan_protocol);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
            ogs_cpystrn(token, plan_token, sizeof(token));
            if (plan_reserved > 0)
                reserved = plan_reserved;
            actual_debit = plan_debit;
            released = plan_released;
            overuse = plan_overuse;
            protocol_hold = (plan_protocol == GY_MUTATION_PROTOCOL_HOLD);
            protocol_renew = (plan_protocol == GY_MUTATION_PROTOCOL_RENEW);
            if (protocol_hold) {
                if (plan_held <= 0 || !plan_hold_target[0]) {
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    ogs_error("[ocs] hold plan missing target/held imsi=%s "
                              "session=%s token=%s",
                            imsi, session_id, token);
                    return OCS_DB_SETTLE_ERROR;
                }
                held = plan_held;
                if (gy_ensure_hold_reservation_locked(imsi,
                            source_resv_token[0] ? source_resv_token : token,
                            plan_hold_target, held,
                            plan_hold_operation[0] ? plan_hold_operation :
                                operation_id,
                            plan_hold_fingerprint[0] ? plan_hold_fingerprint :
                                usage_fingerprint,
                            settle_used, reserved, timestamp) != OGS_OK) {
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    return OCS_DB_SETTLE_ERROR;
                }
            }
            if (protocol_renew && renew_target_reserved > 0) {
                if (!renew_req || !plan_renew_target[0]) {
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    ogs_error("[ocs] renew plan missing request/target "
                              "imsi=%s session=%s token=%s",
                            imsi, session_id, token);
                    return OCS_DB_SETTLE_ERROR;
                }
                if (gy_ensure_renew_reservation_locked(imsi,
                            source_resv_token[0] ? source_resv_token : token,
                            plan_renew_target, renew_target_reserved,
                            renew_granted, renew_carried,
                            plan_operation[0] ? plan_operation :
                                operation_id,
                            plan_fingerprint[0] ? plan_fingerprint :
                                usage_fingerprint,
                            renew_req, settle_used, reserved,
                            timestamp) != OGS_OK) {
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    return OCS_DB_SETTLE_ERROR;
                }
            }
            resumed = 1;
            ogs_warn("[ocs] settle_reservation: applied receipt found, "
                     "finalising without a delta imsi=%s session=%s%s",
                    imsi, session_id, protocol_hold ? " (hold)" : "");
            goto finalise;
        }
    }

    /* Step 2: Read current balance */
    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("limit", BCON_INT64(1));

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, opts, NULL);

    {
        int balance_found = 0;
        if (mongoc_cursor_next(cursor, &doc)) {
            balance_found = 1;
            if (bson_iter_init_find(&iter, doc, "data_reserved") &&
                BSON_ITER_HOLDS_INT64(&iter))
                current_reserved = bson_iter_int64(&iter);
            if (bson_iter_init_find(&iter, doc, "data_available") &&
                BSON_ITER_HOLDS_INT64(&iter))
                current_available = bson_iter_int64(&iter);
        }
        if (mongoc_cursor_error(cursor, &error) || !balance_found) {
            mongoc_cursor_destroy(cursor);
            bson_destroy(query);
            bson_destroy(opts);
            ogs_error("[ocs] settle_reservation balance read failed: "
                      "imsi=%s session=%s found=%d error=%s",
                    imsi, session_id, balance_found,
                    balance_found ? "none" : error.message);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OCS_DB_SETTLE_ERROR;
        }
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    /*
     * Step 3: Resume the recorded settlement plan, or create one.
     *
     * The plan lives on the reservation document, so a retry after a crash
     * uses the exact deltas of the original attempt instead of recomputing
     * them against an already-changed balance.
     */
    if (plan_token[0]) {
        /*
         * Plans written before the protocol marker are ambiguous.
         *
         * 95c9de0 applied the delta and pushed the token in the same update,
         * so token presence proves the delta was applied there. 5196bb8 and
         * later claim the token before the delta, so token presence proves
         * the opposite. The durable records are identical; only a protocol
         * marker can distinguish them, and these plans have none.
         *
         * Fail closed: never re-apply and never finalise on a guess.
         */
        if ((plan_protocol != GY_MUTATION_PROTOCOL &&
             plan_protocol != GY_MUTATION_PROTOCOL_HOLD &&
             plan_protocol != GY_MUTATION_PROTOCOL_RENEW) ||
            !plan_fence_present) {
            query = BCON_NEW(
                    "_id", BCON_OID(&resv_oid),
                    "state", BCON_UTF8("active"));
            update = BCON_NEW(
                    "$set", "{",
                        "settle_state", BCON_UTF8("recovery_required"),
                        "updated_at", BCON_UTF8(timestamp),
                    "}");
            (void)ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    query, update, &error);
            bson_destroy(query);
            bson_destroy(update);
            ogs_error("[ocs] settle_reservation: legacy plan without a "
                      "protocol marker is ambiguous, RECOVERY_REQUIRED "
                      "imsi=%s session=%s token=%s state=%s protocol=%d",
                    imsi, session_id, plan_token,
                    plan_state[0] ? plan_state : "-", plan_protocol);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        }
        if (strict_identity && operation_id && operation_id[0] &&
            plan_operation[0] && strcmp(plan_operation, operation_id) != 0) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            ogs_error("[ocs] settle_reservation pending plan operation "
                      "mismatch imsi=%s session=%s plan=%s request=%s",
                    imsi, session_id, plan_operation, operation_id);
            return OCS_DB_SETTLE_CONFLICT;
        }
        if (plan_protocol == GY_MUTATION_PROTOCOL_HOLD &&
            (plan_held <= 0 || !plan_hold_target[0])) {
            query = BCON_NEW(
                    "_id", BCON_OID(&resv_oid),
                    "state", BCON_UTF8("active"));
            update = BCON_NEW(
                    "$set", "{",
                        "settle_state", BCON_UTF8("recovery_required"),
                        "updated_at", BCON_UTF8(timestamp),
                    "}");
            (void)ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    query, update, &error);
            bson_destroy(query);
            bson_destroy(update);
            ogs_error("[ocs] hold plan missing held/target imsi=%s session=%s "
                      "token=%s", imsi, session_id, plan_token);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OCS_DB_SETTLE_ERROR;
        }
        if (plan_protocol == GY_MUTATION_PROTOCOL_RENEW &&
            (renew_target_reserved < 0 ||
             (renew_target_reserved > 0 && !plan_renew_target[0]))) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            ogs_error("[ocs] renew plan missing target/reserved imsi=%s "
                      "session=%s token=%s reserved=%ld",
                    imsi, session_id, plan_token,
                    (long)renew_target_reserved);
            return OCS_DB_SETTLE_ERROR;
        }
        if (!plan_state[0]) {
            /*
             * A settlement token without a recorded plan cannot be verified:
             * the deltas that were applied are unknown, so the only safe
             * action is to flag it for review.
             */
            query = BCON_NEW(
                    "_id", BCON_OID(&resv_oid),
                    "state", BCON_UTF8("active"));
            update = BCON_NEW(
                    "$set", "{",
                        "settle_state", BCON_UTF8("recovery_required"),
                        "updated_at", BCON_UTF8(timestamp),
                    "}");
            (void)ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    query, update, &error);
            bson_destroy(query);
            bson_destroy(update);
            ogs_error("[ocs] settle_reservation: token without plan "
                      "imsi=%s session=%s token=%s RECOVERY_REQUIRED",
                    imsi, session_id, plan_token);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OCS_DB_SETTLE_ERROR;
        }
        resumed = 1;
        fence = plan_fence;
        ogs_cpystrn(token, plan_token, sizeof(token));
        if (plan_reserved > 0) reserved = plan_reserved;
        actual_debit = plan_debit;
        released = plan_released;
        overuse = plan_overuse;
        protocol_hold = (plan_protocol == GY_MUTATION_PROTOCOL_HOLD);
        protocol_renew = (plan_protocol == GY_MUTATION_PROTOCOL_RENEW);
        if (protocol_hold) held = plan_held;
        ogs_warn("[ocs] settle_reservation: resuming recorded settlement "
                 "imsi=%s session=%s token=%s settle_state=%s "
                 "debit=%ld released=%ld overuse=%ld",
                imsi, session_id, token,
                plan_state[0] ? plan_state : "-",
                (long)actual_debit, (long)released, (long)overuse);
    } else {
        if (renew_req) {
            int64_t overuse_charge = 0;
            int64_t avail_after;
            int64_t remaining_credit;
            int64_t desired = renew_req->desired_grant;
            int64_t extra;

            if (desired < 0) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                ogs_error("[ocs] renew_reservation negative grant "
                          "imsi=%s session=%s", imsi, session_id);
                return OCS_DB_SETTLE_ERROR;
            }
            if ((int64_t)used_octets <= reserved) {
                actual_debit = (int64_t)used_octets;
                renew_carried = reserved - (int64_t)used_octets;
                overuse = 0;
            } else {
                overuse = (int64_t)used_octets - reserved;
                actual_debit = reserved;
                renew_carried = 0;
                if (strict_identity && overuse > current_available) {
                    ogs_error("[ocs] renew_reservation uncovered overuse "
                              "imsi=%s session=%s overuse=%ld available=%ld",
                            imsi, session_id, (long)overuse,
                            (long)current_available);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    return OCS_DB_SETTLE_UNCOVERED_OVERUSE;
                }
                overuse_charge = (overuse <= current_available) ?
                        overuse : current_available;
                actual_debit += overuse_charge;
            }
            avail_after = current_available - overuse_charge;
            if (avail_after < 0)
                avail_after = 0;
            if (renew_carried > INT64_MAX - avail_after)
                remaining_credit = INT64_MAX;
            else
                remaining_credit = renew_carried + avail_after;
            renew_granted = (desired > remaining_credit) ?
                    remaining_credit : desired;
            if (renew_granted < 0)
                renew_granted = 0;
            renew_target_reserved = (renew_carried > renew_granted) ?
                    renew_carried : renew_granted;
            extra = renew_target_reserved - renew_carried;
            if (extra < 0)
                extra = 0;
            /* Negative released = credit consumed from available: the new
             * grant beyond the carried remainder plus any overuse charge. */
            released = -(extra + overuse_charge);
            protocol_renew = 1;
            protocol_hold = 0;
            held = 0;
            ogs_cpystrn(plan_operation, operation_id ? operation_id : "",
                    sizeof(plan_operation));
            ogs_cpystrn(plan_fingerprint,
                    usage_fingerprint ? usage_fingerprint : "",
                    sizeof(plan_fingerprint));
            if (renew_target_reserved > 0) {
                char canonical[512];
                snprintf(canonical, sizeof(canonical),
                        "gy.renew|%s|%s|%s",
                        source_resv_token[0] ? source_resv_token : token,
                        operation_id ? operation_id : "",
                        usage_fingerprint ? usage_fingerprint : "");
                gy_hash_token24(canonical, plan_renew_target);
            } else {
                plan_renew_target[0] = '\0';
            }
        } else {
            if (hold_mode && (int64_t)used_octets < reserved) {
                held = reserved - (int64_t)used_octets;
                actual_debit = (int64_t)used_octets;
                released = 0;
                overuse = 0;
                protocol_hold = 1;
                {
                    char canonical[512];
                    snprintf(canonical, sizeof(canonical),
                            "gy.hold|%s|%s|%s",
                            source_resv_token[0] ? source_resv_token : token,
                            operation_id ? operation_id : "",
                            usage_fingerprint ? usage_fingerprint : "");
                    gy_hash_token24(canonical, plan_hold_target);
                }
                ogs_cpystrn(plan_hold_operation,
                        operation_id ? operation_id : "",
                        sizeof(plan_hold_operation));
                ogs_cpystrn(plan_hold_fingerprint,
                        usage_fingerprint ? usage_fingerprint : "",
                        sizeof(plan_hold_fingerprint));
                ogs_cpystrn(plan_operation, operation_id ? operation_id : "",
                        sizeof(plan_operation));
                ogs_cpystrn(plan_fingerprint,
                        usage_fingerprint ? usage_fingerprint : "",
                        sizeof(plan_fingerprint));
            } else if ((int64_t)used_octets <= reserved) {
                actual_debit = (int64_t)used_octets;
                released = reserved - (int64_t)used_octets;
                overuse = 0;
                ogs_cpystrn(plan_operation,
                        operation_id ? operation_id : "",
                        sizeof(plan_operation));
                ogs_cpystrn(plan_fingerprint,
                        usage_fingerprint ? usage_fingerprint : "",
                        sizeof(plan_fingerprint));
            } else {
                overuse = (int64_t)used_octets - reserved;
                actual_debit = reserved;
                released = 0;
                ogs_cpystrn(plan_operation,
                        operation_id ? operation_id : "",
                        sizeof(plan_operation));
                ogs_cpystrn(plan_fingerprint,
                        usage_fingerprint ? usage_fingerprint : "",
                        sizeof(plan_fingerprint));
            }

            /* Handle overuse: strict identity tails require full coverage. */
            if (overuse > 0) {
                int64_t overuse_charge;

                if (strict_identity && overuse > current_available) {
                    ogs_error("[ocs] settle_reservation uncovered overuse "
                              "imsi=%s session=%s overuse=%ld available=%ld",
                            imsi, session_id, (long)overuse,
                            (long)current_available);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    return OCS_DB_SETTLE_UNCOVERED_OVERUSE;
                }
                overuse_charge = (overuse <= current_available) ?
                        overuse : current_available;
                actual_debit += overuse_charge;
                released = -overuse_charge;  /* negative = deduction */
            }
        }

        settle_used = (int64_t)used_octets;

        if (db_test_hook)
            db_test_hook("before-settle-claim");

        /*
         * Step 3b: install or adopt the reservation claim and its fence.
         *
         * The fence is issued from the balance-local monotonic counter and is
         * installed in the same single-document update that pushes the claim
         * token. A later claimant -- for example a stale worker that recreates
         * the deterministic token -- receives a different, higher fence, which
         * permanently invalidates the authorization held by the earlier one.
         */
        {
            int claim_rc = balance_claim_token_locked(imsi, token, &fence,
                    &fence_installed);

            if (claim_rc != OGS_OK &&
                claim_rc != OCS_DB_SETTLE_ALREADY_SETTLED) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
            if (claim_rc == OCS_DB_SETTLE_ALREADY_SETTLED) {
                /*
                 * A receipt appeared after the initial check: another worker
                 * applied the mutation. Skip the plan CAS and go straight to
                 * the adoption path, which finalises from the receipt.
                 */
                ogs_warn("[ocs] settle_reservation: mutation already applied "
                         "before the claim imsi=%s session=%s",
                        imsi, session_id);
                matched = 0;
            } else {
                /*
                 * Write the plan with its fence. Only the claim owner may own
                 * the plan; a loser adopts the winner's plan and fence below.
                 */
                query = BCON_NEW(
                        "_id", BCON_OID(&resv_oid),
                        "state", BCON_UTF8("active"),
                        "settle_token", "{", "$exists", BCON_BOOL(false), "}",
                        "release_token", "{", "$exists", BCON_BOOL(false), "}");
                update = BCON_NEW(
                        "$set",
                        "{",
                            "settle_token", BCON_UTF8(token),
                            "settle_state", BCON_UTF8("pending"),
                            "settle_used", BCON_INT64(settle_used),
                            "settle_debit", BCON_INT64(actual_debit),
                            "settle_reserved", BCON_INT64(reserved),
                            "settle_released", BCON_INT64(released),
                            "settle_overuse", BCON_INT64(overuse),
                            "settle_held", BCON_INT64(held),
                            "settle_hold_target", BCON_UTF8(plan_hold_target),
                            "settle_hold_operation_id",
                                BCON_UTF8(plan_hold_operation),
                            "settle_hold_usage_fingerprint",
                                BCON_UTF8(plan_hold_fingerprint),
                            "settle_renew_granted",
                                BCON_INT64(renew_granted),
                            "settle_renew_carried",
                                BCON_INT64(renew_carried),
                            "settle_renew_reserved",
                                BCON_INT64(renew_target_reserved),
                            "settle_renew_target",
                                BCON_UTF8(plan_renew_target),
                            "settle_operation_id",
                                BCON_UTF8(operation_id ? operation_id : ""),
                            "settle_usage_fingerprint",
                                BCON_UTF8(usage_fingerprint ?
                                    usage_fingerprint : ""),
                            "settle_started_at", BCON_UTF8(timestamp),
                            "settle_protocol", BCON_INT32(protocol_renew ?
                                GY_MUTATION_PROTOCOL_RENEW :
                                (protocol_hold ?
                                    GY_MUTATION_PROTOCOL_HOLD :
                                    GY_MUTATION_PROTOCOL)),
                            "settle_fence", BCON_INT64(fence),
                            "updated_at", BCON_UTF8(timestamp),
                        "}");

                matched = ocs_db_update_one_count(
                        (mongoc_collection_t *)db_state.collection.reservation,
                        query, update, &error);
                bson_destroy(query);
                bson_destroy(update);
            }
        }

        if (matched < 0) {
            ogs_error("[ocs] settle_reservation claim failed: "
                      "imsi=%s session=%s error=%s",
                    imsi, session_id, error.message);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OCS_DB_SETTLE_ERROR;
        }

        if (matched == 0) {
            int adopted = 0;
            query = BCON_NEW("_id", BCON_OID(&resv_oid));
            opts = BCON_NEW("limit", BCON_INT64(1));
            cursor = mongoc_collection_find_with_opts(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    query, opts, NULL);
            if (cursor && mongoc_cursor_next(cursor, &doc)) {
                if (bson_iter_init_find(&iter, doc, "state") &&
                    BSON_ITER_HOLDS_UTF8(&iter) &&
                    strcmp(bson_iter_utf8(&iter, NULL), "active") != 0) {
                    /*
                     * The reservation left "active" between our read and the
                     * claim: another worker settled it. Nothing to do.
                     */
                    mongoc_cursor_destroy(cursor);
                    bson_destroy(query);
                    bson_destroy(opts);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    ogs_warn("[ocs] settle_reservation: claimed by another "
                             "worker, already settled imsi=%s session=%s",
                            imsi, session_id);
                    return OCS_DB_SETTLE_ALREADY_SETTLED;
                }
                if (bson_iter_init_find(&iter, doc, "release_token") &&
                    BSON_ITER_HOLDS_UTF8(&iter)) {
                    mongoc_cursor_destroy(cursor);
                    bson_destroy(query);
                    bson_destroy(opts);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    ogs_error("[ocs] settle_reservation: release in progress "
                              "imsi=%s session=%s", imsi, session_id);
                    return OCS_DB_SETTLE_ERROR;
                }
                if (bson_iter_init_find(&iter, doc, "settle_token") &&
                    BSON_ITER_HOLDS_UTF8(&iter)) {
                    ogs_cpystrn(token, bson_iter_utf8(&iter, NULL),
                            sizeof(token));
                    resumed = 1;
                    adopted = 1;
                    actual_debit = 0;
                    released = 0;
                    overuse = 0;
                    if (bson_iter_init_find(&iter, doc, "settle_debit") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        actual_debit = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc, "settle_reserved") &&
                        BSON_ITER_HOLDS_NUMBER(&iter) &&
                        bson_iter_as_int64(&iter) > 0)
                        reserved = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc, "settle_released") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        released = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc, "settle_overuse") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        overuse = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc, "settle_used") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        settle_used = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc, "settle_held") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        plan_held = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc, "settle_hold_target") &&
                        BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(plan_hold_target,
                                bson_iter_utf8(&iter, NULL),
                                sizeof(plan_hold_target));
                    if (bson_iter_init_find(&iter, doc,
                                "settle_hold_operation_id") &&
                        BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(plan_hold_operation,
                                bson_iter_utf8(&iter, NULL),
                                sizeof(plan_hold_operation));
                    if (bson_iter_init_find(&iter, doc,
                                "settle_hold_usage_fingerprint") &&
                        BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(plan_hold_fingerprint,
                                bson_iter_utf8(&iter, NULL),
                                sizeof(plan_hold_fingerprint));
                    if (bson_iter_init_find(&iter, doc,
                                "settle_renew_granted") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        renew_granted = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc,
                                "settle_renew_carried") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        renew_carried = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc,
                                "settle_renew_reserved") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        renew_target_reserved = bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc,
                                "settle_renew_target") &&
                        BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(plan_renew_target,
                                bson_iter_utf8(&iter, NULL),
                                sizeof(plan_renew_target));
                    if (bson_iter_init_find(&iter, doc,
                                "settle_operation_id") &&
                        BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(plan_operation,
                                bson_iter_utf8(&iter, NULL),
                                sizeof(plan_operation));
                    if (bson_iter_init_find(&iter, doc,
                                "settle_usage_fingerprint") &&
                        BSON_ITER_HOLDS_UTF8(&iter))
                        ogs_cpystrn(plan_fingerprint,
                                bson_iter_utf8(&iter, NULL),
                                sizeof(plan_fingerprint));
                    if (bson_iter_init_find(&iter, doc, "settle_state") &&
                        BSON_ITER_HOLDS_UTF8(&iter)) {
                        ogs_cpystrn(plan_state, bson_iter_utf8(&iter, NULL),
                                sizeof(plan_state));
                    }
                    if (bson_iter_init_find(&iter, doc, "settle_protocol") &&
                        BSON_ITER_HOLDS_NUMBER(&iter))
                        plan_protocol = (int)bson_iter_as_int64(&iter);
                    if (bson_iter_init_find(&iter, doc, "settle_fence") &&
                        BSON_ITER_HOLDS_NUMBER(&iter)) {
                        fence = bson_iter_as_int64(&iter);
                        fence_present = true;
                    }
                }
            }
            if (cursor) mongoc_cursor_destroy(cursor);
            bson_destroy(query);
            bson_destroy(opts);

            if (!adopted) {
                ogs_error("[ocs] settle_reservation: reservation is no "
                          "longer claimable: imsi=%s session=%s",
                        imsi, session_id);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
            /*
             * An adopted plan is only executable when it carries the fence
             * protocol. Plans without one (unversioned or protocol 2) cannot
             * be fenced and must never be applied again.
             */
            if ((plan_protocol != GY_MUTATION_PROTOCOL &&
                 plan_protocol != GY_MUTATION_PROTOCOL_HOLD &&
                 plan_protocol != GY_MUTATION_PROTOCOL_RENEW) ||
                !fence_present) {
                query = BCON_NEW("_id", BCON_OID(&resv_oid),
                        "state", BCON_UTF8("active"));
                update = BCON_NEW("$set", "{",
                        "settle_state", BCON_UTF8("recovery_required"),
                        "updated_at", BCON_UTF8(timestamp), "}");
                (void)ocs_db_update_one_count(
                        (mongoc_collection_t *)db_state.collection.reservation,
                        query, update, &error);
                bson_destroy(query);
                bson_destroy(update);
                ogs_error("[ocs] settle_reservation: adopted plan has no "
                          "fence, RECOVERY_REQUIRED imsi=%s session=%s "
                          "protocol=%d", imsi, session_id, plan_protocol);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
            if (strict_identity && operation_id && operation_id[0] &&
                plan_operation[0] &&
                strcmp(plan_operation, operation_id) != 0) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                ogs_error("[ocs] adopted plan operation mismatch imsi=%s "
                          "session=%s plan=%s request=%s",
                        imsi, session_id, plan_operation, operation_id);
                return OCS_DB_SETTLE_CONFLICT;
            }
            protocol_hold = (plan_protocol == GY_MUTATION_PROTOCOL_HOLD);
            protocol_renew = (plan_protocol == GY_MUTATION_PROTOCOL_RENEW);
            if (protocol_hold) {
                if (plan_held <= 0 || !plan_hold_target[0]) {
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    ogs_error("[ocs] adopted hold plan missing fields "
                              "imsi=%s session=%s", imsi, session_id);
                    return OCS_DB_SETTLE_ERROR;
                }
                held = plan_held;
            }
            ogs_warn("[ocs] settle_reservation: adopted concurrent plan "
                     "imsi=%s session=%s token=%s%s", imsi, session_id, token,
                    protocol_hold ? " (hold)" : "");
        }
    }

    if (db_test_hook)
        db_test_hook("before-settle-recheck");

    /*
     * Re-check the reservation after the claim. A competing worker may have
     * settled it between our read and the claim; in that case drop the claim
     * we just pushed instead of applying a second delta.
     */
    {
        bool active = false;
        query = BCON_NEW("_id", BCON_OID(&resv_oid));
        opts = BCON_NEW("limit", BCON_INT64(1));
        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, opts, NULL);
        if (cursor && mongoc_cursor_next(cursor, &doc) &&
            bson_iter_init_find(&iter, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&iter) &&
            !strcmp(bson_iter_utf8(&iter, NULL), "active"))
            active = true;
        if (cursor) mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);

        if (!active) {
            query = BCON_NEW(
                    "imsi", BCON_UTF8(imsi),
                    "settle_tokens", BCON_UTF8(token));
            update = BCON_NEW("$pull", "{", "settle_tokens",
                    BCON_UTF8(token), "}");
            (void)ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.balance,
                    query, update, &error);
            bson_destroy(query);
            bson_destroy(update);

            ogs_thread_mutex_unlock(&ctx->db_lock);
            ogs_warn("[ocs] settle_reservation: settled by another worker "
                     "after the claim imsi=%s session=%s", imsi, session_id);
            return OCS_DB_SETTLE_ALREADY_SETTLED;
        }
    }

    if (db_test_hook)
        db_test_hook("after-settle-claim");

    /* The plan token is authoritative once a plan is adopted. */
    snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s", token);
    snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s", token);

    if (db_test_hook)
        db_test_hook("before-settle-delta");

    {
        int64_t delta_reserved;

        if (protocol_renew) {
            /* Remove the old reservation and install the renewed one (carried
             * remainder + new grant) in the same balance update. */
            int64_t removed = (current_reserved < reserved) ?
                    current_reserved : reserved;
            delta_reserved = renew_target_reserved - removed;
        } else if (protocol_hold) {
            if (current_reserved < actual_debit)
                delta_reserved = -current_reserved;
            else
                delta_reserved = -actual_debit;
        } else if (current_reserved < reserved) {
            delta_reserved = -current_reserved;
        } else {
            delta_reserved = -reserved;
        }

        new_avail = current_available + released;
        if (new_avail < 0) new_avail = 0;

        /*
         * Step 4: Apply the balance delta exactly once.
         *
         * The write is guarded by the reservation _id; a retry after a crash
         * between the balance write and the reservation write re-uses the same
         * token, matches nothing, and therefore cannot debit twice.
         *
         * The token set is NOT a bounded history: it holds exactly the
         * settlements that are still in flight for this subscriber and the
         * entry is removed in step 6 once the reservation is settled. There is
         * therefore no eviction window in which a stuck reservation loses its
         * protection, however many later settlements complete.
         */
        if (released < 0) {
            /*
             * Overuse beyond the reservation debits the balance further.
             * The predicate is evaluated at write time so a stale snapshot
             * can never drive data_available negative.
             */
            query = BCON_NEW(
                    "imsi", BCON_UTF8(imsi),
                    "settle_tokens", BCON_UTF8(token),
                    "data_available", "{", "$gte",
                        BCON_INT64(-released), "}",
                    receipt_path, "{", "$exists", BCON_BOOL(false), "}",
                    fence_path, BCON_INT64(fence));
        } else {
            query = BCON_NEW(
                    "imsi", BCON_UTF8(imsi),
                    "settle_tokens", BCON_UTF8(token),
                    receipt_path, "{", "$exists", BCON_BOOL(false), "}",
                    fence_path, BCON_INT64(fence));
        }
        update = BCON_NEW(
                "$inc",
                "{",
                    "data_used", BCON_INT64(actual_debit),
                    "data_reserved", BCON_INT64(delta_reserved),
                    "data_available", BCON_INT64(released),
                    "version", BCON_INT64(1),
                "}",
                "$set",
                "{",
                    receipt_path, "{",
                        "token", BCON_UTF8(token),
                        "protocol", BCON_INT32(protocol_renew ?
                            GY_MUTATION_PROTOCOL_RENEW :
                            (protocol_hold ?
                                GY_MUTATION_PROTOCOL_HOLD :
                                GY_MUTATION_PROTOCOL)),
                        "renew_target", BCON_UTF8(plan_renew_target),
                        "renew_granted", BCON_INT64(renew_granted),
                        "renew_carried", BCON_INT64(renew_carried),
                        "renew_reserved",
                            BCON_INT64(renew_target_reserved),
                        "fence", BCON_INT64(fence),
                        "debit", BCON_INT64(actual_debit),
                        "reserved", BCON_INT64(reserved),
                        "released", BCON_INT64(released),
                        "held", BCON_INT64(held),
                        "hold_target", BCON_UTF8(plan_hold_target),
                        "operation_id", BCON_UTF8(operation_id ?
                            operation_id : ""),
                        "usage_fingerprint", BCON_UTF8(usage_fingerprint ?
                            usage_fingerprint : ""),
                        "used", BCON_INT64(settle_used),
                        "applied_at", BCON_UTF8(timestamp),
                    "}",
                    "updated_at", BCON_UTF8(timestamp),
                "}",
                "$pull",
                "{",
                    "settle_tokens", BCON_UTF8(token),
                "}");

        matched = ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.balance,
                query, update, &error);
        bson_destroy(query);
        bson_destroy(update);

        if (matched < 0) {
            ogs_error("[ocs] settle_reservation balance update failed: "
                      "imsi=%s session=%s token=%s error=%s",
                    imsi, session_id, token, error.message);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OCS_DB_SETTLE_ERROR;
        }

        if (matched == 0) {
            /*
             * Either the delta was applied by an earlier attempt of this same
             * settlement (token already recorded), or the subscriber has no
             * balance document at all.
             */
            int balance_exists = 0;
            query = BCON_NEW("imsi", BCON_UTF8(imsi));
            opts = BCON_NEW("limit", BCON_INT64(1));
            cursor = mongoc_collection_find_with_opts(
                    (mongoc_collection_t *)db_state.collection.balance,
                    query, opts, NULL);
            if (cursor && mongoc_cursor_next(cursor, &doc))
                balance_exists = 1;
            if (cursor) mongoc_cursor_destroy(cursor);
            bson_destroy(query);
            bson_destroy(opts);

            if (!balance_exists) {
                ogs_error("[ocs] settle_reservation: balance not found: "
                          "imsi=%s session=%s", imsi, session_id);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }

            /*
             * A token that is still present means the delta did not apply:
             * the write predicate (for example the availability guard for an
             * overuse settlement) was not satisfied. Fail closed instead of
             * pretending the settlement succeeded.
             */
            {
                bool token_left = false;

                if (balance_token_present(imsi, token, &token_left) != OGS_OK) {
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    return OCS_DB_SETTLE_ERROR;
                }
                if (token_left) {
                    int still_active;

                    query = BCON_NEW("_id", BCON_OID(&resv_oid),
                            "state", BCON_UTF8("active"));
                    update = BCON_NEW("$set", "{",
                            "settle_state", BCON_UTF8("recovery_required"),
                            "updated_at", BCON_UTF8(timestamp), "}");
                    still_active = ocs_db_update_one_count(
                            (mongoc_collection_t *)db_state.collection.reservation,
                            query, update, &error);
                    bson_destroy(query);
                    bson_destroy(update);
                    if (still_active == 0) {
                        /*
                         * The reservation left "active": a newer owner
                         * completed it and the fence moved on. This attempt's
                         * authorization is obsolete, which is exactly the
                         * outcome the fence is for.
                         */
                        ogs_warn("[ocs] settle_reservation: authorization "
                                 "fenced by a newer owner, already settled "
                                 "imsi=%s session=%s", imsi, session_id);
                        ogs_thread_mutex_unlock(&ctx->db_lock);
                        return OCS_DB_SETTLE_ALREADY_SETTLED;
                    }
                    ogs_error("[ocs] settle_reservation: delta predicate not "
                              "satisfied, RECOVERY_REQUIRED imsi=%s session=%s "
                              "token=%s fence=%ld released=%ld",
                            imsi, session_id, token, (long)fence,
                            (long)released);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    return OCS_DB_SETTLE_ERROR;
                }
            }

            /*
             * The token is gone. That only proves the delta applied when the
             * durable receipt is present; without it the state is
             * contradictory and must not be finalised as applied.
             */
            {
                bool receipt_now = false;
                int still_active;

                if (balance_read_ledger_locked(imsi, token, NULL, NULL,
                            NULL, 0, &receipt_now) != OGS_OK) {
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    return OCS_DB_SETTLE_ERROR;
                }
                if (!receipt_now) {
                    query = BCON_NEW("_id", BCON_OID(&resv_oid),
                            "state", BCON_UTF8("active"));
                    update = BCON_NEW("$set", "{",
                            "settle_state", BCON_UTF8("recovery_required"),
                            "updated_at", BCON_UTF8(timestamp), "}");
                    still_active = ocs_db_update_one_count(
                            (mongoc_collection_t *)
                                db_state.collection.reservation,
                            query, update, &error);
                    bson_destroy(query);
                    bson_destroy(update);
                    if (still_active == 0) {
                        ogs_warn("[ocs] settle_reservation: already terminal "
                                 "imsi=%s session=%s", imsi, session_id);
                        ogs_thread_mutex_unlock(&ctx->db_lock);
                        return OCS_DB_SETTLE_ALREADY_SETTLED;
                    }
                    ogs_error("[ocs] settle_reservation: token absent without "
                              "an applied receipt, RECOVERY_REQUIRED "
                              "imsi=%s session=%s", imsi, session_id);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    return OCS_DB_SETTLE_ERROR;
                }
            }

            ogs_warn("[ocs] settle_reservation: token=%s already applied, "
                     "skipping balance write imsi=%s session=%s",
                    token, imsi, session_id);
        }

        if (protocol_hold) {
            if (gy_ensure_hold_reservation_locked(imsi,
                        source_resv_token[0] ? source_resv_token : token,
                        plan_hold_target, held,
                        plan_hold_operation[0] ? plan_hold_operation :
                            operation_id,
                        plan_hold_fingerprint[0] ? plan_hold_fingerprint :
                            usage_fingerprint,
                        settle_used, reserved, timestamp) != OGS_OK) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
            if (held_octets_out) *held_octets_out = held;
            if (hold_target_out && hold_target_len)
                ogs_cpystrn(hold_target_out, plan_hold_target,
                        hold_target_len);
            ogs_info("[ocs] hold settlement applied imsi=%s session=%s "
                     "source=%s target=%s used=%ld held=%ld op=%s",
                    imsi, session_id,
                    source_resv_token[0] ? source_resv_token : token,
                    plan_hold_target, (long)settle_used, (long)held,
                    plan_hold_operation[0] ? plan_hold_operation :
                        (operation_id ? operation_id : ""));
        }

        if (protocol_renew && renew_target_reserved > 0) {
            if (!renew_req || !plan_renew_target[0]) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                ogs_error("[ocs] renew settlement missing request/target "
                          "imsi=%s session=%s token=%s",
                        imsi, session_id, token);
                return OCS_DB_SETTLE_ERROR;
            }
            if (gy_ensure_renew_reservation_locked(imsi,
                        source_resv_token[0] ? source_resv_token : token,
                        plan_renew_target, renew_target_reserved,
                        renew_granted, renew_carried,
                        plan_operation[0] ? plan_operation : operation_id,
                        plan_fingerprint[0] ? plan_fingerprint :
                            usage_fingerprint,
                        renew_req, settle_used, reserved,
                        timestamp) != OGS_OK) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
            ogs_info("[ocs] renewal settlement applied imsi=%s session=%s "
                     "source=%s target=%s used=%ld carried=%ld granted=%ld "
                     "reserved=%ld op=%s",
                    imsi, session_id,
                    source_resv_token[0] ? source_resv_token : token,
                    plan_renew_target, (long)settle_used,
                    (long)renew_carried, (long)renew_granted,
                    (long)renew_target_reserved,
                    plan_operation[0] ? plan_operation :
                        (operation_id ? operation_id : ""));
        }

        if (db_test_hook)
            db_test_hook("after-settle-delta");

        /* Record that the delta is durable. A failure here is harmless: the
         * receipt in the balance document is the authoritative evidence.
         * The state guard keeps a stale worker from downgrading a settled
         * reservation back to "applied". */
        query = BCON_NEW(
                "_id", BCON_OID(&resv_oid),
                "state", BCON_UTF8("active"));
        update = BCON_NEW(
                "$set", "{",
                    "settle_state", BCON_UTF8("applied"),
                    "updated_at", BCON_UTF8(timestamp),
                "}");
        (void)ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, update, &error);
        bson_destroy(query);
        bson_destroy(update);

finalise:
        if (db_test_hook)
            db_test_hook("before-settle-finalise");

        if (is_hold_reservation && !(operation_id && operation_id[0]))
            ogs_warn("[ocs] hold reservation released without final usage "
                     "imsi=%s session=%s token=%s used=%ld reserved=%ld "
                     "released=%ld",
                    imsi, session_id, token, (long)settle_used,
                    (long)reserved, (long)released);

        /*
         * Step 5: Finalise the reservation document. Only reached once the
         * balance delta is durable. A zero match is only acceptable when the
         * reservation is already settled.
         */
        query = BCON_NEW(
                "_id", BCON_OID(&resv_oid),
                "state", BCON_UTF8("active"));
        update = BCON_NEW(
                "$set",
                "{",
                    "state", BCON_UTF8("settled"),
                    "settle_state", BCON_UTF8("settled"),
                    "settle_token", BCON_UTF8(token),
                    "settle_operation_id", BCON_UTF8(
                        plan_operation[0] ? plan_operation :
                        (operation_id ? operation_id : "")),
                    "settle_usage_fingerprint", BCON_UTF8(
                        plan_fingerprint[0] ? plan_fingerprint :
                        (usage_fingerprint ? usage_fingerprint : "")),
                    "used_octets", BCON_INT64(settle_used),
                    "released_octets", BCON_INT64(
                            (released >= 0) ? released : 0),
                    "overuse_octets", BCON_INT64(overuse),
                    "held_octets", BCON_INT64(protocol_hold ? held : 0),
                    "hold_target_reservation_id", BCON_UTF8(
                        protocol_hold ? plan_hold_target : ""),
                    "hold_operation_id", BCON_UTF8(
                        protocol_hold ? plan_hold_operation : ""),
                    "hold_usage_fingerprint", BCON_UTF8(
                        protocol_hold ? plan_hold_fingerprint : ""),
                    "hold_state", BCON_UTF8(
                        is_hold_reservation ?
                            (operation_id && operation_id[0] ?
                                "final_usage_settled" :
                                "released_without_final_usage") :
                            (protocol_hold ? "hold_source_settled" :
                             (protocol_renew ? "renew_source_settled" : ""))),
                    "final_usage_missing", BCON_BOOL(
                        is_hold_reservation &&
                        !(operation_id && operation_id[0])),
                    "hold_final_reported_octets", BCON_INT64(
                        is_hold_reservation ? settle_used : 0),
                    "renew_target_reservation_id", BCON_UTF8(
                        protocol_renew ? plan_renew_target : ""),
                    "renew_granted_octets", BCON_INT64(
                        protocol_renew ? renew_granted : 0),
                    "renew_carried_octets", BCON_INT64(
                        protocol_renew ? renew_carried : 0),
                    "renew_target_reserved_octets", BCON_INT64(
                        protocol_renew ? renew_target_reserved : 0),
                    "renew_operation_id", BCON_UTF8(
                        protocol_renew ?
                            (plan_operation[0] ? plan_operation :
                             (operation_id ? operation_id : "")) : ""),
                    "renew_usage_fingerprint", BCON_UTF8(
                        protocol_renew ?
                            (plan_fingerprint[0] ? plan_fingerprint :
                             (usage_fingerprint ? usage_fingerprint : "")) :
                            ""),
                    "updated_at", BCON_UTF8(timestamp),
                    "settled_at", BCON_UTF8(timestamp),
                "}");

        matched = ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, update, &error);
        bson_destroy(query);
        bson_destroy(update);

        if (matched < 0) {
            ogs_error("[ocs] settle_reservation reservation update failed: "
                      "imsi=%s session=%s token=%s error=%s",
                    imsi, session_id, token, error.message);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OCS_DB_SETTLE_ERROR;
        }

        if (matched == 0) {
            int already_settled = 0;
            query = BCON_NEW("_id", BCON_OID(&resv_oid));
            opts = BCON_NEW("limit", BCON_INT64(1));
            cursor = mongoc_collection_find_with_opts(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    query, opts, NULL);
            if (cursor && mongoc_cursor_next(cursor, &doc) &&
                bson_iter_init_find(&iter, doc, "state") &&
                BSON_ITER_HOLDS_UTF8(&iter) &&
                !strcmp(bson_iter_utf8(&iter, NULL), "settled"))
                already_settled = 1;
            if (cursor) mongoc_cursor_destroy(cursor);
            bson_destroy(query);
            bson_destroy(opts);

            if (!already_settled) {
                /*
                 * The delta is durable but the reservation could not be
                 * closed. Record the contradiction instead of guessing on the
                 * next attempt.
                 */
                query = BCON_NEW(
                        "_id", BCON_OID(&resv_oid),
                        "state", BCON_UTF8("active"));
                update = BCON_NEW(
                        "$set", "{",
                            "settle_state", BCON_UTF8("recovery_required"),
                            "updated_at", BCON_UTF8(timestamp),
                        "}");
                (void)ocs_db_update_one_count(
                        (mongoc_collection_t *)
                            db_state.collection.reservation,
                        query, update, &error);
                bson_destroy(query);
                bson_destroy(update);
                ogs_error("[ocs] settle_reservation: reservation not settled "
                          "after balance write: imsi=%s session=%s token=%s "
                          "RECOVERY_REQUIRED", imsi, session_id, token);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
        }

        /*
         * Step 6: retire the applied receipt once the reservation is terminal.
         *
         * Retirement is itself a financial-protocol update: it requires the
         * receipt to still be ours and advances the epoch. Advancing here is
         * what fences a worker that captured the pre-delta epoch and wakes up
         * after retirement, when the receipt is already gone. A crash before
         * this step leaves the receipt; the next attempt finalises and retires
         * it, so receipts are bounded by reservations whose finalisation
         * crashed.
         */
        {
            char receipt_token_path[192];

            snprintf(receipt_token_path, sizeof(receipt_token_path),
                    "%s.token", receipt_path);
            query = BCON_NEW("imsi", BCON_UTF8(imsi),
                    receipt_token_path, BCON_UTF8(token));

            update = BCON_NEW(
                    "$unset", "{",
                        receipt_path, "",
                    "}",
                    "$pull", "{",
                        "settle_tokens", BCON_UTF8(token),
                    "}");
            matched = ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.balance,
                    query, update, &error);
            bson_destroy(query);
            bson_destroy(update);
            if (matched < 0) {
                ogs_error("[ocs] settle_reservation: receipt retirement "
                          "failed imsi=%s session=%s token=%s error=%s",
                        imsi, session_id, token, error.message);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OCS_DB_SETTLE_ERROR;
            }
            if (matched == 0) {
                ogs_warn("[ocs] settle_reservation: receipt absent at "
                         "retirement imsi=%s session=%s token=%s",
                        imsi, session_id, token);
            }
        }

        /*
         * The operation is terminal and its receipt is retired: move the
         * fence entry into the lossless archive. A failure here leaves the
         * fence in place (safe; the capacity-pressure sweeper retires it).
         */
        if (gy_retire_locked(imsi, token) < 0)
            ogs_warn("[ocs] settle_reservation: fence retirement deferred "
                     "imsi=%s token=%s", imsi, token);

        ogs_thread_mutex_unlock(&ctx->db_lock);
    }

    /* Report the durable balance, not a value derived from the pre-read. */
    {
        ocs_db_balance_t balance;
        if (ocs_db_find_balance_by_imsi(imsi, &balance) == OGS_OK)
            new_avail = balance.data_available;
    }

    if (new_available) *new_available = new_avail;
    if (exhausted) *exhausted = (new_avail <= 0) ? 1 : 0;

    ogs_info("[ocs] settle_reservation imsi=%s session=%s apn=%s "
             "used=%lu settle_used=%ld reserved=%ld actual_debit=%ld "
             "released=%ld overuse=%ld "
             "new_available=%ld exhausted=%d token=%s resumed=%d",
            imsi, session_id, apn,
            (unsigned long)used_octets, (long)settle_used, (long)reserved,
            (long)actual_debit,
            (long)((released >= 0) ? released : 0),
            (long)overuse,
            (long)new_avail, exhausted ? *exhausted : 0, token, resumed);

    if (renew_out) {
        memset(renew_out, 0, sizeof(*renew_out));
        if (protocol_renew) {
            renew_out->granted_octets = renew_granted;
            renew_out->carried_octets = renew_carried;
            renew_out->target_reserved_octets = renew_target_reserved;
            if (renew_target_reserved > 0)
                ogs_cpystrn(renew_out->target_reservation_id,
                        plan_renew_target,
                        sizeof(renew_out->target_reservation_id));
            renew_out->replayed = resumed;
        }
    }

    return OCS_DB_SETTLE_OK;
}

/*
 * Release an active reservation without settlement.
 *
 * Returns reserved - used to data_available after charging any usage that was
 * never settled, under the same durable mutation fence as settlement: the
 * reservation claim, its fence and the applied receipt are the only
 * authorization for the financial delta.
 */
int ocs_db_release_active_reservation(const char *imsi,
        const char *session_id, const char *apn)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char timestamp[32];

    int64_t reserved = 0;
    int64_t used = 0;
    int64_t return_amount = 0;
    int64_t plan_return = 0;
    int64_t plan_used = 0;
    int64_t release_charge = 0;
    int64_t fence = 0;
    int plan_protocol = 0;
    int plan_return_present = 0;
    int plan_used_present = 0;
    int fence_present = 0;
    int fence_installed = 0;
    bson_oid_t resv_oid;
    char token[25] = "";
    char plan_token[25] = "";
    char fence_path[160];
    char receipt_path[128];
    int have_oid = 0;
    int adopted = 0;
    int matched;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !session_id || !apn) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    /* Read the newest active reservation for the session. */
    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "apn", BCON_UTF8(apn),
            "state", BCON_UTF8("active"));
    opts = BCON_NEW(
            "limit", BCON_INT64(1),
            "sort", "{", "created_at", BCON_INT32(-1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_INT64(&iter))
            reserved = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "used_octets") &&
            BSON_ITER_HOLDS_INT64(&iter))
            used = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "_id") &&
            BSON_ITER_HOLDS_OID(&iter)) {
            bson_oid_copy(bson_iter_oid(&iter), &resv_oid);
            have_oid = 1;
        }
        if (bson_iter_init_find(&iter, doc, "release_token") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(plan_token, bson_iter_utf8(&iter, NULL),
                    sizeof(plan_token));
        if (bson_iter_init_find(&iter, doc, "release_return") &&
            BSON_ITER_HOLDS_NUMBER(&iter)) {
            plan_return = bson_iter_as_int64(&iter);
            plan_return_present = 1;
        }
        if (bson_iter_init_find(&iter, doc, "release_used") &&
            BSON_ITER_HOLDS_NUMBER(&iter)) {
            plan_used = bson_iter_as_int64(&iter);
            plan_used_present = 1;
        }
        if (bson_iter_init_find(&iter, doc, "release_protocol") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            plan_protocol = (int)bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "release_fence") &&
            BSON_ITER_HOLDS_NUMBER(&iter)) {
            fence = bson_iter_as_int64(&iter);
            fence_present = 1;
        }
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    if (!have_oid) {
        /* Nothing active: already released or never reserved. */
        ogs_thread_mutex_unlock(&ctx->db_lock);
        ogs_info("[ocs] release_reservation: no active reservation "
                 "imsi=%s session=%s", imsi, session_id);
        return OGS_OK;
    }

    bson_oid_to_string(&resv_oid, token);
    snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s", token);
    snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s", token);

    /*
     * Release conservation: usage reported on the reservation but never
     * settled is charged before the remaining quota is returned.
     *
     *   charge = used_octets
     *   return = reserved_octets - charge      (negative means real overuse)
     */
    release_charge = used;
    if (release_charge < 0) release_charge = 0;
    return_amount = reserved - release_charge;

    /* Applied evidence outranks the token and the plan. */
    {
        bool receipt_present = false;
        char receipt_token[64];

        if (balance_read_ledger_locked(imsi, token, NULL, NULL,
                    receipt_token, sizeof(receipt_token),
                    &receipt_present) != OGS_OK) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        }
        if (receipt_present) {
            if (!plan_token[0] || plan_protocol != GY_MUTATION_PROTOCOL ||
                strcmp(receipt_token, token) != 0) {
                query = BCON_NEW("_id", BCON_OID(&resv_oid),
                        "state", BCON_UTF8("active"));
                update = BCON_NEW("$set", "{",
                        "release_state", BCON_UTF8("recovery_required"),
                        "updated_at", BCON_UTF8(timestamp), "}");
                (void)ocs_db_update_one_count(
                        (mongoc_collection_t *)db_state.collection.reservation,
                        query, update, &error);
                bson_destroy(query);
                bson_destroy(update);
                ogs_error("[ocs] release_reservation: receipt without a "
                          "matching protocol plan, RECOVERY_REQUIRED "
                          "imsi=%s session=%s receipt=%s plan=%d",
                        imsi, session_id, receipt_token, plan_protocol);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OGS_ERROR;
            }
            ogs_cpystrn(token, plan_token, sizeof(token));
            if (plan_return_present)
                return_amount = plan_return;
            if (plan_used_present)
                release_charge = plan_used;
            adopted = 1;
            ogs_warn("[ocs] release_reservation: applied receipt found, "
                     "finalising without a delta imsi=%s session=%s",
                    imsi, session_id);
            goto release_finalise;
        }
    }

    if (plan_token[0]) {
        /*
         * An existing plan is only executable when it carries the fence
         * protocol; older plans cannot be fenced and must not be applied.
         */
        if (plan_protocol != GY_MUTATION_PROTOCOL || !fence_present) {
            query = BCON_NEW("_id", BCON_OID(&resv_oid),
                    "state", BCON_UTF8("active"));
            update = BCON_NEW("$set", "{",
                    "release_state", BCON_UTF8("recovery_required"),
                    "updated_at", BCON_UTF8(timestamp), "}");
            (void)ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    query, update, &error);
            bson_destroy(query);
            bson_destroy(update);
            ogs_error("[ocs] release_reservation: legacy plan has no fence, "
                      "RECOVERY_REQUIRED imsi=%s session=%s protocol=%d "
                      "token=%s", imsi, session_id, plan_protocol, plan_token);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        }
        ogs_cpystrn(token, plan_token, sizeof(token));
        if (plan_return_present)
            return_amount = plan_return;
        if (plan_used_present)
            release_charge = plan_used;
        adopted = 1;
        snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s",
                token);
        snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s", token);
    } else {
        int claim_rc;

        if (db_test_hook)
            db_test_hook("before-release-claim");

        /*
         * Install or adopt the claim and its fence. The fence is issued from
         * the balance-local monotonic counter and installed atomically with
         * the token, so a later claimant permanently invalidates ours.
         */
        claim_rc = balance_claim_token_locked(imsi, token, &fence,
                &fence_installed);

        if (claim_rc == OCS_DB_SETTLE_ALREADY_SETTLED) {
            ogs_warn("[ocs] release_reservation: mutation already applied "
                     "before the claim imsi=%s session=%s",
                    imsi, session_id);
            matched = 0;
        } else if (claim_rc != OGS_OK) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        } else {
            query = BCON_NEW(
                    "_id", BCON_OID(&resv_oid),
                    "state", BCON_UTF8("active"),
                    "release_token", "{", "$exists", BCON_BOOL(false), "}",
                    "settle_token", "{", "$exists", BCON_BOOL(false), "}");
            update = BCON_NEW(
                    "$set", "{",
                        "release_token", BCON_UTF8(token),
                        "release_state", BCON_UTF8("pending"),
                        "release_return", BCON_INT64(return_amount),
                        "release_used", BCON_INT64(release_charge),
                        "release_protocol", BCON_INT32(GY_MUTATION_PROTOCOL),
                        "release_fence", BCON_INT64(fence),
                        "updated_at", BCON_UTF8(timestamp),
                    "}");

            matched = ocs_db_update_one_count(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    query, update, &error);
            bson_destroy(query);
            bson_destroy(update);

            if (matched < 0) {
                ogs_error("[ocs] release_reservation claim failed: "
                          "imsi=%s session=%s error=%s", imsi, session_id,
                        error.message);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OGS_ERROR;
            }
        }

        if (matched == 0) {
            /*
             * A competing owner holds the reservation. Adopt its plan and
             * fence, or report the terminal state.
             */
            int plan_found = 0;

            query = BCON_NEW("_id", BCON_OID(&resv_oid));
            opts = BCON_NEW("limit", BCON_INT64(1));
            cursor = mongoc_collection_find_with_opts(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    query, opts, NULL);
            if (cursor && mongoc_cursor_next(cursor, &doc)) {
                if (bson_iter_init_find(&iter, doc, "state") &&
                    BSON_ITER_HOLDS_UTF8(&iter) &&
                    strcmp(bson_iter_utf8(&iter, NULL), "active") != 0) {
                    mongoc_cursor_destroy(cursor);
                    bson_destroy(query);
                    bson_destroy(opts);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    ogs_warn("[ocs] release_reservation: already terminal "
                             "imsi=%s session=%s", imsi, session_id);
                    return OGS_OK;
                }
                if (bson_iter_init_find(&iter, doc, "settle_token") &&
                    BSON_ITER_HOLDS_UTF8(&iter)) {
                    mongoc_cursor_destroy(cursor);
                    bson_destroy(query);
                    bson_destroy(opts);
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    ogs_error("[ocs] release_reservation: settlement in "
                              "progress imsi=%s session=%s",
                            imsi, session_id);
                    return OGS_ERROR;
                }
                if (bson_iter_init_find(&iter, doc, "release_token") &&
                    BSON_ITER_HOLDS_UTF8(&iter)) {
                    ogs_cpystrn(token, bson_iter_utf8(&iter, NULL),
                            sizeof(token));
                    plan_found = 1;
                }
                if (bson_iter_init_find(&iter, doc, "release_return") &&
                    BSON_ITER_HOLDS_NUMBER(&iter)) {
                    return_amount = bson_iter_as_int64(&iter);
                    plan_return_present = 1;
                }
                if (bson_iter_init_find(&iter, doc, "release_used") &&
                    BSON_ITER_HOLDS_NUMBER(&iter)) {
                    release_charge = bson_iter_as_int64(&iter);
                    plan_used_present = 1;
                }
                if (bson_iter_init_find(&iter, doc, "release_protocol") &&
                    BSON_ITER_HOLDS_NUMBER(&iter))
                    plan_protocol = (int)bson_iter_as_int64(&iter);
                if (bson_iter_init_find(&iter, doc, "release_fence") &&
                    BSON_ITER_HOLDS_NUMBER(&iter)) {
                    fence = bson_iter_as_int64(&iter);
                    fence_present = 1;
                }
            }
            if (cursor) mongoc_cursor_destroy(cursor);
            bson_destroy(query);
            bson_destroy(opts);

            if (!plan_found) {
                ogs_thread_mutex_unlock(&ctx->db_lock);
                ogs_info("[ocs] release_reservation: already released "
                         "imsi=%s session=%s", imsi, session_id);
                return OGS_OK;
            }
            if (plan_protocol != GY_MUTATION_PROTOCOL || !fence_present) {
                query = BCON_NEW("_id", BCON_OID(&resv_oid),
                        "state", BCON_UTF8("active"));
                update = BCON_NEW("$set", "{",
                        "release_state", BCON_UTF8("recovery_required"),
                        "updated_at", BCON_UTF8(timestamp), "}");
                (void)ocs_db_update_one_count(
                        (mongoc_collection_t *)db_state.collection.reservation,
                        query, update, &error);
                bson_destroy(query);
                bson_destroy(update);
                ogs_error("[ocs] release_reservation: adopted plan has no "
                          "fence, RECOVERY_REQUIRED imsi=%s session=%s "
                          "protocol=%d", imsi, session_id, plan_protocol);
                ogs_thread_mutex_unlock(&ctx->db_lock);
                return OGS_ERROR;
            }
            adopted = 1;
            snprintf(receipt_path, sizeof(receipt_path),
                    GY_RECEIPT_FIELD ".%s", token);
            snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s",
                    token);
            ogs_warn("[ocs] release_reservation: adopted concurrent plan "
                     "imsi=%s session=%s token=%s", imsi, session_id, token);
        }
    }

    if (db_test_hook)
        db_test_hook("after-release-claim");

    snprintf(receipt_path, sizeof(receipt_path), GY_RECEIPT_FIELD ".%s", token);
    snprintf(fence_path, sizeof(fence_path), GY_FENCE_FIELD ".%s", token);

    if (db_test_hook)
        db_test_hook("before-release-delta");

    /*
     * Atomic financial delta: exact fence, no applied receipt, live claim, and
     * (for overuse) enough availability. All of it or none of it.
     */
    if (return_amount < 0) {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "settle_tokens", BCON_UTF8(token),
                fence_path, BCON_INT64(fence),
                receipt_path, "{", "$exists", BCON_BOOL(false), "}",
                "data_available", "{", "$gte", BCON_INT64(-return_amount), "}");
    } else {
        query = BCON_NEW(
                "imsi", BCON_UTF8(imsi),
                "settle_tokens", BCON_UTF8(token),
                fence_path, BCON_INT64(fence),
                receipt_path, "{", "$exists", BCON_BOOL(false), "}");
    }
    update = BCON_NEW(
            "$inc", "{",
                "data_used", BCON_INT64(release_charge),
                "data_available", BCON_INT64(return_amount),
                "data_reserved", BCON_INT64(-reserved),
                "version", BCON_INT64(1),
            "}",
            "$set", "{",
                receipt_path, "{",
                    "token", BCON_UTF8(token),
                    "protocol", BCON_INT32(GY_MUTATION_PROTOCOL),
                    "fence", BCON_INT64(fence),
                    "debit", BCON_INT64(release_charge),
                    "reserved", BCON_INT64(reserved),
                    "released", BCON_INT64(return_amount),
                    "used", BCON_INT64(release_charge),
                    "applied_at", BCON_UTF8(timestamp),
                "}",
                "updated_at", BCON_UTF8(timestamp),
            "}",
            "$pull", "{", "settle_tokens", BCON_UTF8(token), "}");

    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[ocs] release_reservation balance update failed: %s",
                error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }
    if (matched == 0) {
        bool receipt_present = false;
        bool token_left = false;
        int still_active;

        if (balance_read_ledger_locked(imsi, token, NULL, NULL,
                    NULL, 0, &receipt_present) != OGS_OK ||
            balance_token_present(imsi, token, &token_left) != OGS_OK) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_ERROR;
        }
        if (receipt_present) {
            ogs_warn("[ocs] release_reservation: delta applied by another "
                     "attempt imsi=%s session=%s", imsi, session_id);
            goto release_finalise;
        }

        query = BCON_NEW("_id", BCON_OID(&resv_oid),
                "state", BCON_UTF8("active"));
        update = BCON_NEW("$set", "{",
                "release_state", BCON_UTF8("recovery_required"),
                "updated_at", BCON_UTF8(timestamp), "}");
        still_active = ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.reservation,
                query, update, &error);
        bson_destroy(query);
        bson_destroy(update);

        if (still_active == 0) {
            ogs_warn("[ocs] release_reservation: fenced by a newer owner, "
                     "already terminal imsi=%s session=%s",
                    imsi, session_id);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return OGS_OK;
        }
        ogs_error("[ocs] release_reservation: delta predicate not satisfied, "
                  "RECOVERY_REQUIRED imsi=%s session=%s token=%s fence=%ld "
                  "return=%ld token_present=%d",
                imsi, session_id, token, (long)fence,
                (long)return_amount, token_left);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }

    if (db_test_hook)
        db_test_hook("after-release-delta");

release_finalise:
    /* Terminal state, only from active. */
    query = BCON_NEW(
            "_id", BCON_OID(&resv_oid),
            "state", BCON_UTF8("active"));
    update = BCON_NEW(
            "$set", "{",
                "state", BCON_UTF8("released"),
                "release_state", BCON_UTF8("released"),
                "released_octets", BCON_INT64(return_amount > 0 ?
                        return_amount : 0),
                "settled_used_octets", BCON_INT64(release_charge),
                "release_protocol", BCON_INT32(GY_MUTATION_PROTOCOL),
                "release_fence", BCON_INT64(fence),
                "updated_at", BCON_UTF8(timestamp),
                "closed_at", BCON_UTF8(timestamp),
            "}");
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, update, &error);
    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        ogs_error("[ocs] release_reservation reservation update failed: %s",
                error.message);
        return OGS_ERROR;
    }
    if (matched == 0) {
        ogs_warn("[ocs] release_reservation: reservation already terminal "
                 "imsi=%s session=%s", imsi, session_id);
    }

    /*
     * Retire the applied receipt, guarded by the receipt token, then move the
     * fence into the archive (gy_retire_locked). After both steps the hot
     * state holds nothing for this operation; the archive keeps its exact
     * identity and a future claim is answered as already applied.
     */
    {
        char receipt_token_path[192];

        snprintf(receipt_token_path, sizeof(receipt_token_path),
                "%s.token", receipt_path);
        query = BCON_NEW("imsi", BCON_UTF8(imsi),
                receipt_token_path, BCON_UTF8(token));
        update = BCON_NEW(
                "$unset", "{", receipt_path, "", "}",
                "$pull", "{", "settle_tokens", BCON_UTF8(token), "}");
        (void)ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.balance,
                query, update, &error);
        bson_destroy(query);
        bson_destroy(update);
    }

    /* Move the terminal operation's fence into the lossless archive. */
    if (gy_retire_locked(imsi, token) < 0)
        ogs_warn("[ocs] release_reservation: fence retirement deferred "
                 "imsi=%s token=%s", imsi, token);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    ogs_info("[ocs] release_reservation imsi=%s session=%s apn=%s "
             "reserved=%ld used=%ld returned=%ld adopted=%d fence=%ld",
            imsi, session_id, apn, (long)reserved, (long)used,
            (long)return_amount, adopted, (long)fence);

    return OGS_OK;
}

/*
 * Close all active reservations for a session.
 * Does not modify balance (settlement should have been done first).
 */
int ocs_db_close_reservations_by_session(const char *session_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_error_t error;
    char timestamp[32];
    int closed_count = 0;
    int db_error = 0;
    int i;

    if (!db_state.initialized) return OCS_DB_CLOSE_ERROR;
    if (!session_id) return OCS_DB_CLOSE_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    /*
     * Loop: find an active reservation, then close it, repeat.
     * MONGOC_UPDATE_MULTI is not available in this libmongoc version.
     * Max 16 iterations as safety bound (normally 0-2 per session).
     */
    ogs_thread_mutex_lock(&ctx->db_lock);
    for (i = 0; i < 16; i++) {
        bson_t *find_query = BCON_NEW(
                "session_id", BCON_UTF8(session_id),
                "state", BCON_UTF8("active"));
        bson_t *find_opts = BCON_NEW(
                "limit", BCON_INT64(1),
                "projection", "{", "_id", BCON_INT32(1), "}");
        mongoc_cursor_t *cursor = NULL;
        const bson_t *doc = NULL;
        int found = 0;

        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                find_query, find_opts, NULL);

        found = mongoc_cursor_next(cursor, &doc) ? 1 : 0;
        mongoc_cursor_destroy(cursor);
        bson_destroy(find_query);
        bson_destroy(find_opts);

        if (!found) break;

        /* Close this reservation */
        {
            bson_t *query = BCON_NEW(
                    "session_id", BCON_UTF8(session_id),
                    "state", BCON_UTF8("active"));
            bson_t *update = BCON_NEW(
                    "$set",
                    "{",
                        "state", BCON_UTF8("closed"),
                        "updated_at", BCON_UTF8(timestamp),
                        "closed_at", BCON_UTF8(timestamp),
                    "}");

            if (!mongoc_collection_update(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
                ogs_error("[ocs] close_reservations update failed: %s",
                        error.message);
                bson_destroy(query);
                bson_destroy(update);
                db_error = 1;
                break;
            }
            bson_destroy(query);
            bson_destroy(update);
            closed_count++;
        }
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    ogs_info("[ocs] close_reservations session=%s closed=%d",
            session_id, closed_count);

    return db_error ? OCS_DB_CLOSE_ERROR : OCS_DB_CLOSE_OK;
}

/*
 * Invalidate an orphan reservation (metadata only, no balance change).
 * Changes reservation state from "active" to "orphaned".
 * Does NOT modify balance — the reservation was never reflected in balance.
 * Preserves original reserved_octets for audit.
 *
 * Matches on: session_id + imsi + state="active" + reserved_octets.
 * Sets: state="orphaned", orphaned_at, orphan_reason, cleanup_token,
 *       original_reserved_octets, balance_adjustment=0.
 */
int ocs_db_invalidate_orphan_reservation(
        const char *session_id, const char *imsi,
        int64_t expected_reserved_octets, const char *cleanup_token)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !imsi) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "imsi", BCON_UTF8(imsi),
            "state", BCON_UTF8("active"),
            "reserved_octets", BCON_INT64(expected_reserved_octets));
    update = BCON_NEW(
            "$set",
            "{",
                "state", BCON_UTF8("orphaned"),
                "orphaned_at", BCON_UTF8(timestamp),
                "orphan_reason", BCON_UTF8("NOT_REFLECTED_IN_BALANCE"),
                "cleanup_token", BCON_UTF8(cleanup_token ? cleanup_token : ""),
                "original_reserved_octets", BCON_INT64(expected_reserved_octets),
                "balance_adjustment", BCON_INT64(0),
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.reservation,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] invalidate_orphan_reservation failed: %s",
                error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    ogs_info("[ocs] invalidate_orphan_reservation session=%s imsi=%s "
             "bytes=%ld token=%s",
            session_id, imsi, (long)expected_reserved_octets,
            cleanup_token ? cleanup_token : "");
    return OGS_OK;
}

/*
 * Invalidate all active reservations for a session (mark as orphaned).
 * Used by ORPHAN recovery to mark target reservation without affecting balance.
 * Loops through all active reservations for the session.
 */
int ocs_db_invalidate_reservation_by_session(const char *session_id,
        const char *cleanup_token)
{
    ocs_context_t *ctx = ocs_self();
    bson_error_t error;
    char timestamp[32];
    int invalidated_count = 0;
    int i;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    /*
     * Loop: find an active reservation, then invalidate it, repeat.
     * Max 16 iterations as safety bound.
     */
    ogs_thread_mutex_lock(&ctx->db_lock);
    for (i = 0; i < 16; i++) {
        bson_t *find_query = BCON_NEW(
                "session_id", BCON_UTF8(session_id),
                "state", BCON_UTF8("active"));
        bson_t *find_opts = BCON_NEW(
                "limit", BCON_INT64(1),
                "projection", "{", "_id", BCON_INT32(1),
                "reserved_octets", BCON_INT32(1), "}");
        mongoc_cursor_t *cursor = NULL;
        const bson_t *doc = NULL;
        int found = 0;
        int64_t reserved_octets = 0;

        cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.reservation,
                find_query, find_opts, NULL);

        if (mongoc_cursor_next(cursor, &doc)) {
            found = 1;
            bson_iter_t iter;
            if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
                BSON_ITER_HOLDS_INT64(&iter))
                reserved_octets = bson_iter_int64(&iter);
        }
        mongoc_cursor_destroy(cursor);
        bson_destroy(find_query);
        bson_destroy(find_opts);

        if (!found) break;

        /* Invalidate this reservation */
        {
            bson_t *query = BCON_NEW(
                    "session_id", BCON_UTF8(session_id),
                    "state", BCON_UTF8("active"));
            bson_t *update = BCON_NEW(
                    "$set",
                    "{",
                        "state", BCON_UTF8("orphaned"),
                        "orphaned_at", BCON_UTF8(timestamp),
                        "orphan_reason", BCON_UTF8("LIFECYCLE_ORPHAN_RECOVERY"),
                        "cleanup_token", BCON_UTF8(cleanup_token ? cleanup_token : ""),
                        "original_reserved_octets", BCON_INT64(reserved_octets),
                        "balance_adjustment", BCON_INT64(0),
                        "updated_at", BCON_UTF8(timestamp),
                    "}");

            if (!mongoc_collection_update(
                    (mongoc_collection_t *)db_state.collection.reservation,
                    MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
                ogs_error("[ocs] invalidate_reservation_by_session failed: %s",
                        error.message);
                bson_destroy(query);
                bson_destroy(update);
                break;
            }
            bson_destroy(query);
            bson_destroy(update);
            invalidated_count++;
        }
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    ogs_info("[ocs] invalidate_reservation_by_session session=%s invalidated=%d token=%s",
            session_id, invalidated_count,
            cleanup_token ? cleanup_token : "");

    return OGS_OK;
}

/*
 * Helper: copy a BSON string field into a char buffer.
 * If the field is missing or not UTF-8, dst is left as-is (typically zeroed).
 */
static void bson_copy_string(const bson_t *doc, const char *field,
        char *dst, size_t dst_size)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_UTF8(&iter))
        ogs_cpystrn(dst, bson_iter_utf8(&iter, NULL), dst_size);
}

/*
 * Helper: copy a BSON int64 field. Returns 0 if missing.
 */
static int64_t bson_get_int64(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_INT64(&iter))
        return bson_iter_int64(&iter);
    return 0;
}

/*
 * Helper: copy a BSON int32 field. Returns 0 if missing.
 */
static int32_t bson_get_int32(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_INT32(&iter))
        return bson_iter_int32(&iter);
    return 0;
}

/*
 * Helper: copy a BSON bool field. Returns false if missing.
 */
static bool bson_get_bool(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_BOOL(&iter))
        return bson_iter_bool(&iter);
    return false;
}

int ocs_db_list_sessions(const char *imsi, const char *state, const char *apn,
        const char *interface_type,
        ocs_db_session_t *out, size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    size_t count = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    *total_count = 0;

    /* Build query with optional filters */
    query = bson_new();
    bool has_filter = false;

    if (imsi && *imsi) {
        BSON_APPEND_UTF8(query, "imsi", imsi);
        has_filter = true;
    }
    if (state && *state) {
        BSON_APPEND_UTF8(query, "state", state);
        has_filter = true;
    }
    if (apn && *apn) {
        BSON_APPEND_UTF8(query, "apn", apn);
        has_filter = true;
    }
    if (interface_type && *interface_type) {
        if (strcmp(interface_type, "gy") == 0) {
            /*
             * Historical Gy sessions lack interface_type field.
             * Match: interface_type="gy" OR
             *        (no interface_type AND no charging_type AND apn exists)
             * Ro has interface_type="ro" + charging_type="voice_time".
             * SMS events never create sessions.
             */
            bson_t or_arr;
            bson_t or_doc0, or_doc1, and_arr, and_d0, and_d1, and_d2,
                    exists_f, ne_obj, apn_exists;

            bson_init(&or_arr);

            /* {interface_type: "gy"} */
            bson_append_document_begin(&or_arr, "0", -1, &or_doc0);
            BSON_APPEND_UTF8(&or_doc0, "interface_type", "gy");
            bson_append_document_end(&or_arr, &or_doc0);

            /* {interface_type: {$exists:false}, charging_type: {$exists:false}, apn: {$ne:""}} */
            bson_append_document_begin(&or_arr, "1", -1, &or_doc1);
            BSON_APPEND_ARRAY_BEGIN(&or_doc1, "$and", &and_arr);
            bson_append_document_begin(&and_arr, "0", -1, &and_d0);
            bson_append_document_begin(&and_d0, "interface_type", -1, &exists_f);
            BSON_APPEND_BOOL(&exists_f, "$exists", false);
            bson_append_document_end(&and_d0, &exists_f);
            bson_append_document_end(&and_arr, &and_d0);
            bson_append_document_begin(&and_arr, "1", -1, &and_d1);
            bson_append_document_begin(&and_d1, "charging_type", -1, &ne_obj);
            BSON_APPEND_BOOL(&ne_obj, "$exists", false);
            bson_append_document_end(&and_d1, &ne_obj);
            bson_append_document_end(&and_arr, &and_d1);
            bson_append_document_begin(&and_arr, "2", -1, &and_d2);
            bson_append_document_begin(&and_d2, "apn", -1, &apn_exists);
            BSON_APPEND_UTF8(&apn_exists, "$ne", "");
            bson_append_document_end(&and_d2, &apn_exists);
            bson_append_document_end(&and_arr, &and_d2);
            bson_append_array_end(&or_doc1, &and_arr);
            bson_append_document_end(&or_arr, &or_doc1);

            BSON_APPEND_ARRAY(query, "$or", &or_arr);
            bson_destroy(&or_arr);
        } else {
            BSON_APPEND_UTF8(query, "interface_type", interface_type);
        }
        has_filter = true;
    }
    (void)has_filter;

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        (*total_count)++;
        if (count >= max_out) continue;

        ocs_db_session_t *s = &out[count];
        memset(s, 0, sizeof(*s));

        bson_copy_string(doc, "session_id", s->session_id, sizeof(s->session_id));
        bson_copy_string(doc, "imsi", s->imsi, sizeof(s->imsi));
        bson_copy_string(doc, "apn", s->apn, sizeof(s->apn));
        bson_copy_string(doc, "state", s->state, sizeof(s->state));

        bson_iter_t iter;
        if (bson_iter_init_find(&iter, doc, "cc_request_number") &&
            BSON_ITER_HOLDS_INT32(&iter))
            s->cc_request_number = bson_iter_int32(&iter);

        s->granted_total = bson_get_int64(doc, "granted_total");
        s->used_total = bson_get_int64(doc, "used_total");
        s->rating_group = bson_get_int64(doc, "rating_group");
        s->service_identifier = bson_get_int64(doc, "service_identifier");
        bson_copy_string(doc, "tariff_rule_id", s->tariff_rule_id, sizeof(s->tariff_rule_id));

        bson_copy_string(doc, "started_at", s->started_at, sizeof(s->started_at));
        bson_copy_string(doc, "last_update_at", s->last_update_at, sizeof(s->last_update_at));
        bson_copy_string(doc, "closed_at", s->closed_at, sizeof(s->closed_at));

        /* Ro fields */
        bson_copy_string(doc, "interface_type", s->interface_type, sizeof(s->interface_type));
        bson_copy_string(doc, "calling_party", s->calling_party, sizeof(s->calling_party));
        bson_copy_string(doc, "called_party", s->called_party, sizeof(s->called_party));
        bson_copy_string(doc, "service_context_id", s->service_context_id, sizeof(s->service_context_id));
        s->granted_seconds = bson_get_int64(doc, "granted_seconds");
        s->used_seconds = bson_get_int64(doc, "used_seconds");
        bson_copy_string(doc, "charging_type", s->charging_type, sizeof(s->charging_type));

        count++;
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    return OGS_OK;
}

int ocs_db_list_reservations(const char *imsi, const char *state,
        const char *apn, const char *session_id,
        const char *interface_type,
        ocs_db_reservation_t *out, size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    size_t count = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    *total_count = 0;

    /* Build query with optional filters */
    query = bson_new();

    if (imsi && *imsi)
        BSON_APPEND_UTF8(query, "imsi", imsi);
    if (state && *state)
        BSON_APPEND_UTF8(query, "state", state);
    if (apn && *apn)
        BSON_APPEND_UTF8(query, "apn", apn);
    if (session_id && *session_id)
        BSON_APPEND_UTF8(query, "session_id", session_id);
    if (interface_type && *interface_type) {
        if (strcmp(interface_type, "gy") == 0) {
            /*
             * Historical Gy reservations lack interface_type field.
             * All have charging_type="data_volume".
             * Ro has interface_type="ro". SMS never creates reservations.
             */
            bson_t or_arr;
            bson_t or_doc0, or_doc1, exists_f;

            bson_init(&or_arr);

            bson_append_document_begin(&or_arr, "0", -1, &or_doc0);
            BSON_APPEND_UTF8(&or_doc0, "interface_type", "gy");
            bson_append_document_end(&or_arr, &or_doc0);

            bson_append_document_begin(&or_arr, "1", -1, &or_doc1);
            bson_append_document_begin(&or_doc1, "interface_type", -1, &exists_f);
            BSON_APPEND_BOOL(&exists_f, "$exists", false);
            bson_append_document_end(&or_doc1, &exists_f);
            BSON_APPEND_UTF8(&or_doc1, "charging_type", "data_volume");
            bson_append_document_end(&or_arr, &or_doc1);

            BSON_APPEND_ARRAY(query, "$or", &or_arr);
            bson_destroy(&or_arr);
        } else {
            BSON_APPEND_UTF8(query, "interface_type", interface_type);
        }
    }

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        (*total_count)++;
        if (count >= max_out) continue;

        ocs_db_reservation_t *r = &out[count];
        memset(r, 0, sizeof(*r));

        bson_copy_string(doc, "session_id", r->session_id, sizeof(r->session_id));
        bson_copy_string(doc, "imsi", r->imsi, sizeof(r->imsi));
        bson_copy_string(doc, "apn", r->apn, sizeof(r->apn));
        bson_copy_string(doc, "charging_type", r->charging_type, sizeof(r->charging_type));
        bson_copy_string(doc, "grant_cc_request_type",
                r->grant_cc_request_type, sizeof(r->grant_cc_request_type));

        bson_iter_t iter;
        if (bson_iter_init_find(&iter, doc, "grant_cc_request_number") &&
            BSON_ITER_HOLDS_INT32(&iter))
            r->grant_cc_request_number = bson_iter_int32(&iter);

        r->reserved_octets = bson_get_int64(doc, "reserved_octets");
        r->used_octets = bson_get_int64(doc, "used_octets");
        r->released_octets = bson_get_int64(doc, "released_octets");
        r->overuse_octets = bson_get_int64(doc, "overuse_octets");
        r->granted_octets = bson_get_int64(doc, "granted_octets");
        r->validity_time = bson_get_int32(doc, "validity_time");
        r->final_unit = bson_get_bool(doc, "final_unit");

        if (bson_iter_init_find(&iter, doc, "final_unit_action") &&
            BSON_ITER_HOLDS_INT32(&iter))
            r->final_unit_action = bson_iter_int32(&iter);

        bson_copy_string(doc, "state", r->state, sizeof(r->state));
        r->rating_group = bson_get_int64(doc, "rating_group");
        r->service_identifier = bson_get_int64(doc, "service_identifier");
        bson_copy_string(doc, "tariff_rule_id", r->tariff_rule_id, sizeof(r->tariff_rule_id));
        bson_copy_string(doc, "created_at", r->created_at, sizeof(r->created_at));
        bson_copy_string(doc, "settled_at", r->settled_at, sizeof(r->settled_at));
        bson_copy_string(doc, "closed_at", r->closed_at, sizeof(r->closed_at));

        count++;
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    return OGS_OK;
}

static int db_count_documents(void *coll, bson_t *filter, int64_t *count);

int ocs_db_list_usage_records(const char *imsi, const char *apn,
        const char *session_id, const char *cc_request_type,
        int charged_filter, const char *interface_type,
        const char *charging_type,
        ocs_db_usage_record_t *out, size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    size_t count = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    *total_count = 0;

    query = bson_new();

    if (imsi && *imsi)
        BSON_APPEND_UTF8(query, "imsi", imsi);
    if (apn && *apn)
        BSON_APPEND_UTF8(query, "apn", apn);
    if (session_id && *session_id)
        BSON_APPEND_UTF8(query, "session_id", session_id);
    if (cc_request_type && *cc_request_type)
        BSON_APPEND_UTF8(query, "cc_request_type", cc_request_type);
    if (charged_filter >= 0)
        BSON_APPEND_BOOL(query, "charged", charged_filter ? true : false);
    if (charging_type && *charging_type)
        BSON_APPEND_UTF8(query, "charging_type", charging_type);

    /*
     * Historical Gy usage records (pre-SMS) lack the interface_type field;
     * they only have charging_type="data_volume".  When filtering for "gy",
     * match either interface_type="gy" OR (no interface_type AND
     * charging_type="data_volume") so the old records are included.
     */
    if (interface_type && *interface_type) {
        if (strcmp(interface_type, "gy") == 0) {
            bson_t or_arr;
            bson_t or_doc0, or_doc1, exists_doc;
            bson_init(&or_arr);

            /* {interface_type: "gy"} */
            bson_append_document_begin(&or_arr, "0", -1, &or_doc0);
            BSON_APPEND_UTF8(&or_doc0, "interface_type", "gy");
            bson_append_document_end(&or_arr, &or_doc0);

            /* {interface_type: {$exists: false}, charging_type: "data_volume"} */
            bson_append_document_begin(&or_arr, "1", -1, &or_doc1);
            bson_append_document_begin(&or_doc1, "interface_type", -1, &exists_doc);
            BSON_APPEND_BOOL(&exists_doc, "$exists", false);
            bson_append_document_end(&or_doc1, &exists_doc);
            BSON_APPEND_UTF8(&or_doc1, "charging_type", "data_volume");
            bson_append_document_end(&or_arr, &or_doc1);

            BSON_APPEND_ARRAY(query, "$or", &or_arr);
            bson_destroy(&or_arr);
        } else {
            BSON_APPEND_UTF8(query, "interface_type", interface_type);
        }
    }

    ogs_thread_mutex_lock(&ctx->db_lock);

    /* Get real total count for pagination */
    {
        int64_t n = 0;
        if (db_count_documents(db_state.collection.usage, query, &n) == OGS_OK)
            *total_count = (size_t)n;
    }

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        if (count >= max_out) continue;

        ocs_db_usage_record_t *u = &out[count];
        memset(u, 0, sizeof(*u));

        bson_copy_string(doc, "session_id", u->session_id, sizeof(u->session_id));
        bson_copy_string(doc, "imsi", u->imsi, sizeof(u->imsi));
        bson_copy_string(doc, "apn", u->apn, sizeof(u->apn));
        bson_copy_string(doc, "cc_request_type",
                u->cc_request_type, sizeof(u->cc_request_type));

        if (bson_iter_init_find(&iter, doc, "cc_request_number") &&
            BSON_ITER_HOLDS_INT32(&iter))
            u->cc_request_number = bson_iter_int32(&iter);

        u->input_octets = bson_get_int64(doc, "input_octets");
        u->output_octets = bson_get_int64(doc, "output_octets");
        u->total_octets = bson_get_int64(doc, "total_octets");

        bson_copy_string(doc, "charging_type",
                u->charging_type, sizeof(u->charging_type));

        u->charged = bson_get_bool(doc, "charged");

        if (bson_iter_init_find(&iter, doc, "result_code") &&
            BSON_ITER_HOLDS_INT32(&iter))
            u->result_code = bson_iter_int32(&iter);

        u->granted_octets = bson_get_int64(doc, "granted_octets");
        u->validity_time = bson_get_int32(doc, "validity_time");
        u->final_unit = bson_get_bool(doc, "final_unit");

        if (bson_iter_init_find(&iter, doc, "final_unit_action") &&
            BSON_ITER_HOLDS_INT32(&iter))
            u->final_unit_action = bson_iter_int32(&iter);

        u->rating_group = bson_get_int64(doc, "rating_group");
        u->service_identifier = bson_get_int64(doc, "service_identifier");
        bson_copy_string(doc, "tariff_rule_id", u->tariff_rule_id, sizeof(u->tariff_rule_id));

        bson_copy_string(doc, "created_at", u->created_at, sizeof(u->created_at));

        /* Ro fields */
        bson_copy_string(doc, "interface_type", u->interface_type, sizeof(u->interface_type));
        bson_copy_string(doc, "service_context_id", u->service_context_id, sizeof(u->service_context_id));
        u->granted_seconds = bson_get_int64(doc, "granted_seconds");
        u->used_seconds = bson_get_int64(doc, "used_seconds");
        u->settled_reservation_seconds =
            bson_get_int64(doc, "settled_reservation_seconds");
        u->released_seconds = bson_get_int64(doc, "released_seconds");
        u->overuse_seconds = bson_get_int64(doc, "overuse_seconds");

        count++;
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    return OGS_OK;
}

int ocs_db_list_events(const char *imsi, const char *event_type,
        const char *action, const char *operator_name,
        ocs_db_event_t *out, size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    size_t count = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    *total_count = 0;

    query = bson_new();

    if (imsi && *imsi)
        BSON_APPEND_UTF8(query, "imsi", imsi);
    if (event_type && *event_type)
        BSON_APPEND_UTF8(query, "event_type", event_type);
    if (action && *action)
        BSON_APPEND_UTF8(query, "action", action);
    if (operator_name && *operator_name)
        BSON_APPEND_UTF8(query, "operator", operator_name);

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.event,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        (*total_count)++;
        if (count >= max_out) continue;

        ocs_db_event_t *e = &out[count];
        memset(e, 0, sizeof(*e));

        bson_copy_string(doc, "imsi", e->imsi, sizeof(e->imsi));
        bson_copy_string(doc, "event_type", e->event_type, sizeof(e->event_type));
        bson_copy_string(doc, "action", e->action, sizeof(e->action));

        e->delta = bson_get_int64(doc, "delta");

        bson_copy_string(doc, "reason", e->reason, sizeof(e->reason));
        bson_copy_string(doc, "operator", e->operator_name, sizeof(e->operator_name));
        bson_copy_string(doc, "source", e->source, sizeof(e->source));

        /* before/after balance snapshots (nested objects) */
        if (bson_iter_init_find(&iter, doc, "before") &&
            BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            bson_t before_doc;
            const uint8_t *buf;
            uint32_t len;
            bson_iter_document(&iter, &len, &buf);
            if (bson_init_static(&before_doc, buf, len)) {
                e->before_data_total = bson_get_int64(&before_doc, "data_total");
                e->before_data_used = bson_get_int64(&before_doc, "data_used");
                e->before_data_reserved = bson_get_int64(&before_doc, "data_reserved");
                e->before_data_available = bson_get_int64(&before_doc, "data_available");
                bson_destroy(&before_doc);
            }
        }

        if (bson_iter_init_find(&iter, doc, "after") &&
            BSON_ITER_HOLDS_DOCUMENT(&iter)) {
            bson_t after_doc;
            const uint8_t *buf;
            uint32_t len;
            bson_iter_document(&iter, &len, &buf);
            if (bson_init_static(&after_doc, buf, len)) {
                e->after_data_total = bson_get_int64(&after_doc, "data_total");
                e->after_data_used = bson_get_int64(&after_doc, "data_used");
                e->after_data_reserved = bson_get_int64(&after_doc, "data_reserved");
                e->after_data_available = bson_get_int64(&after_doc, "data_available");
                bson_destroy(&after_doc);
            }
        }

        /* cycle_reset specific fields */
        e->data_total = bson_get_int64(doc, "data_total");
        e->previous_used = bson_get_int64(doc, "previous_used");
        e->previous_reserved = bson_get_int64(doc, "previous_reserved");

        if (bson_iter_init_find(&iter, doc, "closed_sessions") &&
            BSON_ITER_HOLDS_INT32(&iter))
            e->closed_sessions = bson_iter_int32(&iter);
        if (bson_iter_init_find(&iter, doc, "closed_reservations") &&
            BSON_ITER_HOLDS_INT32(&iter))
            e->closed_reservations = bson_iter_int32(&iter);

        /* created_at: could be ISODate or string */
        if (bson_iter_init_find(&iter, doc, "created_at")) {
            if (BSON_ITER_HOLDS_UTF8(&iter)) {
                ogs_cpystrn(e->created_at, bson_iter_utf8(&iter, NULL),
                        sizeof(e->created_at));
            } else if (BSON_ITER_HOLDS_DATE_TIME(&iter)) {
                int64_t ms = bson_iter_date_time(&iter);
                time_t secs = (time_t)(ms / 1000);
                struct tm tm_val;
                gmtime_r(&secs, &tm_val);
                snprintf(e->created_at, sizeof(e->created_at),
                        "%04d-%02d-%02dT%02d:%02d:%02dZ",
                        (int)(tm_val.tm_year + 1900), (int)(tm_val.tm_mon + 1),
                        (int)tm_val.tm_mday, (int)tm_val.tm_hour,
                        (int)tm_val.tm_min, (int)tm_val.tm_sec);
            }
        }

        count++;
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    return OGS_OK;
}

/*
 * Count documents matching a filter in a collection.
 * Returns OGS_OK on success, *count receives the result.
 * Returns OGS_ERROR on failure.
 */
static int db_count_documents(void *coll, bson_t *filter, int64_t *count)
{
    bson_error_t error;
    int64_t n;

    if (!coll || !count) return OGS_ERROR;

    n = mongoc_collection_count_documents(
            (mongoc_collection_t *)coll, filter, NULL, NULL, NULL, &error);
    if (n < 0) {
        ogs_warn("[ocs] db_count_documents failed: %s", error.message);
        return OGS_ERROR;
    }

    *count = n;
    return OGS_OK;
}

int ocs_db_count_active_sessions(int64_t *count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    int ret;

    if (!db_state.initialized || !count) return OGS_ERROR;

    query = BCON_NEW("state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    ret = db_count_documents(db_state.collection.session, query, count);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    return ret;
}

int ocs_db_count_active_reservations(int64_t *count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    int ret;

    if (!db_state.initialized || !count) return OGS_ERROR;

    query = BCON_NEW("state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    ret = db_count_documents(db_state.collection.reservation, query, count);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    return ret;
}

int ocs_db_count_active_subscribers(int64_t *count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    int ret;

    if (!db_state.initialized || !count) return OGS_ERROR;

    query = BCON_NEW("status", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    ret = db_count_documents(db_state.collection.subscriber, query, count);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    return ret;
}

int ocs_db_count_active_ro_sessions(int64_t *count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    int ret;

    if (!db_state.initialized || !count) return OGS_ERROR;

    query = BCON_NEW(
            "interface_type", BCON_UTF8("ro"),
            "state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    ret = db_count_documents(db_state.collection.session, query, count);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    return ret;
}

int ocs_db_count_active_ro_reservations(int64_t *count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    int ret;

    if (!db_state.initialized || !count) return OGS_ERROR;

    query = BCON_NEW(
            "interface_type", BCON_UTF8("ro"),
            "state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    ret = db_count_documents(db_state.collection.reservation, query, count);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    return ret;
}

int ocs_db_get_voice_balance_summary(int64_t *voice_available, int64_t *voice_reserved)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_t *query;
    int64_t total_avail = 0, total_res = 0;

    if (!db_state.initialized || !voice_available || !voice_reserved)
        return OGS_ERROR;

    query = bson_new();

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        total_avail += bson_get_int64(doc, "voice_available");
        total_res += bson_get_int64(doc, "voice_reserved");
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    *voice_available = total_avail;
    *voice_reserved = total_res;
    return OGS_OK;
}

/*
 * Sum sms_available and sms_used across all subscribers.
 * Missing fields treated as 0. Supports int32 and int64.
 */
int ocs_db_get_sms_balance_summary(int64_t *sms_available, int64_t *sms_used)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_t *query;
    int64_t total_avail = 0, total_used = 0;

    if (!db_state.initialized || !sms_available || !sms_used)
        return OGS_ERROR;

    query = bson_new();

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.balance,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        total_avail += bson_get_int64(doc, "sms_available");
        total_used += bson_get_int64(doc, "sms_used");
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    *sms_available = total_avail;
    *sms_used = total_used;
    return OGS_OK;
}

/*
 * SMS event charging: debit sms_used and decrease sms_available atomically.
 * count is typically 1 (one SMS = one event).
 */
int ocs_db_debit_sms(const char *imsi, int64_t count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    int matched;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !imsi[0] || count <= 0) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    /*
     * Conditional atomic debit.
     *
     * The selector requires sms_available >= count, so MongoDB itself rejects
     * a debit that would overdraw the balance. This is the only serialization
     * point that also covers two different Session-Ids of the same IMSI, or a
     * second OCS process: the Session-Id lock pool does not.
     */
    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "sms_available", "{", "$gte", BCON_INT64(count), "}");
    update = BCON_NEW(
            "$inc", "{",
                "sms_used", BCON_INT64(count),
                "sms_available", BCON_INT64(-count),
            "}",
            "$set", "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[ocs] MongoDB debit_sms failed: imsi=%s count=%ld error=%s",
                imsi, (long)count, error.message);
        return OGS_ERROR;
    }

    if (matched == 0) {
        ocs_db_balance_t balance;
        if (ocs_db_find_balance_by_imsi(imsi, &balance) != OGS_OK) {
            ogs_error("[ocs] debit_sms: balance document missing: imsi=%s",
                    imsi);
            return OGS_ERROR;
        }
        ogs_warn("[ocs] debit_sms rejected: imsi=%s count=%ld "
                 "sms_available=%ld",
                imsi, (long)count, (long)balance.sms_available);
        return OCS_DB_DEBIT_INSUFFICIENT;
    }

    return OGS_OK;
}

/*
 * Rollback SMS debit: reverse a prior ocs_db_debit_sms(count).
 * Delta-based: sms_used -= count, sms_available += count.
 * Used when usage insert fails after debit succeeded.
 */
int ocs_db_rollback_sms_debit(const char *imsi, int64_t count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];
    int matched;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !imsi[0] || count <= 0) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    /*
     * Reverse exactly one debit: sms_used must still cover it, otherwise the
     * debit was never applied (or is no longer ours) and reversing it would
     * manufacture quota. A zero match is therefore reported as a failure so
     * the caller can raise a reconciliation finding instead of hiding it.
     */
    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "sms_used", "{", "$gte", BCON_INT64(count), "}");
    update = BCON_NEW(
            "$inc", "{",
                "sms_used", BCON_INT64(-count),
                "sms_available", BCON_INT64(count),
            "}",
            "$set", "{",
                "updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    matched = ocs_db_update_one_count(
            (mongoc_collection_t *)db_state.collection.balance,
            query, update, &error);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);

    if (matched < 0) {
        ogs_error("[ocs] MongoDB rollback_sms_debit failed: imsi=%s count=%ld "
                  "error=%s", imsi, (long)count, error.message);
        return OGS_ERROR;
    }

    if (matched == 0) {
        ogs_error("[ocs] rollback_sms_debit matched no balance: imsi=%s "
                  "count=%ld — debit not applied, rollback not performed",
                imsi, (long)count);
        return OGS_ERROR;
    }

    return OGS_OK;
}

/*
 * Insert SMS usage record into ocs_usage_records.
 */
int ocs_db_insert_sms_usage(const char *session_id, const char *imsi,
        int cc_request_type, int cc_request_number,
        int64_t used_events, int64_t granted_events,
        const char *charging_type, const char *tariff_rule_id,
        int rating_group, int service_identifier,
        const char *calling_party, const char *called_party,
        int role_of_node, const char *charging_party,
        const char *imsi_source)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];
    const char *type_str;

    if (!db_state.initialized) return OGS_OK;

    get_iso8601(timestamp, sizeof(timestamp));

    switch (cc_request_type) {
    case 1: type_str = "INITIAL"; break;
    case 2: type_str = "UPDATE"; break;
    case 3: type_str = "TERMINATION"; break;
    case 4: type_str = "EVENT"; break;
    default: type_str = "UNKNOWN"; break;
    }

    doc = BCON_NEW(
            "session_id", BCON_UTF8(session_id ? session_id : ""),
            "imsi", BCON_UTF8(imsi ? imsi : ""),
            "apn", BCON_UTF8(""),
            "interface_type", BCON_UTF8("ro"),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32(cc_request_number),
            "input_octets", BCON_INT64(0),
            "output_octets", BCON_INT64(0),
            "total_octets", BCON_INT64(0),
            "charging_type", BCON_UTF8(charging_type ? charging_type : "sms_event"),
            "charged", BCON_BOOL(true),
            "result_code", BCON_INT32(2001),
            "granted_octets", BCON_INT64(0),
            "validity_time", BCON_INT32(0),
            "final_unit", BCON_BOOL(false),
            "final_unit_action", BCON_INT32(0),
            "granted_seconds", BCON_INT64(0),
            "used_seconds", BCON_INT64(0),
            "used_events", BCON_INT64(used_events),
            "granted_events", BCON_INT64(granted_events),
            "service", BCON_UTF8("sms"),
            "calling_party", BCON_UTF8(calling_party ? calling_party : ""),
            "called_party", BCON_UTF8(called_party ? called_party : ""),
            "role_of_node", BCON_UTF8(ocs_db_ro_role_name(role_of_node)),
            "charging_party", BCON_UTF8(charging_party ? charging_party : "calling"),
            "imsi_source", BCON_UTF8(imsi_source ? imsi_source : ""),
            "service_context_id", BCON_UTF8(""),
            "rating_group", BCON_INT64(rating_group),
            "service_identifier", BCON_INT64(service_identifier),
            "tariff_rule_id", BCON_UTF8(tariff_rule_id ? tariff_rule_id : ""),
            "created_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.usage,
            MONGOC_INSERT_NONE, doc, NULL, &error)) {
        if (error.domain == MONGOC_ERROR_SERVER &&
            error.code == 11000) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(doc);
            return OGS_DUPLICATE;
        }
        ogs_error("[ocs] MongoDB insert sms usage failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(doc);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(doc);
    return OGS_OK;
}

/*
 * Check if an SMS usage record already exists for idempotency.
 */
bool ocs_db_find_sms_usage_exists(const char *session_id,
        const char *cc_request_type, int cc_request_number)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bool found = false;

    if (!db_state.initialized) return false;
    if (!session_id || !cc_request_type) return false;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cc_request_type", BCON_UTF8(cc_request_type),
            "cc_request_number", BCON_INT32(cc_request_number),
            "charging_type", BCON_UTF8("sms_event"));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc))
        found = true;
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);
    return found;
}


/*
 * Verify the authoritative SMS usage record for one charging identity.
 *
 * The identity key (session_id, cc_request_type, cc_request_number) is the same
 * one used by ocs_db_insert_sms_usage(); the payload must still match the
 * operation, otherwise a duplicate-key response does not prove that *this*
 * charge was recorded.
 */
int ocs_db_check_sms_usage(const char *session_id, const char *imsi,
        int cc_request_type, int cc_request_number, int64_t used_events)
{
    ocs_context_t *ctx = ocs_self();
    mongoc_cursor_t *cursor = NULL;
    bson_t *query = NULL;
    bson_t *opts = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    const char *type_str;
    int found = 0;
    int64_t stored_events = -1;
    const char *stored_imsi = NULL;
    const char *stored_type = NULL;

    if (!db_state.initialized) return -1;
    if (!session_id || !imsi) return -1;

    switch (cc_request_type) {
    case 1: type_str = "INITIAL"; break;
    case 2: type_str = "UPDATE"; break;
    case 3: type_str = "TERMINATION"; break;
    case 4: type_str = "EVENT"; break;
    default: type_str = "UNKNOWN"; break;
    }

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cc_request_type", BCON_UTF8(type_str),
            "cc_request_number", BCON_INT32(cc_request_number));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.usage,
            query, opts, NULL);
    if (mongoc_cursor_next(cursor, &doc)) {
        found = 1;
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            stored_imsi = bson_iter_utf8(&iter, NULL);
        if (bson_iter_init_find(&iter, doc, "used_events") &&
            BSON_ITER_HOLDS_NUMBER(&iter))
            stored_events = bson_iter_as_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "charging_type") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            stored_type = bson_iter_utf8(&iter, NULL);
    }
    if (mongoc_cursor_error(cursor, &error)) {
        ogs_error("[ocs] sms usage check failed: session=%s error=%s",
                session_id, error.message);
        mongoc_cursor_destroy(cursor);
        bson_destroy(query);
        bson_destroy(opts);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return -1;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    {
        int conflict = 0;

        if (!found) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            return 0;
        }
        if (!stored_imsi || strcmp(stored_imsi, imsi) != 0)
            conflict = 1;
        if (stored_events != used_events)
            conflict = 1;
        if (!stored_type || strcmp(stored_type, "sms_event") != 0)
            conflict = 1;

        if (conflict) {
            ogs_error("[ocs] sms usage identity conflict: session=%s imsi=%s "
                      "stored_imsi=%s stored_events=%ld expected=%ld type=%s",
                    session_id, imsi, stored_imsi ? stored_imsi : "-",
                    (long)stored_events, (long)used_events,
                    stored_type ? stored_type : "-");
        }
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return conflict ? -2 : 1;
    }
}

/*
 * Count active reservations for a specific session.
 * Also sums reserved_octets across those reservations.
 * Public wrapper for session-lifecycle use.
 */
int ocs_db_count_active_reservations_for_session(
        const char *session_id, int *count, int64_t *sum_bytes)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    mongoc_cursor_t *cursor;
    const bson_t *doc;
    bson_iter_t iter;
    int n = 0;
    int64_t sum = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !count || !sum_bytes) return OGS_ERROR;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        n++;
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_INT64(&iter))
            sum += bson_iter_int64(&iter);
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    *count = n;
    *sum_bytes = sum;
    return OGS_OK;
}

/*
 * Sum all active reservation reserved_octets for an IMSI.
 * Public wrapper for session-lifecycle use.
 */
int64_t ocs_db_sum_active_reservations_for_imsi(const char *imsi)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query;
    mongoc_cursor_t *cursor;
    const bson_t *doc;
    bson_iter_t iter;
    int64_t sum = 0;

    if (!db_state.initialized) return 0;
    if (!imsi) return 0;

    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "state", BCON_UTF8("active"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "reserved_octets") &&
            BSON_ITER_HOLDS_INT64(&iter))
            sum += bson_iter_int64(&iter);
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    return sum;
}

/*
 * Atomic claim: transition session from "active" to "closing" with cleanup_token.
 * Uses conditional update: {session_id, state: "active"} → {state: "closing", ...}.
 * If session is not "active", returns OGS_ERROR.
 */
int ocs_db_claim_session_cleanup(const char *session_id,
        const char *cleanup_token, const char *cleanup_trigger,
        char *pre_state, size_t pre_state_len)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    bson_error_t error;
    char timestamp[32];
    bool found = false;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !cleanup_token) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    /* Read current state first */
    query = BCON_NEW("session_id", BCON_UTF8(session_id));
    opts = BCON_NEW("limit", BCON_INT64(1),
            "projection", "{", "state", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        found = true;
        if (bson_iter_init_find(&iter, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&iter)) {
            const char *st = bson_iter_utf8(&iter, NULL);
            if (pre_state && pre_state_len > 0)
                ogs_cpystrn(pre_state, st, pre_state_len);
        }
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    if (!found) {
        ogs_thread_mutex_unlock(&ctx->db_lock);
        return OGS_ERROR;
    }

    /*
     * Atomic claim: the session must still be active AND have no outstanding
     * grant admission. A worker that admitted a grant before this update
     * completes its reservation first; the next scan can claim the session.
     * Once this update wins, ocs_db_session_admit() can no longer install a
     * token, so no reservation can appear after the claim.
     */
    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("active"),
            "$or", "[",
                "{", "admission_count", "{", "$exists", BCON_BOOL(false), "}", "}",
                "{", "admission_count", BCON_INT32(0), "}",
            "]");
    update = BCON_NEW(
            "$set",
            "{",
                "state", BCON_UTF8("closing"),
                "cleanup_token", BCON_UTF8(cleanup_token),
                "cleanup_trigger", BCON_UTF8(cleanup_trigger ? cleanup_trigger : "unknown"),
                "cleanup_stage", BCON_UTF8("CLAIMED"),
                "cleanup_updated_at", BCON_UTF8(timestamp),
            "}");

    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] claim_session_cleanup failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }

    /* Check if the update actually matched (session was still "active") */
    {
        /* Re-read to verify state transition */
        bson_t *verify_query = BCON_NEW("session_id", BCON_UTF8(session_id));
        bson_t *verify_opts = BCON_NEW("limit", BCON_INT64(1),
                "projection", "{", "state", BCON_INT32(1), "cleanup_token", BCON_INT32(1), "}");
        mongoc_cursor_t *verify_cursor = mongoc_collection_find_with_opts(
                (mongoc_collection_t *)db_state.collection.session,
                verify_query, verify_opts, NULL);
        const bson_t *verify_doc = NULL;
        bool claim_ok = false;

        if (mongoc_cursor_next(verify_cursor, &verify_doc)) {
            if (bson_iter_init_find(&iter, verify_doc, "state") &&
                BSON_ITER_HOLDS_UTF8(&iter) &&
                strcmp(bson_iter_utf8(&iter, NULL), "closing") == 0 &&
                bson_iter_init_find(&iter, verify_doc, "cleanup_token") &&
                BSON_ITER_HOLDS_UTF8(&iter) &&
                strcmp(bson_iter_utf8(&iter, NULL), cleanup_token) == 0) {
                claim_ok = true;
            }
        }
        mongoc_cursor_destroy(verify_cursor);
        bson_destroy(verify_query);
        bson_destroy(verify_opts);

        if (!claim_ok) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(query);
            bson_destroy(update);
            return OGS_ERROR;
        }
    }

    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    ogs_info("[ocs] claim_session_cleanup session=%s token=%s",
            session_id, cleanup_token);
    return OGS_OK;
}

/*
 * Atomic claim: transition session from "active" to "closing" for CCR-T.
 * Lightweight version — does NOT set cleanup_token/cleanup_trigger,
 * so Lifecycle can still claim the session later if needed.
 *
 * If session is not "active", returns OGS_ERROR (caller should reject CCR-T).
 */
int ocs_db_claim_session_termination(const char *session_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id) return OGS_ERROR;

    ogs_thread_mutex_lock(&ctx->db_lock);

    /* Atomic conditional update: only succeeds if state=="active" and no
     * grant admission is outstanding. */
    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("active"),
            "$or", "[",
                "{", "admission_count", "{", "$exists", BCON_BOOL(false), "}", "}",
                "{", "admission_count", BCON_INT32(0), "}",
            "]");
    update = BCON_NEW(
            "$set",
            "{",
                "state", BCON_UTF8("closing"),
            "}");

    {
        int matched = ocs_db_update_one_count(
                (mongoc_collection_t *)db_state.collection.session,
                query, update, &error);

        if (matched < 0) {
            ogs_error("[ocs] claim_session_termination failed: %s",
                    error.message);
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(query);
            bson_destroy(update);
            return OGS_ERROR;
        }
        if (matched == 0) {
            ogs_thread_mutex_unlock(&ctx->db_lock);
            bson_destroy(query);
            bson_destroy(update);
            return OGS_ERROR;
        }
    }

    ogs_thread_mutex_unlock(&ctx->db_lock);
    bson_destroy(query);
    bson_destroy(update);

    ogs_info("[ocs] claim_session_termination session=%s state=active→closing",
            session_id);
    return OGS_OK;
}

/*
 * Check if session is in "closing" state owned by Gy (no cleanup_token).
 * Returns OGS_OK if session is Gy-closing, OGS_ERROR otherwise.
 *
 * Gy CCR-T sets state="closing" without cleanup_token.
 * Lifecycle sets state="closing" WITH cleanup_token.
 * This distinction allows CCR-T to resume interrupted termination
 * without interfering with Lifecycle cleanup.
 */
int ocs_db_is_gy_closing(const char *session_id)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int result = OGS_ERROR;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id) return OGS_ERROR;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "state", BCON_UTF8("closing"));
    opts = BCON_NEW(
            "limit", BCON_INT64(1),
            "projection", "{",
                "state", BCON_INT32(1),
                "cleanup_token", BCON_INT32(1),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        /*
         * Gy closing: cleanup_token is missing or empty string.
         * Lifecycle closing: cleanup_token is non-empty.
         */
        if (bson_iter_init_find(&iter, doc, "cleanup_token")) {
            const char *token = bson_iter_utf8(&iter, NULL);
            if (!token || token[0] == '\0') {
                result = OGS_OK;  /* Gy owns this closing */
            }
            /* else: Lifecycle owns it → result stays OGS_ERROR */
        } else {
            /* cleanup_token field missing → Gy closing */
            result = OGS_OK;
        }
    }

    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return result;
}

/*
 * Update cleanup_stage on a session.
 * Filters by session_id and cleanup_token for concurrency safety.
 */
int ocs_db_update_cleanup_stage(const char *session_id,
        const char *cleanup_token, const char *stage)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !cleanup_token || !stage) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cleanup_token", BCON_UTF8(cleanup_token));
    update = BCON_NEW(
            "$set",
            "{",
                "cleanup_stage", BCON_UTF8(stage),
                "cleanup_updated_at", BCON_UTF8(timestamp),
            "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] update_cleanup_stage failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    return OGS_OK;
}

/*
 * Write frozen decision fields on a claimed session.
 * Called after claim to persist decision evidence for recovery.
 * Filters by session_id and cleanup_token for concurrency safety.
 */
int ocs_db_write_claim_frozen_fields(const char *session_id,
        const char *cleanup_token,
        const char *cleanup_trigger,
        const char *cleanup_decision,
        const char *cleanup_apn,
        const char *cleanup_apn_policy_name,
        int cleanup_apn_policy_version,
        bool cleanup_apn_allowed,
        int expected_reservation_count,
        int64_t expected_reserved_octets,
        int64_t expected_balance_version)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *update = NULL;
    bson_error_t error;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !cleanup_token) return OGS_ERROR;

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "cleanup_token", BCON_UTF8(cleanup_token));

    bson_t set_doc;
    bson_init(&set_doc);
    if (cleanup_trigger)
        BSON_APPEND_UTF8(&set_doc, "cleanup_trigger", cleanup_trigger);
    if (cleanup_decision)
        BSON_APPEND_UTF8(&set_doc, "cleanup_decision", cleanup_decision);
    if (cleanup_apn)
        BSON_APPEND_UTF8(&set_doc, "cleanup_apn", cleanup_apn);
    if (cleanup_apn_policy_name)
        BSON_APPEND_UTF8(&set_doc, "cleanup_apn_policy_name", cleanup_apn_policy_name);
    BSON_APPEND_INT32(&set_doc, "cleanup_apn_policy_version", cleanup_apn_policy_version);
    BSON_APPEND_BOOL(&set_doc, "cleanup_apn_allowed", cleanup_apn_allowed);
    BSON_APPEND_INT32(&set_doc, "cleanup_expected_reservation_count", expected_reservation_count);
    BSON_APPEND_INT64(&set_doc, "cleanup_expected_reserved_octets", expected_reserved_octets);
    BSON_APPEND_INT64(&set_doc, "cleanup_expected_balance_version", expected_balance_version);

    update = BCON_NEW("$set", BCON_DOCUMENT(&set_doc));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_update(
            (mongoc_collection_t *)db_state.collection.session,
            MONGOC_UPDATE_NONE, query, update, NULL, &error)) {
        ogs_error("[ocs] write_claim_frozen_fields failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(query);
        bson_destroy(update);
        bson_destroy(&set_doc);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(update);
    bson_destroy(&set_doc);
    return OGS_OK;
}

/*
 * Find sessions in "closing" state (for recovery of interrupted cleanups).
 */
int ocs_db_find_closing_sessions(ocs_db_session_t *out,
        size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    size_t n = 0, filled = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    query = BCON_NEW(
            "state", BCON_UTF8("closing"),
            "cleanup_token", "{", "$exists", BCON_BOOL(true), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        n++;
        if (filled >= max_out) continue;

        ocs_db_session_t *s = &out[filled];
        memset(s, 0, sizeof(*s));

        if (bson_iter_init_find(&iter, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->session_id, bson_iter_utf8(&iter, NULL), sizeof(s->session_id));
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->imsi, bson_iter_utf8(&iter, NULL), sizeof(s->imsi));
        if (bson_iter_init_find(&iter, doc, "apn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->apn, bson_iter_utf8(&iter, NULL), sizeof(s->apn));
        if (bson_iter_init_find(&iter, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->state, bson_iter_utf8(&iter, NULL), sizeof(s->state));
        if (bson_iter_init_find(&iter, doc, "started_at") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->started_at, bson_iter_utf8(&iter, NULL), sizeof(s->started_at));
        if (bson_iter_init_find(&iter, doc, "last_update_at") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->last_update_at, bson_iter_utf8(&iter, NULL), sizeof(s->last_update_at));

        filled++;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    *total_count = n;
    return OGS_OK;
}

/*
 * Find closed sessions with SESSION_CLOSED stage but no lifecycle event.
 * Query: state="closed", cleanup_stage="SESSION_CLOSED",
 *        cleanup_token exists, cleanup_decision exists, cleanup_trigger exists.
 */
int ocs_db_find_sessions_pending_lifecycle_event(ocs_db_session_t *out,
        size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    size_t n = 0, filled = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    query = BCON_NEW(
            "state", BCON_UTF8("closed"),
            "cleanup_stage", BCON_UTF8("SESSION_CLOSED"),
            "cleanup_token", "{", "$exists", BCON_BOOL(true), "}",
            "cleanup_decision", "{", "$exists", BCON_BOOL(true), "}",
            "cleanup_trigger", "{", "$exists", BCON_BOOL(true), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        n++;
        if (filled >= max_out) continue;

        ocs_db_session_t *s = &out[filled];
        memset(s, 0, sizeof(*s));

        if (bson_iter_init_find(&iter, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->session_id, bson_iter_utf8(&iter, NULL), sizeof(s->session_id));
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->imsi, bson_iter_utf8(&iter, NULL), sizeof(s->imsi));
        if (bson_iter_init_find(&iter, doc, "apn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->apn, bson_iter_utf8(&iter, NULL), sizeof(s->apn));
        if (bson_iter_init_find(&iter, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->state, bson_iter_utf8(&iter, NULL), sizeof(s->state));
        if (bson_iter_init_find(&iter, doc, "cleanup_stage") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->cleanup_stage, bson_iter_utf8(&iter, NULL), sizeof(s->cleanup_stage));
        if (bson_iter_init_find(&iter, doc, "cleanup_token") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->cleanup_token, bson_iter_utf8(&iter, NULL), sizeof(s->cleanup_token));
        if (bson_iter_init_find(&iter, doc, "cleanup_decision") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->cleanup_decision, bson_iter_utf8(&iter, NULL), sizeof(s->cleanup_decision));
        if (bson_iter_init_find(&iter, doc, "cleanup_trigger") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->cleanup_trigger, bson_iter_utf8(&iter, NULL), sizeof(s->cleanup_trigger));

        filled++;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    *total_count = n;
    return OGS_OK;
}

/*
 * Write a lifecycle event to ocs_events.
 */
int ocs_db_write_lifecycle_event(const char *imsi,
        const char *session_id, const char *cleanup_token,
        const char *event_type, const char *trigger,
        const char *decision, const char *close_reason,
        int64_t released_bytes, const char *result,
        const char *error_msg)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !session_id || !event_type) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    doc = BCON_NEW(
            "event_type", BCON_UTF8(event_type),
            "action", BCON_UTF8("cleanup"),
            "trigger", BCON_UTF8(trigger ? trigger : "periodic"),
            "imsi", BCON_UTF8(imsi),
            "session_id", BCON_UTF8(session_id),
            "cleanup_token", BCON_UTF8(cleanup_token ? cleanup_token : ""),
            "decision", BCON_UTF8(decision ? decision : ""),
            "close_reason", BCON_UTF8(close_reason ? close_reason : ""),
            "released_bytes", BCON_INT64(released_bytes),
            "result", BCON_UTF8(result ? result : "success"),
            "error", BCON_UTF8(error_msg ? error_msg : ""),
            "created_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.event,
            MONGOC_INSERT_NONE, doc, NULL, &error)) {
        ogs_error("[ocs] write_lifecycle_event failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(doc);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(doc);
    return OGS_OK;
}

int ocs_db_write_lifecycle_event_v2(const char *imsi,
        const char *session_id, const char *cleanup_token,
        const char *event_type, const char *trigger,
        const char *decision, const char *close_reason,
        int64_t released_bytes, const char *result,
        const char *error_msg,
        const char *session_apn,
        bool cleanup_apn_allowed,
        const char *cleanup_apn_policy_name,
        int cleanup_apn_policy_version,
        bool session_updated,
        bool reservation_updated,
        bool balance_update_performed,
        bool usage_created,
        int64_t balance_adjustment,
        const char *classification,
        const char *last_activity_at,
        int64_t stale_age_seconds)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *doc = NULL;
    bson_error_t error;
    char timestamp[32];

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !session_id || !event_type) return OGS_ERROR;

    get_iso8601(timestamp, sizeof(timestamp));

    doc = BCON_NEW(
            "event_type", BCON_UTF8(event_type),
            "action", BCON_UTF8("cleanup"),
            "trigger", BCON_UTF8(trigger ? trigger : "periodic"),
            "imsi", BCON_UTF8(imsi),
            "session_id", BCON_UTF8(session_id),
            "cleanup_token", BCON_UTF8(cleanup_token ? cleanup_token : ""),
            "decision", BCON_UTF8(decision ? decision : ""),
            "classification", BCON_UTF8(classification ? classification : ""),
            "close_reason", BCON_UTF8(close_reason ? close_reason : ""),
            "last_activity_at", BCON_UTF8(last_activity_at ? last_activity_at : ""),
            "stale_age_seconds", BCON_INT64(stale_age_seconds),
            "released_bytes", BCON_INT64(released_bytes),
            "result", BCON_UTF8(result ? result : "success"),
            "error", BCON_UTF8(error_msg ? error_msg : ""),
            "session_apn", BCON_UTF8(session_apn ? session_apn : ""),
            "cleanup_apn_allowed", BCON_BOOL(cleanup_apn_allowed),
            "cleanup_apn_policy_name",
                BCON_UTF8(cleanup_apn_policy_name ? cleanup_apn_policy_name : ""),
            "cleanup_apn_policy_version", BCON_INT32(cleanup_apn_policy_version),
            "session_updated", BCON_BOOL(session_updated),
            "reservation_updated", BCON_BOOL(reservation_updated),
            "balance_update_performed", BCON_BOOL(balance_update_performed),
            "usage_created", BCON_BOOL(usage_created),
            "balance_adjustment", BCON_INT64(balance_adjustment),
            "created_at", BCON_UTF8(timestamp));

    ogs_thread_mutex_lock(&ctx->db_lock);
    if (!mongoc_collection_insert(
            (mongoc_collection_t *)db_state.collection.event,
            MONGOC_INSERT_NONE, doc, NULL, &error)) {
        ogs_error("[ocs] write_lifecycle_event_v2 failed: %s", error.message);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        bson_destroy(doc);
        return OGS_ERROR;
    }
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(doc);
    return OGS_OK;
}

/*
 * Find auto-cleanup candidates: active Gy sessions with inactivity > threshold.
 * Only returns sessions old enough to be candidates.
 * Sorted by last_update_at ascending (oldest first).
 */
int ocs_db_find_auto_cleanup_candidates(
        int64_t inactivity_seconds,
        ocs_db_session_t *out, size_t max_out, size_t *total_count)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    size_t n = 0, filled = 0;
    char cutoff[32];
    time_t cutoff_time;

    if (!db_state.initialized) return OGS_ERROR;
    if (!out || !total_count) return OGS_ERROR;

    /* Calculate cutoff timestamp: now - inactivity_seconds */
    cutoff_time = time(NULL) - (time_t)inactivity_seconds;
    {
        struct tm tm;
        gmtime_r(&cutoff_time, &tm);
        strftime(cutoff, sizeof(cutoff), "%Y-%m-%dT%H:%M:%SZ", &tm);
    }

    /* Query: state=active, last_update_at < cutoff */
    query = BCON_NEW(
            "state", BCON_UTF8("active"),
            "last_update_at", "{", "$lt", BCON_UTF8(cutoff), "}");

    /* Sort by last_update_at ascending (oldest first) */
    opts = BCON_NEW("sort", "{", "last_update_at", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, opts, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        n++;
        if (filled >= max_out) continue;

        ocs_db_session_t *s = &out[filled];
        memset(s, 0, sizeof(*s));

        if (bson_iter_init_find(&iter, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->session_id, bson_iter_utf8(&iter, NULL), sizeof(s->session_id));
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->imsi, bson_iter_utf8(&iter, NULL), sizeof(s->imsi));
        if (bson_iter_init_find(&iter, doc, "apn") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->apn, bson_iter_utf8(&iter, NULL), sizeof(s->apn));
        if (bson_iter_init_find(&iter, doc, "state") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->state, bson_iter_utf8(&iter, NULL), sizeof(s->state));
        if (bson_iter_init_find(&iter, doc, "started_at") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->started_at, bson_iter_utf8(&iter, NULL), sizeof(s->started_at));
        if (bson_iter_init_find(&iter, doc, "last_update_at") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->last_update_at, bson_iter_utf8(&iter, NULL), sizeof(s->last_update_at));
        if (bson_iter_init_find(&iter, doc, "interface_type") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->interface_type, bson_iter_utf8(&iter, NULL), sizeof(s->interface_type));
        if (bson_iter_init_find(&iter, doc, "cleanup_stage") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            ogs_cpystrn(s->cleanup_stage, bson_iter_utf8(&iter, NULL), sizeof(s->cleanup_stage));

        filled++;
    }
    mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    *total_count = n;
    return OGS_OK;
}

/*
 * Sum current_reservation of all active Ro Voice sessions for an IMSI.
 * Used by CCR-I gap guard to detect unattributed reservation from crash.
 * Returns OGS_OK and sets *out_sum, or OGS_ERROR on failure.
 */
int ocs_db_sum_active_session_reservations(const char *imsi, int64_t *out_sum)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int64_t sum = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!imsi || !out_sum) return OGS_ERROR;

    *out_sum = 0;

    query = BCON_NEW(
            "imsi", BCON_UTF8(imsi),
            "state", BCON_UTF8("active"),
            "interface_type", BCON_UTF8("ro"));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.session,
            query, NULL, NULL);
    while (cursor && mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "current_reservation") &&
            BSON_ITER_HOLDS_INT64(&iter))
            sum += bson_iter_int64(&iter);
    }
    if (cursor) mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);

    *out_sum = sum;
    return OGS_OK;
}

/*
 * Find an INITIAL reservation document and extract fields needed
 * to reconstruct a missing session (I-CRASH2 resume).
 *
 * Returns OGS_OK if found, OGS_ERROR if not.
 * Out parameters are set only on OGS_OK.
 */
int ocs_db_find_reservation_for_resume(
        const char *session_id, int cc_request_number,
        int64_t *out_granted, char *out_imsi, size_t imsi_buf_size)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bson_iter_t iter;
    int found = 0;

    if (!db_state.initialized) return OGS_ERROR;
    if (!session_id || !out_granted || !out_imsi) return OGS_ERROR;

    *out_granted = 0;
    out_imsi[0] = '\0';

    query = BCON_NEW(
            "session_id", BCON_UTF8(session_id),
            "interface_type", BCON_UTF8("ro"),
            "cc_request_type", BCON_UTF8("INITIAL"),
            "cc_request_number", BCON_INT32(cc_request_number));
    opts = BCON_NEW("limit", BCON_INT64(1));

    ogs_thread_mutex_lock(&ctx->db_lock);
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)db_state.collection.reservation,
            query, opts, NULL);
    if (cursor && mongoc_cursor_next(cursor, &doc)) {
        if (bson_iter_init_find(&iter, doc, "granted") &&
            BSON_ITER_HOLDS_INT64(&iter))
            *out_granted = bson_iter_int64(&iter);
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter)) {
            const char *s = bson_iter_utf8(&iter, NULL);
            if (s) ogs_cpystrn(out_imsi, s, imsi_buf_size);
        }
        found = 1;
    }
    if (cursor) mongoc_cursor_destroy(cursor);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    bson_destroy(query);
    bson_destroy(opts);

    return found ? OGS_OK : OGS_ERROR;
}

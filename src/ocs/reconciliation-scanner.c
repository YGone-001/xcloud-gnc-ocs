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
 * Global Reconciliation Scanner — batch orchestration.
 *
 * 1. Enumerate all subscribers (IMSI ASC)
 * 2. Batch-read balances/sessions/reservations/usage/events per batch
 * 3. Group by IMSI in memory
 * 4. Delegate to per-subscriber reconciliation engine
 * 5. Aggregate results
 *
 * READ-ONLY on business data.
 */

#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>

#include "ogs-core.h"
#include "ocs-context.h"
#include "ocs-db.h"
#include "ogs-dbi.h"
#include "reconciliation.h"
#include "reconciliation-scanner.h"
#include "reconciliation-history.h"
#include "metrics.h"

#include "sbi/openapi/external/cJSON.h"

#include <mongoc/mongoc.h>
#include <microhttpd.h>

/* Restore OCS log domain after ogs-metrics.h redefined it */
#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

/* BSON helper: read UTF-8 field, return empty string if missing */
static const char *bson_get_utf8(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_UTF8(&iter)) {
        const char *s = bson_iter_utf8(&iter, NULL);
        return s ? s : "";
    }
    return "";
}

/* BSON helper: read int32 field, return 0 if missing */
static int32_t bson_get_int32(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_INT32(&iter))
        return bson_iter_int32(&iter);
    return 0;
}

/* BSON helper: read int64 field, return 0 if missing */
static int64_t bson_get_int64(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_INT64(&iter))
        return bson_iter_int64(&iter);
    return 0;
}

/* Forward declaration */
static void run_deferred_checks(ocs_recon_scan_result_t *result,
                                 const char *test_db);

/* ────────────────────────────────────────────────────────────────────
 * Overlap protection — prevent concurrent scans
 * ──────────────────────────────────────────────────────────────────── */

static ogs_thread_mutex_t scan_lock;
static bool scan_in_progress = false;
static ocs_recon_scan_result_t last_scan_result;
static bool last_scan_valid = false;

void ocs_recon_scanner_init(void)
{
    ogs_thread_mutex_init(&scan_lock);
    scan_in_progress = false;
    last_scan_valid = false;
}

void ocs_recon_scanner_final(void)
{
    ogs_thread_mutex_destroy(&scan_lock);
}

bool ocs_recon_get_last_scan(ocs_recon_scan_result_t *out)
{
    ogs_thread_mutex_lock(&scan_lock);
    bool valid = last_scan_valid;
    if (valid && out)
        memcpy(out, &last_scan_result, sizeof(*out));
    ogs_thread_mutex_unlock(&scan_lock);
    return valid;
}

/* ────────────────────────────────────────────────────────────────────
 * ISO time helper
 * ──────────────────────────────────────────────────────────────────── */

static void scanner_iso_now(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ────────────────────────────────────────────────────────────────────
 * Scan ID generator
 * ──────────────────────────────────────────────────────────────────── */

static void generate_scan_id(char *buf, size_t len)
{
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tm);
    snprintf(buf, len, "scan-%04d%02d%02d%02d%02d%02d%03ld",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec,
             ts.tv_nsec / 1000000);
}

/* ────────────────────────────────────────────────────────────────────
 * Batch subscriber enumeration (IMSI ASC)
 * ──────────────────────────────────────────────────────────────────── */

/*
 * Read all subscriber IMSIs in sorted order.
 * Returns count, or negative on error.
 * Caller must free *out with ogs_free().
 */
static int read_all_subscribers(const char *test_db, char (**out)[64])
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    bool use_test_db = (test_db && test_db[0]);
    mongoc_collection_t *test_coll = NULL;

    /* Allocate max capacity */
    char (*imsi_list)[64] = ogs_calloc(OCS_RECON_MAX_SUBSCRIBERS, 64);
    if (!imsi_list) return -1;
    int count = 0;

    if (use_test_db) {
        mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
        test_coll = mongoc_client_get_collection(client, test_db,
                                                  "ocs_subscribers");
    }

    query = bson_new();
    /* Sort by IMSI ASC */
    opts = BCON_NEW("sort", "{", "imsi", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)(use_test_db ?
                (const void *)test_coll :
                ocs_db_get_subscriber_coll()),
            query, opts, NULL);

    while (mongoc_cursor_next(cursor, &doc) &&
           count < OCS_RECON_MAX_SUBSCRIBERS) {
        bson_iter_t iter;
        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter)) {
            const char *imsi = bson_iter_utf8(&iter, NULL);
            if (imsi && imsi[0]) {
                ogs_cpystrn(imsi_list[count], imsi, 64);
                count++;
            }
        }
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (test_coll) mongoc_collection_destroy(test_coll);

    if (count == 0) {
        ogs_free(imsi_list);
        *out = NULL;
        return 0;
    }

    *out = imsi_list;
    return count;
}

/*
 * Run global scan.
 *
 * Architecture:
 *   1. Read all subscriber IMSIs (sorted ASC)
 *   2. Process in batches of OCS_RECON_BATCH_SIZE
 *   3. For each IMSI, call ocs_reconcile_subscriber() (existing engine)
 *   4. Aggregate results
 *
 * This avoids duplicating invariant logic.  The per-IMSI DB reads
 * inside ocs_reconcile_subscriber() are acceptable for the current
 * scale (hundreds to low thousands of subscribers).
 */
int ocs_reconcile_global_scan(ocs_recon_scan_result_t *result,
                               const char *test_db)
{
    struct timespec ts_start, ts_end;
    char (*imsi_list)[64] = NULL;
    int total_subscribers = 0;

    if (!result) return OGS_ERROR;

    /* Overlap protection */
    ogs_thread_mutex_lock(&scan_lock);
    if (scan_in_progress) {
        ogs_thread_mutex_unlock(&scan_lock);
        ogs_warn("[scanner] Scan skipped — another scan already running");
        memset(result, 0, sizeof(*result));
        result->success = false;
        scanner_iso_now(result->started_at, sizeof(result->started_at));
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCAN_SKIPPED);
        return OGS_ERROR;
    }
    scan_in_progress = true;
    ogs_thread_mutex_unlock(&scan_lock);

    /* Test-only: signal that scan lock is held (for concurrency tests) */
    {
        FILE *f = fopen("/tmp/ocs_test_scan_lock_held", "w");
        if (f) { fprintf(f, "1\n"); fclose(f); }
    }

    /* Test-only delay: /tmp/ocs_test_scan_delay_ms file.
     * Used by test-scan-overlap.sh to hold the scan lock long enough
     * for a concurrent attempt to observe the overlap rejection.
     * File contains delay in milliseconds. Removed after test. */
    {
        FILE *f = fopen("/tmp/ocs_test_scan_delay_ms", "r");
        if (f) {
            int delay_ms = 0;
            if (fscanf(f, "%d", &delay_ms) == 1 && delay_ms > 0) {
                ogs_info("[scanner] TEST: holding scan lock for %d ms", delay_ms);
                ogs_msleep(delay_ms);
            }
            fclose(f);
        }
    }

    memset(result, 0, sizeof(*result));

    clock_gettime(CLOCK_MONOTONIC, &ts_start);

    generate_scan_id(result->scan_id, sizeof(result->scan_id));
    scanner_iso_now(result->started_at, sizeof(result->started_at));

    /* Step 1: Read all subscriber IMSIs (sorted ASC) */
    total_subscribers = read_all_subscribers(test_db, &imsi_list);
    if (total_subscribers < 0) {
        ogs_error("[scanner] Failed to read subscriber list");
        result->duration_ms = 0;
        scanner_iso_now(result->completed_at, sizeof(result->completed_at));
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCAN_FAILURES);
        ogs_thread_mutex_lock(&scan_lock);
        scan_in_progress = false;
        ogs_thread_mutex_unlock(&scan_lock);
        return OGS_ERROR;
    }

    result->subscribers_total = total_subscribers;

    if (total_subscribers == 0) {
        ogs_info("[scanner] %s No subscribers found — running deferred checks only",
                 result->scan_id);
    } else {
        ogs_info("[scanner] %s Starting global scan: %d subscribers, batch_size=%d",
             result->scan_id, total_subscribers, OCS_RECON_BATCH_SIZE);

    /* Step 2: Process in batches */
    for (int batch_start = 0;
         batch_start < total_subscribers;
         batch_start += OCS_RECON_BATCH_SIZE) {

        int batch_end = batch_start + OCS_RECON_BATCH_SIZE;
        if (batch_end > total_subscribers)
            batch_end = total_subscribers;
        int batch_count = batch_end - batch_start;

        ogs_debug("[scanner] %s Batch [%d..%d] of %d",
                  result->scan_id, batch_start, batch_end - 1,
                  total_subscribers);

        /* Step 3: For each IMSI in batch, run per-subscriber engine */
        for (int i = 0; i < batch_count; i++) {
            const char *imsi = imsi_list[batch_start + i];
            ocs_recon_subscriber_result_t sub_result;

            if (ocs_reconcile_subscriber(imsi, &sub_result, test_db) != OGS_OK) {
                ogs_warn("[scanner] %s Reconciliation failed for IMSI=%s",
                         result->scan_id, imsi);
                continue;
            }

            result->subscribers_checked++;

            switch (sub_result.status) {
            case OCS_RECON_SUB_OK:
                result->ok_count++;
                break;
            case OCS_RECON_SUB_WARNING:
                result->warning_count++;
                break;
            case OCS_RECON_SUB_ERROR:
                result->error_count++;
                break;
            case OCS_RECON_SUB_CRITICAL:
                result->critical_count++;
                break;
            }

            result->anomaly_count += sub_result.total_anomalies_detected;
            result->warning_anomaly_count += sub_result.warning_count;
            result->error_anomaly_count += sub_result.error_count;
            result->critical_anomaly_count += sub_result.critical_count;

            /* Collect anomalies for history tracking */
            for (int j = 0; j < sub_result.anomaly_count &&
                     result->collected_anomaly_count < OCS_RECON_MAX_COLLECTED_ANOMALIES;
                 j++) {
                result->collected_anomalies[result->collected_anomaly_count++]
                    = sub_result.anomalies[j];
            }
        }
    }
    } /* end else (total_subscribers > 0) */

    /* Step 4: Run deferred global checks */
    run_deferred_checks(result, test_db);

    /* Scan completed successfully */
    result->success = true;

    /* Step 5: Update anomaly history */
    ocs_recon_history_update(result->scan_id, result->success,
            result->collected_anomalies, result->collected_anomaly_count,
            result->deferred_anomalies, result->deferred_anomaly_count,
            test_db);

    /* Step 6: Finalize */
    clock_gettime(CLOCK_MONOTONIC, &ts_end);
    result->duration_ms = (ts_end.tv_sec - ts_start.tv_sec) * 1000 +
                          (ts_end.tv_nsec - ts_start.tv_nsec) / 1000000;
    scanner_iso_now(result->completed_at, sizeof(result->completed_at));

    ogs_info("[scanner] %s Scan complete: checked=%d ok=%d warn=%d err=%d crit=%d anomalies=%d duration=%" PRId64 "ms",
             result->scan_id,
             result->subscribers_checked,
             result->ok_count, result->warning_count,
             result->error_count, result->critical_count,
             result->anomaly_count, result->duration_ms);

    /* Update metrics */
    ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCANS);
    ocs_metrics_inst_global_set(
            OCS_METR_GLOB_GAUGE_RECONCILIATION_GLOBAL_SCAN_DURATION,
            (int)(result->duration_ms / 1000));
    ocs_metrics_inst_global_add(
            OCS_METR_GLOB_CTR_RECONCILIATION_SUBSCRIBERS_CHECKED,
            result->subscribers_checked);
    if (result->warning_anomaly_count > 0)
        ocs_metrics_inst_global_add(
                OCS_METR_GLOB_CTR_RECONCILIATION_WARNING,
                result->warning_anomaly_count);
    if (result->error_anomaly_count > 0)
        ocs_metrics_inst_global_add(
                OCS_METR_GLOB_CTR_RECONCILIATION_ERROR,
                result->error_anomaly_count);
    if (result->critical_anomaly_count > 0)
        ocs_metrics_inst_global_add(
                OCS_METR_GLOB_CTR_RECONCILIATION_CRITICAL,
                result->critical_anomaly_count);
    if (result->anomaly_count > 0)
        ocs_metrics_inst_global_add(
                OCS_METR_GLOB_CTR_RECONCILIATION_ANOMALIES,
                result->anomaly_count);

    /* Save last scan result and clear overlap flag */
    ogs_thread_mutex_lock(&scan_lock);
    memcpy(&last_scan_result, result, sizeof(last_scan_result));
    last_scan_valid = true;
    scan_in_progress = false;
    ogs_info("[scanner] %s Scan lock released (overlap guard cleared)",
             result->scan_id);
    ogs_thread_mutex_unlock(&scan_lock);

    /* Test-only: signal that scan lock is released */
    unlink("/tmp/ocs_test_scan_lock_held");

    /* Increment completed scans metric */
    ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCANS);

    ogs_free(imsi_list);
    return OGS_OK;
}

/* ────────────────────────────────────────────────────────────────────
 * Deferred global anomaly checks (Phase 34.2.2)
 *
 * These are cross-subscriber reverse checks that cannot be done
 * per-IMSI.  They scan entire collections looking for orphaned data.
 *
 * READ-ONLY on all business collections.
 * ──────────────────────────────────────────────────────────────────── */

/*
 * Add a deferred anomaly to the scan result.
 */
static void add_deferred_anomaly(ocs_recon_scan_result_t *result,
        ocs_recon_anomaly_type_t type,
        const char *imsi, const char *session_id,
        const char *reservation_id, const char *usage_id,
        const char *event_id,
        const char *expected, const char *actual,
        const char *explanation)
{
    if (result->deferred_anomaly_count >= OCS_RECON_MAX_DEFERRED_ANOMALIES) {
        result->deferred_truncated = true;
        return;
    }

    ocs_recon_deferred_anomaly_t *a =
        &result->deferred_anomalies[result->deferred_anomaly_count];

    ocs_recon_compute_anomaly_id(type, imsi, session_id,
                                 reservation_id, usage_id,
                                 a->anomaly_id);
    a->type = type;
    a->severity = ocs_recon_anomaly_type_severity(type);

    if (imsi) ogs_cpystrn(a->imsi, imsi, sizeof(a->imsi));
    if (session_id) ogs_cpystrn(a->session_id, session_id, sizeof(a->session_id));
    if (reservation_id) ogs_cpystrn(a->reservation_id, reservation_id, sizeof(a->reservation_id));
    if (usage_id) ogs_cpystrn(a->usage_id, usage_id, sizeof(a->usage_id));
    if (event_id) ogs_cpystrn(a->event_id, event_id, sizeof(a->event_id));
    if (expected) ogs_cpystrn(a->expected, expected, sizeof(a->expected));
    if (actual) ogs_cpystrn(a->actual, actual, sizeof(a->actual));
    if (explanation) ogs_cpystrn(a->explanation, explanation, sizeof(a->explanation));

    result->deferred_anomaly_count++;
    switch (a->severity) {
    case OCS_RECON_WARNING:
        result->deferred_warning_count++;
        break;
    case OCS_RECON_ERROR:
        result->deferred_error_count++;
        break;
    case OCS_RECON_CRITICAL:
        result->deferred_critical_count++;
        break;
    case OCS_RECON_OK:
    case OCS_RECON_INFO:
    default:
        break;
    }
}

/*
 * Helper: get a test collection or production collection.
 */
static mongoc_collection_t *get_collection(const char *test_db,
                                           const char *coll_name,
                                           void *(*prod_getter)(void))
{
    if (test_db && test_db[0]) {
        mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
        return mongoc_client_get_collection(client, test_db, coll_name);
    }
    return (mongoc_collection_t *)prod_getter();
}

/*
 * Check 1: ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER
 *
 * Scan all ocs_reservations where state=active.
 * For each, check if the subscriber exists in ocs_subscribers.
 * If not → ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER (ERROR).
 *
 * Definition: A reservation is "orphaned" if its IMSI has no
 * corresponding document in ocs_subscribers.  This indicates
 * either a subscriber deletion without reservation cleanup,
 * or a data corruption event.
 */
static void check_orphan_reservations(ocs_recon_scan_result_t *result,
                                       const char *test_db)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;

    mongoc_collection_t *res_coll = get_collection(test_db,
            "ocs_reservations", ocs_db_get_reservation_coll);
    mongoc_collection_t *sub_coll = get_collection(test_db,
            "ocs_subscribers", ocs_db_get_subscriber_coll);

    if (!res_coll || !sub_coll) {
        ogs_error("[scanner] Failed to open collections for orphan reservation check");
        return;
    }

    query = BCON_NEW("state", BCON_UTF8("active"));
    opts = BCON_NEW("sort", "{", "imsi", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(res_coll, query, opts, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t iter;
        const char *imsi = NULL;
        const char *session_id = NULL;

        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            imsi = bson_iter_utf8(&iter, NULL);

        if (bson_iter_init_find(&iter, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            session_id = bson_iter_utf8(&iter, NULL);

        if (!imsi || !imsi[0]) continue;

        /* Check if subscriber exists */
        bson_t *sub_query = BCON_NEW("imsi", BCON_UTF8(imsi));
        mongoc_cursor_t *sub_cursor = mongoc_collection_find_with_opts(
                sub_coll, sub_query, NULL, NULL);
        const bson_t *sub_doc = NULL;
        bool found = mongoc_cursor_next(sub_cursor, &sub_doc);
        mongoc_cursor_destroy(sub_cursor);
        bson_destroy(sub_query);

        if (!found) {
            char explanation[256];
            snprintf(explanation, sizeof(explanation),
                     "Active reservation for IMSI=%s session=%s but subscriber not found in ocs_subscribers",
                     imsi, session_id ? session_id : "(null)");

            add_deferred_anomaly(result,
                    OCS_ANOMALY_ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER,
                    imsi, session_id, NULL, NULL, NULL,
                    "subscriber exists",
                    "subscriber missing",
                    explanation);

            result->orphan_reservations++;
        }
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (test_db && res_coll) mongoc_collection_destroy(res_coll);
    if (test_db && sub_coll) mongoc_collection_destroy(sub_coll);
}

/*
 * Check 2: ORPHAN_USAGE_RECORD
 *
 * Scan all ocs_usage_records.
 * For each, verify:
 *   (a) IMSI exists in ocs_subscribers, AND
 *   (b) session_id exists in ocs_sessions
 * If either check fails → ORPHAN_USAGE_RECORD (WARNING).
 *
 * Definition: A usage record is "orphaned" if:
 *   - Its IMSI has no corresponding subscriber, OR
 *   - Its session_id has no corresponding session document
 *
 * This covers both "subscriber deleted but usage remained" and
 * "session cleaned up but usage record lingered" scenarios.
 */
static void check_orphan_usage_records(ocs_recon_scan_result_t *result,
                                        const char *test_db)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;

    mongoc_collection_t *usage_coll = get_collection(test_db,
            "ocs_usage_records", ocs_db_get_usage_coll);
    mongoc_collection_t *sub_coll = get_collection(test_db,
            "ocs_subscribers", ocs_db_get_subscriber_coll);
    mongoc_collection_t *sess_coll = get_collection(test_db,
            "ocs_sessions", ocs_db_get_session_coll);

    if (!usage_coll || !sub_coll || !sess_coll) {
        ogs_error("[scanner] Failed to open collections for orphan usage check");
        return;
    }

    query = bson_new();
    opts = BCON_NEW("sort", "{", "imsi", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(usage_coll, query, opts, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t iter;
        const char *imsi = NULL;
        const char *session_id = NULL;

        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            imsi = bson_iter_utf8(&iter, NULL);

        if (bson_iter_init_find(&iter, doc, "session_id") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            session_id = bson_iter_utf8(&iter, NULL);

        if (!imsi || !imsi[0]) continue;

        bool sub_missing = false;
        bool sess_missing = false;

        /* Check (a): subscriber exists */
        bson_t *sub_query = BCON_NEW("imsi", BCON_UTF8(imsi));
        mongoc_cursor_t *sub_cursor = mongoc_collection_find_with_opts(
                sub_coll, sub_query, NULL, NULL);
        const bson_t *sub_doc = NULL;
        if (!mongoc_cursor_next(sub_cursor, &sub_doc))
            sub_missing = true;
        mongoc_cursor_destroy(sub_cursor);
        bson_destroy(sub_query);

        /* Check (b): session exists */
        if (session_id && session_id[0]) {
            bson_t *sess_query = BCON_NEW("session_id", BCON_UTF8(session_id));
            mongoc_cursor_t *sess_cursor = mongoc_collection_find_with_opts(
                    sess_coll, sess_query, NULL, NULL);
            const bson_t *sess_doc = NULL;
            if (!mongoc_cursor_next(sess_cursor, &sess_doc))
                sess_missing = true;
            mongoc_cursor_destroy(sess_cursor);
            bson_destroy(sess_query);
        }

        if (sub_missing || sess_missing) {
            char explanation[256];
            snprintf(explanation, sizeof(explanation),
                     "Usage record IMSI=%s session=%s: subscriber_%s session_%s",
                     imsi, session_id ? session_id : "(null)",
                     sub_missing ? "missing" : "ok",
                     sess_missing ? "missing" : "ok");

            add_deferred_anomaly(result,
                    OCS_ANOMALY_ORPHAN_USAGE_RECORD,
                    imsi, session_id, NULL, NULL, NULL,
                    "subscriber and session exist",
                    sub_missing ? "subscriber missing" : "session missing",
                    explanation);

            result->orphan_usage_records++;
        }
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (test_db && usage_coll) mongoc_collection_destroy(usage_coll);
    if (test_db && sub_coll) mongoc_collection_destroy(sub_coll);
    if (test_db && sess_coll) mongoc_collection_destroy(sess_coll);
}

/*
 * Check 3: ORPHAN_SMS_USAGE
 *
 * Scan all ocs_events where event_type relates to SMS.
 * For each, verify the IMSI exists in ocs_subscribers.
 * If not → ORPHAN_SMS_USAGE (WARNING).
 *
 * Definition: An SMS event is "orphaned" if its IMSI has no
 * corresponding document in ocs_subscribers.
 *
 * SMS events are identified by event_type containing "sms" or "SMS",
 * or by the presence of sms-related fields (sms_total, sms_used).
 * We use field presence detection, NOT string matching on event_type.
 */
static void check_orphan_sms_usage(ocs_recon_scan_result_t *result,
                                    const char *test_db)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;

    mongoc_collection_t *event_coll = get_collection(test_db,
            "ocs_events", ocs_db_get_event_coll);
    mongoc_collection_t *sub_coll = get_collection(test_db,
            "ocs_subscribers", ocs_db_get_subscriber_coll);

    if (!event_coll || !sub_coll) {
        ogs_error("[scanner] Failed to open collections for orphan SMS check");
        return;
    }

    /*
     * Select events that have SMS-related fields.
     * This avoids string guessing on event_type.
     * An event is SMS-related if it has "sms_total" or "sms_used" fields.
     */
    query = BCON_NEW("$or", "[",
        "{", "sms_total", "{", "$exists", BCON_BOOL(true), "}", "}",
        "{", "sms_used", "{", "$exists", BCON_BOOL(true), "}", "}",
    "]");
    opts = BCON_NEW("sort", "{", "imsi", BCON_INT32(1), "}");

    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(event_coll, query, opts, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        bson_iter_t iter;
        const char *imsi = NULL;

        if (bson_iter_init_find(&iter, doc, "imsi") &&
            BSON_ITER_HOLDS_UTF8(&iter))
            imsi = bson_iter_utf8(&iter, NULL);

        if (!imsi || !imsi[0]) continue;

        /* Check if subscriber exists */
        bson_t *sub_query = BCON_NEW("imsi", BCON_UTF8(imsi));
        mongoc_cursor_t *sub_cursor = mongoc_collection_find_with_opts(
                sub_coll, sub_query, NULL, NULL);
        const bson_t *sub_doc = NULL;
        bool found = mongoc_cursor_next(sub_cursor, &sub_doc);
        mongoc_cursor_destroy(sub_cursor);
        bson_destroy(sub_query);

        if (!found) {
            /* Get event_id for anomaly key */
            const char *event_id = NULL;
            if (bson_iter_init_find(&iter, doc, "_id") &&
                BSON_ITER_HOLDS_OID(&iter)) {
                const bson_oid_t *oid = bson_iter_oid(&iter);
                char oid_str[25];
                bson_oid_to_string(oid, oid_str);
                event_id = oid_str;
            }

            char explanation[256];
            snprintf(explanation, sizeof(explanation),
                     "SMS event for IMSI=%s but subscriber not found in ocs_subscribers",
                     imsi);

            add_deferred_anomaly(result,
                    OCS_ANOMALY_ORPHAN_SMS_USAGE,
                    imsi, NULL, NULL, NULL, event_id,
                    "subscriber exists",
                    "subscriber missing",
                    explanation);

            result->orphan_sms_usage++;
        }
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (test_db && event_coll) mongoc_collection_destroy(event_coll);
    if (test_db && sub_coll) mongoc_collection_destroy(sub_coll);
}

/*
 * Run all deferred global checks.
 * Called after per-subscriber scan completes.
 */
static void run_deferred_checks(ocs_recon_scan_result_t *result,
                                 const char *test_db)
{
    ogs_info("[scanner] %s Running deferred global checks", result->scan_id);

    check_orphan_reservations(result, test_db);
    check_orphan_usage_records(result, test_db);
    check_orphan_sms_usage(result, test_db);

    /*
     * SESSION_REFERENCES_MISSING_RESERVATION: NOT_CHECKABLE
     *
     * This check would require scanning sessions and verifying each
     * has a matching reservation.  However, the current schema does
     * not store a reservation reference on the session document.
     * A session may have zero or multiple reservations (multi-rating-group),
     * so there is no 1:1 mapping to validate without schema changes.
     *
     * Marking as not checkable rather than guessing.
     */
    result->session_ref_not_checkable = 1;

    ogs_info("[scanner] %s Deferred checks complete: orphan_res=%d orphan_usage=%d orphan_sms=%d",
             result->scan_id,
             result->orphan_reservations,
             result->orphan_usage_records,
             result->orphan_sms_usage);
}

/* ────────────────────────────────────────────────────────────────────
 * HTTP endpoint: GET /reconciliation/scan
 * ──────────────────────────────────────────────────────────────────── */

static size_t build_scan_json(const ocs_recon_scan_result_t *result,
                               char *buf, size_t buflen)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) { buf[0] = '\0'; return 0; }

    cJSON *scan = cJSON_CreateObject();
    cJSON_AddStringToObject(scan, "scan_id", result->scan_id);
    cJSON_AddStringToObject(scan, "started_at", result->started_at);
    cJSON_AddStringToObject(scan, "completed_at", result->completed_at);
    cJSON_AddNumberToObject(scan, "duration_ms", (double)result->duration_ms);

    cJSON_AddNumberToObject(scan, "subscribers_total",
                            result->subscribers_total);
    cJSON_AddNumberToObject(scan, "subscribers_checked",
                            result->subscribers_checked);
    cJSON_AddNumberToObject(scan, "ok_subscribers", result->ok_count);
    cJSON_AddNumberToObject(scan, "warning_subscribers", result->warning_count);
    cJSON_AddNumberToObject(scan, "error_subscribers", result->error_count);
    cJSON_AddNumberToObject(scan, "critical_subscribers",
                            result->critical_count);

    cJSON_AddNumberToObject(scan, "anomaly_count", result->anomaly_count);
    cJSON_AddNumberToObject(scan, "warning_anomalies",
                            result->warning_anomaly_count);
    cJSON_AddNumberToObject(scan, "error_anomalies",
                            result->error_anomaly_count);
    cJSON_AddNumberToObject(scan, "critical_anomalies",
                            result->critical_anomaly_count);

    /* Deferred global check results */
    cJSON_AddNumberToObject(scan, "deferred_anomaly_count",
                            result->deferred_anomaly_count);
    cJSON_AddNumberToObject(scan, "deferred_warning_count",
                            result->deferred_warning_count);
    cJSON_AddNumberToObject(scan, "deferred_error_count",
                            result->deferred_error_count);
    cJSON_AddNumberToObject(scan, "deferred_critical_count",
                            result->deferred_critical_count);
    cJSON_AddBoolToObject(scan, "deferred_truncated",
                          result->deferred_truncated);

    cJSON_AddNumberToObject(scan, "orphan_reservations",
                            result->orphan_reservations);
    cJSON_AddNumberToObject(scan, "orphan_usage_records",
                            result->orphan_usage_records);
    cJSON_AddNumberToObject(scan, "orphan_sms_usage",
                            result->orphan_sms_usage);
    cJSON_AddNumberToObject(scan, "session_ref_not_checkable",
                            result->session_ref_not_checkable);

    /* by_type breakdown — count anomalies by type */
    {
        cJSON *by_type = cJSON_CreateObject();
        /* Count subscriber anomalies by type */
        int type_counts[_OCS_ANOMALY_TYPE_MAX];
        memset(type_counts, 0, sizeof(type_counts));
        for (int i = 0; i < result->collected_anomaly_count; i++) {
            int t = (int)result->collected_anomalies[i].type;
            if (t >= 0 && t < _OCS_ANOMALY_TYPE_MAX)
                type_counts[t]++;
        }
        for (int i = 0; i < result->deferred_anomaly_count; i++) {
            int t = (int)result->deferred_anomalies[i].type;
            if (t >= 0 && t < _OCS_ANOMALY_TYPE_MAX)
                type_counts[t]++;
        }
        for (int i = 0; i < _OCS_ANOMALY_TYPE_MAX; i++) {
            if (type_counts[i] > 0) {
                cJSON_AddNumberToObject(by_type,
                        ocs_recon_anomaly_type_name((ocs_recon_anomaly_type_t)i),
                        type_counts[i]);
            }
        }
        cJSON_AddItemToObjectCS(scan, "by_type", by_type);
    }

    /* Deferred anomalies detail array */
    if (result->deferred_anomaly_count > 0) {
        cJSON *arr = cJSON_CreateArray();
        for (int i = 0; i < result->deferred_anomaly_count; i++) {
            const ocs_recon_deferred_anomaly_t *a =
                &result->deferred_anomalies[i];
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "anomaly_id", a->anomaly_id);
            cJSON_AddStringToObject(item, "type",
                    ocs_recon_anomaly_type_name(a->type));
            cJSON_AddStringToObject(item, "severity",
                    ocs_recon_severity_name(a->severity));
            if (a->imsi[0])
                cJSON_AddStringToObject(item, "imsi", a->imsi);
            if (a->session_id[0])
                cJSON_AddStringToObject(item, "session_id", a->session_id);
            if (a->reservation_id[0])
                cJSON_AddStringToObject(item, "reservation_id", a->reservation_id);
            if (a->usage_id[0])
                cJSON_AddStringToObject(item, "usage_id", a->usage_id);
            if (a->event_id[0])
                cJSON_AddStringToObject(item, "event_id", a->event_id);
            if (a->expected[0])
                cJSON_AddStringToObject(item, "expected", a->expected);
            if (a->actual[0])
                cJSON_AddStringToObject(item, "actual", a->actual);
            if (a->explanation[0])
                cJSON_AddStringToObject(item, "explanation", a->explanation);
            cJSON_AddItemToArray(arr, item);
        }
        cJSON_AddItemToObjectCS(scan, "deferred_anomalies", arr);
    }

    cJSON_AddItemToObjectCS(root, "global_scan", scan);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (!json_str) { buf[0] = '\0'; return 0; }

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

size_t ocs_dump_reconciliation_scan(struct MHD_Connection *connection,
                                     char *buf, size_t buflen,
                                     size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Production: always use real DB. test_db is internal-only. */
    const char *test_db = NULL;

    /* Heap-allocate: struct is ~9MB due to anomaly arrays */
    ocs_recon_scan_result_t *result = ogs_calloc(1, sizeof(*result));
    if (!result) {
        const char *err = "{\"error\":\"out of memory\"}";
        size_t len = strlen(err);
        if (len >= buflen) len = buflen - 1;
        memcpy(buf, err, len);
        buf[len] = '\0';
        return len;
    }

    int rv = ocs_reconcile_global_scan(result, test_db);

    if (rv != OGS_OK) {
        ogs_free(result);
        const char *err = "{\"error\":\"global scan failed\"}";
        size_t len = strlen(err);
        if (len >= buflen) len = buflen - 1;
        memcpy(buf, err, len);
        buf[len] = '\0';
        return len;
    }

    size_t ret = build_scan_json(result, buf, buflen);
    ogs_free(result);
    return ret;
}

/* ────────────────────────────────────────────────────────────────────
 * Test-only: concurrent scan overlap test
 *
 * Runs two scans in separate threads with a delay file to hold the lock.
 * Returns 0 if overlap rejection works correctly, 1 otherwise.
 *
 * This function exists because MHD is single-threaded and cannot test
 * concurrent scan requests via HTTP.
 * ──────────────────────────────────────────────────────────────────── */

/*
 * Mock scan worker — exercises the same mutex/flag overlap-protection
 * path as ocs_reconcile_global_scan() but WITHOUT touching MongoDB.
 *
 * This is safe to call from pthreads because it only uses the mutex
 * and scan_in_progress flag (no DB, no OCS globals).
 *
 * The real scan path (ocs_reconcile_global_scan lines 250-261):
 *   mutex_lock → if (scan_in_progress) { unlock; return ERROR }
 *              → scan_in_progress = true → unlock → ... scan ... →
 *              → mutex_lock → scan_in_progress = false → unlock
 *
 * This mock exercises the identical guard logic.
 */
typedef struct {
    int thread_id;
    int rv;             /* OGS_OK if scan ran, OGS_ERROR if rejected */
    bool success;       /* true if scan "completed" */
    char scan_id[64];   /* non-empty if scan actually ran */
    int actual_execs;   /* 1 if scan ran, 0 if rejected */
} test_scan_worker_t;

static void *test_mock_scan_worker(void *arg)
{
    test_scan_worker_t *w = (test_scan_worker_t *)arg;
    w->scan_id[0] = '\0';
    w->success = false;
    w->actual_execs = 0;

    /* ── Same overlap guard as ocs_reconcile_global_scan() ── */
    ogs_thread_mutex_lock(&scan_lock);
    if (scan_in_progress) {
        ogs_thread_mutex_unlock(&scan_lock);
        ogs_warn("[test] Worker %d: scan rejected (overlap)",
                 w->thread_id);
        w->rv = OGS_ERROR;
        return NULL;
    }
    scan_in_progress = true;
    ogs_thread_mutex_unlock(&scan_lock);

    /* ── Simulate scan work ── */
    snprintf(w->scan_id, sizeof(w->scan_id), "test-scan-%d", w->thread_id);
    w->actual_execs = 1;

    /* Read delay file to hold lock long enough for overlap test */
    FILE *f = fopen("/tmp/ocs_test_scan_delay_ms", "r");
    if (f) {
        int delay_ms = 0;
        if (fscanf(f, "%d", &delay_ms) == 1 && delay_ms > 0) {
            ogs_info("[test] Worker %d: holding lock for %d ms",
                     w->thread_id, delay_ms);
            ogs_msleep(delay_ms);
        }
        fclose(f);
    }

    /* ── Release lock ── */
    ogs_thread_mutex_lock(&scan_lock);
    scan_in_progress = false;
    ogs_thread_mutex_unlock(&scan_lock);

    w->success = true;
    w->rv = OGS_OK;
    ogs_info("[test] Worker %d: scan completed (scan_id=%s)",
             w->thread_id, w->scan_id);
    return NULL;
}

int ocs_recon_scanner_test_overlap(int delay_ms)
{
    pthread_t tA, tB, tC;
    test_scan_worker_t wA = {.thread_id = 1},
                       wB = {.thread_id = 2},
                       wC = {.thread_id = 3};
    int pass = 0, fail = 0;

    /* Write delay file */
    FILE *f = fopen("/tmp/ocs_test_scan_delay_ms", "w");
    if (!f) {
        ogs_error("[test] Cannot write delay file");
        return -1;
    }
    fprintf(f, "%d\n", delay_ms);
    fclose(f);

    ogs_info("[test] Starting concurrent scan overlap test (delay=%d ms)",
             delay_ms);

    /* ── Phase 1: Start Worker A ── */
    pthread_create(&tA, NULL, test_mock_scan_worker, &wA);

    /* Give A time to acquire lock and enter delay */
    usleep(200000); /* 200ms */

    /* ── Phase 2: Start Worker B — must be rejected ── */
    pthread_create(&tB, NULL, test_mock_scan_worker, &wB);

    /* Wait for both to finish */
    pthread_join(tA, NULL);
    pthread_join(tB, NULL);

    /* ── Phase 3: Start Worker C — lock released, must succeed ── */
    pthread_create(&tC, NULL, test_mock_scan_worker, &wC);
    pthread_join(tC, NULL);

    /* Cleanup */
    unlink("/tmp/ocs_test_scan_delay_ms");

    /* ── Assertion A: Worker A ran and completed ── */
    ogs_info("[test] Worker A: rv=%d success=%d scan_id=%s execs=%d",
             wA.rv, wA.success, wA.scan_id, wA.actual_execs);
    if (wA.rv == OGS_OK && wA.success && wA.actual_execs == 1) {
        ogs_info("[test] PASS A_RUNNING: Worker A completed (scan_id=%s)",
                 wA.scan_id);
        pass++;
    } else {
        ogs_error("[test] FAIL A_RUNNING: rv=%d success=%d execs=%d",
                  wA.rv, wA.success, wA.actual_execs);
        fail++;
    }

    /* ── Assertion B: Worker B was rejected ── */
    ogs_info("[test] Worker B: rv=%d success=%d scan_id=%s execs=%d",
             wB.rv, wB.success, wB.scan_id, wB.actual_execs);
    if (wB.rv != OGS_OK) {
        ogs_info("[test] PASS B_REJECTED: Worker B rejected (rv=%d)", wB.rv);
        pass++;
    } else {
        ogs_error("[test] FAIL B_REJECTED: Worker B was not rejected");
        fail++;
    }

    /* ── Assertion C: Worker B had zero actual scan executions ── */
    if (wB.actual_execs == 0) {
        ogs_info("[test] PASS B_NO_EXEC: Worker B actual_scan_executions=0");
        pass++;
    } else {
        ogs_error("[test] FAIL B_NO_EXEC: Worker B actual_execs=%d",
                  wB.actual_execs);
        fail++;
    }

    /* ── Assertion D: Worker B success=false ── */
    if (!wB.success) {
        ogs_info("[test] PASS B_FAIL_FLAG: Worker B success=false");
        pass++;
    } else {
        ogs_error("[test] FAIL B_FAIL_FLAG: Worker B success=true");
        fail++;
    }

    /* ── Assertion E: Lock released after A, C accepted ── */
    ogs_info("[test] Worker C: rv=%d success=%d scan_id=%s execs=%d",
             wC.rv, wC.success, wC.scan_id, wC.actual_execs);
    if (wC.rv == OGS_OK && wC.success && wC.actual_execs == 1) {
        ogs_info("[test] PASS C_ACCEPTED: Worker C completed after lock release (scan_id=%s)",
                 wC.scan_id);
        pass++;
    } else {
        ogs_error("[test] FAIL C_ACCEPTED: rv=%d success=%d execs=%d",
                  wC.rv, wC.success, wC.actual_execs);
        fail++;
    }

    ogs_info("[test] Concurrent scan overlap test: PASS=%d FAIL=%d", pass, fail);

    return (fail == 0) ? 0 : 1;
}

/*
 * HTTP endpoint: GET /reconciliation/scan-overlap-test
 *
 * Runs the concurrent scan overlap test and returns JSON results.
 * Test-only endpoint — not for production use.
 */
size_t ocs_dump_scan_overlap_test(struct MHD_Connection *connection,
                                   char *buf, size_t buflen,
                                   size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    int delay_ms = 5000; /* default delay */

    /* Check for ?delay=N parameter */
    const char *delay_str = MHD_lookup_connection_value(
            connection, MHD_GET_ARGUMENT_KIND, "delay");
    if (delay_str) {
        int d = atoi(delay_str);
        if (d > 0 && d <= 30000) delay_ms = d;
    }

    int rv = ocs_recon_scanner_test_overlap(delay_ms);

    /* Build JSON response */
    char json[512];
    snprintf(json, sizeof(json),
             "{\"test\":\"scan_overlap\","
             "\"delay_ms\":%d,"
             "\"result\":\"%s\","
             "\"pass\":%s}",
             delay_ms,
             rv == 0 ? "PASS" : "FAIL",
             rv == 0 ? "true" : "false");

    size_t len = strlen(json);
    if (len >= buflen) len = buflen - 1;
    memcpy(buf, json, len);
    buf[len] = '\0';
    return len;
}

/* ────────────────────────────────────────────────────────────────────
 * Anomaly List API: GET /reconciliation/anomalies
 *
 * Cursor-based pagination with deterministic sort:
 *   severity DESC → type ASC → imsi ASC → session_id ASC →
 *   reservation_id ASC → anomaly_id ASC
 * ──────────────────────────────────────────────────────────────────── */

/*
 * Cursor structure — encodes the sort key of the last item on a page.
 */
typedef struct {
    int  severity;          /* effective severity (int value) */
    int  type;
    char imsi[64];
    char session_id[256];
    char reservation_id[256];
    char anomaly_id[65];
} recon_cursor_t;

/*
 * Encode cursor to base64 JSON string.
 */
static void encode_cursor(const recon_cursor_t *c, char *out, size_t outlen)
{
    char json[1024];
    int n = snprintf(json, sizeof(json),
            "{\"s\":%d,\"t\":%d,\"i\":\"%s\",\"sid\":\"%s\",\"rid\":\"%s\",\"aid\":\"%s\"}",
            c->severity, c->type, c->imsi, c->session_id,
            c->reservation_id, c->anomaly_id);
    /* Simple base64 encoding */
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0;
    for (int j = 0; j + 2 < n && o + 4 < (int)outlen; j += 3) {
        unsigned int v = ((unsigned char)json[j] << 16) |
                         ((unsigned char)json[j+1] << 8) |
                         ((unsigned char)json[j+2]);
        out[o++] = b64[(v >> 18) & 0x3F];
        out[o++] = b64[(v >> 12) & 0x3F];
        out[o++] = b64[(v >> 6) & 0x3F];
        out[o++] = b64[v & 0x3F];
    }
    out[o] = '\0';
}

/*
 * Decode cursor from base64 JSON string.
 * Returns true on success.
 */
static bool decode_cursor(const char *b64, recon_cursor_t *c)
{
    if (!b64 || !b64[0]) return false;
    /* Simple base64 decode */
    static const unsigned char d64[256] = {
        ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,
        ['I']=8,['J']=9,['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,['P']=15,
        ['Q']=16,['R']=17,['S']=18,['T']=19,['U']=20,['V']=21,['W']=22,['X']=23,
        ['Y']=24,['Z']=25,['a']=26,['b']=27,['c']=28,['d']=29,['e']=30,['f']=31,
        ['g']=32,['h']=33,['i']=34,['j']=35,['k']=36,['l']=37,['m']=38,['n']=39,
        ['o']=40,['p']=41,['q']=42,['r']=43,['s']=44,['t']=45,['u']=46,['v']=47,
        ['w']=48,['x']=49,['y']=50,['z']=51,['0']=52,['1']=53,['2']=54,['3']=55,
        ['4']=56,['5']=57,['6']=58,['7']=59,['8']=60,['9']=61,['+']=62,['/']=63,
    };
    char json[1024];
    int o = 0;
    int len = strlen(b64);
    for (int j = 0; j + 3 < len && o + 3 < (int)sizeof(json); j += 4) {
        unsigned int v = (d64[(unsigned char)b64[j]] << 18) |
                         (d64[(unsigned char)b64[j+1]] << 12) |
                         (d64[(unsigned char)b64[j+2]] << 6) |
                          d64[(unsigned char)b64[j+3]];
        json[o++] = (v >> 16) & 0xFF;
        json[o++] = (v >> 8) & 0xFF;
        json[o++] = v & 0xFF;
    }
    json[o] = '\0';

    /* Parse JSON */
    char *p;
    memset(c, 0, sizeof(*c));
    p = strstr(json, "\"s\":"); if (p) c->severity = atoi(p + 4);
    p = strstr(json, "\"t\":"); if (p) c->type = atoi(p + 4);
    p = strstr(json, "\"i\":\"");
    if (p) { p += 5; char *q = strchr(p, '"'); if (q) { int n = q-p; if (n>63)n=63; memcpy(c->imsi, p, n); } }
    p = strstr(json, "\"sid\":\"");
    if (p) { p += 7; char *q = strchr(p, '"'); if (q) { int n = q-p; if (n>255)n=255; memcpy(c->session_id, p, n); } }
    p = strstr(json, "\"rid\":\"");
    if (p) { p += 7; char *q = strchr(p, '"'); if (q) { int n = q-p; if (n>255)n=255; memcpy(c->reservation_id, p, n); } }
    p = strstr(json, "\"aid\":\"");
    if (p) { p += 7; char *q = strchr(p, '"'); if (q) { int n = q-p; if (n>64)n=64; memcpy(c->anomaly_id, p, n); } }
    return true;
}

/*
 * Build MongoDB query for cursor-based pagination.
 *
 * Sort contract: severity DESC, type ASC, imsi ASC, session_id ASC,
 *                reservation_id ASC, anomaly_id ASC
 *
 * For cursor c, find items that come AFTER c in this sort order.
 */
static bson_t *build_cursor_query(const recon_cursor_t *c)
{
    bson_t *q = bson_new();
    if (!c) return q;

    bson_t or_arr;
    bson_append_array_begin(q, "$or", 3, &or_arr);

    char idx[4];

    /* severity < c->severity (higher value = more severe; DESC means lower values come after) */
    {
        bson_t cond;
        snprintf(idx, sizeof(idx), "0");
        bson_append_document_begin(&or_arr, idx, -1, &cond);
        bson_append_int32(&cond, "severity_effective", 18, c->severity - 1);
        /* All lower severities come after */
        bson_t gte;
        bson_append_document_begin(&cond, "severity_effective", 18, &gte);
        BSON_APPEND_INT32(&gte, "$lt", c->severity);
        bson_append_document_end(&cond, &gte);
        bson_append_document_end(&or_arr, &cond);
    }

    /* severity == c->severity AND type > c->type */
    {
        bson_t cond, and_arr;
        snprintf(idx, sizeof(idx), "1");
        bson_append_document_begin(&or_arr, idx, -1, &cond);
        bson_append_array_begin(&cond, "$and", 4, &and_arr);
        {
            bson_t e0, se;
            bson_append_document_begin(&and_arr, "0", -1, &e0);
            bson_append_document_begin(&e0, "severity_effective", 18, &se);
            BSON_APPEND_INT32(&se, "$eq", c->severity);
            bson_append_document_end(&e0, &se);
            bson_append_document_end(&and_arr, &e0);
        }
        {
            bson_t e1, ty;
            bson_append_document_begin(&and_arr, "1", -1, &e1);
            bson_append_document_begin(&e1, "type", 4, &ty);
            BSON_APPEND_INT32(&ty, "$gt", c->type);
            bson_append_document_end(&e1, &ty);
            bson_append_document_end(&and_arr, &e1);
        }
        bson_append_array_end(&cond, &and_arr);
        bson_append_document_end(&or_arr, &cond);
    }

    /* severity == AND type == AND imsi > c->imsi */
    {
        bson_t cond, and_arr;
        snprintf(idx, sizeof(idx), "2");
        bson_append_document_begin(&or_arr, idx, -1, &cond);
        bson_append_array_begin(&cond, "$and", 4, &and_arr);
        {
            bson_t e;
            bson_append_document_begin(&and_arr, "0", -1, &e);
            bson_t se; bson_append_document_begin(&e, "severity_effective", 18, &se);
            BSON_APPEND_INT32(&se, "$eq", c->severity);
            bson_append_document_end(&e, &se);
            bson_append_document_end(&and_arr, &e);
        }
        {
            bson_t e;
            bson_append_document_begin(&and_arr, "1", -1, &e);
            bson_t ty; bson_append_document_begin(&e, "type", 4, &ty);
            BSON_APPEND_INT32(&ty, "$eq", c->type);
            bson_append_document_end(&e, &ty);
            bson_append_document_end(&and_arr, &e);
        }
        {
            bson_t e;
            bson_append_document_begin(&and_arr, "2", -1, &e);
            bson_t im; bson_append_document_begin(&e, "imsi", 4, &im);
            BSON_APPEND_UTF8(&im, "$gt", c->imsi);
            bson_append_document_end(&e, &im);
            bson_append_document_end(&and_arr, &e);
        }
        bson_append_array_end(&cond, &and_arr);
        bson_append_document_end(&or_arr, &cond);
    }

    /* severity == AND type == AND imsi == AND session_id > c->session_id */
    {
        bson_t cond, and_arr;
        snprintf(idx, sizeof(idx), "3");
        bson_append_document_begin(&or_arr, idx, -1, &cond);
        bson_append_array_begin(&cond, "$and", 4, &and_arr);
        for (int k = 0; k < 3; k++) {
            bson_t e;
            snprintf(idx, sizeof(idx), "%d", k);
            bson_append_document_begin(&and_arr, idx, -1, &e);
            if (k == 0) {
                bson_t se; bson_append_document_begin(&e, "severity_effective", 18, &se);
                BSON_APPEND_INT32(&se, "$eq", c->severity);
                bson_append_document_end(&e, &se);
            } else if (k == 1) {
                bson_t ty; bson_append_document_begin(&e, "type", 4, &ty);
                BSON_APPEND_INT32(&ty, "$eq", c->type);
                bson_append_document_end(&e, &ty);
            } else {
                bson_t im; bson_append_document_begin(&e, "imsi", 4, &im);
                BSON_APPEND_UTF8(&im, "$eq", c->imsi);
                bson_append_document_end(&e, &im);
            }
            bson_append_document_end(&and_arr, &e);
        }
        {
            bson_t e;
            snprintf(idx, sizeof(idx), "3");
            bson_append_document_begin(&and_arr, idx, -1, &e);
            bson_t sid; bson_append_document_begin(&e, "session_id", 10, &sid);
            BSON_APPEND_UTF8(&sid, "$gt", c->session_id);
            bson_append_document_end(&e, &sid);
            bson_append_document_end(&and_arr, &e);
        }
        bson_append_array_end(&cond, &and_arr);
        bson_append_document_end(&or_arr, &cond);
    }

    /* severity == AND type == AND imsi == AND session_id == AND reservation_id > c->reservation_id */
    {
        bson_t cond, and_arr;
        snprintf(idx, sizeof(idx), "4");
        bson_append_document_begin(&or_arr, idx, -1, &cond);
        bson_append_array_begin(&cond, "$and", 4, &and_arr);
        bson_t e0; bson_append_document_begin(&and_arr, "0", -1, &e0);
        bson_t se0; bson_append_document_begin(&e0, "severity_effective", 18, &se0);
        BSON_APPEND_INT32(&se0, "$eq", c->severity);
        bson_append_document_end(&e0, &se0);
        bson_append_document_end(&and_arr, &e0);

        bson_t e1; bson_append_document_begin(&and_arr, "1", -1, &e1);
        bson_t ty1; bson_append_document_begin(&e1, "type", 4, &ty1);
        BSON_APPEND_INT32(&ty1, "$eq", c->type);
        bson_append_document_end(&e1, &ty1);
        bson_append_document_end(&and_arr, &e1);

        bson_t e2; bson_append_document_begin(&and_arr, "2", -1, &e2);
        bson_t im2; bson_append_document_begin(&e2, "imsi", 4, &im2);
        BSON_APPEND_UTF8(&im2, "$eq", c->imsi);
        bson_append_document_end(&e2, &im2);
        bson_append_document_end(&and_arr, &e2);

        bson_t e3; bson_append_document_begin(&and_arr, "3", -1, &e3);
        bson_t sid3; bson_append_document_begin(&e3, "session_id", 10, &sid3);
        BSON_APPEND_UTF8(&sid3, "$eq", c->session_id);
        bson_append_document_end(&e3, &sid3);
        bson_append_document_end(&and_arr, &e3);

        bson_t e4; bson_append_document_begin(&and_arr, "4", -1, &e4);
        bson_t rid; bson_append_document_begin(&e4, "reservation_id", 14, &rid);
        BSON_APPEND_UTF8(&rid, "$gt", c->reservation_id);
        bson_append_document_end(&e4, &rid);
        bson_append_document_end(&and_arr, &e4);

        bson_append_array_end(&cond, &and_arr);
        bson_append_document_end(&or_arr, &cond);
    }

    /* severity == AND type == AND imsi == AND session_id == AND reservation_id == AND anomaly_id > c->anomaly_id */
    {
        bson_t cond, and_arr;
        snprintf(idx, sizeof(idx), "5");
        bson_append_document_begin(&or_arr, idx, -1, &cond);
        bson_append_array_begin(&cond, "$and", 4, &and_arr);
        bson_t e0; bson_append_document_begin(&and_arr, "0", -1, &e0);
        bson_t se0; bson_append_document_begin(&e0, "severity_effective", 18, &se0);
        BSON_APPEND_INT32(&se0, "$eq", c->severity);
        bson_append_document_end(&e0, &se0);
        bson_append_document_end(&and_arr, &e0);

        bson_t e1; bson_append_document_begin(&and_arr, "1", -1, &e1);
        bson_t ty1; bson_append_document_begin(&e1, "type", 4, &ty1);
        BSON_APPEND_INT32(&ty1, "$eq", c->type);
        bson_append_document_end(&e1, &ty1);
        bson_append_document_end(&and_arr, &e1);

        bson_t e2; bson_append_document_begin(&and_arr, "2", -1, &e2);
        bson_t im2; bson_append_document_begin(&e2, "imsi", 4, &im2);
        BSON_APPEND_UTF8(&im2, "$eq", c->imsi);
        bson_append_document_end(&e2, &im2);
        bson_append_document_end(&and_arr, &e2);

        bson_t e3; bson_append_document_begin(&and_arr, "3", -1, &e3);
        bson_t sid3; bson_append_document_begin(&e3, "session_id", 10, &sid3);
        BSON_APPEND_UTF8(&sid3, "$eq", c->session_id);
        bson_append_document_end(&e3, &sid3);
        bson_append_document_end(&and_arr, &e3);

        bson_t e4; bson_append_document_begin(&and_arr, "4", -1, &e4);
        bson_t rid4; bson_append_document_begin(&e4, "reservation_id", 14, &rid4);
        BSON_APPEND_UTF8(&rid4, "$eq", c->reservation_id);
        bson_append_document_end(&e4, &rid4);
        bson_append_document_end(&and_arr, &e4);

        bson_t e5; bson_append_document_begin(&and_arr, "5", -1, &e5);
        bson_t aid; bson_append_document_begin(&e5, "anomaly_id", 10, &aid);
        BSON_APPEND_UTF8(&aid, "$gt", c->anomaly_id);
        bson_append_document_end(&e5, &aid);
        bson_append_document_end(&and_arr, &e5);

        bson_append_array_end(&cond, &and_arr);
        bson_append_document_end(&or_arr, &cond);
    }

    bson_append_array_end(q, &or_arr);
    return q;
}

/*
 * Build sort spec for anomaly list pagination.
 */
static bson_t *build_cursor_sort(void)
{
    return BCON_NEW("sort", "{",
        "severity_effective", BCON_INT32(-1),
        "type", BCON_INT32(1),
        "imsi", BCON_INT32(1),
        "session_id", BCON_INT32(1),
        "reservation_id", BCON_INT32(1),
        "anomaly_id", BCON_INT32(1),
    "}");
}

/*
 * Add a single anomaly history doc to a cJSON array.
 */
static void add_anomaly_doc_to_json(const bson_t *doc, cJSON *arr)
{
    cJSON *item = cJSON_CreateObject();
    const char *s;

    s = bson_get_utf8(doc, "anomaly_id");
    if (s) cJSON_AddStringToObject(item, "anomaly_id", s);

    int type = bson_get_int32(doc, "type");
    cJSON_AddStringToObject(item, "type",
            ocs_recon_anomaly_type_name((ocs_recon_anomaly_type_t)type));

    int sev_base = bson_get_int32(doc, "severity_base");
    cJSON_AddStringToObject(item, "severity_base",
            ocs_recon_severity_name((ocs_recon_severity_t)sev_base));

    int sev_eff = bson_get_int32(doc, "severity_effective");
    cJSON_AddStringToObject(item, "severity_effective",
            ocs_recon_severity_name((ocs_recon_severity_t)sev_eff));

    int stab = bson_get_int32(doc, "stabilization_state");
    cJSON_AddStringToObject(item, "stabilization_state",
            ocs_recon_stabilization_state_name(
                (ocs_recon_stabilization_state_t)stab));

    int64_t age = bson_get_int64(doc, "age_seconds");
    if (age > 0)
        cJSON_AddNumberToObject(item, "age_seconds", (double)age);

    s = bson_get_utf8(doc, "imsi");
    if (s) cJSON_AddStringToObject(item, "imsi", s);
    s = bson_get_utf8(doc, "session_id");
    if (s && s[0]) cJSON_AddStringToObject(item, "session_id", s);
    s = bson_get_utf8(doc, "reservation_id");
    if (s && s[0]) cJSON_AddStringToObject(item, "reservation_id", s);

    int status = bson_get_int32(doc, "status");
    cJSON_AddStringToObject(item, "status",
            ocs_recon_anomaly_status_name((ocs_recon_anomaly_status_t)status));

    s = bson_get_utf8(doc, "first_seen_at");
    if (s) cJSON_AddStringToObject(item, "first_seen_at", s);
    s = bson_get_utf8(doc, "last_seen_at");
    if (s) cJSON_AddStringToObject(item, "last_seen_at", s);

    cJSON_AddNumberToObject(item, "observation_count",
            bson_get_int32(doc, "observation_count"));
    cJSON_AddNumberToObject(item, "consecutive_scans",
            bson_get_int32(doc, "consecutive_scans"));
    cJSON_AddNumberToObject(item, "resolution_missing_scans",
            bson_get_int32(doc, "resolution_missing_scans"));

    s = bson_get_utf8(doc, "resolved_at");
    if (s && s[0]) cJSON_AddStringToObject(item, "resolved_at", s);

    cJSON_AddNumberToObject(item, "reopened_count",
            bson_get_int32(doc, "reopened_count"));

    s = bson_get_utf8(doc, "first_scan_id");
    if (s) cJSON_AddStringToObject(item, "first_scan_id", s);
    s = bson_get_utf8(doc, "last_scan_id");
    if (s) cJSON_AddStringToObject(item, "last_scan_id", s);

    cJSON_AddItemToArray(arr, item);
}

/* Forward declaration for detail handler */
static size_t ocs_dump_recon_anomaly_detail_internal(struct MHD_Connection *connection,
                                               char *buf, size_t buflen,
                                               const char *anomaly_id);

/*
 * Dispatch: if ?anomaly_id is present, return detail; otherwise list.
 */
size_t ocs_dump_reconciliation_anomalies(struct MHD_Connection *connection,
                                          char *buf, size_t buflen,
                                          size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Check if this is a detail request */
    const char *anomaly_id = NULL;
    if (connection)
        anomaly_id = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "anomaly_id");
    if (anomaly_id && anomaly_id[0])
        return ocs_dump_recon_anomaly_detail_internal(connection, buf, buflen,
                anomaly_id);

    const char *status_filter = NULL;
    const char *severity_filter = NULL;
    const char *type_filter = NULL;
    const char *imsi_filter = NULL;
    const char *cursor_str = NULL;
    const char *test_db = NULL;
    int limit = 100;

    if (connection) {
        status_filter = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "status");
        severity_filter = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "severity");
        type_filter = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "type");
        imsi_filter = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "imsi");
        cursor_str = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "cursor");

        const char *limit_str = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "limit");
        if (limit_str && limit_str[0]) {
            int v = atoi(limit_str);
            if (v > 0 && v <= 1000) limit = v;
        }
    }

    if (status_filter && !*status_filter) status_filter = NULL;
    if (severity_filter && !*severity_filter) severity_filter = NULL;
    if (type_filter && !*type_filter) type_filter = NULL;
    if (imsi_filter && !*imsi_filter) imsi_filter = NULL;
    if (cursor_str && !*cursor_str) cursor_str = NULL;
    if (test_db && !*test_db) test_db = NULL;

    /* Open collection */
    bool use_test_db = (test_db && test_db[0]);
    mongoc_collection_t *coll = NULL;
    if (use_test_db) {
        mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
        coll = mongoc_client_get_collection(client, test_db,
                "ocs_reconciliation_anomalies");
    } else {
        coll = (mongoc_collection_t *)ocs_db_get_recon_anomaly_coll();
    }
    if (!coll) {
        const char *err = "{\"error\":\"failed to open collection\"}";
        size_t len = strlen(err);
        if (len >= buflen) len = buflen - 1;
        memcpy(buf, err, len);
        buf[len] = '\0';
        return len;
    }

    /* Build query */
    bson_t *query = bson_new();

    /* Filter: status */
    if (status_filter) {
        if (strcmp(status_filter, "OPEN") == 0)
            bson_append_int32(query, "status", 6, OCS_RECON_ANOMALY_OPEN);
        else if (strcmp(status_filter, "RESOLVED") == 0)
            bson_append_int32(query, "status", 6, OCS_RECON_ANOMALY_RESOLVED);
    }

    /* Filter: severity */
    if (severity_filter) {
        int sv = -1;
        if (strcmp(severity_filter, "WARNING") == 0) sv = OCS_RECON_WARNING;
        else if (strcmp(severity_filter, "ERROR") == 0) sv = OCS_RECON_ERROR;
        else if (strcmp(severity_filter, "CRITICAL") == 0) sv = OCS_RECON_CRITICAL;
        if (sv >= 0) bson_append_int32(query, "severity_effective", 18, sv);
    }

    /* Filter: type */
    if (type_filter) {
        for (int i = 0; i < _OCS_ANOMALY_TYPE_MAX; i++) {
            if (strcmp(ocs_recon_anomaly_type_name((ocs_recon_anomaly_type_t)i),
                       type_filter) == 0) {
                bson_append_int32(query, "type", 4, i);
                break;
            }
        }
    }

    /* Filter: imsi */
    if (imsi_filter) {
        bson_append_utf8(query, "imsi", 4, imsi_filter, -1);
    }

    /* Cursor pagination */
    recon_cursor_t cursor_decoded;
    if (cursor_str && decode_cursor(cursor_str, &cursor_decoded)) {
        bson_t *cursor_q = build_cursor_query(&cursor_decoded);
        /* Merge cursor conditions into query using $and */
        bson_t and_arr;
        bson_append_array_begin(query, "$and", 4, &and_arr);
        {
            bson_t e0;
            bson_append_document_begin(&and_arr, "0", -1, &e0);
            /* Copy existing query fields into e0 */
            bson_iter_t iter;
            bson_iter_init(&iter, query);
            while (bson_iter_next(&iter)) {
                bson_append_value(&e0, bson_iter_key(&iter), -1,
                                  bson_iter_value(&iter));
            }
            bson_append_document_end(&and_arr, &e0);
        }
        {
            bson_t e1;
            bson_append_document_begin(&and_arr, "1", -1, &e1);
            bson_iter_t iter;
            bson_iter_init(&iter, cursor_q);
            while (bson_iter_next(&iter)) {
                bson_append_value(&e1, bson_iter_key(&iter), -1,
                                  bson_iter_value(&iter));
            }
            bson_append_document_end(&and_arr, &e1);
        }
        bson_append_array_end(query, &and_arr);
        bson_destroy(cursor_q);
    }

    /* Sort and limit */
    bson_t *sort = build_cursor_sort();
    bson_t *opts = BCON_NEW(
        "sort", "{",
            "severity_effective", BCON_INT32(-1),
            "type", BCON_INT32(1),
            "imsi", BCON_INT32(1),
            "session_id", BCON_INT32(1),
            "reservation_id", BCON_INT32(1),
            "anomaly_id", BCON_INT32(1),
        "}",
        "limit", BCON_INT64(limit + 1)
    );
    bson_destroy(sort);

    ocs_context_t *ctx = ocs_self();
    ogs_thread_mutex_lock(&ctx->db_lock);

    mongoc_cursor_t *mcursor = mongoc_collection_find_with_opts(
            coll, query, opts, NULL);

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    int count = 0;
    const bson_t *doc = NULL;
    recon_cursor_t next_cursor;
    bool has_next = false;

    while (mongoc_cursor_next(mcursor, &doc)) {
        if (count >= limit) {
            /* We got limit+1 results — there's a next page */
            has_next = true;
            break;
        }
        add_anomaly_doc_to_json(doc, arr);

        /* Save cursor from this item */
        next_cursor.severity = bson_get_int32(doc, "severity_effective");
        next_cursor.type = bson_get_int32(doc, "type");
        const char *s;
        s = bson_get_utf8(doc, "imsi");
        if (s) ogs_cpystrn(next_cursor.imsi, s, sizeof(next_cursor.imsi));
        s = bson_get_utf8(doc, "session_id");
        if (s) ogs_cpystrn(next_cursor.session_id, s, sizeof(next_cursor.session_id));
        s = bson_get_utf8(doc, "reservation_id");
        if (s) ogs_cpystrn(next_cursor.reservation_id, s, sizeof(next_cursor.reservation_id));
        s = bson_get_utf8(doc, "anomaly_id");
        if (s) ogs_cpystrn(next_cursor.anomaly_id, s, sizeof(next_cursor.anomaly_id));

        count++;
    }

    mongoc_cursor_destroy(mcursor);
    bson_destroy(query);
    bson_destroy(opts);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    cJSON_AddNumberToObject(root, "total", count);
    cJSON_AddItemToObjectCS(root, "anomalies", arr);

    if (has_next) {
        char cursor_buf[1024];
        encode_cursor(&next_cursor, cursor_buf, sizeof(cursor_buf));
        cJSON_AddStringToObject(root, "next_cursor", cursor_buf);
    }

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (!json_str) { buf[0] = '\0'; if (use_test_db) mongoc_collection_destroy(coll); return 0; }

    size_t len = strlen(json_str);
    if (len >= buflen) {
        len = buflen - 1;
        memcpy(buf, json_str, len);
        buf[len] = '\0';
    } else {
        memcpy(buf, json_str, len + 1);
    }
    ogs_free(json_str);

    if (use_test_db) mongoc_collection_destroy(coll);
    return len;
}

/* ────────────────────────────────────────────────────────────────────
 * Anomaly Detail: internal handler (called from anomalies dispatcher)
 * ──────────────────────────────────────────────────────────────────── */

static size_t ocs_dump_recon_anomaly_detail_internal(struct MHD_Connection *connection,
                                               char *buf, size_t buflen,
                                               const char *anomaly_id)
{
    if (!buf || buflen == 0) return 0;

    const char *test_db = NULL; /* production: always real DB */

    if (!anomaly_id || !anomaly_id[0]) {
        const char *err = "{\"error\":\"anomaly_id required\"}";
        size_t len = strlen(err);
        if (len >= buflen) len = buflen - 1;
        memcpy(buf, err, len);
        buf[len] = '\0';
        return len;
    }

    bool use_test_db = (test_db && test_db[0]);
    mongoc_collection_t *coll = NULL;
    if (use_test_db) {
        mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
        coll = mongoc_client_get_collection(client, test_db,
                "ocs_reconciliation_anomalies");
    } else {
        coll = (mongoc_collection_t *)ocs_db_get_recon_anomaly_coll();
    }
    if (!coll) {
        const char *err = "{\"error\":\"failed to open collection\"}";
        size_t len = strlen(err);
        if (len >= buflen) len = buflen - 1;
        memcpy(buf, err, len);
        buf[len] = '\0';
        return len;
    }

    bson_t *query = BCON_NEW("anomaly_id", BCON_UTF8(anomaly_id));

    ocs_context_t *ctx = ocs_self();
    ogs_thread_mutex_lock(&ctx->db_lock);

    mongoc_cursor_t *mcursor = mongoc_collection_find_with_opts(
            coll, query, NULL, NULL);
    const bson_t *doc = NULL;
    bool found = mongoc_cursor_next(mcursor, &doc);

    if (!found) {
        mongoc_cursor_destroy(mcursor);
        bson_destroy(query);
        ogs_thread_mutex_unlock(&ctx->db_lock);
        if (use_test_db) mongoc_collection_destroy(coll);

        const char *err = "{\"error\":\"anomaly not found\"}";
        size_t len = strlen(err);
        if (len >= buflen) len = buflen - 1;
        memcpy(buf, err, len);
        buf[len] = '\0';
        return len;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *item = cJSON_CreateObject();
    const char *s;

    s = bson_get_utf8(doc, "anomaly_id");
    if (s) cJSON_AddStringToObject(item, "anomaly_id", s);

    int type = bson_get_int32(doc, "type");
    cJSON_AddStringToObject(item, "type",
            ocs_recon_anomaly_type_name((ocs_recon_anomaly_type_t)type));

    int sev_base = bson_get_int32(doc, "severity_base");
    cJSON_AddStringToObject(item, "severity_base",
            ocs_recon_severity_name((ocs_recon_severity_t)sev_base));

    int sev_eff = bson_get_int32(doc, "severity_effective");
    cJSON_AddStringToObject(item, "severity_effective",
            ocs_recon_severity_name((ocs_recon_severity_t)sev_eff));

    int stab = bson_get_int32(doc, "stabilization_state");
    cJSON_AddStringToObject(item, "stabilization_state",
            ocs_recon_stabilization_state_name(
                (ocs_recon_stabilization_state_t)stab));

    int64_t age = bson_get_int64(doc, "age_seconds");
    if (age > 0)
        cJSON_AddNumberToObject(item, "age_seconds", (double)age);

    s = bson_get_utf8(doc, "imsi");
    if (s) cJSON_AddStringToObject(item, "imsi", s);
    s = bson_get_utf8(doc, "session_id");
    if (s && s[0]) cJSON_AddStringToObject(item, "session_id", s);
    s = bson_get_utf8(doc, "reservation_id");
    if (s && s[0]) cJSON_AddStringToObject(item, "reservation_id", s);

    int status = bson_get_int32(doc, "status");
    cJSON_AddStringToObject(item, "status",
            ocs_recon_anomaly_status_name((ocs_recon_anomaly_status_t)status));

    s = bson_get_utf8(doc, "first_seen_at");
    if (s) cJSON_AddStringToObject(item, "first_seen_at", s);
    s = bson_get_utf8(doc, "last_seen_at");
    if (s) cJSON_AddStringToObject(item, "last_seen_at", s);

    cJSON_AddNumberToObject(item, "observation_count",
            bson_get_int32(doc, "observation_count"));
    cJSON_AddNumberToObject(item, "consecutive_scans",
            bson_get_int32(doc, "consecutive_scans"));
    cJSON_AddNumberToObject(item, "resolution_missing_scans",
            bson_get_int32(doc, "resolution_missing_scans"));

    s = bson_get_utf8(doc, "resolved_at");
    if (s && s[0]) cJSON_AddStringToObject(item, "resolved_at", s);

    cJSON_AddNumberToObject(item, "reopened_count",
            bson_get_int32(doc, "reopened_count"));

    s = bson_get_utf8(doc, "first_scan_id");
    if (s) cJSON_AddStringToObject(item, "first_scan_id", s);
    s = bson_get_utf8(doc, "last_scan_id");
    if (s) cJSON_AddStringToObject(item, "last_scan_id", s);

    /* Identity section */
    cJSON *identity = cJSON_CreateObject();
    {
        const char *aid = bson_get_utf8(doc, "anomaly_id");
        cJSON_AddStringToObject(identity, "anomaly_id", aid);
    }
    cJSON_AddStringToObject(identity, "type",
            ocs_recon_anomaly_type_name((ocs_recon_anomaly_type_t)type));
    {
        const char *imsi_val = bson_get_utf8(doc, "imsi");
        cJSON_AddStringToObject(identity, "imsi", imsi_val);
    }
    s = bson_get_utf8(doc, "session_id");
    if (s && s[0]) cJSON_AddStringToObject(identity, "session_id", s);
    s = bson_get_utf8(doc, "reservation_id");
    if (s && s[0]) cJSON_AddStringToObject(identity, "reservation_id", s);
    cJSON_AddItemToObjectCS(item, "identity", identity);

    cJSON_AddItemToObjectCS(root, "anomaly", item);

    mongoc_cursor_destroy(mcursor);
    bson_destroy(query);
    ogs_thread_mutex_unlock(&ctx->db_lock);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (!json_str) { buf[0] = '\0'; if (use_test_db) mongoc_collection_destroy(coll); return 0; }

    size_t len = strlen(json_str);
    if (len >= buflen) {
        len = buflen - 1;
        memcpy(buf, json_str, len);
        buf[len] = '\0';
    } else {
        memcpy(buf, json_str, len + 1);
    }
    ogs_free(json_str);

    if (use_test_db) mongoc_collection_destroy(coll);
    return len;
}

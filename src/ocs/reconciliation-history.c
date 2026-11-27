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
 * Reconciliation Anomaly History Tracking
 *
 * Tracks anomaly lifecycle across scans:
 *   NEW → OPEN → PERSISTING → RESOLVED → (reopened) → OPEN
 *
 * Writes ONLY to ocs_reconciliation_anomalies collection.
 * Never modifies business collections (ocs_balances, ocs_sessions, etc.).
 */

#include <string.h>
#include <stdlib.h>
#include <time.h>

#include "ogs-core.h"
#include "ocs-context.h"
#include "ocs-db.h"
#include "ogs-dbi.h"
#include "reconciliation.h"
#include "reconciliation-scanner.h"
#include "reconciliation-history.h"

#include "sbi/openapi/external/cJSON.h"

#include <mongoc/mongoc.h>
#include <microhttpd.h>

/* Restore OCS log domain after ogs-metrics.h redefined it */
#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

/* ────────────────────────────────────────────────────────────────────
 * ISO time helper
 * ──────────────────────────────────────────────────────────────────── */

static void history_iso_now(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* ────────────────────────────────────────────────────────────────────
 * Status name helpers
 * ──────────────────────────────────────────────────────────────────── */

const char *ocs_recon_anomaly_status_name(ocs_recon_anomaly_status_t s)
{
    switch (s) {
    case OCS_RECON_ANOMALY_OPEN:     return "OPEN";
    case OCS_RECON_ANOMALY_RESOLVED: return "RESOLVED";
    default: return "UNKNOWN";
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Stabilization state name
 * ──────────────────────────────────────────────────────────────────── */

const char *ocs_recon_stabilization_state_name(ocs_recon_stabilization_state_t s)
{
    switch (s) {
    case OCS_RECON_STAB_TRANSIENT:  return "TRANSIENT";
    case OCS_RECON_STAB_CONFIRMED:  return "CONFIRMED";
    case OCS_RECON_STAB_LONG_LIVED: return "LONG_LIVED";
    default: return "UNKNOWN";
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Effective severity computation
 *
 * Only GY_ACTIVE_SESSION_WITHOUT_RESERVATION gets age escalation.
 * All other types use base severity immediately.
 * ──────────────────────────────────────────────────────────────────── */

ocs_recon_severity_t ocs_recon_compute_effective_severity(
        ocs_recon_anomaly_type_t type,
        ocs_recon_severity_t severity_base,
        int64_t age_seconds,
        ocs_recon_stabilization_state_t *out_state)
{
    if (type == OCS_ANOMALY_GY_ACTIVE_SESSION_WITHOUT_RESERVATION) {
        if (age_seconds > OCS_RECON_AGE_LONG_LIVED_SECS) {
            if (out_state) *out_state = OCS_RECON_STAB_LONG_LIVED;
            return OCS_RECON_ERROR;
        } else if (age_seconds > OCS_RECON_AGE_CONFIRMED_SECS) {
            if (out_state) *out_state = OCS_RECON_STAB_CONFIRMED;
            return OCS_RECON_WARNING;
        } else {
            if (out_state) *out_state = OCS_RECON_STAB_TRANSIENT;
            return OCS_RECON_WARNING;
        }
    }

    /* All other types: effective = base, state = TRANSIENT */
    if (out_state) *out_state = OCS_RECON_STAB_TRANSIENT;
    return severity_base;
}

/* ────────────────────────────────────────────────────────────────────
 * BSON read helpers
 * ──────────────────────────────────────────────────────────────────── */

static const char *bson_get_utf8(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_UTF8(&iter))
        return bson_iter_utf8(&iter, NULL);
    return NULL;
}

static int bson_get_int32(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field)) {
        if (BSON_ITER_HOLDS_INT32(&iter))
            return bson_iter_int32(&iter);
        if (BSON_ITER_HOLDS_INT64(&iter))
            return (int)bson_iter_int64(&iter);
    }
    return 0;
}

static int64_t bson_get_int64(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field)) {
        if (BSON_ITER_HOLDS_INT64(&iter))
            return bson_iter_int64(&iter);
        if (BSON_ITER_HOLDS_INT32(&iter))
            return (int64_t)bson_iter_int32(&iter);
    }
    return 0;
}

/* ────────────────────────────────────────────────────────────────────
 * History record: read from MongoDB
 * ──────────────────────────────────────────────────────────────────── */

typedef struct {
    bool     found;
    char     anomaly_id[65];
    int      type;
    int      severity_base;
    int      severity_effective;
    int      stabilization_state;
    char     imsi[64];
    char     session_id[256];
    char     reservation_id[256];
    char     extra_key[256];
    int      status;
    int64_t  age_seconds;
    char     first_seen_at[32];
    char     last_seen_at[32];
    int      observation_count;
    int      consecutive_scans;
    int      resolution_missing_scans;
    char     resolved_at[32];
    int      reopened_count;
    char     first_scan_id[64];
    char     last_scan_id[64];
} history_record_t;

static bool read_history_record(mongoc_collection_t *coll,
                                 const char *anomaly_id,
                                 history_record_t *rec)
{
    bson_t *query = BCON_NEW("anomaly_id", BCON_UTF8(anomaly_id));
    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
            coll, query, NULL, NULL);
    const bson_t *doc = NULL;
    bool found = mongoc_cursor_next(cursor, &doc);

    memset(rec, 0, sizeof(*rec));

    if (found) {
        rec->found = true;
        const char *s;

        s = bson_get_utf8(doc, "anomaly_id");
        if (s) ogs_cpystrn(rec->anomaly_id, s, sizeof(rec->anomaly_id));

        rec->type = bson_get_int32(doc, "type");
        rec->severity_base = bson_get_int32(doc, "severity_base");
        rec->severity_effective = bson_get_int32(doc, "severity_effective");
        rec->stabilization_state = bson_get_int32(doc, "stabilization_state");

        s = bson_get_utf8(doc, "imsi");
        if (s) ogs_cpystrn(rec->imsi, s, sizeof(rec->imsi));
        s = bson_get_utf8(doc, "session_id");
        if (s) ogs_cpystrn(rec->session_id, s, sizeof(rec->session_id));
        s = bson_get_utf8(doc, "reservation_id");
        if (s) ogs_cpystrn(rec->reservation_id, s, sizeof(rec->reservation_id));
        s = bson_get_utf8(doc, "extra_key");
        if (s) ogs_cpystrn(rec->extra_key, s, sizeof(rec->extra_key));

        rec->status = bson_get_int32(doc, "status");
        rec->age_seconds = bson_get_int64(doc, "age_seconds");

        s = bson_get_utf8(doc, "first_seen_at");
        if (s) ogs_cpystrn(rec->first_seen_at, s, sizeof(rec->first_seen_at));
        s = bson_get_utf8(doc, "last_seen_at");
        if (s) ogs_cpystrn(rec->last_seen_at, s, sizeof(rec->last_seen_at));

        rec->observation_count = bson_get_int32(doc, "observation_count");
        rec->consecutive_scans = bson_get_int32(doc, "consecutive_scans");
        rec->resolution_missing_scans = bson_get_int32(doc, "resolution_missing_scans");

        s = bson_get_utf8(doc, "resolved_at");
        if (s) ogs_cpystrn(rec->resolved_at, s, sizeof(rec->resolved_at));

        rec->reopened_count = bson_get_int32(doc, "reopened_count");

        s = bson_get_utf8(doc, "first_scan_id");
        if (s) ogs_cpystrn(rec->first_scan_id, s, sizeof(rec->first_scan_id));
        s = bson_get_utf8(doc, "last_scan_id");
        if (s) ogs_cpystrn(rec->last_scan_id, s, sizeof(rec->last_scan_id));
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    return found;
}

/* ────────────────────────────────────────────────────────────────────
 * History record: upsert to MongoDB
 * ──────────────────────────────────────────────────────────────────── */

static void upsert_history_record(mongoc_collection_t *coll,
                                   const history_record_t *rec)
{
    bson_t *query = BCON_NEW("anomaly_id", BCON_UTF8(rec->anomaly_id));
    bson_t *update = BCON_NEW(
        "$set", "{",
            "anomaly_id", BCON_UTF8(rec->anomaly_id),
            "type", BCON_INT32(rec->type),
            "severity_base", BCON_INT32(rec->severity_base),
            "severity_effective", BCON_INT32(rec->severity_effective),
            "stabilization_state", BCON_INT32(rec->stabilization_state),
            "imsi", BCON_UTF8(rec->imsi),
            "session_id", BCON_UTF8(rec->session_id),
            "reservation_id", BCON_UTF8(rec->reservation_id),
            "extra_key", BCON_UTF8(rec->extra_key),
            "status", BCON_INT32(rec->status),
            "age_seconds", BCON_INT64(rec->age_seconds),
            "first_seen_at", BCON_UTF8(rec->first_seen_at),
            "last_seen_at", BCON_UTF8(rec->last_seen_at),
            "observation_count", BCON_INT32(rec->observation_count),
            "consecutive_scans", BCON_INT32(rec->consecutive_scans),
            "resolution_missing_scans", BCON_INT32(rec->resolution_missing_scans),
            "resolved_at", BCON_UTF8(rec->resolved_at),
            "reopened_count", BCON_INT32(rec->reopened_count),
            "first_scan_id", BCON_UTF8(rec->first_scan_id),
            "last_scan_id", BCON_UTF8(rec->last_scan_id),
        "}");

    bson_t *opts = BCON_NEW("upsert", BCON_BOOL(true));
    bson_error_t error;
    bool ok = mongoc_collection_update_one(coll, query, update, opts, NULL, &error);
    bson_destroy(opts);
    if (!ok) {
        ogs_error("[history] Failed to upsert anomaly %s: %s",
                  rec->anomaly_id, error.message);
    }

    bson_destroy(query);
    bson_destroy(update);
}

/* ────────────────────────────────────────────────────────────────────
 * Core state machine: process one anomaly against its history
 * ──────────────────────────────────────────────────────────────────── */

/*
 * State machine rules:
 *
 * 1. NEW anomaly (no history):
 *    → status = OPEN
 *    → observation_count = 1, consecutive_scans = 1
 *    → resolution_missing_scans = 0
 *
 * 2. OPEN anomaly seen again:
 *    → status stays OPEN
 *    → observation_count++, consecutive_scans++
 *    → last_seen_at, last_scan_id updated
 *
 * 3. OPEN anomaly missing in complete scan:
 *    → resolution_missing_scans++
 *    → consecutive_scans = 0
 *    → if resolution_missing_scans >= OCS_RECON_RESOLUTION_MISSING_SCANS:
 *        → status = RESOLVED, resolved_at = now
 *
 * 4. RESOLVED anomaly seen again:
 *    → status = OPEN
 *    → reopened_count++
 *    → consecutive_scans = 1
 *    → resolution_missing_scans = 0
 *
 * 5. Incomplete scan (FAILED/INCOMPLETE/ABORTED):
 *    → Do NOT advance resolution_missing_scans
 *    → Do NOT modify any state
 *
 * Idempotency:
 *    → If scan_id matches last_scan_id, skip observation_count increment
 */

static void process_anomaly_seen(mongoc_collection_t *coll,
                                  const char *anomaly_id,
                                  int type, int severity_base,
                                  int64_t age_seconds,
                                  const char *imsi,
                                  const char *session_id,
                                  const char *reservation_id,
                                  const char *extra_key,
                                  const char *scan_id,
                                  const char *now_iso)
{
    history_record_t rec;
    bool exists = read_history_record(coll, anomaly_id, &rec);

    if (!exists) {
        /* Rule 1: NEW anomaly → OPEN */
        memset(&rec, 0, sizeof(rec));
        ogs_cpystrn(rec.anomaly_id, anomaly_id, sizeof(rec.anomaly_id));
        rec.type = type;
        rec.severity_base = severity_base;
        rec.age_seconds = age_seconds;

        /* Compute effective severity and stabilization state */
        ocs_recon_stabilization_state_t stab;
        rec.severity_effective = (int)ocs_recon_compute_effective_severity(
                (ocs_recon_anomaly_type_t)type,
                (ocs_recon_severity_t)severity_base,
                age_seconds, &stab);
        rec.stabilization_state = (int)stab;

        if (imsi) ogs_cpystrn(rec.imsi, imsi, sizeof(rec.imsi));
        if (session_id) ogs_cpystrn(rec.session_id, session_id, sizeof(rec.session_id));
        if (reservation_id) ogs_cpystrn(rec.reservation_id, reservation_id, sizeof(rec.reservation_id));
        if (extra_key) ogs_cpystrn(rec.extra_key, extra_key, sizeof(rec.extra_key));
        rec.status = OCS_RECON_ANOMALY_OPEN;
        ogs_cpystrn(rec.first_seen_at, now_iso, sizeof(rec.first_seen_at));
        ogs_cpystrn(rec.last_seen_at, now_iso, sizeof(rec.last_seen_at));
        rec.observation_count = 1;
        rec.consecutive_scans = 1;
        rec.resolution_missing_scans = 0;
        rec.reopened_count = 0;
        ogs_cpystrn(rec.first_scan_id, scan_id, sizeof(rec.first_scan_id));
        ogs_cpystrn(rec.last_scan_id, scan_id, sizeof(rec.last_scan_id));

        upsert_history_record(coll, &rec);
        ogs_debug("[history] NEW anomaly %s → OPEN (scan=%s, eff_sev=%s, stab=%s)",
                  anomaly_id, scan_id,
                  ocs_recon_severity_name((ocs_recon_severity_t)rec.severity_effective),
                  ocs_recon_stabilization_state_name(stab));
        return;
    }

    /* Idempotency: if same scan_id, skip observation increment */
    if (strcmp(rec.last_scan_id, scan_id) == 0) {
        ogs_debug("[history] SKIP anomaly %s (already processed in scan=%s)",
                  anomaly_id, scan_id);
        return;
    }

    if (rec.status == OCS_RECON_ANOMALY_RESOLVED) {
        /* Rule 4: RESOLVED → reopen as OPEN */
        rec.status = OCS_RECON_ANOMALY_OPEN;
        rec.reopened_count++;
        rec.consecutive_scans = 1;
        rec.resolution_missing_scans = 0;
        rec.age_seconds = age_seconds;
        ogs_cpystrn(rec.last_seen_at, now_iso, sizeof(rec.last_seen_at));
        ogs_cpystrn(rec.last_scan_id, scan_id, sizeof(rec.last_scan_id));
        rec.observation_count++;

        /* Recompute effective severity with latest age */
        ocs_recon_stabilization_state_t stab;
        rec.severity_effective = (int)ocs_recon_compute_effective_severity(
                (ocs_recon_anomaly_type_t)rec.type,
                (ocs_recon_severity_t)rec.severity_base,
                age_seconds, &stab);
        rec.stabilization_state = (int)stab;

        upsert_history_record(coll, &rec);
        ogs_info("[history] REOPEN anomaly %s → OPEN (reopened=%d, scan=%s, eff_sev=%s, stab=%s)",
                 anomaly_id, rec.reopened_count, scan_id,
                 ocs_recon_severity_name((ocs_recon_severity_t)rec.severity_effective),
                 ocs_recon_stabilization_state_name(stab));
        return;
    }

    /* Rule 2: OPEN → still OPEN, update counters */
    rec.observation_count++;
    rec.consecutive_scans++;
    rec.age_seconds = age_seconds;
    ogs_cpystrn(rec.last_seen_at, now_iso, sizeof(rec.last_seen_at));
    ogs_cpystrn(rec.last_scan_id, scan_id, sizeof(rec.last_scan_id));

    /* Recompute effective severity with latest age */
    ocs_recon_stabilization_state_t stab;
    rec.severity_effective = (int)ocs_recon_compute_effective_severity(
            (ocs_recon_anomaly_type_t)rec.type,
            (ocs_recon_severity_t)rec.severity_base,
            age_seconds, &stab);
    rec.stabilization_state = (int)stab;

    upsert_history_record(coll, &rec);
    ogs_debug("[history] PERSISTING anomaly %s (obs=%d, consec=%d, scan=%s, eff_sev=%s, stab=%s)",
              anomaly_id, rec.observation_count, rec.consecutive_scans, scan_id,
              ocs_recon_severity_name((ocs_recon_severity_t)rec.severity_effective),
              ocs_recon_stabilization_state_name(stab));
}

/*
 * Process anomalies that were NOT seen in this scan (potential resolution).
 * Only called for successful scans.
 */
static void process_anomaly_missing(mongoc_collection_t *coll,
                                     const char *anomaly_id,
                                     const char *scan_id,
                                     const char *now_iso)
{
    history_record_t rec;
    if (!read_history_record(coll, anomaly_id, &rec))
        return; /* Not in history, nothing to do */

    if (rec.status == OCS_RECON_ANOMALY_RESOLVED)
        return; /* Already resolved */

    /* Idempotency: if we already processed this missing for this scan, skip */
    if (strcmp(rec.last_scan_id, scan_id) == 0 &&
        rec.resolution_missing_scans > 0) {
        return;
    }

    /* Rule 3: OPEN anomaly missing → advance resolution counter */
    rec.resolution_missing_scans++;
    rec.consecutive_scans = 0;
    ogs_cpystrn(rec.last_scan_id, scan_id, sizeof(rec.last_scan_id));

    if (rec.resolution_missing_scans >= OCS_RECON_RESOLUTION_MISSING_SCANS) {
        /* Threshold reached → RESOLVED */
        rec.status = OCS_RECON_ANOMALY_RESOLVED;
        ogs_cpystrn(rec.resolved_at, now_iso, sizeof(rec.resolved_at));

        upsert_history_record(coll, &rec);
        ogs_info("[history] RESOLVED anomaly %s (missing=%d, scan=%s)",
                 anomaly_id, rec.resolution_missing_scans, scan_id);
    } else {
        upsert_history_record(coll, &rec);
        ogs_debug("[history] MISSING anomaly %s (missing=%d/%d, scan=%s)",
                  anomaly_id, rec.resolution_missing_scans,
                  OCS_RECON_RESOLUTION_MISSING_SCANS, scan_id);
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Collect all anomaly IDs seen in a scan
 * ──────────────────────────────────────────────────────────────────── */

#define MAX_SEEN_IDS 4096

typedef struct {
    char ids[MAX_SEEN_IDS][65];
    int  count;
} seen_ids_t;

static void seen_ids_add(seen_ids_t *seen, const char *anomaly_id)
{
    if (seen->count >= MAX_SEEN_IDS) return;
    /* Dedup: check if already present */
    for (int i = 0; i < seen->count; i++) {
        if (strcmp(seen->ids[i], anomaly_id) == 0)
            return;
    }
    ogs_cpystrn(seen->ids[seen->count], anomaly_id, 65);
    seen->count++;
}

/* ────────────────────────────────────────────────────────────────────
 * Main entry: update history after a scan completes
 * ──────────────────────────────────────────────────────────────────── */

int ocs_recon_history_update(const char *scan_id, bool scan_success,
        const ocs_recon_anomaly_t *subscriber_anomalies,
        int subscriber_anomaly_count,
        const ocs_recon_deferred_anomaly_t *deferred_anomalies,
        int deferred_anomaly_count,
        const char *test_db)
{
    ocs_context_t *ctx = ocs_self();
    bool use_test_db = (test_db && test_db[0]);
    mongoc_collection_t *coll = NULL;
    char now_iso[32];

    if (!scan_id) return OGS_ERROR;

    history_iso_now(now_iso, sizeof(now_iso));

    /* Get the collection */
    if (use_test_db) {
        mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
        coll = mongoc_client_get_collection(client, test_db,
                "ocs_reconciliation_anomalies");
    } else {
        coll = (mongoc_collection_t *)ocs_db_get_recon_anomaly_coll();
    }

    if (!coll) {
        ogs_error("[history] Failed to open ocs_reconciliation_anomalies collection");
        return OGS_ERROR;
    }

    ogs_thread_mutex_lock(&ctx->db_lock);

    /* Step 1: Collect all anomaly IDs seen in this scan */
    seen_ids_t seen;
    memset(&seen, 0, sizeof(seen));

    for (int i = 0; i < subscriber_anomaly_count; i++) {
        if (subscriber_anomalies[i].anomaly_id[0])
            seen_ids_add(&seen, subscriber_anomalies[i].anomaly_id);
    }
    for (int i = 0; i < deferred_anomaly_count; i++) {
        if (deferred_anomalies[i].anomaly_id[0])
            seen_ids_add(&seen, deferred_anomalies[i].anomaly_id);
    }

    ogs_info("[history] Scan %s: %d unique anomalies seen (success=%s)",
             scan_id, seen.count, scan_success ? "true" : "false");

    /* Step 2: Process each seen anomaly */
    for (int i = 0; i < subscriber_anomaly_count; i++) {
        const ocs_recon_anomaly_t *a = &subscriber_anomalies[i];
        if (!a->anomaly_id[0]) continue;

        process_anomaly_seen(coll, a->anomaly_id,
                (int)a->type, (int)a->severity,
                a->age_seconds,
                a->imsi, a->session_id, a->reservation_id,
                NULL, /* extra_key not in per-subscriber anomaly */
                scan_id, now_iso);
    }

    for (int i = 0; i < deferred_anomaly_count; i++) {
        const ocs_recon_deferred_anomaly_t *a = &deferred_anomalies[i];
        if (!a->anomaly_id[0]) continue;

        process_anomaly_seen(coll, a->anomaly_id,
                (int)a->type, (int)a->severity,
                0, /* deferred anomalies don't carry age */
                a->imsi, a->session_id, a->reservation_id,
                a->usage_id, /* use usage_id as extra_key */
                scan_id, now_iso);
    }

    /* Step 3: If scan was successful, check for missing anomalies */
    if (scan_success) {
        /*
         * Find all OPEN anomalies whose last_scan_id != this scan_id.
         * These are anomalies that were not seen in this scan.
         */
        bson_t *query = BCON_NEW(
            "status", BCON_INT32(OCS_RECON_ANOMALY_OPEN),
            "last_scan_id", "{", "$ne", BCON_UTF8(scan_id), "}"
        );
        mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
                coll, query, NULL, NULL);
        const bson_t *doc = NULL;

        /* Collect IDs to process (can't modify during iteration) */
        char missing_ids[MAX_SEEN_IDS][65];
        int missing_count = 0;

        while (mongoc_cursor_next(cursor, &doc) &&
               missing_count < MAX_SEEN_IDS) {
            const char *aid = bson_get_utf8(doc, "anomaly_id");
            if (aid && aid[0]) {
                ogs_cpystrn(missing_ids[missing_count], aid, 65);
                missing_count++;
            }
        }

        mongoc_cursor_destroy(cursor);
        bson_destroy(query);

        /* Process missing anomalies */
        for (int i = 0; i < missing_count; i++) {
            process_anomaly_missing(coll, missing_ids[i], scan_id, now_iso);
        }

        ogs_info("[history] Scan %s: %d OPEN anomalies not seen (potential resolution)",
                 scan_id, missing_count);
    } else {
        ogs_info("[history] Scan %s: incomplete — skipping resolution checks",
                 scan_id);
    }

    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (use_test_db && coll)
        mongoc_collection_destroy(coll);

    return OGS_OK;
}

/* ────────────────────────────────────────────────────────────────────
 * HTTP endpoint: GET /reconciliation/history
 * ──────────────────────────────────────────────────────────────────── */

static size_t build_history_json(mongoc_collection_t *coll,
                                  const char *status_filter,
                                  const char *imsi_filter,
                                  int limit,
                                  char *buf, size_t buflen)
{
    bson_t *query = bson_new();
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;

    /* Build query */
    if (status_filter && status_filter[0]) {
        if (strcmp(status_filter, "OPEN") == 0)
            bson_append_int32(query, "status", 6, OCS_RECON_ANOMALY_OPEN);
        else if (strcmp(status_filter, "RESOLVED") == 0)
            bson_append_int32(query, "status", 6, OCS_RECON_ANOMALY_RESOLVED);
    }
    if (imsi_filter && imsi_filter[0]) {
        bson_append_utf8(query, "imsi", 4, imsi_filter, -1);
    }

    opts = BCON_NEW(
        "sort", "{", "last_seen_at", BCON_INT32(-1), "}",
        "limit", BCON_INT64(limit)
    );

    cursor = mongoc_collection_find_with_opts(coll, query, opts, NULL);

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();

    int count = 0;
    while (mongoc_cursor_next(cursor, &doc)) {
        cJSON *item = cJSON_CreateObject();

        const char *s;
        s = bson_get_utf8(doc, "anomaly_id");
        if (s) cJSON_AddStringToObject(item, "anomaly_id", s);

        int type = bson_get_int32(doc, "type");
        cJSON_AddStringToObject(item, "type",
                ocs_recon_anomaly_type_name((ocs_recon_anomaly_type_t)type));

        int sev = bson_get_int32(doc, "severity_base");
        cJSON_AddStringToObject(item, "severity_base",
                ocs_recon_severity_name((ocs_recon_severity_t)sev));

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
        count++;
    }

    cJSON_AddNumberToObject(root, "total", count);
    cJSON_AddItemToObjectCS(root, "history", arr);

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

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

size_t ocs_dump_reconciliation_history(struct MHD_Connection *connection,
                                        char *buf, size_t buflen,
                                        size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    const char *status_filter = NULL;
    const char *imsi_filter = NULL;
    const char *test_db = NULL; /* production: always real DB */
    int limit = 100;

    if (connection) {
        status_filter = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "status");
        imsi_filter = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "imsi");

        const char *limit_str = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "limit");
        if (limit_str && limit_str[0]) {
            int v = atoi(limit_str);
            if (v > 0 && v <= 10000) limit = v;
        }
    }

    if (status_filter && !*status_filter) status_filter = NULL;
    if (imsi_filter && !*imsi_filter) imsi_filter = NULL;
    if (test_db && !*test_db) test_db = NULL;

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

    size_t ret = build_history_json(coll, status_filter, imsi_filter,
                                     limit, buf, buflen);

    if (use_test_db && coll)
        mongoc_collection_destroy(coll);

    return ret;
}

/* ────────────────────────────────────────────────────────────────────
 * Query: get a single anomaly history by anomaly_id
 * ──────────────────────────────────────────────────────────────────── */

static void record_to_history(const history_record_t *rec,
        ocs_recon_anomaly_history_t *out)
{
    memset(out, 0, sizeof(*out));
    ogs_cpystrn(out->anomaly_id, rec->anomaly_id, sizeof(out->anomaly_id));
    out->type = (ocs_recon_anomaly_type_t)rec->type;
    out->severity_base = (ocs_recon_severity_t)rec->severity_base;
    out->severity_effective = (ocs_recon_severity_t)rec->severity_effective;
    out->stabilization_state = (ocs_recon_stabilization_state_t)rec->stabilization_state;
    ogs_cpystrn(out->imsi, rec->imsi, sizeof(out->imsi));
    ogs_cpystrn(out->session_id, rec->session_id, sizeof(out->session_id));
    ogs_cpystrn(out->reservation_id, rec->reservation_id, sizeof(out->reservation_id));
    ogs_cpystrn(out->extra_key, rec->extra_key, sizeof(out->extra_key));
    out->status = (ocs_recon_anomaly_status_t)rec->status;
    out->age_seconds = rec->age_seconds;
    ogs_cpystrn(out->first_seen_at, rec->first_seen_at, sizeof(out->first_seen_at));
    ogs_cpystrn(out->last_seen_at, rec->last_seen_at, sizeof(out->last_seen_at));
    out->observation_count = rec->observation_count;
    out->consecutive_scans = rec->consecutive_scans;
    out->resolution_missing_scans = rec->resolution_missing_scans;
    ogs_cpystrn(out->resolved_at, rec->resolved_at, sizeof(out->resolved_at));
    out->reopened_count = rec->reopened_count;
    ogs_cpystrn(out->first_scan_id, rec->first_scan_id, sizeof(out->first_scan_id));
    ogs_cpystrn(out->last_scan_id, rec->last_scan_id, sizeof(out->last_scan_id));
}

/*
 * Get collection: production or test DB.
 */
static mongoc_collection_t *get_anomaly_coll(const char *test_db)
{
    if (test_db && test_db[0]) {
        mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
        return mongoc_client_get_collection(client, test_db,
                "ocs_reconciliation_anomalies");
    }
    return (mongoc_collection_t *)ocs_db_get_recon_anomaly_coll();
}

int ocs_recon_history_get_by_anomaly_id(const char *anomaly_id,
        ocs_recon_anomaly_history_t *out)
{
    return ocs_recon_history_get_by_anomaly_id_db(anomaly_id, out, NULL);
}

int ocs_recon_history_get_by_anomaly_id_db(const char *anomaly_id,
        ocs_recon_anomaly_history_t *out, const char *test_db)
{
    if (!anomaly_id || !anomaly_id[0] || !out)
        return OGS_ERROR;

    bool use_test_db = (test_db && test_db[0]);
    mongoc_collection_t *coll = get_anomaly_coll(test_db);
    if (!coll) return OGS_ERROR;

    ocs_context_t *ctx = ocs_self();
    ogs_thread_mutex_lock(&ctx->db_lock);

    history_record_t rec;
    bool found = read_history_record(coll, anomaly_id, &rec);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (use_test_db && coll)
        mongoc_collection_destroy(coll);

    if (!found) return OGS_ERROR;

    record_to_history(&rec, out);
    return OGS_OK;
}

int ocs_recon_history_list(const char *imsi,
        ocs_recon_anomaly_history_t *out, size_t max_count, size_t *actual_count)
{
    return ocs_recon_history_list_db(imsi, out, max_count, actual_count, NULL);
}

int ocs_recon_history_list_db(const char *imsi,
        ocs_recon_anomaly_history_t *out, size_t max_count, size_t *actual_count,
        const char *test_db)
{
    if (!imsi || !imsi[0] || !out || !actual_count)
        return OGS_ERROR;

    *actual_count = 0;

    bool use_test_db = (test_db && test_db[0]);
    mongoc_collection_t *coll = get_anomaly_coll(test_db);
    if (!coll) return OGS_ERROR;

    ocs_context_t *ctx = ocs_self();
    ogs_thread_mutex_lock(&ctx->db_lock);

    bson_t *query = BCON_NEW("imsi", BCON_UTF8(imsi));
    bson_t *opts = BCON_NEW(
            "sort", "{", "last_seen_at", BCON_INT32(-1), "}",
            "limit", BCON_INT64((int64_t)max_count));
    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(
            coll, query, opts, NULL);
    const bson_t *doc = NULL;

    size_t count = 0;
    while (mongoc_cursor_next(cursor, &doc) && count < max_count) {
        history_record_t rec;
        memset(&rec, 0, sizeof(rec));
        rec.found = true;

        const char *s;
        s = bson_get_utf8(doc, "anomaly_id");
        if (s) ogs_cpystrn(rec.anomaly_id, s, sizeof(rec.anomaly_id));
        rec.type = bson_get_int32(doc, "type");
        rec.severity_base = bson_get_int32(doc, "severity_base");
        rec.severity_effective = bson_get_int32(doc, "severity_effective");
        rec.stabilization_state = bson_get_int32(doc, "stabilization_state");
        s = bson_get_utf8(doc, "imsi");
        if (s) ogs_cpystrn(rec.imsi, s, sizeof(rec.imsi));
        s = bson_get_utf8(doc, "session_id");
        if (s) ogs_cpystrn(rec.session_id, s, sizeof(rec.session_id));
        s = bson_get_utf8(doc, "reservation_id");
        if (s) ogs_cpystrn(rec.reservation_id, s, sizeof(rec.reservation_id));
        s = bson_get_utf8(doc, "extra_key");
        if (s) ogs_cpystrn(rec.extra_key, s, sizeof(rec.extra_key));
        rec.status = bson_get_int32(doc, "status");
        rec.age_seconds = bson_get_int64(doc, "age_seconds");
        s = bson_get_utf8(doc, "first_seen_at");
        if (s) ogs_cpystrn(rec.first_seen_at, s, sizeof(rec.first_seen_at));
        s = bson_get_utf8(doc, "last_seen_at");
        if (s) ogs_cpystrn(rec.last_seen_at, s, sizeof(rec.last_seen_at));
        rec.observation_count = bson_get_int32(doc, "observation_count");
        rec.consecutive_scans = bson_get_int32(doc, "consecutive_scans");
        rec.resolution_missing_scans = bson_get_int32(doc, "resolution_missing_scans");
        s = bson_get_utf8(doc, "resolved_at");
        if (s) ogs_cpystrn(rec.resolved_at, s, sizeof(rec.resolved_at));
        rec.reopened_count = bson_get_int32(doc, "reopened_count");
        s = bson_get_utf8(doc, "first_scan_id");
        if (s) ogs_cpystrn(rec.first_scan_id, s, sizeof(rec.first_scan_id));
        s = bson_get_utf8(doc, "last_scan_id");
        if (s) ogs_cpystrn(rec.last_scan_id, s, sizeof(rec.last_scan_id));

        record_to_history(&rec, &out[count]);
        count++;
    }

    mongoc_cursor_destroy(cursor);
    bson_destroy(query);
    bson_destroy(opts);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    if (use_test_db && coll)
        mongoc_collection_destroy(coll);

    *actual_count = count;
    return OGS_OK;
}

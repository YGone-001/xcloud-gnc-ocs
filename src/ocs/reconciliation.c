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
 * Billing Reconciliation Engine — READ ONLY
 *
 * Performs deterministic, idempotent consistency checks across
 * subscriber / balance / reservation / session / usage / event data.
 *
 * NEVER writes to MongoDB.  Detect → Classify → Explain → Report.
 *
 * HTTP endpoint:
 *   GET /reconciliation              — global summary
 *   GET /reconciliation/{imsi}       — per-subscriber detail
 *   (also: GET /reconciliation?imsi=...)
 */

#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

#include "ogs-core.h"
#include "ogs-crypt.h"
#include "ocs-context.h"
#include "ocs-db.h"
#include "ogs-dbi.h"
#include "reconciliation.h"
#include "reconciliation-history.h"
#include "reconciliation-scanner.h"
#include "metrics.h"

#include "sbi/openapi/external/cJSON.h"

#include <mongoc/mongoc.h>
#include <microhttpd.h>

/* Restore OCS log domain after ogs-metrics.h redefined it */
#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

/* API return cap: max anomalies returned per subscriber (sort-before-truncate) */
#define OCS_RECON_API_RETURN_CAP 256

/* ────────────────────────────────────────────────────────────────────
 * Anomaly type metadata
 * ──────────────────────────────────────────────────────────────────── */

typedef struct {
    const char *name;
    ocs_recon_severity_t severity;
} anomaly_meta_t;

static const anomaly_meta_t anomaly_meta[_OCS_ANOMALY_TYPE_MAX] = {
    [OCS_ANOMALY_BALANCE_ACCOUNTING_MISMATCH] =
        { "BALANCE_ACCOUNTING_MISMATCH", OCS_RECON_CRITICAL },
    [OCS_ANOMALY_BALANCE_RESERVED_MISMATCH] =
        { "BALANCE_RESERVED_MISMATCH", OCS_RECON_CRITICAL },
    [OCS_ANOMALY_BALANCE_AVAILABLE_MISMATCH] =
        { "BALANCE_AVAILABLE_MISMATCH", OCS_RECON_CRITICAL },

    [OCS_ANOMALY_ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER] =
        { "ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER", OCS_RECON_ERROR },
    [OCS_ANOMALY_ACTIVE_RESERVATION_WITHOUT_SESSION] =
        { "ACTIVE_RESERVATION_WITHOUT_SESSION", OCS_RECON_ERROR },
    [OCS_ANOMALY_SESSION_REFERENCES_MISSING_RESERVATION] =
        { "SESSION_REFERENCES_MISSING_RESERVATION", OCS_RECON_ERROR },

    [OCS_ANOMALY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION] =
        { "CLOSED_SESSION_WITH_ACTIVE_RESERVATION", OCS_RECON_ERROR },
    [OCS_ANOMALY_ACTIVE_SESSION_WITH_TERMINAL_RESERVATION] =
        { "ACTIVE_SESSION_WITH_TERMINAL_RESERVATION", OCS_RECON_ERROR },  /* deprecated: false positive */
    [OCS_ANOMALY_GY_MULTIPLE_ACTIVE_RESERVATIONS] =
        { "GY_MULTIPLE_ACTIVE_RESERVATIONS", OCS_RECON_ERROR },

    [OCS_ANOMALY_GY_CCRI_MISSING_INITIAL_RESERVATION] =
        { "GY_CCRI_MISSING_INITIAL_RESERVATION", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRI_DUPLICATE_INITIAL_RESERVATION] =
        { "GY_CCRI_DUPLICATE_INITIAL_RESERVATION", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRI_INVALID_REQUEST_NUMBER] =
        { "GY_CCRI_INVALID_REQUEST_NUMBER", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRI_INITIAL_GRANT_MISMATCH] =
        { "GY_CCRI_INITIAL_GRANT_MISMATCH", OCS_RECON_ERROR },

    [OCS_ANOMALY_GY_CCRU_DUPLICATE_USAGE] =
        { "GY_CCRU_DUPLICATE_USAGE", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRU_MISSING_GRANT_RESERVATION] =
        { "GY_CCRU_MISSING_GRANT_RESERVATION", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRU_DUPLICATE_GRANT_RESERVATION] =
        { "GY_CCRU_DUPLICATE_GRANT_RESERVATION", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRU_GRANT_MISMATCH] =
        { "GY_CCRU_GRANT_MISMATCH", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRU_SESSION_REQUEST_BEHIND] =
        { "GY_CCRU_SESSION_REQUEST_BEHIND", OCS_RECON_ERROR },

    [OCS_ANOMALY_GY_CCRT_SESSION_NOT_CLOSED] =
        { "GY_CCRT_SESSION_NOT_CLOSED", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRT_ACTIVE_RESERVATION_REMAINS] =
        { "GY_CCRT_ACTIVE_RESERVATION_REMAINS", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRT_CLOSED_AT_MISSING] =
        { "GY_CCRT_CLOSED_AT_MISSING", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRT_NONZERO_TERMINATION_GRANT] =
        { "GY_CCRT_NONZERO_TERMINATION_GRANT", OCS_RECON_ERROR },
    [OCS_ANOMALY_GY_CCRT_DUPLICATE_TERMINATION_USAGE] =
        { "GY_CCRT_DUPLICATE_TERMINATION_USAGE", OCS_RECON_ERROR },

    [OCS_ANOMALY_UNKNOWN_SESSION_STATE] =
        { "UNKNOWN_SESSION_STATE", OCS_RECON_ERROR },
    [OCS_ANOMALY_STUCK_CLOSING_SESSION] =
        { "STUCK_CLOSING_SESSION", OCS_RECON_WARNING },
    [OCS_ANOMALY_CLOSED_SESSION_INCOMPLETE_LIFECYCLE] =
        { "CLOSED_SESSION_INCOMPLETE_LIFECYCLE", OCS_RECON_ERROR },

    [OCS_ANOMALY_MISSING_LIFECYCLE_EVENT] =
        { "MISSING_LIFECYCLE_EVENT", OCS_RECON_ERROR },
    [OCS_ANOMALY_DUPLICATE_LIFECYCLE_EVENT] =
        { "DUPLICATE_LIFECYCLE_EVENT", OCS_RECON_ERROR },
    [OCS_ANOMALY_LIFECYCLE_EVENT_SESSION_MISMATCH] =
        { "LIFECYCLE_EVENT_SESSION_MISMATCH", OCS_RECON_ERROR },

    [OCS_ANOMALY_SAFE_EVENT_ACCOUNTING_MISMATCH] =
        { "SAFE_EVENT_ACCOUNTING_MISMATCH", OCS_RECON_CRITICAL },
    [OCS_ANOMALY_SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE] =
        { "SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE", OCS_RECON_CRITICAL },
    [OCS_ANOMALY_ORPHAN_RECONCILE_ACCOUNTING_MISMATCH] =
        { "ORPHAN_RECONCILE_ACCOUNTING_MISMATCH", OCS_RECON_ERROR },

    [OCS_ANOMALY_DUPLICATE_USAGE_RECORD] =
        { "DUPLICATE_USAGE_RECORD", OCS_RECON_ERROR },
    [OCS_ANOMALY_ORPHAN_USAGE_RECORD] =
        { "ORPHAN_USAGE_RECORD", OCS_RECON_WARNING },
    [OCS_ANOMALY_INVALID_USAGE_VALUE] =
        { "INVALID_USAGE_VALUE", OCS_RECON_ERROR },

    [OCS_ANOMALY_GY_ACTIVE_SESSION_WITHOUT_RESERVATION] =
        { "GY_ACTIVE_SESSION_WITHOUT_RESERVATION", OCS_RECON_WARNING },
    [OCS_ANOMALY_GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION] =
        { "GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION", OCS_RECON_ERROR },

    [OCS_ANOMALY_RO_VOICE_NEGATIVE_USAGE] =
        { "RO_VOICE_NEGATIVE_USAGE", OCS_RECON_ERROR },
    [OCS_ANOMALY_RO_VOICE_RESERVED_AGGREGATE_MISMATCH] =
        { "RO_VOICE_RESERVED_AGGREGATE_MISMATCH", OCS_RECON_ERROR },
    [OCS_ANOMALY_RO_VOICE_BALANCE_USAGE_MISMATCH] =
        { "RO_VOICE_BALANCE_USAGE_MISMATCH", OCS_RECON_ERROR },
    [OCS_ANOMALY_RO_VOICE_SESSION_USAGE_MISMATCH] =
        { "RO_VOICE_SESSION_USAGE_MISMATCH", OCS_RECON_ERROR },
    [OCS_ANOMALY_RO_VOICE_RESERVATION_WITHOUT_SESSION] =
        { "RO_VOICE_RESERVATION_WITHOUT_SESSION", OCS_RECON_ERROR },
    [OCS_ANOMALY_RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION] =
        { "RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION", OCS_RECON_ERROR },
    [OCS_ANOMALY_RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION] =
        { "RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION", OCS_RECON_ERROR },
    [OCS_ANOMALY_RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE] =
        { "RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE", OCS_RECON_WARNING },
    [OCS_ANOMALY_RO_VOICE_BALANCE_INVARIANT_VIOLATION] =
        { "RO_VOICE_BALANCE_INVARIANT_VIOLATION", OCS_RECON_CRITICAL },

    [OCS_ANOMALY_DUPLICATE_SMS_CHARGE_EVENT] =
        { "DUPLICATE_SMS_CHARGE_EVENT", OCS_RECON_ERROR },
    [OCS_ANOMALY_ORPHAN_SMS_USAGE] =
        { "ORPHAN_SMS_USAGE", OCS_RECON_WARNING },
    [OCS_ANOMALY_RO_SMS_BALANCE_USAGE_MISMATCH] =
        { "RO_SMS_BALANCE_USAGE_MISMATCH", OCS_RECON_ERROR },
    [OCS_ANOMALY_RO_SMS_BALANCE_INVARIANT_VIOLATION] =
        { "RO_SMS_BALANCE_INVARIANT_VIOLATION", OCS_RECON_CRITICAL },
};

const char *ocs_recon_anomaly_type_name(ocs_recon_anomaly_type_t t)
{
    if (t >= 0 && t < _OCS_ANOMALY_TYPE_MAX && anomaly_meta[t].name)
        return anomaly_meta[t].name;
    return "UNKNOWN";
}

ocs_recon_severity_t ocs_recon_anomaly_type_severity(ocs_recon_anomaly_type_t t)
{
    if (t >= 0 && t < _OCS_ANOMALY_TYPE_MAX)
        return anomaly_meta[t].severity;
    return OCS_RECON_ERROR;
}

/* ────────────────────────────────────────────────────────────────────
 * BSON helpers (same pattern as billing-check.c)
 * ──────────────────────────────────────────────────────────────────── */

static int64_t bson_get_int64(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field)) {
        if (BSON_ITER_HOLDS_INT64(&iter))
            return bson_iter_int64(&iter);
        if (BSON_ITER_HOLDS_INT32(&iter))
            return bson_iter_int32(&iter);
        if (BSON_ITER_HOLDS_DOUBLE(&iter))
            return (int64_t)bson_iter_double(&iter);
    }
    return 0;
}

static int bson_get_int32(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field)) {
        if (BSON_ITER_HOLDS_INT32(&iter))
            return bson_iter_int32(&iter);
        if (BSON_ITER_HOLDS_INT64(&iter))
            return (int)bson_iter_int64(&iter);
        if (BSON_ITER_HOLDS_DOUBLE(&iter))
            return (int)bson_iter_double(&iter);
    }
    return 0;
}

static const char *bson_get_utf8(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_UTF8(&iter))
        return bson_iter_utf8(&iter, NULL);
    return "";
}

static bool bson_get_bool(const bson_t *doc, const char *field)
{
    bson_iter_t iter;
    if (bson_iter_init_find(&iter, doc, field) &&
        BSON_ITER_HOLDS_BOOL(&iter))
        return bson_iter_bool(&iter);
    return false;
}

/* bson_has_field is provided by libbson */

/* ────────────────────────────────────────────────────────────────────
 * Stable anomaly ID (SHA-256)
 *
 * Deterministic: same inputs → same ID across scans.
 * ──────────────────────────────────────────────────────────────────── */

void ocs_recon_compute_anomaly_id(ocs_recon_anomaly_type_t type,
        const char *imsi, const char *session_id,
        const char *reservation_id, const char *extra_key,
        char out[65])
{
    ogs_sha256_ctx ctx;
    uint8_t digest[OGS_SHA256_DIGEST_SIZE];
    const char *name = ocs_recon_anomaly_type_name(type);

    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)name, (uint32_t)strlen(name));
    if (imsi)
        ogs_sha256_update(&ctx, (const uint8_t *)imsi, (uint32_t)strlen(imsi));
    if (session_id)
        ogs_sha256_update(&ctx, (const uint8_t *)session_id, (uint32_t)strlen(session_id));
    if (reservation_id)
        ogs_sha256_update(&ctx, (const uint8_t *)reservation_id, (uint32_t)strlen(reservation_id));
    if (extra_key)
        ogs_sha256_update(&ctx, (const uint8_t *)extra_key, (uint32_t)strlen(extra_key));
    ogs_sha256_final(&ctx, digest);

    for (int i = 0; i < OGS_SHA256_DIGEST_SIZE; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
}

/* ────────────────────────────────────────────────────────────────────
 * Anomaly injection helper
 * ──────────────────────────────────────────────────────────────────── */

static void add_anomaly(ocs_recon_subscriber_result_t *result,
        ocs_recon_anomaly_type_t type,
        const char *imsi, const char *session_id,
        const char *reservation_id, const char *extra_key,
        const char *expected, const char *actual,
        const char *explanation, int64_t age_seconds)
{
    /* Always count the anomaly for metrics, even if array is full */
    result->total_anomalies_detected++;

    if (result->anomaly_count >= OCS_RECON_MAX_ANOMALIES) {
        result->anomalies_truncated = true;
        return;
    }

    ocs_recon_anomaly_t *a = &result->anomalies[result->anomaly_count++];
    memset(a, 0, sizeof(*a));

    a->type = type;
    a->severity = ocs_recon_anomaly_type_severity(type);
    a->age_seconds = age_seconds;

    ocs_recon_compute_anomaly_id(type, imsi, session_id, reservation_id,
                       extra_key, a->anomaly_id);

    if (imsi) ogs_cpystrn(a->imsi, imsi, sizeof(a->imsi));
    if (session_id) ogs_cpystrn(a->session_id, session_id, sizeof(a->session_id));
    if (reservation_id) ogs_cpystrn(a->reservation_id, reservation_id, sizeof(a->reservation_id));

    if (expected) ogs_cpystrn(a->expected, expected, sizeof(a->expected));
    if (actual) ogs_cpystrn(a->actual, actual, sizeof(a->actual));
    if (explanation) ogs_cpystrn(a->explanation, explanation, sizeof(a->explanation));

    switch (a->severity) {
    case OCS_RECON_WARNING: result->warning_count++; break;
    case OCS_RECON_ERROR:   result->error_count++;   break;
    case OCS_RECON_CRITICAL: result->critical_count++; break;
    default: break;
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Deterministic anomaly sort
 *
 * Order: severity DESC → type ASC → session_id ASC
 *        → reservation_id ASC → anomaly_id ASC
 * ──────────────────────────────────────────────────────────────────── */

static int anomaly_comparator(const void *a, const void *b)
{
    const ocs_recon_anomaly_t *x = (const ocs_recon_anomaly_t *)a;
    const ocs_recon_anomaly_t *y = (const ocs_recon_anomaly_t *)b;

    /* Severity: higher severity first (DESC) */
    if (x->severity != y->severity)
        return y->severity - x->severity;

    /* Type: ascending by enum value */
    if (x->type != y->type)
        return (int)x->type - (int)y->type;

    /* Session ID: lexicographic ascending */
    int cmp = strcmp(x->session_id, y->session_id);
    if (cmp != 0) return cmp;

    /* Reservation ID: lexicographic ascending */
    cmp = strcmp(x->reservation_id, y->reservation_id);
    if (cmp != 0) return cmp;

    /* Anomaly ID (SHA-256 hex): lexicographic ascending tie-breaker */
    return strcmp(x->anomaly_id, y->anomaly_id);
}

static void sort_anomalies(ocs_recon_subscriber_result_t *result)
{
    if (result->anomaly_count > 1) {
        qsort(result->anomalies, result->anomaly_count,
              sizeof(ocs_recon_anomaly_t), anomaly_comparator);
    }
}

/* ────────────────────────────────────────────────────────────────────
 * ISO time helper
 * ──────────────────────────────────────────────────────────────────── */

static void get_iso_now(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    gmtime_r(&now, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/*
 * Parse ISO 8601 timestamp to time_t.
 * Returns 0 on parse failure.
 */
static time_t parse_iso_time(const char *s)
{
    if (!s || !*s) return 0;
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    if (sscanf(s, "%d-%d-%dT%d:%d:%d",
               &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
               &tm.tm_hour, &tm.tm_min, &tm.tm_sec) >= 3) {
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
        return timegm(&tm);
    }
    return 0;
}

/* ────────────────────────────────────────────────────────────────────
 * In-memory data structures for cross-referencing
 * ──────────────────────────────────────────────────────────────────── */

/* Lightweight session descriptor for in-memory correlation */
typedef struct {
    char session_id[256];
    char imsi[16];
    char apn[100];
    char state[16];
    char cleanup_stage[32];
    char cleanup_token[64];
    char cleanup_decision[64];
    char last_update_at[32];
    char created_at[32];
    char closed_at[32];
    int64_t last_update_epoch;
    bool has_cleanup_token;
    bool is_gy;                 /* true if interface_type is empty or "Gy" */
    bool is_ro_voice;
    bool is_ro_sms;
    bool has_reservation_ref;   /* session references a reservation */
    int64_t used_total;
    int64_t granted_total;
    int cc_request_number;
    /* Ro Voice fields */
    int64_t current_reservation;
    int64_t granted_seconds;
    int64_t used_seconds;
} recon_session_t;

/* Lightweight reservation descriptor */
typedef struct {
    char session_id[256];
    char imsi[16];
    char apn[100];
    char state[16];
    char charging_type[32];
    int64_t reserved_octets;
    int64_t used_octets;
    int64_t granted_octets;
    char grant_cc_request_type[16];
    int grant_cc_request_number;
    bool final_unit;
    /* Ro Voice fields (different BSON field names than Gy) */
    char interface_type[8];
    char cc_request_type[16];
    int cc_request_number;
    int64_t granted;             /* voice seconds granted */
} recon_reservation_t;

/* Lightweight usage record descriptor */
typedef struct {
    char session_id[256];
    char imsi[16];
    char apn[100];
    char charging_type[32];
    char cc_request_type[16];
    int cc_request_number;
    int64_t total_octets;
    int64_t granted_octets;
    int64_t used_seconds;
    int64_t used_events;
    bool charged;
} recon_usage_t;

/* Lifecycle event descriptor */
typedef struct {
    char imsi[16];
    char session_id[256];
    char cleanup_token[64];
    char cleanup_decision[64];
    char event_type[32];
    char action[32];
    int64_t delta;
    bool reservation_updated;
    bool balance_update_performed;
    bool usage_created;
    int64_t released_bytes;
} recon_event_t;

/* Max records per subscriber scan */
#define RECON_MAX_SESSIONS      2048
#define RECON_MAX_RESERVATIONS  4096
#define RECON_MAX_USAGE         4096
#define RECON_MAX_EVENTS        2048

/* ────────────────────────────────────────────────────────────────────
 * Invariant B1 — Balance basic equation
 * total == used + reserved + available
 * ──────────────────────────────────────────────────────────────────── */

static void check_balance_invariant(const char *imsi,
        const bson_t *bal_doc, ocs_recon_subscriber_result_t *result)
{
    int64_t total   = bson_get_int64(bal_doc, "data_total");
    int64_t used    = bson_get_int64(bal_doc, "data_used");
    int64_t reserved = bson_get_int64(bal_doc, "data_reserved");
    int64_t available = bson_get_int64(bal_doc, "data_available");
    int64_t sum = used + reserved + available;

    if (total != sum) {
        char expected_s[64], actual_s[64], expl[256];
        snprintf(expected_s, sizeof(expected_s),
                 "total=%" PRId64, sum);
        snprintf(actual_s, sizeof(actual_s),
                 "total=%" PRId64, total);
        snprintf(expl, sizeof(expl),
                 "data_total(%" PRId64 ") != data_used(%" PRId64
                 ") + data_reserved(%" PRId64 ") + data_available(%" PRId64
                 "), delta=%" PRId64,
                 total, used, reserved, available, total - sum);
        add_anomaly(result, OCS_ANOMALY_BALANCE_ACCOUNTING_MISMATCH,
                    imsi, NULL, NULL, NULL,
                    expected_s, actual_s, expl, 0);
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant B2 — Active reservation sum
 * SUM(active reservations) == balance.data_reserved
 * ──────────────────────────────────────────────────────────────────── */

static void check_reservation_sum(int64_t active_reservation_sum,
        int64_t balance_reserved, const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    if (active_reservation_sum != balance_reserved) {
        char expected_s[64], actual_s[64], expl[256];
        snprintf(expected_s, sizeof(expected_s),
                 "reserved_sum=%" PRId64, balance_reserved);
        snprintf(actual_s, sizeof(actual_s),
                 "reserved_sum=%" PRId64, active_reservation_sum);
        snprintf(expl, sizeof(expl),
                 "active_reservation_sum(%" PRId64
                 ") != balance.data_reserved(%" PRId64
                 "), delta=%" PRId64,
                 active_reservation_sum, balance_reserved,
                 active_reservation_sum - balance_reserved);
        add_anomaly(result, OCS_ANOMALY_BALANCE_RESERVED_MISMATCH,
                    imsi, NULL, NULL, NULL,
                    expected_s, actual_s, expl, 0);
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant B3 — Available value
 * available == total - used - reserved
 * ──────────────────────────────────────────────────────────────────── */

static void check_available_value(const bson_t *bal_doc, const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    int64_t total     = bson_get_int64(bal_doc, "data_total");
    int64_t used      = bson_get_int64(bal_doc, "data_used");
    int64_t reserved  = bson_get_int64(bal_doc, "data_reserved");
    int64_t available = bson_get_int64(bal_doc, "data_available");
    int64_t expected  = total - used - reserved;

    if (available != expected) {
        char expected_s[64], actual_s[64], expl[256];
        snprintf(expected_s, sizeof(expected_s),
                 "available=%" PRId64, expected);
        snprintf(actual_s, sizeof(actual_s),
                 "available=%" PRId64, available);
        snprintf(expl, sizeof(expl),
                 "data_available(%" PRId64
                 ") != data_total(%" PRId64 ") - data_used(%" PRId64
                 ") - data_reserved(%" PRId64 ") = %" PRId64,
                 available, total, used, reserved, expected);
        add_anomaly(result, OCS_ANOMALY_BALANCE_AVAILABLE_MISMATCH,
                    imsi, NULL, NULL, NULL,
                    expected_s, actual_s, expl, 0);
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant R1 — Active reservation must have valid subscriber + session
 * ──────────────────────────────────────────────────────────────────── */

static void check_reservation_linking(
        const recon_reservation_t *resv, int resv_count,
        const recon_session_t *sess, int sess_count,
        const char *imsi, ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < resv_count; i++) {
        if (strcmp(resv[i].state, "active") != 0)
            continue;

        /* Find matching session */
        bool found_session = false;
        for (int j = 0; j < sess_count; j++) {
            if (strcmp(sess[j].session_id, resv[i].session_id) == 0) {
                found_session = true;
                break;
            }
        }

        if (!found_session) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Active reservation for session %s has no matching session",
                     resv[i].session_id);
            add_anomaly(result, OCS_ANOMALY_ACTIVE_RESERVATION_WITHOUT_SESSION,
                        imsi, resv[i].session_id, resv[i].session_id, NULL,
                        "session exists", "session not found", expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant R3 — Reservation state vs session state matrix
 * ──────────────────────────────────────────────────────────────────── */

static void check_reservation_session_state(
        const recon_reservation_t *resv, int resv_count,
        const recon_session_t *sess, int sess_count,
        const char *imsi, ocs_recon_subscriber_result_t *result)
{
    /* Part A: Active reservation + closed/closing session */
    for (int i = 0; i < resv_count; i++) {
        if (strcmp(resv[i].state, "active") != 0)
            continue;

        for (int j = 0; j < sess_count; j++) {
            if (strcmp(sess[j].session_id, resv[i].session_id) != 0)
                continue;

            /* Closed session with active reservation */
            if (strcmp(sess[j].state, "closed") == 0) {
                /* Allow mid-recovery (cleanup_token present,
                 * not yet EVENT_WRITTEN) */
                if (sess[j].has_cleanup_token &&
                    strcmp(sess[j].cleanup_stage, "EVENT_WRITTEN") != 0) {
                    continue;
                }
                char expl[512];
                snprintf(expl, sizeof(expl),
                         "Closed session %s still has active reservation "
                         "(cleanup_stage=%s)",
                         sess[j].session_id, sess[j].cleanup_stage);
                add_anomaly(result,
                            OCS_ANOMALY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION,
                            imsi, sess[j].session_id, resv[i].session_id, NULL,
                            "no active reservation", "active reservation exists",
                            expl, 0);
            }
            break;
        }
    }

    /* Part B removed: historical settled reservations are NORMAL in Gy
     * CCR-U cycle. Only active reservation count matters (checked in
     * Gy-specific invariants below). */
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant S1 — Session state legality
 * ──────────────────────────────────────────────────────────────────── */

static void check_session_states(
        const recon_session_t *sess, int sess_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (strcmp(sess[i].state, "active") == 0 ||
            strcmp(sess[i].state, "closing") == 0 ||
            strcmp(sess[i].state, "closed") == 0)
            continue;

        char expl[512];
        snprintf(expl, sizeof(expl),
                 "Session %s has unknown state '%s'",
                 sess[i].session_id, sess[i].state);
        add_anomaly(result, OCS_ANOMALY_UNKNOWN_SESSION_STATE,
                    sess[i].imsi, sess[i].session_id, NULL, NULL,
                    "active|closing|closed", sess[i].state, expl, 0);
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant S2 — Stuck closing session
 * ──────────────────────────────────────────────────────────────────── */

static void check_stuck_closing(
        const recon_session_t *sess, int sess_count,
        int closing_timeout, time_t now,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (strcmp(sess[i].state, "closing") != 0)
            continue;

        time_t last_update = parse_iso_time(sess[i].last_update_at);
        if (last_update == 0) last_update = parse_iso_time(sess[i].created_at);
        if (last_update == 0) continue;

        int64_t age = (int64_t)(now - last_update);
        if (age > closing_timeout) {
            char expected_s[64], actual_s[64], expl[512];
            snprintf(expected_s, sizeof(expected_s),
                     "age <= %d seconds", closing_timeout);
            snprintf(actual_s, sizeof(actual_s),
                     "age = %" PRId64 " seconds", age);
            snprintf(expl, sizeof(expl),
                     "Closing session %s stuck for %" PRId64
                     "s (timeout=%ds, cleanup_stage=%s)",
                     sess[i].session_id, age, closing_timeout,
                     sess[i].cleanup_stage);
            add_anomaly(result, OCS_ANOMALY_STUCK_CLOSING_SESSION,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        expected_s, actual_s, expl, age);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant S3 — Closed session incomplete lifecycle
 * ──────────────────────────────────────────────────────────────────── */

static void check_closed_lifecycle(
        const recon_session_t *sess, int sess_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (strcmp(sess[i].state, "closed") != 0)
            continue;
        if (!sess[i].has_cleanup_token)
            continue;

        /* Lifecycle-managed closed session must have EVENT_WRITTEN */
        if (strcmp(sess[i].cleanup_stage, "EVENT_WRITTEN") != 0) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Closed session %s has cleanup_token=%s but "
                     "cleanup_stage=%s (expected EVENT_WRITTEN)",
                     sess[i].session_id, sess[i].cleanup_token,
                     sess[i].cleanup_stage);
            add_anomaly(result,
                        OCS_ANOMALY_CLOSED_SESSION_INCOMPLETE_LIFECYCLE,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        "EVENT_WRITTEN", sess[i].cleanup_stage, expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant E1 — Lifecycle event uniqueness (by cleanup_token)
 * ──────────────────────────────────────────────────────────────────── */

static void check_event_uniqueness(
        const recon_event_t *events, int event_count,
        const recon_session_t *sess, int sess_count,
        ocs_recon_subscriber_result_t *result)
{
    /* For each session with a cleanup_token, count matching events */
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].has_cleanup_token)
            continue;
        if (strcmp(sess[i].state, "closed") != 0)
            continue;

        int match_count = 0;
        for (int j = 0; j < event_count; j++) {
            if (events[j].cleanup_token[0] &&
                strcmp(events[j].cleanup_token, sess[i].cleanup_token) == 0)
                match_count++;
        }

        if (match_count == 0) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Closed session %s has cleanup_token=%s but "
                     "no matching lifecycle event found",
                     sess[i].session_id, sess[i].cleanup_token);
            add_anomaly(result, OCS_ANOMALY_MISSING_LIFECYCLE_EVENT,
                        sess[i].imsi, sess[i].session_id, NULL,
                        sess[i].cleanup_token,
                        "1 event", "0 events", expl, 0);
        } else if (match_count > 1) {
            char expected_s[64], actual_s[64], expl[512];
            snprintf(expected_s, sizeof(expected_s), "1 event");
            snprintf(actual_s, sizeof(actual_s), "%d events", match_count);
            snprintf(expl, sizeof(expl),
                     "Closed session %s has cleanup_token=%s with "
                     "%d lifecycle events (expected exactly 1)",
                     sess[i].session_id, sess[i].cleanup_token,
                     match_count);
            add_anomaly(result, OCS_ANOMALY_DUPLICATE_LIFECYCLE_EVENT,
                        sess[i].imsi, sess[i].session_id, NULL,
                        sess[i].cleanup_token,
                        expected_s, actual_s, expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant E2 — Event/session consistency
 * ──────────────────────────────────────────────────────────────────── */

static void check_event_session_consistency(
        const recon_event_t *events, int event_count,
        const recon_session_t *sess, int sess_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < event_count; i++) {
        if (!events[i].cleanup_token[0])
            continue;

        /* Find matching session */
        for (int j = 0; j < sess_count; j++) {
            if (strcmp(sess[j].session_id, events[i].session_id) == 0) {
                /* Check cleanup_token match */
                if (sess[j].has_cleanup_token &&
                    strcmp(sess[j].cleanup_token, events[i].cleanup_token) != 0) {
                    char expl[512];
                    snprintf(expl, sizeof(expl),
                             "Event cleanup_token=%s != session cleanup_token=%s",
                             events[i].cleanup_token, sess[j].cleanup_token);
                    add_anomaly(result,
                                OCS_ANOMALY_LIFECYCLE_EVENT_SESSION_MISMATCH,
                                events[i].imsi, events[i].session_id, NULL,
                                events[i].cleanup_token,
                                sess[j].cleanup_token, events[i].cleanup_token,
                                expl, 0);
                }
                break;
            }
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant E3 — SAFE event accounting
 * ──────────────────────────────────────────────────────────────────── */

static void check_safe_event_accounting(
        const recon_event_t *events, int event_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < event_count; i++) {
        if (strcmp(events[i].cleanup_decision, "SAFE") != 0)
            continue;

        /* SAFE must have: reservation_updated=true,
         * balance_update_performed=true, usage_created=false */
        if (!events[i].reservation_updated ||
            !events[i].balance_update_performed ||
            events[i].usage_created) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "SAFE event for session %s: "
                     "reservation_updated=%s, balance_update_performed=%s, "
                     "usage_created=%s (expected true/true/false)",
                     events[i].session_id,
                     events[i].reservation_updated ? "true" : "false",
                     events[i].balance_update_performed ? "true" : "false",
                     events[i].usage_created ? "true" : "false");
            add_anomaly(result, OCS_ANOMALY_SAFE_EVENT_ACCOUNTING_MISMATCH,
                        events[i].imsi, events[i].session_id, NULL,
                        events[i].cleanup_token,
                        "reserv_updated=true,bal_updated=true,usage=false",
                        "mismatch", expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant E4 — SESSION_ONLY event accounting
 * ──────────────────────────────────────────────────────────────────── */

static void check_session_only_event_accounting(
        const recon_event_t *events, int event_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < event_count; i++) {
        if (strcmp(events[i].cleanup_decision, "SESSION_ONLY") != 0)
            continue;

        /* SESSION_ONLY must NOT modify balance or reservation */
        if (events[i].reservation_updated ||
            events[i].balance_update_performed) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "SESSION_ONLY event for session %s: "
                     "reservation_updated=%s, balance_update_performed=%s "
                     "(expected both false)",
                     events[i].session_id,
                     events[i].reservation_updated ? "true" : "false",
                     events[i].balance_update_performed ? "true" : "false");
            add_anomaly(result,
                        OCS_ANOMALY_SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE,
                        events[i].imsi, events[i].session_id, NULL,
                        events[i].cleanup_token,
                        "reserv_updated=false,bal_updated=false",
                        "unexpected write", expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant E5 — ORPHAN reconcile event accounting
 * ──────────────────────────────────────────────────────────────────── */

static void check_orphan_event_accounting(
        const recon_event_t *events, int event_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < event_count; i++) {
        if (strcmp(events[i].cleanup_decision, "ORPHAN_RECONCILE") != 0)
            continue;

        /* ORPHAN: released_bytes should be 0 (metadata-only),
         * balance should not change */
        if (events[i].released_bytes != 0 ||
            events[i].balance_update_performed) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "ORPHAN_RECONCILE event for session %s: "
                     "released_bytes=%" PRId64 ", balance_update_performed=%s "
                     "(expected 0/false)",
                     events[i].session_id,
                     events[i].released_bytes,
                     events[i].balance_update_performed ? "true" : "false");
            add_anomaly(result,
                        OCS_ANOMALY_ORPHAN_RECONCILE_ACCOUNTING_MISMATCH,
                        events[i].imsi, events[i].session_id, NULL,
                        events[i].cleanup_token,
                        "released=0,bal_updated=false",
                        "mismatch", expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant U1 — Usage idempotency (duplicate detection)
 * ──────────────────────────────────────────────────────────────────── */

static void check_usage_idempotency(
        const recon_usage_t *usage, int usage_count,
        ocs_recon_subscriber_result_t *result)
{
    /* Check for duplicate business keys:
     * (session_id, cc_request_type, cc_request_number) */
    for (int i = 0; i < usage_count; i++) {
        for (int j = i + 1; j < usage_count; j++) {
            if (strcmp(usage[i].session_id, usage[j].session_id) == 0 &&
                strcmp(usage[i].cc_request_type, usage[j].cc_request_type) == 0 &&
                usage[i].cc_request_number == usage[j].cc_request_number) {
                char extra[300], expl[512];
                snprintf(extra, sizeof(extra), "%s:%s:%d",
                         usage[i].session_id, usage[i].cc_request_type,
                         usage[i].cc_request_number);
                snprintf(expl, sizeof(expl),
                         "Duplicate usage: session=%s type=%s number=%d",
                         usage[i].session_id, usage[i].cc_request_type,
                         usage[i].cc_request_number);
                add_anomaly(result, OCS_ANOMALY_DUPLICATE_USAGE_RECORD,
                            usage[i].imsi, usage[i].session_id, NULL, extra,
                            "unique", "duplicate", expl, 0);
                break; /* only report once per pair */
            }
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant U3 — Usage value legality
 * ──────────────────────────────────────────────────────────────────── */

static void check_usage_values(
        const recon_usage_t *usage, int usage_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < usage_count; i++) {
        if (usage[i].total_octets < 0) {
            char actual_s[64], expl[512];
            snprintf(actual_s, sizeof(actual_s),
                     "total_octets=%" PRId64, usage[i].total_octets);
            snprintf(expl, sizeof(expl),
                     "Usage record for session %s has negative total_octets=%" PRId64,
                     usage[i].session_id, usage[i].total_octets);
            add_anomaly(result, OCS_ANOMALY_INVALID_USAGE_VALUE,
                        usage[i].imsi, usage[i].session_id, NULL, NULL,
                        "total_octets >= 0", actual_s, expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant Gy — Gy database-side checks
 * ──────────────────────────────────────────────────────────────────── */

static void check_gy_invariants(
        const recon_session_t *sess, int sess_count,
        const recon_reservation_t *resv, int resv_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].is_gy) continue;

        /* Count active reservations for this session */
        int active_resv_count = 0;
        for (int j = 0; j < resv_count; j++) {
            if (strcmp(resv[j].session_id, sess[i].session_id) == 0 &&
                strcmp(resv[j].state, "active") == 0) {
                active_resv_count++;
            }
        }

        /* Multiple active reservations (should be at most 1) */
        if (strcmp(sess[i].state, "active") == 0 && active_resv_count > 1) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Active Gy session %s has %d active reservations "
                     "(expected at most 1)",
                     sess[i].session_id, active_resv_count);
            add_anomaly(result,
                        OCS_ANOMALY_GY_MULTIPLE_ACTIVE_RESERVATIONS,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        "at most 1 active reservation",
                        "multiple active reservations",
                        expl, 0);
        }

        bool has_active_reservation = (active_resv_count > 0);

        /* Active Gy session without active reservation */
        if (strcmp(sess[i].state, "active") == 0 && !has_active_reservation) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Active Gy session %s has no active reservation "
                     "(age=%" PRId64 "s, last_activity=%s)",
                     sess[i].session_id,
                     (int64_t)time(NULL) - sess[i].last_update_epoch,
                     sess[i].last_update_at);
            add_anomaly(result,
                        OCS_ANOMALY_GY_ACTIVE_SESSION_WITHOUT_RESERVATION,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        "has active reservation", "no active reservation",
                        expl,
                        (int64_t)time(NULL) - sess[i].last_update_epoch);
        }

        /* Closed Gy session with active reservation
         * (Gy-specific complement to CLOSED_SESSION_WITH_ACTIVE_RESERVATION) */
        if (strcmp(sess[i].state, "closed") == 0 && has_active_reservation) {
            /* Allow mid-recovery */
            if (sess[i].has_cleanup_token &&
                strcmp(sess[i].cleanup_stage, "EVENT_WRITTEN") != 0)
                continue;

            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Closed Gy session %s still has active reservation "
                     "(cleanup_stage=%s)",
                     sess[i].session_id, sess[i].cleanup_stage);
            add_anomaly(result,
                        OCS_ANOMALY_GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        "no active reservation", "active reservation exists",
                        expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * CCR-I reconciliation rules (34.3.2)
 *
 * For Gy data sessions only, verify CCR-I semantic integrity:
 *   Rule 1: INITIAL reservation must exist
 *   Rule 2: INITIAL reservation must be unique
 *   Rule 3: INITIAL reservation must have request_number=0
 *   Rule 4: If no CCR-U yet, Session.granted_total == initial grant
 * ──────────────────────────────────────────────────────────────────── */

static void check_ccri_rules(
        const recon_session_t *sess, int sess_count,
        const recon_reservation_t *resv, int resv_count,
        const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        /* Only Gy data sessions */
        if (!sess[i].is_gy) continue;

        /* Skip sessions with no reservations at all — they either
         * predate reservation tracking or never entered CCR flow.
         * CCR-I rules only apply to sessions with reservation data. */
        int session_resv_count = 0;
        for (int j = 0; j < resv_count; j++) {
            if (strcmp(resv[j].session_id, sess[i].session_id) == 0)
                session_resv_count++;
        }
        if (session_resv_count == 0) continue;

        /*
         * Rule 1: Find INITIAL reservation(s) for this session.
         * Match on grant_cc_request_type=INITIAL only —
         * request_number validity is checked separately in Rule 3.
         */
        int initial_count = 0;
        int initial_idx = -1;
        for (int j = 0; j < resv_count; j++) {
            if (strcmp(resv[j].session_id, sess[i].session_id) != 0)
                continue;
            if (strcmp(resv[j].grant_cc_request_type, "INITIAL") == 0) {
                initial_count++;
                if (initial_idx < 0) initial_idx = j;
            }
        }

        if (initial_count == 0) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Gy session %s has no INITIAL reservation "
                     "(cc_request_number=%d, state=%s)",
                     sess[i].session_id,
                     sess[i].cc_request_number,
                     sess[i].state);
            add_anomaly(result,
                        OCS_ANOMALY_GY_CCRI_MISSING_INITIAL_RESERVATION,
                        imsi, sess[i].session_id, NULL, NULL,
                        "INITIAL reservation exists",
                        "no INITIAL reservation",
                        expl, 0);
            continue;  /* no INITIAL to check further */
        }

        /* Rule 2: INITIAL reservation must be unique */
        if (initial_count > 1) {
            char actual_s[64], expl[512];
            snprintf(actual_s, sizeof(actual_s),
                     "initial_count=%d", initial_count);
            snprintf(expl, sizeof(expl),
                     "Gy session %s has %d INITIAL reservations "
                     "(expected exactly 1)",
                     sess[i].session_id, initial_count);
            add_anomaly(result,
                        OCS_ANOMALY_GY_CCRI_DUPLICATE_INITIAL_RESERVATION,
                        imsi, sess[i].session_id, NULL, NULL,
                        "exactly 1 INITIAL reservation",
                        actual_s, expl, 0);
        }

        /* Rule 3: INITIAL reservation must have request_number=0 */
        if (initial_idx >= 0 &&
            resv[initial_idx].grant_cc_request_number != 0) {
            char actual_s[64], expl[512];
            snprintf(actual_s, sizeof(actual_s),
                     "request_number=%d",
                     resv[initial_idx].grant_cc_request_number);
            snprintf(expl, sizeof(expl),
                     "INITIAL reservation for session %s has "
                     "request_number=%d (expected 0)",
                     sess[i].session_id,
                     resv[initial_idx].grant_cc_request_number);
            add_anomaly(result,
                        OCS_ANOMALY_GY_CCRI_INVALID_REQUEST_NUMBER,
                        imsi, sess[i].session_id, NULL, NULL,
                        "INITIAL request_number=0",
                        actual_s, expl, 0);
        }

        /*
         * Rule 4: Initial grant mismatch.
         * Only check when cc_request_number == 0 (no CCR-U yet)
         * AND the INITIAL reservation has request_number == 0.
         * Session.granted_total should equal INITIAL reservation
         * granted_octets.
         */
        if (sess[i].cc_request_number == 0 && initial_idx >= 0 &&
            resv[initial_idx].grant_cc_request_number == 0) {
            int64_t session_granted = sess[i].granted_total;
            int64_t initial_granted = resv[initial_idx].granted_octets;
            if (session_granted != initial_granted) {
                char actual_s[128], expl[512];
                snprintf(actual_s, sizeof(actual_s),
                         "session_granted=%" PRId64
                         " initial_granted=%" PRId64,
                         session_granted, initial_granted);
                snprintf(expl, sizeof(expl),
                         "Session %s cc_request_number=0 but "
                         "granted_total=%" PRId64 " != INITIAL "
                         "granted_octets=%" PRId64,
                         sess[i].session_id,
                         session_granted, initial_granted);
                add_anomaly(result,
                            OCS_ANOMALY_GY_CCRI_INITIAL_GRANT_MISMATCH,
                            imsi, sess[i].session_id, NULL, NULL,
                            "granted_total == initial_granted",
                            actual_s, expl, 0);
            }
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * CCR-U reconciliation rules (34.3.3)
 *
 * For Gy data sessions, verify CCR-U semantic integrity:
 *   U1: Duplicate UPDATE Usage (same session + request_number)
 *   U2: UPDATE Usage with granted_octets>0 must have matching Reservation
 *   U3: Duplicate UPDATE Grant Reservation
 *   U4: Usage.granted_octets == Reservation.granted_octets
 *   U5: UPDATE request_number must be > 0
 *   U6: Session.cc_request_number >= max UPDATE Usage request_number
 * ──────────────────────────────────────────────────────────────────── */

static void check_ccru_rules(
        const recon_session_t *sess, int sess_count,
        const recon_usage_t *usage, int usage_count,
        const recon_reservation_t *resv, int resv_count,
        const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].is_gy) continue;

        /* Skip sessions with no reservations (pre-tracking) */
        int session_resv_count = 0;
        for (int j = 0; j < resv_count; j++) {
            if (strcmp(resv[j].session_id, sess[i].session_id) == 0)
                session_resv_count++;
        }
        if (session_resv_count == 0) continue;

        /*
         * Collect UPDATE Usage records for this session.
         * U1: Check for duplicates.
         * U5: Check for invalid request numbers.
         */
        int update_usage_count = 0;
        int max_update_request = -1;

        for (int u = 0; u < usage_count; u++) {
            if (strcmp(usage[u].session_id, sess[i].session_id) != 0)
                continue;
            if (strcmp(usage[u].cc_request_type, "UPDATE") != 0)
                continue;

            update_usage_count++;

            /* U5: UPDATE request_number must be > 0 */
            if (usage[u].cc_request_number <= 0) {
                char actual_s[64], expl[512];
                snprintf(actual_s, sizeof(actual_s),
                         "request_number=%d", usage[u].cc_request_number);
                snprintf(expl, sizeof(expl),
                         "UPDATE Usage for session %s has "
                         "request_number=%d (expected > 0)",
                         sess[i].session_id, usage[u].cc_request_number);
                add_anomaly(result,
                            OCS_ANOMALY_GY_CCRU_DUPLICATE_USAGE,
                            imsi, sess[i].session_id, NULL, NULL,
                            "request_number > 0", actual_s, expl, 0);
            }

            /* Track max request number */
            if (usage[u].cc_request_number > max_update_request)
                max_update_request = usage[u].cc_request_number;

            /* U1: Check for duplicate UPDATE Usage with same request_number */
            for (int v = u + 1; v < usage_count; v++) {
                if (strcmp(usage[v].session_id, sess[i].session_id) != 0)
                    continue;
                if (strcmp(usage[v].cc_request_type, "UPDATE") != 0)
                    continue;
                if (usage[v].cc_request_number != usage[u].cc_request_number)
                    continue;

                char actual_s[64], expl[512];
                snprintf(actual_s, sizeof(actual_s),
                         "request_number=%d", usage[u].cc_request_number);
                snprintf(expl, sizeof(expl),
                         "Session %s has duplicate UPDATE Usage "
                         "with request_number=%d",
                         sess[i].session_id, usage[u].cc_request_number);
                add_anomaly(result,
                            OCS_ANOMALY_GY_CCRU_DUPLICATE_USAGE,
                            imsi, sess[i].session_id, NULL, NULL,
                            "unique UPDATE Usage per request_number",
                            actual_s, expl, 0);
                break;  /* one duplicate per request_number is enough */
            }
        }

        /*
         * U2, U3, U4: For each UPDATE Usage, check Reservation match.
         * Only for Usage records with granted_octets > 0.
         */
        for (int u = 0; u < usage_count; u++) {
            if (strcmp(usage[u].session_id, sess[i].session_id) != 0)
                continue;
            if (strcmp(usage[u].cc_request_type, "UPDATE") != 0)
                continue;
            /* Skip zero-grant (FUI/terminate — no new reservation expected) */
            if (usage[u].granted_octets <= 0) continue;

            int req_num = usage[u].cc_request_number;

            /* Find matching UPDATE Reservation(s) */
            int match_count = 0;
            int match_idx = -1;
            for (int r = 0; r < resv_count; r++) {
                if (strcmp(resv[r].session_id, sess[i].session_id) != 0)
                    continue;
                if (strcmp(resv[r].grant_cc_request_type, "UPDATE") != 0)
                    continue;
                if (resv[r].grant_cc_request_number != req_num)
                    continue;
                match_count++;
                if (match_idx < 0) match_idx = r;
            }

            /* U2: Missing grant reservation */
            if (match_count == 0) {
                char actual_s[64], expl[512];
                snprintf(actual_s, sizeof(actual_s),
                         "request_number=%d granted=%" PRId64,
                         req_num, usage[u].granted_octets);
                snprintf(expl, sizeof(expl),
                         "UPDATE Usage #%d for session %s has "
                         "granted_octets=%" PRId64 " but no matching "
                         "UPDATE Reservation exists",
                         req_num, sess[i].session_id,
                         usage[u].granted_octets);
                add_anomaly(result,
                            OCS_ANOMALY_GY_CCRU_MISSING_GRANT_RESERVATION,
                            imsi, sess[i].session_id, NULL, NULL,
                            "UPDATE Reservation exists for grant",
                            actual_s, expl, 0);
                continue;
            }

            /* U3: Duplicate grant reservation */
            if (match_count > 1) {
                char actual_s[64], expl[512];
                snprintf(actual_s, sizeof(actual_s),
                         "count=%d request_number=%d",
                         match_count, req_num);
                snprintf(expl, sizeof(expl),
                         "Session %s has %d UPDATE Reservations "
                         "with request_number=%d (expected 1)",
                         sess[i].session_id, match_count, req_num);
                add_anomaly(result,
                            OCS_ANOMALY_GY_CCRU_DUPLICATE_GRANT_RESERVATION,
                            imsi, sess[i].session_id, NULL, NULL,
                            "exactly 1 UPDATE Reservation per grant",
                            actual_s, expl, 0);
            }

            /* U4: Grant mismatch */
            if (match_idx >= 0 &&
                usage[u].granted_octets != resv[match_idx].granted_octets) {
                char actual_s[128], expl[512];
                snprintf(actual_s, sizeof(actual_s),
                         "usage_granted=%" PRId64 " resv_granted=%" PRId64,
                         usage[u].granted_octets,
                         resv[match_idx].granted_octets);
                snprintf(expl, sizeof(expl),
                         "UPDATE #%d for session %s: Usage "
                         "granted_octets=%" PRId64 " != Reservation "
                         "granted_octets=%" PRId64,
                         req_num, sess[i].session_id,
                         usage[u].granted_octets,
                         resv[match_idx].granted_octets);
                add_anomaly(result,
                            OCS_ANOMALY_GY_CCRU_GRANT_MISMATCH,
                            imsi, sess[i].session_id, NULL, NULL,
                            "Usage.granted == Reservation.granted",
                            actual_s, expl, 0);
            }
        }

        /*
         * U6: Session.cc_request_number >= max UPDATE Usage request_number.
         * Only check active sessions with UPDATE usage.
         */
        if (strcmp(sess[i].state, "active") == 0 &&
            max_update_request >= 0 &&
            sess[i].cc_request_number < max_update_request) {
            char actual_s[64], expl[512];
            snprintf(actual_s, sizeof(actual_s),
                     "session_cc_req=%d max_update_req=%d",
                     sess[i].cc_request_number, max_update_request);
            snprintf(expl, sizeof(expl),
                     "Active session %s cc_request_number=%d is behind "
                     "max UPDATE Usage request_number=%d",
                     sess[i].session_id,
                     sess[i].cc_request_number, max_update_request);
            add_anomaly(result,
                        OCS_ANOMALY_GY_CCRU_SESSION_REQUEST_BEHIND,
                        imsi, sess[i].session_id, NULL, NULL,
                        "cc_request_number >= max_update_request",
                        actual_s, expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * CCR-T reconciliation rules (34.3.4)
 *
 * For Gy data sessions that have TERMINATION usage, verify:
 *   T1: Session with TERMINATION Usage must be state=closed
 *   T2: Closed session must have no active reservations
 *   T3: Closed session must have closed_at set
 *   T4: TERMINATION Usage must have granted_octets=0
 *   T5: No duplicate TERMINATION Usage for same session
 *
 * Note: Missing TERMINATION for closed sessions is NOT checked —
 * Lifecycle can also close sessions without CCR-T.
 * ──────────────────────────────────────────────────────────────────── */

static void check_ccrt_rules(
        const recon_session_t *sess, int sess_count,
        const recon_usage_t *usage, int usage_count,
        const recon_reservation_t *resv, int resv_count,
        const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].is_gy) continue;

        /*
         * Find TERMINATION Usage records for this session.
         * T5: Check for duplicates.
         * T4: Check granted_octets=0.
         */
        int term_count = 0;
        for (int u = 0; u < usage_count; u++) {
            if (strcmp(usage[u].session_id, sess[i].session_id) != 0)
                continue;
            if (strcmp(usage[u].cc_request_type, "TERMINATION") != 0)
                continue;

            term_count++;

            /* T4: TERMINATION Usage must have granted_octets=0 */
            if (usage[u].granted_octets != 0) {
                char actual_s[64], expl[512];
                snprintf(actual_s, sizeof(actual_s),
                         "granted_octets=%" PRId64,
                         usage[u].granted_octets);
                snprintf(expl, sizeof(expl),
                         "TERMINATION Usage for session %s has "
                         "granted_octets=%" PRId64 " (expected 0)",
                         sess[i].session_id, usage[u].granted_octets);
                add_anomaly(result,
                            OCS_ANOMALY_GY_CCRT_NONZERO_TERMINATION_GRANT,
                            imsi, sess[i].session_id, NULL, NULL,
                            "granted_octets=0", actual_s, expl, 0);
            }

            /* T5: Duplicate TERMINATION Usage */
            for (int v = u + 1; v < usage_count; v++) {
                if (strcmp(usage[v].session_id, sess[i].session_id) != 0)
                    continue;
                if (strcmp(usage[v].cc_request_type, "TERMINATION") != 0)
                    continue;

                char actual_s[64], expl[512];
                snprintf(actual_s, sizeof(actual_s),
                         "term_count=%d", term_count + 1);
                snprintf(expl, sizeof(expl),
                         "Session %s has duplicate TERMINATION Usage "
                         "records", sess[i].session_id);
                add_anomaly(result,
                            OCS_ANOMALY_GY_CCRT_DUPLICATE_TERMINATION_USAGE,
                            imsi, sess[i].session_id, NULL, NULL,
                            "exactly 1 TERMINATION Usage",
                            actual_s, expl, 0);
                break;
            }
        }

        /* Skip T1-T3 if no TERMINATION Usage (session may be closed
         * by Lifecycle, not CCR-T) */
        if (term_count == 0) continue;

        /*
         * T1: Session with TERMINATION Usage must be state=closed.
         * If session is still active after TERMINATION, the close
         * operation failed.
         */
        if (strcmp(sess[i].state, "closed") != 0) {
            char actual_s[64], expl[512];
            snprintf(actual_s, sizeof(actual_s),
                     "state=%s", sess[i].state);
            snprintf(expl, sizeof(expl),
                     "Session %s has TERMINATION Usage but "
                     "state=%s (expected closed)",
                     sess[i].session_id, sess[i].state);
            add_anomaly(result,
                        OCS_ANOMALY_GY_CCRT_SESSION_NOT_CLOSED,
                        imsi, sess[i].session_id, NULL, NULL,
                        "state=closed", actual_s, expl, 0);
        }

        /*
         * T2: Closed session must have no active reservations.
         * If reservations remain active after close, cleanup failed.
         */
        if (strcmp(sess[i].state, "closed") == 0) {
            for (int r = 0; r < resv_count; r++) {
                if (strcmp(resv[r].session_id, sess[i].session_id) != 0)
                    continue;
                if (strcmp(resv[r].state, "active") == 0) {
                    char actual_s[128], expl[512];
                    snprintf(actual_s, sizeof(actual_s),
                             "resv_state=active apn=%s",
                             resv[r].apn);
                    snprintf(expl, sizeof(expl),
                             "Closed session %s has active "
                             "reservation (apn=%s)",
                             sess[i].session_id, resv[r].apn);
                    add_anomaly(result,
                                OCS_ANOMALY_GY_CCRT_ACTIVE_RESERVATION_REMAINS,
                                imsi, sess[i].session_id, NULL, NULL,
                                "no active reservations",
                                actual_s, expl, 0);
                    break;
                }
            }
        }

        /*
         * T3: Closed session must have closed_at set.
         * If closed_at is empty, the close timestamp was lost.
         */
        if (strcmp(sess[i].state, "closed") == 0 &&
            sess[i].closed_at[0] == '\0') {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Closed session %s has no closed_at timestamp",
                     sess[i].session_id);
            add_anomaly(result,
                        OCS_ANOMALY_GY_CCRT_CLOSED_AT_MISSING,
                        imsi, sess[i].session_id, NULL, NULL,
                        "closed_at is set",
                        "closed_at is empty", expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant Ro Voice — basic integrity
 * ──────────────────────────────────────────────────────────────────── */

static void check_ro_voice_invariants(
        const recon_usage_t *usage, int usage_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < usage_count; i++) {
        if (strcmp(usage[i].charging_type, "voice") != 0)
            continue;

        if (usage[i].used_seconds < 0) {
            char actual_s[64], expl[512];
            snprintf(actual_s, sizeof(actual_s),
                     "used_seconds=%" PRId64, usage[i].used_seconds);
            snprintf(expl, sizeof(expl),
                     "Voice usage for session %s has negative used_seconds=%" PRId64,
                     usage[i].session_id, usage[i].used_seconds);
            add_anomaly(result, OCS_ANOMALY_RO_VOICE_NEGATIVE_USAGE,
                        usage[i].imsi, usage[i].session_id, NULL, NULL,
                        "used_seconds >= 0", actual_s, expl, 0);
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Ro Voice Reconciliation Rules (RV1-RV9)
 * ──────────────────────────────────────────────────────────────────── */

/*
 * RV1: Voice reserved aggregate mismatch.
 * Balance.voice_reserved != SUM(current_reservation of active Ro Voice Sessions)
 */
static void check_rv1_reserved_aggregate(
        const recon_session_t *sess, int sess_count,
        int64_t balance_voice_reserved,
        const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    int64_t active_sum = 0;
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].is_ro_voice) continue;
        if (strcmp(sess[i].state, "active") != 0) continue;
        active_sum += sess[i].current_reservation;
    }
    if (balance_voice_reserved != active_sum) {
        char expected_s[64], actual_s[64], expl[512];
        snprintf(expected_s, sizeof(expected_s),
                 "voice_reserved=%" PRId64, active_sum);
        snprintf(actual_s, sizeof(actual_s),
                 "voice_reserved=%" PRId64, balance_voice_reserved);
        snprintf(expl, sizeof(expl),
                 "Balance.voice_reserved(%" PRId64 ") != "
                 "SUM(active Ro Voice session.current_reservation)(%" PRId64 ") "
                 "difference=%" PRId64,
                 balance_voice_reserved, active_sum,
                 balance_voice_reserved - active_sum);
        add_anomaly(result,
                    OCS_ANOMALY_RO_VOICE_RESERVED_AGGREGATE_MISMATCH,
                    imsi, NULL, NULL, NULL,
                    expected_s, actual_s, expl, 0);
    }
}

/*
 * RV2: Voice balance used vs Usage.
 * Balance.voice_used != SUM(used_seconds of UPDATE+TERMINATION Ro Voice Usage)
 */
static void check_rv2_balance_usage(
        const recon_usage_t *usage, int usage_count,
        int64_t balance_voice_used,
        const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    int64_t usage_sum = 0;
    for (int i = 0; i < usage_count; i++) {
        if (strcmp(usage[i].charging_type, "voice_time") != 0) continue;
        if (strcmp(usage[i].cc_request_type, "UPDATE") != 0 &&
            strcmp(usage[i].cc_request_type, "TERMINATION") != 0)
            continue;
        usage_sum += usage[i].used_seconds;
    }
    if (balance_voice_used != usage_sum) {
        char expected_s[64], actual_s[64], expl[512];
        snprintf(expected_s, sizeof(expected_s),
                 "voice_used=%" PRId64, usage_sum);
        snprintf(actual_s, sizeof(actual_s),
                 "voice_used=%" PRId64, balance_voice_used);
        snprintf(expl, sizeof(expl),
                 "Balance.voice_used(%" PRId64 ") != "
                 "SUM(Ro Voice UPDATE+TERM usage.used_seconds)(%" PRId64 ") "
                 "difference=%" PRId64,
                 balance_voice_used, usage_sum,
                 balance_voice_used - usage_sum);
        add_anomaly(result,
                    OCS_ANOMALY_RO_VOICE_BALANCE_USAGE_MISMATCH,
                    imsi, NULL, NULL, NULL,
                    expected_s, actual_s, expl, 0);
    }
}

/*
 * RV3: Session used vs Usage.
 * Per Ro Voice Session: Session.used_seconds vs SUM(UPDATE+TERM Usage.used_seconds)
 */
static void check_rv3_session_usage(
        const recon_session_t *sess, int sess_count,
        const recon_usage_t *usage, int usage_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].is_ro_voice) continue;

        int64_t usage_sum = 0;
        for (int j = 0; j < usage_count; j++) {
            if (strcmp(usage[j].session_id, sess[i].session_id) != 0)
                continue;
            if (strcmp(usage[j].charging_type, "voice_time") != 0) continue;
            if (strcmp(usage[j].cc_request_type, "UPDATE") != 0 &&
                strcmp(usage[j].cc_request_type, "TERMINATION") != 0)
                continue;
            usage_sum += usage[j].used_seconds;
        }
        if (sess[i].used_seconds != usage_sum) {
            char expected_s[64], actual_s[64], expl[512];
            snprintf(expected_s, sizeof(expected_s),
                     "usage_sum=%" PRId64, usage_sum);
            snprintf(actual_s, sizeof(actual_s),
                     "session.used_seconds=%" PRId64, sess[i].used_seconds);
            snprintf(expl, sizeof(expl),
                     "Session.used_seconds(%" PRId64 ") != "
                     "SUM(UPDATE+TERM usage.used_seconds)(%" PRId64 ") "
                     "for session %s",
                     sess[i].used_seconds, usage_sum,
                     sess[i].session_id);
            add_anomaly(result,
                        OCS_ANOMALY_RO_VOICE_SESSION_USAGE_MISMATCH,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        expected_s, actual_s, expl, 0);
        }
    }
}

/*
 * RV4: INITIAL Reservation without Session.
 * Ro Voice INITIAL Reservation exists but matching Session missing.
 */
static void check_rv4_reservation_without_session(
        const recon_reservation_t *resv, int resv_count,
        const recon_session_t *sess, int sess_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < resv_count; i++) {
        if (strcmp(resv[i].interface_type, "ro") != 0) continue;
        if (strcmp(resv[i].cc_request_type, "INITIAL") != 0) continue;

        bool session_found = false;
        for (int j = 0; j < sess_count; j++) {
            if (strcmp(sess[j].session_id, resv[i].session_id) == 0) {
                session_found = true;
                break;
            }
        }
        if (!session_found) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Ro Voice INITIAL Reservation exists for session %s "
                     "but no matching Session found (I-CRASH2 residue)",
                     resv[i].session_id);
            add_anomaly(result,
                        OCS_ANOMALY_RO_VOICE_RESERVATION_WITHOUT_SESSION,
                        resv[i].imsi, resv[i].session_id, NULL, NULL,
                        "session exists", "session missing", expl, 0);
        }
    }
}

/*
 * RV5: Session without INITIAL Reservation.
 * Ro Voice Session exists but no matching INITIAL Reservation.
 */
static void check_rv5_session_without_reservation(
        const recon_session_t *sess, int sess_count,
        const recon_reservation_t *resv, int resv_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].is_ro_voice) continue;

        bool resv_found = false;
        for (int j = 0; j < resv_count; j++) {
            if (strcmp(resv[j].session_id, sess[i].session_id) != 0)
                continue;
            if (strcmp(resv[j].cc_request_type, "INITIAL") != 0) continue;
            resv_found = true;
            break;
        }
        if (!resv_found) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Ro Voice Session %s exists but no matching "
                     "INITIAL Reservation found",
                     sess[i].session_id);
            add_anomaly(result,
                        OCS_ANOMALY_RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        "reservation exists", "reservation missing", expl, 0);
        }
    }
}

/*
 * RV7: Active Session + TERMINATION Usage.
 * Ro Voice Session state=active but TERMINATION Usage exists (T5 residue).
 */
static void check_rv7_term_usage_active_session(
        const recon_session_t *sess, int sess_count,
        const recon_usage_t *usage, int usage_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].is_ro_voice) continue;
        if (strcmp(sess[i].state, "active") != 0) continue;

        for (int j = 0; j < usage_count; j++) {
            if (strcmp(usage[j].session_id, sess[i].session_id) != 0)
                continue;
            if (strcmp(usage[j].cc_request_type, "TERMINATION") != 0)
                continue;

            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Ro Voice Session %s is active but TERMINATION Usage "
                     "exists (T5/interrupted termination residue)",
                     sess[i].session_id);
            add_anomaly(result,
                        OCS_ANOMALY_RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        "session closed or no TERM usage",
                        "active session + TERM usage", expl, 0);
            break;
        }
    }
}

/*
 * RV8: Closed Session missing TERMINATION Usage.
 * Ro Voice Session state=closed but no TERMINATION Usage.
 */
static void check_rv8_closed_missing_term(
        const recon_session_t *sess, int sess_count,
        const recon_usage_t *usage, int usage_count,
        ocs_recon_subscriber_result_t *result)
{
    for (int i = 0; i < sess_count; i++) {
        if (!sess[i].is_ro_voice) continue;
        if (strcmp(sess[i].state, "closed") != 0) continue;

        bool has_term = false;
        for (int j = 0; j < usage_count; j++) {
            if (strcmp(usage[j].session_id, sess[i].session_id) != 0)
                continue;
            if (strcmp(usage[j].cc_request_type, "TERMINATION") != 0)
                continue;
            has_term = true;
            break;
        }
        if (!has_term) {
            char expl[512];
            snprintf(expl, sizeof(expl),
                     "Ro Voice Session %s is closed but no TERMINATION "
                     "Usage found (T4/historical incomplete terminal state)",
                     sess[i].session_id);
            add_anomaly(result,
                        OCS_ANOMALY_RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE,
                        sess[i].imsi, sess[i].session_id, NULL, NULL,
                        "TERMINATION usage exists",
                        "no TERMINATION usage", expl, 0);
        }
    }
}

/*
 * Balance invariant: voice_used + voice_reserved + voice_available = voice_total
 * and all values >= 0.
 */
static void check_rv_balance_invariant(
        int64_t voice_total, int64_t voice_used,
        int64_t voice_reserved, int64_t voice_available,
        const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    if (voice_total == 0 && voice_used == 0 &&
        voice_reserved == 0 && voice_available == 0)
        return; /* No voice balance configured */

    if (voice_used < 0 || voice_reserved < 0 || voice_available < 0) {
        char actual_s[128], expl[512];
        snprintf(actual_s, sizeof(actual_s),
                 "used=%" PRId64 " reserved=%" PRId64 " available=%" PRId64,
                 voice_used, voice_reserved, voice_available);
        snprintf(expl, sizeof(expl),
                 "Voice balance has negative values for imsi=%s", imsi);
        add_anomaly(result,
                    OCS_ANOMALY_RO_VOICE_BALANCE_INVARIANT_VIOLATION,
                    imsi, NULL, NULL, NULL,
                    "all values >= 0", actual_s, expl, 0);
        return;
    }

    int64_t sum = voice_used + voice_reserved + voice_available;
    if (sum != voice_total) {
        char expected_s[64], actual_s[128], expl[512];
        snprintf(expected_s, sizeof(expected_s),
                 "voice_total=%" PRId64, voice_total);
        snprintf(actual_s, sizeof(actual_s),
                 "used+reserved+available=%" PRId64
                 " (%" PRId64 "+%" PRId64 "+%" PRId64 ")",
                 sum, voice_used, voice_reserved, voice_available);
        snprintf(expl, sizeof(expl),
                 "Voice balance arithmetic violation for imsi=%s: "
                 "voice_used(%" PRId64 ")+voice_reserved(%" PRId64 ")+"
                 "voice_available(%" PRId64 ")=%" PRId64
                 " != voice_total(%" PRId64 ")",
                 imsi, voice_used, voice_reserved, voice_available,
                 sum, voice_total);
        add_anomaly(result,
                    OCS_ANOMALY_RO_VOICE_BALANCE_INVARIANT_VIOLATION,
                    imsi, NULL, NULL, NULL,
                    expected_s, actual_s, expl, 0);
    }
}

/* ────────────────────────────────────────────────────────────────────
 * SR1: SMS Balance / Usage mismatch
 * Balance.sms_used != SUM(used_events of committed SMS EVENT usage)
 * ──────────────────────────────────────────────────────────────────── */

static void check_sr1_sms_balance_usage(
        const recon_usage_t *usage, int usage_count,
        int64_t balance_sms_used,
        const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    int64_t usage_event_sum = 0;
    int usage_record_count = 0;

    for (int i = 0; i < usage_count; i++) {
        if (strcmp(usage[i].charging_type, "sms_event") != 0) continue;
        if (strcmp(usage[i].cc_request_type, "EVENT") != 0) continue;
        usage_event_sum += usage[i].used_events;
        usage_record_count++;
    }

    if (balance_sms_used != usage_event_sum) {
        char expected_s[64], actual_s[64], expl[512];
        snprintf(expected_s, sizeof(expected_s),
                 "sms_used=%" PRId64, usage_event_sum);
        snprintf(actual_s, sizeof(actual_s),
                 "sms_used=%" PRId64, balance_sms_used);
        snprintf(expl, sizeof(expl),
                 "Balance.sms_used(%" PRId64 ") != "
                 "SUM(SMS EVENT usage.used_events)(%" PRId64 ") "
                 "difference=%" PRId64 " usage_records=%d",
                 balance_sms_used, usage_event_sum,
                 balance_sms_used - usage_event_sum,
                 usage_record_count);
        add_anomaly(result,
                    OCS_ANOMALY_RO_SMS_BALANCE_USAGE_MISMATCH,
                    imsi, NULL, NULL, NULL,
                    expected_s, actual_s, expl, 0);
    }
}

/*
 * SR2: SMS balance arithmetic invariant
 * sms_used >= 0, sms_available >= 0
 * sms_used + sms_available = sms_total
 */
static void check_sr2_sms_balance_invariant(
        int64_t sms_total, int64_t sms_used, int64_t sms_available,
        const char *imsi,
        ocs_recon_subscriber_result_t *result)
{
    if (sms_total == 0 && sms_used == 0 && sms_available == 0)
        return; /* No SMS balance configured */

    if (sms_used < 0 || sms_available < 0) {
        char actual_s[128], expl[512];
        snprintf(actual_s, sizeof(actual_s),
                 "sms_used=%" PRId64 " sms_available=%" PRId64,
                 sms_used, sms_available);
        snprintf(expl, sizeof(expl),
                 "SMS balance has negative values for imsi=%s", imsi);
        add_anomaly(result,
                    OCS_ANOMALY_RO_SMS_BALANCE_INVARIANT_VIOLATION,
                    imsi, NULL, NULL, NULL,
                    "all values >= 0", actual_s, expl, 0);
        return;
    }

    int64_t sum = sms_used + sms_available;
    if (sum != sms_total) {
        char expected_s[64], actual_s[128], expl[512];
        snprintf(expected_s, sizeof(expected_s),
                 "sms_total=%" PRId64, sms_total);
        snprintf(actual_s, sizeof(actual_s),
                 "sms_used+sms_available=%" PRId64
                 " (%" PRId64 "+%" PRId64 ")",
                 sum, sms_used, sms_available);
        snprintf(expl, sizeof(expl),
                 "SMS balance arithmetic violation for imsi=%s: "
                 "sms_used(%" PRId64 ")+sms_available(%" PRId64 ")=%" PRId64
                 " != sms_total(%" PRId64 ")",
                 imsi, sms_used, sms_available, sum, sms_total);
        add_anomaly(result,
                    OCS_ANOMALY_RO_SMS_BALANCE_INVARIANT_VIOLATION,
                    imsi, NULL, NULL, NULL,
                    expected_s, actual_s, expl, 0);
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Invariant Ro SMS — basic integrity
 * ──────────────────────────────────────────────────────────────────── */

static void check_ro_sms_invariants(
        const recon_usage_t *usage, int usage_count,
        const recon_event_t *events, int event_count,
        const char *imsi, ocs_recon_subscriber_result_t *result)
{
    /* Check SMS event idempotency — duplicate SMS charge events */
    for (int i = 0; i < event_count; i++) {
        if (strcmp(events[i].event_type, "sms_charge") != 0 &&
            strcmp(events[i].action, "sms_charge") != 0)
            continue;

        for (int j = i + 1; j < event_count; j++) {
            if (strcmp(events[j].event_type, "sms_charge") != 0 &&
                strcmp(events[j].action, "sms_charge") != 0)
                continue;

            if (strcmp(events[i].session_id, events[j].session_id) == 0) {
                char extra[300], expl[512];
                snprintf(extra, sizeof(extra), "sms:%s", events[i].session_id);
                snprintf(expl, sizeof(expl),
                         "Duplicate SMS charge event for session %s",
                         events[i].session_id);
                add_anomaly(result, OCS_ANOMALY_DUPLICATE_SMS_CHARGE_EVENT,
                            imsi, events[i].session_id, NULL, extra,
                            "unique", "duplicate", expl, 0);
                break;
            }
        }
    }
}

/* ────────────────────────────────────────────────────────────────────
 * Main reconciliation — single subscriber
 * ──────────────────────────────────────────────────────────────────── */

int ocs_reconcile_subscriber(const char *imsi,
        ocs_recon_subscriber_result_t *result, const char *test_db)
{
    ocs_context_t *ctx = ocs_self();
    bson_t *query = NULL;
    bson_t *opts = NULL;
    mongoc_cursor_t *cursor = NULL;
    const bson_t *doc = NULL;
    struct timespec ts_start, ts_end;
    bool use_test_db = (test_db && test_db[0]);

/* Helper: pick test or production collection */
#define RECON_COLL(prod_getter, test_coll) \
    (use_test_db ? (const void *)(test_coll) : (prod_getter)())

    /* Test DB collections (created on demand, destroyed at end) */
    mongoc_collection_t *test_subscriber_coll = NULL;
    mongoc_collection_t *test_balance_coll = NULL;
    mongoc_collection_t *test_session_coll = NULL;
    mongoc_collection_t *test_reservation_coll = NULL;
    mongoc_collection_t *test_usage_coll = NULL;
    mongoc_collection_t *test_event_coll = NULL;

    if (!result) return OGS_ERROR;
    memset(result, 0, sizeof(*result));
    if (imsi) ogs_cpystrn(result->imsi, imsi, sizeof(result->imsi));

    clock_gettime(CLOCK_MONOTONIC, &ts_start);

    if (use_test_db) {
        mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
        test_subscriber_coll = mongoc_client_get_collection(
                client, test_db, "ocs_subscribers");
        test_balance_coll = mongoc_client_get_collection(
                client, test_db, "ocs_balances");
        test_session_coll = mongoc_client_get_collection(
                client, test_db, "ocs_sessions");
        test_reservation_coll = mongoc_client_get_collection(
                client, test_db, "ocs_reservations");
        test_usage_coll = mongoc_client_get_collection(
                client, test_db, "ocs_usage_records");
        test_event_coll = mongoc_client_get_collection(
                client, test_db, "ocs_events");
    }

    /* ── Step 1: Read balance ──────────────────────────────────────── */
    int64_t balance_data_reserved = 0;
    int64_t balance_voice_total = 0;
    int64_t balance_voice_used = 0;
    int64_t balance_voice_reserved = 0;
    int64_t balance_voice_available = 0;
    int64_t balance_sms_total = 0;
    int64_t balance_sms_used = 0;
    int64_t balance_sms_available = 0;
    bool has_balance = false;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    ogs_thread_mutex_lock(&ctx->db_lock);

    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)RECON_COLL(ocs_db_get_balance_coll, test_balance_coll), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc)) {
        result->balance_count++;
        has_balance = true;
        balance_data_reserved = bson_get_int64(doc, "data_reserved");
        balance_voice_total = bson_get_int64(doc, "voice_total");
        balance_voice_used = bson_get_int64(doc, "voice_used");
        balance_voice_reserved = bson_get_int64(doc, "voice_reserved");
        balance_voice_available = bson_get_int64(doc, "voice_available");
        balance_sms_total = bson_get_int64(doc, "sms_total");
        balance_sms_used = bson_get_int64(doc, "sms_used");
        balance_sms_available = bson_get_int64(doc, "sms_available");

        /* B1: Balance accounting */
        check_balance_invariant(imsi, doc, result);
        /* B3: Available value */
        check_available_value(doc, imsi, result);
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);

    /* ── Step 2: Read sessions ─────────────────────────────────────── */
    recon_session_t *sessions = ogs_calloc(RECON_MAX_SESSIONS, sizeof(recon_session_t));
    int sess_count = 0;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)RECON_COLL(ocs_db_get_session_coll, test_session_coll), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc) &&
           sess_count < RECON_MAX_SESSIONS) {
        recon_session_t *s = &sessions[sess_count++];
        memset(s, 0, sizeof(*s));

        ogs_cpystrn(s->session_id, bson_get_utf8(doc, "session_id"),
                    sizeof(s->session_id));
        ogs_cpystrn(s->imsi, bson_get_utf8(doc, "imsi"), sizeof(s->imsi));
        ogs_cpystrn(s->apn, bson_get_utf8(doc, "apn"), sizeof(s->apn));
        ogs_cpystrn(s->state, bson_get_utf8(doc, "state"), sizeof(s->state));
        ogs_cpystrn(s->cleanup_stage, bson_get_utf8(doc, "cleanup_stage"),
                    sizeof(s->cleanup_stage));
        ogs_cpystrn(s->cleanup_token, bson_get_utf8(doc, "cleanup_token"),
                    sizeof(s->cleanup_token));
        ogs_cpystrn(s->cleanup_decision, bson_get_utf8(doc, "cleanup_decision"),
                    sizeof(s->cleanup_decision));
        ogs_cpystrn(s->last_update_at, bson_get_utf8(doc, "last_update_at"),
                    sizeof(s->last_update_at));
        ogs_cpystrn(s->created_at, bson_get_utf8(doc, "started_at"),
                    sizeof(s->created_at));
        ogs_cpystrn(s->closed_at, bson_get_utf8(doc, "closed_at"),
                    sizeof(s->closed_at));

        s->has_cleanup_token = (s->cleanup_token[0] != '\0');
        s->used_total = bson_get_int64(doc, "used_total");
        s->granted_total = bson_get_int64(doc, "granted_total");
        s->cc_request_number = bson_get_int32(doc, "cc_request_number");
        s->last_update_epoch = (int64_t)parse_iso_time(s->last_update_at);
        /* Ro Voice fields */
        s->current_reservation = bson_get_int64(doc, "current_reservation");
        s->granted_seconds = bson_get_int64(doc, "granted_seconds");
        s->used_seconds = bson_get_int64(doc, "used_seconds");

        /* Determine charging interface */
        const char *iface = bson_get_utf8(doc, "interface_type");
        s->is_gy = (!iface[0] || strcmp(iface, "Gy") == 0);
        s->is_ro_voice = (strcmp(iface, "Ro") == 0 &&
                          strstr(bson_get_utf8(doc, "service_context_id"),
                                 "voice") != NULL);
        s->is_ro_sms = (strcmp(iface, "Ro") == 0 &&
                        strstr(bson_get_utf8(doc, "service_context_id"),
                               "sms") != NULL);

        result->session_count++;
        if (strcmp(s->state, "active") == 0) result->active_session_count++;
        if (strcmp(s->state, "closing") == 0) result->closing_session_count++;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);

    /* ── Step 3: Read reservations ─────────────────────────────────── */
    recon_reservation_t *reservations = ogs_calloc(RECON_MAX_RESERVATIONS, sizeof(recon_reservation_t));
    int resv_count = 0;
    int64_t active_reservation_sum = 0;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)RECON_COLL(ocs_db_get_reservation_coll, test_reservation_coll), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc) &&
           resv_count < RECON_MAX_RESERVATIONS) {
        recon_reservation_t *r = &reservations[resv_count++];
        memset(r, 0, sizeof(*r));

        ogs_cpystrn(r->session_id, bson_get_utf8(doc, "session_id"),
                    sizeof(r->session_id));
        ogs_cpystrn(r->imsi, bson_get_utf8(doc, "imsi"), sizeof(r->imsi));
        ogs_cpystrn(r->apn, bson_get_utf8(doc, "apn"), sizeof(r->apn));
        ogs_cpystrn(r->state, bson_get_utf8(doc, "state"), sizeof(r->state));
        ogs_cpystrn(r->charging_type, bson_get_utf8(doc, "charging_type"),
                    sizeof(r->charging_type));
        r->reserved_octets = bson_get_int64(doc, "reserved_octets");
        r->used_octets = bson_get_int64(doc, "used_octets");
        r->granted_octets = bson_get_int64(doc, "granted_octets");
        ogs_cpystrn(r->grant_cc_request_type,
                    bson_get_utf8(doc, "grant_cc_request_type"),
                    sizeof(r->grant_cc_request_type));
        r->grant_cc_request_number =
                bson_get_int32(doc, "grant_cc_request_number");
        r->final_unit = bson_get_bool(doc, "final_unit");
        /* Ro Voice fields (different BSON names than Gy) */
        ogs_cpystrn(r->interface_type,
                    bson_get_utf8(doc, "interface_type"),
                    sizeof(r->interface_type));
        ogs_cpystrn(r->cc_request_type,
                    bson_get_utf8(doc, "cc_request_type"),
                    sizeof(r->cc_request_type));
        r->cc_request_number = bson_get_int32(doc, "cc_request_number");
        r->granted = bson_get_int64(doc, "granted");

        result->reservation_count++;
        if (strcmp(r->state, "active") == 0) {
            result->active_reservation_count++;
            active_reservation_sum += r->reserved_octets;
        }
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);

    /* ── Step 4: Read usage records ────────────────────────────────── */
    recon_usage_t *usage = ogs_calloc(RECON_MAX_USAGE, sizeof(recon_usage_t));
    int usage_count = 0;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)RECON_COLL(ocs_db_get_usage_coll, test_usage_coll), query, NULL, NULL);

    while (mongoc_cursor_next(cursor, &doc) &&
           usage_count < RECON_MAX_USAGE) {
        recon_usage_t *u = &usage[usage_count++];
        memset(u, 0, sizeof(*u));

        ogs_cpystrn(u->session_id, bson_get_utf8(doc, "session_id"),
                    sizeof(u->session_id));
        ogs_cpystrn(u->imsi, bson_get_utf8(doc, "imsi"), sizeof(u->imsi));
        ogs_cpystrn(u->apn, bson_get_utf8(doc, "apn"), sizeof(u->apn));
        ogs_cpystrn(u->charging_type, bson_get_utf8(doc, "charging_type"),
                    sizeof(u->charging_type));
        ogs_cpystrn(u->cc_request_type, bson_get_utf8(doc, "cc_request_type"),
                    sizeof(u->cc_request_type));
        u->cc_request_number = bson_get_int32(doc, "cc_request_number");
        u->total_octets = bson_get_int64(doc, "total_octets");
        u->granted_octets = bson_get_int64(doc, "granted_octets");
        u->used_seconds = bson_get_int64(doc, "used_seconds");
        u->used_events = bson_get_int64(doc, "used_events");
        u->charged = bson_get_bool(doc, "charged");

        result->usage_record_count++;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);

    /* ── Step 5: Read events ───────────────────────────────────────── */
    recon_event_t *events = ogs_calloc(RECON_MAX_EVENTS, sizeof(recon_event_t));
    int event_count = 0;

    query = BCON_NEW("imsi", BCON_UTF8(imsi));
    opts = BCON_NEW("sort", "{", "created_at", BCON_INT32(1), "}");
    cursor = mongoc_collection_find_with_opts(
            (mongoc_collection_t *)RECON_COLL(ocs_db_get_event_coll, test_event_coll), query, opts, NULL);

    while (mongoc_cursor_next(cursor, &doc) &&
           event_count < RECON_MAX_EVENTS) {
        recon_event_t *e = &events[event_count++];
        memset(e, 0, sizeof(*e));

        ogs_cpystrn(e->imsi, bson_get_utf8(doc, "imsi"), sizeof(e->imsi));
        ogs_cpystrn(e->session_id, bson_get_utf8(doc, "session_id"),
                    sizeof(e->session_id));
        ogs_cpystrn(e->cleanup_token, bson_get_utf8(doc, "cleanup_token"),
                    sizeof(e->cleanup_token));
        ogs_cpystrn(e->cleanup_decision, bson_get_utf8(doc, "cleanup_decision"),
                    sizeof(e->cleanup_decision));
        ogs_cpystrn(e->event_type, bson_get_utf8(doc, "event_type"),
                    sizeof(e->event_type));
        ogs_cpystrn(e->action, bson_get_utf8(doc, "action"),
                    sizeof(e->action));
        e->delta = bson_get_int64(doc, "delta");
        e->reservation_updated = bson_get_bool(doc, "reservation_updated");
        e->balance_update_performed = bson_get_bool(doc, "balance_update_performed");
        e->usage_created = bson_get_bool(doc, "usage_created");
        e->released_bytes = bson_get_int64(doc, "released_bytes");

        result->event_count++;
    }
    mongoc_cursor_destroy(cursor);
    bson_destroy(query);

    ogs_thread_mutex_unlock(&ctx->db_lock);

    /* ── Step 6: Run invariant checks ──────────────────────────────── */

    /* B2: Reservation sum */
    if (has_balance) {
        check_reservation_sum(active_reservation_sum, balance_data_reserved,
                              imsi, result);
    }

    /* R1: Reservation linking */
    check_reservation_linking(reservations, resv_count,
                              sessions, sess_count, imsi, result);

    /* R3: Reservation-session state matrix */
    check_reservation_session_state(reservations, resv_count,
                                    sessions, sess_count, imsi, result);

    /* S1: Session state legality */
    check_session_states(sessions, sess_count, result);

    /* S2: Stuck closing (use 300s default closing_timeout) */
    {
        time_t now;
        time(&now);
        check_stuck_closing(sessions, sess_count, 300, now, result);
    }

    /* S3: Closed session incomplete lifecycle */
    check_closed_lifecycle(sessions, sess_count, result);

    /* E1: Event uniqueness */
    check_event_uniqueness(events, event_count, sessions, sess_count, result);

    /* E2: Event-session consistency */
    check_event_session_consistency(events, event_count,
                                    sessions, sess_count, result);

    /* E3: SAFE event accounting */
    check_safe_event_accounting(events, event_count, result);

    /* E4: SESSION_ONLY event accounting */
    check_session_only_event_accounting(events, event_count, result);

    /* E5: ORPHAN event accounting */
    check_orphan_event_accounting(events, event_count, result);

    /* U1: Usage idempotency */
    check_usage_idempotency(usage, usage_count, result);

    /* U3: Usage value legality */
    check_usage_values(usage, usage_count, result);

    /* Gy: Gy-specific checks */
    check_gy_invariants(sessions, sess_count,
                        reservations, resv_count, result);

    /* Gy: CCR-I reconciliation rules */
    check_ccri_rules(sessions, sess_count,
                     reservations, resv_count, imsi, result);

    /* Gy: CCR-U reconciliation rules */
    check_ccru_rules(sessions, sess_count,
                     usage, usage_count,
                     reservations, resv_count, imsi, result);

    /* Gy: CCR-T reconciliation rules */
    check_ccrt_rules(sessions, sess_count,
                     usage, usage_count,
                     reservations, resv_count, imsi, result);

    /* Ro Voice: voice usage checks */
    check_ro_voice_invariants(usage, usage_count, result);

    /* Ro Voice: RV1-RV9 reconciliation rules */
    if (has_balance) {
        check_rv1_reserved_aggregate(sessions, sess_count,
                                     balance_voice_reserved, imsi, result);
        check_rv2_balance_usage(usage, usage_count,
                                balance_voice_used, imsi, result);
        check_rv_balance_invariant(balance_voice_total, balance_voice_used,
                                   balance_voice_reserved,
                                   balance_voice_available, imsi, result);
    }
    check_rv3_session_usage(sessions, sess_count,
                            usage, usage_count, result);
    check_rv4_reservation_without_session(reservations, resv_count,
                                          sessions, sess_count, result);
    check_rv5_session_without_reservation(sessions, sess_count,
                                          reservations, resv_count, result);
    check_rv7_term_usage_active_session(sessions, sess_count,
                                        usage, usage_count, result);
    check_rv8_closed_missing_term(sessions, sess_count,
                                  usage, usage_count, result);

    /* Ro SMS: SMS checks */
    check_ro_sms_invariants(usage, usage_count, events, event_count,
                            imsi, result);

    /* SR1: SMS Balance / Usage mismatch */
    if (has_balance) {
        check_sr1_sms_balance_usage(usage, usage_count,
                                    balance_sms_used, imsi, result);
        check_sr2_sms_balance_invariant(balance_sms_total, balance_sms_used,
                                        balance_sms_available, imsi, result);
    }

    /* ── Step 7: Sort ALL detected anomalies, then cap returned count ─ */
    result->anomaly_count = result->total_anomalies_detected;

    /* Storage cap (should never exceed with current add_anomaly guard) */
    if (result->anomaly_count > OCS_RECON_MAX_ANOMALIES)
        result->anomaly_count = OCS_RECON_MAX_ANOMALIES;

    /* Sort BEFORE truncating to API return limit */
    sort_anomalies(result);

    /* API return cap: return top 256 by sorted order, report total */
    if (result->total_anomalies_detected > OCS_RECON_API_RETURN_CAP)
        result->anomalies_truncated = true;
    if (result->anomaly_count > OCS_RECON_API_RETURN_CAP)
        result->anomaly_count = OCS_RECON_API_RETURN_CAP;

    /* ── Step 8: Determine overall status ──────────────────────────── */
    if (result->critical_count > 0)
        result->status = OCS_RECON_SUB_CRITICAL;
    else if (result->error_count > 0)
        result->status = OCS_RECON_SUB_ERROR;
    else if (result->warning_count > 0)
        result->status = OCS_RECON_SUB_WARNING;
    else
        result->status = OCS_RECON_SUB_OK;

    get_iso_now(result->checked_at, sizeof(result->checked_at));

    clock_gettime(CLOCK_MONOTONIC, &ts_end);
    result->duration_ms = (ts_end.tv_sec - ts_start.tv_sec) * 1000 +
                          (ts_end.tv_nsec - ts_start.tv_nsec) / 1000000;

    /* Update metrics — use total_anomalies_detected for accurate counting */
    ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RECONCILIATION_SUBSCRIBERS_CHECKED);
    if (result->warning_count > 0)
        ocs_metrics_inst_global_add(OCS_METR_GLOB_CTR_RECONCILIATION_WARNING,
                                    result->warning_count);
    if (result->error_count > 0)
        ocs_metrics_inst_global_add(OCS_METR_GLOB_CTR_RECONCILIATION_ERROR,
                                    result->error_count);
    if (result->critical_count > 0)
        ocs_metrics_inst_global_add(OCS_METR_GLOB_CTR_RECONCILIATION_CRITICAL,
                                    result->critical_count);
    if (result->total_anomalies_detected > 0)
        ocs_metrics_inst_global_add(OCS_METR_GLOB_CTR_RECONCILIATION_ANOMALIES,
                                    result->total_anomalies_detected);

    /* Cleanup heap-allocated arrays */
    ogs_free(sessions);
    ogs_free(reservations);
    ogs_free(usage);
    ogs_free(events);

    /* Cleanup test DB collections */
    if (test_subscriber_coll) mongoc_collection_destroy(test_subscriber_coll);
    if (test_balance_coll) mongoc_collection_destroy(test_balance_coll);
    if (test_session_coll) mongoc_collection_destroy(test_session_coll);
    if (test_reservation_coll) mongoc_collection_destroy(test_reservation_coll);
    if (test_usage_coll) mongoc_collection_destroy(test_usage_coll);
    if (test_event_coll) mongoc_collection_destroy(test_event_coll);

    return OGS_OK;
}

/* ────────────────────────────────────────────────────────────────────
 * Helper: severity name
 * ──────────────────────────────────────────────────────────────────── */

const char *ocs_recon_severity_name(ocs_recon_severity_t s)
{
    switch (s) {
    case OCS_RECON_OK:       return "OK";
    case OCS_RECON_INFO:     return "INFO";
    case OCS_RECON_WARNING:  return "WARNING";
    case OCS_RECON_ERROR:    return "ERROR";
    case OCS_RECON_CRITICAL: return "CRITICAL";
    default: return "UNKNOWN";
    }
}

static const char *subscriber_status_name(ocs_recon_subscriber_status_t s)
{
    switch (s) {
    case OCS_RECON_SUB_OK:       return "OK";
    case OCS_RECON_SUB_WARNING:  return "WARNING";
    case OCS_RECON_SUB_ERROR:    return "ERROR";
    case OCS_RECON_SUB_CRITICAL: return "CRITICAL";
    default: return "UNKNOWN";
    }
}

/* ────────────────────────────────────────────────────────────────────
 * HTTP: GET /reconciliation?imsi=...  (per-subscriber detail)
 * GET /reconciliation                 (global summary)
 * ──────────────────────────────────────────────────────────────────── */

static size_t build_subscriber_json(const char *imsi,
        char *buf, size_t buflen, const char *test_db)
{
    ocs_recon_subscriber_result_t *result = ogs_calloc(1, sizeof(*result));

    if (ocs_reconcile_subscriber(imsi, result, test_db) != OGS_OK) {
        ogs_free(result);
        const char *err = "{\"error\":\"reconciliation query failed\"}";
        size_t len = strlen(err);
        if (len >= buflen) len = buflen - 1;
        memcpy(buf, err, len);
        buf[len] = '\0';
        return len;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) { buf[0] = '\0'; return 0; }

    cJSON *recon = cJSON_CreateObject();
    cJSON_AddStringToObject(recon, "imsi", result->imsi);
    cJSON_AddStringToObject(recon, "status",
                            subscriber_status_name(result->status));

    cJSON *summary = cJSON_CreateObject();
    cJSON_AddNumberToObject(summary, "balance_count", result->balance_count);
    cJSON_AddNumberToObject(summary, "session_count", result->session_count);
    cJSON_AddNumberToObject(summary, "active_session_count",
                            result->active_session_count);
    cJSON_AddNumberToObject(summary, "closing_session_count",
                            result->closing_session_count);
    cJSON_AddNumberToObject(summary, "reservation_count",
                            result->reservation_count);
    cJSON_AddNumberToObject(summary, "active_reservation_count",
                            result->active_reservation_count);
    cJSON_AddNumberToObject(summary, "usage_record_count",
                            result->usage_record_count);
    cJSON_AddNumberToObject(summary, "event_count", result->event_count);
    cJSON_AddNumberToObject(summary, "anomaly_count_returned",
                            result->anomaly_count);
    cJSON_AddNumberToObject(summary, "anomaly_count_total",
                            result->total_anomalies_detected);
    cJSON_AddBoolToObject(summary, "anomalies_truncated",
                          result->anomalies_truncated);
    cJSON_AddNumberToObject(summary, "warning_count", result->warning_count);
    cJSON_AddNumberToObject(summary, "error_count", result->error_count);
    cJSON_AddNumberToObject(summary, "critical_count", result->critical_count);
    cJSON_AddStringToObject(summary, "checked_at", result->checked_at);
    cJSON_AddNumberToObject(summary, "duration_ms", (double)result->duration_ms);
    cJSON_AddItemToObjectCS(recon, "summary", summary);

    cJSON *anomalies = cJSON_CreateArray();
    for (int i = 0; i < result->anomaly_count; i++) {
        const ocs_recon_anomaly_t *a = &result->anomalies[i];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "anomaly_id", a->anomaly_id);
        cJSON_AddStringToObject(item, "type", ocs_recon_anomaly_type_name(a->type));
        cJSON_AddStringToObject(item, "severity", ocs_recon_severity_name(a->severity));
        if (a->imsi[0])
            cJSON_AddStringToObject(item, "imsi", a->imsi);
        if (a->session_id[0])
            cJSON_AddStringToObject(item, "session_id", a->session_id);
        if (a->reservation_id[0])
            cJSON_AddStringToObject(item, "reservation_id", a->reservation_id);
        if (a->expected[0])
            cJSON_AddStringToObject(item, "expected", a->expected);
        if (a->actual[0])
            cJSON_AddStringToObject(item, "actual", a->actual);
        if (a->explanation[0])
            cJSON_AddStringToObject(item, "explanation", a->explanation);
        if (a->age_seconds > 0)
            cJSON_AddNumberToObject(item, "age_seconds",
                                    (double)a->age_seconds);
        cJSON_AddItemToArray(anomalies, item);
    }
    cJSON_AddItemToObjectCS(recon, "anomalies", anomalies);

    cJSON_AddItemToObjectCS(root, "reconciliation", recon);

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
    ogs_free(result);
    return len;
}

static size_t build_global_summary_json(char *buf, size_t buflen,
                                        const char *test_db)
{
    ocs_context_t *ctx = ocs_self();
    bool use_test_db = (test_db && test_db[0]);

    /* Query anomaly history for status counts */
    int open_count = 0, resolved_count = 0;
    mongoc_collection_t *hist_coll = NULL;
    if (use_test_db) {
        mongoc_client_t *client = (mongoc_client_t *)ogs_mongoc()->client;
        hist_coll = mongoc_client_get_collection(client, test_db,
                "ocs_reconciliation_anomalies");
    } else {
        hist_coll = (mongoc_collection_t *)ocs_db_get_recon_anomaly_coll();
    }
    if (hist_coll) {
        bson_t *open_q = BCON_NEW("status", BCON_INT32(OCS_RECON_ANOMALY_OPEN));
        bson_t *res_q = BCON_NEW("status", BCON_INT32(OCS_RECON_ANOMALY_RESOLVED));

        ogs_thread_mutex_lock(&ctx->db_lock);

        mongoc_cursor_t *oc = mongoc_collection_find_with_opts(hist_coll, open_q, NULL, NULL);
        const bson_t *od = NULL;
        while (mongoc_cursor_next(oc, &od)) open_count++;
        mongoc_cursor_destroy(oc);

        mongoc_cursor_t *rc = mongoc_collection_find_with_opts(hist_coll, res_q, NULL, NULL);
        const bson_t *rd = NULL;
        while (mongoc_cursor_next(rc, &rd)) resolved_count++;
        mongoc_cursor_destroy(rc);

        ogs_thread_mutex_unlock(&ctx->db_lock);

        bson_destroy(open_q);
        bson_destroy(res_q);
        if (use_test_db) mongoc_collection_destroy(hist_coll);
    }

    /* Build JSON */
    cJSON *root = cJSON_CreateObject();
    if (!root) { buf[0] = '\0'; return 0; }

    cJSON *recon = cJSON_CreateObject();

    /* Last scan info (if available from /reconciliation/scan) */
    /* Heap-allocate: ocs_recon_scan_result_t is ~9MB */
    {
        ocs_recon_scan_result_t *last = ogs_calloc(1, sizeof(*last));
        if (ocs_recon_get_last_scan(last)) {
            cJSON_AddStringToObject(recon, "scan_id", last->scan_id);
            cJSON_AddBoolToObject(recon, "scan_success", last->success);
            cJSON_AddStringToObject(recon, "started_at", last->started_at);
            cJSON_AddStringToObject(recon, "completed_at", last->completed_at);
            cJSON_AddNumberToObject(recon, "duration_ms", (double)last->duration_ms);
            cJSON_AddNumberToObject(recon, "subscribers_checked",
                                    last->subscribers_checked);
            cJSON_AddNumberToObject(recon, "ok_subscribers", last->ok_count);
            cJSON_AddNumberToObject(recon, "warning_subscribers", last->warning_count);
            cJSON_AddNumberToObject(recon, "error_subscribers", last->error_count);
            cJSON_AddNumberToObject(recon, "critical_subscribers", last->critical_count);
            cJSON_AddNumberToObject(recon, "total_anomalies", last->anomaly_count);
            cJSON_AddNumberToObject(recon, "warning", last->warning_anomaly_count);
            cJSON_AddNumberToObject(recon, "error", last->error_anomaly_count);
            cJSON_AddNumberToObject(recon, "critical", last->critical_anomaly_count);

            /* by_type breakdown */
            {
                int type_counts[_OCS_ANOMALY_TYPE_MAX];
                memset(type_counts, 0, sizeof(type_counts));
                for (int i = 0; i < last->collected_anomaly_count; i++) {
                    int t = (int)last->collected_anomalies[i].type;
                    if (t >= 0 && t < _OCS_ANOMALY_TYPE_MAX)
                        type_counts[t]++;
                }
                for (int i = 0; i < last->deferred_anomaly_count; i++) {
                    int t = (int)last->deferred_anomalies[i].type;
                    if (t >= 0 && t < _OCS_ANOMALY_TYPE_MAX)
                        type_counts[t]++;
                }
                cJSON *by_type = cJSON_CreateObject();
                for (int i = 0; i < _OCS_ANOMALY_TYPE_MAX; i++) {
                    if (type_counts[i] > 0) {
                        cJSON_AddNumberToObject(by_type,
                                ocs_recon_anomaly_type_name(
                                    (ocs_recon_anomaly_type_t)i),
                                type_counts[i]);
                    }
                }
                cJSON_AddItemToObjectCS(recon, "by_type", by_type);
            }
        }
        ogs_free(last);
    }

    /* Anomaly counts from history */
    cJSON_AddNumberToObject(recon, "open_anomalies", open_count);
    cJSON_AddNumberToObject(recon, "resolved_anomalies", resolved_count);

    cJSON_AddItemToObjectCS(root, "reconciliation", recon);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (!json_str) {
        buf[0] = '\0';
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

    /* Update metrics */
    ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RECONCILIATION_RUNS);

    return len;
}

size_t ocs_dump_reconciliation(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Check for ?imsi= query param */
    const char *imsi = NULL;
    if (connection)
        imsi = MHD_lookup_connection_value(connection,
                                           MHD_GET_ARGUMENT_KIND, "imsi");
    if (imsi && !*imsi) imsi = NULL;

    /* Production: always use real DB. test_db is internal-only. */
    const char *test_db = NULL;

    if (imsi)
        return build_subscriber_json(imsi, buf, buflen, test_db);

    return build_global_summary_json(buf, buflen, test_db);
}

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

#ifndef OCS_RECONCILIATION_H
#define OCS_RECONCILIATION_H

#include "ogs-core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declaration for libmicrohttpd connection */
struct MHD_Connection;

/*
 * Anomaly severity levels.
 */
typedef enum ocs_recon_severity_e {
    OCS_RECON_OK = 0,
    OCS_RECON_INFO,
    OCS_RECON_WARNING,
    OCS_RECON_ERROR,
    OCS_RECON_CRITICAL,
} ocs_recon_severity_t;

/*
 * Anomaly type identifiers.
 * Each maps to a fixed severity.
 */
typedef enum ocs_recon_anomaly_type_e {
    /* Balance invariants (CRITICAL) */
    OCS_ANOMALY_BALANCE_ACCOUNTING_MISMATCH = 0,
    OCS_ANOMALY_BALANCE_RESERVED_MISMATCH,
    OCS_ANOMALY_BALANCE_AVAILABLE_MISMATCH,

    /* Reservation-subscriber-session linking (ERROR/WARNING) */
    OCS_ANOMALY_ACTIVE_RESERVATION_WITHOUT_SUBSCRIBER,
    OCS_ANOMALY_ACTIVE_RESERVATION_WITHOUT_SESSION,
    OCS_ANOMALY_SESSION_REFERENCES_MISSING_RESERVATION,

    /* Reservation-session state matrix (ERROR) */
    OCS_ANOMALY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION,
    OCS_ANOMALY_ACTIVE_SESSION_WITH_TERMINAL_RESERVATION,

    /* Session state (ERROR/WARNING) */
    OCS_ANOMALY_UNKNOWN_SESSION_STATE,
    OCS_ANOMALY_STUCK_CLOSING_SESSION,
    OCS_ANOMALY_CLOSED_SESSION_INCOMPLETE_LIFECYCLE,

    /* Lifecycle event integrity (ERROR) */
    OCS_ANOMALY_MISSING_LIFECYCLE_EVENT,
    OCS_ANOMALY_DUPLICATE_LIFECYCLE_EVENT,
    OCS_ANOMALY_LIFECYCLE_EVENT_SESSION_MISMATCH,

    /* Event accounting (CRITICAL/ERROR) */
    OCS_ANOMALY_SAFE_EVENT_ACCOUNTING_MISMATCH,
    OCS_ANOMALY_SESSION_ONLY_UNEXPECTED_ACCOUNTING_WRITE,
    OCS_ANOMALY_ORPHAN_RECONCILE_ACCOUNTING_MISMATCH,

    /* Usage integrity (ERROR) */
    OCS_ANOMALY_DUPLICATE_USAGE_RECORD,
    OCS_ANOMALY_ORPHAN_USAGE_RECORD,
    OCS_ANOMALY_INVALID_USAGE_VALUE,

    /* Gy database-side checks */
    OCS_ANOMALY_GY_ACTIVE_SESSION_WITHOUT_RESERVATION,
    OCS_ANOMALY_GY_MULTIPLE_ACTIVE_RESERVATIONS,
    OCS_ANOMALY_GY_CLOSED_SESSION_WITH_ACTIVE_RESERVATION,

    /* Gy CCR-I reconciliation checks */
    OCS_ANOMALY_GY_CCRI_MISSING_INITIAL_RESERVATION,
    OCS_ANOMALY_GY_CCRI_DUPLICATE_INITIAL_RESERVATION,
    OCS_ANOMALY_GY_CCRI_INVALID_REQUEST_NUMBER,
    OCS_ANOMALY_GY_CCRI_INITIAL_GRANT_MISMATCH,

    /* Gy CCR-U reconciliation checks */
    OCS_ANOMALY_GY_CCRU_DUPLICATE_USAGE,
    OCS_ANOMALY_GY_CCRU_MISSING_GRANT_RESERVATION,
    OCS_ANOMALY_GY_CCRU_DUPLICATE_GRANT_RESERVATION,
    OCS_ANOMALY_GY_CCRU_GRANT_MISMATCH,
    OCS_ANOMALY_GY_CCRU_SESSION_REQUEST_BEHIND,

    /* Gy CCR-T reconciliation checks */
    OCS_ANOMALY_GY_CCRT_SESSION_NOT_CLOSED,
    OCS_ANOMALY_GY_CCRT_ACTIVE_RESERVATION_REMAINS,
    OCS_ANOMALY_GY_CCRT_CLOSED_AT_MISSING,
    OCS_ANOMALY_GY_CCRT_NONZERO_TERMINATION_GRANT,
    OCS_ANOMALY_GY_CCRT_DUPLICATE_TERMINATION_USAGE,

    /* Ro Voice database-side checks (ERROR) */
    OCS_ANOMALY_RO_VOICE_NEGATIVE_USAGE,
    OCS_ANOMALY_RO_VOICE_RESERVED_AGGREGATE_MISMATCH,
    OCS_ANOMALY_RO_VOICE_BALANCE_USAGE_MISMATCH,
    OCS_ANOMALY_RO_VOICE_SESSION_USAGE_MISMATCH,
    OCS_ANOMALY_RO_VOICE_RESERVATION_WITHOUT_SESSION,
    OCS_ANOMALY_RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION,
    OCS_ANOMALY_RO_VOICE_TERMINATION_USAGE_WITH_ACTIVE_SESSION,
    OCS_ANOMALY_RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE,
    OCS_ANOMALY_RO_VOICE_BALANCE_INVARIANT_VIOLATION,

    /* Ro SMS database-side checks (ERROR) */
    OCS_ANOMALY_DUPLICATE_SMS_CHARGE_EVENT,
    OCS_ANOMALY_ORPHAN_SMS_USAGE,
    OCS_ANOMALY_RO_SMS_BALANCE_USAGE_MISMATCH,
    OCS_ANOMALY_RO_SMS_BALANCE_INVARIANT_VIOLATION,

    _OCS_ANOMALY_TYPE_MAX,
} ocs_recon_anomaly_type_t;

/*
 * Subscriber reconciliation status.
 */
typedef enum ocs_recon_subscriber_status_e {
    OCS_RECON_SUB_OK = 0,
    OCS_RECON_SUB_WARNING,
    OCS_RECON_SUB_ERROR,
    OCS_RECON_SUB_CRITICAL,
} ocs_recon_subscriber_status_t;

/*
 * Single anomaly record.
 */
typedef struct ocs_recon_anomaly_s {
    char anomaly_id[65];                /* SHA-256 hex (64 chars + NUL) */
    ocs_recon_anomaly_type_t type;
    ocs_recon_severity_t severity;

    char imsi[64];
    char session_id[256];
    char reservation_id[256];
    char usage_id[256];
    char event_id[256];

    char expected[128];
    char actual[128];
    char explanation[256];

    int64_t age_seconds;                /* for WARNING transient detection */
} ocs_recon_anomaly_t;

/*
 * Max anomalies per subscriber scan.
 */
#define OCS_RECON_MAX_ANOMALIES 512

/*
 * Subscriber reconciliation result.
 */
typedef struct ocs_recon_subscriber_result_s {
    char imsi[64];
    ocs_recon_subscriber_status_t status;

    int balance_count;
    int session_count;
    int active_session_count;
    int closing_session_count;

    int reservation_count;
    int active_reservation_count;

    int usage_record_count;
    int event_count;

    int anomaly_count;          /* anomalies stored (capped at OCS_RECON_MAX_ANOMALIES) */
    int total_anomalies_detected; /* all anomalies detected (may exceed cap) */
    bool anomalies_truncated;   /* true if total > OCS_RECON_MAX_ANOMALIES */
    int warning_count;
    int error_count;
    int critical_count;

    ocs_recon_anomaly_t anomalies[OCS_RECON_MAX_ANOMALIES];

    char checked_at[32];
    int64_t duration_ms;
} ocs_recon_subscriber_result_t;

/*
 * Global reconciliation summary.
 */
typedef struct ocs_recon_global_summary_s {
    int checked_subscribers;
    int ok_subscribers;
    int warning_subscribers;
    int error_subscribers;
    int critical_subscribers;

    int total_anomalies;
    int total_warnings;
    int total_errors;
    int total_critical;

    char checked_at[32];
    int64_t duration_ms;
} ocs_recon_global_summary_t;

/*
 * Run reconciliation for a single subscriber.
 * READ ONLY — no database writes.
 * Returns OGS_OK on success, OGS_ERROR on query failure.
 */
int ocs_reconcile_subscriber(const char *imsi,
        ocs_recon_subscriber_result_t *result, const char *test_db);

/*
 * Shared utility: anomaly type name and stable ID computation.
 * Used by both per-subscriber engine and global scanner.
 */
const char *ocs_recon_anomaly_type_name(ocs_recon_anomaly_type_t t);
ocs_recon_severity_t ocs_recon_anomaly_type_severity(ocs_recon_anomaly_type_t t);
const char *ocs_recon_severity_name(ocs_recon_severity_t s);
void ocs_recon_compute_anomaly_id(ocs_recon_anomaly_type_t type,
        const char *imsi, const char *session_id,
        const char *reservation_id, const char *extra_key,
        char out[65]);

/*
 * HTTP endpoint handlers.
 */
size_t ocs_dump_reconciliation(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size);

#ifdef __cplusplus
}
#endif

#endif /* OCS_RECONCILIATION_H */

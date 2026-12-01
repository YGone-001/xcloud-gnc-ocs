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
 * Never modifies business collections.
 */

#ifndef OCS_RECONCILIATION_HISTORY_H
#define OCS_RECONCILIATION_HISTORY_H

#include "reconciliation.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations */
struct MHD_Connection;
typedef struct ocs_recon_deferred_anomaly_s ocs_recon_deferred_anomaly_t;

/*
 * Anomaly lifecycle status.
 */
typedef enum ocs_recon_anomaly_status_e {
    OCS_RECON_ANOMALY_OPEN = 0,         /* newly detected or persisting */
    OCS_RECON_ANOMALY_RESOLVED,         /* missing for N consecutive scans */
} ocs_recon_anomaly_status_t;

/*
 * Stabilization state — tracks anomaly maturity for age-based escalation.
 *
 * TRANSIENT:   age <= 300s — may be a transient glitch
 * CONFIRMED:   age > 300s  — persists beyond grace period
 * LONG_LIVED:  age > 3600s — long-lived anomaly, likely systemic
 */
typedef enum ocs_recon_stabilization_state_e {
    OCS_RECON_STAB_TRANSIENT = 0,
    OCS_RECON_STAB_CONFIRMED,
    OCS_RECON_STAB_LONG_LIVED,
} ocs_recon_stabilization_state_t;

/*
 * Age escalation thresholds (seconds).
 */
#define OCS_RECON_AGE_CONFIRMED_SECS    300     /* 5 minutes */
#define OCS_RECON_AGE_LONG_LIVED_SECS   3600    /* 1 hour */

/*
 * Resolution: how many consecutive complete scans an anomaly must be
 * missing before it transitions to RESOLVED.
 */
#define OCS_RECON_RESOLUTION_MISSING_SCANS 2

/*
 * Anomaly history record (stored in ocs_reconciliation_anomalies).
 */
typedef struct ocs_recon_anomaly_history_s {
    char     anomaly_id[65];            /* stable SHA-256 hex */
    ocs_recon_anomaly_type_t type;
    ocs_recon_severity_t severity_base; /* severity at first detection */
    ocs_recon_severity_t severity_effective; /* age-adjusted severity */
    ocs_recon_stabilization_state_t stabilization_state;

    char     imsi[64];
    char     session_id[256];
    char     reservation_id[256];
    char     extra_key[256];

    ocs_recon_anomaly_status_t status;
    int64_t  age_seconds;               /* anomaly age (from detection or session) */
    char     first_seen_at[32];         /* ISO-8601 */
    char     last_seen_at[32];          /* ISO-8601 */
    int      observation_count;         /* total times observed */
    int      consecutive_scans;         /* consecutive scans seen */

    int      resolution_missing_scans;  /* consecutive complete scans missing */
    char     resolved_at[32];           /* ISO-8601, empty if OPEN */
    int      reopened_count;            /* times reopened after RESOLVED */

    char     first_scan_id[64];
    char     last_scan_id[64];
} ocs_recon_anomaly_history_t;

/*
 * Process anomalies from a completed scan and update history.
 *
 * scan_id:        ID of the completed scan.
 * scan_success:   true if scan completed fully (not FAILED/INCOMPLETE/ABORTED).
 * subscriber_anomalies: array of per-subscriber anomalies (from ocs_recon_subscriber_result_t).
 * subscriber_anomaly_count: number of per-subscriber anomalies.
 * deferred_anomalies: array of deferred global anomalies.
 * deferred_anomaly_count: number of deferred anomalies.
 * test_db:        if non-NULL, use this DB instead of production.
 *
 * Returns OGS_OK on success, OGS_ERROR on failure.
 * WRITES to ocs_reconciliation_anomalies ONLY.
 */
int ocs_recon_history_update(const char *scan_id, bool scan_success,
        const ocs_recon_anomaly_t *subscriber_anomalies,
        int subscriber_anomaly_count,
        const ocs_recon_deferred_anomaly_t *deferred_anomalies,
        int deferred_anomaly_count,
        const char *test_db);

/*
 * HTTP endpoint handler for /reconciliation/history.
 * Returns anomaly history records.
 *
 * Query params:
 *   ?status=OPEN|RESOLVED  (filter by status, optional)
 *   ?imsi=<imsi>           (filter by IMSI, optional)
 *   ?limit=<n>             (max records, default 100)
 *
 * The database is fixed by configuration. There is no HTTP parameter that
 * selects a database: a request carrying ?test_db=… is served from the
 * configured database and the parameter is ignored.
 *
 * The *_db() variants below exist for C test code (ocs-recon-harness) and are
 * never reached from an HTTP handler.
 */
size_t ocs_dump_reconciliation_history(struct MHD_Connection *connection,
                                        char *buf, size_t buflen,
                                        size_t page, size_t page_size);

/*
 * Compute effective severity and stabilization state for an anomaly.
 *
 * For age-escalated types (currently only GY_ACTIVE_SESSION_WITHOUT_RESERVATION):
 *   age <= 300s  → effective=WARNING, state=TRANSIENT
 *   age > 300s   → effective=WARNING, state=CONFIRMED
 *   age > 3600s  → effective=ERROR,   state=LONG_LIVED
 *
 * For all other types:
 *   effective = base severity, state = TRANSIENT (not age-dependent)
 *
 * out_state: if non-NULL, receives the stabilization state.
 * Returns the effective severity.
 */
ocs_recon_severity_t ocs_recon_compute_effective_severity(
        ocs_recon_anomaly_type_t type,
        ocs_recon_severity_t severity_base,
        int64_t age_seconds,
        ocs_recon_stabilization_state_t *out_state);

/*
 * Return human-readable name for a stabilization state.
 */
const char *ocs_recon_stabilization_state_name(ocs_recon_stabilization_state_t s);

/*
 * Return human-readable name for an anomaly status.
 */
const char *ocs_recon_anomaly_status_name(ocs_recon_anomaly_status_t s);

/*
 * Get a single anomaly history record by anomaly_id.
 *
 * Returns OGS_OK if found, OGS_ERROR if not found or on error.
 */
int ocs_recon_history_get_by_anomaly_id(const char *anomaly_id,
        ocs_recon_anomaly_history_t *out);

/*
 * Same as above but with explicit test_db.
 * If test_db is NULL, uses production DB.
 */
int ocs_recon_history_get_by_anomaly_id_db(const char *anomaly_id,
        ocs_recon_anomaly_history_t *out, const char *test_db);

/*
 * List anomaly history records for an IMSI.
 *
 * out:         output array (caller-allocated).
 * max_count:   maximum number of records to return.
 * actual_count: actual number of records returned.
 *
 * Returns OGS_OK on success, OGS_ERROR on failure.
 */
int ocs_recon_history_list(const char *imsi,
        ocs_recon_anomaly_history_t *out, size_t max_count, size_t *actual_count);

/*
 * Same as above but with explicit test_db.
 * If test_db is NULL, uses production DB.
 */
int ocs_recon_history_list_db(const char *imsi,
        ocs_recon_anomaly_history_t *out, size_t max_count, size_t *actual_count,
        const char *test_db);

#ifdef __cplusplus
}
#endif

#endif /* OCS_RECONCILIATION_HISTORY_H */

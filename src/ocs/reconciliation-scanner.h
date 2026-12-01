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
 * Enumerates all subscribers, batch-reads data, delegates to the
 * existing per-subscriber reconciliation engine (reconciliation.c).
 *
 * READ-ONLY on business data.  No writes to any MongoDB collection.
 */

#ifndef OCS_RECONCILIATION_SCANNER_H
#define OCS_RECONCILIATION_SCANNER_H

#include "reconciliation.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations */
struct MHD_Connection;

/* Batch size for subscriber scanning */
#define OCS_RECON_BATCH_SIZE 100

/* Max subscribers per global scan */
#define OCS_RECON_MAX_SUBSCRIBERS 65536

/* Scan ID max length */
#define OCS_RECON_SCAN_ID_LEN 64

/*
 * Global deferred check anomaly.
 * These are cross-subscriber reverse checks that cannot be done per-IMSI.
 */
typedef struct ocs_recon_deferred_anomaly_s {
    char     anomaly_id[65];
    ocs_recon_anomaly_type_t type;
    ocs_recon_severity_t severity;

    char     imsi[64];
    char     session_id[256];
    char     reservation_id[256];
    char     usage_id[256];
    char     event_id[256];

    char     expected[128];
    char     actual[128];
    char     explanation[256];
} ocs_recon_deferred_anomaly_t;

/* Max deferred anomalies per scan */
#define OCS_RECON_MAX_DEFERRED_ANOMALIES 2048

/* Max subscriber anomalies collected for history tracking */
#define OCS_RECON_MAX_COLLECTED_ANOMALIES 4096

/*
 * Global scan result.
 */
typedef struct ocs_recon_scan_result_s {
    char     scan_id[OCS_RECON_SCAN_ID_LEN];
    char     started_at[32];
    char     completed_at[32];
    int64_t  duration_ms;
    bool     success;                   /* true if scan completed fully */

    int      subscribers_total;
    int      subscribers_checked;
    int      ok_count;
    int      warning_count;
    int      error_count;
    int      critical_count;

    /* Per-subscriber anomaly totals (from Phase 34.2.1) */
    int      anomaly_count;
    int      warning_anomaly_count;
    int      error_anomaly_count;
    int      critical_anomaly_count;

    /* Deferred global check results (Phase 34.2.2) */
    int      deferred_anomaly_count;
    int      deferred_warning_count;
    int      deferred_error_count;
    int      deferred_critical_count;
    bool     deferred_truncated;

    int      orphan_reservations;
    int      orphan_usage_records;
    int      orphan_sms_usage;
    int      session_ref_not_checkable;

    ocs_recon_deferred_anomaly_t
             deferred_anomalies[OCS_RECON_MAX_DEFERRED_ANOMALIES];

    /* Collected per-subscriber anomalies for history tracking (Phase 34.2.3) */
    int      collected_anomaly_count;
    ocs_recon_anomaly_t
             collected_anomalies[OCS_RECON_MAX_COLLECTED_ANOMALIES];
} ocs_recon_scan_result_t;

/*
 * Initialize/finalize the reconciliation scanner (overlap protection).
 */
void ocs_recon_scanner_init(void);
void ocs_recon_scanner_final(void);

/*
 * Get the last completed scan result (for summary API).
 * Returns true if a valid last scan exists, false otherwise.
 * If out is non-NULL and a valid scan exists, copies the result.
 */
bool ocs_recon_get_last_scan(ocs_recon_scan_result_t *out);

/*
 * Run a full global reconciliation scan.
 *
 * Reads all subscribers from ocs_subscribers (or test_db.ocs_subscribers),
 * then batch-reads related data, and runs the per-subscriber reconciliation
 * engine for each.
 *
 * result: populated with scan summary (must not be NULL).
 * test_db: if non-NULL, scan this DB instead of production.
 *
 * Returns OGS_OK on success, OGS_ERROR on failure (including overlap).
 * READ-ONLY — no database writes.
 */
int ocs_reconcile_global_scan(ocs_recon_scan_result_t *result,
                               const char *test_db);

/*
 * Test API: concurrent scan overlap guard.
 *
 * Drives three workers through the same mutex/flag path used by
 * ocs_reconcile_global_scan() but without touching MongoDB, because MHD is
 * single-threaded and cannot issue concurrent HTTP scans. Callable from the
 * test harness (ocs-recon-harness) only; it is not exposed over HTTP.
 *
 * Returns 0 if overlap rejection works correctly, 1 on failure.
 * delay_ms: how long Worker 1 holds the scan lock.
 */
int ocs_recon_scanner_test_overlap(int delay_ms);

/*
 * HTTP endpoint handler for /reconciliation/scan.
 * Triggers a manual global scan and returns JSON result.
 *
 * Returns MHD_YES or MHD_NO.
 */
size_t ocs_dump_reconciliation_scan(struct MHD_Connection *connection,
                                     char *buf, size_t buflen,
                                     size_t page, size_t page_size);

/*
 * HTTP endpoint handler for /reconciliation/anomalies.
 *
 * Without ?anomaly_id: returns paginated anomaly list.
 * With ?anomaly_id=<id>: returns full detail for a single anomaly.
 *
 * List query params:
 *   ?status=OPEN|RESOLVED
 *   ?severity=WARNING|ERROR|CRITICAL
 *   ?type=<anomaly_type_name>
 *   ?imsi=<imsi>
 *   ?limit=<n>           (default 100, max 1000)
 *   ?cursor=<token>      (cursor for next page)
 *
 * Detail query params:
 *   ?anomaly_id=<id>
 *
 * The database is fixed by configuration; ?test_db=… is ignored. The test-only
 * overlap endpoint that used to live at /reconciliation/scan-overlap-test has
 * been removed — the guard is exercised by ocs-recon-harness scan-overlap.
 */
size_t ocs_dump_reconciliation_anomalies(struct MHD_Connection *connection,
                                          char *buf, size_t buflen,
                                          size_t page, size_t page_size);

#ifdef __cplusplus
}
#endif

#endif /* OCS_RECONCILIATION_SCANNER_H */

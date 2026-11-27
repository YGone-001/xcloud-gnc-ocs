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

#ifndef OCS_METRICS_H
#define OCS_METRICS_H

#include "ogs-metrics.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GLOBAL */
typedef enum ocs_metric_type_global_s {
    OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE,
    OCS_METR_GLOB_GAUGE_RESERVATIONS_ACTIVE,
    OCS_METR_GLOB_GAUGE_SUBSCRIBERS_ACTIVE,
    OCS_METR_GLOB_CTR_CCR_INITIAL,
    OCS_METR_GLOB_CTR_CCR_UPDATE,
    OCS_METR_GLOB_CTR_CCR_TERMINATE,
    OCS_METR_GLOB_CTR_FUI_RETURNED,
    OCS_METR_GLOB_CTR_IDEMPOTENT_REPLAY,
    /* Ro-specific counters */
    OCS_METR_GLOB_CTR_RO_CCR_INITIAL,
    OCS_METR_GLOB_CTR_RO_CCR_UPDATE,
    OCS_METR_GLOB_CTR_RO_CCR_TERMINATE,
    OCS_METR_GLOB_CTR_RO_FUI_RETURNED,
    OCS_METR_GLOB_CTR_RO_CREDIT_LIMIT_REACHED,
    OCS_METR_GLOB_CTR_RO_VOICE_SECONDS_GRANTED,
    OCS_METR_GLOB_CTR_RO_VOICE_SECONDS_USED,
    /* Ro-specific gauges */
    OCS_METR_GLOB_GAUGE_RO_SESSIONS_ACTIVE,
    OCS_METR_GLOB_GAUGE_RO_RESERVATIONS_ACTIVE,
    OCS_METR_GLOB_GAUGE_RO_VOICE_AVAILABLE,
    OCS_METR_GLOB_GAUGE_RO_VOICE_RESERVED,
    /* Ro SMS-specific counters */
    OCS_METR_GLOB_CTR_RO_SMS_CCR_EVENT,
    OCS_METR_GLOB_CTR_RO_SMS_EVENTS_CHARGED,
    OCS_METR_GLOB_CTR_RO_SMS_CREDIT_LIMIT_REACHED,
    OCS_METR_GLOB_CTR_RO_SMS_IDEMPOTENT_REPLAY,
    /* Ro SMS-specific gauges */
    OCS_METR_GLOB_GAUGE_RO_SMS_AVAILABLE,
    OCS_METR_GLOB_GAUGE_RO_SMS_USED,
    /* Session lifecycle counters */
    OCS_METR_GLOB_CTR_LIFECYCLE_SAFE,
    OCS_METR_GLOB_CTR_LIFECYCLE_SESSION_ONLY,
    OCS_METR_GLOB_CTR_LIFECYCLE_BLOCKED,
    OCS_METR_GLOB_CTR_LIFECYCLE_SCAN_TOTAL,
    OCS_METR_GLOB_CTR_LIFECYCLE_CLEANUP_TOTAL,
    OCS_METR_GLOB_CTR_LIFECYCLE_CLEANUP_FAILED,
    OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED,
    OCS_METR_GLOB_CTR_LIFECYCLE_RELEASED_BYTES,
    /* Session lifecycle orphan reconciliation */
    OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RECONCILE,
    OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RECONCILE_FAILED,
    OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RESERVED_BYTES,
    /* Session lifecycle gauges */
    OCS_METR_GLOB_GAUGE_LIFECYCLE_CANDIDATES,
    OCS_METR_GLOB_GAUGE_LIFECYCLE_PENDING_CONFIRMATION,
    OCS_METR_GLOB_GAUGE_LIFECYCLE_CONFIRMED_CANDIDATES,
    /* Activation budget counters */
    OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_ATTEMPTED,
    OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_PROCESSED,
    OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_FAILED,
    OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_BUDGET_EXHAUSTED,
    /* Reconciliation counters */
    OCS_METR_GLOB_CTR_RECONCILIATION_RUNS,
    OCS_METR_GLOB_CTR_RECONCILIATION_SUBSCRIBERS_CHECKED,
    OCS_METR_GLOB_CTR_RECONCILIATION_ANOMALIES,
    OCS_METR_GLOB_CTR_RECONCILIATION_WARNING,
    OCS_METR_GLOB_CTR_RECONCILIATION_ERROR,
    OCS_METR_GLOB_CTR_RECONCILIATION_CRITICAL,
    /* Global reconciliation scanner counters */
    OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCANS,
    OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCAN_FAILURES,
    OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCAN_SKIPPED,
    /* Reconciliation gauges */
    OCS_METR_GLOB_GAUGE_RECONCILIATION_GLOBAL_SCAN_DURATION,
    OCS_METR_GLOB_GAUGE_RECONCILIATION_OPEN_ANOMALIES,
    OCS_METR_GLOB_CTR_RECONCILIATION_NEW_ANOMALIES,
    OCS_METR_GLOB_CTR_RECONCILIATION_RESOLVED_ANOMALIES,
    _OCS_METR_GLOB_MAX,
} ocs_metric_type_global_t;
extern ogs_metrics_inst_t *ocs_metrics_inst_global[_OCS_METR_GLOB_MAX];

int ocs_metrics_init_inst_global(void);
int ocs_metrics_free_inst_global(void);

static inline void ocs_metrics_inst_global_set(ocs_metric_type_global_t t, int val)
{ ogs_metrics_inst_set(ocs_metrics_inst_global[t], val); }
static inline void ocs_metrics_inst_global_add(ocs_metric_type_global_t t, int val)
{ ogs_metrics_inst_add(ocs_metrics_inst_global[t], val); }
static inline void ocs_metrics_inst_global_inc(ocs_metric_type_global_t t)
{ ogs_metrics_inst_inc(ocs_metrics_inst_global[t]); }
static inline void ocs_metrics_inst_global_dec(ocs_metric_type_global_t t)
{ ogs_metrics_inst_dec(ocs_metrics_inst_global[t]); }

void ocs_metrics_init(void);
void ocs_metrics_final(void);

/*
 * Update gauge metrics from MongoDB.
 * Called periodically to keep gauges in sync with DB state.
 * Queries: active sessions, active reservations, active subscribers.
 * Safe to call from a timer; holds db_lock internally.
 */
void ocs_metrics_update_gauges_from_db(void);

#ifdef __cplusplus
}
#endif

#endif /* OCS_METRICS_H */

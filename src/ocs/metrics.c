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

#include "ogs-app.h"
#include "ocs-context.h"
#include "ocs-db.h"

#include "metrics.h"

typedef struct ocs_metrics_spec_def_s {
    unsigned int type;
    const char *name;
    const char *description;
    int initial_val;
    unsigned int num_labels;
    const char **labels;
} ocs_metrics_spec_def_t;

static int ocs_metrics_init_inst(ogs_metrics_inst_t **inst, ogs_metrics_spec_t **specs,
        unsigned int len, unsigned int num_labels, const char **labels)
{
    unsigned int i;
    for (i = 0; i < len; i++)
        inst[i] = ogs_metrics_inst_new(specs[i], num_labels, labels);
    return OGS_OK;
}

static int ocs_metrics_free_inst(ogs_metrics_inst_t **inst, unsigned int len)
{
    unsigned int i;
    for (i = 0; i < len; i++)
        ogs_metrics_inst_free(inst[i]);
    memset(inst, 0, sizeof(inst[0]) * len);
    return OGS_OK;
}

static int ocs_metrics_init_spec(ogs_metrics_context_t *ctx,
        ogs_metrics_spec_t **dst, ocs_metrics_spec_def_t *src, unsigned int len)
{
    unsigned int i;
    for (i = 0; i < len; i++) {
        dst[i] = ogs_metrics_spec_new(ctx, src[i].type,
                src[i].name, src[i].description,
                src[i].initial_val, src[i].num_labels, src[i].labels,
                NULL);
    }
    return OGS_OK;
}

/* GLOBAL */
ogs_metrics_spec_t *ocs_metrics_spec_global[_OCS_METR_GLOB_MAX];
ogs_metrics_inst_t *ocs_metrics_inst_global[_OCS_METR_GLOB_MAX];
ocs_metrics_spec_def_t ocs_metrics_spec_def_global[_OCS_METR_GLOB_MAX] = {
    [OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_sessions_active",
        .description = "Number of active OCS sessions",
    },
    [OCS_METR_GLOB_GAUGE_RESERVATIONS_ACTIVE] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_reservations_active",
        .description = "Number of active OCS quota reservations",
    },
    [OCS_METR_GLOB_GAUGE_SUBSCRIBERS_ACTIVE] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_subscribers_active",
        .description = "Number of active OCS subscribers",
    },
    [OCS_METR_GLOB_CTR_CCR_INITIAL] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ccr_initial_total",
        .description = "Total CCR-Initial requests received",
    },
    [OCS_METR_GLOB_CTR_CCR_UPDATE] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ccr_update_total",
        .description = "Total CCR-Update requests received",
    },
    [OCS_METR_GLOB_CTR_CCR_TERMINATE] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ccr_terminate_total",
        .description = "Total CCR-Terminate requests received",
    },
    [OCS_METR_GLOB_CTR_FUI_RETURNED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_fui_returned_total",
        .description = "Total Final-Unit-Indication returned",
    },
    [OCS_METR_GLOB_CTR_IDEMPOTENT_REPLAY] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_idempotent_replay_total",
        .description = "Total idempotent CCA replays",
    },
    /* Ro-specific counters */
    [OCS_METR_GLOB_CTR_RO_CCR_INITIAL] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_ccr_initial_total",
        .description = "Total Ro CCR-Initial requests received",
    },
    [OCS_METR_GLOB_CTR_RO_CCR_UPDATE] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_ccr_update_total",
        .description = "Total Ro CCR-Update requests received",
    },
    [OCS_METR_GLOB_CTR_RO_CCR_TERMINATE] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_ccr_terminate_total",
        .description = "Total Ro CCR-Terminate requests received",
    },
    [OCS_METR_GLOB_CTR_RO_FUI_RETURNED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_fui_returned_total",
        .description = "Total Ro Final-Unit-Indication returned",
    },
    [OCS_METR_GLOB_CTR_RO_CREDIT_LIMIT_REACHED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_credit_limit_reached_total",
        .description = "Total Ro credit limit rejections",
    },
    [OCS_METR_GLOB_CTR_RO_VOICE_SECONDS_GRANTED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_voice_seconds_granted_total",
        .description = "Total voice seconds granted via Ro",
    },
    [OCS_METR_GLOB_CTR_RO_VOICE_SECONDS_USED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_voice_seconds_used_total",
        .description = "Total voice seconds used (debited) via Ro",
    },
    /* Ro-specific gauges */
    [OCS_METR_GLOB_GAUGE_RO_SESSIONS_ACTIVE] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_ro_sessions_active",
        .description = "Number of active Ro sessions",
    },
    [OCS_METR_GLOB_GAUGE_RO_RESERVATIONS_ACTIVE] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_ro_reservations_active",
        .description = "Number of active Ro reservations",
    },
    [OCS_METR_GLOB_GAUGE_RO_VOICE_AVAILABLE] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_ro_voice_available",
        .description = "Total voice seconds available across all subscribers",
    },
    [OCS_METR_GLOB_GAUGE_RO_VOICE_RESERVED] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_ro_voice_reserved",
        .description = "Total voice seconds reserved across all subscribers",
    },
    /* Ro SMS-specific counters */
    [OCS_METR_GLOB_CTR_RO_SMS_CCR_EVENT] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_sms_ccr_event_total",
        .description = "Total SMS Ro CCR-E requests received",
    },
    [OCS_METR_GLOB_CTR_RO_SMS_EVENTS_CHARGED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_sms_events_charged_total",
        .description = "Total SMS events successfully charged",
    },
    [OCS_METR_GLOB_CTR_RO_SMS_CREDIT_LIMIT_REACHED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_sms_credit_limit_reached_total",
        .description = "Total SMS events rejected due to insufficient balance",
    },
    [OCS_METR_GLOB_CTR_RO_SMS_IDEMPOTENT_REPLAY] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_ro_sms_idempotent_replay_total",
        .description = "Total replayed SMS event requests handled idempotently",
    },
    /* Ro SMS-specific gauges */
    [OCS_METR_GLOB_GAUGE_RO_SMS_AVAILABLE] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_ro_sms_available",
        .description = "Current aggregate available SMS events across all subscribers",
    },
    [OCS_METR_GLOB_GAUGE_RO_SMS_USED] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_ro_sms_used",
        .description = "Current aggregate used SMS events across all subscribers",
    },
    /* Session lifecycle counters */
    [OCS_METR_GLOB_CTR_LIFECYCLE_SAFE] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_safe_total",
        .description = "Cumulative SAFE classification count across all lifecycle scans",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_SESSION_ONLY] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_session_only_total",
        .description = "Cumulative SESSION_ONLY classification count across all lifecycle scans",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_BLOCKED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_blocked_total",
        .description = "Cumulative BLOCKED classification count across all lifecycle scans",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_SCAN_TOTAL] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_scan_total",
        .description = "Total lifecycle scans performed",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_CLEANUP_TOTAL] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_cleanup_total",
        .description = "Total successful auto-cleanup operations",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_CLEANUP_FAILED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_cleanup_failed_total",
        .description = "Total failed auto-cleanup operations",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_RECOVERED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_recovered_total",
        .description = "Total interrupted cleanups recovered",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_RELEASED_BYTES] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_released_bytes_total",
        .description = "Total bytes released by lifecycle cleanup",
    },
    /* Session lifecycle orphan reconciliation */
    [OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RECONCILE] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_orphan_reconcile_total",
        .description = "Total orphan reservation reconciliations completed",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RECONCILE_FAILED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_orphan_reconcile_failed_total",
        .description = "Total orphan reservation reconciliation failures",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_ORPHAN_RESERVED_BYTES] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_orphan_reserved_bytes_total",
        .description = "Total bytes of orphaned reservations (audit, not balance credit)",
    },
    /* Session lifecycle gauges */
    [OCS_METR_GLOB_GAUGE_LIFECYCLE_CANDIDATES] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_gy_lifecycle_candidates",
        .description = "Number of stale/very_stale sessions found in last scan",
    },
    [OCS_METR_GLOB_GAUGE_LIFECYCLE_PENDING_CONFIRMATION] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_gy_lifecycle_pending_confirmation",
        .description = "Sessions stale but not yet reaching consecutive confirmation threshold",
    },
    [OCS_METR_GLOB_GAUGE_LIFECYCLE_CONFIRMED_CANDIDATES] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_gy_lifecycle_confirmed_candidates",
        .description = "Sessions reaching consecutive confirmation and eligible for cleanup",
    },
    /* Activation budget counters */
    [OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_ATTEMPTED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_activation_attempted_total",
        .description = "Total activation budget slots consumed (pre-claim)",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_PROCESSED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_activation_processed_total",
        .description = "Total activation budget cleanups completed to EVENT_WRITTEN",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_FAILED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_activation_failed_total",
        .description = "Total activation budget claim failures (entered claim path but failed)",
    },
    [OCS_METR_GLOB_CTR_LIFECYCLE_ACTIVATION_BUDGET_EXHAUSTED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_gy_lifecycle_activation_budget_exhausted_total",
        .description = "Total candidates blocked by activation budget exhaustion",
    },
    /* Reconciliation counters */
    [OCS_METR_GLOB_CTR_RECONCILIATION_RUNS] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_runs_total",
        .description = "Total reconciliation scans performed",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_SUBSCRIBERS_CHECKED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_subscribers_checked_total",
        .description = "Total subscribers checked by reconciliation",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_ANOMALIES] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_anomalies_total",
        .description = "Total anomalies detected by reconciliation",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_WARNING] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_warning_total",
        .description = "Total WARNING anomalies detected",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_ERROR] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_error_total",
        .description = "Total ERROR anomalies detected",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_CRITICAL] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_critical_total",
        .description = "Total CRITICAL anomalies detected",
    },
    /* Global reconciliation scanner counters */
    [OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCANS] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_global_scans_total",
        .description = "Total global reconciliation scans performed",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCAN_FAILURES] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_global_scan_failures_total",
        .description = "Total global reconciliation scan failures",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_GLOBAL_SCAN_SKIPPED] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_global_scan_skipped_total",
        .description = "Total global reconciliation scans skipped (already running)",
    },
    [OCS_METR_GLOB_GAUGE_RECONCILIATION_GLOBAL_SCAN_DURATION] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_reconciliation_global_scan_duration_seconds",
        .description = "Duration of the last global reconciliation scan in seconds",
    },
    [OCS_METR_GLOB_GAUGE_RECONCILIATION_OPEN_ANOMALIES] = {
        .type = OGS_METRICS_METRIC_TYPE_GAUGE,
        .name = "ocs_reconciliation_open_anomalies",
        .description = "Current number of open reconciliation anomalies",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_NEW_ANOMALIES] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_new_anomalies_total",
        .description = "Total new anomalies detected by reconciliation",
    },
    [OCS_METR_GLOB_CTR_RECONCILIATION_RESOLVED_ANOMALIES] = {
        .type = OGS_METRICS_METRIC_TYPE_COUNTER,
        .name = "ocs_reconciliation_resolved_anomalies_total",
        .description = "Total anomalies resolved by reconciliation",
    },
};

int ocs_metrics_init_inst_global(void)
{
    return ocs_metrics_init_inst(ocs_metrics_inst_global, ocs_metrics_spec_global,
                _OCS_METR_GLOB_MAX, 0, NULL);
}

int ocs_metrics_free_inst_global(void)
{
    return ocs_metrics_free_inst(ocs_metrics_inst_global, _OCS_METR_GLOB_MAX);
}

void ocs_metrics_init(void)
{
    ogs_metrics_context_t *ctx = ogs_metrics_self();
    ogs_metrics_context_init();

    ocs_metrics_init_spec(ctx, ocs_metrics_spec_global,
            ocs_metrics_spec_def_global, _OCS_METR_GLOB_MAX);

    ocs_metrics_init_inst_global();
}

void ocs_metrics_final(void)
{
    ogs_metrics_context_final();
}

/*
 * Update gauge metrics from MongoDB.
 * Queries active session, reservation, and subscriber counts.
 * Safe to call from a timer callback.
 */
void ocs_metrics_update_gauges_from_db(void)
{
    int64_t count = 0;

    if (ocs_db_count_active_sessions(&count) == OGS_OK)
        ocs_metrics_inst_global_set(OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE,
                (int)count);

    if (ocs_db_count_active_reservations(&count) == OGS_OK)
        ocs_metrics_inst_global_set(OCS_METR_GLOB_GAUGE_RESERVATIONS_ACTIVE,
                (int)count);

    if (ocs_db_count_active_subscribers(&count) == OGS_OK)
        ocs_metrics_inst_global_set(OCS_METR_GLOB_GAUGE_SUBSCRIBERS_ACTIVE,
                (int)count);

    /* Ro-specific gauges */
    if (ocs_db_count_active_ro_sessions(&count) == OGS_OK)
        ocs_metrics_inst_global_set(OCS_METR_GLOB_GAUGE_RO_SESSIONS_ACTIVE,
                (int)count);

    if (ocs_db_count_active_ro_reservations(&count) == OGS_OK)
        ocs_metrics_inst_global_set(OCS_METR_GLOB_GAUGE_RO_RESERVATIONS_ACTIVE,
                (int)count);

    {
        int64_t voice_avail = 0, voice_res = 0;
        if (ocs_db_get_voice_balance_summary(&voice_avail, &voice_res) == OGS_OK) {
            ocs_metrics_inst_global_set(
                    OCS_METR_GLOB_GAUGE_RO_VOICE_AVAILABLE, (int)voice_avail);
            ocs_metrics_inst_global_set(
                    OCS_METR_GLOB_GAUGE_RO_VOICE_RESERVED, (int)voice_res);
        }
    }

    {
        int64_t sms_avail = 0, sms_used = 0;
        if (ocs_db_get_sms_balance_summary(&sms_avail, &sms_used) == OGS_OK) {
            ocs_metrics_inst_global_set(
                    OCS_METR_GLOB_GAUGE_RO_SMS_AVAILABLE, (int)sms_avail);
            ocs_metrics_inst_global_set(
                    OCS_METR_GLOB_GAUGE_RO_SMS_USED, (int)sms_used);
        }
    }
}

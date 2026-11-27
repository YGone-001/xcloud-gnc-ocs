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
 * Operator Repair Review Workflow
 *
 * Provides operator-facing dry-run review of repair plans.
 * Generated on-the-fly from anomaly + repair engine (stateless).
 *
 * Production apply remains DISABLED in Phase 34.7.
 */

#ifndef OCS_REPAIR_REVIEW_H
#define OCS_REPAIR_REVIEW_H

#include "repair-engine.h"
#include "reconciliation.h"
#include "reconciliation-history.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Review recommendation.
 * Derived from (confidence, exec_safety, automatic/manual_allowed,
 * app_mode, production state, target freshness).
 */
typedef enum ocs_review_recommendation_e {
    OCS_REVIEW_AUTO_ELIGIBLE = 0,
    OCS_REVIEW_MANUAL_REVIEW_REQUIRED,
    OCS_REVIEW_NO_SAFE_REPAIR,
    OCS_REVIEW_STALE_PLAN,
    OCS_REVIEW_MODE_UNSUPPORTED,
    OCS_REVIEW_PRODUCTION_BLOCKED,
} ocs_review_recommendation_t;

/*
 * Review decision state.
 */
typedef enum ocs_review_state_e {
    OCS_REVIEW_PENDING = 0,
    OCS_REVIEW_APPROVED,
    OCS_REVIEW_REJECTED,
    OCS_REVIEW_EXPIRED,
    OCS_REVIEW_STALE,
} ocs_review_state_t;

/*
 * Maximum blocked reasons per review.
 */
#define OCS_REVIEW_MAX_BLOCKED_REASONS 16

/*
 * Repair review — operator-facing view of a repair plan.
 * Stateless: generated on-the-fly, not persisted by default.
 */
typedef struct ocs_repair_review_s {
    /* Identity */
    char review_id[65];                 /* SHA-256(anomaly_id + repair_operation_id) */
    char anomaly_id[65];
    char repair_operation_id[65];

    /* Subscriber */
    char imsi[16];
    ocs_recon_anomaly_type_t anomaly_type;
    char anomaly_type_name[64];

    /* Anomaly state */
    ocs_recon_severity_t anomaly_severity;
    ocs_recon_anomaly_status_t anomaly_status;

    /* Evidence */
    char evidence_summary[512];
    char evidence_details[4096];
    char authority_source[128];
    ocs_repair_confidence_t evidence_confidence;
    ocs_repair_exec_safety_t execution_safety;

    /* Proposed action */
    ocs_repair_action_type_t proposed_action;
    ocs_repair_app_mode_t application_mode;
    char target_collection[64];
    char target_document_id[256];
    char expected_before[4096];
    char desired_after[4096];

    /* Eligibility */
    bool automatic_allowed;
    bool manual_allowed;
    ocs_review_recommendation_t recommendation;

    /* Blocked reasons */
    int blocked_reason_count;
    char blocked_reasons[OCS_REVIEW_MAX_BLOCKED_REASONS][128];

    /* Review state */
    ocs_review_state_t state;
    char created_at[32];
    char evidence_fingerprint[65];      /* SHA-256 of key evidence fields */

    /* Decision metadata (filled on approve/reject) */
    char reviewer[64];
    char decision_at[32];
    char decision_reason[256];
} ocs_repair_review_t;

/*
 * Generate a repair review for an anomaly.
 * Looks up anomaly from reconciliation history, generates plan,
 * evaluates eligibility, and populates review.
 *
 * Does NOT write to any collection (stateless).
 * Returns OGS_OK if review generated, OGS_ERROR if anomaly not found.
 */
int ocs_repair_review_generate(const char *anomaly_id,
        ocs_repair_review_t *review);

/*
 * Generate a repair review from a known anomaly history entry.
 * Use when anomaly data is already in memory.
 */
int ocs_repair_review_generate_from_anomaly(
        const ocs_recon_anomaly_history_t *anomaly,
        ocs_repair_review_t *review);

/*
 * Generate a review from explicit plan properties (for testing).
 * Bypasses anomaly lookup — directly constructs review from plan fields.
 */
int ocs_repair_review_generate_from_plan(
        ocs_repair_action_type_t action_type,
        ocs_repair_confidence_t confidence,
        ocs_repair_exec_safety_t exec_safety,
        ocs_repair_app_mode_t app_mode,
        bool automatic_allowed,
        bool manual_allowed,
        const char *target_collection,
        const char *target_document_id,
        ocs_repair_review_t *review);

/*
 * Approve a pending review.
 * Checks: state == PENDING, recommendation allows approval,
 * evidence freshness, target freshness.
 *
 * Does NOT execute business mutation.
 * Returns OGS_OK on success, OGS_ERROR if approval not allowed.
 * *blocked_reason receives human-readable explanation on failure.
 */
int ocs_repair_review_approve(ocs_repair_review_t *review,
        const char *reviewer, const char *reason,
        char *blocked_reason, size_t blocked_reason_len);

/*
 * Reject a pending review.
 * Returns OGS_OK on success.
 */
int ocs_repair_review_reject(ocs_repair_review_t *review,
        const char *reviewer, const char *reason);

/*
 * Format review as human-readable text.
 * Returns bytes written (excluding NUL), or 0 on error.
 */
size_t ocs_repair_review_format(const ocs_repair_review_t *review,
        char *buf, size_t buflen);

/*
 * Format review as JSON.
 * Returns bytes written (excluding NUL), or 0 on error.
 */
size_t ocs_repair_review_json(const ocs_repair_review_t *review,
        char *buf, size_t buflen);

/*
 * Human-readable names.
 */
const char *ocs_review_recommendation_name(ocs_review_recommendation_t r);
const char *ocs_review_state_name(ocs_review_state_t s);

/*
 * HTTP endpoint handler.
 * Query: ?anomaly-id=<id> or ?imsi=<imsi>
 * Returns JSON review(s).
 */
struct MHD_Connection;
size_t ocs_dump_repair_review(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size);

#ifdef __cplusplus
}
#endif

#endif /* OCS_REPAIR_REVIEW_H */

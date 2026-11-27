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
 * Stateless review generation from anomaly + repair engine.
 * Production apply remains DISABLED in Phase 34.7.
 */

#include "repair-review.h"
#include "ocs-context.h"
#include "ocs-db.h"

#include "ogs-dbi.h"
#include <mongoc/mongoc.h>
#include <openssl/sha.h>
#include <microhttpd.h>

#include "sbi/openapi/external/cJSON.h"

/* ---- helpers ---- */

static void sha256_hex(const char *input, char *output, size_t output_len)
{
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)input, strlen(input), hash);
    for (int i = 0; i < SHA256_DIGEST_LENGTH && (size_t)(i * 2 + 2) < output_len; i++)
        snprintf(output + i * 2, 3, "%02x", hash[i]);
    output[64] = '\0';
}

static void iso8601_now(char *buf, size_t len)
{
    time_t now;
    struct tm tm;
    time(&now);
    ogs_localtime(now, &tm);
    ogs_strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* Add a blocked reason to the review. */
static void add_blocked_reason(ocs_repair_review_t *review, const char *reason)
{
    if (review->blocked_reason_count >= OCS_REVIEW_MAX_BLOCKED_REASONS)
        return;
    strncpy(review->blocked_reasons[review->blocked_reason_count],
            reason, 127);
    review->blocked_reasons[review->blocked_reason_count][127] = '\0';
    review->blocked_reason_count++;
}

/* Build evidence summary from anomaly history. */
static void build_evidence_summary(const ocs_recon_anomaly_history_t *anomaly,
        char *summary, size_t len)
{
    snprintf(summary, len, "anomaly_type=%s imsi=%s status=%s obs=%d",
            ocs_recon_anomaly_type_name(anomaly->type),
            anomaly->imsi,
            ocs_recon_anomaly_status_name(anomaly->status),
            anomaly->observation_count);
}

/* Build evidence details from anomaly history. */
static void build_evidence_details(const ocs_recon_anomaly_history_t *anomaly,
        char *details, size_t len)
{
    snprintf(details, len,
            "anomaly_id=%s\n"
            "type=%s\n"
            "severity_base=%s\n"
            "severity_effective=%s\n"
            "stabilization=%s\n"
            "imsi=%s\n"
            "session_id=%s\n"
            "reservation_id=%s\n"
            "extra_key=%s\n"
            "status=%s\n"
            "age_seconds=%lld\n"
            "observation_count=%d\n"
            "consecutive_scans=%d\n"
            "first_seen=%s\n"
            "last_seen=%s\n"
            "first_scan=%s\n"
            "last_scan=%s",
            anomaly->anomaly_id,
            ocs_recon_anomaly_type_name(anomaly->type),
            ocs_recon_severity_name(anomaly->severity_base),
            ocs_recon_severity_name(anomaly->severity_effective),
            ocs_recon_stabilization_state_name(anomaly->stabilization_state),
            anomaly->imsi,
            anomaly->session_id[0] ? anomaly->session_id : "(none)",
            anomaly->reservation_id[0] ? anomaly->reservation_id : "(none)",
            anomaly->extra_key[0] ? anomaly->extra_key : "(none)",
            ocs_recon_anomaly_status_name(anomaly->status),
            (long long)anomaly->age_seconds,
            anomaly->observation_count,
            anomaly->consecutive_scans,
            anomaly->first_seen_at[0] ? anomaly->first_seen_at : "(none)",
            anomaly->last_seen_at[0] ? anomaly->last_seen_at : "(none)",
            anomaly->first_scan_id[0] ? anomaly->first_scan_id : "(none)",
            anomaly->last_scan_id[0] ? anomaly->last_scan_id : "(none)");
}

/* Determine authority source description. */
static void determine_authority(ocs_recon_anomaly_type_t type,
        char *authority, size_t len)
{
    switch (type) {
    case OCS_ANOMALY_RO_SMS_BALANCE_USAGE_MISMATCH:
    case OCS_ANOMALY_RO_SMS_BALANCE_INVARIANT_VIOLATION:
    case OCS_ANOMALY_RO_VOICE_BALANCE_USAGE_MISMATCH:
    case OCS_ANOMALY_RO_VOICE_BALANCE_INVARIANT_VIOLATION:
    case OCS_ANOMALY_BALANCE_ACCOUNTING_MISMATCH:
    case OCS_ANOMALY_BALANCE_RESERVED_MISMATCH:
    case OCS_ANOMALY_BALANCE_AVAILABLE_MISMATCH:
        snprintf(authority, len, "ocs_balances (authoritative) + ocs_usage_records (partial, NOT_GUARANTEED_FOR_HISTORICAL_DATA)");
        break;
    case OCS_ANOMALY_RO_VOICE_RESERVED_AGGREGATE_MISMATCH:
        snprintf(authority, len, "ocs_balances.voice_reserved vs SUM(ocs_reservations.current_reservation)");
        break;
    case OCS_ANOMALY_RO_VOICE_SESSION_USAGE_MISMATCH:
    case OCS_ANOMALY_RO_VOICE_CLOSED_SESSION_MISSING_TERMINATION_USAGE:
    case OCS_ANOMALY_RO_VOICE_SESSION_WITHOUT_INITIAL_RESERVATION:
        snprintf(authority, len, "ocs_sessions + ocs_usage_records (partial)");
        break;
    default:
        snprintf(authority, len, "reconciliation engine (read-only)");
        break;
    }
}

/* ---- recommendation model ---- */

/*
 * Derive recommendation from plan properties.
 * This is the unified eligibility model — NOT per-anomaly hardcoding.
 *
 * Phase 34.5 frozen rules (authoritative):
 *
 *   AUTO_ELIGIBLE ONLY IF:
 *     confidence == PROVEN
 *     AND execution_safety == SAFE_AUTOMATIC
 *     AND application_mode == CAS_SINGLE_DOCUMENT
 *     AND automatic_allowed == true
 *
 *   MANUAL_REVIEW_REQUIRED IF:
 *     confidence in {PROVEN, HIGH_CONFIDENCE}
 *     AND execution_safety == SAFE_MANUAL
 *     AND manual_allowed == true
 *
 *   NO_SAFE_REPAIR IF:
 *     confidence == AMBIGUOUS or UNSAFE
 *     or execution_safety == NOT_SAFE
 *     or proposed_action == NO_SAFE_REPAIR
 *
 *   HIGH_CONFIDENCE MUST NEVER be AUTO_ELIGIBLE.
 *   automatic_allowed=false alone must NOT imply manual repair.
 */
static ocs_review_recommendation_t derive_recommendation(
        const ocs_repair_plan_t *plan,
        bool production_env,
        ocs_repair_review_t *review)
{
    /* Layer 1: No safe repair exists */
    if (plan->action_type == OCS_REPAIR_ACTION_NO_SAFE_REPAIR) {
        add_blocked_reason(review, "NO_SAFE_REPAIR_AVAILABLE");
        if (plan->confidence == OCS_REPAIR_CONFIDENCE_AMBIGUOUS ||
            plan->confidence == OCS_REPAIR_CONFIDENCE_UNSAFE) {
            add_blocked_reason(review, "AUTHORITY_NONE_PROVEN");
            if (plan->confidence == OCS_REPAIR_CONFIDENCE_AMBIGUOUS)
                add_blocked_reason(review, "HISTORICAL_LEDGER_INCOMPLETE");
        }
        if (plan->exec_safety == OCS_REPAIR_EXEC_NOT_SAFE) {
            add_blocked_reason(review, "EXECUTION_NOT_SAFE");
        }
        return OCS_REVIEW_NO_SAFE_REPAIR;
    }

    /* Layer 2: Application mode unsupported */
    if (plan->app_mode != OCS_REPAIR_APP_CAS_SINGLE) {
        add_blocked_reason(review, "APPLICATION_MODE_UNSUPPORTED");
        return OCS_REVIEW_MODE_UNSUPPORTED;
    }

    /* Layer 3: Confidence rejection — AMBIGUOUS/UNSAFE only */
    if (plan->confidence == OCS_REPAIR_CONFIDENCE_AMBIGUOUS ||
        plan->confidence == OCS_REPAIR_CONFIDENCE_UNSAFE) {
        add_blocked_reason(review, "AUTHORITY_NONE_PROVEN");
        if (plan->confidence == OCS_REPAIR_CONFIDENCE_AMBIGUOUS)
            add_blocked_reason(review, "HISTORICAL_LEDGER_INCOMPLETE");
        return OCS_REVIEW_NO_SAFE_REPAIR;
    }

    /* Layer 4: Execution safety rejection */
    if (plan->exec_safety == OCS_REPAIR_EXEC_NOT_SAFE) {
        add_blocked_reason(review, "EXECUTION_NOT_SAFE");
        return OCS_REVIEW_NO_SAFE_REPAIR;
    }

    /* Layer 5: No executable path at all */
    if (!plan->automatic_allowed && !plan->manual_allowed) {
        add_blocked_reason(review, "AUTOMATIC_NOT_ALLOWED");
        add_blocked_reason(review, "MANUAL_NOT_ALLOWED");
        return OCS_REVIEW_NO_SAFE_REPAIR;
    }

    /* Layer 6: Auto-eligible path — PROVEN ONLY */
    if (plan->confidence == OCS_REPAIR_CONFIDENCE_PROVEN &&
        plan->exec_safety == OCS_REPAIR_EXEC_SAFE_AUTO &&
        plan->automatic_allowed &&
        plan->app_mode == OCS_REPAIR_APP_CAS_SINGLE) {
        /* Production guard */
        if (production_env) {
            add_blocked_reason(review, "PRODUCTION_APPLY_DISABLED");
            return OCS_REVIEW_PRODUCTION_BLOCKED;
        }
        return OCS_REVIEW_AUTO_ELIGIBLE;
    }

    /* Layer 7: Manual path (PROVEN or HIGH + SAFE_MANUAL + manual_allowed) */
    if ((plan->confidence == OCS_REPAIR_CONFIDENCE_PROVEN ||
         plan->confidence == OCS_REPAIR_CONFIDENCE_HIGH) &&
        plan->exec_safety == OCS_REPAIR_EXEC_SAFE_MANUAL) {
        if (!plan->manual_allowed) {
            add_blocked_reason(review, "MANUAL_NOT_ALLOWED");
            return OCS_REVIEW_NO_SAFE_REPAIR;
        }
        if (!plan->automatic_allowed)
            add_blocked_reason(review, "AUTOMATIC_NOT_ALLOWED");
        return OCS_REVIEW_MANUAL_REVIEW_REQUIRED;
    }

    /* Layer 8: HIGH_CONFIDENCE + SAFE_AUTO → NOT auto-eligible */
    if (plan->confidence == OCS_REPAIR_CONFIDENCE_HIGH &&
        plan->exec_safety == OCS_REPAIR_EXEC_SAFE_AUTO) {
        add_blocked_reason(review, "HIGH_CONFIDENCE_INSUFFICIENT_FOR_AUTO");
        if (plan->manual_allowed)
            return OCS_REVIEW_MANUAL_REVIEW_REQUIRED;
        add_blocked_reason(review, "MANUAL_NOT_ALLOWED");
        return OCS_REVIEW_NO_SAFE_REPAIR;
    }

    /* Fallback */
    if (!plan->automatic_allowed)
        add_blocked_reason(review, "AUTOMATIC_NOT_ALLOWED");
    return OCS_REVIEW_MANUAL_REVIEW_REQUIRED;
}

/* ---- public API ---- */

int ocs_repair_review_generate_from_anomaly(
        const ocs_recon_anomaly_history_t *anomaly,
        ocs_repair_review_t *review)
{
    if (!anomaly || !review)
        return OGS_ERROR;

    memset(review, 0, sizeof(*review));

    /* Generate plan from anomaly */
    ocs_repair_plan_t plan;
    int plan_rc = ocs_repair_generate_plan(anomaly, &plan);

    /* Copy identity */
    strncpy(review->anomaly_id, anomaly->anomaly_id, 63);
    review->anomaly_id[63] = '\0';
    memcpy(review->imsi, anomaly->imsi, 15);
    review->imsi[15] = '\0';
    review->anomaly_type = anomaly->type;
    strncpy(review->anomaly_type_name,
            ocs_recon_anomaly_type_name(anomaly->type), 62);
    review->anomaly_type_name[63] = '\0';
    review->anomaly_severity = anomaly->severity_effective;
    review->anomaly_status = anomaly->status;

    /* If plan generation failed (NO_SAFE_REPAIR action type),
     * fill review with safe defaults — no executable plan. */
    if (plan_rc != OGS_OK) {
        review->repair_operation_id[0] = '\0';
        build_evidence_summary(anomaly,
                review->evidence_summary, sizeof(review->evidence_summary));
        build_evidence_details(anomaly,
                review->evidence_details, sizeof(review->evidence_details));
        determine_authority(anomaly->type,
                review->authority_source, sizeof(review->authority_source));

        /* Phase 34.5 frozen: no safe repair = AMBIGUOUS + NOT_SAFE */
        plan.action_type = OCS_REPAIR_ACTION_NO_SAFE_REPAIR;
        plan.confidence = OCS_REPAIR_CONFIDENCE_AMBIGUOUS;
        plan.exec_safety = OCS_REPAIR_EXEC_NOT_SAFE;
        plan.automatic_allowed = false;
        plan.manual_allowed = false;
        plan.app_mode = OCS_REPAIR_APP_CAS_SINGLE;

        review->evidence_confidence = plan.confidence;
        review->execution_safety = plan.exec_safety;
        review->proposed_action = plan.action_type;
        review->application_mode = plan.app_mode;
        review->target_collection[0] = '\0';
        review->target_document_id[0] = '\0';
        review->expected_before[0] = '\0';
        review->desired_after[0] = '\0';
        review->automatic_allowed = plan.automatic_allowed;
        review->manual_allowed = plan.manual_allowed;

        /* Derive recommendation */
        bool production_env = !ocs_repair_is_apply_allowed();
        review->recommendation = derive_recommendation(
                &plan, production_env, review);

        /* Compute review_id */
        char id_input[130];
        snprintf(id_input, sizeof(id_input), "%s|no-safe-plan",
                review->anomaly_id);
        sha256_hex(id_input, review->review_id, sizeof(review->review_id));

        /* Evidence fingerprint */
        char fp_input[8192];
        snprintf(fp_input, sizeof(fp_input), "%s|%s|%s|%d|%d|%lld",
                anomaly->anomaly_id,
                anomaly->imsi,
                anomaly->session_id,
                (int)anomaly->status,
                anomaly->observation_count,
                (long long)anomaly->age_seconds);
        sha256_hex(fp_input, review->evidence_fingerprint,
                sizeof(review->evidence_fingerprint));

        review->state = OCS_REVIEW_PENDING;
        iso8601_now(review->created_at, sizeof(review->created_at));
        return OGS_OK;
    }

    /* Copy plan identity */
    strncpy(review->repair_operation_id,
            plan.repair_operation_id, 63);
    review->repair_operation_id[64] = '\0';

    /* Evidence */
    build_evidence_summary(anomaly,
            review->evidence_summary, sizeof(review->evidence_summary));
    build_evidence_details(anomaly,
            review->evidence_details, sizeof(review->evidence_details));
    determine_authority(anomaly->type,
            review->authority_source, sizeof(review->authority_source));

    /* Confidence and safety from plan */
    review->evidence_confidence = plan.confidence;
    review->execution_safety = plan.exec_safety;

    /* Proposed action */
    review->proposed_action = plan.action_type;
    review->application_mode = plan.app_mode;
    ogs_cpystrn(review->target_collection, plan.target.collection,
            sizeof(review->target_collection));
    ogs_cpystrn(review->target_document_id, plan.target.document_id,
            sizeof(review->target_document_id));
    strncpy(review->expected_before, plan.expected_before, 4095);
    review->expected_before[4095] = '\0';
    strncpy(review->desired_after, plan.desired_after, 4095);
    review->desired_after[4095] = '\0';

    /* Eligibility */
    review->automatic_allowed = plan.automatic_allowed;
    review->manual_allowed = plan.manual_allowed;

    /* Derive recommendation */
    bool production_env = !ocs_repair_is_apply_allowed();
    review->recommendation = derive_recommendation(
            &plan, production_env, review);

    /* Compute review_id */
    char id_input[130];
    snprintf(id_input, sizeof(id_input), "%s|%s",
            review->anomaly_id, review->repair_operation_id);
    sha256_hex(id_input, review->review_id, sizeof(review->review_id));

    /* Evidence fingerprint */
    char fp_input[8192];
    snprintf(fp_input, sizeof(fp_input), "%s|%s|%s|%d|%d|%lld",
            anomaly->anomaly_id,
            anomaly->imsi,
            anomaly->session_id,
            (int)anomaly->status,
            anomaly->observation_count,
            (long long)anomaly->age_seconds);
    sha256_hex(fp_input, review->evidence_fingerprint,
            sizeof(review->evidence_fingerprint));

    /* State */
    review->state = OCS_REVIEW_PENDING;
    iso8601_now(review->created_at, sizeof(review->created_at));

    return OGS_OK;
}

int ocs_repair_review_generate(const char *anomaly_id,
        ocs_repair_review_t *review)
{
    if (!anomaly_id || !anomaly_id[0] || !review)
        return OGS_ERROR;

    /* Look up anomaly from reconciliation history */
    ocs_recon_anomaly_history_t anomaly;
    int rc = ocs_recon_history_get_by_anomaly_id(anomaly_id, &anomaly);
    if (rc != OGS_OK) {
        ogs_warn("[review] Anomaly not found: %s", anomaly_id);
        return OGS_ERROR;
    }

    return ocs_repair_review_generate_from_anomaly(&anomaly, review);
}

int ocs_repair_review_generate_from_plan(
        ocs_repair_action_type_t action_type,
        ocs_repair_confidence_t confidence,
        ocs_repair_exec_safety_t exec_safety,
        ocs_repair_app_mode_t app_mode,
        bool automatic_allowed,
        bool manual_allowed,
        const char *target_collection,
        const char *target_document_id,
        ocs_repair_review_t *review)
{
    if (!review) return OGS_ERROR;
    memset(review, 0, sizeof(*review));

    /* Build a synthetic plan */
    ocs_repair_plan_t plan;
    memset(&plan, 0, sizeof(plan));
    plan.action_type = action_type;
    plan.confidence = confidence;
    plan.exec_safety = exec_safety;
    plan.app_mode = app_mode;
    plan.automatic_allowed = automatic_allowed;
    plan.manual_allowed = manual_allowed;
    if (target_collection)
        strncpy(plan.target.collection, target_collection, 63);
    if (target_document_id)
        strncpy(plan.target.document_id, target_document_id, 255);

    /* Set synthetic identity */
    strncpy(review->anomaly_id, "synthetic-test-anomaly", 63);
    review->anomaly_id[63] = '\0';
    memcpy(review->imsi, "999000000000001", 15);
    review->imsi[15] = '\0';
    review->anomaly_type = 0;
    strncpy(review->anomaly_type_name, "SYNTHETIC_TEST", 62);
    review->anomaly_type_name[63] = '\0';
    review->anomaly_severity = OCS_RECON_WARNING;
    review->anomaly_status = OCS_RECON_ANOMALY_OPEN;

    /* Copy plan properties */
    review->evidence_confidence = plan.confidence;
    review->execution_safety = plan.exec_safety;
    review->proposed_action = plan.action_type;
    review->application_mode = plan.app_mode;
    review->automatic_allowed = plan.automatic_allowed;
    review->manual_allowed = plan.manual_allowed;
    ogs_cpystrn(review->target_collection, plan.target.collection,
            sizeof(review->target_collection));
    ogs_cpystrn(review->target_document_id, plan.target.document_id,
            sizeof(review->target_document_id));

    /* Derive recommendation */
    bool production_env = !ocs_repair_is_apply_allowed();
    review->recommendation = derive_recommendation(
            &plan, production_env, review);

    /* Compute review_id */
    char id_input[130];
    snprintf(id_input, sizeof(id_input), "synthetic|%d|%d|%d",
            (int)action_type, (int)confidence, (int)exec_safety);
    sha256_hex(id_input, review->review_id, sizeof(review->review_id));

    /* Evidence fingerprint */
    sha256_hex("synthetic-fingerprint",
            review->evidence_fingerprint,
            sizeof(review->evidence_fingerprint));

    /* State */
    review->state = OCS_REVIEW_PENDING;
    iso8601_now(review->created_at, sizeof(review->created_at));

    return OGS_OK;
}

int ocs_repair_review_approve(ocs_repair_review_t *review,
        const char *reviewer, const char *reason,
        char *blocked_reason, size_t blocked_reason_len)
{
    if (!review)
        return OGS_ERROR;

    if (blocked_reason && blocked_reason_len > 0)
        blocked_reason[0] = '\0';

    /* Check state */
    if (review->state != OCS_REVIEW_PENDING) {
        if (blocked_reason)
            snprintf(blocked_reason, blocked_reason_len,
                    "REVIEW_NOT_PENDING (current=%s)",
                    ocs_review_state_name(review->state));
        return OGS_ERROR;
    }

    /* Check recommendation allows approval */
    if (review->recommendation == OCS_REVIEW_NO_SAFE_REPAIR) {
        if (blocked_reason)
            snprintf(blocked_reason, blocked_reason_len,
                    "REVIEW_APPROVAL_NOT_ALLOWED: recommendation=%s",
                    ocs_review_recommendation_name(review->recommendation));
        return OGS_ERROR;
    }

    if (review->recommendation == OCS_REVIEW_MANUAL_REVIEW_REQUIRED &&
        !review->manual_allowed) {
        if (blocked_reason)
            snprintf(blocked_reason, blocked_reason_len,
                    "REVIEW_APPROVAL_NOT_ALLOWED: manual_allowed=false");
        return OGS_ERROR;
    }

    /* Re-check evidence freshness */
    ocs_recon_anomaly_history_t current_anomaly;
    if (ocs_recon_history_get_by_anomaly_id(
            review->anomaly_id, &current_anomaly) == OGS_OK) {
        char fp_input[8192];
        char current_fp[65];
        snprintf(fp_input, sizeof(fp_input), "%s|%s|%s|%d|%d|%lld",
                current_anomaly.anomaly_id,
                current_anomaly.imsi,
                current_anomaly.session_id,
                (int)current_anomaly.status,
                current_anomaly.observation_count,
                (long long)current_anomaly.age_seconds);
        sha256_hex(fp_input, current_fp, sizeof(current_fp));

        if (strcmp(current_fp, review->evidence_fingerprint) != 0) {
            review->state = OCS_REVIEW_STALE;
            if (blocked_reason)
                snprintf(blocked_reason, blocked_reason_len,
                        "STALE_REVIEW: evidence changed since review generation");
            return OGS_ERROR;
        }
    }

    /* Approve */
    review->state = OCS_REVIEW_APPROVED;
    if (reviewer)
        strncpy(review->reviewer, reviewer, 63);
    if (reason)
        strncpy(review->decision_reason, reason, 255);
    iso8601_now(review->decision_at, sizeof(review->decision_at));

    ogs_info("[review] Review %s APPROVED by %s",
            review->review_id, reviewer ? reviewer : "(unknown)");

    return OGS_OK;
}

int ocs_repair_review_reject(ocs_repair_review_t *review,
        const char *reviewer, const char *reason)
{
    if (!review)
        return OGS_ERROR;

    if (review->state != OCS_REVIEW_PENDING) {
        ogs_warn("[review] Cannot reject: state=%s",
                ocs_review_state_name(review->state));
        return OGS_ERROR;
    }

    review->state = OCS_REVIEW_REJECTED;
    if (reviewer)
        strncpy(review->reviewer, reviewer, 63);
    if (reason)
        strncpy(review->decision_reason, reason, 255);
    iso8601_now(review->decision_at, sizeof(review->decision_at));

    ogs_info("[review] Review %s REJECTED by %s",
            review->review_id, reviewer ? reviewer : "(unknown)");

    return OGS_OK;
}

/* ---- formatting ---- */

size_t ocs_repair_review_format(const ocs_repair_review_t *review,
        char *buf, size_t buflen)
{
    if (!review || !buf || buflen == 0)
        return 0;

    int n = snprintf(buf, buflen,
            "═══════════════════════════════════════════════\n"
            " REPAIR REVIEW\n"
            "═══════════════════════════════════════════════\n"
            " Review ID:       %s\n"
            " Anomaly ID:      %s\n"
            " Operation ID:    %s\n"
            " IMSI:            %s\n"
            " Anomaly Type:    %s\n"
            " Severity:        %s\n"
            " Status:          %s\n"
            "\n"
            " EVIDENCE\n"
            " ────────\n"
            " Summary:         %s\n"
            " Authority:       %s\n"
            " Confidence:      %s\n"
            " Exec Safety:     %s\n"
            "\n"
            " PROPOSED ACTION\n"
            " ────────────────\n"
            " Action:          %s\n"
            " App Mode:        %s\n"
            " Target:          %s.%s\n"
            " Before:          %.80s%s\n"
            " After:           %.80s%s\n"
            "\n"
            " ELIGIBILITY\n"
            " ───────────\n"
            " Auto allowed:    %s\n"
            " Manual allowed:  %s\n",
            review->review_id,
            review->anomaly_id,
            review->repair_operation_id,
            review->imsi,
            review->anomaly_type_name,
            ocs_recon_severity_name(review->anomaly_severity),
            ocs_recon_anomaly_status_name(review->anomaly_status),
            review->evidence_summary,
            review->authority_source,
            ocs_repair_confidence_name(review->evidence_confidence),
            ocs_repair_exec_safety_name(review->execution_safety),
            ocs_repair_action_type_name(review->proposed_action),
            ocs_repair_app_mode_name(review->application_mode),
            review->target_collection[0] ? review->target_collection : "(none)",
            review->target_document_id[0] ? review->target_document_id : "",
            review->expected_before[0] ? review->expected_before : "(none)",
            strlen(review->expected_before) > 80 ? "..." : "",
            review->desired_after[0] ? review->desired_after : "(none)",
            strlen(review->desired_after) > 80 ? "..." : "",
            review->automatic_allowed ? "true" : "false",
            review->manual_allowed ? "true" : "false");

    /* Blocked reasons */
    if (review->blocked_reason_count > 0) {
        n += snprintf(buf + n, buflen - n,
                "\n"
                " BLOCKERS\n"
                " ────────\n");
        for (int i = 0; i < review->blocked_reason_count && n < (int)buflen; i++)
            n += snprintf(buf + n, buflen - n,
                    " %d. %s\n", i + 1, review->blocked_reasons[i]);
    }

    /* Recommendation and state */
    n += snprintf(buf + n, buflen - n,
            "\n"
            " RECOMMENDATION:  %s\n"
            " Review State:    %s\n",
            ocs_review_recommendation_name(review->recommendation),
            ocs_review_state_name(review->state));

    /* Decision metadata if decided */
    if (review->state == OCS_REVIEW_APPROVED ||
        review->state == OCS_REVIEW_REJECTED) {
        n += snprintf(buf + n, buflen - n,
                " Reviewer:        %s\n"
                " Decision At:     %s\n"
                " Reason:          %s\n",
                review->reviewer[0] ? review->reviewer : "(unknown)",
                review->decision_at,
                review->decision_reason[0] ? review->decision_reason : "(none)");
    }

    n += snprintf(buf + n, buflen - n,
            "═══════════════════════════════════════════════\n");

    return (size_t)(n > 0 ? n : 0);
}

size_t ocs_repair_review_json(const ocs_repair_review_t *review,
        char *buf, size_t buflen)
{
    if (!review || !buf || buflen == 0)
        return 0;

    cJSON *json = cJSON_CreateObject();
    if (!json) return 0;

    cJSON_AddStringToObject(json, "review_id", review->review_id);
    cJSON_AddStringToObject(json, "anomaly_id", review->anomaly_id);
    cJSON_AddStringToObject(json, "repair_operation_id",
            review->repair_operation_id);
    cJSON_AddStringToObject(json, "imsi", review->imsi);
    cJSON_AddStringToObject(json, "anomaly_type", review->anomaly_type_name);
    cJSON_AddStringToObject(json, "severity",
            ocs_recon_severity_name(review->anomaly_severity));
    cJSON_AddStringToObject(json, "anomaly_status",
            ocs_recon_anomaly_status_name(review->anomaly_status));

    /* Evidence */
    cJSON *evidence = cJSON_AddObjectToObject(json, "evidence");
    cJSON_AddStringToObject(evidence, "summary", review->evidence_summary);
    cJSON_AddStringToObject(evidence, "authority", review->authority_source);
    cJSON_AddStringToObject(evidence, "confidence",
            ocs_repair_confidence_name(review->evidence_confidence));
    cJSON_AddStringToObject(evidence, "exec_safety",
            ocs_repair_exec_safety_name(review->execution_safety));

    /* Proposed action */
    cJSON *action = cJSON_AddObjectToObject(json, "proposed_action");
    cJSON_AddStringToObject(action, "action_type",
            ocs_repair_action_type_name(review->proposed_action));
    cJSON_AddStringToObject(action, "app_mode",
            ocs_repair_app_mode_name(review->application_mode));
    cJSON_AddStringToObject(action, "target_collection",
            review->target_collection);
    cJSON_AddStringToObject(action, "target_document_id",
            review->target_document_id);
    if (review->expected_before[0])
        cJSON_AddStringToObject(action, "expected_before",
                review->expected_before);
    if (review->desired_after[0])
        cJSON_AddStringToObject(action, "desired_after",
                review->desired_after);

    /* Eligibility */
    cJSON_AddBoolToObject(json, "automatic_allowed",
            review->automatic_allowed);
    cJSON_AddBoolToObject(json, "manual_allowed", review->manual_allowed);
    cJSON_AddStringToObject(json, "recommendation",
            ocs_review_recommendation_name(review->recommendation));

    /* Blocked reasons */
    if (review->blocked_reason_count > 0) {
        cJSON *reasons = cJSON_AddArrayToObject(json, "blocked_reasons");
        for (int i = 0; i < review->blocked_reason_count; i++)
            cJSON_AddItemToArray(reasons,
                    cJSON_CreateString(review->blocked_reasons[i]));
    }

    /* State */
    cJSON_AddStringToObject(json, "state",
            ocs_review_state_name(review->state));
    cJSON_AddStringToObject(json, "created_at", review->created_at);
    cJSON_AddStringToObject(json, "evidence_fingerprint",
            review->evidence_fingerprint);

    /* Decision metadata */
    if (review->state == OCS_REVIEW_APPROVED ||
        review->state == OCS_REVIEW_REJECTED) {
        cJSON_AddStringToObject(json, "reviewer", review->reviewer);
        cJSON_AddStringToObject(json, "decision_at", review->decision_at);
        cJSON_AddStringToObject(json, "decision_reason",
                review->decision_reason);
    }

    char *json_str = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);

    if (!json_str) return 0;

    size_t len = strlen(json_str);
    if (len >= buflen) len = buflen - 1;
    memcpy(buf, json_str, len);
    buf[len] = '\0';
    cJSON_free(json_str);

    return len;
}

/* ---- names ---- */

const char *ocs_review_recommendation_name(ocs_review_recommendation_t r)
{
    switch (r) {
    case OCS_REVIEW_AUTO_ELIGIBLE:         return "AUTO_ELIGIBLE";
    case OCS_REVIEW_MANUAL_REVIEW_REQUIRED: return "MANUAL_REVIEW_REQUIRED";
    case OCS_REVIEW_NO_SAFE_REPAIR:        return "NO_SAFE_REPAIR";
    case OCS_REVIEW_STALE_PLAN:            return "STALE_PLAN";
    case OCS_REVIEW_MODE_UNSUPPORTED:      return "APPLICATION_MODE_UNSUPPORTED";
    case OCS_REVIEW_PRODUCTION_BLOCKED:    return "PRODUCTION_APPLY_DISABLED";
    default: return "UNKNOWN";
    }
}

const char *ocs_review_state_name(ocs_review_state_t s)
{
    switch (s) {
    case OCS_REVIEW_PENDING:   return "PENDING_REVIEW";
    case OCS_REVIEW_APPROVED:  return "APPROVED";
    case OCS_REVIEW_REJECTED:  return "REJECTED";
    case OCS_REVIEW_EXPIRED:   return "EXPIRED";
    case OCS_REVIEW_STALE:     return "STALE";
    default: return "UNKNOWN";
    }
}

/* ---- HTTP endpoint ---- */

size_t ocs_dump_repair_review(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    const char *anomaly_id = NULL;
    const char *imsi = NULL;
    const char *test_db = NULL;
    const char *synthetic = NULL;

    if (connection) {
        anomaly_id = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "anomaly-id");
        imsi = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "imsi");
        test_db = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "test_db");
        synthetic = MHD_lookup_connection_value(connection,
                MHD_GET_ARGUMENT_KIND, "synthetic");
    }
    if (anomaly_id && !*anomaly_id) anomaly_id = NULL;
    if (imsi && !*imsi) imsi = NULL;
    if (test_db && !*test_db) test_db = NULL;
    if (synthetic && !*synthetic) synthetic = NULL;

    /* Synthetic plan testing */
    if (synthetic) {
        /* Production safety: synthetic endpoint requires test_db to avoid
         * writing test data into the production database (xcloud). */
        if (!test_db) {
            ogs_warn("[repair-review] Synthetic endpoint BLOCKED: "
                     "requires test_db parameter (production safety)");
            const char *err = "{\"error\":\"synthetic_requires_test_db\","
                "\"message\":\"Synthetic endpoint blocked in production mode. "
                "Pass test_db=<name> to use.\"}";
            size_t len = strlen(err);
            if (len >= buflen) len = buflen - 1;
            memcpy(buf, err, len);
            buf[len] = '\0';
            return len;
        }

        /* Parse plan properties from query params */
        const char *p_action = NULL, *p_conf = NULL, *p_exec = NULL;
        const char *p_mode = NULL, *p_auto = NULL, *p_manual = NULL;
        if (connection) {
            p_action = MHD_lookup_connection_value(connection,
                    MHD_GET_ARGUMENT_KIND, "action");
            p_conf = MHD_lookup_connection_value(connection,
                    MHD_GET_ARGUMENT_KIND, "confidence");
            p_exec = MHD_lookup_connection_value(connection,
                    MHD_GET_ARGUMENT_KIND, "exec_safety");
            p_mode = MHD_lookup_connection_value(connection,
                    MHD_GET_ARGUMENT_KIND, "app_mode");
            p_auto = MHD_lookup_connection_value(connection,
                    MHD_GET_ARGUMENT_KIND, "automatic_allowed");
            p_manual = MHD_lookup_connection_value(connection,
                    MHD_GET_ARGUMENT_KIND, "manual_allowed");
        }

        ocs_repair_action_type_t action = OCS_REPAIR_ACTION_NO_SAFE_REPAIR;
        ocs_repair_confidence_t conf = OCS_REPAIR_CONFIDENCE_AMBIGUOUS;
        ocs_repair_exec_safety_t exec = OCS_REPAIR_EXEC_NOT_SAFE;
        ocs_repair_app_mode_t mode = OCS_REPAIR_APP_CAS_SINGLE;
        bool auto_allowed = false;
        bool manual_allowed = false;

        if (p_action) {
            if (strcmp(p_action, "NO_SAFE_REPAIR") == 0)
                action = OCS_REPAIR_ACTION_NO_SAFE_REPAIR;
            else if (strcmp(p_action, "RESERVATION_STATE") == 0)
                action = OCS_REPAIR_ACTION_RESERVATION_STATE;
            else if (strcmp(p_action, "BALANCE_DELTA") == 0)
                action = OCS_REPAIR_ACTION_BALANCE_DELTA;
            else if (strcmp(p_action, "SESSION_STATE") == 0)
                action = OCS_REPAIR_ACTION_SESSION_STATE;
        }
        if (p_conf) {
            if (strcmp(p_conf, "PROVEN") == 0)
                conf = OCS_REPAIR_CONFIDENCE_PROVEN;
            else if (strcmp(p_conf, "HIGH") == 0)
                conf = OCS_REPAIR_CONFIDENCE_HIGH;
            else if (strcmp(p_conf, "AMBIGUOUS") == 0)
                conf = OCS_REPAIR_CONFIDENCE_AMBIGUOUS;
            else if (strcmp(p_conf, "UNSAFE") == 0)
                conf = OCS_REPAIR_CONFIDENCE_UNSAFE;
        }
        if (p_exec) {
            if (strcmp(p_exec, "SAFE_AUTO") == 0)
                exec = OCS_REPAIR_EXEC_SAFE_AUTO;
            else if (strcmp(p_exec, "SAFE_MANUAL") == 0)
                exec = OCS_REPAIR_EXEC_SAFE_MANUAL;
            else if (strcmp(p_exec, "NOT_SAFE") == 0)
                exec = OCS_REPAIR_EXEC_NOT_SAFE;
        }
        if (p_mode) {
            if (strcmp(p_mode, "CAS_SINGLE") == 0)
                mode = OCS_REPAIR_APP_CAS_SINGLE;
        }
        if (p_auto && strcmp(p_auto, "true") == 0) auto_allowed = true;
        if (p_manual && strcmp(p_manual, "true") == 0) manual_allowed = true;

        ocs_repair_review_t review;
        ocs_repair_review_generate_from_plan(
                action, conf, exec, mode,
                auto_allowed, manual_allowed,
                "test_collection", "test_doc_id",
                &review);
        return ocs_repair_review_json(&review, buf, buflen);
    }

    /* Single anomaly review */
    if (anomaly_id) {
        ocs_recon_anomaly_history_t anomaly;
        int rc = ocs_recon_history_get_by_anomaly_id_db(
                anomaly_id, &anomaly, test_db);
        if (rc != OGS_OK) {
            snprintf(buf, buflen,
                    "{\"error\":\"anomaly_not_found\",\"anomaly_id\":\"%s\"}",
                    anomaly_id);
            return strlen(buf);
        }
        ocs_repair_review_t review;
        ocs_repair_review_generate_from_anomaly(&anomaly, &review);
        return ocs_repair_review_json(&review, buf, buflen);
    }

    /* Reviews for an IMSI — query reconciliation history */
    if (imsi) {
        ocs_recon_anomaly_history_t anomalies[64];
        size_t count = 0;
        int rc = ocs_recon_history_list_db(imsi, anomalies, 64, &count, test_db);
        if (rc != OGS_OK || count == 0) {
            snprintf(buf, buflen,
                    "{\"imsi\":\"%s\",\"reviews\":[]}", imsi);
            return strlen(buf);
        }

        cJSON *json = cJSON_CreateObject();
        cJSON_AddStringToObject(json, "imsi", imsi);
        cJSON *reviews = cJSON_AddArrayToObject(json, "reviews");

        for (size_t i = 0; i < count; i++) {
            ocs_repair_review_t review;
            if (ocs_repair_review_generate_from_anomaly(
                    &anomalies[i], &review) == OGS_OK) {
                char review_buf[16384];
                ocs_repair_review_json(&review, review_buf, sizeof(review_buf));
                cJSON *r = cJSON_Parse(review_buf);
                if (r) cJSON_AddItemToArray(reviews, r);
            }
        }

        char *json_str = cJSON_PrintUnformatted(json);
        cJSON_Delete(json);
        if (!json_str) return 0;

        size_t len = strlen(json_str);
        if (len >= buflen) len = buflen - 1;
        memcpy(buf, json_str, len);
        buf[len] = '\0';
        cJSON_free(json_str);
        return len;
    }

    /* No params — usage */
    snprintf(buf, buflen,
            "{\"usage\":\"GET /repair-review?anomaly-id=<id> or ?imsi=<imsi>\"}");
    return strlen(buf);
}

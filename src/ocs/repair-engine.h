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
 * CAS-Safe Reconciliation Repair Engine
 *
 * Minimal, provably-safe repair infrastructure.
 *
 * Supports ONLY:
 *   - evidence_confidence == PROVEN
 *   - execution_safety == SAFE_AUTOMATIC
 *   - application_mode == CAS_SINGLE_DOCUMENT
 *
 * Does NOT support:
 *   - Multi-document repairs (TRANSACTION / RESUMABLE_STATE_MACHINE)
 *   - Usage reconstruction
 *   - Ambiguous/unsafe repairs
 *   - Production automatic repair (disabled by default)
 */

#ifndef OCS_REPAIR_ENGINE_H
#define OCS_REPAIR_ENGINE_H

#include "ogs-app.h"
#include "reconciliation.h"
#include "reconciliation-history.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Evidence confidence levels (from Phase 34.5).
 */
typedef enum ocs_repair_confidence_e {
    OCS_REPAIR_CONFIDENCE_PROVEN = 0,
    OCS_REPAIR_CONFIDENCE_HIGH,
    OCS_REPAIR_CONFIDENCE_AMBIGUOUS,
    OCS_REPAIR_CONFIDENCE_UNSAFE,
} ocs_repair_confidence_t;

/*
 * Execution safety levels (from Phase 34.5).
 */
typedef enum ocs_repair_exec_safety_e {
    OCS_REPAIR_EXEC_SAFE_AUTO = 0,
    OCS_REPAIR_EXEC_SAFE_MANUAL,
    OCS_REPAIR_EXEC_NOT_SAFE,
} ocs_repair_exec_safety_t;

/*
 * Application mode.
 */
typedef enum ocs_repair_app_mode_e {
    OCS_REPAIR_APP_CAS_SINGLE = 0,      /* CAS single-document — supported */
    OCS_REPAIR_APP_TRANSACTION,          /* NOT_IMPLEMENTED */
    OCS_REPAIR_APP_RESUMABLE_MULTI,      /* NOT_IMPLEMENTED */
    OCS_REPAIR_APP_USAGE_RECONSTRUCT,    /* NOT_IMPLEMENTED */
} ocs_repair_app_mode_t;

/*
 * Repair action types.
 */
typedef enum ocs_repair_action_type_e {
    OCS_REPAIR_ACTION_BALANCE_DELTA = 0,
    OCS_REPAIR_ACTION_SESSION_STATE,
    OCS_REPAIR_ACTION_RESERVATION_STATE,
    OCS_REPAIR_ACTION_METADATA_ONLY,
    OCS_REPAIR_ACTION_USAGE_RECONSTRUCT, /* NOT_IMPLEMENTED */
    OCS_REPAIR_ACTION_NO_SAFE_REPAIR,
} ocs_repair_action_type_t;

/*
 * Operation states.
 */
typedef enum ocs_repair_op_state_e {
    OCS_REPAIR_OP_PLANNED = 0,
    OCS_REPAIR_OP_APPLYING,
    OCS_REPAIR_OP_APPLIED,
    OCS_REPAIR_OP_VERIFIED,
    OCS_REPAIR_OP_FAILED,
    OCS_REPAIR_OP_PRECONDITION_FAILED,
} ocs_repair_op_state_t;

/*
 * Apply result codes.
 */
typedef enum ocs_repair_apply_result_e {
    OCS_REPAIR_APPLY_OK = 0,             /* APPLIED */
    OCS_REPAIR_APPLY_ALREADY_APPLIED,    /* current == desired_after */
    OCS_REPAIR_APPLY_PRECONDITION_CHANGED, /* current != expected_before */
    OCS_REPAIR_APPLY_NOT_ALLOWED,        /* eligibility guard failed */
    OCS_REPAIR_APPLY_MODE_NOT_SUPPORTED, /* application mode not implemented */
    OCS_REPAIR_APPLY_PRODUCTION_BLOCKED, /* production guard active */
    OCS_REPAIR_APPLY_CLAIMED_BY_OTHER,   /* another worker claimed */
    OCS_REPAIR_APPLY_ERROR,              /* DB error */
} ocs_repair_apply_result_t;

/*
 * Verification result codes.
 */
typedef enum ocs_repair_verify_result_e {
    OCS_REPAIR_VERIFY_OK = 0,            /* target == desired_after */
    OCS_REPAIR_VERIFY_MISMATCH,          /* target != desired_after */
    OCS_REPAIR_VERIFY_ERROR,             /* DB error */
} ocs_repair_verify_result_t;

/*
 * Target document identity.
 */
typedef struct ocs_repair_target_s {
    char collection[64];                 /* MongoDB collection name */
    char document_id[256];               /* document _id or unique key */
} ocs_repair_target_t;

/*
 * Repair plan — the core data structure for a repair operation.
 */
typedef struct ocs_repair_plan_s {
    /* Identity */
    char repair_operation_id[65];        /* SHA-256 hex */
    char anomaly_id[65];

    /* Target */
    ocs_repair_target_t target;

    /* Action */
    ocs_repair_action_type_t action_type;
    ocs_repair_app_mode_t app_mode;

    /* Evidence */
    ocs_repair_confidence_t confidence;
    ocs_repair_exec_safety_t exec_safety;

    /* Eligibility */
    bool automatic_allowed;
    bool manual_allowed;

    /* CAS fields — JSON serialized */
    char expected_before[4096];          /* exact target state snapshot */
    char desired_after[4096];            /* exact desired state */

    /* Metadata */
    char imsi[16];
    ocs_recon_anomaly_type_t anomaly_type;
    char created_at[32];
} ocs_repair_plan_t;

/*
 * Repair operation record (stored in ocs_repair_operations).
 */
typedef struct ocs_repair_operation_s {
    char repair_operation_id[65];
    char anomaly_id[65];

    char imsi[16];
    ocs_recon_anomaly_type_t anomaly_type;

    ocs_repair_action_type_t action_type;
    ocs_repair_app_mode_t app_mode;

    ocs_repair_target_t target;

    ocs_repair_confidence_t confidence;
    ocs_repair_exec_safety_t exec_safety;
    bool automatic_allowed;
    bool manual_allowed;

    ocs_repair_op_state_t state;

    char expected_before[4096];
    char desired_after[4096];

    char created_at[32];
    char updated_at[32];
    char applied_at[32];
    char verified_at[32];

    int attempt_count;
    char last_error[256];

    /* Evidence snapshots */
    char before_evidence[4096];
    char after_evidence[4096];

    /* Audit */
    char audit_event_id[64];
} ocs_repair_operation_t;

/*
 * Initialize repair engine.
 * production_disabled: if true, production apply is blocked.
 * test_db: if non-NULL, use this DB for all operations.
 */
int ocs_repair_engine_init(bool production_disabled, const char *test_db);

/*
 * Check if apply is allowed (production guard).
 * Returns true if apply is allowed (test DB), false if blocked (production).
 */
bool ocs_repair_is_apply_allowed(void);
void ocs_repair_engine_term(void);

/*
 * Generate a repair plan from an anomaly.
 * Does NOT write to any collection.
 * Returns OGS_OK if plan generated, OGS_ERROR if not repairable.
 */
int ocs_repair_generate_plan(const ocs_recon_anomaly_history_t *anomaly,
        ocs_repair_plan_t *plan);

/*
 * Compute repair_operation_id deterministically.
 * SHA-256(anomaly_id + action_type + target.collection +
 *          target.document_id + canonical(expected_before) +
 *          canonical(desired_after))
 * Returns OGS_OK on success.
 */
int ocs_repair_compute_operation_id(const ocs_repair_plan_t *plan,
        char *out_id, size_t out_id_len);

/*
 * Dry-run: validate a repair plan without executing.
 * Checks eligibility guards, precondition state, etc.
 * Returns OGS_OK if plan is valid, OGS_ERROR otherwise.
 * Does NOT write to business collections.
 */
int ocs_repair_dry_run(const ocs_repair_plan_t *plan,
        ocs_repair_apply_result_t *out_result);

/*
 * Apply a repair plan using CAS single-document semantics.
 *
 * CAS: UPDATE target SET desired_after WHERE current == expected_before
 *   - matched=1 → APPLIED
 *   - matched=0 → read current:
 *     - current == desired_after → ALREADY_APPLIED
 *     - otherwise → PRECONDITION_CHANGED
 *
 * If production_disabled is true, apply is blocked for production IMSIs.
 * Returns OGS_OK on success, OGS_ERROR on DB error.
 * *result receives the detailed apply result.
 */
int ocs_repair_apply(const ocs_repair_plan_t *plan,
        ocs_repair_apply_result_t *result);

/*
 * Verify a repair: read target and confirm it equals desired_after.
 * Returns OGS_OK if verified, OGS_ERROR if mismatch.
 */
int ocs_repair_verify(const ocs_repair_plan_t *plan,
        ocs_repair_verify_result_t *result);

/*
 * Get operation state by repair_operation_id.
 * Returns OGS_OK if found, OGS_ERROR if not.
 */
int ocs_repair_get_operation(const char *repair_operation_id,
        ocs_repair_operation_t *op);

/*
 * List operations with optional filters.
 * Returns OGS_OK on success.
 */
int ocs_repair_list_operations(const char *imsi,
        ocs_repair_op_state_t state_filter, bool filter_by_state,
        ocs_repair_operation_t *out, size_t max_out, size_t *total_count);

/*
 * Human-readable names for enums.
 */
const char *ocs_repair_confidence_name(ocs_repair_confidence_t c);
const char *ocs_repair_exec_safety_name(ocs_repair_exec_safety_t s);
const char *ocs_repair_app_mode_name(ocs_repair_app_mode_t m);
const char *ocs_repair_action_type_name(ocs_repair_action_type_t a);
const char *ocs_repair_op_state_name(ocs_repair_op_state_t s);
const char *ocs_repair_apply_result_name(ocs_repair_apply_result_t r);
const char *ocs_repair_verify_result_name(ocs_repair_verify_result_t r);

#ifdef __cplusplus
}
#endif

#endif /* OCS_REPAIR_ENGINE_H */

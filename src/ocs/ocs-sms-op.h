/*
 * Copyright (C) 2026 by YGone
 *
 * SMS event charging operation ledger.
 *
 * Every CCR-E is a charging operation with a stable identity
 * (imsi, Session-Id, CC-Request-Type, CC-Request-Number). The operation
 * document is claimed by its deterministic _id, which makes the claim a single
 * atomic insert that also serialises concurrent OCS processes.
 *
 * Accounting mutations are fenced by an ownership token: the operation
 * document transitions REGISTERED -> DEBITING through a compare-and-set that
 * includes the attempt generation, so a worker holding a stale snapshot can
 * never reach the balance write. The balance marker "<op_id>:<generation>"
 * records which debit is applied, which is both the crash evidence and the
 * refund binding.
 */

#ifndef OCS_SMS_OP_H
#define OCS_SMS_OP_H

#include "ogs-app.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OCS_SMS_OP_ID_LEN       65
#define OCS_SMS_OP_IMSI_LEN     16
#define OCS_SMS_OP_SESSION_LEN  256
#define OCS_SMS_OP_MARKER_LEN   96

/* Lease after which a DEBITING operation may be taken over. */
#define OCS_SMS_DEBIT_LEASE_SEC 10

typedef enum {
    OCS_SMS_OP_REGISTERED = 0,      /* claimed, no accounting mutation started */
    OCS_SMS_OP_DEBITING,            /* one worker owns the debit right now */
    OCS_SMS_OP_DEBITED,             /* balance debit applied (marker present) */
    OCS_SMS_OP_COMPLETING,          /* one worker owns the usage write */
    OCS_SMS_OP_COMPLETE,            /* usage persisted, charge closed (terminal) */
    OCS_SMS_OP_COMPENSATING,        /* refund in progress */
    OCS_SMS_OP_COMPENSATED,         /* refund finished (terminal) */
    OCS_SMS_OP_REJECTED,            /* never debited, refused (terminal) */
    OCS_SMS_OP_RECOVERY_REQUIRED,   /* durable state cannot be reconciled (terminal) */
    OCS_SMS_OP_UNKNOWN,             /* unrecognised persisted state (fail closed) */
} ocs_sms_op_state_t;

typedef enum {
    OCS_SMS_OP_BEGIN_NEW = 0,   /* first attempt */
    OCS_SMS_OP_BEGIN_RESUME,    /* existing non-terminal operation */
    OCS_SMS_OP_BEGIN_CHARGED,   /* already complete: replay the success answer */
    OCS_SMS_OP_BEGIN_RETRY,     /* previous attempt ended without a charge */
    OCS_SMS_OP_BEGIN_BLOCKED,   /* needs manual review */
    OCS_SMS_OP_BEGIN_ERROR,
} ocs_sms_op_begin_t;

typedef struct {
    char id[OCS_SMS_OP_ID_LEN];
    char imsi[OCS_SMS_OP_IMSI_LEN];
    char session_id[OCS_SMS_OP_SESSION_LEN];
    int cc_request_type;
    int cc_request_number;
    int64_t count;
    int rating_group;           /* charging payload, for replay conflict checks */
    int service_identifier;
    char payload_hash[65];
    ocs_sms_op_state_t state;
    int64_t attempts;           /* generation */
} ocs_sms_op_t;

const char *ocs_sms_op_state_name(ocs_sms_op_state_t state);

/* Deterministic operation identity used as the ledger document _id. */
void ocs_sms_op_make_id(const char *imsi, const char *session_id,
        int cc_request_type, int cc_request_number,
        char out[OCS_SMS_OP_ID_LEN]);

/* "<op_id>:<generation>" balance marker for the current attempt. */
void ocs_sms_op_make_marker(const ocs_sms_op_t *op,
        char out[OCS_SMS_OP_MARKER_LEN]);

/*
 * Claim or resume the operation. The caller fills imsi, session_id,
 * cc_request_type, cc_request_number and count first.
 * Returns OGS_OK and sets *how (optional pointer).
 */
int ocs_sms_op_begin(ocs_sms_op_t *op, ocs_sms_op_begin_t *how);

/*
 * Apply the debit exactly once under an ownership fence.
 *   OGS_OK                        debit is durably applied
 *   OCS_DB_DEBIT_INSUFFICIENT     no quota, nothing applied
 *   OCS_DB_DEBIT_ALREADY_COMPLETE operation already charged
 *   OGS_ERROR                     not owner / unknown / database failure
 */
int ocs_sms_op_apply_debit(ocs_sms_op_t *op);

/*
 * Persist the usage record and close the operation. Resolves ambiguous commit
 * outcomes explicitly; the marker is removed only after COMPLETE is durable.
 */
int ocs_sms_op_complete_with_usage(ocs_sms_op_t *op,
        const char *tariff_rule_id, int rating_group, int service_identifier,
        const char *calling_party, const char *called_party,
        int role_of_node, const char *charging_party,
        const char *imsi_source);

/*
 * Refund this attempt's debit at most once, bound to the generation marker.
 */
int ocs_sms_op_compensate(ocs_sms_op_t *op, const char *reason);

/* Terminal "never charged" state, only valid while no marker exists. */
int ocs_sms_op_reject(ocs_sms_op_t *op, const char *reason);

/* Mark an operation that cannot be reconciled without manual review. */
int ocs_sms_op_mark_recovery_required(ocs_sms_op_t *op, const char *reason);

/*
 * Test-only synchronization hook (harness only; ocsd never installs one).
 *
 * Called after the ownership CAS has been won and immediately before the
 * balance mutation, so a two-process test can hold the winner at the exact
 * window a stale worker would occupy. Not settable from configuration, the
 * environment or the network.
 */
typedef void (*ocs_sms_test_hook_t)(const char *point);
void ocs_sms_op_set_test_hook(ocs_sms_test_hook_t hook);

#ifdef __cplusplus
}
#endif

#endif /* OCS_SMS_OP_H */

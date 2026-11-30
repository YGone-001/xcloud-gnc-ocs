/*
 * Copyright (C) 2026 by YGone
 *
 * SMS event charging operation ledger.
 *
 * Every CCR-E is a distinct charging operation with a stable identity
 * (imsi, Session-Id, CC-Request-Type, CC-Request-Number). The operation
 * document is claimed by its deterministic _id, which makes the claim a
 * single atomic insert that also serialises concurrent OCS processes.
 *
 * Balance-side marker "sms_pending_debits" records which debit is currently
 * applied but not yet closed, so a debit can be applied exactly once and a
 * refund can only ever reverse the debit it owns.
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

typedef enum {
    OCS_SMS_OP_REGISTERED = 0,      /* claimed, debit outcome unknown/not applied */
    OCS_SMS_OP_DEBITED,             /* balance debit applied (marker present) */
    OCS_SMS_OP_COMPLETE,            /* usage persisted, charge closed (terminal) */
    OCS_SMS_OP_COMPENSATING,        /* refund in progress */
    OCS_SMS_OP_COMPENSATED,         /* refund finished (terminal) */
    OCS_SMS_OP_REJECTED,            /* never debited, refused (terminal) */
    OCS_SMS_OP_RECOVERY_REQUIRED,   /* durable state contradicts itself (terminal) */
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
    ocs_sms_op_state_t state;
    int64_t attempts;
} ocs_sms_op_t;

const char *ocs_sms_op_state_name(ocs_sms_op_state_t state);

/* Deterministic operation identity used as the ledger document _id. */
void ocs_sms_op_make_id(const char *imsi, const char *session_id,
        int cc_request_type, int cc_request_number,
        char out[OCS_SMS_OP_ID_LEN]);

/*
 * Claim or resume the operation. The caller fills imsi, session_id,
 * cc_request_type, cc_request_number and count first.
 * Returns OGS_OK and sets *how; *how == OCS_SMS_OP_BEGIN_ERROR only on failure.
 */
int ocs_sms_op_begin(ocs_sms_op_t *op, ocs_sms_op_begin_t *how);

/*
 * Apply the debit exactly once. Returns OGS_OK when the debit is durably
 * applied (now or by an earlier attempt), OCS_DB_DEBIT_INSUFFICIENT when the
 * subscriber has no quota, OGS_ERROR on a database failure.
 */
int ocs_sms_op_apply_debit(ocs_sms_op_t *op);

/*
 * Persist the usage record and close the operation. Idempotent: an existing
 * usage record for the same operation is treated as success.
 */
int ocs_sms_op_complete_with_usage(ocs_sms_op_t *op,
        const char *tariff_rule_id, int rating_group, int service_identifier,
        const char *calling_party, const char *called_party,
        int role_of_node, const char *charging_party,
        const char *imsi_source);

/*
 * Refund this operation's debit at most once. Returns OGS_OK when nothing is
 * outstanding afterwards, OGS_ERROR when the refund itself failed (the
 * operation stays COMPENSATING so the failure is observable).
 */
int ocs_sms_op_compensate(ocs_sms_op_t *op, const char *reason);

/* Terminal "never charged" state, only valid when no debit marker exists. */
int ocs_sms_op_reject(ocs_sms_op_t *op, const char *reason);

#ifdef __cplusplus
}
#endif

#endif /* OCS_SMS_OP_H */

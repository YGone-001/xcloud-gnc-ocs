/*
 * Canonical Gy service identity and multi-MSCC request model.
 *
 * One Gy session may carry several Multiple-Services-Credit-Control groups,
 * each identified by (Rating-Group, Service-Identifier). This module owns the
 * identity, its stable serialisation, the bounded request representation and
 * the grant-policy resolver. It deliberately does not execute multi-service
 * financial mutations; callers reject unsupported execution before touching
 * balances.
 */
#ifndef OCS_GY_SERVICE_H
#define OCS_GY_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ocs-db.h"

struct msg;   /* freeDiameter message, decoded by ocs_gy_request_parse */

#ifdef __cplusplus
extern "C" {
#endif

/* Documents the implementation limit; larger requests are rejected. */
#define OCS_GY_MAX_SERVICE_GROUPS 8
#define OCS_GY_SERVICE_KEY_LEN    160
#define OCS_GY_SERVICE_ID_LEN     65
#define OCS_GY_MAX_APN_LEN        100

/* Canonical identity of one chargeable service inside a session. */
typedef struct ocs_gy_service_id_s {
    char apn[OCS_GY_MAX_APN_LEN];
    uint32_t rating_group;
    uint32_t service_identifier;
    bool rating_group_present;
    bool service_identifier_present;
} ocs_gy_service_id_t;

typedef enum ocs_gy_group_status_e {
    OCS_GY_GROUP_OK = 0,
    OCS_GY_GROUP_MISSING_APN,
    OCS_GY_GROUP_DUPLICATE_IDENTITY,
    OCS_GY_GROUP_CONFLICTING_UNITS,
    OCS_GY_GROUP_INVALID_IDENTIFIER,
    OCS_GY_GROUP_OVERSIZED,
} ocs_gy_group_status_t;

/* One decoded MSCC group. Unit presence is distinct from the numeric value. */
typedef struct ocs_gy_service_group_s {
    ocs_gy_service_id_t service;
    int order;                 /* position in the request, for answer echo */

    uint64_t requested_octets;
    bool requested_present;

    uint64_t used_total;
    uint64_t used_input;
    uint64_t used_output;
    bool used_total_present;
    bool used_input_present;
    bool used_output_present;
    bool used_conflict;        /* total disagrees with the directional sum */

    ocs_gy_group_status_t status;
} ocs_gy_service_group_t;

typedef struct ocs_gy_request_s {
    bool chf_identified;       /* Nchf call: strict identity + final hold */
    int count;                 /* decoded groups kept (<= MAX) */
    int total;                 /* MSCC occurrences found in the message */
    bool oversized;            /* total > MAX */
    bool duplicate_identity;
    bool conflicting_identity;
    ocs_gy_service_group_t groups[OCS_GY_MAX_SERVICE_GROUPS];
} ocs_gy_request_t;

/* Grant policy: plan default vs rule override. */
typedef enum ocs_gy_grant_source_e {
    OCS_GY_GRANT_PLAN_DEFAULT = 0,
    OCS_GY_GRANT_RULE_OVERRIDE,
    OCS_GY_GRANT_RULE_ZERO,
} ocs_gy_grant_source_t;

typedef struct ocs_gy_grant_policy_s {
    bool valid;
    int64_t grant;
    uint32_t validity_time;
    ocs_gy_grant_source_t source;
} ocs_gy_grant_policy_t;

void ocs_gy_service_id_set(ocs_gy_service_id_t *id, const char *apn,
        uint32_t rating_group, bool rating_group_present,
        uint32_t service_identifier, bool service_identifier_present);

bool ocs_gy_service_id_equal(const ocs_gy_service_id_t *a,
        const ocs_gy_service_id_t *b);

/* Total order used for deterministic iteration and duplicate detection. */
int ocs_gy_service_id_cmp(const ocs_gy_service_id_t *a,
        const ocs_gy_service_id_t *b);

/*
 * Stable, unambiguous serialisation: "apn:<hex>|rg:<x|decimal>|si:<x|decimal>".
 * Returns 0 on success, -1 when the buffer is too small.
 */
int ocs_gy_service_id_key(const ocs_gy_service_id_t *id,
        char *out, size_t len);

/* Identity strings for the accounting foundation (SHA-256, 64 hex chars). */
int ocs_gy_request_id(const char *imsi, const char *session_id,
        uint32_t cc_request_type, uint32_t cc_request_number,
        char out[OCS_GY_SERVICE_ID_LEN]);

int ocs_gy_grant_id(const char *imsi, const char *session_id,
        const ocs_gy_service_id_t *service,
        uint32_t cc_request_type, uint32_t cc_request_number,
        char out[OCS_GY_SERVICE_ID_LEN]);

int ocs_gy_mutation_id(const char *imsi, const char *session_id,
        const ocs_gy_service_id_t *service, const char *kind,
        uint32_t cc_request_type, uint32_t cc_request_number,
        char out[OCS_GY_SERVICE_ID_LEN]);

int ocs_gy_usage_id(const char *imsi, const char *session_id,
        const ocs_gy_service_id_t *service,
        uint32_t cc_request_type, uint32_t cc_request_number,
        char out[OCS_GY_SERVICE_ID_LEN]);

/* Canonical fingerprint of the reported usage for one service operation. */
int ocs_gy_usage_fingerprint(const char *imsi, const char *session_id,
        const ocs_gy_service_id_t *service,
        uint32_t cc_request_type, uint32_t cc_request_number,
        uint64_t used_octets, int used_present,
        uint64_t requested_octets, int requested_present,
        char out[OCS_GY_SERVICE_ID_LEN]);

/*
 * Decode every MSCC group of a CCR. The message-level APN is supplied by the
 * caller (it comes from Service-Information, not from the MSCC itself).
 * Returns 0 when the message was decoded, -1 on a decoding failure.
 */
int ocs_gy_request_parse(struct msg *req, const char *apn,
        ocs_gy_request_t *out);

/* Detect duplicate identities and contradictory unit reports. */
void ocs_gy_request_validate(ocs_gy_request_t *req);

/* Resolve the grant for one selected rule. Pure; no persistence. */
ocs_gy_grant_policy_t ocs_gy_resolve_grant(const ocs_db_tariff_plan_t *plan,
        const ocs_db_tariff_rule_t *rule,
        bool rule_quota_present, bool rule_validity_present);

#ifdef __cplusplus
}
#endif

#endif /* OCS_GY_SERVICE_H */

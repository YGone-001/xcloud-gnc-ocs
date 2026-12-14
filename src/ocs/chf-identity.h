/*
 * Protocol-neutral charging identity for the CHF SBI adapter.
 *
 * A CHF request identity must never collide with a Gy Session-Id or a Ro
 * session: every persisted CHF session id is derived from a namespaced
 * canonical string and carries the "chf-" prefix. The canonical form is
 * length-delimited so optional fields (GPSI, S-NSSAI) cannot be confused with
 * their absence, and it is hashed with SHA-256 for durable outcome identity.
 */
#ifndef OCS_CHF_IDENTITY_H
#define OCS_CHF_IDENTITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ocs-gy-service.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OCS_CHF_SUPI_LEN       72
#define OCS_CHF_IMSI_LEN       16
#define OCS_CHF_NF_ID_LEN      64
#define OCS_CHF_PDU_ID_LEN     32
#define OCS_CHF_CHARGING_ID_LEN 32
#define OCS_CHF_REF_LEN        33   /* 32 hex + NUL */
#define OCS_CHF_HASH_LEN       65   /* 64 hex + NUL */

/* One chargeable service of the charging data request. */
typedef struct ocs_chf_service_s {
    uint32_t rating_group;
    bool rating_group_present;

    uint64_t requested_octets;
    bool requested_present;

    uint64_t used_octets;
    bool used_present;
} ocs_chf_service_t;

typedef enum ocs_chf_op_e {
    OCS_CHF_OP_CREATE = 0,
    OCS_CHF_OP_UPDATE,
    OCS_CHF_OP_RELEASE,
} ocs_chf_op_t;

/*
 * A decoded ChargingDataRequest in the subset this foundation supports:
 * PDU-session data charging with one or more rating groups, volume units.
 */
typedef struct ocs_chf_request_s {
    char supi[OCS_CHF_SUPI_LEN];
    char imsi[OCS_CHF_IMSI_LEN];
    char nf_instance_id[OCS_CHF_NF_ID_LEN];
    char node_functionality[32];
    char invocation_timestamp[64];
    uint32_t invocation_sequence;
    bool retransmission;

    char pdu_session_id[OCS_CHF_PDU_ID_LEN];
    char charging_id[OCS_CHF_CHARGING_ID_LEN];
    char dnn[OCS_GY_MAX_APN_LEN];

    bool snssai_present;
    uint8_t sst;
    char sd[8];              /* 6 hex digits, "" when absent */

    int service_count;
    ocs_chf_service_t services[OCS_GY_MAX_SERVICE_GROUPS];
} ocs_chf_request_t;

/*
 * Parse the 3GPP SUPI string form. Only the IMSI form
 * ("imsi-<5..15 digits>") maps onto an OCS subscriber today; GPSI/MSISDN
 * identifiers are rejected instead of being silently treated as an IMSI.
 */
int ocs_chf_supi_to_imsi(const char *supi, char *imsi, size_t len);

/* Canonical, length-delimited serialisation of the request identity. */
int ocs_chf_canonical(const ocs_chf_request_t *req, ocs_chf_op_t op,
        char *out, size_t len);

/*
 * Durable charging data reference: first 128 bits of the Create identity.
 * Retransmitting the same Create body yields the same reference; a new PDU
 * session (new invocation timestamp or charging id) yields a new one.
 */
int ocs_chf_charging_ref(const ocs_chf_request_t *req,
        char out[OCS_CHF_REF_LEN]);

/*
 * Namespaced persistence key. The prefix keeps CHF state out of the Gy and
 * Ro session namespaces even when the numeric fields look alike.
 */
int ocs_chf_session_id(const char *ref, char *out, size_t len);

/* Exact 64-bit addition with overflow detection. */
int ocs_chf_u64_add(uint64_t a, uint64_t b, uint64_t *out);

/* Reject values that cannot be represented as the persisted int64. */
int ocs_chf_u64_to_i64(uint64_t value, int64_t *out);

#ifdef __cplusplus
}
#endif

#endif /* OCS_CHF_IDENTITY_H */

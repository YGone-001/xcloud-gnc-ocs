#ifndef OCS_GY_EXEC_H
#define OCS_GY_EXEC_H

#include "ocs-db.h"
#include "ocs-gy-service.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum ocs_gy_exec_rc_e {
    OCS_GY_EXEC_OK = 0,
    OCS_GY_EXEC_REPLAY,       /* durable outcome reused, no mutation */
    OCS_GY_EXEC_CONFLICT,     /* request id reused with a different payload */
    OCS_GY_EXEC_UNAVAILABLE,  /* subscriber or plan missing */
    OCS_GY_EXEC_SCHEMA,       /* Usage schema cannot represent this request */
    OCS_GY_EXEC_ERROR,
} ocs_gy_exec_rc_t;

/*
 * Execute one multi-service CCR.
 *
 * Services are processed in canonical identity order so wire ordering cannot
 * change the allocation. Each service settles its own reservation (CCR-U/T)
 * and authorizes its own grant (CCR-I/U). Progress is stored in the durable
 * whole-request outcome; an identical retransmission returns REPLAY with the
 * committed outcome and performs no financial work.
 */
ocs_gy_exec_rc_t ocs_gy_execute_multi(const ocs_gy_request_t *req,
        const char *imsi, const char *session_id, const char *apn,
        uint32_t cc_request_type, uint32_t cc_request_number,
        ocs_db_gy_outcome_t *outcome);

/* Test-only pause points, installed by a C harness. */
void ocs_gy_exec_set_test_hook(void (*hook)(const char *point));

/* Canonical payload fingerprint (order independent). */
int ocs_gy_request_fingerprint(const ocs_gy_request_t *req,
        char out[OCS_GY_OUTCOME_ID_LEN]);

#ifdef __cplusplus
}
#endif

#endif /* OCS_GY_EXEC_H */

/*
 * Nchf_ConvergedCharging SBI dispatcher.
 *
 * HTTP status and Diameter Result-Code are deliberately separate: the HTTP
 * status describes the SBI operation, while each rating group carries the
 * financial result code (2001, 5012, ...) in the ChargingDataResponse.
 */
#ifndef OCS_CHF_PATH_H
#define OCS_CHF_PATH_H

#include "ogs-sbi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Listener callback. Always answers the stream; returns OGS_OK. */
int ocs_chf_dispatch_request(ogs_sbi_request_t *request, void *data);

#ifdef __cplusplus
}
#endif

#endif /* OCS_CHF_PATH_H */

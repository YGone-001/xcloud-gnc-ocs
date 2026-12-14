/*
 * CHF NRF lifecycle: register, heartbeat, update, deregister and recovery.
 *
 * Runs in a dedicated control-plane thread using HTTP/2 to the NRF. It never
 * touches financial state: a failed registration only degrades discovery,
 * the charging listener keeps serving already-configured consumers.
 */
#ifndef OCS_CHF_NRF_H
#define OCS_CHF_NRF_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ocs_chf_nrf_info_s {
    bool enabled;
    bool registered;
    bool uses_scp;
    char routing_mode[8];
    char scp_uri[256];
    char logical_nrf[256];
    char transport_peer[256];
    char state[24];
    char last_error[160];
    int heartbeat_interval;
    time_t registered_at;
    time_t last_success_at;
    uint64_t register_count;
    uint64_t heartbeat_count;
    uint64_t deregister_count;
    uint64_t failure_count;
} ocs_chf_nrf_info_t;

int ocs_chf_nrf_start(void);
void ocs_chf_nrf_stop(void);
void ocs_chf_nrf_get_info(ocs_chf_nrf_info_t *out);

#ifdef __cplusplus
}
#endif

#endif /* OCS_CHF_NRF_H */
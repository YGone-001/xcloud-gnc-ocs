/*
 * CHF SBI context: configuration, listener lifecycle and NF profile.
 *
 * The listener is disabled unless explicitly configured. It reuses the
 * project's SBI transport (HTTP/2 over nghttp2) and runs on the OCS event
 * loop, so financial execution remains in one writer and one process.
 */
#ifndef OCS_CHF_CONTEXT_H
#define OCS_CHF_CONTEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "chf-identity.h"

struct MHD_Connection;

#ifdef __cplusplus
extern "C" {
#endif

#define OCS_CHF_MAX_CONSUMERS 8

typedef struct ocs_chf_stats_s {
    uint64_t requests_total;
    uint64_t create_total;
    uint64_t update_total;
    uint64_t release_total;
    uint64_t rejected_total;
    uint64_t replay_total;
    uint64_t conflict_total;
} ocs_chf_stats_t;

/* Parse the ocs.chf section. Must run before ocs_chf_init(). */
int ocs_chf_parse_config(void);

/* Start the SBI listener. No-op when CHF is disabled. */
int ocs_chf_init(void);

/* Stop the listener and release the SBI context. */
void ocs_chf_final(void);

bool ocs_chf_is_enabled(void);
bool ocs_chf_is_started(void);

/* NRF configuration accessors used by the control-plane thread. */
bool ocs_chf_nrf_is_enabled(void);
const char *ocs_chf_nrf_uri(void);
bool ocs_chf_nrf_uses_scp(void);
const char *ocs_chf_nrf_scp_uri(void);
const char *ocs_chf_nrf_mode_name(void);
const char *ocs_chf_nrf_api_version(void);
int ocs_chf_nrf_heartbeat_default(void);
int ocs_chf_nrf_retry_interval(void);
void ocs_chf_nrf_tls(const char **cacert, const char **cert,
        const char **key, bool *insecure);

/* Registered NF profile JSON (caller frees with cJSON_free). */
char *ocs_chf_profile_alloc(void);

const char *ocs_chf_instance_id(void);

/* 1 when the consumer may charge; allowlist empty means any identified NF. */
int ocs_chf_consumer_allowed(const char *nf_instance_id);

ocs_chf_stats_t *ocs_chf_stats(void);

size_t ocs_chf_max_request_bytes(void);
int ocs_chf_max_services(void);

/* Read-only administrative endpoint; never a financial mutation path. */
size_t ocs_dump_chf_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size);

#ifdef __cplusplus
}
#endif

#endif /* OCS_CHF_CONTEXT_H */
/*
 * CHF SBI context: configuration, listener lifecycle and NF profile.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ogs-core.h"
#include "ogs-app.h"
#include "ogs-sbi.h"

#include "sbi/openapi/external/cJSON.h"

#include "chf-context.h"
#include "chf-nrf.h"
#include "chf-path.h"

#define OCS_CHF_DEFAULT_PORT        7777
#define OCS_CHF_DEFAULT_MAX_BODY    (64 * 1024)
#define OCS_CHF_MAX_BODY_LIMIT      (16 * 1024 * 1024)
#define OCS_CHF_API_VERSION         "3.1.12"
#define OCS_CHF_API_VERSION_URI     "v3"

static struct {
    bool enabled;
    size_t max_request_bytes;
    int max_services;

    char nf_instance_id[48];
    bool consumer_restricted;
    char consumers[OCS_CHF_MAX_CONSUMERS][OCS_CHF_NF_ID_LEN];
    int consumer_count;

    bool nrf_enabled;
    bool nrf_uses_scp;
    char nrf_mode[8];
    char nrf_mode_name[8];
    char nrf_uri[256];
    char nrf_scp_uri[256];
    char nrf_api_version[8];
    char nrf_fqdn[128];
    int nrf_heartbeat;
    int nrf_retry;
    char nrf_tls_cacert[256];
    char nrf_tls_cert[256];
    char nrf_tls_key[256];
    bool nrf_insecure;
    char nrf_mcc[4];
    char nrf_mnc[4];

    bool sbi_context_ready;
    bool started;
    char address[OGS_ADDRSTRLEN];
    uint16_t port;
    char scheme[8];
} chf;

static ocs_chf_stats_t stats;

static cJSON *build_nf_profile(void);

static void derive_instance_id(void)
{
    char seed[512];
    char digest[OCS_CHF_HASH_LEN];
    char canonical[640];
    char host[128] = "";
    int i;
    ogs_sha256_ctx ctx;
    uint8_t raw[OGS_SHA256_DIGEST_SIZE];

    if (chf.nf_instance_id[0])
        return;

    (void)gethostname(host, sizeof(host) - 1);
    snprintf(seed, sizeof(seed), "chf|%s|%s|%s", host,
            ogs_app()->file ? ogs_app()->file : "",
            ogs_app()->db_uri ? ogs_app()->db_uri : "");
    snprintf(canonical, sizeof(canonical), "%zu:%s", strlen(seed), seed);
    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)canonical,
            (uint32_t)strlen(canonical));
    ogs_sha256_final(&ctx, raw);
    for (i = 0; i < OGS_SHA256_DIGEST_SIZE; i++)
        snprintf(digest + i * 2, 3, "%02x", raw[i]);
    digest[64] = '\0';

    /*
     * Stable NF instance identity across restarts (the SBI context otherwise
     * generates a random UUID). Formatted as a UUID for NRF compatibility.
     */
    snprintf(chf.nf_instance_id, sizeof(chf.nf_instance_id),
            "%.8s-%.4s-4%.3s-a%.3s-%.12s",
            digest, digest + 8, digest + 13, digest + 16, digest + 20);
}

static int parse_consumer_allowlist(ogs_yaml_iter_t *iter)
{
    ogs_yaml_iter_t array, item;

    ogs_yaml_iter_recurse(iter, &array);
    if (ogs_yaml_iter_type(&array) == YAML_SCALAR_NODE) {
        const char *v = ogs_yaml_iter_value(&array);
        if (v && v[0]) {
            snprintf(chf.consumers[0], sizeof(chf.consumers[0]), "%s", v);
            chf.consumer_count = 1;
        }
        return OGS_OK;
    }
    if (ogs_yaml_iter_type(&array) != YAML_SEQUENCE_NODE)
        return OGS_ERROR;

    do {
        if (!ogs_yaml_iter_next(&array))
            break;
        ogs_yaml_iter_recurse(&array, &item);
        if (ogs_yaml_iter_type(&item) != YAML_SCALAR_NODE)
            continue;
        if (chf.consumer_count >= OCS_CHF_MAX_CONSUMERS) {
            ogs_error("[ocs-chf] consumer_allowlist exceeds %d entries",
                    OCS_CHF_MAX_CONSUMERS);
            return OGS_ERROR;
        }
        snprintf(chf.consumers[chf.consumer_count],
                sizeof(chf.consumers[chf.consumer_count]), "%s",
                ogs_yaml_iter_value(&item));
        chf.consumer_count++;
    } while (ogs_yaml_iter_type(&array) == YAML_SEQUENCE_NODE);

    return OGS_OK;
}

static int parse_chf_section(ogs_yaml_iter_t *ocs_iter)
{
    ogs_yaml_iter_t chf_iter;
    bool have_server = false;
    int rv;

    ogs_yaml_iter_recurse(ocs_iter, &chf_iter);
    while (ogs_yaml_iter_next(&chf_iter)) {
        const char *key = ogs_yaml_iter_key(&chf_iter);

        if (!strcmp(key, "enabled")) {
            chf.enabled = ogs_yaml_iter_bool(&chf_iter);
        } else if (!strcmp(key, "max_request_bytes")) {
            const char *v = ogs_yaml_iter_value(&chf_iter);
            long long n = v ? atoll(v) : 0;
            if (n < 1024 || n > OCS_CHF_MAX_BODY_LIMIT) {
                ogs_error("[ocs-chf] max_request_bytes out of range: %s",
                        v ? v : "(null)");
                return OGS_ERROR;
            }
            chf.max_request_bytes = (size_t)n;
        } else if (!strcmp(key, "max_services")) {
            const char *v = ogs_yaml_iter_value(&chf_iter);
            int n = v ? atoi(v) : 0;
            if (n < 1 || n > OCS_GY_MAX_SERVICE_GROUPS) {
                ogs_error("[ocs-chf] max_services must be 1..%d",
                        OCS_GY_MAX_SERVICE_GROUPS);
                return OGS_ERROR;
            }
            chf.max_services = n;
        } else if (!strcmp(key, "nf_instance_id")) {
            const char *v = ogs_yaml_iter_value(&chf_iter);
            if (v && v[0])
                snprintf(chf.nf_instance_id, sizeof(chf.nf_instance_id),
                        "%s", v);
        } else if (!strcmp(key, "consumer_allowlist")) {
            if (parse_consumer_allowlist(&chf_iter) != OGS_OK)
                return OGS_ERROR;
            chf.consumer_restricted = chf.consumer_count > 0;
        } else if (!strcmp(key, "sbi")) {
            ogs_yaml_iter_t sbi_iter;
            ogs_yaml_iter_recurse(&chf_iter, &sbi_iter);
            while (ogs_yaml_iter_next(&sbi_iter)) {
                const char *sbi_key = ogs_yaml_iter_key(&sbi_iter);
                if (!strcmp(sbi_key, "server")) {
                    rv = ogs_sbi_context_parse_server_config(&sbi_iter,
                            "nchf-convergedcharging");
                    if (rv != OGS_OK) {
                        ogs_error("[ocs-chf] invalid sbi.server configuration");
                        return OGS_ERROR;
                    }
                    have_server = true;

                } else {
                    ogs_warn("[ocs-chf] unknown sbi key `%s`", sbi_key);
                }
            }
        } else if (!strcmp(key, "nrf")) {
            ogs_yaml_iter_t nrf_iter;
            ogs_yaml_iter_recurse(&chf_iter, &nrf_iter);
            while (ogs_yaml_iter_next(&nrf_iter)) {
                const char *nrf_key = ogs_yaml_iter_key(&nrf_iter);
                if (!strcmp(nrf_key, "enabled")) {
                    chf.nrf_enabled = ogs_yaml_iter_bool(&nrf_iter);
                } else if (!strcmp(nrf_key, "uri")) {
                    const char *v = ogs_yaml_iter_value(&nrf_iter);
                    if (v) snprintf(chf.nrf_uri, sizeof(chf.nrf_uri), "%s", v);
                } else if (!strcmp(nrf_key, "heartbeat")) {
                    const char *v = ogs_yaml_iter_value(&nrf_iter);
                    if (v) chf.nrf_heartbeat = atoi(v);
                } else if (!strcmp(nrf_key, "mode")) {
                    const char *v = ogs_yaml_iter_value(&nrf_iter);
                    if (v) snprintf(chf.nrf_mode,
                            sizeof(chf.nrf_mode), "%s", v);
                } else if (!strcmp(nrf_key, "scp")) {
                    ogs_yaml_iter_t scp_iter;
                    ogs_yaml_iter_recurse(&nrf_iter, &scp_iter);
                    while (ogs_yaml_iter_next(&scp_iter)) {
                        const char *sk = ogs_yaml_iter_key(&scp_iter);
                        if (!strcmp(sk, "uri")) {
                            const char *v = ogs_yaml_iter_value(&scp_iter);
                            if (v) snprintf(chf.nrf_scp_uri,
                                    sizeof(chf.nrf_scp_uri), "%s", v);
                        }
                    }
                } else if (!strcmp(nrf_key, "api_version")) {
                    const char *v = ogs_yaml_iter_value(&nrf_iter);
                    if (v) snprintf(chf.nrf_api_version,
                            sizeof(chf.nrf_api_version), "%s", v);
                } else if (!strcmp(nrf_key, "retry_interval")) {
                    const char *v = ogs_yaml_iter_value(&nrf_iter);
                    if (v) chf.nrf_retry = atoi(v);
                } else if (!strcmp(nrf_key, "fqdn")) {
                    const char *v = ogs_yaml_iter_value(&nrf_iter);
                    if (v) snprintf(chf.nrf_fqdn,
                            sizeof(chf.nrf_fqdn), "%s", v);
                } else if (!strcmp(nrf_key, "plmn_mcc")) {
                    const char *v = ogs_yaml_iter_value(&nrf_iter);
                    if (v) snprintf(chf.nrf_mcc, sizeof(chf.nrf_mcc), "%s", v);
                } else if (!strcmp(nrf_key, "plmn_mnc")) {
                    const char *v = ogs_yaml_iter_value(&nrf_iter);
                    if (v) snprintf(chf.nrf_mnc, sizeof(chf.nrf_mnc), "%s", v);
                } else if (!strcmp(nrf_key, "tls")) {
                    ogs_yaml_iter_t tls_iter;
                    ogs_yaml_iter_recurse(&nrf_iter, &tls_iter);
                    while (ogs_yaml_iter_next(&tls_iter)) {
                        const char *tls_key = ogs_yaml_iter_key(&tls_iter);
                        if (!strcmp(tls_key, "cacert")) {
                            const char *v = ogs_yaml_iter_value(&tls_iter);
                            if (v) snprintf(chf.nrf_tls_cacert,
                                    sizeof(chf.nrf_tls_cacert), "%s", v);
                        } else if (!strcmp(tls_key, "client_cert")) {
                            const char *v = ogs_yaml_iter_value(&tls_iter);
                            if (v) snprintf(chf.nrf_tls_cert,
                                    sizeof(chf.nrf_tls_cert), "%s", v);
                        } else if (!strcmp(tls_key, "client_key")) {
                            const char *v = ogs_yaml_iter_value(&tls_iter);
                            if (v) snprintf(chf.nrf_tls_key,
                                    sizeof(chf.nrf_tls_key), "%s", v);
                        } else if (!strcmp(tls_key, "insecure_skip_verify")) {
                            chf.nrf_insecure =
                                ogs_yaml_iter_bool(&tls_iter);
                        }
                    }
                }
            }
        } else {
            ogs_warn("[ocs-chf] unknown key `%s`", key);
        }
    }

    if (chf.enabled && !have_server) {
        ogs_error("[ocs-chf] enabled without sbi.server");
        return OGS_ERROR;
    }
    if (chf.nrf_enabled) {
        if (!strcmp(chf.nrf_mode, "direct")) {
            if (chf.nrf_scp_uri[0]) {
                ogs_error("[ocs-chf] nrf.mode=direct conflicts with nrf.scp.uri");
                return OGS_ERROR;
            }
            if (!chf.nrf_uri[0]) {
                ogs_error("[ocs-chf] nrf.mode=direct requires nrf.uri");
                return OGS_ERROR;
            }
            chf.nrf_uses_scp = false;
            snprintf(chf.nrf_mode_name, sizeof(chf.nrf_mode_name), "direct");
        } else if (!strcmp(chf.nrf_mode, "scp")) {
            if (!chf.nrf_scp_uri[0]) {
                ogs_error("[ocs-chf] nrf.mode=scp requires nrf.scp.uri");
                return OGS_ERROR;
            }
            chf.nrf_uses_scp = true;
            snprintf(chf.nrf_mode_name, sizeof(chf.nrf_mode_name), "scp");
        } else if (!strcmp(chf.nrf_mode, "auto") || !chf.nrf_mode[0]) {
            if (chf.nrf_scp_uri[0]) {
                chf.nrf_uses_scp = true;
                snprintf(chf.nrf_mode_name, sizeof(chf.nrf_mode_name), "scp");
            } else if (chf.nrf_uri[0]) {
                chf.nrf_uses_scp = false;
                snprintf(chf.nrf_mode_name, sizeof(chf.nrf_mode_name), "direct");
            } else {
                ogs_error("[ocs-chf] nrf.enabled requires nrf.uri or nrf.scp.uri");
                return OGS_ERROR;
            }
        } else {
            ogs_error("[ocs-chf] unknown nrf.mode '%s'", chf.nrf_mode);
            return OGS_ERROR;
        }
    }
    if (strcmp(chf.nrf_api_version, "v1") != 0) {
        ogs_error("[ocs-chf] unsupported nrf.api_version '%s' "
                  "(only v1 is implemented)", chf.nrf_api_version);
        return OGS_ERROR;
    }
    if (chf.nrf_heartbeat < 2 || chf.nrf_heartbeat > 3600) {
        ogs_error("[ocs-chf] nrf.heartbeat must be 2..3600");
        return OGS_ERROR;
    }
    if (chf.nrf_retry < 1 || chf.nrf_retry > 600) {
        ogs_error("[ocs-chf] nrf.retry_interval must be 1..600");
        return OGS_ERROR;
    }

    return OGS_OK;
}

int ocs_chf_parse_config(void)
{
    yaml_document_t *document = ogs_app()->document;
    ogs_yaml_iter_t root_iter;
    bool found = false;

    memset(&chf, 0, sizeof(chf));
    memset(&stats, 0, sizeof(stats));
    chf.max_request_bytes = OCS_CHF_DEFAULT_MAX_BODY;
    chf.max_services = OCS_GY_MAX_SERVICE_GROUPS;
    chf.nrf_heartbeat = 10;
    chf.nrf_retry = 5;
    snprintf(chf.nrf_mode, sizeof(chf.nrf_mode), "auto");
    snprintf(chf.nrf_api_version, sizeof(chf.nrf_api_version), "v1");
    snprintf(chf.scheme, sizeof(chf.scheme), "http");

    if (!document)
        return OGS_OK;

    ogs_yaml_iter_init(&root_iter, document);
    while (ogs_yaml_iter_next(&root_iter)) {
        const char *root_key = ogs_yaml_iter_key(&root_iter);
        if (strcmp(root_key, "ocs"))
            continue;

        {
            ogs_yaml_iter_t ocs_iter;
            ogs_yaml_iter_recurse(&root_iter, &ocs_iter);
            while (ogs_yaml_iter_next(&ocs_iter)) {
                const char *ocs_key = ogs_yaml_iter_key(&ocs_iter);
                if (strcmp(ocs_key, "chf"))
                    continue;
                found = true;
                /*
                 * The SBI context must exist before sbi.server entries are
                 * parsed. Creating it here means a bad listener fails startup
                 * instead of the first charging request.
                 */
                ogs_sbi_context_init(OpenAPI_nf_type_CHF);
                ogs_sbi_self()->tls.server.scheme =
                    (strcmp(chf.scheme, "https") == 0) ?
                        OpenAPI_uri_scheme_https : OpenAPI_uri_scheme_http;
                chf.sbi_context_ready = true;
                if (parse_chf_section(&ocs_iter) != OGS_OK)
                    return OGS_ERROR;
            }
        }
    }

    if (!found) {
        chf.enabled = false;
        return OGS_OK;
    }

    if (chf.enabled) {
        if (!chf.sbi_context_ready) {
            ogs_error("[ocs-chf] enabled without an initialised SBI context");
            return OGS_ERROR;
        }
        derive_instance_id();
    } else if (chf.sbi_context_ready) {
        /* The section exists but the service is off: leave no listener. */
        ogs_sbi_context_final();
        chf.sbi_context_ready = false;
    }

    return OGS_OK;
}

int ocs_chf_init(void)
{
    ogs_sbi_server_t *server = NULL;
    char buf[OGS_ADDRSTRLEN];

    if (!chf.enabled)
        return OGS_OK;

    server = ogs_sbi_server_first_by_interface("nchf-convergedcharging");
    if (server == NULL) {
        ogs_error("[ocs-chf] enabled but no Nchf listener was configured");
        return OGS_ERROR;
    }
    snprintf(chf.address, sizeof(chf.address), "%s", OGS_ADDR(server->node.addr, buf));
    chf.port = OGS_PORT(server->node.addr);
    snprintf(chf.scheme, sizeof(chf.scheme), "%s",
            server->scheme == OpenAPI_uri_scheme_https ? "https" : "http");

    if (ogs_sbi_server_start_all(ocs_chf_dispatch_request) != OGS_OK) {
        ogs_error("[ocs-chf] cannot start the SBI listener");
        return OGS_ERROR;
    }
    chf.started = true;

    ogs_info("[ocs-chf] enabled nf_instance=%s listener=%s://%s:%u "
             "services=%d max_body=%zu consumers=%d nrf=%s mode=%s peer=%s",
            chf.nf_instance_id, chf.scheme, chf.address, chf.port,
            chf.max_services, chf.max_request_bytes,
            chf.consumer_count, chf.nrf_enabled ? "configured" : "disabled",
            chf.nrf_mode_name[0] ? chf.nrf_mode_name : "disabled",
            chf.nrf_enabled ? (chf.nrf_uses_scp ? chf.nrf_scp_uri : chf.nrf_uri) : "-");

    if (ocs_chf_nrf_start() != 0) {
        /* Discovery failure must not disable a working charging listener. */
        ogs_error("[ocs-chf] NRF control thread failed to start");
    }

    return OGS_OK;
}

void ocs_chf_final(void)
{
    ocs_chf_nrf_stop();
    if (chf.started) {
        ogs_sbi_server_graceful_shutdown_all();
        ogs_sbi_server_stop_all();
        chf.started = false;
    }
    if (chf.sbi_context_ready) {
        ogs_sbi_context_final();
        chf.sbi_context_ready = false;
    }

    memset(&chf, 0, sizeof(chf));
}

bool ocs_chf_is_enabled(void)
{
    return chf.enabled;
}

bool ocs_chf_is_started(void)
{
    return chf.started;
}

bool ocs_chf_nrf_is_enabled(void)
{
    return chf.enabled && chf.nrf_enabled;
}

const char *ocs_chf_nrf_uri(void)
{
    return chf.nrf_uri;
}

bool ocs_chf_nrf_uses_scp(void)
{
    return chf.nrf_uses_scp;
}

const char *ocs_chf_nrf_scp_uri(void)
{
    return chf.nrf_scp_uri;
}

const char *ocs_chf_nrf_mode_name(void)
{
    return chf.nrf_mode_name;
}

const char *ocs_chf_nrf_api_version(void)
{
    return chf.nrf_api_version;
}

int ocs_chf_nrf_heartbeat_default(void)
{
    return chf.nrf_heartbeat;
}

int ocs_chf_nrf_retry_interval(void)
{
    return chf.nrf_retry;
}

void ocs_chf_nrf_tls(const char **cacert, const char **cert,
        const char **key, bool *insecure)
{
    if (cacert) *cacert = chf.nrf_tls_cacert[0] ? chf.nrf_tls_cacert : NULL;
    if (cert) *cert = chf.nrf_tls_cert[0] ? chf.nrf_tls_cert : NULL;
    if (key) *key = chf.nrf_tls_key[0] ? chf.nrf_tls_key : NULL;
    if (insecure) *insecure = chf.nrf_insecure;
}

char *ocs_chf_profile_alloc(void)
{
    cJSON *profile = build_nf_profile();
    char *json;

    if (!profile)
        return NULL;
    json = cJSON_PrintUnformatted(profile);
    cJSON_Delete(profile);
    return json;
}

const char *ocs_chf_instance_id(void)
{
    return chf.nf_instance_id;
}

int ocs_chf_consumer_allowed(const char *nf_instance_id)
{
    int i;

    if (!nf_instance_id || !nf_instance_id[0])
        return 0;
    if (!chf.consumer_restricted)
        return 1;
    for (i = 0; i < chf.consumer_count; i++) {
        if (!strcmp(chf.consumers[i], nf_instance_id))
            return 1;
    }
    return 0;
}

ocs_chf_stats_t *ocs_chf_stats(void)
{
    return &stats;
}

size_t ocs_chf_max_request_bytes(void)
{
    return chf.max_request_bytes;
}

int ocs_chf_max_services(void)
{
    return chf.max_services;
}

static cJSON *build_nf_profile(void)
{
    cJSON *profile = cJSON_CreateObject();
    cJSON *services = NULL;
    cJSON *service = NULL;
    cJSON *versions = NULL;
    cJSON *version = NULL;
    cJSON *addresses = NULL;
    char uri[256];

    if (!profile)
        return NULL;

    cJSON_AddStringToObject(profile, "nfInstanceId", chf.nf_instance_id);
    cJSON_AddStringToObject(profile, "nfType", "CHF");
    cJSON_AddStringToObject(profile, "nfStatus", "REGISTERED");
    cJSON_AddNumberToObject(profile, "heartBeatTimer", chf.nrf_heartbeat);
    if (chf.nrf_fqdn[0])
        cJSON_AddStringToObject(profile, "fqdn", chf.nrf_fqdn);
    if (chf.nrf_mcc[0] && chf.nrf_mnc[0]) {
        cJSON *plmn_list = cJSON_CreateArray();
        cJSON *plmn = cJSON_CreateObject();

        if (plmn_list && plmn) {
            cJSON_AddStringToObject(plmn, "mcc", chf.nrf_mcc);
            cJSON_AddStringToObject(plmn, "mnc", chf.nrf_mnc);
            cJSON_AddItemToArray(plmn_list, plmn);
            cJSON_AddItemToObject(profile, "plmnList", plmn_list);
        } else {
            if (plmn) cJSON_Delete(plmn);
            if (plmn_list) cJSON_Delete(plmn_list);
        }
    }

    addresses = cJSON_CreateArray();
    if (addresses) {
        cJSON_AddItemToArray(addresses,
                cJSON_CreateString(chf.address[0] ? chf.address : "127.0.0.1"));
        cJSON_AddItemToObject(profile, "ipv4Addresses", addresses);
    }

    services = cJSON_CreateArray();
    service = cJSON_CreateObject();
    if (!services || !service) {
        if (services) cJSON_Delete(services);
        if (service) cJSON_Delete(service);
        cJSON_Delete(profile);
        return NULL;
    }

    snprintf(uri, sizeof(uri), "%s://%s:%u/nchf-convergedcharging/%s",
            chf.scheme, chf.address[0] ? chf.address : "127.0.0.1",
            chf.port ? chf.port : OCS_CHF_DEFAULT_PORT,
            OCS_CHF_API_VERSION_URI);

    cJSON_AddStringToObject(service, "serviceInstanceId",
            "nchf-convergedcharging-1");
    cJSON_AddStringToObject(service, "serviceName",
            "nchf-convergedcharging");
    cJSON_AddStringToObject(service, "scheme", chf.scheme);
    cJSON_AddStringToObject(service, "nfServiceStatus",
            chf.started ? "REGISTERED" : "SUSPENDED");
    cJSON_AddStringToObject(service, "apiPrefix", uri);
    if (chf.nrf_fqdn[0])
        cJSON_AddStringToObject(service, "fqdn", chf.nrf_fqdn);
    {
        /*
         * Open5GS discovery derives the target endpoint from ipEndPoints
         * (scheme host/port); without it the SCP falls back to the FQDN and
         * default HTTP port 80. Advertise the real CHF listener address.
         */
        cJSON *endpoints = cJSON_CreateArray();
        cJSON *ep = cJSON_CreateObject();

        if (endpoints && ep) {
            cJSON_AddStringToObject(ep, "ipv4Address",
                    chf.address[0] ? chf.address : "127.0.0.1");
            cJSON_AddStringToObject(ep, "transport", "TCP");
            cJSON_AddNumberToObject(ep, "port",
                    chf.port ? chf.port : OCS_CHF_DEFAULT_PORT);
            cJSON_AddItemToArray(endpoints, ep);
            cJSON_AddItemToObject(service, "ipEndPoints", endpoints);
        } else {
            if (ep) cJSON_Delete(ep);
            if (endpoints) cJSON_Delete(endpoints);
        }
    }
    {
        cJSON *allowed = cJSON_CreateArray();

        if (allowed) {
            cJSON_AddItemToArray(allowed, cJSON_CreateString("SMF"));
            cJSON_AddItemToObject(service, "allowedNfTypes", allowed);
        }
    }

    versions = cJSON_CreateArray();
    version = cJSON_CreateObject();
    if (versions && version) {
        cJSON_AddStringToObject(version, "apiVersionInUri",
                OCS_CHF_API_VERSION_URI);
        cJSON_AddStringToObject(version, "apiFullVersion",
                OCS_CHF_API_VERSION);
        cJSON_AddItemToArray(versions, version);
        cJSON_AddItemToObject(service, "versions", versions);
    }

    cJSON_AddItemToArray(services, service);
    cJSON_AddItemToObject(profile, "nfServices", services);

    return profile;
}

size_t ocs_dump_chf_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    cJSON *root = NULL;
    cJSON *info = NULL;
    cJSON *profile = NULL;
    char *json = NULL;
    size_t len = 0;

    (void)connection;
    (void)page;
    (void)page_size;

    if (!buf || buflen == 0)
        return 0;

    root = cJSON_CreateObject();
    info = cJSON_CreateObject();
    if (!root || !info)
        goto end;

    cJSON_AddItemToObject(root, "chf_info", info);
    cJSON_AddBoolToObject(info, "enabled", chf.enabled);
    cJSON_AddBoolToObject(info, "started", chf.started);
    cJSON_AddStringToObject(info, "nfInstanceID", chf.nf_instance_id);
    cJSON_AddStringToObject(info, "nfType", "CHF");
    cJSON_AddStringToObject(info, "service", "nchf-convergedcharging");
    cJSON_AddStringToObject(info, "apiVersion", OCS_CHF_API_VERSION);
    cJSON_AddStringToObject(info, "apiVersionInUri", OCS_CHF_API_VERSION_URI);
    cJSON_AddStringToObject(info, "scheme", chf.scheme);
    cJSON_AddStringToObject(info, "address", chf.address);
    cJSON_AddNumberToObject(info, "port", chf.port);
    cJSON_AddNumberToObject(info, "maxRequestBytes",
            (double)chf.max_request_bytes);
    cJSON_AddNumberToObject(info, "maxServices", chf.max_services);
    cJSON_AddNumberToObject(info, "consumers", chf.consumer_count);
    {
        ocs_chf_nrf_info_t ni;

        ocs_chf_nrf_get_info(&ni);
        cJSON_AddBoolToObject(info, "nrfRegistration", ni.registered);
        cJSON_AddStringToObject(info, "nrfRegistrationState", ni.state);
        cJSON_AddStringToObject(info, "nrfRoutingMode", ni.routing_mode);
        cJSON_AddBoolToObject(info, "nrfUsesScp", ni.uses_scp);
        cJSON_AddStringToObject(info, "nrfLogicalTarget", ni.logical_nrf);
        cJSON_AddStringToObject(info, "nrfScpEndpoint", ni.scp_uri);
        cJSON_AddStringToObject(info, "nrfTransportPeer", ni.transport_peer);
        if (ni.last_success_at > 0) {
            char ts[32];
            struct tm tm;

            gmtime_r(&ni.last_success_at, &tm);
            strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
            cJSON_AddStringToObject(info, "nrfLastSuccessAt", ts);
        } else {
            cJSON_AddStringToObject(info, "nrfLastSuccessAt", "");
        }
        cJSON_AddStringToObject(info, "nrfLastError", ni.last_error);
        cJSON_AddNumberToObject(info, "nrfHeartbeatSeconds",
                ni.heartbeat_interval);
        cJSON_AddNumberToObject(info, "nrfRegisterCount",
                (double)ni.register_count);
        cJSON_AddNumberToObject(info, "nrfHeartbeatCount",
                (double)ni.heartbeat_count);
        cJSON_AddNumberToObject(info, "nrfDeregisterCount",
                (double)ni.deregister_count);
        cJSON_AddNumberToObject(info, "nrfFailureCount",
                (double)ni.failure_count);
    }

    {
        cJSON *s = cJSON_CreateObject();
        if (s) {
            cJSON_AddNumberToObject(s, "requests_total",
                    (double)stats.requests_total);
            cJSON_AddNumberToObject(s, "create_total",
                    (double)stats.create_total);
            cJSON_AddNumberToObject(s, "update_total",
                    (double)stats.update_total);
            cJSON_AddNumberToObject(s, "release_total",
                    (double)stats.release_total);
            cJSON_AddNumberToObject(s, "rejected_total",
                    (double)stats.rejected_total);
            cJSON_AddNumberToObject(s, "replay_total",
                    (double)stats.replay_total);
            cJSON_AddNumberToObject(s, "conflict_total",
                    (double)stats.conflict_total);
            cJSON_AddItemToObject(info, "stats", s);
        }
    }

    if (chf.enabled) {
        profile = build_nf_profile();
        if (profile)
            cJSON_AddItemToObject(info, "nfProfile", profile);
    }

    json = cJSON_PrintUnformatted(root);
    if (!json) goto end;

    len = strlen(json);
    if (len >= buflen) len = buflen - 1;
    memcpy(buf, json, len);
    buf[len] = '\0';

end:
    if (json) cJSON_free(json);
    if (root) cJSON_Delete(root);
    return len;
}
/*
 * CHF NRF lifecycle.
 */
#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ogs-core.h"

#include "sbi/openapi/external/cJSON.h"

#include "chf-context.h"
#include "chf-nrf.h"

#define NRF_RESPONSE_MAX (64 * 1024)

typedef struct nrf_state_s {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool running;
    bool stop;
    bool registered;
    char state[24];
    char last_error[160];
    int heartbeat_interval;
    time_t registered_at;
    time_t last_success_at;
    time_t next_at;
    uint64_t register_count;
    uint64_t heartbeat_count;
    uint64_t deregister_count;
    uint64_t failure_count;
} nrf_state_t;

static nrf_state_t nrf;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} response_buf_t;

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    response_buf_t *buf = userdata;
    size_t len = size * nmemb;

    if (buf->len + len + 1 > NRF_RESPONSE_MAX)
        return 0;
    if (buf->len + len + 1 > buf->cap) {
        size_t cap = buf->cap ? buf->cap : 512;

        while (cap < buf->len + len + 1)
            cap *= 2;
        {
            char *p = realloc(buf->data, cap);

            if (!p)
                return 0;
            buf->data = p;
            buf->cap = cap;
        }
    }
    memcpy(buf->data + buf->len, ptr, len);
    buf->len += len;
    buf->data[buf->len] = '\0';
    return len;
}

static CURL *nrf_curl;

static const char *transport_base(void)
{
    return ocs_chf_nrf_uses_scp() ? ocs_chf_nrf_scp_uri() :
        ocs_chf_nrf_uri();
}

static int http_call(const char *method, const char *url,
        const char *content_type, const char *body,
        long timeout_ms, long *status, char **response)
{
    CURL *curl = NULL;
    CURLcode rc;
    struct curl_slist *headers = NULL;
    response_buf_t buf;
    const char *cacert = NULL, *cert = NULL, *key = NULL;
    bool insecure = false;
    char hdr[160];

    memset(&buf, 0, sizeof(buf));
    if (status) *status = 0;
    if (response) *response = NULL;

    /*
     * One persistent easy handle keeps the HTTP/2 connection (and its
     * connection cache) across registration, heartbeat and deregistration;
     * this is what makes SCP mode hold a real transport connection.
     */
    if (!nrf_curl)
        nrf_curl = curl_easy_init();
    curl = nrf_curl;
    if (!curl)
        return -1;
    curl_easy_reset(curl);

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION,
            CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 2000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);

    headers = curl_slist_append(headers, "User-Agent: CHF");
    if (content_type) {
        snprintf(hdr, sizeof(hdr), "Content-Type: %s", content_type);
        headers = curl_slist_append(headers, hdr);
        headers = curl_slist_append(headers, "Accept: application/json");
    }
    if (ocs_chf_nrf_uses_scp()) {
        /*
         * SCP routing contract from the deployed Open5GS SCP:
         * User-Agent carries the requester NF type; discovery target/type and
         * service name select the logical service and force the SCP to route
         * Nnrf_NFManagement to the NRF.
         */
        headers = curl_slist_append(headers,
                "3gpp-Sbi-Discovery-target-nf-type: NRF");
        headers = curl_slist_append(headers,
                "3gpp-Sbi-Discovery-service-names: nnrf-nfm");
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    if (body) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    }
    if (method && strcmp(method, "GET"))
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);

    ocs_chf_nrf_tls(&cacert, &cert, &key, &insecure);
    if (cacert)
        curl_easy_setopt(curl, CURLOPT_CAINFO, cacert);
    if (cert)
        curl_easy_setopt(curl, CURLOPT_SSLCERT, cert);
    if (key)
        curl_easy_setopt(curl, CURLOPT_SSLKEY, key);
    if (insecure) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    rc = curl_easy_perform(curl);
    if (status)
        (void)curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, status);
    if (headers)
        curl_slist_free_all(headers);

    if (rc != CURLE_OK) {
        if (response && buf.data) {
            free(buf.data);
            buf.data = NULL;
        }
        return -1;
    }
    if (response)
        *response = buf.data;
    else if (buf.data)
        free(buf.data);
    return 0;
}

static void set_error(const char *msg)
{
    snprintf(nrf.last_error, sizeof(nrf.last_error), "%s", msg ? msg : "");
}

static int parse_heartbeat(const char *json, int fallback)
{
    cJSON *root;
    cJSON *item;
    int hb = fallback;

    if (!json || !json[0])
        return fallback;
    root = cJSON_Parse(json);
    if (!root)
        return fallback;
    item = cJSON_GetObjectItemCaseSensitive(root, "heartBeatTimer");
    if (cJSON_IsNumber(item) && item->valuedouble > 0 &&
        item->valuedouble <= 3600)
        hb = (int)item->valuedouble;
    /* Some NRF builds use the profile field name. */
    if (hb == fallback) {
        item = cJSON_GetObjectItemCaseSensitive(root, "heart_beat_timer");
        if (cJSON_IsNumber(item) && item->valuedouble > 0 &&
            item->valuedouble <= 3600)
            hb = (int)item->valuedouble;
    }
    cJSON_Delete(root);
    return hb;
}

static int do_register(void)
{
    char url[512];
    char *profile = NULL;
    char *response = NULL;
    long status = 0;
    int rc;
    const char *uri = transport_base();
    const char *id = ocs_chf_instance_id();

    if (!uri || !uri[0] || !id || !id[0])
        return -1;

    profile = ocs_chf_profile_alloc();
    if (!profile) {
        set_error("profile allocation failed");
        return -1;
    }

    snprintf(url, sizeof(url), "%s/nnrf-nfm/%s/nf-instances/%s",
            uri, ocs_chf_nrf_api_version(), id);
    rc = http_call("PUT", url, "application/json", profile, 5000,
            &status, &response);
    cJSON_free(profile);

    if (rc != 0) {
        set_error("NRF unreachable during NFRegister");
        free(response);
        return -1;
    }
    if (status != 200 && status != 201) {
        snprintf(nrf.last_error, sizeof(nrf.last_error),
                "NFRegister HTTP %ld", status);
        free(response);
        return -1;
    }

    nrf.heartbeat_interval = parse_heartbeat(response,
            ocs_chf_nrf_heartbeat_default());
    free(response);
    return 0;
}

static int do_heartbeat(void)
{
    char url[512];
    char *response = NULL;
    long status = 0;
    int rc;
    const char *uri = transport_base();
    const char *id = ocs_chf_instance_id();
    const char *body =
        "[{\"op\":\"replace\",\"path\":\"/nfStatus\","
        "\"value\":\"REGISTERED\"},"
        "{\"op\":\"replace\",\"path\":\"/load\",\"value\":0}]";

    snprintf(url, sizeof(url), "%s/nnrf-nfm/%s/nf-instances/%s",
            uri, ocs_chf_nrf_api_version(), id);
    rc = http_call("PATCH", url, "application/json-patch+json", body, 5000,
            &status, &response);
    free(response);

    if (rc != 0) {
        set_error("NRF unreachable during NFUpdate");
        return -1;
    }
    if (status == 404) {
        set_error("NRF lost the NF instance (404)");
        return -2;
    }
    if (status < 200 || status >= 300) {
        snprintf(nrf.last_error, sizeof(nrf.last_error),
                "NFUpdate HTTP %ld", status);
        return -1;
    }
    return 0;
}

static void do_deregister(void)
{
    char url[512];
    long status = 0;
    const char *uri = transport_base();
    const char *id = ocs_chf_instance_id();

    snprintf(url, sizeof(url), "%s/nnrf-nfm/%s/nf-instances/%s",
            uri, ocs_chf_nrf_api_version(), id);
    if (http_call("DELETE", url, NULL, NULL, 2000, &status, NULL) == 0 &&
        status >= 200 && status < 300) {
        nrf.deregister_count++;
        ogs_info("[ocs-chf] NRF deregistration complete (HTTP %ld)", status);
    } else {
        ogs_warn("[ocs-chf] NRF deregistration failed (HTTP %ld)", status);
    }
}

static void wait_until(time_t when)
{
    struct timespec ts;

    pthread_mutex_lock(&nrf.lock);
    while (!nrf.stop) {
        if (time(NULL) >= when)
            break;
        ts.tv_sec = when;
        ts.tv_nsec = 0;
        pthread_cond_timedwait(&nrf.cond, &nrf.lock, &ts);
    }
    pthread_mutex_unlock(&nrf.lock);
}

static void *nrf_thread(void *data)
{
    bool registered;

    (void)data;

    pthread_mutex_lock(&nrf.lock);
    snprintf(nrf.state, sizeof(nrf.state), "REGISTERING");
    pthread_mutex_unlock(&nrf.lock);

    for (;;) {
        bool stop;
        time_t now;

        pthread_mutex_lock(&nrf.lock);
        stop = nrf.stop;
        registered = nrf.registered;
        now = time(NULL);
        pthread_mutex_unlock(&nrf.lock);

        if (stop)
            break;

        if (!registered) {
            time_t next_at;

            pthread_mutex_lock(&nrf.lock);
            next_at = nrf.next_at;
            pthread_mutex_unlock(&nrf.lock);
            if (now < next_at) {
                wait_until(next_at);
                continue;
            }
            if (do_register() == 0) {
                pthread_mutex_lock(&nrf.lock);
                nrf.registered = true;
                nrf.register_count++;
                nrf.registered_at = time(NULL);
                nrf.last_success_at = nrf.registered_at;
                nrf.next_at = nrf.registered_at + nrf.heartbeat_interval;
                snprintf(nrf.state, sizeof(nrf.state), "REGISTERED");
                nrf.last_error[0] = '\0';
                pthread_mutex_unlock(&nrf.lock);
                ogs_info("[ocs-chf] NRF registration complete: id=%s hb=%ds",
                        ocs_chf_instance_id(), nrf.heartbeat_interval);
            } else {
                char err[160];

                pthread_mutex_lock(&nrf.lock);
                nrf.failure_count++;
                snprintf(nrf.state, sizeof(nrf.state), "DEGRADED");
                nrf.next_at = time(NULL) + ocs_chf_nrf_retry_interval();
                snprintf(err, sizeof(err), "%s", nrf.last_error);
                pthread_mutex_unlock(&nrf.lock);
                ogs_warn("[ocs-chf] NRF registration failed: %s "
                         "(retry in %ds)", err, ocs_chf_nrf_retry_interval());
            }
            continue;
        }

        if (now >= nrf.next_at) {
            int rc = do_heartbeat();

            if (rc == 0) {
                pthread_mutex_lock(&nrf.lock);
                nrf.heartbeat_count++;
                nrf.last_success_at = time(NULL);
                nrf.next_at = nrf.last_success_at + nrf.heartbeat_interval;
                snprintf(nrf.state, sizeof(nrf.state), "REGISTERED");
                nrf.last_error[0] = '\0';
                pthread_mutex_unlock(&nrf.lock);
            } else if (rc == -2) {
                /*
                 * A 404 can be a missing NRF registration resource or an SCP
                 * routing failure. Re-issue the registration through the same
                 * transport; only a successful PUT proves the instance was
                 * really missing. A routing failure stays in the failure path.
                 */
                if (do_register() == 0) {
                    pthread_mutex_lock(&nrf.lock);
                    nrf.register_count++;
                    nrf.last_success_at = time(NULL);
                    nrf.next_at = nrf.last_success_at +
                        nrf.heartbeat_interval;
                    snprintf(nrf.state, sizeof(nrf.state), "REGISTERED");
                    nrf.last_error[0] = '\0';
                    pthread_mutex_unlock(&nrf.lock);
                    ogs_warn("[ocs-chf] NRF instance missing; re-registered "
                             "via %s", ocs_chf_nrf_uses_scp() ? "SCP" : "NRF");
                } else {
                    time_t expiry;

                    pthread_mutex_lock(&nrf.lock);
                    nrf.failure_count++;
                    expiry = nrf.last_success_at +
                        3 * nrf.heartbeat_interval;
                    if (time(NULL) >= expiry) {
                        nrf.registered = false;
                        snprintf(nrf.state, sizeof(nrf.state), "EXPIRED");
                        nrf.next_at = time(NULL);
                    } else {
                        snprintf(nrf.state, sizeof(nrf.state), "DEGRADED");
                        nrf.next_at = time(NULL) +
                            ocs_chf_nrf_retry_interval();
                    }
                    pthread_mutex_unlock(&nrf.lock);
                    ogs_warn("[ocs-chf] heartbeat 404 could not be cleared "
                             "via %s: %s", ocs_chf_nrf_uses_scp() ?
                             "SCP" : "NRF", nrf.last_error);
                }
            } else {
                time_t expiry;

                pthread_mutex_lock(&nrf.lock);
                nrf.failure_count++;
                expiry = nrf.last_success_at + 3 * nrf.heartbeat_interval;
                if (time(NULL) >= expiry) {
                    nrf.registered = false;
                    snprintf(nrf.state, sizeof(nrf.state), "EXPIRED");
                    nrf.next_at = time(NULL);
                } else {
                    snprintf(nrf.state, sizeof(nrf.state), "DEGRADED");
                    nrf.next_at = time(NULL) +
                        ocs_chf_nrf_retry_interval();
                }
                pthread_mutex_unlock(&nrf.lock);
                ogs_warn("[ocs-chf] NRF heartbeat failed: %s", nrf.last_error);
            }
            continue;
        }

        {
            time_t next;

            pthread_mutex_lock(&nrf.lock);
            next = nrf.next_at;
            pthread_mutex_unlock(&nrf.lock);
            wait_until(next);
        }
    }

    pthread_mutex_lock(&nrf.lock);
    registered = nrf.registered;
    nrf.registered = false;
    snprintf(nrf.state, sizeof(nrf.state), "STOPPED");
    pthread_mutex_unlock(&nrf.lock);

    if (registered)
        do_deregister();

    return NULL;
}

int ocs_chf_nrf_start(void)
{
    if (!ocs_chf_nrf_is_enabled())
        return 0;
    if (!ocs_chf_is_started()) {
        ogs_warn("[ocs-chf] NRF registration skipped: listener not started");
        return 0;
    }

    memset(&nrf, 0, sizeof(nrf));
    pthread_mutex_init(&nrf.lock, NULL);
    pthread_cond_init(&nrf.cond, NULL);
    snprintf(nrf.state, sizeof(nrf.state), "IDLE");
    nrf.heartbeat_interval = ocs_chf_nrf_heartbeat_default();

    if (pthread_create(&nrf.thread, NULL, nrf_thread, NULL) != 0) {
        ogs_error("[ocs-chf] cannot start the NRF control thread");
        return -1;
    }
    nrf.running = true;
    return 0;
}

void ocs_chf_nrf_stop(void)
{
    if (!nrf.running)
        return;

    pthread_mutex_lock(&nrf.lock);
    nrf.stop = true;
    pthread_cond_broadcast(&nrf.cond);
    pthread_mutex_unlock(&nrf.lock);

    pthread_join(nrf.thread, NULL);
    if (nrf_curl) {
        curl_easy_cleanup(nrf_curl);
        nrf_curl = NULL;
    }
    nrf.running = false;
    pthread_cond_destroy(&nrf.cond);
    pthread_mutex_destroy(&nrf.lock);
}

void ocs_chf_nrf_get_info(ocs_chf_nrf_info_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->enabled = ocs_chf_nrf_is_enabled();
    out->uses_scp = ocs_chf_nrf_uses_scp();
    snprintf(out->routing_mode, sizeof(out->routing_mode), "%s",
            ocs_chf_nrf_mode_name());
    snprintf(out->scp_uri, sizeof(out->scp_uri), "%s",
            ocs_chf_nrf_scp_uri() ? ocs_chf_nrf_scp_uri() : "");
    snprintf(out->logical_nrf, sizeof(out->logical_nrf), "%s",
            ocs_chf_nrf_uri() ? ocs_chf_nrf_uri() : "");
    snprintf(out->transport_peer, sizeof(out->transport_peer), "%s",
            out->uses_scp ? out->scp_uri : out->logical_nrf);
    if (!nrf.running) {
        snprintf(out->state, sizeof(out->state),
                out->enabled ? "NOT_STARTED" : "DISABLED");
        return;
    }
    pthread_mutex_lock(&nrf.lock);
    out->registered = nrf.registered;
    snprintf(out->state, sizeof(out->state), "%s", nrf.state);
    snprintf(out->last_error, sizeof(out->last_error), "%s", nrf.last_error);
    out->heartbeat_interval = nrf.heartbeat_interval;
    out->registered_at = nrf.registered_at;
    out->last_success_at = nrf.last_success_at;
    out->register_count = nrf.register_count;
    out->heartbeat_count = nrf.heartbeat_count;
    out->deregister_count = nrf.deregister_count;
    out->failure_count = nrf.failure_count;
    pthread_mutex_unlock(&nrf.lock);
}
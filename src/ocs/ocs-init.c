/*
 * Copyright (C) 2026 by YGone
 *
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "ocs-context.h"
#include "ocs-event.h"
#include "ocs-sm.h"
#include "ocs-fd-path.h"
#include "ocs-db.h"
#include "ocs-fault.h"
#include "ocs-init.h"

#include "ogs-dbi.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <unistd.h>

#include "metrics.h"
#include "metrics/prometheus/json_pager.h"
#include "ocs-info.h"
#include "subscriber-info.h"
#include "balance-info.h"
#include "session-info.h"
#include "reservation-info.h"
#include "usage-info.h"
#include "event-info.h"
#include "billing-check.h"
#include "reconciliation.h"
#include "reconciliation-scanner.h"
#include "reconciliation-history.h"
#include "tariff-info.h"
#include "tariff-check.h"
#include "session-lifecycle.h"
#include "repair-engine.h"
#include "repair-review.h"
#include "chf-context.h"

#ifdef ENABLE_LIC
#include <lic_access/LicenseAccessInterface.h>
#endif

/* Restore OCS log domain after ogs-metrics.h redefined it */
#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

/* Timer: update Prometheus gauge metrics from MongoDB every 10 seconds */
#define METRICS_UPDATE_INTERVAL     ogs_time_from_sec(10)
static ogs_timer_t *t_metrics_update = NULL;

static void metrics_update_timer_cb(void *data)
{
    ocs_metrics_update_gauges_from_db();
    ogs_timer_start(t_metrics_update, METRICS_UPDATE_INTERVAL);
}

static ogs_thread_t *thread;
static void ocs_main(void *data);

static int initialized = 0;
static int instance_lock_fd = -1;
static int database_lock_fd = -1;

/*
 * Canonical key for the database writer lock.
 *
 * The lock must cover the same effective database even when two supported
 * configurations spell the URI differently: case-insensitive host names,
 * localhost versus 127.0.0.1, an explicit default port, credentials and query
 * options. The key keeps only host, non-default port and database name. A
 * deployment that reaches the same database through an unsupported alias (for
 * example a DNS name that resolves to the same server) is outside the declared
 * single-host scope; cross-host deployments still need an external guarantee.
 */
static void ocs_db_lock_key(const char *uri, char *out, size_t len)
{
    const char *scheme, *authority, *auth_end, *at, *hostpart, *host_end;
    const char *colon = NULL, *path;
    char host[256];
    size_t hlen, i;
    int port = 0;

    if (!out || len == 0)
        return;
    out[0] = '\0';
    if (!uri || !uri[0])
        return;

    scheme = strstr(uri, "://");
    if (!scheme) {
        snprintf(out, len, "%s", uri);
        return;
    }
    authority = scheme + 3;
    auth_end = authority;
    while (*auth_end && *auth_end != '/' && *auth_end != '?')
        auth_end++;

    at = NULL;
    for (const char *q = authority; q < auth_end; q++) {
        if (*q == '@')
            at = q;
    }
    hostpart = at ? at + 1 : authority;

    if (hostpart < auth_end && *hostpart == '[') {
        hostpart++;
        host_end = memchr(hostpart, ']', (size_t)(auth_end - hostpart));
        if (!host_end)
            host_end = auth_end;
        if (host_end + 1 < auth_end && host_end[1] == ':')
            colon = host_end + 1;
    } else {
        for (const char *q = hostpart; q < auth_end; q++) {
            if (*q == ':')
                colon = q;
        }
        host_end = colon ? colon : auth_end;
    }

    hlen = (size_t)(host_end - hostpart);
    if (hlen >= sizeof(host))
        hlen = sizeof(host) - 1;
    for (i = 0; i < hlen; i++)
        host[i] = (char)tolower((unsigned char)hostpart[i]);
    host[hlen] = '\0';
    if (strcmp(host, "localhost") == 0 ||
        strcmp(host, "::1") == 0 ||
        strcmp(host, "0:0:0:0:0:0:0:1") == 0)
        ogs_cpystrn(host, "127.0.0.1", sizeof(host));

    if (colon)
        port = atoi(colon + 1);

    path = auth_end;
    if (port > 0 && port != 27017)
        snprintf(out, len, "%s:%d%.*s", host, port,
                (int)strcspn(path, "?"), path);
    else
        snprintf(out, len, "%s%.*s", host, (int)strcspn(path, "?"), path);
}

/*
 * One OCS writer per configuration file (and therefore per host deployment).
 *
 * Admission tokens are reclaimed only when their owning incarnation is gone.
 * A different incarnation string is not proof of death, so the runtime must
 * enforce a single live writer instead of guessing. The lock is released by
 * the kernel on process exit, including a crash, which is exactly the point
 * at which startup recovery may reclaim the previous incarnation's tokens.
 */
static int ocs_acquire_instance_lock(void)
{
    const char *cfg = ogs_app()->file;
    char path[PATH_MAX];
    char pidbuf[32];
    int fd, n;

    if (!cfg || !cfg[0]) {
        ogs_warn("[ocs] no configuration path; single-instance lock skipped");
        return OGS_OK;
    }
    n = snprintf(path, sizeof(path), "%s.lock", cfg);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        ogs_error("[ocs] configuration path too long for the instance lock");
        return OGS_ERROR;
    }
    fd = open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) {
        ogs_error("[ocs] cannot open instance lock %s: %s", path,
                strerror(errno));
        return OGS_ERROR;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ogs_error("[ocs] another OCS instance already owns %s; refusing to "
                "start a second financial writer", path);
        close(fd);
        return OGS_ERROR;
    }
    if (ftruncate(fd, 0) == 0) {
        n = snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
        if (n > 0)
            (void)write(fd, pidbuf, (size_t)n);
    }
    instance_lock_fd = fd;
    ogs_info("[ocs] single-instance lock acquired: %s (pid %d)",
            path, (int)getpid());

    /*
     * Also fence the database URI, so two different configuration files that
     * point at the same database cannot both act as financial writers on this
     * host. Different hosts sharing a database still require an external
     * deployment-level single-writer guarantee.
     */
    if (ogs_app()->db_uri && ogs_app()->db_uri[0]) {
        ogs_sha256_ctx sha;
        uint8_t digest[OGS_SHA256_DIGEST_SIZE];
        char hex[OGS_SHA256_DIGEST_SIZE * 2 + 1];
        char dbkey[512];
        int i;

        ocs_db_lock_key(ogs_app()->db_uri, dbkey, sizeof(dbkey));
        ogs_info("[ocs] database writer key: %s", dbkey);
        ogs_sha256_init(&sha);
        ogs_sha256_update(&sha, (const uint8_t *)dbkey,
                (uint32_t)strlen(dbkey));
        ogs_sha256_final(&sha, digest);
        for (i = 0; i < OGS_SHA256_DIGEST_SIZE; i++)
            snprintf(hex + i * 2, 3, "%02x", digest[i]);
        hex[OGS_SHA256_DIGEST_SIZE * 2] = '\0';
        snprintf(path, sizeof(path), "/tmp/ocsd-db-%s.lock", hex);
        fd = open(path, O_RDWR | O_CREAT, 0600);
        if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ogs_error("[ocs] another OCS instance already owns database %s "
                    "(lock %s); refusing a second financial writer",
                    ogs_app()->db_uri, path);
            if (fd >= 0)
                close(fd);
            return OGS_ERROR;
        }
        database_lock_fd = fd;
        ogs_info("[ocs] database writer lock acquired: %s", path);
    }
    return OGS_OK;
}

int ocs_initialize(void)
{
    int rv;

#define APP_NAME "ocs"
    rv = ogs_app_parse_local_conf(APP_NAME);
    if (rv != OGS_OK) return rv;

    ocs_metrics_init();

    ocs_context_init();
    ocs_event_init();

    rv = ogs_log_config_domain(
            ogs_app()->logger.domain, ogs_app()->logger.level);
    if (rv != OGS_OK) return rv;

    rv = ocs_context_parse_config();
    if (rv != OGS_OK) return rv;

    /*
     * CHF configuration is parsed before the database opens so a malformed
     * listener cannot reach the first charging request. The listener itself
     * starts only after startup recovery has completed.
     */
    rv = ocs_chf_parse_config();
    if (rv != OGS_OK) return rv;

    rv = ocs_acquire_instance_lock();
    if (rv != OGS_OK) return rv;

    rv = ogs_metrics_context_parse_config(APP_NAME);
    if (rv != OGS_OK) return rv;

    if (ogs_app()->db_uri) {
        rv = ogs_dbi_init(ogs_app()->db_uri);
        if (rv != OGS_OK) {
            ogs_error("ogs_dbi_init() failed");
            return rv;
        }

        rv = ocs_db_init();
        if (rv != OGS_OK) {
            ogs_error("ocs_db_init() failed");
            return rv;
        }
    } else {
        ogs_warn("No db_uri configured, MongoDB disabled");
    }

    /*
     * Finish allocations interrupted by a crash before serving new work.
     * Runs after the database is open and before Diameter starts, so no
     * request can race the sweep.
     */
    if (ogs_mongoc()->client) {
        int recovered = ocs_db_gy_recover_allocations(NULL);

        if (recovered > 0)
            ogs_warn("[ocs] startup recovery completed %d interrupted "
                     "allocation(s)", recovered);
        else if (recovered < 0)
            ogs_error("[ocs] startup allocation recovery scan failed");
        {
            int released = ocs_db_gy_release_stale_admissions();

            if (released > 0)
                ogs_warn("[ocs] startup recovery released %d stale session "
                         "admission(s)", released);
        }
    }

    /*
     * Install the test-only failpoint hook after startup recovery, so recovery
     * itself can never trip an armed point. ocs_fault_init() refuses to arm
     * outside a verified isolated daemon and database.
     */
    ocs_fault_init();

    ogs_metrics_context_open(ogs_metrics_self());

    /* custom endpoint /ocs-info */
    ogs_metrics_register_custom_ep(ocs_dump_ocs_info, "/ocs-info");

    /* connection-aware endpoints (support ?imsi= query param) */
    ogs_metrics_register_custom_ep_conn(ocs_dump_subscriber_info, "/subscriber-info");
    ogs_metrics_register_custom_ep_conn(ocs_dump_balance_info, "/balance-info");
    ogs_metrics_register_custom_ep_conn(ocs_dump_session_info, "/session-info");
    ogs_metrics_register_custom_ep_conn(ocs_dump_reservation_info, "/reservation-info");
    ogs_metrics_register_custom_ep_conn(ocs_dump_usage_info, "/usage-info");
    ogs_metrics_register_custom_ep_conn(ocs_dump_event_info, "/event-info");
    ogs_metrics_register_custom_ep_conn(ocs_dump_billing_check, "/billing-check");
    ogs_metrics_register_custom_ep_conn(ocs_dump_reconciliation, "/reconciliation");
    ogs_metrics_register_custom_ep_conn(ocs_dump_reconciliation_scan, "/reconciliation/scan");
    ogs_metrics_register_custom_ep_conn(ocs_dump_reconciliation_anomalies, "/reconciliation/anomalies");
    ogs_metrics_register_custom_ep_conn(ocs_dump_reconciliation_history, "/reconciliation/history");
    ogs_metrics_register_custom_ep_conn(ocs_dump_tariff_info, "/tariff-info");
    ogs_metrics_register_custom_ep_conn(ocs_dump_tariff_check, "/tariff-check");
    ogs_metrics_register_custom_ep_conn(ocs_dump_repair_review, "/repair-review");
    ogs_metrics_register_custom_ep_conn(ocs_dump_chf_info, "/chf-info");


    /* Session lifecycle: init config and register endpoint */
    ocs_session_lifecycle_init();

    /* Reconciliation scanner: init overlap protection */
    ocs_recon_scanner_init();
    ogs_metrics_register_custom_ep_conn(
            ocs_dump_session_lifecycle_info, "/session-lifecycle-info");

    /*
     * Start the CHF SBI listener only after startup allocation recovery, so no
     * SBI request can race the recovery sweep. Disabled CHF is a no-op.
     */
    rv = ocs_chf_init();
    if (rv != OGS_OK) return rv;

    rv = ocs_fd_init();
    if (rv != OGS_OK) return rv;

    /* Startup lifecycle scan (dry-run, after DB is ready) */
    ocs_session_lifecycle_startup_scan();

    /* Record startup time for grace period enforcement */
    ocs_session_lifecycle_set_startup_time();

    /* Start periodic gauge update timer */
    t_metrics_update = ogs_timer_add(
            ogs_app()->timer_mgr, metrics_update_timer_cb, NULL);
    ogs_timer_start(t_metrics_update, METRICS_UPDATE_INTERVAL);

    thread = ogs_thread_create(ocs_main, NULL);
    if (!thread) return OGS_ERROR;

    #ifdef ENABLE_LIC
    if (!ocs_self()->lic_service_ip || !ocs_self()->ne_type ||
            !ocs_self()->auth_plmn) {
        ogs_fatal("license config incomplete: "
                "lic_service_ip/ne_type/auth_plmn are required");
        return OGS_ERROR;
    }
    authorizationDefault(ocs_self()->lic_service_ip, ocs_self()->lic_service_port, "xCloud", "xCloud@123", ocs_self()->ne_type, ocs_self()->auth_plmn, ocs_self()->timeout);
    #endif

    initialized = 1;

    return OGS_OK;
}

void ocs_terminate(void)
{
    if (!initialized) return;

    /* Stop lifecycle periodic scan timer */
    ocs_session_lifecycle_final();
    ocs_recon_scanner_final();

    /* Stop metrics update timer */
    if (t_metrics_update) {
        ogs_timer_stop(t_metrics_update);
        ogs_timer_delete(t_metrics_update);
        t_metrics_update = NULL;
    }

    ocs_event_term();

    ogs_thread_destroy(thread);

    ocs_fd_final();
    ocs_chf_final();
    ogs_metrics_context_close(ogs_metrics_self());
    ocs_db_final();
    ogs_dbi_final();
    ocs_context_final();
    ocs_metrics_final();
    ocs_event_final();

    return;
}

static void ocs_main(void *data)
{
    ogs_fsm_t ocs_sm;
    int rv;

    ogs_fsm_init(&ocs_sm, ocs_state_initial, ocs_state_final, 0);

    for ( ;; ) {
        ogs_pollset_poll(ogs_app()->pollset,
                ogs_timer_mgr_next(ogs_app()->timer_mgr));
        ogs_timer_mgr_expire(ogs_app()->timer_mgr);

        for ( ;; ) {
            ocs_event_t *e = NULL;
            rv = ogs_queue_trypop(ogs_app()->queue, (void**)&e);
            ogs_assert(rv != OGS_ERROR);

            if (rv == OGS_DONE)
                goto done;

            if (rv == OGS_RETRY)
                break;

            ogs_assert(e);

            ogs_fsm_dispatch(&ocs_sm, e);
            ocs_event_free(e);
        }
    }
done:
    ogs_fsm_fini(&ocs_sm, 0);
}
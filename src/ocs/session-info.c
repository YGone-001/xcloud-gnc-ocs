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

/*
 * Session-info JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/session-info
 * query: ?imsi=417010000000003  (optional)
 *        ?state=active           (optional)
 *        ?apn=internet           (optional)
 *        ?page=0&page_size=20   (optional, paginated list)
 *
 * curl -s "http://127.0.0.17:9090/session-info?imsi=417010000000003" | jq .
 * curl -s "http://127.0.0.17:9090/session-info?state=active" | jq .
 * curl -s "http://127.0.0.17:9090/session-info?imsi=417010000000003&state=active" | jq .
 */

#include <string.h>
#include <stdbool.h>
#include <limits.h>

#include "ogs-core.h"
#include "ocs-db.h"
#include "session-info.h"

#include "sbi/openapi/external/cJSON.h"
#include "metrics/prometheus/json_pager.h"

#include <microhttpd.h>

#ifndef SESSION_INFO_PAGE_SIZE_DEFAULT
#define SESSION_INFO_PAGE_SIZE_DEFAULT 100U
#endif

#ifndef SESSION_INFO_PAGE_SIZE_MAX
#define SESSION_INFO_PAGE_SIZE_MAX 500U
#endif

#define SESSION_INFO_MAX_BUF 512

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

static void add_session_json(cJSON *arr, const ocs_db_session_t *s)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;

    cJSON_AddStringToObject(obj, "session_id", s->session_id);
    cJSON_AddStringToObject(obj, "imsi", s->imsi);
    cJSON_AddStringToObject(obj, "apn", s->apn);
    cJSON_AddStringToObject(obj, "state", s->state);
    cJSON_AddNumberToObject(obj, "cc_request_number", (double)s->cc_request_number);
    cJSON_AddNumberToObject(obj, "granted_total", (double)s->granted_total);
    cJSON_AddNumberToObject(obj, "used_total", (double)s->used_total);
    cJSON_AddNumberToObject(obj, "rating_group", (double)s->rating_group);
    cJSON_AddNumberToObject(obj, "service_identifier", (double)s->service_identifier);
    cJSON_AddStringToObject(obj, "tariff_rule_id", s->tariff_rule_id);

    /* Ro fields */
    if (s->interface_type[0])
        cJSON_AddStringToObject(obj, "interface_type", s->interface_type);
    if (s->calling_party[0])
        cJSON_AddStringToObject(obj, "calling_party", s->calling_party);
    if (s->called_party[0])
        cJSON_AddStringToObject(obj, "called_party", s->called_party);
    if (s->service_context_id[0])
        cJSON_AddStringToObject(obj, "service_context_id", s->service_context_id);
    if (s->granted_seconds > 0)
        cJSON_AddNumberToObject(obj, "granted_seconds", (double)s->granted_seconds);
    if (s->used_seconds > 0)
        cJSON_AddNumberToObject(obj, "used_seconds", (double)s->used_seconds);
    if (s->charging_type[0])
        cJSON_AddStringToObject(obj, "charging_type", s->charging_type);

    /* Date fields: output string if non-empty, else null */
    if (s->started_at[0])
        cJSON_AddStringToObject(obj, "started_at", s->started_at);
    else
        cJSON_AddNullToObject(obj, "started_at");

    if (s->last_update_at[0])
        cJSON_AddStringToObject(obj, "last_update_at", s->last_update_at);
    else
        cJSON_AddNullToObject(obj, "last_update_at");

    if (s->closed_at[0])
        cJSON_AddStringToObject(obj, "closed_at", s->closed_at);
    else
        cJSON_AddNullToObject(obj, "closed_at");

    cJSON_AddItemToArray(arr, obj);
}

size_t ocs_dump_session_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Clamp page_size */
    if (page_size == 0) page_size = SESSION_INFO_PAGE_SIZE_DEFAULT;
    if (page_size > SESSION_INFO_PAGE_SIZE_MAX)
        page_size = SESSION_INFO_PAGE_SIZE_MAX;

    /* Read optional filters */
    const char *imsi = NULL;
    const char *state = NULL;
    const char *apn = NULL;
    const char *interface_type = NULL;

    if (connection) {
        imsi = get_query_param(connection, "imsi");
        state = get_query_param(connection, "state");
        apn = get_query_param(connection, "apn");
        interface_type = get_query_param(connection, "interface_type");
    }
    if (imsi && !*imsi) imsi = NULL;
    if (state && !*state) state = NULL;
    if (apn && !*apn) apn = NULL;
    if (interface_type && !*interface_type) interface_type = NULL;

    /*
     * When a single-field IMSI filter is given (and no other filters),
     * we bypass pagination for backward compat. Otherwise use pager.
     */
    const bool single_imsi = (imsi != NULL && !state && !apn && !interface_type);
    const bool use_pager = !single_imsi;

    size_t start_index = 0;
    if (use_pager) {
        if (page_size > SESSION_INFO_MAX_BUF)
            page_size = SESSION_INFO_MAX_BUF;
        start_index = json_pager_safe_start_index(false, page, page_size);
    }

    size_t fetch_limit = use_pager ? page_size : 1;

    ocs_db_session_t *sessions = ogs_calloc(
            fetch_limit > SESSION_INFO_MAX_BUF ? SESSION_INFO_MAX_BUF : fetch_limit,
            sizeof(ocs_db_session_t));
    if (!sessions) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t total_count = 0;
    int rv = ocs_db_list_sessions(
            single_imsi ? imsi : NULL, state, apn, interface_type,
            sessions, fetch_limit > SESSION_INFO_MAX_BUF ? SESSION_INFO_MAX_BUF : fetch_limit,
            &total_count);
    if (rv != OGS_OK) {
        ogs_free(sessions);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    /* Build JSON */
    cJSON *root = cJSON_CreateObject();
    if (!root) { ogs_free(sessions); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    cJSON *items = cJSON_CreateArray();
    if (!items) { cJSON_Delete(root); ogs_free(sessions); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    size_t emitted = 0;
    bool has_next = false;

    if (use_pager) {
        for (size_t i = 0; i < fetch_limit && i < total_count; i++) {
            int act = json_pager_advance(false, i, start_index, emitted, page_size, &has_next);
            if (act == 1) continue;
            if (act == 2) break;
            add_session_json(items, &sessions[i]);
            emitted++;
        }
    } else {
        for (size_t i = 0; i < fetch_limit; i++) {
            if (!sessions[i].session_id[0]) continue;
            add_session_json(items, &sessions[i]);
            emitted++;
        }
    }

    ogs_free(sessions);

    cJSON_AddItemToObjectCS(root, "session_info", items);

    if (use_pager) {
        json_pager_add_trailing(root, false, page, page_size,
                                emitted, has_next, "/session-info", false);
    } else {
        cJSON *pager = cJSON_CreateObject();
        if (pager) {
            cJSON_AddNumberToObject(pager, "total_count", (double)emitted);
            cJSON_AddItemToObjectCS(root, "pager", pager);
        }
    }

    return json_pager_finalize(root, buf, buflen);
}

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
 * Event-info JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/event-info
 * query: ?imsi=417010000000003  (optional)
 *        ?type=balance_adjust   (optional, maps to event_type field)
 *        ?action=add_data        (optional)
 *        ?operator=admin         (optional)
 *        ?page=0&page_size=20   (optional, paginated list)
 *
 * curl -s "http://127.0.0.17:9090/event-info?imsi=417010000000003" | jq .
 * curl -s "http://127.0.0.17:9090/event-info?type=cycle_reset" | jq .
 */

#include <string.h>
#include <stdbool.h>
#include <limits.h>

#include "ogs-core.h"
#include "ocs-db.h"
#include "event-info.h"

#include "sbi/openapi/external/cJSON.h"
#include "metrics/prometheus/json_pager.h"

#include <microhttpd.h>

#ifndef EVENT_INFO_PAGE_SIZE_DEFAULT
#define EVENT_INFO_PAGE_SIZE_DEFAULT 100U
#endif

#ifndef EVENT_INFO_PAGE_SIZE_MAX
#define EVENT_INFO_PAGE_SIZE_MAX 500U
#endif

#define EVENT_INFO_MAX_BUF 512

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

static void add_event_json(cJSON *arr, const ocs_db_event_t *e)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;

    cJSON_AddStringToObject(obj, "imsi", e->imsi);
    cJSON_AddStringToObject(obj, "event_type", e->event_type);

    if (e->action[0])
        cJSON_AddStringToObject(obj, "action", e->action);
    else
        cJSON_AddNullToObject(obj, "action");

    if (e->delta != 0)
        cJSON_AddNumberToObject(obj, "delta", (double)e->delta);

    if (e->reason[0])
        cJSON_AddStringToObject(obj, "reason", e->reason);
    else
        cJSON_AddNullToObject(obj, "reason");

    if (e->operator_name[0])
        cJSON_AddStringToObject(obj, "operator", e->operator_name);
    else
        cJSON_AddNullToObject(obj, "operator");

    if (e->source[0])
        cJSON_AddStringToObject(obj, "source", e->source);
    else
        cJSON_AddNullToObject(obj, "source");

    /* before/after balance snapshots */
    if (e->before_data_total != 0 || e->before_data_used != 0 ||
        e->before_data_reserved != 0 || e->before_data_available != 0) {
        cJSON *before = cJSON_CreateObject();
        if (before) {
            cJSON_AddNumberToObject(before, "data_total", (double)e->before_data_total);
            cJSON_AddNumberToObject(before, "data_used", (double)e->before_data_used);
            cJSON_AddNumberToObject(before, "data_reserved", (double)e->before_data_reserved);
            cJSON_AddNumberToObject(before, "data_available", (double)e->before_data_available);
            cJSON_AddItemToObjectCS(obj, "before", before);
        }
    }

    if (e->after_data_total != 0 || e->after_data_used != 0 ||
        e->after_data_reserved != 0 || e->after_data_available != 0) {
        cJSON *after = cJSON_CreateObject();
        if (after) {
            cJSON_AddNumberToObject(after, "data_total", (double)e->after_data_total);
            cJSON_AddNumberToObject(after, "data_used", (double)e->after_data_used);
            cJSON_AddNumberToObject(after, "data_reserved", (double)e->after_data_reserved);
            cJSON_AddNumberToObject(after, "data_available", (double)e->after_data_available);
            cJSON_AddItemToObjectCS(obj, "after", after);
        }
    }

    /* cycle_reset specific fields */
    if (strcmp(e->event_type, "cycle_reset") == 0) {
        cJSON_AddNumberToObject(obj, "data_total", (double)e->data_total);
        cJSON_AddNumberToObject(obj, "previous_used", (double)e->previous_used);
        cJSON_AddNumberToObject(obj, "previous_reserved", (double)e->previous_reserved);
        cJSON_AddNumberToObject(obj, "closed_sessions", (double)e->closed_sessions);
        cJSON_AddNumberToObject(obj, "closed_reservations", (double)e->closed_reservations);
    }

    if (e->created_at[0])
        cJSON_AddStringToObject(obj, "created_at", e->created_at);
    else
        cJSON_AddNullToObject(obj, "created_at");

    cJSON_AddItemToArray(arr, obj);
}

size_t ocs_dump_event_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    if (page_size == 0) page_size = EVENT_INFO_PAGE_SIZE_DEFAULT;
    if (page_size > EVENT_INFO_PAGE_SIZE_MAX)
        page_size = EVENT_INFO_PAGE_SIZE_MAX;

    /* Read optional filters */
    const char *imsi = NULL;
    const char *type = NULL;
    const char *action = NULL;
    const char *oper = NULL;

    if (connection) {
        imsi = get_query_param(connection, "imsi");
        type = get_query_param(connection, "type");
        action = get_query_param(connection, "action");
        oper = get_query_param(connection, "operator");
    }
    if (imsi && !*imsi) imsi = NULL;
    if (type && !*type) type = NULL;
    if (action && !*action) action = NULL;
    if (oper && !*oper) oper = NULL;

    const bool single_imsi = (imsi != NULL && !type && !action && !oper);
    const bool use_pager = !single_imsi;

    size_t start_index = 0;
    if (use_pager) {
        if (page_size > EVENT_INFO_MAX_BUF)
            page_size = EVENT_INFO_MAX_BUF;
        start_index = json_pager_safe_start_index(false, page, page_size);
    }

    size_t fetch_limit = use_pager ? page_size : 1;
    if (fetch_limit > EVENT_INFO_MAX_BUF) fetch_limit = EVENT_INFO_MAX_BUF;

    ocs_db_event_t *events = ogs_calloc(fetch_limit, sizeof(ocs_db_event_t));
    if (!events) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t total_count = 0;
    int rv = ocs_db_list_events(
            single_imsi ? imsi : NULL, type, action, oper,
            events, fetch_limit, &total_count);
    if (rv != OGS_OK) {
        ogs_free(events);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) { ogs_free(events); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    cJSON *items = cJSON_CreateArray();
    if (!items) { cJSON_Delete(root); ogs_free(events); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    size_t emitted = 0;
    bool has_next = false;

    if (use_pager) {
        for (size_t i = 0; i < fetch_limit && i < total_count; i++) {
            int act = json_pager_advance(false, i, start_index, emitted, page_size, &has_next);
            if (act == 1) continue;
            if (act == 2) break;
            add_event_json(items, &events[i]);
            emitted++;
        }
    } else {
        for (size_t i = 0; i < fetch_limit; i++) {
            if (!events[i].imsi[0]) continue;
            add_event_json(items, &events[i]);
            emitted++;
        }
    }

    ogs_free(events);

    cJSON_AddItemToObjectCS(root, "event_info", items);

    if (use_pager) {
        json_pager_add_trailing(root, false, page, page_size,
                                emitted, has_next, "/event-info", false);
    } else {
        cJSON *pager = cJSON_CreateObject();
        if (pager) {
            cJSON_AddNumberToObject(pager, "total_count", (double)emitted);
            cJSON_AddItemToObjectCS(root, "pager", pager);
        }
    }

    return json_pager_finalize(root, buf, buflen);
}

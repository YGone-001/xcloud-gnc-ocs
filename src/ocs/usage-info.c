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
 * Usage-info JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/usage-info
 * query: ?imsi=417010000000003       (optional)
 *        ?apn=internet                (optional)
 *        ?session_id=...              (optional)
 *        ?cc_request_type=UPDATE      (optional)
 *        ?charged=true                (optional)
 *        ?interface_type=gy|ro        (optional)
 *        ?charging_type=data_volume|voice_time|sms_event (optional)
 *        ?page=0&page_size=20        (optional, paginated list)
 *
 * curl -s "http://127.0.0.17:9090/usage-info?imsi=417010000000003" | jq .
 * curl -s "http://127.0.0.17:9090/usage-info?interface_type=gy" | jq .
 * curl -s "http://127.0.0.17:9090/usage-info?charging_type=sms_event" | jq .
 */

#include <string.h>
#include <stdbool.h>
#include <limits.h>

#include "ogs-core.h"
#include "ocs-db.h"
#include "usage-info.h"

#include "sbi/openapi/external/cJSON.h"
#include "metrics/prometheus/json_pager.h"

#include <microhttpd.h>

#ifndef USAGE_INFO_PAGE_SIZE_DEFAULT
#define USAGE_INFO_PAGE_SIZE_DEFAULT 100U
#endif

#ifndef USAGE_INFO_PAGE_SIZE_MAX
#define USAGE_INFO_PAGE_SIZE_MAX 500U
#endif

#define USAGE_INFO_MAX_BUF 512

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

static void add_usage_json(cJSON *arr, const ocs_db_usage_record_t *u)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;

    cJSON_AddStringToObject(obj, "session_id", u->session_id);
    cJSON_AddStringToObject(obj, "imsi", u->imsi);
    cJSON_AddStringToObject(obj, "apn", u->apn);
    cJSON_AddStringToObject(obj, "cc_request_type", u->cc_request_type);
    cJSON_AddNumberToObject(obj, "cc_request_number", (double)u->cc_request_number);
    cJSON_AddNumberToObject(obj, "input_octets", (double)u->input_octets);
    cJSON_AddNumberToObject(obj, "output_octets", (double)u->output_octets);
    cJSON_AddNumberToObject(obj, "total_octets", (double)u->total_octets);
    cJSON_AddStringToObject(obj, "charging_type", u->charging_type);
    cJSON_AddBoolToObject(obj, "charged", u->charged);
    cJSON_AddNumberToObject(obj, "result_code", (double)u->result_code);
    cJSON_AddNumberToObject(obj, "granted_octets", (double)u->granted_octets);
    cJSON_AddNumberToObject(obj, "validity_time", (double)u->validity_time);
    cJSON_AddBoolToObject(obj, "final_unit", u->final_unit);
    cJSON_AddNumberToObject(obj, "final_unit_action", (double)u->final_unit_action);
    cJSON_AddNumberToObject(obj, "rating_group", (double)u->rating_group);
    cJSON_AddNumberToObject(obj, "service_identifier", (double)u->service_identifier);
    cJSON_AddStringToObject(obj, "tariff_rule_id", u->tariff_rule_id);

    /* Ro fields */
    if (u->interface_type[0])
        cJSON_AddStringToObject(obj, "interface_type", u->interface_type);
    if (u->service_context_id[0])
        cJSON_AddStringToObject(obj, "service_context_id", u->service_context_id);
    if (u->granted_seconds > 0)
        cJSON_AddNumberToObject(obj, "granted_seconds", (double)u->granted_seconds);
    if (u->used_seconds > 0)
        cJSON_AddNumberToObject(obj, "used_seconds", (double)u->used_seconds);
    if (u->settled_reservation_seconds > 0)
        cJSON_AddNumberToObject(obj, "settled_reservation_seconds",
                (double)u->settled_reservation_seconds);
    if (u->released_seconds > 0)
        cJSON_AddNumberToObject(obj, "released_seconds",
                (double)u->released_seconds);
    if (u->overuse_seconds > 0)
        cJSON_AddNumberToObject(obj, "overuse_seconds",
                (double)u->overuse_seconds);

    if (u->created_at[0])
        cJSON_AddStringToObject(obj, "created_at", u->created_at);
    else
        cJSON_AddNullToObject(obj, "created_at");

    cJSON_AddItemToArray(arr, obj);
}

size_t ocs_dump_usage_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    if (page_size == 0) page_size = USAGE_INFO_PAGE_SIZE_DEFAULT;
    if (page_size > USAGE_INFO_PAGE_SIZE_MAX)
        page_size = USAGE_INFO_PAGE_SIZE_MAX;

    /* Read optional filters */
    const char *imsi = NULL;
    const char *apn = NULL;
    const char *sid = NULL;
    const char *ccrt = NULL;
    const char *charged_str = NULL;
    const char *interface_type = NULL;
    const char *charging_type = NULL;

    if (connection) {
        imsi = get_query_param(connection, "imsi");
        apn = get_query_param(connection, "apn");
        sid = get_query_param(connection, "session_id");
        ccrt = get_query_param(connection, "cc_request_type");
        charged_str = get_query_param(connection, "charged");
        interface_type = get_query_param(connection, "interface_type");
        charging_type = get_query_param(connection, "charging_type");
    }
    if (imsi && !*imsi) imsi = NULL;
    if (apn && !*apn) apn = NULL;
    if (sid && !*sid) sid = NULL;
    if (ccrt && !*ccrt) ccrt = NULL;
    if (charged_str && !*charged_str) charged_str = NULL;
    if (interface_type && !*interface_type) interface_type = NULL;
    if (charging_type && !*charging_type) charging_type = NULL;

    int charged_filter = -1; /* -1 = not set */
    if (charged_str) {
        if (strcmp(charged_str, "true") == 0 || strcmp(charged_str, "1") == 0)
            charged_filter = 1;
        else if (strcmp(charged_str, "false") == 0 || strcmp(charged_str, "0") == 0)
            charged_filter = 0;
    }

    const bool single_imsi = (imsi != NULL && !apn && !sid && !ccrt && charged_filter < 0 && !interface_type && !charging_type);
    const bool use_pager = !single_imsi;

    size_t start_index = 0;
    if (use_pager) {
        if (page_size > USAGE_INFO_MAX_BUF)
            page_size = USAGE_INFO_MAX_BUF;
        start_index = json_pager_safe_start_index(false, page, page_size);
    }

    size_t fetch_limit = use_pager ? page_size : 1;
    if (fetch_limit > USAGE_INFO_MAX_BUF) fetch_limit = USAGE_INFO_MAX_BUF;

    ocs_db_usage_record_t *records = ogs_calloc(fetch_limit, sizeof(ocs_db_usage_record_t));
    if (!records) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t total_count = 0;
    int rv = ocs_db_list_usage_records(
            single_imsi ? imsi : NULL, apn, sid, ccrt, charged_filter,
            interface_type, charging_type,
            records, fetch_limit, &total_count);
    if (rv != OGS_OK) {
        ogs_free(records);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) { ogs_free(records); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    cJSON *items = cJSON_CreateArray();
    if (!items) { cJSON_Delete(root); ogs_free(records); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    size_t emitted = 0;
    bool has_next = false;

    if (use_pager) {
        for (size_t i = 0; i < fetch_limit && i < total_count; i++) {
            int act = json_pager_advance(false, i, start_index, emitted, page_size, &has_next);
            if (act == 1) continue;
            if (act == 2) break;
            add_usage_json(items, &records[i]);
            emitted++;
        }
    } else {
        for (size_t i = 0; i < fetch_limit; i++) {
            if (!records[i].session_id[0]) continue;
            add_usage_json(items, &records[i]);
            emitted++;
        }
    }

    ogs_free(records);

    cJSON_AddItemToObjectCS(root, "usage_info", items);

    if (use_pager) {
        json_pager_add_trailing(root, false, page, page_size,
                                emitted, has_next, "/usage-info", false);
    } else {
        cJSON *pager = cJSON_CreateObject();
        if (pager) {
            cJSON_AddNumberToObject(pager, "total_count", (double)emitted);
            cJSON_AddItemToObjectCS(root, "pager", pager);
        }
    }

    return json_pager_finalize(root, buf, buflen);
}

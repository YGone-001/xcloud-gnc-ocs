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
 * Reservation-info JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/reservation-info
 * query: ?imsi=417010000000003  (optional)
 *        ?state=active           (optional)
 *        ?apn=internet           (optional)
 *        ?session_id=...         (optional)
 *        ?interface_type=gy|ro   (optional)
 *        ?page=0&page_size=20   (optional, paginated list)
 *
 * curl -s "http://127.0.0.17:9090/reservation-info?imsi=417010000000003" | jq .
 * curl -s "http://127.0.0.17:9090/reservation-info?state=active" | jq .
 * curl -s "http://127.0.0.17:9090/reservation-info?session_id=xxx" | jq .
 * curl -s "http://127.0.0.17:9090/reservation-info?interface_type=gy" | jq .
 */

#include <string.h>
#include <stdbool.h>
#include <limits.h>

#include "ogs-core.h"
#include "ocs-db.h"
#include "reservation-info.h"

#include "sbi/openapi/external/cJSON.h"
#include "metrics/prometheus/json_pager.h"

#include <microhttpd.h>

#ifndef RESERVATION_INFO_PAGE_SIZE_DEFAULT
#define RESERVATION_INFO_PAGE_SIZE_DEFAULT 100U
#endif

#ifndef RESERVATION_INFO_PAGE_SIZE_MAX
#define RESERVATION_INFO_PAGE_SIZE_MAX 500U
#endif

#define RESERVATION_INFO_MAX_BUF 512

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

static void add_reservation_json(cJSON *arr, const ocs_db_reservation_t *r)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;

    cJSON_AddStringToObject(obj, "session_id", r->session_id);
    cJSON_AddStringToObject(obj, "imsi", r->imsi);
    cJSON_AddStringToObject(obj, "apn", r->apn);
    cJSON_AddStringToObject(obj, "charging_type", r->charging_type);
    cJSON_AddStringToObject(obj, "grant_cc_request_type", r->grant_cc_request_type);
    cJSON_AddNumberToObject(obj, "grant_cc_request_number", (double)r->grant_cc_request_number);
    cJSON_AddNumberToObject(obj, "reserved_octets", (double)r->reserved_octets);
    cJSON_AddNumberToObject(obj, "used_octets", (double)r->used_octets);
    cJSON_AddNumberToObject(obj, "released_octets", (double)r->released_octets);
    cJSON_AddNumberToObject(obj, "overuse_octets", (double)r->overuse_octets);
    cJSON_AddNumberToObject(obj, "granted_octets", (double)r->granted_octets);
    cJSON_AddNumberToObject(obj, "validity_time", (double)r->validity_time);
    cJSON_AddBoolToObject(obj, "final_unit", r->final_unit);
    cJSON_AddNumberToObject(obj, "final_unit_action", (double)r->final_unit_action);
    cJSON_AddStringToObject(obj, "state", r->state);
    cJSON_AddNumberToObject(obj, "rating_group", (double)r->rating_group);
    cJSON_AddNumberToObject(obj, "service_identifier", (double)r->service_identifier);
    cJSON_AddStringToObject(obj, "tariff_rule_id", r->tariff_rule_id);

    if (r->created_at[0])
        cJSON_AddStringToObject(obj, "created_at", r->created_at);
    else
        cJSON_AddNullToObject(obj, "created_at");

    if (r->settled_at[0])
        cJSON_AddStringToObject(obj, "settled_at", r->settled_at);
    else
        cJSON_AddNullToObject(obj, "settled_at");

    if (r->closed_at[0])
        cJSON_AddStringToObject(obj, "closed_at", r->closed_at);
    else
        cJSON_AddNullToObject(obj, "closed_at");

    cJSON_AddItemToArray(arr, obj);
}

size_t ocs_dump_reservation_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Clamp page_size */
    if (page_size == 0) page_size = RESERVATION_INFO_PAGE_SIZE_DEFAULT;
    if (page_size > RESERVATION_INFO_PAGE_SIZE_MAX)
        page_size = RESERVATION_INFO_PAGE_SIZE_MAX;

    /* Read optional filters */
    const char *imsi = NULL;
    const char *state = NULL;
    const char *apn = NULL;
    const char *sid = NULL;
    const char *interface_type = NULL;

    if (connection) {
        imsi = get_query_param(connection, "imsi");
        state = get_query_param(connection, "state");
        apn = get_query_param(connection, "apn");
        sid = get_query_param(connection, "session_id");
        interface_type = get_query_param(connection, "interface_type");
    }
    if (imsi && !*imsi) imsi = NULL;
    if (state && !*state) state = NULL;
    if (apn && !*apn) apn = NULL;
    if (sid && !*sid) sid = NULL;
    if (interface_type && !*interface_type) interface_type = NULL;

    /*
     * When a single-field IMSI filter is given (and no other filters),
     * we bypass pagination. Otherwise use pager.
     */
    const bool single_imsi = (imsi != NULL && !state && !apn && !sid && !interface_type);
    const bool use_pager = !single_imsi;

    size_t start_index = 0;
    if (use_pager) {
        if (page_size > RESERVATION_INFO_MAX_BUF)
            page_size = RESERVATION_INFO_MAX_BUF;
        start_index = json_pager_safe_start_index(false, page, page_size);
    }

    size_t fetch_limit = use_pager ? page_size : 1;

    ocs_db_reservation_t *resv = ogs_calloc(
            fetch_limit > RESERVATION_INFO_MAX_BUF ? RESERVATION_INFO_MAX_BUF : fetch_limit,
            sizeof(ocs_db_reservation_t));
    if (!resv) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t total_count = 0;
    int rv = ocs_db_list_reservations(
            single_imsi ? imsi : NULL, state, apn, sid, interface_type,
            resv, fetch_limit > RESERVATION_INFO_MAX_BUF ? RESERVATION_INFO_MAX_BUF : fetch_limit,
            &total_count);
    if (rv != OGS_OK) {
        ogs_free(resv);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    /* Build JSON */
    cJSON *root = cJSON_CreateObject();
    if (!root) { ogs_free(resv); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    cJSON *items = cJSON_CreateArray();
    if (!items) { cJSON_Delete(root); ogs_free(resv); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    size_t emitted = 0;
    bool has_next = false;

    if (use_pager) {
        for (size_t i = 0; i < fetch_limit && i < total_count; i++) {
            int act = json_pager_advance(false, i, start_index, emitted, page_size, &has_next);
            if (act == 1) continue;
            if (act == 2) break;
            add_reservation_json(items, &resv[i]);
            emitted++;
        }
    } else {
        for (size_t i = 0; i < fetch_limit; i++) {
            if (!resv[i].session_id[0]) continue;
            add_reservation_json(items, &resv[i]);
            emitted++;
        }
    }

    ogs_free(resv);

    cJSON_AddItemToObjectCS(root, "reservation_info", items);

    if (use_pager) {
        json_pager_add_trailing(root, false, page, page_size,
                                emitted, has_next, "/reservation-info", false);
    } else {
        cJSON *pager = cJSON_CreateObject();
        if (pager) {
            cJSON_AddNumberToObject(pager, "total_count", (double)emitted);
            cJSON_AddItemToObjectCS(root, "pager", pager);
        }
    }

    return json_pager_finalize(root, buf, buflen);
}

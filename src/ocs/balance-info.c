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
 * Balance-info JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/balance-info
 * query: ?imsi=417010000000003  (optional, single balance)
 *        ?page=0&page_size=20   (optional, paginated list)
 *
 * curl -s "http://127.0.0.17:9090/balance-info?imsi=417010000000003" | jq .
 * curl -s "http://127.0.0.17:9090/balance-info?page=0&page_size=20" | jq .
 */

#include <string.h>
#include <stdbool.h>
#include <limits.h>

#include "ogs-core.h"
#include "ocs-db.h"
#include "balance-info.h"

#include "sbi/openapi/external/cJSON.h"
#include "metrics/prometheus/json_pager.h"

#include <microhttpd.h>

#ifndef BALANCE_INFO_PAGE_SIZE_DEFAULT
#define BALANCE_INFO_PAGE_SIZE_DEFAULT 100U
#endif

#ifndef BALANCE_INFO_PAGE_SIZE_MAX
#define BALANCE_INFO_PAGE_SIZE_MAX 500U
#endif

#define BALANCE_INFO_MAX_BUF 512

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

size_t ocs_dump_balance_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Clamp page_size */
    if (page_size == 0) page_size = BALANCE_INFO_PAGE_SIZE_DEFAULT;
    if (page_size > BALANCE_INFO_PAGE_SIZE_MAX)
        page_size = BALANCE_INFO_PAGE_SIZE_MAX;

    /* Read optional IMSI filter */
    const char *imsi = NULL;
    if (connection)
        imsi = get_query_param(connection, "imsi");
    if (imsi && !*imsi) imsi = NULL;

    const bool no_paging = (imsi != NULL);
    const bool use_pager = !no_paging;

    size_t start_index = 0;
    if (use_pager) {
        if (page_size > BALANCE_INFO_MAX_BUF)
            page_size = BALANCE_INFO_MAX_BUF;
        start_index = json_pager_safe_start_index(false, page, page_size);
    }

    size_t fetch_limit = use_pager ? page_size : 1;

    ocs_db_balance_t *bals = ogs_calloc(fetch_limit, sizeof(ocs_db_balance_t));
    if (!bals) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t total_count = 0;
    int rv = ocs_db_list_balances(imsi, bals, fetch_limit, &total_count);
    if (rv != OGS_OK) {
        ogs_free(bals);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    /* Build JSON */
    cJSON *root = cJSON_CreateObject();
    if (!root) { ogs_free(bals); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    cJSON *items = cJSON_CreateArray();
    if (!items) { cJSON_Delete(root); ogs_free(bals); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    size_t emitted = 0;
    bool has_next = false;

    if (use_pager) {
        for (size_t i = 0; i < fetch_limit && i < total_count; i++) {
            int act = json_pager_advance(false, i, start_index, emitted, page_size, &has_next);
            if (act == 1) continue;
            if (act == 2) break;

            cJSON *obj = cJSON_CreateObject();
            if (!obj) break;

            cJSON_AddStringToObject(obj, "imsi", bals[i].imsi);
            cJSON_AddNumberToObject(obj, "data_total", (double)bals[i].data_total);
            cJSON_AddNumberToObject(obj, "data_used", (double)bals[i].data_used);
            cJSON_AddNumberToObject(obj, "data_reserved", (double)bals[i].data_reserved);
            cJSON_AddNumberToObject(obj, "data_available", (double)bals[i].data_available);
            cJSON_AddNumberToObject(obj, "voice_total", (double)bals[i].voice_total);
            cJSON_AddNumberToObject(obj, "voice_used", (double)bals[i].voice_used);
            cJSON_AddNumberToObject(obj, "voice_reserved", (double)bals[i].voice_reserved);
            cJSON_AddNumberToObject(obj, "voice_available", (double)bals[i].voice_available);
            cJSON_AddNumberToObject(obj, "sms_total", (double)bals[i].sms_total);
            cJSON_AddNumberToObject(obj, "sms_used", (double)bals[i].sms_used);
            cJSON_AddNumberToObject(obj, "sms_available", (double)bals[i].sms_available);

            /* Balance invariant check */
            bool data_ok = (bals[i].data_total ==
                                 bals[i].data_used + bals[i].data_reserved + bals[i].data_available);
            bool voice_ok = (bals[i].voice_total ==
                                 bals[i].voice_used + bals[i].voice_reserved + bals[i].voice_available);
            bool sms_ok = (bals[i].sms_total ==
                                bals[i].sms_used + bals[i].sms_available);
            cJSON_AddBoolToObject(obj, "invariant_ok", data_ok && voice_ok && sms_ok);

            cJSON_AddItemToArray(items, obj);
            emitted++;
        }
    } else {
        for (size_t i = 0; i < fetch_limit; i++) {
            if (!bals[i].imsi[0]) continue;

            cJSON *obj = cJSON_CreateObject();
            if (!obj) break;

            cJSON_AddStringToObject(obj, "imsi", bals[i].imsi);
            cJSON_AddNumberToObject(obj, "data_total", (double)bals[i].data_total);
            cJSON_AddNumberToObject(obj, "data_used", (double)bals[i].data_used);
            cJSON_AddNumberToObject(obj, "data_reserved", (double)bals[i].data_reserved);
            cJSON_AddNumberToObject(obj, "data_available", (double)bals[i].data_available);
            cJSON_AddNumberToObject(obj, "voice_total", (double)bals[i].voice_total);
            cJSON_AddNumberToObject(obj, "voice_used", (double)bals[i].voice_used);
            cJSON_AddNumberToObject(obj, "voice_reserved", (double)bals[i].voice_reserved);
            cJSON_AddNumberToObject(obj, "voice_available", (double)bals[i].voice_available);
            cJSON_AddNumberToObject(obj, "sms_total", (double)bals[i].sms_total);
            cJSON_AddNumberToObject(obj, "sms_used", (double)bals[i].sms_used);
            cJSON_AddNumberToObject(obj, "sms_available", (double)bals[i].sms_available);

            bool data_ok = (bals[i].data_total ==
                                 bals[i].data_used + bals[i].data_reserved + bals[i].data_available);
            bool voice_ok = (bals[i].voice_total ==
                                 bals[i].voice_used + bals[i].voice_reserved + bals[i].voice_available);
            bool sms_ok = (bals[i].sms_total ==
                                bals[i].sms_used + bals[i].sms_available);
            cJSON_AddBoolToObject(obj, "invariant_ok", data_ok && voice_ok && sms_ok);

            cJSON_AddItemToArray(items, obj);
            emitted++;
        }
    }

    ogs_free(bals);

    cJSON_AddItemToObjectCS(root, "balance_info", items);

    if (use_pager) {
        json_pager_add_trailing(root, false, page, page_size,
                                emitted, has_next, "/balance-info", false);
    } else {
        cJSON *pager = cJSON_CreateObject();
        if (pager) {
            cJSON_AddNumberToObject(pager, "total_count", (double)emitted);
            cJSON_AddItemToObjectCS(root, "pager", pager);
        }
    }

    return json_pager_finalize(root, buf, buflen);
}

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
 * Subscriber-info JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/subscriber-info
 * query: ?imsi=417010000000003  (optional, single subscriber)
 *        ?page=0&page_size=20   (optional, paginated list)
 *
 * curl -s "http://127.0.0.17:9090/subscriber-info?imsi=417010000000003" | jq .
 * curl -s "http://127.0.0.17:9090/subscriber-info?page=0&page_size=20" | jq .
 */

#include <string.h>
#include <stdbool.h>
#include <limits.h>

#include "ogs-core.h"
#include "ocs-db.h"
#include "subscriber-info.h"

#include "sbi/openapi/external/cJSON.h"
#include "metrics/prometheus/json_pager.h"

#include <microhttpd.h>

#ifndef SUBSCRIBER_INFO_PAGE_SIZE_DEFAULT
#define SUBSCRIBER_INFO_PAGE_SIZE_DEFAULT 100U
#endif

#ifndef SUBSCRIBER_INFO_PAGE_SIZE_MAX
#define SUBSCRIBER_INFO_PAGE_SIZE_MAX 500U
#endif

/* Max subscribers we can buffer for a single page */
#define SUBSCRIBER_INFO_MAX_BUF 512

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

size_t ocs_dump_subscriber_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    /* Clamp page_size */
    if (page_size == 0) page_size = SUBSCRIBER_INFO_PAGE_SIZE_DEFAULT;
    if (page_size > SUBSCRIBER_INFO_PAGE_SIZE_MAX)
        page_size = SUBSCRIBER_INFO_PAGE_SIZE_MAX;

    /* Read optional IMSI filter */
    const char *imsi = NULL;
    if (connection)
        imsi = get_query_param(connection, "imsi");
    if (imsi && !*imsi) imsi = NULL;

    /*
     * When IMSI is given we bypass pagination: the result is 0 or 1 record.
     * Otherwise we use the json_pager helpers for paginated listing.
     */
    const bool no_paging = (imsi != NULL);
    const bool use_pager = !no_paging;

    size_t start_index = 0;
    if (use_pager) {
        if (page_size > SUBSCRIBER_INFO_MAX_BUF)
            page_size = SUBSCRIBER_INFO_MAX_BUF;
        start_index = json_pager_safe_start_index(false, page, page_size);
    }

    /*
     * We need total_count for the pager.  For IMSI lookups we only fetch
     * at most 1 record, so the buffer can be small.
     */
    size_t fetch_limit = use_pager ? page_size : 1;

    /* Allocate temporary DB result buffer */
    ocs_db_subscriber_t *subs = ogs_calloc(fetch_limit, sizeof(ocs_db_subscriber_t));
    if (!subs) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t total_count = 0;
    int rv = ocs_db_list_subscribers(imsi, subs, fetch_limit, &total_count);
    if (rv != OGS_OK) {
        ogs_free(subs);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    /* Build JSON */
    cJSON *root = cJSON_CreateObject();
    if (!root) { ogs_free(subs); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    cJSON *items = cJSON_CreateArray();
    if (!items) { cJSON_Delete(root); ogs_free(subs); if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; } if (buflen) buf[0] = '\0'; return 0; }

    size_t emitted = 0;
    bool has_next = false;

    if (use_pager) {
        /* Paginated: apply start_index / page_size window */
        for (size_t i = 0; i < fetch_limit && i < total_count; i++) {
            int act = json_pager_advance(false, i, start_index, emitted, page_size, &has_next);
            if (act == 1) continue;   /* skip (before window) */
            if (act == 2) break;      /* page full */

            cJSON *obj = cJSON_CreateObject();
            if (!obj) break;
            cJSON_AddStringToObject(obj, "imsi", subs[i].imsi);
            cJSON_AddStringToObject(obj, "status", subs[i].status);
            cJSON_AddStringToObject(obj, "plan_id", subs[i].plan_id);
            cJSON_AddItemToArray(items, obj);
            emitted++;
        }
    } else {
        /* IMSI lookup: emit the single result (if any) */
        for (size_t i = 0; i < fetch_limit; i++) {
            if (!subs[i].imsi[0]) continue;
            cJSON *obj = cJSON_CreateObject();
            if (!obj) break;
            cJSON_AddStringToObject(obj, "imsi", subs[i].imsi);
            cJSON_AddStringToObject(obj, "status", subs[i].status);
            cJSON_AddStringToObject(obj, "plan_id", subs[i].plan_id);
            cJSON_AddItemToArray(items, obj);
            emitted++;
        }
    }

    ogs_free(subs);

    cJSON_AddItemToObjectCS(root, "subscriber_info", items);

    if (use_pager) {
        json_pager_add_trailing(root, false, page, page_size,
                                emitted, has_next, "/subscriber-info", false);
    } else {
        /* IMSI lookup: just add total_count */
        cJSON *pager = cJSON_CreateObject();
        if (pager) {
            cJSON_AddNumberToObject(pager, "total_count", (double)emitted);
            cJSON_AddItemToObjectCS(root, "pager", pager);
        }
    }

    return json_pager_finalize(root, buf, buflen);
}

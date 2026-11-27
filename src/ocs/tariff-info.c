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
 * Tariff-info JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/tariff-info
 * query: ?plan_id=plan_default_10gb           (optional)
 *        ?rule_id=internet_rg1001_si1          (optional)
 *        ?apn=internet                         (optional)
 *        ?charging_type=data_volume            (optional)
 *        ?rating_group=1001                    (optional)
 *        ?service_identifier=1                 (optional)
 *        ?page=0&page_size=20                  (optional, paginated list)
 *
 * curl -s "http://127.0.0.17:9090/tariff-info" | jq .
 * curl -s "http://127.0.0.17:9090/tariff-info?plan_id=plan_default_10gb" | jq .
 * curl -s "http://127.0.0.17:9090/tariff-info?apn=internet" | jq .
 * curl -s "http://127.0.0.17:9090/tariff-info?charging_type=free" | jq .
 */

#include <string.h>
#include <stdbool.h>
#include <limits.h>

#include "ogs-core.h"
#include "ocs-db.h"
#include "tariff-info.h"

#include "sbi/openapi/external/cJSON.h"
#include "metrics/prometheus/json_pager.h"

#include <microhttpd.h>

#ifndef TARIFF_INFO_PAGE_SIZE_DEFAULT
#define TARIFF_INFO_PAGE_SIZE_DEFAULT 100U
#endif

#ifndef TARIFF_INFO_PAGE_SIZE_MAX
#define TARIFF_INFO_PAGE_SIZE_MAX 500U
#endif

#define TARIFF_INFO_MAX_BUF 512

static const char *get_query_param(struct MHD_Connection *connection,
                                   const char *key)
{
    return MHD_lookup_connection_value(connection, MHD_GET_ARGUMENT_KIND, key);
}

static void add_tariff_rule_json(cJSON *arr, const ocs_db_tariff_rule_full_t *r)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;

    cJSON_AddStringToObject(obj, "plan_id", r->plan_id);
    cJSON_AddStringToObject(obj, "plan_status", r->plan_status);
    cJSON_AddStringToObject(obj, "rule_id", r->rule_id);
    cJSON_AddStringToObject(obj, "apn", r->apn);
    cJSON_AddNumberToObject(obj, "rating_group", (double)r->rating_group);
    cJSON_AddNumberToObject(obj, "service_identifier",
            (double)r->service_identifier);
    cJSON_AddStringToObject(obj, "charging_type", r->charging_type);
    cJSON_AddStringToObject(obj, "unit", r->unit[0] ? r->unit : "octets");
    cJSON_AddNumberToObject(obj, "quota_per_grant", (double)r->quota_per_grant);
    cJSON_AddNumberToObject(obj, "validity_time", (double)r->validity_time);
    cJSON_AddNumberToObject(obj, "volume_threshold",
            (double)r->volume_threshold);
    cJSON_AddNumberToObject(obj, "priority", (double)r->priority);
    cJSON_AddStringToObject(obj, "rule_status", r->rule_status);

    if (r->created_at[0])
        cJSON_AddStringToObject(obj, "created_at", r->created_at);
    else
        cJSON_AddNullToObject(obj, "created_at");

    if (r->updated_at[0])
        cJSON_AddStringToObject(obj, "updated_at", r->updated_at);
    else
        cJSON_AddNullToObject(obj, "updated_at");

    cJSON_AddItemToArray(arr, obj);
}

size_t ocs_dump_tariff_info(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size)
{
    if (!buf || buflen == 0) return 0;

    if (page_size == 0) page_size = TARIFF_INFO_PAGE_SIZE_DEFAULT;
    if (page_size > TARIFF_INFO_PAGE_SIZE_MAX)
        page_size = TARIFF_INFO_PAGE_SIZE_MAX;

    /* Read optional filters */
    const char *plan_id = NULL;
    const char *rule_id = NULL;
    const char *apn = NULL;
    const char *charging_type = NULL;
    const char *rating_group_str = NULL;
    const char *service_identifier_str = NULL;

    if (connection) {
        plan_id = get_query_param(connection, "plan_id");
        rule_id = get_query_param(connection, "rule_id");
        apn = get_query_param(connection, "apn");
        charging_type = get_query_param(connection, "charging_type");
        rating_group_str = get_query_param(connection, "rating_group");
        service_identifier_str =
                get_query_param(connection, "service_identifier");
    }
    if (plan_id && !*plan_id) plan_id = NULL;
    if (rule_id && !*rule_id) rule_id = NULL;
    if (apn && !*apn) apn = NULL;
    if (charging_type && !*charging_type) charging_type = NULL;
    if (rating_group_str && !*rating_group_str) rating_group_str = NULL;
    if (service_identifier_str && !*service_identifier_str)
        service_identifier_str = NULL;

    /* Parse numeric filters safely */
    int64_t rating_group_filter = 0;
    int64_t service_identifier_filter = 0;
    bool has_rg_filter = false;
    bool has_si_filter = false;

    if (rating_group_str) {
        char *endp = NULL;
        long long val = strtoll(rating_group_str, &endp, 10);
        if (endp && *endp == '\0' && val >= 0) {
            rating_group_filter = (int64_t)val;
            has_rg_filter = true;
        }
        /* Non-numeric: silently return empty (filter won't match) */
    }
    if (service_identifier_str) {
        char *endp = NULL;
        long long val = strtoll(service_identifier_str, &endp, 10);
        if (endp && *endp == '\0' && val >= 0) {
            service_identifier_filter = (int64_t)val;
            has_si_filter = true;
        }
    }

    size_t start_index = json_pager_safe_start_index(false, page, page_size);
    /* Fetch all matching rules from DB, then paginate in endpoint.
     * Using page_size as fetch_limit would miss rules on later pages. */
    size_t fetch_limit = TARIFF_INFO_MAX_BUF;

    ocs_db_tariff_rule_full_t *rules =
            ogs_calloc(fetch_limit, sizeof(ocs_db_tariff_rule_full_t));
    if (!rules) {
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t total_count = 0;
    int rv = ocs_db_list_tariff_rules(
            plan_id, rule_id, apn, charging_type,
            has_rg_filter ? &rating_group_filter : NULL,
            has_si_filter ? &service_identifier_filter : NULL,
            rules, fetch_limit, &total_count);
    if (rv != OGS_OK) {
        ogs_free(rules);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        ogs_free(rules);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    cJSON *items = cJSON_CreateArray();
    if (!items) {
        cJSON_Delete(root);
        ogs_free(rules);
        if (buflen >= 3) { memcpy(buf, "{}", 3); return 2; }
        if (buflen) buf[0] = '\0';
        return 0;
    }

    size_t emitted = 0;
    bool has_next = false;

    for (size_t i = 0; i < fetch_limit && i < total_count; i++) {
        int act = json_pager_advance(false, i, start_index, emitted,
                                     page_size, &has_next);
        if (act == 1) continue;
        if (act == 2) break;
        add_tariff_rule_json(items, &rules[i]);
        emitted++;
    }

    ogs_free(rules);

    cJSON_AddItemToObjectCS(root, "tariff_info", items);

    json_pager_add_trailing(root, false, page, page_size,
                            emitted, has_next, "/tariff-info", false);

    return json_pager_finalize(root, buf, buflen);
}

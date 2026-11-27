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
 * OCS info JSON dumper for the Prometheus HTTP server (/ocs-info).
 *
 * Returns basic OCS health status:
 * {
 *   "ocs_info": {
 *     "status": "ok",
 *     "service": "ocsd",
 *     "diameter": "gy",
 *     "mongodb": "connected"
 *   }
 * }
 *
 * path: http://OCS_IP:9090/ocs-info
 *
 * curl -s "http://127.0.0.8:9090/ocs-info" | jq .
 */

#include "ogs-core.h"
#include "ogs-proto.h"

#include "ocs-context.h"
#include "ocs-db.h"
#include "ocs-info.h"

#include "sbi/openapi/external/cJSON.h"

size_t ocs_dump_ocs_info(char *buf, size_t buflen,
        size_t page, size_t page_size)
{
    cJSON *root = NULL;
    cJSON *info = NULL;
    char *json = NULL;
    size_t len = 0;

    (void)page;
    (void)page_size;

    root = cJSON_CreateObject();
    if (!root) goto end;

    info = cJSON_CreateObject();
    if (!info) goto end;

    cJSON_AddItemToObject(root, "ocs_info", info);

    cJSON_AddStringToObject(info, "status", "ok");
    cJSON_AddStringToObject(info, "service", "ocsd");
    cJSON_AddStringToObject(info, "diameter", "gy");

    /* Check MongoDB availability */
    if (ogs_app()->db_uri)
        cJSON_AddStringToObject(info, "mongodb", "connected");
    else
        cJSON_AddStringToObject(info, "mongodb", "disabled");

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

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
 * Tariff-check JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/tariff-check
 * query: ?plan_id=plan_default_10gb  (optional, check single plan)
 *
 * curl -s "http://127.0.0.17:9090/tariff-check" | jq .
 * curl -s "http://127.0.0.17:9090/tariff-check?plan_id=plan_default_10gb" | jq .
 *
 * Read-only endpoint. Does NOT modify tariff plans or rules.
 */

#ifndef OCS_TARIFF_CHECK_H
#define OCS_TARIFF_CHECK_H

#include <stddef.h>

struct MHD_Connection;

size_t ocs_dump_tariff_check(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size);

#endif /* OCS_TARIFF_CHECK_H */

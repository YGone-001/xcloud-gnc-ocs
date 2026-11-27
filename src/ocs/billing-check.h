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
 * Billing-check JSON endpoint for the Prometheus HTTP server.
 *
 * path: http://OCS_IP:9090/billing-check
 * query: ?imsi=417010000000003  (optional, single subscriber check)
 *
 * curl -s "http://127.0.0.17:9090/billing-check" | jq .
 * curl -s "http://127.0.0.17:9090/billing-check?imsi=417010000000003" | jq .
 */

#ifndef OCS_BILLING_CHECK_H
#define OCS_BILLING_CHECK_H

#include <stddef.h>

struct MHD_Connection;

size_t ocs_dump_billing_check(struct MHD_Connection *connection,
        char *buf, size_t buflen, size_t page, size_t page_size);

#endif /* OCS_BILLING_CHECK_H */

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

#include "ocs-event.h"
#include "ogs-app.h"

static OGS_POOL(pool, ocs_event_t);

void ocs_event_init(void)
{
    ogs_pool_init(&pool, ogs_app()->pool.event);
}

void ocs_event_term(void)
{
    ogs_queue_term(ogs_app()->queue);
    ogs_pollset_notify(ogs_app()->pollset);
}

void ocs_event_final(void)
{
    ogs_pool_final(&pool);
}

ocs_event_t *ocs_event_new(ocs_event_e id)
{
    ocs_event_t *e = NULL;

    ogs_pool_alloc(&pool, &e);
    ogs_assert(e);
    memset(e, 0, sizeof(*e));

    e->id = id;

    return e;
}

void ocs_event_free(ocs_event_t *e)
{
    ogs_assert(e);
    ogs_pool_free(&pool, e);
}

const char *ocs_event_get_name(ocs_event_t *e)
{
    if (e == NULL)
        return OGS_FSM_NAME_INIT_SIG;

    switch (e->id) {
    case OGS_FSM_ENTRY_SIG:
        return OGS_FSM_NAME_ENTRY_SIG;
    case OGS_FSM_EXIT_SIG:
        return OGS_FSM_NAME_EXIT_SIG;

    default:
       break;
    }

    return "UNKNOWN_EVENT";
}

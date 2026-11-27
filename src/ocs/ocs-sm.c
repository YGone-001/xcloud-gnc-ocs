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

#include "ocs-sm.h"
#include "ocs-context.h"
#include "ocs-event.h"

void ocs_state_initial(ogs_fsm_t *s, ocs_event_t *e)
{
    ocs_sm_debug(e);

    ogs_assert(s);
}

void ocs_state_final(ogs_fsm_t *s, ocs_event_t *e)
{
    ocs_sm_debug(e);

    ogs_assert(s);
}

void ocs_state_operational(ogs_fsm_t *s, ocs_event_t *e)
{
    ocs_sm_debug(e);

    ogs_assert(s);

    switch (e->id) {
    case OGS_FSM_ENTRY_SIG:
        break;

    case OGS_FSM_EXIT_SIG:
        break;

    default:
        ogs_error("No handler for event %s", ocs_event_get_name(e));
        break;
    }
}

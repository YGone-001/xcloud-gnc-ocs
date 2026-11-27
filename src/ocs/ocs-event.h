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

#ifndef OCS_EVENT_H
#define OCS_EVENT_H

#include "ogs-proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OCS_EVT_BASE = OGS_MAX_NUM_OF_PROTO_EVENT,

    OCS_EVT_TOP,
} ocs_event_e;

typedef struct ocs_event_s {
    int id;
    int timer_id;
} ocs_event_t;

void ocs_event_init(void);
void ocs_event_term(void);
void ocs_event_final(void);

ocs_event_t *ocs_event_new(ocs_event_e id);
void ocs_event_free(ocs_event_t *e);

const char *ocs_event_get_name(ocs_event_t *e);

#ifdef __cplusplus
}
#endif

#endif /* OCS_EVENT_H */

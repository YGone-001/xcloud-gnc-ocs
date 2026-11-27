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

#ifndef OCS_FD_PATH_H
#define OCS_FD_PATH_H

#ifdef __cplusplus
extern "C" {
#endif

int ocs_fd_init(void);
void ocs_fd_final(void);

int ocs_gy_init(void);
void ocs_gy_final(void);

/*
 * Shared dict objects resolved in ocs_gy_init(),
 * used by both Gy and Ro path.
 */
extern struct dict_object *Granted_Service_Unit;
extern struct dict_object *Validity_Time;
extern struct dict_object *Final_Unit_Indication;
extern struct dict_object *Final_Unit_Action;
extern struct dict_object *Rating_Group;

#ifdef __cplusplus
}
#endif

#endif /* OCS_FD_PATH_H */

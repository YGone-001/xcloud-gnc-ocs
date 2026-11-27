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

#ifndef OCS_RO_PATH_H
#define OCS_RO_PATH_H

#ifdef __cplusplus
extern "C" {
#endif

int ocs_ro_init(void);
void ocs_ro_final(void);

/*
 * Detect whether a CCR is Ro (IMS charging) by inspecting
 * Service-Context-Id or IMS-Information AVP.
 * Returns true if the CCR is Ro, false if it should be handled as Gy.
 */
bool ocs_ro_is_ro_ccr(struct msg *qry);

/*
 * Handle an Ro CCR (CCR-I or CCR-T).
 * Called from ocs_gy_ccr_cb() after Ro detection.
 * Returns 0 on success (CCA sent), or error.
 */
int ocs_ro_handle_ccr(struct msg **msg, struct avp *avp,
        struct session *sess, void *opaque,
        enum disp_action *act,
        uint32_t cc_request_type, uint32_t cc_request_number,
        os0_t sid, char *imsi);

#ifdef __cplusplus
}
#endif

#endif /* OCS_RO_PATH_H */

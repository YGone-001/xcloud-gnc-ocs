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

#include "ogs-app.h"
#include "ocs-context.h"
#include "ocs-fd-path.h"
#include "ocs-ro-path.h"
#include "ocs-db.h"
#include "ocs-gy-service.h"
#include "ocs-gy-exec.h"
#include "metrics.h"

/* Restore OCS log domain after ogs-metrics.h redefined it */
#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

#include "ogs-diameter-common.h"
#include "ogs-diameter-gy.h"

/* Default quota: 10 MB */
#define OCS_DEFAULT_QUOTA_BYTES     10485760
/* Default validity: 300 seconds */
#define OCS_DEFAULT_VALIDITY_TIME   300

/* Buffer sizes (3GPP stable values) */
#define OCS_MAX_IMSI_BCD_LEN    15
#define OCS_MAX_APN_LEN         100

/*
 * Dict objects not exported by lib/diameter/gy.
 * Non-static so ocs-ro-path.c can reuse them.
 */
struct dict_object *Granted_Service_Unit = NULL;
struct dict_object *Validity_Time = NULL;
struct dict_object *Final_Unit_Indication = NULL;
struct dict_object *Final_Unit_Action = NULL;
struct dict_object *Rating_Group = NULL;

struct sess_state {
    int placeholder;
};

static struct session_handler *ocs_gy_reg = NULL;
static struct disp_hdl *hdl_gy_fb = NULL;
static struct disp_hdl *hdl_gy_ccr = NULL;

static int ocs_gy_add_final_unit_indication(
        struct avp *mscc, int32_t action);

static void ocs_gy_state_cleanup(
        struct sess_state *sess_data, os0_t sid, void *opaque)
{
    /* Phase 4: no per-session state to free */
}

/*
 * Build and send an error CCA with mandatory AVPs.
 * Includes Auth-Application-Id, CC-Request-Type, CC-Request-Number.
 */
static int ocs_gy_send_error_cca(
        struct msg **msg, const char *rescode,
        uint32_t cc_request_type, uint32_t cc_request_number)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    union avp_value val;
    int ret;

    ret = fd_msg_new_answer_from_req(fd_g_config->cnf_dict, msg, 0);
    if (ret != 0) {
        ogs_error("fd_msg_new_answer_from_req failed: %d", ret);
        return ret;
    }
    ans = *msg;

    /* Auth-Application-Id = Gy (4) */
    ret = fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp);
    if (ret != 0) {
        ogs_error("Auth-Application-Id new failed: %d", ret);
    } else {
        val.u32 = OGS_DIAM_GY_APPLICATION_ID;
        fd_msg_avp_setvalue(avp, &val);
        fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp);
    }

    /* CC-Request-Type */
    avp = NULL;
    ret = fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp);
    if (ret != 0) {
        ogs_error("CC-Request-Type new failed: %d", ret);
    } else {
        val.u32 = cc_request_type;
        fd_msg_avp_setvalue(avp, &val);
        fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp);
    }

    /* CC-Request-Number */
    avp = NULL;
    ret = fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp);
    if (ret != 0) {
        ogs_error("CC-Request-Number new failed: %d", ret);
    } else {
        val.u32 = cc_request_number;
        fd_msg_avp_setvalue(avp, &val);
        fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp);
    }

    /* Result-Code */
    fd_msg_rescode_set(ans, (char *)rescode, NULL, NULL, 1);

    fd_msg_send(msg, NULL, NULL);
    return 0;
}

/* Group-level failure code used while multi-service execution is unsupported. */
#define OCS_GY_GROUP_RESULT_UNSUPPORTED 5012

static const char *ocs_gy_group_status_reason(ocs_gy_group_status_t status)
{
    switch (status) {
    case OCS_GY_GROUP_OK: return "ok";
    case OCS_GY_GROUP_MISSING_APN: return "missing_apn";
    case OCS_GY_GROUP_DUPLICATE_IDENTITY: return "duplicate_identity";
    case OCS_GY_GROUP_CONFLICTING_UNITS: return "conflicting_units";
    case OCS_GY_GROUP_INVALID_IDENTIFIER: return "invalid_identifier";
    case OCS_GY_GROUP_OVERSIZED: return "too_many_groups";
    }
    return "unknown";
}

/*
 * Build a CCA that echoes every decoded service group with a group-level
 * failure code. Used only when multi-service financial execution is refused:
 * no Granted-Service-Unit is emitted, so the peer can never mistake the answer
 * for an authorization.
 */
static int ocs_gy_send_cca_multi(struct msg **msg, os0_t sid,
        const char *imsi, const char *apn, uint32_t cc_request_type,
        uint32_t cc_request_number, const ocs_gy_request_t *req,
        const char *reason)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    union avp_value val;
    int i;

    (void)sid;

    CHECK_FCT(fd_msg_new_answer_from_req(fd_g_config->cnf_dict, msg, 0));
    ans = *msg;

    CHECK_FCT(fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp));
    val.u32 = OGS_DIAM_GY_APPLICATION_ID;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    avp = NULL;
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp));
    val.u32 = cc_request_type;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    avp = NULL;
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp));
    val.u32 = cc_request_number;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    for (i = 0; i < req->count; i++) {
        const ocs_gy_service_group_t *g = &req->groups[i];
        struct avp *mscc = NULL;
        struct avp *rc = NULL;

        CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_multiple_services_cc, 0,
                &mscc));

        if (g->service.rating_group_present && Rating_Group) {
            struct avp *rg = NULL;

            CHECK_FCT(fd_msg_avp_new(Rating_Group, 0, &rg));
            val.u32 = g->service.rating_group;
            CHECK_FCT(fd_msg_avp_setvalue(rg, &val));
            CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, rg));
        }
        if (g->service.service_identifier_present &&
            ogs_diam_gy_service_id) {
            struct avp *si = NULL;

            CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_service_id, 0, &si));
            val.u32 = g->service.service_identifier;
            CHECK_FCT(fd_msg_avp_setvalue(si, &val));
            CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, si));
        }

        if (ogs_diam_result_code) {
            CHECK_FCT(fd_msg_avp_new(ogs_diam_result_code, 0, &rc));
            val.u32 = OCS_GY_GROUP_RESULT_UNSUPPORTED;
            CHECK_FCT(fd_msg_avp_setvalue(rc, &val));
            CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, rc));
        }

        CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, mscc));
    }

    fd_msg_rescode_set(ans, (char *)"DIAMETER_UNABLE_TO_COMPLY",
            reason ? (char *)reason : NULL, NULL, 1);

    ogs_warn("[ocs] multi-service request refused: imsi=%s apn=%s "
             "session=%s cc_request_type=%u groups=%d reason=%s",
            imsi && imsi[0] ? imsi : "unknown",
            apn && apn[0] ? apn : "unknown",
            sid ? (char *)sid : "unknown",
            cc_request_type, req->total, reason ? reason : "unsupported");

    CHECK_FCT(fd_msg_send(msg, NULL, NULL));
    return 0;
}

/*
 * Build a CCA from committed per-service outcomes.
 *
 * Each MSCC reflects what was durably recorded: a grant only when a
 * reservation was actually allocated, the group Result-Code, validity and
 * Final-Unit-Indication. A CCR-T answer carries no MSCC, matching the
 * single-service contract.
 */
/*
 * Effective grant for a CCA group.
 *
 * A stored outcome keeps the historical grant. The CCA may advertise it only
 * while this request still owns an active reservation (or the service is
 * explicitly free) and the overall answer is success. A quarantined 5012, a
 * replay after session closure and an older request superseded by a newer one
 * must answer with grant 0 and Final-Unit-Indication TERMINATE instead of a
 * stale usable Granted-Service-Unit.
 */
static void ocs_gy_effective_grant(const ocs_db_gy_outcome_t *o,
        const ocs_db_gy_group_t *g, os0_t sid, const char *apn,
        uint32_t cc_request_type, uint32_t cc_request_number,
        int64_t *grant, int *final_unit, int *final_unit_action)
{
    int backed = 0;

    *grant = g->granted_octets;
    *final_unit = g->final_unit;
    *final_unit_action = g->final_unit_action;

    if (*grant > 0 && o->cca_result == 2001) {
        if (strcmp(g->charging_type, "free") == 0) {
            backed = 1;
        } else if (cc_request_type ==
                OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST ||
                cc_request_type ==
                OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST) {
            int64_t reserved = 0;
            int this_grant = 0;
            const char *gtype = cc_request_type ==
                    OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST ?
                    "INITIAL" : "UPDATE";

            if (ocs_db_active_reservation_granted_by(
                        sid ? (char *)sid : "", apn,
                        g->rating_group, g->rating_group_present,
                        g->service_identifier, g->service_identifier_present,
                        gtype, (int)cc_request_number,
                        &reserved, &this_grant) == OGS_OK &&
                this_grant && reserved > 0)
                backed = 1;
        }
    }
    if (*grant > 0 && !backed) {
        *grant = 0;
        *final_unit = 1;
        *final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
    }
}

static int ocs_gy_send_cca_outcome(struct msg **msg, os0_t sid,
        const char *imsi, const char *apn, uint32_t cc_request_type,
        uint32_t cc_request_number, const ocs_db_gy_outcome_t *o,
        const char *reason)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    union avp_value val;
    int i;

    (void)sid;

    CHECK_FCT(fd_msg_new_answer_from_req(fd_g_config->cnf_dict, msg, 0));
    ans = *msg;

    CHECK_FCT(fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp));
    val.u32 = OGS_DIAM_GY_APPLICATION_ID;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    avp = NULL;
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp));
    val.u32 = cc_request_type;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    avp = NULL;
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp));
    val.u32 = cc_request_number;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    if (cc_request_type != OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST) {
        for (i = 0; i < o->group_count; i++) {
            const ocs_db_gy_group_t *g = &o->groups[i];
            struct avp *mscc = NULL;
            struct avp *rc = NULL;
            int64_t grant;
            int final_unit;
            int final_unit_action;

            ocs_gy_effective_grant(o, g, sid, apn, cc_request_type,
                    cc_request_number, &grant, &final_unit,
                    &final_unit_action);

            CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_multiple_services_cc, 0,
                    &mscc));

            if (g->rating_group_present && Rating_Group) {
                struct avp *rg = NULL;

                CHECK_FCT(fd_msg_avp_new(Rating_Group, 0, &rg));
                val.u32 = g->rating_group;
                CHECK_FCT(fd_msg_avp_setvalue(rg, &val));
                CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, rg));
            }
            if (g->service_identifier_present && ogs_diam_gy_service_id) {
                struct avp *si = NULL;

                CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_service_id, 0, &si));
                val.u32 = g->service_identifier;
                CHECK_FCT(fd_msg_avp_setvalue(si, &val));
                CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, si));
            }

            if (grant > 0) {
                struct avp *gsu = NULL;
                struct avp *oct = NULL;

                CHECK_FCT(fd_msg_avp_new(Granted_Service_Unit, 0, &gsu));
                CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_total_octets, 0,
                        &oct));
                val.u64 = (uint64_t)grant;
                CHECK_FCT(fd_msg_avp_setvalue(oct, &val));
                CHECK_FCT(fd_msg_avp_add(gsu, MSG_BRW_LAST_CHILD, oct));
                CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, gsu));
            }

            if (g->validity_time > 0) {
                struct avp *vt = NULL;

                CHECK_FCT(fd_msg_avp_new(Validity_Time, 0, &vt));
                val.u32 = g->validity_time;
                CHECK_FCT(fd_msg_avp_setvalue(vt, &val));
                CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, vt));
            }

            if (final_unit) {
                CHECK_FCT(ocs_gy_add_final_unit_indication(mscc,
                        final_unit_action));
            }

            if (ogs_diam_result_code) {
                CHECK_FCT(fd_msg_avp_new(ogs_diam_result_code, 0, &rc));
                val.u32 = g->result_code;
                CHECK_FCT(fd_msg_avp_setvalue(rc, &val));
                CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, rc));
            }

            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, mscc));
        }
    }

    fd_msg_rescode_set(ans,
            o->cca_result == 2001 ? (char *)"DIAMETER_SUCCESS" :
                (char *)"DIAMETER_UNABLE_TO_COMPLY",
            reason ? (char *)reason : NULL, NULL, 1);

    for (i = 0; i < o->group_count; i++) {
        const ocs_db_gy_group_t *g = &o->groups[i];
        int64_t grant;
        int final_unit;
        int final_unit_action;

        ocs_gy_effective_grant(o, g, sid, apn, cc_request_type,
                cc_request_number, &grant, &final_unit,
                &final_unit_action);

        ogs_info("[ocs] CCA multi imsi=%s session=%s type=%u order=%d "
                 "rg=%u si=%u rule=%s granted=%lld stored=%lld result=%u "
                 "final_unit=%d",
                imsi && imsi[0] ? imsi : "unknown",
                sid ? (char *)sid : "unknown", cc_request_type, i,
                g->rating_group, g->service_identifier,
                g->rule_id[0] ? g->rule_id : "-",
                (long long)grant, (long long)g->granted_octets,
                g->result_code, final_unit);
    }

    CHECK_FCT(fd_msg_send(msg, NULL, NULL));
    return 0;
}

/*
 * Build and send CCA for CCR-I.
 * granted_octets: dynamically calculated from balance and tariff plan.
 * validity_time: from tariff plan or default.
 * Returns 0 on success, or a Diameter error code.
 */
/*
 * Add Final-Unit-Indication grouped AVP to MSCC.
 * Final-Unit-Indication (430):
 *   Final-Unit-Action (449) = action (0=TERMINATE)
 */
static int ocs_gy_add_final_unit_indication(
        struct avp *mscc, int32_t action)
{
    struct avp *fui_avp = NULL;
    struct avp *action_avp = NULL;
    union avp_value val;

    CHECK_FCT(fd_msg_avp_new(Final_Unit_Indication, 0, &fui_avp));

    CHECK_FCT(fd_msg_avp_new(Final_Unit_Action, 0, &action_avp));
    val.i32 = action;
    CHECK_FCT(fd_msg_avp_setvalue(action_avp, &val));
    CHECK_FCT(fd_msg_avp_add(fui_avp, MSG_BRW_LAST_CHILD, action_avp));

    CHECK_FCT(fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, fui_avp));

    return 0;
}

/*
 * Gy CCR callback.
 * Phase 5: handles CCR-I, CCR-U, CCR-T.
 */
/*
 * Used-Service-Unit octet interpretation (RFC 4006 section 8.27, TS 32.299).
 *
 * A Used-Service-Unit carries either CC-Total-Octets or the directional
 * counters CC-Input-Octets / CC-Output-Octets, and may carry both. The total
 * is authoritative when present; directional counters are never added on top
 * of it, otherwise a single report would be charged twice. CCR-U and CCR-T
 * share this helper so their semantics cannot drift apart again.
 */
typedef struct {
    uint64_t total;
    uint64_t input;
    uint64_t output;
    int have_total;
    int have_input;
    int have_output;
} ocs_gy_used_units_t;

static int ocs_gy_avp_u64(struct avp *parent, struct dict_object *what,
        uint64_t *value, int *present)
{
    struct avp *found = NULL;
    struct avp_hdr *hdr = NULL;

    *present = 0;
    *value = 0;

    if (!parent || !what)
        return OGS_OK;
    if (fd_avp_search_avp(parent, what, &found) != 0 || !found)
        return OGS_OK;
    if (fd_msg_avp_hdr(found, &hdr) != 0 || !hdr || !hdr->avp_value) {
        ogs_error("[ocs] malformed used-unit AVP parent=%p", (void *)parent);
        return OGS_ERROR;
    }
    *value = hdr->avp_value->u64;
    *present = 1;
    return OGS_OK;
}

static int ocs_gy_parse_used_units(struct avp *usu, ocs_gy_used_units_t *u)
{
    memset(u, 0, sizeof(*u));

    if (ocs_gy_avp_u64(usu, ogs_diam_gy_cc_total_octets, &u->total,
                &u->have_total) != OGS_OK ||
        ocs_gy_avp_u64(usu, ogs_diam_gy_cc_input_octets, &u->input,
                &u->have_input) != OGS_OK ||
        ocs_gy_avp_u64(usu, ogs_diam_gy_cc_output_octets, &u->output,
                &u->have_output) != OGS_OK)
        return OGS_ERROR;

    if (u->have_total && (u->have_input || u->have_output) &&
        u->total != u->input + u->output) {
        ogs_warn("[ocs] used-unit total/directional mismatch "
                 "total=%lu input=%lu output=%lu (total is authoritative)",
                (unsigned long)u->total, (unsigned long)u->input,
                (unsigned long)u->output);
    }

    return OGS_OK;
}

/*
 * Resolve the number of octets to charge. Returns 0 on success, -1 when the
 * reported units cannot be represented, in which case no accounting mutation
 * may happen (adding directional counters must never wrap uint64).
 */
static int ocs_gy_used_units_total(const ocs_gy_used_units_t *u,
        uint64_t *total)
{
    if (u->have_total) {
        /*
         * An explicit non-zero total is authoritative. A zero total together
         * with non-zero directional counters is a known malformed encoding:
         * treating it as zero would undercharge, so the counters are used and
         * the inconsistency is logged. A zero total with no counters is a
         * genuine zero-usage report.
         */
        if (u->total != 0 || (!u->have_input && !u->have_output)) {
            *total = u->total;
            return 0;
        }
        ogs_warn("[ocs] used-unit zero total with directional counters "
                 "input=%lu output=%lu, using the directional sum",
                (unsigned long)u->input, (unsigned long)u->output);
    }
    if (u->have_input || u->have_output) {
        if (u->input > UINT64_MAX - u->output)
            return -1;
        *total = u->input + u->output;
        return 0;
    }
    *total = 0;
    return 0;
}

/* Accounting state is signed 64-bit: larger reports cannot be persisted. */
static int ocs_gy_octets_representable(uint64_t total)
{
    return total <= (uint64_t)INT64_MAX;
}

/*
 * Return the direct child AVP of a message with the given model.
 *
 * The recursive search would also find Requested-Service-Unit / Used-Service-Unit
 * nested inside an MSCC group, which is exactly what the session-level adapter
 * must not read: it only interprets the message-level unit AVPs.
 */
static struct avp *ocs_gy_direct_child(struct msg *msg,
        struct dict_object *model)
{
    struct avp *avp = NULL;

    if (!msg || !model)
        return NULL;
    if (fd_msg_browse(msg, MSG_BRW_FIRST_CHILD, &avp, NULL) != 0 || !avp)
        return NULL;

    while (avp) {
        struct dict_object *cur = NULL;
        struct avp *next = NULL;

        if (fd_msg_model(avp, &cur) == 0 && cur == model)
            return avp;
        if (fd_msg_browse(avp, MSG_BRW_NEXT, &next, NULL) != 0 || !next)
            break;
        avp = next;
    }
    return NULL;
}

/*
 * Session-level (No-MSCC) compatibility adapter.
 *
 * A CCR without any MSCC is a request about the session, not about a named
 * service. It is mapped onto the canonical service model as one group whose
 * Rating-Group and Service-Identifier are *absent* (they are never synthesized
 * from a plan or a rule) and whose units are the message-level
 * Requested-Service-Unit / Used-Service-Unit. The group then executes through
 * the same engine as an MSCC request, so there is exactly one financial
 * authority, one outcome document format and one replay contract.
 *
 * Attribution: when the session already holds exactly one active reservation,
 * the request is attributed to that reservation's recorded identity. A
 * session-level request cannot name a service, and charging the only real
 * reservation is unambiguous; when several are active the reported usage
 * cannot be attributed and the request is refused before any mutation. A
 * termination that reports no usage needs no attribution: it releases every
 * remaining reservation afterwards.
 *
 * Returns 0 when the request is ready to execute, 1 when it must be refused
 * (*reason explains why), -1 when the units cannot be decoded.
 */
static int ocs_gy_build_no_mscc_request(struct msg *qry,
        const char *session_id, const char *apn, uint32_t cc_request_type,
        ocs_gy_request_t *out, char *exec_apn, size_t exec_apn_len,
        const char **reason)
{
    ocs_gy_service_group_t *g;
    ocs_gy_used_units_t used;
    char attrib_apn[OCS_GY_MAX_APN_LEN + 1];
    struct avp *avp = NULL;
    uint64_t total = 0;
    uint64_t requested = 0;
    uint32_t attrib_rg = 0;
    uint32_t attrib_si = 0;
    int attrib_rg_present = 0;
    int attrib_si_present = 0;
    int requested_present = 0;
    int count = 0;

    if (reason)
        *reason = NULL;
    if (!out || !exec_apn || exec_apn_len == 0)
        return -1;

    if (cc_request_type != OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST &&
        cc_request_type != OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST &&
        cc_request_type != OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST) {
        if (reason)
            *reason = "unsupported_cc_request_type";
        return 1;
    }

    memset(out, 0, sizeof(*out));
    memset(&used, 0, sizeof(used));
    out->count = 1;
    out->total = 1;
    g = &out->groups[0];
    g->order = 0;

    avp = ocs_gy_direct_child(qry, ogs_diam_gy_requested_service_unit);
    if (avp) {
        if (ocs_gy_avp_u64(avp, ogs_diam_gy_cc_total_octets, &requested,
                    &requested_present) != OGS_OK)
            return -1;
    }

    avp = ocs_gy_direct_child(qry, ogs_diam_gy_used_service_unit);
    if (avp) {
        if (ocs_gy_parse_used_units(avp, &used) != OGS_OK)
            return -1;
        if (ocs_gy_used_units_total(&used, &total) != 0)
            return -1;
        g->used_total_present = true;
    }

    g->requested_octets = requested;
    g->requested_present = requested_present ? true : false;
    g->used_total = total;
    g->used_input = used.input;
    g->used_output = used.output;
    g->used_input_present = used.have_input ? true : false;
    g->used_output_present = used.have_output ? true : false;

    if (!apn || !apn[0]) {
        if (reason)
            *reason = "missing_apn";
        g->status = OCS_GY_GROUP_MISSING_APN;
        return 1;
    }

    ocs_gy_service_id_set(&g->service, apn, 0, false, 0, false);
    ogs_cpystrn(exec_apn, apn, exec_apn_len);

    if (session_id && session_id[0]) {
        if (ocs_db_session_active_reservation_identity(session_id, &count,
                    &attrib_rg, &attrib_rg_present, &attrib_si,
                    &attrib_si_present, attrib_apn,
                    sizeof(attrib_apn)) != OGS_OK) {
            if (reason)
                *reason = "session_identity_unreadable";
            return 1;
        }
        if (count == 1 && attrib_apn[0]) {
            ocs_gy_service_id_set(&g->service, attrib_apn, attrib_rg,
                    attrib_rg_present ? true : false, attrib_si,
                    attrib_si_present ? true : false);
            ogs_cpystrn(exec_apn, attrib_apn, exec_apn_len);
        } else if (count > 1) {
            if (cc_request_type ==
                    OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST &&
                total == 0) {
                /* Nothing to attribute: the termination releases the rest. */
            } else {
                if (reason)
                    *reason = cc_request_type ==
                            OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST ?
                            "no_mscc_usage_attribution_unavailable" :
                            "no_mscc_service_attribution_unavailable";
                return 1;
            }
        } else if (count == 0 && cc_request_type ==
                OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST) {
            /* No session-level grant exists, so usage cannot belong to one. */
            if (reason)
                *reason = "no_mscc_session_reservation";
            return 1;
        }
    } else if (cc_request_type !=
            OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST) {
        if (reason)
            *reason = "missing_session_id";
        return 1;
    }

    g->status = OCS_GY_GROUP_OK;
    ocs_gy_request_validate(out);
    return 0;
}

static int ocs_gy_ccr_cb(
        struct msg **msg, struct avp *avp,
        struct session *sess, void *opaque,
        enum disp_action *act)
{
    struct msg *qry = NULL;
    struct avp_hdr *hdr = NULL;
    struct avp *avpch1 = NULL;
    struct avp *avpch2 = NULL;

    uint32_t cc_request_type = 0;
    uint32_t cc_request_number = 0;

    os0_t sid = NULL;
    size_t sid_len = 0;

    char imsi[OCS_MAX_IMSI_BCD_LEN + 1];
    char apn[OCS_MAX_APN_LEN + 1];

    qry = *msg;

    /* Extract Session-Id */
    CHECK_FCT(fd_msg_search_avp(qry, ogs_diam_session_id, &avpch1));
    if (avpch1) {
        CHECK_FCT(fd_msg_avp_hdr(avpch1, &hdr));
        sid = hdr->avp_value->os.data;
        sid_len = hdr->avp_value->os.len;
    }
    (void)sid_len;

    /* Extract CC-Request-Type */
    CHECK_FCT(fd_msg_search_avp(qry,
            ogs_diam_gy_cc_request_type, &avpch1));
    if (avpch1) {
        CHECK_FCT(fd_msg_avp_hdr(avpch1, &hdr));
        cc_request_type = hdr->avp_value->i32;
    }

    /* Extract CC-Request-Number */
    CHECK_FCT(fd_msg_search_avp(qry,
            ogs_diam_gy_cc_request_number, &avpch1));
    if (avpch1) {
        CHECK_FCT(fd_msg_avp_hdr(avpch1, &hdr));
        cc_request_number = hdr->avp_value->i32;
    }

    /* Extract IMSI from Subscription-Id grouped AVP */
    memset(imsi, 0, sizeof(imsi));
    CHECK_FCT(fd_msg_search_avp(qry,
            ogs_diam_subscription_id, &avpch1));
    if (avpch1) {
        /* Look for Subscription-Id-Type child */
        CHECK_FCT(fd_avp_search_avp(avpch1,
                ogs_diam_subscription_id_type, &avpch2));
        if (avpch2) {
            CHECK_FCT(fd_msg_avp_hdr(avpch2, &hdr));
            if (hdr->avp_value->i32 ==
                    OGS_DIAM_SUBSCRIPTION_ID_TYPE_END_USER_IMSI) {
                /* Look for Subscription-Id-Data child */
                CHECK_FCT(fd_avp_search_avp(avpch1,
                        ogs_diam_subscription_id_data, &avpch2));
                if (avpch2) {
                    CHECK_FCT(fd_msg_avp_hdr(avpch2, &hdr));
                    ogs_cpystrn(imsi,
                            (char *)hdr->avp_value->os.data,
                            ogs_min(hdr->avp_value->os.len + 1,
                                sizeof(imsi)));
                }
            }
        }
    }

    /*
     * Extract APN from Called-Station-Id.
     * In Gy CCR, Called-Station-Id is inside
     * Service-Information > PS-Information, not at top level.
     */
    memset(apn, 0, sizeof(apn));
    CHECK_FCT(fd_msg_search_avp(qry,
            ogs_diam_gy_service_information, &avpch1));
    if (avpch1) {
        CHECK_FCT(fd_avp_search_avp(avpch1,
                ogs_diam_gy_ps_information, &avpch2));
        if (avpch2) {
            struct avp *avpch3 = NULL;
            CHECK_FCT(fd_avp_search_avp(avpch2,
                    ogs_diam_gy_called_station_id, &avpch3));
            if (avpch3) {
                CHECK_FCT(fd_msg_avp_hdr(avpch3, &hdr));
                ogs_cpystrn(apn, (char *)hdr->avp_value->os.data,
                        ogs_min(hdr->avp_value->os.len + 1,
                            sizeof(apn)));
            }
        }
    }

    /*
     * Ro dispatch: if this CCR is an IMS charging request,
     * delegate to ocs_ro_handle_ccr() instead of Gy logic.
     * Ro CCR logs its own detailed message, so skip Gy log here.
     */
    if (ocs_ro_is_ro_ccr(qry)) {
        return ocs_ro_handle_ccr(msg, avp, sess, opaque, act,
                cc_request_type, cc_request_number, sid, imsi);
    }

    /*
     * The Nchf adapter stores its internal session identity as "chf-<ref>"
     * in the shared OCS session/reservation namespace. A Diameter CCR must
     * never be able to choose that namespace and adopt or settle an Nchf
     * reservation by coincidence or by adversarial Session-Id construction.
     */
    if (sid && sid_len >= 4 &&
            !strncasecmp((const char *)sid, "chf-", 4)) {
        ogs_warn("[ocs] CCR refused: Diameter Session-Id uses the reserved "
                 "Nchf session namespace imsi=%s" ,
                imsi[0] ? imsi : "unknown");
        return ocs_gy_send_error_cca(msg, "DIAMETER_INVALID_AVP_VALUE",
                cc_request_type, cc_request_number);
    }

    /* Prometheus counter: one per Gy CCR, whatever request form it uses. */
    if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST)
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_CCR_INITIAL);
    else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST)
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_CCR_UPDATE);
    else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST)
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_CCR_TERMINATE);

    ogs_info("[ocs] CCR imsi=%s apn=%s session=%s "
             "cc_request_type=%u cc_request_number=%u",
            imsi[0] ? imsi : "unknown", apn[0] ? apn : "unknown",
            sid ? (char *)sid : "unknown",
            cc_request_type, cc_request_number);

    /*
     * Unified request dispatch.
     *
     * Every CCR is expressed in the canonical service model: one group per
     * Multiple-Services-Credit-Control, or a single session-level group when
     * the request carries none. Both forms then run through the same
     * settlement, grant, outcome and replay engine, so a request form can no
     * longer select a different financial authority.
     */
    {
        ocs_gy_request_t mreq;
        ocs_db_gy_outcome_t outcome;
        ocs_gy_exec_rc_t erc;
        const char *reason = NULL;
        char exec_apn[OCS_GY_MAX_APN_LEN + 1];
        int i;
        int crc;
        bool refuse = false;

        ogs_cpystrn(exec_apn, apn, sizeof(exec_apn));

        if (ocs_gy_request_parse(qry, apn, &mreq) != 0) {
            ogs_error("[ocs] CCR service-group decode failed: "
                      "imsi=%s session=%s", imsi[0] ? imsi : "unknown",
                    sid ? (char *)sid : "unknown");
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        if (mreq.total == 0) {
            /*
             * No MSCC: interpret the request as a session-level request for
             * the service whose Rating-Group and Service-Identifier are
             * absent. The adapter returns refusal (crc > 0) whenever the
             * reported usage cannot be attributed to a real reservation.
             */
            crc = ocs_gy_build_no_mscc_request(qry,
                    sid ? (char *)sid : "", apn, cc_request_type, &mreq,
                    exec_apn, sizeof(exec_apn), &reason);
            if (crc < 0) {
                ogs_error("[ocs] session-level request has undecodable "
                          "units: imsi=%s session=%s",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_INVALID_AVP_VALUE",
                        cc_request_type, cc_request_number);
            }
            if (crc > 0) {
                ogs_warn("[ocs] session-level request refused: imsi=%s "
                         "apn=%s session=%s cc_request_type=%u reason=%s",
                        imsi[0] ? imsi : "unknown", exec_apn,
                        sid ? (char *)sid : "unknown", cc_request_type,
                        reason ? reason : "unsupported");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            ogs_info("[ocs] session-level request imsi=%s apn=%s "
                     "session=%s cc_request_type=%u used=%llu",
                    imsi[0] ? imsi : "unknown", exec_apn,
                    sid ? (char *)sid : "unknown", cc_request_type,
                    (unsigned long long)mreq.groups[0].used_total);
        } else if (mreq.oversized) {
            refuse = true;
            reason = "too_many_service_groups";
        } else if (mreq.duplicate_identity) {
            refuse = true;
            reason = mreq.conflicting_identity ?
                    "conflicting_service_units" : "duplicate_service_identity";
        } else {
            for (i = 0; i < mreq.count; i++) {
                if (mreq.groups[i].status != OCS_GY_GROUP_OK) {
                    refuse = true;
                    reason = ocs_gy_group_status_reason(
                            mreq.groups[i].status);
                    break;
                }
            }
        }

        for (i = 0; i < mreq.count; i++) {
            if (!ocs_gy_octets_representable(mreq.groups[i].used_total)) {
                ogs_error("[ocs] used units out of range: "
                          "imsi=%s order=%d used=%llu",
                        imsi[0] ? imsi : "unknown", i,
                        (unsigned long long)mreq.groups[i].used_total);
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_INVALID_AVP_VALUE",
                        cc_request_type, cc_request_number);
            }
        }

        if (refuse) {
            ogs_warn("[ocs] CCR service groups refused: imsi=%s apn=%s "
                     "session=%s cc_request_type=%u groups=%d reason=%s",
                    imsi[0] ? imsi : "unknown",
                    exec_apn[0] ? exec_apn : "unknown",
                    sid ? (char *)sid : "unknown",
                    cc_request_type, mreq.total,
                    reason ? reason : "unsupported");
            return ocs_gy_send_cca_multi(msg, sid, imsi, exec_apn,
                    cc_request_type, cc_request_number, &mreq, reason);
        }

        /*
         * Replay detection runs before any session-state validation: a request
         * that was already committed must replay its stored answer even if the
         * session has moved on since (for example a CCR-U retransmitted after
         * the CCR-T closed the session). A genuinely new request still has to
         * pass the active-session gate.
         */
        {
            char request_id[OCS_GY_OUTCOME_ID_LEN];
            char fingerprint[OCS_GY_OUTCOME_ID_LEN];
            ocs_db_gy_outcome_t existing;
            int outcome_exists = 0;
            int replayable = 0;
            int quarantined = 0;

            ocs_gy_request_id(imsi, sid ? (char *)sid : "",
                    cc_request_type, cc_request_number, request_id);
            if (ocs_gy_request_fingerprint(&mreq, fingerprint) == 0 &&
                ocs_db_gy_outcome_load(request_id, &existing) ==
                    OCS_DB_OUTCOME_EXISTS) {
                outcome_exists = 1;
                if (existing.state == 1 &&
                    !strcmp(existing.fingerprint, fingerprint))
                    replayable = 1;
                if (existing.state == 3 &&
                    !strcmp(existing.fingerprint, fingerprint))
                    quarantined = 1;
            }

            /*
             * A CCR-U/T committed before the unified engine left a usage
             * record but no outcome, so its answer cannot be reconstructed.
             * Re-executing it would settle the same usage a second time;
             * refuse and keep the accounting state untouched.
             */
            if (!replayable && !outcome_exists && sid &&
                (cc_request_type ==
                    OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST ||
                 cc_request_type ==
                    OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST)) {
                int seen = ocs_db_gy_request_usage_exists((char *)sid,
                        cc_request_type, cc_request_number);

                if (seen < 0)
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                if (seen > 0) {
                    ogs_error("[ocs] request already committed without an "
                              "outcome, refusing to re-execute: session=%s "
                              "type=%u number=%u",
                            (char *)sid, cc_request_type, cc_request_number);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
            }

            /*
             * A quarantined outcome is resumable even after the session was
             * closed: only the missing Usage insert remains, and it must still
             * be attempted so the durable financial evidence becomes complete.
             */
            if (!replayable && !quarantined && sid &&
                cc_request_type ==
                    OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST) {
                char st[16] = "";

                if (ocs_db_get_session_state((char *)sid, st, sizeof(st)) !=
                        OGS_OK || strcmp(st, "active") != 0) {
                    ogs_warn("[ocs] CCR-U session not active: "
                             "session=%s state=%s", (char *)sid, st);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
            }

            /*
             * Termination is a session-wide claim. It must not run while an
             * UPDATE holds an admission, otherwise the new reservation could
             * be inserted after the termination settled and closed the
             * session. An active session is claimed here; the claim also
             * freezes new admission. A session already closing/closed keeps
             * the existing recovery path (no claim is needed).
             */
            if (!replayable && !quarantined && sid &&
                cc_request_type ==
                    OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST) {
                char st[16] = "";

                if (ocs_db_get_session_state((char *)sid, st, sizeof(st)) ==
                        OGS_OK && !strcmp(st, "active") &&
                    ocs_db_claim_session_termination((char *)sid) != OGS_OK) {
                    ogs_warn("[ocs] CCR-T deferred: session=%s has an "
                             "outstanding grant admission", (char *)sid);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
            }
        }

        memset(&outcome, 0, sizeof(outcome));
        erc = ocs_gy_execute_multi(&mreq, imsi,
                sid ? (char *)sid : "", exec_apn, cc_request_type,
                cc_request_number, &outcome);

        if (erc == OCS_GY_EXEC_OK || erc == OCS_GY_EXEC_REPLAY) {
            if (erc == OCS_GY_EXEC_REPLAY)
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_IDEMPOTENT_REPLAY);

            if (cc_request_type ==
                    OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST && sid) {
                /*
                 * A termination owns the whole session: a service the peer
                 * never mentions must still return its reserved quota, and
                 * the release keeps the durable settlement protocol.
                 */
                if (ocs_db_settle_remaining_session_reservations(imsi,
                            (char *)sid) != OGS_OK) {
                    ogs_error("[ocs] CCR-T remaining settlement failed: "
                              "session=%s", (char *)sid);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
                (void)ocs_db_close_reservations_by_session((char *)sid);
                if (ocs_db_close_session((char *)sid, 0) ==
                        OCS_DB_CLOSE_ERROR) {
                    ogs_error("[ocs] unified CCR-T close_session failed: "
                              "session=%s", (char *)sid);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
            }
            return ocs_gy_send_cca_outcome(msg, sid, imsi, exec_apn,
                    cc_request_type, cc_request_number, &outcome, NULL);
        }
        if (erc == OCS_GY_EXEC_CONFLICT) {
            ogs_error("[ocs] CCR request identity reused with a "
                      "different payload: imsi=%s session=%s",
                    imsi[0] ? imsi : "unknown",
                    sid ? (char *)sid : "unknown");
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }
        if (erc == OCS_GY_EXEC_SCHEMA) {
            ogs_error("[ocs] multi-service request refused before any "
                      "financial effect: imsi=%s session=%s",
                    imsi[0] ? imsi : "unknown",
                    sid ? (char *)sid : "unknown");
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }
        if (erc == OCS_GY_EXEC_UNAVAILABLE) {
            return ocs_gy_send_cca_multi(msg, sid, imsi, exec_apn,
                    cc_request_type, cc_request_number, &mreq,
                    "subscriber_or_plan_unavailable");
        }
        if (outcome.group_count > 0) {
            return ocs_gy_send_cca_outcome(msg, sid, imsi, exec_apn,
                    cc_request_type, cc_request_number, &outcome,
                    "execution_incomplete");
        }
        return ocs_gy_send_cca_multi(msg, sid, imsi, exec_apn,
                cc_request_type, cc_request_number, &mreq,
                "execution_incomplete");
    }
}

static int ocs_gy_fb_cb(
        struct msg **msg, struct avp *avp,
        struct session *sess, void *opaque,
        enum disp_action *act)
{
    /*
     * Fallback callback for Gy application messages not handled
     * by the CCR callback (e.g., CCA responses, RAR, RAA).
     * Ignore all — CCR is handled by ocs_gy_ccr_cb.
     */
    return 0;
}

int ocs_gy_init(void)
{
    struct disp_when data;

    /* Load Gy dictionary and resolve AVP objects */
    CHECK_FCT(ogs_diam_gy_init());

    /*
     * Look up AVP objects not exported by lib/diameter/gy.
     * These are needed for constructing CCA.
     */
    CHECK_FCT(fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "Granted-Service-Unit", &Granted_Service_Unit, ENOENT));
    CHECK_FCT(fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "Validity-Time", &Validity_Time, ENOENT));
    CHECK_FCT(fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "Final-Unit-Indication", &Final_Unit_Indication, ENOENT));
    CHECK_FCT(fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "Final-Unit-Action", &Final_Unit_Action, ENOENT));
    CHECK_FCT(fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "Rating-Group", &Rating_Group, ENOENT));

    /* Create session handler */
    CHECK_FCT(fd_sess_handler_create(
            &ocs_gy_reg, ocs_gy_state_cleanup, NULL, NULL));

    /* Register fallback callback for all Gy application messages */
    memset(&data, 0, sizeof(data));
    data.app = ogs_diam_gy_application;
    CHECK_FCT(fd_disp_register(
            ocs_gy_fb_cb, DISP_HOW_APPID, &data, NULL, &hdl_gy_fb));

    /* Register CCR command callback */
    data.command = ogs_diam_gy_cmd_ccr;
    CHECK_FCT(fd_disp_register(
            ocs_gy_ccr_cb, DISP_HOW_CC, &data, NULL, &hdl_gy_ccr));

    /* Advertise Gy application support in CER */
    CHECK_FCT(fd_disp_app_support(
            ogs_diam_gy_application, ogs_diam_vendor, 1, 0));

    ogs_info("[ocs] Gy initialized");

    return 0;
}

void ocs_gy_final(void)
{
    if (hdl_gy_fb)
        (void)fd_disp_unregister(&hdl_gy_fb, NULL);
    if (hdl_gy_ccr)
        (void)fd_disp_unregister(&hdl_gy_ccr, NULL);

    if (ocs_gy_reg) {
        CHECK_FCT_DO(fd_sess_handler_destroy(&ocs_gy_reg, NULL),
                );
    }
}

int ocs_fd_init(void)
{
    ocs_context_t *ctx = ocs_self();
    ogs_diam_config_t *diam_config = ctx->diam_config;
    const char *conf_path = ctx->diam_conf_path;

    CHECK_FCT(ogs_diam_init(
            FD_MODE_SERVER, conf_path, diam_config));

    CHECK_FCT(ocs_gy_init());

    CHECK_FCT(ocs_ro_init());

    CHECK_FCT(ogs_diam_start());

    return 0;
}

void ocs_fd_final(void)
{
    ocs_ro_final();
    ocs_gy_final();

    ogs_diam_final();
}

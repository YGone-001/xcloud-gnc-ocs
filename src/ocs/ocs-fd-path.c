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

            if (g->granted_octets > 0) {
                struct avp *gsu = NULL;
                struct avp *oct = NULL;

                CHECK_FCT(fd_msg_avp_new(Granted_Service_Unit, 0, &gsu));
                CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_total_octets, 0,
                        &oct));
                val.u64 = (uint64_t)g->granted_octets;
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

            if (g->final_unit) {
                CHECK_FCT(ocs_gy_add_final_unit_indication(mscc,
                        g->final_unit_action));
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

        ogs_info("[ocs] CCA multi imsi=%s session=%s type=%u order=%d "
                 "rg=%u si=%u rule=%s granted=%lld result=%u final_unit=%d",
                imsi && imsi[0] ? imsi : "unknown",
                sid ? (char *)sid : "unknown", cc_request_type, i,
                g->rating_group, g->service_identifier,
                g->rule_id[0] ? g->rule_id : "-",
                (long long)g->granted_octets, g->result_code,
                g->final_unit);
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
static int ocs_gy_send_cca_initial(
        struct msg **msg, os0_t sid,
        char *imsi, char *apn, uint32_t cc_request_number,
        uint64_t granted_octets, uint32_t validity_time,
        int final_unit, int final_unit_action)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    struct avp *avpch1 = NULL;
    struct avp *avpch2 = NULL;
    union avp_value val;

    /* Create answer from request */
    CHECK_FCT(fd_msg_new_answer_from_req(
            fd_g_config->cnf_dict, msg, 0));
    ans = *msg;

    /* Set Auth-Application-Id = Gy (4) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp));
    val.u32 = OGS_DIAM_GY_APPLICATION_ID;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Echo CC-Request-Type = INITIAL_REQUEST (1) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp));
    val.u32 = OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Echo CC-Request-Number */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp));
    val.u32 = cc_request_number;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /*
     * Multiple-Services-Credit-Control:
     *   Granted-Service-Unit:
     *     CC-Total-Octets = granted_octets
     *   Validity-Time = validity_time
     *   Final-Unit-Indication (optional)
     */
    CHECK_FCT(fd_msg_avp_new(
            ogs_diam_gy_multiple_services_cc, 0, &avp));

    /* Granted-Service-Unit grouped AVP */
    CHECK_FCT(fd_msg_avp_new(Granted_Service_Unit, 0, &avpch1));

    /* CC-Total-Octets inside Granted-Service-Unit */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_total_octets, 0, &avpch2));
    val.u64 = granted_octets;
    CHECK_FCT(fd_msg_avp_setvalue(avpch2, &val));
    CHECK_FCT(fd_msg_avp_add(avpch1, MSG_BRW_LAST_CHILD, avpch2));

    CHECK_FCT(fd_msg_avp_add(avp, MSG_BRW_LAST_CHILD, avpch1));

    /* Validity-Time inside MSCC */
    CHECK_FCT(fd_msg_avp_new(Validity_Time, 0, &avpch1));
    val.u32 = validity_time;
    CHECK_FCT(fd_msg_avp_setvalue(avpch1, &val));
    CHECK_FCT(fd_msg_avp_add(avp, MSG_BRW_LAST_CHILD, avpch1));

    /* Final-Unit-Indication inside MSCC (if applicable) */
    if (final_unit) {
        CHECK_FCT(ocs_gy_add_final_unit_indication(
                avp, (int32_t)final_unit_action));
    }

    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Set Result-Code = DIAMETER_SUCCESS (2001) */
    CHECK_FCT(fd_msg_rescode_set(ans, (char *)"DIAMETER_SUCCESS", NULL, NULL, 1));

    ogs_info("[ocs] CCA-I imsi=%s apn=%s session=%s "
             "granted=%lu validity=%u "
             "final_unit=%s final_unit_action=%s",
            imsi ? imsi : "unknown",
            apn ? apn : "unknown",
            sid ? (char *)sid : "unknown",
            (unsigned long)granted_octets,
            validity_time,
            final_unit ? "true" : "false",
            final_unit ? "TERMINATE" : "-");

    /* Send the answer */
    CHECK_FCT(fd_msg_send(msg, NULL, NULL));

    return 0;
}

/*
 * Build and send CCA for CCR-U.
 * granted_octets: dynamically calculated from remaining balance.
 * validity_time: from tariff plan or default.
 * Returns DIAMETER_SUCCESS on success, or a Diameter error code.
 */
static int ocs_gy_send_cca_update(
        struct msg **msg, os0_t sid,
        char *imsi, char *apn, uint32_t cc_request_number,
        uint64_t granted_octets, uint32_t validity_time,
        int final_unit, int final_unit_action)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    struct avp *avpch1 = NULL;
    struct avp *avpch2 = NULL;
    union avp_value val;

    /* Create answer from request */
    CHECK_FCT(fd_msg_new_answer_from_req(
            fd_g_config->cnf_dict, msg, 0));
    ans = *msg;

    /* Set Auth-Application-Id = Gy (4) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp));
    val.u32 = OGS_DIAM_GY_APPLICATION_ID;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Echo CC-Request-Type = UPDATE_REQUEST (2) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp));
    val.u32 = OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Echo CC-Request-Number */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp));
    val.u32 = cc_request_number;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /*
     * Multiple-Services-Credit-Control:
     *   Granted-Service-Unit:
     *     CC-Total-Octets = granted_octets
     *   Validity-Time = validity_time
     *   Final-Unit-Indication (optional)
     */
    CHECK_FCT(fd_msg_avp_new(
            ogs_diam_gy_multiple_services_cc, 0, &avp));

    /* Granted-Service-Unit grouped AVP */
    if (granted_octets > 0) {
        CHECK_FCT(fd_msg_avp_new(Granted_Service_Unit, 0, &avpch1));

        /* CC-Total-Octets inside Granted-Service-Unit */
        CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_total_octets, 0, &avpch2));
        val.u64 = granted_octets;
        CHECK_FCT(fd_msg_avp_setvalue(avpch2, &val));
        CHECK_FCT(fd_msg_avp_add(avpch1, MSG_BRW_LAST_CHILD, avpch2));

        CHECK_FCT(fd_msg_avp_add(avp, MSG_BRW_LAST_CHILD, avpch1));
    }

    /* Validity-Time inside MSCC */
    CHECK_FCT(fd_msg_avp_new(Validity_Time, 0, &avpch1));
    val.u32 = validity_time;
    CHECK_FCT(fd_msg_avp_setvalue(avpch1, &val));
    CHECK_FCT(fd_msg_avp_add(avp, MSG_BRW_LAST_CHILD, avpch1));

    /* Final-Unit-Indication inside MSCC (if applicable) */
    if (final_unit) {
        CHECK_FCT(ocs_gy_add_final_unit_indication(
                avp, (int32_t)final_unit_action));
    }

    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Set Result-Code = DIAMETER_SUCCESS (2001) */
    CHECK_FCT(fd_msg_rescode_set(ans, (char *)"DIAMETER_SUCCESS", NULL, NULL, 1));

    ogs_info("[ocs] CCA-U imsi=%s apn=%s session=%s "
             "granted=%lu validity=%u "
             "final_unit=%s final_unit_action=%s",
            imsi ? imsi : "unknown",
            apn ? apn : "unknown",
            sid ? (char *)sid : "unknown",
            (unsigned long)granted_octets,
            validity_time,
            final_unit ? "true" : "false",
            final_unit ? "TERMINATE" : "-");

    /* Send the answer */
    CHECK_FCT(fd_msg_send(msg, NULL, NULL));

    return 0;
}

/*
 * Build and send CCA for CCR-T.
 * Returns DIAMETER_SUCCESS on success, or a Diameter error code.
 */
static int ocs_gy_send_cca_terminate(
        struct msg **msg, os0_t sid,
        char *imsi, char *apn, uint32_t cc_request_number)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    union avp_value val;

    /* Create answer from request */
    CHECK_FCT(fd_msg_new_answer_from_req(
            fd_g_config->cnf_dict, msg, 0));
    ans = *msg;

    /* Set Auth-Application-Id = Gy (4) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp));
    val.u32 = OGS_DIAM_GY_APPLICATION_ID;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Echo CC-Request-Type = TERMINATION_REQUEST (3) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp));
    val.u32 = OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Echo CC-Request-Number */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp));
    val.u32 = cc_request_number;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Set Result-Code = DIAMETER_SUCCESS (2001) */
    CHECK_FCT(fd_msg_rescode_set(ans, (char *)"DIAMETER_SUCCESS", NULL, NULL, 1));

    ogs_info("[ocs] CCA-T imsi=%s apn=%s session=%s state=closed",
            imsi ? imsi : "unknown",
            apn ? apn : "unknown",
            sid ? (char *)sid : "unknown");

    /* Send the answer */
    CHECK_FCT(fd_msg_send(msg, NULL, NULL));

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
    int rating_group = 0;
    int service_identifier = 0;
    uint32_t rating_group_u32 = 0;
    uint32_t service_identifier_u32 = 0;
    bool rating_group_present = false;
    bool service_identifier_present = false;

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
     * Extract Rating-Group and Service-Identifier from MSCC.
     * These are inside Multiple-Services-Credit-Control.
     */
    CHECK_FCT(fd_msg_search_avp(qry,
            ogs_diam_gy_multiple_services_cc, &avpch1));
    if (avpch1) {
        if (Rating_Group) {
            struct avp *avprg = NULL;
            CHECK_FCT(fd_avp_search_avp(avpch1, Rating_Group, &avprg));
            if (avprg) {
                CHECK_FCT(fd_msg_avp_hdr(avprg, &hdr));
                rating_group_u32 = hdr->avp_value->u32;
                rating_group_present = true;
            }
        }
        if (ogs_diam_gy_service_id) {
            struct avp *avpsi = NULL;
            CHECK_FCT(fd_avp_search_avp(avpch1,
                    ogs_diam_gy_service_id, &avpsi));
            if (avpsi) {
                CHECK_FCT(fd_msg_avp_hdr(avpsi, &hdr));
                service_identifier_u32 = hdr->avp_value->u32;
                service_identifier_present = true;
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
     * Multi-service gate.
     *
     * Every MSCC group is decoded and validated here. Only a single, valid
     * group may proceed to the existing single-service accounting path; a
     * multi-service request is answered group by group with an explicit
     * failure and no financial mutation. Identifiers outside the range the
     * persistent model can represent are refused rather than truncated.
     */
    {
        ocs_gy_request_t mreq;
        const char *reason = NULL;
        int i;
        bool refuse = false;

        if (ocs_gy_request_parse(qry, apn, &mreq) != 0) {
            ogs_error("[ocs] CCR service-group decode failed: "
                      "imsi=%s session=%s", imsi[0] ? imsi : "unknown",
                    sid ? (char *)sid : "unknown");
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        if (mreq.oversized) {
            refuse = true;
            reason = "too_many_service_groups";
        } else if (mreq.duplicate_identity) {
            refuse = true;
            reason = mreq.conflicting_identity ?
                    "conflicting_service_units" : "duplicate_service_identity";
        } else {
            for (i = 0; i < mreq.count; i++) {
                const ocs_gy_service_group_t *g = &mreq.groups[i];

                if (g->status != OCS_GY_GROUP_OK) {
                    refuse = true;
                    reason = ocs_gy_group_status_reason(g->status);
                    break;
                }
                if ((g->service.rating_group_present &&
                     g->service.rating_group > INT32_MAX) ||
                    (g->service.service_identifier_present &&
                     g->service.service_identifier > INT32_MAX)) {
                    refuse = true;
                    reason = "unsupported_identifier_range";
                    break;
                }
            }
        }

        if (refuse && reason && !strcmp(reason, "multi_service_unsupported") &&
            imsi[0]) {
            /*
             * Each decoded group still receives its own rating decision, so
             * the refusal is explainable per service. Nothing is persisted:
             * this is decision evidence for the unsupported multi-service
             * request, not an authorization.
             */
            ocs_db_subscriber_t svc_subscriber;
            ocs_db_tariff_plan_t svc_plan;

            if (ocs_db_find_subscriber_by_imsi(imsi, &svc_subscriber) ==
                    OGS_OK &&
                ocs_db_find_tariff_plan(svc_subscriber.plan_id,
                    &svc_plan) == OGS_OK) {
                for (i = 0; i < mreq.count; i++) {
                    ocs_db_tariff_rule_t srule;
                    ocs_db_tariff_decision_t sdec;
                    ocs_tariff_select_status_t st =
                            ocs_db_select_tariff_rule_u32(
                                svc_subscriber.plan_id,
                                mreq.groups[i].service.apn,
                                mreq.groups[i].service.rating_group,
                                mreq.groups[i].service.rating_group_present,
                                mreq.groups[i].service.service_identifier,
                                mreq.groups[i].service.
                                    service_identifier_present,
                                &srule, &sdec);

                    ogs_info("[ocs] service group rating: imsi=%s order=%d "
                             "rg=%u si=%u status=%d rule=%s level=%d "
                             "priority=%d reason=%s",
                            imsi, i,
                            mreq.groups[i].service.rating_group,
                            mreq.groups[i].service.service_identifier,
                            (int)st,
                            sdec.rule_id[0] ? sdec.rule_id : "-",
                            sdec.specificity, sdec.priority, sdec.reason);
                }
            }
        }

        for (i = 0; i < mreq.count; i++) {
            if (mreq.groups[i].used_total > (uint64_t)INT64_MAX) {
                ogs_error("[ocs] multi-service used units out of range: "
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
                    apn[0] ? apn : "unknown",
                    sid ? (char *)sid : "unknown",
                    cc_request_type, mreq.total,
                    reason ? reason : "unsupported");
            return ocs_gy_send_cca_multi(msg, sid, imsi, apn,
                    cc_request_type, cc_request_number, &mreq, reason);
        }

        if (mreq.total >= 1) {
            ocs_db_gy_outcome_t outcome;
            ocs_gy_exec_rc_t erc;

            /*
             * Unified execution: one group is the one-element case of the
             * canonical model, so every present MSCC set goes through the
             * same settlement, grant, outcome and replay contract.
             */
            if (cc_request_type ==
                    OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST && sid) {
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

            memset(&outcome, 0, sizeof(outcome));
            erc = ocs_gy_execute_multi(&mreq, imsi,
                    sid ? (char *)sid : "", apn, cc_request_type,
                    cc_request_number, &outcome);

            if (erc == OCS_GY_EXEC_OK || erc == OCS_GY_EXEC_REPLAY) {
                if (cc_request_type ==
                        OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST &&
                    sid) {
                    (void)ocs_db_close_reservations_by_session(
                            (char *)sid);
                    if (ocs_db_close_session((char *)sid, 0) ==
                            OCS_DB_CLOSE_ERROR) {
                        ogs_error("[ocs] unified CCR-T close_session failed: "
                                  "session=%s", (char *)sid);
                        return ocs_gy_send_error_cca(msg,
                                "DIAMETER_UNABLE_TO_COMPLY",
                                cc_request_type, cc_request_number);
                    }
                }
                return ocs_gy_send_cca_outcome(msg, sid, imsi, apn,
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
            if (erc == OCS_GY_EXEC_UNAVAILABLE) {
                return ocs_gy_send_cca_multi(msg, sid, imsi, apn,
                        cc_request_type, cc_request_number, &mreq,
                        "subscriber_or_plan_unavailable");
            }
            if (outcome.group_count > 0) {
                return ocs_gy_send_cca_outcome(msg, sid, imsi, apn,
                        cc_request_type, cc_request_number, &outcome,
                        "execution_incomplete");
            }
            return ocs_gy_send_cca_multi(msg, sid, imsi, apn,
                    cc_request_type, cc_request_number, &mreq,
                    "execution_incomplete");
        }
    }

    rating_group = (int)rating_group_u32;
    service_identifier = (int)service_identifier_u32;

    ogs_info("[ocs] CCR imsi=%s apn=%s session=%s "
             "cc_request_type=%d cc_request_number=%d "
             "rating_group=%d service_identifier=%d",
            imsi[0] ? imsi : "unknown",
            apn[0] ? apn : "unknown",
            sid ? (char *)sid : "unknown",
            cc_request_type, cc_request_number,
            rating_group, service_identifier);

    /* Prometheus counter: increment per CCR type */
    if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST)
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_CCR_INITIAL);
    else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST)
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_CCR_UPDATE);
    else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST)
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_CCR_TERMINATE);

    if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST) {
        /* CCR-I: query subscriber/balance/tariff, return CCA-I */
        uint64_t requested_octets = 0;
        uint64_t granted_octets = 0;
        uint32_t validity_time = OCS_DEFAULT_VALIDITY_TIME;
        int final_unit = 0;
        int final_unit_action = 0;

        ocs_db_subscriber_t subscriber;
        ocs_db_balance_t balance;
        ocs_db_tariff_plan_t tariff_plan;
        ocs_db_tariff_rule_t rule;

        /* Log Requested-Service-Unit from CCR-I */
        CHECK_FCT(fd_msg_search_avp(qry,
                ogs_diam_gy_requested_service_unit, &avpch1));
        if (avpch1) {
            CHECK_FCT(fd_avp_search_avp(avpch1,
                    ogs_diam_gy_cc_total_octets, &avpch2));
            if (avpch2) {
                CHECK_FCT(fd_msg_avp_hdr(avpch2, &hdr));
                requested_octets = hdr->avp_value->u64;
            }
        }
        (void)requested_octets;

        /* Step 1: Find subscriber by IMSI */
        if (!imsi[0] ||
            ocs_db_find_subscriber_by_imsi(imsi, &subscriber) != OGS_OK) {
            ogs_warn("[ocs] CCR-I subscriber not found: imsi=%s",
                    imsi[0] ? imsi : "unknown");
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /* Step 2: Check subscriber status (shared eligibility policy) */
        if (!ocs_db_subscriber_is_active(&subscriber)) {
            ogs_warn("[ocs] CCR-I subscriber not active: "
                     "imsi=%s status=%s",
                    imsi, subscriber.status);
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /* Step 3: Find tariff plan */
        if (ocs_db_find_tariff_plan(subscriber.plan_id,
                &tariff_plan) != OGS_OK) {
            ogs_warn("[ocs] CCR-I tariff plan not found: "
                     "imsi=%s plan_id=%s",
                    imsi, subscriber.plan_id);
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /* Step 4: Select the tariff rule deterministically. */
        {
            ocs_db_tariff_decision_t decision;
            ocs_tariff_select_status_t sel = ocs_db_select_tariff_rule_u32(
                    subscriber.plan_id, apn[0] ? apn : "",
                    rating_group_u32, rating_group_present,
                    service_identifier_u32, service_identifier_present,
                    &rule, &decision);

            if (!apn[0] || sel != OCS_TARIFF_SELECT_OK) {
                ogs_warn("[ocs] CCR-I tariff rule not selected: "
                         "imsi=%s plan_id=%s apn=%s "
                         "rating_group=%d service_identifier=%d "
                         "status=%d reason=%s eligible=%d candidates=%d",
                        imsi, subscriber.plan_id,
                        apn[0] ? apn : "unknown",
                        rating_group, service_identifier,
                        (int)sel, decision.reason,
                        decision.candidates_eligible,
                        decision.candidates_total);
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            ogs_info("[ocs] tariff rule matched imsi=%s rule_id=%s "
                     "specificity=%d priority=%d charging_type=%s "
                     "rating_group=%ld service_identifier=%ld reason=%s",
                    imsi, rule.rule_id[0] ? rule.rule_id : "-",
                    decision.specificity, decision.priority,
                    rule.charging_type,
                    (long)rule.rating_group,
                    (long)rule.service_identifier, decision.reason);
        }

        /* Step 5: Branch on charging_type */
        if (!strcmp(rule.charging_type, "free")) {
            /* Free APN: grant full quota, no balance check */
            granted_octets = (uint64_t)rule.quota_per_grant;
            validity_time = (uint32_t)rule.validity_time;

            ogs_info("[ocs] CCR-I imsi=%s apn=%s plan_id=%s "
                     "charging_type=free granted=%lu",
                    imsi, apn, subscriber.plan_id,
                    (unsigned long)granted_octets);

            ocs_db_insert_session(
                    sid ? (char *)sid : "",
                    imsi, apn,
                    cc_request_number, granted_octets,
                    (int)rule.rating_group,
                    (int)rule.service_identifier,
                    rule.rule_id);

            return ocs_gy_send_cca_initial(
                    msg, sid, imsi, apn, cc_request_number,
                    granted_octets, validity_time, 0, 0);
        }

        if (strcmp(rule.charging_type, "data_volume") != 0) {
            /* Unknown charging_type: reject */
            ogs_warn("[ocs] CCR-I unsupported charging_type: "
                     "imsi=%s apn=%s charging_type=%s",
                    imsi, apn, rule.charging_type);
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /*
         * CCR-I idempotency: fast check if a reservation already exists
         * for this session_id + apn + INITIAL + cc_request_number.
         * If so, replay the cached CCA without re-reserving.
         */
        {
            int64_t cached_granted = 0;
            int cached_final_unit = 0;
            int cached_final_unit_action = 0;
            uint32_t cached_validity = 0;

            if (ocs_db_find_reservation_by_grant_request(
                    sid ? (char *)sid : "", apn,
                    "INITIAL", (int)cc_request_number,
                    &cached_granted, &cached_final_unit,
                    &cached_final_unit_action,
                    &cached_validity) == OGS_OK) {
                ogs_info("[ocs] CCR-I imsi=%s apn=%s session=%s "
                         "duplicate=true replay=true "
                         "cached_granted=%ld cached_final_unit=%s",
                        imsi, apn,
                        sid ? (char *)sid : "unknown",
                        (long)cached_granted,
                        cached_final_unit ? "true" : "false");
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_IDEMPOTENT_REPLAY);
                return ocs_gy_send_cca_initial(
                        msg, sid, imsi, apn, cc_request_number,
                        (uint64_t)cached_granted, cached_validity,
                        cached_final_unit, cached_final_unit_action);
            }
        }

        /* data_volume: find balance and authorize */
        if (ocs_db_find_balance_by_imsi(imsi, &balance) != OGS_OK) {
            ogs_warn("[ocs] CCR-I balance not found: imsi=%s", imsi);
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        if (balance.data_available <= 0) {
            ogs_warn("[ocs] CCR-I no balance: imsi=%s "
                     "data_available=%ld",
                    imsi, (long)balance.data_available);
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_CREDIT_LIMIT_REACHED",
                    cc_request_type, cc_request_number);
        }

        if (balance.data_available >= tariff_plan.quota_per_grant) {
            granted_octets = tariff_plan.quota_per_grant;
        } else {
            granted_octets = (uint64_t)balance.data_available;
        }

        validity_time = (uint32_t)tariff_plan.validity_time;

        /* Determine if FUI is needed (low balance) */
        if (balance.data_available < tariff_plan.quota_per_grant) {
            final_unit = 1;
            final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
            ogs_info("[ocs] CCR-I imsi=%s apn=%s plan_id=%s "
                     "charging_type=data_volume "
                     "data_available=%ld quota_per_grant=%ld granted=%lu "
                     "final_unit=true final_unit_action=TERMINATE",
                    imsi, apn, subscriber.plan_id,
                    (long)balance.data_available,
                    (long)tariff_plan.quota_per_grant,
                    (unsigned long)granted_octets);
        } else {
            final_unit = 0;
            final_unit_action = 0;
            ogs_info("[ocs] CCR-I imsi=%s apn=%s plan_id=%s "
                     "charging_type=data_volume "
                     "data_available=%ld quota_per_grant=%ld granted=%lu",
                    imsi, apn, subscriber.plan_id,
                    (long)balance.data_available,
                    (long)tariff_plan.quota_per_grant,
                    (unsigned long)granted_octets);
        }

        /*
         * CCR-I session lock: serialize reserve + insert for the same
         * session to prevent concurrent CCR-I from double-reserving.
         * Double-check idempotency inside the lock.
         */
        ogs_thread_mutex_t *slock = ocs_session_lock_get(sid ? (char *)sid : "");
        ogs_thread_mutex_lock(slock);

        /* Re-check idempotency inside lock */
        {
            int64_t cached_granted = 0;
            int cached_final_unit = 0;
            int cached_final_unit_action = 0;
            uint32_t cached_validity = 0;

            if (ocs_db_find_reservation_by_grant_request(
                    sid ? (char *)sid : "", apn,
                    "INITIAL", (int)cc_request_number,
                    &cached_granted, &cached_final_unit,
                    &cached_final_unit_action,
                    &cached_validity) == OGS_OK) {
                ogs_info("[ocs] CCR-I imsi=%s apn=%s session=%s "
                         "duplicate=true replay=true (inside lock)",
                        imsi, apn,
                        sid ? (char *)sid : "unknown");
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_IDEMPOTENT_REPLAY);
                ogs_thread_mutex_unlock(slock);
                return ocs_gy_send_cca_initial(
                        msg, sid, imsi, apn, cc_request_number,
                        (uint64_t)cached_granted, cached_validity,
                        cached_final_unit, cached_final_unit_action);
            }
        }

        /* Reserve quota (moves data_available → data_reserved) */
        {
            int64_t before_avail = 0, after_avail = 0;
            int64_t reserved_grant = 0;
            int reserve_rc = ocs_db_reserve_quota(
                    sid ? (char *)sid : "", imsi, apn,
                    "INITIAL", (int)cc_request_number,
                    (int64_t)granted_octets, 2001,
                    (int32_t)validity_time,
                    final_unit, final_unit_action,
                    &before_avail, &after_avail,
                    (int)rule.rating_group,
                    (int)rule.service_identifier,
                    rule.rule_id, &reserved_grant);

            /*
             * The CCA must not advertise more than the reservation that was
             * actually allocated under contention.
             */
            if (reserve_rc == OGS_OK && reserved_grant > 0 &&
                reserved_grant < (int64_t)granted_octets)
                granted_octets = (uint64_t)reserved_grant;

            if (reserve_rc == OCS_DB_INSERT_DUPLICATE) {
                /*
                 * Exact duplicate reservation hit E11000 unique key.
                 * Balance was rolled back by ocs_db_reserve_quota.
                 * Re-read existing reservation and replay.
                 */
                int64_t replay_granted = 0;
                int replay_final_unit = 0;
                int replay_final_unit_action = 0;
                uint32_t replay_validity = 0;

                ogs_warn("[ocs] CCR-I imsi=%s apn=%s session=%s "
                         "duplicate reservation detected (balance rolled back)",
                        imsi, apn, sid ? (char *)sid : "unknown");

                if (ocs_db_find_reservation_by_grant_request(
                        sid ? (char *)sid : "", apn,
                        "INITIAL", (int)cc_request_number,
                        &replay_granted, &replay_final_unit,
                        &replay_final_unit_action,
                        &replay_validity) == OGS_OK) {
                    ocs_metrics_inst_global_inc(
                            OCS_METR_GLOB_CTR_IDEMPOTENT_REPLAY);
                    ogs_thread_mutex_unlock(slock);
                    return ocs_gy_send_cca_initial(
                            msg, sid, imsi, apn, cc_request_number,
                            (uint64_t)replay_granted, replay_validity,
                            replay_final_unit, replay_final_unit_action);
                }
                /* If re-read fails, fall through to error */
                ogs_error("[ocs] CCR-I imsi=%s apn=%s "
                         "duplicate reservation but re-read failed",
                        imsi, apn);
                ogs_thread_mutex_unlock(slock);
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            if (reserve_rc == OCS_DB_INSERT_ERROR) {
                ogs_error("[ocs] CCR-I reserve failed (db error): "
                         "imsi=%s apn=%s",
                        imsi, apn);
                ogs_thread_mutex_unlock(slock);
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            /* reserve_rc == OCS_DB_INSERT_OK (== OGS_OK) */
            ocs_metrics_inst_global_inc(
                    OCS_METR_GLOB_GAUGE_RESERVATIONS_ACTIVE);
        }

        ocs_db_insert_session(
                sid ? (char *)sid : "",
                imsi, apn,
                cc_request_number, granted_octets,
                (int)rule.rating_group,
                (int)rule.service_identifier,
                rule.rule_id);
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE);

        ogs_thread_mutex_unlock(slock);

        /* FUI counter: CCR-I returned FUI */
        if (final_unit)
            ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_FUI_RETURNED);

        return ocs_gy_send_cca_initial(
                msg, sid, imsi, apn, cc_request_number,
                granted_octets, validity_time,
                final_unit, final_unit_action);

    } else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST) {
        /*
         * CCR-U: parse Used-Service-Unit, deduct balance,
         * calculate next grant, return CCA-U.
         */
        uint64_t input_octets = 0;
        uint64_t output_octets = 0;
        uint64_t total_octets = 0;
        uint64_t requested_octets = 0;

        ocs_db_subscriber_t subscriber;
        ocs_db_tariff_plan_t tariff_plan;
        ocs_db_tariff_rule_t rule;
        int64_t new_available = 0;
        int exhausted = 0;
        uint64_t granted_octets = 0;
        uint32_t validity_time = OCS_DEFAULT_VALIDITY_TIME;
        const char *charging_type = NULL;
        int final_unit = 0;
        int final_unit_action = 0;
        int rule_selected = 0;

        CHECK_FCT(fd_msg_search_avp(qry,
                ogs_diam_gy_multiple_services_cc, &avpch1));
        if (avpch1) {
            /* Parse Used-Service-Unit inside MSCC */
            CHECK_FCT(fd_avp_search_avp(avpch1,
                    ogs_diam_gy_used_service_unit, &avpch2));
            if (avpch2) {
                ocs_gy_used_units_t used;

                if (ocs_gy_parse_used_units(avpch2, &used) != OGS_OK ||
                    ocs_gy_used_units_total(&used, &total_octets) != 0) {
                    ogs_error("[ocs] CCR-U unusable used units: "
                              "imsi=%s session=%s total=%lu input=%lu "
                              "output=%lu",
                            imsi[0] ? imsi : "unknown",
                            sid ? (char *)sid : "unknown",
                            (unsigned long)used.total,
                            (unsigned long)used.input,
                            (unsigned long)used.output);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_INVALID_AVP_VALUE",
                            cc_request_type, cc_request_number);
                }
                input_octets = used.input;
                output_octets = used.output;

                if (!ocs_gy_octets_representable(total_octets)) {
                    ogs_error("[ocs] CCR-U octets exceed int64: imsi=%s "
                              "session=%s total=%lu",
                            imsi[0] ? imsi : "unknown",
                            sid ? (char *)sid : "unknown",
                            (unsigned long)total_octets);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_INVALID_AVP_VALUE",
                            cc_request_type, cc_request_number);
                }
            }

            /* Also parse Requested-Service-Unit from MSCC */
            avpch2 = NULL;
            CHECK_FCT(fd_avp_search_avp(avpch1,
                    ogs_diam_gy_requested_service_unit, &avpch2));
            if (avpch2) {
                struct avp *avpch3 = NULL;
                CHECK_FCT(fd_avp_search_avp(avpch2,
                        ogs_diam_gy_cc_total_octets, &avpch3));
                if (avpch3) {
                    CHECK_FCT(fd_msg_avp_hdr(avpch3, &hdr));
                    requested_octets = hdr->avp_value->u64;
                }
            }
        }
        (void)requested_octets;

        /* Step 0: Look up subscriber, tariff plan, and APN rule */
        if (!imsi[0] ||
            ocs_db_find_subscriber_by_imsi(imsi, &subscriber) != OGS_OK) {
            ogs_warn("[ocs] CCR-U subscriber not found: imsi=%s",
                    imsi[0] ? imsi : "unknown");
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        if (ocs_db_find_tariff_plan(subscriber.plan_id,
                &tariff_plan) != OGS_OK) {
            ogs_warn("[ocs] CCR-U tariff plan not found: imsi=%s plan_id=%s",
                    imsi, subscriber.plan_id);
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        {
            ocs_db_tariff_decision_t decision;
            ocs_tariff_select_status_t sel = ocs_db_select_tariff_rule_u32(
                    subscriber.plan_id, apn[0] ? apn : "",
                    rating_group_u32, rating_group_present,
                    service_identifier_u32, service_identifier_present,
                    &rule, &decision);

            rule_selected = (apn[0] && sel == OCS_TARIFF_SELECT_OK);
            if (!rule_selected) {
                /*
                 * No rule for a new grant. The reported usage still belongs to
                 * the existing reservation and is settled below; only the new
                 * authorization is refused.
                 */
                ogs_warn("[ocs] CCR-U tariff rule not selected: "
                         "imsi=%s apn=%s rating_group=%d "
                         "service_identifier=%d status=%d reason=%s "
                         "eligible=%d candidates=%d",
                        imsi, apn[0] ? apn : "unknown",
                        rating_group, service_identifier,
                        (int)sel, decision.reason,
                        decision.candidates_eligible,
                        decision.candidates_total);
                memset(&rule, 0, sizeof(rule));
            } else {
                ogs_info("[ocs] CCR-U tariff rule matched imsi=%s "
                         "rule_id=%s specificity=%d priority=%d reason=%s",
                        imsi, rule.rule_id[0] ? rule.rule_id : "-",
                        decision.specificity, decision.priority,
                        decision.reason);
            }
        }

        charging_type = rule_selected ? rule.charging_type : "unknown";
        validity_time = (uint32_t)tariff_plan.validity_time;

        /*
         * Idempotency check: if this Session-Id + CC-Request-Type +
         * CC-Request-Number was already processed, replay cached CCA.
         */
        if (ocs_db_usage_exists(sid ? (char *)sid : "",
                cc_request_type, cc_request_number) == OGS_OK) {
            ocs_db_cached_cca_t cached;
            if (ocs_db_find_cached_cca(sid ? (char *)sid : "",
                    cc_request_type, cc_request_number,
                    &cached) == OGS_OK) {
                ogs_info("[ocs] CCR-U imsi=%s apn=%s "
                         "request_number=%d "
                         "duplicate=true replay=true "
                         "cached_granted=%lu cached_result=%d "
                         "cached_final_unit=%s charging_type=%s",
                        imsi[0] ? imsi : "unknown",
                        apn[0] ? apn : "unknown",
                        cc_request_number,
                        (unsigned long)cached.granted_octets,
                        cached.result_code,
                        cached.final_unit ? "true" : "false",
                        cached.charging_type);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_IDEMPOTENT_REPLAY);
                return ocs_gy_send_cca_update(
                        msg, sid, imsi, apn, cc_request_number,
                        cached.granted_octets, cached.validity_time,
                        cached.final_unit, cached.final_unit_action);
            }
            /* Cached CCA not found — legacy record without CCA fields */
            ogs_warn("[ocs] CCR-U imsi=%s apn=%s "
                     "request_number=%d duplicate=true "
                     "but cached CCA not found (legacy record)",
                    imsi[0] ? imsi : "unknown",
                    apn[0] ? apn : "unknown",
                    cc_request_number);
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /*
         * Per-session lock: serialize concurrent CCR-U/T for same session.
         * CCR-U and CCR-T must use the same lock to prevent TOCTOU races.
         */
        ocs_session_lock(sid ? (char *)sid : "");

        /*
         * Re-check idempotency inside lock. Another thread may have
         * processed the same request between our fast check and lock acquire.
         */
        if (ocs_db_usage_exists(sid ? (char *)sid : "",
                cc_request_type, cc_request_number) == OGS_OK) {
            ocs_db_cached_cca_t cached;
            if (ocs_db_find_cached_cca(sid ? (char *)sid : "",
                    cc_request_type, cc_request_number,
                    &cached) == OGS_OK) {
                ogs_debug("[ocs] CCR-U idempotency re-check: "
                         "duplicate=true replay=true (inside lock)");
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_cca_update(
                        msg, sid, imsi, apn, cc_request_number,
                        cached.granted_octets, cached.validity_time,
                        cached.final_unit, cached.final_unit_action);
            }
            ogs_warn("[ocs] CCR-U idempotency re-check: "
                     "duplicate but no cached CCA (inside lock)");
            ocs_session_unlock(sid ? (char *)sid : "");
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /*
         * Validate session is still active inside lock.
         * If session was closed between fast check and lock, reject.
         */
        {
            char sess_state[16] = "";
            if (sid && ocs_db_get_session_state(
                    (char *)sid, sess_state, sizeof(sess_state)) == OGS_OK &&
                strcmp(sess_state, "active") != 0) {
                ogs_warn("[ocs] CCR-U imsi=%s session=%s "
                         "state=%s (not active, rejecting inside lock)",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown",
                        sess_state);
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
        }

        if (!rule_selected) {
            /*
             * Settlement-only path: charge what the peer reports against the
             * reservation created by CCR-I, then refuse further quota.
             */
            int settle_rc = ocs_db_settle_active_reservation(
                    imsi[0] ? imsi : "",
                    sid ? (char *)sid : "",
                    apn[0] ? apn : "",
                    total_octets,
                    &new_available, &exhausted);

            if (settle_rc == OCS_DB_SETTLE_ERROR) {
                ogs_error("[ocs] CCR-U settlement failed without a selected "
                          "rule: imsi=%s session=%s",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown");
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            if (settle_rc == OCS_DB_SETTLE_OK)
                ocs_metrics_inst_global_dec(
                        OCS_METR_GLOB_GAUGE_RESERVATIONS_ACTIVE);

            granted_octets = 0;
            final_unit = 1;
            final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
        } else if (!strcmp(charging_type, "data_volume")) {
            /*
             * data_volume APN: settle previous reservation, then
             * reserve next grant.
             */
            if (ocs_db_settle_active_reservation(
                    imsi[0] ? imsi : "",
                    sid ? (char *)sid : "",
                    apn[0] ? apn : "",
                    total_octets,
                    &new_available, &exhausted) != OGS_OK) {
                ogs_warn("[ocs] CCR-U settle failed: imsi=%s session=%s",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown");
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            /* Reservation settled → active count decreases */
            ocs_metrics_inst_global_dec(
                    OCS_METR_GLOB_GAUGE_RESERVATIONS_ACTIVE);
        } else if (!strcmp(charging_type, "free")) {
            /* free APN: no settlement */
            new_available = 0;
            exhausted = 0;
        } else {
            ogs_warn("[ocs] CCR-U unsupported charging_type: "
                     "imsi=%s apn=%s charging_type=%s",
                    imsi, apn, charging_type);
            ocs_session_unlock(sid ? (char *)sid : "");
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /*
         * Calculate next grant before writing usage record,
         * so we can save the CCA result for replay.
         */
        if (!rule_selected) {
            /* Zero grant with FUI already set above. */
        } else if (!strcmp(charging_type, "free")) {
            /* Free APN: always grant full quota, no FUI */
            granted_octets = (uint64_t)tariff_plan.quota_per_grant;
            final_unit = 0;
            final_unit_action = 0;
        } else if (exhausted) {
            /* Balance exhausted: grant 0, FUI TERMINATE */
            granted_octets = 0;
            final_unit = 1;
            final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
        } else if (new_available >= tariff_plan.quota_per_grant) {
            /* Sufficient balance: normal grant, no FUI */
            granted_octets = tariff_plan.quota_per_grant;
            final_unit = 0;
            final_unit_action = 0;
        } else {
            /* Low balance: grant remaining, FUI TERMINATE */
            granted_octets = (uint64_t)new_available;
            final_unit = 1;
            final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
        }

        /* Reserve next grant for data_volume APN */
        if (rule_selected && !strcmp(charging_type, "data_volume") &&
            granted_octets > 0) {
            int64_t before_avail = 0, after_avail = 0;
            int64_t reserved_grant = 0;

            if (ocs_db_reserve_quota(
                    sid ? (char *)sid : "",
                    imsi[0] ? imsi : "",
                    apn[0] ? apn : "",
                    "UPDATE", (int)cc_request_number,
                    (int64_t)granted_octets, 2001,
                    (int32_t)validity_time,
                    final_unit, final_unit_action,
                    &before_avail, &after_avail,
                    (int)rule.rating_group,
                    (int)rule.service_identifier,
                    rule.rule_id, &reserved_grant) == OGS_OK) {
                /*
                 * Grant exactly what was reserved. Advertising the planned
                 * amount after a partial allocation would hand the peer
                 * quota the subscriber does not have.
                 */
                if (reserved_grant > 0)
                    granted_octets = (uint64_t)reserved_grant;
                else
                    granted_octets = 0;
                new_available = after_avail;
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_GAUGE_RESERVATIONS_ACTIVE);
            } else {
                /* Could not allocate: stop the session at this grant. */
                granted_octets = 0;
                final_unit = 1;
                final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
            }
        }

        /*
         * Write usage record with CCA result and update session.
         * Use total_octets as reported by PGW-C (what it consumed).
         */
        ocs_db_insert_usage_with_cca(
                sid ? (char *)sid : "",
                imsi[0] ? imsi : "",
                apn[0] ? apn : "",
                cc_request_type, cc_request_number,
                input_octets, output_octets, total_octets,
                charging_type,
                2001,
                granted_octets, validity_time,
                final_unit, final_unit_action,
                (int)rule.rating_group,
                (int)rule.service_identifier,
                rule.rule_id);
        ocs_db_update_session(
                sid ? (char *)sid : "",
                cc_request_number, total_octets);

        if (!strcmp(charging_type, "data_volume")) {
            ogs_info("[ocs] CCR-U imsi=%s apn=%s "
                     "request_number=%d "
                     "input=%lu output=%lu total=%lu "
                     "after_available=%ld granted=%lu "
                     "charging_type=%s exhausted=%d "
                     "final_unit=%s final_unit_action=%s "
                     "result_code=2001",
                    imsi[0] ? imsi : "unknown",
                    apn[0] ? apn : "unknown",
                    cc_request_number,
                    (unsigned long)input_octets,
                    (unsigned long)output_octets,
                    (unsigned long)total_octets,
                    (long)new_available,
                    (unsigned long)granted_octets,
                    charging_type,
                    exhausted,
                    final_unit ? "true" : "false",
                    final_unit ? "TERMINATE" : "-");
        } else {
            ogs_info("[ocs] CCR-U imsi=%s apn=%s "
                     "request_number=%d "
                     "input=%lu output=%lu total=%lu "
                     "charged=false granted=%lu "
                     "charging_type=%s result_code=2001",
                    imsi[0] ? imsi : "unknown",
                    apn[0] ? apn : "unknown",
                    cc_request_number,
                    (unsigned long)input_octets,
                    (unsigned long)output_octets,
                    (unsigned long)total_octets,
                    (unsigned long)granted_octets,
                    charging_type);
        }

        /* FUI counter: CCR-U returned FUI */
        if (final_unit)
            ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_FUI_RETURNED);

        ocs_session_unlock(sid ? (char *)sid : "");

        return ocs_gy_send_cca_update(
                msg, sid, imsi, apn, cc_request_number,
                granted_octets, validity_time,
                final_unit, final_unit_action);

    } else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST) {
        /*
         * CCR-T: parse final Used-Service-Unit, deduct balance,
         * write usage record, close session.
         *
         * SMF sends incremental Used-Service-Unit (delta since last
         * CCR-U or CCR-I), so we can safely deduct without
         * double-counting.
         */
        uint64_t input_octets = 0;
        uint64_t output_octets = 0;
        uint64_t total_octets = 0;
        int64_t new_available = 0;
        int exhausted = 0;
        ocs_db_subscriber_t subscriber;
        ocs_db_tariff_rule_t rule;
        const char *charging_type = NULL;
        int rule_selected = 0;

        CHECK_FCT(fd_msg_search_avp(qry,
                ogs_diam_gy_multiple_services_cc, &avpch1));
        if (avpch1) {
            CHECK_FCT(fd_avp_search_avp(avpch1,
                    ogs_diam_gy_used_service_unit, &avpch2));
            if (avpch2) {
                ocs_gy_used_units_t used;

                if (ocs_gy_parse_used_units(avpch2, &used) != OGS_OK ||
                    ocs_gy_used_units_total(&used, &total_octets) != 0) {
                    ogs_error("[ocs] CCR-T unusable used units: "
                              "imsi=%s session=%s total=%lu input=%lu "
                              "output=%lu",
                            imsi[0] ? imsi : "unknown",
                            sid ? (char *)sid : "unknown",
                            (unsigned long)used.total,
                            (unsigned long)used.input,
                            (unsigned long)used.output);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_INVALID_AVP_VALUE",
                            cc_request_type, cc_request_number);
                }
                input_octets = used.input;
                output_octets = used.output;

                if (!ocs_gy_octets_representable(total_octets)) {
                    ogs_error("[ocs] CCR-T octets exceed int64: imsi=%s "
                              "session=%s total=%lu",
                            imsi[0] ? imsi : "unknown",
                            sid ? (char *)sid : "unknown",
                            (unsigned long)total_octets);
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_INVALID_AVP_VALUE",
                            cc_request_type, cc_request_number);
                }
            }
        }

        /*
         * Select the tariff rule for this request. A selection failure must
         * never prevent settlement of usage the reservation already covers.
         */
        if (imsi[0] &&
            ocs_db_find_subscriber_by_imsi(imsi, &subscriber) == OGS_OK) {
            ocs_db_tariff_decision_t decision;
            ocs_tariff_select_status_t sel = ocs_db_select_tariff_rule_u32(
                    subscriber.plan_id, apn[0] ? apn : "",
                    rating_group_u32, rating_group_present,
                    service_identifier_u32, service_identifier_present,
                    &rule, &decision);

            rule_selected = (apn[0] && sel == OCS_TARIFF_SELECT_OK);
            if (rule_selected) {
                charging_type = rule.charging_type;
                ogs_info("[ocs] CCR-T tariff rule matched imsi=%s "
                         "rule_id=%s specificity=%d priority=%d reason=%s",
                        imsi, rule.rule_id[0] ? rule.rule_id : "-",
                        decision.specificity, decision.priority,
                        decision.reason);
            } else {
                ogs_warn("[ocs] CCR-T tariff rule not selected: "
                         "imsi=%s apn=%s rating_group=%d "
                         "service_identifier=%d status=%d reason=%s; "
                         "settling the existing reservation only",
                        imsi, apn[0] ? apn : "unknown",
                        rating_group, service_identifier, (int)sel,
                        decision.reason);
                memset(&rule, 0, sizeof(rule));
            }
        }
        if (!rule_selected)
            charging_type = "unknown";

        /*
         * Idempotency check: if this Session-Id + CC-Request-Type +
         * CC-Request-Number was already processed, replay cached CCA.
         */
        if (ocs_db_usage_exists(sid ? (char *)sid : "",
                cc_request_type, cc_request_number) == OGS_OK) {
            ocs_db_cached_cca_t cached;
            if (ocs_db_find_cached_cca(sid ? (char *)sid : "",
                    cc_request_type, cc_request_number,
                    &cached) == OGS_OK) {
                ogs_info("[ocs] CCR-T imsi=%s apn=%s session=%s "
                         "request_number=%d "
                         "duplicate=true replay=true "
                         "cached_result=%d charging_type=%s",
                        imsi[0] ? imsi : "unknown",
                        apn[0] ? apn : "unknown",
                        sid ? (char *)sid : "unknown",
                        cc_request_number,
                        cached.result_code,
                        cached.charging_type);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_IDEMPOTENT_REPLAY);
                return ocs_gy_send_cca_terminate(
                        msg, sid, imsi, apn, cc_request_number);
            }
            /* Cached CCA not found — legacy record */
            ogs_warn("[ocs] CCR-T imsi=%s apn=%s session=%s "
                     "request_number=%d duplicate=true "
                     "but cached CCA not found (legacy record)",
                    imsi[0] ? imsi : "unknown",
                    apn[0] ? apn : "unknown",
                    sid ? (char *)sid : "unknown",
                    cc_request_number);
            return ocs_gy_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /*
         * Per-session lock: serialize concurrent CCR-U/T for same session.
         * CCR-U and CCR-T must use the same lock to prevent TOCTOU races.
         */
        ocs_session_lock(sid ? (char *)sid : "");

        /*
         * Session state routing inside lock:
         *
         *   state=active   → claim (active→closing), start termination
         *   state=closing  → if Gy owns it: resume interrupted termination
         *                    if Lifecycle owns it: defer to Lifecycle
         *   state=closed   → idempotent success/replay
         *
         * Recovery: if TERMINATION usage exists but session is not closed,
         * we must complete the termination (close session) before returning.
         */
        {
            char sess_state[16] = "";
            int state_ok = OGS_ERROR;
            int term_usage_exists = 0;

            if (sid)
                state_ok = ocs_db_get_session_state(
                        (char *)sid, sess_state, sizeof(sess_state));

            /* Check if TERMINATION usage already exists (for recovery) */
            if (ocs_db_usage_exists(sid ? (char *)sid : "",
                    cc_request_type, cc_request_number) == OGS_OK) {
                term_usage_exists = 1;
            }

            /*
             * Case 1: Session closed → idempotent success.
             * This handles normal replay and completed termination.
             */
            if (state_ok == OGS_OK && strcmp(sess_state, "closed") == 0) {
                ogs_debug("[ocs] CCR-T imsi=%s session=%s "
                         "state=closed (already terminated)",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown");
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_cca_terminate(
                        msg, sid, imsi, apn, cc_request_number);
            }

            /*
             * Case 2: TERMINATION usage exists but session not closed.
             * Interrupted after insert, before close_session.
             * Complete the termination: close session → replay.
             */
            if (term_usage_exists && state_ok == OGS_OK &&
                strcmp(sess_state, "closed") != 0) {
                ogs_warn("[ocs] CCR-T imsi=%s session=%s "
                         "recovery: TERMINATION usage exists but "
                         "state=%s → closing session",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown",
                        sess_state);
                ocs_db_close_session(
                        sid ? (char *)sid : "", total_octets);
                ocs_metrics_inst_global_dec(
                        OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE);
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_cca_terminate(
                        msg, sid, imsi, apn, cc_request_number);
            }

            /*
             * Case 3: Session closing, Gy owns it → resume termination.
             * Skip claim (already closing), proceed with settle/close/insert.
             */
            if (state_ok == OGS_OK && strcmp(sess_state, "closing") == 0) {
                if (sid && ocs_db_is_gy_closing((char *)sid) == OGS_OK) {
                    ogs_info("[ocs] CCR-T imsi=%s session=%s "
                             "state=closing (Gy owns) → resuming termination",
                            imsi[0] ? imsi : "unknown",
                            sid ? (char *)sid : "unknown");
                    /* Fall through to settle/close/insert */
                } else {
                    ogs_warn("[ocs] CCR-T imsi=%s session=%s "
                             "state=closing (Lifecycle owns) → deferred",
                            imsi[0] ? imsi : "unknown",
                            sid ? (char *)sid : "unknown");
                    ocs_session_unlock(sid ? (char *)sid : "");
                    return ocs_gy_send_cca_terminate(
                            msg, sid, imsi, apn, cc_request_number);
                }
            } else if (state_ok == OGS_OK &&
                       strcmp(sess_state, "active") == 0) {
                /*
                 * Case 4: Session active → claim and start termination.
                 */
                if (sid && ocs_db_claim_session_termination(
                            (char *)sid) != OGS_OK) {
                    ogs_warn("[ocs] CCR-T imsi=%s session=%s "
                             "failed to claim termination",
                            imsi[0] ? imsi : "unknown",
                            sid ? (char *)sid : "unknown");
                    ocs_session_unlock(sid ? (char *)sid : "");
                    return ocs_gy_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
            } else {
                ogs_warn("[ocs] CCR-T imsi=%s session=%s "
                         "state=%s (unexpected)",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown",
                        sess_state);
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
        }

        /*
         * Settle final usage from active reservation for data_volume.
         * SMF CCR-T sends incremental delta since last CCR-U,
         * so this is safe (no double-counting).
         *
         * Error semantics:
         *   OCS_DB_SETTLE_OK            → continue
         *   OCS_DB_SETTLE_ALREADY_SETTLED → continue (recovery)
         *   OCS_DB_SETTLE_ERROR          → stop, keep session closing
         */
        if ((!strcmp(charging_type, "data_volume") || !rule_selected) &&
            imsi[0]) {
            int settle_rc = ocs_db_settle_active_reservation(
                    imsi, sid ? (char *)sid : "",
                    apn[0] ? apn : "",
                    total_octets, &new_available, &exhausted);
            if (settle_rc == OCS_DB_SETTLE_ERROR) {
                ogs_error("[ocs] CCR-T imsi=%s session=%s "
                         "settle failed (real DB error)",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown");
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            /* settle_rc == OK or ALREADY_SETTLED → continue */

            /* Close any remaining active reservations */
            int close_rc = ocs_db_close_reservations_by_session(
                    sid ? (char *)sid : "");
            if (close_rc == OCS_DB_CLOSE_ERROR) {
                ogs_error("[ocs] CCR-T imsi=%s session=%s "
                         "close_reservations failed (real DB error)",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown");
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            /* Reservation closed → active count decreases */
            ocs_metrics_inst_global_dec(
                    OCS_METR_GLOB_GAUGE_RESERVATIONS_ACTIVE);
        }

        if (!strcmp(charging_type, "data_volume")) {
            ogs_info("[ocs] CCR-T imsi=%s apn=%s session=%s "
                     "cc_request_number=%d "
                     "input=%lu output=%lu total=%lu "
                     "after_available=%ld charging_type=%s state=closed",
                    imsi[0] ? imsi : "unknown",
                    apn[0] ? apn : "unknown",
                    sid ? (char *)sid : "unknown",
                    cc_request_number,
                    (unsigned long)input_octets,
                    (unsigned long)output_octets,
                    (unsigned long)total_octets,
                    (long)new_available,
                    charging_type);
        } else {
            ogs_info("[ocs] CCR-T imsi=%s apn=%s session=%s "
                     "cc_request_number=%d "
                     "input=%lu output=%lu total=%lu "
                     "charged=false charging_type=%s state=closed",
                    imsi[0] ? imsi : "unknown",
                    apn[0] ? apn : "unknown",
                    sid ? (char *)sid : "unknown",
                    cc_request_number,
                    (unsigned long)input_octets,
                    (unsigned long)output_octets,
                    (unsigned long)total_octets,
                    charging_type);
        }

        /*
         * Write final usage record with CCA result.
         *
         * Error semantics:
         *   OCS_DB_INSERT_OK       → continue
         *   OCS_DB_INSERT_DUPLICATE → continue (idempotent)
         *   OCS_DB_INSERT_ERROR     → stop, keep session closing
         */
        {
            int insert_rc = ocs_db_insert_usage_with_cca(
                    sid ? (char *)sid : "",
                    imsi[0] ? imsi : "",
                    apn[0] ? apn : "",
                    cc_request_type, cc_request_number,
                    input_octets, output_octets, total_octets,
                    charging_type,
                    2001, 0, 0, 0, 0,
                    (int)rule.rating_group,
                    (int)rule.service_identifier,
                    rule.rule_id);
            if (insert_rc == OCS_DB_INSERT_ERROR) {
                ogs_error("[ocs] CCR-T imsi=%s session=%s "
                         "insert TERMINATION usage failed (real DB error)",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown");
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            /* insert_rc == OK or DUPLICATE → continue */
        }

        /*
         * Close session.
         *
         * Error semantics:
         *   OCS_DB_CLOSE_OK    → success, return CCA-T
         *   OCS_DB_CLOSE_ERROR → return error, session stays closing
         *                        retry will find TERMINATION usage +
         *                        Gy-owned closing → retry close_session
         */
        {
            int close_rc = ocs_db_close_session(
                    sid ? (char *)sid : "", total_octets);
            if (close_rc == OCS_DB_CLOSE_ERROR) {
                ogs_error("[ocs] CCR-T imsi=%s session=%s "
                         "close_session failed (real DB error)",
                        imsi[0] ? imsi : "unknown",
                        sid ? (char *)sid : "unknown");
                ocs_session_unlock(sid ? (char *)sid : "");
                return ocs_gy_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
        }

        ocs_metrics_inst_global_dec(OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE);

        ocs_session_unlock(sid ? (char *)sid : "");

        return ocs_gy_send_cca_terminate(
                msg, sid, imsi, apn, cc_request_number);

    } else {
        /*
         * CCR-E (EVENT) not yet implemented.
         * Return DIAMETER_UNABLE_TO_COMPLY.
         */
        ogs_warn("[ocs] CCR cc_request_type=%d not handled yet, "
                 "returning DIAMETER_UNABLE_TO_COMPLY",
                 cc_request_type);

        return ocs_gy_send_error_cca(msg,
                "DIAMETER_UNABLE_TO_COMPLY",
                cc_request_type, cc_request_number);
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

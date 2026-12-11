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
#include "ocs-sms-op.h"
#include "metrics.h"

#include <mongoc/mongoc.h>

/* Restore OCS log domain after ogs-metrics.h redefined it */
#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

#include "ogs-diameter-common.h"
#include "ogs-diameter-gy.h"

/* Ro default: 60 seconds voice grant */
#define OCS_RO_DEFAULT_GRANT_SECONDS    60
#define OCS_RO_DEFAULT_VALIDITY_TIME    60

static void ro_voice_op_id(const char *imsi, const char *session_id,
        int cc_request_type, int cc_request_number, char out[65])
{
    char canonical[768];
    uint8_t digest[OGS_SHA256_DIGEST_SIZE];
    ogs_sha256_ctx ctx;
    int i;

    snprintf(canonical, sizeof(canonical), "ro-voice|%s|%s|%d|%d",
            imsi ? imsi : "", session_id ? session_id : "",
            cc_request_type, cc_request_number);
    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)canonical,
            (uint32_t)strlen(canonical));
    ogs_sha256_final(&ctx, digest);
    for (i = 0; i < OGS_SHA256_DIGEST_SIZE; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
}

/*
 * Remove duplicate Origin-Host and Origin-Realm AVPs from a message.
 *
 * Kamailio's ims_charging module incorrectly adds Origin-Host and
 * Origin-Realm to the CCR (they should only appear in answers per
 * RFC 6733).  When fd_msg_new_answer_from_req() creates the CCA from
 * the CCR, these duplicates are carried over.  The freeDiameter
 * framework then rejects the CCA with DIAMETER_AVP_OCCURS_TOO_MANY_TIMES.
 *
 * This function keeps only the FIRST occurrence of each and removes extras.
 */
static void ocs_ro_strip_duplicate_origin(struct msg *m)
{
    struct avp *cur = NULL;
    struct avp *next = NULL;
    struct avp *first_oh = NULL;
    struct avp *first_or = NULL;
    struct avp_hdr *hdr = NULL;
    int depth = 0;

    /* Walk through all top-level AVPs */
    if (fd_msg_browse(m, MSG_BRW_FIRST_CHILD, (void **)&cur, &depth) != 0)
        return;

    while (cur) {
        /* Get next before potential removal */
        fd_msg_browse(cur, MSG_BRW_NEXT, (void **)&next, &depth);

        if (fd_msg_avp_hdr(cur, &hdr) == 0 && hdr) {
            if (hdr->avp_code == 264 && hdr->avp_vendor == 0) {
                /* Origin-Host */
                if (!first_oh) {
                    first_oh = cur;
                } else {
                    fd_msg_free(cur);
                }
            } else if (hdr->avp_code == 296 && hdr->avp_vendor == 0) {
                /* Origin-Realm */
                if (!first_or) {
                    first_or = cur;
                } else {
                    fd_msg_free(cur);
                }
            }
        }

        cur = next;
    }
}

/* Ro Service-Context-Id prefix for IMS telephony */
#define OCS_RO_SERVICE_CONTEXT_ID_3GPP  "32260@3gpp.org"

/* Buffer sizes */
#define OCS_MAX_SIP_URI_LEN     256
#define OCS_RO_MAX_IMSI_LEN     16

/*
 * Ro charging party policy.
 *
 * Default business model: caller-pays (主叫付费).  Voice and SMS Ro
 * sessions are charged to the Calling-Party-Address subscriber even when
 * the CCR is terminating (Role-Of-Node=TERMINATING) and its Subscription-Id
 * carries the called party.  Keeping this explicit avoids silently switching
 * the billing target when an S-CSCF sends a terminating CCR with an IMSI
 * Subscription-Id instead of a SIP URI.
 */
#define OCS_RO_CHARGING_PARTY   "calling"

/* Local dict objects reused from Gy init (Granted-Service-Unit, etc.) */
/* These are resolved in ocs_gy_init() and shared with Ro */

/* Ro-specific AVP lookups (IMS-Information, Calling/Called-Party-Address) */
static struct dict_object *IMS_Information = NULL;
static struct dict_object *Calling_Party_Address = NULL;
static struct dict_object *Called_Party_Address = NULL;
static struct dict_object *Role_Of_Node = NULL;
static int ro_dict_loaded = 0;

/*
 * Load Ro-specific AVP dictionary objects.
 * These may not be present in all freeDiameter builds.
 * Returns 0 on success (all found), or -1 if some are missing.
 */
static int ocs_ro_load_dict(void)
{
    int ret;

    if (ro_dict_loaded)
        return (IMS_Information && Calling_Party_Address && Called_Party_Address)
               ? 0 : -1;

    /* IMS-Information (AVP 876, vendor 10415) */
    ret = fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "IMS-Information", &IMS_Information, ENOENT);
    if (ret != 0) {
        ogs_warn("[ocs-ro] IMS-Information AVP not found in dictionary "
                 "(freeDiameter dict_dcca_3gpp may not define it)");
        IMS_Information = NULL;
    }

    /* Calling-Party-Address (AVP 897, vendor 10415) */
    ret = fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "Calling-Party-Address", &Calling_Party_Address, ENOENT);
    if (ret != 0) {
        ogs_warn("[ocs-ro] Calling-Party-Address AVP not found in dictionary");
        Calling_Party_Address = NULL;
    }

    /* Called-Party-Address (AVP 898, vendor 10415) */
    ret = fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "Called-Party-Address", &Called_Party_Address, ENOENT);
    if (ret != 0) {
        ogs_warn("[ocs-ro] Called-Party-Address AVP not found in dictionary");
        Called_Party_Address = NULL;
    }

    /* Role-Of-Node (AVP 829, vendor 10415). Optional: used only to make
     * caller-pays decisions and CDR/log annotations explicit. */
    ret = fd_dict_search(fd_g_config->cnf_dict,
            DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
            "Role-Of-Node", &Role_Of_Node, ENOENT);
    if (ret != 0) {
        ogs_warn("[ocs-ro] Role-Of-Node AVP not found in dictionary");
        Role_Of_Node = NULL;
    }

    ro_dict_loaded = 1;

    if (IMS_Information && Calling_Party_Address && Called_Party_Address) {
        ogs_info("[ocs-ro] Ro AVP dictionary loaded: "
                 "IMS-Information, Calling-Party-Address, Called-Party-Address, "
                 "Role-Of-Node=%s",
                 Role_Of_Node ? "ok" : "missing");
        return 0;
    }

    ogs_info("[ocs-ro] Ro AVP dictionary partially loaded: "
             "IMS-Information=%s Calling-Party-Address=%s Called-Party-Address=%s "
             "Role-Of-Node=%s",
             IMS_Information ? "ok" : "missing",
             Calling_Party_Address ? "ok" : "missing",
             Called_Party_Address ? "ok" : "missing",
             Role_Of_Node ? "ok" : "missing");
    return -1;
}

/*
 * Detect whether a CCR is Ro (IMS charging).
 * Strategy:
 *   1. Check Service-Context-Id for "32260@3gpp.org"
 *   2. Check if Service-Information contains IMS-Information
 * Returns true if Ro, false if Gy.
 */
bool ocs_ro_is_ro_ccr(struct msg *qry)
{
    struct avp *avpch1 = NULL;
    struct avp_hdr *hdr = NULL;

    /* Strategy 1: Check Service-Context-Id */
    if (fd_msg_search_avp(qry, ogs_diam_service_context_id, &avpch1) == 0
            && avpch1) {
        if (fd_msg_avp_hdr(avpch1, &hdr) == 0 && hdr) {
            if (hdr->avp_value->os.data && hdr->avp_value->os.len > 0) {
                char ctx_id[256];
                ogs_cpystrn(ctx_id, (char *)hdr->avp_value->os.data,
                        ogs_min(hdr->avp_value->os.len + 1, sizeof(ctx_id)));
                if (strstr(ctx_id, OCS_RO_SERVICE_CONTEXT_ID_3GPP) != NULL) {
                    ogs_debug("[ocs-ro] Ro detected via Service-Context-Id: %s",
                             ctx_id);
                    return true;
                }
            }
        }
    }

    /* Strategy 2: Check for IMS-Information inside Service-Information */
    if (IMS_Information) {
        if (fd_msg_search_avp(qry,
                ogs_diam_gy_service_information, &avpch1) == 0 && avpch1) {
            struct avp *avpch2 = NULL;
            if (fd_avp_search_avp(avpch1, IMS_Information, &avpch2) == 0
                    && avpch2) {
                ogs_debug("[ocs-ro] Ro detected via IMS-Information AVP");
                return true;
            }
        }
    }

    return false;
}

/*
 * Add Final-Unit-Indication grouped AVP to MSCC for Ro.
 * Reuses Gy dictionary objects (Final_Unit_Indication, Final_Unit_Action).
 * Final-Unit-Indication (430):
 *   Final-Unit-Action (449) = action (0=TERMINATE)
 */
static int ocs_ro_add_final_unit_indication(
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
 * Build and send Ro CCA for CCR-I.
 * Grants CC-Time = granted_seconds.
 * When final_unit=true, includes Final-Unit-Indication TERMINATE.
 */
static int ocs_ro_send_cca_initial(
        struct msg **msg, os0_t sid,
        char *imsi, uint32_t cc_request_number,
        uint32_t granted_seconds, uint32_t validity_time,
        int final_unit, int final_unit_action)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    struct avp *avpch1 = NULL;
    struct avp *avpch2 = NULL;
    union avp_value val;

    CHECK_FCT(fd_msg_new_answer_from_req(
            fd_g_config->cnf_dict, msg, 0));
    ans = *msg;

    /* Strip duplicate Origin-Host/Origin-Realm carried over from CCR */
    ocs_ro_strip_duplicate_origin(ans);

    /* Auth-Application-Id = 4 (Credit-Control) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp));
    val.u32 = OGS_DIAM_GY_APPLICATION_ID;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* CC-Request-Type = INITIAL_REQUEST (1) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp));
    val.u32 = OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* CC-Request-Number */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp));
    val.u32 = cc_request_number;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /*
     * Multiple-Services-Credit-Control:
     *   Granted-Service-Unit:
     *     CC-Time = granted_seconds
     *   Validity-Time = validity_time
     */
    CHECK_FCT(fd_msg_avp_new(
            ogs_diam_gy_multiple_services_cc, 0, &avp));

    /* Granted-Service-Unit */
    CHECK_FCT(fd_msg_avp_new(Granted_Service_Unit, 0, &avpch1));

    /* CC-Time inside Granted-Service-Unit */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_time, 0, &avpch2));
    val.u32 = granted_seconds;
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
        CHECK_FCT(ocs_ro_add_final_unit_indication(
                avp, (int32_t)final_unit_action));
    }

    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Result-Code = DIAMETER_SUCCESS (2001) */
    CHECK_FCT(fd_msg_rescode_set(ans, (char *)"DIAMETER_SUCCESS", NULL, NULL, 1));

    ogs_info("[ocs] Ro CCA-I imsi=%s session=%s "
             "granted_seconds=%u validity=%u "
             "final_unit=%s final_unit_action=%s result_code=2001",
            imsi ? imsi : "unknown",
            sid ? (char *)sid : "unknown",
            granted_seconds, validity_time,
            final_unit ? "true" : "false",
            final_unit ? "TERMINATE" : "-");

    CHECK_FCT(fd_msg_send(msg, NULL, NULL));
    return 0;
}

/*
 * Build and send Ro CCA for CCR-T.
 */
static int ocs_ro_send_cca_terminate(
        struct msg **msg, os0_t sid,
        char *imsi, uint32_t cc_request_number)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    union avp_value val;

    CHECK_FCT(fd_msg_new_answer_from_req(
            fd_g_config->cnf_dict, msg, 0));
    ans = *msg;

    /* Strip duplicate Origin-Host/Origin-Realm carried over from CCR */
    ocs_ro_strip_duplicate_origin(ans);

    /* Auth-Application-Id = 4 (Credit-Control) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp));
    val.u32 = OGS_DIAM_GY_APPLICATION_ID;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* CC-Request-Type = TERMINATION_REQUEST (3) */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp));
    val.u32 = OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* CC-Request-Number */
    CHECK_FCT(fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp));
    val.u32 = cc_request_number;
    CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
    CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

    /* Result-Code = DIAMETER_SUCCESS (2001) */
    CHECK_FCT(fd_msg_rescode_set(ans, (char *)"DIAMETER_SUCCESS", NULL, NULL, 1));

    ogs_info("[ocs] Ro CCA-T imsi=%s session=%s state=closed result_code=2001",
            imsi ? imsi : "unknown",
            sid ? (char *)sid : "unknown");

    CHECK_FCT(fd_msg_send(msg, NULL, NULL));
    return 0;
}

/*
 * Send an error CCA for Ro.
 */
static int ocs_ro_send_error_cca(
        struct msg **msg, const char *rescode,
        uint32_t cc_request_type, uint32_t cc_request_number)
{
    struct msg *ans = NULL;
    struct avp *avp = NULL;
    union avp_value val;
    int ret;

    ret = fd_msg_new_answer_from_req(fd_g_config->cnf_dict, msg, 0);
    if (ret != 0) {
        ogs_error("[ocs-ro] fd_msg_new_answer_from_req failed: %d", ret);
        return ret;
    }
    ans = *msg;

    /* Strip duplicate Origin-Host/Origin-Realm carried over from CCR */
    ocs_ro_strip_duplicate_origin(ans);

    /* Auth-Application-Id = 4 */
    ret = fd_msg_avp_new(ogs_diam_auth_application_id, 0, &avp);
    if (ret == 0) {
        val.u32 = OGS_DIAM_GY_APPLICATION_ID;
        fd_msg_avp_setvalue(avp, &val);
        fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp);
    }

    /* CC-Request-Type */
    avp = NULL;
    ret = fd_msg_avp_new(ogs_diam_gy_cc_request_type, 0, &avp);
    if (ret == 0) {
        val.u32 = cc_request_type;
        fd_msg_avp_setvalue(avp, &val);
        fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp);
    }

    /* CC-Request-Number */
    avp = NULL;
    ret = fd_msg_avp_new(ogs_diam_gy_cc_request_number, 0, &avp);
    if (ret == 0) {
        val.u32 = cc_request_number;
        fd_msg_avp_setvalue(avp, &val);
        fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp);
    }

    fd_msg_rescode_set(ans, (char *)rescode, NULL, NULL, 1);
    fd_msg_send(msg, NULL, NULL);
    return 0;
}

/*
 * Parse Calling-Party-Address and Called-Party-Address from IMS-Information.
 * Gracefully handles missing AVPs (sets empty string).
 * Returns 0 on success, -1 on parse error.
 */
static int ocs_ro_parse_ims_info(struct msg *qry,
        char *calling_party, size_t calling_len,
        char *called_party, size_t called_len,
        char *service_context_id, size_t ctx_len,
        int *role_of_node)
{
    struct avp *avpch1 = NULL;
    struct avp_hdr *hdr = NULL;

    memset(calling_party, 0, calling_len);
    memset(called_party, 0, called_len);
    memset(service_context_id, 0, ctx_len);
    if (role_of_node)
        *role_of_node = -1;

    /* Parse Service-Context-Id */
    if (fd_msg_search_avp(qry, ogs_diam_service_context_id, &avpch1) == 0
            && avpch1) {
        if (fd_msg_avp_hdr(avpch1, &hdr) == 0 && hdr) {
            if (hdr->avp_value->os.data && hdr->avp_value->os.len > 0) {
                ogs_cpystrn(service_context_id,
                        (char *)hdr->avp_value->os.data,
                        ogs_min(hdr->avp_value->os.len + 1, ctx_len));
            }
        }
    }

    /* Parse IMS-Information > Calling-Party-Address, Called-Party-Address */
    if (!IMS_Information || !Calling_Party_Address || !Called_Party_Address)
        return 0;

    if (fd_msg_search_avp(qry,
            ogs_diam_gy_service_information, &avpch1) != 0 || !avpch1)
        return 0;

    {
        struct avp *ims_info = NULL;
        if (fd_avp_search_avp(avpch1, IMS_Information, &ims_info) != 0
                || !ims_info)
            return 0;

        /* Calling-Party-Address */
        struct avp *calling_avp = NULL;
        if (fd_avp_search_avp(ims_info,
                Calling_Party_Address, &calling_avp) == 0 && calling_avp) {
            if (fd_msg_avp_hdr(calling_avp, &hdr) == 0 && hdr) {
                if (hdr->avp_value->os.data && hdr->avp_value->os.len > 0) {
                    ogs_cpystrn(calling_party,
                            (char *)hdr->avp_value->os.data,
                            ogs_min(hdr->avp_value->os.len + 1, calling_len));
                }
            }
        }

        /* Called-Party-Address */
        struct avp *called_avp = NULL;
        if (fd_avp_search_avp(ims_info,
                Called_Party_Address, &called_avp) == 0 && called_avp) {
            if (fd_msg_avp_hdr(called_avp, &hdr) == 0 && hdr) {
                if (hdr->avp_value->os.data && hdr->avp_value->os.len > 0) {
                    ogs_cpystrn(called_party,
                            (char *)hdr->avp_value->os.data,
                            ogs_min(hdr->avp_value->os.len + 1, called_len));
                }
            }
        }

        /* Role-Of-Node: 0=ORIGINATING, 1=TERMINATING */
        if (role_of_node && Role_Of_Node) {
            struct avp *role_avp = NULL;
            if (fd_avp_search_avp(ims_info,
                    Role_Of_Node, &role_avp) == 0 && role_avp) {
                if (fd_msg_avp_hdr(role_avp, &hdr) == 0 && hdr)
                    *role_of_node = hdr->avp_value->i32;
            }
        }
    }

    return 0;
}

/*
 * Parse CC-Time from Requested-Service-Unit or Used-Service-Unit
 * inside Multiple-Services-Credit-Control.
 * Returns the time value, or 0 if not present.
 */
static uint32_t ocs_ro_parse_cc_time_from_mscc(
        struct avp *mscc, struct dict_object *su_avp)
{
    struct avp *su = NULL;
    struct avp *time_avp = NULL;
    struct avp_hdr *hdr = NULL;

    if (!mscc || !su_avp)
        return 0;

    if (fd_avp_search_avp(mscc, su_avp, &su) != 0 || !su)
        return 0;

    if (fd_avp_search_avp(su, ogs_diam_gy_cc_time, &time_avp) != 0
            || !time_avp)
        return 0;

    if (fd_msg_avp_hdr(time_avp, &hdr) != 0 || !hdr)
        return 0;

    return hdr->avp_value->u32;
}

static const char *ocs_ro_role_name(int role_of_node)
{
    switch (role_of_node) {
    case 0:
        return "originating";
    case 1:
        return "terminating";
    default:
        return "unknown";
    }
}

/*
 * Extract the user part from a SIP/tel URI:
 *   sip:639190000005@ims...  -> 639190000005
 *   tel:+639190000005        -> +639190000005
 * Returns 0 on success, -1 when the URI is empty/too long.
 */
static int ocs_ro_extract_user_part(const char *uri,
        char *out, size_t out_len)
{
    const char *p;
    const char *end;
    size_t len;

    if (!uri || !uri[0] || !out || out_len == 0)
        return -1;

    p = strchr(uri, ':');
    p = p ? p + 1 : uri;
    end = strchr(p, '@');
    len = end ? (size_t)(end - p) : strlen(p);
    if (len == 0 || len >= out_len)
        return -1;

    memcpy(out, p, len);
    out[len] = '\0';
    return 0;
}

/*
 * Resolve the caller's IMSI from Calling-Party-Address.
 * Caller-pays is the default Ro policy, so this is the primary lookup;
 * the Subscription-Id is only a fallback when the caller cannot be found.
 */
/* 用户部分是否为 IMSI 形式（纯数字、14~15 位）。 */
static int ocs_ro_looks_like_imsi(const char *s)
{
    size_t len;
    size_t i;

    if (!s || !s[0])
        return 0;
    len = strlen(s);
    if (len < 14 || len > 15)
        return 0;
    for (i = 0; i < len; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return 1;
}

static int ocs_ro_resolve_caller_imsi(const char *calling_party,
        char *imsi, size_t imsi_len,
        char *source, size_t source_len)
{
    char msisdn[32];
    ocs_db_subscriber_t sub;

    if (!calling_party || !calling_party[0])
        return -1;
    if (ocs_ro_extract_user_part(calling_party,
            msisdn, sizeof(msisdn)) != 0)
        return -1;

    if (ocs_db_find_subscriber_by_msisdn(msisdn, &sub) == OGS_OK
            && sub.imsi[0]) {
        ogs_cpystrn(imsi, sub.imsi, imsi_len);
        if (source && source_len > 0)
            snprintf(source, source_len,
                    "calling-party-address(%s)", msisdn);
        return 0;
    }

    /*
     * 终端也可能用 IMPU 形式作主叫，例如
     *   P-Asserted-Identity: <sip:460020000000005@ims.mnc002.mcc460.3gppnetwork.org>
     * 此时用户部分就是 IMSI，按 MSISDN 查不到就按 IMSI 直接兜底，
     * 否则该用户的短信/呼叫会因"取不到 IMSI"被计费拒绝。
     */
    if (ocs_ro_looks_like_imsi(msisdn)
            && ocs_db_find_subscriber_by_imsi(msisdn, &sub) == OGS_OK
            && sub.imsi[0]) {
        ogs_cpystrn(imsi, sub.imsi, imsi_len);
        if (source && source_len > 0)
            snprintf(source, source_len,
                    "calling-party-imsi(%s)", msisdn);
        return 0;
    }

    return -1;
}

/*
 * Handle Ro CCR (CCR-I or CCR-T).
 * Called from ocs_gy_ccr_cb() after Ro detection.
 *
 * Phase 27.1: CCR-I creates session, returns CCA-I with CC-Time=60.
 *             CCR-T closes session, writes usage, returns CCA-T.
 * Phase 27.2: CCR-U updates session used_seconds, returns CCA-U
 *             with CC-Time=60 + Validity-Time=60.
 *             Idempotency: duplicate CCR-U detected by session+type+number.
 *             No voice balance deduction in this phase.
 */
int ocs_ro_handle_ccr(struct msg **msg, struct avp *avp,
        struct session *sess, void *opaque,
        enum disp_action *act,
        uint32_t cc_request_type, uint32_t cc_request_number,
        os0_t sid, char *imsi)
{
    struct msg *qry = *msg;
    struct avp *avpch1 = NULL;
    char calling_party[OCS_MAX_SIP_URI_LEN + 1];
    char called_party[OCS_MAX_SIP_URI_LEN + 1];
    char service_context_id[256];
    char subscription_imsi[OCS_RO_MAX_IMSI_LEN] = "";
    char imsi_source[128] = "";
    const char *charge_party = OCS_RO_CHARGING_PARTY;
    int role_of_node = -1;
    int rating_group = 0;
    int service_identifier = 0;

    /* Parse IMS-specific AVPs from CCR */
    ocs_ro_parse_ims_info(qry,
            calling_party, sizeof(calling_party),
            called_party, sizeof(called_party),
            service_context_id, sizeof(service_context_id),
            &role_of_node);

    if (imsi[0])
        ogs_cpystrn(subscription_imsi, imsi, sizeof(subscription_imsi));

    /*
     * Caller-pays policy (default): always charge the calling party.
     *
     * The S-CSCF's terminating CCR carries the called party in
     * Subscription-Id, and a terminating Role-Of-Node, but the business
     * model is still "caller pays".  Resolve the caller from
     * Calling-Party-Address first; only fall back to Subscription-Id when
     * the caller cannot be resolved (originating CCR), and never charge a
     * terminating CCR's called-party IMSI to the called subscriber.
     */
    {
        char caller_imsi[OCS_RO_MAX_IMSI_LEN] = "";
        char caller_source[128] = "";
        int caller_ok = ocs_ro_resolve_caller_imsi(
                calling_party, caller_imsi, sizeof(caller_imsi),
                caller_source, sizeof(caller_source));

        if (caller_ok == 0) {
            if (subscription_imsi[0] &&
                    strcmp(subscription_imsi, caller_imsi) != 0) {
                ogs_info("[ocs] Ro caller-pays override: role=%s "
                         "subscription-imsi=%s -> caller-imsi=%s",
                        ocs_ro_role_name(role_of_node),
                        subscription_imsi, caller_imsi);
            }
            ogs_cpystrn(imsi, caller_imsi, OCS_RO_MAX_IMSI_LEN);
            ogs_cpystrn(imsi_source, caller_source, sizeof(imsi_source));
            ogs_info("[ocs] Ro caller-pays: resolved caller imsi=%s "
                     "source=%s role=%s",
                    imsi, imsi_source, ocs_ro_role_name(role_of_node));
        } else if (subscription_imsi[0]) {
            if (role_of_node == 1) {
                ogs_error("[ocs] Ro caller-pays: terminating CCR but "
                          "caller unresolved; refusing to charge "
                          "called-party IMSI %s",
                        subscription_imsi);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            ogs_cpystrn(imsi, subscription_imsi, OCS_RO_MAX_IMSI_LEN);
            ogs_cpystrn(imsi_source, "subscription-id",
                    sizeof(imsi_source));
            ogs_warn("[ocs] Ro caller-pays: caller unresolved, using "
                     "Subscription-Id imsi=%s role=%s",
                    imsi, ocs_ro_role_name(role_of_node));
        } else if ((cc_request_type ==
                        OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST ||
                    cc_request_type ==
                        OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST)
                && sid) {
            /*
             * UPDATE/TERMINATION without IMS-Information: reuse the IMSI
             * recorded at CCR-I so the session still closes correctly.
             */
            ocs_db_session_t ro_sess;
            if (ocs_db_find_ro_session((char *)sid, &ro_sess) == OGS_OK
                    && ro_sess.imsi[0]) {
                ogs_cpystrn(imsi, ro_sess.imsi, OCS_RO_MAX_IMSI_LEN);
                ogs_cpystrn(imsi_source, "session-record",
                        sizeof(imsi_source));
                ogs_warn("[ocs] Ro caller-pays: caller unresolved, using "
                         "session IMSI %s for cc_request_type=%d",
                        imsi, cc_request_type);
            }
        }

        if (!imsi[0]) {
            ogs_warn("[ocs] Ro caller-pays: no charging IMSI "
                     "(role=%s calling=%s called=%s)",
                    ocs_ro_role_name(role_of_node),
                    calling_party[0] ? calling_party : "-",
                    called_party[0] ? called_party : "-");
        }
    }

    /* Parse Rating-Group and Service-Identifier from MSCC */
    CHECK_FCT(fd_msg_search_avp(qry,
            ogs_diam_gy_multiple_services_cc, &avpch1));
    if (avpch1) {
        struct avp_hdr *hdr = NULL;
        if (Rating_Group) {
            struct avp *avprg = NULL;
            CHECK_FCT(fd_avp_search_avp(avpch1, Rating_Group, &avprg));
            if (avprg) {
                CHECK_FCT(fd_msg_avp_hdr(avprg, &hdr));
                rating_group = hdr->avp_value->i32;
            }
        }
        if (ogs_diam_gy_service_id) {
            struct avp *avpsi = NULL;
            CHECK_FCT(fd_avp_search_avp(avpch1,
                    ogs_diam_gy_service_id, &avpsi));
            if (avpsi) {
                CHECK_FCT(fd_msg_avp_hdr(avpsi, &hdr));
                service_identifier = hdr->avp_value->i32;
            }
        }
    }

    ogs_info("[ocs] Ro CCR imsi=%s session=%s "
             "cc_request_type=%d cc_request_number=%d "
             "role=%s charge_party=%s imsi_source=%s "
             "service_context_id=%s "
             "calling=%s called=%s "
             "rating_group=%d service_identifier=%d",
            imsi[0] ? imsi : "unknown",
            sid ? (char *)sid : "unknown",
            cc_request_type, cc_request_number,
            ocs_ro_role_name(role_of_node),
            charge_party,
            imsi_source[0] ? imsi_source : "-",
            service_context_id[0] ? service_context_id : "-",
            calling_party[0] ? calling_party : "-",
            called_party[0] ? called_party : "-",
            rating_group, service_identifier);

    if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_INITIAL_REQUEST) {
        /*
         * Ro CCR-I (Phase 34.4.1):
         * 1. Parse Requested-Service-Unit / CC-Time
         * 2. Find subscriber and balance
         * 3. Check voice_available
         * 4. Determine FUI if low balance
         * 5. Acquire session lock
         * 6. Idempotency recheck inside lock
         * 7. Reserve voice quota
         * 8. Insert reservation (with compensation on failure)
         * 9. Insert session (with compensation on failure)
         * 10. Return CCA-I with CC-Time + optional FUI TERMINATE
         */
        uint32_t requested_seconds = 0;
        uint32_t granted_seconds = OCS_RO_DEFAULT_GRANT_SECONDS;
        uint32_t validity_time = OCS_RO_DEFAULT_VALIDITY_TIME;
        int final_unit = 0;
        int final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
        ocs_db_subscriber_t subscriber;
        ocs_db_balance_t balance;

        /* Parse Requested-Service-Unit / CC-Time */
        CHECK_FCT(fd_msg_search_avp(qry,
                ogs_diam_gy_multiple_services_cc, &avpch1));
        if (avpch1) {
            requested_seconds = ocs_ro_parse_cc_time_from_mscc(
                    avpch1, ogs_diam_gy_requested_service_unit);
        }

        /* Find subscriber */
        if (!imsi[0] ||
            ocs_db_find_subscriber_by_imsi(imsi, &subscriber) != OGS_OK) {
            ogs_warn("[ocs] Ro CCR-I subscriber not found: imsi=%s",
                    imsi[0] ? imsi : "unknown");
            return ocs_ro_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /*
         * Subscriber eligibility: identical policy to Gy CCR-I.
         * Only new-session authorization is gated here; CCR-U/CCR-T of an
         * existing session are not, so an ongoing session can always be
         * settled and released.
         */
        if (!ocs_db_subscriber_is_active(&subscriber)) {
            ogs_warn("[ocs] Ro CCR-I subscriber not active: "
                     "imsi=%s status=%s",
                    imsi, subscriber.status);
            return ocs_ro_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /* Find balance */
        if (ocs_db_find_balance_by_imsi(imsi, &balance) != OGS_OK) {
            ogs_warn("[ocs] Ro CCR-I balance not found: imsi=%s", imsi);
            return ocs_ro_send_error_cca(msg,
                    "DIAMETER_UNABLE_TO_COMPLY",
                    cc_request_type, cc_request_number);
        }

        /* Check voice_available */
        if (balance.voice_available <= 0) {
            ogs_warn("[ocs] Ro CCR-I no voice balance: imsi=%s "
                     "voice_available=%ld",
                    imsi, (long)balance.voice_available);
            ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RO_CCR_INITIAL);
            ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RO_CREDIT_LIMIT_REACHED);
            return ocs_ro_send_error_cca(msg,
                    "DIAMETER_CREDIT_LIMIT_REACHED",
                    cc_request_type, cc_request_number);
        }

        /* Calculate granted_seconds = min(requested, default, available) */
        if (balance.voice_available < (int64_t)granted_seconds) {
            granted_seconds = (uint32_t)balance.voice_available;
        }

        /* Determine FUI: if voice_available < quota_per_grant, partial grant */
        if (balance.voice_available < (int64_t)OCS_RO_DEFAULT_GRANT_SECONDS) {
            final_unit = 1;
            final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
            ogs_info("[ocs] Ro CCR-I imsi=%s low voice balance, "
                     "enabling FUI TERMINATE: voice_available=%ld grant=%u",
                    imsi, (long)balance.voice_available, granted_seconds);
        }

        ogs_info("[ocs] Ro CCR-I imsi=%s session=%s "
                 "requested_seconds=%u granted_seconds=%u "
                 "voice_available=%ld final_unit=%s "
                 "role=%s charge_party=%s imsi_source=%s "
                 "service_context_id=%s "
                 "calling=%s called=%s",
                imsi[0] ? imsi : "unknown",
                sid ? (char *)sid : "unknown",
                requested_seconds, granted_seconds,
                (long)balance.voice_available,
                final_unit ? "true" : "false",
                ocs_ro_role_name(role_of_node),
                charge_party,
                imsi_source[0] ? imsi_source : "-",
                service_context_id[0] ? service_context_id : "-",
                calling_party[0] ? calling_party : "-",
                called_party[0] ? called_party : "-");

        /*
         * CCR-I global critical section.
         * Serializes gap check + reserve + insert across ALL sessions
         * for the same subscriber, preventing transient gap false positives
         * when concurrent CCR-I for different sessions on the same IMSI
         * are in-flight (one reserved but not yet inserted).
         */
        {
            ocs_context_t *ctx = ocs_self();
            ogs_thread_mutex_lock(&ctx->ccri_lock);

            /*
             * Reservation gap guard (I-CRASH1 fail-closed):
             * If voice_reserved > SUM(active session current_reservation),
             * there exists an unattributed reservation from a crashed CCR-I.
             * Do NOT continue — fail-closed to prevent double-reserve.
             *
             * Inside ccri_lock: no concurrent reserve can create transient gaps.
             */
            {
                int64_t active_resv_sum = 0;
                if (ocs_db_sum_active_session_reservations(
                        imsi, &active_resv_sum) == OGS_OK) {
                    if (balance.voice_reserved > active_resv_sum) {
                        ogs_error("[ocs] Ro CCR-I RESERVATION GAP: "
                                  "imsi=%s session=%s "
                                  "balance_reserved=%ld active_sum=%ld "
                                  "difference=%ld — RECONCILIATION_REQUIRED",
                                imsi, sid ? (char *)sid : "unknown",
                                (long)balance.voice_reserved,
                                (long)active_resv_sum,
                                (long)(balance.voice_reserved - active_resv_sum));
                        ogs_thread_mutex_unlock(&ctx->ccri_lock);
                        ocs_metrics_inst_global_inc(
                                OCS_METR_GLOB_CTR_RO_CCR_INITIAL);
                        return ocs_ro_send_error_cca(msg,
                                "DIAMETER_UNABLE_TO_COMPLY",
                                cc_request_type, cc_request_number);
                    }
                }
            }

            /* Re-check idempotency inside lock.
             * If reservation exists: check session state.
             *   - Session exists → normal replay (complete CCR-I)
             *   - Session missing → I-CRASH2 resume (reconstruct session)
             */
            {
                int64_t cached_granted = 0;
                int cached_final_unit = 0;
                int cached_final_unit_action = 0;
                uint32_t cached_validity = 0;

                if (ocs_db_find_ro_reservation(
                        sid ? (char *)sid : "",
                        "INITIAL", (int)cc_request_number,
                        &cached_granted, &cached_final_unit,
                        &cached_final_unit_action,
                        &cached_validity) == OGS_OK) {
                    /* Reservation exists — check if session also exists */
                    ocs_db_session_t existing_sess;
                    if (ocs_db_find_ro_session(sid ? (char *)sid : "",
                            &existing_sess) == OGS_OK) {
                        /* Both exist: normal replay */
                        ogs_info("[ocs] Ro CCR-I imsi=%s session=%s "
                                 "duplicate=true replay=true (inside lock)",
                                imsi,
                                sid ? (char *)sid : "unknown");
                        ogs_thread_mutex_unlock(&ctx->ccri_lock);
                        return ocs_ro_send_cca_initial(
                                msg, sid, (char *)imsi, cc_request_number,
                                (uint32_t)cached_granted, cached_validity,
                                cached_final_unit, cached_final_unit_action);
                    }

                    /* I-CRASH2: reservation exists, session missing.
                     * Resume: only create session from reservation. */
                    ogs_warn("[ocs] Ro CCR-I I-CRASH2 RESUME: "
                             "session=%s imsi=%s — "
                             "reservation exists, session missing",
                            sid ? (char *)sid : "unknown", imsi);
                    {
                        int64_t resv_granted = 0;
                        char resv_imsi[16] = "";
                        if (ocs_db_find_reservation_for_resume(
                                sid ? (char *)sid : "",
                                (int)cc_request_number,
                                &resv_granted, resv_imsi,
                                sizeof(resv_imsi)) != OGS_OK) {
                            ogs_error("[ocs] Ro CCR-I I-CRASH2 resume "
                                      "failed to read reservation: session=%s",
                                    sid ? (char *)sid : "unknown");
                            ogs_thread_mutex_unlock(&ctx->ccri_lock);
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                        if (ocs_db_insert_ro_session(
                                sid ? (char *)sid : "",
                                resv_imsi[0] ? resv_imsi : imsi,
                                "", "", "",
                                cc_request_number,
                                (uint64_t)resv_granted,
                                0, 0,
                                role_of_node, charge_party,
                                imsi_source) != OGS_OK) {
                            ogs_error("[ocs] Ro CCR-I I-CRASH2 resume "
                                      "session insert failed: session=%s",
                                    sid ? (char *)sid : "unknown");
                            ogs_thread_mutex_unlock(&ctx->ccri_lock);
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                    }
                    ogs_info("[ocs] Ro CCR-I I-CRASH2 resume OK: "
                             "session=%s imsi=%s granted=%ld",
                            sid ? (char *)sid : "unknown", imsi,
                            (long)cached_granted);
                    ogs_thread_mutex_unlock(&ctx->ccri_lock);
                    return ocs_ro_send_cca_initial(
                            msg, sid, (char *)imsi, cc_request_number,
                            (uint32_t)cached_granted, cached_validity,
                            cached_final_unit, cached_final_unit_action);
                }
            }

            /* Reserve voice quota using delta-based approach */
            {
                int64_t actual_granted = 0;
                int reserve_rc = ocs_db_reserve_voice_delta(imsi,
                        (int64_t)granted_seconds, &actual_granted);

                /*
                 * Fail closed: a positive grant may only be advertised after
                 * the quota reservation is durably persisted. A database
                 * failure or a conditional update that matched nothing is an
                 * error, not a zero grant.
                 */
                if (reserve_rc != OGS_OK) {
                    ogs_error("[ocs] Ro CCR-I voice reserve error: imsi=%s "
                              "session=%s grant=%u rc=%d actual_granted=%ld "
                              "result_code=DIAMETER_UNABLE_TO_COMPLY",
                            imsi, sid ? (char *)sid : "unknown",
                            granted_seconds, reserve_rc,
                            (long)actual_granted);
                    ogs_thread_mutex_unlock(&ctx->ccri_lock);
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
                if (actual_granted <= 0) {
                    ogs_warn("[ocs] Ro CCR-I voice reserve failed: imsi=%s "
                             "grant=%u actual_granted=%ld",
                            imsi, granted_seconds, (long)actual_granted);
                    ogs_thread_mutex_unlock(&ctx->ccri_lock);
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_CREDIT_LIMIT_REACHED",
                            cc_request_type, cc_request_number);
                }
                granted_seconds = (uint32_t)actual_granted;
                ogs_info("[ocs] Ro CCR-I voice reserved: imsi=%s grant=%u",
                        imsi, granted_seconds);

                /* Insert reservation record */
                {
                    bson_t *res_doc = NULL;
                    bson_error_t error;
                    int resv_insert_ok = 0;
                    char ts[64];
                    time_t now;
                    struct tm tm;
                    time(&now);
                    gmtime_r(&now, &tm);
                    snprintf(ts, sizeof(ts),
                            "%04d-%02d-%02dT%02d:%02d:%02dZ",
                            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                            tm.tm_hour, tm.tm_min, tm.tm_sec);
                    res_doc = BCON_NEW(
                            "session_id", BCON_UTF8(sid ? (char *)sid : ""),
                            "imsi", BCON_UTF8(imsi),
                            "apn", BCON_UTF8(""),
                            "state", BCON_UTF8("active"),
                            "interface_type", BCON_UTF8("ro"),
                            "cc_request_type", BCON_UTF8("INITIAL"),
                            "cc_request_number", BCON_INT32((int)cc_request_number),
                            "rating_group", BCON_INT64(rating_group),
                            "service_identifier", BCON_INT64(service_identifier),
                            "tariff_rule_id", BCON_UTF8("voice_rg3001_si1"),
                            "granted", BCON_INT64((int64_t)granted_seconds),
                            "used", BCON_INT64(0),
                            "result_code", BCON_INT32(2001),
                            "validity_time", BCON_INT32((int32_t)validity_time),
                            "final_unit", BCON_BOOL(final_unit ? true : false),
                            "final_unit_action", BCON_INT32(final_unit_action),
                            "created_at", BCON_UTF8(ts),
                            "updated_at", BCON_UTF8(ts));
                    ogs_thread_mutex_lock(&ctx->db_lock);
                    if (mongoc_collection_insert(
                            (mongoc_collection_t *)ocs_db_get_reservation_coll(),
                            MONGOC_INSERT_NONE, res_doc, NULL, &error)) {
                        resv_insert_ok = 1;
                    } else {
                        if (error.code == 11000) {
                            /* E11000: duplicate — idempotent replay */
                            ogs_info("[ocs] Ro CCR-I reservation E11000: "
                                     "session=%s cc_request_number=%d, "
                                     "replaying existing grant",
                                    sid ? (char *)sid : "unknown",
                                    cc_request_number);
                            /* Rollback balance */
                            ocs_db_swap_voice_reservation(imsi, 0, NULL);
                            ogs_thread_mutex_unlock(&ctx->db_lock);
                            bson_destroy(res_doc);
                            /* Read existing reservation for replay */
                            {
                                int64_t cached_granted = 0;
                                int cached_fui = 0;
                                int cached_fua = 0;
                                uint32_t cached_vt = 0;
                                if (ocs_db_find_ro_reservation(
                                        sid ? (char *)sid : "",
                                        "INITIAL", (int)cc_request_number,
                                        &cached_granted, &cached_fui,
                                        &cached_fua, &cached_vt) == OGS_OK) {
                                    ogs_thread_mutex_unlock(&ctx->ccri_lock);
                                    return ocs_ro_send_cca_initial(
                                            msg, sid, (char *)imsi,
                                            cc_request_number,
                                            (uint32_t)cached_granted,
                                            cached_vt,
                                            cached_fui, cached_fua);
                                }
                            }
                            ogs_thread_mutex_unlock(&ctx->ccri_lock);
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        } else {
                            /* Real DB error: rollback balance */
                            ogs_error("[ocs] Ro CCR-I reservation insert "
                                      "failed: %s, rolling back voice reserve",
                                    error.message);
                            ocs_db_swap_voice_reservation(imsi, 0, NULL);
                            ogs_thread_mutex_unlock(&ctx->db_lock);
                            bson_destroy(res_doc);
                            ogs_thread_mutex_unlock(&ctx->ccri_lock);
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                    }
                    ogs_thread_mutex_unlock(&ctx->db_lock);
                    bson_destroy(res_doc);

                    /* Create session in MongoDB */
                    if (resv_insert_ok) {
                        int sess_rc = ocs_db_insert_ro_session(
                                sid ? (char *)sid : "",
                                imsi[0] ? imsi : "",
                                calling_party, called_party,
                                service_context_id,
                                cc_request_number, granted_seconds,
                                rating_group, service_identifier,
                                role_of_node, charge_party, imsi_source);
                        if (sess_rc != OGS_OK) {
                            /* Session insert failed: compensate */
                            ogs_error("[ocs] Ro CCR-I session insert failed, "
                                      "compensating: imsi=%s session=%s",
                                    imsi, sid ? (char *)sid : "unknown");
                            /* Rollback balance */
                            ocs_db_swap_voice_reservation(imsi, 0, NULL);
                            /* Remove the reservation we just inserted */
                            {
                                bson_t *del_query = BCON_NEW(
                                        "session_id", BCON_UTF8(sid ? (char *)sid : ""),
                                        "interface_type", BCON_UTF8("ro"),
                                        "cc_request_type", BCON_UTF8("INITIAL"),
                                        "cc_request_number", BCON_INT32((int)cc_request_number));
                                bson_error_t del_error;
                                ogs_thread_mutex_lock(&ctx->db_lock);
                                if (!mongoc_collection_delete_one(
                                        (mongoc_collection_t *)ocs_db_get_reservation_coll(),
                                        del_query, NULL, NULL, &del_error)) {
                                    ogs_error("[ocs] Ro CCR-I reservation cleanup "
                                              "failed: %s — VOICE BALANCE/RESERVATION "
                                              "INCONSISTENCY POSSIBLE",
                                            del_error.message);
                                }
                                ogs_thread_mutex_unlock(&ctx->db_lock);
                                bson_destroy(del_query);
                            }
                            ogs_thread_mutex_unlock(&ctx->ccri_lock);
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                    }
                }
            }

            ogs_thread_mutex_unlock(&ctx->ccri_lock);
        }

        ocs_metrics_inst_global_inc(OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE);

        /* Ro metrics */
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RO_CCR_INITIAL);
        ocs_metrics_inst_global_add(OCS_METR_GLOB_CTR_RO_VOICE_SECONDS_GRANTED,
                (int)granted_seconds);
        if (final_unit)
            ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RO_FUI_RETURNED);

        return ocs_ro_send_cca_initial(
                msg, sid, (char *)imsi, cc_request_number,
                granted_seconds, validity_time,
                final_unit, final_unit_action);

    } else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_TERMINATION_REQUEST) {
        /*
         * Ro CCR-T (Phase 34.4.2.2 + 34.4.2.3.2):
         * 1. Parse Used-Service-Unit / CC-Time
         * 2. Fast TERMINATION idempotency check
         * 3. Acquire session lock
         * 4. Lock-inside idempotency recheck
         * 5. Session state gate
         * 6. T1-T5 forward with error checking + compensation
         * 7. On TERM found + session not closed → T5 resume
         * 8. Return CCA-T
         */
        uint32_t used_seconds = 0;
        int is_duplicate = 0;

        /* Parse Used-Service-Unit / CC-Time */
        CHECK_FCT(fd_msg_search_avp(qry,
                ogs_diam_gy_multiple_services_cc, &avpch1));
        if (avpch1) {
            used_seconds = ocs_ro_parse_cc_time_from_mscc(
                    avpch1, ogs_diam_gy_used_service_unit);
        }

        ogs_info("[ocs] Ro CCR-T imsi=%s session=%s "
                 "used_seconds=%u cc_request_number=%d "
                 "role=%s charge_party=%s imsi_source=%s "
                 "service_context_id=%s",
                imsi[0] ? imsi : "unknown",
                sid ? (char *)sid : "unknown",
                used_seconds, cc_request_number,
                ocs_ro_role_name(role_of_node),
                charge_party,
                imsi_source[0] ? imsi_source : "-",
                service_context_id[0] ? service_context_id : "-");

        /* Fast TERMINATION idempotency check (outside lock) */
        if (ocs_db_find_ro_usage_exists(
                sid ? (char *)sid : "", "TERMINATION", cc_request_number)) {
            is_duplicate = 1;
            ogs_warn("[ocs] Ro CCR-T duplicate detected (fast), "
                     "replaying CCA-T session=%s cc_request_number=%d",
                    sid ? (char *)sid : "unknown",
                    cc_request_number);
        }

        if (!is_duplicate) {
            /*
             * Acquire session lock: serialize with concurrent CCR-U/T
             * for the same Session-Id.
             */
            ogs_thread_mutex_t *slock =
                    ocs_session_lock_get(sid ? (char *)sid : "");
            ogs_thread_mutex_lock(slock);

            /* Lock-inside TERMINATION idempotency recheck */
            if (ocs_db_find_ro_usage_exists(
                    sid ? (char *)sid : "", "TERMINATION", cc_request_number)) {
                is_duplicate = 1;
                ogs_warn("[ocs] Ro CCR-T duplicate detected (inside lock), "
                         "replaying CCA-T session=%s cc_request_number=%d",
                        sid ? (char *)sid : "unknown",
                        cc_request_number);
                ogs_thread_mutex_unlock(slock);
            } else {
                /* Session state gate */
                ocs_db_session_t ro_sess;
                if (ocs_db_find_ro_session(sid ? (char *)sid : "",
                        &ro_sess) != OGS_OK) {
                    ogs_error("[ocs] Ro CCR-T session not found: "
                              "session=%s",
                             sid ? (char *)sid : "unknown");
                    ogs_thread_mutex_unlock(slock);
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }

                /*
                 * Case A: state=active, TERM Usage missing
                 *   → normal termination, proceed
                 * Case B: state=closed, TERM Usage exists
                 *   → already handled by fast/lock recheck above
                 * Case C: state=closed, TERM Usage missing
                 *   → interrupted termination, reject
                 */
                if (strcmp(ro_sess.state, "closed") != 0) {
                    /* Case A: active → proceed with termination
                     * T1: debit_voice
                     * T2: release_voice_reservation
                     * T3: close_voice_reservation
                     * T4: insert_ro_usage (TERMINATION)
                     * T5: close_ro_session
                     *
                     * On any T1-T4 failure: reverse-compensate in order.
                     * T5 failure: TERM Usage preserved, session stays open
                     *             (RESUMABLE_TERMINATION).
                     */
                    int64_t remaining = ro_sess.current_reservation
                            - (int64_t)used_seconds;
                    int t1_ok = 0, t2_ok = 0, t3_ok = 0;
                    int compensation_failed = 0;
                    int64_t released_remaining = 0;
                    char op_id[65];
                    int64_t op_old_reservation = 0, op_used = 0;
                    int rc;

                    ro_voice_op_id(imsi, sid ? (char *)sid : "",
                            cc_request_type, cc_request_number, op_id);
                    if (ocs_db_voice_op_begin(imsi, op_id,
                                ro_sess.current_reservation,
                                (int64_t)used_seconds,
                                &op_old_reservation, &op_used) != OGS_OK ||
                        op_used != (int64_t)used_seconds) {
                        ogs_error("[ocs] Ro CCR-T operation begin failed or "
                                  "used mismatch: imsi=%s session=%s op=%s",
                                imsi, sid ? (char *)sid : "unknown", op_id);
                        ogs_thread_mutex_unlock(slock);
                        return ocs_ro_send_error_cca(msg,
                                "DIAMETER_UNABLE_TO_COMPLY",
                                cc_request_type, cc_request_number);
                    }
                    ro_sess.current_reservation = op_old_reservation;
                    remaining = op_old_reservation - op_used;
                    if (remaining < 0) remaining = 0;

                    /* T1: debit voice_used */
                    if (used_seconds > 0 && imsi[0]) {
                        rc = ocs_db_voice_debit_op(imsi, op_id,
                                (int64_t)used_seconds, NULL);
                        if (rc != OGS_OK) {
                            ogs_error("[ocs] Ro CCR-T T1 failed: "
                                      "imsi=%s used=%u",
                                    imsi, used_seconds);
                            /* No forward steps done, no compensation needed */
                            ogs_thread_mutex_unlock(slock);
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                        t1_ok = 1;
                        ocs_db_test_point("after-voice-debit");
                        ogs_info("[ocs] Ro CCR-T voice debited: "
                                 "imsi=%s used=%u",
                                imsi, used_seconds);
                    }

                    /* T2: release remaining reservation */
                    if (imsi[0] && remaining > 0) {
                        rc = ocs_db_voice_release_op(imsi, op_id, remaining);
                        if (rc != OGS_OK) {
                            ogs_error("[ocs] Ro CCR-T T2 failed: "
                                      "imsi=%s remaining=%ld",
                                    imsi, (long)remaining);
                            /* Compensation: reverse T1 */
                            if (t1_ok) {
                                if (ocs_db_rollback_voice_debit_ct(
                                        imsi, (int64_t)used_seconds)
                                        != OGS_OK) {
                                    compensation_failed = 1;
                                }
                            }
                            ogs_thread_mutex_unlock(slock);
                            if (compensation_failed) {
                                ogs_error("[ocs] RO_CCRT_COMPENSATION_INCOMPLETE"
                                          " session=%s cc_request_number=%d"
                                          " failed_stage=T2"
                                          " rollback_failed_stage=T1",
                                        sid ? (char *)sid : "unknown",
                                        cc_request_number);
                            }
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                        t2_ok = 1;
                        released_remaining = remaining;
                        ocs_db_test_point("after-voice-release");
                        ogs_info("[ocs] Ro CCR-T released reservation: "
                                 "imsi=%s remaining=%ld",
                                imsi, (long)remaining);
                    }

                    /* T3: close voice reservation record */
                    rc = ocs_db_close_voice_reservation(
                            sid ? (char *)sid : "");
                    if (rc != OGS_OK) {
                        ogs_error("[ocs] Ro CCR-T T3 failed: session=%s",
                                sid ? (char *)sid : "unknown");
                        /* Compensation: reverse T2, T1 */
                        if (t2_ok) {
                            if (ocs_db_rollback_voice_release(
                                    imsi, released_remaining) != OGS_OK)
                                compensation_failed = 1;
                        }
                        if (t1_ok && !compensation_failed) {
                            if (ocs_db_rollback_voice_debit_ct(
                                    imsi, (int64_t)used_seconds) != OGS_OK)
                                compensation_failed = 1;
                        }
                        ogs_thread_mutex_unlock(slock);
                        if (compensation_failed) {
                            ogs_error("[ocs] RO_CCRT_COMPENSATION_INCOMPLETE"
                                      " session=%s cc_request_number=%d"
                                      " failed_stage=T3"
                                      " rollback_failed_stage=%s",
                                    sid ? (char *)sid : "unknown",
                                    cc_request_number,
                                    t2_ok ? "T2" : "T1");
                        }
                        return ocs_ro_send_error_cca(msg,
                                "DIAMETER_UNABLE_TO_COMPLY",
                                cc_request_type, cc_request_number);
                    }
                    t3_ok = 1;

                    /* T4: write TERMINATION usage record */
                    {
                        int usage_rc = ocs_db_insert_ro_usage(
                                sid ? (char *)sid : "",
                                imsi[0] ? imsi : "",
                                calling_party, called_party,
                                service_context_id,
                                cc_request_type, cc_request_number,
                                used_seconds, 0,
                                (uint64_t)(ro_sess.current_reservation > 0 ?
                                    ro_sess.current_reservation : 0),
                                (uint64_t)(remaining > 0 ?
                                    remaining : 0),
                                (used_seconds > 0 && t1_ok) ? 1 : 0,
                                "voice_time",
                                rating_group, service_identifier,
                                role_of_node, charge_party, imsi_source);

                        if (usage_rc == OCS_DB_INSERT_DUPLICATE) {
                            /* E11000: re-read to confirm same request.
                             * If same → treat as existing termination evidence.
                             * If session still active → T5 resume. */
                            ogs_info("[ocs] Ro CCR-T usage duplicate: "
                                     "session=%s cc_request_number=%d",
                                    sid ? (char *)sid : "unknown",
                                    cc_request_number);
                        } else if (usage_rc != OCS_DB_INSERT_OK) {
                            ogs_error("[ocs] Ro CCR-T T4 failed: "
                                      "session=%s cc_request_number=%d",
                                    sid ? (char *)sid : "unknown",
                                    cc_request_number);
                            /* Compensation: reopen reservation, restore
                             * released remaining, reverse debit.
                             * Do NOT close session (T5 not reached). */
                            if (t3_ok) {
                                if (ocs_db_reopen_voice_reservation(
                                        sid ? (char *)sid : "") != OGS_OK)
                                    compensation_failed = 1;
                            }
                            if (t2_ok && !compensation_failed) {
                                if (ocs_db_rollback_voice_release(
                                        imsi, released_remaining) != OGS_OK)
                                    compensation_failed = 1;
                            }
                            if (t1_ok && !compensation_failed) {
                                if (ocs_db_rollback_voice_debit_ct(
                                        imsi, (int64_t)used_seconds) != OGS_OK)
                                    compensation_failed = 1;
                            }
                            ogs_thread_mutex_unlock(slock);
                            if (compensation_failed) {
                                ogs_error("[ocs] RO_CCRT_COMPENSATION_INCOMPLETE"
                                          " session=%s cc_request_number=%d"
                                          " failed_stage=T4"
                                          " rollback_failed_stage=%s",
                                        sid ? (char *)sid : "unknown",
                                        cc_request_number,
                                        t3_ok ? "T3" : t2_ok ? "T2" : "T1");
                            }
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                    }

                    ocs_db_test_point("after-voice-usage");

                    /* T4 is durable: the financial operation is complete and
                     * its markers can move to the lossless archive. A T5
                     * failure is recovered from the Usage row, not markers. */
                    if (ocs_db_ro_voice_retire_op(imsi, op_id) != OGS_OK)
                        ogs_warn("[ocs] Ro CCR-T marker retirement failed "
                                 "imsi=%s op=%s", imsi, op_id);

                    /* T5: close session */
                    rc = ocs_db_close_ro_session(
                            sid ? (char *)sid : "", used_seconds);
                    if (rc != OGS_OK) {
                        ogs_error("[ocs] Ro CCR-T T5 failed: "
                                  "session=%s used=%u — "
                                  "RESUMABLE_TERMINATION (TERM Usage preserved)",
                                sid ? (char *)sid : "unknown",
                                used_seconds);
                        /* T5 failure: do NOT rollback T1-T4.
                         * TERM Usage is durable evidence.
                         * Session stays open for resume on next retry. */
                        ogs_thread_mutex_unlock(slock);
                        return ocs_ro_send_error_cca(msg,
                                "DIAMETER_UNABLE_TO_COMPLY",
                                cc_request_type, cc_request_number);
                    }

                    ogs_thread_mutex_unlock(slock);

                    ocs_metrics_inst_global_dec(
                            OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE);

                    /* Ro metrics */
                    ocs_metrics_inst_global_inc(
                            OCS_METR_GLOB_CTR_RO_CCR_TERMINATE);
                    if (used_seconds > 0)
                        ocs_metrics_inst_global_add(
                                OCS_METR_GLOB_CTR_RO_VOICE_SECONDS_USED,
                                (int)used_seconds);

                } else {
                    /* Case C: state=closed, TERM Usage missing
                     * Interrupted termination candidate — reject */
                    ogs_warn("[ocs] Ro CCR-T interrupted termination: "
                             "session=%s state=closed, no TERM usage "
                             "cc_request_number=%d",
                            sid ? (char *)sid : "unknown",
                            cc_request_number);
                    ogs_thread_mutex_unlock(slock);
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
            }
        } else {
            /* is_duplicate: TERM Usage found.
             * Check session state:
             *   - state=closed → normal replay
             *   - state!=closed → T5 RESUME (close session only)
             */
            ocs_db_session_t ro_sess_dup;

            if (ocs_db_find_ro_session(sid ? (char *)sid : "",
                    &ro_sess_dup) == OGS_OK &&
                strcmp(ro_sess_dup.state, "closed") != 0) {
                /* T5 RESUME: TERM exists but session not closed */
                ogs_info("[ocs] Ro CCR-T T5 RESUME: session=%s "
                         "state=%s cc_request_number=%d",
                        sid ? (char *)sid : "unknown",
                        ro_sess_dup.state, cc_request_number);

                if (ocs_db_close_ro_session(
                        sid ? (char *)sid : "",
                        ro_sess_dup.used_seconds) != OGS_OK) {
                    ogs_error("[ocs] Ro CCR-T T5 RESUME FAILED: session=%s",
                            sid ? (char *)sid : "unknown");
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }

                ocs_metrics_inst_global_dec(
                        OCS_METR_GLOB_GAUGE_SESSIONS_ACTIVE);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_RO_CCR_TERMINATE);
            }
            /* else: state=closed → normal replay, fall through to CCA */
        }

        /*
         * A TERMINATION Usage row proves T1-T4 completed. If the daemon died
         * before T5, the session is still active; finish the terminal close so
         * a retry does not leave an active session without its reservation.
         */
        if (is_duplicate) {
            char dup_op_id[65];
            int64_t stored_used = 0, stored_granted = 0;
            int found = 0;

            ro_voice_op_id(imsi, sid ? (char *)sid : "",
                    cc_request_type, cc_request_number, dup_op_id);
            if (ocs_db_ro_usage_units(sid ? (char *)sid : "",
                        "TERMINATION", cc_request_number, &stored_used,
                        &stored_granted, &found) != OGS_OK || !found) {
                ogs_error("[ocs] Ro CCR-T replay evidence unreadable: "
                          "session=%s cc_request_number=%d",
                        sid ? (char *)sid : "unknown", cc_request_number);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            if (stored_used != (int64_t)used_seconds) {
                ogs_error("[ocs] Ro CCR-T replay payload conflict: "
                          "session=%s cc_request_number=%d stored_used=%ld "
                          "request_used=%u",
                        sid ? (char *)sid : "unknown", cc_request_number,
                        (long)stored_used, used_seconds);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            if (ocs_db_ro_voice_retire_op(imsi, dup_op_id) != OGS_OK)
                ogs_warn("[ocs] Ro CCR-T replay marker retirement failed "
                         "imsi=%s op=%s", imsi, dup_op_id);
            (void)ocs_db_close_voice_reservation(sid ? (char *)sid : "");
            (void)ocs_db_close_ro_session(sid ? (char *)sid : "", 0);
        }

        return ocs_ro_send_cca_terminate(
                msg, sid, (char *)imsi, cc_request_number);

    } else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST) {
        /*
         * Ro CCR-U (Phase 34.4.2.1):
         * 1. Parse Used-Service-Unit / CC-Time
         * 2. Fast idempotency check
         * 3. Acquire session lock
         * 4. Lock-inside idempotency recheck
         * 5. Session state gate (must be active)
         * 6. Debit voice_used + atomic swap reservation
         * 7. Write usage record
         * 8. Determine FUI if low balance
         * 9. Return CCA-U with CC-Time + optional FUI TERMINATE
         */
        uint32_t used_seconds_update = 0;
        uint32_t granted_seconds = OCS_RO_DEFAULT_GRANT_SECONDS;
        uint32_t validity_time = OCS_RO_DEFAULT_VALIDITY_TIME;
        int final_unit = 0;
        int final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
        int is_duplicate = 0;

        /* Parse Used-Service-Unit / CC-Time from MSCC */
        CHECK_FCT(fd_msg_search_avp(qry,
                ogs_diam_gy_multiple_services_cc, &avpch1));
        if (avpch1) {
            used_seconds_update = ocs_ro_parse_cc_time_from_mscc(
                    avpch1, ogs_diam_gy_used_service_unit);
        }

        ogs_info("[ocs] Ro CCR-U imsi=%s session=%s "
                 "cc_request_number=%d used_seconds=%u",
                imsi[0] ? imsi : "unknown",
                sid ? (char *)sid : "unknown",
                cc_request_number, used_seconds_update);

        /* Fast idempotency check (outside lock) */
        if (ocs_db_find_ro_usage_exists(
                sid ? (char *)sid : "", "UPDATE", cc_request_number)) {
            is_duplicate = 1;
            ogs_warn("[ocs] Ro CCR-U duplicate detected (fast), "
                     "replaying CCA-U session=%s cc_request_number=%d",
                    sid ? (char *)sid : "unknown",
                    cc_request_number);
        }

        if (!is_duplicate) {
            /*
             * Acquire session lock: serialize with concurrent CCR-U/T
             * for the same Session-Id.
             */
            ogs_thread_mutex_t *slock =
                    ocs_session_lock_get(sid ? (char *)sid : "");
            ocs_context_t *ctx_u = ocs_self();
            ogs_thread_mutex_lock(slock);

            /* Lock-inside idempotency recheck */
            if (ocs_db_find_ro_usage_exists(
                    sid ? (char *)sid : "", "UPDATE", cc_request_number)) {
                is_duplicate = 1;
                ogs_warn("[ocs] Ro CCR-U duplicate detected (inside lock), "
                         "replaying CCA-U session=%s cc_request_number=%d",
                        sid ? (char *)sid : "unknown",
                        cc_request_number);
                ogs_thread_mutex_unlock(slock);
            } else {
                /* Session state gate: must be active */
                ocs_db_session_t ro_sess;
                if (ocs_db_find_ro_session(sid ? (char *)sid : "",
                        &ro_sess) != OGS_OK ||
                    strcmp(ro_sess.state, "active") != 0) {
                    ogs_warn("[ocs] Ro CCR-U session not active: "
                             "session=%s state=%s",
                            sid ? (char *)sid : "unknown",
                            ro_sess.state);
                    ogs_thread_mutex_unlock(slock);
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }

                /*
                 * Snapshot: save pre-request state for precise compensation.
                 * All values are captured BEFORE any mutation.
                 */
                {
                    int64_t old_current_reservation = ro_sess.current_reservation;
                    int64_t old_granted_seconds = (int64_t)ro_sess.granted_seconds;
                    int64_t old_remaining = old_current_reservation
                            - (int64_t)used_seconds_update;
                    int64_t actual_granted = 0;
                    int64_t reservation_delta = 0;
                    int rc;
                    int s1_ok = 0, s2_ok = 0, s3_ok = 0, s4_ok = 0;
                    int compensation_failed = 0;
                    char op_id[65];
                    int64_t op_old_reservation = 0, op_used = 0;
                    int64_t op_used_after = 0;
                    int debit_done = 0;

                    ro_voice_op_id(imsi, sid ? (char *)sid : "",
                            cc_request_type, cc_request_number, op_id);
                    if (ocs_db_voice_op_begin(imsi, op_id,
                                old_current_reservation,
                                (int64_t)used_seconds_update,
                                &op_old_reservation, &op_used) != OGS_OK ||
                        op_used != (int64_t)used_seconds_update) {
                        ogs_error("[ocs] Ro CCR-U operation begin failed or "
                                  "used mismatch: imsi=%s session=%s op=%s",
                                imsi, sid ? (char *)sid : "unknown", op_id);
                        ogs_thread_mutex_unlock(slock);
                        return ocs_ro_send_error_cca(msg,
                                "DIAMETER_UNABLE_TO_COMPLY",
                                cc_request_type, cc_request_number);
                    }
                    old_current_reservation = op_old_reservation;
                    old_remaining = op_old_reservation - op_used;
                    if (old_remaining < 0) old_remaining = 0;
                    debit_done = ocs_db_voice_op_debit_done(imsi, op_id);

                    /*
                     * S1: update session used_seconds
                     */
                    if (!debit_done && used_seconds_update > 0) {
                        rc = ocs_db_update_ro_session_used(
                                sid ? (char *)sid : "",
                                used_seconds_update);
                        if (rc != OGS_OK) {
                            ogs_error("[ocs] Ro CCR-U S1 failed: "
                                      "session=%s used=%u",
                                    sid ? (char *)sid : "unknown",
                                    used_seconds_update);
                            ogs_thread_mutex_unlock(slock);
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                        s1_ok = 1;
                    }

                    /*
                     * S2: debit voice_used
                     */
                    if (used_seconds_update > 0 && imsi[0]) {
                        rc = ocs_db_voice_debit_op(imsi, op_id,
                                (int64_t)used_seconds_update,
                                &op_used_after);
                        if (rc != OGS_OK) {
                            ogs_error("[ocs] Ro CCR-U S2 failed: "
                                      "imsi=%s used=%u",
                                    imsi, used_seconds_update);
                            /* Compensation: reverse S1 */
                            if (s1_ok) {
                                if (ocs_db_rollback_ro_session_used(
                                        sid ? (char *)sid : "",
                                        used_seconds_update) != OGS_OK) {
                                    ogs_error("[ocs] RO_CCRU_COMPENSATION_INCOMPLETE"
                                              " session=%s cc_request_number=%d"
                                              " failed_stage=S2"
                                              " rollback_failed_stage=S1",
                                            sid ? (char *)sid : "unknown",
                                            cc_request_number);
                                    compensation_failed = 1;
                                }
                            }
                            ogs_thread_mutex_unlock(slock);
                            if (compensation_failed) {
                                return ocs_ro_send_error_cca(msg,
                                        "DIAMETER_UNABLE_TO_COMPLY",
                                        cc_request_type, cc_request_number);
                            }
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                        s2_ok = 1;
                        ocs_db_test_point("after-voice-debit");
                    }

                    /*
                     * Acquire ccri_lock around S3+S4 to prevent CCR-I
                     * gap check from observing the mid-flight state where
                     * balance.voice_reserved is updated but
                     * session.current_reservation is not yet updated.
                     * Lock ordering: slock → ccri_lock → db_lock
                     */
                    ogs_thread_mutex_lock(&ctx_u->ccri_lock);

                    /*
                     * S3: swap reservation (atomic read+calc+update)
                     */
                    if (imsi[0]) {
                        rc = ocs_db_voice_swap_op(imsi, op_id,
                                old_remaining,
                                (int64_t)granted_seconds, &actual_granted);
                        if (rc != OGS_OK) {
                            ogs_error("[ocs] Ro CCR-U S3 failed: "
                                      "imsi=%s old_remaining=%ld new_grant=%u",
                                    imsi, (long)old_remaining,
                                    granted_seconds);
                            /* Compensation: reverse S2, S1 */
                            if (s2_ok) {
                                if (ocs_db_rollback_voice_debit(imsi,
                                        (int64_t)used_seconds_update)
                                        != OGS_OK) {
                                    compensation_failed = 1;
                                }
                            }
                            if (s1_ok && !compensation_failed) {
                                if (ocs_db_rollback_ro_session_used(
                                        sid ? (char *)sid : "",
                                        used_seconds_update) != OGS_OK) {
                                    compensation_failed = 1;
                                }
                            }
                            ogs_thread_mutex_unlock(&ctx_u->ccri_lock);
                            ogs_thread_mutex_unlock(slock);
                            if (compensation_failed) {
                                ogs_error("[ocs] RO_CCRU_COMPENSATION_INCOMPLETE"
                                          " session=%s cc_request_number=%d"
                                          " failed_stage=S3"
                                          " rollback_failed_stage=%s",
                                        sid ? (char *)sid : "unknown",
                                        cc_request_number,
                                        s2_ok ? "S2" : "S1");
                            }
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                        s3_ok = 1;
                        /* reservation_delta = actual_grant - old_remaining
                         * This is what was added to voice_reserved */
                        reservation_delta = actual_granted - old_remaining;
                        granted_seconds = (uint32_t)actual_granted;
                        ocs_db_test_point("after-voice-swap");
                    }

                    /*
                     * S4: persist current_reservation to session
                     */
                    if (imsi[0]) {
                        rc = ocs_db_update_ro_session_granted(
                                sid ? (char *)sid : "",
                                actual_granted);
                        if (rc != OGS_OK) {
                            ogs_error("[ocs] Ro CCR-U S4 failed: "
                                      "session=%s granted=%ld",
                                    sid ? (char *)sid : "unknown",
                                    (long)actual_granted);
                            /* Compensation: reverse S3, S2, S1 */
                            if (s3_ok) {
                                if (ocs_db_rollback_voice_reservation_delta_imsi(
                                        imsi, reservation_delta) != OGS_OK)
                                    compensation_failed = 1;
                            }
                            if (s2_ok && !compensation_failed) {
                                if (ocs_db_rollback_voice_debit(imsi,
                                        (int64_t)used_seconds_update)
                                        != OGS_OK)
                                    compensation_failed = 1;
                            }
                            if (s1_ok && !compensation_failed) {
                                if (ocs_db_rollback_ro_session_used(
                                        sid ? (char *)sid : "",
                                        used_seconds_update) != OGS_OK)
                                    compensation_failed = 1;
                            }
                            ogs_thread_mutex_unlock(&ctx_u->ccri_lock);
                            ogs_thread_mutex_unlock(slock);
                            if (compensation_failed) {
                                ogs_error("[ocs] RO_CCRU_COMPENSATION_INCOMPLETE"
                                          " session=%s cc_request_number=%d"
                                          " failed_stage=S4"
                                          " rollback_failed_stage=%s",
                                        sid ? (char *)sid : "unknown",
                                        cc_request_number,
                                        s3_ok ? "S3" : s2_ok ? "S2" : "S1");
                            }
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                        s4_ok = 1;
                    }

                    /* Release ccri_lock: S3+S4 atomicity complete.
                     * S5 (usage record) proceeds under slock only. */
                    ogs_thread_mutex_unlock(&ctx_u->ccri_lock);

                    /*
                     * S5: write usage record
                     */
                    {
                        int usage_rc = ocs_db_insert_ro_usage(
                                sid ? (char *)sid : "",
                                imsi[0] ? imsi : "",
                                calling_party, called_party,
                                service_context_id,
                                cc_request_type, cc_request_number,
                                used_seconds_update,
                                (uint64_t)granted_seconds,
                                (uint64_t)(old_current_reservation > 0 ?
                                    old_current_reservation : 0),
                                0,
                                (used_seconds_update > 0 && s2_ok) ? 1 : 0,
                                "voice_time",
                                rating_group, service_identifier,
                                role_of_node, charge_party, imsi_source);

                        if (usage_rc == OCS_DB_INSERT_DUPLICATE) {
                            /* E11000: idempotent — same request already recorded.
                             * This is NOT a failure; treat as success replay. */
                            ogs_info("[ocs] Ro CCR-U usage duplicate: "
                                     "session=%s cc_request_number=%d, "
                                     "treating as idempotent",
                                    sid ? (char *)sid : "unknown",
                                    cc_request_number);
                        } else if (usage_rc != OCS_DB_INSERT_OK) {
                            ogs_error("[ocs] Ro CCR-U S5 failed: "
                                      "session=%s cc_request_number=%d",
                                    sid ? (char *)sid : "unknown",
                                    cc_request_number);
                            /*
                             * Full compensation: reverse S4→S3→S2→S1.
                             * Restore to pre-request snapshot.
                             */
                            if (s4_ok) {
                                if (ocs_db_restore_ro_session_granted(
                                        sid ? (char *)sid : "",
                                        old_granted_seconds) != OGS_OK)
                                    compensation_failed = 1;
                            }
                            if (s3_ok && !compensation_failed) {
                                if (ocs_db_rollback_voice_reservation_delta_imsi(
                                        imsi, reservation_delta) != OGS_OK)
                                    compensation_failed = 1;
                            }
                            if (s2_ok && !compensation_failed) {
                                if (ocs_db_rollback_voice_debit(imsi,
                                        (int64_t)used_seconds_update)
                                        != OGS_OK)
                                    compensation_failed = 1;
                            }
                            if (s1_ok && !compensation_failed) {
                                if (ocs_db_rollback_ro_session_used(
                                        sid ? (char *)sid : "",
                                        used_seconds_update) != OGS_OK)
                                    compensation_failed = 1;
                            }
                            ogs_thread_mutex_unlock(slock);
                            if (compensation_failed) {
                                ogs_error("[ocs] RO_CCRU_COMPENSATION_INCOMPLETE"
                                          " session=%s cc_request_number=%d"
                                          " failed_stage=S5"
                                          " rollback_failed_stage=%s",
                                        sid ? (char *)sid : "unknown",
                                        cc_request_number,
                                        s4_ok ? "S4" : s3_ok ? "S3" :
                                        s2_ok ? "S2" : "S1");
                            }
                            return ocs_ro_send_error_cca(msg,
                                    "DIAMETER_UNABLE_TO_COMPLY",
                                    cc_request_type, cc_request_number);
                        }
                    }

                    ocs_db_test_point("after-voice-usage");

                    /* S5 is durable: the operation is complete. Move the hot
                     * markers to the lossless archive before releasing the
                     * session lock. */
                    if (ocs_db_ro_voice_retire_op(imsi, op_id) != OGS_OK)
                        ogs_warn("[ocs] Ro CCR-U marker retirement failed "
                                 "imsi=%s op=%s", imsi, op_id);

                    ogs_thread_mutex_unlock(slock);
                }
            }
        }

        /*
         * Idempotent replay: the Usage row is the authoritative completed
         * evidence. Validate that the retransmission carries the same used
         * seconds, replay the original grant instead of advertising a fresh
         * default quota, and finish any marker retirement left by a crash.
         */
        if (is_duplicate) {
            char dup_op_id[65];
            int64_t stored_used = 0, stored_granted = 0;
            int found = 0;

            ro_voice_op_id(imsi, sid ? (char *)sid : "",
                    cc_request_type, cc_request_number, dup_op_id);
            if (ocs_db_ro_usage_units(sid ? (char *)sid : "", "UPDATE",
                        cc_request_number, &stored_used, &stored_granted,
                        &found) != OGS_OK || !found) {
                ogs_error("[ocs] Ro CCR-U replay evidence unreadable: "
                          "session=%s cc_request_number=%d",
                        sid ? (char *)sid : "unknown", cc_request_number);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            if (stored_used != (int64_t)used_seconds_update) {
                ogs_error("[ocs] Ro CCR-U replay payload conflict: "
                          "session=%s cc_request_number=%d stored_used=%ld "
                          "request_used=%u",
                        sid ? (char *)sid : "unknown", cc_request_number,
                        (long)stored_used, used_seconds_update);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }
            if (stored_granted < 0)
                stored_granted = 0;
            if (stored_granted > UINT32_MAX)
                stored_granted = UINT32_MAX;
            /*
             * Replay the original grant only while it is still the session's
             * current reservation. A closed session, or an older UPDATE
             * superseded by a newer one, must not advertise stale usable
             * CC-Time; answer grant 0 and let the FUI block terminate.
             */
            {
                ocs_db_session_t dup_sess;
                int replay_grant_ok = 0;

                if (ocs_db_find_ro_session(sid ? (char *)sid : "",
                            &dup_sess) == OGS_OK &&
                    strcmp(dup_sess.state, "active") == 0 &&
                    (int64_t)dup_sess.current_reservation == stored_granted)
                    replay_grant_ok = 1;
                granted_seconds = replay_grant_ok ?
                        (uint32_t)stored_granted : 0;
            }
            if (ocs_db_ro_voice_retire_op(imsi, dup_op_id) != OGS_OK)
                ogs_warn("[ocs] Ro CCR-U replay marker retirement failed "
                         "imsi=%s op=%s", imsi, dup_op_id);
        }

        /* Determine FUI: if granted < quota_per_grant, low balance */
        if (granted_seconds < OCS_RO_DEFAULT_GRANT_SECONDS) {
            final_unit = 1;
            final_unit_action = OGS_DIAM_GY_FINAL_UNIT_ACTION_TERMINATE;
            ogs_info("[ocs] Ro CCR-U imsi=%s low voice balance, "
                     "enabling FUI TERMINATE: granted_seconds=%u",
                    imsi[0] ? imsi : "unknown", granted_seconds);
        }

        /* Build and send CCA-U */
        {
            struct msg *ans = NULL;
            struct avp *avp = NULL;
            union avp_value val;

            CHECK_FCT(fd_msg_new_answer_from_req(
                    fd_g_config->cnf_dict, msg, 0));
            ans = *msg;

            /* Strip duplicate Origin-Host/Origin-Realm */
            ocs_ro_strip_duplicate_origin(ans);

            /* Auth-Application-Id = 4 */
            CHECK_FCT(fd_msg_avp_new(
                    ogs_diam_auth_application_id, 0, &avp));
            val.u32 = OGS_DIAM_GY_APPLICATION_ID;
            CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

            /* CC-Request-Type = UPDATE_REQUEST (2) */
            CHECK_FCT(fd_msg_avp_new(
                    ogs_diam_gy_cc_request_type, 0, &avp));
            val.u32 = OGS_DIAM_GY_CC_REQUEST_TYPE_UPDATE_REQUEST;
            CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

            /* CC-Request-Number */
            CHECK_FCT(fd_msg_avp_new(
                    ogs_diam_gy_cc_request_number, 0, &avp));
            val.u32 = cc_request_number;
            CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

            /* Multiple-Services-Credit-Control */
            CHECK_FCT(fd_msg_avp_new(
                    ogs_diam_gy_multiple_services_cc, 0, &avp));

            /* Granted-Service-Unit / CC-Time */
            {
                struct avp *gsu = NULL;
                struct avp *ct = NULL;
                CHECK_FCT(fd_msg_avp_new(
                        Granted_Service_Unit, 0, &gsu));
                CHECK_FCT(fd_msg_avp_new(
                        ogs_diam_gy_cc_time, 0, &ct));
                val.u32 = granted_seconds;
                CHECK_FCT(fd_msg_avp_setvalue(ct, &val));
                CHECK_FCT(fd_msg_avp_add(gsu, MSG_BRW_LAST_CHILD, ct));
                CHECK_FCT(fd_msg_avp_add(avp, MSG_BRW_LAST_CHILD, gsu));
            }

            /* Final-Unit-Indication inside MSCC (if applicable) */
            if (final_unit) {
                CHECK_FCT(ocs_ro_add_final_unit_indication(
                        avp, (int32_t)final_unit_action));
            }

            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

            /* Validity-Time */
            CHECK_FCT(fd_msg_avp_new(Validity_Time, 0, &avp));
            val.u32 = validity_time;
            CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

            /* Result-Code = DIAMETER_SUCCESS (2001) */
            CHECK_FCT(fd_msg_rescode_set(ans,
                    (char *)"DIAMETER_SUCCESS", NULL, NULL, 1));

            ogs_info("[ocs] Ro CCA-U imsi=%s session=%s "
                     "granted_seconds=%u validity=%u "
                     "used_seconds=%u "
                     "role=%s charge_party=%s imsi_source=%s "
                     "final_unit=%s final_unit_action=%s result_code=2001",
                    imsi[0] ? imsi : "unknown",
                    sid ? (char *)sid : "unknown",
                    granted_seconds, validity_time,
                    used_seconds_update,
                    ocs_ro_role_name(role_of_node),
                    charge_party,
                    imsi_source[0] ? imsi_source : "-",
                    final_unit ? "true" : "false",
                    final_unit ? "TERMINATE" : "-");

            /* Ro metrics (a replay did not grant or consume new quota) */
            if (!is_duplicate) {
                ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RO_CCR_UPDATE);
                ocs_metrics_inst_global_add(
                        OCS_METR_GLOB_CTR_RO_VOICE_SECONDS_GRANTED,
                        (int)granted_seconds);
                if (used_seconds_update > 0)
                    ocs_metrics_inst_global_add(
                            OCS_METR_GLOB_CTR_RO_VOICE_SECONDS_USED,
                            (int)used_seconds_update);
                if (final_unit)
                    ocs_metrics_inst_global_inc(
                            OCS_METR_GLOB_CTR_RO_FUI_RETURNED);
            }

            CHECK_FCT(fd_msg_send(msg, NULL, NULL));
        }
        return 0;

    } else if (cc_request_type ==
            OGS_DIAM_GY_CC_REQUEST_TYPE_EVENT_REQUEST) {
        /*
         * Ro CCR-E (SMS event charging):
         * 1. Match tariff rule by rating_group + service_identifier
         * 2. Fast idempotency check on the usage record (legacy data)
         * 3. Session lock for in-process ordering
         * 4. Operation ledger: claim → debit exactly once → usage → complete
         * 5. Usage failure → marker-bound compensation of this debit only
         */
        ocs_db_subscriber_t subscriber;
        ocs_db_tariff_rule_t rule;
        ogs_thread_mutex_t *slock =
                ocs_session_lock_get(sid ? (char *)sid : "");

        ogs_info("[ocs] Ro CCR-E imsi=%s session=%s "
                 "cc_request_number=%d rating_group=%d service_identifier=%d "
                 "role=%s charge_party=%s imsi_source=%s",
                imsi[0] ? imsi : "unknown",
                sid ? (char *)sid : "unknown",
                cc_request_number, rating_group, service_identifier,
                ocs_ro_role_name(role_of_node),
                charge_party,
                imsi_source[0] ? imsi_source : "-");

        /* Count valid SMS CCR-E received */
        ocs_metrics_inst_global_inc(OCS_METR_GLOB_CTR_RO_SMS_CCR_EVENT);

        /*
         * Charging operation ledger.
         *
         * Identity = (imsi, Session-Id, CC-Request-Type, CC-Request-Number).
         * The ledger is consulted before subscriber status, tariff and quota,
         * so an event that was already charged is replayed as success instead
         * of being re-charged or rejected because the subscriber or plan has
         * changed since.
         */
        ogs_thread_mutex_lock(slock);
        {
            ocs_sms_op_t op;
            ocs_sms_op_begin_t how = OCS_SMS_OP_BEGIN_ERROR;
            int rc;

            memset(&op, 0, sizeof(op));
            ogs_cpystrn(op.imsi, imsi[0] ? imsi : "", sizeof(op.imsi));
            ogs_cpystrn(op.session_id, sid ? (char *)sid : "",
                    sizeof(op.session_id));
            op.cc_request_type = (int)cc_request_type;
            op.cc_request_number = (int)cc_request_number;
            op.count = 1;
            op.rating_group = (int)rating_group;
            op.service_identifier = (int)service_identifier;

            if (ocs_sms_op_begin(&op, &how) != OGS_OK) {
                ogs_thread_mutex_unlock(slock);
                ogs_error("[ocs] Ro CCR-E ledger begin failed: imsi=%s "
                          "session=%s cc_request_number=%d "
                          "result_code=DIAMETER_UNABLE_TO_COMPLY",
                        imsi, sid ? (char *)sid : "unknown",
                        cc_request_number);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            if (how == OCS_SMS_OP_BEGIN_CHARGED) {
                ogs_thread_mutex_unlock(slock);
                ogs_info("[ocs] Ro CCR-E operation already charged: "
                         "op=%s imsi=%s session=%s cc_request_number=%d "
                         "result_code=2001",
                        op.id, imsi, sid ? (char *)sid : "unknown",
                        cc_request_number);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_RO_SMS_IDEMPOTENT_REPLAY);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_SUCCESS",
                        cc_request_type, cc_request_number);
            }

            if (how == OCS_SMS_OP_BEGIN_BLOCKED) {
                ogs_thread_mutex_unlock(slock);
                ogs_error("[ocs] Ro CCR-E operation needs review, refusing: "
                          "op=%s imsi=%s state=%s "
                          "result_code=DIAMETER_UNABLE_TO_COMPLY",
                        op.id, imsi, ocs_sms_op_state_name(op.state));
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            /* New authorization: subscriber eligibility. */
            if (!imsi[0] ||
                ocs_db_find_subscriber_by_imsi(imsi, &subscriber) != OGS_OK) {
                ogs_warn("[ocs] Ro CCR-E subscriber not found: imsi=%s",
                        imsi[0] ? imsi : "unknown");
                (void)ocs_sms_op_reject(&op, "subscriber_not_found");
                ogs_thread_mutex_unlock(slock);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            if (!ocs_db_subscriber_is_active(&subscriber)) {
                ogs_warn("[ocs] Ro CCR-E subscriber not active: "
                         "imsi=%s status=%s", imsi, subscriber.status);
                (void)ocs_sms_op_reject(&op, "subscriber_not_active");
                ogs_thread_mutex_unlock(slock);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            {
                ocs_db_tariff_decision_t decision;
                ocs_tariff_select_status_t sel = ocs_db_select_tariff_rule(
                        subscriber.plan_id, "ims", rating_group,
                        service_identifier, &rule, &decision);

                if (sel != OCS_TARIFF_SELECT_OK) {
                    ogs_warn("[ocs] Ro CCR-E tariff rule not selected: "
                             "imsi=%s plan_id=%s rating_group=%d "
                             "service_identifier=%d status=%d reason=%s "
                             "eligible=%d candidates=%d",
                            imsi, subscriber.plan_id,
                            rating_group, service_identifier, (int)sel,
                            decision.reason,
                            decision.candidates_eligible,
                            decision.candidates_total);
                    (void)ocs_sms_op_reject(&op,
                            sel == OCS_TARIFF_SELECT_AMBIGUOUS ?
                                "ambiguous_tariff_rules" :
                                "tariff_rule_not_found");
                    ogs_thread_mutex_unlock(slock);
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
                ogs_info("[ocs] Ro CCR-E tariff rule matched imsi=%s "
                         "rule_id=%s specificity=%d priority=%d reason=%s",
                        imsi, rule.rule_id[0] ? rule.rule_id : "-",
                        decision.specificity, decision.priority,
                        decision.reason);
            }

            if (strcmp(rule.charging_type, "sms_event") != 0) {
                ogs_warn("[ocs] Ro CCR-E unsupported charging_type: "
                         "imsi=%s charging_type=%s",
                        imsi, rule.charging_type);
                (void)ocs_sms_op_reject(&op, "unsupported_charging_type");
                ogs_thread_mutex_unlock(slock);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            rc = ocs_sms_op_apply_debit(&op);
            if (rc == OCS_DB_DEBIT_INSUFFICIENT) {
                (void)ocs_sms_op_reject(&op, "insufficient_quota");
                ogs_thread_mutex_unlock(slock);
                ogs_warn("[ocs] Ro CCR-E no sms quota: imsi=%s session=%s "
                         "cc_request_number=%d op=%s "
                         "result_code=DIAMETER_CREDIT_LIMIT_REACHED",
                        imsi, sid ? (char *)sid : "unknown",
                        cc_request_number, op.id);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_RO_SMS_CREDIT_LIMIT_REACHED);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_RO_CREDIT_LIMIT_REACHED);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_CREDIT_LIMIT_REACHED",
                        cc_request_type, cc_request_number);
            }
            if (rc == OCS_DB_DEBIT_ALREADY_COMPLETE) {
                ogs_thread_mutex_unlock(slock);
                ogs_info("[ocs] Ro CCR-E operation completed concurrently: "
                         "op=%s imsi=%s session=%s cc_request_number=%d "
                         "result_code=2001",
                        op.id, imsi, sid ? (char *)sid : "unknown",
                        cc_request_number);
                ocs_metrics_inst_global_inc(
                        OCS_METR_GLOB_CTR_RO_SMS_IDEMPOTENT_REPLAY);
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_SUCCESS",
                        cc_request_type, cc_request_number);
            }
            if (rc != OGS_OK) {
                ogs_thread_mutex_unlock(slock);
                ogs_error("[ocs] Ro CCR-E debit not applied: imsi=%s "
                          "session=%s cc_request_number=%d op=%s state=%s "
                          "result_code=DIAMETER_UNABLE_TO_COMPLY",
                        imsi, sid ? (char *)sid : "unknown",
                        cc_request_number, op.id,
                        ocs_sms_op_state_name(op.state));
                return ocs_ro_send_error_cca(msg,
                        "DIAMETER_UNABLE_TO_COMPLY",
                        cc_request_type, cc_request_number);
            }

            {
                int done_rc = ocs_sms_op_complete_with_usage(&op,
                        rule.rule_id,
                        (int)rule.rating_group,
                        (int)rule.service_identifier,
                        calling_party, called_party,
                        role_of_node, charge_party,
                        imsi_source);

                if (done_rc == OCS_DB_COMPLETE_IN_PROGRESS) {
                    /*
                     * The usage outcome is undecided or owned by another
                     * worker: compensating here could refund a charge whose
                     * usage record is durable. Fail the request instead and
                     * let the client retry.
                     */
                    ogs_thread_mutex_unlock(slock);
                    ogs_warn("[ocs] Ro CCR-E usage outcome undecided, no "
                             "compensation: imsi=%s session=%s "
                             "cc_request_number=%d op=%s state=%s "
                             "result_code=DIAMETER_UNABLE_TO_COMPLY",
                            imsi, sid ? (char *)sid : "unknown",
                            cc_request_number, op.id,
                            ocs_sms_op_state_name(op.state));
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }

                if (done_rc != OGS_OK) {
                    int comp_rc = ocs_sms_op_compensate(&op,
                            "usage_not_confirmed");
                    ogs_thread_mutex_unlock(slock);
                    if (comp_rc != OGS_OK) {
                        ogs_error("[ocs] Ro CCR-E compensation failed: "
                                  "imsi=%s session=%s cc_request_number=%d "
                                  "op=%s state=%s RO_SMS_COMPENSATION_INCOMPLETE "
                                  "RECONCILIATION_REQUIRED",
                                imsi, sid ? (char *)sid : "unknown",
                                cc_request_number, op.id,
                                ocs_sms_op_state_name(op.state));
                    }
                    ogs_error("[ocs] Ro CCR-E usage confirmed absent, debit "
                              "compensated: imsi=%s session=%s "
                              "cc_request_number=%d op=%s state=%s "
                              "result_code=DIAMETER_UNABLE_TO_COMPLY",
                            imsi, sid ? (char *)sid : "unknown",
                            cc_request_number, op.id,
                            ocs_sms_op_state_name(op.state));
                    return ocs_ro_send_error_cca(msg,
                            "DIAMETER_UNABLE_TO_COMPLY",
                            cc_request_type, cc_request_number);
                }
            }

            ogs_thread_mutex_unlock(slock);

            ocs_metrics_inst_global_inc(
                    OCS_METR_GLOB_CTR_RO_SMS_EVENTS_CHARGED);

            ogs_info("[ocs] Ro CCR-E sms charged: imsi=%s session=%s "
                     "cc_request_number=%d op=%s rule_id=%s state=%s "
                     "result_code=2001",
                    imsi, sid ? (char *)sid : "unknown",
                    cc_request_number, op.id, rule.rule_id,
                    ocs_sms_op_state_name(op.state));
        }

        /* Send CCA with Result-Code 2001 */
        {
            struct msg *ans = NULL;
            struct avp *avp = NULL;
            union avp_value val;

            CHECK_FCT(fd_msg_new_answer_from_req(
                    fd_g_config->cnf_dict, msg, 0));
            ans = *msg;

            ocs_ro_strip_duplicate_origin(ans);

            /* Auth-Application-Id = 4 */
            CHECK_FCT(fd_msg_avp_new(
                    ogs_diam_auth_application_id, 0, &avp));
            val.u32 = OGS_DIAM_GY_APPLICATION_ID;
            CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

            /* CC-Request-Type = EVENT_REQUEST (4) */
            CHECK_FCT(fd_msg_avp_new(
                    ogs_diam_gy_cc_request_type, 0, &avp));
            val.u32 = OGS_DIAM_GY_CC_REQUEST_TYPE_EVENT_REQUEST;
            CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

            /* CC-Request-Number */
            CHECK_FCT(fd_msg_avp_new(
                    ogs_diam_gy_cc_request_number, 0, &avp));
            val.u32 = cc_request_number;
            CHECK_FCT(fd_msg_avp_setvalue(avp, &val));
            CHECK_FCT(fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, avp));

            /*
             * Result-Code plus the answer Origin-Host / Origin-Realm.
             * A hand-built Result-Code AVP leaves the answer without an
             * origin, and a strict Diameter peer then discards it with
             * DIAMETER_MISSING_AVP; every other CCA in this file uses the
             * rescode helper, which fills both.
             */
            CHECK_FCT(fd_msg_rescode_set(ans,
                    (char *)"DIAMETER_SUCCESS", NULL, NULL, 1));

            ogs_info("[ocs] Ro CCA-E imsi=%s session=%s result_code=2001",
                    imsi[0] ? imsi : "unknown",
                    sid ? (char *)sid : "unknown");

            CHECK_FCT(fd_msg_send(msg, NULL, NULL));
        }
        return 0;

    } else {
        ogs_warn("[ocs] Ro CCR cc_request_type=%d not handled, "
                 "imsi=%s session=%s",
                cc_request_type,
                imsi[0] ? imsi : "unknown",
                sid ? (char *)sid : "unknown");

        return ocs_ro_send_error_cca(msg,
                "DIAMETER_UNABLE_TO_COMPLY",
                cc_request_type, cc_request_number);
    }
}

/*
 * Initialize Ro path.
 * Loads Ro-specific AVP dictionary objects.
 * Called from ocs_fd_init() after ocs_gy_init().
 */
int ocs_ro_init(void)
{
    ocs_ro_load_dict();

    ogs_info("[ocs] Ro initialized (AVP dict: %s), charging policy: "
             "%s-pays (charge_party=%s)",
             (IMS_Information && Calling_Party_Address && Called_Party_Address)
             ? "complete" : "partial - using Service-Context-Id fallback",
             OCS_RO_CHARGING_PARTY, OCS_RO_CHARGING_PARTY);

    return 0;
}

void ocs_ro_final(void)
{
    /* Nothing to clean up */
}

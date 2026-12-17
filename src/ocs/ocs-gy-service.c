/*
 * Canonical Gy service identity, multi-MSCC request decoding and grant policy.
 * See ocs-gy-service.h for the contract.
 */
#include <stdio.h>
#include <string.h>

#include "ogs-app.h"

#include "ogs-diameter-common.h"
#include "ogs-diameter-gy.h"

#include "ocs-gy-service.h"
#include "ocs-fd-path.h"

/* ------------------------------------------------------------------ */
/* Canonical identity                                                  */
/* ------------------------------------------------------------------ */

void ocs_gy_service_id_set(ocs_gy_service_id_t *id, const char *apn,
        uint32_t rating_group, bool rating_group_present,
        uint32_t service_identifier, bool service_identifier_present)
{
    memset(id, 0, sizeof(*id));
    ogs_cpystrn(id->apn, apn ? apn : "", sizeof(id->apn));
    id->rating_group = rating_group;
    id->service_identifier = service_identifier;
    id->rating_group_present = rating_group_present;
    id->service_identifier_present = service_identifier_present;
}

bool ocs_gy_service_id_equal(const ocs_gy_service_id_t *a,
        const ocs_gy_service_id_t *b)
{
    if (!a || !b)
        return false;

    return !strcmp(a->apn, b->apn) &&
           a->rating_group_present == b->rating_group_present &&
           a->service_identifier_present == b->service_identifier_present &&
           (!a->rating_group_present ||
            a->rating_group == b->rating_group) &&
           (!a->service_identifier_present ||
            a->service_identifier == b->service_identifier);
}

int ocs_gy_service_id_cmp(const ocs_gy_service_id_t *a,
        const ocs_gy_service_id_t *b)
{
    int rc = strcmp(a->apn, b->apn);

    if (rc)
        return rc < 0 ? -1 : 1;
    if (a->rating_group_present != b->rating_group_present)
        return a->rating_group_present ? 1 : -1;
    if (a->rating_group_present) {
        if (a->rating_group != b->rating_group)
            return a->rating_group < b->rating_group ? -1 : 1;
    }
    if (a->service_identifier_present != b->service_identifier_present)
        return a->service_identifier_present ? 1 : -1;
    if (a->service_identifier_present) {
        if (a->service_identifier != b->service_identifier)
            return a->service_identifier < b->service_identifier ? -1 : 1;
    }
    return 0;
}

static int hex_encode(const char *in, char *out, size_t len)
{
    static const char digits[] = "0123456789abcdef";
    size_t i, n = strlen(in);

    if (len < n * 2 + 1)
        return -1;
    for (i = 0; i < n; i++) {
        out[i * 2] = digits[((unsigned char)in[i]) >> 4];
        out[i * 2 + 1] = digits[((unsigned char)in[i]) & 0x0f];
    }
    out[n * 2] = '\0';
    return 0;
}

int ocs_gy_service_id_key(const ocs_gy_service_id_t *id,
        char *out, size_t len)
{
    char apn_hex[OCS_GY_MAX_APN_LEN * 2 + 1];
    int n;

    if (!id || !out || len == 0)
        return -1;
    if (hex_encode(id->apn, apn_hex, sizeof(apn_hex)) != 0)
        return -1;

    n = snprintf(out, len, "apn:%s|rg:%s%u|si:%s%u",
            apn_hex,
            id->rating_group_present ? "" : "x",
            id->rating_group_present ? id->rating_group : 0,
            id->service_identifier_present ? "" : "x",
            id->service_identifier_present ? id->service_identifier : 0);
    if (n < 0 || (size_t)n >= len)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Accounting identity strings                                         */
/* ------------------------------------------------------------------ */

static int hash_identity(const char *canonical, char out[OCS_GY_SERVICE_ID_LEN])
{
    ogs_sha256_ctx ctx;
    uint8_t digest[OGS_SHA256_DIGEST_SIZE];
    int i;

    ogs_sha256_init(&ctx);
    ogs_sha256_update(&ctx, (const uint8_t *)canonical,
            (uint32_t)strlen(canonical));
    ogs_sha256_final(&ctx, digest);

    for (i = 0; i < OGS_SHA256_DIGEST_SIZE; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
    return 0;
}

int ocs_gy_request_id(const char *imsi, const char *session_id,
        uint32_t cc_request_type, uint32_t cc_request_number,
        char out[OCS_GY_SERVICE_ID_LEN])
{
    char canonical[1024];

    snprintf(canonical, sizeof(canonical), "gy.request|%s|%s|%u|%u",
            imsi ? imsi : "", session_id ? session_id : "",
            cc_request_type, cc_request_number);
    return hash_identity(canonical, out);
}

static int service_identity(const char *prefix, const char *imsi,
        const char *session_id, const ocs_gy_service_id_t *service,
        const char *kind, uint32_t cc_request_type,
        uint32_t cc_request_number, char out[OCS_GY_SERVICE_ID_LEN])
{
    char key[OCS_GY_SERVICE_KEY_LEN];
    char canonical[1024];

    if (ocs_gy_service_id_key(service, key, sizeof(key)) != 0)
        return -1;
    snprintf(canonical, sizeof(canonical), "%s|%s|%s|%s|%s|%u|%u",
            prefix, imsi ? imsi : "", session_id ? session_id : "",
            key, kind ? kind : "", cc_request_type, cc_request_number);
    return hash_identity(canonical, out);
}

int ocs_gy_grant_id(const char *imsi, const char *session_id,
        const ocs_gy_service_id_t *service,
        uint32_t cc_request_type, uint32_t cc_request_number,
        char out[OCS_GY_SERVICE_ID_LEN])
{
    return service_identity("gy.grant", imsi, session_id, service, "grant",
            cc_request_type, cc_request_number, out);
}

int ocs_gy_mutation_id(const char *imsi, const char *session_id,
        const ocs_gy_service_id_t *service, const char *kind,
        uint32_t cc_request_type, uint32_t cc_request_number,
        char out[OCS_GY_SERVICE_ID_LEN])
{
    return service_identity("gy.mutation", imsi, session_id, service,
            kind, cc_request_type, cc_request_number, out);
}

int ocs_gy_usage_id(const char *imsi, const char *session_id,
        const ocs_gy_service_id_t *service,
        uint32_t cc_request_type, uint32_t cc_request_number,
        char out[OCS_GY_SERVICE_ID_LEN])
{
    return service_identity("gy.usage", imsi, session_id, service, "usage",
            cc_request_type, cc_request_number, out);
}

int ocs_gy_usage_fingerprint(const char *imsi, const char *session_id,
        const ocs_gy_service_id_t *service,
        uint32_t cc_request_type, uint32_t cc_request_number,
        uint64_t used_octets, int used_present,
        uint64_t requested_octets, int requested_present,
        char out[OCS_GY_SERVICE_ID_LEN])
{
    char key[OCS_GY_SERVICE_KEY_LEN];
    char canonical[1024];

    if (!service || ocs_gy_service_id_key(service, key, sizeof(key)) != 0)
        return -1;
    snprintf(canonical, sizeof(canonical),
            "gy.usagefp|%s|%s|%s|%u|%u|used:%d:%llu|req:%d:%llu",
            imsi ? imsi : "", session_id ? session_id : "", key,
            cc_request_type, cc_request_number,
            used_present ? 1 : 0, (unsigned long long)used_octets,
            requested_present ? 1 : 0, (unsigned long long)requested_octets);
    return hash_identity(canonical, out);
}

/* ------------------------------------------------------------------ */
/* Grant policy                                                        */
/* ------------------------------------------------------------------ */

ocs_gy_grant_policy_t ocs_gy_resolve_grant(const ocs_db_tariff_plan_t *plan,
        const ocs_db_tariff_rule_t *rule,
        bool rule_quota_present, bool rule_validity_present)
{
    ocs_gy_grant_policy_t policy;

    memset(&policy, 0, sizeof(policy));
    if (!plan) {
        policy.valid = false;
        return policy;
    }

    policy.valid = true;
    policy.grant = plan->quota_per_grant;
    policy.validity_time = (uint32_t)plan->validity_time;
    policy.source = OCS_GY_GRANT_PLAN_DEFAULT;

    if (plan->quota_per_grant < 0) {
        policy.valid = false;
        return policy;
    }

    if (rule_quota_present && rule) {
        if (rule->quota_per_grant < 0) {
            /* Invalid override: never silently discounted to a plan default. */
            policy.valid = false;
            return policy;
        }
        policy.grant = rule->quota_per_grant;
        policy.source = rule->quota_per_grant == 0 ?
                OCS_GY_GRANT_RULE_ZERO : OCS_GY_GRANT_RULE_OVERRIDE;
    }

    if (rule_validity_present && rule) {
        if (rule->validity_time < 0 ||
            rule->validity_time > (int64_t)UINT32_MAX) {
            policy.valid = false;
            return policy;
        }
        policy.validity_time = (uint32_t)rule->validity_time;
    }

    return policy;
}

/* ------------------------------------------------------------------ */
/* Multi-MSCC decoding                                                 */
/* ------------------------------------------------------------------ */

static int group_u64(struct avp *parent, struct dict_object *what,
        uint64_t *value, bool *present)
{
    struct avp *found = NULL;
    struct avp_hdr *hdr = NULL;

    *value = 0;
    *present = false;
    if (!parent || !what)
        return 0;
    if (fd_avp_search_avp(parent, what, &found) != 0 || !found)
        return 0;
    if (fd_msg_avp_hdr(found, &hdr) != 0 || !hdr || !hdr->avp_value)
        return -1;
    *value = hdr->avp_value->u64;
    *present = true;
    return 0;
}

static int group_u32(struct avp *parent, struct dict_object *what,
        uint32_t *value, bool *present)
{
    struct avp *found = NULL;
    struct avp_hdr *hdr = NULL;

    *value = 0;
    *present = false;
    if (!parent || !what)
        return 0;
    if (fd_avp_search_avp(parent, what, &found) != 0 || !found)
        return 0;
    if (fd_msg_avp_hdr(found, &hdr) != 0 || !hdr || !hdr->avp_value)
        return -1;
    *value = hdr->avp_value->u32;
    *present = true;
    return 0;
}

static void parse_group(struct avp *mscc, const char *apn, int order,
        ocs_gy_service_group_t *group)
{
    struct avp *sub = NULL;
    uint32_t rg = 0, si = 0;
    bool rg_present = false, si_present = false;
    uint64_t total = 0, input = 0, output = 0;
    bool total_present = false, input_present = false, output_present = false;

    memset(group, 0, sizeof(*group));
    group->order = order;

    (void)group_u32(mscc, Rating_Group, &rg, &rg_present);
    (void)group_u32(mscc, ogs_diam_gy_service_id, &si, &si_present);
    ocs_gy_service_id_set(&group->service, apn, rg, rg_present,
            si, si_present);

    if (fd_avp_search_avp(mscc, ogs_diam_gy_requested_service_unit, &sub) == 0 &&
        sub) {
        (void)group_u64(sub, ogs_diam_gy_cc_total_octets,
                &group->requested_octets, &group->requested_present);
    }

    sub = NULL;
    if (fd_avp_search_avp(mscc, ogs_diam_gy_used_service_unit, &sub) == 0 &&
        sub) {
        (void)group_u64(sub, ogs_diam_gy_cc_total_octets,
                &total, &total_present);
        (void)group_u64(sub, ogs_diam_gy_cc_input_octets,
                &input, &input_present);
        (void)group_u64(sub, ogs_diam_gy_cc_output_octets,
                &output, &output_present);

        group->used_input = input;
        group->used_output = output;
        group->used_input_present = input_present;
        group->used_output_present = output_present;
        group->used_total_present = total_present;

        if (total_present && (total != 0 ||
                (!input_present && !output_present))) {
            group->used_total = total;
            if ((input_present || output_present) &&
                total != input + output)
                group->used_conflict = true;
        } else if (input_present || output_present) {
            if (input > UINT64_MAX - output) {
                /*
                 * Unit overflow is a malformed used-unit report, not a service
                 * identity problem: the single-service path keeps its 5004
                 * answer, while a multi-service request is refused anyway.
                 */
                group->used_conflict = true;
                group->used_total = UINT64_MAX;
            } else {
                group->used_total = input + output;
            }
        }
    }

    if (!group->service.apn[0])
        group->status = OCS_GY_GROUP_MISSING_APN;
    /* Rating-Group and Service-Identifier are 1..N identifiers; an explicit
     * zero is invalid and is never treated as "absent". */
    if (rg_present && rg == 0)
        group->status = OCS_GY_GROUP_INVALID_IDENTIFIER;
    if (si_present && si == 0)
        group->status = OCS_GY_GROUP_INVALID_IDENTIFIER;
}

int ocs_gy_request_parse(struct msg *req, const char *apn,
        ocs_gy_request_t *out)
{
    struct avp *avp = NULL;
    int seen = 0;
    int i;

    if (!req || !out)
        return -1;

    memset(out, 0, sizeof(*out));

    if (fd_msg_browse(req, MSG_BRW_FIRST_CHILD, &avp, NULL) != 0 || !avp)
        return 0;

    while (avp) {
        struct dict_object *model = NULL;
        struct avp *next = NULL;

        if (fd_msg_model(avp, &model) == 0 &&
            model == ogs_diam_gy_multiple_services_cc) {
            if (seen < OCS_GY_MAX_SERVICE_GROUPS) {
                parse_group(avp, apn ? apn : "", seen,
                        &out->groups[seen]);
            }
            seen++;
        }

        if (fd_msg_browse(avp, MSG_BRW_NEXT, &next, NULL) != 0 || !next)
            break;
        avp = next;
    }

    out->total = seen;
    out->count = seen > OCS_GY_MAX_SERVICE_GROUPS ?
            OCS_GY_MAX_SERVICE_GROUPS : seen;
    out->oversized = seen > OCS_GY_MAX_SERVICE_GROUPS;
    if (out->oversized) {
        for (i = 0; i < out->count; i++)
            out->groups[i].status = OCS_GY_GROUP_OVERSIZED;
    }

    ocs_gy_request_validate(out);
    return 0;
}

static bool same_units(const ocs_gy_service_group_t *a,
        const ocs_gy_service_group_t *b)
{
    return a->requested_octets == b->requested_octets &&
           a->requested_present == b->requested_present &&
           a->used_total == b->used_total &&
           a->used_total_present == b->used_total_present &&
           a->used_input == b->used_input &&
           a->used_input_present == b->used_input_present &&
           a->used_output == b->used_output &&
           a->used_output_present == b->used_output_present;
}

void ocs_gy_request_validate(ocs_gy_request_t *req)
{
    int i, j;

    if (!req)
        return;

    for (i = 0; i < req->count; i++) {
        for (j = i + 1; j < req->count; j++) {
            if (!ocs_gy_service_id_equal(&req->groups[i].service,
                        &req->groups[j].service))
                continue;

            req->duplicate_identity = true;
            if (req->groups[i].status == OCS_GY_GROUP_OK)
                req->groups[i].status = OCS_GY_GROUP_DUPLICATE_IDENTITY;
            if (req->groups[j].status == OCS_GY_GROUP_OK)
                req->groups[j].status = OCS_GY_GROUP_DUPLICATE_IDENTITY;

            if (!same_units(&req->groups[i], &req->groups[j])) {
                req->conflicting_identity = true;
                req->groups[i].status = OCS_GY_GROUP_CONFLICTING_UNITS;
                req->groups[j].status = OCS_GY_GROUP_CONFLICTING_UNITS;
            }
        }
    }
}

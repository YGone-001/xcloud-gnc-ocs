/*
 * Nchf_ConvergedCharging SBI dispatcher.
 *
 * Supported surface (TS 32.291 V17.45.0, Nchf API v3, TS 32.291 3.1.12):
 *   POST /nchf-convergedcharging/v3/chargingdata
 *   POST /nchf-convergedcharging/v3/chargingdata/{ChargingDataRef}
 *   POST /nchf-convergedcharging/v3/chargingdata/{ChargingDataRef}/release
 *
 * Only PDU-session data charging with volume units is enabled. Every financial
 * mutation is executed by the existing service-level OCS engine, under a
 * namespaced CHF session id, so there is one financial authority.
 */
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ogs-core.h"
#include "ogs-sbi.h"

#include "sbi/openapi/external/cJSON.h"

#include "chf-context.h"
#include "chf-identity.h"
#include "chf-path.h"

#include "ocs-fault.h"
#include "ocs-db.h"
#include "ocs-gy-exec.h"

#define CHF_API_PREFIX "/nchf-convergedcharging/v3/chargingdata"
/* Integers above 2^53 cannot be represented exactly by a JSON double. */
#define CHF_MAX_EXACT_INT 9007199254740991ULL

typedef enum {
    CHF_DISPATCH_OK = 0,
    CHF_DISPATCH_NOT_FOUND,
    CHF_DISPATCH_METHOD,
    CHF_DISPATCH_MEDIA,
    CHF_DISPATCH_TOO_LARGE,
    CHF_DISPATCH_BAD_JSON,
} chf_dispatch_t;

static bool send_problem(ogs_sbi_stream_t *stream, int status,
        const char *title, const char *detail, const char *cause,
        const char *allow);

static bool send_error(ogs_sbi_stream_t *stream, int status,
        const char *title, const char *detail, const char *cause)
{
    return send_problem(stream, status, title, detail, cause, NULL);
}

static cJSON *json_problem(int status, const char *title,
        const char *detail, const char *cause)
{
    cJSON *root = cJSON_CreateObject();

    if (!root)
        return NULL;
    cJSON_AddStringToObject(root, "type", "/nchf-convergedcharging/v3");
    cJSON_AddNumberToObject(root, "status", status);
    cJSON_AddStringToObject(root, "title", title ? title : "Error");
    if (detail)
        cJSON_AddStringToObject(root, "detail", detail);
    if (cause)
        cJSON_AddStringToObject(root, "cause", cause);
    return root;
}

static bool send_json(ogs_sbi_stream_t *stream, int status,
        cJSON *body, const char *content_type, const char *location,
        const char *allow)
{
    ogs_sbi_response_t *response = NULL;
    bool ok = false;

    response = ogs_sbi_response_new();
    if (!response)
        return false;

    response->status = status;
    if (body) {
        char *json = cJSON_PrintUnformatted(body);

        if (json) {
            response->http.content = json;
            response->http.content_length = strlen(json);
            ogs_sbi_header_set(response->http.headers, OGS_SBI_CONTENT_TYPE,
                    content_type ? content_type : OGS_SBI_CONTENT_JSON_TYPE);
        }
    }
    if (location)
        ogs_sbi_header_set(response->http.headers, OGS_SBI_LOCATION, location);
    if (allow)
        ogs_sbi_header_set(response->http.headers, "Allow", allow);

    ok = ogs_sbi_server_send_response(stream, response);
    return ok;
}

static bool send_problem(ogs_sbi_stream_t *stream, int status,
        const char *title, const char *detail, const char *cause,
        const char *allow)
{
    cJSON *body = json_problem(status, title, detail, cause);
    bool ok;

    if (!body) {
        /* Never leave the stream unanswered. */
        return send_json(stream, 500, NULL, NULL, NULL, NULL);
    }
    ok = send_json(stream, status, body, OGS_SBI_CONTENT_PROBLEM_TYPE,
            NULL, allow);
    cJSON_Delete(body);
    return ok;
}

static bool json_string(const cJSON *obj, const char *key,
        char *out, size_t len, bool required)
{
    cJSON *item;

    if (!obj || !cJSON_IsObject(obj))
        return !required;
    item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || cJSON_IsNull(item))
        return !required;
    if (!cJSON_IsString(item) || !item->valuestring)
        return false;
    if (strlen(item->valuestring) + 1 > len)
        return false;
    snprintf(out, len, "%s", item->valuestring);
    return true;
}

/* Returns 1 present+valid, 0 absent, -1 invalid. */
static int json_u32(const cJSON *obj, const char *key, uint32_t *out)
{
    cJSON *item;
    double d;

    if (!obj || !cJSON_IsObject(obj))
        return 0;
    item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || cJSON_IsNull(item))
        return 0;
    if (!cJSON_IsNumber(item))
        return -1;
    d = item->valuedouble;
    if (!isfinite(d) || d < 0 || d > 4294967295.0 ||
        d - (double)(uint32_t)d > 0)
        return -1;
    *out = (uint32_t)d;
    return 1;
}

/*
 * Uint64 fields are numbers in the API. cJSON stores them as double, so any
 * value above 2^53 would already be rounded before we see it. Reject that
 * explicitly instead of silently charging a different amount.
 */
static int json_u64(const cJSON *obj, const char *key, uint64_t *out)
{
    cJSON *item;
    double d;

    if (!obj || !cJSON_IsObject(obj))
        return 0;
    item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!item || cJSON_IsNull(item))
        return 0;
    if (!cJSON_IsNumber(item))
        return -1;
    d = item->valuedouble;
    if (!isfinite(d) || d < 0 || d > (double)CHF_MAX_EXACT_INT ||
        d - (double)(uint64_t)d > 0)
        return -1;
    *out = (uint64_t)d;
    return 1;
}

static bool json_bool(const cJSON *obj, const char *key)
{
    cJSON *item;

    if (!obj || !cJSON_IsObject(obj))
        return false;
    item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return item && cJSON_IsTrue(item);
}

/* Volume unit: totalVolume wins; otherwise uplink + downlink are added. */
static int parse_volume(const cJSON *unit, uint64_t *value, bool *present,
        bool *time_only)
{
    uint64_t total = 0, up = 0, down = 0;
    int rt, ru, rd;

    *present = false;
    *time_only = false;
    if (!unit || !cJSON_IsObject(unit))
        return 0;

    rt = json_u64(unit, "totalVolume", &total);
    if (rt < 0)
        return -1;
    if (rt == 1) {
        *value = total;
        *present = true;
        return 0;
    }

    ru = json_u64(unit, "uplinkVolume", &up);
    rd = json_u64(unit, "downlinkVolume", &down);
    if (ru < 0 || rd < 0)
        return -1;
    if (ru == 1 || rd == 1) {
        uint64_t sum = 0;

        if (ru == 1 && ocs_chf_u64_add(sum, up, &sum) != 0)
            return -1;
        if (rd == 1 && ocs_chf_u64_add(sum, down, &sum) != 0)
            return -1;
        *value = sum;
        *present = true;
        return 0;
    }

    {
        uint32_t time_units = 0;
        uint64_t service_units = 0;

        if (json_u32(unit, "time", &time_units) == 1 ||
            json_u64(unit, "serviceSpecificUnits", &service_units) == 1)
            *time_only = true;
    }
    return 0;
}

static const char *unit_cause(bool time_only)
{
    return time_only ? "TIME_OR_SERVICE_UNIT_NOT_SUPPORTED"
                     : "VOLUME_UNIT_REQUIRED";
}

static int parse_snssai(const cJSON *pdu_info, ocs_chf_request_t *req)
{
    cJSON *slicing, *snssai;
    uint32_t sst = 0;

    if (!pdu_info || !cJSON_IsObject(pdu_info))
        return 0;
    slicing = cJSON_GetObjectItemCaseSensitive(pdu_info, "networkSlicingInfo");
    if (!slicing || !cJSON_IsObject(slicing))
        return 0;
    snssai = cJSON_GetObjectItemCaseSensitive(slicing, "sNSSAI");
    if (!snssai || !cJSON_IsObject(snssai))
        return 0;

    if (json_u32(snssai, "sst", &sst) != 1 || sst > 255)
        return -1;
    req->snssai_present = true;
    req->sst = (uint8_t)sst;
    if (json_string(snssai, "sd", req->sd, sizeof(req->sd), false)) {
        size_t i;

        for (i = 0; req->sd[i]; i++) {
            if (!isxdigit((unsigned char)req->sd[i]))
                return -1;
        }
    }
    return 0;
}

static int parse_request_body(const char *body, size_t len,
        ocs_chf_request_t *req, const char **cause)
{
    cJSON *root = NULL;
    cJSON *nf, *units, *pdu_charging, *pdu_info;
    uint32_t seq = 0, pdu_id = 0, charging_id = 0;
    int i, n;

    static const char *unsupported_domains[] = {
        "sMSChargingInformation", "iMSChargingInformation",
        "nEFChargingInformation", "n2ConnectionChargingInformation",
        "registrationChargingInformation", "locationReportingChargingInformation",
        "nSPAChargingInformation", "nSMChargingInformation",
        "mMTelChargingInformation", "roamingQBCInformation",
        "eASDeploymentChargingInformation", "proSeChargingInformation",
        "directEdgeEnablingServiceChargingInformation",
        "exposedEdgeEnablingServiceChargingInformation",
        "edgeInfrastructureUsageChargingInformation",
    };

    memset(req, 0, sizeof(*req));
    root = cJSON_ParseWithLength(body, len);
    if (!root) {
        *cause = "INVALID_JSON";
        return -1;
    }
    if (!cJSON_IsObject(root)) {
        *cause = "BODY_NOT_AN_OBJECT";
        goto bad;
    }

    for (i = 0; i < (int)(sizeof(unsupported_domains) /
                sizeof(unsupported_domains[0])); i++) {
        cJSON *item = cJSON_GetObjectItemCaseSensitive(root,
                unsupported_domains[i]);
        if (item && !cJSON_IsNull(item)) {
            *cause = "CHARGING_DOMAIN_NOT_SUPPORTED";
            goto bad;
        }
    }
    if (json_bool(root, "oneTimeEvent")) {
        *cause = "ONE_TIME_EVENT_NOT_SUPPORTED";
        goto bad;
    }

    if (!json_string(root, "invocationTimeStamp",
                req->invocation_timestamp,
                sizeof(req->invocation_timestamp), true)) {
        *cause = "INVALID_INVOCATION_TIMESTAMP";
        goto bad;
    }
    if (json_u32(root, "invocationSequenceNumber", &seq) != 1) {
        *cause = "INVALID_INVOCATION_SEQUENCE_NUMBER";
        goto bad;
    }
    req->invocation_sequence = seq;
    req->retransmission = json_bool(root, "retransmissionIndicator");

    if (!json_string(root, "subscriberIdentifier", req->supi,
                sizeof(req->supi), true)) {
        *cause = "INVALID_SUBSCRIBER_IDENTIFIER";
        goto bad;
    }
    if (ocs_chf_supi_to_imsi(req->supi, req->imsi,
                sizeof(req->imsi)) != 0) {
        *cause = "SUPI_NOT_AN_IMSI";
        goto bad;
    }

    nf = cJSON_GetObjectItemCaseSensitive(root, "nfConsumerIdentification");
    if (!nf || !cJSON_IsObject(nf)) {
        *cause = "MISSING_NF_CONSUMER_IDENTIFICATION";
        goto bad;
    }
    if (!json_string(nf, "nFName", req->nf_instance_id,
                sizeof(req->nf_instance_id), true)) {
        *cause = "MISSING_CONSUMER_INSTANCE_ID";
        goto bad;
    }
    if (!json_string(nf, "nodeFunctionality", req->node_functionality,
                sizeof(req->node_functionality), true)) {
        *cause = "MISSING_NODE_FUNCTIONALITY";
        goto bad;
    }

    pdu_charging =
        cJSON_GetObjectItemCaseSensitive(root, "pDUSessionChargingInformation");
    if (!pdu_charging || !cJSON_IsObject(pdu_charging)) {
        *cause = "PDU_SESSION_CHARGING_INFORMATION_REQUIRED";
        goto bad;
    }
    pdu_info = cJSON_GetObjectItemCaseSensitive(pdu_charging,
            "pduSessionInformation");
    if (!pdu_info || !cJSON_IsObject(pdu_info)) {
        *cause = "PDU_SESSION_INFORMATION_REQUIRED";
        goto bad;
    }
    if (json_u32(pdu_info, "pduSessionID", &pdu_id) != 1 || pdu_id > 255) {
        *cause = "INVALID_PDU_SESSION_ID";
        goto bad;
    }
    snprintf(req->pdu_session_id, sizeof(req->pdu_session_id), "%u", pdu_id);
    if (!json_string(pdu_info, "dnnId", req->dnn, sizeof(req->dnn), true) ||
        !req->dnn[0]) {
        *cause = "INVALID_DNN";
        goto bad;
    }
    if (parse_snssai(pdu_info, req) != 0) {
        *cause = "INVALID_NETWORK_SLICING_INFO";
        goto bad;
    }

    if (json_u32(pdu_charging, "chargingId", &charging_id) == 1)
        snprintf(req->charging_id, sizeof(req->charging_id), "%u",
                charging_id);
    else if (json_u32(root, "chargingId", &charging_id) == 1)
        snprintf(req->charging_id, sizeof(req->charging_id), "%u",
                charging_id);
    else
        snprintf(req->charging_id, sizeof(req->charging_id), "-");

    units = cJSON_GetObjectItemCaseSensitive(root, "multipleUnitUsage");
    if (!units || !cJSON_IsArray(units) ||
        cJSON_GetArraySize(units) < 1) {
        *cause = "MULTIPLE_UNIT_USAGE_REQUIRED";
        goto bad;
    }
    n = cJSON_GetArraySize(units);
    if (n > OCS_GY_MAX_SERVICE_GROUPS || n > ocs_chf_max_services()) {
        *cause = "TOO_MANY_RATING_GROUPS";
        goto bad;
    }

    for (i = 0; i < n; i++) {
        cJSON *group = cJSON_GetArrayItem(units, i);
        cJSON *requested, *used;
        uint32_t rg = 0;
        uint64_t value = 0;
        bool present = false, time_only = false;
        ocs_chf_service_t *svc;
        int j;

        if (!group || !cJSON_IsObject(group)) {
            *cause = "INVALID_MULTIPLE_UNIT_USAGE";
            goto bad;
        }
        if (json_u32(group, "ratingGroup", &rg) != 1) {
            *cause = "INVALID_RATING_GROUP";
            goto bad;
        }
        for (j = 0; j < req->service_count; j++) {
            if (req->services[j].rating_group == rg) {
                *cause = "DUPLICATE_RATING_GROUP";
                goto bad;
            }
        }

        svc = &req->services[req->service_count];
        memset(svc, 0, sizeof(*svc));
        svc->rating_group = rg;
        svc->rating_group_present = true;

        requested = cJSON_GetObjectItemCaseSensitive(group, "requestedUnit");
        if (requested && !cJSON_IsNull(requested)) {
            if (parse_volume(requested, &value, &present, &time_only) != 0) {
                *cause = "INVALID_REQUESTED_UNIT";
                goto bad;
            }
            if (time_only && !present) {
                *cause = "TIME_OR_SERVICE_UNIT_NOT_SUPPORTED";
                goto bad;
            }
            svc->requested_octets = value;
            svc->requested_present = present;
        }

        used = cJSON_GetObjectItemCaseSensitive(group, "usedUnitContainer");
        if (used && !cJSON_IsNull(used)) {
            uint64_t total = 0;
            int k, containers;

            if (!cJSON_IsArray(used)) {
                *cause = "INVALID_USED_UNIT_CONTAINER";
                goto bad;
            }
            containers = cJSON_GetArraySize(used);
            if (containers > 64) {
                *cause = "TOO_MANY_USED_UNIT_CONTAINERS";
                goto bad;
            }
            for (k = 0; k < containers; k++) {
                cJSON *container = cJSON_GetArrayItem(used, k);

                if (!container || !cJSON_IsObject(container)) {
                    *cause = "INVALID_USED_UNIT_CONTAINER";
                    goto bad;
                }
                if (parse_volume(container, &value, &present,
                            &time_only) != 0) {
                    *cause = unit_cause(time_only);
                    goto bad;
                }
                if (present &&
                    ocs_chf_u64_add(total, value, &total) != 0) {
                    *cause = "USED_VOLUME_OVERFLOW";
                    goto bad;
                }
                if (!present && time_only) {
                    *cause = unit_cause(true);
                    goto bad;
                }
            }
            svc->used_octets = total;
            svc->used_present = total > 0 || containers > 0;
        }

        {
            int64_t ignored;

            if (ocs_chf_u64_to_i64(svc->used_octets, &ignored) != 0 ||
                ocs_chf_u64_to_i64(svc->requested_octets, &ignored) != 0) {
                *cause = "VOLUME_EXCEEDS_PERSISTED_RANGE";
                goto bad;
            }
        }

        req->service_count++;
    }

    if (req->service_count > 0 &&
        req->service_count > OCS_GY_MAX_SERVICE_GROUPS) {
        *cause = "TOO_MANY_RATING_GROUPS";
        goto bad;
    }

    cJSON_Delete(root);
    return 0;

bad:
    cJSON_Delete(root);
    return -1;
}

static chf_dispatch_t parse_target(const char *uri, char *ref, size_t reflen,
        ocs_chf_op_t *op)
{
    char path[512];
    const char *query;
    size_t len, i;

    if (!uri)
        return CHF_DISPATCH_NOT_FOUND;
    query = strchr(uri, '?');
    len = query ? (size_t)(query - uri) : strlen(uri);
    if (len >= sizeof(path))
        return CHF_DISPATCH_NOT_FOUND;
    memcpy(path, uri, len);
    path[len] = '\0';

    if (!strcmp(path, CHF_API_PREFIX)) {
        *op = OCS_CHF_OP_CREATE;
        return CHF_DISPATCH_OK;
    }
    {
        size_t plen = strlen(CHF_API_PREFIX);

        if (strncmp(path, CHF_API_PREFIX, plen) != 0 || path[plen] != '/' ||
            path[plen + 1] == '\0')
            return CHF_DISPATCH_NOT_FOUND;
    }

    {
        const char *rest = path + strlen(CHF_API_PREFIX) + 1;
        size_t rest_len = strlen(rest);

        if (rest_len < 32)
            return CHF_DISPATCH_NOT_FOUND;
        for (i = 0; i < 32; i++) {
            if (!isxdigit((unsigned char)rest[i]) ||
                isupper((unsigned char)rest[i]))
                return CHF_DISPATCH_NOT_FOUND;
        }
        if (reflen < 33)
            return CHF_DISPATCH_NOT_FOUND;
        memcpy(ref, rest, 32);
        ref[32] = '\0';

        if (rest[32] == '\0') {
            *op = OCS_CHF_OP_UPDATE;
            return CHF_DISPATCH_OK;
        }
        if (rest_len < sizeof("/release"))
            return CHF_DISPATCH_NOT_FOUND;
        if (!strcmp(rest + 32, "/release")) {
            *op = OCS_CHF_OP_RELEASE;
            return CHF_DISPATCH_OK;
        }
    }
    return CHF_DISPATCH_NOT_FOUND;
}

static int build_gy_request(const ocs_chf_request_t *cr,
        ocs_gy_request_t *req)
{
    int i;

    memset(req, 0, sizeof(*req));
    req->chf_identified = true;
    req->count = cr->service_count;
    req->total = cr->service_count;
    for (i = 0; i < cr->service_count; i++) {
        ocs_gy_service_group_t *g = &req->groups[i];

        ocs_gy_service_id_set(&g->service, cr->dnn,
                cr->services[i].rating_group, true, 0, false);
        g->order = i;
        g->requested_octets = cr->services[i].requested_octets;
        g->requested_present = cr->services[i].requested_present;
        g->used_total = cr->services[i].used_octets;
        g->used_total_present = cr->services[i].used_present;
        g->status = OCS_GY_GROUP_OK;
    }
    ocs_gy_request_validate(req);
    for (i = 0; i < req->count; i++) {
        if (req->groups[i].status != OCS_GY_GROUP_OK)
            return -1;
    }
    return 0;
}

/*
 * Update/Release sequence admission. A retransmission of an already committed
 * invocation replays; any other sequence that is not strictly newer than the
 * highest committed invocation is stale and must not settle a different
 * request's reservation.
 */
static int check_sequence(const ocs_chf_request_t *cr, const char *session_id,
        const ocs_gy_request_t *gy_req, uint32_t type,
        bool *is_replay)
{
    char request_id[OCS_GY_OUTCOME_ID_LEN];
    char fingerprint[OCS_GY_OUTCOME_ID_LEN];
    ocs_db_gy_outcome_t existing;
    ocs_db_outcome_rc_t orc;
    uint32_t max_number = 0;

    *is_replay = false;
    if (ocs_gy_request_id(cr->imsi, session_id, type,
                cr->invocation_sequence, request_id) != 0)
        return -1;
    if (ocs_gy_request_fingerprint(gy_req, fingerprint) != 0)
        return -1;

    orc = ocs_db_gy_outcome_load(request_id, &existing);
    if (orc == OCS_DB_OUTCOME_ERROR)
        return -1;
    if (orc == OCS_DB_OUTCOME_EXISTS) {
        if (strcmp(existing.fingerprint, fingerprint) != 0)
            return -2;   /* same identity, different payload */
        *is_replay = true;
        return 0;
    }

    if (ocs_db_gy_outcome_max_number(session_id, &max_number) != OGS_OK)
        return -1;
    if (cr->invocation_sequence <= max_number)
        return -3;       /* stale invocation */
    return 0;
}

/*
 * Late invocations on a closed or missing charging resource.
 *
 * Cleanup may settle an abandoned HOLD and return its credit to the account.
 * A later Update/Release for that resource is not the committed invocation, so
 * it must not be treated as a successful settlement.  When it reports usage we
 * persist a durable unresolved outcome preserving the reported volume and
 * return a structured problem cause; zero reported usage is recorded as
 * resource closure only.  Replaying the same late invocation returns the same
 * durable result without touching the account.
 */
static uint64_t chf_request_reported_usage(const ocs_gy_request_t *gy_req)
{
    uint64_t total = 0;
    int i;

    for (i = 0; i < gy_req->count; i++) {
        const ocs_gy_service_group_t *g = &gy_req->groups[i];
        if (!g->used_total_present)
            continue;
        if (g->used_total > UINT64_MAX - total)
            return UINT64_MAX;
        total += g->used_total;
    }
    return total;
}

static bool chf_late_outcome_disposition(const char *note, int *status,
        const char **cause)
{
    if (!note)
        return false;
    if (!strcmp(note, "final_usage_unresolved_after_release")) {
        *status = 410;
        *cause = "FINAL_USAGE_UNRESOLVED_AFTER_RELEASE";
        return true;
    }
    if (!strcmp(note, "resource_released_zero_tail")) {
        *status = 410;
        *cause = "CHARGING_DATA_RESOURCE_RELEASED";
        return true;
    }
    if (!strcmp(note, "resource_missing_zero_tail")) {
        *status = 404;
        *cause = "CHARGING_DATA_REF_NOT_FOUND";
        return true;
    }
    return false;
}

static int chf_late_fill_group(ocs_db_gy_group_t *dst,
        const ocs_gy_service_group_t *src, const char *imsi,
        const char *session_id, uint32_t cc_request_type,
        uint32_t cc_request_number, const char *note)
{
    memset(dst, 0, sizeof(*dst));
    if (ocs_gy_service_id_key(&src->service, dst->service_key,
                sizeof(dst->service_key)) != 0)
        return -1;
    dst->rating_group = src->service.rating_group;
    dst->service_identifier = src->service.service_identifier;
    dst->rating_group_present = src->service.rating_group_present ? 1 : 0;
    dst->service_identifier_present =
            src->service.service_identifier_present ? 1 : 0;
    dst->requested_octets = (int64_t)src->requested_octets;
    dst->requested_present = src->requested_present ? 1 : 0;
    dst->used_octets = (int64_t)src->used_total;
    dst->used_present = src->used_total_present ? 1 : 0;
    dst->result_code = 5012;
    dst->service_state = 3;
    ogs_cpystrn(dst->outcome_note, note, sizeof(dst->outcome_note));
    ocs_gy_mutation_id(imsi, session_id, &src->service,
            cc_request_type == 3 ? "release" : "settle",
            cc_request_type, cc_request_number, dst->mutation_id);
    ocs_gy_usage_id(imsi, session_id, &src->service,
            cc_request_type, cc_request_number, dst->usage_id);
    (void)ocs_gy_usage_fingerprint(imsi, session_id, &src->service,
            cc_request_type, cc_request_number,
            src->used_total, src->used_total_present ? 1 : 0,
            src->requested_octets, src->requested_present ? 1 : 0,
            dst->usage_fingerprint);
    return 0;
}

static const char *chf_late_note_from_outcome(
        const ocs_db_gy_outcome_t *o)
{
    int i;

    if (!o)
        return NULL;
    for (i = 0; i < o->group_count && i < OCS_GY_OUTCOME_MAX_GROUPS; i++) {
        int status = 0;
        const char *cause = NULL;
        const char *note = o->groups[i].outcome_note;

        if (chf_late_outcome_disposition(note, &status, &cause))
            return note;
    }
    return NULL;
}

/*
 * Persist the late-invocation outcome completely before any disposition
 * implies a durable receipt.  begin/store_group/finish failures and crashes
 * leave the outcome in state 0 (never completed); the same request identity
 * and fingerprint resume that partial record, while a conflicting payload is
 * rejected without overwrite.  Returns 0 only after state=1 is durable,
 * -2 on identity conflict, -1 on persistence failure.
 */
static int chf_persist_late_outcome(const ocs_chf_request_t *cr,
        const ocs_gy_request_t *gy_req, const char *session_id,
        uint32_t type, const char *note, uint32_t cca_result)
{
    char request_id[OCS_GY_OUTCOME_ID_LEN];
    char fingerprint[OCS_GY_OUTCOME_ID_LEN];
    ocs_db_gy_outcome_t pending;
    ocs_db_outcome_rc_t orc;
    int i;

    if (ocs_gy_request_id(cr->imsi, session_id, type,
                cr->invocation_sequence, request_id) != 0)
        return -1;
    if (ocs_gy_request_fingerprint(gy_req, fingerprint) != 0)
        return -1;

    memset(&pending, 0, sizeof(pending));
    ogs_cpystrn(pending.request_id, request_id, sizeof(pending.request_id));
    ogs_cpystrn(pending.fingerprint, fingerprint, sizeof(pending.fingerprint));
    ogs_cpystrn(pending.session_id, session_id, sizeof(pending.session_id));
    ogs_cpystrn(pending.imsi, cr->imsi, sizeof(pending.imsi));
    ogs_cpystrn(pending.apn, cr->dnn, sizeof(pending.apn));
    pending.cc_request_type = type;
    pending.cc_request_number = cr->invocation_sequence;
    pending.group_count = gy_req->count;
    pending.cca_result = cca_result;
    pending.state = 0;

    for (i = 0; i < gy_req->count; i++) {
        if (chf_late_fill_group(&pending.groups[i], &gy_req->groups[i],
                    cr->imsi, session_id, type,
                    cr->invocation_sequence, note) != 0)
            return -1;
        pending.groups[i].result_code = (uint32_t)cca_result;
    }

    if (ocs_fault_test_point("late-outcome-begin"))
        return -1;
    orc = ocs_db_gy_outcome_begin(&pending);
    if (orc == OCS_DB_OUTCOME_EXISTS) {
        ocs_db_gy_outcome_t existing;

        if (ocs_db_gy_outcome_load(request_id, &existing) !=
                OCS_DB_OUTCOME_EXISTS)
            return -1;
        if (strcmp(existing.fingerprint, fingerprint) != 0)
            return -2;
        if (existing.state == 1)
            return 0;
        if (existing.state != 0)
            return -1;
        /* Partial record from an interrupted begin/group/finish: resume it. */
    } else if (orc != OCS_DB_OUTCOME_OK) {
        return -1;
    }

    for (i = 0; i < gy_req->count; i++) {
        if (ocs_fault_test_point("late-outcome-group"))
            return -1;
        if (ocs_db_gy_outcome_store_group(request_id, i,
                    &pending.groups[i]) != OGS_OK)
            return -1;
    }
    if (ocs_fault_test_point("late-outcome-finish"))
        return -1;
    if (ocs_db_gy_outcome_finish(request_id, cca_result, 1) != OGS_OK)
        return -1;
    if (ocs_fault_test_point("late-outcome-after-finish"))
        return -1;
    return 0;
}

static int chf_late_persist_and_refuse(const ocs_chf_request_t *cr,
        const ocs_gy_request_t *gy_req, const char *session_id,
        uint32_t type, const char *note, int *status, const char **cause)
{
    int prc = chf_persist_late_outcome(cr, gy_req, session_id, type,
            note, 5012);

    if (prc == -2) {
        *status = 400;
        *cause = "REQUEST_IDENTITY_CONFLICT";
        return -1;
    }
    if (prc != 0) {
        ogs_error("[ocs-chf] late outcome persistence failed imsi=%s "
                  "session=%s type=%u seq=%u note=%s",
                cr->imsi, session_id, type, cr->invocation_sequence,
                note ? note : "");
        *status = 503;
        *cause = "LATE_USAGE_OUTCOME_PERSIST_FAILED";
        return -1;
    }
    if (!chf_late_outcome_disposition(note, status, cause)) {
        *status = 500;
        *cause = "LATE_OUTCOME_DISPOSITION_FAILED";
    }
    return -1;
}

static cJSON *build_charging_response(const ocs_chf_request_t *cr,
        const ocs_db_gy_outcome_t *outcome, int *authorized)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *units = cJSON_CreateArray();
    int i;

    *authorized = 0;
    if (!root || !units) {
        if (root) cJSON_Delete(root);
        if (units) cJSON_Delete(units);
        return NULL;
    }

    cJSON_AddStringToObject(root, "invocationTimeStamp",
            cr->invocation_timestamp);
    cJSON_AddNumberToObject(root, "invocationSequenceNumber",
            (double)cr->invocation_sequence);
    cJSON_AddItemToObject(root, "multipleUnitInformation", units);

    for (i = 0; i < outcome->group_count; i++) {
        const ocs_db_gy_group_t *g = &outcome->groups[i];
        cJSON *unit = cJSON_CreateObject();

        if (!unit)
            continue;
        cJSON_AddNumberToObject(unit, "ratingGroup",
                (double)g->rating_group);
        cJSON_AddNumberToObject(unit, "resultCode",
                (double)g->result_code);

        if (g->result_code == 2001)
            (*authorized)++;

        /*
         * Granted units are advertised only for a durable reservation: the
         * engine leaves granted_octets at zero when no balance was reserved
         * or when the grant was withheld.
         */
        if (g->result_code == 2001 && g->granted_octets > 0) {
            cJSON *granted = cJSON_CreateObject();

            if (granted) {
                cJSON_AddNumberToObject(granted, "totalVolume",
                        (double)g->granted_octets);
                cJSON_AddItemToObject(unit, "grantedUnit", granted);
            }
        }
        if (g->validity_time > 0)
            cJSON_AddNumberToObject(unit, "validityTime",
                    (double)g->validity_time);
        if (g->final_unit) {
            cJSON *fui = cJSON_CreateObject();

            if (fui) {
                cJSON_AddStringToObject(fui, "finalUnitAction", "TERMINATE");
                cJSON_AddItemToObject(unit, "finalUnitIndication", fui);
            }
        }
        cJSON_AddItemToArray(units, unit);
    }

    return root;
}

static int execute_charging(const ocs_chf_request_t *cr, ocs_chf_op_t op,
        const char *session_id, const char *ref,
        ocs_db_gy_outcome_t *outcome, int *status, const char **cause)
{
    ocs_gy_request_t gy_req;
    uint32_t type;
    bool replay = false;
    char state[24] = "";
    int rc;

    type = op == OCS_CHF_OP_CREATE ? 1 :
           op == OCS_CHF_OP_UPDATE ? 2 : 3;

    if (build_gy_request(cr, &gy_req) != 0) {
        *status = 400;
        *cause = "INVALID_SERVICE_IDENTITY";
        return -1;
    }

    bool have_state = false;

    if (op != OCS_CHF_OP_CREATE) {
        if (ocs_db_get_session_state(session_id, state,
                    sizeof(state)) == OGS_OK) {
            have_state = true;
        }

        if (!have_state) {
            char rid[OCS_GY_OUTCOME_ID_LEN];
            char fp[OCS_GY_OUTCOME_ID_LEN];
            ocs_db_gy_outcome_t existing;
            ocs_db_outcome_rc_t orc;

            if (ocs_gy_request_id(cr->imsi, session_id, type,
                        cr->invocation_sequence, rid) != 0 ||
                ocs_gy_request_fingerprint(&gy_req, fp) != 0) {
                *status = 500;
                *cause = "IDENTITY_DERIVATION_FAILED";
                return -1;
            }
            orc = ocs_db_gy_outcome_load(rid, &existing);
            if (orc == OCS_DB_OUTCOME_ERROR) {
                *status = 500;
                *cause = "OUTCOME_LOOKUP_FAILED";
                return -1;
            }
            if (orc == OCS_DB_OUTCOME_EXISTS) {
                const char *late_note =
                        chf_late_note_from_outcome(&existing);

                if (strcmp(existing.fingerprint, fp) != 0) {
                    *status = 400;
                    *cause = "REQUEST_IDENTITY_CONFLICT";
                    return -1;
                }
                if (late_note) {
                    int late_status = 0;
                    const char *late_cause = NULL;

                    if (existing.state == 1 &&
                        chf_late_outcome_disposition(late_note,
                            &late_status, &late_cause)) {
                        *status = late_status;
                        *cause = late_cause;
                        return -1;
                    }
                    if (existing.state == 0)
                        return chf_late_persist_and_refuse(cr, &gy_req,
                                session_id, type, late_note,
                                status, cause);
                    *status = 500;
                    *cause = "OUTCOME_RECOVERY_REQUIRED";
                    return -1;
                }
                /* Committed/in-progress outcome: let normal replay/resume run. */
            } else {
                uint64_t reported = chf_request_reported_usage(&gy_req);
                const char *note = reported > 0 ?
                    "final_usage_unresolved_after_release" :
                    "resource_missing_zero_tail";

                return chf_late_persist_and_refuse(cr, &gy_req,
                        session_id, type, note, status, cause);
            }
        }

        rc = check_sequence(cr, session_id, &gy_req, type, &replay);
        if (rc == -2) {
            *status = 400;
            *cause = "REQUEST_IDENTITY_CONFLICT";
            return -1;
        }
        if (rc == -3) {
            *status = 400;
            *cause = "STALE_INVOCATION_SEQUENCE_NUMBER";
            return -1;
        }
        if (rc != 0) {
            *status = 500;
            *cause = "SEQUENCE_CHECK_FAILED";
            return -1;
        }

        if (replay) {
            ocs_db_gy_outcome_t existing;
            char request_id[OCS_GY_OUTCOME_ID_LEN];

            if (ocs_gy_request_id(cr->imsi, session_id, type,
                        cr->invocation_sequence, request_id) == 0 &&
                ocs_db_gy_outcome_load(request_id, &existing) ==
                    OCS_DB_OUTCOME_EXISTS) {
                const char *late_note =
                        chf_late_note_from_outcome(&existing);

                if (late_note) {
                    int late_status = 0;
                    const char *late_cause = NULL;

                    if (existing.state == 1 &&
                        chf_late_outcome_disposition(late_note,
                            &late_status, &late_cause)) {
                        *status = late_status;
                        *cause = late_cause;
                        return -1;
                    }
                    if (existing.state == 0)
                        return chf_late_persist_and_refuse(cr, &gy_req,
                                session_id, type, late_note,
                                status, cause);
                    *status = 500;
                    *cause = "OUTCOME_RECOVERY_REQUIRED";
                    return -1;
                }
            }
        }

        /*
         * A released charging data resource accepts only the retransmission
         * of an already committed invocation. A new invocation must never
         * settle or close another operation's accounting.  Late nonzero usage
         * is persisted as an explicit unresolved outcome; late zero usage is
         * recorded as resource closure only, never as settlement success.
         */
        if (have_state && !strcmp(state, "closed") && !replay) {
            uint64_t reported = chf_request_reported_usage(&gy_req);
            const char *note = reported > 0 ?
                "final_usage_unresolved_after_release" :
                "resource_released_zero_tail";

            return chf_late_persist_and_refuse(cr, &gy_req,
                    session_id, type, note, status, cause);
        }
    }

    /*
     * Release owns the whole session: claim it before settling so a
     * concurrent cleanup cannot settle the same reservations. All OCS
     * callbacks run on the event loop, but the claim is also the durable
     * fence for lifecycle scans.
     */
    if (op == OCS_CHF_OP_RELEASE && !strcmp(state, "active") &&
        !replay) {
        /*
         * Release-first recovery: a real SMF has already accepted the
         * original Update and will not replay it.  Before the existing close
         * claim, retire only residual admission tokens whose exact owning
         * UPDATE already has a proven durable successful COMPLETE outcome.
         * Unproven, in-flight or other-owner tokens stay and keep the normal
         * 503 SESSION_HAS_OUTSTANDING_GRANT gate.
         */
        int rrc = ocs_db_recover_completed_renew_admissions(cr->imsi,
                session_id, cr->dnn, NULL);

        if (rrc != OGS_OK) {
            ogs_warn("[ocs-chf] Release recovery pending: session=%s "
                     "cause=%s rc=%d",
                    session_id, "SESSION_HAS_OUTSTANDING_GRANT", rrc);
            *status = 503;
            *cause = "SESSION_HAS_OUTSTANDING_GRANT";
            return -1;
        }
        if (ocs_fault_test_point("completed-renew-before-close-claim")) {
            ogs_warn("[ocs-chf] Release close-claim fault injected: "
                     "session=%s", session_id);
            *status = 503;
            *cause = "SESSION_HAS_OUTSTANDING_GRANT";
            return -1;
        }
        if (ocs_db_claim_session_termination(session_id) != OGS_OK) {
            *status = 503;
            *cause = "SESSION_HAS_OUTSTANDING_GRANT";
            return -1;
        }
    }

    memset(outcome, 0, sizeof(*outcome));
    rc = ocs_gy_execute_multi(&gy_req, cr->imsi, session_id, cr->dnn,
            type, cr->invocation_sequence, outcome);
    if (rc == OCS_GY_EXEC_REPLAY)
        ocs_chf_stats()->replay_total++;
    if (rc == OCS_GY_EXEC_CONFLICT) {
        ocs_chf_stats()->conflict_total++;
        *status = 400;
        *cause = "REQUEST_IDENTITY_CONFLICT";
        return -1;
    }
    if (rc == OCS_GY_EXEC_UNAVAILABLE) {
        *status = 404;
        *cause = "SUBSCRIPTION_OR_TARIFF_NOT_FOUND";
        return -1;
    }
    if (rc == OCS_GY_EXEC_SCHEMA) {
        *status = 503;
        *cause = "USAGE_SCHEMA_UNAVAILABLE";
        return -1;
    }
    if (rc != OCS_GY_EXEC_OK && rc != OCS_GY_EXEC_REPLAY) {
        ocs_db_gy_outcome_t failed;
        char rid[OCS_GY_OUTCOME_ID_LEN];
        int k;

        *status = 500;
        *cause = "CHARGING_EXECUTION_FAILED";
        if (ocs_gy_request_id(cr->imsi, session_id, type,
                    cr->invocation_sequence, rid) == 0 &&
            ocs_db_gy_outcome_load(rid, &failed) == OCS_DB_OUTCOME_EXISTS) {
            for (k = 0; k < failed.group_count; k++) {
                if (!strcmp(failed.groups[k].outcome_note,
                            "unmatched_positive_tail") ||
                    !strcmp(failed.groups[k].outcome_note,
                            "uncovered_overuse")) {
                    *cause = "FINAL_USAGE_UNRESOLVED";
                    break;
                }
                if (!strcmp(failed.groups[k].outcome_note,
                            "settlement_identity_conflict")) {
                    *cause = "FINAL_USAGE_IDENTITY_CONFLICT";
                    break;
                }
            }
        }
        return -1;
    }
    if (outcome->cca_result != 2001) {
        int k;
        *status = 500;
        *cause = "CHARGING_EXECUTION_REFUSED";
        for (k = 0; k < outcome->group_count; k++) {
            if (!strcmp(outcome->groups[k].outcome_note,
                        "unmatched_positive_tail") ||
                !strcmp(outcome->groups[k].outcome_note,
                        "uncovered_overuse")) {
                *cause = "FINAL_USAGE_UNRESOLVED";
                break;
            }
            if (!strcmp(outcome->groups[k].outcome_note,
                        "settlement_identity_conflict")) {
                *cause = "FINAL_USAGE_IDENTITY_CONFLICT";
                break;
            }
        }
        return -1;
    }

    if (op == OCS_CHF_OP_RELEASE) {
        if (ocs_db_settle_remaining_session_reservations(cr->imsi,
                    session_id) != OGS_OK) {
            *status = 500;
            *cause = "REMAINING_RESERVATION_SETTLEMENT_FAILED";
            return -1;
        }
        (void)ocs_db_close_reservations_by_session(session_id);
        if (ocs_db_close_session(session_id, 0) == OCS_DB_CLOSE_ERROR) {
            *status = 500;
            *cause = "CHARGING_SESSION_CLOSE_FAILED";
            return -1;
        }
    }

    return 0;
}

int ocs_chf_dispatch_request(ogs_sbi_request_t *request, void *data)
{
    ogs_sbi_stream_t *stream = ogs_sbi_stream_find_by_id(
            OGS_POINTER_TO_UINT(data));
    ocs_chf_request_t cr;
    ocs_db_gy_outcome_t outcome;
    ocs_chf_op_t op = OCS_CHF_OP_CREATE;
    char ref[OCS_CHF_REF_LEN];
    char session_id[64];
    char location[256];
    const char *cause = NULL;
    const char *ctype;
    int status = 200;
    int authorized = 0;
    chf_dispatch_t target;

    ocs_chf_stats()->requests_total++;

    if (!stream) {
        ogs_error("[ocs-chf] request arrived for a removed stream");
        return OGS_OK;
    }

    if (!ocs_chf_is_enabled()) {
        send_error(stream, 503, "Service Unavailable",
                "CHF SBI service is disabled", "CHF_DISABLED");
        return OGS_OK;
    }

    memset(ref, 0, sizeof(ref));
    target = parse_target(request->h.uri, ref, sizeof(ref), &op);
    if (target == CHF_DISPATCH_NOT_FOUND) {
        ocs_chf_stats()->rejected_total++;
        send_error(stream, 404, "Not Found",
                "Unknown Nchf resource", "RESOURCE_NOT_FOUND");
        return OGS_OK;
    }
    if (!request->h.method || strcmp(request->h.method, "POST") != 0) {
        ocs_chf_stats()->rejected_total++;
        send_problem(stream, 405, "Method Not Allowed",
                "Nchf charging resources only accept POST", "METHOD_NOT_ALLOWED",
                "POST");
        return OGS_OK;
    }

    /*
     * HTTP/2 header names arrive lower-case; the SBI header hash is
     * case-sensitive. Accept the canonical spelling as a fallback for MHD.
     */
    ctype = ogs_sbi_header_get(request->http.headers, "content-type");
    if (!ctype)
        ctype = ogs_sbi_header_get(request->http.headers, "Content-Type");
    if (!ctype || strncmp(ctype, OGS_SBI_CONTENT_JSON_TYPE,
                strlen(OGS_SBI_CONTENT_JSON_TYPE)) != 0) {
        ocs_chf_stats()->rejected_total++;
        send_error(stream, 415, "Unsupported Media Type",
                "Content-Type must be application/json",
                "UNSUPPORTED_MEDIA_TYPE");
        return OGS_OK;
    }

    {
        size_t max = ocs_chf_max_request_bytes();

        if (request->http.content_length > max) {
            ocs_chf_stats()->rejected_total++;
            send_error(stream, 413, "Payload Too Large",
                    "ChargingDataRequest exceeds the configured limit",
                    "REQUEST_TOO_LARGE");
            return OGS_OK;
        }
    }

    if (!request->http.content || request->http.content_length == 0) {
        ocs_chf_stats()->rejected_total++;
        send_error(stream, 400, "Bad Request",
                "ChargingDataRequest body is required", "EMPTY_BODY");
        return OGS_OK;
    }

    if (parse_request_body(request->http.content,
                request->http.content_length, &cr, &cause) != 0) {
        ocs_chf_stats()->rejected_total++;
        send_error(stream, 400, "Bad Request",
                "ChargingDataRequest validation failed", cause);
        return OGS_OK;
    }

    if (!ocs_chf_consumer_allowed(cr.nf_instance_id)) {
        ocs_chf_stats()->rejected_total++;
        ogs_warn("[ocs-chf] consumer not allowed: nf=%s",
                cr.nf_instance_id);
        send_error(stream, 403, "Forbidden",
                "NF consumer is not allowed to charge", "CONSUMER_NOT_ALLOWED");
        return OGS_OK;
    }

    if (op == OCS_CHF_OP_CREATE) {
        if (ocs_chf_charging_ref(&cr, ref) != 0 ||
            ocs_chf_session_id(ref, session_id,
                sizeof(session_id)) != 0) {
            send_error(stream, 500, "Internal Server Error",
                    "Cannot derive the charging data reference",
                    "IDENTITY_DERIVATION_FAILED");
            return OGS_OK;
        }
    } else if (ocs_chf_session_id(ref, session_id,
                sizeof(session_id)) != 0) {
        send_error(stream, 400, "Bad Request",
                "Invalid ChargingDataRef", "INVALID_CHARGING_DATA_REF");
        return OGS_OK;
    }

    if (execute_charging(&cr, op, session_id, ref, &outcome,
                &status, &cause) != 0) {
        ocs_chf_stats()->rejected_total++;
        ogs_error("[ocs-chf] %s refused: supi=%s ref=%s seq=%u cause=%s",
                op == OCS_CHF_OP_CREATE ? "CREATE" :
                op == OCS_CHF_OP_UPDATE ? "UPDATE" : "RELEASE",
                cr.supi, ref, cr.invocation_sequence,
                cause ? cause : "UNKNOWN");
        send_error(stream, status, "Charging Request Refused",
                "The charging request was not executed", cause);
        return OGS_OK;
    }

    if (op == OCS_CHF_OP_RELEASE) {
        ocs_chf_stats()->release_total++;
        /* 204 has no body: the durable outcome is the evidence. */
        send_json(stream, 204, NULL, NULL, NULL, NULL);
        return OGS_OK;
    }

    {
        cJSON *body = build_charging_response(&cr, &outcome, &authorized);

        if (!body) {
            send_error(stream, 500, "Internal Server Error",
                    "Cannot build ChargingDataResponse",
                    "RESPONSE_BUILD_FAILED");
            return OGS_OK;
        }

        if (op == OCS_CHF_OP_CREATE) {
            ocs_chf_stats()->create_total++;
            snprintf(location, sizeof(location),
                    "%s/%s", CHF_API_PREFIX, ref);
            if (authorized == 0) {
                /*
                 * No rating group was authorized, so no charging session was
                 * created. 403 with the per-unit result codes keeps the
                 * financial evidence without pretending a resource exists.
                 */
                send_json(stream, 403, body,
                        OGS_SBI_CONTENT_PROBLEM_TYPE, NULL, NULL);
                cJSON_Delete(body);
                return OGS_OK;
            }
            send_json(stream, 201, body, OGS_SBI_CONTENT_JSON_TYPE,
                    location, NULL);
        } else {
            ocs_chf_stats()->update_total++;
            send_json(stream, 200, body, OGS_SBI_CONTENT_JSON_TYPE,
                    NULL, NULL);
        }
        cJSON_Delete(body);
    }

    return OGS_OK;
}
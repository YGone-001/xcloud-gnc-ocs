/*
 * Protocol-neutral charging identity for the CHF SBI adapter.
 */
#include <stdio.h>
#include <string.h>

#include "ogs-core.h"
#include "ogs-crypt.h"

#include "chf-identity.h"

#define OCS_CHF_NS "nchf-convergedcharging/v3"

static int append_field(char *out, size_t len, size_t *used,
        const char *name, const char *value)
{
    int n;

    n = snprintf(out + *used, len - *used, "%s=%zu:%s|",
            name, value ? strlen(value) : 0, value ? value : "");
    if (n < 0 || (size_t)n >= len - *used)
        return -1;
    *used += (size_t)n;
    return 0;
}

static int append_u32_field(char *out, size_t len, size_t *used,
        const char *name, uint32_t value, bool present)
{
    char buf[32];

    if (!present)
        return append_field(out, len, used, name, "-");
    snprintf(buf, sizeof(buf), "%u", value);
    return append_field(out, len, used, name, buf);
}

static int append_u64_field(char *out, size_t len, size_t *used,
        const char *name, uint64_t value, bool present)
{
    char buf[32];

    if (!present)
        return append_field(out, len, used, name, "-");
    snprintf(buf, sizeof(buf), "%llu", (unsigned long long)value);
    return append_field(out, len, used, name, buf);
}

static void sha256_hex(const char *canonical, char out[OCS_CHF_HASH_LEN])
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
}

int ocs_chf_supi_to_imsi(const char *supi, char *imsi, size_t len)
{
    const char *digits;
    size_t n, i;

    if (!supi || !imsi || len == 0)
        return -1;

    if (strncmp(supi, "imsi-", 5) != 0)
        return -1;
    digits = supi + 5;
    n = strlen(digits);
    if (n < 5 || n > 15)
        return -1;
    for (i = 0; i < n; i++) {
        if (digits[i] < '0' || digits[i] > '9')
            return -1;
    }
    if (n + 1 > len)
        return -1;
    memcpy(imsi, digits, n + 1);
    return 0;
}

int ocs_chf_canonical(const ocs_chf_request_t *req, ocs_chf_op_t op,
        char *out, size_t len)
{
    char opbuf[16];
    char sstbuf[8];
    size_t used = 0;
    int i;

    static const char *op_name[] = { "create", "update", "release" };

    if (!req || !out || len == 0 || op > OCS_CHF_OP_RELEASE)
        return -1;

    snprintf(opbuf, sizeof(opbuf), "%s", op_name[op]);
    out[0] = '\0';

    if (append_field(out, len, &used, "ns", OCS_CHF_NS) != 0 ||
        append_field(out, len, &used, "op", opbuf) != 0 ||
        append_field(out, len, &used, "supi", req->supi) != 0 ||
        append_field(out, len, &used, "nf", req->nf_instance_id) != 0 ||
        append_field(out, len, &used, "fn", req->node_functionality) != 0 ||
        append_field(out, len, &used, "pdu", req->pdu_session_id) != 0 ||
        append_field(out, len, &used, "chg", req->charging_id) != 0 ||
        append_field(out, len, &used, "dnn", req->dnn) != 0)
        return -1;

    if (req->snssai_present) {
        snprintf(sstbuf, sizeof(sstbuf), "%u", (unsigned)req->sst);
        if (append_field(out, len, &used, "sst", sstbuf) != 0 ||
            append_field(out, len, &used, "sd",
                req->sd[0] ? req->sd : "-") != 0)
            return -1;
    } else {
        if (append_field(out, len, &used, "sst", "-") != 0 ||
            append_field(out, len, &used, "sd", "-") != 0)
            return -1;
    }

    if (append_u32_field(out, len, &used, "seq",
                req->invocation_sequence, true) != 0)
        return -1;

    /*
     * The Create identity also carries the invocation timestamp: a new PDU
     * session that happens to reuse every other field must not replay an old
     * grant. Retransmissions repeat the timestamp by contract.
     */
    if (op == OCS_CHF_OP_CREATE &&
        append_field(out, len, &used, "ts", req->invocation_timestamp) != 0)
        return -1;

    for (i = 0; i < req->service_count; i++) {
        if (append_u32_field(out, len, &used, "rg",
                    req->services[i].rating_group,
                    req->services[i].rating_group_present) != 0 ||
            append_u64_field(out, len, &used, "rq",
                    req->services[i].requested_octets,
                    req->services[i].requested_present) != 0 ||
            append_u64_field(out, len, &used, "us",
                    req->services[i].used_octets,
                    req->services[i].used_present) != 0)
            return -1;
    }

    return 0;
}

int ocs_chf_charging_ref(const ocs_chf_request_t *req,
        char out[OCS_CHF_REF_LEN])
{
    ocs_chf_request_t identity;
    char canonical[2048];
    char digest[OCS_CHF_HASH_LEN];

    if (!req || !out)
        return -1;

    /*
     * The reference identifies the charging session, not the units of one
     * request. Excluding the per-service usage makes a retransmission with the
     * same body return the same reference and a changed body a payload
     * conflict, instead of silently creating a second session.
     */
    identity = *req;
    identity.service_count = 0;
    if (ocs_chf_canonical(&identity, OCS_CHF_OP_CREATE,
                canonical, sizeof(canonical)) != 0)
        return -1;
    sha256_hex(canonical, digest);
    memcpy(out, digest, 32);
    out[32] = '\0';
    return 0;
}

int ocs_chf_session_id(const char *ref, char *out, size_t len)
{
    if (!ref || !out)
        return -1;
    if (strlen(ref) != 32)
        return -1;
    if (len < 5 || snprintf(out, len, "chf-%s", ref) >= (int)len)
        return -1;
    return 0;
}

int ocs_chf_u64_add(uint64_t a, uint64_t b, uint64_t *out)
{
    if (!out)
        return -1;
    if (UINT64_MAX - a < b)
        return -1;
    *out = a + b;
    return 0;
}

int ocs_chf_u64_to_i64(uint64_t value, int64_t *out)
{
    if (!out || value > (uint64_t)INT64_MAX)
        return -1;
    *out = (int64_t)value;
    return 0;
}
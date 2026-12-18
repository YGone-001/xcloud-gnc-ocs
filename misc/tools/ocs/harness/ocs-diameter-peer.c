/*
 * ocs-diameter-peer — synthetic Gy peer used by the isolated integration suite.
 *
 * Transport model (see reports/SYNTHETIC-DIAMETER-GY-INTEGRATION-CLOSURE-*):
 *   - the isolated OCS is the TCP initiator (ConnectPeer in its generated config);
 *   - this program is the TCP responder (listening on a verified loopback port);
 *   - once the OCS connection is OPEN this program initiates CCR-I/U/T over it.
 *
 * The program never touches a production peer: it only accepts the exact OCS
 * Identity passed on the command line and only over plaintext loopback.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <getopt.h>
#include <pthread.h>
#include <netdb.h>
#include <netinet/in.h>
#include <freeDiameter/freeDiameter-host.h>
#include <freeDiameter/libfdproto.h>
#include <freeDiameter/libfdcore.h>

#define MAX_UPDATES 16
#define MAX_MSCC 16
#define MAX_MSCC_LISTS 8
#define SEND_TIMEOUT_SEC 30

typedef struct {
    int rg_present;
    uint32_t rg;
    int si_present;
    uint32_t si;
    uint64_t requested;
    uint64_t used;
} mscc_spec_t;

enum used_form {
    FORM_TOTAL = 0,
    FORM_INPUT,
    FORM_OUTPUT,
    FORM_BOTH,
    FORM_TOTAL_AND_INPUT,
    FORM_CONFLICT,      /* total != input + output; total must win */
    FORM_ZERO_TOTAL,    /* total = 0 with a non-zero input counter */
    FORM_OVERFLOW,      /* input + output wraps uint64 */
};

typedef struct {
    const char *conf;
    const char *ocs_id;
    const char *ocs_realm;
    const char *imsi;
    const char *apn;
    const char *session;
    const char *service_context;
    uint64_t requested;
    uint64_t updates[MAX_UPDATES];
    int update_count;
    uint64_t terminate_used;
    enum used_form form;
    enum used_form terminate_form;
    int terminate_form_set;
    int duplicate_update;
    int duplicate_terminate;
    int debug;
    int skip_initial;
    int skip_terminate;
    uint32_t expect_initial;
    uint32_t expect_update;
    uint32_t expect_terminate;
    uint32_t rating_group;
    uint32_t service_identifier;
    int omit_rating_group;
    int omit_service_identifier;
    mscc_spec_t mscc[MAX_MSCC];
    int mscc_count;
    mscc_spec_t mscc_u[MAX_MSCC_LISTS][MAX_MSCC];
    int mscc_u_count[MAX_MSCC_LISTS];
    int mscc_u_lists;
    mscc_spec_t mscc_t[MAX_MSCC];
    int mscc_t_count;
    int no_mscc;
    int no_mscc_u;
    int no_mscc_t;
    int replay_update_after_terminate;
    int start_number;
    int start_number_set;
    int expect_groups;
    int unit_time;          /* Ro voice: CC-Time instead of octets */
    int event_mode;         /* Ro SMS: a single CCR-E instead of I/U/T */
    int duplicate_event;    /* replay the same CCR-E (same request number) */
} opts_t;

static opts_t opt;

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int answered;
static uint32_t last_result;
static uint64_t last_granted;
static int last_has_gsu;
static int last_group_count;
static char last_error[256];

static void peer_log(int level, const char *format, va_list ap)
{
    if (!opt.debug && level > FD_LOG_ERROR)
        return;
    vfprintf(stderr, format, ap);
    fprintf(stderr, "\n");
}

static struct dict_object *dict_avp(const char *name)
{
    struct dict_object *o = NULL;

    /*
     * 3GPP AVPs live under vendor 10415, so AVP_BY_NAME (vendor 0 only)
     * cannot find them. Fall back to the all-vendors lookup.
     */
    if (fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, name,
                &o, ENOENT) != 0 || !o) {
        o = NULL;
        if (fd_dict_search(fd_g_config->cnf_dict, DICT_AVP,
                    AVP_BY_NAME_ALL_VENDORS, name, &o, ENOENT) != 0 || !o) {
            fprintf(stderr, "dictionary: AVP %s not found\n", name);
            return NULL;
        }
    }
    return o;
}

static int avp_add_str(struct msg *msg, struct avp *parent, const char *name,
        const char *value)
{
    struct avp *avp = NULL;
    union avp_value val;
    struct dict_object *o = dict_avp(name);

    if (!o) return -1;
    memset(&val, 0, sizeof(val));
    val.os.data = (uint8_t *)value;
    val.os.len = strlen(value);
    if (fd_msg_avp_new(o, 0, &avp) != 0) return -1;
    if (fd_msg_avp_setvalue(avp, &val) != 0) return -1;
    return fd_msg_avp_add(parent ? (msg_or_avp *)parent : (msg_or_avp *)msg,
            MSG_BRW_LAST_CHILD, avp);
}

static int avp_add_i32(struct msg *msg, struct avp *parent, const char *name,
        int32_t value)
{
    struct avp *avp = NULL;
    union avp_value val;
    struct dict_object *o = dict_avp(name);

    if (!o) return -1;
    memset(&val, 0, sizeof(val));
    val.i32 = value;
    if (fd_msg_avp_new(o, 0, &avp) != 0) return -1;
    if (fd_msg_avp_setvalue(avp, &val) != 0) return -1;
    return fd_msg_avp_add(parent ? (msg_or_avp *)parent : (msg_or_avp *)msg,
            MSG_BRW_LAST_CHILD, avp);
}

static int avp_add_u32(struct msg *msg, struct avp *parent, const char *name,
        uint32_t value)
{
    struct avp *avp = NULL;
    union avp_value val;
    struct dict_object *o = dict_avp(name);

    if (!o) return -1;
    memset(&val, 0, sizeof(val));
    val.u32 = value;
    if (fd_msg_avp_new(o, 0, &avp) != 0) return -1;
    if (fd_msg_avp_setvalue(avp, &val) != 0) return -1;
    return fd_msg_avp_add(parent ? (msg_or_avp *)parent : (msg_or_avp *)msg,
            MSG_BRW_LAST_CHILD, avp);
}

static int avp_add_u64(struct msg *msg, struct avp *parent, const char *name,
        uint64_t value)
{
    struct avp *avp = NULL;
    union avp_value val;
    struct dict_object *o = dict_avp(name);

    if (!o) return -1;
    memset(&val, 0, sizeof(val));
    val.u64 = value;
    if (fd_msg_avp_new(o, 0, &avp) != 0) return -1;
    if (fd_msg_avp_setvalue(avp, &val) != 0) return -1;
    return fd_msg_avp_add(parent ? (msg_or_avp *)parent : (msg_or_avp *)msg,
            MSG_BRW_LAST_CHILD, avp);
}

static int used_unit_add(struct avp *utu, uint64_t value, enum used_form form)
{
    switch (form) {
    case FORM_TOTAL:
        return avp_add_u64(NULL, utu, "CC-Total-Octets", value);
    case FORM_INPUT:
        return avp_add_u64(NULL, utu, "CC-Input-Octets", value);
    case FORM_OUTPUT:
        return avp_add_u64(NULL, utu, "CC-Output-Octets", value);
    case FORM_BOTH: {
        uint64_t half = value / 2;
        uint64_t rest = value - half;
        if (avp_add_u64(NULL, utu, "CC-Input-Octets", half) != 0) return -1;
        return avp_add_u64(NULL, utu, "CC-Output-Octets", rest);
    }
    case FORM_TOTAL_AND_INPUT:
        if (avp_add_u64(NULL, utu, "CC-Total-Octets", value) != 0) return -1;
        return avp_add_u64(NULL, utu, "CC-Input-Octets", value);
    case FORM_CONFLICT:
        /* Deliberately contradictory: the total is authoritative. */
        if (avp_add_u64(NULL, utu, "CC-Total-Octets", value) != 0) return -1;
        return avp_add_u64(NULL, utu, "CC-Input-Octets", value / 6);
    case FORM_ZERO_TOTAL:
        /* Malformed encoding seen in the field: zero total, real counters. */
        if (avp_add_u64(NULL, utu, "CC-Total-Octets", 0) != 0) return -1;
        return avp_add_u64(NULL, utu, "CC-Input-Octets", value);
    case FORM_OVERFLOW:
        if (avp_add_u64(NULL, utu, "CC-Input-Octets",
                    UINT64_MAX) != 0) return -1;
        return avp_add_u64(NULL, utu, "CC-Output-Octets", 1);
    }
    return -1;
}

/* Requested units: octets for Gy, CC-Time for Ro voice. */
static int requested_unit_add(struct avp *unit, uint64_t value, int time_based)
{
    if (time_based) {
        if (value > UINT32_MAX) return -1;
        return avp_add_u32(NULL, unit, "CC-Time", (uint32_t)value);
    }
    return avp_add_u64(NULL, unit, "CC-Total-Octets", value);
}

static int used_unit_add_kind(struct avp *unit, uint64_t value,
        enum used_form form, int time_based)
{
    if (time_based) {
        if (value > UINT32_MAX) return -1;
        return avp_add_u32(NULL, unit, "CC-Time", (uint32_t)value);
    }
    return used_unit_add(unit, value, form);
}

static void answer_cb(void *data, struct msg **msg)
{
    struct avp *avp = NULL;
    struct avp_hdr *hdr = NULL;

    (void)data;

    pthread_mutex_lock(&mtx);
    last_result = 0;
    last_granted = 0;
    last_has_gsu = 0;
    last_error[0] = '\0';

    if (msg && *msg) {
        if (fd_msg_search_avp(*msg, dict_avp("Result-Code"), &avp) == 0 &&
            avp && fd_msg_avp_hdr(avp, &hdr) == 0 && hdr &&
            hdr->avp_value)
            last_result = hdr->avp_value->u32;

        if (fd_msg_search_avp(*msg, dict_avp("Error-Message"), &avp) == 0 &&
            avp && fd_msg_avp_hdr(avp, &hdr) == 0 && hdr &&
            hdr->avp_value) {
            size_t n = hdr->avp_value->os.len;
            if (n >= sizeof(last_error))
                n = sizeof(last_error) - 1;
            memcpy(last_error, hdr->avp_value->os.data, n);
            last_error[n] = '\0';
        }

        {
            struct dict_object *mscc_obj =
                    dict_avp("Multiple-Services-Credit-Control");
            struct avp *cur = NULL;
            int idx = 0;

            last_group_count = 0;
            if (mscc_obj &&
                fd_msg_browse(*msg, MSG_BRW_FIRST_CHILD, &cur, NULL) == 0) {
                while (cur) {
                    struct dict_object *model = NULL;
                    struct avp *next = NULL;

                    if (fd_msg_model(cur, &model) == 0 &&
                        model == mscc_obj) {
                        struct avp *rg = NULL, *si = NULL, *rc = NULL;
                        struct avp *gsu = NULL;
                        long rg_val = -1, si_val = -1;
                        uint32_t group_result = 0;
                        uint64_t group_grant = 0;
                        int group_gsu = 0;

                        if (fd_msg_search_avp(cur, dict_avp("Rating-Group"),
                                    &rg) == 0 && rg &&
                            fd_msg_avp_hdr(rg, &hdr) == 0 && hdr &&
                            hdr->avp_value)
                            rg_val = (long)hdr->avp_value->u32;
                        if (fd_msg_search_avp(cur,
                                    dict_avp("Service-Identifier"), &si) == 0 &&
                            si && fd_msg_avp_hdr(si, &hdr) == 0 && hdr &&
                            hdr->avp_value)
                            si_val = (long)hdr->avp_value->u32;
                        if (fd_msg_search_avp(cur, dict_avp("Result-Code"),
                                    &rc) == 0 && rc &&
                            fd_msg_avp_hdr(rc, &hdr) == 0 && hdr &&
                            hdr->avp_value)
                            group_result = hdr->avp_value->u32;
                        if (fd_msg_search_avp(cur,
                                    dict_avp("Granted-Service-Unit"),
                                    &gsu) == 0 && gsu) {
                            struct avp *oct = NULL;

                            group_gsu = 1;
                            if (fd_msg_search_avp(gsu,
                                        dict_avp("CC-Total-Octets"), &oct) == 0 &&
                                oct && fd_msg_avp_hdr(oct, &hdr) == 0 &&
                                hdr && hdr->avp_value)
                                group_grant = hdr->avp_value->u64;
                            else if (fd_msg_search_avp(gsu,
                                        dict_avp("CC-Time"), &oct) == 0 &&
                                oct && fd_msg_avp_hdr(oct, &hdr) == 0 &&
                                hdr && hdr->avp_value)
                                group_grant = hdr->avp_value->u32;
                        }

                        printf("GROUP idx=%d rg=%ld si=%ld result=%u "
                               "granted=%llu gsu=%d\n",
                                idx, rg_val, si_val, group_result,
                                (unsigned long long)group_grant, group_gsu);
                        fflush(stdout);

                        if (idx == 0) {
                            last_has_gsu = group_gsu;
                            last_granted = group_grant;
                        }
                        idx++;
                    }

                    if (fd_msg_browse(cur, MSG_BRW_NEXT, &next, NULL) != 0 ||
                        !next)
                        break;
                    cur = next;
                }
            }
            last_group_count = idx;
        }
        fd_msg_free(*msg);
        *msg = NULL;
    }
    answered = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mtx);
}

static int send_ccr(const char *step, int type, int number, uint64_t value,
        enum used_form form, uint32_t expect,
        const mscc_spec_t *specs, int spec_count, int no_mscc)
{
    struct msg *msg = NULL;
    struct msg_hdr *mh = NULL;
    struct dict_object *cmd = NULL;
    struct avp *sub = NULL, *si = NULL, *psi = NULL;
    uint32_t result;
    uint64_t granted;
    int has_gsu;
    int rc;
    int i;

    if (fd_dict_search(fd_g_config->cnf_dict, DICT_COMMAND, CMD_BY_NAME,
                "Credit-Control-Request", &cmd, ENOENT) != 0 || !cmd) {
        fprintf(stderr, "dictionary: CCR command not found\n");
        return -1;
    }

    if (fd_msg_new(cmd, 0, &msg) != 0) {
        fprintf(stderr, "%s: cannot allocate CCR\n", step);
        return -1;
    }
    if (fd_msg_hdr(msg, &mh) != 0 || !mh) {
        fd_msg_free(msg);
        return -1;
    }
    mh->msg_appl = 4;      /* Diameter Credit-Control */

    /*
     * Session-Id is a FIXED_HEAD AVP in the DCCA command model: it must be the
     * first AVP of the message. fd_msg_add_origin() inserts Origin-Host first,
     * so the Session-Id has to be attached before it or every CCR is rejected
     * with "AVP was not in its fixed position".
     */
    if (avp_add_str(msg, NULL, "Session-Id", opt.session) != 0 ||
        fd_msg_add_origin(msg, 1) != 0 ||
        avp_add_str(msg, NULL, "Destination-Realm", opt.ocs_realm) != 0 ||
        avp_add_str(msg, NULL, "Destination-Host", opt.ocs_id) != 0 ||
        avp_add_u32(msg, NULL, "Auth-Application-Id", 4) != 0 ||
        avp_add_str(msg, NULL, "Service-Context-Id", opt.service_context) != 0 ||
        avp_add_i32(msg, NULL, "CC-Request-Type", type) != 0 ||
        avp_add_u32(msg, NULL, "CC-Request-Number", (uint32_t)number) != 0) {
        fprintf(stderr, "%s: cannot build CCR headers\n", step);
        fd_msg_free(msg);
        return -1;
    }

    if (fd_msg_avp_new(dict_avp("Subscription-Id"), 0, &sub) != 0 ||
        avp_add_i32(NULL, sub, "Subscription-Id-Type", 1) != 0 ||
        avp_add_str(NULL, sub, "Subscription-Id-Data", opt.imsi) != 0 ||
        fd_msg_avp_add(msg, MSG_BRW_LAST_CHILD, sub) != 0) {
        fprintf(stderr, "%s: cannot build Subscription-Id\n", step);
        fd_msg_free(msg);
        return -1;
    }

    if (fd_msg_avp_new(dict_avp("Service-Information"), 0, &si) != 0 ||
        fd_msg_avp_new(dict_avp("PS-Information"), 0, &psi) != 0 ||
        avp_add_str(NULL, psi, "Called-Station-Id", opt.apn) != 0 ||
        fd_msg_avp_add(si, MSG_BRW_LAST_CHILD, psi) != 0 ||
        fd_msg_avp_add(msg, MSG_BRW_LAST_CHILD, si) != 0) {
        fprintf(stderr, "%s: cannot build Service-Information\n", step);
        fd_msg_free(msg);
        return -1;
    }

    if (no_mscc) {
        /*
         * Session-level request: the unit AVPs live directly in the CCR and
         * no Multiple-Services-Credit-Control group is emitted.
         */
        struct avp *unit = NULL;

        if (fd_msg_avp_new(dict_avp(type == 1 ? "Requested-Service-Unit" :
                        "Used-Service-Unit"), 0, &unit) != 0) {
            fprintf(stderr, "%s: cannot build message-level unit\n", step);
            fd_msg_free(msg);
            return -1;
        }
        if (type == 1) {
            if (requested_unit_add(unit, opt.requested,
                        opt.unit_time) != 0) {
                fprintf(stderr, "%s: cannot add requested units\n", step);
                fd_msg_free(msg);
                return -1;
            }
        } else if (type == 4) {
            /* SMS event charging carries no requested/used unit. */
        } else if (used_unit_add_kind(unit, value, form,
                    opt.unit_time) != 0) {
            fprintf(stderr, "%s: cannot add used units\n", step);
            fd_msg_free(msg);
            return -1;
        }
        if (fd_msg_avp_add(msg, MSG_BRW_LAST_CHILD, unit) != 0) {
            fprintf(stderr, "%s: cannot attach message-level unit\n", step);
            fd_msg_free(msg);
            return -1;
        }
    } else {
        int groups = spec_count > 0 ? spec_count : 1;
        int g;

        for (g = 0; g < groups; g++) {
            mscc_spec_t spec;
            struct avp *mscc = NULL, *unit = NULL;

            if (spec_count > 0) {
                spec = specs[g];
            } else {
                memset(&spec, 0, sizeof(spec));
                spec.rg_present = !opt.omit_rating_group;
                spec.rg = opt.rating_group;
                spec.si_present = !opt.omit_service_identifier;
                spec.si = opt.service_identifier;
                spec.requested = opt.requested;
                spec.used = value;
            }

            if (fd_msg_avp_new(dict_avp(
                        "Multiple-Services-Credit-Control"), 0,
                        &mscc) != 0) {
                fprintf(stderr, "%s: cannot build MSCC %d\n", step, g);
                fd_msg_free(msg);
                return -1;
            }
            if (spec.rg_present &&
                avp_add_u32(NULL, mscc, "Rating-Group", spec.rg) != 0) {
                fprintf(stderr, "%s: cannot add Rating-Group %d\n", step, g);
                fd_msg_free(msg);
                return -1;
            }
            if (spec.si_present &&
                avp_add_u32(NULL, mscc, "Service-Identifier",
                        spec.si) != 0) {
                fprintf(stderr, "%s: cannot add Service-Identifier %d\n",
                        step, g);
                fd_msg_free(msg);
                return -1;
            }

            if (type == 1) {
                if (fd_msg_avp_new(dict_avp("Requested-Service-Unit"), 0,
                            &unit) != 0 ||
                    requested_unit_add(unit, spec.requested,
                            opt.unit_time) != 0 ||
                    fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, unit) != 0) {
                    fprintf(stderr, "%s: cannot build Requested-Service-Unit "
                            "%d\n", step, g);
                    fd_msg_free(msg);
                    return -1;
                }
            } else if (type == 4) {
                /* SMS event charging carries no requested/used unit. */
            } else {
                if (fd_msg_avp_new(dict_avp("Used-Service-Unit"), 0,
                            &unit) != 0 ||
                    used_unit_add_kind(unit, spec.used, form,
                            opt.unit_time) != 0 ||
                    fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, unit) != 0) {
                    fprintf(stderr, "%s: cannot build Used-Service-Unit "
                            "%d\n", step, g);
                    fd_msg_free(msg);
                    return -1;
                }
            }

            if (fd_msg_avp_add(msg, MSG_BRW_LAST_CHILD, mscc) != 0) {
                fprintf(stderr, "%s: cannot attach MSCC %d\n", step, g);
                fd_msg_free(msg);
                return -1;
            }
        }
    }

    pthread_mutex_lock(&mtx);
    answered = 0;
    pthread_mutex_unlock(&mtx);

    rc = fd_msg_send(&msg, answer_cb, NULL);
    if (rc != 0) {
        fprintf(stderr, "%s: fd_msg_send failed rc=%d\n", step, rc);
        return -1;
    }

    pthread_mutex_lock(&mtx);
    for (i = 0; i < SEND_TIMEOUT_SEC && !answered; i++) {
        struct timespec ts;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;
        pthread_cond_timedwait(&cv, &mtx, &ts);
    }
    if (!answered) {
        pthread_mutex_unlock(&mtx);
        fprintf(stderr, "%s: timeout waiting for the answer\n", step);
        return -1;
    }
    result = last_result;
    granted = last_granted;
    has_gsu = last_has_gsu;
    {
        char err[sizeof(last_error)];
        snprintf(err, sizeof(err), "%s", last_error);
        pthread_mutex_unlock(&mtx);
        if (err[0])
            fprintf(stderr, "%s: CCA error-message: %s\n", step, err);
    }

    printf("RESULT %s result=%u granted=%llu gsu=%d groups=%d\n", step,
            result, (unsigned long long)granted, has_gsu, last_group_count);
    fflush(stdout);

    /* CCA-T carries no MSCC: the group expectation applies to I and U only. */
    if (opt.expect_groups > 0 && type != 3 &&
        last_group_count != opt.expect_groups) {
        fprintf(stderr, "%s: expected %d answer groups, got %d\n", step,
                opt.expect_groups, last_group_count);
        return 1;
    }

    if (result != expect) {
        fprintf(stderr, "%s: expected result %u, got %u\n", step, expect,
                result);
        return 1;
    }
    return 0;
}

static const char *expected_ocs_id;

static int validate_ocs(struct peer_info *info, int *auth,
        int (**cb2)(struct peer_info *))
{
    *cb2 = NULL;

    if (!info || !info->pi_diamid) {
        *auth = -1;
        return 0;
    }
    if (strcmp(info->pi_diamid, expected_ocs_id) != 0) {
        fprintf(stderr, "validator: rejected unexpected peer '%s'\n",
                info->pi_diamid);
        *auth = -1;
        return 0;
    }

    /*
     * Plaintext is allowed only for this explicitly named test peer and only
     * because the whole exchange runs on verified loopback. No production
     * admission policy is changed anywhere.
     */
    info->config.pic_flags.sec |= PI_SEC_NONE;
    info->config.pic_flags.pro3 = PI_P3_IP;
    *auth = 1;
    return 0;
}

static int wait_for_open_peer(void)
{
    int i;

    for (i = 0; i < 300; i++) {
        struct peer_hdr *p = NULL;
        int state;

        if (fd_peer_getbyid((DiamId_t)opt.ocs_id, strlen(opt.ocs_id), 0,
                    &p) == 0 && p) {
            state = fd_peer_get_state(p);
            if (opt.debug)
                fprintf(stderr, "peer %s state=%d (%s)\n", opt.ocs_id, state,
                        STATE_STR(state));
            if (state == STATE_OPEN)
                return 0;
        }
        usleep(100000);
    }
    return -1;
}

static uint64_t parse_u64(const char *s, const char *what)
{
    char *end = NULL;
    unsigned long long v;

    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        fprintf(stderr, "invalid %s: '%s'\n", what, s);
        exit(64);
    }
    return (uint64_t)v;
}

/* Parse "rg:si:requested:used"; "x" means the identifier is absent. */
static void parse_mscc_spec(const char *arg, mscc_spec_t *m)
{
    char *copy = strdup(arg);
    char *parts[4] = { NULL, NULL, NULL, NULL };
    char *p = copy;
    int n = 0;

    if (!copy) {
        fprintf(stderr, "out of memory\n");
        exit(64);
    }
    memset(m, 0, sizeof(*m));
    while (n < 4) {
        parts[n++] = p;
        p = strchr(p, ':');
        if (!p)
            break;
        *p++ = 0;
    }
    if (n != 4) {
        fprintf(stderr, "invalid mscc spec '%s'\n", arg);
        free(copy);
        exit(64);
    }
    if (!strcmp(parts[0], "x"))
        m->rg_present = 0;
    else {
        m->rg_present = 1;
        m->rg = (uint32_t)parse_u64(parts[0], "mscc rg");
    }
    if (!strcmp(parts[1], "x"))
        m->si_present = 0;
    else {
        m->si_present = 1;
        m->si = (uint32_t)parse_u64(parts[1], "mscc si");
    }
    m->requested = parse_u64(parts[2], "mscc requested");
    m->used = parse_u64(parts[3], "mscc used");
    free(copy);
}

static void usage(const char *argv0)
{
    fprintf(stderr,
        "usage: %s --conf FILE --ocs-id ID --ocs-realm REALM --imsi IMSI\n"
        "          --apn APN --session SID --requested N\n"
        "          [--update-used N]... [--terminate-used N]\n"
        "          [--used-form total|input|output|both|total+input]\n"
        "          [--duplicate-update] [--duplicate-terminate]\n"
        "          [--skip-initial] [--debug]\n"
        "          [--mscc rg:si:requested:used]... [--mscc-u ...]...\n"
        "          [--mscc-t ...]... [--mscc-u-list]\n"
        "          [--no-mscc] [--no-mscc-u] [--no-mscc-t]\n"
        "          [--start-number N] [--replay-update-after-terminate]\n"
        "          [--service-context ID] [--unit time|octets]\n"
        "          [--event] [--duplicate-event]\n", argv0);
}

int main(int argc, char **argv)
{
    static struct option long_opts[] = {
        { "conf",            required_argument, NULL, 'c' },
        { "ocs-id",          required_argument, NULL, 'i' },
        { "ocs-realm",       required_argument, NULL, 'r' },
        { "imsi",            required_argument, NULL, 'm' },
        { "apn",             required_argument, NULL, 'a' },
        { "session",         required_argument, NULL, 's' },
        { "requested",       required_argument, NULL, 'q' },
        { "update-used",     required_argument, NULL, 'u' },
        { "terminate-used",  required_argument, NULL, 't' },
        { "used-form",       required_argument, NULL, 'f' },
        { "terminate-form",  required_argument, NULL, 'F' },
        { "duplicate-update",  no_argument, NULL, 'U' },
        { "duplicate-terminate", no_argument, NULL, 'T' },
        { "replay-update-after-terminate", no_argument, NULL, 1005 },
        { "start-number",    required_argument, NULL, 1007 },
        { "skip-initial",    no_argument, NULL, 'S' },
        { "skip-terminate",  no_argument, NULL, 'X' },
        { "expect-initial",  required_argument, NULL, 'I' },
        { "expect-update",   required_argument, NULL, 'P' },
        { "expect-terminate", required_argument, NULL, 'Q' },
        { "mscc",            required_argument, NULL, 'M' },
        { "mscc-u",          required_argument, NULL, 1000 },
        { "mscc-t",          required_argument, NULL, 1001 },
        { "no-mscc",         no_argument,       NULL, 1002 },
        { "no-mscc-u",       no_argument,       NULL, 1003 },
        { "no-mscc-t",       no_argument,       NULL, 1004 },
        { "mscc-u-list",     no_argument,       NULL, 1006 },
        { "expect-groups",   required_argument, NULL, 'K' },
        { "rating-group",    required_argument, NULL, 'g' },
        { "service-identifier", required_argument, NULL, 'n' },
        { "omit-rating-group", no_argument, NULL, 'G' },
        { "omit-service-identifier", no_argument, NULL, 'N' },
        { "service-context", required_argument, NULL, 1010 },
        { "unit",            required_argument, NULL, 1011 },
        { "event",           no_argument,       NULL, 1012 },
        { "duplicate-event", no_argument,       NULL, 1013 },
        { "debug",           no_argument, NULL, 'd' },
        { "help",            no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };
    int c;
    int rc = 0;
    int number = 0;
    int i;
    int last_u_number = -1;
    uint64_t last_u_value = 0;
    const mscc_spec_t *last_u_specs = NULL;
    int last_u_count = 0;
    int last_u_no_mscc = 0;

    memset(&opt, 0, sizeof(opt));
    opt.apn = "internet";
    /*
     * PS charging context. The IMS context (32260@3gpp.org) makes the OCS
     * dispatch this CCR to the Ro voice handler, so it must not be reused.
     */
    opt.service_context = "32251@3gpp.org";
    opt.rating_group = 1001;
    opt.service_identifier = 1;
    opt.expect_initial = 2001;
    opt.expect_update = 2001;
    opt.expect_terminate = 2001;
    opt.terminate_form = FORM_TOTAL;
    opt.terminate_form_set = 0;

    while ((c = getopt_long(argc, argv,
                    "c:i:r:m:a:s:q:u:t:f:F:I:P:Q:g:n:M:K:GNUTSXdh",
                    long_opts, NULL)) != -1) {
        switch (c) {
        case 'c': opt.conf = optarg; break;
        case 'i': opt.ocs_id = optarg; break;
        case 'r': opt.ocs_realm = optarg; break;
        case 'm': opt.imsi = optarg; break;
        case 'a': opt.apn = optarg; break;
        case 's': opt.session = optarg; break;
        case 'q': opt.requested = parse_u64(optarg, "requested"); break;
        case 1010: opt.service_context = optarg; break;
        case 1011:
            if (!strcmp(optarg, "time")) {
                opt.unit_time = 1;
            } else if (!strcmp(optarg, "octets")) {
                opt.unit_time = 0;
            } else {
                fprintf(stderr, "unknown --unit '%s'\n", optarg);
                return 64;
            }
            break;
        case 1012: opt.event_mode = 1; break;
        case 1013: opt.event_mode = 1; opt.duplicate_event = 1; break;
        case 'u':
            if (opt.update_count >= MAX_UPDATES) {
                fprintf(stderr, "too many --update-used values\n");
                return 64;
            }
            opt.updates[opt.update_count++] =
                    parse_u64(optarg, "update-used");
            break;
        case 't': opt.terminate_used = parse_u64(optarg, "terminate-used");
            break;
        case 'f':
            if (!strcmp(optarg, "total")) opt.form = FORM_TOTAL;
            else if (!strcmp(optarg, "input")) opt.form = FORM_INPUT;
            else if (!strcmp(optarg, "output")) opt.form = FORM_OUTPUT;
            else if (!strcmp(optarg, "both")) opt.form = FORM_BOTH;
            else if (!strcmp(optarg, "total+input"))
                opt.form = FORM_TOTAL_AND_INPUT;
            else if (!strcmp(optarg, "conflict"))
                opt.form = FORM_CONFLICT;
            else if (!strcmp(optarg, "zero-total"))
                opt.form = FORM_ZERO_TOTAL;
            else if (!strcmp(optarg, "overflow"))
                opt.form = FORM_OVERFLOW;
            else {
                fprintf(stderr, "unknown --used-form '%s'\n", optarg);
                return 64;
            }
            break;
        case 'F': {
            if (!strcmp(optarg, "total")) opt.terminate_form = FORM_TOTAL;
            else if (!strcmp(optarg, "input")) opt.terminate_form = FORM_INPUT;
            else if (!strcmp(optarg, "output"))
                opt.terminate_form = FORM_OUTPUT;
            else if (!strcmp(optarg, "both")) opt.terminate_form = FORM_BOTH;
            else if (!strcmp(optarg, "total+input"))
                opt.terminate_form = FORM_TOTAL_AND_INPUT;
            else if (!strcmp(optarg, "conflict"))
                opt.terminate_form = FORM_CONFLICT;
            else if (!strcmp(optarg, "zero-total"))
                opt.terminate_form = FORM_ZERO_TOTAL;
            else if (!strcmp(optarg, "overflow"))
                opt.terminate_form = FORM_OVERFLOW;
            else {
                fprintf(stderr, "unknown --terminate-form '%s'\n", optarg);
                return 64;
            }
            opt.terminate_form_set = 1;
            break;
        }
        case 'U': opt.duplicate_update = 1; break;
        case 'T': opt.duplicate_terminate = 1; break;
        case 'S': opt.skip_initial = 1; break;
        case 'X': opt.skip_terminate = 1; break;
        case 'I': opt.expect_initial = (uint32_t)parse_u64(optarg,
                          "expect-initial"); break;
        case 'P': opt.expect_update = (uint32_t)parse_u64(optarg,
                          "expect-update"); break;
        case 'Q': opt.expect_terminate = (uint32_t)parse_u64(optarg,
                          "expect-terminate"); break;
        case 'g': opt.rating_group = (uint32_t)parse_u64(optarg,
                          "rating-group"); break;
        case 'n': opt.service_identifier = (uint32_t)parse_u64(optarg,
                          "service-identifier"); break;
        case 'G': opt.omit_rating_group = 1; break;
        case 'N': opt.omit_service_identifier = 1; break;
        case 'M': {
            if (opt.mscc_count >= MAX_MSCC) {
                fprintf(stderr, "too many --mscc groups\n");
                return 64;
            }
            parse_mscc_spec(optarg, &opt.mscc[opt.mscc_count++]);
            break;
        }
        case 1000: {
            /* Appends a group to the current CCR-U service set. */
            int list = opt.mscc_u_lists > 0 ? opt.mscc_u_lists - 1 : 0;

            if (opt.mscc_u_lists == 0)
                opt.mscc_u_lists = 1;
            if (opt.mscc_u_count[list] >= MAX_MSCC) {
                fprintf(stderr, "too many --mscc-u groups\n");
                return 64;
            }
            parse_mscc_spec(optarg, &opt.mscc_u[list]
                    [opt.mscc_u_count[list]++]);
            break;
        }
        case 1006: {
            /* Starts the service set of the next CCR-U in this lifecycle. */
            if (opt.mscc_u_lists >= MAX_MSCC_LISTS) {
                fprintf(stderr, "too many --mscc-u lists\n");
                return 64;
            }
            opt.mscc_u_lists++;
            break;
        }
        case 1001:
            if (opt.mscc_t_count >= MAX_MSCC) {
                fprintf(stderr, "too many --mscc-t groups\n");
                return 64;
            }
            parse_mscc_spec(optarg, &opt.mscc_t[opt.mscc_t_count++]);
            break;
        case 1002: opt.no_mscc = 1; break;
        case 1003: opt.no_mscc_u = 1; break;
        case 1004: opt.no_mscc_t = 1; break;
        case 1005: opt.replay_update_after_terminate = 1; break;
        case 1007:
            opt.start_number = (int)parse_u64(optarg, "start-number");
            opt.start_number_set = 1;
            break;
        case 'K': opt.expect_groups = (int)parse_u64(optarg,
                          "expect-groups"); break;
        case 'd': opt.debug = 1; break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 64;
        }
    }

    if (!opt.conf || !opt.ocs_id || !opt.ocs_realm || !opt.imsi ||
        !opt.session) {
        usage(argv[0]);
        return 64;
    }

    if (opt.start_number_set)
        number = opt.start_number;

    expected_ocs_id = opt.ocs_id;

    CHECK_FCT(fd_core_initialize());
    if (opt.debug)
        fd_g_debug_lvl = FD_LOG_DEBUG;
    fd_log_handler_register(peer_log);
    CHECK_FCT(fd_core_parseconf(opt.conf));

    {
        struct dict_object *app = NULL;
        char app_name[] = "Gy";
        char *app_name_p = app_name;
        struct dict_application_data app_data = { 4, app_name_p };

        if (fd_dict_search(fd_g_config->cnf_dict, DICT_APPLICATION,
                    APPLICATION_BY_ID, &app_data.application_id,
                    &app, ENOENT) != 0 || !app) {
            if (fd_dict_new(fd_g_config->cnf_dict, DICT_APPLICATION, &app_data,
                        NULL, &app) != 0) {
                fprintf(stderr, "cannot define the Gy application\n");
                return 2;
            }
        }
        if (fd_disp_app_support(app, NULL, 1, 0) != 0) {
            fprintf(stderr, "cannot advertise the Gy application\n");
            return 2;
        }
    }

    if (fd_peer_validate_register(validate_ocs) != 0) {
        fprintf(stderr, "cannot register the test peer validator\n");
        return 2;
    }

    CHECK_FCT(fd_core_start());
    CHECK_FCT(fd_core_waitstartcomplete());

    if (wait_for_open_peer() != 0) {
        fprintf(stderr, "the isolated OCS never reached OPEN\n");
        fd_core_shutdown();
        return 2;
    }
    printf("PEER open\n");
    fflush(stdout);

    /*
     * Ro SMS event charging: one CCR-E at the next request number. The replay
     * resends the same number so the operation ledger, not the process state,
     * has to prove idempotency.
     */
    if (opt.event_mode) {
        const mscc_spec_t *specs = opt.mscc_count > 0 ? opt.mscc : NULL;

        rc |= send_ccr("E", 4, number++, 0, opt.form, 2001, specs,
                opt.mscc_count, opt.no_mscc);
        if (opt.duplicate_event)
            rc |= send_ccr("E-dup", 4, number - 1, 0, opt.form, 2001, specs,
                    opt.mscc_count, opt.no_mscc);
        goto done;
    }

    if (!opt.skip_initial) {
        rc |= send_ccr("I", 1, number++, 0, opt.form, opt.expect_initial,
                opt.mscc_count > 0 ? opt.mscc : NULL, opt.mscc_count,
                opt.no_mscc);
        if (rc != 0) {
            fprintf(stderr, "CCR-I failed; not continuing the lifecycle\n");
            goto done;
        }
    }

    /* A multi-group request without explicit --update-used still exercises one
     * CCR-U, using the per-group used units from the --mscc specs. */
    if (opt.mscc_count > 0 && opt.update_count == 0 && opt.skip_initial &&
        opt.skip_terminate) {
        int r = send_ccr("U", 2, number++, 0, opt.form, opt.expect_update,
                opt.mscc, opt.mscc_count,
                opt.no_mscc_u || (opt.no_mscc && opt.mscc_u_lists == 0));

        rc |= r;
        if (r != 0) {
            fprintf(stderr, "CCR-U failed; not continuing the lifecycle\n");
            goto done;
        }
    }

    for (i = 0; i < opt.update_count; i++) {
        /* Each CCR-U may carry its own service set; the last list is reused. */
        const mscc_spec_t *specs = NULL;
        int count = 0;
        int list = -1;
        int r;

        if (opt.mscc_u_lists > 0)
            list = i < opt.mscc_u_lists ? i : opt.mscc_u_lists - 1;
        if (list >= 0) {
            specs = opt.mscc_u[list];
            count = opt.mscc_u_count[list];
        } else if (opt.mscc_count > 0) {
            specs = opt.mscc;
            count = opt.mscc_count;
        }

        r = send_ccr("U", 2, number++, opt.updates[i], opt.form,
                opt.expect_update, specs, count,
                opt.no_mscc_u || (opt.no_mscc && list < 0));

        last_u_number = number - 1;
        last_u_value = opt.updates[i];
        last_u_specs = specs;
        last_u_count = count;
        last_u_no_mscc = opt.no_mscc_u || (opt.no_mscc && list < 0);

        rc |= r;
        if (r != 0) {
            fprintf(stderr, "CCR-U failed; not continuing the lifecycle\n");
            goto done;
        }
        if (opt.duplicate_update) {
            r = send_ccr("U-dup", 2, number - 1, opt.updates[i], opt.form,
                    opt.expect_update, specs, count,
                    opt.no_mscc_u || (opt.no_mscc && list < 0));
            rc |= r;
            if (r != 0)
                goto done;
        }
    }

    if (!opt.skip_terminate) {
        enum used_form tform = opt.terminate_form_set
                ? opt.terminate_form : opt.form;
        const mscc_spec_t *specs = opt.mscc_t_count > 0 ? opt.mscc_t :
                (opt.mscc_count > 0 ? opt.mscc : NULL);
        int count = opt.mscc_t_count > 0 ? opt.mscc_t_count : opt.mscc_count;
        int no = opt.no_mscc_t ||
                (opt.no_mscc && opt.mscc_t_count == 0);

        rc |= send_ccr("T", 3, number++, opt.terminate_used, tform,
                opt.expect_terminate, specs, count, no);
        if (opt.duplicate_terminate) {
            rc |= send_ccr("T-dup", 3, number - 1, opt.terminate_used,
                    tform, opt.expect_terminate, specs, count, no);
        }
    }

    /*
     * Delayed duplicate of an already committed CCR-U, sent after the session
     * has been closed: it must replay the committed answer instead of being
     * refused by the active-session gate.
     */
    if (opt.replay_update_after_terminate && last_u_number >= 0)
        rc |= send_ccr("U-late", 2, last_u_number, last_u_value, opt.form,
                opt.expect_update, last_u_specs, last_u_count,
                last_u_no_mscc);

done:
    fd_core_shutdown();
    fd_core_wait_shutdown_complete();
    return rc ? 1 : 0;
}

/* Synthetic Gy peer: real Diameter transport to the isolated OCS. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <netdb.h>
#include <netinet/in.h>
#include <freeDiameter/freeDiameter-host.h>
#include <freeDiameter/libfdproto.h>
#include <freeDiameter/libfdcore.h>

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int answered;
static uint32_t last_result;
static uint64_t last_granted;

static void peer_log(int level, const char *format, va_list ap)
{
    if (level > FD_LOG_ERROR) return;
    vfprintf(stderr, format, ap);
    fprintf(stderr, "\n");
}

static struct dict_object *avo(const char *name)
{
    struct dict_object *o = NULL;
    if (fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, name,
                &o, ENOENT) != 0)
        return NULL;
    return o;
}

static int add_str(struct msg *msg, struct avp *parent, const char *name,
        const char *value)
{
    struct avp *avp = NULL;
    union avp_value val;
    struct dict_object *o = avo(name);
    if (!o) return -1;
    memset(&val, 0, sizeof(val));
    val.os.data = (uint8_t *)value;
    val.os.len = strlen(value);
    if (fd_msg_avp_new(o, 0, &avp) != 0) return -1;
    if (fd_msg_avp_setvalue(avp, &val) != 0) return -1;
    return fd_msg_avp_add(parent ? parent : msg, MSG_BRW_LAST_CHILD, avp);
}

static int add_i32(struct msg *msg, struct avp *parent, const char *name,
        int32_t value)
{
    struct avp *avp = NULL;
    union avp_value val;
    struct dict_object *o = avo(name);
    if (!o) return -1;
    memset(&val, 0, sizeof(val));
    val.i32 = value;
    if (fd_msg_avp_new(o, 0, &avp) != 0) return -1;
    if (fd_msg_avp_setvalue(avp, &val) != 0) return -1;
    return fd_msg_avp_add(parent ? parent : msg, MSG_BRW_LAST_CHILD, avp);
}

static int add_u32(struct msg *msg, struct avp *parent, const char *name,
        uint32_t value)
{
    struct avp *avp = NULL;
    union avp_value val;
    struct dict_object *o = avo(name);
    if (!o) return -1;
    memset(&val, 0, sizeof(val));
    val.u32 = value;
    if (fd_msg_avp_new(o, 0, &avp) != 0) return -1;
    if (fd_msg_avp_setvalue(avp, &val) != 0) return -1;
    return fd_msg_avp_add(parent ? parent : msg, MSG_BRW_LAST_CHILD, avp);
}

static int add_u64(struct msg *msg, struct avp *parent, const char *name,
        uint64_t value)
{
    struct avp *avp = NULL;
    union avp_value val;
    struct dict_object *o = avo(name);
    if (!o) return -1;
    memset(&val, 0, sizeof(val));
    val.u64 = value;
    if (fd_msg_avp_new(o, 0, &avp) != 0) return -1;
    if (fd_msg_avp_setvalue(avp, &val) != 0) return -1;
    return fd_msg_avp_add(parent ? parent : msg, MSG_BRW_LAST_CHILD, avp);
}

static void answer_cb(void *data, struct msg **msg)
{
    struct avp *avp = NULL;
    struct avp_hdr *hdr = NULL;
    struct avp *mscc = NULL, *gsu = NULL;

    (void)data;

    pthread_mutex_lock(&mtx);
    last_result = 0;
    last_granted = 0;

    if (msg && *msg) {
        if (fd_msg_search_avp(*msg, avo("Result-Code"), &avp) == 0 && avp &&
            fd_msg_avp_hdr(avp, &hdr) == 0 && hdr)
            last_result = hdr->avp_value->u32;

        if (fd_msg_search_avp(*msg, avo("Error-Message"), &avp) == 0 && avp &&
            fd_msg_avp_hdr(avp, &hdr) == 0 && hdr)
            fprintf(stderr, "CCA error-message: %.*s\n",
                    (int)hdr->avp_value->os.len,
                    (char *)hdr->avp_value->os.data);

        if (fd_msg_search_avp(*msg, avo("Multiple-Services-Credit-Control"),
                    &mscc) == 0 && mscc &&
            fd_msg_search_avp(mscc, avo("Granted-Service-Unit"), &gsu) == 0 &&
            gsu) {
            struct avp *oct = NULL;
            if (fd_msg_search_avp(gsu, avo("CC-Total-Octets"), &oct) == 0 &&
                oct && fd_msg_avp_hdr(oct, &hdr) == 0 && hdr)
                last_granted = hdr->avp_value->u64;
        }
        fd_msg_free(*msg);
        *msg = NULL;
    }
    answered = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mtx);
}

static int send_ccr(int type, int number, const char *imsi, const char *apn,
        const char *session, uint64_t requested, uint64_t used)
{
    struct msg *msg = NULL;
    struct dict_object *cmd = NULL;
    struct avp *mscc = NULL, *sub = NULL, *si = NULL, *psi = NULL;
    struct avp *unit = NULL;
    int rc;

    if (fd_dict_search(fd_g_config->cnf_dict, DICT_COMMAND, CMD_BY_NAME,
                "Credit-Control-Request", &cmd, ENOENT) != 0) {
        fprintf(stderr, "CCR command not found\n");
        return -1;
    }
    if (fd_msg_new(cmd, 0, &msg) != 0) return -1;
    {
        struct msg_hdr *mh = NULL;
        if (fd_msg_hdr(msg, &mh) == 0 && mh) mh->msg_appl = 4;
    }
    if (fd_msg_add_origin(msg, 1) != 0) return -1;

    add_str(msg, NULL, "Session-Id", session);
    add_str(msg, NULL, "Destination-Realm", fd_g_config->cnf_diamrlm);
    add_u32(msg, NULL, "Auth-Application-Id", 4);
    add_str(msg, NULL, "Service-Context-Id", "32260@3gpp.org");
    add_i32(msg, NULL, "CC-Request-Type", type);
    add_u32(msg, NULL, "CC-Request-Number", (uint32_t)number);
    add_u32(msg, NULL, "Origin-State-Id", (uint32_t)time(NULL));

    if (fd_msg_avp_new(avo("Subscription-Id"), 0, &sub) == 0) {
        add_i32(NULL, sub, "Subscription-Id-Type", 1);
        add_str(NULL, sub, "Subscription-Id-Data", imsi);
        fd_msg_avp_add(msg, MSG_BRW_LAST_CHILD, sub);
    }

    if (fd_msg_avp_new(avo("Service-Information"), 0, &si) == 0) {
        if (fd_msg_avp_new(avo("PS-Information"), 0, &psi) == 0) {
            add_str(NULL, psi, "Called-Station-Id", apn);
            fd_msg_avp_add(si, MSG_BRW_LAST_CHILD, psi);
        }
        fd_msg_avp_add(msg, MSG_BRW_LAST_CHILD, si);
    }

    if (fd_msg_avp_new(avo("Multiple-Services-Credit-Control"), 0, &mscc) != 0)
        return -1;
    add_u32(NULL, mscc, "Rating-Group", 1001);
    add_u32(NULL, mscc, "Service-Identifier", 1);

    if (type == 1) {
        if (fd_msg_avp_new(avo("Requested-Service-Unit"), 0, &unit) == 0) {
            add_u64(NULL, unit, "CC-Total-Octets", requested);
            fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, unit);
        }
    } else {
        if (fd_msg_avp_new(avo("Used-Service-Unit"), 0, &unit) == 0) {
            add_u64(NULL, unit, "CC-Total-Octets", used);
            fd_msg_avp_add(mscc, MSG_BRW_LAST_CHILD, unit);
        }
    }
    fd_msg_avp_add(msg, MSG_BRW_LAST_CHILD, mscc);

    pthread_mutex_lock(&mtx);
    answered = 0;
    pthread_mutex_unlock(&mtx);

    rc = fd_msg_send(&msg, answer_cb, NULL);
    if (rc) {
        fprintf(stderr, "send failed rc=%d\n", rc);
        return -1;
    }

    pthread_mutex_lock(&mtx);
    int i;
    for (i = 0; i < 50 && !answered; i++) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;
        pthread_cond_timedwait(&cv, &mtx, &ts);
    }
    if (!answered) {
        pthread_mutex_unlock(&mtx);
        fprintf(stderr, "timeout waiting for CCA type=%d\n", type);
        return -1;
    }
    {
        uint32_t r = last_result;
        uint64_t g = last_granted;
        pthread_mutex_unlock(&mtx);
        printf("CCA type=%d result=%u granted=%llu\n", type, r,
                (unsigned long long)g);
        fflush(stdout);
        return (r == 2001) ? 0 : 1;
    }
}

static int validate_any(struct peer_info *info, int *auth,
        int (**cb2)(struct peer_info *))
{
    (void)info;
    (void)cb2;
    *auth = 1;
    return 0;
}

static int add_ocs_peer_unused(const char *id, int port)
{
    struct peer_info pi;
    struct addrinfo hints, *ai = NULL;
    int ret;

    memset(&pi, 0, sizeof(pi));
    pi.pi_diamid = (DiamId_t)id;
    pi.config.pic_flags.persist = PI_PRST_ALWAYS;
    pi.config.pic_flags.pro3 = PI_P3_IP;
    pi.config.pic_flags.pro4 = PI_P4_DEFAULT;
    pi.config.pic_flags.alg = PI_ALGPREF_TCP;
    pi.config.pic_flags.sec = PI_SEC_NONE;
    pi.config.pic_port = (uint16_t)port;
    fd_list_init(&pi.pi_endpoints, NULL);

    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_ADDRCONFIG | AI_NUMERICHOST;
    ret = getaddrinfo("127.0.0.1", NULL, &hints, &ai);
    if (ret) return -1;
    if (fd_ep_add_merge(&pi.pi_endpoints, ai->ai_addr, ai->ai_addrlen,
                EP_FL_CONF) != 0) {
        freeaddrinfo(ai);
        return -1;
    }
    freeaddrinfo(ai);
    return fd_peer_add(&pi, NULL, NULL, NULL);
}

int main(int argc, char **argv)
{
    const char *conf, *ocs_id, *imsi, *apn, *session;
    char sess[256];
    int port, state = -1, i;
    uint64_t requested, used;
    int rc = 0;

    if (argc < 9) {
        fprintf(stderr, "usage: %s <conf> <ocs-id> <port> <imsi> <apn> "
                "<session> <requested> <used>\n", argv[0]);
        return 2;
    }
    conf = argv[1];
    ocs_id = argv[2];
    port = atoi(argv[3]);
    imsi = argv[4];
    apn = argv[5];
    session = argv[6];
    requested = strtoull(argv[7], NULL, 10);
    used = strtoull(argv[8], NULL, 10);
    snprintf(sess, sizeof(sess), "%s", session);

    CHECK_FCT(fd_core_initialize());
    fd_g_debug_lvl = FD_LOG_ERROR;
    fd_log_handler_register(peer_log);
    CHECK_FCT(fd_core_parseconf(conf));

    {
        struct dict_object *app = NULL;
        struct dict_application_data app_data = { 4, "Gy" };

        if (fd_dict_search(fd_g_config->cnf_dict, DICT_APPLICATION,
                    APPLICATION_BY_ID, &app_data.application_id,
                    &app, ENOENT) != 0 || !app) {
            fd_dict_new(fd_g_config->cnf_dict, DICT_APPLICATION, &app_data,
                    NULL, &app);
        }
        if (app) fd_disp_app_support(app, NULL, 1, 0);
    }

    if (fd_peer_validate_register(validate_any) != 0) {
        fprintf(stderr, "cannot register validator\n");
        return 2;
    }
    CHECK_FCT(fd_core_start());
    CHECK_FCT(fd_core_waitstartcomplete());

    for (i = 0; i < 20; i++) {
        struct peer_hdr *p = NULL;
        if (fd_peer_getbyid((DiamId_t)ocs_id, strlen(ocs_id), 0, &p) == 0 && p) {
            state = fd_peer_get_state(p);
            if (state == STATE_OPEN) break;
        }
        sleep(1);
    }
    if (state != STATE_OPEN) {
        fprintf(stderr, "peer not open (state=%d)\n", state);
        return 2;
    }
    printf("PEER open\n");
    fflush(stdout);

    rc |= send_ccr(1, 0, imsi, apn, sess, requested, 0);
    rc |= send_ccr(2, 1, imsi, apn, sess, 0, used);
    rc |= send_ccr(3, 2, imsi, apn, sess, 0, used);

    fd_core_shutdown();
    fd_core_wait_shutdown_complete();
    return rc ? 1 : 0;
}

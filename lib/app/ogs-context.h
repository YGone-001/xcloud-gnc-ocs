#if !defined(OGS_APP_INSIDE) && !defined(OGS_APP_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_APP_CONTEXT_H
#define OGS_APP_CONTEXT_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ogs_app_context_s {
    const char *version;
    const char *product_name;

    const char *file;
    void *document;

    const char *db_uri;

    struct {
        ogs_log_ts_e timestamp;
    } logger_default;

    struct {
        const char *file;
        const char *level;
        const char *domain;
        ogs_log_ts_e timestamp;
    } logger;

    ogs_queue_t *queue;
    ogs_timer_mgr_t *timer_mgr;
    ogs_pollset_t *pollset;

    struct {
        int udp_port;
    } usrsctp;

    struct {
        uint64_t gtpu;

        uint64_t sess;
        uint64_t bearer;
        uint64_t tunnel;

        uint64_t nf_service;

        uint64_t timer;
        uint64_t message;
        uint64_t event;
        uint64_t socket;
        uint64_t subscription;
        uint64_t xact;
        uint64_t stream;

        uint64_t nf;
        uint64_t gtp_node;

        uint64_t csmap;
        uint64_t emerg;

        uint64_t impi;
        uint64_t impu;
    } pool;

    struct metrics {
        uint64_t max_specs;
    } metrics;

    int config_section_id;

} ogs_app_context_t;

int ogs_app_context_init(void);
void ogs_app_context_final(void);

ogs_app_context_t *ogs_app(void);

void ogs_app_set_product_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif /* OGS_APP_CONTEXT_H */

#ifndef OGS_POLL_PRIVATE_H
#define OGS_POLL_PRIVATE_H

#if !defined(OGS_CORE_COMPILATION)
#error "This private header cannot be included directly."
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ogs_poll_s {
    ogs_lnode_t node;
    int index;

    short when;
    ogs_socket_t fd;
    ogs_poll_handler_f handler;
    void *data;

    ogs_pollset_t *pollset;
} ogs_poll_t;

typedef struct ogs_pollset_s {
    void *context;
    OGS_POOL(pool, ogs_poll_t);

    struct {
        ogs_socket_t fd[2];
        ogs_poll_t *poll;
    } notify;

    unsigned int capacity;
} ogs_pollset_t;

#ifdef __cplusplus
}
#endif

#endif /* OGS_POLL_PRIVATE_H */

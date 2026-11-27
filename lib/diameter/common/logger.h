#if !defined(OGS_DIAMETER_INSIDE) && !defined(OGS_DIAMETER_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_DIAM_LOGGER_H
#define OGS_DIAM_LOGGER_H

#ifdef __cplusplus
extern "C" {
#endif

int ogs_diam_logger_init(void);
void ogs_diam_logger_final(void);

typedef void (*ogs_diam_logger_user_handler)(
    enum fd_hook_type type, struct msg *msg, struct peer_hdr *peer,
    void *other, struct fd_hook_permsgdata *pmd, void *regdata);

void ogs_diam_logger_register(ogs_diam_logger_user_handler instance);
void ogs_diam_logger_unregister(void);

#ifdef __cplusplus
}
#endif

#endif /* OGS_DIAM_LOGGER_H */

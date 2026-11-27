#if !defined(OGS_CORE_INSIDE) && !defined(OGS_CORE_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_NOTIFY_H
#define OGS_NOTIFY_H

#ifdef __cplusplus
extern "C" {
#endif

void ogs_notify_init(ogs_pollset_t *pollset);
void ogs_notify_final(ogs_pollset_t *pollset);
int ogs_notify_pollset(ogs_pollset_t *pollset);

#ifdef __cplusplus
}
#endif

#endif /* OGS_NOTIFY_H */

#if !defined(OGS_CORE_INSIDE) && !defined(OGS_CORE_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_RAND_H
#define OGS_RAND_H

#ifdef __cplusplus
extern "C" {
#endif

void ogs_random(void *buf, size_t buflen);
uint32_t ogs_random32(void);

#ifdef __cplusplus
}
#endif

#endif /* OGS_RAND_H */

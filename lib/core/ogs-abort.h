#if !defined(OGS_CORE_INSIDE) && !defined(OGS_CORE_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_ABORT_H
#define OGS_ABORT_H

#ifdef __cplusplus
extern "C" {
#endif

OGS_GNUC_NORETURN void ogs_abort(void);

#ifdef __cplusplus
}
#endif

#endif /* OGS_ABORT_H */

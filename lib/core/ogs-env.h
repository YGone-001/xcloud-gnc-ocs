#if !defined(OGS_CORE_INSIDE) && !defined(OGS_CORE_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_ENV_H
#define OGS_ENV_H

#ifdef __cplusplus
extern "C" {
#endif

char *ogs_env_get(const char *envvar);
int ogs_env_set(const char *envvar, const char *value);
int ogs_env_delete(const char *envvar);

#ifdef __cplusplus
}
#endif

#endif /* OGS_ENV_H */

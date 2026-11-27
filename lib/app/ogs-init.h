#if !defined(OGS_APP_INSIDE) && !defined(OGS_APP_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_APP_INIT_H
#define OGS_APP_INIT_H

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

int ogs_app_initialize(
        const char *version, const char *default_config,
        const char *const argv[]);
void ogs_app_terminate(void);

int ogs_app_config_read(void);
void ogs_app_setup_log(void);

#ifdef __cplusplus
}
#endif

#endif /* OGS_APP_INIT_H */

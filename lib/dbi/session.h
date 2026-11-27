#if !defined(OGS_DBI_INSIDE) && !defined(OGS_DBI_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_DBI_SESSION_H
#define OGS_DBI_SESSION_H

#ifdef __cplusplus
extern "C" {
#endif

int ogs_dbi_session_data(
        const char *supi, const ogs_s_nssai_t *s_nssai, const char *dnn,
        ogs_session_data_t *session_data);

#ifdef __cplusplus
}
#endif

#endif /* OGS_DBI_SESSION_H */

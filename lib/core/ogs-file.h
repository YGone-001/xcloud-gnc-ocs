#if !defined(OGS_CORE_INSIDE) && !defined(OGS_CORE_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_FILE_H
#define OGS_FILE_H

#ifdef __cplusplus
extern "C" {
#endif

int ogs_file_read_full(
        const char *filename, void *buf, size_t nbytes, size_t *bytes_read);

#ifdef __cplusplus
}
#endif

#endif /* OGS_FILE_H */

#if !defined(OGS_DBI_INSIDE) && !defined(OGS_DBI_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_MONGOC_H
#define OGS_MONGOC_H

#if defined(OGS_HAVE_MONGOC_MONGOC_H)
#include <mongoc/mongoc.h>
#elif defined(OGS_HAVE_MONGOC_H)
#include <mongoc.h>
#else
#error "No supported mongoc header found"
#endif

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

typedef struct ogs_mongoc_s {
    bool initialized;
    const char *name;
    void *uri;
    void *client;
    void *database;

#if MONGOC_CHECK_VERSION(1, 9, 0)
    mongoc_change_stream_t *stream;
#endif

    char *masked_db_uri;

    struct {
        void *subscriber;
    } collection;
} ogs_mongoc_t;

int ogs_mongoc_init(const char *db_uri);
void ogs_mongoc_final(void);
ogs_mongoc_t *ogs_mongoc(void);

int ogs_dbi_init(const char *db_uri);
void ogs_dbi_final(void);

int ogs_dbi_collection_watch_init(void);
int ogs_dbi_poll_change_stream(void);

#ifdef __cplusplus
}
#endif

#endif /* OGS_MONGOC_H */

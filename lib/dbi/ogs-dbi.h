#ifndef OGS_DBI_H
#define OGS_DBI_H

#include "crypt/ogs-crypt.h"
#include "app/ogs-app.h"

#define OGS_DBI_INSIDE

#include "dbi/ogs-mongoc.h"
#include "dbi/subscription.h"
#include "dbi/session.h"
#include "dbi/ims.h"

#undef OGS_DBI_INSIDE

#ifdef __cplusplus
extern "C" {
#endif

extern int __ogs_dbi_domain;

#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ogs_dbi_domain

#ifdef __cplusplus
}
#endif

#endif /* OGS_DBI_H */

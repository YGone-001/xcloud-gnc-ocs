#ifndef OGS_DIAMETER_COMMON_H
#define OGS_DIAMETER_COMMON_H

#include "freeDiameter/freeDiameter-host.h"

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes"
#endif

#if defined(__FreeBSD__)
#define HAVE_NTOHLL 1
#endif

#include "freeDiameter/libfdcore.h"

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "proto/ogs-proto.h"

#define OGS_DIAMETER_INSIDE

#include "diameter/common/message.h"
#include "diameter/common/logger.h"
#include "diameter/common/base.h"
#include "diameter/common/stats.h"

#undef OGS_DIAMETER_INSIDE

#ifdef __cplusplus
extern "C" {
#endif

extern int __ogs_diam_domain;

#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ogs_diam_domain

#ifdef __cplusplus
}
#endif

#endif /* OGS_DIAMETER_COMMON_H */

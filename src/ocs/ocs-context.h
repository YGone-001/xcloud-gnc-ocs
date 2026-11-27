/*
 * Copyright (C) 2026 by YGone
 *
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef OCS_CONTEXT_H
#define OCS_CONTEXT_H

#include "ogs-diameter-gy.h"
#include "ogs-app.h"

#ifdef __cplusplus
extern "C" {
#endif

extern int __ocs_log_domain;

#undef OGS_LOG_DOMAIN
#define OGS_LOG_DOMAIN __ocs_log_domain

typedef struct fd_config_s fd_config_t;

/* Per-session lock pool size (must be power of 2) */
#define OCS_SESSION_LOCK_POOL_SIZE 64
#define OCS_SESSION_LOCK_POOL_MASK (OCS_SESSION_LOCK_POOL_SIZE - 1)

typedef struct ocs_context_s {
#ifdef ENABLE_LIC
    //lic configure
    const char *lic_service_ip;
    int lic_service_port;
    const char *ne_type;
    const char *auth_plmn;
    int timeout;
#endif

    const char          *diam_conf_path;  /* OCS Diameter conf path */
    ogs_diam_config_t   *diam_config;     /* OCS Diameter config */
    ogs_thread_mutex_t   db_lock;         /* MongoDB operation lock */
    ogs_thread_mutex_t   ccri_lock;       /* CCR-I global critical section */
    ogs_thread_mutex_t   session_lock_pool[OCS_SESSION_LOCK_POOL_SIZE];
} ocs_context_t;

void ocs_context_init(void);
void ocs_context_final(void);
ocs_context_t *ocs_self(void);

int ocs_context_parse_config(void);

/* Per-session lock: hash session_id → mutex in pool */
static inline ogs_thread_mutex_t *ocs_session_lock_get(const char *session_id)
{
    ocs_context_t *ctx = ocs_self();
    uint32_t hash = 0;
    const char *p = session_id;
    if (!p) p = "";
    while (*p) {
        hash = hash * 31 + (uint8_t)*p;
        p++;
    }
    return &ctx->session_lock_pool[hash & OCS_SESSION_LOCK_POOL_MASK];
}

static inline void ocs_session_lock(const char *session_id)
{
    ogs_thread_mutex_lock(ocs_session_lock_get(session_id));
}

static inline void ocs_session_unlock(const char *session_id)
{
    ogs_thread_mutex_unlock(ocs_session_lock_get(session_id));
}

#ifdef __cplusplus
}
#endif

#endif /* OCS_CONTEXT_H */

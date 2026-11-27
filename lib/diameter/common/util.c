#include "ogs-diameter-common.h"

bool ogs_diam_is_relay_or_app_advertised(uint32_t app_id)
{
    struct fd_list *li = NULL;
    struct fd_app *found = NULL;

    CHECK_POSIX( pthread_rwlock_rdlock(&fd_g_peers_rw) );
    for (li = fd_g_peers.next; li != &fd_g_peers; li = li->next) {
        struct peer_hdr *p = (struct peer_hdr *)li->o;
        int state = fd_peer_get_state(p);

        ogs_assert(p);
        ogs_assert(p->info.pi_diamid);
        ogs_assert(p->info.pi_diamidlen);

        if (state == STATE_OPEN) {
            ogs_debug("'%s' STATE is OPEN", p->info.pi_diamid);

            if (p->info.runtime.pir_relay) {
                ogs_debug("'%s' RELAY is enabled", p->info.pi_diamid);
                CHECK_POSIX( pthread_rwlock_unlock(&fd_g_peers_rw) );
                return true;
            } else {
                /* Check if the remote peer advertised the message's appli */
                fd_app_check(&p->info.runtime.pir_apps, app_id, &found);
                if (found) {
                    CHECK_POSIX( pthread_rwlock_unlock(&fd_g_peers_rw) );
                    return true;
                }
            }
        } else {
            ogs_debug("'%s' STATE[%d] is NOT open ", p->info.pi_diamid, state);
        }
    }
    CHECK_POSIX( pthread_rwlock_unlock(&fd_g_peers_rw) );

    return false;
}

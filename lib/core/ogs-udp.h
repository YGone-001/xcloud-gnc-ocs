#if !defined(OGS_CORE_INSIDE) && !defined(OGS_CORE_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_UDP_H
#define OGS_UDP_H

#ifdef __cplusplus
extern "C" {
#endif

ogs_sock_t *ogs_udp_server(
        ogs_sockaddr_t *sa_list, ogs_sockopt_t *socket_option);
ogs_sock_t *ogs_udp_client(
        ogs_sockaddr_t *sa_list, ogs_sockopt_t *socket_option);
int ogs_udp_connect(ogs_sock_t *sock, ogs_sockaddr_t *sa_list);

#ifdef __cplusplus
}
#endif

#endif /* OGS_UDP_H */

#if !defined(OGS_CORE_INSIDE) && !defined(OGS_CORE_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_TCP_H
#define OGS_TCP_H

#ifdef __cplusplus
extern "C" {
#endif

ogs_sock_t *ogs_tcp_server(
        ogs_sockaddr_t *sa_list, ogs_sockopt_t *socket_option);
ogs_sock_t *ogs_tcp_client(
        ogs_sockaddr_t *sa_list, ogs_sockopt_t *socket_option);

#ifdef __cplusplus
}
#endif

#endif /* OGS_TCP_H */

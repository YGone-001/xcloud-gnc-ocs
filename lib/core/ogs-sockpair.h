#if !defined(OGS_CORE_INSIDE) && !defined(OGS_CORE_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_SOCKPAIR_H
#define OGS_SOCKPAIR_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
#define AF_SOCKPAIR     AF_INET
#else
#define AF_SOCKPAIR     AF_UNIX
#endif

int ogs_socketpair(int family, int type, int protocol, ogs_socket_t fd[2]);

#ifdef __cplusplus
}
#endif

#endif /* OGS_SOCKPAIR_H */

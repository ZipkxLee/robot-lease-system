#ifndef LEASE_SOCKET_H
#define LEASE_SOCKET_H

#define LS_DEFAULT_TIMEOUT_MS 5000

#ifdef __cplusplus
extern "C" {
#endif

int ls_connect_tcp(const char *host, const char *port, int timeout_ms);
int ls_listen_tcp(const char *host, const char *port, int backlog);
int ls_set_socket_timeouts(int fd, int timeout_ms);
int ls_close_tcp(int fd);

#ifdef __cplusplus
}
#endif
#endif

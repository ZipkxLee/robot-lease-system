#ifndef LEASE_TLS_H
#define LEASE_TLS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_TLS_IO_PLAIN 1

int ls_tls_server_init(const char *certificate_path, const char *private_key_path);
int ls_tls_accept(int fd, int timeout_ms);
int ls_tls_client_connect(int fd, const char *hostname, int timeout_ms);
int ls_tls_transfer_exact(int fd, void *buffer, size_t length, int sending,
                          int timeout_ms);
int ls_tls_close(int fd);

#ifdef __cplusplus
}
#endif
#endif

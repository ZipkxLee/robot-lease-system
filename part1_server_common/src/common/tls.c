#define _POSIX_C_SOURCE 200809L
#include "lease/log.h"
#include "lease/tls.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct tls_session {
  int fd;
  SSL *ssl;
  struct tls_session *next;
} tls_session;

static SSL_CTX *server_context;
static SSL_CTX *client_context;
static pthread_mutex_t context_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t sessions_mutex = PTHREAD_MUTEX_INITIALIZER;
static tls_session *sessions;
static const char *demo_keylog_path;

static int validate_demo_keylog_path(const char *path) {
  if (!path || path[0] != '/') {
    errno = EINVAL;
    return -1;
  }
  char *parent = strdup(path);
  if (!parent) return -1;
  char *separator = strrchr(parent, '/');
  if (!separator || separator == parent || !separator[1]) {
    free(parent);
    errno = EINVAL;
    return -1;
  }
  *separator = '\0';
  struct stat metadata;
  int result = lstat(parent, &metadata);
  free(parent);
  if (result != 0) return -1;
  if (!S_ISDIR(metadata.st_mode) || metadata.st_uid != geteuid() ||
      (metadata.st_mode & (S_IRWXG | S_IRWXO))) {
    errno = EACCES;
    return -1;
  }
  return 0;
}

static void demo_keylog_callback(const SSL *ssl, const char *line) {
  (void)ssl;
  int saved_errno = errno;
  int fd = open(demo_keylog_path, O_WRONLY | O_APPEND | O_CLOEXEC |
                O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    if (errno != ENOENT) LS_ERROR("demo TLS key log open failed: %s", strerror(errno));
    errno = saved_errno;
    return;
  }
  struct stat metadata;
  if (fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
      metadata.st_uid != geteuid() || metadata.st_nlink != 1 ||
      (metadata.st_mode & (S_IRWXG | S_IRWXO))) {
    LS_ERROR("demo TLS key log has unsafe ownership or permissions");
  } else {
    char record[512];
    int length = snprintf(record, sizeof(record), "%s\n", line);
    if (length < 0 || (size_t)length >= sizeof(record) ||
        write(fd, record, (size_t)length) != length) {
      LS_ERROR("demo TLS key log write failed");
    }
  }
  close(fd);
  errno = saved_errno;
}

static int make_deadline(int timeout_ms, struct timespec *deadline) {
  if (timeout_ms <= 0 || clock_gettime(CLOCK_MONOTONIC, deadline) != 0) {
    if (timeout_ms <= 0) errno = EINVAL;
    return -1;
  }
  deadline->tv_sec += timeout_ms / 1000;
  deadline->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (deadline->tv_nsec >= 1000000000L) {
    ++deadline->tv_sec;
    deadline->tv_nsec -= 1000000000L;
  }
  return 0;
}

static int wait_for_socket(int fd, short events,
                           const struct timespec *deadline) {
  for (;;) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
    const int64_t remaining_ns =
        (int64_t)(deadline->tv_sec - now.tv_sec) * 1000000000LL +
        deadline->tv_nsec - now.tv_nsec;
    if (remaining_ns <= 0) {
      errno = ETIMEDOUT;
      return -1;
    }
    const int remaining_ms =
        (int)((remaining_ns + 999999LL) / 1000000LL);
    struct pollfd descriptor = {.fd = fd, .events = events};
    const int ready = poll(&descriptor, 1, remaining_ms);
    if (ready < 0 && errno == EINTR) continue;
    if (ready == 0) {
      errno = ETIMEDOUT;
      return -1;
    }
    if (ready < 0 || (descriptor.revents & (POLLERR | POLLNVAL))) {
      if (ready >= 0) errno = ECONNRESET;
      return -1;
    }
    if (descriptor.revents & events) return 0;
    if (descriptor.revents & POLLHUP) {
      errno = ECONNRESET;
      return -1;
    }
  }
}

static int set_nonblocking(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static SSL_CTX *create_context(const SSL_METHOD *method) {
  SSL_CTX *context = SSL_CTX_new(method);
  if (!context) {
    errno = EIO;
    return NULL;
  }
  if (SSL_CTX_set_min_proto_version(context, TLS1_3_VERSION) != 1 ||
      SSL_CTX_set_max_proto_version(context, TLS1_3_VERSION) != 1) {
    SSL_CTX_free(context);
    errno = EIO;
    return NULL;
  }
  SSL_CTX_set_options(context, SSL_OP_NO_COMPRESSION);
  SSL_CTX_set_session_cache_mode(context, SSL_SESS_CACHE_OFF);
  return context;
}

static int private_key_is_protected(const char *path) {
  if (!path || !*path) {
    errno = EINVAL;
    return -1;
  }
  struct stat metadata;
  if (lstat(path, &metadata) != 0) return -1;
  if (!S_ISREG(metadata.st_mode) || metadata.st_uid != geteuid() ||
      (metadata.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
    errno = EACCES;
    return -1;
  }
  return 0;
}

int ls_tls_server_init(const char *certificate_path, const char *private_key_path) {
  if (!certificate_path || !*certificate_path) {
    errno = EINVAL;
    return -1;
  }
  if (private_key_is_protected(private_key_path) != 0) {
    return -1;
  }
  const char *keylog_path = getenv("LEASE_DEMO_KEYLOG");
  if (keylog_path && *keylog_path &&
      validate_demo_keylog_path(keylog_path) != 0) return -1;
  pthread_mutex_lock(&context_mutex);
  if (server_context) {
    pthread_mutex_unlock(&context_mutex);
    errno = EALREADY;
    return -1;
  }
  SSL_CTX *context = create_context(TLS_server_method());
  if (!context ||
      SSL_CTX_use_certificate_chain_file(context, certificate_path) != 1 ||
      SSL_CTX_use_PrivateKey_file(context, private_key_path, SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_check_private_key(context) != 1) {
    SSL_CTX_free(context);
    pthread_mutex_unlock(&context_mutex);
    errno = EINVAL;
    return -1;
  }
  if (keylog_path && *keylog_path) {
    demo_keylog_path = keylog_path;
    SSL_CTX_set_keylog_callback(context, demo_keylog_callback);
    LS_INFO("demo TLS key logging enabled only while the protected key file exists");
  }
  server_context = context;
  pthread_mutex_unlock(&context_mutex);
  return 0;
}

static SSL_CTX *get_client_context(void) {
  pthread_mutex_lock(&context_mutex);
  if (!client_context) {
    const char *ca_path = getenv("LEASE_TLS_CA");
    SSL_CTX *context = NULL;
    if (ca_path && *ca_path) {
      context = create_context(TLS_client_method());
      if (context &&
          (SSL_CTX_load_verify_locations(context, ca_path, NULL) != 1)) {
        SSL_CTX_free(context);
        context = NULL;
      }
      if (context) SSL_CTX_set_verify(context, SSL_VERIFY_PEER, NULL);
    }
    client_context = context;
  }
  SSL_CTX *context = client_context;
  pthread_mutex_unlock(&context_mutex);
  if (!context) errno = ENOENT;
  return context;
}

static int add_session(int fd, SSL *ssl) {
  tls_session *session = malloc(sizeof(*session));
  if (!session) return -1;
  session->fd = fd;
  session->ssl = ssl;
  pthread_mutex_lock(&sessions_mutex);
  session->next = sessions;
  sessions = session;
  pthread_mutex_unlock(&sessions_mutex);
  return 0;
}

static SSL *find_session(int fd) {
  pthread_mutex_lock(&sessions_mutex);
  SSL *ssl = NULL;
  for (tls_session *session = sessions; session; session = session->next) {
    if (session->fd == fd) {
      ssl = session->ssl;
      break;
    }
  }
  pthread_mutex_unlock(&sessions_mutex);
  return ssl;
}

static int handshake(SSL *ssl, int fd, int timeout_ms, int server_side) {
  struct timespec deadline;
  if (make_deadline(timeout_ms, &deadline) != 0) return -1;
  for (;;) {
    errno = 0;
    const int result = server_side ? SSL_accept(ssl) : SSL_connect(ssl);
    if (result == 1) return 0;
    const int ssl_error = SSL_get_error(ssl, result);
    if (ssl_error == SSL_ERROR_WANT_READ) {
      if (wait_for_socket(fd, POLLIN, &deadline) == 0) continue;
      return -1;
    }
    if (ssl_error == SSL_ERROR_WANT_WRITE) {
      if (wait_for_socket(fd, POLLOUT, &deadline) == 0) continue;
      return -1;
    }
    if (ssl_error == SSL_ERROR_SYSCALL && errno == EINTR) continue;
    if (ssl_error == SSL_ERROR_SYSCALL &&
        (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (wait_for_socket(fd, server_side ? POLLIN : POLLOUT, &deadline) == 0) {
        continue;
      }
      return -1;
    }
    if (ssl_error == SSL_ERROR_ZERO_RETURN) errno = ECONNRESET;
    else errno = EACCES;
    return -1;
  }
}

int ls_tls_accept(int fd, int timeout_ms) {
  if (fd < 0 || timeout_ms <= 0 || !server_context) {
    errno = EINVAL;
    return -1;
  }
  if (set_nonblocking(fd) != 0) return -1;
  SSL *ssl = SSL_new(server_context);
  if (!ssl) {
    errno = EIO;
    return -1;
  }
  if (SSL_set_fd(ssl, fd) != 1) {
    SSL_free(ssl);
    errno = EIO;
    return -1;
  }
  if (handshake(ssl, fd, timeout_ms, 1) != 0 || add_session(fd, ssl) != 0) {
    SSL_free(ssl);
    return -1;
  }
  return 0;
}

static int configure_peer_name(SSL *ssl, const char *hostname) {
  struct in_addr ipv4;
  struct in6_addr ipv6;
  X509_VERIFY_PARAM *parameters = SSL_get0_param(ssl);
  if (inet_pton(AF_INET, hostname, &ipv4) == 1 ||
      inet_pton(AF_INET6, hostname, &ipv6) == 1) {
    return X509_VERIFY_PARAM_set1_ip_asc(parameters, hostname) == 1 ? 0 : -1;
  }
  if (SSL_set_tlsext_host_name(ssl, hostname) != 1 ||
      X509_VERIFY_PARAM_set1_host(parameters, hostname, 0) != 1) {
    return -1;
  }
  return 0;
}

int ls_tls_client_connect(int fd, const char *hostname, int timeout_ms) {
  if (fd < 0 || !hostname || !*hostname || timeout_ms <= 0) {
    errno = EINVAL;
    return -1;
  }
  SSL_CTX *context = get_client_context();
  if (!context || set_nonblocking(fd) != 0) return -1;
  SSL *ssl = SSL_new(context);
  if (!ssl) {
    errno = EIO;
    return -1;
  }
  errno = 0;
  if (SSL_set_fd(ssl, fd) != 1) {
    SSL_free(ssl);
    errno = EIO;
    return -1;
  }
  if (configure_peer_name(ssl, hostname) != 0) {
    SSL_free(ssl);
    errno = EACCES;
    return -1;
  }
  if (handshake(ssl, fd, timeout_ms, 0) != 0 ||
      SSL_get_verify_result(ssl) != X509_V_OK) {
    SSL_free(ssl);
    if (errno == 0) errno = EACCES;
    return -1;
  }
  if (add_session(fd, ssl) != 0) {
    SSL_free(ssl);
    return -1;
  }
  return 0;
}

int ls_tls_transfer_exact(int fd, void *buffer, size_t length, int sending,
                          int timeout_ms) {
  SSL *ssl = find_session(fd);
  if (!ssl) return LS_TLS_IO_PLAIN;
  if (!buffer || timeout_ms <= 0) {
    errno = EINVAL;
    return -1;
  }
  struct timespec deadline;
  if (make_deadline(timeout_ms, &deadline) != 0) return -1;
  size_t offset = 0;
  while (offset < length) {
    size_t transferred = 0;
    errno = 0;
    const int result = sending
        ? SSL_write_ex(ssl, (uint8_t *)buffer + offset, length - offset,
                       &transferred)
        : SSL_read_ex(ssl, (uint8_t *)buffer + offset, length - offset,
                      &transferred);
    if (result == 1) {
      if (transferred == 0) {
        errno = ECONNRESET;
        return -1;
      }
      offset += transferred;
      continue;
    }
    const int ssl_error = SSL_get_error(ssl, result);
    short events = 0;
    if (ssl_error == SSL_ERROR_WANT_READ) events = POLLIN;
    else if (ssl_error == SSL_ERROR_WANT_WRITE) events = POLLOUT;
    else if (ssl_error == SSL_ERROR_SYSCALL && errno == EINTR) continue;
    else if (ssl_error == SSL_ERROR_SYSCALL &&
             (errno == EAGAIN || errno == EWOULDBLOCK)) {
      events = sending ? POLLOUT : POLLIN;
    } else {
      errno = ssl_error == SSL_ERROR_ZERO_RETURN ? ECONNRESET : EIO;
      return -1;
    }
    if (wait_for_socket(fd, events, &deadline) != 0) return -1;
  }
  return 0;
}

int ls_tls_close(int fd) {
  if (fd < 0) {
    errno = EINVAL;
    return -1;
  }
  pthread_mutex_lock(&sessions_mutex);
  tls_session **cursor = &sessions;
  SSL *ssl = NULL;
  while (*cursor) {
    if ((*cursor)->fd == fd) {
      tls_session *removed = *cursor;
      *cursor = removed->next;
      ssl = removed->ssl;
      free(removed);
      break;
    }
    cursor = &(*cursor)->next;
  }
  pthread_mutex_unlock(&sessions_mutex);
  if (ssl) {
    (void)SSL_shutdown(ssl);
    SSL_free(ssl);
  }
  return close(fd);
}

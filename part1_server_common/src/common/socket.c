#define _POSIX_C_SOURCE 200112L
#include "lease/socket.h"
#include "lease/tls.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

int ls_set_socket_timeouts(int fd, int timeout_ms) {
  if (fd < 0 || timeout_ms <= 0) {
    errno = EINVAL;
    return -1;
  }
  struct timeval timeout = {
      .tv_sec = timeout_ms / 1000,
      .tv_usec = (timeout_ms % 1000) * 1000
  };
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) {
    return -1;
  }
  return 0;
}

int ls_connect_tcp(const char *host, const char *port, int timeout_ms) {
  if (!host || !port || timeout_ms <= 0) {
    errno = EINVAL;
    return -1;
  }
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *addresses = NULL;
  if (getaddrinfo(host, port, &hints, &addresses) != 0) return -1;
  int connected = -1;
  for (struct addrinfo *address = addresses; address; address = address->ai_next) {
    int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd < 0) continue;
    int old_flags = fcntl(fd, F_GETFL, 0);
    if (old_flags < 0 || fcntl(fd, F_SETFL, old_flags | O_NONBLOCK) < 0) {
      close(fd);
      continue;
    }
    int result = connect(fd, address->ai_addr, address->ai_addrlen);
    if (result < 0 && errno == EINPROGRESS) {
      struct pollfd descriptor = {.fd = fd, .events = POLLOUT};
      result = poll(&descriptor, 1, timeout_ms);
      if (result > 0) {
        int error = 0;
        socklen_t error_length = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_length) < 0 || error) {
          result = -1;
        } else {
          result = 0;
        }
      } else {
        result = -1;
      }
    }
    if (result == 0) {
      if (fcntl(fd, F_SETFL, old_flags) < 0 ||
          ls_set_socket_timeouts(fd, timeout_ms) != 0) {
        close(fd);
        continue;
      }
      if (ls_tls_client_connect(fd, host, timeout_ms) != 0) {
        close(fd);
        connected = -1;
        break;
      }
      connected = fd;
      break;
    }
    close(fd);
  }
  freeaddrinfo(addresses);
  return connected;
}

int ls_listen_tcp(const char *host, const char *port, int backlog) {
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  struct addrinfo *addresses = NULL;
  if (getaddrinfo(host, port, &hints, &addresses) != 0) return -1;
  int listener = -1;
  for (struct addrinfo *address = addresses; address; address = address->ai_next) {
    int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd < 0) continue;
    int enabled = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    if (bind(fd, address->ai_addr, address->ai_addrlen) == 0 &&
        listen(fd, backlog) == 0) {
      listener = fd;
      break;
    }
    close(fd);
  }
  freeaddrinfo(addresses);
  return listener;
}

int ls_close_tcp(int fd) {
  return ls_tls_close(fd);
}

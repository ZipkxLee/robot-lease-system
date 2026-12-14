#include "lease/protocol.h"
#include "lease/socket.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

typedef struct {
  int fd;
  pthread_mutex_t mutex;
  bool stop;
} sender_args;

static void *send_slowly(void *context) {
  sender_args *args = context;
  const struct timespec delay = {.tv_sec = 0, .tv_nsec = 100000000L};
  const uint8_t byte = 0;
  for (int i = 0; i < 10; ++i) {
    pthread_mutex_lock(&args->mutex);
    const bool stop = args->stop;
    pthread_mutex_unlock(&args->mutex);
    if (stop || send(args->fd, &byte, sizeof(byte), 0) != 1) break;
    nanosleep(&delay, NULL);
  }
  return NULL;
}

int main(void) {
  int sockets[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
  assert(ls_set_socket_timeouts(sockets[0], 0) == -1);
  assert(errno == EINVAL);
  assert(ls_set_socket_timeouts(sockets[0], LS_DEFAULT_TIMEOUT_MS) == 0);

  struct timeval receive_timeout;
  struct timeval send_timeout;
  socklen_t timeout_size = sizeof(struct timeval);
  assert(getsockopt(sockets[0], SOL_SOCKET, SO_RCVTIMEO, &receive_timeout,
                    &timeout_size) == 0);
  assert(receive_timeout.tv_sec == 5 && receive_timeout.tv_usec == 0);
  timeout_size = sizeof(struct timeval);
  assert(getsockopt(sockets[0], SOL_SOCKET, SO_SNDTIMEO, &send_timeout,
                    &timeout_size) == 0);
  assert(send_timeout.tv_sec == 5 && send_timeout.tv_usec == 0);

  sender_args args = {.fd = sockets[1], .mutex = PTHREAD_MUTEX_INITIALIZER};
  pthread_t sender;
  assert(pthread_create(&sender, NULL, send_slowly, &args) == 0);
  ls_packet packet;
  struct timespec before;
  struct timespec after;
  assert(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
  assert(ls_recv_packet(sockets[0], &packet, 250) == -1);
  assert(errno == ETIMEDOUT);
  assert(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
  const long elapsed_ms = (after.tv_sec - before.tv_sec) * 1000L +
                          (after.tv_nsec - before.tv_nsec) / 1000000L;
  assert(elapsed_ms < 1000);
  pthread_mutex_lock(&args.mutex);
  args.stop = true;
  pthread_mutex_unlock(&args.mutex);
  assert(pthread_join(sender, NULL) == 0);
  pthread_mutex_destroy(&args.mutex);

  close(sockets[0]);
  close(sockets[1]);
  return 0;
}

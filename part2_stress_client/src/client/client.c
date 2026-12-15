#define _POSIX_C_SOURCE 200809L
#include "lease/auth.h"
#include "lease/log.h"
#include "lease/protocol.h"
#include "lease/socket.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RESPONSE_FLAG 1u
#define SOCKET_TIMEOUT_MS LS_DEFAULT_TIMEOUT_MS
#define MAX_THREADS 512

typedef struct {
  unsigned thread_id;
  unsigned iterations;
  const char *host;
  const char *port;
  const char *credentials_path;
  uint32_t first_id;
  int demo_resources;
} worker_args;

static pthread_mutex_t start_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t start_condition = PTHREAD_COND_INITIALIZER;
static int start_workers;
static atomic_uint_fast64_t completed_cycles;
static atomic_uint_fast64_t failed_cycles;
static atomic_uint_fast64_t total_requests;
static pthread_mutex_t latency_mutex = PTHREAD_MUTEX_INITIALIZER;
static double *latencies_ms;
static size_t latency_count;

static uint64_t now_ns(void) {
  struct timespec now;
  (void)clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

static int request(int fd, uint8_t opcode, uint32_t request_id,
                   const uint8_t *body, uint32_t body_len, ls_packet *reply) {
  LS_DEBUG("sending opcode=%u request_id=%u", opcode, request_id);
  atomic_fetch_add(&total_requests, 1);
  if (ls_send_packet(fd, opcode, 0, request_id, body, body_len,
                     SOCKET_TIMEOUT_MS) != 0 ||
      ls_recv_packet(fd, reply, SOCKET_TIMEOUT_MS) != 0 ||
      reply->opcode != opcode || !(reply->flags & RESPONSE_FLAG) ||
      reply->request_id != request_id || reply->payload_len < 4) {
    return -1;
  }
  return 0;
}

static int authenticate(int fd, uint32_t robot_id,
                        const char *credentials_path) {
  ls_credential credential = {0};
  if (ls_load_credential_for_id(credentials_path, robot_id,
                                LS_PERMISSION_ROBOT_OPS, &credential) != 0) {
    fprintf(stderr, "no valid robot credential for ID %u\n", robot_id);
    return -1;
  }
  atomic_fetch_add(&total_requests, 2);
  const int result =
      ls_client_authenticate(fd, &credential, SOCKET_TIMEOUT_MS);
  ls_clear_credential(&credential);
  return result;
}

static int command_status(int fd, uint8_t opcode, uint32_t *request_id,
                          const uint8_t *body, uint32_t length,
                          uint32_t *server_status, ls_packet *reply) {
  if (request(fd, opcode, (*request_id)++, body, length, reply) != 0) return -1;
  *server_status = ls_get_u32(reply->payload);
  return 0;
}

static void *run_worker(void *pointer) {
  worker_args *args = pointer;
  pthread_mutex_lock(&start_mutex);
  while (!start_workers) pthread_cond_wait(&start_condition, &start_mutex);
  pthread_mutex_unlock(&start_mutex);
  for (unsigned iteration = 0; iteration < args->iterations; ++iteration) {
    uint64_t started = now_ns();
    int fd = -1;
    for (unsigned retry = 0; retry < 3 && fd < 0; ++retry) {
      fd = ls_connect_tcp(args->host, args->port, SOCKET_TIMEOUT_MS);
      if (fd < 0) {
        struct timespec pause = {.tv_sec = 0, .tv_nsec = 100000000L};
        nanosleep(&pause, NULL);
      }
    }
    int ok = fd >= 0;
    uint32_t request_id = 3;
    uint32_t robot_id = args->first_id + args->thread_id;
    if (ok && authenticate(fd, robot_id, args->credentials_path) != 0) ok = 0;
    ls_packet *reply = malloc(sizeof(*reply));
    if (!reply) ok = 0;
    if (ok) {
      uint32_t status = LS_STATUS_INTERNAL;
      if (command_status(fd, LS_OP_HEARTBEAT, &request_id, NULL, 0,
                         &status, reply) != 0 ||
          reply->payload_len != 4 || status != LS_STATUS_OK) ok = 0;
      uint8_t acquire[4];
      acquire[0] = (args->thread_id % 2 == 0) ? 1 : 2;
      unsigned count = acquire[0] == 1 ? LS_CHARGER_COUNT : LS_CORRIDOR_COUNT;
      acquire[1] = args->demo_resources
          ? (acquire[0] == 1 ? LS_DEMO_CHARGER_INDEX : LS_DEMO_CORRIDOR_INDEX)
          : (uint8_t)((args->thread_id / 2) % count);
      ls_put_u16(acquire + 2, 5);
      if (ok && request(fd, LS_OP_REQUEST_LEASE, request_id++, acquire,
                        sizeof(acquire), reply) != 0) ok = 0;
      uint64_t lease_id = 0;
      uint32_t lease_status = LS_STATUS_INTERNAL;
      if (ok) {
        lease_status = ls_get_u32(reply->payload);
        if (reply->payload_len == 20 && lease_status == LS_STATUS_OK) {
          lease_id = ls_get_u64(reply->payload + 4);
        } else if (lease_status != LS_STATUS_BUSY || reply->payload_len != 20) {
          ok = 0;
        }
      }
      if (ok) {
        uint8_t update[16] = {0};
        ls_put_u32(update, robot_id);
        update[4] = (uint8_t)(20 + ((args->thread_id + iteration) % 81));
        ls_put_f32(update + 8, (float)(args->thread_id % 20) * 0.4f);
        ls_put_f32(update + 12, (float)((args->thread_id / 20) % 5) * 0.5f);
        if (command_status(fd, LS_OP_STATUS, &request_id, update,
                           sizeof(update), &status, reply) != 0 ||
            reply->payload_len != 4 ||
            status != LS_STATUS_OK) ok = 0;
      }
      if (lease_status == LS_STATUS_OK && lease_id != 0) {
        uint8_t renew[10];
        ls_put_u64(renew, lease_id);
        ls_put_u16(renew + 8, 5);
        if (ok && (command_status(fd, LS_OP_RENEW_LEASE, &request_id, renew,
                                  sizeof(renew), &status, reply) != 0 ||
                   reply->payload_len != 12 ||
                   status != LS_STATUS_OK)) ok = 0;
        uint8_t release[8];
        ls_put_u64(release, lease_id);
        uint32_t release_status = LS_STATUS_INTERNAL;
        if (fd < 0 || command_status(fd, LS_OP_RELEASE_LEASE, &request_id, release,
                                     sizeof(release), &release_status, reply) != 0 ||
            reply->payload_len != 4 ||
            release_status != LS_STATUS_OK) ok = 0;
      }
    }
    free(reply);
    if (fd >= 0) ls_close_tcp(fd);
    uint64_t finished = now_ns();
    double latency = (double)(finished - started) / 1000000.0;
    pthread_mutex_lock(&latency_mutex);
    latencies_ms[latency_count++] = latency;
    pthread_mutex_unlock(&latency_mutex);
    if (ok) atomic_fetch_add(&completed_cycles, 1);
    else atomic_fetch_add(&failed_cycles, 1);
  }
  return NULL;
}

static int compare_double(const void *left, const void *right) {
  double a = *(const double *)left;
  double b = *(const double *)right;
  return (a > b) - (a < b);
}

static void usage(const char *program) {
  fprintf(stderr,
          "Usage: %s [--host HOST] [--port PORT] [--threads N] "
          "[--iterations N] [--demo-resources]\n", program);
}

int main(int argc, char **argv) {
  const char *host = "127.0.0.1";
  const char *port = "17077";
  const char *credentials_path = getenv("LEASE_CREDENTIALS_FILE");
  unsigned thread_count = 100;
  unsigned iterations = 10;
  int demo_resources = 0;
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) host = argv[++i];
    else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = argv[++i];
    else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc)
      thread_count = (unsigned)strtoul(argv[++i], NULL, 10);
    else if (strcmp(argv[i], "--iterations") == 0 && i + 1 < argc)
      iterations = (unsigned)strtoul(argv[++i], NULL, 10);
    else if (strcmp(argv[i], "--demo-resources") == 0) demo_resources = 1;
    else {
      usage(argv[0]);
      return 2;
    }
  }
  if (!thread_count || thread_count > MAX_THREADS || !iterations ||
      (demo_resources && thread_count > LS_DEMO_TEST_ID_LAST - LS_DEMO_TEST_ID_FIRST + 1u) ||
      iterations > 100000) {
    usage(argv[0]);
    return 2;
  }
  if (!credentials_path || !*credentials_path) {
    fprintf(stderr, "Set LEASE_CREDENTIALS_FILE before starting\n");
    return 2;
  }
  const char *tls_ca_path = getenv("LEASE_TLS_CA");
  if (!tls_ca_path || !*tls_ca_path) {
    fprintf(stderr, "Set LEASE_TLS_CA before starting\n");
    return 2;
  }
  size_t capacity = (size_t)thread_count * iterations;
  latencies_ms = calloc(capacity, sizeof(*latencies_ms));
  pthread_t *threads = calloc(thread_count, sizeof(*threads));
  worker_args *args = calloc(thread_count, sizeof(*args));
  if (!latencies_ms || !threads || !args) {
    perror("allocation");
    free(latencies_ms);
    free(threads);
    free(args);
    return 1;
  }
  unsigned created = 0;
  for (unsigned i = 0; i < thread_count; ++i) {
    args[i] = (worker_args){i, iterations, host, port, credentials_path,
                            demo_resources ? LS_DEMO_TEST_ID_FIRST : 1u, demo_resources};
    int error = pthread_create(&threads[i], NULL, run_worker, &args[i]);
    if (error != 0) {
      fprintf(stderr, "pthread_create: %s\n", strerror(error));
      break;
    }
    ++created;
  }
  if (created != thread_count) {
    fprintf(stderr, "could not create all requested client threads\n");
  }
  uint64_t started = now_ns();
  pthread_mutex_lock(&start_mutex);
  start_workers = 1;
  pthread_cond_broadcast(&start_condition);
  pthread_mutex_unlock(&start_mutex);
  for (unsigned i = 0; i < created; ++i) pthread_join(threads[i], NULL);
  uint64_t finished = now_ns();
  double seconds = (double)(finished - started) / 1000000000.0;
  qsort(latencies_ms, latency_count, sizeof(*latencies_ms), compare_double);
  double average = 0;
  for (size_t i = 0; i < latency_count; ++i) average += latencies_ms[i];
  if (latency_count) average /= (double)latency_count;
  size_t p95_index = latency_count ? (latency_count * 95 + 99) / 100 - 1 : 0;
  printf("threads=%u iterations=%u completed=%llu failed=%llu requests=%llu\n",
         thread_count, iterations,
         (unsigned long long)atomic_load(&completed_cycles),
         (unsigned long long)atomic_load(&failed_cycles),
         (unsigned long long)atomic_load(&total_requests));
  printf("elapsed=%.3fs throughput=%.2f cycles/s %.2f requests/s "
         "avg_latency=%.2fms p95=%.2fms\n",
         seconds, seconds > 0 ? atomic_load(&completed_cycles) / seconds : 0,
         seconds > 0 ? atomic_load(&total_requests) / seconds : 0,
         average, latency_count ? latencies_ms[p95_index] : 0);
  free(args);
  free(threads);
  free(latencies_ms);
  return created != thread_count || atomic_load(&failed_cycles) ? 1 : 0;
}

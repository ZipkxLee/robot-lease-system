#define _POSIX_C_SOURCE 200809L
#include "lease/log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;

static int runtime_level(void) {
  const char *value = getenv("LEASE_LOG_LEVEL");
  if (!value) return LS_LOG_INFO;
  if (strcmp(value, "error") == 0) return LS_LOG_ERROR;
  if (strcmp(value, "warn") == 0) return LS_LOG_WARN;
  if (strcmp(value, "debug") == 0) return LS_LOG_DEBUG;
  return LS_LOG_INFO;
}

void ls_log_write(enum ls_log_level level, const char *file, int line,
                  const char *format, ...) {
  if ((int)level > runtime_level()) return;
  static const char *names[] = {"ERROR", "WARN", "INFO", "DEBUG"};
  struct timespec now;
  (void)clock_gettime(CLOCK_REALTIME, &now);
  pthread_mutex_lock(&log_mutex);
  fprintf(stderr, "%lld.%03ld %-5s pid=%ld %s:%d ",
          (long long)now.tv_sec, now.tv_nsec / 1000000, names[level],
          (long)getpid(), file, line);
  va_list arguments;
  va_start(arguments, format);
  vfprintf(stderr, format, arguments);
  va_end(arguments);
  fputc('\n', stderr);
  pthread_mutex_unlock(&log_mutex);
}

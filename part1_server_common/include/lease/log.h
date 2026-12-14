#ifndef LEASE_LOG_H
#define LEASE_LOG_H

enum ls_log_level {
  LS_LOG_ERROR = 0,
  LS_LOG_WARN = 1,
  LS_LOG_INFO = 2,
  LS_LOG_DEBUG = 3
};

void ls_log_write(enum ls_log_level level, const char *file, int line,
                  const char *format, ...);

#define LS_ERROR(...) ls_log_write(LS_LOG_ERROR, __FILE__, __LINE__, __VA_ARGS__)
#define LS_WARN(...) ls_log_write(LS_LOG_WARN, __FILE__, __LINE__, __VA_ARGS__)
#define LS_INFO(...) ls_log_write(LS_LOG_INFO, __FILE__, __LINE__, __VA_ARGS__)
#ifdef LS_DEBUG_BUILD
#define LS_DEBUG(...) ls_log_write(LS_LOG_DEBUG, __FILE__, __LINE__, __VA_ARGS__)
#else
#define LS_DEBUG(...) ((void)0)
#endif

#endif

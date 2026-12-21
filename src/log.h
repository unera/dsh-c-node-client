/**
 * One place where lines are born: level, format, sink.
 *
 * The sink is swappable, so a GUI can show the same log and a test can capture
 * it without touching the code that writes. `log_info(...)`, `log_warn(...)`
 * and friends are the only way the rest of the client speaks.
 */
#ifndef CDSHNC_LOG_H
#define CDSHNC_LOG_H

#include <stddef.h>

typedef enum {
  LOG_DEBUG = 0,
  LOG_INFO,
  LOG_WARN,
  LOG_ERROR
} log_level_t;

typedef void (*log_sink_t)(log_level_t level, const char *message, void *ud);

/** Set the default sink (stderr) and the level from `CDSHNC_LOG`, or `level`. */
void log_init(log_level_t level);
void log_set_level(log_level_t level);
log_level_t log_get_level(void);
void log_set_sink(log_sink_t sink, void *ud);
const char *log_level_name(log_level_t level);

/** Also write log lines to `path` (append), rotating at `max_bytes` into
 *  `path.1 .. path.N` (keep=N); max_bytes <= 0 disables automatic rotation.
 *  Returns 0 or -1 with a message in `err`. */
int log_file_open(const char *path, long long max_bytes, int keep, char *err, size_t errsz);
void log_file_close(void);
/** Rotate now: path -> path.1, ...; reopen the file. */
int log_file_rotate(char *err, size_t errsz);
const char *log_file_path(void);
long long log_file_bytes(void);
long long log_file_max_bytes(void);
int log_file_keep(void);
/** Parse "debug" | "info" | "warn" | "error"; returns -1 when unknown. */
int log_level_parse(const char *name, log_level_t *out);

void log_msg(log_level_t level, const char *fmt, ...);

#define log_debug(...) log_msg(LOG_DEBUG, __VA_ARGS__)
#define log_info(...) log_msg(LOG_INFO, __VA_ARGS__)
#define log_warn(...) log_msg(LOG_WARN, __VA_ARGS__)
#define log_error(...) log_msg(LOG_ERROR, __VA_ARGS__)

#endif

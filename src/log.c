#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "mem.h"

static log_level_t g_level = LOG_INFO;
static log_sink_t g_sink = NULL;
static void *g_sink_ud = NULL;

static void stderr_sink(log_level_t level, const char *message, void *ud) {
  (void)ud;
  time_t now = time(NULL);
  struct tm tm;
#ifdef _WIN32
  localtime_s(&tm, &now);
#else
  localtime_r(&now, &tm);
#endif
  char stamp[32];
  strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
  fprintf(stderr, "%s %-5s %s\n", stamp, log_level_name(level), message);
  fflush(stderr);
}

const char *log_level_name(log_level_t level) {
  switch (level) {
    case LOG_DEBUG: return "DEBUG";
    case LOG_INFO: return "INFO";
    case LOG_WARN: return "WARN";
    case LOG_ERROR: return "ERROR";
  }
  return "?";
}

int log_level_parse(const char *name, log_level_t *out) {
  if (!name) return -1;
  if (strcmp(name, "debug") == 0) { *out = LOG_DEBUG; return 0; }
  if (strcmp(name, "info") == 0) { *out = LOG_INFO; return 0; }
  if (strcmp(name, "warn") == 0) { *out = LOG_WARN; return 0; }
  if (strcmp(name, "error") == 0) { *out = LOG_ERROR; return 0; }
  return -1;
}

void log_set_level(log_level_t level) {
  g_level = level;
}

log_level_t log_get_level(void) {
  return g_level;
}

void log_set_sink(log_sink_t sink, void *ud) {
  g_sink = sink;
  g_sink_ud = ud;
}

void log_init(log_level_t level) {
  g_level = level;
  const char *env = getenv("CDSHNC_LOG");
  log_level_t parsed;
  if (env && log_level_parse(env, &parsed) == 0) g_level = parsed;
  if (!g_sink) g_sink = stderr_sink;
}

void log_msg(log_level_t level, const char *fmt, ...) {
  if (level < g_level) return;
  char message[4096];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(message, sizeof(message), fmt, ap);
  va_end(ap);
  log_sink_t sink = g_sink ? g_sink : stderr_sink;
  sink(level, message, g_sink_ud);
}

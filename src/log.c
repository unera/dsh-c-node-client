#include "log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "mem.h"
#include "port.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

static log_level_t g_level = LOG_INFO;
static log_sink_t g_sink = NULL;
static void *g_sink_ud = NULL;

static FILE *g_file = NULL;
static char g_file_path[1024];
static long long g_file_max = 0;
static int g_file_keep = 0;
static long long g_file_size = 0;

static size_t format_line(char *out, size_t sz, log_level_t level, const char *message) {
  time_t now = time(NULL);
  struct tm tm;
#ifdef _WIN32
  localtime_s(&tm, &now);
#else
  localtime_r(&now, &tm);
#endif
  char stamp[32];
  strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
  return (size_t)snprintf(out, sz, "%s %-5s %s\n", stamp, log_level_name(level), message);
}

static void stderr_sink(log_level_t level, const char *message, void *ud) {
  (void)ud;
  char line[4200];
  format_line(line, sizeof(line), level, message);
  fputs(line, stderr);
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

static void ensure_parent_dir(const char *path) {
  char dir[1024];
  snprintf(dir, sizeof(dir), "%s", path);
  char *slash = strrchr(dir, '/');
  char *bslash = strrchr(dir, '\\');
  if (bslash && (!slash || bslash > slash)) slash = bslash;
  if (!slash) return;
  if (slash == dir) { slash[1] = '\0'; }
  else slash[0] = '\0';
  if (dir[0]) port_mkdirs(dir);
}

static int file_open_append(void) {
  if (!g_file_path[0]) return -1;
  ensure_parent_dir(g_file_path);
  g_file = fopen(g_file_path, "ab");
  if (!g_file) return -1;
  fseek(g_file, 0, SEEK_END);
  long long pos = (long long)ftell(g_file);
  g_file_size = pos > 0 ? pos : 0;
  return 0;
}

int log_file_open(const char *path, long long max_bytes, int keep, char *err, size_t errsz) {
  log_file_close();
  if (!path || !*path) return 0;
  snprintf(g_file_path, sizeof(g_file_path), "%s", path);
  g_file_max = max_bytes > 0 ? max_bytes : 0;
  g_file_keep = keep < 0 ? 0 : keep;
  if (file_open_append() != 0) {
    if (err && errsz) snprintf(err, errsz, "cannot open log file %s: %s", path, strerror(errno));
    g_file_path[0] = '\0';
    return -1;
  }
  return 0;
}

void log_file_close(void) {
  if (g_file) { fclose(g_file); g_file = NULL; }
  g_file_size = 0;
}

int log_file_rotate(char *err, size_t errsz) {
  if (!g_file_path[0]) {
    if (err && errsz) snprintf(err, errsz, "log file is not configured");
    return -1;
  }
  char oldp[1200], newp[1200];
  if (g_file) { fclose(g_file); g_file = NULL; }
  if (g_file_keep > 0) {
    for (int i = g_file_keep; i >= 2; i--) {
      snprintf(oldp, sizeof(oldp), "%s.%d", g_file_path, i - 1);
      snprintf(newp, sizeof(newp), "%s.%d", g_file_path, i);
      remove(newp);
      rename(oldp, newp);
    }
    snprintf(newp, sizeof(newp), "%s.1", g_file_path);
    remove(newp);
    rename(g_file_path, newp);
  } else {
    remove(g_file_path);
  }
  if (file_open_append() != 0) {
    if (err && errsz) snprintf(err, errsz, "cannot open log file %s: %s", g_file_path, strerror(errno));
    return -1;
  }
  return 0;
}

const char *log_file_path(void) { return g_file_path; }
long long log_file_bytes(void) { return g_file_size; }
long long log_file_max_bytes(void) { return g_file_max; }
int log_file_keep(void) { return g_file_keep; }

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
  if (g_file) {
    char line[4200];
    int n = (int)format_line(line, sizeof(line), level, message);
    if (n > 0) {
      if (g_file_max > 0 && g_file_size + n > g_file_max) {
        char rerr[256] = "";
        /* rotate without logging inside (keeps log_msg recursion-free) */
        log_file_rotate(rerr, sizeof(rerr));
      }
      if (g_file) {
        size_t w = fwrite(line, 1, (size_t)n, g_file);
        if (w == (size_t)n) g_file_size += n;
        fflush(g_file);
      }
    }
  }
}

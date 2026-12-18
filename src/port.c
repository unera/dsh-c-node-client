#include "port.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <io.h>
#include <direct.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#endif

int port_sandbox_supported(void) {
#ifdef _WIN32
  return 0;
#else
  return 1;
#endif
}

#ifdef _WIN32

int port_stat(const char *path, port_stat_t *st) {
  WIN32_FILE_ATTRIBUTE_DATA data;
  if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data)) return -1;
  memset(st, 0, sizeof(*st));
  st->exists = 1;
  st->is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  st->size = ((long long)data.nFileSizeHigh << 32) | data.nFileSizeLow;
  ULARGE_INTEGER ft;
  ft.LowPart = data.ftLastWriteTime.dwLowDateTime;
  ft.HighPart = data.ftLastWriteTime.dwHighDateTime;
  /* 100-ns intervals since 1601 → unix ms */
  st->mtime_ms = (long long)((ft.QuadPart - 116444736000000000ULL) / 10000ULL);
  st->mode = st->is_dir ? 0755 : 0644;
  return 0;
}

int port_lstat_kind(const char *path) {
  port_stat_t st;
  if (port_stat(path, &st) != 0) return -1;
  return st.is_dir ? 1 : 0;
}

int port_mkdir(const char *path, unsigned mode) {
  (void)mode;
  return _mkdir(path) == 0 ? 0 : -1;
}

int port_mkdirs(const char *path) {
  char buf[PATH_MAX];
  snprintf(buf, sizeof(buf), "%s", path);
  for (char *p = buf + 1; *p; p++) {
    if (*p == '/' || *p == '\\') {
      char save = *p;
      *p = '\0';
      if (buf[0] && !(strlen(buf) == 2 && buf[1] == ':')) {
        port_stat_t st;
        if (port_stat(buf, &st) != 0) _mkdir(buf);
      }
      *p = save;
    }
  }
  port_stat_t st;
  if (port_stat(buf, &st) == 0 && st.is_dir) return 0;
  return _mkdir(buf) == 0 ? 0 : -1;
}

int port_unlink(const char *path) {
  return DeleteFileA(path) ? 0 : -1;
}

int port_rename(const char *from, const char *to) {
  return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
}

int port_chmod(const char *path, unsigned mode) {
  (void)mode;
  return 0;
}

FILE *port_fopen_new(const char *path, unsigned mode) {
  (void)mode;
  int fd = _open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
  if (fd < 0) return NULL;
  return _fdopen(fd, "wb");
}

int port_fd(FILE *f) {
  return _fileno(f);
}

FILE *port_fdopen_dup(FILE *f, const char *mode) {
  int fd = _dup(_fileno(f));
  if (fd < 0) return NULL;
  return _fdopen(fd, mode);
}

int port_fchmod_fd(int fd, unsigned mode) {
  (void)fd;
  (void)mode;
  return 0;
}

long port_file_size(FILE *f) {
  long pos = ftell(f);
  if (fseek(f, 0, SEEK_END) != 0) return -1;
  long size = ftell(f);
  fseek(f, pos, SEEK_SET);
  return size;
}

int port_seek_start(int fd) {
  return _lseeki64(fd, 0, SEEK_SET) == 0 ? 0 : -1;
}

int port_getcwd(char *out, size_t sz) {
  return _getcwd(out, (int)sz) ? 0 : -1;
}

int port_canonical(const char *input, char *out, size_t sz) {
  char joined[PATH_MAX];
  if (input[0] == '/' || (input[0] && input[1] == ':')) {
    snprintf(joined, sizeof(joined), "%s", input);
  } else {
    char cwd[PATH_MAX];
    if (port_getcwd(cwd, sizeof(cwd)) != 0) return -1;
    snprintf(joined, sizeof(joined), "%s\\%s", cwd, input);
  }
  char full[PATH_MAX];
  DWORD n = GetFullPathNameA(joined, (DWORD)sizeof(full), full, NULL);
  if (n == 0 || n >= sizeof(full)) {
    snprintf(out, sz, "%s", joined);
    return 0;
  }
  /* lexical normalisation of the tail: ".", ".." */
  char norm[PATH_MAX];
  const char *segs[512];
  int lens[512];
  int count = 0;
  const char *p = full;
  int drive = 0;
  char drive_buf[3] = "";
  if (p[0] && p[1] == ':') {
    drive_buf[0] = p[0];
    drive_buf[1] = ':';
    drive_buf[2] = '\0';
    drive = 1;
    p += 2;
  }
  while (*p) {
    while (*p == '\\' || *p == '/') p++;
    if (!*p) break;
    const char *start = p;
    while (*p && *p != '\\' && *p != '/') p++;
    int len = (int)(p - start);
    if (len == 1 && start[0] == '.') continue;
    if (len == 2 && start[0] == '.' && start[1] == '.') {
      if (count > 0) count--;
      continue;
    }
    if (count < 512 && len < PATH_MAX) {
      segs[count] = start;
      lens[count] = len;
      count++;
    }
  }
  size_t w = 0;
  if (drive) w += (size_t)snprintf(norm + w, sizeof(norm) - w, "%s", drive_buf);
  for (int i = 0; i < count; i++) {
    if (w + (size_t)lens[i] + 2 >= sizeof(norm)) return -1;
    norm[w++] = '\\';
    memcpy(norm + w, segs[i], (size_t)lens[i]);
    w += (size_t)lens[i];
  }
  if (w == 0) norm[w++] = '\\';
  norm[w] = '\0';
  snprintf(out, sz, "%s", norm);
  return 0;
}

long long port_now_ms(void) {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return (long long)((u.QuadPart - 116444736000000000ULL) / 10000ULL);
}

void port_sleep_ms(int ms) {
  Sleep((DWORD)ms);
}

int port_getpid(void) {
  return (int)GetCurrentProcessId();
}

int port_shell_argv(const char *command, const char *argv[6]) {
  const char *ps = getenv("DSHNC_POWERSHELL");
  argv[0] = (ps && *ps) ? ps : "powershell.exe";
  argv[1] = "-NoProfile";
  argv[2] = "-NonInteractive";
  argv[3] = "-Command";
  argv[4] = command;
  argv[5] = NULL;
  return 5;
}

char **port_env_build(const char *const *extra, int extra_count) {
  LPCH block = GetEnvironmentStringsA();
  int count = 0;
  if (block) {
    const char *p = block;
    while (*p) {
      if (strncmp(p, "LC_ALL=", 7) != 0 && strncmp(p, "LANG=", 5) != 0) count++;
      p += strlen(p) + 1;
    }
  }
  char **env = calloc((size_t)count + (size_t)extra_count + 3, sizeof(char *));
  if (!env) {
    if (block) FreeEnvironmentStringsA(block);
    return NULL;
  }
  int i = 0;
  if (block) {
    const char *p = block;
    while (*p) {
      size_t n = strlen(p);
      if (strncmp(p, "LC_ALL=", 7) != 0 && strncmp(p, "LANG=", 5) != 0) {
        env[i] = malloc(n + 1);
        if (env[i]) memcpy(env[i], p, n + 1);
        i++;
      }
      p += n + 1;
    }
    FreeEnvironmentStringsA(block);
  }
  for (int k = 0; k < extra_count; k++) {
    env[i] = _strdup(extra[k]);
    i++;
  }
  env[i++] = _strdup("LC_ALL=C");
  env[i++] = _strdup("LANG=C");
  env[i] = NULL;
  return env;
}

void port_env_free(char **env) {
  if (!env) return;
  for (int i = 0; env[i]; i++) free(env[i]);
  free(env);
}

#else /* POSIX */

int port_stat(const char *path, port_stat_t *st) {
  struct stat s;
  if (stat(path, &s) != 0) return -1;
  memset(st, 0, sizeof(*st));
  st->exists = 1;
  st->is_dir = S_ISDIR(s.st_mode) ? 1 : 0;
  st->size = (long long)s.st_size;
#ifdef __APPLE__
  st->mtime_ms = (long long)s.st_mtimespec.tv_sec * 1000 + s.st_mtimespec.tv_nsec / 1000000;
#else
  st->mtime_ms = (long long)s.st_mtim.tv_sec * 1000 + s.st_mtim.tv_nsec / 1000000;
#endif
  st->mode = (unsigned)(s.st_mode & 0777);
  return 0;
}

int port_lstat_kind(const char *path) {
  port_stat_t st;
  if (port_stat(path, &st) != 0) return -1;
  return st.is_dir ? 1 : 0;
}

int port_mkdir(const char *path, unsigned mode) {
  return mkdir(path, (mode_t)mode) == 0 ? 0 : -1;
}

int port_mkdirs(const char *path) {
  char buf[PATH_MAX];
  snprintf(buf, sizeof(buf), "%s", path);
  for (char *p = buf + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      mkdir(buf, 0755);
      *p = '/';
    }
  }
  if (mkdir(buf, 0755) == 0 || errno == EEXIST) return 0;
  return -1;
}

int port_unlink(const char *path) {
  return unlink(path) == 0 ? 0 : -1;
}

int port_rename(const char *from, const char *to) {
  return rename(from, to) == 0 ? 0 : -1;
}

int port_chmod(const char *path, unsigned mode) {
  return chmod(path, (mode_t)mode) == 0 ? 0 : -1;
}

FILE *port_fopen_new(const char *path, unsigned mode) {
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, (mode_t)(mode ? mode : 0600));
  if (fd < 0) return NULL;
  FILE *f = fdopen(fd, "wb");
  if (!f) {
    close(fd);
    return NULL;
  }
  return f;
}

int port_fd(FILE *f) {
  return fileno(f);
}

FILE *port_fdopen_dup(FILE *f, const char *mode) {
  int fd = dup(fileno(f));
  if (fd < 0) return NULL;
  return fdopen(fd, mode);
}

int port_fchmod_fd(int fd, unsigned mode) {
  return fchmod(fd, (mode_t)mode) == 0 ? 0 : -1;
}

long port_file_size(FILE *f) {
  long pos = ftell(f);
  if (fseek(f, 0, SEEK_END) != 0) return -1;
  long size = ftell(f);
  fseek(f, pos, SEEK_SET);
  return size;
}

int port_seek_start(int fd) {
  return lseek(fd, 0, SEEK_SET) == 0 ? 0 : -1;
}

int port_getcwd(char *out, size_t sz) {
  return getcwd(out, sz) ? 0 : -1;
}

static int path_normalize(const char *in, char *out, size_t sz) {
  const char *segs[512];
  size_t lens[512];
  int count = 0;
  const char *p = in;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *start = p;
    while (*p && *p != '/') p++;
    size_t len = (size_t)(p - start);
    if (len == 1 && start[0] == '.') continue;
    if (len == 2 && start[0] == '.' && start[1] == '.') {
      if (count == 0) return -1;
      count--;
      continue;
    }
    if (count >= 512 || len >= PATH_MAX) return -1;
    segs[count] = start;
    lens[count] = len;
    count++;
  }
  size_t w = 0;
  if (w + 1 >= sz) return -1;
  out[w++] = '/';
  for (int i = 0; i < count; i++) {
    if (w + lens[i] + 2 >= sz) return -1;
    if (i) out[w++] = '/';
    memcpy(out + w, segs[i], lens[i]);
    w += lens[i];
  }
  out[w] = '\0';
  return 0;
}

int port_canonical(const char *input, char *out, size_t sz) {
  char joined[PATH_MAX];
  char absolute[PATH_MAX];
  if (input[0] == '/') {
    snprintf(joined, sizeof(joined), "%s", input);
  } else {
    char cwd[PATH_MAX];
    if (port_getcwd(cwd, sizeof(cwd)) != 0) return -1;
    snprintf(joined, sizeof(joined), "%s/%s", cwd, input);
  }
  if (path_normalize(joined, absolute, sizeof(absolute)) != 0) return -1;
  char resolved[PATH_MAX];
  if (realpath(absolute, resolved)) {
    snprintf(out, sz, "%s", resolved);
    return 0;
  }
  /* the nearest existing parent is resolved, the normalized tail is appended */
  char tail[PATH_MAX] = "";
  char cur[PATH_MAX];
  snprintf(cur, sizeof(cur), "%s", absolute);
  for (;;) {
    char *slash = strrchr(cur, '/');
    if (!slash || slash == cur) break;
    char saved[PATH_MAX];
    snprintf(saved, sizeof(saved), "%s", slash + 1);
    size_t tail_len = strlen(tail);
    if (tail_len + strlen(saved) + 2 < sizeof(tail)) {
      char joined2[PATH_MAX];
      if (tail_len) snprintf(joined2, sizeof(joined2), "%s/%s", saved, tail);
      else snprintf(joined2, sizeof(joined2), "%s", saved);
      snprintf(tail, sizeof(tail), "%s", joined2);
    }
    *slash = '\0';
    if (realpath(cur, resolved)) {
      if (tail[0]) snprintf(out, sz, "%s/%s", resolved, tail);
      else snprintf(out, sz, "%s", resolved);
      return 0;
    }
  }
  snprintf(out, sz, "%s", absolute);
  return 0;
}

long long port_now_ms(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

void port_sleep_ms(int ms) {
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
}

int port_getpid(void) {
  return (int)getpid();
}

int port_shell_argv(const char *command, const char *argv[6]) {
  argv[0] = "/bin/sh";
  argv[1] = "-c";
  argv[2] = command;
  argv[3] = NULL;
  return 3;
}

char **port_env_build(const char *const *extra, int extra_count) {
  extern char **environ;
  int count = 0;
  for (char **e = environ; *e; e++) count++;
  char **env = calloc((size_t)count + (size_t)extra_count + 3, sizeof(char *));
  if (!env) return NULL;
  int i = 0;
  for (char **e = environ; *e; e++) {
    if (strncmp(*e, "LC_ALL=", 7) == 0 || strncmp(*e, "LANG=", 5) == 0 ||
        strncmp(*e, "LC_CTYPE=", 9) == 0 || strncmp(*e, "LC_MESSAGES=", 12) == 0) continue;
    env[i++] = *e;
  }
  for (int k = 0; k < extra_count; k++) env[i++] = (char *)extra[k];
  env[i++] = (char *)"LC_ALL=C";
  env[i++] = (char *)"LANG=C";
  env[i] = NULL;
  return env;
}

void port_env_free(char **env) {
  /* entries are borrowed or arena-owned: only the array itself is ours */
  free(env);
}

#endif

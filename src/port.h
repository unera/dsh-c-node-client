/**
 * The small platform layer: file metadata and operations, the shell command
 * line, the environment and a few clock/path helpers that differ between POSIX
 * and Windows. Nothing here knows about the protocol.
 */
#ifndef CDSHNC_PORT_H
#define CDSHNC_PORT_H

#include <stddef.h>
#include <stdio.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <sys/types.h>
#ifndef __MINGW32__
typedef unsigned int mode_t;
#endif
#ifndef SIGKILL
#define SIGKILL 9
#endif
#ifndef SIGTERM
#define SIGTERM 15
#endif
#ifndef SIGHUP
#define SIGHUP 1
#endif
#ifndef SIGINT
#define SIGINT 2
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & 0170000) == 0040000)
#endif
#endif

typedef struct port_stat {
  int exists;
  int is_dir;
  long long size;
  long long mtime_ms;
  unsigned mode;
} port_stat_t;

/** 0 — the file exists (st filled); -1 — it does not (or cannot be stat'ed). */
int port_stat(const char *path, port_stat_t *st);
int port_lstat_kind(const char *path); /* 0 file, 1 dir; -1 missing (symlinks followed) */

int port_mkdir(const char *path, unsigned mode);
/** Create every parent directory now missing; 0 when the directory exists. */
int port_mkdirs(const char *path);
int port_unlink(const char *path);
int port_rename(const char *from, const char *to);
int port_chmod(const char *path, unsigned mode);
/**
 * Create a new file exclusively (0600 on POSIX) and open it for writing.
 * Returns NULL with errno set when it exists or cannot be created.
 */
FILE *port_fopen_new(const char *path, unsigned mode);
int port_fd(FILE *f);
FILE *port_fdopen_dup(FILE *f, const char *mode);
int port_fchmod_fd(int fd, unsigned mode);
long port_file_size(FILE *f); /* size of an open file, position untouched */
int port_seek_start(int fd);

int port_getcwd(char *out, size_t sz);
/** Absolute, lexically normalized, symlinks resolved where the path exists. */
int port_canonical(const char *input, char *out, size_t sz);

/** Wall clock in milliseconds. */
long long port_now_ms(void);
void port_sleep_ms(int ms);
int port_getpid(void);

/**
 * argv for running a shell command line: `/bin/sh -c <cmd>` on POSIX, PowerShell
 * on Windows (DSHNC_POWERSHELL overrides the executable). Returns the number of
 * entries written to `argv` (command string is stored by the caller).
 */
int port_shell_argv(const char *command, const char *argv[6]);

/** Whether this platform has an isolation runner (bwrap); Windows has none. */
int port_sandbox_supported(void);

/** Environment with LC_ALL/LANG forced to C plus `extra` entries ("K=V"). */
char **port_env_build(const char *const *extra, int extra_count);
void port_env_free(char **env);

#endif

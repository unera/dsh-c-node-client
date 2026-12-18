#include "backing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

static char *g_base;
static size_t g_size;
static size_t g_used;
static char g_path[1024];

static size_t align16(size_t n) {
  return (n + 15) & ~(size_t)15;
}

int backing_init(const char *path, size_t total, char *err, size_t errsz) {
  if (!path || !*path) return 0;
  if (total < 64 * 1024) total = 64 * 1024;
  total = align16(total);
#ifdef _WIN32
  HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL);
  if (file == INVALID_HANDLE_VALUE) {
    snprintf(err, errsz, "cannot create %s (error %lu)", path, (unsigned long)GetLastError());
    return -1;
  }
  if (total > 0x7fffffffULL) total = 0x7fffffffULL;
  LARGE_INTEGER sz;
  sz.QuadPart = (LONGLONG)total;
  if (!SetFilePointerEx(file, sz, NULL, FILE_BEGIN) || !SetEndOfFile(file)) {
    snprintf(err, errsz, "cannot size %s (error %lu)", path, (unsigned long)GetLastError());
    CloseHandle(file);
    return -1;
  }
  HANDLE map = CreateFileMappingA(file, NULL, PAGE_READWRITE, 0, (DWORD)total, NULL);
  CloseHandle(file);
  if (!map) {
    snprintf(err, errsz, "cannot map %s (error %lu)", path, (unsigned long)GetLastError());
    return -1;
  }
  void *base = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, total);
  if (!base) {
    snprintf(err, errsz, "cannot view %s (error %lu)", path, (unsigned long)GetLastError());
    CloseHandle(map);
    return -1;
  }
  g_base = base;
#else
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    snprintf(err, errsz, "cannot create %s: %s", path, strerror(errno));
    return -1;
  }
  if (ftruncate(fd, (off_t)total) != 0) {
    snprintf(err, errsz, "cannot size %s: %s", path, strerror(errno));
    close(fd);
    unlink(path);
    return -1;
  }
#ifdef __linux__
  /* reserve the blocks now if the filesystem can: then a full disk is an
     error here and not a SIGBUS later. Not every fs supports it (ubifs). */
  int fa = posix_fallocate(fd, 0, (off_t)total);
  if (fa == ENOSPC) {
    snprintf(err, errsz, "no space for %zu bytes in %s", total, path);
    close(fd);
    unlink(path);
    return -1;
  }
  /* EOPNOTSUPP / EINVAL: the fs has no preallocation — sparse file, a full disk
     will surface as SIGBUS on a page fault */
#endif
  void *base = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (base == MAP_FAILED) {
    snprintf(err, errsz, "cannot map %s: %s", path, strerror(errno));
    close(fd);
    unlink(path);
    return -1;
  }
  /* the mapping keeps the inode alive: no leftovers, even after a crash */
  unlink(path);
  close(fd);
  g_base = base;
#endif
  g_size = total;
  g_used = 0;
  snprintf(g_path, sizeof(g_path), "%s", path);
  return 0;
}

int backing_enabled(void) {
  return g_base != NULL;
}

size_t backing_size(void) {
  return g_size;
}

const char *backing_path(void) {
  return g_path;
}

void *backing_alloc(size_t size) {
  if (!g_base) return NULL;
  if (size == 0) size = 1;
  size_t need = align16(size);
  if (g_used + need > g_size) return NULL;
  void *p = g_base + g_used;
  g_used += need;
  memset(p, 0, need);
  return p;
}

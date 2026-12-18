/**
 * Allocation accounting for the client's own memory.
 *
 * Every allocation the client makes goes through here, so the control API can
 * show live blocks and bytes, and a test can see a leak as a number that does
 * not go back down. Third-party libraries (libuv, libcurl, libyaml) allocate
 * on their own: their memory is not counted and not ours to free.
 */
#ifndef CDSHNC_MEM_H
#define CDSHNC_MEM_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct mem_stats {
  size_t blocks;       /* live blocks */
  size_t bytes;        /* live bytes */
  size_t peak_bytes;   /* high water mark */
  unsigned long long allocs;
  unsigned long long frees;
} mem_stats_t;

void *mem_alloc(size_t size);
void *mem_calloc(size_t count, size_t size);
void *mem_realloc(void *ptr, size_t size);
void mem_free(void *ptr);
char *mem_strdup(const char *s);
void mem_get_stats(mem_stats_t *out);
/** Live blocks as a JSON array, for leak hunting in tests. */
size_t mem_dump(char *out, size_t cap);

/* The client's own code uses these names; libuv, libcurl and libyaml do not
   see these macros because they live in their own headers. */
#define malloc mem_alloc
#define calloc mem_calloc
#define realloc mem_realloc
#define free mem_free
#define strdup mem_strdup

#endif

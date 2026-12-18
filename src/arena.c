#include "arena.h"

#include "backing.h"
#include "mem.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ARENA_ALIGN 16

static size_t align_up(size_t n) {
  return (n + (ARENA_ALIGN - 1)) & ~(size_t)(ARENA_ALIGN - 1);
}

int arena_init(arena_t *a, size_t size) {
  if (!a) return 0;
  if (size < 1024) size = 1024;
  a->backed = 0;
  a->base = backing_alloc(size);
  if (a->base) {
    a->backed = 1;
  } else {
    a->base = malloc(size);
    if (!a->base) return 0;
  }
  a->size = size;
  a->used = 0;
  a->peak = 0;
  return 1;
}

int arena_init_plain(arena_t *a, size_t size) {
  if (!a) return 0;
  if (size < 1024) size = 1024;
  a->backed = 0;
  a->base = malloc(size);
  if (!a->base) return 0;
  a->size = size;
  a->used = 0;
  a->peak = 0;
  return 1;
}

void arena_destroy(arena_t *a) {
  if (!a) return;
  if (!a->backed) free(a->base);
  a->backed = 0;
  a->base = NULL;
  a->size = 0;
  a->used = 0;
  a->peak = 0;
}

void arena_reset(arena_t *a) {
  if (!a) return;
  a->used = 0;
}

void *arena_alloc(arena_t *a, size_t size) {
  if (!a || !a->base) return NULL;
  if (size == 0) size = 1;
  size_t need = align_up(size);
  if (a->used + need > a->size) return NULL;
  void *p = a->base + a->used;
  a->used += need;
  if (a->used > a->peak) a->peak = a->used;
  memset(p, 0, need); /* deterministic memory: no junk from a previous life */
  return p;
}

void *arena_calloc(arena_t *a, size_t count, size_t size) {
  if (count && size > ((size_t)-1) / count) return NULL;
  return arena_alloc(a, count * size);
}

char *arena_strdup(arena_t *a, const char *s) {
  if (!s) return NULL;
  size_t n = strlen(s) + 1;
  char *out = arena_alloc(a, n);
  if (out) memcpy(out, s, n);
  return out;
}

void *arena_realloc(arena_t *a, void *ptr, size_t old_size, size_t new_size) {
  if (!ptr) return arena_alloc(a, new_size);
  if (new_size <= old_size) return ptr;
  void *fresh = arena_alloc(a, new_size);
  if (!fresh) return NULL;
  memcpy(fresh, ptr, old_size);
  return fresh;
}

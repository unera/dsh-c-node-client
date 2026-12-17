#include "mem.h"

#undef malloc
#undef calloc
#undef realloc
#undef free
#undef strdup

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct mem_block {
  size_t size;
  unsigned long long seq;
  struct mem_block *prev;
  struct mem_block *next;
} mem_block_t;

static mem_stats_t g_stats;
static mem_block_t *g_head;
static unsigned long long g_seq;

static void link_block(mem_block_t *b) {
  b->seq = ++g_seq;
  b->prev = NULL;
  b->next = g_head;
  if (g_head) g_head->prev = b;
  g_head = b;
}

static void unlink_block(mem_block_t *b) {
  if (b->prev) b->prev->next = b->next;
  else g_head = b->next;
  if (b->next) b->next->prev = b->prev;
}

void *mem_alloc(size_t size) {
  mem_block_t *b = malloc(sizeof(*b) + size);
  if (!b) return NULL;
  b->size = size;
  link_block(b);
  g_stats.blocks++;
  g_stats.bytes += size;
  if (g_stats.bytes > g_stats.peak_bytes) g_stats.peak_bytes = g_stats.bytes;
  g_stats.allocs++;
  return b + 1;
}

void *mem_calloc(size_t count, size_t size) {
  size_t total = count * size;
  void *p = mem_alloc(total);
  if (p) memset(p, 0, total);
  return p;
}

void *mem_realloc(void *ptr, size_t size) {
  if (!ptr) return mem_alloc(size);
  mem_block_t *b = ((mem_block_t *)ptr) - 1;
  size_t old = b->size;
  mem_block_t *prev = b->prev;
  mem_block_t *next = b->next;
  unsigned long long seq = b->seq;
  mem_block_t *nb = realloc(b, sizeof(*nb) + size);
  if (!nb) return NULL;
  nb->size = size;
  nb->prev = prev;
  nb->next = next;
  nb->seq = seq;
  if (prev) prev->next = nb;
  else g_head = nb;
  if (next) next->prev = nb;
  g_stats.bytes = g_stats.bytes - old + size;
  if (g_stats.bytes > g_stats.peak_bytes) g_stats.peak_bytes = g_stats.bytes;
  return nb + 1;
}

void mem_free(void *ptr) {
  if (!ptr) return;
  mem_block_t *b = ((mem_block_t *)ptr) - 1;
  unlink_block(b);
  g_stats.blocks--;
  g_stats.bytes -= b->size;
  g_stats.frees++;
  free(b);
}

char *mem_strdup(const char *s) {
  if (!s) return NULL;
  size_t n = strlen(s) + 1;
  char *out = mem_alloc(n);
  if (out) memcpy(out, s, n);
  return out;
}

void mem_get_stats(mem_stats_t *out) {
  if (out) *out = g_stats;
}

size_t mem_dump(char *out, size_t cap) {
  size_t n = 0;
  n += (size_t)snprintf(out + n, cap > n ? cap - n : 0, "[");
  for (mem_block_t *b = g_head; b && n < cap; b = b->next) {
    n += (size_t)snprintf(out + n, cap > n ? cap - n : 0, "%s{\"seq\":%llu,\"size\":%zu}",
                          b == g_head ? "" : ",", b->seq, b->size);
  }
  if (n < cap) n += (size_t)snprintf(out + n, cap - n, "]");
  return n;
}

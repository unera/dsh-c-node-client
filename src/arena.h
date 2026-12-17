/**
 * Bump arena: one allocation at start, reset in O(1), no frees in between.
 *
 * An arena belongs to one unit of work (a command slot, a control connection).
 * When the work is done the whole arena is reset at once. Running out of space
 * is a normal, handled answer: the caller returns an error taken from static
 * memory, so the error path itself never allocates.
 */
#ifndef CDSHNC_ARENA_H
#define CDSHNC_ARENA_H

#include <stddef.h>

typedef struct arena {
  char *base;
  size_t size;
  size_t used;
  size_t peak;
  int backed; /* the block is a slice of the file-backed region: never freed here */
} arena_t;

/** One allocation of `size` bytes for the whole lifetime; 0 on failure. */
int arena_init(arena_t *a, size_t size);
/** An arena that never touches the backing region (temporary, freed by destroy). */
int arena_init_plain(arena_t *a, size_t size);
void arena_destroy(arena_t *a);
/** Reset: everything allocated from it is gone, capacity stays. */
void arena_reset(arena_t *a);

void *arena_alloc(arena_t *a, size_t size);
void *arena_calloc(arena_t *a, size_t count, size_t size);
char *arena_strdup(arena_t *a, const char *s);
/** Grow or shrink a block that came from this arena; NULL when it does not fit. */
void *arena_realloc(arena_t *a, void *ptr, size_t old_size, size_t new_size);

#endif

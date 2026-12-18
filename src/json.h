/**
 * A small JSON reader and writer: just enough for the control API and for the
 * frames of the protocol. Parsing goes into the caller's arena: nothing is
 * freed node by node, the arena is reset as a whole.
 */
#ifndef CDSHNC_JSON_H
#define CDSHNC_JSON_H

#include <stddef.h>

#include "arena.h"

typedef enum {
  J_NULL,
  J_BOOL,
  J_NUM,
  J_STR,
  J_ARR,
  J_OBJ
} jtype_t;

typedef struct jval {
  jtype_t type;
  double num;
  int boolean;
  char *str;
  struct jval **items;   /* array items, or object values */
  char **keys;           /* object keys, NULL for arrays */
  size_t count;
  size_t cap;            /* allocation capacity of items (and keys) */
} jval_t;

/** Parse a NUL-terminated JSON text into the arena. NULL on error, *err gets a message. */
jval_t *json_parse(arena_t *a, const char *text, const char **err);
/** A no-op kept for the call sites: memory belongs to the arena. */
void json_free(jval_t *v);

/** Look up a key in an object; NULL when the value is not an object or has no such key. */
jval_t *json_obj_get(const jval_t *v, const char *key);
const char *json_str(const jval_t *v, const char *fallback);
int json_num(const jval_t *v, int fallback);
int json_bool(const jval_t *v, int fallback);

/** Output buffer: either a fixed block from an arena, or a growing one. */
typedef struct jbuf {
  char *data;
  size_t len;
  size_t cap;
  arena_t *arena;  /* NULL — grow with realloc */
  int oom;         /* set when the next growth did not fit */
} jbuf_t;

void jb_init(jbuf_t *b);
/** Fixed block from the arena; no growth past `cap`. */
void jb_init_arena(jbuf_t *b, arena_t *a, size_t cap);
void jb_free(jbuf_t *b);
void jb_putc(jbuf_t *b, char c);
void jb_puts(jbuf_t *b, const char *s);
void jb_printf(jbuf_t *b, const char *fmt, ...);
/** Append a JSON string literal (with quotes and escaping). */
void jb_json_str(jbuf_t *b, const char *s);

#endif

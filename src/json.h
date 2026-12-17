/**
 * A small JSON reader and writer: just enough for the control API and for the
 * frames of the protocol. No dependencies, C11, no globals.
 */
#ifndef CDSHNC_JSON_H
#define CDSHNC_JSON_H

#include <stddef.h>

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
} jval_t;

/** Parse a NUL-terminated JSON text. Returns NULL on error, *err gets a message. */
jval_t *json_parse(const char *text, const char **err);
void json_free(jval_t *v);

/** Look up a key in an object; NULL when the value is not an object or has no such key. */
jval_t *json_obj_get(const jval_t *v, const char *key);
const char *json_str(const jval_t *v, const char *fallback);
int json_num(const jval_t *v, int fallback);
int json_bool(const jval_t *v, int fallback);

/** Growable output buffer. */
typedef struct jbuf {
  char *data;
  size_t len;
  size_t cap;
} jbuf_t;

void jb_init(jbuf_t *b);
void jb_free(jbuf_t *b);
void jb_putc(jbuf_t *b, char c);
void jb_puts(jbuf_t *b, const char *s);
void jb_printf(jbuf_t *b, const char *fmt, ...);
/** Append a JSON string literal (with quotes and escaping). */
void jb_json_str(jbuf_t *b, const char *s);

#endif

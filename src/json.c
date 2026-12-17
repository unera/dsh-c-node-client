#include "json.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"

/* ── reader ─────────────────────────────────────────────────────────── */

static void skip_ws(const char **p) {
  while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r') (*p)++;
}

static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int read_hex4(const char **p) {
  int value = 0;
  for (int i = 0; i < 4; i++) {
    int d = hexval((*p)[i]);
    if (d < 0) return -1;
    value = value * 16 + d;
  }
  *p += 4;
  return value;
}

static void append_utf8(jbuf_t *b, unsigned cp) {
  if (cp < 0x80) {
    jb_putc(b, (char)cp);
  } else if (cp < 0x800) {
    jb_putc(b, (char)(0xC0 | (cp >> 6)));
    jb_putc(b, (char)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    jb_putc(b, (char)(0xE0 | (cp >> 12)));
    jb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
    jb_putc(b, (char)(0x80 | (cp & 0x3F)));
  } else {
    jb_putc(b, (char)(0xF0 | (cp >> 18)));
    jb_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
    jb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
    jb_putc(b, (char)(0x80 | (cp & 0x3F)));
  }
}

static char *parse_string(const char **p, const char **err) {
  if (**p != '"') {
    *err = "expected a string";
    return NULL;
  }
  (*p)++;
  jbuf_t b;
  jb_init(&b);
  for (;;) {
    char c = **p;
    if (c == '\0') {
      jb_free(&b);
      *err = "unterminated string";
      return NULL;
    }
    if (c == '"') {
      (*p)++;
      break;
    }
    if (c == '\\') {
      (*p)++;
      char e = **p;
      if (e == '\0') {
        jb_free(&b);
        *err = "unterminated escape";
        return NULL;
      }
      (*p)++;
      switch (e) {
        case '"': jb_putc(&b, '"'); break;
        case '\\': jb_putc(&b, '\\'); break;
        case '/': jb_putc(&b, '/'); break;
        case 'b': jb_putc(&b, '\b'); break;
        case 'f': jb_putc(&b, '\f'); break;
        case 'n': jb_putc(&b, '\n'); break;
        case 'r': jb_putc(&b, '\r'); break;
        case 't': jb_putc(&b, '\t'); break;
        case 'u': {
          int cp = read_hex4(p);
          if (cp < 0) {
            jb_free(&b);
            *err = "bad \\u escape";
            return NULL;
          }
          /* a surrogate pair is two escapes, not one */
          if (cp >= 0xD800 && cp <= 0xDBFF && (*p)[0] == '\\' && (*p)[1] == 'u') {
            const char *save = *p;
            *p += 2;
            int low = read_hex4(p);
            if (low >= 0xDC00 && low <= 0xDFFF) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            } else {
              *p = save;
            }
          }
          append_utf8(&b, (unsigned)cp);
          break;
        }
        default:
          jb_free(&b);
          *err = "unknown escape";
          return NULL;
      }
      continue;
    }
    jb_putc(&b, c);
    (*p)++;
  }
  jb_putc(&b, '\0');
  return b.data;
}

static jval_t *parse_value(const char **p, const char **err, int depth);

static jval_t *new_val(jtype_t type) {
  jval_t *v = calloc(1, sizeof(*v));
  if (v) v->type = type;
  return v;
}

static jval_t *parse_array(const char **p, const char **err, int depth) {
  (*p)++; /* [ */
  jval_t *v = new_val(J_ARR);
  if (!v) {
    *err = "out of memory";
    return NULL;
  }
  skip_ws(p);
  if (**p == ']') {
    (*p)++;
    return v;
  }
  for (;;) {
    jval_t *item = parse_value(p, err, depth + 1);
    if (!item) {
      json_free(v);
      return NULL;
    }
    jval_t **next = realloc(v->items, sizeof(*next) * (v->count + 1));
    if (!next) {
      json_free(item);
      json_free(v);
      *err = "out of memory";
      return NULL;
    }
    v->items = next;
    v->items[v->count++] = item;
    skip_ws(p);
    if (**p == ',') {
      (*p)++;
      continue;
    }
    if (**p == ']') {
      (*p)++;
      return v;
    }
    json_free(v);
    *err = "expected ',' or ']'";
    return NULL;
  }
}

static jval_t *parse_object(const char **p, const char **err, int depth) {
  (*p)++; /* { */
  jval_t *v = new_val(J_OBJ);
  if (!v) {
    *err = "out of memory";
    return NULL;
  }
  skip_ws(p);
  if (**p == '}') {
    (*p)++;
    return v;
  }
  for (;;) {
    skip_ws(p);
    char *key = parse_string(p, err);
    if (!key) {
      json_free(v);
      return NULL;
    }
    skip_ws(p);
    if (**p != ':') {
      free(key);
      json_free(v);
      *err = "expected ':'";
      return NULL;
    }
    (*p)++;
    jval_t *item = parse_value(p, err, depth + 1);
    if (!item) {
      free(key);
      json_free(v);
      return NULL;
    }
    char **nkeys = realloc(v->keys, sizeof(*nkeys) * (v->count + 1));
    jval_t **nitems = realloc(v->items, sizeof(*nitems) * (v->count + 1));
    if (!nkeys || !nitems) {
      if (nkeys) v->keys = nkeys;
      if (nitems) v->items = nitems;
      free(key);
      json_free(item);
      json_free(v);
      *err = "out of memory";
      return NULL;
    }
    v->keys = nkeys;
    v->items = nitems;
    v->keys[v->count] = key;
    v->items[v->count] = item;
    v->count++;
    skip_ws(p);
    if (**p == ',') {
      (*p)++;
      continue;
    }
    if (**p == '}') {
      (*p)++;
      return v;
    }
    json_free(v);
    *err = "expected ',' or '}'";
    return NULL;
  }
}

static jval_t *parse_value(const char **p, const char **err, int depth) {
  if (depth > 64) {
    *err = "too deep";
    return NULL;
  }
  skip_ws(p);
  char c = **p;
  if (c == '{') return parse_object(p, err, depth);
  if (c == '[') return parse_array(p, err, depth);
  if (c == '"') {
    jval_t *v = new_val(J_STR);
    if (!v) {
      *err = "out of memory";
      return NULL;
    }
    v->str = parse_string(p, err);
    if (!v->str) {
      free(v);
      return NULL;
    }
    return v;
  }
  if (c == 't' && strncmp(*p, "true", 4) == 0) {
    *p += 4;
    jval_t *v = new_val(J_BOOL);
    if (v) v->boolean = 1;
    return v;
  }
  if (c == 'f' && strncmp(*p, "false", 5) == 0) {
    *p += 5;
    return new_val(J_BOOL);
  }
  if (c == 'n' && strncmp(*p, "null", 4) == 0) {
    *p += 4;
    return new_val(J_NULL);
  }
  if (c == '-' || (c >= '0' && c <= '9')) {
    char *end = NULL;
    double num = strtod(*p, &end);
    if (end == *p) {
      *err = "bad number";
      return NULL;
    }
    *p = end;
    jval_t *v = new_val(J_NUM);
    if (v) v->num = num;
    return v;
  }
  *err = "unexpected character";
  return NULL;
}

jval_t *json_parse(const char *text, const char **err) {
  const char *p = text;
  *err = NULL;
  jval_t *v = parse_value(&p, err, 0);
  if (!v) return NULL;
  skip_ws(&p);
  if (*p != '\0') {
    json_free(v);
    *err = "trailing characters";
    return NULL;
  }
  return v;
}

void json_free(jval_t *v) {
  if (!v) return;
  if (v->type == J_STR) free(v->str);
  for (size_t i = 0; i < v->count; i++) {
    if (v->keys) free(v->keys[i]);
    json_free(v->items[i]);
  }
  free(v->keys);
  free(v->items);
  free(v);
}

jval_t *json_obj_get(const jval_t *v, const char *key) {
  if (!v || v->type != J_OBJ) return NULL;
  for (size_t i = 0; i < v->count; i++) {
    if (strcmp(v->keys[i], key) == 0) return v->items[i];
  }
  return NULL;
}

const char *json_str(const jval_t *v, const char *fallback) {
  return (v && v->type == J_STR) ? v->str : fallback;
}

int json_num(const jval_t *v, int fallback) {
  return (v && v->type == J_NUM) ? (int)v->num : fallback;
}

int json_bool(const jval_t *v, int fallback) {
  return (v && v->type == J_BOOL) ? v->boolean : fallback;
}

/* ── writer ─────────────────────────────────────────────────────────── */

static void jb_reserve(jbuf_t *b, size_t extra) {
  if (b->len + extra + 1 <= b->cap) return;
  size_t cap = b->cap ? b->cap : 256;
  while (cap < b->len + extra + 1) cap *= 2;
  char *next = realloc(b->data, cap);
  if (!next) return; /* out of memory: keep what we have */
  b->data = next;
  b->cap = cap;
}

void jb_init(jbuf_t *b) {
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

void jb_free(jbuf_t *b) {
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

void jb_putc(jbuf_t *b, char c) {
  jb_reserve(b, 1);
  if (b->len + 1 < b->cap + 1 && b->data) {
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
  }
}

void jb_puts(jbuf_t *b, const char *s) {
  size_t n = strlen(s);
  jb_reserve(b, n);
  if (!b->data) return;
  memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = '\0';
}

void jb_printf(jbuf_t *b, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  va_list ap2;
  va_copy(ap2, ap);
  int need = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (need > 0) {
    jb_reserve(b, (size_t)need);
    if (b->data) {
      vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap2);
      b->len += (size_t)need;
    }
  }
  va_end(ap2);
}

void jb_json_str(jbuf_t *b, const char *s) {
  jb_putc(b, '"');
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    switch (*p) {
      case '"': jb_puts(b, "\\\""); break;
      case '\\': jb_puts(b, "\\\\"); break;
      case '\n': jb_puts(b, "\\n"); break;
      case '\r': jb_puts(b, "\\r"); break;
      case '\t': jb_puts(b, "\\t"); break;
      case '\b': jb_puts(b, "\\b"); break;
      case '\f': jb_puts(b, "\\f"); break;
      default:
        if (*p < 0x20) jb_printf(b, "\\u%04x", *p);
        else jb_putc(b, (char)*p);
    }
  }
  jb_putc(b, '"');
}

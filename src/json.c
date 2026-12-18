#include "json.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mem.h"

/* ── reader ─────────────────────────────────────────────────────────── */

typedef struct {
  arena_t *a;
  const char *p;
  const char *err;
} json_ctx_t;

static void skip_ws(json_ctx_t *c) {
  while (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r') c->p++;
}

static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int read_hex4(json_ctx_t *c) {
  int value = 0;
  for (int i = 0; i < 4; i++) {
    int d = hexval(c->p[i]);
    if (d < 0) return -1;
    value = value * 16 + d;
  }
  c->p += 4;
  return value;
}

static size_t utf8_len(unsigned cp) {
  return cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
}

static char *utf8_put(char *out, unsigned cp) {
  if (cp < 0x80) {
    *out++ = (char)cp;
  } else if (cp < 0x800) {
    *out++ = (char)(0xC0 | (cp >> 6));
    *out++ = (char)(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    *out++ = (char)(0xE0 | (cp >> 12));
    *out++ = (char)(0x80 | ((cp >> 6) & 0x3F));
    *out++ = (char)(0x80 | (cp & 0x3F));
  } else {
    *out++ = (char)(0xF0 | (cp >> 18));
    *out++ = (char)(0x80 | ((cp >> 12) & 0x3F));
    *out++ = (char)(0x80 | ((cp >> 6) & 0x3F));
    *out++ = (char)(0x80 | (cp & 0x3F));
  }
  return out;
}

/* Two passes: the first measures, the second writes — a string lands in the
 * arena once, with no growing buffer and no copy. */
static const char *scan_string(const char *q, size_t *out_len, const char **err) {
  size_t len = 0;
  while (*q != '"') {
    char ch = *q;
    if (ch == '\0') {
      *err = "unterminated string";
      return NULL;
    }
    if (ch != '\\') {
      len++;
      q++;
      continue;
    }
    q++;
    char e = *q;
    if (e == '\0') {
      *err = "unterminated escape";
      return NULL;
    }
    switch (e) {
      case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't':
        len++;
        q++;
        break;
      case 'u': {
        int h[4];
        for (int i = 0; i < 4; i++) {
          h[i] = hexval(q[1 + i]);
          if (h[i] < 0) {
            *err = "bad \\u escape";
            return NULL;
          }
        }
        unsigned cp = (unsigned)((h[0] << 12) | (h[1] << 8) | (h[2] << 4) | h[3]);
        q += 5;
        if (cp >= 0xD800 && cp <= 0xDBFF && q[0] == '\\' && q[1] == 'u') {
          int l[4];
          int ok = 1;
          for (int i = 0; i < 4; i++) {
            l[i] = hexval(q[2 + i]);
            if (l[i] < 0) ok = 0;
          }
          if (ok) {
            unsigned low = (unsigned)((l[0] << 12) | (l[1] << 8) | (l[2] << 4) | l[3]);
            if (low >= 0xDC00 && low <= 0xDFFF) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
              q += 6;
            }
          }
        }
        if (cp == 0) {
          *err = "\\u0000 is not supported in a C string";
          return NULL;
        }
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD; /* unpaired surrogate */
        len += utf8_len(cp);
        break;
      }
      default:
        *err = "unknown escape";
        return NULL;
    }
  }
  *out_len = len;
  return q;
}

static char *parse_string(json_ctx_t *c) {
  if (*c->p != '"') {
    c->err = "expected a string";
    return NULL;
  }
  const char *q = c->p + 1;
  size_t len = 0;
  const char *close = scan_string(q, &len, &c->err);
  if (!close) return NULL;
  char *out = arena_alloc(c->a, len + 1);
  if (!out) {
    c->err = "arena is full";
    return NULL;
  }
  char *w = out;
  while (q < close) {
    if (*q != '\\') {
      *w++ = *q++;
      continue;
    }
    q++;
    char e = *q++;
    switch (e) {
      case '"': *w++ = '"'; break;
      case '\\': *w++ = '\\'; break;
      case '/': *w++ = '/'; break;
      case 'b': *w++ = '\b'; break;
      case 'f': *w++ = '\f'; break;
      case 'n': *w++ = '\n'; break;
      case 'r': *w++ = '\r'; break;
      case 't': *w++ = '\t'; break;
      case 'u': {
        int h[4];
        for (int i = 0; i < 4; i++) h[i] = hexval(q[i]);
        q += 4;
        unsigned cp = (unsigned)((h[0] << 12) | (h[1] << 8) | (h[2] << 4) | h[3]);
        if (cp >= 0xD800 && cp <= 0xDBFF && q[0] == '\\' && q[1] == 'u') {
          int l[4];
          for (int i = 0; i < 4; i++) l[i] = hexval(q[2 + i]);
          unsigned low = (unsigned)((l[0] << 12) | (l[1] << 8) | (l[2] << 4) | l[3]);
          if (low >= 0xDC00 && low <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            q += 6;
          }
        }
        if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
        w = utf8_put(w, cp);
        break;
      }
      default: break;
    }
  }
  *w = '\0';
  c->p = close + 1;
  return out;
}

static jval_t *new_val(json_ctx_t *c, jtype_t type) {
  jval_t *v = arena_alloc(c->a, sizeof(*v));
  if (!v) {
    c->err = "arena is full";
    return NULL;
  }
  v->type = type;
  return v;
}

static jval_t *parse_value(json_ctx_t *c, int depth);

static int push_item(json_ctx_t *c, jval_t *v, char *key, jval_t *item) {
  if (v->count >= v->cap) {
    size_t newcap = v->cap ? v->cap * 2 : 8;
    jval_t **nitems = arena_alloc(c->a, sizeof(*nitems) * newcap);
    if (!nitems) {
      c->err = "arena is full";
      return 0;
    }
    for (size_t i = 0; i < v->count; i++) nitems[i] = v->items[i];
    v->items = nitems;
    if (v->type == J_OBJ) {
      char **nkeys = arena_alloc(c->a, sizeof(*nkeys) * newcap);
      if (!nkeys) {
        c->err = "arena is full";
        return 0;
      }
      for (size_t i = 0; i < v->count; i++) nkeys[i] = v->keys[i];
      v->keys = nkeys;
    }
    v->cap = newcap;
  }
  v->items[v->count] = item;
  if (v->type == J_OBJ) v->keys[v->count] = key;
  v->count++;
  return 1;
}

static jval_t *parse_array(json_ctx_t *c, int depth) {
  c->p++; /* [ */
  jval_t *v = new_val(c, J_ARR);
  if (!v) return NULL;
  skip_ws(c);
  if (*c->p == ']') {
    c->p++;
    return v;
  }
  for (;;) {
    jval_t *item = parse_value(c, depth + 1);
    if (!item) return NULL;
    if (!push_item(c, v, NULL, item)) return NULL;
    skip_ws(c);
    if (*c->p == ',') {
      c->p++;
      continue;
    }
    if (*c->p == ']') {
      c->p++;
      return v;
    }
    c->err = "expected ',' or ']'";
    return NULL;
  }
}

static jval_t *parse_object(json_ctx_t *c, int depth) {
  c->p++; /* { */
  jval_t *v = new_val(c, J_OBJ);
  if (!v) return NULL;
  skip_ws(c);
  if (*c->p == '}') {
    c->p++;
    return v;
  }
  for (;;) {
    skip_ws(c);
    char *key = parse_string(c);
    if (!key) return NULL;
    skip_ws(c);
    if (*c->p != ':') {
      c->err = "expected ':'";
      return NULL;
    }
    c->p++;
    jval_t *item = parse_value(c, depth + 1);
    if (!item) return NULL;
    if (!push_item(c, v, key, item)) return NULL;
    skip_ws(c);
    if (*c->p == ',') {
      c->p++;
      continue;
    }
    if (*c->p == '}') {
      c->p++;
      return v;
    }
    c->err = "expected ',' or '}'";
    return NULL;
  }
}

static jval_t *parse_value(json_ctx_t *c, int depth) {
  if (depth > 64) {
    c->err = "too deep";
    return NULL;
  }
  skip_ws(c);
  char ch = *c->p;
  if (ch == '{') return parse_object(c, depth);
  if (ch == '[') return parse_array(c, depth);
  if (ch == '"') {
    jval_t *v = new_val(c, J_STR);
    if (!v) return NULL;
    v->str = parse_string(c);
    if (!v->str) return NULL;
    return v;
  }
  if (ch == 't' && strncmp(c->p, "true", 4) == 0) {
    c->p += 4;
    jval_t *v = new_val(c, J_BOOL);
    if (v) v->boolean = 1;
    return v;
  }
  if (ch == 'f' && strncmp(c->p, "false", 5) == 0) {
    c->p += 5;
    return new_val(c, J_BOOL);
  }
  if (ch == 'n' && strncmp(c->p, "null", 4) == 0) {
    c->p += 4;
    return new_val(c, J_NULL);
  }
  if (ch == '-' || (ch >= '0' && ch <= '9')) {
    char *end = NULL;
    double num = strtod(c->p, &end);
    if (end == c->p) {
      c->err = "bad number";
      return NULL;
    }
    if (num != num || num == (double)1.0 / 0.0 || num == (double)-1.0 / 0.0) {
      c->err = "number out of range";
      return NULL;
    }
    /* JSON numbers end at a delimiter: "-inf", "0x10", "1." are not JSON */
    char after = *end;
    if (after && after != ' ' && after != '\t' && after != '\n' && after != '\r' &&
        after != ',' && after != ']' && after != '}' && after != ':') {
      c->err = "bad number";
      return NULL;
    }
    c->p = end;
    jval_t *v = new_val(c, J_NUM);
    if (v) v->num = num;
    return v;
  }
  c->err = "unexpected character";
  return NULL;
}

jval_t *json_parse(arena_t *a, const char *text, const char **err) {
  json_ctx_t c;
  c.a = a;
  c.p = text;
  c.err = NULL;
  jval_t *v = parse_value(&c, 0);
  if (!v) {
    if (err) *err = c.err ? c.err : "parse error";
    return NULL;
  }
  skip_ws(&c);
  if (*c.p != '\0') {
    if (err) *err = "trailing characters";
    return NULL;
  }
  if (err) *err = NULL;
  return v;
}

void json_free(jval_t *v) {
  (void)v; /* arena memory: nothing to free */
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

static int jb_grow(jbuf_t *b, size_t extra) {
  if (b->len + extra + 1 <= b->cap) return 1;
  if (b->arena) {
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + extra + 1) cap *= 2;
    char *next = arena_alloc(b->arena, cap);
    if (!next) {
      b->oom = 1;
      return 0;
    }
    if (b->len && b->data) memcpy(next, b->data, b->len);
    b->data = next;
    b->cap = cap;
    return 1;
  }
  size_t cap = b->cap ? b->cap : 256;
  while (cap < b->len + extra + 1) cap *= 2;
  char *next = realloc(b->data, cap);
  if (!next) {
    b->oom = 1;
    return 0;
  }
  b->data = next;
  b->cap = cap;
  return 1;
}

void jb_init(jbuf_t *b) {
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
  b->arena = NULL;
  b->oom = 0;
}

void jb_init_arena(jbuf_t *b, arena_t *a, size_t cap) {
  b->arena = a;
  b->cap = cap;
  b->len = 0;
  b->oom = 0;
  b->data = cap ? arena_alloc(a, cap) : NULL;
  if (!b->data) b->oom = 1;
}

void jb_free(jbuf_t *b) {
  if (!b->arena) free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
  b->arena = NULL;
}

void jb_putc(jbuf_t *b, char c) {
  if (b->oom) return;
  if (!jb_grow(b, 1)) return;
  b->data[b->len++] = c;
  b->data[b->len] = '\0';
}

void jb_puts(jbuf_t *b, const char *s) {
  if (b->oom) return;
  size_t n = strlen(s);
  if (!jb_grow(b, n)) return;
  memcpy(b->data + b->len, s, n);
  b->len += n;
  b->data[b->len] = '\0';
}

void jb_printf(jbuf_t *b, const char *fmt, ...) {
  if (b->oom) return;
  va_list ap;
  va_start(ap, fmt);
  va_list ap2;
  va_copy(ap2, ap);
  int need = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (need > 0 && jb_grow(b, (size_t)need)) {
    vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap2);
    b->len += (size_t)need;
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

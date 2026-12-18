#include "http.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "mem.h"

#define CONN_ARENA (64 * 1024)
#define CONN_READ_CHUNK 4096
#define EXTRA_WAITING 8



enum { CONN_FREE = 0, CONN_WAITING, CONN_ACTIVE, CONN_CLOSING };

typedef struct conn conn_t;
struct http_conn { int unused; }; /* http_conn_t is cast from conn_t* */


typedef struct http_server {
  uv_loop_t *loop;
  app_t *app;
  http_handler_t *handler;
  uv_tcp_t tcp;
  uv_pipe_t pipe;
  int is_pipe;
  int started;
  int closed;
  char address[512];
  char pipe_path[512];

  int slots;            /* how many connections are served at once */
  int active;
  conn_t *conns;        /* the pool */
  int conn_count;
  conn_t *waiting;      /* FIFO of accepted connections waiting for a slot */
  conn_t *waiting_tail;
} http_server_t;

struct conn {
  http_server_t *srv;
  int state;
  union {
    uv_pipe_t pipe;
    uv_tcp_t tcp;
  } h;
  uv_stream_t *stream;
  uv_write_t write_req;
  int counted; /* contributes to srv->active */
  arena_t arena;
  char rbuf[CONN_READ_CHUNK]; /* read buffer, reused for every read of this conn */
  char *req;                  /* accumulated request bytes, from the arena */
  size_t req_len;
  int req_cap;
  jbuf_t out;                 /* the answer, from the arena */
  conn_t *next;
};

size_t http_pool_bytes(const app_t *app) {
  int slots = app->cfg.control_slots > 0 ? app->cfg.control_slots : 5;
  return (size_t)(slots + EXTRA_WAITING) * CONN_ARENA;
}

static void start_conn_read(conn_t *c);
static void accept_next_waiting(http_server_t *srv);

/* ── request parsing ─────────────────────────────────────────────────── */

typedef struct {
  char method[16];
  char target[2048];
  char authorization[512];
  size_t content_length;
  size_t header_end;
} parsed_t;

static int ci_equal(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
  }
  return 1;
}

static int header_value(const char *headers, size_t len, const char *name, char *out, size_t outsz) {
  size_t nlen = strlen(name);
  const char *p = headers;
  const char *end = headers + len;
  while (p < end) {
    const char *line_end = memchr(p, '\n', (size_t)(end - p));
    if (!line_end) line_end = end;
    if ((size_t)(line_end - p) > nlen && ci_equal(p, name, nlen) && p[nlen] == ':') {
      const char *v = p + nlen + 1;
      while (v < line_end && (*v == ' ' || *v == '\t')) v++;
      const char *ve = line_end;
      while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t')) ve--;
      size_t n = (size_t)(ve - v);
      if (n >= outsz) n = outsz - 1;
      memcpy(out, v, n);
      out[n] = '\0';
      return 1;
    }
    p = line_end;
    if (p < end && *p == '\n') p++;
  }
  return 0;
}

static const char *find_headers_end(const char *buf, size_t len) {
  if (len < 4) return NULL;
  for (size_t i = 0; i + 4 <= len; i++) {
    if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') return buf + i;
  }
  return NULL;
}

static int parse_request(const char *buf, size_t len, parsed_t *out, int *too_large) {
  const char *end = find_headers_end(buf, len);
  if (!end) {
    if (len > 16 * 1024) *too_large = 1;
    return 0;
  }
  size_t header_len = (size_t)(end - buf);
  out->header_end = header_len + 4;

  const char *line_end = memchr(buf, '\r', header_len);
  if (!line_end) return -1;
  size_t line_len = (size_t)(line_end - buf);
  const char *sp1 = memchr(buf, ' ', line_len);
  if (!sp1) return -1;
  const char *sp2 = memchr(sp1 + 1, ' ', (size_t)(line_end - (sp1 + 1)));
  if (!sp2) return -1;
  size_t mlen = (size_t)(sp1 - buf);
  size_t tlen = (size_t)(sp2 - (sp1 + 1));
  if (mlen == 0 || mlen >= sizeof(out->method) || tlen == 0 || tlen >= sizeof(out->target)) return -1;
  memcpy(out->method, buf, mlen);
  out->method[mlen] = '\0';
  memcpy(out->target, sp1 + 1, tlen);
  out->target[tlen] = '\0';

  out->authorization[0] = '\0';
  header_value(buf, header_len, "Authorization", out->authorization, sizeof(out->authorization));

  char cl[32];
  out->content_length = 0;
  if (header_value(buf, header_len, "Content-Length", cl, sizeof(cl))) {
    char *e = NULL;
    unsigned long v = strtoul(cl, &e, 10);
    if (e == cl) return -1;
    while (*e == ' ' || *e == '\t') e++;
    if (*e != '\0') return -1;
    out->content_length = (size_t)v;
    if (out->content_length > CONN_ARENA / 2) {
      *too_large = 1;
      return -1;
    }
  }
  if (len < out->header_end + out->content_length) return 0;
  return 1;
}

static const char *reason_of(int code) {
  switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    default: return "OK";
  }
}

/* ── connections ─────────────────────────────────────────────────────── */

static void on_conn_close(uv_handle_t *h);

static void conn_close(conn_t *c) {
  if (c->state == CONN_CLOSING || c->state == CONN_FREE) return;
  c->state = CONN_CLOSING;
  uv_read_stop(c->stream);
  uv_close((uv_handle_t *)c->stream, on_conn_close);
}

static void on_write_done(uv_write_t *req, int status) {
  conn_t *c = req->data;
  (void)status;
  if (c->state == CONN_CLOSING) {
    uv_close((uv_handle_t *)c->stream, on_conn_close);
  }

}

static void respond(conn_t *c, int code, const char *content_type, const char *body, size_t body_len) {
  jbuf_t full;
  jb_init_arena(&full, &c->arena, 512 + body_len + 64);
  if (full.oom) {
    conn_close(c);
    return;
  }
  jb_printf(&full, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
            code, reason_of(code), content_type, body_len);
  if (body_len && body) {
    jb_putc(&full, '\0');
    full.len--;
    size_t need = full.len + body_len;
    if (need + 1 > full.cap) {
      conn_close(c);
      return;
    }
    memcpy(full.data + full.len, body, body_len);
    full.len = need;
    full.data[full.len] = '\0';
  }
  uv_read_stop(c->stream);
  uv_buf_t wb = uv_buf_init(full.data, (unsigned int)full.len);
  c->write_req.data = c;
  if (uv_write(&c->write_req, c->stream, &wb, 1, on_write_done) != 0) {
    conn_close(c);
    return;
  }
  /* the write owns the buffer now; the arena stays intact until the
     connection is closed, and the slot is reused only after that */
  c->state = CONN_CLOSING;
}

static void conn_free_slot(conn_t *c) {
  arena_reset(&c->arena);
  c->req = NULL;
  c->req_len = 0;
  c->req_cap = 0;
  c->out.data = NULL;
  c->out.len = 0;
  c->out.cap = 0;
  c->out.oom = 0;
  c->state = CONN_FREE;
}

static void on_conn_close(uv_handle_t *h) {
  conn_t *c = h->data;
  http_server_t *srv = c->srv;
  if (c->counted) {
    srv->active--;
    c->counted = 0;
  }
  conn_free_slot(c);
  if (!srv->closed) accept_next_waiting(srv);
}

static void on_alloc(uv_handle_t *handle, size_t suggested, uv_buf_t *buf) {
  conn_t *c = handle->data;
  (void)suggested;
  buf->base = c->rbuf;
  buf->len = sizeof(c->rbuf);
}

static void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf);

static void start_conn_read(conn_t *c) {
  uv_read_start(c->stream, on_alloc, on_read);
}

static void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
  conn_t *c = stream->data;
  if (nread <= 0) {
    if (nread < 0) conn_close(c);
    return;
  }
  if (c->req_len + (size_t)nread + 1 > (size_t)c->req_cap) {
    size_t cap = (size_t)c->req_cap ? (size_t)c->req_cap : 2048;
    while (cap < c->req_len + (size_t)nread + 1) cap *= 2;
    char *next = arena_alloc(&c->arena, cap);
    if (!next) {
      {
        static const char m[] = "{\"code\":\"too_large\",\"message\":\"request does not fit the connection arena\"}";
        respond(c, 413, "application/json; charset=utf-8", m, strlen(m));
      }
      return;
    }
    if (c->req_len) memcpy(next, c->req, c->req_len);
    c->req = next;
    c->req_cap = (int)cap;
  }
  memcpy(c->req + c->req_len, buf->base, (size_t)nread);
  c->req_len += (size_t)nread;
  c->req[c->req_len] = '\0';

  parsed_t req;
  int too_large = 0;
  int r = parse_request(c->req, c->req_len, &req, &too_large);
  if (r == 0) return;
  if (r < 0) {
    if (too_large) {
      static const char m[] = "{\"code\":\"too_large\",\"message\":\"request too large\"}";
      respond(c, 413, "application/json; charset=utf-8", m, strlen(m));
    } else {
      static const char m[] = "{\"code\":\"bad_request\",\"message\":\"malformed request\"}";
      respond(c, 400, "application/json; charset=utf-8", m, strlen(m));
    }
    return;
  }

  const char *body = c->req + req.header_end;
  size_t body_len = req.content_length;

  http_server_t *srv = c->srv;
  const char *need = (srv && srv->app) ? srv->app->cfg.control_token : "";
  if (need[0]) {
    char expected[600];
    snprintf(expected, sizeof(expected), "Bearer %s", need);
    if (strcmp(req.authorization, expected) != 0) {
      static const char m[] = "{\"code\":\"unauthorized\",\"message\":\"Authorization: Bearer <controlToken> is required\"}";
      respond(c, 401, "application/json; charset=utf-8", m, strlen(m));
      return;
    }
  }

  jbuf_t out;
  jb_init(&out);
  const char *ctype = "application/json; charset=utf-8";
  int code = srv && srv->app && srv->handler && srv->handler->route
    ? srv->handler->route(srv->app, req.method, req.target, body, body_len, &c->arena, &out, &ctype, (http_conn_t *)c)
    : 500;
  if (code == -1) {
    /* the answer will be sent later: the connection stays open and holds its slot */
    uv_read_stop(c->stream);
    return;
  }
  if (code <= 0) {
    code = 500;
    out.len = 0;
    jb_puts(&out, "{\"code\":\"internal\",\"message\":\"no route\"}");
  }
  respond(c, code, ctype, out.data ? out.data : "", out.len);
}

static void on_connection(uv_stream_t *server_stream, int status) {
  if (status < 0) return;
  http_server_t *srv = server_stream->data;
  conn_t *c = NULL;
  for (int i = 0; i < srv->conn_count; i++) {
    if (srv->conns[i].state == CONN_FREE) {
      c = &srv->conns[i];
      break;
    }
  }
  if (!c) return; /* the pool is full: the connection stays in the backlog */
  c->srv = srv;
  c->stream = (uv_stream_t *)&c->h;
  if (srv->is_pipe) {
    uv_pipe_init(srv->loop, &c->h.pipe, 0);
  } else {
    uv_tcp_init(srv->loop, &c->h.tcp);
  }
  c->stream->data = c;
  if (uv_accept(server_stream, c->stream) != 0) {
    uv_close((uv_handle_t *)c->stream, on_conn_close);
    c->state = CONN_CLOSING;
    return;
  }
  srv->active++;
  c->counted = 1;
  if (srv->active <= srv->slots) {
    c->state = CONN_ACTIVE;
    start_conn_read(c);
    return;
  }
  /* no free slot: the connection waits, accepted but not read */
  c->state = CONN_WAITING;
  c->next = NULL;
  if (srv->waiting_tail) srv->waiting_tail->next = c;
  else srv->waiting = c;
  srv->waiting_tail = c;
}

static void accept_next_waiting(http_server_t *srv) {
  if (!srv->waiting || srv->active >= srv->slots) return;
  conn_t *c = srv->waiting;
  srv->waiting = c->next;
  if (!srv->waiting) srv->waiting_tail = NULL;
  c->next = NULL;
  c->state = CONN_ACTIVE;
  start_conn_read(c);
}

/* ── server lifecycle ────────────────────────────────────────────────── */

int http_server_start(uv_loop_t *loop, const char *spec, app_t *app, http_handler_t *handler,
                      int slots, http_server_t **out, char *err, size_t errsz) {
  http_server_t *srv = calloc(1, sizeof(*srv));
  if (!srv) {
    snprintf(err, errsz, "out of memory");
    return -1;
  }
  srv->loop = loop;
  srv->app = app;
  srv->handler = handler;
  if (slots < 1) slots = 1;
  if (slots > 512) slots = 512;
  srv->slots = slots;
  srv->conn_count = slots + EXTRA_WAITING;
  srv->conns = calloc((size_t)srv->conn_count, sizeof(conn_t));
  if (!srv->conns) {
    snprintf(err, errsz, "out of memory");
    free(srv);
    return -1;
  }
  for (int i = 0; i < srv->conn_count; i++) {
    if (!arena_init(&srv->conns[i].arena, CONN_ARENA)) {
      snprintf(err, errsz, "out of memory");
      free(srv->conns);
      free(srv);
      return -1;
    }
  }
  uv_stream_t *stream;

  if (strncmp(spec, "unix:", 5) == 0) {
#ifdef _WIN32
    snprintf(err, errsz, "unix sockets are not supported here: use tcp:127.0.0.1:PORT");
    free(srv->conns);
    free(srv);
    return -1;
#else
    const char *path = spec + 5;
    if (!*path) {
      snprintf(err, errsz, "empty unix socket path");
      free(srv);
      return -1;
    }
    srv->is_pipe = 1;
    unlink(path);
    uv_pipe_init(loop, &srv->pipe, 0);
    snprintf(srv->pipe_path, sizeof(srv->pipe_path), "%s", path);
    mode_t old_umask = umask(0177);
    int r = uv_pipe_bind(&srv->pipe, path);
    umask(old_umask);
    if (r < 0) {
      snprintf(err, errsz, "bind %s: %s", path, uv_strerror(r));
      free(srv);
      return -1;
    }
    chmod(path, 0600);
    snprintf(srv->address, sizeof(srv->address), "unix:%s", path);
    stream = (uv_stream_t *)&srv->pipe;
#endif
  } else if (strncmp(spec, "tcp:", 4) == 0) {
    const char *addr = spec + 4;
    char host[128];
    unsigned port = 0;
    const char *colon = strrchr(addr, ':');
    if (!colon) {
      snprintf(err, errsz, "expected tcp:host:port");
      free(srv);
      return -1;
    }
    size_t hlen = (size_t)(colon - addr);
    if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
    memcpy(host, addr, hlen);
    host[hlen] = '\0';
    port = (unsigned)strtoul(colon + 1, NULL, 10);
    uv_tcp_init(loop, &srv->tcp);
    struct sockaddr_in a4;
    struct sockaddr_in6 a6;
    int r;
    if (uv_ip4_addr(host, (int)port, &a4) == 0) {
      r = uv_tcp_bind(&srv->tcp, (const struct sockaddr *)&a4, 0);
    } else if (uv_ip6_addr(host, (int)port, &a6) == 0) {
      r = uv_tcp_bind(&srv->tcp, (const struct sockaddr *)&a6, 0);
    } else {
      snprintf(err, errsz, "bad host %s", host);
      free(srv);
      return -1;
    }
    if (r < 0) {
      snprintf(err, errsz, "bind %s:%u: %s", host, port, uv_strerror(r));
      free(srv);
      return -1;
    }
    struct sockaddr_storage ss;
    int slen = sizeof(ss);
    if (uv_tcp_getsockname(&srv->tcp, (struct sockaddr *)&ss, &slen) == 0 && ss.ss_family == AF_INET) {
      struct sockaddr_in *in = (struct sockaddr_in *)&ss;
      snprintf(srv->address, sizeof(srv->address), "tcp:%s:%u", host, ntohs(in->sin_port));
    } else {
      snprintf(srv->address, sizeof(srv->address), "tcp:%s:%u", host, port);
    }
    stream = (uv_stream_t *)&srv->tcp;
  } else {
    snprintf(err, errsz, "listen spec must start with unix: or tcp:");
    free(srv);
    return -1;
  }

  stream->data = srv;
  int r = uv_listen(stream, 128, on_connection);
  if (r < 0) {
    snprintf(err, errsz, "listen: %s", uv_strerror(r));
    free(srv);
    return -1;
  }
  srv->started = 1;
  *out = srv;
  return 0;
}

void http_reply(http_conn_t *conn, int code, const char *content_type, const char *body, size_t len) {
  conn_t *c = (conn_t *)conn;
  if (!c || !c->stream) return;
  if (code <= 0) code = 200;
  respond(c, code, content_type ? content_type : "application/json; charset=utf-8", body ? body : "", len);
}

void http_server_close(http_server_t *srv) {
  if (!srv || srv->closed) return;
  srv->closed = 1;
  /* accepted connections keep the loop alive: close them too, otherwise a
     client that holds an idle socket would block the shutdown forever */
  srv->waiting = NULL;
  srv->waiting_tail = NULL;
  for (int i = 0; i < srv->conn_count; i++) {
    conn_t *c = &srv->conns[i];
    if (c->state == CONN_FREE || c->state == CONN_CLOSING) continue;
    c->state = CONN_CLOSING;
    if (c->stream) {
      uv_read_stop(c->stream);
      uv_close((uv_handle_t *)c->stream, on_conn_close);
    }
  }
  uv_stream_t *stream = srv->is_pipe ? (uv_stream_t *)&srv->pipe : (uv_stream_t *)&srv->tcp;
  uv_close((uv_handle_t *)stream, NULL);
  if (srv->is_pipe && srv->pipe_path[0]) {
#ifndef _WIN32
    unlink(srv->pipe_path);
#endif
  }
}

const char *http_server_address(const http_server_t *srv) {
  return srv ? srv->address : "";
}

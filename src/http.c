#include "http.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#include "mem.h"
#endif

#define MAX_REQUEST (4 * 1024 * 1024)

typedef struct conn {
  struct http_server *srv;
  uv_stream_t *stream;      /* uv_tcp_t or uv_pipe_t, owned by this conn */
  uv_write_t write_req;
  uv_shutdown_t shutdown_req;
  char *buf;
  size_t len;
  size_t cap;
  char *out;                /* response box, lives until conn_close */
  size_t out_len;
} conn_t;

struct http_server {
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
};

static void on_alloc(uv_handle_t *handle, size_t suggested, uv_buf_t *buf);
static void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf);
static void respond(conn_t *c, int code, const char *content_type, const char *body, size_t body_len);

static void conn_free(conn_t *c) {
  free(c->buf);
  free(c->out);
  free(c);
}

static void on_conn_close(uv_handle_t *handle) {
  conn_t *c = handle->data;
  /* the stream handle is allocated per connection, next to conn_t */
  free(handle);
  conn_free(c);
}

static void close_conn(conn_t *c) {
  if (!c->stream) return;
  uv_close((uv_handle_t *)c->stream, on_conn_close);
}

/* ── request parsing ─────────────────────────────────────────────────── */

typedef struct {
  char method[16];
  char target[2048];
  char authorization[512];
  size_t content_length;
  size_t header_end;   /* offset of the body in the buffer */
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
    if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
      return buf + i;
    }
  }
  return NULL;
}

/**
 * Parse what has arrived. Returns 1 when the whole request (headers and body)
 * is here, 0 when more is needed, -1 when the request is malformed.
 */
static int parse_request(const char *buf, size_t len, parsed_t *out, int *too_large) {
  const char *end = find_headers_end(buf, len);
  if (!end) {
    if (len > 64 * 1024) *too_large = 1;
    return 0;
  }
  size_t header_len = (size_t)(end - buf);
  out->header_end = header_len + 4;

  const char *line_end = memchr(buf, '\r', header_len);
  if (!line_end) return -1;
  size_t line_len = (size_t)(line_end - buf);
  /* METHOD SP TARGET SP HTTP/1.x */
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
    out->content_length = (size_t)v;
    if (out->content_length > MAX_REQUEST) {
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

/* ── writing the answer ──────────────────────────────────────────────── */

static void on_write_done(uv_write_t *req, int status) {
  (void)status;
  conn_t *c = req->data;
  close_conn(c);
}

static void respond(conn_t *c, int code, const char *content_type, const char *body, size_t body_len) {
  jbuf_t out;
  jb_init(&out);
  jb_printf(&out, "HTTP/1.1 %d %s\r\n", code, reason_of(code));
  jb_printf(&out, "Content-Type: %s\r\n", content_type);
  jb_printf(&out, "Content-Length: %zu\r\n", body_len);
  jb_puts(&out, "Connection: close\r\n\r\n");
  if (body_len && body) {
    size_t need = out.len + body_len;
    if (need + 1 > out.cap) {
      size_t cap = out.cap ? out.cap : 256;
      while (cap < need + 1) cap *= 2;
      char *next = realloc(out.data, cap);
      if (next) {
        out.data = next;
        out.cap = cap;
      }
    }
    if (out.data && out.cap >= need + 1) {
      memcpy(out.data + out.len, body, body_len);
      out.len = need;
      out.data[out.len] = '\0';
    }
  }
  if (!out.data) {
    close_conn(c);
    return;
  }

  uv_read_stop(c->stream);
  free(c->out);
  c->out = out.data;
  c->out_len = out.len;

  uv_buf_t wb = uv_buf_init(c->out, (unsigned int)c->out_len);
  c->write_req.data = c;
  if (uv_write(&c->write_req, c->stream, &wb, 1, on_write_done) < 0) {
    close_conn(c);
  }
}

static void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
  conn_t *c = stream->data;
  if (nread < 0) {
    free(buf->base);
    close_conn(c);
    return;
  }
  if (nread == 0) {
    free(buf->base);
    return;
  }
  if (c->len + (size_t)nread > MAX_REQUEST) {
    free(buf->base);
    respond(c, 413, "application/json", "{\"code\":\"too_large\",\"message\":\"request too large\"}", 48);
    return;
  }
  if (c->len + (size_t)nread + 1 > c->cap) {
    size_t cap = c->cap ? c->cap : 4096;
    while (cap < c->len + (size_t)nread + 1) cap *= 2;
    char *next = realloc(c->buf, cap);
    if (!next) {
      free(buf->base);
      close_conn(c);
      return;
    }
    c->buf = next;
    c->cap = cap;
  }
  memcpy(c->buf + c->len, buf->base, (size_t)nread);
  c->len += (size_t)nread;
  c->buf[c->len] = '\0';
  free(buf->base);

  parsed_t req;
  int too_large = 0;
  int r = parse_request(c->buf, c->len, &req, &too_large);
  if (r == 0) return;
  if (r < 0) {
    if (too_large) respond(c, 413, "application/json", "{\"code\":\"too_large\",\"message\":\"request too large\"}", 48);
    else respond(c, 400, "application/json", "{\"code\":\"bad_request\",\"message\":\"malformed request\"}", 49);
    return;
  }
  const char *body = c->buf + req.header_end;
  size_t body_len = req.content_length;

  http_server_t *srv = c->srv;
  const char *need = (srv && srv->app) ? srv->app->cfg.control_token : "";
  if (need[0]) {
    char expected[600];
    snprintf(expected, sizeof(expected), "Bearer %s", need);
    if (strcmp(req.authorization, expected) != 0) {
      jbuf_t denied;
      jb_init(&denied);
      jb_puts(&denied, "{\"code\":\"unauthorized\",\"message\":\"Authorization: Bearer <controlToken> is required\"}");
      respond(c, 401, "application/json; charset=utf-8", denied.data, denied.len);
      jb_free(&denied);
      return;
    }
  }

  jbuf_t out;
  jb_init(&out);
  const char *ctype = "application/json; charset=utf-8";
  int code = srv && srv->app && srv->handler && srv->handler->route
    ? srv->handler->route(srv->app, req.method, req.target, body, body_len, &out, &ctype)
    : 500;
  if (code <= 0) {
    code = 500;
    out.len = 0;
    jb_puts(&out, "{\"code\":\"internal\",\"message\":\"no route\"}");
  }
  respond(c, code, ctype, out.data ? out.data : "", out.len);
  jb_free(&out);
}

static void on_alloc(uv_handle_t *handle, size_t suggested, uv_buf_t *buf) {
  (void)handle;
  (void)suggested;
  buf->base = malloc(4096);
  buf->len = buf->base ? 4096 : 0;
}

static void on_connection(uv_stream_t *server_stream, int status) {
  if (status < 0) return;
  http_server_t *srv = server_stream->data;
  conn_t *c = calloc(1, sizeof(*c));
  if (!c) return;
  uv_stream_t *stream;
  if (srv->is_pipe) {
    uv_pipe_t *p = malloc(sizeof(*p));
    if (!p) {
      free(c);
      return;
    }
    uv_pipe_init(srv->loop, p, 0);
    stream = (uv_stream_t *)p;
  } else {
    uv_tcp_t *t = malloc(sizeof(*t));
    if (!t) {
      free(c);
      return;
    }
    uv_tcp_init(srv->loop, t);
    stream = (uv_stream_t *)t;
  }
  c->srv = srv;
  c->stream = stream;
  stream->data = c;
  if (uv_accept(server_stream, stream) != 0) {
    uv_close((uv_handle_t *)stream, on_conn_close);
    return;
  }
  uv_read_start(stream, on_alloc, on_read);
}

/* ── server lifecycle ────────────────────────────────────────────────── */

int http_server_start(uv_loop_t *loop, const char *spec, app_t *app, http_handler_t *handler,
                      http_server_t **out, char *err, size_t errsz) {
  http_server_t *srv = calloc(1, sizeof(*srv));
  if (!srv) {
    snprintf(err, errsz, "out of memory");
    return -1;
  }
  srv->loop = loop;
  srv->app = app;
  srv->handler = handler;
  uv_stream_t *stream;

  if (strncmp(spec, "unix:", 5) == 0) {
#ifdef _WIN32
    snprintf(err, errsz, "unix sockets are not supported here: use tcp:127.0.0.1:PORT");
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
#ifndef _WIN32
    unlink(path);
#endif
    uv_pipe_init(loop, &srv->pipe, 0);
    snprintf(srv->pipe_path, sizeof(srv->pipe_path), "%s", path);
    int r = uv_pipe_bind(&srv->pipe, path);
    if (r < 0) {
      snprintf(err, errsz, "bind %s: %s", path, uv_strerror(r));
      free(srv);
      return -1;
    }
#ifndef _WIN32
    /* the socket belongs to its owner only: the same idea as 0600 on credentials */
    chmod(path, 0600);
#endif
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

void http_server_close(http_server_t *srv) {
  if (!srv || srv->closed) return;
  srv->closed = 1;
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

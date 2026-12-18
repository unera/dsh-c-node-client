/**
 * The transport: libcurl's multi interface driven by the libuv loop, plus the
 * WebSocket over a connect-only easy handle.
 *
 * The client's own memory is allocated once at init: a fixed pool of request
 * contexts, each with its own response buffer, and reusable easy handles.
 * Request bodies are NOT copied: the caller's buffer must stay alive until the
 * callback returns (an arena or a static string — both are fine).
 */
#include "port.h"
#include "curl_uv.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "mem.h"
#include "sha256.h"
#include "backing.h"

#define MAGIC 0x5c0ffee

struct sockctx;

typedef struct xfer {
  int magic;
  int kind; /* 1 — HTTP, 2 — WebSocket */
  int in_use;
  struct curlu *c;
  CURL *easy;
  struct curl_slist *headers;
  char *resp;          /* fixed response buffer of the pool entry */
  size_t resp_cap;
  size_t resp_len;
  long status;
  char error[CURL_ERROR_SIZE];
  curlu_http_cb cb;
  void *ud;
  int done;

  /* streaming upload / download */
  FILE *up_file;
  size_t up_left;
  int up_mode;
  FILE *down_file;
  int stream_mode;    /* 1 — upload file, 2 — download file, 3 — upload stream, 4 — download stream */
  curlu_read_fn prod_read;
  void *prod_ud;
  curlu_write_fn sink_write;
  void *sink_ud;
  int stream_paused;
  sha256_t hash;
  char hash_hex[65];
  char x_sha256[65];
  int resp_backed;
} xfer_t;

typedef struct wsctx wsctx_t;

struct curlu {
  uv_loop_t *loop;
  CURLM *multi;
  uv_timer_t timer;
  int timer_started;
  struct sockctx *socks;
  xfer_t *xfers;
  int xfer_count;
  int resp_cap;
  wsctx_t *ws;      /* one socket per client, allocated at init, reused on reconnect */
  int ws_backed;
  int closing;
  int pending_closes;
};

struct sockctx {
  struct curlu *c;
  curl_socket_t fd;
  uv_poll_t poll;
  int inited;   /* the uv_poll handle was initialized on this fd */
  int polling;
  struct sockctx *next;
};

/* ── libuv glue ──────────────────────────────────────────────────────── */

static void process_messages(curlu_t *c);
static void multi_tick(curlu_t *c, curl_socket_t fd, int events);

/* One uv_poll per file descriptor, kept for the whole life of the client: a
   descriptor number comes back, and so does its poll handle — no allocation per
   curl socket notification. */
static struct sockctx *find_sock(struct curlu *c, curl_socket_t fd) {
  for (struct sockctx *s = c->socks; s; s = s->next) {
    if (s->fd == fd) return s;
  }
  return NULL;
}

static void sock_poll_cb(uv_poll_t *poll, int status, int events) {
  struct sockctx *s = poll->data;
  if (!s || !s->polling) return;
  if (status < 0) {
    multi_tick(s->c, s->fd, CURL_CSELECT_ERR);
    return;
  }
  int cev = 0;
  if (events & UV_READABLE) cev |= CURL_CSELECT_IN;
  if (events & UV_WRITABLE) cev |= CURL_CSELECT_OUT;
  multi_tick(s->c, s->fd, cev);
}

static int socket_cb(CURL *easy, curl_socket_t fd, int what, void *userp, void *socketp) {
  (void)easy;
  (void)socketp;
  curlu_t *c = userp;
  struct sockctx *s = find_sock(c, fd);
  if (what == CURL_POLL_REMOVE) {
    if (s) {
      uv_poll_stop(&s->poll);
      s->polling = 0;
    }
    curl_multi_assign(c->multi, fd, NULL);
    return 0;
  }
  if (!s) {
    s = calloc(1, sizeof(*s));
    if (!s) return -1;
    s->c = c;
    s->fd = fd;
    s->next = c->socks;
    c->socks = s;
    uv_poll_init_socket(c->loop, &s->poll, fd);
    s->poll.data = s;
    s->inited = 1;
  }
  int events = 0;
  if (what == CURL_POLL_IN) events = UV_READABLE;
  else if (what == CURL_POLL_OUT) events = UV_WRITABLE;
  else if (what == CURL_POLL_INOUT) events = UV_READABLE | UV_WRITABLE;
  if (events) {
    uv_poll_start(&s->poll, events, sock_poll_cb);
    s->polling = 1;
  } else {
    uv_poll_stop(&s->poll);
    s->polling = 0;
  }
  return 0;
}

static void on_timer(uv_timer_t *timer);

static int timer_cb(CURLM *multi, long timeout_ms, void *userp) {
  (void)multi;
  curlu_t *c = userp;
  if (timeout_ms < 0) {
    uv_timer_stop(&c->timer);
    c->timer_started = 0;
    return 0;
  }
  if (timeout_ms == 0) timeout_ms = 1;
  uv_timer_start(&c->timer, on_timer, (uint64_t)timeout_ms, 0);
  c->timer_started = 1;
  return 0;
}

static void on_timer(uv_timer_t *timer) {
  curlu_t *c = timer->data;
  c->timer_started = 0;
  multi_tick(c, CURL_SOCKET_TIMEOUT, 0);
}

static void multi_tick(curlu_t *c, curl_socket_t fd, int events) {
  int running = 0;
  CURLMcode mc = curl_multi_socket_action(c->multi, fd, events, &running);
  if (mc != CURLM_OK) log_warn("curl_multi_socket_action: %s", curl_multi_strerror(mc));
  process_messages(c);
}

/* ── HTTP requests ───────────────────────────────────────────────────── */

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
  xfer_t *x = userdata;
  size_t n = size * nmemb;
  if (x->stream_mode == 4 && x->status == 200) {
    long r = x->sink_write ? x->sink_write(x->sink_ud, ptr, n) : (long)n;
    if (r < 0) {
      x->stream_paused = 1;
      return CURL_WRITEFUNC_PAUSE;
    }
    return n;
  }
  if (x->down_file && x->status == 200) {
    if (n) {
      if (fwrite(ptr, 1, n, x->down_file) != n) {
        snprintf(x->error, sizeof(x->error), "cannot write the file: %s", strerror(errno));
        return 0;
      }
      sha256_update(&x->hash, ptr, n);
    }
    return n;
  }
  if (n > x->resp_cap - x->resp_len) {
    snprintf(x->error, sizeof(x->error), "response does not fit into %d bytes", (int)x->resp_cap);
    return 0; /* curl aborts the transfer with a write error */
  }
  memcpy(x->resp + x->resp_len, ptr, n);
  x->resp_len += n;
  x->resp[x->resp_len] = '\0';
  return n;
}

static size_t read_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
  xfer_t *x = userdata;
  if (x->stream_mode == 3) {
    if (!x->prod_read) return 0;
    long r = x->prod_read(x->prod_ud, ptr, size * nmemb);
    if (r < 0) {
      x->stream_paused = 1;
      return CURL_READFUNC_PAUSE;
    }
    return (size_t)r;
  }
  size_t want = size * nmemb;
  if (x->up_left == 0) return 0;
  if (want > x->up_left) want = x->up_left;
  size_t got = fread(ptr, 1, want, x->up_file);
  if (got == 0) return 0;
  sha256_update(&x->hash, ptr, got);
  x->up_left -= got;
  return got;
}

static size_t header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
  xfer_t *x = userdata;
  size_t n = size * nitems;
  if (n > 5 && strncmp(buffer, "HTTP/", 5) == 0) {
    const char *sp = memchr(buffer, ' ', n);
    if (sp) x->status = strtol(sp + 1, NULL, 10);
    return n;
  }
  const char *name = "x-sha256:";
  size_t nlen = strlen(name);
  if (n > nlen && strncasecmp(buffer, name, nlen) == 0) {
    size_t i = 0;
    const char *v = buffer + nlen;
    const char *end = buffer + n;
    while (v < end && (*v == ' ' || *v == '\t')) v++;
    while (end > v && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) end--;
    while (v < end && i < sizeof(x->x_sha256) - 1) x->x_sha256[i++] = *v++;
    x->x_sha256[i] = '\0';
  }
  return n;
}

static void xfer_reset(xfer_t *x) {
  if (x->easy) curl_easy_reset(x->easy);
  curl_slist_free_all(x->headers);
  x->headers = NULL;
  x->done = 0;
  x->resp_len = 0;
  x->resp[0] = '\0';
  x->status = 0;
  x->error[0] = '\0';
  x->cb = NULL;
  x->ud = NULL;
  x->up_file = NULL;
  x->up_left = 0;
  x->up_mode = 0;
  x->down_file = NULL;
  x->stream_mode = 0;
  x->prod_read = NULL;
  x->prod_ud = NULL;
  x->sink_write = NULL;
  x->sink_ud = NULL;
  x->stream_paused = 0;
  x->hash_hex[0] = '\0';
  x->x_sha256[0] = '\0';
}

static void finish_http(xfer_t *x, CURLcode rc) {
  if (x->done) return;
  x->done = 1;
  if (x->easy) curl_multi_remove_handle(x->c->multi, x->easy);
  const char *error = NULL;
  if (rc != CURLE_OK) {
    if (!x->error[0]) snprintf(x->error, sizeof(x->error), "%s", curl_easy_strerror(rc));
    error = x->error;
  } else if (x->easy) {
    long code = 0;
    curl_easy_getinfo(x->easy, CURLINFO_RESPONSE_CODE, &code);
    x->status = code;
  }
  if (x->stream_mode == 1 || x->stream_mode == 2) {
    unsigned char digest[32];
    sha256_final(&x->hash, digest);
    sha256_hex(digest, x->hash_hex);
  }
  if (x->up_file) {
    fclose(x->up_file);
    x->up_file = NULL;
  }
  if (x->down_file) {
    fclose(x->down_file);
    x->down_file = NULL;
  }
  if (x->cb) x->cb((curlu_req_t *)x, error ? 0 : x->status, x->resp, x->resp_len, error, x->ud);
  x->in_use = 0;
  x->cb = NULL;
  x->ud = NULL;
}

int curlu_req_hash(curlu_req_t *req, char *out, size_t sz) {
  xfer_t *x = (xfer_t *)req;
  if (!x || x->magic != MAGIC || !out || !sz) return -1;
  snprintf(out, sz, "%s", x->hash_hex);
  return 0;
}

void curlu_req_x_sha256(curlu_req_t *req, char *out, size_t sz) {
  xfer_t *x = (xfer_t *)req;
  if (x && x->magic == MAGIC && out && sz) snprintf(out, sz, "%s", x->x_sha256);
  else if (out && sz) out[0] = '\0';
}

static xfer_t *take_xfer(curlu_t *c) {
  for (int i = 0; i < c->xfer_count; i++) {
    if (!c->xfers[i].in_use) return &c->xfers[i];
  }
  return NULL;
}

curlu_req_t *curlu_http(curlu_t *c, const char *method, const char *url, const char *token,
                        const char *content_type, const char *body, size_t body_len,
                        curlu_http_cb cb, void *ud) {
  if (body_len && !body) body_len = 0;
  xfer_t *x = take_xfer(c);
  if (!x) {
    log_warn("http: no free request slot (%d in use)", c->xfer_count);
    return NULL;
  }
  xfer_reset(x);
  x->in_use = 1;
  x->c = c;
  x->cb = cb;
  x->ud = ud;
  if (!x->easy) x->easy = curl_easy_init();
  if (!x->easy) {
    x->in_use = 0;
    return NULL;
  }
  curl_easy_setopt(x->easy, CURLOPT_URL, url);
  curl_easy_setopt(x->easy, CURLOPT_PRIVATE, x);
  curl_easy_setopt(x->easy, CURLOPT_ERRORBUFFER, x->error);
  curl_easy_setopt(x->easy, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(x->easy, CURLOPT_WRITEDATA, x);
  curl_easy_setopt(x->easy, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(x->easy, CURLOPT_TIMEOUT, 30L);
  curl_easy_setopt(x->easy, CURLOPT_USERAGENT, "c-dshnc/" CDSHNC_VERSION);
  if (strcmp(method, "GET") == 0) {
    curl_easy_setopt(x->easy, CURLOPT_HTTPGET, 1L);
  } else if (strcmp(method, "POST") == 0) {
    curl_easy_setopt(x->easy, CURLOPT_POST, 1L);
    curl_easy_setopt(x->easy, CURLOPT_POSTFIELDSIZE, (long)body_len);
    curl_easy_setopt(x->easy, CURLOPT_POSTFIELDS, body);
  } else {
    curl_easy_setopt(x->easy, CURLOPT_CUSTOMREQUEST, method);
    if (body) {
      curl_easy_setopt(x->easy, CURLOPT_POSTFIELDSIZE, (long)body_len);
      curl_easy_setopt(x->easy, CURLOPT_POSTFIELDS, body);
    }
  }
  if (token && *token) {
    char auth[768];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", token);
    x->headers = curl_slist_append(x->headers, auth);
  }
  if (content_type && *content_type) {
    char ct[256];
    snprintf(ct, sizeof(ct), "Content-Type: %s", content_type);
    x->headers = curl_slist_append(x->headers, ct);
  }
  if (x->headers) curl_easy_setopt(x->easy, CURLOPT_HTTPHEADER, x->headers);

  if (curl_multi_add_handle(c->multi, x->easy) != CURLM_OK) {
    x->in_use = 0;
    return NULL;
  }
  multi_tick(c, CURL_SOCKET_TIMEOUT, 0);
  return (curlu_req_t *)x;
}

static xfer_t *xfer_start(curlu_t *c, const char *url, const char *token, curlu_http_cb cb, void *ud) {
  xfer_t *x = take_xfer(c);
  if (!x) {
    log_warn("http: no free request slot");
    return NULL;
  }
  xfer_reset(x);
  x->in_use = 1;
  x->c = c;
  x->cb = cb;
  x->ud = ud;
  if (!x->easy) x->easy = curl_easy_init();
  if (!x->easy) {
    x->in_use = 0;
    return NULL;
  }
  curl_easy_setopt(x->easy, CURLOPT_URL, url);
  curl_easy_setopt(x->easy, CURLOPT_PRIVATE, x);
  curl_easy_setopt(x->easy, CURLOPT_ERRORBUFFER, x->error);
  curl_easy_setopt(x->easy, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(x->easy, CURLOPT_WRITEDATA, x);
  curl_easy_setopt(x->easy, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(x->easy, CURLOPT_TIMEOUT, 600L);
  curl_easy_setopt(x->easy, CURLOPT_USERAGENT, "c-dshnc/" CDSHNC_VERSION);
  if (token && *token) {
    char auth[768];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", token);
    x->headers = curl_slist_append(x->headers, auth);
  }
  return x;
}

static int xfer_begin(curlu_t *c, xfer_t *x) {
  if (curl_multi_add_handle(c->multi, x->easy) != CURLM_OK) {
    x->in_use = 0;
    return -1;
  }
  multi_tick(c, CURL_SOCKET_TIMEOUT, 0);
  return 0;
}

curlu_req_t *curlu_upload(curlu_t *c, const char *url, const char *token, FILE *src, size_t size,
                          const char *mode, curlu_http_cb cb, void *ud) {
  xfer_t *x = xfer_start(c, url, token, cb, ud);
  if (!x) return NULL;
  x->stream_mode = 1;
  x->up_file = src;
  x->up_left = size;
  sha256_init(&x->hash);
  curl_easy_setopt(x->easy, CURLOPT_UPLOAD, 1L);
  curl_easy_setopt(x->easy, CURLOPT_CUSTOMREQUEST, "POST");
  curl_easy_setopt(x->easy, CURLOPT_READFUNCTION, read_cb);
  curl_easy_setopt(x->easy, CURLOPT_READDATA, x);
  curl_easy_setopt(x->easy, CURLOPT_INFILESIZE_LARGE, (curl_off_t)size);
  x->headers = curl_slist_append(x->headers, "Content-Type: application/octet-stream");
  if (mode && *mode) {
    char hm[64];
    snprintf(hm, sizeof(hm), "x-mode: %s", mode);
    x->headers = curl_slist_append(x->headers, hm);
  }
  curl_easy_setopt(x->easy, CURLOPT_HTTPHEADER, x->headers);
  if (xfer_begin(c, x) != 0) {
    return NULL; /* the caller keeps ownership of src on failure */
  }
  return (curlu_req_t *)x;
}

curlu_req_t *curlu_download(curlu_t *c, const char *url, const char *token, FILE *dst,
                            curlu_http_cb cb, void *ud) {
  xfer_t *x = xfer_start(c, url, token, cb, ud);
  if (!x) return NULL;
  x->stream_mode = 2;
  x->down_file = dst;
  sha256_init(&x->hash);
  curl_easy_setopt(x->easy, CURLOPT_POST, 1L);
  curl_easy_setopt(x->easy, CURLOPT_POSTFIELDSIZE, 0L);
  curl_easy_setopt(x->easy, CURLOPT_POSTFIELDS, "");
  curl_easy_setopt(x->easy, CURLOPT_HEADERFUNCTION, header_cb);
  curl_easy_setopt(x->easy, CURLOPT_HEADERDATA, x);
  if (x->headers) curl_easy_setopt(x->easy, CURLOPT_HTTPHEADER, x->headers);
  if (xfer_begin(c, x) != 0) {
    return NULL; /* the caller keeps ownership of dst on failure */
  }
  return (curlu_req_t *)x;
}

curlu_req_t *curlu_upload_stream(curlu_t *c, const char *url, const char *token,
                                 curlu_read_fn read_fn, void *ud,
                                 curlu_http_cb cb, void *cb_ud) {
  xfer_t *x = xfer_start(c, url, token, cb, cb_ud);
  if (!x) return NULL;
  x->stream_mode = 3;
  x->prod_read = read_fn;
  x->prod_ud = ud;
  curl_easy_setopt(x->easy, CURLOPT_UPLOAD, 1L);
  curl_easy_setopt(x->easy, CURLOPT_CUSTOMREQUEST, "POST");
  curl_easy_setopt(x->easy, CURLOPT_READFUNCTION, read_cb);
  curl_easy_setopt(x->easy, CURLOPT_READDATA, x);
  curl_easy_setopt(x->easy, CURLOPT_INFILESIZE_LARGE, (curl_off_t)-1); /* chunked */
  x->headers = curl_slist_append(x->headers, "Content-Type: application/octet-stream");
  x->headers = curl_slist_append(x->headers, "Expect:");
  curl_easy_setopt(x->easy, CURLOPT_HTTPHEADER, x->headers);
  if (xfer_begin(c, x) != 0) return NULL;
  return (curlu_req_t *)x;
}

curlu_req_t *curlu_download_stream(curlu_t *c, const char *url, const char *token,
                                   curlu_write_fn write_fn, void *ud,
                                   curlu_http_cb cb, void *cb_ud) {
  xfer_t *x = xfer_start(c, url, token, cb, cb_ud);
  if (!x) return NULL;
  x->stream_mode = 4;
  x->sink_write = write_fn;
  x->sink_ud = ud;
  curl_easy_setopt(x->easy, CURLOPT_POST, 1L);
  curl_easy_setopt(x->easy, CURLOPT_POSTFIELDSIZE, 0L);
  curl_easy_setopt(x->easy, CURLOPT_POSTFIELDS, "");
  curl_easy_setopt(x->easy, CURLOPT_HEADERFUNCTION, header_cb);
  curl_easy_setopt(x->easy, CURLOPT_HEADERDATA, x);
  if (x->headers) curl_easy_setopt(x->easy, CURLOPT_HTTPHEADER, x->headers);
  if (xfer_begin(c, x) != 0) return NULL;
  return (curlu_req_t *)x;
}

void curlu_req_resume(curlu_req_t *req) {
  if (!req) return;
  xfer_t *x = (xfer_t *)req;
  if (x->magic != MAGIC || !x->easy || x->done) return;
  if (!x->stream_paused) return;
  x->stream_paused = 0;
  curl_easy_pause(x->easy, CURLPAUSE_CONT);
  multi_tick(x->c, CURL_SOCKET_TIMEOUT, 0);
}

void curlu_req_free(curlu_req_t *req) {
  if (!req) return;
  xfer_t *x = (xfer_t *)req;
  if (x->magic != MAGIC || x->kind != 1 || x->done) return;
  x->done = 1;
  if (x->easy) curl_multi_remove_handle(x->c->multi, x->easy);
  x->in_use = 0;
  x->cb = NULL;
  x->ud = NULL;
}

/* ── WebSocket ───────────────────────────────────────────────────────── */

struct wsctx {
  int magic;
  int kind;
  curlu_t *c;
  CURL *easy;
  struct curl_slist *headers;
  curl_socket_t fd;
  uv_poll_t poll;
  int poll_inited;
  int connected;
  int finished;
  int close_sent;
  int busy;         /* in use or closing: the next open waits for the close */
  /* a frame is assembled here before it reaches the protocol: 64 KiB is far
     more than any frame this protocol sends */
  char accum[64 * 1024];
  size_t accum_len;
  size_t accum_cap;
  /* outgoing frames wait here if the socket takes less than we have */
  char out_buf[8192];
  size_t out_len;
  size_t out_off;
  curlu_ws_open_cb on_open;
  curlu_ws_text_cb on_text;
  curlu_ws_close_cb on_close;
  void *ud;
};

static void curlu_maybe_free(curlu_t *c);

static void on_ws_poll_close(uv_handle_t *h) {
  wsctx_t *ws = h->data;
  curlu_t *c = ws->c;
  ws->poll_inited = 0;
  ws->busy = 0;
  /* the context is persistent: it is freed only with the transport itself */
  if (c && c->closing) {
    if (c->ws == ws) c->ws = NULL;
    if (!c->ws_backed) free(ws);
    c->pending_closes--;
    curlu_maybe_free(c);
  }
}

static void ws_finish(wsctx_t *ws, int code, const char *reason) {
  if (!ws || ws->finished) return;
  ws->finished = 1;
  ws->connected = 0;
  if (ws->easy) curl_multi_remove_handle(ws->c->multi, ws->easy);
  if (ws->on_close) ws->on_close(ws->ud, code, reason ? reason : "");
  if (ws->poll_inited) {
    uv_poll_stop(&ws->poll);
    uv_close((uv_handle_t *)&ws->poll, on_ws_poll_close);
  } else {
    ws->busy = 0;
  }
}

static void ws_flush_out(wsctx_t *ws);

static void ws_poll_cb(uv_poll_t *poll, int status, int events) {
  wsctx_t *ws = poll->data;
  if (!ws || ws->finished) return;
  ws_flush_out(ws);
  if (ws->finished) return;
  if (status < 0) {
    ws_finish(ws, 1006, "socket error");
    return;
  }
  for (;;) {
    char buf[16384];
    size_t n = 0;
    const struct curl_ws_frame *meta = NULL;
    CURLcode rc = curl_ws_recv(ws->easy, buf, sizeof(buf), &n, &meta);
    if (rc == CURLE_AGAIN) break;
    if (rc != CURLE_OK) {
      log_warn("ws recv: %s", curl_easy_strerror(rc));
      ws_finish(ws, 1006, "recv failed");
      return;
    }
    if (!meta || n == 0) continue;
    unsigned flags = meta->flags;
    if (flags & CURLWS_CLOSE) {
      int code = 1000;
      if (n >= 2) code = ((unsigned char)buf[0] << 8) | (unsigned char)buf[1];
      char reason[256] = "";
      if (n > 2) {
        size_t rl = n - 2 < sizeof(reason) - 1 ? n - 2 : sizeof(reason) - 1;
        memcpy(reason, buf + 2, rl);
        reason[rl] = '\0';
      }
      ws_finish(ws, code, reason);
      return;
    }
    if (flags & CURLWS_PING) {
      size_t sent = 0;
      curl_ws_send(ws->easy, buf, n, &sent, 0, CURLWS_PONG);
      continue;
    }
    if (flags & CURLWS_PONG) continue;
    if (flags & (CURLWS_TEXT | CURLWS_BINARY)) {
      if (flags & CURLWS_BINARY) continue;
      if (ws->accum_len + n + 1 > sizeof(ws->accum)) {
        log_warn("ws: frame larger than %zu bytes — dropped", sizeof(ws->accum));
        ws->accum_len = 0;
        continue;
      }
      memcpy(ws->accum + ws->accum_len, buf, n);
      ws->accum_len += n;
      ws->accum[ws->accum_len] = '\0';
      if (!(flags & CURLWS_CONT)) {
        if (ws->on_text) ws->on_text(ws->ud, ws->accum, ws->accum_len);
        ws->accum_len = 0;
      }
    }
  }
}

curlu_ws_t *curlu_ws_open(curlu_t *c, const char *url, const char *token,
                          curlu_ws_open_cb on_open, curlu_ws_text_cb on_text,
                          curlu_ws_close_cb on_close, void *ud, char *err, size_t errsz) {
  wsctx_t *ws = c->ws;
  if (!ws) {
    snprintf(err, errsz, "websocket context is not allocated");
    return NULL;
  }
  if (ws->busy) {
    snprintf(err, errsz, "websocket is still open or closing");
    return NULL;
  }
  ws->magic = MAGIC;
  ws->kind = 2;
  ws->accum_cap = sizeof(ws->accum);
  ws->busy = 1;
  ws->finished = 0;
  ws->connected = 0;
  ws->close_sent = 0;
  ws->accum_len = 0;
  ws->on_open = on_open;
  ws->on_text = on_text;
  ws->on_close = on_close;
  ws->ud = ud;
  ws->c = c;

  if (!ws->easy) ws->easy = curl_easy_init();
  else curl_easy_reset(ws->easy);
  if (!ws->easy) {
    ws->busy = 0;
    snprintf(err, errsz, "curl_easy_init failed");
    return NULL;
  }
  curl_easy_setopt(ws->easy, CURLOPT_URL, url);
  curl_easy_setopt(ws->easy, CURLOPT_PRIVATE, ws);
  curl_easy_setopt(ws->easy, CURLOPT_CONNECT_ONLY, 2L);
  curl_easy_setopt(ws->easy, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(ws->easy, CURLOPT_USERAGENT, "c-dshnc/" CDSHNC_VERSION);
  if (!ws->headers) {
    char proto[768];
    snprintf(proto, sizeof(proto), "Sec-WebSocket-Protocol: %s", token ? token : "");
    ws->headers = curl_slist_append(ws->headers, proto);
  }
  curl_easy_setopt(ws->easy, CURLOPT_HTTPHEADER, ws->headers);

  if (curl_multi_add_handle(c->multi, ws->easy) != CURLM_OK) {
    ws->busy = 0;
    snprintf(err, errsz, "curl_multi_add_handle failed");
    return NULL;
  }
  multi_tick(c, CURL_SOCKET_TIMEOUT, 0);
  return ws;
}

/* Called when the socket woke up: push what is left of the outgoing frames. */
static void ws_flush_out(wsctx_t *ws) {
  if (!ws || ws->finished || !ws->connected) return;
  while (ws->out_off < ws->out_len) {
    size_t sent = 0;
    CURLcode rc = curl_ws_send(ws->easy, ws->out_buf + ws->out_off, ws->out_len - ws->out_off,
                               &sent, 0, CURLWS_TEXT);
    ws->out_off += sent;
    if (rc == CURLE_AGAIN) {
      uv_poll_start(&ws->poll, UV_READABLE | UV_WRITABLE, ws_poll_cb);
      return;
    }
    if (rc != CURLE_OK) {
      log_warn("ws send: %s", curl_easy_strerror(rc));
      ws->out_len = ws->out_off = 0;
      return;
    }
  }
  ws->out_len = 0;
  ws->out_off = 0;
  if (ws->poll_inited) uv_poll_start(&ws->poll, UV_READABLE, ws_poll_cb);
}

int curlu_ws_send(curlu_ws_t *ws, const char *data, size_t len) {
  if (!ws || !ws->connected || ws->finished) return -1;
  if (ws->out_len + len > sizeof(ws->out_buf)) {
    log_warn("ws send: outgoing queue is full (%zu bytes) — frame dropped", len);
    return -1;
  }
  memcpy(ws->out_buf + ws->out_len, data, len);
  ws->out_len += len;
  ws_flush_out(ws);
  return 0;
}

void curlu_ws_close(curlu_ws_t *ws) {
  if (!ws || ws->finished) return;
  if (ws->connected && ws->easy && !ws->close_sent) {
    ws->close_sent = 1;
    size_t sent = 0;
    curl_ws_send(ws->easy, "", 0, &sent, 0, CURLWS_CLOSE);
  }
  ws_finish(ws, 1000, "closed by client");
}

/* ── dispatch ────────────────────────────────────────────────────────── */

static void process_messages(curlu_t *c) {
  CURLMsg *msg;
  int in_queue = 0;
  while ((msg = curl_multi_info_read(c->multi, &in_queue)) != NULL) {
    if (msg->msg != CURLMSG_DONE) continue;
    CURL *easy = msg->easy_handle;
    void *priv = NULL;
    curl_easy_getinfo(easy, CURLINFO_PRIVATE, &priv);
    if (!priv) continue;
    if (*(int *)priv != MAGIC) continue;
    int kind = *((int *)priv + 1);
    if (kind == 1) {
      xfer_t *x = (xfer_t *)priv;
      if (x->in_use) finish_http(x, msg->data.result);
    } else if (kind == 2) {
      wsctx_t *ws = (wsctx_t *)priv;
      if (ws->finished) continue;
      if (msg->data.result == CURLE_OK) {
        if (!ws->connected) {
          curl_socket_t fd = CURL_SOCKET_BAD;
          CURLcode gi = curl_easy_getinfo(ws->easy, CURLINFO_ACTIVESOCKET, &fd);
          if (gi != CURLE_OK || fd == CURL_SOCKET_BAD) {
            ws_finish(ws, 1006, "no socket");
            continue;
          }
          ws->fd = fd;
          uv_poll_init_socket(ws->c->loop, &ws->poll, fd);
          ws->poll.data = ws;
          ws->poll_inited = 1;
          uv_poll_start(&ws->poll, UV_READABLE, ws_poll_cb);
          ws->connected = 1;
          if (ws->on_open) ws->on_open(ws->ud);
        }
      } else {
        char why[256];
        snprintf(why, sizeof(why), "%s", curl_easy_strerror(msg->data.result));
        log_warn("ws connect: %s", why);
        ws_finish(ws, 1006, why);
      }
    }
  }
}

/* ── lifecycle ───────────────────────────────────────────────────────── */

int curlu_init(curlu_t **out, uv_loop_t *loop, int max_requests, int resp_cap,
               char *err, size_t errsz) {
  curlu_t *c = calloc(1, sizeof(*c));
  if (!c) {
    snprintf(err, errsz, "out of memory");
    return -1;
  }
  c->loop = loop;
  if (max_requests < 2) max_requests = 2;
  if (resp_cap < 4096) resp_cap = 4096;
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    snprintf(err, errsz, "curl_global_init failed");
    free(c);
    return -1;
  }
  c->multi = curl_multi_init();
  if (!c->multi) {
    snprintf(err, errsz, "curl_multi_init failed");
    free(c);
    return -1;
  }
  curl_multi_setopt(c->multi, CURLMOPT_SOCKETFUNCTION, socket_cb);
  curl_multi_setopt(c->multi, CURLMOPT_SOCKETDATA, c);
  curl_multi_setopt(c->multi, CURLMOPT_TIMERFUNCTION, timer_cb);
  curl_multi_setopt(c->multi, CURLMOPT_TIMERDATA, c);
  uv_timer_init(loop, &c->timer);
  c->timer.data = c;

  c->ws = backing_alloc(sizeof(*c->ws));
  if (c->ws) c->ws_backed = 1;
  else c->ws = calloc(1, sizeof(*c->ws));
  if (!c->ws) {
    snprintf(err, errsz, "out of memory");
    curl_multi_cleanup(c->multi);
    free(c);
    return -1;
  }
  c->xfer_count = max_requests;
  c->resp_cap = resp_cap;
  c->xfers = calloc((size_t)max_requests, sizeof(*c->xfers));
  if (!c->xfers) {
    snprintf(err, errsz, "out of memory");
    curl_multi_cleanup(c->multi);
    free(c);
    return -1;
  }
  for (int i = 0; i < max_requests; i++) {
    xfer_t *x = &c->xfers[i];
    x->magic = MAGIC;
    x->kind = 1;
    x->resp_cap = (size_t)resp_cap;
    x->resp = backing_alloc((size_t)resp_cap);
    if (x->resp) {
      x->resp_backed = 1;
    } else {
      x->resp = calloc(1, (size_t)resp_cap);
      if (!x->resp) {
        snprintf(err, errsz, "out of memory");
        return -1;
      }
    }
  }
  *out = c;
  return 0;
}

static void curlu_maybe_free(curlu_t *c) {
  if (!c || c->pending_closes > 0) return;
  if (c->multi) {
    curl_multi_cleanup(c->multi);
    c->multi = NULL;
  }
  curl_global_cleanup();
  free(c);
}

static void curlu_timer_closed(uv_handle_t *h) {
  curlu_t *c = h->data;
  c->pending_closes--;
  curlu_maybe_free(c);
}

static void curlu_sock_closed(uv_handle_t *h) {
  struct sockctx *s = h->data;
  curlu_t *c = s->c;
  free(s);
  c->pending_closes--;
  curlu_maybe_free(c);
}

void curlu_close(curlu_t *c) {
  if (!c || c->closing) return;
  c->closing = 1;
  c->pending_closes = 0;
  struct sockctx *s = c->socks;
  c->socks = NULL;
  while (s) {
    struct sockctx *next = s->next;
    if (s->inited) {
      if (s->polling) uv_poll_stop(&s->poll);
      uv_close((uv_handle_t *)&s->poll, curlu_sock_closed);
      c->pending_closes++;
    } else {
      free(s);
    }
    s = next;
  }
  uv_timer_stop(&c->timer);
  uv_close((uv_handle_t *)&c->timer, curlu_timer_closed);
  c->pending_closes++;
  if (c->ws) {
    wsctx_t *ws = c->ws;
    if (ws->easy) {
      curl_multi_remove_handle(c->multi, ws->easy);
      curl_easy_cleanup(ws->easy);
      ws->easy = NULL;
    }
    curl_slist_free_all(ws->headers);
    ws->headers = NULL;
    if (ws->poll_inited) {
      uv_poll_stop(&ws->poll);
      uv_close((uv_handle_t *)&ws->poll, on_ws_poll_close);
      c->pending_closes++;
    } else {
      int backed = c->ws_backed;
      c->ws = NULL;
      if (!backed) free(ws);
    }
  }
  for (int i = 0; i < c->xfer_count; i++) {
    xfer_t *x = &c->xfers[i];
    if (x->easy) {
      curl_multi_remove_handle(c->multi, x->easy);
      curl_easy_cleanup(x->easy);
      x->easy = NULL;
    }
    curl_slist_free_all(x->headers);
    if (!x->resp_backed) free(x->resp);
    x->resp = NULL;
  }
  free(c->xfers);
  c->xfers = NULL;
  c->xfer_count = 0;
  curlu_maybe_free(c);
}

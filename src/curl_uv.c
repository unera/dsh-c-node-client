#include "curl_uv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"
#include "app.h"
#include "mem.h"

#define MAGIC 0x5c0ffee

/* ── shared plumbing ─────────────────────────────────────────────────── */

struct sockctx;

struct curlu {
  uv_loop_t *loop;
  CURLM *multi;
  uv_timer_t timer;
  int timer_started;
  /* the sockets curl asked us to watch: kept by file descriptor */
  struct sockctx *socks;
};

struct sockctx {
  struct curlu *c;
  curl_socket_t fd;
  uv_poll_t poll;
  int used;
  struct sockctx *next;
};

static void process_messages(curlu_t *c);
static void multi_tick(curlu_t *c, curl_socket_t fd, int events);

static struct sockctx *find_sock(struct curlu *c, curl_socket_t fd) {
  for (struct sockctx *s = c->socks; s; s = s->next) {
    if (s->used && s->fd == fd) return s;
  }
  return NULL;
}

static void on_poll_close(uv_handle_t *h) {
  struct sockctx *s = h->data;
  if (!s) return;
  struct curlu *c = s->c;
  if (c) {
    struct sockctx **pp = &c->socks;
    while (*pp) {
      if (*pp == s) {
        *pp = s->next;
        break;
      }
      pp = &(*pp)->next;
    }
  }
  free(s);
}

static void sock_poll_cb(uv_poll_t *poll, int status, int events) {
  struct sockctx *s = poll->data;
  if (!s || !s->used) return;
  int cev = 0;
  if (status < 0) {
    multi_tick(s->c, s->fd, CURL_CSELECT_ERR);
    return;
  }
  if (events & UV_READABLE) cev |= CURL_CSELECT_IN;
  if (events & UV_WRITABLE) cev |= CURL_CSELECT_OUT;
  multi_tick(s->c, s->fd, cev);
}

static int socket_cb(CURL *easy, curl_socket_t fd, int what, void *userp, void *socketp) {
  (void)easy;
  curlu_t *c = userp;
  struct sockctx *s = socketp;
  if (what == CURL_POLL_REMOVE) {
    if (s) {
      uv_poll_stop(&s->poll);
      uv_close((uv_handle_t *)&s->poll, on_poll_close);
      curl_multi_assign(c->multi, fd, NULL);
    }
    return 0;
  }
  if (!s) {
    s = calloc(1, sizeof(*s));
    if (!s) return -1;
    s->c = c;
    s->fd = fd;
    s->used = 1;
    s->next = c->socks;
    c->socks = s;
    uv_poll_init_socket(c->loop, &s->poll, fd);
    s->poll.data = s;
    curl_multi_assign(c->multi, fd, s);
  }
  int events = 0;
  if (what == CURL_POLL_IN) events = UV_READABLE;
  else if (what == CURL_POLL_OUT) events = UV_WRITABLE;
  else if (what == CURL_POLL_INOUT) events = UV_READABLE | UV_WRITABLE;
  if (events) uv_poll_start(&s->poll, events, sock_poll_cb);
  else uv_poll_stop(&s->poll);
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
  if (mc != CURLM_OK) {
    log_warn("curl_multi_socket_action: %s", curl_multi_strerror(mc));
  }
  process_messages(c);
}

/* ── HTTP requests ───────────────────────────────────────────────────── */

typedef struct xfer {
  int magic;
  int kind; /* 1 — HTTP, 2 — WebSocket connect */
  curlu_t *c;
  CURL *easy;
  struct curl_slist *headers;
  jbuf_t body;
  long status;
  char error[CURL_ERROR_SIZE];
  curlu_http_cb cb;
  void *ud;
  int done;
  char *postbody;
} xfer_t;

static int write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
  xfer_t *x = userdata;
  size_t n = size * nmemb;
  /* append raw bytes */
  if (x->body.len + n + 1 > x->body.cap) {
    size_t cap = x->body.cap ? x->body.cap : 1024;
    while (cap < x->body.len + n + 1) cap *= 2;
    char *next = realloc(x->body.data, cap);
    if (!next) return 0;
    x->body.data = next;
    x->body.cap = cap;
  }
  memcpy(x->body.data + x->body.len, ptr, n);
  x->body.len += n;
  x->body.data[x->body.len] = '\0';
  return (int)n;
}

static void xfer_release(xfer_t *x) {
  if (x->easy) {
    curl_multi_remove_handle(x->c->multi, x->easy);
    curl_easy_cleanup(x->easy);
    x->easy = NULL;
  }
  curl_slist_free_all(x->headers);
  x->headers = NULL;
  jb_free(&x->body);
  free(x->postbody);
  x->postbody = NULL;
  x->magic = 0;
  free(x);
}

static void finish_http(xfer_t *x, CURLcode rc) {
  if (x->done) return;
  x->done = 1;
  const char *error = NULL;
  if (rc != CURLE_OK) {
    if (!x->error[0]) snprintf(x->error, sizeof(x->error), "%s", curl_easy_strerror(rc));
    error = x->error;
  } else if (x->easy) {
    long code = 0;
    curl_easy_getinfo(x->easy, CURLINFO_RESPONSE_CODE, &code);
    x->status = code;
  }
  if (x->cb) {
    x->cb((curlu_req_t *)x, error ? 0 : x->status, x->body.data ? x->body.data : "", x->body.len, error, x->ud);
  }
  xfer_release(x);
}

curlu_req_t *curlu_http(curlu_t *c, const char *method, const char *url, const char *token,
                        const char *content_type, const char *body, size_t body_len,
                        curlu_http_cb cb, void *ud) {
  xfer_t *x = calloc(1, sizeof(*x));
  if (!x) return NULL;
  x->magic = MAGIC;
  x->kind = 1;
  x->c = c;
  x->cb = cb;
  x->ud = ud;
  jb_init(&x->body);
  x->error[0] = '\0';

  x->easy = curl_easy_init();
  if (!x->easy) {
    free(x);
    return NULL;
  }
  if (body && body_len) {
    x->postbody = malloc(body_len + 1);
    if (!x->postbody) {
      curl_easy_cleanup(x->easy);
      free(x);
      return NULL;
    }
    memcpy(x->postbody, body, body_len);
    x->postbody[body_len] = '\0';
    body = x->postbody;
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
    curl_easy_cleanup(x->easy);
    curl_slist_free_all(x->headers);
    free(x->postbody);
    free(x);
    return NULL;
  }
  multi_tick(c, CURL_SOCKET_TIMEOUT, 0);
  return (curlu_req_t *)x;
}

/* Cancel a request that has not completed yet. A finished request is freed by
   the transport itself right after its callback returns. */
void curlu_req_free(curlu_req_t *req) {
  if (!req) return;
  xfer_t *x = (xfer_t *)req;
  if (x->magic != MAGIC || x->kind != 1 || x->done) return;
  x->done = 1;
  xfer_release(x);
}

/* ── WebSocket ───────────────────────────────────────────────────────── */

struct curlu_ws {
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
  jbuf_t accum;
  curlu_ws_open_cb on_open;
  curlu_ws_text_cb on_text;
  curlu_ws_close_cb on_close;
  void *ud;
};

static void ws_free(curlu_ws_t *ws) {
  if (ws->easy) {
    curl_multi_remove_handle(ws->c->multi, ws->easy);
    curl_easy_cleanup(ws->easy);
    ws->easy = NULL;
  }
  curl_slist_free_all(ws->headers);
  ws->headers = NULL;
  jb_free(&ws->accum);
  ws->magic = 0;
  free(ws);
}

static void on_ws_poll_close(uv_handle_t *h) {
  curlu_ws_t *ws = h->data;
  ws_free(ws);
}

static void ws_finish(curlu_ws_t *ws, int code, const char *reason) {
  if (!ws || ws->finished) return;
  ws->finished = 1;
  ws->connected = 0;
  if (ws->easy) {
    curl_multi_remove_handle(ws->c->multi, ws->easy);
    curl_easy_cleanup(ws->easy);
    ws->easy = NULL;
  }
  curl_slist_free_all(ws->headers);
  ws->headers = NULL;
  if (ws->on_close) ws->on_close(ws->ud, code, reason ? reason : "");
  if (ws->poll_inited) {
    uv_poll_stop(&ws->poll);
    uv_close((uv_handle_t *)&ws->poll, on_ws_poll_close);
  } else {
    ws_free(ws);
  }
}

static void ws_poll_cb(uv_poll_t *poll, int status, int events) {
  curlu_ws_t *ws = poll->data;
  if (!ws || ws->finished) return;
  if (status < 0) {
    log_warn("ws: socket error in poll");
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
      if (ws->accum.len + n + 1 > ws->accum.cap) {
        size_t cap = ws->accum.cap ? ws->accum.cap : 1024;
        while (cap < ws->accum.len + n + 1) cap *= 2;
        char *next = realloc(ws->accum.data, cap);
        if (!next) continue;
        ws->accum.data = next;
        ws->accum.cap = cap;
      }
      memcpy(ws->accum.data + ws->accum.len, buf, n);
      ws->accum.len += n;
      ws->accum.data[ws->accum.len] = '\0';
      if (!(flags & CURLWS_CONT)) {
        if (ws->on_text) ws->on_text(ws->ud, ws->accum.data, ws->accum.len);
        ws->accum.len = 0;
        if (ws->accum.data) ws->accum.data[0] = '\0';
      }
    }
  }
}

/**
 * All WS data arrives here, in the write callback: in the multi interface
 * libcurl delivers frames this way, with the frame description reachable
 * through curl_ws_meta().
 */
static size_t ws_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
  curlu_ws_t *ws = userdata;
  size_t n = size * nmemb;
  if (!ws || ws->finished) return n;
  const struct curl_ws_frame *meta = curl_ws_meta(ws->easy);
  if (!meta) return n;
  unsigned flags = meta->flags;
  if (flags & CURLWS_CLOSE) {
    int code = 1000;
    if (n >= 2) code = ((unsigned char)ptr[0] << 8) | (unsigned char)ptr[1];
    char reason[256] = "";
    if (n > 2) {
      size_t rl = n - 2 < sizeof(reason) - 1 ? n - 2 : sizeof(reason) - 1;
      memcpy(reason, ptr + 2, rl);
      reason[rl] = '\0';
    }
    ws_finish(ws, code, reason);
    return n;
  }
  if (flags & CURLWS_PING) {
    size_t sent = 0;
    curl_ws_send(ws->easy, ptr, n, &sent, 0, CURLWS_PONG);
    return n;
  }
  if (flags & CURLWS_PONG) return n;
  if (flags & (CURLWS_TEXT | CURLWS_BINARY)) {
    if (flags & CURLWS_BINARY) return n;
    if (ws->accum.len + n + 1 > ws->accum.cap) {
      size_t cap = ws->accum.cap ? ws->accum.cap : 1024;
      while (cap < ws->accum.len + n + 1) cap *= 2;
      char *next = realloc(ws->accum.data, cap);
      if (!next) return n;
      ws->accum.data = next;
      ws->accum.cap = cap;
    }
    memcpy(ws->accum.data + ws->accum.len, ptr, n);
    ws->accum.len += n;
    ws->accum.data[ws->accum.len] = '\0';
    if (!(flags & CURLWS_CONT)) {
      if (ws->on_text) ws->on_text(ws->ud, ws->accum.data, ws->accum.len);
      ws->accum.len = 0;
      if (ws->accum.data) ws->accum.data[0] = '\0';
    }
  }
  return n;
}

curlu_ws_t *curlu_ws_open(curlu_t *c, const char *url, const char *token,
                          curlu_ws_open_cb on_open, curlu_ws_text_cb on_text,
                          curlu_ws_close_cb on_close, void *ud, char *err, size_t errsz) {
  curlu_ws_t *ws = calloc(1, sizeof(*ws));
  if (!ws) {
    snprintf(err, errsz, "out of memory");
    return NULL;
  }
  ws->magic = MAGIC;
  ws->kind = 2;
  ws->c = c;
  ws->on_open = on_open;
  ws->on_text = on_text;
  ws->on_close = on_close;
  ws->ud = ud;
  jb_init(&ws->accum);

  ws->easy = curl_easy_init();
  if (!ws->easy) {
    snprintf(err, errsz, "curl_easy_init failed");
    free(ws);
    return NULL;
  }
  curl_easy_setopt(ws->easy, CURLOPT_URL, url);
  curl_easy_setopt(ws->easy, CURLOPT_PRIVATE, ws);
  curl_easy_setopt(ws->easy, CURLOPT_CONNECT_ONLY, 2L);
  curl_easy_setopt(ws->easy, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(ws->easy, CURLOPT_USERAGENT, "c-dshnc/" CDSHNC_VERSION);
  curl_easy_setopt(ws->easy, CURLOPT_WRITEFUNCTION, ws_write_cb);
  curl_easy_setopt(ws->easy, CURLOPT_WRITEDATA, ws);
  char proto[768];
  snprintf(proto, sizeof(proto), "Sec-WebSocket-Protocol: %s", token ? token : "");
  ws->headers = curl_slist_append(ws->headers, proto);
  curl_easy_setopt(ws->easy, CURLOPT_HTTPHEADER, ws->headers);

  if (curl_multi_add_handle(c->multi, ws->easy) != CURLM_OK) {
    snprintf(err, errsz, "curl_multi_add_handle failed");
    curl_easy_cleanup(ws->easy);
    curl_slist_free_all(ws->headers);
    free(ws);
    return NULL;
  }
  multi_tick(c, CURL_SOCKET_TIMEOUT, 0);
  return ws;
}

int curlu_ws_send(curlu_ws_t *ws, const char *data, size_t len) {
  if (!ws || !ws->connected || ws->finished) return -1;
  size_t total = 0;
  int tries = 0;
  while (total < len) {
    size_t sent = 0;
    CURLcode rc = curl_ws_send(ws->easy, data + total, len - total, &sent, 0, CURLWS_TEXT);
    total += sent;
    if (rc == CURLE_AGAIN) {
      if (++tries > 1000) {
        log_warn("ws send: still blocked after 1000 tries");
        return -1;
      }
      uv_sleep(1);
      continue;
    }
    if (rc != CURLE_OK) {
      log_warn("ws send: %s", curl_easy_strerror(rc));
      return -1;
    }
  }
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
    int magic = *(int *)priv;
    int kind = *((int *)priv + 1);
    if (magic != MAGIC) { log_debug("curl done: unknown private"); continue; }
    log_debug("curl done: kind=%d result=%d", kind, (int)msg->data.result);
    if (kind == 1) {
      xfer_t *x = (xfer_t *)priv;
      if (x->easy == easy) finish_http(x, msg->data.result);
    } else if (kind == 2) {
      curlu_ws_t *ws = (curlu_ws_t *)priv;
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

int curlu_init(curlu_t **out, uv_loop_t *loop, char *err, size_t errsz) {
  curlu_t *c = calloc(1, sizeof(*c));
  if (!c) {
    snprintf(err, errsz, "out of memory");
    return -1;
  }
  c->loop = loop;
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
  *out = c;
  return 0;
}

void curlu_close(curlu_t *c) {
  if (!c) return;
  uv_timer_stop(&c->timer);
  uv_close((uv_handle_t *)&c->timer, NULL);
  struct sockctx *s = c->socks;
  while (s) {
    struct sockctx *next = s->next;
    if (s->used) {
      uv_poll_stop(&s->poll);
      uv_close((uv_handle_t *)&s->poll, on_poll_close);
      s->used = 0;
    }
    s = next;
  }
  curl_multi_cleanup(c->multi);
  c->multi = NULL;
  curl_global_cleanup();
}

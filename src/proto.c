#include "proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "curl_uv.h"
#include "json.h"
#include "log.h"
#include "mem.h"

#define CMD_LIMIT 1
#define MAX_OUTPUT (48 * 1024)
#define GROW_AFTER_TICKS 5

typedef struct exec_ctx exec_ctx_t;

struct proto {
  app_t *app;
  uv_loop_t *loop;
  curlu_t *net;
  int stopped;

  int announced;
  int announcing;
  int fetching;
  curlu_req_t *fetch_req;
  curlu_ws_t *ws;
  int ws_closing;      /* we closed the socket ourselves: ignore its close event */
  int wake_pending;
  int suppressed;      /* 4001 replaced: nothing to reconnect to */

  uv_timer_t retry_timer;
  int retry_started;
  long backoff_ms;

  uv_timer_t ping_timer;
  int ping_started;
  uv_timer_t pong_timer;
  int pong_started;
  long ping_seq;
  long awaiting_pong;
  uint64_t last_seen;
  int ticks_without_commands;

  exec_ctx_t *exec;
};

struct exec_ctx {
  proto_t *p;
  long seq;
  char command[8192];
  char cwd[1024];
  int has_cwd;
  int timeout_s;
  int spawn_failed;

  jbuf_t out;
  jbuf_t err;
  size_t out_total;
  size_t err_total;

  uv_process_t proc;
  uv_pipe_t out_pipe;
  uv_pipe_t err_pipe;
  int proc_exited;
  int out_closed;
  int err_closed;
  int exit_status;
  int term_signal;
  int timed_out;
  uv_timer_t timer;
  int timer_started;
  int done;
  char *result_body;
};

static void start_fetch_if_idle(proto_t *p);
static void do_announce(proto_t *p);
static void open_ws(proto_t *p);
static void send_state(proto_t *p);
static void schedule_retry(proto_t *p, long ms);
static void schedule_ping(proto_t *p);
static void note_seen(proto_t *p);
static void reset_generation(proto_t *p, const char *why);
static void on_ping_timer(uv_timer_t *timer);
static void result_done(curlu_req_t *req, long status, const char *body, size_t len,
                        const char *error, void *ud);

static uint64_t now_ms(proto_t *p) {
  return uv_now(p->loop);
}

/* ── helpers ─────────────────────────────────────────────────────────── */

static void adopt_commandno(proto_t *p, const jval_t *named) {
  if (!named || named->type != J_NUM) return;
  long v = (long)named->num;
  if (v > p->app->max_commandno) p->app->max_commandno = v;
}

static int ping_multiplier(int ticks, int factor) {
  int cap = factor > 0 ? factor : 1;
  if (ticks < GROW_AFTER_TICKS) return 1;
  int m = 2 + (ticks - GROW_AFTER_TICKS);
  return m < cap ? m : cap;
}

static long ping_delay_ms(int interval_s, int factor, int ticks) {
  if (interval_s <= 0) return 0;
  return (long)interval_s * ping_multiplier(ticks, factor) * 1000L;
}

static void url_join(char *out, size_t sz, const char *base, const char *path) {
  size_t n = strlen(base);
  while (n > 0 && base[n - 1] == '/') n--;
  snprintf(out, sz, "%.*s%s", (int)n, base, path);
}

static void ws_url_of(const char *base, char *out, size_t sz) {
  if (strncmp(base, "https://", 8) == 0) snprintf(out, sz, "wss://%s/v1/ws", base + 8);
  else if (strncmp(base, "http://", 7) == 0) snprintf(out, sz, "ws://%s/v1/ws", base + 7);
  else snprintf(out, sz, "ws://%s/v1/ws", base);
  char *q = strstr(out, "/v1/ws");
  if (q && q > out && q[-1] == '/') memmove(q - 1, q, strlen(q) + 1);
}

/* ── ping ────────────────────────────────────────────────────────────── */

static void on_pong_timeout(uv_timer_t *timer);

static void schedule_ping(proto_t *p) {
  if (p->ping_started) {
    uv_timer_stop(&p->ping_timer);
    p->ping_started = 0;
  }
  long delay = ping_delay_ms(p->app->cfg.ping_interval, p->app->cfg.max_ping_interval_factor,
                             p->ticks_without_commands);
  if (!delay) return;
  uint64_t now = now_ms(p);
  uint64_t elapsed = now > p->last_seen ? now - p->last_seen : 0;
  uint64_t wait = (uint64_t)delay > elapsed ? (uint64_t)delay - elapsed : 0;
  uv_timer_start(&p->ping_timer, on_ping_timer, wait, 0);
  p->ping_started = 1;
}

static void note_seen(proto_t *p) {
  p->last_seen = now_ms(p);
  if (p->pong_started) {
    uv_timer_stop(&p->pong_timer);
    p->pong_started = 0;
  }
  schedule_ping(p);
}

static void ws_dead(proto_t *p, const char *why);

static void on_pong_timeout(uv_timer_t *timer) {
  proto_t *p = timer->data;
  p->pong_started = 0;
  if (p->stopped) return;
  p->awaiting_pong = 0;
  ws_dead(p, "no pong");
}

static void on_ping_timer(uv_timer_t *timer) {
  proto_t *p = timer->data;
  p->ping_started = 0;
  if (p->stopped) return;
  long delay = ping_delay_ms(p->app->cfg.ping_interval, p->app->cfg.max_ping_interval_factor,
                             p->ticks_without_commands);
  if (!delay) return;
  uint64_t now = now_ms(p);
  if (now - p->last_seen < (uint64_t)delay) {
    schedule_ping(p);
    return;
  }
  if (!p->ws || !p->app->ws_connected) return;
  long no = ++p->ping_seq;
  p->awaiting_pong = no;
  char frame[64];
  int n = snprintf(frame, sizeof(frame), "{\"t\":\"ping\",\"no\":%ld}", no);
  curlu_ws_send(p->ws, frame, (size_t)n);
  uv_timer_start(&p->pong_timer, on_pong_timeout, (uint64_t)delay, 0);
  p->pong_started = 1;
}

static void ws_dead(proto_t *p, const char *why) {
  log_warn("ws: %s", why);
  p->app->ws_connected = 0;
  if (p->ws) {
    curlu_ws_t *ws = p->ws;
    p->ws = NULL;
    p->ws_closing = 1;
    curlu_ws_close(ws);
  }
  schedule_retry(p, 1000);
}

/* ── state frame, announce ───────────────────────────────────────────── */

static void send_state(proto_t *p) {
  if (!p->ws || !p->app->ws_connected) return;
  jbuf_t b;
  jb_init(&b);
  jb_puts(&b, "{\"t\":\"state\",\"epoch\":");
  if (p->app->epoch_known) jb_printf(&b, "%ld", p->app->epoch);
  else jb_puts(&b, "null");
  jb_printf(&b, ",\"client_epoch\":%ld", p->app->client_epoch);
  jb_printf(&b, ",\"max_commandno\":%ld}", p->app->max_commandno);
  curlu_ws_send(p->ws, b.data, b.len);
  jb_free(&b);
}

static void shell_api_json(jbuf_t *b) {
  jb_puts(b,
    "[{\"name\":\"shell\",\"version\":\"c-dshnc-" CDSHNC_VERSION "\","
    "\"description\":\"run a shell command\",\"methods\":[{"
    "\"method\":\"exec\",\"description\":\"run a command in a shell\","
    "\"args\":{\"type\":\"object\",\"properties\":{"
    "\"command\":{\"type\":\"string\"},\"cwd\":{\"type\":\"string\"},"
    "\"timeout\":{\"type\":\"number\"},\"stdin\":{\"type\":\"string\"}},"
    "\"required\":[\"command\"],\"additionalProperties\":false}}]}]");
}

static void on_announce_response(curlu_req_t *req, long status, const char *body, size_t len,
                                 const char *error, void *ud) {
  proto_t *p = ud;
  (void)req;
  p->announcing = 0;
  if (p->stopped) return;
  if (error) {
    log_warn("announce: %s", error);
    p->backoff_ms = p->backoff_ms ? (p->backoff_ms * 2 > 30000 ? 30000 : p->backoff_ms * 2) : 1000;
    schedule_retry(p, p->backoff_ms);
    return;
  }
  const char *perr = NULL;
  char *text = malloc(len + 1);
  if (!text) {
    schedule_retry(p, 1000);
    return;
  }
  memcpy(text, body, len);
  text[len] = '\0';
  jval_t *root = json_parse(text, &perr);
  free(text);

  if (status == 200 && root) {
    const jval_t *epoch = json_obj_get(root, "epoch");
    if (epoch && epoch->type == J_NUM) {
      p->app->epoch_known = 1;
      p->app->epoch = (long)epoch->num;
    }
    const jval_t *node = json_obj_get(root, "node");
    if (node && node->type == J_NUM) p->app->node_id = (long)node->num;
    const jval_t *warnings = json_obj_get(root, "warnings");
    if (warnings && warnings->type == J_ARR) {
      for (size_t i = 0; i < warnings->count; i++) {
        const jval_t *w = warnings->items[i];
        if (w->type == J_STR) log_warn("announce: %s", w->str);
      }
    }
    p->announced = 1;
    p->app->announced = 1;
    p->backoff_ms = 0;
    log_info("announced: node=%ld epoch=%ld", p->app->node_id, p->app->epoch);
    if (!p->ws) open_ws(p);
    start_fetch_if_idle(p);
    json_free(root);
    return;
  }

  const char *code = NULL;
  if (root) {
    const jval_t *c = json_obj_get(root, "code");
    if (c && c->type == J_STR) code = c->str;
  }
  if (status == 409) {
    log_warn("announce: 409 %s", code ? code : "");
    p->announced = 0;
    p->app->announced = 0;
    if (code && strcmp(code, "epoch-mismatch") == 0) {
      p->app->epoch_known = 0;
      p->app->epoch = 0;
    }
    json_free(root);
    schedule_retry(p, 0);
    return;
  }
  if (status == 401) {
    log_error("announce: token rejected (401)");
    p->announced = 0;
    p->app->announced = 0;
    json_free(root);
    schedule_retry(p, 30000);
    return;
  }
  log_warn("announce: unexpected HTTP %ld %s", status, code ? code : "");
  json_free(root);
  p->backoff_ms = p->backoff_ms ? (p->backoff_ms * 2 > 30000 ? 30000 : p->backoff_ms * 2) : 1000;
  schedule_retry(p, p->backoff_ms);
}

static void do_announce(proto_t *p) {
  if (p->stopped || p->announced || p->announcing) return;
  if (!p->app->cfg.server[0] || !p->app->cfg.token[0]) return;
  p->announcing = 1;
  p->app->client_epoch += 1;

  jbuf_t b;
  jb_init(&b);
  jb_puts(&b, "{\"epoch\":");
  if (p->app->epoch_known) jb_printf(&b, "%ld", p->app->epoch);
  else jb_puts(&b, "null");
  jb_printf(&b, ",\"client_epoch\":%ld", p->app->client_epoch);
  jb_puts(&b, ",\"apis\":");
  shell_api_json(&b);
  jb_puts(&b, ",\"workdir\":");
  if (p->app->cfg.workdir[0]) jb_json_str(&b, p->app->cfg.workdir);
  else jb_puts(&b, "null");
  jb_puts(&b, ",\"access\":");
  jb_json_str(&b, p->app->cfg.max);
  jb_puts(&b, ",\"base\":");
  jb_json_str(&b, p->app->cfg.base);
  jb_printf(&b, ",\"allowEscalation\":%s", strcmp(p->app->cfg.approver, "none") != 0 ? "true" : "false");
  jb_puts(&b, ",\"approver\":");
  jb_json_str(&b, p->app->cfg.approver);
  jb_puts(&b, ",\"platform\":\"c-dshnc\",\"clientVersion\":\"c-dshnc-" CDSHNC_VERSION "\"");
  long uptime = (long)(time(NULL) - p->app->started);
  if (uptime < 0) uptime = 0;
  jb_printf(&b, ",\"uptimeSeconds\":%ld}", uptime);

  char url[1024];
  url_join(url, sizeof(url), p->app->cfg.server, "/v1/announce");
  log_info("announce: PUT %s (client_epoch=%ld)", url, p->app->client_epoch);
  if (!curlu_http(p->net, "PUT", url, p->app->cfg.token, "application/json",
                  b.data, b.len, on_announce_response, p)) {
    p->announcing = 0;
    log_warn("announce: cannot start the request");
    schedule_retry(p, 1000);
  }
  jb_free(&b);
}

/* ── WebSocket ───────────────────────────────────────────────────────── */

static void ws_on_open(void *ud) {
  proto_t *p = ud;
  if (p->stopped) return;
  p->app->ws_connected = 1;
  log_info("ws: connected");
  note_seen(p);
  send_state(p);
  p->wake_pending = 1;
  start_fetch_if_idle(p);
}

static void ws_on_text(void *ud, const char *data, size_t len) {
  proto_t *p = ud;
  if (p->stopped) return;
  const char *perr = NULL;
  char *text = malloc(len + 1);
  if (!text) return;
  memcpy(text, data, len);
  text[len] = '\0';
  jval_t *frame = json_parse(text, &perr);
  free(text);
  if (!frame || frame->type != J_OBJ) {
    log_warn("ws: bad frame: %s", perr ? perr : "not an object");
    json_free(frame);
    return;
  }
  const char *t = json_str(json_obj_get(frame, "t"), NULL);
  if (t && strcmp(t, "state") == 0) {
    const jval_t *epoch = json_obj_get(frame, "epoch");
    if (epoch && epoch->type == J_NUM) {
      long e = (long)epoch->num;
      if (!p->app->epoch_known) {
        p->app->epoch_known = 1;
        p->app->epoch = e;
      } else if (p->app->epoch != e) {
        log_warn("ws: epoch %ld, ours %ld — reset", e, p->app->epoch);
        json_free(frame);
        reset_generation(p, "epoch-mismatch");
        return;
      }
    }
    adopt_commandno(p, json_obj_get(frame, "max_commandno"));
    note_seen(p);
    p->wake_pending = 1;
    start_fetch_if_idle(p);
  } else if (t && strcmp(t, "pong") == 0) {
    const jval_t *no = json_obj_get(frame, "no");
    if (no && no->type == J_NUM && p->awaiting_pong && (long)no->num == p->awaiting_pong) {
      p->awaiting_pong = 0;
      if (p->pong_started) {
        uv_timer_stop(&p->pong_timer);
        p->pong_started = 0;
      }
    }
    p->ticks_without_commands++;
    note_seen(p);
  } else {
    log_debug("ws: unknown frame t=%s", t ? t : "(none)");
  }
  json_free(frame);
}

static void ws_on_close(void *ud, int code, const char *reason) {
  proto_t *p = ud;
  if (p->ws_closing) {
    p->ws_closing = 0;
    p->ws = NULL;
    p->app->ws_connected = 0;
    return;
  }
  p->ws = NULL;
  p->app->ws_connected = 0;
  if (p->stopped) return;
  log_info("ws: closed code=%d reason=%s", code, reason ? reason : "");
  if (code == 4001 && reason && strcmp(reason, "replaced") == 0) {
    log_error("ws: replaced by another instance of this node — not reconnecting");
    p->suppressed = 1;
    return;
  }
  if (code == 4409 || code == 4001) {
    reset_generation(p, code == 4409 ? "4409" : "client-epoch");
    return;
  }
  schedule_retry(p, 1000);
}

static void open_ws(proto_t *p) {
  if (p->stopped || p->ws || p->suppressed) return;
  if (!p->app->cfg.server[0] || !p->app->cfg.token[0]) return;
  char url[1024];
  ws_url_of(p->app->cfg.server, url, sizeof(url));
  char err[256] = "";
  p->ws = curlu_ws_open(p->net, url, p->app->cfg.token, ws_on_open, ws_on_text, ws_on_close, p, err, sizeof(err));
  if (!p->ws) log_warn("ws: cannot open %s: %s", url, err);
}

/* ── generations ─────────────────────────────────────────────────────── */

static void reset_generation(proto_t *p, const char *why) {
  log_info("reset generation: %s", why ? why : "");
  p->app->epoch_known = 0;
  p->app->epoch = 0;
  p->announced = 0;
  p->app->announced = 0;
  p->wake_pending = 1;
  p->app->ws_connected = 0;
  if (p->ws) {
    curlu_ws_t *ws = p->ws;
    p->ws = NULL;
    p->ws_closing = 1;
    curlu_ws_close(ws);
  }
  schedule_retry(p, 0);
}

/* ── retry timer ─────────────────────────────────────────────────────── */

static void on_retry(uv_timer_t *timer) {
  proto_t *p = timer->data;
  p->retry_started = 0;
  if (p->stopped || p->suppressed) return;
  if (!p->announced) {
    do_announce(p);
    return;
  }
  if (!p->ws) open_ws(p);
  start_fetch_if_idle(p);
}

static void schedule_retry(proto_t *p, long ms) {
  if (p->stopped) return;
  uv_timer_start(&p->retry_timer, on_retry, (uint64_t)ms, 0);
  p->retry_started = 1;
}

/* ── building results ────────────────────────────────────────────────── */

static void build_result(exec_ctx_t *x) {
  jbuf_t b;
  jb_init(&b);
  if (x->spawn_failed) {
    jb_puts(&b, "{\"ok\":false,\"code\":\"internal\",\"message\":\"cannot spawn the shell\"}");
  } else if (x->timed_out) {
    jb_puts(&b, "{\"ok\":false,\"code\":\"timeout\",\"message\":\"command timed out\"}");
  } else {
    jb_puts(&b, "{\"ok\":true,\"results\":[{\"type\":\"text\",\"text\":");
    jb_json_str(&b, x->out.data ? x->out.data : "");
    jb_puts(&b, "},{\"type\":\"text\",\"text\":");
    jb_json_str(&b, x->err.data ? x->err.data : "");
    jb_puts(&b, "},{\"type\":\"text\",\"text\":");
    jbuf_t report;
    jb_init(&report);
    if (x->term_signal) jb_printf(&report, "{\"code\":null,\"signal\":%d}", x->term_signal);
    else jb_printf(&report, "{\"code\":%d,\"signal\":null}", x->exit_status);
    jb_json_str(&b, report.data ? report.data : "{}");
    jb_free(&report);
    jb_puts(&b, "}]}");
  }
  x->result_body = b.data;
}

static void on_exec_final_close(uv_handle_t *h) {
  exec_ctx_t *x = h->data;
  jb_free(&x->out);
  jb_free(&x->err);
  free(x->result_body);
  free(x);
}

/* The context dies with its timer: every other handle (the child, its pipes)
   was closed before this, so nothing touches x after the free. */
static void exec_cleanup(exec_ctx_t *x) {
  if (x->timer_started) uv_timer_stop(&x->timer);
  x->timer_started = 0;
  uv_close((uv_handle_t *)&x->timer, on_exec_final_close);
}

static void try_finish_exec(exec_ctx_t *x) {
  if (x->done) return;
  if (!x->proc_exited || !x->out_closed || !x->err_closed) return;
  x->done = 1;
  proto_t *p = x->p;
  build_result(x);
  char url[1024];
  char path[128];
  snprintf(path, sizeof(path), "/v1/commands/%ld/result", x->seq);
  url_join(url, sizeof(url), p->app->cfg.server, path);
  log_debug("command seq=%ld done: code=%d signal=%d timed_out=%d", x->seq, x->exit_status,
            x->term_signal, x->timed_out);
  if (!curlu_http(p->net, "POST", url, p->app->cfg.token, "application/json",
                  x->result_body, strlen(x->result_body), result_done, x)) {
    log_warn("result seq=%ld: cannot start the request", x->seq);
    p->exec = NULL;
    exec_cleanup(x);
  }
}

static void result_done(curlu_req_t *req, long status, const char *body, size_t len,
                        const char *error, void *ud) {
  exec_ctx_t *x = ud;
  proto_t *p = x->p;
  (void)req;
  (void)body;
  (void)len;
  if (error) log_warn("result seq=%ld: %s", x->seq, error);
  else if (status != 200) log_warn("result seq=%ld: HTTP %ld", x->seq, status);
  else log_debug("result seq=%ld: delivered", x->seq);
  p->exec = NULL;
  exec_cleanup(x);
  if (p->stopped) return;
  send_state(p);
  start_fetch_if_idle(p);
}

/* ── shell execution ─────────────────────────────────────────────────── */

static void on_pipe_alloc(uv_handle_t *h, size_t suggested, uv_buf_t *buf) {
  (void)h;
  (void)suggested;
  buf->base = malloc(4096);
  buf->len = buf->base ? 4096 : 0;
}

static void append_output(jbuf_t *b, size_t *total, const char *data, size_t n) {
  *total += n;
  if (b->len >= (size_t)MAX_OUTPUT) return;
  size_t room = (size_t)MAX_OUTPUT - b->len;
  if (n > room) n = room;
  if (b->len + n + 1 > b->cap) {
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < b->len + n + 1) cap *= 2;
    char *next = realloc(b->data, cap);
    if (!next) return;
    b->data = next;
    b->cap = cap;
  }
  memcpy(b->data + b->len, data, n);
  b->len += n;
  b->data[b->len] = '\0';
}

static void add_clipped_marker(jbuf_t *b, size_t total) {
  if (total <= (size_t)MAX_OUTPUT) return;
  char marker[128];
  snprintf(marker, sizeof(marker), "\n[output clipped: shown %d of %zu bytes]", MAX_OUTPUT, total);
  size_t mlen = strlen(marker);
  if (b->len + mlen + 1 > b->cap) {
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < b->len + mlen + 1) cap *= 2;
    char *next = realloc(b->data, cap);
    if (!next) return;
    b->data = next;
    b->cap = cap;
  }
  memcpy(b->data + b->len, marker, mlen);
  b->len += mlen;
  b->data[b->len] = '\0';
}

static void on_exec_pipe(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
  exec_ctx_t *x = stream->data;
  if (nread > 0) {
    if (stream == (uv_stream_t *)&x->out_pipe) append_output(&x->out, &x->out_total, buf->base, (size_t)nread);
    else append_output(&x->err, &x->err_total, buf->base, (size_t)nread);
    free(buf->base);
    return;
  }
  free(buf->base);
  if (nread < 0) {
    uv_read_stop(stream);
    if (stream == (uv_stream_t *)&x->out_pipe) {
      x->out_closed = 1;
      add_clipped_marker(&x->out, x->out_total);
    } else {
      x->err_closed = 1;
      add_clipped_marker(&x->err, x->err_total);
    }
    uv_close((uv_handle_t *)stream, NULL);
    try_finish_exec(x);
  }
}

static void on_exec_exit(uv_process_t *proc, long exit_status, int term_signal) {
  exec_ctx_t *x = proc->data;
  x->proc_exited = 1;
  x->exit_status = (int)exit_status;
  x->term_signal = term_signal;
  uv_close((uv_handle_t *)proc, NULL);
  try_finish_exec(x);
}

static void on_exec_timeout(uv_timer_t *timer) {
  exec_ctx_t *x = timer->data;
  if (x->proc_exited) return;
  x->timed_out = 1;
  log_warn("command seq=%ld: timeout after %ds — killing", x->seq, x->timeout_s);
  uv_process_kill(&x->proc, SIGKILL);
}

static void start_exec(proto_t *p, long seq, const char *command, const char *cwd,
                       int timeout_s) {
  exec_ctx_t *x = calloc(1, sizeof(*x));
  if (!x) {
    log_error("command seq=%ld: out of memory", seq);
    return;
  }
  x->p = p;
  x->seq = seq;
  snprintf(x->command, sizeof(x->command), "%s", command);
  if (cwd && *cwd) {
    snprintf(x->cwd, sizeof(x->cwd), "%s", cwd);
    x->has_cwd = 1;
  }
  x->timeout_s = timeout_s > 0 ? timeout_s : 60;
  jb_init(&x->out);
  jb_init(&x->err);
  p->exec = x;

  uv_loop_t *loop = p->loop;
  uv_timer_init(loop, &x->timer);
  x->timer.data = x;

  char *argv[4];
  argv[0] = "/bin/sh";
  argv[1] = "-c";
  argv[2] = x->command;
  argv[3] = NULL;

  uv_process_options_t opts;
  memset(&opts, 0, sizeof(opts));
  opts.file = argv[0];
  opts.args = argv;
  opts.exit_cb = on_exec_exit;
  if (x->has_cwd) opts.cwd = x->cwd;

  uv_stdio_container_t stdio[3];
  memset(stdio, 0, sizeof(stdio));
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[1].data.stream = (uv_stream_t *)&x->out_pipe;
  stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[2].data.stream = (uv_stream_t *)&x->err_pipe;
  opts.stdio = stdio;
  opts.stdio_count = 3;

  uv_pipe_init(loop, &x->out_pipe, 0);
  uv_pipe_init(loop, &x->err_pipe, 0);
  x->out_pipe.data = x;
  x->err_pipe.data = x;

  int rc = uv_spawn(loop, &x->proc, &opts);
  if (rc != 0) {
    log_warn("command seq=%ld: cannot spawn: %s", seq, uv_strerror(rc));
    x->spawn_failed = 1;
    x->proc_exited = 1;
    x->out_closed = 1;
    x->err_closed = 1;
    uv_close((uv_handle_t *)&x->out_pipe, NULL);
    uv_close((uv_handle_t *)&x->err_pipe, NULL);
    try_finish_exec(x);
    return;
  }
  x->proc.data = x;
  uv_read_start((uv_stream_t *)&x->out_pipe, on_pipe_alloc, on_exec_pipe);
  uv_read_start((uv_stream_t *)&x->err_pipe, on_pipe_alloc, on_exec_pipe);
  uv_timer_start(&x->timer, on_exec_timeout, (uint64_t)x->timeout_s * 1000, 0);
  x->timer_started = 1;
}

static void answer_simple(proto_t *p, long seq, const char *json) {
  exec_ctx_t *x = calloc(1, sizeof(*x));
  if (!x) return;
  x->p = p;
  x->seq = seq;
  x->done = 1;
  jb_init(&x->out);
  jb_init(&x->err);
  x->result_body = strdup(json);
  x->proc_exited = 1;
  x->out_closed = 1;
  x->err_closed = 1;
  uv_timer_init(p->loop, &x->timer);
  x->timer.data = x;
  p->exec = x;
  char url[1024];
  char path[128];
  snprintf(path, sizeof(path), "/v1/commands/%ld/result", seq);
  url_join(url, sizeof(url), p->app->cfg.server, path);
  if (!curlu_http(p->net, "POST", url, p->app->cfg.token, "application/json",
                  x->result_body, strlen(x->result_body), result_done, x)) {
    p->exec = NULL;
    exec_cleanup(x);
  }
}

static void handle_command(proto_t *p, const jval_t *cmd) {
  const jval_t *seq_v = json_obj_get(cmd, "seq");
  long seq = (seq_v && seq_v->type == J_NUM) ? (long)seq_v->num : 0;
  const char *method = json_str(json_obj_get(cmd, "method"), "");
  if (strcmp(method, "#INTERNAL.FLUSH") == 0) {
    answer_simple(p, seq, "{\"ok\":true,\"results\":[{\"type\":\"text\",\"text\":\"{\\\"flushed\\\":true}\"}]}");
    return;
  }
  if (strcmp(method, "#INTERNAL.CANCEL") == 0) {
    answer_simple(p, seq, "{\"ok\":true,\"results\":[{\"type\":\"text\",\"text\":\"{\\\"ignored\\\":\\\"#INTERNAL.CANCEL\\\"}\"}]}");
    return;
  }
  if (strncmp(method, "#INTERNAL.", 10) == 0) {
    answer_simple(p, seq, "{\"ok\":false,\"code\":\"unknown_method\",\"message\":\"control command not supported\"}");
    return;
  }
  if (strcmp(method, "exec") != 0) {
    answer_simple(p, seq, "{\"ok\":false,\"code\":\"unknown_method\",\"message\":\"only exec is implemented\"}");
    return;
  }
  const jval_t *args = json_obj_get(cmd, "args");
  const char *command = json_str(json_obj_get(args, "command"), NULL);
  if (!command || !*command) {
    answer_simple(p, seq, "{\"ok\":false,\"code\":\"bad_args\",\"message\":\"command is required\"}");
    return;
  }
  const jval_t *sb = json_obj_get(cmd, "sandbox");
  const char *mode = json_str(json_obj_get(sb, "mode"), "full");
  if (mode && strcmp(mode, "full") != 0) {
    answer_simple(p, seq, "{\"ok\":false,\"code\":\"sandbox_unavailable\",\"message\":\"c-dshnc has no sandbox: only mode full is supported\"}");
    return;
  }
  const char *cwd = json_str(json_obj_get(args, "cwd"), NULL);
  if (!cwd) cwd = p->app->cfg.workdir[0] ? p->app->cfg.workdir : NULL;
  int timeout_s = 0;
  const jval_t *tv = json_obj_get(args, "timeout");
  if (!tv) tv = json_obj_get(cmd, "timeout");
  if (tv && tv->type == J_NUM) timeout_s = (int)tv->num;
  log_info("command seq=%ld: exec (timeout=%ds)", seq, timeout_s > 0 ? timeout_s : 60);
  start_exec(p, seq, command, cwd, timeout_s);
}

static void on_fetch_response(curlu_req_t *req, long status, const char *body, size_t len,
                              const char *error, void *ud) {
  proto_t *p = ud;
  (void)req;
  p->fetching = 0;
  p->fetch_req = NULL;
  if (p->stopped) return;
  if (error) {
    log_warn("commands: %s", error);
    p->backoff_ms = p->backoff_ms ? (p->backoff_ms * 2 > 30000 ? 30000 : p->backoff_ms * 2) : 1000;
    schedule_retry(p, p->backoff_ms);
    return;
  }
  char *text = malloc(len + 1);
  if (!text) return;
  memcpy(text, body, len);
  text[len] = '\0';
  const char *perr = NULL;
  jval_t *root = json_parse(text, &perr);
  free(text);

  if (status == 409) {
    const char *code = NULL;
    if (root) {
      const jval_t *c = json_obj_get(root, "code");
      if (c && c->type == J_STR) code = c->str;
    }
    log_warn("commands: 409 %s", code ? code : "");
    char codebuf[64];
    snprintf(codebuf, sizeof(codebuf), "%s", code ? code : "409");
    json_free(root);
    reset_generation(p, codebuf);
    return;
  }
  if (status == 401) {
    log_error("commands: token rejected (401)");
    json_free(root);
    schedule_retry(p, 30000);
    return;
  }
  if (status != 200 || !root) {
    log_warn("commands: HTTP %ld %s", status, perr ? perr : "");
    json_free(root);
    p->backoff_ms = p->backoff_ms ? (p->backoff_ms * 2 > 30000 ? 30000 : p->backoff_ms * 2) : 1000;
    schedule_retry(p, p->backoff_ms);
    return;
  }

  const jval_t *epoch = json_obj_get(root, "epoch");
  if (epoch && epoch->type == J_NUM) {
    long e = (long)epoch->num;
    if (!p->app->epoch_known) {
      p->app->epoch_known = 1;
      p->app->epoch = e;
    } else if (p->app->epoch != e) {
      log_warn("commands: epoch %ld, ours %ld — reset", e, p->app->epoch);
      json_free(root);
      reset_generation(p, "epoch-mismatch");
      return;
    }
  }
  adopt_commandno(p, json_obj_get(root, "max_commandno"));

  const jval_t *commands = json_obj_get(root, "commands");
  const jval_t *first = NULL;
  if (commands && commands->type == J_ARR && commands->count > 0) first = commands->items[0];
  if (first && first->type == J_OBJ) {
    const jval_t *seq = json_obj_get(first, "seq");
    if (seq && seq->type == J_NUM && (long)seq->num > p->app->max_commandno) {
      p->app->max_commandno = (long)seq->num;
    }
    p->ticks_without_commands = 0;
    note_seen(p);
    p->backoff_ms = 0;
    handle_command(p, first);
  } else {
    send_state(p);
    if (p->wake_pending) {
      p->wake_pending = 0;
      start_fetch_if_idle(p);
    }
  }
  json_free(root);
}

static void do_fetch(proto_t *p) {
  if (p->stopped || p->fetching || !p->announced) return;
  char url[1024];
  char query[256];
  if (p->app->epoch_known) {
    snprintf(query, sizeof(query), "/v1/commands?limit=%d&epoch=%ld&client_epoch=%ld&max_commandno=%ld",
             CMD_LIMIT, p->app->epoch, p->app->client_epoch, p->app->max_commandno);
  } else {
    snprintf(query, sizeof(query), "/v1/commands?limit=%d&client_epoch=%ld&max_commandno=%ld",
             CMD_LIMIT, p->app->client_epoch, p->app->max_commandno);
  }
  url_join(url, sizeof(url), p->app->cfg.server, query);
  p->fetching = 1;
  p->fetch_req = curlu_http(p->net, "GET", url, p->app->cfg.token, NULL, NULL, 0,
                            on_fetch_response, p);
  if (!p->fetch_req) {
    p->fetching = 0;
    log_warn("commands: cannot start the request");
    schedule_retry(p, 1000);
  }
}

static void start_fetch_if_idle(proto_t *p) {
  if (p->stopped || p->fetching || p->exec || !p->announced) return;
  p->wake_pending = 0;
  do_fetch(p);
}

/* ── lifecycle ───────────────────────────────────────────────────────── */

int proto_start(app_t *app, uv_loop_t *loop, proto_t **out, char *err, size_t errsz) {
  proto_t *p = calloc(1, sizeof(*p));
  if (!p) {
    snprintf(err, errsz, "out of memory");
    return -1;
  }
  p->app = app;
  p->loop = loop;
  if (curlu_init(&p->net, loop, err, errsz) != 0) {
    free(p);
    return -1;
  }
  uv_timer_init(loop, &p->retry_timer);
  p->retry_timer.data = p;
  uv_timer_init(loop, &p->ping_timer);
  p->ping_timer.data = p;
  uv_timer_init(loop, &p->pong_timer);
  p->pong_timer.data = p;
  p->last_seen = now_ms(p);
  *out = p;
  if (app->cfg.server[0] && app->cfg.token[0]) {
    do_announce(p);
  } else {
    log_warn("no server or node token in the config: the remote loop stays idle");
  }
  return 0;
}

void proto_final_free(proto_t *p) {
  if (!p) return;
  curlu_close(p->net);
  free(p);
}

void proto_stop(proto_t *p) {
  if (!p) return;
  p->stopped = 1;
  uv_timer_stop(&p->retry_timer);
  uv_timer_stop(&p->ping_timer);
  uv_timer_stop(&p->pong_timer);
  uv_close((uv_handle_t *)&p->retry_timer, NULL);
  uv_close((uv_handle_t *)&p->ping_timer, NULL);
  uv_close((uv_handle_t *)&p->pong_timer, NULL);
  if (p->ws) {
    curlu_ws_t *ws = p->ws;
    p->ws = NULL;
    p->ws_closing = 1;
    curlu_ws_close(ws);
  }
  if (p->exec && !p->exec->proc_exited) {
    uv_process_kill(&p->exec->proc, SIGTERM);
  }
}

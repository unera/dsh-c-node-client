#include "proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
extern char **environ;
#endif

#include "arena.h"
#include "curl_uv.h"
#include "json.h"
#include "log.h"

#define MAX_OUTPUT (48 * 1024)
#define GROW_AFTER_TICKS 5
#define SCRATCH_BYTES (256 * 1024)
#define RESPONSE_BYTES (128 * 1024)

enum { SLOT_FREE = 0, SLOT_RUNNING, SLOT_REPORTING, SLOT_CLOSING };

static const char OOM_RESULT[] =
  "{\"ok\":false,\"code\":\"internal\",\"message\":\"arena exhausted: result does not fit\"}";

typedef struct proto proto_t;

typedef struct slot {
  proto_t *p;
  int state;
  int counted; /* in app->commands_running */
  arena_t arena;
  long seq;

  char *command;
  char *cwd;
  int has_cwd;
  int timeout_s;
  time_t started;
  char *stdin_data;
  size_t stdin_len;

  jbuf_t out;
  jbuf_t errout;
  size_t out_total;
  size_t err_total;
  int cancelled;
  int is_approve; /* this slot runs the local approval dialogue */
  int flush_wait; /* a #INTERNAL.FLUSH barrier waiting for the other slots */

  uv_process_t proc;
  uv_pipe_t out_pipe;
  uv_pipe_t err_pipe;
  uv_pipe_t in_pipe;
  int in_open;
  uv_timer_t timer;
  int proc_open;
  int out_open;
  int err_open;
  int timer_open;
  int timer_started;

  int proc_exited;
  int out_closed;
  int err_closed;
  int exit_status;
  int term_signal;
  int timed_out;
  int spawn_failed;
  int done;
  int open_handles;
  const char *result_body;
} slot_t;

struct proto {
  app_t *app;
  uv_loop_t *loop;
  curlu_t *net;
  int stopped;

  int announced;
  int announcing;
  int fetching;
  curlu_ws_t *ws;
  int ws_closing;
  int wake_pending;
  int suppressed;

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

  arena_t scratch; /* bodies and parsed answers of the protocol itself */
  slot_t *slots;
  int slot_count;

  int draining;        /* no new commands: wait for the running ones */
  int drain_done;
  proto_drain_cb drain_cb;
  void *drain_ud;
  uv_timer_t drain_timer;
  int drain_timer_open;
};

/* forward declarations */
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
static void slot_finalize_free(slot_t *s);
static void slot_close_handles(slot_t *s);
static void state_save(proto_t *p);
static void state_load(proto_t *p);
static void slot_answer_static(slot_t *s, const char *body);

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
  if (p->draining) return; /* "I am waiting" would be a lie: we are draining */
  if (!p->ws || !p->app->ws_connected) return;
  char frame[192];
  int n;
  if (p->app->epoch_known) {
    n = snprintf(frame, sizeof(frame),
                 "{\"t\":\"state\",\"epoch\":%ld,\"client_epoch\":%ld,\"max_commandno\":%ld}",
                 p->app->epoch, p->app->client_epoch, p->app->max_commandno);
  } else {
    n = snprintf(frame, sizeof(frame),
                 "{\"t\":\"state\",\"epoch\":null,\"client_epoch\":%ld,\"max_commandno\":%ld}",
                 p->app->client_epoch, p->app->max_commandno);
  }
  if (n > 0) curlu_ws_send(p->ws, frame, (size_t)n);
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
  arena_reset(&p->scratch);
  const char *perr = NULL;
  char *text = arena_alloc(&p->scratch, len + 1);
  jval_t *root = NULL;
  if (text) {
    memcpy(text, body, len);
    text[len] = '\0';
    root = json_parse(&p->scratch, text, &perr);
  }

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
    state_save(p);
    log_info("announced: node=%ld epoch=%ld", p->app->node_id, p->app->epoch);
    if (!p->ws) open_ws(p);
    start_fetch_if_idle(p);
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
    schedule_retry(p, 0);
    return;
  }
  if (status == 401) {
    log_error("announce: token rejected (401)");
    p->announced = 0;
    p->app->announced = 0;
    schedule_retry(p, 30000);
    return;
  }
  log_warn("announce: unexpected HTTP %ld %s", status, code ? code : "");
  p->backoff_ms = p->backoff_ms ? (p->backoff_ms * 2 > 30000 ? 30000 : p->backoff_ms * 2) : 1000;
  schedule_retry(p, p->backoff_ms);
}

static void do_announce(proto_t *p) {
  if (p->stopped || p->announced || p->announcing) return;
  if (!p->app->cfg.server[0] || !p->app->cfg.token[0]) return;
  p->announcing = 1;
  p->app->client_epoch += 1;
  state_save(p);

  arena_reset(&p->scratch);
  jbuf_t b;
  jb_init_arena(&b, &p->scratch, 4096);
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
  if (b.oom) {
    p->announcing = 0;
    log_error("announce: does not fit the scratch arena");
    schedule_retry(p, 1000);
    return;
  }

  char url[1024];
  url_join(url, sizeof(url), p->app->cfg.server, "/v1/announce");
  log_info("announce: PUT %s (client_epoch=%ld)", url, p->app->client_epoch);
  if (!curlu_http(p->net, "PUT", url, p->app->cfg.token, "application/json",
                  b.data, b.len, on_announce_response, p)) {
    p->announcing = 0;
    log_warn("announce: cannot start the request");
    schedule_retry(p, 1000);
  }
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
  arena_reset(&p->scratch);
  char *text = arena_alloc(&p->scratch, len + 1);
  if (!text) {
    log_warn("ws: frame does not fit the scratch arena");
    return;
  }
  memcpy(text, data, len);
  text[len] = '\0';
  const char *perr = NULL;
  jval_t *frame = json_parse(&p->scratch, text, &perr);
  if (!frame || frame->type != J_OBJ) {
    log_warn("ws: bad frame: %s", perr ? perr : "not an object");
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
  if (!p->ws) {
    log_warn("ws: cannot open %s: %s", url, err);
    schedule_retry(p, 200);
  }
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

/* ── slots: command execution on arenas ──────────────────────────────── */

static void on_slot_pipe(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf);
static void on_slot_exit(uv_process_t *proc, long exit_status, int term_signal);
static void on_slot_timeout(uv_timer_t *timer);
static void on_slot_handle_closed(uv_handle_t *h);

static void slot_output_append(jbuf_t *b, size_t *total, const char *data, size_t n) {
  *total += n;
  if (b->oom) return;
  if (!b->data) return;
  /* the stored text stops at MAX_OUTPUT: room for the marker is reserved */
  size_t room = b->len >= (size_t)MAX_OUTPUT ? 0 : (size_t)MAX_OUTPUT - b->len;
  if (n > room) n = room;
  if (n) {
    memcpy(b->data + b->len, data, n);
    b->len += n;
    b->data[b->len] = '\0';
  }
}

static void slot_append_clip_marker(jbuf_t *b, size_t total) {
  if (b->oom || !b->data) return;
  if (total <= b->len) return;
  char marker[128];
  snprintf(marker, sizeof(marker), "\n… truncated: showing %zu of %zu bytes", b->len, total);
  size_t mlen = strlen(marker);
  size_t room = b->cap > b->len + 1 ? b->cap - b->len - 1 : 0;
  if (mlen > room) mlen = room;
  memcpy(b->data + b->len, marker, mlen);
  b->len += mlen;
  b->data[b->len] = '\0';
}

static void on_slot_alloc(uv_handle_t *h, size_t suggested, uv_buf_t *buf) {
  (void)suggested;
  slot_t *s = h->data;
  /* the read buffer comes from the slot arena: one block per read */
  buf->base = arena_alloc(&s->arena, 4096);
  buf->len = buf->base ? 4096 : 0;
}

static void slot_close_handles(slot_t *s) {
  if (s->state == SLOT_CLOSING) return;
  s->state = SLOT_CLOSING;
  if (s->timer_open) {
    s->timer_open = 0;
    uv_timer_stop(&s->timer);
    uv_close((uv_handle_t *)&s->timer, on_slot_handle_closed);
  }
  if (s->out_open) {
    s->out_open = 0;
    uv_close((uv_handle_t *)&s->out_pipe, on_slot_handle_closed);
  }
  if (s->err_open) {
    s->err_open = 0;
    uv_close((uv_handle_t *)&s->err_pipe, on_slot_handle_closed);
  }
  if (s->proc_open) {
    s->proc_open = 0;
    uv_close((uv_handle_t *)&s->proc, on_slot_handle_closed);
  }
  if (s->open_handles == 0) slot_finalize_free(s);
}

static void maybe_drain_done(proto_t *p);

static void flush_check(proto_t *p) {
  if (p->stopped) return;
  for (int i = 0; i < p->slot_count; i++) {
    slot_t *s = &p->slots[i];
    if (!s->flush_wait) continue;
    if (p->app->commands_running > 1) continue;
    s->flush_wait = 0;
    slot_answer_static(s, "{\"ok\":true,\"results\":[{\"type\":\"text\",\"text\":\"{\\\"flushed\\\":true}\"}]}");
  }
}

static void slot_finalize_free(slot_t *s) {
  if (s->state != SLOT_CLOSING) return;
  proto_t *p = s->p;
  if (s->counted) {
    p->app->commands_running--;
    s->counted = 0;
  }
  arena_reset(&s->arena);
  s->state = SLOT_FREE;
  s->result_body = NULL;
  flush_check(p);
  if (!p->stopped) {
    maybe_drain_done(p);
    start_fetch_if_idle(p);
  }
}

static void on_slot_handle_closed(uv_handle_t *h) {
  slot_t *s = h->data;
  if (s->open_handles > 0) s->open_handles--;
  if (s->open_handles == 0 && s->state == SLOT_CLOSING) slot_finalize_free(s);
}

static void slot_build_result(slot_t *s) {
  jbuf_t b;
  jb_init_arena(&b, &s->arena, 2048);
  if (b.oom) {
    s->result_body = OOM_RESULT;
    return;
  }
  if (s->is_approve) {
    const char *outcome = "deny";
    if (s->spawn_failed) outcome = "failed";
    else if (s->cancelled) outcome = "cancelled";
    else if (s->timed_out) outcome = "timeout";
    else if (s->exit_status == 0 && !s->term_signal) outcome = "allow";
    int approved = strcmp(outcome, "allow") == 0;
    long seconds = (long)(time(NULL) - s->started);
    if (seconds < 0) seconds = 0;
    jb_puts(&b, "{\"ok\":true,\"code\":");
    jb_json_str(&b, approved ? "approved" : outcome);
    jb_puts(&b, ",\"message\":");
    jb_json_str(&b, approved ? "ok" : outcome);
    jb_puts(&b, ",\"results\":[{\"type\":\"text\",\"text\":");
    jbuf_t text;
    jb_init_arena(&text, &s->arena, 128);
    jb_printf(&text, "{\"approved\":%s,\"outcome\":\"%s\",\"seconds\":%ld}",
              approved ? "true" : "false", outcome, seconds);
    jb_json_str(&b, text.data ? text.data : "{}");
    jb_puts(&b, "}]}");
  } else if (s->spawn_failed) {
    jb_puts(&b, "{\"ok\":false,\"code\":\"internal\",\"message\":\"cannot spawn the shell\"}");
  } else if (s->cancelled) {
    jb_puts(&b, "{\"ok\":false,\"code\":\"cancelled\",\"message\":\"the call was cancelled\"}");
  } else if (s->timed_out) {
    jb_printf(&b, "{\"ok\":false,\"code\":\"timeout\",\"message\":\"the command did not finish within %ds and was killed\"}",
              s->timeout_s);
  } else {
    jb_puts(&b, "{\"ok\":true,\"results\":[");
    int first = 1;
    slot_append_clip_marker(&s->out, s->out_total);
    slot_append_clip_marker(&s->errout, s->err_total);
    if (s->out_total > 0) {
      jb_puts(&b, "{\"type\":\"text\",\"text\":");
      jb_json_str(&b, s->out.data ? s->out.data : "");
      jb_puts(&b, "}");
      first = 0;
    }
    if (s->err_total > 0) {
      size_t n = strlen(s->errout.data ? s->errout.data : "");
      char *marked = arena_alloc(&s->arena, n + 10);
      if (marked) {
        memcpy(marked, "[stderr] ", 9);
        memcpy(marked + 9, s->errout.data ? s->errout.data : "", n + 1);
      }
      if (!first) jb_puts(&b, ",");
      jb_puts(&b, "{\"type\":\"text\",\"text\":");
      jb_json_str(&b, marked ? marked : "");
      jb_puts(&b, "}");
      first = 0;
    }
    char cwd[1024];
    if (s->has_cwd) snprintf(cwd, sizeof(cwd), "%s", s->cwd);
    else if (!getcwd(cwd, sizeof(cwd))) cwd[0] = '\0';
    if (!first) jb_puts(&b, ",");
    jb_puts(&b, "{\"type\":\"text\",\"text\":");
    jbuf_t report;
    jb_init_arena(&report, &s->arena, 256);
    if (s->term_signal) jb_printf(&report, "{\"code\":null,\"signal\":%d", s->term_signal);
    else jb_printf(&report, "{\"code\":%d,\"signal\":null", s->exit_status);
    jb_puts(&report, ",\"cwd\":");
    jb_json_str(&report, cwd);
    jb_puts(&report, "}");
    jb_json_str(&b, report.data ? report.data : "{}");
    jb_puts(&b, "}]}");
  }
  if (b.oom) s->result_body = OOM_RESULT;
  else s->result_body = b.data;
}

static void slot_report(slot_t *s) {
  proto_t *p = s->p;
  if (p->stopped) {
    slot_close_handles(s); /* exiting: nothing is reported any more */
    return;
  }
  if (!s->result_body) slot_build_result(s);
  char url[1024];
  char path[128];
  snprintf(path, sizeof(path), "/v1/commands/%ld/result", s->seq);
  url_join(url, sizeof(url), p->app->cfg.server, path);
  s->state = SLOT_REPORTING;
  log_debug("command seq=%ld done: code=%d signal=%d timed_out=%d", s->seq, s->exit_status,
            s->term_signal, s->timed_out);
  if (!curlu_http(p->net, "POST", url, p->app->cfg.token, "application/json",
                  s->result_body, strlen(s->result_body), result_done, s)) {
    log_warn("result seq=%ld: cannot start the request", s->seq);
    slot_close_handles(s);
  }
}

static void slot_try_finish(slot_t *s) {
  if (s->done) return;
  if (!s->proc_exited || !s->out_closed || !s->err_closed) return;
  s->done = 1;
  if (s->timer_open) {
    uv_timer_stop(&s->timer);
    s->timer_started = 0;
  }
  slot_report(s);
}

static void result_done(curlu_req_t *req, long status, const char *body, size_t len,
                        const char *error, void *ud) {
  slot_t *s = ud;
  proto_t *p = s->p;
  (void)req;
  (void)body;
  (void)len;
  if (error) log_warn("result seq=%ld: %s", s->seq, error);
  else if (status != 200) log_warn("result seq=%ld: HTTP %ld", s->seq, status);
  else log_debug("result seq=%ld: delivered", s->seq);
  if (p->stopped) return;
  send_state(p);
  slot_close_handles(s);
}

static void on_slot_pipe(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
  slot_t *s = stream->data;
  if (nread > 0) {
    if (stream == (uv_stream_t *)&s->out_pipe) slot_output_append(&s->out, &s->out_total, buf->base, (size_t)nread);
    else slot_output_append(&s->errout, &s->err_total, buf->base, (size_t)nread);
    return;
  }
  if (nread < 0) {
    log_debug("slot seq=%ld pipe %s eof", s->seq, stream == (uv_stream_t *)&s->out_pipe ? "out" : "err");
    uv_read_stop(stream);
    if (stream == (uv_stream_t *)&s->out_pipe) {
      s->out_closed = 1;
      if (s->out_open) {
        s->out_open = 0;
        uv_close((uv_handle_t *)&s->out_pipe, on_slot_handle_closed);
      }
    } else {
      s->err_closed = 1;
      if (s->err_open) {
        s->err_open = 0;
        uv_close((uv_handle_t *)&s->err_pipe, on_slot_handle_closed);
      }
    }
    slot_try_finish(s);
  }
}

static void on_slot_exit(uv_process_t *proc, long exit_status, int term_signal) {
  slot_t *s = proc->data;
  log_debug("slot seq=%ld exit status=%ld signal=%d", s->seq, exit_status, term_signal);
  s->proc_exited = 1;
  s->exit_status = (int)exit_status;
  s->term_signal = term_signal;
  if (s->proc_open) {
    s->proc_open = 0;
    uv_close((uv_handle_t *)proc, on_slot_handle_closed);
  }
  slot_try_finish(s);
}

static void on_stdin_written(uv_write_t *req, int status) {
  (void)status;
  slot_t *s = req->data;
  if (s->in_open) {
    s->in_open = 0;
    uv_close((uv_handle_t *)&s->in_pipe, on_slot_handle_closed);
  }
}

/* The child starts in its own process group (UV_PROCESS_DETACHED → setsid on
   Unix): killing the group takes its grandchildren too, otherwise a grandchild
   keeps the pipes open and the command never finishes. */
static void slot_kill(slot_t *s, int sig) {
  if (!s->proc_open || s->proc.pid <= 0) return;
#ifndef _WIN32
  kill((pid_t)(-s->proc.pid), sig);
#else
  uv_process_kill(&s->proc, sig);
#endif
}

static void on_slot_timeout(uv_timer_t *timer) {
  slot_t *s = timer->data;
  if (s->proc_exited) return;
  s->timed_out = 1;
  log_warn("command seq=%ld: timeout after %ds — killing", s->seq, s->timeout_s);
  slot_kill(s, SIGKILL);
}

static void on_stdin_written(uv_write_t *req, int status);

#ifndef _WIN32
/**
 * The child inherits the environment, but if none of its locale variables asks
 * for UTF-8 the shell tools would turn Cyrillic into '?' — so a UTF-8 locale is
 * added when there is none. The array lives in the slot arena, as everything
 * else about this command.
 */
static char **slot_env_build(slot_t *s, const char *const *extra, int extra_count) {
  char **env = NULL;
  int utf8 = 0;
  int count = 0;
  for (char **e = environ; *e; e++) {
    count++;
    if (!utf8 && (strncmp(*e, "LC_ALL=", 7) == 0 || strncmp(*e, "LC_CTYPE=", 9) == 0 || strncmp(*e, "LANG=", 5) == 0)) {
      const char *v = strchr(*e, '=');
      if (v) {
        for (const char *q = v + 1; *q; q++) {
          if ((q[0] == 'U' || q[0] == 'u') && (q[1] == 'T' || q[1] == 't') && (q[2] == 'F' || q[2] == 'f')) {
            utf8 = 1;
            break;
          }
        }
      }
    }
  }
  env = arena_alloc(&s->arena, sizeof(char *) * (size_t)(count + extra_count + 3));
  if (!env) return NULL;
  int i = 0;
  for (char **e = environ; *e; e++) env[i++] = *e;
  for (int k = 0; k < extra_count; k++) env[i++] = (char *)extra[k];
  if (!utf8) {
    const char *c = arena_strdup(&s->arena, "LC_ALL=C.UTF-8");
    if (c) env[i++] = (char *)c;
  }
  env[i] = NULL;
  return env;
}
#endif

static void slot_spawn(slot_t *s, char **argv, char **env, const char *cwd,
                       const char *stdin_data, size_t stdin_len) {
  proto_t *p = s->p;
  uv_loop_t *loop = p->loop;
  if (stdin_data && stdin_len > 0) {
    s->stdin_data = arena_strdup(&s->arena, stdin_data);
    s->stdin_len = stdin_len;
  }

  uv_process_options_t opts;
  memset(&opts, 0, sizeof(opts));
  opts.file = argv[0];
  opts.args = argv;
  opts.exit_cb = on_slot_exit;
  opts.flags = UV_PROCESS_DETACHED;
  if (cwd && *cwd) opts.cwd = cwd;
  opts.env = env;

  uv_stdio_container_t stdio[3];
  memset(stdio, 0, sizeof(stdio));
  stdio[0].flags = UV_IGNORE;
  if (s->stdin_data) {
    stdio[0].flags = UV_CREATE_PIPE | UV_READABLE_PIPE;
    stdio[0].data.stream = (uv_stream_t *)&s->in_pipe;
  }
  stdio[1].flags = UV_IGNORE; /* stdout is not needed: only the exit code counts */
  if (!s->is_approve) {
    stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[1].data.stream = (uv_stream_t *)&s->out_pipe;
  }
  stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[2].data.stream = (uv_stream_t *)&s->err_pipe;
  opts.stdio = stdio;
  opts.stdio_count = 3;

  uv_timer_init(loop, &s->timer);
  s->timer.data = s;
  s->timer_open = 1;
  s->open_handles++;
  if (!s->is_approve) {
    uv_pipe_init(loop, &s->out_pipe, 0);
    s->out_pipe.data = s;
    s->out_open = 1;
    s->open_handles++;
  }
  uv_pipe_init(loop, &s->err_pipe, 0);
  s->err_pipe.data = s;
  s->err_open = 1;
  s->open_handles++;
  if (s->stdin_data) {
    uv_pipe_init(loop, &s->in_pipe, 0);
    s->in_pipe.data = s;
    s->in_open = 1;
    s->open_handles++;
  }

  int rc = uv_spawn(loop, &s->proc, &opts);
  if (rc != 0) {
    log_warn("command seq=%ld: cannot spawn: %s", s->seq, uv_strerror(rc));
    s->spawn_failed = 1;
    s->proc_exited = 1;
    s->out_closed = 1;
    s->err_closed = 1;
    slot_try_finish(s);
    return;
  }
  s->proc.data = s;
  s->proc_open = 1;
  s->open_handles++;
  if (s->is_approve) s->out_closed = 1; /* no stdout pipe for the approver */
  if (s->stdin_data && s->stdin_len > 0) {
    uv_write_t *w = arena_alloc(&s->arena, sizeof(*w));
    if (w) {
      memset(w, 0, sizeof(*w));
      w->data = s;
      uv_buf_t b = uv_buf_init(s->stdin_data, (unsigned int)s->stdin_len);
      uv_write(w, (uv_stream_t *)&s->in_pipe, &b, 1, on_stdin_written);
    } else if (s->in_open) {
      s->in_open = 0;
      uv_close((uv_handle_t *)&s->in_pipe, on_slot_handle_closed);
    }
  } else if (s->stdin_data && s->in_open) {
    s->in_open = 0;
    uv_close((uv_handle_t *)&s->in_pipe, on_slot_handle_closed);
  }
  if (!s->is_approve) uv_read_start((uv_stream_t *)&s->out_pipe, on_slot_alloc, on_slot_pipe);
  uv_read_start((uv_stream_t *)&s->err_pipe, on_slot_alloc, on_slot_pipe);
  uv_timer_start(&s->timer, on_slot_timeout, (uint64_t)s->timeout_s * 1000, 0);
  s->timer_started = 1;
}

static void slot_start_exec(slot_t *s, const char *command, const char *cwd, int timeout_s) {
  s->command = arena_strdup(&s->arena, command);
  if (cwd && *cwd) {
    s->cwd = arena_strdup(&s->arena, cwd);
    s->has_cwd = 1;
  }
  s->timeout_s = timeout_s > 0 ? timeout_s : 60;
  if (!s->command) {
    s->spawn_failed = 1;
    s->proc_exited = 1;
    s->out_closed = 1;
    s->err_closed = 1;
    slot_try_finish(s);
    return;
  }
  char *argv[4];
  argv[0] = "/bin/sh";
  argv[1] = "-c";
  argv[2] = s->command;
  argv[3] = NULL;
  char **env = slot_env_build(s, NULL, 0);
  slot_spawn(s, argv, env, s->has_cwd ? s->cwd : NULL, s->stdin_data, s->stdin_len);
}

/* ── #INTERNAL.APPROVE: ask the human on this machine ────────────────── */

/* Split a command template into arguments, respecting quotes (no shell). */
static int split_args(slot_t *s, const char *tmpl, const char *prompt, int has_placeholder,
                      char ***out_argv) {
  int cap = 16;
  int count = 0;
  char **argv = arena_alloc(&s->arena, sizeof(char *) * (size_t)cap);
  if (!argv) return 0;
  jbuf_t cur;
  jb_init_arena(&cur, &s->arena, 256);
  int have = 0;
  char quote = 0;
  for (const char *p = tmpl;; p++) {
    char ch = *p;
    if (ch == '\0') break;
    if (quote) {
      if (ch == quote) quote = 0;
      else { jb_putc(&cur, ch); have = 1; }
      continue;
    }
    if (ch == '"' || ch == '\'') { quote = ch; have = 1; continue; }
    if (ch == ' ' || ch == '\t' || ch == '\n') {
      if (have) {
        if (count + 1 >= cap) {
          char **next = arena_alloc(&s->arena, sizeof(char *) * (size_t)(cap * 2));
          if (!next) return 0;
          memcpy(next, argv, sizeof(char *) * (size_t)count);
          argv = next;
          cap *= 2;
        }
        argv[count++] = cur.data ? cur.data : arena_strdup(&s->arena, "");
        jb_init_arena(&cur, &s->arena, 256);
        have = 0;
      }
      continue;
    }
    jb_putc(&cur, ch);
    have = 1;
  }
  if (have) {
    if (count + 1 >= cap) {
      char **next = arena_alloc(&s->arena, sizeof(char *) * (size_t)(cap * 2));
      if (!next) return 0;
      memcpy(next, argv, sizeof(char *) * (size_t)count);
      argv = next;
      cap *= 2;
    }
    argv[count++] = cur.data ? cur.data : arena_strdup(&s->arena, "");
  }
  if (!count) return 0;
  if (has_placeholder) {
    for (int i = 0; i < count; i++) {
      const char *arg = argv[i];
      if (!strstr(arg, "%s")) continue;
      jbuf_t repl;
      jb_init_arena(&repl, &s->arena, strlen(arg) + strlen(prompt) + 16);
      for (const char *q = arg; *q;) {
        if (q[0] == '%' && q[1] == 's') {
          jb_puts(&repl, prompt);
          q += 2;
        } else {
          jb_putc(&repl, *q++);
        }
      }
      argv[i] = repl.data ? repl.data : (char *)arg;
    }
  }
  argv[count] = NULL;
  *out_argv = argv;
  return count;
}

static void slot_start_approve(slot_t *s, const jval_t *cmd) {
  proto_t *p = s->p;
  s->is_approve = 1;
  if (!p->app->cfg.approval_enabled || !p->app->cfg.approval_command[0]) {
    slot_answer_static(s, "{\"ok\":false,\"code\":\"no_local_approver\",\"message\":\"no local approver configured: ask.local.enabled and ask.local.tool.command are needed\"}");
    return;
  }
  const jval_t *args = json_obj_get(cmd, "args");
  const char *prompt = json_str(json_obj_get(args, "text"), "");
  const char *mode = json_str(json_obj_get(args, "mode"), "");
  const char *session = json_str(json_obj_get(cmd, "session"), "");
  const jval_t *question = json_obj_get(cmd, "question");
  const char *root_call = json_str(json_obj_get(question, "rootCallId"), "");
  const char *call_id = json_str(json_obj_get(question, "callId"), "");
  const jval_t *afor = json_obj_get(args, "for");
  const jval_t *fnode = json_obj_get(afor, "node");
  const char *fname = json_str(json_obj_get(afor, "name"), "");
  char idbuf[64] = "";
  const jval_t *idv = json_obj_get(args, "id");
  if (idv && idv->type == J_NUM) snprintf(idbuf, sizeof(idbuf), "%g", idv->num);
  else if (idv && idv->type == J_STR) snprintf(idbuf, sizeof(idbuf), "%s", idv->str);
  char forbuf[64] = "";
  if (fnode && fnode->type == J_NUM) snprintf(forbuf, sizeof(forbuf), "%ld", (long)fnode->num);
  else if (fnode && fnode->type == J_STR) snprintf(forbuf, sizeof(forbuf), "%s", fnode->str);
  const char *about = "self";
  if (forbuf[0] && p->app->node_id && (long)(fnode && fnode->type == J_NUM ? fnode->num : 0) != p->app->node_id) about = "other";
  if (fnode && fnode->type == J_NUM) {
    if (p->app->node_id && (long)fnode->num != p->app->node_id) about = "other";
  }

  char timeout_buf[32] = "";
  const jval_t *tv = json_obj_get(cmd, "timeout");
  if (tv && tv->type == J_NUM && (long)tv->num > 0) snprintf(timeout_buf, sizeof(timeout_buf), "%ld", (long)tv->num);

  /* the structured payload the tool gets on stdin (when the template has %s) */
  jbuf_t payload;
  jb_init_arena(&payload, &s->arena, 1024);
  jb_puts(&payload, "{\"id\":");
  jb_json_str(&payload, idbuf);
  jb_puts(&payload, ",\"mode\":");
  jb_json_str(&payload, mode);
  jb_puts(&payload, ",\"text\":");
  jb_json_str(&payload, prompt);
  jb_puts(&payload, ",\"session\":");
  if (session[0]) jb_json_str(&payload, session); else jb_puts(&payload, "null");
  jb_puts(&payload, ",\"question\":");
  if (question && question->type == J_OBJ) {
    jb_puts(&payload, "{\"rootCallId\":");
    jb_json_str(&payload, root_call);
    jb_puts(&payload, ",\"callId\":");
    jb_json_str(&payload, call_id);
    jb_puts(&payload, "}");
  } else {
    jb_puts(&payload, "null");
  }
  jb_puts(&payload, ",\"for\":");
  if (afor && afor->type == J_OBJ) {
    jb_puts(&payload, "{\"node\":");
    if (fnode && fnode->type == J_NUM) jb_printf(&payload, "%ld", (long)fnode->num);
    else jb_puts(&payload, "null");
    jb_puts(&payload, ",\"name\":");
    jb_json_str(&payload, fname);
    jb_puts(&payload, "}");
  } else {
    jb_puts(&payload, "null");
  }
  jb_puts(&payload, ",\"about\":");
  jb_json_str(&payload, about);
  jb_puts(&payload, "}");
  if (payload.oom) {
    slot_answer_static(s, OOM_RESULT);
    return;
  }

  /* environment for the tool: identifiers through which it can remember a
     standing answer ("until the end of the session/question") */
  const char *const env_keys[] = {
    "DSHNC_APPROVAL_ID", "DSHNC_APPROVAL_MODE", "DSHNC_SESSION", "DSHNC_QUESTION",
    "DSHNC_CALL", "DSHNC_APPROVAL_FOR", "DSHNC_APPROVAL_FOR_NAME", "DSHNC_APPROVAL_ABOUT"
  };
  const char *vals[8];
  (void)env_keys;
  vals[0] = idbuf;
  vals[1] = mode;
  vals[2] = session;
  vals[3] = root_call;
  vals[4] = call_id;
  vals[5] = forbuf;
  vals[6] = fname;
  vals[7] = about;
  const char *names[8] = {
    "DSHNC_APPROVAL_ID=", "DSHNC_APPROVAL_MODE=", "DSHNC_SESSION=", "DSHNC_QUESTION=",
    "DSHNC_CALL=", "DSHNC_APPROVAL_FOR=", "DSHNC_APPROVAL_FOR_NAME=", "DSHNC_APPROVAL_ABOUT="
  };
  const char *extra[8];
  char *extra_buf[8];
  for (int i = 0; i < 8; i++) {
    size_t n = strlen(names[i]) + strlen(vals[i]) + 1;
    char *e = arena_alloc(&s->arena, n);
    if (e) snprintf(e, n, "%s%s", names[i], vals[i]);
    extra_buf[i] = e;
    extra[i] = e;
  }
  char **env = slot_env_build(s, extra, 8);

  const char *tmpl = p->app->cfg.approval_command;
  int has_placeholder = strstr(tmpl, "%s") != NULL;
  char **argv = NULL;
  if (!split_args(s, tmpl, prompt, has_placeholder, &argv)) {
    slot_answer_static(s, "{\"ok\":true,\"code\":\"failed\",\"message\":\"failed\",\"results\":[{\"type\":\"text\",\"text\":\"{\\\"approved\\\":false,\\\"outcome\\\":\\\"failed\\\"}\"}]}");
    return;
  }
  int timeout_s = p->app->cfg.approval_ttl_seconds > 0 ? p->app->cfg.approval_ttl_seconds : 86400;
  if (tv && tv->type == J_NUM && (long)tv->num > 0) timeout_s = (int)tv->num;
  s->timeout_s = timeout_s;
  log_info("command seq=%ld: approve (timeout=%ds)", s->seq, timeout_s);
  /* %s in the template: the text goes into the argument, JSON to stdin;
     no %s: the text itself goes to stdin */
  if (has_placeholder) slot_spawn(s, argv, env, NULL, payload.data ? payload.data : "{}", payload.len);
  else slot_spawn(s, argv, env, NULL, prompt, strlen(prompt));
}

/* A quick answer (control commands, refusals): the body is static memory,
   so no arena is needed and no process starts. */
static void slot_answer_static(slot_t *s, const char *body) {
  s->result_body = body;
  s->proc_exited = 1;
  s->out_closed = 1;
  s->err_closed = 1;
  s->done = 1;
  s->state = SLOT_REPORTING;
  slot_report(s);
}

static void slot_start_command(slot_t *s, const jval_t *cmd) {
  proto_t *p = s->p;
  arena_reset(&s->arena);
  s->seq = 0;
  s->command = NULL;
  s->cwd = NULL;
  s->has_cwd = 0;
  s->timeout_s = 0;
  s->proc_open = 0;
  s->out_open = 0;
  s->err_open = 0;
  s->timer_open = 0;
  s->timer_started = 0;
  s->proc_exited = 0;
  s->out_closed = 0;
  s->err_closed = 0;
  s->exit_status = 0;
  s->term_signal = 0;
  s->timed_out = 0;
  s->spawn_failed = 0;
  s->done = 0;
  s->open_handles = 0;
  s->result_body = NULL;
  s->counted = 0;
  s->stdin_data = NULL;
  s->stdin_len = 0;
  s->out_total = 0;
  s->err_total = 0;
  s->cancelled = 0;
  s->is_approve = 0;
  s->flush_wait = 0;
  s->in_open = 0;
  s->started = time(NULL);
  s->state = SLOT_RUNNING;
  const jval_t *seq_v = json_obj_get(cmd, "seq");
  s->seq = (seq_v && seq_v->type == J_NUM) ? (long)seq_v->num : 0;
  p->app->commands_running++;
  s->counted = 1;

  jb_init_arena(&s->out, &s->arena, MAX_OUTPUT + 256);
  if (s->out.oom) {
    /* even the output buffer did not fit: answer from static memory */
    slot_answer_static(s, OOM_RESULT);
    return;
  }
  jb_init_arena(&s->errout, &s->arena, MAX_OUTPUT + 256);
  if (s->errout.oom) {
    slot_answer_static(s, OOM_RESULT);
    return;
  }

  const char *method = json_str(json_obj_get(cmd, "method"), "");
  if (strcmp(method, "#INTERNAL.FLUSH") == 0) {
    /* a barrier: it takes a slot itself and waits for everybody except itself */
    if (p->app->commands_running <= 1) {
      slot_answer_static(s, "{\"ok\":true,\"results\":[{\"type\":\"text\",\"text\":\"{\\\"flushed\\\":true}\"}]}");
    } else {
      s->flush_wait = 1;
    }
    return;
  }
  if (strcmp(method, "#INTERNAL.CANCEL") == 0) {
    const jval_t *tv = json_obj_get(json_obj_get(cmd, "args"), "seq");
    long target = (tv && tv->type == J_NUM) ? (long)tv->num : 0;
    int killed = 0;
    for (int i = 0; i < p->slot_count; i++) {
      slot_t *o = &p->slots[i];
      if (o == s || o->state != SLOT_RUNNING || o->seq != target || o->proc_exited) continue;
      o->cancelled = 1;
      slot_kill(o, SIGKILL);
      killed = 1;
      break;
    }
    if (killed) {
      slot_answer_static(s, "{\"ok\":true,\"results\":[{\"type\":\"text\",\"text\":\"{\\\"cancelled\\\":true}\"}]}");
    } else {
      slot_answer_static(s, "{\"ok\":true,\"results\":[{\"type\":\"text\",\"text\":\"{\\\"cancelled\\\":false,\\\"reason\\\":\\\"no_such_process\\\"}\"}]}");
    }
    return;
  }
  if (strcmp(method, "#INTERNAL.APPROVE") == 0) {
    slot_start_approve(s, cmd);
    return;
  }
  if (strncmp(method, "#INTERNAL.", 10) == 0) {
    slot_answer_static(s, "{\"ok\":false,\"code\":\"unknown_method\",\"message\":\"control command not supported\"}");
    return;
  }
  if (strcmp(method, "exec") != 0) {
    slot_answer_static(s, "{\"ok\":false,\"code\":\"unknown_method\",\"message\":\"only exec is implemented\"}");
    return;
  }
  const jval_t *args = json_obj_get(cmd, "args");
  const char *command = json_str(json_obj_get(args, "command"), NULL);
  if (!command || !*command) {
    slot_answer_static(s, "{\"ok\":false,\"code\":\"bad_args\",\"message\":\"command is required\"}");
    return;
  }
  const jval_t *sb = json_obj_get(cmd, "sandbox");
  const char *mode = json_str(json_obj_get(sb, "mode"), "full");
  if (mode && strcmp(mode, "full") != 0) {
    slot_answer_static(s, "{\"ok\":false,\"code\":\"sandbox_unavailable\",\"message\":\"c-dshnc has no sandbox: only mode full is supported\"}");
    return;
  }
  const char *cwd = json_str(json_obj_get(args, "cwd"), NULL);
  if (!cwd) cwd = p->app->cfg.workdir[0] ? p->app->cfg.workdir : NULL;
  int timeout_s = 0;
  const jval_t *tv = json_obj_get(args, "timeout");
  if (!tv) tv = json_obj_get(cmd, "timeout");
  if (tv && tv->type == J_NUM) timeout_s = (int)tv->num;
  const char *stdin_data = json_str(json_obj_get(args, "stdin"), NULL);
  if (stdin_data) {
    s->stdin_len = strlen(stdin_data);
    s->stdin_data = arena_strdup(&s->arena, stdin_data);
  }
  log_info("command seq=%ld: exec (timeout=%ds)", s->seq, timeout_s > 0 ? timeout_s : 60);
  slot_start_exec(s, command, cwd, timeout_s);
}

static int count_free_slots(proto_t *p) {
  int free_count = 0;
  for (int i = 0; i < p->slot_count; i++) {
    if (p->slots[i].state == SLOT_FREE) free_count++;
  }
  return free_count;
}

static slot_t *take_free_slot(proto_t *p) {
  for (int i = 0; i < p->slot_count; i++) {
    if (p->slots[i].state == SLOT_FREE) {
      p->slots[i].state = SLOT_RUNNING;
      return &p->slots[i];
    }
  }
  return NULL;
}

/* ── commands fetch ──────────────────────────────────────────────────── */

static void on_fetch_response(curlu_req_t *req, long status, const char *body, size_t len,
                              const char *error, void *ud) {
  proto_t *p = ud;
  (void)req;
  p->fetching = 0;
  if (p->stopped) return;
  if (error) {
    log_warn("commands: %s", error);
    p->backoff_ms = p->backoff_ms ? (p->backoff_ms * 2 > 30000 ? 30000 : p->backoff_ms * 2) : 1000;
    schedule_retry(p, p->backoff_ms);
    return;
  }
  arena_reset(&p->scratch);
  char *text = arena_alloc(&p->scratch, len + 1);
  if (!text) {
    log_warn("commands: response does not fit the scratch arena");
    schedule_retry(p, 1000);
    return;
  }
  memcpy(text, body, len);
  text[len] = '\0';
  const char *perr = NULL;
  jval_t *root = json_parse(&p->scratch, text, &perr);

  if (status == 409) {
    const char *code = NULL;
    if (root) {
      const jval_t *c = json_obj_get(root, "code");
      if (c && c->type == J_STR) code = c->str;
    }
    log_warn("commands: 409 %s", code ? code : "");
    char codebuf[64];
    snprintf(codebuf, sizeof(codebuf), "%s", code ? code : "409");
    reset_generation(p, codebuf);
    return;
  }
  if (status == 401) {
    log_error("commands: token rejected (401)");
    schedule_retry(p, 30000);
    return;
  }
  if (status != 200 || !root) {
    log_warn("commands: HTTP %ld %s", status, perr ? perr : "");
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
      reset_generation(p, "epoch-mismatch");
      return;
    }
  }
  adopt_commandno(p, json_obj_get(root, "max_commandno"));

  const jval_t *commands = json_obj_get(root, "commands");
  int started = 0;
  if (commands && commands->type == J_ARR) {
    for (size_t i = 0; i < commands->count; i++) {
      const jval_t *cmd = commands->items[i];
      if (!cmd || cmd->type != J_OBJ) continue;
      const jval_t *seq = json_obj_get(cmd, "seq");
      if (seq && seq->type == J_NUM && (long)seq->num > p->app->max_commandno) {
        p->app->max_commandno = (long)seq->num;
      }
      slot_t *s = take_free_slot(p);
      if (!s) {
        log_warn("commands: no free slot for seq=%ld — left to the server timeout", seq ? (long)seq->num : 0);
        continue;
      }
      p->ticks_without_commands = 0;
      note_seen(p);
      p->backoff_ms = 0;
      slot_start_command(s, cmd);
      started++;
    }
  }

  if (started > 0) {
    send_state(p);
    start_fetch_if_idle(p);
    maybe_drain_done(p);
    return;
  }
  send_state(p);
  if (p->wake_pending) {
    p->wake_pending = 0;
    start_fetch_if_idle(p);
  }
  maybe_drain_done(p);
}

static void do_fetch(proto_t *p) {
  if (p->stopped || p->fetching || !p->announced) return;
  int free_slots = count_free_slots(p);
  if (free_slots < 1) return;
  if (free_slots > 32) free_slots = 32;
  char url[1024];
  char query[256];
  if (p->app->epoch_known) {
    snprintf(query, sizeof(query), "/v1/commands?limit=%d&epoch=%ld&client_epoch=%ld&max_commandno=%ld",
             free_slots, p->app->epoch, p->app->client_epoch, p->app->max_commandno);
  } else {
    snprintf(query, sizeof(query), "/v1/commands?limit=%d&client_epoch=%ld&max_commandno=%ld",
             free_slots, p->app->client_epoch, p->app->max_commandno);
  }
  url_join(url, sizeof(url), p->app->cfg.server, query);
  p->fetching = 1;
  if (!curlu_http(p->net, "GET", url, p->app->cfg.token, NULL, NULL, 0, on_fetch_response, p)) {
    p->fetching = 0;
    log_warn("commands: cannot start the request");
    schedule_retry(p, 1000);
  }
}

static void start_fetch_if_idle(proto_t *p) {
  if (p->stopped || p->fetching || !p->announced) return;
  if (p->draining) return;
  if (count_free_slots(p) < 1) return;
  p->wake_pending = 0;
  do_fetch(p);
}

/* ── draining on signals ─────────────────────────────────────────────── */

static void on_drain_timeout(uv_timer_t *timer) {
  proto_t *p = timer->data;
  p->drain_timer_open = 0;
  if (p->drain_done) return;
  p->drain_done = 1;
  log_warn("drain timeout: %d command(s) still running, leaving",
           p->app->commands_running);
  if (p->drain_cb) p->drain_cb(p->drain_ud);
}

static void maybe_drain_done(proto_t *p) {
  if (!p->draining || p->drain_done) return;
  if (p->fetching || p->app->commands_running > 0) return;
  p->drain_done = 1;
  if (p->drain_timer_open) {
    uv_timer_stop(&p->drain_timer);
    p->drain_timer_open = 0;
  }
  log_info("drained: no commands left");
  if (p->drain_cb) p->drain_cb(p->drain_ud);
}

void proto_drain(proto_t *p, double timeout_s, proto_drain_cb cb, void *ud) {
  if (!p) return;
  if (!p->draining) {
    p->draining = 1;
    p->drain_done = 0;
    log_info("draining: no new commands%s", timeout_s > 0 ? "" : " (no timeout)");
  }
  /* A later signal may take over an ongoing drain: a restart that turned into
     a stop must not exec the next image. */
  p->drain_cb = cb;
  p->drain_ud = ud;
  if (timeout_s > 0) {
    uv_timer_start(&p->drain_timer, on_drain_timeout, (uint64_t)(timeout_s * 1000.0), 0);
    p->drain_timer_open = 1;
  }
  maybe_drain_done(p);
}

/* ── state file: client_epoch survives a restart ─────────────────────── */

static void state_path(proto_t *p, char *out, size_t sz) {
  snprintf(out, sz, "%s/c-dshnc.state.json", p->app->cfg.home);
}

static void state_load(proto_t *p) {
  char path[1200];
  state_path(p, path, sizeof(path));
  FILE *f = fopen(path, "rb");
  if (!f) return;
  char buf[2048];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  /* the file belongs to one server: a new address starts with a clean state */
  const char *srv = strstr(buf, "\"server\":");
  if (srv) {
    const char *q = strchr(srv + 9, '"');
    if (!q) return;
    char value[600];
    size_t i = 0;
    const char *r = q + 1;
    while (*r && *r != '"' && i < sizeof(value) - 1) value[i++] = *r++;
    value[i] = '\0';
    if (strcmp(value, p->app->cfg.server) != 0) return;
  }
  const char *ce = strstr(buf, "\"clientEpoch\":");
  if (ce) {
    long v = strtol(ce + 14, NULL, 10);
    if (v > 0) p->app->client_epoch = v;
  }
  const char *ep = strstr(buf, "\"epoch\":");
  if (ep) {
    const char *v = ep + 8;
    while (*v == ' ') v++;
    if (strncmp(v, "null", 4) != 0) {
      long e = strtol(v, NULL, 10);
      p->app->epoch_known = 1;
      p->app->epoch = e;
    }
  }
  const char *nd = strstr(buf, "\"nodeId\":");
  if (nd) {
    long v = strtol(nd + 9, NULL, 10);
    if (v > 0) p->app->node_id = v;
  }
  log_debug("state: loaded client_epoch=%ld epoch_known=%d node=%ld", p->app->client_epoch,
            p->app->epoch_known, p->app->node_id);
}

static void state_save(proto_t *p) {
  char path[1200];
  char tmp[1200];
  state_path(p, path, sizeof(path));
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *f = fopen(tmp, "wb");
  if (!f) {
    log_warn("state: cannot write %s", tmp);
    return;
  }
  if (p->app->epoch_known) {
    fprintf(f, "{\"server\":\"%s\",\"clientEpoch\":%ld,\"epoch\":%ld,\"nodeId\":%ld}\n",
            p->app->cfg.server, p->app->client_epoch, p->app->epoch, p->app->node_id);
  } else {
    fprintf(f, "{\"server\":\"%s\",\"clientEpoch\":%ld,\"epoch\":null,\"nodeId\":%ld}\n",
            p->app->cfg.server, p->app->client_epoch, p->app->node_id);
  }
  fclose(f);
  rename(tmp, path);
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
  int slots = app->cfg.max_concurrent > 0 ? app->cfg.max_concurrent : 5;
  int arena_bytes = app->cfg.arena_bytes > 0 ? app->cfg.arena_bytes : 1024 * 1024;
  app->commands_slots = slots;
  if (!arena_init(&p->scratch, SCRATCH_BYTES)) {
    snprintf(err, errsz, "cannot allocate the scratch arena");
    free(p);
    return -1;
  }
  p->slot_count = slots;
  p->slots = calloc((size_t)slots, sizeof(slot_t));
  if (!p->slots) {
    snprintf(err, errsz, "out of memory");
    arena_destroy(&p->scratch);
    free(p);
    return -1;
  }
  for (int i = 0; i < slots; i++) {
    p->slots[i].p = p;
    p->slots[i].state = SLOT_FREE;
    if (!arena_init(&p->slots[i].arena, (size_t)arena_bytes)) {
      snprintf(err, errsz, "cannot allocate the command arena");
      free(p->slots);
      arena_destroy(&p->scratch);
      free(p);
      return -1;
    }
  }
  if (curlu_init(&p->net, loop, slots + 4, RESPONSE_BYTES, err, errsz) != 0) {
    free(p);
    return -1;
  }
  uv_timer_init(loop, &p->retry_timer);
  p->retry_timer.data = p;
  uv_timer_init(loop, &p->ping_timer);
  p->ping_timer.data = p;
  uv_timer_init(loop, &p->pong_timer);
  p->pong_timer.data = p;
  uv_timer_init(loop, &p->drain_timer);
  p->drain_timer.data = p;
  p->last_seen = now_ms(p);
  *out = p;
  state_load(p);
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
  if (p->slots) {
    for (int i = 0; i < p->slot_count; i++) arena_destroy(&p->slots[i].arena);
    free(p->slots);
  }
  arena_destroy(&p->scratch);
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
  uv_timer_stop(&p->drain_timer);
  uv_close((uv_handle_t *)&p->drain_timer, NULL);
  if (p->ws) {
    curlu_ws_t *ws = p->ws;
    p->ws = NULL;
    p->ws_closing = 1;
    curlu_ws_close(ws);
  }
  for (int i = 0; i < p->slot_count; i++) {
    slot_t *s = &p->slots[i];
    /* only a spawned, still-running child has a pid; an unused slot's pid is 0
       and kill(0, ...) would hit the whole process group */
    if (s->proc_open && !s->proc_exited) slot_kill(s, SIGKILL);
    if (s->state == SLOT_RUNNING) slot_close_handles(s);
  }
}

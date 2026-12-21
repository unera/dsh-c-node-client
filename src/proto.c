#include "proto.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <limits.h>
#include <signal.h>
#include <unistd.h>
extern char **environ;
#else
#include <windows.h>
#endif
#include "port.h"

#include "arena.h"
#include "curl_uv.h"
#include "json.h"
#include "log.h"
#include "sha256.h"
#include "backing.h"
#include "http.h"
#include "rpc.h"
#include "connect.h"

#define MAX_OUTPUT (48 * 1024)
#ifndef PLATFORM_NAME
#ifdef _WIN32
#define PLATFORM_NAME "win32"
#elif defined(__APPLE__)
#define PLATFORM_NAME "darwin"
#else
#define PLATFORM_NAME "linux"
#endif
#endif
#define GROW_AFTER_TICKS 5
#define SCRATCH_BYTES (4 * 1024 * 1024)
#define RESPONSE_BYTES (1024 * 1024)

enum { SLOT_FREE = 0, SLOT_RUNNING, SLOT_REPORTING, SLOT_CLOSING };

static const char OOM_RESULT[] =
  "{\"ok\":false,\"code\":\"internal\",\"message\":\"arena exhausted: result does not fit\"}";

typedef struct proto proto_t;

#define MAX_JOBS 8
#define JOB_RING (128 * 1024)

enum { JOB_FREE = 0, JOB_RUNNING, JOB_STOPPING, JOB_COMPLETED, JOB_KILLED, JOB_FAILED };

typedef struct job {
  proto_t *p;
  int used;
  int status;
  char id[40];
  char command[512];
  char sandbox_mode[8];
  long long started_ms;
  long long ended_ms;
  int exit_code;
  int exit_signal;

  uv_process_t proc;
  uv_pipe_t out_pipe;
  uv_pipe_t err_pipe;
  uv_timer_t timer;
  int proc_open, out_open, err_open, timer_open, timer_started;
  int proc_exited, out_closed, err_closed;
  int closing_handles; /* uv_close still in flight for this job's handles */
  char rd_out[4096];
  char rd_err[4096];

  /* one ring for both streams, framed: [4-byte len][1-byte tag][payload] —
     the offsets stay absolute and compare across stdout and stderr */
  char *ring;
  size_t ring_len;
  size_t ring_payload;
  unsigned long long total;
  unsigned long long cursor;
} job_t;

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
  int timeout_ms;
  char sandbox_mode[8];
  time_t started;
  char *stdin_data;
  size_t stdin_len;

  jbuf_t out;
  jbuf_t errout;
  size_t out_total;
  size_t err_total;
  int cancelled;
  int is_approve; /* this slot runs the local approval dialogue */
  int is_transfer; /* 1 — copyFromDevice, 2 — copyToDevice */
  FILE *transfer_file;
  char transfer_target[PATH_MAX];
  char transfer_part[PATH_MAX + 32];
  size_t transfer_size;
  char transfer_mode[16];

  /* pipeFromDevice / pipeToDevice: live streams, chanks in a small ring */
  int is_pipe;      /* 1 — from, 2 — to */
  char *pipe_ring;  /* from the slot arena, 64 KiB */
  size_t pipe_ring_cap;
  size_t pipe_ring_len;
  char pipe_host_path[512];
  unsigned long long pipe_bytes;
  char pipe_stderr[4096];
  size_t pipe_stderr_len;
  int pipe_timed_out;
  int pipe_sandbox_unavailable;
  int pipe_xfer_done;
  long pipe_xfer_status;
  int pipe_xfer_failed;
  int pipe_out_stopped;  /* the child's stdout reading is paused (ring full) */
  int pipe_write_busy;
  size_t pipe_write_len;
  int pipe_stdin_open;
  int pipe_stdin_broken;
  uv_write_t pipe_write_req;
  curlu_req_t *pipe_req;
  int flush_wait; /* a #INTERNAL.FLUSH barrier waiting for the other slots */

  uv_process_t proc;
  uv_pipe_t out_pipe;
  uv_pipe_t err_pipe;
  uv_pipe_t in_pipe;
  uv_pipe_t status_pipe; /* bwrap --json-status-fd 3: structured runner status */
  int in_open;
  int want_status;
  int status_open;
  int status_closed;
  int status_has_exit;
  int status_exit_code;
  int status_has_child;
  char status_buf[4096];
  size_t status_len;
  char rd_out[4096]; /* fixed read buffers: one chunk per stream, no per-read alloc */
  char rd_err[4096];
  char rd_status[4096];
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
  int sandbox_unsupported;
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
  int enrolling;
  int enroll_posted;
  int enroll_attempts;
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

  arena_t scratch; /* parsed answers of the protocol itself */
  arena_t req_arena; /* the announce body: must outlive ws frames and fetches */
  slot_t *slots;
  int slot_count;

  /* session → chosen working directory, kept in <home>/c-dshnc.sessions */
  struct session_entry { char name[128]; char dir[1024]; } sessions[64];
  int session_count;
  /* the ids the server assigned to our APIs: a command names the api by number */
  long api_ids[16];
  char api_names[16][32];
  int api_count;
  time_t started;
  job_t jobs[MAX_JOBS];
  char *job_rings; /* MAX_JOBS × 2 × JOB_RING, allocated once at start */
  int job_rings_backed;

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
static void stale_instance_exit(proto_t *p, const char *where);
static void handle_token_rejected(proto_t *p, const char *where);
static void on_ping_timer(uv_timer_t *timer);
static void result_done(curlu_req_t *req, long status, const char *body, size_t len,
                        const char *error, void *ud);
static void slot_finalize_free(slot_t *s);
static void slot_close_handles(slot_t *s);
static void state_save(proto_t *p);
static void state_load(proto_t *p);
static void slot_answer_static(slot_t *s, const char *body);
static void on_slot_status_alloc(uv_handle_t *h, size_t suggested, uv_buf_t *buf);
static void on_slot_status_data(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf);
static void slot_kill(slot_t *s, int sig);
static int canonical_path(const char *input, char *out, size_t sz);
static int collect_roots(proto_t *p, char roots[][1024], int max, int *count, int allow_root);
static int collect_write_roots(proto_t *p, char roots[][1024], int max, int *count);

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

static void announce_apis_json(jbuf_t *b) {
  const char *ver = "c-dshnc-" CDSHNC_VERSION;
  jb_puts(b, "[");
  /* shell */
  jb_puts(b, "{\"name\":\"shell\",\"version\":\"");
  jb_puts(b, ver);
  jb_puts(b, "\",\"description\":\"run a shell command\",\"methods\":[{"
    "\"method\":\"exec\",\"description\":\"run a command in a shell\","
    "\"args\":{\"type\":\"object\",\"properties\":{"
    "\"command\":{\"type\":\"string\"},\"cwd\":{\"type\":\"string\"},"
    "\"timeout\":{\"type\":\"number\"},\"stdin\":{\"type\":\"string\"}},"
    "\"required\":[\"command\"],\"additionalProperties\":false}},"
    "{\"method\":\"pipeFromDevice\",\"description\":\"run a command and stream its stdout to the host\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"},"
    "\"hostPath\":{\"type\":\"string\"},\"cwd\":{\"type\":\"string\"},"
    "\"timeout\":{\"type\":\"number\"},\"timeoutMs\":{\"type\":\"number\"}},"
    "\"required\":[\"command\",\"hostPath\"],\"additionalProperties\":false}},"
    "{\"method\":\"pipeToDevice\",\"description\":\"run a command and stream the host data into its stdin\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"},"
    "\"hostPath\":{\"type\":\"string\"},\"cwd\":{\"type\":\"string\"},"
    "\"timeout\":{\"type\":\"number\"},\"timeoutMs\":{\"type\":\"number\"}},"
    "\"required\":[\"command\",\"hostPath\"],\"additionalProperties\":false}}]},");
  /* session */
  jb_puts(b, "{\"name\":\"session\",\"version\":\"");
  jb_puts(b, ver);
  jb_puts(b, "\",\"description\":\"session working directory\",\"methods\":["
    "{\"method\":\"chdir\",\"description\":\"switch the session directory\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"method\":\"mkdir\",\"description\":\"create a directory\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
    "\"mode\":{\"type\":\"string\"}},\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"method\":\"cwd\",\"description\":\"current session directory\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"session\":{\"type\":\"string\"}},"
    "\"additionalProperties\":false}},"
    "{\"method\":\"id\",\"description\":\"session id\","
    "\"args\":{\"type\":\"object\",\"properties\":{},\"required\":[],\"additionalProperties\":false}},"
    "{\"method\":\"version\",\"description\":\"client version\","
    "\"args\":{\"type\":\"object\",\"properties\":{},\"required\":[],\"additionalProperties\":false}},"
    "{\"method\":\"ping\",\"description\":\"node liveness\","
    "\"args\":{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}}]},");
  /* files */
  jb_puts(b, "{\"name\":\"files\",\"version\":\"");
  jb_puts(b, ver);
  jb_puts(b, "\",\"description\":\"read and write files inside the allowed roots\",\"methods\":["
    "{\"method\":\"read\",\"description\":\"read a file\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
    "\"offset\":{\"type\":\"number\"},\"limit\":{\"type\":\"number\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"method\":\"write\",\"description\":\"write a file atomically\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
    "\"content\":{\"type\":\"string\"},\"ifVersion\":{\"type\":\"string\"},"
    "\"createDirs\":{\"type\":\"boolean\"}},"
    "\"required\":[\"path\",\"content\"],\"additionalProperties\":false}},"
    "{\"method\":\"edit\",\"description\":\"replace text in a file\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
    "\"old\":{\"type\":\"string\"},\"new\":{\"type\":\"string\"},"
    "\"replaceAll\":{\"type\":\"boolean\"},\"ifVersion\":{\"type\":\"string\"}},"
    "\"required\":[\"path\",\"old\",\"new\"],\"additionalProperties\":false}},"
    "{\"method\":\"list\",\"description\":\"list a directory\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"method\":\"stat\",\"description\":\"file status\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"method\":\"sha256\",\"description\":\"SHA-256 of a file\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"method\":\"mkdir\",\"description\":\"create a directory\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
    "\"name\":{\"type\":\"string\"},\"mode\":{\"type\":\"string\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"method\":\"copyFromDevice\",\"description\":\"upload a file from the node to the host\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
    "\"hostPath\":{\"type\":\"string\"},\"mode\":{\"type\":\"string\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}},"
    "{\"method\":\"copyToDevice\",\"description\":\"download a file from the host to the node\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},"
    "\"hostPath\":{\"type\":\"string\"},\"mode\":{\"type\":\"string\"}},"
    "\"required\":[\"path\"],\"additionalProperties\":false}}]},"
    "{\"name\":\"job\",\"version\":\"");
  jb_puts(b, ver);
  jb_puts(b, "\",\"description\":\"long running processes\",\"methods\":["
    "{\"method\":\"start\",\"description\":\"start a background process\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"},"
    "\"cwd\":{\"type\":\"string\"},\"timeout\":{\"type\":\"number\"}},"
    "\"required\":[\"command\"],\"additionalProperties\":false}},"
    "{\"method\":\"output\",\"description\":\"read output from an offset\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},"
    "\"offset\":{\"type\":\"number\"}},\"required\":[\"id\"],\"additionalProperties\":false}},"
    "{\"method\":\"kill\",\"description\":\"kill a job\","
    "\"args\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},"
    "\"signal\":{\"type\":\"string\",\"enum\":[\"SIGTERM\",\"SIGKILL\"]}},"
    "\"required\":[\"id\"],\"additionalProperties\":false}},"
    "{\"method\":\"list\",\"description\":\"list jobs\","
    "\"args\":{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}}]}]");
}

static void announce_apply_rules_json(jbuf_t *b) {
  jb_puts(b,
    "[{\"api\":\"session\",\"method\":\"chdir\",\"rule\":\"flushAround\"},"
    "{\"api\":\"session\",\"method\":\"ping\",\"rule\":\"timing\","
    "\"rulesOpts\":{\"retNames\":{\"durationMs\":\"durationMs\",\"clockSkewMs\":\"clockSkewMs\"}}}]");
}

/* The server knows a higher client_epoch than we do (another instance, or a store we
   lost). The 409 body carries it, so we adopt the number and let the next announce
   send known+1 instead of giving up. Returns 1 when the message carried the value. */
static int adopt_server_client_epoch(proto_t *p, const jval_t *root) {
  const jval_t *ce = root ? json_obj_get(root, "client_epoch") : NULL;
  if (!ce || ce->type != J_NUM || ce->num < 0) return 0;
  long known = (long)ce->num;
  log_info("client_epoch: server knows %ld (ours %ld) — adopting", known, p->app->client_epoch);
  p->app->client_epoch = known;
  state_save(p);
  return 1;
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
    p->api_count = 0;
    const jval_t *apis = json_obj_get(root, "apis");
    if (apis && apis->type == J_ARR) {
      for (size_t i = 0; i < apis->count && p->api_count < 16; i++) {
        const jval_t *item = apis->items[i];
        const jval_t *aid = json_obj_get(item, "id");
        const char *aname = json_str(json_obj_get(item, "name"), NULL);
        if (!aid || aid->type != J_NUM || !aname) continue;
        p->api_ids[p->api_count] = (long)aid->num;
        snprintf(p->api_names[p->api_count], sizeof(p->api_names[0]), "%s", aname);
        p->api_count++;
      }
    }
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
  const char *message = NULL;
  if (root) {
    const jval_t *c = json_obj_get(root, "code");
    if (c && c->type == J_STR) code = c->str;
    const jval_t *m = json_obj_get(root, "message");
    if (m && m->type == J_STR) message = m->str;
  }
  if (status == 409) {
    log_warn("announce: 409 %s%s%s", code ? code : "(no code)", message ? ": " : "", message ? message : "");
    p->announced = 0;
    p->app->announced = 0;
    if (code && strcmp(code, "epoch-mismatch") == 0) {
      p->app->epoch_known = 0;
      p->app->epoch = 0;
      schedule_retry(p, 0);
      return;
    }
    if (code && strcmp(code, "client-epoch-stale") == 0) {
      if (adopt_server_client_epoch(p, root)) {
        schedule_retry(p, 0);
        return;
      }
      stale_instance_exit(p, "announce");
      return;
    }
    p->backoff_ms = p->backoff_ms ? (p->backoff_ms * 2 > 30000 ? 30000 : p->backoff_ms * 2) : 1000;
    schedule_retry(p, p->backoff_ms);
    return;
  }
  if (status == 400) {
    log_error("announce: refused by the server: %s%s%s", code ? code : "(no code)",
              message ? ": " : "", message ? message : "");
  }
  if (status == 401) {
    p->announced = 0;
    p->app->announced = 0;
    handle_token_rejected(p, "announce");
    return;
  }
  log_warn("announce: unexpected HTTP %ld %s%s%s", status, code ? code : "(no code)",
           message ? ": " : "", message ? message : "");
  p->backoff_ms = p->backoff_ms ? (p->backoff_ms * 2 > 30000 ? 30000 : p->backoff_ms * 2) : 1000;
  schedule_retry(p, p->backoff_ms);
}

static void do_announce(proto_t *p) {
  if (p->stopped || p->announced || p->announcing) return;
  if (!p->app->cfg.server[0] || !p->app->cfg.token[0]) return;
  p->announcing = 1;
  p->app->client_epoch += 1;
  state_save(p);

  arena_reset(&p->req_arena);
  jbuf_t b;
  jb_init_arena(&b, &p->req_arena, 4096);
  jb_puts(&b, "{\"epoch\":");
  if (p->app->epoch_known) jb_printf(&b, "%ld", p->app->epoch);
  else jb_puts(&b, "null");
  jb_printf(&b, ",\"client_epoch\":%ld", p->app->client_epoch);
  jb_puts(&b, ",\"apis\":");
  announce_apis_json(&b);
  jb_puts(&b, ",\"applyRules\":");
  announce_apply_rules_json(&b);
  jb_puts(&b, ",\"workdir\":");
  if (p->app->cfg.workdir[0]) jb_json_str(&b, p->app->cfg.workdir);
  else jb_puts(&b, "null");
  jb_puts(&b, ",\"access\":");
  jb_json_str(&b, p->app->cfg.max);
  jb_puts(&b, ",\"base\":");
  jb_json_str(&b, p->app->cfg.base);
  const char *approver = p->app->cfg.approver;
  int ask_enabled = strcmp(approver, "local") == 0 || strcmp(approver, "server") == 0 ||
                    strcmp(approver, "dsh-node") == 0;
  jb_printf(&b, ",\"allowEscalation\":%s", ask_enabled ? "true" : "false");
  jb_puts(&b, ",\"approver\":");
  jb_json_str(&b, approver);
  if (p->app->cfg.approver_node_id > 0) jb_printf(&b, ",\"approverNodeId\":%ld", p->app->cfg.approver_node_id);
  else jb_puts(&b, ",\"approverNodeId\":null");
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

/* Another instance of this node has a higher client_epoch: we are the old one
   and must not push it out. The same reaction as 4001 `replaced`: leave. */
static void stale_instance_exit(proto_t *p, const char *where) {
  log_error("%s: client_epoch %ld is stale (another instance of this node is newer) — stopping",
            where, p->app->client_epoch);
  p->suppressed = 1;
  p->draining = 1;
  uv_stop(p->loop);
}

/* ── enrollment: a daemon without a token registers itself and waits for a
   human to approve the request in the admin panel (same story as the JS
   client: the request is re-posted periodically, the token appears by itself
   after approval) ───────────────────────────────────────────────────── */

static void enroll_ensure_nonce(proto_t *p) {
  config_t *cfg = &p->app->cfg;
  if (cfg->client_nonce[0]) return;
  char nonce[130];
  connect_random_hex(nonce, 24);
  char err[512] = "";
  if (connect_credentials_save(cfg->credentials_path, cfg->server,
                               cfg->token[0] ? cfg->token : NULL, nonce, err, sizeof(err)) != 0) {
    log_warn("enroll: cannot save client_nonce: %s", err);
    return;
  }
  snprintf(cfg->client_nonce, sizeof(cfg->client_nonce), "%s", nonce);
}

static void on_enroll_post(curlu_req_t *req, long status, const char *body, size_t len,
                           const char *error, void *ud) {
  proto_t *p = ud;
  (void)req;
  p->enrolling = 0;
  if (p->stopped) return;
  if (error) {
    log_warn("enroll: %s", error);
    schedule_retry(p, 5000);
    return;
  }
  arena_reset(&p->scratch);
  char *text = arena_alloc(&p->scratch, len + 1);
  jval_t *root = NULL;
  if (text) {
    memcpy(text, body, len);
    text[len] = '\0';
    const char *perr = NULL;
    root = json_parse(&p->scratch, text, &perr);
  }
  if (status == 202 && root) {
    const char *st = json_str(json_obj_get(root, "status"), "pending");
    if (strcmp(st, "rejected") == 0) {
      log_error("enroll: request rejected in the admin panel; will try again later");
      p->enroll_posted = 0;
      schedule_retry(p, 30000);
      return;
    }
    if (!p->enroll_posted) {
      log_info("enroll: requested at %s (uuid=%s); waiting for approval in the admin panel",
               p->app->cfg.server, p->app->cfg.id);
    }
    p->enroll_posted = 1;
    p->enroll_attempts = 0;
    schedule_retry(p, 2000);
    return;
  }
  const char *msg = root ? json_str(json_obj_get(root, "message"), NULL) : NULL;
  log_warn("enroll: request HTTP %ld%s%s", status, msg ? ": " : "", msg ? msg : "");
  schedule_retry(p, status == 429 ? 30000 : 5000);
}

static void on_enroll_poll(curlu_req_t *req, long status, const char *body, size_t len,
                           const char *error, void *ud) {
  proto_t *p = ud;
  (void)req;
  p->enrolling = 0;
  if (p->stopped) return;
  if (error) {
    log_warn("enroll: %s", error);
    schedule_retry(p, 5000);
    return;
  }
  arena_reset(&p->scratch);
  char *text = arena_alloc(&p->scratch, len + 1);
  jval_t *root = NULL;
  if (text) {
    memcpy(text, body, len);
    text[len] = '\0';
    const char *perr = NULL;
    root = json_parse(&p->scratch, text, &perr);
  }
  if (status == 200 && root) {
    const char *token = json_str(json_obj_get(root, "token"), NULL);
    if (token && *token) {
      char err[512] = "";
      if (connect_credentials_save(p->app->cfg.credentials_path, p->app->cfg.server, token,
                                   p->app->cfg.client_nonce[0] ? p->app->cfg.client_nonce : NULL,
                                   err, sizeof(err)) != 0) {
        log_warn("enroll: cannot save the token: %s", err);
        schedule_retry(p, 10000);
        return;
      }
      snprintf(p->app->cfg.token, sizeof(p->app->cfg.token), "%s", token);
      p->enroll_posted = 0;
      p->enroll_attempts = 0;
      long node = json_num(json_obj_get(root, "node"), 0);
      const char *alias = json_str(json_obj_get(root, "alias"),
                                   json_str(json_obj_get(root, "name"), "?"));
      log_info("enroll: approved: node=%ld alias=%s server=%s", node, alias, p->app->cfg.server);
      p->announced = 0;
      p->app->announced = 0;
      schedule_retry(p, 0);
      return;
    }
  }
  if (status == 202) {
    p->enroll_attempts++;
    if (p->enroll_attempts >= 30) {
      p->enroll_posted = 0;
      p->enroll_attempts = 0;
    }
    schedule_retry(p, 2000);
    return;
  }
  if (status == 403 || status == 409) {
    const char *st = root ? json_str(json_obj_get(root, "status"), NULL) : NULL;
    const char *msg = root ? json_str(json_obj_get(root, "message"), NULL) : NULL;
    log_error("enroll: refused (HTTP %ld%s%s%s%s)", status, st ? " " : "", st ? st : "",
              msg ? ": " : "", msg ? msg : "");
    if (status == 403 && st && strcmp(st, "rejected") == 0) {
      p->enroll_posted = 0;
      schedule_retry(p, 30000);
    } else if ((status == 403 && st && strcmp(st, "handed") == 0) || status == 409) {
      schedule_retry(p, 60000);
    } else if (status == 403) {
      /* nonce mismatch or another refusal: re-post to refresh the request */
      p->enroll_posted = 0;
      schedule_retry(p, 5000);
    } else {
      schedule_retry(p, 60000);
    }
    return;
  }
  if (status == 404) {
    p->enroll_posted = 0;
    schedule_retry(p, 2000);
    return;
  }
  log_warn("enroll: poll HTTP %ld", status);
  schedule_retry(p, 5000);
}

static void enroll_step(proto_t *p) {
  if (p->stopped || p->suppressed || p->enrolling) return;
  config_t *cfg = &p->app->cfg;
  if (cfg->token[0]) {
    do_announce(p);
    return;
  }
  if (!cfg->server[0]) {
    log_warn("no server in the config: the remote loop stays idle");
    return;
  }
  enroll_ensure_nonce(p);
  if (!cfg->id[0]) {
    char uuid[64];
    connect_random_hex(uuid, 16);
    char err[512] = "";
    if (connect_config_set_key(cfg->config_path, "id", uuid, err, sizeof(err)) != 0) {
      log_warn("enroll: cannot save a generated id: %s", err);
      schedule_retry(p, 10000);
      return;
    }
    snprintf(cfg->id, sizeof(cfg->id), "%s", uuid);
  }
  p->enrolling = 1;
  if (!p->enroll_posted) {
    arena_reset(&p->req_arena);
    jbuf_t b;
    jb_init_arena(&b, &p->req_arena, 1024);
    jb_puts(&b, "{\"uuid\":");
    jb_json_str(&b, cfg->id);
    jb_puts(&b, ",\"nonce\":");
    jb_json_str(&b, cfg->client_nonce);
    if (cfg->name[0]) {
      jb_puts(&b, ",\"name\":");
      jb_json_str(&b, cfg->name);
    }
    jb_puts(&b, ",\"clientVersion\":\"c-dshnc-" CDSHNC_VERSION "\",\"platform\":\"c-dshnc\"}");
    if (b.oom) {
      p->enrolling = 0;
      log_warn("enroll: request does not fit the arena");
      schedule_retry(p, 10000);
      return;
    }
    char url[1400];
    url_join(url, sizeof(url), cfg->server, "/v1/enroll");
    log_info("enroll: POST %s (uuid=%s)", url, cfg->id);
    if (!curlu_http(p->net, "POST", url, NULL, "application/json", b.data, b.len,
                    on_enroll_post, p)) {
      p->enrolling = 0;
      log_warn("enroll: cannot start the request");
      schedule_retry(p, 5000);
    }
    return;
  }
  char path[700];
  snprintf(path, sizeof(path), "/v1/enroll/%s?nonce=%s", cfg->id, cfg->client_nonce);
  char url[1400];
  url_join(url, sizeof(url), cfg->server, path);
  if (!curlu_http(p->net, "GET", url, NULL, NULL, NULL, 0, on_enroll_poll, p)) {
    p->enrolling = 0;
    log_warn("enroll: cannot start the poll");
    schedule_retry(p, 5000);
  }
}

static void handle_token_rejected(proto_t *p, const char *where) {
  config_t *cfg = &p->app->cfg;
  log_error("%s: token rejected (401) — clearing it and starting enrollment", where);
  cfg->token[0] = '\0';
  char err[512] = "";
  if (connect_credentials_save(cfg->credentials_path, cfg->server,
                               NULL, cfg->client_nonce[0] ? cfg->client_nonce : NULL,
                               err, sizeof(err)) != 0) {
    log_warn("token: cannot update credentials: %s", err);
  }
  p->announced = 0;
  p->app->announced = 0;
  p->enrolling = 0;
  p->enroll_posted = 0;
  p->enroll_attempts = 0;
  if (p->ws) {
    curlu_ws_t *ws = p->ws;
    p->ws = NULL;
    p->ws_closing = 1;
    curlu_ws_close(ws);
  }
  schedule_retry(p, 0);
}

/* ── WebSocket ───────────────────────────────────────────────────────── */

static void ws_on_open(void *ud) {
  proto_t *p = ud;
  if (p->stopped) return;
  p->app->ws_connected = 1;
  log_info("connected: c-dshnc %s node=%ld epoch=%ld client_epoch=%ld server=%s",
           CDSHNC_VERSION, p->app->node_id, p->app->epoch, p->app->client_epoch, p->app->cfg.server);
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
    log_error("ws: replaced by another instance of this node — stopping");
    p->suppressed = 1;
    p->draining = 1;
    uv_stop(p->loop);
    return;
  }
  if (code == 4409) {
    reset_generation(p, "4409");
    return;
  }
  if (code == 4001 && reason && strcmp(reason, "client-epoch") == 0) {
    /* our counter is behind; the next announce gets a 409 with the known number */
    reset_generation(p, "client-epoch");
    return;
  }
  if (code == 4001) {
    reset_generation(p, "4001");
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
  for (int i = 0; i < p->slot_count; i++) {
    slot_t *sl = &p->slots[i];
    if (sl->is_approve && sl->state == SLOT_RUNNING && sl->proc_open && !sl->proc_exited) {
      sl->cancelled = 1;
      slot_kill(sl, SIGTERM);
    }
  }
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
  if (!p->app->cfg.token[0]) {
    enroll_step(p);
    return;
  }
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
static void on_slot_exit(uv_process_t *proc, int64_t exit_status, int term_signal);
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
  if (h == (uv_handle_t *)&s->out_pipe) {
    buf->base = s->rd_out;
    buf->len = sizeof(s->rd_out);
  } else {
    buf->base = s->rd_err;
    buf->len = sizeof(s->rd_err);
  }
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
  if (s->in_open) {
    s->in_open = 0;
    uv_close((uv_handle_t *)&s->in_pipe, on_slot_handle_closed);
  }
  if (s->status_open) {
    s->status_open = 0;
    uv_close((uv_handle_t *)&s->status_pipe, on_slot_handle_closed);
  }
  s->status_closed = 1;
  if (s->pipe_stdin_open) s->pipe_stdin_open = 0;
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
  } else if (s->sandbox_unsupported || (s->spawn_failed && s->sandbox_mode[0] && strcmp(s->sandbox_mode, "full") != 0)) {
    jb_puts(&b, "{\"ok\":false,\"code\":\"sandbox_unavailable\",\"message\":\"the sandbox runner (bwrap) is not available: only mode full can run\"}");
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
    else if (port_getcwd(cwd, sizeof(cwd)) != 0) cwd[0] = '\0';
    if (!first) jb_puts(&b, ",");
    jb_puts(&b, "{\"type\":\"text\",\"text\":");
    jbuf_t report;
    jb_init_arena(&report, &s->arena, 256);
    if (s->term_signal) jb_printf(&report, "{\"code\":null,\"signal\":%d", s->term_signal);
    else jb_printf(&report, "{\"code\":%d,\"signal\":null", s->exit_status);
    jb_puts(&report, ",\"cwd\":");
    jb_json_str(&report, cwd);
    const char *smode = s->sandbox_mode[0] ? s->sandbox_mode : "full";
    int enforced = strcmp(smode, "full") != 0;
    /* runnerFailure is a fact from bwrap --json-status-fd: the sandbox never
       reported the child's exit-code document (and we did not kill it ourselves).
       Whether the command hit a sandbox refusal is not guessed from its stderr:
       the model sees the command output and asks for a wider mode if it needs one. */
    int runner_failure = enforced && s->want_status && !s->status_has_exit &&
                         !s->timed_out && !s->cancelled && !s->term_signal;
    jb_puts(&report, ",\"sandbox\":{\"mode\":");
    jb_json_str(&report, smode);
    jb_puts(&report, ",\"enforcement\":");
    jb_json_str(&report, enforced ? "bwrap" : "none");
    jb_printf(&report, ",\"runnerFailure\":%s}", runner_failure ? "true" : "false");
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
  /* every result carries the node clock: the timing rule computes the skew from it */
  {
    const char *rb = s->result_body;
    size_t n = rb ? strlen(rb) : 0;
    if (n >= 2 && rb[n - 1] == '}') {
      long long now_ms = port_now_ms();
      jbuf_t with_now;
      jb_init_arena(&with_now, &s->arena, n + 64);
      if (!with_now.oom) {
        jb_puts(&with_now, rb);
        with_now.len--;
        with_now.data[with_now.len] = '\0';
        jb_printf(&with_now, ",\"now\":%lld}", now_ms);
        if (!with_now.oom) s->result_body = with_now.data;
      }
    }
  }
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
  if (s->want_status && !s->status_closed) return;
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

static void on_slot_exit(uv_process_t *proc, int64_t exit_status, int term_signal) {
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

/**
 * The child inherits the daemon's environment as it is (locale included) plus
 * the caller's extra entries (the approval tool needs its DSHNC_APPROVAL_*
 * variables). Nothing is forced to C any more: the node no longer classifies
 * sandbox refusals by parsing the command's stderr text.
 */
static char **slot_env_build(slot_t *s, const char *const *extra, int extra_count) {
#ifdef _WIN32
  LPCH block = GetEnvironmentStringsA();
  int count = 0;
  if (block) {
    const char *q = block;
    while (*q) {
      count++;
      q += strlen(q) + 1;
    }
  }
  char **env = arena_alloc(&s->arena, sizeof(char *) * (size_t)(count + extra_count + 1));
  if (env) {
    int i = 0;
    if (block) {
      const char *q = block;
      while (*q) {
        size_t n = strlen(q);
        char *copy = arena_alloc(&s->arena, n + 1);
        if (copy) memcpy(copy, q, n + 1);
        env[i++] = copy;
        q += n + 1;
      }
      FreeEnvironmentStringsA(block);
    }
    for (int k = 0; k < extra_count; k++) env[i++] = arena_strdup(&s->arena, extra[k]);
    env[i] = NULL;
  }
  return env;
#else
  int count = 0;
  for (char **e = environ; *e; e++) count++;
  char **env = arena_alloc(&s->arena, sizeof(char *) * (size_t)(count + extra_count + 1));
  if (!env) return NULL;
  int i = 0;
  for (char **e = environ; *e; e++) env[i++] = *e;
  for (int k = 0; k < extra_count; k++) env[i++] = (char *)extra[k];
  env[i] = NULL;
  return env;
#endif
}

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

  uv_stdio_container_t stdio[4];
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
  if (s->want_status) {
    stdio[3].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[3].data.stream = (uv_stream_t *)&s->status_pipe;
  }
  opts.stdio = stdio;
  opts.stdio_count = s->want_status ? 4 : 3;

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
  if (s->want_status) {
    uv_pipe_init(loop, &s->status_pipe, 0);
    s->status_pipe.data = s;
    s->status_open = 1;
    s->open_handles++;
  }

  int rc = uv_spawn(loop, &s->proc, &opts);
  if (rc != 0) {
    log_warn("command seq=%ld: cannot spawn: %s", s->seq, uv_strerror(rc));
    s->spawn_failed = 1;
    s->proc_exited = 1;
    s->out_closed = 1;
    s->err_closed = 1;
    s->status_closed = 1;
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
  if (s->want_status) uv_read_start((uv_stream_t *)&s->status_pipe, on_slot_status_alloc, on_slot_status_data);
  uv_timer_start(&s->timer, on_slot_timeout, (uint64_t)s->timeout_s * 1000, 0);
  s->timer_started = 1;
}

/* The effective sandbox mode: what the server asked, narrowed by the node's own
   `max` ceiling, and by `base` unless the human approved the command (or this
   node never asks anybody). Mirrors sandboxFor() of the JS client. */
static const char *mode_narrower(const char *a, const char *b) {
  static const char *order[] = { "ro", "rw", "full" };
  int ia = 1, ib = 1;
  for (int i = 0; i < 3; i++) {
    if (strcmp(a, order[i]) == 0) ia = i;
    if (strcmp(b, order[i]) == 0) ib = i;
  }
  return ia <= ib ? a : b;
}

static int mode_valid(const char *m) {
  return m && (strcmp(m, "ro") == 0 || strcmp(m, "rw") == 0 || strcmp(m, "full") == 0);
}

/* A command is approved when the server put its approval id into `approved`.
   The spec types it as a string (`dsh-<uuid>`), the JS client tests it by
   truthiness (`Boolean(command.approved)`): an empty string, false, null and
   absence all mean "not approved". */
static int approved_present(const jval_t *v) {
  if (!v) return 0;
  switch (v->type) {
    case J_BOOL: return v->boolean != 0;
    case J_STR:  return v->str && v->str[0] != '\0';
    case J_NUM:  return v->num != 0;
    default:     return 0;
  }
}

static const char *effective_sandbox_mode(proto_t *p, const jval_t *cmd) {
  config_t *cfg = &p->app->cfg;
  const jval_t *sb = json_obj_get(cmd, "sandbox");
  const char *requested = json_str(json_obj_get(sb, "mode"), NULL);
  if (!mode_valid(requested)) requested = mode_valid(cfg->max) ? cfg->max : "rw";
  const char *cap = mode_valid(cfg->max) ? cfg->max : "rw";
  const char *want = mode_narrower(requested, cap);
  int approved = approved_present(json_obj_get(cmd, "approved"));
  if (approved || strcmp(cfg->approver, "none") == 0) return want;
  const char *base = mode_valid(cfg->base) ? cfg->base : "rw";
  return mode_narrower(want, base);
}

static void on_slot_status_alloc(uv_handle_t *h, size_t suggested, uv_buf_t *buf) {
  (void)suggested;
  slot_t *s = h->data;
  buf->base = s->rd_status;
  buf->len = sizeof(s->rd_status);
}

/* bwrap writes JSON documents into the status fd: {"child-pid":…} once the
   container is up and {"exit-code":…} when the child has finished. No exit-code
   document means bwrap itself failed — that is the runner failure fact, no text. */
static void slot_status_parse(slot_t *s) {
  char *p = s->status_buf;
  while (*p) {
    char *nl = strchr(p, '\n');
    if (nl) *nl = '\0';
    char *line = p;
    while (*line == ' ' || *line == '\t' || *line == '\r') line++;
    if (*line == '{') {
      const char *perr = NULL;
      jval_t *doc = json_parse(&s->arena, line, &perr);
      if (doc && doc->type == J_OBJ) {
        const jval_t *ec = json_obj_get(doc, "exit-code");
        if (ec && ec->type == J_NUM) {
          s->status_has_exit = 1;
          s->status_exit_code = (int)ec->num;
        }
        const jval_t *cp = json_obj_get(doc, "child-pid");
        if (cp && cp->type == J_NUM) s->status_has_child = 1;
      }
    }
    if (!nl) break;
    p = nl + 1;
  }
}

static void on_slot_status_data(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
  slot_t *s = stream->data;
  if (nread > 0) {
    size_t room = sizeof(s->status_buf) - 1 - s->status_len;
    size_t n = (size_t)nread < room ? (size_t)nread : room;
    if (n) {
      memcpy(s->status_buf + s->status_len, buf->base, n);
      s->status_len += n;
      s->status_buf[s->status_len] = '\0';
    }
    return;
  }
  if (nread < 0) {
    uv_read_stop(stream);
    s->status_closed = 1;
    if (s->status_open) {
      s->status_open = 0;
      uv_close((uv_handle_t *)&s->status_pipe, on_slot_handle_closed);
    }
    slot_status_parse(s);
    slot_try_finish(s);
  }
}

static void slot_start_exec(slot_t *s, const char *command, const char *cwd, int timeout_s,
                           const char *sandbox_mode) {
  proto_t *p = s->p;
  s->command = arena_strdup(&s->arena, command);
  if (cwd && *cwd) {
    s->cwd = arena_strdup(&s->arena, cwd);
    s->has_cwd = 1;
  }
  s->timeout_s = timeout_s > 0 ? timeout_s : 60;
  snprintf(s->sandbox_mode, sizeof(s->sandbox_mode), "%s", sandbox_mode && *sandbox_mode ? sandbox_mode : "full");
  if (!s->command) {
    s->spawn_failed = 1;
    s->proc_exited = 1;
    s->out_closed = 1;
    s->err_closed = 1;
    slot_try_finish(s);
    return;
  }
  /* ro/rw run under bwrap (the same profile the JS client uses): the host is
     read-only, the network is cut off, rw adds the allowed roots and /tmp */
  int sandboxed = strcmp(s->sandbox_mode, "full") != 0;
  if (sandboxed && !port_sandbox_supported()) {
    s->spawn_failed = 1;
    s->sandbox_unsupported = 1;
    s->proc_exited = 1;
    s->out_closed = 1;
    s->err_closed = 1;
    slot_try_finish(s);
    return;
  }
  char roots_pre[17][1024];
  int rcount_pre = 0;
  if (sandboxed && strcmp(s->sandbox_mode, "rw") == 0) collect_write_roots(p, roots_pre, 17, &rcount_pre);
  s->want_status = sandboxed;
  int cap = 16 + rcount_pre * 3 + 16;
  char **argv = arena_alloc(&s->arena, sizeof(char *) * (size_t)cap);
  if (!argv) {
    s->spawn_failed = 1;
    s->proc_exited = 1;
    s->out_closed = 1;
    s->err_closed = 1;
    slot_try_finish(s);
    return;
  }
  int ac = 0;
  if (sandboxed) {
    static const char *pre[] = {
      "bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--unshare-pid", "--unshare-net",
      "--proc", "/proc", "--die-with-parent"
    };
    for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++) argv[ac++] = (char *)pre[i];
    argv[ac++] = (char *)"--json-status-fd";
    argv[ac++] = (char *)"3";
    if (strcmp(s->sandbox_mode, "rw") == 0) {
      argv[ac++] = (char *)"--tmpfs";
      argv[ac++] = (char *)"/tmp";
      int rcount = rcount_pre;
      if (rcount == 0 && p->app->cfg.workdir[0]) {
        canonical_path(p->app->cfg.workdir, roots_pre[0], sizeof(roots_pre[0]));
        rcount = 1;
      }
      for (int i = 0; i < rcount && ac + 3 < cap; i++) {
        char *r = arena_strdup(&s->arena, roots_pre[i]);
        if (!r) continue;
        argv[ac++] = (char *)"--bind";
        argv[ac++] = r;
        argv[ac++] = r;
      }
    }
    if (s->has_cwd && ac + 3 < cap) {
      argv[ac++] = (char *)"--chdir";
      argv[ac++] = s->cwd;
    }
    argv[ac++] = (char *)"--";
  }
  const char *shell[6];
  int shell_n = port_shell_argv(s->command, shell);
  for (int k = 0; k < shell_n; k++) argv[ac++] = (char *)shell[k];
  argv[ac] = NULL;
  char **env = slot_env_build(s, NULL, 0);
  slot_spawn(s, argv, env, sandboxed ? NULL : (s->has_cwd ? s->cwd : NULL), s->stdin_data, s->stdin_len);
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

/* Emit a parsed JSON value back as JSON (the `hidden` object of an approval
   question travels to the dialog untouched: session, turn, title, ...). */
static void json_emit_value(jbuf_t *b, const jval_t *v) {
  if (!v || v->type == J_NULL) { jb_puts(b, "null"); return; }
  if (v->type == J_BOOL) { jb_puts(b, v->boolean ? "true" : "false"); return; }
  if (v->type == J_NUM) {
    double d = v->num;
    if (d == (double)(long long)d) jb_printf(b, "%lld", (long long)d);
    else jb_printf(b, "%.17g", d);
    return;
  }
  if (v->type == J_STR) { jb_json_str(b, v->str ? v->str : ""); return; }
  if (v->type == J_ARR) {
    jb_puts(b, "[");
    for (size_t i = 0; i < v->count; i++) {
      if (i) jb_puts(b, ",");
      json_emit_value(b, v->items[i]);
    }
    jb_puts(b, "]");
    return;
  }
  if (v->type == J_OBJ) {
    jb_puts(b, "{");
    for (size_t i = 0; i < v->count; i++) {
      if (i) jb_puts(b, ",");
      jb_json_str(b, v->keys && v->keys[i] ? v->keys[i] : "");
      jb_puts(b, ":");
      json_emit_value(b, v->items[i]);
    }
    jb_puts(b, "}");
    return;
  }
  jb_puts(b, "null");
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
  jb_puts(&payload, ",\"hidden\":");
  const jval_t *hidden = json_obj_get(args, "hidden");
  if (hidden && hidden->type == J_OBJ) json_emit_value(&payload, hidden);
  else jb_puts(&payload, "null");
  jb_puts(&payload, "}");
  if (payload.oom) {
    slot_answer_static(s, OOM_RESULT);
    return;
  }

  int timeout_s = p->app->cfg.approval_ttl_seconds > 0 ? p->app->cfg.approval_ttl_seconds : 86400;
  if (tv && tv->type == J_NUM && (long)tv->num > 0) timeout_s = (int)tv->num;
  char ttl_buf[64];
  snprintf(ttl_buf, sizeof(ttl_buf), "%d", timeout_s);

  /* environment for the tool: identifiers through which it can remember a
     standing answer ("until the end of the session/question") */
  const char *const env_keys[] = {
    "DSHNC_APPROVAL_ID", "DSHNC_APPROVAL_MODE", "DSHNC_SESSION", "DSHNC_QUESTION",
    "DSHNC_CALL", "DSHNC_APPROVAL_FOR", "DSHNC_APPROVAL_FOR_NAME", "DSHNC_APPROVAL_ABOUT"
  };
  const char *vals[9];
  (void)env_keys;
  vals[0] = idbuf;
  vals[1] = mode;
  vals[2] = session;
  vals[3] = root_call;
  vals[4] = call_id;
  vals[5] = forbuf;
  vals[6] = fname;
  vals[7] = about;
  vals[8] = ttl_buf;
  const char *names[9] = {
    "DSHNC_APPROVAL_ID=", "DSHNC_APPROVAL_MODE=", "DSHNC_SESSION=", "DSHNC_QUESTION=",
    "DSHNC_CALL=", "DSHNC_APPROVAL_FOR=", "DSHNC_APPROVAL_FOR_NAME=", "DSHNC_APPROVAL_ABOUT=",
    "DSHNC_APPROVAL_TIMEOUT="
  };
  const char *extra[9];
  char *extra_buf[9];
  int nin = 9;
  for (int i = 0; i < nin; i++) {
    size_t n = strlen(names[i]) + strlen(vals[i]) + 1;
    char *e = arena_alloc(&s->arena, n);
    if (e) snprintf(e, n, "%s%s", names[i], vals[i]);
    extra_buf[i] = e;
    extra[i] = e;
  }
  char **env = slot_env_build(s, extra, nin);

  const char *tmpl = p->app->cfg.approval_command;
  if (strcmp(tmpl, "builtin") == 0) {
    /* the built-in FLTK dialog lives in c-dshnc-gui next to this binary (or on PATH) */
    char exe[2048] = "";
    size_t en = sizeof(exe);
    if (uv_exepath(exe, &en) != 0) exe[0] = '\0';
    char gui_path[2200] = "c-dshnc-gui";
    char *slash = exe[0] ? strrchr(exe, '/') : NULL;
#ifdef _WIN32
    char *bslash = exe[0] ? strrchr(exe, '\\') : NULL;
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    if (slash) {
      *slash = '\0';
      snprintf(gui_path, sizeof(gui_path), "%s%sc-dshnc-gui%s", exe,
#ifdef _WIN32
               "\\",
#else
               "/",
#endif
#ifdef _WIN32
               ".exe"
#else
               ""
#endif
      );
    }
    char *gargv[3];
    gargv[0] = arena_strdup(&s->arena, gui_path);
    gargv[1] = arena_strdup(&s->arena, "--approve");
    gargv[2] = NULL;
    if (!gargv[0] || !gargv[1]) {
      slot_answer_static(s, OOM_RESULT);
      return;
    }
    s->timeout_s = timeout_s;
    log_info("command seq=%ld: approve (builtin, timeout=%ds)", s->seq, timeout_s);
    slot_spawn(s, gargv, env, NULL, payload.data ? payload.data : "{}", payload.len);
    return;
  }
  int has_placeholder = strstr(tmpl, "%s") != NULL;
  char **argv = NULL;
  if (!split_args(s, tmpl, prompt, has_placeholder, &argv)) {
    slot_answer_static(s, "{\"ok\":true,\"code\":\"failed\",\"message\":\"failed\",\"results\":[{\"type\":\"text\",\"text\":\"{\\\"approved\\\":false,\\\"outcome\\\":\\\"failed\\\"}\"}]}");
    return;
  }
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

/* ── API answers and paths ───────────────────────────────────────────── */

static void slot_answer_arena(slot_t *s, char *body) {
  s->result_body = body;
  s->proc_exited = 1;
  s->out_closed = 1;
  s->err_closed = 1;
  s->done = 1;
  s->state = SLOT_REPORTING;
  slot_report(s);
}

static void api_fail(slot_t *s, const char *code, const char *message) {
  jbuf_t b;
  jb_init_arena(&b, &s->arena, 256);
  jb_puts(&b, "{\"ok\":false,\"code\":");
  jb_json_str(&b, code);
  jb_puts(&b, ",\"message\":");
  jb_json_str(&b, message);
  jb_puts(&b, "}");
  if (b.oom) {
    static const char m[] = "{\"ok\":false,\"code\":\"internal\",\"message\":\"out of memory\"}";
    slot_answer_static(s, m);
  } else {
    slot_answer_arena(s, b.data);
  }
}

static void api_text_with_code(slot_t *s, const char *payload_json, const char *code, const char *message) {
  jbuf_t b;
  jb_init_arena(&b, &s->arena, 256 + strlen(payload_json));
  if (b.oom) {
    api_fail(s, "internal", "out of memory");
    return;
  }
  jb_puts(&b, "{\"ok\":true");
  if (code) {
    jb_puts(&b, ",\"code\":");
    jb_json_str(&b, code);
  }
  if (message) {
    jb_puts(&b, ",\"message\":");
    jb_json_str(&b, message);
  }
  jb_puts(&b, ",\"results\":[{\"type\":\"text\",\"text\":");
  jb_json_str(&b, payload_json);
  jb_puts(&b, "}]}");
  if (b.oom) {
    api_fail(s, "internal", "arena exhausted");
    return;
  }
  slot_answer_arena(s, b.data);
}

static void api_text(slot_t *s, const char *payload_json) {
  api_text_with_code(s, payload_json, NULL, NULL);
}

static const char *api_name_for(proto_t *p, const jval_t *cmd) {
  const jval_t *api = json_obj_get(cmd, "api");
  if (!api || api->type != J_NUM) return NULL;
  long id = (long)api->num;
  for (int i = 0; i < p->api_count; i++) {
    if (p->api_ids[i] == id) return p->api_names[i];
  }
  return NULL;
}

/* The allowed roots: explicit `roots`, else `workdir`, else nothing (for files)
   or "/" (for sessions). Canonicalized, as the JS client does. */
static int canonical_path(const char *input, char *out, size_t sz);

static int collect_roots(proto_t *p, char roots[][1024], int max, int *count, int allow_root) {
  *count = 0;
  config_t *cfg = &p->app->cfg;
  if (cfg->root_count > 0) {
    for (int i = 0; i < cfg->root_count && *count < max; i++) {
      if (canonical_path(cfg->roots[i], roots[*count], 1024) == 0) (*count)++;
    }
    return 1;
  }
  if (cfg->workdir[0]) {
    if (canonical_path(cfg->workdir, roots[0], 1024) == 0) {
      *count = 1;
      return 1;
    }
    return 0;
  }
  if (allow_root) {
    snprintf(roots[0], 1024, "/");
    *count = 1;
    return 1;
  }
  return 0;
}

/* Writable roots for the rw sandbox: every configured root plus workdir, no duplicates,
   and never a silent "/" when both are absent. */
static int collect_write_roots(proto_t *p, char roots[][1024], int max, int *count) {
  *count = 0;
  config_t *cfg = &p->app->cfg;
  for (int i = 0; i < cfg->root_count && *count < max; i++) {
    char canon[1024];
    if (canonical_path(cfg->roots[i], canon, sizeof(canon)) != 0) continue;
    int dup = 0;
    for (int k = 0; k < *count; k++) if (strcmp(roots[k], canon) == 0) dup = 1;
    if (!dup) snprintf(roots[(*count)++], 1024, "%s", canon);
  }
  if (cfg->workdir[0] && *count < max) {
    char canon[1024];
    if (canonical_path(cfg->workdir, canon, sizeof(canon)) == 0) {
      int dup = 0;
      for (int k = 0; k < *count; k++) if (strcmp(roots[k], canon) == 0) dup = 1;
      if (!dup) snprintf(roots[(*count)++], 1024, "%s", canon);
    }
  }
  return 1;
}

static int path_inside(const char *path, const char *root) {
  size_t rl = strlen(root);
  if (rl == 1 && root[0] == '/') return 1;
  if (strncmp(path, root, rl) != 0) return 0;
  return path[rl] == '\0' || path[rl] == '/';
}

/* Absolute, lexically normalized (a ".." that climbs past the root is refused),
   symlinks resolved for the existing prefix — see port_canonical(). */
static int canonical_path(const char *input, char *out, size_t sz) {
  return port_canonical(input, out, sz);
}

static int assert_allowed(proto_t *p, const char *canonical, int allow_root, char *err, size_t errsz) {
  char roots[16][1024];
  int count = 0;
  if (!collect_roots(p, roots, 16, &count, allow_root) || count == 0) {
    snprintf(err, errsz, "no roots configured: set roots or workdir in the node config");
    return -1;
  }
  for (int i = 0; i < count; i++) {
    if (path_inside(canonical, roots[i])) return 0;
  }
  snprintf(err, errsz, "%s is outside the allowed roots", canonical);
  return -1;
}

static int safe_session_name(const char *session, char *out, size_t sz) {
  if (!session || !*session) return -1;
  size_t n = 0;
  for (const char *s = session; *s && n + 1 < sz && n < 120; s++) {
    char c = *s;
    int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
             c == '.' || c == '_' || c == '-';
    out[n++] = ok ? c : '_';
  }
  out[n] = '\0';
  if (!n || strcmp(out, ".") == 0 || strcmp(out, "..") == 0) return -1;
  return 0;
}

static void sessions_save(proto_t *p) {
  char path[1200];
  snprintf(path, sizeof(path), "%s/c-dshnc.sessions", p->app->cfg.home);
  char tmp[1240];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *f = fopen(tmp, "wb");
  if (!f) return;
  for (int i = 0; i < p->session_count; i++) {
    fprintf(f, "%s\t%s\n", p->sessions[i].name, p->sessions[i].dir);
  }
  fclose(f);
  rename(tmp, path);
}

static void sessions_load(proto_t *p) {
  char path[1200];
  snprintf(path, sizeof(path), "%s/c-dshnc.sessions", p->app->cfg.home);
  FILE *f = fopen(path, "rb");
  if (!f) return;
  char line[1400];
  while (fgets(line, sizeof(line), f) && p->session_count < 64) {
    char *tab = strchr(line, '\t');
    if (!tab) continue;
    *tab = '\0';
    char *nl = strchr(tab + 1, '\n');
    if (nl) *nl = '\0';
    snprintf(p->sessions[p->session_count].name, 128, "%s", line);
    snprintf(p->sessions[p->session_count].dir, 1024, "%s", tab + 1);
    p->session_count++;
  }
  fclose(f);
}

static int session_dir(proto_t *p, const char *session, int create, char *out, size_t sz,
                       char *err, size_t errsz, const char **code) {
  if (code) *code = "workdir_invalid";
  char safe[128];
  if (safe_session_name(session, safe, sizeof(safe)) != 0) {
    snprintf(err, errsz, "bad session id");
    if (code) *code = "bad_session";
    return -1;
  }
  for (int i = 0; i < p->session_count; i++) {
    if (strcmp(p->sessions[i].name, safe) == 0) {
      port_stat_t st;
      if (port_stat(p->sessions[i].dir, &st) == 0 && st.is_dir) {
        snprintf(out, sz, "%s", p->sessions[i].dir);
        return 0;
      }
      break;
    }
  }
  if (!p->app->cfg.workdir[0]) {
    snprintf(err, errsz, "workdir is not set");
    return -1;
  }
  char base[PATH_MAX];
  if (canonical_path(p->app->cfg.workdir, base, sizeof(base)) != 0) {
    snprintf(err, errsz, "cannot resolve workdir");
    return -1;
  }
  snprintf(out, sz, "%s/%s", base, safe);
  if (assert_allowed(p, out, 1, err, errsz) != 0) {
    if (code) *code = "workdir_denied";
    return -1;
  }
  if (create && port_mkdirs(out) != 0) {
    snprintf(err, errsz, "%s", strerror(errno));
    return -1;
  }
  return 0;
}

static void handle_session(proto_t *p, slot_t *s, const jval_t *cmd) {
  const char *method = json_str(json_obj_get(cmd, "method"), "");
  const jval_t *args = json_obj_get(cmd, "args");
  const char *session = json_str(json_obj_get(args, "session"), NULL);
  if (!session || !*session) session = json_str(json_obj_get(cmd, "session"), NULL);
  if (strcmp(method, "id") == 0) {
    const char *idsess = json_str(json_obj_get(cmd, "session"), NULL);
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 256);
    jb_puts(&t, "{\"session\":");
    if (idsess && *idsess) jb_json_str(&t, idsess); else jb_puts(&t, "null");
    jb_printf(&t, ",\"node\":%ld}", p->app->node_id);
    api_text(s, t.data ? t.data : "{}");
    return;
  }
  if (strcmp(method, "version") == 0) {
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 256);
    jb_puts(&t, "{\"version\":\"c-dshnc-" CDSHNC_VERSION "\",\"platform\":\"" PLATFORM_NAME "\",\"node\":null}");
    api_text(s, t.data ? t.data : "{}");
    return;
  }
  if (strcmp(method, "ping") == 0) {
    long up = (long)(time(NULL) - p->started);
    if (up < 0) up = 0;
    char t[256];
    snprintf(t, sizeof(t), "{\"upSeconds\":%ld,\"platform\":\"" PLATFORM_NAME "\",\"version\":\"c-dshnc-" CDSHNC_VERSION "\"}", up);
    api_text(s, t);
    return;
  }
  if (strcmp(method, "cwd") == 0) {
    if (!session || !*session) {
      api_fail(s, "bad_session", "no session id in the command");
      return;
    }
    char dir[PATH_MAX], err[512] = "";
    const char *code = NULL;
    if (session_dir(p, session, 1, dir, sizeof(dir), err, sizeof(err), &code) != 0) {
      api_fail(s, code ? code : "workdir_invalid", err);
      return;
    }
    api_text_with_code(s, dir, "cwd", dir);
    return;
  }
  if (strcmp(method, "chdir") == 0) {
    const char *path = json_str(json_obj_get(args, "path"), NULL);
    if (!path || !*path) {
      api_fail(s, "bad_args", "path is required");
      return;
    }
    char target[PATH_MAX], err[512] = "";
    if (canonical_path(path, target, sizeof(target)) != 0) {
      api_fail(s, "workdir_invalid", "cannot resolve the path");
      return;
    }
    if (assert_allowed(p, target, 1, err, sizeof(err)) != 0) {
      api_fail(s, "workdir_denied", err);
      return;
    }
    port_stat_t st;
    if (port_stat(target, &st) != 0) {
      api_fail(s, "workdir_not_found", "directory does not exist");
      return;
    }
    if (!st.is_dir) {
      api_fail(s, "workdir_invalid", "path is not a directory");
      return;
    }
    if (!session || !*session) {
      api_fail(s, "bad_session", "no session id in the command");
      return;
    }
    char safe[128];
    if (safe_session_name(session, safe, sizeof(safe)) != 0) {
      api_fail(s, "bad_session", "bad session id");
      return;
    }
    int found = 0;
    for (int i = 0; i < p->session_count; i++) {
      if (strcmp(p->sessions[i].name, safe) == 0) {
        snprintf(p->sessions[i].dir, 1024, "%s", target);
        found = 1;
        break;
      }
    }
    if (!found && p->session_count < 64) {
      snprintf(p->sessions[p->session_count].name, 128, "%s", safe);
      snprintf(p->sessions[p->session_count].dir, 1024, "%s", target);
      p->session_count++;
    }
    sessions_save(p);
    api_text_with_code(s, target, "chdir", target);
    return;
  }
  if (strcmp(method, "mkdir") == 0) {
    if (!session || !*session) {
      api_fail(s, "bad_session", "no session id in the command metadata");
      return;
    }
    const char *path = json_str(json_obj_get(args, "path"), NULL);
    if (!path || !*path) {
      api_fail(s, "bad_args", "path is required");
      return;
    }
    char target[PATH_MAX], err[512] = "";
    if (canonical_path(path, target, sizeof(target)) != 0) {
      api_fail(s, "workdir_invalid", "cannot resolve the path");
      return;
    }
    if (assert_allowed(p, target, 1, err, sizeof(err)) != 0) {
      api_fail(s, "workdir_denied", err);
      return;
    }
    port_stat_t st;
    int existed = port_stat(target, &st) == 0;
    if (existed && !st.is_dir) {
      api_fail(s, "workdir_invalid", "exists and is not a directory");
      return;
    }
    const char *mode = json_str(json_obj_get(args, "mode"), NULL);
    if (!existed) {
      if (port_mkdirs(target) != 0) {
        api_fail(s, "workdir_invalid", strerror(errno));
        return;
      }
      if (mode && *mode) port_chmod(target, (unsigned)strtol(mode, NULL, 8) & 0777);
    }
    char text[PATH_MAX + 64];
    snprintf(text, sizeof(text), "%s%s", target, existed ? " (already exists)" : " (created)");
    api_text_with_code(s, text, "mkdir", target);
    return;
  }
  api_fail(s, "unknown_method", "session: unknown method");
}

/* ── files ───────────────────────────────────────────────────────────── */

static int file_target(proto_t *p, const char *path, char *out, size_t sz, char *err, size_t errsz) {
  if (!path || !*path) {
    snprintf(err, errsz, "path is required");
    return -1;
  }
  if (canonical_path(path, out, sz) != 0) {
    snprintf(err, errsz, "cannot resolve the path");
    return -1;
  }
  char roots[16][1024];
  int count = 0;
  if (!collect_roots(p, roots, 16, &count, 0) || count == 0) {
    snprintf(err, errsz, "no roots configured: set roots or workdir in the node config");
    return -1;
  }
  for (int i = 0; i < count; i++) {
    if (path_inside(out, roots[i])) return 0;
  }
  snprintf(err, errsz, "%s is outside the allowed roots", out);
  return -1;
}

static void file_version(const port_stat_t *st, char *out, size_t sz) {
  snprintf(out, sz, "%lld-%lld", st->size, st->mtime_ms);
}

/* create the parent directories of a file path (not the file itself) */
static void file_mkdirs(const char *path) {
  char dir[PATH_MAX];
  snprintf(dir, sizeof(dir), "%s", path);
  char *slash = strrchr(dir, '/');
  if (!slash || slash == dir) return;
  *slash = '\0';
  port_mkdirs(dir);
}

static void handle_transfer(proto_t *p, slot_t *s, const jval_t *cmd);

static void handle_files(proto_t *p, slot_t *s, const jval_t *cmd) {
  const char *m0 = json_str(json_obj_get(cmd, "method"), "");
  if (strcmp(m0, "copyToDevice") == 0 || strcmp(m0, "copyFromDevice") == 0) {
    handle_transfer(p, s, cmd);
    return;
  }
  const char *method = json_str(json_obj_get(cmd, "method"), "");
  const jval_t *args = json_obj_get(cmd, "args");
  const char *path = json_str(json_obj_get(args, "path"), NULL);
  char target[PATH_MAX], err[512] = "";
  if (file_target(p, path, target, sizeof(target), err, sizeof(err)) != 0) {
    api_fail(s, "path_denied", err);
    return;
  }
  port_stat_t st;
  int exists = port_stat(target, &st) == 0;
  int stat_errno = exists ? 0 : errno;

  if (strcmp(method, "read") == 0) {
    if (!exists) {
      api_fail(s, "not_found", "no such file");
      return;
    }
    if (st.is_dir) {
      api_fail(s, "bad_args", "this is a directory (use list)");
      return;
    }
    FILE *f = fopen(target, "rb");
    if (!f) {
      api_fail(s, "internal", strerror(errno));
      return;
    }
    long offset = 0, limit = 256 * 1024;
    const jval_t *ov = json_obj_get(args, "offset");
    const jval_t *lv = json_obj_get(args, "limit");
    if (ov && ov->type == J_NUM && ov->num > 0) offset = (long)ov->num;
    if (lv && lv->type == J_NUM && lv->num > 0) limit = (long)lv->num;
    if (fseek(f, (long)offset, SEEK_SET) != 0) { fclose(f); api_fail(s, "internal", "seek failed"); return; }
    size_t size = (size_t)st.size;
    size_t want = (size_t)limit;
    if ((size_t)offset >= size) want = 0;
    else if ((size_t)offset + want > size) want = size - (size_t)offset;
    char *data = arena_alloc(&s->arena, want + 1);
    if (!data) {
      fclose(f);
      api_fail(s, "internal", "arena exhausted");
      return;
    }
    size_t got = want ? fread(data, 1, want, f) : 0;
    fclose(f);
    data[got] = '\0';
    char version[64];
    file_version(&st, version, sizeof(version));
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 512);
    jb_puts(&t, "{\"path\":"); jb_json_str(&t, target);
    jb_puts(&t, ",\"version\":"); jb_json_str(&t, version);
    jb_printf(&t, ",\"size\":%zu,\"offset\":%ld,\"text\":", size, offset);
    jb_json_str(&t, data);
    jb_printf(&t, ",\"truncated\":%s}", (size_t)offset + got < size ? "true" : "false");
    api_text(s, t.data ? t.data : "{}");
    return;
  }

  if (strcmp(method, "write") == 0) {
    const char *content = json_str(json_obj_get(args, "content"), NULL);
    if (!content) {
      api_fail(s, "bad_args", "content is required");
      return;
    }
    const char *ifv = json_str(json_obj_get(args, "ifVersion"), NULL);
    if (ifv && *ifv) {
      char current[64] = "";
      if (exists) file_version(&st, current, sizeof(current));
      if (strcmp(current, ifv) != 0) {
        api_fail(s, "stale", "file changed: version mismatch");
        return;
      }
    }
    const jval_t *cd = json_obj_get(args, "createDirs");
    if (!cd || json_bool(cd, 1) != 0) file_mkdirs(target);
    mode_t mode = 0600;
    if (exists) mode = st.mode;
    char tmp[PATH_MAX + 96];
    static unsigned long tmp_seq = 0;
    snprintf(tmp, sizeof(tmp), "%s.dshnc-%ld-%lu-%ld.tmp", target, (long)port_getpid(), ++tmp_seq, s->seq);
    FILE *f = port_fopen_new(tmp, mode ? mode : 0600);
    if (!f) {
      api_fail(s, "internal", strerror(errno));
      return;
    }
    port_fchmod_fd(port_fd(f), mode);
    size_t clen = strlen(content);
    if (fwrite(content, 1, clen, f) != clen) {
      fclose(f);
      port_unlink(tmp);
      api_fail(s, "internal", "write failed");
      return;
    }
    if (fclose(f) != 0) {
      port_unlink(tmp);
      api_fail(s, "internal", "close failed");
      return;
    }
    if (port_rename(tmp, target) != 0) {
      port_unlink(tmp);
      api_fail(s, "internal", strerror(errno));
      return;
    }
    if (port_stat(target, &st) != 0) {
      api_fail(s, "internal", "stat after write failed");
      return;
    }
    char version[64];
    file_version(&st, version, sizeof(version));
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 512);
    jb_puts(&t, "{\"path\":"); jb_json_str(&t, target);
    jb_puts(&t, ",\"version\":"); jb_json_str(&t, version);
    jb_printf(&t, ",\"bytes\":%zu}", clen);
    api_text(s, t.data ? t.data : "{}");
    return;
  }

  if (strcmp(method, "edit") == 0) {
    if (!exists) {
      api_fail(s, "not_found", "no such file");
      return;
    }
    const char *old_s = json_str(json_obj_get(args, "old"), NULL);
    const char *new_s = json_str(json_obj_get(args, "new"), NULL);
    if (!old_s || !*old_s || !new_s) {
      api_fail(s, "bad_args", "old and new are required");
      return;
    }
    char version[64];
    file_version(&st, version, sizeof(version));
    const char *ifv = json_str(json_obj_get(args, "ifVersion"), NULL);
    if (ifv && *ifv && strcmp(ifv, version) != 0) {
      api_fail(s, "stale", "file changed: version mismatch");
      return;
    }
    FILE *f = fopen(target, "rb");
    if (!f) {
      api_fail(s, "internal", strerror(errno));
      return;
    }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 0) {
      fclose(f);
      api_fail(s, "internal", "cannot size the file");
      return;
    }
    size_t cap = (size_t)fsz + 1;
    char *data = arena_alloc(&s->arena, cap);
    if (!data) {
      fclose(f);
      api_fail(s, "internal", "arena exhausted");
      return;
    }
    size_t len = fread(data, 1, (size_t)fsz, f);
    fclose(f);
    data[len] = '\0';
    int occurrences = 0;
    for (const char *q = data; (q = strstr(q, old_s)); q += strlen(old_s)) occurrences++;
    if (!occurrences) {
      api_fail(s, "not_found", "the string was not found");
      return;
    }
    int replace_all = json_bool(json_obj_get(args, "replaceAll"), 0);
    if (occurrences > 1 && !replace_all) {
      api_fail(s, "ambiguous_edit", "the string occurs more than once; be precise or set replaceAll");
      return;
    }
    size_t olen = strlen(old_s), nlen = strlen(new_s);
    size_t count = replace_all ? (size_t)occurrences : 1;
    size_t out_cap = len + count * nlen + 1;
    char *out = arena_alloc(&s->arena, out_cap);
    if (!out) {
      api_fail(s, "internal", "arena exhausted");
      return;
    }
    size_t w = 0, pos = 0;
    size_t done = 0;
    while (done < count) {
      const char *hit = strstr(data + pos, old_s);
      if (!hit) break;
      size_t before = (size_t)(hit - (data + pos));
      memcpy(out + w, data + pos, before);
      w += before;
      memcpy(out + w, new_s, nlen);
      w += nlen;
      pos += before + olen;
      done++;
    }
    memcpy(out + w, data + pos, len - pos);
    w += len - pos;
    out[w] = '\0';
    char tmp[PATH_MAX + 96];
    static unsigned long edit_seq = 0;
    snprintf(tmp, sizeof(tmp), "%s.dshnc-%ld-%lu-%ld.tmp", target, (long)port_getpid(), ++edit_seq, s->seq);
    unsigned fmode = st.mode;
    FILE *wf = port_fopen_new(tmp, fmode);
    if (!wf) {
      api_fail(s, "internal", strerror(errno));
      return;
    }
    port_fchmod_fd(port_fd(wf), fmode);
    if (fwrite(out, 1, w, wf) != w) {
      fclose(wf);
      port_unlink(tmp);
      api_fail(s, "internal", "write failed");
      return;
    }
    if (fclose(wf) != 0) {
      port_unlink(tmp);
      api_fail(s, "internal", "close failed");
      return;
    }
    if (port_rename(tmp, target) != 0) {
      port_unlink(tmp);
      api_fail(s, "internal", strerror(errno));
      return;
    }
    port_stat(target, &st);
    file_version(&st, version, sizeof(version));
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 512);
    jb_puts(&t, "{\"path\":"); jb_json_str(&t, target);
    jb_puts(&t, ",\"version\":"); jb_json_str(&t, version);
    jb_printf(&t, ",\"replaced\":%zu}", replace_all ? (size_t)occurrences : 1);
    api_text(s, t.data ? t.data : "{}");
    return;
  }

  if (strcmp(method, "list") == 0) {
    if (!exists) {
      api_fail(s, "not_found", "no such directory");
      return;
    }
    if (!st.is_dir) {
      api_fail(s, "bad_args", "this is a file, not a directory");
      return;
    }
    uv_fs_t sreq;
    int nentries = uv_fs_scandir(s->p->loop, &sreq, target, 0, NULL);
    if (nentries < 0) {
      api_fail(s, "internal", uv_strerror(nentries));
      uv_fs_req_cleanup(&sreq);
      return;
    }
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 1024);
    jb_puts(&t, "{\"path\":");
    jb_json_str(&t, target);
    jb_puts(&t, ",\"entries\":[");
    int first = 1;
    uv_dirent_t de;
    while (uv_fs_scandir_next(&sreq, &de) == 0) {
      if (strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) continue;
      char full[PATH_MAX];
      snprintf(full, sizeof(full), "%s/%s", target, de.name);
      port_stat_t es;
      int ok = port_stat(full, &es) == 0;
      if (!first) jb_puts(&t, ",");
      first = 0;
      jb_puts(&t, "{\"name\":");
      jb_json_str(&t, de.name);
      jb_puts(&t, ",\"type\":");
      jb_json_str(&t, ok && es.is_dir ? "dir" : "file");
      if (ok) {
        jb_printf(&t, ",\"size\":%lld,\"mtime\":%lld}", es.size, es.mtime_ms);
      } else {
        jb_puts(&t, ",\"size\":null,\"mtime\":null}");
      }
    }
    uv_fs_req_cleanup(&sreq);
    jb_puts(&t, "]}");
    api_text(s, t.data ? t.data : "{}");
    return;
  }

  if (strcmp(method, "stat") == 0) {
    if (!exists && (stat_errno == EACCES || stat_errno == EPERM)) {
      api_fail(s, "path_denied", "no access to the file");
      return;
    }
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 512);
    jb_puts(&t, "{\"path\":");
    jb_json_str(&t, target);
    if (!exists) {
      jb_puts(&t, ",\"exists\":false}");
    } else {
      char version[64];
      file_version(&st, version, sizeof(version));
      jb_printf(&t, ",\"exists\":true,\"type\":\"%s\",\"size\":%lld,\"mtime\":%lld,\"version\":",
                st.is_dir ? "dir" : "file", st.size, st.mtime_ms);
      jb_json_str(&t, version);
      jb_puts(&t, "}");
    }
    api_text(s, t.data ? t.data : "{}");
    return;
  }

  if (strcmp(method, "mkdir") == 0) {
    const char *name = json_str(json_obj_get(args, "name"), NULL);
    char dir[PATH_MAX];
    if (name && *name) snprintf(dir, sizeof(dir), "%s/%s", target, name);
    else snprintf(dir, sizeof(dir), "%s", target);
    if (strlen(dir) + strlen(target) > 0) {
      /* the final path must stay inside the roots too */
      char canon[PATH_MAX], err2[512] = "";
      canonical_path(dir, canon, sizeof(canon));
      if (assert_allowed(p, canon, 0, err2, sizeof(err2)) != 0) {
        api_fail(s, "path_denied", err2);
        return;
      }
      if (port_mkdirs(dir) != 0) {
        api_fail(s, "internal", strerror(errno));
        return;
      }
      const char *mode = json_str(json_obj_get(args, "mode"), NULL);
      if (mode && *mode) port_chmod(dir, (unsigned)strtol(mode, NULL, 8) & 0777);
      jbuf_t t;
      jb_init_arena(&t, &s->arena, 512);
      jb_puts(&t, "{\"path\":"); jb_json_str(&t, canon);
      jb_puts(&t, ",\"type\":\"dir\",\"created\":true}");
      api_text(s, t.data ? t.data : "{}");
      return;
    }
  }

  if (strcmp(method, "sha256") == 0) {
    if (!exists) {
      api_fail(s, "not_found", "no such file");
      return;
    }
    if (st.is_dir) {
      api_fail(s, "bad_args", "this is a directory");
      return;
    }
    FILE *f = fopen(target, "rb");
    if (!f) {
      api_fail(s, "internal", strerror(errno));
      return;
    }
    sha256_t ctx;
    sha256_init(&ctx);
    unsigned char chunk[64 * 1024];
    size_t n;
    unsigned long long total = 0;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
      sha256_update(&ctx, chunk, n);
      total += n;
    }
    fclose(f);
    unsigned char digest[32];
    sha256_final(&ctx, digest);
    char hex[65];
    sha256_hex(digest, hex);
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 512);
    jb_puts(&t, "{\"path\":");
    jb_json_str(&t, target);
    jb_puts(&t, ",\"sha256\":");
    jb_json_str(&t, hex);
    jb_printf(&t, ",\"size\":%llu}", total);
    api_text(s, t.data ? t.data : "{}");
    return;
  }

  api_fail(s, "unknown_method", "files: unknown method");
}

/* ── files-transfer: one HTTP request per file ───────────────────────── */

/* `mode` is an octal string ("0644", "755"): anything else is a mistake, not
   a silent chmod 0. Returns 0 and the masked mode, or -1. */
static int transfer_mode_parse(const char *text, unsigned *out) {
  if (!text || !*text) return -1;
  size_t n = strlen(text);
  if (n > 4) return -1;
  unsigned v = 0;
  for (size_t i = 0; i < n; i++) {
    if (text[i] < '0' || text[i] > '7') return -1;
    v = v * 8 + (unsigned)(text[i] - '0');
  }
  if (v > 0777) return -1;
  *out = v;
  return 0;
}

static void transfer_fail_from_body(slot_t *s, long status, const char *body, size_t len, const char *err) {
  char code[64];
  char message[512];
  if (err) {
    snprintf(code, sizeof(code), "transfer_failed");
    snprintf(message, sizeof(message), "transfer failed: %s", err);
  } else {
    snprintf(code, sizeof(code), "http_%ld", status);
    message[0] = '\0';
    if (body && len) {
      arena_t a;
      if (arena_init_plain(&a, 8192)) {
        char *text = arena_alloc(&a, len + 1);
        if (text) {
          memcpy(text, body, len);
          text[len] = '\0';
          const char *perr = NULL;
          jval_t *root = json_parse(&a, text, &perr);
          if (root) {
            const char *c = json_str(json_obj_get(root, "code"), NULL);
            const char *m = json_str(json_obj_get(root, "message"), NULL);
            if (c) snprintf(code, sizeof(code), "%s", c);
            if (m) snprintf(message, sizeof(message), "%s", m);
          }
        }
        arena_destroy(&a);
      }
    }
    if (!message[0]) snprintf(message, sizeof(message), "the server refused (%ld)", status);
  }
  log_warn("transfer: %s: %s", code, message);
  api_fail(s, code, message);
}

static void on_transfer_done(curlu_req_t *req, long status, const char *body, size_t len,
                             const char *error, void *ud);

static void handle_transfer(proto_t *p, slot_t *s, const jval_t *cmd) {
  const char *method = json_str(json_obj_get(cmd, "method"), "");
  const jval_t *args = json_obj_get(cmd, "args");
  const char *path = json_str(json_obj_get(args, "path"), NULL);
  char target[PATH_MAX], err[512] = "";
  if (file_target(p, path, target, sizeof(target), err, sizeof(err)) != 0) {
    api_fail(s, "path_denied", err);
    return;
  }
  const char *mode = json_str(json_obj_get(args, "mode"), NULL);
  snprintf(s->transfer_target, sizeof(s->transfer_target), "%s", target);
  if (mode && *mode) {
    unsigned mv = 0;
    if (transfer_mode_parse(mode, &mv) != 0) {
      api_fail(s, "bad_args", "mode must be an octal string like \"0644\"");
      return;
    }
    snprintf(s->transfer_mode, sizeof(s->transfer_mode), "%03o", mv);
  }

  char url[1400];
  if (strcmp(method, "copyFromDevice") == 0) {
    port_stat_t st;
    if (port_stat(target, &st) != 0) {
      api_fail(s, "not_found", "no such file");
      return;
    }
    if (st.is_dir) {
      api_fail(s, "bad_args", "this is a directory");
      return;
    }
    FILE *f = fopen(target, "rb");
    if (!f) {
      api_fail(s, "internal", strerror(errno));
      return;
    }
    s->is_transfer = 1;
    s->transfer_file = f;
    s->transfer_size = (size_t)st.size;
    char q[128];
    snprintf(q, sizeof(q), "/v1/upload-file?seq=%ld", s->seq);
    url_join(url, sizeof(url), p->app->cfg.server, q);
    char modebuf[32];
    if (s->transfer_mode[0]) snprintf(modebuf, sizeof(modebuf), "%s", s->transfer_mode);
    else snprintf(modebuf, sizeof(modebuf), "%o", (unsigned)(st.mode));
    log_info("command seq=%ld: copyFromDevice %s (%zu bytes)", s->seq, target, s->transfer_size);
    if (!curlu_upload(p->net, url, p->app->cfg.token, f, s->transfer_size, modebuf, on_transfer_done, s)) {
      fclose(f);
      s->transfer_file = NULL;
      api_fail(s, "transfer_failed", "cannot start the upload");
    }
    return;
  }
  if (strcmp(method, "copyToDevice") == 0) {
    snprintf(s->transfer_part, sizeof(s->transfer_part), "%s.inprogress", target);
    file_mkdirs(s->transfer_part);
    port_unlink(s->transfer_part);
    FILE *f = port_fopen_new(s->transfer_part, 0600);
    if (!f) {
      api_fail(s, "internal", strerror(errno));
      return;
    }
    s->is_transfer = 2;
    s->transfer_file = f;
    char q[128];
    snprintf(q, sizeof(q), "/v1/download-file?seq=%ld", s->seq);
    url_join(url, sizeof(url), p->app->cfg.server, q);
    log_info("command seq=%ld: copyToDevice %s", s->seq, target);
    if (!curlu_download(p->net, url, p->app->cfg.token, f, on_transfer_done, s)) {
      fclose(f);
      s->transfer_file = NULL;
      port_unlink(s->transfer_part);
      api_fail(s, "transfer_failed", "cannot start the download");
    }
    return;
  }
  api_fail(s, "unknown_method", "files: unknown method");
}

static void on_transfer_done(curlu_req_t *req, long status, const char *body, size_t len,
                             const char *error, void *ud) {
  slot_t *s = ud;
  proto_t *p = s->p;
  s->transfer_file = NULL; /* closed by the transport */
  if (error) {
    if (s->is_transfer == 2 && s->transfer_part[0]) port_unlink(s->transfer_part);
    transfer_fail_from_body(s, 0, NULL, 0, error);
    return;
  }
  if (status != 200) {
    if (s->is_transfer == 2 && s->transfer_part[0]) port_unlink(s->transfer_part);
    transfer_fail_from_body(s, status, body, len, NULL);
    return;
  }
  char hash[65];
  curlu_req_hash(req, hash, sizeof(hash));
  if (s->is_transfer == 1) {
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 512);
    jb_puts(&t, "{\"path\":"); jb_json_str(&t, s->transfer_target);
    jb_printf(&t, ",\"bytes\":%zu,\"sha256\":", s->transfer_size);
    jb_json_str(&t, hash);
    jb_puts(&t, "}");
    if (t.oom) api_fail(s, "internal", "arena exhausted");
    else api_text(s, t.data);
    return;
  }
  /* download: verify the hash the server named, then move into place */
  char expected[65];
  curlu_req_x_sha256(req, expected, sizeof(expected));
  if (expected[0] && strcmp(expected, hash) != 0) {
    port_unlink(s->transfer_part);
    char msg[256];
    snprintf(msg, sizeof(msg), "sha256 mismatch: expected %s, got %s", expected, hash);
    api_fail(s, "hash_mismatch", msg);
    return;
  }
  port_stat_t st;
  if (port_stat(s->transfer_part, &st) != 0) {
    api_fail(s, "internal", "the downloaded file disappeared");
    return;
  }
  unsigned fmode = 0600;
  port_stat_t existing;
  if (port_stat(s->transfer_target, &existing) == 0) fmode = existing.mode & 0777;
  if (s->transfer_mode[0]) {
    unsigned mv = 0;
    if (transfer_mode_parse(s->transfer_mode, &mv) == 0) fmode = mv;
  }
  port_chmod(s->transfer_part, fmode);
  if (port_rename(s->transfer_part, s->transfer_target) != 0) {
    port_unlink(s->transfer_part);
    api_fail(s, "internal", strerror(errno));
    return;
  }
  char abs[PATH_MAX];
  snprintf(abs, sizeof(abs), "%s", s->transfer_target);
  jbuf_t t;
  jb_init_arena(&t, &s->arena, 512);
  jb_puts(&t, "{\"path\":"); jb_json_str(&t, abs);
  jb_printf(&t, ",\"bytes\":%lld,\"sha256\":", st.size);
  jb_json_str(&t, hash);
  jb_puts(&t, "}");
  if (t.oom) api_fail(s, "internal", "arena exhausted");
  else api_text(s, t.data);
  (void)p;
}

/* ── pipeFromDevice / pipeToDevice: live streams ─────────────────────── */

#define PIPE_RING (64 * 1024)

static void pipe_try_finish(slot_t *s);
static void pipe_spawn(slot_t *s, int dir);
static void pipe_drain_stdin(slot_t *s);
static void on_pipe_data(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf);
static void on_pipe_transfer_done(curlu_req_t *req, long status, const char *body, size_t len,
                                  const char *error, void *ud);

static void pipe_stderr_append(slot_t *s, const char *data, size_t n) {
  if (n >= sizeof(s->pipe_stderr)) {
    data += n - (sizeof(s->pipe_stderr) - 1);
    n = sizeof(s->pipe_stderr) - 1;
    s->pipe_stderr_len = 0;
  }
  if (s->pipe_stderr_len + n > sizeof(s->pipe_stderr)) {
    size_t drop = s->pipe_stderr_len + n - sizeof(s->pipe_stderr);
    memmove(s->pipe_stderr, s->pipe_stderr + drop, s->pipe_stderr_len - drop);
    s->pipe_stderr_len -= drop;
  }
  memcpy(s->pipe_stderr + s->pipe_stderr_len, data, n);
  s->pipe_stderr_len += n;
  s->pipe_stderr[s->pipe_stderr_len] = '\0';
}

static void on_pipe_alloc(uv_handle_t *h, size_t suggested, uv_buf_t *buf) {
  (void)suggested;
  slot_t *s = h->data;
  if (h == (uv_handle_t *)&s->out_pipe) {
    buf->base = s->rd_out;
    buf->len = sizeof(s->rd_out);
  } else {
    buf->base = s->rd_err;
    buf->len = sizeof(s->rd_err);
  }
}

/* Producer for the upload: the child's stdout, through the ring. The ring is
   small and libcurl is paused when it has nothing to take — the data never
   accumulates anywhere except these 64 KiB. */
static long pipe_prod_read(void *ud, char *buf, size_t cap) {
  slot_t *s = ud;
  if (s->pipe_ring_len > 0) {
    size_t n = s->pipe_ring_len < cap ? s->pipe_ring_len : cap;
    memcpy(buf, s->pipe_ring, n);
    s->pipe_ring_len -= n;
    if (s->pipe_ring_len) memmove(s->pipe_ring, s->pipe_ring + n, s->pipe_ring_len);
    if (s->pipe_out_stopped && s->out_open && !s->out_closed &&
        s->pipe_ring_cap - s->pipe_ring_len >= 8192) {
      s->pipe_out_stopped = 0;
      uv_read_start((uv_stream_t *)&s->out_pipe, on_pipe_alloc, on_pipe_data);
    }
    return (long)n;
  }
  if (s->out_closed) return 0; /* EOF of the child's stdout */
  return -1;                   /* nothing now: libcurl pauses until more arrives */
}

/* Consumer for the download: the ring, then the child's stdin. */
static long pipe_sink_write(void *ud, const char *data, size_t len) {
  slot_t *s = ud;
  if (s->pipe_stdin_broken || !s->pipe_stdin_open) {
    /* nobody reads it, but it is still counted: it went through the node */
    s->pipe_bytes += len;
    return (long)len;
  }
  if (s->pipe_ring_cap - s->pipe_ring_len < len) return -1; /* pause: libcurl will resend this chunk */
  memcpy(s->pipe_ring + s->pipe_ring_len, data, len);
  s->pipe_ring_len += len;
  s->pipe_bytes += len;
  pipe_drain_stdin(s);
  return (long)len;
}

static void on_stdin_write_done(uv_write_t *req, int status) {
  slot_t *s = req->data;
  s->pipe_write_busy = 0;
  if (status < 0) {
    /* the command closed its stdin: that is its right (a sink that stops early) */
    s->pipe_stdin_broken = 1;
    s->pipe_ring_len = 0;
    if (s->pipe_stdin_open) {
      s->pipe_stdin_open = 0;
      if (s->in_open) {
        s->in_open = 0;
        uv_close((uv_handle_t *)&s->in_pipe, on_slot_handle_closed);
      }
    }
    if (s->pipe_req) curlu_req_resume(s->pipe_req);
    return;
  }
  if (s->pipe_ring_len >= s->pipe_write_len) {
    s->pipe_ring_len -= s->pipe_write_len;
    if (s->pipe_ring_len) memmove(s->pipe_ring, s->pipe_ring + s->pipe_write_len, s->pipe_ring_len);
  } else {
    s->pipe_ring_len = 0;
  }
  if (s->pipe_req && s->pipe_ring_cap - s->pipe_ring_len >= PIPE_RING / 2) curlu_req_resume(s->pipe_req);
  pipe_drain_stdin(s);
}

static void pipe_drain_stdin(slot_t *s) {
  if (s->pipe_write_busy) return;
  if (s->pipe_ring_len > 0 && s->pipe_stdin_open) {
    s->pipe_write_len = s->pipe_ring_len;
    uv_buf_t b = uv_buf_init(s->pipe_ring, (unsigned int)s->pipe_write_len);
    s->pipe_write_req.data = s;
    s->pipe_write_busy = 1;
    if (uv_write(&s->pipe_write_req, (uv_stream_t *)&s->in_pipe, &b, 1, on_stdin_write_done) != 0) {
      s->pipe_write_busy = 0;
      s->pipe_stdin_broken = 1;
    }
    return;
  }
  if (s->pipe_ring_len == 0 && s->pipe_xfer_done && s->pipe_stdin_open) {
    /* the stream ended: the command sees EOF on its stdin */
    s->pipe_stdin_open = 0;
    if (s->in_open) {
      s->in_open = 0;
      uv_close((uv_handle_t *)&s->in_pipe, on_slot_handle_closed);
    }
  }
}

static void on_pipe_data(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
  slot_t *s = stream->data;
  if (nread > 0) {
    if (stream == (uv_stream_t *)&s->err_pipe) {
      pipe_stderr_append(s, buf->base, (size_t)nread);
      return;
    }
    size_t room = s->pipe_ring_cap - s->pipe_ring_len;
    size_t n = (size_t)nread <= room ? (size_t)nread : room;
    memcpy(s->pipe_ring + s->pipe_ring_len, buf->base, n);
    s->pipe_ring_len += n;
    s->pipe_bytes += n;
    /* the child produced more than the server took: stop reading it until the
       ring drains (the read chunk is 4 KiB and we stop with 8 KiB to spare) */
    if (s->pipe_ring_cap - s->pipe_ring_len < 8192 && s->out_open && !s->out_closed) {
      uv_read_stop(stream);
      s->pipe_out_stopped = 1;
    }
    if (s->pipe_req) curlu_req_resume(s->pipe_req);
    return;
  }
  if (nread < 0) {
    uv_read_stop(stream);
    if (stream == (uv_stream_t *)&s->out_pipe) {
      s->out_closed = 1;
      if (s->out_open) { s->out_open = 0; uv_close((uv_handle_t *)&s->out_pipe, on_slot_handle_closed); }
    } else {
      s->err_closed = 1;
      if (s->err_open) { s->err_open = 0; uv_close((uv_handle_t *)&s->err_pipe, on_slot_handle_closed); }
    }
    if (s->pipe_req) curlu_req_resume(s->pipe_req);
    pipe_try_finish(s);
  }
}

static void on_pipe_exit(uv_process_t *proc, int64_t exit_status, int term_signal) {
  slot_t *s = proc->data;
  s->proc_exited = 1;
  s->exit_status = (int)exit_status;
  s->term_signal = term_signal;
  if (s->proc_open) {
    s->proc_open = 0;
    uv_close((uv_handle_t *)proc, on_slot_handle_closed);
  }
  pipe_try_finish(s);
}

static void on_pipe_timeout(uv_timer_t *timer) {
  slot_t *s = timer->data;
  if (s->proc_exited || !s->proc_open) return;
  s->pipe_timed_out = 1;
  s->timed_out = 1;
  log_warn("pipe seq=%ld: timeout — killing the process", s->seq);
  slot_kill(s, SIGKILL);
}

static void pipe_verdict(slot_t *s, char *code, size_t csz, char *message, size_t msz) {
  code[0] = '\0';
  message[0] = '\0';
  char detail[4300];
  detail[0] = '\0';
  if (s->pipe_stderr_len) {
    size_t n = s->pipe_stderr_len;
    while (n > 0 && (s->pipe_stderr[n - 1] == '\n' || s->pipe_stderr[n - 1] == ' ' ||
                     s->pipe_stderr[n - 1] == '\r' || s->pipe_stderr[n - 1] == '\t')) n--;
    snprintf(detail, sizeof(detail), "\n[stderr] %.*s", (int)n, s->pipe_stderr);
  }
  if (s->pipe_timed_out) {
    snprintf(code, csz, "timeout");
    snprintf(message, msz, "the command did not finish in time%s", detail);
  } else if (s->term_signal) {
    snprintf(code, csz, "killed_by_signal");
    snprintf(message, msz, "the process was killed by signal %d%s", s->term_signal, detail);
  } else if (s->exit_status != 0) {
    snprintf(code, csz, "exit_nonzero");
    snprintf(message, msz, "exit code %d%s", s->exit_status, detail);
  }
}

static void pipe_report(slot_t *s, const char *code, const char *message, int stopped_by_sink) {
  jbuf_t b;
  jb_init_arena(&b, &s->arena, 1024);
  int ok = !code || !*code;
  jb_puts(&b, "{\"ok\":");
  jb_puts(&b, ok ? "true" : "false");
  if (!ok) {
    jb_puts(&b, ",\"code\":"); jb_json_str(&b, code);
    jb_puts(&b, ",\"message\":"); jb_json_str(&b, message);
  }
  if (s->is_pipe == 1) {
    char pending[600];
    snprintf(pending, sizeof(pending), "%s.inprogress", s->pipe_host_path);
    jb_puts(&b, ",\"pendingPath\":"); jb_json_str(&b, pending);
  }
  jb_puts(&b, ",\"results\":[{\"type\":\"text\",\"text\":");
  jbuf_t payload;
  jb_init_arena(&payload, &s->arena, 256);
  jb_printf(&payload, "{\"bytes\":%llu,\"exitCode\":", s->pipe_bytes);
  if (s->term_signal || s->pipe_timed_out) jb_puts(&payload, "null");
  else jb_printf(&payload, "%d", s->exit_status);
  jb_puts(&payload, ",\"stderr\":"); jb_json_str(&payload, s->pipe_stderr);
  if (stopped_by_sink) jb_puts(&payload, ",\"stoppedBySink\":true");
  jb_puts(&payload, "}");
  jb_json_str(&b, payload.data ? payload.data : "{}");
  jb_puts(&b, "}]}");
  if (b.oom) {
    static const char m[] = "{\"ok\":false,\"code\":\"internal\",\"message\":\"out of memory\"}";
    slot_answer_static(s, m);
    return;
  }
  slot_answer_arena(s, b.data);
}

static void pipe_try_finish(slot_t *s) {
  if (!s->is_pipe) return;
  if (s->done) return;
  if (!s->proc_exited || !s->err_closed) return;
  if (s->is_pipe == 1 && !s->out_closed) return;
  if (!s->pipe_xfer_done) return;
  s->done = 1;
  if (s->timer_open) {
    uv_timer_stop(&s->timer);
    s->timer_started = 0;
  }
  if (s->pipe_sandbox_unavailable) {
    pipe_report(s, "sandbox_unavailable", "this platform has no sandbox: only mode full can run", 0);
    return;
  }
  if (s->pipe_xfer_failed) {
    pipe_report(s, "transfer_failed", "the stream did not reach its end", 0);
    return;
  }
  if (s->pipe_xfer_status != 200) {
    char code[64], msg[256];
    snprintf(code, sizeof(code), "http_%ld", s->pipe_xfer_status);
    snprintf(msg, sizeof(msg), "the server refused (%ld)", s->pipe_xfer_status);
    pipe_report(s, code, msg, 0);
    return;
  }
  char code[64], message[4600];
  pipe_verdict(s, code, sizeof(code), message, sizeof(message));
  int stopped = (s->is_pipe == 2 && !code[0] && s->pipe_bytes == 0);
  pipe_report(s, code, message, stopped);
}

static void on_pipe_transfer_done(curlu_req_t *req, long status, const char *body, size_t len,
                                  const char *error, void *ud) {
  slot_t *s = ud;
  (void)req;
  (void)body;
  (void)len;
  s->pipe_req = NULL;
  s->pipe_xfer_done = 1;
  s->pipe_xfer_status = status;
  if (error) s->pipe_xfer_failed = 1;
  if (error || status != 200) {
    /* the server refused or the link broke: there is nobody to stream to/from */
    if (s->proc_open && !s->proc_exited) slot_kill(s, SIGKILL);
    if (s->is_pipe == 2) pipe_drain_stdin(s);
  } else if (s->is_pipe == 2) {
    pipe_drain_stdin(s);
  }
  pipe_try_finish(s);
}

static void pipe_spawn(slot_t *s, int dir) {
  proto_t *p = s->p;
  uv_loop_t *loop = p->loop;
  /* the sandbox applies to pipes too: same profile as exec */
  int sandboxed = s->sandbox_mode[0] && strcmp(s->sandbox_mode, "full") != 0;
  if (sandboxed && !port_sandbox_supported()) {
    s->pipe_sandbox_unavailable = 1;
    s->proc_exited = 1;
    s->err_closed = 1;
    s->out_closed = 1;
    s->exit_status = 127;
    pipe_try_finish(s);
    return;
  }
  char roots_p[17][1024];
  int rp = 0;
  if (sandboxed && strcmp(s->sandbox_mode, "rw") == 0) collect_write_roots(p, roots_p, 17, &rp);
  int cap = 16 + rp * 3 + 12;
  char **argv = arena_alloc(&s->arena, sizeof(char *) * (size_t)cap);
  if (!argv) {
    s->proc_exited = 1;
    s->err_closed = 1;
    s->out_closed = 1;
    s->exit_status = 127;
    pipe_try_finish(s);
    return;
  }
  int ac = 0;
  char bwrap_cwd[PATH_MAX] = "";
  if (sandboxed) {
    static const char *pre[] = {
      "bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--unshare-pid", "--unshare-net",
      "--proc", "/proc", "--die-with-parent"
    };
    for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++) argv[ac++] = (char *)pre[i];
    if (strcmp(s->sandbox_mode, "rw") == 0) {
      argv[ac++] = (char *)"--tmpfs";
      argv[ac++] = (char *)"/tmp";
      for (int i = 0; i < rp && ac + 3 < cap; i++) {
        char *r = arena_strdup(&s->arena, roots_p[i]);
        if (!r) continue;
        argv[ac++] = (char *)"--bind";
        argv[ac++] = r;
        argv[ac++] = r;
      }
    }
    if (s->has_cwd) {
      argv[ac++] = (char *)"--chdir";
      snprintf(bwrap_cwd, sizeof(bwrap_cwd), "%s", s->cwd);
      argv[ac++] = bwrap_cwd;
    }
    argv[ac++] = (char *)"--";
  }
  const char *shell[6];
  int shell_n = port_shell_argv(s->command, shell);
  for (int k = 0; k < shell_n; k++) argv[ac++] = (char *)shell[k];
  argv[ac] = NULL;
  uv_process_options_t opts;
  memset(&opts, 0, sizeof(opts));
  opts.file = argv[0];
  opts.args = argv;
  opts.exit_cb = on_pipe_exit;
  opts.flags = UV_PROCESS_DETACHED;
  if (s->has_cwd && !sandboxed) opts.cwd = s->cwd;
  opts.env = slot_env_build(s, NULL, 0);
  uv_stdio_container_t stdio[3];
  memset(stdio, 0, sizeof(stdio));
  stdio[0].flags = UV_IGNORE;
  if (dir == 2) {
    stdio[0].flags = UV_CREATE_PIPE | UV_READABLE_PIPE;
    stdio[0].data.stream = (uv_stream_t *)&s->in_pipe;
  }
  if (dir == 1) {
    stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[1].data.stream = (uv_stream_t *)&s->out_pipe;
  } else {
    stdio[1].flags = UV_IGNORE;
  }
  stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[2].data.stream = (uv_stream_t *)&s->err_pipe;
  opts.stdio = stdio;
  opts.stdio_count = 3;

  uv_timer_init(loop, &s->timer);
  s->timer.data = s;
  s->timer_open = 1;
  s->open_handles++;
  if (dir == 1) {
    uv_pipe_init(loop, &s->out_pipe, 0);
    s->out_pipe.data = s;
    s->out_open = 1;
    s->open_handles++;
  } else {
    s->out_closed = 1;
    uv_pipe_init(loop, &s->in_pipe, 0);
    s->in_pipe.data = s;
    s->in_open = 1;
    s->open_handles++;
    s->pipe_stdin_open = 1;
  }
  uv_pipe_init(loop, &s->err_pipe, 0);
  s->err_pipe.data = s;
  s->err_open = 1;
  s->open_handles++;

  int rc = uv_spawn(loop, &s->proc, &opts);
  if (rc != 0) {
    log_warn("pipe seq=%ld: cannot spawn: %s", s->seq, uv_strerror(rc));
    if (sandboxed) s->pipe_sandbox_unavailable = 1;
    s->proc_exited = 1;
    s->err_closed = 1;
    s->out_closed = 1;
    s->exit_status = 127;
    s->pipe_stdin_open = 0;
    pipe_try_finish(s);
    return;
  }
  s->proc.data = s;
  s->proc_open = 1;
  s->open_handles++;
  uv_read_start((uv_stream_t *)&s->err_pipe, on_pipe_alloc, on_pipe_data);
  if (dir == 1) uv_read_start((uv_stream_t *)&s->out_pipe, on_pipe_alloc, on_pipe_data);
  if (s->timeout_ms > 0) {
    uv_timer_start(&s->timer, on_pipe_timeout, (uint64_t)s->timeout_ms, 0);
    s->timer_started = 1;
  }
}

static void handle_pipe(proto_t *p, slot_t *s, const jval_t *cmd, int dir) {
  const jval_t *args = json_obj_get(cmd, "args");
  const char *command = json_str(json_obj_get(args, "command"), NULL);
  const char *host_path = json_str(json_obj_get(args, "hostPath"), NULL);
  if (!command || !*command) {
    api_fail(s, "bad_args", "command is required");
    return;
  }
  if (!host_path || !*host_path) {
    api_fail(s, "bad_args", dir == 1 ? "hostPath is required: where to put the output on the host"
                                     : "hostPath is required: where to take the data on the host");
    return;
  }
  s->is_pipe = dir;
  snprintf(s->sandbox_mode, sizeof(s->sandbox_mode), "%s", effective_sandbox_mode(p, cmd));
  snprintf(s->pipe_host_path, sizeof(s->pipe_host_path), "%s", host_path);
  s->command = arena_strdup(&s->arena, command);
  const char *cwd = json_str(json_obj_get(args, "cwd"), NULL);
  if (cwd && *cwd) {
    s->cwd = arena_strdup(&s->arena, cwd);
    s->has_cwd = 1;
  } else {
    const char *sess = json_str(json_obj_get(cmd, "session"), NULL);
    if (sess && *sess) {
      char derr[512] = "";
      const char *scode = NULL;
      char sbuf[PATH_MAX];
      if (session_dir(p, sess, 1, sbuf, sizeof(sbuf), derr, sizeof(derr), &scode) != 0) {
        api_fail(s, scode ? scode : "workdir_invalid", derr);
        return;
      }
      s->cwd = arena_strdup(&s->arena, sbuf);
      s->has_cwd = s->cwd != NULL;
    }
  }
  s->timeout_ms = 0;
  const jval_t *tms = json_obj_get(args, "timeoutMs");
  const jval_t *ts = json_obj_get(args, "timeout");
  if (tms && tms->type == J_NUM && tms->num > 0) s->timeout_ms = (int)(tms->num + 0.5);
  else if (ts && ts->type == J_NUM && ts->num > 0) s->timeout_ms = (int)(ts->num * 1000.0 + 0.5);
  if (!s->command) {
    api_fail(s, "internal", "out of memory");
    return;
  }
  s->pipe_ring = arena_alloc(&s->arena, PIPE_RING);
  if (!s->pipe_ring) {
    api_fail(s, "internal", "arena exhausted");
    return;
  }
  s->pipe_ring_cap = PIPE_RING;

  char url[1400], q[128];
  if (dir == 1) {
    /* pipeFromDevice: the child's stdout streams into the request body */
    snprintf(q, sizeof(q), "/v1/upload-file?seq=%ld", s->seq);
    url_join(url, sizeof(url), p->app->cfg.server, q);
    log_info("command seq=%ld: pipeFromDevice (timeout=%d ms)", s->seq, s->timeout_ms);
    s->pipe_req = curlu_upload_stream(p->net, url, p->app->cfg.token, pipe_prod_read, s,
                                      on_pipe_transfer_done, s);
    if (!s->pipe_req) {
      api_fail(s, "transfer_failed", "cannot start the upload");
      return;
    }
    pipe_spawn(s, 1);
    return;
  }
  /* pipeToDevice: the response body streams into the child's stdin */
  snprintf(q, sizeof(q), "/v1/download-file?seq=%ld", s->seq);
  url_join(url, sizeof(url), p->app->cfg.server, q);
  log_info("command seq=%ld: pipeToDevice (timeout=%d ms)", s->seq, s->timeout_ms);
  s->pipe_req = curlu_download_stream(p->net, url, p->app->cfg.token, pipe_sink_write, s,
                                      on_pipe_transfer_done, s);
  if (!s->pipe_req) {
    api_fail(s, "transfer_failed", "cannot start the download");
    return;
  }
  pipe_spawn(s, 2);
}

/* ── job: long running processes with an output ring ─────────────────── */

static long long wall_ms(void) {
  return port_now_ms();
}

static const char *signal_name(int sig) {
  switch (sig) {
    case 1: return "SIGHUP";
    case 2: return "SIGINT";
    case 3: return "SIGQUIT";
    case 6: return "SIGABRT";
    case 9: return "SIGKILL";
    case 11: return "SIGSEGV";
    case 13: return "SIGPIPE";
    case 14: return "SIGALRM";
    case 15: return "SIGTERM";
    default: return NULL;
  }
}

static const char *job_enforcement(const job_t *j) {
  return (j->sandbox_mode[0] && strcmp(j->sandbox_mode, "full") != 0) ? "bwrap" : "none";
}

static const char *job_status_name(int status) {
  switch (status) {
    case JOB_RUNNING: return "running";
    case JOB_STOPPING: return "stopping";
    case JOB_COMPLETED: return "completed";
    case JOB_KILLED: return "killed";
    case JOB_FAILED: return "failed";
    default: return "unknown";
  }
}

static void job_ring_evict(job_t *j, size_t need) {
  size_t cap = (size_t)JOB_RING * 2;
  while (j->ring_len + need > cap && j->ring_len >= 5) {
    unsigned char *h = (unsigned char *)j->ring;
    size_t sz = ((size_t)h[0] << 24) | ((size_t)h[1] << 16) | ((size_t)h[2] << 8) | h[3];
    size_t frame = 5 + sz;
    if (frame > j->ring_len) {
      j->ring_len = 0;
      j->ring_payload = 0;
      break;
    }
    memmove(j->ring, j->ring + frame, j->ring_len - frame);
    j->ring_len -= frame;
    j->ring_payload -= sz;
  }
}

static void job_ring_append(job_t *j, char tag, const char *data, size_t n) {
  size_t cap = (size_t)JOB_RING * 2;
  if (!j->ring || !n) return;
  if (n > cap - 5) {
    data += n - (cap - 5);
    n = cap - 5;
  }
  job_ring_evict(j, 5 + n);
  unsigned char *h = (unsigned char *)(j->ring + j->ring_len);
  h[0] = (unsigned char)((n >> 24) & 0xff);
  h[1] = (unsigned char)((n >> 16) & 0xff);
  h[2] = (unsigned char)((n >> 8) & 0xff);
  h[3] = (unsigned char)(n & 0xff);
  h[4] = (unsigned char)tag;
  memcpy(j->ring + j->ring_len + 5, data, n);
  j->ring_len += 5 + n;
  j->ring_payload += n;
  j->total += n;
}

static void on_job_handle_closed(uv_handle_t *h) {
  job_t *j = h->data;
  if (j->closing_handles > 0) j->closing_handles--;
}

static void job_close_handles(job_t *j) {
  if (j->timer_open) {
    j->timer_open = 0;
    uv_timer_stop(&j->timer);
    j->closing_handles++;
    uv_close((uv_handle_t *)&j->timer, on_job_handle_closed);
  }
  if (j->out_open) {
    j->out_open = 0;
    j->closing_handles++;
    uv_close((uv_handle_t *)&j->out_pipe, on_job_handle_closed);
  }
  if (j->err_open) {
    j->err_open = 0;
    j->closing_handles++;
    uv_close((uv_handle_t *)&j->err_pipe, on_job_handle_closed);
  }
  if (j->proc_open) {
    j->proc_open = 0;
    j->closing_handles++;
    uv_close((uv_handle_t *)&j->proc, on_job_handle_closed);
  }
}

static void job_kill(job_t *j, int sig);
static void on_job_handle_closed(uv_handle_t *h);

static void on_job_timer(uv_timer_t *timer) {
  job_t *j = timer->data;
  if (j->status == JOB_RUNNING) job_kill(j, SIGKILL);
}

static void on_job_alloc(uv_handle_t *h, size_t suggested, uv_buf_t *buf) {
  (void)suggested;
  job_t *j = h->data;
  if (h == (uv_handle_t *)&j->out_pipe) {
    buf->base = j->rd_out;
    buf->len = sizeof(j->rd_out);
  } else {
    buf->base = j->rd_err;
    buf->len = sizeof(j->rd_err);
  }
}

static void on_job_pipe(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
  job_t *j = stream->data;
  if (nread > 0) {
    job_ring_append(j, stream == (uv_stream_t *)&j->out_pipe ? 'o' : 'e', buf->base, (size_t)nread);
    return;
  }
  if (nread < 0) {
    uv_read_stop(stream);
    if (stream == (uv_stream_t *)&j->out_pipe) {
      j->out_closed = 1;
      if (j->out_open) { j->out_open = 0; j->closing_handles++; uv_close((uv_handle_t *)&j->out_pipe, on_job_handle_closed); }
    } else {
      j->err_closed = 1;
      if (j->err_open) { j->err_open = 0; j->closing_handles++; uv_close((uv_handle_t *)&j->err_pipe, on_job_handle_closed); }
    }
  }
}

static void on_job_exit(uv_process_t *proc, int64_t exit_status, int term_signal) {
  job_t *j = proc->data;
  j->proc_exited = 1;
  j->exit_code = (int)exit_status;
  j->exit_signal = term_signal;
  j->ended_ms = wall_ms();
  if (j->status == JOB_STOPPING) j->status = JOB_KILLED;
  else if (j->status != JOB_FAILED) j->status = JOB_COMPLETED;
  if (j->timer_open) {
    uv_timer_stop(&j->timer);
    j->timer_open = 0;
    j->closing_handles++;
    uv_close((uv_handle_t *)&j->timer, on_job_handle_closed);
  }
  if (j->proc_open) {
    j->proc_open = 0;
    j->closing_handles++;
    uv_close((uv_handle_t *)&j->proc, on_job_handle_closed);
  }
}

static void job_kill(job_t *j, int sig) {
  if (!j->proc_open || j->proc.pid <= 0) return;
#ifndef _WIN32
  kill((pid_t)(-j->proc.pid), sig);
#else
  uv_process_kill(&j->proc, sig);
#endif
}

static job_t *job_find(proto_t *p, const char *id) {
  if (!id) return NULL;
  for (int i = 0; i < MAX_JOBS; i++) {
    if (p->jobs[i].used && strcmp(p->jobs[i].id, id) == 0) return &p->jobs[i];
  }
  return NULL;
}

static int job_count_running(proto_t *p) {
  int n = 0;
  for (int i = 0; i < MAX_JOBS; i++) {
    if (p->jobs[i].used && (p->jobs[i].status == JOB_RUNNING || p->jobs[i].status == JOB_STOPPING)) n++;
  }
  return n;
}

static job_t *job_slot_free(proto_t *p) {
  /* a free slot, or the oldest finished one */
  job_t *oldest = NULL;
  for (int i = 0; i < MAX_JOBS; i++) {
    job_t *j = &p->jobs[i];
    if (j->closing_handles > 0) continue;
    if (!j->used) return j;
    if (j->status != JOB_RUNNING && j->status != JOB_STOPPING) {
      if (!oldest || j->ended_ms < oldest->ended_ms) oldest = j;
    }
  }
  return oldest;
}

static void handle_job(proto_t *p, slot_t *s, const jval_t *cmd) {
  const char *method = json_str(json_obj_get(cmd, "method"), "");
  const jval_t *args = json_obj_get(cmd, "args");
  if (strcmp(method, "start") == 0) {
    const char *command = json_str(json_obj_get(args, "command"), NULL);
    if (!command || !*command) {
      api_fail(s, "bad_args", "command is required");
      return;
    }
    if (job_count_running(p) >= MAX_JOBS) {
      api_fail(s, "too_many_jobs", "too many background processes");
      return;
    }
    job_t *j = job_slot_free(p);
    if (!j) {
      api_fail(s, "too_many_jobs", "no free job slot");
      return;
    }
    memset(j, 0, sizeof(*j));
    j->p = p;
    j->used = 1;
    j->status = JOB_RUNNING;
    j->started_ms = wall_ms();
    snprintf(j->command, sizeof(j->command), "%s", command);
    snprintf(j->id, sizeof(j->id), "job-%04x%04x-%llx", (unsigned)(job_count_running(p) + 1),
             (unsigned)(wall_ms() & 0xffff), (unsigned long long)wall_ms());
    j->ring = p->job_rings + (size_t)(j - p->jobs) * 2 * JOB_RING;

    const char *mode = effective_sandbox_mode(p, cmd);
    snprintf(j->sandbox_mode, sizeof(j->sandbox_mode), "%s", mode);

    const char *cwd = json_str(json_obj_get(args, "cwd"), NULL);
    char cwd_buf[PATH_MAX];
    if (!cwd) {
      const char *sess = json_str(json_obj_get(cmd, "session"), NULL);
      if (sess && *sess) {
        char derr[512] = "";
        const char *scode = NULL;
        if (session_dir(p, sess, 1, cwd_buf, sizeof(cwd_buf), derr, sizeof(derr), &scode) != 0) {
          j->used = 0;
          api_fail(s, scode ? scode : "workdir_invalid", derr);
          return;
        }
        cwd = cwd_buf;
      }
    }

    /* the job starts the same way as exec: the shell -c, under bwrap when asked */
    int sandboxed = strcmp(mode, "full") != 0;
    if (sandboxed && !port_sandbox_supported()) {
      j->used = 0;
      api_fail(s, "sandbox_unavailable", "this platform has no sandbox: only mode full can run");
      return;
    }
    char roots_j[17][1024];
    int rj = 0;
    if (sandboxed && strcmp(mode, "rw") == 0) collect_write_roots(p, roots_j, 17, &rj);
    int cap = 16 + rj * 3 + 12;
    char **argv = calloc((size_t)cap, sizeof(char *));
    char *argv_owned[8];
    int ac = 0;
    char bwrap_cwd[PATH_MAX] = "";
    if (!argv) {
      api_fail(s, "internal", "out of memory");
      return;
    }
    if (sandboxed) {
      static const char *pre[] = {
        "bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--unshare-pid", "--unshare-net",
        "--proc", "/proc", "--die-with-parent"
      };
      for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++) argv[ac++] = (char *)pre[i];
      if (strcmp(mode, "rw") == 0) {
        argv[ac++] = (char *)"--tmpfs";
        argv[ac++] = (char *)"/tmp";
        for (int i = 0; i < rj && ac + 3 < cap; i++) {
          argv[ac++] = (char *)"--bind";
          argv[ac++] = roots_j[i];
          argv[ac++] = roots_j[i];
        }
      }
      if (cwd && *cwd) {
        argv[ac++] = (char *)"--chdir";
        snprintf(bwrap_cwd, sizeof(bwrap_cwd), "%s", cwd);
        argv[ac++] = bwrap_cwd;
      }
      argv[ac++] = (char *)"--";
    }
    const char *shell[6];
    int shell_n = port_shell_argv(command, shell);
    for (int k = 0; k < shell_n; k++) argv[ac++] = (char *)shell[k];
    argv[ac] = NULL;
    (void)argv_owned;

    uv_process_options_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.file = argv[0];
    opts.args = argv;
    opts.exit_cb = on_job_exit;
    opts.flags = UV_PROCESS_DETACHED;
    opts.env = slot_env_build(s, NULL, 0);
    if (!sandboxed && cwd && *cwd) opts.cwd = cwd;

    uv_stdio_container_t stdio[3];
    memset(stdio, 0, sizeof(stdio));
    stdio[0].flags = UV_IGNORE;
    stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[1].data.stream = (uv_stream_t *)&j->out_pipe;
    stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[2].data.stream = (uv_stream_t *)&j->err_pipe;
    opts.stdio = stdio;
    opts.stdio_count = 3;

    uv_loop_t *loop = p->loop;
    uv_pipe_init(loop, &j->out_pipe, 0);
    j->out_pipe.data = j;
    j->out_open = 1;
    uv_pipe_init(loop, &j->err_pipe, 0);
    j->err_pipe.data = j;
    j->err_open = 1;
    int rc = uv_spawn(loop, &j->proc, &opts);
    free(argv);
    if (rc != 0) {
      log_warn("job %s: cannot spawn: %s", j->id, uv_strerror(rc));
      j->status = JOB_FAILED;
      j->ended_ms = wall_ms();
      j->proc_exited = 1;
      job_close_handles(j);
      char out[128];
      snprintf(out, sizeof(out), "{\"id\":\"%s\",\"status\":\"running\"}", j->id);
      api_text(s, out);
      return;
    }
    j->proc.data = j;
    j->proc_open = 1;
    uv_read_start((uv_stream_t *)&j->out_pipe, on_job_alloc, on_job_pipe);
    uv_read_start((uv_stream_t *)&j->err_pipe, on_job_alloc, on_job_pipe);
    const jval_t *tv = json_obj_get(args, "timeout");
    if (!tv) tv = json_obj_get(cmd, "timeout");
    if (tv && tv->type == J_NUM && tv->num > 0) {
      uv_timer_init(loop, &j->timer);
      j->timer.data = j;
      j->timer_open = 1;
      uv_timer_start(&j->timer, on_job_timer, (uint64_t)(tv->num * 1000.0), 0);
      j->timer_started = 1;
    }
    char out[160];
    snprintf(out, sizeof(out), "{\"id\":\"%s\",\"status\":\"running\"}", j->id);
    api_text(s, out);
    return;
  }

  if (strcmp(method, "output") == 0) {
    const char *id = json_str(json_obj_get(args, "id"), NULL);
    job_t *j = job_find(p, id);
    if (!j) {
      api_fail(s, "no_such_job", "no such job");
      return;
    }
    unsigned long long from = j->cursor;
    const jval_t *ov = json_obj_get(args, "offset");
    if (ov && ov->type == J_NUM && ov->num >= 0) from = (unsigned long long)ov->num;
    unsigned long long base_off = j->total - j->ring_payload;
    if (from < base_off) from = base_off;

    jbuf_t out_text, err_text;
    size_t ring_cap = j->ring_payload + 64;
    if (ring_cap > (size_t)JOB_RING * 2 + 64) ring_cap = (size_t)JOB_RING * 2 + 64;
    jb_init_arena(&out_text, &s->arena, ring_cap);
    jb_init_arena(&err_text, &s->arena, ring_cap);
    unsigned long long pos = base_off;
    size_t i = 0;
    while (i + 5 <= j->ring_len) {
      unsigned char *h = (unsigned char *)(j->ring + i);
      size_t sz = ((size_t)h[0] << 24) | ((size_t)h[1] << 16) | ((size_t)h[2] << 8) | h[3];
      char tag = (char)h[4];
      if (i + 5 + sz > j->ring_len) break;
      const char *payload = j->ring + i + 5;
      if (pos + sz > from) {
        size_t skip = from > pos ? (size_t)(from - pos) : 0;
        jbuf_t *dst = tag == 'o' ? &out_text : &err_text;
        if (!dst->oom && dst->data) {
          size_t want = sz - skip;
          size_t room = dst->cap > dst->len + 1 ? dst->cap - dst->len - 1 : 0;
          if (want > room) want = room;
          memcpy(dst->data + dst->len, payload + skip, want);
          dst->len += want;
          dst->data[dst->len] = '\0';
        }
      }
      pos += sz;
      i += 5 + sz;
    }
    j->cursor = j->total;

    jbuf_t t;
    jb_init_arena(&t, &s->arena, 1024);
    jb_puts(&t, "{\"id\":"); jb_json_str(&t, j->id);
    jb_puts(&t, ",\"status\":"); jb_json_str(&t, job_status_name(j->status));
    if (j->status == JOB_COMPLETED || j->status == JOB_KILLED) {
      if (j->exit_signal) {
        const char *sn = signal_name(j->exit_signal);
        char num[16];
        if (!sn) { snprintf(num, sizeof(num), "SIG%d", j->exit_signal); sn = num; }
        jb_puts(&t, ",\"code\":null,\"signal\":");
        jb_json_str(&t, sn);
      } else {
        jb_printf(&t, ",\"code\":%d,\"signal\":null", j->exit_code);
      }
    } else {
      jb_puts(&t, ",\"code\":null,\"signal\":null");
    }
    jb_printf(&t, ",\"offset\":%llu,\"dropped\":%llu", j->total, j->total - j->ring_payload);
    long long took = (j->ended_ms ? j->ended_ms : wall_ms()) - j->started_ms;
    jb_printf(&t, ",\"tookMs\":%lld,\"sandbox\":", took);
    jb_json_str(&t, job_enforcement(j));
    jb_puts(&t, ",\"stdout\":");
    jb_json_str(&t, out_text.data ? out_text.data : "");
    jb_puts(&t, ",\"stderr\":");
    jb_json_str(&t, err_text.data ? err_text.data : "");
    jb_puts(&t, "}");
    if (t.oom) api_fail(s, "internal", "arena exhausted");
    else api_text(s, t.data ? t.data : "{}");
    return;
  }

  if (strcmp(method, "kill") == 0) {
    const char *id = json_str(json_obj_get(args, "id"), NULL);
    job_t *j = job_find(p, id);
    if (!j) {
      api_fail(s, "no_such_job", "no such job");
      return;
    }
    if (j->status != JOB_RUNNING && j->status != JOB_STOPPING) {
      jbuf_t t;
      jb_init_arena(&t, &s->arena, 256);
      jb_puts(&t, "{\"id\":"); jb_json_str(&t, j->id);
      jb_puts(&t, ",\"status\":"); jb_json_str(&t, job_status_name(j->status));
      jb_puts(&t, ",\"changed\":false}");
      api_text(s, t.data ? t.data : "{}");
      return;
    }
    const char *sig_name = json_str(json_obj_get(args, "signal"), "SIGTERM");
    int sig = strcmp(sig_name, "SIGKILL") == 0 ? SIGKILL : SIGTERM;
    j->status = JOB_STOPPING;
    job_kill(j, sig);
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 256);
    jb_puts(&t, "{\"id\":"); jb_json_str(&t, j->id);
    jb_puts(&t, ",\"status\":\"stopping\",\"signal\":"); jb_json_str(&t, sig_name);
    jb_puts(&t, "}");
    api_text(s, t.data ? t.data : "{}");
    return;
  }

  if (strcmp(method, "list") == 0) {
    jbuf_t t;
    jb_init_arena(&t, &s->arena, 1024);
    jb_puts(&t, "{\"jobs\":[");
    int first = 1;
    for (int i = 0; i < MAX_JOBS; i++) {
      job_t *j = &p->jobs[i];
      if (!j->used) continue;
      if (!first) jb_puts(&t, ",");
      first = 0;
      jb_puts(&t, "{\"id\":"); jb_json_str(&t, j->id);
      jb_puts(&t, ",\"status\":"); jb_json_str(&t, job_status_name(j->status));
      if ((j->status == JOB_COMPLETED || j->status == JOB_KILLED) && !j->exit_signal) jb_printf(&t, ",\"code\":%d", j->exit_code);
      else jb_puts(&t, ",\"code\":null");
      jb_puts(&t, ",\"command\":");
      jb_json_str(&t, j->command);
      jb_puts(&t, ",\"sandbox\":");
      jb_json_str(&t, job_enforcement(j));
      jb_printf(&t, ",\"bytes\":%llu,\"tookMs\":%lld}", j->total,
                (j->ended_ms ? j->ended_ms : wall_ms()) - j->started_ms);
    }
    jb_puts(&t, "]}");
    if (t.oom) api_fail(s, "internal", "arena exhausted");
    else api_text(s, t.data);
    return;
  }

  api_fail(s, "unknown_method", "job: unknown method");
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
  s->sandbox_unsupported = 0;
  s->want_status = 0;
  s->status_open = 0;
  s->status_closed = 0;
  s->status_has_exit = 0;
  s->status_exit_code = 0;
  s->status_has_child = 0;
  s->status_len = 0;
  s->status_buf[0] = '\0';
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
  s->is_transfer = 0;
  s->transfer_file = NULL;
  s->transfer_target[0] = '\0';
  s->transfer_part[0] = '\0';
  s->transfer_size = 0;
  s->transfer_mode[0] = '\0';
  s->is_pipe = 0;
  s->timeout_ms = 0;
  s->pipe_ring = NULL;
  s->pipe_ring_cap = 0;
  s->pipe_ring_len = 0;
  s->pipe_host_path[0] = '\0';
  s->pipe_bytes = 0;
  s->pipe_stderr_len = 0;
  s->pipe_stderr[0] = '\0';
  s->pipe_timed_out = 0;
  s->pipe_sandbox_unavailable = 0;
  s->pipe_xfer_done = 0;
  s->pipe_xfer_status = 0;
  s->pipe_xfer_failed = 0;
  s->pipe_out_stopped = 0;
  s->pipe_write_busy = 0;
  s->pipe_write_len = 0;
  s->pipe_stdin_open = 0;
  s->pipe_stdin_broken = 0;
  s->pipe_req = NULL;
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
      if (o == s || o->state != SLOT_RUNNING || o->seq != target || o->proc_exited || !o->proc_open) continue;
      o->cancelled = 1;
      slot_kill(o, SIGKILL);
      killed = 1;
      break;
    }
    if (killed) {
      char rep[160];
      snprintf(rep, sizeof(rep),
               "{\"ok\":true,\"results\":[{\"type\":\"text\",\"text\":\"{\\\"cancelled\\\":true,\\\"seq\\\":%ld}\"}]}",
               target);
      slot_answer_static(s, rep);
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
  const char *api_name = api_name_for(p, cmd);
  if (!api_name) {
    api_fail(s, "unknown_api", "the command names an api this node does not hold");
    return;
  }
  if (strcmp(api_name, "session") == 0) {
    handle_session(p, s, cmd);
    return;
  }
  if (strcmp(api_name, "files") == 0) {
    handle_files(p, s, cmd);
    return;
  }
  if (strcmp(api_name, "job") == 0) {
    handle_job(p, s, cmd);
    return;
  }
  if (strcmp(api_name, "shell") == 0 && strcmp(method, "pipeFromDevice") == 0) {
    handle_pipe(p, s, cmd, 1);
    return;
  }
  if (strcmp(api_name, "shell") == 0 && strcmp(method, "pipeToDevice") == 0) {
    handle_pipe(p, s, cmd, 2);
    return;
  }
  if (strcmp(api_name, "shell") != 0 || strcmp(method, "exec") != 0) {
    api_fail(s, "unknown_method", "unknown method for this api");
    return;
  }
  const jval_t *args = json_obj_get(cmd, "args");
  const char *command = json_str(json_obj_get(args, "command"), NULL);
  if (!command || !*command) {
    slot_answer_static(s, "{\"ok\":false,\"code\":\"bad_args\",\"message\":\"command is required\"}");
    return;
  }
  const char *mode = effective_sandbox_mode(p, cmd);
  const char *cwd = json_str(json_obj_get(args, "cwd"), NULL);
  char session_cwd[PATH_MAX];
  if (!cwd) {
    const char *sess = json_str(json_obj_get(cmd, "session"), NULL);
    if (sess && *sess) {
      char derr[512] = "";
      const char *scode = NULL;
      if (session_dir(p, sess, 1, session_cwd, sizeof(session_cwd), derr, sizeof(derr), &scode) != 0) {
        api_fail(s, scode ? scode : "workdir_invalid", derr);
        return;
      }
      cwd = session_cwd;
    }
  }
  char inherit_cwd[PATH_MAX];
  if (!cwd && port_getcwd(inherit_cwd, sizeof(inherit_cwd)) == 0) cwd = inherit_cwd;
  int timeout_s = 0;
  const jval_t *tv = json_obj_get(args, "timeout");
  if (!tv) tv = json_obj_get(cmd, "timeout");
  if (tv && tv->type == J_NUM) timeout_s = (int)tv->num;
  const char *stdin_data = json_str(json_obj_get(args, "stdin"), NULL);
  if (stdin_data) {
    s->stdin_len = strlen(stdin_data);
    s->stdin_data = arena_strdup(&s->arena, stdin_data);
  }
  log_info("command seq=%ld: exec (timeout=%ds, sandbox=%s, requested=%s, approved=%d)", s->seq,
           timeout_s > 0 ? timeout_s : 60, mode,
           json_str(json_obj_get(json_obj_get(cmd, "sandbox"), "mode"), "-"),
           approved_present(json_obj_get(cmd, "approved")));
  slot_start_exec(s, command, cwd, timeout_s, mode);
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
  if (!p->announced) return; /* a generation reset happened while the fetch was in flight */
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
    if (code && strcmp(code, "client-epoch-stale") == 0) {
      if (adopt_server_client_epoch(p, root)) reset_generation(p, "client-epoch-stale");
      else stale_instance_exit(p, "commands");
      return;
    }
    char codebuf[64];
    snprintf(codebuf, sizeof(codebuf), "%s", code ? code : "409");
    reset_generation(p, codebuf);
    return;
  }
  if (status == 401) {
    handle_token_rejected(p, "commands");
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
  if (p->draining) {
    /* we are shutting down: commands that came in the same answer are not started,
       they will close on the server side by their own timeout */
    log_info("commands: %zu command(s) arrived while draining — not started",
             commands && commands->type == J_ARR ? commands->count : 0);
    commands = NULL;
  }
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
  const char *nd = strstr(buf, "\"nodeId\":");
  if (nd) {
    long v = strtol(nd + 9, NULL, 10);
    if (v > 0) p->app->node_id = v;
  }
  log_debug("state: loaded client_epoch=%ld node=%ld", p->app->client_epoch, p->app->node_id);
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
  jbuf_t line;
  jb_init(&line);
  jb_puts(&line, "{\"server\":");
  jb_json_str(&line, p->app->cfg.server);
  jb_printf(&line, ",\"clientEpoch\":%ld,", p->app->client_epoch);
  /* the server generation is deliberately NOT persisted: a new process starts
     with a fresh connect (epoch: null), in-flight commands are closed by the server */
  jb_printf(&line, "\"nodeId\":%ld}\n", p->app->node_id);
  if (line.data) fwrite(line.data, 1, line.len, f);
  jb_free(&line);
  fclose(f);
  rename(tmp, path);
}

static int rpc_event_send(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err,
                          size_t errsz, http_conn_t *conn, const rpc_reply_id_t *id);
static int rpc_naming_get(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err,
                          size_t errsz, http_conn_t *conn, const rpc_reply_id_t *id);
static int rpc_naming_set(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err,
                          size_t errsz, http_conn_t *conn, const rpc_reply_id_t *id);
/* ── control API: events and naming (deferred answers) ───────────────── */

typedef struct async_rpc {
  http_conn_t *conn;
  arena_t *arena;
  rpc_reply_id_t id;
} async_rpc_t;

static void json_write_value(jbuf_t *b, const jval_t *v) {
  if (!v) {
    jb_puts(b, "null");
    return;
  }
  switch (v->type) {
    case J_NULL: jb_puts(b, "null"); break;
    case J_BOOL: jb_puts(b, v->boolean ? "true" : "false"); break;
    case J_NUM: jb_printf(b, "%g", v->num); break;
    case J_STR: jb_json_str(b, v->str); break;
    case J_ARR:
      jb_puts(b, "[");
      for (size_t i = 0; i < v->count; i++) {
        if (i) jb_puts(b, ",");
        json_write_value(b, v->items[i]);
      }
      jb_puts(b, "]");
      break;
    case J_OBJ:
      jb_puts(b, "{");
      for (size_t i = 0; i < v->count; i++) {
        if (i) jb_puts(b, ",");
        jb_json_str(b, v->keys[i]);
        jb_puts(b, ":");
        json_write_value(b, v->items[i]);
      }
      jb_puts(b, "}");
      break;
  }
}

static void async_reply_id_write(jbuf_t *b, const rpc_reply_id_t *id) {
  if (!id->has) {
    jb_puts(b, "null");
  } else if (id->is_num) {
    jb_printf(b, "%g", id->num);
  } else if (id->str[0]) {
    jb_json_str(b, id->str);
  } else {
    jb_puts(b, "null");
  }
}

static void async_reply_ok(async_rpc_t *ctx, const char *result_json, size_t result_len) {
  jbuf_t b;
  jb_init_arena(&b, ctx->arena, 1024 + result_len);
  if (b.oom) {
    {
      static const char m[] = "{\"code\":\"internal\",\"message\":\"out of memory\"}";
      http_reply(ctx->conn, 500, "application/json; charset=utf-8", m, strlen(m));
    }
    return;
  }
  jb_puts(&b, "{\"id\":");
  async_reply_id_write(&b, &ctx->id);
  jb_puts(&b, ",\"result\":");
  if (result_len && (result_json[0] == '{' || result_json[0] == '[')) {
    if (result_len < (size_t)-1) {
      /* raw JSON from the server: write it as is */
      size_t need = b.len + result_len + 2;
      if (need > b.cap) {
        size_t cap = b.cap;
        while (cap < need) cap *= 2;
        /* the arena cannot grow a block in place: allocate a new one */
        char *next = arena_alloc(ctx->arena, cap);
        if (!next) {
          jb_puts(&b, "null");
          result_len = 0;
        } else {
          memcpy(next, b.data, b.len);
          b.data = next;
          b.cap = cap;
        }
      }
      if (result_len) {
        memcpy(b.data + b.len, result_json, result_len);
        b.len += result_len;
        b.data[b.len] = '\0';
      }
    }
  } else {
    jb_json_str(&b, result_json ? result_json : "");
  }
  jb_puts(&b, "}");
  http_reply(ctx->conn, 200, "application/json; charset=utf-8", b.data ? b.data : "{}", b.len);
}

static void async_reply_error(async_rpc_t *ctx, const char *code, const char *message) {
  jbuf_t b;
  jb_init_arena(&b, ctx->arena, 512);
  jb_puts(&b, "{\"id\":");
  async_reply_id_write(&b, &ctx->id);
  jb_puts(&b, ",\"error\":{\"code\":");
  jb_json_str(&b, code);
  jb_puts(&b, ",\"message\":");
  jb_json_str(&b, message);
  jb_puts(&b, "}}");
  http_reply(ctx->conn, 200, "application/json; charset=utf-8", b.data ? b.data : "{}", b.len);
}

static void on_async_rpc_done(curlu_req_t *req, long status, const char *body, size_t len,
                              const char *error, void *ud) {
  async_rpc_t *ctx = ud;
  (void)req;
  if (error) {
    async_reply_error(ctx, "transfer_failed", error);
    return;
  }
  if (status < 200 || status >= 300) {
    char code[64];
    char message[512];
    snprintf(code, sizeof(code), "http_%ld", status);
    snprintf(message, sizeof(message), "the server refused (%ld)", status);
    if (body && len) {
      const char *perr = NULL;
      char *text = arena_alloc(ctx->arena, len + 1);
      if (text) {
        memcpy(text, body, len);
        text[len] = '\0';
        jval_t *root = json_parse(ctx->arena, text, &perr);
        if (root) {
          const char *c = json_str(json_obj_get(root, "code"), NULL);
          const char *m = json_str(json_obj_get(root, "message"), NULL);
          if (c) snprintf(code, sizeof(code), "%s", c);
          if (m) snprintf(message, sizeof(message), "%s", m);
        }
      }
    }
    async_reply_error(ctx, code, message);
    return;
  }
  async_reply_ok(ctx, body ? body : "", len);
}

static int async_rpc_start(proto_t *p, const char *method, const char *path,
                           const char *body, size_t body_len, arena_t *arena,
                           http_conn_t *conn, const rpc_reply_id_t *id) {
  async_rpc_t *ctx = arena_alloc(arena, sizeof(*ctx));
  if (!ctx) return -1;
  memset(ctx, 0, sizeof(*ctx));
  if (id) ctx->id = *id;
  ctx->conn = conn;
  ctx->arena = arena;
  char url[1400];
  url_join(url, sizeof(url), p->app->cfg.server, path);
  if (!curlu_http(p->net, method, url, p->app->cfg.token,
                  body ? "application/json" : NULL, body, body_len, on_async_rpc_done, ctx)) {
    {
      static const char m[] = "{\"code\":\"busy\",\"message\":\"no free request slot\"}";
      http_reply(conn, 503, "application/json; charset=utf-8", m, strlen(m));
    }
  }
  return 1; /* deferred */
}

static int rpc_event_send(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err,
                          size_t errsz, http_conn_t *conn, const rpc_reply_id_t *id) {
  (void)out;
  (void)err;
  (void)errsz;
  proto_t *p = app->proto;
  if (!p) return -1;
  if (!params || params->type != J_OBJ) {
    jbuf_t b;
    jb_init_arena(&b, arena, 512);
    jb_puts(&b, "{\"id\":");
    async_reply_id_write(&b, id);
    jb_puts(&b, ",\"error\":{\"code\":\"bad_args\",\"message\":\"params must be the event object\"}}");
    http_reply(conn, 400, "application/json; charset=utf-8", b.data ? b.data : "{}", b.len);
    return 1;
  }
  jbuf_t body;
  jb_init_arena(&body, arena, 1024);
  json_write_value(&body, params);
  if (body.oom) {
    {
      static const char m[] = "{\"code\":\"too_large\",\"message\":\"event does not fit\"}";
      http_reply(conn, 413, "application/json; charset=utf-8", m, strlen(m));
    }
    return 1;
  }
  return async_rpc_start(p, "POST", "/v1/events", body.data, body.len, arena, conn, id);
}

static int rpc_naming_get(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err,
                          size_t errsz, http_conn_t *conn, const rpc_reply_id_t *id) {
  (void)params;
  (void)out;
  (void)err;
  (void)errsz;
  proto_t *p = app->proto;
  if (!p) return -1;
  return async_rpc_start(p, "GET", "/v1/naming", NULL, 0, arena, conn, id);
}

static int rpc_naming_set(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err,
                          size_t errsz, http_conn_t *conn, const rpc_reply_id_t *id) {
  (void)out;
  (void)err;
  (void)errsz;
  proto_t *p = app->proto;
  if (!p) return -1;
  if (!params || params->type != J_OBJ) {
    jbuf_t b;
    jb_init_arena(&b, arena, 512);
    jb_puts(&b, "{\"id\":");
    async_reply_id_write(&b, id);
    jb_puts(&b, ",\"error\":{\"code\":\"bad_args\",\"message\":\"params must be the naming object\"}}");
    http_reply(conn, 400, "application/json; charset=utf-8", b.data ? b.data : "{}", b.len);
    return 1;
  }
  jbuf_t body;
  jb_init_arena(&body, arena, 1024);
  json_write_value(&body, params);
  if (body.oom) {
    {
      static const char m[] = "{\"code\":\"too_large\",\"message\":\"body does not fit\"}";
      http_reply(conn, 413, "application/json; charset=utf-8", m, strlen(m));
    }
    return 1;
  }
  return async_rpc_start(p, "PUT", "/v1/naming", body.data, body.len, arena, conn, id);
}

/* ── lifecycle ───────────────────────────────────────────────────────── */

size_t proto_pool_bytes(const app_t *app) {
  int slots = app->cfg.max_concurrent > 0 ? app->cfg.max_concurrent : 5;
  int arena_bytes = app->cfg.arena_bytes > 0 ? app->cfg.arena_bytes : 1024 * 1024;
  return SCRATCH_BYTES + (size_t)(slots + 1) * (size_t)arena_bytes +
         (size_t)MAX_JOBS * 2 * JOB_RING +
         (size_t)(slots + 4) * RESPONSE_BYTES + 128 * 1024;
}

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
  if (!arena_init(&p->req_arena, 64 * 1024)) {
    snprintf(err, errsz, "cannot allocate the request arena");
    arena_destroy(&p->scratch);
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
  p->job_rings = backing_alloc((size_t)MAX_JOBS * 2 * JOB_RING);
  if (p->job_rings) {
    p->job_rings_backed = 1;
  } else {
    p->job_rings = calloc((size_t)MAX_JOBS * 2 * JOB_RING, 1);
    if (!p->job_rings) {
      snprintf(err, errsz, "cannot allocate job rings");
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
  app->proto = p;
  rpc_register("event.send", "POST /v1/events: a device event to the host", rpc_event_send);
  rpc_register("naming.get", "GET /v1/naming: the node's name and aliases", rpc_naming_get);
  rpc_register("naming.set", "PUT /v1/naming: change the node's name and aliases", rpc_naming_set);
  p->started = time(NULL);
  sessions_load(p);
  state_load(p);
  if (app->cfg.server[0] && app->cfg.token[0]) {
    do_announce(p);
  } else if (app->cfg.server[0]) {
    log_info("no node token: starting enrollment at %s", app->cfg.server);
    schedule_retry(p, 0);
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
  arena_destroy(&p->req_arena);
  if (!p->job_rings_backed) free(p->job_rings);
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
  for (int i = 0; i < MAX_JOBS; i++) {
    job_t *j = &p->jobs[i];
    if (j->used && j->status == JOB_RUNNING) {
      j->status = JOB_STOPPING;
      job_kill(j, SIGTERM);
    }
  }
}

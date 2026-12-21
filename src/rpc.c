#include "rpc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <process.h>
#define cdshnc_getpid _getpid
#else
#include <unistd.h>
#define cdshnc_getpid getpid
#endif

#include "mem.h"
#include "backing.h"
#include "log.h"

#define MAX_METHODS 64

static int is_test_method(const char *name) {
  return strncmp(name, "test.", 5) == 0;
}

typedef struct rpc_entry {
  const char *name;
  const char *description;
  rpc_fn_t fn;
} rpc_entry_t;

static rpc_entry_t methods[MAX_METHODS];
static int method_count = 0;

void rpc_register(const char *name, const char *description, rpc_fn_t fn) {
  if (method_count >= MAX_METHODS) return;
  for (int i = 0; i < method_count; i++) {
    if (strcmp(methods[i].name, name) == 0) {
      methods[i].description = description;
      methods[i].fn = fn;
      return;
    }
  }
  methods[method_count].name = name;
  methods[method_count].description = description;
  methods[method_count].fn = fn;
  method_count++;
}

/* ── built-in methods ────────────────────────────────────────────────── */

static void write_status(app_t *app, jbuf_t *out) {
  long uptime = (long)(time(NULL) - app->started);
  if (uptime < 0) uptime = 0;
  jb_puts(out, "{");
  jb_puts(out, "\"version\":");
  jb_json_str(out, CDSHNC_VERSION);
  jb_printf(out, ",\"pid\":%ld", (long)cdshnc_getpid());
  jb_printf(out, ",\"uptimeSeconds\":%ld", uptime);
  jb_puts(out, ",\"listen\":");
  jb_json_str(out, app->listen_address);
  if (app->cfg.server[0]) {
    jb_puts(out, ",\"server\":");
    jb_json_str(out, app->cfg.server);
  } else {
    jb_puts(out, ",\"server\":null");
  }
  jb_printf(out, ",\"hasToken\":%s", app->cfg.token[0] ? "true" : "false");
  jb_printf(out, ",\"controlToken\":%s", app->cfg.control_token[0] ? "true" : "false");
  jb_puts(out, ",\"workdir\":");
  if (app->cfg.workdir[0]) jb_json_str(out, app->cfg.workdir);
  else jb_puts(out, "null");
  jb_puts(out, ",\"max\":");
  jb_json_str(out, app->cfg.max);
  jb_puts(out, ",\"base\":");
  jb_json_str(out, app->cfg.base);
  jb_puts(out, ",\"approver\":");
  jb_json_str(out, app->cfg.approver);
  jb_printf(out, ",\"maxConcurrent\":%d", app->cfg.max_concurrent);
  jb_printf(out, ",\"arenaBytes\":%d", app->cfg.arena_bytes);
  jb_printf(out, ",\"controlSlots\":%d", app->cfg.control_slots);
  jb_puts(out, ",\"backing\":");
  if (backing_enabled()) {
    jb_printf(out, "{\"mode\":\"file\",\"bytes\":%zu}", backing_size());
  } else {
    jb_puts(out, "{\"mode\":\"memory\"}");
  }
  mem_stats_t ms;
  mem_get_stats(&ms);
  jb_printf(out, ",\"mem\":{\"blocks\":%zu,\"bytes\":%zu,\"peakBytes\":%zu,\"allocs\":%llu,\"frees\":%llu}",
            ms.blocks, ms.bytes, ms.peak_bytes, ms.allocs, ms.frees);
  if (app->epoch_known) jb_printf(out, ",\"epoch\":%ld", app->epoch);
  else jb_puts(out, ",\"epoch\":null");
  jb_printf(out, ",\"clientEpoch\":%ld", app->client_epoch);
  jb_printf(out, ",\"maxCommandNo\":%ld", app->max_commandno);
  jb_printf(out, ",\"wsConnected\":%s", app->ws_connected ? "true" : "false");
  jb_printf(out, ",\"announced\":%s", app->announced ? "true" : "false");
  if (app->node_id) jb_printf(out, ",\"nodeId\":%ld", app->node_id);
  else jb_puts(out, ",\"nodeId\":null");
  jb_printf(out, ",\"commands\":{\"running\":%d,\"slots\":%d}",
            app->commands_running, app->commands_slots);
  jb_printf(out, ",\"signals\":{\"int\":%g,\"term\":%g}", app->cfg.sigint_timeout, app->cfg.sigterm_timeout);
  jb_printf(out, ",\"pingInterval\":%d", app->cfg.ping_interval);
  jb_printf(out, ",\"maxPingIntervalFactor\":%d", app->cfg.max_ping_interval_factor);
  jb_puts(out, ",\"logFile\":");
  if (log_file_path()[0]) jb_json_str(out, log_file_path());
  else jb_puts(out, "null");
  jb_puts(out, ",\"logLevel\":");
  jb_json_str(out, log_level_name(log_get_level()));
  jb_printf(out, ",\"logMaxBytes\":%lld", log_file_max_bytes());
  jb_printf(out, ",\"logKeep\":%d", log_file_keep());
  jb_printf(out, ",\"logBytes\":%lld", log_file_bytes());
  jb_puts(out, "}");
}

static int m_status_get(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz, http_conn_t *conn, const rpc_reply_id_t *reply_id) {
  (void)reply_id;
  (void)conn;
  (void)params;
  (void)arena;
  (void)err;
  (void)errsz;
  write_status(app, out);
  return 0;
}

static int m_ping(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz, http_conn_t *conn, const rpc_reply_id_t *reply_id) {
  (void)reply_id;
  (void)conn;
  (void)app;
  (void)params;
  (void)arena;
  (void)err;
  (void)errsz;
  jb_puts(out, "{\"pong\":true}");
  return 0;
}

static int m_rpc_list(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz, http_conn_t *conn, const rpc_reply_id_t *reply_id) {
  (void)reply_id;
  (void)conn;
  (void)params;
  (void)arena;
  (void)err;
  (void)errsz;
  jb_puts(out, "[");
  int first = 1;
  for (int i = 0; i < method_count; i++) {
    if (is_test_method(methods[i].name) && !app->test_api) continue;
    if (!first) jb_puts(out, ",");
    first = 0;
    jb_puts(out, "{\"name\":");
    jb_json_str(out, methods[i].name);
    jb_puts(out, ",\"description\":");
    jb_json_str(out, methods[i].description);
    jb_puts(out, "}");
  }
  jb_puts(out, "]");
  return 0;
}

/* ── test-only methods ───────────────────────────────────────────────── */

static int m_test_echo(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz, http_conn_t *conn, const rpc_reply_id_t *reply_id) {
  (void)reply_id;
  (void)conn;
  (void)app;
  (void)arena;
  (void)err;
  (void)errsz;
  if (!params || params->type != J_OBJ) {
    jb_puts(out, "{}");
    return 0;
  }
  jb_puts(out, "{\"echo\":");
  const jval_t *v = json_obj_get(params, "value");
  if (!v) {
    jb_puts(out, "null");
  } else if (v->type == J_NUM) {
    jb_printf(out, "\"%g\"", v->num);
  } else if (v->type == J_STR) {
    jb_json_str(out, v->str);
  } else if (v->type == J_BOOL) {
    jb_puts(out, v->boolean ? "true" : "false");
  } else {
    jb_puts(out, "null");
  }
  jb_puts(out, "}");
  return 0;
}

static int m_test_set_state(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz, http_conn_t *conn, const rpc_reply_id_t *reply_id) {
  (void)reply_id;
  (void)conn;
  (void)arena;
  (void)err;
  (void)errsz;
  if (params && params->type == J_OBJ) {
    const jval_t *epoch = json_obj_get(params, "epoch");
    if (epoch && epoch->type == J_NULL) {
      app->epoch_known = 0;
    } else if (epoch && epoch->type == J_NUM) {
      app->epoch_known = 1;
      app->epoch = (long)epoch->num;
    }
    const jval_t *client_epoch = json_obj_get(params, "clientEpoch");
    if (client_epoch && client_epoch->type == J_NUM) app->client_epoch = (long)client_epoch->num;
    const jval_t *max = json_obj_get(params, "maxCommandNo");
    if (max && max->type == J_NUM) app->max_commandno = (long)max->num;
    const jval_t *ws = json_obj_get(params, "wsConnected");
    if (ws && ws->type == J_BOOL) app->ws_connected = ws->boolean;
  }
  write_status(app, out);
  return 0;
}

static int m_test_memdump(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz, http_conn_t *conn, const rpc_reply_id_t *reply_id) {
  (void)reply_id;
  (void)conn;
  (void)app;
  (void)params;
  (void)arena;
  (void)err;
  (void)errsz;
  /* a fixed stack buffer: the dump must not allocate, it is read BY the allocator */
  char buf[256 * 1024];
  size_t n = mem_dump(buf, sizeof(buf));
  if (n < sizeof(buf) - 1) jb_puts(out, buf);
  else jb_puts(out, "[]");
  return 0;
}

static int m_restart(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz, http_conn_t *conn, const rpc_reply_id_t *reply_id) {
  (void)reply_id;
  (void)conn;
  (void)params;
  (void)arena;
  if (!app->request_restart) {
    snprintf(err, errsz, "restart is not available");
    return -1;
  }
  if (!app->request_restart(app)) {
    snprintf(err, errsz, "already draining");
    return -1;
  }
  jb_puts(out, "{\"ok\":true,\"draining\":true}");
  return 0;
}

static int m_log_rotate(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz, http_conn_t *conn, const rpc_reply_id_t *reply_id) {
  (void)reply_id;
  (void)conn;
  (void)app;
  (void)params;
  (void)arena;
  if (!log_file_path()[0]) {
    snprintf(err, errsz, "log file is not configured");
    return -1;
  }
  char rerr[256] = "";
  if (log_file_rotate(rerr, sizeof(rerr)) != 0) {
    snprintf(err, errsz, "%s", rerr[0] ? rerr : "cannot rotate log file");
    return -1;
  }
  jb_puts(out, "{\"ok\":true,\"file\":");
  jb_json_str(out, log_file_path());
  jb_printf(out, ",\"bytes\":%lld}", log_file_bytes());
  return 0;
}

void rpc_register_builtins(void) {
  rpc_register("status.get", "process and protocol state", m_status_get);
  rpc_register("ping", "liveness check of the control API", m_ping);
  rpc_register("rpc.list", "list the registered methods", m_rpc_list);
  rpc_register("restart", "stop taking new commands, finish the running ones, re-exec the client", m_restart);
  rpc_register("log.rotate", "rotate the daemon log file now (path -> path.1, ...)", m_log_rotate);
}

void rpc_register_test_methods(void) {
  rpc_register("test.echo", "echo a value back (test API)", m_test_echo);
  rpc_register("test.setstate", "set protocol state for a test (test API)", m_test_set_state);
  rpc_register("test.memdump", "list the live allocations (test API)", m_test_memdump);
}

/* ── the route ───────────────────────────────────────────────────────── */

static const rpc_entry_t *find_method(const char *name, int allow_test) {
  if (is_test_method(name) && !allow_test) return NULL;
  for (int i = 0; i < method_count; i++) {
    if (strcmp(methods[i].name, name) == 0) return &methods[i];
  }
  return NULL;
}

typedef rpc_reply_id_t rpc_id_t;

static void id_take(rpc_id_t *id, const jval_t *v) {
  id->has = 0;
  id->is_num = 0;
  id->num = 0;
  id->str[0] = '\0';
  if (!v) return;
  if (v->type == J_NUM) {
    id->has = 1;
    id->is_num = 1;
    id->num = v->num;
  } else if (v->type == J_STR) {
    id->has = 1;
    snprintf(id->str, sizeof(id->str), "%s", v->str);
  } else if (v->type == J_NULL) {
    id->has = 1;
  }
}

static void id_write(jbuf_t *out, const rpc_id_t *id) {
  if (!id->has) {
    jb_puts(out, "null");
  } else if (id->is_num) {
    jb_printf(out, "%g", id->num);
  } else if (id->str[0]) {
    jb_json_str(out, id->str);
  } else {
    jb_puts(out, "null");
  }
}

static void rpc_error(jbuf_t *out, const rpc_id_t *id, const char *code, const char *message) {
  jb_puts(out, "{\"id\":");
  id_write(out, id);
  jb_puts(out, ",\"error\":{\"code\":");
  jb_json_str(out, code);
  jb_puts(out, ",\"message\":");
  jb_json_str(out, message);
  jb_puts(out, "}}");
}

static int rpc_call(app_t *app, const char *body, size_t body_len, arena_t *arena, jbuf_t *out, http_conn_t *conn) {
  /* the request lives in the connection arena; a body is bounded by it */
  char *text = arena_alloc(arena, body_len + 1);
  if (!text) {
    rpc_id_t noid = {0};
    rpc_error(out, &noid, "too_large", "request does not fit the connection arena");
    return 413;
  }
  memcpy(text, body, body_len);
  text[body_len] = '\0';
  const char *perr = NULL;
  jval_t *req = json_parse(arena, text, &perr);
  if (!req) {
    rpc_id_t noid = {0};
    rpc_error(out, &noid, "bad_request", perr ? perr : "malformed JSON");
    return 400;
  }
  if (req->type != J_OBJ) {
    rpc_id_t noid = {0};
    rpc_error(out, &noid, "bad_request", "expected an object");
    return 400;
  }
  rpc_id_t id;
  id_take(&id, json_obj_get(req, "id"));
  const char *name = json_str(json_obj_get(req, "method"), NULL);
  if (!name) {
    rpc_error(out, &id, "bad_request", "the method is required");
    return 400;
  }
  const rpc_entry_t *entry = find_method(name, app->test_api);
  if (!entry) {
    rpc_error(out, &id, "unknown_method", "no such method");
    return 400;
  }
  const jval_t *params = json_obj_get(req, "params");
  if (params && params->type != J_OBJ && params->type != J_NULL) {
    rpc_error(out, &id, "bad_args", "params must be an object");
    return 400;
  }
  /* the result goes into a block from the same arena: one reset frees both */
  jbuf_t result;
  jb_init_arena(&result, arena, 4096);
  if (result.oom) {
    rpc_error(out, &id, "too_large", "connection arena is full");
    return 413;
  }
  char err[512] = "";
  int rc = entry->fn(app, params, arena, &result, err, sizeof(err), conn, &id);
  if (rc == 1) return -1; /* deferred: the method will call http_reply */
  if (rc != 0) {
    rpc_error(out, &id, "internal", err[0] ? err : "internal error");
    return 400;
  }
  if (result.oom) {
    rpc_error(out, &id, "too_large", "result does not fit the connection arena");
    return 200;
  }
  jb_puts(out, "{\"id\":");
  id_write(out, &id);
  jb_puts(out, ",\"result\":");
  jb_puts(out, result.data ? result.data : "null");
  jb_puts(out, "}");
  if (out->oom) {
    out->len = 0;
    jb_puts(out, "{\"id\":null,\"error\":{\"code\":\"too_large\",\"message\":\"answer does not fit the connection arena\"}}");
  }
  return 200;
}

int rpc_route(app_t *app, const char *method, const char *target,
              const char *body, size_t body_len, arena_t *arena,
              jbuf_t *out, const char **content_type, http_conn_t *conn) {
  *content_type = "application/json; charset=utf-8";
  jb_init_arena(out, arena, 4096);
  if (out->oom) return 413;

  if (strcmp(method, "GET") == 0 && strcmp(target, "/api/status") == 0) {
    write_status(app, out);
    return 200;
  }

  if (strcmp(method, "POST") == 0 && strcmp(target, "/rpc") == 0) {
    return rpc_call(app, body, body_len, arena, out, conn);
  }

  jb_puts(out, "{\"code\":\"not_found\",\"message\":\"no such route\"}");
  return 404;
}

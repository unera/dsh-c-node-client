/**
 * The local control server: a minimal HTTP/1.1 over a unix socket (or loopback
 * TCP where unix sockets are not available).
 *
 * Connections come from a fixed pool allocated at start. Each pool entry has
 * its own arena, so a request is parsed and answered without any allocation
 * after startup. `slots` connections are served at once; the rest wait until
 * one of the slots is free.
 */
#ifndef CDSHNC_HTTP_H
#define CDSHNC_HTTP_H

#include <stddef.h>
#include <uv.h>

#include "app.h"
#include "arena.h"
#include "json.h"

typedef struct http_conn http_conn_t;

typedef struct http_handler {
  /** Return the HTTP status, or -1 when the answer is deferred: then the
      handler must call http_reply() on the connection later. */
  int (*route)(app_t *app, const char *method, const char *target,
               const char *body, size_t body_len, arena_t *arena,
               jbuf_t *out, const char **content_type, http_conn_t *conn);
} http_handler_t;

/** Send a deferred answer. The body is copied into the connection arena. */
void http_reply(http_conn_t *conn, int code, const char *content_type,
                const char *body, size_t len);

typedef struct http_server http_server_t;

/**
 * Start listening. `spec` is `unix:/path` or `tcp:127.0.0.1:0`.
 * `slots` — how many requests are handled at once (waiting ones queue up).
 * On success returns 0 and fills `*out`.
 * On error returns -1 with a message in `err`.
 */
int http_server_start(uv_loop_t *loop, const char *spec, app_t *app, http_handler_t *handler,
                      int slots, http_server_t **out, char *err, size_t errsz);
void http_server_close(http_server_t *srv);
/** Bytes the connection pool will ask from the backing region. */
size_t http_pool_bytes(const app_t *app);
const char *http_server_address(const http_server_t *srv);

#endif

/**
 * The local control server: a minimal HTTP/1.1 over a unix socket (or loopback
 * TCP on platforms without unix sockets in libuv).
 *
 * One request per connection: the answer carries `Connection: close` and the
 * connection is closed after it. That is enough for a GUI and for tests, and it
 * keeps the parser free of keep-alive bookkeeping.
 */
#ifndef CDSHNC_HTTP_H
#define CDSHNC_HTTP_H

#include <stddef.h>
#include <uv.h>

#include "app.h"

typedef struct http_handler {
  int (*route)(app_t *app, const char *method, const char *target,
               const char *body, size_t body_len, jbuf_t *out, const char **content_type);
} http_handler_t;

typedef struct http_server http_server_t;

/**
 * Start listening. `spec` is `unix:/path` or `tcp:127.0.0.1:0`.
 * On success returns 0 and fills `*out`, and `address` of the server holds the
 * resolved address (`unix:/path` or `tcp:127.0.0.1:<port>`).
 * On error returns -1 with a message in `err`.
 */
int http_server_start(uv_loop_t *loop, const char *spec, app_t *app, http_handler_t *handler,
                      http_server_t **out, char *err, size_t errsz);
void http_server_close(http_server_t *srv);
const char *http_server_address(const http_server_t *srv);

#endif

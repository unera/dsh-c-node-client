/**
 * The remote protocol: announce, WebSocket signals, fetching commands, results,
 * and the application-level ping. The behaviour is the one in
 * dsh-nodes/spec/CLIENT-LOOP.md.
 */
#ifndef CDSHNC_PROTO_H
#define CDSHNC_PROTO_H

#include <stddef.h>

#include <uv.h>

#include "app.h"

typedef struct proto proto_t;

/** Start the remote loop on the given loop; a config without a server is idle. */
int proto_start(app_t *app, uv_loop_t *loop, proto_t **out, char *err, size_t errsz);
void proto_stop(proto_t *p);
/** Bytes the protocol pools will ask from the backing region. */
size_t proto_pool_bytes(const app_t *app);
/** Called when draining is over (all commands finished, or the timeout fired). */
typedef void (*proto_drain_cb)(void *ud);
/**
 * Stop taking new commands and wait until the running ones are reported.
 * `timeout_s` > 0 — wait at most that many seconds; <= 0 — wait without limit.
 */
void proto_drain(proto_t *p, double timeout_s, proto_drain_cb cb, void *ud);
/** Release the transport after the loop has drained (after proto_stop). */
void proto_final_free(proto_t *p);

#endif

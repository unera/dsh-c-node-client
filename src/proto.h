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
/** Release the transport after the loop has drained (after proto_stop). */
void proto_final_free(proto_t *p);

#endif
